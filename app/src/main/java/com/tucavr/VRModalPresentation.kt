package com.tucavr

import android.app.Presentation
import android.content.Context
import android.graphics.Color
import android.os.Bundle
import android.view.Display
import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.widget.FrameLayout
import com.tucavr.designsystem.CompactDebugStatsView
import com.tucavr.designsystem.ConfirmDeleteModal
import com.tucavr.designsystem.DebugStatsModal
import com.tucavr.designsystem.PassthroughSettingsModal
import com.tucavr.designsystem.ResumePromptModal
import com.tucavr.history.PlaybackHistory
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel

/**
 * Apresentação dedicada para o 3º Quad 3D no OpenXR (painel modal frontal flutuante).
 *
 * Desacoplada do painel esquerdo (`VRPresentation`) e do painel inferior (`VRControlsPresentation`).
 * Permite exibir qualquer diálogo ou modal frontal (ex.: seleção de formato de tela 3D ou Estatísticas Técnicas)
 * flutuando diretamente na linha de visão do usuário com transparência completa externa.
 */
class VRModalPresentation(
    private val activity: VRActivity,
    display: Display,
) : Presentation(activity, display) {
    private val uiContext: Context = activity.languageStore.createPresentationUiContext(super.getContext())

    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.Main)
    private lateinit var rootContainer: FrameLayout
    private var currentModalView: View? = null
    private var currentDebugStatsModal: DebugStatsModal? = null
    private var currentCompactStatsView: CompactDebugStatsView? = null
    private var lastStatsWire: String? = null

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)

        rootContainer =
            FrameLayout(uiContext).apply {
                layoutParams =
                    ViewGroup.LayoutParams(
                        ViewGroup.LayoutParams.MATCH_PARENT,
                        ViewGroup.LayoutParams.MATCH_PARENT,
                    )
                setBackgroundColor(Color.TRANSPARENT)
            }

        setContentView(rootContainer)
        window?.setLayout(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT)
        window?.setBackgroundDrawable(android.graphics.drawable.ColorDrawable(Color.TRANSPARENT))
        window?.clearFlags(android.view.WindowManager.LayoutParams.FLAG_DIM_BEHIND)
    }

    /**
     * Returns true when a modal view is currently mounted inside [rootContainer].
     * Unlike [isShowing], this reflects actual modal visibility because the Presentation
     * stays shown for the lifetime of its VirtualDisplay.
     */
    fun hasActiveModal(): Boolean {
        return currentModalView != null || (::rootContainer.isInitialized && rootContainer.childCount > 0)
    }

    /**
     * Exibe uma view modal genérica no container frontal.
     */
    fun showModal(view: View) {
        if (view !== currentDebugStatsModal) {
            currentDebugStatsModal = null
        }
        if (view !== currentCompactStatsView) {
            currentCompactStatsView = null
        }
        rootContainer.removeAllViews()
        rootContainer.addView(
            view,
            FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.MATCH_PARENT,
                Gravity.CENTER,
            ),
        )
        currentModalView = view
        rootContainer.visibility = View.VISIBLE
        rootContainer.requestLayout()
        rootContainer.invalidate()
        activity.nativeShowModalPanel()
    }

    /**
     * Fecha o modal ativo e limpa a superfície.
     */
    fun dismissModal() {
        if (!hasActiveModal()) return
        if (::rootContainer.isInitialized) {
            rootContainer.removeAllViews()
            rootContainer.setBackgroundColor(Color.TRANSPARENT)
        }
        currentModalView = null
        currentDebugStatsModal = null
        currentCompactStatsView = null
        activity.nativeHideModalPanel()
    }

    /**
     * Prepara e exibe o card de estatísticas técnicas compacto acoplado ([CompactDebugStatsView]).
     */
    fun showCompactDebugStats() {
        val view =
            CompactDebugStatsView(
                context = uiContext,
                onDismiss = {
                    dismissModal()
                    activity.onCompactStatsDismissed()
                },
            )
        currentCompactStatsView = view
        showModal(view)

        lastStatsWire?.let { wire ->
            view.updateStats(
                text = wire,
                meta = activity.currentMediaMetadata,
                source = activity.currentPlaybackSource,
                isCharging = activity.isBatteryCharging(),
                batteryPercent = activity.getBatteryPercent(),
                isDebuggable = activity.isDebuggable,
            )
        }
    }

    /**
     * Prepara e exibe o modal de estatísticas técnicas ([DebugStatsModal]).
     */
    fun showDebugStatsModal() {
        val modal =
            DebugStatsModal(
                context = uiContext,
                onDismiss = { dismissModal() },
            )
        currentDebugStatsModal = modal
        showModal(modal)

        lastStatsWire?.let { wire ->
            modal.updateStats(
                text = wire,
                meta = activity.currentMediaMetadata,
                source = activity.currentPlaybackSource,
                isCharging = activity.isBatteryCharging(),
                batteryPercent = activity.getBatteryPercent(),
                isDebuggable = activity.isDebuggable,
            )
        }
    }

    /**
     * Atualiza as estatísticas no modal se estiver ativo.
     */
    fun updateDebugStats(text: String) {
        lastStatsWire = text
        val batteryPct = activity.getBatteryPercent()
        val isCharging = activity.isBatteryCharging()

        currentDebugStatsModal?.updateStats(
            text = text,
            meta = activity.currentMediaMetadata,
            source = activity.currentPlaybackSource,
            isCharging = isCharging,
            batteryPercent = batteryPct,
            isDebuggable = activity.isDebuggable,
        )

        currentCompactStatsView?.updateStats(
            text = text,
            meta = activity.currentMediaMetadata,
            source = activity.currentPlaybackSource,
            isCharging = isCharging,
            batteryPercent = batteryPct,
            isDebuggable = activity.isDebuggable,
        )
    }

    /**
     * Prepara e exibe o modal de prompt de retomada ([ResumePromptModal]).
     */
    fun showResumePromptModal(
        entry: PlaybackHistory,
        onResume: () -> Unit,
        onRestart: () -> Unit,
    ) {
        val modal =
            ResumePromptModal(
                context = uiContext,
                entry = entry,
                onResume = {
                    dismissModal()
                    onResume()
                },
                onRestart = {
                    dismissModal()
                    onRestart()
                },
                onDismiss = { dismissModal() },
            )
        showModal(modal)
    }

    /**
     * Prepara e exibe o modal de confirmação de exclusão ([ConfirmDeleteModal]).
     */
    fun showConfirmDeleteModal(
        title: String,
        message: String,
        confirmText: String = uiContext.getString(R.string.network_delete_server_confirm),
        cancelText: String = uiContext.getString(R.string.network_delete_server_cancel),
        onCancel: () -> Unit = {},
        onConfirm: () -> Unit,
    ) {
        val modal =
            ConfirmDeleteModal(
                context = uiContext,
                title = title,
                message = message,
                confirmText = confirmText,
                cancelText = cancelText,
                onConfirm = {
                    dismissModal()
                    onConfirm()
                },
                onDismiss = {
                    dismissModal()
                    onCancel()
                },
            )
        showModal(modal)
    }

    /**
     * Prepara e exibe o modal de configurações e estilo do Passthrough ([PassthroughSettingsModal]).
     */
    fun showPassthroughSettingsModal() {
        val isEnabled = FeatureFlags.isEnabled(uiContext, FeatureFlags.Flag.PASSTHROUGH)
        val opacity = FeatureFlags.getPassthroughOpacity(uiContext)
        val isEdgeEnabled = FeatureFlags.getPassthroughEdgeRendering(uiContext)
        val isChromaEnabled = FeatureFlags.isEnabled(uiContext, FeatureFlags.Flag.CHROMA_KEY)
        val chromaColor = FeatureFlags.getChromaKeyColor(uiContext)
        val chromaSimilarity = FeatureFlags.getChromaKeySimilarity(uiContext)
        val chromaSmoothness = FeatureFlags.getChromaKeySmoothness(uiContext)

        val currentMaskMode = activity.nativeGetChromaKeyMode()
        val isDetectedAlpha = activity.isCurrentVideoPackedAlpha()
        val packedAlphaOpacity = FeatureFlags.getPackedAlphaOpacityMultiplier(uiContext)
        val packedAlphaCutoff = FeatureFlags.getPackedAlphaCutoff(uiContext)
        val packedAlphaChoke = FeatureFlags.getPackedAlphaChoke(uiContext)

        val modal =
            PassthroughSettingsModal(
                context = uiContext,
                isPassthroughEnabled = isEnabled,
                currentOpacity = opacity,
                isEdgeRenderingEnabled = isEdgeEnabled,
                currentMaskMode = currentMaskMode,
                isDetectedPackedAlpha = isDetectedAlpha,
                isChromaKeyEnabled = isChromaEnabled,
                currentChromaColor = chromaColor,
                currentChromaSimilarity = chromaSimilarity,
                currentChromaSmoothness = chromaSmoothness,
                currentPackedAlphaOpacityMultiplier = packedAlphaOpacity,
                currentPackedAlphaCutoff = packedAlphaCutoff,
                currentPackedAlphaChoke = packedAlphaChoke,
                onTogglePassthrough = { enabled ->
                    activity.setPassthroughEnabled(enabled)
                },
                onOpacityChanged = { newOpacity ->
                    FeatureFlags.setPassthroughOpacity(uiContext, newOpacity)
                    activity.nativeSetPassthroughStyle(newOpacity, FeatureFlags.getPassthroughEdgeRendering(uiContext))
                },
                onEdgeRenderingChanged = { edgeEnabled ->
                    FeatureFlags.setPassthroughEdgeRendering(uiContext, edgeEnabled)
                    activity.nativeSetPassthroughStyle(FeatureFlags.getPassthroughOpacity(uiContext), edgeEnabled)
                },
                onMaskModeChanged = { mode ->
                    FeatureFlags.setPassthroughMaskMode(uiContext, mode)
                    activity.nativeSetChromaKeyMode(mode)
                    if (mode == 2) {
                        val opacityMult = FeatureFlags.getPackedAlphaOpacityMultiplier(uiContext)
                        val cutoff = FeatureFlags.getPackedAlphaCutoff(uiContext)
                        val choke = FeatureFlags.getPackedAlphaChoke(uiContext)
                        activity.nativeSetChromaKeySimilarity(opacityMult)
                        activity.nativeSetChromaKeySmoothness(cutoff)
                        activity.nativeSetChromaKeyColor(choke)
                    } else if (mode == 1) {
                        val sim = FeatureFlags.getChromaKeySimilarity(uiContext)
                        val smooth = FeatureFlags.getChromaKeySmoothness(uiContext)
                        val color = FeatureFlags.getChromaKeyColor(uiContext)
                        activity.nativeSetChromaKeySimilarity(sim)
                        activity.nativeSetChromaKeySmoothness(smooth)
                        activity.nativeSetChromaKeyColor(color)
                    }
                },
                onToggleChromaKey = { enabled ->
                    FeatureFlags.setEnabled(uiContext, FeatureFlags.Flag.CHROMA_KEY, enabled)
                    activity.nativeSetChromaKeyEnabled(enabled)
                },
                onChromaColorChanged = { color ->
                    FeatureFlags.setChromaKeyColor(uiContext, color)
                    if (activity.nativeGetChromaKeyMode() == 1) {
                        activity.nativeSetChromaKeyColor(color)
                    }
                },
                onChromaSimilarityChanged = { sim ->
                    FeatureFlags.setChromaKeySimilarity(uiContext, sim)
                    if (activity.nativeGetChromaKeyMode() == 1) {
                        activity.nativeSetChromaKeySimilarity(sim)
                    }
                },
                onChromaSmoothnessChanged = { smooth ->
                    FeatureFlags.setChromaKeySmoothness(uiContext, smooth)
                    if (activity.nativeGetChromaKeyMode() == 1) {
                        activity.nativeSetChromaKeySmoothness(smooth)
                    }
                },
                onPackedAlphaOpacityChanged = { mult ->
                    FeatureFlags.setPackedAlphaOpacityMultiplier(uiContext, mult)
                    if (activity.nativeGetChromaKeyMode() == 2) {
                        activity.nativeSetChromaKeySimilarity(mult)
                    }
                },
                onPackedAlphaCutoffChanged = { cutoff ->
                    FeatureFlags.setPackedAlphaCutoff(uiContext, cutoff)
                    if (activity.nativeGetChromaKeyMode() == 2) {
                        activity.nativeSetChromaKeySmoothness(cutoff)
                    }
                },
                onPackedAlphaChokeChanged = { choke ->
                    FeatureFlags.setPackedAlphaChoke(uiContext, choke)
                    if (activity.nativeGetChromaKeyMode() == 2) {
                        activity.nativeSetChromaKeyColor(choke)
                    }
                },
                onAutoDetectChroma = { callback ->
                    activity.detectCurrentVideoChromaKey(callback)
                },
                onResetScreenPosition = {
                    activity.resetScreenPosition()
                },
                onDismiss = { dismissModal() },
            )
        showModal(modal)
    }

    /**
     * Prepara e exibe o modal de fila de reprodução e playlists ([PlaylistModal]).
     */
    fun showPlaylistModal(
        queueManager: com.tucavr.playlist.PlaylistQueueManager,
        onPlayIndex: (Int) -> Unit,
    ) {
        val modal =
            com.tucavr.designsystem.PlaylistModal(
                context = uiContext,
                queueManager = queueManager,
                onPlayIndex = onPlayIndex,
                onDismiss = { dismissModal() },
            )
        showModal(modal)
    }

    /**
     * Prepara e exibe o modal de seleção de Ambientes Virtuais 3D ([com.tucavr.designsystem.EnvironmentSelectorModal]).
     */
    fun showEnvironmentSelectorModal() {
        val activeEnv = activity.environmentStore.getActiveEnvironment()
        val modal =
            com.tucavr.designsystem.EnvironmentSelectorModal(
                context = uiContext,
                activeEnvironmentId = activeEnv,
                onEnvironmentSelected = { envId ->
                    activity.setVirtualEnvironment(envId)
                },
                onResetAnchor = {
                    activity.resetScreenPosition()
                },
                onImportEnvironment = {
                    VRActivity.openEnvironmentFilePicker(activity)
                },
                onDismiss = { dismissModal() },
            )
        showModal(modal)
    }

    override fun onDetachedFromWindow() {
        super.onDetachedFromWindow()
        scope.cancel()
    }

    /**
     * Rola a View rolável ativa dentro do modal frontal.
     */
    fun dispatchScroll(
        x: Float,
        y: Float,
        scrollDeltaY: Float,
    ) {
        if (!::rootContainer.isInitialized) return
        val pixelX = x * VRActivity.MODAL_DISPLAY_WIDTH
        val pixelY = y * VRActivity.MODAL_DISPLAY_HEIGHT
        val target = findScrollableViewAt(rootContainer, pixelX, pixelY) ?: findAnyScrollableView(rootContainer)
        target?.scrollBy(0, scrollDeltaY.toInt())
    }

    private fun findScrollableViewAt(
        parent: View,
        x: Float,
        y: Float,
    ): View? {
        if (!parent.isShown) return null
        val location = IntArray(2)
        parent.getLocationOnScreen(location)
        val left = location[0].toFloat()
        val top = location[1].toFloat()
        val right = left + parent.width
        val bottom = top + parent.height

        if (x !in left..right || y !in top..bottom) {
            return null
        }

        if (parent is ViewGroup) {
            for (i in parent.childCount - 1 downTo 0) {
                val child = parent.getChildAt(i)
                val scrollable = findScrollableViewAt(child, x, y)
                if (scrollable != null) return scrollable
            }
        }

        val isScrollableType =
            parent is android.widget.ScrollView ||
                parent is androidx.recyclerview.widget.RecyclerView
        if (isScrollableType || parent.canScrollVertically(1) || parent.canScrollVertically(-1)) {
            return parent
        }
        return null
    }

    private fun findAnyScrollableView(parent: View): View? {
        if (!parent.isShown) return null
        if (parent is android.widget.ScrollView || parent is androidx.recyclerview.widget.RecyclerView) {
            return parent
        }
        if (parent is ViewGroup) {
            for (i in 0 until parent.childCount) {
                val found = findAnyScrollableView(parent.getChildAt(i))
                if (found != null) return found
            }
        }
        return null
    }
}
