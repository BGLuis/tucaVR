#include "virtual_screen.h"

#include <cassert>
#include <cmath>
#include <cstdio>

static bool Near(float a, float b, float eps = 0.001f) {
    return std::fabs(a - b) <= eps;
}

static void TestSelectScreenByRayHit() {
    using vrplayer::kNoScreen;
    using vrplayer::SelectScreenByRayHit;

    // A miss on both screens selects none, so the grip does nothing.
    assert(SelectScreenByRayHit({-1.0f, -1.0f}) == kNoScreen);
    assert(SelectScreenByRayHit({0.0f, 0.0f}) == kNoScreen);

    // A single hit selects that screen, the second one included.
    assert(SelectScreenByRayHit({2.0f, -1.0f}) == 0);
    assert(SelectScreenByRayHit({-1.0f, 3.0f}) == 1);

    // Both hit: the nearer one is in front and is the one the user sees under the laser.
    assert(SelectScreenByRayHit({4.0f, 2.5f}) == 1);
    assert(SelectScreenByRayHit({2.5f, 4.0f}) == 0);

    // Exactly overlapping screens keep the main one, as before the second screen existed.
    assert(SelectScreenByRayHit({3.0f, 3.0f}) == 0);
    printf("[PASS] TestSelectScreenByRayHit\n");
}

static void TestClampScreenPosition() {
    using vrplayer::ClampScreenPosition;

    const XrVector3f inside = ClampScreenPosition({1.0f, 1.5f, -2.0f});
    assert(Near(inside.x, 1.0f) && Near(inside.y, 1.5f) && Near(inside.z, -2.0f));

    // Same room limits the main screen's grab code has always used.
    const XrVector3f outside = ClampScreenPosition({9.0f, -1.0f, 0.5f});
    assert(Near(outside.x, 4.0f) && Near(outside.y, 0.3f) && Near(outside.z, -0.8f));
    const XrVector3f far = ClampScreenPosition({-9.0f, 9.0f, -20.0f});
    assert(Near(far.x, -4.0f) && Near(far.y, 3.5f) && Near(far.z, -10.0f));
    printf("[PASS] TestClampScreenPosition\n");
}

static void TestBoundWidthAndGrabDistanceClamps() {
    assert(Near(vrplayer::ClampScreenBoundWidth(0.1f), 0.8f));
    assert(Near(vrplayer::ClampScreenBoundWidth(3.0f), 3.0f));
    assert(Near(vrplayer::ClampScreenBoundWidth(20.0f), 8.0f));
    assert(Near(vrplayer::ClampGrabDistance(0.2f), 0.8f));
    assert(Near(vrplayer::ClampGrabDistance(9.0f), 8.0f));
    printf("[PASS] TestBoundWidthAndGrabDistanceClamps\n");
}

static void TestPlaceSecondScreenBesideMain() {
    using vrplayer::PlaceSecondScreen;

    const XrVector3f mainPos = {0.0f, 1.5f, -2.4f};
    const vrplayer::VirtualScreen s = PlaceSecondScreen(mainPos, 2.8f, 16.0f / 9.0f);

    // Half the main width, fitted 16:9.
    assert(Near(s.boundWidth, 1.4f));
    assert(Near(s.scale.x, 1.4f) && Near(s.scale.y, 1.4f * 9.0f / 16.0f));

    // Left edge of the second screen starts one gap after the main screen's right edge: no overlap.
    const float mainRight = mainPos.x + 2.8f / 2.0f;
    const float secondLeft = s.position.x - s.scale.x / 2.0f;
    assert(Near(secondLeft - mainRight, vrplayer::kSecondScreenGap));
    assert(Near(s.position.y, mainPos.y) && Near(s.position.z, mainPos.z));

    // A new screen is not bound to any player until the bridge allocates a handle.
    assert(!s.IsOpen());
    printf("[PASS] TestPlaceSecondScreenBesideMain\n");
}

static void TestPlaceSecondScreenStaysInsideRoomLimits() {
    // Main screen pushed to the right edge: the second one is clamped back to x = 4 instead of leaving the room.
    const vrplayer::VirtualScreen s = vrplayer::PlaceSecondScreen({3.5f, 1.5f, -3.0f}, 2.8f, 16.0f / 9.0f);
    assert(Near(s.position.x, 4.0f));

    // A tiny main screen still gives a grabbable second screen.
    const vrplayer::VirtualScreen small = vrplayer::PlaceSecondScreen({0.0f, 1.5f, -2.0f}, 0.5f, 16.0f / 9.0f);
    assert(Near(small.boundWidth, vrplayer::kMinScreenBoundWidth));

    // Vertical content fits by height inside the same 16:9 box.
    const vrplayer::VirtualScreen tall = vrplayer::PlaceSecondScreen({0.0f, 1.5f, -2.0f}, 2.8f, 9.0f / 16.0f);
    assert(Near(tall.scale.y, 1.4f * 9.0f / 16.0f));
    assert(tall.scale.x < tall.scale.y);
    printf("[PASS] TestPlaceSecondScreenStaysInsideRoomLimits\n");
}

int main() {
    TestSelectScreenByRayHit();
    TestClampScreenPosition();
    TestBoundWidthAndGrabDistanceClamps();
    TestPlaceSecondScreenBesideMain();
    TestPlaceSecondScreenStaysInsideRoomLimits();
    printf("All virtual_screen tests passed.\n");
    return 0;
}
