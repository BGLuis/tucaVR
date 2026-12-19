// Video color pipeline shared by the shaders that sample the decoded YCbCr frame (included, not compiled alone):
// HDR tone mapping, color temperature, SGSR1 sharpening, sRGB linearization for the *_SRGB swapchains, and
// ITU-R BT.601 RGB-to-YCbCr conversion.
// Included by video.frag, stereo.frag, stereo_cubemap.frag, and video_layer.frag.

layout(set = 0, binding = 0) uniform sampler2D videoTexture;
layout(set = 0, binding = 1) uniform sampler3D lutTexture;

// Visible area of the decoded frame in texture UV, offset in xy and scale in zw (vrplayer::ComputeVideoCropUv). Each
// main() sets it from its push constants before sampling. Every tap is clamped to it, so neither the bilinear footprint
// nor the SGSR1 and downscale neighbours reach the decoder's padding rows (#176).
vec4 videoCrop = vec4(0.0, 0.0, 1.0, 1.0);

// Frame UV in [0, 1] to texture UV inside the crop.
vec2 CropVideoUv(vec2 uv) {
    return videoCrop.xy + uv * videoCrop.zw;
}

vec3 SampleVideoTexel(vec2 uv) {
    return texture(videoTexture, clamp(uv, videoCrop.xy, videoCrop.xy + videoCrop.zw)).rgb;
}

// RGB to YCbCr conversion (ITU-R BT.601) for illumination-invariant color distance measurement
vec3 RgbToYcbcr(vec3 rgb) {
    float y  =  0.299 * rgb.r + 0.587 * rgb.g + 0.114 * rgb.b;
    float cb = -0.168736 * rgb.r - 0.331264 * rgb.g + 0.5 * rgb.b;
    float cr =  0.5 * rgb.r - 0.418688 * rgb.g - 0.081312 * rgb.b;
    return vec3(y, cb, cr);
}

// Unconditional chroma key despill: clamps the dominant key channel regardless of alpha so
// opaque edge pixels carrying blended key color from 4:2:0 subsampling or filtering lose the fringe.
vec3 ApplyChromaDespill(vec3 color, vec3 keyColor) {
    if (keyColor.g > keyColor.r && keyColor.g > keyColor.b) {
        color.g = min(color.g, max(color.r, color.b));
    } else if (keyColor.b > keyColor.r && keyColor.b > keyColor.g) {
        color.b = min(color.b, max(color.r, color.g));
    } else if (keyColor.r > keyColor.g && keyColor.r > keyColor.b) {
        color.r = min(color.r, max(color.g, color.b));
    }
    return color;
}

// ST 2084 (PQ EOTF): converts PQ signal [0.0, 1.0] to relative linear luminance [0.0, 1.0],
// where 1.0 corresponds to the theoretical peak of 10,000 nits.
vec3 PqEotf(vec3 pq) {
    const float m1 = 0.1593017578125;
    const float m2 = 78.84375;
    const float c1 = 0.8359375;
    const float c2 = 18.8515625;
    const float c3 = 18.6875;
    vec3 p = pow(clamp(pq, 0.0, 1.0), vec3(1.0 / m2));
    vec3 num = max(p - c1, 0.0);
    vec3 den = max(c2 - c3 * p, 1e-6);
    return pow(num / den, vec3(1.0 / m1));
}

// BT.2100 HLG: inverse OETF -> scene light -> system OOTF (gamma 1.2,
// 1000 nits nominal peak) -> display nits.
vec3 HlgToDisplayNits(vec3 hlg) {
    const float a = 0.17883277;
    const float b = 0.28466892;
    const float c = 0.55991073;
    vec3 e = clamp(hlg, 0.0, 1.0);
    vec3 sceneLight = mix((exp((e - c) / a) + b) / 12.0, e * e / 3.0, lessThanEqual(e, vec3(0.5)));
    float ys = dot(sceneLight, vec3(0.2627, 0.6780, 0.0593));
    return sceneLight * pow(max(ys, 1e-6), 0.2) * 1000.0;
}

