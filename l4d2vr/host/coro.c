/* vstdlib's coroutines (Coroutine_Create / Continue / YieldToMain), run by the host.
 *
 * Valve's version switches by copying the coroutine's stack in and out and longjmp'ing into the
 * saved context; a longjmp lands in the middle of a function, which translated code cannot do
 * (run 22: "call to 21601cb7: not a translated function", the address after CALL __setjmp3).
 * Only matchmaking.dll imports them. Here every coroutine is its own host thread with its own
 * guest stack; it runs as the thread that continued it (same TEB, so the same thread id, TLS and
 * last-error slot), and a hand-off makes exactly one of the two run at a time. The SEH chain head
 * (FS:[0]) is swapped with it, as the stack copy would have done. */
#include "shim.h"
#include "shims_win_common.h"

typedef struct Coro {
    int used, started, done, cancel;
    int turn;                       /* 0: the continuer runs, 1: the coroutine runs */
    uint32_t fn, param, handle;
    Cpu *cpu, *caller;
    uint32_t seh_caller, seh_coro;  /* FS:[0] of each side while the other one runs */
    pthread_mutex_t m; pthread_cond_t cv;
    struct Coro *outer;             /* the coroutine that was active when this one was continued */
} Coro;

#define NCORO 256
static Coro coros[NCORO];
static pthread_mutex_t coro_mx = PTHREAD_MUTEX_INITIALIZER;
static __thread Coro *t_active;     /* on the coroutine's own host thread: itself */
static Coro *active_on_main;        /* the one being continued (for GetCurrentlyActive) */

static Coro *coro_of(uint32_t h) {
    if (h < 1 || h > NCORO) return 0;
    Coro *k = &coros[h - 1];
    return k->used ? k : 0;
}

static void *coro_main(void *p) {
    Coro *k = p;
    Cpu *c = k->cpu;
    win_thread_bind(c);
    t_active = k;
    pthread_mutex_lock(&k->m);
    while (k->turn != 1) pthread_cond_wait(&k->cv, &k->m);
    pthread_mutex_unlock(&k->m);
    if (!k->cancel) {
        uint32_t args[1] = { k->param };
        cpu_call(c, k->fn, 1, args);
    }
    pthread_mutex_lock(&k->m);
    k->done = 1; k->turn = 0;
    pthread_cond_broadcast(&k->cv);
    pthread_mutex_unlock(&k->m);
    return 0;
}

/* HCoroutine Coroutine_Create(CoroutineFunc_t pFunc, void *pvParam) */
static void shim_VSTDLIB_Coroutine_Create(Cpu *c) {
    pthread_mutex_lock(&coro_mx);
    uint32_t h = 0;
    for (int i = 0; i < NCORO; i++) if (!coros[i].used) { h = (uint32_t)i + 1; break; }
    if (!h) { pthread_mutex_unlock(&coro_mx); host_fatal("Coroutine_Create: more than %d coroutines", NCORO); }
    Coro *k = &coros[h - 1];
    memset(k, 0, sizeof *k);
    k->used = 1; k->fn = ARG(0); k->param = ARG(1); k->handle = h;
    pthread_mutex_init(&k->m, 0); pthread_cond_init(&k->cv, 0);
    pthread_mutex_unlock(&coro_mx);
    static int said; if (said++ < 20) host_log("coroutine %u created: %08x(%08x)", h, k->fn, k->param);
    RET_CDECL(h);
}

