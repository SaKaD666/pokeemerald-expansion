#if defined(PORTABLE) && defined(AUDIO_BACKEND_HQ)

#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include "global.h"
#include "gba/m4a_internal.h"
#include "music_player.h"
#include "sound_mixer.h"
#include "mp2k_common.h"
#include "cgb_audio.h"
#include "platform/audio_config.h"
#include "platform/audio/hq_mixer.h"
#include "platform/audio/hq_reverb.h"
#include "platform/audio/hq_bank.h"

_Static_assert(sizeof(struct MixerSource) == sizeof(struct SoundChannel),
               "MixerSource / SoundChannel layout mismatch");
_Static_assert(sizeof(struct SoundMixerState) == sizeof(struct SoundInfo),
               "SoundMixerState / SoundInfo layout mismatch");
_Static_assert(offsetof(struct SoundMixerState, outBuffer) == offsetof(struct SoundInfo, pcmBuffer),
               "SoundMixerState.outBuffer / SoundInfo.pcmBuffer offset mismatch");

#define VCOUNT_VBLANK   160
#define TOTAL_SCANLINES 228

// Parallel per-channel state (preserves SoundChannel / MixerSource ABI untouched).
struct HqChannelState
{
    bool8 hasLooped;
    bool8 firstFrame;
    const struct HqMapEntry *mapEntry;
    const struct HqZoneEntry *zone;
    const u8 *sampleBytes;
    u32 decodedIdx;
    u32 curIdx;
    s16 ring[4];
    float modEnv;
    float fltZ1;
    float fltZ2;
    float prevGainL;
    float prevGainR;
};

struct CgbHqState
{
    const struct HqZoneEntry *zone;
    const struct HqMapEntry *entry;
    const u8 *sampleData;
    double pos;
    float curGainL;
    float curGainR;
    bool8 gainReady;
};

static struct HqChannelState sHqChans[MAX_SAMPLE_CHANNELS];
static struct CgbHqState sCgbHqChans[3];
static u32 sCgbHqLastTrigger[3];

extern struct MusicPlayerInfo gMPlayInfo_BGM;
extern const u8 gCgb3Vol[];
extern void cgb_audio_set_hq_mute_mask(u8 mask);
extern u32 cgb_hq_get_trigger_count(u8 ch);

static inline void ResetHqChan(struct HqChannelState *hqChan)
{
    hqChan->hasLooped = FALSE;
    hqChan->firstFrame = TRUE;
    hqChan->mapEntry = NULL;
    hqChan->zone = NULL;
    hqChan->sampleBytes = NULL;
    hqChan->decodedIdx = 0;
    hqChan->curIdx = 0;
    hqChan->ring[0] = 0;
    hqChan->ring[1] = 0;
    hqChan->ring[2] = 0;
    hqChan->ring[3] = 0;
    hqChan->modEnv = 0.0f;
    hqChan->fltZ1 = 0.0f;
    hqChan->fltZ2 = 0.0f;
    hqChan->prevGainL = 0.0f;
    hqChan->prevGainR = 0.0f;
}

static inline float Hermite4(float t, float y0, float y1, float y2, float y3)
{
    float c0 = y1;
    float c1 = 0.5f * (y2 - y0);
    float c2 = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
    float c3 = 0.5f * (y3 - y0) + 1.5f * (y1 - y2);
    return ((c3 * t + c2) * t + c1) * t + c0;
}

static inline s32 WrapSampleIndexForward(s32 idx, u32 wavSize, u32 loopStart, s32 loopLen)
{
    if (idx < (s32)wavSize)
        return idx;
    if (loopLen > 0)
        return (s32)(loopStart + ((u32)(idx - (s32)loopStart) % (u32)loopLen));
    return (s32)(wavSize - 1);
}

static inline s32 PrevSampleIndex(s32 idx, u32 wavSize, u32 loopStart, s32 loopLen, bool8 hasLooped)
{
    if (loopLen > 0 && hasLooped && idx <= (s32)loopStart)
        return (s32)(wavSize - 1);
    return (idx > 0) ? (idx - 1) : 0;
}

static inline s16 FetchNextHqDecodedSample(struct HqChannelState *hqChan)
{
    const struct HqZoneEntry *zone = hqChan->zone;
    const u32 length = zone->lengthFrames;
    const bool32 looped = (zone->flags & HQ_ZONE_FLAG_LOOP) && (zone->loopEnd > zone->loopStart) && (zone->loopEnd <= length);

    if (looped && hqChan->decodedIdx >= zone->loopEnd)
        hqChan->decodedIdx = zone->loopStart;

    if (hqChan->decodedIdx >= length)
        return hqChan->ring[3];

    const s16 *pcm = (const s16 *)hqChan->sampleBytes;
    s16 sample = pcm[hqChan->decodedIdx];
    hqChan->decodedIdx++;
    return sample;
}

