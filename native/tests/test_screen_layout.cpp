#include "screen_layout.h"

#include <cassert>
#include <cmath>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <string>

static bool Near(float a, float b, float eps = 0.001f) {
    return std::fabs(a - b) <= eps;
}

static void TestCalculateContentAspectRatio() {
    using vrplayer::CalculateContentAspectRatio;
    using vrplayer::kDefaultAspectRatio;

    // Zero / invalid inputs fall back to 16:9 default
    assert(Near(CalculateContentAspectRatio(0, 0, ScreenMode::Flat2D), kDefaultAspectRatio));
    assert(Near(CalculateContentAspectRatio(1920, 0, ScreenMode::Flat2D), kDefaultAspectRatio));
    assert(Near(CalculateContentAspectRatio(0, 1080, ScreenMode::Flat2D), kDefaultAspectRatio));

    // Standard 16:9 2D
    assert(Near(CalculateContentAspectRatio(1920, 1080, ScreenMode::Flat2D), 16.0f / 9.0f));
    assert(Near(CalculateContentAspectRatio(3840, 2160, ScreenMode::Flat2D), 16.0f / 9.0f));
    assert(Near(CalculateContentAspectRatio(1280, 720, ScreenMode::Flat2D), 16.0f / 9.0f));

    // 2.39:1 Cinemascope 2D
    assert(Near(CalculateContentAspectRatio(1920, 803, ScreenMode::Flat2D), 1920.0f / 803.0f));
    assert(Near(CalculateContentAspectRatio(3840, 1606, ScreenMode::Flat2D), 3840.0f / 1606.0f));

    // 4:3 Classic 2D
    assert(Near(CalculateContentAspectRatio(1440, 1080, ScreenMode::Flat2D), 4.0f / 3.0f));
    assert(Near(CalculateContentAspectRatio(640, 480, ScreenMode::Flat2D), 4.0f / 3.0f));

    // 1:1 Square 2D
    assert(Near(CalculateContentAspectRatio(1080, 1080, ScreenMode::Flat2D), 1.0f));

    // 9:16 Vertical 2D
    assert(Near(CalculateContentAspectRatio(1080, 1920, ScreenMode::Flat2D), 9.0f / 16.0f));

    // Full SBS: two full frames side-by-side -> raw aspect divided by 2
    // 3840x1080 SBS -> each eye is 1920x1080 (16:9)
    assert(Near(CalculateContentAspectRatio(3840, 1080, ScreenMode::SBS), 16.0f / 9.0f));
    // 3840x803 SBS (Cinemascope) -> each eye is 1920x803 (2.39:1)
    assert(Near(CalculateContentAspectRatio(3840, 803, ScreenMode::SBS), 1920.0f / 803.0f));

    // Half SBS: already squeezed anamorphic 16:9 inside 1920x1080 container
    assert(Near(CalculateContentAspectRatio(1920, 1080, ScreenMode::SBSHalf), 16.0f / 9.0f));

    // Full OU: two full frames stacked vertically -> raw aspect multiplied by 2
    // 1920x2160 OU -> each eye is 1920x1080 (16:9)
    assert(Near(CalculateContentAspectRatio(1920, 2160, ScreenMode::OU), 16.0f / 9.0f));
    // 1920x1606 OU (Cinemascope) -> each eye is 1920x803 (2.39:1)
    assert(Near(CalculateContentAspectRatio(1920, 1606, ScreenMode::OU), 1920.0f / 803.0f));

    // Half OU: already squeezed anamorphic 16:9 inside 1920x1080 container
    assert(Near(CalculateContentAspectRatio(1920, 1080, ScreenMode::OUHalf), 16.0f / 9.0f));

    // Spherical / 360 / VR180 formats are mapped to sphere mesh, content aspect matches raw frame aspect
    assert(Near(CalculateContentAspectRatio(5760, 2880, ScreenMode::Vr180SBS), 5760.0f / 2880.0f));
    assert(Near(CalculateContentAspectRatio(3840, 1920, ScreenMode::Sphere360), 2.0f));

    // Extreme aspect ratios clamped to safe bounds
    float extremeWide = CalculateContentAspectRatio(100000, 1, ScreenMode::Flat2D);
    assert(extremeWide <= 20.0f);
    float extremeTall = CalculateContentAspectRatio(1, 100000, ScreenMode::Flat2D);
    assert(extremeTall >= 0.05f);

    std::cout << "[PASS] TestCalculateContentAspectRatio\n";
}

