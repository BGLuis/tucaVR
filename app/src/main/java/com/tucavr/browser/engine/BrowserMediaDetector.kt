package com.tucavr.browser.engine

import org.json.JSONArray
import org.json.JSONObject
import java.util.Locale

/**
 * One candidate direct media URL detected on the page, with an inferred quality rank so the
 * browser can default to the highest quality stream instead of the lowest-bitrate startup variant.
 */
data class DetectedMediaSource(
    val url: String,
    val label: String? = null,
    val qualityRank: Int = 0,
    val isAdaptiveManifest: Boolean = false,
)

/**
 * Snapshot of the active HTML5 `<video>` and detected direct media URLs on the current page.
 * Feeds both the in-browser media controls (#118) and "Open in Player" (#115).
 */
data class DetectedPageMedia(
    val hasVideo: Boolean = false,
    val directUrl: String? = null,
    val sources: List<DetectedMediaSource> = emptyList(),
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
 * Pure detection, quality ranking, and formatting helpers for browser media playback (#115, #118).
 */
object BrowserMediaDetector {
    private val DIRECT_MEDIA_EXTENSIONS =
        setOf("mp4", "m3u8", "mpd", "webm", "mkv", "mov", "m4v", "ogv")

    private val ADAPTIVE_MANIFEST_EXTENSIONS = setOf("m3u8", "mpd")

    private val IGNORED_SEGMENT_EXTENSIONS =
        setOf("ts", "m4s", "m4a", "cmfv", "cmfa", "vtt", "srt", "png", "jpg", "jpeg", "webp", "gif", "js", "css", "json")

    private val P_RES_REGEX =
        Regex(
            """(?<![0-9])(4320|3840|3240|3160|3072|2880|2700|2160|2048|1920|""" +
                """1600|1440|1200|1080|960|900|720|540|480|360|240|144)p(?![a-z0-9])""",
            RegexOption.IGNORE_CASE,
        )
    private val K_RES_REGEX = Regex("""(?<![0-9a-z])([24568])k(?![a-z0-9])""", RegexOption.IGNORE_CASE)
    private val DIM_RES_REGEX = Regex("""(?<![0-9])(\d{3,4})x(\d{3,4})(?![0-9])""", RegexOption.IGNORE_CASE)
    private val VARIANT_HINT_REGEX =
        Regex(
            """(chunklist|variant|level_|subplaylist|low|med|mid|bitrate|_b\d{4,}|_\d{3,4}k)""",
            RegexOption.IGNORE_CASE,
        )
    private val MASTER_HINT_REGEX = Regex("""(master|manifest|playlist)""", RegexOption.IGNORE_CASE)

    fun isDirectMediaStreamUrl(url: String?): Boolean {
        val trimmed = url?.trim() ?: return false
        if (!isHttpUrl(trimmed)) return false
        val ext = extractPathExtension(trimmed)
        if (ext in IGNORED_SEGMENT_EXTENSIONS) return false
        if (ext in DIRECT_MEDIA_EXTENSIONS) return true

        val query = trimmed.substringBefore('#').substringAfter('?', missingDelimiterValue = "").lowercase(Locale.US)
        return query.contains(".m3u8") || query.contains(".mpd") || query.contains("format=mp4")
    }

    fun isAdaptiveManifestUrl(url: String?): Boolean {
        val trimmed = url?.trim() ?: return false
        if (!isHttpUrl(trimmed)) return false
        val ext = extractPathExtension(trimmed)
        if (ext in ADAPTIVE_MANIFEST_EXTENSIONS) return true
        val query = trimmed.substringBefore('#').substringAfter('?', missingDelimiterValue = "").lowercase(Locale.US)
        return query.contains(".m3u8") || query.contains(".mpd")
    }

    /**
     * Heuristic distinguishing an HLS/DASH master manifest from a single-quality variant playlist.
     * Web players fetch the master manifest first and immediately fetch a low-bitrate variant
     * playlist next; we must not let the variant overwrite the master manifest.
     */
    fun isLikelyMasterManifest(url: String): Boolean {
        if (!isAdaptiveManifestUrl(url)) return false
        val pathOnly = url.substringBefore('#').substringBefore('?').lowercase(Locale.US)
        if (pathOnly.endsWith(".mpd")) return true
        val hasResolutionInPath = extractResolutionFromText(pathOnly) > 0
        if (hasResolutionInPath || VARIANT_HINT_REGEX.containsMatchIn(pathOnly)) {
            return false
        }
        return true
    }

    fun isHttpUrl(url: String?): Boolean {
        val trimmed = url?.trim() ?: return false
        return trimmed.startsWith("http://", ignoreCase = true) ||
            trimmed.startsWith("https://", ignoreCase = true)
    }

    fun extractQualityRank(
        url: String,
        explicitLabel: String? = null,
    ): Int {
        val trimmedLabel = explicitLabel?.trim().orEmpty()
        val exactNumericLabel = trimmedLabel.toIntOrNull()
        if (exactNumericLabel != null && exactNumericLabel in 144..4320) {
            return exactNumericLabel
        }
        val fromLabel = extractResolutionFromText(trimmedLabel)
        if (fromLabel > 0) return fromLabel
        val pathOnly = url.substringBefore('#').substringBefore('?')
        val fromPath = extractResolutionFromText(pathOnly)
        if (fromPath > 0) return fromPath
        val query = url.substringBefore('#').substringAfter('?', missingDelimiterValue = "")
        return extractResolutionFromText(query)
    }

    fun formatQualityLabel(
        url: String,
        explicitLabel: String? = null,
        isAdaptiveManifest: Boolean = isAdaptiveManifestUrl(url),
    ): String? {
        val rank = extractQualityRank(url, explicitLabel)
        if (rank > 0) {
            return when (rank) {
                4320 -> "8K"
                3240, 3160, 3072 -> "6K"
                2880, 2700 -> "5K"
                2160 -> "4K"
                else -> "${rank}p"
            }
        }
        if (isAdaptiveManifest) {
            val lower = url.lowercase(Locale.US)
            return if (lower.contains(".mpd")) "DASH" else "HLS"
        }
        val clean = explicitLabel?.trim().orEmpty()
        if (clean.isNotEmpty() && clean.length <= 16 && !clean.startsWith("data-", ignoreCase = true)) {
            return clean
        }
        return null
    }

    /**
     * Merges DOM `<video>`/`<source>` candidates and intercepted network streams, deduplicates by
     * URL, and orders them so the best playable stream is first:
     * 1. Master adaptive manifests (`.mpd`, master `.m3u8`), preserving first-seen order.
     * 2. Progressive streams sorted descending by inferred resolution (`4K` > `1080p` > `720p`).
     * 3. Lower-priority variant `.m3u8` playlists sorted descending by resolution.
     */
    fun rankMediaSources(
        domSources: List<Pair<String, String?>>,
        interceptedStreamUrls: List<String>,
        hasMediaKeys: Boolean,
    ): List<DetectedMediaSource> {
        if (hasMediaKeys) return emptyList()

        val byUrl = LinkedHashMap<String, DetectedMediaSource>()

        fun addCandidate(
            rawUrl: String?,
            explicitLabel: String?,
            requireDirectExtension: Boolean,
        ) {
            val trimmed = rawUrl?.trim().orEmpty()
            if (!isHttpUrl(trimmed)) return
            if (requireDirectExtension && !isDirectMediaStreamUrl(trimmed)) return
            val adaptive = isAdaptiveManifestUrl(trimmed)
            val rank = extractQualityRank(trimmed, explicitLabel)
            val label = formatQualityLabel(trimmed, explicitLabel, adaptive)
            val existing = byUrl[trimmed]
            if (existing == null) {
                byUrl[trimmed] =
                    DetectedMediaSource(
                        url = trimmed,
                        label = label,
                        qualityRank = rank,
                        isAdaptiveManifest = adaptive,
                    )
            } else if (rank > existing.qualityRank || (existing.label == null && label != null)) {
                byUrl[trimmed] =
                    existing.copy(
                        label = if (rank >= existing.qualityRank) label ?: existing.label else existing.label,
                        qualityRank = maxOf(existing.qualityRank, rank),
                    )
            }
        }

        // Process intercepted URLs first so master manifests retain their first-seen order.
        for (url in interceptedStreamUrls) {
            addCandidate(url, explicitLabel = null, requireDirectExtension = true)
        }
        for ((url, label) in domSources) {
            addCandidate(url, explicitLabel = label, requireDirectExtension = false)
        }

        if (byUrl.isEmpty()) return emptyList()

        val indexed = byUrl.values.toList().withIndex()
        return indexed
            .sortedWith(
                compareByDescending<IndexedValue<DetectedMediaSource>> { item ->
                    val s = item.value
                    when {
                        s.isAdaptiveManifest && isLikelyMasterManifest(s.url) -> 3
                        !s.isAdaptiveManifest -> 2
                        else -> 1
                    }
                }.thenByDescending { item ->
                    val s = item.value
                    if (s.isAdaptiveManifest && isLikelyMasterManifest(s.url)) {
                        if (MASTER_HINT_REGEX.containsMatchIn(s.url.substringBefore('?'))) 1 else 0
                    } else {
                        s.qualityRank
                    }
                }.thenBy { item ->
                    // Preserve discovery order on ties (critical for HLS where master arrives first).
                    item.index
                },
            ).map { it.value }
    }

    fun pickBestMediaUrl(
        domSrc: String?,
        interceptedStreamUrl: String?,
        hasMediaKeys: Boolean,
    ): String? {
        val domList = if (!domSrc.isNullOrBlank()) listOf(domSrc to null) else emptyList()
        val interceptedList = if (!interceptedStreamUrl.isNullOrBlank()) listOf(interceptedStreamUrl) else emptyList()
        return rankMediaSources(domList, interceptedList, hasMediaKeys).firstOrNull()?.url
    }

    fun parseMediaStateJson(
        json: String,
        interceptedStreamUrl: String?,
    ): DetectedPageMedia =
        parseMediaStateJson(
            json = json,
            interceptedStreamUrls = listOfNotNull(interceptedStreamUrl),
        )

    fun parseMediaStateJson(
        json: String,
        interceptedStreamUrls: List<String>,
    ): DetectedPageMedia =
        try {
            val obj = JSONObject(json)
            val hasVideo = obj.optBoolean("hasVideo", false)
            val domSrc = obj.optString("src", "").takeIf { it.isNotBlank() }
            val hasMediaKeys = obj.optBoolean("hasMediaKeys", false)
            val domSources = mutableListOf<Pair<String, String?>>()
            val jsonSources: JSONArray? = obj.optJSONArray("sources")
            if (jsonSources != null) {
                for (i in 0 until jsonSources.length()) {
                    val item = jsonSources.optJSONObject(i) ?: continue
                    val u = item.optString("url", "").trim()
                    val label = item.optString("label", "").trim().takeIf { it.isNotEmpty() }
                    if (u.isNotEmpty()) {
                        domSources.add(u to label)
                    }
                }
            }
            if (!domSrc.isNullOrBlank()) {
                domSources.add(domSrc to null)
            }
            val rankedSources = rankMediaSources(domSources, interceptedStreamUrls, hasMediaKeys)
            val directUrl = rankedSources.firstOrNull()?.url
            val isBlobOnly = hasVideo && domSrc?.startsWith("blob:", ignoreCase = true) == true && directUrl == null
            val isProtected = hasVideo && (hasMediaKeys || isBlobOnly)
            val currentTime = obj.optDouble("currentTime", 0.0).takeIf { it.isFinite() && it >= 0.0 } ?: 0.0
            val duration = obj.optDouble("duration", 0.0).takeIf { it.isFinite() && it >= 0.0 } ?: 0.0
            DetectedPageMedia(
                hasVideo = hasVideo,
                directUrl = directUrl,
                sources = rankedSources,
                isProtected = isProtected,
                paused = obj.optBoolean("paused", true),
                muted = obj.optBoolean("muted", false),
                currentTimeSec = currentTime,
                durationSec = duration,
            )
        } catch (_: Exception) {
            val ranked = rankMediaSources(emptyList(), interceptedStreamUrls, hasMediaKeys = false)
            DetectedPageMedia(
                directUrl = ranked.firstOrNull()?.url,
                sources = ranked,
            )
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

    private fun extractPathExtension(url: String): String {
        val path = url.substringBefore('#').substringBefore('?').lowercase(Locale.US)
        val lastSegment = path.substringAfterLast('/')
        return lastSegment.substringAfterLast('.', missingDelimiterValue = "")
    }

    private fun extractResolutionFromText(text: String): Int {
        if (text.isBlank()) return 0
        var best = 0

        P_RES_REGEX.findAll(text).forEach { m ->
            val h = m.groupValues[1].toIntOrNull() ?: 0
            if (h > best) best = h
        }

        K_RES_REGEX.findAll(text).forEach { m ->
            val h =
                when (m.groupValues[1].toIntOrNull()) {
                    8 -> 4320
                    6 -> 3160
                    5 -> 2880
                    4 -> 2160
                    2 -> 1440
                    else -> 0
                }
            if (h > best) best = h
        }

        DIM_RES_REGEX.findAll(text).forEach { m ->
            val w = m.groupValues[1].toIntOrNull() ?: 0
            val h = m.groupValues[2].toIntOrNull() ?: 0
            if (w >= 320 && h in 144..4320) {
                val score = if (w >= h * 2) h else minOf(w, h)
                if (score > best) best = score
            }
        }

        if (best == 0) {
            val lower = text.lowercase(Locale.US)
            best =
                when {
                    Regex("""(?<![a-z])uhd(?![a-z])""").containsMatchIn(lower) -> 2160
                    Regex("""(?<![a-z])qhd(?![a-z])""").containsMatchIn(lower) -> 1440
                    Regex("""(?<![a-z])fhd(?![a-z])""").containsMatchIn(lower) -> 1080
                    Regex("""(?<![a-z])hd(?![a-z])""").containsMatchIn(lower) -> 1080
                    Regex("""(?<![a-z])sd(?![a-z])""").containsMatchIn(lower) -> 480
                    else -> 0
                }
        }

        return best
    }
}
