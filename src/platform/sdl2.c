#ifdef PLATFORM_SDL2
#include <SDL2/SDL.h>
#ifdef VIDEO_BACKEND_VULKAN
#include <SDL2/SDL_vulkan.h>
#endif
#include <stdbool.h>
#include <stdlib.h>
#include "global.h"
#include "platform.h"
#include "platform/dma.h"
#include "platform/system.h"
#include "platform/video.h"
#include "main.h"
#include "platform/framedraw.h"
#include "platform/audio_config.h"
#include "cgb_audio.h"

#define SDL_AUDIO_SAMPLE_RATE      PORTABLE_AUDIO_SAMPLE_RATE
#define SDL_AUDIO_MAX_QUEUED_BYTES PORTABLE_AUDIO_MAX_QUEUED_BYTES

static SDL_Window *sdlWindow;
#ifndef VIDEO_BACKEND_VULKAN
static SDL_Renderer *sdlRenderer;
static SDL_Texture *sdlTexture;
#endif
static u16 sKeys;
static bool isRunning = true;
static bool sTurbo = false;
static u32 sTurboFrame;
static Uint64 sNextVBlankPerf = 0;
static SDL_AudioDeviceID sAudioDevice;
static bool sShutdownDone = false;

extern void AgbMain(void);
extern void MainLoop(void);
extern void DrawFrame(uint16_t *pixels);
extern IntrFunc gIntrTable[];
extern void m4aSoundVSync(void);

#ifdef VIDEO_BACKEND_VULKAN
bool Platform_VkGetRequiredExtensions(u32 *count, const char **outExtensions)
{
    return SDL_Vulkan_GetInstanceExtensions(sdlWindow, count, outExtensions) == SDL_TRUE;
}

VkResult Platform_VkCreateSurface(VkInstance instance, VkSurfaceKHR *outSurface)
{
    if (SDL_Vulkan_CreateSurface(sdlWindow, instance, outSurface) != SDL_TRUE)
        return VK_ERROR_SURFACE_LOST_KHR;
    return VK_SUCCESS;
}

void Platform_VkGetDrawableSize(u32 *outWidth, u32 *outHeight)
{
    int w = 0, h = 0;
    SDL_Vulkan_GetDrawableSize(sdlWindow, &w, &h);
    *outWidth = w > 0 ? (u32)w : 0;
    *outHeight = h > 0 ? (u32)h : 0;
}
#else
void Video_GetActiveViewport(s32 *outW, s32 *outH, s32 *outSafeOffX, s32 *outSafeOffY)
{
    if (outW != NULL) *outW = DISPLAY_WIDTH;
    if (outH != NULL) *outH = DISPLAY_HEIGHT;
    if (outSafeOffX != NULL) *outSafeOffX = 0;
    if (outSafeOffY != NULL) *outSafeOffY = 0;
}

void VDraw(SDL_Texture *texture)
{
    static uint16_t image[DISPLAY_WIDTH * DISPLAY_HEIGHT];
    memset(image, 0, sizeof(image));
    DrawFrame(image);
    SDL_UpdateTexture(texture, NULL, image, DISPLAY_WIDTH * sizeof(Uint16));
}
#endif

u16 Platform_GetKeyInput(void)
{
    REG_KEYINPUT = KEYS_MASK & (u16)~sKeys;
    return sKeys;
}

