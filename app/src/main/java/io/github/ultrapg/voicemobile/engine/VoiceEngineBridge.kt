package io.github.ultrapg.voicemobile.engine

import android.content.Context
import io.github.ultrapg.voicemobile.data.ModelEngine
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import kotlinx.coroutines.withContext
import kotlinx.serialization.json.Json
import java.io.File

interface NativeSynthCallback {
    fun onProgress(tokensGenerated: Int, maxTokens: Int)
    fun onAudioChunk(pcmSamples: FloatArray, sampleRate: Int): Boolean
}

data class EngineRuntimeConfig(
    val cpuThreads: Int = 0, // 0 = auto optimal threads
    val lowMemMode: Boolean = false
)

data class SynthesisJobRequest(
    val engine: ModelEngine = ModelEngine.QWEN3_TTS,
    val mode: SynthesisMode,
    val chunks: List<String>,
    val modelDir: String,
    val talkerModelPath: String,
    val tokenizerModelPath: String,
    val runtimeConfig: EngineRuntimeConfig,
    val outputWavPath: String,
    // Mode-specific fields:
    val stylePrompt: String = "",
    val speakerName: String = "vivian",
    val cloneRefWavPath: String? = null,
    val clonePromptWavPath: String? = null,
    val cloneRefTranscript: String = "",
    val cloneProfilePath: String? = null,
    val saveExtractedProfilePath: String? = null,
    // Qwen3-TTS Tuning & Common DSP:
    val language: TtsLanguage = TtsLanguage.AUTO,
    val speed: Float = 1.0f,
    val normalizePeak: Boolean = true,
    val streaming: Boolean = false,
    val streamChunkSec: Float = 0.40f,
    val temperature: Float = 0.9f,
    val topP: Float = 1.0f,
    val topK: Int = 50,
    val repetitionPenalty: Float = 1.05f,
    val maxTokens: Int = 4096,
    // VoxCPM2 2B Diffusion Controls:
    val voxCpm2CfgScale: Float = 2.0f,
    val voxCpm2Steps: Int = 10,
    val voxCpm2Temperature: Float = 1.0f,
    val voxCpm2Seed: Long = -1L,
    val voxCpm2RetryBadcase: Boolean = true,
    val voxCpm2MaxPatches: Int = 2000
)

data class SynthesisJobResult(
    val outputWavPath: String,
    val durationSec: Float,
    val totalElapsedMs: Long,
    val ttfaMs: Long,
    val rtf: Float,
    val activeBackend: String,
    val waveformBars: List<Float>,
    val availableSpeakers: List<String>
)

object VoiceEngineBridge {

    private val json = Json { ignoreUnknownKeys = true }
    private val engineMutex = Mutex()

    @Volatile
    private var nativeLoaded = false

    private var activeCtxPtr: Long = 0L
    private var loadedTalkerPath: String = ""
    private var loadedTokenizerPath: String = ""

    private var activeVoxCpm2CtxPtr: Long = 0L
    private var loadedVoxCpm2Path: String = ""

    private var loadedConfig: EngineRuntimeConfig? = null

    fun ensureInitialized(context: Context, config: EngineRuntimeConfig) {
        if (!nativeLoaded) {
            synchronized(this) {
                if (!nativeLoaded) {
                    System.loadLibrary("ggml-base")
                    System.loadLibrary("ggml-cpu")
                    System.loadLibrary("voicemobile_jni")
                    nativeLoaded = true
                }
            }
        }
        nativeInitRuntime(
            lowMem = config.lowMemMode,
            cpuThreads = config.cpuThreads
        )
    }

    fun getHardwareStatus(): NativeHardwareStatus {
        if (!nativeLoaded) return NativeHardwareStatus()
        val raw = runCatching { nativeGetHardwareStatusJson() }.getOrDefault("")
        if (raw.isBlank()) return NativeHardwareStatus()
        return runCatching { json.decodeFromString<NativeHardwareStatus>(raw) }
            .getOrDefault(NativeHardwareStatus())
    }

    fun peekIsVoxCpm2(ggufPath: String): Boolean {
        if (!nativeLoaded || ggufPath.isBlank()) return false
        return runCatching { nativePeekIsVoxCpm2(ggufPath) }.getOrDefault(false)
    }

    fun cancelActiveSynthesis() {
        if (nativeLoaded) {
            nativeCancelSynthesis()
        }
    }

