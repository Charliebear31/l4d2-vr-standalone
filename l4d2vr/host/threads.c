/* Guest threads: CPU contexts with their own guest stack and TEB, the per-thread Windows state
 * (thread id, TLS/FLS slots, last error), implicit TLS (__declspec(thread) / thread_local in
 * tier0.dll and the mod's d3d9.dll), and DLL_THREAD_ATTACH/DETACH like the Windows loader.
 *
 * TEB layout used (guest page, one per thread):
 *   +0x00 SEH chain  +0x04 stack base  +0x08 stack limit  +0x18 self  +0x20 process id
 *   +0x24 thread id  +0x2c implicit TLS array (points at +0x400)  +0x30 PEB  +0x34 last error
 *   +0x400..0x4ff implicit TLS block pointers (64 images)  +0x800 cpuid scratch
 *   +0xE10..0xF0F TlsSlots[64] (TlsGetValue reads them like Windows does) */
#include "shims_win_common.h"
#include <stdlib.h>

static uint32_t next_stack = G_STACKS;
Cpu *g_cpus[64];
volatile int g_ncpus;
uint32_t g_peb;

static __thread uint32_t t_last_error;
static __thread Cpu *t_cpu;
/* Last error lives in the guest TEB (+0x34, as on Windows) when the thread has one: shims that
 * have their Cpu reach it without a dynamic-TLS lookup (bionic: tlsdesc resolver on every access) */
uint32_t *win_last_error_ptr_c(Cpu *c) {
    WinThread *t = c ? (WinThread *)c->user : 0;
    return t && t->teb ? (uint32_t *)MEM(t->teb + 0x34) : &t_last_error;
}
uint32_t *win_last_error_ptr(void) { return win_last_error_ptr_c(t_cpu); }

static pthread_mutex_t reg_mx = PTHREAD_MUTEX_INITIALIZER;      /* threads + images */
static WinThread *threads_head;
static uint32_t next_win_tid = 0x1000;

/* exited threads' CPUs (with their stack and TEB), reused by cpu_new */
#define MAXFREE 256
static Cpu *free_cpu[MAXFREE]; static uint32_t free_size[MAXFREE]; static int nfree;
static uint32_t cpu_stack_size(Cpu *c) { return M4(R4(0x110) + 4) - M4(R4(0x110) + 8); }

/* ---- images (the exe and every translated DLL slot, from modules_gen.h) ---- */
typedef struct {
    const char *name; const char *rel; uint32_t base;
    const FnEnt *table; const unsigned *count;
    Image img; int state; unsigned refs;
} Module;
#include "modules_gen.h"
typedef struct { uint32_t base, size, entry, tls_start, tls_end, tls_zero, tls_cbs, tls_index; int loaded, has_tls, no_calls; } WImg;
static WImg imgs[NMOD];
static uint32_t next_tls_index;
static uint8_t img_checked[(G_DLLS_HI - G_DLLS_LO) >> 20];

static void tls_alloc_block(uint32_t teb, const WImg *m) {
    uint32_t n = m->tls_end - m->tls_start, sz = n + m->tls_zero;
    uint32_t b = g_malloc(sz ? sz : 4);
    if (!b) host_fatal("out of guest memory for a TLS block");
    memcpy(GP(b), GP(m->tls_start), n);
    memset(GP(b + n), 0, m->tls_zero);
    M4(teb + 0x400 + 4 * m->tls_index) = b;
}

static void peb_init(void) {
    if (g_peb) return;
    g_peb = g_malloc(0x600);
    memset(GP(g_peb), 0, 0x600);
    M4(g_peb + 0x08) = G_IMAGE;                    /* ImageBaseAddress */
    M4(g_peb + 0x18) = 0x00110000u;                /* ProcessHeap (GetProcessHeap's value) */
    M4(g_peb + 0x64) = 4;                          /* NumberOfProcessors */
    M4(g_peb + 0xA4) = 10; M4(g_peb + 0xA8) = 0;   /* OS 10.0.19045, Win32 NT */
    M2(g_peb + 0xAC) = 19045; M4(g_peb + 0xB0) = 2;
    /* ProcessParameters (RTL_USER_PROCESS_PARAMETERS), empty: ucrtbase 0x270458e3 reads its
     * +0x08 Flags field (run 18 crashed on guest 0x00000008). It lives in the same block at
     * +0x200: MaximumLength/Length 0x2a0, Flags 1 (already normalized), no console. */
    M4(g_peb + 0x10) = g_peb + 0x200;
    M4(g_peb + 0x200) = 0x2a0; M4(g_peb + 0x204) = 0x2a0; M4(g_peb + 0x208) = 1;
}

