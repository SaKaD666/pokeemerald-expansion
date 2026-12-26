#if defined(PORTABLE) && defined(AUDIO_BACKEND_HQ)

#include <math.h>
#include <string.h>
#include "platform/audio/hq_reverb.h"

// Stereo Freeverb (8 parallel damped comb filters + 4 series all-pass filters per channel),
// delay lengths scaled from Jezar's 44.1 kHz tunings to native 48 kHz (x 1.088435) and nudged
// to coprime lengths to avoid metallic ringing. Zero heap allocations (~110 KiB in .bss).

#define HQ_REVERB_NUM_COMBS   8
#define HQ_REVERB_NUM_ALLPASS 4
#define HQ_REVERB_SPREAD      25

#define COMB_LEN_0 1213
#define COMB_LEN_1 1291
#define COMB_LEN_2 1387
#define COMB_LEN_3 1471
#define COMB_LEN_4 1549
#define COMB_LEN_5 1619
#define COMB_LEN_6 1693
#define COMB_LEN_7 1759

#define AP_LEN_0   607
#define AP_LEN_1   481
#define AP_LEN_2   373
#define AP_LEN_3   247

#define HQ_REVERB_FIXED_GAIN   0.015f
#define HQ_REVERB_ALLPASS_FB   0.5f
#define HQ_REVERB_DAMP         0.42f
#define HQ_REVERB_WIDTH        0.85f
#define HQ_REVERB_TAIL_EPSILON 1e-6f

struct HqComb
{
    float *buf;
    u16 size;
    u16 idx;
    float filterStore;
};

struct HqAllpass
{
    float *buf;
    u16 size;
    u16 idx;
};

static float sCombBufL0[COMB_LEN_0];
static float sCombBufL1[COMB_LEN_1];
static float sCombBufL2[COMB_LEN_2];
static float sCombBufL3[COMB_LEN_3];
static float sCombBufL4[COMB_LEN_4];
static float sCombBufL5[COMB_LEN_5];
static float sCombBufL6[COMB_LEN_6];
static float sCombBufL7[COMB_LEN_7];

static float sCombBufR0[COMB_LEN_0 + HQ_REVERB_SPREAD];
static float sCombBufR1[COMB_LEN_1 + HQ_REVERB_SPREAD];
static float sCombBufR2[COMB_LEN_2 + HQ_REVERB_SPREAD];
static float sCombBufR3[COMB_LEN_3 + HQ_REVERB_SPREAD];
static float sCombBufR4[COMB_LEN_4 + HQ_REVERB_SPREAD];
static float sCombBufR5[COMB_LEN_5 + HQ_REVERB_SPREAD];
static float sCombBufR6[COMB_LEN_6 + HQ_REVERB_SPREAD];
static float sCombBufR7[COMB_LEN_7 + HQ_REVERB_SPREAD];

static float sApBufL0[AP_LEN_0];
static float sApBufL1[AP_LEN_1];
static float sApBufL2[AP_LEN_2];
static float sApBufL3[AP_LEN_3];

static float sApBufR0[AP_LEN_0 + HQ_REVERB_SPREAD];
static float sApBufR1[AP_LEN_1 + HQ_REVERB_SPREAD];
static float sApBufR2[AP_LEN_2 + HQ_REVERB_SPREAD];
static float sApBufR3[AP_LEN_3 + HQ_REVERB_SPREAD];

static struct HqComb sCombL[HQ_REVERB_NUM_COMBS];
static struct HqComb sCombR[HQ_REVERB_NUM_COMBS];
static struct HqAllpass sApL[HQ_REVERB_NUM_ALLPASS];
static struct HqAllpass sApR[HQ_REVERB_NUM_ALLPASS];

static bool8 sReverbInitialized = FALSE;
static bool8 sReverbTailActive = FALSE;

static inline float FlushDenormal(float x)
{
    return (fabsf(x) < 1e-18f) ? 0.0f : x;
}

static inline float ProcessComb(struct HqComb *c, float input, float feedback, float damp1, float damp2)
{
    float output = c->buf[c->idx];
    c->filterStore = FlushDenormal(output * damp2 + c->filterStore * damp1);
    c->buf[c->idx] = FlushDenormal(input + c->filterStore * feedback);
    if (++c->idx >= c->size)
        c->idx = 0;
    return output;
}

static inline float ProcessAllpass(struct HqAllpass *ap, float input)
{
    float bufOut = ap->buf[ap->idx];
    float output = -input + bufOut;
    ap->buf[ap->idx] = FlushDenormal(input + bufOut * HQ_REVERB_ALLPASS_FB);
    if (++ap->idx >= ap->size)
        ap->idx = 0;
    return output;
}

