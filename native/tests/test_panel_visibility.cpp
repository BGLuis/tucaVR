#include "panel_visibility.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <functional>
#include <iostream>

using namespace vrplayer;

static PanelVisibilityInput AllAwake() {
    PanelVisibilityInput in;
    in.uiAwake = true;
    in.controlsAwake = true;
    in.hasActiveMedia = true;
    return in;
}

static void TestBrowserHidesHomeAndControls() {
    PanelVisibilityInput in = AllAwake();
    in.browserActive = true;
    const PanelAlphaTargets targets = ResolvePanelAlphaTargets(in);
    assert(targets.ui == 0.0f);
    assert(targets.controls == 0.0f);
    // Full Stats does not pull the Home back over the browser either.
    in.statsFullActive = true;
    assert(ResolvePanelAlphaTargets(in).ui == 0.0f);
    std::cout << "[PASS] TestBrowserHidesHomeAndControls\n";
}

static void TestWithoutBrowserPanelsFollowTheirTimers() {
    const PanelAlphaTargets awake = ResolvePanelAlphaTargets(AllAwake());
    assert(awake.ui == 1.0f);
    assert(awake.controls == 1.0f);

    PanelVisibilityInput idle = AllAwake();
    idle.uiAwake = false;
    idle.controlsAwake = false;
    const PanelAlphaTargets asleep = ResolvePanelAlphaTargets(idle);
    assert(asleep.ui == 0.0f);
    assert(asleep.controls == 0.0f);

    PanelVisibilityInput noMedia = AllAwake();
    noMedia.hasActiveMedia = false;
    assert(ResolvePanelAlphaTargets(noMedia).controls == 0.0f);
    assert(ResolvePanelAlphaTargets(noMedia).ui == 1.0f);
    std::cout << "[PASS] TestWithoutBrowserPanelsFollowTheirTimers\n";
}

static void TestFullStatsKeepsHomeAndHidesControls() {
    PanelVisibilityInput in = AllAwake();
    in.uiAwake = false;
    in.statsFullActive = true;
    const PanelAlphaTargets targets = ResolvePanelAlphaTargets(in);
    assert(targets.ui == 1.0f);
    assert(targets.controls == 0.0f);
    std::cout << "[PASS] TestFullStatsKeepsHomeAndHidesControls\n";
}

static void TestControlsNeverPopOverBrowserOrFullStats() {
    // A/X, palm-up and Kotlin requests snap the controls to full alpha through this check.
    assert(ControlsMayShow(true, false, false));
    assert(!ControlsMayShow(true, true, false));
    assert(!ControlsMayShow(true, false, true));
    assert(!ControlsMayShow(false, false, false));
    std::cout << "[PASS] TestControlsNeverPopOverBrowserOrFullStats\n";
}

static void TestExclusionSnapsWithoutColorScale() {
    // The browser has no fade: a Home fading out over it would be drawn opaque on top of it.
    PanelVisibilityInput browser = AllAwake();
    browser.browserActive = true;
    assert(ResolvePanelAlphaTargets(browser).snap);
    PanelVisibilityInput fullStats = AllAwake();
    fullStats.statsFullActive = true;
    assert(ResolvePanelAlphaTargets(fullStats).snap);
    // With color scale the layers really fade, and ordinary auto-hide always fades.
    browser.colorScaleBiasSupported = true;
    assert(!ResolvePanelAlphaTargets(browser).snap);
    PanelVisibilityInput idle = AllAwake();
    idle.uiAwake = false;
    assert(!ResolvePanelAlphaTargets(idle).snap);
    std::cout << "[PASS] TestExclusionSnapsWithoutColorScale\n";
}

static void TestButtonsLeavePanelsAloneWhileBrowserIsOpen() {
    // #298: B/Y/Menu reopened the Home behind the browser.
    assert(ResolvePanelToggle(true, false) == PanelToggle::None);
    assert(ResolvePanelToggle(true, true) == PanelToggle::None);
    assert(ResolvePanelToggle(false, true) == PanelToggle::Hide);
    assert(ResolvePanelToggle(false, false) == PanelToggle::Show);
    std::cout << "[PASS] TestButtonsLeavePanelsAloneWhileBrowserIsOpen\n";
}

static float MoveTowards(float current, float target, float maxDelta) {
    if (std::fabs(target - current) <= maxDelta) {
        return target;
    }
    return current + (target > current ? maxDelta : -maxDelta);
}

