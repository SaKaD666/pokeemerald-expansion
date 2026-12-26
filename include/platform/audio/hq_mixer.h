#ifndef GUARD_PLATFORM_AUDIO_HQ_MIXER_H
#define GUARD_PLATFORM_AUDIO_HQ_MIXER_H

#if defined(PORTABLE) && defined(AUDIO_BACKEND_HQ)

void HqAudio_Init(void);
void HqAudio_Clear(void);

#endif // defined(PORTABLE) && defined(AUDIO_BACKEND_HQ)

#endif // GUARD_PLATFORM_AUDIO_HQ_MIXER_H
