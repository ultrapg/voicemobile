#include <jni.h>

#include "audio_dsp.h"
#include "qwen3_tts/gguf_loader.h"
#include "qwen3_tts/qwen3_tts.h"
#include "voxcpm2/voxcpm2_c.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

#ifdef __ANDROID__
#include <android/log.h>
#define JNI_LOGI(...) __android_log_print(ANDROID_LOG_INFO, "VoiceMobileJNI", __VA_ARGS__)
#define JNI_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "VoiceMobileJNI", __VA_ARGS__)
#else
#define JNI_LOGI(...)
#define JNI_LOGE(...)
#endif

namespace {

struct EngineWrapper {
    qwen3_tts::Qwen3TTS tts;
    std::string last_error;
};

struct VoxCpm2Wrapper {
    voxcpm2_context_t * ctx = nullptr;
    std::string last_error;
};

int64_t steady_now_ms() {
    using clk = std::chrono::steady_clock;
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               clk::now().time_since_epoch())
        .count();
}

std::string format_voxcpm2_styled_text(const std::string & style_prompt, const std::string & text) {
    size_t start = 0;
    while (start < style_prompt.size() &&
           std::isspace(static_cast<unsigned char>(style_prompt[start]))) {
        ++start;
    }
    size_t end = style_prompt.size();
    while (end > start &&
           std::isspace(static_cast<unsigned char>(style_prompt[end - 1]))) {
        --end;
    }
    if (start >= end) {
        return text;
    }
    const std::string trimmed = style_prompt.substr(start, end - start);
    if (trimmed.front() == '(' && trimmed.back() == ')') {
        return trimmed + text;
    }
    return "(" + trimmed + ")" + text;
}

struct VoxCpm2JniCallbackState {
    JNIEnv * env = nullptr;
    jobject callback_obj = nullptr;
    jmethodID mid_on_progress = nullptr;
    jmethodID mid_on_chunk = nullptr;
    voicemobile::StreamingSpeedStretcher * stretcher = nullptr;
    int32_t last_stream_sr = 48000;
    int64_t t_start_ms = 0;
    int64_t t_ttfa_ms = -1;
};

bool emit_voxcpm2_pcm_to_java(
    VoxCpm2JniCallbackState * st,
    const float * pcm_ptr,
    size_t pcm_len,
    int32_t sr
) {
    if (!pcm_ptr || pcm_len == 0) {
        return true;
    }
    if (!st || !st->env || !st->callback_obj || !st->mid_on_chunk) {
        return true;
    }
    if (st->t_ttfa_ms < 0) {
        st->t_ttfa_ms = std::max<int64_t>(0, steady_now_ms() - st->t_start_ms);
    }
    jfloatArray jpcm = st->env->NewFloatArray((jsize) pcm_len);
    if (!jpcm) return false;
    st->env->SetFloatArrayRegion(jpcm, 0, (jsize) pcm_len, pcm_ptr);
    jboolean keep_going = st->env->CallBooleanMethod(
        st->callback_obj,
        st->mid_on_chunk,
        jpcm,
        (jint) sr
    );
    st->env->DeleteLocalRef(jpcm);
    if (st->env->ExceptionCheck()) {
        return false;
    }
    return keep_going == JNI_TRUE && !qwen3_tts::is_synthesis_cancelled();
}

void on_voxcpm2_phase_progress(int32_t phase, int32_t current, int32_t total, void * user_data) {
    auto * st = static_cast<VoxCpm2JniCallbackState *>(user_data);
    if (!st || !st->env || !st->callback_obj || !st->mid_on_progress) {
        return;
    }
    if (phase == 1 /* GENERATE */ && !st->env->ExceptionCheck()) {
        const jint max_val = total > 0 ? (jint) total : 0;
        st->env->CallVoidMethod(st->callback_obj, st->mid_on_progress, (jint) current, max_val);
    }
}

int32_t on_voxcpm2_audio_chunk(
    const float * samples,
    int32_t n_samples,
    int32_t sample_rate,
    void * user_data
) {
    auto * st = static_cast<VoxCpm2JniCallbackState *>(user_data);
    if (!st || qwen3_tts::is_synthesis_cancelled() || (st->env && st->env->ExceptionCheck())) {
        return 0;
    }
    if (!samples || n_samples <= 0) {
        return 1;
    }
    const int32_t sr = sample_rate > 0 ? sample_rate : 48000;
    st->last_stream_sr = sr;
    if (st->stretcher) {
        st->stretcher->ensure_sample_rate(sr);
        std::vector<float> processed;
        st->stretcher->process(samples, static_cast<size_t>(n_samples), processed);
        if (processed.empty()) {
            return 1;
        }
        return emit_voxcpm2_pcm_to_java(st, processed.data(), processed.size(), sr) ? 1 : 0;
    }
    return emit_voxcpm2_pcm_to_java(st, samples, static_cast<size_t>(n_samples), sr) ? 1 : 0;
}

std::string jstring_to_utf8(JNIEnv * env, jstring jstr) {
    if (!jstr) return "";
    const char * chars = env->GetStringUTFChars(jstr, nullptr);
    if (!chars) return "";
    std::string out(chars);
    env->ReleaseStringUTFChars(jstr, chars);
    return out;
}

