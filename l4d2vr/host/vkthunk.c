/* 32-bit guest Vulkan -> 64-bit host Vulkan: runtime for the generated thunks (vkthunk_gen.c)
 * and the commands written by hand.
 *
 * - Structures: table-driven converters (vkt_in / vkt_out) over the generated member tables,
 *   pNext chains included; unknown sTypes in a chain are dropped (logged once).
 * - Dispatchable handles (instance, physical device, device, queue, command buffer): the guest
 *   gets a 16-byte wrapper in guest memory {host handle, host dispatch table}.
 * - Memory DXVK maps must be guest memory: host-visible allocations are imported from guest
 *   pages with VK_EXT_external_memory_host (zero copy). Without it, mapping fails loudly (the
 *   Quest path, AHardwareBuffer + mmap into the guest window, goes in vkthunk_android.c).
 * - Window system: there is no desktop window in VR, so VK_KHR_surface/win32_surface/swapchain
 *   are a stand-in: real device images, present = wait for the game's semaphores (and an
 *   optional screenshot), acquire = an index whose semaphore wait is dropped from the next
 *   queue submission. */
#ifdef __ANDROID__
#define VK_USE_PLATFORM_ANDROID_KHR 1
#include <android/hardware_buffer.h>
#include <sys/socket.h>
#endif
#include "vkthunk.h"
#include "vkthunk_disp.h"
#include "vr_backend.h"
#include <stdlib.h>
#include <stdio.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#define VKT_MAX_ARENA (8u << 20)

/* ---------------------------------------------------------------- per-call arena */
typedef struct { uint8_t *base; size_t used; } Arena;
static __thread Arena arena;
void vkt_arena_reset(void) { arena.used = 0; }
void *vkt_alloc(size_t n) {
    if (!arena.base) arena.base = malloc(VKT_MAX_ARENA);
    n = (n + 15) & ~(size_t)15;
    if (arena.used + n > VKT_MAX_ARENA) { host_log("vkthunk: arena full (%zu)", n); return calloc(1, n); }
    void *p = arena.base + arena.used; arena.used += n; memset(p, 0, n); return p;
}
void vkt_failed(const char *name, int r) {
    static struct { const char *n; int k; } seen[128]; static unsigned ns;
    static pthread_mutex_t mx = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&mx);
    unsigned i = 0; for (; i < ns; i++) if (seen[i].n == name) break;
    if (i == ns && ns < 128) { seen[ns].n = name; seen[ns++].k = 0; }
    int k = i < 128 ? ++seen[i].k : 99;
    pthread_mutex_unlock(&mx);
    if (r == VK_NOT_READY || r == VK_TIMEOUT || r == VK_INCOMPLETE) return;
    if (k <= 4) host_log("vkthunk: %s failed %d", name, r);
}
void vkt_missing(const char *name) {
    static const char *said[64]; static unsigned n;
    for (unsigned i = 0; i < n; i++) if (said[i] == name) return;
    if (n < 64) said[n++] = name;
    host_log("vkthunk: %s called but the host driver has no such function", name);
}

/* ---------------------------------------------------------------- structures */
static int *stype_map; static unsigned stype_mask;
static int by_stype(uint32_t st) {
    if (!stype_map) {
        unsigned cap = 4096; int *m = malloc(sizeof(int) * 2 * cap);
        for (unsigned i = 0; i < 2 * cap; i++) m[i] = -1;
        for (unsigned i = 0; i < vkt_nstructs; i++) {
            if (!vkt_structs[i].stype) continue;
            unsigned h = ((uint32_t)vkt_structs[i].stype * 2654435761u) & (cap - 1);
            while (m[2 * h] != -1) h = (h + 1) & (cap - 1);
            m[2 * h] = vkt_structs[i].stype; m[2 * h + 1] = (int)i;
        }
        stype_mask = cap - 1; stype_map = m;
    }
    unsigned h = (st * 2654435761u) & stype_mask;
    while (stype_map[2 * h] != -1) { if ((uint32_t)stype_map[2 * h] == st) return stype_map[2 * h + 1]; h = (h + 1) & stype_mask; }
    return -1;
}
int vkt_struct_index(const char *name) {
    for (unsigned i = 0; i < vkt_nstructs; i++) if (!strcmp(vkt_structs[i].name, name)) return (int)i;
    host_fatal("vkthunk: no structure %s", name);
    return -1;
}
static void unknown_stype(uint32_t st) {
    static uint32_t said[64]; static unsigned n;
    for (unsigned i = 0; i < n; i++) if (said[i] == st) return;
    if (n < 64) said[n++] = st;
    host_log("vkthunk: dropped unknown pNext structure sType %u", st);
}
static void *chain_in(uint32_t g) {
    while (g) {
        int si = by_stype(M4(g));
        if (si >= 0) { void *h = vkt_alloc(vkt_structs[si].hsize); vkt_in(si, g, h); return h; }
        unknown_stype(M4(g)); g = M4(g + 4);
    }
    return NULL;
}
static void chain_out(const void *h, uint32_t g) {
    if (!h) return;
    uint32_t st = *(const uint32_t *)h;
    while (g && M4(g) != st) g = M4(g + 4);
    if (!g) return;
    int si = by_stype(st);
    if (si >= 0) vkt_out(si, h, g);
}
static uint32_t count_of(const VktStruct *s, const VktMem *m, uint32_t g) {
    if (m->lenidx < 0) return 1;
    return M4(g + s->m[m->lenidx].gofs);
}
void vkt_in(int si, uint32_t g, void *hv) {
    const VktStruct *s = &vkt_structs[si];
    uint8_t *h = hv;
    if (s->plain) { memcpy(h, GP(g), s->gsize); return; }
    memset(h, 0, s->hsize);
    for (unsigned k = 0; k < s->n; k++) {
        const VktMem *m = &s->m[k];
        uint32_t ga = g + m->gofs; uint8_t *ha = h + m->hofs;
        switch (m->kind) {
        case MK_COPY: memcpy(ha, GP(ga), m->size); break;
        case MK_STYPE: memcpy(ha, GP(ga), 4); break;
        case MK_PNEXT: *(void **)ha = chain_in(M4(ga)); break;
        case MK_SIZET: for (unsigned i = 0; i < m->count; i++) ((size_t *)ha)[i] = M4(ga + 4 * i); break;
        case MK_DHANDLE: for (unsigned i = 0; i < m->count; i++) ((void **)ha)[i] = vkt_host(M4(ga + 4 * i)); break;
        case MK_PFN: *(void **)ha = NULL; if (M4(ga)) host_log("vkthunk: %s.%u: guest callback dropped", s->name, k); break;
        case MK_STRUCT: {
            const VktStruct *ss = &vkt_structs[m->sub];
            for (unsigned i = 0; i < m->count; i++) vkt_in(m->sub, ga + i * ss->gsize, ha + i * ss->hsize);
            break; }
        case MK_PTR_DIRECT: *(void **)ha = GPN(M4(ga)); break;
        case MK_PTR_STRARR: {
            uint32_t p = M4(ga), n = count_of(s, m, g);
            if (!p) { *(void **)ha = NULL; break; }
            char **arr = vkt_alloc(sizeof(char *) * (n ? n : 1));
            for (uint32_t i = 0; i < n; i++) arr[i] = GPN(M4(p + 4 * i));
            *(char ***)ha = arr; break; }
        case MK_PTR_STRUCT: {
            uint32_t p = M4(ga);
            *(void **)ha = p ? vkt_in_array(m->sub, p, count_of(s, m, g)) : NULL; break; }
        case MK_PTR_STRUCTPTRS: {
            uint32_t p = M4(ga), n = count_of(s, m, g);
            if (!p || m->sub < 0) { *(void **)ha = NULL; break; }
            void **arr = vkt_alloc(sizeof(void *) * (n ? n : 1));
            for (uint32_t i = 0; i < n; i++) arr[i] = M4(p + 4 * i) ? vkt_in_array(m->sub, M4(p + 4 * i), 1) : NULL;
            *(void ***)ha = arr; break; }
        case MK_PTR_DHANDLE: {
            uint32_t p = M4(ga), n = count_of(s, m, g);
            *(void **)ha = p ? vkt_dh_array_in(p, n) : NULL; break; }
        case MK_PTR_SIZET: {
            uint32_t p = M4(ga), n = count_of(s, m, g);
            if (!p) { *(void **)ha = NULL; break; }
            size_t *arr = vkt_alloc(sizeof(size_t) * (n ? n : 1));
            for (uint32_t i = 0; i < n; i++) arr[i] = M4(p + 4 * i);
            *(size_t **)ha = arr; break; }
        }
    }
}
void vkt_out(int si, const void *hv, uint32_t g) {
    const VktStruct *s = &vkt_structs[si];
    const uint8_t *h = hv;
    if (s->plain) { memcpy(GP(g), h, s->gsize); return; }
    for (unsigned k = 0; k < s->n; k++) {
        const VktMem *m = &s->m[k];
        uint32_t ga = g + m->gofs; const uint8_t *ha = h + m->hofs;
        switch (m->kind) {
        case MK_COPY: memcpy(GP(ga), ha, m->size); break;
        case MK_PNEXT: chain_out(*(void *const *)ha, M4(ga)); break;
        case MK_SIZET: for (unsigned i = 0; i < m->count; i++) M4(ga + 4 * i) = (uint32_t)((const size_t *)ha)[i]; break;
        case MK_DHANDLE: for (unsigned i = 0; i < m->count; i++) M4(ga + 4 * i) = vkt_guest_of(((void *const *)ha)[i]); break;
        case MK_STRUCT: {
            const VktStruct *ss = &vkt_structs[m->sub];
            for (unsigned i = 0; i < m->count; i++) vkt_out(m->sub, ha + i * ss->hsize, ga + i * ss->gsize);
            break; }
        case MK_PTR_STRUCT: {
            uint32_t p = M4(ga); const void *hp = *(void *const *)ha;
            if (p && hp && hp != GP(p)) vkt_out_array(m->sub, hp, p, count_of(s, m, g));
            break; }
        default: break;
        }
    }
}
void *vkt_in_array(int si, uint32_t g, uint32_t n) {
    const VktStruct *s = &vkt_structs[si];
    if (s->plain) return GP(g);
    uint8_t *h = vkt_alloc((size_t)s->hsize * (n ? n : 1));
    for (uint32_t i = 0; i < n; i++) vkt_in(si, g + i * s->gsize, h + (size_t)i * s->hsize);
    return h;
}
void vkt_out_array(int si, const void *h, uint32_t g, uint32_t n) {
    const VktStruct *s = &vkt_structs[si];
    if (s->plain) { if (h != GP(g)) memcpy(GP(g), h, (size_t)s->gsize * n); return; }
    for (uint32_t i = 0; i < n; i++) vkt_out(si, (const uint8_t *)h + (size_t)i * s->hsize, g + i * s->gsize);
}

