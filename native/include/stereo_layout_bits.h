#pragma once

#include <cstdint>

// The small per-eye stereo parameters packed into one int of StereoPushConstants, which must stay within the 128 bytes
// Vulkan guarantees for push constants; the packing frees the room for the video crop (issue #176). stereo.vert and
// stereo_cubemap.vert unpack it with the same layout.
//
// Bit 0:      eyeIndex (0 = left, 1 = right)
// Bit 1:      swapEyes
// Bits 2..3:  stereoLayout (0 = mono, 1 = SBS, 2 = OU)
// Bits 4..7:  cubemapLayout (0 = 3x2, 1 = 6x1, 2 = EAC 3x2, 3 = cross)
// Bits 8..11: projectionType (0 = cubemap, 1 = EAC)

inline constexpr int EncodeStereoLayoutBits(int eyeIndex, int swapEyes, int stereoLayout, int cubemapLayout,
                                            int projectionType) {
    const uint32_t bits = (static_cast<uint32_t>(eyeIndex) & 0x1u) | ((static_cast<uint32_t>(swapEyes) & 0x1u) << 1) |
                          ((static_cast<uint32_t>(stereoLayout) & 0x3u) << 2) |
                          ((static_cast<uint32_t>(cubemapLayout) & 0xFu) << 4) |
                          ((static_cast<uint32_t>(projectionType) & 0xFu) << 8);
    return static_cast<int>(bits);
}

inline constexpr int DecodeEyeIndex(int bits) {
    return bits & 0x1;
}
inline constexpr int DecodeSwapEyes(int bits) {
    return (bits >> 1) & 0x1;
}
inline constexpr int DecodeStereoLayout(int bits) {
    return (bits >> 2) & 0x3;
}
inline constexpr int DecodeCubemapLayout(int bits) {
    return (bits >> 4) & 0xF;
}
inline constexpr int DecodeProjectionType(int bits) {
    return (bits >> 8) & 0xF;
}