static void TestComputeFitBounds() {
    using vrplayer::ComputeFitBounds;
    using vrplayer::kDefaultBaseScreenHeight;
    using vrplayer::kDefaultBaseScreenWidth;

    const float baseW = 2.8f;
    const float baseH = 1.575f;

    // 16:9 exactly matches reference bounds
    {
        auto scale = ComputeFitBounds(16.0f / 9.0f, baseW, baseH);
        assert(Near(scale.x, baseW));
        assert(Near(scale.y, baseH));
        assert(Near(scale.x / scale.y, 16.0f / 9.0f));
    }

    // 2.39:1 (Cinemascope) is wider than 16:9 -> fits to max width (2.8m), height decreases
    {
        const float aspect = 2.391f;
        auto scale = ComputeFitBounds(aspect, baseW, baseH);
        assert(Near(scale.x, baseW));
        assert(Near(scale.y, baseW / aspect));
        assert(scale.y < baseH);
        assert(Near(scale.x / scale.y, aspect));
    }

    // 4:3 is narrower than 16:9 -> fits to max height (1.575m), width decreases
    {
        const float aspect = 4.0f / 3.0f;
        auto scale = ComputeFitBounds(aspect, baseW, baseH);
        assert(Near(scale.y, baseH));
        assert(Near(scale.x, baseH * aspect));
        assert(scale.x < baseW);
        assert(Near(scale.x / scale.y, aspect));
    }

    // 9:16 vertical video -> fits to max height (1.575m), width is narrow (~0.886m)
    {
        const float aspect = 9.0f / 16.0f;
        auto scale = ComputeFitBounds(aspect, baseW, baseH);
        assert(Near(scale.y, baseH));
        assert(Near(scale.x, baseH * aspect));
        assert(scale.x < baseW);
        assert(Near(scale.x / scale.y, aspect));
    }

    // Custom environment base bounds (e.g. Cinema room: 4.0m x 2.25m)
    {
        const float cinemaW = 4.0f;
        const float cinemaH = 2.25f;
        const float aspect = 2.391f;
        auto scale = ComputeFitBounds(aspect, cinemaW, cinemaH);
        assert(Near(scale.x, cinemaW));
        assert(Near(scale.y, cinemaW / aspect));
        assert(scale.y < cinemaH);
        assert(Near(scale.x / scale.y, aspect));
    }

    // Degenerate bounds fall back to defaults
    {
        auto scale = ComputeFitBounds(16.0f / 9.0f, 0.0f, 0.0f);
        assert(Near(scale.x, kDefaultBaseScreenWidth));
        assert(Near(scale.y, kDefaultBaseScreenHeight));
    }

    // Invalid aspect ratio falls back to 16:9
    {
        auto scale = ComputeFitBounds(-1.0f, baseW, baseH);
        assert(Near(scale.x, baseW));
        assert(Near(scale.y, baseH));

        auto scaleNan = ComputeFitBounds(std::numeric_limits<float>::quiet_NaN(), baseW, baseH);
        assert(Near(scaleNan.x, baseW));
        assert(Near(scaleNan.y, baseH));

        auto scaleInf = ComputeFitBounds(std::numeric_limits<float>::infinity(), baseW, baseH);
        assert(Near(scaleInf.x, baseW));
        assert(Near(scaleInf.y, baseH));
    }

    std::cout << "[PASS] TestComputeFitBounds\n";
}

static void TestCalculateVideoFitBounds() {
    using vrplayer::CalculateVideoFitBounds;

    // End-to-end: Full SBS 3840x1080 -> 16:9 on 2.8m x 1.575m
    {
        auto scale = CalculateVideoFitBounds(3840, 1080, ScreenMode::SBS, 2.8f, 1.575f);
        assert(Near(scale.x, 2.8f));
        assert(Near(scale.y, 1.575f));
    }

    // End-to-end: Full SBS 3840x803 (Cinemascope) -> 2.39:1
    {
        auto scale = CalculateVideoFitBounds(3840, 803, ScreenMode::SBS, 2.8f, 1.575f);
        assert(Near(scale.x, 2.8f));
        assert(Near(scale.y, 2.8f / (1920.0f / 803.0f)));
        assert(Near(scale.x / scale.y, 1920.0f / 803.0f));
    }

    // End-to-end: Full OU 1920x2160 -> 16:9 on 2.8m x 1.575m
    {
        auto scale = CalculateVideoFitBounds(1920, 2160, ScreenMode::OU, 2.8f, 1.575f);
        assert(Near(scale.x, 2.8f));
        assert(Near(scale.y, 1.575f));
    }

    // End-to-end: 4:3 1440x1080 Flat2D -> width 2.1m, height 1.575m
    {
        auto scale = CalculateVideoFitBounds(1440, 1080, ScreenMode::Flat2D, 2.8f, 1.575f);
        assert(Near(scale.y, 1.575f));
        assert(Near(scale.x, 2.1f));
        assert(Near(scale.x / scale.y, 4.0f / 3.0f));
    }

    // End-to-end: 9:16 vertical 1080x1920 Flat2D -> width 0.8859m, height 1.575m
    {
        auto scale = CalculateVideoFitBounds(1080, 1920, ScreenMode::Flat2D, 2.8f, 1.575f);
        assert(Near(scale.y, 1.575f));
        assert(Near(scale.x, 1.575f * (9.0f / 16.0f)));
        assert(Near(scale.x / scale.y, 9.0f / 16.0f));
    }

    std::cout << "[PASS] TestCalculateVideoFitBounds\n";
}

