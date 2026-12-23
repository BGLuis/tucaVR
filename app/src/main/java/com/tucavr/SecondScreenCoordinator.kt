package com.tucavr

import android.widget.Toast
import com.tucavr.navigation.PlaybackSource

/** Opens, closes and picks the video of the second screen (#49, #50) of [VRActivity]. */
class SecondScreenCoordinator(private val activity: VRActivity) {
    // Second video screen (#49): muted, flat, on the bridge's second player handle. Kotlin keeps only
    // whether it is open; native owns its transform and frames.
    var secondScreenOpen = false
        private set

    /**
     * Plays [path] (local file or http(s) URL) on the second screen, replacing its source when it is
     * already open. False when the second player could not start; the GLES fallback build has no
     * second screen at all.
     */
    fun openSecondScreen(path: String): Boolean {
        if (BuildConfig.GRAPHICS_API != "VULKAN" || !activity.nativeOpenSecondScreen(path)) return false
        secondScreenOpen = true
        applySecondScreenTransform()
        activity.controlsPresentation?.updateSecondScreenButton()
        return true
    }

    fun closeSecondScreen() {
        if (!secondScreenOpen) return
        activity.nativeCloseSecondScreen()
        secondScreenOpen = false
        activity.controlsPresentation?.updateSecondScreenButton()
    }

    // Set by the controls bar's second-screen button (#50): the next video the user picks in the file
    // browser opens on the second screen instead of replacing the main one.
    var secondScreenPickPending = false

    fun onSecondScreenButtonClicked() {
        when {
            secondScreenOpen -> closeSecondScreen()
            secondScreenPickPending -> secondScreenPickPending = false
            else -> {
                secondScreenPickPending = true
                showSecondScreenToast(R.string.player_second_screen_pick_hint)
                activity.nativeRequestUiPanelVisible()
            }
        }
        activity.controlsPresentation?.updateSecondScreenButton()
    }

    /**
     * Takes [source] for a pending second-screen pick. True means the caller must not play it on the main
     * screen. Playlist advances and in-app browser media always belong to the main screen.
     */
    fun consumeSecondScreenPick(source: PlaybackSource): Boolean {
        if (!secondScreenPickPending ||
            activity.playbackLauncher.queueDrivenStart ||
            activity.browserSession.browserDrivenStart
        ) {
            return false
        }
        secondScreenPickPending = false
        val path =
            when (source) {
                is PlaybackSource.LocalFile -> source.path
                is PlaybackSource.Http -> source.url
                is PlaybackSource.Dlna -> source.url
                // Network shares take their credentials through their own JNI entry points, which have no
                // second-player variant.
                else -> null
            }
        when {
            path == null -> showSecondScreenToast(R.string.player_second_screen_unsupported_source)
            !openSecondScreen(path) -> showSecondScreenToast(R.string.player_second_screen_failed)
        }
        activity.requestUiPanelHidden()
        activity.controlsPresentation?.updateSecondScreenButton()
        return true
    }

    fun showSecondScreenToast(messageRes: Int) {
        Toast.makeText(activity, activity.localizedContext().getString(messageRes), Toast.LENGTH_LONG).show()
    }

    // A width of 0 asks native for the default placement beside the main screen.
    fun applySecondScreenTransform(environmentId: String = activity.environmentStore.getActiveEnvironment()) {
        val t = activity.screenTransformStore.getSecondScreen(environmentId)
        activity.nativeSetSecondScreenTransform(t?.posX ?: 0f, t?.posY ?: 0f, t?.posZ ?: 0f, t?.scaleX ?: 0f)
    }
}
