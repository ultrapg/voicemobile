#include "voxcpm2_internal.h"
#include "voxcpm2_json.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace voxcpm2 {
namespace {

bool fused_weights_enabled() {
    const char * low_mem = std::getenv("QWEN3_TTS_LOW_MEM");
    if (low_mem && low_mem[0] != '\0' && low_mem[0] != '0') {
        return false;
    }
#ifdef __ANDROID__
    // Fused QKV/Gate+Up weights copy 100% of transformer matrices out of file-backed mmap into
    // anonymous RAM (~1.1-3.4 GB for VoxCPM2 2B), triggering Android lmkd SIGKILL. Keep
    // unfused zero-copy mmap enabled unless explicitly opted in.
    const char * enable_v = std::getenv("VOICECLI_ENABLE_FUSED_WEIGHTS");
    return (enable_v && enable_v[0] != '\0' && enable_v[0] != '0');
#else
    const char * v = std::getenv("VOICECLI_DISABLE_FUSED_WEIGHTS");
    return !(v && v[0] != '\0' && v[0] != '0');
#endif
}

bool vae_force_f32_enabled() {
    const char * v = std::getenv("VOICECLI_VAE_F32");
    return (v && v[0] != '\0' && v[0] != '0');
}

enum ggml_type resolve_locdit_promote_type(bool is_cpu_backend) {
    if (!is_cpu_backend) {
        return GGML_TYPE_COUNT;
    }
    const char * f16_env = std::getenv("VOICECLI_DIT_F16");
    if (f16_env && f16_env[0] != '\0' && f16_env[0] != '0') {
        return GGML_TYPE_F16;
    }
    const char * bf16_env = std::getenv("VOICECLI_DIT_BF16");
    if (bf16_env && bf16_env[0] != '\0' && bf16_env[0] != '0') {
        return GGML_TYPE_BF16;
    }
    return GGML_TYPE_COUNT;
}

bool extract_embedded_files(
    struct gguf_context * ctx,
    std::string & config_json,
    std::string & tokenizer_json,
    std::string & tokenizer_config_json,
    std::string & err) {
    const int64_t names_id = gguf_find_key(ctx, "audiocpp.embedded_files.names");
    const int64_t offsets_id = gguf_find_key(ctx, "audiocpp.embedded_files.offsets");
    const int64_t data_id = gguf_find_key(ctx, "audiocpp.embedded_files.data");
    if (names_id < 0 || offsets_id < 0 || data_id < 0) {
        err = "VoxCPM2 GGUF missing audiocpp.embedded_files metadata";
        return false;
    }

    const size_t n_files = gguf_get_arr_n(ctx, names_id);
    const size_t n_offsets = gguf_get_arr_n(ctx, offsets_id);
    const size_t data_bytes = gguf_get_arr_n(ctx, data_id);
    if (n_offsets != n_files + 1) {
        err = "Invalid audiocpp.embedded_files.offsets length";
        return false;
    }

    const uint64_t * offsets = static_cast<const uint64_t *>(gguf_get_arr_data(ctx, offsets_id));
    const uint8_t * blob = static_cast<const uint8_t *>(gguf_get_arr_data(ctx, data_id));
    if (!offsets || !blob) {
        err = "Null embedded_files arrays in GGUF";
        return false;
    }

    for (size_t i = 0; i < n_files; ++i) {
        const char * name = gguf_get_arr_str(ctx, names_id, i);
        if (!name) continue;
        const uint64_t s = offsets[i];
        const uint64_t e = offsets[i + 1];
        if (e < s || e > data_bytes) {
            err = "Corrupt embedded_files offset in GGUF";
            return false;
        }
        const std::string_view slice(reinterpret_cast<const char *>(blob + s), static_cast<size_t>(e - s));
        if (std::strcmp(name, "config.json") == 0) {
            config_json.assign(slice);
        } else if (std::strcmp(name, "tokenizer.json") == 0) {
            tokenizer_json.assign(slice);
        } else if (std::strcmp(name, "tokenizer_config.json") == 0) {
            tokenizer_config_json.assign(slice);
        }
    }

    if (config_json.empty()) {
        err = "config.json not found in VoxCPM2 GGUF embedded_files";
        return false;
    }
    return true;
}

void parse_f32_array(const json::Value * arr, std::vector<float> & out) {
    out.clear();
    if (!arr || arr->type != json::Value::Array) return;
    out.reserve(arr->arr_val.size());
    for (const auto & v : arr->arr_val) {
        out.push_back(static_cast<float>(v.as_f64()));
    }
}

void parse_i32_array(const json::Value * arr, std::vector<int32_t> & out) {
    out.clear();
    if (!arr || arr->type != json::Value::Array) return;
    out.reserve(arr->arr_val.size());
    for (const auto & v : arr->arr_val) {
        out.push_back(static_cast<int32_t>(v.as_i64()));
    }
}

struct GgufTensorMeta {
    int64_t idx = -1;
    enum ggml_type type = GGML_TYPE_F32;
    size_t offset = 0;
    size_t size = 0;
    int64_t ne[4] = {1, 1, 1, 1};
    int32_t n_dims = 0;
    int64_t nelements = 0;
};

using TensorMetaMap = std::unordered_map<std::string, GgufTensorMeta>;

inline void advise_tensor_dontneed(
    const qwen3_tts::MappedFile * mapped,
    size_t data_offset,
    const GgufTensorMeta & meta) {
    if (mapped) {
        mapped->advise_dontneed(data_offset + meta.offset, meta.size);
    }
}

bool read_tensor_bytes(
    const GgufTensorMeta & meta,
    size_t data_offset,
    const qwen3_tts::MappedFile * mapped,
    FILE * fp,
    std::vector<uint8_t> & dst,
    std::string & err) {
    dst.resize(meta.size);
    if (mapped && mapped->data()) {
        if (data_offset + meta.offset + meta.size > mapped->size()) {
            err = "Tensor byte range exceeds GGUF size";
            return false;
        }
        std::memcpy(dst.data(), mapped->data() + data_offset + meta.offset, meta.size);
        return true;
    }
    if (!fp) {
        err = "No file handle or mmap for reading GGUF tensor";
        return false;
    }
    if (std::fseek(fp, static_cast<long>(data_offset + meta.offset), SEEK_SET) != 0) {
        err = "fseek failed reading GGUF tensor";
        return false;
    }
    if (std::fread(dst.data(), 1, meta.size, fp) != meta.size) {
        err = "fread failed reading GGUF tensor";
        return false;
    }
    return true;
}

bool read_tensor_as_f32(
    const GgufTensorMeta & meta,
    size_t data_offset,
    const qwen3_tts::MappedFile * mapped,
    FILE * fp,
    std::vector<float> & dst,
    std::string & err) {
    dst.resize(static_cast<size_t>(meta.nelements));
    if (mapped && mapped->data()) {
        if (data_offset + meta.offset + meta.size > mapped->size()) {
            err = "Tensor byte range exceeds GGUF size";
            return false;
        }
        const void * ptr = mapped->data() + data_offset + meta.offset;
        if (!qwen3_tts::convert_tensor_bytes_to_f32(meta.type, ptr, dst.data(), meta.nelements)) {
            err = "Unsupported tensor type conversion to F32";
            return false;
        }
        return true;
    }
    std::vector<uint8_t> raw;
    if (!read_tensor_bytes(meta, data_offset, nullptr, fp, raw, err)) {
        return false;
    }
    if (!qwen3_tts::convert_tensor_bytes_to_f32(meta.type, raw.data(), dst.data(), meta.nelements)) {
        err = "Unsupported tensor type conversion to F32";
        return false;
    }
    return true;
}

bool read_tensor_slice_as_f32(
    const GgufTensorMeta & meta,
    int64_t elem_offset,
    int64_t n_elems,
    size_t data_offset,
    const qwen3_tts::MappedFile * mapped,
    FILE * fp,
    std::vector<float> & dst,
    std::vector<uint8_t> & raw_scratch,
    std::string & err) {
    if (elem_offset < 0 || n_elems < 0 || elem_offset + n_elems > meta.nelements) {
        err = "Tensor slice out of bounds";
        return false;
    }
    dst.resize(static_cast<size_t>(n_elems));
    if (n_elems == 0) {
        return true;
    }
    if (ggml_blck_size(meta.type) == 1) {
        const size_t elem_sz = ggml_type_size(meta.type);
        const size_t byte_off = static_cast<size_t>(elem_offset) * elem_sz;
        const size_t byte_len = static_cast<size_t>(n_elems) * elem_sz;
        if (byte_off + byte_len > meta.size) {
            err = "Tensor slice byte range exceeds tensor size";
            return false;
        }
        if (mapped && mapped->data()) {
            if (data_offset + meta.offset + byte_off + byte_len > mapped->size()) {
                err = "Tensor slice byte range exceeds GGUF size";
                return false;
            }
            const void * ptr = mapped->data() + data_offset + meta.offset + byte_off;
            if (!qwen3_tts::convert_tensor_bytes_to_f32(meta.type, ptr, dst.data(), n_elems)) {
                err = "Unsupported tensor slice type conversion to F32";
                return false;
            }
            return true;
        }
        if (!fp) {
            err = "No file handle or mmap for reading GGUF tensor slice";
            return false;
        }
        raw_scratch.resize(byte_len);
        if (std::fseek(fp, static_cast<long>(data_offset + meta.offset + byte_off), SEEK_SET) != 0 ||
            std::fread(raw_scratch.data(), 1, byte_len, fp) != byte_len) {
            err = "fread failed reading GGUF tensor slice";
            return false;
        }
        if (!qwen3_tts::convert_tensor_bytes_to_f32(meta.type, raw_scratch.data(), dst.data(), n_elems)) {
            err = "Unsupported tensor slice type conversion to F32";
            return false;
        }
        return true;
    }

    std::vector<float> full;
    if (!read_tensor_as_f32(meta, data_offset, mapped, fp, full, err)) {
        return false;
    }
    std::memcpy(dst.data(),
                full.data() + static_cast<size_t>(elem_offset),
                static_cast<size_t>(n_elems) * sizeof(float));
    return true;
}

bool fold_weight_norm(
    const TensorMetaMap & tmap,
    const std::string & prefix,
    int32_t dim0,
    int32_t dim1,
    int32_t kernel,
    size_t data_offset,
    const qwen3_tts::MappedFile * mapped,
    FILE * fp,
    std::vector<float> & out_w,
    std::vector<float> * out_bias,
    std::string & err) {
    auto it_g = tmap.find(prefix + ".weight_g");
    auto it_v = tmap.find(prefix + ".weight_v");
    if (it_g == tmap.end() || it_v == tmap.end()) {
        err = "Missing AudioVAE weight_g/weight_v for " + prefix;
        return false;
    }
    const int64_t expected_v = static_cast<int64_t>(dim0) * dim1 * kernel;
    if (it_g->second.nelements != dim0 || it_v->second.nelements != expected_v) {
        err = "AudioVAE weight shape mismatch at " + prefix;
        return false;
    }

    std::vector<float> wg, wv;
    if (!read_tensor_as_f32(it_g->second, data_offset, mapped, fp, wg, err) ||
        !read_tensor_as_f32(it_v->second, data_offset, mapped, fp, wv, err)) {
        return false;
    }
    advise_tensor_dontneed(mapped, data_offset, it_g->second);
    advise_tensor_dontneed(mapped, data_offset, it_v->second);

    out_w.resize(static_cast<size_t>(expected_v));
    const int64_t inner = static_cast<int64_t>(dim1) * kernel;
    for (int32_t d0 = 0; d0 < dim0; ++d0) {
        const size_t base = static_cast<size_t>(d0) * static_cast<size_t>(inner);
        double norm_sq = 0.0;
        for (int64_t j = 0; j < inner; ++j) {
            const double val = wv[base + static_cast<size_t>(j)];
            norm_sq += val * val;
        }
        const float denom = static_cast<float>(std::sqrt(norm_sq));
        const float scale = (denom > 1e-12f) ? (wg[static_cast<size_t>(d0)] / denom) : 0.0f;
        for (int64_t j = 0; j < inner; ++j) {
            out_w[base + static_cast<size_t>(j)] = wv[base + static_cast<size_t>(j)] * scale;
        }
    }

    if (out_bias) {
        auto it_b = tmap.find(prefix + ".bias");
        if (it_b != tmap.end()) {
            if (!read_tensor_as_f32(it_b->second, data_offset, mapped, fp, *out_bias, err)) {
                return false;
            }
            advise_tensor_dontneed(mapped, data_offset, it_b->second);
        } else {
            out_bias->assign(static_cast<size_t>(dim0), 0.0f);
        }
    }
    return true;
}

bool stream_fold_conv1d_to_tensor(
    const TensorMetaMap & tmap,
    const std::string & prefix,
    int32_t in_ch,
    int32_t out_ch,
    int32_t k,
    size_t data_offset,
    const qwen3_tts::MappedFile * mapped,
    FILE * fp,
    struct ggml_tensor * dst_tensor,
    std::vector<float> * out_bias,
    std::string & err) {
    auto it_g = tmap.find(prefix + ".weight_g");
    auto it_v = tmap.find(prefix + ".weight_v");
    if (it_g == tmap.end() || it_v == tmap.end()) {
        err = "Missing AudioVAE weight_g/weight_v for " + prefix;
        return false;
    }
    const int64_t inner = static_cast<int64_t>(in_ch) * k;
    const int64_t expected_v = static_cast<int64_t>(out_ch) * inner;
    if (it_g->second.nelements != out_ch || it_v->second.nelements != expected_v) {
        err = "AudioVAE weight shape mismatch at " + prefix;
        return false;
    }
    if (!dst_tensor || dst_tensor->ne[0] != inner || dst_tensor->ne[1] != out_ch) {
        err = "AudioVAE destination tensor shape mismatch at " + prefix;
        return false;
    }

    std::vector<float> wg;
    if (!read_tensor_as_f32(it_g->second, data_offset, mapped, fp, wg, err)) {
        return false;
    }
    advise_tensor_dontneed(mapped, data_offset, it_g->second);

    if (out_bias) {
        auto it_b = tmap.find(prefix + ".bias");
        if (it_b != tmap.end()) {
            if (!read_tensor_as_f32(it_b->second, data_offset, mapped, fp, *out_bias, err)) {
                return false;
            }
            advise_tensor_dontneed(mapped, data_offset, it_b->second);
        } else {
            out_bias->assign(static_cast<size_t>(out_ch), 0.0f);
        }
    }

    const bool dst_is_f16 = (dst_tensor->type == GGML_TYPE_F16);
    const bool dst_is_host =
        dst_tensor->buffer && ggml_backend_buffer_is_host(dst_tensor->buffer) && dst_tensor->data != nullptr;
    const size_t row_stride_bytes = static_cast<size_t>(dst_tensor->nb[1]);

    std::vector<float> row_v;
    std::vector<float> row_gemm(static_cast<size_t>(inner));
    std::vector<ggml_fp16_t> row_f16(dst_is_f16 && !dst_is_host ? static_cast<size_t>(inner) : 0);
    std::vector<uint8_t> raw_scratch;

    for (int32_t oc = 0; oc < out_ch; ++oc) {
        const int64_t elem_off = static_cast<int64_t>(oc) * inner;
        if (!read_tensor_slice_as_f32(it_v->second, elem_off, inner, data_offset, mapped, fp,
                                      row_v, raw_scratch, err)) {
            return false;
        }
        double norm_sq = 0.0;
        for (int64_t j = 0; j < inner; ++j) {
            const double val = row_v[static_cast<size_t>(j)];
            norm_sq += val * val;
        }
        const float denom = static_cast<float>(std::sqrt(norm_sq));
        const float scale = (denom > 1e-12f) ? (wg[static_cast<size_t>(oc)] / denom) : 0.0f;

        // Reorder [in_ch, k] -> [k, in_ch] so im2col matches GGML mul_mat layout
        for (int32_t ki = 0; ki < k; ++ki) {
            for (int32_t ic = 0; ic < in_ch; ++ic) {
                const size_t src_idx = static_cast<size_t>(ic) * k + ki;
                const size_t dst_idx = static_cast<size_t>(ki) * in_ch + ic;
                row_gemm[dst_idx] = row_v[src_idx] * scale;
            }
        }

        const size_t dst_byte_off = static_cast<size_t>(oc) * row_stride_bytes;
        if (dst_is_host) {
            uint8_t * dst_row = static_cast<uint8_t *>(dst_tensor->data) + dst_byte_off;
            if (dst_is_f16) {
                ggml_fp32_to_fp16_row(row_gemm.data(), reinterpret_cast<ggml_fp16_t *>(dst_row), inner);
            } else {
                std::memcpy(dst_row, row_gemm.data(), static_cast<size_t>(inner) * sizeof(float));
            }
        } else {
            if (dst_is_f16) {
                ggml_fp32_to_fp16_row(row_gemm.data(), row_f16.data(), inner);
                ggml_backend_tensor_set(dst_tensor, row_f16.data(), dst_byte_off,
                                        static_cast<size_t>(inner) * sizeof(ggml_fp16_t));
            } else {
                ggml_backend_tensor_set(dst_tensor, row_gemm.data(), dst_byte_off,
                                        static_cast<size_t>(inner) * sizeof(float));
            }
        }
    }

    advise_tensor_dontneed(mapped, data_offset, it_v->second);
    return true;
}

bool stream_fold_conv_transpose1d_to_tensor(
    const TensorMetaMap & tmap,
    const std::string & prefix,
    int32_t in_ch,
    int32_t out_ch,
    int32_t k,
    size_t data_offset,
    const qwen3_tts::MappedFile * mapped,
    FILE * fp,
    struct ggml_tensor * dst_tensor,
    std::vector<float> * out_bias,
    std::string & err) {
    auto it_g = tmap.find(prefix + ".weight_g");
    auto it_v = tmap.find(prefix + ".weight_v");
    if (it_g == tmap.end() || it_v == tmap.end()) {
        err = "Missing AudioVAE weight_g/weight_v for " + prefix;
        return false;
    }
    const int64_t inner = static_cast<int64_t>(out_ch) * k;
    const int64_t expected_v = static_cast<int64_t>(in_ch) * inner;
    if (it_g->second.nelements != in_ch || it_v->second.nelements != expected_v) {
        err = "AudioVAE transpose weight shape mismatch at " + prefix;
        return false;
    }
    if (!dst_tensor || dst_tensor->ne[0] != in_ch || dst_tensor->ne[1] != inner) {
        err = "AudioVAE transpose destination tensor shape mismatch at " + prefix;
        return false;
    }

    std::vector<float> wg;
    if (!read_tensor_as_f32(it_g->second, data_offset, mapped, fp, wg, err)) {
        return false;
    }
    advise_tensor_dontneed(mapped, data_offset, it_g->second);

    if (out_bias) {
        auto it_b = tmap.find(prefix + ".bias");
        if (it_b != tmap.end()) {
            if (!read_tensor_as_f32(it_b->second, data_offset, mapped, fp, *out_bias, err)) {
                return false;
            }
            advise_tensor_dontneed(mapped, data_offset, it_b->second);
        } else {
            out_bias->assign(static_cast<size_t>(out_ch), 0.0f);
        }
    }

    const bool dst_is_f16 = (dst_tensor->type == GGML_TYPE_F16);
    const bool dst_is_host =
        dst_tensor->buffer && ggml_backend_buffer_is_host(dst_tensor->buffer) && dst_tensor->data != nullptr;
    const size_t row_stride_bytes = static_cast<size_t>(dst_tensor->nb[1]);
    const size_t elem_size = dst_is_f16 ? sizeof(ggml_fp16_t) : sizeof(float);

    constexpr int32_t kTileInCh = 64;
    std::vector<float> tile_v;
    std::vector<float> out_tile_f32(static_cast<size_t>(kTileInCh));
    std::vector<ggml_fp16_t> out_tile_f16(dst_is_f16 && !dst_is_host ? static_cast<size_t>(kTileInCh) : 0);
    std::vector<uint8_t> raw_scratch;

    for (int32_t ic0 = 0; ic0 < in_ch; ic0 += kTileInCh) {
        const int32_t B = std::min<int32_t>(kTileInCh, in_ch - ic0);
        const int64_t elem_off = static_cast<int64_t>(ic0) * inner;
        const int64_t elem_cnt = static_cast<int64_t>(B) * inner;
        if (!read_tensor_slice_as_f32(it_v->second, elem_off, elem_cnt, data_offset, mapped, fp,
                                      tile_v, raw_scratch, err)) {
            return false;
        }

        // Fold weight_norm in-place per input channel in this tile (peak <= 4 MiB)
        for (int32_t b = 0; b < B; ++b) {
            float * ic_ptr = tile_v.data() + static_cast<size_t>(b) * static_cast<size_t>(inner);
            double norm_sq = 0.0;
            for (int64_t j = 0; j < inner; ++j) {
                const double val = ic_ptr[j];
                norm_sq += val * val;
            }
            const float denom = static_cast<float>(std::sqrt(norm_sq));
            const float scale = (denom > 1e-12f) ? (wg[static_cast<size_t>(ic0 + b)] / denom) : 0.0f;
            for (int64_t j = 0; j < inner; ++j) {
                ic_ptr[j] *= scale;
            }
        }

        // Transpose PyTorch [in_ch, out_ch, k] -> GGML W_gemm [in_ch, k * out_ch]
        for (int32_t ki = 0; ki < k; ++ki) {
            for (int32_t oc = 0; oc < out_ch; ++oc) {
                const size_t dst_row = static_cast<size_t>(ki) * out_ch + oc;
                for (int32_t b = 0; b < B; ++b) {
                    const size_t src_idx = (static_cast<size_t>(b) * out_ch + oc) * k + ki;
                    out_tile_f32[static_cast<size_t>(b)] = tile_v[src_idx];
                }
                const size_t dst_byte_off = dst_row * row_stride_bytes + static_cast<size_t>(ic0) * elem_size;
                if (dst_is_host) {
                    uint8_t * dst_ptr = static_cast<uint8_t *>(dst_tensor->data) + dst_byte_off;
                    if (dst_is_f16) {
                        ggml_fp32_to_fp16_row(out_tile_f32.data(), reinterpret_cast<ggml_fp16_t *>(dst_ptr), B);
                    } else {
                        std::memcpy(dst_ptr, out_tile_f32.data(), static_cast<size_t>(B) * sizeof(float));
                    }
                } else {
                    if (dst_is_f16) {
                        ggml_fp32_to_fp16_row(out_tile_f32.data(), out_tile_f16.data(), B);
                        ggml_backend_tensor_set(dst_tensor, out_tile_f16.data(), dst_byte_off,
                                                static_cast<size_t>(B) * sizeof(ggml_fp16_t));
                    } else {
                        ggml_backend_tensor_set(dst_tensor, out_tile_f32.data(), dst_byte_off,
                                                static_cast<size_t>(B) * sizeof(float));
                    }
                }
            }
        }
    }

    advise_tensor_dontneed(mapped, data_offset, it_v->second);
    return true;
}

bool load_snake_alpha(
    const TensorMetaMap & tmap,
    const std::string & name,
    int32_t channels,
    size_t data_offset,
    const qwen3_tts::MappedFile * mapped,
    FILE * fp,
    std::vector<float> & alpha,
    std::vector<float> & inv_alpha,
    std::string & err) {
    auto it = tmap.find(name);
    if (it == tmap.end() || it->second.nelements != channels) {
        err = "Missing or invalid Snake1d alpha tensor: " + name;
        return false;
    }
    if (!read_tensor_as_f32(it->second, data_offset, mapped, fp, alpha, err)) {
        return false;
    }
    advise_tensor_dontneed(mapped, data_offset, it->second);
    inv_alpha.resize(static_cast<size_t>(channels));
    for (int32_t c = 0; c < channels; ++c) {
        inv_alpha[static_cast<size_t>(c)] = 1.0f / (alpha[static_cast<size_t>(c)] + 1e-9f);
    }
    return true;
}

bool load_dw_conv1d_host(
    const TensorMetaMap & tmap,
    VAEFoldedConv & c,
    const std::string & prefix,
    int32_t ch,
    int32_t k,
    int32_t dilation,
    int32_t pad_left,
    size_t data_offset,
    const qwen3_tts::MappedFile * mapped,
    FILE * fp,
    std::string & err) {
    c.in_ch = ch;
    c.out_ch = ch;
    c.kernel = k;
    c.stride = 1;
    c.dilation = dilation;
    c.pad_left = pad_left;
    c.depthwise = true;

    std::vector<float> raw_w;
    if (!fold_weight_norm(tmap, prefix, ch, 1, k, data_offset, mapped, fp, raw_w, &c.host_bias, err)) {
        return false;
    }
    // Transpose [ch, k] -> [k, ch] so inner channel loop is unit-stride SIMD
    c.host_dw_weight.resize(static_cast<size_t>(k) * ch);
    for (int32_t c_idx = 0; c_idx < ch; ++c_idx) {
        for (int32_t ki = 0; ki < k; ++ki) {
            c.host_dw_weight[static_cast<size_t>(ki) * ch + c_idx] =
                raw_w[static_cast<size_t>(c_idx) * k + ki];
        }
    }
    return true;
}

bool load_audiovae_encoder_from_tmap(
    const TensorMetaMap & tmap,
    const VoxCPM2AudioVAEConfig & vcfg,
    size_t data_offset,
    const qwen3_tts::MappedFile * mapped,
    FILE * fp,
    ggml_backend_t backend,
    AudioVAEWeights & out_vae_weights,
    std::string & err) {
    free_audiovae_encoder_weights(out_vae_weights);

    ggml_backend_dev_t device = backend ? ggml_backend_get_device(backend) : nullptr;
    const bool is_cpu_backend = device && ggml_backend_dev_type(device) == GGML_BACKEND_DEVICE_TYPE_CPU;
    const enum ggml_type vae_gemm_type = (is_cpu_backend && !vae_force_f32_enabled()) ? GGML_TYPE_F16 : GGML_TYPE_F32;

    const size_t n_blocks = vcfg.encoder_rates.size();
    const size_t n_enc_tensors = 1 + n_blocks * 4 + 1;
    struct ggml_init_params enc_init_p = { (n_enc_tensors + 4) * ggml_tensor_overhead(), nullptr, true };
    out_vae_weights.enc_ctx = ggml_init(enc_init_p);
    if (!out_vae_weights.enc_ctx) {
        err = "Failed to initialize GGML context for AudioVAE encoder";
        return false;
    }

    // 1. Pre-create encoder GGML tensors and allocate backend buffer upfront
    out_vae_weights.enc_first.in_ch = 1;
    out_vae_weights.enc_first.out_ch = vcfg.encoder_dim;
    out_vae_weights.enc_first.kernel = 7;
    out_vae_weights.enc_first.stride = 1;
    out_vae_weights.enc_first.dilation = 1;
    out_vae_weights.enc_first.pad_left = 6;
    out_vae_weights.enc_first.depthwise = false;
    out_vae_weights.enc_first.w_gemm = ggml_new_tensor_2d(
        out_vae_weights.enc_ctx, vae_gemm_type, 7, vcfg.encoder_dim);

    out_vae_weights.enc_blocks.resize(n_blocks);
    int32_t cur_dim = vcfg.encoder_dim;
    const int32_t dilations[3] = {1, 3, 9};
    for (size_t bi = 0; bi < n_blocks; ++bi) {
        auto & blk = out_vae_weights.enc_blocks[bi];
        const int32_t stride = vcfg.encoder_rates[bi];
        const int32_t next_dim = cur_dim * 2;
        blk.input_ch = cur_dim;
        blk.output_ch = next_dim;
        blk.stride = stride;
        blk.res_units.resize(3);
        for (int r = 0; r < 3; ++r) {
            auto & c2 = blk.res_units[static_cast<size_t>(r)].conv2;
            c2.in_ch = cur_dim;
            c2.out_ch = cur_dim;
            c2.kernel = 1;
            c2.stride = 1;
            c2.dilation = 1;
            c2.pad_left = 0;
            c2.depthwise = false;
            c2.w_gemm = ggml_new_tensor_2d(out_vae_weights.enc_ctx, vae_gemm_type, cur_dim, cur_dim);
        }
        blk.downsample.in_ch = cur_dim;
        blk.downsample.out_ch = next_dim;
        blk.downsample.kernel = 2 * stride;
        blk.downsample.stride = stride;
        blk.downsample.dilation = 1;
        blk.downsample.pad_left = ((stride + 1) / 2) * 2 - (stride % 2);
        blk.downsample.depthwise = false;
        blk.downsample.w_gemm = ggml_new_tensor_2d(
            out_vae_weights.enc_ctx,
            vae_gemm_type,
            static_cast<int64_t>(blk.downsample.kernel) * cur_dim,
            next_dim);
        cur_dim = next_dim;
    }

    out_vae_weights.enc_fc_mu.in_ch = cur_dim;
    out_vae_weights.enc_fc_mu.out_ch = vcfg.latent_dim;
    out_vae_weights.enc_fc_mu.kernel = 3;
    out_vae_weights.enc_fc_mu.stride = 1;
    out_vae_weights.enc_fc_mu.dilation = 1;
    out_vae_weights.enc_fc_mu.pad_left = 2;
    out_vae_weights.enc_fc_mu.depthwise = false;
    out_vae_weights.enc_fc_mu.w_gemm = ggml_new_tensor_2d(
        out_vae_weights.enc_ctx, vae_gemm_type, static_cast<int64_t>(3) * cur_dim, vcfg.latent_dim);

    out_vae_weights.enc_buffer = ggml_backend_alloc_ctx_tensors(out_vae_weights.enc_ctx, backend);
    if (!out_vae_weights.enc_buffer) {
        free_audiovae_encoder_weights(out_vae_weights);
        err = "Failed to allocate AudioVAE encoder backend buffer";
        return false;
    }
    ggml_backend_buffer_set_usage(out_vae_weights.enc_buffer, GGML_BACKEND_BUFFER_USAGE_WEIGHTS);

    // 2. Stream-fold weights row-by-row directly into enc_buffer & evict source mmap pages
    if (!stream_fold_conv1d_to_tensor(
            tmap, "audiovae_weights/encoder.block.0",
            1, vcfg.encoder_dim, 7, data_offset, mapped, fp,
            out_vae_weights.enc_first.w_gemm, &out_vae_weights.enc_first.host_bias, err)) {
        free_audiovae_encoder_weights(out_vae_weights);
        return false;
    }

    for (size_t bi = 0; bi < n_blocks; ++bi) {
        auto & blk = out_vae_weights.enc_blocks[bi];
        const std::string bpref = "audiovae_weights/encoder.block." + std::to_string(bi + 1) + ".block";
        for (int r = 0; r < 3; ++r) {
            auto & ru = blk.res_units[static_cast<size_t>(r)];
            const std::string rpref = bpref + "." + std::to_string(r) + ".block";
            const int32_t d = dilations[r];
            const int32_t pad = ((7 - 1) * d) / 2 * 2;
            if (!load_snake_alpha(tmap, rpref + ".0.alpha", blk.input_ch, data_offset, mapped, fp,
                                  ru.alpha1, ru.inv_alpha1, err) ||
                !load_dw_conv1d_host(tmap, ru.conv1, rpref + ".1", blk.input_ch, 7, d, pad,
                                     data_offset, mapped, fp, err) ||
                !load_snake_alpha(tmap, rpref + ".2.alpha", blk.input_ch, data_offset, mapped, fp,
                                  ru.alpha2, ru.inv_alpha2, err) ||
                !stream_fold_conv1d_to_tensor(tmap, rpref + ".3", blk.input_ch, blk.input_ch, 1,
                                              data_offset, mapped, fp, ru.conv2.w_gemm, &ru.conv2.host_bias, err)) {
                free_audiovae_encoder_weights(out_vae_weights);
                return false;
            }
        }
        if (!load_snake_alpha(tmap, bpref + ".3.alpha", blk.input_ch, data_offset, mapped, fp,
                              blk.snake_alpha, blk.snake_inv_alpha, err) ||
            !stream_fold_conv1d_to_tensor(tmap, bpref + ".4", blk.input_ch, blk.output_ch,
                                          blk.downsample.kernel, data_offset, mapped, fp,
                                          blk.downsample.w_gemm, &blk.downsample.host_bias, err)) {
            free_audiovae_encoder_weights(out_vae_weights);
            return false;
        }
    }

    if (!stream_fold_conv1d_to_tensor(
            tmap, "audiovae_weights/encoder.fc_mu",
            cur_dim, vcfg.latent_dim, 3, data_offset, mapped, fp,
            out_vae_weights.enc_fc_mu.w_gemm, &out_vae_weights.enc_fc_mu.host_bias, err)) {
        free_audiovae_encoder_weights(out_vae_weights);
        return false;
    }

    out_vae_weights.encoder_loaded = true;
    return true;
}

bool load_audiovae_decoder_from_tmap(
    const TensorMetaMap & tmap,
    const VoxCPM2AudioVAEConfig & vcfg,
    size_t data_offset,
    const qwen3_tts::MappedFile * mapped,
    FILE * fp,
    ggml_backend_t backend,
    AudioVAEWeights & out_vae_weights,
    std::string & err) {
    free_audiovae_decoder_weights(out_vae_weights);

    ggml_backend_dev_t device = backend ? ggml_backend_get_device(backend) : nullptr;
    const bool is_cpu_backend = device && ggml_backend_dev_type(device) == GGML_BACKEND_DEVICE_TYPE_CPU;
    const enum ggml_type vae_gemm_type = (is_cpu_backend && !vae_force_f32_enabled()) ? GGML_TYPE_F16 : GGML_TYPE_F32;

    int32_t sr_idx = 0;
    for (int32_t b : vcfg.sr_bin_boundaries) {
        if (vcfg.out_sample_rate > b) ++sr_idx;
    }

    const int32_t n_dec_blocks = static_cast<int32_t>(vcfg.decoder_rates.size());
    const size_t n_dec_tensors = 1 + static_cast<size_t>(n_dec_blocks) * 4;
    struct ggml_init_params dec_init_p = { (n_dec_tensors + 4) * ggml_tensor_overhead(), nullptr, true };
    out_vae_weights.dec_ctx = ggml_init(dec_init_p);
    if (!out_vae_weights.dec_ctx) {
        err = "Failed to initialize GGML context for AudioVAE decoder";
        return false;
    }

    // 1. Pre-create decoder GGML tensors and allocate backend buffer upfront
    out_vae_weights.dec_first_pw.in_ch = vcfg.latent_dim;
    out_vae_weights.dec_first_pw.out_ch = vcfg.decoder_dim;
    out_vae_weights.dec_first_pw.kernel = 1;
    out_vae_weights.dec_first_pw.stride = 1;
    out_vae_weights.dec_first_pw.dilation = 1;
    out_vae_weights.dec_first_pw.pad_left = 0;
    out_vae_weights.dec_first_pw.depthwise = false;
    out_vae_weights.dec_first_pw.w_gemm = ggml_new_tensor_2d(
        out_vae_weights.dec_ctx, vae_gemm_type, vcfg.latent_dim, vcfg.decoder_dim);

    out_vae_weights.dec_blocks.resize(static_cast<size_t>(n_dec_blocks));
    for (int32_t bi = 0; bi < n_dec_blocks; ++bi) {
        auto & blk = out_vae_weights.dec_blocks[static_cast<size_t>(bi)];
        const int32_t stride = vcfg.decoder_rates[static_cast<size_t>(bi)];
        const int32_t in_ch = vcfg.decoder_dim >> bi;
        const int32_t out_ch = vcfg.decoder_dim >> (bi + 1);
        const int32_t k = 2 * stride;
        blk.input_ch = in_ch;
        blk.output_ch = out_ch;
        blk.stride = stride;

        blk.upsample.in_ch = in_ch;
        blk.upsample.out_ch = out_ch;
        blk.upsample.kernel = k;
        blk.upsample.stride = stride;
        blk.upsample.dilation = 1;
        blk.upsample.depthwise = false;
        blk.upsample.w_gemm = ggml_new_tensor_2d(
            out_vae_weights.dec_ctx, vae_gemm_type, in_ch, static_cast<int64_t>(k) * out_ch);

        blk.res_units.resize(3);
        for (int r = 0; r < 3; ++r) {
            auto & c2 = blk.res_units[static_cast<size_t>(r)].conv2;
            c2.in_ch = out_ch;
            c2.out_ch = out_ch;
            c2.kernel = 1;
            c2.stride = 1;
            c2.dilation = 1;
            c2.pad_left = 0;
            c2.depthwise = false;
            c2.w_gemm = ggml_new_tensor_2d(out_vae_weights.dec_ctx, vae_gemm_type, out_ch, out_ch);
        }
    }

    out_vae_weights.dec_buffer = ggml_backend_alloc_ctx_tensors(out_vae_weights.dec_ctx, backend);
    if (!out_vae_weights.dec_buffer) {
        free_audiovae_decoder_weights(out_vae_weights);
        err = "Failed to allocate AudioVAE decoder backend buffer";
        return false;
    }
    ggml_backend_buffer_set_usage(out_vae_weights.dec_buffer, GGML_BACKEND_BUFFER_USAGE_WEIGHTS);

    // 2. Stream-fold decoder weights row/tile-by-row directly into dec_buffer
    if (!load_dw_conv1d_host(tmap, out_vae_weights.dec_first_dw, "audiovae_weights/decoder.model.0",
                             vcfg.latent_dim, 7, 1, 6, data_offset, mapped, fp, err) ||
        !stream_fold_conv1d_to_tensor(tmap, "audiovae_weights/decoder.model.1",
                                      vcfg.latent_dim, vcfg.decoder_dim, 1, data_offset, mapped, fp,
                                      out_vae_weights.dec_first_pw.w_gemm,
                                      &out_vae_weights.dec_first_pw.host_bias, err)) {
        free_audiovae_decoder_weights(out_vae_weights);
        return false;
    }

    const int32_t dilations[3] = {1, 3, 9};
    for (int32_t bi = 0; bi < n_dec_blocks; ++bi) {
        auto & blk = out_vae_weights.dec_blocks[static_cast<size_t>(bi)];
        const int32_t model_idx = bi + 2;
        const std::string sr_pref = "audiovae_weights/decoder.sr_cond_model." + std::to_string(model_idx);
        auto it_sc = tmap.find(sr_pref + ".scale_embed.weight");
        auto it_bi = tmap.find(sr_pref + ".bias_embed.weight");
        if (it_sc != tmap.end() && it_bi != tmap.end()) {
            std::vector<float> all_sc, all_bi;
            if (!read_tensor_as_f32(it_sc->second, data_offset, mapped, fp, all_sc, err) ||
                !read_tensor_as_f32(it_bi->second, data_offset, mapped, fp, all_bi, err)) {
                free_audiovae_decoder_weights(out_vae_weights);
                return false;
            }
            advise_tensor_dontneed(mapped, data_offset, it_sc->second);
            advise_tensor_dontneed(mapped, data_offset, it_bi->second);
            const int32_t n_rows = static_cast<int32_t>(it_sc->second.ne[1]);
            const int32_t clamped_sr = std::min(std::max(sr_idx, 0), std::max(0, n_rows - 1));
            const size_t off = static_cast<size_t>(clamped_sr) * blk.input_ch;
            blk.sr_scale.assign(all_sc.begin() + off, all_sc.begin() + off + blk.input_ch);
            blk.sr_bias.assign(all_bi.begin() + off, all_bi.begin() + off + blk.input_ch);
        }

        const std::string bpref = "audiovae_weights/decoder.model." + std::to_string(model_idx) + ".block";
        if (!load_snake_alpha(tmap, bpref + ".0.alpha", blk.input_ch, data_offset, mapped, fp,
                              blk.snake_alpha, blk.snake_inv_alpha, err) ||
            !stream_fold_conv_transpose1d_to_tensor(
                tmap, bpref + ".1", blk.input_ch, blk.output_ch, blk.upsample.kernel,
                data_offset, mapped, fp, blk.upsample.w_gemm, &blk.upsample.host_bias, err)) {
            free_audiovae_decoder_weights(out_vae_weights);
            return false;
        }

        for (int r = 0; r < 3; ++r) {
            auto & ru = blk.res_units[static_cast<size_t>(r)];
            const std::string rpref = bpref + "." + std::to_string(r + 2) + ".block";
            const int32_t d = dilations[r];
            const int32_t pad = ((7 - 1) * d) / 2 * 2;
            if (!load_snake_alpha(tmap, rpref + ".0.alpha", blk.output_ch, data_offset, mapped, fp,
                                  ru.alpha1, ru.inv_alpha1, err) ||
                !load_dw_conv1d_host(tmap, ru.conv1, rpref + ".1", blk.output_ch, 7, d, pad,
                                     data_offset, mapped, fp, err) ||
                !load_snake_alpha(tmap, rpref + ".2.alpha", blk.output_ch, data_offset, mapped, fp,
                                  ru.alpha2, ru.inv_alpha2, err) ||
                !stream_fold_conv1d_to_tensor(tmap, rpref + ".3", blk.output_ch, blk.output_ch, 1,
                                              data_offset, mapped, fp, ru.conv2.w_gemm, &ru.conv2.host_bias, err)) {
                free_audiovae_decoder_weights(out_vae_weights);
                return false;
            }
        }
    }

    const int32_t final_dim = vcfg.decoder_dim >> n_dec_blocks; // 32
    const std::string final_snake_name =
        "audiovae_weights/decoder.model." + std::to_string(n_dec_blocks + 2) + ".alpha";
    const std::string final_conv_name =
        "audiovae_weights/decoder.model." + std::to_string(n_dec_blocks + 3);
    if (!load_snake_alpha(tmap, final_snake_name, final_dim, data_offset, mapped, fp,
                          out_vae_weights.dec_final_alpha, out_vae_weights.dec_final_inv_alpha, err)) {
        free_audiovae_decoder_weights(out_vae_weights);
        return false;
    }

    out_vae_weights.dec_final_conv.in_ch = final_dim;
    out_vae_weights.dec_final_conv.out_ch = 1;
    out_vae_weights.dec_final_conv.kernel = 7;
    out_vae_weights.dec_final_conv.stride = 1;
    out_vae_weights.dec_final_conv.dilation = 1;
    out_vae_weights.dec_final_conv.pad_left = 6;
    std::vector<float> raw_final;
    if (!fold_weight_norm(tmap, final_conv_name, 1, final_dim, 7, data_offset, mapped, fp,
                          raw_final, &out_vae_weights.dec_final_conv.host_bias, err)) {
        free_audiovae_decoder_weights(out_vae_weights);
        return false;
    }
    out_vae_weights.dec_final_conv.host_dw_weight.resize(static_cast<size_t>(7) * final_dim);
    for (int32_t ki = 0; ki < 7; ++ki) {
        for (int32_t ic = 0; ic < final_dim; ++ic) {
            out_vae_weights.dec_final_conv.host_dw_weight[static_cast<size_t>(ki) * final_dim + ic] =
                raw_final[static_cast<size_t>(ic) * 7 + ki];
        }
    }

    out_vae_weights.decoder_loaded = true;
    return true;
}

void index_gguf_tensors(
    struct gguf_context * ctx,
    struct ggml_context * meta_ctx,
    TensorMetaMap & tmap,
    const char * prefix_filter) {
    const int64_t n_tensors = gguf_get_n_tensors(ctx);
    const int64_t tnames_id = gguf_find_key(ctx, "audiocpp.tensor_names");
    const bool have_full_names =
        (tnames_id >= 0 && gguf_get_arr_n(ctx, tnames_id) == static_cast<size_t>(n_tensors));
    const size_t prefix_len = prefix_filter ? std::strlen(prefix_filter) : 0;

    tmap.reserve(prefix_len > 0 ? 128 : static_cast<size_t>(n_tensors));
    for (int64_t i = 0; i < n_tensors; ++i) {
        const char * gguf_name = gguf_get_tensor_name(ctx, i);
        struct ggml_tensor * mt = ggml_get_tensor(meta_ctx, gguf_name);
        if (!mt) continue;
        const char * full_name = have_full_names ? gguf_get_arr_str(ctx, tnames_id, i) : gguf_name;
        if (!full_name || full_name[0] == '\0') full_name = gguf_name;
        if (prefix_len > 0 && std::strncmp(full_name, prefix_filter, prefix_len) != 0) {
            continue;
        }
        GgufTensorMeta m;
        m.idx = i;
        m.type = mt->type;
        m.offset = gguf_get_tensor_offset(ctx, i);
        m.size = gguf_get_tensor_size(ctx, i);
        m.n_dims = ggml_n_dims(mt);
        for (int d = 0; d < 4; ++d) m.ne[d] = mt->ne[d];
        m.nelements = ggml_nelements(mt);
        tmap.emplace(full_name, m);
    }
}

bool open_gguf_reader(
    const std::string & path,
    size_t data_offset,
    ggml_backend_t backend,
    bool & out_is_cpu_backend,
    ggml_backend_dev_t & out_device,
    std::shared_ptr<qwen3_tts::MappedFile> & out_mapped,
    FILE * & out_fp,
    std::string & err) {
    out_device = backend ? ggml_backend_get_device(backend) : nullptr;
    out_is_cpu_backend = out_device && ggml_backend_dev_type(out_device) == GGML_BACKEND_DEVICE_TYPE_CPU;
    out_mapped.reset();
    out_fp = nullptr;

    if (out_is_cpu_backend) {
        auto candidate = std::make_shared<qwen3_tts::MappedFile>();
        std::string map_err;
        if (candidate->open(path, map_err) && candidate->size() > data_offset) {
            out_mapped = std::move(candidate);
        }
    }
    if (!out_mapped) {
        out_fp = std::fopen(path.c_str(), "rb");
        if (!out_fp) {
            err = "Failed to open VoxCPM2 GGUF for reading: " + path;
            return false;
        }
    }
    return true;
}

} // namespace

