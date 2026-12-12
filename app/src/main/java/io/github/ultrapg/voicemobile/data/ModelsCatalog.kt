package io.github.ultrapg.voicemobile.data

import io.github.ultrapg.voicemobile.engine.SynthesisMode
import java.io.File
import java.io.RandomAccessFile

enum class ModelEngine(
    val id: String,
    val label: String,
    val sampleRateHz: Int
) {
    QWEN3_TTS("qwen3_tts", "Qwen3-TTS", 24_000),
    VOXCPM2("voxcpm2", "VoxCPM2 2B", 48_000)
}

enum class ModelSizeTier(
    val engine: ModelEngine,
    val id: String,
    val label: String,
    val shortLabel: String,
    val description: String
) {
    SIZE_06B(
        engine = ModelEngine.QWEN3_TTS,
        id = "0.6b",
        label = "Qwen3-TTS 0.6B",
        shortLabel = "0.6B",
        description = "Fast, lightweight 24 kHz mobile talker for Speak & Clone (uses 1.7B for Voice Design)"
    ),
    SIZE_17B(
        engine = ModelEngine.QWEN3_TTS,
        id = "1.7b",
        label = "Qwen3-TTS 1.7B",
        shortLabel = "1.7B",
        description = "Flagship 24 kHz talker across Speak (with emotion instructions), Clone & Voice Design"
    ),
    VOXCPM2_2B(
        engine = ModelEngine.VOXCPM2,
        id = "voxcpm2",
        label = "VoxCPM2 2B",
        shortLabel = "VoxCPM2",
        description = "48 kHz multilingual 30-language studio TTS, Voice Design & Cloning (single unified GGUF)"
    )
}

enum class ModelQuantization(
    val id: String,
    val label: String,
    val shortTag: String
) {
    Q3_K("Q3_K", "Q3_K (3-bit)", "Q3_K"),
    Q4_K("Q4_K", "Q4_K (4-bit)", "Q4_K"),
    Q4_K_M("Q4_K_M", "Q4_K_M (4-bit)", "Q4_K_M"),
    Q5_K("Q5_K", "Q5_K (5-bit)", "Q5_K"),
    Q6_K("Q6_K", "Q6_K (6-bit)", "Q6_K"),
    Q8_0("Q8_0", "Q8_0 (8-bit)", "Q8_0"),
    F16("F16", "F16 (16-bit)", "F16"),
    BF16("BF16", "BF16 (16-bit)", "BF16"),
    F32("F32", "F32 (32-bit)", "F32");

    companion object {
        fun forEngine(engine: ModelEngine): List<ModelQuantization> = when (engine) {
            ModelEngine.QWEN3_TTS -> listOf(Q4_K_M, Q8_0, BF16, F32)
            ModelEngine.VOXCPM2 -> listOf(Q3_K, Q4_K, Q5_K, Q6_K, Q8_0, F16, BF16)
        }
    }
}

enum class ModelRole(
    val id: String,
    val label: String
) {
    SPEAK("speak", "Speak (CustomVoice)"),
    CLONE("clone", "Clone & Profiles (Base)"),
    DESIGN("style", "Voice Design"),
    CODEC("codec", "12Hz Audio Codec"),
    VOXCPM2_UNIFIED("voxcpm2", "VoxCPM2 2B (All Modes)")
}

