#ifdef PORTABLE
#include "global.h"
#include "gba/flash_internal.h"
#include "agb_flash.h"
#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#ifdef TARGET_OS_SWITCH
#include <errno.h>
#include <sys/stat.h>
#define FLASH_SAVE_DIR "sdmc:/switch/pokeemerald-expansion"
#define FLASH_SAVE_PATH FLASH_SAVE_DIR "/pokeemerald64.sav"
#elif defined(VER_64BIT)
#define FLASH_SAVE_PATH "pokeemerald64.sav"
#else
#define FLASH_SAVE_PATH "pokeemerald.sav"
#endif

u8 sFlashBuffer[131072] __attribute__((aligned(4)));

static const u16 sFlashMaxTime[1] = {0};
static const struct FlashType sFlashType = {
    .romSize = 131072,
    .sector = {.size = 4096, .shift = 12, .count = 32, .top = 32},
    .wait = {0, 0},
    .ids = {.joined = 0},
};

const struct FlashType *gFlash = &sFlashType;
const u16 *gFlashMaxTime = sFlashMaxTime;
u16 (*WaitForFlashWrite)(u8, u8 *, u8) = NULL;
u16 gFlashNumRemainingBytes = 0;

static bool sFlashDirty = false;

static void FlashSyncFromFile(void)
{
    memset(sFlashBuffer, 0xFF, sizeof(sFlashBuffer));

    FILE *saveFile = fopen(FLASH_SAVE_PATH, "rb");
    if (saveFile == NULL)
        saveFile = fopen(FLASH_SAVE_PATH ".tmp", "rb");
    if (saveFile == NULL)
        return;

    fread(sFlashBuffer, 1, sizeof(sFlashBuffer), saveFile);
    fclose(saveFile);
}

static bool FlashStoreToFile(void)
{
#ifdef TARGET_OS_SWITCH
    if (mkdir("sdmc:/switch", 0777) != 0 && errno != EEXIST)
        return false;
    if (mkdir(FLASH_SAVE_DIR, 0777) != 0 && errno != EEXIST)
        return false;
#endif
    const char *tempPath = FLASH_SAVE_PATH ".tmp";
    FILE *tempFile = fopen(tempPath, "w+b");
    if (tempFile == NULL)
        return false;

    size_t written = fwrite(sFlashBuffer, 1, sizeof(sFlashBuffer), tempFile);
    int flushRes = fflush(tempFile);
    int closeRes = fclose(tempFile);
    if (written != sizeof(sFlashBuffer) || flushRes != 0 || closeRes != 0)
    {
        remove(tempPath);
        return false;
    }

    remove(FLASH_SAVE_PATH);
    if (rename(tempPath, FLASH_SAVE_PATH) != 0)
        return false;

    sFlashDirty = false;
    return true;
}

static u16 FlashEraseChip(void)
{
    memset(sFlashBuffer, 0xFF, 131072);
    sFlashDirty = true;
    return 0;
}

static u16 FlashEraseSector(u16 sectorNum)
{
    if (sectorNum >= 32)
        return 1;
    memset(sFlashBuffer + (sectorNum << 12), 0xFF, 4096);
    sFlashDirty = true;
    return 0;
}

static u16 FlashProgramByte(u16 sectorNum, u32 offset, u8 data)
{
    u32 address = (sectorNum << 12) + offset;
    if (address >= 131072)
        return 1;
    sFlashBuffer[address] = data;
    sFlashDirty = true;
    return 0;
}

static u16 FlashProgramSector(u16 sectorNum, u8 *src)
{
    if (sectorNum >= 32)
        return 1;
    memcpy(sFlashBuffer + (sectorNum << 12), src, 4096);
    sFlashDirty = true;
    return 0;
}


u16 (*EraseFlashChip)(void) = NULL;
u16 (*EraseFlashSector)(u16) = NULL;
u16 (*ProgramFlashByte)(u16, u32, u8) = NULL;
u16 (*ProgramFlashSector)(u16, u8 *) = NULL;

static bool sFlashSynced;

u16 IdentifyFlash(void)
{
    if (!sFlashSynced)
    {
        FlashSyncFromFile();
        sFlashSynced = true;
    }

    gFlash = &sFlashType;
    gFlashMaxTime = sFlashMaxTime;
    EraseFlashChip = FlashEraseChip;
    EraseFlashSector = FlashEraseSector;
    ProgramFlashByte = FlashProgramByte;
    ProgramFlashSector = FlashProgramSector;
    return 0;
}

u32 ProgramFlashSectorAndVerify(u16 sectorNum, u8 *src)
{
    if (FlashProgramSector(sectorNum, src) != 0)
        return 1;
    return memcmp(sFlashBuffer + (sectorNum << 12), src, 4096) != 0;
}

u32 VerifyFlashSector(u16 sectorNum, u8 *src)
{
    if (sectorNum >= 32)
        return 1;
    return memcmp(sFlashBuffer + (sectorNum << 12), src, 4096) != 0;
}

u32 VerifyFlashSectorNBytes(u16 sectorNum, u8 *src, u32 n)
{
    if (sectorNum >= 32)
        return 1;
    u32 size = n > 4096 ? 4096 : n;
    return memcmp(sFlashBuffer + (sectorNum << 12), src, size) != 0;
}

void ReadFlash(u16 sectorNum, u32 offset, u8 *dest, u32 size)
{
    u32 address = (sectorNum << 12) + offset;
    if (dest == NULL)
        return;
    if (address >= 131072)
    {
        memset(dest, 0xFF, size);
        return;
    }
    if (address + size > 131072)
        size = 131072 - address;
    memcpy(dest, sFlashBuffer + address, size);
}

u16 SetFlashTimerIntr(u8 timer, void (**intrFunc)(void))
{
    (void)timer;
    (void)intrFunc;
    return 0;
}

void RegisterRamReset(u32 resetFlags)
{
    (void)resetFlags;
}

void Platform_FlushSaveIfDirty(void)
{
    if (sFlashDirty)
        FlashStoreToFile();
}

void Platform_StoreSaveFile(void)
{
    FlashStoreToFile();
}
#endif
