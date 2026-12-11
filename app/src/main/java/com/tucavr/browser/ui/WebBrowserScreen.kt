package com.tucavr.browser.ui

import android.graphics.Bitmap
import android.net.http.SslError
import android.text.InputType
import android.view.KeyEvent
import android.view.View
import android.view.ViewGroup
import android.view.inputmethod.EditorInfo
import android.webkit.PermissionRequest
import android.webkit.RenderProcessGoneDetail
import android.webkit.SslErrorHandler
import android.webkit.WebChromeClient
import android.webkit.WebResourceError
import android.webkit.WebResourceRequest
import android.webkit.WebResourceResponse
import android.webkit.WebView
import android.webkit.WebViewClient
import android.widget.FrameLayout
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.width
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Close
import androidx.compose.material.icons.filled.PlayArrow
import androidx.compose.material3.Button
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.darkColorScheme
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalInspectionMode
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.tooling.preview.Preview
import androidx.compose.ui.unit.dp
import androidx.compose.ui.viewinterop.AndroidView
import com.tucavr.R
import com.tucavr.browser.data.BrowserBookmark
import com.tucavr.browser.domain.BrowserAddressResolver
import com.tucavr.browser.engine.BrowserErrorPage
import com.tucavr.browser.engine.BrowserInputScript
import com.tucavr.browser.engine.BrowserMediaDetector
import com.tucavr.browser.engine.BrowserMediaScript
import com.tucavr.browser.engine.DetectedPageMedia
import com.tucavr.browser.engine.VRBrowserController
import com.tucavr.browser.state.MediaCommand
import com.tucavr.browser.state.WebBrowserEvent
import com.tucavr.browser.state.WebBrowserUiState
import com.tucavr.debug.VRLog
import com.tucavr.designsystem.KeyboardBinding
import kotlinx.coroutines.flow.MutableSharedFlow
import kotlinx.coroutines.flow.SharedFlow
import kotlinx.coroutines.flow.collectLatest
import java.util.Collections
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicReference

private const val ERROR_PAGE_BASE_URL = "about:tucavr-error"
private const val MAX_INTERCEPTED_STREAMS = 24

