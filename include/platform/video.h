#ifndef GUARD_PLATFORM_VIDEO_H
#define GUARD_PLATFORM_VIDEO_H

#include "global.h"

#ifdef PORTABLE
void Video_GetActiveViewport(s32 *outW, s32 *outH, s32 *outSafeOffX, s32 *outSafeOffY);
#endif

#ifdef VIDEO_BACKEND_VULKAN
#include <stdbool.h>
#include <vulkan/vulkan.h>

#define VK_PPU_OAM_EXT_VALID        (1u << 0)
#define VK_PPU_OAM_EXT_HIDDEN       (1u << 1)
#define VK_PPU_OAM_EXT_WRAP_320x256 (1u << 2)

struct Sprite;
void Sprite_SetFrameExtFlags(const struct Sprite *sprite, uint32_t flags);

void VkPpu_OamExtBeginBuild(void);
void VkPpu_OamExtSetEntry(uint32_t oamIndex, int32_t x, int32_t y, uint32_t flags);
void VkPpu_OamExtCommit(void);

enum VideoAspectMode
{
    VIDEO_ASPECT_AUTO = 0,
    VIDEO_ASPECT_3_2,
    VIDEO_ASPECT_4_3,
    VIDEO_ASPECT_8_7,
    VIDEO_ASPECT_16_10,
    VIDEO_ASPECT_16_9,
    VIDEO_ASPECT_COUNT
};

struct LcdShaderParams
{
    float lcdStrength;
    float brightness;
    float contrast;
    float saturation;
    float gamma;
    float warmth;
};

bool Video_Init(void);
void Video_PresentRgb555(const u16 *pixels, u32 width, u32 height);
void Video_PresentPpuFrame(void);
void Video_Shutdown(void);

void Video_CycleAspectMode(void);
enum VideoAspectMode Video_GetAspectMode(void);
const char *Video_GetAspectModeName(enum VideoAspectMode mode);
void Video_ToggleLcdFilter(void);
bool Video_IsLcdFilterEnabled(void);

void Video_SetShaderParams(const struct LcdShaderParams *params);
void Video_GetShaderParams(struct LcdShaderParams *outParams);
void Video_ResetShaderParams(void);

bool Platform_VkGetRequiredExtensions(u32 *count, const char **outExtensions);
VkResult Platform_VkCreateSurface(VkInstance instance, VkSurfaceKHR *outSurface);
void Platform_VkGetDrawableSize(u32 *outWidth, u32 *outHeight);
const char *Platform_VkGetCachePath(void);
#endif

#endif // GUARD_PLATFORM_VIDEO_H