Cpu *cpu_new(uint32_t stack_size) {
    stack_size = (stack_size + 0xffffu) & ~0xffffu;
    if (stack_size < 0x10000u) stack_size = 0x10000u;
    Cpu *c = 0; uint32_t teb = 0, keep_tid = 0;
    pthread_mutex_lock(&reg_mx);
    for (int i = 0; i < nfree; i++)
        if (free_size[i] >= stack_size) {
            c = free_cpu[i]; stack_size = free_size[i];
            free_cpu[i] = free_cpu[--nfree]; free_size[i] = free_size[nfree];
            break;
        }
    if (!c) {
        if (next_stack + stack_size + 0x10000u > G_IMPORT || next_stack + stack_size + 0x10000u < next_stack)
            host_fatal("out of guest stack space (%u threads)", g_ncpus);
        teb = next_stack; next_stack += stack_size + 0x10000u;
    }
    pthread_mutex_unlock(&reg_mx);
    if (c) {
        teb = R4(0x110); keep_tid = c->tid;
        WinThread *old = c->user;
        memset(c, 0, sizeof *c);
        c->tid = keep_tid; c->user = old;
    } else {
#ifdef _WIN32
        c = _aligned_malloc(sizeof *c, 16);
#else
        if (posix_memalign((void **)&c, 16, sizeof *c)) c = 0;
#endif
        if (!c) host_fatal("out of memory");
        memset(c, 0, sizeof *c);
        /* layout per thread: [TEB 4K][guard 60K, never committed][stack] */
        mem_commit(teb, 0x1000);
        mem_commit(teb + 0x10000u, stack_size);
        int n = __sync_fetch_and_add(&g_ncpus, 1);
        if (n < 64) g_cpus[n] = c;
        c->tid = (uint32_t)n + 1;
    }
    uint32_t stack_lo = teb + 0x10000u, stack_hi = stack_lo + stack_size;
    peb_init();
    memset(GP(teb), 0, 0x1000);
    WinThread *t = c->user;
    if (!t) { t = calloc(1, sizeof *t); if (!t) host_fatal("out of memory"); c->user = t; }
    else memset(t, 0, sizeof *t);
    t->cpu = c; t->teb = teb;
    M4(teb + 0x00) = 0xffffffffu;       /* SEH chain: end marker */
    M4(teb + 0x04) = stack_hi;          /* stack base */
    M4(teb + 0x08) = stack_lo;          /* stack limit */
    M4(teb + 0x18) = teb;               /* self pointer */
    M4(teb + 0x20) = W_PID;
    M4(teb + 0x2c) = teb + 0x400;       /* implicit TLS array */
    M4(teb + 0x30) = g_peb;
    R4(0x110) = teb;                    /* FS_OFFSET */
    R4(0x10) = stack_hi - 0x100;        /* ESP */
    R2(0x10a0) = 0x027f;                /* x87 control word (MSVC CRT default: 53-bit) */
    R4(0x1094) = 0x1f80;                /* MXCSR */
    c->scratch = teb + 0x800;
    pthread_mutex_lock(&reg_mx);
    next_win_tid += 4; t->tid = next_win_tid;
    M4(teb + 0x24) = t->tid;
    t->next = threads_head; threads_head = t;
    for (unsigned i = 0; i < NMOD; i++) if (imgs[i].loaded && imgs[i].has_tls) tls_alloc_block(teb, &imgs[i]);
    pthread_mutex_unlock(&reg_mx);
    return c;
}

/* Calls guest code from the host: pushes the arguments right to left and a return address
 * that nothing uses, runs the function, and drops whatever a cdecl callee left. */
void cpu_call(Cpu *c, uint32_t fn, int nargs, const uint32_t *args) {
    uint32_t sp0 = R4(0x10);
    for (int i = nargs - 1; i >= 0; i--) { R4(0x10) -= 4; M4(R4(0x10)) = args[i]; }
    R4(0x10) -= 4; M4(R4(0x10)) = 0xFFFFFFF0u;
    call_ind(c, fn);
    R4(0x10) = sp0;
}

WinThread *win_thread(Cpu *c) { return c->user; }
uint32_t win_tid(Cpu *c) { WinThread *t = c->user; return t ? t->tid : 0; }
void win_thread_bind(Cpu *c) { t_cpu = c; }
Cpu *win_cpu_self(void) { return t_cpu; }

