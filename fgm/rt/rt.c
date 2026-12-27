/* Runtime support shared by every build of the translated code. */
#include "cpu.h"
#include <stdio.h>
#include <stdlib.h>

#undef call_ind
#undef jmp_ind
#ifndef FGM_MB0
uint8_t *MB;
#endif

/* hooks a host program can replace (test harness, Win32 layer) */
void (*rt_import_hook)(Cpu *c, uint32_t target);
void (*rt_fatal_hook)(const char *why);
static void rt_fatal(const char *why) {
    if (rt_fatal_hook) rt_fatal_hook(why);
    abort();
}
#define abort() rt_fatal(__func__)

/* address -> translated function: the exe's table plus one per translated DLL.
 * Tables can be added while guest threads run (L4D2 LoadLibrary's its DLLs at run time):
 * additions take a lock, and the lookup hash is rebuilt into a new block that is published
 * atomically; old hashes are never freed (a reader may still be in one; there are few). */
#include <pthread.h>
#define MAX_TABLES 64
static const FnEnt *tables[MAX_TABLES] = { gen_table };
static unsigned table_counts[MAX_TABLES], ntables = 1;
static pthread_mutex_t table_lock = PTHREAD_MUTEX_INITIALIZER;
void rt_add_table(const FnEnt *t, unsigned n) {
    pthread_mutex_lock(&table_lock);
    if (ntables >= MAX_TABLES) { fprintf(stderr, "rt_add_table: more than %d tables\n", MAX_TABLES); abort(); }
    tables[ntables] = t; table_counts[ntables] = n;
    __atomic_store_n(&ntables, ntables + 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&table_lock);
}

static GenFn find_in(const FnEnt *t, unsigned n, uint32_t a) {
    unsigned lo = 0, hi = n;
    while (lo < hi) {
        unsigned mid = (lo + hi) / 2;
        if (t[mid].addr < a) lo = mid + 1; else hi = mid;
    }
    return (lo < n && t[lo].addr == a) ? t[lo].fn : 0;
}
__attribute__((unused)) static GenFn find_slow(uint32_t a) {   /* the reference the hash must agree with */
    table_counts[0] = gen_count;
    for (unsigned i = 0; i < ntables; i++) { GenFn f = find_in(tables[i], table_counts[i], a); if (f) return f; }
    return 0;
}
/* Every indirect call and vtable call looks its target up, so the sorted tables (a binary search
 * per table, misses through all of them) cost a lot in hot code. A hash of all of them, built
 * once the tables are complete (before guest threads start) and read-only after that. */
typedef RtFnHash FnHash;   /* cpu.h: the call sites read it inline */
RtFnHash *rt_cur_hash;
#define cur_hash rt_cur_hash
static uint32_t hidx(uint32_t a) { return (a * 2654435761u) >> 7; }
static void hash_build(void) {           /* called with table_lock held */
    table_counts[0] = gen_count;
    unsigned nt = ntables, total = 0;
    for (unsigned i = 0; i < nt; i++) total += table_counts[i];
    uint32_t size = 1; while (size < total * 2) size <<= 1;
    FnEnt *h = calloc(size, sizeof *h);
    for (unsigned i = 0; i < nt; i++)
        for (unsigned k = 0; k < table_counts[i]; k++) {
            uint32_t j = hidx(tables[i][k].addr) & (size - 1);
            while (h[j].fn && h[j].addr != tables[i][k].addr) j = (j + 1) & (size - 1);
            if (!h[j].fn) h[j] = tables[i][k];          /* first table wins, like find_slow */
        }
    FnHash *n = malloc(sizeof *n);
    n->h = h; n->mask = size - 1; n->built_for = nt;
    __atomic_store_n(&cur_hash, n, __ATOMIC_RELEASE);
}
static GenFn find_fn(uint32_t a) {
    FnHash *hs = __atomic_load_n(&cur_hash, __ATOMIC_ACQUIRE);
    if (!hs || hs->built_for != __atomic_load_n(&ntables, __ATOMIC_ACQUIRE)) {
        pthread_mutex_lock(&table_lock);
        hs = cur_hash;
        if (!hs || hs->built_for != ntables) hash_build();
        hs = cur_hash;
        pthread_mutex_unlock(&table_lock);
    }
    for (uint32_t j = hidx(a) & hs->mask;; j = (j + 1) & hs->mask) {
        if (!hs->h[j].fn) return 0;
        if (hs->h[j].addr == a) return hs->h[j].fn;
    }
}

void call_ind(Cpu *c, uint32_t target) {
    if (target >= 0xF0000000u && rt_import_hook) { rt_import_hook(c, target); return; }   /* host import stubs (G_IMPORT) */
    GenFn f = find_fn(target);
    if (f) { f(c); return; }
    if (rt_import_hook) { rt_import_hook(c, target); return; }
    fprintf(stderr, "call_ind: no function at %08x\n", target);
    abort();
}

void jmp_ind(Cpu *c, uint32_t target) { call_ind(c, target); }

void rt_unsup(Cpu *c, uint32_t addr) {
    c->unsup_at = addr;
    fprintf(stderr, "untranslated operation at %08x\n", addr);
    abort();
}

void rt_badret(Cpu *c, uint32_t expected) {
    fprintf(stderr, "call returned to %08x, expected %08x\n", R4(0x284), expected);
    abort();
}

void (*rt_div0_hook)(Cpu *c);     /* l4d2vr: logs where, before the stop */
void rt_div0(Cpu *c) { fprintf(stderr, "guest divide by zero\n"); if (rt_div0_hook) rt_div0_hook(c); abort(); }

