#include "layer_settings.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <initializer_list>

using vrplayer::ResolveProjectionLayerSettingsFlags;

namespace {

constexpr uint64_t kAuto = vrplayer::kLayerSettingsAutoLayerFilter;
constexpr uint64_t kSharpening = vrplayer::kLayerSettingsQualitySharpening;
constexpr uint64_t kSuperSampling = vrplayer::kLayerSettingsQualitySuperSampling;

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
        const uint64_t flags = ResolveProjectionLayerSettingsFlags(true, false, upscaling);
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
    const uint64_t flags = ResolveProjectionLayerSettingsFlags(true, true, true);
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
