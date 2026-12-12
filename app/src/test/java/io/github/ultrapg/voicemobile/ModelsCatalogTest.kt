package io.github.ultrapg.voicemobile

import io.github.ultrapg.voicemobile.data.AppSettings
import io.github.ultrapg.voicemobile.data.ModelEngine
import io.github.ultrapg.voicemobile.data.ModelPreset
import io.github.ultrapg.voicemobile.data.ModelQuantization
import io.github.ultrapg.voicemobile.data.ModelRole
import io.github.ultrapg.voicemobile.data.ModelSizeTier
import io.github.ultrapg.voicemobile.data.ModelsCatalog
import io.github.ultrapg.voicemobile.engine.SynthesisMode
import io.github.ultrapg.voicemobile.engine.TtsLanguage
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import java.nio.file.Files

class ModelsCatalogTest {

    @Test
    fun presetAliasesAndSizeQuantMatrixCoverAllFifteenConfigurations() {
        assertEquals(15, ModelPreset.entries.size)

        // Qwen3-TTS aliases
        assertEquals(ModelPreset.TINY_06B_Q4, ModelPreset.fromId("0.6b-q4"))
        assertEquals(ModelPreset.TINY_06B_Q4, ModelPreset.fromId("tiny"))
        assertEquals(ModelPreset.FAST_06B_Q8, ModelPreset.fromId("0.6b"))
        assertEquals(ModelPreset.FAST_06B_Q8, ModelPreset.fromId("fast"))
        assertEquals(ModelPreset.FAST_06B_BF16, ModelPreset.fromId("0.6b-bf16"))
        assertEquals(ModelPreset.FAST_06B_F32, ModelPreset.fromId("0.6b-f32"))
        assertEquals(ModelPreset.FULL_17B_Q4, ModelPreset.fromId("q4"))
        assertEquals(ModelPreset.FULL_17B_Q8, ModelPreset.fromId("q8"))
        assertEquals(ModelPreset.FULL_17B_BF16, ModelPreset.fromId("bf16"))
        assertEquals(ModelPreset.FULL_17B_F32, ModelPreset.fromId("f32"))

        // VoxCPM2 aliases
        assertEquals(ModelPreset.VOXCPM2_Q4, ModelPreset.fromId("voxcpm2"))
        assertEquals(ModelPreset.VOXCPM2_Q4, ModelPreset.fromId("voxcpm2-q4"))
        assertEquals(ModelPreset.VOXCPM2_Q4, ModelPreset.fromId("voxcpm2-fast"))
        assertEquals(ModelPreset.VOXCPM2_Q3, ModelPreset.fromId("voxcpm2-q3"))
        assertEquals(ModelPreset.VOXCPM2_Q3, ModelPreset.fromId("voxcpm2-tiny"))
        assertEquals(ModelPreset.VOXCPM2_Q5, ModelPreset.fromId("voxcpm2-q5"))
        assertEquals(ModelPreset.VOXCPM2_Q6, ModelPreset.fromId("voxcpm2-q6"))
        assertEquals(ModelPreset.VOXCPM2_Q8, ModelPreset.fromId("voxcpm2-q8"))
        assertEquals(ModelPreset.VOXCPM2_F16, ModelPreset.fromId("voxcpm2-f16"))
        assertEquals(ModelPreset.VOXCPM2_BF16, ModelPreset.fromId("voxcpm2-bf16"))

        for (tier in ModelSizeTier.entries) {
            for (quant in ModelQuantization.forEngine(tier.engine)) {
                val preset = ModelPreset.forSizeAndQuant(tier, quant)
                assertEquals(tier, preset.sizeTier)
                assertEquals(quant, preset.quantization)
            }
        }

        // Cross-engine tier switches must land on mobile-safe defaults (never carry Q8/BF16 from Qwen3 into VoxCPM2 2B)
        assertEquals(ModelPreset.VOXCPM2_Q4, ModelPreset.forTierSwitch(ModelPreset.FAST_06B_Q8, ModelSizeTier.VOXCPM2_2B))
        assertEquals(ModelPreset.VOXCPM2_Q4, ModelPreset.forTierSwitch(ModelPreset.FULL_17B_BF16, ModelSizeTier.VOXCPM2_2B))
        assertEquals(ModelPreset.FAST_06B_Q8, ModelPreset.forTierSwitch(ModelPreset.VOXCPM2_Q4, ModelSizeTier.SIZE_06B))
        assertEquals(ModelPreset.FULL_17B_Q4, ModelPreset.forTierSwitch(ModelPreset.VOXCPM2_Q4, ModelSizeTier.SIZE_17B))
        // Same-engine tier switches preserve compatible precision
        assertEquals(ModelPreset.FULL_17B_Q8, ModelPreset.forTierSwitch(ModelPreset.FAST_06B_Q8, ModelSizeTier.SIZE_17B))
    }

