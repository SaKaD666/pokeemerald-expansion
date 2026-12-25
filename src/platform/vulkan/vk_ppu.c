#ifdef VIDEO_BACKEND_VULKAN

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "global.h"
#include "decompress.h"
#include "field_camera.h"
#include "fieldmap.h"
#include "main.h"
#include "overworld.h"
#include "palette.h"
#include "platform/dma.h"
#include "platform/video.h"
#include "platform/vk_ppu.h"
#include "gba_render.comp.spv.h"

_Static_assert(sizeof(struct PpuViewport) == 32, "PpuViewport must match GLSL push_constant layout");
_Static_assert(sizeof(struct PpuScanlineState) == 144, "PpuScanlineState must match GLSL std430 layout");
_Static_assert(sizeof(struct VkPpuExtSecHeader) == 3024, "VkPpuExtSecHeader must match GLSL std430 layout");
_Static_assert(sizeof(struct VkPpuOamExt) == 8, "VkPpuOamExt must match GLSL std430 layout");

extern IntrFunc gIntrTable[];

struct VkPpuMappedBuf
{
    VkBuffer       buffer;
    VkDeviceMemory memory;
    void          *mapping;
};

struct VkPpuState
{
    bool                  initialized;
    VkDescriptorSetLayout descLayout;
    VkPipelineLayout      pipelineLayout;
    VkPipeline            pipeline;
    VkPipeline            pipelineFast;
    VkPipeline            pipelineFastNoBlend;
    VkDescriptorPool      descPool;
    VkDescriptorSet       descSets[VK_PPU_FRAMES_IN_FLIGHT];
    struct VkPpuMappedBuf vramBuf[VK_PPU_FRAMES_IN_FLIGHT];
    struct VkPpuMappedBuf plttBuf[VK_PPU_FRAMES_IN_FLIGHT];
    struct VkPpuMappedBuf oamBuf[VK_PPU_FRAMES_IN_FLIGHT];
    struct VkPpuMappedBuf scanlineBuf[VK_PPU_FRAMES_IN_FLIGHT];
    struct VkPpuMappedBuf extTilemapBuf[VK_PPU_FRAMES_IN_FLIGHT];
    struct VkPpuMappedBuf extSecBuf[VK_PPU_FRAMES_IN_FLIGHT];
    struct VkPpuMappedBuf oamExtBuf[VK_PPU_FRAMES_IN_FLIGHT];
};

struct VkPpuExtSecSlot
{
    const struct Tileset *tileset;
    uint32_t              numPrimaryTiles;
    uint32_t              numPrimaryPals;
    uint32_t              lastUsedFrame;
    bool                  valid;
};

static struct VkPpuState        sPpu;
#ifdef VK_PERF_LOG
static uint32_t sPerfVramMemIdx = 0;
static uint32_t sPerfVramMemFlags = 0;
static bool     sPerfVramMemCaptured = false;
static uint32_t sPerfLastFastPath = 0;
static uint32_t sPerfLastNoBlend = 0;
#endif
static struct PpuScanlineState  sScanlineSnapshot[VK_PPU_GBA_HEIGHT];
static uint16_t                 sExtTilemapSnapshot[VK_PPU_EXT_MAP_LAYERS * VK_PPU_EXT_MAP_W * VK_PPU_EXT_MAP_H];
static struct VkPpuExtSecSlot   sExtSecCache[VK_PPU_EXT_SEC_MAX_SLOTS];
static uint8_t                  sExtSecTiles[VK_PPU_EXT_SEC_MAX_SLOTS][VK_PPU_EXT_SEC_TILE_BYTES];
static struct VkPpuExtSecHeader sExtSecHeader;
static uint32_t                 sExtSecTilesDirtyMask[VK_PPU_FRAMES_IN_FLIGHT];
static bool                     sExtTilemapDirty[VK_PPU_FRAMES_IN_FLIGHT];
static bool                     sCachedHasExtSec = false;
static uint32_t                 sCachedExtSecSlotMask = 0u;
static uint32_t                 sExtSecFrameCounter = 0;
static struct VkPpuOamExt       sOamExtStaging[128];
static struct VkPpuOamExt       sOamExtActive[128];
_Static_assert(sizeof(sOamExtActive) == VK_PPU_OAM_EXT_BYTES, "sOamExtActive size mismatch");
static s32                      sActiveW = VK_PPU_GBA_WIDTH;
static s32                      sActiveH = VK_PPU_GBA_HEIGHT;
static s32                      sActiveSafeOffX = 0;
static s32                      sActiveSafeOffY = 0;

void Video_GetActiveViewport(s32 *outW, s32 *outH, s32 *outSafeOffX, s32 *outSafeOffY)
{
    if (outW != NULL) *outW = sActiveW;
    if (outH != NULL) *outH = sActiveH;
    if (outSafeOffX != NULL) *outSafeOffX = sActiveSafeOffX;
    if (outSafeOffY != NULL) *outSafeOffY = sActiveSafeOffY;
}

void VkPpu_OamExtBeginBuild(void)
{
    memset(sOamExtStaging, 0, sizeof(sOamExtStaging));
}

void VkPpu_OamExtSetEntry(uint32_t oamIndex, int32_t x, int32_t y, uint32_t flags)
{
    if (oamIndex >= 128u)
        return;
    if (x < -32768) x = -32768;
    else if (x > 32767) x = 32767;
    if (y < -32768) y = -32768;
    else if (y > 32767) y = 32767;
    sOamExtStaging[oamIndex].x = (int16_t)x;
    sOamExtStaging[oamIndex].y = (int16_t)y;
    sOamExtStaging[oamIndex].flags = flags;
}

