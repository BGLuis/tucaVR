package com.tucavr

enum class DebugStatsDisplayMode {
    CLOSED,
    COMPACT,
    FULL,
}

/**
 * Coordinates the 3-state telemetry display cycle (`CLOSED -> COMPACT -> FULL -> CLOSED`)
 * and ensures docked modal state does not leak into centered modals (#297).
 */
class ModalStatsCoordinator {
    companion object {
        const val COMPACT_DOCKED_AZIMUTH_DEG = 38.0f
    }

    var debugStatsMode: DebugStatsDisplayMode = DebugStatsDisplayMode.CLOSED
        private set

    var isModalDocked: Boolean = false
        private set

    var dockedAzimuthDeg: Float = 0.0f
        private set

    var isFullStatsActive: Boolean = false
        private set

    fun cycleMode(): DebugStatsDisplayMode {
        when (debugStatsMode) {
            DebugStatsDisplayMode.CLOSED -> {
                debugStatsMode = DebugStatsDisplayMode.COMPACT
                isModalDocked = true
                dockedAzimuthDeg = COMPACT_DOCKED_AZIMUTH_DEG
                isFullStatsActive = false
            }
            DebugStatsDisplayMode.COMPACT -> {
                debugStatsMode = DebugStatsDisplayMode.FULL
                isModalDocked = false
                dockedAzimuthDeg = 0.0f
                isFullStatsActive = true
            }
            DebugStatsDisplayMode.FULL -> {
                debugStatsMode = DebugStatsDisplayMode.CLOSED
                isModalDocked = false
                dockedAzimuthDeg = 0.0f
                isFullStatsActive = false
            }
        }
        return debugStatsMode
    }

    fun prepareForCenteredModal() {
        if (debugStatsMode == DebugStatsDisplayMode.COMPACT) {
            debugStatsMode = DebugStatsDisplayMode.CLOSED
        }
        isModalDocked = false
        dockedAzimuthDeg = 0.0f
    }

    fun onCompactStatsDismissed(): Boolean {
        if (debugStatsMode != DebugStatsDisplayMode.COMPACT) return false
        debugStatsMode = DebugStatsDisplayMode.CLOSED
        isModalDocked = false
        dockedAzimuthDeg = 0.0f
        return true
    }

    fun onFullStatsDismissed(): Boolean {
        if (debugStatsMode != DebugStatsDisplayMode.FULL) return false
        debugStatsMode = DebugStatsDisplayMode.CLOSED
        isFullStatsActive = false
        return true
    }

    fun onModalDismissedFromNative(): Boolean = onCompactStatsDismissed()

    fun resetAll() {
        debugStatsMode = DebugStatsDisplayMode.CLOSED
        isModalDocked = false
        dockedAzimuthDeg = 0.0f
        isFullStatsActive = false
    }
}
