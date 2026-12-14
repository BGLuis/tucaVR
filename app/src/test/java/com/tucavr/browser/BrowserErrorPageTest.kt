package com.tucavr.browser

import android.webkit.WebViewClient
import com.tucavr.browser.engine.BrowserErrorKind
import com.tucavr.browser.engine.BrowserErrorPage
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class BrowserErrorPageTest {
    @Test
    fun `typo in the domain is reported as unknown host`() {
        val kind = BrowserErrorPage.kindOfWebViewError(WebViewClient.ERROR_HOST_LOOKUP)
        assertEquals(BrowserErrorKind.UNKNOWN_HOST, kind)
    }

    @Test
    fun `network failures map to their own messages`() {
        assertEquals(BrowserErrorKind.TIMEOUT, BrowserErrorPage.kindOfWebViewError(WebViewClient.ERROR_TIMEOUT))
        assertEquals(
            BrowserErrorKind.CONNECTION_REFUSED,
            BrowserErrorPage.kindOfWebViewError(WebViewClient.ERROR_CONNECT),
        )
    }

    @Test
    fun `any security error is shown as a blocked connection even with an unknown code`() {
        val kind = BrowserErrorPage.kindOfWebViewError(9999, isSslError = true)
        assertEquals(BrowserErrorKind.CERTIFICATE, kind)
    }

    @Test
    fun `unmapped errors fall back to the generic message`() {
        val kind = BrowserErrorPage.kindOfWebViewError(9999)
        assertEquals(BrowserErrorKind.GENERIC, kind)
    }

    @Test
    fun `failed url is escaped so a hostile address cannot inject markup`() {
        val html =
            BrowserErrorPage.html(
                failedUrl = "https://evil.test/\"><script>alert(1)</script>",
                title = "T",
                description = "D",
                urlLabel = "U",
                retryLabel = "R",
            )

        assertFalse(html.contains("<script>"))
        assertTrue(html.contains("&lt;script&gt;"))
        assertTrue(html.contains("href=\"https://evil.test/&quot;&gt;"))
    }

    @Test
    fun `retry link only exists for http and https addresses`() {
        fun retryLinkFor(url: String?) = BrowserErrorPage.html(url, "T", "D", "U", "Retry").contains("class=\"retry\"")

        assertTrue(retryLinkFor("https://googlre.com/"))
        assertTrue(retryLinkFor("http://googlre.com/"))
        assertFalse(retryLinkFor("javascript:alert(1)"))
        assertFalse(retryLinkFor("about:neterror"))
        assertFalse(retryLinkFor(null))
    }
}