static void ArmHqChannel(struct MixerSource *chan, struct HqChannelState *hqChan)
{
    // Skip Pokemon cries (BDPCM/reverse) and non-zero start offsets (keep native GBA fallback)
    if ((chan->type & 0x30) != 0 || chan->ct != 0 || chan->wav == NULL)
        return;

    const struct HqMapEntry *entry = HqBank_LookupWave(chan->wav);
    if (entry == NULL)
        return;

    u8 lookupKey;
    if (entry->flags & HQ_MAP_FLAG_DRUM)
    {
        lookupKey = entry->drumKey;
    }
    else
    {
        s32 k = (s32)chan->key + (s32)entry->transpose;
        if (chan->track != NULL)
            k += chan->track->keyShiftCalculated;
        if (k < 0)
            k = 0;
        else if (k > 127)
            k = 127;
        lookupKey = (u8)k;
    }

    const struct HqZoneEntry *zone = HqBank_SelectZone(entry->presetIndex, lookupKey, chan->velocity);
    if (zone == NULL || zone->lengthFrames == 0)
        return;

    const u8 *sampleBytes = HqBank_GetSampleData(zone);
    if (sampleBytes == NULL)
        return;

    hqChan->mapEntry = entry;
    hqChan->zone = zone;
    hqChan->sampleBytes = sampleBytes;
    hqChan->decodedIdx = 0;
    hqChan->curIdx = 0;
    hqChan->modEnv = 1.0f;
    hqChan->fltZ1 = 0.0f;
    hqChan->fltZ2 = 0.0f;

    s16 s0 = FetchNextHqDecodedSample(hqChan);
    s16 s1 = FetchNextHqDecodedSample(hqChan);
    s16 s2 = FetchNextHqDecodedSample(hqChan);
    hqChan->ring[0] = s0;
    hqChan->ring[1] = s0;
    hqChan->ring[2] = s1;
    hqChan->ring[3] = s2;
}

static void GenerateHqAudio(struct MixerSource *chan, struct HqChannelState *hqChan, struct WaveData2 *wav, float *outBuffer, u16 samplesPerFrame, float sampleRateReciprocal, signed envR, signed envL)
{
    const struct HqMapEntry *entry = hqChan->mapEntry;
    const struct HqZoneEntry *zone = hqChan->zone;
    const u32 length = zone->lengthFrames;
    const bool32 looped = (zone->flags & HQ_ZONE_FLAG_LOOP) && (zone->loopEnd > zone->loopStart) && (zone->loopEnd <= length);

    // Normalize 16-bit HQ sample [-32768..32767] to match 8-bit GBA [-128..127] / 32768.0f parity.
    const float zoneGain = zone->gain * entry->gain;
    const float gainR = ((float)envR * zoneGain) / (32768.0f * 256.0f);
    const float gainL = ((float)envL * zoneGain) / (32768.0f * 256.0f);

    float stepRate;
    if (chan->type & 8)
    {
        stepRate = zone->pitchScaleAtC4 * entry->pitchScale * sampleRateReciprocal;
    }
    else
    {
        float ratioFromC4 = (wav->freq != 0) ? (((float)chan->freq * 1024.0f) / (float)wav->freq) : 1.0f;
        stepRate = ratioFromC4 * zone->pitchScaleAtC4 * entry->pitchScale * sampleRateReciprocal;
    }

    // SF2 2-pole resonant low-pass filter (updated once per 60 Hz frame).
    // Always run continuously for filtered zones (never toggle ON/OFF mid-note while fltZ1/fltZ2 == 0,
    // which otherwise injects a zero-state click on frame 1..3 when modEnv crosses the bypass threshold).
    bool32 useFilter = FALSE;
    bool32 filterDynamic = FALSE;
    float b0 = 1.0f, b1 = 0.0f, b2 = 0.0f, a1 = 0.0f, a2 = 0.0f;
    float velFactor = 0.0f;
    float qLin = 0.70710678f;
    float maxFc = 0.45f / sampleRateReciprocal;
    float sus = 0.0f;
    float subDecay = 1.0f;
    if (zone->flags & HQ_ZONE_FLAG_FILTER)
    {
        float velNorm = (float)chan->velocity / 127.0f;
        if (velNorm > 1.0f)
            velNorm = 1.0f;
        velFactor = (zone->flags & HQ_ZONE_FLAG_FILTER_VEL_NEG) ? (1.0f - velNorm) : velNorm;
        qLin = 0.70710678f * powf(10.0f, (float)zone->filterQ_cB / 200.0f);
        if (qLin < 0.5f)
            qLin = 0.5f;
        else if (qLin > 10.0f)
            qLin = 10.0f;
        sus = 1.0f - ((float)zone->modEnvSustain / 1000.0f);
        filterDynamic = (zone->filterModCents != 0) && (fabsf(hqChan->modEnv - sus) > 1e-4f);
        subDecay = (samplesPerFrame > 0 && filterDynamic)
            ? powf(zone->modEnvDecayCoeff, 64.0f / (float)samplesPerFrame)
            : zone->modEnvDecayCoeff;

        float effCents = (float)zone->filterFcCents
                       + hqChan->modEnv * (float)zone->filterModCents
                       + velFactor * (float)zone->filterVelCents;
        if (effCents < 1500.0f)
            effCents = 1500.0f;
        else if (effCents > 13500.0f)
            effCents = 13500.0f;

        float fcHz = 8.176f * powf(2.0f, effCents / 1200.0f);
        if (fcHz < 20.0f)
            fcHz = 20.0f;
        else if (fcHz > maxFc)
            fcHz = maxFc;
        float w0 = 6.283185307f * fcHz * sampleRateReciprocal;
        float cosW0 = cosf(w0);
        float sinW0 = sinf(w0);
        float alpha = sinW0 / (2.0f * qLin);
        float invA0 = 1.0f / (1.0f + alpha);
        b0 = (1.0f - cosW0) * 0.5f * invA0;
        b1 = (1.0f - cosW0) * invA0;
        b2 = b0;
        a1 = (-2.0f * cosW0) * invA0;
        a2 = (1.0f - alpha) * invA0;
        useFilter = TRUE;

        if (!filterDynamic)
            hqChan->modEnv = sus + (hqChan->modEnv - sus) * zone->modEnvDecayCoeff;
    }

    float fltZ1 = hqChan->fltZ1;
    float fltZ2 = hqChan->fltZ2;
    float finePos = chan->fw;

    // Anti-click / anti-zipper gain ramp:
    // On note-on frame 0, ramp 0 -> target over 64 samples (~1.3 ms) to avoid attack clicks
    // while keeping crisp drum/piano transients. On subsequent frames, ramp smoothly over the frame.
    u16 rampLen = hqChan->firstFrame ? ((samplesPerFrame < 64) ? samplesPerFrame : 64) : samplesPerFrame;
    float curGainL = hqChan->prevGainL;
    float curGainR = hqChan->prevGainR;
    float dGainL = (rampLen > 0) ? ((gainL - curGainL) / (float)rampLen) : 0.0f;
    float dGainR = (rampLen > 0) ? ((gainR - curGainR) / (float)rampLen) : 0.0f;
    hqChan->firstFrame = FALSE;

    for (u16 i = 0; i < samplesPerFrame; i++, outBuffer += 2)
    {
        if (filterDynamic && i > 0 && (i & 63u) == 0u)
        {
            hqChan->modEnv = sus + (hqChan->modEnv - sus) * subDecay;
            float effCents = (float)zone->filterFcCents
                           + hqChan->modEnv * (float)zone->filterModCents
                           + velFactor * (float)zone->filterVelCents;
            if (effCents < 1500.0f)
                effCents = 1500.0f;
            else if (effCents > 13500.0f)
                effCents = 13500.0f;
            float fcHz = 8.176f * powf(2.0f, effCents / 1200.0f);
            if (fcHz < 20.0f)
                fcHz = 20.0f;
            else if (fcHz > maxFc)
                fcHz = maxFc;
            float w0 = 6.283185307f * fcHz * sampleRateReciprocal;
            float cosW0 = cosf(w0);
            float sinW0 = sinf(w0);
            float alpha = sinW0 / (2.0f * qLin);
            float invA0 = 1.0f / (1.0f + alpha);
            b0 = (1.0f - cosW0) * 0.5f * invA0;
            b1 = (1.0f - cosW0) * invA0;
            b2 = b0;
            a1 = (-2.0f * cosW0) * invA0;
            a2 = (1.0f - alpha) * invA0;
        }

        if (i < rampLen)
        {
            curGainL += dGainL;
            curGainR += dGainR;
        }
        else
        {
            curGainL = gainL;
            curGainR = gainR;
        }

        float sample = Hermite4(
            finePos,
            (float)hqChan->ring[0],
            (float)hqChan->ring[1],
            (float)hqChan->ring[2],
            (float)hqChan->ring[3]);

        if (useFilter)
        {
            float y = b0 * sample + fltZ1;
            fltZ1 = b1 * sample - a1 * y + fltZ2;
            fltZ2 = b2 * sample - a2 * y;
            sample = y;
        }

        outBuffer[1] += sample * curGainR;
        outBuffer[0] += sample * curGainL;

        finePos += stepRate;
        u32 step = (u32)finePos;
        if (step != 0)
        {
            finePos -= (float)step;
            for (u32 s = 0; s < step; s++)
            {
                hqChan->curIdx++;
                if (looped)
                {
                    if (hqChan->curIdx >= zone->loopEnd)
                    {
                        hqChan->curIdx = zone->loopStart;
                        hqChan->hasLooped = TRUE;
                    }
                }
                else if (hqChan->curIdx >= length)
                {
                    chan->status = 0;
                    ResetHqChan(hqChan);
                    return;
                }

                hqChan->ring[0] = hqChan->ring[1];
                hqChan->ring[1] = hqChan->ring[2];
                hqChan->ring[2] = hqChan->ring[3];
                hqChan->ring[3] = FetchNextHqDecodedSample(hqChan);
            }
        }
    }

    hqChan->prevGainL = gainL;
    hqChan->prevGainR = gainR;
    hqChan->fltZ1 = (!isfinite(fltZ1) || fabsf(fltZ1) < 1e-18f) ? 0.0f : fltZ1;
    hqChan->fltZ2 = (!isfinite(fltZ2) || fabsf(fltZ2) < 1e-18f) ? 0.0f : fltZ2;
    chan->fw = finePos;
}

