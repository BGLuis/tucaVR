package com.tucavr

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test

/**
 * Unit tests for [ModalStatsCoordinator] verifying the 3-state stats cycle and
 * centered-modal undocking behavior (Issue #297).
 */
class ModalStatsCoordinatorTest {
    private lateinit var coordinator: ModalStatsCoordinator

    @Before
    fun setUp() {
        coordinator = ModalStatsCoordinator()
    }

    @Test
    fun `initial state is closed, undocked, and full stats inactive`() {
        assertEquals(DebugStatsDisplayMode.CLOSED, coordinator.debugStatsMode)
        assertFalse(coordinator.isModalDocked)
        assertEquals(0.0f, coordinator.dockedAzimuthDeg, 0.0f)
        assertFalse(coordinator.isFullStatsActive)
    }

    @Test
    fun `cycleMode transitions CLOSED to COMPACT to FULL to CLOSED`() {
        assertEquals(DebugStatsDisplayMode.COMPACT, coordinator.cycleMode())
        assertTrue(coordinator.isModalDocked)
        assertEquals(ModalStatsCoordinator.COMPACT_DOCKED_AZIMUTH_DEG, coordinator.dockedAzimuthDeg, 0.0f)
        assertFalse(coordinator.isFullStatsActive)

        assertEquals(DebugStatsDisplayMode.FULL, coordinator.cycleMode())
        assertFalse(coordinator.isModalDocked)
        assertEquals(0.0f, coordinator.dockedAzimuthDeg, 0.0f)
        assertTrue(coordinator.isFullStatsActive)

        assertEquals(DebugStatsDisplayMode.CLOSED, coordinator.cycleMode())
        assertFalse(coordinator.isModalDocked)
        assertEquals(0.0f, coordinator.dockedAzimuthDeg, 0.0f)
        assertFalse(coordinator.isFullStatsActive)
    }

    @Test
    fun `prepareForCenteredModal resets COMPACT mode and undocks without breaking reopening`() {
        coordinator.cycleMode()
        assertEquals(DebugStatsDisplayMode.COMPACT, coordinator.debugStatsMode)
        assertTrue(coordinator.isModalDocked)

        coordinator.prepareForCenteredModal()

        assertEquals(DebugStatsDisplayMode.CLOSED, coordinator.debugStatsMode)
        assertFalse(coordinator.isModalDocked)
        assertEquals(0.0f, coordinator.dockedAzimuthDeg, 0.0f)

        // Compact stats can be reopened cleanly afterwards
        assertEquals(DebugStatsDisplayMode.COMPACT, coordinator.cycleMode())
        assertTrue(coordinator.isModalDocked)
        assertEquals(ModalStatsCoordinator.COMPACT_DOCKED_AZIMUTH_DEG, coordinator.dockedAzimuthDeg, 0.0f)
    }

    @Test
    fun `prepareForCenteredModal preserves FULL mode while ensuring undocked modal`() {
        coordinator.cycleMode() // COMPACT
        coordinator.cycleMode() // FULL
        assertEquals(DebugStatsDisplayMode.FULL, coordinator.debugStatsMode)
        assertTrue(coordinator.isFullStatsActive)

        coordinator.prepareForCenteredModal()

        assertEquals(DebugStatsDisplayMode.FULL, coordinator.debugStatsMode)
        assertFalse(coordinator.isModalDocked)
        assertEquals(0.0f, coordinator.dockedAzimuthDeg, 0.0f)
        assertTrue(coordinator.isFullStatsActive)
    }

    @Test
    fun `onCompactStatsDismissed and onModalDismissedFromNative clear COMPACT state only`() {
        assertFalse(coordinator.onCompactStatsDismissed())
        assertFalse(coordinator.onModalDismissedFromNative())

        coordinator.cycleMode() // COMPACT
        assertTrue(coordinator.onCompactStatsDismissed())
        assertEquals(DebugStatsDisplayMode.CLOSED, coordinator.debugStatsMode)
        assertFalse(coordinator.isModalDocked)
        assertEquals(0.0f, coordinator.dockedAzimuthDeg, 0.0f)

        coordinator.cycleMode() // COMPACT
        assertTrue(coordinator.onModalDismissedFromNative())
        assertEquals(DebugStatsDisplayMode.CLOSED, coordinator.debugStatsMode)
        assertFalse(coordinator.isModalDocked)
    }

    @Test
    fun `onFullStatsDismissed clears FULL state only`() {
        assertFalse(coordinator.onFullStatsDismissed())

        coordinator.cycleMode() // COMPACT
        assertFalse(coordinator.onFullStatsDismissed())
        assertEquals(DebugStatsDisplayMode.COMPACT, coordinator.debugStatsMode)

        coordinator.cycleMode() // FULL
        assertTrue(coordinator.onFullStatsDismissed())
        assertEquals(DebugStatsDisplayMode.CLOSED, coordinator.debugStatsMode)
        assertFalse(coordinator.isFullStatsActive)
    }

    @Test
    fun `resetAll clears any active mode and docked state`() {
        coordinator.cycleMode() // COMPACT
        coordinator.resetAll()
        assertEquals(DebugStatsDisplayMode.CLOSED, coordinator.debugStatsMode)
        assertFalse(coordinator.isModalDocked)
        assertEquals(0.0f, coordinator.dockedAzimuthDeg, 0.0f)
        assertFalse(coordinator.isFullStatsActive)

        coordinator.cycleMode() // COMPACT
        coordinator.cycleMode() // FULL
        coordinator.resetAll()
        assertEquals(DebugStatsDisplayMode.CLOSED, coordinator.debugStatsMode)
        assertFalse(coordinator.isFullStatsActive)
    }
}
