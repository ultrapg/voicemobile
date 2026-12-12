# Voice Mobile

**Voice Mobile** is the native Android mobile counterpart to [voicecli](https://github.com/ultrapg/voicecli) — an offline, on-device dual-engine **VoxCPM2 2B** (`48 kHz`) and **Qwen3-TTS** (`0.6B` & `1.7B`, `24 kHz`) neural speech synthesis, voice cloning, and voice design studio built for **Android 15 through Android 17** (`minSdk = 35`, `targetSdk = 37`, 16 KB ELF page-size aligned) with a minimalistic **Material Design 3** interface and pure multi-core **ARM64 SIMD CPU** inference.

All synthesis, speaker/acoustic encoding, neural vocoding, streaming playback, and audio DSP run **100% locally on-device** with zero cloud APIs, zero telemetry, and no command line required. Network access is used solely when downloading GGUF model weights from Hugging Face.

---

## Installation

Download **`VoiceMobile_release.apk`** from the [Latest GitHub Release](https://github.com/ultrapg/voicemobile/releases/latest) and install it on any `arm64-v8a` device running **Android 15, 16, or 17**.

Models can be fetched on demand inside the app (automatically on first synthesis or from the **Models** tab) or imported offline from local `.gguf` files.

---

## Engines & Capabilities

### VoxCPM2 2B Engine (`48 kHz` Studio Output · Single Unified GGUF)
- **Complete Native C++17 VoxCPM2 Stack**: Runs all four MiniCPM-4 transformer stacks (28-layer Text-Semantic LM, 8-layer Residual Acoustic LM, 12-layer Local Encoder, and 12-layer Local DiT Flow-Matching Diffusion Transformer), FSQ bottleneck, SentencePiece BPE tokenizer (with CJK handling), and AudioVAE V2 encoder/decoder.
- **Direct Multilingual TTS (`Speak`)**: Automatic multilingual synthesis across 30 languages (`en`, `zh` + dialects, `ja`, `ko`, `de`, `fr`, `es`, `it`, `pt`, `ru`, `ar`, `hi`, and 18 more) with optional vocal style hints — no fixed speaker selection required.
- **Zero-Shot, Controllable & Ultimate Continuation Cloning (`Clone`)**:
  - **Reference Cloning**: Clone speaker identity cleanly from 3–10 s mic or imported audio without leaking reference prosody.
  - **Controllable Cloning**: Add natural-language emotion/style directions on top of cloned voice identity.
  - **Ultimate Continuation Cloning**: Supply a transcript (and optional distinct continuation clip) for full semantic-acoustic continuation.
- **Voice Design (`Design`)**: Natural-language vocal/style prompting (`(style)text`) at `48 kHz` (style prompt optional).
- **Live 48 kHz Streaming & Controls**: Patch-by-patch streaming AudioVAE V2 decoding, configurable **CFM Diffusion Steps** (`4–24`), **CFG-Zero* Guidance Scale** (`1.0–4.0`), **CFM Noise Temperature** (`0.2–1.5`), **Max Patches**, **Auto-Retry Badcase**, and deterministic **RNG Seed**.
- **Voice Profiles (`.vcp2` / `.json`)**: Pre-extract AudioVAE reference & continuation latent patches into compact binary `.vcp2` (`VCP2PROF`) or portable `.json` (`voxcpm2_profile_v1`) profiles compatible with desktop `voicecli`.

### Qwen3-TTS Engine (`0.6B` & `1.7B` · `24 kHz`)
- **Speak (Built-In Studio Speakers)**: 9 built-in speakers (`Vivian`, `Serena`, `Ryan`, `Aiden`, `Uncle Fu`, `Ono Anna`, `Sohee`, `Eric`, `Dylan`, or custom speaker tables) across 11 languages/auto-detect, with optional emotion & delivery instructions on `1.7B` models.
- **Clone (`Zero-Shot` & `Full-ICL`)**: ECAPA-TDNN x-vector or Full In-Context Learning with reusable `.bin` embeddings and `.json` Full-ICL profiles compatible with `voicecli`.
- **Voice Design (`1.7B VoiceDesign`)**: Generate voices from natural-language acoustic descriptions with 6 studio style presets.

### Audio DSP & System Integration
- **Asynchronous Live Streaming**: Underrun-free `AudioTrack` (`ENCODING_PCM_FLOAT`) streaming pipeline with `48 kHz` (VoxCPM2) and `24 kHz` (Qwen3-TTS) live playback, full buffer draining, and TTFA/RTF telemetry.
- **Pitch-Preserving Speed (`0.25x–3.00x`)**: Native C++ O(1) prefix-sum **SOLA** time-stretcher across both batch and live streaming output.
- **Mastering & Long-Form Chunking**: Two-pass DC offset removal, `-0.5 dBFS` peak normalization, Markdown/HTML cleaning, linguistic sentence/clause chunking, and Android Share (`ACTION_SEND`) + text-selection (`ACTION_PROCESS_TEXT`) targets.

---

## Supported GGUF Models (All 31 Official Models)

### VoxCPM2 2B (`NANI-Nithin/VoxCPM2-GGUF`, fallback mirror `audio-cpp/audio.cpp-gguf`)
| Model File | Quantization | Approx. Size | Notes |
| :--- | :---: | :---: | :--- |
| `voxcpm2-Q4_K.gguf` | `Q4_K` | 1,798 MB | Recommended mobile CPU default |
| `voxcpm2-Q3_K.gguf` | `Q3_K` | 1,527 MB | Ultra-compact 3-bit |
| `voxcpm2-Q5_K.gguf` | `Q5_K` | 2,053 MB | Balanced 5-bit precision |
| `voxcpm2-Q6_K.gguf` | `Q6_K` | 2,324 MB | Near-lossless 6-bit |
| `voxcpm2-Q8_0.gguf` | `Q8_0` | 2,818 MB | 8-bit reference precision |
| `voxcpm2-F16.gguf` | `F16` | 4,551 MB | Unquantized FP16 |
| `voxcpm2-BF16.gguf` | `BF16` | 4,551 MB | Unquantized BF16 |

### Qwen3-TTS (`Serveurperso/Qwen3-TTS-GGUF`)
| Model Family | Role | `Q4_K_M` | `Q8_0` | `BF16` | `F32` |
| :--- | :--- | :---: | :---: | :---: | :---: |
| `qwen-talker-0.6b-customvoice` | Speak (Built-In Speakers) | 577 MB | 924 MB | 1,733 MB | 3,461 MB |
| `qwen-talker-0.6b-base` | Clone & Voice Profiles | 600 MB | 947 MB | 1,756 MB | 3,495 MB |
| `qwen-talker-1.7b-customvoice` | Speak + Emotion Steering | 1,128 MB | 1,948 MB | 3,662 MB | 7,317 MB |
| `qwen-talker-1.7b-base` | Clone & Voice Profiles | 1,163 MB | 1,983 MB | 3,697 MB | 7,363 MB |
| `qwen-talker-1.7b-voicedesign` | Voice Design *(1.7B only)* | 1,128 MB | 1,948 MB | 3,662 MB | 7,317 MB |
| `qwen-tokenizer-12hz` | Shared 12Hz Codec / Vocoder | 243 MB | 278 MB | 342 MB | 617 MB |

---

## System Requirements

- **Android Version**: Android 15, 16, or 17 (`API 35–37`)
- **CPU ABI**: `arm64-v8a` (ARM64 SIMD CPU, 16 KB ELF page-size aligned)
- **Memory**: 6 GB RAM minimum (enable *Low-Memory Mode* with `Qwen3-TTS 0.6B Q4_K_M`); 8 GB+ RAM recommended for `1.7B` & `VoxCPM2 2B` models

---

## Building from Source

### Prerequisites
- JDK 17+
- Android SDK Platform 37 (`compileSdk = 37`), Android NDK `27.2.12479018`, and CMake `3.22.1`

### Build & Unit Tests
```bash
./gradlew testReleaseUnitTest assembleRelease
```

The release APK is generated at `app/build/outputs/apk/release/app-release.apk` (optionally signed via `RELEASE_KEYSTORE`, `RELEASE_STORE_PASSWORD`, `RELEASE_KEY_ALIAS`, and `RELEASE_KEY_PASSWORD`).

---

## Credits & License

- **Upstream CLI**: [ultrapg/voicecli](https://github.com/ultrapg/voicecli)
- **VoxCPM2**: OpenBMB ([OpenBMB/VoxCPM](https://github.com/OpenBMB/VoxCPM), GGUF weights from [`NANI-Nithin/VoxCPM2-GGUF`](https://huggingface.co/NANI-Nithin/VoxCPM2-GGUF) & [`audio-cpp/audio.cpp-gguf`](https://huggingface.co/audio-cpp/audio.cpp-gguf))
- **Qwen3-TTS C++ Engine & GGUF Weights**: [Serveurperso/Qwen3-TTS-GGUF](https://huggingface.co/Serveurperso/Qwen3-TTS-GGUF) / [qwen3-tts.cpp](https://github.com/Serveurperso/qwen3-tts.cpp)
- **GGML ARM64 CPU Tensor Runtime**: [ggml-org/llama.cpp](https://github.com/ggml-org/llama.cpp)
- **License**: [GNU General Public License v3.0](LICENSE)
