package com.openstation.launcher

import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class HdmiRenderPolicyTest {
    @Test fun unplugThenReconnectRestoresRendering() {
        val decisions = listOf("1", "0", "0", "1").map {
            HdmiRenderPolicy.shouldRender(it, null)
        }
        assertTrue(decisions[0])
        assertFalse(decisions[1])
        assertFalse(decisions[2])
        assertTrue(decisions[3])
    }

    @Test fun unsupportedOrUnreadableHardwareKeepsUiAvailable() {
        for (value in listOf(null, "", "error", "-1", "2")) {
            assertTrue(HdmiRenderPolicy.shouldRender(value, null))
        }
    }

    @Test fun amlogicSwitchIsAValidFallback() {
        assertFalse(HdmiRenderPolicy.shouldRender(null, "HDMI=0\n"))
        assertTrue(HdmiRenderPolicy.shouldRender(null, "HDMI=1\n"))
        assertTrue(HdmiRenderPolicy.shouldRender(null, "HDMI=unknown"))
    }

    @Test fun freshHardwareStateWinsOverStaleFallback() {
        assertTrue(HdmiRenderPolicy.shouldRender("1\n", "HDMI=0"))
        assertFalse(HdmiRenderPolicy.shouldRender("0\n", "HDMI=1"))
    }
}
