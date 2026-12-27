/* Quest: vr_backend.h over OpenXR (Vulkan), on the Vulkan device the mod's translated DXVK
 * created through vkthunk.c.
 *  - instance (lazily, first vrb_* call): XR_KHR_vulkan_enable; its Vulkan extensions are added
 *    by vkthunk to DXVK's instance and device (vrb_vk_instance_exts / vrb_vk_device_exts).
 *  - session: as soon as DXVK's VkDevice exists (vrb_vk_device, from vks_vkCreateDevice), with
 *    DXVK's graphics queue. Until then wait_frame paces at 72 Hz with a still standing head.
 *  - wait_frame: events, xrWaitFrame, xrBeginFrame, head/controller poses at the predicted time.
 *    The eye poses and FOV handed out (vrb_poses + eye_to_head + eye_tangents) are kept and
 *    used again in the projection layer, so the picture is shown the way it was rendered.
 *  - submit_eye: OpenVR Vulkan textures are in TRANSFER_SRC_OPTIMAL; the eye region is copied raw
 *    into an sRGB swapchain (the game's bytes are display values, as SteamVR shows 8-bit UNORM),
 *    BGRA through an RGBA blit first (no BGRA swapchains). The mod submits with DXVK's queue
 *    locked; we also take g_vk_queue_lock (vkthunk) around every queue use.
 *  - end_frame: overlays become quad layers (own swapchain each, same copy), laser beams are
 *    small solid swapchains; layers sorted by OpenVR sort order. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#include <sched.h>
#include <sys/syscall.h>
#include <sys/resource.h>
#include <errno.h>
#include <string.h>
#include "host.h"
#include "vr_backend.h"
#include "vkthunk.h"
#include <android_native_app_glue.h>
#include <dlfcn.h>
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#define XR_NO_PROTOTYPES
#define XR_USE_PLATFORM_ANDROID
#define XR_USE_GRAPHICS_API_VULKAN
#include <jni.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

extern struct android_app *g_app;          /* android_main.c */
static void hints_apply(void);
static void *loading_screen(void *arg);
static void views_update(XrTime t);
static volatile int tan_real, tan_frozen;          /* eye frusta: located once / handed to the game */
static float tan_used[2][4];
extern pthread_mutex_t g_vk_queue_lock;    /* vkthunk.c */
/* The runtime submits its own work to the VkQueue it shares with DXVK inside these calls, and Vulkan wants
 * one user of a queue at a time. Unlocked, a submit from DXVK's thread at the same moment could get lost and
 * the game waited for it for ever (frozen level load, 2026-12-16). */
/* the lock of the session's queue: the game's, or its own when the steady loop has a second queue (the game must not wait for the headset then) */
static pthread_mutex_t xq_own = PTHREAD_MUTEX_INITIALIZER, *xq = &g_vk_queue_lock;
#define XRQ(call) ({ pthread_mutex_lock(xq); XrResult q_ = (call); pthread_mutex_unlock(xq); q_; })

static XrInstance xi; static XrSystemId xsys; static XrSession xs;
static XrSpace xspace, xview; static XrSessionState xstate;
static int xrunning, xinit_done;
static pthread_mutex_t xmx = PTHREAD_MUTEX_INITIALIZER;
#define XRF(n) static PFN_##n p##n
XRF(xrGetInstanceProcAddr); XRF(xrCreateInstance); XRF(xrGetSystem); XRF(xrCreateSession); XRF(xrCreateReferenceSpace);
XRF(xrCreateSwapchain); XRF(xrEnumerateSwapchainImages); XRF(xrEnumerateSwapchainFormats); XRF(xrPollEvent);
XRF(xrBeginSession); XRF(xrEndSession); XRF(xrWaitFrame); XRF(xrBeginFrame); XRF(xrEndFrame);
XRF(xrAcquireSwapchainImage); XRF(xrWaitSwapchainImage); XRF(xrReleaseSwapchainImage); XRF(xrLocateViews);
XRF(xrEnumerateViewConfigurationViews); XRF(xrGetVulkanInstanceExtensionsKHR); XRF(xrGetVulkanDeviceExtensionsKHR);
XRF(xrGetVulkanGraphicsDeviceKHR); XRF(xrGetVulkanGraphicsRequirementsKHR); XRF(xrEnumerateReferenceSpaces);
XRF(xrStringToPath); XRF(xrCreateActionSet); XRF(xrCreateAction); XRF(xrSuggestInteractionProfileBindings);
XRF(xrAttachSessionActionSets); XRF(xrSyncActions); XRF(xrGetActionStateBoolean); XRF(xrGetActionStateFloat);
XRF(xrGetActionStateVector2f); XRF(xrCreateActionSpace); XRF(xrLocateSpace); XRF(xrApplyHapticFeedback);
XRF(xrGetSystemProperties);
static int xr_ok(XrResult r, const char *what) { if (XR_FAILED(r)) { host_log("xr: %s failed (%d)", what, (int)r); return 0; } return 1; }
#define XRL(n) xr_ok(pxrGetInstanceProcAddr(xi, #n, (PFN_xrVoidFunction *)&p##n), #n)

/* what the game is told (defaults: Quest 2 at its default render scale) */
static uint32_t eye_w = 1440, eye_h = 1584;
static float tan_[2][4] = { { 1.19f, 0.90f, 1.07f, 1.33f }, { 0.90f, 1.19f, 1.07f, 1.33f } };   /* left right up down (as vr_desk_win.c) */
static float ipd = 0.063f, hz = 72.0f;
static char inst_exts[2048], dev_exts[2048];
static char sysname[XR_MAX_SYSTEM_NAME_SIZE] = "Oculus Quest2";

static unsigned ls_flags;
static int has_ext(const char *name) {
    static XrExtensionProperties props[160]; static uint32_t np; static int read;
    if (!read) {
        read = 1;
        PFN_xrEnumerateInstanceExtensionProperties en = 0;
        pxrGetInstanceProcAddr(XR_NULL_HANDLE, "xrEnumerateInstanceExtensionProperties", (PFN_xrVoidFunction *)&en);
        for (int i = 0; i < 160; i++) { props[i].type = XR_TYPE_EXTENSION_PROPERTIES; props[i].next = 0; }
        if (!en || XR_FAILED(en(0, 160, &np, props))) np = 0;
    }
    for (uint32_t i = 0; i < np; i++) if (!strcmp(props[i].extensionName, name)) return 1;
    return 0;
}

static int rec_on;
/* L4D2_WARP: the headset makes pictures in between (1 = XR_FB_space_warp, 2 = XR_EXT_frame_synthesis, 3 = the same with
 * the wish for more pictures in between). Off unless asked for. */
static int ws_mode; static uint32_t ws_w, ws_h;
static int xr_instance(void) {
    if (xinit_done) return xi != XR_NULL_HANDLE;
    xinit_done = 1;
    if (getenv("L4D2_NO_XR")) { host_log("xr: off (L4D2_NO_XR)"); return 0; }
    void *lib = dlopen("libopenxr_loader.so", RTLD_NOW);
    if (!lib) { host_log("xr: no OpenXR loader (%s)", dlerror()); return 0; }
    pxrGetInstanceProcAddr = (PFN_xrGetInstanceProcAddr)dlsym(lib, "xrGetInstanceProcAddr");
    PFN_xrInitializeLoaderKHR init = 0;
    pxrGetInstanceProcAddr(XR_NULL_HANDLE, "xrInitializeLoaderKHR", (PFN_xrVoidFunction *)&init);
    if (init && g_app) {
        XrLoaderInitInfoAndroidKHR li = { XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR };
        li.applicationVM = g_app->activity->vm; li.applicationContext = g_app->activity->clazz;
        init((const XrLoaderInitInfoBaseHeaderKHR *)&li);
    }
    pxrGetInstanceProcAddr(XR_NULL_HANDLE, "xrCreateInstance", (PFN_xrVoidFunction *)&pxrCreateInstance);
    const char *ext[12]; uint32_t n = 0;
    ext[n++] = XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME; ext[n++] = XR_KHR_VULKAN_ENABLE_EXTENSION_NAME;
    if (has_ext(XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME)) ext[n++] = XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME;
    if (has_ext(XR_EXT_PERFORMANCE_SETTINGS_EXTENSION_NAME)) ext[n++] = XR_EXT_PERFORMANCE_SETTINGS_EXTENSION_NAME;
    if (has_ext(XR_KHR_COMPOSITION_LAYER_COLOR_SCALE_BIAS_EXTENSION_NAME)) ext[n++] = XR_KHR_COMPOSITION_LAYER_COLOR_SCALE_BIAS_EXTENSION_NAME;
    if (has_ext(XR_KHR_ANDROID_THREAD_SETTINGS_EXTENSION_NAME)) ext[n++] = XR_KHR_ANDROID_THREAD_SETTINGS_EXTENSION_NAME;
    /* asking for the recommended layer size is what makes Horizon OS offer the top GPU clock (level 5) on Quest 2 */
    { const char *e = getenv("L4D2_GPU5"); if ((!e || atoi(e)) && has_ext(XR_META_RECOMMENDED_LAYER_RESOLUTION_EXTENSION_NAME)) { ext[n++] = XR_META_RECOMMENDED_LAYER_RESOLUTION_EXTENSION_NAME; rec_on = 1; } }
    /* the headset's own upscaling and sharpening of the eye picture. L4D2_LAYER = sum of 1 super sampling, 2 the better
     * one, 4 sharpening, 8 the better one; 0 = off. Set by picture.txt */
    { const char *e = getenv("L4D2_LAYER"); ls_flags = e ? (unsigned)atoi(e) & 15 : 0;
      if (ls_flags && !has_ext(XR_FB_COMPOSITION_LAYER_SETTINGS_EXTENSION_NAME)) { host_log("xr: no sharpening on this headset"); ls_flags = 0; }
      if (ls_flags) { ext[n++] = XR_FB_COMPOSITION_LAYER_SETTINGS_EXTENSION_NAME; host_log("xr: eye picture filter %u", ls_flags); } }
    { const char *e = getenv("L4D2_WARP"); ws_mode = e ? atoi(e) : 0;
      if (ws_mode) host_log("xr: in-between pictures: space warp %d, frame synthesis %d", has_ext(XR_FB_SPACE_WARP_EXTENSION_NAME), has_ext(XR_EXT_FRAME_SYNTHESIS_EXTENSION_NAME));
      const char *want = ws_mode == 1 ? XR_FB_SPACE_WARP_EXTENSION_NAME : XR_EXT_FRAME_SYNTHESIS_EXTENSION_NAME;
      if (ws_mode && has_ext(want)) ext[n++] = want; else ws_mode = 0; }
    XrInstanceCreateInfoAndroidKHR ia = { XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR };
    if (g_app) { ia.applicationVM = g_app->activity->vm; ia.applicationActivity = g_app->activity->clazz; }
    XrInstanceCreateInfo ci = { XR_TYPE_INSTANCE_CREATE_INFO };
    ci.next = &ia; ci.enabledExtensionCount = n; ci.enabledExtensionNames = ext;
    strcpy(ci.applicationInfo.applicationName, "Left 4 Dead 2 VR"); ci.applicationInfo.applicationVersion = 1;
    strcpy(ci.applicationInfo.engineName, "l4d2vr-port"); ci.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 34);
    if (!xr_ok(pxrCreateInstance(&ci, &xi), "xrCreateInstance")) { xi = XR_NULL_HANDLE; return 0; }
    if (!(XRL(xrGetSystem) && XRL(xrCreateSession) && XRL(xrCreateReferenceSpace) && XRL(xrCreateSwapchain) &&
          XRL(xrEnumerateSwapchainImages) && XRL(xrEnumerateSwapchainFormats) && XRL(xrPollEvent) && XRL(xrBeginSession) &&
          XRL(xrEndSession) && XRL(xrWaitFrame) && XRL(xrBeginFrame) && XRL(xrEndFrame) && XRL(xrAcquireSwapchainImage) &&
          XRL(xrWaitSwapchainImage) && XRL(xrReleaseSwapchainImage) && XRL(xrLocateViews) && XRL(xrEnumerateViewConfigurationViews) &&
          XRL(xrGetVulkanInstanceExtensionsKHR) && XRL(xrGetVulkanDeviceExtensionsKHR) && XRL(xrGetVulkanGraphicsDeviceKHR) &&
          XRL(xrGetVulkanGraphicsRequirementsKHR) && XRL(xrEnumerateReferenceSpaces) && XRL(xrStringToPath) &&
          XRL(xrCreateActionSet) && XRL(xrCreateAction) && XRL(xrSuggestInteractionProfileBindings) &&
          XRL(xrAttachSessionActionSets) && XRL(xrSyncActions) && XRL(xrGetActionStateBoolean) && XRL(xrGetActionStateFloat) &&
          XRL(xrGetActionStateVector2f) && XRL(xrCreateActionSpace) && XRL(xrLocateSpace) && XRL(xrApplyHapticFeedback) &&
          XRL(xrGetSystemProperties))) { xi = XR_NULL_HANDLE; return 0; }
    XrSystemGetInfo sg = { XR_TYPE_SYSTEM_GET_INFO }; sg.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    if (!xr_ok(pxrGetSystem(xi, &sg, &xsys), "xrGetSystem")) { xi = XR_NULL_HANDLE; return 0; }
    XrSystemProperties sp = { XR_TYPE_SYSTEM_PROPERTIES };
    XrSystemSpaceWarpPropertiesFB swp = { XR_TYPE_SYSTEM_SPACE_WARP_PROPERTIES_FB }; if (ws_mode == 1) sp.next = &swp;
    if (XR_SUCCEEDED(pxrGetSystemProperties(xi, xsys, &sp))) snprintf(sysname, sizeof sysname, "%s", sp.systemName);
    uint32_t k = 0;
    if (xr_ok(pxrGetVulkanInstanceExtensionsKHR(xi, xsys, sizeof inst_exts, &k, inst_exts), "Vulkan instance extensions")) host_log("xr: Vulkan instance extensions: %s", inst_exts);
    if (xr_ok(pxrGetVulkanDeviceExtensionsKHR(xi, xsys, sizeof dev_exts, &k, dev_exts), "Vulkan device extensions")) host_log("xr: Vulkan device extensions: %s", dev_exts);
    XrViewConfigurationView vv[2] = { { XR_TYPE_VIEW_CONFIGURATION_VIEW }, { XR_TYPE_VIEW_CONFIGURATION_VIEW } };
    XrFrameSynthesisConfigViewEXT fsv[2] = { { XR_TYPE_FRAME_SYNTHESIS_CONFIG_VIEW_EXT }, { XR_TYPE_FRAME_SYNTHESIS_CONFIG_VIEW_EXT } };
    if (ws_mode > 1) { vv[0].next = &fsv[0]; vv[1].next = &fsv[1]; }
    if (xr_ok(pxrEnumerateViewConfigurationViews(xi, xsys, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2, &k, vv), "views")) {
        eye_w = vv[0].recommendedImageRectWidth; eye_h = vv[0].recommendedImageRectHeight;
        const char *s = getenv("L4D2_EYE_SCALE");
        if (s && atof(s) > 0.2) { eye_w = (uint32_t)(eye_w * atof(s)) & ~1u; eye_h = (uint32_t)(eye_h * atof(s)) & ~1u; }
    }
    host_log("xr: %s, eye %ux%u", sysname, eye_w, eye_h);
    if (ws_mode) {
        ws_w = ws_mode == 1 ? swp.recommendedMotionVectorImageRectWidth : fsv[0].recommendedMotionVectorImageRectWidth;
        ws_h = ws_mode == 1 ? swp.recommendedMotionVectorImageRectHeight : fsv[0].recommendedMotionVectorImageRectHeight;
        host_log("xr: in-between pictures mode %d, movement map %ux%u", ws_mode, ws_w, ws_h); if (!ws_w || !ws_h) ws_mode = 0;
    }
    return 1;
}

/* ---------------------------------------------------------------- Vulkan */
static VkInstance vki; static VkPhysicalDevice vkpd; static VkDevice vkd; static VkQueue vkq, vkq0; static uint32_t vkqf;   /* vkq0 = DXVK's queue, vkq = the headset session's (a second one for the steady loop) */
int vrb_queue2;                                          /* vkthunk.c: the device has a second queue */

static PFN_vkGetDeviceProcAddr gdpa;
#define VKF(n) static PFN_##n p##n
VKF(vkCreateCommandPool); VKF(vkAllocateCommandBuffers); VKF(vkBeginCommandBuffer); VKF(vkEndCommandBuffer);
VKF(vkCmdPipelineBarrier); VKF(vkCmdCopyImage); VKF(vkCmdBlitImage); VKF(vkCmdClearColorImage); VKF(vkQueueSubmit);
VKF(vkCreateFence); VKF(vkWaitForFences); VKF(vkResetFences); VKF(vkCreateImage); VKF(vkGetImageMemoryRequirements);
VKF(vkAllocateMemory); VKF(vkBindImageMemory); VKF(vkGetDeviceQueue); VKF(vkGetPhysicalDeviceMemoryProperties);
VKF(vkCreateBuffer); VKF(vkGetBufferMemoryRequirements); VKF(vkBindBufferMemory); VKF(vkMapMemory); VKF(vkCmdCopyBufferToImage);
static VkCommandPool cpool;
#define NCB 16
static VkCommandBuffer cbs[NCB]; static VkFence cfs[NCB]; static unsigned cbi;
static int64_t sc_rgba, sc_bgra_ok;

