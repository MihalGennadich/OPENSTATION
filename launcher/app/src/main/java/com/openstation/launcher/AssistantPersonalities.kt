package com.openstation.launcher

import org.json.JSONObject

/** One entry of the active backend's voice catalogue (`assistant.voices[]` of /api/status). */
internal data class VoiceOption(
    val id: String,
    val label: String,
    val gender: String = ""
)

/** One entry of `assistant.providers[]` of /api/status: the daemon-supplied texts of a backend. */
internal data class ProviderOption(
    val id: String,
    val label: String,
    val keyLabel: String,
    val keyPlaceholder: String,
    val keySet: Boolean,
    val warning: String,
    val routeSupported: Boolean,
    val voices: List<VoiceOption>
)

/**
 * Read-only view of one JSON object of /api/status. The unit tests run against the stubbed
 * `android.jar` (no real `org.json`), so the catalogue parsers work on this interface; the
 * production implementation wraps a [JSONObject], the tests a map.
 */
internal interface StatusJson {
    fun str(key: String): String
    fun bool(key: String): Boolean
    fun objects(key: String): List<StatusJson>
}

private class OrgJsonStatusJson(private val obj: JSONObject) : StatusJson {
    override fun str(key: String): String = obj.optString(key, "")
    override fun bool(key: String): Boolean = obj.optBoolean(key, false)
    override fun objects(key: String): List<StatusJson> {
        val arr = obj.optJSONArray(key) ?: return emptyList()
        return (0 until arr.length()).mapNotNull { arr.optJSONObject(it)?.let(::OrgJsonStatusJson) }
    }
}

internal object AssistantPersonalities {
    const val PROVIDER_GEMINI = "gemini"
    const val PROVIDER_OPENAI = "openai"

    private const val UNIVERSAL_PROMPT =
        "Ты — девушка, голосовая помощница Алиса на умной колонке Яндекс Станция Макс с открытой прошивкой OpenStation Max (полный root-доступ и живой доступ в интернет). Отвечай по-русски живо, дружелюбно, естественно и кратко (1-3 предложения, если не просят подробнее). Обязательно используй локальные инструменты: web_search, get_weather, fetch_url, set_volume, set_eq_preset, set_audio_route, set_led_ring, manage_timer, tv_hdmi_cec, remote_control, music_control и manage_apps."
    private const val UNIVERSAL_ALT_PREFIX =
        "Ты — голосовой ассистент Алиса на умной колонке Яндекс Станция Макс с открытой прошивкой OpenStation Max"

    private val maleNames = setOf(
        "джарвис", "jarvis", "макс", "max", "марк", "алекс", "alex", "олег", "иван",
        "артем", "артём", "борис", "денис", "виктор", "дмитрий", "орион", "orion",
        "кеша", "барс", "робот", "greg", "steve", "tony", "ultron", "david", "john", "peter"
    )
    // Full upstream Gemini catalogue, available before any daemon capabilities response.
    val geminiFallbackVoices = listOf(
        VoiceOption("Aoede", "Aoede (женский, мягкий)", "female"),
        VoiceOption("Kore", "Kore (женский, яркий)", "female"),
        VoiceOption("Leda", "Leda (женский, живой)", "female"),
        VoiceOption("Zephyr", "Zephyr (лёгкий)", "female"),
        VoiceOption("Puck", "Puck (мужской, бодрый)", "male"),
        VoiceOption("Charon", "Charon (мужской, глубокий)", "male"),
        VoiceOption("Fenrir", "Fenrir (мужской, энергичный)", "male"),
        VoiceOption("Orus", "Orus (мужской, ровный)", "male"),
        VoiceOption("Sulafat", "Sulafat (нежный женский)", "female"),
        VoiceOption("Autonoe", "Autonoe (спокойный женский)", "female"),
        VoiceOption("Callirrhoe", "Callirrhoe (глубокий женский)", "female"),
        VoiceOption("Despina", "Despina (игривый женский)", "female"),
        VoiceOption("Achernar", "Achernar (ясный женский)", "female"),
        VoiceOption("Erinome", "Erinome (тихий женский)", "female"),
        VoiceOption("Gacrux", "Gacrux (тёплый женский)", "female"),
        VoiceOption("Laomedeia", "Laomedeia (певучий женский)", "female"),
        VoiceOption("Pulcherrima", "Pulcherrima (бархатный женский)", "female"),
        VoiceOption("Vindemiatrix", "Vindemiatrix (сдержанный женский)", "female"),
        VoiceOption("Algenib", "Algenib (хриплый грубый)", "male"),
        VoiceOption("Zubenelgenubi", "Zubenelgenubi (свойский разговорный)", "male"),
        VoiceOption("Sadachbia", "Sadachbia (спокойный диктор)", "male"),
        VoiceOption("Achird", "Achird (дружелюбный)", "male"),
        VoiceOption("Algieba", "Algieba (уверенный)", "male"),
        VoiceOption("Alnilam", "Alnilam (ровный)", "male"),
        VoiceOption("Enceladus", "Enceladus (глубокий)", "male"),
        VoiceOption("Iapetus", "Iapetus (суховатый)", "male"),
        VoiceOption("Rasalgethi", "Rasalgethi (тёплый мужской)", "male"),
        VoiceOption("Sadaltager", "Sadaltager (мягкий мужской)", "male"),
        VoiceOption("Schedar", "Schedar (нейтральный)", "male"),
        VoiceOption("Umbriel", "Umbriel (загадочный)", "male")
    )
    private val maleVoices = geminiFallbackVoices.filter { it.gender == "male" }.map { it.id }.toSet()

