#ifdef PORTABLE
#include "global.h"
#include "cgb_audio.h"
#include "cgb_tables.h"

struct AudioCGB gb;
float soundChannelPos[4];
const s16 *PU1Table;
const s16 *PU2Table;
u32 apuFrame;
u8 apuCycle;
u32 sampleRate;
u16 lfsrMax[2];
float ch4Samples;
#ifdef AUDIO_BACKEND_HQ
#include <math.h>
#include <string.h>

#define HQ_CGB_TWO_PI          6.28318530717958647692f
#define HQ_CGB_WAVE_MIP_COUNT  8u
#define HQ_CGB_WAVE_TABLE_SIZE 128u
#define HQ_CGB_GAIN_ATTACK     0.35f
#define HQ_CGB_GAIN_RELEASE    0.0045f
#define HQ_CGB_PUNCH_AMT       0.22f
#define HQ_CGB_PUNCH_DECAY     0.9965f
#define HQ_CGB_SQUARE_DRIVE    0.05f
#define HQ_CGB_WAVE_DRIVE      0.12f
#define HQ_CGB_FILT_DECAY      0.99977f
#define HQ_CGB_FILT_ALPHA_MIN  0.45f
#define HQ_CGB_FILT_ALPHA_MAX  1.00f
#define HQ_CGB_DC_R            0.9990f
#define HQ_CGB_EQ_LOW_ALPHA    0.0207f
#define HQ_CGB_EQ_LOW_BOOST    0.30f
#define HQ_CGB_EQ_HIGH_ALPHA   0.4229f
#define HQ_CGB_EQ_HIGH_BOOST   0.28f
#define HQ_CGB_STEREO_MAIN     0.92f
#define HQ_CGB_STEREO_CROSS    0.08f

static const u8 sWaveMipMaxK[HQ_CGB_WAVE_MIP_COUNT] = { 1, 2, 3, 4, 6, 8, 12, 16 };
static float sCos128[HQ_CGB_WAVE_TABLE_SIZE];
static float sSin128[HQ_CGB_WAVE_TABLE_SIZE];
static float sWaveMip[HQ_CGB_WAVE_MIP_COUNT][HQ_CGB_WAVE_TABLE_SIZE];
static bool8 sTrigInit;
static float sGainL[4];
static float sGainR[4];
static float sPunchEnv[3];
static float sFiltEnv[3];
static float sChanLp[3];
static float sDcPrevInL, sDcPrevOutL;
static float sDcPrevInR, sDcPrevOutR;
static float sEqLowL, sEqLowR;
static float sEqHighL, sEqHighR;

static inline float cgb_hq_soft_drive(float x, float drive)
{
    return (x * (1.0f + drive)) / (1.0f + drive * fabsf(x));
}

static void cgb_hq_ensure_trig(void)
{
    if (sTrigInit)
        return;
    for (u32 i = 0; i < HQ_CGB_WAVE_TABLE_SIZE; i++)
    {
        float angle = HQ_CGB_TWO_PI * (float)i / (float)HQ_CGB_WAVE_TABLE_SIZE;
        sCos128[i] = cosf(angle);
        sSin128[i] = sinf(angle);
    }
    sTrigInit = TRUE;
}

static void cgb_hq_rebuild_wave_mips(void)
{
    float acc[HQ_CGB_WAVE_TABLE_SIZE];
    u32 nextMip = 0;

    cgb_hq_ensure_trig();
    memset(acc, 0, sizeof(acc));

    for (u32 k = 1; k <= 16u; k++)
    {
        float re = 0.0f;
        float im = 0.0f;
        for (u32 n = 0; n < 32u; n++)
        {
            u32 idx = (4u * k * n) & 127u;
            re += gb.WAVRAM[n] * sCos128[idx];
            im += gb.WAVRAM[n] * sSin128[idx];
        }
        float scale = (k == 16u) ? (1.0f / 32.0f) : (2.0f / 32.0f);
        re *= scale;
        im = (k == 16u) ? 0.0f : (im * scale);

        for (u32 m = 0; m < HQ_CGB_WAVE_TABLE_SIZE; m++)
        {
            u32 idx = (k * m) & 127u;
            acc[m] += re * sCos128[idx] + im * sSin128[idx];
        }

        if (nextMip < HQ_CGB_WAVE_MIP_COUNT && k == sWaveMipMaxK[nextMip])
        {
            memcpy(sWaveMip[nextMip], acc, sizeof(acc));
            nextMip++;
        }
    }
}

