#version 450

// Vertex shader para Cubemap / EAC projetado na esfera 360 e suporte a SGSR1.
// Passa direção tridimensional no espaço do objeto (vWorldDirection),
// coordenadas UV, parâmetros estéreo e índices de layout para o fragment shader.

layout(location = 0) in vec3 inPosition;
layout(location = 1) in vec2 inTexCoord;

layout(push_constant) uniform PushConstants {
    mat4  mvp;
    vec4  videoCrop;     // visible area of the decoded frame: UV offset (xy) and scale (zw)
    int   layoutBits;    // eyeIndex, swapEyes, stereoLayout, cubemapLayout, projectionType (stereo_layout_bits.h)
    int   polar180;      // não usado em cubemap (sempre 360)
    float sharpness;     // 0.0 = amostragem direta, > 0.0 = SGSR1
    float hdrLuminance; // viewer brightness multiplier on the HDR exposure, 1.0 = neutral
    int   isHdr;         // T-HDR: 1 = fonte PQ/HLG, aplicar tonemap no fragment shader
    float texelWidth;    // 1.0 / buffer width (padding included)
    float texelHeight;   // 1.0 / buffer height (padding included)
    int   chromaKeyEnabled; // alinhamento com StereoPushConstants
    uint  chromaColorRgb;
    float chromaSimilarity;
    float chromaSmoothness;
    float colorTemperature; // Kelvin (2700 a 6500) ou negativo (< 0.0) para Night Mode
} pc;

layout(location = 0) out vec2 vTexCoord;
layout(location = 1) flat out int vEye;
layout(location = 2) flat out int vSwapEyes;
layout(location = 3) flat out int vStereoLayout;
layout(location = 4) flat out float vSharpness;
layout(location = 5) flat out float vHdrLuminance;
layout(location = 6) flat out int vCubemapLayout;
layout(location = 7) flat out int vProjectionType;
layout(location = 8) out vec3 vWorldDirection;
layout(location = 9) flat out int vIsHdr;
layout(location = 10) flat out vec2 vTexelSize;
layout(location = 11) flat out float vColorTemperature;
layout(location = 12) flat out vec4 vVideoCrop;

void main() {
    gl_Position       = pc.mvp * vec4(inPosition, 1.0);
    vTexCoord         = inTexCoord;
    vEye              = pc.layoutBits & 0x1;
    vSwapEyes         = (pc.layoutBits >> 1) & 0x1;
    vStereoLayout     = (pc.layoutBits >> 2) & 0x3;
    vSharpness        = pc.sharpness;
    vHdrLuminance    = pc.hdrLuminance;
    vCubemapLayout    = (pc.layoutBits >> 4) & 0xF;
    vProjectionType   = (pc.layoutBits >> 8) & 0xF;
    vWorldDirection   = inPosition;
    vIsHdr            = pc.isHdr;
    vTexelSize        = vec2(pc.texelWidth, pc.texelHeight);
    vColorTemperature = pc.colorTemperature;
    vVideoCrop        = pc.videoCrop;
}