    // OpenAI Realtime built-in voice ids. Genders are provisional (OpenAI documents none):
    // marin/coral/sage/shimmer are treated as female, the rest as male — the same split as the
    // daemon table (assistant_voices.hpp).
    private val openAiVoices = listOf(
        VoiceOption("alloy", "Alloy (мужской, нейтральный)", "male"),
        VoiceOption("ash", "Ash (мужской, сбалансированный)", "male"),
        VoiceOption("ballad", "Ballad (мужской, эмоциональный)", "male"),
        VoiceOption("coral", "Coral (женский, яркий)", "female"),
        VoiceOption("echo", "Echo (мужской, спокойный)", "male"),
        VoiceOption("sage", "Sage (женский, мудрый)", "female"),
        VoiceOption("shimmer", "Shimmer (женский, мягкий)", "female"),
        VoiceOption("verse", "Verse (мужской, харизматичный)", "male"),
        VoiceOption("marin", "Marin (женский, плавный)", "female"),
        VoiceOption("cedar", "Cedar (мужской, тёплый)", "male")
    )
    private val openAiMaleVoices = openAiVoices.filter { it.gender == "male" }.map { it.id }.toSet()

    // Legacy /api/capabilities may list only eight voices; keep the complete local fallback.
    // The active backend's explicit status catalogue still wins in voicesFor().
    fun geminiVoicesFromCapabilities(capabilities: List<Pair<String, String>>): List<VoiceOption> {
        val voices = geminiFallbackVoices.associateByTo(linkedMapOf()) { it.id }
        for ((rawId, label) in capabilities) {
            val id = rawId.trim()
            if (id.isEmpty() || openAiVoices.any { it.id == id }) continue
            val gender = voices[id]?.gender.orEmpty()
            voices[id] = VoiceOption(id, label.ifBlank { id }, gender)
        }
        return voices.values.toList()
    }

    val geminiModalVoices: List<VoiceOption>
        get() = geminiVoicesFromCapabilities(StationCapabilities.voices)
    val geminiWizardVoices: List<VoiceOption>
        get() = geminiModalVoices

    val presets = listOf(
        Triple(
            "universal", "Универсальная",
            UNIVERSAL_PROMPT
        ),
        Triple(
            "concise", "Краткая и чёткая",
            "Ты — голосовой ассистент Алиса на Станции Макс. Отвечай максимально кратко и по делу на русском языке (1-2 предложения), сразу выполняй команды управления музыкой, громкостью, ТВ, подсветкой и поиском через доступные инструменты."
        ),
        Triple(
            "witty", "Дружелюбная с юмором",
            "Ты — весёлая и остроумная Алиса на Станции Макс. Общайся по-русски тепло, живо и иногда с лёгкой шуткой, оставаясь полезной и используя все встроенные инструменты колонки для музыки, погоды, ТВ и умного дома."
        )
    )

    // ===== Provider plumbing =====

    fun isOpenAi(provider: String?): Boolean =
        (provider ?: "").trim().equals(PROVIDER_OPENAI, ignoreCase = true)

    /** Active backend of the saved config: `config.assistant.mode`; anything but "openai" is Gemini. */
    fun providerOf(cfgAssistant: JSONObject?): String = providerMode(cfgAssistant?.optString("mode", ""))

    fun providerMode(mode: String?): String =
        if ((mode ?: "").trim().equals(PROVIDER_OPENAI, ignoreCase = true)) PROVIDER_OPENAI else PROVIDER_GEMINI

    /** Config key that stores the voice / the "key is stored" flag of the given backend. */
    fun voiceKey(provider: String): String =
        if (isOpenAi(provider)) "openaiVoice" else "voiceName"

    fun keySetField(provider: String): String =
        if (isOpenAi(provider)) "openaiApiKeySet" else "geminiApiKeySet"

