package com.openstation.launcher

/** Hide only when a hardware status explicitly says that HDMI is disconnected. */
internal object HdmiRenderPolicy {
    fun shouldRender(hpd: String?, switchState: String?): Boolean {
        val primary = parseState(hpd)
        val fallback = parseState(switchState?.trim()?.removePrefix("HDMI="))
        return primary ?: fallback ?: true
    }

    private fun parseState(value: String?): Boolean? = when (value?.trim()) {
        "0" -> false
        "1" -> true
        else -> null
    }
}
