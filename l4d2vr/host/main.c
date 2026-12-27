/* Entry of the PC / Quest host: load the game image, bind imports, run the game's own
 * entry point (its C runtime startup, which calls WinMain). */
#include "host.h"
#include <stdlib.h>
#include <pthread.h>
#include <time.h>

extern void (*rt_import_hook)(Cpu *c, uint32_t target);
extern void (*rt_fatal_hook)(const char *why);

static int trace_imports;
static unsigned long long trace_from; static long trace_left = 30000;
/* calls too frequent to be worth tracing from a frame on (timing, locks, math, audio, drawing) */
static int noisy(const char *n);
/* FGM_TRACE_ONLY=a,b,c: trace only calls whose dll or name contains one of these; otherwise all but the noisy ones */
static int traced(const char *dll, const char *name) {
    static char only[512]; static int only_init;
    if (!only_init) { only_init = 1; const char *e = getenv("FGM_TRACE_ONLY"); if (e) snprintf(only, sizeof only, "%s", e); }
    if (only[0]) {
        const char *s = only;
        while (*s) {
            const char *e = strchr(s, ','); size_t len = e ? (size_t)(e - s) : strlen(s);
            char tok[64]; snprintf(tok, sizeof tok, "%.*s", (int)len, s);
            if (tok[0] && (strstr(dll, tok) || strstr(name, tok))) return 1;
            s += len; if (*s == ',') s++;
        }
        return 0;
    }
    return !noisy(dll) && !noisy(name);
}
static int noisy(const char *n) {
    static const char *const skip[] = { "CriticalSection", "Sleep", "QueryPerformance", "TlsGetValue", "TlsSetValue", "sqrt", "_CI",
        "floor", "ceil", "pow", "exp", "mem", "IAudio", "IDirect3D", "D3DX", "Interlocked", "WaitForSingleObject", "SetEvent",
        "ResetEvent", "GetTickCount", "timeGetTime", "IDirectSound", "ordinal_2", "GetCurrentThreadId", "LockRect", "Unlock", 0 };
    for (int i = 0; skip[i]; i++) if (strstr(n, skip[i])) return 1;
    return 0;
}
extern volatile unsigned long long g_frames;
/* a guest address inside the exe or a translated DLL (stack walks for crash reports) */
static int is_code_addr(uint32_t v) { return (v >= 0x401000u && v < 0x460000u) || (v >= G_DLLS_LO && v < G_DLLS_HI); }

static void import_hook(Cpu *c, uint32_t target) {
    if (target >= G_IMPORT && (target - G_IMPORT) / 16 < g_nimports && !((target - G_IMPORT) & 15)) {
        uint32_t n = (target - G_IMPORT) / 16;
        Import *im = &g_imports[n];
        im->calls++;
        if (trace_imports) host_log("  [t%u] %s!%s (ret %08x)", c->tid, im->dll, im->name, M4(ESP));
        else if (trace_from && g_frames >= trace_from && trace_left > 0 && traced(im->dll, im->name)) {   /* FGM_TRACE_FROM=frame[,lines] */
            trace_left--; host_log("  f%llu [t%u] %s!%s (ret %08x)", g_frames, c->tid, im->dll, im->name, M4(ESP));
        }
        if (!im->fn) host_fatal("import not implemented: %s!%s (called from before %08x)", im->dll, im->name, M4(ESP));
        uint32_t prev = c->in_import, ret = M4(ESP);
        c->in_import = n + 1;
        c->pc = ret;
        im->fn(c);
        c->in_import = prev;
        return;
    }
    { extern int hooks_call_unknown(Cpu *c, uint32_t target); if (hooks_call_unknown(c, target)) return; }
    host_log("bad call on t%u: eax %08x ecx %08x edx %08x ebx %08x esp %08x ebp %08x esi %08x edi %08x pc %08x",
             c->tid, R4(0x0), R4(0x4), R4(0x8), R4(0xc), R4(0x10), R4(0x14), R4(0x18), R4(0x1c), c->pc);
    for (uint32_t i = 0, n = 0; i < 1024 && n < 24; i++) {
        uint32_t v = M4(ESP + 4 * i);
        if (is_code_addr(v)) { host_log("  stack +%03x: %08x", 4 * i, v); n++; }
    }
    host_fatal("call to %08x: not a translated function or import (return address %08x)", target, M4(ESP));
}

