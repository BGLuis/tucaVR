package com.tucavr.browser.engine

import android.annotation.SuppressLint
import android.content.Context
import android.text.InputType
import android.view.ViewGroup
import android.view.inputmethod.EditorInfo
import android.view.inputmethod.InputConnection
import android.webkit.CookieManager
import android.webkit.JavascriptInterface
import android.webkit.WebSettings
import android.webkit.WebView
import android.webkit.WebViewClient
import android.widget.FrameLayout
import com.tucavr.BuildConfig
import com.tucavr.debug.VRLog

/**
 * Main manager for the in-app Android System WebView engine.
 *
 * Uses the Horizon OS system TriChromeWebView inside a VirtualDisplay Presentation, avoiding
 * bundling a separate browser runtime in the APK while keeping the engine aligned with OS security
 * updates. See docs/BROWSER-ENGINE-EVALUATION.md (#119).
 */
@SuppressLint("SetJavaScriptEnabled")
class VRBrowserController(
    context: Context,
    val width: Int = DEFAULT_WIDTH,
    val height: Int = DEFAULT_HEIGHT,
    val densityDpi: Int = DEFAULT_DPI,
) {
    companion object {
        const val DEFAULT_WIDTH = 2560
        const val DEFAULT_HEIGHT = 1440
        const val DEFAULT_DPI = 320
        const val DEFAULT_SCROLL_PIXELS_PER_UNIT = 64f
        const val IME_BRIDGE_NAME = "__tucaIme"
        const val MEDIA_BRIDGE_NAME = "__tucaMedia"
        private const val DEFAULT_TEXT_ZOOM = 130
    }

    @Volatile
    var onWebInputFocusChanged: ((focused: Boolean, initialText: String) -> Unit)? = null

    @Volatile
    var onWebInputConnectionCreated: (() -> Unit)? = null

    @Volatile
    var onPageMediaStateChanged: ((json: String) -> Unit)? = null

    @Volatile
    var activeInputConnection: InputConnection? = null
        private set

    val webView: WebView =
        object : WebView(context) {
            override fun onCreateInputConnection(outAttrs: EditorInfo): InputConnection? {
                val ic = super.onCreateInputConnection(outAttrs)
                activeInputConnection = ic
                val isEditable =
                    ic != null &&
                        (outAttrs.inputType and InputType.TYPE_MASK_CLASS) != InputType.TYPE_NULL
                if (isEditable) {
                    post { onWebInputConnectionCreated?.invoke() }
                }
                return ic
            }
        }.apply {
            layoutParams =
                FrameLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT,
                    ViewGroup.LayoutParams.MATCH_PARENT,
                )
            isFocusable = true
            isFocusableInTouchMode = true

            if (BuildConfig.DEBUG) {
                WebView.setWebContentsDebuggingEnabled(true)
            }

            settings.apply {
                javaScriptEnabled = true
                domStorageEnabled = true
                databaseEnabled = true
                mediaPlaybackRequiresUserGesture = false
                useWideViewPort = true
                loadWithOverviewMode = true
                setSupportZoom(true)
                builtInZoomControls = false
                displayZoomControls = false
                textZoom = DEFAULT_TEXT_ZOOM
                mixedContentMode = WebSettings.MIXED_CONTENT_COMPATIBILITY_MODE
                allowFileAccess = false
                allowContentAccess = false
            }

            val webViewRef = this
            CookieManager.getInstance().apply {
                setAcceptCookie(true)
                setAcceptThirdPartyCookies(webViewRef, true)
            }

            addJavascriptInterface(
                object {
                    @JavascriptInterface
                    fun onFocusChanged(
                        focused: Boolean,
                        currentValue: String?,
                    ) {
                        post { onWebInputFocusChanged?.invoke(focused, currentValue.orEmpty()) }
                    }
                },
                IME_BRIDGE_NAME,
            )

            addJavascriptInterface(
                object {
                    @JavascriptInterface
                    fun onMediaState(json: String?) {
                        if (!json.isNullOrBlank()) {
                            post { onPageMediaStateChanged?.invoke(json) }
                        }
                    }
                },
                MEDIA_BRIDGE_NAME,
            )
        }

    init {
        VRLog.d("[WEB-Browser] Initialized system WebView controller (${width}x$height @ ${densityDpi}dpi)")
    }

    fun loadUrl(url: String) {
        val formattedUrl =
            when {
                url.isBlank() -> "about:blank"
                !url.startsWith("http://") && !url.startsWith("https://") && !url.startsWith("about:") -> "https://$url"
                else -> url
            }
        webView.loadUrl(formattedUrl)
    }

    fun closeSession() {
        VRLog.d("[WEB-Browser] Destroying WebView session")
        onWebInputFocusChanged = null
        onWebInputConnectionCreated = null
        onPageMediaStateChanged = null
        activeInputConnection = null
        webView.removeJavascriptInterface(IME_BRIDGE_NAME)
        webView.removeJavascriptInterface(MEDIA_BRIDGE_NAME)
        webView.webChromeClient = null
        webView.webViewClient = WebViewClient()
        (webView.parent as? ViewGroup)?.removeView(webView)
        webView.stopLoading()
        webView.loadUrl("about:blank")
        webView.destroy()
    }
}
