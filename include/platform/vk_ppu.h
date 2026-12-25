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
#define VK_PPU_FLAG_HAS_EXT_SEC   (1u << 2)

#define VK_PPU_EXT_MAP_W             80u
#define VK_PPU_EXT_MAP_H             48u
#define VK_PPU_EXT_MAP_LAYERS        3u
#define VK_PPU_EXT_MAP_ORIGIN_META_X 12
#define VK_PPU_EXT_MAP_ORIGIN_META_Y 6
#define VK_PPU_EXT_MAP_BYTES         (VK_PPU_EXT_MAP_LAYERS * VK_PPU_EXT_MAP_W * VK_PPU_EXT_MAP_H * sizeof(uint16_t))

#define VK_PPU_EXT_META_W            (VK_PPU_EXT_MAP_W / 2u)
#define VK_PPU_EXT_META_H            (VK_PPU_EXT_MAP_H / 2u)
#define VK_PPU_EXT_META_COUNT        (VK_PPU_EXT_META_W * VK_PPU_EXT_META_H)
#define VK_PPU_EXT_SEC_MAX_SLOTS     4u
#define VK_PPU_EXT_SEC_TILE_BYTES    (512u * 32u)
#define VK_PPU_EXT_SEC_PAL_COLORS    256u
#define VK_PPU_EXT_SEC_PAL_BYTES     (VK_PPU_EXT_SEC_PAL_COLORS * sizeof(uint16_t))

struct VkPpuExtSecHeader
{
    uint32_t slotInfo[VK_PPU_EXT_SEC_MAX_SLOTS];
    uint8_t  metaSlots[VK_PPU_EXT_META_COUNT];
    uint16_t slotPalettes[VK_PPU_EXT_SEC_MAX_SLOTS][VK_PPU_EXT_SEC_PAL_COLORS];
};

#define VK_PPU_EXT_SEC_HEADER_BYTES  sizeof(struct VkPpuExtSecHeader)
#define VK_PPU_EXT_SEC_TOTAL_BYTES   (VK_PPU_EXT_SEC_HEADER_BYTES + VK_PPU_EXT_SEC_MAX_SLOTS * VK_PPU_EXT_SEC_TILE_BYTES)

struct VkPpuOamExt
{
    int16_t  x;
    int16_t  y;
    uint32_t flags;
};

#define VK_PPU_OAM_EXT_BYTES         (128u * sizeof(struct VkPpuOamExt))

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
                const VkImageView outStorageViews[VK_PPU_FRAMES_IN_FLIGHT]);
void VkPpu_Shutdown(VkDevice device);
bool VkPpu_IsOverworldExtendedEligible(void);
void VkPpu_CaptureFrame(struct PpuViewport *outViewport,
                        uint32_t targetW, uint32_t targetH,
                        bool allowExtended);
void VkPpu_UploadAndRecord(VkCommandBuffer cmd, uint32_t frameIdx,
                           const struct PpuViewport *viewport);
#ifdef VK_PERF_LOG
void VkPpu_GetPerfMemInfo(uint32_t *outMemIdx, uint32_t *outMemFlags);
uint32_t VkPpu_GetLastFastPath(void);
uint32_t VkPpu_GetLastNoBlend(void);
#endif

#endif // VIDEO_BACKEND_VULKAN

#endif // GUARD_PLATFORM_VK_PPU_H