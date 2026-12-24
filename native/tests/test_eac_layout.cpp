#include "eac_layout.h"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>

using vrplayer::ComputeEacAtlasUv;
using vrplayer::EacAtlasPoint;

namespace {

constexpr float kTolerancePixels = 0.01f;

struct FacePoint {
    int column = 0;
    int row = 0;
    float u = 0.0f;
    float v = 0.0f;
};

// Pixel center to face position as ffmpeg writes an EAC picture: the padding steps of eac_to_xyz in
// libavfilter/vf_v360.c (n8.1.2), before its tan(). A result outside [0, 1] is a padding pixel.
FacePoint FfmpegEacPixelToFace(int i, int j, int width, int height) {
    const float pixelPad = 2.0f;
    const float uPad = pixelPad / static_cast<float>(width);
    const float vPad = pixelPad / static_cast<float>(height);
    float uf = (static_cast<float>(i) + 0.5f) / static_cast<float>(width);
    const float vf = (static_cast<float>(j) + 0.5f) / static_cast<float>(height);

    FacePoint p;
    uf = 3.0f * (uf - uPad) / (1.0f - 2.0f * uPad);
    if (uf < 0.0f) {
        p.column = 0;
    } else if (uf >= 3.0f) {
        p.column = 2;
    } else {
        p.column = static_cast<int>(std::floor(uf));
    }
    p.u = uf - static_cast<float>(p.column);
    p.row = static_cast<int>(std::floor(vf * 2.0f));
    p.v = (vf - vPad - 0.5f * static_cast<float>(p.row)) / (0.5f - 2.0f * vPad);
    return p;
}

// The player must read each point of the sphere from the pixel ffmpeg wrote it to. Mapping the faces over the full
// cells instead is up to 2 px off, in opposite directions on the two sides of an edge, and bends lines there.
void TestEveryPixelRoundTripsThroughFfmpegsLayout(int width, int height) {
    const float w = static_cast<float>(width);
    const float h = static_cast<float>(height);
    for (int j = 0; j < height; j += 7) {
        for (int i = 0; i < width; i++) {
            const FacePoint p = FfmpegEacPixelToFace(i, j, width, height);
            const EacAtlasPoint atlas = ComputeEacAtlasUv(p.column, p.row, p.u, p.v, w, h);
            assert(std::fabs(atlas.u * w - (static_cast<float>(i) + 0.5f)) < kTolerancePixels);
            assert(std::fabs(atlas.v * h - (static_cast<float>(j) + 0.5f)) < kTolerancePixels);
        }
    }
}

// Lines stay straight from left to front to right only if adjacent faces of a row meet at the same point.
void TestFacesOfARowTouch() {
    for (int column = 0; column < 2; column++) {
        const EacAtlasPoint end = ComputeEacAtlasUv(column, 0, 1.0f, 0.5f, 2880.0f, 1920.0f);
        const EacAtlasPoint start = ComputeEacAtlasUv(column + 1, 0, 0.0f, 0.5f, 2880.0f, 1920.0f);
        assert(std::fabs(end.u - start.u) * 2880.0f < kTolerancePixels);
    }
}

// The shader does not clamp EAC faces, so nothing it samples may come within the filter footprint of the other row or,
// in SBS, of the other eye.
void TestFacesKeepThePaddingFromTheRowBoundaryAndTheOuterEdges() {
    const float w = 2880.0f;
    const float h = 1920.0f;
    assert(std::fabs(ComputeEacAtlasUv(0, 0, 0.0f, 0.0f, w, h).u * w - 2.0f) < kTolerancePixels);
    assert(std::fabs(ComputeEacAtlasUv(2, 0, 1.0f, 0.0f, w, h).u * w - (w - 2.0f)) < kTolerancePixels);
    assert(std::fabs(ComputeEacAtlasUv(0, 0, 0.0f, 0.0f, w, h).v * h - 2.0f) < kTolerancePixels);
    assert(std::fabs(ComputeEacAtlasUv(0, 0, 0.0f, 1.0f, w, h).v * h - (h / 2.0f - 2.0f)) < kTolerancePixels);
    assert(std::fabs(ComputeEacAtlasUv(0, 1, 0.0f, 0.0f, w, h).v * h - (h / 2.0f + 2.0f)) < kTolerancePixels);
    assert(std::fabs(ComputeEacAtlasUv(0, 1, 0.0f, 1.0f, w, h).v * h - (h - 2.0f)) < kTolerancePixels);
}

void TestShaderUsesTheSamePadding() {
    std::ifstream file("native/shaders/vulkan/stereo_cubemap.frag");
    assert(file.good() && "run from repository root");
    const std::string source((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    const std::string name = "const float EAC_PADDING_TEXELS = ";
    const size_t at = source.find(name);
    assert(at != std::string::npos);
    assert(std::stof(source.substr(at + name.size())) == vrplayer::kEacPaddingTexels);
}

} // namespace

int main() {
    TestEveryPixelRoundTripsThroughFfmpegsLayout(2880, 1920);
    TestEveryPixelRoundTripsThroughFfmpegsLayout(1920, 1080);
    TestEveryPixelRoundTripsThroughFfmpegsLayout(3840, 2160);
    TestFacesOfARowTouch();
    TestFacesKeepThePaddingFromTheRowBoundaryAndTheOuterEdges();
    TestShaderUsesTheSamePadding();
    std::printf("[PASS] test_eac_layout\n");
    return 0;
}
