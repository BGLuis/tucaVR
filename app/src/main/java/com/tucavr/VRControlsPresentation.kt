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
import com.tucavr.controls.ControlsCenterButtons
import com.tucavr.controls.ControlsLeftButtons
import com.tucavr.controls.ControlsRightButtons
import com.tucavr.controls.ControlsTimelineRow
import com.tucavr.controls.ControlsTopRow
import com.tucavr.controls.createControlsButtonsRow
import com.tucavr.controls.createControlsCenterButtons
import com.tucavr.controls.createControlsLeftButtons
import com.tucavr.controls.createControlsRightButtons
import com.tucavr.controls.createControlsTimelineRow
import com.tucavr.controls.createControlsTopRow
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
    private lateinit var topRow: ControlsTopRow
    private lateinit var timelineRow: ControlsTimelineRow
    private lateinit var leftButtons: ControlsLeftButtons
    private lateinit var centerButtons: ControlsCenterButtons
    private lateinit var rightButtons: ControlsRightButtons

    private var hudReceiver: android.content.BroadcastReceiver? = null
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

    private val seekBarListener =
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
                        timelineRow.timeLabel.text = timeText
                    }
                    updateTooltipPosition(progress)
                    updateScrubPreview(target)
                }
            }

            override fun onStartTrackingTouch(p0: SeekBar?) {
                isDragging = true
                timelineRow.scrubTooltip.visibility = View.VISIBLE
                updateTooltipPosition(timelineRow.seekBar.progress)
                startScrubPreview()
            }

            override fun onStopTrackingTouch(p0: SeekBar?) {
                isDragging = false
                timelineRow.scrubTooltip.visibility = View.GONE
                stopScrubPreview()
                lastSeekTime = System.currentTimeMillis()
                if (totalDuration > 0) {
                    val target = (timelineRow.seekBar.progress.toFloat() / SEEK_BAR_MAX) * totalDuration
                    val timeText = formatTime(target)
                    if (viewCache.shouldWriteTime(timeText)) {
                        timelineRow.timeLabel.text = timeText
                    }
                    activity.nativeSeekVideo(target)
                }
            }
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
        if (::leftButtons.isInitialized) {
            leftButtons.btnFormat.style =
                if (activeType == ControlsMenuType.FORMAT_3D) VoidButtonStyle.ACTIVE else VoidButtonStyle.SECONDARY
            leftButtons.btnScreen.style = if (activeType == ControlsMenuType.SCREEN) VoidButtonStyle.ACTIVE else VoidButtonStyle.SECONDARY
            leftButtons.btnEnvironment.style =
                if (activeType == ControlsMenuType.ENVIRONMENT) VoidButtonStyle.ACTIVE else VoidButtonStyle.SECONDARY
            leftButtons.btnQueue.style = if (activeType == ControlsMenuType.PLAYLIST) VoidButtonStyle.ACTIVE else VoidButtonStyle.SECONDARY
        }
        if (::rightButtons.isInitialized) {
            rightButtons.btnSubtitles.style =
                if (activeType == ControlsMenuType.SUBTITLES) VoidButtonStyle.ACTIVE else VoidButtonStyle.SECONDARY
            rightButtons.btnAudio.style = if (activeType == ControlsMenuType.AUDIO) VoidButtonStyle.ACTIVE else VoidButtonStyle.SECONDARY
            val isActive = activeType == ControlsMenuType.SPEED
            rightButtons.btnSpeed.background =
                GradientDrawable().apply {
                    setColor(if (isActive) VoidTheme.colorAccent else VoidTheme.colorSurface)
                    cornerRadius = VoidTheme.dp(uiContext, 36f)
                    setStroke(
                        VoidTheme.dpToPx(uiContext, 1.5f),
                        if (isActive) VoidTheme.colorAccent else VoidTheme.colorBorder,
                    )
                }
            rightButtons.btnSpeed.setTextColor(if (isActive) VoidTheme.colorBackground else VoidTheme.colorText)
            rightButtons.btnVolume.style = if (activeType == ControlsMenuType.VOLUME) VoidButtonStyle.ACTIVE else VoidButtonStyle.SECONDARY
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
        if (::rightButtons.isInitialized) {
            rightButtons.btnSpeed.setTextIfChanged(formatSpeedText(speed))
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
        if (::topRow.isInitialized) {
            topRow.titleLabel.setTextIfChanged(title)
        }
    }

    /** Active while the second screen is open or waiting for its source; a click then closes or cancels it. */
    fun updateSecondScreenButton() {
        if (!::leftButtons.isInitialized) return
        val engaged = activity.secondScreenOpen || activity.secondScreenPickPending
        leftButtons.btnSecondScreen.style = if (engaged) VoidButtonStyle.ACTIVE else VoidButtonStyle.SECONDARY
        leftButtons.btnSecondScreen.contentDescription =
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
        if (::timelineRow.isInitialized) timelineRow.timeLabel.text = "00:00"
        if (::timelineRow.isInitialized) timelineRow.totalTimeLabel.text = "00:00"
        if (::topRow.isInitialized) topRow.titleLabel.text = ""
        if (::timelineRow.isInitialized) {
            timelineRow.scrubTooltip.visibility = View.GONE
            timelineRow.seekBar.progress = 0
            timelineRow.seekBar.secondaryProgress = 0
        }
        totalDuration = 0f
        lastKnownCurrentSec = 0f
        if (::centerButtons.isInitialized) {
            centerButtons.btnPlayPause.setImageResource(R.drawable.icon_play)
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
            if (::timelineRow.isInitialized && viewCache.shouldWriteProgress(progress)) {
                timelineRow.seekBar.progress = progress
            }
            val timeText = formatTime(currentSec)
            if (::timelineRow.isInitialized && viewCache.shouldWriteTime(timeText)) {
                timelineRow.timeLabel.text = timeText
            }
        }
        if (::timelineRow.isInitialized) {
            val totalTimeText = formatTime(totalSec)
            if (viewCache.shouldWriteTotalTime(totalTimeText)) {
                timelineRow.totalTimeLabel.text = totalTimeText
            }
        }
        lastKnownMode = activity.nativeGet3DMode()
    }

    fun updateBufferedProgress(bufferedAheadSec: Float) {
        if (!::timelineRow.isInitialized || totalDuration <= 0f) return
        val bufferedEndSec = (lastKnownCurrentSec + bufferedAheadSec).coerceAtMost(totalDuration)
        timelineRow.seekBar.secondaryProgress = ((bufferedEndSec / totalDuration) * SEEK_BAR_MAX).toInt().coerceIn(0, SEEK_BAR_MAX)
    }

    fun onDebugStatsFlagChanged(enabled: Boolean) {
        if (::rightButtons.isInitialized) {
            rightButtons.btnDebugStats.visibility = if (enabled) View.VISIBLE else View.GONE
        }
    }

    fun onThermalStateChanged(state: ThermalMonitor.ThermalState) {
        if (!::topRow.isInitialized) return
        val thermalIcon = topRow.thermalIcon
        val thermalLabel = topRow.thermalLabel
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
        if (!::topRow.isInitialized) return
        val qualityBadge = topRow.qualityBadge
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
        if (viewCache.shouldWritePlaying(isPlaying) && ::centerButtons.isInitialized) {
            centerButtons.btnPlayPause.setImageResource(if (isPlaying) R.drawable.icon_pause else R.drawable.icon_play)
        }
    }

    fun updatePlaylistVisibility() {
        val isPlaylistActive = activity.playlistQueueManager.currentPlaylist != null
        val vis = if (isPlaylistActive) View.VISIBLE else View.GONE
        if (::centerButtons.isInitialized) centerButtons.btnPrevious.visibility = vis
        if (::centerButtons.isInitialized) centerButtons.btnNext.visibility = vis
        if (::leftButtons.isInitialized) leftButtons.btnQueue.visibility = vis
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
                            updateScrubPreview((timelineRow.seekBar.progress.toFloat() / SEEK_BAR_MAX) * totalDuration)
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
        if (totalDuration <= 0f || !::timelineRow.isInitialized) return
        val seekBar = timelineRow.seekBar
        val scrubTooltip = timelineRow.scrubTooltip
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
                            if (::topRow.isInitialized) topRow.batteryLabel.text = "$pct%"

                            val iconRes =
                                when {
                                    isCharging -> R.drawable.icon_battery_charging
                                    pct > 80 -> R.drawable.icon_battery_full
                                    pct > 40 -> R.drawable.icon_battery_medium
                                    pct > 15 -> R.drawable.icon_battery_low
                                    else -> R.drawable.icon_battery_empty
                                }
                            if (::topRow.isInitialized) topRow.batteryIcon.setImageResource(iconRes)

                            val color =
                                if (!isCharging && pct <= 15) {
                                    android.graphics.Color.parseColor("#FF4444")
                                } else {
                                    VoidTheme.colorText
                                }
                            if (::topRow.isInitialized) topRow.batteryIcon.setColorFilter(color)
                            if (::topRow.isInitialized) topRow.batteryLabel.setTextColor(color)
                        }
                    } else if (intent.action == android.content.Intent.ACTION_TIME_TICK) {
                        val sdf = java.text.SimpleDateFormat("HH:mm", java.util.Locale.getDefault())
                        if (::topRow.isInitialized) topRow.clockLabel.text = sdf.format(java.util.Date())
                    }
                }
            }
        uiContext.registerReceiver(hudReceiver, filter)

        val sdf = java.text.SimpleDateFormat("HH:mm", java.util.Locale.getDefault())
        if (::topRow.isInitialized) topRow.clockLabel.text = sdf.format(java.util.Date())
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
        topRow = createControlsTopRow(uiContext, onStop = { activity.stopPlayback() })
        barPanel.addView(topRow.view)

        // --- Row 2: Timeline (Seek) ---
        timelineRow = createControlsTimelineRow(uiContext, seekBarListener)
        barPanel.addView(timelineRow.view)

        // --- Row 3: Buttons (Left, Center, Right) ---
        val isPlaylistActive = activity.playlistQueueManager.currentPlaylist != null
        leftButtons = createControlsLeftButtons(uiContext, isPlaylistActive, ::toggleMenu) { activity.onSecondScreenButtonClicked() }
        updateSecondScreenButton()

        centerButtons =
            createControlsCenterButtons(
                uiContext,
                isPlaylistActive = isPlaylistActive,
                onPrevious = { activity.playlistQueueManager.playPrevious() },
                onRewind = { activity.nativeSeekVideo(kotlin.math.max(0f, lastKnownCurrentSec - 10f)) },
                onPlayPause = onPlayPause,
                onForward = { activity.nativeSeekVideo(kotlin.math.min(totalDuration, lastKnownCurrentSec + 10f)) },
                onNext = { activity.playlistQueueManager.playNext() },
            )

        rightButtons =
            createControlsRightButtons(
                uiContext,
                speedText = formatSpeedText(currentSpeed),
                isDebugStatsEnabled = activity.isDebugStatsEnabled,
                onToggleMenu = ::toggleMenu,
                onCycleDebugStats = { activity.cycleDebugStatsMode() },
            )
        barPanel.addView(createControlsButtonsRow(uiContext, leftButtons.view, centerButtons.view, rightButtons.view))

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