bool parse_voxcpm2_config_json(std::string_view json_text, VoxCPM2Config & cfg, std::string & err) {
    json::Value root;
    if (!json::parse(json_text, root) || root.type != json::Value::Object) {
        err = "Failed to parse VoxCPM2 config.json";
        return false;
    }

    const std::string arch = root.opt_str("architecture");
    if (!arch.empty() && arch != "voxcpm2") {
        err = "Unexpected config architecture: " + arch;
        return false;
    }

    const json::Value * lm = root.find("lm_config");
    if (!lm || lm->type != json::Value::Object) {
        err = "Missing lm_config in config.json";
        return false;
    }

    cfg.bos_token_id = static_cast<int32_t>(lm->opt_i64("bos_token_id", 1));
    cfg.eos_token_id = static_cast<int32_t>(lm->opt_i64("eos_token_id", 2));
    cfg.lm.hidden_size = static_cast<int32_t>(lm->opt_i64("hidden_size", 2048));
    cfg.lm.intermediate_size = static_cast<int32_t>(lm->opt_i64("intermediate_size", 6144));
    cfg.lm.max_position_embeddings = static_cast<int32_t>(lm->opt_i64("max_position_embeddings", 32768));
    cfg.lm.num_attention_heads = static_cast<int32_t>(lm->opt_i64("num_attention_heads", 16));
    cfg.lm.num_hidden_layers = static_cast<int32_t>(lm->opt_i64("num_hidden_layers", 28));
    cfg.lm.num_key_value_heads = static_cast<int32_t>(lm->opt_i64("num_key_value_heads", 2));
    cfg.lm.kv_channels = static_cast<int32_t>(lm->opt_i64("kv_channels", cfg.lm.hidden_size / cfg.lm.num_attention_heads));
    cfg.lm.vocab_size = static_cast<int32_t>(lm->opt_i64("vocab_size", 73448));
    cfg.lm.rms_norm_eps = static_cast<float>(lm->opt_f64("rms_norm_eps", 1e-5));
    cfg.lm.rope_theta = static_cast<float>(lm->opt_f64("rope_theta", 10000.0));
    cfg.lm.use_mup = lm->opt_bool("use_mup", false);
    cfg.lm.scale_emb = static_cast<float>(lm->opt_f64("scale_emb", 12.0));
    cfg.lm.dim_model_base = static_cast<int32_t>(lm->opt_i64("dim_model_base", 256));
    cfg.lm.scale_depth = static_cast<float>(lm->opt_f64("scale_depth", 1.4));
    cfg.lm.no_rope = false;

    if (const json::Value * rs = lm->find("rope_scaling")) {
        cfg.lm.orig_max_position_embeddings = static_cast<int32_t>(
            rs->opt_i64("original_max_position_embeddings", cfg.lm.max_position_embeddings));
        parse_f32_array(rs->find("short_factor"), cfg.lm.rope_short_factor);
        parse_f32_array(rs->find("long_factor"), cfg.lm.rope_long_factor);
    }
    if (cfg.lm.rope_short_factor.empty()) {
        cfg.lm.rope_short_factor.assign(static_cast<size_t>(cfg.lm.kv_channels / 2), 1.0f);
    }

    cfg.patch_size = static_cast<int32_t>(root.opt_i64("patch_size", 4));
    cfg.feat_dim = static_cast<int32_t>(root.opt_i64("feat_dim", 64));
    cfg.fsq_latent_dim = static_cast<int32_t>(root.opt_i64("scalar_quantization_latent_dim", 512));
    cfg.fsq_scale = static_cast<int32_t>(root.opt_i64("scalar_quantization_scale", 9));
    cfg.max_length = static_cast<int32_t>(root.opt_i64("max_length", 8192));

    // Residual LM inherits lm_config with fewer layers & no_rope
    cfg.ralm = cfg.lm;
    cfg.ralm.num_hidden_layers = static_cast<int32_t>(root.opt_i64("residual_lm_num_layers", 8));
    cfg.ralm.no_rope = root.opt_bool("residual_lm_no_rope", true);
    cfg.ralm.vocab_size = 0;

    // Local encoder
    cfg.locenc = cfg.lm;
    cfg.locenc.vocab_size = 0;
    cfg.locenc.no_rope = false;
    if (const json::Value * ec = root.find("encoder_config")) {
        cfg.locenc.hidden_size = static_cast<int32_t>(ec->opt_i64("hidden_dim", 1024));
        cfg.locenc.intermediate_size = static_cast<int32_t>(ec->opt_i64("ffn_dim", 4096));
        cfg.locenc.num_attention_heads = static_cast<int32_t>(ec->opt_i64("num_heads", 16));
        cfg.locenc.num_hidden_layers = static_cast<int32_t>(ec->opt_i64("num_layers", 12));
        cfg.locenc.kv_channels = static_cast<int32_t>(ec->opt_i64("kv_channels", 128));
    }

    // Local DiT
    cfg.locdit = cfg.lm;
    cfg.locdit.vocab_size = 0;
    cfg.locdit.no_rope = false;
    if (const json::Value * dc = root.find("dit_config")) {
        cfg.locdit.hidden_size = static_cast<int32_t>(dc->opt_i64("hidden_dim", 1024));
        cfg.locdit.intermediate_size = static_cast<int32_t>(dc->opt_i64("ffn_dim", 4096));
        cfg.locdit.num_attention_heads = static_cast<int32_t>(dc->opt_i64("num_heads", 16));
        cfg.locdit.num_hidden_layers = static_cast<int32_t>(dc->opt_i64("num_layers", 12));
        cfg.locdit.kv_channels = static_cast<int32_t>(dc->opt_i64("kv_channels", 128));
        cfg.dit_mean_mode = dc->opt_bool("mean_mode", false);
        if (const json::Value * cfm = dc->find("cfm_config")) {
            cfg.cfm_sigma_min = static_cast<float>(cfm->opt_f64("sigma_min", 1e-6));
            cfg.cfm_inference_cfg_rate = static_cast<float>(cfm->opt_f64("inference_cfg_rate", 2.0));
        }
    }

    // AudioVAE V2
    if (const json::Value * vc = root.find("audio_vae_config")) {
        cfg.vae.encoder_dim = static_cast<int32_t>(vc->opt_i64("encoder_dim", 128));
        cfg.vae.latent_dim = static_cast<int32_t>(vc->opt_i64("latent_dim", 64));
        cfg.vae.decoder_dim = static_cast<int32_t>(vc->opt_i64("decoder_dim", 2048));
        cfg.vae.sample_rate = static_cast<int32_t>(vc->opt_i64("sample_rate", 16000));
        cfg.vae.out_sample_rate = static_cast<int32_t>(vc->opt_i64("out_sample_rate", 48000));
        std::vector<int32_t> tmp;
        parse_i32_array(vc->find("encoder_rates"), tmp);
        if (!tmp.empty()) cfg.vae.encoder_rates = tmp;
        parse_i32_array(vc->find("decoder_rates"), tmp);
        if (!tmp.empty()) cfg.vae.decoder_rates = tmp;
        parse_i32_array(vc->find("sr_bin_boundaries"), tmp);
        if (!tmp.empty()) cfg.vae.sr_bin_boundaries = tmp;
    }

    cfg.vae.hop_length = 1;
    for (int32_t r : cfg.vae.encoder_rates) cfg.vae.hop_length *= r;
    cfg.vae.decode_chunk_size = 1;
    for (int32_t r : cfg.vae.decoder_rates) cfg.vae.decode_chunk_size *= r;

    return true;
}

