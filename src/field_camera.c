#include "global.h"
#include "berry.h"
#include "bike.h"
#include "field_camera.h"
#include "field_player_avatar.h"
#include "fieldmap.h"
#include "event_object_movement.h"
#include "gpu_regs.h"
#include "menu.h"
#include "overworld.h"
#include "rotating_gate.h"
#include "sprite.h"
#include "text.h"

//EWRAM_DATA bool8 gUnusedBikeCameraAheadPanback = FALSE;   //  Old EWRAM variable that was never set to anything other than false

struct FieldCameraOffset
{
    u8 xPixelOffset;
    u8 yPixelOffset;
    u8 xTileOffset;
    u8 yTileOffset;
    bool8 copyBGToVRAM;
};

static void RedrawMapSliceNorth(struct FieldCameraOffset *, const struct MapLayout *);
static void RedrawMapSliceSouth(struct FieldCameraOffset *, const struct MapLayout *);
static void RedrawMapSliceEast(struct FieldCameraOffset *, const struct MapLayout *);
static void RedrawMapSliceWest(struct FieldCameraOffset *, const struct MapLayout *);
static s32 MapPosToBgTilemapOffset(struct FieldCameraOffset *, s32, s32);
static void DrawWholeMapViewInternal(int, int, const struct MapLayout *);
static void DrawMetatileAt(const struct MapLayout *, u16, int, int);
static void DrawMetatile(s32, const u16 *, u16);
static void CameraPanningCB_PanAhead(void);

static struct FieldCameraOffset sFieldCameraOffset;
static s16 sHorizontalCameraPan;
static s16 sVerticalCameraPan;
static bool8 sBikeCameraPanFlag;
static void (*sFieldCameraPanningCallback)(void);

COMMON_DATA struct CameraObject gFieldCamera = {0};
COMMON_DATA u16 gTotalCameraPixelOffsetY = 0;
COMMON_DATA u16 gTotalCameraPixelOffsetX = 0;

static void ResetCameraOffset(struct FieldCameraOffset *cameraOffset)
{
    cameraOffset->xTileOffset = 0;
    cameraOffset->yTileOffset = 0;
    cameraOffset->xPixelOffset = 0;
    cameraOffset->yPixelOffset = 0;
    cameraOffset->copyBGToVRAM = TRUE;
}

static void AddCameraTileOffset(struct FieldCameraOffset *cameraOffset, u32 xOffset, u32 yOffset)
{
    cameraOffset->xTileOffset += xOffset;
    cameraOffset->xTileOffset %= 32;
    cameraOffset->yTileOffset += yOffset;
    cameraOffset->yTileOffset %= 32;
}

static void AddCameraPixelOffset(struct FieldCameraOffset *cameraOffset, u32 xOffset, u32 yOffset)
{
    cameraOffset->xPixelOffset += xOffset;
    cameraOffset->yPixelOffset += yOffset;
}

#ifdef PORTABLE
#define EXT_DOOR_OVERRIDE_MAX 16

struct ExtDoorOverride
{
    bool8 active;
    s16 x;
    s16 y;
    const struct MapLayout *mapLayout;
    u16 tiles[8];
};

static struct ExtDoorOverride sExtDoorOverrides[EXT_DOOR_OVERRIDE_MAX];
static u32 sExtDoorOverrideRevision = 1;

struct ExtTilemapCacheKey
{
    bool8 valid;
    const struct MapLayout *mapLayout;
    const u16 *backupMapPtr;
    s32 backupMapW;
    s32 backupMapH;
    s16 camMetaX;
    s16 camMetaY;
    u8 tileOffX;
    u8 tileOffY;
    u32 mapRevision;
    u32 doorRevision;
    u32 widthTiles;
    u32 heightTiles;
    s32 originOffsetMetaX;
    s32 originOffsetMetaY;
    u16 *outBg1;
    u16 *outBg2;
    u16 *outBg3;
    u8 *outMetaSlots;
};

static struct ExtTilemapCacheKey sExtTilemapCacheKey;

