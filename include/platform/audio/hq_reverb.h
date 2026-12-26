#ifndef GUARD_PLATFORM_AUDIO_HQ_REVERB_H
#define GUARD_PLATFORM_AUDIO_HQ_REVERB_H

#if defined(PORTABLE) && defined(AUDIO_BACKEND_HQ)

#include "gba/types.h"

void HqReverb_Init(void);
void HqReverb_Clear(void);
void HqReverb_Process(float *stereoBuf, u16 frameCount, u8 reverbLevel);

#endif // defined(PORTABLE) && defined(AUDIO_BACKEND_HQ)

#endif // GUARD_PLATFORM_AUDIO_HQ_REVERB_H