    suspend fun releaseLoadedModel() = withContext(Dispatchers.IO) {
        engineMutex.withLock {
            destroyActiveContextLocked()
        }
    }

    suspend fun querySpeakersForModel(
        context: Context,
        modelDir: String,
        talkerModelPath: String,
        tokenizerModelPath: String,
        config: EngineRuntimeConfig
    ): List<String> = withContext(Dispatchers.IO) {
        ensureInitialized(context, config)
        engineMutex.withLock {
            ensureQwen3ModelLoadedLocked(modelDir, talkerModelPath, tokenizerModelPath, config)
            nativeGetAvailableSpeakers(activeCtxPtr).map { it.trim() }.filter { it.isNotEmpty() }
        }
    }

    suspend fun extractVoiceProfile(
        context: Context,
        modelDir: String,
        baseTalkerModelPath: String,
        tokenizerModelPath: String,
        refWavPath: String,
        refTranscript: String?,
        outputProfilePath: String,
        config: EngineRuntimeConfig
    ): Result<File> = withContext(Dispatchers.IO) {
        ensureInitialized(context, config)
        engineMutex.withLock {
            runCatching {
                // Unload main pipeline first if active model/config could compete for RAM
                if (activeVoxCpm2CtxPtr != 0L ||
                    config.lowMemMode ||
                    (loadedConfig != null && loadedConfig != config)
                ) {
                    destroyActiveContextLocked()
                }
                nativeConfigureBackend(
                    cpuThreads = config.cpuThreads,
                    lowMem = config.lowMemMode
                )

                val tempCtx = nativeCreateContext()
                if (tempCtx == 0L) error("Failed to allocate native profile extraction context")
                try {
                    val isFullIcl = !refTranscript.isNullOrBlank() && outputProfilePath.endsWith(".json", ignoreCase = true)
                    if (isFullIcl) {
                        val loaded = nativeLoadIclEncoder(
                            tempCtx,
                            modelDir,
                            baseTalkerModelPath,
                            tokenizerModelPath
                        )
                        if (!loaded) {
                            error(nativeGetLastError(tempCtx).ifBlank { "Failed to load ICL encoder" })
                        }
                        val ok = nativeExtractIclPrompt(
                            tempCtx,
                            refWavPath,
                            refTranscript!!.trim(),
                            outputProfilePath
                        )
                        if (!ok) {
                            error(nativeGetLastError(tempCtx).ifBlank { "Failed to extract Full-ICL voice profile" })
                        }
                    } else {
                        val loaded = nativeLoadSpeakerEncoderOnly(
                            tempCtx,
                            modelDir,
                            baseTalkerModelPath
                        )
                        if (!loaded) {
                            error(nativeGetLastError(tempCtx).ifBlank { "Failed to load ECAPA-TDNN speaker encoder" })
                        }
                        val ok = nativeExtractSpeakerEmbedding(tempCtx, refWavPath, outputProfilePath)
                        if (!ok) {
                            error(nativeGetLastError(tempCtx).ifBlank { "Failed to extract speaker embedding" })
                        }
                    }
                    File(outputProfilePath)
                } finally {
                    nativeDestroyContext(tempCtx)
                }
            }
        }
    }

