package com.tucavr.browser.viewmodel

import androidx.lifecycle.ViewModel
import androidx.lifecycle.viewModelScope
import com.tucavr.browser.controller.BrowserMediaController
import com.tucavr.browser.data.BrowserBookmark
import com.tucavr.browser.domain.BrowserAddressResolver
import com.tucavr.browser.domain.BrowserBookmarkManager
import com.tucavr.browser.domain.BrowserSearchEngine
import com.tucavr.browser.domain.BrowserSearchEngineStore
import com.tucavr.browser.engine.DetectedPageMedia
import com.tucavr.browser.state.MediaCommand
import com.tucavr.browser.state.WebBrowserEvent
import com.tucavr.browser.state.WebBrowserUiState
import com.tucavr.debug.VRLog
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.SharedFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.collectLatest
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.launch

/**
 * ViewModel for the web browser.
 * Holds UI state, observes cross-presentation media commands, and manages bookmarks.
 */
class WebBrowserViewModel(
    private val mediaController: BrowserMediaController,
    private val bookmarkManager: BrowserBookmarkManager,
    private val searchEngineStore: BrowserSearchEngineStore? = null,
) : ViewModel() {
    private val _uiState =
        MutableStateFlow(
            WebBrowserUiState(
                searchEngine = searchEngineStore?.getSearchEngine() ?: BrowserSearchEngine.DEFAULT,
            ),
        )
    val uiState: StateFlow<WebBrowserUiState> = _uiState.asStateFlow()

    val mediaCommands: SharedFlow<MediaCommand> = mediaController.commands

    init {
        observeBookmarks()
        observeSearchEngine()
    }

    private fun observeSearchEngine() {
        val store = searchEngineStore ?: return
        viewModelScope.launch {
            store.searchEngine.collectLatest { engine ->
                _uiState.update { current -> current.copy(searchEngine = engine) }
            }
        }
    }

    private fun observeBookmarks() {
        VRLog.w("[WEB-Browser] Observing bookmarks")
        viewModelScope.launch {
            bookmarkManager.bookmarks.collectLatest { list ->
                _uiState.update { current ->
                    current.copy(
                        bookmarks = list,
                        isBookmarked = checkIfBookmarked(current.url, list),
                    )
                }
            }
        }
    }

    fun handleEvent(event: WebBrowserEvent) {
        VRLog.i("[WEB-Browser] Handling event: $event")
        when (event) {
            is WebBrowserEvent.OnUrlSubmitted -> {
                val resolvedUrl = BrowserAddressResolver.resolve(event.url, _uiState.value.searchEngine)
                if (resolvedUrl.isNotEmpty()) {
                    _uiState.update { current ->
                        current.copy(
                            url = resolvedUrl,
                            errorMessage = null,
                            isBookmarked = checkIfBookmarked(resolvedUrl, current.bookmarks),
                            pageMedia = DetectedPageMedia(),
                        )
                    }
                }
            }
            is WebBrowserEvent.SelectSearchEngine -> {
                searchEngineStore?.setSearchEngine(event.engine)
                _uiState.update { current -> current.copy(searchEngine = event.engine) }
            }
            is WebBrowserEvent.GoBack -> { /* Handled by WebView */ }
            is WebBrowserEvent.GoForward -> { /* Handled by WebView */ }
            is WebBrowserEvent.Reload -> { /* Handled by WebView */ }
            is WebBrowserEvent.Stop -> {
                _uiState.update { it.copy(isLoading = false) }
            }
            is WebBrowserEvent.GoHome -> {
                _uiState.update { current ->
                    current.copy(
                        url = "about:blank",
                        errorMessage = null,
                        isBookmarked = false,
                        isFullScreen = false,
                        pageMedia = DetectedPageMedia(),
                    )
                }
            }
            is WebBrowserEvent.ToggleBookmark -> {
                val currentUrl = _uiState.value.url
                val pageTitle = _uiState.value.pageTitle
                if (currentUrl.isNotBlank() && currentUrl != "about:blank") {
                    bookmarkManager.toggleBookmark(currentUrl, pageTitle) { isBookmarked, _ ->
                        _uiState.update { it.copy(isBookmarked = isBookmarked) }
                    }
                }
            }
            is WebBrowserEvent.ToggleGeometry -> {
                _uiState.update { it.copy(isCurvedGeometry = !it.isCurvedGeometry) }
            }
            is WebBrowserEvent.OpenInMetaBrowser -> { /* Handled by WebBrowserScreen / VRActivity */ }
            is WebBrowserEvent.OpenMediaInPlayer -> { /* Handled by WebBrowserScreen / VRActivity */ }
            is WebBrowserEvent.SendMediaCommand -> {
                mediaController.emitCommand(event.command)
            }
            is WebBrowserEvent.CloseBrowser -> {
                _uiState.update { it.copy(url = "about:blank", pageMedia = DetectedPageMedia()) }
            }
            is WebBrowserEvent.ClearError -> {
                _uiState.update { it.copy(errorMessage = null) }
            }
            is WebBrowserEvent.OpenAddBookmarkModal -> {
                _uiState.update { it.copy(showEditBookmarkModal = true, editingBookmark = null) }
            }
            is WebBrowserEvent.OpenEditBookmarkModal -> {
                _uiState.update { it.copy(showEditBookmarkModal = true, editingBookmark = event.bookmark) }
            }
            is WebBrowserEvent.DismissBookmarkModal -> {
                _uiState.update { it.copy(showEditBookmarkModal = false, editingBookmark = null) }
            }
            is WebBrowserEvent.SaveBookmark -> {
                val editing = _uiState.value.editingBookmark
                if (editing != null) {
                    bookmarkManager.updateBookmark(editing, event.title, event.url)
                } else {
                    bookmarkManager.addBookmark(event.title, event.url)
                }
                _uiState.update { it.copy(showEditBookmarkModal = false, editingBookmark = null) }
            }
            is WebBrowserEvent.DeleteBookmark -> {
                bookmarkManager.deleteBookmark(event.bookmark)
            }
        }
    }

    fun updateWebViewState(
        url: String? = null,
        isLoading: Boolean? = null,
        loadingProgress: Int? = null,
        pageTitle: String? = null,
        canGoBack: Boolean? = null,
        canGoForward: Boolean? = null,
        isFullScreen: Boolean? = null,
        errorMessage: String? = null,
    ) {
        _uiState.update { current ->
            val updatedUrl = url ?: current.url
            current.copy(
                url = updatedUrl,
                isLoading = isLoading ?: current.isLoading,
                loadingProgress = loadingProgress ?: current.loadingProgress,
                pageTitle = pageTitle ?: current.pageTitle,
                canGoBack = canGoBack ?: current.canGoBack,
                canGoForward = canGoForward ?: current.canGoForward,
                isFullScreen = isFullScreen ?: current.isFullScreen,
                isBookmarked = checkIfBookmarked(updatedUrl, current.bookmarks),
                errorMessage = errorMessage ?: if (isLoading == true) null else current.errorMessage,
            )
        }
    }

    fun updatePageMedia(media: DetectedPageMedia) {
        _uiState.update { it.copy(pageMedia = media) }
    }

    private fun checkIfBookmarked(
        url: String,
        bookmarks: List<BrowserBookmark>,
    ): Boolean {
        if (url.isBlank() || url == "about:blank") return false
        return bookmarks.any { it.url == url }
    }

    override fun onCleared() {
        VRLog.i("[WEB-Browser] ViewModel cleared")
        super.onCleared()
    }
}
