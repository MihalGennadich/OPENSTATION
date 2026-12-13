package com.openstation.launcher

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * Map-backed stand-in for a status JSON object: the unit tests run against the stubbed
 * `android.jar`, whose `org.json` neither parses nor stores anything.
 */
private class FakeStatusJson(private val values: Map<String, Any?>) : StatusJson {
    override fun str(key: String): String = values[key]?.toString().orEmpty()
    override fun bool(key: String): Boolean = values[key] == true
    override fun objects(key: String): List<StatusJson> =
        (values[key] as? List<*>)?.mapNotNull { (it as? Map<*, *>)?.let { m -> FakeStatusJson(m as Map<String, Any?>) } }.orEmpty()
}

private fun status(vararg pairs: Pair<String, Any?>): StatusJson = FakeStatusJson(mapOf(*pairs))

class AssistantPersonalitiesTest {
    @Test fun selectedPersonalityIsRecoveredFromSavedPrompt() {
        assertEquals(3, AssistantPersonalities.presets.size)
        for ((key, _, prompt) in AssistantPersonalities.presets) {
            assertEquals(key, AssistantPersonalities.keyForPrompt(prompt))
        }
        val legacyUniversal =
            "Ты — голосовой ассистент Алиса на умной колонке Яндекс Станция Макс с открытой прошивкой OpenStation Max (полный root-доступ и живой доступ в интернет). Отвечай по-русски живо."
        assertEquals("universal", AssistantPersonalities.keyForPrompt(legacyUniversal))
        assertEquals("", AssistantPersonalities.keyForPrompt("Свой характер"))
        assertEquals("", AssistantPersonalities.keyForPrompt(""))
    }

    @Test fun presetAndCustomNamesResolveVoicesAndGender() {
        assertFalse(AssistantPersonalities.isLikelyMaleName("Алиса"))
        assertFalse(AssistantPersonalities.isLikelyMaleName("Пятница"))
        assertFalse(AssistantPersonalities.isLikelyMaleName("Вега"))
        assertFalse(AssistantPersonalities.isLikelyMaleName("Алёна"))

        assertTrue(AssistantPersonalities.isLikelyMaleName("Джарвис"))
        assertTrue(AssistantPersonalities.isLikelyMaleName("Макс"))
        assertTrue(AssistantPersonalities.isLikelyMaleName("Артём"))
        assertTrue(AssistantPersonalities.isLikelyMaleName("Orion"))

        assertEquals("Puck", AssistantPersonalities.defaultVoiceForName("Джарвис"))
        assertEquals("Aoede", AssistantPersonalities.defaultVoiceForName("Вега"))
        assertTrue(AssistantPersonalities.isMaleVoice("Charon"))
        assertFalse(AssistantPersonalities.isMaleVoice("Aoede"))
    }

    @Test fun providerIsReadFromTheSavedMode() {
        assertEquals("gemini", AssistantPersonalities.providerOf(null))
        assertEquals("gemini", AssistantPersonalities.providerMode(""))
        assertEquals("gemini", AssistantPersonalities.providerMode("gemini"))
        assertEquals("openai", AssistantPersonalities.providerMode("openai"))
        assertEquals("openai", AssistantPersonalities.providerMode(" OpenAI "))
    }

    @Test fun configKeysFollowTheProvider() {
        assertEquals("voiceName", AssistantPersonalities.voiceKey("gemini"))
        assertEquals("openaiVoice", AssistantPersonalities.voiceKey("openai"))
        assertEquals("geminiApiKeySet", AssistantPersonalities.keySetField("gemini"))
        assertEquals("openaiApiKeySet", AssistantPersonalities.keySetField("openai"))
        assertEquals("geminiApiKey", AssistantPersonalities.apiKeyField("gemini"))
        assertEquals("openaiApiKey", AssistantPersonalities.apiKeyField("openai"))
        assertEquals("geminiProxyHost", AssistantPersonalities.proxyHostField("gemini"))
        assertEquals("openaiProxyHost", AssistantPersonalities.proxyHostField("openai"))
    }

