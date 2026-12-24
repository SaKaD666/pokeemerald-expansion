#version 450

layout(location = 0) in vec2 vUV;
layout(location = 0) out vec4 outColor;

layout(set = 0, binding = 0) uniform sampler2D uFrameTex;

layout(push_constant) uniform PushConstants
{
    vec2 uvScale;
} pc;

void main()
{
    outColor = texture(uFrameTex, vUV * pc.uvScale);
}
