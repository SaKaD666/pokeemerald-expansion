#version 450

layout(location = 0) in vec2 vUV;
layout(location = 0) out vec4 outColor;

layout(set = 0, binding = 0) uniform sampler2D uFrameTex;
layout(set = 0, binding = 1) uniform sampler2D uLcdTile;

layout(push_constant) uniform PresentParams
{
    vec2  frameSize;
    float lcdStrength;
    float brightness;
    float contrast;
    float saturation;
    float gamma;
    float warmth;
} pc;

void main()
{
    vec2  tileCoord = vUV * pc.frameSize;
    ivec2 maxCoord  = max(ivec2(pc.frameSize) - ivec2(1), ivec2(0));
    ivec2 texel     = clamp(ivec2(tileCoord), ivec2(0), maxCoord);

    vec3 color = texelFetch(uFrameTex, texel, 0).rgb;
    vec3 rgb   = color;

    if (pc.lcdStrength > 0.0)
    {
        vec3 mask = texture(uLcdTile, tileCoord).rgb;
        rgb = mix(color, color * mask, pc.lcdStrength);
    }

    if (pc.gamma != 1.0)
        rgb = pow(max(rgb, vec3(0.0)), vec3(pc.gamma));
    rgb = (rgb - 0.5) * pc.contrast + 0.5;
    rgb *= pc.brightness;

    if (pc.saturation != 1.0)
    {
        float luma = dot(rgb, vec3(0.2126, 0.7152, 0.0722));
        rgb = mix(vec3(luma), rgb, pc.saturation);
    }

    rgb.r += pc.warmth;
    rgb.b -= pc.warmth;

    outColor = vec4(clamp(rgb, 0.0, 1.0), 1.0);
}