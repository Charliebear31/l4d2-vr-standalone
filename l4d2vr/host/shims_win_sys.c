/* KERNEL32 (stdcall), part 3: memory (Virtual*, heaps, Local/Global), system and version
 * queries, process functions, time, code pages and locale (NLS), FormatMessage, environment,
 * command line, lstr*. The machine it describes: Windows 10 22H2 (10.0.19045), 4 cores,
 * en-US, ANSI code page 1252, OEM 437. */
#define _FILE_OFFSET_BITS 64
#include "shims_win_common.h"
#include <time.h>
#include <errno.h>
#include <sched.h>
#include <unistd.h>
#include <ctype.h>
#include <strings.h>
#ifdef _WIN32
__declspec(dllimport) unsigned long __stdcall GetCurrentProcessorNumber(void);
#endif

#define S(name) static void shim_KERNEL32_##name(Cpu *c)
#define E(name) { "KERNEL32", #name, shim_KERNEL32_##name }
#define INVALID 0xffffffffu

/* Windows convention for string outputs: fits -> chars without the 0; too small -> size needed
 * including the 0 */
static uint32_t out_str(uint32_t buf, uint32_t cap, const char *utf8, int wide) {
    if (wide) {
        gwchar w[4096]; utf8_to_gw(utf8, w, 4096); uint32_t n = (uint32_t)gw_len(w);
        if (!buf || n + 1 > cap) return n + 1;
        memcpy(GP(buf), w, (n + 1) * 2); return n;
    }
    char a[4096]; win_utf8_to_ansi(utf8, a, sizeof a); uint32_t n = (uint32_t)strlen(a);
    if (!buf || n + 1 > cap) return n + 1;
    memcpy(GP(buf), a, n + 1); return n;
}

/* ================= virtual memory ================= */
static uint32_t valloc(uint32_t addr, uint32_t size, uint32_t type, uint32_t prot) {
    uint32_t err = 0, r = g_valloc_ex(addr, size, type, prot, &err);
    if (!r) g_last_error = err ? err : 8;
    return r;
}
S(VirtualAlloc) { RET_STD(4, valloc(ARG(0), ARG(1), ARG(2), ARG(3))); }
S(VirtualAllocEx) { RET_STD(5, valloc(ARG(1), ARG(2), ARG(3), ARG(4))); }
static int vfree(uint32_t a, uint32_t size, uint32_t type) {
    uint32_t err = 0; int r = g_vfree(a, size, type, &err);
    if (!r) g_last_error = err;
    return r;
}
S(VirtualFree) { RET_STD(3, vfree(ARG(0), ARG(1), ARG(2))); }
S(VirtualFreeEx) { RET_STD(4, vfree(ARG(1), ARG(2), ARG(3))); }
static int vprot(uint32_t a, uint32_t size, uint32_t prot, uint32_t oldp) {
    uint32_t old = 0;
    if (!oldp) { g_last_error = 998; return 0; }
    if (!g_vprotect(a, size, prot, &old)) { g_last_error = 487; return 0; }
    M4(oldp) = old;
    return 1;
}
S(VirtualProtect) { RET_STD(4, vprot(ARG(0), ARG(1), ARG(2), ARG(3))); }
S(VirtualProtectEx) { RET_STD(5, vprot(ARG(1), ARG(2), ARG(3), ARG(4))); }
static uint32_t vquery(uint32_t a, uint32_t out, uint32_t len) {
    if (len < 28) { g_last_error = 24; return 0; }
    if (a >= 0xFFFF0000u) { g_last_error = 87; return 0; }
    uint32_t mbi[7]; g_vquery(a, mbi);
    memcpy(GP(out), mbi, 28);
    return 28;
}
S(VirtualQuery) { RET_STD(3, vquery(ARG(0), ARG(1), ARG(2))); }
S(VirtualQueryEx) { RET_STD(4, vquery(ARG(1), ARG(2), ARG(3))); }
S(VirtualLock) { RET_STD(2, 1); }
S(VirtualUnlock) { RET_STD(2, 1); }
S(FlushInstructionCache) { if (g_flush_icache_hook && ARG(1)) g_flush_icache_hook(ARG(1), ARG(2)); RET_STD(3, 1); }
S(FlushProcessWriteBuffers) { __atomic_thread_fence(__ATOMIC_SEQ_CST); RET_STD(0, 0); }
void g_page(uint32_t a, uint32_t *state, uint32_t *prot);
static int readable(uint32_t a, uint32_t n) {
    if (!n) return 1;
    if (!a || a + n < a) return 0;
    for (uint32_t p = a & ~0xfffu; p < a + n; p += 0x1000u) {
        uint32_t st, pr; g_page(p, &st, &pr);
        if (st != 0x1000 || (pr & 0x101)) return 0;           /* not committed, NOACCESS, GUARD */
        if (p + 0x1000u < p) break;
    }
    return 1;
}
static int writable(uint32_t a, uint32_t n) {
    if (!readable(a, n)) return 0;
    for (uint32_t p = a & ~0xfffu; n && p < a + n; p += 0x1000u) {
        uint32_t st, pr; g_page(p, &st, &pr);
        if (!(pr & 0xCC)) return 0;                                /* READWRITE/WRITECOPY/EXECUTE_RW/_WC */
        if (p + 0x1000u < p) break;
    }
    return 1;
}
S(IsBadReadPtr) { RET_STD(2, !readable(ARG(0), ARG(1))); }
S(IsBadWritePtr) { RET_STD(2, !writable(ARG(0), ARG(1))); }
S(IsBadCodePtr) { RET_STD(1, !readable(ARG(0), 1)); }
S(IsBadStringPtrA) { RET_STD(2, !readable(ARG(0), 1)); }
S(IsBadStringPtrW) { RET_STD(2, !readable(ARG(0), 2)); }

/* ================= heaps =================
 * Every heap allocates from the guest heap (mem.c, thread-safe); a heap handle is a number. */
#define PROCESS_HEAP 0x00110000u
static pthread_mutex_t heap_mx = PTHREAD_MUTEX_INITIALIZER;
static uint32_t heaps[256]; static int nheaps;
static int heap_ok(uint32_t h) {
    if (h == PROCESS_HEAP) return 1;
    pthread_mutex_lock(&heap_mx);
    int ok = 0; for (int i = 0; i < nheaps; i++) if (heaps[i] == h) ok = 1;
    pthread_mutex_unlock(&heap_mx);
    return ok;
}
S(GetProcessHeap) { win_image_check(c, M4(ESP)); RET_STD(0, PROCESS_HEAP); }
S(GetProcessHeaps) { if (ARG(0) >= 1 && ARG(1)) M4(ARG(1)) = PROCESS_HEAP; RET_STD(2, 1); }
S(HeapCreate) {
    win_image_check(c, M4(ESP));
    static uint32_t next = 0x00120000u;
    pthread_mutex_lock(&heap_mx);
    uint32_t h = next; next += 0x10000u;
    if (nheaps < 256) heaps[nheaps++] = h;
    pthread_mutex_unlock(&heap_mx);
    RET_STD(3, h);
}
S(HeapDestroy) {
    uint32_t h = ARG(0);
    pthread_mutex_lock(&heap_mx);
    for (int i = 0; i < nheaps; i++) if (heaps[i] == h) { heaps[i] = heaps[--nheaps]; pthread_mutex_unlock(&heap_mx); RET_STD(1, 1); }
    pthread_mutex_unlock(&heap_mx);
    g_last_error = 6; RET_STD(1, 0);
}
static uint32_t halloc(uint32_t size, int zero) {
    uint32_t p = g_malloc(size ? size : 1);
    if (!p) { g_last_error = 8; return 0; }
    if (zero) memset(GP(p), 0, size ? size : 1);
    return p;
}
S(HeapAlloc) { RET_STD(3, halloc(ARG(2), (ARG(1) & 8) != 0)); }
S(HeapFree) { if (ARG(2)) g_free(ARG(2)); RET_STD(3, 1); }
/* flags: 8 HEAP_ZERO_MEMORY (the grown part), 0x10 HEAP_REALLOC_IN_PLACE_ONLY */
S(HeapReAlloc) {
    uint32_t p = ARG(2), n = ARG(3), flags = ARG(1);
    if (!p) { g_last_error = 87; RET_STD(4, 0); }
    uint32_t old = g_msize(p);
    if (flags & 0x10) {
        if (n <= old) RET_STD(4, p);
        g_last_error = 8; RET_STD(4, 0);
    }
    uint32_t q = g_realloc(p, n ? n : 1);
    if (!q) { g_last_error = 8; RET_STD(4, 0); }
    if ((flags & 8) && n > old) memset(GP(q + old), 0, n - old);
    RET_STD(4, q);
}
S(HeapSize) { RET_STD(3, ARG(2) ? g_msize(ARG(2)) : INVALID); }
S(HeapValidate) { RET_STD(3, heap_ok(ARG(0))); }
S(HeapCompact) { RET_STD(2, 0x100000u); }
S(HeapLock) { RET_STD(1, 1); }
S(HeapUnlock) { RET_STD(1, 1); }
S(HeapWalk) { g_last_error = 259; RET_STD(2, 0); }
S(HeapSetInformation) { RET_STD(4, 1); }
/* HeapCompatibilityInformation (0): 2 = low-fragmentation heap */
S(HeapQueryInformation) {
    if (ARG(1) != 0) { g_last_error = 87; RET_STD(5, 0); }
    if (ARG(4)) M4(ARG(4)) = 4;
    if (ARG(3) < 4) { g_last_error = 24; RET_STD(5, 0); }
    M4(ARG(2)) = 2;
    RET_STD(5, 1);
}
/* Local/Global: movable blocks are handed out as fixed ones (Lock returns the same pointer) */
S(LocalAlloc) { RET_STD(2, halloc(ARG(1), (ARG(0) & 0x40) != 0)); }
S(LocalFree) { if (ARG(0)) g_free(ARG(0)); RET_STD(1, 0); }
S(LocalReAlloc) {
    uint32_t old = g_msize(ARG(0)), q = g_realloc(ARG(0), ARG(1) ? ARG(1) : 1);
    if (q && (ARG(2) & 0x40) && ARG(1) > old) memset(GP(q + old), 0, ARG(1) - old);
    RET_STD(3, q);
}
S(LocalSize) { RET_STD(1, g_msize(ARG(0))); }
S(LocalLock) { RET_STD(1, ARG(0)); }
S(LocalUnlock) { g_last_error = 0; RET_STD(1, 0); }
S(GlobalAlloc) { RET_STD(2, halloc(ARG(1), (ARG(0) & 0x40) != 0)); }
S(GlobalFree) { if (ARG(0)) g_free(ARG(0)); RET_STD(1, 0); }
S(GlobalReAlloc) {
    uint32_t old = g_msize(ARG(0)), q = g_realloc(ARG(0), ARG(1) ? ARG(1) : 1);
    if (q && (ARG(2) & 0x40) && ARG(1) > old) memset(GP(q + old), 0, ARG(1) - old);
    RET_STD(3, q);
}
S(GlobalSize) { RET_STD(1, g_msize(ARG(0))); }
S(GlobalLock) { RET_STD(1, ARG(0)); }
S(GlobalUnlock) { g_last_error = 0; RET_STD(1, 0); }
S(GlobalHandle) { RET_STD(1, ARG(0)); }
S(GlobalFlags) { RET_STD(1, 0); }

/* ================= memory status ================= */
static uint32_t va_used(void) { return g_heap_used() + 0x0C000000u; }      /* heap + images/stacks, roughly */
/* MEMORYSTATUS (32): a large-address-aware 32-bit process on 64-bit Windows */
S(GlobalMemoryStatus) {
    uint32_t o = ARG(0);
    M4(o) = 32; M4(o + 4) = 30;
    M4(o + 8) = 0xFFFFFFFFu; M4(o + 12) = 0xFFFFFFFFu;            /* phys (clamped like Windows) */
    M4(o + 16) = 0xFFFFFFFFu; M4(o + 20) = 0xFFFFFFFFu;           /* page file */
    M4(o + 24) = 0xFFFE0000u; M4(o + 28) = 0xFFFE0000u - va_used();
    RET_STD(1, 0);
}
/* MEMORYSTATUSEX (64) */
S(GlobalMemoryStatusEx) {
    uint32_t o = ARG(0);
    if (M4(o) != 64) { g_last_error = 87; RET_STD(1, 0); }
    M4(o + 4) = 30;
    M8(o + 8) = 16ull << 30; M8(o + 16) = 11ull << 30;
    M8(o + 24) = 32ull << 30; M8(o + 32) = 24ull << 30;
    M8(o + 40) = 0xFFFE0000ull; M8(o + 48) = 0xFFFE0000ull - va_used(); M8(o + 56) = 0;
    RET_STD(1, 1);
}
/* PROCESS_MEMORY_COUNTERS(_EX): cb, PageFaultCount, then 8 (9) sizes */
S(K32GetProcessMemoryInfo) {
    uint32_t o = ARG(1), cb = ARG(2);
    if (cb < 40) { g_last_error = 24; RET_STD(3, 0); }
    uint32_t ws = va_used();
    memset(GP(o), 0, cb < 44 ? cb : 44);
    M4(o) = cb < 44 ? 40 : 44; M4(o + 4) = 100000;
    M4(o + 8) = ws; M4(o + 12) = ws; M4(o + 16) = 0x80000; M4(o + 20) = 0x80000; M4(o + 24) = 0x20000; M4(o + 28) = 0x20000;
    M4(o + 32) = ws; M4(o + 36) = ws;
    if (cb >= 44) M4(o + 40) = ws;
    RET_STD(3, 1);
}

