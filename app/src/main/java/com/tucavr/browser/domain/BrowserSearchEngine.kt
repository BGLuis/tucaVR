package com.tucavr.browser.domain

import android.content.Context
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import java.net.URLEncoder

/**
 * Configurable search engines used by the in-app VR browser when the user submits non-URL text
 * in the address bar. Add new entries here to expose additional engines across Settings and the
 * browser UI.
 */
enum class BrowserSearchEngine(
    val id: String,
    val displayName: String,
    private val searchUrlPrefix: String,
) {
    GOOGLE("google", "Google", "https://www.google.com/search?q="),
    DUCKDUCKGO("duckduckgo", "DuckDuckGo", "https://duckduckgo.com/?q="),
    BING("bing", "Bing", "https://www.bing.com/search?q="),
    BRAVE("brave", "Brave", "https://search.brave.com/search?q="),
    ;

    fun buildSearchUrl(query: String): String {
        val encoded = URLEncoder.encode(query.trim(), Charsets.UTF_8.name()).replace("+", "%20")
        return "$searchUrlPrefix$encoded"
    }

    companion object {
        val DEFAULT: BrowserSearchEngine = GOOGLE

        fun fromId(id: String?): BrowserSearchEngine = entries.firstOrNull { it.id.equals(id, ignoreCase = true) } ?: DEFAULT
    }
}

/**
 * Pure omnibox resolver that distinguishes direct URLs / hostnames / local IPs from free-text
 * search queries and formats search queries using the active [BrowserSearchEngine].
 */
object BrowserAddressResolver {
    private val SCHEME_REGEX = Regex("""^[a-zA-Z][a-zA-Z0-9+.-]*://""")
    private val IPV4_HOST_REGEX = Regex("""^(\d{1,3})\.(\d{1,3})\.(\d{1,3})\.(\d{1,3})(:\d{1,5})?(/.*)?$""")
    private val LOCALHOST_REGEX = Regex("""^localhost(:\d{1,5})?(/.*)?$""", RegexOption.IGNORE_CASE)
    private val DOMAIN_LABEL_REGEX = Regex("""^[a-zA-Z0-9]([a-zA-Z0-9-]{0,61}[a-zA-Z0-9])?$""")
    private val TLD_REGEX = Regex("""^[a-zA-Z]{2,24}$""")

    fun resolve(
        rawInput: String,
        searchEngine: BrowserSearchEngine = BrowserSearchEngine.DEFAULT,
    ): String {
        val trimmed = rawInput.trim()
        if (trimmed.isEmpty()) return ""
        if (trimmed.startsWith("about:", ignoreCase = true)) return trimmed

        // Any whitespace means a free-text query, never a URL.
        if (trimmed.any { it.isWhitespace() }) {
            return searchEngine.buildSearchUrl(trimmed)
        }

        if (trimmed.startsWith("http://", ignoreCase = true) ||
            trimmed.startsWith("https://", ignoreCase = true)
        ) {
            return trimmed
        }

        // Preserve other explicit schemes only if malformed schemes aren't treated as host:port.
        if (SCHEME_REGEX.containsMatchIn(trimmed)) {
            return trimmed
        }

        if (LOCALHOST_REGEX.matches(trimmed) || isIpv4Address(trimmed)) {
            return "http://$trimmed"
        }

        if (isLikelyDomainUrl(trimmed)) {
            return "https://$trimmed"
        }

        return searchEngine.buildSearchUrl(trimmed)
    }

    private fun isIpv4Address(input: String): Boolean {
        val match = IPV4_HOST_REGEX.matchEntire(input) ?: return false
        for (i in 1..4) {
            val octet = match.groupValues[i].toIntOrNull() ?: return false
            if (octet !in 0..255) return false
        }
        return true
    }

    private fun isLikelyDomainUrl(input: String): Boolean {
        val authority = input.substringBefore('/').substringBefore('?').substringBefore('#')
        if (authority.isEmpty() || authority.contains('@')) return false
        val hostPart = authority.substringBefore(':')
        val portPart = authority.substringAfter(':', missingDelimiterValue = "")
        if (portPart.isNotEmpty()) {
            val port = portPart.toIntOrNull() ?: return false
            if (port !in 1..65535) return false
        }

        if (!hostPart.contains('.')) return false
        if (hostPart.startsWith('.') || hostPart.endsWith('.')) return false

        val labels = hostPart.split('.')
        if (labels.size < 2) return false
        if (!TLD_REGEX.matches(labels.last())) return false
        return labels.all { DOMAIN_LABEL_REGEX.matches(it) }
    }
}

/**
 * SharedPreferences store for the active [BrowserSearchEngine].
 */
class BrowserSearchEngineStore(context: Context) {
    private val prefs =
        context.applicationContext.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)

    private val _searchEngine = MutableStateFlow(readStored())
    val searchEngine: StateFlow<BrowserSearchEngine> = _searchEngine.asStateFlow()

    fun getSearchEngine(): BrowserSearchEngine = _searchEngine.value

    fun setSearchEngine(engine: BrowserSearchEngine) {
        prefs.edit().putString(KEY_ENGINE_ID, engine.id).apply()
        _searchEngine.value = engine
    }

    private fun readStored(): BrowserSearchEngine =
        BrowserSearchEngine.fromId(prefs.getString(KEY_ENGINE_ID, BrowserSearchEngine.DEFAULT.id))

    companion object {
        private const val PREFS_NAME = "tucavr_browser_prefs"
        private const val KEY_ENGINE_ID = "search_engine_id"
    }
}
