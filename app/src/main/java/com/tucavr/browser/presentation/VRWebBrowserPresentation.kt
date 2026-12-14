package com.tucavr.browser.presentation

import android.content.Context
import android.os.SystemClock
import android.view.Display
import android.view.InputDevice
import android.view.MotionEvent
import android.webkit.WebView
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.lifecycle.LifecycleOwner
import androidx.lifecycle.ViewModelProvider
import androidx.lifecycle.ViewModelStoreOwner
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import androidx.savedstate.SavedStateRegistryOwner
import com.tucavr.VRActivity
import com.tucavr.browser.controller.BrowserMediaController
import com.tucavr.browser.domain.BrowserBookmarkManager
import com.tucavr.browser.engine.BrowserMediaScript
import com.tucavr.browser.engine.BrowserScroll
import com.tucavr.browser.engine.VRBrowserController
import com.tucavr.browser.state.WebBrowserEvent
import com.tucavr.browser.ui.WebBrowserScreen
import com.tucavr.browser.viewmodel.WebBrowserViewModel
import com.tucavr.browser.viewmodel.WebBrowserViewModelFactory
import com.tucavr.debug.VRLog
import com.tucavr.history.AppDatabase
import com.tucavr.presentation.BaseComposePresentation

/**
 * Concrete Presentation dialog for the VR 2D Web Browser panel.
 * Collects ViewModel state and renders the WebBrowserScreen Compose component with Android System WebView.
 */
class VRWebBrowserPresentation(
    context: Context,
    display: Display,
    lifecycleOwner: LifecycleOwner? = null,
    viewModelStoreOwner: ViewModelStoreOwner? = null,
    savedStateRegistryOwner: SavedStateRegistryOwner? = null,
    private val browserController: VRBrowserController = VRBrowserController(context),
    private val activity: VRActivity? = context as? VRActivity,
    private val viewModelProvider: (() -> WebBrowserViewModel)? = null,
) : BaseComposePresentation(
        context = context,
        display = display,
        parentLifecycleOwner = lifecycleOwner,
        parentViewModelStoreOwner = viewModelStoreOwner,
        parentSavedStateRegistryOwner = savedStateRegistryOwner,
    ) {
    private val viewModel: WebBrowserViewModel by lazy {
        viewModelProvider?.invoke()
            ?: if (viewModelStoreOwner != null) {
                try {
                    ViewModelProvider(viewModelStoreOwner)[WebBrowserViewModel::class.java]
                } catch (e: Exception) {
                    VRLog.e("Failed to create WebBrowserViewModel: ${e.message}")
                    createFallbackViewModel()
                }
            } else {
                createFallbackViewModel()
            }
    }

    private fun createFallbackViewModel(): WebBrowserViewModel {
        VRLog.w("[WEB-Browser] Fallback WebBrowserViewModel created")
        val db = AppDatabase.getInstance(context.applicationContext)
        val bookmarkDao = db.browserBookmarkDao()
        val bookmarkManager = BrowserBookmarkManager(bookmarkDao)
        val mediaController = BrowserMediaController()
        val factory =
            WebBrowserViewModelFactory(
                mediaController = mediaController,
                bookmarkManager = bookmarkManager,
                searchEngineStore = activity?.browserSearchEngineStore,
            )
        return ViewModelProvider(this, factory)[WebBrowserViewModel::class.java]
    }

    val webView: WebView
        get() = browserController.webView

    @Composable
    override fun PresentationContent() {
        VRLog.d("[WEB-Browser] Rendering WebBrowserScreen")
        val state by viewModel.uiState.collectAsStateWithLifecycle()

        WebBrowserScreen(
            state = state,
            mediaCommands = viewModel.mediaCommands,
            browserController = browserController,
            canOpenInMetaBrowser = activity?.canOpenInMetaBrowser() ?: false,
            onOpenInMetaBrowser = { url -> activity?.openUrlInMetaBrowser(url) ?: false },
            onOpenMediaInPlayer = { mediaUrl -> activity?.playBrowserMedia(mediaUrl) },
            onPageMediaUpdated = { media -> viewModel.updatePageMedia(media) },
            onShowNativeKeyboard = { binding -> activity?.showNativeKeyboardFor(binding) },
            onHideNativeKeyboard = { activity?.hideNativeKeyboard() },
            onCloseBrowser = { activity?.closeBrowserSession() },
            onToggleGeometry = { isCurved -> activity?.setBrowserGeometryMode(isCurved) },
            onEvent = { event -> viewModel.handleEvent(event) },
            updateWebViewState = { url, isLoading, loadingProgress, pageTitle, canGoBack, canGoForward, isFullScreen, errorMessage ->
                viewModel.updateWebViewState(
                    url = url,
                    isLoading = isLoading,
                    loadingProgress = loadingProgress,
                    pageTitle = pageTitle,
                    canGoBack = canGoBack,
                    canGoForward = canGoForward,
                    isFullScreen = isFullScreen,
                    errorMessage = errorMessage,
                )
            },
        )
    }

    fun dispatchScroll(
        normX: Float,
        normY: Float,
        scrollDeltaY: Float,
    ) {
        val wheel = BrowserScroll.wheelAxisValue(scrollDeltaY, VRBrowserController.DEFAULT_SCROLL_PIXELS_PER_UNIT)
        val now = SystemClock.uptimeMillis()
        val properties =
            arrayOf(
                MotionEvent.PointerProperties().apply {
                    id = 0
                    toolType = MotionEvent.TOOL_TYPE_MOUSE
                },
            )
        val coords =
            arrayOf(
                MotionEvent.PointerCoords().apply {
                    x = normX * browserController.width
                    y = normY * browserController.height
                    setAxisValue(MotionEvent.AXIS_VSCROLL, wheel)
                },
            )
        val event =
            MotionEvent.obtain(
                now, now, MotionEvent.ACTION_SCROLL, 1, properties, coords,
                0, 0, 1f, 1f, 0, 0, InputDevice.SOURCE_MOUSE, 0,
            )
        dispatchGenericMotionEvent(event)
        event.recycle()
    }

    fun navigateToHome() {
        VRLog.d("[WEB-Browser] Navigating to home")
        browserController.webView.onResume()
        viewModel.handleEvent(WebBrowserEvent.GoHome)
        browserController.loadUrl("about:blank")
    }

    /**
     * Pauses page media and WebView timers while preserving the current URL, DOM state, and
     * navigation history so exiting the native player returns to the exact page the user was on.
     */
    fun suspendForPlayback() {
        VRLog.d("[WEB-Browser] Suspending browser page for native playback")
        browserController.webView.evaluateJavascript(BrowserMediaScript.pauseAllScript(), null)
        browserController.webView.onPause()
    }

    /**
     * Resumes a suspended browser page and triggers a frame redraw so the native VR surface
     * immediately receives an updated buffer when the browser panel becomes active again.
     */
    fun resumeFromPlayback() {
        VRLog.d("[WEB-Browser] Resuming suspended browser page")
        browserController.webView.onResume()
        browserController.webView.evaluateJavascript(BrowserMediaScript.pauseAllScript(), null)
        browserController.webView.invalidate()
        window?.decorView?.let { decor ->
            decor.invalidate()
            decor.postInvalidateOnAnimation()
        }
    }

    override fun dismiss() {
        VRLog.d("[WEB-Browser] Dismissing presentation")
        browserController.closeSession()
        super.dismiss()
    }
}
