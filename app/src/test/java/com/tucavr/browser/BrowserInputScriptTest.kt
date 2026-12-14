package com.tucavr.browser

import com.tucavr.browser.engine.BrowserInputScript
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class BrowserInputScriptTest {
    @Test
    fun `quoteJsString escapes quotes, backslashes, newlines, and preserves unicode`() {
        val quoted = BrowserInputScript.quoteJsString("vídeo \"3D\"\\ação\n")
        assertEquals("\"vídeo \\\"3D\\\"\\\\ação\\n\"", quoted)
    }

    @Test
    fun `diffEditScript returns null when text did not change`() {
        assertNull(BrowserInputScript.diffEditScript("tucavr", "tucavr"))
    }

    @Test
    fun `diffEditScript generates insertText when characters are appended`() {
        val script = BrowserInputScript.diffEditScript("tuca", "tucavr")
        assertTrue(script != null && script.contains("insertText") && script.contains("\"vr\""))
    }

    @Test
    fun `diffEditScript generates deleteBackward when characters are removed from the end`() {
        val script = BrowserInputScript.diffEditScript("tucavr", "tuca")
        assertTrue(script != null && script.contains("'delete'") && script.contains("2"))
    }

    @Test
    fun `diffEditScript generates replaceValue when text changes in the middle`() {
        val script = BrowserInputScript.diffEditScript("hello world", "hi world")
        assertTrue(script != null && script.contains("\"hi world\""))
    }

    @Test
    fun `focusBridgeScript references the provided JavascriptInterface name and reopens on click`() {
        val script = BrowserInputScript.focusBridgeScript("__tucaIme")
        assertTrue(script.contains("window.__tucaIme.onFocusChanged"))
        assertTrue(script.contains("addEventListener('click'"))
    }
}
