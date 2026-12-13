package com.openstation.launcher

import org.json.JSONArray
import org.json.JSONObject
import java.net.HttpURLConnection
import java.net.URL

object StationCapabilities {
    @Volatile var synced: Boolean = false
        private set

    @Volatile var voices: List<Pair<String, String>> =
        AssistantPersonalities.geminiFallbackVoices.map { it.id to it.label }
        private set

    @Volatile var audioRoutes: List<String> = listOf("auto", "speakers", "headphones", "both", "hdmi")
        private set

    @Volatile var eqPresets: List<String> = listOf(
        "balanced", "flat", "bass_boost", "vocal", "night", "rock", "electronic"
    )
        private set

    @Volatile var ringModes: List<String> = listOf(
        "music", "rainbow", "solid", "breathe", "spinner", "off"
    )
        private set

    @Volatile var inputActions: List<String> = listOf(
        "play_pause", "next", "prev", "assistant", "stop_alarm",
        "mic_mute", "led_cycle", "bt_toggle", "vol_up", "vol_down", "launcher", "none"
    )
        private set

    fun routeLabel(id: String): String = when (id) {
        "auto" -> "Авто"
        "speakers" -> "Динамики"
        "headphones" -> "3.5 мм"
        "both" -> "Все сразу"
        "hdmi" -> "HDMI (ТВ)"
        else -> id
    }

    fun eqLabel(id: String): String = when (id) {
        "balanced" -> "Баланс"
        "flat" -> "Ровный"
        "bass_boost" -> "Глубокий бас"
        "vocal" -> "Кино / Голос"
        "night" -> "Ночной"
        "rock" -> "Rock"
        "electronic" -> "Electronic"
        else -> id
    }

    fun ringModeLabel(id: String): String = when (id) {
        "music" -> "Светомузыка"
        "rainbow" -> "Радуга"
        "solid" -> "Сплошной"
        "breathe" -> "Дыхание"
        "spinner" -> "Спиннер"
        "off" -> "Выкл"
        else -> id
    }

    fun syncFromDaemonOnce(): Boolean {
        if (synced) return true
        var conn: HttpURLConnection? = null
        return try {
            conn = (URL("http://127.0.0.1:8080/api/capabilities").openConnection() as HttpURLConnection).apply {
                connectTimeout = 800
                readTimeout = 800
            }
            if (conn.responseCode != 200) return false
            val txt = conn.inputStream.bufferedReader().use { it.readText() }
            parseJson(JSONObject(txt))
            true
        } catch (_: Throwable) {
            false
        } finally {
            try { conn?.disconnect() } catch (_: Throwable) {}
        }
    }

    fun parseJson(cap: JSONObject) {
        fun strList(arr: JSONArray?): List<String> {
            if (arr == null || arr.length() == 0) return emptyList()
            val out = ArrayList<String>(arr.length())
            for (i in 0 until arr.length()) {
                val s = arr.optString(i, "").trim()
                if (s.isNotEmpty() && !out.contains(s)) out.add(s)
            }
            return out
        }

        val voicesArr = cap.optJSONArray("voices")
        if (voicesArr != null && voicesArr.length() > 0) {
            val parsed = ArrayList<Pair<String, String>>(voicesArr.length())
            for (i in 0 until voicesArr.length()) {
                val o = voicesArr.optJSONObject(i) ?: continue
                val id = o.optString("id", "").trim()
                if (id.isEmpty()) continue
                val gender = if (o.optString("gender", "") == "male") "муж." else "жен."
                parsed.add(id to "$id ($gender)")
            }
            if (parsed.isNotEmpty()) voices = AssistantPersonalities.geminiVoicesFromCapabilities(parsed).map { it.id to it.label }
        }
        strList(cap.optJSONArray("audioRoutes")).takeIf { it.isNotEmpty() }?.let { audioRoutes = it }
        strList(cap.optJSONArray("eqPresets")).filter { it != "custom" }.takeIf { it.isNotEmpty() }?.let {
            eqPresets = it
        }
        strList(cap.optJSONArray("ledModes")).filter { it != "voice" }.takeIf { it.isNotEmpty() }?.let {
            ringModes = it
        }
        strList(cap.optJSONArray("inputActions")).takeIf { it.isNotEmpty() }?.let { inputActions = it }
        synced = true
    }
}