static void TestAspectRatioPreservationDuringResizing() {
    using vrplayer::CalculateContentAspectRatio;
    using vrplayer::CalculateVideoFitBounds;

    // Simulate resizing a 2.39:1 video from fit bounds (width 2.8m) to custom scale (width 4.0m)
    {
        const uint32_t w = 3840, h = 1606;
        const float aspect = CalculateContentAspectRatio(w, h, ScreenMode::Flat2D);
        auto fit = CalculateVideoFitBounds(w, h, ScreenMode::Flat2D, 2.8f, 1.575f);

        float customWidth = 4.0f;
        float customHeight = customWidth / aspect;

        assert(Near(fit.x / fit.y, aspect));
        assert(Near(customWidth / customHeight, aspect));
        assert(Near(customWidth / customHeight, fit.x / fit.y));
    }

    // Simulate resizing a 4:3 video from fit bounds to custom scale
    {
        const uint32_t w = 1440, h = 1080;
        const float aspect = CalculateContentAspectRatio(w, h, ScreenMode::Flat2D);
        auto fit = CalculateVideoFitBounds(w, h, ScreenMode::Flat2D, 2.8f, 1.575f);

        float customWidth = 3.2f;
        float customHeight = customWidth / aspect;

        assert(Near(fit.x / fit.y, aspect));
        assert(Near(customWidth / customHeight, aspect));
    }

    // Full SBS: resizing preserves un-stretched per-eye aspect ratio
    {
        const uint32_t w = 3840, h = 1080; // Full SBS 16:9
        const float aspect = CalculateContentAspectRatio(w, h, ScreenMode::SBS);
        assert(Near(aspect, 16.0f / 9.0f));

        float customWidth = 5.0f;
        float customHeight = customWidth / aspect;
        assert(Near(customWidth / customHeight, 16.0f / 9.0f));
    }

    // Full OU: resizing preserves un-stretched per-eye aspect ratio
    {
        const uint32_t w = 1920, h = 2160; // Full OU 16:9
        const float aspect = CalculateContentAspectRatio(w, h, ScreenMode::OU);
        assert(Near(aspect, 16.0f / 9.0f));

        float customWidth = 2.0f;
        float customHeight = customWidth / aspect;
        assert(Near(customWidth / customHeight, 16.0f / 9.0f));
    }

    std::cout << "[PASS] TestAspectRatioPreservationDuringResizing\n";
}

static void TestCurvedScreenParamsCalculation() {
    using vrplayer::ComputeCurvedScreenParams;
    using vrplayer::CurvedScreenParams;
    using vrplayer::kCurvatureDeep;
    using vrplayer::kCurvatureGentle;
    using vrplayer::kCurvatureModerate;
    using vrplayer::kMaxScreenCurvatureAngle;

    const float w = 2.8f;
    const float h = 1.575f;

    // Curvature constants verification
    assert(Near(kCurvatureGentle, 0.25f));
    assert(Near(kCurvatureModerate, 0.50f));
    assert(Near(kCurvatureDeep, 0.85f));

    // Curvature = 0 (Flat)
    {
        auto p = ComputeCurvedScreenParams(0.0f, w, h);
        assert(!p.isCurved);
        assert(Near(p.curvature, 0.0f));
        assert(Near(p.centralAngle, 0.0f));
        assert(Near(p.radius, 0.0f));
        assert(Near(p.sagitta, 0.0f));
        assert(Near(p.arcLength, w));
        assert(Near(p.height, h));
    }

    // Curvature = 0.25 (Gentle, ~30 deg span)
    {
        auto p = ComputeCurvedScreenParams(0.25f, w, h);
        assert(p.isCurved);
        assert(Near(p.curvature, 0.25f));
        const float expectedAngle = 0.25f * kMaxScreenCurvatureAngle; // ~0.523598 rad
        assert(Near(p.centralAngle, expectedAngle, 0.002f));
        const float expectedRadius = w / expectedAngle; // ~5.3476m
        assert(Near(p.radius, expectedRadius, 0.01f));
        const float expectedSagitta = expectedRadius * (1.0f - std::cos(expectedAngle * 0.5f)); // ~0.174m
        assert(Near(p.sagitta, expectedSagitta, 0.005f));
        assert(Near(p.arcLength, w));
        assert(Near(p.height, h));
    }

    // Curvature = 0.50 (Moderate, ~60 deg span, radius ~ distance)
    {
        auto p = ComputeCurvedScreenParams(0.50f, w, h);
        assert(p.isCurved);
        assert(Near(p.curvature, 0.50f));
        const float expectedAngle = 0.50f * kMaxScreenCurvatureAngle; // ~1.047197 rad
        assert(Near(p.centralAngle, expectedAngle, 0.002f));
        const float expectedRadius = w / expectedAngle; // ~2.6738m
        assert(Near(p.radius, expectedRadius, 0.01f));
        const float expectedSagitta = expectedRadius * (1.0f - std::cos(expectedAngle * 0.5f));
        assert(Near(p.sagitta, expectedSagitta, 0.005f));
        assert(p.sagitta > 0.3f && p.sagitta < 0.4f);
    }

    // Curvature = 1.0 (Deep, 120 deg span)
    {
        auto p = ComputeCurvedScreenParams(1.0f, w, h);
        assert(p.isCurved);
        assert(Near(p.curvature, 1.0f));
        assert(Near(p.centralAngle, kMaxScreenCurvatureAngle));
        const float expectedRadius = w / kMaxScreenCurvatureAngle; // ~1.3369m
        assert(Near(p.radius, expectedRadius, 0.01f));
        // At 120 deg, half angle is 60 deg, cos(60) = 0.5 -> sagitta = R * 0.5
        assert(Near(p.sagitta, expectedRadius * 0.5f, 0.005f));
    }

    // Edge cases: negative, NaN, Inf, clamp above 1.0
    {
        auto pNeg = ComputeCurvedScreenParams(-0.5f, w, h);
        assert(!pNeg.isCurved);
        assert(Near(pNeg.curvature, 0.0f));

        auto pOver = ComputeCurvedScreenParams(1.5f, w, h);
        assert(pOver.isCurved);
        assert(Near(pOver.curvature, 1.0f));
        assert(Near(pOver.centralAngle, kMaxScreenCurvatureAngle));

        auto pNan = ComputeCurvedScreenParams(std::numeric_limits<float>::quiet_NaN(), w, h);
        assert(!pNan.isCurved);

        auto pInf = ComputeCurvedScreenParams(std::numeric_limits<float>::infinity(), w, h);
        assert(!pInf.isCurved);
    }

    std::cout << "[PASS] TestCurvedScreenParamsCalculation\n";
}