    @Test
    fun completeCatalogContainsAll31OfficialQwen3TtsAndVoxCpm2GgufModels() {
        assertEquals(31, ModelsCatalog.ALL_MODELS.size)
        assertEquals(31, ModelsCatalog.ALL_MODELS.map { it.fileName }.distinct().size)

        val voxModels = ModelsCatalog.voxCpm2Models()
        val size06b = ModelsCatalog.ALL_MODELS.filter { it.sizeTier == ModelSizeTier.SIZE_06B }
        val size17b = ModelsCatalog.ALL_MODELS.filter { it.sizeTier == ModelSizeTier.SIZE_17B }
        val codecs = ModelsCatalog.codecModels()

        assertEquals(7, voxModels.size)
        assertEquals(8, size06b.size)
        assertEquals(12, size17b.size)
        assertEquals(4, codecs.size)

        assertTrue(voxModels.all { it.downloadUrl.startsWith("https://huggingface.co/NANI-Nithin/VoxCPM2-GGUF/") })
        assertTrue(ModelsCatalog.specFor("voxcpm2-Q8_0.gguf").fallbackDownloadUrl.contains("audio-cpp/audio.cpp-gguf"))
        assertTrue(ModelsCatalog.specFor("voxcpm2-BF16.gguf").fallbackDownloadUrl.contains("audio-cpp/audio.cpp-gguf"))

        assertEquals(8, ModelsCatalog.modelsForMode(SynthesisMode.SPEAK).size)
        assertEquals(8, ModelsCatalog.modelsForMode(SynthesisMode.CLONE).size)
        assertEquals(4, ModelsCatalog.modelsForMode(SynthesisMode.DESIGN).size)

        val allCatalogFileNames = ModelsCatalog.ALL_MODELS.map { it.fileName }.toSet()
        for (preset in ModelPreset.entries) {
            assertTrue(preset.allRequiredFiles().all { it in allCatalogFileNames })
        }
    }

    @Test
    fun talkerFileForEachModeMatchesHuggingFaceInventory() {
        val preset06 = ModelPreset.TINY_06B_Q4
        assertEquals(
            "qwen-talker-0.6b-customvoice-Q4_K_M.gguf",
            preset06.talkerFileForMode(SynthesisMode.SPEAK)
        )
        assertEquals(
            "qwen-talker-0.6b-base-Q4_K_M.gguf",
            preset06.talkerFileForMode(SynthesisMode.CLONE)
        )
        assertEquals(
            "qwen-talker-1.7b-voicedesign-Q4_K_M.gguf",
            preset06.talkerFileForMode(SynthesisMode.DESIGN)
        )

        val preset17 = ModelPreset.FULL_17B_Q8
        assertEquals(
            "qwen-talker-1.7b-customvoice-Q8_0.gguf",
            preset17.talkerFileForMode(SynthesisMode.SPEAK)
        )
        assertEquals(
            "qwen-talker-1.7b-base-Q8_0.gguf",
            preset17.talkerFileForMode(SynthesisMode.CLONE)
        )
        assertEquals(
            "qwen-talker-1.7b-voicedesign-Q8_0.gguf",
            preset17.talkerFileForMode(SynthesisMode.DESIGN)
        )

        val presetVox = ModelPreset.VOXCPM2_Q4
        assertEquals(listOf("voxcpm2-Q4_K.gguf"), presetVox.allRequiredFiles())
        assertEquals("voxcpm2-Q4_K.gguf", presetVox.talkerFileForMode(SynthesisMode.SPEAK))
        assertEquals("voxcpm2-Q4_K.gguf", presetVox.talkerFileForMode(SynthesisMode.CLONE))
        assertEquals("voxcpm2-Q4_K.gguf", presetVox.talkerFileForMode(SynthesisMode.DESIGN))
    }