void win_threads_each(WinThreadFn fn, void *arg) {
    pthread_mutex_lock(&reg_mx);
    for (WinThread *t = threads_head; t; t = t->next) fn(t, arg);
    pthread_mutex_unlock(&reg_mx);
}
static void clear_slot(WinThread *t, void *arg) {
    uint32_t i = (uint32_t)(uintptr_t)arg;
    if (i < 64) M4(t->teb + 0xE10 + 4 * i) = 0; else if (i < 64 + 1024) t->tls_exp[i - 64] = 0;
}
void win_tls_clear_slot(uint32_t index) { win_threads_each(clear_slot, (void *)(uintptr_t)index); }
int win_thread_tids(uint32_t *out, int max) {
    int n = 0;
    pthread_mutex_lock(&reg_mx);
    for (WinThread *t = threads_head; t && n < max; t = t->next) out[n++] = t->tid;
    pthread_mutex_unlock(&reg_mx);
    return n;
}

/* ---- the loader lock: DllMain calls and LoadLibrary are serialised, as on Windows ---- */
static pthread_mutex_t loader_mx; static pthread_once_t loader_once = PTHREAD_ONCE_INIT;
static void loader_init(void) {
    pthread_mutexattr_t a; pthread_mutexattr_init(&a); pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&loader_mx, &a);
}
void win_loader_lock(void) { pthread_once(&loader_once, loader_init); pthread_mutex_lock(&loader_mx); }
void win_loader_unlock(void) { pthread_mutex_unlock(&loader_mx); }

uint32_t win_image_size(uint32_t base) { return M4(base + M4(base + 0x3c) + 24 + 56); }

/* Registers images that modules.c has mapped since the last scan: gives each one with a TLS
 * directory its TLS index and a block in every thread. Its TLS callbacks (DLL_PROCESS_ATTACH)
 * run when its own code first calls a shim (its imports are bound by then) or when the
 * LoadLibrary that mapped it returns. That is before the image touches TLS: the first thing an
 * MSVC DLL entry does is __security_init_cookie, whose KERNEL32 calls come to win_image_check. */
/* loaded: 0 not seen, 1 registered (TLS set up), 2 its PROCESS_ATTACH TLS callbacks have run */
static void run_attach_callbacks(Cpu *c, uint32_t only_base) {
    WImg list[NMOD]; int n = 0;
    pthread_mutex_lock(&reg_mx);
    for (unsigned i = 0; i < NMOD; i++) {
        WImg *m = &imgs[i];
        if (m->loaded != 1 || (only_base && m->base != only_base)) continue;
        if (m->has_tls && m->tls_cbs) list[n++] = *m;
        if (m->base >= G_DLLS_LO && m->base < G_DLLS_HI)
            for (uint32_t a = m->base; a < m->base + m->size && a < G_DLLS_HI; a += 0x100000u) img_checked[(a - G_DLLS_LO) >> 20] = 1;
        m->loaded = 2;
    }
    pthread_mutex_unlock(&reg_mx);
    for (int k = 0; k < n; k++)
        for (uint32_t p = list[k].tls_cbs; M4(p); p += 4) guest_call(c, M4(p), 3, list[k].base, 1, 0);
}
static void register_images(void) {
    pthread_mutex_lock(&reg_mx);
    for (unsigned i = 0; i < NMOD; i++) {
        WImg *m = &imgs[i];
        if (m->loaded) continue;
        uint32_t h = g_modules[i].base == G_IMAGE ? G_IMAGE : mod_get_handle(g_modules[i].name);
        if (!h) continue;
        uint32_t nt = h + M4(h + 0x3c), opt = nt + 24;
        m->base = h; m->size = M4(opt + 56);
        m->entry = M4(opt + 16) ? h + M4(opt + 16) : 0;
        if (h == G_IMAGE) m->entry = 0;                         /* the exe gets no DllMain calls */
        uint32_t tls_rva = M4(opt + 96 + 8 * 9);
        if (tls_rva && M4(opt + 96 + 8 * 9 + 4)) {
            uint32_t d = h + tls_rva;
            m->tls_start = M4(d); m->tls_end = M4(d + 4); m->tls_cbs = M4(d + 12); m->tls_zero = M4(d + 16);
            if (next_tls_index >= 64) host_fatal("more than 64 images with TLS");
            m->tls_index = next_tls_index++;
            M4(M4(d + 8)) = m->tls_index;                       /* AddressOfIndex */
            m->has_tls = 1;
            for (WinThread *t = threads_head; t; t = t->next) tls_alloc_block(t->teb, m);
            host_log("%s: implicit TLS index %u, %u bytes", g_modules[i].name, m->tls_index, m->tls_end - m->tls_start + m->tls_zero);
        }
        m->loaded = 1;
    }
    pthread_mutex_unlock(&reg_mx);
}
/* after LoadLibrary: everything mapped is bound and started */
void win_images_scan(Cpu *c) { register_images(); run_attach_callbacks(c, 0); }
/* a shim called from ret: the first call from an image's code registers it and runs its
 * TLS callbacks (only that image's: others may still be half bound) */