static void TestGenerateCurvedScreenVertices() {
    using vrplayer::ComputeCurvedScreenParams;
    using vrplayer::GenerateCurvedScreenVertices;
    using vrplayer::kCurvedScreenSlices;
    using vrplayer::ScreenVertex;

    const float w = 2.8f;
    const float h = 1.575f;

    // 1. Flat screen mesh (curvature = 0.0f)
    {
        auto params = ComputeCurvedScreenParams(0.0f, w, h);
        std::vector<ScreenVertex> vertices;
        GenerateCurvedScreenVertices(params, vertices, kCurvedScreenSlices);

        assert(vertices.size() == (kCurvedScreenSlices + 1) * 2);

        // Every vertex must have Z = 0.0 (flat plane)
        for (const auto &v : vertices) {
            assert(Near(v.z, 0.0f));
        }

        // Leftmost vertices (i = 0)
        assert(Near(vertices[0].x, -w * 0.5f));
        assert(Near(vertices[0].y, -h * 0.5f));
        assert(Near(vertices[0].u, 0.0f));
        assert(Near(vertices[0].v, 1.0f));

        assert(Near(vertices[1].x, -w * 0.5f));
        assert(Near(vertices[1].y, +h * 0.5f));
        assert(Near(vertices[1].u, 0.0f));
        assert(Near(vertices[1].v, 0.0f));

        // Center vertices (i = 32)
        const uint32_t midIdx = (kCurvedScreenSlices / 2) * 2;
        assert(Near(vertices[midIdx].x, 0.0f));
        assert(Near(vertices[midIdx].u, 0.5f));
        assert(Near(vertices[midIdx + 1].x, 0.0f));
        assert(Near(vertices[midIdx + 1].u, 0.5f));

        // Rightmost vertices (i = 64)
        const uint32_t lastIdx = kCurvedScreenSlices * 2;
        assert(Near(vertices[lastIdx].x, +w * 0.5f));
        assert(Near(vertices[lastIdx].y, -h * 0.5f));
        assert(Near(vertices[lastIdx].u, 1.0f));
        assert(Near(vertices[lastIdx].v, 1.0f));

        assert(Near(vertices[lastIdx + 1].x, +w * 0.5f));
        assert(Near(vertices[lastIdx + 1].y, +h * 0.5f));
        assert(Near(vertices[lastIdx + 1].u, 1.0f));
        assert(Near(vertices[lastIdx + 1].v, 0.0f));
    }

    // 2. Curved screen mesh (curvature = 0.50f Moderate)
    {
        auto params = ComputeCurvedScreenParams(0.50f, w, h);
        std::vector<ScreenVertex> vertices;
        GenerateCurvedScreenVertices(params, vertices, kCurvedScreenSlices);

        assert(vertices.size() == (kCurvedScreenSlices + 1) * 2);

        // Invariant: Apex Preservation (center column must be exactly at Z = 0)
        const uint32_t midIdx = (kCurvedScreenSlices / 2) * 2;
        assert(Near(vertices[midIdx].x, 0.0f));
        assert(Near(vertices[midIdx].z, 0.0f)); // Z_apex = 0
        assert(Near(vertices[midIdx].u, 0.5f));
        assert(Near(vertices[midIdx + 1].x, 0.0f));
        assert(Near(vertices[midIdx + 1].z, 0.0f)); // Z_apex = 0
        assert(Near(vertices[midIdx + 1].u, 0.5f));

        // Invariant: Edges curve towards +Z (closer to viewer) by exactly sagitta
        assert(Near(vertices[0].z, params.sagitta, 0.005f));
        assert(Near(vertices[1].z, params.sagitta, 0.005f));
        const uint32_t lastIdx = kCurvedScreenSlices * 2;
        assert(Near(vertices[lastIdx].z, params.sagitta, 0.005f));
        assert(Near(vertices[lastIdx + 1].z, params.sagitta, 0.005f));

        // Invariant: Left/Right horizontal symmetry
        assert(Near(vertices[0].x, -vertices[lastIdx].x));
        assert(Near(vertices[1].x, -vertices[lastIdx + 1].x));

        // Invariant: Monotonic UV and Z curvature away from center
        float prevU = -0.01f;
        for (uint32_t i = 0; i <= kCurvedScreenSlices; ++i) {
            float curU = vertices[i * 2].u;
            assert(curU >= prevU);
            prevU = curU;

            // Height is uniform
            assert(Near(vertices[i * 2].y, -h * 0.5f));
            assert(Near(vertices[i * 2 + 1].y, +h * 0.5f));
            assert(Near(vertices[i * 2].v, 1.0f));
            assert(Near(vertices[i * 2 + 1].v, 0.0f));

            // Z >= 0 everywhere on the cylinder arc
            assert(vertices[i * 2].z >= -1e-5f);
            assert(vertices[i * 2 + 1].z >= -1e-5f);
        }
    }

    std::cout << "[PASS] TestGenerateCurvedScreenVertices\n";
}

