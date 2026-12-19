#ifndef GUARD_SYSTEM_H
#define GUARD_SYSTEM_H
#include <stdbool.h>

void RunDMAsAndVBlank(void);
void AudioUpdate(void);
bool Platform_ShouldRunAudio(void);
u16 Platform_GetKeyInput(void);
#define ENTER_VBLANK() REG_VCOUNT = 161
#endif