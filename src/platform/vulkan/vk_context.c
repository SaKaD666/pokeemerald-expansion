#ifdef VIDEO_BACKEND_VULKAN
#include "global.h"
#include "platform/video.h"
#include "platform/vk_ppu.h"
#include "present.vert.spv.h"
#include "present.frag.spv.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef VK_PERF_LOG
#include <errno.h>
#include <stdarg.h>
#include <time.h>
#ifdef TARGET_OS_SWITCH
#include <sys/stat.h>
#define VK_PERF_LOG_DIR  "sdmc:/switch/pokeemerald-expansion"
#define VK_PERF_LOG_PATH VK_PERF_LOG_DIR "/vk_perf.log"
#endif
#endif

#define VK_FRAMES_IN_FLIGHT 2
#define VK_FRAME_MAX_W      512
#define VK_FRAME_MAX_H      288
#define VK_MAX_EXTENSIONS   16
#define VK_MAX_SWAP_IMAGES  8
#define VK_LCD_MIN_SCALE    3
#define VK_LCD_MAX_SCALE    12
#define VK_LCD_TILE_COUNT   (VK_LCD_MAX_SCALE - VK_LCD_MIN_SCALE + 1)

struct PresentPushConstants
{
    float    frameUvScaleX;
    float    frameUvScaleY;
    float    frameW;
    float    frameH;
    float    lcdStrength;
    float    brightness;
    float    contrast;
    float    saturation;
    float    gamma;
    float    warmth;
    uint32_t intScale;
    uint32_t colorGradeActive;
    uint32_t lcdMx[8];
    uint32_t lcdMy[2];
};
_Static_assert(sizeof(struct PresentPushConstants) == 88, "PresentPushConstants must match std430 layout (88 bytes)");

struct VkContext
{
    bool initialized;

    VkInstance instance;
    VkSurfaceKHR surface;
    VkPhysicalDevice physicalDevice;
    VkDevice device;
    u32 graphicsQueueFamily;
    u32 presentQueueFamily;
    VkQueue graphicsQueue;
    VkQueue presentQueue;

    VkSwapchainKHR swapchain;
    VkFormat swapchainFormat;
    VkColorSpaceKHR swapchainColorSpace;
    VkExtent2D swapchainExtent;
    u32 swapchainImageCount;
    VkImage swapchainImages[VK_MAX_SWAP_IMAGES];
    VkImageView swapchainViews[VK_MAX_SWAP_IMAGES];
    VkFramebuffer framebuffers[VK_MAX_SWAP_IMAGES];
    VkSemaphore renderFinished[VK_MAX_SWAP_IMAGES];
    VkFence imagesInFlight[VK_MAX_SWAP_IMAGES];

    VkRenderPass renderPass;
    VkRenderPass renderPassNoClear;
    VkDescriptorSetLayout descriptorSetLayout;
    VkPipelineLayout pipelineLayout;
    VkPipeline pipeline;
    VkPipeline pipelineFastLcd;
    VkPipeline pipelineFastRaw;
    VkDescriptorPool descriptorPool;
    VkDescriptorSet presentDescSets[VK_FRAMES_IN_FLIGHT][VK_LCD_TILE_COUNT];

    VkCommandPool commandPool;
    VkCommandBuffer commandBuffers[VK_FRAMES_IN_FLIGHT];
    VkSemaphore imageAvailable[VK_FRAMES_IN_FLIGHT];
    VkFence inFlight[VK_FRAMES_IN_FLIGHT];
    u32 currentFrame;

    VkImage frameImage[VK_FRAMES_IN_FLIGHT];
    VkDeviceMemory frameImageMem[VK_FRAMES_IN_FLIGHT];
    VkImageView frameImageView[VK_FRAMES_IN_FLIGHT];
    VkSampler frameSampler;

    VkImage lcdTileImages[VK_LCD_TILE_COUNT];
    VkDeviceMemory lcdTileMem[VK_LCD_TILE_COUNT];
    VkImageView lcdTileViews[VK_LCD_TILE_COUNT];
    VkSampler lcdTileSampler;
    uint32_t lcdMxPacked[VK_LCD_TILE_COUNT][8];
    uint32_t lcdMyPacked[VK_LCD_TILE_COUNT][2];

    u32 lastDrawableW;
    u32 lastDrawableH;
    bool needsRecreate;
#ifdef VK_PERF_LOG
    float timestampPeriod;
    u32 timestampValidBits;
    VkQueryPool timestampPool;
    bool tsSubmitted[VK_FRAMES_IN_FLIGHT];
    u32 lastIntScale;
    u32 lastLcdOn;
#endif
};

static struct VkContext sVk;

#ifdef VK_PERF_LOG
static void VkPerfLogReset(void)
{
#ifdef TARGET_OS_SWITCH
    if (mkdir("sdmc:/switch", 0777) != 0 && errno != EEXIST)
        return;
    if (mkdir(VK_PERF_LOG_DIR, 0777) != 0 && errno != EEXIST)
        return;
    FILE *fp = fopen(VK_PERF_LOG_PATH, "w");
    if (fp != NULL)
        fclose(fp);
#endif
}

static void VkPerfLog(const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    vfprintf(stderr, fmt, args);
    va_end(args);
    fputc('\n', stderr);
#ifdef TARGET_OS_SWITCH
    FILE *fp = fopen(VK_PERF_LOG_PATH, "a");
    if (fp != NULL)
    {
        va_start(args, fmt);
        vfprintf(fp, fmt, args);
        va_end(args);
        fputc('\n', fp);
        fflush(fp);
        fclose(fp);
    }
#endif
}

static u64 VkPerfNowUs(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (u64)ts.tv_sec * 1000000ULL + (u64)(ts.tv_nsec / 1000L);
}
#endif
static struct LcdShaderParams sLcdParams = { 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 0.0f };
static enum VideoAspectMode sAspectMode = VIDEO_ASPECT_AUTO;
static bool sLcdFilterEnabled = true;

static const char *const sAspectModeNames[VIDEO_ASPECT_COUNT] = {
    "Auto",
    "3:2",
    "4:3",
    "8:7",
    "16:10",
    "16:9",
};

void Video_CycleAspectMode(void)
{
    sAspectMode = (enum VideoAspectMode)((sAspectMode + 1) % VIDEO_ASPECT_COUNT);
    fprintf(stderr, "Video: aspect=%s\n", Video_GetAspectModeName(sAspectMode));
}

enum VideoAspectMode Video_GetAspectMode(void)
{
    return sAspectMode;
}

const char *Video_GetAspectModeName(enum VideoAspectMode mode)
{
    if (mode < 0 || mode >= VIDEO_ASPECT_COUNT)
        return "Auto";
    return sAspectModeNames[mode];
}

void Video_ToggleLcdFilter(void)
{
    sLcdFilterEnabled = !sLcdFilterEnabled;
    fprintf(stderr, "Video: lcd=%s\n", sLcdFilterEnabled ? "ON" : "OFF");
}

bool Video_IsLcdFilterEnabled(void)
{
    return sLcdFilterEnabled;
}

void Video_SetShaderParams(const struct LcdShaderParams *params)
{
    if (params != NULL)
        sLcdParams = *params;
}

void Video_GetShaderParams(struct LcdShaderParams *outParams)
{
    if (outParams != NULL)
        *outParams = sLcdParams;
}

void Video_ResetShaderParams(void)
{
    sLcdParams = (struct LcdShaderParams){ 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 0.0f };
}

static double ClampDouble(double v, double lo, double hi)
{
    if (v < lo)
        return lo;
    if (v > hi)
        return hi;
    return v;
}

static double SmoothStep(double e0, double e1, double x)
{
    double t = ClampDouble((x - e0) / (e1 - e0), 0.0, 1.0);
    return t * t * (3.0 - 2.0 * t);
}

