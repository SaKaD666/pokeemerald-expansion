#ifdef PORTABLE
#include <stdio.h>
#include "global.h"
#include "music_player.h"
#include "sound_mixer.h"
#include "mp2k_common.h"

#ifdef PORTABLE
    #include "cgb_audio.h"
#endif

#define VCOUNT_VBLANK 160
#define TOTAL_SCANLINES 228


static inline void GenerateAudio(struct SoundMixerState *mixer, struct MixerSource *chan, struct WaveData2 *wav, float *outBuffer, u16 samplesPerFrame, float sampleRateReciprocal);
void SampleMixer(struct SoundMixerState *mixer, u32 scanlineLimit, u16 samplesPerFrame, float *outBuffer, u8 dmaCounter, u16 maxBufSize);
static inline bool32 TickEnvelope(struct MixerSource *chan, struct WaveData2 *wav);
void GeneratePokemonSampleAudio(struct SoundMixerState *mixer, struct MixerSource *chan, s8 *current, float *outBuffer, u16 samplesPerFrame, float sampleRateReciprocal, s32 samplesLeftInWav, signed envR, signed envL, s32 loopLen);
static s8 sub_82DF758(struct MixerSource *chan, u32 current);

extern void CgbSound(void);

void CgbMixerFrame(void)
{
    struct SoundMixerState *mixer = (struct SoundMixerState *)SOUND_INFO_PTR;
    CgbSound();
    cgb_audio_generate((u16)mixer->samplesPerFrame);
}

void RunMixerFrame(void) {
    struct SoundMixerState *mixer = (struct SoundMixerState *)SOUND_INFO_PTR;
    
    if (mixer->lockStatus != MIXER_UNLOCKED) {
        return;
    }
    mixer->lockStatus = MIXER_LOCKED;
    
    u32 maxScanlines = mixer->maxScanlines;
    if (mixer->maxScanlines != 0) {
        u32 vcount = REG_VCOUNT;
        maxScanlines += vcount;
        if (vcount < VCOUNT_VBLANK) {
            maxScanlines += TOTAL_SCANLINES;
        }
    }
    
    if (mixer->firstPlayerFunc != NULL) {
        mixer->firstPlayerFunc(mixer->firstPlayer);
    }
    
    mixer->cgbMixerFunc();
    
    s32 samplesPerFrame = mixer->samplesPerFrame;
    float *outBuffer = mixer->outBuffer;
    s32 dmaCounter = mixer->dmaCounter;
    
    if (dmaCounter > 1) {
        outBuffer += samplesPerFrame * (mixer->framesPerDmaCycle - (dmaCounter - 1)) * 2;
    }
    
    //MixerRamFunc mixerRamFunc = ((MixerRamFunc)MixerCodeBuffer);
    SampleMixer(mixer, maxScanlines, samplesPerFrame, outBuffer, dmaCounter, MIXED_AUDIO_BUFFER_SIZE);
}



//__attribute__((target("thumb")))
void SampleMixer(struct SoundMixerState *mixer, u32 scanlineLimit, u16 samplesPerFrame, float *outBuffer, u8 dmaCounter, u16 maxBufSize) {
    u32 reverb = mixer->reverb;
    if (reverb) {
        // The vanilla reverb effect outputs a mono sound from four sources:
        //  - L/R channels as they were mixer->framesPerDmaCycle frames ago
        //  - L/R channels as they were (mixer->framesPerDmaCycle - 1) frames ago
        float *tmp1 = outBuffer;
        float *tmp2;
        if (dmaCounter == 2) {
            tmp2 = mixer->outBuffer;
        } else {
            tmp2 = outBuffer + samplesPerFrame * 2;
        }
        uf16 i = 0;
        do {
            float s = tmp1[0] + tmp1[1] + tmp2[0] + tmp2[1];
            s *= ((float)reverb / 512.0f);
            tmp1[0] = tmp1[1] = s;
            tmp1+=2;
            tmp2+=2;
        }
        while(++i < samplesPerFrame);
    } else {
        // memset(outBuffer, 0, samplesPerFrame);
        // memset(outBuffer + maxBufSize, 0, samplesPerFrame);
        for (int i = 0; i < samplesPerFrame; i++) {
            float *dst = &outBuffer[i*2];
            dst[1] = dst[0] = 0.0f;
        }
    }
    
    float sampleRateReciprocal = mixer->sampleRateReciprocal;
    sf8 numChans = mixer->numChans;
    struct MixerSource *chan = mixer->chans;
    
    for (int i = 0; i < numChans; i++, chan++) {
        struct WaveData2 *wav = (struct WaveData2 *)chan->wav;
        
        if (scanlineLimit != 0) {
            uf16 vcount = REG_VCOUNT;
            if (vcount < VCOUNT_VBLANK) {
                vcount += TOTAL_SCANLINES;
            }
            if (vcount >= scanlineLimit) {
                goto returnEarly;
            }
        }
        
        if (TickEnvelope(chan, wav)) 
        {

            GenerateAudio(mixer, chan, wav, outBuffer, samplesPerFrame, sampleRateReciprocal);
        }
    }
returnEarly:
    mixer->lockStatus = MIXER_UNLOCKED;
}