static int vk_load(void) {
    void *vl = dlopen("libvulkan.so", RTLD_NOW);
    PFN_vkGetInstanceProcAddr gipa = vl ? (PFN_vkGetInstanceProcAddr)dlsym(vl, "vkGetInstanceProcAddr") : 0;
    gdpa = gipa ? (PFN_vkGetDeviceProcAddr)gipa(vki, "vkGetDeviceProcAddr") : 0;
    if (!gdpa) return 0;
#define VKL(n) p##n = (PFN_##n)gdpa(vkd, #n)
    VKL(vkCreateCommandPool); VKL(vkAllocateCommandBuffers); VKL(vkBeginCommandBuffer); VKL(vkEndCommandBuffer);
    VKL(vkCmdPipelineBarrier); VKL(vkCmdCopyImage); VKL(vkCmdBlitImage); VKL(vkCmdClearColorImage); VKL(vkQueueSubmit);
    VKL(vkCreateFence); VKL(vkWaitForFences); VKL(vkResetFences); VKL(vkCreateImage); VKL(vkGetImageMemoryRequirements);
    VKL(vkAllocateMemory); VKL(vkBindImageMemory); VKL(vkGetDeviceQueue);
    VKL(vkCreateBuffer); VKL(vkGetBufferMemoryRequirements); VKL(vkBindBufferMemory); VKL(vkMapMemory); VKL(vkCmdCopyBufferToImage);
    pvkGetPhysicalDeviceMemoryProperties = (PFN_vkGetPhysicalDeviceMemoryProperties)gipa(vki, "vkGetPhysicalDeviceMemoryProperties");
    pvkGetDeviceQueue(vkd, vkqf, 0, &vkq0); vkq = vkq0; if (vrb_queue2) { pvkGetDeviceQueue(vkd, vkqf, 1, &vkq); if (vkq && vkq != vkq0) xq = &xq_own; }
    if (ws_mode == 4 && !vrb_queue2) ws_mode = 3;
    VkCommandPoolCreateInfo pci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, 0, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, vkqf };
    pvkCreateCommandPool(vkd, &pci, 0, &cpool);
    VkCommandBufferAllocateInfo cai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, 0, cpool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, NCB };
    pvkAllocateCommandBuffers(vkd, &cai, cbs);
    for (int i = 0; i < NCB; i++) { VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, 0, VK_FENCE_CREATE_SIGNALED_BIT }; pvkCreateFence(vkd, &fci, 0, &cfs[i]); }
    return 1;
}
static int cq_on = -1;
/* The recommended eye size is asked for and logged when it changes; the eyes keep their own size. */
static void rec_ask(const XrCompositionLayerProjection *proj, XrTime when) {
    static PFN_xrGetRecommendedLayerResolutionMETA f; static int w, h, said;
    if (rec_on < 1) return;
    if (!f && (XR_FAILED(pxrGetInstanceProcAddr(xi, "xrGetRecommendedLayerResolutionMETA", (PFN_xrVoidFunction *)&f)) || !f)) { rec_on = 0; host_log("xr: no recommended layer size call"); return; }
    XrRecommendedLayerResolutionGetInfoMETA gi = { XR_TYPE_RECOMMENDED_LAYER_RESOLUTION_GET_INFO_META }; gi.layer = (const XrCompositionLayerBaseHeader *)proj; gi.predictedDisplayTime = when;
    XrRecommendedLayerResolutionMETA o = { XR_TYPE_RECOMMENDED_LAYER_RESOLUTION_META };
    XrResult r = f(xs, &gi, &o);
    if (XR_FAILED(r)) { if (said++ < 3) host_log("xr: recommended layer size -> %d", (int)r); return; }
    if (o.isValid && (o.recommendedImageDimensions.width != w || o.recommendedImageDimensions.height != h)) { w = o.recommendedImageDimensions.width; h = o.recommendedImageDimensions.height; if (said++ < 20) host_log("xr: recommended eye size %dx%d (kept ours)", w, h); }
}
/* L4D2_GPUPROF: where the game thread is in the VR calls, ms per frame (5 s averages) */
enum { W_WAIT, W_BEGIN, W_ACQ, W_SWAIT, W_FENCE, W_SUBMIT, W_END, W_LOOP, W_EYE0, W_N };
static double wt[W_N]; static unsigned wt_n; static double wt_t0, wt_ret;
static __thread int wt_off;                              /* the steady loop's own waits are not the game's */
#define WT(k, call) do { double t_ = vrb_seconds(); call; if (!wt_off) wt[k] += vrb_seconds() - t_; } while (0)
static void wt_frame(void) {
    if (cq_on < 1) return;
    double now = vrb_seconds(); wt_n++;
    if (now - wt_t0 < 5) return;
    double k = 1000.0 / wt_n;
    host_log("gpuprof: game thread per frame: total %.1f ms; waitframe %.1f beginframe %.1f acquire %.1f imagewait %.1f fence %.1f submit %.1f endframe %.1f; poses to first eye %.1f, poses to end %.1f",
             (now - wt_t0) * k, wt[W_WAIT] * k, wt[W_BEGIN] * k, wt[W_ACQ] * k, wt[W_SWAIT] * k, wt[W_FENCE] * k, wt[W_SUBMIT] * k, wt[W_END] * k, wt[W_EYE0] * k, wt[W_LOOP] * k);
    memset(wt, 0, sizeof wt); wt_n = 0; wt_t0 = now;
}
/* L4D2_GPUPROF: GPU time of our own copies into the headset's images */
static VkQueryPool cqp; static float cq_period = 1; static int cq_used[16]; static double cq_ms, cq_t0; static int cq_n;
static void cq_init(void) {
    const char *e = getenv("L4D2_GPUPROF"); cq_on = 0;
    if (!e || atoi(e) < 1 || NCB > 16) return;
    PFN_vkCreateQueryPool mk = (PFN_vkCreateQueryPool)gdpa(vkd, "vkCreateQueryPool");
    VkQueryPoolCreateInfo qi = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO }; qi.queryType = VK_QUERY_TYPE_TIMESTAMP; qi.queryCount = 32;
    if (mk && mk(vkd, &qi, 0, &cqp) == VK_SUCCESS) cq_on = 1;
    cq_period = 52.083f;                                  /* Adreno: 19.2 MHz */
}
#define CQ(f) ((PFN_##f)gdpa(vkd, #f))
/* a command buffer whose last use has finished */
static VkCommandBuffer cb_begin(void) {
    unsigned i = cbi++ % NCB;
    WT(W_FENCE, pvkWaitForFences(vkd, 1, &cfs[i], VK_TRUE, UINT64_MAX)); pvkResetFences(vkd, 1, &cfs[i]);
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, 0, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    if (cq_on < 0) cq_init();
    if (cq_on && cq_used[i]) {
        uint64_t q[2];
        if (CQ(vkGetQueryPoolResults)(vkd, cqp, i * 2, 2, sizeof q, q, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) { cq_ms += (double)(q[1] - q[0]) * cq_period * 1e-6; cq_n++; }
        double now = vrb_seconds();
        if (now - cq_t0 > 5) { host_log("gpuprof: eye/overlay copies %.1f ms/s, %.1f copies/s", cq_ms / (now - cq_t0), cq_n / (now - cq_t0)); cq_ms = 0; cq_n = 0; cq_t0 = now; }
    }
    pvkBeginCommandBuffer(cbs[i], &bi);
    if (cq_on) { CQ(vkCmdResetQueryPool)(cbs[i], cqp, i * 2, 2); CQ(vkCmdWriteTimestamp)(cbs[i], VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, cqp, i * 2); cq_used[i] = 1; }
    return cbs[i];
}
static int cb_loading;                                   /* the loading screen: nothing of DXVK in it */
static void cb_submit(VkCommandBuffer cb) {
    unsigned i; for (i = 0; i < NCB && cbs[i] != cb; i++) ;
    if (cq_on > 0) CQ(vkCmdWriteTimestamp)(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, cqp, i * 2 + 1);
    pvkEndCommandBuffer(cb);
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO }; si.commandBufferCount = 1; si.pCommandBuffers = &cb;
    WT(W_SUBMIT, pthread_mutex_t *ql = cb_loading ? xq : &g_vk_queue_lock; pthread_mutex_lock(ql); pvkQueueSubmit(cb_loading ? vkq : vkq0, 1, &si, cfs[i]); pthread_mutex_unlock(ql));
}
static void barrier(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to, VkAccessFlags sa, VkAccessFlags da) {
    VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    b.srcAccessMask = sa; b.dstAccessMask = da; b.oldLayout = from; b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b.image = img;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; b.subresourceRange.levelCount = 1; b.subresourceRange.layerCount = 1;
    pvkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, 0, 0, 0, 1, &b);
}
static VkImage plain_image(uint32_t w, uint32_t h, VkFormat f) {
    VkImageCreateInfo ci = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    ci.imageType = VK_IMAGE_TYPE_2D; ci.format = f; ci.extent.width = w; ci.extent.height = h; ci.extent.depth = 1;
    ci.mipLevels = 1; ci.arrayLayers = 1; ci.samples = VK_SAMPLE_COUNT_1_BIT; ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VkImage img;
    if (pvkCreateImage(vkd, &ci, 0, &img) != VK_SUCCESS) return 0;
    VkMemoryRequirements mr; pvkGetImageMemoryRequirements(vkd, img, &mr);
    VkPhysicalDeviceMemoryProperties mp; pvkGetPhysicalDeviceMemoryProperties(vkpd, &mp);
    uint32_t type = 0;
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((mr.memoryTypeBits >> i & 1) && (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) { type = i; break; }
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, 0, mr.size, type };
    VkDeviceMemory mem;
    if (pvkAllocateMemory(vkd, &ai, 0, &mem) != VK_SUCCESS) return 0;
    pvkBindImageMemory(vkd, img, mem, 0);
    return img;
}
static int is_bgra(uint32_t f) { return f == VK_FORMAT_B8G8R8A8_UNORM || f == VK_FORMAT_B8G8R8A8_SRGB; }

/* ---------------------------------------------------------------- eye copy as one draw
 * The raw copy + blit moved every pixel twice (~1.8 ms of GPU per eye, 2026-12-16). Here the eye is drawn
 * once: texelFetch through an sRGB view into the sRGB swapchain image, which gives the same bytes back. */
static const uint32_t blit_vs[] = {0x07230203,0x00010300,0x000d000a,0x0000002c,
0x00000000,0x00020011,0x00000001,0x0006000b,
0x00000001,0x4c534c47,0x6474732e,0x3035342e,
0x00000000,0x0003000e,0x00000000,0x00000001,
0x0007000f,0x00000000,0x00000004,0x6e69616d,
0x00000000,0x0000000c,0x0000001d,0x00040047,
0x0000000c,0x0000000b,0x0000002a,0x00050048,
0x0000001b,0x00000000,0x0000000b,0x00000000,
0x00050048,0x0000001b,0x00000001,0x0000000b,
0x00000001,0x00050048,0x0000001b,0x00000002,
0x0000000b,0x00000003,0x00050048,0x0000001b,
0x00000003,0x0000000b,0x00000004,0x00030047,
0x0000001b,0x00000002,0x00020013,0x00000002,
0x00030021,0x00000003,0x00000002,0x00030016,
0x00000006,0x00000020,0x00040017,0x00000007,
0x00000006,0x00000002,0x00040015,0x0000000a,
0x00000020,0x00000001,0x00040020,0x0000000b,
0x00000001,0x0000000a,0x0004003b,0x0000000b,
0x0000000c,0x00000001,0x0004002b,0x0000000a,
0x0000000e,0x00000001,0x0004002b,0x0000000a,
0x00000010,0x00000002,0x00040017,0x00000017,
0x00000006,0x00000004,0x00040015,0x00000018,
0x00000020,0x00000000,0x0004002b,0x00000018,
0x00000019,0x00000001,0x0004001c,0x0000001a,
0x00000006,0x00000019,0x0006001e,0x0000001b,
0x00000017,0x00000006,0x0000001a,0x0000001a,
0x00040020,0x0000001c,0x00000003,0x0000001b,
0x0004003b,0x0000001c,0x0000001d,0x00000003,
0x0004002b,0x0000000a,0x0000001e,0x00000000,
0x0004002b,0x00000006,0x00000020,0x40000000,
0x0004002b,0x00000006,0x00000022,0x3f800000,
0x0004002b,0x00000006,0x00000025,0x00000000,
0x00040020,0x00000029,0x00000003,0x00000017,
0x0005002c,0x00000007,0x0000002b,0x00000022,
0x00000022,0x00050036,0x00000002,0x00000004,
0x00000000,0x00000003,0x000200f8,0x00000005,
0x0004003d,0x0000000a,0x0000000d,0x0000000c,
0x000500c4,0x0000000a,0x0000000f,0x0000000d,
0x0000000e,0x000500c7,0x0000000a,0x00000011,
0x0000000f,0x00000010,0x0004006f,0x00000006,
0x00000012,0x00000011,0x000500c7,0x0000000a,
0x00000014,0x0000000d,0x00000010,0x0004006f,
0x00000006,0x00000015,0x00000014,0x00050050,
0x00000007,0x00000016,0x00000012,0x00000015,
0x0005008e,0x00000007,0x00000021,0x00000016,
0x00000020,0x00050083,0x00000007,0x00000024,
0x00000021,0x0000002b,0x00050051,0x00000006,
0x00000026,0x00000024,0x00000000,0x00050051,
0x00000006,0x00000027,0x00000024,0x00000001,
0x00070050,0x00000017,0x00000028,0x00000026,
0x00000027,0x00000025,0x00000022,0x00050041,
0x00000029,0x0000002a,0x0000001d,0x0000001e,
0x0003003e,0x0000002a,0x00000028,0x000100fd,
0x00010038};
static const uint32_t blit_fs[] = {0x07230203,0x00010300,0x000d000a,0x00000021,
0x00000000,0x00020011,0x00000001,0x0006000b,
0x00000001,0x4c534c47,0x6474732e,0x3035342e,
0x00000000,0x0003000e,0x00000000,0x00000001,
0x0007000f,0x00000004,0x00000004,0x6e69616d,
0x00000000,0x00000009,0x00000010,0x00030010,
0x00000004,0x00000007,0x00040047,0x00000009,
0x0000001e,0x00000000,0x00040047,0x0000000d,
0x00000022,0x00000000,0x00040047,0x0000000d,
0x00000021,0x00000000,0x00040047,0x00000010,
0x0000000b,0x0000000f,0x00050048,0x00000017,
0x00000000,0x00000023,0x00000000,0x00030047,
0x00000017,0x00000002,0x00020013,0x00000002,
0x00030021,0x00000003,0x00000002,0x00030016,
0x00000006,0x00000020,0x00040017,0x00000007,
0x00000006,0x00000004,0x00040020,0x00000008,
0x00000003,0x00000007,0x0004003b,0x00000008,
0x00000009,0x00000003,0x00090019,0x0000000a,
0x00000006,0x00000001,0x00000000,0x00000000,
0x00000000,0x00000001,0x00000000,0x0003001b,
0x0000000b,0x0000000a,0x00040020,0x0000000c,
0x00000000,0x0000000b,0x0004003b,0x0000000c,
0x0000000d,0x00000000,0x00040020,0x0000000f,
0x00000001,0x00000007,0x0004003b,0x0000000f,
0x00000010,0x00000001,0x00040017,0x00000011,
0x00000006,0x00000002,0x00040015,0x00000014,
0x00000020,0x00000001,0x00040017,0x00000015,
0x00000014,0x00000002,0x0003001e,0x00000017,
0x00000015,0x00040020,0x00000018,0x00000009,
0x00000017,0x0004003b,0x00000018,0x00000019,
0x00000009,0x0004002b,0x00000014,0x0000001a,
0x00000000,0x00040020,0x0000001b,0x00000009,
0x00000015,0x00050036,0x00000002,0x00000004,
0x00000000,0x00000003,0x000200f8,0x00000005,
0x0004003d,0x0000000b,0x0000000e,0x0000000d,
0x0004003d,0x00000007,0x00000012,0x00000010,
0x0007004f,0x00000011,0x00000013,0x00000012,
0x00000012,0x00000000,0x00000001,0x0004006e,
0x00000015,0x00000016,0x00000013,0x00050041,
0x0000001b,0x0000001c,0x00000019,0x0000001a,
0x0004003d,0x00000015,0x0000001d,0x0000001c,
0x00050080,0x00000015,0x0000001e,0x00000016,
0x0000001d,0x00040064,0x0000000a,0x0000001f,
0x0000000e,0x0007005f,0x00000007,0x00000020,
0x0000001f,0x0000001e,0x00000002,0x0000001a,
0x0003003e,0x00000009,0x00000020,0x000100fd,
0x00010038};
#include "eyeaa_spv.h"
static VkPipeline bl_pipe_aa; static int bl_eye;   /* L4D2_EDGES=1: the eye pictures get smoothed edges on their way to the headset (not the menus) */
static VkRenderPass bl_rp; static VkPipeline bl_pipe; static VkPipelineLayout bl_pl; static VkDescriptorSetLayout bl_dl;
static VkDescriptorPool bl_dp; static VkSampler bl_smp; static int bl_state;   /* 0 not made, 1 ready, 2 no */
#define BLSRC 16
static VkSampler bl_lin;
static struct { VkImage img; VkImageView v; VkDescriptorSet ds; uint32_t f; } bl_src[BLSRC];
static pthread_mutex_t bl_mx = PTHREAD_MUTEX_INITIALIZER;
static struct { VkImage img; VkImageView v; VkFramebuffer fb; } bl_dst[64]; static unsigned bl_ndst;
#define VKF(n) PFN_##n n = (PFN_##n)gdpa(vkd, #n)
static int bl_init(void) {
    bl_state = 2;
    const char *off = getenv("L4D2_EYE_DRAW"); if (off && !atoi(off)) return 0;
    VKF(vkCreateRenderPass); VKF(vkCreateDescriptorSetLayout); VKF(vkCreatePipelineLayout); VKF(vkCreateShaderModule);
    VKF(vkCreateGraphicsPipelines); VKF(vkCreateDescriptorPool); VKF(vkCreateSampler); VKF(vkAllocateDescriptorSets);
    VkAttachmentDescription ad = { 0, (VkFormat)sc_rgba, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_STORE,
        VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkAttachmentReference ar = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkSubpassDescription sd = { 0, VK_PIPELINE_BIND_POINT_GRAPHICS }; sd.colorAttachmentCount = 1; sd.pColorAttachments = &ar;
    VkSubpassDependency dep = { VK_SUBPASS_EXTERNAL, 0, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, 0 };
    VkRenderPassCreateInfo rc = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO }; rc.attachmentCount = 1; rc.pAttachments = &ad; rc.subpassCount = 1; rc.pSubpasses = &sd; rc.dependencyCount = 1; rc.pDependencies = &dep;
    if (vkCreateRenderPass(vkd, &rc, 0, &bl_rp)) return 0;
    VkSamplerCreateInfo si = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO }; si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (vkCreateSampler(vkd, &si, 0, &bl_smp)) return 0;
    si.magFilter = si.minFilter = VK_FILTER_LINEAR; if (vkCreateSampler(vkd, &si, 0, &bl_lin)) return 0;
    VkDescriptorSetLayoutBinding lb = { 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, 0 };
    VkDescriptorSetLayoutCreateInfo lc = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO }; lc.bindingCount = 1; lc.pBindings = &lb;
    if (vkCreateDescriptorSetLayout(vkd, &lc, 0, &bl_dl)) return 0;
    VkPushConstantRange pr = { VK_SHADER_STAGE_FRAGMENT_BIT, 0, 8 };
    VkPipelineLayoutCreateInfo plc = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO }; plc.setLayoutCount = 1; plc.pSetLayouts = &bl_dl; plc.pushConstantRangeCount = 1; plc.pPushConstantRanges = &pr;
    if (vkCreatePipelineLayout(vkd, &plc, 0, &bl_pl)) return 0;
    VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, BLSRC };
    VkDescriptorPoolCreateInfo dc = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO }; dc.maxSets = BLSRC; dc.poolSizeCount = 1; dc.pPoolSizes = &ps;
    if (vkCreateDescriptorPool(vkd, &dc, 0, &bl_dp)) return 0;
    for (int i = 0; i < BLSRC; i++) {
        VkDescriptorSetAllocateInfo da = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, 0, bl_dp, 1, &bl_dl };
        if (vkAllocateDescriptorSets(vkd, &da, &bl_src[i].ds)) return 0;
    }
    VkShaderModule vs, fs; VkShaderModuleCreateInfo mc = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    mc.codeSize = sizeof blit_vs; mc.pCode = blit_vs; if (vkCreateShaderModule(vkd, &mc, 0, &vs)) return 0;
    mc.codeSize = sizeof blit_fs; mc.pCode = blit_fs; if (vkCreateShaderModule(vkd, &mc, 0, &fs)) return 0;
    VkPipelineShaderStageCreateInfo st[2] = { { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO }, { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO } };
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st[0].module = vs; st[0].pName = "main"; st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = fs; st[1].pName = "main";
    VkPipelineVertexInputStateCreateInfo vi = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO }; ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO }; vp.viewportCount = vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO }; rs.lineWidth = 1;
    VkPipelineMultisampleStateCreateInfo ms = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO }; ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState ba; memset(&ba, 0, sizeof ba); ba.colorWriteMask = 15;
    VkPipelineColorBlendStateCreateInfo cb = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO }; cb.attachmentCount = 1; cb.pAttachments = &ba;
    VkDynamicState dy[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dsi = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO }; dsi.dynamicStateCount = 2; dsi.pDynamicStates = dy;
    VkGraphicsPipelineCreateInfo gp = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO }; gp.stageCount = 2; gp.pStages = st; gp.pVertexInputState = &vi; gp.pInputAssemblyState = &ia;
    gp.pViewportState = &vp; gp.pRasterizationState = &rs; gp.pMultisampleState = &ms; gp.pColorBlendState = &cb; gp.pDynamicState = &dsi; gp.layout = bl_pl; gp.renderPass = bl_rp;
    if (vkCreateGraphicsPipelines(vkd, 0, 1, &gp, 0, &bl_pipe)) return 0;
    { const char *e = getenv("L4D2_EDGES"); if (e && atoi(e)) { VkShaderModule fa; mc.codeSize = sizeof blit_fs_aa; mc.pCode = blit_fs_aa;
        if (!vkCreateShaderModule(vkd, &mc, 0, &fa)) { st[1].module = fa;
          /* L4D2_SHARPEN = percent: crisper fine detail in the same pass  */
          const char *se = getenv("L4D2_SHARPEN"); float sharp = se ? (float)atof(se) / 100.0f : 0; VkSpecializationMapEntry sm = { 0, 0, sizeof sharp }; VkSpecializationInfo si = { 1, &sm, sizeof sharp, &sharp }; st[1].pSpecializationInfo = &si;
          host_log("xr: eye pictures sharpened by %.0f%%", sharp * 100);
          if (vkCreateGraphicsPipelines(vkd, 0, 1, &gp, 0, &bl_pipe_aa)) bl_pipe_aa = 0; }
        host_log("xr: edge smoothing of the eye pictures %s", bl_pipe_aa ? "on" : "could not be made"); } }
    bl_state = 1; host_log("xr: eye pictures go to the headset with one draw");
    return 1;
}
static VkImageView bl_view(VkImage img, VkFormat f) {
    VKF(vkCreateImageView); VkImageViewCreateInfo vc = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO }; VkImageView v = 0;
    vc.image = img; vc.viewType = VK_IMAGE_VIEW_TYPE_2D; vc.format = f; vc.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; vc.subresourceRange.levelCount = vc.subresourceRange.layerCount = 1;
    return vkCreateImageView(vkd, &vc, 0, &v) == VK_SUCCESS ? v : 0;
}
/* the game frees an image: our view of it must go first (DXVK only frees what the GPU is done with) */
void vrb_image_gone(VkImage img) {
    pthread_mutex_lock(&bl_mx);
    for (int i = 0; i < BLSRC; i++) if (bl_src[i].img == img && img) { VKF(vkDestroyImageView); vkDestroyImageView(vkd, bl_src[i].v, 0); bl_src[i].img = 0; bl_src[i].v = 0; }
    pthread_mutex_unlock(&bl_mx);
}
int vk13_image_drawable(VkImage img);
static int bl_draw(VkCommandBuffer cb, VkImage src, VkFormat f, int32_t x0, int32_t y0, VkImage dst, uint32_t w, uint32_t h) {
    int s, d; VkDescriptorSet ds = 0;
    pthread_mutex_lock(&bl_mx);
    for (s = 0; s < BLSRC && bl_src[s].img != src; s++) ;
    if (s == BLSRC && vk13_image_drawable(src)) {
        for (s = 0; s < BLSRC && bl_src[s].img; s++) ;
        if (s < BLSRC) {
            VkImageView v = bl_view(src, f);
            if (v) {
                VKF(vkUpdateDescriptorSets); VkDescriptorImageInfo ii = { bl_lin, v, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };   /* the plain copy uses texelFetch: the sampler does not matter to it */
                VkWriteDescriptorSet wr = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET }; wr.dstSet = bl_src[s].ds; wr.descriptorCount = 1; wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; wr.pImageInfo = &ii;
                vkUpdateDescriptorSets(vkd, 1, &wr, 0, 0); bl_src[s].img = src; bl_src[s].v = v;
            } else s = BLSRC;
        }
    }
    if (s < BLSRC) ds = bl_src[s].ds;
    pthread_mutex_unlock(&bl_mx);
    if (!ds) return 0;
    for (d = 0; d < (int)bl_ndst && bl_dst[d].img != dst; d++) ;
    if (d == (int)bl_ndst) {
        if (bl_ndst == 64) return 0;
        VKF(vkCreateFramebuffer); VkImageView v = bl_view(dst, (VkFormat)sc_rgba); if (!v) return 0;
        VkFramebufferCreateInfo fc = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO }; fc.renderPass = bl_rp; fc.attachmentCount = 1; fc.pAttachments = &v; fc.width = w; fc.height = h; fc.layers = 1;
        if (vkCreateFramebuffer(vkd, &fc, 0, &bl_dst[d].fb)) return 0;
        bl_dst[d].img = dst; bl_dst[d].v = v; bl_ndst++;
    }
    static PFN_vkCmdBeginRenderPass bp; static PFN_vkCmdEndRenderPass ep; static PFN_vkCmdBindPipeline bi; static PFN_vkCmdBindDescriptorSets bs;
    static PFN_vkCmdPushConstants pc; static PFN_vkCmdSetViewport sv; static PFN_vkCmdSetScissor ss; static PFN_vkCmdDraw dr;
    if (!dr) { bp = CQ(vkCmdBeginRenderPass); ep = CQ(vkCmdEndRenderPass); bi = CQ(vkCmdBindPipeline); bs = CQ(vkCmdBindDescriptorSets); pc = CQ(vkCmdPushConstants); sv = CQ(vkCmdSetViewport); ss = CQ(vkCmdSetScissor); dr = CQ(vkCmdDraw); }
    barrier(cb, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    VkRenderPassBeginInfo rb = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO }; rb.renderPass = bl_rp; rb.framebuffer = bl_dst[d].fb; rb.renderArea.extent.width = w; rb.renderArea.extent.height = h;
    bp(cb, &rb, VK_SUBPASS_CONTENTS_INLINE); bi(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, bl_eye && bl_pipe_aa ? bl_pipe_aa : bl_pipe); bs(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, bl_pl, 0, 1, &ds, 0, 0);
    int32_t o[2] = { x0, y0 }; pc(cb, bl_pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 8, o);
    VkViewport vp = { 0, 0, (float)w, (float)h, 0, 1 }; VkRect2D sc = { { 0, 0 }, { w, h } }; sv(cb, 0, 1, &vp); ss(cb, 0, 1, &sc);
    dr(cb, 3, 1, 0, 0); ep(cb);
    barrier(cb, src, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, 0, VK_ACCESS_TRANSFER_READ_BIT);
    return 1;
}