static void BuildLcdTile2D(int scale, u8 *tile, uint32_t outMx[8], uint32_t outMy[2])
{
    if (scale < VK_LCD_MIN_SCALE)
        scale = VK_LCD_MIN_SCALE;
    if (scale > VK_LCD_MAX_SCALE)
        scale = VK_LCD_MAX_SCALE;

    const double cfg_grid = 0.30;
    const double cfg_balance = 0.60;
    const double cfg_subpixels = 0.20;
    const double cfg_brightness = 1.25;
    const double TAU = 6.283185307179586;
    const double PI = 3.141592653589793;
    const double COS_TAU_6 = 0.5;
    const double SIN_TAU_6 = 0.866025403784439;

    double f = 1.0 / (double)scale;
    double fade = 1.0 - SmoothStep(0.34, 0.5, f);
    double hh = 0.4995 * f;
    double sinY = sin(TAU * hh);
    double amp_x = ClampDouble(cfg_grid * 2.0 * cfg_balance, 0.0, 1.0) * fade;
    double amp_y = ClampDouble(cfg_grid * 2.0 * (1.0 - cfg_balance), 0.0, 1.0) * fade;
    double k_x = amp_x / TAU;
    double k_y = amp_y / TAU;
    double invNorm_x = 1.0 / (2.0 * hh * (1.0 + amp_x));
    double invNorm_y = 1.0 / (2.0 * hh * (1.0 + amp_y));

    double ac = 0.0;
    double invSqrtCorr[3] = { 1.0, 1.0, 1.0 };
    if (cfg_subpixels > 0.0)
    {
        double sx = PI * f;
        double sinc = sin(sx) / sx;
        ac = cfg_subpixels * sinc * fade;
        double M = amp_x * sinc;
        double c_rb = 1.0 - 0.5 * M * ac * COS_TAU_6;
        double c_g = 1.0 - 0.5 * M * ac * (-1.0);
        invSqrtCorr[0] = 1.0 / sqrt(fmax(c_rb, 1e-3));
        invSqrtCorr[2] = invSqrtCorr[0];
        invSqrtCorr[1] = 1.0 / sqrt(fmax(c_g, 1e-3));
    }

    double mx[VK_LCD_MAX_SCALE][3];
    double my[VK_LCD_MAX_SCALE];
    for (int r = 0; r < scale; r++)
    {
        double X = TAU * (double)r / (double)scale;
        double gx = fmax(2.0 * hh - k_x * (2.0 * cos(X) * sinY), 1e-6) * invNorm_x;
        double gy = fmax(2.0 * hh - k_y * (2.0 * cos(X) * sinY), 1e-6) * invNorm_y;
        double cr = 1.0 + ac * (COS_TAU_6 * cos(X) + SIN_TAU_6 * sin(X));
        double cg = 1.0 + ac * (-cos(X));
        double cb = 3.0 - cr - cg;
        double st[3] = { cr * invSqrtCorr[0], cg * invSqrtCorr[1], cb * invSqrtCorr[2] };
        double base = gx * cfg_brightness;
        mx[r][0] = sqrt(fmax(st[0] * base, 0.0));
        mx[r][1] = sqrt(fmax(st[1] * base, 0.0));
        mx[r][2] = sqrt(fmax(st[2] * base, 0.0));
        my[r] = sqrt(fmax(gy, 0.0));
    }

    if (outMx != NULL && outMy != NULL && scale <= 8)
    {
        memset(outMx, 0, 8 * sizeof(uint32_t));
        memset(outMy, 0, 2 * sizeof(uint32_t));
        for (int r = 0; r < scale; r++)
        {
            u32 r8 = (u32)(ClampDouble(mx[r][0] * 0.5, 0.0, 1.0) * 255.0 + 0.5);
            u32 g8 = (u32)(ClampDouble(mx[r][1] * 0.5, 0.0, 1.0) * 255.0 + 0.5);
            u32 b8 = (u32)(ClampDouble(mx[r][2] * 0.5, 0.0, 1.0) * 255.0 + 0.5);
            outMx[r] = r8 | (g8 << 8) | (b8 << 16) | (255u << 24);

            u32 my8 = (u32)(ClampDouble(my[r], 0.0, 1.0) * 255.0 + 0.5);
            outMy[r >> 2] |= (my8 << ((r & 3) * 8));
        }
    }

    for (int y = 0; y < scale; y++)
    {
        for (int x = 0; x < scale; x++)
        {
            int idx = (y * scale + x) * 4;
            double r = mx[x][0] * my[y];
            double g = mx[x][1] * my[y];
            double b = mx[x][2] * my[y];
            tile[idx + 0] = (u8)(ClampDouble(r * 0.5, 0.0, 1.0) * 255.0 + 0.5);
            tile[idx + 1] = (u8)(ClampDouble(g * 0.5, 0.0, 1.0) * 255.0 + 0.5);
            tile[idx + 2] = (u8)(ClampDouble(b * 0.5, 0.0, 1.0) * 255.0 + 0.5);
            tile[idx + 3] = 255u;
        }
    }
}

static u32 FindMemoryType(u32 typeFilter, VkMemoryPropertyFlags properties, bool *outFound)
{
    VkPhysicalDeviceMemoryProperties memProps;
    vkGetPhysicalDeviceMemoryProperties(sVk.physicalDevice, &memProps);
    for (u32 i = 0; i < memProps.memoryTypeCount; i++)
    {
        if ((typeFilter & (1u << i)) && (memProps.memoryTypes[i].propertyFlags & properties) == properties)
        {
            *outFound = true;
            return i;
        }
    }
    *outFound = false;
    return 0;
}

static bool HasValidationLayer(void)
{
#if !defined(TARGET_OS_SWITCH) && defined(DEBUG)
    u32 count = 0;
    if (vkEnumerateInstanceLayerProperties(&count, NULL) != VK_SUCCESS || count == 0)
        return false;
    VkLayerProperties *layers = (VkLayerProperties *)malloc(count * sizeof(VkLayerProperties));
    if (layers == NULL)
        return false;
    bool found = false;
    if (vkEnumerateInstanceLayerProperties(&count, layers) == VK_SUCCESS)
    {
        for (u32 i = 0; i < count; i++)
        {
            if (strcmp(layers[i].layerName, "VK_LAYER_KHRONOS_validation") == 0)
            {
                found = true;
                break;
            }
        }
    }
    free(layers);
    return found;
#else
    return false;
#endif
}

static bool CreateInstance(void)
{
    u32 extCount = 0;
    const char *extensions[VK_MAX_EXTENSIONS];
    if (!Platform_VkGetRequiredExtensions(&extCount, NULL) || extCount == 0 || extCount > VK_MAX_EXTENSIONS)
    {
        fprintf(stderr, "vk: Platform_VkGetRequiredExtensions count failed (%u)\n", extCount);
        return false;
    }
    if (!Platform_VkGetRequiredExtensions(&extCount, extensions))
    {
        fprintf(stderr, "vk: Platform_VkGetRequiredExtensions failed\n");
        return false;
    }

    const char *validationLayers[] = { "VK_LAYER_KHRONOS_validation" };
    bool useValidation = HasValidationLayer();

    VkApplicationInfo appInfo = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "pokeemerald-expansion",
        .applicationVersion = VK_MAKE_VERSION(1, 0, 0),
        .pEngineName = "pokeemerald-expansion",
        .engineVersion = VK_MAKE_VERSION(1, 0, 0),
        .apiVersion = VK_API_VERSION_1_1,
    };

    VkInstanceCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &appInfo,
        .enabledLayerCount = useValidation ? 1u : 0u,
        .ppEnabledLayerNames = useValidation ? validationLayers : NULL,
        .enabledExtensionCount = extCount,
        .ppEnabledExtensionNames = extensions,
    };

    VkResult res = vkCreateInstance(&ci, NULL, &sVk.instance);
    if (res != VK_SUCCESS)
    {
        fprintf(stderr, "vk: vkCreateInstance failed (%d)\n", (int)res);
        return false;
    }
    return true;
}

static bool CheckDeviceExtensions(VkPhysicalDevice dev)
{
    u32 count = 0;
    if (vkEnumerateDeviceExtensionProperties(dev, NULL, &count, NULL) != VK_SUCCESS || count == 0)
        return false;
    VkExtensionProperties *exts = (VkExtensionProperties *)malloc(count * sizeof(VkExtensionProperties));
    if (exts == NULL)
        return false;
    bool found = false;
    if (vkEnumerateDeviceExtensionProperties(dev, NULL, &count, exts) == VK_SUCCESS)
    {
        for (u32 i = 0; i < count; i++)
        {
            if (strcmp(exts[i].extensionName, VK_KHR_SWAPCHAIN_EXTENSION_NAME) == 0)
            {
                found = true;
                break;
            }
        }
    }
    free(exts);
    return found;
}

static bool PickPhysicalDevice(void)
{
    u32 devCount = 0;
    if (vkEnumeratePhysicalDevices(sVk.instance, &devCount, NULL) != VK_SUCCESS || devCount == 0)
    {
        fprintf(stderr, "vk: no physical devices found\n");
        return false;
    }
    VkPhysicalDevice *devs = (VkPhysicalDevice *)malloc(devCount * sizeof(VkPhysicalDevice));
    if (devs == NULL)
        return false;
    if (vkEnumeratePhysicalDevices(sVk.instance, &devCount, devs) != VK_SUCCESS)
    {
        free(devs);
        return false;
    }

    bool picked = false;
    for (u32 d = 0; d < devCount && !picked; d++)
    {
        VkPhysicalDevice dev = devs[d];
        if (!CheckDeviceExtensions(dev))
            continue;

        u32 qCount = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(dev, &qCount, NULL);
        if (qCount == 0)
            continue;
        VkQueueFamilyProperties *qProps = (VkQueueFamilyProperties *)malloc(qCount * sizeof(VkQueueFamilyProperties));
        if (qProps == NULL)
            continue;
        vkGetPhysicalDeviceQueueFamilyProperties(dev, &qCount, qProps);

        u32 gfx = UINT32_MAX;
        u32 pres = UINT32_MAX;
        for (u32 q = 0; q < qCount; q++)
        {
            if (qProps[q].queueCount == 0)
                continue;
            if ((qProps[q].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) == (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT) && gfx == UINT32_MAX)
                gfx = q;
            VkBool32 support = VK_FALSE;
            if (vkGetPhysicalDeviceSurfaceSupportKHR(dev, q, sVk.surface, &support) == VK_SUCCESS && support && pres == UINT32_MAX)
                pres = q;
            if (((qProps[q].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) == (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) && support)
            {
                gfx = q;
                pres = q;
                break;
            }
        }
        free(qProps);

        if (gfx != UINT32_MAX && pres != UINT32_MAX)
        {
            sVk.physicalDevice = dev;
            sVk.graphicsQueueFamily = gfx;
            sVk.presentQueueFamily = pres;
            picked = true;
        }
    }

    free(devs);
    if (!picked)
        fprintf(stderr, "vk: no suitable GPU with graphics+present+swapchain found\n");
    return picked;
}

static bool CreateLogicalDevice(void)
{
    float prio = 1.0f;
    VkDeviceQueueCreateInfo queueInfos[2];
    u32 queueCount = 1;

    queueInfos[0] = (VkDeviceQueueCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = sVk.graphicsQueueFamily,
        .queueCount = 1,
        .pQueuePriorities = &prio,
    };
    if (sVk.presentQueueFamily != sVk.graphicsQueueFamily)
    {
        queueInfos[1] = (VkDeviceQueueCreateInfo){
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueFamilyIndex = sVk.presentQueueFamily,
            .queueCount = 1,
            .pQueuePriorities = &prio,
        };
        queueCount = 2;
    }

    const char *deviceExts[] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
    VkDeviceCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = queueCount,
        .pQueueCreateInfos = queueInfos,
        .enabledExtensionCount = 1,
        .ppEnabledExtensionNames = deviceExts,
    };

    VkResult res = vkCreateDevice(sVk.physicalDevice, &ci, NULL, &sVk.device);
    if (res != VK_SUCCESS)
    {
        fprintf(stderr, "vk: vkCreateDevice failed (%d)\n", (int)res);
        return false;
    }
    vkGetDeviceQueue(sVk.device, sVk.graphicsQueueFamily, 0, &sVk.graphicsQueue);
    vkGetDeviceQueue(sVk.device, sVk.presentQueueFamily, 0, &sVk.presentQueue);
    return true;
}

