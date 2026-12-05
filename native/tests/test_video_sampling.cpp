#include "video_sampling.h"

#include <cassert>
#include <cmath>
#include <cstdio>

using video_sampling::Taps3x3;
using video_sampling::Vec2;

namespace {

constexpr float kPi = 3.14159265358979323846f;

Taps3x3 Rows(float north, float middle, float south) {
    Taps3x3 t;
    for (int col = 0; col < 3; col++) {
        t.v[0][col] = north;
        t.v[1][col] = middle;
        t.v[2][col] = south;
    }
    return t;
}

Taps3x3 Columns(float west, float middle, float east) {
    Taps3x3 t;
    for (auto &row : t.v) {
        row[0] = west;
        row[1] = middle;
        row[2] = east;
    }
    return t;
}

// UV derivatives of a video drawn at `texelsPerPixel`, rolled by `degrees` on screen.
void RotatedDerivatives(float degrees, float texelsPerPixel, Vec2 texelSize, Vec2 &dUvDx, Vec2 &dUvDy) {
    const float r = degrees * kPi / 180.0f;
    dUvDx = {std::cos(r) * texelsPerPixel * texelSize.x, std::sin(r) * texelsPerPixel * texelSize.y};
    dUvDy = {-std::sin(r) * texelsPerPixel * texelSize.x, std::cos(r) * texelsPerPixel * texelSize.y};
}

} // namespace

// A horizontal edge runs east-west: the east and west taps lie on it and must outweigh north and south.
static void TestHorizontalEdgeWeightsEastWestHigher() {
    const Taps3x3 edge = Rows(1.0f, 1.0f, 0.0f);
    const video_sampling::SgsrGradients g = video_sampling::ComputeSgsrGradients(edge);
    assert(g.vertical > 0.0f);
    assert(g.horizontal == 0.0f);

    const video_sampling::SgsrCardinalWeights w = video_sampling::ComputeSgsrCardinalWeights(g);
    assert(w.eastWest > w.northSouth);
    printf("[PASS] TestHorizontalEdgeWeightsEastWestHigher\n");
}

static void TestVerticalEdgeWeightsNorthSouthHigher() {
    const video_sampling::SgsrGradients g = video_sampling::ComputeSgsrGradients(Columns(0.0f, 1.0f, 1.0f));
    const video_sampling::SgsrCardinalWeights w = video_sampling::ComputeSgsrCardinalWeights(g);
    assert(w.northSouth > w.eastWest);
    printf("[PASS] TestVerticalEdgeWeightsNorthSouthHigher\n");
}

// The bright side of a step edge must not take in the dark side. Smoothing across the edge pulled it to ~0.75; the
// diagonal taps still leave about 0.03.
static void TestStepEdgeKeepsTheCenterSide() {
    for (float sharpness : {0.15f, 0.35f, 0.6f, 1.0f}) {
        const float out = video_sampling::ApplySgsr1(Columns(0.0f, 1.0f, 1.0f), sharpness);
        assert(std::fabs(out - 1.0f) < 0.05f);
        const float outRows = video_sampling::ApplySgsr1(Rows(1.0f, 1.0f, 0.0f), sharpness);
        assert(std::fabs(outRows - 1.0f) < 0.05f);
    }
    printf("[PASS] TestStepEdgeKeepsTheCenterSide\n");
}

// One-texel lines are the finest detail a video carries; the filter must not average them away.
static void TestFinestDetailIsKept() {
    for (float sharpness : {0.15f, 0.35f, 0.6f, 1.0f}) {
        assert(std::fabs(video_sampling::ApplySgsr1(Columns(1.0f, 0.0f, 1.0f), sharpness)) < 0.02f);
        assert(std::fabs(video_sampling::ApplySgsr1(Rows(0.0f, 1.0f, 0.0f), sharpness) - 1.0f) < 0.02f);

        Taps3x3 checker;
        for (int row = 0; row < 3; row++) {
            for (int col = 0; col < 3; col++) {
                checker.v[row][col] = ((row + col) % 2 == 0) ? 0.8f : 0.2f;
            }
        }
        assert(std::fabs(video_sampling::ApplySgsr1(checker, sharpness) - 0.8f) < 0.02f);
    }
    printf("[PASS] TestFinestDetailIsKept\n");
}

static void TestFlatRegionIsUnchanged() {
    const float out = video_sampling::ApplySgsr1(Rows(0.4f, 0.4f, 0.4f), 0.6f);
    assert(std::fabs(out - 0.4f) < 1e-5f);
    printf("[PASS] TestFlatRegionIsUnchanged\n");
}

// Rolling the head does not change how many texels a pixel covers, so it must not switch filters.
static void TestHeadRollAtOneToOneIsNotMinified() {
    const Vec2 texelSize{1.0f / 3840.0f, 1.0f / 2160.0f};
    for (int degrees = 0; degrees <= 45; degrees++) {
        Vec2 dx;
        Vec2 dy;
        RotatedDerivatives(static_cast<float>(degrees), 1.0f, texelSize, dx, dy);
        assert(std::fabs(video_sampling::TexelFootprint(dx, dy, texelSize) - 1.0f) < 1e-3f);
        assert(!video_sampling::IsVideoMinified(dx, dy, texelSize));
    }
    printf("[PASS] TestHeadRollAtOneToOneIsNotMinified\n");
}

static void TestRealMinificationIsDetected() {
    const Vec2 texelSize{1.0f / 3840.0f, 1.0f / 2160.0f};
    for (int degrees = 0; degrees <= 45; degrees += 5) {
        Vec2 dx;
        Vec2 dy;
        RotatedDerivatives(static_cast<float>(degrees), 1.2f, texelSize, dx, dy);
        assert(video_sampling::IsVideoMinified(dx, dy, texelSize));
    }

    // Grazing view of a curved screen: one screen axis covers 2 texels, the other 1.
    const Vec2 dx{2.0f * texelSize.x, 0.0f};
    const Vec2 dy{0.0f, 1.0f * texelSize.y};
    assert(std::fabs(video_sampling::TexelFootprint(dx, dy, texelSize) - 2.0f) < 1e-4f);
    assert(video_sampling::IsVideoMinified(dx, dy, texelSize));
    printf("[PASS] TestRealMinificationIsDetected\n");
}

static void TestMagnificationIsNotMinified() {
    const Vec2 texelSize{1.0f / 1920.0f, 1.0f / 1080.0f};
    Vec2 dx;
    Vec2 dy;
    RotatedDerivatives(30.0f, 0.5f, texelSize, dx, dy);
    assert(!video_sampling::IsVideoMinified(dx, dy, texelSize));
    printf("[PASS] TestMagnificationIsNotMinified\n");
}

int main() {
    printf("--- Executing unit tests for video_sampling.h ---\n");
    TestHorizontalEdgeWeightsEastWestHigher();
    TestVerticalEdgeWeightsNorthSouthHigher();
    TestStepEdgeKeepsTheCenterSide();
    TestFinestDetailIsKept();
    TestFlatRegionIsUnchanged();
    TestHeadRollAtOneToOneIsNotMinified();
    TestRealMinificationIsDetected();
    TestMagnificationIsNotMinified();
    printf("--- All video_sampling.h unit tests passed successfully! ---\n");
    return 0;
}
