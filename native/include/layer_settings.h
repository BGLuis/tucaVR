#pragma once

#include <openxr/openxr.h>

// XR_FB_composition_layer_settings flags for the composition layers. The renderer in vr_player_app_vulkan.cpp chains
// them; the choice lives here so the host tests can check it.

namespace vrplayer {

// Flags for the eye-buffer projection layer. 0 means the layer chains no XrCompositionLayerSettingsFB, whose
// layerFlags must not be 0.
inline XrCompositionLayerSettingsFlagsFB ResolveProjectionLayerSettingsFlags(bool compositionLayerSettingsEnabled,
                                                                             bool autoLayerFilterEnabled,
                                                                             bool upscalingEnabled) {
    if (!compositionLayerSettingsEnabled) {
        return 0;
    }
    XrCompositionLayerSettingsFlagsFB flags = XR_COMPOSITION_LAYER_SETTINGS_QUALITY_SHARPENING_BIT_FB;
    // AUTO_LAYER_FILTER_BIT_META exists only with XR_META_automatic_layer_filter enabled, and the other bits are the
    // candidates the runtime picks from. Supersampling is a candidate only: the eye buffer is never rendered above
    // 1.0x, so forcing it would cost GPU every frame, while auto filtering applies it only when it helps.
    if (autoLayerFilterEnabled && upscalingEnabled) {
        flags |= XR_COMPOSITION_LAYER_SETTINGS_QUALITY_SUPER_SAMPLING_BIT_FB |
                 XR_COMPOSITION_LAYER_SETTINGS_AUTO_LAYER_FILTER_BIT_META;
    }
    return flags;
}

} // namespace vrplayer