static void DestroySwapchainResources(void)
{
    for (u32 i = 0; i < sVk.swapchainImageCount; i++)
    {
        if (sVk.renderFinished[i] != VK_NULL_HANDLE)
        {
            vkDestroySemaphore(sVk.device, sVk.renderFinished[i], NULL);
            sVk.renderFinished[i] = VK_NULL_HANDLE;
        }
        if (sVk.framebuffers[i] != VK_NULL_HANDLE)
        {
            vkDestroyFramebuffer(sVk.device, sVk.framebuffers[i], NULL);
            sVk.framebuffers[i] = VK_NULL_HANDLE;
        }
        if (sVk.swapchainViews[i] != VK_NULL_HANDLE)
        {
            vkDestroyImageView(sVk.device, sVk.swapchainViews[i], NULL);
            sVk.swapchainViews[i] = VK_NULL_HANDLE;
        }
        sVk.swapchainImages[i] = VK_NULL_HANDLE;
    }
    for (u32 i = 0; i < VK_MAX_SWAP_IMAGES; i++)
        sVk.imagesInFlight[i] = VK_NULL_HANDLE;
    sVk.swapchainImageCount = 0;

    if (sVk.swapchain != VK_NULL_HANDLE)
    {
        vkDestroySwapchainKHR(sVk.device, sVk.swapchain, NULL);
        sVk.swapchain = VK_NULL_HANDLE;
    }
}

static bool CreateRenderPass(void)
{
    VkAttachmentDescription colorAttachment = {
        .format = sVk.swapchainFormat,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
    };

    VkAttachmentReference colorRef = {
        .attachment = 0,
        .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
    };

    VkSubpassDescription subpass = {
        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .colorAttachmentCount = 1,
        .pColorAttachments = &colorRef,
    };

    VkSubpassDependency dep = {
        .srcSubpass = VK_SUBPASS_EXTERNAL,
        .dstSubpass = 0,
        .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        .srcAccessMask = 0,
        .dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
    };

    VkRenderPassCreateInfo rpInfo = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = 1,
        .pAttachments = &colorAttachment,
        .subpassCount = 1,
        .pSubpasses = &subpass,
        .dependencyCount = 1,
        .pDependencies = &dep,
    };

    VkResult res = vkCreateRenderPass(sVk.device, &rpInfo, NULL, &sVk.renderPass);
    if (res != VK_SUCCESS)
    {
        fprintf(stderr, "vk: vkCreateRenderPass failed (%d)\n", (int)res);
        return false;
    }

    colorAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    res = vkCreateRenderPass(sVk.device, &rpInfo, NULL, &sVk.renderPassNoClear);
    if (res != VK_SUCCESS)
    {
        fprintf(stderr, "vk: vkCreateRenderPass(noClear) failed (%d)\n", (int)res);
        return false;
    }
    return true;
}

static u32 ClampU32(u32 v, u32 lo, u32 hi)
{
    if (v < lo)
        return lo;
    if (v > hi)
        return hi;
    return v;
}

