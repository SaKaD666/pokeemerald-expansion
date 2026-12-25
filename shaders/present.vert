#version 450

layout(location = 0) out vec2 vFrameUV;
layout(location = 1) out vec2 vLcdUV;

layout(std430, push_constant) uniform PresentParams
{
    vec2  frameUvScale;
    vec2  frameSize;
    float lcdStrength;
    float brightness;
    float contrast;
    float saturation;
    float gamma;
    float warmth;
    uint  intScale;
    uint  colorGradeActive;
    uint  lcdMx[8];
    uint  lcdMy[2];
} pc;

void main()
{
    vec2 uv = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
    vFrameUV = uv * pc.frameUvScale;
    vLcdUV = uv * pc.frameSize;
    gl_Position = vec4(uv * 2.0 - 1.0, 0.0, 1.0);
}