static void fatal_hook(const char *why) { host_fatal("runtime stop in %s", why); }
static void div0_hook(Cpu *c) {
    host_log("divide by zero on t%u: eax %08x ecx %08x edx %08x ebx %08x esp %08x ebp %08x esi %08x edi %08x pc %08x",
             c->tid, R4(0x0), R4(0x4), R4(0x8), R4(0xc), R4(0x10), R4(0x14), R4(0x18), R4(0x1c), c->pc);
    for (uint32_t i = 0, n = 0; i < 1024 && n < 24; i++) {
        uint32_t v = M4(ESP + 4 * i);
        if (is_code_addr(v)) { host_log("  stack +%03x: %08x", 4 * i, v); n++; }
    }
}

/* FGM_IMPORT_STATS=frame: at that presented frame, write every import and COM method the game
 * has called so far, with call counts, to E:/fgm/import-stats.txt (what a new backend must do) */
void imports_dump_at(unsigned long long frame) {
    static long long at = -2;
    if (at == -2) { const char *e = getenv("FGM_IMPORT_STATS"); at = e ? atoll(e) : -1; }
    if (at < 0 || frame != (unsigned long long)at) return;
    FILE *f = fopen("E:/l4d2vr/import-stats.txt", "w");
    if (!f) return;
    for (unsigned i = 0; i < g_nimports; i++)
        if (g_imports[i].calls) fprintf(f, "%10u %s!%s\n", g_imports[i].calls, g_imports[i].dll, g_imports[i].name);
    fclose(f);
    host_log("import stats written at frame %llu", frame);
}

/* x87 helpers for shims that return or take doubles on the x87 stack */
void x87_push(Cpu *c, double v) {
    for (int i = 7; i > 0; i--) R10(0x1100 + 0x10 * i) = R10(0x1100 + 0x10 * (i - 1));
    R10(0x1100) = v;
    c->top = (c->top - 1) & 7;
}
double x87_pop(Cpu *c) {
    double v = R10(0x1100);
    for (int i = 0; i < 7; i++) R10(0x1100 + 0x10 * i) = R10(0x1100 + 0x10 * (i + 1));
    c->top = (c->top + 1) & 7;
    return v;
}

/* Stall watchdog: when no frame has been presented for 10 s, print where every guest thread
 * is (the instruction it last started, or the import it is inside). */
extern Cpu *g_cpus[64];
extern volatile int g_ncpus;
extern volatile unsigned long long g_frames;
volatile unsigned long long g_vr_submits, g_vr_waits;
volatile unsigned g_vr_quads;
/* debug: L4D2_WATCH=hexaddr logs every change of that guest byte, with each guest thread's
 * guest-stack words that point into a loaded module (the callers of the code that wrote it) */
volatile uint32_t g_engine_loaded;
static void *byte_watch(void *p) {
    uint32_t a = (uint32_t)(uintptr_t)p;
    while (!g_engine_loaded) { struct timespec q = { 0, 200000 }; nanosleep(&q, 0); }
    uint8_t last = M1(a);
    host_log("watch %08x: %02x", a, last);
    for (;;) {
        uint8_t v = M1(a);
        if (v != last) {
            host_log("watch %08x: %02x -> %02x", a, last, v); last = v;
            for (int i = 0; i < g_ncpus && i < 64; i++) {
                Cpu *c = g_cpus[i]; uint32_t sp = R4(0x10); char line[400]; int o = 0, n = 0;
                for (uint32_t k = 0; k < 256 && n < 14; k++) { uint32_t w = M4(sp + 4 * k); if (w >= 0x20000000u && w < 0x28000000u) { o += snprintf(line + o, sizeof line - o, " %08x", w); n++; } }
                host_log("  t%u esp %08x:%s", c->tid, sp, line);
            }
        }
        struct timespec q = { 0, 20000 }; nanosleep(&q, 0);
    }
    return 0;
}
/* L4D2_T1PROF=1: where the game's main thread is, sampled every ms; every 5 s the most common places:
 * the import it is inside (or the 4 KB code page), and the two nearest guest-stack words that point into
 * code outside DXVK (0x20200000 and up), which are usually the callers. */