static void TestProjectToCurvedScreen() {
    using vrplayer::ComputeCurvedScreenParams;
    using vrplayer::ProjectToCurvedScreen;

    const float w = 2.8f;
    const float h = 1.575f;

    // 1. Flat screen
    {
        auto params = ComputeCurvedScreenParams(0.0f, w, h);
        auto pCenter = ProjectToCurvedScreen(params, 0.0f, 0.04f);
        assert(Near(pCenter.x, 0.0f));
        assert(Near(pCenter.z, 0.04f));
        assert(Near(pCenter.yaw, 0.0f));

        auto pRight = ProjectToCurvedScreen(params, 1.2f, 0.04f);
        assert(Near(pRight.x, 1.2f));
        assert(Near(pRight.z, 0.04f));
        assert(Near(pRight.yaw, 0.0f));
    }

    // 2. Curved screen (Moderate 0.50f)
    {
        auto params = ComputeCurvedScreenParams(0.50f, w, h);
        auto pCenter = ProjectToCurvedScreen(params, 0.0f, 0.04f);
        assert(Near(pCenter.x, 0.0f));
        assert(Near(pCenter.z, 0.04f));
        assert(Near(pCenter.yaw, 0.0f));

        const float halfW = w * 0.5f;
        auto pEdgeRight = ProjectToCurvedScreen(params, halfW, 0.04f);
        assert(pEdgeRight.x > 0.0f);
        assert(Near(pEdgeRight.z, params.sagitta + 0.04f, 0.005f));
        assert(Near(pEdgeRight.yaw, -params.centralAngle * 0.5f, 0.005f));

        auto pEdgeLeft = ProjectToCurvedScreen(params, -halfW, 0.04f);
        assert(Near(pEdgeLeft.x, -pEdgeRight.x));
        assert(Near(pEdgeLeft.z, pEdgeRight.z));
        assert(Near(pEdgeLeft.yaw, -pEdgeRight.yaw));

        // Subtitle beyond edge clamps to arc angle
        auto pBeyond = ProjectToCurvedScreen(params, halfW + 1.0f, 0.04f);
        assert(Near(pBeyond.x, pEdgeRight.x));
        assert(Near(pBeyond.z, pEdgeRight.z));
        assert(Near(pBeyond.yaw, pEdgeRight.yaw));
    }

    std::cout << "[PASS] TestProjectToCurvedScreen\n";
}

static void TestUserBoundFitKeepsStable16x9Box() {
    using vrplayer::ComputeUserBoundFit;
    const float portrait = 9.0f / 16.0f;
    const float landscape = 16.0f / 9.0f;
    const float widths[] = {0.8f, 2.8f, 4.0f, 8.0f};

    // "Large" (4.0) with a vertical video is limited by the box height, not by the width.
    auto fit = ComputeUserBoundFit(portrait, 4.0f);
    assert(Near(fit.x, 1.266f, 0.002f));
    assert(Near(fit.y, 2.25f));

    // The next 16:9 video goes back to the full chosen width: the vertical fit must not stick.
    fit = ComputeUserBoundFit(landscape, 4.0f);
    assert(Near(fit.x, 4.0f));
    assert(Near(fit.y, 2.25f));

    const float aspects[] = {0.05f, 0.5f, portrait, 1.0f, 4.0f / 3.0f, landscape, 2.39f, 20.0f};
    for (float width : widths) {
        for (float aspect : aspects) {
            const auto f = ComputeUserBoundFit(aspect, width);
            assert(f.y <= width * 9.0f / 16.0f + 1e-4f);
            assert(f.x <= width + 1e-4f);
            assert(Near(f.x / f.y, aspect, aspect * 1e-3f));
        }
    }
    std::cout << "[PASS] TestUserBoundFitKeepsStable16x9Box\n";
}

