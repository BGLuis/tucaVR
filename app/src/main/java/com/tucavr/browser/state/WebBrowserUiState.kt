package com.tucavr.browser.state

import com.tucavr.browser.data.BrowserBookmark
import com.tucavr.browser.domain.BrowserSearchEngine
import com.tucavr.browser.engine.DetectedPageMedia

/**
 * UI state for the 2D web browser in VR.
 */
data class WebBrowserUiState(
    val url: String = "about:blank",
    val isLoading: Boolean = false,
    val loadingProgress: Int = 0,
    val pageTitle: String = "",
    val canGoBack: Boolean = false,
    val canGoForward: Boolean = false,
    val isBookmarked: Boolean = false,
    val isCurvedGeometry: Boolean = false,
    val isFullScreen: Boolean = false,
    val errorMessage: String? = null,
    val bookmarks: List<BrowserBookmark> = emptyList(),
    val showEditBookmarkModal: Boolean = false,
    val editingBookmark: BrowserBookmark? = null,
    val pageMedia: DetectedPageMedia = DetectedPageMedia(),
    val searchEngine: BrowserSearchEngine = BrowserSearchEngine.DEFAULT,
) {
    fun isLoadingUrl(target: String): Boolean = isLoading && url.trimEnd('/') == target.trimEnd('/')
}