static bool ChooseSurfaceFormat(void)
{
    u32 count = 0;
    if (vkGetPhysicalDeviceSurfaceFormatsKHR(sVk.physicalDevice, sVk.surface, &count, NULL) != VK_SUCCESS || count == 0)
    {
        fprintf(stderr, "vk: no surface formats available\n");
        return false;
    }
    VkSurfaceFormatKHR *formats = (VkSurfaceFormatKHR *)malloc(count * sizeof(VkSurfaceFormatKHR));
    if (formats == NULL)
        return false;
    if (vkGetPhysicalDeviceSurfaceFormatsKHR(sVk.physicalDevice, sVk.surface, &count, formats) != VK_SUCCESS)
    {
        free(formats);
        return false;
    }

    sVk.swapchainFormat = formats[0].format;
    sVk.swapchainColorSpace = formats[0].colorSpace;
    for (u32 i = 0; i < count; i++)
    {
        if ((formats[i].format == VK_FORMAT_B8G8R8A8_UNORM || formats[i].format == VK_FORMAT_R8G8B8A8_UNORM)
            && formats[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
        {
            sVk.swapchainFormat = formats[i].format;
            sVk.swapchainColorSpace = formats[i].colorSpace;
            break;
        }
    }
    free(formats);
    return true;
}

static bool CreateSwapchain(bool createRenderPass)
{
    VkSurfaceCapabilitiesKHR caps;
    VkResult res = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(sVk.physicalDevice, sVk.surface, &caps);
    if (res != VK_SUCCESS)
    {
        fprintf(stderr, "vk: vkGetPhysicalDeviceSurfaceCapabilitiesKHR failed (%d)\n", (int)res);
        return false;
    }

    u32 drawW = 0, drawH = 0;
    Platform_VkGetDrawableSize(&drawW, &drawH);

    VkExtent2D extent;
    if (caps.currentExtent.width != UINT32_MAX)
    {
        extent = caps.currentExtent;
    }
    else
    {
        extent.width = ClampU32(drawW, caps.minImageExtent.width, caps.maxImageExtent.width);
        extent.height = ClampU32(drawH, caps.minImageExtent.height, caps.maxImageExtent.height);
    }

#ifdef VK_PERF_LOG
    VkPerfLog("[vk_init] swap=%ux%u draw=%ux%u caps.cur=%ux%u min=%ux%u max=%ux%u",
              extent.width, extent.height, drawW, drawH,
              caps.currentExtent.width, caps.currentExtent.height,
              caps.minImageExtent.width, caps.minImageExtent.height,
              caps.maxImageExtent.width, caps.maxImageExtent.height);
#endif

    if (extent.width == 0 || extent.height == 0)
    {
        sVk.swapchainExtent = extent;
        sVk.needsRecreate = true;
        if (createRenderPass)
        {
            fprintf(stderr, "vk: initial swapchain extent is 0x0\n");
            return false;
        }
        return true;
    }

    u32 imageCount = caps.minImageCount + 1;
    if (caps.maxImageCount > 0 && imageCount > caps.maxImageCount)
        imageCount = caps.maxImageCount;
    if (imageCount > VK_MAX_SWAP_IMAGES)
        imageCount = VK_MAX_SWAP_IMAGES;

    u32 queueFamilies[2] = { sVk.graphicsQueueFamily, sVk.presentQueueFamily };
    bool shared = (sVk.graphicsQueueFamily == sVk.presentQueueFamily);

    VkSwapchainCreateInfoKHR scInfo = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
        .surface = sVk.surface,
        .minImageCount = imageCount,
        .imageFormat = sVk.swapchainFormat,
        .imageColorSpace = sVk.swapchainColorSpace,
        .imageExtent = extent,
        .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
        .imageSharingMode = shared ? VK_SHARING_MODE_EXCLUSIVE : VK_SHARING_MODE_CONCURRENT,
        .queueFamilyIndexCount = shared ? 0u : 2u,
        .pQueueFamilyIndices = shared ? NULL : queueFamilies,
        .preTransform = caps.currentTransform,
        .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
        .presentMode = VK_PRESENT_MODE_FIFO_KHR,
        .clipped = VK_TRUE,
        .oldSwapchain = VK_NULL_HANDLE,
    };

    if (!(caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR))
    {
        if (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR)
            scInfo.compositeAlpha = VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
        else if (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR)
            scInfo.compositeAlpha = VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR;
        else if (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR)
            scInfo.compositeAlpha = VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR;
    }

    res = vkCreateSwapchainKHR(sVk.device, &scInfo, NULL, &sVk.swapchain);
    if (res != VK_SUCCESS)
    {
        fprintf(stderr, "vk: vkCreateSwapchainKHR failed (%d)\n", (int)res);
        return false;
    }
    sVk.swapchainExtent = extent;

    u32 actualCount = 0;
    vkGetSwapchainImagesKHR(sVk.device, sVk.swapchain, &actualCount, NULL);
    if (actualCount > VK_MAX_SWAP_IMAGES)
        actualCount = VK_MAX_SWAP_IMAGES;
    sVk.swapchainImageCount = actualCount;
    vkGetSwapchainImagesKHR(sVk.device, sVk.swapchain, &sVk.swapchainImageCount, sVk.swapchainImages);

    if (createRenderPass && !CreateRenderPass())
    {
        DestroySwapchainResources();
        return false;
    }

    for (u32 i = 0; i < sVk.swapchainImageCount; i++)
    {
        VkImageViewCreateInfo viewInfo = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = sVk.swapchainImages[i],
            .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = sVk.swapchainFormat,
            .subresourceRange = {
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
        };
        res = vkCreateImageView(sVk.device, &viewInfo, NULL, &sVk.swapchainViews[i]);
        if (res != VK_SUCCESS)
        {
            fprintf(stderr, "vk: vkCreateImageView(swapchain) failed (%d)\n", (int)res);
            DestroySwapchainResources();
            return false;
        }

        VkFramebufferCreateInfo fbInfo = {
            .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
            .renderPass = sVk.renderPass,
            .attachmentCount = 1,
            .pAttachments = &sVk.swapchainViews[i],
            .width = sVk.swapchainExtent.width,
            .height = sVk.swapchainExtent.height,
            .layers = 1,
        };
        res = vkCreateFramebuffer(sVk.device, &fbInfo, NULL, &sVk.framebuffers[i]);
        if (res != VK_SUCCESS)
        {
            fprintf(stderr, "vk: vkCreateFramebuffer failed (%d)\n", (int)res);
            DestroySwapchainResources();
            return false;
        }

        VkSemaphoreCreateInfo semInfo = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        res = vkCreateSemaphore(sVk.device, &semInfo, NULL, &sVk.renderFinished[i]);
        if (res != VK_SUCCESS)
        {
            fprintf(stderr, "vk: vkCreateSemaphore(renderFinished) failed (%d)\n", (int)res);
            DestroySwapchainResources();
            return false;
        }
    }

    for (u32 i = 0; i < VK_MAX_SWAP_IMAGES; i++)
        sVk.imagesInFlight[i] = VK_NULL_HANDLE;

    sVk.lastDrawableW = drawW;
    sVk.lastDrawableH = drawH;
    sVk.needsRecreate = false;
    return true;
}

static bool RecreateSwapchain(void)
{
    u32 drawW = 0, drawH = 0;
    Platform_VkGetDrawableSize(&drawW, &drawH);
    if (drawW == 0 || drawH == 0)
    {
        sVk.needsRecreate = true;
        return false;
    }

    vkDeviceWaitIdle(sVk.device);
    DestroySwapchainResources();
    if (!CreateSwapchain(false))
    {
        DestroySwapchainResources();
        sVk.lastDrawableW = 0;
        sVk.lastDrawableH = 0;
        sVk.needsRecreate = true;
        return false;
    }
    return !sVk.needsRecreate;
}

static bool CreateFrameResources(void)
{
    for (u32 i = 0; i < VK_FRAMES_IN_FLIGHT; i++)
    {
        VkImageCreateInfo imgInfo = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = VK_FORMAT_R8G8B8A8_UNORM,
            .extent = { VK_FRAME_MAX_W, VK_FRAME_MAX_H, 1 },
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        };
        VkResult res = vkCreateImage(sVk.device, &imgInfo, NULL, &sVk.frameImage[i]);
        if (res != VK_SUCCESS)
        {
            fprintf(stderr, "vk: vkCreateImage(%u) failed (%d)\n", i, (int)res);
            return false;
        }

        VkMemoryRequirements imgReq;
        vkGetImageMemoryRequirements(sVk.device, sVk.frameImage[i], &imgReq);
        bool found = false;
        u32 memType = FindMemoryType(imgReq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &found);
        if (!found)
        {
            fprintf(stderr, "vk: no DEVICE_LOCAL memory for frame image %u\n", i);
            return false;
        }

        VkMemoryAllocateInfo imgAlloc = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .allocationSize = imgReq.size,
            .memoryTypeIndex = memType,
        };
        res = vkAllocateMemory(sVk.device, &imgAlloc, NULL, &sVk.frameImageMem[i]);
        if (res != VK_SUCCESS)
        {
            fprintf(stderr, "vk: vkAllocateMemory(frameImage %u) failed (%d)\n", i, (int)res);
            return false;
        }
        vkBindImageMemory(sVk.device, sVk.frameImage[i], sVk.frameImageMem[i], 0);

        VkImageViewCreateInfo viewInfo = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = sVk.frameImage[i],
            .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = VK_FORMAT_R8G8B8A8_UNORM,
            .subresourceRange = {
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
        };
        res = vkCreateImageView(sVk.device, &viewInfo, NULL, &sVk.frameImageView[i]);
        if (res != VK_SUCCESS)
        {
            fprintf(stderr, "vk: vkCreateImageView(frameImage %u) failed (%d)\n", i, (int)res);
            return false;
        }
    }

    VkSamplerCreateInfo sampInfo = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = VK_FILTER_NEAREST,
        .minFilter = VK_FILTER_NEAREST,
        .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .maxLod = 0.0f,
    };
    VkResult res = vkCreateSampler(sVk.device, &sampInfo, NULL, &sVk.frameSampler);
    if (res != VK_SUCCESS)
    {
        fprintf(stderr, "vk: vkCreateSampler failed (%d)\n", (int)res);
        return false;
    }

    return true;
}

static bool CreateLcdTiles(void)
{
    VkSamplerCreateInfo sampInfo = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = VK_FILTER_NEAREST,
        .minFilter = VK_FILTER_NEAREST,
        .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT,
        .maxLod = 0.0f,
    };
    VkResult res = vkCreateSampler(sVk.device, &sampInfo, NULL, &sVk.lcdTileSampler);
    if (res != VK_SUCCESS)
    {
        fprintf(stderr, "vk: vkCreateSampler(lcdTile) failed (%d)\n", (int)res);
        return false;
    }

    VkBuffer uploadBuf[VK_LCD_TILE_COUNT];
    VkDeviceMemory uploadMem[VK_LCD_TILE_COUNT];
    for (u32 i = 0; i < VK_LCD_TILE_COUNT; i++)
    {
        uploadBuf[i] = VK_NULL_HANDLE;
        uploadMem[i] = VK_NULL_HANDLE;
    }

    for (u32 i = 0; i < VK_LCD_TILE_COUNT; i++)
    {
        int scale = VK_LCD_MIN_SCALE + (int)i;
        size_t byteSize = (size_t)(scale * scale * 4);
        u8 tileData[VK_LCD_MAX_SCALE * VK_LCD_MAX_SCALE * 4];
        BuildLcdTile2D(scale, tileData, sVk.lcdMxPacked[i], sVk.lcdMyPacked[i]);

        VkImageCreateInfo imgInfo = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = VK_FORMAT_R8G8B8A8_UNORM,
            .extent = { (u32)scale, (u32)scale, 1 },
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        };
        res = vkCreateImage(sVk.device, &imgInfo, NULL, &sVk.lcdTileImages[i]);
        if (res != VK_SUCCESS)
        {
            fprintf(stderr, "vk: vkCreateImage(lcdTile %d) failed (%d)\n", scale, (int)res);
            goto cleanup_err;
        }

        VkMemoryRequirements imgReq;
        vkGetImageMemoryRequirements(sVk.device, sVk.lcdTileImages[i], &imgReq);
        bool found = false;
        u32 imgMemType = FindMemoryType(imgReq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &found);
        if (!found)
            goto cleanup_err;

        VkMemoryAllocateInfo imgAlloc = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .allocationSize = imgReq.size,
            .memoryTypeIndex = imgMemType,
        };
        res = vkAllocateMemory(sVk.device, &imgAlloc, NULL, &sVk.lcdTileMem[i]);
        if (res != VK_SUCCESS)
            goto cleanup_err;
        vkBindImageMemory(sVk.device, sVk.lcdTileImages[i], sVk.lcdTileMem[i], 0);

        VkImageViewCreateInfo viewInfo = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = sVk.lcdTileImages[i],
            .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = VK_FORMAT_R8G8B8A8_UNORM,
            .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
        };
        res = vkCreateImageView(sVk.device, &viewInfo, NULL, &sVk.lcdTileViews[i]);
        if (res != VK_SUCCESS)
            goto cleanup_err;

        VkBufferCreateInfo bufInfo = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .size = (VkDeviceSize)byteSize,
            .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        };
        res = vkCreateBuffer(sVk.device, &bufInfo, NULL, &uploadBuf[i]);
        if (res != VK_SUCCESS)
            goto cleanup_err;

        VkMemoryRequirements bufReq;
        vkGetBufferMemoryRequirements(sVk.device, uploadBuf[i], &bufReq);
        u32 bufMemType = FindMemoryType(bufReq.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &found);
        if (!found)
            goto cleanup_err;

        VkMemoryAllocateInfo bufAlloc = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .allocationSize = bufReq.size,
            .memoryTypeIndex = bufMemType,
        };
        res = vkAllocateMemory(sVk.device, &bufAlloc, NULL, &uploadMem[i]);
        if (res != VK_SUCCESS)
            goto cleanup_err;
        vkBindBufferMemory(sVk.device, uploadBuf[i], uploadMem[i], 0);

        void *mapped = NULL;
        res = vkMapMemory(sVk.device, uploadMem[i], 0, (VkDeviceSize)byteSize, 0, &mapped);
        if (res != VK_SUCCESS || mapped == NULL)
            goto cleanup_err;
        memcpy(mapped, tileData, byteSize);
        vkUnmapMemory(sVk.device, uploadMem[i]);
    }

    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo cmdAlloc = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = sVk.commandPool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    if (vkAllocateCommandBuffers(sVk.device, &cmdAlloc, &cmd) != VK_SUCCESS)
        goto cleanup_err;

    VkCommandBufferBeginInfo beginInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    vkBeginCommandBuffer(cmd, &beginInfo);

    for (u32 i = 0; i < VK_LCD_TILE_COUNT; i++)
    {
        u32 scale = (u32)(VK_LCD_MIN_SCALE + (int)i);
        VkImageMemoryBarrier toDst = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = 0,
            .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = sVk.lcdTileImages[i],
            .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
        };
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            0, 0, NULL, 0, NULL, 1, &toDst);

        VkBufferImageCopy region = {
            .bufferOffset = 0,
            .bufferRowLength = scale,
            .bufferImageHeight = scale,
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            .imageOffset = { 0, 0, 0 },
            .imageExtent = { scale, scale, 1 },
        };
        vkCmdCopyBufferToImage(cmd, uploadBuf[i], sVk.lcdTileImages[i],
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

        VkImageMemoryBarrier toSample = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = sVk.lcdTileImages[i],
            .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
        };
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
            0, 0, NULL, 0, NULL, 1, &toSample);
    }

    vkEndCommandBuffer(cmd);
    VkSubmitInfo submit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &cmd,
    };
    vkQueueSubmit(sVk.graphicsQueue, 1, &submit, VK_NULL_HANDLE);
    vkQueueWaitIdle(sVk.graphicsQueue);
    vkFreeCommandBuffers(sVk.device, sVk.commandPool, 1, &cmd);

    for (u32 i = 0; i < VK_LCD_TILE_COUNT; i++)
    {
        vkDestroyBuffer(sVk.device, uploadBuf[i], NULL);
        vkFreeMemory(sVk.device, uploadMem[i], NULL);
    }
    return true;

