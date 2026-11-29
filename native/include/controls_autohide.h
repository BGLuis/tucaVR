#pragma once

namespace vrplayer {

/// What the pointer is doing to the playback controls panel in one frame.
struct ControlsActivity {
    bool hasActiveMedia = false;
    bool isPlaying = false;
    bool hitScreen = false;
    bool hoveringControls = false;
    /// The trigger went down on the controls panel and is still held (seekbar drag, slider).
    bool touchHeldOnControls = false;
    bool controllerStationary = false;
    bool explicitlyDismissed = false;
};

/// True when the controls panel must stay visible this frame (its idle timer resets).
///
/// A touch held on the panel always counts: holding the seekbar still to wait for the scrub
/// preview looks exactly like a controller resting on a table, and hiding the panel then ends the
/// drag and cancels the preview.
inline bool ControlsInteractionActive(const ControlsActivity &a) {
    if (!a.hasActiveMedia) {
        return false;
    }
    if (a.touchHeldOnControls) {
        return true;
    }
    const bool activeScreenHover = a.hitScreen && !a.controllerStationary && !a.explicitlyDismissed;
    const bool activePanelHover =
        a.hoveringControls && !a.explicitlyDismissed && (!a.controllerStationary || !a.isPlaying);
    const bool keepPausedVisible = !a.isPlaying && !a.explicitlyDismissed;
    return activePanelHover || activeScreenHover || keepPausedVisible;
}

/// Idle time after which the controls fade out: shorter when the controller rests on a surface
/// during playback, unless a touch on the panel is still held.
inline float ControlsAutoHideTimeout(const ControlsActivity &a, float normalSeconds, float stationarySeconds) {
    return (a.controllerStationary && a.isPlaying && !a.touchHeldOnControls) ? stationarySeconds : normalSeconds;
}

} // namespace vrplayer
