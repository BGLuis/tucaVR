#include "layer_settings.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <initializer_list>

using vrplayer::ResolveProjectionLayerSettingsFlags;

namespace {

constexpr uint64_t kSharpening = vrplayer::kLayerSettingsQualitySharpening;

} // namespace

// Without XR_FB_composition_layer_settings the layer must not chain the struct at all.
static void TestNoSettingsWithoutTheExtension() {
    for (bool upscaling : {false, true}) {
        assert(ResolveProjectionLayerSettingsFlags(false, upscaling) == 0);
    }
    printf("[PASS] TestNoSettingsWithoutTheExtension\n");
}

// With upscaling off, omit XrCompositionLayerSettingsFB so OFF is truly unfiltered and
// matches stats.mqsrEnabled (supportsMqsr && upscalingEnabled).
static void TestUpscalingOffOmitsLayerSettings() {
    assert(ResolveProjectionLayerSettingsFlags(true, false) == 0);
    printf("[PASS] TestUpscalingOffOmitsLayerSettings\n");
}

// AUTO_LAYER_FILTER softens the projection layer on Quest 3 (#354); supersampling is omitted
// because 0x08 won the A/B and the eye buffer is never rendered above 1.0x.
static void TestUpscalingOnUsesSharpeningOnly() {
    assert(ResolveProjectionLayerSettingsFlags(true, true) == kSharpening);
    printf("[PASS] TestUpscalingOnUsesSharpeningOnly\n");
}

int main() {
    printf("--- Executing unit tests for layer_settings.h ---\n");
    TestNoSettingsWithoutTheExtension();
    TestUpscalingOffOmitsLayerSettings();
    TestUpscalingOnUsesSharpeningOnly();
    printf("--- All layer_settings.h unit tests passed successfully! ---\n");
    return 0;
}
