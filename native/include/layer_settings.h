#pragma once

#include <cstdint>

// XR_FB_composition_layer_settings flags for the composition layers. The renderer in vr_player_app_vulkan.cpp chains
// them; the choice lives here so the host tests can check it.

namespace vrplayer {

// XrCompositionLayerSettingsFlagBitsFB values. The host tests build against the distro OpenXR headers, which can
// predate these extensions (Ubuntu 24.04 ships 1.0.20), so they are restated here; vr_player_app_vulkan.cpp checks
// them against the SDK headers with static_asserts.
constexpr uint64_t kLayerSettingsQualitySharpening = 0x00000008u;

// Flags for the eye-buffer projection layer. 0 means the layer chains no XrCompositionLayerSettingsFB, whose
// layerFlags must not be 0.
inline uint64_t ResolveProjectionLayerSettingsFlags(bool compositionLayerSettingsEnabled, bool upscalingEnabled) {
    if (!compositionLayerSettingsEnabled || !upscalingEnabled) {
        return 0;
    }
    // Keep QUALITY_SHARPENING alone when upscaling is on. Quest 3 hardware testing (#354) showed that
    // AUTO_LAYER_FILTER_BIT_META softens the projection layer by ~51% in QUAL (6407 -> 3137 with
    // supersampling, 6452 -> 3170 without) and ~57-59% in PERF (4716 -> 1946..2021), while 0x08 vs
    // unfiltered 0 raises text-crop Laplacian variance from 3271 to 6905 (+111%) in QUAL and 5059 (+55%) in PERF.
    return kLayerSettingsQualitySharpening;
}

} // namespace vrplayer
