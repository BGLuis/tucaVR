#include "video_layer.h"

#include <cassert>
#include <cstdio>

using vrplayer::ChooseVideoLayerExtent;
using vrplayer::ComputeEyeCrop;
using vrplayer::ComputeFlatVideoLayerExtent;
using vrplayer::ComputeVideoLayerExtent;
using vrplayer::DirectVideoLayerInputs;
using vrplayer::ShouldUseDirectVideoLayer;
using vrplayer::VideoLayerExtent;
using vrplayer::VideoLayerLayout;

static DirectVideoLayerInputs EligibleInputs() {
    DirectVideoLayerInputs in;
    in.featureEnabled = true;
    in.screenMode = ScreenMode::Flat2D;
    in.hasVideoFrame = true;
    in.swapchainsReady = true;
    return in;
}

static void TestEquirectNeedsTheExtensionAndFullSizeContent() {
    DirectVideoLayerInputs in = EligibleInputs();
    in.screenMode = ScreenMode::Vr180SBS;
    in.equirectSupported = true;
    in.contentFitsLayer = true;
    assert(ShouldUseDirectVideoLayer(in));

    in.equirectSupported = false;
    assert(!ShouldUseDirectVideoLayer(in));

    in.equirectSupported = true;
    in.contentFitsLayer = false;
    assert(!ShouldUseDirectVideoLayer(in));
    assert(!vrplayer::IsVideoLayerCandidate(in));

    in.screenMode = ScreenMode::Flat2D;
    assert(ShouldUseDirectVideoLayer(in));
    printf("[PASS] TestEquirectNeedsTheExtensionAndFullSizeContent\n");
}

static void TestSphereFitsOnlyWithoutDownscale() {
    using vrplayer::FitsVideoLayerWithoutDownscale;
    assert(FitsVideoLayerWithoutDownscale(7680, 3840, VideoLayerLayout::SideBySide, 4096, 4096));
    assert(FitsVideoLayerWithoutDownscale(3840, 7680, VideoLayerLayout::OverUnder, 4096, 4096));
    assert(!FitsVideoLayerWithoutDownscale(7680, 3840, VideoLayerLayout::Mono, 4096, 4096));
    assert(!FitsVideoLayerWithoutDownscale(7680, 3840, VideoLayerLayout::SideBySide, 2048, 4096));
    assert(!FitsVideoLayerWithoutDownscale(0, 3840, VideoLayerLayout::Mono, 4096, 4096));
    printf("[PASS] TestSphereFitsOnlyWithoutDownscale\n");
}

static void TestEquirectAnglesCoverTheRightPortionOfTheSphere() {
    constexpr float kPi = 3.14159265358979323846f;
    const auto hemisphere = vrplayer::ComputeEquirectLayerAngles(ScreenMode::Vr180SBS);
    assert(hemisphere.centralHorizontal == kPi);
    assert(vrplayer::ComputeEquirectLayerAngles(ScreenMode::Sphere180).centralHorizontal == kPi);
    const auto full = vrplayer::ComputeEquirectLayerAngles(ScreenMode::Sphere360OU);
    assert(full.centralHorizontal == 2.0f * kPi);
    assert(full.upperVertical == kPi * 0.5f);
    assert(full.lowerVertical == -kPi * 0.5f);
    printf("[PASS] TestEquirectAnglesCoverTheRightPortionOfTheSphere\n");
}

static void TestDirectPathCoversFlatAndEquirectModes() {
    for (uint32_t raw = 0; raw <= static_cast<uint32_t>(ScreenMode::Fisheye190SBS); ++raw) {
        DirectVideoLayerInputs in = EligibleInputs();
        in.screenMode = static_cast<ScreenMode>(raw);
        in.equirectSupported = true;
        in.contentFitsLayer = true;
        const bool expected = in.screenMode == ScreenMode::Flat2D || in.screenMode == ScreenMode::SBS ||
                              in.screenMode == ScreenMode::SBSHalf || in.screenMode == ScreenMode::OU ||
                              in.screenMode == ScreenMode::OUHalf || in.screenMode == ScreenMode::Sphere360 ||
                              in.screenMode == ScreenMode::Sphere180 || in.screenMode == ScreenMode::Sphere360SBS ||
                              in.screenMode == ScreenMode::Sphere360OU || in.screenMode == ScreenMode::Vr180SBS;
        assert(ShouldUseDirectVideoLayer(in) == expected);
    }
    printf("[PASS] TestDirectPathCoversFlatAndEquirectModes\n");
}

