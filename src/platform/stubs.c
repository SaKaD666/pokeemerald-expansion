#ifdef PORTABLE
#include "global.h"

// STUB: SDL2 PPU/rendu non branché à l'Étape 4A
void IntrMain(void)
{
}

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
bool8 RtcGetInfo(struct SiiRtcInfo *rtc)
{
    return FALSE;
}

// STUB: Link/RFU non branchée à l'Étape 4A
bool8 HandleLinkConnection(void)
{
    return FALSE;
}

void rfu_initializeAPI(void)
{
}

void InitRFUAPI(void)
{
}
#endif
