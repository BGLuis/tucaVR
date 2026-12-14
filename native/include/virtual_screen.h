#pragma once

// Minimum multi-screen of Phase 0.6 (#49): a second flat video screen next to the main one. The main
// screen (index 0) keeps its transform in AppState's screen* fields, which the direct video layer,
// ambient halo, subtitles and persistence already read; only the extra screen is a VirtualScreen.

#include "screen_layout.h"
#include "vk_math.h"

#include <algorithm>
#include <cstdint>

namespace vrplayer {

constexpr int kMaxScreens = 2;
constexpr int kNoScreen = -1;
constexpr int kMainScreenIndex = 0;
constexpr int kSecondScreenIndex = 1;
// Mirrors media_logic::player_handles::INVALID_HANDLE (rust/media-logic/src/player_handles.rs).
constexpr uint32_t kInvalidPlayerHandle = UINT32_MAX;

// Limits shared by every screen's grip move/resize (see the grab code in vr_player_input_vulkan.h).
constexpr float kMinScreenBoundWidth = 0.8f;
constexpr float kMaxScreenBoundWidth = 8.0f;
constexpr float kMinGrabDistance = 0.8f;
constexpr float kMaxGrabDistance = 8.0f;
// Gap between the main screen's right edge and a newly opened second screen, in meters.
constexpr float kSecondScreenGap = 0.15f;

struct VirtualScreen {
    XrVector3f position = {0.0f, 1.5f, -2.4f};         // scene (base) space, like AppState::screenPosition
    float boundWidth = kDefaultBaseScreenWidth / 2.0f; // width of the 16:9 box the content is fitted into
    ScreenScale scale = ComputeUserBoundFit(kDefaultAspectRatio, kDefaultBaseScreenWidth / 2.0f);
    uint32_t handle = kInvalidPlayerHandle; // player handle in the Rust bridge

    bool IsOpen() const { return handle != kInvalidPlayerHandle; }
};

inline XrVector3f ClampScreenPosition(XrVector3f p) {
    p.x = std::max(-4.0f, std::min(p.x, 4.0f));
    p.y = std::max(0.3f, std::min(p.y, 3.5f));
    p.z = std::min(-0.8f, std::max(p.z, -10.0f));
    return p;
}

inline float ClampScreenBoundWidth(float width) {
    return std::max(kMinScreenBoundWidth, std::min(width, kMaxScreenBoundWidth));
}

inline float ClampGrabDistance(float distance) {
    return std::max(kMinGrabDistance, std::min(distance, kMaxGrabDistance));
}

// Screen the laser acts on: the nearest one it hits. hitT[i] <= 0 is a miss, as returned by rayHitsScreen /
// rayHitsQuad. Ties go to the lower index, so the main screen keeps priority when the two overlap exactly.
inline int SelectScreenByRayHit(const float (&hitT)[kMaxScreens]) {
    int selected = kNoScreen;
    for (int i = 0; i < kMaxScreens; ++i) {
        if (hitT[i] > 0.0f && (selected == kNoScreen || hitT[i] < hitT[selected])) {
            selected = i;
        }
    }
    return selected;
}

// Where a second screen opens when its environment has no saved transform: half the main screen's width,
// beside its right edge at the same height and depth, so both are in view and do not overlap. Clamped like a
// grabbed screen, so a main screen near the room's limit pushes the second one back inside it.
inline VirtualScreen PlaceSecondScreen(const XrVector3f &mainPosition, float mainScaleX, float contentAspect) {
    VirtualScreen screen;
    screen.boundWidth = ClampScreenBoundWidth(mainScaleX / 2.0f);
    screen.scale = ComputeUserBoundFit(contentAspect, screen.boundWidth);
    XrVector3f position = mainPosition;
    position.x += mainScaleX / 2.0f + kSecondScreenGap + screen.boundWidth / 2.0f;
    screen.position = ClampScreenPosition(position);
    return screen;
}

} // namespace vrplayer
