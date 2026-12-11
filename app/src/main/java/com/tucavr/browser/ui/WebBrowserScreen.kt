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
import android.webkit.WebView
import android.webkit.WebViewClient
import android.widget.FrameLayout
import androidx.compose.foundation.background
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
import androidx.compose.material3.Button
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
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
import com.tucavr.browser.engine.BrowserErrorPage
import com.tucavr.browser.engine.BrowserInputScript
import com.tucavr.browser.engine.BrowserMediaScript
import com.tucavr.browser.engine.VRBrowserController
import com.tucavr.browser.state.MediaCommand
import com.tucavr.browser.state.WebBrowserEvent
import com.tucavr.browser.state.WebBrowserUiState
import com.tucavr.debug.VRLog
import com.tucavr.designsystem.KeyboardBinding
import kotlinx.coroutines.flow.MutableSharedFlow
import kotlinx.coroutines.flow.SharedFlow
import kotlinx.coroutines.flow.collectLatest
import java.util.concurrent.atomic.AtomicBoolean

private const val ERROR_PAGE_BASE_URL = "about:tucavr-error"

@Composable
fun WebBrowserScreen(
    state: WebBrowserUiState,
    mediaCommands: SharedFlow<MediaCommand>,
    browserController: VRBrowserController? = null,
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
    val context by rememberUpdatedState(LocalContext.current)
    val errorPageServed = remember { AtomicBoolean(false) }
    val userStopped = remember { AtomicBoolean(false) }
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
                    val newStr = text.toString()
                    val script = BrowserInputScript.diffEditScript(webKeyboardText.value, newStr)
                    webKeyboardText.value = newStr
                    if (script != null) {
                        view.evaluateJavascript(script, null)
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

        view.webViewClient =
            object : WebViewClient() {
                override fun onPageStarted(
                    view: WebView,
                    url: String?,
                    favicon: Bitmap?,
                ) {
                    val isErrorPage = url?.startsWith(ERROR_PAGE_BASE_URL) == true
                    if (!isErrorPage) {
                        errorPageServed.set(false)
                        userStopped.set(false)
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
        }
    }

    // Listen for cross-presentation media commands and evaluate JavaScript directly in WebView
    LaunchedEffect(mediaCommands, webView) {
        mediaCommands.collectLatest { command ->
            val view = webView ?: return@collectLatest
            val script = BrowserMediaScript.uriFor(command).removePrefix("javascript:")
            view.evaluateJavascript(script, null)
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
                            is WebBrowserEvent.OnUrlSubmitted -> {
                                val submitted = event.url.trim()
                                val targetUrl =
                                    if (submitted.startsWith("http://") ||
                                        submitted.startsWith("https://") ||
                                        submitted.startsWith("about:")
                                    ) {
                                        submitted
                                    } else {
                                        "https://$submitted"
                                    }
                                if (!state.isLoadingUrl(targetUrl)) {
                                    onEvent(event)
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
