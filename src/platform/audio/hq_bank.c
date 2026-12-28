#if defined(PORTABLE) && defined(AUDIO_BACKEND_HQ)

#include <stdint.h>
#include <string.h>
#include "platform/audio/hq_bank.h"

#ifdef HQ_BANK_EMBEDDED
extern const u8 gHqBankData[];
extern const u8 gHqBankDataEnd[];
extern const struct HqMapEntry gHqBankMap[];
extern const u32 gHqBankMapCount;
extern const struct HqMapEntry gHqCgbSquare;
extern const struct HqMapEntry gHqCgbWaveDefault;
extern const struct HqMapEntry gHqCgbWaveMap[];
extern const u32 gHqCgbWaveMapCount;
#endif

#define HQ_WAVE_HASH_SIZE 512u
#define HQ_WAVE_HASH_MASK (HQ_WAVE_HASH_SIZE - 1u)

static const struct HqBankHeader *sBankHeader = NULL;
static const struct HqPresetEntry *sPresets = NULL;
static const struct HqZoneEntry *sZones = NULL;
static const u8 *sSampleData = NULL;
static u32 sSampleDataSize = 0;

static const struct HqMapEntry *sWaveHash[HQ_WAVE_HASH_SIZE];
static bool8 sBankReady = FALSE;

static inline u32 HashWavePtr(const struct WaveData *wav)
{
    uintptr_t v = (uintptr_t)wav;
    v ^= v >> 16;
    v *= (uintptr_t)0x45D9F3Bu;
    v ^= v >> 16;
    return (u32)v & HQ_WAVE_HASH_MASK;
}

void HqBank_InitFromMemory(const u8 *bankData, u32 bankSize, const struct HqMapEntry *map, u32 mapCount)
{
    sBankHeader = NULL;
    sPresets = NULL;
    sZones = NULL;
    sSampleData = NULL;
    sSampleDataSize = 0;
    sBankReady = FALSE;
    memset(sWaveHash, 0, sizeof(sWaveHash));

    if (bankData == NULL || bankSize < sizeof(struct HqBankHeader))
        return;

    const struct HqBankHeader *hdr = (const struct HqBankHeader *)bankData;
    if (hdr->magic != HQ_BANK_MAGIC || hdr->version != HQ_BANK_VERSION)
        return;
    if (hdr->totalSize > bankSize || hdr->sampleDataOffset > hdr->totalSize)
        return;
    if (hdr->presetOffset > hdr->totalSize || hdr->numPresets > (hdr->totalSize - hdr->presetOffset) / sizeof(struct HqPresetEntry))
        return;
    if (hdr->zoneOffset > hdr->totalSize || hdr->numZones > (hdr->totalSize - hdr->zoneOffset) / sizeof(struct HqZoneEntry))
        return;

    sBankHeader = hdr;
    sPresets = (const struct HqPresetEntry *)(bankData + hdr->presetOffset);
    sZones = (const struct HqZoneEntry *)(bankData + hdr->zoneOffset);
    sSampleData = bankData + hdr->sampleDataOffset;
    sSampleDataSize = hdr->totalSize - hdr->sampleDataOffset;

    if (map != NULL)
    {
        for (u32 i = 0; i < mapCount; i++)
        {
            const struct HqMapEntry *entry = &map[i];
            if (entry->wav == NULL || entry->presetIndex >= hdr->numPresets)
                continue;

            u32 slot = HashWavePtr(entry->wav);
            for (u32 probe = 0; probe < HQ_WAVE_HASH_SIZE; probe++)
            {
                u32 idx = (slot + probe) & HQ_WAVE_HASH_MASK;
                if (sWaveHash[idx] == NULL || sWaveHash[idx]->wav == entry->wav)
                {
                    sWaveHash[idx] = entry;
                    break;
                }
            }
        }
    }

    sBankReady = TRUE;
}