static void *t1prof(void *p) {
    (void)p;
    enum { N = 2048 };
    static struct { uint32_t at, a, b, n; } h[N]; unsigned nh = 0, all = 0; unsigned long long f0 = g_frames;
    for (;;) {
        struct timespec q = { 0, 1000000 }; nanosleep(&q, 0);
        if (g_ncpus < 1 || !g_engine_loaded) continue;
        Cpu *c = g_cpus[0]; uint32_t im = c->in_import, at = im ? 0xF0000000u + im : c->pc & ~0xFFFu, sp = R4(0x10), w2[2] = { 0, 0 }; int n = 0;
        if (sp > 0x10000u && sp < 0xF0000000u) for (uint32_t k = 0; k < 512 && n < 2; k++) { uint32_t w = M4(sp + 4 * k); if (w >= 0x20200000u && w < 0x28000000u) w2[n++] = w; }
        unsigned i; for (i = 0; i < nh && (h[i].at != at || h[i].a != w2[0] || h[i].b != w2[1]); i++) ;
        if (i == nh && nh < N) { nh++; h[i].at = at; h[i].a = w2[0]; h[i].b = w2[1]; h[i].n = 0; }
        if (i < N) h[i].n++;
        /* L4D2_T1PROF=2: also totals per module (where the thread is) and per 4 KB code page anywhere on its stack (callers included) */
        enum { PN = 8192 }; static struct { uint32_t pg, n, last; } pgs[PN]; static unsigned excl[40]; static int deep = -1; extern const char *mod_name_at(uint32_t a, uint32_t *base);
        if (deep < 0) { const char *e = getenv("L4D2_T1PROF"); deep = e && atoi(e) >= 2; }
        if (deep) {
            if (im) excl[39]++; else { uint32_t pg = c->pc >> 24; if (pg >= 0x20 && pg < 0x20 + 38) excl[pg - 0x20]++; else excl[38]++; }
            uint32_t teb_ = R4(0x110), top_ = teb_ > 0x10000u ? M4(teb_ + 4) : 0; if (sp > 0x10000u && sp < 0xF0000000u && top_ > sp && top_ - sp < 0x4000000u) for (uint32_t k = 0; k < 3000 && sp + 4 * k + 4 <= top_; k++) { uint32_t w = M4(sp + 4 * k); if (w < 0x20000000u || w >= 0x28000000u) continue; uint32_t pg = w >> 12, hh = (pg * 2654435761u) % PN;
                while (pgs[hh].pg && pgs[hh].pg != pg) hh = (hh + 1) % PN;
                if (!pgs[hh].pg) { pgs[hh].pg = pg; pgs[hh].n = 0; pgs[hh].last = 0; } if (pgs[hh].last != all + 1) { pgs[hh].last = all + 1; pgs[hh].n++; } }
        }
        /* L4D2_T1PROF=3: every 100 ms the code addresses on the stack, nearest first (t1stack lines) */
        { static int st3 = -1; if (st3 < 0) { const char *e = getenv("L4D2_T1PROF"); st3 = e && atoi(e) >= 3; }
          if (st3 && all % 100 == 50) { uint32_t teb2 = R4(0x110), top2 = teb2 > 0x10000u ? M4(teb2 + 4) : 0; char ln[1500]; int q = 0; int cnt = 0;
            if (sp > 0x10000u && top2 > sp && top2 - sp < 0x4000000u) for (uint32_t k = 0; k < 6000 && sp + 4 * k + 4 <= top2 && cnt < 60 && q < 1450; k++) { uint32_t w = M4(sp + 4 * k); if (w < 0x20000000u || w >= 0x28000000u) continue; uint32_t bs = 0; const char *nm = mod_name_at(w, &bs); if (!nm) continue; q += snprintf(ln + q, sizeof ln - q, " %.6s+%x", nm, w - bs); cnt++; }
            host_log("t1stack: pc %08x im %u |%s", c->pc, im, ln); } }
        if (deep && all + 1 >= 4000) {
            for (int k = 0; k < 40; k++) if (excl[k] * 200 >= 4000) { uint32_t bs = 0; const char *nm = k == 39 ? "(imports)" : k == 38 ? "(other)" : mod_name_at(((uint32_t)k + 0x20) << 24, &bs); host_log("t1mod: %5.1f%%  %02x......  %s", 100.0 * excl[k] / 4000, k + 0x20, nm ? nm : "?"); }
            memset(excl, 0, sizeof excl);
            for (int k = 0; k < 150; k++) { unsigned bi = 0, bn = 0; for (unsigned z = 0; z < PN; z++) if (pgs[z].pg && pgs[z].n > bn) { bn = pgs[z].n; bi = z; } if (!bn) break; uint32_t bs = 0; const char *nm = mod_name_at(pgs[bi].pg << 12, &bs); host_log("t1page: %5.1f%%  %s+%05x", 100.0 * bn / 4000, nm ? nm : "?", (pgs[bi].pg << 12) - bs); pgs[bi].n = 0; }
            memset(pgs, 0, sizeof pgs);
        }
        if (++all < 4000) continue;
        host_log("t1prof: %u samples, %llu frames", all, g_frames - f0); f0 = g_frames;
        for (int k = 0; k < 24; k++) {
            unsigned b = 0; for (i = 1; i < nh; i++) if (h[i].n > h[b].n) b = i;
            if (!nh || !h[b].n) break;
            uint32_t x = h[b].at; const char *nm = x > 0xF0000000u && x - 0xF0000001u < g_nimports ? g_imports[x - 0xF0000001u].name : "code";
            host_log("t1prof: %5.1f%%  %-28s %08x  from %08x %08x", 100.0 * h[b].n / all, nm, x, h[b].a, h[b].b); h[b].n = 0;
        }
        nh = 0; all = 0;
    }
    return 0;
}
static void *watchdog(void *p) {
    (void)p;
    { const char *e = getenv("L4D2_T1PROF"); pthread_t t; if (e && atoi(e) > 0) pthread_create(&t, NULL, t1prof, NULL); }
    unsigned long long last = 0, lastvr = 0; int quiet = 0, tick = 0;
    for (;;) {
        struct timespec t = { 5, 0 }; nanosleep(&t, 0);
        if (++tick % 2 == 0)
            host_log("frames: %llu presented, %llu VR pose waits, %llu eye submits, %u overlay layers", g_frames, g_vr_waits, g_vr_submits, g_vr_quads);
        if (g_frames != last || g_vr_submits != lastvr) { last = g_frames; lastvr = g_vr_submits; quiet = 0; continue; }
        if (++quiet < 2) continue;
        host_log("--- no frame for %d s; guest threads:", quiet * 5);
        if (g_ncpus > 0) {                                   /* where does thread 1 spend its time */
            enum { N = 400 };
            static uint32_t s[N];
            for (int i = 0; i < N; i++) { s[i] = g_cpus[0]->in_import ? 0xF0000000u + g_cpus[0]->in_import : g_cpus[0]->pc; struct timespec q = { 0, 5000000 }; nanosleep(&q, 0); }
            char line[600]; int o = 0;
            for (int k = 0; k < 10; k++) {
                uint32_t best = 0; int bc = 0;
                for (int i = 0; i < N; i++) {
                    if (!s[i]) continue;
                    int n = 0; for (int j = i; j < N; j++) if (s[j] == s[i]) n++;
                    if (n > bc) { bc = n; best = s[i]; }
                }
                if (!bc) break;
                /* a guest pc can also be up there (import stubs): only a real import index is a name
                 * (run 39: a bad index read freed memory here and took the host down) */
                if (best > 0xF0000000u && best - 0xF0000001u < g_nimports) o += snprintf(line + o, sizeof line - o, " %s:%d", g_imports[best - 0xF0000001u].name, bc);
                else o += snprintf(line + o, sizeof line - o, " %08x:%d", best, bc);
                for (int i = 0; i < N; i++) if (s[i] == best) s[i] = 0;
            }
            host_log("  t1 samples:%s", line);
        }
        for (int i = 0; i < g_ncpus && i < 64; i++) {
            Cpu *c = g_cpus[i];
            if (c->in_import) host_log("  t%u in %s!%s, called from before %08x", c->tid, g_imports[c->in_import - 1].dll, g_imports[c->in_import - 1].name, c->pc);
            else host_log("  t%u at %08x (esp %08x)", c->tid, c->pc, R4(0x10));
        }
    }
    return 0;
}