void free_voxcpm2_model_weights(VoxCPM2ModelWeights & w) {
    if (w.repack_buffer) {
        ggml_backend_buffer_free(w.repack_buffer);
        w.repack_buffer = nullptr;
    }
    if (w.mmap_buffer) {
        ggml_backend_buffer_free(w.mmap_buffer);
        w.mmap_buffer = nullptr;
    }
    if (w.buffer) {
        ggml_backend_buffer_free(w.buffer);
        w.buffer = nullptr;
    }
    if (w.ctx) {
        ggml_free(w.ctx);
        w.ctx = nullptr;
    }
    w.mapped_file.reset();
    w.tslm = TransformerWeights{};
    w.ralm = TransformerWeights{};
    w.locenc = TransformerWeights{};
    w.locdit = TransformerWeights{};
}

void free_audiovae_encoder_weights(AudioVAEWeights & w) {
    if (w.enc_buffer) {
        ggml_backend_buffer_free(w.enc_buffer);
        w.enc_buffer = nullptr;
    }
    if (w.enc_ctx) {
        ggml_free(w.enc_ctx);
        w.enc_ctx = nullptr;
    }
    w.encoder_loaded = false;
    w.enc_first = VAEFoldedConv{};
    w.enc_blocks.clear();
    w.enc_fc_mu = VAEFoldedConv{};
}