/* ================= system ================= */
static void sysinfo(uint32_t o, int native) {
    memset(GP(o), 0, 36);
    M2(o) = native ? 9 : 0;                     /* PROCESSOR_ARCHITECTURE_AMD64 / INTEL */
    M4(o + 4) = 4096; M4(o + 8) = 0x10000u; M4(o + 12) = 0xFFFEFFFFu;
    M4(o + 16) = 0xF; M4(o + 20) = 4; M4(o + 24) = native ? 8664 : 586; M4(o + 28) = 0x10000u;
    M2(o + 32) = 6; M2(o + 34) = 0x9E0A;
}
S(GetSystemInfo) { sysinfo(ARG(0), 0); RET_STD(1, 0); }
S(GetNativeSystemInfo) { sysinfo(ARG(0), 1); RET_STD(1, 0); }
S(IsWow64Process) { if (ARG(1)) M4(ARG(1)) = 1; RET_STD(2, 1); }
S(GetActiveProcessorCount) { RET_STD(1, 4); }
S(GetMaximumProcessorCount) { RET_STD(1, 4); }
S(GetActiveProcessorGroupCount) { RET_STD(0, 1); }
/* SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX (32-bit): 4 cores, one package, one group,
 * L1d/L1i/L2 per core, a shared L3 */
static uint32_t lpi_put(uint32_t o, uint32_t cap, uint32_t at, uint32_t rel, uint32_t size, const uint8_t *body) {
    if (o && at + size <= cap) { M4(o + at) = rel; M4(o + at + 4) = size; memcpy(GP(o + at + 8), body, size - 8); }
    return at + size;
}
static uint32_t lpi_all(uint32_t want, uint32_t o, uint32_t cap) {
    uint32_t at = 0; uint8_t b[80];
    for (int k = 0; k < 4 && (want == 0 || want == 0xffff); k++) {           /* cores */
        memset(b, 0, sizeof b); b[0] = 0; /* Flags: no SMT */ b[22] = 1; /* GroupCount */
        uint32_t mask = 1u << k; memcpy(b + 24, &mask, 4);
        at = lpi_put(o, cap, at, 0, 44, b);
    }
    if (want == 1 || want == 0xffff) {                                      /* NUMA node 0 */
        memset(b, 0, sizeof b); uint32_t mask = 0xF; memcpy(b + 24, &mask, 4);
        at = lpi_put(o, cap, at, 1, 44, b);
    }
    if (want == 2 || want == 0xffff) {                                      /* caches */
        struct { uint8_t lvl; uint32_t size, type; } cs[13];
        int n = 0;
        for (int k = 0; k < 4; k++) { cs[n].lvl = 1; cs[n].size = 32768; cs[n++].type = 2; cs[n].lvl = 1; cs[n].size = 32768; cs[n++].type = 1; cs[n].lvl = 2; cs[n].size = 262144; cs[n++].type = 0; }
        cs[n].lvl = 3; cs[n].size = 8u << 20; cs[n++].type = 0;
        for (int i = 0; i < n; i++) {
            memset(b, 0, sizeof b);
            b[0] = cs[i].lvl; b[1] = cs[i].lvl == 3 ? 16 : 8; uint16_t line = 64; memcpy(b + 2, &line, 2);
            memcpy(b + 4, &cs[i].size, 4); memcpy(b + 8, &cs[i].type, 4);
            uint16_t gc = 1; memcpy(b + 30, &gc, 2);
            uint32_t mask = cs[i].lvl == 3 ? 0xF : 1u << (i / 3); memcpy(b + 32, &mask, 4);
            at = lpi_put(o, cap, at, 2, 52, b);
        }
    }
    if (want == 3 || want == 0xffff) {                                      /* package */
        memset(b, 0, sizeof b); b[22] = 1; uint32_t mask = 0xF; memcpy(b + 24, &mask, 4);
        at = lpi_put(o, cap, at, 3, 44, b);
    }
    if (want == 4 || want == 0xffff) {                                      /* group */
        memset(b, 0, sizeof b); b[0] = 1; b[2] = 1; b[24] = 4; b[25] = 4; uint32_t mask = 0xF; memcpy(b + 64, &mask, 4);
        at = lpi_put(o, cap, at, 4, 76, b);
    }
    return at;
}
S(GetLogicalProcessorInformationEx) {
    uint32_t want = ARG(0), o = ARG(1), lenp = ARG(2);
    if (want > 4 && want != 0xffff) { g_last_error = 87; RET_STD(3, 0); }
    uint32_t need = lpi_all(want, 0, 0), cap = lenp ? M4(lenp) : 0;
    if (lenp) M4(lenp) = need;
    if (!o || cap < need) { g_last_error = 122; RET_STD(3, 0); }
    lpi_all(want, o, cap);
    RET_STD(3, 1);
}
/* SYSTEM_LOGICAL_PROCESSOR_INFORMATION (24 bytes on x86): mask, relationship, 16-byte union */
S(GetLogicalProcessorInformation) {
    uint32_t o = ARG(0), lenp = ARG(1), n = 6, need = n * 24;
    if (M4(lenp) < need) { M4(lenp) = need; g_last_error = 122; RET_STD(2, 0); }
    memset(GP(o), 0, need);
    for (uint32_t k = 0; k < 4; k++) { M4(o + 24 * k) = 1u << k; M4(o + 24 * k + 4) = 0; }
    M4(o + 96) = 0xF; M4(o + 100) = 3;                                     /* package */
    M4(o + 120) = 0xF; M4(o + 124) = 1;                                    /* NUMA node 0 */
    M4(lenp) = need;
    RET_STD(2, 1);
}
#if !defined(_WIN32) && (defined(__linux__) || defined(__ANDROID__))
int sched_getcpu(void);
#endif
S(GetCurrentProcessorNumber) {
#if defined(_WIN32)
    RET_STD(0, GetCurrentProcessorNumber() & 3);
#elif defined(__linux__) || defined(__ANDROID__)
    int k = sched_getcpu(); RET_STD(0, k < 0 ? 0 : (uint32_t)k & 3);
#else
    RET_STD(0, 0);
#endif
}
/* PF_* answers for the translated x86 code: SSE/SSE2/SSE3, cmpxchg8b, rdtsc; no fastfail */
S(IsProcessorFeaturePresent) {
    win_image_check(c, M4(ESP));
    uint32_t f = ARG(0);
    static const uint8_t yes[64] = { [2] = 1, [3] = 1, [6] = 1, [8] = 1, [9] = 1, [10] = 1, [12] = 1, [13] = 1, [17] = 1, [20] = 1 };
    RET_STD(1, f < 64 ? yes[f] : 0);
}
/* OSVERSIONINFO(EX)A 148/156, W 276/284 */
static int version_ex(uint32_t o, int wide) {
    uint32_t sz = M4(o), base = wide ? 276 : 148;
    if (sz != base && sz != base + 8) { g_last_error = 122; return 0; }
    memset(GP(o + 4), 0, sz - 4);
    M4(o + 4) = 10; M4(o + 8) = 0; M4(o + 12) = 19045; M4(o + 16) = 2;
    if (sz == base + 8) { M2(o + base) = 0; M2(o + base + 2) = 0; M2(o + base + 4) = 0x100; M1(o + base + 6) = 1; }
    return 1;
}
S(GetVersionExA) { RET_STD(1, version_ex(ARG(0), 0)); }
S(GetVersionExW) { RET_STD(1, version_ex(ARG(0), 1)); }
S(GetVersion) { RET_STD(0, (19045u << 16) | 10u); }
/* VerifyVersionInfo: Windows 10 satisfies every ">= some version" question a game asks */
S(VerifyVersionInfoA) { RET_STD(4, 1); }
S(VerifyVersionInfoW) { RET_STD(4, 1); }
S(VerSetConditionMask) { uint64_t m = ARG(0) | (uint64_t)ARG(1) << 32; uint32_t type = ARG(2), cond = ARG(3) & 7;
    for (int i = 0; i < 8; i++) if (type & (1u << i)) m |= (uint64_t)cond << (3 * i);
    RET_STD64(4, m); }
#define COMPUTER "L4D2VR"
static uint32_t comp_name(uint32_t buf, uint32_t sizep, int wide) {
    uint32_t n = (uint32_t)strlen(COMPUTER);
    if (!sizep) { g_last_error = 87; return 0; }
    if (M4(sizep) <= n) { M4(sizep) = n + 1; g_last_error = 111; return 0; }
    out_str(buf, M4(sizep), COMPUTER, wide);
    M4(sizep) = n;
    return 1;
}
S(GetComputerNameA) { RET_STD(2, comp_name(ARG(0), ARG(1), 0)); }
S(GetComputerNameW) { RET_STD(2, comp_name(ARG(0), ARG(1), 1)); }
S(GetComputerNameExA) { RET_STD(3, comp_name(ARG(1), ARG(2), 0)); }
S(GetComputerNameExW) { RET_STD(3, comp_name(ARG(1), ARG(2), 1)); }
S(GetSystemDirectoryA) { RET_STD(2, out_str(ARG(0), ARG(1), "C:\\Windows\\system32", 0)); }
S(GetSystemDirectoryW) { RET_STD(2, out_str(ARG(0), ARG(1), "C:\\Windows\\system32", 1)); }
S(GetSystemWow64DirectoryA) { RET_STD(2, out_str(ARG(0), ARG(1), "C:\\Windows\\SysWOW64", 0)); }
S(GetSystemWow64DirectoryW) { RET_STD(2, out_str(ARG(0), ARG(1), "C:\\Windows\\SysWOW64", 1)); }
S(GetWindowsDirectoryA) { RET_STD(2, out_str(ARG(0), ARG(1), "C:\\Windows", 0)); }
S(GetWindowsDirectoryW) { RET_STD(2, out_str(ARG(0), ARG(1), "C:\\Windows", 1)); }
S(GetSystemWindowsDirectoryA) { RET_STD(2, out_str(ARG(0), ARG(1), "C:\\Windows", 0)); }
S(GetSystemWindowsDirectoryW) { RET_STD(2, out_str(ARG(0), ARG(1), "C:\\Windows", 1)); }
/* win.ini: empty, every key reads its default */
S(GetProfileStringA) {
    const char *d = ARG(2) ? (const char *)GP(ARG(2)) : "";
    uint32_t cap = ARG(4); if (!cap) RET_STD(5, 0);
    uint32_t n = w_min((uint32_t)strlen(d), cap - 1);
    memcpy(GP(ARG(3)), d, n); M1(ARG(3) + n) = 0;
    RET_STD(5, n);
}
S(GetProfileStringW) {
    uint32_t cap = ARG(4); if (!cap) RET_STD(5, 0);
    uint32_t n = 0;
    if (ARG(2)) { const gwchar *d = GP(ARG(2)); n = w_min((uint32_t)gw_len(d), cap - 1); memcpy(GP(ARG(3)), d, n * 2); }
    M2(ARG(3) + 2 * n) = 0;
    RET_STD(5, n);
}
S(GetProfileIntA) { RET_STD(3, ARG(2)); }
S(GetPrivateProfileIntA) { RET_STD(4, ARG(2)); }
S(Beep) { static int said; if (said++ < 5) host_log("Beep(%u Hz, %u ms)", ARG(0), ARG(1)); RET_STD(2, 1); }
S(AreFileApisANSI) { RET_STD(0, 1); }
S(SetFileApisToANSI) { RET_STD(0, 0); }
S(SetFileApisToOEM) { RET_STD(0, 0); }
S(SetHandleCount) { RET_STD(1, ARG(0)); }