enum class ModelPreset(
    val id: String,
    val sizeTier: ModelSizeTier,
    val quantization: ModelQuantization,
    val title: String,
    val badge: String,
    val summary: String,
    val styleModelFile: String,
    val cloneModelFile: String,
    val speakModelFile: String,
    val codecModelFile: String
) {
    FAST_06B_Q8(
        id = "0.6b",
        sizeTier = ModelSizeTier.SIZE_06B,
        quantization = ModelQuantization.Q8_0,
        title = "Qwen3-TTS 0.6B · Q8_0",
        badge = "0.6B · Q8_0",
        summary = "Recommended balanced 8-bit 0.6B Q8_0 for Speak & Clone (~1.2 GB to start), 1.7B Q8_0 for Design",
        styleModelFile = "qwen-talker-1.7b-voicedesign-Q8_0.gguf",
        cloneModelFile = "qwen-talker-0.6b-base-Q8_0.gguf",
        speakModelFile = "qwen-talker-0.6b-customvoice-Q8_0.gguf",
        codecModelFile = "qwen-tokenizer-12hz-Q8_0.gguf"
    ),
    TINY_06B_Q4(
        id = "0.6b-q4",
        sizeTier = ModelSizeTier.SIZE_06B,
        quantization = ModelQuantization.Q4_K_M,
        title = "Qwen3-TTS 0.6B · Q4_K_M",
        badge = "0.6B · Q4_K_M",
        summary = "Smallest footprint (~850 MB to start) with 4-bit 0.6B Q4_K_M quantization",
        styleModelFile = "qwen-talker-1.7b-voicedesign-Q4_K_M.gguf",
        cloneModelFile = "qwen-talker-0.6b-base-Q4_K_M.gguf",
        speakModelFile = "qwen-talker-0.6b-customvoice-Q4_K_M.gguf",
        codecModelFile = "qwen-tokenizer-12hz-Q8_0.gguf"
    ),
    FAST_06B_BF16(
        id = "0.6b-bf16",
        sizeTier = ModelSizeTier.SIZE_06B,
        quantization = ModelQuantization.BF16,
        title = "Qwen3-TTS 0.6B · BF16",
        badge = "0.6B · BF16",
        summary = "Unquantized BFloat16 0.6B models for Speak & Clone, 1.7B BF16 for Design",
        styleModelFile = "qwen-talker-1.7b-voicedesign-BF16.gguf",
        cloneModelFile = "qwen-talker-0.6b-base-BF16.gguf",
        speakModelFile = "qwen-talker-0.6b-customvoice-BF16.gguf",
        codecModelFile = "qwen-tokenizer-12hz-BF16.gguf"
    ),
    FAST_06B_F32(
        id = "0.6b-f32",
        sizeTier = ModelSizeTier.SIZE_06B,
        quantization = ModelQuantization.F32,
        title = "Qwen3-TTS 0.6B · F32",
        badge = "0.6B · F32",
        summary = "Full 32-bit float 0.6B models for Speak & Clone, 1.7B F32 for Design",
        styleModelFile = "qwen-talker-1.7b-voicedesign-F32.gguf",
        cloneModelFile = "qwen-talker-0.6b-base-F32.gguf",
        speakModelFile = "qwen-talker-0.6b-customvoice-F32.gguf",
        codecModelFile = "qwen-tokenizer-12hz-F32.gguf"
    ),
    FULL_17B_Q4(
        id = "q4",
        sizeTier = ModelSizeTier.SIZE_17B,
        quantization = ModelQuantization.Q4_K_M,
        title = "Qwen3-TTS 1.7B · Q4_K_M",
        badge = "1.7B · Q4_K_M",
        summary = "Full 1.7B expressiveness & emotion steering across all modes in compact 4-bit quantization",
        styleModelFile = "qwen-talker-1.7b-voicedesign-Q4_K_M.gguf",
        cloneModelFile = "qwen-talker-1.7b-base-Q4_K_M.gguf",
        speakModelFile = "qwen-talker-1.7b-customvoice-Q4_K_M.gguf",
        codecModelFile = "qwen-tokenizer-12hz-BF16.gguf"
    ),
    FULL_17B_Q8(
        id = "q8",
        sizeTier = ModelSizeTier.SIZE_17B,
        quantization = ModelQuantization.Q8_0,
        title = "Qwen3-TTS 1.7B · Q8_0",
        badge = "1.7B · Q8_0",
        summary = "High-fidelity 8-bit 1.7B models across Speak, Clone & Voice Design",
        styleModelFile = "qwen-talker-1.7b-voicedesign-Q8_0.gguf",
        cloneModelFile = "qwen-talker-1.7b-base-Q8_0.gguf",
        speakModelFile = "qwen-talker-1.7b-customvoice-Q8_0.gguf",
        codecModelFile = "qwen-tokenizer-12hz-BF16.gguf"
    ),
    FULL_17B_BF16(
        id = "bf16",
        sizeTier = ModelSizeTier.SIZE_17B,
        quantization = ModelQuantization.BF16,
        title = "Qwen3-TTS 1.7B · BF16",
        badge = "1.7B · BF16",
        summary = "Uncompressed BFloat16 1.7B reference weights across all modes",
        styleModelFile = "qwen-talker-1.7b-voicedesign-BF16.gguf",
        cloneModelFile = "qwen-talker-1.7b-base-BF16.gguf",
        speakModelFile = "qwen-talker-1.7b-customvoice-BF16.gguf",
        codecModelFile = "qwen-tokenizer-12hz-BF16.gguf"
    ),
    FULL_17B_F32(
        id = "f32",
        sizeTier = ModelSizeTier.SIZE_17B,
        quantization = ModelQuantization.F32,
        title = "Qwen3-TTS 1.7B · F32",
        badge = "1.7B · F32",
        summary = "Full 32-bit float 1.7B reference weights across all modes",
        styleModelFile = "qwen-talker-1.7b-voicedesign-F32.gguf",
        cloneModelFile = "qwen-talker-1.7b-base-F32.gguf",
        speakModelFile = "qwen-talker-1.7b-customvoice-F32.gguf",
        codecModelFile = "qwen-tokenizer-12hz-F32.gguf"
    ),
    // --- VoxCPM2 2B (Unified Single-File GGUF, 48 kHz, 30 Languages) ---
    VOXCPM2_Q4(
        id = "voxcpm2-q4",
        sizeTier = ModelSizeTier.VOXCPM2_2B,
        quantization = ModelQuantization.Q4_K,
        title = "VoxCPM2 2B · Q4_K",
        badge = "VoxCPM2 · Q4_K",
        summary = "Recommended 48 kHz VoxCPM2 2B CPU default (1.80 GB single GGUF · Speak, Clone & Voice Design)",
        styleModelFile = "voxcpm2-Q4_K.gguf",
        cloneModelFile = "voxcpm2-Q4_K.gguf",
        speakModelFile = "voxcpm2-Q4_K.gguf",
        codecModelFile = ""
    ),
    VOXCPM2_Q3(
        id = "voxcpm2-q3",
        sizeTier = ModelSizeTier.VOXCPM2_2B,
        quantization = ModelQuantization.Q3_K,
        title = "VoxCPM2 2B · Q3_K",
        badge = "VoxCPM2 · Q3_K",
        summary = "Ultra-compact 3-bit VoxCPM2 2B GGUF (1.53 GB · 48 kHz Direct, Clone & Voice Design)",
        styleModelFile = "voxcpm2-Q3_K.gguf",
        cloneModelFile = "voxcpm2-Q3_K.gguf",
        speakModelFile = "voxcpm2-Q3_K.gguf",
        codecModelFile = ""
    ),
    VOXCPM2_Q5(
        id = "voxcpm2-q5",
        sizeTier = ModelSizeTier.VOXCPM2_2B,
        quantization = ModelQuantization.Q5_K,
        title = "VoxCPM2 2B · Q5_K",
        badge = "VoxCPM2 · Q5_K",
        summary = "Balanced 5-bit VoxCPM2 2B GGUF (2.05 GB · 48 kHz Direct, Clone & Voice Design)",
        styleModelFile = "voxcpm2-Q5_K.gguf",
        cloneModelFile = "voxcpm2-Q5_K.gguf",
        speakModelFile = "voxcpm2-Q5_K.gguf",
        codecModelFile = ""
    ),
    VOXCPM2_Q6(
        id = "voxcpm2-q6",
        sizeTier = ModelSizeTier.VOXCPM2_2B,
        quantization = ModelQuantization.Q6_K,
        title = "VoxCPM2 2B · Q6_K",
        badge = "VoxCPM2 · Q6_K",
        summary = "Near-lossless 6-bit VoxCPM2 2B GGUF (2.32 GB · 48 kHz Direct, Clone & Voice Design)",
        styleModelFile = "voxcpm2-Q6_K.gguf",
        cloneModelFile = "voxcpm2-Q6_K.gguf",
        speakModelFile = "voxcpm2-Q6_K.gguf",
        codecModelFile = ""
    ),
    VOXCPM2_Q8(
        id = "voxcpm2-q8",
        sizeTier = ModelSizeTier.VOXCPM2_2B,
        quantization = ModelQuantization.Q8_0,
        title = "VoxCPM2 2B · Q8_0",
        badge = "VoxCPM2 · Q8_0",
        summary = "High-precision 8-bit VoxCPM2 2B GGUF (2.82 GB · 48 kHz Direct, Clone & Voice Design)",
        styleModelFile = "voxcpm2-Q8_0.gguf",
        cloneModelFile = "voxcpm2-Q8_0.gguf",
        speakModelFile = "voxcpm2-Q8_0.gguf",
        codecModelFile = ""
    ),
    VOXCPM2_F16(
        id = "voxcpm2-f16",
        sizeTier = ModelSizeTier.VOXCPM2_2B,
        quantization = ModelQuantization.F16,
        title = "VoxCPM2 2B · F16",
        badge = "VoxCPM2 · F16",
        summary = "Unquantized FP16 VoxCPM2 2B GGUF (4.55 GB · high-RAM devices)",
        styleModelFile = "voxcpm2-F16.gguf",
        cloneModelFile = "voxcpm2-F16.gguf",
        speakModelFile = "voxcpm2-F16.gguf",
        codecModelFile = ""
    ),
    VOXCPM2_BF16(
        id = "voxcpm2-bf16",
        sizeTier = ModelSizeTier.VOXCPM2_2B,
        quantization = ModelQuantization.BF16,
        title = "VoxCPM2 2B · BF16",
        badge = "VoxCPM2 · BF16",
        summary = "Unquantized BFloat16 VoxCPM2 2B GGUF (4.55 GB · high-RAM reference weights)",
        styleModelFile = "voxcpm2-BF16.gguf",
        cloneModelFile = "voxcpm2-BF16.gguf",
        speakModelFile = "voxcpm2-BF16.gguf",
        codecModelFile = ""
    );

    val engine: ModelEngine
        get() = sizeTier.engine

    fun talkerFileForMode(mode: SynthesisMode): String = when (mode) {
        SynthesisMode.DESIGN -> styleModelFile
        SynthesisMode.CLONE -> cloneModelFile
        SynthesisMode.SPEAK -> speakModelFile
    }

    fun allRequiredFiles(): List<String> = listOf(
        codecModelFile,
        speakModelFile,
        cloneModelFile,
        styleModelFile
    ).filter { it.isNotBlank() }.distinct()

    companion object {
        fun fromId(id: String): ModelPreset =
            entries.firstOrNull {
                it.id.equals(id, ignoreCase = true) ||
                    (id.equals("tiny", ignoreCase = true) && it == TINY_06B_Q4) ||
                    (id.equals("fast", ignoreCase = true) && it == FAST_06B_Q8) ||
                    (id.equals("voxcpm2", ignoreCase = true) && it == VOXCPM2_Q4) ||
                    (id.equals("voxcpm2-fast", ignoreCase = true) && it == VOXCPM2_Q4) ||
                    (id.equals("voxcpm2-tiny", ignoreCase = true) && it == VOXCPM2_Q3)
            } ?: FAST_06B_Q8

        fun defaultForTier(sizeTier: ModelSizeTier): ModelPreset = when (sizeTier) {
            ModelSizeTier.VOXCPM2_2B -> VOXCPM2_Q4
            ModelSizeTier.SIZE_17B -> FULL_17B_Q4
            ModelSizeTier.SIZE_06B -> FAST_06B_Q8
        }

        fun forTierSwitch(current: ModelPreset, targetTier: ModelSizeTier): ModelPreset =
            if (current.engine != targetTier.engine) {
                defaultForTier(targetTier)
            } else {
                forSizeAndQuant(targetTier, current.quantization)
            }

        fun forSizeAndQuant(sizeTier: ModelSizeTier, quant: ModelQuantization): ModelPreset {
            val mappedQuant = when (sizeTier.engine) {
                ModelEngine.VOXCPM2 -> when (quant) {
                    ModelQuantization.Q4_K_M -> ModelQuantization.Q4_K
                    ModelQuantization.F32 -> ModelQuantization.BF16
                    else -> quant
                }
                ModelEngine.QWEN3_TTS -> when (quant) {
                    ModelQuantization.Q3_K, ModelQuantization.Q4_K -> ModelQuantization.Q4_K_M
                    ModelQuantization.Q5_K, ModelQuantization.Q6_K -> ModelQuantization.Q8_0
                    ModelQuantization.F16 -> ModelQuantization.BF16
                    else -> quant
                }
            }
            return entries.firstOrNull { it.sizeTier == sizeTier && it.quantization == mappedQuant }
                ?: defaultForTier(sizeTier)
        }
    }
}

