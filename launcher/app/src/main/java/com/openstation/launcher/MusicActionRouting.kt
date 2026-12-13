package com.openstation.launcher

import java.util.Locale

/** An explicit service must not be redirected to another player's active session. */
internal object MusicActionRouting {
    private val radioActions = setOf(
        "PLAY", "PLAY_PAUSE", "TOGGLE", "RESUME", "PLAY_ONLY", "PAUSE", "STOP",
        "MOVE_FORWARD", "NEXT", "MOVE_BACKWARD", "PREV", "PREVIOUS", "LIKE"
    )

    fun shouldForwardToRadio(action: String, service: String, radioActiveOwner: Boolean): Boolean =
        radioActiveOwner && !service.trim().equals("yandex", ignoreCase = true) &&
            action.trim().uppercase(Locale.ROOT) in radioActions
}