cleanup_err:
    for (u32 i = 0; i < VK_LCD_TILE_COUNT; i++)
    {
        if (uploadBuf[i] != VK_NULL_HANDLE)
            vkDestroyBuffer(sVk.device, uploadBuf[i], NULL);
        if (uploadMem[i] != VK_NULL_HANDLE)
            vkFreeMemory(sVk.device, uploadMem[i], NULL);
    }
    return false;
}

static bool CreateDescriptors(void)
{
    VkDescriptorSetLayoutBinding bindings[2] = {
        {
            .binding = 0,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
        },
        {
            .binding = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
        },
    };
    VkDescriptorSetLayoutCreateInfo dslInfo = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 2,
        .pBindings = bindings,
    };
    VkResult res = vkCreateDescriptorSetLayout(sVk.device, &dslInfo, NULL, &sVk.descriptorSetLayout);
    if (res != VK_SUCCESS)
    {
        fprintf(stderr, "vk: vkCreateDescriptorSetLayout failed (%d)\n", (int)res);
        return false;
    }

    VkDescriptorPoolSize poolSize = {
        .type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .descriptorCount = 2 * VK_FRAMES_IN_FLIGHT * VK_LCD_TILE_COUNT,
    };
    VkDescriptorPoolCreateInfo poolInfo = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = VK_FRAMES_IN_FLIGHT * VK_LCD_TILE_COUNT,
        .poolSizeCount = 1,
        .pPoolSizes = &poolSize,
    };
    res = vkCreateDescriptorPool(sVk.device, &poolInfo, NULL, &sVk.descriptorPool);
    if (res != VK_SUCCESS)
    {
        fprintf(stderr, "vk: vkCreateDescriptorPool failed (%d)\n", (int)res);
        return false;
    }

    VkDescriptorSetLayout layouts[VK_LCD_TILE_COUNT];
    for (u32 i = 0; i < VK_LCD_TILE_COUNT; i++)
        layouts[i] = sVk.descriptorSetLayout;

    for (u32 f = 0; f < VK_FRAMES_IN_FLIGHT; f++)
    {
        VkDescriptorSetAllocateInfo allocInfo = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
            .descriptorPool = sVk.descriptorPool,
            .descriptorSetCount = VK_LCD_TILE_COUNT,
            .pSetLayouts = layouts,
        };
        res = vkAllocateDescriptorSets(sVk.device, &allocInfo, sVk.presentDescSets[f]);
        if (res != VK_SUCCESS)
        {
            fprintf(stderr, "vk: vkAllocateDescriptorSets(%u) failed (%d)\n", f, (int)res);
            return false;
        }

        for (u32 i = 0; i < VK_LCD_TILE_COUNT; i++)
        {
            VkDescriptorImageInfo frameInfo = {
                .sampler = sVk.frameSampler,
                .imageView = sVk.frameImageView[f],
                .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            };
            VkDescriptorImageInfo tileInfo = {
                .sampler = sVk.lcdTileSampler,
                .imageView = sVk.lcdTileViews[i],
                .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            };
            VkWriteDescriptorSet writes[2] = {
                {
                    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                    .dstSet = sVk.presentDescSets[f][i],
                    .dstBinding = 0,
                    .descriptorCount = 1,
                    .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                    .pImageInfo = &frameInfo,
                },
                {
                    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                    .dstSet = sVk.presentDescSets[f][i],
                    .dstBinding = 1,
                    .descriptorCount = 1,
                    .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                    .pImageInfo = &tileInfo,
                },
            };
            vkUpdateDescriptorSets(sVk.device, 2, writes, 0, NULL);
        }
    }
    return true;
}

static VkShaderModule CreateShaderModule(const u32 *code, size_t byteSize)
{
    VkShaderModuleCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = byteSize,
        .pCode = code,
    };
    VkShaderModule mod = VK_NULL_HANDLE;
    if (vkCreateShaderModule(sVk.device, &ci, NULL, &mod) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    return mod;
}

static bool CreatePipeline(void)
{
    VkShaderModule vertMod = CreateShaderModule(present_vert_spv, sizeof(present_vert_spv));
    VkShaderModule fragMod = CreateShaderModule(present_frag_spv, sizeof(present_frag_spv));
    if (vertMod == VK_NULL_HANDLE || fragMod == VK_NULL_HANDLE)
    {
        fprintf(stderr, "vk: CreateShaderModule failed\n");
        if (vertMod != VK_NULL_HANDLE)
            vkDestroyShaderModule(sVk.device, vertMod, NULL);
        if (fragMod != VK_NULL_HANDLE)
            vkDestroyShaderModule(sVk.device, fragMod, NULL);
        return false;
    }

    VkPushConstantRange pcRange = {
        .stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
        .offset = 0,
        .size = sizeof(struct PresentPushConstants),
    };
    VkPipelineLayoutCreateInfo plInfo = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &sVk.descriptorSetLayout,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &pcRange,
    };
    VkResult res = vkCreatePipelineLayout(sVk.device, &plInfo, NULL, &sVk.pipelineLayout);
    if (res != VK_SUCCESS)
    {
        fprintf(stderr, "vk: vkCreatePipelineLayout failed (%d)\n", (int)res);
        vkDestroyShaderModule(sVk.device, vertMod, NULL);
        vkDestroyShaderModule(sVk.device, fragMod, NULL);
        return false;
    }

    VkPipelineShaderStageCreateInfo stages[2] = {
        {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_VERTEX_BIT,
            .module = vertMod,
            .pName = "main",
        },
        {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
            .module = fragMod,
            .pName = "main",
        },
    };

    VkPipelineVertexInputStateCreateInfo vertexInput = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
    };
    VkPipelineInputAssemblyStateCreateInfo inputAssembly = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
    };
    VkPipelineViewportStateCreateInfo viewportState = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1,
        .scissorCount = 1,
    };
    VkPipelineRasterizationStateCreateInfo raster = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL,
        .cullMode = VK_CULL_MODE_NONE,
        .frontFace = VK_FRONT_FACE_CLOCKWISE,
        .lineWidth = 1.0f,
    };
    VkPipelineMultisampleStateCreateInfo msaa = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
    };
    VkPipelineColorBlendAttachmentState blendAtt = {
        .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT,
    };
    VkPipelineColorBlendStateCreateInfo blend = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1,
        .pAttachments = &blendAtt,
    };
    VkDynamicState dynStates[2] = {
        VK_DYNAMIC_STATE_VIEWPORT,
        VK_DYNAMIC_STATE_SCISSOR,
    };
    VkPipelineDynamicStateCreateInfo dynInfo = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = 2,
        .pDynamicStates = dynStates,
    };

    VkGraphicsPipelineCreateInfo gpInfo = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2,
        .pStages = stages,
        .pVertexInputState = &vertexInput,
        .pInputAssemblyState = &inputAssembly,
        .pViewportState = &viewportState,
        .pRasterizationState = &raster,
        .pMultisampleState = &msaa,
        .pColorBlendState = &blend,
        .pDynamicState = &dynInfo,
        .layout = sVk.pipelineLayout,
        .renderPass = sVk.renderPass,
        .subpass = 0,
    };

    uint32_t modeVals[3] = { 0u, 1u, 2u };
    VkSpecializationMapEntry specEntry = {
        .constantID = 0,
        .offset = 0,
        .size = sizeof(uint32_t),
    };
    VkSpecializationInfo specInfos[3];
    VkPipelineShaderStageCreateInfo stageSets[3][2];
    VkGraphicsPipelineCreateInfo gpInfos[3];
    for (u32 i = 0; i < 3; i++)
    {
        specInfos[i] = (VkSpecializationInfo){
            .mapEntryCount = 1,
            .pMapEntries = &specEntry,
            .dataSize = sizeof(uint32_t),
            .pData = &modeVals[i],
        };
        stageSets[i][0] = stages[0];
        stageSets[i][1] = stages[1];
        stageSets[i][1].pSpecializationInfo = &specInfos[i];
        gpInfos[i] = gpInfo;
        gpInfos[i].pStages = stageSets[i];
    }

    VkPipeline pipelinesOut[3] = { VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE };
    res = vkCreateGraphicsPipelines(sVk.device, VK_NULL_HANDLE, 3, gpInfos, NULL, pipelinesOut);
    sVk.pipeline        = pipelinesOut[0];
    sVk.pipelineFastLcd = pipelinesOut[1];
    sVk.pipelineFastRaw = pipelinesOut[2];
    vkDestroyShaderModule(sVk.device, vertMod, NULL);
    vkDestroyShaderModule(sVk.device, fragMod, NULL);
    if (res != VK_SUCCESS)
    {
        fprintf(stderr, "vk: vkCreateGraphicsPipelines failed (%d)\n", (int)res);
        return false;
    }
    return true;
}