data class ModelFileSpec(
    val fileName: String,
    val displayTitle: String,
    val engine: ModelEngine,
    val role: ModelRole,
    val roleLabel: String,
    val sizeTier: ModelSizeTier?,
    val quantization: ModelQuantization?,
    val approxSizeMb: Int,
    val customDownloadUrl: String = "",
    val fallbackDownloadUrl: String = ""
) {
    val downloadUrl: String
        get() = customDownloadUrl.ifBlank { "${ModelsCatalog.HF_BASE_URL}/$fileName" }
}

object ModelsCatalog {

    const val HF_REPO = "Serveurperso/Qwen3-TTS-GGUF"
    const val HF_BASE_URL = "https://huggingface.co/$HF_REPO/resolve/main"
    const val VOXCPM2_HF_BASE_URL = "https://huggingface.co/NANI-Nithin/VoxCPM2-GGUF/resolve/main"
    const val VOXCPM2_MIRROR_BASE_URL = "https://huggingface.co/audio-cpp/audio.cpp-gguf/resolve/main/VoxCPM2-GGUF"

    val DEFAULT_SPEAKERS = listOf(
        "vivian", "serena", "ryan", "aiden", "uncle_fu", "ono_anna", "sohee", "eric", "dylan"
    )

    val STYLE_PRESETS = listOf(
        "Warm Narrator" to "A warm, calm studio narrator voice with clear articulation, natural pacing, and rich midrange resonance.",
        "Crisp Host" to "A bright, articulate podcast host speaking with steady energy, friendly warmth, and crisp diction.",
        "Deep Cinematic" to "A deep, resonant baritone voice speaking slowly with measured authority and subtle dramatic presence.",
        "Gentle Calm" to "A soft, soothing voice with gentle breathiness, relaxed tempo, and reassuring warmth.",
        "Upbeat Guide" to "An enthusiastic, upbeat voice with lively intonation, brisk pacing, and approachable clarity.",
        "News Anchor" to "A neutral, composed broadcast anchor voice with balanced pitch, crisp consonants, and steady cadence."
    )

