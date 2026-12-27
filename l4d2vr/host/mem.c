/* Guest address space (one 4 GB reservation) and the guest heap. */
#include "host.h"
#include <stdlib.h>
#include <stdarg.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#include <pthread.h>
#endif

void host_fatal(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    fprintf(stderr, "FATAL: "); vfprintf(stderr, fmt, ap); fprintf(stderr, "\n");
    va_end(ap); fflush(stderr);
    exit(1);
}

void host_log(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    vfprintf(stderr, fmt, ap); fprintf(stderr, "\n");
    va_end(ap); fflush(stderr);
}

int mem_init(void) {
#ifdef _WIN32
    MB = VirtualAlloc(0, (SIZE_T)1 << 32, MEM_RESERVE, PAGE_NOACCESS);
#else
    MB = mmap(0, (size_t)1 << 32, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (MB == MAP_FAILED) MB = 0;
#endif
    return MB != 0;
}

void *mem_commit(uint32_t addr, uint32_t size) {
    uint32_t lo = addr & ~0xfffu, hi = (addr + size + 0xfffu) & ~0xfffu;
#ifdef _WIN32
    if (!VirtualAlloc(MB + lo, hi - lo, MEM_COMMIT, PAGE_READWRITE)) host_fatal("commit %08x+%x failed", addr, size);
#else
    if (mprotect(MB + lo, hi - lo, PROT_READ | PROT_WRITE)) host_fatal("commit %08x+%x failed", addr, size);
#endif
    return MB + addr;
}

/* ---- heap: size classes of powers of two, each block has an 8-byte header.
 * Big blocks (>= 1 MB) are page-rounded and reused through their own list.
 * Simple and predictable; the game does its own pooling on top of malloc. ---- */
#ifdef _WIN32
static CRITICAL_SECTION heap_cs; static int heap_cs_ok;
static void lock(void) { if (!heap_cs_ok) { InitializeCriticalSection(&heap_cs); heap_cs_ok = 1; } EnterCriticalSection(&heap_cs); }
static void unlock(void) { LeaveCriticalSection(&heap_cs); }
#else
static pthread_mutex_t heap_mx = PTHREAD_MUTEX_INITIALIZER;
static void lock(void) { pthread_mutex_lock(&heap_mx); }
static void unlock(void) { pthread_mutex_unlock(&heap_mx); }
#endif

#define NCLASS 32
static uint32_t heap_top = G_HEAP_LO, heap_committed = G_HEAP_LO;
static uint32_t free_list[NCLASS];           /* guest address of first free block per class */
typedef struct { uint32_t size; uint32_t cls; } Hdr;      /* size = bytes the caller asked for */

static int class_of(uint32_t n) { int c = 4; while (((uint32_t)1 << c) < n) c++; return c; }

uint32_t g_malloc(uint32_t size) {
    if (size > 0x7fff0000u) return 0;
    int cls = class_of(size + sizeof(Hdr));
    uint32_t a;
    lock();
    if (free_list[cls]) {
        a = free_list[cls];
        free_list[cls] = *(uint32_t *)GP(a + sizeof(Hdr));
    } else {
        uint32_t bytes = (uint32_t)1 << cls;
        if (bytes >= 0x1000) heap_top = (heap_top + 0xfffu) & ~0xfffu;
        a = heap_top;
        if (a + bytes > G_HEAP_HI || a + bytes < a) { unlock(); return 0; }
        heap_top += bytes;
        if (heap_top > heap_committed) {
            uint32_t want = (heap_top - heap_committed + 0xfffffu) & ~0xfffffu;   /* 1 MB steps */
            mem_commit(heap_committed, want);
            heap_committed += want;
        }
    }
    unlock();
    Hdr *h = GP(a);
    h->size = size; h->cls = (uint32_t)cls;
    return a + sizeof(Hdr);
}

void g_free(uint32_t addr) {
    if (!addr) return;
    uint32_t a = addr - sizeof(Hdr);
    Hdr *h = GP(a);
    if (h->cls < 4 || h->cls >= NCLASS) host_fatal("g_free: bad block %08x", addr);
    int cls = (int)h->cls;
    h->cls = 0;                               /* catches double frees */
    lock();
    *(uint32_t *)GP(a + sizeof(Hdr)) = free_list[cls];
    ((Hdr *)GP(a))->cls = 0x80000000u | (uint32_t)cls;
    free_list[cls] = a;
    unlock();
}

uint32_t g_msize(uint32_t addr) { return addr ? ((Hdr *)GP(addr - sizeof(Hdr)))->size : 0; }

uint32_t g_realloc(uint32_t addr, uint32_t size) {
    if (!addr) return g_malloc(size);
    Hdr *h = GP(addr - sizeof(Hdr));
    if (size + sizeof(Hdr) <= ((uint32_t)1 << h->cls)) { h->size = size; return addr; }
    uint32_t n = g_malloc(size);
    if (!n) return 0;
    memcpy(GP(n), GP(addr), h->size);
    g_free(addr);
    return n;
}

/* ---- VirtualAlloc region (G_VALLOC_LO..HI): reservations in 64K granules, commit state per
 * page, released space reused. Page protections are remembered for the whole guest space
 * (VirtualProtect / VirtualQuery); host memory itself is always read/write. ---- */
#define VA_GRANS ((G_VALLOC_HI - G_VALLOC_LO) >> 16)
#define VA_PAGES ((G_VALLOC_HI - G_VALLOC_LO) >> 12)
static uint32_t va_alloc_base[VA_GRANS];        /* allocation base of each granule, 0 = free */
static uint32_t va_alloc_size[VA_GRANS];        /* at the base granule: reserved size */
static uint32_t va_alloc_prot[VA_GRANS];        /* at the base granule: AllocationProtect */
static uint8_t va_committed[VA_PAGES / 8];
static uint8_t page_prot[1u << 20];             /* PAGE_* low byte per guest page, 0 = default */
static pthread_mutex_t va_mx = PTHREAD_MUTEX_INITIALIZER;
static uint32_t va_hint;                        /* first granule worth searching */
void (*g_vprotect_hook)(uint32_t addr, uint32_t size, uint32_t prot);
int g_vquery(uint32_t a, uint32_t mbi[7]);
void (*g_flush_icache_hook)(uint32_t addr, uint32_t size);

static int va_is_committed(uint32_t a) { uint32_t p = (a - G_VALLOC_LO) >> 12; return va_committed[p >> 3] >> (p & 7) & 1; }
static void va_set_committed(uint32_t lo, uint32_t hi, int on) {
    for (uint32_t a = lo; a < hi; a += 0x1000u) {
        uint32_t p = (a - G_VALLOC_LO) >> 12;
        if (on) va_committed[p >> 3] |= (uint8_t)(1u << (p & 7)); else va_committed[p >> 3] &= (uint8_t)~(1u << (p & 7));
    }
}
static void mem_decommit(uint32_t lo, uint32_t hi) {
    if (hi <= lo) return;
#ifdef _WIN32
    VirtualFree(MB + lo, hi - lo, MEM_DECOMMIT);
#else
    mmap(MB + lo, hi - lo, PROT_NONE, MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
#endif
}
static void prot_set(uint32_t lo, uint32_t hi, uint32_t prot) { for (uint32_t a = lo; a < hi; a += 0x1000u) page_prot[a >> 12] = (uint8_t)prot; }

/* VirtualAlloc(addr, size, type, prot): type MEM_COMMIT 0x1000, MEM_RESERVE 0x2000, MEM_RESET 0x80000 */
uint32_t g_valloc_ex(uint32_t addr, uint32_t size, uint32_t type, uint32_t prot, uint32_t *err) {
    *err = 0;
    if (!size) { *err = 87; return 0; }
    if (type & 0x80000) return addr & ~0xfffu;                       /* MEM_RESET: contents may go, keep them */
    if (!(type & 0x3000)) { *err = 87; return 0; }
    prot &= 0xff; if (!prot) prot = 4;
    pthread_mutex_lock(&va_mx);
    uint32_t base;
    if (!addr || (type & 0x2000)) {                                   /* reserve (and maybe commit) */
        uint32_t want = addr & ~0xffffu;
        uint32_t end = (addr ? addr + size : size) ;
        uint32_t ng = ((addr ? end - want : size) + 0xffffu) >> 16;
        uint32_t g;
        if (addr) {
            if (want < G_VALLOC_LO || want + (ng << 16) > G_VALLOC_HI || want + (ng << 16) < want) { pthread_mutex_unlock(&va_mx); *err = 487; return 0; }
            g = (want - G_VALLOC_LO) >> 16;
            for (uint32_t k = 0; k < ng; k++) if (va_alloc_base[g + k]) { pthread_mutex_unlock(&va_mx); *err = 487; return 0; }
        } else {
            uint32_t run = 0; g = va_hint;
            for (uint32_t k = va_hint; k < VA_GRANS; k++) {
                if (va_alloc_base[k]) { run = 0; continue; }
                if (!run) g = k;
                if (++run == ng) break;
            }
            if (run < ng) { pthread_mutex_unlock(&va_mx); *err = 8; return 0; }
        }
        base = G_VALLOC_LO + (g << 16);
        for (uint32_t k = 0; k < ng; k++) va_alloc_base[g + k] = base;
        va_alloc_size[g] = ng << 16; va_alloc_prot[g] = prot;
        if (!addr && g == va_hint) va_hint = g + ng;
        prot_set(base, base + (ng << 16), prot);
        if (!(type & 0x1000)) { pthread_mutex_unlock(&va_mx); return base; }
        if (!addr) addr = base;
    }
    /* commit [addr, addr+size) inside an existing reservation */
    uint32_t lo = addr & ~0xfffu, hi = (addr + size + 0xfffu) & ~0xfffu;
    if (lo < G_VALLOC_LO || hi > G_VALLOC_HI || hi <= lo) { pthread_mutex_unlock(&va_mx); *err = 487; return 0; }
    uint32_t ab = va_alloc_base[(lo - G_VALLOC_LO) >> 16];
    if (!ab || va_alloc_base[(hi - 1 - G_VALLOC_LO) >> 16] != ab) { pthread_mutex_unlock(&va_mx); *err = 487; return 0; }
    mem_commit(lo, hi - lo);
    va_set_committed(lo, hi, 1);
    prot_set(lo, hi, prot);
    pthread_mutex_unlock(&va_mx);
    return lo;
}
/* VirtualFree: MEM_DECOMMIT 0x4000 (pages read as zero when committed again), MEM_RELEASE 0x8000 */
int g_vfree(uint32_t addr, uint32_t size, uint32_t type, uint32_t *err) {
    uint32_t err_unused;
    if (!err) err = &err_unused;   /* host callers (vkthunk) pass NULL */
    *err = 0;
    if (addr < G_VALLOC_LO || addr >= G_VALLOC_HI) { *err = 487; return 0; }
    pthread_mutex_lock(&va_mx);
    uint32_t g = (addr - G_VALLOC_LO) >> 16, ab = va_alloc_base[g];
    if (!ab) { pthread_mutex_unlock(&va_mx); *err = 487; return 0; }
    if (type & 0x8000) {
        if (size || addr != ab) { pthread_mutex_unlock(&va_mx); *err = 87; return 0; }
        uint32_t ng = va_alloc_size[g] >> 16;
        mem_decommit(ab, ab + (ng << 16));
        va_set_committed(ab, ab + (ng << 16), 0);
        prot_set(ab, ab + (ng << 16), 0);
        for (uint32_t k = 0; k < ng; k++) va_alloc_base[g + k] = 0;
        va_alloc_size[g] = 0;
        if (g < va_hint) va_hint = g;
    } else if (type & 0x4000) {
        uint32_t lo = addr & ~0xfffu, hi = size ? (addr + size + 0xfffu) & ~0xfffu : ab + va_alloc_size[(ab - G_VALLOC_LO) >> 16];
        mem_decommit(lo, hi);
        va_set_committed(lo, hi, 0);
    } else { pthread_mutex_unlock(&va_mx); *err = 87; return 0; }
    pthread_mutex_unlock(&va_mx);
    return 1;
}

/* the protection a page has when nobody changed it: image pages from their section */
static uint32_t image_prot(uint32_t base, uint32_t a) {
    uint32_t nt = base + M4(base + 0x3c), nsec = M2(nt + 6), s = nt + 24 + M2(nt + 20);
    for (uint32_t i = 0; i < nsec; i++, s += 40) {
        uint32_t va = base + M4(s + 12), vs = M4(s + 8), ch = M4(s + 36);
        if (a >= va && a < va + ((vs + 0xfffu) & ~0xfffu)) {
            int x = (ch & 0x20000000u) != 0, w = (ch & 0x80000000u) != 0;
            return x ? (w ? 0x40 : 0x20) : (w ? 0x04 : 0x02);
        }
    }
    return 0x02;                                                     /* headers */
}
int g_vprotect(uint32_t addr, uint32_t size, uint32_t prot, uint32_t *old) {
    uint32_t lo = addr & ~0xfffu, hi = (addr + size + 0xfffu) & ~0xfffu;
    if (hi <= lo) hi = lo + 0x1000u;
    uint32_t mbi[7];
    g_vquery(lo, mbi);
    if (mbi[4] != 0x1000) return 0;                                  /* not committed */
    *old = mbi[5];
    pthread_mutex_lock(&va_mx);
    prot_set(lo, hi, prot & 0xff);
    pthread_mutex_unlock(&va_mx);
    if (g_vprotect_hook) g_vprotect_hook(addr, size, prot);
    return 1;
}

/* VirtualQuery: MEMORY_BASIC_INFORMATION {BaseAddress, AllocationBase, AllocationProtect,
 * RegionSize, State, Protect, Type}. States: MEM_COMMIT 0x1000, MEM_RESERVE 0x2000,
 * MEM_FREE 0x10000; types MEM_PRIVATE 0x20000, MEM_IMAGE 0x1000000. */
int win_stack_of(uint32_t a, uint32_t *lo, uint32_t *hi, uint32_t *teb);
uint32_t win_image_size(uint32_t base);
/* one page: its allocation base/protect, state, protect, type (0 state = free) */
typedef struct { uint32_t ab, aprot, state, prot, type, alloc_end; } PageInfo;
static void page_info(uint32_t a, PageInfo *p) {
    memset(p, 0, sizeof *p);
    uint32_t lo, hi, teb, m;
    if (a >= G_VALLOC_LO && a < G_VALLOC_HI) {
        uint32_t g = (a - G_VALLOC_LO) >> 16, ab = va_alloc_base[g];
        if (!ab) return;
        p->ab = ab; p->aprot = va_alloc_prot[(ab - G_VALLOC_LO) >> 16]; p->type = 0x20000;
        p->alloc_end = ab + va_alloc_size[(ab - G_VALLOC_LO) >> 16];
        p->state = va_is_committed(a) ? 0x1000 : 0x2000;
        p->prot = p->state == 0x1000 ? (page_prot[a >> 12] ? page_prot[a >> 12] : p->aprot) : 0;
        return;
    }
    if (a >= G_HEAP_LO && a < G_HEAP_HI) {
        p->ab = G_HEAP_LO; p->aprot = 4; p->type = 0x20000; p->alloc_end = G_HEAP_HI;
        p->state = a < heap_committed ? 0x1000 : 0x2000;
        p->prot = p->state == 0x1000 ? 4 : 0;
        return;
    }
    if (a >= G_STACKS && a < G_IMPORT && win_stack_of(a, &lo, &hi, &teb)) {
        p->ab = teb; p->aprot = 4; p->type = 0x20000; p->alloc_end = hi;
        if (a < teb + 0x1000u || a >= lo) { p->state = 0x1000; p->prot = page_prot[a >> 12] ? page_prot[a >> 12] : 4; }
        else p->state = 0x2000;                                      /* guard gap */
        return;
    }
    if (a >= G_IMPORT) { p->ab = G_IMPORT; p->aprot = 1; p->state = 0x2000; p->type = 0x20000; p->alloc_end = 0xFFFFF000u; return; }
    if ((m = mod_from_address(a)) != 0) {
        p->ab = m; p->aprot = 0x80; p->type = 0x1000000; p->state = 0x1000;
        p->alloc_end = m + ((win_image_size(m) + 0xfffu) & ~0xfffu);
        p->prot = page_prot[a >> 12] ? page_prot[a >> 12] : image_prot(m, a);
        return;
    }
}
int g_vquery(uint32_t a, uint32_t mbi[7]) {
    a &= ~0xfffu;
    PageInfo p, q;
    page_info(a, &p);
    uint32_t end = a + 0x1000u;
    if (!p.state) {                                                  /* free: up to the next used 64K granule */
        end = (a + 0x10000u) & ~0xffffu;
        while (end && end < 0xFFFF0000u) { page_info(end, &q); if (q.state) break; end += 0x10000u; }
        if (!end || end >= 0xFFFF0000u) end = 0xFFFF0000u;
        mbi[0] = a; mbi[1] = 0; mbi[2] = 0; mbi[3] = end - a; mbi[4] = 0x10000; mbi[5] = 1; mbi[6] = 0;
        return 1;
    }
    /* the heap has two parts, committed and not, each the same all through: no walk (it cost 1% of the main thread) */
    if (a >= G_HEAP_LO && a < G_HEAP_HI) { uint32_t hc = heap_committed; end = p.state == 0x1000 && hc > a ? hc : p.state == 0x1000 ? end : G_HEAP_HI; }
    else while (end < p.alloc_end && end) {
        page_info(end, &q);
        if (q.ab != p.ab || q.state != p.state || q.prot != p.prot) break;
        end += 0x1000u;
    }
    mbi[0] = a; mbi[1] = p.ab; mbi[2] = p.aprot; mbi[3] = end - a; mbi[4] = p.state; mbi[5] = p.prot; mbi[6] = p.type;
    return 1;
}
/* IsBadReadPtr and friends: one page's state, without looking for the region's end */
void g_page(uint32_t a, uint32_t *state, uint32_t *prot) { PageInfo p; page_info(a & ~0xfffu, &p); *state = p.state ? p.state : 0x10000; *prot = p.state ? p.prot : 1; }
uint32_t g_heap_used(void) { return heap_top - G_HEAP_LO; }

/* the old interface (shims written before VirtualFree worked): reserve and maybe commit */
uint32_t g_valloc(uint32_t addr, uint32_t size, int commit) {
    uint32_t err;
    return g_valloc_ex(addr, size, addr ? (commit ? 0x1000 : 0x2000) : (commit ? 0x3000 : 0x2000), 4, &err);
}

uint32_t g_strdup(const char *s) {
    uint32_t n = (uint32_t)strlen(s) + 1, a = g_malloc(n);
    memcpy(GP(a), s, n);
    return a;
}
