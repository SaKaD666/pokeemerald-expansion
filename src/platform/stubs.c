#ifdef PORTABLE
#include "global.h"
#include "platform.h"
#include "intro.h"
#include "title_screen.h"
#include "m4a.h"
#include "gba/m4a_internal.h"
#include "rtc.h"
#include "agb_flash.h"
#include "gba/flash_internal.h"
#include "librfu.h"
#include "libgcnmultiboot.h"
#include "multiboot.h"
#include "AgbRfu_LinkManager.h"


#include <stdio.h>
#include <stdlib.h>

// STUB: Link/RFU non branchée à l'Étape 4A
u16 rfu_initializeAPI(u32 *APIBuffer, u16 size, IntrFunc *table, bool8 copy) { return 0; }

// STUB: BIOS/syscalls hôte - implémentations matérielles différées
bool32 MgbaOpen(void) { return FALSE; }
void MgbaClose(void) {}
void MgbaPrintf(s32 level, const char *pBuf, ...) {}
void MgbaAssert(const char *pFile, s32 nLine, const char *pExpression, bool32 nStopProgram) {}
void SiiRtcProtect(void) {}
void SoftReset(u32 resetFlags)
{
    Platform_ForceFlushSave();
    puts("Soft Reset called. Exiting.");
    exit(0);
}
void ReInitializeEWRAM(void) {}
char __iwram_end[1];
char __rom_end[1];
void gInitialMainCB2(void)
{
    CB2_InitCopyrightScreenAfterBootup();
}

// STUB: symboles ROM/header GBA absents sur l'hôte
const u8 RomHeaderGameCode[4] = {0};
const u8 RomHeaderSoftwareVersion = 0;

// STUB: RFU/Link hôte
static struct RfuLinkStatus sRfuLinkStatus = {0};
static struct RfuSlotStatusNI sRfuSlotStatusNI[RFU_CHILD_MAX] = {0};
static struct RfuSlotStatusUNI sRfuSlotStatusUNI[RFU_CHILD_MAX] = {0};
struct RfuLinkStatus *gRfuLinkStatus = &sRfuLinkStatus;
struct RfuSlotStatusNI *gRfuSlotStatusNI[RFU_CHILD_MAX] = {
    &sRfuSlotStatusNI[0],
    &sRfuSlotStatusNI[1],
    &sRfuSlotStatusNI[2],
    &sRfuSlotStatusNI[3],
};
struct RfuSlotStatusUNI *gRfuSlotStatusUNI[RFU_CHILD_MAX] = {
    &sRfuSlotStatusUNI[0],
    &sRfuSlotStatusUNI[1],
    &sRfuSlotStatusUNI[2],
    &sRfuSlotStatusUNI[3],
};
struct linkManagerTag lman = {0};
void rfu_clearAllSlot(void) {}
u16 rfu_clearSlot(u8 conn, u8 slot) { return 0; }
u16 rfu_setRecvBuffer(u8 conn, u8 slot, void *buf, u32 size) { return 0; }
void rfu_setTimerInterrupt(u8 timer, IntrFunc *table) {}
u16 rfu_waitREQComplete(void) { return 0; }
u16 rfu_NI_setSendData(u8 slot, u8 sub, const void *src, u32 size) { return 0; }
u16 rfu_UNI_setSendData(u8 slot, const void *src, u8 size) { return 0; }
void rfu_UNI_clearRecvNewDataFlag(u8 slot) {}
void rfu_UNI_readySendData(u8 slot) {}
void rfu_REQ_stopMode(void) {}
void rfu_REQ_disconnect(u8 slot) {}
void rfu_REQ_recvData(void) {}
void rfu_REQ_configGameData(u8 mboot, u16 serial, const u8 *gname, const u8 *uname) {}
void rfu_REQ_PARENT_resumeRetransmitAndChange(void) {}
void rfu_LMAN_stopManager(u8 flag) {}
void rfu_LMAN_forceChangeSP(void) {}
u8 rfu_LMAN_initializeManager(void (*lman_cb)(u8,u8), void (*msc_cb)(u16)) { return 0; }
void rfu_LMAN_initializeRFU(INIT_PARAM *p) {}
u8 rfu_LMAN_establishConnection(u8 parent, u16 cp, u16 nap, u16 *list) { return 0; }
void rfu_LMAN_requestChangeAgbClockMaster(void) {}
void rfu_LMAN_setMSCCallback(void (*cb)(u16)) {}
u8 rfu_LMAN_setLinkRecovery(u8 enable, u16 period) { return 0; }
void rfu_LMAN_syncVBlank(void) {}
void rfu_LMAN_powerDownRFU(void) {}
void rfu_LMAN_manager_entity(u32 rand) {}
void rfu_LMAN_REQ_sendData(bool8 flag) {}
u32 rfu_LMAN_REQBN_softReset_and_checkID(void) { return 0; }
u8 rfu_LMAN_CHILD_connectParent(u16 id, u16 period) { return 0; }

// STUB: GameCube/Multiboot hôte
void GameCubeMultiBoot_ExecuteProgram(struct GcmbStruct *p) {}
void GameCubeMultiBoot_HandleSerialInterrupt(struct GcmbStruct *p) {}
void GameCubeMultiBoot_Init(struct GcmbStruct *p) { if (p) p->gcmb_field_2 = 0; }
void GameCubeMultiBoot_Main(struct GcmbStruct *p) {}
void GameCubeMultiBoot_Quit(void) {}
int MultiBootCheckComplete(struct MultiBootParam *mp) { (void)mp; return 0; }
void MultiBootInit(struct MultiBootParam *mp) { (void)mp; }
int MultiBootMain(struct MultiBootParam *mp) { (void)mp; return 0; }
void MultiBootStartMaster(struct MultiBootParam *mp, const u8 *srcp, int length, u8 palette_color, s8 palette_speed) { (void)mp; (void)srcp; (void)length; (void)palette_color; (void)palette_speed; }

#endif