    /**
     * Complete catalog of all 31 official GGUF models:
     * - 24 Qwen3-TTS GGUF models (Serveurperso/Qwen3-TTS-GGUF)
     * - 7 VoxCPM2 2B GGUF models (NANI-Nithin/VoxCPM2-GGUF + audio-cpp mirror)
     */
    val ALL_MODELS: List<ModelFileSpec> = listOf(
        // --- VoxCPM2 2B (7 Quantizations, Unified 48 kHz Single-GGUF) ---
        ModelFileSpec(
            fileName = "voxcpm2-Q4_K.gguf",
            displayTitle = "VoxCPM2 2B (Q4_K)",
            engine = ModelEngine.VOXCPM2,
            role = ModelRole.VOXCPM2_UNIFIED,
            roleLabel = "VoxCPM2 2B · 48 kHz All Modes",
            sizeTier = ModelSizeTier.VOXCPM2_2B,
            quantization = ModelQuantization.Q4_K,
            approxSizeMb = 1798,
            customDownloadUrl = "$VOXCPM2_HF_BASE_URL/voxcpm2-Q4_K.gguf"
        ),
        ModelFileSpec(
            fileName = "voxcpm2-Q3_K.gguf",
            displayTitle = "VoxCPM2 2B (Q3_K)",
            engine = ModelEngine.VOXCPM2,
            role = ModelRole.VOXCPM2_UNIFIED,
            roleLabel = "VoxCPM2 2B · 48 kHz Compact",
            sizeTier = ModelSizeTier.VOXCPM2_2B,
            quantization = ModelQuantization.Q3_K,
            approxSizeMb = 1527,
            customDownloadUrl = "$VOXCPM2_HF_BASE_URL/voxcpm2-Q3_K.gguf"
        ),
        ModelFileSpec(
            fileName = "voxcpm2-Q5_K.gguf",
            displayTitle = "VoxCPM2 2B (Q5_K)",
            engine = ModelEngine.VOXCPM2,
            role = ModelRole.VOXCPM2_UNIFIED,
            roleLabel = "VoxCPM2 2B · 48 kHz All Modes",
            sizeTier = ModelSizeTier.VOXCPM2_2B,
            quantization = ModelQuantization.Q5_K,
            approxSizeMb = 2053,
            customDownloadUrl = "$VOXCPM2_HF_BASE_URL/voxcpm2-Q5_K.gguf"
        ),
        ModelFileSpec(
            fileName = "voxcpm2-Q6_K.gguf",
            displayTitle = "VoxCPM2 2B (Q6_K)",
            engine = ModelEngine.VOXCPM2,
            role = ModelRole.VOXCPM2_UNIFIED,
            roleLabel = "VoxCPM2 2B · 48 kHz High Precision",
            sizeTier = ModelSizeTier.VOXCPM2_2B,
            quantization = ModelQuantization.Q6_K,
            approxSizeMb = 2324,
            customDownloadUrl = "$VOXCPM2_HF_BASE_URL/voxcpm2-Q6_K.gguf"
        ),
        ModelFileSpec(
            fileName = "voxcpm2-Q8_0.gguf",
            displayTitle = "VoxCPM2 2B (Q8_0)",
            engine = ModelEngine.VOXCPM2,
            role = ModelRole.VOXCPM2_UNIFIED,
            roleLabel = "VoxCPM2 2B · 48 kHz 8-Bit",
            sizeTier = ModelSizeTier.VOXCPM2_2B,
            quantization = ModelQuantization.Q8_0,
            approxSizeMb = 2818,
            customDownloadUrl = "$VOXCPM2_HF_BASE_URL/voxcpm2-Q8_0.gguf",
            fallbackDownloadUrl = "$VOXCPM2_MIRROR_BASE_URL/voxcpm2-q8_0.gguf"
        ),
        ModelFileSpec(
            fileName = "voxcpm2-F16.gguf",
            displayTitle = "VoxCPM2 2B (F16)",
            engine = ModelEngine.VOXCPM2,
            role = ModelRole.VOXCPM2_UNIFIED,
            roleLabel = "VoxCPM2 2B · 48 kHz FP16",
            sizeTier = ModelSizeTier.VOXCPM2_2B,
            quantization = ModelQuantization.F16,
            approxSizeMb = 4551,
            customDownloadUrl = "$VOXCPM2_HF_BASE_URL/voxcpm2-F16.gguf"
        ),
        ModelFileSpec(
            fileName = "voxcpm2-BF16.gguf",
            displayTitle = "VoxCPM2 2B (BF16)",
            engine = ModelEngine.VOXCPM2,
            role = ModelRole.VOXCPM2_UNIFIED,
            roleLabel = "VoxCPM2 2B · 48 kHz BF16",
            sizeTier = ModelSizeTier.VOXCPM2_2B,
            quantization = ModelQuantization.BF16,
            approxSizeMb = 4551,
            customDownloadUrl = "$VOXCPM2_HF_BASE_URL/voxcpm2-BF16.gguf",
            fallbackDownloadUrl = "$VOXCPM2_MIRROR_BASE_URL/voxcpm2-bf16.gguf"
        ),

        // --- Qwen3-TTS 0.6B CustomVoice (Speak) ---
        ModelFileSpec("qwen-talker-0.6b-customvoice-Q4_K_M.gguf", "Qwen3-TTS 0.6B CustomVoice (Q4_K_M)", ModelEngine.QWEN3_TTS, ModelRole.SPEAK, "0.6B Built-In Speakers", ModelSizeTier.SIZE_06B, ModelQuantization.Q4_K_M, 577),
        ModelFileSpec("qwen-talker-0.6b-customvoice-Q8_0.gguf", "Qwen3-TTS 0.6B CustomVoice (Q8_0)", ModelEngine.QWEN3_TTS, ModelRole.SPEAK, "0.6B Built-In Speakers", ModelSizeTier.SIZE_06B, ModelQuantization.Q8_0, 924),
        ModelFileSpec("qwen-talker-0.6b-customvoice-BF16.gguf", "Qwen3-TTS 0.6B CustomVoice (BF16)", ModelEngine.QWEN3_TTS, ModelRole.SPEAK, "0.6B Built-In Speakers", ModelSizeTier.SIZE_06B, ModelQuantization.BF16, 1733),
        ModelFileSpec("qwen-talker-0.6b-customvoice-F32.gguf", "Qwen3-TTS 0.6B CustomVoice (F32)", ModelEngine.QWEN3_TTS, ModelRole.SPEAK, "0.6B Built-In Speakers", ModelSizeTier.SIZE_06B, ModelQuantization.F32, 3461),

        // --- Qwen3-TTS 0.6B Base (Clone & Voice Profiles) ---
        ModelFileSpec("qwen-talker-0.6b-base-Q4_K_M.gguf", "Qwen3-TTS 0.6B Base (Q4_K_M)", ModelEngine.QWEN3_TTS, ModelRole.CLONE, "0.6B Voice Cloning & Profiles", ModelSizeTier.SIZE_06B, ModelQuantization.Q4_K_M, 600),
        ModelFileSpec("qwen-talker-0.6b-base-Q8_0.gguf", "Qwen3-TTS 0.6B Base (Q8_0)", ModelEngine.QWEN3_TTS, ModelRole.CLONE, "0.6B Voice Cloning & Profiles", ModelSizeTier.SIZE_06B, ModelQuantization.Q8_0, 947),
        ModelFileSpec("qwen-talker-0.6b-base-BF16.gguf", "Qwen3-TTS 0.6B Base (BF16)", ModelEngine.QWEN3_TTS, ModelRole.CLONE, "0.6B Voice Cloning & Profiles", ModelSizeTier.SIZE_06B, ModelQuantization.BF16, 1756),
        ModelFileSpec("qwen-talker-0.6b-base-F32.gguf", "Qwen3-TTS 0.6B Base (F32)", ModelEngine.QWEN3_TTS, ModelRole.CLONE, "0.6B Voice Cloning & Profiles", ModelSizeTier.SIZE_06B, ModelQuantization.F32, 3495),

        // --- Qwen3-TTS 1.7B CustomVoice (Speak + Emotion Instructions) ---
        ModelFileSpec("qwen-talker-1.7b-customvoice-Q4_K_M.gguf", "Qwen3-TTS 1.7B CustomVoice (Q4_K_M)", ModelEngine.QWEN3_TTS, ModelRole.SPEAK, "1.7B Speakers + Emotion", ModelSizeTier.SIZE_17B, ModelQuantization.Q4_K_M, 1128),
        ModelFileSpec("qwen-talker-1.7b-customvoice-Q8_0.gguf", "Qwen3-TTS 1.7B CustomVoice (Q8_0)", ModelEngine.QWEN3_TTS, ModelRole.SPEAK, "1.7B Speakers + Emotion", ModelSizeTier.SIZE_17B, ModelQuantization.Q8_0, 1948),
        ModelFileSpec("qwen-talker-1.7b-customvoice-BF16.gguf", "Qwen3-TTS 1.7B CustomVoice (BF16)", ModelEngine.QWEN3_TTS, ModelRole.SPEAK, "1.7B Speakers + Emotion", ModelSizeTier.SIZE_17B, ModelQuantization.BF16, 3662),
        ModelFileSpec("qwen-talker-1.7b-customvoice-F32.gguf", "Qwen3-TTS 1.7B CustomVoice (F32)", ModelEngine.QWEN3_TTS, ModelRole.SPEAK, "1.7B Speakers + Emotion", ModelSizeTier.SIZE_17B, ModelQuantization.F32, 7317),

        // --- Qwen3-TTS 1.7B Base (Clone & Voice Profiles) ---
        ModelFileSpec("qwen-talker-1.7b-base-Q4_K_M.gguf", "Qwen3-TTS 1.7B Base (Q4_K_M)", ModelEngine.QWEN3_TTS, ModelRole.CLONE, "1.7B Voice Cloning & Profiles", ModelSizeTier.SIZE_17B, ModelQuantization.Q4_K_M, 1163),
        ModelFileSpec("qwen-talker-1.7b-base-Q8_0.gguf", "Qwen3-TTS 1.7B Base (Q8_0)", ModelEngine.QWEN3_TTS, ModelRole.CLONE, "1.7B Voice Cloning & Profiles", ModelSizeTier.SIZE_17B, ModelQuantization.Q8_0, 1983),
        ModelFileSpec("qwen-talker-1.7b-base-BF16.gguf", "Qwen3-TTS 1.7B Base (BF16)", ModelEngine.QWEN3_TTS, ModelRole.CLONE, "1.7B Voice Cloning & Profiles", ModelSizeTier.SIZE_17B, ModelQuantization.BF16, 3697),
        ModelFileSpec("qwen-talker-1.7b-base-F32.gguf", "Qwen3-TTS 1.7B Base (F32)", ModelEngine.QWEN3_TTS, ModelRole.CLONE, "1.7B Voice Cloning & Profiles", ModelSizeTier.SIZE_17B, ModelQuantization.F32, 7363),

        // --- Qwen3-TTS 1.7B VoiceDesign (Voice Design) ---
        ModelFileSpec("qwen-talker-1.7b-voicedesign-Q4_K_M.gguf", "Qwen3-TTS 1.7B VoiceDesign (Q4_K_M)", ModelEngine.QWEN3_TTS, ModelRole.DESIGN, "1.7B Voice Design", ModelSizeTier.SIZE_17B, ModelQuantization.Q4_K_M, 1128),
        ModelFileSpec("qwen-talker-1.7b-voicedesign-Q8_0.gguf", "Qwen3-TTS 1.7B VoiceDesign (Q8_0)", ModelEngine.QWEN3_TTS, ModelRole.DESIGN, "1.7B Voice Design", ModelSizeTier.SIZE_17B, ModelQuantization.Q8_0, 1948),
        ModelFileSpec("qwen-talker-1.7b-voicedesign-BF16.gguf", "Qwen3-TTS 1.7B VoiceDesign (BF16)", ModelEngine.QWEN3_TTS, ModelRole.DESIGN, "1.7B Voice Design", ModelSizeTier.SIZE_17B, ModelQuantization.BF16, 3662),
        ModelFileSpec("qwen-talker-1.7b-voicedesign-F32.gguf", "Qwen3-TTS 1.7B VoiceDesign (F32)", ModelEngine.QWEN3_TTS, ModelRole.DESIGN, "1.7B Voice Design", ModelSizeTier.SIZE_17B, ModelQuantization.F32, 7317),

        // --- Qwen3-TTS Shared 12Hz Audio Codec / Vocoder ---
        ModelFileSpec("qwen-tokenizer-12hz-Q4_K_M.gguf", "Qwen3-TTS 12Hz Codec (Q4_K_M)", ModelEngine.QWEN3_TTS, ModelRole.CODEC, "Shared 12Hz Vocoder & Tokenizer", null, ModelQuantization.Q4_K_M, 243),
        ModelFileSpec("qwen-tokenizer-12hz-Q8_0.gguf", "Qwen3-TTS 12Hz Codec (Q8_0)", ModelEngine.QWEN3_TTS, ModelRole.CODEC, "Shared 12Hz Vocoder & Tokenizer", null, ModelQuantization.Q8_0, 278),
        ModelFileSpec("qwen-tokenizer-12hz-BF16.gguf", "Qwen3-TTS 12Hz Codec (BF16)", ModelEngine.QWEN3_TTS, ModelRole.CODEC, "Shared 12Hz Vocoder & Tokenizer", null, ModelQuantization.BF16, 342),
        ModelFileSpec("qwen-tokenizer-12hz-F32.gguf", "Qwen3-TTS 12Hz Codec (F32)", ModelEngine.QWEN3_TTS, ModelRole.CODEC, "Shared 12Hz Vocoder & Tokenizer", null, ModelQuantization.F32, 617)
    )