@Composable
fun WebBrowserScreen(
    state: WebBrowserUiState,
    mediaCommands: SharedFlow<MediaCommand>,
    browserController: VRBrowserController? = null,
    canOpenInMetaBrowser: Boolean = false,
    onOpenInMetaBrowser: ((String) -> Boolean)? = null,
    onOpenMediaInPlayer: ((String) -> Unit)? = null,
    onPageMediaUpdated: ((DetectedPageMedia) -> Unit)? = null,
    onShowNativeKeyboard: ((KeyboardBinding) -> Unit)? = null,
    onHideNativeKeyboard: (() -> Unit)? = null,
    onCloseBrowser: (() -> Unit)? = null,
    onToggleGeometry: ((Boolean) -> Unit)? = null,
    onEvent: (WebBrowserEvent) -> Unit,
    updateWebViewState: (
        url: String?,
        isLoading: Boolean?,
        loadingProgress: Int?,
        pageTitle: String?,
        canGoBack: Boolean?,
        canGoForward: Boolean?,
        isFullScreen: Boolean?,
        errorMessage: String?,
    ) -> Unit,
) {
    val isPreviewMode = LocalInspectionMode.current
    // The WebView delegates below outlive a language switch (they are keyed on the controller), so they
    // read these through state instead of capturing the values of the first composition.
    val loadFailedMessage by rememberUpdatedState(stringResource(R.string.webbrowser_status_load_failed))
    val protectedMediaMessage by rememberUpdatedState(stringResource(R.string.webbrowser_status_media_protected))
    val metaBrowserFailedMessage by rememberUpdatedState(stringResource(R.string.webbrowser_status_open_meta_browser_failed))
    val context by rememberUpdatedState(LocalContext.current)
    val latestOnPageMediaUpdated by rememberUpdatedState(onPageMediaUpdated)
    val errorPageServed = remember { AtomicBoolean(false) }
    val userStopped = remember { AtomicBoolean(false) }
    val interceptedStreamUrls = remember { Collections.synchronizedList(ArrayList<String>()) }
    val lastMediaJson = remember { AtomicReference<String?>(null) }
    val webView = browserController?.webView
    var customFullscreenView by remember { mutableStateOf<View?>(null) }
    var customFullscreenCallback by remember { mutableStateOf<WebChromeClient.CustomViewCallback?>(null) }

    // Horizon OS native keyboard binding for sending text input to the web page
    val webKeyboardText = remember(webView) { mutableStateOf("") }
    val webKeyboardBinding =
        remember(webView) {
            object : KeyboardBinding {
                override fun currentText(): CharSequence = webKeyboardText.value

                override fun onKeyboardText(
                    text: CharSequence,
                    selection: Int,
                ) {
                    val view = webView ?: return
                    val previous = webKeyboardText.value
                    val newStr = text.toString()
                    val script = BrowserInputScript.diffEditScript(previous, newStr)
                    webKeyboardText.value = newStr
                    if (script != null) {
                        view.evaluateJavascript(script) { result ->
                            if (result == "false") {
                                val ic = browserController.activeInputConnection ?: return@evaluateJavascript
                                when {
                                    newStr.startsWith(previous) ->
                                        ic.commitText(newStr.substring(previous.length), 1)
                                    previous.startsWith(newStr) ->
                                        ic.deleteSurroundingText(previous.length - newStr.length, 0)
                                    else -> {
                                        ic.deleteSurroundingText(previous.length, 0)
                                        ic.commitText(newStr, 1)
                                    }
                                }
                            }
                        }
                    }
                }

                override fun onImeAction(actionId: Int) {
                    val view = webView ?: return
                    view.dispatchKeyEvent(KeyEvent(KeyEvent.ACTION_DOWN, KeyEvent.KEYCODE_ENTER))
                    view.dispatchKeyEvent(KeyEvent(KeyEvent.ACTION_UP, KeyEvent.KEYCODE_ENTER))
                    onHideNativeKeyboard?.invoke()
                }

                override val inputType: Int = InputType.TYPE_CLASS_TEXT
                override val imeOptions: Int = EditorInfo.IME_ACTION_DONE
            }
        }

    // Configure WebView clients for navigation, DRM permissions, fullscreen, and native keyboard
    DisposableEffect(browserController) {
        val controller = browserController ?: return@DisposableEffect onDispose {}
        val view = controller.webView

        controller.onWebInputFocusChanged = { focused, initialText ->
            if (focused) {
                webKeyboardText.value = initialText
                onShowNativeKeyboard?.invoke(webKeyboardBinding)
            } else {
                onHideNativeKeyboard?.invoke()
            }
        }

        controller.onWebInputConnectionCreated = {
            onShowNativeKeyboard?.invoke(webKeyboardBinding)
        }

        controller.onPageMediaStateChanged = { json ->
            lastMediaJson.set(json)
            val snapshot = synchronized(interceptedStreamUrls) { interceptedStreamUrls.toList() }
            val parsed = BrowserMediaDetector.parseMediaStateJson(json, snapshot)
            latestOnPageMediaUpdated?.invoke(parsed)
        }

        view.webViewClient =
            object : WebViewClient() {
                override fun shouldInterceptRequest(
                    view: WebView,
                    request: WebResourceRequest,
                ): WebResourceResponse? {
                    val reqUrl = request.url?.toString()
                    if (BrowserMediaDetector.isDirectMediaStreamUrl(reqUrl) && reqUrl != null) {
                        val added =
                            synchronized(interceptedStreamUrls) {
                                if (reqUrl !in interceptedStreamUrls && interceptedStreamUrls.size < MAX_INTERCEPTED_STREAMS) {
                                    interceptedStreamUrls.add(reqUrl)
                                    true
                                } else {
                                    false
                                }
                            }
                        if (added) {
                            view.post {
                                val rawJson = lastMediaJson.get()
                                val snapshot = synchronized(interceptedStreamUrls) { interceptedStreamUrls.toList() }
                                val updated =
                                    if (rawJson != null) {
                                        BrowserMediaDetector.parseMediaStateJson(rawJson, snapshot)
                                    } else {
                                        val ranked =
                                            BrowserMediaDetector.rankMediaSources(
                                                domSources = emptyList(),
                                                interceptedStreamUrls = snapshot,
                                                hasMediaKeys = false,
                                            )
                                        DetectedPageMedia(
                                            directUrl = ranked.firstOrNull()?.url,
                                            sources = ranked,
                                        )
                                    }
                                latestOnPageMediaUpdated?.invoke(updated)
                            }
                        }
                    }
                    return null
                }

                override fun onPageStarted(
                    view: WebView,
                    url: String?,
                    favicon: Bitmap?,
                ) {
                    val isErrorPage = url?.startsWith(ERROR_PAGE_BASE_URL) == true
                    if (!isErrorPage) {
                        errorPageServed.set(false)
                        userStopped.set(false)
                        synchronized(interceptedStreamUrls) { interceptedStreamUrls.clear() }
                        lastMediaJson.set(null)
                        latestOnPageMediaUpdated?.invoke(DetectedPageMedia())
                    }
                    updateWebViewState(
                        if (isErrorPage) null else url,
                        true,
                        0,
                        null,
                        view.canGoBack(),
                        view.canGoForward(),
                        null,
                        null,
                    )
                }

                override fun onPageFinished(
                    view: WebView,
                    url: String?,
                ) {
                    val isErrorPage = url?.startsWith(ERROR_PAGE_BASE_URL) == true
                    if (!isErrorPage) {
                        view.evaluateJavascript(
                            BrowserInputScript.focusBridgeScript(VRBrowserController.IME_BRIDGE_NAME),
                            null,
                        )
                        view.evaluateJavascript(
                            BrowserMediaScript.observerScript(VRBrowserController.MEDIA_BRIDGE_NAME),
                            null,
                        )
                    }
                    userStopped.set(false)
                    updateWebViewState(
                        if (isErrorPage) null else url,
                        false,
                        100,
                        view.title,
                        view.canGoBack(),
                        view.canGoForward(),
                        null,
                        null,
                    )
                }

                override fun doUpdateVisitedHistory(
                    view: WebView,
                    url: String?,
                    isReload: Boolean,
                ) {
                    if (url?.startsWith(ERROR_PAGE_BASE_URL) == true) return
                    updateWebViewState(url, null, null, null, view.canGoBack(), view.canGoForward(), null, null)
                }

                override fun onReceivedError(
                    view: WebView,
                    request: WebResourceRequest,
                    error: WebResourceError,
                ) {
                    if (!request.isForMainFrame) return
                    if (userStopped.get()) return
                    errorPageServed.set(true)
                    val kind = BrowserErrorPage.kindOfWebViewError(error.errorCode)
                    val html =
                        BrowserErrorPage.html(
                            failedUrl = request.url?.toString(),
                            title = context.getString(R.string.webbrowser_error_title),
                            description = context.getString(kind.descriptionRes),
                            urlLabel = context.getString(R.string.webbrowser_error_label_url),
                            retryLabel = context.getString(R.string.webbrowser_btn_retry),
                        )
                    view.loadDataWithBaseURL(ERROR_PAGE_BASE_URL, html, "text/html", "utf-8", request.url?.toString())
                    updateWebViewState(null, false, 100, null, view.canGoBack(), view.canGoForward(), null, null)
                }

                override fun onReceivedSslError(
                    view: WebView,
                    handler: SslErrorHandler,
                    error: SslError,
                ) {
                    handler.cancel()
                    errorPageServed.set(true)
                    val kind = BrowserErrorPage.kindOfWebViewError(error.primaryError, isSslError = true)
                    val html =
                        BrowserErrorPage.html(
                            failedUrl = error.url,
                            title = context.getString(R.string.webbrowser_error_title),
                            description = context.getString(kind.descriptionRes),
                            urlLabel = context.getString(R.string.webbrowser_error_label_url),
                            retryLabel = context.getString(R.string.webbrowser_btn_retry),
                        )
                    view.loadDataWithBaseURL(ERROR_PAGE_BASE_URL, html, "text/html", "utf-8", error.url)
                    updateWebViewState(null, false, 100, null, view.canGoBack(), view.canGoForward(), null, null)
                }

                override fun onRenderProcessGone(
                    view: WebView,
                    detail: RenderProcessGoneDetail,
                ): Boolean {
                    VRLog.e(
                        "[WEB-Browser] WebView render process gone: didCrash=${detail.didCrash()} " +
                            "priority=${detail.rendererPriorityAtExit()}",
                    )
                    updateWebViewState(null, false, 100, null, null, null, null, loadFailedMessage)
                    return true
                }
            }

        view.webChromeClient =
            object : WebChromeClient() {
                override fun onProgressChanged(
                    view: WebView,
                    newProgress: Int,
                ) {
                    updateWebViewState(null, null, newProgress, null, null, null, null, null)
                }

                override fun onReceivedTitle(
                    view: WebView,
                    title: String?,
                ) {
                    updateWebViewState(null, null, null, title, null, null, null, null)
                }

                override fun onPermissionRequest(request: PermissionRequest) {
                    val granted =
                        request.resources.filter { res ->
                            res == PermissionRequest.RESOURCE_PROTECTED_MEDIA_ID
                        }.toTypedArray()
                    VRLog.d(
                        "[WEB-Browser] WebView permission request origin=${request.origin} " +
                            "granted=${granted.joinToString()}",
                    )
                    if (granted.isNotEmpty()) {
                        request.grant(granted)
                    } else {
                        request.deny()
                    }
                }

                override fun onShowCustomView(
                    view: View?,
                    callback: CustomViewCallback?,
                ) {
                    customFullscreenView = view
                    customFullscreenCallback = callback
                    updateWebViewState(null, null, null, null, null, null, true, null)
                }

                override fun onHideCustomView() {
                    customFullscreenView = null
                    customFullscreenCallback = null
                    updateWebViewState(null, null, null, null, null, null, false, null)
                }
            }

        onDispose {
            controller.onWebInputFocusChanged = null
            controller.onWebInputConnectionCreated = null
            controller.onPageMediaStateChanged = null
        }
    }

    // Listen for cross-presentation media commands and evaluate JavaScript directly in WebView (#118)
    LaunchedEffect(mediaCommands, webView) {
        mediaCommands.collectLatest { command ->
            val view = webView ?: return@collectLatest
            view.evaluateJavascript(BrowserMediaScript.evalFor(command), null)
        }
    }

    Box(
        modifier =
            Modifier
                .fillMaxSize()
                .background(BrowserColors.background),
    ) {
        Column(modifier = Modifier.fillMaxSize()) {
            // Hide the top bar in fullscreen mode
            if (!state.isFullScreen) {
                BrowserToolbar(
                    state = state,
                    canOpenInMetaBrowser = canOpenInMetaBrowser,
                    onShowNativeKeyboard = onShowNativeKeyboard,
                    onHideNativeKeyboard = onHideNativeKeyboard,
                    onEvent = { event ->
                        when (event) {
                            is WebBrowserEvent.GoBack -> if (webView?.canGoBack() == true) webView.goBack()
                            is WebBrowserEvent.GoForward -> if (webView?.canGoForward() == true) webView.goForward()
                            is WebBrowserEvent.Reload -> webView?.reload()
                            is WebBrowserEvent.Stop -> {
                                userStopped.set(true)
                                webView?.stopLoading()
                                onEvent(event)
                            }
                            is WebBrowserEvent.GoHome -> {
                                webView?.loadUrl("about:blank")
                                onEvent(event)
                            }
                            is WebBrowserEvent.CloseBrowser -> {
                                onCloseBrowser?.invoke()
                                onEvent(event)
                            }
                            is WebBrowserEvent.ToggleGeometry -> {
                                onEvent(event)
                                onToggleGeometry?.invoke(!state.isCurvedGeometry)
                            }
                            is WebBrowserEvent.OpenInMetaBrowser -> {
                                val launched = onOpenInMetaBrowser?.invoke(state.url) ?: false
                                if (!launched) {
                                    updateWebViewState(null, null, null, null, null, null, null, metaBrowserFailedMessage)
                                }
                                onEvent(event)
                            }
                            is WebBrowserEvent.OnUrlSubmitted -> {
                                val targetUrl = BrowserAddressResolver.resolve(event.url, state.searchEngine)
                                if (targetUrl.isNotEmpty() && !state.isLoadingUrl(targetUrl)) {
                                    onEvent(WebBrowserEvent.OnUrlSubmitted(targetUrl))
                                    webView?.loadUrl(targetUrl)
                                }
                            }
                            else -> onEvent(event)
                        }
                    },
                )
            }

            // Error message
            state.errorMessage?.let { error ->
                Row(
                    modifier =
                        Modifier
                            .fillMaxWidth()
                            .background(BrowserColors.errorBanner)
                            .padding(horizontal = 16.dp, vertical = 8.dp),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    Text(
                        text = stringResource(R.string.webbrowser_status_error_format, error),
                        color = BrowserColors.text,
                        modifier = Modifier.weight(1f),
                        style = MaterialTheme.typography.bodyMedium,
                    )
                    IconButton(onClick = { onEvent(WebBrowserEvent.ClearError) }) {
                        Icon(
                            imageVector = Icons.Default.Close,
                            contentDescription = stringResource(R.string.webbrowser_btn_dismiss_error),
                            tint = BrowserColors.text,
                        )
                    }
                }
            }

            // Main content: shortcuts panel (about:blank) or System WebView viewport
            Box(
                modifier =
                    Modifier
                        .fillMaxWidth()
                        .weight(1f),
            ) {
                if (state.url == "about:blank" || state.url.isBlank()) {
                    ShortcutsPanel(
                        bookmarks = state.bookmarks,
                        searchEngine = state.searchEngine,
                        onSelectSearchEngine = { engine ->
                            onEvent(WebBrowserEvent.SelectSearchEngine(engine))
                        },
                        onBookmarkClick = { bookmark ->
                            onEvent(WebBrowserEvent.OnUrlSubmitted(bookmark.url))
                            webView?.loadUrl(bookmark.url)
                        },
                        onAddBookmarkClick = {
                            onEvent(WebBrowserEvent.OpenAddBookmarkModal)
                        },
                        onEditBookmarkClick = { bookmark ->
                            onEvent(WebBrowserEvent.OpenEditBookmarkModal(bookmark))
                        },
                        onDeleteBookmarkClick = { bookmark ->
                            onEvent(WebBrowserEvent.DeleteBookmark(bookmark))
                        },
                    )
                } else if (isPreviewMode) {
                    Box(
                        modifier =
                            Modifier
                                .fillMaxSize()
                                .background(BrowserColors.surface),
                        contentAlignment = Alignment.Center,
                    ) {
                        Column(horizontalAlignment = Alignment.CenterHorizontally) {
                            Text(
                                text = stringResource(R.string.home_btn_web_browser),
                                color = BrowserColors.accent,
                                style = MaterialTheme.typography.titleMedium,
                            )
                            Spacer(modifier = Modifier.width(8.dp))
                            Text(
                                text = "URL: ${state.url}",
                                color = BrowserColors.textSecondary,
                                style = MaterialTheme.typography.bodyMedium,
                            )
                        }
                    }
                } else {
                    val activeView: View? = customFullscreenView ?: webView
                    if (activeView != null) {
                        AndroidView(
                            factory = { ctx ->
                                FrameLayout(ctx).apply {
                                    layoutParams =
                                        FrameLayout.LayoutParams(
                                            ViewGroup.LayoutParams.MATCH_PARENT,
                                            ViewGroup.LayoutParams.MATCH_PARENT,
                                        )
                                }
                            },
                            update = { container ->
                                if (container.childCount != 1 || container.getChildAt(0) !== activeView) {
                                    container.removeAllViews()
                                    (activeView.parent as? ViewGroup)?.removeView(activeView)
                                    container.addView(
                                        activeView,
                                        FrameLayout.LayoutParams(
                                            ViewGroup.LayoutParams.MATCH_PARENT,
                                            ViewGroup.LayoutParams.MATCH_PARENT,
                                        ),
                                    )
                                }
                            },
                            modifier = Modifier.fillMaxSize(),
                        )
                    }
                }

                // Floating button to exit fullscreen mode
                if (state.isFullScreen) {
                    Button(
                        onClick = {
                            customFullscreenCallback?.onCustomViewHidden()
                            customFullscreenView = null
                            customFullscreenCallback = null
                            updateWebViewState(null, null, null, null, null, null, false, null)
                        },
                        colors =
                            ButtonDefaults.buttonColors(
                                containerColor = BrowserColors.surface.copy(alpha = 0.8f),
                                contentColor = BrowserColors.text,
                            ),
                        modifier =
                            Modifier
                                .align(Alignment.TopEnd)
                                .padding(16.dp),
                    ) {
                        Text(stringResource(R.string.webbrowser_btn_exit_fullscreen))
                    }
                }
            }

            // In-browser media control bar (#118) + Open in tucaVR Player action (#115)
            if (!state.isFullScreen &&
                state.url != "about:blank" &&
                state.url.isNotBlank() &&
                state.pageMedia.shouldShowMediaBar
            ) {
                BrowserMediaBar(
                    media = state.pageMedia,
                    onMediaCommand = { cmd -> onEvent(WebBrowserEvent.SendMediaCommand(cmd)) },
                    onOpenInPlayer = { selectedUrl ->
                        if (state.pageMedia.isPlayableInNativePlayer && selectedUrl != null) {
                            onEvent(WebBrowserEvent.SendMediaCommand(MediaCommand.Pause))
                            onEvent(WebBrowserEvent.OpenMediaInPlayer)
                            onOpenMediaInPlayer?.invoke(selectedUrl)
                        } else {
                            updateWebViewState(null, null, null, null, null, null, null, protectedMediaMessage)
                        }
                    },
                )
            }
        }

        // Add/edit bookmarks modal
        if (state.showEditBookmarkModal) {
            EditBookmarkModal(
                bookmark = state.editingBookmark,
                onShowNativeKeyboard = onShowNativeKeyboard,
                onHideNativeKeyboard = onHideNativeKeyboard,
                onDismiss = { onEvent(WebBrowserEvent.DismissBookmarkModal) },
                onSave = { title, url ->
                    onEvent(WebBrowserEvent.SaveBookmark(title, url))
                },
            )
        }
    }
}

