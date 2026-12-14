package com.tucavr

import android.app.Presentation
import android.content.Context
import android.graphics.Bitmap
import android.graphics.Color
import android.graphics.drawable.GradientDrawable
import android.media.MediaMetadataRetriever
import android.os.Bundle
import android.view.Display
import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.widget.FrameLayout
import android.widget.ImageView
import android.widget.LinearLayout
import android.widget.ProgressBar
import android.widget.SeekBar
import android.widget.TextView
import com.tucavr.designsystem.AudioTrackModal
import com.tucavr.designsystem.EnvironmentSelectorModal
import com.tucavr.designsystem.PlaylistModal
import com.tucavr.designsystem.ScreenFormatModal
import com.tucavr.designsystem.ScreenSettingsModal
import com.tucavr.designsystem.SpeedMenuModal
import com.tucavr.designsystem.SubtitleSelectionModal
import com.tucavr.designsystem.VoidButtonStyle
import com.tucavr.designsystem.VoidIconButton
import com.tucavr.designsystem.VoidTheme
import com.tucavr.designsystem.VolumeMenuModal
import com.tucavr.designsystem.parseAudioWire
import com.tucavr.designsystem.parseSubtitleWire
import com.tucavr.filebrowser.NetworkThumbnailGenerator
import com.tucavr.filebrowser.ScrubStrip
import com.tucavr.history.historyKey
import com.tucavr.navigation.PlaybackSource
import com.tucavr.network.FisheyeFovPreferenceStore
import com.tucavr.playlist.PlaybackMode
import com.tucavr.playlist.PlaylistItem
import com.tucavr.playlist.PlaylistQueueManager
import com.tucavr.screens.ScreenFormatCatalog
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import java.nio.ByteBuffer

