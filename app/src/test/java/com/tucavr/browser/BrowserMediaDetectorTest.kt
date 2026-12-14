package com.tucavr.browser

import com.tucavr.browser.engine.BrowserMediaDetector
import com.tucavr.browser.engine.BrowserMediaScript
import com.tucavr.browser.state.MediaCommand
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class BrowserMediaDetectorTest {
    @Test
    fun `direct media streams and files are recognized while segments and assets are ignored`() {
        assertTrue(BrowserMediaDetector.isDirectMediaStreamUrl("https://cdn.example.com/movie_180_SBS.mp4"))
        assertTrue(BrowserMediaDetector.isDirectMediaStreamUrl("https://cdn.example.com/live/master.m3u8?token=abc"))
        assertTrue(BrowserMediaDetector.isDirectMediaStreamUrl("https://cdn.example.com/dash/manifest.mpd"))
        assertTrue(BrowserMediaDetector.isDirectMediaStreamUrl("http://192.168.1.5/clip.webm"))

        assertFalse(BrowserMediaDetector.isDirectMediaStreamUrl("https://cdn.example.com/seg_001.ts"))
        assertFalse(BrowserMediaDetector.isDirectMediaStreamUrl("https://cdn.example.com/chunk.m4s"))
        assertFalse(BrowserMediaDetector.isDirectMediaStreamUrl("https://cdn.example.com/app.js"))
        assertFalse(BrowserMediaDetector.isDirectMediaStreamUrl("blob:https://example.com/1234"))
        assertFalse(BrowserMediaDetector.isDirectMediaStreamUrl("about:blank"))
    }

    @Test
    fun `plain video source is playable in native player`() {
        val json =
            """{"hasVideo":true,"src":"https://example.com/bunny_360.mp4","hasMediaKeys":false,""" +
                """"paused":false,"muted":false,"currentTime":12.4,"duration":60.0}"""
        val media = BrowserMediaDetector.parseMediaStateJson(json, interceptedStreamUrl = null)

        assertTrue(media.hasVideo)
        assertTrue(media.isPlayableInNativePlayer)
        assertFalse(media.isProtected)
        assertEquals("https://example.com/bunny_360.mp4", media.directUrl)
        assertFalse(media.paused)
        assertEquals(12.4, media.currentTimeSec, 0.01)
    }

    @Test
    fun `blob video falls back to intercepted HLS manifest when not DRM protected`() {
        val json =
            """{"hasVideo":true,"src":"blob:https://site.test/abc","hasMediaKeys":false,""" +
                """"paused":false,"muted":true,"currentTime":5.0,"duration":120.0}"""
        val media =
            BrowserMediaDetector.parseMediaStateJson(
                json,
                interceptedStreamUrl = "https://cdn.site.test/stream/index.m3u8",
            )

        assertTrue(media.isPlayableInNativePlayer)
        assertFalse(media.isProtected)
        assertEquals("https://cdn.site.test/stream/index.m3u8", media.directUrl)
    }

    @Test
    fun `DRM protected video is flagged as protected and never sent to native player`() {
        val json =
            """{"hasVideo":true,"src":"blob:https://drm.test/xyz","hasMediaKeys":true,""" +
                """"paused":false,"muted":false,"currentTime":3.0,"duration":90.0}"""
        val media =
            BrowserMediaDetector.parseMediaStateJson(
                json,
                interceptedStreamUrl = "https://drm.test/angel-one/dash.mpd",
            )

        assertTrue(media.hasVideo)
        assertTrue(media.isProtected)
        assertFalse(media.isPlayableInNativePlayer)
        assertNull(media.directUrl)
    }

    @Test
    fun `evalFor produces pure JavaScript without javascript URI scheme`() {
        val play = BrowserMediaScript.evalFor(MediaCommand.Play)
        val pause = BrowserMediaScript.evalFor(MediaCommand.Pause)
        val skip = BrowserMediaScript.evalFor(MediaCommand.Skip(-10))
        val mute = BrowserMediaScript.evalFor(MediaCommand.ToggleMute)

        assertFalse(play.startsWith("javascript:"))
        assertTrue(play.contains("v.play()"))
        assertTrue(pause.contains("v.pause()"))
        assertTrue(skip.contains("-10"))
        assertTrue(mute.contains("v.muted=!v.muted"))
    }

    @Test
    fun `formatMediaTime handles seconds, minutes, hours, and invalid values`() {
        assertEquals("0:00", BrowserMediaDetector.formatMediaTime(Double.NaN))
        assertEquals("0:00", BrowserMediaDetector.formatMediaTime(-5.0))
        assertEquals("0:09", BrowserMediaDetector.formatMediaTime(9.4))
        assertEquals("2:05", BrowserMediaDetector.formatMediaTime(125.0))
        assertEquals("1:01:05", BrowserMediaDetector.formatMediaTime(3665.0))
    }

    @Test
    fun `master HLS manifest is not overwritten by a subsequent low-bitrate variant playlist`() {
        val json =
            """{"hasVideo":true,"src":"blob:https://site.test/abc","hasMediaKeys":false,""" +
                """"paused":false,"muted":false,"currentTime":1.0,"duration":60.0}"""
        val media =
            BrowserMediaDetector.parseMediaStateJson(
                json = json,
                interceptedStreamUrls =
                    listOf(
                        "https://cdn.site.test/video/master.m3u8?token=1",
                        "https://cdn.site.test/video/360p/index.m3u8?token=1",
                        "https://cdn.site.test/video/chunklist_b400000.m3u8?token=1",
                    ),
            )

        assertTrue(media.isPlayableInNativePlayer)
        assertEquals("https://cdn.site.test/video/master.m3u8?token=1", media.directUrl)
        assertEquals("HLS", media.sources.first().label)
    }

    @Test
    fun `multi-source progressive video defaults to highest quality instead of startup 720p source`() {
        val json =
            """{"hasVideo":true,"src":"https://cdn.site.test/clip/720P.mp4?token=abc",""" +
                """"sources":[""" +
                """{"url":"https://cdn.site.test/clip/720P.mp4?token=abc","label":"720P"},""" +
                """{"url":"https://cdn.site.test/clip/1080P.mp4?token=abc","label":"1080P"},""" +
                """{"url":"https://cdn.site.test/clip/2160P.mp4?token=abc","label":"2160"}""" +
                """],"hasMediaKeys":false,"paused":false,"muted":false,"currentTime":0.0,"duration":120.0}"""

        val media = BrowserMediaDetector.parseMediaStateJson(json, interceptedStreamUrls = emptyList())

        assertEquals("https://cdn.site.test/clip/2160P.mp4?token=abc", media.directUrl)
        assertEquals(listOf("4K", "1080p", "720p"), media.sources.map { it.label })
    }

    @Test
    fun `intercepted higher-resolution mp4 overrides initial lower-resolution video src`() {
        val json =
            """{"hasVideo":true,"src":"https://cdn.site.test/v/720P.mp4","hasMediaKeys":false,""" +
                """"paused":false,"muted":false,"currentTime":2.0,"duration":90.0}"""
        val media =
            BrowserMediaDetector.parseMediaStateJson(
                json = json,
                interceptedStreamUrls =
                    listOf(
                        "https://cdn.site.test/v/720P.mp4",
                        "https://cdn.site.test/v/4K.mp4",
                    ),
            )

        assertEquals("https://cdn.site.test/v/4K.mp4", media.directUrl)
        assertEquals(listOf("4K", "720p"), media.sources.map { it.label })
    }

    @Test
    fun `pauseAllScript pauses all media elements cleanly`() {
        val script = BrowserMediaScript.pauseAllScript()
        assertFalse(script.startsWith("javascript:"))
        assertTrue(script.contains("video,audio"))
        assertTrue(script.contains("m.pause()"))
    }

    @Test
    fun `observerScript reads DelightVR quality attribute and ranks 4K 2048P stream as 4K`() {
        val observer = BrowserMediaScript.observerScript("__tucaMedia")
        assertTrue(observer.contains("getAttribute('quality')"))

        val json =
            """{"hasVideo":true,"src":"https://cdn.site.test/clip/720P.mp4",""" +
                """"sources":[""" +
                """{"url":"https://cdn.site.test/clip/720P.mp4","label":"720P"},""" +
                """{"url":"https://cdn.site.test/clip/1440P.mp4","label":"1440P"},""" +
                """{"url":"https://cdn.site.test/clip/2048P.mp4","label":"4K"}""" +
                """],"hasMediaKeys":false,"paused":false,"muted":false,"currentTime":0.0,"duration":120.0}"""
        val media = BrowserMediaDetector.parseMediaStateJson(json, interceptedStreamUrls = emptyList())

        assertEquals("https://cdn.site.test/clip/2048P.mp4", media.directUrl)
        assertEquals(listOf("4K", "1440p", "720p"), media.sources.map { it.label })
    }
}