void free_audiovae_decoder_weights(AudioVAEWeights & w) {
    if (w.dec_buffer) {
        ggml_backend_buffer_free(w.dec_buffer);
        w.dec_buffer = nullptr;
    }
    if (w.dec_ctx) {
        ggml_free(w.dec_ctx);
        w.dec_ctx = nullptr;
    }
    w.decoder_loaded = false;
    w.dec_first_dw = VAEFoldedConv{};
    w.dec_first_pw = VAEFoldedConv{};
    w.dec_blocks.clear();
    w.dec_final_alpha.clear();
    w.dec_final_inv_alpha.clear();
    w.dec_final_conv = VAEFoldedConv{};
}

void free_audiovae_weights(AudioVAEWeights & w) {
    free_audiovae_encoder_weights(w);
    free_audiovae_decoder_weights(w);
}

bool load_voxcpm2_audiovae_encoder(
    const std::string & path,
    const VoxCPM2AudioVAEConfig & vcfg,
    ggml_backend_t backend,
    AudioVAEWeights & out_vae_weights,
    std::string & err) {
    struct ggml_context * meta_ctx = nullptr;
    struct gguf_init_params gparams = {
        /*.no_alloc =*/ true,
        /*.ctx      =*/ &meta_ctx,
    };
    struct gguf_context * ctx = gguf_init_from_file(path.c_str(), gparams);
    if (!ctx || !meta_ctx) {
        if (meta_ctx) ggml_free(meta_ctx);
        if (ctx) gguf_free(ctx);
        err = "Failed to open VoxCPM2 GGUF for lazy AudioVAE encoder: " + path;
        return false;
    }

    auto cleanup = [&]() {
        ggml_free(meta_ctx);
        gguf_free(ctx);
    };

    const size_t data_offset = gguf_get_data_offset(ctx);
    TensorMetaMap tmap;
    index_gguf_tensors(ctx, meta_ctx, tmap, "audiovae_weights/encoder.");

    bool is_cpu_backend = false;
    ggml_backend_dev_t device = nullptr;
    std::shared_ptr<qwen3_tts::MappedFile> mapped;
    FILE * fp = nullptr;
    if (!open_gguf_reader(path, data_offset, backend, is_cpu_backend, device, mapped, fp, err)) {
        cleanup();
        return false;
    }

    const bool ok = load_audiovae_encoder_from_tmap(
        tmap, vcfg, data_offset, mapped.get(), fp, backend, out_vae_weights, err);
    if (fp) std::fclose(fp);
    cleanup();
    return ok;
}