/* ---------------------------------------------------------------- dispatchable handles */
static pthread_mutex_t hlock = PTHREAD_MUTEX_INITIALIZER;
typedef struct { void *host; uint32_t g; } HEnt;
static HEnt *hmap; static unsigned hcap;
static unsigned hslot(void *p) { return (unsigned)(((uintptr_t)p >> 4) * 2654435761u) & (hcap - 1); }
void *vkt_host(uint32_t g) { return g ? (void *)(uintptr_t)M8(g) : NULL; }
VktDisp *vkt_disp(uint32_t g) { return g ? (VktDisp *)(uintptr_t)M8(g + 8) : NULL; }
uint32_t vkt_guest_of(void *host) {
    if (!host) return 0;
    pthread_mutex_lock(&hlock);
    uint32_t r = 0;
    if (hcap) for (unsigned h = hslot(host); hmap[h].host; h = (h + 1) & (hcap - 1)) if (hmap[h].host == host) { r = hmap[h].g; break; }
    pthread_mutex_unlock(&hlock);
    return r;
}
uint32_t vkt_wrap(void *host, VktDisp *d) {
    if (!host) return 0;
    uint32_t g = vkt_guest_of(host);
    if (g) { if (d) M8(g + 8) = (uint64_t)(uintptr_t)d; return g; }
    g = g_malloc(16);
    M8(g) = (uint64_t)(uintptr_t)host; M8(g + 8) = (uint64_t)(uintptr_t)d;
    pthread_mutex_lock(&hlock);
    if (!hcap) { hcap = 1u << 16; hmap = calloc(hcap, sizeof *hmap); }
    unsigned h = hslot(host);
    while (hmap[h].host && hmap[h].host != (void *)1) h = (h + 1) & (hcap - 1);
    hmap[h].host = host; hmap[h].g = g;
    pthread_mutex_unlock(&hlock);
    return g;
}
void vkt_unwrap(uint32_t g) {
    void *host = vkt_host(g);
    if (!host) return;
    pthread_mutex_lock(&hlock);
    for (unsigned h = hslot(host); hmap[h].host; h = (h + 1) & (hcap - 1))
        if (hmap[h].host == host) { hmap[h].host = (void *)1; hmap[h].g = 0; break; }   /* tombstone */
    pthread_mutex_unlock(&hlock);
    g_free(g);
}
void **vkt_dh_array_in(uint32_t g, uint32_t n) {
    void **h = vkt_alloc(sizeof(void *) * (n ? n : 1));
    for (uint32_t i = 0; i < n; i++) h[i] = vkt_host(M4(g + 4 * i));
    return h;
}
void vkt_dh_array_out(void **h, uint32_t g, uint32_t n, VktDisp *parent) {
    for (uint32_t i = 0; i < n; i++) M4(g + 4 * i) = vkt_wrap(h[i], parent);
}

/* ---------------------------------------------------------------- host loader */
static PFN_vkGetInstanceProcAddr host_gipa;
static VktDisp gdisp;
static uint32_t host_api = VK_API_VERSION_1_1;
static void loader_init(void) {
    if (host_gipa) return;
#ifdef _WIN32
    HMODULE m = LoadLibraryA("vulkan-1.dll");
    if (m) host_gipa = (PFN_vkGetInstanceProcAddr)(void *)GetProcAddress(m, "vkGetInstanceProcAddr");
#else
    void *m = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
    if (m) host_gipa = (PFN_vkGetInstanceProcAddr)dlsym(m, "vkGetInstanceProcAddr");
#endif
    if (!host_gipa) { host_log("vkthunk: no host Vulkan loader"); return; }
    PFN_vkVoidFunction *t = (PFN_vkVoidFunction *)&gdisp;
    for (unsigned i = 0; i < vkt_ndisp; i++) t[i] = host_gipa(NULL, vkt_disp_names[i]);
    if (gdisp.vkEnumerateInstanceVersion) gdisp.vkEnumerateInstanceVersion(&host_api);
    host_log("vkthunk: host Vulkan %u.%u.%u", VK_API_VERSION_MAJOR(host_api), VK_API_VERSION_MINOR(host_api), VK_API_VERSION_PATCH(host_api));
}
static int disp_index(const char *name) {
    for (unsigned i = 0; i < vkt_ndisp; i++) if (!strcmp(vkt_disp_names[i], name)) return (int)i;
    return -1;
}

/* names the stand-in always provides */
static const char *const always[] = {
    "vkCreateWin32SurfaceKHR", "vkDestroySurfaceKHR", "vkGetPhysicalDeviceWin32PresentationSupportKHR",
    "vkGetPhysicalDeviceSurfaceSupportKHR", "vkGetPhysicalDeviceSurfaceCapabilitiesKHR", "vkGetPhysicalDeviceSurfaceFormatsKHR",
    "vkGetPhysicalDeviceSurfacePresentModesKHR", "vkGetPhysicalDeviceSurfaceCapabilities2KHR", "vkGetPhysicalDeviceSurfaceFormats2KHR",
    "vkCreateSwapchainKHR", "vkDestroySwapchainKHR", "vkGetSwapchainImagesKHR", "vkAcquireNextImageKHR", "vkQueuePresentKHR",
    "vkGetInstanceProcAddr", "vkGetDeviceProcAddr", "vkCreateInstance", "vkEnumerateInstanceExtensionProperties",
    "vkEnumerateInstanceLayerProperties", "vkEnumerateInstanceVersion", 0 };
static uint32_t proc_addr(VktDisp *d, const char *n) {
    int i = disp_index(n);
    if (i < 0) return 0;
    int ok = 0;
    for (const char *const *a = always; *a; a++) if (!strcmp(*a, n)) ok = 1;
    if (!ok) ok = d && ((PFN_vkVoidFunction *)d)[i] != NULL;
    return ok ? import_stub_for("VULKAN-1", n) : 0;
}
void vks_vkGetInstanceProcAddr(Cpu *c) {   /* (instance, name) */
    loader_init();
    VktDisp *d = ARG(0) ? vkt_disp(ARG(0)) : &gdisp;
    RET_STD(2, ARG(1) ? proc_addr(d, GP(ARG(1))) : 0);
}
void vks_vkGetDeviceProcAddr(Cpu *c) {   /* (device, name) */
    RET_STD(2, ARG(1) ? proc_addr(vkt_disp(ARG(0)), GP(ARG(1))) : 0);
}

/* ---------------------------------------------------------------- extensions */
static const char *const fake_inst_ext[] = { "VK_KHR_surface", "VK_KHR_win32_surface", "VK_KHR_get_surface_capabilities2", 0 };
static const uint32_t fake_inst_ver[] = { 25, 6, 1 };
static const char *const hide_inst_ext[] = { "VK_EXT_debug_utils", "VK_EXT_debug_report", "VK_EXT_surface_maintenance1",
    "VK_EXT_swapchain_colorspace", "VK_KHR_portability_enumeration", "VK_KHR_surface_protected_capabilities",
    "VK_KHR_get_display_properties2", "VK_KHR_display", "VK_EXT_direct_mode_display", "VK_EXT_headless_surface",
    "VK_KHR_surface_maintenance1", 0 };
static const char *const fake_dev_ext[] = { "VK_KHR_swapchain", 0 };
static const uint32_t fake_dev_ver[] = { 70 };
static const char *const hide_dev_ext[] = { "VK_EXT_full_screen_exclusive", "VK_KHR_present_id", "VK_KHR_present_wait",
    "VK_KHR_present_id2", "VK_KHR_present_wait2", "VK_EXT_swapchain_maintenance1", "VK_KHR_swapchain_maintenance1",
    "VK_NV_low_latency2", "VK_EXT_hdr_metadata", "VK_KHR_incremental_present", "VK_GOOGLE_display_timing",
    "VK_EXT_external_memory_host", "VK_AMD_anti_lag", "VK_KHR_display_swapchain", "VK_EXT_display_control",
    "VK_KHR_shared_presentable_image", "VK_EXT_present_mode_fifo_latest_ready", "VK_KHR_present_mode_fifo_latest_ready", 0 };
static int in_list(const char *const *l, const char *n) { for (; *l; l++) if (!strcmp(*l, n)) return 1; return 0; }
static int ext_hidden(const char *n, int dev) {
    if (in_list(vkt_bad_exts, n)) return 1;
    return dev ? (in_list(hide_dev_ext, n) || in_list(fake_dev_ext, n)) : (in_list(hide_inst_ext, n) || in_list(fake_inst_ext, n));
}
/* two-call enumeration into guest VkExtensionProperties[] (260 bytes each, same layout) */
static uint32_t ext_list_out(VkExtensionProperties *host, uint32_t nh, const char *const *fake, const uint32_t *fv, int dev, uint32_t gcount, uint32_t garr) {
    VkExtensionProperties *all = vkt_alloc(sizeof *all * (nh + 8)); uint32_t n = 0;
    for (uint32_t i = 0; i < nh; i++) if (!ext_hidden(host[i].extensionName, dev)) all[n++] = host[i];
    for (unsigned i = 0; fake[i]; i++) { snprintf(all[n].extensionName, sizeof all[n].extensionName, "%s", fake[i]); all[n++].specVersion = fv[i]; }
    if (!garr) { M4(gcount) = n; return VK_SUCCESS; }
    uint32_t cap = M4(gcount), k = cap < n ? cap : n;
    memcpy(GP(garr), all, sizeof *all * k);
    M4(gcount) = k;
    return k < n ? VK_INCOMPLETE : VK_SUCCESS;
}
void vks_vkEnumerateInstanceExtensionProperties(Cpu *c) {   /* (layer, *count, props) */
    loader_init(); vkt_arena_reset();
    if (ARG(0)) { M4(ARG(1)) = 0; RET_STD(3, (uint32_t)VK_ERROR_LAYER_NOT_PRESENT); }
    uint32_t n = 0; VkExtensionProperties *h = NULL;
    if (gdisp.vkEnumerateInstanceExtensionProperties) {
        gdisp.vkEnumerateInstanceExtensionProperties(NULL, &n, NULL);
        h = vkt_alloc(sizeof *h * (n + 1));
        gdisp.vkEnumerateInstanceExtensionProperties(NULL, &n, h);
    }
    RET_STD(3, ext_list_out(h, n, fake_inst_ext, fake_inst_ver, 0, ARG(1), ARG(2)));
}
void vks_vkEnumerateDeviceExtensionProperties(Cpu *c) {   /* (physdev, layer, *count, props) */
    vkt_arena_reset();
    VktDisp *d = vkt_disp(ARG(0)); VkPhysicalDevice pd = vkt_host(ARG(0));
    if (ARG(1)) { M4(ARG(2)) = 0; RET_STD(4, (uint32_t)VK_ERROR_LAYER_NOT_PRESENT); }
    uint32_t n = 0;
    d->vkEnumerateDeviceExtensionProperties(pd, NULL, &n, NULL);
    VkExtensionProperties *h = vkt_alloc(sizeof *h * (n + 1));
    d->vkEnumerateDeviceExtensionProperties(pd, NULL, &n, h);
    RET_STD(4, ext_list_out(h, n, fake_dev_ext, fake_dev_ver, 1, ARG(2), ARG(3)));
}
void vks_vkEnumerateInstanceLayerProperties(Cpu *c) { M4(ARG(0)) = 0; RET_STD(2, VK_SUCCESS); }
void vks_vkEnumerateInstanceVersion(Cpu *c) { loader_init(); M4(ARG(0)) = host_api; RET_STD(1, VK_SUCCESS); }