static void ProcessEvents(void)
{
    SDL_Event event;
    while (SDL_PollEvent(&event))
    {
        if (event.type == SDL_QUIT)
            isRunning = false;
        else if (event.type == SDL_WINDOWEVENT
              && (event.window.event == SDL_WINDOWEVENT_FOCUS_LOST
               || event.window.event == SDL_WINDOWEVENT_MINIMIZED))
        {
            sKeys = 0;
            sTurbo = false;
        }
        else if (event.type == SDL_KEYDOWN || event.type == SDL_KEYUP)
        {
#ifdef VIDEO_BACKEND_VULKAN
            if (event.type == SDL_KEYDOWN && event.key.repeat == 0)
            {
                if (event.key.keysym.sym == SDLK_F2)
                {
                    Video_CycleAspectMode();
                    continue;
                }
                if (event.key.keysym.sym == SDLK_F3)
                {
                    Video_ToggleLcdFilter();
                    continue;
                }
            }
#endif
            u16 mask = 0;
            switch (event.key.keysym.scancode)
            {
                case SDL_SCANCODE_Z: mask = A_BUTTON; break;
                case SDL_SCANCODE_X: mask = B_BUTTON; break;
                case SDL_SCANCODE_RETURN: mask = START_BUTTON; break;
                case SDL_SCANCODE_BACKSLASH: mask = SELECT_BUTTON; break;
                case SDL_SCANCODE_BACKSPACE: mask = SELECT_BUTTON; break;
                case SDL_SCANCODE_RSHIFT: mask = SELECT_BUTTON; break;
                case SDL_SCANCODE_A: mask = L_BUTTON; break;
                case SDL_SCANCODE_S: mask = R_BUTTON; break;
                case SDL_SCANCODE_UP: mask = DPAD_UP; break;
                case SDL_SCANCODE_DOWN: mask = DPAD_DOWN; break;
                case SDL_SCANCODE_LEFT: mask = DPAD_LEFT; break;
                case SDL_SCANCODE_RIGHT: mask = DPAD_RIGHT; break;
                case SDL_SCANCODE_SPACE:
                    sTurbo = event.type == SDL_KEYDOWN;
                    break;
                default:
                    switch (event.key.keysym.sym)
                    {
                        case SDLK_z: mask = A_BUTTON; break;
                        case SDLK_x: mask = B_BUTTON; break;
                        case SDLK_RETURN: mask = START_BUTTON; break;
                        case SDLK_BACKSLASH: case SDLK_BACKSPACE: case SDLK_RSHIFT: mask = SELECT_BUTTON; break;
                        case SDLK_a: mask = L_BUTTON; break;
                        case SDLK_s: mask = R_BUTTON; break;
                        case SDLK_UP: mask = DPAD_UP; break;
                        case SDLK_DOWN: mask = DPAD_DOWN; break;
                        case SDLK_LEFT: mask = DPAD_LEFT; break;
                        case SDLK_RIGHT: mask = DPAD_RIGHT; break;
                        case SDLK_SPACE:
                            sTurbo = event.type == SDL_KEYDOWN;
                            break;
                        default: break;
                    }
                    break;
            }
            if (event.type == SDL_KEYDOWN)
                sKeys |= mask;
            else
                sKeys &= (u16)~mask;
        }
    }
}

bool Platform_ShouldRunAudio(void)
{
    return !sTurbo || ((sTurboFrame & 3) == 0);
}

void Platform_Shutdown(void)
{
    if (sShutdownDone)
        return;
    sShutdownDone = true;

    Platform_ForceFlushSave();
    if (sAudioDevice != 0)
    {
        SDL_CloseAudioDevice(sAudioDevice);
        sAudioDevice = 0;
    }
#ifdef VIDEO_BACKEND_VULKAN
    Video_Shutdown();
#else
    if (sdlTexture != NULL)
    {
        SDL_DestroyTexture(sdlTexture);
        sdlTexture = NULL;
    }
    if (sdlRenderer != NULL)
    {
        SDL_DestroyRenderer(sdlRenderer);
        sdlRenderer = NULL;
    }
#endif
    if (sdlWindow != NULL)
    {
        SDL_DestroyWindow(sdlWindow);
        sdlWindow = NULL;
    }
    SDL_Quit();
}

void VBlankIntrWait(void)
{
    ProcessEvents();
    if (!isRunning)
    {
        Platform_Shutdown();
        exit(EXIT_SUCCESS);
    }

    REG_VCOUNT = 161;
    sTurboFrame++;
    RunDMAsAndVBlank();
#ifdef VIDEO_BACKEND_VULKAN
    if (Platform_ShouldRunAudio())
    {
        m4aSoundVSync();
        Video_PresentPpuFrame();
    }
#else
    if (Platform_ShouldRunAudio())
        m4aSoundVSync();
    VDraw(sdlTexture);

    if (Platform_ShouldRunAudio())
    {
        SDL_RenderCopy(sdlRenderer, sdlTexture, NULL, NULL);
        SDL_RenderPresent(sdlRenderer);
    }
#endif

    if (sTurbo)
    {
        sNextVBlankPerf = 0;
    }
    else
    {
        Uint64 freq = SDL_GetPerformanceFrequency();
        Uint64 targetTicks = freq / 60;
        Uint64 now = SDL_GetPerformanceCounter();
        if (sNextVBlankPerf == 0 || now >= sNextVBlankPerf)
        {
            sNextVBlankPerf = now + targetTicks;
        }
        else
        {
            double remainingMs = ((double)(sNextVBlankPerf - now) * 1000.0) / (double)freq;
            if (remainingMs > 1.5)
                SDL_Delay((Uint32)(remainingMs - 1.0));
            sNextVBlankPerf += targetTicks;
        }
    }
    Platform_FlushSaveIfDirty();
}

