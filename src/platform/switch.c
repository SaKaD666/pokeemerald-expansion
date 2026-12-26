#ifdef TARGET_OS_SWITCH
#include <switch.h>
#ifdef VIDEO_BACKEND_VULKAN
#include <errno.h>
#include <sys/stat.h>
#define VK_USE_PLATFORM_VI_NN
#include <vulkan/vulkan.h>
#endif
#include <malloc.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "global.h"
#include "platform.h"
#include "platform/dma.h"
#include "platform/system.h"
#include "platform/video.h"
#include "main.h"
#include "platform/framedraw.h"
#include "platform/audio_config.h"
#include "cgb_audio.h"

#define SWITCH_FB_WIDTH       1280
#define SWITCH_FB_HEIGHT      720
#define SWITCH_SCALE          4
#define SWITCH_OFFSET_X       ((SWITCH_FB_WIDTH - DISPLAY_WIDTH * SWITCH_SCALE) / 2)
#define SWITCH_OFFSET_Y       ((SWITCH_FB_HEIGHT - DISPLAY_HEIGHT * SWITCH_SCALE) / 2)

#define SWITCH_AUDIO_IN_RATE  ((float)PORTABLE_AUDIO_SAMPLE_RATE)
#define SWITCH_AUDIO_OUT_RATE 48000.0f
#define AUDIO_BUF_COUNT       4
#define AUDIO_BUF_SIZE        0x1000
#define AUDIO_BUF_MAX_FRAMES  (AUDIO_BUF_SIZE / (2 * (s32)sizeof(s16)))

#ifndef VIDEO_BACKEND_VULKAN
static Framebuffer sFb;
static bool sFbInit = false;
static u32 sRgb555ToRgba8888[32768];
static uint16_t sFrameBuffer[DISPLAY_WIDTH * DISPLAY_HEIGHT];
#else
static bool sVkInit = false;
#endif
static bool sAudioInit = false;
static bool sAudioRunning = false;
static AppletHookCookie sAppletHookCookie;
static bool sAppletHookRegistered = false;
static PadState sPad;
static u16 sKeys = 0;
static bool sTurbo = false;
static u32 sTurboFrame = 0;

static AudioOutBuffer sAudioOutBufs[AUDIO_BUF_COUNT];
static s16 *sAudioPcmBufs[AUDIO_BUF_COUNT];
static bool sAudioInFlight[AUDIO_BUF_COUNT];
#ifndef AUDIO_BACKEND_HQ
static float sAudioPrevL = 0.0f;
static float sAudioPrevR = 0.0f;
#endif

extern void AgbMain(void);
extern void DrawFrame(uint16_t *pixels);
extern IntrFunc gIntrTable[];
extern void m4aSoundVSync(void);

#ifdef VIDEO_BACKEND_VULKAN
bool Platform_VkGetRequiredExtensions(u32 *count, const char **outExtensions)
{
    static const char *const kExts[2] = {
        VK_KHR_SURFACE_EXTENSION_NAME,
        VK_NN_VI_SURFACE_EXTENSION_NAME,
    };
    *count = 2;
    if (outExtensions != NULL)
    {
        outExtensions[0] = kExts[0];
        outExtensions[1] = kExts[1];
    }
    return true;
}

VkResult Platform_VkCreateSurface(VkInstance instance, VkSurfaceKHR *outSurface)
{
    PFN_vkCreateViSurfaceNN createViSurfaceNN =
        (PFN_vkCreateViSurfaceNN)vkGetInstanceProcAddr(instance, "vkCreateViSurfaceNN");
    if (createViSurfaceNN == NULL)
        return VK_ERROR_EXTENSION_NOT_PRESENT;

    VkViSurfaceCreateInfoNN ci = {
        .sType = VK_STRUCTURE_TYPE_VI_SURFACE_CREATE_INFO_NN,
        .window = nwindowGetDefault(),
    };
    return createViSurfaceNN(instance, &ci, NULL, outSurface);
}