static int name_in(const char **l, uint32_t n, const char *s) { for (uint32_t i = 0; i < n; i++) if (!strcmp(l[i], s)) return 1; return 0; }
/* the guest's extension names minus faked/hidden ones, plus `extra` and the VR runtime's list
 * (space separated, only those in `avail`) */
static const char **filter_names(const char *const *in, uint32_t n, int dev, uint32_t *out_n, const char *extra,
                                 const char *vr, const VkExtensionProperties *avail, uint32_t navail) {
    const char **o = vkt_alloc(sizeof(char *) * (n + 66)); uint32_t k = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (!in[i]) continue;
        if (dev ? (in_list(fake_dev_ext, in[i]) || in_list(hide_dev_ext, in[i])) : (in_list(fake_inst_ext, in[i]) || in_list(hide_inst_ext, in[i]))) continue;
        if (!name_in(o, k, in[i])) o[k++] = in[i];
    }
    if (extra && !name_in(o, k, extra)) o[k++] = extra;
    if (vr) {
        char *buf = vkt_alloc(strlen(vr) + 1); strcpy(buf, vr);
        for (char *t = buf, *e; *t && k < n + 64; t = e) {
            while (*t == ' ') t++;
            if (!*t) break;
            for (e = t; *e && *e != ' '; e++) ;
            if (*e) *e++ = 0;
            int ok = 0;
            for (uint32_t i = 0; i < navail; i++) if (!strcmp(avail[i].extensionName, t)) ok = 1;
            if (!ok) { host_log("vkthunk: the VR runtime wants %s, which the driver lacks", t); continue; }
            if (!name_in(o, k, t)) o[k++] = t;
        }
    }
    *out_n = k; return o;
}

/* ---------------------------------------------------------------- instance / device */
static VkInstance last_instance;
#ifdef _WIN32
/* Windows has only VK_EXT_external_memory_host to put GPU memory in the guest window, and a
 * driver cannot import into every host-visible type: NVIDIA's DEVICE_LOCAL|HOST_VISIBLE types
 * (resizable BAR heap) give importable bits 0xaa without them. The guest is shown those types
 * as device-local only, so it never maps them. (Android moves the driver's own mapping instead.) */
static PFN_vkGetPhysicalDeviceMemoryProperties real_gpdmp;
static PFN_vkGetPhysicalDeviceMemoryProperties2 real_gpdmp2;
static void strip_bar(VkPhysicalDeviceMemoryProperties *mp) {
    const VkMemoryPropertyFlags hv = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    for (uint32_t i = 0; i < mp->memoryTypeCount; i++)
        if ((mp->memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) && (mp->memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT))
            mp->memoryTypes[i].propertyFlags &= ~hv;
}
static void VKAPI_CALL w_gpdmp(VkPhysicalDevice pd, VkPhysicalDeviceMemoryProperties *mp) { real_gpdmp(pd, mp); strip_bar(mp); }
static void VKAPI_CALL w_gpdmp2(VkPhysicalDevice pd, VkPhysicalDeviceMemoryProperties2 *mp) { real_gpdmp2(pd, mp); strip_bar(&mp->memoryProperties); }
#endif
#ifdef __ANDROID__
/* Quest (no external_memory_host): an AHardwareBuffer can back only the uncached host-visible type
 * (Adreno: type 3 HOST_VISIBLE|COHERENT; the HOST_CACHED types 2 and 4 give AHB bits 0xa without
 * them). The cached host-visible types are shown as device-local only, so DXVK maps type 3. */
