package com.tucavr.browser

import com.tucavr.browser.engine.MetaBrowserLauncher
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class MetaBrowserLauncherTest {
    @Test
    fun `only http and https addresses are launchable in Meta Browser`() {
        assertTrue(MetaBrowserLauncher.isLaunchableUrl("https://www.youtube.com/watch?v=123"))
        assertTrue(MetaBrowserLauncher.isLaunchableUrl("http://192.168.0.10:8080/video"))
        assertTrue(MetaBrowserLauncher.isLaunchableUrl("  https://example.org  "))

        assertFalse(MetaBrowserLauncher.isLaunchableUrl("about:blank"))
        assertFalse(MetaBrowserLauncher.isLaunchableUrl("javascript:alert(1)"))
        assertFalse(MetaBrowserLauncher.isLaunchableUrl("file:///sdcard/video.mp4"))
        assertFalse(MetaBrowserLauncher.isLaunchableUrl(""))
        assertFalse(MetaBrowserLauncher.isLaunchableUrl(null))
    }
}