// BT.2020 -> BT.709 primaries (ITU-R BT.2087) in linear light. Column by column (GLSL).
const mat3 kBt2020ToBt709 = mat3(
     1.6605, -0.1246, -0.0182,
    -0.5876,  1.1329, -0.1006,
    -0.0728, -0.0083,  1.1187);

// Hable Filmic tone mapping curve (Uncharted 2 / John Hable)
// Constants:
//   A = 0.15 (Shoulder Strength)
//   B = 0.50 (Linear Strength)
//   C = 0.10 (Linear Angle)
//   D = 0.20 (Toe Strength)
//   E = 0.02 (Toe Numerator)
//   F = 0.30 (Toe Denominator)
float HableFilmicCurve(float x) {
    const float A = 0.15;
    const float B = 0.50;
    const float C = 0.10;
    const float D = 0.20;
    const float E = 0.02;
    const float F = 0.30;
    return ((x * (A * x + C * B) + D * E) / (x * (A * x + B) + D * F)) - (E / F);
}

// Adaptive Polynomial Cubic S-Curve
// f(x) = x * x * (3.0 - 2.0 * x)
// Fixed anchors at black (0.0), mid-tone (0.5), and white (1.0).
// Eliminates mid-tone gamma drift and enriches micro-contrast without banding.
float ApplyCubicSCurve(float value, float strength) {
    if (strength <= 0.0) {
        return value;
    }
    float c = clamp(value, 0.0, 1.0);
    float s = c * c * (3.0 - 2.0 * c);
    return mix(c, s, strength);
}

// Filmic HDR -> SDR Tonemapping (PQ / HLG for Quest 3 display)
// `transfer`: 1 = PQ (ST 2084), 2 = HLG (BT.2100).
// `luminance`: viewer brightness multiplier on the exposure, 1.0 = neutral.
vec3 TonemapHdrToSdr(vec3 hdrColor, int transfer, float luminance) {
    vec3 nits = (transfer == 2) ? HlgToDisplayNits(hdrColor) : PqEotf(hdrColor) * 10000.0;
    // Linear BT.709 scene normalization (100 nits = 1.0 linear)
    vec3 scene = max(kBt2020ToBt709 * (nits / 100.0), vec3(0.0));

    // Linear white point W calibrated for cinema mastering peak (4,000 nits). It moves with the exposure so
    // 4,000 nits stays at 1.0 at any luminance setting.
    const float kW = 40.0;
    const float kExposure = 3.0;
    float exposure = kExposure * luminance;
    float whiteScale = 1.0 / max(HableFilmicCurve(kW * exposure), 1e-4);

    // 1. Map the largest channel and scale the others by the same ratio, which keeps R:G:B and so the hue.
    float peak = max(max(scene.r, scene.g), scene.b);
    float mappedPeak = clamp(HableFilmicCurve(peak * exposure) * whiteScale, 0.0, 1.0);
    vec3 tonemapped = scene * (mappedPeak / max(peak, 1e-5));

    // 2. Conversion to SDR display gamma (Rec.709 / sRGB 2.2)
    vec3 gammaColor = pow(tonemapped, vec3(1.0 / 2.2));

    // 3. Cubic S-Curve for contrast, on the peak for the same reason as the curve
    float gammaPeak = max(max(gammaColor.r, gammaColor.g), gammaColor.b);
    return gammaColor * (ApplyCubicSCurve(gammaPeak, 0.18) / max(gammaPeak, 1e-5));
}

// Planckian locus approximation (2700K to 6500K Kelvin / Night Mode ~3000K)
vec3 ApplyColorTemperature(vec3 color, float tempK) {
    float t = tempK / 100.0;
    vec3 tempColor;
    if (t <= 66.0) {
        tempColor.r = 1.0;
    } else {
        tempColor.r = clamp(1.292 * pow(t - 60.0, -0.1332), 0.0, 1.0);
    }

    if (t <= 66.0) {
        tempColor.g = clamp(0.3901 * log(max(t, 1.0)) - 0.6318, 0.0, 1.0);
    } else {
        tempColor.g = clamp(1.130 * pow(t - 60.0, -0.0755), 0.0, 1.0);
    }

    if (t >= 66.0) {
        tempColor.b = 1.0;
    } else if (t <= 19.0) {
        tempColor.b = 0.0;
    } else {
        tempColor.b = clamp(0.5432 * log(max(t - 10.0, 1.0)) - 1.1962, 0.0, 1.0);
    }

    return color * tempColor;
}