static bool8 ExtTilemapCacheKeyEquals(const struct ExtTilemapCacheKey *a,
                                      const struct ExtTilemapCacheKey *b)
{
    return a->mapLayout == b->mapLayout
        && a->backupMapPtr == b->backupMapPtr
        && a->backupMapW == b->backupMapW
        && a->backupMapH == b->backupMapH
        && a->camMetaX == b->camMetaX
        && a->camMetaY == b->camMetaY
        && a->tileOffX == b->tileOffX
        && a->tileOffY == b->tileOffY
        && a->mapRevision == b->mapRevision
        && a->doorRevision == b->doorRevision
        && a->widthTiles == b->widthTiles
        && a->heightTiles == b->heightTiles
        && a->originOffsetMetaX == b->originOffsetMetaX
        && a->originOffsetMetaY == b->originOffsetMetaY
        && a->outBg1 == b->outBg1
        && a->outBg2 == b->outBg2
        && a->outBg3 == b->outBg3
        && a->outMetaSlots == b->outMetaSlots;
}

void FieldCamera_InvalidateExtendedCache(void)
{
    sExtTilemapCacheKey.valid = FALSE;
}

static void ClearAllExtDoorOverrides(void)
{
    bool8 changed = FALSE;
    u32 i;
    for (i = 0; i < EXT_DOOR_OVERRIDE_MAX; i++)
    {
        if (sExtDoorOverrides[i].active)
        {
            sExtDoorOverrides[i].active = FALSE;
            changed = TRUE;
        }
    }
    memset(sExtDoorOverrides, 0, sizeof(sExtDoorOverrides));
    if (changed)
        sExtDoorOverrideRevision++;
}

static void ClearExtDoorOverrideAt(int x, int y)
{
    bool8 changed = FALSE;
    u32 i;
    for (i = 0; i < EXT_DOOR_OVERRIDE_MAX; i++)
    {
        if (sExtDoorOverrides[i].active && sExtDoorOverrides[i].x == x && sExtDoorOverrides[i].y == y)
        {
            sExtDoorOverrides[i].active = FALSE;
            changed = TRUE;
        }
    }
    if (changed)
        sExtDoorOverrideRevision++;
}

static void SetExtDoorOverrideAt(int x, int y, const u16 *tiles)
{
    u32 i;
    s32 freeIdx = -1;
    const struct MapLayout *layout = gMapHeader.mapLayout;

    for (i = 0; i < EXT_DOOR_OVERRIDE_MAX; i++)
    {
        if (sExtDoorOverrides[i].active && sExtDoorOverrides[i].mapLayout != layout)
        {
            sExtDoorOverrides[i].active = FALSE;
            sExtDoorOverrideRevision++;
        }

        if (sExtDoorOverrides[i].active && sExtDoorOverrides[i].x == x && sExtDoorOverrides[i].y == y)
        {
            if (memcmp(sExtDoorOverrides[i].tiles, tiles, sizeof(sExtDoorOverrides[i].tiles)) != 0)
            {
                memcpy(sExtDoorOverrides[i].tiles, tiles, sizeof(sExtDoorOverrides[i].tiles));
                sExtDoorOverrideRevision++;
            }
            return;
        }
        if (!sExtDoorOverrides[i].active && freeIdx < 0)
            freeIdx = (s32)i;
    }

    if (freeIdx < 0)
        freeIdx = 0;

    sExtDoorOverrides[freeIdx].active = TRUE;
    sExtDoorOverrides[freeIdx].x = (s16)x;
    sExtDoorOverrides[freeIdx].y = (s16)y;
    sExtDoorOverrides[freeIdx].mapLayout = layout;
    memcpy(sExtDoorOverrides[freeIdx].tiles, tiles, sizeof(sExtDoorOverrides[freeIdx].tiles));
    sExtDoorOverrideRevision++;
}

static const u16 *FindExtDoorOverrideAt(int x, int y, const struct MapLayout *curLayout)
{
    u32 i;
    for (i = 0; i < EXT_DOOR_OVERRIDE_MAX; i++)
    {
        if (sExtDoorOverrides[i].active
         && sExtDoorOverrides[i].mapLayout == curLayout
         && sExtDoorOverrides[i].x == x
         && sExtDoorOverrides[i].y == y)
        {
            return sExtDoorOverrides[i].tiles;
        }
    }
    return NULL;
}
#endif

void ResetFieldCamera(void)
{
#ifdef PORTABLE
    ClearAllExtDoorOverrides();
#endif
    ResetCameraOffset(&sFieldCameraOffset);
}

