#ifndef GUARD_PLATFORM_VIDEO_H
#define GUARD_PLATFORM_VIDEO_H

#include "global.h"

#ifdef VIDEO_BACKEND_VULKAN
#include <stdbool.h>
#include <vulkan/vulkan.h>

bool Video_Init(void);
void Video_PresentRgb555(const u16 *pixels, u32 width, u32 height);
void Video_Shutdown(void);

bool Platform_VkGetRequiredExtensions(u32 *count, const char **outExtensions);
VkResult Platform_VkCreateSurface(VkInstance instance, VkSurfaceKHR *outSurface);
void Platform_VkGetDrawableSize(u32 *outWidth, u32 *outHeight);
const char *Platform_VkGetCachePath(void);
#endif

#endif // GUARD_PLATFORM_VIDEO_H