    suspend fun extractVoxCpm2VoiceProfile(
        context: Context,
        voxCpm2ModelPath: String,
        refWavPath: String?,
        promptWavPath: String?,
        promptText: String?,
        outputProfilePath: String,
        config: EngineRuntimeConfig
    ): Result<File> = withContext(Dispatchers.IO) {
        ensureInitialized(context, config)
        engineMutex.withLock {
            runCatching {
                require(File(voxCpm2ModelPath).exists()) {
                    "VoxCPM2 model not found: $voxCpm2ModelPath"
                }
                // Release conflicting models or when in low-mem mode so AudioVAE encoder loads safely
                if (activeCtxPtr != 0L ||
                    config.lowMemMode ||
                    (loadedConfig != null && loadedConfig != config)
                ) {
                    destroyActiveContextLocked()
                }
                nativeConfigureBackend(
                    cpuThreads = config.cpuThreads,
                    lowMem = config.lowMemMode
                )

                val tempCtx = nativeVoxCpm2CreateContext()
                if (tempCtx == 0L) error("Failed to allocate VoxCPM2 profile extraction context")
                try {
                    if (!nativeVoxCpm2LoadModel(tempCtx, voxCpm2ModelPath, encoderOnly = true)) {
                        error(nativeVoxCpm2GetLastError(tempCtx).ifBlank { "Failed to load VoxCPM2 AudioVAE encoder" })
                    }
                    val effRef = refWavPath.orEmpty()
                    val effPrompt = promptWavPath?.takeIf { it.isNotBlank() }
                        ?: if (!promptText.isNullOrBlank()) effRef else ""
                    val ok = nativeVoxCpm2ExtractProfile(
                        ctxPtr = tempCtx,
                        refWavPath = effRef,
                        promptWavPath = effPrompt,
                        promptText = promptText.orEmpty().trim(),
                        outProfilePath = outputProfilePath
                    )
                    if (!ok) {
                        error(nativeVoxCpm2GetLastError(tempCtx).ifBlank { "Failed to extract VoxCPM2 voice profile" })
                    }
                    File(outputProfilePath)
                } finally {
                    nativeVoxCpm2DestroyContext(tempCtx)
                }
            }
        }
    }

    suspend fun runSynthesis(
        context: Context,
        request: SynthesisJobRequest,
        onStatus: (String) -> Unit,
        onProgress: (chunkIndex: Int, totalChunks: Int, tokensGenerated: Int, maxTokens: Int) -> Unit,
        onLiveStreamPcm: ((FloatArray, Int) -> Boolean)? = null
    ): Result<SynthesisJobResult> = withContext(Dispatchers.IO) {
        ensureInitialized(context, request.runtimeConfig)
        engineMutex.withLock {
            runCatching {
                require(request.chunks.isNotEmpty()) { "Input text is empty" }
                if (request.engine == ModelEngine.VOXCPM2) {
                    runVoxCpm2SynthesisLocked(request, onStatus, onProgress, onLiveStreamPcm)
                } else {
                    runQwen3SynthesisLocked(request, onStatus, onProgress, onLiveStreamPcm)
                }
            }
        }
    }