void Platform_QueueAudio(float *audioBuffer, s32 byteCount)
{
    if (sAudioDevice != 0 && SDL_GetQueuedAudioSize(sAudioDevice) < SDL_AUDIO_MAX_QUEUED_BYTES)
        SDL_QueueAudio(sAudioDevice, audioBuffer, byteCount);
}

void IntrMain(void)
{
    if (REG_IF & INTR_FLAG_VBLANK)
        gIntrTable[4]();
}

int main(void)
{
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO) < 0)
        return 1;

#ifdef VIDEO_BACKEND_VULKAN
    sdlWindow = SDL_CreateWindow("pokeemerald-expansion", SDL_WINDOWPOS_CENTERED,
                                  SDL_WINDOWPOS_CENTERED, 1280, 720,
                                  SDL_WINDOW_SHOWN | SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE);
    if (sdlWindow == NULL)
    {
        fprintf(stderr, "SDL_CreateWindow(Vulkan) failed: %s\n", SDL_GetError());
        SDL_Quit();
        return 1;
    }
    if (!Video_Init())
    {
        SDL_DestroyWindow(sdlWindow);
        SDL_Quit();
        return 1;
    }
#else
    sdlWindow = SDL_CreateWindow("pokeemerald-expansion", SDL_WINDOWPOS_CENTERED,
                                  SDL_WINDOWPOS_CENTERED, DISPLAY_WIDTH * 2,
                                  DISPLAY_HEIGHT * 2, SDL_WINDOW_SHOWN);
    if (sdlWindow == NULL)
    {
        SDL_Quit();
        return 1;
    }

    sdlRenderer = SDL_CreateRenderer(sdlWindow, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (sdlRenderer == NULL)
    {
        sdlRenderer = SDL_CreateRenderer(sdlWindow, -1, SDL_RENDERER_SOFTWARE);
    }
    if (sdlRenderer == NULL)
    {
        SDL_DestroyWindow(sdlWindow);
        SDL_Quit();
        return 1;
    }

    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "0");
    SDL_RenderSetLogicalSize(sdlRenderer, DISPLAY_WIDTH, DISPLAY_HEIGHT);
    sdlTexture = SDL_CreateTexture(sdlRenderer, SDL_PIXELFORMAT_ABGR1555,
                                   SDL_TEXTUREACCESS_STREAMING,
                                   DISPLAY_WIDTH, DISPLAY_HEIGHT);
    if (sdlTexture == NULL)
    {
        SDL_DestroyRenderer(sdlRenderer);
        SDL_DestroyWindow(sdlWindow);
        SDL_Quit();
        return 1;
    }
#endif

    SDL_AudioSpec want, have;
    SDL_zero(want);
    want.freq = SDL_AUDIO_SAMPLE_RATE;
    want.format = AUDIO_F32;
    want.channels = 2;
    want.samples = 512;
    cgb_audio_init(want.freq);
    sAudioDevice = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
    if (sAudioDevice == 0)
    {
        fprintf(stderr, "SDL_OpenAudioDevice failed: %s\n", SDL_GetError());
#ifdef VIDEO_BACKEND_VULKAN
        Video_Shutdown();
#else
        SDL_DestroyTexture(sdlTexture);
        SDL_DestroyRenderer(sdlRenderer);
#endif
        SDL_DestroyWindow(sdlWindow);
        SDL_Quit();
        return 1;
    }
    if (have.format != AUDIO_F32)
        fprintf(stderr, "SDL audio format negotiated as %u instead of AUDIO_F32\n", (unsigned)have.format);
    SDL_PauseAudioDevice(sAudioDevice, 0);

    AgbMain();

    Platform_Shutdown();
    return 0;
}
#endif
