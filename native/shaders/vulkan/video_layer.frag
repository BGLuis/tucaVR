#version 450
#extension GL_GOOGLE_include_directive : require

// Same color path as video.frag for a flat, opaque frame (HDR tone mapping, color temperature, SGSR1 sharpening, sRGB
// linearization), or as stereo.frag for a photo, written into a composition layer swapchain. No chroma key or packed
// alpha: those keep the eye buffer.

#include "video_common.glsl"

layout(push_constant) uniform PushConstants {
    vec4  videoCrop;
    vec2  uvOffset;
    vec2  uvScale;
    float sharpness;
    float texelWidth;
    float texelHeight;
    int   isHdr;
    float colorTemperature;
    float hdrLuminance;
} pc;

layout(location = 0) in vec2 vTexCoord;

layout(location = 0) out vec4 outColor;

// Set by the photo pipeline (CreateVideoLayerResources), as in stereo.frag: the photo is a mipmapped *_SRGB image,
// so sampling returns linear light and the mips, not the video downscale taps, filter minification.
layout(constant_id = 0) const bool kMipmappedSrgbSource = false;

void main() {
    videoCrop = pc.videoCrop;
    const vec2 texelSize = vec2(pc.texelWidth, pc.texelHeight);
    vec3 color;
    if (kMipmappedSrgbSource) {
        // Re-encoded to the gamma-coded value the LUT expects; SrgbEotf below undoes it for the sRGB swapchain.
        color = SrgbOetf(texture(videoTexture, vTexCoord).rgb);
    } else {
        color = SampleVideoSgsrOrLinear(vTexCoord, pc.sharpness, texelSize);
    }
    if (pc.isHdr != 0) {
        color = TonemapHdrToSdr(color, pc.isHdr, pc.hdrLuminance);
    }

    if (pc.colorTemperature < 0.0) {
        color = ApplyColorTemperature(color, 3000.0);
    } else if (abs(pc.colorTemperature - 6500.0) > 1.0 && pc.colorTemperature > 1000.0) {
        color = ApplyColorTemperature(color, pc.colorTemperature);
    }

    color = ApplyLut3D(color);

    outColor = vec4(SrgbEotf(color), 1.0);
}
