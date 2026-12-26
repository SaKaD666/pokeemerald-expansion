#if defined(PORTABLE) && defined(AUDIO_BACKEND_HQ)

#include <stddef.h>
#include <stdio.h>
#include "global.h"
#include "gba/m4a_internal.h"
#include "music_player.h"
#include "sound_mixer.h"
#include "mp2k_common.h"
#include "cgb_audio.h"
#include "platform/audio/hq_mixer.h"

_Static_assert(sizeof(struct MixerSource) == sizeof(struct SoundChannel),
               "MixerSource / SoundChannel layout mismatch");
_Static_assert(sizeof(struct SoundMixerState) == sizeof(struct SoundInfo),
               "SoundMixerState / SoundInfo layout mismatch");
_Static_assert(offsetof(struct SoundMixerState, outBuffer) == offsetof(struct SoundInfo, pcmBuffer),
               "SoundMixerState.outBuffer / SoundInfo.pcmBuffer offset mismatch");

#define VCOUNT_VBLANK 160
#define TOTAL_SCANLINES 228

static inline void GenerateAudio(struct SoundMixerState *mixer, struct MixerSource *chan, struct WaveData2 *wav, float *outBuffer, u16 samplesPerFrame, float sampleRateReciprocal);
static void SampleMixer(struct SoundMixerState *mixer, u32 scanlineLimit, u16 samplesPerFrame, float *outBuffer, u8 dmaCounter, u16 maxBufSize);
static inline bool32 TickEnvelope(struct MixerSource *chan, struct WaveData2 *wav);
static void GeneratePokemonSampleAudio(struct SoundMixerState *mixer, struct MixerSource *chan, s8 *current, float *outBuffer, u16 samplesPerFrame, float sampleRateReciprocal, s32 samplesLeftInWav, signed envR, signed envL, s32 loopLen);
static s8 DecodeBdPcmSample(struct MixerSource *chan, u32 current);

extern void CgbSound(void);

void HqAudio_Init(void)
{
}

void HqAudio_Clear(void)
{
}

void CgbMixerFrame(void)
{
    struct SoundMixerState *mixer = (struct SoundMixerState *)SOUND_INFO_PTR;
    CgbSound();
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
    (void)maxBufSize;
    u32 reverb = mixer->reverb;
    if (reverb)
    {
        float *tmp1 = outBuffer;
        float *tmp2;
        if (dmaCounter == 2)
            tmp2 = mixer->outBuffer;
        else
            tmp2 = outBuffer + samplesPerFrame * 2;

        uf16 i = 0;
        do
        {
            float s = tmp1[0] + tmp1[1] + tmp2[0] + tmp2[1];
            s *= ((float)reverb / 512.0f);
            tmp1[0] = tmp1[1] = s;
            tmp1 += 2;
            tmp2 += 2;
        }
        while (++i < samplesPerFrame);
    }
    else
    {
        for (int i = 0; i < samplesPerFrame; i++)
        {
            float *dst = &outBuffer[i * 2];
            dst[1] = dst[0] = 0.0f;
        }
    }

    float sampleRateReciprocal = mixer->sampleRateReciprocal;
    sf8 numChans = mixer->numChans;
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
                goto returnEarly;
        }

        if (TickEnvelope(chan, wav))
            GenerateAudio(mixer, chan, wav, outBuffer, samplesPerFrame, sampleRateReciprocal);
    }

returnEarly:
    mixer->lockStatus = MIXER_UNLOCKED;
}

