package com.tucavr.subtitles

import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class SubtitleRasterMathTest {
    @Test
    fun `utf8ByteRangeToUtf16 maps ASCII, Portuguese accents, CJK, and 4-byte emoji accurately`() {
        // "Olá 日本語 🎵!"
        // 'O'(1) 'l'(1) 'á'(2) ' '(1) '日'(3) '本'(3) '語'(3) ' '(1) '🎵'(4, 2 UTF-16 chars) '!'(1)
        val text = "Olá 日本語 🎵!"

        // "á" is at UTF-8 bytes 2..4 -> UTF-16 index 2..3
        assertEquals(2 until 3, utf8ByteRangeToUtf16(text, 2, 2))
        assertEquals("á", text.substring(utf8ByteRangeToUtf16(text, 2, 2)!!))

        // "日本語" starts at byte 5, length 9 -> UTF-16 indices 4..7
        val cjkRange = utf8ByteRangeToUtf16(text, 5, 9)!!
        assertEquals("日本語", text.substring(cjkRange))

        // "🎵" starts at byte 15, length 4 -> UTF-16 surrogate pair 8..10
        val emojiRange = utf8ByteRangeToUtf16(text, 15, 4)!!
        assertEquals("🎵", text.substring(emojiRange))

        // Out-of-bounds or empty ranges return null safely
        assertNull(utf8ByteRangeToUtf16(text, 999, 2))
        assertNull(utf8ByteRangeToUtf16(text, 0, 0))
        assertNull(utf8ByteRangeToUtf16("", 0, 1))
    }

    @Test
    fun `parsePackedAssSpans decodes color, bold, italic, and IEEE float font size`() {
        val fontSize = 64.5f
        val packed =
            intArrayOf(
                0,
                5,
                0xFFFFCC00.toInt(),
                SPAN_FLAG_BOLD or SPAN_FLAG_ITALIC,
                fontSize.toRawBits(),
                5,
                4,
                0xFFFFFFFF.toInt(),
                0,
                0f.toRawBits(),
            )

        val spans = parsePackedAssSpans(packed)
        assertEquals(2, spans.size)
        assertEquals(0, spans[0].byteOffset)
        assertEquals(5, spans[0].byteLength)
        assertEquals(0xFFFFCC00.toInt(), spans[0].argbColor)
        assertTrue(spans[0].bold)
        assertTrue(spans[0].italic)
        assertEquals(64.5f, spans[0].fontSize, 0.001f)

        assertFalse(spans[1].bold)
        assertFalse(spans[1].italic)
        assertEquals(0f, spans[1].fontSize, 0.001f)
    }

    @Test
    fun `assFontSizeRatio scales ASS Fontsize from the script resolution`() {
        // The same on-screen height authored at two script resolutions renders at the same size.
        assertEquals(assFontSizeRatio(36f, 540f, 58f), assFontSizeRatio(72f, 1080f, 58f), 1e-4f)
        // 72 units on a 1080-line script are 72 px on the 1080 px reference frame.
        assertEquals(72f / 58f, assFontSizeRatio(72f, 1080f, 58f), 1e-4f)
        // Parser defaults (PlayResY 288, Fontsize 20) map to 75 px, as libass draws them on a 1080p frame.
        assertEquals(75f / 58f, assFontSizeRatio(20f, 288f, 58f), 1e-4f)
        // A missing or invalid PlayResY falls back to the ASS default of 288.
        assertEquals(assFontSizeRatio(20f, 288f, 58f), assFontSizeRatio(20f, 0f, 58f), 1e-4f)
        assertEquals(assFontSizeRatio(20f, 288f, 58f), assFontSizeRatio(20f, Float.NaN, 58f), 1e-4f)
    }

    @Test
    fun `unpremultiplyRgbaInPlace restores straight alpha without altering opaque or transparent pixels`() {
        // Pixel 0: transparent (0,0,0,0) -> unchanged
        // Pixel 1: opaque white (255,255,255,255) -> unchanged
        // Pixel 2: 50% alpha yellow premultiplied (128,128,0,128) -> straight (255,255,0,128)
        val rgba =
            byteArrayOf(
                0,
                0,
                0,
                0,
                0xFF.toByte(),
                0xFF.toByte(),
                0xFF.toByte(),
                0xFF.toByte(),
                128.toByte(),
                128.toByte(),
                0,
                128.toByte(),
            )
        unpremultiplyRgbaInPlace(rgba)
        assertArrayEquals(
            byteArrayOf(
                0,
                0,
                0,
                0,
                0xFF.toByte(),
                0xFF.toByte(),
                0xFF.toByte(),
                0xFF.toByte(),
                0xFF.toByte(),
                0xFF.toByte(),
                0,
                128.toByte(),
            ),
            rgba,
        )
    }

    @Test
    fun `horizontalAlignmentForAss maps numpad codes 1 through 9`() {
        for (a in listOf(1, 4, 7)) {
            assertEquals(SubtitleHorizontalAlign.LEFT, horizontalAlignmentForAss(a))
        }
        for (a in listOf(2, 5, 8, 0, 99)) {
            assertEquals(SubtitleHorizontalAlign.CENTER, horizontalAlignmentForAss(a))
        }
        for (a in listOf(3, 6, 9)) {
            assertEquals(SubtitleHorizontalAlign.RIGHT, horizontalAlignmentForAss(a))
        }
    }

    @Test
    fun `computeSubtitleCanvasSize clamps and rounds to even GPU-friendly dimensions`() {
        val (w, h) = computeSubtitleCanvasSize(501.2f, 69.3f, 1584, 640, 24, 20)
        assertEquals(0, w % 2)
        assertEquals(0, h % 2)
        assertEquals(550, w)
        assertEquals(110, h)

        val (clampedW, clampedH) = computeSubtitleCanvasSize(5000f, 2000f, 1584, 640, 24, 20)
        assertEquals(1584, clampedW)
        assertEquals(640, clampedH)
    }
}