static PFN_vkGetPhysicalDeviceMemoryProperties real_gpdmp;
static PFN_vkGetPhysicalDeviceMemoryProperties2 real_gpdmp2;
static PFN_vkEnumerateDeviceExtensionProperties real_edep;
static int has_emh(VkPhysicalDevice pd) {
    static VkPhysicalDevice cpd; static int cv = -1;
    if (pd == cpd && cv >= 0) return cv;
    uint32_t n = 0; real_edep(pd, NULL, &n, NULL);
    VkExtensionProperties *ep = calloc(n + 1, sizeof *ep); real_edep(pd, NULL, &n, ep);
    int v = 0; for (uint32_t i = 0; i < n; i++) if (!strcmp(ep[i].extensionName, "VK_EXT_external_memory_host")) v = 1;
    free(ep); cpd = pd; cv = v; return v;
}
static void strip_cached(VkPhysicalDevice pd, VkPhysicalDeviceMemoryProperties *mp) {
    /* off (headset run 13): Adreno buffers take only types 0 and 4 (memoryTypeBits 0x11), so the
     * cached type 4 must stay host-visible; it is mapped through the driver's KGSL descriptor
     * (move_map). Kept for L4D2_STRIP_CACHED=1. */
    { static int on = -1; if (on < 0) { const char *e = getenv("L4D2_STRIP_CACHED"); on = e && *e == '1'; } if (!on) return; }
    if (has_emh(pd)) return;
    const VkMemoryPropertyFlags hv = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    int plain = 0;
    for (uint32_t i = 0; i < mp->memoryTypeCount; i++)
        if ((mp->memoryTypes[i].propertyFlags & hv) == (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) plain = 1;
    if (!plain) return;
    for (uint32_t i = 0; i < mp->memoryTypeCount; i++)
        if ((mp->memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) && (mp->memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT))
            mp->memoryTypes[i].propertyFlags &= ~hv;
    /* DXVK's D3D9 staging and system-memory buffers ask for HOST_VISIBLE|COHERENT|CACHED with no
     * fallback (headset run 6: a null allocation, crash in DxvkBuffer::assignStorage). The plain
     * coherent type is told CACHED as well: that is only a speed hint, the memory stays coherent. */
    for (uint32_t i = 0; i < mp->memoryTypeCount; i++)
        if ((mp->memoryTypes[i].propertyFlags & hv) == (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
            mp->memoryTypes[i].propertyFlags |= VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
}
static void VKAPI_CALL w_gpdmp(VkPhysicalDevice pd, VkPhysicalDeviceMemoryProperties *mp) { real_gpdmp(pd, mp); strip_cached(pd, mp); }
static void VKAPI_CALL w_gpdmp2(VkPhysicalDevice pd, VkPhysicalDeviceMemoryProperties2 *mp) { real_gpdmp2(pd, mp); strip_cached(pd, &mp->memoryProperties); }
#endif
pthread_mutex_t g_vk_queue_lock = PTHREAD_MUTEX_INITIALIZER;   /* every host queue use (VR backend too) */
void vks_vkCreateInstance(Cpu *c) {   /* (createInfo, alloc, *instance) */
    loader_init(); vkt_arena_reset();
    if (!host_gipa) RET_STD(3, (uint32_t)VK_ERROR_INITIALIZATION_FAILED);
    static int si = -1; if (si < 0) si = vkt_struct_index("VkInstanceCreateInfo");
    VkInstanceCreateInfo *ci = vkt_in_array(si, ARG(0), 1);
    uint32_t na = 0; gdisp.vkEnumerateInstanceExtensionProperties(NULL, &na, NULL);
    VkExtensionProperties *av = vkt_alloc(sizeof *av * (na + 1)); gdisp.vkEnumerateInstanceExtensionProperties(NULL, &na, av);
    uint32_t n; ci->ppEnabledExtensionNames = filter_names(ci->ppEnabledExtensionNames, ci->enabledExtensionCount, 0, &n, NULL,
                                                           vrb_vk_instance_exts(), av, na);
    ci->enabledExtensionCount = n;
    ci->enabledLayerCount = 0; ci->ppEnabledLayerNames = NULL;
    if (ci->pApplicationInfo && ci->pApplicationInfo->apiVersion > host_api) ((VkApplicationInfo *)ci->pApplicationInfo)->apiVersion = host_api;
    VkInstance inst = NULL;
    VkResult r = gdisp.vkCreateInstance(ci, NULL, &inst);
    host_log("vkthunk: vkCreateInstance -> %d (%u extensions)", r, n);
    if (r == VK_SUCCESS) {
        VktDisp *d = calloc(1, sizeof *d);
        PFN_vkVoidFunction *t = (PFN_vkVoidFunction *)d;
        for (unsigned i = 0; i < vkt_ndisp; i++) {
            t[i] = host_gipa(inst, vkt_disp_names[i]);
            for (const char *const *sfx = (const char *const[]){ "KHR", "EXT", 0 }; !t[i] && *sfx; sfx++) {
                char alias[128]; snprintf(alias, sizeof alias, "%s%s", vkt_disp_names[i], *sfx);
                t[i] = host_gipa(inst, alias);
            }
        }
        { extern void vk13emu_instance(VktDisp *d); vk13emu_instance(d); }   /* Vulkan 1.3 on 1.1 devices (vk13emu.c) */
#ifdef __ANDROID__
        real_edep = d->vkEnumerateDeviceExtensionProperties;
#endif
#if defined(_WIN32) || defined(__ANDROID__)
        real_gpdmp = d->vkGetPhysicalDeviceMemoryProperties; d->vkGetPhysicalDeviceMemoryProperties = w_gpdmp;
        real_gpdmp2 = d->vkGetPhysicalDeviceMemoryProperties2; if (real_gpdmp2) d->vkGetPhysicalDeviceMemoryProperties2 = w_gpdmp2;
#endif
        M4(ARG(2)) = vkt_wrap(inst, d);
        last_instance = inst;
    }
    RET_STD(3, (uint32_t)r);
}
void vks_vkDestroyInstance(Cpu *c) {   /* (instance, alloc) */
    if (ARG(0)) { vkt_disp(ARG(0))->vkDestroyInstance(vkt_host(ARG(0)), NULL); vkt_unwrap(ARG(0)); }
    RET_STD(2, 0);
}

typedef struct {
    VkDevice dev; VkPhysicalDevice pd; VktDisp *d;
    VkPhysicalDeviceMemoryProperties mp;
    int emh; VkDeviceSize emh_align;
    PFN_vkGetMemoryHostPointerPropertiesEXT get_hpp;
#ifdef __ANDROID__
    int ahb; PFN_vkGetAndroidHardwareBufferPropertiesANDROID get_ahbp;   /* AHardwareBuffer route */
    PFN_vkGetMemoryFdKHR get_mfd;                                         /* exported memory, mmap of its fd */
    PFN_vkGetMemoryAndroidHardwareBufferANDROID get_mahb;
#endif
} DevState;
static DevState devs[8]; static unsigned ndevs;
static DevState *dev_of(VkDevice d) { for (unsigned i = 0; i < ndevs; i++) if (devs[i].dev == d) return &devs[i]; return NULL; }

void vks_vkCreateDevice(Cpu *c) {   /* (physdev, createInfo, alloc, *device) */
    vkt_arena_reset();
    VktDisp *id = vkt_disp(ARG(0)); VkPhysicalDevice pd = vkt_host(ARG(0));
    static int si = -1; if (si < 0) si = vkt_struct_index("VkDeviceCreateInfo");
    VkDeviceCreateInfo *ci = vkt_in_array(si, ARG(1), 1);
    /* does the host have VK_EXT_external_memory_host? (guest-window mapping) */
    uint32_t n = 0; id->vkEnumerateDeviceExtensionProperties(pd, NULL, &n, NULL);
    VkExtensionProperties *ep = vkt_alloc(sizeof *ep * (n + 1)); id->vkEnumerateDeviceExtensionProperties(pd, NULL, &n, ep);
    int emh = 0; for (uint32_t i = 0; i < n; i++) if (!strcmp(ep[i].extensionName, "VK_EXT_external_memory_host")) emh = 1;
    const char *vrx = vrb_vk_device_exts();
#ifdef __ANDROID__
    /* no external_memory_host (Quest): host-visible memory comes from AHardwareBuffers whose
     * dma-buf is mapped into the guest window (ahb_alloc) */
    int ahb = 0;
    if (!emh) {
        int a1 = 0, a2 = 0;
        for (uint32_t i = 0; i < n; i++) {
            if (!strcmp(ep[i].extensionName, "VK_ANDROID_external_memory_android_hardware_buffer")) a1 = 1;
            if (!strcmp(ep[i].extensionName, "VK_EXT_queue_family_foreign")) a2 = 1;
        }
        ahb = a1 && a2;
        if (ahb) {
            char *x = vkt_alloc(strlen(vrx ? vrx : "") + 128);
            sprintf(x, "%s VK_ANDROID_external_memory_android_hardware_buffer VK_EXT_queue_family_foreign", vrx ? vrx : "");
            vrx = x;
        }
    }
#endif
    uint32_t k; ci->ppEnabledExtensionNames = filter_names(ci->ppEnabledExtensionNames, ci->enabledExtensionCount, 1, &k, emh ? "VK_EXT_external_memory_host" : NULL,
                                                           vrx, ep, n);
    ci->enabledExtensionCount = k;
    ci->enabledLayerCount = 0; ci->ppEnabledLayerNames = NULL;
    extern int vk13emu_active(VkPhysicalDevice pd); extern void vk13emu_device_info(VkPhysicalDevice pd, VkDeviceCreateInfo *ci);
    extern void vk13emu_device(VktDisp *d, VkDevice dev);
    int emu = vk13emu_active(pd);
    if (emu) { vk13emu_device_info(pd, ci); k = ci->enabledExtensionCount; }
    VkDevice dev = NULL;
#ifdef __ANDROID__
    {   /* L4D2_WARP=4: a second, more important queue for the headset's steady loop (vr_steady.inl) */
        extern int vrb_queue2; const char *wq = getenv("L4D2_WARP"); static const float pri[2] = { 0.3f, 1.0f };
        if (wq && atoi(wq) == 4) {
            uint32_t nf = 0; id->vkGetPhysicalDeviceQueueFamilyProperties(pd, &nf, NULL);
            VkQueueFamilyProperties *fp = vkt_alloc(sizeof *fp * (nf + 1)); id->vkGetPhysicalDeviceQueueFamilyProperties(pd, &nf, fp);
            VkDeviceQueueCreateInfo *q = (VkDeviceQueueCreateInfo *)ci->pQueueCreateInfos;
            if (ci->queueCreateInfoCount && q[0].queueCount == 1 && q[0].queueFamilyIndex < nf && fp[q[0].queueFamilyIndex].queueCount > 1
                && (fp[q[0].queueFamilyIndex].queueFlags & VK_QUEUE_GRAPHICS_BIT)) { q[0].queueCount = 2; q[0].pQueuePriorities = pri; vrb_queue2 = 1; }
            host_log("vkthunk: second queue: %s (family has %u)", vrb_queue2 ? "yes" : "no", nf ? fp[0].queueCount : 0);
        }
    }
#endif
    VkResult r = id->vkCreateDevice(pd, ci, NULL, &dev);
    host_log("vkthunk: vkCreateDevice -> %d (%u extensions, external_memory_host %s)", r, k, emh ? "yes" : "NO");
    if (r == VK_SUCCESS && emu) {
        /* DXVK's adapter check needs shaderOutputViewportIndex/Layer, so vk13emu reports them;
         * without VK_EXT_shader_viewport_index_layer (Quest) DXVK must still take its
         * geometry-shader path for layered meta copies. DXVK copies enabledFeatures into the
         * device only after vkCreateDevice returns (dxvk_adapter.cpp 548), so clear them in the
         * guest's VkPhysicalDeviceVulkan12Features (guest offsets 184/188). */
        int vil = 0; for (uint32_t i = 0; i < n; i++) if (!strcmp(ep[i].extensionName, "VK_EXT_shader_viewport_index_layer")) vil = 1;
        if (!vil) for (uint32_t g = M4(ARG(1) + 4), hops = 0; g && hops < 64; g = M4(g + 4), hops++)
            if (M4(g) == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES) {
                M4(g + 184) = 0; M4(g + 188) = 0;
                host_log("vkthunk: no shader_viewport_index_layer: guest told shaderOutputLayer = 0");
            }
    }
    if (r == VK_SUCCESS) {
        VktDisp *d = malloc(sizeof *d); memcpy(d, id, sizeof *d);
        PFN_vkVoidFunction *t = (PFN_vkVoidFunction *)d;
        for (unsigned i = 0; i < vkt_ndisp; i++) {
            PFN_vkVoidFunction f = id->vkGetDeviceProcAddr(dev, vkt_disp_names[i]);
            /* an older driver (Quest: maybe Vulkan 1.1) has core 1.2/1.3 commands only under
             * their extension names (vkCmdBeginRendering -> vkCmdBeginRenderingKHR) */
            for (const char *const *sfx = (const char *const[]){ "KHR", "EXT", 0 }; !f && *sfx; sfx++) {
                char alias[128]; snprintf(alias, sizeof alias, "%s%s", vkt_disp_names[i], *sfx);
                f = id->vkGetDeviceProcAddr(dev, alias);
            }
            if (f) t[i] = f;
        }
        if (emu) vk13emu_device(d, dev);
        if (ndevs < 8) {
            DevState *s = &devs[ndevs++]; memset(s, 0, sizeof *s);
            s->dev = dev; s->pd = pd; s->d = d; s->emh = emh;
#ifdef __ANDROID__
            s->ahb = ahb;
            if (ahb) s->get_ahbp = (PFN_vkGetAndroidHardwareBufferPropertiesANDROID)id->vkGetDeviceProcAddr(dev, "vkGetAndroidHardwareBufferPropertiesANDROID");
            if (!s->get_ahbp) s->ahb = 0;
            s->get_mfd = (PFN_vkGetMemoryFdKHR)id->vkGetDeviceProcAddr(dev, "vkGetMemoryFdKHR");
            s->get_mahb = (PFN_vkGetMemoryAndroidHardwareBufferANDROID)id->vkGetDeviceProcAddr(dev, "vkGetMemoryAndroidHardwareBufferANDROID");
            host_log("vkthunk: memory export: fd %s, AHardwareBuffer %s", s->get_mfd ? "yes" : "no", s->get_mahb ? "yes" : "no");
            host_log("vkthunk: host-visible memory through AHardwareBuffers: %s", s->ahb ? "yes" : "no");
#endif
            id->vkGetPhysicalDeviceMemoryProperties(pd, &s->mp);
            for (uint32_t i = 0; i < s->mp.memoryTypeCount; i++)
                host_log("vkthunk: memory type %u: heap %u flags %x", i, s->mp.memoryTypes[i].heapIndex, s->mp.memoryTypes[i].propertyFlags);
            if (emh) {
                VkPhysicalDeviceExternalMemoryHostPropertiesEXT hp = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT };
                VkPhysicalDeviceProperties2 p2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &hp };
                id->vkGetPhysicalDeviceProperties2(pd, &p2);
                s->emh_align = hp.minImportedHostPointerAlignment ? hp.minImportedHostPointerAlignment : 4096;
                s->get_hpp = (PFN_vkGetMemoryHostPointerPropertiesEXT)id->vkGetDeviceProcAddr(dev, "vkGetMemoryHostPointerPropertiesEXT");
            }
        }
        M4(ARG(3)) = vkt_wrap(dev, d);
        /* the VR runtime renders with DXVK's graphics queue: the first family asked for that has graphics */
        uint32_t nq = 0; id->vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, NULL);
        VkQueueFamilyProperties *qp = vkt_alloc(sizeof *qp * (nq + 1)); id->vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qp);
        uint32_t qf = 0;
        for (uint32_t i = ci->queueCreateInfoCount; i-- > 0; ) {
            uint32_t f = ci->pQueueCreateInfos[i].queueFamilyIndex;
            if (f < nq && (qp[f].queueFlags & VK_QUEUE_GRAPHICS_BIT)) qf = f;
        }
        vrb_vk_device(last_instance, pd, dev, qf);
    }
    RET_STD(4, (uint32_t)r);
}
void vks_vkDestroyDevice(Cpu *c) {   /* (device, alloc) */
    if (ARG(0)) {
        VkDevice dev = vkt_host(ARG(0));
        vkt_disp(ARG(0))->vkDestroyDevice(dev, NULL);
        for (unsigned i = 0; i < ndevs; i++) if (devs[i].dev == dev) devs[i] = devs[--ndevs];
        vkt_unwrap(ARG(0));
    }
    RET_STD(2, 0);
}

/* ---------------------------------------------------------------- memory in the guest window */
typedef struct { uint64_t mem; uint32_t g, size; } Mapped;
static Mapped maps[8192]; static unsigned nmaps;
static pthread_mutex_t memlock = PTHREAD_MUTEX_INITIALIZER;
static Mapped *map_of(uint64_t mem) { for (unsigned i = 0; i < nmaps; i++) if (maps[i].mem == mem) return &maps[i]; return NULL; }
#ifndef _WIN32
#include <sys/mman.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
/* how: 0 moved (mremap), 1 a second mapping of the same pages (the driver keeps its own) */
typedef struct { uint64_t mem; void *host; uint32_t g, size; int how; } Moved;
static Moved moved[8192]; static unsigned nmoved;
static Moved *moved_of(uint64_t mem) { for (unsigned i = 0; i < nmoved; i++) if (moved[i].mem == mem) return &moved[i]; return NULL; }
#endif
#ifdef __ANDROID__
/* Quest: KGSL will not move or duplicate its CPU mappings (mremap EINVAL/EFAULT, second mmap EINVAL),
 * so host-visible memory is an AHardwareBuffer (BLOB) imported into Vulkan, and its dma-buf is
 * mapped at a guest address of our choosing (dma-buf mmap takes MAP_FIXED). */
