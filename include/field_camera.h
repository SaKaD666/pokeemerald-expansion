#ifndef GUARD_FIELD_CAMERA_H
#define GUARD_FIELD_CAMERA_H

struct CameraObject
{
    void (*callback)(struct CameraObject *);
    u32 spriteId;
    s32 movementSpeedX;
    s32 movementSpeedY;
    s32 x;
    s32 y;
};

extern struct CameraObject gFieldCamera;
extern u16 gTotalCameraPixelOffsetX;
extern u16 gTotalCameraPixelOffsetY;

void DrawWholeMapView(void);
void CurrentMapDrawMetatileAt(int x, int y);
void GetCameraOffsetWithPan(s16 *x, s16 *y);
void DrawDoorMetatileAt(int x, int y, u16 *tiles);
void ResetFieldCamera(void);
void ResetCameraUpdateInfo(void);
u32 InitCameraUpdateCallback(u8 trackedSpriteId);
void CameraUpdate(void);
void CameraUpdateNoObjectRefresh(void);
void SetCameraPanningCallback(void (*callback)(void));
void SetCameraPanning(s16 horizontal, s16 vertical);
void InstallCameraPanAheadCallback(void);
void UpdateCameraPanning(void);
void FieldUpdateBgTilemapScroll(void);
#ifdef PORTABLE
typedef u8 (*FieldExtSecSlotResolver)(const struct MapLayout *srcLayout, void *userData);
void FieldCamera_InvalidateExtendedCache(void);
bool8 FieldCamera_FillExtendedTilemaps(u16 *outBg1, u16 *outBg2, u16 *outBg3,
                                       u8 *outMetaSlots,
                                       u32 widthTiles, u32 heightTiles,
                                       s32 originOffsetMetaX, s32 originOffsetMetaY,
                                       u8 *outTileOffX, u8 *outTileOffY,
                                       FieldExtSecSlotResolver resolveSlot, void *resolverCtx,
                                       bool8 *outRebuilt);
#endif

#endif //GUARD_FIELD_CAMERA_H