static inline bool32 TickEnvelope(struct MixerSource *chan, struct WaveData2 *wav)
{
    u8 status = chan->status;
    if ((status & 0xC7) == 0)
        return FALSE;

    u8 env = 0;
    if ((status & 0x80) == 0)
    {
        env = chan->envelopeVol;

        if (status & 4)
        {
            --chan->echoVol;
            if (chan->echoVol <= 0)
            {
                chan->status = 0;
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
                return FALSE;
            }
            else
            {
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
                        return FALSE;
                    }
                    else
                    {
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
        return FALSE;
    }
    else
    {
        chan->status = 3;
#ifdef POKEMON_EXTENSIONS
        chan->current = wav->data + chan->ct;
        chan->ct = wav->size - chan->ct;
#else
        chan->current = wav->data;
        chan->ct = wav->size;
#endif
        chan->fw = 0;
        chan->envelopeVol = 0;
        if (wav->loopFlags & 0xC0)
            chan->status |= 0x10;
        goto attack;
    }
}

static inline void GenerateAudio(struct SoundMixerState *mixer, struct MixerSource *chan, struct WaveData2 *wav, float *outBuffer, u16 samplesPerFrame, float sampleRateReciprocal)
{
    if (wav == NULL || chan->wav == NULL || chan->current == NULL || wav->size == 0 || chan->ct <= 0)
    {
        chan->status = 0;
        return;
    }
    uf8 v = chan->envelopeVol * (mixer->masterVol + 1) / 16U;
    chan->envelopeVolR = chan->rightVol * v / 256U;
    chan->envelopeVolL = chan->leftVol * v / 256U;

    s32 loopLen = 0;
    s8 *loopStart = NULL;
    if ((chan->status & 0x10) && wav->size > wav->loopStart)
    {
        loopStart = wav->data + wav->loopStart;
        loopLen = (s32)(wav->size - wav->loopStart);
    }
    s32 samplesLeftInWav = chan->ct;
    s8 *current = chan->current;
    signed envR = chan->envelopeVolR;
    signed envL = chan->envelopeVolL;
#ifdef POKEMON_EXTENSIONS
    if (chan->type & 0x30)
    {
        GeneratePokemonSampleAudio(mixer, chan, current, outBuffer, samplesPerFrame, sampleRateReciprocal, samplesLeftInWav, envR, envL, loopLen);
    }
    else
#endif
    if (chan->type & 8)
    {
        for (u16 i = 0; i < samplesPerFrame; i++, outBuffer += 2)
        {
            if (samplesLeftInWav <= 0)
            {
                if (loopLen > 0)
                {
                    samplesLeftInWav = loopLen;
                    current = loopStart;
                }
                else
                {
                    chan->status = 0;
                    return;
                }
            }
            sf8 c = *(current++);

            outBuffer[1] += (c * envR) / 32768.0f;
            outBuffer[0] += (c * envL) / 32768.0f;
            if (--samplesLeftInWav <= 0)
            {
                samplesLeftInWav = loopLen;
                if (loopLen > 0)
                {
                    current = loopStart;
                }
                else
                {
                    chan->status = 0;
                    return;
                }
            }
        }

        chan->ct = samplesLeftInWav;
        chan->current = current;
    }
    else
    {
        float finePos = chan->fw;
        float romSamplesPerOutputSample = chan->freq * sampleRateReciprocal;

        sf16 b = current[0];
        sf16 m = (samplesLeftInWav > 1) ? (current[1] - b) : 0;
        current += 1;

        for (u16 i = 0; i < samplesPerFrame; i++, outBuffer += 2)
        {
            float sample = (finePos * m) + b;

            outBuffer[1] += (sample * envR) / 32768.0f;
            outBuffer[0] += (sample * envL) / 32768.0f;

            finePos += romSamplesPerOutputSample;
            u32 newCoarsePos = finePos;
            if (newCoarsePos != 0)
            {
                finePos -= (int)finePos;
                samplesLeftInWav -= newCoarsePos;
                if (samplesLeftInWav <= 0)
                {
                    if (loopLen > 0)
                    {
                        current = loopStart;
                        newCoarsePos = -samplesLeftInWav;
                        samplesLeftInWav += loopLen;
                        while (samplesLeftInWav <= 0)
                        {
                            newCoarsePos -= loopLen;
                            samplesLeftInWav += loopLen;
                        }
                        b = current[newCoarsePos];
                        m = current[newCoarsePos + 1] - b;
                        current += newCoarsePos + 1;
                    }
                    else
                    {
                        chan->status = 0;
                        return;
                    }
                }
                else
                {
                    b = current[newCoarsePos - 1];
                    m = current[newCoarsePos] - b;
                    current += newCoarsePos;
                }
            }
        }

        chan->fw = finePos;
        chan->ct = samplesLeftInWav;
        chan->current = current - 1;
    }
}

static void GeneratePokemonSampleAudio(struct SoundMixerState *mixer, struct MixerSource *chan, s8 *current, float *outBuffer, u16 samplesPerFrame, float sampleRateReciprocal, s32 samplesLeftInWav, signed envR, signed envL, s32 loopLen)
{
    (void)mixer;
    struct WaveData *wav = chan->wav;
    if (wav == NULL || current == NULL)
    {
        chan->status = 0;
        return;
    }
    float finePos = chan->fw;
    if ((chan->status & 0x20) == 0)
    {
        chan->status |= 0x20;
        if (chan->type & 0x10)
        {
            s8 *waveEnd = wav->data + wav->size;
            current = wav->data + (waveEnd - current);
            chan->current = current;
        }
        if (wav->type != 0)
        {
            current -= (uintptr_t)&wav->data;
            chan->current = current;
        }
    }
    float romSamplesPerOutputSample = (chan->type & 8) ? 1.0f : chan->freq * sampleRateReciprocal;
    if (wav->type != 0)
    {
        chan->blockCount = 0xFF000000;
        if (chan->type & 0x10)
        {
            current -= 1;
            if ((intptr_t)current < 0)
            {
                chan->status = 0;
                return;
            }
            sf16 b = DecodeBdPcmSample(chan, (uintptr_t)current);
            sf16 m = ((uintptr_t)current > 0) ? (DecodeBdPcmSample(chan, (uintptr_t)current - 1) - b) : 0;

            for (u16 i = 0; i < samplesPerFrame; i++, outBuffer += 2)
            {
                float sample = (finePos * m) + b;

                outBuffer[1] += (sample * envR) / 32768.0f;
                outBuffer[0] += (sample * envL) / 32768.0f;

                finePos += romSamplesPerOutputSample;
                int newCoarsePos = finePos;
                if (newCoarsePos != 0)
                {
                    finePos -= (int)finePos;
                    samplesLeftInWav -= newCoarsePos;
                    if (samplesLeftInWav <= 0)
                    {
                        chan->status = 0;
                        break;
                    }
                    else
                    {
                        current -= newCoarsePos;
                        if ((intptr_t)current < 0)
                        {
                            chan->status = 0;
                            break;
                        }
                        b = DecodeBdPcmSample(chan, (uintptr_t)current);
                        m = ((uintptr_t)current > 0) ? (DecodeBdPcmSample(chan, (uintptr_t)current - 1) - b) : 0;
                    }
                }
            }

            chan->fw = finePos;
            chan->ct = samplesLeftInWav;
            chan->current = current + 1;
        }
        else
        {
            sf16 b = DecodeBdPcmSample(chan, (uintptr_t)current);
            sf16 m = DecodeBdPcmSample(chan, (uintptr_t)current + 1) - b;
            current += 1;

            for (u16 i = 0; i < samplesPerFrame; i++, outBuffer += 2)
            {
                float sample = (finePos * m) + b;

                outBuffer[1] += (sample * envR) / 32768.0f;
                outBuffer[0] += (sample * envL) / 32768.0f;

                finePos += romSamplesPerOutputSample;
                u32 newCoarsePos = finePos;
                if (newCoarsePos != 0)
                {
                    finePos -= (int)finePos;
                    samplesLeftInWav -= newCoarsePos;
                    if (samplesLeftInWav <= 0)
                    {
                        if (loopLen > 0)
                        {
                            current = (s8 *)(uintptr_t)chan->wav->loopStart;
                            newCoarsePos = -samplesLeftInWav;
                            samplesLeftInWav += loopLen;
                            while (samplesLeftInWav <= 0)
                            {
                                newCoarsePos -= loopLen;
                                samplesLeftInWav += loopLen;
                            }
                            current += newCoarsePos;
                            b = DecodeBdPcmSample(chan, (uintptr_t)current);
                            m = DecodeBdPcmSample(chan, (uintptr_t)current + 1) - b;
                            current += 1;
                        }
                        else
                        {
                            chan->status = 0;
                            return;
                        }
                    }
                    else
                    {
                        current += newCoarsePos - 1;
                        b = DecodeBdPcmSample(chan, (uintptr_t)current);
                        m = DecodeBdPcmSample(chan, (uintptr_t)current + 1) - b;
                        current += 1;
                    }
                }
            }

            chan->fw = finePos;
            chan->ct = samplesLeftInWav;
            chan->current = current - 1;
        }
    }
    else
    {
        if (chan->type & 0x10)
        {
            current -= 1;
            if (current < wav->data)
            {
                chan->status = 0;
                return;
            }
            sf16 b = current[0];
            sf16 m = (current > wav->data) ? (current[-1] - b) : 0;

            for (u16 i = 0; i < samplesPerFrame; i++, outBuffer += 2)
            {
                float sample = (finePos * m) + b;

                outBuffer[1] += (sample * envR) / 32768.0f;
                outBuffer[0] += (sample * envL) / 32768.0f;

                finePos += romSamplesPerOutputSample;
                int newCoarsePos = finePos;
                if (newCoarsePos != 0)
                {
                    finePos -= (int)finePos;
                    samplesLeftInWav -= newCoarsePos;
                    if (samplesLeftInWav <= 0)
                    {
                        chan->status = 0;
                        break;
                    }
                    else
                    {
                        current -= newCoarsePos;
                        if (current < wav->data)
                        {
                            chan->status = 0;
                            break;
                        }
                        b = current[0];
                        m = (current > wav->data) ? (current[-1] - b) : 0;
                    }
                }
            }

            chan->fw = finePos;
            chan->ct = samplesLeftInWav;
            chan->current = current + 1;
        }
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