    @Test
    fun languageIdsMatchCppAbi() {
        assertEquals(2050, TtsLanguage.ENGLISH.languageId)
        assertEquals(2055, TtsLanguage.CHINESE.languageId)
        assertEquals(2058, TtsLanguage.JAPANESE.languageId)
        assertEquals(-1, TtsLanguage.AUTO.languageId)
    }

    @Test
    fun defaultPresetCustomOverridesAndVoxCpm2SettingsMatchCapabilities() {
        val defaults = AppSettings()
        assertEquals(ModelPreset.FAST_06B_Q8, defaults.preset)
        assertEquals(ModelEngine.QWEN3_TTS, defaults.activeEngine)
        assertFalse(defaults.isVoxCpm2Active)
        assertEquals(0.40f, defaults.streamChunkSec, 1e-4f)
        assertFalse(defaults.hasCustomModelOverrides)
        assertFalse(defaults.supportsSpeakInstruction)
        assertFalse(defaults.copy(preset = ModelPreset.TINY_06B_Q4).supportsSpeakInstruction)
        assertTrue(defaults.copy(preset = ModelPreset.FULL_17B_Q4).supportsSpeakInstruction)
        assertTrue(defaults.copy(preset = ModelPreset.FULL_17B_Q8).supportsSpeakInstruction)

        val overriddenTo17b = defaults.copy(
            customSpeakModel = "qwen-talker-1.7b-customvoice-Q4_K_M.gguf"
        )
        assertTrue(overriddenTo17b.hasCustomModelOverrides)
        assertTrue(overriddenTo17b.supportsSpeakInstruction)
        assertEquals("1.7B · Q4_K_M", overriddenTo17b.activeModelSummaryChip())

        val voxSettings = defaults.copy(preset = ModelPreset.VOXCPM2_Q4)
        assertEquals(ModelEngine.VOXCPM2, voxSettings.activeEngine)
        assertTrue(voxSettings.isVoxCpm2Active)
        assertEquals("", voxSettings.effectiveCodecFileName())
        assertEquals("VoxCPM2 · Q4_K", voxSettings.activeModelSummaryChip())
        assertEquals(2.0f, voxSettings.voxCpm2CfgScale, 1e-4f)
        assertEquals(10, voxSettings.voxCpm2Steps)

        assertTrue(ModelsCatalog.isVoxCpm2FileName("voxcpm2-Q4_K.gguf"))
        assertFalse(ModelsCatalog.isVoxCpm2FileName("qwen-talker-0.6b-base-Q4_K_M.gguf"))
        assertEquals(ModelRole.VOXCPM2_UNIFIED, ModelsCatalog.inferRoleForFile("my-custom-voxcpm2.gguf"))
        assertEquals(ModelRole.CODEC, ModelsCatalog.inferRoleForFile("qwen-tokenizer-12hz-Q4_K_M.gguf"))
    }

    @Test
    fun ggufMagicVerificationAcceptsValidHeaderAndRejectsInvalidOrTruncatedCatalogFile() {
        val tempDir = Files.createTempDirectory("voicemobile_test").toFile()
        try {
            val valid = tempDir.resolve("custom_imported.gguf")
            val validBytes = ByteArray(128)
            validBytes[0] = 'G'.code.toByte()
            validBytes[1] = 'G'.code.toByte()
            validBytes[2] = 'U'.code.toByte()
            validBytes[3] = 'F'.code.toByte()
            valid.writeBytes(validBytes)
            assertTrue(ModelsCatalog.isValidGgufFile(valid))

            // Known catalog filename that was truncated mid-download must be rejected even with GGUF magic
            val truncatedCatalog = tempDir.resolve("qwen-tokenizer-12hz-Q8_0.gguf")
            truncatedCatalog.writeBytes(validBytes)
            assertFalse(ModelsCatalog.isValidGgufFile(truncatedCatalog))

            val truncatedVox = tempDir.resolve("voxcpm2-Q4_K.gguf")
            truncatedVox.writeBytes(validBytes)
            assertFalse(ModelsCatalog.isValidGgufFile(truncatedVox))

            val invalid = tempDir.resolve("invalid.gguf")
            invalid.writeBytes(ByteArray(128) { 0x42 })
            assertFalse(ModelsCatalog.isValidGgufFile(invalid))
        } finally {
            tempDir.deleteRecursively()
        }
    }
}
