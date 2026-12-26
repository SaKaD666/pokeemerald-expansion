#if defined(PORTABLE) && defined(AUDIO_BACKEND_HQ)

#include <stdint.h>
#include <string.h>
#include "platform/audio/hq_bank.h"

#ifdef HQ_BANK_EMBEDDED
extern const u8 gHqBankData[];
extern const u8 gHqBankDataEnd[];
extern const struct HqMapEntry gHqBankMap[];
extern const u32 gHqBankMapCount;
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

static const s8 sImaIndexTable[16] = {
    -1, -1, -1, -1, 2, 4, 6, 8,
    -1, -1, -1, -1, 2, 4, 6, 8,
};

static const u16 sImaStepTable[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17,
    19, 21, 23, 25, 28, 31, 34, 37, 41, 45,
    50, 55, 60, 66, 73, 80, 88, 97, 107, 118,
    130, 143, 157, 173, 190, 209, 230, 253, 279, 307,
    337, 371, 408, 449, 494, 544, 598, 658, 724, 796,
    876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066,
    2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358,
    5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899,
    15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767,
};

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
    if (hdr->presetOffset + hdr->numPresets * sizeof(struct HqPresetEntry) > hdr->totalSize)
        return;
    if (hdr->zoneOffset + hdr->numZones * sizeof(struct HqZoneEntry) > hdr->totalSize)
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

const struct HqZoneEntry *HqBank_SelectZone(u16 presetIndex, u8 key, u8 velocity)
{
    if (!sBankReady || presetIndex >= sBankHeader->numPresets)
        return NULL;

    const struct HqPresetEntry *preset = &sPresets[presetIndex];
    if (preset->zoneCount == 0 || preset->zoneStart + preset->zoneCount > sBankHeader->numZones)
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

s16 HqBank_DecodeImaAdpcmNibble(u8 nibble, s16 *pred, s8 *stepIdx)
{
    s32 step = sImaStepTable[(u8)*stepIdx];
    s32 diff = step >> 3;
    if (nibble & 4)
        diff += step;
    if (nibble & 2)
        diff += step >> 1;
    if (nibble & 1)
        diff += step >> 2;

    s32 p = (s32)*pred;
    if (nibble & 8)
        p -= diff;
    else
        p += diff;

    if (p > 32767)
        p = 32767;
    else if (p < -32768)
        p = -32768;

    s32 idx = (s32)*stepIdx + sImaIndexTable[nibble & 0x0F];
    if (idx < 0)
        idx = 0;
    else if (idx > 88)
        idx = 88;

    *pred = (s16)p;
    *stepIdx = (s8)idx;
    return (s16)p;
}

#endif // defined(PORTABLE) && defined(AUDIO_BACKEND_HQ)