std::string json_escape(const std::string & s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c >= 0x20) out.push_back((char) c);
                break;
        }
    }
    return out;
}

void apply_runtime_env(bool low_mem) {
    setenv("QWEN3_TTS_LOW_MEM", low_mem ? "1" : "0", 1);
}

} // namespace

extern "C" {

JNIEXPORT void JNICALL
Java_io_github_ultrapg_voicemobile_engine_VoiceEngineBridge_nativeInitRuntime(
    JNIEnv * /* env */,
    jobject /* thiz */,
    jboolean low_mem,
    jint cpu_threads
) {
    apply_runtime_env(low_mem == JNI_TRUE);
    qwen3_tts::set_cpu_thread_count((int32_t) cpu_threads, cpu_threads > 0);
    qwen3_tts::ensure_backends_registered();
}

JNIEXPORT jstring JNICALL
Java_io_github_ultrapg_voicemobile_engine_VoiceEngineBridge_nativeGetHardwareStatusJson(
    JNIEnv * env,
    jobject /* thiz */
) {
    const auto st = qwen3_tts::query_hardware_backend_status();

    std::ostringstream oss;
    oss << "{"
        << "\"cpuAvailable\":" << (st.cpu_available ? "true" : "false") << ","
        << "\"cpuDesc\":\"" << json_escape(st.cpu_description) << "\","
        << "\"activeBackend\":\"" << json_escape(qwen3_tts::get_active_backend_name()) << "\","
        << "\"cpuThreads\":" << qwen3_tts::get_cpu_thread_count()
        << "}";

    return env->NewStringUTF(oss.str().c_str());
}

JNIEXPORT jboolean JNICALL
Java_io_github_ultrapg_voicemobile_engine_VoiceEngineBridge_nativeConfigureBackend(
    JNIEnv * /* env */,
    jobject /* thiz */,
    jint cpu_threads,
    jboolean low_mem
) {
    apply_runtime_env(low_mem == JNI_TRUE);
    qwen3_tts::set_cpu_thread_count((int32_t) cpu_threads, cpu_threads > 0);
    return qwen3_tts::set_backend_preference(qwen3_tts::backend_preference::cpu) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jlong JNICALL
Java_io_github_ultrapg_voicemobile_engine_VoiceEngineBridge_nativeCreateContext(
    JNIEnv * /* env */,
    jobject /* thiz */
) {
    auto * wrapper = new EngineWrapper();
    return reinterpret_cast<jlong>(wrapper);
}

JNIEXPORT void JNICALL
Java_io_github_ultrapg_voicemobile_engine_VoiceEngineBridge_nativeDestroyContext(
    JNIEnv * /* env */,
    jobject /* thiz */,
    jlong ctx_ptr
) {
    auto * wrapper = reinterpret_cast<EngineWrapper *>(ctx_ptr);
    delete wrapper;
}

JNIEXPORT jboolean JNICALL
Java_io_github_ultrapg_voicemobile_engine_VoiceEngineBridge_nativeLoadModel(
    JNIEnv * env,
    jobject /* thiz */,
    jlong ctx_ptr,
    jstring j_model_dir,
    jstring j_talker_path,
    jstring j_tokenizer_path
) {
    auto * wrapper = reinterpret_cast<EngineWrapper *>(ctx_ptr);
    if (!wrapper) return JNI_FALSE;

    const std::string model_dir = jstring_to_utf8(env, j_model_dir);
    const std::string talker_path = jstring_to_utf8(env, j_talker_path);
    const std::string tokenizer_path = jstring_to_utf8(env, j_tokenizer_path);

    if (!wrapper->tts.load_models(model_dir, talker_path, tokenizer_path)) {
        wrapper->last_error = wrapper->tts.get_error();
        JNI_LOGE("load_models failed: %s", wrapper->last_error.c_str());
        return JNI_FALSE;
    }
    wrapper->last_error.clear();
    return JNI_TRUE;
}

JNIEXPORT jboolean JNICALL
Java_io_github_ultrapg_voicemobile_engine_VoiceEngineBridge_nativeLoadSpeakerEncoderOnly(
    JNIEnv * env,
    jobject /* thiz */,
    jlong ctx_ptr,
    jstring j_model_dir,
    jstring j_talker_path
) {
    auto * wrapper = reinterpret_cast<EngineWrapper *>(ctx_ptr);
    if (!wrapper) return JNI_FALSE;

    const std::string model_dir = jstring_to_utf8(env, j_model_dir);
    const std::string talker_path = jstring_to_utf8(env, j_talker_path);

    if (!wrapper->tts.load_speaker_encoder_only(model_dir, talker_path)) {
        wrapper->last_error = wrapper->tts.get_error();
        return JNI_FALSE;
    }
    wrapper->last_error.clear();
    return JNI_TRUE;
}

JNIEXPORT jboolean JNICALL
Java_io_github_ultrapg_voicemobile_engine_VoiceEngineBridge_nativeLoadIclEncoder(
    JNIEnv * env,
    jobject /* thiz */,
    jlong ctx_ptr,
    jstring j_model_dir,
    jstring j_talker_path,
    jstring j_tokenizer_path
) {
    auto * wrapper = reinterpret_cast<EngineWrapper *>(ctx_ptr);
    if (!wrapper) return JNI_FALSE;

    const std::string model_dir = jstring_to_utf8(env, j_model_dir);
    const std::string talker_path = jstring_to_utf8(env, j_talker_path);
    const std::string tokenizer_path = jstring_to_utf8(env, j_tokenizer_path);

    if (!wrapper->tts.load_icl_prompt_encoder_only(model_dir, talker_path, tokenizer_path)) {
        wrapper->last_error = wrapper->tts.get_error();
        return JNI_FALSE;
    }
    wrapper->last_error.clear();
    return JNI_TRUE;
}

JNIEXPORT jobjectArray JNICALL
Java_io_github_ultrapg_voicemobile_engine_VoiceEngineBridge_nativeGetAvailableSpeakers(
    JNIEnv * env,
    jobject /* thiz */,
    jlong ctx_ptr
) {
    auto * wrapper = reinterpret_cast<EngineWrapper *>(ctx_ptr);
    jclass str_cls = env->FindClass("java/lang/String");
    if (!wrapper || !str_cls) {
        return env->NewObjectArray(0, str_cls, nullptr);
    }

    std::vector<std::string> speakers = wrapper->tts.get_available_speakers();
    jobjectArray arr = env->NewObjectArray((jsize) speakers.size(), str_cls, nullptr);
    for (size_t i = 0; i < speakers.size(); ++i) {
        jstring js = env->NewStringUTF(speakers[i].c_str());
        env->SetObjectArrayElement(arr, (jsize) i, js);
        env->DeleteLocalRef(js);
    }
    return arr;
}

JNIEXPORT jstring JNICALL
Java_io_github_ultrapg_voicemobile_engine_VoiceEngineBridge_nativeGetLastError(
    JNIEnv * env,
    jobject /* thiz */,
    jlong ctx_ptr
) {
    auto * wrapper = reinterpret_cast<EngineWrapper *>(ctx_ptr);
    if (!wrapper) return env->NewStringUTF("Engine context is null");
    const std::string err = wrapper->last_error.empty() ? wrapper->tts.get_error() : wrapper->last_error;
    return env->NewStringUTF(err.c_str());
}

JNIEXPORT jstring JNICALL
Java_io_github_ultrapg_voicemobile_engine_VoiceEngineBridge_nativeGetActiveBackendName(
    JNIEnv * env,
    jobject /* thiz */
) {
    const std::string name = qwen3_tts::get_active_backend_name();
    return env->NewStringUTF(name.c_str());
}

JNIEXPORT void JNICALL
Java_io_github_ultrapg_voicemobile_engine_VoiceEngineBridge_nativeCancelSynthesis(
    JNIEnv * /* env */,
    jobject /* thiz */
) {
    qwen3_tts::set_synthesis_cancelled(true);
}

JNIEXPORT jboolean JNICALL
Java_io_github_ultrapg_voicemobile_engine_VoiceEngineBridge_nativeExtractSpeakerEmbedding(
    JNIEnv * env,
    jobject /* thiz */,
    jlong ctx_ptr,
    jstring j_ref_wav_path,
    jstring j_out_bin_path
) {
    auto * wrapper = reinterpret_cast<EngineWrapper *>(ctx_ptr);
    if (!wrapper) return JNI_FALSE;

    const std::string ref_wav = jstring_to_utf8(env, j_ref_wav_path);
    const std::string out_bin = jstring_to_utf8(env, j_out_bin_path);

    std::vector<float> embedding;
    int64_t encode_ms = 0;
    if (!wrapper->tts.extract_speaker_embedding(ref_wav, embedding, &encode_ms)) {
        wrapper->last_error = wrapper->tts.get_error();
        return JNI_FALSE;
    }
    if (!qwen3_tts::save_speaker_embedding_file(out_bin, embedding)) {
        wrapper->last_error = "Failed to save speaker embedding file: " + out_bin;
        return JNI_FALSE;
    }
    wrapper->last_error.clear();
    return JNI_TRUE;
}

JNIEXPORT jboolean JNICALL
Java_io_github_ultrapg_voicemobile_engine_VoiceEngineBridge_nativeExtractIclPrompt(
    JNIEnv * env,
    jobject /* thiz */,
    jlong ctx_ptr,
    jstring j_ref_wav_path,
    jstring j_ref_text,
    jstring j_out_json_path
) {
    auto * wrapper = reinterpret_cast<EngineWrapper *>(ctx_ptr);
    if (!wrapper) return JNI_FALSE;

    const std::string ref_wav = jstring_to_utf8(env, j_ref_wav_path);
    const std::string ref_text = jstring_to_utf8(env, j_ref_text);
    const std::string out_json = jstring_to_utf8(env, j_out_json_path);

    qwen3_tts::icl_prompt prompt;
    int64_t encode_ms = 0;
    if (!wrapper->tts.extract_icl_prompt(ref_wav, ref_text, prompt, &encode_ms)) {
        wrapper->last_error = wrapper->tts.get_error();
        return JNI_FALSE;
    }
    if (!qwen3_tts::save_icl_prompt_file(out_json, prompt)) {
        wrapper->last_error = "Failed to save Full-ICL profile file: " + out_json;
        return JNI_FALSE;
    }
    wrapper->last_error.clear();
    return JNI_TRUE;
}

JNIEXPORT jfloatArray JNICALL
Java_io_github_ultrapg_voicemobile_engine_VoiceEngineBridge_nativeSynthesizeChunk(
    JNIEnv * env,
    jobject /* thiz */,
    jlong ctx_ptr,
    jint synth_mode,
    jstring j_text,
    jstring j_ref_path,
    jstring j_ref_text,
    jstring j_speaker,
    jstring j_instruction,
    jint language_id,
    jfloat temperature,
    jfloat top_p,
    jint top_k,
    jfloat repetition_penalty,
    jint max_tokens,
    jboolean streaming,
    jfloat stream_chunk_sec,
    jfloat stream_speed,
    jobject callback_obj,
    jlongArray stats_out
) {
    auto * wrapper = reinterpret_cast<EngineWrapper *>(ctx_ptr);
    if (!wrapper) return nullptr;

    qwen3_tts::set_synthesis_cancelled(false);

    const std::string text = jstring_to_utf8(env, j_text);
    const std::string ref_path = jstring_to_utf8(env, j_ref_path);
    const std::string ref_text = jstring_to_utf8(env, j_ref_text);
    const std::string speaker = jstring_to_utf8(env, j_speaker);
    const std::string instruction = jstring_to_utf8(env, j_instruction);

    qwen3_tts::tts_params params;
    params.max_audio_tokens = (int32_t) max_tokens;
    params.temperature = (float) temperature;
    params.top_p = (float) top_p;
    params.top_k = (int32_t) top_k;
    params.n_threads = qwen3_tts::get_cpu_thread_count();
    params.print_progress = false;
    params.print_timing = false;
    params.repetition_penalty = (float) repetition_penalty;
    params.language_id = (int32_t) language_id;
    params.instruction = instruction;
    params.speaker = speaker;
    if (!ref_text.empty()) {
        params.reference_text = ref_text;
    }

    jmethodID mid_on_progress = nullptr;
    jmethodID mid_on_chunk = nullptr;
    if (callback_obj != nullptr) {
        jclass cb_cls = env->GetObjectClass(callback_obj);
        if (cb_cls) {
            mid_on_progress = env->GetMethodID(cb_cls, "onProgress", "(II)V");
            mid_on_chunk = env->GetMethodID(cb_cls, "onAudioChunk", "([FI)Z");
            env->DeleteLocalRef(cb_cls);
        }
    }

    if (mid_on_progress) {
        wrapper->tts.set_progress_callback([env, callback_obj, mid_on_progress](int gen, int max_tok) {
            if ((gen == 1 || gen % 3 == 0) && !env->ExceptionCheck()) {
                env->CallVoidMethod(callback_obj, mid_on_progress, (jint) gen, (jint) max_tok);
            }
        });
    } else {
        wrapper->tts.set_progress_callback(nullptr);
    }

    qwen3_tts::tts_result result;
    const bool use_streaming = (streaming == JNI_TRUE && mid_on_chunk != nullptr);

    qwen3_tts::tts_streaming_params stream_params;
    stream_params.generation = params;
    stream_params.chunk_sec = std::clamp((float) stream_chunk_sec, 0.25f, 3.0f);
    stream_params.left_context_sec = 2.0f;
    stream_params.collect_audio = true;

    voicemobile::StreamingSpeedStretcher stream_stretcher(24000, (float) stream_speed);
    int last_stream_sr = 24000;

    auto emit_pcm_to_java = [&](const float * pcm_ptr, size_t pcm_len, int sr) -> bool {
        if (!pcm_ptr || pcm_len == 0) {
            return true;
        }
        jfloatArray jpcm = env->NewFloatArray((jsize) pcm_len);
        if (!jpcm) return false;
        env->SetFloatArrayRegion(jpcm, 0, (jsize) pcm_len, pcm_ptr);
        jboolean keep_going = env->CallBooleanMethod(
            callback_obj,
            mid_on_chunk,
            jpcm,
            (jint) sr
        );
        env->DeleteLocalRef(jpcm);
        if (env->ExceptionCheck()) {
            return false;
        }
        return keep_going == JNI_TRUE && !qwen3_tts::is_synthesis_cancelled();
    };

    auto on_stream_chunk = [&](const qwen3_tts::tts_audio_chunk & chunk) -> bool {
        if (qwen3_tts::is_synthesis_cancelled() || env->ExceptionCheck()) {
            return false;
        }
        if (!chunk.samples || chunk.n_samples <= 0) {
            return true;
        }

        const int sr = chunk.sample_rate > 0 ? chunk.sample_rate : 24000;
        last_stream_sr = sr;
        stream_stretcher.ensure_sample_rate(sr);

        std::vector<float> processed;
        stream_stretcher.process(chunk.samples, (size_t) chunk.n_samples, processed);
        if (processed.empty()) {
            return true;
        }
        return emit_pcm_to_java(processed.data(), processed.size(), sr);
    };

    // synth_mode:
    //   0 = Plain (Voice Design / CustomVoice Speakers)
    //   1 = Reference WAV Audio (Fast Zero-Shot or Auto Full-ICL when ref_text is provided)
    //   2 = Cached Speaker Embedding (.bin)
    //   3 = Cached Full-ICL Voice Profile (.json)
    if (synth_mode == 0) {
        result = use_streaming
            ? wrapper->tts.synthesize_streaming(text, on_stream_chunk, stream_params)
            : wrapper->tts.synthesize(text, params);
    } else if (synth_mode == 1) {
        result = use_streaming
            ? wrapper->tts.synthesize_with_voice_streaming(text, ref_path, on_stream_chunk, stream_params)
            : wrapper->tts.synthesize_with_voice(text, ref_path, params);
    } else if (synth_mode == 2) {
        std::vector<float> embedding;
        if (!qwen3_tts::load_speaker_embedding_file(ref_path, embedding)) {
            wrapper->last_error = "Failed to load speaker embedding profile: " + ref_path;
            wrapper->tts.set_progress_callback(nullptr);
            return nullptr;
        }
        result = use_streaming
            ? wrapper->tts.synthesize_with_speaker_embedding_streaming(text, embedding, on_stream_chunk, stream_params)
            : wrapper->tts.synthesize_with_speaker_embedding(text, embedding, params);
    } else if (synth_mode == 3) {
        qwen3_tts::icl_prompt prompt;
        if (qwen3_tts::load_icl_prompt_file(ref_path, prompt)) {
            params.reference_text = prompt.reference_text;
            params.reference_token_ids = prompt.reference_token_ids;
            params.reference_codes = prompt.reference_codes;
            stream_params.generation = params;
            result = use_streaming
                ? wrapper->tts.synthesize_with_speaker_embedding_streaming(
                      text, prompt.speaker_embedding, on_stream_chunk, stream_params)
                : wrapper->tts.synthesize_with_speaker_embedding(
                      text, prompt.speaker_embedding, params);
        } else {
            // Also support speaker-embedding-only .json profiles exported by desktop voicecli
            std::vector<float> embedding;
            if (!qwen3_tts::load_speaker_embedding_file(ref_path, embedding)) {
                wrapper->last_error = "Failed to load voice profile: " + ref_path;
                wrapper->tts.set_progress_callback(nullptr);
                return nullptr;
            }
            result = use_streaming
                ? wrapper->tts.synthesize_with_speaker_embedding_streaming(
                      text, embedding, on_stream_chunk, stream_params)
                : wrapper->tts.synthesize_with_speaker_embedding(
                      text, embedding, params);
        }
    } else {
        wrapper->last_error = "Unsupported synthesis mode";
        wrapper->tts.set_progress_callback(nullptr);
        return nullptr;
    }

    wrapper->tts.set_progress_callback(nullptr);

    if (use_streaming && result.success && !qwen3_tts::is_synthesis_cancelled() && !env->ExceptionCheck()) {
        std::vector<float> tail_pcm;
        stream_stretcher.flush(tail_pcm);
        if (!tail_pcm.empty()) {
            emit_pcm_to_java(tail_pcm.data(), tail_pcm.size(), last_stream_sr);
        }
    }

    if (stats_out && env->GetArrayLength(stats_out) >= 4) {
        jlong buf[4] = {
            (jlong) (result.sample_rate > 0 ? result.sample_rate : 24000),
            (jlong) result.t_total_ms,
            (jlong) result.t_ttfa_ms,
            (jlong) (result.success ? 1 : 0)
        };
        env->SetLongArrayRegion(stats_out, 0, 4, buf);
    }

    if (!result.success || result.audio.empty()) {
        wrapper->last_error = result.error_msg.empty() ? wrapper->tts.get_error() : result.error_msg;
        return nullptr;
    }

    wrapper->last_error.clear();
    jfloatArray out_arr = env->NewFloatArray((jsize) result.audio.size());
    if (!out_arr) {
        wrapper->last_error = "Out of memory allocating audio array";
        return nullptr;
    }
    env->SetFloatArrayRegion(out_arr, 0, (jsize) result.audio.size(), result.audio.data());
    return out_arr;
}

JNIEXPORT jfloatArray JNICALL
Java_io_github_ultrapg_voicemobile_engine_VoiceEngineBridge_nativePostProcessAndSaveWav(
    JNIEnv * env,
    jobject /* thiz */,
    jobjectArray j_chunks,
    jint sample_rate,
    jfloat speed,
    jboolean normalize,
    jboolean multi_chunk_stitch,
    jstring j_output_wav_path
) {
    if (!j_chunks) return nullptr;
    const jsize num_chunks = env->GetArrayLength(j_chunks);
    if (num_chunks <= 0) return nullptr;

    const int sr = sample_rate > 0 ? (int) sample_rate : 24000;
    const size_t pause_samples = (size_t) ((sr * 150) / 1000); // 150ms natural breathing pause
    std::vector<float> master;

    for (jsize idx = 0; idx < num_chunks; ++idx) {
        auto j_chunk = reinterpret_cast<jfloatArray>(env->GetObjectArrayElement(j_chunks, idx));
        if (!j_chunk) continue;
        const jsize len = env->GetArrayLength(j_chunk);
        if (len <= 0) {
            env->DeleteLocalRef(j_chunk);
            continue;
        }
        std::vector<float> buf((size_t) len);
        env->GetFloatArrayRegion(j_chunk, 0, len, buf.data());
        env->DeleteLocalRef(j_chunk);

        if (num_chunks > 1 && multi_chunk_stitch == JNI_TRUE) {
            voicemobile::trim_and_fade_chunk(buf, sr);
            if (!master.empty() && !buf.empty()) {
                master.insert(master.end(), pause_samples, 0.0f);
            }
        }
        master.insert(master.end(), buf.begin(), buf.end());
    }

    if (master.empty()) {
        return nullptr;
    }

    // Apply pitch-preserving SOLA time-stretching if speed != 1.0x
    if (std::fabs((float) speed - 1.0f) >= 0.005f) {
        master = voicemobile::sola_time_stretch(master.data(), master.size(), sr, (float) speed);
    }

    // Apply DC removal + -0.5 dBFS peak normalization if enabled
    if (normalize == JNI_TRUE) {
        voicemobile::normalize_audio_peak(master, 0.944f);
    }

    const std::string out_path = jstring_to_utf8(env, j_output_wav_path);
    if (!voicemobile::write_wav_pcm16(out_path, master.data(), master.size(), sr)) {
        return nullptr;
    }

    // Compute [durationSeconds, bar0..bar95] envelope for minimalist Material 3 waveform player
    constexpr int kBars = 96;
    std::vector<float> summary(1 + kBars, 0.0f);
    summary[0] = (float) ((double) master.size() / (double) sr);

    const size_t total = master.size();
    float max_bar = 1e-4f;
    for (int b = 0; b < kBars; ++b) {
        const size_t s0 = (total * (size_t) b) / (size_t) kBars;
        const size_t s1 = std::max(s0 + 1, (total * (size_t) (b + 1)) / (size_t) kBars);
        double sq = 0.0;
        size_t count = 0;
        for (size_t i = s0; i < s1 && i < total; ++i) {
            const double v = (double) master[i];
            sq += v * v;
            count++;
        }
        const float rms = count > 0 ? (float) std::sqrt(sq / (double) count) : 0.0f;
        summary[1 + b] = rms;
        if (rms > max_bar) max_bar = rms;
    }
    for (int b = 0; b < kBars; ++b) {
        summary[1 + b] = std::clamp(summary[1 + b] / max_bar, 0.06f, 1.0f);
    }

    jfloatArray out_summary = env->NewFloatArray((jsize) summary.size());
    if (!out_summary) return nullptr;
    env->SetFloatArrayRegion(out_summary, 0, (jsize) summary.size(), summary.data());
    return out_summary;
}

// -----------------------------------------------------------------------------
// VoxCPM2 2B JNI Entry Points
// -----------------------------------------------------------------------------

JNIEXPORT jboolean JNICALL
Java_io_github_ultrapg_voicemobile_engine_VoiceEngineBridge_nativePeekIsVoxCpm2(
    JNIEnv * env,
    jobject /* thiz */,
    jstring j_gguf_path
) {
    const std::string path = jstring_to_utf8(env, j_gguf_path);
    if (path.empty()) return JNI_FALSE;
    return voxcpm2_peek_model_arch(path.c_str()) == 1 ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jlong JNICALL
Java_io_github_ultrapg_voicemobile_engine_VoiceEngineBridge_nativeVoxCpm2CreateContext(
    JNIEnv * /* env */,
    jobject /* thiz */
) {
    voxcpm2_context_t * ctx = voxcpm2_init();
    if (!ctx) return 0;
    auto * wrapper = new VoxCpm2Wrapper();
    wrapper->ctx = ctx;
    return reinterpret_cast<jlong>(wrapper);
}

JNIEXPORT void JNICALL
Java_io_github_ultrapg_voicemobile_engine_VoiceEngineBridge_nativeVoxCpm2DestroyContext(
    JNIEnv * /* env */,
    jobject /* thiz */,
    jlong ctx_ptr
) {
    auto * wrapper = reinterpret_cast<VoxCpm2Wrapper *>(ctx_ptr);
    if (!wrapper) return;
    if (wrapper->ctx) {
        voxcpm2_free(wrapper->ctx);
        wrapper->ctx = nullptr;
    }
    delete wrapper;
}

JNIEXPORT jboolean JNICALL
Java_io_github_ultrapg_voicemobile_engine_VoiceEngineBridge_nativeVoxCpm2LoadModel(
    JNIEnv * env,
    jobject /* thiz */,
    jlong ctx_ptr,
    jstring j_gguf_path,
    jboolean encoder_only
) {
    auto * wrapper = reinterpret_cast<VoxCpm2Wrapper *>(ctx_ptr);
    if (!wrapper || !wrapper->ctx) return JNI_FALSE;

    const std::string path = jstring_to_utf8(env, j_gguf_path);
    JNI_LOGI("voxcpm2 load start: %s (encoder_only=%d)", path.c_str(), encoder_only == JNI_TRUE ? 1 : 0);
    const int64_t t0 = steady_now_ms();
    const int32_t ok = (encoder_only == JNI_TRUE)
        ? voxcpm2_load_encoder_only(wrapper->ctx, path.c_str())
        : voxcpm2_load_model(wrapper->ctx, path.c_str());

    if (ok == 0) {
        const char * err = voxcpm2_get_last_error(wrapper->ctx);
        wrapper->last_error = err ? err : "Failed to load VoxCPM2 model";
        JNI_LOGE("voxcpm2 load failed: %s", wrapper->last_error.c_str());
        return JNI_FALSE;
    }
    JNI_LOGI("voxcpm2 load ok (%lld ms)", static_cast<long long>(steady_now_ms() - t0));
    wrapper->last_error.clear();
    return JNI_TRUE;
}

JNIEXPORT jstring JNICALL
Java_io_github_ultrapg_voicemobile_engine_VoiceEngineBridge_nativeVoxCpm2GetLastError(
    JNIEnv * env,
    jobject /* thiz */,
    jlong ctx_ptr
) {
    auto * wrapper = reinterpret_cast<VoxCpm2Wrapper *>(ctx_ptr);
    if (!wrapper) return env->NewStringUTF("VoxCPM2 context is null");
    const char * ctx_err = wrapper->ctx ? voxcpm2_get_last_error(wrapper->ctx) : "";
    const std::string err = !wrapper->last_error.empty()
        ? wrapper->last_error
        : (ctx_err ? std::string(ctx_err) : std::string());
    return env->NewStringUTF(err.c_str());
}

JNIEXPORT jboolean JNICALL
Java_io_github_ultrapg_voicemobile_engine_VoiceEngineBridge_nativeVoxCpm2ExtractProfile(
    JNIEnv * env,
    jobject /* thiz */,
    jlong ctx_ptr,
    jstring j_ref_wav_path,
    jstring j_prompt_wav_path,
    jstring j_prompt_text,
    jstring j_out_profile_path
) {
    auto * wrapper = reinterpret_cast<VoxCpm2Wrapper *>(ctx_ptr);
    if (!wrapper || !wrapper->ctx) return JNI_FALSE;

    const std::string ref_wav = jstring_to_utf8(env, j_ref_wav_path);
    const std::string prompt_wav = jstring_to_utf8(env, j_prompt_wav_path);
    const std::string prompt_text = jstring_to_utf8(env, j_prompt_text);
    const std::string out_path = jstring_to_utf8(env, j_out_profile_path);

    const char * ref_c = ref_wav.empty() ? nullptr : ref_wav.c_str();
    const char * prm_c = prompt_wav.empty() ? nullptr : prompt_wav.c_str();
    const char * txt_c = prompt_text.empty() ? nullptr : prompt_text.c_str();

    if (voxcpm2_extract_profile(wrapper->ctx, ref_c, prm_c, txt_c, out_path.c_str()) == 0) {
        const char * err = voxcpm2_get_last_error(wrapper->ctx);
        wrapper->last_error = err ? err : "Failed to extract VoxCPM2 voice profile";
        return JNI_FALSE;
    }
    wrapper->last_error.clear();
    return JNI_TRUE;
}

JNIEXPORT jfloatArray JNICALL
Java_io_github_ultrapg_voicemobile_engine_VoiceEngineBridge_nativeVoxCpm2SynthesizeChunk(
    JNIEnv * env,
    jobject /* thiz */,
    jlong ctx_ptr,
    jstring j_text,
    jstring j_style_prompt,
    jstring j_ref_wav_path,
    jstring j_prompt_wav_path,
    jstring j_ref_text,
    jstring j_profile_path,
    jfloat cfg_scale,
    jint diffusion_steps,
    jfloat temperature,
    jlong seed,
    jboolean retry_badcase,
    jint max_patches,
    jboolean streaming,
    jfloat stream_speed,
    jobject callback_obj,
    jlongArray stats_out
) {
    auto * wrapper = reinterpret_cast<VoxCpm2Wrapper *>(ctx_ptr);
    if (!wrapper || !wrapper->ctx) return nullptr;

    qwen3_tts::set_synthesis_cancelled(false);

    const std::string text = jstring_to_utf8(env, j_text);
    const std::string style_prompt = jstring_to_utf8(env, j_style_prompt);
    const std::string ref_wav = jstring_to_utf8(env, j_ref_wav_path);
    const std::string prompt_wav = jstring_to_utf8(env, j_prompt_wav_path);
    const std::string ref_text = jstring_to_utf8(env, j_ref_text);
    const std::string profile_path = jstring_to_utf8(env, j_profile_path);

    const std::string styled_text = format_voxcpm2_styled_text(style_prompt, text);

    const char * eff_ref = nullptr;
    const char * eff_prompt = nullptr;
    const char * eff_text = ref_text.empty() ? nullptr : ref_text.c_str();
    const char * eff_profile = profile_path.empty() ? nullptr : profile_path.c_str();

    if (!eff_profile) {
        if (!ref_wav.empty()) {
            eff_ref = ref_wav.c_str();
        }
        if (!prompt_wav.empty()) {
            eff_prompt = prompt_wav.c_str();
        } else if (!ref_wav.empty() && !ref_text.empty()) {
            // Match voicecli Ultimate/Continuation cloning behavior when transcript is provided
            eff_prompt = ref_wav.c_str();
        }
    }

    jmethodID mid_on_progress = nullptr;
    jmethodID mid_on_chunk = nullptr;
    if (callback_obj != nullptr) {
        jclass cb_cls = env->GetObjectClass(callback_obj);
        if (cb_cls) {
            mid_on_progress = env->GetMethodID(cb_cls, "onProgress", "(II)V");
            mid_on_chunk = env->GetMethodID(cb_cls, "onAudioChunk", "([FI)Z");
            env->DeleteLocalRef(cb_cls);
        }
    }

    const bool use_streaming = (streaming == JNI_TRUE && mid_on_chunk != nullptr);
    JNI_LOGI("voxcpm2 synth start: chars=%zu stream=%d steps=%d cfg=%.2f threads=%d",
             styled_text.size(), use_streaming ? 1 : 0, (int) diffusion_steps, (float) cfg_scale,
             qwen3_tts::get_cpu_thread_count());
    voicemobile::StreamingSpeedStretcher stream_stretcher(48000, (float) stream_speed);

    VoxCpm2JniCallbackState cb_state;
    cb_state.env = env;
    cb_state.callback_obj = callback_obj;
    cb_state.mid_on_progress = mid_on_progress;
    cb_state.mid_on_chunk = mid_on_chunk;
    cb_state.stretcher = use_streaming ? &stream_stretcher : nullptr;
    cb_state.last_stream_sr = 48000;
    cb_state.t_start_ms = steady_now_ms();
    cb_state.t_ttfa_ms = -1;

    voxcpm2_params_t params = voxcpm2_default_params();
    params.n_threads = qwen3_tts::get_cpu_thread_count();
    params.cfg_value = std::clamp((float) cfg_scale, 1.0f, 5.0f);
    params.inference_timesteps = std::clamp((int32_t) diffusion_steps, 2, 50);
    params.temperature = std::clamp((float) temperature, 0.05f, 2.5f);
    params.seed = (int64_t) seed;
    params.retry_badcase = (retry_badcase == JNI_TRUE) ? 1 : 0;
    params.max_patches = std::clamp((int32_t) max_patches, 64, 4096);
    params.streaming = use_streaming ? 1 : 0;

    if (mid_on_progress) {
        voxcpm2_set_phase_progress_callback(wrapper->ctx, on_voxcpm2_phase_progress, &cb_state);
    } else {
        voxcpm2_set_phase_progress_callback(wrapper->ctx, nullptr, nullptr);
    }

    voxcpm2_result_t result;
    if (use_streaming) {
        result = voxcpm2_synthesize_streaming(
            wrapper->ctx,
            styled_text.c_str(),
            eff_ref,
            eff_prompt,
            eff_text,
            eff_profile,
            params,
            on_voxcpm2_audio_chunk,
            &cb_state
        );
    } else if (eff_profile) {
        result = voxcpm2_synthesize_with_profile(
            wrapper->ctx,
            styled_text.c_str(),
            eff_profile,
            params
        );
    } else if (eff_ref || eff_prompt) {
        result = voxcpm2_synthesize_clone(
            wrapper->ctx,
            styled_text.c_str(),
            eff_ref,
            eff_prompt,
            eff_text,
            params
        );
    } else {
        result = voxcpm2_synthesize(
            wrapper->ctx,
            styled_text.c_str(),
            params
        );
    }

    voxcpm2_set_phase_progress_callback(wrapper->ctx, nullptr, nullptr);

    if (use_streaming && result.success && !qwen3_tts::is_synthesis_cancelled() && !env->ExceptionCheck()) {
        std::vector<float> tail_pcm;
        stream_stretcher.flush(tail_pcm);
        if (!tail_pcm.empty()) {
            emit_voxcpm2_pcm_to_java(&cb_state, tail_pcm.data(), tail_pcm.size(), cb_state.last_stream_sr);
        }
    }

    const int64_t sr_out = result.sample_rate > 0 ? result.sample_rate : 48000;
    const int64_t ttfa_out = use_streaming
        ? cb_state.t_ttfa_ms
        : (result.t_prefill_ms + result.t_dit_ms);

    if (stats_out && env->GetArrayLength(stats_out) >= 4) {
        jlong buf[4] = {
            (jlong) sr_out,
            (jlong) result.t_total_ms,
            (jlong) ttfa_out,
            (jlong) (result.success ? 1 : 0)
        };
        env->SetLongArrayRegion(stats_out, 0, 4, buf);
    }

    if (!result.success || !result.audio || result.audio_len <= 0) {
        const char * ctx_err = voxcpm2_get_last_error(wrapper->ctx);
        wrapper->last_error = (result.error_msg && result.error_msg[0] != '\0')
            ? std::string(result.error_msg)
            : (ctx_err ? std::string(ctx_err) : std::string("VoxCPM2 synthesis failed"));
        JNI_LOGE("voxcpm2 synth failed: %s", wrapper->last_error.c_str());
        voxcpm2_free_result(result);
        return nullptr;
    }
    JNI_LOGI("voxcpm2 synth ok: patches=%d samples=%d total=%lldms",
             result.patches_generated, result.audio_len, static_cast<long long>(result.t_total_ms));

    wrapper->last_error.clear();
    jfloatArray out_arr = env->NewFloatArray((jsize) result.audio_len);
    if (!out_arr) {
        wrapper->last_error = "Out of memory allocating 48 kHz audio array";
        voxcpm2_free_result(result);
        return nullptr;
    }
    env->SetFloatArrayRegion(out_arr, 0, (jsize) result.audio_len, result.audio);
    voxcpm2_free_result(result);
    return out_arr;
}

} // extern "C"