static void TestEveryDisqualifierFallsBackToTheEyeBuffer() {
    assert(ShouldUseDirectVideoLayer(EligibleInputs()));

    DirectVideoLayerInputs in = EligibleInputs();
    in.featureEnabled = false;
    assert(!ShouldUseDirectVideoLayer(in));

    in = EligibleInputs();
    in.hasVideoFrame = false;
    assert(!ShouldUseDirectVideoLayer(in));

    in = EligibleInputs();
    in.chromaKeyActive = true;
    assert(!ShouldUseDirectVideoLayer(in));

    in = EligibleInputs();
    in.screenMode = ScreenMode::SBS;
    in.packedAlphaActive = true;
    assert(!ShouldUseDirectVideoLayer(in));

    in = EligibleInputs();
    in.swapchainsReady = false;
    assert(!ShouldUseDirectVideoLayer(in));
    printf("[PASS] TestEveryDisqualifierFallsBackToTheEyeBuffer\n");
}

static DirectVideoLayerInputs PhotoInputs(ScreenMode mode) {
    DirectVideoLayerInputs in = EligibleInputs();
    in.hasVideoFrame = false;
    in.photoActive = true;
    in.screenMode = mode;
    in.equirectSupported = true;
    in.contentFitsLayer = true;
    return in;
}

static void TestPhotoUsesTheLayerInFlatAndEquirectModes() {
    for (ScreenMode mode : {ScreenMode::Flat2D, ScreenMode::SBS, ScreenMode::SBSHalf, ScreenMode::OU,
                            ScreenMode::OUHalf, ScreenMode::Sphere360, ScreenMode::Sphere180}) {
        assert(vrplayer::IsVideoLayerCandidate(PhotoInputs(mode)));
        assert(ShouldUseDirectVideoLayer(PhotoInputs(mode)));
    }
    // A photo shown over a paused video is still a photo: the decoded frame does not disqualify it.
    DirectVideoLayerInputs in = PhotoInputs(ScreenMode::Flat2D);
    in.hasVideoFrame = true;
    assert(ShouldUseDirectVideoLayer(in));

    in = PhotoInputs(ScreenMode::Sphere360);
    in.contentFitsLayer = false;
    assert(!ShouldUseDirectVideoLayer(in));
    printf("[PASS] TestPhotoUsesTheLayerInFlatAndEquirectModes\n");
}

static void TestPhotoKeepsTheEyeBufferForAlphaAndOtherProjections() {
    DirectVideoLayerInputs in = PhotoInputs(ScreenMode::SBS);
    in.packedAlphaActive = true;
    assert(!vrplayer::IsVideoLayerCandidate(in));

    in = PhotoInputs(ScreenMode::Flat2D);
    in.chromaKeyActive = true;
    assert(!vrplayer::IsVideoLayerCandidate(in));

    for (ScreenMode mode :
         {ScreenMode::Fisheye190, ScreenMode::Fisheye190SBS, ScreenMode::Cubemap3x2, ScreenMode::Cubemap6x1,
          ScreenMode::Cubemap3x2SBS, ScreenMode::EAC3x2, ScreenMode::EAC3x2SBS}) {
        assert(!vrplayer::IsVideoLayerCandidate(PhotoInputs(mode)));
    }

    in = PhotoInputs(ScreenMode::Flat2D);
    in.featureEnabled = false;
    assert(!vrplayer::IsVideoLayerCandidate(in));
    printf("[PASS] TestPhotoKeepsTheEyeBufferForAlphaAndOtherProjections\n");
}

