package com.tucavr.subtitles

/**
 * Horizontal text alignment derived from ASS numpad alignment codes (1..9).
 */
enum class SubtitleHorizontalAlign {
    LEFT,
    CENTER,
    RIGHT,
}

/**
 * Decoded style span matching `AssSpanFfi` from `native/include/subtitle_layout.h`.
 *
 * `byteOffset` and `byteLength` are UTF-8 byte offsets into the cue string (as
 * produced by Rust `bridge::get_active_ass_info`) and must be converted to UTF-16
 * indices via [utf8ByteRangeToUtf16] before applying Android `Spannable` spans.
 */
data class SubtitleSpanStyle(
    val byteOffset: Int,
    val byteLength: Int,
    val argbColor: Int,
    val bold: Boolean,
    val italic: Boolean,
    val fontSize: Float,
)

/** Number of 32-bit integers packed per `AssSpanFfi` across JNI. */
const val PACKED_ASS_SPAN_STRIDE: Int = 5

const val SPAN_FLAG_BOLD: Int = 1 shl 0
const val SPAN_FLAG_ITALIC: Int = 1 shl 1

/**
 * Unpacks the flat `IntArray` sent from C++ (`vr_player_app_vulkan.cpp`) into
 * structured [SubtitleSpanStyle] entries.
 *
 * Layout per span (stride = [PACKED_ASS_SPAN_STRIDE]):
 * `[0]` byteOffset, `[1]` byteLength, `[2]` ARGB color, `[3]` bold/italic flags,
 * `[4]` IEEE-754 float bits of `font_size`.
 */
fun parsePackedAssSpans(packed: IntArray?): List<SubtitleSpanStyle> {
    if (packed == null || packed.size < PACKED_ASS_SPAN_STRIDE) {
        return emptyList()
    }
    val count = packed.size / PACKED_ASS_SPAN_STRIDE
    val result = ArrayList<SubtitleSpanStyle>(count)
    for (i in 0 until count) {
        val base = i * PACKED_ASS_SPAN_STRIDE
        val offset = packed[base]
        val length = packed[base + 1]
        if (offset < 0 || length <= 0) continue
        val argb = packed[base + 2]
        val flags = packed[base + 3]
        val fontSize = Float.fromBits(packed[base + 4])
        result.add(
            SubtitleSpanStyle(
                byteOffset = offset,
                byteLength = length,
                argbColor = argb,
                bold = (flags and SPAN_FLAG_BOLD) != 0,
                italic = (flags and SPAN_FLAG_ITALIC) != 0,
                fontSize = if (fontSize.isFinite() && fontSize > 0f) fontSize else 0f,
            ),
        )
    }
    return result
}

/**
 * Maps a UTF-8 byte range `[byteOffset, byteOffset + byteLength)` to a UTF-16
 * `[start, endExclusive)` index pair in [text].
 *
 * Returns `null` if the range is empty or lies entirely past the end of [text].
 */
fun utf8ByteRangeToUtf16(
    text: String,
    byteOffset: Int,
    byteLength: Int,
): IntRange? {
    if (text.isEmpty() || byteOffset < 0 || byteLength <= 0) {
        return null
    }
    val targetEnd = byteOffset.toLong() + byteLength.toLong()
    var utf8Pos = 0L
    var utf16Start = -1
    var utf16End = text.length
    var i = 0
    while (i < text.length) {
        if (utf16Start < 0 && utf8Pos >= byteOffset.toLong()) {
            utf16Start = i
        }
        val cp = text.codePointAt(i)
        val charCount = Character.charCount(cp)
        val byteLen =
            when {
                cp <= 0x7F -> 1L
                cp <= 0x7FF -> 2L
                cp <= 0xFFFF -> 3L
                else -> 4L
            }
        val nextUtf8 = utf8Pos + byteLen
        if (utf16Start >= 0 && nextUtf8 >= targetEnd) {
            utf16End = i + charCount
            break
        }
        utf8Pos = nextUtf8
        i += charCount
    }
    if (utf16Start < 0 || utf16Start >= utf16End) {
        return null
    }
    return utf16Start until utf16End.coerceAtMost(text.length)
}

