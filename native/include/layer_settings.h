#pragma once

#include <cstdint>

// XR_FB_composition_layer_settings flags for the composition layers. The renderer in vr_player_app_vulkan.cpp chains
// them; the choice lives here so the host tests can check it.

namespace vrplayer {

// XrCompositionLayerSettingsFlagBitsFB values. The host tests build against the distro OpenXR headers, which can
// predate these extensions (Ubuntu 24.04 ships 1.0.20), so they are restated here; vr_player_app_vulkan.cpp checks
// them against the SDK headers with static_asserts.
constexpr uint64_t kLayerSettingsQualitySuperSampling = 0x00000002u;
constexpr uint64_t kLayerSettingsQualitySharpening = 0x00000008u;
constexpr uint64_t kLayerSettingsAutoLayerFilter = 0x00000020u;

// Flags for the eye-buffer projection layer. 0 means the layer chains no XrCompositionLayerSettingsFB, whose
// layerFlags must not be 0.
inline uint64_t ResolveProjectionLayerSettingsFlags(bool compositionLayerSettingsEnabled, bool autoLayerFilterEnabled,
                                                    bool upscalingEnabled) {
    if (!compositionLayerSettingsEnabled) {
        return 0;
    }
    uint64_t flags = kLayerSettingsQualitySharpening;
    // AUTO_LAYER_FILTER_BIT_META exists only with XR_META_automatic_layer_filter enabled, and the other bits are the
    // candidates the runtime picks from. Supersampling is a candidate only: the eye buffer is never rendered above
    // 1.0x, so forcing it would cost GPU every frame, while auto filtering applies it only when it helps.
    if (autoLayerFilterEnabled && upscalingEnabled) {
        flags |= kLayerSettingsQualitySuperSampling | kLayerSettingsAutoLayerFilter;
    }
    return flags;
}

} // namespace vrplayer