static inline void GenerateAudio(struct SoundMixerState *mixer, struct MixerSource *chan, struct HqChannelState *hqChan, struct WaveData2 *wav, float *outBuffer, u16 samplesPerFrame, float sampleRateReciprocal);
static void SampleMixer(struct SoundMixerState *mixer, u32 scanlineLimit, u16 samplesPerFrame, float *outBuffer, u8 dmaCounter, u16 maxBufSize);
static inline bool32 TickEnvelope(struct MixerSource *chan, struct HqChannelState *hqChan, struct WaveData2 *wav);
static void GeneratePokemonSampleAudio(struct SoundMixerState *mixer, struct MixerSource *chan, struct HqChannelState *hqChan, s8 *current, float *outBuffer, u16 samplesPerFrame, float sampleRateReciprocal, s32 samplesLeftInWav, signed envR, signed envL, s32 loopLen);
static s8 DecodeBdPcmSample(struct MixerSource *chan, u32 current);

extern void CgbSound(void);

void HqAudio_Init(void)
{
    memset(sHqChans, 0, sizeof(sHqChans));
    memset(sCgbHqChans, 0, sizeof(sCgbHqChans));
    memset(sCgbHqLastTrigger, 0, sizeof(sCgbHqLastTrigger));
    cgb_audio_set_hq_mute_mask(0);
    HqReverb_Init();
    HqBank_Init();
}

void HqAudio_Clear(void)
{
    memset(sHqChans, 0, sizeof(sHqChans));
    memset(sCgbHqChans, 0, sizeof(sCgbHqChans));
    memset(sCgbHqLastTrigger, 0, sizeof(sCgbHqLastTrigger));
    cgb_audio_set_hq_mute_mask(0);
    HqReverb_Clear();
}