#ifdef _WIN32
#include <windows.h>
/* host crash: say what was touched (as a guest address when it is in guest memory) and where
 * every guest thread was */
static LONG CALLBACK crash_handler(EXCEPTION_POINTERS *e) {
    DWORD code = e->ExceptionRecord->ExceptionCode;
    if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_INT_DIVIDE_BY_ZERO && code != EXCEPTION_STACK_OVERFLOW &&
        code != EXCEPTION_ILLEGAL_INSTRUCTION) return EXCEPTION_CONTINUE_SEARCH;
    uintptr_t a = e->ExceptionRecord->NumberParameters > 1 ? e->ExceptionRecord->ExceptionInformation[1] : 0;
    int write = e->ExceptionRecord->NumberParameters > 0 && e->ExceptionRecord->ExceptionInformation[0] == 1;
    fprintf(stderr, "HOST CRASH %08lx at host %p, %s %p", code, e->ExceptionRecord->ExceptionAddress, write ? "writing" : "reading", (void *)a);
    if (a >= (uintptr_t)MB && a < (uintptr_t)MB + ((uintptr_t)1 << 32)) fprintf(stderr, " = guest %08x", (uint32_t)(a - (uintptr_t)MB));
    /* exe offset of the faulting code: look it up with nm -n l4d2vr.exe (image base 0x140000000) */
    HMODULE self = GetModuleHandleA(NULL);
    fprintf(stderr, " (exe %p, rva %llx)\n", (void *)self,
            (unsigned long long)((uintptr_t)e->ExceptionRecord->ExceptionAddress - (uintptr_t)self));
    {   /* which module, and the host return addresses on this thread (module+offset each) */
        /* unwind from the faulting context (RtlCaptureStackBackTrace from here sees only the handler) */
        void *fr[24]; USHORT nf = 0;
        {
            CONTEXT ctx = *e->ContextRecord;
            while (nf < 24 && ctx.Rip) {
                DWORD64 base = 0; PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(ctx.Rip, &base, NULL);
                if (!rf) { ctx.Rip = *(DWORD64 *)ctx.Rsp; ctx.Rsp += 8; }   /* leaf function */
                else { void *hd = NULL; DWORD64 ef = 0; RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, ctx.Rip, rf, &ctx, &hd, &ef, NULL); }
                if (!ctx.Rip) break;
                fr[nf++] = (void *)ctx.Rip;
            }
        }
        void *pc = e->ExceptionRecord->ExceptionAddress;
        for (int k = -1; k < (int)nf; k++) {
            void *p = k < 0 ? pc : fr[k]; HMODULE m = NULL; char nm[MAX_PATH] = "?";
            if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)p, &m) && m) {
                GetModuleFileNameA(m, nm, sizeof nm); const char *b = strrchr(nm, '\\');
                fprintf(stderr, "  %s %s+%llx\n", k < 0 ? "fault" : "host", b ? b + 1 : nm, (unsigned long long)((uintptr_t)p - (uintptr_t)m));
            } else fprintf(stderr, "  %s %p\n", k < 0 ? "fault" : "host", p);
        }
        fprintf(stderr, "  crashing host thread %lu\n", GetCurrentThreadId());
    }
    for (int i = 0; i < g_ncpus && i < 64; i++) {
        Cpu *c = g_cpus[i];
        if (c->in_import) fprintf(stderr, "  t%u in %s!%s, called from before %08x\n", c->tid, g_imports[c->in_import - 1].dll, g_imports[c->in_import - 1].name, c->pc);
        else fprintf(stderr, "  t%u at %08x (eax %08x ecx %08x edx %08x ebx %08x esp %08x ebp %08x esi %08x edi %08x)\n", c->tid, c->pc,
                     R4(0), R4(4), R4(8), R4(12), R4(16), R4(20), R4(24), R4(28));
        /* code addresses on the guest stack, innermost first (return addresses, plus noise) */
        fprintf(stderr, "     stack:");
        uint32_t sp = R4(16), top = M4(R4(0x110) + 4);
        for (int n = 0; sp + 4 <= top && n < 24; sp += 4) {
            uint32_t v = M4(sp);
            if (is_code_addr(v)) { fprintf(stderr, " %08x", v); n++; }
        }
        fprintf(stderr, "\n");
    }
    fflush(stderr);
    TerminateProcess(GetCurrentProcess(), code);
    return EXCEPTION_CONTINUE_SEARCH;
}
#endif