bool load_voxcpm2_gguf(
    const std::string & path,
    bool encoder_only,
    ggml_backend_t backend,
    VoxCPM2Config & out_cfg,
    VoxCPM2Tokenizer & out_tokenizer,
    VoxCPM2ModelWeights & out_model_weights,
    AudioVAEWeights & out_vae_weights,
    std::string & err) {
    free_voxcpm2_model_weights(out_model_weights);
    free_audiovae_weights(out_vae_weights);

    struct ggml_context * meta_ctx = nullptr;
    struct gguf_init_params gparams = {
        /*.no_alloc =*/ true,
        /*.ctx      =*/ &meta_ctx,
    };
    struct gguf_context * ctx = gguf_init_from_file(path.c_str(), gparams);
    if (!ctx || !meta_ctx) {
        if (meta_ctx) ggml_free(meta_ctx);
        if (ctx) gguf_free(ctx);
        err = "Failed to open VoxCPM2 GGUF file: " + path;
        return false;
    }

    struct FailCleanupGuard {
        VoxCPM2ModelWeights & mw;
        AudioVAEWeights & vw;
        bool committed = false;
        ~FailCleanupGuard() {
            if (!committed) {
                free_voxcpm2_model_weights(mw);
                free_audiovae_weights(vw);
            }
        }
    } fail_guard{out_model_weights, out_vae_weights, false};

    auto cleanup_gguf = [&]() {
        ggml_free(meta_ctx);
        gguf_free(ctx);
    };

    // Check architecture metadata
    const int64_t fam_id = gguf_find_key(ctx, "audiocpp.model_spec.family");
    const int64_t arch_id = gguf_find_key(ctx, "general.architecture");
    const char * fam_str = fam_id >= 0 ? gguf_get_val_str(ctx, fam_id) : nullptr;
    const char * arch_str = arch_id >= 0 ? gguf_get_val_str(ctx, arch_id) : nullptr;
    const bool is_voxcpm2 =
        (fam_str && std::strcmp(fam_str, "voxcpm2") == 0) ||
        (arch_str && std::strcmp(arch_str, "voxcpm2") == 0);
    if (!is_voxcpm2) {
        cleanup_gguf();
        err = "GGUF file is not a VoxCPM2 model: " + path;
        return false;
    }

    // Extract embedded config.json / tokenizer.json / tokenizer_config.json
    std::string config_json, tokenizer_json, tokenizer_config_json;
    if (!extract_embedded_files(ctx, config_json, tokenizer_json, tokenizer_config_json, err)) {
        cleanup_gguf();
        return false;
    }
    if (!parse_voxcpm2_config_json(config_json, out_cfg, err)) {
        cleanup_gguf();
        return false;
    }
    if (!encoder_only) {
        if (tokenizer_json.empty()) {
            cleanup_gguf();
            err = "tokenizer.json missing from VoxCPM2 GGUF embedded_files";
            return false;
        }
        if (!out_tokenizer.load_from_json(tokenizer_json, tokenizer_config_json, err)) {
            cleanup_gguf();
            return false;
        }
    }

    // Index tensors in GGUF (using audiocpp.tensor_names to resolve >63-byte truncated _audiocpp.N names)
    const int64_t n_tensors = gguf_get_n_tensors(ctx);
    const size_t data_offset = gguf_get_data_offset(ctx);
    TensorMetaMap tmap;
    index_gguf_tensors(ctx, meta_ctx, tmap, encoder_only ? "audiovae_weights/encoder." : nullptr);

    // Open read-only mmap file on CPU backend for zero-copy & MADV_DONTNEED
    bool is_cpu_backend = false;
    ggml_backend_dev_t device = nullptr;
    std::shared_ptr<qwen3_tts::MappedFile> mapped;
    FILE * fp = nullptr;
    if (!open_gguf_reader(path, data_offset, backend, is_cpu_backend, device, mapped, fp, err)) {
        cleanup_gguf();
        return false;
    }

    // =========================================================================
    // Part 1: Stream-fold AudioVAE V2 weights (Encoder only OR Decoder only;
    // encoder is lazy-loaded on demand when raw WAV cloning/profile extraction runs).
    // =========================================================================
    if (encoder_only) {
        const bool enc_ok = load_audiovae_encoder_from_tmap(
            tmap, out_cfg.vae, data_offset, mapped.get(), fp, backend, out_vae_weights, err);
        if (fp) std::fclose(fp);
        cleanup_gguf();
        if (enc_ok) {
            fail_guard.committed = true;
        }
        return enc_ok;
    }

    if (!load_audiovae_decoder_from_tmap(
            tmap, out_cfg.vae, data_offset, mapped.get(), fp, backend, out_vae_weights, err)) {
        if (fp) std::fclose(fp);
        cleanup_gguf();
        return false;
    }

    // =========================================================================
    // Part 2: Load Transformer, Projections, FSQ, Stop Head (zero-copy mmap on Android)
    // =========================================================================
    const bool enable_fused = fused_weights_enabled();
    const int32_t n_total_layers =
        out_cfg.lm.num_hidden_layers + out_cfg.ralm.num_hidden_layers +
        out_cfg.locenc.num_hidden_layers + out_cfg.locdit.num_hidden_layers;

    const size_t model_ctx_sz = (static_cast<size_t>(n_tensors) + static_cast<size_t>(n_total_layers) * 4 + 32) * ggml_tensor_overhead();
    struct ggml_init_params mparams = { model_ctx_sz, nullptr, true };
    out_model_weights.ctx = ggml_init(mparams);
    if (!out_model_weights.ctx) {
        if (fp) std::fclose(fp);
        cleanup_gguf();
        err = "Failed to initialize GGML context for VoxCPM2 model";
        return false;
    }

    // Map GGUF data region zero-copy for untouched weights (embed_tokens, unfused transformer weights)
    ggml_backend_buffer_t mmap_buf = nullptr;
    if (is_cpu_backend && mapped &&
        (reinterpret_cast<uintptr_t>(mapped->mutable_data() + data_offset) % 32) == 0) {
        mmap_buf = ggml_backend_dev_buffer_from_host_ptr(
            device,
            mapped->mutable_data() + data_offset,
            mapped->size() - data_offset,
            mapped->size() - data_offset);
        if (mmap_buf) {
            ggml_backend_buffer_set_usage(mmap_buf, GGML_BACKEND_BUFFER_USAGE_WEIGHTS);
            out_model_weights.mapped_file = mapped;
            out_model_weights.mmap_buffer = mmap_buf;
        }
    }

    const enum ggml_type locdit_promote_type = resolve_locdit_promote_type(is_cpu_backend);

    struct TensorLoadSource {
        GgufTensorMeta single_meta;
        bool is_fused = false;
        std::vector<GgufTensorMeta> fused_parts;
        enum ggml_type convert_target = GGML_TYPE_COUNT;
        bool is_embedding = false;
    };
    std::unordered_map<struct ggml_tensor *, TensorLoadSource> load_map;
    std::unordered_set<struct ggml_tensor *> embedding_tensors;

    auto create_from_meta = [&](const std::string & gname,
                                bool force_f32,
                                bool is_emb = false,
                                enum ggml_type promote_type = GGML_TYPE_COUNT) -> struct ggml_tensor * {
        auto it = tmap.find(gname);
        if (it == tmap.end()) return nullptr;
        const auto & m = it->second;
        enum ggml_type target_type = GGML_TYPE_COUNT;
        if (force_f32) {
            if (m.type != GGML_TYPE_F32) target_type = GGML_TYPE_F32;
        } else if (promote_type != GGML_TYPE_COUNT && m.n_dims == 2 && ggml_is_quantized(m.type)) {
            target_type = promote_type;
        }
        const enum ggml_type ttype = (target_type != GGML_TYPE_COUNT) ? target_type : m.type;
        struct ggml_tensor * t = nullptr;
        if (m.n_dims == 1) {
            t = ggml_new_tensor_1d(out_model_weights.ctx, ttype, m.ne[0]);
        } else if (m.n_dims == 2) {
            t = ggml_new_tensor_2d(out_model_weights.ctx, ttype, m.ne[0], m.ne[1]);
        } else {
            t = ggml_new_tensor_1d(out_model_weights.ctx, ttype, m.nelements);
        }
        ggml_set_name(t, gname.c_str());
        TensorLoadSource src;
        src.single_meta = m;
        src.convert_target = target_type;
        src.is_embedding = is_emb;
        load_map[t] = std::move(src);
        if (is_emb) embedding_tensors.insert(t);
        return t;
    };

    auto create_fused_rows = [&](const std::vector<std::string> & names,
                                 const char * fused_name,
                                 enum ggml_type promote_type = GGML_TYPE_COUNT) -> struct ggml_tensor * {
        if (!enable_fused || names.empty()) return nullptr;
        std::vector<GgufTensorMeta> parts;
        parts.reserve(names.size());
        int64_t ne0 = -1;
        int64_t sum_ne1 = 0;
        enum ggml_type common_type = GGML_TYPE_COUNT;
        for (const auto & n : names) {
            auto it = tmap.find(n);
            if (it == tmap.end() || it->second.n_dims != 2) return nullptr;
            const auto & m = it->second;
            if (ne0 < 0) {
                ne0 = m.ne[0];
                common_type = m.type;
            } else if (m.ne[0] != ne0 || m.type != common_type) {
                return nullptr; // Fallback to unfused if heterogeneous quant types
            }
            sum_ne1 += m.ne[1];
            parts.push_back(m);
        }
        const bool do_promote = (promote_type != GGML_TYPE_COUNT && ggml_is_quantized(common_type));
        const enum ggml_type ttype = do_promote ? promote_type : common_type;
        struct ggml_tensor * t = ggml_new_tensor_2d(out_model_weights.ctx, ttype, ne0, sum_ne1);
        ggml_set_name(t, fused_name);
        TensorLoadSource src;
        src.is_fused = true;
        src.fused_parts = std::move(parts);
        src.convert_target = do_promote ? promote_type : GGML_TYPE_COUNT;
        load_map[t] = std::move(src);
        return t;
    };

    auto load_transformer_block = [&](TransformerWeights & tw,
                                      const std::string & prefix,
                                      const MiniCPM4Config & mcfg,
                                      bool has_embed,
                                      bool has_rope,
                                      enum ggml_type promote_type = GGML_TYPE_COUNT) -> bool {
        if (has_embed) {
            tw.embed_tokens = create_from_meta(prefix + ".embed_tokens.weight", false, true);
            if (!tw.embed_tokens) {
                err = "Missing " + prefix + ".embed_tokens.weight";
                return false;
            }
        }
        tw.norm = create_from_meta(prefix + ".norm.weight", true);
        if (!tw.norm) {
            err = "Missing " + prefix + ".norm.weight";
            return false;
        }
        if (has_rope) {
            const int32_t n_rf = mcfg.kv_channels / 2;
            tw.rope_short_factors = ggml_new_tensor_1d(out_model_weights.ctx, GGML_TYPE_F32, n_rf);
            ggml_set_name(tw.rope_short_factors, (prefix + ".rope_short_factors").c_str());
        }

        tw.layers.resize(static_cast<size_t>(mcfg.num_hidden_layers));
        for (int32_t il = 0; il < mcfg.num_hidden_layers; ++il) {
            auto & lw = tw.layers[static_cast<size_t>(il)];
            const std::string lpref = prefix + ".layers." + std::to_string(il);

            lw.attn_norm = create_from_meta(lpref + ".input_layernorm.weight", true);
            lw.ffn_norm = create_from_meta(lpref + ".post_attention_layernorm.weight", true);
            lw.attn_o = create_from_meta(lpref + ".self_attn.o_proj.weight", false, false, promote_type);
            lw.ffn_down = create_from_meta(lpref + ".mlp.down_proj.weight", false, false, promote_type);

            if (!lw.attn_norm || !lw.ffn_norm || !lw.attn_o || !lw.ffn_down) {
                err = "Missing norm/o_proj/down_proj in " + lpref;
                return false;
            }

            const std::string q_name = lpref + ".self_attn.q_proj.weight";
            const std::string k_name = lpref + ".self_attn.k_proj.weight";
            const std::string v_name = lpref + ".self_attn.v_proj.weight";
            lw.attn_qkv = create_fused_rows({q_name, k_name, v_name}, (lpref + ".attn_qkv").c_str(), promote_type);
            if (!lw.attn_qkv) {
                lw.attn_q = create_from_meta(q_name, false, false, promote_type);
                lw.attn_k = create_from_meta(k_name, false, false, promote_type);
                lw.attn_v = create_from_meta(v_name, false, false, promote_type);
                if (!lw.attn_q || !lw.attn_k || !lw.attn_v) {
                    err = "Missing q/k/v_proj in " + lpref;
                    return false;
                }
            }

            const std::string g_name = lpref + ".mlp.gate_proj.weight";
            const std::string u_name = lpref + ".mlp.up_proj.weight";
            lw.ffn_gate_up = create_fused_rows({g_name, u_name}, (lpref + ".ffn_gate_up").c_str(), promote_type);
            if (!lw.ffn_gate_up) {
                lw.ffn_gate = create_from_meta(g_name, false, false, promote_type);
                lw.ffn_up = create_from_meta(u_name, false, false, promote_type);
                if (!lw.ffn_gate || !lw.ffn_up) {
                    err = "Missing gate/up_proj in " + lpref;
                    return false;
                }
            }
        }
        return true;
    };

    if (!load_transformer_block(out_model_weights.tslm, "weights/base_lm", out_cfg.lm, true, !out_cfg.lm.no_rope) ||
        !load_transformer_block(out_model_weights.ralm, "weights/residual_lm", out_cfg.ralm, false, !out_cfg.ralm.no_rope) ||
        !load_transformer_block(out_model_weights.locenc, "weights/feat_encoder.encoder", out_cfg.locenc, false, !out_cfg.locenc.no_rope) ||
        !load_transformer_block(out_model_weights.locdit, "weights/feat_decoder.estimator.decoder", out_cfg.locdit, false, !out_cfg.locdit.no_rope, locdit_promote_type)) {
        if (fp) std::fclose(fp);
        cleanup_gguf();
        return false;
    }

    // Small 1D/input tensors converted directly to F32 for peak speed across all CPUs
    out_model_weights.locenc_special_token = create_from_meta("weights/feat_encoder.special_token", true);
    out_model_weights.locenc_in_proj_w = create_from_meta("weights/feat_encoder.in_proj.weight", true);
    out_model_weights.locenc_in_proj_b = create_from_meta("weights/feat_encoder.in_proj.bias", true);

    out_model_weights.locdit_in_proj_w = create_from_meta("weights/feat_decoder.estimator.in_proj.weight", true);
    out_model_weights.locdit_in_proj_b = create_from_meta("weights/feat_decoder.estimator.in_proj.bias", true);
    out_model_weights.locdit_cond_proj_w = create_from_meta("weights/feat_decoder.estimator.cond_proj.weight", true);
    out_model_weights.locdit_cond_proj_b = create_from_meta("weights/feat_decoder.estimator.cond_proj.bias", true);
    out_model_weights.locdit_out_proj_w = create_from_meta("weights/feat_decoder.estimator.out_proj.weight", false);
    out_model_weights.locdit_out_proj_b = create_from_meta("weights/feat_decoder.estimator.out_proj.bias", true);

    out_model_weights.locdit_time_mlp_w1 = create_from_meta("weights/feat_decoder.estimator.time_mlp.linear_1.weight", false);
    out_model_weights.locdit_time_mlp_b1 = create_from_meta("weights/feat_decoder.estimator.time_mlp.linear_1.bias", true);
    out_model_weights.locdit_time_mlp_w2 = create_from_meta("weights/feat_decoder.estimator.time_mlp.linear_2.weight", false);
    out_model_weights.locdit_time_mlp_b2 = create_from_meta("weights/feat_decoder.estimator.time_mlp.linear_2.bias", true);

    out_model_weights.locdit_dt_mlp_w1 = create_from_meta("weights/feat_decoder.estimator.delta_time_mlp.linear_1.weight", false);
    out_model_weights.locdit_dt_mlp_b1 = create_from_meta("weights/feat_decoder.estimator.delta_time_mlp.linear_1.bias", true);
    out_model_weights.locdit_dt_mlp_w2 = create_from_meta("weights/feat_decoder.estimator.delta_time_mlp.linear_2.weight", false);
    out_model_weights.locdit_dt_mlp_b2 = create_from_meta("weights/feat_decoder.estimator.delta_time_mlp.linear_2.bias", true);

    out_model_weights.fsq_in_w = create_from_meta("weights/fsq_layer.in_proj.weight", false);
    out_model_weights.fsq_in_b = create_from_meta("weights/fsq_layer.in_proj.bias", true);
    out_model_weights.fsq_out_w = create_from_meta("weights/fsq_layer.out_proj.weight", false);
    out_model_weights.fsq_out_b = create_from_meta("weights/fsq_layer.out_proj.bias", true);

    out_model_weights.enc_to_lm_w = create_from_meta("weights/enc_to_lm_proj.weight", false);
    out_model_weights.enc_to_lm_b = create_from_meta("weights/enc_to_lm_proj.bias", true);
    out_model_weights.lm_to_dit_w = create_from_meta("weights/lm_to_dit_proj.weight", false);
    out_model_weights.lm_to_dit_b = create_from_meta("weights/lm_to_dit_proj.bias", true);
    out_model_weights.res_to_dit_w = create_from_meta("weights/res_to_dit_proj.weight", false);
    out_model_weights.res_to_dit_b = create_from_meta("weights/res_to_dit_proj.bias", true);
    out_model_weights.fusion_concat_w = create_from_meta("weights/fusion_concat_proj.weight", false);
    out_model_weights.fusion_concat_b = create_from_meta("weights/fusion_concat_proj.bias", true);

    out_model_weights.stop_proj_w = create_from_meta("weights/stop_proj.weight", false);
    out_model_weights.stop_proj_b = create_from_meta("weights/stop_proj.bias", true);
    out_model_weights.stop_head_w = create_from_meta("weights/stop_head.weight", false);

    // Precompute delta_time_mlp(sin(0)) constant tensor & zero CFG buffer
    out_model_weights.locdit_dt_zero_emb = ggml_new_tensor_1d(
        out_model_weights.ctx, GGML_TYPE_F32, out_cfg.locdit.hidden_size);
    ggml_set_name(out_model_weights.locdit_dt_zero_emb, "locdit.dt_zero_emb");

    out_model_weights.zeros_1024x2 = ggml_new_tensor_2d(
        out_model_weights.ctx, GGML_TYPE_F32, out_cfg.locdit.hidden_size, 2);
    ggml_set_name(out_model_weights.zeros_1024x2, "locdit.zeros_1024x2");

    // Validate required non-layer weights
    if (!out_model_weights.locenc_special_token || !out_model_weights.locenc_in_proj_w ||
        !out_model_weights.locdit_in_proj_w || !out_model_weights.locdit_cond_proj_w ||
        !out_model_weights.locdit_out_proj_w || !out_model_weights.fsq_in_w ||
        !out_model_weights.fsq_out_w || !out_model_weights.enc_to_lm_w ||
        !out_model_weights.lm_to_dit_w || !out_model_weights.res_to_dit_w ||
        !out_model_weights.fusion_concat_w || !out_model_weights.stop_proj_w ||
        !out_model_weights.stop_head_w) {
        if (fp) std::fclose(fp);
        cleanup_gguf();
        err = "Missing required projection/DiT/stop weights in VoxCPM2 GGUF";
        return false;
    }

    // Stage 1: CPU Weight Repacking (q4_K_8x8 / q8_0_x8)
    ggml_backend_buffer_type_t repack_buft =
        is_cpu_backend ? qwen3_tts::get_cpu_repack_buffer_type(backend) : nullptr;
    std::vector<struct ggml_tensor *> repack_tensors;
    std::unordered_set<struct ggml_tensor *> repack_set;

    if (repack_buft && device) {
        for (struct ggml_tensor * t = ggml_get_first_tensor(out_model_weights.ctx);
             t != nullptr;
             t = ggml_get_next_tensor(out_model_weights.ctx, t)) {
            if (ggml_n_dims(t) != 2) continue;
            if (embedding_tensors.count(t)) continue;
            if (load_map.find(t) == load_map.end()) continue;
            if (qwen3_tts::can_repack_mul_mat_weight(device, repack_buft, t->type, t->ne[0], t->ne[1])) {
                repack_tensors.push_back(t);
                repack_set.insert(t);
            }
        }
    }

    if (!repack_tensors.empty()) {
        const size_t align = ggml_backend_buft_get_alignment(repack_buft);
        size_t total_bytes = 0;
        for (struct ggml_tensor * t : repack_tensors) {
            total_bytes += GGML_PAD(ggml_backend_buft_get_alloc_size(repack_buft, t), align);
        }
        out_model_weights.repack_buffer = ggml_backend_buft_alloc_buffer(repack_buft, total_bytes);
        if (out_model_weights.repack_buffer) {
            ggml_backend_buffer_set_usage(out_model_weights.repack_buffer, GGML_BACKEND_BUFFER_USAGE_WEIGHTS);
            struct ggml_tallocr tallocr = ggml_tallocr_new(out_model_weights.repack_buffer);
            for (struct ggml_tensor * t : repack_tensors) {
                if (ggml_tallocr_alloc(&tallocr, t) != GGML_STATUS_SUCCESS) {
                    if (fp) std::fclose(fp);
                    cleanup_gguf();
                    err = "Failed to allocate repacked tensor";
                    return false;
                }
            }
            const char * dbg = std::getenv("VOICECLI_DEBUG");
            if (dbg && dbg[0] != '\0' && dbg[0] != '0') {
                std::fprintf(stderr, "  VoxCPM2 CPU_REPACK: repacking %zu weight tensors (%.1f MiB)\n",
                             repack_tensors.size(), static_cast<double>(total_bytes) / (1024.0 * 1024.0));
            }
        } else {
            repack_tensors.clear();
            repack_set.clear();
        }
    }

    // Stage 2: Zero-copy bind mmap tensors (e.g. base_lm.embed_tokens.weight)
    std::unordered_set<struct ggml_tensor *> zero_copy_set;
    if (mapped && mmap_buf) {
        const size_t alignment = ggml_backend_buffer_get_alignment(mmap_buf);
        for (const auto & kv : load_map) {
            struct ggml_tensor * t = kv.first;
            const auto & src = kv.second;
            if (t->data != nullptr || src.is_fused || src.convert_target != GGML_TYPE_COUNT) continue;
            if (repack_set.count(t)) continue;
            const auto & m = src.single_meta;
            if (t->type != m.type || ggml_nbytes(t) != m.size) continue;
            if (data_offset + m.offset + m.size > mapped->size()) continue;
            uint8_t * ptr = mapped->mutable_data() + data_offset + m.offset;
            if (alignment > 1 && (reinterpret_cast<uintptr_t>(ptr) % alignment) != 0) continue;
            t->buffer = mmap_buf;
            t->data = ptr;
            zero_copy_set.insert(t);
        }
    }

    // Stage 3: Allocate remaining tensors (1D F32 norms/biases, non-repacked fused weights, promoted LocDiT weights, etc.)
    bool has_unalloc = false;
    size_t promoted_count = 0;
    size_t promoted_bytes = 0;
    for (struct ggml_tensor * t = ggml_get_first_tensor(out_model_weights.ctx);
         t != nullptr;
         t = ggml_get_next_tensor(out_model_weights.ctx, t)) {
        if (t->data == nullptr) {
            has_unalloc = true;
            auto it_src = load_map.find(t);
            if (it_src != load_map.end() &&
                (it_src->second.convert_target == GGML_TYPE_BF16 ||
                 it_src->second.convert_target == GGML_TYPE_F16)) {
                ++promoted_count;
                promoted_bytes += ggml_nbytes(t);
            }
        }
    }
    if (promoted_count > 0) {
        const char * dbg = std::getenv("VOICECLI_DEBUG");
        if (dbg && dbg[0] != '\0' && dbg[0] != '0') {
            std::fprintf(stderr, "  VoxCPM2 LocDiT %s promote: %zu weight tensors (%.1f MiB)\n",
                         ggml_type_name(locdit_promote_type),
                         promoted_count,
                         static_cast<double>(promoted_bytes) / (1024.0 * 1024.0));
        }
    }
    if (has_unalloc) {
        out_model_weights.buffer = ggml_backend_alloc_ctx_tensors(out_model_weights.ctx, backend);
        if (!out_model_weights.buffer) {
            if (fp) std::fclose(fp);
            cleanup_gguf();
            err = "Failed to allocate VoxCPM2 tensor buffer";
            return false;
        }
        ggml_backend_buffer_set_usage(out_model_weights.buffer, GGML_BACKEND_BUFFER_USAGE_WEIGHTS);
    }

    // Populate tensor data & evict source mmap pages via MADV_DONTNEED.
    // When reading from immutable mmap, parallelize across CPU threads because repacking
    // (q4_K_8x8 / q8_0_x8) is CPU-bound and every tensor occupies a disjoint buffer slice.
    auto upload_f32_as_target = [&](struct ggml_tensor * t,
                                    const std::vector<float> & f32_vals,
                                    enum ggml_type target_type,
                                    std::vector<uint8_t> & scratch_bytes) {
        const int64_t n = static_cast<int64_t>(f32_vals.size());
        if (target_type == GGML_TYPE_F32) {
            ggml_backend_tensor_set(t, f32_vals.data(), 0, static_cast<size_t>(n) * sizeof(float));
        } else if (target_type == GGML_TYPE_BF16) {
            const size_t bytes = static_cast<size_t>(n) * sizeof(ggml_bf16_t);
            scratch_bytes.resize(bytes);
            ggml_fp32_to_bf16_row(f32_vals.data(), reinterpret_cast<ggml_bf16_t *>(scratch_bytes.data()), n);
            ggml_backend_tensor_set(t, scratch_bytes.data(), 0, bytes);
        } else if (target_type == GGML_TYPE_F16) {
            const size_t bytes = static_cast<size_t>(n) * sizeof(ggml_fp16_t);
            scratch_bytes.resize(bytes);
            ggml_fp32_to_fp16_row(f32_vals.data(), reinterpret_cast<ggml_fp16_t *>(scratch_bytes.data()), n);
            ggml_backend_tensor_set(t, scratch_bytes.data(), 0, bytes);
        }
    };

    auto populate_one = [&](struct ggml_tensor * t,
                            const TensorLoadSource & src,
                            FILE * file_handle,
                            std::vector<uint8_t> & local_bytes,
                            std::vector<float> & local_f32,
                            std::vector<float> & local_part_f32,
                            std::string & local_err) -> bool {
        if (src.is_fused && src.convert_target != GGML_TYPE_COUNT) {
            int64_t total_elems = 0;
            for (const auto & pm : src.fused_parts) total_elems += pm.nelements;
            local_f32.resize(static_cast<size_t>(total_elems));
            size_t elem_off = 0;
            for (const auto & pm : src.fused_parts) {
                if (!read_tensor_as_f32(pm, data_offset, mapped.get(), file_handle, local_part_f32, local_err)) {
                    return false;
                }
                std::memcpy(local_f32.data() + elem_off, local_part_f32.data(),
                            local_part_f32.size() * sizeof(float));
                elem_off += local_part_f32.size();
                if (mapped) {
                    mapped->advise_dontneed(data_offset + pm.offset, pm.size);
                }
            }
            upload_f32_as_target(t, local_f32, src.convert_target, local_bytes);
        } else if (src.is_fused) {
            size_t total_sz = 0;
            for (const auto & pm : src.fused_parts) total_sz += pm.size;
            local_bytes.resize(total_sz);
            size_t off = 0;
            for (const auto & pm : src.fused_parts) {
                if (mapped) {
                    if (data_offset + pm.offset + pm.size > mapped->size()) {
                        local_err = "Fused tensor out of mmap bounds";
                        return false;
                    }
                    std::memcpy(local_bytes.data() + off, mapped->data() + data_offset + pm.offset, pm.size);
                    mapped->advise_dontneed(data_offset + pm.offset, pm.size);
                } else {
                    if (!file_handle ||
                        std::fseek(file_handle, static_cast<long>(data_offset + pm.offset), SEEK_SET) != 0 ||
                        std::fread(local_bytes.data() + off, 1, pm.size, file_handle) != pm.size) {
                        local_err = "Failed reading fused tensor from GGUF";
                        return false;
                    }
                }
                off += pm.size;
            }
            ggml_backend_tensor_set(t, local_bytes.data(), 0, total_sz);
        } else if (src.convert_target != GGML_TYPE_COUNT) {
            if (!read_tensor_as_f32(src.single_meta, data_offset, mapped.get(), file_handle, local_f32, local_err)) {
                return false;
            }
            if (mapped) {
                mapped->advise_dontneed(data_offset + src.single_meta.offset, src.single_meta.size);
            }
            upload_f32_as_target(t, local_f32, src.convert_target, local_bytes);
        } else {
            if (!read_tensor_bytes(src.single_meta, data_offset, mapped.get(), file_handle, local_bytes, local_err)) {
                return false;
            }
            ggml_backend_tensor_set(t, local_bytes.data(), 0, src.single_meta.size);
            if (mapped) {
                mapped->advise_dontneed(data_offset + src.single_meta.offset, src.single_meta.size);
            }
        }
        return true;
    };

    std::vector<std::pair<struct ggml_tensor *, const TensorLoadSource *>> load_vec;
    load_vec.reserve(load_map.size());
    size_t total_copy_bytes = 0;
    for (const auto & kv : load_map) {
        if (!zero_copy_set.count(kv.first)) {
            load_vec.emplace_back(kv.first, &kv.second);
            total_copy_bytes += ggml_nbytes(kv.first);
        }
    }

    const size_t n_workers = (mapped && total_copy_bytes >= (size_t{32} << 20))
        ? std::min<size_t>({
              static_cast<size_t>(std::max<int32_t>(1, qwen3_tts::get_cpu_thread_count())),
              size_t{8},
              std::max<size_t>(size_t{1}, load_vec.size())})
        : size_t{1};

    if (n_workers > 1 && mapped) {
        std::atomic<size_t> next_idx{0};
        std::atomic<bool> failed{false};
        std::mutex err_mu;

        auto worker = [&]() {
            std::vector<uint8_t> staging_bytes;
            std::vector<float> staging_f32;
            std::vector<float> staging_part_f32;
            std::string local_err;
            while (!failed.load(std::memory_order_relaxed)) {
                const size_t idx = next_idx.fetch_add(1, std::memory_order_relaxed);
                if (idx >= load_vec.size()) break;
                if (!populate_one(load_vec[idx].first, *load_vec[idx].second, nullptr,
                                  staging_bytes, staging_f32, staging_part_f32, local_err)) {
                    failed.store(true, std::memory_order_relaxed);
                    std::lock_guard<std::mutex> lock(err_mu);
                    if (err.empty()) err = local_err;
                    break;
                }
            }
        };

        std::vector<std::thread> threads;
        threads.reserve(n_workers - 1);
        for (size_t w = 1; w < n_workers; ++w) {
            threads.emplace_back(worker);
        }
        worker();
        for (auto & th : threads) {
            th.join();
        }
        if (failed.load(std::memory_order_relaxed)) {
            if (fp) std::fclose(fp);
            cleanup_gguf();
            return false;
        }
    } else {
        std::vector<uint8_t> staging_bytes;
        std::vector<float> staging_f32;
        std::vector<float> staging_part_f32;
        for (const auto & item : load_vec) {
            if (!populate_one(item.first, *item.second, fp,
                              staging_bytes, staging_f32, staging_part_f32, err)) {
                if (fp) std::fclose(fp);
                cleanup_gguf();
                return false;
            }
        }
    }

    // Upload LongRoPE short_factor arrays & zero buffer
    auto upload_rope_factors = [&](TransformerWeights & tw, const MiniCPM4Config & mcfg) {
        if (tw.rope_short_factors) {
            ggml_backend_tensor_set(
                tw.rope_short_factors,
                mcfg.rope_short_factor.data(),
                0,
                mcfg.rope_short_factor.size() * sizeof(float));
        }
    };
    upload_rope_factors(out_model_weights.tslm, out_cfg.lm);
    upload_rope_factors(out_model_weights.locenc, out_cfg.locenc);
    upload_rope_factors(out_model_weights.locdit, out_cfg.locdit);

    std::vector<float> zbuf(static_cast<size_t>(out_cfg.locdit.hidden_size) * 2, 0.0f);
    ggml_backend_tensor_set(out_model_weights.zeros_1024x2, zbuf.data(), 0, zbuf.size() * sizeof(float));

    if (fp) std::fclose(fp);
    cleanup_gguf();
    fail_guard.committed = true;
    return true;
}

} // namespace voxcpm2

extern "C" {

int32_t voxcpm2_peek_model_arch(const char * gguf_path) {
    if (!gguf_path || gguf_path[0] == '\0') return 0;
    struct gguf_init_params params = { true, nullptr };
    struct gguf_context * ctx = gguf_init_from_file(gguf_path, params);
    if (!ctx) return 0;
    int32_t res = 0;
    const int64_t fam_id = gguf_find_key(ctx, "audiocpp.model_spec.family");
    if (fam_id >= 0) {
        const char * v = gguf_get_val_str(ctx, fam_id);
        if (v && std::strcmp(v, "voxcpm2") == 0) res = 1;
    }
    if (res == 0) {
        const int64_t arch_id = gguf_find_key(ctx, "general.architecture");
        if (arch_id >= 0) {
            const char * v = gguf_get_val_str(ctx, arch_id);
            if (v && std::strcmp(v, "voxcpm2") == 0) res = 1;
        }
    }
    gguf_free(ctx);
    return res;
}

} // extern "C"