@Composable
private fun BrowserMediaBar(
    media: DetectedPageMedia,
    onMediaCommand: (MediaCommand) -> Unit,
    onOpenInPlayer: (String?) -> Unit,
) {
    // Default to the highest-ranked source; preserve a manual pick while it remains in media.sources.
    var manualSelectedUrl by remember { mutableStateOf<String?>(null) }
    val activeSource =
        media.sources.firstOrNull { it.url == manualSelectedUrl }
            ?: media.sources.firstOrNull()
    val targetUrl = activeSource?.url ?: media.directUrl
    val activeLabel = activeSource?.label

    Surface(
        color = BrowserColors.surface,
        modifier = Modifier.fillMaxWidth(),
    ) {
        Row(
            modifier =
                Modifier
                    .fillMaxWidth()
                    .padding(horizontal = 12.dp, vertical = 6.dp),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            if (media.hasVideo) {
                TextButton(onClick = { onMediaCommand(MediaCommand.Skip(-10)) }) {
                    Text(
                        text = stringResource(R.string.webbrowser_media_rewind_10s),
                        color = BrowserColors.text,
                    )
                }
                Button(
                    onClick = {
                        onMediaCommand(if (media.paused) MediaCommand.Play else MediaCommand.Pause)
                    },
                    colors =
                        ButtonDefaults.buttonColors(
                            containerColor = BrowserColors.surfaceAlt,
                            contentColor = BrowserColors.text,
                        ),
                ) {
                    Text(
                        text =
                            stringResource(
                                if (media.paused) R.string.webbrowser_media_play else R.string.webbrowser_media_pause,
                            ),
                    )
                }
                TextButton(onClick = { onMediaCommand(MediaCommand.Skip(10)) }) {
                    Text(
                        text = stringResource(R.string.webbrowser_media_forward_10s),
                        color = BrowserColors.text,
                    )
                }
                TextButton(onClick = { onMediaCommand(MediaCommand.ToggleMute) }) {
                    Text(
                        text =
                            stringResource(
                                if (media.muted) R.string.webbrowser_media_unmute else R.string.webbrowser_media_mute,
                            ),
                        color = BrowserColors.textSecondary,
                    )
                }
                if (media.durationSec > 0.0) {
                    Text(
                        text =
                            stringResource(
                                R.string.webbrowser_media_time_format,
                                BrowserMediaDetector.formatMediaTime(media.currentTimeSec),
                                BrowserMediaDetector.formatMediaTime(media.durationSec),
                            ),
                        color = BrowserColors.textSecondary,
                        style = MaterialTheme.typography.bodyMedium,
                    )
                }
            }

            Spacer(modifier = Modifier.weight(1f))

            if (media.isPlayableInNativePlayer && media.sources.size > 1) {
                val currentIdx = media.sources.indexOfFirst { it.url == targetUrl }.coerceAtLeast(0)
                val chipLabel = activeLabel ?: stringResource(R.string.webbrowser_btn_switch_quality)
                Button(
                    onClick = {
                        val nextIdx = (currentIdx + 1) % media.sources.size
                        manualSelectedUrl = media.sources[nextIdx].url
                    },
                    colors =
                        ButtonDefaults.buttonColors(
                            containerColor = BrowserColors.surfaceAlt,
                            contentColor = BrowserColors.text,
                        ),
                ) {
                    Text(text = chipLabel)
                }
            }

            Button(
                onClick = { onOpenInPlayer(targetUrl) },
                colors =
                    ButtonDefaults.buttonColors(
                        containerColor = if (media.isPlayableInNativePlayer) BrowserColors.accent else BrowserColors.surfaceAlt,
                        contentColor = if (media.isPlayableInNativePlayer) BrowserColors.text else BrowserColors.textSecondary,
                    ),
            ) {
                Icon(
                    imageVector = Icons.Default.PlayArrow,
                    contentDescription = null,
                )
                Spacer(modifier = Modifier.width(6.dp))
                val buttonText =
                    if (media.isPlayableInNativePlayer && activeLabel != null && media.sources.size <= 1) {
                        stringResource(R.string.webbrowser_btn_open_in_player_quality, activeLabel)
                    } else {
                        stringResource(R.string.webbrowser_btn_open_in_player)
                    }
                Text(text = buttonText)
            }
        }
    }
}