void HqBank_Init(void)
{
#ifdef HQ_BANK_EMBEDDED
    u32 size = (u32)(gHqBankDataEnd - gHqBankData);
    HqBank_InitFromMemory(gHqBankData, size, gHqBankMap, gHqBankMapCount);
#else
    HqBank_InitFromMemory(NULL, 0, NULL, 0);
#endif
}

const struct HqMapEntry *HqBank_LookupWave(const struct WaveData *wav)
{
    if (!sBankReady || wav == NULL)
        return NULL;

    u32 slot = HashWavePtr(wav);
    for (u32 probe = 0; probe < HQ_WAVE_HASH_SIZE; probe++)
    {
        u32 idx = (slot + probe) & HQ_WAVE_HASH_MASK;
        const struct HqMapEntry *entry = sWaveHash[idx];
        if (entry == NULL)
            return NULL;
        if (entry->wav == wav)
            return entry;
    }
    return NULL;
}

const struct HqMapEntry *HqBank_LookupCgb(u8 cgbType, const void *wavePtr)
{
#ifdef HQ_BANK_EMBEDDED
    if (!sBankReady)
        return NULL;
    const u8 baseType = cgbType & 0x07u;
    if (baseType == 1 || baseType == 2)
    {
        if (gHqCgbSquare.presetIndex < sBankHeader->numPresets && gHqCgbSquare.gain > 0.0f)
            return &gHqCgbSquare;
        return NULL;
    }
    if (baseType == 3)
    {
        if (wavePtr != NULL)
        {
            for (u32 i = 0; i < gHqCgbWaveMapCount; i++)
            {
                if (gHqCgbWaveMap[i].wav == (const struct WaveData *)wavePtr
                    && gHqCgbWaveMap[i].presetIndex < sBankHeader->numPresets)
                    return &gHqCgbWaveMap[i];
            }
        }
        if (gHqCgbWaveDefault.presetIndex < sBankHeader->numPresets && gHqCgbWaveDefault.gain > 0.0f)
            return &gHqCgbWaveDefault;
        return NULL;
    }
#else
    (void)cgbType;
    (void)wavePtr;
#endif
    return NULL;
}

const struct HqZoneEntry *HqBank_SelectZone(u16 presetIndex, u8 key, u8 velocity)
{
    if (!sBankReady || presetIndex >= sBankHeader->numPresets)
        return NULL;

    const struct HqPresetEntry *preset = &sPresets[presetIndex];
    if (preset->zoneCount == 0 || preset->zoneStart > sBankHeader->numZones || preset->zoneCount > sBankHeader->numZones - preset->zoneStart)
        return NULL;

    const struct HqZoneEntry *zones = &sZones[preset->zoneStart];
    const struct HqZoneEntry *keyFallback = NULL;
    const struct HqZoneEntry *nearestZone = &zones[0];
    s32 bestDist = 256;

    for (u32 i = 0; i < preset->zoneCount; i++)
    {
        const struct HqZoneEntry *z = &zones[i];
        if (key >= z->keyLo && key <= z->keyHi)
        {
            if (velocity >= z->velLo && velocity <= z->velHi)
                return z;
            if (keyFallback == NULL)
                keyFallback = z;
        }
        else
        {
            s32 dist = (key < z->keyLo) ? ((s32)z->keyLo - (s32)key) : ((s32)key - (s32)z->keyHi);
            if (dist < bestDist)
            {
                bestDist = dist;
                nearestZone = z;
            }
        }
    }

    return (keyFallback != NULL) ? keyFallback : nearestZone;
}

const u8 *HqBank_GetSampleData(const struct HqZoneEntry *zone)
{
    if (!sBankReady || zone == NULL)
        return NULL;
    if (zone->sampleOffset > sSampleDataSize || zone->sampleBytes > sSampleDataSize - zone->sampleOffset)
        return NULL;
    return sSampleData + zone->sampleOffset;
}

#endif // defined(PORTABLE) && defined(AUDIO_BACKEND_HQ)