void Platform_VkGetDrawableSize(u32 *outWidth, u32 *outHeight)
{
    u32 w = 0, h = 0;
    if (R_SUCCEEDED(nwindowGetDimensions(nwindowGetDefault(), &w, &h)) && w > 0 && h > 0)
    {
        *outWidth = w;
        *outHeight = h;
    }
    else
    {
        *outWidth = SWITCH_FB_WIDTH;
        *outHeight = SWITCH_FB_HEIGHT;
    }
}
#else
void Video_GetActiveViewport(s32 *outW, s32 *outH, s32 *outSafeOffX, s32 *outSafeOffY)
{
    if (outW != NULL) *outW = DISPLAY_WIDTH;
    if (outH != NULL) *outH = DISPLAY_HEIGHT;
    if (outSafeOffX != NULL) *outSafeOffX = 0;
    if (outSafeOffY != NULL) *outSafeOffY = 0;
}

static void InitColorLut(void)
{
    for (u32 c = 0; c < 32768; c++)
    {
        u32 r5 = c & 0x1F;
        u32 g5 = (c >> 5) & 0x1F;
        u32 b5 = (c >> 10) & 0x1F;
        u32 r8 = (r5 << 3) | (r5 >> 2);
        u32 g8 = (g5 << 3) | (g5 >> 2);
        u32 b8 = (b5 << 3) | (b5 >> 2);
        sRgb555ToRgba8888[c] = (0xFFu << 24) | (b8 << 16) | (g8 << 8) | r8;
    }
}

static void ClearFramebuffers(void)
{
    for (u32 i = 0; i < 2; i++)
    {
        u32 stride = 0;
        u32 *fb = (u32 *)framebufferBegin(&sFb, &stride);
        if (fb != NULL)
        {
            memset(fb, 0, (size_t)stride * SWITCH_FB_HEIGHT);
            framebufferEnd(&sFb);
        }
    }
}
#endif

static void ApplyOperationModeResolution(void)
{
    NWindow *win = nwindowGetDefault();
    if (!win)
        return;
    if (appletGetOperationMode() == AppletOperationMode_Console)
        nwindowSetDimensions(win, 1920, 1080);
    else
        nwindowSetDimensions(win, 1280, 720);
}

static void DrainReleasedAudioBuffers(void)
{
    AudioOutBuffer *released = NULL;
    u32 releasedCount = 0;
    while (R_SUCCEEDED(audoutGetReleasedAudioOutBuffer(&released, &releasedCount)) && released != NULL)
    {
        for (u32 i = 0; i < AUDIO_BUF_COUNT; i++)
        {
            if (released == &sAudioOutBufs[i])
            {
                sAudioInFlight[i] = false;
                break;
            }
        }
        released = NULL;
        releasedCount = 0;
    }
}

static void SyncAudioInFlight(void)
{
    DrainReleasedAudioBuffers();
    for (u32 i = 0; i < AUDIO_BUF_COUNT; i++)
    {
        bool contains = false;
        if (R_SUCCEEDED(audoutContainsAudioOutBuffer(&sAudioOutBufs[i], &contains)))
            sAudioInFlight[i] = contains;
    }
}

static void OnAppletHook(AppletHookType hook, void *param)
{
    (void)param;
    switch (hook)
    {
    case AppletHookType_OnFocusState:
    {
        AppletFocusState state = appletGetFocusState();
        if (state != AppletFocusState_InFocus)
        {
            Platform_ForceFlushSave();
            if (sAudioInit && sAudioRunning)
            {
                audoutStopAudioOut();
                sAudioRunning = false;
#ifndef AUDIO_BACKEND_HQ
                sAudioPrevL = 0.0f;
                sAudioPrevR = 0.0f;
#endif
                if (hosversionAtLeast(4, 0, 0))
                {
                    bool flushed = false;
                    audoutFlushAudioOutBuffers(&flushed);
                }
                SyncAudioInFlight();
            }
        }
        else
        {
            if (sAudioInit && !sAudioRunning)
            {
                SyncAudioInFlight();
                if (R_SUCCEEDED(audoutStartAudioOut()))
                    sAudioRunning = true;
            }
        }
        break;
    }
    case AppletHookType_OnResume:
        if (sAudioInit && !sAudioRunning && appletGetFocusState() == AppletFocusState_InFocus)
        {
            SyncAudioInFlight();
            if (R_SUCCEEDED(audoutStartAudioOut()))
                sAudioRunning = true;
        }
        break;
#ifdef VIDEO_BACKEND_VULKAN
    case AppletHookType_OnOperationMode:
        ApplyOperationModeResolution();
        Video_RequestSwapchainRecreate();
        break;
#endif
    case AppletHookType_OnExitRequest:
        Platform_ForceFlushSave();
        break;
    default:
        break;
    }
}