class VRControlsPresentation(
    display: Display,
    // `Presentation.context` (inherited from Dialog) is NOT the Activity — Android creates
    // a ContextThemeWrapper around a display-context derived from it. A cast `context as? VRActivity`
    // fails (null), rendering `?.nativeX(...)` silent no-ops. We store the actual Activity explicitly.
    private val activity: VRActivity,
    private val onPlayPause: () -> Unit,
) : Presentation(activity, display, android.R.style.Theme_NoTitleBar_Fullscreen) {
    private val uiContext: Context = activity.languageStore.createPresentationUiContext(super.getContext())

    internal val popupCoordinator = ControlsPopupCoordinator()
    internal val viewCache = ControlsViewCache()
    private var currentPopupView: View? = null
    private var currentSpeed: Float = 1.0f
    private var currentVolume: Float = 1.0f

    private lateinit var popupContainer: FrameLayout
    private lateinit var seekBar: SeekBar
    private lateinit var scrubTooltip: TextView
    private lateinit var batteryIcon: ImageView
    private lateinit var batteryLabel: TextView
    private lateinit var thermalIcon: ImageView
    private lateinit var thermalLabel: TextView
    private lateinit var qualityBadge: TextView
    private lateinit var clockLabel: TextView
    private lateinit var btnPlayPause: VoidIconButton
    private lateinit var btnFormat: VoidIconButton
    private lateinit var btnScreen: VoidIconButton
    private lateinit var btnEnvironment: VoidIconButton
    private lateinit var btnSubtitles: VoidIconButton
    private lateinit var btnAudio: VoidIconButton
    private lateinit var btnSpeed: TextView
    private lateinit var btnVolume: VoidIconButton
    private lateinit var btnDebugStats: VoidIconButton
    private lateinit var btnPrevious: VoidIconButton
    private lateinit var btnNext: VoidIconButton
    private lateinit var btnQueue: VoidIconButton
    private lateinit var btnSecondScreen: VoidIconButton

    private var hudReceiver: android.content.BroadcastReceiver? = null
    private lateinit var timeLabel: TextView
    private lateinit var titleLabel: TextView
    private lateinit var totalTimeLabel: TextView
    private lateinit var loadingSpinner: ProgressBar
    private lateinit var scrubPreview: ImageView
    private var btnPassthrough: VoidIconButton? = null

    private var lastKnownBatteryPercent: Int = 100
    private var lastKnownIsCharging: Boolean = false
    private var lastKnownTitle: String = ""
    private var lastKnownIsLoading: Boolean = false
    private var lastKnownIsPlaying: Boolean = false
    private var isDragging = false
    private var lastSeekTime = 0L
    private var totalDuration = 0f
    private var lastKnownMode = 0
    private var lastKnownCurrentSec = 0f

    private val scrubScope = CoroutineScope(Dispatchers.Main + SupervisorJob())
    private var networkScrubStrip: ScrubStrip? = null
    private var localScrubRetriever: MediaMetadataRetriever? = null
    private var localScrubJob: Job? = null
    private var networkScrubJob: Job? = null

    private val playlistListener =
        object : PlaylistQueueManager.Listener {
            override fun onQueueChanged() {
                activity.runOnUiThread { updatePlaylistVisibility() }
            }

            override fun onItemChanged(
                item: PlaylistItem?,
                index: Int,
            ) {
                activity.runOnUiThread { updatePlaylistVisibility() }
            }

            override fun onModeChanged(mode: PlaybackMode) {}
        }

    companion object {
        const val MIN_INTERACTIVE_BUTTON_DP = 72f
        const val PRIMARY_INTERACTIVE_BUTTON_DP = 96f
        const val LOCAL_SCRUB_WIDTH = 320
        const val LOCAL_SCRUB_HEIGHT = 180
        const val SEEK_BAR_MAX = 10000

        internal fun formatPlaybackTime(
            seconds: Float,
            totalDuration: Float = 0f,
        ): String {
            val total = seconds.toInt().coerceAtLeast(0)
            val hrs = total / 3600
            val mins = (total % 3600) / 60
            val secs = total % 60
            return if (totalDuration >= 3600f || hrs > 0) {
                String.format("%02d:%02d:%02d", hrs, mins, secs)
            } else {
                String.format("%02d:%02d", mins, secs)
            }
        }
    }

    fun hasOpenPopup(): Boolean = popupCoordinator.hasOpenPopup

    fun dismissOpenPopup(): Boolean {
        if (popupCoordinator.dismiss()) {
            popupContainer.removeAllViews()
            popupContainer.visibility = View.GONE
            currentPopupView = null
            highlightActiveButton(null)
            return true
        }
        return false
    }

    private fun toggleMenu(type: ControlsMenuType) {
        val opened = popupCoordinator.toggleMenu(type)
        if (!opened) {
            popupContainer.removeAllViews()
            popupContainer.visibility = View.GONE
            currentPopupView = null
            highlightActiveButton(null)
            return
        }
        popupContainer.removeAllViews()
        val view =
            when (type) {
                ControlsMenuType.FORMAT_3D -> createFormat3dModal()
                ControlsMenuType.SCREEN -> createScreenModal()
                ControlsMenuType.ENVIRONMENT -> createEnvironmentModal()
                ControlsMenuType.SUBTITLES -> createSubtitlesModal()
                ControlsMenuType.AUDIO -> createAudioModal()
                ControlsMenuType.SPEED -> createSpeedModal()
                ControlsMenuType.VOLUME -> createVolumeModal()
                ControlsMenuType.PLAYLIST -> createPlaylistModal()
            }
        currentPopupView = view
        highlightActiveButton(type)
        popupContainer.addView(
            view,
            FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.MATCH_PARENT,
            ),
        )
        popupContainer.visibility = View.VISIBLE
    }

    private fun highlightActiveButton(activeType: ControlsMenuType?) {
        if (::btnFormat.isInitialized) {
            btnFormat.style = if (activeType == ControlsMenuType.FORMAT_3D) VoidButtonStyle.ACTIVE else VoidButtonStyle.SECONDARY
        }
        if (::btnScreen.isInitialized) {
            btnScreen.style = if (activeType == ControlsMenuType.SCREEN) VoidButtonStyle.ACTIVE else VoidButtonStyle.SECONDARY
        }
        if (::btnEnvironment.isInitialized) {
            btnEnvironment.style = if (activeType == ControlsMenuType.ENVIRONMENT) VoidButtonStyle.ACTIVE else VoidButtonStyle.SECONDARY
        }
        if (::btnQueue.isInitialized) {
            btnQueue.style = if (activeType == ControlsMenuType.PLAYLIST) VoidButtonStyle.ACTIVE else VoidButtonStyle.SECONDARY
        }
        if (::btnSubtitles.isInitialized) {
            btnSubtitles.style = if (activeType == ControlsMenuType.SUBTITLES) VoidButtonStyle.ACTIVE else VoidButtonStyle.SECONDARY
        }
        if (::btnAudio.isInitialized) {
            btnAudio.style = if (activeType == ControlsMenuType.AUDIO) VoidButtonStyle.ACTIVE else VoidButtonStyle.SECONDARY
        }
        if (::btnSpeed.isInitialized) {
            val isActive = activeType == ControlsMenuType.SPEED
            btnSpeed.background =
                GradientDrawable().apply {
                    setColor(if (isActive) VoidTheme.colorAccent else VoidTheme.colorSurface)
                    cornerRadius = VoidTheme.dp(uiContext, 36f)
                    setStroke(
                        VoidTheme.dpToPx(uiContext, 1.5f),
                        if (isActive) VoidTheme.colorAccent else VoidTheme.colorBorder,
                    )
                }
            btnSpeed.setTextColor(if (isActive) VoidTheme.colorBackground else VoidTheme.colorText)
        }
        if (::btnVolume.isInitialized) {
            btnVolume.style = if (activeType == ControlsMenuType.VOLUME) VoidButtonStyle.ACTIVE else VoidButtonStyle.SECONDARY
        }
    }

    private fun createFormat3dModal(): View {
        val currentSource = activity.currentPlaybackSource
        val currentMode = activity.nativeGet3DMode()
        val meta = activity.currentMediaMetadata
        val detectedMode = meta?.format3dIndex
        val confidence = meta?.detectionConfidence ?: 4
        val currentFov =
            currentSource?.let { src -> activity.fisheyeFovStore.get(src.historyKey()) }
                ?: FisheyeFovPreferenceStore.DEFAULT_FOV
        return ScreenFormatModal(
            context = uiContext,
            currentMode = currentMode,
            detectedMode = detectedMode,
            detectionConfidence = confidence,
            isSwapEyes = { activity.nativeGetSwapEyes() },
            onToggleSwapEyes = { activity.nativeToggleSwapEyes() != 0 },
            isMonoView = { activity.nativeGetMonoView() },
            onToggleMonoView = { activity.nativeToggleMonoView() },
            currentFisheyeFov = currentFov,
            onFisheyeFovSelected = { fov ->
                activity.nativeSetFisheyeFov(fov)
                currentSource?.let { src ->
                    activity.fisheyeFovStore.set(src.historyKey(), fov)
                }
            },
            onModeSelected = { mode ->
                activity.nativeSetScreenMode(mode)
                currentSource?.let { src ->
                    activity.format3dStore.set(src.historyKey(), mode)
                }
                lastKnownMode = mode
                dismissOpenPopup()
            },
            onUseAutoDetection = {
                activity.nativeSetScreenModeOverride(-1)
                currentSource?.let { src ->
                    activity.format3dStore.clear(src.historyKey())
                }
                if (detectedMode != null && ScreenFormatCatalog.isValid(detectedMode)) {
                    activity.nativeSetScreenMode(detectedMode)
                    lastKnownMode = detectedMode
                }
                dismissOpenPopup()
            },
            onDismiss = { dismissOpenPopup() },
        )
    }

    private fun createScreenModal(): View {
        val currentEnv = activity.environmentStore.getActiveEnvironment()
        val currentT = activity.screenTransformStore.get(currentEnv)
        val screenPrefs = activity.screenPreferencesStore
        return ScreenSettingsModal(
            context = uiContext,
            currentScaleX = currentT.scaleX,
            currentDistanceZ = currentT.posZ,
            curvature = screenPrefs.getCurvature(),
            aspect = screenPrefs.getAspect(),
            isBedMode = screenPrefs.isBedMode(),
            onScaleSelected = { scaleX ->
                val t = activity.screenTransformStore.get(currentEnv)
                val scaleY = scaleX * (9.0f / 16.0f)
                activity.nativeSetScreenTransform(t.posX, t.posY, t.posZ, scaleX, scaleY)
                activity.screenTransformStore.save(currentEnv, t.posX, t.posY, t.posZ, scaleX, scaleY)
            },
            onDistanceSelected = { posZ ->
                val t = activity.screenTransformStore.get(currentEnv)
                activity.nativeSetScreenTransform(t.posX, t.posY, posZ, t.scaleX, t.scaleY)
                activity.screenTransformStore.save(currentEnv, t.posX, t.posY, posZ, t.scaleX, t.scaleY)
            },
            onCurvatureSelected = { curvature ->
                screenPrefs.setCurvature(curvature)
                activity.nativeSetScreenCurvature(curvature.value)
                activity.setBrowserGeometryMode(curvature != ScreenPreferencesStore.Curvature.FLAT)
            },
            onAspectSelected = { width, height ->
                screenPrefs.setAspect(width, height).also { aspect ->
                    activity.nativeSetScreenAspect(aspect.width, aspect.height)
                }
            },
            onBedModeToggled = { bedMode ->
                screenPrefs.setBedMode(bedMode)
                activity.nativeSetBedMode(bedMode)
            },
            onRecenter = {
                activity.recenterAndResetScreen()
                dismissOpenPopup()
            },
            onDismiss = { dismissOpenPopup() },
        )
    }

    private fun createEnvironmentModal(): View {
        val currentEnv = activity.environmentStore.getActiveEnvironment()
        return EnvironmentSelectorModal(
            context = uiContext,
            activeEnvironmentId = currentEnv,
            onEnvironmentSelected = { envId ->
                activity.setVirtualEnvironment(envId)
                dismissOpenPopup()
            },
            onResetAnchor = {
                activity.recenterAndResetScreen()
            },
            onImportEnvironment = {
                VRActivity.openEnvironmentFilePicker(activity)
            },
            onDismiss = { dismissOpenPopup() },
        )
    }

    private fun createSubtitlesModal(): View {
        val trackCount = activity.nativeGetSubtitleTrackCount()
        val currentTrack = activity.nativeGetSubtitleTrack()
        val currentOffsetMs = activity.nativeGetSubtitleOffsetMs()
        val wire = activity.nativeGetSubtitleTrackInfoWire()
        val trackItems =
            parseSubtitleWire(
                wire = wire,
                trackCount = trackCount,
                fallbackTracks = activity.currentMediaMetadata?.subtitleTracks ?: emptyList(),
            )
        return SubtitleSelectionModal(
            context = uiContext,
            trackCount = trackCount,
            currentTrack = currentTrack,
            currentOffsetMs = currentOffsetMs,
            onTrackSelected = { trackIndex ->
                activity.nativeSetSubtitleTrack(trackIndex)
            },
            onOffsetChanged = { offsetMs ->
                activity.nativeSetSubtitleOffsetMs(offsetMs)
            },
            onDismiss = { dismissOpenPopup() },
            trackItems = trackItems,
        )
    }

    private fun createAudioModal(): View {
        var tracks = activity.currentMediaMetadata?.audioTracks ?: emptyList()
        if (tracks.isEmpty()) {
            val wire = activity.nativeGetAudioTrackInfoWire()
            if (!wire.isNullOrBlank()) {
                tracks = parseAudioWire(wire)
            }
        }
        return AudioTrackModal(
            context = uiContext,
            tracks = tracks,
            activeOrdinal = activity.currentAudioTrackOrdinal,
            onTrackSelected = { ordinal ->
                activity.switchAudioTrack(ordinal)
                dismissOpenPopup()
            },
            onDismiss = { dismissOpenPopup() },
        )
    }

    private fun createSpeedModal(): View {
        return SpeedMenuModal(
            context = uiContext,
            currentSpeed = currentSpeed,
            onSpeedSelected = { speed ->
                currentSpeed = speed
                activity.nativeSetSpeed(speed)
                updateSpeedButtonLabel(speed)
            },
            onDismiss = { dismissOpenPopup() },
        )
    }

    private fun createVolumeModal(): View {
        return VolumeMenuModal(
            context = uiContext,
            currentVolume = currentVolume,
            onVolumeChanged = { volume ->
                currentVolume = volume
                activity.nativeSetVolume(volume)
            },
            onDismiss = { dismissOpenPopup() },
        )
    }

    private fun createPlaylistModal(): View {
        return PlaylistModal(
            context = uiContext,
            queueManager = activity.playlistQueueManager,
            onPlayIndex = { index ->
                activity.playlistQueueManager.skipTo(index)
                dismissOpenPopup()
            },
            onDismiss = { dismissOpenPopup() },
        )
    }

    private fun formatSpeedText(speed: Float): String {
        return if (speed == speed.toInt().toFloat()) {
            "${speed.toInt()}×"
        } else {
            val formatted = String.format(java.util.Locale.US, "%.2f", speed).trimEnd('0').trimEnd('.')
            "$formatted×"
        }
    }

    private fun TextView.setTextIfChanged(newText: CharSequence): Boolean {
        if (text?.toString() != newText.toString()) {
            text = newText
            return true
        }
        return false
    }

    private fun updateSpeedButtonLabel(speed: Float) {
        if (::btnSpeed.isInitialized) {
            btnSpeed.setTextIfChanged(formatSpeedText(speed))
        }
    }

    data class ControlsUiSnapshot(
        val title: String,
        val currentSec: Float,
        val totalSec: Float,
        val speed: Float,
        val volume: Float,
        val isLoading: Boolean,
        val isPlaying: Boolean,
    )

    fun snapshotUiState(): ControlsUiSnapshot =
        ControlsUiSnapshot(
            title = lastKnownTitle,
            currentSec = lastKnownCurrentSec,
            totalSec = totalDuration,
            speed = currentSpeed,
            volume = currentVolume,
            isLoading = lastKnownIsLoading,
            isPlaying = lastKnownIsPlaying,
        )

    fun restoreUiState(snapshot: ControlsUiSnapshot) {
        currentSpeed = snapshot.speed
        currentVolume = snapshot.volume
        updateSpeedButtonLabel(snapshot.speed)
        if (snapshot.title.isNotEmpty()) {
            updateTitle(snapshot.title)
        }
        updateProgress(snapshot.currentSec, snapshot.totalSec)
        updateMediaState(snapshot.isLoading, snapshot.isPlaying)
    }

    fun updateTitle(title: String) {
        lastKnownTitle = title
        if (::titleLabel.isInitialized) {
            titleLabel.setTextIfChanged(title)
        }
    }

    /** Active while the second screen is open or waiting for its source; a click then closes or cancels it. */
    fun updateSecondScreenButton() {
        if (!::btnSecondScreen.isInitialized) return
        val engaged = activity.secondScreenOpen || activity.secondScreenPickPending
        btnSecondScreen.style = if (engaged) VoidButtonStyle.ACTIVE else VoidButtonStyle.SECONDARY
        btnSecondScreen.contentDescription =
            uiContext.getString(
                if (activity.secondScreenOpen) R.string.player_btn_second_screen_close else R.string.player_btn_second_screen_open,
            )
    }

    fun resetPlaybackState() {
        stopScrubPreview()
        dismissOpenPopup()
        lastKnownTitle = ""
        lastKnownIsLoading = false
        lastKnownIsPlaying = false
        if (::timeLabel.isInitialized) timeLabel.text = "00:00"
        if (::totalTimeLabel.isInitialized) totalTimeLabel.text = "00:00"
        if (::titleLabel.isInitialized) titleLabel.text = ""
        if (::scrubTooltip.isInitialized) {
            scrubTooltip.visibility = View.GONE
        }
        if (::seekBar.isInitialized) {
            seekBar.progress = 0
            seekBar.secondaryProgress = 0
        }
        totalDuration = 0f
        lastKnownCurrentSec = 0f
        if (::btnPlayPause.isInitialized) {
            btnPlayPause.setImageResource(R.drawable.icon_play)
        }
        if (::loadingSpinner.isInitialized) {
            loadingSpinner.visibility = View.GONE
        }
        viewCache.reset()
    }

    fun updateProgress(
        currentSec: Float,
        totalSec: Float,
    ) {
        totalDuration = totalSec
        lastKnownCurrentSec = currentSec
        if (!isDragging && totalSec > 0 && (System.currentTimeMillis() - lastSeekTime > 800)) {
            val progress = ((currentSec / totalSec) * SEEK_BAR_MAX).toInt()
            if (::seekBar.isInitialized && viewCache.shouldWriteProgress(progress)) {
                seekBar.progress = progress
            }
            val timeText = formatTime(currentSec)
            if (::timeLabel.isInitialized && viewCache.shouldWriteTime(timeText)) {
                timeLabel.text = timeText
            }
        }
        if (::totalTimeLabel.isInitialized) {
            val totalTimeText = formatTime(totalSec)
            if (viewCache.shouldWriteTotalTime(totalTimeText)) {
                totalTimeLabel.text = totalTimeText
            }
        }
        lastKnownMode = activity.nativeGet3DMode()
    }

    fun updateBufferedProgress(bufferedAheadSec: Float) {
        if (!::seekBar.isInitialized || totalDuration <= 0f) return
        val bufferedEndSec = (lastKnownCurrentSec + bufferedAheadSec).coerceAtMost(totalDuration)
        seekBar.secondaryProgress = ((bufferedEndSec / totalDuration) * SEEK_BAR_MAX).toInt().coerceIn(0, SEEK_BAR_MAX)
    }

    fun onDebugStatsFlagChanged(enabled: Boolean) {
        if (::btnDebugStats.isInitialized) {
            btnDebugStats.visibility = if (enabled) View.VISIBLE else View.GONE
        }
    }

    fun onThermalStateChanged(state: ThermalMonitor.ThermalState) {
        if (!::thermalIcon.isInitialized || !::thermalLabel.isInitialized) return
        when (state.level) {
            ThermalMonitor.ThermalLevel.NORMAL,
            ThermalMonitor.ThermalLevel.LIGHT,
            -> {
                thermalIcon.visibility = View.GONE
                thermalLabel.visibility = View.GONE
            }
            ThermalMonitor.ThermalLevel.MODERATE -> {
                val color = android.graphics.Color.parseColor("#FFCC00")
                thermalIcon.visibility = View.VISIBLE
                thermalIcon.setColorFilter(color)
                thermalLabel.visibility = View.VISIBLE
                thermalLabel.text = uiContext.getString(R.string.thermal_level_moderate)
                thermalLabel.setTextColor(color)
            }
            ThermalMonitor.ThermalLevel.SEVERE -> {
                val color = android.graphics.Color.parseColor("#FF8800")
                thermalIcon.visibility = View.VISIBLE
                thermalIcon.setColorFilter(color)
                thermalLabel.visibility = View.VISIBLE
                thermalLabel.text = uiContext.getString(R.string.thermal_level_severe)
                thermalLabel.setTextColor(color)
            }
            ThermalMonitor.ThermalLevel.CRITICAL,
            ThermalMonitor.ThermalLevel.SHUTDOWN,
            -> {
                val color = android.graphics.Color.parseColor("#FF3333")
                thermalIcon.visibility = View.VISIBLE
                thermalIcon.setColorFilter(color)
                thermalLabel.visibility = View.VISIBLE
                thermalLabel.text = uiContext.getString(R.string.thermal_level_critical)
                thermalLabel.setTextColor(color)
            }
        }
    }

    fun updateQualityBadge(
        level: String,
        reason: String,
    ) {
        if (!::qualityBadge.isInitialized) return
        when (level) {
            "ULTRA", "HIGH" -> {
                qualityBadge.visibility = View.GONE
            }
            "MEDIUM" -> {
                qualityBadge.visibility = View.VISIBLE
                qualityBadge.text = "AQ: MED"
                qualityBadge.setTextColor(Color.parseColor("#FFCC00"))
            }
            "LOW" -> {
                qualityBadge.visibility = View.VISIBLE
                qualityBadge.text = if (reason != "NONE") "AQ: LOW ($reason)" else "AQ: LOW"
                qualityBadge.setTextColor(Color.parseColor("#FF8800"))
            }
            "EMERGENCY" -> {
                qualityBadge.visibility = View.VISIBLE
                qualityBadge.text = if (reason != "NONE") "AQ: CRIT ($reason)" else "AQ: CRIT"
                qualityBadge.setTextColor(Color.parseColor("#FF3333"))
            }
            else -> {
                qualityBadge.visibility = View.GONE
            }
        }
    }

    fun updateMediaState(
        isLoading: Boolean,
        isPlaying: Boolean,
    ) {
        lastKnownIsLoading = isLoading
        lastKnownIsPlaying = isPlaying
        val targetLoadingVisibility = if (isLoading) View.VISIBLE else View.GONE
        if (::loadingSpinner.isInitialized && loadingSpinner.visibility != targetLoadingVisibility) {
            loadingSpinner.visibility = targetLoadingVisibility
        }
        if (viewCache.shouldWritePlaying(isPlaying) && ::btnPlayPause.isInitialized) {
            btnPlayPause.setImageResource(if (isPlaying) R.drawable.icon_pause else R.drawable.icon_play)
        }
    }

    fun updatePlaylistVisibility() {
        val isPlaylistActive = activity.playlistQueueManager.currentPlaylist != null
        val vis = if (isPlaylistActive) View.VISIBLE else View.GONE
        if (::btnPrevious.isInitialized) btnPrevious.visibility = vis
        if (::btnNext.isInitialized) btnNext.visibility = vis
        if (::btnQueue.isInitialized) btnQueue.visibility = vis
    }

    private fun isSphereMode(mode: Int) = ScreenFormatCatalog.isSpherical(mode)

    private fun startScrubPreview() {
        if (!FeatureFlags.isEnabled(uiContext, FeatureFlags.Flag.SCRUB_PREVIEW)) return
        activity.nativeSetScrubOverlayVisible(true)
        when (val source = activity.currentPlaybackSource) {
            is PlaybackSource.Smb, is PlaybackSource.Sftp -> {
                networkScrubJob =
                    scrubScope.launch {
                        networkScrubStrip = NetworkThumbnailGenerator.getScrubStrip(uiContext, activity, source)
                        // The strip usually lands while the thumb is held still, and the preview was
                        // only drawn on the next progress change: draw the frame under the thumb now.
                        if (networkScrubStrip != null && isDragging && totalDuration > 0) {
                            updateScrubPreview((seekBar.progress.toFloat() / SEEK_BAR_MAX) * totalDuration)
                        }
                    }
            }
            is PlaybackSource.LocalFile -> {
                localScrubRetriever =
                    MediaMetadataRetriever().apply {
                        runCatching { setDataSource(source.path) }
                    }
            }
            else -> {}
        }
    }

    private fun updateScrubPreview(positionSeconds: Float) {
        networkScrubStrip?.let { strip ->
            if (isSphereMode(lastKnownMode)) {
                strip.bitmapAt(positionSeconds)?.let { bitmap ->
                    scrubPreview.visibility = View.VISIBLE
                    scrubPreview.setImageBitmap(bitmap)
                }
            } else {
                scrubPreview.visibility = View.GONE
                strip.rgbaAt(positionSeconds)?.let { rgba ->
                    activity.nativeUpdateScrubOverlay(rgba, strip.frameWidth, strip.frameHeight)
                }
            }
            return
        }
        val retriever = localScrubRetriever ?: return
        localScrubJob?.cancel()
        localScrubJob =
            scrubScope.launch {
                val bitmap =
                    withContext(Dispatchers.IO) {
                        runCatching {
                            val timeUs = (positionSeconds * 1_000_000).toLong()
                            if (android.os.Build.VERSION.SDK_INT >= 27) {
                                retriever.getScaledFrameAtTime(
                                    timeUs,
                                    MediaMetadataRetriever.OPTION_CLOSEST_SYNC,
                                    LOCAL_SCRUB_WIDTH,
                                    LOCAL_SCRUB_HEIGHT,
                                )
                            } else {
                                retriever.getFrameAtTime(timeUs, MediaMetadataRetriever.OPTION_CLOSEST_SYNC)
                            }
                        }.getOrNull()
                    }
                if (bitmap == null) return@launch
                if (isSphereMode(lastKnownMode)) {
                    scrubPreview.visibility = View.VISIBLE
                    scrubPreview.setImageBitmap(bitmap)
                } else {
                    scrubPreview.visibility = View.GONE
                    val argbBitmap =
                        if (bitmap.config == Bitmap.Config.ARGB_8888) {
                            bitmap
                        } else {
                            bitmap.copy(Bitmap.Config.ARGB_8888, false)
                        }
                    val buffer = ByteBuffer.allocate(argbBitmap.byteCount)
                    argbBitmap.copyPixelsToBuffer(buffer)
                    activity.nativeUpdateScrubOverlay(buffer.array(), argbBitmap.width, argbBitmap.height)
                }
            }
    }

    private fun stopScrubPreview() {
        activity.nativeSetScrubOverlayVisible(false)
        scrubPreview.visibility = View.GONE
        localScrubJob?.cancel()
        localScrubJob = null
        networkScrubJob?.cancel()
        networkScrubJob = null
        activity.nativeCancelScrubStrip()
        networkScrubStrip = null
        localScrubRetriever?.release()
        localScrubRetriever = null
    }

    private fun formatTime(seconds: Float): String = formatPlaybackTime(seconds, totalDuration)

    private fun updateTooltipPosition(progress: Int) {
        if (totalDuration <= 0f || !::scrubTooltip.isInitialized || !::seekBar.isInitialized) return
        val targetSec = (progress.toFloat() / SEEK_BAR_MAX) * totalDuration
        scrubTooltip.text = formatTime(targetSec)

        scrubTooltip.measure(
            View.MeasureSpec.makeMeasureSpec(0, View.MeasureSpec.UNSPECIFIED),
            View.MeasureSpec.makeMeasureSpec(0, View.MeasureSpec.UNSPECIFIED),
        )
        val tooltipWidth = if (scrubTooltip.width > 0) scrubTooltip.width else scrubTooltip.measuredWidth
        val trackWidth = seekBar.width - seekBar.paddingLeft - seekBar.paddingRight
        if (trackWidth > 0) {
            val thumbX = seekBar.paddingLeft + (progress.toFloat() / SEEK_BAR_MAX) * trackWidth
            val targetX = thumbX - (tooltipWidth / 2f)
            val maxX = (seekBar.width - tooltipWidth).toFloat().coerceAtLeast(0f)
            scrubTooltip.translationX = targetX.coerceIn(0f, maxX)
        }
    }

    override fun onAttachedToWindow() {
        super.onAttachedToWindow()
        val filter =
            android.content.IntentFilter().apply {
                addAction(android.content.Intent.ACTION_BATTERY_CHANGED)
                addAction(android.content.Intent.ACTION_TIME_TICK)
            }
        hudReceiver =
            object : android.content.BroadcastReceiver() {
                override fun onReceive(
                    ctx: android.content.Context,
                    intent: android.content.Intent,
                ) {
                    if (intent.action == android.content.Intent.ACTION_BATTERY_CHANGED) {
                        val level = intent.getIntExtra(android.os.BatteryManager.EXTRA_LEVEL, -1)
                        val scale = intent.getIntExtra(android.os.BatteryManager.EXTRA_SCALE, -1)
                        val status = intent.getIntExtra(android.os.BatteryManager.EXTRA_STATUS, -1)
                        val isCharging =
                            status == android.os.BatteryManager.BATTERY_STATUS_CHARGING ||
                                status == android.os.BatteryManager.BATTERY_STATUS_FULL

                        if (level >= 0 && scale > 0) {
                            val pct = (level * 100) / scale
                            lastKnownBatteryPercent = pct
                            lastKnownIsCharging = isCharging
                            if (::batteryLabel.isInitialized) batteryLabel.text = "$pct%"

                            val iconRes =
                                when {
                                    isCharging -> R.drawable.icon_battery_charging
                                    pct > 80 -> R.drawable.icon_battery_full
                                    pct > 40 -> R.drawable.icon_battery_medium
                                    pct > 15 -> R.drawable.icon_battery_low
                                    else -> R.drawable.icon_battery_empty
                                }
                            if (::batteryIcon.isInitialized) batteryIcon.setImageResource(iconRes)

                            val color =
                                if (!isCharging && pct <= 15) {
                                    android.graphics.Color.parseColor("#FF4444")
                                } else {
                                    VoidTheme.colorText
                                }
                            if (::batteryIcon.isInitialized) batteryIcon.setColorFilter(color)
                            if (::batteryLabel.isInitialized) batteryLabel.setTextColor(color)
                        }
                    } else if (intent.action == android.content.Intent.ACTION_TIME_TICK) {
                        val sdf = java.text.SimpleDateFormat("HH:mm", java.util.Locale.getDefault())
                        if (::clockLabel.isInitialized) clockLabel.text = sdf.format(java.util.Date())
                    }
                }
            }
        uiContext.registerReceiver(hudReceiver, filter)

        val sdf = java.text.SimpleDateFormat("HH:mm", java.util.Locale.getDefault())
        if (::clockLabel.isInitialized) clockLabel.text = sdf.format(java.util.Date())
        onThermalStateChanged(activity.thermalMonitor.currentState)
        activity.playlistQueueManager.addListener(playlistListener)
        updatePlaylistVisibility()
    }

    override fun onDetachedFromWindow() {
        super.onDetachedFromWindow()
        hudReceiver?.let { uiContext.unregisterReceiver(it) }
        activity.playlistQueueManager.removeListener(playlistListener)
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)

        val overlay =
            FrameLayout(uiContext).apply {
                layoutParams = ViewGroup.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT)
            }

        val minButtonPx = VoidTheme.dpToPx(uiContext, MIN_INTERACTIVE_BUTTON_DP)
        val primaryButtonPx = VoidTheme.dpToPx(uiContext, PRIMARY_INTERACTIVE_BUTTON_DP)
        val secondaryIconPx = minButtonPx

        // Popup Container: placed right above the player bar
        popupContainer =
            FrameLayout(uiContext).apply {
                layoutParams =
                    FrameLayout.LayoutParams(
                        FrameLayout.LayoutParams.MATCH_PARENT,
                        VoidTheme.dpToPx(uiContext, 540f),
                        Gravity.TOP or Gravity.CENTER_HORIZONTAL,
                    )
                visibility = View.GONE
                isClickable = true
                setOnClickListener { dismissOpenPopup() }
            }
        overlay.addView(popupContainer)

        // Single clean player bar (matching Figma node #122:673)
        val barPanel =
            LinearLayout(uiContext).apply {
                orientation = LinearLayout.VERTICAL
                gravity = Gravity.CENTER_HORIZONTAL
                clipChildren = false
                clipToPadding = false
                background =
                    GradientDrawable().apply {
                        setColor(VoidTheme.colorBackground)
                        cornerRadius = VoidTheme.dp(uiContext, 20f)
                        setStroke(VoidTheme.dpToPx(uiContext, 1.5f), VoidTheme.colorBorder)
                    }
                val padH = VoidTheme.dpToPx(uiContext, 28f)
                val padV = VoidTheme.dpToPx(uiContext, 16f)
                setPadding(padH, padV, padH, padV)
                layoutParams =
                    FrameLayout.LayoutParams(
                        VoidTheme.dpToPx(uiContext, 1280f),
                        FrameLayout.LayoutParams.WRAP_CONTENT,
                        Gravity.BOTTOM or Gravity.CENTER_HORIZONTAL,
                    ).apply {
                        bottomMargin = VoidTheme.dpToPx(uiContext, 16f)
                    }
            }

        // --- Row 1: Top (Stop, Title, Battery & Clock) ---
        val topRow =
            LinearLayout(uiContext).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
                layoutParams =
                    LinearLayout.LayoutParams(
                        LinearLayout.LayoutParams.MATCH_PARENT,
                        LinearLayout.LayoutParams.WRAP_CONTENT,
                    ).apply {
                        bottomMargin = VoidTheme.dpToPx(uiContext, 8f)
                    }
            }

        val btnClose =
            VoidIconButton(
                uiContext,
                R.drawable.icon_x,
                VoidButtonStyle.SECONDARY,
                isCircular = true,
                isTransparent = true,
            ).apply {
                val closeSize = VoidTheme.dpToPx(uiContext, 56f)
                minimumWidth = closeSize
                minimumHeight = closeSize
                layoutParams = LinearLayout.LayoutParams(closeSize, closeSize)
                contentDescription = uiContext.getString(R.string.player_btn_stop)
                setOnClickListener { activity.stopPlayback() }
            }
        topRow.addView(btnClose)

        titleLabel =
            TextView(uiContext).apply {
                text = ""
                typeface = VoidTheme.typefaceTitle
                textSize = 22f
                setTextColor(VoidTheme.colorText)
                maxLines = 1
                ellipsize = android.text.TextUtils.TruncateAt.END
                gravity = Gravity.START or Gravity.CENTER_VERTICAL
                layoutParams =
                    LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f).apply {
                        setMargins(VoidTheme.dpToPx(uiContext, 14f), 0, VoidTheme.dpToPx(uiContext, 14f), 0)
                    }
            }
        topRow.addView(titleLabel)

        val statusBadge =
            LinearLayout(uiContext).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
                background =
                    GradientDrawable().apply {
                        setColor(VoidTheme.colorSurface)
                        cornerRadius = VoidTheme.dp(uiContext, 16f)
                    }
                val padH = VoidTheme.dpToPx(uiContext, 14f)
                val padV = VoidTheme.dpToPx(uiContext, 8f)
                setPadding(padH, padV, padH, padV)
            }

        batteryIcon =
            ImageView(uiContext).apply {
                setImageResource(R.drawable.icon_battery_full)
                setColorFilter(VoidTheme.colorText)
                val iconSize = VoidTheme.dpToPx(uiContext, 28f)
                layoutParams =
                    LinearLayout.LayoutParams(iconSize, iconSize).apply {
                        rightMargin = VoidTheme.dpToPx(uiContext, 8f)
                    }
            }
        statusBadge.addView(batteryIcon)

        batteryLabel =
            TextView(uiContext).apply {
                text = "100%"
                typeface = VoidTheme.typefaceMono
                textSize = 18f
                setTextColor(VoidTheme.colorText)
                setPadding(0, 0, VoidTheme.dpToPx(uiContext, 14f), 0)
            }
        statusBadge.addView(batteryLabel)

        val clockIcon =
            ImageView(uiContext).apply {
                setImageResource(R.drawable.icon_clock)
                setColorFilter(VoidTheme.colorText)
                val iconSize = VoidTheme.dpToPx(uiContext, 28f)
                layoutParams =
                    LinearLayout.LayoutParams(iconSize, iconSize).apply {
                        rightMargin = VoidTheme.dpToPx(uiContext, 8f)
                    }
            }
        statusBadge.addView(clockIcon)

        clockLabel =
            TextView(uiContext).apply {
                text = "12:00"
                typeface = VoidTheme.typefaceMono
                textSize = 18f
                setTextColor(VoidTheme.colorText)
            }
        statusBadge.addView(clockLabel)

        thermalIcon =
            ImageView(uiContext).apply {
                setImageResource(R.drawable.icon_thermal)
                setColorFilter(VoidTheme.colorText)
                val iconSize = VoidTheme.dpToPx(uiContext, 28f)
                layoutParams =
                    LinearLayout.LayoutParams(iconSize, iconSize).apply {
                        leftMargin = VoidTheme.dpToPx(uiContext, 14f)
                        rightMargin = VoidTheme.dpToPx(uiContext, 8f)
                    }
                visibility = View.GONE
            }
        statusBadge.addView(thermalIcon)

        thermalLabel =
            TextView(uiContext).apply {
                text = ""
                typeface = VoidTheme.typefaceMono
                textSize = 18f
                setTextColor(VoidTheme.colorText)
                visibility = View.GONE
            }
        statusBadge.addView(thermalLabel)

        qualityBadge =
            TextView(uiContext).apply {
                text = ""
                typeface = VoidTheme.typefaceMono
                textSize = 16f
                setTextColor(VoidTheme.colorTextSecondary)
                visibility = View.GONE
                layoutParams =
                    LinearLayout.LayoutParams(
                        LinearLayout.LayoutParams.WRAP_CONTENT,
                        LinearLayout.LayoutParams.WRAP_CONTENT,
                    ).apply {
                        leftMargin = VoidTheme.dpToPx(uiContext, 12f)
                    }
            }
        statusBadge.addView(qualityBadge)

        topRow.addView(statusBadge)
        barPanel.addView(topRow)

        // --- Row 2: Timeline (Seek) ---
        val timelineRow =
            LinearLayout(uiContext).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
                clipChildren = false
                clipToPadding = false
                layoutParams =
                    LinearLayout.LayoutParams(
                        LinearLayout.LayoutParams.MATCH_PARENT,
                        LinearLayout.LayoutParams.WRAP_CONTENT,
                    ).apply {
                        bottomMargin = VoidTheme.dpToPx(uiContext, 12f)
                    }
            }

        timeLabel =
            TextView(uiContext).apply {
                text = "00:00"
                typeface = VoidTheme.typefaceMono
                textSize = 20f
                setTextColor(VoidTheme.colorText)
            }
        timelineRow.addView(timeLabel)

        val seekBarContainer =
            FrameLayout(uiContext).apply {
                layoutParams =
                    LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1.0f).apply {
                        setMargins(VoidTheme.dpToPx(uiContext, 16f), 0, VoidTheme.dpToPx(uiContext, 16f), 0)
                    }
                clipChildren = false
                clipToPadding = false
            }

        scrubTooltip =
            TextView(uiContext).apply {
                typeface = VoidTheme.typefaceMono
                textSize = 20f
                setTextColor(VoidTheme.colorText)
                gravity = Gravity.CENTER
                val padH = VoidTheme.dpToPx(uiContext, 10f)
                val padV = VoidTheme.dpToPx(uiContext, 4f)
                setPadding(padH, padV, padH, padV)
                background =
                    GradientDrawable().apply {
                        setColor(VoidTheme.colorSurfaceAlt)
                        cornerRadius = VoidTheme.dp(uiContext, 6f)
                        setStroke(VoidTheme.dpToPx(uiContext, 1.5f), VoidTheme.colorAccent)
                    }
                visibility = View.GONE
                layoutParams =
                    FrameLayout.LayoutParams(
                        FrameLayout.LayoutParams.WRAP_CONTENT,
                        FrameLayout.LayoutParams.WRAP_CONTENT,
                        Gravity.TOP or Gravity.START,
                    )
                translationY = -VoidTheme.dpToPx(uiContext, 38f).toFloat()
            }
        seekBarContainer.addView(scrubTooltip)

        seekBar =
            SeekBar(uiContext).apply {
                layoutParams =
                    FrameLayout.LayoutParams(
                        FrameLayout.LayoutParams.MATCH_PARENT,
                        FrameLayout.LayoutParams.WRAP_CONTENT,
                        Gravity.CENTER_VERTICAL,
                    )
                progressTintList = android.content.res.ColorStateList.valueOf(VoidTheme.colorAccent)
                thumbTintList = android.content.res.ColorStateList.valueOf(VoidTheme.colorAccent)
                max = SEEK_BAR_MAX
                progress = 0
                setOnSeekBarChangeListener(
                    object : SeekBar.OnSeekBarChangeListener {
                        override fun onProgressChanged(
                            p0: SeekBar?,
                            progress: Int,
                            fromUser: Boolean,
                        ) {
                            if (fromUser && totalDuration > 0) {
                                val target = (progress.toFloat() / SEEK_BAR_MAX) * totalDuration
                                val timeText = formatTime(target)
                                if (viewCache.shouldWriteTime(timeText)) {
                                    timeLabel.text = timeText
                                }
                                updateTooltipPosition(progress)
                                updateScrubPreview(target)
                            }
                        }

                        override fun onStartTrackingTouch(p0: SeekBar?) {
                            isDragging = true
                            scrubTooltip.visibility = View.VISIBLE
                            updateTooltipPosition(progress)
                            startScrubPreview()
                        }

                        override fun onStopTrackingTouch(p0: SeekBar?) {
                            isDragging = false
                            scrubTooltip.visibility = View.GONE
                            stopScrubPreview()
                            lastSeekTime = System.currentTimeMillis()
                            if (totalDuration > 0) {
                                val target = (progress.toFloat() / SEEK_BAR_MAX) * totalDuration
                                val timeText = formatTime(target)
                                if (viewCache.shouldWriteTime(timeText)) {
                                    timeLabel.text = timeText
                                }
                                activity.nativeSeekVideo(target)
                            }
                        }
                    },
                )
            }
        seekBarContainer.addView(seekBar)
        timelineRow.addView(seekBarContainer)

        totalTimeLabel =
            TextView(uiContext).apply {
                text = "00:00"
                typeface = VoidTheme.typefaceMono
                textSize = 20f
                setTextColor(VoidTheme.colorText)
            }
        timelineRow.addView(totalTimeLabel)
        barPanel.addView(timelineRow)

        // --- Row 3: Buttons (Left, Center, Right) ---
        val controlsRow =
            LinearLayout(uiContext).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
                layoutParams =
                    LinearLayout.LayoutParams(
                        LinearLayout.LayoutParams.MATCH_PARENT,
                        LinearLayout.LayoutParams.WRAP_CONTENT,
                    )
            }

        // Left Group: 3D format, Screen, Environment, Queue
        val leftGroup =
            LinearLayout(uiContext).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
            }

        btnFormat =
            VoidIconButton(
                uiContext,
                R.drawable.icon_3d_sbs,
                VoidButtonStyle.SECONDARY,
                isCircular = true,
                isTransparent = true,
            ).apply {
                minimumWidth = secondaryIconPx
                minimumHeight = secondaryIconPx
                layoutParams = LinearLayout.LayoutParams(secondaryIconPx, secondaryIconPx)
                contentDescription = uiContext.getString(R.string.player_btn_format)
                setOnClickListener { toggleMenu(ControlsMenuType.FORMAT_3D) }
            }
        leftGroup.addView(btnFormat)

        btnScreen =
            VoidIconButton(
                uiContext,
                R.drawable.icon_2d,
                VoidButtonStyle.SECONDARY,
                isCircular = true,
                isTransparent = true,
            ).apply {
                minimumWidth = secondaryIconPx
                minimumHeight = secondaryIconPx
                layoutParams =
                    LinearLayout.LayoutParams(secondaryIconPx, secondaryIconPx).apply {
                        leftMargin = VoidTheme.dpToPx(uiContext, 10f)
                    }
                contentDescription = uiContext.getString(R.string.player_btn_screen)
                setOnClickListener { toggleMenu(ControlsMenuType.SCREEN) }
            }
        leftGroup.addView(btnScreen)

        btnEnvironment =
            VoidIconButton(
                uiContext,
                R.drawable.icon_environment,
                VoidButtonStyle.SECONDARY,
                isCircular = true,
                isTransparent = true,
            ).apply {
                minimumWidth = secondaryIconPx
                minimumHeight = secondaryIconPx
                layoutParams =
                    LinearLayout.LayoutParams(secondaryIconPx, secondaryIconPx).apply {
                        leftMargin = VoidTheme.dpToPx(uiContext, 10f)
                    }
                contentDescription = uiContext.getString(R.string.player_btn_environment)
                setOnClickListener { toggleMenu(ControlsMenuType.ENVIRONMENT) }
            }
        leftGroup.addView(btnEnvironment)

        btnSecondScreen =
            VoidIconButton(
                uiContext,
                R.drawable.icon_second_screen,
                VoidButtonStyle.SECONDARY,
                isCircular = true,
                isTransparent = true,
            ).apply {
                minimumWidth = secondaryIconPx
                minimumHeight = secondaryIconPx
                layoutParams =
                    LinearLayout.LayoutParams(secondaryIconPx, secondaryIconPx).apply {
                        leftMargin = VoidTheme.dpToPx(uiContext, 10f)
                    }
                // The GLES fallback build has no second screen.
                visibility = if (BuildConfig.GRAPHICS_API == "VULKAN") View.VISIBLE else View.GONE
                setOnClickListener { activity.onSecondScreenButtonClicked() }
            }
        leftGroup.addView(btnSecondScreen)
        updateSecondScreenButton()

        btnQueue =
            VoidIconButton(
                uiContext,
                R.drawable.ic_view_list,
                VoidButtonStyle.SECONDARY,
                isCircular = true,
                isTransparent = true,
            ).apply {
                minimumWidth = secondaryIconPx
                minimumHeight = secondaryIconPx
                layoutParams =
                    LinearLayout.LayoutParams(secondaryIconPx, secondaryIconPx).apply {
                        leftMargin = VoidTheme.dpToPx(uiContext, 10f)
                    }
                contentDescription = uiContext.getString(R.string.player_btn_playlist)
                visibility = if (activity.playlistQueueManager.currentPlaylist != null) View.VISIBLE else View.GONE
                setOnClickListener { toggleMenu(ControlsMenuType.PLAYLIST) }
            }
        leftGroup.addView(btnQueue)

        controlsRow.addView(leftGroup)

        // Flexible spacer between left and center
        controlsRow.addView(
            View(uiContext).apply {
                layoutParams = LinearLayout.LayoutParams(0, 0, 1.0f)
            },
        )

        // Center Group: Previous, -10s, Play/Pause (96px), +10s, Next
        val centerGroup =
            LinearLayout(uiContext).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
            }

        btnPrevious =
            VoidIconButton(
                uiContext,
                R.drawable.icon_skip_back,
                VoidButtonStyle.SECONDARY,
                isCircular = true,
                isTransparent = true,
            ).apply {
                minimumWidth = secondaryIconPx
                minimumHeight = secondaryIconPx
                layoutParams =
                    LinearLayout.LayoutParams(secondaryIconPx, secondaryIconPx).apply {
                        rightMargin = VoidTheme.dpToPx(uiContext, 8f)
                    }
                contentDescription = uiContext.getString(R.string.player_btn_previous)
                visibility = if (activity.playlistQueueManager.currentPlaylist != null) View.VISIBLE else View.GONE
                setOnClickListener { activity.playlistQueueManager.playPrevious() }
            }
        centerGroup.addView(btnPrevious)

        val btnRewind =
            VoidIconButton(
                uiContext,
                R.drawable.icon_skip_back,
                VoidButtonStyle.SECONDARY,
                isCircular = true,
                isTransparent = true,
            ).apply {
                minimumWidth = secondaryIconPx
                minimumHeight = secondaryIconPx
                layoutParams = LinearLayout.LayoutParams(secondaryIconPx, secondaryIconPx)
                contentDescription = uiContext.getString(R.string.player_btn_rewind)
                setOnClickListener {
                    val newTarget = kotlin.math.max(0f, lastKnownCurrentSec - 10f)
                    activity.nativeSeekVideo(newTarget)
                }
            }
        centerGroup.addView(btnRewind)

        btnPlayPause =
            VoidIconButton(
                uiContext,
                R.drawable.icon_pause,
                VoidButtonStyle.PRIMARY,
                isCircular = true,
                isTransparent = true,
            ).apply {
                minimumWidth = primaryButtonPx
                minimumHeight = primaryButtonPx
                layoutParams =
                    LinearLayout.LayoutParams(primaryButtonPx, primaryButtonPx).apply {
                        leftMargin = VoidTheme.dpToPx(uiContext, 16f)
                        rightMargin = VoidTheme.dpToPx(uiContext, 16f)
                    }
                contentDescription = uiContext.getString(R.string.player_btn_play_pause)
                setOnClickListener { onPlayPause() }
            }
        centerGroup.addView(btnPlayPause)

        val btnForward =
            VoidIconButton(
                uiContext,
                R.drawable.icon_skip_forward,
                VoidButtonStyle.SECONDARY,
                isCircular = true,
                isTransparent = true,
            ).apply {
                minimumWidth = secondaryIconPx
                minimumHeight = secondaryIconPx
                layoutParams = LinearLayout.LayoutParams(secondaryIconPx, secondaryIconPx)
                contentDescription = uiContext.getString(R.string.player_btn_forward)
                setOnClickListener {
                    val newTarget = kotlin.math.min(totalDuration, lastKnownCurrentSec + 10f)
                    activity.nativeSeekVideo(newTarget)
                }
            }
        centerGroup.addView(btnForward)

        btnNext =
            VoidIconButton(
                uiContext,
                R.drawable.icon_skip_forward,
                VoidButtonStyle.SECONDARY,
                isCircular = true,
                isTransparent = true,
            ).apply {
                minimumWidth = secondaryIconPx
                minimumHeight = secondaryIconPx
                layoutParams =
                    LinearLayout.LayoutParams(secondaryIconPx, secondaryIconPx).apply {
                        leftMargin = VoidTheme.dpToPx(uiContext, 8f)
                    }
                contentDescription = uiContext.getString(R.string.player_btn_next)
                visibility = if (activity.playlistQueueManager.currentPlaylist != null) View.VISIBLE else View.GONE
                setOnClickListener { activity.playlistQueueManager.playNext() }
            }
        centerGroup.addView(btnNext)

        controlsRow.addView(centerGroup)

        // Flexible spacer between center and right
        controlsRow.addView(
            View(uiContext).apply {
                layoutParams = LinearLayout.LayoutParams(0, 0, 1.0f)
            },
        )

        // Right Group: Subtitles, Audio, Speed, Volume, Stats
        val rightGroup =
            LinearLayout(uiContext).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
            }

        btnSubtitles =
            VoidIconButton(
                uiContext,
                R.drawable.icon_subtitles,
                VoidButtonStyle.SECONDARY,
                isCircular = true,
                isTransparent = true,
            ).apply {
                minimumWidth = secondaryIconPx
                minimumHeight = secondaryIconPx
                layoutParams = LinearLayout.LayoutParams(secondaryIconPx, secondaryIconPx)
                contentDescription = uiContext.getString(R.string.player_btn_subtitles)
                setOnClickListener { toggleMenu(ControlsMenuType.SUBTITLES) }
            }
        rightGroup.addView(btnSubtitles)

        btnAudio =
            VoidIconButton(
                uiContext,
                R.drawable.ic_audio,
                VoidButtonStyle.SECONDARY,
                isCircular = true,
                isTransparent = true,
            ).apply {
                minimumWidth = secondaryIconPx
                minimumHeight = secondaryIconPx
                layoutParams =
                    LinearLayout.LayoutParams(secondaryIconPx, secondaryIconPx).apply {
                        leftMargin = VoidTheme.dpToPx(uiContext, 10f)
                    }
                contentDescription = uiContext.getString(R.string.player_btn_audio)
                setOnClickListener { toggleMenu(ControlsMenuType.AUDIO) }
            }
        rightGroup.addView(btnAudio)

        btnSpeed =
            TextView(uiContext).apply {
                minimumWidth = secondaryIconPx
                minimumHeight = secondaryIconPx
                layoutParams =
                    LinearLayout.LayoutParams(secondaryIconPx, secondaryIconPx).apply {
                        leftMargin = VoidTheme.dpToPx(uiContext, 10f)
                    }
                gravity = Gravity.CENTER
                typeface = VoidTheme.typefaceMono
                textSize = 18f
                setTextColor(VoidTheme.colorText)
                text = formatSpeedText(currentSpeed)
                contentDescription = uiContext.getString(R.string.player_btn_speed)
                background =
                    GradientDrawable().apply {
                        setColor(VoidTheme.colorSurface)
                        cornerRadius = VoidTheme.dp(uiContext, 36f)
                        setStroke(VoidTheme.dpToPx(uiContext, 1.5f), VoidTheme.colorBorder)
                    }
                isClickable = true
                isFocusable = true
                setOnClickListener { toggleMenu(ControlsMenuType.SPEED) }
            }
        rightGroup.addView(btnSpeed)

        btnVolume =
            VoidIconButton(
                uiContext,
                R.drawable.icon_volume_2,
                VoidButtonStyle.SECONDARY,
                isCircular = true,
                isTransparent = true,
            ).apply {
                minimumWidth = secondaryIconPx
                minimumHeight = secondaryIconPx
                layoutParams =
                    LinearLayout.LayoutParams(secondaryIconPx, secondaryIconPx).apply {
                        leftMargin = VoidTheme.dpToPx(uiContext, 10f)
                    }
                contentDescription = uiContext.getString(R.string.player_btn_volume)
                setOnClickListener { toggleMenu(ControlsMenuType.VOLUME) }
            }
        rightGroup.addView(btnVolume)

        btnDebugStats =
            VoidIconButton(
                uiContext,
                R.drawable.icon_stats,
                VoidButtonStyle.SECONDARY,
                isCircular = true,
                isTransparent = true,
            ).apply {
                minimumWidth = secondaryIconPx
                minimumHeight = secondaryIconPx
                layoutParams =
                    LinearLayout.LayoutParams(secondaryIconPx, secondaryIconPx).apply {
                        leftMargin = VoidTheme.dpToPx(uiContext, 10f)
                    }
                contentDescription = uiContext.getString(R.string.player_btn_debug_stats)
                visibility = if (activity.isDebugStatsEnabled) View.VISIBLE else View.GONE
                setOnClickListener { activity.cycleDebugStatsMode() }
            }
        rightGroup.addView(btnDebugStats)

        controlsRow.addView(rightGroup)
        barPanel.addView(controlsRow)

        overlay.addView(barPanel)

        loadingSpinner =
            ProgressBar(uiContext).apply {
                indeterminateTintList = android.content.res.ColorStateList.valueOf(VoidTheme.colorAccent)
                visibility = View.GONE
            }
        overlay.addView(
            loadingSpinner,
            FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.CENTER,
            ),
        )

        scrubPreview =
            ImageView(uiContext).apply {
                scaleType = ImageView.ScaleType.FIT_CENTER
                setBackgroundColor(VoidTheme.colorSurface)
                visibility = View.GONE
            }
        overlay.addView(
            scrubPreview,
            FrameLayout.LayoutParams(
                VoidTheme.dpToPx(uiContext, 160f),
                VoidTheme.dpToPx(uiContext, 90f),
                Gravity.TOP or Gravity.CENTER_HORIZONTAL,
            ).apply {
                topMargin = VoidTheme.dpToPx(uiContext, 8f)
            },
        )

        setContentView(overlay)
        window?.setLayout(android.view.ViewGroup.LayoutParams.MATCH_PARENT, android.view.ViewGroup.LayoutParams.MATCH_PARENT)
        window?.setBackgroundDrawable(android.graphics.drawable.ColorDrawable(android.graphics.Color.TRANSPARENT))
    }

    fun updatePassthroughState(enabled: Boolean) {
        val passthroughSupported = activity.nativeIsPassthroughSupported()
        btnPassthrough?.style =
            when {
                !passthroughSupported -> VoidButtonStyle.DISABLED
                enabled -> VoidButtonStyle.ACTIVE
                else -> VoidButtonStyle.SECONDARY
            }
    }
}