/* FGM_SAMPLE_AFTER=N: after N seconds, sample thread 1's position 4000 times over 20 s and log
 * the 40 most common addresses (where the game is busy while frames keep coming) */
static void *sampler(void *p) {
    int after = *(int *)p;
    struct timespec t = { after, 0 }; nanosleep(&t, 0);
    enum { N = 2000 };
    static uint32_t s[N];
    int which = getenv("FGM_SAMPLE_THREAD") ? atoi(getenv("FGM_SAMPLE_THREAD")) : 0;
    for (int th = 0; th < g_ncpus && th < 16; th++) {
    if (which && th + 1 != which) continue;
    for (int i = 0; i < N; i++) {
        Cpu *c = g_cpus[th];
        s[i] = c->in_import ? 0xF0000000u + c->in_import : c->pc;
        struct timespec q = { 0, 2000000 }; nanosleep(&q, 0);
    }
    host_log("--- t%d samples after %d s:", th + 1, after);
    for (int k = 0; k < 12; k++) {
        uint32_t best = 0; int bc = 0;
        for (int i = 0; i < N; i++) {
            if (!s[i]) continue;
            int n = 0; for (int j = i; j < N; j++) if (s[j] == s[i]) n++;
            if (n > bc) { bc = n; best = s[i]; }
        }
        if (!bc) break;
        if (best >= 0xF0000000u) host_log("  sample %5d import %s!%s", bc, g_imports[best - 0xF0000001u].dll, g_imports[best - 0xF0000001u].name);
        else host_log("  sample %5d at %08x", bc, best);
        for (int i = 0; i < N; i++) if (s[i] == best) s[i] = 0;
    }
    }
    return 0;
}