static bool8 IsCgbChanFromBgm(const struct CgbChannel *chan)
{
    if (chan == NULL || chan->track == NULL || gMPlayInfo_BGM.tracks == NULL)
        return FALSE;
    const struct MusicPlayerTrack *start = gMPlayInfo_BGM.tracks;
    const struct MusicPlayerTrack *end = start + gMPlayInfo_BGM.trackCount;
    return (chan->track >= start && chan->track < end);
}

static const struct HqMapEntry *GetActiveCgbHqEntry(u8 ch, const struct CgbChannel *chan)
{
    if (ch >= 3 || chan == NULL)
        return NULL;
    if (!(chan->statusFlags & SOUND_CHANNEL_SF_ON))
        return NULL;
    if (chan->envelopeVolume == 0)
        return NULL;
    if (ch == 0 && (chan->sweep & 0x70u) != 0 && (chan->sweep & 0x07u) != 0)
        return NULL;
    if (!IsCgbChanFromBgm(chan))
        return NULL;
    return HqBank_LookupCgb(chan->type, chan->wavePointer);
}

static u8 ComputeCgbHqMuteMask(void)
{
    u8 mask = 0;
    for (u8 ch = 0; ch < 3; ch++)
    {
        if (GetActiveCgbHqEntry(ch, &gCgbChans[ch]) != NULL)
            mask |= (u8)(1u << ch);
    }
    return mask;
}

static float ComputeCgbVolNorm(u8 ch, u8 envVol)
{
    if (ch == 2)
    {
        u8 nr32 = gCgb3Vol[envVol & 0x0Fu] & 0xE0u;
        switch (nr32)
        {
        case 0x20: return 1.00f;
        case 0x80: return 0.75f;
        case 0x40: return 0.50f;
        case 0x60: return 0.25f;
        default:   return 0.00f;
        }
    }
    return (float)(envVol & 0x0Fu) / 15.0f;
}

static void MixCgbHqChannels(float *outBuffer, u16 samplesPerFrame, float sampleRateReciprocal)
{
    for (u8 ch = 0; ch < 3; ch++)
    {
        const struct CgbChannel *cgb = &gCgbChans[ch];
        struct CgbHqState *hqChan = &sCgbHqChans[ch];
        const struct HqMapEntry *entry = GetActiveCgbHqEntry(ch, cgb);
        if (entry == NULL)
        {
            memset(hqChan, 0, sizeof(*hqChan));
            continue;
        }

        u32 timer = cgb->frequency & 0x7FFu;
        if (timer >= 2048u)
        {
            memset(hqChan, 0, sizeof(*hqChan));
            continue;
        }

        float freqHz = 131072.0f / (float)(2048u - timer);
        if (!isfinite(freqHz) || freqHz <= 16.0f || freqHz >= 20000.0f)
        {
            memset(hqChan, 0, sizeof(*hqChan));
            continue;
        }

        float transposeScale = powf(2.0f, (float)entry->transpose / 12.0f);
        float effFreqHz = freqHz * transposeScale;
        float ratioFromC4 = effFreqHz / 261.625565f;
        s32 midiKey = (s32)lroundf(60.0f + 12.0f * log2f(ratioFromC4));
        if (midiKey < 0)
            midiKey = 0;
        else if (midiKey > 127)
            midiKey = 127;

        u8 vel = cgb->velocity ? cgb->velocity : 100;
        const struct HqZoneEntry *zone = HqBank_SelectZone(entry->presetIndex, (u8)midiKey, vel);
        const u8 *pcmBytes = (zone != NULL) ? HqBank_GetSampleData(zone) : NULL;
        if (zone == NULL || pcmBytes == NULL || zone->lengthFrames == 0)
        {
            memset(hqChan, 0, sizeof(*hqChan));
            continue;
        }

        u32 trigCount = cgb_hq_get_trigger_count(ch);
        if (trigCount != sCgbHqLastTrigger[ch] || hqChan->zone != zone)
        {
            sCgbHqLastTrigger[ch] = trigCount;
            memset(hqChan, 0, sizeof(*hqChan));
            hqChan->zone = zone;
            hqChan->entry = entry;
            hqChan->sampleData = pcmBytes;
            hqChan->pos = 0.0;
            hqChan->gainReady = FALSE;
        }

        const bool8 looped = (zone->flags & HQ_ZONE_FLAG_LOOP) && (zone->loopEnd > zone->loopStart) && (zone->loopEnd <= zone->lengthFrames);
        const u32 endFrame = looped ? zone->loopEnd : zone->lengthFrames;
        const u32 loopLen = looped ? (zone->loopEnd - zone->loopStart) : 0u;
        const s16 *pcm = (const s16 *)pcmBytes;

        float volNorm = ComputeCgbVolNorm(ch, cgb->envelopeVolume);
        float panL = (cgb->pan & (cgb->panMask & 0xF0u)) ? 1.0f : 0.0f;
        float panR = (cgb->pan & (cgb->panMask & 0x0Fu)) ? 1.0f : 0.0f;
        float targetL = (panL * volNorm * entry->gain * zone->gain) / 32768.0f;
        float targetR = (panR * volNorm * entry->gain * zone->gain) / 32768.0f;

        if (!hqChan->gainReady)
        {
            hqChan->curGainL = targetL;
            hqChan->curGainR = targetR;
            hqChan->gainReady = TRUE;
        }
        float invFrames = (samplesPerFrame > 0) ? (1.0f / (float)samplesPerFrame) : 1.0f;
        float stepGainL = (targetL - hqChan->curGainL) * invFrames;
        float stepGainR = (targetR - hqChan->curGainR) * invFrames;
        float gL = hqChan->curGainL;
        float gR = hqChan->curGainR;

        double step = (double)(zone->pitchScaleAtC4 * ratioFromC4 * sampleRateReciprocal);
        double pos = hqChan->pos;
        float *dst = outBuffer;

        for (u16 i = 0; i < samplesPerFrame; i++, dst += 2)
        {
            if (pos >= (double)endFrame)
            {
                if (looped && loopLen > 0)
                    pos = (double)zone->loopStart + fmod(pos - (double)zone->loopStart, (double)loopLen);
                else
                    break;
            }
            u32 idx0 = (u32)pos;
            float frac = (float)(pos - (double)idx0);
            u32 idx1 = idx0 + 1u;
            if (idx1 >= endFrame)
                idx1 = looped ? zone->loopStart : (endFrame - 1u);

            float s0 = (float)pcm[idx0];
            float s1 = (float)pcm[idx1];
            float samp = s0 + (s1 - s0) * frac;

            dst[0] += samp * gL;
            dst[1] += samp * gR;
            gL += stepGainL;
            gR += stepGainR;
            pos += step;
        }

        hqChan->pos = pos;
        hqChan->curGainL = targetL;
        hqChan->curGainR = targetR;
    }
}