static bool CreateCommandsAndSync(void)
{
    VkCommandPoolCreateInfo poolInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = sVk.graphicsQueueFamily,
    };
    VkResult res = vkCreateCommandPool(sVk.device, &poolInfo, NULL, &sVk.commandPool);
    if (res != VK_SUCCESS)
    {
        fprintf(stderr, "vk: vkCreateCommandPool failed (%d)\n", (int)res);
        return false;
    }

    VkCommandBufferAllocateInfo allocInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = sVk.commandPool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = VK_FRAMES_IN_FLIGHT,
    };
    res = vkAllocateCommandBuffers(sVk.device, &allocInfo, sVk.commandBuffers);
    if (res != VK_SUCCESS)
    {
        fprintf(stderr, "vk: vkAllocateCommandBuffers failed (%d)\n", (int)res);
        return false;
    }

    VkSemaphoreCreateInfo semInfo = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    VkFenceCreateInfo fenceInfo = {
        .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
        .flags = VK_FENCE_CREATE_SIGNALED_BIT,
    };

    for (u32 i = 0; i < VK_FRAMES_IN_FLIGHT; i++)
    {
        if (vkCreateSemaphore(sVk.device, &semInfo, NULL, &sVk.imageAvailable[i]) != VK_SUCCESS
            || vkCreateFence(sVk.device, &fenceInfo, NULL, &sVk.inFlight[i]) != VK_SUCCESS)
        {
            fprintf(stderr, "vk: failed creating frame sync objects\n");
            return false;
        }
    }
    return true;
}

static void ComputeTargetPpuSize(VkExtent2D ext, enum VideoAspectMode mode, uint32_t *outW, uint32_t *outH, bool *outAllowExtended)
{
    if (ext.width == 0 || ext.height == 0)
    {
        *outW = 240u;
        *outH = 160u;
        *outAllowExtended = false;
        return;
    }

    switch (mode)
    {
    case VIDEO_ASPECT_3_2:
        *outW = 240u;
        *outH = 160u;
        *outAllowExtended = false;
        return;
    case VIDEO_ASPECT_4_3:
        *outW = 240u;
        *outH = 180u;
        *outAllowExtended = true;
        return;
    case VIDEO_ASPECT_8_7:
        *outW = 240u;
        *outH = 210u;
        *outAllowExtended = true;
        return;
    case VIDEO_ASPECT_16_10:
        *outW = 256u;
        *outH = 160u;
        *outAllowExtended = true;
        return;
    case VIDEO_ASPECT_16_9:
        *outW = 320u;
        *outH = 180u;
        *outAllowExtended = true;
        return;
    case VIDEO_ASPECT_AUTO:
    default:
    {
        uint32_t kx = ext.width / 240u;
        uint32_t ky = ext.height / 160u;
        uint32_t k = kx < ky ? kx : ky;
        if (k == 0)
        {
            *outW = 240u;
            *outH = 160u;
            *outAllowExtended = false;
            return;
        }
        uint32_t w = (ext.width / k) & ~1u;
        uint32_t h = (ext.height / k) & ~1u;
        if (w < 240u)
            w = 240u;
        else if (w > VK_FRAME_MAX_W)
            w = VK_FRAME_MAX_W;
        if (h < 160u)
            h = 160u;
        else if (h > VK_FRAME_MAX_H)
            h = VK_FRAME_MAX_H;
        *outW = w;
        *outH = h;
        *outAllowExtended = (w > 240u || h > 160u);
        return;
    }
    }
}

static uint32_t ComputeAspectViewport(VkExtent2D ext, u32 srcW, u32 srcH, VkViewport *vp, VkRect2D *scissor)
{
    u32 scaleX = ext.width / srcW;
    u32 scaleY = ext.height / srcH;
    u32 intScale = scaleX < scaleY ? scaleX : scaleY;

    if (intScale >= 1)
    {
        uint32_t vpW = srcW * intScale;
        uint32_t vpH = srcH * intScale;
        uint32_t vpX = (ext.width - vpW) / 2u;
        uint32_t vpY = (ext.height - vpH) / 2u;

        *vp = (VkViewport){
            .x = (float)vpX,
            .y = (float)vpY,
            .width = (float)vpW,
            .height = (float)vpH,
            .minDepth = 0.0f,
            .maxDepth = 1.0f,
        };
        *scissor = (VkRect2D){ { (int32_t)vpX, (int32_t)vpY }, { vpW, vpH } };
        return intScale;
    }

    float sw = (float)ext.width;
    float sh = (float)ext.height;
    float aspect = (float)srcW / (float)srcH;
    float vpW = sw;
    float vpH = sw / aspect;
    if (vpH > sh)
    {
        vpH = sh;
        vpW = sh * aspect;
    }

    *vp = (VkViewport){
        .x = floorf((sw - vpW) * 0.5f),
        .y = floorf((sh - vpH) * 0.5f),
        .width = vpW,
        .height = vpH,
        .minDepth = 0.0f,
        .maxDepth = 1.0f,
    };
    *scissor = (VkRect2D){ { 0, 0 }, ext };
    return 0;
}

bool Video_Init(void)
{
    memset(&sVk, 0, sizeof(sVk));

    if (!CreateInstance())
        goto fail;

    VkResult res = Platform_VkCreateSurface(sVk.instance, &sVk.surface);
    if (res != VK_SUCCESS)
    {
        fprintf(stderr, "vk: Platform_VkCreateSurface failed (%d)\n", (int)res);
        goto fail;
    }

    if (!PickPhysicalDevice())
        goto fail;
    if (!CreateLogicalDevice())
        goto fail;
    if (!ChooseSurfaceFormat())
        goto fail;
    if (!CreateSwapchain(true))
        goto fail;
    if (!CreateFrameResources())
        goto fail;
    if (!CreateCommandsAndSync())
        goto fail;
    if (!CreateLcdTiles())
        goto fail;
    if (!CreateDescriptors())
        goto fail;
    if (!CreatePipeline())
        goto fail;
    if (!VkPpu_Init(sVk.physicalDevice, sVk.device, sVk.frameImageView))
        goto fail;

#ifdef VK_PERF_LOG
    {
        VkPerfLogReset();
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(sVk.physicalDevice, &props);
        sVk.timestampPeriod = props.limits.timestampPeriod;

        u32 qCount = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(sVk.physicalDevice, &qCount, NULL);
        if (qCount > 0)
        {
            VkQueueFamilyProperties *qProps = (VkQueueFamilyProperties *)malloc(qCount * sizeof(*qProps));
            if (qProps != NULL)
            {
                vkGetPhysicalDeviceQueueFamilyProperties(sVk.physicalDevice, &qCount, qProps);
                if (sVk.graphicsQueueFamily < qCount)
                    sVk.timestampValidBits = qProps[sVk.graphicsQueueFamily].timestampValidBits;
                free(qProps);
            }
        }

        VkPerfLog("[vk_init] device='%s' tsPeriod=%.3f tsValidBits=%u",
                  props.deviceName, sVk.timestampPeriod, sVk.timestampValidBits);

        VkPhysicalDeviceMemoryProperties memProps;
        vkGetPhysicalDeviceMemoryProperties(sVk.physicalDevice, &memProps);
        for (u32 i = 0; i < memProps.memoryTypeCount; i++)
        {
            VkPerfLog("[vk_mem] type[%u] heap=%u flags=0x%x",
                      i, memProps.memoryTypes[i].heapIndex,
                      (unsigned)memProps.memoryTypes[i].propertyFlags);
        }

        u32 vramMemIdx = 0, vramMemFlags = 0;
        VkPpu_GetPerfMemInfo(&vramMemIdx, &vramMemFlags);
        VkPerfLog("[vk_mem] ssbo_vram chosen type[%u] flags=0x%x", vramMemIdx, vramMemFlags);

        if (sVk.timestampValidBits > 0 && sVk.timestampPeriod > 0.0f)
        {
            VkQueryPoolCreateInfo qpInfo = {
                .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                .queryType = VK_QUERY_TYPE_TIMESTAMP,
                .queryCount = VK_FRAMES_IN_FLIGHT * 3,
            };
            VkResult qRes = vkCreateQueryPool(sVk.device, &qpInfo, NULL, &sVk.timestampPool);
            if (qRes != VK_SUCCESS)
            {
                VkPerfLog("[vk_init] vkCreateQueryPool failed (%d)", (int)qRes);
                sVk.timestampPool = VK_NULL_HANDLE;
            }
        }
    }
#endif

    sVk.initialized = true;
    return true;

fail:
    Video_Shutdown();
    return false;
}

