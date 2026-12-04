#pragma once

#include <algorithm>
#include <cmath>

namespace vrplayer {

// What decides whether the Home (UI) and controls panels should be shown this frame.
struct PanelVisibilityInput {
    bool uiAwake = false;       // uiIdleTime below its auto-hide timeout
    bool controlsAwake = false; // controlsIdleTime below its auto-hide timeout
    bool hasActiveMedia = false;
    bool browserActive = false;
    bool statsFullActive = false;
    bool colorScaleBiasSupported = false;
};

struct PanelAlphaTargets {
    float ui = 0.0f;
    float controls = 0.0f;
    // Jump to the targets instead of fading: without color scale a fading layer is drawn fully
    // opaque, so a panel the browser or Full Stats pushes away would stay stacked over it mid-fade.
    bool snap = false;
};

// Whether the controls may be shown at all. Every path that pops the controls up at full alpha
// (buttons, palm-up, Kotlin requests) goes through it, not only the fade target.
inline bool ControlsMayShow(bool hasActiveMedia, bool browserActive, bool statsFullActive) {
    return hasActiveMedia && !browserActive && !statsFullActive;
}

// The browser hides Home and controls: both sit in front of it (1.6 m and 1.3 m against 2.2 m) and
// overlap its area. Full Stats for Nerds lives in the Home panel and keeps it up, while the controls
// stay hidden because they overlap its lower part.
inline PanelAlphaTargets ResolvePanelAlphaTargets(const PanelVisibilityInput &in) {
    PanelAlphaTargets targets;
    targets.snap = !in.colorScaleBiasSupported && (in.browserActive || in.statsFullActive);
    if (in.browserActive) {
        return targets;
    }
    targets.ui = (in.uiAwake || in.statsFullActive) ? 1.0f : 0.0f;
    targets.controls =
        (ControlsMayShow(in.hasActiveMedia, in.browserActive, in.statsFullActive) && in.controlsAwake) ? 1.0f : 0.0f;
    return targets;
}

enum class PanelToggle { None, Hide, Show };

// Menu short press, or B/Y when the Home did not consume it as back. While the browser is open the
// buttons leave the panels alone: showing them would put Home and controls over the browser.
inline PanelToggle ResolvePanelToggle(bool browserActive, bool panelsVisible) {
    if (browserActive) {
        return PanelToggle::None;
    }
    return panelsVisible ? PanelToggle::Hide : PanelToggle::Show;
}

constexpr float kPanelLayerMinAlpha = 0.05f;
// Without color scale a panel layer is either fully drawn or absent, so it switches at mid-fade:
// a panel fading out and one fading in are never both drawn. It is also the alpha above which input
// is dispatched to a panel.
constexpr float kPanelLayerSwitchAlpha = 0.5f;

struct PanelLayerFade {
    bool submit = false;
    float colorScaleAlpha = 1.0f;
};

// With XR_KHR_composition_layer_color_scale_bias the fade alpha scales the layer's alpha channel.
// Only alpha: the runtime un-premultiplies the color before applying the scale and multiplies it
// back by the scaled alpha (OpenXR 1.1 spec, section 12.5), so scaling RGB too would darken twice.
inline PanelLayerFade ResolvePanelLayerFade(float alpha, bool colorScaleBiasSupported) {
    if (colorScaleBiasSupported) {
        return {alpha > kPanelLayerMinAlpha, alpha};
    }
    return {alpha > kPanelLayerSwitchAlpha, 1.0f};
}

// Smallest azimuth from the forward direction at which a docked panel of `panelWidth` meters at
// `panelDistance` from the head clears the panels centered ahead, which span `occupiedHalfAngleRad`
// on each side. The requested azimuth is kept when it is already clear; its sign picks the side.
inline float ClearDockedAzimuthDeg(float requestedDeg, float panelWidth, float panelDistance,
                                   float occupiedHalfAngleRad, float marginDeg = 2.0f) {
    constexpr float kRadToDeg = 180.0f / 3.14159265358979323846f;
    const float panelHalfDeg = std::atan2(0.5f * panelWidth, panelDistance) * kRadToDeg;
    const float clearDeg = occupiedHalfAngleRad * kRadToDeg + panelHalfDeg + marginDeg;
    const float magnitude = std::max(std::fabs(requestedDeg), clearDeg);
    return requestedDeg < 0.0f ? -magnitude : magnitude;
}

} // namespace vrplayer
