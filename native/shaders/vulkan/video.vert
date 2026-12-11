#version 450

// Estagio 3 do plano de migracao Vulkan + Upscaling SGSR1 (Modo Qualidade/Auto):
// shader de vertice do quad de video — passa UV e parametros de upscaling para o fragment shader.

layout(location = 0) in vec3 inPosition;
layout(location = 1) in vec2 inTexCoord;

layout(push_constant) uniform PushConstants {
    mat4  mvp;
    vec4  videoCrop;        // visible area of the decoded frame: UV offset (xy) and scale (zw)
    float sharpness;        // 0.0 = amostragem bilinear direta, > 0.0 = forca do kernel SGSR1
    float hdrLuminance;    // viewer brightness multiplier on the HDR exposure, 1.0 = neutral
    int   isHdr;            // T-HDR: 1 = fonte PQ/HLG, aplicar tonemap no fragment shader
    float texelWidth;       // 1.0 / buffer width (padding included)
    float texelHeight;      // 1.0 / buffer height (padding included)
    int   chromaKeyEnabled; // 0 = desligado, 1 = ativo
    uint  chromaColorRgb;   // 0xRRGGBB (ex: 0x00FF00)
    float chromaSimilarity; // corte de distancia cromatica (ex: 0.35)
    float chromaSmoothness; // suavidade da transicao de borda (ex: 0.10)
    float colorTemperature; // Kelvin (2700 a 6500) ou negativo (< 0.0) para Night Mode
} pc;

layout(location = 0) out vec2 vTexCoord;
layout(location = 1) flat out float vSharpness;
layout(location = 2) flat out float vHdrLuminance;
layout(location = 3) flat out int vIsHdr;
layout(location = 4) flat out vec2 vTexelSize;
layout(location = 5) flat out int vChromaKeyEnabled;
layout(location = 6) flat out uint vChromaColorRgb;
layout(location = 7) flat out float vChromaSimilarity;
layout(location = 8) flat out float vChromaSmoothness;
layout(location = 9) flat out float vColorTemperature;
layout(location = 10) flat out vec4 vVideoCrop;

void main() {
    gl_Position = pc.mvp * vec4(inPosition, 1.0);
    vTexCoord = inTexCoord;
    vSharpness = pc.sharpness;
    vHdrLuminance = pc.hdrLuminance;
    vIsHdr = pc.isHdr;
    vTexelSize = vec2(pc.texelWidth, pc.texelHeight);
    vChromaKeyEnabled = pc.chromaKeyEnabled;
    vChromaColorRgb = pc.chromaColorRgb;
    vChromaSimilarity = pc.chromaSimilarity;
    vChromaSmoothness = pc.chromaSmoothness;
    vColorTemperature = pc.colorTemperature;
    vVideoCrop = pc.videoCrop;
}