static void ResetDeadFence(u32 f)
{
    VkFence oldFence = sVk.inFlight[f];
    for (u32 i = 0; i < VK_MAX_SWAP_IMAGES; i++)
    {
        if (sVk.imagesInFlight[i] == oldFence)
            sVk.imagesInFlight[i] = VK_NULL_HANDLE;
    }
    if (oldFence != VK_NULL_HANDLE)
        vkDestroyFence(sVk.device, oldFence, NULL);
    VkFenceCreateInfo fenceInfo = {
        .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
        .flags = VK_FENCE_CREATE_SIGNALED_BIT,
    };
    sVk.inFlight[f] = VK_NULL_HANDLE;
    if (vkCreateFence(sVk.device, &fenceInfo, NULL, &sVk.inFlight[f]) != VK_SUCCESS)
        fprintf(stderr, "vk: failed recreating fence %u after submit error\n", f);
    sVk.needsRecreate = true;
}

static void RecordPresentPass(VkCommandBuffer cmd, u32 frameIdx, u32 imageIndex, u32 width, u32 height)
{
    VkViewport viewport;
    VkRect2D scissor;
    uint32_t intScale = ComputeAspectViewport(sVk.swapchainExtent, width, height, &viewport, &scissor);
    bool fullCover = (uint32_t)viewport.x == 0u
                  && (uint32_t)viewport.y == 0u
                  && (uint32_t)viewport.width == sVk.swapchainExtent.width
                  && (uint32_t)viewport.height == sVk.swapchainExtent.height;

    VkClearValue clearColor = { .color = { .float32 = { 0.0f, 0.0f, 0.0f, 1.0f } } };
    VkRenderPassBeginInfo rpBegin = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .renderPass = fullCover ? sVk.renderPassNoClear : sVk.renderPass,
        .framebuffer = sVk.framebuffers[imageIndex],
        .renderArea = { { 0, 0 }, sVk.swapchainExtent },
        .clearValueCount = fullCover ? 0u : 1u,
        .pClearValues = fullCover ? NULL : &clearColor,
    };
    vkCmdBeginRenderPass(cmd, &rpBegin, VK_SUBPASS_CONTENTS_INLINE);

    vkCmdSetViewport(cmd, 0, 1, &viewport);
    vkCmdSetScissor(cmd, 0, 1, &scissor);

    uint32_t descIdx = 0;
    float lcdStrength = 0.0f;
    if (sLcdFilterEnabled && intScale >= VK_LCD_MIN_SCALE && intScale <= VK_LCD_MAX_SCALE)
    {
        descIdx = intScale - VK_LCD_MIN_SCALE;
        lcdStrength = sLcdParams.lcdStrength;
    }

    uint32_t colorGradeActive = (sLcdParams.gamma != 1.0f
                              || sLcdParams.contrast != 1.0f
                              || sLcdParams.brightness != 1.0f
                              || sLcdParams.saturation != 1.0f
                              || sLcdParams.warmth != 0.0f) ? 1u : 0u;

    VkPipeline presentPipe = sVk.pipeline;
    if (colorGradeActive == 0u)
    {
        if (sLcdFilterEnabled && intScale >= VK_LCD_MIN_SCALE && intScale <= VK_LCD_MAX_SCALE && lcdStrength == 1.0f)
            presentPipe = sVk.pipelineFastLcd;
        else if (lcdStrength == 0.0f)
            presentPipe = sVk.pipelineFastRaw;
    }

    VkDescriptorSet descSet = sVk.presentDescSets[frameIdx][descIdx];
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, presentPipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, sVk.pipelineLayout, 0, 1, &descSet, 0, NULL);

    struct PresentPushConstants pc = {
        .frameUvScaleX = (float)width / (float)VK_FRAME_MAX_W,
        .frameUvScaleY = (float)height / (float)VK_FRAME_MAX_H,
        .frameW = (float)width,
        .frameH = (float)height,
        .lcdStrength = lcdStrength,
        .brightness = sLcdParams.brightness,
        .contrast = sLcdParams.contrast,
        .saturation = sLcdParams.saturation,
        .gamma = sLcdParams.gamma,
        .warmth = sLcdParams.warmth,
        .intScale = intScale,
        .colorGradeActive = colorGradeActive,
    };
    if (presentPipe == sVk.pipeline && lcdStrength > 0.0f && intScale >= VK_LCD_MIN_SCALE && intScale <= 8u)
    {
        memcpy(pc.lcdMx, sVk.lcdMxPacked[descIdx], sizeof(pc.lcdMx));
        memcpy(pc.lcdMy, sVk.lcdMyPacked[descIdx], sizeof(pc.lcdMy));
    }
#ifdef VK_PERF_LOG
    sVk.lastIntScale = intScale;
    sVk.lastLcdOn = (lcdStrength > 0.0f) ? 1u : 0u;
#endif
    vkCmdPushConstants(cmd, sVk.pipelineLayout,
                       VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                       0, sizeof(pc), &pc);
    vkCmdDraw(cmd, 3, 1, 0, 0);

    vkCmdEndRenderPass(cmd);
}

void Video_PresentPpuFrame(void)
{
    if (!sVk.initialized)
        return;

    u32 drawW = 0, drawH = 0;
    Platform_VkGetDrawableSize(&drawW, &drawH);
    VkExtent2D curExt = {
        .width = drawW > 0 ? drawW : sVk.swapchainExtent.width,
        .height = drawH > 0 ? drawH : sVk.swapchainExtent.height,
    };

    uint32_t targetW = 240u, targetH = 160u;
    bool allowExtended = false;
    ComputeTargetPpuSize(curExt, sAspectMode, &targetW, &targetH, &allowExtended);

    struct PpuViewport ppuVp;
    VkPpu_CaptureFrame(&ppuVp, targetW, targetH, allowExtended);

    if (drawW == 0 || drawH == 0)
        return;
    if (sVk.needsRecreate || drawW != sVk.lastDrawableW || drawH != sVk.lastDrawableH || sVk.swapchain == VK_NULL_HANDLE)
    {
        if (!RecreateSwapchain() || sVk.swapchain == VK_NULL_HANDLE)
            return;
    }

    u32 f = sVk.currentFrame;
    if (sVk.inFlight[f] == VK_NULL_HANDLE || sVk.imageAvailable[f] == VK_NULL_HANDLE)
        return;
    vkWaitForFences(sVk.device, 1, &sVk.inFlight[f], VK_TRUE, UINT64_MAX);

#ifdef VK_PERF_LOG
    static u32 sPerfFrames = 0;
    static double sSumComp = 0.0, sSumPres = 0.0, sSumTot = 0.0, sSumCpu = 0.0;
    static double sMaxComp = 0.0, sMaxPres = 0.0, sMaxTot = 0.0;
    if (sVk.timestampPool != VK_NULL_HANDLE && sVk.tsSubmitted[f])
    {
        uint64_t ts[3] = { 0, 0, 0 };
        VkResult qRes = vkGetQueryPoolResults(
            sVk.device, sVk.timestampPool, f * 3, 3,
            sizeof(ts), ts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT);
        if (qRes == VK_SUCCESS)
        {
            double scaleNsToUs = (double)sVk.timestampPeriod / 1000.0;
            double cUs = (ts[1] >= ts[0]) ? (double)(ts[1] - ts[0]) * scaleNsToUs : 0.0;
            double pUs = (ts[2] >= ts[1]) ? (double)(ts[2] - ts[1]) * scaleNsToUs : 0.0;
            double tUs = (ts[2] >= ts[0]) ? (double)(ts[2] - ts[0]) * scaleNsToUs : 0.0;
            sSumComp += cUs;
            sSumPres += pUs;
            sSumTot  += tUs;
            if (cUs > sMaxComp) sMaxComp = cUs;
            if (pUs > sMaxPres) sMaxPres = pUs;
            if (tUs > sMaxTot)  sMaxTot  = tUs;
        }
        else if (qRes != VK_NOT_READY)
        {
            VkPerfLog("[perf] vkGetQueryPoolResults failed (%d)", (int)qRes);
        }
    }
#endif

    u32 imageIndex = 0;
    VkResult res = vkAcquireNextImageKHR(sVk.device, sVk.swapchain, UINT64_MAX,
        sVk.imageAvailable[f], VK_NULL_HANDLE, &imageIndex);
    if (res == VK_ERROR_OUT_OF_DATE_KHR)
    {
        RecreateSwapchain();
        return;
    }
    if (res != VK_SUCCESS && res != VK_SUBOPTIMAL_KHR)
    {
        fprintf(stderr, "vk: vkAcquireNextImageKHR failed (%d)\n", (int)res);
        return;
    }
    if (res == VK_SUBOPTIMAL_KHR)
        sVk.needsRecreate = true;

    if (sVk.imagesInFlight[imageIndex] != VK_NULL_HANDLE && sVk.imagesInFlight[imageIndex] != sVk.inFlight[f])
        vkWaitForFences(sVk.device, 1, &sVk.imagesInFlight[imageIndex], VK_TRUE, UINT64_MAX);

    VkCommandBuffer cmd = sVk.commandBuffers[f];
    vkResetCommandBuffer(cmd, 0);

    VkCommandBufferBeginInfo beginInfo = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    vkBeginCommandBuffer(cmd, &beginInfo);

    VkImageMemoryBarrier toCompute = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = 0,
        .dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = sVk.frameImage[f],
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
    };
    vkCmdPipelineBarrier(cmd,
        VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        0, 0, NULL, 0, NULL, 1, &toCompute);