void CgbMixerFrame(void)
{
    struct SoundMixerState *mixer = (struct SoundMixerState *)SOUND_INFO_PTR;
    CgbSound();
    cgb_audio_set_hq_mute_mask(ComputeCgbHqMuteMask());
    cgb_audio_generate((u16)mixer->samplesPerFrame);
}

void RunMixerFrame(void)
{
    struct SoundMixerState *mixer = (struct SoundMixerState *)SOUND_INFO_PTR;

    if (mixer->lockStatus != MIXER_UNLOCKED)
        return;
    mixer->lockStatus = MIXER_LOCKED;

    u32 maxScanlines = mixer->maxScanlines;
    if (mixer->maxScanlines != 0)
    {
        u32 vcount = REG_VCOUNT;
        maxScanlines += vcount;
        if (vcount < VCOUNT_VBLANK)
            maxScanlines += TOTAL_SCANLINES;
    }

    if (mixer->firstPlayerFunc != NULL)
        mixer->firstPlayerFunc(mixer->firstPlayer);

    mixer->cgbMixerFunc();

    s32 samplesPerFrame = mixer->samplesPerFrame;
    float *outBuffer = mixer->outBuffer;
    s32 dmaCounter = mixer->dmaCounter;

    if (dmaCounter > 1)
        outBuffer += samplesPerFrame * (mixer->framesPerDmaCycle - (dmaCounter - 1)) * 2;

    SampleMixer(mixer, maxScanlines, samplesPerFrame, outBuffer, dmaCounter, MIXED_AUDIO_BUFFER_SIZE);
}

static void SampleMixer(struct SoundMixerState *mixer, u32 scanlineLimit, u16 samplesPerFrame, float *outBuffer, u8 dmaCounter, u16 maxBufSize)
{
    (void)dmaCounter;
    (void)maxBufSize;

    memset(outBuffer, 0, (size_t)samplesPerFrame * 2 * sizeof(float));

    float sampleRateReciprocal = mixer->sampleRateReciprocal;
    sf8 numChans = mixer->numChans;
    if (numChans > MAX_SAMPLE_CHANNELS)
        numChans = MAX_SAMPLE_CHANNELS;
    struct MixerSource *chan = mixer->chans;

    for (int i = 0; i < numChans; i++, chan++)
    {
        struct WaveData2 *wav = (struct WaveData2 *)chan->wav;

        if (scanlineLimit != 0)
        {
            uf16 vcount = REG_VCOUNT;
            if (vcount < VCOUNT_VBLANK)
                vcount += TOTAL_SCANLINES;
            if (vcount >= scanlineLimit)
                goto applyReverb;
        }

        if (TickEnvelope(chan, &sHqChans[i], wav))
            GenerateAudio(mixer, chan, &sHqChans[i], wav, outBuffer, samplesPerFrame, sampleRateReciprocal);
    }

applyReverb:
    MixCgbHqChannels(outBuffer, samplesPerFrame, sampleRateReciprocal);
    HqReverb_Process(outBuffer, samplesPerFrame, mixer->reverb);
    mixer->lockStatus = MIXER_UNLOCKED;
}

