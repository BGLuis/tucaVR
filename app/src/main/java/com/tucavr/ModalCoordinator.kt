package com.tucavr

/** Opens the centered modals and drives the technical stats cycle on the panels of [VRActivity]. */
class ModalCoordinator(private val activity: VRActivity) {
    val modalStatsCoordinator = ModalStatsCoordinator()

    val debugStatsMode: DebugStatsDisplayMode
        get() = modalStatsCoordinator.debugStatsMode

    private fun prepareCenteredModal() {
        modalStatsCoordinator.prepareForCenteredModal()
        activity.nativeSetModalDocked(
            modalStatsCoordinator.isModalDocked,
            modalStatsCoordinator.dockedAzimuthDeg,
        )
        activity.nativeShowModalPanel()
    }

    /**
     * Exibe o modal de configurações e estilo do Passthrough no 3º Quad dedicado frontal (VRModalPresentation).
     */
    fun openPassthroughSettingsModal() {
        activity.runOnUiThread {
            prepareCenteredModal()
            activity.modalPresentation?.showPassthroughSettingsModal()
        }
    }

    /**
     * Exibe o modal de seleção de Ambientes Virtuais 3D no 3º Quad dedicado frontal (VRModalPresentation).
     */
    fun openEnvironmentSelectorModal() {
        activity.runOnUiThread {
            prepareCenteredModal()
            activity.modalPresentation?.showEnvironmentSelectorModal()
        }
    }

    /**
     * Exibe o prompt de confirmação de retomada ("Retomar de XX:XX?") no 3º Quad frontal (VRModalPresentation).
     */
    fun openResumePromptModal(
        entry: com.tucavr.history.PlaybackHistory,
        onResume: () -> Unit,
        onRestart: () -> Unit,
    ) {
        activity.runOnUiThread {
            prepareCenteredModal()
            activity.modalPresentation?.showResumePromptModal(entry, onResume, onRestart)
        }
    }

    /**
     * Exibe o modal de confirmação de exclusão no 3º Quad frontal (VRModalPresentation).
     */
    fun openConfirmDeleteModal(
        title: String,
        message: String,
        confirmText: String,
        cancelText: String,
        onCancel: () -> Unit,
        onConfirm: () -> Unit,
    ) {
        activity.runOnUiThread {
            prepareCenteredModal()
            activity.modalPresentation?.showConfirmDeleteModal(
                title = title,
                message = message,
                confirmText = confirmText,
                cancelText = cancelText,
                onCancel = onCancel,
                onConfirm = onConfirm,
            )
        }
    }

    /**
     * Exibe o modal de fila de reprodução / playlist no 3º Quad frontal (VRModalPresentation).
     */
    fun openPlaylistModal() {
        activity.runOnUiThread {
            prepareCenteredModal()
            activity.modalPresentation?.showPlaylistModal(activity.playlistQueueManager) { index ->
                activity.playlistQueueManager.skipTo(index)
            }
        }
    }

    /**
     * Fecha o modal frontal flutuante (3º Quad).
     */
    fun dismissModalPanel() {
        activity.runOnUiThread {
            activity.nativeHideModalPanel()
            activity.modalPresentation?.dismissModal()
        }
    }

    /**
     * Alterna o modo de exibição de estatísticas técnicas no ciclo de 3 estados (#99):
     * CLOSED -> COMPACT -> FULL -> CLOSED.
     */
    fun cycleDebugStatsMode() {
        activity.runOnUiThread {
            when (modalStatsCoordinator.cycleMode()) {
                DebugStatsDisplayMode.COMPACT -> {
                    activity.nativeSetModalDocked(
                        modalStatsCoordinator.isModalDocked,
                        modalStatsCoordinator.dockedAzimuthDeg,
                    )
                    activity.nativeSetFullStatsActive(modalStatsCoordinator.isFullStatsActive)
                    activity.nativeShowModalPanel()
                    activity.modalPresentation?.showCompactDebugStats()
                    activity.presentation?.hideFullDebugStats()
                }
                DebugStatsDisplayMode.FULL -> {
                    activity.modalPresentation?.dismissModal()
                    activity.nativeSetModalDocked(
                        modalStatsCoordinator.isModalDocked,
                        modalStatsCoordinator.dockedAzimuthDeg,
                    )
                    activity.nativeSetFullStatsActive(modalStatsCoordinator.isFullStatsActive)
                    activity.nativeRequestUiPanelVisible()
                    activity.presentation?.showFullDebugStats()
                }
                DebugStatsDisplayMode.CLOSED -> {
                    activity.presentation?.hideFullDebugStats()
                    activity.nativeSetFullStatsActive(modalStatsCoordinator.isFullStatsActive)
                    activity.modalPresentation?.dismissModal()
                }
            }
        }
    }

    fun onCompactStatsDismissed() {
        if (modalStatsCoordinator.onCompactStatsDismissed()) {
            activity.nativeSetModalDocked(
                modalStatsCoordinator.isModalDocked,
                modalStatsCoordinator.dockedAzimuthDeg,
            )
        }
    }

    fun dismissFullStats() {
        activity.presentation?.hideFullDebugStats()
        onFullStatsDismissed()
    }

    fun onFullStatsDismissed() {
        if (modalStatsCoordinator.onFullStatsDismissed()) {
            activity.nativeSetFullStatsActive(modalStatsCoordinator.isFullStatsActive)
        }
    }

    fun onModalDismissedFromNative() {
        if (modalStatsCoordinator.onModalDismissedFromNative()) {
            activity.nativeSetModalDocked(
                modalStatsCoordinator.isModalDocked,
                modalStatsCoordinator.dockedAzimuthDeg,
            )
        }
    }

    /**
     * Exibe o modal de Estatísticas Técnicas no ciclo de 3 estados (ou modal frontal avulso).
     */
    fun openDebugStatsModal() {
        cycleDebugStatsMode()
    }
}