// SGSR1 kernel (Snapdragon Game Super Resolution v1 / edge-aware, 9 taps)
vec3 ApplySGSR1(vec2 uv, float sharpness, vec2 texelSize) {
    vec2 dx = vec2(texelSize.x, 0.0);
    vec2 dy = vec2(0.0, texelSize.y);

    // 9 taps: center, 4 cardinal, 4 diagonal
    vec3 c  = SampleVideoTexel(uv);
    vec3 n  = SampleVideoTexel(uv + dy);
    vec3 s  = SampleVideoTexel(uv - dy);
    vec3 e  = SampleVideoTexel(uv + dx);
    vec3 w  = SampleVideoTexel(uv - dx);
    vec3 ne = SampleVideoTexel(uv + dx + dy);
    vec3 nw = SampleVideoTexel(uv - dx + dy);
    vec3 se = SampleVideoTexel(uv + dx - dy);
    vec3 sw = SampleVideoTexel(uv - dx - dy);

    // Luma for the gradient analysis
    const vec3 luma = vec3(0.299, 0.587, 0.114);
    float lC  = dot(c, luma);
    float lN  = dot(n, luma);
    float lS  = dot(s, luma);
    float lE  = dot(e, luma);
    float lW  = dot(w, luma);
    float lNE = dot(ne, luma);
    float lNW = dot(nw, luma);
    float lSE = dot(se, luma);
    float lSW = dot(sw, luma);

    // Directional edge gradients
    float gradH = abs((lNW + 2.0 * lW + lSW) - (lNE + 2.0 * lE + lSE));
    float gradV = abs((lNW + 2.0 * lN + lNE) - (lSW + 2.0 * lS + lSE));
    float gradD1 = abs((2.0 * lNW + lN + lW) - (2.0 * lSE + lS + lE));
    float gradD2 = abs((2.0 * lNE + lN + lE) - (2.0 * lSW + lS + lW));

    // Local min and max to clamp ringing
    vec3 minColor = min(c, min(min(n, s), min(e, w)));
    minColor = min(minColor, min(min(ne, nw), min(se, sw)));
    vec3 maxColor = max(c, max(max(n, s), max(e, w)));
    maxColor = max(maxColor, max(max(ne, nw), max(se, sw)));

    // Directional adaptive weights
    float wH = 1.0 / (1.0 + gradH * 4.0);
    float wV = 1.0 / (1.0 + gradV * 4.0);
    float wDiag = 1.0 / (1.0 + (gradD1 + gradD2) * 2.0);

    // A large gradH means a vertical edge, which runs through n and s; a large gradV a horizontal one, through e and w.
    // Each pair takes the weight of the other axis so the smoothing follows the edge instead of crossing it.
    vec3 cardinalAvg = (n + s) * wV + (e + w) * wH;
    float cardinalSum = 2.0 * (wH + wV);
    vec3 diagonalAvg = (ne + nw + se + sw) * wDiag;
    float diagonalSum = 4.0 * wDiag;

    vec3 reconstructed = (c * 2.0 + cardinalAvg + diagonalAvg * 0.5) / (2.0 + cardinalSum + diagonalSum * 0.5);
    // Where no horizontal or vertical edge stands out the reconstruction is a plain 3x3 blur, so the center sample is
    // kept there, as the reference SGSR1 does for non-edge pixels.
    vec3 base = mix(c, reconstructed, abs(wH - wV));

    // Sharpening adapted to the local contrast
    vec3 amp = sqrt(clamp(min(minColor, 2.0 - maxColor) / max(maxColor, vec3(0.001)), 0.0, 1.0));
    float peak = -mix(8.0, 4.0, clamp(sharpness, 0.0, 1.0));
    vec3 wgt = amp / peak;
    vec3 sharpened = ((n + s + e + w) * wgt + base) / (1.0 + 4.0 * wgt);

    vec3 finalColor = clamp(sharpened, minColor, maxColor);
    return mix(c, finalColor, clamp(sharpness * 1.5, 0.0, 1.0));
}