void win_image_check(Cpu *c, uint32_t ret) {
    if (ret < G_DLLS_LO || ret >= G_DLLS_HI) return;
    uint32_t k = (ret - G_DLLS_LO) >> 20;
    if (img_checked[k]) return;
    register_images();
    uint32_t base = mod_from_address(ret);
    if (base) run_attach_callbacks(c, base);
    img_checked[k] = 1;
}
void win_disable_thread_calls(uint32_t h) {
    pthread_mutex_lock(&reg_mx);
    for (unsigned i = 0; i < NMOD; i++) if (imgs[i].loaded && imgs[i].base == h) imgs[i].no_calls = 1;
    pthread_mutex_unlock(&reg_mx);
}
int win_module_list(uint32_t *out, int max) {
    int n = 0;
    pthread_mutex_lock(&reg_mx);
    for (unsigned i = 0; i < NMOD && n < max; i++) if (imgs[i].loaded) out[n++] = imgs[i].base;
    pthread_mutex_unlock(&reg_mx);
    return n;
}

/* DLL_THREAD_ATTACH (2) / DLL_THREAD_DETACH (3) to every loaded image, like the Windows loader:
 * TLS callbacks first, then the entry point (unless DisableThreadLibraryCalls). */
static void notify_images(Cpu *c, uint32_t reason) {
    WImg list[NMOD]; int n = 0;
    pthread_mutex_lock(&reg_mx);
    for (unsigned i = 0; i < NMOD; i++) if (imgs[i].loaded) list[n++] = imgs[i];
    pthread_mutex_unlock(&reg_mx);
    win_loader_lock();
    for (int k = 0; k < n; k++) {
        WImg *m = &list[reason == 3 ? n - 1 - k : k];
        if (m->has_tls && m->tls_cbs)
            for (uint32_t p = m->tls_cbs; M4(p); p += 4) guest_call(c, M4(p), 3, m->base, reason, 0);
        if (m->entry && !m->no_calls) guest_call(c, m->entry, 3, m->base, reason, 0);
    }
    win_loader_unlock();
}
void win_thread_attach(Cpu *c) { register_images(); notify_images(c, 2); }

/* FlsAlloc callbacks for this thread's values (shims_kernel.c), then DLL_THREAD_DETACH */
void win_fls_run_callbacks(Cpu *c);
void win_thread_detach(Cpu *c) { win_fls_run_callbacks(c); notify_images(c, 3); }

void win_cpu_free(Cpu *c) {
    WinThread *t = c->user;
    pthread_mutex_lock(&reg_mx);
    for (WinThread **pp = &threads_head; *pp; pp = &(*pp)->next) if (*pp == t) { *pp = t->next; break; }
    for (unsigned i = 0; i < NMOD; i++)
        if (imgs[i].loaded && imgs[i].has_tls) {
            uint32_t b = M4(t->teb + 0x400 + 4 * imgs[i].tls_index);
            if (b) { g_free(b); M4(t->teb + 0x400 + 4 * imgs[i].tls_index) = 0; }
        }
    if (nfree < MAXFREE) { free_cpu[nfree] = c; free_size[nfree] = cpu_stack_size(c); nfree++; }
    pthread_mutex_unlock(&reg_mx);
}

/* the guest stack (and TEB) a guest address belongs to (VirtualQuery) */
int win_stack_of(uint32_t a, uint32_t *lo, uint32_t *hi, uint32_t *teb) {
    int n = g_ncpus < 64 ? g_ncpus : 64;
    for (int i = 0; i < n; i++) {
        Cpu *c = g_cpus[i];
        if (!c) continue;
        uint32_t t = R4(0x110);
        if (a >= t && a < M4(t + 4)) { *teb = t; *lo = M4(t + 8); *hi = M4(t + 4); return 1; }
    }
    return 0;
}