static void TestPhotoZoomAndPanMoveTheLayer() {
    const vrplayer::PhotoPlacement still = vrplayer::ComputePhotoPlacement(1.6f, 0.9f, 1.0f, 0.0f, 0.0f);
    assert(still.offsetX == 0.0f && still.offsetY == 0.0f);
    assert(still.width == 1.6f && still.height == 0.9f);

    const vrplayer::PhotoPlacement zoomed = vrplayer::ComputePhotoPlacement(1.6f, 0.9f, 2.5f, -0.3f, 0.2f);
    assert(zoomed.offsetX == -0.3f && zoomed.offsetY == 0.2f);
    assert(zoomed.width == 1.6f * 2.5f && zoomed.height == 0.9f * 2.5f);

    // An unset zoom shows the photo at the screen size instead of collapsing it.
    const vrplayer::PhotoPlacement unset = vrplayer::ComputePhotoPlacement(1.6f, 0.9f, 0.0f, 0.0f, 0.0f);
    assert(unset.width == 1.6f && unset.height == 0.9f);
    printf("[PASS] TestPhotoZoomAndPanMoveTheLayer\n");
}

static void TestCurvedScreenNeedsTheCylinderExtension() {
    DirectVideoLayerInputs in = EligibleInputs();
    in.curvedScreen = true;
    in.cylinderSupported = false;
    assert(!ShouldUseDirectVideoLayer(in));
    in.cylinderSupported = true;
    assert(ShouldUseDirectVideoLayer(in));

    in.curvedScreen = false;
    in.cylinderSupported = false;
    assert(ShouldUseDirectVideoLayer(in));
    printf("[PASS] TestCurvedScreenNeedsTheCylinderExtension\n");
}

static void TestLayoutFollowsTheScreenMode() {
    assert(vrplayer::VideoLayerLayoutForMode(ScreenMode::Flat2D) == VideoLayerLayout::Mono);
    assert(vrplayer::VideoLayerLayoutForMode(ScreenMode::SBS) == VideoLayerLayout::SideBySide);
    assert(vrplayer::VideoLayerLayoutForMode(ScreenMode::SBSHalf) == VideoLayerLayout::SideBySide);
    assert(vrplayer::VideoLayerLayoutForMode(ScreenMode::OU) == VideoLayerLayout::OverUnder);
    assert(vrplayer::VideoLayerLayoutForMode(ScreenMode::OUHalf) == VideoLayerLayout::OverUnder);
    assert(vrplayer::VideoLayerLayoutForMode(ScreenMode::Sphere360) == VideoLayerLayout::Mono);
    assert(vrplayer::VideoLayerLayoutForMode(ScreenMode::Sphere180) == VideoLayerLayout::Mono);
    assert(vrplayer::VideoLayerLayoutForMode(ScreenMode::Sphere360SBS) == VideoLayerLayout::SideBySide);
    assert(vrplayer::VideoLayerLayoutForMode(ScreenMode::Vr180SBS) == VideoLayerLayout::SideBySide);
    assert(vrplayer::VideoLayerLayoutForMode(ScreenMode::Sphere360OU) == VideoLayerLayout::OverUnder);

    assert(!vrplayer::UsesPerEyeVideoLayers(VideoLayerLayout::Mono, false));
    assert(vrplayer::UsesPerEyeVideoLayers(VideoLayerLayout::SideBySide, false));
    assert(vrplayer::UsesPerEyeVideoLayers(VideoLayerLayout::OverUnder, false));
    assert(!vrplayer::UsesPerEyeVideoLayers(VideoLayerLayout::SideBySide, true));
    printf("[PASS] TestLayoutFollowsTheScreenMode\n");
}

static void TestExtentFollowsPerEyeContent() {
    constexpr uint32_t kLimit = 8192;

    auto mono4k = ComputeVideoLayerExtent(3840, 2160, VideoLayerLayout::Mono, kLimit, kLimit);
    assert(mono4k.width == 3840 && mono4k.height == 2160);

    auto fullSbs = ComputeVideoLayerExtent(7680, 2160, VideoLayerLayout::SideBySide, kLimit, kLimit);
    assert(fullSbs.width == 3840 && fullSbs.height == 2160);

    auto halfSbs = ComputeVideoLayerExtent(1920, 1080, VideoLayerLayout::SideBySide, kLimit, kLimit);
    assert(halfSbs.width == 960 && halfSbs.height == 1080);

    auto ou = ComputeVideoLayerExtent(3840, 2160, VideoLayerLayout::OverUnder, kLimit, kLimit);
    assert(ou.width == 3840 && ou.height == 1080);

    auto none = ComputeVideoLayerExtent(0, 1080, VideoLayerLayout::Mono, kLimit, kLimit);
    assert(none.width == 0 && none.height == 0);
    printf("[PASS] TestExtentFollowsPerEyeContent\n");
}

