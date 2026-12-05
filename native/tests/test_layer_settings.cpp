#include "layer_settings.h"

#include <cassert>
#include <cstdio>
#include <initializer_list>

using vrplayer::ResolveProjectionLayerSettingsFlags;

namespace {

constexpr XrCompositionLayerSettingsFlagsFB kAuto = XR_COMPOSITION_LAYER_SETTINGS_AUTO_LAYER_FILTER_BIT_META;
constexpr XrCompositionLayerSettingsFlagsFB kSharpening = XR_COMPOSITION_LAYER_SETTINGS_QUALITY_SHARPENING_BIT_FB;
constexpr XrCompositionLayerSettingsFlagsFB kSuperSampling =
    XR_COMPOSITION_LAYER_SETTINGS_QUALITY_SUPER_SAMPLING_BIT_FB;

} // namespace

// Without XR_FB_composition_layer_settings the layer must not chain the struct at all.
static void TestNoSettingsWithoutTheExtension() {
    for (bool autoFilter : {false, true}) {
        for (bool upscaling : {false, true}) {
            assert(ResolveProjectionLayerSettingsFlags(false, autoFilter, upscaling) == 0);
        }
    }
    printf("[PASS] TestNoSettingsWithoutTheExtension\n");
}

// An extension's enum is only valid once the extension is enabled on the instance.
static void TestAutoFilterNeedsItsExtension() {
    for (bool upscaling : {false, true}) {
        const XrCompositionLayerSettingsFlagsFB flags = ResolveProjectionLayerSettingsFlags(true, false, upscaling);
        assert((flags & kAuto) == 0);
        assert(flags == kSharpening);
    }
    printf("[PASS] TestAutoFilterNeedsItsExtension\n");
}

static void TestUpscalingOffKeepsSharpeningOnly() {
    assert(ResolveProjectionLayerSettingsFlags(true, true, false) == kSharpening);
    printf("[PASS] TestUpscalingOffKeepsSharpeningOnly\n");
}

// AUTO_LAYER_FILTER must come with a candidate pool (xrEndFrame fails validation if it is the only bit). Supersampling
// is offered only here, where the runtime applies it just when it helps.
static void TestAutoFilterOffersSharpeningAndSuperSampling() {
    const XrCompositionLayerSettingsFlagsFB flags = ResolveProjectionLayerSettingsFlags(true, true, true);
    assert(flags == (kAuto | kSharpening | kSuperSampling));
    printf("[PASS] TestAutoFilterOffersSharpeningAndSuperSampling\n");
}

int main() {
    printf("--- Executing unit tests for layer_settings.h ---\n");
    TestNoSettingsWithoutTheExtension();
    TestAutoFilterNeedsItsExtension();
    TestUpscalingOffKeepsSharpeningOnly();
    TestAutoFilterOffersSharpeningAndSuperSampling();
    printf("--- All layer_settings.h unit tests passed successfully! ---\n");
    return 0;
}
