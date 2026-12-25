#version 450

layout(location = 0) in vec2 vFrameUV;
layout(location = 1) in vec2 vLcdUV;
layout(location = 0) out vec4 outColor;

layout(constant_id = 0) const uint kPresentMode = 0u;

layout(set = 0, binding = 0) uniform sampler2D uFrameTex;
layout(set = 0, binding = 1) uniform sampler2D uLcdTile;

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
    if (kPresentMode == 2u)
    {
        outColor = vec4(texture(uFrameTex, vFrameUV).rgb, 1.0);
        return;
    }

    if (kPresentMode == 1u)
    {
        vec3 color = texture(uFrameTex, vFrameUV).rgb;
        vec3 mask  = texture(uLcdTile, vLcdUV).rgb * 2.0;
        outColor   = vec4(min(color * mask, vec3(1.0)), 1.0);
        return;
    }

    vec3 color = texture(uFrameTex, vFrameUV).rgb;
    vec3 rgb   = color;

    if (pc.lcdStrength > 0.0 && pc.intScale > 0u)
    {
        if (pc.intScale <= 8u)
        {
            ivec2 sub   = clamp(ivec2(fract(vLcdUV) * float(pc.intScale)), ivec2(0), ivec2(int(pc.intScale) - 1));
            vec3  mx    = unpackUnorm4x8(pc.lcdMx[sub.x]).rgb * 2.0;
            uint  myW   = pc.lcdMy[sub.y >> 2];
            float my    = float((myW >> ((sub.y & 3) * 8)) & 0xFFu) * (1.0 / 255.0);
            rgb = mix(color, color * (mx * my), pc.lcdStrength);
        }
        else
        {
            ivec2 lcdPx = clamp(ivec2(fract(vLcdUV) * float(pc.intScale)), ivec2(0), ivec2(int(pc.intScale) - 1));
            vec3  mask  = texelFetch(uLcdTile, lcdPx, 0).rgb * 2.0;
            rgb = mix(color, color * mask, pc.lcdStrength);
        }
    }

    if (pc.colorGradeActive != 0u)
    {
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
    }

    outColor = vec4(clamp(rgb, 0.0, 1.0), 1.0);
}