void FieldUpdateBgTilemapScroll(void)
{
    u32 r4, r5;
    r5 = sFieldCameraOffset.xPixelOffset + sHorizontalCameraPan;
    r4 = sVerticalCameraPan + sFieldCameraOffset.yPixelOffset + 8;

    SetGpuReg(REG_OFFSET_BG1HOFS, r5);
    SetGpuReg(REG_OFFSET_BG1VOFS, r4);
    SetGpuReg(REG_OFFSET_BG2HOFS, r5);
    SetGpuReg(REG_OFFSET_BG2VOFS, r4);
    SetGpuReg(REG_OFFSET_BG3HOFS, r5);
    SetGpuReg(REG_OFFSET_BG3VOFS, r4);
}

void GetCameraOffsetWithPan(s16 *x, s16 *y)
{
    *x = sFieldCameraOffset.xPixelOffset + sHorizontalCameraPan;
    *y = sFieldCameraOffset.yPixelOffset + sVerticalCameraPan + 8;
}

#ifdef PORTABLE
bool8 FieldCamera_FillExtendedTilemaps(u16 *outBg1, u16 *outBg2, u16 *outBg3,
                                       u8 *outMetaSlots,
                                       u32 widthTiles, u32 heightTiles,
                                       s32 originOffsetMetaX, s32 originOffsetMetaY,
                                       u8 *outTileOffX, u8 *outTileOffY,
                                       FieldExtSecSlotResolver resolveSlot, void *resolverCtx,
                                       bool8 *outRebuilt)
{
    const struct MapLayout *mapLayout;
    struct ExtTilemapCacheKey key;
    u32 metaW, metaH;
    u32 mx, my;
    int camMetaX, camMetaY;

    if (outRebuilt != NULL)
        *outRebuilt = FALSE;

    if (outBg1 == NULL || outBg2 == NULL || outBg3 == NULL
        || (widthTiles & 1u) != 0 || (heightTiles & 1u) != 0)
        return FALSE;

    mapLayout = gMapHeader.mapLayout;
    if (mapLayout == NULL
        || mapLayout->primaryTileset == NULL
        || mapLayout->secondaryTileset == NULL
        || mapLayout->primaryTileset->metatiles == NULL
        || mapLayout->secondaryTileset->metatiles == NULL)
        return FALSE;

    camMetaX = gSaveBlock1Ptr->pos.x;
    camMetaY = gSaveBlock1Ptr->pos.y;
    if (outTileOffX != NULL)
        *outTileOffX = sFieldCameraOffset.xTileOffset;
    if (outTileOffY != NULL)
        *outTileOffY = sFieldCameraOffset.yTileOffset;

    key.valid             = TRUE;
    key.mapLayout         = mapLayout;
    key.backupMapPtr      = gBackupMapLayout.map;
    key.backupMapW        = gBackupMapLayout.width;
    key.backupMapH        = gBackupMapLayout.height;
    key.camMetaX          = (s16)camMetaX;
    key.camMetaY          = (s16)camMetaY;
    key.tileOffX          = sFieldCameraOffset.xTileOffset;
    key.tileOffY          = sFieldCameraOffset.yTileOffset;
    key.mapRevision       = FieldMap_GetRevision();
    key.doorRevision      = sExtDoorOverrideRevision;
    key.widthTiles        = widthTiles;
    key.heightTiles       = heightTiles;
    key.originOffsetMetaX = originOffsetMetaX;
    key.originOffsetMetaY = originOffsetMetaY;
    key.outBg1            = outBg1;
    key.outBg2            = outBg2;
    key.outBg3            = outBg3;
    key.outMetaSlots      = outMetaSlots;

    if (sExtTilemapCacheKey.valid
        && ExtTilemapCacheKeyEquals(&sExtTilemapCacheKey, &key))
    {
        return TRUE;
    }

    metaW = widthTiles / 2u;
    metaH = heightTiles / 2u;

    for (my = 0; my < metaH; my++)
    {
        u32 row0 = (my * 2u) * widthTiles;
        u32 row1 = row0 + widthTiles;
        int mapY = camMetaY + (int)my - originOffsetMetaY;

        for (mx = 0; mx < metaW; mx++)
        {
            int mapX = camMetaX + (int)mx - originOffsetMetaX;
            const struct MapLayout *srcLayout = NULL;
            const struct MapLayout *tileLayout;
            u32 srcNumPrimary;
            u16 metatileId;
            u8 layerType;
            const u16 *tiles;
            u32 c0 = mx * 2u;
            u32 o0 = row0 + c0;
            u32 o1 = o0 + 1u;
            u32 o2 = row1 + c0;
            u32 o3 = o2 + 1u;

            const u16 *doorTiles = FindExtDoorOverrideAt(mapX, mapY, mapLayout);

            if (doorTiles != NULL)
            {
                tiles = doorTiles;
                layerType = METATILE_LAYER_TYPE_COVERED;
                if (outMetaSlots != NULL)
                    outMetaSlots[my * metaW + mx] = 0;
            }
            else
            {
                FieldMap_GetExtendedMetatileAt(mapX, mapY, &metatileId, &layerType, &srcLayout);
                if (srcLayout == NULL
                    || srcLayout->primaryTileset == NULL
                    || srcLayout->secondaryTileset == NULL
                    || srcLayout->primaryTileset->metatiles == NULL
                    || srcLayout->secondaryTileset->metatiles == NULL)
                {
                    tileLayout = mapLayout;
                }
                else
                {
                    tileLayout = srcLayout;
                }

                srcNumPrimary = GetNumMetatilesInPrimary(tileLayout);
                if (metatileId >= NUM_METATILES_TOTAL)
                    metatileId = 0;
                if (metatileId < srcNumPrimary)
                {
                    tiles = tileLayout->primaryTileset->metatiles + metatileId * NUM_TILES_PER_METATILE;
                }
                else
                {
                    tiles = tileLayout->secondaryTileset->metatiles + (metatileId - srcNumPrimary) * NUM_TILES_PER_METATILE;
                }

                if (outMetaSlots != NULL)
                {
                    if (resolveSlot != NULL
                        && tileLayout->secondaryTileset != mapLayout->secondaryTileset)
                    {
                        outMetaSlots[my * metaW + mx] = resolveSlot(tileLayout, resolverCtx);
                    }
                    else
                    {
                        outMetaSlots[my * metaW + mx] = 0;
                    }
                }
            }

            switch (layerType)
            {
            case METATILE_LAYER_TYPE_SPLIT:
                outBg3[o0] = tiles[0];
                outBg3[o1] = tiles[1];
                outBg3[o2] = tiles[2];
                outBg3[o3] = tiles[3];

                outBg2[o0] = 0;
                outBg2[o1] = 0;
                outBg2[o2] = 0;
                outBg2[o3] = 0;

                outBg1[o0] = tiles[4];
                outBg1[o1] = tiles[5];
                outBg1[o2] = tiles[6];
                outBg1[o3] = tiles[7];
                break;
            case METATILE_LAYER_TYPE_COVERED:
                outBg3[o0] = tiles[0];
                outBg3[o1] = tiles[1];
                outBg3[o2] = tiles[2];
                outBg3[o3] = tiles[3];

                outBg2[o0] = tiles[4];
                outBg2[o1] = tiles[5];
                outBg2[o2] = tiles[6];
                outBg2[o3] = tiles[7];

                outBg1[o0] = 0;
                outBg1[o1] = 0;
                outBg1[o2] = 0;
                outBg1[o3] = 0;
                break;
            case METATILE_LAYER_TYPE_NORMAL:
                outBg3[o0] = 0x3014;
                outBg3[o1] = 0x3014;
                outBg3[o2] = 0x3014;
                outBg3[o3] = 0x3014;

                outBg2[o0] = tiles[0];
                outBg2[o1] = tiles[1];
                outBg2[o2] = tiles[2];
                outBg2[o3] = tiles[3];

                outBg1[o0] = tiles[4];
                outBg1[o1] = tiles[5];
                outBg1[o2] = tiles[6];
                outBg1[o3] = tiles[7];
                break;
            default:
                outBg3[o0] = 0;
                outBg3[o1] = 0;
                outBg3[o2] = 0;
                outBg3[o3] = 0;

                outBg2[o0] = 0;
                outBg2[o1] = 0;
                outBg2[o2] = 0;
                outBg2[o3] = 0;

                outBg1[o0] = 0;
                outBg1[o1] = 0;
                outBg1[o2] = 0;
                outBg1[o3] = 0;
                break;
            }
        }
    }

    sExtTilemapCacheKey = key;
    if (outRebuilt != NULL)
        *outRebuilt = TRUE;
    return TRUE;
}
#endif