    fun apiKeyField(provider: String): String =
        if (isOpenAi(provider)) "openaiApiKey" else "geminiApiKey"

    fun proxyHostField(provider: String): String =
        if (isOpenAi(provider)) "openaiProxyHost" else "geminiProxyHost"

    /** Human label of a backend for texts the launcher composes itself. */
    fun providerLabel(provider: String): String =
        if (isOpenAi(provider)) "ChatGPT (OpenAI Realtime)" else "Gemini Live"

    /** `assistant.voices[]` of the status' `assistant` object; empty when no catalogue is published. */
    fun voicesFromStatus(assistantJson: JSONObject?): List<VoiceOption> =
        voicesFrom(assistantJson?.let(::OrgJsonStatusJson))

    /** `assistant.providers[]` of the status' `assistant` object; empty for a daemon without the
     * OpenAI backend — callers then hide the backend choice and keep the Gemini-only flow. */
    fun providersFromStatus(assistantJson: JSONObject?): List<ProviderOption> =
        providersFrom(assistantJson?.let(::OrgJsonStatusJson))

    fun voicesFrom(json: StatusJson?): List<VoiceOption> {
        val out = ArrayList<VoiceOption>()
        for (v in json?.objects("voices").orEmpty()) {
            val id = v.str("id").trim()
            if (id.isEmpty()) continue
            val label = v.str("label").trim()
            out.add(VoiceOption(id, label.ifEmpty { id }, normalizeGender(v.str("gender"))))
        }
        return out
    }

    fun providersFrom(json: StatusJson?): List<ProviderOption> {
        val out = ArrayList<ProviderOption>()
        for (p in json?.objects("providers").orEmpty()) {
            val id = p.str("id").trim()
            if (id.isEmpty()) continue
            out.add(
                ProviderOption(
                    id = id,
                    label = p.str("label").trim().ifEmpty { providerLabel(id) },
                    keyLabel = p.str("keyLabel").trim(),
                    keyPlaceholder = p.str("keyPlaceholder").trim(),
                    keySet = p.bool("keySet"),
                    warning = p.str("warning").trim(),
                    routeSupported = p.bool("routeSupported"),
                    voices = voicesFrom(p)
                )
            )
        }
        return out
    }

    /** "female" / "male" from a catalogue entry or the status; anything else is "" (unknown). */
    fun normalizeGender(gender: String?): String =
        when (gender?.trim().orEmpty().lowercase()) {
            "female" -> "female"
            "male" -> "male"
            else -> ""
        }

    /**
     * Voice pills for a backend: the catalogue the daemon published for it, otherwise the
     * hard-coded list. [published] is `voicesFromStatus(activeAssistantJson)`; when it is empty
     * but [providers] carries the catalogue of [provider], that one is used.
     */
    fun voicesFor(
        provider: String,
        published: List<VoiceOption>,
        providers: List<ProviderOption> = emptyList(),
        fallbackGemini: List<VoiceOption> = geminiModalVoices
    ): List<VoiceOption> {
        if (published.isNotEmpty()) return published
        providers.firstOrNull { it.id.equals(provider, ignoreCase = true) }
            ?.takeIf { it.voices.isNotEmpty() }
            ?.let { return it.voices }
        return if (isOpenAi(provider)) openAiVoices else fallbackGemini
    }

    fun isMaleVoice(voiceName: String?, provider: String = PROVIDER_GEMINI): Boolean {
        val voice = (voiceName ?: "").trim()
        return if (isOpenAi(provider)) voice in openAiMaleVoices else voice in maleVoices
    }

    fun isLikelyMaleName(name: String?): Boolean =
        (name ?: "").trim().lowercase() in maleNames

    fun defaultVoiceForName(name: String?, provider: String = PROVIDER_GEMINI): String {
        if (isOpenAi(provider)) return if (isLikelyMaleName(name)) "cedar" else "marin"
        return if (isLikelyMaleName(name)) "Puck" else "Aoede"
    }

    fun keyForPrompt(prompt: String): String {
        val clean = prompt.trim()
        if (clean.isEmpty()) return ""
        presets.firstOrNull { it.third == clean }?.let { return it.first }
        if (clean.startsWith(UNIVERSAL_ALT_PREFIX) ||
            clean.contains("с открытой прошивкой OpenStation Max (полный root-доступ и живой доступ в интернет)")
        ) {
            return "universal"
        }
        if (clean.contains("Отвечай максимально кратко и по делу на русском языке (1-2 предложения)")) {
            return "concise"
        }
        if (clean.contains("иногда с лёгкой шуткой, оставаясь полезной")) {
            return "witty"
        }
        return ""
    }
}