static inline float cgb_hq_duty_from_nrx1(u8 nrx1)
{
    switch (nrx1 & 0xC0u)
    {
    case 0x00u: return 0.125f;
    case 0x40u: return 0.25f;
    case 0x80u: return 0.50f;
    default:    return 0.75f;
    }
}

static inline float cgb_hq_poly_blep(float t, float dt)
{
    if (t < dt)
    {
        float x = t / dt;
        return 2.0f * x - x * x - 1.0f;
    }
    if (t > 1.0f - dt)
    {
        float x = (t - 1.0f) / dt;
        return x * x + 2.0f * x + 1.0f;
    }
    return 0.0f;
}

static inline float cgb_hq_eval_pulse(float p, float dt, float duty)
{
    float u = p - duty;
    if (u < 0.0f)
        u += 1.0f;
    float y = (p < duty) ? 1.0f : -1.0f;
    y += cgb_hq_poly_blep(p, dt);
    y -= cgb_hq_poly_blep(u, dt);
    return y - (2.0f * duty - 1.0f);
}

static inline float cgb_hq_square_sample(float pos32, float fTable, float invRate, float duty)
{
    float dt = (fTable * 2.0f) * invRate;
    if (dt >= 0.48f)
        return 0.0f;
    float p0 = pos32 * (1.0f / 16.0f);
    if (p0 >= 1.0f)
        p0 -= 1.0f;
    float p1 = p0 + dt * 0.5f;
    if (p1 >= 1.0f)
        p1 -= 1.0f;
    return 0.5f * (cgb_hq_eval_pulse(p0, dt, duty) + cgb_hq_eval_pulse(p1, dt, duty));
}

static inline float cgb_hq_wave_sample(float pos32, float fTable, float sr)
{
    float maxK = (0.48f * sr) / fTable;
    if (maxK < 1.0f)
        return 0.0f;
    s32 mip = (s32)HQ_CGB_WAVE_MIP_COUNT - 1;
    while (mip > 0 && (float)sWaveMipMaxK[mip] > maxK)
        mip--;
    float pos128 = pos32 * 4.0f;
    u32 i0 = (u32)pos128 & 127u;
    u32 i1 = (i0 + 1u) & 127u;
    float frac = pos128 - (float)i0;
    return sWaveMip[mip][i0] + (sWaveMip[mip][i1] - sWaveMip[mip][i0]) * frac;
}
#endif