void DrawWholeMapView(void)
{
    DrawWholeMapViewInternal(gSaveBlock1Ptr->pos.x, gSaveBlock1Ptr->pos.y, gMapHeader.mapLayout);
    sFieldCameraOffset.copyBGToVRAM = TRUE;
}

static void DrawWholeMapViewInternal(int x, int y, const struct MapLayout *mapLayout)
{
    u8 i;
    u8 j;
    u32 r6;
    u8 temp;

#ifdef PORTABLE
    ClearAllExtDoorOverrides();
#endif

    for (i = 0; i < 32; i += 2)
    {
        temp = sFieldCameraOffset.yTileOffset + i;
        if (temp >= 32)
            temp -= 32;
        r6 = temp * 32;
        for (j = 0; j < 32; j += 2)
        {
            temp = sFieldCameraOffset.xTileOffset + j;
            if (temp >= 32)
                temp -= 32;
            DrawMetatileAt(mapLayout, r6 + temp, x + j / 2, y + i / 2);
        }
    }
}

static void RedrawMapSlicesForCameraUpdate(struct FieldCameraOffset *cameraOffset, int x, int y)
{
    const struct MapLayout *mapLayout = gMapHeader.mapLayout;

    if (x > 0)
        RedrawMapSliceWest(cameraOffset, mapLayout);
    if (x < 0)
        RedrawMapSliceEast(cameraOffset, mapLayout);
    if (y > 0)
        RedrawMapSliceNorth(cameraOffset, mapLayout);
    if (y < 0)
        RedrawMapSliceSouth(cameraOffset, mapLayout);
    cameraOffset->copyBGToVRAM = TRUE;
}

