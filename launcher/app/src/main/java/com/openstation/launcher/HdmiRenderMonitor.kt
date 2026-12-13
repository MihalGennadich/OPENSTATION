package com.openstation.launcher

import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.os.Handler
import java.io.File

/** Observes HDMI without changing Android power state or the audio service. */
internal class HdmiRenderMonitor(
    private val context: Context,
    private val handler: Handler,
    private val onChanged: (Boolean) -> Unit
) {
    private var started = false
    private var registered = false
    private var lastDecision: Boolean? = null
    private val poll = Runnable { refresh() }
    private val receiver = object : BroadcastReceiver() {
        override fun onReceive(context: Context?, intent: Intent?) {
            // Read hardware rather than trusting a stale sticky broadcast.
            refresh()
        }
    }

    fun start() {
        if (started) return
        started = true
        lastDecision = null
        try {
            context.registerReceiver(receiver, IntentFilter("android.intent.action.HDMI_PLUGGED"))
            registered = true
        } catch (_: RuntimeException) {
            // Some firmware does not expose the broadcast; the slow poll remains.
        }
        refresh()
    }

    fun stop() {
        started = false
        handler.removeCallbacks(poll)
        if (registered) {
            try { context.unregisterReceiver(receiver) } catch (_: IllegalArgumentException) {}
            registered = false
        }
    }

    private fun refresh() {
        if (!started) return
        handler.removeCallbacks(poll)
        val render = HdmiRenderPolicy.shouldRender(
            readState("/sys/class/amhdmitx/amhdmitx0/hpd_state"),
            readState("/sys/class/switch/hdmi/state")
        )
        if (render != lastDecision) {
            lastDecision = render
            onChanged(render)
        }
        // Covers missed hotplug events. Unknown/unsupported hardware keeps its UI.
        handler.postDelayed(poll, 2000L)
    }

    private fun readState(path: String): String? = try {
        File(path).bufferedReader().use { it.readLine() }
    } catch (_: Exception) {
        null
    }
}