    @Test fun openAiVoicesUseTheProvisionalGenderTable() {
        assertFalse(AssistantPersonalities.isMaleVoice("marin", "openai"))
        assertFalse(AssistantPersonalities.isMaleVoice("coral", "openai"))
        assertFalse(AssistantPersonalities.isMaleVoice("sage", "openai"))
        assertFalse(AssistantPersonalities.isMaleVoice("shimmer", "openai"))
        assertTrue(AssistantPersonalities.isMaleVoice("cedar", "openai"))
        assertTrue(AssistantPersonalities.isMaleVoice("alloy", "openai"))
        assertTrue(AssistantPersonalities.isMaleVoice("ash", "openai"))
        assertTrue(AssistantPersonalities.isMaleVoice("ballad", "openai"))
        assertTrue(AssistantPersonalities.isMaleVoice("echo", "openai"))
        assertTrue(AssistantPersonalities.isMaleVoice("verse", "openai"))
        // Unknown ids are never male, and the Gemini set stays untouched by the OpenAI table.
        assertFalse(AssistantPersonalities.isMaleVoice("Puck", "openai"))
        assertFalse(AssistantPersonalities.isMaleVoice("cedar", "gemini"))
        assertTrue(AssistantPersonalities.isMaleVoice("Orus", "gemini"))

        assertEquals("cedar", AssistantPersonalities.defaultVoiceForName("Джарвис", "openai"))
        assertEquals("cedar", AssistantPersonalities.defaultVoiceForName("Jarvis", "openai"))
        assertEquals("marin", AssistantPersonalities.defaultVoiceForName("Алиса", "openai"))
        assertEquals("marin", AssistantPersonalities.defaultVoiceForName("", "openai"))
        assertEquals("Puck", AssistantPersonalities.defaultVoiceForName("Джарвис", "gemini"))
        assertEquals("Aoede", AssistantPersonalities.defaultVoiceForName("Алиса", "gemini"))
    }

    @Test fun voicesAreParsedFromTheStatusCatalogue() {
        assertEquals(emptyList<VoiceOption>(), AssistantPersonalities.voicesFrom(null))
        assertEquals(emptyList<VoiceOption>(), AssistantPersonalities.voicesFrom(status("state" to "idle")))

        // The catalogue of the status' `assistant` object.
        val assistant = status(
            "provider" to "openai",
            "voices" to listOf(
                mapOf("id" to "marin", "label" to "Marin (женский, плавный)", "gender" to "female", "default" to true),
                mapOf("id" to "cedar", "label" to "Cedar (мужской, тёплый)", "gender" to "male"),
                // No label: the id is shown. No gender: unknown.
                mapOf("id" to "ash"),
                // Entries without an id are skipped.
                mapOf("label" to "без id")
            )
        )
        val voices = AssistantPersonalities.voicesFrom(assistant)
        assertEquals(
            listOf(
                VoiceOption("marin", "Marin (женский, плавный)", "female"),
                VoiceOption("cedar", "Cedar (мужской, тёплый)", "male"),
                VoiceOption("ash", "ash", "")
            ),
            voices
        )
        // A gender outside the known vocabulary is "unknown", not a guess.
        assertEquals("", AssistantPersonalities.normalizeGender(" robot "))
        assertEquals("male", AssistantPersonalities.normalizeGender("Male"))
        assertEquals("female", AssistantPersonalities.normalizeGender("female"))
        assertEquals("", AssistantPersonalities.normalizeGender(null))
    }

    @Test fun voiceListFallsBackToTheHardCodedCatalogue() {
        val geminiWizard = AssistantPersonalities.geminiWizardVoices
        val expectedGemini = setOf(
            "Aoede", "Kore", "Leda", "Zephyr", "Puck", "Charon", "Fenrir", "Orus",
            "Sulafat", "Autonoe", "Callirrhoe", "Despina", "Achernar", "Erinome", "Gacrux",
            "Laomedeia", "Pulcherrima", "Vindemiatrix", "Algenib", "Zubenelgenubi", "Sadachbia",
            "Achird", "Algieba", "Alnilam", "Enceladus", "Iapetus", "Rasalgethi", "Sadaltager",
            "Schedar", "Umbriel"
        )
        assertEquals(30, geminiWizard.size)
        assertEquals(expectedGemini, geminiWizard.map { it.id }.toSet())
        assertEquals(geminiWizard, AssistantPersonalities.geminiModalVoices)
        assertEquals(16, geminiWizard.count { it.gender == "male" })
        assertEquals(14, geminiWizard.count { it.gender == "female" })
        assertTrue(AssistantPersonalities.isMaleVoice("Achird", "gemini"))
        assertFalse(AssistantPersonalities.isMaleVoice("Sulafat", "gemini"))

        // Nothing published and no providers[]: retain every upstream voice locally.
        assertEquals(geminiWizard, AssistantPersonalities.voicesFor("gemini", emptyList(), emptyList(), geminiWizard))
        val openAi = AssistantPersonalities.voicesFor("openai", emptyList())
        assertEquals(10, openAi.size)
        assertEquals(setOf("marin", "cedar", "coral", "sage", "shimmer", "alloy", "ash", "ballad", "echo", "verse"), openAi.map { it.id }.toSet())

        // The active catalogue wins over everything else.
        val published = listOf(VoiceOption("marin", "Marin", "female"))
        assertEquals(published, AssistantPersonalities.voicesFor("openai", published))
        // A catalogue of another backend (not active) is taken from providers[].
        val providers = listOf(
            ProviderOption("gemini", "Gemini Live", "Gemini API Key", "AIza...", true, "", true, geminiWizard),
            ProviderOption("openai", "ChatGPT (OpenAI Realtime)", "OpenAI API Key", "sk-proj-...", false, "риск", false, openAi)
        )
        assertEquals(openAi, AssistantPersonalities.voicesFor("openai", emptyList(), providers))
        assertEquals(geminiWizard, AssistantPersonalities.voicesFor("gemini", emptyList(), providers, geminiWizard))
    }