    private val KNOWN_SPECS: Map<String, ModelFileSpec> = ALL_MODELS.associateBy { it.fileName }

    fun modelsForMode(mode: SynthesisMode): List<ModelFileSpec> {
        val targetRole = when (mode) {
            SynthesisMode.SPEAK -> ModelRole.SPEAK
            SynthesisMode.CLONE -> ModelRole.CLONE
            SynthesisMode.DESIGN -> ModelRole.DESIGN
        }
        return ALL_MODELS.filter { it.role == targetRole }
    }

    fun voxCpm2Models(): List<ModelFileSpec> =
        ALL_MODELS.filter { it.engine == ModelEngine.VOXCPM2 }

    fun codecModels(): List<ModelFileSpec> =
        ALL_MODELS.filter { it.role == ModelRole.CODEC }

    fun isVoxCpm2FileName(fileName: String): Boolean {
        val spec = KNOWN_SPECS[fileName]
        if (spec != null) return spec.engine == ModelEngine.VOXCPM2
        return fileName.contains("voxcpm", ignoreCase = true)
    }

    fun inferRoleForFile(fileName: String): ModelRole =
        KNOWN_SPECS[fileName]?.role ?: when {
            fileName.contains("voxcpm", ignoreCase = true) -> ModelRole.VOXCPM2_UNIFIED
            fileName.contains("tokenizer", ignoreCase = true) -> ModelRole.CODEC
            fileName.contains("voicedesign", ignoreCase = true) -> ModelRole.DESIGN
            fileName.contains("base", ignoreCase = true) -> ModelRole.CLONE
            else -> ModelRole.SPEAK
        }