typedef struct { uint64_t mem; AHardwareBuffer *ab; uint32_t g, size; } Ahb;
static Ahb ahbs[8192]; static unsigned nahbs;
/* the buffer fd behind an AHardwareBuffer: its native handle sent over a socket pair */
static int ahb_fd(AHardwareBuffer *ab) {
    int sv[2]; if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv)) return -1;
    int fd = -1;
    if (AHardwareBuffer_sendHandleToUnixSocket(ab, sv[0]) == 0) {
        char data[4096]; char cbuf[CMSG_SPACE(sizeof(int) * 32)];
        struct iovec io = { data, sizeof data };
        struct msghdr m = { 0 }; m.msg_iov = &io; m.msg_iovlen = 1; m.msg_control = cbuf; m.msg_controllen = sizeof cbuf;
        if (recvmsg(sv[1], &m, MSG_CMSG_CLOEXEC) >= 0)
            for (struct cmsghdr *h = CMSG_FIRSTHDR(&m); h; h = CMSG_NXTHDR(&m, h))
                if (h->cmsg_level == SOL_SOCKET && h->cmsg_type == SCM_RIGHTS) {
                    int nf = (int)((h->cmsg_len - CMSG_LEN(0)) / sizeof(int)); int *fds = (int *)CMSG_DATA(h);
                    for (int i = 0; i < nf; i++) { if (fd < 0) fd = fds[i]; else close(fds[i]); }   /* [0] = the buffer */
                }
    }
    close(sv[0]); close(sv[1]);
    return fd;
}
#endif
#define ARG64(i) ((uint64_t)ARG(i) | (uint64_t)ARG((i) + 1) << 32)
extern int g_vfree(uint32_t addr, uint32_t size, uint32_t type, uint32_t *err);