void VkPpu_OamExtCommit(void)
{
    memcpy(sOamExtActive, sOamExtStaging, sizeof(sOamExtActive));
}

static u8 ResolveExtSecSlot(const struct MapLayout *srcLayout, void *userData)
{
    const struct Tileset *sec;
    uint32_t i;
    uint32_t chosen = 0u;
    uint32_t oldestFrame = UINT32_MAX;
    uint32_t numPrimaryTiles;
    uint32_t numSecTiles;
    (void)userData;

    if (srcLayout == NULL || srcLayout->secondaryTileset == NULL || srcLayout->secondaryTileset->tiles == NULL)
        return 0;

    sec = srcLayout->secondaryTileset;
    for (i = 0; i < VK_PPU_EXT_SEC_MAX_SLOTS; i++)
    {
        if (sExtSecCache[i].valid && sExtSecCache[i].tileset == sec)
        {
            sExtSecCache[i].lastUsedFrame = sExtSecFrameCounter;
            if (userData != NULL)
                *(bool *)userData = true;
            return (u8)(i + 1u);
        }
    }

    for (i = 0; i < VK_PPU_EXT_SEC_MAX_SLOTS; i++)
    {
        if (!sExtSecCache[i].valid)
        {
            chosen = i;
            break;
        }
        if (sExtSecCache[i].lastUsedFrame < oldestFrame)
        {
            oldestFrame = sExtSecCache[i].lastUsedFrame;
            chosen = i;
        }
    }

    numPrimaryTiles = GetNumTilesInPrimary(srcLayout);
    numSecTiles = (NUM_TILES_TOTAL > numPrimaryTiles) ? (NUM_TILES_TOTAL - numPrimaryTiles) : 0u;
    if (numSecTiles > 512u)
        numSecTiles = 512u;

    memset(sExtSecTiles[chosen], 0, VK_PPU_EXT_SEC_TILE_BYTES);
    if (numSecTiles > 0u)
    {
        uint32_t copyBytes = numSecTiles * 32u;
        if (!sec->isCompressed)
        {
            memcpy(sExtSecTiles[chosen], sec->tiles, copyBytes);
        }
        else
        {
            u32 decompSize = GetDecompressedDataSize(sec->tiles);
            if (decompSize > 0u && decompSize <= VK_PPU_EXT_SEC_TILE_BYTES)
            {
                DecompressDataWithHeaderWram(sec->tiles, sExtSecTiles[chosen]);
            }
            else if (decompSize > VK_PPU_EXT_SEC_TILE_BYTES)
            {
                void *tmp = malloc(decompSize);
                if (tmp != NULL)
                {
                    DecompressDataWithHeaderWram(sec->tiles, tmp);
                    memcpy(sExtSecTiles[chosen], tmp, copyBytes);
                    free(tmp);
                }
            }
        }
    }

    sExtSecCache[chosen].tileset         = sec;
    sExtSecCache[chosen].numPrimaryTiles = numPrimaryTiles;
    sExtSecCache[chosen].numPrimaryPals  = GetNumPalsInPrimary(srcLayout);
    sExtSecCache[chosen].lastUsedFrame   = sExtSecFrameCounter;
    sExtSecCache[chosen].valid           = true;

    for (i = 0; i < VK_PPU_FRAMES_IN_FLIGHT; i++)
        sExtSecTilesDirtyMask[i] |= (1u << chosen);

    if (userData != NULL)
        *(bool *)userData = true;
    return (u8)(chosen + 1u);
}

static void SyncExtSecPalettesForActiveSlots(void)
{
    uint32_t i;
    bool naturalLight = MapHasNaturalLight(gMapHeader.mapType);
    bool doFade = gPaletteFade.active || (gPaletteFade.y > 0u);

    for (i = 0; i < VK_PPU_EXT_SEC_MAX_SLOTS; i++)
    {
        const struct VkPpuExtSecSlot *slot = &sExtSecCache[i];
        const struct Tileset *sec;
        uint16_t *dst;
        uint16_t unfaded[VK_PPU_EXT_SEC_PAL_COLORS];
        uint32_t numPrimaryPals;
        uint32_t secPalCount;
        uint32_t secPalMask = 0u;
        uint32_t p;

        if (!slot->valid || slot->lastUsedFrame != sExtSecFrameCounter)
            continue;

        sec = slot->tileset;
        numPrimaryPals = slot->numPrimaryPals;
        if (numPrimaryPals >= NUM_PALS_TOTAL || sec == NULL || sec->palettes == NULL)
        {
            sExtSecHeader.slotInfo[i] = slot->numPrimaryTiles | (numPrimaryPals << 16);
            continue;
        }

        sExtSecHeader.slotInfo[i] = slot->numPrimaryTiles | (numPrimaryPals << 16);
        secPalCount = NUM_PALS_TOTAL - numPrimaryPals;
        dst = sExtSecHeader.slotPalettes[i];

        if (sec->isSecondary == TRUE)
            memcpy(&unfaded[numPrimaryPals * 16u], sec->palettes[numPrimaryPals], secPalCount * PLTT_SIZE_4BPP);
        else
            memcpy(&unfaded[numPrimaryPals * 16u], (const u16 *)sec->palettes, secPalCount * PLTT_SIZE_4BPP);

        for (p = numPrimaryPals; p < NUM_PALS_TOTAL; p++)
            secPalMask |= (1u << p);

        if (naturalLight)
        {
            u32 swapMask = ((u32)sec->swapPalettes << numPrimaryPals) & secPalMask;
            for (p = numPrimaryPals; p < NUM_PALS_TOTAL; p++)
            {
                if (swapMask & (1u << p))
                {
                    AvgPaletteWeighted(
                        &((u16 *)sec->palettes)[p * 16u],
                        &((u16 *)sec->palettes)[((p + 9u) % 16u) * 16u],
                        &unfaded[p * 16u],
                        gTimeBlend.altWeight);
                }
            }
            TimeMixPalettes(secPalMask, unfaded, dst,
                            &gTimeBlend.startBlend, &gTimeBlend.endBlend, gTimeBlend.weight);
        }
        else
        {
            memcpy(&dst[numPrimaryPals * 16u], &unfaded[numPrimaryPals * 16u], secPalCount * PLTT_SIZE_4BPP);
        }

        if (doFade)
            BlendPalettesFine(secPalMask, dst, dst, gPaletteFade.y, gPaletteFade.blendColor);
    }
}