/* ================= process ================= */
S(GetCurrentProcess) { RET_STD(0, W_CUR_PROC); }
S(GetCurrentProcessId) { win_image_check(c, M4(ESP)); RET_STD(0, W_PID); }
S(GetProcessId) { RET_STD(1, W_PID); }
S(ExitProcess) {
    host_log("ExitProcess(%u) from before %08x", ARG(0), M4(ESP));
    fflush(0);
    exit((int)ARG(0));
}
static int own_process(uint32_t h) { return h == W_CUR_PROC; }
S(TerminateProcess) {
    if (own_process(ARG(0))) { host_log("TerminateProcess(self, %u) from before %08x", ARG(1), M4(ESP)); fflush(0); exit((int)ARG(1)); }
    g_last_error = 5; RET_STD(2, 0);
}
S(GetExitCodeProcess) { if (ARG(1)) M4(ARG(1)) = 259; RET_STD(2, 1); }
static uint64_t start_ft;
static uint64_t now_ft(void) { return (host_wall_ms() + 11644473600000ull) * 10000ull; }
S(GetProcessTimes) {
    if (!start_ft) start_ft = now_ft() - host_time_ns() / 100;
    M8(ARG(1)) = start_ft; M8(ARG(2)) = 0;
    uint64_t user = (uint64_t)clock() * (10000000ull / CLOCKS_PER_SEC);
    M8(ARG(3)) = user / 10; M8(ARG(4)) = user;
    RET_STD(5, 1);
}
S(GetProcessAffinityMask) { if (ARG(1)) M4(ARG(1)) = 0xF; if (ARG(2)) M4(ARG(2)) = 0xF; RET_STD(3, 1); }
S(SetProcessAffinityMask) { RET_STD(2, ARG(1) & 0xF ? 1 : 0); }
S(SetPriorityClass) { RET_STD(2, 1); }
S(GetPriorityClass) { RET_STD(1, 0x20); }
S(SetProcessPriorityBoost) { RET_STD(2, 1); }
S(SetProcessWorkingSetSize) { RET_STD(3, 1); }
S(GetProcessVersion) { RET_STD(1, 0x00060000u); }
/* another program cannot be started from here */
static void log_cmd(uint32_t app, uint32_t cmd, int wide) {
    char a[600] = "", b[1200] = "";
    if (app) { if (wide) gw_to_utf8(GP(app), a, sizeof a); else win_ansi_to_utf8(GP(app), a, sizeof a); }
    if (cmd) { if (wide) gw_to_utf8(GP(cmd), b, sizeof b); else win_ansi_to_utf8(GP(cmd), b, sizeof b); }
    host_log("CreateProcess(%s, %s) refused: no other programs here", a, b);
}
S(CreateProcessA) { log_cmd(ARG(0), ARG(1), 0); g_last_error = 2; RET_STD(10, 0); }
S(CreateProcessW) { log_cmd(ARG(0), ARG(1), 1); g_last_error = 2; RET_STD(10, 0); }
S(WinExec) { log_cmd(0, ARG(0), 0); RET_STD(2, 2); }
S(OpenProcess) { if (ARG(2) == W_PID) RET_STD(3, W_CUR_PROC); g_last_error = 87; RET_STD(3, 0); }
/* job objects: accepted and remembered by nobody */
typedef struct { WinObjHdr hdr; } Job;
static void job_release(void *p) { free(p); }
static uint32_t job_new(void) { Job *j = calloc(1, sizeof *j); j->hdr.refs = 1; j->hdr.release = job_release; return handle_new(H_MISC, j); }
S(CreateJobObjectA) { RET_STD(2, job_new()); }
S(CreateJobObjectW) { RET_STD(2, job_new()); }
S(AssignProcessToJobObject) { RET_STD(2, 1); }
S(SetInformationJobObject) { RET_STD(4, 1); }
S(QueryInformationJobObject) { if (ARG(3)) memset(GP(ARG(2)), 0, ARG(3)); if (ARG(4)) M4(ARG(4)) = ARG(3); RET_STD(5, 1); }
S(IsProcessInJob) { if (ARG(2)) M4(ARG(2)) = 0; RET_STD(3, 1); }

/* ---- command line, startup info ---- */
S(GetCommandLineA) {
    static uint32_t s;
    if (!s) { const char *u = host_command_line(); size_t n = strlen(u) + 1; char *a = malloc(n); win_utf8_to_ansi(u, a, n); s = g_strdup(a); free(a); }
    RET_STD(0, s);
}
S(GetCommandLineW) {
    static uint32_t s;
    if (!s) { const char *u = host_command_line(); size_t n = strlen(u) + 1; s = g_malloc((uint32_t)n * 2); utf8_to_gw(u, GP(s), n); }
    RET_STD(0, s);
}
static void startup_info(uint32_t o) {
    memset(GP(o), 0, 68); M4(o) = 68;
    M2(o + 48) = 1;                                     /* wShowWindow SW_SHOWNORMAL (flags 0: unused) */
}
S(GetStartupInfoA) { startup_info(ARG(0)); RET_STD(1, 0); }
S(GetStartupInfoW) { startup_info(ARG(0)); RET_STD(1, 0); }

/* ================= time ================= */
S(GetTickCount) { win_image_check(c, M4(ESP)); RET_STD(0, (uint32_t)(host_time_ns() / 1000000ull)); }
S(GetTickCount64) { RET_STD64(0, host_time_ns() / 1000000ull); }
S(QueryPerformanceFrequency) { M8(ARG(0)) = 10000000ull; RET_STD(1, 1); }
S(QueryPerformanceCounter) { win_image_check(c, M4(ESP)); M8(ARG(0)) = host_time_ns() / 100ull; RET_STD(1, 1); }
S(GetSystemTimeAsFileTime) { win_image_check(c, M4(ESP)); M8(ARG(0)) = now_ft(); RET_STD(1, 0); }
S(GetSystemTimePreciseAsFileTime) { win_image_check(c, M4(ESP)); M8(ARG(0)) = now_ft(); RET_STD(1, 0); }
S(QueryUnbiasedInterruptTime) { M8(ARG(0)) = host_time_ns() / 100ull; RET_STD(1, 1); }