/* ---------------------------------------------------------------- swapchains: eyes, overlays, beams */
typedef struct {
    XrSwapchain sc; uint32_t w, h, n, idx; int acquired; XrSwapchainImageVulkanKHR img[8];
    VkImage mid; uint32_t mw, mh; VkFormat mf;   /* private sRGB copy of the game's pixels */
    int solid;                             /* filled once with white (laser beam) */
} Slot;
static int slot_size(Slot *S, uint32_t w, uint32_t h) {
    if (S->sc && S->w == w && S->h == h) return 1;
    if (S->sc && S->w && S->h) { static int said; if (said++ < 8) host_log("xr: swapchain %ux%u -> %ux%u (new one, old kept)", S->w, S->h, w, h); }
    XrSwapchainCreateInfo sc = { XR_TYPE_SWAPCHAIN_CREATE_INFO };
    sc.usageFlags = XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT | XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    sc.format = sc_rgba; sc.sampleCount = 1; sc.width = w; sc.height = h; sc.faceCount = 1; sc.arraySize = 1; sc.mipCount = 1;
    XrSwapchain s;
    if (!xr_ok(XRQ(pxrCreateSwapchain(xs, &sc, &s)), "xrCreateSwapchain")) return 0;
    S->sc = s; S->n = 0; S->w = w; S->h = h; S->solid = 0;
    for (int k = 0; k < 8; k++) { S->img[k].type = XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR; S->img[k].next = 0; }
    pxrEnumerateSwapchainImages(S->sc, 8, &S->n, (XrSwapchainImageBaseHeader *)S->img);
    return 1;
}
static __thread int acq_unlock;
static VkImage slot_acquire(Slot *S) {
    XrSwapchainImageAcquireInfo ai = { XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO };
    XrResult ar; WT(W_ACQ, ar = XRQ(pxrAcquireSwapchainImage(S->sc, &ai, &S->idx)));
    if (XR_FAILED(ar)) return 0;
    XrSwapchainImageWaitInfo wi = { XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO }; wi.timeout = XR_INFINITE_DURATION;
    /* overlay pictures wait up to a refresh for a free image: not under the lock, the eyes and the poses need it (acq_unlock) */
    if (acq_unlock) pthread_mutex_unlock(&xmx);
    WT(W_SWAIT, pxrWaitSwapchainImage(S->sc, &wi));
    if (acq_unlock) pthread_mutex_lock(&xmx);
    S->acquired = 1;
    return S->img[S->idx].image;
}
static void slot_release(Slot *S) {
    if (!S->acquired) return;
    XrSwapchainImageReleaseInfo ri = { XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO };
    XRQ(pxrReleaseSwapchainImage(S->sc, &ri));
    S->acquired = 0;
}
void vk13_images_hold(void); void vk13_images_release(void); int vk13_image_fits(VkImage img, uint32_t w, uint32_t h);
static int image_gone_skip(VkImage img, uint32_t w, uint32_t h) {   /* call with the images held */
    if (vk13_image_fits(img, w, h)) return 0;
    static int said; if (said++ < 8) host_log("xr: a picture the game already threw away was not copied (%p)", (void *)img);
    return 1;
}
/* copy region (x,y,w,h) of a game image (TRANSFER_SRC_OPTIMAL) into the slot's next image */
static int slot_copy(Slot *S, const VrbVkTex *t, const float b[4]) {
    float u0 = fminf(b[0], b[2]), u1 = fmaxf(b[0], b[2]), v0 = fminf(b[1], b[3]), v1 = fmaxf(b[1], b[3]);
    int32_t x0 = (int32_t)(u0 * t->width + 0.5f), y0 = (int32_t)(v0 * t->height + 0.5f);
    uint32_t w = (uint32_t)((u1 - u0) * t->width + 0.5f), h = (uint32_t)((v1 - v0) * t->height + 0.5f);
    if (!w || !h || !slot_size(S, w, h)) return 0;
    /* The Adreno driver allocates kernel memory inside every vkCmdCopyImage into a swapchain image
     * (~9% of the game thread in play, headset profile 2026-12-16). Now: a raw copy (same bytes)
     * into a private image tagged sRGB, then a 1:1 nearest sRGB->sRGB blit into the swapchain,
     * which gives back the same bytes and also turns BGRA into RGBA. The game's pixels are
     * already gamma encoded, so the swapchain (sRGB) must get them unchanged. */
    VkImage src = (VkImage)t->image, dst;
    /* test: L4D2_SHOWRT=1 shows the outline work pictures in place of the eyes (left: full size colours, right: the blurred small one) */
    { extern VkImage vk13_dbg_img[2]; static int on = -1; if (on < 0) on = getenv("L4D2_SHOWRT") != NULL; if (on && bl_eye && vk13_dbg_img[bl_eye - 1]) { src = vk13_dbg_img[bl_eye - 1]; x0 = y0 = 0; } }
    uint32_t f = t->format;
    VkFormat mf = is_bgra(f) ? VK_FORMAT_B8G8R8A8_SRGB : (f == VK_FORMAT_R8G8B8A8_UNORM || f == VK_FORMAT_R8G8B8A8_SRGB) ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_UNDEFINED;
    if (!bl_state && vkd) bl_init();
    if (mf && bl_state == 1 && vk13_image_drawable(src)) {
        if (!(dst = slot_acquire(S))) return 0;
        vk13_images_hold();
        if (image_gone_skip(src, x0 + w, y0 + h)) { vk13_images_release(); return 0; }
        VkCommandBuffer cb = cb_begin(); int ok = bl_draw(cb, src, mf, x0, y0, dst, w, h); cb_submit(cb);
        vk13_images_release();
        if (ok) return 1;
        bl_state = 2; host_log("xr: eye draw not possible, copying instead"); slot_release(S);
    }
    if (mf && (!S->mid || S->mw != w || S->mh != h || S->mf != mf)) { S->mid = plain_image(w, h, mf); S->mw = w; S->mh = h; S->mf = mf; }
    if (mf && !S->mid) return 0;
    if (!(dst = slot_acquire(S))) return 0;
    vk13_images_hold();
    if (image_gone_skip(src, x0 + w, y0 + h)) { vk13_images_release(); return 0; }
    VkCommandBuffer cb = cb_begin();
    VkImage from = src; int32_t fx = x0, fy = y0;
    if (mf) {
        barrier(cb, S->mid, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
        VkImageCopy r = { { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, { x0, y0, 0 }, { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, { 0, 0, 0 }, { w, h, 1 } };
        pvkCmdCopyImage(cb, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, S->mid, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
        barrier(cb, S->mid, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        from = S->mid; fx = fy = 0;
    }
    barrier(cb, dst, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
    VkImageBlit bl = { { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, { { fx, fy, 0 }, { fx + (int32_t)w, fy + (int32_t)h, 1 } },
                       { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, { { 0, 0, 0 }, { (int32_t)w, (int32_t)h, 1 } } };
    pvkCmdBlitImage(cb, from, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, VK_FILTER_NEAREST);
    barrier(cb, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT);
    cb_submit(cb);
    vk13_images_release();
    return 1;
}
static int slot_solid(Slot *S) {
    if (!slot_size(S, 4, 4)) return 0;
    VkImage dst = slot_acquire(S);
    if (!dst) return 0;
    VkCommandBuffer cb = cb_begin();
    barrier(cb, dst, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
    VkClearColorValue cv = { { 0.55f, 0.85f, 1.0f, 1.0f } };
    VkImageSubresourceRange rr = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    pvkCmdClearColorImage(cb, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv, 1, &rr);
    barrier(cb, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT);
    cb_submit(cb);
    return 1;
}

static Slot eyes[2];
/* ---- in-between pictures: a movement map and a depth map per eye ---- */
static Slot ws_mv[2], ws_dp[2]; static int64_t ws_df;
static int ws_slot(Slot *S, int64_t fmt, XrSwapchainUsageFlags use) {
    if (S->sc) return 1;
    XrSwapchainCreateInfo sc = { XR_TYPE_SWAPCHAIN_CREATE_INFO };
    sc.usageFlags = use | XR_SWAPCHAIN_USAGE_SAMPLED_BIT | (getenv("L4D2_WARP_DUMP") ? XR_SWAPCHAIN_USAGE_TRANSFER_SRC_BIT : 0); sc.format = fmt; sc.sampleCount = 1;
    sc.width = ws_w; sc.height = ws_h; sc.faceCount = 1; sc.arraySize = 1; sc.mipCount = 1;
    if (!xr_ok(XRQ(pxrCreateSwapchain(xs, &sc, &S->sc)), "xrCreateSwapchain (in-between)")) { S->sc = 0; return 0; }
    S->w = ws_w; S->h = ws_h;
    for (int k = 0; k < 8; k++) { S->img[k].type = XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR; S->img[k].next = 0; }
    pxrEnumerateSwapchainImages(S->sc, 8, &S->n, (XrSwapchainImageBaseHeader *)S->img);
    return 1;
}
static void ws_barrier(VkCommandBuffer cb, VkImage img, VkImageAspectFlags a, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT; b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT; b.oldLayout = from; b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b.image = img;
    b.subresourceRange.aspectMask = a; b.subresourceRange.levelCount = 1; b.subresourceRange.layerCount = 1;
    pvkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, 0, 0, 0, 1, &b);
}
#include "ws_spv.h"
/* the game's camera of each eye, this frame and the last one shown: origin, angles, near, far, fov, aspect (game units) */
typedef struct { float o[3], a[3], n, f, fov, as; } WsCam;
static WsCam ws_cam[2], ws_old[2]; static unsigned ws_ncam; static int ws_have_old; static VkImage ws_eye[2]; static float ws_b[2][4];
static struct { VkImage eye, img; VkImageView v; VkDescriptorSet ds, zs; VkImage zi; VkImageView zv; uint32_t w, h; int fresh; VkImage pimg; VkImageView pv; int pfresh; } ws_src[2];   /* pimg = the depth before the hands' pass */   /* zi = distances, map sized */
static VkImage st_image(uint32_t w, uint32_t h, VkFormat f, VkImageUsageFlags use, VkImageView *v);
static pthread_mutex_t ws_mx = PTHREAD_MUTEX_INITIALIZER;
void vrb_ws_view(int w, int h, const float *c) {   /* hooks.c: the game starts drawing this view */
    if (!ws_mode || w != (int)eye_w || h != (int)eye_h) return;
    pthread_mutex_lock(&ws_mx); memcpy(&ws_cam[ws_ncam++ & 1], c, sizeof(WsCam)); pthread_mutex_unlock(&ws_mx);
}
static VkImage sw_di; static VkFormat sw_dfmt; static uint32_t sw_dw2, sw_dh2; static VkImageLayout sw_dlay; static int sw_started_eyes;   /* SpaceWarp, see vrb_ws_eyestart */
/* vk13emu.c: the depth picture this eye is drawn with */
static struct { VkImage img; VkFormat f; uint32_t w, h; VkImageLayout l; } ws_dep[2];
void vrb_ws_depth(VkImage eye, VkImage di, VkFormat f, uint32_t w, uint32_t h, VkImageLayout l) {
    if (!ws_mode || !eye) return;
    { static int n; if (n < 12 && ws_eye[0]) { n++; host_log("xr: in-between: depth pass on image %p depth %p (eyes %p %p), %ux%u", (void *)eye, (void *)di, (void *)ws_eye[0], (void *)ws_eye[1], w, h); } }
    pthread_mutex_lock(&ws_mx);
    if (ws_mode == 1 && w == eye_w && h == eye_h) { sw_di = di; sw_dfmt = f; sw_dw2 = w; sw_dh2 = h; sw_dlay = l; }
    for (int e = 0; e < 2; e++) if (ws_eye[e] == eye) { ws_dep[e].img = di; ws_dep[e].f = f; ws_dep[e].w = w; ws_dep[e].h = h; ws_dep[e].l = l; ws_src[e].fresh = 1; }
    pthread_mutex_unlock(&ws_mx);
}
/* our own copy of an eye's depth, which the shader can read */
static VkImage ws_dimg(int e, VkImageView *pv) {
    uint32_t w = ws_dep[e].w, h = ws_dep[e].h; VkFormat f = ws_dep[e].f;
    VkImageCreateInfo ci = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO }; ci.imageType = VK_IMAGE_TYPE_2D; ci.format = f; ci.extent.width = w; ci.extent.height = h; ci.extent.depth = 1;
    ci.mipLevels = ci.arrayLayers = 1; ci.samples = VK_SAMPLE_COUNT_1_BIT; ci.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    VkImage img; VkMemoryRequirements mr; VkPhysicalDeviceMemoryProperties mp; VkDeviceMemory mem; uint32_t type = 0;
    if (pvkCreateImage(vkd, &ci, 0, &img) != VK_SUCCESS) return 0;
    pvkGetImageMemoryRequirements(vkd, img, &mr); pvkGetPhysicalDeviceMemoryProperties(vkpd, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) if ((mr.memoryTypeBits >> i & 1) && (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) { type = i; break; }
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, 0, mr.size, type };
    if (pvkAllocateMemory(vkd, &ai, 0, &mem) != VK_SUCCESS || pvkBindImageMemory(vkd, img, mem, 0) != VK_SUCCESS) return 0;
    VKF(vkCreateImageView); VkImageViewCreateInfo vc = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO }; vc.image = img; vc.viewType = VK_IMAGE_VIEW_TYPE_2D; vc.format = f;
    vc.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT; vc.subresourceRange.levelCount = vc.subresourceRange.layerCount = 1;
    if (vkCreateImageView(vkd, &vc, 0, pv) != VK_SUCCESS) return 0;
    host_log("xr: in-between: depth of eye %d, format %d, %ux%u, layout %d", e, (int)f, w, h, (int)ws_dep[e].l); return img;
}
static int ws_own(int e) {
    if (ws_src[e].img) return ws_src[e].w == ws_dep[e].w && ws_src[e].h == ws_dep[e].h;
    VkImageView v, pv; VkImage a = ws_dimg(e, &v), b = a ? ws_dimg(e, &pv) : 0; if (!b) return 0;
    pthread_mutex_lock(&ws_mx); ws_src[e].v = v; ws_src[e].pv = pv; ws_src[e].w = ws_dep[e].w; ws_src[e].h = ws_dep[e].h; ws_src[e].img = a; ws_src[e].pimg = b; pthread_mutex_unlock(&ws_mx); return 1;
}
static void ws_copy_depth(VkCommandBuffer cb, int e, VkImage to) {
    VkImageAspectFlags as = VK_IMAGE_ASPECT_DEPTH_BIT | (ws_dep[e].f == VK_FORMAT_D24_UNORM_S8_UINT || ws_dep[e].f == VK_FORMAT_D32_SFLOAT_S8_UINT ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
    ws_barrier(cb, ws_dep[e].img, as, ws_dep[e].l, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL); ws_barrier(cb, to, as, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageCopy r; memset(&r, 0, sizeof r); r.srcSubresource.aspectMask = r.dstSubresource.aspectMask = as; r.srcSubresource.layerCount = r.dstSubresource.layerCount = 1; r.extent.width = ws_src[e].w; r.extent.height = ws_src[e].h; r.extent.depth = 1;
    pvkCmdCopyImage(cb, ws_dep[e].img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, to, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
    ws_barrier(cb, ws_dep[e].img, as, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, ws_dep[e].l); ws_barrier(cb, to, as, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
}
/* vk13emu.c, on DXVK's thread, into DXVK's own commands: an eye's pass that keeps the depth is about to start. The last such pass of a
 * frame draws the player's hands and gun (found 2026-12-17 by leaving passes out), so the last copy made here is the depth without them,
 * and what is nearer at the end of the frame is exactly hand or gun. Before, zones around the aim rays guessed it and tore fingers. */
static unsigned ws_pre_n;
void vrb_ws_pre(VkCommandBuffer cb, VkImage eye, VkImage di) {
    if (ws_mode != 4 || !pvkCmdCopyImage || !pvkCmdPipelineBarrier) return;
    pthread_mutex_lock(&ws_mx); int e = ws_eye[0] == eye ? 0 : ws_eye[1] == eye ? 1 : -1;
    VkImage to = e >= 0 && ws_dep[e].img == di && ws_src[e].pimg && ws_src[e].w == ws_dep[e].w && ws_src[e].h == ws_dep[e].h ? ws_src[e].pimg : 0; pthread_mutex_unlock(&ws_mx);
    if (!to) return;
    ws_copy_depth(cb, e, to);
    pthread_mutex_lock(&ws_mx); ws_src[e].pfresh = 1; ws_pre_n++; pthread_mutex_unlock(&ws_mx);
}
static VkRenderPass ws_rp, ws_rp1; static VkPipeline ws_pipe, ws_zpipe; static VkPipelineLayout ws_pl; static VkDescriptorSetLayout ws_dl; static VkDescriptorPool ws_pool; static VkSampler ws_smp;
static struct { VkImage m, d; VkFramebuffer fb; } ws_fb[32]; static unsigned ws_nfb;
static int ws_init(void) {
    VKF(vkCreateRenderPass); VKF(vkCreateDescriptorSetLayout); VKF(vkCreatePipelineLayout); VKF(vkCreateShaderModule);
    VKF(vkCreateGraphicsPipelines); VKF(vkCreateDescriptorPool); VKF(vkCreateSampler); VKF(vkAllocateDescriptorSets); VKF(vkUpdateDescriptorSets);
    VkAttachmentDescription ad[2]; memset(ad, 0, sizeof ad);
    ad[0].format = VK_FORMAT_R16G16B16A16_SFLOAT; ad[1].format = (VkFormat)ws_df;
    for (int i = 0; i < 2; i++) { ad[i].samples = VK_SAMPLE_COUNT_1_BIT; ad[i].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; ad[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE; ad[i].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; ad[i].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE; ad[i].finalLayout = i ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL; }
    VkAttachmentReference ar = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL }, dr = { 1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
    VkSubpassDescription sd = { 0, VK_PIPELINE_BIND_POINT_GRAPHICS }; sd.colorAttachmentCount = 1; sd.pColorAttachments = &ar; sd.pDepthStencilAttachment = ws_mode == 4 ? 0 : &dr;
    VkRenderPassCreateInfo rc = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO }; rc.attachmentCount = ws_mode == 4 ? 1 : 2; rc.pAttachments = ad; rc.subpassCount = 1; rc.pSubpasses = &sd;
    if (vkCreateRenderPass(vkd, &rc, 0, &ws_rp)) return 0;
    /* colour only, for the distance pass (wsz.frag); the same as ws_rp in mode 4 */
    if (ws_mode == 4) ws_rp1 = ws_rp; else { sd.pDepthStencilAttachment = 0; rc.attachmentCount = 1; if (vkCreateRenderPass(vkd, &rc, 0, &ws_rp1)) return 0; }
    VkSamplerCreateInfo si = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO }; si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    VkDescriptorSetLayoutBinding lb[2] = { { 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, 0 }, { 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, 0 } };
    VkDescriptorSetLayoutCreateInfo lc = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO }; lc.bindingCount = 2; lc.pBindings = lb;
    if (vkCreateDescriptorSetLayout(vkd, &lc, 0, &ws_dl)) return 0;
    VkPushConstantRange pr = { VK_SHADER_STAGE_FRAGMENT_BIT, 0, 112 };
    VkPipelineLayoutCreateInfo plc = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO }; plc.setLayoutCount = 1; plc.pSetLayouts = &ws_dl; plc.pushConstantRangeCount = 1; plc.pPushConstantRanges = &pr;
    if (vkCreatePipelineLayout(vkd, &plc, 0, &ws_pl)) return 0;
    VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 8 };
    VkDescriptorPoolCreateInfo dc = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO }; dc.maxSets = 4; dc.poolSizeCount = 1; dc.pPoolSizes = &ps;
    if (vkCreateDescriptorPool(vkd, &dc, 0, &ws_pool)) return 0;
    for (int e = 0; e < 2; e++) {
        VkDescriptorSetAllocateInfo da = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, 0, ws_pool, 1, &ws_dl }; if (vkAllocateDescriptorSets(vkd, &da, &ws_src[e].ds)) return 0;
        VkDescriptorImageInfo ii = { ws_smp, ws_src[e].v, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL };
        VkWriteDescriptorSet wr = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET }; wr.dstSet = ws_src[e].ds; wr.descriptorCount = 1; wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; wr.pImageInfo = &ii;
        vkUpdateDescriptorSets(vkd, 1, &wr, 0, 0);
        ii.imageView = ws_src[e].pv; wr.dstBinding = 1; vkUpdateDescriptorSets(vkd, 1, &wr, 0, 0); wr.dstBinding = 0;
        if (vkAllocateDescriptorSets(vkd, &da, &ws_src[e].zs) || !(ws_src[e].zi = st_image(ws_w, ws_h, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, &ws_src[e].zv))) return 0;
        wr.dstSet = ws_src[e].zs; ii.imageView = ws_src[e].zv; ii.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL; vkUpdateDescriptorSets(vkd, 1, &wr, 0, 0); wr.dstBinding = 1; vkUpdateDescriptorSets(vkd, 1, &wr, 0, 0);
    }
    VkShaderModule vs, fs, zf; VkShaderModuleCreateInfo mc = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    mc.codeSize = sizeof ws_vert; mc.pCode = ws_vert; if (vkCreateShaderModule(vkd, &mc, 0, &vs)) return 0;
    mc.codeSize = sizeof ws_frag; mc.pCode = ws_frag; if (vkCreateShaderModule(vkd, &mc, 0, &fs)) return 0;
    mc.codeSize = sizeof ws_near; mc.pCode = ws_near; if (vkCreateShaderModule(vkd, &mc, 0, &zf)) return 0;
    VkPipelineShaderStageCreateInfo st[2] = { { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO }, { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO } };
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st[0].module = vs; st[0].pName = "main"; st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = fs; st[1].pName = "main";
    VkPipelineVertexInputStateCreateInfo vi = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO }; ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkViewport vp = { 0, 0, (float)ws_w, (float)ws_h, 0, 1 }; VkRect2D sr = { { 0, 0 }, { ws_w, ws_h } };
    VkPipelineViewportStateCreateInfo vps = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO }; vps.viewportCount = vps.scissorCount = 1; vps.pViewports = &vp; vps.pScissors = &sr;
    VkPipelineRasterizationStateCreateInfo rs = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO }; rs.lineWidth = 1;
    VkPipelineMultisampleStateCreateInfo ms = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO }; ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo dss = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO }; dss.depthTestEnable = dss.depthWriteEnable = 1; dss.depthCompareOp = VK_COMPARE_OP_ALWAYS;
    VkPipelineColorBlendAttachmentState ba; memset(&ba, 0, sizeof ba); ba.colorWriteMask = 15;
    VkPipelineColorBlendStateCreateInfo cbs_ = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO }; cbs_.attachmentCount = 1; cbs_.pAttachments = &ba;
    VkGraphicsPipelineCreateInfo gp = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO }; gp.stageCount = 2; gp.pStages = st; gp.pVertexInputState = &vi; gp.pInputAssemblyState = &ia;
    gp.pViewportState = &vps; gp.pRasterizationState = &rs; gp.pMultisampleState = &ms; gp.pDepthStencilState = &dss; gp.pColorBlendState = &cbs_; gp.layout = ws_pl; gp.renderPass = ws_rp;
    if (vkCreateGraphicsPipelines(vkd, 0, 1, &gp, 0, &ws_pipe)) return 0;
    st[1].module = zf; gp.renderPass = ws_rp1; return vkCreateGraphicsPipelines(vkd, 0, 1, &gp, 0, &ws_zpipe) == VK_SUCCESS;
}
static VkFramebuffer ws_frame(VkImage m, VkImage d) {
    for (unsigned i = 0; i < ws_nfb; i++) if (ws_fb[i].m == m && ws_fb[i].d == d) return ws_fb[i].fb;
    if (ws_nfb == 32) return 0;
    VKF(vkCreateImageView); VKF(vkCreateFramebuffer); VkImageView v[2];
    for (int i = 0; i < (d ? 2 : 1); i++) { VkImageViewCreateInfo vc = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO }; vc.image = i ? d : m; vc.viewType = VK_IMAGE_VIEW_TYPE_2D; vc.format = i ? (VkFormat)ws_df : VK_FORMAT_R16G16B16A16_SFLOAT;
        vc.subresourceRange.aspectMask = !i ? VK_IMAGE_ASPECT_COLOR_BIT : VK_IMAGE_ASPECT_DEPTH_BIT | (ws_df == VK_FORMAT_D24_UNORM_S8_UINT ? VK_IMAGE_ASPECT_STENCIL_BIT : 0); vc.subresourceRange.levelCount = vc.subresourceRange.layerCount = 1; if (vkCreateImageView(vkd, &vc, 0, &v[i])) return 0; }
    VkFramebufferCreateInfo fc = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO }; fc.renderPass = d ? ws_rp : ws_rp1; fc.attachmentCount = d ? 2 : 1; fc.pAttachments = v; fc.width = ws_w; fc.height = ws_h; fc.layers = 1;
    if (vkCreateFramebuffer(vkd, &fc, 0, &ws_fb[ws_nfb].fb)) return 0;
    ws_fb[ws_nfb].m = m; ws_fb[ws_nfb].d = d; return ws_fb[ws_nfb++].fb;
}
/* the hands (and what they hold) move with the controllers, not with the world: hand -> eye, this frame and the last */
static void m_mul(float o[3][4], const float a[3][4], const float b[3][4]);
static VrbPose cur_aim[2]; static float frame_head[3][4];
#define WS_UNITS 43.2f                                   /* the mod's game units per metre */
static void ws_inv(float o[3][4], const float m[3][4]) {
    for (int i = 0; i < 3; i++) { for (int j = 0; j < 3; j++) o[i][j] = m[j][i]; o[i][3] = -(m[0][i] * m[0][3] + m[1][i] * m[1][3] + m[2][i] * m[2][3]); }
}
static void m_pow(float o[3][4], const float m[3][4], float k) {   /* a small movement, k times */
    float c = (m[0][0] + m[1][1] + m[2][2] - 1) * 0.5f, a = acosf(c > 1 ? 1 : c < -1 ? -1 : c);
    memset(o, 0, 48); o[0][0] = o[1][1] = o[2][2] = 1;
    for (int i = 0; i < 3; i++) o[i][3] = m[i][3] * k;
    if (a < 1e-3f) return;
    float s = 0.5f / sinf(a), x = (m[2][1] - m[1][2]) * s, y = (m[0][2] - m[2][0]) * s, z = (m[1][0] - m[0][1]) * s, C = cosf(a * k), S = sinf(a * k), t = 1 - C;
    o[0][0] = t * x * x + C; o[0][1] = t * x * y - S * z; o[0][2] = t * x * z + S * y;
    o[1][0] = t * x * y + S * z; o[1][1] = t * y * y + C; o[1][2] = t * y * z - S * x;
    o[2][0] = t * x * z - S * y; o[2][1] = t * y * z + S * x; o[2][2] = t * z * z + C;
}
/* The steady loop's map: turning the head is left to the headset, which does it exactly, so it is taken out here. What
 * stays is the stick's turning and walking, leaning and the hands. A fast turn is cut to a small step (ws_part of the
 * frame's movement), because moving on in a straight line from a big step bends the picture at the edges. */