void sync_dump(void);
static void *sync_dumper(void *p) {
    (void)p; const char *e = getenv("FGM_LOG_SYNC"); int secs = e ? atoi(e) : 0; if (secs < 5) secs = 60;   /* FGM_LOG_SYNC=secs */
    struct timespec t = { secs, 0 }; nanosleep(&t, 0); sync_dump();
    host_log("--- all guest threads at 60 s:");
    for (int i = 0; i < g_ncpus && i < 64; i++) {
        Cpu *c = g_cpus[i];
        if (c->in_import) host_log("  t%u in %s!%s, called from before %08x (esp %08x)", c->tid, g_imports[c->in_import - 1].dll, g_imports[c->in_import - 1].name, c->pc, R4(0x10));
        else host_log("  t%u at %08x (esp %08x)", c->tid, c->pc, R4(0x10));
        uint32_t sp = R4(0x10), top = M4(R4(0x110) + 4); char line[400]; int o = 0;
        for (int n = 0; sp + 4 <= top && n < 16; sp += 4) {
            uint32_t v = M4(sp);
            if (is_code_addr(v)) { o += snprintf(line + o, sizeof line - o, " %08x", v); n++; }
        }
        host_log("     stack:%s", line);
    }
    return 0;
}

/* The command line the game sees. Source reads it through tier0 (GetCommandLineA/W).
 * L4D2VR's README launch options, plus -novid (no intro Bink) and -steam: without it launcher.dll
 * appends -insecure and the menu shows its warning box (the Steam stand-in reports every DLL
 * signature as valid). +cl_ignore_vpk_assocation 1: gameui otherwise runs addoninstaller.exe
 * to own .vpk files and shows an "Unable to set VPK Association" box when that fails.
 * -nojoy is NOT given: the mod's controller input is OpenVR, the game pad path stays as is.
 * L4D2_ARGS adds more. */
const char *host_command_line(void) {
    static char cl[1024];
    if (!cl[0]) {
        const char *extra = getenv("L4D2_ARGS");
        snprintf(cl, sizeof cl, "\"%s\\left4dead2.exe\" -game left4dead2 -steam -novid -heapsize 2097151 -processheap -windowed +cl_ignore_vpk_assocation 1%s%s%s",
                 GAME_WIN_DIR,
#ifdef __ANDROID__
                 " +joystick 1",   /* Touch controllers as a pad in the main menu (platform_android.c) */
#else
                 "",
#endif
                 extra ? " " : "", extra ? extra : "");
    }
    return cl;
}