/* days since 1601-01-01 <-> civil date (proleptic Gregorian) */
static int64_t days_from_civil(int64_t y, int m, int d) {
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    int64_t yoe = y - era * 400;
    int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468 + 134774;                /* 1970 -> 1601 */
}
static void civil_from_days(int64_t z, int *y, int *m, int *d) {
    z -= 134774; z += 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    int64_t doe = z - era * 146097;
    int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t yy = yoe + era * 400;
    int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    int64_t mp = (5 * doy + 2) / 153;
    *d = (int)(doy - (153 * mp + 2) / 5 + 1);
    *m = (int)(mp < 10 ? mp + 3 : mp - 9);
    *y = (int)(yy + (*m <= 2));
}
/* SYSTEMTIME: year, month, dayOfWeek, day, hour, minute, second, ms (8 WORDs) */
static void ft_to_st(uint64_t ft, uint32_t o) {
    uint64_t ms = ft / 10000ull;
    int64_t days = (int64_t)(ms / 86400000ull);
    uint32_t rem = (uint32_t)(ms % 86400000ull);
    int y, m, d; civil_from_days(days, &y, &m, &d);
    M2(o) = (uint16_t)y; M2(o + 2) = (uint16_t)m; M2(o + 4) = (uint16_t)((days + 1) % 7); M2(o + 6) = (uint16_t)d;
    M2(o + 8) = (uint16_t)(rem / 3600000); M2(o + 10) = (uint16_t)(rem / 60000 % 60); M2(o + 12) = (uint16_t)(rem / 1000 % 60); M2(o + 14) = (uint16_t)(rem % 1000);
}
static int st_to_ft(uint32_t o, uint64_t *ft) {
    int y = M2(o), m = M2(o + 2), d = M2(o + 6), h = M2(o + 8), mi = M2(o + 10), s = M2(o + 12), ms = M2(o + 14);
    static const int mdays[12] = { 31, 29, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    if (y < 1601 || y > 30827 || m < 1 || m > 12 || d < 1 || d > mdays[m - 1] || h > 23 || mi > 59 || s > 59 || ms > 999) return 0;
    if (m == 2 && d == 29 && !((y % 4 == 0 && y % 100) || y % 400 == 0)) return 0;
    int64_t days = days_from_civil(y, m, d);
    *ft = ((uint64_t)days * 86400000ull + (uint64_t)h * 3600000ull + (uint64_t)mi * 60000ull + (uint64_t)s * 1000ull + (uint64_t)ms) * 10000ull;
    return 1;
}
/* the host's offset from UTC in minutes (local = UTC + offset), now */
static int32_t local_offset_min(void) {
    time_t t = time(0);
    struct tm g, lt;
#ifdef _WIN32
    g = *gmtime(&t);                    /* the MS C runtime keeps these buffers per thread */
    lt = *localtime(&t);
#else
    gmtime_r(&t, &g);
    localtime_r(&t, &lt);
#endif
    g.tm_isdst = -1;
    time_t l = mktime(&g);
    int32_t off = (int32_t)((int64_t)t - (int64_t)l) / 60;
    if (lt.tm_isdst > 0 && g.tm_isdst <= 0) off += 60;
    return off;
}
S(GetSystemTime) { ft_to_st(now_ft(), ARG(0)); RET_STD(1, 0); }
S(GetLocalTime) { ft_to_st(now_ft() + (int64_t)local_offset_min() * 600000000ll, ARG(0)); RET_STD(1, 0); }
S(SetLocalTime) { g_last_error = 1314; RET_STD(1, 0); }
S(SetSystemTime) { g_last_error = 1314; RET_STD(1, 0); }
S(FileTimeToSystemTime) {
    uint64_t ft = M8(ARG(0));
    if (ft >= 0x8000000000000000ull) { g_last_error = 87; RET_STD(2, 0); }
    ft_to_st(ft, ARG(1)); RET_STD(2, 1);
}
S(SystemTimeToFileTime) { uint64_t ft; if (!st_to_ft(ARG(0), &ft)) { g_last_error = 87; RET_STD(2, 0); } M8(ARG(1)) = ft; RET_STD(2, 1); }
S(FileTimeToLocalFileTime) { M8(ARG(1)) = M8(ARG(0)) + (int64_t)local_offset_min() * 600000000ll; RET_STD(2, 1); }
S(LocalFileTimeToFileTime) { M8(ARG(1)) = M8(ARG(0)) - (int64_t)local_offset_min() * 600000000ll; RET_STD(2, 1); }
S(CompareFileTime) { uint64_t a = M8(ARG(0)), b = M8(ARG(1)); RET_STD(2, a < b ? INVALID : a > b ? 1 : 0); }
/* DOS date: (year-1980)<<9 | month<<5 | day; time: hour<<11 | min<<5 | sec/2 */
S(FileTimeToDosDateTime) {
    uint32_t st = g_malloc(16); ft_to_st(M8(ARG(0)), st);
    int y = M2(st);
    if (y < 1980 || y > 2107) { g_free(st); g_last_error = 87; RET_STD(3, 0); }
    if (ARG(1)) M2(ARG(1)) = (uint16_t)((y - 1980) << 9 | M2(st + 2) << 5 | M2(st + 6));
    if (ARG(2)) M2(ARG(2)) = (uint16_t)(M2(st + 8) << 11 | M2(st + 10) << 5 | M2(st + 12) / 2);
    g_free(st);
    RET_STD(3, 1);
}
S(DosDateTimeToFileTime) {
    uint32_t dd = ARG(0) & 0xffff, dt = ARG(1) & 0xffff, st = g_malloc(16);
    M2(st) = (uint16_t)((dd >> 9) + 1980); M2(st + 2) = (uint16_t)(dd >> 5 & 15); M2(st + 6) = (uint16_t)(dd & 31);
    M2(st + 8) = (uint16_t)(dt >> 11); M2(st + 10) = (uint16_t)(dt >> 5 & 63); M2(st + 12) = (uint16_t)((dt & 31) * 2); M2(st + 14) = 0;
    uint64_t ft; int ok = st_to_ft(st, &ft); g_free(st);
    if (!ok) { g_last_error = 87; RET_STD(3, 0); }
    M8(ARG(2)) = ft; RET_STD(3, 1);
}
/* TIME_ZONE_INFORMATION (172 bytes): the host's current offset, no daylight rules
 * (TIME_ZONE_ID_UNKNOWN) */
S(GetTimeZoneInformation) {
    uint32_t o = ARG(0); memset(GP(o), 0, 172);
    int32_t bias = -local_offset_min();
    M4(o) = (uint32_t)bias;
    utf8_to_gw("Local Standard Time", GP(o + 4), 32);
    utf8_to_gw("Local Daylight Time", GP(o + 88), 32);
    RET_STD(1, 0);
}
S(GetDynamicTimeZoneInformation) {
    uint32_t o = ARG(0); memset(GP(o), 0, 432);
    M4(o) = (uint32_t)-local_offset_min();
    utf8_to_gw("Local Standard Time", GP(o + 4), 32);
    utf8_to_gw("Local Daylight Time", GP(o + 88), 32);
    RET_STD(1, 0);
}
/* (tzi or 0 = current, in SYSTEMTIME, out SYSTEMTIME) */
static int tz_shift(uint32_t tzi, uint32_t in, uint32_t out, int to_local) {
    uint64_t ft; if (!st_to_ft(in, &ft)) { g_last_error = 87; return 0; }
    int32_t bias = tzi ? (int32_t)M4(tzi) : -local_offset_min();
    int64_t d = (int64_t)bias * 600000000ll;
    ft_to_st(to_local ? ft - (uint64_t)d : ft + (uint64_t)d, out);
    return 1;
}
S(SystemTimeToTzSpecificLocalTime) { RET_STD(3, tz_shift(ARG(0), ARG(1), ARG(2), 1)); }
S(TzSpecificLocalTimeToSystemTime) { RET_STD(3, tz_shift(ARG(0), ARG(1), ARG(2), 0)); }

/* ================= code pages ================= */
static const uint16_t cp1252_hi[32] = {
    0x20AC, 0x0081, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021, 0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0x008D, 0x017D, 0x008F,
    0x0090, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014, 0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x009D, 0x017E, 0x0178 };
static const uint16_t cp437_hi[128] = {
    0x00C7, 0x00FC, 0x00E9, 0x00E2, 0x00E4, 0x00E0, 0x00E5, 0x00E7, 0x00EA, 0x00EB, 0x00E8, 0x00EF, 0x00EE, 0x00EC, 0x00C4, 0x00C5,
    0x00C9, 0x00E6, 0x00C6, 0x00F4, 0x00F6, 0x00F2, 0x00FB, 0x00F9, 0x00FF, 0x00D6, 0x00DC, 0x00A2, 0x00A3, 0x00A5, 0x20A7, 0x0192,
    0x00E1, 0x00ED, 0x00F3, 0x00FA, 0x00F1, 0x00D1, 0x00AA, 0x00BA, 0x00BF, 0x2310, 0x00AC, 0x00BD, 0x00BC, 0x00A1, 0x00AB, 0x00BB,
    0x2591, 0x2592, 0x2593, 0x2502, 0x2524, 0x2561, 0x2562, 0x2556, 0x2555, 0x2563, 0x2551, 0x2557, 0x255D, 0x255C, 0x255B, 0x2510,
    0x2514, 0x2534, 0x252C, 0x251C, 0x2500, 0x253C, 0x255E, 0x255F, 0x255A, 0x2554, 0x2569, 0x2566, 0x2560, 0x2550, 0x256C, 0x2567,
    0x2568, 0x2564, 0x2565, 0x2559, 0x2558, 0x2552, 0x2553, 0x256B, 0x256A, 0x2518, 0x250C, 0x2588, 0x2584, 0x258C, 0x2590, 0x2580,
    0x03B1, 0x00DF, 0x0393, 0x03C0, 0x03A3, 0x03C3, 0x00B5, 0x03C4, 0x03A6, 0x0398, 0x03A9, 0x03B4, 0x221E, 0x03C6, 0x03B5, 0x2229,
    0x2261, 0x00B1, 0x2265, 0x2264, 0x2320, 0x2321, 0x00F7, 0x2248, 0x00B0, 0x2219, 0x00B7, 0x221A, 0x207F, 0x00B2, 0x25A0, 0x00A0 };
static uint32_t real_cp(uint32_t cp) {
    if (cp == 0 || cp == 3) return 1252;          /* CP_ACP, CP_THREAD_ACP */
    if (cp == 1 || cp == 2) return 437;           /* CP_OEMCP, CP_MACCP (close enough) */
    return cp;
}
static int cp_known(uint32_t cp) { cp = real_cp(cp); return cp == 1252 || cp == 437 || cp == 65001 || cp == 20127 || cp == 28591 || cp == 1200; }
static uint16_t sb_to_u(uint32_t cp, uint8_t b) {
    if (b < 0x80) return b;
    if (cp == 1252) return b < 0xA0 ? cp1252_hi[b - 0x80] : b;
    if (cp == 437) return cp437_hi[b - 0x80];
    if (cp == 20127) return '?';
    return b;                                       /* 28591 */
}
static int u_to_sb(uint32_t cp, uint32_t u) {     /* -1 = not in the code page */
    if (u < 0x80) return (int)u;
    if (cp == 20127) return -1;
    if (cp == 28591) return u < 0x100 ? (int)u : -1;
    if (cp == 1252) {
        if (u >= 0xA0 && u < 0x100) return (int)u;
        for (int i = 0; i < 32; i++) if (cp1252_hi[i] == u) return 0x80 + i;
        return -1;
    }
    for (int i = 0; i < 128; i++) if (cp437_hi[i] == u) return 0x80 + i;
    return -1;
}
/* bytes -> UTF-16; n = -1: up to and including the 0. Returns units written (or needed when
 * cap == 0), -1 = invalid UTF-8 with strict set */
static int mb_to_wide(uint32_t cp, const uint8_t *s, int n, gwchar *out, int cap, int strict) {
    cp = real_cp(cp);
    if (n < 0) n = (int)strlen((const char *)s) + 1;
    int o = 0;
#define PUT(u) do { if (cap) { if (o >= cap) return -2; out[o] = (gwchar)(u); } o++; } while (0)
    if (cp != 65001) { for (int i = 0; i < n; i++) PUT(sb_to_u(cp, s[i])); return o; }
    for (int i = 0; i < n; ) {
        uint32_t b = s[i], u, need;
        if (b < 0x80) { PUT(b); i++; continue; }
        if (b >= 0xC2 && b <= 0xDF) { u = b & 0x1F; need = 1; }
        else if (b >= 0xE0 && b <= 0xEF) { u = b & 0x0F; need = 2; }
        else if (b >= 0xF0 && b <= 0xF4) { u = b & 0x07; need = 3; }
        else { if (strict) return -1; PUT(0xFFFD); i++; continue; }
        uint32_t k;
        for (k = 1; k <= need; k++) { if (i + (int)k >= n || (s[i + k] & 0xC0) != 0x80) break; u = u << 6 | (s[i + k] & 0x3F); }
        if (k <= need || (need == 2 && (u < 0x800 || (u >= 0xD800 && u <= 0xDFFF))) || (need == 3 && (u < 0x10000 || u > 0x10FFFF))) {
            if (strict) return -1;
            PUT(0xFFFD); i += (int)(k > 1 ? k : 1); continue;
        }
        i += (int)need + 1;
        if (u >= 0x10000) { u -= 0x10000; PUT(0xD800 | (u >> 10)); PUT(0xDC00 | (u & 0x3FF)); }
        else PUT(u);
    }
    return o;
#undef PUT
}
static int wide_to_mb(uint32_t cp, const gwchar *s, int n, uint8_t *out, int cap, uint8_t defc, int *used) {
    cp = real_cp(cp);
    if (n < 0) n = (int)gw_len(s) + 1;
    int o = 0;
#define PUTB(b) do { if (cap) { if (o >= cap) return -2; out[o] = (uint8_t)(b); } o++; } while (0)
    for (int i = 0; i < n; i++) {
        uint32_t u = s[i];
        if (cp == 65001) {
            if (u >= 0xD800 && u <= 0xDBFF && i + 1 < n && s[i + 1] >= 0xDC00 && s[i + 1] <= 0xDFFF) { u = 0x10000 + ((u - 0xD800) << 10) + (s[i + 1] - 0xDC00); i++; }
            else if (u >= 0xD800 && u <= 0xDFFF) u = 0xFFFD;
            if (u < 0x80) PUTB(u);
            else if (u < 0x800) { PUTB(0xC0 | u >> 6); PUTB(0x80 | (u & 63)); }
            else if (u < 0x10000) { PUTB(0xE0 | u >> 12); PUTB(0x80 | (u >> 6 & 63)); PUTB(0x80 | (u & 63)); }
            else { PUTB(0xF0 | u >> 18); PUTB(0x80 | (u >> 12 & 63)); PUTB(0x80 | (u >> 6 & 63)); PUTB(0x80 | (u & 63)); }
            continue;
        }
        int b = u_to_sb(cp, u);
        if (b < 0) {
            /* best fit for accented Latin letters: drop the accent */
            static const char fit[] = "AAAAAAACEEEEIIIIDNOOOOOxOUUUUYPsaaaaaaaceeeeiiiidnooooo/ouuuuypy";
            if (u >= 0xC0 && u < 0x100 && cp != 28591) b = (uint8_t)fit[u - 0xC0];
            else { b = defc; if (used) *used = 1; }
        }
        PUTB(b);
    }
    return o;
#undef PUTB
}
int win_mb_to_wide(uint32_t cp, const char *s, int n, gwchar *out, int cap) { int r = mb_to_wide(cp, (const uint8_t *)s, n, out, cap, 0); return r < 0 ? 0 : r; }
int win_wide_to_mb(uint32_t cp, const gwchar *s, int n, char *out, int cap) { int r = wide_to_mb(cp, s, n, (uint8_t *)out, cap, '?', 0); return r < 0 ? 0 : r; }
void win_ansi_to_utf8(const char *s, char *out, size_t cap) {
    size_t o = 0;
    for (; *s && o + 4 < cap; s++) {
        uint32_t u = sb_to_u(1252, (uint8_t)*s);
        if (u < 0x80) out[o++] = (char)u;
        else if (u < 0x800) { out[o++] = (char)(0xC0 | u >> 6); out[o++] = (char)(0x80 | (u & 63)); }
        else { out[o++] = (char)(0xE0 | u >> 12); out[o++] = (char)(0x80 | (u >> 6 & 63)); out[o++] = (char)(0x80 | (u & 63)); }
    }
    if (cap) out[o < cap ? o : cap - 1] = 0;
}
void win_utf8_to_ansi(const char *s, char *out, size_t cap) {
    if (!cap) return;
    size_t n = strlen(s);
    gwchar *w = malloc((n + 1) * 2);
    int k = mb_to_wide(65001, (const uint8_t *)s, (int)n, w, (int)n + 1, 0);
    if (k < 0) k = 0;
    int r = wide_to_mb(1252, w, k, (uint8_t *)out, (int)cap - 1, '?', 0);
    if (r < 0) r = (int)cap - 1;
    out[r] = 0;
    free(w);
}
/* MultiByteToWideChar(cp, flags, src, n, dst, cap): flags 8 = MB_ERR_INVALID_CHARS */
S(MultiByteToWideChar) {
    uint32_t cp = ARG(0), src = ARG(2), dst = ARG(4); int n = (int)ARG(3), cap = (int)ARG(5);
    if (!cp_known(cp) || !src || n == 0 || cap < 0 || (cap && !dst)) { g_last_error = cp_known(cp) ? 87 : 87; RET_STD(6, 0); }
    int r = mb_to_wide(cp, GP(src), n, cap ? GP(dst) : 0, cap, (ARG(1) & 8) != 0);
    if (r == -1) { g_last_error = 1113; RET_STD(6, 0); }
    if (r == -2) { g_last_error = 122; RET_STD(6, 0); }
    RET_STD(6, (uint32_t)r);
}
/* WideCharToMultiByte(cp, flags, src, n, dst, cap, defaultChar*, usedDefault*) */
S(WideCharToMultiByte) {
    uint32_t cp = ARG(0), src = ARG(2), dst = ARG(4); int n = (int)ARG(3), cap = (int)ARG(5);
    if (!cp_known(cp) || !src || n == 0 || cap < 0 || (cap && !dst)) { g_last_error = 87; RET_STD(8, 0); }
    if (real_cp(cp) == 65001 && (ARG(6) || ARG(7))) { g_last_error = 87; RET_STD(8, 0); }
    int used = 0;
    int r = wide_to_mb(cp, GP(src), n, cap ? GP(dst) : 0, cap, ARG(6) ? M1(ARG(6)) : '?', &used);
    if (ARG(7)) M4(ARG(7)) = (uint32_t)used;
    if (r == -2) { g_last_error = 122; RET_STD(8, 0); }
    RET_STD(8, (uint32_t)r);
}
S(GetACP) { RET_STD(0, 1252); }
S(GetOEMCP) { RET_STD(0, 437); }
S(IsValidCodePage) { RET_STD(1, cp_known(ARG(0)) && ARG(0) > 3); }
/* CPINFO: MaxCharSize, DefaultChar[2], LeadByte[12] (20 bytes) */
static int cp_info(uint32_t cp, uint32_t o) {
    if (!cp_known(cp)) { g_last_error = 87; return 0; }
    memset(GP(o), 0, 20);
    M4(o) = real_cp(cp) == 65001 ? 4 : 1; M1(o + 4) = '?';
    return 1;
}
S(GetCPInfo) { RET_STD(2, cp_info(ARG(0), ARG(1))); }
/* CPINFOEX: CPINFO + UnicodeDefaultChar (2) + CodePage (4) + name (MAX_PATH) */
S(GetCPInfoExA) {
    uint32_t o = ARG(2); if (!cp_info(ARG(0), o)) RET_STD(3, 0);
    M2(o + 18) = '?'; M4(o + 20) = real_cp(ARG(0));
    snprintf(GP(o + 24), 260, "%u", real_cp(ARG(0)));
    RET_STD(3, 1);
}
S(GetCPInfoExW) {
    uint32_t o = ARG(2); if (!cp_info(ARG(0), o)) RET_STD(3, 0);
    M2(o + 18) = '?'; M4(o + 20) = real_cp(ARG(0));
    char t[16]; snprintf(t, sizeof t, "%u", real_cp(ARG(0))); utf8_to_gw(t, GP(o + 24), 260);
    RET_STD(3, 1);
}
S(IsDBCSLeadByte) { RET_STD(1, 0); }
S(IsDBCSLeadByteEx) { RET_STD(2, 0); }

/* ================= character classes, case, comparison ================= */
static uint32_t to_upper_u(uint32_t u) {
    if (u >= 'a' && u <= 'z') return u - 32;
    if (u < 0x80) return u;
    if ((u >= 0xE0 && u <= 0xFE && u != 0xF7)) return u - 32;
    if (u == 0xFF) return 0x178;
    if (u >= 0x100 && u <= 0x17F) {
        if ((u >= 0x139 && u <= 0x148) || (u >= 0x179 && u <= 0x17E)) return (u & 1) ? u : u - 1;
        if (u == 0x131 || u == 0x138 || u == 0x149) return u == 0x131 ? 'I' : u;
        return (u & 1) ? u - 1 : u;
    }
    if (u >= 0x3B1 && u <= 0x3C9 && u != 0x3C2) return u - 32;
    if (u >= 0x430 && u <= 0x44F) return u - 32;
    if (u >= 0x450 && u <= 0x45F) return u - 80;
    if (u >= 0xFF41 && u <= 0xFF5A) return u - 32;
    return u;
}
static uint32_t to_lower_u(uint32_t u) {
    if (u >= 'A' && u <= 'Z') return u + 32;
    if (u < 0x80) return u;
    if (u >= 0xC0 && u <= 0xDE && u != 0xD7) return u + 32;
    if (u == 0x178) return 0xFF;
    if (u >= 0x100 && u <= 0x17F) {
        if ((u >= 0x139 && u <= 0x148) || (u >= 0x179 && u <= 0x17E)) return (u & 1) ? u + 1 : u;
        if (u == 0x130) return 'i';
        if (u == 0x131 || u == 0x138 || u == 0x149) return u;
        return (u & 1) ? u : u + 1;
    }
    if (u >= 0x391 && u <= 0x3A9) return u + 32;
    if (u >= 0x410 && u <= 0x42F) return u + 32;
    if (u >= 0x400 && u <= 0x40F) return u + 80;
    if (u >= 0xFF21 && u <= 0xFF3A) return u + 32;
    return u;
}
static int is_alpha_u(uint32_t u) {
    if (u < 0x80) return isalpha((int)u) != 0;
    if (u == 0xAA || u == 0xB5 || u == 0xBA) return 1;
    if (u >= 0xC0 && u <= 0x24F) return u != 0xD7 && u != 0xF7;
    if (u >= 0x370 && u <= 0x52F) return 1;
    if (u >= 0x3040 && u <= 0x9FFF) return 1;
    if (u >= 0xAC00 && u <= 0xD7A3) return 1;
    if ((u >= 0xFF21 && u <= 0xFF3A) || (u >= 0xFF41 && u <= 0xFF5A)) return 1;
    return 0;
}
/* CT_CTYPE1 flags */
static uint16_t ctype1(uint32_t u) {
    uint16_t f = 0x200;                                       /* C1_DEFINED */
    if (u < 0x20 || u == 0x7F || (u >= 0x80 && u < 0xA0)) f |= 0x20;
    if (u == ' ' || (u >= 9 && u <= 13) || u == 0xA0 || u == 0x3000) f |= 8;
    if (u == ' ' || u == 9 || u == 0xA0 || u == 0x3000) f |= 0x40;
    if (u >= '0' && u <= '9') f |= 4 | 0x80;
    if ((u >= 'a' && u <= 'f') || (u >= 'A' && u <= 'F')) f |= 0x80;
    if (is_alpha_u(u)) { f |= 0x100; if (to_lower_u(u) != u) f |= 1; else if (to_upper_u(u) != u || u == 0xDF) f |= 2; }
    else if (!(f & 0x2C) && u > ' ' && !(u >= '0' && u <= '9')) f |= 0x10;
    return f;
}
static uint16_t ctype2(uint32_t u) {
    if (u >= '0' && u <= '9') return 3;                       /* C2_EUROPENUMBER */
    if (u == ' ' || u == 0xA0) return 10;                     /* C2_WHITESPACE */
    if (u == 9) return 8;                                     /* C2_SEGMENTSEPARATOR */
    if (u == 10 || u == 13) return 7;                         /* C2_BLOCKSEPARATOR */
    if (u == 11 || u == 12) return 10;
    if (u < 0x20) return 0;
    if (is_alpha_u(u)) return 1;                              /* C2_LEFTTORIGHT */
    return 11;                                                /* C2_OTHERNEUTRAL */
}
static uint16_t ctype3(uint32_t u) {
    uint16_t f = 0;
    if (is_alpha_u(u)) f |= 0x8000;                           /* C3_ALPHA */
    if (!is_alpha_u(u) && !(u >= '0' && u <= '9') && u > ' ' && u != 0x7F) f |= 8;   /* C3_SYMBOL */
    if (u >= 0x3040 && u <= 0x9FFF) f |= 0x100;               /* C3_IDEOGRAPH-ish */
    return f;
}
static int string_type(uint32_t type, const gwchar *s, int n, uint32_t out) {
    if (n < 0) n = (int)gw_len(s) + 1;
    for (int i = 0; i < n; i++) M2(out + 2 * (uint32_t)i) = type == 1 ? ctype1(s[i]) : type == 2 ? ctype2(s[i]) : type == 4 ? ctype3(s[i]) : 0;
    if (type != 1 && type != 2 && type != 4) { g_last_error = 1004; return 0; }
    return 1;
}
S(GetStringTypeW) { RET_STD(4, string_type(ARG(0), GP(ARG(1)), (int)ARG(2), ARG(3))); }
S(GetStringTypeExW) { RET_STD(5, string_type(ARG(1), GP(ARG(2)), (int)ARG(3), ARG(4))); }
/* GetStringTypeA(locale, type, src, n, out) */
static int string_type_a(uint32_t type, uint32_t src, int n, uint32_t out) {
    const uint8_t *s = GP(src);
    if (n < 0) n = (int)strlen((const char *)s) + 1;
    gwchar *w = malloc((size_t)(n + 1) * 2);
    for (int i = 0; i < n; i++) w[i] = sb_to_u(1252, s[i]);
    int r = string_type(type, w, n, out);
    free(w);
    return r;
}
S(GetStringTypeA) { RET_STD(5, string_type_a(ARG(1), ARG(2), (int)ARG(3), ARG(4))); }
S(GetStringTypeExA) { RET_STD(5, string_type_a(ARG(1), ARG(2), (int)ARG(3), ARG(4))); }

/* sort order: case-insensitive first (letters by their upper case, punctuation before digits
 * before letters), then lower case before upper case, then code points */
static uint32_t sort_weight(uint32_t u, int ignore_case) {
    (void)ignore_case;
    uint32_t f = to_upper_u(u);
    if (f < 0x80) {
        if (isalpha((int)f)) return (0x3000 + f) << 2;
        if (isdigit((int)f)) return (0x2000 + f) << 2;
        return (0x1000 + f) << 2;
    }
    if (is_alpha_u(f)) {
        /* accented Latin letters sort right after their base letter */
        static const char base[] = "AAAAAAACEEEEIIIIDNOOOOO\0OUUUUYPSAAAAAAACEEEEIIIIDNOOOOO\0OUUUUYPY";
        if (f >= 0xC0 && f < 0x100 && base[f - 0xC0]) return ((0x3000 + (uint32_t)base[f - 0xC0]) << 2) + 1;
        return (0x10000 + f) << 2;
    }
    return (0x1000 + f) << 2;
}
static int compare_w(uint32_t flags, const gwchar *a, int na, const gwchar *b, int nb) {
    if (na < 0) na = (int)gw_len(a);
    if (nb < 0) nb = (int)gw_len(b);
    while (na > 0 && !a[na - 1]) na--;
    while (nb > 0 && !b[nb - 1]) nb--;
    int ic = (flags & 0x11) != 0, is = (flags & 4) != 0;
    int i = 0, j = 0, tie = 0;
    for (;;) {
        if (is) { while (i < na && !is_alpha_u(a[i]) && !(a[i] >= '0' && a[i] <= '9')) i++; while (j < nb && !is_alpha_u(b[j]) && !(b[j] >= '0' && b[j] <= '9')) j++; }
        if (i >= na || j >= nb) break;
        uint32_t wa = sort_weight(a[i], ic), wb = sort_weight(b[j], ic);
        if (wa != wb) return wa < wb ? 1 : 3;
        if (!tie && a[i] != b[j]) {
            if (!ic) {
                int la = to_lower_u(a[i]) == a[i], lb = to_lower_u(b[j]) == b[j];
                if (la != lb) tie = la ? 1 : 3;
                else tie = a[i] < b[j] ? 1 : 3;
            } else if (to_upper_u(a[i]) != to_upper_u(b[j])) tie = a[i] < b[j] ? 1 : 3;
        }
        i++; j++;
    }
    if (i < na) return 3;
    if (j < nb) return 1;
    return tie ? tie : 2;
}
static gwchar *ansi_dup(uint32_t g, int *n) {
    const uint8_t *s = GP(g);
    int len = *n < 0 ? (int)strlen((const char *)s) : *n;
    gwchar *w = malloc((size_t)(len + 1) * 2);
    for (int i = 0; i < len; i++) w[i] = sb_to_u(1252, s[i]);
    w[len] = 0; *n = len;
    return w;
}
S(CompareStringW) { if (!ARG(2) || !ARG(4)) { g_last_error = 87; RET_STD(6, 0); } RET_STD(6, compare_w(ARG(1), GP(ARG(2)), (int)ARG(3), GP(ARG(4)), (int)ARG(5))); }
S(CompareStringEx) { if (!ARG(2) || !ARG(4)) { g_last_error = 87; RET_STD(9, 0); } RET_STD(9, compare_w(ARG(1), GP(ARG(2)), (int)ARG(3), GP(ARG(4)), (int)ARG(5))); }
S(CompareStringOrdinal) {
    const gwchar *a = GP(ARG(0)), *b = GP(ARG(2)); int na = (int)ARG(1), nb = (int)ARG(3);
    if (na < 0) na = (int)gw_len(a); if (nb < 0) nb = (int)gw_len(b);
    for (int i = 0; i < na && i < nb; i++) {
        uint32_t x = ARG(4) ? to_upper_u(a[i]) : a[i], y = ARG(4) ? to_upper_u(b[i]) : b[i];
        if (x != y) RET_STD(5, x < y ? 1 : 3);
    }
    RET_STD(5, na < nb ? 1 : na > nb ? 3 : 2);
}
S(CompareStringA) {
    if (!ARG(2) || !ARG(4)) { g_last_error = 87; RET_STD(6, 0); }
    int na = (int)ARG(3), nb = (int)ARG(5);
    gwchar *a = ansi_dup(ARG(2), &na), *b = ansi_dup(ARG(4), &nb);
    int r = compare_w(ARG(1), a, na, b, nb);
    free(a); free(b);
    RET_STD(6, r);
}
static const gwchar empty_w[1] = { 0 };
static int cmp_w(uint32_t flags, uint32_t a, uint32_t b) {
    return compare_w(flags, a ? (const gwchar *)GP(a) : empty_w, -1, b ? (const gwchar *)GP(b) : empty_w, -1) - 2;
}
S(lstrcmpW) { RET_STD(2, (uint32_t)cmp_w(0, ARG(0), ARG(1))); }
S(lstrcmpiW) { RET_STD(2, (uint32_t)cmp_w(1, ARG(0), ARG(1))); }
static int cmp_a(uint32_t flags, uint32_t a, uint32_t b) {
    int na = -1, nb = -1;
    gwchar *x = a ? ansi_dup(a, &na) : 0, *y = b ? ansi_dup(b, &nb) : 0;
    int r = compare_w(flags, x ? x : empty_w, x ? na : 0, y ? y : empty_w, y ? nb : 0);
    free(x); free(y);
    return r - 2;
}
S(lstrcmpA) { RET_STD(2, (uint32_t)cmp_a(0, ARG(0), ARG(1))); }
S(lstrcmpiA) { RET_STD(2, (uint32_t)cmp_a(1, ARG(0), ARG(1))); }
S(lstrlenA) { RET_STD(1, ARG(0) ? (uint32_t)strlen(GP(ARG(0))) : 0); }
S(lstrlenW) { RET_STD(1, ARG(0) ? (uint32_t)gw_len(GP(ARG(0))) : 0); }
S(lstrcpyA) { strcpy(GP(ARG(0)), GP(ARG(1))); RET_STD(2, ARG(0)); }
S(lstrcpyW) { memmove(GP(ARG(0)), GP(ARG(1)), (gw_len(GP(ARG(1))) + 1) * 2); RET_STD(2, ARG(0)); }
S(lstrcpynA) {
    uint32_t n = ARG(2); if (!n) RET_STD(3, ARG(0));
    char *d = GP(ARG(0)); const char *s = GP(ARG(1)); uint32_t i = 0;
    for (; i + 1 < n && s[i]; i++) d[i] = s[i];
    d[i] = 0; RET_STD(3, ARG(0));
}
S(lstrcpynW) {
    uint32_t n = ARG(2); if (!n) RET_STD(3, ARG(0));
    gwchar *d = GP(ARG(0)); const gwchar *s = GP(ARG(1)); uint32_t i = 0;
    for (; i + 1 < n && s[i]; i++) d[i] = s[i];
    d[i] = 0; RET_STD(3, ARG(0));
}
S(lstrcatA) { strcat(GP(ARG(0)), GP(ARG(1))); RET_STD(2, ARG(0)); }
S(lstrcatW) { gwchar *d = GP(ARG(0)); size_t n = gw_len(d); memmove(d + n, GP(ARG(1)), (gw_len(GP(ARG(1))) + 1) * 2); RET_STD(2, ARG(0)); }

/* LCMapString: LCMAP_LOWERCASE 0x100, UPPERCASE 0x200, SORTKEY 0x400, BYTEREV 0x800 */
static int lcmap(uint32_t flags, const gwchar *s, int n, uint32_t dst, int cap, int wide_out) {
    if (n < 0) n = (int)gw_len(s) + 1;
    if (flags & 0x400) {
        /* primary weights (big-endian 16-bit), separators, case weights, terminator */
        int ic = (flags & 0x11) != 0;
        int len = 0, total = 0;
        int nn = n; while (nn > 0 && !s[nn - 1]) nn--;
        total = nn * 3 + 4 + (ic ? 0 : nn);
        if (!cap) return total;
        if (cap < total) { g_last_error = 122; return 0; }
        uint8_t *o = GP(dst);
        for (int i = 0; i < nn; i++) { uint32_t w = sort_weight(s[i], 1); o[len++] = (uint8_t)(w >> 16); o[len++] = (uint8_t)(w >> 8); o[len++] = (uint8_t)w; }
        o[len++] = 1; o[len++] = 1;
        if (!ic) for (int i = 0; i < nn; i++) o[len++] = to_lower_u(s[i]) == s[i] ? 2 : 3;
        o[len++] = 1; o[len++] = 0;
        return len;
    }
    if (!cap) return n;
    if (cap < n) { g_last_error = 122; return 0; }
    for (int i = 0; i < n; i++) {
        uint32_t u = s[i];
        if (flags & 0x100) u = to_lower_u(u);
        if (flags & 0x200) u = to_upper_u(u);
        if (flags & 0x800) u = ((u & 0xff) << 8) | (u >> 8);
        if (wide_out) M2(dst + 2 * (uint32_t)i) = (uint16_t)u;
        else { int b = u_to_sb(1252, u); M1(dst + (uint32_t)i) = (uint8_t)(b < 0 ? '?' : b); }
    }
    return n;
}
S(LCMapStringW) { RET_STD(6, lcmap(ARG(1), GP(ARG(2)), (int)ARG(3), ARG(4), (int)ARG(5), 1)); }
S(LCMapStringEx) { RET_STD(9, lcmap(ARG(1), GP(ARG(2)), (int)ARG(3), ARG(4), (int)ARG(5), 1)); }
S(LCMapStringA) {
    int n = (int)ARG(3);
    const uint8_t *s = GP(ARG(2));
    if (n < 0) n = (int)strlen((const char *)s) + 1;
    gwchar *w = malloc((size_t)(n + 1) * 2);
    for (int i = 0; i < n; i++) w[i] = sb_to_u(1252, s[i]);
    int r = lcmap(ARG(1), w, n, ARG(4), (int)ARG(5), 0);
    free(w);
    RET_STD(6, r);
}
S(CharUpperBuffW) { gwchar *s = GP(ARG(0)); for (uint32_t i = 0; i < ARG(1); i++) s[i] = (gwchar)to_upper_u(s[i]); RET_STD(2, ARG(1)); }
S(FoldStringW) { int n = (int)ARG(2); if (n < 0) n = (int)gw_len(GP(ARG(1))) + 1; if (!ARG(4)) RET_STD(5, n); if ((int)ARG(4) < n) { g_last_error = 122; RET_STD(5, 0); } memcpy(GP(ARG(3)), GP(ARG(1)), (size_t)n * 2); RET_STD(5, n); }

/* ================= locale ================= */
static const struct { uint32_t id; const char *v; } loc_tab[] = {
    { 0x01, "0409" }, { 0x02, "English (United States)" }, { 0x03, "ENU" }, { 0x04, "English" }, { 0x05, "1" },
    { 0x06, "United States" }, { 0x07, "USA" }, { 0x08, "United States" }, { 0x09, "0409" }, { 0x0A, "1" }, { 0x0B, "437" },
    { 0x0C, "," }, { 0x0D, "1" }, { 0x0E, "." }, { 0x0F, "," }, { 0x10, "3;0" }, { 0x11, "2" }, { 0x12, "1" },
    { 0x13, "0123456789" }, { 0x14, "$" }, { 0x15, "USD" }, { 0x16, "." }, { 0x17, "," }, { 0x18, "3;0" }, { 0x19, "2" },
    { 0x1A, "2" }, { 0x1B, "0" }, { 0x1C, "0" }, { 0x1D, "/" }, { 0x1E, ":" }, { 0x1F, "M/d/yyyy" },
    { 0x20, "dddd, MMMM d, yyyy" }, { 0x21, "0" }, { 0x22, "0" }, { 0x23, "0" }, { 0x24, "1" }, { 0x25, "0" }, { 0x26, "0" },
    { 0x27, "0" }, { 0x28, "AM" }, { 0x29, "PM" },
    { 0x2A, "Monday" }, { 0x2B, "Tuesday" }, { 0x2C, "Wednesday" }, { 0x2D, "Thursday" }, { 0x2E, "Friday" }, { 0x2F, "Saturday" }, { 0x30, "Sunday" },
    { 0x31, "Mon" }, { 0x32, "Tue" }, { 0x33, "Wed" }, { 0x34, "Thu" }, { 0x35, "Fri" }, { 0x36, "Sat" }, { 0x37, "Sun" },
    { 0x38, "January" }, { 0x39, "February" }, { 0x3A, "March" }, { 0x3B, "April" }, { 0x3C, "May" }, { 0x3D, "June" },
    { 0x3E, "July" }, { 0x3F, "August" }, { 0x40, "September" }, { 0x41, "October" }, { 0x42, "November" }, { 0x43, "December" },
    { 0x44, "Jan" }, { 0x45, "Feb" }, { 0x46, "Mar" }, { 0x47, "Apr" }, { 0x48, "May" }, { 0x49, "Jun" }, { 0x4A, "Jul" },
    { 0x4B, "Aug" }, { 0x4C, "Sep" }, { 0x4D, "Oct" }, { 0x4E, "Nov" }, { 0x4F, "Dec" }, { 0x50, "" }, { 0x51, "-" },
    { 0x52, "0" }, { 0x53, "1" }, { 0x54, "0" }, { 0x55, "0" }, { 0x56, "0" }, { 0x57, "0" }, { 0x58, "0" },
    { 0x59, "en" }, { 0x5A, "US" }, { 0x5B, "0" }, { 0x5C, "en-US" },
    { 0x60, "Mo" }, { 0x61, "Tu" }, { 0x62, "We" }, { 0x63, "Th" }, { 0x64, "Fr" }, { 0x65, "Sa" }, { 0x66, "Su" },
    { 0x67, "eng" }, { 0x68, "USA" }, { 0x69, "NaN" }, { 0x6A, "Infinity" }, { 0x6B, "-Infinity" }, { 0x6C, "Latn;" },
    { 0x6D, "en" }, { 0x6E, "English (United States)" }, { 0x6F, "English (United States)" }, { 0x70, "0" }, { 0x71, "0" },
    { 0x72, "English" }, { 0x73, "United States" }, { 0x74, "0" }, { 0x75, "0" }, { 0x76, "%" }, { 0x77, "\xe2\x80\xb0" },
    { 0x78, "\xe2\x80\xb0" }, { 0x79, "h:mm tt" }, { 0x7A, "" }, { 0x7B, "en-US" },
    { 0x1000, "" }, { 0x1001, "English" }, { 0x1002, "United States" }, { 0x1003, "h:mm:ss tt" }, { 0x1004, "1252" },
    { 0x1005, "0" }, { 0x1006, "MMMM yyyy" }, { 0x1007, "US Dollar" }, { 0x1008, "US Dollar" }, { 0x1009, "1" },
    { 0x100A, "0" }, { 0x100B, "0" }, { 0x100C, "6" }, { 0x100D, "0" }, { 0x100E, "" }, { 0x100F, "" }, { 0x1010, "1" },
    { 0x1011, "10000" }, { 0x1012, "037" }, { 0x1013, "1" }, { 0x1014, "1" }, { 0x1015, "0" }, { 0x1016, "0" },
};
static const char *locale_value(uint32_t type) {
    type &= ~0xC0000000u;                              /* NOUSEROVERRIDE, USE_CP_ACP */
    type &= ~0x20000000u;                              /* RETURN_NUMBER (handled by the caller) */
    for (size_t i = 0; i < sizeof loc_tab / sizeof loc_tab[0]; i++) if (loc_tab[i].id == type) return loc_tab[i].v;
    return 0;
}
static uint32_t locale_info(uint32_t type, uint32_t buf, uint32_t cch, int wide) {
    const char *v = locale_value(type);
    if (!v) { g_last_error = 1004; return 0; }
    if (type & 0x20000000u) {                          /* LOCALE_RETURN_NUMBER: a DWORD in the buffer */
        uint32_t units = wide ? 2 : 4;
        if (!cch) return units;
        if (cch < units) { g_last_error = 122; return 0; }
        uint32_t num = (uint32_t)strtoul(v, 0, (type & 0xfff) == 1 || (type & 0xfff) == 9 ? 16 : 10);
        M4(buf) = num;
        return units;
    }
    uint32_t r = out_str(cch ? buf : 0, cch, v, wide);
    if (!cch) return r;
    if (r >= cch) { g_last_error = 122; return 0; }
    return r + 1;
}
S(GetLocaleInfoA) { RET_STD(4, locale_info(ARG(1), ARG(2), ARG(3), 0)); }
S(GetLocaleInfoW) { RET_STD(4, locale_info(ARG(1), ARG(2), ARG(3), 1)); }
S(GetLocaleInfoEx) { RET_STD(4, locale_info(ARG(1), ARG(2), ARG(3), 1)); }
S(SetLocaleInfoA) { g_last_error = 5; RET_STD(3, 0); }
S(SetLocaleInfoW) { g_last_error = 5; RET_STD(3, 0); }
static int locale_ok(uint32_t l) { return l == 0x409 || l == 0x400 || l == 0x800 || l == 0x7F || l == 0 || l == 9 || l == 0x1000; }
S(IsValidLocale) { RET_STD(2, locale_ok(ARG(0))); }
S(IsValidLocaleName) {
    char n[86] = ""; if (ARG(0)) gw_to_utf8(GP(ARG(0)), n, sizeof n);
    RET_STD(1, !strcasecmp(n, "en-US") || !strcasecmp(n, "en") || !n[0]);
}
/* EnumSystemLocales(proc(string), flags): only en-US */
S(EnumSystemLocalesA) { uint32_t s = g_strdup("00000409"); guest_call(c, ARG(0), 1, s); g_free(s); RET_STD(2, 1); }
S(EnumSystemLocalesW) { uint32_t s = g_malloc(18); utf8_to_gw("00000409", GP(s), 9); guest_call(c, ARG(0), 1, s); g_free(s); RET_STD(2, 1); }
/* EnumSystemLocalesEx(proc(name, flags, param), flags, param, reserved) */
S(EnumSystemLocalesEx) { uint32_t s = g_malloc(12); utf8_to_gw("en-US", GP(s), 6); guest_call(c, ARG(0), 3, s, 2, ARG(2)); g_free(s); RET_STD(4, 1); }
S(GetUserDefaultLCID) { RET_STD(0, 0x409); }
S(GetSystemDefaultLCID) { RET_STD(0, 0x409); }
S(GetThreadLocale) { RET_STD(0, 0x409); }
S(SetThreadLocale) { RET_STD(1, locale_ok(ARG(0))); }
S(GetUserDefaultLangID) { RET_STD(0, 0x409); }
S(GetSystemDefaultLangID) { RET_STD(0, 0x409); }
S(GetUserDefaultUILanguage) { RET_STD(0, 0x409); }
S(GetSystemDefaultUILanguage) { RET_STD(0, 0x409); }
S(GetThreadUILanguage) { RET_STD(0, 0x409); }
S(SetThreadUILanguage) { RET_STD(1, 0x409); }
S(GetUserDefaultLocaleName) { if (ARG(1) < 6) { g_last_error = 122; RET_STD(2, 0); } utf8_to_gw("en-US", GP(ARG(0)), 6); RET_STD(2, 6); }
S(GetSystemDefaultLocaleName) { if (ARG(1) < 6) { g_last_error = 122; RET_STD(2, 0); } utf8_to_gw("en-US", GP(ARG(0)), 6); RET_STD(2, 6); }
S(LCIDToLocaleName) {
    if (!locale_ok(ARG(0))) { g_last_error = 87; RET_STD(4, 0); }
    if (!ARG(2)) RET_STD(4, 6);
    if (ARG(2) < 6) { g_last_error = 122; RET_STD(4, 0); }
    utf8_to_gw("en-US", GP(ARG(1)), 6); RET_STD(4, 6);
}
S(LocaleNameToLCID) {
    char n[86] = ""; if (ARG(0)) gw_to_utf8(GP(ARG(0)), n, sizeof n);
    if (!n[0] || !strcasecmp(n, "en-US") || !strcasecmp(n, "en")) RET_STD(2, 0x409);
    if (!strcmp(n, "!x-sys-default-locale")) RET_STD(2, 0x409);
    g_last_error = 87; RET_STD(2, 0);
}
S(GetUserGeoID) { RET_STD(1, 244); }

/* ---- date and time formats ---- */
static const char *const month_names[12] = { "January", "February", "March", "April", "May", "June", "July", "August", "September", "October", "November", "December" };
static const char *const day_names[7] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
/* picture -> text; kind 0 = date, 1 = time */
static void format_dt(const char *pic, uint32_t st, uint32_t flags, int kind, char *out, size_t cap) {
    size_t o = 0;
#define APP(...) do { if (o < cap) o += (size_t)snprintf(out + o, cap - o, __VA_ARGS__); } while (0)
    int y = M2(st), mo = M2(st + 2), dw = M2(st + 4), d = M2(st + 6), h = M2(st + 8), mi = M2(st + 10), s = M2(st + 12);
    for (const char *p = pic; *p; ) {
        char ch = *p; int n = 1;
        if (ch == '\'') {
            p++;
            while (*p && !(*p == '\'' && p[1] != '\'')) { if (*p == '\'') p++; APP("%c", *p); p++; }
            if (*p) p++;
            continue;
        }
        while (p[n] == ch) n++;
        if (kind == 0 && ch == 'd') { if (n == 1) APP("%d", d); else if (n == 2) APP("%02d", d); else if (n == 3) APP("%.3s", day_names[dw % 7]); else APP("%s", day_names[dw % 7]); }
        else if (kind == 0 && ch == 'M') { if (n == 1) APP("%d", mo); else if (n == 2) APP("%02d", mo); else if (n == 3) APP("%.3s", month_names[(mo + 11) % 12]); else APP("%s", month_names[(mo + 11) % 12]); }
        else if (kind == 0 && ch == 'y') { if (n <= 2) APP(n == 1 ? "%d" : "%02d", y % 100); else APP("%d", y); }
        else if (kind == 0 && ch == 'g') APP("A.D.");
        else if (kind == 1 && (ch == 'h' || ch == 'H')) {
            int hh = ch == 'h' && !(flags & 8) ? (h % 12 ? h % 12 : 12) : h;
            APP(n >= 2 ? "%02d" : "%d", hh);
        }
        else if (kind == 1 && ch == 'm') { if (!(flags & 1)) APP(n >= 2 ? "%02d" : "%d", mi); else { while (o && (out[o - 1] == ':' || out[o - 1] == '.')) o--; } }
        else if (kind == 1 && ch == 's') { if (!(flags & 3)) APP(n >= 2 ? "%02d" : "%d", s); else { while (o && (out[o - 1] == ':' || out[o - 1] == '.')) o--; } }
        else if (kind == 1 && ch == 't') { if (!(flags & 4)) APP("%.*s", n >= 2 ? 2 : 1, h < 12 ? "AM" : "PM"); else while (o && out[o - 1] == ' ') o--; }
        else for (int k = 0; k < n; k++) APP("%c", ch);
        p += n;
    }
    if (o >= cap) o = cap - 1;
    out[o] = 0;
#undef APP
}
static uint32_t date_time_format(int kind, uint32_t flags, uint32_t st_in, uint32_t fmt, int wide_fmt, uint32_t buf, uint32_t cch, int wide) {
    uint32_t st = g_malloc(16);
    if (st_in) memcpy(GP(st), GP(st_in), 16);
    else ft_to_st(now_ft() + (int64_t)local_offset_min() * 600000000ll, st);
    if (st_in && kind == 0) {          /* day of week from the date, like Windows */
        uint64_t ft; uint32_t t2 = g_malloc(16); memcpy(GP(t2), GP(st), 16); M2(t2 + 8) = M2(t2 + 10) = M2(t2 + 12) = M2(t2 + 14) = 0;
        if (st_to_ft(t2, &ft)) { ft_to_st(ft, t2); M2(st + 4) = M2(t2 + 4); }
        g_free(t2);
    }
    char pic[256], out[512];
    if (fmt) { if (wide_fmt) gw_to_utf8(GP(fmt), pic, sizeof pic); else win_ansi_to_utf8(GP(fmt), pic, sizeof pic); }
    else if (kind == 0) snprintf(pic, sizeof pic, "%s", (flags & 2) ? "dddd, MMMM d, yyyy" : (flags & 8) ? "MMMM yyyy" : "M/d/yyyy");
    else snprintf(pic, sizeof pic, "%s", (flags & 2) ? "h:mm tt" : "h:mm:ss tt");
    format_dt(pic, st, kind == 1 ? flags : 0, kind, out, sizeof out);
    g_free(st);
    uint32_t r = out_str(cch ? buf : 0, cch, out, wide);
    if (!cch) return r;
    if (r >= cch) { g_last_error = 122; return 0; }
    return r + 1;
}
S(GetDateFormatA) { RET_STD(6, date_time_format(0, ARG(1), ARG(2), ARG(3), 0, ARG(4), ARG(5), 0)); }
S(GetDateFormatW) { RET_STD(6, date_time_format(0, ARG(1), ARG(2), ARG(3), 1, ARG(4), ARG(5), 1)); }
S(GetDateFormatEx) { RET_STD(7, date_time_format(0, ARG(1), ARG(2), ARG(3), 1, ARG(4), ARG(5), 1)); }
S(GetTimeFormatA) { RET_STD(6, date_time_format(1, ARG(1), ARG(2), ARG(3), 0, ARG(4), ARG(5), 0)); }
S(GetTimeFormatW) { RET_STD(6, date_time_format(1, ARG(1), ARG(2), ARG(3), 1, ARG(4), ARG(5), 1)); }
S(GetTimeFormatEx) { RET_STD(6, date_time_format(1, ARG(1), ARG(2), ARG(3), 1, ARG(4), ARG(5), 1)); }

/* ================= FormatMessage ================= */
static const struct { uint32_t id; const char *t; } sys_msgs[] = {
    { 0, "The operation completed successfully." }, { 1, "Incorrect function." },
    { 2, "The system cannot find the file specified." }, { 3, "The system cannot find the path specified." },
    { 4, "The system cannot open the file." }, { 5, "Access is denied." }, { 6, "The handle is invalid." },
    { 8, "Not enough memory resources are available to process this command." },
    { 14, "Not enough memory resources are available to complete this operation." },
    { 18, "There are no more files." }, { 32, "The process cannot access the file because it is being used by another process." },
    { 38, "Reached the end of the file." }, { 50, "The request is not supported." }, { 80, "The file exists." },
    { 87, "The parameter is incorrect." }, { 109, "The pipe has been ended." }, { 112, "There is not enough space on the disk." },
    { 122, "The data area passed to a system call is too small." }, { 123, "The filename, directory name, or volume label syntax is incorrect." },
    { 126, "The specified module could not be found." }, { 127, "The specified procedure could not be found." },
    { 183, "Cannot create a file when that file already exists." }, { 203, "The system could not find the environment option that was entered." },
    { 258, "The wait operation timed out." }, { 259, "No more data is available." }, { 487, "Attempt to access invalid address." },
    { 998, "Invalid access to memory location." }, { 1004, "Invalid flags." }, { 1113, "No mapping for the Unicode character exists in the target multi-byte code page." },
    { 1168, "Element not found." }, { 1314, "A required privilege is not held by the client." }, { 1460, "This operation returned because the timeout period expired." },
};
/* message text from a module's RT_MESSAGETABLE (11), resource 1 */
static int msg_from_module(uint32_t mod, uint32_t id, char *out, size_t cap) {
    uint32_t r = win_find_resource(mod ? mod : G_IMAGE, 1, 11);
    if (!r) return 0;
    uint32_t data = (mod ? mod : G_IMAGE) + M4(r);
    uint32_t nb = M4(data);
    for (uint32_t i = 0; i < nb; i++) {
        uint32_t b = data + 4 + 12 * i, lo = M4(b), hi = M4(b + 4), off = M4(b + 8);
        if (id < lo || id > hi) continue;
        uint32_t e = data + off;
        for (uint32_t k = lo; k < id; k++) e += M2(e);
        if (M2(e + 2) & 1) gw_to_utf8(GP(e + 4), out, cap); else win_ansi_to_utf8(GP(e + 4), out, cap);
        return 1;
    }
    return 0;
}
static uint32_t format_message(uint32_t flags, uint32_t src, uint32_t id, uint32_t buf, uint32_t size, uint32_t args, int wide) {
    char tmpl[4096];
    if (flags & 0x400) { if (wide) gw_to_utf8(GP(src), tmpl, sizeof tmpl); else win_ansi_to_utf8(GP(src), tmpl, sizeof tmpl); }
    else {
        int found = 0;
        if (flags & 0x800) found = msg_from_module(src, id, tmpl, sizeof tmpl);
        if (!found && (flags & 0x1000)) {
            uint32_t e = (id & 0xFFFF0000u) == 0x80070000u ? id & 0xffff : id;
            for (size_t i = 0; i < sizeof sys_msgs / sizeof sys_msgs[0]; i++)
                if (sys_msgs[i].id == e) { snprintf(tmpl, sizeof tmpl, "%s\r\n", sys_msgs[i].t); found = 1; break; }
        }
        if (!found) { g_last_error = 317; return 0; }
    }
    char res[8192]; size_t o = 0;
    int maxw = (flags & 0xff) == 0xff;
    uint32_t va = args;
    if (args && !(flags & 0x2000)) va = M4(args);                    /* va_list * */
#define OUTC(ch) do { if (o + 1 < sizeof res) res[o++] = (char)(ch); } while (0)
    for (const char *p = tmpl; *p; p++) {
        if (maxw && (*p == '\r' || *p == '\n')) { if (*p == '\n') OUTC(' '); continue; }
        if (*p != '%' || (flags & 0x200)) {
            if ((flags & 0x200) && *p == '%' && p[1] == '%') { OUTC('%'); OUTC('%'); p++; continue; }
            OUTC(*p); continue;
        }
        p++;
        if (!*p) break;
        if (*p == '0') break;                                           /* %0: end, no newline */
        if (*p == 'n') { OUTC('\r'); OUTC('\n'); continue; }
        if (*p == 'r') { OUTC('\r'); continue; }
        if (*p == 't') { OUTC('\t'); continue; }
        if (!isdigit((unsigned char)*p)) { OUTC(*p); continue; }      /* %% %. %! %space */
        int n = *p - '0';
        if (isdigit((unsigned char)p[1])) { n = n * 10 + (p[1] - '0'); p++; }
        char spec[32] = "s";
        if (p[1] == '!') {
            const char *e = strchr(p + 2, '!');
            if (e && e - (p + 2) < (int)sizeof spec) { memcpy(spec, p + 2, (size_t)(e - (p + 2))); spec[e - (p + 2)] = 0; p = e; }
        }
        if (!args || n < 1) { OUTC('%'); continue; }
        uint32_t slot = va + 4 * (uint32_t)(n - 1);
        size_t sl = strlen(spec);
        char conv = sl ? spec[sl - 1] : 's';
        char piece[2048];
        if (conv == 's' || conv == 'S') {
            uint32_t sp = M4(slot);
            int w = wide ? conv == 's' && !strchr(spec, 'h') : conv == 'S' || strchr(spec, 'l') || strchr(spec, 'w');
            if (!sp) snprintf(piece, sizeof piece, "(null)");
            else if (w) gw_to_utf8(GP(sp), piece, sizeof piece);
            else win_ansi_to_utf8(GP(sp), piece, sizeof piece);
        } else {
            char f[40]; snprintf(f, sizeof f, "%%%s", spec);
            g_vformat(piece, sizeof piece, f, slot);
        }
        for (char *q = piece; *q; q++) OUTC(*q);
    }
    res[o] = 0;
#undef OUTC
    /* output */
    if (flags & 0x100) {
        uint32_t units;
        uint32_t p;
        if (wide) { gwchar *w = malloc((o + 1) * 2); utf8_to_gw(res, w, o + 1); units = (uint32_t)gw_len(w); uint32_t sz = units + 1 > size ? units + 1 : size; p = g_malloc(sz * 2); memcpy(GP(p), w, (units + 1) * 2); free(w); }
        else { char *a = malloc(o + 1); win_utf8_to_ansi(res, a, o + 1); units = (uint32_t)strlen(a); uint32_t sz = units + 1 > size ? units + 1 : size; p = g_malloc(sz); memcpy(GP(p), a, units + 1); free(a); }
        M4(buf) = p;
        return units;
    }
    uint32_t r = out_str(buf, size, res, wide);
    if (r >= size) { g_last_error = 122; return 0; }
    return r;
}
S(FormatMessageA) { RET_STD(7, format_message(ARG(0), ARG(1), ARG(2), ARG(4), ARG(5), ARG(6), 0)); }
S(FormatMessageW) { RET_STD(7, format_message(ARG(0), ARG(1), ARG(2), ARG(4), ARG(5), ARG(6), 1)); }

/* ================= environment ================= */
static pthread_mutex_t env_mx = PTHREAD_MUTEX_INITIALIZER;
static char **envv; static int envn, env_init;
static const char *const env_defaults[] = {
    "ALLUSERSPROFILE=C:\\ProgramData", "APPDATA=C:\\Users\\Player\\AppData\\Roaming",
    "CommonProgramFiles=C:\\Program Files (x86)\\Common Files", "CommonProgramFiles(x86)=C:\\Program Files (x86)\\Common Files",
    "CommonProgramW6432=C:\\Program Files\\Common Files", "COMPUTERNAME=" COMPUTER, "ComSpec=C:\\Windows\\system32\\cmd.exe",
    "HOMEDRIVE=C:", "HOMEPATH=\\Users\\Player", "LOCALAPPDATA=C:\\Users\\Player\\AppData\\Local", "LOGONSERVER=\\\\" COMPUTER,
    "NUMBER_OF_PROCESSORS=4", "OS=Windows_NT", "Path=C:\\Windows\\system32;C:\\Windows;C:\\Windows\\System32\\Wbem",
    "PATHEXT=.COM;.EXE;.BAT;.CMD;.VBS;.VBE;.JS;.JSE;.WSF;.WSH;.MSC", "PROCESSOR_ARCHITECTURE=x86", "PROCESSOR_ARCHITEW6432=AMD64",
    "PROCESSOR_IDENTIFIER=Intel64 Family 6 Model 158 Stepping 10, GenuineIntel", "PROCESSOR_LEVEL=6", "PROCESSOR_REVISION=9e0a",
    "ProgramData=C:\\ProgramData", "ProgramFiles=C:\\Program Files (x86)", "ProgramFiles(x86)=C:\\Program Files (x86)",
    "ProgramW6432=C:\\Program Files", "PUBLIC=C:\\Users\\Public", "SystemDrive=C:", "SystemRoot=C:\\Windows",
    "TEMP=" GAME_WIN_DIR "\\temp", "TMP=" GAME_WIN_DIR "\\temp", "USERDOMAIN=" COMPUTER, "USERNAME=Player",
    "USERPROFILE=C:\\Users\\Player", "windir=C:\\Windows",
};
static void env_setup(void) {
    if (env_init) return;
    env_init = 1;
    for (size_t i = 0; i < sizeof env_defaults / sizeof env_defaults[0]; i++) {
        envv = realloc(envv, sizeof *envv * (size_t)(envn + 1)); envv[envn++] = strdup(env_defaults[i]);
    }
    /* DXVK's own switches, from the host's environment (they never reached it before 2026-12-16) */
    static const char *const pass[] = { "DXVK_FRAME_PACE", "DXVK_LOW_LATENCY_OFFSET", "DXVK_LOW_LATENCY_ALLOW_CPU_FRAMES_OVERLAP", "DXVK_CONFIG", "DXVK_LOG_LEVEL" };
    for (size_t i = 0; i < sizeof pass / sizeof pass[0]; i++) {
        const char *v = getenv(pass[i]); if (!v) continue;
        size_t n = strlen(pass[i]) + strlen(v) + 2; char *s = malloc(n); snprintf(s, n, "%s=%s", pass[i], v);
        envv = realloc(envv, sizeof *envv * (size_t)(envn + 1)); envv[envn++] = s;
        host_log("env for the game: %s", s);
    }
}
static int env_find(const char *name) {
    size_t n = strlen(name);
    for (int i = 0; i < envn; i++) if (!strncasecmp(envv[i], name, n) && envv[i][n] == '=') return i;
    return -1;
}
/* value (UTF-8) of a variable, 0 = not set; copies under the lock */
static int env_get(const char *name, char *out, size_t cap) {
    pthread_mutex_lock(&env_mx); env_setup();
    int i = env_find(name);
    if (i >= 0) snprintf(out, cap, "%s", strchr(envv[i], '=') + 1);
    pthread_mutex_unlock(&env_mx);
    return i >= 0;
}
static void env_set(const char *name, const char *value) {
    if (!name[0] || strchr(name + 1, '=')) return;
    pthread_mutex_lock(&env_mx); env_setup();
    int i = env_find(name);
    if (!value) { if (i >= 0) { free(envv[i]); envv[i] = envv[--envn]; } }
    else {
        size_t n = strlen(name) + strlen(value) + 2; char *s = malloc(n); snprintf(s, n, "%s=%s", name, value);
        if (i >= 0) { free(envv[i]); envv[i] = s; } else { envv = realloc(envv, sizeof *envv * (size_t)(envn + 1)); envv[envn++] = s; }
    }
    pthread_mutex_unlock(&env_mx);
}
static uint32_t env_var(uint32_t name, uint32_t buf, uint32_t size, int wide) {
    char n[512], v[8192];
    if (wide) gw_to_utf8(GP(name), n, sizeof n); else win_ansi_to_utf8(GP(name), n, sizeof n);
    if (!env_get(n, v, sizeof v)) { g_last_error = 203; return 0; }
    uint32_t r = out_str(size ? buf : 0, size, v, wide);   /* too small: the size needed incl. the 0 */
    g_last_error = 0;
    return r;
}
S(GetEnvironmentVariableA) { RET_STD(3, env_var(ARG(0), ARG(1), ARG(2), 0)); }
S(GetEnvironmentVariableW) { RET_STD(3, env_var(ARG(0), ARG(1), ARG(2), 1)); }
S(SetEnvironmentVariableA) {
    char n[512], v[8192]; win_ansi_to_utf8(GP(ARG(0)), n, sizeof n);
    if (ARG(1)) win_ansi_to_utf8(GP(ARG(1)), v, sizeof v);
    env_set(n, ARG(1) ? v : 0); RET_STD(2, 1);
}
S(SetEnvironmentVariableW) {
    char n[512], v[8192]; gw_to_utf8(GP(ARG(0)), n, sizeof n);
    if (ARG(1)) gw_to_utf8(GP(ARG(1)), v, sizeof v);
    env_set(n, ARG(1) ? v : 0); RET_STD(2, 1);
}
static int env_cmp(const void *a, const void *b) { return strcasecmp(*(char *const *)a, *(char *const *)b); }
/* the block: "=C:=C:\L4D2" first, then the sorted variables, each 0-terminated, a final 0 */
static uint32_t env_block(int wide) {
    pthread_mutex_lock(&env_mx); env_setup();
    qsort(envv, (size_t)envn, sizeof *envv, env_cmp);
    size_t total = strlen("=C:=" GAME_WIN_DIR) + 2;
    for (int i = 0; i < envn; i++) total += strlen(envv[i]) + 1;
    char *blk = malloc(total), *p = blk;
    p += sprintf(p, "=C:=%s", GAME_WIN_DIR) + 1;
    for (int i = 0; i < envn; i++) p += sprintf(p, "%s", envv[i]) + 1;
    *p++ = 0;
    pthread_mutex_unlock(&env_mx);
    size_t n = (size_t)(p - blk);
    uint32_t g;
    if (wide) {
        g = g_malloc((uint32_t)n * 2);
        gwchar *w = GP(g);
        for (size_t i = 0, k = 0; i < n; ) {
            size_t len = strlen(blk + i);
            gwchar tmp[8192]; utf8_to_gw(blk + i, tmp, 8192);
            size_t wl = gw_len(tmp);
            memcpy(w + k, tmp, (wl + 1) * 2); k += wl + 1;
            i += len + 1;
            if (i == n - 1) { w[k] = 0; break; }
        }
    } else {
        g = g_malloc((uint32_t)n);
        char *a = GP(g);
        for (size_t i = 0, k = 0; i < n; ) {
            size_t len = strlen(blk + i);
            win_utf8_to_ansi(blk + i, a + k, len + 1);
            k += strlen(a + k) + 1;
            i += len + 1;
            if (i == n - 1) { a[k] = 0; break; }
        }
    }
    free(blk);
    return g;
}
S(GetEnvironmentStrings) { RET_STD(0, env_block(0)); }
S(GetEnvironmentStringsA) { RET_STD(0, env_block(0)); }
S(GetEnvironmentStringsW) { RET_STD(0, env_block(1)); }
S(FreeEnvironmentStringsA) { g_free(ARG(0)); RET_STD(1, 1); }
S(FreeEnvironmentStringsW) { g_free(ARG(0)); RET_STD(1, 1); }
/* ExpandEnvironmentStrings(src, dst, size): %NAME% replaced, unknown names kept */
static uint32_t expand_env(uint32_t src, uint32_t dst, uint32_t size, int wide) {
    char s[8192], o[16384]; size_t k = 0;
    if (wide) gw_to_utf8(GP(src), s, sizeof s); else win_ansi_to_utf8(GP(src), s, sizeof s);
    for (const char *p = s; *p && k + 1 < sizeof o; ) {
        const char *e;
        if (*p == '%' && (e = strchr(p + 1, '%')) && e > p + 1) {
            char n[512], v[8192]; size_t nl = (size_t)(e - p - 1); if (nl >= sizeof n) nl = sizeof n - 1;
            memcpy(n, p + 1, nl); n[nl] = 0;
            if (env_get(n, v, sizeof v)) { k += (size_t)snprintf(o + k, sizeof o - k, "%s", v); p = e + 1; continue; }
        }
        o[k++] = *p++;
    }
    o[k < sizeof o ? k : sizeof o - 1] = 0;
    uint32_t r = out_str(size ? dst : 0, size, o, wide);
    return r >= size ? r : r + 1;
}
S(ExpandEnvironmentStringsA) { RET_STD(3, expand_env(ARG(0), ARG(1), ARG(2), 0)); }
S(ExpandEnvironmentStringsW) { RET_STD(3, expand_env(ARG(0), ARG(1), ARG(2), 1)); }

const ShimEnt shims_win_sys[] = {
    E(VirtualAlloc), E(VirtualAllocEx), E(VirtualFree), E(VirtualFreeEx), E(VirtualProtect), E(VirtualProtectEx),
    E(VirtualQuery), E(VirtualQueryEx), E(VirtualLock), E(VirtualUnlock), E(FlushInstructionCache), E(FlushProcessWriteBuffers),
    E(IsBadReadPtr), E(IsBadWritePtr), E(IsBadCodePtr), E(IsBadStringPtrA), E(IsBadStringPtrW),
    E(GetProcessHeap), E(GetProcessHeaps), E(HeapCreate), E(HeapDestroy), E(HeapAlloc), E(HeapFree), E(HeapReAlloc),
    E(HeapSize), E(HeapValidate), E(HeapCompact), E(HeapLock), E(HeapUnlock), E(HeapWalk), E(HeapSetInformation),
    E(HeapQueryInformation), E(LocalAlloc), E(LocalFree), E(LocalReAlloc), E(LocalSize), E(LocalLock), E(LocalUnlock),
    E(GlobalAlloc), E(GlobalFree), E(GlobalReAlloc), E(GlobalSize), E(GlobalLock), E(GlobalUnlock), E(GlobalHandle), E(GlobalFlags),
    E(GlobalMemoryStatus), E(GlobalMemoryStatusEx), E(K32GetProcessMemoryInfo),
    E(GetSystemInfo), E(GetNativeSystemInfo), E(IsWow64Process), E(GetActiveProcessorCount), E(GetMaximumProcessorCount),
    E(GetActiveProcessorGroupCount), E(GetLogicalProcessorInformationEx), E(GetLogicalProcessorInformation),
    E(GetCurrentProcessorNumber), E(IsProcessorFeaturePresent), E(GetVersionExA), E(GetVersionExW), E(GetVersion),
    E(VerifyVersionInfoA), E(VerifyVersionInfoW), E(VerSetConditionMask),
    E(GetComputerNameA), E(GetComputerNameW), E(GetComputerNameExA), E(GetComputerNameExW), E(GetSystemDirectoryA),
    E(GetSystemDirectoryW), E(GetSystemWow64DirectoryA), E(GetSystemWow64DirectoryW), E(GetWindowsDirectoryA),
    E(GetWindowsDirectoryW), E(GetSystemWindowsDirectoryA), E(GetSystemWindowsDirectoryW), E(GetProfileStringA),
    E(GetProfileStringW), E(GetProfileIntA), E(GetPrivateProfileIntA), E(Beep), E(AreFileApisANSI), E(SetFileApisToANSI),
    E(SetFileApisToOEM), E(SetHandleCount),
    E(GetCurrentProcess), E(GetCurrentProcessId), E(GetProcessId), E(ExitProcess), E(TerminateProcess), E(GetExitCodeProcess),
    E(GetProcessTimes), E(GetProcessAffinityMask), E(SetProcessAffinityMask), E(SetPriorityClass), E(GetPriorityClass),
    E(SetProcessPriorityBoost), E(SetProcessWorkingSetSize), E(GetProcessVersion), E(CreateProcessA), E(CreateProcessW),
    E(WinExec), E(OpenProcess), E(CreateJobObjectA), E(CreateJobObjectW), E(AssignProcessToJobObject),
    E(SetInformationJobObject), E(QueryInformationJobObject), E(IsProcessInJob),
    E(GetCommandLineA), E(GetCommandLineW), E(GetStartupInfoA), E(GetStartupInfoW),
    E(GetTickCount), E(GetTickCount64), E(QueryPerformanceFrequency), E(QueryPerformanceCounter), E(GetSystemTimeAsFileTime),
    E(GetSystemTimePreciseAsFileTime), E(QueryUnbiasedInterruptTime), E(GetSystemTime), E(GetLocalTime), E(SetLocalTime),
    E(SetSystemTime), E(FileTimeToSystemTime), E(SystemTimeToFileTime), E(FileTimeToLocalFileTime), E(LocalFileTimeToFileTime),
    E(CompareFileTime), E(FileTimeToDosDateTime), E(DosDateTimeToFileTime), E(GetTimeZoneInformation),
    E(GetDynamicTimeZoneInformation), E(SystemTimeToTzSpecificLocalTime), E(TzSpecificLocalTimeToSystemTime),
    E(MultiByteToWideChar), E(WideCharToMultiByte), E(GetACP), E(GetOEMCP), E(IsValidCodePage), E(GetCPInfo),
    E(GetCPInfoExA), E(GetCPInfoExW), E(IsDBCSLeadByte), E(IsDBCSLeadByteEx),
    E(GetStringTypeW), E(GetStringTypeExW), E(GetStringTypeA), E(GetStringTypeExA), E(CompareStringW), E(CompareStringEx),
    E(CompareStringOrdinal), E(CompareStringA), E(lstrcmpW), E(lstrcmpiW), E(lstrcmpA), E(lstrcmpiA), E(lstrlenA), E(lstrlenW),
    E(lstrcpyA), E(lstrcpyW), E(lstrcpynA), E(lstrcpynW), E(lstrcatA), E(lstrcatW),
    E(LCMapStringW), E(LCMapStringEx), E(LCMapStringA), E(CharUpperBuffW), E(FoldStringW),
    E(GetLocaleInfoA), E(GetLocaleInfoW), E(GetLocaleInfoEx), E(SetLocaleInfoA), E(SetLocaleInfoW), E(IsValidLocale),
    E(IsValidLocaleName), E(EnumSystemLocalesA), E(EnumSystemLocalesW), E(EnumSystemLocalesEx), E(GetUserDefaultLCID),
    E(GetSystemDefaultLCID), E(GetThreadLocale), E(SetThreadLocale), E(GetUserDefaultLangID), E(GetSystemDefaultLangID),
    E(GetUserDefaultUILanguage), E(GetSystemDefaultUILanguage), E(GetThreadUILanguage), E(SetThreadUILanguage),
    E(GetUserDefaultLocaleName), E(GetSystemDefaultLocaleName), E(LCIDToLocaleName), E(LocaleNameToLCID), E(GetUserGeoID),
    E(GetDateFormatA), E(GetDateFormatW), E(GetDateFormatEx), E(GetTimeFormatA), E(GetTimeFormatW), E(GetTimeFormatEx),
    E(FormatMessageA), E(FormatMessageW),
    E(GetEnvironmentVariableA), E(GetEnvironmentVariableW), E(SetEnvironmentVariableA), E(SetEnvironmentVariableW),
    E(GetEnvironmentStrings), E(GetEnvironmentStringsA), E(GetEnvironmentStringsW), E(FreeEnvironmentStringsA),
    E(FreeEnvironmentStringsW), E(ExpandEnvironmentStringsA), E(ExpandEnvironmentStringsW),
    { 0, 0, 0 }
};