static void RedrawMapSliceNorth(struct FieldCameraOffset *cameraOffset, const struct MapLayout *mapLayout)
{
    u8 i;
    u8 temp;
    u32 r7;

    temp = cameraOffset->yTileOffset + 28;
    if (temp >= 32)
        temp -= 32;
    r7 = temp * 32;
    for (i = 0; i < 32; i += 2)
    {
        temp = cameraOffset->xTileOffset + i;
        if (temp >= 32)
            temp -= 32;
        DrawMetatileAt(mapLayout, r7 + temp, gSaveBlock1Ptr->pos.x + i / 2, gSaveBlock1Ptr->pos.y + 14);
    }
}

static void RedrawMapSliceSouth(struct FieldCameraOffset *cameraOffset, const struct MapLayout *mapLayout)
{
    u8 i;
    u8 temp;
    u32 r7 = cameraOffset->yTileOffset * 32;

    for (i = 0; i < 32; i += 2)
    {
        temp = cameraOffset->xTileOffset + i;
        if (temp >= 32)
            temp -= 32;
        DrawMetatileAt(mapLayout, r7 + temp, gSaveBlock1Ptr->pos.x + i / 2, gSaveBlock1Ptr->pos.y);
    }
}

static void RedrawMapSliceEast(struct FieldCameraOffset *cameraOffset, const struct MapLayout *mapLayout)
{
    u8 i;
    u8 temp;
    u32 r6 = cameraOffset->xTileOffset;

    for (i = 0; i < 32; i += 2)
    {
        temp = cameraOffset->yTileOffset + i;
        if (temp >= 32)
            temp -= 32;
        DrawMetatileAt(mapLayout, temp * 32 + r6, gSaveBlock1Ptr->pos.x, gSaveBlock1Ptr->pos.y + i / 2);
    }
}

static void RedrawMapSliceWest(struct FieldCameraOffset *cameraOffset, const struct MapLayout *mapLayout)
{
    u8 i;
    u8 temp;
    u8 r5 = cameraOffset->xTileOffset + 28;

    if (r5 >= 32)
        r5 -= 32;
    for (i = 0; i < 32; i += 2)
    {
        temp = cameraOffset->yTileOffset + i;
        if (temp >= 32)
            temp -= 32;
        DrawMetatileAt(mapLayout, temp * 32 + r5, gSaveBlock1Ptr->pos.x + 14, gSaveBlock1Ptr->pos.y + i / 2);
    }
}

void CurrentMapDrawMetatileAt(int x, int y)
{
    int offset = MapPosToBgTilemapOffset(&sFieldCameraOffset, x, y);

#ifdef PORTABLE
    ClearExtDoorOverrideAt(x, y);
#endif
    if (offset >= 0)
    {
        DrawMetatileAt(gMapHeader.mapLayout, offset, x, y);
        sFieldCameraOffset.copyBGToVRAM = TRUE;
    }
}

void DrawDoorMetatileAt(int x, int y, u16 *tiles)
{
    int offset = MapPosToBgTilemapOffset(&sFieldCameraOffset, x, y);

#ifdef PORTABLE
    SetExtDoorOverrideAt(x, y, tiles);
#endif
    if (offset >= 0)
    {
        DrawMetatile(METATILE_LAYER_TYPE_COVERED, tiles, offset);
        sFieldCameraOffset.copyBGToVRAM = TRUE;
    }
}