static inline bool32 TickEnvelope(struct MixerSource *chan, struct HqChannelState *hqChan, struct WaveData2 *wav)
{
    u8 status = chan->status;
    if ((status & 0xC7) == 0)
    {
        ResetHqChan(hqChan);
        return FALSE;
    }

    u8 env = 0;
    if ((status & 0x80) == 0)
    {
        env = chan->envelopeVol;

        if (status & 4)
        {
            // Match real GBA M4A (m4a_1.s): hold envelope at echoVol while counting down echoLen.
            if (chan->echoLen == 0 || --chan->echoLen == 0)
            {
                chan->status = 0;
                ResetHqChan(hqChan);
                return FALSE;
            }
            return TRUE;
        }
        else if (status & 0x40)
        {
            chan->envelopeVol = env * chan->release / 256U;
            u8 echoVol = chan->echoVol;
            if (chan->envelopeVol > echoVol)
            {
                return TRUE;
            }
            else if (echoVol == 0)
            {
                chan->status = 0;
                ResetHqChan(hqChan);
                return FALSE;
            }
            else
            {
                chan->envelopeVol = echoVol;
                chan->status |= 4;
                return TRUE;
            }
        }

        switch (status & 3)
        {
        uf16 newEnv;
        case 2:
            chan->envelopeVol = env * chan->decay / 256U;
            {
                u8 sustain = chan->sustain;
                if (chan->envelopeVol <= sustain && sustain == 0)
                {
                    if (chan->echoVol == 0)
                    {
                        chan->status = 0;
                        ResetHqChan(hqChan);
                        return FALSE;
                    }
                    else
                    {
                        chan->envelopeVol = chan->echoVol;
                        chan->status |= 4;
                        return TRUE;
                    }
                }
                else if (chan->envelopeVol <= sustain)
                {
                    chan->envelopeVol = sustain;
                    --chan->status;
                }
            }
            break;
        case 3:
        attack:
            newEnv = env + chan->attack;
            if (newEnv > 0xFF)
            {
                chan->envelopeVol = 0xFF;
                --chan->status;
            }
            else
            {
                chan->envelopeVol = newEnv;
            }
            break;
        case 1:
        default:
            break;
        }

        return TRUE;
    }
    else if (status & 0x40)
    {
        chan->status = 0;
        ResetHqChan(hqChan);
        return FALSE;
    }
    else
    {
        ResetHqChan(hqChan);
        if (wav == NULL || wav->size == 0)
        {
            chan->status = 0;
            return FALSE;
        }
#ifdef POKEMON_EXTENSIONS
        if (chan->ct >= wav->size)
        {
            chan->status = 0;
            return FALSE;
        }
        ArmHqChannel(chan, hqChan);
        chan->current = wav->data + chan->ct;
        chan->ct = wav->size - chan->ct;
#else
        ArmHqChannel(chan, hqChan);
        chan->current = wav->data;
        chan->ct = wav->size;
#endif
        chan->status = 3;
        chan->fw = 0;
        chan->envelopeVol = 0;
        if (wav->loopFlags & 0xC0)
            chan->status |= 0x10;
        goto attack;
    }
}

static inline void GenerateAudio(struct SoundMixerState *mixer, struct MixerSource *chan, struct HqChannelState *hqChan, struct WaveData2 *wav, float *outBuffer, u16 samplesPerFrame, float sampleRateReciprocal)
{
    if (wav == NULL || chan->wav == NULL || chan->current == NULL || wav->size == 0 || chan->ct <= 0)
    {
        chan->status = 0;
        ResetHqChan(hqChan);
        return;
    }
    uf8 v = chan->envelopeVol * (mixer->masterVol + 1) / 16U;
    chan->envelopeVolR = chan->rightVol * v / 256U;
    chan->envelopeVolL = chan->leftVol * v / 256U;

    signed envR = chan->envelopeVolR;
    signed envL = chan->envelopeVolL;

    if (hqChan->zone != NULL)
    {
        GenerateHqAudio(chan, hqChan, wav, outBuffer, samplesPerFrame, sampleRateReciprocal, envR, envL);
        return;
    }

    s32 loopLen = 0;
    u32 loopStartIdx = 0;
    if ((chan->status & 0x10) && wav->size > wav->loopStart)
    {
        loopStartIdx = wav->loopStart;
        loopLen = (s32)(wav->size - wav->loopStart);
    }
    s32 samplesLeftInWav = chan->ct;
    s8 *current = chan->current;
#ifdef POKEMON_EXTENSIONS
    if (chan->type & 0x30)
    {
        GeneratePokemonSampleAudio(mixer, chan, hqChan, current, outBuffer, samplesPerFrame, sampleRateReciprocal, samplesLeftInWav, envR, envL, loopLen);
    }
    else
#endif
    {
        const s8 *data = wav->data;
        const u32 wavSize = wav->size;
        const float gainR = (float)envR / 32768.0f;
        const float gainL = (float)envL / 32768.0f;
        float finePos = chan->fw;
        // On GBA hardware (SOUND_MODE_FREQ_13379), TONEDATA_TYPE_FIX (bit 3) plays 1:1 at 13379 Hz
        // without pitch transposition. Resample from GBA_NATIVE_MIXER_RATE to output sampleRate (48 kHz).
        float romSamplesPerOutputSample = (chan->type & 8)
            ? (GBA_NATIVE_MIXER_RATE * sampleRateReciprocal)
            : (chan->freq * sampleRateReciprocal);

        s32 idx = (s32)(current - data);
        if (idx < 0 || idx >= (s32)wavSize)
        {
            chan->status = 0;
            ResetHqChan(hqChan);
            return;
        }

        bool8 hasLooped = hqChan->hasLooped;
        float y0 = (float)data[PrevSampleIndex(idx, wavSize, loopStartIdx, loopLen, hasLooped)];
        float y1 = (float)data[idx];
        float y2 = (float)data[WrapSampleIndexForward(idx + 1, wavSize, loopStartIdx, loopLen)];
        float y3 = (float)data[WrapSampleIndexForward(idx + 2, wavSize, loopStartIdx, loopLen)];

        u16 rampLen = hqChan->firstFrame ? ((samplesPerFrame < 64) ? samplesPerFrame : 64) : samplesPerFrame;
        float curGainL = hqChan->prevGainL;
        float curGainR = hqChan->prevGainR;
        float dGainL = (rampLen > 0) ? ((gainL - curGainL) / (float)rampLen) : 0.0f;
        float dGainR = (rampLen > 0) ? ((gainR - curGainR) / (float)rampLen) : 0.0f;
        hqChan->firstFrame = FALSE;

        for (u16 i = 0; i < samplesPerFrame; i++, outBuffer += 2)
        {
            if (i < rampLen)
            {
                curGainL += dGainL;
                curGainR += dGainR;
            }
            else
            {
                curGainL = gainL;
                curGainR = gainR;
            }

            float sample = Hermite4(finePos, y0, y1, y2, y3);

            outBuffer[1] += sample * curGainR;
            outBuffer[0] += sample * curGainL;

            finePos += romSamplesPerOutputSample;
            u32 step = (u32)finePos;
            if (step != 0)
            {
                finePos -= (float)step;
                samplesLeftInWav -= (s32)step;
                if (samplesLeftInWav <= 0)
                {
                    if (loopLen > 0)
                    {
                        u32 overshoot = (u32)(-samplesLeftInWav);
                        overshoot %= (u32)loopLen;
                        idx = (s32)(loopStartIdx + overshoot);
                        samplesLeftInWav = loopLen - (s32)overshoot;
                        hasLooped = TRUE;
                    }
                    else
                    {
                        chan->status = 0;
                        ResetHqChan(hqChan);
                        return;
                    }
                }
                else
                {
                    idx += (s32)step;
                    if (idx >= (s32)wavSize)
                        idx = (s32)(wavSize - 1);
                }

                y0 = (float)data[PrevSampleIndex(idx, wavSize, loopStartIdx, loopLen, hasLooped)];
                y1 = (float)data[idx];
                y2 = (float)data[WrapSampleIndexForward(idx + 1, wavSize, loopStartIdx, loopLen)];
                y3 = (float)data[WrapSampleIndexForward(idx + 2, wavSize, loopStartIdx, loopLen)];
            }
        }

        hqChan->prevGainL = gainL;
        hqChan->prevGainR = gainR;
        hqChan->hasLooped = hasLooped;
        chan->fw = finePos;
        chan->ct = samplesLeftInWav;
        chan->current = (s8 *)(data + idx);
    }
}