// Multi-tap box-bilinear area downsampling filter.
// Smooths high-frequency detail and eliminates shimmering when minifying video textures.
vec3 SampleVideoDownscale(vec2 uv, vec2 uvDx, vec2 uvDy, vec2 texelSize) {
    vec2 fw = max(abs(uvDx) + abs(uvDy), texelSize);
    vec2 offset = fw * 0.333333;
    vec3 center = SampleVideoTexel(uv);
    vec3 s0 = SampleVideoTexel(uv + vec2(-offset.x, -offset.y));
    vec3 s1 = SampleVideoTexel(uv + vec2( offset.x, -offset.y));
    vec3 s2 = SampleVideoTexel(uv + vec2(-offset.x,  offset.y));
    vec3 s3 = SampleVideoTexel(uv + vec2( offset.x,  offset.y));
    return center * 0.36 + (s0 + s1 + s2 + s3) * 0.16;
}

// Texels covered per pixel along the screen axis that covers the most: the Vulkan scale factor rho_max. The L1
// fwidth(uv) grows when the view rolls (cos 3 deg + sin 3 deg > 1.05), so a 1:1 video tilted by a few degrees took
// the downscale blur; the length of each derivative does not change with the roll.
float TexelFootprint(vec2 uvDx, vec2 uvDy, vec2 texelSize) {
    return max(length(uvDx / texelSize), length(uvDy / texelSize));
}

// Unified video texture sampler:
// - Uses multi-tap area downsampling when minifying (downscaling) the video texture
//   to eliminate high-frequency shimmering and aliasing.
// - Uses SGSR1 edge-adaptive upscaling when magnifying with sharpness > 0.01.
// - Falls back to standard bilinear texture fetch otherwise.
// The UV derivatives come from the caller, which must take them in uniform control flow (before any early return).
vec3 SampleVideoSgsrOrLinearGrad(vec2 uv, vec2 uvDx, vec2 uvDy, float sharpness, vec2 texelSize) {
    if (texelSize.x <= 0.0 || texelSize.y <= 0.0) {
        return SampleVideoTexel(uv);
    }
    if (TexelFootprint(uvDx, uvDy, texelSize) > 1.05) {
        return SampleVideoDownscale(uv, uvDx, uvDy, texelSize);
    }
    if (sharpness > 0.01) {
        return ApplySGSR1(uv, sharpness, texelSize);
    }
    return SampleVideoTexel(uv);
}

vec3 SampleVideoSgsrOrLinear(vec2 uv, float sharpness, vec2 texelSize) {
    return SampleVideoSgsrOrLinearGrad(uv, dFdx(uv), dFdy(uv), sharpness, texelSize);
}

// Exact piecewise sRGB EOTF. The eye swapchain is an *_SRGB format, so the hardware applies the
// sRGB OETF on write; linearizing the video's gamma-coded value here makes that encode round-trip to the
// original code value instead of encoding twice.
vec3 SrgbEotf(vec3 c) {
    c = clamp(c, 0.0, 1.0);
    return mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), greaterThan(c, vec3(0.04045)));
}

// Inverse of SrgbEotf: back to the gamma-coded value an *_SRGB image view decoded on sampling.
vec3 SrgbOetf(vec3 c) {
    c = clamp(c, 0.0, 1.0);
    return mix(c * 12.92, 1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055, greaterThan(c, vec3(0.0031308)));
}

// 3D .cube Color LUT evaluation. Maps input normalized SDR RGB to half-texel centered
// coordinates in [0.5/size, 1.0 - 0.5/size] to perform seamless trilinear interpolation
// across the table entries.
vec3 ApplyLut3D(vec3 sdrRgb) {
    vec3 texSize = vec3(textureSize(lutTexture, 0));
    vec3 coord = (0.5 / texSize) + clamp(sdrRgb, 0.0, 1.0) * ((texSize - 1.0) / texSize);
    return texture(lutTexture, coord).rgb;
}