static void SwitchShutdown(void)
{
    Platform_ForceFlushSave();
    if (sAppletHookRegistered)
    {
        appletUnhook(&sAppletHookCookie);
        sAppletHookRegistered = false;
    }
    if (sAudioInit)
    {
        if (sAudioRunning)
        {
            audoutStopAudioOut();
            sAudioRunning = false;
            DrainReleasedAudioBuffers();
        }
        audoutExit();
        sAudioInit = false;
    }
    for (u32 i = 0; i < AUDIO_BUF_COUNT; i++)
    {
        free(sAudioPcmBufs[i]);
        sAudioPcmBufs[i] = NULL;
        sAudioInFlight[i] = false;
    }
#ifndef AUDIO_BACKEND_HQ
    sAudioPrevL = 0.0f;
    sAudioPrevR = 0.0f;
#endif
#ifdef VIDEO_BACKEND_VULKAN
    if (sVkInit)
    {
        Video_Shutdown();
        sVkInit = false;
    }
#else
    if (sFbInit)
    {
        framebufferClose(&sFb);
        sFbInit = false;
    }
#endif
}

void Platform_Shutdown(void)
{
    SwitchShutdown();
}

#ifndef VIDEO_BACKEND_VULKAN
static void PresentFrame(void)
{
    u32 stride = 0;
    u32 *fb = (u32 *)framebufferBegin(&sFb, &stride);
    if (fb == NULL)
        return;

    u32 stridePixels = stride / sizeof(u32);
    for (u32 y = 0; y < DISPLAY_HEIGHT; y++)
    {
        const uint16_t *srcRow = &sFrameBuffer[y * DISPLAY_WIDTH];
        u32 dstY = SWITCH_OFFSET_Y + y * SWITCH_SCALE;
        u32 *dstRow0 = fb + dstY * stridePixels + SWITCH_OFFSET_X;

        for (u32 x = 0; x < DISPLAY_WIDTH; x++)
        {
            u32 rgba = sRgb555ToRgba8888[srcRow[x] & 0x7FFF];
            u32 *dst = dstRow0 + x * SWITCH_SCALE;
            dst[0] = rgba;
            dst[1] = rgba;
            dst[2] = rgba;
            dst[3] = rgba;
        }
        for (u32 s = 1; s < SWITCH_SCALE; s++)
        {
            memcpy(fb + (dstY + s) * stridePixels + SWITCH_OFFSET_X,
                   dstRow0,
                   DISPLAY_WIDTH * SWITCH_SCALE * sizeof(u32));
        }
    }

    framebufferEnd(&sFb);
}
#endif