    private fun runQwen3SynthesisLocked(
        request: SynthesisJobRequest,
        onStatus: (String) -> Unit,
        onProgress: (chunkIndex: Int, totalChunks: Int, tokensGenerated: Int, maxTokens: Int) -> Unit,
        onLiveStreamPcm: ((FloatArray, Int) -> Boolean)?
    ): SynthesisJobResult {
        val tStartAll = System.currentTimeMillis()
        onStatus("Initializing Qwen3-TTS (ARM64 CPU)…")
        ensureQwen3ModelLoadedLocked(
            modelDir = request.modelDir,
            talkerPath = request.talkerModelPath,
            tokenizerPath = request.tokenizerModelPath,
            config = request.runtimeConfig
        )

        val availableSpeakers = if (request.mode == SynthesisMode.SPEAK) {
            nativeGetAvailableSpeakers(activeCtxPtr)
                .map { it.trim() }
                .filter { it.isNotEmpty() }
        } else {
            emptyList()
        }

        // Optionally save reusable voice profile if requested during Clone from Audio
        var effectiveProfilePath = request.cloneProfilePath
        if (request.mode == SynthesisMode.CLONE &&
            effectiveProfilePath.isNullOrBlank() &&
            !request.cloneRefWavPath.isNullOrBlank() &&
            !request.saveExtractedProfilePath.isNullOrBlank()
        ) {
            val outProf = request.saveExtractedProfilePath
            onStatus("Saving reusable Qwen3-TTS voice profile…")
            val savedOk = if (request.cloneRefTranscript.isNotBlank() && outProf.endsWith(".json", ignoreCase = true)) {
                nativeExtractIclPrompt(
                    activeCtxPtr,
                    request.cloneRefWavPath,
                    request.cloneRefTranscript.trim(),
                    outProf
                )
            } else {
                nativeExtractSpeakerEmbedding(
                    activeCtxPtr,
                    request.cloneRefWavPath,
                    outProf
                )
            }
            if (savedOk) {
                effectiveProfilePath = outProf
            }
        }

        val (synthModeInt, refPathArg, refTextArg) = when (request.mode) {
            SynthesisMode.DESIGN -> Triple(0, "", "")
            SynthesisMode.SPEAK -> Triple(0, "", "")
            SynthesisMode.CLONE -> {
                when {
                    !effectiveProfilePath.isNullOrBlank() -> {
                        val modeCode = if (effectiveProfilePath.endsWith(".json", ignoreCase = true)) 3 else 2
                        Triple(modeCode, effectiveProfilePath, "")
                    }
                    !request.cloneRefWavPath.isNullOrBlank() -> {
                        Triple(1, request.cloneRefWavPath, request.cloneRefTranscript.trim())
                    }
                    else -> error("Select or record reference audio (or pick a saved Voice Profile) for cloning")
                }
            }
        }

        val speakerArg = if (request.mode == SynthesisMode.SPEAK) {
            request.speakerName.lowercase().trim()
        } else {
            ""
        }
        val instructionArg = when (request.mode) {
            SynthesisMode.DESIGN -> request.stylePrompt.trim()
            SynthesisMode.SPEAK -> request.stylePrompt.trim()
            SynthesisMode.CLONE -> ""
        }

        val canStream = request.streaming && onLiveStreamPcm != null
        val rawChunks = ArrayList<FloatArray>(request.chunks.size)
        var sampleRate = 24000
        var firstTtfaMs = -1L

        for ((index, chunkText) in request.chunks.withIndex()) {
            val chunkNum = index + 1
            onStatus(
                if (request.chunks.size > 1) {
                    "Synthesizing chunk $chunkNum / ${request.chunks.size}…"
                } else if (canStream) {
                    "Streaming 24 kHz speech…"
                } else {
                    "Synthesizing Qwen3-TTS speech…"
                }
            )

            if (canStream && index > 0) {
                val pauseSamples = (sampleRate * 150) / 1000
                if (pauseSamples > 0) {
                    val keepGoing = onLiveStreamPcm?.invoke(FloatArray(pauseSamples), sampleRate) ?: true
                    if (!keepGoing) {
                        error("Synthesis cancelled")
                    }
                }
            }

            val statsOut = LongArray(4)
            val cb = object : NativeSynthCallback {
                override fun onProgress(tokensGenerated: Int, maxTokens: Int) {
                    onProgress(index, request.chunks.size, tokensGenerated, maxTokens)
                }

                override fun onAudioChunk(pcmSamples: FloatArray, sampleRate: Int): Boolean {
                    return onLiveStreamPcm?.invoke(pcmSamples, sampleRate) ?: true
                }
            }

            val audioChunk = nativeSynthesizeChunk(
                ctxPtr = activeCtxPtr,
                synthMode = synthModeInt,
                text = chunkText,
                refPath = refPathArg,
                refText = refTextArg,
                speaker = speakerArg,
                instruction = instructionArg,
                languageId = request.language.languageId,
                temperature = request.temperature,
                topP = request.topP,
                topK = request.topK,
                repetitionPenalty = request.repetitionPenalty,
                maxTokens = request.maxTokens,
                streaming = canStream,
                streamChunkSec = request.streamChunkSec,
                streamSpeed = request.speed,
                callback = cb,
                statsOut = statsOut
            )

            if (audioChunk == null || audioChunk.isEmpty()) {
                val err = nativeGetLastError(activeCtxPtr)
                error(err.ifBlank { "Synthesis failed on chunk $chunkNum" })
            }

            if (statsOut[0] > 0L) sampleRate = statsOut[0].toInt()
            if (firstTtfaMs < 0L && statsOut[2] >= 0L) firstTtfaMs = statsOut[2]
            rawChunks.add(audioChunk)
        }

        return finalizeWavResult(request, rawChunks, sampleRate, tStartAll, firstTtfaMs, availableSpeakers, onStatus)
    }