static void DrawMetatileAt(const struct MapLayout *mapLayout, u16 offset, int x, int y)
{
    u16 metatileId = MapGridGetMetatileIdAt(x, y);
    const u16 *metatiles;

    if (metatileId > NUM_METATILES_TOTAL)
        metatileId = 0;
    if (metatileId < GetNumMetatilesInPrimary(mapLayout))
    {
        metatiles = mapLayout->primaryTileset->metatiles;
    }
    else
    {
        metatiles = mapLayout->secondaryTileset->metatiles;
        metatileId -= GetNumMetatilesInPrimary(mapLayout);
    }
    DrawMetatile(MapGridGetMetatileLayerTypeAt(x, y), metatiles + metatileId * NUM_TILES_PER_METATILE, offset);
}

static void DrawMetatile(s32 metatileLayerType, const u16 *tiles, u16 offset)
{
    switch (metatileLayerType)
    {
    case METATILE_LAYER_TYPE_SPLIT:
        // Draw metatile's bottom layer to the bottom background layer.
        gOverworldTilemapBuffer_Bg3[offset] = tiles[0];
        gOverworldTilemapBuffer_Bg3[offset + 1] = tiles[1];
        gOverworldTilemapBuffer_Bg3[offset + 0x20] = tiles[2];
        gOverworldTilemapBuffer_Bg3[offset + 0x21] = tiles[3];

        // Draw transparent tiles to the middle background layer.
        gOverworldTilemapBuffer_Bg2[offset] = 0;
        gOverworldTilemapBuffer_Bg2[offset + 1] = 0;
        gOverworldTilemapBuffer_Bg2[offset + 0x20] = 0;
        gOverworldTilemapBuffer_Bg2[offset + 0x21] = 0;

        // Draw metatile's top layer to the top background layer.
        gOverworldTilemapBuffer_Bg1[offset] = tiles[4];
        gOverworldTilemapBuffer_Bg1[offset + 1] = tiles[5];
        gOverworldTilemapBuffer_Bg1[offset + 0x20] = tiles[6];
        gOverworldTilemapBuffer_Bg1[offset + 0x21] = tiles[7];
        break;
    case METATILE_LAYER_TYPE_COVERED:
        // Draw metatile's bottom layer to the bottom background layer.
        gOverworldTilemapBuffer_Bg3[offset] = tiles[0];
        gOverworldTilemapBuffer_Bg3[offset + 1] = tiles[1];
        gOverworldTilemapBuffer_Bg3[offset + 0x20] = tiles[2];
        gOverworldTilemapBuffer_Bg3[offset + 0x21] = tiles[3];

        // Draw metatile's top layer to the middle background layer.
        gOverworldTilemapBuffer_Bg2[offset] = tiles[4];
        gOverworldTilemapBuffer_Bg2[offset + 1] = tiles[5];
        gOverworldTilemapBuffer_Bg2[offset + 0x20] = tiles[6];
        gOverworldTilemapBuffer_Bg2[offset + 0x21] = tiles[7];

        // Draw transparent tiles to the top background layer.
        gOverworldTilemapBuffer_Bg1[offset] = 0;
        gOverworldTilemapBuffer_Bg1[offset + 1] = 0;
        gOverworldTilemapBuffer_Bg1[offset + 0x20] = 0;
        gOverworldTilemapBuffer_Bg1[offset + 0x21] = 0;
        break;
    case METATILE_LAYER_TYPE_NORMAL:
        // Draw garbage to the bottom background layer.
        gOverworldTilemapBuffer_Bg3[offset] = 0x3014;
        gOverworldTilemapBuffer_Bg3[offset + 1] = 0x3014;
        gOverworldTilemapBuffer_Bg3[offset + 0x20] = 0x3014;
        gOverworldTilemapBuffer_Bg3[offset + 0x21] = 0x3014;

        // Draw metatile's bottom layer to the middle background layer.
        gOverworldTilemapBuffer_Bg2[offset] = tiles[0];
        gOverworldTilemapBuffer_Bg2[offset + 1] = tiles[1];
        gOverworldTilemapBuffer_Bg2[offset + 0x20] = tiles[2];
        gOverworldTilemapBuffer_Bg2[offset + 0x21] = tiles[3];

        // Draw metatile's top layer to the top background layer, which covers object event sprites.
        gOverworldTilemapBuffer_Bg1[offset] = tiles[4];
        gOverworldTilemapBuffer_Bg1[offset + 1] = tiles[5];
        gOverworldTilemapBuffer_Bg1[offset + 0x20] = tiles[6];
        gOverworldTilemapBuffer_Bg1[offset + 0x21] = tiles[7];
        break;
    }
    ScheduleBgCopyTilemapToVram(1);
    ScheduleBgCopyTilemapToVram(2);
    ScheduleBgCopyTilemapToVram(3);
}