    @Test fun legacyCapabilitiesDoNotShrinkTheGeminiFallbackOrMixProviders() {
        val legacy = listOf("Aoede", "Kore", "Leda", "Zephyr", "Puck", "Charon", "Fenrir", "Orus")
            .map { it to "Старое описание $it" }
        val fallback = AssistantPersonalities.geminiVoicesFromCapabilities(legacy)
        assertEquals(30, fallback.size)
        assertEquals(AssistantPersonalities.geminiFallbackVoices.map { it.id }.toSet(), fallback.map { it.id }.toSet())
        assertEquals("Старое описание Aoede", fallback.first { it.id == "Aoede" }.label)
        assertEquals("male", fallback.first { it.id == "Charon" }.gender)
        assertEquals("male", fallback.first { it.id == "Umbriel" }.gender)
        assertEquals(fallback, AssistantPersonalities.voicesFor("gemini", emptyList(), emptyList(), fallback))
        val extended = AssistantPersonalities.geminiVoicesFromCapabilities(legacy + listOf("marin" to "OpenAI", "FutureGemini" to "Новый голос"))
        assertEquals(31, extended.size)
        assertFalse(extended.any { it.id == "marin" })
        assertTrue(extended.any { it.id == "FutureGemini" })
    }

    @Test fun providersAreParsedFromTheStatus() {
        assertEquals(emptyList<ProviderOption>(), AssistantPersonalities.providersFrom(null))
        // Old daemon: no providers[] -> the backend choice stays hidden.
        assertEquals(emptyList<ProviderOption>(), AssistantPersonalities.providersFrom(status("voices" to emptyList<Any>())))

        val assistant = status(
            "providers" to listOf(
                mapOf(
                    "id" to "gemini", "label" to "Gemini Live",
                    "keyLabel" to "Gemini API Key", "keyPlaceholder" to "AIza... или AQ.Ab8...", "keySet" to true,
                    "routeLabel" to "Соединение с Gemini", "routeSupported" to true, "warning" to "",
                    "voices" to listOf(mapOf("id" to "Aoede", "label" to "Aoede", "gender" to "female", "default" to true))
                ),
                mapOf(
                    "id" to "openai", "label" to "ChatGPT (OpenAI Realtime)",
                    "keyLabel" to "OpenAI API Key", "keyPlaceholder" to "sk-proj-...", "keySet" to false,
                    "routeSupported" to false, "warning" to "Доступ к OpenAI через VPN ..."
                ),
                mapOf("label" to "без id")
            )
        )
        val providers = AssistantPersonalities.providersFrom(assistant)
        assertEquals(2, providers.size)
        assertEquals("gemini", providers[0].id)
        assertEquals("Gemini Live", providers[0].label)
        assertEquals("Gemini API Key", providers[0].keyLabel)
        assertTrue(providers[0].keySet)
        assertTrue(providers[0].routeSupported)
        assertEquals(listOf(VoiceOption("Aoede", "Aoede", "female")), providers[0].voices)
        assertEquals("openai", providers[1].id)
        assertEquals("ChatGPT (OpenAI Realtime)", providers[1].label)
        assertFalse(providers[1].keySet)
        assertFalse(providers[1].routeSupported)
        assertEquals("sk-proj-...", providers[1].keyPlaceholder)
        assertEquals("Доступ к OpenAI через VPN ...", providers[1].warning)
        assertEquals(emptyList<VoiceOption>(), providers[1].voices)
        assertEquals("Gemini Live", AssistantPersonalities.providerLabel("gemini"))
        assertEquals("ChatGPT (OpenAI Realtime)", AssistantPersonalities.providerLabel("openai"))
        // A provider without a label falls back to the built-in one.
        assertEquals("Gemini Live", AssistantPersonalities.providersFrom(status("providers" to listOf(mapOf("id" to "gemini"))))[0].label)
    }
}
