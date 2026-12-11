package com.tucavr.browser.engine

import org.json.JSONObject
import java.util.Locale

/**
 * Snapshot of the active HTML5 `<video>` and detected direct media URL on the current page.
 * Feeds both the in-browser media controls (#118) and "Open in Player" (#115).
 */
data class DetectedPageMedia(
    val hasVideo: Boolean = false,
    val directUrl: String? = null,
    val isProtected: Boolean = false,
    val paused: Boolean = true,
    val muted: Boolean = false,
    val currentTimeSec: Double = 0.0,
    val durationSec: Double = 0.0,
) {
    val isPlayableInNativePlayer: Boolean
        get() = directUrl != null && !isProtected

    val shouldShowMediaBar: Boolean
        get() = hasVideo || directUrl != null
}

/**
 * Pure detection and formatting helpers for browser media playback (#115, #118).
 */
object BrowserMediaDetector {
    private val DIRECT_MEDIA_EXTENSIONS =
        setOf("mp4", "m3u8", "mpd", "webm", "mkv", "mov", "m4v", "ogv")

    private val IGNORED_SEGMENT_EXTENSIONS =
        setOf("ts", "m4s", "m4a", "cmfv", "cmfa", "vtt", "srt", "png", "jpg", "jpeg", "webp", "gif", "js", "css", "json")

    fun isDirectMediaStreamUrl(url: String?): Boolean {
        val trimmed = url?.trim() ?: return false
        if (!trimmed.startsWith("http://", ignoreCase = true) &&
            !trimmed.startsWith("https://", ignoreCase = true)
        ) {
            return false
        }
        val withoutFragment = trimmed.substringBefore('#')
        val path = withoutFragment.substringBefore('?').lowercase(Locale.US)
        val lastSegment = path.substringAfterLast('/')
        val ext = lastSegment.substringAfterLast('.', missingDelimiterValue = "")
        if (ext in IGNORED_SEGMENT_EXTENSIONS) return false
        if (ext in DIRECT_MEDIA_EXTENSIONS) return true

        val query = withoutFragment.substringAfter('?', missingDelimiterValue = "").lowercase(Locale.US)
        return query.contains(".m3u8") || query.contains(".mpd") || query.contains("format=mp4")
    }

    fun isHttpUrl(url: String?): Boolean {
        val trimmed = url?.trim() ?: return false
        return trimmed.startsWith("http://", ignoreCase = true) ||
            trimmed.startsWith("https://", ignoreCase = true)
    }

    fun pickBestMediaUrl(
        domSrc: String?,
        interceptedStreamUrl: String?,
        hasMediaKeys: Boolean,
    ): String? {
        if (hasMediaKeys) return null
        val trimmedDom = domSrc?.trim().orEmpty()
        if (isHttpUrl(trimmedDom)) return trimmedDom
        if (isDirectMediaStreamUrl(interceptedStreamUrl)) return interceptedStreamUrl?.trim()
        return null
    }

    fun parseMediaStateJson(
        json: String,
        interceptedStreamUrl: String?,
    ): DetectedPageMedia =
        try {
            val obj = JSONObject(json)
            val hasVideo = obj.optBoolean("hasVideo", false)
            val domSrc = obj.optString("src", "").takeIf { it.isNotBlank() }
            val hasMediaKeys = obj.optBoolean("hasMediaKeys", false)
            val directUrl = pickBestMediaUrl(domSrc, interceptedStreamUrl, hasMediaKeys)
            val isBlobOnly = hasVideo && domSrc?.startsWith("blob:", ignoreCase = true) == true && directUrl == null
            val isProtected = hasVideo && (hasMediaKeys || isBlobOnly)
            val currentTime = obj.optDouble("currentTime", 0.0).takeIf { it.isFinite() && it >= 0.0 } ?: 0.0
            val duration = obj.optDouble("duration", 0.0).takeIf { it.isFinite() && it >= 0.0 } ?: 0.0
            DetectedPageMedia(
                hasVideo = hasVideo,
                directUrl = directUrl,
                isProtected = isProtected,
                paused = obj.optBoolean("paused", true),
                muted = obj.optBoolean("muted", false),
                currentTimeSec = currentTime,
                durationSec = duration,
            )
        } catch (_: Exception) {
            DetectedPageMedia(directUrl = interceptedStreamUrl.takeIf { isDirectMediaStreamUrl(it) })
        }

    fun formatMediaTime(seconds: Double): String {
        if (!seconds.isFinite() || seconds <= 0.0) return "0:00"
        val total = seconds.toLong()
        val hrs = total / 3600
        val mins = (total % 3600) / 60
        val secs = total % 60
        return if (hrs > 0) {
            String.format(Locale.US, "%d:%02d:%02d", hrs, mins, secs)
        } else {
            String.format(Locale.US, "%d:%02d", mins, secs)
        }
    }
}