static void GeneratePokemonSampleAudio(struct SoundMixerState *mixer, struct MixerSource *chan, struct HqChannelState *hqChan, s8 *current, float *outBuffer, u16 samplesPerFrame, float sampleRateReciprocal, s32 samplesLeftInWav, signed envR, signed envL, s32 loopLen)
{
    (void)mixer;
    struct WaveData *wav = chan->wav;
    if (wav == NULL || current == NULL || wav->size == 0)
    {
        chan->status = 0;
        ResetHqChan(hqChan);
        return;
    }
    const u32 wavSize = wav->size;
    const u32 loopStartIdx = wav->loopStart;
    const float gainR = (float)envR / 32768.0f;
    const float gainL = (float)envL / 32768.0f;

    float finePos = chan->fw;
    if ((chan->status & 0x20) == 0)
    {
        chan->status |= 0x20;
        if (chan->type & 0x10)
        {
            s8 *waveEnd = wav->data + wavSize;
            current = wav->data + (waveEnd - current);
            chan->current = current;
        }
        if (wav->type != 0)
        {
            current -= (uintptr_t)&wav->data;
            chan->current = current;
        }
    }
    float romSamplesPerOutputSample = (chan->type & 8)
        ? (GBA_NATIVE_MIXER_RATE * sampleRateReciprocal)
        : (chan->freq * sampleRateReciprocal);

    if (wav->type != 0)
    {
        chan->blockCount = 0xFF000000;
        if (chan->type & 0x10)
        {
            s32 idx = (s32)((intptr_t)current - 1);
            if (idx < 0 || idx >= (s32)wavSize)
            {
                chan->status = 0;
                ResetHqChan(hqChan);
                return;
            }
            float y0 = (float)DecodeBdPcmSample(chan, (u32)((idx + 1 < (s32)wavSize) ? (idx + 1) : idx));
            float y1 = (float)DecodeBdPcmSample(chan, (u32)idx);
            float y2 = (float)DecodeBdPcmSample(chan, (u32)((idx > 0) ? (idx - 1) : 0));
            float y3 = (float)DecodeBdPcmSample(chan, (u32)((idx > 1) ? (idx - 2) : 0));

            for (u16 i = 0; i < samplesPerFrame; i++, outBuffer += 2)
            {
                float sample = Hermite4(finePos, y0, y1, y2, y3);

                outBuffer[1] += sample * gainR;
                outBuffer[0] += sample * gainL;

                finePos += romSamplesPerOutputSample;
                s32 step = (s32)finePos;
                if (step != 0)
                {
                    finePos -= (float)step;
                    samplesLeftInWav -= step;
                    idx -= step;
                    if (samplesLeftInWav <= 0 || idx < 0)
                    {
                        chan->status = 0;
                        ResetHqChan(hqChan);
                        return;
                    }
                    y0 = (float)DecodeBdPcmSample(chan, (u32)((idx + 1 < (s32)wavSize) ? (idx + 1) : idx));
                    y1 = (float)DecodeBdPcmSample(chan, (u32)idx);
                    y2 = (float)DecodeBdPcmSample(chan, (u32)((idx > 0) ? (idx - 1) : 0));
                    y3 = (float)DecodeBdPcmSample(chan, (u32)((idx > 1) ? (idx - 2) : 0));
                }
            }

            chan->fw = finePos;
            chan->ct = samplesLeftInWav;
            chan->current = (s8 *)(intptr_t)(idx + 1);
        }
        else
        {
            s32 idx = (s32)(uintptr_t)current;
            if (idx < 0 || idx >= (s32)wavSize)
            {
                chan->status = 0;
                ResetHqChan(hqChan);
                return;
            }
            bool8 hasLooped = hqChan->hasLooped;
            float y0 = (float)DecodeBdPcmSample(chan, (u32)PrevSampleIndex(idx, wavSize, loopStartIdx, loopLen, hasLooped));
            float y1 = (float)DecodeBdPcmSample(chan, (u32)idx);
            float y2 = (float)DecodeBdPcmSample(chan, (u32)WrapSampleIndexForward(idx + 1, wavSize, loopStartIdx, loopLen));
            float y3 = (float)DecodeBdPcmSample(chan, (u32)WrapSampleIndexForward(idx + 2, wavSize, loopStartIdx, loopLen));

            for (u16 i = 0; i < samplesPerFrame; i++, outBuffer += 2)
            {
                float sample = Hermite4(finePos, y0, y1, y2, y3);

                outBuffer[1] += sample * gainR;
                outBuffer[0] += sample * gainL;

                finePos += romSamplesPerOutputSample;
                u32 step = (u32)finePos;
                if (step != 0)
                {
                    finePos -= (float)step;
                    samplesLeftInWav -= (s32)step;
                    if (samplesLeftInWav <= 0)
                    {
                        if (loopLen > 0)
                        {
                            u32 overshoot = (u32)(-samplesLeftInWav) % (u32)loopLen;
                            idx = (s32)(loopStartIdx + overshoot);
                            samplesLeftInWav = loopLen - (s32)overshoot;
                            hasLooped = TRUE;
                        }
                        else
                        {
                            chan->status = 0;
                            ResetHqChan(hqChan);
                            return;
                        }
                    }
                    else
                    {
                        idx += (s32)step;
                        if (idx >= (s32)wavSize)
                            idx = (s32)(wavSize - 1);
                    }
                    y0 = (float)DecodeBdPcmSample(chan, (u32)PrevSampleIndex(idx, wavSize, loopStartIdx, loopLen, hasLooped));
                    y1 = (float)DecodeBdPcmSample(chan, (u32)idx);
                    y2 = (float)DecodeBdPcmSample(chan, (u32)WrapSampleIndexForward(idx + 1, wavSize, loopStartIdx, loopLen));
                    y3 = (float)DecodeBdPcmSample(chan, (u32)WrapSampleIndexForward(idx + 2, wavSize, loopStartIdx, loopLen));
                }
            }

            hqChan->hasLooped = hasLooped;
            chan->fw = finePos;
            chan->ct = samplesLeftInWav;
            chan->current = (s8 *)(uintptr_t)idx;
        }
    }
    else if (chan->type & 0x10)
    {
        const s8 *data = wav->data;
        s32 idx = (s32)(current - data) - 1;
        if (idx < 0 || idx >= (s32)wavSize)
        {
            chan->status = 0;
            ResetHqChan(hqChan);
            return;
        }
        float y0 = (float)data[(idx + 1 < (s32)wavSize) ? (idx + 1) : idx];
        float y1 = (float)data[idx];
        float y2 = (float)data[(idx > 0) ? (idx - 1) : 0];
        float y3 = (float)data[(idx > 1) ? (idx - 2) : 0];

        for (u16 i = 0; i < samplesPerFrame; i++, outBuffer += 2)
        {
            float sample = Hermite4(finePos, y0, y1, y2, y3);

            outBuffer[1] += sample * gainR;
            outBuffer[0] += sample * gainL;

            finePos += romSamplesPerOutputSample;
            s32 step = (s32)finePos;
            if (step != 0)
            {
                finePos -= (float)step;
                samplesLeftInWav -= step;
                idx -= step;
                if (samplesLeftInWav <= 0 || idx < 0)
                {
                    chan->status = 0;
                    ResetHqChan(hqChan);
                    return;
                }
                y0 = (float)data[(idx + 1 < (s32)wavSize) ? (idx + 1) : idx];
                y1 = (float)data[idx];
                y2 = (float)data[(idx > 0) ? (idx - 1) : 0];
                y3 = (float)data[(idx > 1) ? (idx - 2) : 0];
            }
        }

        chan->fw = finePos;
        chan->ct = samplesLeftInWav;
        chan->current = (s8 *)(data + idx + 1);
    }
}

