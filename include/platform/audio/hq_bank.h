#ifndef GUARD_PLATFORM_AUDIO_HQ_BANK_H
#define GUARD_PLATFORM_AUDIO_HQ_BANK_H

#if defined(PORTABLE) && defined(AUDIO_BACKEND_HQ)

#include <stddef.h>
#include "gba/types.h"

struct WaveData;

#define HQ_BANK_MAGIC   0x4B425148u // 'HQBK'
#define HQ_BANK_VERSION 2u

#define HQ_ZONE_FLAG_LOOP           (1u << 0)
#define HQ_ZONE_FLAG_ADPCM          (1u << 1)
#define HQ_ZONE_FLAG_FILTER         (1u << 2)
#define HQ_ZONE_FLAG_FILTER_VEL_NEG (1u << 3)

#define HQ_MAP_FLAG_DRUM    (1u << 0)

struct HqBankHeader
{
    u32 magic;
    u32 version;
    u32 numPresets;
    u32 numZones;
    u32 presetOffset;
    u32 zoneOffset;
    u32 sampleDataOffset;
    u32 totalSize;
};

struct HqPresetEntry
{
    u32 zoneStart;
    u32 zoneCount;
};

struct HqZoneEntry
{
    u8 keyLo;
    u8 keyHi;
    u8 velLo;
    u8 velHi;
    u16 flags;
    s16 loopPred;
    u8 loopStepIdx;
    u8 rootKey;
    u16 reserved;
    u32 sampleOffset;
    u32 sampleBytes;
    u32 lengthFrames;
    u32 loopStart;
    u32 loopEnd;
    float pitchScaleAtC4;
    float gain;
    s16 filterFcCents;
    s16 filterModCents;
    s16 filterVelCents;
    u16 filterQ_cB;
    u16 modEnvSustain;
    u16 filterReserved;
    float modEnvDecayCoeff;
};

struct HqMapEntry
{
    const struct WaveData *wav;
    u16 presetIndex;
    u8 flags;
    u8 drumKey;
    s8 transpose;
    float gain;
    float pitchScale;
};

_Static_assert(sizeof(struct HqBankHeader) == 32, "HqBankHeader binary layout mismatch");
_Static_assert(sizeof(struct HqPresetEntry) == 8, "HqPresetEntry binary layout mismatch");
_Static_assert(sizeof(struct HqZoneEntry) == 56, "HqZoneEntry binary layout mismatch");

void HqBank_Init(void);
void HqBank_InitFromMemory(const u8 *bankData, u32 bankSize, const struct HqMapEntry *map, u32 mapCount);
const struct HqMapEntry *HqBank_LookupWave(const struct WaveData *wav);
const struct HqZoneEntry *HqBank_SelectZone(u16 presetIndex, u8 key, u8 velocity);
const u8 *HqBank_GetSampleData(const struct HqZoneEntry *zone);
s16 HqBank_DecodeImaAdpcmNibble(u8 nibble, s16 *pred, s8 *stepIdx);

#endif // defined(PORTABLE) && defined(AUDIO_BACKEND_HQ)

#endif // GUARD_PLATFORM_AUDIO_HQ_BANK_H
