#pragma once

#include "screen_layout.h"
#include "screen_mode.h"
#include "video_crop.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

// Pure decisions for presenting video or a photo as its own OpenXR composition layer (quad, cylinder or equirect)
// instead of rasterizing it into the eye buffer. The renderer in vr_player_app_vulkan.cpp executes these decisions;
// nothing here touches Vulkan or OpenXR so the rules can run under the host tests.

namespace vrplayer {

// Per-axis cap for the video layer swapchains, applied on top of the runtime's maxSwapchainImageWidth/Height.
constexpr uint32_t kVideoLayerMaxExtent = 4096;

// Worst case of layers submitted in one xrEndFrame. The frame builder owns an array of exactly this size.
constexpr uint32_t kPassthroughLayerCount = 1;
constexpr uint32_t kVideoLayerMaxCount = 2; // one per eye
constexpr uint32_t kProjectionLayerCount = 1;
constexpr uint32_t kPanelLayerCount = 4;   // home, browser, controls, modal
constexpr uint32_t kPointerLayerCount = 2; // beam, cursor
constexpr uint32_t kFrameLayerCapacity =
    kPassthroughLayerCount + kVideoLayerMaxCount + kProjectionLayerCount + kPanelLayerCount + kPointerLayerCount;

enum class VideoLayerLayout { Mono, SideBySide, OverUnder };

// Spherical modes the compositor can project by itself. Cubemap, EAC and fisheye stay in the eye buffer.
inline bool IsEquirectVideoLayerMode(ScreenMode mode) {
    switch (mode) {
    case ScreenMode::Sphere360:
    case ScreenMode::Sphere180:
    case ScreenMode::Sphere360SBS:
    case ScreenMode::Sphere360OU:
    case ScreenMode::Vr180SBS:
        return true;
    default:
        return false;
    }
}

inline bool IsDirectVideoLayerMode(ScreenMode mode) {
    return mode == ScreenMode::Flat2D || IsFlatStereoMode(mode) || IsEquirectVideoLayerMode(mode);
}

inline VideoLayerLayout VideoLayerLayoutForMode(ScreenMode mode) {
    switch (mode) {
    case ScreenMode::SBS:
    case ScreenMode::SBSHalf:
    case ScreenMode::Sphere360SBS:
    case ScreenMode::Vr180SBS:
        return VideoLayerLayout::SideBySide;
    case ScreenMode::OU:
    case ScreenMode::OUHalf:
    case ScreenMode::Sphere360OU:
        return VideoLayerLayout::OverUnder;
    default:
        return VideoLayerLayout::Mono;
    }
}

// A stereo layout needs one swapchain per eye unless the user forces the mono view, which shows the left eye to both.
inline bool UsesPerEyeVideoLayers(VideoLayerLayout layout, bool monoView) {
    return layout != VideoLayerLayout::Mono && !monoView;
}

struct DirectVideoLayerInputs {
    bool featureEnabled = false;
    // The mode of what the screen shows: the photo's while one is shown, else the video's.
    ScreenMode screenMode = ScreenMode::Flat2D;
    bool hasVideoFrame = false;
    // A shown photo takes the screen even with a decoded frame behind it.
    bool photoActive = false;
    // Effective modes: the renderer only applies them while passthrough is active.
    bool chromaKeyActive = false;
    bool packedAlphaActive = false;
    bool curvedScreen = false;
    bool cylinderSupported = false;
    bool equirectSupported = false;
    // Whether the per-eye content fits a swapchain at full size (see FitsVideoLayerWithoutDownscale).
    bool contentFitsLayer = false;
    bool swapchainsReady = false;
};

// Everything except the swapchains existing, so the renderer only creates them for content that can use them.
inline bool IsVideoLayerCandidate(const DirectVideoLayerInputs &in) {
    if (!in.featureEnabled || !(in.hasVideoFrame || in.photoActive) || !IsDirectVideoLayerMode(in.screenMode)) {
        return false;
    }
    // Both modes need a per-pixel alpha that the layer path does not produce.
    if (in.chromaKeyActive || in.packedAlphaActive) {
        return false;
    }
    // A sphere shows its pixels close to 1:1, so clamping one would throw detail away; it keeps the eye buffer instead.
    if (IsEquirectVideoLayerMode(in.screenMode)) {
        return in.equirectSupported && in.contentFitsLayer;
    }
    // A curved screen is a cylinder layer; without the extension it stays in the eye buffer.
    return !in.curvedScreen || in.cylinderSupported;
}

inline bool ShouldUseDirectVideoLayer(const DirectVideoLayerInputs &in) {
    return in.swapchainsReady && IsVideoLayerCandidate(in);
}

// Portion of the sphere an equirect layer covers: the center of the image faces the layer pose's forward axis.
struct EquirectLayerAngles {
    float centralHorizontal = 0.0f;
    float upperVertical = 0.0f;
    float lowerVertical = 0.0f;
};

inline EquirectLayerAngles ComputeEquirectLayerAngles(ScreenMode mode) {
    constexpr float kPi = 3.14159265358979323846f;
    const bool hemisphere = mode == ScreenMode::Sphere180 || mode == ScreenMode::Vr180SBS;
    return {hemisphere ? kPi : 2.0f * kPi, kPi * 0.5f, -kPi * 0.5f};
}

struct VideoLayerExtent {
    uint32_t width = 0;
    uint32_t height = 0;