    fun specFor(fileName: String): ModelFileSpec =
        KNOWN_SPECS[fileName] ?: run {
            val isVox = isVoxCpm2FileName(fileName)
            ModelFileSpec(
                fileName = fileName,
                displayTitle = fileName.removeSuffix(".gguf"),
                engine = if (isVox) ModelEngine.VOXCPM2 else ModelEngine.QWEN3_TTS,
                role = inferRoleForFile(fileName),
                roleLabel = when {
                    isVox -> "Custom VoxCPM2 GGUF"
                    fileName.contains("tokenizer", ignoreCase = true) -> "Custom 12Hz Codec"
                    else -> "Custom Qwen3-TTS GGUF"
                },
                sizeTier = when {
                    isVox -> ModelSizeTier.VOXCPM2_2B
                    fileName.contains("0.6b", ignoreCase = true) -> ModelSizeTier.SIZE_06B
                    fileName.contains("1.7b", ignoreCase = true) -> ModelSizeTier.SIZE_17B
                    else -> null
                },
                quantization = inferQuantizationFromName(fileName),
                approxSizeMb = 0
            )
        }

    private fun inferQuantizationFromName(fileName: String): ModelQuantization? = when {
        fileName.contains("Q4_K_M", ignoreCase = true) -> ModelQuantization.Q4_K_M
        fileName.contains("Q4_K", ignoreCase = true) -> ModelQuantization.Q4_K
        fileName.contains("Q3_K", ignoreCase = true) -> ModelQuantization.Q3_K
        fileName.contains("Q5_K", ignoreCase = true) -> ModelQuantization.Q5_K
        fileName.contains("Q6_K", ignoreCase = true) -> ModelQuantization.Q6_K
        fileName.contains("Q8_0", ignoreCase = true) -> ModelQuantization.Q8_0
        fileName.contains("BF16", ignoreCase = true) -> ModelQuantization.BF16
        fileName.contains("F16", ignoreCase = true) -> ModelQuantization.F16
        fileName.contains("F32", ignoreCase = true) -> ModelQuantization.F32
        else -> null
    }