void vks_vkAllocateMemory(Cpu *c) {   /* (device, info, alloc, *memory) */
    vkt_arena_reset();
    VkDevice dev = vkt_host(ARG(0)); VktDisp *d = vkt_disp(ARG(0)); DevState *s = dev_of(dev);
    static int si = -1; if (si < 0) si = vkt_struct_index("VkMemoryAllocateInfo");
    VkMemoryAllocateInfo *ai = vkt_in_array(si, ARG(1), 1);
    uint32_t type = ai->memoryTypeIndex, g = 0, gsize = 0;
    int hv = s && type < s->mp.memoryTypeCount && (s->mp.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    { static int said; if (said++ < 12) host_log("vkthunk: vkAllocateMemory type %u size %llu%s", type, (unsigned long long)ai->allocationSize, hv ? " (host-visible)" : ""); }
    VkImportMemoryHostPointerInfoEXT imp = { VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT };
    if (hv && s->emh) {
        VkDeviceSize al = s->emh_align > 65536 ? s->emh_align : 65536;
        VkDeviceSize sz = (ai->allocationSize + al - 1) / al * al;
        if (sz >= 0xF0000000ull || !(g = g_valloc(0, (uint32_t)sz, 1))) RET_STD(4, (uint32_t)VK_ERROR_OUT_OF_HOST_MEMORY);
        gsize = (uint32_t)sz;
        VkMemoryHostPointerPropertiesEXT hpp = { VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT };
        if (s->get_hpp) s->get_hpp(dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, GP(g), &hpp);
        if (!(hpp.memoryTypeBits & (1u << type))) {
            static int said; if (said++ < 4) {
                host_log("vkthunk: memory type %u cannot import host memory (bits %x), size %llu", type, hpp.memoryTypeBits, (unsigned long long)ai->allocationSize);
                for (const VkBaseInStructure *q = ai->pNext; q; q = q->pNext) host_log("  chain: sType %d at %p", (int)q->sType, (void *)q);
            }
            g_vfree(g, 0, 0x8000, NULL); g = 0;
        } else {
            /* host-pointer imports cannot be dedicated allocations: drop that from the chain */
            VkBaseOutStructure **pp = (VkBaseOutStructure **)&ai->pNext;
            while (*pp) { if ((*pp)->sType == VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO) *pp = (*pp)->pNext; else pp = &(*pp)->pNext; }
            imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
            imp.pHostPointer = GP(g); imp.pNext = ai->pNext; ai->pNext = &imp; ai->allocationSize = sz;
        }
    }
#ifdef __ANDROID__
    AHardwareBuffer *ab = NULL;
    if (hv && !g && s->ahb) {
        int ded_image = 0;
        for (const VkBaseInStructure *q = ai->pNext; q; q = q->pNext)
            if (q->sType == VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO && ((const VkMemoryDedicatedAllocateInfo *)q)->image) ded_image = 1;
        VkDeviceSize sz = (ai->allocationSize + 65535) & ~(VkDeviceSize)65535;
        AHardwareBuffer_Desc desc = { (uint32_t)sz, 1, 1, AHARDWAREBUFFER_FORMAT_BLOB,
            AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN | AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN | AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER, 0, 0, 0 };
        static int said;
        if (!ded_image && sz < 0xF0000000ull && AHardwareBuffer_allocate(&desc, &ab) == 0) {
            VkAndroidHardwareBufferPropertiesANDROID pr = { VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID };
            if (s->get_ahbp(dev, ab, &pr) != VK_SUCCESS || !(pr.memoryTypeBits & (1u << type)) || pr.allocationSize > 0xF0000000ull) {
                if (said++ < 8) host_log("vkthunk: AHardwareBuffer cannot back memory type %u (bits %x), size %llu", type, pr.memoryTypeBits, (unsigned long long)ai->allocationSize);
                AHardwareBuffer_release(ab); ab = NULL;
            } else {
                uint32_t gs = (uint32_t)((pr.allocationSize + 4095) & ~4095ull);
                if (!(g = g_valloc(0, gs, 1))) { AHardwareBuffer_release(ab); ab = NULL; RET_STD(4, (uint32_t)VK_ERROR_OUT_OF_HOST_MEMORY); }
                gsize = gs;
                VkImportAndroidHardwareBufferInfoANDROID *imp2 = vkt_alloc(sizeof *imp2);
                memset(imp2, 0, sizeof *imp2);
                imp2->sType = VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID; imp2->buffer = ab;
                imp2->pNext = ai->pNext; ai->pNext = imp2; ai->allocationSize = pr.allocationSize;
            }
        } else if (said++ < 8) host_log("vkthunk: no AHardwareBuffer for memory type %u, size %llu%s", type, (unsigned long long)ai->allocationSize, ded_image ? " (dedicated image)" : "");
    }
#endif
    VkDeviceMemory mem = VK_NULL_HANDLE;
#ifdef __ANDROID__
    /* host-visible memory no AHardwareBuffer can back (Adreno: buffers live only in the cached type 4):
     * allocate it exportable and map the exported dma-buf into the guest window. KGSL's own mapping
     * cannot be moved or mapped twice. Opaque fd first, then an exported AHardwareBuffer. */
    VkExportMemoryAllocateInfo exp = { VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO };
    int expk = 0; const void *exp_next = ai->pNext;
    VkResult r = VK_ERROR_UNKNOWN;
    if (hv && !g && !ab && (s->get_mfd || s->get_mahb)) {
        static int said;
        /* Quest 2: the opaque fd export gives no fd (-1); the AHardwareBuffer export maps. So that goes first. */
        for (int k = s->get_mahb ? 2 : 1; k >= 1 && !expk; k--) {
            if (k == 1 && !s->get_mfd) break;
            exp.handleTypes = k == 1 ? VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT : VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID;
            exp.pNext = exp_next; ai->pNext = &exp;
            r = d->vkAllocateMemory(dev, ai, NULL, &mem);
            ai->pNext = exp_next;
            if (r != VK_SUCCESS) { if (said++ < 6) host_log("vkthunk: exportable (%s) memory type %u failed %d", k == 1 ? "fd" : "AHardwareBuffer", type, r); continue; }
            int fd = -1;
            if (k == 1) {
                VkMemoryGetFdInfoKHR gi = { VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR, NULL, mem, VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT };
                if (s->get_mfd(dev, &gi, &fd) != VK_SUCCESS) fd = -1;
            } else {
                VkMemoryGetAndroidHardwareBufferInfoANDROID gi = { VK_STRUCTURE_TYPE_MEMORY_GET_ANDROID_HARDWARE_BUFFER_INFO_ANDROID, NULL, mem };
                AHardwareBuffer *eb = NULL;
                if (s->get_mahb(dev, &gi, &eb) == VK_SUCCESS && eb) { fd = ahb_fd(eb); AHardwareBuffer_release(eb); }
            }
            uint32_t gs = (uint32_t)((ai->allocationSize + 4095) & ~4095ull), gg = 0;
            int ok = 0, e = 0;
            if (fd >= 0 && ai->allocationSize < 0xF0000000ull && (gg = g_valloc(0, gs, 1))) {
                ok = mmap(GP(gg), gs, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0) != MAP_FAILED; e = errno;
                if (!ok) { mmap(GP(gg), gs, PROT_NONE, MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0); g_vfree(gg, 0, 0x8000, NULL); gg = 0; }
            }
            if (fd >= 0) close(fd);
            if (!ok) {
                if (said++ < 6) host_log("vkthunk: exported (%s) memory type %u: fd %d, mmap errno %d", k == 1 ? "fd" : "AHardwareBuffer", type, fd, e);
                d->vkFreeMemory(dev, mem, NULL); mem = VK_NULL_HANDLE; r = VK_ERROR_UNKNOWN; continue;
            }
            expk = k; g = gg; gsize = gs;
            pthread_mutex_lock(&memlock);
            if (nahbs < 8192) { ahbs[nahbs].mem = (uint64_t)mem; ahbs[nahbs].ab = NULL; ahbs[nahbs].g = g; ahbs[nahbs++].size = gsize; }
            pthread_mutex_unlock(&memlock);
            static int first[3]; if (!first[k]++) host_log("vkthunk: first exported (%s) memory mapped at guest %08x (%u bytes, type %u)", k == 1 ? "fd" : "AHardwareBuffer", g, gsize, type);
        }
    }
    if (!expk) r = d->vkAllocateMemory(dev, ai, NULL, &mem);
#else
    VkResult r = d->vkAllocateMemory(dev, ai, NULL, &mem);
#endif
#ifdef __ANDROID__
    if (ab) {
        int ok = 0;
        if (r == VK_SUCCESS) {
            int fd = ahb_fd(ab);
            if (fd >= 0) {
                ok = mmap(GP(g), gsize, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0) != MAP_FAILED;
                if (!ok) { static int said; if (said++ < 4) host_log("vkthunk: mmap of the AHardwareBuffer failed (errno %d, size %u)", errno, gsize); }
                close(fd);
            }
            if (!ok) { d->vkFreeMemory(dev, mem, NULL); r = VK_ERROR_OUT_OF_DEVICE_MEMORY; }
        }
        if (ok) {
            pthread_mutex_lock(&memlock);
            if (nahbs < 8192) { ahbs[nahbs].mem = (uint64_t)mem; ahbs[nahbs].ab = ab; ahbs[nahbs].g = g; ahbs[nahbs++].size = gsize; }
            pthread_mutex_unlock(&memlock);
            static int said; if (!said++) host_log("vkthunk: first AHardwareBuffer memory mapped at guest %08x (%u bytes)", g, gsize);
        } else {
            AHardwareBuffer_release(ab);
            g_vfree(g, 0, 0x8000, NULL); g = 0;
        }
    }
#endif
    if (r != VK_SUCCESS) {
        static int said; if (said++ < 16) host_log("vkthunk: vkAllocateMemory failed %d: type %u, size %llu%s", r, type, (unsigned long long)ai->allocationSize,
#ifdef __ANDROID__
            ab ? " (AHardwareBuffer import)" :
#endif
            "");
    }
    if (r == VK_SUCCESS) {
        M8(ARG(3)) = (uint64_t)mem;
#ifndef _WIN32
        if (hv && !g) {   /* mapped later by moving the driver's mapping (move_map) */
            pthread_mutex_lock(&memlock);
            if (nmoved < 8192) { moved[nmoved].mem = (uint64_t)mem; moved[nmoved].host = NULL; moved[nmoved].g = 0; moved[nmoved].how = 0;
                                 moved[nmoved++].size = (uint32_t)ai->allocationSize; }
            pthread_mutex_unlock(&memlock);
        }
#endif
        if (g) {
            pthread_mutex_lock(&memlock);
            if (nmaps < 8192) { maps[nmaps].mem = (uint64_t)mem; maps[nmaps].g = g; maps[nmaps++].size = gsize; }
            pthread_mutex_unlock(&memlock);
        }
    } else if (g) g_vfree(g, 0, 0x8000, NULL);
    RET_STD(4, (uint32_t)r);
}
#ifndef _WIN32
/* Linux/Android without VK_EXT_external_memory_host: the driver maps the memory itself
 * (vkMapMemory, whole allocation) and that mapping is moved into the guest window with
 * mremap(MREMAP_FIXED); the same pages, the driver's caching, no copies. Before vkFreeMemory it is
 * moved back to where the driver put it (the driver unmaps that address), and the guest range is
 * reserved again. Host-visible allocations are recorded at vkAllocateMemory (g = 0 until mapped). */
static uint32_t move_map(VktDisp *d, VkDevice dev, Moved *mv) {
    if (mv->g) return mv->g;
    void *p = NULL;
    if (d->vkMapMemory(dev, (VkDeviceMemory)mv->mem, 0, VK_WHOLE_SIZE, 0, &p) != VK_SUCCESS || !p) return 0;
    uint32_t sz = (mv->size + 4095) & ~4095u;
    if (((uintptr_t)p & 4095) || !sz) { host_log("vkthunk: driver mapping %p not page aligned", p); d->vkUnmapMemory(dev, (VkDeviceMemory)mv->mem); return 0; }
    uint32_t g = g_valloc(0, sz, 1);
    if (!g) { d->vkUnmapMemory(dev, (VkDeviceMemory)mv->mem); return 0; }
    static int said;
    void *r = mremap(p, sz, sz, MREMAP_MAYMOVE | MREMAP_FIXED, GP(g));
    int how = 0, e1 = errno, e2 = 0, e3 = 0;
    if (r == MAP_FAILED) {
        /* Adreno/KGSL refuses to move it (EINVAL, Quest 2): map the same pages a second time.
         * a) old size 0: a duplicate of a shared mapping */
        r = mremap(p, 0, sz, MREMAP_MAYMOVE | MREMAP_FIXED, GP(g)); e2 = errno; how = 1;
    }
    if (r == MAP_FAILED) {
        /* b) the file behind the driver's mapping (/proc/self/maps: device node + offset), mapped again */
        FILE *mf = fopen("/proc/self/maps", "r"); char line[512];
        while (mf && fgets(line, sizeof line, mf)) {
            unsigned long lo, hi, off; char perm[8], path[256] = "";
            if (sscanf(line, "%lx-%lx %7s %lx %*s %*s %255s", &lo, &hi, perm, &off, path) < 4) continue;
            if ((uintptr_t)p < lo || (uintptr_t)p >= hi) continue;
            if (said < 4) host_log("vkthunk: driver mapping: %s", line);
            if (path[0] == '/') {
                /* KGSL keeps its allocations per open file: a new open() of the node knows none of
                 * them (EINVAL), so the driver's own descriptors for that node are tried first */
                static int kfd[8]; static int nk = -1;
                if (nk < 0) {
                    nk = 0;
                    for (int f = 0; f < 4096 && nk < 8; f++) {
                        char ln[64], tgt[256]; snprintf(ln, sizeof ln, "/proc/self/fd/%d", f);
                        ssize_t n = readlink(ln, tgt, sizeof tgt - 1); if (n <= 0) continue; tgt[n] = 0;
                        if (!strcmp(tgt, path)) kfd[nk++] = f;
                    }
                    host_log("vkthunk: %d open descriptors for %s", nk, path);
                }
                off_t at = (off_t)(off + ((uintptr_t)p - lo));
                for (int k = 0; k < nk && r == MAP_FAILED; k++) {
                    r = mmap(GP(g), sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, kfd[k], at);
                    e3 = errno;
                    if (r != MAP_FAILED && said < 4) host_log("vkthunk: GPU memory mapped again through the driver's descriptor %d", kfd[k]);
                }
                if (r == MAP_FAILED) {
                    int fd = open(path, O_RDWR | O_CLOEXEC);
                    if (fd >= 0) {
                        r = mmap(GP(g), sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, at);
                        e3 = errno; close(fd);
                    } else e3 = errno;
                }
            }
            break;
        }
        if (mf) fclose(mf);
    }
    if (r == MAP_FAILED) {
        if (said++ < 4) host_log("vkthunk: cannot map GPU memory into the guest window (move errno %d, duplicate %d, file %d)", e1, e2, e3);
        mmap(GP(g), sz, PROT_NONE, MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        g_vfree(g, 0, 0x8000, NULL); d->vkUnmapMemory(dev, (VkDeviceMemory)mv->mem); return 0;
    }
    if (how && said++ < 4) host_log("vkthunk: GPU memory mapped a second time into the guest window");
    mv->host = p; mv->g = g; mv->size = sz; mv->how = how;
    return g;
}
static void move_back(Moved *mv) {
    if (!mv->g) return;
    /* a second mapping: the driver still has its own; just drop ours (below) */
    if (!mv->how && mremap(GP(mv->g), mv->size, mv->size, MREMAP_MAYMOVE | MREMAP_FIXED, mv->host) == MAP_FAILED)
        host_log("vkthunk: mremap back failed (errno %d)", errno);
    mmap(GP(mv->g), mv->size, PROT_NONE, MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);   /* keep the guest range reserved */
    g_vfree(mv->g, 0, 0x8000, NULL);
    mv->g = 0;
}
#endif

void vks_vkFreeMemory(Cpu *c) {   /* (device, memory u64, alloc) */
    uint64_t mem = ARG64(1);
    if (mem) {
#ifndef _WIN32
        pthread_mutex_lock(&memlock);
        Moved *mv = moved_of(mem);
        if (mv) { move_back(mv); *mv = moved[--nmoved]; }
        pthread_mutex_unlock(&memlock);
#endif
        vkt_disp(ARG(0))->vkFreeMemory(vkt_host(ARG(0)), (VkDeviceMemory)mem, NULL);
#ifdef __ANDROID__
        pthread_mutex_lock(&memlock);
        for (unsigned i = 0; i < nahbs; i++) if (ahbs[i].mem == mem) {
            /* the guest range back to a plain reservation, then the buffer goes */
            mmap(GP(ahbs[i].g), ahbs[i].size, PROT_NONE, MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
            if (ahbs[i].ab) AHardwareBuffer_release(ahbs[i].ab);
            ahbs[i] = ahbs[--nahbs]; break;
        }
        pthread_mutex_unlock(&memlock);
#endif
        pthread_mutex_lock(&memlock);
        Mapped *m = map_of(mem); uint32_t g = 0;
        if (m) { g = m->g; *m = maps[--nmaps]; }
        pthread_mutex_unlock(&memlock);
        if (g) g_vfree(g, 0, 0x8000, NULL);
    }
    RET_STD(4, 0);
}
void vks_vkMapMemory(Cpu *c) {   /* (device, memory u64, offset u64, size u64, flags, **data) */
    uint64_t mem = ARG64(1), off = ARG64(3);
    pthread_mutex_lock(&memlock); Mapped *m = map_of(mem); uint32_t g = m ? m->g : 0; pthread_mutex_unlock(&memlock);
    if (g) { M4(ARG(8)) = g + (uint32_t)off; RET_STD(9, VK_SUCCESS); }
#ifndef _WIN32
    pthread_mutex_lock(&memlock);
    Moved *mv = moved_of(mem);
    g = mv ? move_map(vkt_disp(ARG(0)), vkt_host(ARG(0)), mv) : 0;
    pthread_mutex_unlock(&memlock);
    if (g) { M4(ARG(8)) = g + (uint32_t)off; RET_STD(9, VK_SUCCESS); }
#endif
    void *p = NULL;
    VkResult r = vkt_disp(ARG(0))->vkMapMemory(vkt_host(ARG(0)), (VkDeviceMemory)mem, off, ARG64(5), ARG(7), &p);
    if (r == VK_SUCCESS && ((uint8_t *)p < (uint8_t *)MB || (uint8_t *)p >= (uint8_t *)MB + 0xFFFFFFFFull)) {
        static int said; if (said++ < 4) host_log("vkthunk: mapped memory outside the guest window (no external_memory_host)");
        vkt_disp(ARG(0))->vkUnmapMemory(vkt_host(ARG(0)), (VkDeviceMemory)mem);
        RET_STD(9, (uint32_t)VK_ERROR_MEMORY_MAP_FAILED);
    }
    if (r == VK_SUCCESS) M4(ARG(8)) = GA(p);
    RET_STD(9, (uint32_t)r);
}
void vks_vkUnmapMemory(Cpu *c) {   /* (device, memory u64) */
    uint64_t mem = ARG64(1);
    pthread_mutex_lock(&memlock); int keep = map_of(mem) != NULL;
#ifndef _WIN32
    { Moved *mv = moved_of(mem); if (mv && mv->g) keep = 1; }   /* stays in the guest window until vkFreeMemory */
#endif
    pthread_mutex_unlock(&memlock);
    if (!keep) vkt_disp(ARG(0))->vkUnmapMemory(vkt_host(ARG(0)), (VkDeviceMemory)mem);
    RET_STD(3, 0);
}

/* ---------------------------------------------------------------- queue submission */
static uint64_t pending_sem[64]; static unsigned npending;   /* acquire semaphores nobody signals */
static pthread_mutex_t slock = PTHREAD_MUTEX_INITIALIZER;
static int take_pending(uint64_t s) {
    int hit = 0;
    pthread_mutex_lock(&slock);
    for (unsigned i = 0; i < npending; i++) if (pending_sem[i] == s) { pending_sem[i] = pending_sem[--npending]; hit = 1; break; }
    pthread_mutex_unlock(&slock);
    return hit;
}
void vks_vkQueueSubmit(Cpu *c) {   /* (queue, count, submits, fence u64) */
    vkt_arena_reset();
    static int si = -1; if (si < 0) si = vkt_struct_index("VkSubmitInfo");
    uint32_t n = ARG(1);
    VkSubmitInfo *sub = ARG(2) ? vkt_in_array(si, ARG(2), n) : NULL;
    for (uint32_t i = 0; i < n; i++) {
        VkSubmitInfo *s = &sub[i]; uint32_t k = 0;
        VkSemaphore *ws = vkt_alloc(8 * (s->waitSemaphoreCount + 1)); VkPipelineStageFlags *wm = vkt_alloc(4 * (s->waitSemaphoreCount + 1));
        for (uint32_t j = 0; j < s->waitSemaphoreCount; j++) {
            if (take_pending((uint64_t)s->pWaitSemaphores[j])) continue;
            ws[k] = s->pWaitSemaphores[j]; wm[k++] = s->pWaitDstStageMask ? s->pWaitDstStageMask[j] : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        }
        if (k != s->waitSemaphoreCount) { s->waitSemaphoreCount = k; s->pWaitSemaphores = ws; s->pWaitDstStageMask = wm; }
    }
    pthread_mutex_lock(&g_vk_queue_lock);
    VkResult r = vkt_disp(ARG(0))->vkQueueSubmit(vkt_host(ARG(0)), n, sub, (VkFence)ARG64(3));
    pthread_mutex_unlock(&g_vk_queue_lock);
    RET_STD(5, (uint32_t)r);
}
void vks_vkQueueSubmit2(Cpu *c) {   /* (queue, count, VkSubmitInfo2 *, fence u64) */
    vkt_arena_reset();
    static int si = -1; if (si < 0) si = vkt_struct_index("VkSubmitInfo2");
    uint32_t n = ARG(1);
    VkSubmitInfo2 *sub = ARG(2) ? vkt_in_array(si, ARG(2), n) : NULL;
    for (uint32_t i = 0; i < n; i++) {
        VkSubmitInfo2 *s = &sub[i]; uint32_t k = 0;
        VkSemaphoreSubmitInfo *w = vkt_alloc(sizeof *w * (s->waitSemaphoreInfoCount + 1));
        for (uint32_t j = 0; j < s->waitSemaphoreInfoCount; j++)
            if (!take_pending((uint64_t)s->pWaitSemaphoreInfos[j].semaphore)) w[k++] = s->pWaitSemaphoreInfos[j];
        if (k != s->waitSemaphoreInfoCount) { s->waitSemaphoreInfoCount = k; s->pWaitSemaphoreInfos = w; }
    }
    VktDisp *d = vkt_disp(ARG(0));
    PFN_vkQueueSubmit2 f = d->vkQueueSubmit2;
    if (!f) { static PFN_vkQueueSubmit2 k; if (!k && ndevs) k = (PFN_vkQueueSubmit2)devs[0].d->vkGetDeviceProcAddr(devs[0].dev, "vkQueueSubmit2KHR"); f = k; }
    if (!f) { vkt_missing("vkQueueSubmit2"); RET_STD(5, (uint32_t)VK_ERROR_DEVICE_LOST); }
    pthread_mutex_lock(&g_vk_queue_lock);
    VkResult r = f(vkt_host(ARG(0)), n, sub, (VkFence)ARG64(3));
    pthread_mutex_unlock(&g_vk_queue_lock);
    RET_STD(5, (uint32_t)r);
}

/* ---------------------------------------------------------------- window system stand-in */
#define FAKE_SURFACE 0x5355524600000000ull
static uint64_t next_surface = FAKE_SURFACE + 1;
void vks_vkCreateWin32SurfaceKHR(Cpu *c) { M8(ARG(3)) = next_surface++; RET_STD(4, VK_SUCCESS); }   /* (instance, info, alloc, *surface) */
void vks_vkDestroySurfaceKHR(Cpu *c) { RET_STD(4, 0); }                                         /* (instance, surface u64, alloc) */
void vks_vkGetPhysicalDeviceWin32PresentationSupportKHR(Cpu *c) { RET_STD(2, VK_TRUE); }
void vks_vkGetPhysicalDeviceSurfaceSupportKHR(Cpu *c) { M4(ARG(4)) = VK_TRUE; RET_STD(5, VK_SUCCESS); }   /* (pd, qfi, surface u64, *supported) */
static void fill_caps(uint32_t g) {
    VkSurfaceCapabilitiesKHR k; memset(&k, 0, sizeof k);
    k.minImageCount = 2; k.maxImageCount = 8;
    k.currentExtent.width = k.currentExtent.height = 0xFFFFFFFFu;
    k.minImageExtent.width = k.minImageExtent.height = 1; k.maxImageExtent.width = k.maxImageExtent.height = 16384;
    k.maxImageArrayLayers = 1;
    k.supportedTransforms = k.currentTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    k.supportedCompositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    k.supportedUsageFlags = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                            VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
    memcpy(GP(g), &k, sizeof k);   /* only uint32 members: same layout */
}
void vks_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(Cpu *c) { fill_caps(ARG(3)); RET_STD(4, VK_SUCCESS); }   /* (pd, surface u64, *caps) */
void vks_vkGetPhysicalDeviceSurfaceCapabilities2KHR(Cpu *c) { fill_caps(ARG(2) + 8); RET_STD(3, VK_SUCCESS); }   /* (pd, info, *caps2) */
static const VkFormat fmts[] = { VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB,
                                 VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_FORMAT_R16G16B16A16_SFLOAT };
#define NFMT (sizeof fmts / sizeof *fmts)
static uint32_t list_out(uint32_t gcount, uint32_t garr, uint32_t n, uint32_t stride, uint32_t ofs, const void *items, uint32_t isz) {
    if (!garr) { M4(gcount) = n; return VK_SUCCESS; }
    uint32_t k = M4(gcount) < n ? M4(gcount) : n;
    for (uint32_t i = 0; i < k; i++) memcpy(GP(garr + i * stride + ofs), (const uint8_t *)items + i * isz, isz);
    M4(gcount) = k;
    return k < n ? VK_INCOMPLETE : VK_SUCCESS;
}
void vks_vkGetPhysicalDeviceSurfaceFormatsKHR(Cpu *c) {   /* (pd, surface u64, *count, formats) */
    VkSurfaceFormatKHR f[NFMT]; for (unsigned i = 0; i < NFMT; i++) { f[i].format = fmts[i]; f[i].colorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR; }
    RET_STD(5, list_out(ARG(3), ARG(4), NFMT, 8, 0, f, 8));
}
void vks_vkGetPhysicalDeviceSurfaceFormats2KHR(Cpu *c) {   /* (pd, info, *count, VkSurfaceFormat2KHR[]: format at +8, stride 16) */
    VkSurfaceFormatKHR f[NFMT]; for (unsigned i = 0; i < NFMT; i++) { f[i].format = fmts[i]; f[i].colorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR; }
    RET_STD(4, list_out(ARG(2), ARG(3), NFMT, 16, 8, f, 8));
}
void vks_vkGetPhysicalDeviceSurfacePresentModesKHR(Cpu *c) {   /* (pd, surface u64, *count, modes) */
    uint32_t m[3] = { VK_PRESENT_MODE_FIFO_KHR, VK_PRESENT_MODE_IMMEDIATE_KHR, VK_PRESENT_MODE_MAILBOX_KHR };
    RET_STD(5, list_out(ARG(3), ARG(4), 3, 4, 0, m, 4));
}
void vks_vkGetPhysicalDeviceSurfacePresentModes2EXT(Cpu *c) { M4(ARG(2)) = 0; RET_STD(4, VK_SUCCESS); }
void vks_vkGetDeviceGroupSurfacePresentModes2EXT(Cpu *c) { if (ARG(2)) M4(ARG(2)) = 1; RET_STD(3, VK_SUCCESS); }

typedef struct { uint64_t handle; VkDevice dev; VktDisp *d; uint32_t n, next, w, h; VkFormat fmt; VkImage img[8]; VkDeviceMemory mem[8]; } Swap;
static Swap swaps[8];
static uint64_t next_swap = 0x5357415000000001ull;
static Swap *swap_of(uint64_t h) { for (int i = 0; i < 8; i++) if (swaps[i].handle == h) return &swaps[i]; return NULL; }
uint64_t g_frames_presented;
void vk13_swapchain_image(VkImage old, VkImage img);   /* vk13emu.c */
void vks_vkCreateSwapchainKHR(Cpu *c) {   /* (device, info, alloc, *swapchain) */
    vkt_arena_reset();
    static int si = -1; if (si < 0) si = vkt_struct_index("VkSwapchainCreateInfoKHR");
    VkSwapchainCreateInfoKHR *ci = vkt_in_array(si, ARG(1), 1);
    VkDevice dev = vkt_host(ARG(0)); VktDisp *d = vkt_disp(ARG(0)); DevState *ds = dev_of(dev);
    Swap *s = NULL; for (int i = 0; i < 8; i++) if (!swaps[i].handle) { s = &swaps[i]; break; }
    if (!s || !ds) RET_STD(4, (uint32_t)VK_ERROR_OUT_OF_HOST_MEMORY);
    memset(s, 0, sizeof *s);
    s->dev = dev; s->d = d; s->fmt = ci->imageFormat; s->w = ci->imageExtent.width; s->h = ci->imageExtent.height;
    s->n = ci->minImageCount < 3 ? 3 : ci->minImageCount > 8 ? 8 : ci->minImageCount;
    for (uint32_t i = 0; i < s->n; i++) {
        VkImageCreateInfo ic = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        ic.imageType = VK_IMAGE_TYPE_2D; ic.format = s->fmt; ic.extent.width = s->w; ic.extent.height = s->h; ic.extent.depth = 1;
        ic.mipLevels = 1; ic.arrayLayers = ci->imageArrayLayers ? ci->imageArrayLayers : 1; ic.samples = VK_SAMPLE_COUNT_1_BIT;
        ic.tiling = VK_IMAGE_TILING_OPTIMAL; ic.usage = ci->imageUsage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        if (ci->flags & VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR) ic.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
        VkResult r = d->vkCreateImage(dev, &ic, NULL, &s->img[i]);
        if (r) RET_STD(4, (uint32_t)r);
        vk13_swapchain_image(VK_NULL_HANDLE, s->img[i]);
        VkMemoryRequirements mr; d->vkGetImageMemoryRequirements(dev, s->img[i], &mr);
        uint32_t t; for (t = 0; t < ds->mp.memoryTypeCount; t++)
            if ((mr.memoryTypeBits & (1u << t)) && (ds->mp.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) break;
        VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, t };
        r = d->vkAllocateMemory(dev, &ai, NULL, &s->mem[i]);
        if (!r) r = d->vkBindImageMemory(dev, s->img[i], s->mem[i], 0);
        if (r) RET_STD(4, (uint32_t)r);
    }
    s->handle = next_swap++;
    M8(ARG(3)) = s->handle;
    host_log("vkthunk: swapchain %ux%u format %d, %u images (stand-in)", s->w, s->h, s->fmt, s->n);
    RET_STD(4, VK_SUCCESS);
}
void vks_vkDestroySwapchainKHR(Cpu *c) {   /* (device, swapchain u64, alloc) */
    Swap *s = swap_of(ARG64(1));
    if (s) {
        for (uint32_t i = 0; i < s->n; i++) { vk13_swapchain_image(s->img[i], VK_NULL_HANDLE); s->d->vkDestroyImage(s->dev, s->img[i], NULL); s->d->vkFreeMemory(s->dev, s->mem[i], NULL); }
        memset(s, 0, sizeof *s);
    }
    RET_STD(4, 0);
}
void vks_vkGetSwapchainImagesKHR(Cpu *c) {   /* (device, swapchain u64, *count, images u64[]) */
    Swap *s = swap_of(ARG64(1)); if (!s) RET_STD(5, (uint32_t)VK_ERROR_SURFACE_LOST_KHR);
    uint64_t h[8]; for (uint32_t i = 0; i < s->n; i++) h[i] = (uint64_t)s->img[i];
    RET_STD(5, list_out(ARG(3), ARG(4), s->n, 8, 0, h, 8));
}
void vks_vkAcquireNextImageKHR(Cpu *c) {   /* (device, swapchain u64, timeout u64, semaphore u64, fence u64, *index) */
    Swap *s = swap_of(ARG64(1)); if (!s) RET_STD(10, (uint32_t)VK_ERROR_SURFACE_LOST_KHR);
    uint64_t sem = ARG64(5), fence = ARG64(7);
    if (sem) { pthread_mutex_lock(&slock); if (npending < 64) pending_sem[npending++] = sem; pthread_mutex_unlock(&slock); }
    if (fence) { static int said; if (!said++) host_log("vkthunk: acquire with a fence (not signalled)"); }
    M4(ARG(9)) = s->next; s->next = (s->next + 1) % s->n;
    RET_STD(10, VK_SUCCESS);
}
/* L4D2_SHOT=frame,frame,...: save the presented image of those frames as
 * L4D2_SHOT_DIR (default .)\shot_<frame>.bmp (B8G8R8A8 / R8G8B8A8 swapchains only) */
static int shot_wanted(unsigned long long f) {
    const char *e = getenv("L4D2_SHOT"); if (!e) return 0;
    for (const char *p = e; *p; ) { char *q; unsigned long long v = strtoull(p, &q, 10); if (q == p) break; if (v == f) return 1; p = *q ? q + 1 : q; }
    return 0;
}
static void shot_save(Swap *s, VkQueue q, uint32_t idx, unsigned long long f) {
    VktDisp *d = s->d; VkDevice dev = s->dev; DevState *ds = dev_of(dev);
    if (!ds || idx >= s->n) return;
    int bgr = s->fmt == VK_FORMAT_B8G8R8A8_UNORM || s->fmt == VK_FORMAT_B8G8R8A8_SRGB;
    if (!bgr && s->fmt != VK_FORMAT_R8G8B8A8_UNORM && s->fmt != VK_FORMAT_R8G8B8A8_SRGB) { host_log("shot: format %d not saved", s->fmt); return; }
    VkDeviceSize size = (VkDeviceSize)s->w * s->h * 4;
    VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, size, VK_BUFFER_USAGE_TRANSFER_DST_BIT };
    VkBuffer buf; if (d->vkCreateBuffer(dev, &bi, NULL, &buf)) return;
    VkMemoryRequirements mr; d->vkGetBufferMemoryRequirements(dev, buf, &mr);
    uint32_t t; for (t = 0; t < ds->mp.memoryTypeCount; t++)
        if ((mr.memoryTypeBits & (1u << t)) && (ds->mp.memoryTypes[t].propertyFlags & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) == (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) break;
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, t };
    VkDeviceMemory mem; if (t == ds->mp.memoryTypeCount || d->vkAllocateMemory(dev, &ai, NULL, &mem)) { d->vkDestroyBuffer(dev, buf, NULL); return; }
    d->vkBindBufferMemory(dev, buf, mem, 0);
    VkCommandPoolCreateInfo pci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, 0, 0 };   /* DXVK's queue: family 0 on PC drivers */
    VkCommandPool pool; d->vkCreateCommandPool(dev, &pci, NULL, &pool);
    VkCommandBufferAllocateInfo cai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 };
    VkCommandBuffer cb; d->vkAllocateCommandBuffers(dev, &cai, &cb);
    VkCommandBufferBeginInfo cbi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    d->vkBeginCommandBuffer(cb, &cbi);
    VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, NULL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                               VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
                               s->img[idx], { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    d->vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    VkBufferImageCopy rg; memset(&rg, 0, sizeof rg);
    rg.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT; rg.imageSubresource.layerCount = 1;
    rg.imageExtent.width = s->w; rg.imageExtent.height = s->h; rg.imageExtent.depth = 1;
    d->vkCmdCopyImageToBuffer(cb, s->img[idx], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &rg);
    b.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT; b.dstAccessMask = 0;
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL; b.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    d->vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    d->vkEndCommandBuffer(cb);
    VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkFence fence; d->vkCreateFence(dev, &fci, NULL, &fence);
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb, 0, NULL };
    pthread_mutex_lock(&g_vk_queue_lock); VkResult r = d->vkQueueSubmit(q, 1, &si, fence); pthread_mutex_unlock(&g_vk_queue_lock);
    if (!r) r = d->vkWaitForFences(dev, 1, &fence, VK_TRUE, 5000000000ull);
    void *px = NULL;
    if (!r && !d->vkMapMemory(dev, mem, 0, size, 0, &px)) {
        const char *dir = getenv("L4D2_SHOT_DIR"); char path[512];
        snprintf(path, sizeof path, "%s/shot_%llu.bmp", dir ? dir : ".", f);
        FILE *o = fopen(path, "wb");
        if (o) {
            uint32_t w = s->w, h = s->h, row = w * 3, pad = (4 - row % 4) % 4, img = (row + pad) * h;
            uint8_t hd[54]; memset(hd, 0, 54); hd[0] = 'B'; hd[1] = 'M';
            uint32_t v = 54 + img; memcpy(hd + 2, &v, 4); v = 54; memcpy(hd + 10, &v, 4); v = 40; memcpy(hd + 14, &v, 4);
            memcpy(hd + 18, &w, 4); int32_t nh = -(int32_t)h; memcpy(hd + 22, &nh, 4); hd[26] = 1; hd[28] = 24; memcpy(hd + 34, &img, 4);
            fwrite(hd, 1, 54, o);
            uint8_t *line = malloc(row + 4); memset(line, 0, row + 4);
            for (uint32_t y = 0; y < h; y++) {
                const uint8_t *src = (const uint8_t *)px + (size_t)y * w * 4;
                for (uint32_t x = 0; x < w; x++) {
                    line[x * 3 + 0] = src[x * 4 + (bgr ? 0 : 2)]; line[x * 3 + 1] = src[x * 4 + 1]; line[x * 3 + 2] = src[x * 4 + (bgr ? 2 : 0)];
                }
                fwrite(line, 1, row + pad, o);
            }
            free(line); fclose(o);
            host_log("shot: frame %llu -> %s", f, path);
        }
        d->vkUnmapMemory(dev, mem);
    } else host_log("shot: frame %llu failed (%d)", f, r);
    d->vkDestroyFence(dev, fence, NULL); d->vkDestroyCommandPool(dev, pool, NULL);
    d->vkDestroyBuffer(dev, buf, NULL); d->vkFreeMemory(dev, mem, NULL);
}
void vks_vkQueuePresentKHR(Cpu *c) {   /* (queue, VkPresentInfoKHR *) */
    uint32_t pi = ARG(1);
    /* VkPresentInfoKHR (32-bit): waitCount +8, pWaits +12, swapchainCount +16, pSwapchains +20, pImageIndices +24, pResults +28 */
    uint32_t nw = M4(pi + 8), pw = M4(pi + 12), nsw = M4(pi + 16), pres = M4(pi + 28);
    VktDisp *d = vkt_disp(ARG(0)); VkQueue q = vkt_host(ARG(0));
    if (nw) {   /* consume the render-finished semaphores */
        VkSemaphore ws[16]; VkPipelineStageFlags wm[16]; uint32_t k = 0;
        for (uint32_t i = 0; i < nw && k < 16; i++) { uint64_t s = M8(pw + 8 * i); if (take_pending(s)) continue; ws[k] = (VkSemaphore)s; wm[k++] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT; }
        if (k) {
            VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, k, ws, wm, 0, NULL, 0, NULL };
            pthread_mutex_lock(&g_vk_queue_lock); d->vkQueueSubmit(q, 1, &si, VK_NULL_HANDLE); pthread_mutex_unlock(&g_vk_queue_lock);
        }
    }
    if (pres) for (uint32_t i = 0; i < nsw; i++) M4(pres + 4 * i) = VK_SUCCESS;
    g_frames_presented++;
    { extern volatile unsigned long long g_frames; g_frames++; }   /* one game frame (watchdog, input scripts) */
    if (nsw && shot_wanted(g_frames_presented)) {
        Swap *s = swap_of(M8(M4(pi + 20)));
        if (s) shot_save(s, q, M4(M4(pi + 24)), g_frames_presented);
    }
    RET_STD(2, VK_SUCCESS);
}