// Returns TRUE if channel is still active after moving envelope forward a frame
//__attribute__((target("thumb")))
static inline bool32 TickEnvelope(struct MixerSource *chan, struct WaveData2 *wav) {
    // MP2K envelope shape
    //                                                                 |
    // (linear)^                                                       |
    // Attack / \Decay (exponential)                                   |
    //       /   \_                                                    |
    //      /      '.,        Sustain                                  |
    //     /          '.______________                                 |
    //    /                           '-.       Echo (linear)          |
    //   /                 Release (exp) ''--..|\                      |
    //  /                                        \                     |
    
    u8 status = chan->status;
    if ((status & 0xC7) == 0) {
        return FALSE;
    }
    
    u8 env = 0;
    if ((status & 0x80) == 0) {
        env = chan->envelopeVol;
        
        if (status & 4) {
            // Note-wise echo
            --chan->echoVol;
            if (chan->echoVol <= 0) {
                chan->status = 0;
                return FALSE;
            } else {
                return TRUE;
            }
        } else if (status & 0x40) {
            // Release
            chan->envelopeVol = env * chan->release / 256U;
            u8 echoVol = chan->echoVol;
            if (chan->envelopeVol > echoVol) {
                return TRUE;
            } else if (echoVol == 0) {
                chan->status = 0;
                return FALSE;
            } else {
                chan->status |= 4;
                return TRUE;
            }
        }
        
        switch (status & 3) {
        uf16 newEnv;
        case 2:
            // Decay
            chan->envelopeVol = env * chan->decay / 256U;
            
            u8 sustain = chan->sustain;
            if (chan->envelopeVol <= sustain && sustain == 0) {
                // Duplicated echo check from Release section above
                if (chan->echoVol == 0) {
                    chan->status = 0;
                    return FALSE;
                } else {
                    chan->status |= 4;
                    return TRUE;
                }
            } else if (chan->envelopeVol <= sustain) {
                chan->envelopeVol = sustain;
                --chan->status;
            }
            break;
        case 3:
        attack:
            newEnv = env + chan->attack;
            if (newEnv > 0xFF) {
                chan->envelopeVol = 0xFF;
                --chan->status;
            } else {
                chan->envelopeVol = newEnv;
            }
            break;
        case 1: // Sustain
        default:
            break;
        }
        
        return TRUE;
    } else if (status & 0x40) {
        // Init and stop cancel each other out
        chan->status = 0;
        return FALSE;
    } else {
        // Init channel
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
        if (wav->loopFlags & 0xC0) {
            chan->status |= 0x10;
        }
        goto attack;
    }
}