    fun isValidGgufFile(file: File): Boolean {
        if (!file.exists() || !file.isFile || file.length() < 64L) return false
        val spec = KNOWN_SPECS[file.name]
        if (spec != null && spec.approxSizeMb > 0) {
            val minPlausibleBytes = spec.approxSizeMb.toLong() * 750_000L
            if (file.length() < minPlausibleBytes) return false
        }
        return runCatching {
            RandomAccessFile(file, "r").use { raf ->
                val b0 = raf.read()
                val b1 = raf.read()
                val b2 = raf.read()
                val b3 = raf.read()
                b0 == 'G'.code && b1 == 'G'.code && b2 == 'U'.code && b3 == 'F'.code
            }
        }.getOrDefault(false)
    }

    /**
     * Resolves [preferredCodecFile] if installed, or falls back to another installed 12Hz codec
     * only when [allowInstalledFallback] is true (i.e. when no explicit custom codec override is set).
     */
    fun resolveInstalledOrPreferredCodec(
        modelDir: File,
        preferredCodecFile: String,
        allowInstalledFallback: Boolean = true
    ): File {
        val exact = File(modelDir, preferredCodecFile)
        if (isValidGgufFile(exact) || !allowInstalledFallback) return exact

        val fallbacks = listOf(
            "qwen-tokenizer-12hz-F32.gguf",
            "qwen-tokenizer-12hz-BF16.gguf",
            "qwen-tokenizer-12hz-Q8_0.gguf",
            "qwen-tokenizer-12hz-Q4_K_M.gguf"
        )
        for (name in fallbacks) {
            val f = File(modelDir, name)
            if (isValidGgufFile(f)) return f
        }
        return exact
    }