static void TestOversizeContentIsClampedKeepingAspect() {
    // 8K mono: capped by the 4096 axis limit, 16:9 preserved.
    auto mono8k = ComputeVideoLayerExtent(7680, 4320, VideoLayerLayout::Mono, 16384, 16384);
    assert(mono8k.width == 4096 && mono8k.height == 2304);

    // 8K full SBS: each eye is 7680x4320 and is capped the same way.
    auto sbs8k = ComputeVideoLayerExtent(15360, 4320, VideoLayerLayout::SideBySide, 16384, 16384);
    assert(sbs8k.width == 4096 && sbs8k.height == 2304);

    // A runtime limit lower than 4096 wins, on the height axis here.
    auto smallHeight = ComputeVideoLayerExtent(3840, 2160, VideoLayerLayout::Mono, 8192, 1080);
    assert(smallHeight.width == 1920 && smallHeight.height == 1080);

    // A runtime limit lower than 4096 on the width axis.
    auto smallWidth = ComputeVideoLayerExtent(3840, 2160, VideoLayerLayout::Mono, 2048, 8192);
    assert(smallWidth.width == 2048 && smallWidth.height == 1152);

    // Tall content is limited by its height.
    auto portrait = ComputeVideoLayerExtent(2160, 7680, VideoLayerLayout::Mono, 16384, 16384);
    assert(portrait.height == 4096 && portrait.width == 1152);

    // An unreported runtime limit still honours the 4096 cap.
    auto unreported = ComputeVideoLayerExtent(7680, 4320, VideoLayerLayout::Mono, 0, 0);
    assert(unreported.width == 4096 && unreported.height == 2304);

    // Never degenerates to an empty swapchain.
    auto sliver = ComputeVideoLayerExtent(16384, 2, VideoLayerLayout::Mono, 16384, 16384);
    assert(sliver.width == 4096 && sliver.height >= 1);
    printf("[PASS] TestOversizeContentIsClampedKeepingAspect\n");
}

static void TestTargetResolutionClamping() {
    constexpr uint32_t kLimit = 8192;

    // 4K mono downscaled to target 2410x1356:
    auto mono4k = ComputeVideoLayerExtent(3840, 2160, VideoLayerLayout::Mono, kLimit, kLimit, 2410, 1356);
    assert(mono4k.width == 2410 && mono4k.height == 1356);

    // 1080p mono with target 2410x1356 is smaller than target: keeps 1920x1080 (never upscaled)
    auto mono1080p = ComputeVideoLayerExtent(1920, 1080, VideoLayerLayout::Mono, kLimit, kLimit, 2410, 1356);
    assert(mono1080p.width == 1920 && mono1080p.height == 1080);

    // Full SBS 7680x2160 (each eye 3840x2160) with per-eye target 2410x1356:
    auto sbs4k = ComputeVideoLayerExtent(7680, 2160, VideoLayerLayout::SideBySide, kLimit, kLimit, 2410, 1356);
    assert(sbs4k.width == 2410 && sbs4k.height == 1356);

    // Zero target defaults to standard behavior
    auto untargeted = ComputeVideoLayerExtent(3840, 2160, VideoLayerLayout::Mono, kLimit, kLimit, 0, 0);
    assert(untargeted.width == 3840 && untargeted.height == 2160);

    printf("[PASS] TestTargetResolutionClamping\n");
}