void profiler_start(void);
#ifdef __ANDROID__
#define main l4d2_main   /* main_android.c runs it on the game thread */
#endif
uint64_t host_time_ns(void);
static uint64_t rdtsc_3ghz(void) { return host_time_ns() * 3; }   /* a 3 GHz TSC on the real clock */
int main(int argc, char **argv) {
    { extern uint64_t (*rt_rdtsc_hook)(void); rt_rdtsc_hook = rdtsc_3ghz; }
    { extern void (*rt_div0_hook)(Cpu *); rt_div0_hook = div0_hook; }
    profiler_start();
    if (getenv("FGM_LOG_SYNC")) { pthread_t st; pthread_create(&st, 0, sync_dumper, 0); pthread_detach(st); }
    if (getenv("FGM_SAMPLE_AFTER")) {
        static int after; after = atoi(getenv("FGM_SAMPLE_AFTER"));
        pthread_t st; pthread_create(&st, 0, sampler, &after); pthread_detach(st);
    }
#ifdef _WIN32
    AddVectoredExceptionHandler(0, crash_handler);
#endif
    if (getenv("FGM_TRACE_FROM")) { const char *e = getenv("FGM_TRACE_FROM"); trace_from = strtoull(e, 0, 10); if (strchr(e, ',')) trace_left = atol(strchr(e, ',') + 1); }
    const char *dir = 0, *mod = 0; int check_imports = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--trace-imports")) trace_imports = 1;
        else if (!strcmp(argv[i], "--mod") && i + 1 < argc) mod = argv[++i];
        else if (!strcmp(argv[i], "--check-imports")) check_imports = 1;
        else dir = argv[i];
    }
    if (!dir || !mod) {
        fprintf(stderr, "usage: l4d2vr [--trace-imports] --mod <port folder: d3d9.dll, vr/, left4dead2/, sys/> <Left 4 Dead 2 folder>\n");
        return 2;
    }
    snprintf(g_game_dir, sizeof g_game_dir, "%s", dir);
    snprintf(g_mod_dir, sizeof g_mod_dir, "%s", mod);
    for (char *q = g_game_dir; *q; q++) if (*q == '\\') *q = '/';
    for (char *q = g_mod_dir; *q; q++) if (*q == '\\') *q = '/';
    host_user_dir_init();
    host_mods_init();
    { extern void debug_install(void); debug_install(); }
    /* only the base game files in l4d2vr/required-files.txt are needed (no mod files); the
     * binaries must be the exact ones the code was translated from */
    {
        int bad = game_files_check(g_game_dir);
        if (bad) host_fatal("%d required game file(s) missing or not the version this port was made from (see above)", bad);
    }
    char path[1100];
    snprintf(path, sizeof path, "%s/left4dead2.exe", dir);
    if (!mem_init()) host_fatal("cannot reserve guest address space");
    if (!load_image(path, &g_exe)) host_fatal("cannot load %s", path);
    if (g_exe.base != G_IMAGE) host_fatal("unexpected image base %08x", g_exe.base);
    rt_import_hook = import_hook;
    rt_fatal_hook = fatal_hook;
    { extern void hooks_init(void); hooks_init(); }
    seh_install();
    Cpu *c = cpu_new(G_STACK_SIZE);
    modules_bind_exe(c);
    if (check_imports) { extern void modules_check_imports(Cpu *c); modules_check_imports(c); return 0; }
    pthread_t wd; pthread_create(&wd, 0, watchdog, 0); pthread_detach(wd);
    if (getenv("L4D2_WATCH")) { pthread_t bw; pthread_create(&bw, 0, byte_watch, (void *)(uintptr_t)strtoul(getenv("L4D2_WATCH"), 0, 16)); pthread_detach(bw); }
    host_log("command line: %s", host_command_line());
    host_log("starting game entry %08x", g_exe.entry);
    cpu_call(c, g_exe.entry, 0, 0);
    host_log("game entry returned, eax=%08x", EAX);
    return 0;
}
