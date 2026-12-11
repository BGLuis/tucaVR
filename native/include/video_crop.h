#pragma once

#include <cstdint>

// Visible area of the decoded video buffer (issue #176). Hardware decoders pad the buffer to their block size, so an
// H.264 1920x1080 stream can arrive in a 1920x1088 AHardwareBuffer; the Vulkan image must be the buffer's full size
// (it imports the AHardwareBuffer), so the renderer samples only the crop through a UV transform.

namespace vrplayer {

// Buffer pixels, `right` and `bottom` exclusive (AImageCropRect).
struct VideoCropRect {
    uint32_t left = 0;
    uint32_t top = 0;
    uint32_t right = 0;
    uint32_t bottom = 0;

    uint32_t Width() const { return right - left; }
    uint32_t Height() const { return bottom - top; }
    bool operator==(const VideoCropRect &) const = default;
};

// Unpacks the bridge's word (media_logic::crop::pack_crop: 16 bits per edge, left in the high bits). Rust already
// validated it against this buffer; 0 means no crop, and so does a rectangle that does not fit the buffer.
inline VideoCropRect UnpackVideoCrop(uint64_t packed, uint32_t bufferWidth, uint32_t bufferHeight) {
    const VideoCropRect full{0, 0, bufferWidth, bufferHeight};
    if (packed == 0) {
        return full;
    }
    const VideoCropRect crop{static_cast<uint32_t>((packed >> 48) & 0xFFFFu),
                             static_cast<uint32_t>((packed >> 32) & 0xFFFFu),
                             static_cast<uint32_t>((packed >> 16) & 0xFFFFu), static_cast<uint32_t>(packed & 0xFFFFu)};
    if (crop.right <= crop.left || crop.bottom <= crop.top || crop.right > bufferWidth || crop.bottom > bufferHeight) {
        return full;
    }
    return crop;
}

// Texture UV of the crop: uv = frameUv * scale + offset, the shaders' `videoCrop` push constant.
struct VideoCropUv {
    float offsetU = 0.0f;
    float offsetV = 0.0f;
    float scaleU = 1.0f;
    float scaleV = 1.0f;

    bool operator==(const VideoCropUv &) const = default;
};

// Texels a cropped axis gives up on each side, as Android's GLConsumer does (GLConsumerUtils computeTransformMatrix):
// bilinear filtering reads half a texel past the sample point, and 4:2:0 chroma texels span two luma texels, so a
// whole texel keeps every sample inside the picture.
constexpr float kVideoCropShrinkTexels = 1.0f;

// Only an axis the crop actually cuts is shrunk, so a buffer without padding samples exactly as it did before.
inline VideoCropUv ComputeVideoCropUv(VideoCropRect crop, uint32_t bufferWidth, uint32_t bufferHeight) {
    VideoCropUv uv;
    if (bufferWidth == 0 || bufferHeight == 0) {
        return uv;
    }
    const float width = static_cast<float>(bufferWidth);
    const float height = static_cast<float>(bufferHeight);
    if (crop.Width() < bufferWidth) {
        uv.offsetU = (static_cast<float>(crop.left) + kVideoCropShrinkTexels) / width;
        uv.scaleU = (static_cast<float>(crop.Width()) - 2.0f * kVideoCropShrinkTexels) / width;
    }
    if (crop.Height() < bufferHeight) {
        uv.offsetV = (static_cast<float>(crop.top) + kVideoCropShrinkTexels) / height;
        uv.scaleV = (static_cast<float>(crop.Height()) - 2.0f * kVideoCropShrinkTexels) / height;
    }
    return uv;
}

} // namespace vrplayer