//__attribute__((target("thumb")))
static inline void GenerateAudio(struct SoundMixerState *mixer, struct MixerSource *chan, struct WaveData2 *wav, float *outBuffer, u16 samplesPerFrame, float sampleRateReciprocal) {/*, [[[]]]) {*/
    if (wav == NULL || chan->wav == NULL || chan->current == NULL || wav->size == 0 || chan->ct <= 0) {
        chan->status = 0;
        return;
    }
    uf8 v = chan->envelopeVol * (mixer->masterVol + 1) / 16U;
    chan->envelopeVolR = chan->rightVol * v / 256U;
    chan->envelopeVolL = chan->leftVol * v / 256U;
    
    s32 loopLen = 0;
    s8 *loopStart = NULL;
    if ((chan->status & 0x10) && wav->size > wav->loopStart) {
        loopStart = wav->data + wav->loopStart;
        loopLen = (s32)(wav->size - wav->loopStart);
    }
    s32 samplesLeftInWav = chan->ct;
    s8 *current = chan->current;
    signed envR = chan->envelopeVolR;
    signed envL = chan->envelopeVolL;
#ifdef POKEMON_EXTENSIONS
    if (chan->type & 0x30) {
        GeneratePokemonSampleAudio(mixer, chan, current, outBuffer, samplesPerFrame, sampleRateReciprocal, samplesLeftInWav, envR, envL, loopLen);
    }
    else
#endif
    if (chan->type & 8) {
        for (u16 i = 0; i < samplesPerFrame; i++, outBuffer+=2) {
            if (samplesLeftInWav <= 0) {
                if (loopLen > 0) {
                    samplesLeftInWav = loopLen;
                    current = loopStart;
                } else {
                    chan->status = 0;
                    return;
                }
            }
            sf8 c = *(current++);
            
            outBuffer[1] += (c * envR) / 32768.0f;
            outBuffer[0] += (c * envL) / 32768.0f;
            if (--samplesLeftInWav <= 0) {
                samplesLeftInWav = loopLen;
                if (loopLen > 0) {
                    current = loopStart;
                } else {
                    chan->status = 0;
                    return;
                }
            }
        }
        
        chan->ct = samplesLeftInWav;
        chan->current = current;
    } else {
        float finePos = chan->fw;
        float romSamplesPerOutputSample = chan->freq * sampleRateReciprocal;

        sf16 b = current[0];
        sf16 m = (samplesLeftInWav > 1) ? (current[1] - b) : 0;
        current += 1;
        
        for (u16 i = 0; i < samplesPerFrame; i++, outBuffer+=2) {
            // Use linear interpolation to calculate a value between the current sample in the wav
            // and the next sample. Also cancel out the 9.23 stuff
            float sample = (finePos * m) + b;
            
            outBuffer[1] += (sample * envR) / 32768.0f;
            outBuffer[0] += (sample * envL) / 32768.0f;
            
            finePos += romSamplesPerOutputSample;
            u32 newCoarsePos = finePos;
            if (newCoarsePos != 0) {
                finePos -= (int)finePos;
                samplesLeftInWav -= newCoarsePos;
                if (samplesLeftInWav <= 0) {
                    if (loopLen > 0) {
                        current = loopStart;
                        newCoarsePos = -samplesLeftInWav;
                        samplesLeftInWav += loopLen;
                        while (samplesLeftInWav <= 0) {
                            newCoarsePos -= loopLen;
                            samplesLeftInWav += loopLen;
                        }
                        b = current[newCoarsePos];
                        m = current[newCoarsePos + 1] - b;
                        current += newCoarsePos + 1;
                    } else {
                        chan->status = 0;
                        return;
                    }
                } else {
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

struct WaveData
{
    u16 type;
    u16 status;
    u32 freq;
    u32 loopStart;
    u32 size; // number of samples
    s8 data[1]; // samples
};

void GeneratePokemonSampleAudio(struct SoundMixerState *mixer, struct MixerSource *chan, s8 *current, float *outBuffer, u16 samplesPerFrame, float sampleRateReciprocal, s32 samplesLeftInWav, signed envR, signed envL, s32 loopLen) {
    struct WaveData *wav = chan->wav; // r6
    if (wav == NULL || current == NULL) {
        chan->status = 0;
        return;
    }
    float finePos = chan->fw;
    if((chan->status & 0x20) == 0) {
        chan->status |= 0x20;
        if(chan->type & 0x10) {
            s8 *waveEnd = wav->data + wav->size;
            current = wav->data + (waveEnd - current);
            chan->current = current;
        }
        if(wav->type != 0) {
            current -= (uintptr_t)&wav->data;
            chan->current = current;
        }
    }
    float romSamplesPerOutputSample = chan->type & 8 ? 1.0f : chan->freq * sampleRateReciprocal;
    if(wav->type != 0) { // is compressed
        chan->blockCount = 0xFF000000;
        if(chan->type & 0x10) { // is reverse
            current -= 1;
#ifdef PORTABLE
            if ((intptr_t)current < 0) {
                chan->status = 0;
                return;
            }
            sf16 b = sub_82DF758(chan, (uintptr_t)current);
            sf16 m = ((uintptr_t)current > 0) ? (sub_82DF758(chan, (uintptr_t)current - 1) - b) : 0;
#else
            sf16 b = sub_82DF758(chan, (uintptr_t)current);
            sf16 m = sub_82DF758(chan, (uintptr_t)current - 1) - b;
#endif

            for (u16 i = 0; i < samplesPerFrame; i++, outBuffer+=2) {
                float sample = (finePos * m) + b;
                
                outBuffer[1] += (sample * envR) / 32768.0f;
                outBuffer[0] += (sample * envL) / 32768.0f;
                
                finePos += romSamplesPerOutputSample;
                int newCoarsePos = finePos;
                if (newCoarsePos != 0) {
                    finePos -= (int)finePos;
                    samplesLeftInWav -= newCoarsePos;
                    if (samplesLeftInWav <= 0) {
                        chan->status = 0;
                        break;
                    }
                    else {
                        current -= newCoarsePos;
#ifdef PORTABLE
                        if ((intptr_t)current < 0) {
                            chan->status = 0;
                            break;
                        }
                        b = sub_82DF758(chan, (uintptr_t)current);
                        m = ((uintptr_t)current > 0) ? (sub_82DF758(chan, (uintptr_t)current - 1) - b) : 0;
#else
                        b = sub_82DF758(chan, (uintptr_t)current);
                        m = sub_82DF758(chan, (uintptr_t)current - 1) - b;
#endif
                    }
                }
            }
            
            chan->fw = finePos;
            chan->ct = samplesLeftInWav;
            chan->current = current + 1;
        }
        else {
            sf16 b = sub_82DF758(chan, (uintptr_t)current);
            sf16 m = sub_82DF758(chan, (uintptr_t)current + 1) - b;
            current += 1;
        
            for (u16 i = 0; i < samplesPerFrame; i++, outBuffer+=2) {
                float sample = (finePos * m) + b;
                
                outBuffer[1] += (sample * envR) / 32768.0f;
                outBuffer[0] += (sample * envL) / 32768.0f;
                
                finePos += romSamplesPerOutputSample;
                u32 newCoarsePos = finePos; // lr
                if (newCoarsePos != 0) {
                    finePos -= (int)finePos;
                    samplesLeftInWav -= newCoarsePos;
                    if (samplesLeftInWav <= 0) {
                        if (loopLen > 0) {
                            current = (s8 *)(uintptr_t)chan->wav->loopStart;
                            newCoarsePos = -samplesLeftInWav;
                            samplesLeftInWav += loopLen;
                            while (samplesLeftInWav <= 0) {
                                newCoarsePos -= loopLen;
                                samplesLeftInWav += loopLen;
                            }
                            current += newCoarsePos;
                            b = sub_82DF758(chan, (uintptr_t)current);
                            m = sub_82DF758(chan, (uintptr_t)current + 1) - b;
                            current += 1;
                        } else {
                            chan->status = 0;
                            return;
                        }
                    } else {
                        current += newCoarsePos - 1;
                        b = sub_82DF758(chan, (uintptr_t)current);
                        m = sub_82DF758(chan, (uintptr_t)current + 1) - b;    
                        current += 1;
                    }
                }
            }
            
            chan->fw = finePos;
            chan->ct = samplesLeftInWav;
            chan->current = current - 1;
        }
    }
    else {
        if(chan->type & 0x10) { // is reverse
            current -= 1;
            if (current < wav->data) {
                chan->status = 0;
                return;
            }
            sf16 b = current[0];
            sf16 m = (current > wav->data) ? (current[-1] - b) : 0;
            
            for (u16 i = 0; i < samplesPerFrame; i++, outBuffer+=2) {
                float sample = (finePos * m) + b;
                
                outBuffer[1] += (sample * envR) / 32768.0f;
                outBuffer[0] += (sample * envL) / 32768.0f;
                
                finePos += romSamplesPerOutputSample;
                int newCoarsePos = finePos;
                if (newCoarsePos != 0) {
                    finePos -= (int)finePos;
                    samplesLeftInWav -= newCoarsePos;
                    if (samplesLeftInWav <= 0) {
                        chan->status = 0;
                        break;
                    }
                    else {
                        current -= newCoarsePos;
                        if (current < wav->data) {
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

s8 gBDPCMBlockBuffer[64];
extern const s8 gDeltaEncodingTable[];

static const struct WaveData *sLastBdPcmWav = NULL;
static u32 sLastBdPcmBlock = UINT32_MAX;

static s8 sub_82DF758(struct MixerSource *chan, u32 current) {
    u32 blockOffset = current >> 6; // current / 64
    u8 *blockPtr;
    u32 i;

    if (chan->wav == NULL || current >= chan->wav->size)
        return 0;

    if (sLastBdPcmWav != chan->wav || sLastBdPcmBlock != blockOffset) {
        s32 s;
        u32 blockStartSample = blockOffset << 6;
        u32 samplesInBlock = chan->wav->size - blockStartSample;
        if (samplesInBlock > 64)
            samplesInBlock = 64;

        chan->blockCount = blockOffset;
        sLastBdPcmWav = chan->wav;
        sLastBdPcmBlock = blockOffset;

        blockPtr = (u8 *)(chan->wav->data + blockOffset * 0x21);
        gBDPCMBlockBuffer[0] = s = (s8)*blockPtr++;
        if (samplesInBlock > 1)
            gBDPCMBlockBuffer[1] = s += gDeltaEncodingTable[*blockPtr++ & 0xF];
        else
            gBDPCMBlockBuffer[1] = 0;

        for (i = 2; i < 64; i += 2) {
            if (i < samplesInBlock) {
                u32 temp = *blockPtr++;
                gBDPCMBlockBuffer[i] = s += gDeltaEncodingTable[temp >> 4];
                gBDPCMBlockBuffer[i + 1] = (i + 1 < samplesInBlock) ? (s += gDeltaEncodingTable[temp & 0xF]) : 0;
            } else {
                gBDPCMBlockBuffer[i] = 0;
                gBDPCMBlockBuffer[i + 1] = 0;
            }
        }
    }
    return gBDPCMBlockBuffer[current & 63]; // index same as current % 64
}
#endif //PORTABLE