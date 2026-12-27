/* Shared by the Windows API shim files (shims_kernel.c, shims_win_*.c, shims_user.c,
 * shims_misc.c) and threads.c / mem.c: per-thread state, waitable objects, guest memory map. */
#pragma once
#include "shim.h"
#include <stdint.h>

/* GetLastError is per thread (shim.h's global is not used by these files) */
uint32_t *win_last_error_ptr(void);
uint32_t *win_last_error_ptr_c(Cpu *c);   /* the same place, found from c (no TLS lookup) */
#define g_last_error (*win_last_error_ptr())

#define W_INFINITE   0xffffffffu
#define W_INVALID    0xffffffffu          /* INVALID_HANDLE_VALUE */
#define W_CUR_PROC   0xffffffffu          /* GetCurrentProcess() */
#define W_CUR_THREAD 0xfffffffeu          /* GetCurrentThread() */
#define W_PID        4242u

/* ---- threads.c: one record per guest thread ---- */
typedef struct WinThread WinThread;
struct WinThread {
    Cpu *cpu;
    uint32_t tid;                         /* Windows thread id (TEB+0x24) */
    uint32_t teb;
    uint32_t tls_exp[1024];               /* TlsAlloc slots 64..1087 (0..63 live in the TEB) */
    uint32_t fls[256];
    void *obj;                            /* its thread object (WObj, shims_kernel.c), or 0 */
    int priority;
    WinThread *next;
};
WinThread *win_thread(Cpu *c);            /* the record of a guest CPU */
uint32_t win_tid(Cpu *c);
void win_thread_bind(Cpu *c);             /* the calling host thread now runs c */
Cpu *win_cpu_self(void);                  /* the guest CPU the calling host thread runs, or 0 */
void win_thread_attach(Cpu *c);           /* new thread: TLS callbacks + DllMain(DLL_THREAD_ATTACH) */
void win_thread_detach(Cpu *c);           /* ending thread: FLS callbacks, DllMain(DLL_THREAD_DETACH) */
void win_cpu_free(Cpu *c);                /* thread over: its Cpu, stack and TEB are reused */
void win_images_scan(Cpu *c);             /* register newly loaded images (implicit TLS, entries) */
void win_image_check(Cpu *c, uint32_t ret_addr);   /* cheap: scans when code of an unseen image calls */
void win_disable_thread_calls(uint32_t module);
void win_loader_lock(void);
void win_loader_unlock(void);
int  win_stack_of(uint32_t a, uint32_t *lo, uint32_t *hi, uint32_t *teb);
int  win_module_list(uint32_t *out, int max);      /* loaded images, exe first */
uint32_t win_image_size(uint32_t base);
int  win_thread_tids(uint32_t *out, int max);
void win_tls_clear_slot(uint32_t index);           /* TlsFree: the slot reads 0 in every thread */
typedef void (*WinThreadFn)(WinThread *t, void *arg);
void win_threads_each(WinThreadFn fn, void *arg);
extern uint32_t g_peb;

/* ---- every kernel handle's object starts with this (reference counted: handles,
 * DuplicateHandle copies and running threads each hold one) ---- */
typedef struct WinObjHdr { volatile int refs; void (*release)(void *self); } WinObjHdr;
static inline void win_obj_ref(void *p) { __atomic_add_fetch(&((WinObjHdr *)p)->refs, 1, __ATOMIC_SEQ_CST); }
static inline void win_obj_unref(void *p) {
    WinObjHdr *h = p;
    if (__atomic_sub_fetch(&h->refs, 1, __ATOMIC_SEQ_CST) == 0 && h->release) h->release(h);
}

/* ---- shims_kernel.c: waitable objects ---- */
typedef struct WObj WObj;
WObj *wobj_of(Cpu *c, uint32_t h);                 /* event/mutex/semaphore/thread/process object */
uint32_t wobj_handle_new_event(int manual, int initial);
void wobj_event_set(uint32_t h);
uint32_t wait_handles(Cpu *c, uint32_t n, const uint32_t *handles, int all, uint32_t ms);
uint32_t wait_multiple(uint32_t n, uint32_t handles, int all, uint32_t ms);   /* guest handle array */
int win_close_handle(uint32_t h);                  /* CloseHandle for any kernel handle */
uint32_t win_find_resource(uint32_t module, uint32_t name, uint32_t type);   /* HRSRC or 0 */
Cpu *win_helper_cpu(void);                         /* a guest CPU for a host thread that calls guest code */

/* ---- mem.c: VirtualAlloc region and page protections ---- */
uint32_t g_valloc_ex(uint32_t addr, uint32_t size, uint32_t type, uint32_t prot, uint32_t *err);
int g_vfree(uint32_t addr, uint32_t size, uint32_t type, uint32_t *err);
int g_vprotect(uint32_t addr, uint32_t size, uint32_t prot, uint32_t *old);
int g_vquery(uint32_t a, uint32_t mbi[7]);         /* MEMORY_BASIC_INFORMATION (32-bit) */
uint32_t g_heap_used(void);
extern void (*g_vprotect_hook)(uint32_t addr, uint32_t size, uint32_t prot);   /* for the hook layer */
extern void (*g_flush_icache_hook)(uint32_t addr, uint32_t size);

/* ---- shims_win_file.c ---- */
void win_guest_path(const char *hp, char *out, size_t cap);   /* host path -> C:\L4D2\... */
void win_host_path_a(const char *g, char *out, size_t cap);   /* guest path (relative to the current dir) -> host */
int  win_write_allowed(const char *hp);                       /* never inside the game or port folder */

/* ---- shims_win_sys.c: code pages ---- */
int win_mb_to_wide(uint32_t cp, const char *s, int n, gwchar *out, int cap);   /* chars written/needed */
int win_wide_to_mb(uint32_t cp, const gwchar *s, int n, char *out, int cap);
void win_ansi_to_utf8(const char *s, char *out, size_t cap);   /* CP_ACP (1252) -> UTF-8 */
void win_utf8_to_ansi(const char *s, char *out, size_t cap);

/* small helpers */
static inline uint32_t w_min(uint32_t a, uint32_t b) { return a < b ? a : b; }
