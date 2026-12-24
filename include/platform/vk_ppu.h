#ifndef GUARD_PLATFORM_VK_PPU_H
#define GUARD_PLATFORM_VK_PPU_H

#ifdef VIDEO_BACKEND_VULKAN

#include <stdbool.h>
#include <stdint.h>
#include <vulkan/vulkan.h>

#define VK_PPU_FRAMES_IN_FLIGHT 2
#define VK_PPU_MAX_SCANLINES    288
#define VK_PPU_GBA_WIDTH        240
#define VK_PPU_GBA_HEIGHT       160

#define VK_PPU_FLAG_EXTENDED_VIEW (1u << 0)
#define VK_PPU_FLAG_CLIP_BG0_SAFE (1u << 1)

#define VK_PPU_EXT_MAP_W             80u
#define VK_PPU_EXT_MAP_H             48u
#define VK_PPU_EXT_MAP_LAYERS        3u
#define VK_PPU_EXT_MAP_ORIGIN_META_X 12
#define VK_PPU_EXT_MAP_ORIGIN_META_Y 6
#define VK_PPU_EXT_MAP_BYTES         (VK_PPU_EXT_MAP_LAYERS * VK_PPU_EXT_MAP_W * VK_PPU_EXT_MAP_H * sizeof(uint16_t))

struct PpuViewport
{
    uint32_t outW;
    uint32_t outH;
    int32_t  safeOffsetX;
    int32_t  safeOffsetY;
    uint32_t scanlineCount;
    uint32_t extendedMask;
    uint32_t flags;
    uint32_t extOriginPacked;
};

struct PpuScanlineState
{
    uint32_t dispcnt;
    uint32_t bgcnt[4];
    uint32_t bghofs[4];
    uint32_t bgvofs[4];
    int32_t  bg2RefX;
    int32_t  bg2RefY;
    int32_t  bg2pa;
    int32_t  bg2pb;
    int32_t  bg2pc;
    int32_t  bg2pd;
    int32_t  bg3RefX;
    int32_t  bg3RefY;
    int32_t  bg3pa;
    int32_t  bg3pb;
    int32_t  bg3pc;
    int32_t  bg3pd;
    uint32_t win0h;
    uint32_t win0v;
    uint32_t win1h;
    uint32_t win1v;
    uint32_t winin;
    uint32_t winout;
    uint32_t bldcnt;
    uint32_t bldalpha;
    uint32_t bldy;
    uint32_t mosaic;
    uint32_t backdropColor;
};

bool VkPpu_Init(VkPhysicalDevice physicalDevice, VkDevice device,
                VkPipelineCache pipelineCache, VkImageView outStorageView);
void VkPpu_Shutdown(VkDevice device);
bool VkPpu_IsOverworldExtendedEligible(void);
void VkPpu_CaptureFrame(struct PpuViewport *outViewport,
                        uint32_t targetW, uint32_t targetH,
                        bool allowExtended);
void VkPpu_UploadAndRecord(VkCommandBuffer cmd, uint32_t frameIdx,
                           const struct PpuViewport *viewport);

#endif // VIDEO_BACKEND_VULKAN

#endif // GUARD_PLATFORM_VK_PPU_H