static void TestSmallSizeChangesKeepTheSwapchains() {
    const VideoLayerExtent current{2000, 1124};
    const VideoLayerExtent full{3840, 2160};
    assert(ChooseVideoLayerExtent(current, full, current, full) == current);
    assert(ChooseVideoLayerExtent({}, full, current, full) == current);
    // Within 15% on both axes, either way: kept.
    assert(ChooseVideoLayerExtent(current, full, {2300, 1292}, full) == current);
    assert(ChooseVideoLayerExtent(current, full, {1700, 956}, full) == current);
    // Past 15% on one axis: rebuilt.
    assert((ChooseVideoLayerExtent(current, full, {2302, 1294}, full) == VideoLayerExtent{2302, 1294}));
    assert((ChooseVideoLayerExtent(current, full, {1698, 954}, full) == VideoLayerExtent{1698, 954}));
    // A rebuild close to the full size takes the full size, and the full size is kept down to 15% below it.
    assert(ChooseVideoLayerExtent(current, full, {3400, 1912}, full) == full);
    assert(ChooseVideoLayerExtent({}, full, {3400, 1912}, full) == full);
    assert(ChooseVideoLayerExtent(full, full, {3264, 1836}, full) == full);
    assert((ChooseVideoLayerExtent(full, full, {3262, 1834}, full) == VideoLayerExtent{3262, 1834}));
    printf("[PASS] TestSmallSizeChangesKeepTheSwapchains\n");
}

// The threshold absorbs screen movement, not a change of source: each video gets swapchains of its own size.
static void TestNewSourceGetsItsOwnSize() {
    const VideoLayerExtent hd{1920, 1080};
    const VideoLayerExtent dci2k{2048, 1080};
    assert(ChooseVideoLayerExtent(hd, hd, dci2k, dci2k) == dci2k);
    const VideoLayerExtent scope800{1920, 800};
    const VideoLayerExtent scope816{1920, 816};
    assert(ChooseVideoLayerExtent(scope800, scope800, scope816, scope816) == scope816);
    // A smaller video does not keep a larger swapchain.
    const VideoLayerExtent panel{2000, 1124};
    assert(ChooseVideoLayerExtent(panel, VideoLayerExtent{3840, 2160}, hd, hd) == hd);
    printf("[PASS] TestNewSourceGetsItsOwnSize\n");
}

struct ResizeRun {
    VideoLayerExtent last;
    uint32_t rebuilds = 0; // not counting the first creation
    bool shrank = false;
};

// Feeds one wanted size per frame through ChooseVideoLayerExtent, as PrepareVideoLayerChains does, and checks that the
// swapchains never lag the wanted size by more than the threshold.
template <typename WantedForFrame>
static ResizeRun SimulateFrames(VideoLayerExtent start, int frames, VideoLayerExtent full,
                                WantedForFrame wantedForFrame) {
    ResizeRun run{start};
    for (int frame = 0; frame <= frames; frame++) {
        const VideoLayerExtent wanted = wantedForFrame(frame);
        const VideoLayerExtent chosen = ChooseVideoLayerExtent(run.last, full, wanted, full);
        if (!(chosen == run.last)) {
            if (run.last.width != 0) {
                run.rebuilds++;
                run.shrank = run.shrank || chosen.width < run.last.width || chosen.height < run.last.height;
            }
            // A size a few pixels short of the full one would only cost one more rebuild later.
            assert(chosen == full || !vrplayer::WithinVideoLayerResizeThreshold(chosen, full));
            run.last = chosen;
        }
        assert(vrplayer::WithinVideoLayerResizeThreshold(run.last, wanted));
    }
    return run;
}