void HqReverb_Init(void)
{
    float *const combPtrsL[HQ_REVERB_NUM_COMBS] = {
        sCombBufL0, sCombBufL1, sCombBufL2, sCombBufL3,
        sCombBufL4, sCombBufL5, sCombBufL6, sCombBufL7
    };
    float *const combPtrsR[HQ_REVERB_NUM_COMBS] = {
        sCombBufR0, sCombBufR1, sCombBufR2, sCombBufR3,
        sCombBufR4, sCombBufR5, sCombBufR6, sCombBufR7
    };
    const u16 combLens[HQ_REVERB_NUM_COMBS] = {
        COMB_LEN_0, COMB_LEN_1, COMB_LEN_2, COMB_LEN_3,
        COMB_LEN_4, COMB_LEN_5, COMB_LEN_6, COMB_LEN_7
    };
    float *const apPtrsL[HQ_REVERB_NUM_ALLPASS] = { sApBufL0, sApBufL1, sApBufL2, sApBufL3 };
    float *const apPtrsR[HQ_REVERB_NUM_ALLPASS] = { sApBufR0, sApBufR1, sApBufR2, sApBufR3 };
    const u16 apLens[HQ_REVERB_NUM_ALLPASS] = { AP_LEN_0, AP_LEN_1, AP_LEN_2, AP_LEN_3 };

    for (u32 i = 0; i < HQ_REVERB_NUM_COMBS; i++)
    {
        sCombL[i].buf = combPtrsL[i];
        sCombL[i].size = combLens[i];
        sCombL[i].idx = 0;
        sCombL[i].filterStore = 0.0f;

        sCombR[i].buf = combPtrsR[i];
        sCombR[i].size = (u16)(combLens[i] + HQ_REVERB_SPREAD);
        sCombR[i].idx = 0;
        sCombR[i].filterStore = 0.0f;
    }
    for (u32 i = 0; i < HQ_REVERB_NUM_ALLPASS; i++)
    {
        sApL[i].buf = apPtrsL[i];
        sApL[i].size = apLens[i];
        sApL[i].idx = 0;

        sApR[i].buf = apPtrsR[i];
        sApR[i].size = (u16)(apLens[i] + HQ_REVERB_SPREAD);
        sApR[i].idx = 0;
    }

    sReverbInitialized = TRUE;
    HqReverb_Clear();
}

void HqReverb_Clear(void)
{
    if (!sReverbInitialized)
        return;

    for (u32 i = 0; i < HQ_REVERB_NUM_COMBS; i++)
    {
        memset(sCombL[i].buf, 0, sCombL[i].size * sizeof(float));
        sCombL[i].idx = 0;
        sCombL[i].filterStore = 0.0f;

        memset(sCombR[i].buf, 0, sCombR[i].size * sizeof(float));
        sCombR[i].idx = 0;
        sCombR[i].filterStore = 0.0f;
    }
    for (u32 i = 0; i < HQ_REVERB_NUM_ALLPASS; i++)
    {
        memset(sApL[i].buf, 0, sApL[i].size * sizeof(float));
        sApL[i].idx = 0;

        memset(sApR[i].buf, 0, sApR[i].size * sizeof(float));
        sApR[i].idx = 0;
    }
    sReverbTailActive = FALSE;
}

void HqReverb_Process(float *stereoBuf, u16 frameCount, u8 reverbLevel)
{
    if (!sReverbInitialized)
        HqReverb_Init();

    if (reverbLevel == 0 && !sReverbTailActive)
        return;

    // Emerald BGMs typically use reverbLevel == 50 (out of 127).
    // Map to a clean, tight stereo hall that preserves rhythmic punch.
    const float amount = (float)(reverbLevel & 0x7F) / 127.0f;
    const float feedback = (reverbLevel > 0) ? (0.52f + 0.30f * amount) : 0.45f;
    const float damp1 = HQ_REVERB_DAMP;
    const float damp2 = 1.0f - damp1;
    const float wet = (reverbLevel > 0) ? (amount * 0.90f) : 0.35f;
    const float wet1 = wet * 0.5f * (1.0f + HQ_REVERB_WIDTH);
    const float wet2 = wet * 0.5f * (1.0f - HQ_REVERB_WIDTH);
    const float inputGain = (reverbLevel > 0) ? HQ_REVERB_FIXED_GAIN : 0.0f;

    float maxWet = 0.0f;

    for (u16 i = 0; i < frameCount; i++)
    {
        float inL = stereoBuf[i * 2];
        float inR = stereoBuf[i * 2 + 1];
        float monoIn = (inL + inR) * inputGain;

        float outL = 0.0f;
        float outR = 0.0f;
        for (u32 c = 0; c < HQ_REVERB_NUM_COMBS; c++)
        {
            outL += ProcessComb(&sCombL[c], monoIn, feedback, damp1, damp2);
            outR += ProcessComb(&sCombR[c], monoIn, feedback, damp1, damp2);
        }

        for (u32 a = 0; a < HQ_REVERB_NUM_ALLPASS; a++)
        {
            outL = ProcessAllpass(&sApL[a], outL);
            outR = ProcessAllpass(&sApR[a], outR);
        }

        float wetL = outL * wet1 + outR * wet2;
        float wetR = outR * wet1 + outL * wet2;

        stereoBuf[i * 2] = inL + wetL;
        stereoBuf[i * 2 + 1] = inR + wetR;

        float peak = fabsf(wetL) + fabsf(wetR);
        if (peak > maxWet)
            maxWet = peak;
    }

    if (reverbLevel > 0)
    {
        sReverbTailActive = TRUE;
    }
    else if (maxWet < HQ_REVERB_TAIL_EPSILON)
    {
        HqReverb_Clear();
    }
}

#endif // defined(PORTABLE) && defined(AUDIO_BACKEND_HQ)