static void TestScreenAspectPresetsFit() {
    using vrplayer::ComputeFitBounds;
    using vrplayer::ComputeUserBoundFit;
    using vrplayer::kScreenAspectPresets;
    using vrplayer::ResolveScreenAspect;
    using vrplayer::ScreenAspect;

    struct Expected {
        uint32_t width;
        uint32_t height;
        float fitX; // inside the default 2.8 x 1.575 bounds
        float fitY;
    };
    // Default follows the content, so its row is checked with a 2.39:1 film below.
    const Expected expected[] = {
        {0, 0, 2.8f, 2.8f / 2.39f},
        {16, 9, 2.8f, 1.575f},
        {2, 1, 2.8f, 1.4f},
        {4, 3, 2.1f, 1.575f},
        {12, 5, 2.8f, 2.8f / 2.4f},
        {1, 1, 1.575f, 1.575f},
        {9, 16, 1.575f * 9.0f / 16.0f, 1.575f},
    };
    static_assert(std::size(kScreenAspectPresets) == std::size(expected));

    const float film = 2.39f;
    for (size_t i = 0; i < std::size(expected); ++i) {
        const ScreenAspect preset = kScreenAspectPresets[i];
        assert(preset.width == expected[i].width && preset.height == expected[i].height);

        const float aspect = ResolveScreenAspect(film, preset);
        const auto fit = ComputeFitBounds(aspect);
        assert(Near(fit.x, expected[i].fitX));
        assert(Near(fit.y, expected[i].fitY));

        // A forced shape ignores the content: a vertical video takes the same shape as the film.
        if (preset.width != 0) {
            assert(Near(ResolveScreenAspect(9.0f / 16.0f, preset), aspect));
        }

        // Inside a user-chosen width the shape holds and the stable 16:9 box still bounds it.
        const auto user = ComputeUserBoundFit(aspect, 4.0f);
        assert(Near(user.x / user.y, aspect, aspect * 1e-3f));
        assert(user.x <= 4.0f + 1e-4f && user.y <= 2.25f + 1e-4f);
    }

    // A half-set shape is not a shape: the content aspect is kept.
    assert(Near(ResolveScreenAspect(film, ScreenAspect{16, 0}), film));
    assert(Near(ResolveScreenAspect(film, ScreenAspect{0, 9}), film));
    // Manual shapes are clamped like content aspects.
    assert(Near(ResolveScreenAspect(film, ScreenAspect{32, 1}), 20.0f));
    assert(Near(ResolveScreenAspect(film, ScreenAspect{21, 9}), 21.0f / 9.0f));

    std::cout << "[PASS] TestScreenAspectPresetsFit\n";
}

static void TestSampleAspectRatioCompensation() {
    using vrplayer::CalculateContentAspectRatio;
    using vrplayer::SampleAspectRatio;
    using vrplayer::UnpackSampleAspectRatio;

    // 720x576 anamorphic PAL: the raw buffer is 1.25:1.
    assert(Near(CalculateContentAspectRatio(720, 576, ScreenMode::Flat2D), 1.25f));
    assert(Near(CalculateContentAspectRatio(720, 576, ScreenMode::Flat2D, SampleAspectRatio{16, 15}), 4.0f / 3.0f));
    assert(Near(CalculateContentAspectRatio(720, 576, ScreenMode::Flat2D, SampleAspectRatio{64, 45}), 16.0f / 9.0f));

    // Unknown SAR (0/0, as ffmpeg reports it) is square pixels.
    assert(Near(CalculateContentAspectRatio(720, 576, ScreenMode::Flat2D, SampleAspectRatio{0, 0}), 1.25f));
    assert(Near(CalculateContentAspectRatio(1920, 1080, ScreenMode::Flat2D, SampleAspectRatio{1, 1}), 16.0f / 9.0f));

    // Stereo packing compensation still applies on top of the SAR.
    assert(Near(CalculateContentAspectRatio(2880, 1080, ScreenMode::SBS, SampleAspectRatio{4, 3}), 16.0f / 9.0f));
    assert(Near(CalculateContentAspectRatio(1920, 540, ScreenMode::OU, SampleAspectRatio{1, 1}), 7.1111f));

    // Bridge packing: numerator in the high word, denominator in the low word.
    const auto pal = UnpackSampleAspectRatio((uint64_t{64} << 32) | 45u);
    assert(pal.num == 64 && pal.den == 45);
    const auto unknown = UnpackSampleAspectRatio(0);
    assert(unknown.num == 1 && unknown.den == 1);
    const auto zeroDen = UnpackSampleAspectRatio(uint64_t{16} << 32);
    assert(zeroDen.num == 1 && zeroDen.den == 1);
    std::cout << "[PASS] TestSampleAspectRatioCompensation\n";
}

