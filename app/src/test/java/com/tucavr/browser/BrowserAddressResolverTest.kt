package com.tucavr.browser

import com.tucavr.browser.domain.BrowserAddressResolver
import com.tucavr.browser.domain.BrowserSearchEngine
import org.junit.Assert.assertEquals
import org.junit.Test

class BrowserAddressResolverTest {
    @Test
    fun `explicit schemes and about pages are preserved`() {
        assertEquals("https://example.com/watch?v=1", BrowserAddressResolver.resolve("https://example.com/watch?v=1"))
        assertEquals("http://example.org", BrowserAddressResolver.resolve("http://example.org"))
        assertEquals("about:blank", BrowserAddressResolver.resolve("about:blank"))
    }

    @Test
    fun `bare domains and local network hosts resolve to direct URLs`() {
        assertEquals("https://example.com", BrowserAddressResolver.resolve("example.com"))
        assertEquals("https://sub.domain.co.uk/path?q=1", BrowserAddressResolver.resolve("sub.domain.co.uk/path?q=1"))
        assertEquals("https://x.com:8443/live", BrowserAddressResolver.resolve("x.com:8443/live"))
        assertEquals("http://localhost:8080/test", BrowserAddressResolver.resolve("localhost:8080/test"))
        assertEquals("http://192.168.1.50/movie.mp4", BrowserAddressResolver.resolve("192.168.1.50/movie.mp4"))
    }

    @Test
    fun `non-URL queries default to Google search with proper encoding`() {
        assertEquals(
            "https://www.google.com/search?q=vr%20180%20video",
            BrowserAddressResolver.resolve("vr 180 video"),
        )
        assertEquals(
            "https://www.google.com/search?q=youtube",
            BrowserAddressResolver.resolve("youtube"),
        )
        assertEquals(
            "https://www.google.com/search?q=v2.0",
            BrowserAddressResolver.resolve("v2.0"),
        )
        assertEquals(
            "https://www.google.com/search?q=v%C3%ADdeo%203D",
            BrowserAddressResolver.resolve("vídeo 3D"),
        )
    }

    @Test
    fun `configured search engine changes search destination and unknown id falls back to Google`() {
        assertEquals(
            "https://duckduckgo.com/?q=meta%20quest",
            BrowserAddressResolver.resolve("meta quest", BrowserSearchEngine.DUCKDUCKGO),
        )
        assertEquals(
            "https://www.bing.com/search?q=openxr",
            BrowserAddressResolver.resolve("openxr", BrowserSearchEngine.BING),
        )
        assertEquals(
            "https://search.brave.com/search?q=vulkan%20vr",
            BrowserAddressResolver.resolve("vulkan vr", BrowserSearchEngine.BRAVE),
        )
        assertEquals(BrowserSearchEngine.GOOGLE, BrowserSearchEngine.fromId("unknown-engine"))
        assertEquals(BrowserSearchEngine.DUCKDUCKGO, BrowserSearchEngine.fromId("duckduckgo"))
    }

    @Test
    fun `blank input returns empty string`() {
        assertEquals("", BrowserAddressResolver.resolve("   "))
    }
}