static void UpdateInput(void)
{
    padUpdate(&sPad);
    u64 held = padGetButtons(&sPad);
#ifdef VIDEO_BACKEND_VULKAN
    u64 down = padGetButtonsDown(&sPad);
    // Raccourcis Vulkan sans conflit avec R + Start (menu debug overworld)
    if (down & HidNpadButton_StickL)
        Video_CycleAspectMode();
    if (down & HidNpadButton_StickR)
        Video_ToggleLcdFilter();
    // Note: aucun hook plateforme expose pour un raccourci Minus + Plus.
#endif
    u16 mask = 0;

    if (held & HidNpadButton_A)
        mask |= A_BUTTON;
    if (held & HidNpadButton_B)
        mask |= B_BUTTON;
#ifdef PORTABLE
    // Autofire : 1 frame ON / 3 frames OFF
    if ((sTurboFrame & 3) == 0)
    {
        if (held & HidNpadButton_X)
            mask |= A_BUTTON;
        if (held & HidNpadButton_Y)
            mask |= B_BUTTON;
    }
#endif
    if (held & HidNpadButton_Plus)
        mask |= START_BUTTON;
    if (held & HidNpadButton_Minus)
        mask |= SELECT_BUTTON;
    if (held & HidNpadButton_L)
        mask |= L_BUTTON;
    if (held & HidNpadButton_R)
        mask |= R_BUTTON;
    if (held & (HidNpadButton_Up | HidNpadButton_StickLUp | HidNpadButton_StickRUp))
        mask |= DPAD_UP;
    if (held & (HidNpadButton_Down | HidNpadButton_StickLDown | HidNpadButton_StickRDown))
        mask |= DPAD_DOWN;
    if (held & (HidNpadButton_Left | HidNpadButton_StickLLeft | HidNpadButton_StickRLeft))
        mask |= DPAD_LEFT;
    if (held & (HidNpadButton_Right | HidNpadButton_StickLRight | HidNpadButton_StickRRight))
        mask |= DPAD_RIGHT;

    sTurbo = (held & (HidNpadButton_ZL | HidNpadButton_ZR)) != 0;
    sKeys = mask;
}

u16 Platform_GetKeyInput(void)
{
    REG_KEYINPUT = KEYS_MASK & (u16)~sKeys;
    return sKeys;
}

bool Platform_ShouldRunAudio(void)
{
    return !sTurbo || ((sTurboFrame & 3) == 0);
}

void VBlankIntrWait(void)
{
    if (!appletMainLoop())
    {
        SwitchShutdown();
        exit(EXIT_SUCCESS);
    }

    UpdateInput();

    REG_VCOUNT = 161;
    sTurboFrame++;
    RunDMAsAndVBlank();
    Platform_FlushSaveIfDirty();
    if (Platform_ShouldRunAudio())
    {
        m4aSoundVSync();
#ifdef VIDEO_BACKEND_VULKAN
        Video_PresentPpuFrame();
#else
        memset(sFrameBuffer, 0, sizeof(sFrameBuffer));
        DrawFrame(sFrameBuffer);
        PresentFrame();
#endif
    }
}

static s16 ClampFloatToS16(float sample)
{
    if (sample > 1.0f)
        sample = 1.0f;
    else if (sample < -1.0f)
        sample = -1.0f;
    return (s16)(sample * 32767.0f);
}