/* hands the guest thread to the coroutine and waits until it yields or ends */
static void run_until_yield(Cpu *c, Coro *k) {
    uint32_t teb = R4(0x110);
    if (!k->started) {
        k->started = 1;
        k->cpu = cpu_new(0x100000);
        Cpu *kc = k->cpu;
        /* the coroutine is the continuing thread: its TEB and its Windows thread */
        kc->user = c->user;
        { Cpu *c2 = c; c = kc; R4(0x110) = teb; c = c2; }
        k->seh_coro = 0xffffffffu;
        pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, 64u << 20);
        pthread_t th;
        if (pthread_create(&th, &at, coro_main, k)) host_fatal("cannot create coroutine thread");
        pthread_attr_destroy(&at); pthread_detach(th);
    }
    k->caller = c;
    k->seh_caller = M4(teb);
    M4(teb) = k->seh_coro;
    pthread_mutex_lock(&k->m);
    k->turn = 1;
    pthread_cond_broadcast(&k->cv);
    while (k->turn != 0) pthread_cond_wait(&k->cv, &k->m);
    pthread_mutex_unlock(&k->m);
    k->seh_coro = M4(teb);
    M4(teb) = k->seh_caller;
}

/* bool Coroutine_Continue(HCoroutine hCoroutine, const char *pchName): true while it lives */
static void shim_VSTDLIB_Coroutine_Continue(Cpu *c) {
    Coro *k = coro_of(ARG(0));
    if (!k || k->done) RET_CDECL(0);
    Coro *outer = t_active ? t_active : active_on_main;
    k->outer = outer;
    if (!t_active) active_on_main = k;
    run_until_yield(c, k);
    if (!t_active) active_on_main = outer;
    if (k->done) {
        pthread_mutex_lock(&coro_mx);
        pthread_cond_destroy(&k->cv); pthread_mutex_destroy(&k->m);
        /* its guest stack and Cpu stay allocated (cpu_new has no free here); its host thread ended */
        k->used = 0;
        pthread_mutex_unlock(&coro_mx);
        RET_CDECL(0);
    }
    RET_CDECL(1);
}

/* void Coroutine_YieldToMain(): from inside a coroutine, back to whoever continued it */
static void shim_VSTDLIB_Coroutine_YieldToMain(Cpu *c) {
    Coro *k = t_active;
    if (!k) { host_log("Coroutine_YieldToMain outside a coroutine: ignored"); RET_CDECL(0); }
    pthread_mutex_lock(&k->m);
    k->turn = 0;
    pthread_cond_broadcast(&k->cv);
    while (k->turn != 1) pthread_cond_wait(&k->cv, &k->m);
    pthread_mutex_unlock(&k->m);
    RET_CDECL(0);
}

/* void Coroutine_Cancel(HCoroutine): a coroutine that never started is dropped; a running one
 * is left parked (its host thread waits forever) */
static void shim_VSTDLIB_Coroutine_Cancel(Cpu *c) {
    Coro *k = coro_of(ARG(0));
    if (k && !k->started) { k->cancel = 1; k->used = 0; }
    else if (k) { k->cancel = 1; host_log("Coroutine_Cancel(%u) while suspended: left parked", k->handle); }
    RET_CDECL(0);
}
static void shim_VSTDLIB_Coroutine_IsActive(Cpu *c) { RET_CDECL(t_active != 0); }
static void shim_VSTDLIB_Coroutine_GetCurrentlyActive(Cpu *c) { RET_CDECL(t_active ? t_active->handle : 0); }
static void shim_VSTDLIB_Coroutine_GetStackDepth(Cpu *c) { RET_CDECL(0); }
static void shim_VSTDLIB_Coroutine_DebugBreak(Cpu *c) { RET_CDECL(0); }
static void shim_VSTDLIB_Coroutine_ReleaseThreadMemory(Cpu *c) { RET_CDECL(0); }
static void shim_VSTDLIB_Coroutine_ValidateGlobals(Cpu *c) { RET_CDECL(1); }

#define E(name) { "VSTDLIB", #name, shim_VSTDLIB_##name }
const ShimEnt shims_coro[] = {
    E(Coroutine_Create), E(Coroutine_Continue), E(Coroutine_YieldToMain), E(Coroutine_Cancel),
    E(Coroutine_IsActive), E(Coroutine_GetCurrentlyActive), E(Coroutine_GetStackDepth),
    E(Coroutine_DebugBreak), E(Coroutine_ReleaseThreadMemory), E(Coroutine_ValidateGlobals),
    { 0, 0, 0 }
};