    bool operator==(const VideoLayerExtent &) const = default;
};

// Per-eye content size from the decoded buffer. It ignores the display aspect: Half SBS/OU frames are squeezed on
// purpose and the compositor stretches them to the screen. Clamped to runtime limits, target limits (if specified),
// and to kVideoLayerMaxExtent on each axis, preserving the aspect ratio.
inline VideoLayerExtent ComputeVideoLayerExtent(uint32_t bufferWidth, uint32_t bufferHeight, VideoLayerLayout layout,
                                                uint32_t runtimeMaxWidth, uint32_t runtimeMaxHeight,
                                                uint32_t targetMaxWidth = 0, uint32_t targetMaxHeight = 0) {
    if (bufferWidth == 0 || bufferHeight == 0) {
        return {};
    }
    uint32_t width = bufferWidth;
    uint32_t height = bufferHeight;
    if (layout == VideoLayerLayout::SideBySide) {
        width = std::max(1u, width / 2);
    } else if (layout == VideoLayerLayout::OverUnder) {
        height = std::max(1u, height / 2);
    }

    uint32_t limitWidth = std::min(runtimeMaxWidth == 0 ? kVideoLayerMaxExtent : runtimeMaxWidth, kVideoLayerMaxExtent);
    uint32_t limitHeight =
        std::min(runtimeMaxHeight == 0 ? kVideoLayerMaxExtent : runtimeMaxHeight, kVideoLayerMaxExtent);
    if (targetMaxWidth > 0) {
        limitWidth = std::min(limitWidth, targetMaxWidth);
    }
    if (targetMaxHeight > 0) {
        limitHeight = std::min(limitHeight, targetMaxHeight);
    }
    const double scale =
        std::min({1.0, static_cast<double>(limitWidth) / width, static_cast<double>(limitHeight) / height});
    if (scale >= 1.0) {
        return {width, height};
    }
    const auto scaled = [](uint32_t value, double factor, uint32_t limit) {
        return std::clamp(static_cast<uint32_t>(std::lround(value * factor)), 1u, limit);
    };
    return {scaled(width, scale, limitWidth), scaled(height, scale, limitHeight)};
}

// How far, as a fraction of the size it is compared with, an axis of the wanted layer size must move before the
// swapchains are rebuilt. Dragging or resizing the screen changes the panel target on every frame, and recreating
// swapchains that often stalls the frame loop. The panel target already oversamples the display 2x, so lagging this
// much stays sharp.
constexpr float kVideoLayerResizeThreshold = 0.15f;

inline bool WithinVideoLayerResizeThreshold(VideoLayerExtent from, VideoLayerExtent to) {
    const auto within = [](uint32_t a, uint32_t b) {
        const float delta = std::fabs(static_cast<float>(b) - static_cast<float>(a));
        return delta <= kVideoLayerResizeThreshold * static_cast<float>(a);
    };
    return within(from.width, to.width) && within(from.height, to.height);
}

// Per-eye swapchain size for a flat screen of screenWidthM x screenHeightM meters seen from distanceM: the panel's
// angular resolution (ComputePanelTargetVideoExtent), capped by the decoded size and the swapchain limits.
// `displayAspect` is the content's shown aspect, which Half SBS/OU eyes do not have in pixels.
inline VideoLayerExtent ComputeFlatVideoLayerExtent(uint32_t bufferWidth, uint32_t bufferHeight,
                                                    VideoLayerLayout layout, uint32_t runtimeMaxWidth,
                                                    uint32_t runtimeMaxHeight, float screenWidthM, float screenHeightM,
                                                    float distanceM, float displayAspect) {
    const uint32_t perEyeWidth = layout == VideoLayerLayout::SideBySide ? std::max(1u, bufferWidth / 2) : bufferWidth;
    const uint32_t perEyeHeight = layout == VideoLayerLayout::OverUnder ? std::max(1u, bufferHeight / 2) : bufferHeight;
    const PanelTargetExtent target =
        ComputePanelTargetVideoExtent(perEyeWidth, perEyeHeight, screenWidthM, screenHeightM, distanceM, displayAspect);
    return ComputeVideoLayerExtent(bufferWidth, bufferHeight, layout, runtimeMaxWidth, runtimeMaxHeight, target.width,
                                   target.height);
}

// Size the layer swapchains take to show `wanted`. `current` is the size of the existing swapchains (zero when there
// are none) and `currentFull` the full size they were made for; `full` is the size without a panel target
// (ComputeVideoLayerExtent with no target).
// - The current swapchains stay while `wanted` is within the resize threshold of them, in either direction.
// - A rebuild within the threshold of `full` takes `full`: pulling the screen closer ends at the source's full
//   sharpness without a last rebuild that only adds a few pixels, and the swapchains then stay until `wanted` drops
//   past the threshold below `full`.
// - Swapchains made for another full size, left by another video or layout, are never kept: the threshold only
//   absorbs screen movement within one source.
inline VideoLayerExtent ChooseVideoLayerExtent(VideoLayerExtent current, VideoLayerExtent currentFull,
                                               VideoLayerExtent wanted, VideoLayerExtent full) {
    const bool hasCurrent = current.width != 0 && current.height != 0;
    if (hasCurrent && currentFull == full && WithinVideoLayerResizeThreshold(current, wanted)) {
        return current;
    }
    return WithinVideoLayerResizeThreshold(wanted, full) ? full : wanted;
}

inline bool FitsVideoLayerWithoutDownscale(uint32_t bufferWidth, uint32_t bufferHeight, VideoLayerLayout layout,
                                           uint32_t runtimeMaxWidth, uint32_t runtimeMaxHeight) {
    if (bufferWidth == 0 || bufferHeight == 0) {
        return false;
    }
    const uint32_t perEyeWidth = layout == VideoLayerLayout::SideBySide ? std::max(1u, bufferWidth / 2) : bufferWidth;
    const uint32_t perEyeHeight = layout == VideoLayerLayout::OverUnder ? std::max(1u, bufferHeight / 2) : bufferHeight;
    const VideoLayerExtent fitted =
        ComputeVideoLayerExtent(bufferWidth, bufferHeight, layout, runtimeMaxWidth, runtimeMaxHeight);
    return fitted.width == perEyeWidth && fitted.height == perEyeHeight;
}

// Where a flat photo sits in the screen plane, in meters: zoom scales it about its center and pan moves that center.
// The eye-buffer photo, its hole and its layer all take it, so the hole lines up with the layer.
struct PhotoPlacement {
    float offsetX = 0.0f;
    float offsetY = 0.0f;
    float width = 0.0f;
    float height = 0.0f;
};

inline PhotoPlacement ComputePhotoPlacement(float screenWidth, float screenHeight, float zoom, float panX, float panY) {
    const float scale = zoom < 0.1f ? 1.0f : zoom;
    return {panX, panY, screenWidth * scale, screenHeight * scale};
}

// Sub-rectangle of the decoded frame an eye's layer shows: uv = frameUv * scale + offset.
struct VideoLayerCrop {
    float offsetU = 0.0f;
    float offsetV = 0.0f;
    float scaleU = 1.0f;
    float scaleV = 1.0f;
};

// `eyeIndex` 0 is the left eye. `swapEyes` exchanges which half each eye receives. The halves are split inside the
// frame's visible area `frameCrop`, so decoder padding never shifts the boundary between the eyes.
inline VideoLayerCrop ComputeEyeCrop(VideoLayerLayout layout, int eyeIndex, bool swapEyes,
                                     const VideoCropUv &frameCrop = {}) {
    const int half = (swapEyes ? 1 - eyeIndex : eyeIndex) != 0 ? 1 : 0;
    VideoLayerCrop crop;
    if (layout == VideoLayerLayout::SideBySide) {
        crop.scaleU = 0.5f;
        crop.offsetU = 0.5f * static_cast<float>(half);
    } else if (layout == VideoLayerLayout::OverUnder) {
        crop.scaleV = 0.5f;
        crop.offsetV = 0.5f * static_cast<float>(half);
    }
    crop.offsetU = frameCrop.offsetU + crop.offsetU * frameCrop.scaleU;
    crop.offsetV = frameCrop.offsetV + crop.offsetV * frameCrop.scaleV;
    crop.scaleU *= frameCrop.scaleU;
    crop.scaleV *= frameCrop.scaleV;
    return crop;
}

} // namespace vrplayer