    private fun runVoxCpm2SynthesisLocked(
        request: SynthesisJobRequest,
        onStatus: (String) -> Unit,
        onProgress: (chunkIndex: Int, totalChunks: Int, tokensGenerated: Int, maxTokens: Int) -> Unit,
        onLiveStreamPcm: ((FloatArray, Int) -> Boolean)?
    ): SynthesisJobResult {
        val tStartAll = System.currentTimeMillis()
        onStatus("Loading VoxCPM2 2B (48 kHz ARM64 CPU)…")
        ensureVoxCpm2ModelLoadedLocked(
            ggufPath = request.talkerModelPath,
            config = request.runtimeConfig
        )

        var effectiveProfilePath = request.cloneProfilePath
        if (request.mode == SynthesisMode.CLONE &&
            effectiveProfilePath.isNullOrBlank() &&
            (!request.cloneRefWavPath.isNullOrBlank() || !request.clonePromptWavPath.isNullOrBlank()) &&
            !request.saveExtractedProfilePath.isNullOrBlank()
        ) {
            val outProf = request.saveExtractedProfilePath
            onStatus("Saving reusable VoxCPM2 voice profile…")
            val effRef = request.cloneRefWavPath.orEmpty()
            val effPrompt = request.clonePromptWavPath?.takeIf { it.isNotBlank() }
                ?: if (request.cloneRefTranscript.isNotBlank()) effRef else ""
            val savedOk = nativeVoxCpm2ExtractProfile(
                ctxPtr = activeVoxCpm2CtxPtr,
                refWavPath = effRef,
                promptWavPath = effPrompt,
                promptText = request.cloneRefTranscript.trim(),
                outProfilePath = outProf
            )
            if (savedOk) {
                effectiveProfilePath = outProf
            }
        }

        val (refWavArg, promptWavArg, refTextArg, profileArg) = if (request.mode == SynthesisMode.CLONE) {
            if (!effectiveProfilePath.isNullOrBlank()) {
                listOf("", "", "", effectiveProfilePath)
            } else {
                listOf(
                    request.cloneRefWavPath.orEmpty(),
                    request.clonePromptWavPath.orEmpty(),
                    request.cloneRefTranscript.trim(),
                    ""
                )
            }
        } else {
            listOf("", "", "", "")
        }

        val canStream = request.streaming && onLiveStreamPcm != null
        val rawChunks = ArrayList<FloatArray>(request.chunks.size)
        var sampleRate = 48000
        var firstTtfaMs = -1L

        for ((index, chunkText) in request.chunks.withIndex()) {
            val chunkNum = index + 1
            onStatus(
                if (request.chunks.size > 1) {
                    "Synthesizing VoxCPM2 chunk $chunkNum / ${request.chunks.size}…"
                } else if (canStream) {
                    "Streaming 48 kHz VoxCPM2 audio…"
                } else {
                    "Synthesizing 48 kHz VoxCPM2 speech…"
                }
            )

            if (canStream && index > 0) {
                val pauseSamples = (sampleRate * 150) / 1000
                if (pauseSamples > 0) {
                    val keepGoing = onLiveStreamPcm?.invoke(FloatArray(pauseSamples), sampleRate) ?: true
                    if (!keepGoing) {
                        error("Synthesis cancelled")
                    }
                }
            }

            val statsOut = LongArray(4)
            val cb = object : NativeSynthCallback {
                override fun onProgress(tokensGenerated: Int, maxTokens: Int) {
                    onProgress(index, request.chunks.size, tokensGenerated, maxTokens)
                }

                override fun onAudioChunk(pcmSamples: FloatArray, sampleRate: Int): Boolean {
                    return onLiveStreamPcm?.invoke(pcmSamples, sampleRate) ?: true
                }
            }

            val audioChunk = nativeVoxCpm2SynthesizeChunk(
                ctxPtr = activeVoxCpm2CtxPtr,
                text = chunkText,
                stylePrompt = request.stylePrompt.trim(),
                refWavPath = refWavArg,
                promptWavPath = promptWavArg,
                refText = refTextArg,
                profilePath = profileArg,
                cfgScale = request.voxCpm2CfgScale,
                diffusionSteps = request.voxCpm2Steps,
                temperature = request.voxCpm2Temperature,
                seed = request.voxCpm2Seed,
                retryBadcase = request.voxCpm2RetryBadcase,
                maxPatches = request.voxCpm2MaxPatches,
                streaming = canStream,
                streamSpeed = request.speed,
                callback = cb,
                statsOut = statsOut
            )

            if (audioChunk == null || audioChunk.isEmpty()) {
                val err = nativeVoxCpm2GetLastError(activeVoxCpm2CtxPtr)
                error(err.ifBlank { "VoxCPM2 synthesis failed on chunk $chunkNum" })
            }

            if (statsOut[0] > 0L) sampleRate = statsOut[0].toInt()
            if (firstTtfaMs < 0L && statsOut[2] >= 0L) firstTtfaMs = statsOut[2]
            rawChunks.add(audioChunk)
        }

        return finalizeWavResult(request, rawChunks, sampleRate, tStartAll, firstTtfaMs, emptyList(), onStatus)
    }

