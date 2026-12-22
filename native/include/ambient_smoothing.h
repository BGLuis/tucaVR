#pragma once

#include <algorithm>

namespace vrplayer {

// Intensity fade duration for the Void halo and 3D room glow (vr_player_input_vulkan.h).
// Deliberately slower than kUiFadeDuration (0.35 s, vr_player_input_vulkan.h) to avoid peripheral flicker.
constexpr float kAmbientColorSmoothSeconds = 0.6f;

// First-order exponential time constant for the halo colour blend: 0.6 / ln(10) ~= 0.2606 s,
// so the halo reaches 90% of a colour step within 0.6 s.
constexpr float kAmbientColorBlendSeconds = 0.26f;

inline float ComputeAmbientColorBlend(float elapsedSec) {
    if (elapsedSec <= 0.0f) {
        return 0.0f;
    }
    return std::min(1.0f, elapsedSec / kAmbientColorBlendSeconds);
}

} // namespace vrplayer
