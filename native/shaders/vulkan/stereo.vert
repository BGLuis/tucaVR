#version 450

// Estagio 5 — vertex shader para quad SBS/OU e esfera 360/180 + Upscaling SGSR1.
// Passa UV, indices de olho e parametros de nitidez/upscaling para o fragment shader.

layout(location = 0) in vec3 inPosition;
layout(location = 1) in vec2 inTexCoord;

layout(push_constant) uniform PushConstants {
    mat4  mvp;
    vec4  videoCrop;     // visible area of the decoded frame: UV offset (xy) and scale (zw)
    // eyeIndex, swapEyes, stereoLayout, cubemapLayout and projectionType packed as in stereo_layout_bits.h; the
    // cubemap fields are only read by the stereo_cubemap pair, which shares this layout (StereoPushConstants in C++).
    int   layoutBits;
    int   polar180;      // 0 = 360 completo, 1 = 180 hemisferio frontal
    float sharpness;     // 0.0 = amostragem direta, > 0.0 = forca do SGSR1
    float hdrLuminance; // viewer brightness multiplier on the HDR exposure, 1.0 = neutral
    int   isHdr;         // T-HDR: 1 = fonte PQ/HLG, aplicar tonemap no fragment shader
    float texelWidth;    // 1.0 / buffer width (padding included)
    float texelHeight;   // 1.0 / buffer height (padding included)
    int   chromaKeyEnabled; // 0 = desligado, 1 = ativo
    uint  chromaColorRgb;   // 0xRRGGBB (ex: 0x00FF00)
    float chromaSimilarity; // corte de distancia cromatica (ex: 0.35)
    float chromaSmoothness; // suavidade da transicao de borda (ex: 0.10)
    float colorTemperature; // Kelvin (2700 a 6500) ou negativo (< 0.0) para Night Mode
} pc;

layout(location = 0) out vec2 vTexCoord;
layout(location = 1) flat out int vEye;
layout(location = 2) flat out int vSwapEyes;
layout(location = 3) flat out int vStereoLayout;
layout(location = 4) flat out int vPolar180;
layout(location = 5) flat out float vSharpness;
layout(location = 6) flat out float vHdrLuminance;
layout(location = 7) flat out int vIsHdr;
layout(location = 8) flat out vec2 vTexelSize;
layout(location = 9) flat out int vChromaKeyEnabled;
layout(location = 10) flat out uint vChromaColorRgb;
layout(location = 11) flat out float vChromaSimilarity;
layout(location = 12) flat out float vChromaSmoothness;
layout(location = 13) flat out float vColorTemperature;
layout(location = 14) flat out vec4 vVideoCrop;

void main() {
    gl_Position = pc.mvp * vec4(inPosition, 1.0);
    vTexCoord   = inTexCoord;
    vEye        = pc.layoutBits & 0x1;
    vSwapEyes   = (pc.layoutBits >> 1) & 0x1;
    vStereoLayout = (pc.layoutBits >> 2) & 0x3;
    vPolar180   = pc.polar180;
    vSharpness  = pc.sharpness;
    vHdrLuminance = pc.hdrLuminance;
    vIsHdr = pc.isHdr;
    vTexelSize  = vec2(pc.texelWidth, pc.texelHeight);
    vChromaKeyEnabled = pc.chromaKeyEnabled;
    vChromaColorRgb = pc.chromaColorRgb;
    vChromaSimilarity = pc.chromaSimilarity;
    vChromaSmoothness = pc.chromaSmoothness;
    vColorTemperature = pc.colorTemperature;
    vVideoCrop = pc.videoCrop;
}