@Preview(widthDp = 1280, heightDp = 720)
@Composable
fun WebBrowserScreenPreview() {
    MaterialTheme(colorScheme = darkColorScheme()) {
        WebBrowserScreen(
            state =
                WebBrowserUiState(
                    url = "https://www.youtube.com",
                    isLoading = true,
                    loadingProgress = 65,
                    pageTitle = "VR Browser Example",
                    canGoBack = true,
                    canGoForward = false,
                    isBookmarked = true,
                    isCurvedGeometry = true,
                    bookmarks = listOf(),
                ),
            mediaCommands = MutableSharedFlow(),
            browserController = null,
            onEvent = {},
            updateWebViewState = { _, _, _, _, _, _, _, _ -> },
        )
    }
}

@Preview(widthDp = 1280, heightDp = 720)
@Composable
fun WebBrowserScreenPreviewWithShortcuts() {
    MaterialTheme(colorScheme = darkColorScheme()) {
        WebBrowserScreen(
            state =
                WebBrowserUiState(
                    url = "",
                    isLoading = true,
                    loadingProgress = 65,
                    pageTitle = "VR Browser Example",
                    canGoBack = true,
                    canGoForward = false,
                    isBookmarked = true,
                    isCurvedGeometry = true,
                    bookmarks =
                        listOf(
                            BrowserBookmark(id = 1, title = "YouTube", url = "https://www.youtube.com"),
                            BrowserBookmark(id = 2, title = "Google", url = "https://www.google.com"),
                        ),
                ),
            mediaCommands = MutableSharedFlow(),
            browserController = null,
            onEvent = {},
            updateWebViewState = { _, _, _, _, _, _, _, _ -> },
        )
    }
}
