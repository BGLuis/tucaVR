#pragma once

// C++ reference for EacAtlasUv in native/shaders/vulkan/stereo_cubemap.frag, so the host tests can check it. The
// shaders cannot run on the host: keep both sides in sync by hand.

namespace vrplayer {

// Padding of the YouTube EAC 3x2 layout, in pixels of one eye's picture: on the outer edges and on both sides of the
// boundary between the two rows. The faces of a row touch, because their content is continuous. The value is the one
// ffmpeg found experimentally (`pixel_pad` in libavfilter/vf_v360.c, eac_to_xyz and xyz_to_eac).
constexpr float kEacPaddingTexels = 2.0f;

struct EacAtlasPoint {
    float u = 0.0f;
    float v = 0.0f;
};

// `column` (0..2) and `row` (0..1) locate the face, `faceU`/`faceV` (0..1) the point in it after the equi-angular
// transform and the face's rotation. The result is a fraction of one eye's picture of `width` x `height` pixels.
inline EacAtlasPoint ComputeEacAtlasUv(int column, int row, float faceU, float faceV, float width, float height) {
    const float padU = kEacPaddingTexels / width;
    const float padV = kEacPaddingTexels / height;
    const float u = (static_cast<float>(column) + faceU) / 3.0f;
    return {padU + u * (1.0f - 2.0f * padU), 0.5f * static_cast<float>(row) + padV + faceV * (0.5f - 2.0f * padV)};
}

} // namespace vrplayer