static void TestComputePanelTargetVideoExtent() {
    using vrplayer::ComputePanelTargetVideoExtent;

    // 1. 4K 3840x2160 on a 1.35 m screen at 2.8 m distance:
    // Angular subtense ~27.1 deg -> ~678 panel lines at 25 PPD -> ~1356 lines at 2x oversampling.
    // Acceptance criterion: target height <= 1400 lines!
    {
        const auto target = ComputePanelTargetVideoExtent(3840, 2160, 2.4f, 1.35f, 2.8f);
        assert(target.height <= 1400);
        assert(target.height >= 1350);
        assert(target.width <= 3840);
        assert(target.width % 2 == 0);
        assert(target.height % 2 == 0);
        assert(Near(static_cast<float>(target.width) / static_cast<float>(target.height), 16.0f / 9.0f, 0.01f));
    }

    // 2. 4K portrait 2160x3840 on a 1.35 m screen at 2.8 m:
    // Fits height 1.35m -> height <= 1400 lines.
    {
        const auto target = ComputePanelTargetVideoExtent(2160, 3840, 2.4f, 1.35f, 2.8f);
        assert(target.height <= 1400);
        assert(target.width <= 2160);
        assert(target.width % 2 == 0);
        assert(target.height % 2 == 0);
        assert(Near(static_cast<float>(target.width) / static_cast<float>(target.height), 2160.0f / 3840.0f, 0.01f));
    }

    // 3. 1080p and 720p smaller than panel angular area keep their exact native size (never upscaled)
    {
        const auto target1080 = ComputePanelTargetVideoExtent(1920, 1080, 2.4f, 1.35f, 2.8f);
        assert(target1080.width == 1920);
        assert(target1080.height == 1080);

        const auto target720 = ComputePanelTargetVideoExtent(1280, 720, 2.4f, 1.35f, 2.8f);
        assert(target720.width == 1280);
        assert(target720.height == 720);

        const auto target480 = ComputePanelTargetVideoExtent(640, 480, 2.4f, 1.35f, 2.8f);
        assert(target480.width == 640);
        assert(target480.height == 480);
    }

    // 4. Larger screens / closer distances: clamp to source resolution (never upscaled above native)
    {
        // 4.0 m screen at 1.5 m distance
        const auto targetHuge = ComputePanelTargetVideoExtent(3840, 2160, 4.0f, 2.25f, 1.5f);
        assert(targetHuge.width == 3840);
        assert(targetHuge.height == 2160);

        // Very close viewer (0.5 m)
        const auto targetClose = ComputePanelTargetVideoExtent(3840, 2160, 2.8f, 1.575f, 0.5f);
        assert(targetClose.width == 3840);
        assert(targetClose.height == 2160);
    }

    // 5. Extreme aspect ratios
    {
        // 21:9 Cinemascope (3840x1606)
        const auto target219 = ComputePanelTargetVideoExtent(3840, 1606, 2.8f, 1.575f, 2.8f);
        assert(target219.width <= 3840);
        assert(target219.height <= 1606);
        assert(target219.width % 2 == 0);
        assert(target219.height % 2 == 0);
        assert(
            Near(static_cast<float>(target219.width) / static_cast<float>(target219.height), 3840.0f / 1606.0f, 0.02f));

        // 32:9 Super ultrawide (3840x1080)
        const auto target329 = ComputePanelTargetVideoExtent(3840, 1080, 2.8f, 1.575f, 2.8f);
        assert(target329.width <= 3840);
        assert(target329.height <= 1080);
        assert(target329.width % 2 == 0);
        assert(target329.height % 2 == 0);

        // 1:1 Square (2160x2160)
        const auto target11 = ComputePanelTargetVideoExtent(2160, 2160, 2.8f, 1.575f, 2.8f);
        assert(target11.width <= 2160);
        assert(target11.height <= 2160);
        assert(target11.width % 2 == 0);
        assert(target11.height % 2 == 0);
    }

    // 6. Invalid / zero inputs
    {
        // Zero dimensions
        assert(ComputePanelTargetVideoExtent(0, 0, 2.4f, 1.35f, 2.8f).width == 0);
        assert(ComputePanelTargetVideoExtent(0, 2160, 2.4f, 1.35f, 2.8f).width == 0);
        assert(ComputePanelTargetVideoExtent(3840, 0, 2.4f, 1.35f, 2.8f).height == 0);

        // Zero or negative distance
        const auto tDist0 = ComputePanelTargetVideoExtent(3840, 2160, 2.4f, 1.35f, 0.0f);
        assert(tDist0.width == 3840 && tDist0.height == 2160);
        const auto tDistNeg = ComputePanelTargetVideoExtent(3840, 2160, 2.4f, 1.35f, -1.0f);
        assert(tDistNeg.width == 3840 && tDistNeg.height == 2160);

        // NaN / Inf
        const auto tNan =
            ComputePanelTargetVideoExtent(3840, 2160, 2.4f, 1.35f, std::numeric_limits<float>::quiet_NaN());
        assert(tNan.width == 3840 && tNan.height == 2160);
        const auto tInf =
            ComputePanelTargetVideoExtent(3840, 2160, 2.4f, 1.35f, std::numeric_limits<float>::infinity());
        assert(tInf.width == 3840 && tInf.height == 2160);

        // Both screen width and height <= 0
        const auto tSize0 = ComputePanelTargetVideoExtent(3840, 2160, 0.0f, 0.0f, 2.8f);
        assert(tSize0.width == 3840 && tSize0.height == 2160);
    }

    std::cout << "[PASS] TestComputePanelTargetVideoExtent\n";
}