static float ws_part = 1, ws_turn; static float ws_hold_head[3][4];
static void ws_art(float r[3][4], const float now[3][4], const float was[3][4], float part) {
    float q[3][4], a[3][4], b[3][4]; memset(q, 0, sizeof q);
    for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) q[i][j] = now[0][i] * was[0][j] + now[1][i] * was[1][j] + now[2][i] * was[2][j];
    memcpy(a, r, sizeof a); m_mul(b, q, a); m_pow(r, b, part);
}
static float ws_angle(const float m[3][4]) { float c = (m[0][0] + m[1][1] + m[2][2] - 1) * 0.5f; return acosf(c > 1 ? 1 : c < -1 ? -1 : c) * 57.29578f; }
/* Source angles (pitch, yaw, roll) -> rows right, up, back */
static void ws_axes(const float a[3], float r[3][3]) {
    const float k = 0.01745329252f; float sp = sinf(a[0] * k), cp = cosf(a[0] * k), sy = sinf(a[1] * k), cy = cosf(a[1] * k), sr = sinf(a[2] * k), cr = cosf(a[2] * k);
    r[0][0] = -sr * sp * cy + cr * sy; r[0][1] = -sr * sp * sy - cr * cy; r[0][2] = -sr * cp;
    r[1][0] = cr * sp * cy + sr * sy; r[1][1] = cr * sp * sy - sr * cy; r[1][2] = cr * cp;
    r[2][0] = -cp * cy; r[2][1] = -cp * sy; r[2][2] = sp;
}
/* L4D2_WARP_DUMP="<eye submits> ...": from each of these counts on, three frames in a row go to warp_<n>.bin (left eye + its movement map),
 * so a PC script can check that the map moves one frame onto the next (tools/warpcheck.py) */