void cgb_audio_init(u32 rate){
    gb.ch1Freq = 0;
    gb.ch1SweepCounter = 0;
    gb.ch1SweepCounterI = 0;
    gb.ch1SweepDir = 0;
    gb.ch1SweepShift = 0;
    for (u8 ch = 0; ch < 4; ch++){
        gb.Vol[ch] = 0;
        gb.VolI[ch] = 0;
        gb.Len[ch] = 0;
        gb.LenI[ch] = 0;
        gb.LenOn[ch] = 0;
        gb.EnvCounter[ch] = 0;
        gb.EnvCounterI[ch] = 0;
        gb.EnvDir[ch] = 0;
        gb.DAC[ch] = 0;
        soundChannelPos[ch] = 0;
    }
    soundChannelPos[1] = 1;
    PU1Table = PU0;
    PU2Table = PU0;
    sampleRate = rate;
    gb.ch4LFSR[0] = 0x8000;
    gb.ch4LFSR[1] = 0x80;
    lfsrMax[0] = 0x8000;
    lfsrMax[1] = 0x80;
    ch4Samples = 0.0f;
#ifdef AUDIO_BACKEND_HQ
    cgb_hq_ensure_trig();
    memset(sWaveMip, 0, sizeof(sWaveMip));
    memset(sGainL, 0, sizeof(sGainL));
    memset(sGainR, 0, sizeof(sGainR));
    memset(sPunchEnv, 0, sizeof(sPunchEnv));
    memset(sFiltEnv, 0, sizeof(sFiltEnv));
    memset(sChanLp, 0, sizeof(sChanLp));
    sDcPrevInL = 0.0f;
    sDcPrevOutL = 0.0f;
    sDcPrevInR = 0.0f;
    sDcPrevOutR = 0.0f;
    sEqLowL = 0.0f;
    sEqLowR = 0.0f;
    sEqHighL = 0.0f;
    sEqHighR = 0.0f;
#endif
}


void cgb_set_sweep(u8 sweep){
    gb.ch1SweepDir = (sweep & 0x08) >> 3;
    gb.ch1SweepCounter = gb.ch1SweepCounterI = (sweep & 0x70) >> 4;
    gb.ch1SweepShift = (sweep & 0x07);
}


void cgb_set_wavram(){
    for(u8 wavi = 0; wavi < 0x10; wavi++){
        gb.WAVRAM[(wavi << 1)] = (((*(REG_ADDR_WAVE_RAM0 + wavi)) & 0xF0) >> 4) / 7.5f - 1.0f;
        gb.WAVRAM[(wavi << 1) + 1] = (((*(REG_ADDR_WAVE_RAM0 + wavi)) & 0x0F)) / 7.5f - 1.0f;
    }
#ifdef AUDIO_BACKEND_HQ
    cgb_hq_rebuild_wave_mips();
#endif
}


void cgb_toggle_length(u8 channel, bool8 state){
    gb.LenOn[channel] = state;
}


void cgb_set_length(u8 channel, u8 length){
    gb.Len[channel] = gb.LenI[channel] = length;
}


void cgb_set_envelope(u8 channel, u8 envelope){
    if(channel == 2){
        switch((envelope & 0xE0)){
            case 0x00:  // mute
                gb.Vol[2] = gb.VolI[2] = 0;
            break;
            case 0x20:  // full
                gb.Vol[2] = gb.VolI[2] = 4;
            break;
            case 0x40:  // half
                gb.Vol[2] = gb.VolI[2] = 2;
            break;
            case 0x60:  // quarter
                gb.Vol[2] = gb.VolI[2] = 1;
            break;
            case 0x80:  // 3 quarters
                gb.Vol[2] = gb.VolI[2] = 3;
            break;
        }
    }else{
        gb.DAC[channel] = (envelope & 0xF8) > 0;
        gb.Vol[channel] = gb.VolI[channel] = (envelope & 0xF0) >> 4;
        gb.EnvDir[channel] = (envelope & 0x08) >> 3;
        gb.EnvCounter[channel] = gb.EnvCounterI[channel] = (envelope & 0x07);
    }
}


void cgb_trigger_note(u8 channel){
    gb.Vol[channel] = gb.VolI[channel];
    gb.Len[channel] = gb.LenI[channel];
    if(channel != 2) gb.EnvCounter[channel] = gb.EnvCounterI[channel];
    if(channel == 3) {
        gb.ch4LFSR[0] = 0x8000;
        gb.ch4LFSR[1] = 0x80;
    }
#ifdef AUDIO_BACKEND_HQ
    if (channel < 3)
    {
        sPunchEnv[channel] = 1.0f;
        sFiltEnv[channel] = 1.0f;
    }
#endif
}