    private fun finalizeWavResult(
        request: SynthesisJobRequest,
        rawChunks: ArrayList<FloatArray>,
        sampleRate: Int,
        tStartAll: Long,
        firstTtfaMs: Long,
        availableSpeakers: List<String>,
        onStatus: (String) -> Unit
    ): SynthesisJobResult {
        onStatus("Applying audio mastering & writing WAV…")
        File(request.outputWavPath).parentFile?.mkdirs()
        val summary = nativePostProcessAndSaveWav(
            chunks = rawChunks.toTypedArray(),
            sampleRate = sampleRate,
            speed = request.speed,
            normalize = request.normalizePeak,
            multiChunkStitch = request.chunks.size > 1,
            outputWavPath = request.outputWavPath
        ) ?: error("Failed to master and save WAV output")

        val durationSec = summary.firstOrNull()?.coerceAtLeast(0.01f) ?: 0.01f
        val bars = if (summary.size > 1) {
            summary.drop(1)
        } else {
            List(64) { 0.3f }
        }

        val elapsedMs = (System.currentTimeMillis() - tStartAll).coerceAtLeast(1L)
        val rtf = (elapsedMs.toFloat() / 1000f) / durationSec
        val activeBackendLabel = nativeGetActiveBackendName().ifBlank { "ARM64 CPU" }

        return SynthesisJobResult(
            outputWavPath = request.outputWavPath,
            durationSec = durationSec,
            totalElapsedMs = elapsedMs,
            ttfaMs = firstTtfaMs,
            rtf = rtf,
            activeBackend = activeBackendLabel,
            waveformBars = bars,
            availableSpeakers = availableSpeakers
        )
    }

    private fun ensureQwen3ModelLoadedLocked(
        modelDir: String,
        talkerPath: String,
        tokenizerPath: String,
        config: EngineRuntimeConfig
    ) {
        require(File(talkerPath).exists()) {
            "Talker GGUF model not found. Open the Models tab to download or import it."
        }
        require(File(tokenizerPath).exists()) {
            "12Hz Audio Codec GGUF not found. Open the Models tab to download it."
        }

        val sameModel = activeCtxPtr != 0L &&
            activeVoxCpm2CtxPtr == 0L &&
            loadedTalkerPath == talkerPath &&
            loadedTokenizerPath == tokenizerPath &&
            loadedConfig == config

        if (sameModel) {
            return
        }

        destroyActiveContextLocked()

        nativeConfigureBackend(
            cpuThreads = config.cpuThreads,
            lowMem = config.lowMemMode
        )

        val ctx = nativeCreateContext()
        if (ctx == 0L) {
            error("Failed to create native Qwen3-TTS context")
        }

        val ok = nativeLoadModel(ctx, modelDir, talkerPath, tokenizerPath)
        if (!ok) {
            val err = nativeGetLastError(ctx)
            nativeDestroyContext(ctx)
            error(err.ifBlank { "Failed to load GGUF models" })
        }

        activeCtxPtr = ctx
        loadedTalkerPath = talkerPath
        loadedTokenizerPath = tokenizerPath
        loadedConfig = config
    }

    private fun ensureVoxCpm2ModelLoadedLocked(
        ggufPath: String,
        config: EngineRuntimeConfig
    ) {
        require(File(ggufPath).exists()) {
            "VoxCPM2 GGUF model not found. Open the Models tab to download or import it."
        }

        val sameModel = activeVoxCpm2CtxPtr != 0L &&
            activeCtxPtr == 0L &&
            loadedVoxCpm2Path == ggufPath &&
            loadedConfig == config

        if (sameModel) {
            return
        }

        destroyActiveContextLocked()

        nativeConfigureBackend(
            cpuThreads = config.cpuThreads,
            lowMem = config.lowMemMode
        )

        val ctx = nativeVoxCpm2CreateContext()
        if (ctx == 0L) {
            error("Failed to create native VoxCPM2 context")
        }

        val ok = nativeVoxCpm2LoadModel(ctx, ggufPath, encoderOnly = false)
        if (!ok) {
            val err = nativeVoxCpm2GetLastError(ctx)
            nativeVoxCpm2DestroyContext(ctx)
            error(err.ifBlank { "Failed to load VoxCPM2 model" })
        }

        activeVoxCpm2CtxPtr = ctx
        loadedVoxCpm2Path = ggufPath
        loadedConfig = config
    }