    /**
     * Finds the preferred Base (clone/encoder) GGUF in [modelDir] for Qwen3-TTS Voice Profile extraction,
     * falling back to any installed Base GGUF if the preferred one isn't downloaded yet.
     */
    fun resolveBestBaseModelForProfiles(modelDir: File, preferredCloneFile: String): File {
        val preferred = File(modelDir, preferredCloneFile)
        if (!isVoxCpm2FileName(preferredCloneFile) && isValidGgufFile(preferred)) return preferred

        val candidates = modelDir.listFiles().orEmpty().filter {
            it.extension.equals("gguf", ignoreCase = true) &&
                it.name.contains("base", ignoreCase = true) &&
                !isVoxCpm2FileName(it.name) &&
                isValidGgufFile(it)
        }
        return candidates.firstOrNull() ?: File(modelDir, ModelPreset.FAST_06B_Q8.cloneModelFile)
    }

    /**
     * Finds the preferred VoxCPM2 GGUF in [modelDir] for VoxCPM2 Voice Profile extraction,
     * falling back to any installed VoxCPM2 GGUF if the preferred one isn't downloaded yet.
     */
    fun resolveBestVoxCpm2ModelForProfiles(modelDir: File, preferredFile: String): File {
        if (preferredFile.isNotBlank() && isVoxCpm2FileName(preferredFile)) {
            val preferred = File(modelDir, preferredFile)
            if (isValidGgufFile(preferred)) return preferred
        }

        val candidates = modelDir.listFiles().orEmpty().filter {
            it.extension.equals("gguf", ignoreCase = true) &&
                isVoxCpm2FileName(it.name) &&
                isValidGgufFile(it)
        }.sortedBy { it.name }
        return candidates.firstOrNull() ?: File(modelDir, ModelPreset.VOXCPM2_Q4.speakModelFile)
    }
}
