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
    ivec2 vpOrigin;
    uint  intScale;
    uint  _pad;
} pc;

void main()
{
    ivec2 maxCoord = max(ivec2(pc.frameSize) - ivec2(1), ivec2(0));
    vec3 color;
    vec3 rgb;

    if (pc.intScale > 0u)
    {
        int scale = int(pc.intScale);
        ivec2 localPx = max(ivec2(gl_FragCoord.xy) - pc.vpOrigin, ivec2(0));
        ivec2 texel   = clamp(localPx / scale, ivec2(0), maxCoord);

        color = texelFetch(uFrameTex, texel, 0).rgb;
        rgb   = color;

        if (pc.lcdStrength > 0.0)
        {
            ivec2 subPx   = localPx - (localPx / scale) * scale;
            ivec2 tileMax = max(textureSize(uLcdTile, 0) - ivec2(1), ivec2(0));
            vec3 mask     = texelFetch(uLcdTile, clamp(subPx, ivec2(0), tileMax), 0).rgb;
            rgb = mix(color, color * mask, pc.lcdStrength);
        }
    }
    else
    {
        vec2  tileCoord = vUV * pc.frameSize;
        ivec2 texel     = clamp(ivec2(tileCoord), ivec2(0), maxCoord);

        color = texelFetch(uFrameTex, texel, 0).rgb;
        rgb   = color;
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