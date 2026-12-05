#pragma once

#include <algorithm>
#include <cmath>

// C++ reference for the video sampling decisions in native/shaders/vulkan/video_common.glsl (ApplySGSR1 and
// SampleVideoSgsrOrLinear), so the host tests can check them. The shaders cannot run on the host: keep both sides
// in sync by hand. The SGSR1 reference works on gray taps, where luma equals the channel value.

namespace video_sampling {

// A UV footprint above this many texels per pixel counts as minification and takes SampleVideoDownscale.
constexpr float kMinificationThreshold = 1.05f;

struct Vec2 {
    float x = 0.0f;
    float y = 0.0f;
};

// 3x3 neighbourhood around the sampled point; row 0 is north (+V), column 0 is west (-U).
struct Taps3x3 {
    float v[3][3] = {};

    float Center() const { return v[1][1]; }
    float North() const { return v[0][1]; }
    float South() const { return v[2][1]; }
    float East() const { return v[1][2]; }
    float West() const { return v[1][0]; }
    float NorthEast() const { return v[0][2]; }
    float NorthWest() const { return v[0][0]; }
    float SouthEast() const { return v[2][2]; }
    float SouthWest() const { return v[2][0]; }
};

// gradH grows across a vertical edge (west/east columns differ), gradV across a horizontal edge.
struct SgsrGradients {
    float horizontal = 0.0f;
    float vertical = 0.0f;
    float diagonal1 = 0.0f;
    float diagonal2 = 0.0f;
};

inline SgsrGradients ComputeSgsrGradients(const Taps3x3 &t) {
    SgsrGradients g;
    g.horizontal = std::fabs((t.NorthWest() + 2.0f * t.West() + t.SouthWest()) -
                             (t.NorthEast() + 2.0f * t.East() + t.SouthEast()));
    g.vertical = std::fabs((t.NorthWest() + 2.0f * t.North() + t.NorthEast()) -
                           (t.SouthWest() + 2.0f * t.South() + t.SouthEast()));
    g.diagonal1 =
        std::fabs((2.0f * t.NorthWest() + t.North() + t.West()) - (2.0f * t.SouthEast() + t.South() + t.East()));
    g.diagonal2 =
        std::fabs((2.0f * t.NorthEast() + t.North() + t.East()) - (2.0f * t.SouthWest() + t.South() + t.West()));
    return g;
}

struct SgsrCardinalWeights {
    float northSouth = 0.0f;
    float eastWest = 0.0f;
};

inline SgsrCardinalWeights ComputeSgsrCardinalWeights(const SgsrGradients &g) {
    const float wH = 1.0f / (1.0f + g.horizontal * 4.0f);
    const float wV = 1.0f / (1.0f + g.vertical * 4.0f);
    return {wV, wH};
}

// How much of the edge-directed reconstruction replaces the center sample: none where no axis-aligned edge stands out
// (flat areas, fine texture, diagonals), close to all of it across a strong horizontal or vertical edge.
inline float SgsrReconstructionBlend(const SgsrCardinalWeights &w) {
    return std::fabs(w.northSouth - w.eastWest);
}

inline float ApplySgsr1(const Taps3x3 &t, float sharpness) {
    const SgsrGradients g = ComputeSgsrGradients(t);
    const SgsrCardinalWeights cw = ComputeSgsrCardinalWeights(g);

    float minC = t.v[0][0];
    float maxC = t.v[0][0];
    for (const auto &row : t.v) {
        for (float c : row) {
            minC = std::min(minC, c);
            maxC = std::max(maxC, c);
        }
    }

    const float wDiag = 1.0f / (1.0f + (g.diagonal1 + g.diagonal2) * 2.0f);
    const float cardinalAvg = (t.North() + t.South()) * cw.northSouth + (t.East() + t.West()) * cw.eastWest;
    const float cardinalSum = 2.0f * (cw.northSouth + cw.eastWest);
    const float diagonalAvg = (t.NorthEast() + t.NorthWest() + t.SouthEast() + t.SouthWest()) * wDiag;
    const float diagonalSum = 4.0f * wDiag;
    const float reconstructed =
        (t.Center() * 2.0f + cardinalAvg + diagonalAvg * 0.5f) / (2.0f + cardinalSum + diagonalSum * 0.5f);
    const float base = t.Center() + (reconstructed - t.Center()) * SgsrReconstructionBlend(cw);

    const float amp = std::sqrt(std::clamp(std::min(minC, 2.0f - maxC) / std::max(maxC, 0.001f), 0.0f, 1.0f));
    const float peak = -(8.0f + (4.0f - 8.0f) * std::clamp(sharpness, 0.0f, 1.0f));
    const float wgt = amp / peak;
    const float sharpened = ((t.North() + t.South() + t.East() + t.West()) * wgt + base) / (1.0f + 4.0f * wgt);

    const float finalC = std::clamp(sharpened, minC, maxC);
    const float blend = std::clamp(sharpness * 1.5f, 0.0f, 1.0f);
    return t.Center() + (finalC - t.Center()) * blend;
}

// Texels covered per pixel along the screen axis that covers the most: the Vulkan scale factor rho_max, with the
// Euclidean length of each screen-axis derivative in texel units. It does not change when the view rolls.
inline float TexelFootprint(Vec2 dUvDx, Vec2 dUvDy, Vec2 texelSize) {
    const float rhoX = std::hypot(dUvDx.x / texelSize.x, dUvDx.y / texelSize.y);
    const float rhoY = std::hypot(dUvDy.x / texelSize.x, dUvDy.y / texelSize.y);
    return std::max(rhoX, rhoY);
}

inline bool IsVideoMinified(Vec2 dUvDx, Vec2 dUvDy, Vec2 texelSize) {
    return TexelFootprint(dUvDx, dUvDy, texelSize) > kMinificationThreshold;
}

} // namespace video_sampling
