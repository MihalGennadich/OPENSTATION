package com.openstation.launcher

import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class MusicActionRoutingTest {
    @Test fun explicitYandexCommandsReachYandexEvenWhenRadioOwnsPlayback() {
        for (action in listOf("PLAY", "PLAY_PAUSE", "TOGGLE", "RESUME", "PLAY_ONLY", "PAUSE", "STOP",
                              "MOVE_FORWARD", "NEXT", "MOVE_BACKWARD", "PREV", "PREVIOUS", "LIKE")) {
            assertFalse(action, MusicActionRouting.shouldForwardToRadio(action, "yandex", true))
        }
        assertFalse(MusicActionRouting.shouldForwardToRadio(" next ", " YANDEX ", true))
    }

    @Test fun genericTransportStillFollowsActiveRadio() {
        for (action in listOf("PLAY", "PLAY_PAUSE", "TOGGLE", "RESUME", "PLAY_ONLY", "PAUSE", "STOP",
                              "MOVE_FORWARD", "NEXT", "MOVE_BACKWARD", "PREV", "PREVIOUS", "LIKE")) {
            assertTrue(action, MusicActionRouting.shouldForwardToRadio(action, "", true))
            assertFalse(action, MusicActionRouting.shouldForwardToRadio(action, "", false))
        }
    }

    @Test fun globalPauseAndYandexOnlyActionsAreNeverRadioTransport() {
        for (action in listOf("PAUSE_ALL", "DISLIKE", "PLAY_LIKED", "MY_WAVE", "PLAY_CHART", "UNKNOWN")) {
            assertFalse(action, MusicActionRouting.shouldForwardToRadio(action, "", true))
        }
    }
}