static s32 MapPosToBgTilemapOffset(struct FieldCameraOffset *cameraOffset, s32 x, s32 y)
{
    x -= gSaveBlock1Ptr->pos.x;
    x *= 2;
    if (x >= 32 || x < 0)
        return -1;
    x = x + cameraOffset->xTileOffset;
    if (x >= 32)
        x -= 32;

    y = (y - gSaveBlock1Ptr->pos.y) * 2;
    if (y >= 32 || y < 0)
        return -1;
    y = y + cameraOffset->yTileOffset;
    if (y >= 32)
        y -= 32;

    return y * 32 + x;
}

static void CameraUpdateCallback(struct CameraObject *fieldCamera)
{
    if (fieldCamera->spriteId != 0)
    {
        fieldCamera->movementSpeedX = gSprites[fieldCamera->spriteId].sCamera_MoveX;
        fieldCamera->movementSpeedY = gSprites[fieldCamera->spriteId].sCamera_MoveY;
    }
}

void ResetCameraUpdateInfo(void)
{
    gFieldCamera.movementSpeedX = 0;
    gFieldCamera.movementSpeedY = 0;
    gFieldCamera.x = 0;
    gFieldCamera.y = 0;
    gFieldCamera.spriteId = 0;
    gFieldCamera.callback = NULL;
}

u32 InitCameraUpdateCallback(u8 trackedSpriteId)
{
    if (gFieldCamera.spriteId != 0)
        DestroySprite(&gSprites[gFieldCamera.spriteId]);
    gFieldCamera.spriteId = AddCameraObject(trackedSpriteId);
    gFieldCamera.callback = CameraUpdateCallback;
    return 0;
}

void CameraUpdateNoObjectRefresh(void)
{
    int deltaX;
    int deltaY;
    int curMovementOffsetY;
    int curMovementOffsetX;
    int movementSpeedX;
    int movementSpeedY;

    if (gFieldCamera.callback != NULL)
        gFieldCamera.callback(&gFieldCamera);
    movementSpeedX = gFieldCamera.movementSpeedX;
    movementSpeedY = gFieldCamera.movementSpeedY;
    deltaX = 0;
    deltaY = 0;
    curMovementOffsetX = gFieldCamera.x;
    curMovementOffsetY = gFieldCamera.y;


    if (curMovementOffsetX == 0 && movementSpeedX != 0)
    {
        if (movementSpeedX > 0)
            deltaX = 1;
        else
            deltaX = -1;
    }
    if (curMovementOffsetY == 0 && movementSpeedY != 0)
    {
        if (movementSpeedY > 0)
            deltaY = 1;
        else
            deltaY = -1;
    }
    if (curMovementOffsetX != 0 && curMovementOffsetX == -movementSpeedX)
    {
        if (movementSpeedX > 0)
            deltaX = 1;
        else
            deltaX = -1;
    }
    if (curMovementOffsetY != 0 && curMovementOffsetY == -movementSpeedY)
    {
        if (movementSpeedY > 0)
            deltaX = 1;
        else
            deltaX = -1;
    }

    gFieldCamera.x += movementSpeedX;
    gFieldCamera.x %= 16;
    gFieldCamera.y += movementSpeedY;
    gFieldCamera.y %= 16;

    if (deltaX != 0 || deltaY != 0)
    {
        CameraMove(deltaX, deltaY);
        AddCameraTileOffset(&sFieldCameraOffset, deltaX * 2, deltaY * 2);
        RedrawMapSlicesForCameraUpdate(&sFieldCameraOffset, deltaX * 2, deltaY * 2);
    }

    AddCameraPixelOffset(&sFieldCameraOffset, movementSpeedX, movementSpeedY);
}