// Seconds during which a panel fading out and one fading in (the same 0.35 s fade the input loop
// runs) are both drawn fully opaque, for a given rule deciding whether a layer is drawn opaque.
static float OpaqueOverlapSeconds(float refreshHz, const std::function<bool(float)> &drawnOpaque) {
    constexpr float kFadeSeconds = 0.35f;
    const float dt = 1.0f / refreshHz;
    float outgoing = 1.0f;
    float incoming = 0.0f;
    float overlap = 0.0f;
    for (int frame = 0; frame < static_cast<int>(refreshHz); ++frame) {
        outgoing = MoveTowards(outgoing, 0.0f, dt / kFadeSeconds);
        incoming = MoveTowards(incoming, 1.0f, dt / kFadeSeconds);
        if (drawnOpaque(outgoing) && drawnOpaque(incoming)) {
            overlap += dt;
        }
    }
    return overlap;
}

static void TestFallbackFadeNeverStacksTwoOpaqueLayers() {
    for (float hz : {72.0f, 90.0f, 120.0f}) {
        const float fallback = OpaqueOverlapSeconds(hz, [](float alpha) {
            const PanelLayerFade fade = ResolvePanelLayerFade(alpha, false);
            return fade.submit && fade.colorScaleAlpha == 1.0f;
        });
        assert(fallback == 0.0f);
        // The rule it replaces drew every layer above 5% alpha fully opaque.
        const float previous = OpaqueOverlapSeconds(hz, [](float alpha) { return alpha > kPanelLayerMinAlpha; });
        assert(previous > 0.25f);
    }
    std::cout << "[PASS] TestFallbackFadeNeverStacksTwoOpaqueLayers\n";
}

static void TestColorScaleFadesTheLayer() {
    const PanelLayerFade half = ResolvePanelLayerFade(0.3f, true);
    assert(half.submit);
    assert(half.colorScaleAlpha == 0.3f);
    assert(!ResolvePanelLayerFade(0.04f, true).submit);
    assert(ResolvePanelLayerFade(1.0f, true).colorScaleAlpha == 1.0f);
    // Fallback: drawn only above mid-fade, which is also where input reaches the panel.
    assert(!ResolvePanelLayerFade(0.5f, false).submit);
    assert(ResolvePanelLayerFade(0.51f, false).submit);
    std::cout << "[PASS] TestColorScaleFadesTheLayer\n";
}

static void TestDockedAzimuthClearsHomeAndBrowser() {
    constexpr float kPi = 3.14159265358979323846f;
    constexpr float kModalWidth = 1.2f;
    constexpr float kModalDistance = 2.4f;
    constexpr float kBrowserCentralAngle = 1.0435f;
    const float modalHalfDeg = std::atan2(0.5f * kModalWidth, kModalDistance) * 180.0f / kPi;
    for (float uiFovDeg : {50.0f, 80.0f, 100.0f}) {
        const float uiCentralAngle = uiFovDeg * kPi / 180.0f;
        const float occupiedHalf = 0.5f * std::max(uiCentralAngle, kBrowserCentralAngle);
        const float azimuth = ClearDockedAzimuthDeg(38.0f, kModalWidth, kModalDistance, occupiedHalf);
        // The docked panel's inner edge lies outside both the Home and the browser.
        assert(azimuth - modalHalfDeg > 0.5f * uiFovDeg);
        assert(azimuth - modalHalfDeg > 0.5f * kBrowserCentralAngle * 180.0f / kPi);
        // The left side mirrors it.
        assert(ClearDockedAzimuthDeg(-38.0f, kModalWidth, kModalDistance, occupiedHalf) == -azimuth);
    }
    // An azimuth that is already clear is kept.
    assert(ClearDockedAzimuthDeg(80.0f, kModalWidth, kModalDistance, 40.0f * kPi / 180.0f) == 80.0f);
    std::cout << "[PASS] TestDockedAzimuthClearsHomeAndBrowser\n";
}

int main() {
    TestBrowserHidesHomeAndControls();
    TestWithoutBrowserPanelsFollowTheirTimers();
    TestFullStatsKeepsHomeAndHidesControls();
    TestControlsNeverPopOverBrowserOrFullStats();
    TestExclusionSnapsWithoutColorScale();
    TestButtonsLeavePanelsAloneWhileBrowserIsOpen();
    TestFallbackFadeNeverStacksTwoOpaqueLayers();
    TestColorScaleFadesTheLayer();
    TestDockedAzimuthClearsHomeAndBrowser();
    return 0;
}
