package com.tucavr.designsystem

import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

class VoidBrandLogoTest {
    @Test
    fun `lockup width preserves canonical 680x228 aspect ratio`() {
        assertEquals(680, VoidBrandLogo.lockupWidthPx(228))
        assertEquals(143, VoidBrandLogo.lockupWidthPx(48))
        assertEquals(161, VoidBrandLogo.lockupWidthPx(54))
    }

    @Test
    fun `sidebar lockup width fits within 288px sidebar usable inner width`() {
        // Sidebar is 288px at 160dpi (1dp == 1px), with 16dp outer + 8dp header padding on each side -> 240px usable.
        val sidebarUsableWidthPx = 288 - (16 + 8) * 2
        val lockupWidthPx = VoidBrandLogo.lockupWidthPx(54)
        assertTrue(
            "Expected sidebar lockup width ($lockupWidthPx px) to fit within $sidebarUsableWidthPx px",
            lockupWidthPx <= sidebarUsableWidthPx,
        )
    }
}
