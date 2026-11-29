package com.tucavr.subtitles

import android.graphics.Bitmap
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.Typeface
import android.text.Layout
import android.text.Spannable
import android.text.SpannableStringBuilder
import android.text.StaticLayout
import android.text.TextPaint
import android.text.style.ForegroundColorSpan
import android.text.style.RelativeSizeSpan
import android.text.style.StyleSpan
import java.nio.ByteBuffer
import java.util.concurrent.ExecutorService
import java.util.concurrent.Executors
import java.util.concurrent.atomic.AtomicLong
import kotlin.math.max

/**
 * Off-thread Android `Canvas` + `StaticLayout` rasterizer for SRT, WebVTT, and
 * ASS/SSA subtitles.
 *
 * Uses the system's Skia/HarfBuzz text stack so Portuguese accents, CJK, RTL,
 * emojis, kerning, word wrap, and ASS bold/italic/color spans render cleanly on
 * Quest 3 without native font dependencies. Runs on a single worker thread and
 * skips stale sequence numbers so rapid seeks never pile up work.
 */
class SubtitleCanvasRasterizer(
    private val onBitmapReady: (seq: Long, rgba: ByteArray, width: Int, height: Int) -> Unit,
) {
    private val latestSeq = AtomicLong(0L)
    private val executor: ExecutorService =
        Executors.newSingleThreadExecutor { runnable ->
            Thread(runnable, "vrplayer-sub-raster").apply { isDaemon = true }
        }

    fun requestRasterize(
        seq: Long,
        text: String,
        alignment: Int,
        playResY: Float,
        packedSpans: IntArray?,
    ) {
        latestSeq.set(seq)
        if (text.isBlank()) return
        val spansCopy = packedSpans?.copyOf()
        executor.execute {
            if (latestSeq.get() != seq) return@execute
            val rendered = rasterize(text, alignment, playResY, parsePackedAssSpans(spansCopy)) ?: return@execute
            if (latestSeq.get() != seq) return@execute
            onBitmapReady(seq, rendered.rgba, rendered.width, rendered.height)
        }
    }

    fun shutdown() {
        latestSeq.incrementAndGet()
        executor.shutdownNow()
    }

    private data class RasterResult(
        val rgba: ByteArray,
        val width: Int,
        val height: Int,
    )

    private fun rasterize(
        text: String,
        alignment: Int,
        playResY: Float,
        spans: List<SubtitleSpanStyle>,
    ): RasterResult? {
        val align =
            when (horizontalAlignmentForAss(alignment)) {
                SubtitleHorizontalAlign.LEFT -> Layout.Alignment.ALIGN_NORMAL
                SubtitleHorizontalAlign.RIGHT -> Layout.Alignment.ALIGN_OPPOSITE
                SubtitleHorizontalAlign.CENTER -> Layout.Alignment.ALIGN_CENTER
            }

        val fillText = buildSpannable(text, spans, playResY, includeColor = true)
        val strokeText = buildSpannable(text, spans, playResY, includeColor = false)

        val strokePaint =
            TextPaint(Paint.ANTI_ALIAS_FLAG or Paint.SUBPIXEL_TEXT_FLAG).apply {
                textSize = BASE_FONT_SIZE_PX
                typeface = SUBTITLE_TYPEFACE
                style = Paint.Style.STROKE
                strokeWidth = OUTLINE_STROKE_WIDTH_PX
                strokeJoin = Paint.Join.ROUND
                strokeCap = Paint.Cap.ROUND
                color = OUTLINE_COLOR
                setShadowLayer(SHADOW_RADIUS_PX, 0f, SHADOW_OFFSET_Y_PX, SHADOW_COLOR)
            }

        val fillPaint =
            TextPaint(Paint.ANTI_ALIAS_FLAG or Paint.SUBPIXEL_TEXT_FLAG).apply {
                textSize = BASE_FONT_SIZE_PX
                typeface = SUBTITLE_TYPEFACE
                style = Paint.Style.FILL
                color = Color.WHITE
            }

        val measureLayout = buildLayout(fillText, fillPaint, MAX_TEXT_WIDTH_PX, align)
        var maxLineWidth = 0f
        for (line in 0 until measureLayout.lineCount) {
            maxLineWidth = max(maxLineWidth, measureLayout.getLineWidth(line))
        }
        val tightTextWidth = kotlin.math.ceil(maxLineWidth.coerceAtLeast(1f)).toInt().coerceAtMost(MAX_TEXT_WIDTH_PX)
        val strokeLayout = buildLayout(strokeText, strokePaint, tightTextWidth, align)
        val fillLayout = buildLayout(fillText, fillPaint, tightTextWidth, align)

        val (canvasW, canvasH) =
            computeSubtitleCanvasSize(
                textWidthPx = tightTextWidth.toFloat(),
                textHeightPx = fillLayout.height.toFloat(),
                maxWidthPx = MAX_CANVAS_WIDTH_PX,
                maxHeightPx = MAX_CANVAS_HEIGHT_PX,
                padXPx = CANVAS_PAD_X_PX,
                padYPx = CANVAS_PAD_Y_PX,
            )

        val bitmap = Bitmap.createBitmap(canvasW, canvasH, Bitmap.Config.ARGB_8888)
        return try {
            bitmap.eraseColor(Color.TRANSPARENT)
            val canvas = Canvas(bitmap)
            canvas.save()
            val drawX = (canvasW - tightTextWidth) * 0.5f
            val drawY = CANVAS_PAD_Y_PX.toFloat()
            canvas.translate(drawX, drawY)
            strokeLayout.draw(canvas)
            fillLayout.draw(canvas)
            canvas.restore()

            val rgba = ByteArray(bitmap.byteCount)
            bitmap.copyPixelsToBuffer(ByteBuffer.wrap(rgba))
            unpremultiplyRgbaInPlace(rgba)
            RasterResult(rgba = rgba, width = canvasW, height = canvasH)
        } finally {
            bitmap.recycle()
        }
    }

    private fun buildLayout(
        source: CharSequence,
        paint: TextPaint,
        widthPx: Int,
        alignment: Layout.Alignment,
    ): StaticLayout =
        StaticLayout.Builder.obtain(source, 0, source.length, paint, widthPx.coerceAtLeast(1))
            .setAlignment(alignment)
            .setLineSpacing(0f, LINE_SPACING_MULT)
            .setIncludePad(true)
            .build()

    private fun buildSpannable(
        text: String,
        spans: List<SubtitleSpanStyle>,
        playResY: Float,
        includeColor: Boolean,
    ): CharSequence {
        if (spans.isEmpty()) return text
        val builder = SpannableStringBuilder(text)
        for (span in spans) {
            val range = utf8ByteRangeToUtf16(text, span.byteOffset, span.byteLength) ?: continue
            val start = range.first
            val end = range.last + 1
            if (includeColor) {
                builder.setSpan(
                    ForegroundColorSpan(span.argbColor),
                    start,
                    end,
                    Spannable.SPAN_EXCLUSIVE_EXCLUSIVE,
                )
            }
            val styleBits =
                when {
                    span.bold && span.italic -> Typeface.BOLD_ITALIC
                    span.bold -> Typeface.BOLD
                    span.italic -> Typeface.ITALIC
                    else -> Typeface.NORMAL
                }
            if (styleBits != Typeface.NORMAL) {
                builder.setSpan(
                    StyleSpan(styleBits),
                    start,
                    end,
                    Spannable.SPAN_EXCLUSIVE_EXCLUSIVE,
                )
            }
            if (span.fontSize > 0f) {
                val ratio = assFontSizeRatio(span.fontSize, playResY, BASE_FONT_SIZE_PX).coerceIn(0.6f, 1.8f)
                if (kotlin.math.abs(ratio - 1f) > 0.05f) {
                    builder.setSpan(
                        RelativeSizeSpan(ratio),
                        start,
                        end,
                        Spannable.SPAN_EXCLUSIVE_EXCLUSIVE,
                    )
                }
            }
        }
        return builder
    }

    companion object {
        private val SUBTITLE_TYPEFACE: Typeface = Typeface.create("sans-serif-medium", Typeface.NORMAL)
        private const val BASE_FONT_SIZE_PX = 58f
        private const val OUTLINE_STROKE_WIDTH_PX = 7.5f
        private const val SHADOW_RADIUS_PX = 5f
        private const val SHADOW_OFFSET_Y_PX = 3f
        private const val LINE_SPACING_MULT = 1.12f
        private const val OUTLINE_COLOR = 0xE6000000.toInt()
        private const val SHADOW_COLOR = 0xCC000000.toInt()
        private const val MAX_TEXT_WIDTH_PX = 1536
        private const val CANVAS_PAD_X_PX = 24
        private const val CANVAS_PAD_Y_PX = 20
        private const val MAX_CANVAS_WIDTH_PX = MAX_TEXT_WIDTH_PX + CANVAS_PAD_X_PX * 2
        private const val MAX_CANVAS_HEIGHT_PX = 640
    }
}