void Platform_QueueAudio(float *audioBuffer, s32 byteCount)
{
    if (!sAudioInit || !sAudioRunning || audioBuffer == NULL || byteCount <= 0)
        return;

    DrainReleasedAudioBuffers();

    s32 slot = -1;
    for (s32 i = 0; i < AUDIO_BUF_COUNT; i++)
    {
        if (!sAudioInFlight[i])
        {
            slot = i;
            break;
        }
    }
    if (slot < 0)
        return;

    s32 inFrames = byteCount / (s32)(2 * sizeof(float));
    if (inFrames <= 0)
        return;

    s16 *dst = sAudioPcmBufs[slot];
#ifdef AUDIO_BACKEND_HQ
    s32 outFrames = inFrames;
    if (outFrames > AUDIO_BUF_MAX_FRAMES)
        outFrames = AUDIO_BUF_MAX_FRAMES;

    for (s32 i = 0; i < outFrames; i++)
    {
        dst[i * 2] = ClampFloatToS16(audioBuffer[i * 2]);
        dst[i * 2 + 1] = ClampFloatToS16(audioBuffer[i * 2 + 1]);
    }
#else
    s32 outFrames = (s32)((float)inFrames * (SWITCH_AUDIO_OUT_RATE / SWITCH_AUDIO_IN_RATE) + 0.5f);
    if (outFrames <= 0)
        return;
    if (outFrames > AUDIO_BUF_MAX_FRAMES)
        outFrames = AUDIO_BUF_MAX_FRAMES;

    double ratio = (double)inFrames / (double)outFrames;
    for (s32 i = 0; i < outFrames; i++)
    {
        double srcPos = (double)(i + 1) * ratio - 1.0;
        float frac;
        float l0, l1, r0, r1;

        if (srcPos < 0.0)
        {
            frac = (float)(srcPos + 1.0);
            l0 = sAudioPrevL;
            l1 = audioBuffer[0];
            r0 = sAudioPrevR;
            r1 = audioBuffer[1];
        }
        else
        {
            s32 idx0 = (s32)srcPos;
            if (idx0 >= inFrames)
                idx0 = inFrames - 1;
            s32 idx1 = idx0 + 1;
            if (idx1 >= inFrames)
                idx1 = inFrames - 1;
            frac = (float)(srcPos - (double)idx0);

            l0 = audioBuffer[idx0 * 2];
            l1 = audioBuffer[idx1 * 2];
            r0 = audioBuffer[idx0 * 2 + 1];
            r1 = audioBuffer[idx1 * 2 + 1];
        }

        float l = l0 + (l1 - l0) * frac;
        float r = r0 + (r1 - r0) * frac;

        dst[i * 2] = ClampFloatToS16(l);
        dst[i * 2 + 1] = ClampFloatToS16(r);
    }
#endif

    sAudioOutBufs[slot].next = NULL;
    sAudioOutBufs[slot].buffer = dst;
    sAudioOutBufs[slot].buffer_size = AUDIO_BUF_SIZE;
    sAudioOutBufs[slot].data_size = (u64)outFrames * 2 * sizeof(s16);
    sAudioOutBufs[slot].data_offset = 0;

    if (R_SUCCEEDED(audoutAppendAudioOutBuffer(&sAudioOutBufs[slot])))
    {
        sAudioInFlight[slot] = true;
#ifndef AUDIO_BACKEND_HQ
        sAudioPrevL = audioBuffer[(inFrames - 1) * 2];
        sAudioPrevR = audioBuffer[(inFrames - 1) * 2 + 1];
#endif
    }
}

void IntrMain(void)
{
    if (REG_IF & INTR_FLAG_VBLANK)
        gIntrTable[4]();
}

int main(int argc, char *argv[])
{
    (void)argc;
    (void)argv;

    ApplyOperationModeResolution();

#ifdef VIDEO_BACKEND_VULKAN
    if (!Video_Init())
        return 1;
    sVkInit = true;
#else
    InitColorLut();

    NWindow *win = nwindowGetDefault();
    if (R_FAILED(framebufferCreate(&sFb, win, SWITCH_FB_WIDTH, SWITCH_FB_HEIGHT, PIXEL_FORMAT_RGBA_8888, 2)))
        return 1;
    sFbInit = true;
    framebufferMakeLinear(&sFb);
    ClearFramebuffers();
#endif

    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    padInitializeDefault(&sPad);

    cgb_audio_init((u32)SWITCH_AUDIO_IN_RATE);
    bool buffersOk = true;
    for (u32 i = 0; i < AUDIO_BUF_COUNT; i++)
    {
        sAudioPcmBufs[i] = (s16 *)memalign(0x1000, AUDIO_BUF_SIZE);
        if (sAudioPcmBufs[i] == NULL)
        {
            buffersOk = false;
            break;
        }
        memset(sAudioPcmBufs[i], 0, AUDIO_BUF_SIZE);
        sAudioInFlight[i] = false;
    }

    if (buffersOk && R_SUCCEEDED(audoutInitialize()))
    {
        sAudioInit = true;
        if (R_SUCCEEDED(audoutStartAudioOut()))
        {
            sAudioRunning = true;
        }
        else
        {
            audoutExit();
            sAudioInit = false;
        }
    }

    appletHook(&sAppletHookCookie, OnAppletHook, NULL);
    sAppletHookRegistered = true;

    AgbMain();

    SwitchShutdown();
    return 0;
}
#endif