void cgb_audio_generate(u16 samplesPerFrame){
    float *outBuffer = gb.outBuffer;
    switch(REG_NR11 & 0xC0){
        case 0x00:
            PU1Table = PU0;
        break;
        case 0x40:
            PU1Table = PU1;
        break;
        case 0x80:
            PU1Table = PU2;
        break;
        case 0xC0:
            PU1Table = PU3;
        break;
    }

    switch(REG_NR21 & 0xC0){
        case 0x00:
            PU2Table = PU0;
        break;
        case 0x40:
            PU2Table = PU1;
        break;
        case 0x80:
            PU2Table = PU2;
        break;
        case 0xC0:
            PU2Table = PU3;
        break;
    }

    const float invSampleRate32 = 32.0f / (float)sampleRate;
#ifdef AUDIO_BACKEND_HQ
    const float sr = (float)sampleRate;
    const float invRate = 1.0f / sr;
    const float duty1 = cgb_hq_duty_from_nrx1(REG_NR11);
    const float duty2 = cgb_hq_duty_from_nrx1(REG_NR21);
#endif

    for (u16 i = 0; i < samplesPerFrame; i++, outBuffer+=2) {
        apuFrame += 512;
        if(apuFrame >= sampleRate){
            apuFrame -= sampleRate;
            apuCycle++;

            if((apuCycle & 1) == 0){  // Length
                for(u8 ch = 0; ch < 4; ch++){
                    if(gb.Len[ch]){
                        if(--gb.Len[ch] == 0 && gb.LenOn[ch]){
                            REG_NR52 &= (0xFF ^ (1 << ch));
                        }
                    }
                }
            }

            if((apuCycle & 7) == 7){  // Envelope
                for(u8 ch = 0; ch < 4; ch++){
                    if(ch == 2) continue;  // Skip wave channel
                    if(gb.EnvCounter[ch]){
                        if(--gb.EnvCounter[ch] == 0){
                            if(gb.Vol[ch] && !gb.EnvDir[ch]){
                                gb.Vol[ch]--;
                                gb.EnvCounter[ch] = gb.EnvCounterI[ch];
                            }else if(gb.Vol[ch] < 0x0F && gb.EnvDir[ch]){
                                gb.Vol[ch]++;
                                gb.EnvCounter[ch] = gb.EnvCounterI[ch];
                            }
                        }
                    }
                }
            }

            if((apuCycle & 3) == 2){  // Sweep
                if(gb.ch1SweepCounterI && gb.ch1SweepShift){
                    if(--gb.ch1SweepCounter == 0){
                        gb.ch1Freq = REG_SOUND1CNT_X & 0x7FF;
                        if(gb.ch1SweepDir){
                            gb.ch1Freq -= gb.ch1Freq >> gb.ch1SweepShift;
                            if(gb.ch1Freq & 0xF800) gb.ch1Freq = 0;
                        }else{
                            gb.ch1Freq += gb.ch1Freq >> gb.ch1SweepShift;
                            if(gb.ch1Freq & 0xF800){
                                gb.ch1Freq = 0;
                                gb.EnvCounter[0] = 0;
                                gb.Vol[0] = 0;
                            }
                        }
                        REG_NR13 = gb.ch1Freq & 0xFF;
                        REG_NR14 &= 0xF8;
                        REG_NR14 += (gb.ch1Freq >> 8) & 0x07;
                        gb.ch1SweepCounter = gb.ch1SweepCounterI;
                    }
                }
            }
        }
        //Sound generation loop
        soundChannelPos[0] += freqTable[REG_SOUND1CNT_X & 0x7FF] * invSampleRate32;
        soundChannelPos[1] += freqTable[REG_SOUND2CNT_H & 0x7FF] * invSampleRate32;
        soundChannelPos[2] += freqTable[REG_SOUND3CNT_X & 0x7FF] * invSampleRate32;
        while(soundChannelPos[0] >= 32) soundChannelPos[0] -= 32;
        while(soundChannelPos[1] >= 32) soundChannelPos[1] -= 32;
        while(soundChannelPos[2] >= 32) soundChannelPos[2] -= 32;
#ifdef AUDIO_BACKEND_HQ
        float f0 = freqTable[REG_SOUND1CNT_X & 0x7FF];
        float f1 = freqTable[REG_SOUND2CNT_H & 0x7FF];
        float f2 = freqTable[REG_SOUND3CNT_X & 0x7FF];

        bool8 masterOn = (REG_NR52 & 0x80) != 0;
        bool8 chActive[4];
        chActive[0] = masterOn && gb.DAC[0] && ((REG_NR52 & 0x01) != 0);
        chActive[1] = masterOn && gb.DAC[1] && ((REG_NR52 & 0x02) != 0);
        chActive[2] = masterOn && ((REG_NR30 & 0x80) != 0) && ((REG_NR52 & 0x04) != 0);
        chActive[3] = masterOn && gb.DAC[3] && ((REG_NR52 & 0x08) != 0);

        float tL[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        float tR[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        if (chActive[0])
        {
            float v = gb.Vol[0] / 15.0f;
            if (REG_NR51 & 0x10) tL[0] = v;
            if (REG_NR51 & 0x01) tR[0] = v;
            if ((REG_NR51 & 0x11u) == 0x11u)
            {
                tL[0] *= 1.16f;
                tR[0] *= 0.84f;
            }
        }
        if (chActive[1])
        {
            float v = gb.Vol[1] / 15.0f;
            if (REG_NR51 & 0x20) tL[1] = v;
            if (REG_NR51 & 0x02) tR[1] = v;
            if ((REG_NR51 & 0x22u) == 0x22u)
            {
                tL[1] *= 0.84f;
                tR[1] *= 1.16f;
            }
        }
        if (chActive[2])
        {
            float v = gb.Vol[2] / 4.0f;
            if (REG_NR51 & 0x40) tL[2] = v;
            if (REG_NR51 & 0x04) tR[2] = v;
        }
        if (chActive[3])
        {
            float v = gb.Vol[3] / 15.0f;
            if (REG_NR51 & 0x80) tL[3] = v;
            if (REG_NR51 & 0x08) tR[3] = v;
        }

        for (u8 ch = 0; ch < 4; ch++)
        {
            float coeffL = (tL[ch] > sGainL[ch]) ? HQ_CGB_GAIN_ATTACK : HQ_CGB_GAIN_RELEASE;
            float coeffR = (tR[ch] > sGainR[ch]) ? HQ_CGB_GAIN_ATTACK : HQ_CGB_GAIN_RELEASE;
            sGainL[ch] += coeffL * (tL[ch] - sGainL[ch]);
            sGainR[ch] += coeffR * (tR[ch] - sGainR[ch]);
        }

        float s[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        if ((sGainL[0] + sGainR[0]) > 1e-6f)
            s[0] = cgb_hq_soft_drive(cgb_hq_square_sample(soundChannelPos[0], f0, invRate, duty1), HQ_CGB_SQUARE_DRIVE);
        if ((sGainL[1] + sGainR[1]) > 1e-6f)
            s[1] = cgb_hq_soft_drive(cgb_hq_square_sample(soundChannelPos[1], f1, invRate, duty2), HQ_CGB_SQUARE_DRIVE);
        if ((sGainL[2] + sGainR[2]) > 1e-6f)
            s[2] = cgb_hq_soft_drive(cgb_hq_wave_sample(soundChannelPos[2], f2, sr), HQ_CGB_WAVE_DRIVE);
        if (chActive[3])
        {
            bool32 lfsrMode = ((REG_NR43 & 0x08) == 8);
            float step = freqTableNSE[REG_SOUND4CNT_H & 0xFF] * invRate;
            float curBit = (gb.ch4LFSR[lfsrMode] & 1) ? 1.0f : -1.0f;
            if (ch4Samples + step < 1.0f)
            {
                ch4Samples += step;
                s[3] = curBit;
            }
            else
            {
                float invStep = 1.0f / step;
                float rem = step;
                float acc = 0.0f;
                float toEdge = 1.0f - ch4Samples;
                while (rem >= toEdge)
                {
                    acc += curBit * (toEdge * invStep);
                    rem -= toEdge;
                    toEdge = 1.0f;

                    bool8 lfsrCarry = 0;
                    if (gb.ch4LFSR[lfsrMode] & 2) lfsrCarry ^= 1;
                    gb.ch4LFSR[lfsrMode] >>= 1;
                    if (gb.ch4LFSR[lfsrMode] & 2) lfsrCarry ^= 1;
                    if (lfsrCarry) gb.ch4LFSR[lfsrMode] |= lfsrMax[lfsrMode];
                    curBit = (gb.ch4LFSR[lfsrMode] & 1) ? 1.0f : -1.0f;
                }
                acc += curBit * (rem * invStep);
                ch4Samples = rem;
                s[3] = acc;
            }
        }

        for (u8 ch = 0; ch < 3; ch++)
        {
            float fAlpha = HQ_CGB_FILT_ALPHA_MIN + (HQ_CGB_FILT_ALPHA_MAX - HQ_CGB_FILT_ALPHA_MIN) * sFiltEnv[ch];
            sChanLp[ch] += fAlpha * (s[ch] - sChanLp[ch]);
            s[ch] = sChanLp[ch];
            sFiltEnv[ch] *= HQ_CGB_FILT_DECAY;

            s[ch] *= (1.0f + HQ_CGB_PUNCH_AMT * sPunchEnv[ch]);
            sPunchEnv[ch] *= HQ_CGB_PUNCH_DECAY;
        }

        float rawL = 0.25f * (s[0] * sGainL[0] + s[1] * sGainL[1] + s[2] * sGainL[2] + s[3] * sGainL[3]);
        float rawR = 0.25f * (s[0] * sGainR[0] + s[1] * sGainR[1] + s[2] * sGainR[2] + s[3] * sGainR[3]);
        float mixL = rawL * HQ_CGB_STEREO_MAIN + rawR * HQ_CGB_STEREO_CROSS;
        float mixR = rawR * HQ_CGB_STEREO_MAIN + rawL * HQ_CGB_STEREO_CROSS;
        float outL = mixL - sDcPrevInL + HQ_CGB_DC_R * sDcPrevOutL;
        float outR = mixR - sDcPrevInR + HQ_CGB_DC_R * sDcPrevOutR;
        sDcPrevInL = mixL;
        sDcPrevOutL = outL;
        sDcPrevInR = mixR;
        sDcPrevOutR = outR;

        sEqLowL  += HQ_CGB_EQ_LOW_ALPHA  * (outL - sEqLowL);
        sEqHighL += HQ_CGB_EQ_HIGH_ALPHA * (outL - sEqHighL);
        outL = outL + HQ_CGB_EQ_LOW_BOOST * sEqLowL + HQ_CGB_EQ_HIGH_BOOST * (outL - sEqHighL);

        sEqLowR  += HQ_CGB_EQ_LOW_ALPHA  * (outR - sEqLowR);
        sEqHighR += HQ_CGB_EQ_HIGH_ALPHA * (outR - sEqHighR);
        outR = outR + HQ_CGB_EQ_LOW_BOOST * sEqLowR + HQ_CGB_EQ_HIGH_BOOST * (outR - sEqHighR);

        outBuffer[0] = outL;
        outBuffer[1] = outR;
#else
        float outputL = 0;
        float outputR = 0;
        if(REG_NR52 & 0x80){
            if((gb.DAC[0]) && (REG_NR52 & 0x01)){
                if(REG_NR51 & 0x10) outputL += gb.Vol[0] * PU1Table[(int)(soundChannelPos[0])] / 15.0f;
                if(REG_NR51 & 0x01) outputR += gb.Vol[0] * PU1Table[(int)(soundChannelPos[0])] / 15.0f;
            }
            if((gb.DAC[1]) && (REG_NR52 & 0x02)){
                if(REG_NR51 & 0x20) outputL += gb.Vol[1] * PU2Table[(int)(soundChannelPos[1])] / 15.0f;
                if(REG_NR51 & 0x02) outputR += gb.Vol[1] * PU2Table[(int)(soundChannelPos[1])] / 15.0f;
            }
            if((REG_NR30 & 0x80) && (REG_NR52 & 0x04)){
                if(REG_NR51 & 0x40) outputL += gb.Vol[2] * gb.WAVRAM[(int)(soundChannelPos[2])] / 4.0f;
                if(REG_NR51 & 0x04) outputR += gb.Vol[2] * gb.WAVRAM[(int)(soundChannelPos[2])] / 4.0f;
            }
            if((gb.DAC[3]) && (REG_NR52 & 0x08)){
                bool32 lfsrMode = ((REG_NR43 & 0x08) == 8);
                ch4Samples += freqTableNSE[REG_SOUND4CNT_H & 0xFF] / sampleRate;
                int ch4Out = 0;
                if(gb.ch4LFSR[lfsrMode] & 1){
                    ch4Out++;
                }else{
                    ch4Out--;
                }
                int avgDiv = 1;
                while(ch4Samples >= 1){
                    avgDiv++;
                    bool8 lfsrCarry = 0;
                    if(gb.ch4LFSR[lfsrMode] & 2) lfsrCarry ^= 1;
                    gb.ch4LFSR[lfsrMode] >>= 1;
                    if(gb.ch4LFSR[lfsrMode] & 2) lfsrCarry ^= 1;
                    if(lfsrCarry) gb.ch4LFSR[lfsrMode] |= lfsrMax[lfsrMode];
                    if(gb.ch4LFSR[lfsrMode] & 1){
                        ch4Out++;
                    }else{
                        ch4Out--;
                    }
                    ch4Samples--;
                }
                float sample = ch4Out;
                if(avgDiv > 1) sample /= avgDiv;
                if(REG_NR51 & 0x80) outputL += gb.Vol[3] * sample / 15.0f;
                if(REG_NR51 & 0x08) outputR += gb.Vol[3] * sample / 15.0f;
            }
        }
        outBuffer[0] = outputL / 4.0f;
        outBuffer[1] = outputR / 4.0f;
#endif
    }
#ifdef AUDIO_BACKEND_HQ
    if (fabsf(sDcPrevOutL) < 1e-18f) sDcPrevOutL = 0.0f;
    if (fabsf(sDcPrevOutR) < 1e-18f) sDcPrevOutR = 0.0f;
    if (fabsf(sEqLowL) < 1e-18f) sEqLowL = 0.0f;
    if (fabsf(sEqLowR) < 1e-18f) sEqLowR = 0.0f;
    if (fabsf(sEqHighL) < 1e-18f) sEqHighL = 0.0f;
    if (fabsf(sEqHighR) < 1e-18f) sEqHighR = 0.0f;
    for (u8 ch = 0; ch < 4; ch++)
    {
        if (fabsf(sGainL[ch]) < 1e-18f) sGainL[ch] = 0.0f;
        if (fabsf(sGainR[ch]) < 1e-18f) sGainR[ch] = 0.0f;
    }
    for (u8 ch = 0; ch < 3; ch++)
    {
        if (fabsf(sPunchEnv[ch]) < 1e-18f) sPunchEnv[ch] = 0.0f;
        if (fabsf(sFiltEnv[ch]) < 1e-18f) sFiltEnv[ch] = 0.0f;
        if (fabsf(sChanLp[ch]) < 1e-18f) sChanLp[ch] = 0.0f;
    }
#endif
}


float *cgb_get_buffer(){
    return gb.outBuffer;
}
#endif //PORTABLE