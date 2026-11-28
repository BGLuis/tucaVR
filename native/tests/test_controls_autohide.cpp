#include "controls_autohide.h"

#include <cassert>
#include <iostream>

using namespace vrplayer;

static ControlsActivity Playing() {
    ControlsActivity a;
    a.hasActiveMedia = true;
    a.isPlaying = true;
    return a;
}

// Holding the seekbar still while the scrub preview is generated: the controller reads as
// stationary, and before the fix the panel faded after 1 s, which ended the drag.
static void TestHeldSeekbarDragKeepsControlsVisibleWhenStill() {
    ControlsActivity a = Playing();
    a.touchHeldOnControls = true;
    a.controllerStationary = true;
    a.hoveringControls = true;
    assert(ControlsInteractionActive(a));
    assert(ControlsAutoHideTimeout(a, 5.0f, 1.0f) == 5.0f);

    // The ray may slide off the panel edge during the drag; the held touch still counts.
    a.hoveringControls = false;
    assert(ControlsInteractionActive(a));
    std::cout << "[PASS] TestHeldSeekbarDragKeepsControlsVisibleWhenStill\n";
}

static void TestRestingControllerStillHidesControlsDuringPlayback() {
    ControlsActivity a = Playing();
    a.hoveringControls = true;
    a.controllerStationary = true;
    assert(!ControlsInteractionActive(a));
    assert(ControlsAutoHideTimeout(a, 5.0f, 1.0f) == 1.0f);

    a.hitScreen = true;
    a.hoveringControls = false;
    assert(!ControlsInteractionActive(a));
    std::cout << "[PASS] TestRestingControllerStillHidesControlsDuringPlayback\n";
}

static void TestMovingPointerAndPausedPlaybackKeepControls() {
    ControlsActivity a = Playing();
    a.hoveringControls = true;
    assert(ControlsInteractionActive(a));

    ControlsActivity paused;
    paused.hasActiveMedia = true;
    assert(ControlsInteractionActive(paused));
    paused.explicitlyDismissed = true;
    assert(!ControlsInteractionActive(paused));
    std::cout << "[PASS] TestMovingPointerAndPausedPlaybackKeepControls\n";
}

static void TestNoMediaNeverKeepsControls() {
    ControlsActivity a;
    a.touchHeldOnControls = true;
    a.hoveringControls = true;
    assert(!ControlsInteractionActive(a));
    std::cout << "[PASS] TestNoMediaNeverKeepsControls\n";
}

int main() {
    TestHeldSeekbarDragKeepsControlsVisibleWhenStill();
    TestRestingControllerStillHidesControlsDuringPlayback();
    TestMovingPointerAndPausedPlaybackKeepControls();
    TestNoMediaNeverKeepsControls();
    std::cout << "--- All controls_autohide.h unit tests passed successfully! ---\n";
    return 0;
}