void CameraUpdate(void)
{
    int deltaX;
    int deltaY;
    int curMovementOffsetY;
    int curMovementOffsetX;
    int movementSpeedX;
    int movementSpeedY;

    if (gFieldCamera.callback != NULL)
        gFieldCamera.callback(&gFieldCamera);
    movementSpeedX = gFieldCamera.movementSpeedX;
    movementSpeedY = gFieldCamera.movementSpeedY;
    deltaX = 0;
    deltaY = 0;
    curMovementOffsetX = gFieldCamera.x;
    curMovementOffsetY = gFieldCamera.y;


    if (curMovementOffsetX == 0 && movementSpeedX != 0)
    {
        if (movementSpeedX > 0)
            deltaX = 1;
        else
            deltaX = -1;
    }
    if (curMovementOffsetY == 0 && movementSpeedY != 0)
    {
        if (movementSpeedY > 0)
            deltaY = 1;
        else
            deltaY = -1;
    }
    if (curMovementOffsetX != 0 && curMovementOffsetX == -movementSpeedX)
    {
        if (movementSpeedX > 0)
            deltaX = 1;
        else
            deltaX = -1;
    }
    if (curMovementOffsetY != 0 && curMovementOffsetY == -movementSpeedY)
    {
        if (movementSpeedY > 0)
            deltaX = 1;
        else
            deltaX = -1;
    }

    gFieldCamera.x += movementSpeedX;
    gFieldCamera.x %= 16;
    gFieldCamera.y += movementSpeedY;
    gFieldCamera.y %= 16;

    if (deltaX != 0 || deltaY != 0)
    {
        CameraMove(deltaX, deltaY);
        UpdateObjectEventsForCameraUpdate(deltaX, deltaY);
        RotatingGatePuzzleCameraUpdate(deltaX, deltaY);
        SetBerryTreesSeen();
        AddCameraTileOffset(&sFieldCameraOffset, deltaX * 2, deltaY * 2);
        RedrawMapSlicesForCameraUpdate(&sFieldCameraOffset, deltaX * 2, deltaY * 2);
        TryDespawnOWEsCrossingMapConnection();
    }

    AddCameraPixelOffset(&sFieldCameraOffset, movementSpeedX, movementSpeedY);
    gTotalCameraPixelOffsetX -= movementSpeedX;
    gTotalCameraPixelOffsetY -= movementSpeedY;
}

void SetCameraPanningCallback(void (*callback)(void))
{
    sFieldCameraPanningCallback = callback;
}

void SetCameraPanning(s16 horizontal, s16 vertical)
{
    sHorizontalCameraPan = horizontal;
    sVerticalCameraPan = vertical + 32;
}

void InstallCameraPanAheadCallback(void)
{
    sFieldCameraPanningCallback = CameraPanningCB_PanAhead;
    sBikeCameraPanFlag = FALSE;
    sHorizontalCameraPan = 0;
    sVerticalCameraPan = 32;
}

void UpdateCameraPanning(void)
{
    if (sFieldCameraPanningCallback != NULL)
        sFieldCameraPanningCallback();
    //Update sprite offset of overworld objects
    gSpriteCoordOffsetX = gTotalCameraPixelOffsetX - sHorizontalCameraPan;
    gSpriteCoordOffsetY = gTotalCameraPixelOffsetY - sVerticalCameraPan - 8;
}

static void CameraPanningCB_PanAhead(void)
{
    InstallCameraPanAheadCallback();
    //  Old code kept for archival purposes
    //  The else condition could never run since gUnusedBikeCameraAheadPanback was never set to TRUE
    //  So the behavior should not change
    /*
    u8 var;

    if (gUnusedBikeCameraAheadPanback == FALSE)
    {
        InstallCameraPanAheadCallback();
    }
    else
    {
        // this code is never reached
        if (gPlayerAvatar.tileTransitionState == T_TILE_TRANSITION)
        {
            sBikeCameraPanFlag ^= 1;
            if (sBikeCameraPanFlag == FALSE)
                return;
        }
        else
        {
            sBikeCameraPanFlag = FALSE;
        }

        var = GetPlayerMovementDirection();
        if (var == 2)
        {
            if (sVerticalCameraPan > -8)
                sVerticalCameraPan -= 2;
        }
        else if (var == 1)
        {
            if (sVerticalCameraPan < 72)
                sVerticalCameraPan += 2;
        }
        else if (sVerticalCameraPan < 32)
        {
            sVerticalCameraPan += 2;
        }
        else if (sVerticalCameraPan > 32)
        {
            sVerticalCameraPan -= 2;
        }
    }
    */
}