// Issue #300: the layer follows the screen the user sees, not the environment's default placement.
static void TestDraggingTheScreenCloserReachesFullSizeWithFewRebuilds() {
    constexpr uint32_t kLimit = 8192;
    constexpr float k16x9 = 16.0f / 9.0f;
    const VideoLayerExtent full = ComputeVideoLayerExtent(3840, 2160, VideoLayerLayout::Mono, kLimit, kLimit);
    const auto cinemaAt = [&](float distance) {
        return ComputeFlatVideoLayerExtent(3840, 2160, VideoLayerLayout::Mono, kLimit, kLimit, 6.0f, 3.375f, distance,
                                           k16x9);
    };

    // Cinema screen 6.0 x 3.375 m pulled from 7.5 m to 1.5 m, 1 cm per frame.
    const ResizeRun pulled =
        SimulateFrames({}, 600, full, [&](int frame) { return cinemaAt(7.5f - 0.01f * static_cast<float>(frame)); });
    assert(pulled.last == full);
    assert(!pulled.shrank && pulled.rebuilds >= 1 && pulled.rebuilds <= 6);

    // Same screen at 7.5 m, resized from 6 m to 12 m wide, 1 cm per frame.
    const ResizeRun scaled = SimulateFrames({}, 600, full, [&](int frame) {
        const float width = 6.0f + 0.01f * static_cast<float>(frame);
        return ComputeFlatVideoLayerExtent(3840, 2160, VideoLayerLayout::Mono, kLimit, kLimit, width, width / k16x9,
                                           7.5f, k16x9);
    });
    assert(scaled.last == full);
    assert(!scaled.shrank && scaled.rebuilds >= 1 && scaled.rebuilds <= 6);

    // Cinema as configured (8.0 x 4.5 m at 7.8 m), pulled to the 0.8 m limit.
    const ResizeRun cinema = SimulateFrames({}, 700, full, [&](int frame) {
        const float distance = 7.8f - 0.01f * static_cast<float>(frame);
        return ComputeFlatVideoLayerExtent(3840, 2160, VideoLayerLayout::Mono, kLimit, kLimit, 8.0f, 4.5f, distance,
                                           k16x9);
    });
    assert(cinema.last == full);
    assert(!cinema.shrank && cinema.rebuilds >= 1 && cinema.rebuilds <= 6);

    // A hand holding the screen at 6 m shakes it by 2 cm: the size wanted changes every frame, the swapchains stay put.
    const VideoLayerExtent settled = cinemaAt(6.0f);
    assert(settled.width < full.width && settled.height < full.height);
    const ResizeRun shaken = SimulateFrames(
        settled, 200, full, [&](int frame) { return cinemaAt(6.0f + ((frame % 2 == 0) ? 0.02f : -0.02f)); });
    assert(shaken.rebuilds == 0);

    // From full size, the screen goes back and forth 1 cm per frame between 4.8 and 5.4 m, across the distance where
    // the full size is left (~5.10 m) and the one where a first creation would take it (~4.96 m): one rebuild on the
    // way out, then the smaller swapchains hold, as going back to full needs a size 15% past them.
    const ResizeRun swayed = SimulateFrames(full, 1200, full, [&](int frame) {
        const int phase = frame % 120;
        const float offset = 0.01f * static_cast<float>(phase < 60 ? phase : 120 - phase);
        return cinemaAt(4.8f + offset);
    });
    assert(swayed.rebuilds == 1);

    // Void (2.4 m away) at full size, resized back and forth between 2.82 and 2.92 m wide, across the width where a
    // first creation would take the full size (~2.9 m): one rebuild on the way down, then none.
    const ResizeRun resized = SimulateFrames(full, 1000, full, [&](int frame) {
        const int phase = frame % 20;
        const float width = 2.82f + 0.01f * static_cast<float>(phase < 10 ? phase : 20 - phase);
        return ComputeFlatVideoLayerExtent(3840, 2160, VideoLayerLayout::Mono, kLimit, kLimit, width, width / k16x9,
                                           2.4f, k16x9);
    });
    assert(resized.rebuilds == 1);
    printf("[PASS] TestDraggingTheScreenCloserReachesFullSizeWithFewRebuilds\n");
}

// Issue #300: a Half SBS eye keeps every column in Cinema, where a 4K 2D picture is downscaled.
static void TestHalfStereoKeepsItsDisplayFootprint() {
    constexpr uint32_t kLimit = 8192;
    constexpr float k16x9 = 16.0f / 9.0f;
    const auto halfSbs = ComputeFlatVideoLayerExtent(3840, 2160, VideoLayerLayout::SideBySide, kLimit, kLimit, 6.0f,
                                                     3.375f, 7.5f, k16x9);
    assert(halfSbs.width == 1920 && halfSbs.height == 2160);
    const auto halfOu =
        ComputeFlatVideoLayerExtent(3840, 2160, VideoLayerLayout::OverUnder, kLimit, kLimit, 6.0f, 3.375f, 7.5f, k16x9);
    assert(halfOu.width == 3840 && halfOu.height == 1080);
    const auto flat4k =
        ComputeFlatVideoLayerExtent(3840, 2160, VideoLayerLayout::Mono, kLimit, kLimit, 6.0f, 3.375f, 7.5f, k16x9);
    assert(flat4k.width < 3840 && flat4k.height >= 1226);
    printf("[PASS] TestHalfStereoKeepsItsDisplayFootprint\n");
}