/* ---------------------------------------------------------------- off / no-op */
void vks_vkCreateDebugUtilsMessengerEXT(Cpu *c) { M8(ARG(3)) = 0x4442470000000001ull; RET_STD(4, VK_SUCCESS); }
void vks_vkDestroyDebugUtilsMessengerEXT(Cpu *c) { RET_STD(4, 0); }
void vks_vkSubmitDebugUtilsMessageEXT(Cpu *c) { RET_STD(4, 0); }
void vks_vkReleaseSwapchainImagesEXT(Cpu *c) { RET_STD(2, VK_SUCCESS); }
void vks_vkAcquireFullScreenExclusiveModeEXT(Cpu *c) { RET_STD(3, (uint32_t)VK_ERROR_INITIALIZATION_FAILED); }
void vks_vkReleaseFullScreenExclusiveModeEXT(Cpu *c) { RET_STD(3, VK_SUCCESS); }
void vks_vkSetHdrMetadataEXT(Cpu *c) { RET_STD(4, 0); }
void vks_vkGetMemoryWin32HandleKHR(Cpu *c) { RET_STD(3, (uint32_t)VK_ERROR_EXTENSION_NOT_PRESENT); }
void vks_vkGetSemaphoreWin32HandleKHR(Cpu *c) { RET_STD(3, (uint32_t)VK_ERROR_EXTENSION_NOT_PRESENT); }
void vks_vkImportSemaphoreWin32HandleKHR(Cpu *c) { RET_STD(2, (uint32_t)VK_ERROR_EXTENSION_NOT_PRESENT); }
void vks_vkWaitForPresentKHR(Cpu *c) { RET_STD(7, VK_SUCCESS); }
void vks_vkSetLatencySleepModeNV(Cpu *c) { RET_STD(4, VK_SUCCESS); }
void vks_vkLatencySleepNV(Cpu *c) { RET_STD(4, VK_SUCCESS); }
void vks_vkSetLatencyMarkerNV(Cpu *c) { RET_STD(4, 0); }
void vks_vkGetLatencyTimingsNV(Cpu *c) { RET_STD(4, 0); }
void vks_vkQueueNotifyOutOfBandNV(Cpu *c) { RET_STD(2, 0); }