static const char *ws_dump(void) { static const char *e; static int init; if (!init) { init = 1; e = getenv("L4D2_WARP_DUMP"); } return e; }
static VkBuffer ws_db; static uint8_t *ws_dm; static int ws_dn; static uint32_t ws_dw, ws_dh;
static int ws_dump_now(void) {
    extern volatile unsigned long long g_vr_submits; static int left, next; const char *s = ws_dump(); if (!s) return 0;
    if (left) return left--;
    int i = 0; for (unsigned long at; sscanf(s, "%lu", &at) == 1; i++) { if (i == next && g_vr_submits >= at) { next++; left = 2; return 3; } while (*s && *s != ' ') s++; while (*s == ' ') s++; if (!*s) break; }
    return 0;
}
static void ws_dump_cmd(VkCommandBuffer cb, VkImage eye, VkImage mv) {
    if (!ws_db) {
        VkBufferCreateInfo bc = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO }; bc.size = (VkDeviceSize)eye_w * eye_h * 4 + (VkDeviceSize)ws_w * ws_h * 8; bc.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        if (pvkCreateBuffer(vkd, &bc, 0, &ws_db)) { ws_db = 0; return; }
        VkMemoryRequirements mr; pvkGetBufferMemoryRequirements(vkd, ws_db, &mr); VkPhysicalDeviceMemoryProperties mp; pvkGetPhysicalDeviceMemoryProperties(vkpd, &mp);
        uint32_t type = 0, want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT; for (uint32_t i = 0; i < mp.memoryTypeCount; i++) if ((mr.memoryTypeBits >> i & 1) && (mp.memoryTypes[i].propertyFlags & want) == want) { type = i; break; }
        VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, 0, mr.size, type }; VkDeviceMemory m; void *p = 0;
        if (pvkAllocateMemory(vkd, &ai, 0, &m) || pvkBindBufferMemory(vkd, ws_db, m, 0) || pvkMapMemory(vkd, m, 0, bc.size, 0, &p)) { ws_db = 0; return; }
        ws_dm = p; ws_dw = eye_w; ws_dh = eye_h;
    }
    VkBufferImageCopy g; memset(&g, 0, sizeof g); g.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; g.imageSubresource.layerCount = 1; g.imageExtent.width = ws_dw; g.imageExtent.height = ws_dh; g.imageExtent.depth = 1;
    CQ(vkCmdCopyImageToBuffer)(cb, eye, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, ws_db, 1, &g);
    ws_barrier(cb, mv, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    g.bufferOffset = (VkDeviceSize)ws_dw * ws_dh * 4; g.imageExtent.width = ws_w; g.imageExtent.height = ws_h; CQ(vkCmdCopyImageToBuffer)(cb, mv, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, ws_db, 1, &g);
    ws_barrier(cb, mv, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
}
static void ws_dump_save(const WsCam *c, const WsCam *o) {
    if (!ws_db || !g_app) return;
    CQ(vkQueueWaitIdle)(vkq);
    char p[400]; snprintf(p, sizeof p, "%s/warp_%d.bin", g_app->activity->externalDataPath, ws_dn++); FILE *f = fopen(p, "wb"); if (!f) return;
    uint32_t h[4] = { ws_dw, ws_dh, ws_w, ws_h }; fwrite(h, 4, 4, f); fwrite(ws_b[0], 4, 4, f); fwrite(c, 4, 10, f); fwrite(o, 4, 10, f);
    fwrite(ws_dm, 1, (size_t)ws_dw * ws_dh * 4 + (size_t)ws_w * ws_h * 8, f); fclose(f); host_log("xr: in-between: saved %s", p);
}
/* fills both maps of both eyes; 0 = this frame goes without */
static VkImage st_map(int e);                            /* vr_steady.inl */
static int ws_calm;                                     /* nothing moved enough to see: no map, the picture is simply shown again */
static float ws_small(const float r[3][4], float reach) { return ws_angle(r) / 57.29578f + sqrtf(r[0][3] * r[0][3] + r[1][3] * r[1][3] + r[2][3] * r[2][3]) / reach; }
static int ws_fill(void) {
    static float hold[2][2][3][4]; static int hok[2][2]; ws_calm = 0;
    static int gun = -1; if (gun < 0) { const char *g = getenv("L4D2_GUN_HAND"); gun = g ? atoi(g) : 1; }
    static int ws_hands = -1; static float ws_reach = 14; if (ws_hands < 0) { const char *s = getenv("L4D2_WARP_HANDS"); ws_hands = !s || atof(s) > 0; if (s && atof(s) > 1) ws_reach = (float)atof(s); }
    if (ws_mode != 4 || !ws_df) return 0;                /* modes 1-3 (the headset's own synthesis) no longer get maps: they were worse */
    pthread_mutex_lock(&ws_mx); WsCam now[2]; memcpy(now, ws_cam, sizeof now); unsigned nc = ws_ncam; ws_ncam = 0; int fresh = ws_src[0].fresh && ws_src[1].fresh; ws_src[0].fresh = ws_src[1].fresh = 0;
    int pf[2] = { ws_src[0].pfresh, ws_src[1].pfresh }; unsigned pn = ws_pre_n; ws_pre_n = 0; ws_src[0].pfresh = ws_src[1].pfresh = 0; pthread_mutex_unlock(&ws_mx);
    { static unsigned fr, ok; static double t; fr++; ok += nc == 2 && fresh; double n = vrb_seconds(); if (n - t > 10) { if (t) host_log("xr: in-between: %u of %u frames have maps (cameras %u, depth %d, %u depth copies before hands)", ok, fr, nc, fresh, pn); t = n; fr = ok = 0; } }
    if (nc != 2 || !fresh) { ws_have_old = 0; return 0; }
    WsCam was[2]; memcpy(was, ws_old, sizeof was); int had = ws_have_old; memcpy(ws_old, now, sizeof now); ws_have_old = 1;
    float head_was[3][4]; memcpy(head_was, ws_hold_head, sizeof head_was); memcpy(ws_hold_head, frame_head, sizeof head_was);
    if (!had) return 0;
    float jump = fabsf(now[0].o[0] - was[0].o[0]) + fabsf(now[0].o[1] - was[0].o[1]) + fabsf(now[0].o[2] - was[0].o[2]), turn = fabsf(remainderf(now[0].a[1] - was[0].a[1], 360));
    if (jump > 120 || turn > 25 || now[0].fov != was[0].fov) return 0;   /* teleport, snap turn, cut */
    if (!ws_own(0) || !ws_own(1)) return 0;
    static int made; if (!made) { made = ws_init() ? 1 : 2; host_log("xr: in-between pictures %s", made == 1 ? "ready" : "failed"); if (made == 2 && ws_mode != 4) ws_mode = 0; }
    if (made != 1) return 0;
    VkImage mv[2], dp[2];
    if (ws_mode == 4) for (int e = 0; e < 2; e++) { mv[e] = st_map(e); dp[e] = 0; }
    else {
    for (int e = 0; e < 2; e++) if (!ws_slot(&ws_mv[e], VK_FORMAT_R16G16B16A16_SFLOAT, XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT) || !ws_slot(&ws_dp[e], ws_df, XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) { ws_mode = 0; return 0; }
    for (int e = 0; e < 2; e++) { mv[e] = slot_acquire(&ws_mv[e]); dp[e] = slot_acquire(&ws_dp[e]); if (!mv[e] || !dp[e]) return 0; }
    }
    static PFN_vkCmdBeginRenderPass bp; static PFN_vkCmdEndRenderPass ep; static PFN_vkCmdBindPipeline bi; static PFN_vkCmdBindDescriptorSets bs; static PFN_vkCmdPushConstants pc; static PFN_vkCmdDraw dr;
    if (!dr) { bp = CQ(vkCmdBeginRenderPass); ep = CQ(vkCmdEndRenderPass); bi = CQ(vkCmdBindPipeline); bs = CQ(vkCmdBindDescriptorSets); pc = CQ(vkCmdPushConstants); dr = CQ(vkCmdDraw); }
    VkFramebuffer fb[2]; for (int e = 0; e < 2; e++) if (!(fb[e] = ws_frame(mv[e], dp[e]))) { if (ws_mode != 4) ws_mode = 0; return 0; }
    if (ws_mode == 4 && !ws_dump()) {
        float most = 0, r[3][4], c[3][3], o[3][3], d[3], nh[2][2][3][4]; int same = 1;
        for (int e = 0; e < 2; e++) {
            ws_axes(now[e].a, c); ws_axes(was[e].a, o); for (int i = 0; i < 3; i++) d[i] = now[e].o[i] - was[e].o[i];
            for (int i = 0; i < 3; i++) { for (int j = 0; j < 3; j++) r[i][j] = o[i][0] * c[j][0] + o[i][1] * c[j][1] + o[i][2] * c[j][2]; r[i][3] = o[i][0] * d[0] + o[i][1] * d[1] + o[i][2] * d[2]; }
            ws_art(r, frame_head, head_was, 1); if (!e) { ws_turn = ws_angle(r); ws_part = 1; } most = fmaxf(most, ws_small(r, 40));
            for (int h = 0; h < 2; h++) {
                float eh[3][4], eye[3][4], ie[3][4], in[3][4], g[3][4]; if (hok[e][h] != !!cur_aim[h].valid) same = 0; if (!cur_aim[h].valid) continue;
                vrb_eye_to_head(e, eh); m_mul(eye, frame_head, eh); ws_inv(ie, eye); m_mul(nh[e][h], ie, cur_aim[h].m); if (!hok[e][h]) continue;
                ws_inv(in, nh[e][h]); m_mul(g, hold[e][h], in); for (int i = 0; i < 3; i++) g[i][3] *= WS_UNITS; ws_art(g, frame_head, head_was, 1); { const char *s = getenv("L4D2_HANDS_MOVE"); if (s && atoi(s)) most = fmaxf(most, ws_small(g, 15)); }
            }
        }
        if (same && most < 0.0012f) { for (int e = 0; e < 2; e++) for (int h = 0; h < 2; h++) if (hok[e][h]) memcpy(hold[e][h], nh[e][h], sizeof hold[e][h]); ws_calm = 1; return 1; }
    }
    VkCommandBuffer cb = cb_begin();
    VkImageAspectFlags da = VK_IMAGE_ASPECT_DEPTH_BIT | (ws_df == VK_FORMAT_D24_UNORM_S8_UINT ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
    for (int e = 0; e < 2; e++) {
        struct { float r[3][4], tz[4], crop[4], hp[4], hd[4]; } p; memset(&p, 0, sizeof p); float c[3][3], o[3][3], d[3];
        ws_axes(now[e].a, c); ws_axes(was[e].a, o); for (int i = 0; i < 3; i++) d[i] = now[e].o[i] - was[e].o[i];
        for (int i = 0; i < 3; i++) { for (int j = 0; j < 3; j++) p.r[i][j] = o[i][0] * c[j][0] + o[i][1] * c[j][1] + o[i][2] * c[j][2]; p.r[i][3] = o[i][0] * d[0] + o[i][1] * d[1] + o[i][2] * d[2]; }
        if (ws_mode == 4) {
            float whole[3][4]; memcpy(whole, p.r, sizeof whole); ws_art(whole, frame_head, head_was, 1);
            if (!e) { ws_turn = ws_angle(whole); ws_part = ws_turn > 4 ? 4 / ws_turn : 1; }
            ws_art(p.r, frame_head, head_was, ws_part);
        }
        p.tz[0] = tanf(now[e].fov * 0.5f * 0.01745329252f); p.tz[1] = p.tz[0] / now[e].as; p.tz[2] = now[e].n; p.tz[3] = now[e].f;
        const float *b = ws_b[e]; p.crop[0] = fminf(b[0], b[2]); p.crop[1] = fminf(b[1], b[3]); p.crop[2] = fabsf(b[2] - b[0]); p.crop[3] = fabsf(b[3] - b[1]);
        { static int said; if (said++ < 2) host_log("xr: in-between: eye %d tan %.3f %.3f near %.2f far %.0f part %.3f %.3f %.3f %.3f", e, p.tz[0], p.tz[1], p.tz[2], p.tz[3], p.crop[0], p.crop[1], p.crop[2], p.crop[3]); }
        ws_copy_depth(cb, e, ws_src[e].img); if (!pf[e]) ws_copy_depth(cb, e, ws_src[e].pimg);   /* no hands' pass seen: nothing counts as a hand */
        VkFramebuffer zfb = ws_frame(ws_src[e].zi, 0); VkRenderPassBeginInfo zb = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO }; zb.renderPass = ws_rp1; zb.framebuffer = zfb; zb.renderArea.extent.width = ws_w; zb.renderArea.extent.height = ws_h;
        ws_barrier(cb, ws_src[e].zi, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        bp(cb, &zb, VK_SUBPASS_CONTENTS_INLINE); bi(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, ws_zpipe); bs(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, ws_pl, 0, 1, &ws_src[e].ds, 0, 0);
        pc(cb, ws_pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 112, &p); dr(cb, 3, 1, 0, 0); ep(cb);
        ws_barrier(cb, ws_src[e].zi, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        ws_barrier(cb, mv[e], VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL); if (dp[e]) ws_barrier(cb, dp[e], da, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        VkRenderPassBeginInfo rb = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO }; rb.renderPass = ws_rp; rb.framebuffer = fb[e]; rb.renderArea.extent.width = ws_w; rb.renderArea.extent.height = ws_h;
        bp(cb, &rb, VK_SUBPASS_CONTENTS_INLINE); bi(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, ws_pipe); bs(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, ws_pl, 0, 1, &ws_src[e].zs, 0, 0);
        pc(cb, ws_pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 112, &p); dr(cb, 3, 1, 0, 0);
        for (int h = 0; h < 2; h++) {                    /* over it: what is near each hand */
            float eh[3][4], eye[3][4], ie[3][4], n[3][4], in[3][4], g[3][4]; int was_ok = hok[e][h] && had;
            if (!(hok[e][h] = cur_aim[h].valid)) continue;
            vrb_eye_to_head(e, eh); m_mul(eye, frame_head, eh); ws_inv(ie, eye); m_mul(n, ie, cur_aim[h].m);
            ws_inv(in, n); m_mul(g, hold[e][h], in); memcpy(hold[e][h], n, sizeof n);
            if (!was_ok || !ws_hands) continue;
            for (int i = 0; i < 3; i++) { for (int j = 0; j < 3; j++) p.r[i][j] = g[i][j]; p.r[i][3] = g[i][3] * WS_UNITS; p.hp[i] = n[i][3] * WS_UNITS; p.hd[i] = -n[i][2]; }
            if (ws_mode == 4) ws_art(p.r, frame_head, head_was, ws_part);
            /* Hands and gun are not moved on between the game's pictures (L4D2_HANDS_MOVE=1 does): at 10-17 real pictures a second a
             * swung hand goes so far that the guess left blocky edges and smears behind it (2026-12-17). They stay whole and step at the game's rate. */
            { static int mvh = -1; if (mvh < 0) { const char *s = getenv("L4D2_HANDS_MOVE"); mvh = s && atoi(s); }
              if (!mvh) { memset(p.r, 0, sizeof p.r); p.r[0][0] = p.r[1][1] = p.r[2][2] = 1; } }
            p.hp[3] = ws_reach; p.hd[3] = h == gun ? 40 : 14;   /* which of the two hands a hand or gun pixel belongs to */
            if (ws_dump()) { static int said; if (said++ < 4 || said % 400 < 4) host_log("xr: in-between: eye %d hand %d at %.1f %.1f %.1f points %.2f %.2f %.2f", e, h, p.hp[0], p.hp[1], p.hp[2], p.hd[0], p.hd[1], p.hd[2]); }
            pc(cb, ws_pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 112, &p); dr(cb, 3, 1, 0, 0);
        }
        ep(cb);
    }
    int du = ws_dump_now(); if (du) ws_dump_cmd(cb, ws_eye[0], mv[0]);
    if (ws_mode == 4) for (int e = 0; e < 2; e++) ws_barrier(cb, mv[e], VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    cb_submit(cb); if (du) ws_dump_save(&now[0], &was[0]);
    return 1;
}
/* ---- SpaceWarp (picture.txt "spacewarp" = L4D2_WARP=1, steady 36 fps shown as 72)
 *. The headset (XR_FB_space_warp) makes every second picture itself from the last real one, its depth and
 * a motion map. Meta's rules: the motion map holds only what moved in the world (not the head); head movement is the
 * headset's job. The world stands still, so the map is zero and only the depth matters; the game's own depth of the same
 * pair is copied when the pair arrives (lat_submit), before the next frame can clear it. ---- */
/* Depth of each eye (2026-12-19, second try). The mod draws each eye into its own picture but both may share one depth
 * picture, and it hands the headset copies: so the eyes are told apart by order. vk13emu.c calls vrb_ws_eyestart at the
 * first pass of each eye; when the right eye starts, the depth there is the left eye's finished one and is copied in the
 * game's own commands. The right eye's depth is still in place when the pair arrives (sw_fill). sw_di = the depth of the
 * newest eye-sized pass. */
void vrb_ws_eyestart(VkCommandBuffer cb) {
    if (ws_mode != 1 || !pvkCmdCopyImage || !pvkCmdPipelineBarrier) return;
    pthread_mutex_lock(&ws_mx); int n = sw_started_eyes++, go = n == 1 && sw_di;
    if (go) { ws_dep[0].img = sw_di; ws_dep[0].f = sw_dfmt; ws_dep[0].w = sw_dw2; ws_dep[0].h = sw_dh2; ws_dep[0].l = sw_dlay; }
    pthread_mutex_unlock(&ws_mx);
    if (!go || !ws_own(0)) return;
    ws_copy_depth(cb, 0, ws_src[0].img);
    pthread_mutex_lock(&ws_mx); ws_src[0].fresh = 1; pthread_mutex_unlock(&ws_mx);
}
static int sw_ok; static volatile unsigned sw_pairs; static unsigned sw_n, sw_miss, sw_nocam, sw_nodep, sw_noown;
static void sw_fill(void) {   /* under xmx, right after a pair was copied */
    sw_ok = 0;
    if (ws_mode != 1 || !ws_df) return;
    static WsCam cam[2]; static int have;
    pthread_mutex_lock(&ws_mx); if (ws_ncam >= 2) { memcpy(cam, ws_cam, sizeof cam); have = 1; } ws_ncam = 0;
    int fresh = ws_src[0].fresh && sw_di; ws_src[0].fresh = ws_src[1].fresh = 0; sw_started_eyes = 0;
    if (sw_di) { ws_dep[1].img = sw_di; ws_dep[1].f = sw_dfmt; ws_dep[1].w = sw_dw2; ws_dep[1].h = sw_dh2; ws_dep[1].l = sw_dlay; }   /* the right eye: its depth is still there */
    pthread_mutex_unlock(&ws_mx);
    if (!have || !fresh) { sw_miss++; if (!have) sw_nocam++; if (!fresh) sw_nodep++; return; }
    memcpy(ws_old, cam, sizeof cam);                       /* near and far for xrEndFrame */
    if (!ws_own(0) || !ws_own(1)) { sw_miss++; sw_noown++; return; }
    static int made; if (!made) { made = ws_init() ? 1 : 2; host_log("xr: spacewarp maps %s (%ux%u, depth format %d)", made == 1 ? "ready" : "failed", ws_w, ws_h, (int)ws_df); }
    if (made != 1) return;
    VkImage mv[2], dp[2];
    for (int e = 0; e < 2; e++) if (!ws_slot(&ws_mv[e], VK_FORMAT_R16G16B16A16_SFLOAT, XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT) || !ws_slot(&ws_dp[e], ws_df, XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) { ws_mode = 0; host_log("xr: spacewarp off (no swapchains)"); return; }
    acq_unlock = 1; for (int e = 0; e < 2; e++) { mv[e] = slot_acquire(&ws_mv[e]); dp[e] = slot_acquire(&ws_dp[e]); } acq_unlock = 0;
    if (!mv[0] || !mv[1] || !dp[0] || !dp[1]) { for (int e = 0; e < 2; e++) { slot_release(&ws_mv[e]); slot_release(&ws_dp[e]); } sw_miss++; return; }
    static PFN_vkCmdBeginRenderPass bp; static PFN_vkCmdEndRenderPass ep; static PFN_vkCmdBindPipeline bi; static PFN_vkCmdBindDescriptorSets bs; static PFN_vkCmdPushConstants pc; static PFN_vkCmdDraw dr;
    if (!dr) { bp = CQ(vkCmdBeginRenderPass); ep = CQ(vkCmdEndRenderPass); bi = CQ(vkCmdBindPipeline); bs = CQ(vkCmdBindDescriptorSets); pc = CQ(vkCmdPushConstants); dr = CQ(vkCmdDraw); }
    VkFramebuffer fb[2]; for (int e = 0; e < 2; e++) if (!(fb[e] = ws_frame(mv[e], dp[e]))) { for (int k = 0; k < 2; k++) { slot_release(&ws_mv[k]); slot_release(&ws_dp[k]); } return; }
    VkCommandBuffer cb = cb_begin();
    VkImageAspectFlags da = VK_IMAGE_ASPECT_DEPTH_BIT | (ws_df == VK_FORMAT_D24_UNORM_S8_UINT ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
    for (int e = 0; e < 2; e++) {
        struct { float r[3][4], tz[4], crop[4], hp[4], hd[4]; } p; memset(&p, 0, sizeof p);
        p.r[0][0] = p.r[1][1] = p.r[2][2] = 1;              /* no movement: the world stands still */
        p.tz[0] = tanf(cam[e].fov * 0.5f * 0.01745329252f); p.tz[1] = p.tz[0] / cam[e].as; p.tz[2] = cam[e].n; p.tz[3] = cam[e].f;
        const float *b = ws_b[e]; p.crop[0] = fminf(b[0], b[2]); p.crop[1] = fminf(b[1], b[3]); p.crop[2] = fabsf(b[2] - b[0]); p.crop[3] = fabsf(b[3] - b[1]);
        if (e == 1) ws_copy_depth(cb, 1, ws_src[1].img);     /* the left eye was copied in the game's own commands (vrb_ws_eyestart) */
        { static int pre[2]; if (!pre[e]) { pre[e] = 1; VkImageAspectFlags as = VK_IMAGE_ASPECT_DEPTH_BIT | (ws_dep[e].f == VK_FORMAT_D24_UNORM_S8_UINT || ws_dep[e].f == VK_FORMAT_D32_SFLOAT_S8_UINT ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
            ws_barrier(cb, ws_src[e].pimg, as, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL); } }   /* read by wsz.frag, only used for hands (not here) */
        VkFramebuffer zfb = ws_frame(ws_src[e].zi, 0); VkRenderPassBeginInfo zb = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO }; zb.renderPass = ws_rp1; zb.framebuffer = zfb; zb.renderArea.extent.width = ws_w; zb.renderArea.extent.height = ws_h;
        ws_barrier(cb, ws_src[e].zi, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        bp(cb, &zb, VK_SUBPASS_CONTENTS_INLINE); bi(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, ws_zpipe); bs(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, ws_pl, 0, 1, &ws_src[e].ds, 0, 0);
        pc(cb, ws_pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 112, &p); dr(cb, 3, 1, 0, 0); ep(cb);
        ws_barrier(cb, ws_src[e].zi, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        ws_barrier(cb, mv[e], VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL); ws_barrier(cb, dp[e], da, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        VkRenderPassBeginInfo rb = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO }; rb.renderPass = ws_rp; rb.framebuffer = fb[e]; rb.renderArea.extent.width = ws_w; rb.renderArea.extent.height = ws_h;
        bp(cb, &rb, VK_SUBPASS_CONTENTS_INLINE); bi(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, ws_pipe); bs(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, ws_pl, 0, 1, &ws_src[e].zs, 0, 0);
        pc(cb, ws_pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 112, &p); dr(cb, 3, 1, 0, 0); ep(cb);
    }
    cb_submit(cb);
    for (int e = 0; e < 2; e++) { slot_release(&ws_mv[e]); slot_release(&ws_dp[e]); }
    sw_ok = 1; sw_n++;
}
/* ---- loading screen: from the session's start until the game's first frame (it took ~26 s
 * of black on the headset) the logo floats in front of the player ---- */
#include <android/asset_manager.h>
static Slot splash; static int splash_state;            /* 0 not tried, 1 ready, 2 none */
static float splash_aspect = 2.4f;
static const char *splash_name = "splash.rgba";
static void splash_load(void) {
    splash_state = 2;
    if (!g_app || !g_app->activity->assetManager || !pvkCreateBuffer) return;
    AAsset *a = AAssetManager_open(g_app->activity->assetManager, splash_name, AASSET_MODE_BUFFER);
    if (!a) return;
    const uint8_t *d = AAsset_getBuffer(a); off_t len = AAsset_getLength(a);
    uint32_t w = 0, h = 0; if (d && len > 8) { memcpy(&w, d, 4); memcpy(&h, d + 4, 4); }
    if (!w || !h || (off_t)(8 + (uint64_t)w * h * 4) > len || !slot_size(&splash, w, h)) { AAsset_close(a); return; }
    VkDeviceSize sz = (VkDeviceSize)w * h * 4;
    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO }; bci.size = sz; bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    VkBuffer buf; if (pvkCreateBuffer(vkd, &bci, 0, &buf) != VK_SUCCESS) { AAsset_close(a); return; }
    VkMemoryRequirements mr; pvkGetBufferMemoryRequirements(vkd, buf, &mr);
    VkPhysicalDeviceMemoryProperties mp; pvkGetPhysicalDeviceMemoryProperties(vkpd, &mp);
    uint32_t type = 0xffffffffu, want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) if ((mr.memoryTypeBits >> i & 1) && (mp.memoryTypes[i].propertyFlags & want) == want) { type = i; break; }
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, 0, mr.size, type };
    VkDeviceMemory mem; void *p = 0;
    if (type == 0xffffffffu || pvkAllocateMemory(vkd, &ai, 0, &mem) != VK_SUCCESS) { AAsset_close(a); return; }
    pvkBindBufferMemory(vkd, buf, mem, 0);
    if (pvkMapMemory(vkd, mem, 0, sz, 0, &p) != VK_SUCCESS) { AAsset_close(a); return; }
    memcpy(p, d + 8, (size_t)sz); AAsset_close(a);
    VkImage dst = slot_acquire(&splash); if (!dst) return;
    VkCommandBuffer cb = cb_begin();
    barrier(cb, dst, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
    VkBufferImageCopy rg = { 0 }; rg.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; rg.imageSubresource.layerCount = 1;
    rg.imageExtent.width = w; rg.imageExtent.height = h; rg.imageExtent.depth = 1;
    pvkCmdCopyBufferToImage(cb, buf, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rg);
    barrier(cb, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT);
    cb_loading = 1; cb_submit(cb); cb_loading = 0;
    slot_release(&splash);                               /* a static swapchain: released once, shown every frame */
    splash_aspect = (float)w / (float)h; splash_state = 1;
    host_log("xr: loading screen %ux%u", w, h);
}
#define MAXQ 16
static Slot qslots[MAXQ];
static Slot beams[2];

/* ---------------------------------------------------------------- session */
static XrActionSet xas; static XrPath xp_hand[2]; static XrSpace xaim[2], xgrip[2];
static XrAction xa_a, xa_b, xa_menu, xa_trig, xa_sq, xa_stick, xa_stick_click, xa_trig_touch, xa_stick_touch,
                xa_a_touch, xa_b_touch, xa_aim, xa_grip_pose, xa_rest_touch, xa_haptic;
static XrPath xr_path(const char *s) { XrPath p = XR_NULL_PATH; pxrStringToPath(xi, s, &p); return p; }
static XrAction xr_action(XrActionType t, const char *name) {
    XrActionCreateInfo ac = { XR_TYPE_ACTION_CREATE_INFO };
    ac.actionType = t; strcpy(ac.actionName, name); strcpy(ac.localizedActionName, name);
    ac.countSubactionPaths = 2; ac.subactionPaths = xp_hand;
    XrAction a = XR_NULL_HANDLE; xr_ok(pxrCreateAction(xas, &ac, &a), name); return a;
}
static void actions_init(void) {
    XrActionSetCreateInfo sc = { XR_TYPE_ACTION_SET_CREATE_INFO };
    strcpy(sc.actionSetName, "game"); strcpy(sc.localizedActionSetName, "game");
    if (!xr_ok(pxrCreateActionSet(xi, &sc, &xas), "xrCreateActionSet")) { xas = XR_NULL_HANDLE; return; }
    xp_hand[0] = xr_path("/user/hand/left"); xp_hand[1] = xr_path("/user/hand/right");
    xa_a = xr_action(XR_ACTION_TYPE_BOOLEAN_INPUT, "face_lower"); xa_b = xr_action(XR_ACTION_TYPE_BOOLEAN_INPUT, "face_upper");
    xa_menu = xr_action(XR_ACTION_TYPE_BOOLEAN_INPUT, "menu");
    xa_trig = xr_action(XR_ACTION_TYPE_FLOAT_INPUT, "trigger"); xa_sq = xr_action(XR_ACTION_TYPE_FLOAT_INPUT, "grip");
    xa_stick = xr_action(XR_ACTION_TYPE_VECTOR2F_INPUT, "stick"); xa_stick_click = xr_action(XR_ACTION_TYPE_BOOLEAN_INPUT, "stick_click");
    xa_trig_touch = xr_action(XR_ACTION_TYPE_BOOLEAN_INPUT, "trigger_touch"); xa_stick_touch = xr_action(XR_ACTION_TYPE_BOOLEAN_INPUT, "stick_touch");
    xa_a_touch = xr_action(XR_ACTION_TYPE_BOOLEAN_INPUT, "face_lower_touch"); xa_b_touch = xr_action(XR_ACTION_TYPE_BOOLEAN_INPUT, "face_upper_touch");
    xa_aim = xr_action(XR_ACTION_TYPE_POSE_INPUT, "aim"); xa_grip_pose = xr_action(XR_ACTION_TYPE_POSE_INPUT, "grip_pose");
    xa_rest_touch = xr_action(XR_ACTION_TYPE_BOOLEAN_INPUT, "thumbrest_touch");
    xa_haptic = xr_action(XR_ACTION_TYPE_VIBRATION_OUTPUT, "haptic");
    XrActionSuggestedBinding b[] = {
        { xa_grip_pose, xr_path("/user/hand/left/input/grip/pose") }, { xa_grip_pose, xr_path("/user/hand/right/input/grip/pose") },
        { xa_aim, xr_path("/user/hand/left/input/aim/pose") }, { xa_aim, xr_path("/user/hand/right/input/aim/pose") },
        { xa_rest_touch, xr_path("/user/hand/left/input/thumbrest/touch") }, { xa_rest_touch, xr_path("/user/hand/right/input/thumbrest/touch") },
        { xa_haptic, xr_path("/user/hand/left/output/haptic") }, { xa_haptic, xr_path("/user/hand/right/output/haptic") },
        { xa_a, xr_path("/user/hand/left/input/x/click") }, { xa_a, xr_path("/user/hand/right/input/a/click") },
        { xa_b, xr_path("/user/hand/left/input/y/click") }, { xa_b, xr_path("/user/hand/right/input/b/click") },
        { xa_a_touch, xr_path("/user/hand/left/input/x/touch") }, { xa_a_touch, xr_path("/user/hand/right/input/a/touch") },
        { xa_b_touch, xr_path("/user/hand/left/input/y/touch") }, { xa_b_touch, xr_path("/user/hand/right/input/b/touch") },
        { xa_menu, xr_path("/user/hand/left/input/menu/click") },
        { xa_trig, xr_path("/user/hand/left/input/trigger/value") }, { xa_trig, xr_path("/user/hand/right/input/trigger/value") },
        { xa_trig_touch, xr_path("/user/hand/left/input/trigger/touch") }, { xa_trig_touch, xr_path("/user/hand/right/input/trigger/touch") },
        { xa_sq, xr_path("/user/hand/left/input/squeeze/value") }, { xa_sq, xr_path("/user/hand/right/input/squeeze/value") },
        { xa_stick, xr_path("/user/hand/left/input/thumbstick") }, { xa_stick, xr_path("/user/hand/right/input/thumbstick") },
        { xa_stick_click, xr_path("/user/hand/left/input/thumbstick/click") }, { xa_stick_click, xr_path("/user/hand/right/input/thumbstick/click") },
        { xa_stick_touch, xr_path("/user/hand/left/input/thumbstick/touch") }, { xa_stick_touch, xr_path("/user/hand/right/input/thumbstick/touch") },
    };
    XrInteractionProfileSuggestedBinding sb = { XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING };
    sb.interactionProfile = xr_path("/interaction_profiles/oculus/touch_controller");
    sb.suggestedBindings = b; sb.countSuggestedBindings = sizeof b / sizeof b[0];
    xr_ok(pxrSuggestInteractionProfileBindings(xi, &sb), "xrSuggestInteractionProfileBindings");
    XrSessionActionSetsAttachInfo at = { XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO }; at.countActionSets = 1; at.actionSets = &xas;
    xr_ok(pxrAttachSessionActionSets(xs, &at), "xrAttachSessionActionSets");
    for (int h = 0; h < 2; h++) {
        XrActionSpaceCreateInfo sp = { XR_TYPE_ACTION_SPACE_CREATE_INFO };
        sp.action = xa_aim; sp.subactionPath = xp_hand[h]; sp.poseInActionSpace.orientation.w = 1;
        if (XR_FAILED(pxrCreateActionSpace(xs, &sp, &xaim[h]))) xaim[h] = XR_NULL_HANDLE;
        sp.action = xa_grip_pose;
        if (XR_FAILED(pxrCreateActionSpace(xs, &sp, &xgrip[h]))) xgrip[h] = XR_NULL_HANDLE;
    }
}

/* vkthunk.c, after DXVK's vkCreateDevice: start the XR session on that device */
void vrb_vk_device(void *instance, void *physdev, void *device, uint32_t qfamily) {
    pthread_mutex_lock(&xmx);
    if (xs || !xr_instance()) { pthread_mutex_unlock(&xmx); return; }
    vki = instance; vkpd = physdev; vkd = device; vkqf = qfamily;
    if (!vk_load()) { host_log("xr: no Vulkan functions"); pthread_mutex_unlock(&xmx); return; }
    XrGraphicsRequirementsVulkanKHR req = { XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN_KHR };
    pxrGetVulkanGraphicsRequirementsKHR(xi, xsys, &req);
    VkPhysicalDevice want = 0; pxrGetVulkanGraphicsDeviceKHR(xi, xsys, vki, &want);
    if (want && want != vkpd) host_log("xr: the runtime wants physical device %p, DXVK uses %p", (void *)want, (void *)vkpd);
    XrGraphicsBindingVulkanKHR gb = { XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR };
    gb.instance = vki; gb.physicalDevice = vkpd; gb.device = vkd; gb.queueFamilyIndex = vkqf; gb.queueIndex = vrb_queue2 ? 1 : 0;
    XrSessionCreateInfo sci = { XR_TYPE_SESSION_CREATE_INFO }; sci.next = &gb; sci.systemId = xsys;
    if (!xr_ok(XRQ(pxrCreateSession(xi, &sci, &xs)), "xrCreateSession")) { xs = XR_NULL_HANDLE; pthread_mutex_unlock(&xmx); return; }
    XrReferenceSpaceType spaces[8]; uint32_t ns = 0; int stage = 0;
    pxrEnumerateReferenceSpaces(xs, 8, &ns, spaces);
    for (uint32_t i = 0; i < ns; i++) if (spaces[i] == XR_REFERENCE_SPACE_TYPE_STAGE) stage = 1;
    XrReferenceSpaceCreateInfo rs = { XR_TYPE_REFERENCE_SPACE_CREATE_INFO };
    rs.referenceSpaceType = stage ? XR_REFERENCE_SPACE_TYPE_STAGE : XR_REFERENCE_SPACE_TYPE_LOCAL;
    rs.poseInReferenceSpace.orientation.w = 1;
    if (!stage) rs.poseInReferenceSpace.position.y = -1.7f;
    pxrCreateReferenceSpace(xs, &rs, &xspace);
    XrReferenceSpaceCreateInfo vs = { XR_TYPE_REFERENCE_SPACE_CREATE_INFO };
    vs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW; vs.poseInReferenceSpace.orientation.w = 1;
    pxrCreateReferenceSpace(xs, &vs, &xview);
    actions_init();
    uint32_t nf = 0; pxrEnumerateSwapchainFormats(xs, 0, &nf, 0);
    int64_t *f = calloc(nf ? nf : 1, sizeof *f);
    pxrEnumerateSwapchainFormats(xs, nf, &nf, f);
    for (uint32_t i = 0; i < nf; i++) { if (f[i] == VK_FORMAT_R8G8B8A8_SRGB) sc_rgba = f[i]; if (f[i] == VK_FORMAT_B8G8R8A8_SRGB) sc_bgra_ok = 1; if (f[i] == VK_FORMAT_D16_UNORM || (f[i] == VK_FORMAT_D24_UNORM_S8_UINT && !ws_df)) ws_df = f[i]; }
    free(f);
    if (!sc_rgba) host_log("xr: no R8G8B8A8_SRGB swapchain format");
    host_log("xr: session on DXVK's device (%s space, queue family %u)", stage ? "stage" : "local", vkqf);
    pthread_mutex_unlock(&xmx);
    { pthread_t lt; pthread_create(&lt, 0, loading_screen, 0); pthread_detach(lt); }
}

static int had_session;   /* the headset has run a session: a pause from now on is sleep */
static int ending;        /* vrb_end_frame is at work: it lets go of xmx while it waits for panel images */
static void poll_events(void) {
    XrEventDataBuffer ev;
    for (;;) {
        ev.type = XR_TYPE_EVENT_DATA_BUFFER; ev.next = 0;
        if (pxrPollEvent(xi, &ev) != XR_SUCCESS) break;
        if (ev.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
            xstate = ((XrEventDataSessionStateChanged *)&ev)->state;
            host_log("xr: session state %d", (int)xstate);
            if (xstate == XR_SESSION_STATE_READY) {
                XrSessionBeginInfo bi = { XR_TYPE_SESSION_BEGIN_INFO }; bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                if (xr_ok(XRQ(pxrBeginSession(xs, &bi)), "xrBeginSession")) {
                    xrunning = 1;
                    PFN_xrRequestDisplayRefreshRateFB req = 0;
                    pxrGetInstanceProcAddr(xi, "xrRequestDisplayRefreshRateFB", (PFN_xrVoidFunction *)&req);
                    const char *e = getenv("L4D2_VR_HZ");
                    if (req && e) { if (XR_SUCCEEDED(req(xs, (float)atof(e)))) hz = (float)atof(e); }
                    PFN_xrPerfSettingsSetPerformanceLevelEXT perf = 0;
                    pxrGetInstanceProcAddr(xi, "xrPerfSettingsSetPerformanceLevelEXT", (PFN_xrVoidFunction *)&perf);
                    /* test: L4D2_CPUPERF=high asks "sustained high" for the CPU instead of boost */
                    const char *cp = getenv("L4D2_CPUPERF");
                    if (perf) { perf(xs, XR_PERF_SETTINGS_DOMAIN_CPU_EXT, cp && !strcmp(cp, "high") ? XR_PERF_SETTINGS_LEVEL_SUSTAINED_HIGH_EXT : XR_PERF_SETTINGS_LEVEL_BOOST_EXT);
                                host_log("xr: CPU performance level asked: %s", cp && !strcmp(cp, "high") ? "sustained high" : "boost");
                                /* GPU: not forced to the top clock any more; L4D2_GPUPERF=boost is the old request */
                                const char *gp = getenv("L4D2_GPUPERF");
                                perf(xs, XR_PERF_SETTINGS_DOMAIN_GPU_EXT, gp && !strcmp(gp, "boost") ? XR_PERF_SETTINGS_LEVEL_BOOST_EXT : XR_PERF_SETTINGS_LEVEL_SUSTAINED_HIGH_EXT); }
                    hints_apply();
                }
            } else if (xstate == XR_SESSION_STATE_STOPPING) {
                XRQ(pxrEndSession(xs)); xrunning = 0;
            } else if (xstate == XR_SESSION_STATE_EXITING || xstate == XR_SESSION_STATE_LOSS_PENDING) {
                host_log("xr: session ends: quitting"); _exit(0);
            }
        }
    }
}

/* ---------------------------------------------------------------- math */
static void q_to_m(XrQuaternionf q, XrVector3f p, float m[3][4]) {
    float x = q.x, y = q.y, z = q.z, w = q.w;
    m[0][0] = 1 - 2 * (y * y + z * z); m[0][1] = 2 * (x * y - z * w); m[0][2] = 2 * (x * z + y * w); m[0][3] = p.x;
    m[1][0] = 2 * (x * y + z * w); m[1][1] = 1 - 2 * (x * x + z * z); m[1][2] = 2 * (y * z - x * w); m[1][3] = p.y;
    m[2][0] = 2 * (x * z - y * w); m[2][1] = 2 * (y * z + x * w); m[2][2] = 1 - 2 * (x * x + y * y); m[2][3] = p.z;
}
static XrPosef m_to_pose(const float m[3][4]) {
    XrPosef p; float t = m[0][0] + m[1][1] + m[2][2], s;
    if (t > 0) { s = sqrtf(t + 1) * 2; p.orientation.w = 0.25f * s; p.orientation.x = (m[2][1] - m[1][2]) / s; p.orientation.y = (m[0][2] - m[2][0]) / s; p.orientation.z = (m[1][0] - m[0][1]) / s; }
    else if (m[0][0] > m[1][1] && m[0][0] > m[2][2]) { s = sqrtf(1 + m[0][0] - m[1][1] - m[2][2]) * 2; p.orientation.w = (m[2][1] - m[1][2]) / s; p.orientation.x = 0.25f * s; p.orientation.y = (m[0][1] + m[1][0]) / s; p.orientation.z = (m[0][2] + m[2][0]) / s; }
    else if (m[1][1] > m[2][2]) { s = sqrtf(1 + m[1][1] - m[0][0] - m[2][2]) * 2; p.orientation.w = (m[0][2] - m[2][0]) / s; p.orientation.x = (m[0][1] + m[1][0]) / s; p.orientation.y = 0.25f * s; p.orientation.z = (m[1][2] + m[2][1]) / s; }
    else { s = sqrtf(1 + m[2][2] - m[0][0] - m[1][1]) * 2; p.orientation.w = (m[1][0] - m[0][1]) / s; p.orientation.x = (m[0][2] + m[2][0]) / s; p.orientation.y = (m[1][2] + m[2][1]) / s; p.orientation.z = 0.25f * s; }
    float l = sqrtf(p.orientation.x * p.orientation.x + p.orientation.y * p.orientation.y + p.orientation.z * p.orientation.z + p.orientation.w * p.orientation.w);
    if (l > 0) { p.orientation.x /= l; p.orientation.y /= l; p.orientation.z /= l; p.orientation.w /= l; } else p.orientation.w = 1;
    p.position.x = m[0][3]; p.position.y = m[1][3]; p.position.z = m[2][3];
    return p;
}
static void m_mul(float o[3][4], const float a[3][4], const float b[3][4]) {
    float r[3][4];
    for (int i = 0; i < 3; i++) for (int j = 0; j < 4; j++)
        r[i][j] = a[i][0] * b[0][j] + a[i][1] * b[1][j] + a[i][2] * b[2][j] + (j == 3 ? a[i][3] : 0);
    memcpy(o, r, sizeof r);
}
static void still_pose(VrbPose *p, float x, float y, float z) {
    memset(p, 0, sizeof *p);
    p->m[0][0] = p->m[1][1] = p->m[2][2] = 1; p->m[0][3] = x; p->m[1][3] = y; p->m[2][3] = z; p->valid = 1;
}

/* ---------------------------------------------------------------- frame */
static XrTime frame_time; static int frame_begun;
static VrbPose cur[3], cur_aim[2]; static VrbPads cur_pads;
static float frame_head[3][4];            /* the head pose the game got for this frame */
static double t0;

double vrb_seconds(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec + ts.tv_nsec * 1e-9; }

static void locate(XrSpace s, XrTime t, VrbPose *out) {
    XrSpaceVelocity v = { XR_TYPE_SPACE_VELOCITY };
    XrSpaceLocation l = { XR_TYPE_SPACE_LOCATION, &v };
    if (!s || XR_FAILED(pxrLocateSpace(s, xspace, t, &l)) ||
        !(l.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)) { out->valid = 0; return; }
    q_to_m(l.pose.orientation, l.pose.position, out->m);
    memcpy(out->vel, &v.linearVelocity, 12); memcpy(out->angvel, &v.angularVelocity, 12);
    out->valid = 1;
}
/* OpenXR's grip pose -> SteamVR's raw device pose of the same controller, which is what the mod reads
 * and calibrates for (its fixed -45 degree aim pitch). SteamVR's own Quest 2 controller model
 * (rendermodels/oculus_quest2_controller_*.json) gives openxr_grip in the raw pose's space: origin
 * (+-0.007, -0.00183, 0.10195), 20.6 degrees about X; this multiplies by the inverse. Handing the
 * grip pose over as raw put hands and weapons 10 cm back and 20.6 degrees off. */
static void grip_to_raw(VrbPose *p, int h) {
    if (!p->valid) return;
    const float co = 0.936060f, si = 0.351842f, tx = h ? -0.007f : 0.007f, ty = -0.00182941f, tz = 0.1019482f;
    const float o[3] = { -tx, -(co * ty + si * tz), si * ty - co * tz };
    float d[3];
    for (int i = 0; i < 3; i++) {
        float *r = p->m[i], y = r[1], z = r[2];
        d[i] = r[0] * o[0] + y * o[1] + z * o[2];
        r[1] = y * co - z * si; r[2] = y * si + z * co; r[3] += d[i];
    }
    const float *w = p->angvel;
    p->vel[0] += w[1] * d[2] - w[2] * d[1]; p->vel[1] += w[2] * d[0] - w[0] * d[2]; p->vel[2] += w[0] * d[1] - w[1] * d[0];
}
/* once per hand: where the runtime's aim pose is in the raw pose (SteamVR: +-0.007 -0.0389 0.0095, pitch -39.4) */
static void raw_check(const VrbPose *r, const VrbPose *a, int h) {
    static int said[2]; if (said[h] || !r->valid || !a->valid) return;
    said[h] = 1; float p[3], f[3];
    for (int j = 0; j < 3; j++) { p[j] = f[j] = 0; for (int i = 0; i < 3; i++) { p[j] += r->m[i][j] * (a->m[i][3] - r->m[i][3]); f[j] -= r->m[i][j] * a->m[i][2]; } }
    host_log("xr: %s controller: aim in the SteamVR raw pose at %.4f %.4f %.4f, pitch %.1f (SteamVR: %.3f -0.0389 0.0095, -39.4)", h ? "right" : "left", p[0], p[1], p[2], asinf(f[1]) * 57.29578f, h ? -0.007f : 0.007f);
}
static int abool(XrAction a, int h) {
    XrActionStateGetInfo gi = { XR_TYPE_ACTION_STATE_GET_INFO }; gi.action = a; gi.subactionPath = xp_hand[h];
    XrActionStateBoolean s = { XR_TYPE_ACTION_STATE_BOOLEAN };
    return XR_SUCCEEDED(pxrGetActionStateBoolean(xs, &gi, &s)) && s.isActive && s.currentState;
}
static float afloat(XrAction a, int h) {
    XrActionStateGetInfo gi = { XR_TYPE_ACTION_STATE_GET_INFO }; gi.action = a; gi.subactionPath = xp_hand[h];
    XrActionStateFloat s = { XR_TYPE_ACTION_STATE_FLOAT };
    return XR_SUCCEEDED(pxrGetActionStateFloat(xs, &gi, &s)) && s.isActive ? s.currentState : 0.f;
}
/* L4D2_TEST_PADS="<eye submits>:<control>[:<submits held>] ...": presses controls by itself (tests without a
 * wearer). Controls: A B X Y, LT RT LG RG (trigger, grip), LS RS (stick click), LU LD LL LR RU RD RL RR (stick). */
static const char *test_pads(void) { static const char *e; static int init; if (!init) { init = 1; e = getenv("L4D2_TEST_PADS"); } return e; }
static void test_pads_apply(VrbPads *p) {
    extern volatile unsigned long long g_vr_submits; static int said; int n = 0;
    for (const char *s = test_pads(); s && *s; n++) {
        unsigned long at = 0, len = 24; char name[8] = "";
        int k = sscanf(s, "%lu:%7[A-Z]:%lu", &at, name, &len);
        while (*s && *s != ' ') s++;
        while (*s == ' ') s++;
        if (k < 2 || g_vr_submits < at || g_vr_submits >= at + len) continue;
        if (n >= said) { said = n + 1; host_log("test: %s at %llu", name, g_vr_submits); }
        int h = name[0] == 'R';
        if (!name[1]) p->btn |= name[0] == 'A' ? VRB_A : name[0] == 'B' ? VRB_B : name[0] == 'X' ? VRB_X : VRB_Y;
        else switch (name[1]) {
        case 'T': p->trigger[h] = 1; p->btn |= h ? VRB_RTRIGGER : VRB_LTRIGGER; break;
        case 'G': p->grip[h] = 1; p->btn |= h ? VRB_RGRIP : VRB_LGRIP; break;
        case 'S': p->btn |= h ? VRB_RSTICK : VRB_LSTICK; break;
        case 'U': p->stick[h][1] = 1; break;
        case 'D': p->stick[h][1] = -1; break;
        case 'L': p->stick[h][0] = -1; break;
        case 'R': p->stick[h][0] = 1; break;
        }
    }
}
static void read_input(XrTime t) {
    if (!xas) return;
    XrActiveActionSet aas = { xas, XR_NULL_PATH };
    XrActionsSyncInfo si = { XR_TYPE_ACTIONS_SYNC_INFO }; si.countActiveActionSets = 1; si.activeActionSets = &aas;
    if (XR_FAILED(pxrSyncActions(xs, &si))) return;
    VrbPads p; memset(&p, 0, sizeof p);
    for (int h = 0; h < 2; h++) {
        XrActionStateGetInfo gi = { XR_TYPE_ACTION_STATE_GET_INFO }; gi.action = xa_stick; gi.subactionPath = xp_hand[h];
        XrActionStateVector2f v = { XR_TYPE_ACTION_STATE_VECTOR2F };
        if (XR_SUCCEEDED(pxrGetActionStateVector2f(xs, &gi, &v)) && v.isActive) { p.stick[h][0] = v.currentState.x; p.stick[h][1] = v.currentState.y; }
        p.trigger[h] = afloat(xa_trig, h); p.grip[h] = afloat(xa_sq, h);
        unsigned lo = h ? VRB_A : VRB_X, up = h ? VRB_B : VRB_Y, st = h ? VRB_RSTICK : VRB_LSTICK;
        unsigned tr = h ? VRB_RTRIGGER : VRB_LTRIGGER, gr = h ? VRB_RGRIP : VRB_LGRIP, rest = h ? VRB_RTHUMBREST : VRB_LTHUMBREST;
        if (abool(xa_a, h)) p.btn |= lo;
        if (abool(xa_b, h)) p.btn |= up;
        if (abool(xa_stick_click, h)) p.btn |= st;
        if (p.trigger[h] > 0.75f) p.btn |= tr;
        if (p.grip[h] > 0.75f) p.btn |= gr;
        if (abool(xa_a_touch, h)) p.touch |= lo;
        if (abool(xa_b_touch, h)) p.touch |= up;
        if (abool(xa_stick_touch, h)) p.touch |= st;
        if (abool(xa_trig_touch, h)) p.touch |= tr;
        if (p.grip[h] > 0.05f) p.touch |= gr;
        if (abool(xa_rest_touch, h)) p.touch |= rest;
        locate(xgrip[h], t, &cur[1 + h]); grip_to_raw(&cur[1 + h], h);
        locate(xaim[h], t, &cur_aim[h]); raw_check(&cur[1 + h], &cur_aim[h], h);
        {   /* L4D2_TEST_MENU with sleeping controllers: hands 0.4 m in front, pointing where the head looks */
            static int tm = -1; if (tm < 0) tm = getenv("L4D2_TEST_MENU") || test_pads();
            static float wave = -1; if (wave < 0) { const char *e = getenv("L4D2_TEST_WAVE"); wave = e ? (float)atof(e) : 0; }   /* metres the test hands swing left-right and up-down */
            float wx = wave * sinf((float)vrb_seconds() * 5), wy = wave * 0.5f * sinf((float)vrb_seconds() * 7);
            if (tm && !cur_aim[h].valid && cur[0].valid) { cur_aim[h] = cur[0]; for (int i = 0; i < 3; i++) { float y = cur[0].m[i][1], z = cur[0].m[i][2]; cur_aim[h].m[i][3] += cur[0].m[i][0] * ((h ? 0.15f : -0.15f) + wx) - y * (0.12f + wy) - z * 0.4f; } cur[1 + h] = cur_aim[h]; for (int i = 0; i < 3; i++) { float y = cur[0].m[i][1], z = cur[0].m[i][2]; cur[1 + h].m[i][1] = 0.773f * y + 0.635f * z; cur[1 + h].m[i][2] = -0.635f * y + 0.773f * z; } /* raw = aim pitched up 39.4 deg */ }
        }
    }
    if (abool(xa_menu, 0)) p.btn |= VRB_MENU;
    {   /* L4D2_TEST_MENU=<eye submits>: presses Y (the mod's Pause) once that many eyes were drawn (pause menu tests) */
        static int at = -1, held; if (at < 0) { const char *e = getenv("L4D2_TEST_MENU"); at = e ? atoi(e) : 0; }
        extern volatile unsigned long long g_vr_submits;
        if (at > 0 && g_vr_submits >= (unsigned long long)at && held < 8) { if (!held++) host_log("test: Menu pressed"); p.btn |= VRB_Y; }
    }
    if (test_pads()) test_pads_apply(&p);
    p.touch |= p.btn;
    cur_pads = p;
}

/* ---- thread hints: big cores + XR_KHR_android_thread_settings ---- */
static pid_t hint_tid[16]; static int hint_kind[16], hint_done[16], nhint;
static pthread_mutex_t hint_mx = PTHREAD_MUTEX_INITIALIZER;
static void hints_apply(void) {
    PFN_xrSetAndroidApplicationThreadKHR set = 0;
    if (xs) pxrGetInstanceProcAddr(xi, "xrSetAndroidApplicationThreadKHR", (PFN_xrVoidFunction *)&set);
    if (!set) return;
    pthread_mutex_lock(&hint_mx);
    for (int i = 0; i < nhint; i++) if (!hint_done[i]) {
        XrResult r = set(xs, hint_kind[i] ? XR_ANDROID_THREAD_TYPE_RENDERER_MAIN_KHR : XR_ANDROID_THREAD_TYPE_APPLICATION_MAIN_KHR, (uint32_t)hint_tid[i]);
        hint_done[i] = 1;
        host_log("xr: thread %d marked as %s (%d)", (int)hint_tid[i], hint_kind[i] ? "renderer main" : "application main", (int)r);
    }
    pthread_mutex_unlock(&hint_mx);
}
/* L4D2_PRIME=1 (2026-12-18, threads mode): every other game thread stays off the prime core the main thread has alone */
static int prime_core(void) {
    static int pc = -2; if (pc != -2) return pc;
    const char *pe = getenv("L4D2_PRIME"); pc = -1; if (!pe || *pe != '1') return pc;
    unsigned long top = 0, v; int n = 0, at = -1;
    for (int i = 0; i < 16; i++) { char p[96]; snprintf(p, sizeof p, "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", i);
        FILE *f = fopen(p, "r"); if (!f) break; if (fscanf(f, "%lu", &v) != 1) v = 0; fclose(f);
        if (v > top) { top = v; n = 1; at = i; } else if (v == top) n++; }
    if (n == 1) pc = at;
    return pc;
}
void vrb_thread_other(void) {
    int pc = prime_core(); if (pc < 0) return;
    cpu_set_t cs; if (sched_getaffinity(0, sizeof cs, &cs)) return;
    CPU_CLR(pc, &cs); if (CPU_COUNT(&cs)) sched_setaffinity(0, sizeof cs, &cs);
}
void vrb_thread_hint(int renderer) {
    /* the fastest cores: those with the highest cpuinfo_max_freq */
    unsigned long mx[16] = { 0 }, top = 0; int nc = 0;
    for (int i = 0; i < 16; i++) {
        char p[96]; snprintf(p, sizeof p, "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", i);
        FILE *f = fopen(p, "r"); if (!f) break;
        if (fscanf(f, "%lu", &mx[i]) != 1) mx[i] = 0; fclose(f); nc = i + 1;
        if (mx[i] > top) top = mx[i];
    }
    cpu_set_t cs; CPU_ZERO(&cs); int nbig = 0;
    unsigned long low = top; for (int i = 0; i < nc; i++) if (mx[i] && mx[i] < low) low = mx[i];
    for (int i = 0; i < nc; i++) if (mx[i] > low || low == top) { CPU_SET(i, &cs); nbig++; }
    /* one prime core (Quest 2: cpu7 at 2.84 GHz, cpu4-6 at 2.42): the game main thread alone on it,
     * the render threads on the others (only with L4D2_PRIME=1: run 19 was no faster than all fast cores, run 18) */
    int nprime = 0, prime = -1; for (int i = 0; i < nc; i++) if (mx[i] == top) { nprime++; prime = i; }
    const char *pe = getenv("L4D2_PRIME");
    if (nprime == 1 && nbig > 1 && pe && *pe == '1') {
        if (!renderer) { CPU_ZERO(&cs); CPU_SET(prime, &cs); nbig = 1; }
        else { CPU_CLR(prime, &cs); nbig--; }
    }
    int ar = nbig ? sched_setaffinity(0, sizeof cs, &cs) : -1;
    pid_t me = (pid_t)syscall(SYS_gettid);
    /* a higher priority for the game main thread: it wakes the render threads all the time and was
     * preempted by them on the shared fast cores (run 22: 18% of its time off-CPU inside
     * ReleaseSRWLockExclusive's wake). Runs 23-26: main -10 halved the fps; main 0 with render 0/-4/-10 all ~16 fps: default 0 (L4D2_NICE / L4D2_NICE_RENDER to try others). */
    int nice = 0; { const char *ne = getenv(renderer ? "L4D2_NICE_RENDER" : "L4D2_NICE"); if (ne) nice = atoi(ne); }
    int pr = nice ? setpriority(PRIO_PROCESS, (id_t)me, nice) : 0, pe2 = errno;
    host_log("thread %d (%s): %d fast cores, affinity %s, nice %d %s", (int)me, renderer ? "renderer" : "game main", nbig, ar == 0 ? "set" : "refused",
             nice, pr == 0 ? "set" : strerror(pe2));
    pthread_mutex_lock(&hint_mx);
    if (nhint < 16) { hint_tid[nhint] = me; hint_kind[nhint] = renderer; hint_done[nhint++] = 0; }
    pthread_mutex_unlock(&hint_mx);
    if (xrunning) hints_apply();
}
/* No game on the headset yet (main_android.c first_start): a Vulkan device of our own, so the
 * loading-screen loop can show assets/setup.rgba (what to copy where). Runs until the app closes. */
static uint32_t split_exts(char *s, const char **out, uint32_t cap) {
    uint32_t n = 0; char *save = 0;
    for (char *p = strtok_r(s, " ", &save); p && n < cap; p = strtok_r(0, " ", &save)) out[n++] = p;
    return n;
}
const char *vrb_vk_instance_exts(void); const char *vrb_vk_device_exts(void);
void vrb_setup_screen(void) {
    static char ie[4096], de[4096]; const char *ix[64], *dx[64];
    splash_name = "setup.rgba";
    snprintf(ie, sizeof ie, "%s", vrb_vk_instance_exts()); snprintf(de, sizeof de, "%s", vrb_vk_device_exts());
    if (xi == XR_NULL_HANDLE) { host_log("setup screen: no OpenXR"); return; }
    void *vl = dlopen("libvulkan.so", RTLD_NOW);
    PFN_vkGetInstanceProcAddr gipa = vl ? (PFN_vkGetInstanceProcAddr)dlsym(vl, "vkGetInstanceProcAddr") : 0;
    PFN_vkCreateInstance ci = gipa ? (PFN_vkCreateInstance)gipa(0, "vkCreateInstance") : 0;
    if (!ci) { host_log("setup screen: no Vulkan"); return; }
    XrGraphicsRequirementsVulkanKHR req = { XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN_KHR }; pxrGetVulkanGraphicsRequirementsKHR(xi, xsys, &req);
    VkApplicationInfo ai = { VK_STRUCTURE_TYPE_APPLICATION_INFO }; ai.pApplicationName = "Left 4 Dead 2 VR"; ai.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ic = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO }; ic.pApplicationInfo = &ai;
    ic.enabledExtensionCount = split_exts(ie, ix, 64); ic.ppEnabledExtensionNames = ix;
    VkInstance in = 0; VkResult r = ci(&ic, 0, &in); if (r) { host_log("setup screen: vkCreateInstance %d", r); return; }
    VkPhysicalDevice pd = 0; pxrGetVulkanGraphicsDeviceKHR(xi, xsys, in, &pd); if (!pd) { host_log("setup screen: no device"); return; }
    VkQueueFamilyProperties qp[16]; uint32_t nq = 16, qf = 0;
    ((PFN_vkGetPhysicalDeviceQueueFamilyProperties)gipa(in, "vkGetPhysicalDeviceQueueFamilyProperties"))(pd, &nq, qp);
    for (uint32_t i = 0; i < nq; i++) if (qp[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { qf = i; break; }
    float pri = 1; VkDeviceQueueCreateInfo qc = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO }; qc.queueFamilyIndex = qf; qc.queueCount = 1; qc.pQueuePriorities = &pri;
    VkDeviceCreateInfo dc = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO }; dc.queueCreateInfoCount = 1; dc.pQueueCreateInfos = &qc;
    dc.enabledExtensionCount = split_exts(de, dx, 64); dc.ppEnabledExtensionNames = dx;
    VkDevice dv = 0; r = ((PFN_vkCreateDevice)gipa(in, "vkCreateDevice"))(pd, &dc, 0, &dv); if (r) { host_log("setup screen: vkCreateDevice %d", r); return; }
    vrb_vk_device(in, pd, dv, qf);
}
static volatile int game_frames;                         /* the game has called vrb_wait_frame */
static pthread_mutex_t loader_mx = PTHREAD_MUTEX_INITIALIZER;   /* held for each loading-screen frame */
static void st_wait_frame(void);
static void *loading_screen(void *arg) {
    (void)arg;
    while (!game_frames) {
        pthread_mutex_lock(&loader_mx);
        if (game_frames) { pthread_mutex_unlock(&loader_mx); break; }
        pthread_mutex_lock(&xmx);
        poll_events();
        int run = xrunning;
        pthread_mutex_unlock(&xmx);
        if (!run) { pthread_mutex_unlock(&loader_mx); usleep(20000); continue; }
        XrFrameState fs = { XR_TYPE_FRAME_STATE };
        if (XR_FAILED(pxrWaitFrame(xs, 0, &fs))) { pthread_mutex_unlock(&loader_mx); usleep(20000); continue; }
        pthread_mutex_lock(&xmx);
        XrFrameBeginInfo fb = { XR_TYPE_FRAME_BEGIN_INFO }; XRQ(pxrBeginFrame(xs, &fb));
        views_update(fs.predictedDisplayTime);           /* the real eye frusta before the mod asks */
        if (!splash_state) splash_load();
        XrCompositionLayerQuad L = { XR_TYPE_COMPOSITION_LAYER_QUAD };
        const XrCompositionLayerBaseHeader *lp = (const XrCompositionLayerBaseHeader *)&L;
        XrFrameEndInfo fe = { XR_TYPE_FRAME_END_INFO };
        fe.displayTime = fs.predictedDisplayTime; fe.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        if (splash_state == 1 && fs.shouldRender) {
            /* head-locked, 2 m ahead, 1.6 m wide */
            L.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT | XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT;
            L.space = xview; L.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            L.subImage.swapchain = splash.sc;
            L.subImage.imageRect.extent.width = (int32_t)splash.w; L.subImage.imageRect.extent.height = (int32_t)splash.h;
            L.pose.orientation.w = 1; L.pose.position.z = -2.0f;
            L.size.width = 1.6f; L.size.height = 1.6f / splash_aspect;
            fe.layerCount = 1; fe.layers = &lp;
        }
        XRQ(pxrEndFrame(xs, &fe));
        pthread_mutex_unlock(&xmx);
        pthread_mutex_unlock(&loader_mx);
    }
    host_log("xr: loading screen done (the game draws now)");
    return 0;
}
/* L4D2_TEST_HEAD=1: the head never moves, so speed tests look at the same picture */
static int test_head(void) { static int on = -1; if (on < 0) { const char *e = getenv("L4D2_TEST_HEAD"); on = e && atoi(e) > 0 ? atoi(e) : 0; } return on; }
/* L4D2_TEST_HEAD=2: the head turns left and right (30 degrees, once every 3 s), to see whether pictures are shown with
 * the pose they were drawn with: then the world stands still in the headset's picture while the head turns */
static void test_head_turn(VrbPose *p) {
    if (test_head() != 2) return;
    float a = 0.5236f * sinf((float)(vrb_seconds() * 2.0943951)), c = cosf(a), s = sinf(a);
    p->m[0][0] = c; p->m[0][2] = s; p->m[2][0] = -s; p->m[2][2] = c;
}
static void pub_update(void); static void pub_update_fn(void) { pub_update(); }
/* Map loading (2026-12-18): the loading screen presents many times during a load and each present's WaitGetPoses
 * waited for the headset's next frame (~5 s of a 40 s start-to-play). From the game opening a .bsp until the first
 * eye picture, a real xrWaitFrame happens at most every 100 ms; the calls in between return at once (the frame is
 * not begun, so the mod's frame end does nothing and the headset keeps the last picture). Ends by itself after 90 s.
 * Off unless L4D2_LOADSKIP=1 (no gain once the main thread alone skips, see vrb_map_loading). */
static int lat_on = -1; static void sw_game_wait(void); static void sw_keep_quads(const VrbQuad **order, unsigned no);
static volatile double load_t0; static double load_real;
void vrb_map_loading(const char *what) {
    /* OFF by default: timed loads 38.1 s with it vs 38.2 s without (the engine then presents ~7x as often and waits
     * on the GPU instead). L4D2_LOADSKIP=1 = on */
    static int on = -1; if (on < 0) { const char *e = getenv("L4D2_LOADSKIP"); on = e && atoi(e); }
    if (!on || load_t0) return;
    load_t0 = vrb_seconds(); host_log("xr: map loading (%s): headset waits at most every 100 ms until the first eye picture", what);
}
static void load_done(void) {
    double t = load_t0; if (!t) return;
    load_t0 = 0; host_log("xr: map loading over after %.1f s", vrb_seconds() - t);
}
void vrb_wait_frame(void) {
    extern int host_is_game_main(void);
    /* only the game's main thread: the mod's pose thread (threads mode) is paced by this wait alone and spun
     * ~1.3 million times through a load without it */
    if (load_t0 && !ws_mode && host_is_game_main()) {
        double now = vrb_seconds();
        if (now - load_t0 > 90) load_done();
        else if (now - load_real < 0.1) return;
        else load_real = now;
    }
    if (!game_frames) { game_frames = 1; pthread_mutex_lock(&loader_mx); pthread_mutex_unlock(&loader_mx); }
    if (ws_mode == 4 && xs) { st_wait_frame(); return; }
    pthread_mutex_lock(&xmx);
    if (xs) poll_events();
    if (!xs || !xrunning) {
        pthread_mutex_unlock(&xmx);
        /* no session yet (or paused): pace like the headset, still standing head */
        double per = 1.0 / hz, now = vrb_seconds();
        /* asleep or taken off after play: 10 frames a second is enough to stay alive, and saves the battery (it drew at full
         * load before: sleep test, 2026-12-22). Before the first session, while loading, the headset's own pace */
        if (had_session) per = 0.1;
        if (t0 == 0 || now - t0 > per * 4) t0 = now;
        t0 += per; if (t0 > now) usleep((useconds_t)((t0 - now) * 1e6));
        still_pose(&cur[0], 0, 1.7f, 0); still_pose(&cur[1], -0.2f, 1.2f, -0.3f); still_pose(&cur[2], 0.2f, 1.2f, -0.3f);
        cur_aim[0] = cur[1]; cur_aim[1] = cur[2]; pub_update_fn();
        return;
    }
    had_session = 1;
    if (lat_on < 0) { const char *e = getenv("L4D2_LATCH"); lat_on = !(e && !atoi(e)); }
    if (ws_mode == 1 && lat_on > 0) { pthread_mutex_unlock(&xmx); sw_game_wait(); return; }
    /* a frame being ended right now is not a forgotten one: closing it empty here showed a blank frame and made the real
     * end fail with XR_ERROR_CALL_ORDER_INVALID (-37), seen a few times per 24 min */
    while (ending) { pthread_mutex_unlock(&xmx); usleep(500); pthread_mutex_lock(&xmx); }
    if (frame_begun) {   /* a frame the game never ended: close it empty */
        XrFrameEndInfo fe = { XR_TYPE_FRAME_END_INFO }; fe.displayTime = frame_time; fe.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        XRQ(pxrEndFrame(xs, &fe)); frame_begun = 0;
    }
    XrFrameState fs = { XR_TYPE_FRAME_STATE };
    pthread_mutex_unlock(&xmx);
    XrResult r; WT(W_WAIT, r = pxrWaitFrame(xs, 0, &fs));   /* blocks: not under the lock */
    pthread_mutex_lock(&xmx);
    if (XR_FAILED(r)) { pthread_mutex_unlock(&xmx); usleep(5000); return; }
    frame_time = fs.predictedDisplayTime;
    XrFrameBeginInfo fb = { XR_TYPE_FRAME_BEGIN_INFO };
    XrResult br; WT(W_BEGIN, br = XRQ(pxrBeginFrame(xs, &fb))); if (XR_SUCCEEDED(br)) frame_begun = 1;
    views_update(frame_time);                             /* head and eye offsets from the views */
    locate(xview, frame_time, &cur[0]);
    if (!cur[0].valid || test_head()) { still_pose(&cur[0], 0, 1.7f, 0); test_head_turn(&cur[0]); }
    read_input(frame_time);
    memcpy(frame_head, cur[0].m, sizeof frame_head); wt_ret = vrb_seconds();
    pub_update_fn();
    pthread_mutex_unlock(&xmx);
}

static pthread_mutex_t pub_mx = PTHREAD_MUTEX_INITIALIZER; static VrbPose pub_cur[3], pub_aim[2]; static VrbPads pub_pads; static int pub_ok;
static void pub_head(float h[3][4]) { pthread_mutex_lock(&pub_mx); memcpy(h, pub_cur[0].m, 48); pthread_mutex_unlock(&pub_mx); }
static void pub_update(void) { pthread_mutex_lock(&pub_mx); memcpy(pub_cur, cur, sizeof cur); memcpy(pub_aim, cur_aim, sizeof cur_aim); pub_pads = cur_pads; pub_ok = 1; pthread_mutex_unlock(&pub_mx); }
void vrb_poses(VrbPose out[3], float extra) {
    if (extra <= 0 && pub_ok) { pthread_mutex_lock(&pub_mx); memcpy(out, pub_cur, sizeof pub_cur); pthread_mutex_unlock(&pub_mx); return; }
    pthread_mutex_lock(&xmx);
    if (extra > 0 && xs && xrunning && !test_head()) {   /* GetDeviceToAbsoluteTrackingPose with a prediction */
        XrTime t = frame_time + (XrTime)(extra * 1e9);
        locate(xview, t, &out[0]); locate(xgrip[0], t, &out[1]); grip_to_raw(&out[1], 0); locate(xgrip[1], t, &out[2]); grip_to_raw(&out[2], 1);
        for (int i = 0; i < 3; i++) if (!out[i].valid) out[i] = cur[i];
    } else memcpy(out, cur, sizeof cur);
    pthread_mutex_unlock(&xmx);
}
void vrb_aim_poses(VrbPose out[2]) { if (pub_ok) { pthread_mutex_lock(&pub_mx); memcpy(out, pub_aim, sizeof pub_aim); pthread_mutex_unlock(&pub_mx); return; } pthread_mutex_lock(&xmx); memcpy(out, cur_aim, sizeof cur_aim); pthread_mutex_unlock(&xmx); }
void vrb_pads(VrbPads *p) { if (pub_ok) { pthread_mutex_lock(&pub_mx); *p = pub_pads; pthread_mutex_unlock(&pub_mx); return; } pthread_mutex_lock(&xmx); *p = cur_pads; pthread_mutex_unlock(&xmx); }
void vrb_haptic(int hand, float secs, float freq, float amp) {
    if (!xs || !xa_haptic || hand < 0 || hand > 1) return;
    if (test_pads()) { static int n; if (n++ < 200) host_log("test: vibration %s %.3f s, %.0f Hz, strength %.2f", hand ? "right" : "left", secs, freq, amp); }
    XrHapticActionInfo hi = { XR_TYPE_HAPTIC_ACTION_INFO }; hi.action = xa_haptic; hi.subactionPath = xp_hand[hand];
    XrHapticVibration v = { XR_TYPE_HAPTIC_VIBRATION };
    v.duration = secs > 0 ? (XrDuration)(secs * 1e9) : XR_MIN_HAPTIC_DURATION;
    v.frequency = freq > 0 ? freq : XR_FREQUENCY_UNSPECIFIED; v.amplitude = amp > 1 ? 1 : amp < 0 ? 0 : amp;
    pthread_mutex_lock(&xmx); pxrApplyHapticFeedback(xs, &hi, (const XrHapticBaseHeader *)&v); pthread_mutex_unlock(&xmx);
}

static int eye_in[2];
#include <sys/resource.h>
#include <time.h>
#include "vr_steady.inl"
/* Eye pictures are latched (2026-12-18). A pair goes to the headset when BOTH eyes have arrived, whatever the frame loop
 * is doing at that moment, and stays up until the next pair: with the engine drawing on a second thread (mat_queue_mode 2)
 * the mod submits from that thread while the main thread keeps calling WaitGetPoses, so the right eye used to arrive after
 * the frame was closed and the headset got no world picture at all. Each pair is shown with the head pose it was drawn
 * with (the mod passes it along in queued mode; otherwise the pose of the frame it arrived in). L4D2_LATCH=0 = old way. */
static struct { VrbVkTex t; float b[4]; float head[3][4]; int set; } lat[2];
static int lat_have; static float lat_head[2][3][4];
static __thread float eye_pose_v[3][4]; static __thread int eye_pose_set;
void vrb_eye_pose(const float *head34) {
    eye_pose_set = 0; if (!head34) return;
    float d = 0; for (int i = 0; i < 3; i++) d += head34[i * 4] * head34[i * 4];       /* a rotation's first column has length 1 */
    if (d > 0.98f && d < 1.02f) { memcpy(eye_pose_v, head34, 48); eye_pose_set = 1; }
}
/* The head pose the mod draws a frame with, when it does not say (mat_queue_mode 2): its main thread takes the newest
 * WaitGetPoses answer and then calls UpdateActionState, once a frame; the second thread draws that frame while the
 * main thread starts the next one. vrb_main_mark() keeps the pose at each UpdateActionState; L4D2_POSEPICK=k shows a
 * pair with the k-th newest one (0 = the newest WaitGetPoses answer, as before). */
static pthread_mutex_t mark_mx = PTHREAD_MUTEX_INITIALIZER; static float mark_head[4][3][4]; static unsigned mark_n;
static void pub_head(float h[3][4]);
void vrb_main_mark(void) { float h[3][4]; pub_head(h); pthread_mutex_lock(&mark_mx); memcpy(mark_head[mark_n % 4], h, 48); mark_n++; pthread_mutex_unlock(&mark_mx); }
static int pose_pick(void) { static int k = -1; if (k < 0) { const char *e = getenv("L4D2_POSEPICK"); k = e ? atoi(e) : 0; if (k < 0 || k > 3) k = 0; } return k; }
static void lat_submit(int eye, const VrbVkTex *t, const float bounds[4]) {      /* under xmx */
    lat[eye].t = *t; memcpy(lat[eye].b, bounds, 16); lat[eye].set = 1;
    memcpy(lat[eye].head, eye_pose_set ? eye_pose_v : frame_head, sizeof lat[eye].head);
    if (!eye_pose_set && pose_pick()) { pthread_mutex_lock(&mark_mx); if (mark_n >= (unsigned)pose_pick()) memcpy(lat[eye].head, mark_head[(mark_n - (unsigned)pose_pick()) % 4], 48); pthread_mutex_unlock(&mark_mx); }
    { static int said; if (!said && eye_pose_set) { said = 1; host_log("xr: eye pictures come with their own head pose (%.3f %.3f %.3f; frame's %.3f %.3f %.3f)", eye_pose_v[0][3], eye_pose_v[1][3], eye_pose_v[2][3], frame_head[0][3], frame_head[1][3], frame_head[2][3]); } }
    if (!lat[0].set || !lat[1].set) return;
    int ok = 1;
    for (int e = 0; e < 2; e++) {
        slot_release(&eyes[e]);
        bl_eye = 1 + e; ok &= slot_copy(&eyes[e], &lat[e].t, lat[e].b); bl_eye = 0;
        slot_release(&eyes[e]);
        lat[e].set = 0;
    }
    if (ok && ws_mode == 1) { sw_fill(); sw_pairs++; }
    if (ok) { lat_have = 1; memcpy(lat_head, (float[2][3][4]){ 0 }, 0); memcpy(lat_head[0], lat[0].head, 48); memcpy(lat_head[1], lat[1].head, 48); }
    static double t0; static unsigned n; double now = vrb_seconds(); n++;
    if (!t0) t0 = now;
    if (now - t0 >= 5.0) { host_log("eyes: %.1f new pairs a second (%.1f ms each)", n / (now - t0), 1000.0 * (now - t0) / n); if (ws_mode == 1) { host_log("xr: spacewarp: %u pairs with maps, %u without (camera %u, depth %u, copy %u)", sw_n, sw_miss, sw_nocam, sw_nodep, sw_noown); sw_n = sw_miss = sw_nocam = sw_nodep = sw_noown = 0; } t0 = now; n = 0; }
}
void vrb_submit_eye(int eye, const VrbVkTex *t, const float bounds[4]) {
    eye &= 1;
    if (load_t0) load_done();
    /* asleep: the drawing thread does not wait for poses, so it is slowed here (10 pictures a second) */
    if (had_session && !xrunning) { usleep(50000); return; }
    {   /* the thread that submits eyes draws: with mat_queue_mode 2 that is the engine's render thread, fast cores for it */
        static __thread int hinted; extern int host_is_game_main(void);
        if (!hinted) { hinted = 1; if (!host_is_game_main()) { host_log("eyes come from another thread than the game's main one"); vrb_thread_hint(1); } }
    }
    if (lat_on < 0) { const char *e = getenv("L4D2_LATCH"); lat_on = !(e && !atoi(e)); }
    if (lat_on && (!ws_mode || ws_mode == 1)) {
        if (ws_mode == 1) { pthread_mutex_lock(&ws_mx); ws_eye[eye] = (VkImage)t->image; memcpy(ws_b[eye], bounds, 16); pthread_mutex_unlock(&ws_mx); }
        pthread_mutex_lock(&xmx);
        if (xs && xrunning && sc_rgba && t->image) {
            if (frame_begun && !lat[0].set && !lat[1].set) wt[W_EYE0] += vrb_seconds() - wt_ret;
            lat_submit(eye, t, bounds);
        }
        pthread_mutex_unlock(&xmx);
        return;
    }
    if (ws_mode == 4 && !eye_in[0] && !eye_in[1]) st_room();
    pthread_mutex_lock(&xmx);
    if (xs && xrunning && frame_begun && sc_rgba && t->image) {
        if (!eye_in[0] && !eye_in[1]) wt[W_EYE0] += vrb_seconds() - wt_ret;
        if (ws_mode == 4) eye_in[eye] = st_eye(eye, t, bounds);
        else {
            if (eye_in[eye]) slot_release(&eyes[eye]);   /* submitted twice: the newer one counts */
            bl_eye = 1 + eye; eye_in[eye] = slot_copy(&eyes[eye], t, bounds); bl_eye = 0;
        }
        if (ws_mode) { pthread_mutex_lock(&ws_mx); ws_eye[eye] = (VkImage)t->image; memcpy(ws_b[eye], bounds, 16); pthread_mutex_unlock(&ws_mx); }
    }
    pthread_mutex_unlock(&xmx);
}

static int qcmp(const void *a, const void *b) { return (*(const VrbQuad *const *)a)->sort - (*(const VrbQuad *const *)b)->sort; }
/* ---- SpaceWarp frame loop (ws_mode 1, latched pairs). The headset asks for a picture every 27.8 ms (36 a second) and makes
 * the one in between itself. A loop of its own talks to the headset; the game is not held to those slots (a pair that took
 * 29 ms used to miss its slot and wait for the next: 28 pairs a second instead of 34). Each slot shows the newest pair with
 * its depth and the newest HUD/menu quads. ---- */
static pthread_mutex_t swq_mx = PTHREAD_MUTEX_INITIALIZER; static VrbQuad swq[MAXQ + 2]; static unsigned swq_n;
static volatile XrTime sw_T, sw_period = 27777778; static volatile unsigned long sw_ticks; static int sw_started;
static void sw_keep_quads(const VrbQuad **order, unsigned no) {   /* game thread, under xmx */
    pthread_mutex_lock(&swq_mx); swq_n = 0; for (unsigned i = 0; i < no && i < MAXQ + 2; i++) swq[swq_n++] = *order[i]; pthread_mutex_unlock(&swq_mx);
}
static void *sw_loop(void *arg) {
    (void)arg; setpriority(PRIO_PROCESS, 0, -8); host_log("xr: spacewarp frame loop started");
    unsigned n = 0, fresh = 0; double log0 = vrb_seconds(); static unsigned seen_pairs; extern volatile unsigned long long g_vr_submits;
    for (;;) {
        pthread_mutex_lock(&xmx); poll_events(); int run = xs && xrunning; pthread_mutex_unlock(&xmx);
        if (!run) { usleep(20000); continue; }
        XrFrameState fs = { XR_TYPE_FRAME_STATE }; if (XR_FAILED(pxrWaitFrame(xs, 0, &fs))) { usleep(5000); continue; }
        pthread_mutex_lock(&xmx);
        XrFrameBeginInfo fb = { XR_TYPE_FRAME_BEGIN_INFO }; XRQ(pxrBeginFrame(xs, &fb));
        XrTime T = fs.predictedDisplayTime; sw_T = T; if (fs.predictedDisplayPeriod > 0) sw_period = fs.predictedDisplayPeriod; sw_ticks++;
        static XrCompositionLayerQuad ql[MAXQ + 2]; const XrCompositionLayerBaseHeader *layers[MAXQ + 3]; uint32_t nl = 0;
        static XrCompositionLayerProjectionView pv[2]; static XrCompositionLayerProjection proj; static XrCompositionLayerSpaceWarpInfoFB wi[2]; static XrCompositionLayerSettingsFB ls = { XR_TYPE_COMPOSITION_LAYER_SETTINGS_FB };
        if (lat_have && fs.shouldRender) {
            memset(&proj, 0, sizeof proj); proj.type = XR_TYPE_COMPOSITION_LAYER_PROJECTION;
            for (int e = 0; e < 2; e++) {
                float eh[3][4], m[3][4]; vrb_eye_to_head(e, eh); m_mul(m, lat_head[e], eh); memset(&pv[e], 0, sizeof pv[e]);
                pv[e].type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW; pv[e].pose = m_to_pose(m);
                const float *F = tan_frozen ? tan_used[e] : tan_[e];
                pv[e].fov.angleLeft = -atanf(F[0]); pv[e].fov.angleRight = atanf(F[1]); pv[e].fov.angleUp = atanf(F[2]); pv[e].fov.angleDown = -atanf(F[3]);
                pv[e].subImage.swapchain = eyes[e].sc; pv[e].subImage.imageRect.extent.width = (int32_t)eyes[e].w; pv[e].subImage.imageRect.extent.height = (int32_t)eyes[e].h;
                if (sw_ok) {
                    XrSwapchainSubImage mm = { ws_mv[e].sc, { { 0, 0 }, { (int32_t)ws_w, (int32_t)ws_h } }, 0 }, dd = mm; dd.swapchain = ws_dp[e].sc;
                    memset(&wi[e], 0, sizeof wi[e]); wi[e].type = XR_TYPE_COMPOSITION_LAYER_SPACE_WARP_INFO_FB; wi[e].motionVectorSubImage = mm; wi[e].depthSubImage = dd;
                    wi[e].appSpaceDeltaPose.orientation.w = 1; wi[e].maxDepth = 1; wi[e].nearZ = ws_old[e].n / 43.2f; wi[e].farZ = ws_old[e].f / 43.2f; pv[e].next = &wi[e];
                }
            }
            proj.space = xspace; proj.viewCount = 2; proj.views = pv; if (ls_flags) { ls.layerFlags = ls_flags; proj.next = &ls; }
            layers[nl++] = (const XrCompositionLayerBaseHeader *)&proj; rec_ask(&proj, T);
            n++; if (sw_pairs != seen_pairs) { fresh++; seen_pairs = sw_pairs; }
        }
        /* a copy of the list: slot_copy lets go of xmx while it waits, and the game thread takes xmx then swq_mx */
        static VrbQuad lq[MAXQ + 2]; unsigned ln; pthread_mutex_lock(&swq_mx); ln = swq_n; memcpy(lq, swq, ln * sizeof *lq); pthread_mutex_unlock(&swq_mx);
        int qi = 0, bi = 0;
        for (unsigned i = 0; i < ln; i++) {
            const VrbQuad *q = &lq[i]; Slot *S;
            if (!q->tex.image) { if (bi >= 2) continue; S = &beams[bi++]; if (!slot_solid(S)) continue; }
            else { if (qi >= MAXQ) continue; S = &qslots[qi++]; acq_unlock = 1; int qok = slot_copy(S, &q->tex, q->bounds); acq_unlock = 0; if (!qok) continue; }
            XrCompositionLayerQuad *L = &ql[nl]; memset(L, 0, sizeof *L); L->type = XR_TYPE_COMPOSITION_LAYER_QUAD;
            L->layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT | XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT; L->space = xspace; L->eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            L->subImage.swapchain = S->sc; L->subImage.imageRect.extent.width = (int32_t)S->w; L->subImage.imageRect.extent.height = (int32_t)S->h;
            L->pose = m_to_pose(q->m); L->size.width = q->width_m; L->size.height = q->height_m; layers[nl++] = (const XrCompositionLayerBaseHeader *)L;
        }
        XrFrameEndInfo fe = { XR_TYPE_FRAME_END_INFO }; fe.displayTime = T; fe.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE; fe.layerCount = nl; fe.layers = layers;
        for (int i = 0; i < qi; i++) slot_release(&qslots[i]);
        for (int i = 0; i < bi; i++) slot_release(&beams[i]);
        XrResult r = XRQ(pxrEndFrame(xs, &fe)); { static int said; if (XR_FAILED(r) && said++ < 8) host_log("xr: xrEndFrame failed (%d) in the spacewarp loop, %u layers", (int)r, nl); }
        pthread_mutex_unlock(&xmx);
        double now = vrb_seconds(); if (now - log0 > 5) { host_log("xr: spacewarp loop: %.1f slots/s, %.1f with a new pair", n / (now - log0), fresh / (now - log0)); n = fresh = 0; log0 = now; }
        (void)g_vr_submits;
    }
    return 0;
}
/* game thread: poses for its next frame. Held only so it does not run ahead of the headset (at most one frame per 27 ms). */
static void sw_game_wait(void) {
    if (!sw_started) { sw_started = 1; pthread_t th; pthread_create(&th, 0, sw_loop, 0); pthread_detach(th); }
    static double last; double now = vrb_seconds(), gap = (double)sw_period * 1e-9 * 0.97;
    if (last && now - last < gap) { usleep((useconds_t)((gap - (now - last)) * 1e6)); now = vrb_seconds(); }
    last = now;
    pthread_mutex_lock(&xmx);
    if (sw_T) {
        XrTime T = sw_T + sw_period; frame_time = T > frame_time ? T : frame_time + 1; frame_begun = 1;
        views_update(frame_time); locate(xview, frame_time, &cur[0]);
        if (!cur[0].valid || test_head()) { still_pose(&cur[0], 0, 1.7f, 0); test_head_turn(&cur[0]); }
        read_input(frame_time); memcpy(frame_head, cur[0].m, sizeof frame_head); wt_ret = vrb_seconds(); pub_update_fn();
    } else { frame_begun = 1; wt_ret = vrb_seconds(); }
    pthread_mutex_unlock(&xmx);
}
void vrb_end_frame(const VrbQuad *quads, unsigned n) {
    pthread_mutex_lock(&xmx);
    if (!xs || !xrunning || !frame_begun || ending) { eye_in[0] = eye_in[1] = 0; pthread_mutex_unlock(&xmx); return; }
    const VrbQuad *order[MAXQ + 2]; unsigned no = 0;
    for (unsigned i = 0; i < n && no < MAXQ + 2; i++) order[no++] = &quads[i];
    qsort(order, no, sizeof *order, qcmp);
    if (ws_mode == 1 && lat_on > 0) { sw_keep_quads(order, no); wt[W_LOOP] += vrb_seconds() - wt_ret; wt_frame(); frame_begun = 0; eye_in[0] = eye_in[1] = 0; pthread_mutex_unlock(&xmx); return; }
    if (ws_mode == 4) { st_publish(order, no); wt[W_LOOP] += vrb_seconds() - wt_ret; wt_frame(); frame_begun = 0; eye_in[0] = eye_in[1] = 0; pthread_mutex_unlock(&xmx); return; }
    static XrCompositionLayerQuad ql[MAXQ + 2];
    const XrCompositionLayerBaseHeader *layers[MAXQ + 3]; uint32_t nl = 0;
    XrCompositionLayerProjectionView pv[2];
    XrCompositionLayerProjection proj = { XR_TYPE_COMPOSITION_LAYER_PROJECTION };
    const int latched = lat_on > 0 && (!ws_mode || ws_mode == 1);
    if (latched ? lat_have : (eye_in[0] && eye_in[1])) {
        for (int e = 0; e < 2; e++) {
            float eh[3][4], m[3][4]; vrb_eye_to_head(e, eh); m_mul(m, latched ? lat_head[e] : frame_head, eh);
            memset(&pv[e], 0, sizeof pv[e]);
            pv[e].type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
            pv[e].pose = m_to_pose(m);
            const float *T = tan_frozen ? tan_used[e] : tan_[e];   /* what the game rendered with */
            pv[e].fov.angleLeft = -atanf(T[0]); pv[e].fov.angleRight = atanf(T[1]);
            pv[e].fov.angleUp = atanf(T[2]); pv[e].fov.angleDown = -atanf(T[3]);
            pv[e].subImage.swapchain = eyes[e].sc;
            pv[e].subImage.imageRect.extent.width = (int32_t)eyes[e].w; pv[e].subImage.imageRect.extent.height = (int32_t)eyes[e].h;
        }
        proj.space = xspace; proj.viewCount = 2; proj.views = pv;
        static XrCompositionLayerSpaceWarpInfoFB wi[2]; static XrFrameSynthesisInfoEXT fi[2];
        if (ws_mode == 1 ? sw_ok : ws_fill()) for (int e = 0; e < 2; e++) {
            XrSwapchainSubImage m = { ws_mv[e].sc, { { 0, 0 }, { (int32_t)ws_w, (int32_t)ws_h } }, 0 }, d = m; d.swapchain = ws_dp[e].sc;
            const float zn = ws_old[e].n / 43.2f, zf = ws_old[e].f / 43.2f;
            if (ws_mode == 1) {
                memset(&wi[e], 0, sizeof wi[e]); wi[e].type = XR_TYPE_COMPOSITION_LAYER_SPACE_WARP_INFO_FB; wi[e].motionVectorSubImage = m; wi[e].depthSubImage = d;
                wi[e].appSpaceDeltaPose.orientation.w = 1; wi[e].maxDepth = 1; wi[e].nearZ = zn; wi[e].farZ = zf; pv[e].next = &wi[e];
            } else {
                memset(&fi[e], 0, sizeof fi[e]); fi[e].type = XR_TYPE_FRAME_SYNTHESIS_INFO_EXT; fi[e].motionVectorSubImage = m; fi[e].depthSubImage = d;
                if (ws_mode == 3) fi[e].layerFlags = XR_FRAME_SYNTHESIS_INFO_REQUEST_RELAXED_FRAME_INTERVAL_BIT_EXT;
                fi[e].motionVectorScale.x = fi[e].motionVectorScale.y = fi[e].motionVectorScale.z = 1;
                fi[e].appSpaceDeltaPose.orientation.w = 1; fi[e].maxDepth = 1; fi[e].nearZ = zn; fi[e].farZ = zf; pv[e].next = &fi[e];
            }
        }
        static XrCompositionLayerSettingsFB ls = { XR_TYPE_COMPOSITION_LAYER_SETTINGS_FB };
        if (ls_flags) { ls.layerFlags = ls_flags; proj.next = &ls; }
        layers[nl++] = (const XrCompositionLayerBaseHeader *)&proj; rec_ask(&proj, frame_time);
    }
    int qi = 0, bi = 0;
    ending = 1;
    for (unsigned i = 0; i < no; i++) {
        const VrbQuad *q = order[i];
        Slot *S;
        if (!q->tex.image) { if (bi >= 2) continue; S = &beams[bi++]; if (!slot_solid(S)) continue; }
        else { if (qi >= MAXQ) continue; S = &qslots[qi++]; acq_unlock = 1; int qok = slot_copy(S, &q->tex, q->bounds); acq_unlock = 0; if (!qok) continue; }
        XrCompositionLayerQuad *L = &ql[nl];
        memset(L, 0, sizeof *L);
        L->type = XR_TYPE_COMPOSITION_LAYER_QUAD;
        L->layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT | XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT;
        L->space = xspace; L->eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        L->subImage.swapchain = S->sc;
        L->subImage.imageRect.extent.width = (int32_t)S->w; L->subImage.imageRect.extent.height = (int32_t)S->h;
        L->pose = m_to_pose(q->m);
        L->size.width = q->width_m; L->size.height = q->height_m;
        layers[nl++] = (const XrCompositionLayerBaseHeader *)L;
    }
    XrFrameEndInfo fe = { XR_TYPE_FRAME_END_INFO };
    fe.displayTime = frame_time; fe.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    fe.layerCount = nl; fe.layers = layers;
    for (int e = 0; e < 2; e++) { slot_release(&eyes[e]); slot_release(&ws_mv[e]); slot_release(&ws_dp[e]); }
    for (int i = 0; i < qi; i++) slot_release(&qslots[i]);
    for (int i = 0; i < bi; i++) slot_release(&beams[i]);
    XrResult r; WT(W_END, r = XRQ(pxrEndFrame(xs, &fe))); wt[W_LOOP] += vrb_seconds() - wt_ret; wt_frame();
    { static int said; if (XR_FAILED(r) && said++ < 8) host_log("xr: xrEndFrame failed (%d), %u layers", (int)r, nl); }
    frame_begun = 0; eye_in[0] = eye_in[1] = 0; ending = 0;
    pthread_mutex_unlock(&xmx);
}

/* ---------------------------------------------------------------- description */
int vrb_init(char *err, unsigned errn) {
    pthread_mutex_lock(&xmx); int ok = xr_instance(); pthread_mutex_unlock(&xmx);
    if (!ok) snprintf(err, errn, "no OpenXR runtime");
    return ok;
}
void vrb_shutdown(void) {}
void vrb_render_size(uint32_t *w, uint32_t *h) { *w = eye_w; *h = eye_h; }
/* The mod reads the eye frusta once, at its start, and renders with them for good: hand out the
 * headset's real ones (waiting for the first located views) and keep showing the eye images with
 * exactly those. It used to get the placeholder Index-like values, rendered with them, and the
 * layer declared the Quest's real ones: wrong depth and scale (the 3D looked wrong,
 * 2026-12-16). OpenVR's raw projection has top = tan(down) (negative), bottom = tan(up): the old
 * mapping had them the other way round, which moved the picture up or down. */
static void views_update(XrTime t) {                     /* under xmx */
    XrViewLocateInfo li = { XR_TYPE_VIEW_LOCATE_INFO };
    li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO; li.displayTime = t; li.space = xspace;
    XrViewState vs = { XR_TYPE_VIEW_STATE }; XrView v[2] = { { XR_TYPE_VIEW }, { XR_TYPE_VIEW } }; uint32_t nv = 0;
    if (XR_FAILED(pxrLocateViews(xs, &li, &vs, 2, &nv, v)) || nv != 2 || v[0].fov.angleRight == v[0].fov.angleLeft) return;
    float dx = v[1].pose.position.x - v[0].pose.position.x, dy = v[1].pose.position.y - v[0].pose.position.y, dz = v[1].pose.position.z - v[0].pose.position.z;
    float d = sqrtf(dx * dx + dy * dy + dz * dz);
    if (d > 0.04f && d < 0.09f) ipd = d;
    for (int e = 0; e < 2; e++) {
        tan_[e][0] = tanf(-v[e].fov.angleLeft); tan_[e][1] = tanf(v[e].fov.angleRight);
        tan_[e][2] = tanf(v[e].fov.angleUp); tan_[e][3] = tanf(-v[e].fov.angleDown);
    }
    if (!tan_real) host_log("xr: eye fov L(%.3f %.3f up %.3f dn %.3f) R(%.3f %.3f up %.3f dn %.3f) ipd %.4f",
                            tan_[0][0], tan_[0][1], tan_[0][2], tan_[0][3], tan_[1][0], tan_[1][1], tan_[1][2], tan_[1][3], ipd);
    tan_real = 1;
}
void vrb_eye_tangents(int eye, float *l, float *r, float *t, float *b) {
    eye &= 1;
    for (int i = 0; i < 1500 && !tan_real && xs; i++) usleep(10000);   /* up to 15 s for the session's first views */
    pthread_mutex_lock(&xmx);
    if (!tan_frozen) {
        memcpy(tan_used, tan_, sizeof tan_used); tan_frozen = 1;
        host_log("xr: eye frusta handed to the game (%s)", tan_real ? "headset" : "placeholder");
    }
    *l = -tan_used[eye][0]; *r = tan_used[eye][1]; *t = -tan_used[eye][3]; *b = tan_used[eye][2];
    pthread_mutex_unlock(&xmx);
}
void vrb_eye_to_head(int eye, float m[3][4]) {
    memset(m, 0, 48); m[0][0] = m[1][1] = m[2][2] = 1; m[0][3] = (eye ? 0.5f : -0.5f) * ipd;
}
float vrb_display_hz(void) { return hz; }
const char *vrb_name(void) { return sysname; }
const char *vrb_vk_instance_exts(void) { pthread_mutex_lock(&xmx); xr_instance(); pthread_mutex_unlock(&xmx); return inst_exts; }
const char *vrb_vk_device_exts(void) { pthread_mutex_lock(&xmx); xr_instance(); pthread_mutex_unlock(&xmx); return dev_exts; }