static inline int32_t SignExtend28(uint32_t val)
{
    return (val & 0x08000000u)
        ? (int32_t)(val | 0xF0000000u)
        : (int32_t)(val & 0x0FFFFFFFu);
}

static bool FindMemoryType(VkPhysicalDevice physicalDevice, uint32_t typeBits,
                           VkMemoryPropertyFlags required, uint32_t *outIndex)
{
    VkPhysicalDeviceMemoryProperties props;
    vkGetPhysicalDeviceMemoryProperties(physicalDevice, &props);
    for (uint32_t i = 0; i < props.memoryTypeCount; i++)
    {
        if ((typeBits & (1u << i)) != 0
            && (props.memoryTypes[i].propertyFlags & required) == required)
        {
            *outIndex = i;
            return true;
        }
    }
    return false;
}

static bool CreateMappedStorageBuffer(VkPhysicalDevice physicalDevice, VkDevice device,
                                      VkDeviceSize size, struct VkPpuMappedBuf *out)
{
    VkBufferCreateInfo bufInfo = {
        .sType       = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size        = size,
        .usage       = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    if (vkCreateBuffer(device, &bufInfo, NULL, &out->buffer) != VK_SUCCESS)
        return false;

    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(device, out->buffer, &req);

    uint32_t memIdx = 0;
    const VkMemoryPropertyFlags fastFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT
                                          | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                                          | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    const VkMemoryPropertyFlags hostFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                                          | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    if (!FindMemoryType(physicalDevice, req.memoryTypeBits, fastFlags, &memIdx)
        && !FindMemoryType(physicalDevice, req.memoryTypeBits, hostFlags, &memIdx))
        return false;
#ifdef VK_PERF_LOG
    if (!sPerfVramMemCaptured)
    {
        VkPhysicalDeviceMemoryProperties mp;
        vkGetPhysicalDeviceMemoryProperties(physicalDevice, &mp);
        sPerfVramMemIdx = memIdx;
        sPerfVramMemFlags = (memIdx < mp.memoryTypeCount) ? (uint32_t)mp.memoryTypes[memIdx].propertyFlags : 0u;
        sPerfVramMemCaptured = true;
    }
#endif

    VkMemoryAllocateInfo allocInfo = {
        .sType           = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize  = req.size,
        .memoryTypeIndex = memIdx,
    };
    if (vkAllocateMemory(device, &allocInfo, NULL, &out->memory) != VK_SUCCESS
        || vkBindBufferMemory(device, out->buffer, out->memory, 0) != VK_SUCCESS
        || vkMapMemory(device, out->memory, 0, VK_WHOLE_SIZE, 0, &out->mapping) != VK_SUCCESS)
        return false;

    return true;
}

static void DestroyMappedStorageBuffer(VkDevice device, struct VkPpuMappedBuf *buf)
{
    if (device == VK_NULL_HANDLE)
        return;
    if (buf->mapping != NULL && buf->memory != VK_NULL_HANDLE)
    {
        vkUnmapMemory(device, buf->memory);
        buf->mapping = NULL;
    }
    if (buf->buffer != VK_NULL_HANDLE)
    {
        vkDestroyBuffer(device, buf->buffer, NULL);
        buf->buffer = VK_NULL_HANDLE;
    }
    if (buf->memory != VK_NULL_HANDLE)
    {
        vkFreeMemory(device, buf->memory, NULL);
        buf->memory = VK_NULL_HANDLE;
    }
}

bool VkPpu_Init(VkPhysicalDevice physicalDevice, VkDevice device,
                const VkImageView outStorageViews[VK_PPU_FRAMES_IN_FLIGHT])
{
    memset(&sPpu, 0, sizeof(sPpu));
    memset(sExtSecCache, 0, sizeof(sExtSecCache));
    memset(&sExtSecHeader, 0, sizeof(sExtSecHeader));
    for (uint32_t i = 0; i < VK_PPU_FRAMES_IN_FLIGHT; i++)
    {
        sExtSecTilesDirtyMask[i] = 0xFu;
        sExtTilemapDirty[i] = true;
    }
    sCachedHasExtSec = false;
    sCachedExtSecSlotMask = 0u;
    sExtSecFrameCounter = 0;
    FieldCamera_InvalidateExtendedCache();

    for (uint32_t i = 0; i < VK_PPU_FRAMES_IN_FLIGHT; i++)
    {
        if (!CreateMappedStorageBuffer(physicalDevice, device, VRAM_SIZE, &sPpu.vramBuf[i])
            || !CreateMappedStorageBuffer(physicalDevice, device, PLTT_SIZE, &sPpu.plttBuf[i])
            || !CreateMappedStorageBuffer(physicalDevice, device, OAM_SIZE, &sPpu.oamBuf[i])
            || !CreateMappedStorageBuffer(physicalDevice, device, sizeof(sScanlineSnapshot), &sPpu.scanlineBuf[i])
            || !CreateMappedStorageBuffer(physicalDevice, device, VK_PPU_EXT_MAP_BYTES, &sPpu.extTilemapBuf[i])
            || !CreateMappedStorageBuffer(physicalDevice, device, VK_PPU_EXT_SEC_TOTAL_BYTES, &sPpu.extSecBuf[i])
            || !CreateMappedStorageBuffer(physicalDevice, device, VK_PPU_OAM_EXT_BYTES, &sPpu.oamExtBuf[i]))
        {
            fprintf(stderr, "VkPpu: failed to allocate SSBOs for frame %u\n", i);
            VkPpu_Shutdown(device);
            return false;
        }
    }

    VkDescriptorSetLayoutBinding bindings[8] = {
        { .binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT },
        { .binding = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT },
        { .binding = 2, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT },
        { .binding = 3, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT },
        { .binding = 4, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,  .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT },
        { .binding = 5, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT },
        { .binding = 6, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT },
        { .binding = 7, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT },
    };
    VkDescriptorSetLayoutCreateInfo dslInfo = {
        .sType        = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 8,
        .pBindings    = bindings,
    };
    if (vkCreateDescriptorSetLayout(device, &dslInfo, NULL, &sPpu.descLayout) != VK_SUCCESS)
    {
        fprintf(stderr, "VkPpu: vkCreateDescriptorSetLayout failed\n");
        VkPpu_Shutdown(device);
        return false;
    }

    VkPushConstantRange pushRange = {
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        .offset     = 0,
        .size       = sizeof(struct PpuViewport),
    };
    VkPipelineLayoutCreateInfo plInfo = {
        .sType                  = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount         = 1,
        .pSetLayouts            = &sPpu.descLayout,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges    = &pushRange,
    };
    if (vkCreatePipelineLayout(device, &plInfo, NULL, &sPpu.pipelineLayout) != VK_SUCCESS)
    {
        fprintf(stderr, "VkPpu: vkCreatePipelineLayout failed\n");
        VkPpu_Shutdown(device);
        return false;
    }

    VkShaderModuleCreateInfo smInfo = {
        .sType    = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof(gba_render_comp_spv),
        .pCode    = gba_render_comp_spv,
    };
    VkShaderModule shaderModule = VK_NULL_HANDLE;
    if (vkCreateShaderModule(device, &smInfo, NULL, &shaderModule) != VK_SUCCESS)
    {
        fprintf(stderr, "VkPpu: vkCreateShaderModule failed\n");
        VkPpu_Shutdown(device);
        return false;
    }

    uint32_t specFast[2]        = { 1u, 0u };
    uint32_t specFastNoBlend[2] = { 1u, 1u };
    VkSpecializationMapEntry specEntries[2] = {
        { .constantID = 0, .offset = 0,                .size = sizeof(uint32_t) },
        { .constantID = 1, .offset = sizeof(uint32_t), .size = sizeof(uint32_t) },
    };
    VkSpecializationInfo specInfoFast = {
        .mapEntryCount = 2,
        .pMapEntries   = specEntries,
        .dataSize      = sizeof(specFast),
        .pData         = specFast,
    };
    VkSpecializationInfo specInfoFastNoBlend = {
        .mapEntryCount = 2,
        .pMapEntries   = specEntries,
        .dataSize      = sizeof(specFastNoBlend),
        .pData         = specFastNoBlend,
    };
    VkComputePipelineCreateInfo pipeInfos[3] = {
        {
            .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
            .stage = {
                .sType  = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .stage  = VK_SHADER_STAGE_COMPUTE_BIT,
                .module = shaderModule,
                .pName  = "main",
            },
            .layout = sPpu.pipelineLayout,
        },
        {
            .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
            .stage = {
                .sType               = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .stage               = VK_SHADER_STAGE_COMPUTE_BIT,
                .module              = shaderModule,
                .pName               = "main",
                .pSpecializationInfo = &specInfoFast,
            },
            .layout = sPpu.pipelineLayout,
        },
        {
            .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
            .stage = {
                .sType               = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .stage               = VK_SHADER_STAGE_COMPUTE_BIT,
                .module              = shaderModule,
                .pName               = "main",
                .pSpecializationInfo = &specInfoFastNoBlend,
            },
            .layout = sPpu.pipelineLayout,
        },
    };
    VkPipeline pipelinesOut[3] = { VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE };
    VkResult pipeRes = vkCreateComputePipelines(device, VK_NULL_HANDLE, 3, pipeInfos, NULL, pipelinesOut);
    sPpu.pipeline            = pipelinesOut[0];
    sPpu.pipelineFast        = pipelinesOut[1];
    sPpu.pipelineFastNoBlend = pipelinesOut[2];
    vkDestroyShaderModule(device, shaderModule, NULL);
    if (pipeRes != VK_SUCCESS)
    {
        fprintf(stderr, "VkPpu: vkCreateComputePipelines failed (%d)\n", pipeRes);
        VkPpu_Shutdown(device);
        return false;
    }

    VkDescriptorPoolSize poolSizes[2] = {
        { .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 7 * VK_PPU_FRAMES_IN_FLIGHT },
        { .type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,  .descriptorCount = VK_PPU_FRAMES_IN_FLIGHT },
    };
    VkDescriptorPoolCreateInfo poolInfo = {
        .sType         = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets       = VK_PPU_FRAMES_IN_FLIGHT,
        .poolSizeCount = 2,
        .pPoolSizes    = poolSizes,
    };
    if (vkCreateDescriptorPool(device, &poolInfo, NULL, &sPpu.descPool) != VK_SUCCESS)
    {
        fprintf(stderr, "VkPpu: vkCreateDescriptorPool failed\n");
        VkPpu_Shutdown(device);
        return false;
    }

    VkDescriptorSetLayout setLayouts[VK_PPU_FRAMES_IN_FLIGHT];
    for (uint32_t i = 0; i < VK_PPU_FRAMES_IN_FLIGHT; i++)
        setLayouts[i] = sPpu.descLayout;

    VkDescriptorSetAllocateInfo allocInfo = {
        .sType              = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool     = sPpu.descPool,
        .descriptorSetCount = VK_PPU_FRAMES_IN_FLIGHT,
        .pSetLayouts        = setLayouts,
    };
    if (vkAllocateDescriptorSets(device, &allocInfo, sPpu.descSets) != VK_SUCCESS)
    {
        fprintf(stderr, "VkPpu: vkAllocateDescriptorSets failed\n");
        VkPpu_Shutdown(device);
        return false;
    }

    for (uint32_t i = 0; i < VK_PPU_FRAMES_IN_FLIGHT; i++)
    {
        VkDescriptorImageInfo imgInfo = {
            .imageView   = outStorageViews[i],
            .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
        };
        VkDescriptorBufferInfo bufInfos[7] = {
            { .buffer = sPpu.vramBuf[i].buffer,       .offset = 0, .range = VRAM_SIZE },
            { .buffer = sPpu.plttBuf[i].buffer,       .offset = 0, .range = PLTT_SIZE },
            { .buffer = sPpu.oamBuf[i].buffer,        .offset = 0, .range = OAM_SIZE },
            { .buffer = sPpu.scanlineBuf[i].buffer,   .offset = 0, .range = sizeof(sScanlineSnapshot) },
            { .buffer = sPpu.extTilemapBuf[i].buffer, .offset = 0, .range = VK_PPU_EXT_MAP_BYTES },
            { .buffer = sPpu.extSecBuf[i].buffer,     .offset = 0, .range = VK_PPU_EXT_SEC_TOTAL_BYTES },
            { .buffer = sPpu.oamExtBuf[i].buffer,     .offset = 0, .range = VK_PPU_OAM_EXT_BYTES },
        };
        VkWriteDescriptorSet writes[8] = {
            { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = sPpu.descSets[i], .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bufInfos[0] },
            { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = sPpu.descSets[i], .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bufInfos[1] },
            { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = sPpu.descSets[i], .dstBinding = 2, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bufInfos[2] },
            { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = sPpu.descSets[i], .dstBinding = 3, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bufInfos[3] },
            { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = sPpu.descSets[i], .dstBinding = 4, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,  .pImageInfo  = &imgInfo },
            { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = sPpu.descSets[i], .dstBinding = 5, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bufInfos[4] },
            { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = sPpu.descSets[i], .dstBinding = 6, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bufInfos[5] },
            { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = sPpu.descSets[i], .dstBinding = 7, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bufInfos[6] },
        };
        vkUpdateDescriptorSets(device, 8, writes, 0, NULL);
    }

    sPpu.initialized = true;
    return true;
}

void VkPpu_Shutdown(VkDevice device)
{
    if (device != VK_NULL_HANDLE)
    {
        for (uint32_t i = 0; i < VK_PPU_FRAMES_IN_FLIGHT; i++)
        {
            DestroyMappedStorageBuffer(device, &sPpu.vramBuf[i]);
            DestroyMappedStorageBuffer(device, &sPpu.plttBuf[i]);
            DestroyMappedStorageBuffer(device, &sPpu.oamBuf[i]);
            DestroyMappedStorageBuffer(device, &sPpu.scanlineBuf[i]);
            DestroyMappedStorageBuffer(device, &sPpu.extTilemapBuf[i]);
            DestroyMappedStorageBuffer(device, &sPpu.extSecBuf[i]);
            DestroyMappedStorageBuffer(device, &sPpu.oamExtBuf[i]);
        }
        if (sPpu.descPool != VK_NULL_HANDLE)
            vkDestroyDescriptorPool(device, sPpu.descPool, NULL);
        if (sPpu.pipelineFastNoBlend != VK_NULL_HANDLE)
            vkDestroyPipeline(device, sPpu.pipelineFastNoBlend, NULL);
        if (sPpu.pipelineFast != VK_NULL_HANDLE)
            vkDestroyPipeline(device, sPpu.pipelineFast, NULL);
        if (sPpu.pipeline != VK_NULL_HANDLE)
            vkDestroyPipeline(device, sPpu.pipeline, NULL);
        if (sPpu.pipelineLayout != VK_NULL_HANDLE)
            vkDestroyPipelineLayout(device, sPpu.pipelineLayout, NULL);
        if (sPpu.descLayout != VK_NULL_HANDLE)
            vkDestroyDescriptorSetLayout(device, sPpu.descLayout, NULL);
    }
    memset(&sPpu, 0, sizeof(sPpu));
}

static void CaptureScanlineState(struct PpuScanlineState *out,
                                 int32_t bg2RefX, int32_t bg2RefY,
                                 int32_t bg3RefX, int32_t bg3RefY)
{
    out->dispcnt   = REG_DISPCNT;
    out->bgcnt[0]  = REG_BG0CNT;
    out->bgcnt[1]  = REG_BG1CNT;
    out->bgcnt[2]  = REG_BG2CNT;
    out->bgcnt[3]  = REG_BG3CNT;
    out->bghofs[0] = REG_BG0HOFS;
    out->bghofs[1] = REG_BG1HOFS;
    out->bghofs[2] = REG_BG2HOFS;
    out->bghofs[3] = REG_BG3HOFS;
    out->bgvofs[0] = REG_BG0VOFS;
    out->bgvofs[1] = REG_BG1VOFS;
    out->bgvofs[2] = REG_BG2VOFS;
    out->bgvofs[3] = REG_BG3VOFS;
    out->bg2RefX   = bg2RefX;
    out->bg2RefY   = bg2RefY;
    out->bg2pa     = (int16_t)REG_BG2PA;
    out->bg2pb     = (int16_t)REG_BG2PB;
    out->bg2pc     = (int16_t)REG_BG2PC;
    out->bg2pd     = (int16_t)REG_BG2PD;
    out->bg3RefX   = bg3RefX;
    out->bg3RefY   = bg3RefY;
    out->bg3pa     = (int16_t)REG_BG3PA;
    out->bg3pb     = (int16_t)REG_BG3PB;
    out->bg3pc     = (int16_t)REG_BG3PC;
    out->bg3pd     = (int16_t)REG_BG3PD;
    out->win0h     = REG_WIN0H;
    out->win0v     = REG_WIN0V;
    out->win1h     = REG_WIN1H;
    out->win1v     = REG_WIN1V;
    out->winin     = REG_WININ;
    out->winout    = REG_WINOUT;
    out->bldcnt    = REG_BLDCNT;
    out->bldalpha  = REG_BLDALPHA;
    out->bldy      = REG_BLDY;
    out->mosaic    = REG_MOSAIC;
    out->backdropColor = (*(const uint16_t *)(uintptr_t)PLTT) & 0x7FFFu;
}

bool VkPpu_IsOverworldExtendedEligible(void)
{
    uint32_t dispcnt = REG_DISPCNT;
    return gMain.callback2 == CB2_Overworld
        && (dispcnt & 7u) == 0u
        && (dispcnt & DISPCNT_FORCED_BLANK) == 0u;
}

void VkPpu_CaptureFrame(struct PpuViewport *outViewport,
                        uint32_t targetW, uint32_t targetH,
                        bool allowExtended)
{
    uint32_t lastBg2X = REG_BG2X;
    uint32_t lastBg2Y = REG_BG2Y;
    uint32_t lastBg3X = REG_BG3X;
    uint32_t lastBg3Y = REG_BG3Y;
    int32_t  bg2RefX  = SignExtend28(lastBg2X);
    int32_t  bg2RefY  = SignExtend28(lastBg2Y);
    int32_t  bg3RefX  = SignExtend28(lastBg3X);
    int32_t  bg3RefY  = SignExtend28(lastBg3Y);

    extern const IntrFunc gIntrTableTemplate[];
    bool vcountSafe = ((REG_DISPSTAT & DISPSTAT_VCOUNT_INTR) == 0u)
                   || (gIntrTable[0] == NULL)
                   || (gIntrTable[0] == gIntrTableTemplate[0] && gMain.vcountCallback == NULL);
    bool fastPath = ((REG_DISPSTAT & DISPSTAT_HBLANK_INTR) == 0u)
                 && vcountSafe
                 && !Dma_HasActiveHBlank()
                 && ((REG_DISPCNT & 7u) == 0u);
    uint32_t capturedScanlines;

    if (fastPath)
    {
        REG_VCOUNT = 0;
        CaptureScanlineState(&sScanlineSnapshot[0], bg2RefX, bg2RefY, bg3RefX, bg3RefY);
        if ((REG_DISPSTAT & DISPSTAT_VCOUNT_INTR) && gIntrTable[0] != NULL)
        {
            REG_VCOUNT = (u16)((REG_DISPSTAT >> 8) & 0xFFu);
            REG_DISPSTAT |= INTR_FLAG_VCOUNT;
            gIntrTable[0]();
        }
        REG_VCOUNT = VK_PPU_GBA_HEIGHT - 1;
        REG_DISPSTAT &= (u16)~(INTR_FLAG_HBLANK | INTR_FLAG_VCOUNT);
        capturedScanlines = 1u;
    }
    else
    {
        for (uint32_t y = 0; y < VK_PPU_GBA_HEIGHT; y++)
        {
            REG_VCOUNT = (u16)y;
            if ((REG_DISPSTAT & DISPSTAT_VCOUNT_INTR)
                && ((REG_DISPSTAT >> 8) & 0xFFu) == y)
            {
                REG_DISPSTAT |= INTR_FLAG_VCOUNT;
                if (gIntrTable[0] != NULL)
                    gIntrTable[0]();
            }

            if (REG_BG2X != lastBg2X) { lastBg2X = REG_BG2X; bg2RefX = SignExtend28(lastBg2X); }
            if (REG_BG2Y != lastBg2Y) { lastBg2Y = REG_BG2Y; bg2RefY = SignExtend28(lastBg2Y); }
            if (REG_BG3X != lastBg3X) { lastBg3X = REG_BG3X; bg3RefX = SignExtend28(lastBg3X); }
            if (REG_BG3Y != lastBg3Y) { lastBg3Y = REG_BG3Y; bg3RefY = SignExtend28(lastBg3Y); }

            CaptureScanlineState(&sScanlineSnapshot[y], bg2RefX, bg2RefY, bg3RefX, bg3RefY);

            bg2RefX += (int16_t)REG_BG2PB;
            bg2RefY += (int16_t)REG_BG2PD;
            bg3RefX += (int16_t)REG_BG3PB;
            bg3RefY += (int16_t)REG_BG3PD;

            REG_DISPSTAT |= INTR_FLAG_HBLANK;
            RunDMAs(DMA_HBLANK);
            if ((REG_DISPSTAT & DISPSTAT_HBLANK_INTR) && gIntrTable[3] != NULL)
                gIntrTable[3]();
            REG_DISPSTAT &= (u16)~(INTR_FLAG_HBLANK | INTR_FLAG_VCOUNT);
        }
        capturedScanlines = VK_PPU_GBA_HEIGHT;
    }

    if (outViewport != NULL)
    {
        uint32_t dispcnt0 = sScanlineSnapshot[0].dispcnt;
        bool eligible = gMain.callback2 == CB2_Overworld
            && (dispcnt0 & 7u) == 0u
            && (dispcnt0 & DISPCNT_FORCED_BLANK) == 0u;
        bool useExt = allowExtended
            && (targetW > VK_PPU_GBA_WIDTH || targetH > VK_PPU_GBA_HEIGHT)
            && eligible;

        if (useExt)
        {
            if (targetW < VK_PPU_GBA_WIDTH)
                targetW = VK_PPU_GBA_WIDTH;
            else if (targetW > 512u)
                targetW = 512u;
            if (targetH < VK_PPU_GBA_HEIGHT)
                targetH = VK_PPU_GBA_HEIGHT;
            else if (targetH > VK_PPU_MAX_SCANLINES)
                targetH = VK_PPU_MAX_SCANLINES;
            targetW &= ~1u;
            targetH &= ~1u;

            outViewport->outW            = targetW;
            outViewport->outH            = targetH;
            outViewport->safeOffsetX     = (int32_t)((targetW - VK_PPU_GBA_WIDTH) / 2u);
            outViewport->safeOffsetY     = (int32_t)((targetH - VK_PPU_GBA_HEIGHT) / 2u);
            outViewport->scanlineCount   = capturedScanlines;
            outViewport->extendedMask    = 0u;
            outViewport->flags           = VK_PPU_FLAG_EXTENDED_VIEW | VK_PPU_FLAG_CLIP_BG0_SAFE;
            outViewport->extOriginPacked = 0u;
            sActiveW        = (s32)targetW;
            sActiveH        = (s32)targetH;
            sActiveSafeOffX = outViewport->safeOffsetX;
            sActiveSafeOffY = outViewport->safeOffsetY;

            static const uint32_t kOverworldMapBase[4] = { 31u, 29u, 28u, 30u };
            uint32_t bgExtMask = 0u;
            for (uint32_t bg = 1u; bg <= 3u; bg++)
            {
                uint32_t cnt = sScanlineSnapshot[0].bgcnt[bg];
                uint32_t charBase = (cnt >> 2) & 3u;
                uint32_t is8bpp   = (cnt >> 7) & 1u;
                uint32_t mapBase  = (cnt >> 8) & 0x1Fu;
                uint32_t sizeMode = (cnt >> 14) & 3u;
                if (charBase == 0u && is8bpp == 0u && sizeMode == 0u && mapBase == kOverworldMapBase[bg])
                    bgExtMask |= (1u << bg);
            }

            if (bgExtMask != 0u)
            {
                const uint32_t stride = VK_PPU_EXT_MAP_W * VK_PPU_EXT_MAP_H;
                u8 tileOffX = 0;
                u8 tileOffY = 0;
                bool hasExtSec = false;
                bool8 rebuilt = FALSE;
                sExtSecFrameCounter++;
                if (FieldCamera_FillExtendedTilemaps(
                        sExtTilemapSnapshot,
                        sExtTilemapSnapshot + stride,
                        sExtTilemapSnapshot + 2u * stride,
                        sExtSecHeader.metaSlots,
                        VK_PPU_EXT_MAP_W, VK_PPU_EXT_MAP_H,
                        VK_PPU_EXT_MAP_ORIGIN_META_X, VK_PPU_EXT_MAP_ORIGIN_META_Y,
                        &tileOffX, &tileOffY,
                        ResolveExtSecSlot, &hasExtSec,
                        &rebuilt))
                {
                    if (rebuilt)
                    {
                        uint32_t activeMask = 0u;
                        for (uint32_t i = 0; i < VK_PPU_FRAMES_IN_FLIGHT; i++)
                            sExtTilemapDirty[i] = true;
                        for (uint32_t i = 0; i < VK_PPU_EXT_SEC_MAX_SLOTS; i++)
                        {
                            if (sExtSecCache[i].valid && sExtSecCache[i].lastUsedFrame == sExtSecFrameCounter)
                                activeMask |= (1u << i);
                        }
                        sCachedHasExtSec = hasExtSec;
                        sCachedExtSecSlotMask = activeMask;
                    }
                    else
                    {
                        hasExtSec = sCachedHasExtSec;
                        if (hasExtSec)
                        {
                            for (uint32_t i = 0; i < VK_PPU_EXT_SEC_MAX_SLOTS; i++)
                            {
                                if (sCachedExtSecSlotMask & (1u << i))
                                    sExtSecCache[i].lastUsedFrame = sExtSecFrameCounter;
                            }
                        }
                    }

                    if (hasExtSec)
                    {
                        SyncExtSecPalettesForActiveSlots();
                        outViewport->flags |= VK_PPU_FLAG_HAS_EXT_SEC;
                    }
                    outViewport->extendedMask    = bgExtMask;
                    outViewport->extOriginPacked = ((uint32_t)(tileOffX * 8u) & 0xFFu)
                                                 | (((uint32_t)(tileOffY * 8u) & 0xFFu) << 8);
                }
            }
        }
        else
        {
            outViewport->outW            = VK_PPU_GBA_WIDTH;
            outViewport->outH            = VK_PPU_GBA_HEIGHT;
            outViewport->safeOffsetX     = 0;
            outViewport->safeOffsetY     = 0;
            outViewport->scanlineCount   = capturedScanlines;
            outViewport->extendedMask    = 0u;
            outViewport->flags           = 0u;
            outViewport->extOriginPacked = 0u;
            sActiveW        = VK_PPU_GBA_WIDTH;
            sActiveH        = VK_PPU_GBA_HEIGHT;
            sActiveSafeOffX = 0;
            sActiveSafeOffY = 0;
        }
    }
}

void VkPpu_UploadAndRecord(VkCommandBuffer cmd, uint32_t frameIdx,
                           const struct PpuViewport *viewport)
{
    if (!sPpu.initialized || viewport == NULL)
        return;

    uint32_t slot = frameIdx % VK_PPU_FRAMES_IN_FLIGHT;
    uint32_t scanlineCount = viewport->scanlineCount;
    if (scanlineCount > VK_PPU_GBA_HEIGHT)
        scanlineCount = VK_PPU_GBA_HEIGHT;

    // Write-only sequential copies into persistently mapped SSBOs (WC-friendly on Switch)
    memcpy(sPpu.vramBuf[slot].mapping,   (const void *)(uintptr_t)VRAM, VRAM_SIZE);
    memcpy(sPpu.plttBuf[slot].mapping,   (const void *)(uintptr_t)PLTT, PLTT_SIZE);
    memcpy(sPpu.oamBuf[slot].mapping,    (const void *)(uintptr_t)OAM,  OAM_SIZE);
    memcpy(sPpu.oamExtBuf[slot].mapping, sOamExtActive, VK_PPU_OAM_EXT_BYTES);
    memcpy(sPpu.scanlineBuf[slot].mapping, sScanlineSnapshot,
           scanlineCount * sizeof(struct PpuScanlineState));
    if (viewport->extendedMask != 0u)
    {
        if (sExtTilemapDirty[slot])
        {
            memcpy(sPpu.extTilemapBuf[slot].mapping, sExtTilemapSnapshot, VK_PPU_EXT_MAP_BYTES);
            sExtTilemapDirty[slot] = false;
        }
        if ((viewport->flags & VK_PPU_FLAG_HAS_EXT_SEC) != 0u)
        {
            memcpy(sPpu.extSecBuf[slot].mapping, &sExtSecHeader, VK_PPU_EXT_SEC_HEADER_BYTES);
            if (sExtSecTilesDirtyMask[slot] != 0u)
            {
                uint8_t *dstTiles = (uint8_t *)sPpu.extSecBuf[slot].mapping + VK_PPU_EXT_SEC_HEADER_BYTES;
                for (uint32_t i = 0; i < VK_PPU_EXT_SEC_MAX_SLOTS; i++)
                {
                    if (sExtSecTilesDirtyMask[slot] & (1u << i))
                        memcpy(dstTiles + i * VK_PPU_EXT_SEC_TILE_BYTES, sExtSecTiles[i], VK_PPU_EXT_SEC_TILE_BYTES);
                }
                sExtSecTilesDirtyMask[slot] = 0u;
            }
        }
    }

    const struct PpuScanlineState *s0 = &sScanlineSnapshot[0];
    bool useFast = (scanlineCount == 1u)
                && ((viewport->flags & VK_PPU_FLAG_HAS_EXT_SEC) == 0u)
                && ((s0->dispcnt & 7u) == 0u)
                && ((s0->dispcnt & (1u << 15)) == 0u)
                && (s0->mosaic == 0u);
    bool useNoBlend = false;
    if (useFast
        && ((s0->dispcnt & 0xE000u) == 0u)
        && (((s0->bldcnt >> 6) & 3u) == 0u))
    {
        useNoBlend = true;
        const uint16_t *oamU16 = (const uint16_t *)(uintptr_t)OAM;
        for (uint32_t i = 0u; i < 128u; i++)
        {
            uint16_t a0 = oamU16[i * 4u];
            if (((a0 >> 10) & 3u) == 1u && ((a0 & (1u << 8)) != 0u || (a0 & (1u << 9)) == 0u))
            {
                useNoBlend = false;
                break;
            }
        }
    }
#ifdef VK_PERF_LOG
    sPerfLastFastPath = useFast ? 1u : 0u;
    sPerfLastNoBlend  = useNoBlend ? 1u : 0u;
#endif
    VkPipeline computePipe = useFast ? (useNoBlend ? sPpu.pipelineFastNoBlend : sPpu.pipelineFast) : sPpu.pipeline;
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, computePipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, sPpu.pipelineLayout,
                            0, 1, &sPpu.descSets[slot], 0, NULL);
    vkCmdPushConstants(cmd, sPpu.pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT,
                       0, sizeof(*viewport), viewport);
    vkCmdDispatch(cmd, (viewport->outW + 31u) / 32u, (viewport->outH + 7u) / 8u, 1u);
}

#ifdef VK_PERF_LOG
void VkPpu_GetPerfMemInfo(uint32_t *outMemIdx, uint32_t *outMemFlags)
{
    if (outMemIdx != NULL)
        *outMemIdx = sPerfVramMemIdx;
    if (outMemFlags != NULL)
        *outMemFlags = sPerfVramMemFlags;
}

uint32_t VkPpu_GetLastFastPath(void)
{
    return sPerfLastFastPath;
}

uint32_t VkPpu_GetLastNoBlend(void)
{
    return sPerfLastNoBlend;
}
#endif

#endif // VIDEO_BACKEND_VULKAN