static s8 sBdPcmBlockBuffer[64];
extern const s8 gDeltaEncodingTable[];

static const struct WaveData *sLastBdPcmWav = NULL;
static u32 sLastBdPcmBlock = UINT32_MAX;

static s8 DecodeBdPcmSample(struct MixerSource *chan, u32 current)
{
    u32 blockOffset = current >> 6;
    u8 *blockPtr;
    u32 i;

    if (chan->wav == NULL || current >= chan->wav->size)
        return 0;

    if (sLastBdPcmWav != chan->wav || sLastBdPcmBlock != blockOffset)
    {
        s32 s;
        u32 blockStartSample = blockOffset << 6;
        u32 samplesInBlock = chan->wav->size - blockStartSample;
        if (samplesInBlock > 64)
            samplesInBlock = 64;

        chan->blockCount = blockOffset;
        sLastBdPcmWav = chan->wav;
        sLastBdPcmBlock = blockOffset;

        blockPtr = (u8 *)(chan->wav->data + blockOffset * 0x21);
        sBdPcmBlockBuffer[0] = s = (s8)*blockPtr++;
        if (samplesInBlock > 1)
            sBdPcmBlockBuffer[1] = s += gDeltaEncodingTable[*blockPtr++ & 0xF];
        else
            sBdPcmBlockBuffer[1] = 0;

        for (i = 2; i < 64; i += 2)
        {
            if (i < samplesInBlock)
            {
                u32 temp = *blockPtr++;
                sBdPcmBlockBuffer[i] = s += gDeltaEncodingTable[temp >> 4];
                sBdPcmBlockBuffer[i + 1] = (i + 1 < samplesInBlock) ? (s += gDeltaEncodingTable[temp & 0xF]) : 0;
            }
            else
            {
                sBdPcmBlockBuffer[i] = 0;
                sBdPcmBlockBuffer[i + 1] = 0;
            }
        }
    }
    return sBdPcmBlockBuffer[current & 63];
}

#endif // defined(PORTABLE) && defined(AUDIO_BACKEND_HQ)
