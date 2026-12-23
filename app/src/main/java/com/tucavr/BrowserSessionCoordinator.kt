package com.tucavr

/** Opens and closes the in-app browser of [VRActivity] and suspends it while its media plays. */
class BrowserSessionCoordinator(private val activity: VRActivity) {
    // Set while playback is launched from the in-app browser (#115) so startSession preserves the
    // suspended browser page and stopPlayback returns directly to it instead of Home.
    var browserDrivenStart = false
        private set
    var returnToBrowserOnPlaybackExit = false

    fun openBrowserSession() {
        activity.runOnUiThread {
            returnToBrowserOnPlaybackExit = false
            activity.browserPresentation?.navigateToHome()
            activity.nativeSetBrowserActive(true)
        }
    }

    fun closeBrowserSession() {
        activity.runOnUiThread {
            returnToBrowserOnPlaybackExit = false
            activity.nativeSetBrowserActive(false)
            activity.browserPresentation?.navigateToHome()
            if (activity.currentPlaybackSource == null && !activity.isFinishing && !activity.isDestroyed) {
                activity.nativeRequestUiPanelVisible()
            }
        }
    }

    private fun suspendBrowserForPlayback() {
        activity.nativeSetBrowserActive(false)
        activity.browserPresentation?.suspendForPlayback()
    }

    fun resumeBrowserSession() {
        activity.browserPresentation?.resumeFromPlayback()
        activity.nativeSetBrowserActive(true)
    }

    fun playBrowserMedia(url: String) {
        activity.runOnUiThread {
            returnToBrowserOnPlaybackExit = true
            suspendBrowserForPlayback()
            browserDrivenStart = true
            try {
                activity.playUrl(url)
            } finally {
                browserDrivenStart = false
            }
        }
    }
}