    private fun destroyActiveContextLocked() {
        if (activeCtxPtr != 0L) {
            nativeDestroyContext(activeCtxPtr)
            activeCtxPtr = 0L
            loadedTalkerPath = ""
            loadedTokenizerPath = ""
        }
        if (activeVoxCpm2CtxPtr != 0L) {
            nativeVoxCpm2DestroyContext(activeVoxCpm2CtxPtr)
            activeVoxCpm2CtxPtr = 0L
            loadedVoxCpm2Path = ""
        }
        loadedConfig = null
    }

    // --- Qwen3-TTS & Common JNI Bindings ---
    private external fun nativeInitRuntime(
        lowMem: Boolean,
        cpuThreads: Int
    )

    private external fun nativeGetHardwareStatusJson(): String

    private external fun nativeConfigureBackend(
        cpuThreads: Int,
        lowMem: Boolean
    ): Boolean

    private external fun nativeCreateContext(): Long
    private external fun nativeDestroyContext(ctxPtr: Long)

    private external fun nativeLoadModel(
        ctxPtr: Long,
        modelDir: String,
        talkerPath: String,
        tokenizerPath: String
    ): Boolean

    private external fun nativeLoadSpeakerEncoderOnly(
        ctxPtr: Long,
        modelDir: String,
        talkerPath: String
    ): Boolean

    private external fun nativeLoadIclEncoder(
        ctxPtr: Long,
        modelDir: String,
        talkerPath: String,
        tokenizerPath: String
    ): Boolean

    private external fun nativeGetAvailableSpeakers(ctxPtr: Long): Array<String>
    private external fun nativeGetLastError(ctxPtr: Long): String
    private external fun nativeGetActiveBackendName(): String
    private external fun nativeCancelSynthesis()

    private external fun nativeExtractSpeakerEmbedding(
        ctxPtr: Long,
        refWavPath: String,
        outBinPath: String
    ): Boolean

    private external fun nativeExtractIclPrompt(
        ctxPtr: Long,
        refWavPath: String,
        refText: String,
        outJsonPath: String
    ): Boolean

    private external fun nativeSynthesizeChunk(
        ctxPtr: Long,
        synthMode: Int,
        text: String,
        refPath: String,
        refText: String,
        speaker: String,
        instruction: String,
        languageId: Int,
        temperature: Float,
        topP: Float,
        topK: Int,
        repetitionPenalty: Float,
        maxTokens: Int,
        streaming: Boolean,
        streamChunkSec: Float,
        streamSpeed: Float,
        callback: NativeSynthCallback?,
        statsOut: LongArray
    ): FloatArray?

    private external fun nativePostProcessAndSaveWav(
        chunks: Array<FloatArray>,
        sampleRate: Int,
        speed: Float,
        normalize: Boolean,
        multiChunkStitch: Boolean,
        outputWavPath: String
    ): FloatArray?

    // --- VoxCPM2 2B JNI Bindings ---
    private external fun nativePeekIsVoxCpm2(ggufPath: String): Boolean
    private external fun nativeVoxCpm2CreateContext(): Long
    private external fun nativeVoxCpm2DestroyContext(ctxPtr: Long)
    private external fun nativeVoxCpm2LoadModel(
        ctxPtr: Long,
        ggufPath: String,
        encoderOnly: Boolean
    ): Boolean

    private external fun nativeVoxCpm2GetLastError(ctxPtr: Long): String

    private external fun nativeVoxCpm2ExtractProfile(
        ctxPtr: Long,
        refWavPath: String,
        promptWavPath: String,
        promptText: String,
        outProfilePath: String
    ): Boolean

    private external fun nativeVoxCpm2SynthesizeChunk(
        ctxPtr: Long,
        text: String,
        stylePrompt: String,
        refWavPath: String,
        promptWavPath: String,
        refText: String,
        profilePath: String,
        cfgScale: Float,
        diffusionSteps: Int,
        temperature: Float,
        seed: Long,
        retryBadcase: Boolean,
        maxPatches: Int,
        streaming: Boolean,
        streamSpeed: Float,
        callback: NativeSynthCallback?,
        statsOut: LongArray
    ): FloatArray?
}