double ld80(const uint8_t *p) {
    uint64_t m; uint16_t se;
    memcpy(&m, p, 8); memcpy(&se, p + 8, 2);
    int e = se & 0x7fff;
    double v;
    if (e == 0 && m == 0) v = 0.0;
    else if (e == 0x7fff) v = (m << 1) ? NAN : INFINITY;
    else v = ldexp((double)m, e - 16383 - 63);
    return (se & 0x8000) ? -v : v;
}

void st80(uint8_t *p, double v) {
    uint64_t m = 0; uint16_t se = 0;
    if (isnan(v)) { m = 0xC000000000000000ULL; se = 0x7fff; }
    else if (isinf(v)) { m = 0x8000000000000000ULL; se = 0x7fff | (v < 0 ? 0x8000 : 0); }
    else if (v != 0.0) {
        int e; double f = frexp(fabs(v), &e);          /* f in [0.5,1) */
        m = (uint64_t)ldexp(f, 64);
        se = (uint16_t)(e - 1 + 16383) | (v < 0 ? 0x8000 : 0);
    } else if (signbit(v)) se = 0x8000;
    memcpy(p, &m, 8); memcpy(p + 8, &se, 2);
}

/* counts of instructions whose result depends on the machine or the moment (tests skip
 * functions that used them) */
unsigned rt_rdtsc_calls, rt_cpuid_calls;
#include <stdatomic.h>
/* test-and-test-and-set: waiters spin on a plain load (no cache-line ping-pong) with the CPU's
 * spin hint, and give the core away after a while: a holder that was preempted (more guest threads
 * than fast cores on the Quest) would otherwise make every waiter burn its whole time slice. */
#ifndef _WIN32
#include <sched.h>
#endif
static atomic_int rt_lock_v;
static inline void rt_spin_hint(void) {
#if defined(__aarch64__)
    __asm__ __volatile__("yield");
#elif defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#endif
}
void rt_lock(void) {
    if (!atomic_exchange_explicit(&rt_lock_v, 1, memory_order_acquire)) return;
    for (unsigned n = 0;;) {
        while (atomic_load_explicit(&rt_lock_v, memory_order_relaxed)) {
            if (++n < 200) rt_spin_hint();
            else {
                n = 0;
#ifndef _WIN32
                sched_yield();
#endif
            }
        }
        if (!atomic_exchange_explicit(&rt_lock_v, 1, memory_order_acquire)) return;
    }
}
void rt_unlock(void) { atomic_store_explicit(&rt_lock_v, 0, memory_order_release); }
/* a host may set a real clock (l4d2vr: Source's CFastTimer/VPROF time with RDTSC against a
 * calibrated clock speed); the default counts calls, which fgm's tests rely on */
uint64_t (*rt_rdtsc_hook)(void);
uint64_t co_rdtsc(Cpu *c) { static uint64_t t; (void)c; rt_rdtsc_calls++; if (rt_rdtsc_hook) return rt_rdtsc_hook(); return t += 1000; }
uint32_t (*rt_swi_hook)(Cpu *c, uint32_t at, uint8_t n);
uint32_t co_swi(Cpu *c, uint32_t at, uint8_t n) {
    if (rt_swi_hook) return rt_swi_hook(c, at, n);
    fprintf(stderr, "guest INT %u at %08x (esp %08x)\n", n, at, R4(0x10));
    /* the game's assert/error functions break with the message in EAX or on the stack:
     * print any registers that point at readable text, and the code addresses on the stack */
    static const char *rn[8] = { "eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi" };
    for (int i = 0; i < 8; i++) {
        uint32_t p = R4(i * 4);
        if (p < 0x10000u || p >= 0x80000000u) continue;
        const uint8_t *s = MEM(p); int k = 0;
        while (k < 300 && s[k] >= 0x20 && s[k] < 0x7f) k++;
        if (k >= 4 && (s[k] == 0 || s[k] == '\n')) fprintf(stderr, "  %s -> \"%.*s\"\n", rn[i], k, (const char *)s);
    }
    fprintf(stderr, "  code addresses on the guest stack:");
    for (uint32_t sp = R4(0x10), n2 = 0; n2 < 400; sp += 4, n2++) {
        uint32_t v = M4(sp);
        if (v >= 0x401000u && v < 0x9dc000u) fprintf(stderr, " %08x", v);
    }
    fprintf(stderr, "\n");
    abort();
}
uint32_t co_in(Cpu *c, uint16_t port) { (void)c; (void)port; return 0; }
void co_out(Cpu *c, uint16_t port, uint32_t v) { (void)c; (void)port; (void)v; }

/* Reports a plain SSE2 CPU. Results go to the guest scratch block as EAX,EBX,EDX,ECX
 * (the order the generated code reads them back). */
uint32_t rt_cpuid(Cpu *c, uint32_t leaf) {
    uint32_t *o = (uint32_t *)MEM(c->scratch);
    rt_cpuid_calls++;
    o[0] = o[1] = o[2] = o[3] = 0;
    if (leaf == 0) { o[0] = 1; memcpy(&o[1], "Genu", 4); memcpy(&o[2], "ineI", 4); memcpy(&o[3], "ntel", 4); }
    else if (leaf == 1) { o[0] = 0x000006FB; o[2] = 0x07808111 | (1u << 25) | (1u << 26) | (1u << 23) | (1u << 15); o[3] = 1; }
    return c->scratch;
}

/* The real instructions use an 11-bit lookup table; exact bits differ per CPU model.
 * These give the correctly rounded value, which is inside the documented error bound. */
float rt_rsqrt(float v) { return (float)(1.0 / sqrt((double)v)); }
float rt_rcp(float v) { return (float)(1.0 / (double)v); }
