#ifdef PORTABLE
#include "global.h"
#include "intro.h"
#include "title_screen.h"
#include "m4a.h"
#include "gba/m4a_internal.h"
#include "rtc.h"
#include "agb_flash.h"
#include "gba/flash_internal.h"
#include "librfu.h"
#include "libgcnmultiboot.h"
#include "AgbRfu_LinkManager.h"


// STUB: audio/M4A non branché à l'Étape 4A
bool8 gSoundInit = FALSE; // STUB: initialisation audio/M4A différée
void m4aSoundInit(void)
{
}

void m4aSoundMain(void)
{
}

void m4aSoundVSync(void)
{
}

// STUB: Flash SRAM non branchée à l'Étape 4A
u16 (*EraseFlashSector)(u16) = NULL;
u16 (*EraseFlashChip)(void) = NULL;
u16 (*ProgramFlashByte)(u16, u32, u8) = NULL;
u16 (*ProgramFlashSector)(u16, u8 *) = NULL;
void RegisterRamReset(u32 resetFlags)
{
}

u32 VerifyFlashSectorNBytes(u16 sectorNum, u8 *src, u32 n)
{
    return 0;
}

u32 VerifyFlashSector(u16 sectorNum, u8 *src)
{
    return 0;
}

// STUB: RTC non branchée à l'Étape 4A
void RtcGetInfo(struct SiiRtcInfo *rtc) {}

// STUB: Link/RFU non branchée à l'Étape 4A
u16 rfu_initializeAPI(u32 *APIBuffer, u16 size, IntrFunc *table, bool8 copy) { return 0; }

// STUB: BIOS/syscalls hôte - implémentations matérielles différées
bool32 MgbaOpen(void) { return FALSE; }
void MgbaClose(void) {}
void MgbaPrintf(s32 level, const char *pBuf, ...) {}
void MgbaAssert(const char *pFile, s32 nLine, const char *pExpression, bool32 nStopProgram) {}
void SiiRtcProtect(void) {}
void SoftReset(u32 resetFlags) {}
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

// STUB: M4A/audio
struct MusicPlayerInfo gMPlayInfo_BGM = {.status = 0xFFFF};
struct MusicPlayerInfo gMPlayInfo_SE1;
struct MusicPlayerInfo gMPlayInfo_SE2;
struct MusicPlayerInfo gMPlayInfo_SE3;
struct SoundInfo gSoundInfo;
struct PokemonCrySong gPokemonCrySongs[2];
void m4aMPlayAllStop(void) {}
void m4aMPlayContinue(struct MusicPlayerInfo *x) {}
void m4aMPlayFadeOut(struct MusicPlayerInfo *x, u16 speed) {}
void m4aMPlayFadeOutTemporarily(struct MusicPlayerInfo *x, u16 speed) {}
void m4aMPlayFadeIn(struct MusicPlayerInfo *x, u16 speed) {}
void m4aMPlayImmInit(struct MusicPlayerInfo *x) {}
void m4aMPlayTempoControl(struct MusicPlayerInfo *x, u16 tempo) {}
void m4aMPlayVolumeControl(struct MusicPlayerInfo *x, u16 tracks, u16 volume) {}
void m4aMPlayPitchControl(struct MusicPlayerInfo *x, u16 tracks, s16 pitch) {}
void m4aMPlayPanpotControl(struct MusicPlayerInfo *x, u16 tracks, s8 pan) {}
void m4aMPlayStop(struct MusicPlayerInfo *x) {}
void m4aSongNumStart(u16 n) {}
void m4aSongNumStartOrChange(u16 n) {}
void m4aSongNumStop(u16 n) {}
void m4aSoundVSyncOff(void) {}
void m4aSoundVSyncOn(void) {}
bool32 IsPokemonCryPlaying(struct MusicPlayerInfo *x) { return FALSE; }
void SetPokemonCryVolume(u8 x) {}
void SetPokemonCryPanpot(s8 x) {}
void SetPokemonCryPitch(s16 x) {}
void SetPokemonCryLength(u16 x) {}
void SetPokemonCryRelease(u8 x) {}
void SetPokemonCryProgress(u32 x) {}
void SetPokemonCryChorus(s8 x) {}
void SetPokemonCryStereo(u32 x) {}
void SetPokemonCryPriority(u8 x) {}
struct MusicPlayerInfo *SetPokemonCryTone(struct ToneData *tone) { return &gMPlayInfo_SE1; }

// STUB: RTC - heure locale fixe
struct Time gLocalTime;
const s32 sNumDaysInMonths[MONTH_COUNT] = {31,28,31,30,31,30,31,31,30,31,30,31};
void RtcReset(void) {}
void RtcInit(void) {}
u16 RtcGetErrorStatus(void) { return 0; }
u16 RtcGetDayCount(struct SiiRtcInfo *rtc) { return 0; }
void RtcCalcLocalTime(void) {}
void RtcInitLocalTimeOffset(s32 h, s32 m) {}
void RtcCalcLocalTimeOffset(s32 d, s32 h, s32 m, s32 s) {}
void CalcTimeDifference(struct Time *r, struct Time *a, struct Time *b) { if (r) r->seconds = 0; }
u32 RtcGetLocalDayCount(void) { return 0; }
bool8 IsLeapYear(u32 year) { return (year % 4 == 0) && ((year % 100 != 0) || (year % 400 == 0)); }
bool8 IsBetweenHours(s32 h, s32 a, s32 b) { return h >= a && h <= b; }
enum TimeOfDay GetTimeOfDay(void) { return 0; }
enum TimeOfDay GetTimeOfDayForDex(void) { return 0; }

// STUB: Flash SRAM hôte
u16 IdentifyFlash(void) { return 0; }
u32 ProgramFlashSectorAndVerify(u16 sector, u8 *src) { return 0; }
void ReadFlash(u16 sector, u32 offset, u8 *dest, u32 size) { if (dest) for (u32 i=0;i<size;i++) dest[i]=0; }
u16 SetFlashTimerIntr(u8 timer, void (**intr)(void)) { return 0; }

// STUB: RFU/Link hôte
struct RfuLinkStatus *gRfuLinkStatus = 0;
struct RfuSlotStatusNI *gRfuSlotStatusNI[RFU_CHILD_MAX] = {0};
struct RfuSlotStatusUNI *gRfuSlotStatusUNI[RFU_CHILD_MAX] = {0};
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
void MultiBootCheckComplete(void) {}
void MultiBootInit(void) {}
void MultiBootMain(void) {}
void MultiBootStartMaster(void) {}

#endif
