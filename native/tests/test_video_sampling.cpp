#include "video_sampling.h"

#include <cassert>
#include <cmath>
#include <cstdio>

using video_sampling::Taps3x3;

namespace {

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

int main() {
    printf("--- Executing unit tests for video_sampling.h ---\n");
    TestHorizontalEdgeWeightsEastWestHigher();
    TestVerticalEdgeWeightsNorthSouthHigher();
    TestStepEdgeKeepsTheCenterSide();
    TestFinestDetailIsKept();
    TestFlatRegionIsUnchanged();
    printf("--- All video_sampling.h unit tests passed successfully! ---\n");
    return 0;
}