#ifdef VK_PERF_LOG
    if (sVk.timestampPool != VK_NULL_HANDLE)
    {
        vkCmdResetQueryPool(cmd, sVk.timestampPool, f * 3, 3);
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, sVk.timestampPool, f * 3 + 0);
    }
    u64 cpuUploadStartUs = VkPerfNowUs();
#endif
    VkPpu_UploadAndRecord(cmd, f, &ppuVp);
#ifdef VK_PERF_LOG
    sSumCpu += (double)(VkPerfNowUs() - cpuUploadStartUs);
    if (sVk.timestampPool != VK_NULL_HANDLE)
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, sVk.timestampPool, f * 3 + 1);
#endif

    VkImageMemoryBarrier toSample = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
        .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = sVk.frameImage[f],
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
    };
    vkCmdPipelineBarrier(cmd,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
        0, 0, NULL, 0, NULL, 1, &toSample);

    RecordPresentPass(cmd, f, imageIndex, ppuVp.outW, ppuVp.outH);
#ifdef VK_PERF_LOG
    if (sVk.timestampPool != VK_NULL_HANDLE)
    {
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, sVk.timestampPool, f * 3 + 2);
        sVk.tsSubmitted[f] = true;
    }
    sPerfFrames++;
    if (sPerfFrames >= 60u)
    {
        VkPerfLog("[perf] swap=%ux%u ppu=%ux%u scale=%u lcd=%u scan=%u fast=%u nbl=%u ext=0x%x extSec=%u | GPU(us) compute=%.0f(%.0f) present=%.0f(%.0f) total=%.0f(%.0f) | cpuUpload=%.0f",
                  sVk.swapchainExtent.width, sVk.swapchainExtent.height,
                  ppuVp.outW, ppuVp.outH,
                  sVk.lastIntScale, sVk.lastLcdOn,
                  ppuVp.scanlineCount, VkPpu_GetLastFastPath(), VkPpu_GetLastNoBlend(), ppuVp.extendedMask,
                  (ppuVp.flags & VK_PPU_FLAG_HAS_EXT_SEC) ? 1u : 0u,
                  sSumComp / 60.0, sMaxComp,
                  sSumPres / 60.0, sMaxPres,
                  sSumTot / 60.0, sMaxTot,
                  sSumCpu / 60.0);
        sPerfFrames = 0;
        sSumComp = sSumPres = sSumTot = sSumCpu = 0.0;
        sMaxComp = sMaxPres = sMaxTot = 0.0;
    }
#endif
    vkEndCommandBuffer(cmd);

    sVk.imagesInFlight[imageIndex] = sVk.inFlight[f];
    vkResetFences(sVk.device, 1, &sVk.inFlight[f]);

    VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo submitInfo = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &sVk.imageAvailable[f],
        .pWaitDstStageMask = &waitStage,
        .commandBufferCount = 1,
        .pCommandBuffers = &cmd,
        .signalSemaphoreCount = 1,
        .pSignalSemaphores = &sVk.renderFinished[imageIndex],
    };
    res = vkQueueSubmit(sVk.graphicsQueue, 1, &submitInfo, sVk.inFlight[f]);
    if (res != VK_SUCCESS)
    {
        fprintf(stderr, "vk: vkQueueSubmit failed (%d)\n", (int)res);
        vkDeviceWaitIdle(sVk.device);
        ResetDeadFence(f);
        if (sVk.imageAvailable[f] != VK_NULL_HANDLE)
        {
            vkDestroySemaphore(sVk.device, sVk.imageAvailable[f], NULL);
            sVk.imageAvailable[f] = VK_NULL_HANDLE;
        }
        VkSemaphoreCreateInfo semInfo = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        if (vkCreateSemaphore(sVk.device, &semInfo, NULL, &sVk.imageAvailable[f]) != VK_SUCCESS)
            fprintf(stderr, "vk: failed recreating imageAvailable semaphore %u after submit error\n", f);
        sVk.needsRecreate = true;
        return;
    }

    VkPresentInfoKHR presentInfo = {
        .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &sVk.renderFinished[imageIndex],
        .swapchainCount = 1,
        .pSwapchains = &sVk.swapchain,
        .pImageIndices = &imageIndex,
    };
    res = vkQueuePresentKHR(sVk.presentQueue, &presentInfo);
    if (res == VK_ERROR_OUT_OF_DATE_KHR || res == VK_SUBOPTIMAL_KHR)
        sVk.needsRecreate = true;

    sVk.currentFrame = (sVk.currentFrame + 1) % VK_FRAMES_IN_FLIGHT;
}

void Video_RequestSwapchainRecreate(void)
{
    if (sVk.initialized)
        sVk.needsRecreate = true;
}

void Video_Shutdown(void)
{
    if (sVk.device != VK_NULL_HANDLE)
    {
        vkDeviceWaitIdle(sVk.device);
        VkPpu_Shutdown(sVk.device);
        DestroySwapchainResources();

        for (u32 i = 0; i < VK_LCD_TILE_COUNT; i++)
        {
            if (sVk.lcdTileViews[i] != VK_NULL_HANDLE)
                vkDestroyImageView(sVk.device, sVk.lcdTileViews[i], NULL);
            if (sVk.lcdTileImages[i] != VK_NULL_HANDLE)
                vkDestroyImage(sVk.device, sVk.lcdTileImages[i], NULL);
            if (sVk.lcdTileMem[i] != VK_NULL_HANDLE)
                vkFreeMemory(sVk.device, sVk.lcdTileMem[i], NULL);
        }
        if (sVk.lcdTileSampler != VK_NULL_HANDLE)
            vkDestroySampler(sVk.device, sVk.lcdTileSampler, NULL);

        for (u32 i = 0; i < VK_FRAMES_IN_FLIGHT; i++)
        {
            if (sVk.imageAvailable[i] != VK_NULL_HANDLE)
                vkDestroySemaphore(sVk.device, sVk.imageAvailable[i], NULL);
            if (sVk.inFlight[i] != VK_NULL_HANDLE)
                vkDestroyFence(sVk.device, sVk.inFlight[i], NULL);
        }

        if (sVk.commandPool != VK_NULL_HANDLE)
            vkDestroyCommandPool(sVk.device, sVk.commandPool, NULL);
#ifdef VK_PERF_LOG
        if (sVk.timestampPool != VK_NULL_HANDLE)
        {
            vkDestroyQueryPool(sVk.device, sVk.timestampPool, NULL);
            sVk.timestampPool = VK_NULL_HANDLE;
        }
#endif
        if (sVk.frameSampler != VK_NULL_HANDLE)
            vkDestroySampler(sVk.device, sVk.frameSampler, NULL);
        for (u32 i = 0; i < VK_FRAMES_IN_FLIGHT; i++)
        {
            if (sVk.frameImageView[i] != VK_NULL_HANDLE)
                vkDestroyImageView(sVk.device, sVk.frameImageView[i], NULL);
            if (sVk.frameImage[i] != VK_NULL_HANDLE)
                vkDestroyImage(sVk.device, sVk.frameImage[i], NULL);
            if (sVk.frameImageMem[i] != VK_NULL_HANDLE)
                vkFreeMemory(sVk.device, sVk.frameImageMem[i], NULL);
        }
        if (sVk.descriptorPool != VK_NULL_HANDLE)
            vkDestroyDescriptorPool(sVk.device, sVk.descriptorPool, NULL);
        if (sVk.descriptorSetLayout != VK_NULL_HANDLE)
            vkDestroyDescriptorSetLayout(sVk.device, sVk.descriptorSetLayout, NULL);
        if (sVk.pipelineFastRaw != VK_NULL_HANDLE)
            vkDestroyPipeline(sVk.device, sVk.pipelineFastRaw, NULL);
        if (sVk.pipelineFastLcd != VK_NULL_HANDLE)
            vkDestroyPipeline(sVk.device, sVk.pipelineFastLcd, NULL);
        if (sVk.pipeline != VK_NULL_HANDLE)
            vkDestroyPipeline(sVk.device, sVk.pipeline, NULL);
        if (sVk.pipelineLayout != VK_NULL_HANDLE)
            vkDestroyPipelineLayout(sVk.device, sVk.pipelineLayout, NULL);
        if (sVk.renderPassNoClear != VK_NULL_HANDLE)
            vkDestroyRenderPass(sVk.device, sVk.renderPassNoClear, NULL);
        if (sVk.renderPass != VK_NULL_HANDLE)
            vkDestroyRenderPass(sVk.device, sVk.renderPass, NULL);

        vkDestroyDevice(sVk.device, NULL);
    }

    if (sVk.surface != VK_NULL_HANDLE && sVk.instance != VK_NULL_HANDLE)
        vkDestroySurfaceKHR(sVk.instance, sVk.surface, NULL);
    if (sVk.instance != VK_NULL_HANDLE)
        vkDestroyInstance(sVk.instance, NULL);

    memset(&sVk, 0, sizeof(sVk));
}
#endif