/** `PlayResY` that ASS renderers assume when a script does not declare one. */
const val ASS_DEFAULT_PLAY_RES_Y: Float = 288f

/**
 * Height, in raster pixels, of the frame the subtitle canvas is laid out against. The native side
 * maps 1920 canvas pixels to the width of a 16:9 screen (`kTextSubtitleReferenceWidthPx` in
 * `native/include/subtitle_layout.h`), so 1080 pixels span its height.
 */
const val SUBTITLE_REFERENCE_FRAME_HEIGHT_PX: Float = 1080f

/**
 * Size of an ASS span relative to [baseFontSizePx]. ASS `Fontsize` is expressed in script
 * resolution units, so it is scaled from the script's `PlayResY` to the reference frame height
 * first; otherwise the same on-screen size would differ between scripts authored at 288 and 1080.
 */
fun assFontSizeRatio(
    fontSize: Float,
    playResY: Float,
    baseFontSizePx: Float,
): Float {
    val scriptHeight = if (playResY.isFinite() && playResY > 0f) playResY else ASS_DEFAULT_PLAY_RES_Y
    return fontSize * (SUBTITLE_REFERENCE_FRAME_HEIGHT_PX / scriptHeight) / baseFontSizePx
}

/**
 * Converts ASS numpad alignment (1..9) into horizontal text alignment.
 */
fun horizontalAlignmentForAss(alignment: Int): SubtitleHorizontalAlign =
    when (alignment) {
        1, 4, 7 -> SubtitleHorizontalAlign.LEFT
        3, 6, 9 -> SubtitleHorizontalAlign.RIGHT
        else -> SubtitleHorizontalAlign.CENTER
    }

/**
 * Computes clamped, even canvas pixel dimensions around measured text bounds.
 */
fun computeSubtitleCanvasSize(
    textWidthPx: Float,
    textHeightPx: Float,
    maxWidthPx: Int,
    maxHeightPx: Int,
    padXPx: Int,
    padYPx: Int,
): Pair<Int, Int> {
    val rawW = kotlin.math.ceil(textWidthPx.coerceAtLeast(1f)).toInt() + padXPx * 2
    val rawH = kotlin.math.ceil(textHeightPx.coerceAtLeast(1f)).toInt() + padYPx * 2
    val clampedW = rawW.coerceIn(2, maxWidthPx)
    val clampedH = rawH.coerceIn(2, maxHeightPx)
    val evenW = if (clampedW % 2 == 0) clampedW else (clampedW + 1).coerceAtMost(maxWidthPx)
    val evenH = if (clampedH % 2 == 0) clampedH else (clampedH + 1).coerceAtMost(maxHeightPx)
    return evenW to evenH
}

/**
 * Converts premultiplied RGBA8888 pixels (as copied from Android `Bitmap.Config.ARGB_8888`)
 * to straight alpha in place so Vulkan's `SRC_ALPHA / ONE_MINUS_SRC_ALPHA` UI pipeline does
 * not double-darken semi-transparent antialiased glyph edges.
 */
fun unpremultiplyRgbaInPlace(rgba: ByteArray) {
    var i = 0
    val limit = rgba.size - 3
    while (i < limit) {
        val a = rgba[i + 3].toInt() and 0xFF
        if (a in 1..254) {
            val r = rgba[i].toInt() and 0xFF
            val g = rgba[i + 1].toInt() and 0xFF
            val b = rgba[i + 2].toInt() and 0xFF
            rgba[i] = ((r * 255 + (a shr 1)) / a).coerceAtMost(255).toByte()
            rgba[i + 1] = ((g * 255 + (a shr 1)) / a).coerceAtMost(255).toByte()
            rgba[i + 2] = ((b * 255 + (a shr 1)) / a).coerceAtMost(255).toByte()
        }
        i += 4
    }
}