static void TestEyeCropRectangles() {
    auto mono = ComputeEyeCrop(VideoLayerLayout::Mono, 1, false);
    assert(mono.offsetU == 0.0f && mono.offsetV == 0.0f && mono.scaleU == 1.0f && mono.scaleV == 1.0f);

    auto sbsLeft = ComputeEyeCrop(VideoLayerLayout::SideBySide, 0, false);
    assert(sbsLeft.offsetU == 0.0f && sbsLeft.scaleU == 0.5f && sbsLeft.offsetV == 0.0f && sbsLeft.scaleV == 1.0f);
    auto sbsRight = ComputeEyeCrop(VideoLayerLayout::SideBySide, 1, false);
    assert(sbsRight.offsetU == 0.5f && sbsRight.scaleU == 0.5f && sbsRight.scaleV == 1.0f);

    auto ouLeft = ComputeEyeCrop(VideoLayerLayout::OverUnder, 0, false);
    assert(ouLeft.offsetV == 0.0f && ouLeft.scaleV == 0.5f && ouLeft.offsetU == 0.0f && ouLeft.scaleU == 1.0f);
    auto ouRight = ComputeEyeCrop(VideoLayerLayout::OverUnder, 1, false);
    assert(ouRight.offsetV == 0.5f && ouRight.scaleV == 0.5f && ouRight.scaleU == 1.0f);
    printf("[PASS] TestEyeCropRectangles\n");
}

static void TestSwappedEyesExchangeTheHalves() {
    auto sbsLeft = ComputeEyeCrop(VideoLayerLayout::SideBySide, 0, true);
    assert(sbsLeft.offsetU == 0.5f);
    auto sbsRight = ComputeEyeCrop(VideoLayerLayout::SideBySide, 1, true);
    assert(sbsRight.offsetU == 0.0f);

    auto ouLeft = ComputeEyeCrop(VideoLayerLayout::OverUnder, 0, true);
    assert(ouLeft.offsetV == 0.5f);
    auto ouRight = ComputeEyeCrop(VideoLayerLayout::OverUnder, 1, true);
    assert(ouRight.offsetV == 0.0f);
    printf("[PASS] TestSwappedEyesExchangeTheHalves\n");
}

int main() {
    printf("--- Executing unit tests for video_layer.h ---\n");
    TestDirectPathCoversFlatAndEquirectModes();
    TestEquirectNeedsTheExtensionAndFullSizeContent();
    TestSphereFitsOnlyWithoutDownscale();
    TestEquirectAnglesCoverTheRightPortionOfTheSphere();
    TestEveryDisqualifierFallsBackToTheEyeBuffer();
    TestPhotoUsesTheLayerInFlatAndEquirectModes();
    TestPhotoKeepsTheEyeBufferForAlphaAndOtherProjections();
    TestPhotoZoomAndPanMoveTheLayer();
    TestCurvedScreenNeedsTheCylinderExtension();
    TestLayoutFollowsTheScreenMode();
    TestExtentFollowsPerEyeContent();
    TestOversizeContentIsClampedKeepingAspect();
    TestTargetResolutionClamping();
    TestSmallSizeChangesKeepTheSwapchains();
    TestNewSourceGetsItsOwnSize();
    TestDraggingTheScreenCloserReachesFullSizeWithFewRebuilds();
    TestHalfStereoKeepsItsDisplayFootprint();
    TestEyeCropRectangles();
    TestSwappedEyesExchangeTheHalves();
    printf("--- All video_layer.h unit tests passed successfully! ---\n");
    return 0;
}