// Issue #300: the Cinema screen (6.0 x 3.375 m at 7.5 m) shows a 16:9 picture ~2180 panel lines wide and ~1268 tall
// at 25 PPD x 2. A squeezed stereo eye is shown with that same footprint, not with the shape of its pixels.
static void TestPanelTargetUsesDisplayAspect() {
    using vrplayer::ComputePanelTargetVideoExtent;
    constexpr float kWidth = 6.0f;
    constexpr float kHeight = 3.375f;
    constexpr float kDistance = 7.5f;
    constexpr float k16x9 = 16.0f / 9.0f;

    const auto flat4k = ComputePanelTargetVideoExtent(3840, 2160, kWidth, kHeight, kDistance);
    assert(flat4k.height >= 1226 && flat4k.height < 2160);

    // Half SBS 3840x2160: each eye is 1920x2160. Its 1920 columns are fewer than the ~2180 lines the screen is wide,
    // so no column is dropped. Read as a 0.89 portrait, it was fitted to 1132x1272.
    const auto halfSbs = ComputePanelTargetVideoExtent(1920, 2160, kWidth, kHeight, kDistance, k16x9);
    assert(halfSbs.width == 1920 && halfSbs.height == 2160);
    assert(halfSbs.height >= flat4k.height);

    // Half OU 3840x2160: each eye is 3840x1080, fewer rows than the ~1268 lines the screen is tall.
    const auto halfOu = ComputePanelTargetVideoExtent(3840, 1080, kWidth, kHeight, kDistance, k16x9);
    assert(halfOu.width == 3840 && halfOu.height == 1080);

    // Square pixels keep their aspect and are never upscaled, whether the aspect is passed or left out.
    const auto flat1080 = ComputePanelTargetVideoExtent(1920, 1080, kWidth, kHeight, kDistance, k16x9);
    assert(flat1080.width == 1920 && flat1080.height == 1080);
    const auto flat4kAspect = ComputePanelTargetVideoExtent(3840, 2160, kWidth, kHeight, kDistance, k16x9);
    assert(flat4kAspect.width == flat4k.width && flat4kAspect.height == flat4k.height);

    // Full SBS 7680x1080: each eye is a 3840x1080 32:9 picture, downscaled keeping its aspect.
    const auto fullSbs = ComputePanelTargetVideoExtent(3840, 1080, kWidth, kHeight, kDistance, 3840.0f / 1080.0f);
    assert(fullSbs.width < 3840 && fullSbs.height < 1080);
    assert(Near(static_cast<float>(fullSbs.width) / static_cast<float>(fullSbs.height), 3840.0f / 1080.0f, 0.02f));

    // A degenerate aspect falls back to the pixels' own.
    const auto nanAspect =
        ComputePanelTargetVideoExtent(3840, 2160, kWidth, kHeight, kDistance, std::numeric_limits<float>::quiet_NaN());
    assert(nanAspect.width == flat4k.width && nanAspect.height == flat4k.height);

    std::cout << "[PASS] TestPanelTargetUsesDisplayAspect\n";
}

static void TestFallbackScreenAndInteractivityPredicates() {
    using vrplayer::IsScreenInteractive;
    using vrplayer::ShouldDrawFallbackScreenQuad;

    assert(!ShouldDrawFallbackScreenQuad(false));
    assert(ShouldDrawFallbackScreenQuad(true));

    assert(!IsScreenInteractive(false, false));
    assert(IsScreenInteractive(true, false));
    assert(IsScreenInteractive(false, true));
    assert(IsScreenInteractive(true, true));

    {
        std::ifstream appFile("native/src/vr_player_app_vulkan.cpp");
        assert(appFile.good() && "run from repository root");
        const std::string appSrc((std::istreambuf_iterator<char>(appFile)), std::istreambuf_iterator<char>());
        assert(appSrc.find("vrplayer::ShouldDrawFallbackScreenQuad(state.hasActiveMedia)") != std::string::npos);
        assert(appSrc.find("state.mediaStoppedExplicitly") != std::string::npos);
    }

    {
        std::ifstream inputFile("native/src/vr_player_input_vulkan.h");
        assert(inputFile.good() && "run from repository root");
        const std::string inputSrc((std::istreambuf_iterator<char>(inputFile)), std::istreambuf_iterator<char>());
        assert(inputSrc.find("vrplayer::IsScreenInteractive(state.hasActiveMedia, state.photoActive)") !=
               std::string::npos);
    }

    std::cout << "[PASS] TestFallbackScreenAndInteractivityPredicates\n";
}

int main() {
    std::cout << "--- Executing unit tests for screen_layout.h ---\n";
    TestCalculateContentAspectRatio();
    TestSampleAspectRatioCompensation();
    TestComputeFitBounds();
    TestCalculateVideoFitBounds();
    TestAspectRatioPreservationDuringResizing();
    TestUserBoundFitKeepsStable16x9Box();
    TestScreenAspectPresetsFit();
    TestCurvedScreenParamsCalculation();
    TestGenerateCurvedScreenVertices();
    TestProjectToCurvedScreen();
    TestComputePanelTargetVideoExtent();
    TestPanelTargetUsesDisplayAspect();
    TestFallbackScreenAndInteractivityPredicates();
    std::cout << "--- All screen_layout.h unit tests passed successfully! ---\n";
    return 0;
}
