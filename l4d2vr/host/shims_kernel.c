/* KERNEL32.dll (stdcall), part 1: waitable objects and waits, critical sections, SRW locks,
 * condition variables, one-time init, interlocked + SList, threads, TLS/FLS, the thread pool,
 * handles, modules, resources and exceptions.
 * Files/console/pipes: shims_win_file.c. Memory, time, locale, environment, system:
 * shims_win_sys.c. API-set names (api-ms-win-core-*) bind to these KERNEL32 entries (loader.c). */
#define _FILE_OFFSET_BITS 64
#include "shims_win_common.h"
#include <time.h>
#include <errno.h>
#include <sched.h>
#include <unistd.h>
#include <ctype.h>
#include <strings.h>

#define S(name) static void shim_KERNEL32_##name(Cpu *c)
#define E(name) { "KERNEL32", #name, shim_KERNEL32_##name }
#define INVALID 0xffffffffu
#define WAIT_TIMEOUT_ 0x102u

void rt_lock(void);
void rt_unlock(void);
uint32_t dispatch_exception(Cpu *c, uint32_t code, uint32_t addr, uint32_t eip, uint32_t nparams, const uint32_t *params);

/* ================= waitable objects ================= */
enum { W_EVENT, W_MUTEX, W_SEM, W_THREAD, W_PROCESS };
typedef struct WTimer WTimer;
struct WObj {
    WinObjHdr hdr;
    pthread_mutex_t m; pthread_cond_t cv;
    int kind, signaled, manual, count, max, rec;
    int waiters;                        /* threads in wait_objs' single-object wait on cv (under m) */
    int any_w;                          /* threads in a several-object wait that includes this object (atomic) */
    uint32_t owner;                    /* mutex: owning thread id, 0 = free */
    uint32_t exit_code;
    char name[160];
    Cpu *cpu; uint32_t start, arg, tid; int suspend, priority;
    WTimer *timer;
};

/* named objects (CreateEvent/Mutex/Semaphore with a name, Open*) */
static pthread_mutex_t names_mx = PTHREAD_MUTEX_INITIALIZER;
#define MAXNAMED 512
static WObj *named[MAXNAMED];

static void wobj_release(void *p) {
    WObj *o = p;
    if (o->name[0]) {
        pthread_mutex_lock(&names_mx);
        for (int i = 0; i < MAXNAMED; i++) if (named[i] == o) named[i] = 0;
        pthread_mutex_unlock(&names_mx);
    }
    if (o->timer) return;                                   /* its timer thread keeps using it */
    pthread_mutex_destroy(&o->m); pthread_cond_destroy(&o->cv);
    free(o);
}
static WObj *wobj_new(int kind) {
    WObj *o = calloc(1, sizeof *o);
    if (!o) host_fatal("out of memory");
    pthread_mutex_init(&o->m, 0); pthread_cond_init(&o->cv, 0);
    o->kind = kind; o->hdr.refs = 1; o->hdr.release = wobj_release;
    return o;
}
static int htype_of(int kind) { return kind == W_MUTEX ? H_MUTEX : kind == W_SEM ? H_SEM : (kind == W_THREAD || kind == W_PROCESS) ? H_THREAD : H_EVENT; }

/* An existing object with this name, with a new reference, or 0 (*wrong: another kind) */
static WObj *named_find(const char *name, int kind, int *wrong) {
    *wrong = 0;
    if (!name || !name[0]) return 0;
    WObj *r = 0;
    pthread_mutex_lock(&names_mx);
    for (int i = 0; i < MAXNAMED; i++)
        if (named[i] && !strcmp(named[i]->name, name) && named[i]->hdr.refs > 0) {
            if (named[i]->kind != kind) *wrong = 1;
            else { r = named[i]; win_obj_ref(r); }
            break;
        }
    pthread_mutex_unlock(&names_mx);
    return r;
}
static void named_add(WObj *o, const char *name) {
    if (!name || !name[0]) return;
    snprintf(o->name, sizeof o->name, "%s", name);
    pthread_mutex_lock(&names_mx);
    for (int i = 0; i < MAXNAMED; i++) if (!named[i]) { named[i] = o; break; }
    pthread_mutex_unlock(&names_mx);
}
static void gname(uint32_t g, int wide, char *out, size_t cap) {
    out[0] = 0;
    if (!g) return;
    if (wide) gw_to_utf8(GP(g), out, cap); else snprintf(out, cap, "%s", (char *)GP(g));
}

/* Waits on several objects: those waiters sleep on one shared condition that every signal
 * bumps (only while such a waiter exists). */
static pthread_mutex_t any_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t any_cv = PTHREAD_COND_INITIALIZER;
static uint32_t any_gen; static int any_waiters;
/* o signaled: wake the several-object waiters only if one of them waits on o (any_w). Before, every
 * signal anywhere woke all of them (the engine's job threads ~800 times a second each), and they then
 * fought the signalling main thread for the objects' mutexes. */
static void any_notify(WObj *o) {
    if (__atomic_load_n(&o->any_w, __ATOMIC_SEQ_CST) && __atomic_load_n(&any_waiters, __ATOMIC_SEQ_CST)) {
        pthread_mutex_lock(&any_mx); any_gen++; pthread_cond_broadcast(&any_cv); pthread_mutex_unlock(&any_mx);
    }
}
/* bionic's cond_broadcast is a futex syscall even with no waiter: SetEvent from the game's
 * queued-render handoff cost ~2% of the main thread. Only wake when someone waits on cv. */
static void wobj_signal(WObj *o) {
    pthread_mutex_lock(&o->m); o->signaled = 1; if (o->waiters) pthread_cond_broadcast(&o->cv); pthread_mutex_unlock(&o->m);
    any_notify(o);
}

/* deadline (host_time_ns) -> pthread_cond_timedwait; 0 = woken, ETIMEDOUT = past the deadline */
static int cond_wait_until(pthread_cond_t *cv, pthread_mutex_t *m, uint64_t deadline) {
    if (deadline == UINT64_MAX) return pthread_cond_wait(cv, m);
    uint64_t now = host_time_ns();
    if (now >= deadline) return ETIMEDOUT;
    uint64_t left = deadline - now;
    if (left > 3600ull * 1000000000ull) left = 3600ull * 1000000000ull;
    struct timespec t; clock_gettime(CLOCK_REALTIME, &t);
    uint64_t ns = (uint64_t)t.tv_nsec + left % 1000000000ull;
    t.tv_sec += (time_t)(left / 1000000000ull + ns / 1000000000ull); t.tv_nsec = (long)(ns % 1000000000ull);
    int r = pthread_cond_timedwait(cv, m, &t);
    if (r == ETIMEDOUT && host_time_ns() < deadline) r = 0;
    return r;
}
static uint64_t deadline_of(uint32_t ms) { return ms == W_INFINITE ? UINT64_MAX : host_time_ns() + (uint64_t)ms * 1000000ull; }

static int wobj_ready(WObj *o, uint32_t tid) {
    switch (o->kind) {
    case W_SEM: return o->count > 0;
    case W_MUTEX: return !o->owner || o->owner == tid;
    default: return o->signaled;
    }
}
static void wobj_take(WObj *o, uint32_t tid) {
    switch (o->kind) {
    case W_EVENT: if (!o->manual) o->signaled = 0; break;
    case W_SEM: o->count--; break;
    case W_MUTEX: o->owner = tid; o->rec++; break;
    default: break;
    }
}

/* the thread object of a running guest thread (created on demand: the main thread) */
static pthread_mutex_t threads_mx = PTHREAD_MUTEX_INITIALIZER;
#define MAXTHREADS 1024
static WObj *thread_objs[MAXTHREADS];
static void thread_obj_add(WObj *o) {
    pthread_mutex_lock(&threads_mx);
    for (int i = 0; i < MAXTHREADS; i++) if (!thread_objs[i]) { thread_objs[i] = o; break; }
    pthread_mutex_unlock(&threads_mx);
}
static void thread_obj_remove(WObj *o) {
    pthread_mutex_lock(&threads_mx);
    for (int i = 0; i < MAXTHREADS; i++) if (thread_objs[i] == o) thread_objs[i] = 0;
    pthread_mutex_unlock(&threads_mx);
}
static WObj *thread_obj(Cpu *c) {
    WinThread *t = win_thread(c);
    if (!t->obj) {
        WObj *o = wobj_new(W_THREAD);
        o->tid = t->tid; o->cpu = c;
        t->obj = o;
        thread_obj_add(o);
    }
    return t->obj;
}
static WObj *process_obj(void) {
    static WObj *p; static pthread_mutex_t mx = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&mx); if (!p) { p = wobj_new(W_PROCESS); p->tid = W_PID; } pthread_mutex_unlock(&mx);
    return p;
}
static WObj *always_signaled(void) {
    static WObj *p; static pthread_mutex_t mx = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&mx); if (!p) { p = wobj_new(W_EVENT); p->manual = 1; p->signaled = 1; } pthread_mutex_unlock(&mx);
    return p;
}

/* FGM_LOG_SYNC (main.c): every event/mutex/semaphore/thread handle and its state */
void sync_dump(void) {
    host_log("--- sync objects (handle kind signaled/count owner):");
    for (uint32_t h = 0x1000; h < 0x1000 + 4 * 65536u; h += 4) {
        Handle *x = handle_get(h, 0);
        if (!x || !(x->type == H_EVENT || x->type == H_MUTEX || x->type == H_SEM || x->type == H_THREAD)) continue;
        WObj *o = x->p;
        host_log("  %08x kind %d signaled %d count %d owner %x", h, o->kind, o->signaled, o->count, o->owner);
    }
}

/* handle -> object (no new reference; pseudo handles allowed). Files count as signaled. */
WObj *wobj_of(Cpu *c, uint32_t h) {
    if (h == W_CUR_THREAD) return c ? thread_obj(c) : 0;
    if (h == W_CUR_PROC) return process_obj();
    Handle *x = handle_get(h, 0);
    if (!x) return 0;
    switch (x->type) {
    case H_EVENT: case H_MUTEX: case H_SEM: case H_THREAD: return x->p;
    case H_FILE: return always_signaled();
    default: return 0;
    }
}
static WObj *wobj_type(uint32_t h, int kind) {
    Handle *x = handle_get(h, 0);
    if (!x || x->type != htype_of(kind)) return 0;
    WObj *o = x->p;
    return o->kind == kind ? o : 0;
}

/* WaitForMultipleObjects. Returns WAIT_OBJECT_0 + i, WAIT_TIMEOUT or WAIT_FAILED. */
static uint32_t wait_objs(Cpu *c, uint32_t n, WObj **o, int all, uint32_t ms) {
    uint32_t tid = c ? win_tid(c) : 0;
    uint64_t dl = deadline_of(ms);
    if (n == 1) {
        WObj *x = o[0];
        pthread_mutex_lock(&x->m);
        int r = 0;
        while (!wobj_ready(x, tid) && r != ETIMEDOUT) {
            if (ms == 0) { r = ETIMEDOUT; break; }
            x->waiters++; r = cond_wait_until(&x->cv, &x->m, dl); x->waiters--;
        }
        uint32_t res = WAIT_TIMEOUT_;
        if (wobj_ready(x, tid)) { wobj_take(x, tid); res = 0; }
        pthread_mutex_unlock(&x->m);
        return res;
    }
    /* lock order for wait-all: by address, each object once */
    WObj *sorted[64]; uint32_t ns = 0;
    if (all) {
        for (uint32_t i = 0; i < n; i++) {
            int dup = 0; for (uint32_t k = 0; k < ns; k++) if (sorted[k] == o[i]) dup = 1;
            if (dup) { g_last_error = 87; return INVALID; }
            sorted[ns++] = o[i];
        }
        for (uint32_t i = 1; i < ns; i++) for (uint32_t k = i; k > 0 && sorted[k] < sorted[k - 1]; k--) { WObj *t = sorted[k]; sorted[k] = sorted[k - 1]; sorted[k - 1] = t; }
    }
    for (uint32_t i = 0; i < n; i++) __atomic_add_fetch(&o[i]->any_w, 1, __ATOMIC_SEQ_CST);
    pthread_mutex_lock(&any_mx);
    __atomic_add_fetch(&any_waiters, 1, __ATOMIC_SEQ_CST);
    uint32_t res = WAIT_TIMEOUT_;
    for (;;) {
        uint32_t gen = any_gen;
        pthread_mutex_unlock(&any_mx);
        if (all) {
            for (uint32_t k = 0; k < ns; k++) pthread_mutex_lock(&sorted[k]->m);
            int ready = 1;
            for (uint32_t k = 0; k < ns && ready; k++) ready = wobj_ready(sorted[k], tid);
            if (ready) for (uint32_t k = 0; k < ns; k++) wobj_take(sorted[k], tid);
            for (uint32_t k = ns; k > 0; k--) pthread_mutex_unlock(&sorted[k - 1]->m);
            if (ready) { res = 0; pthread_mutex_lock(&any_mx); break; }
        } else {
            int got = -1;
            for (uint32_t i = 0; i < n && got < 0; i++) {
                pthread_mutex_lock(&o[i]->m);
                if (wobj_ready(o[i], tid)) { wobj_take(o[i], tid); got = (int)i; }
                pthread_mutex_unlock(&o[i]->m);
            }
            if (got >= 0) { res = (uint32_t)got; pthread_mutex_lock(&any_mx); break; }
        }
        pthread_mutex_lock(&any_mx);
        int r = 0;
        while (any_gen == gen && r != ETIMEDOUT) r = ms == 0 ? ETIMEDOUT : cond_wait_until(&any_cv, &any_mx, dl);
        if (r == ETIMEDOUT && any_gen == gen) break;
    }
    __atomic_sub_fetch(&any_waiters, 1, __ATOMIC_SEQ_CST);
    pthread_mutex_unlock(&any_mx);
    for (uint32_t i = 0; i < n; i++) __atomic_sub_fetch(&o[i]->any_w, 1, __ATOMIC_SEQ_CST);
    return res;
}
uint32_t wait_handles(Cpu *c, uint32_t n, const uint32_t *h, int all, uint32_t ms) {
    if (!n || n > 64) { g_last_error = 87; return INVALID; }
    WObj *o[64];
    for (uint32_t i = 0; i < n; i++) {
        o[i] = wobj_of(c, h[i]);
        if (!o[i]) { g_last_error = 6; return INVALID; }
    }
    for (uint32_t i = 0; i < n; i++) win_obj_ref(o[i]);
    uint32_t r = wait_objs(c, n, o, all, ms);
    for (uint32_t i = 0; i < n; i++) win_obj_unref(o[i]);
    return r;
}
uint32_t wait_multiple(uint32_t n, uint32_t handles, int all, uint32_t ms) {
    uint32_t h[64];
    if (n > 64) n = 64;
    for (uint32_t i = 0; i < n; i++) h[i] = M4(handles + 4 * i);
    return wait_handles(win_cpu_self(), n, h, all, ms);
}

uint32_t wobj_handle_new_event(int manual, int initial) {
    WObj *o = wobj_new(W_EVENT); o->manual = manual; o->signaled = initial;
    return handle_new(H_EVENT, o);
}
void wobj_event_set(uint32_t h) { WObj *o = wobj_type(h, W_EVENT); if (o) wobj_signal(o); }
void guest_event_set(uint32_t h) { wobj_event_set(h); }

/* ---- events ---- */
static uint32_t event_create(const char *name, int manual, int initial) {
    int wrong; WObj *o = named_find(name, W_EVENT, &wrong);
    if (wrong) { g_last_error = 6; return 0; }
    if (o) { g_last_error = 183; return handle_new(H_EVENT, o); }
    o = wobj_new(W_EVENT); o->manual = manual; o->signaled = initial;
    named_add(o, name);
    g_last_error = 0;
    return handle_new(H_EVENT, o);
}
static uint32_t object_open(const char *name, int kind) {
    int wrong; WObj *o = named_find(name, kind, &wrong);
    if (!o) { g_last_error = wrong ? 6 : 2; return 0; }
    return handle_new(htype_of(kind), o);
}
S(CreateEventA) { char n[160]; gname(ARG(3), 0, n, sizeof n); RET_STD(4, event_create(n, ARG(1) != 0, ARG(2) != 0)); }
S(CreateEventW) { char n[160]; gname(ARG(3), 1, n, sizeof n); RET_STD(4, event_create(n, ARG(1) != 0, ARG(2) != 0)); }
/* CreateEventEx(sa, name, flags: 1 manual reset, 2 initially set, access) */
S(CreateEventExA) { char n[160]; gname(ARG(1), 0, n, sizeof n); RET_STD(4, event_create(n, ARG(2) & 1, (ARG(2) & 2) != 0)); }
S(CreateEventExW) { char n[160]; gname(ARG(1), 1, n, sizeof n); RET_STD(4, event_create(n, ARG(2) & 1, (ARG(2) & 2) != 0)); }
S(OpenEventA) { char n[160]; gname(ARG(2), 0, n, sizeof n); RET_STD(3, object_open(n, W_EVENT)); }
S(OpenEventW) { char n[160]; gname(ARG(2), 1, n, sizeof n); RET_STD(3, object_open(n, W_EVENT)); }
S(SetEvent) { WObj *o = wobj_type(ARG(0), W_EVENT); if (!o) { g_last_error = 6; RET_STD(1, 0); } wobj_signal(o); RET_STD(1, 1); }
S(ResetEvent) {
    WObj *o = wobj_type(ARG(0), W_EVENT); if (!o) { g_last_error = 6; RET_STD(1, 0); }
    pthread_mutex_lock(&o->m); o->signaled = 0; pthread_mutex_unlock(&o->m);
    RET_STD(1, 1);
}
S(PulseEvent) {
    WObj *o = wobj_type(ARG(0), W_EVENT); if (!o) { g_last_error = 6; RET_STD(1, 0); }
    wobj_signal(o); sched_yield();
    pthread_mutex_lock(&o->m); o->signaled = 0; pthread_mutex_unlock(&o->m);
    RET_STD(1, 1);
}

/* ---- mutexes ---- */
static uint32_t mutex_create(Cpu *c, const char *name, int own) {
    int wrong; WObj *o = named_find(name, W_MUTEX, &wrong);
    if (wrong) { g_last_error = 6; return 0; }
    if (o) { g_last_error = 183; return handle_new(H_MUTEX, o); }
    o = wobj_new(W_MUTEX);
    if (own) { o->owner = win_tid(c); o->rec = 1; }
    named_add(o, name);
    g_last_error = 0;
    return handle_new(H_MUTEX, o);
}
S(CreateMutexA) { char n[160]; gname(ARG(2), 0, n, sizeof n); RET_STD(3, mutex_create(c, n, ARG(1) != 0)); }
S(CreateMutexW) { char n[160]; gname(ARG(2), 1, n, sizeof n); RET_STD(3, mutex_create(c, n, ARG(1) != 0)); }
S(CreateMutexExA) { char n[160]; gname(ARG(1), 0, n, sizeof n); RET_STD(4, mutex_create(c, n, ARG(2) & 1)); }
S(CreateMutexExW) { char n[160]; gname(ARG(1), 1, n, sizeof n); RET_STD(4, mutex_create(c, n, ARG(2) & 1)); }
S(OpenMutexA) { char n[160]; gname(ARG(2), 0, n, sizeof n); RET_STD(3, object_open(n, W_MUTEX)); }
S(OpenMutexW) { char n[160]; gname(ARG(2), 1, n, sizeof n); RET_STD(3, object_open(n, W_MUTEX)); }
S(ReleaseMutex) {
    WObj *o = wobj_type(ARG(0), W_MUTEX); if (!o) { g_last_error = 6; RET_STD(1, 0); }
    uint32_t tid = win_tid(c);
    pthread_mutex_lock(&o->m);
    if (o->owner != tid) { pthread_mutex_unlock(&o->m); g_last_error = 288; RET_STD(1, 0); }
    if (--o->rec == 0) { o->owner = 0; pthread_cond_broadcast(&o->cv); }
    pthread_mutex_unlock(&o->m);
    any_notify(o);
    RET_STD(1, 1);
}

/* ---- semaphores ---- */
static uint32_t sem_create(const char *name, int init, int max) {
    if (max <= 0 || init < 0 || init > max) { g_last_error = 87; return 0; }
    int wrong; WObj *o = named_find(name, W_SEM, &wrong);
    if (wrong) { g_last_error = 6; return 0; }
    if (o) { g_last_error = 183; return handle_new(H_SEM, o); }
    o = wobj_new(W_SEM); o->count = init; o->max = max;
    named_add(o, name);
    g_last_error = 0;
    return handle_new(H_SEM, o);
}
S(CreateSemaphoreA) { char n[160]; gname(ARG(3), 0, n, sizeof n); RET_STD(4, sem_create(n, (int)ARG(1), (int)ARG(2))); }
S(CreateSemaphoreW) { char n[160]; gname(ARG(3), 1, n, sizeof n); RET_STD(4, sem_create(n, (int)ARG(1), (int)ARG(2))); }
S(CreateSemaphoreExA) { char n[160]; gname(ARG(3), 0, n, sizeof n); RET_STD(6, sem_create(n, (int)ARG(1), (int)ARG(2))); }
S(CreateSemaphoreExW) { char n[160]; gname(ARG(3), 1, n, sizeof n); RET_STD(6, sem_create(n, (int)ARG(1), (int)ARG(2))); }
S(OpenSemaphoreA) { char n[160]; gname(ARG(2), 0, n, sizeof n); RET_STD(3, object_open(n, W_SEM)); }
S(OpenSemaphoreW) { char n[160]; gname(ARG(2), 1, n, sizeof n); RET_STD(3, object_open(n, W_SEM)); }
S(ReleaseSemaphore) {
    WObj *o = wobj_type(ARG(0), W_SEM); if (!o) { g_last_error = 6; RET_STD(3, 0); }
    int n = (int)ARG(1);
    pthread_mutex_lock(&o->m);
    if (n <= 0 || o->count + n > o->max) { pthread_mutex_unlock(&o->m); g_last_error = 298; RET_STD(3, 0); }
    if (ARG(2)) M4(ARG(2)) = (uint32_t)o->count;
    o->count += n; pthread_cond_broadcast(&o->cv);
    pthread_mutex_unlock(&o->m);
    any_notify(o);
    RET_STD(3, 1);
}

/* ---- waitable timers: one host thread per timer signals it at the due time, then every period ---- */
struct WTimer {
    WObj *o;
    pthread_mutex_t m; pthread_cond_t cv;
    uint64_t due;                       /* host_time_ns, 0 = not set */
    uint32_t period_ms;
    int started;
};
static void *timer_thread(void *p) {
    WTimer *t = p;
    pthread_mutex_lock(&t->m);
    for (;;) {
        if (!t->due) { pthread_cond_wait(&t->cv, &t->m); continue; }
        uint64_t due = t->due;
        if (cond_wait_until(&t->cv, &t->m, due) != ETIMEDOUT || t->due != due) continue;
        t->due = t->period_ms ? due + (uint64_t)t->period_ms * 1000000ull : 0;
        pthread_mutex_unlock(&t->m);
        wobj_signal(t->o);
        pthread_mutex_lock(&t->m);
    }
    return 0;
}
static uint32_t wtimer_create(const char *name, int manual) {
    int wrong; WObj *o = named_find(name, W_EVENT, &wrong);
    if (o && o->timer) { g_last_error = 183; return handle_new(H_EVENT, o); }
    if (o) win_obj_unref(o);
    if (wrong) { g_last_error = 6; return 0; }
    o = wobj_new(W_EVENT); o->manual = manual;
    WTimer *t = calloc(1, sizeof *t); t->o = o;
    pthread_mutex_init(&t->m, 0); pthread_cond_init(&t->cv, 0);
    o->timer = t;
    named_add(o, name);
    g_last_error = 0;
    return handle_new(H_EVENT, o);
}
S(CreateWaitableTimerA) { char n[160]; gname(ARG(2), 0, n, sizeof n); RET_STD(3, wtimer_create(n, ARG(1) != 0)); }
S(CreateWaitableTimerW) { char n[160]; gname(ARG(2), 1, n, sizeof n); RET_STD(3, wtimer_create(n, ARG(1) != 0)); }
/* (sa, name, flags: 1 manual reset, 2 high resolution, access) */
S(CreateWaitableTimerExW) { char n[160]; gname(ARG(1), 1, n, sizeof n); RET_STD(4, wtimer_create(n, ARG(2) & 1)); }
S(CreateWaitableTimerExA) { char n[160]; gname(ARG(1), 0, n, sizeof n); RET_STD(4, wtimer_create(n, ARG(2) & 1)); }
/* due: negative = relative in 100 ns units, positive = absolute FILETIME */
static uint64_t due_from_filetime(int64_t due) {
    if (due < 0) return host_time_ns() + (uint64_t)(-due) * 100ull;
    uint64_t now_ft = (host_wall_ms() + 11644473600000ull) * 10000ull;
    return host_time_ns() + ((uint64_t)due > now_ft ? ((uint64_t)due - now_ft) * 100ull : 0);
}
static int timer_set(uint32_t h, int64_t due, uint32_t period, uint32_t routine) {
    WObj *o = wobj_type(h, W_EVENT);
    if (!o || !o->timer) { g_last_error = 6; return 0; }
    if (routine) { static int said; if (!said++) host_log("SetWaitableTimer: completion routine %08x ignored (no APCs)", routine); }
    WTimer *t = o->timer;
    pthread_mutex_lock(&o->m); o->signaled = 0; pthread_mutex_unlock(&o->m);
    pthread_mutex_lock(&t->m);
    t->due = due_from_filetime(due); if (!t->due) t->due = 1;
    t->period_ms = period;
    if (!t->started) { pthread_t th; t->started = 1; pthread_create(&th, 0, timer_thread, t); pthread_detach(th); }
    pthread_cond_broadcast(&t->cv);
    pthread_mutex_unlock(&t->m);
    g_last_error = 0;
    return 1;
}
S(SetWaitableTimer) { RET_STD(6, timer_set(ARG(0), (int64_t)M8(ARG(1)), ARG(2), ARG(3))); }
S(SetWaitableTimerEx) { RET_STD(7, timer_set(ARG(0), (int64_t)M8(ARG(1)), ARG(2), ARG(3))); }
S(CancelWaitableTimer) {
    WObj *o = wobj_type(ARG(0), W_EVENT);
    if (!o || !o->timer) { g_last_error = 6; RET_STD(1, 0); }
    pthread_mutex_lock(&o->timer->m); o->timer->due = 0; pthread_cond_broadcast(&o->timer->cv); pthread_mutex_unlock(&o->timer->m);
    RET_STD(1, 1);
}

/* ---- waits ---- */
S(WaitForSingleObject) { uint32_t h = ARG(0); RET_STD(2, wait_handles(c, 1, &h, 0, ARG(1))); }
S(WaitForSingleObjectEx) { uint32_t h = ARG(0); RET_STD(3, wait_handles(c, 1, &h, 0, ARG(1))); }
S(WaitForMultipleObjects) {
    uint32_t n = ARG(0), h[64]; if (n > 64) { g_last_error = 87; RET_STD(4, INVALID); }
    for (uint32_t i = 0; i < n; i++) h[i] = M4(ARG(1) + 4 * i);
    RET_STD(4, wait_handles(c, n, h, ARG(2) != 0, ARG(3)));
}
S(WaitForMultipleObjectsEx) {
    uint32_t n = ARG(0), h[64]; if (n > 64) { g_last_error = 87; RET_STD(5, INVALID); }
    for (uint32_t i = 0; i < n; i++) h[i] = M4(ARG(1) + 4 * i);
    RET_STD(5, wait_handles(c, n, h, ARG(2) != 0, ARG(3)));
}
S(SignalObjectAndWait) {
    WObj *o = wobj_of(c, ARG(0)); if (!o) { g_last_error = 6; RET_STD(4, INVALID); }
    if (o->kind == W_EVENT) wobj_signal(o);
    else if (o->kind == W_SEM) { pthread_mutex_lock(&o->m); if (o->count < o->max) o->count++; pthread_cond_broadcast(&o->cv); pthread_mutex_unlock(&o->m); any_notify(o); }
    else if (o->kind == W_MUTEX) { pthread_mutex_lock(&o->m); if (o->owner == win_tid(c) && --o->rec == 0) { o->owner = 0; pthread_cond_broadcast(&o->cv); } pthread_mutex_unlock(&o->m); any_notify(o); }
    uint32_t h = ARG(1);
    RET_STD(4, wait_handles(c, 1, &h, 0, ARG(2)));
}
static void sleep_ms(uint32_t ms) {
    if (!ms) { sched_yield(); return; }
    if (ms == W_INFINITE) for (;;) { struct timespec t = { 3600, 0 }; nanosleep(&t, 0); }
    struct timespec t = { ms / 1000, (long)(ms % 1000) * 1000000L };
    while (nanosleep(&t, &t) && errno == EINTR) ;
}
/* test, L4D2_WAITLOG=1: the main thread's Sleep calls (who, how long) and file opens (which), every 5 s in the log */
int g_waitlog = -1;
void waitlog_sleep(Cpu *c, uint32_t ms, uint32_t ra) {
    if (g_waitlog < 0) g_waitlog = getenv("L4D2_WAITLOG") != NULL;
    if (!g_waitlog || c->tid != 1) return;
    static struct { uint32_t ra, ms, n; } w[32]; static unsigned nw; static uint64_t t0; unsigned i;
    for (i = 0; i < nw && w[i].ra != ra; i++) ;
    if (i == nw && nw < 32) { w[nw].ra = ra; w[nw].ms = 0; w[nw].n = 0; nw++; }
    if (i < 32) { w[i].ms += ms; w[i].n++; }
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); uint64_t now = (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    if (!t0) t0 = now;
    if (now - t0 >= 5000) { for (i = 0; i < nw; i++) if (w[i].n) { char sk[200]; int q = 0, cn = 0; sk[0] = 0; for (uint32_t z = 1; z < 400 && cn < 10; z++) { uint32_t v = M4(R4(0x10) + 4 * z); if (v >= 0x20000000u && v < 0x27000000u) { q += snprintf(sk + q, sizeof sk - q, " %08x", v); cn++; } } host_log("waitlog: Sleep from %08x: %u calls, %u ms asked in 5 s, code on stack:%s", w[i].ra, w[i].n, w[i].ms, sk); w[i].n = 0; w[i].ms = 0; } t0 = now; }
}
/* test, L4D2_SLEEP1=<us>: Sleep(1) from shaderapidx9 (its GPU-query polls, UpdateFrameSyncQuery) sleeps that many us
 * instead of a whole millisecond (which Android stretches further), so the render thread sees a finished GPU sooner */
static int sleep1_us = -1;
S(Sleep) {
    waitlog_sleep(c, ARG(0), M4(ESP));
    if (sleep1_us < 0) { const char *e = getenv("L4D2_SLEEP1"); sleep1_us = e ? atoi(e) : 0; }
    uint32_t ra = M4(ESP);
    if (sleep1_us > 0 && ARG(0) == 1 && ra >= 0x22a00000u && ra < 0x22c00000u) { struct timespec t = { 0, sleep1_us * 1000L }; nanosleep(&t, 0); RET_STD(1, 0); }
    sleep_ms(ARG(0)); RET_STD(1, 0);
}
S(SleepEx) { sleep_ms(ARG(0)); RET_STD(2, 0); }
S(SwitchToThread) { sched_yield(); RET_STD(0, 1); }

/* ================= critical sections =================
 * RTL_CRITICAL_SECTION (24 bytes): DebugInfo (here: index of the host mutex), LockCount,
 * RecursionCount, OwningThread, LockSemaphore, SpinCount. The fields are kept like Windows. */
#define MAXCS 65536
static pthread_mutex_t *cs_tab[MAXCS];
static pthread_mutex_t cs_tab_mx = PTHREAD_MUTEX_INITIALIZER;
static uint32_t cs_next = 1;
static pthread_mutex_t *cs_get(uint32_t g) {
    uint32_t i = M4(g);
    if (i >= 1 && i < MAXCS && cs_tab[i]) return cs_tab[i];
    pthread_mutex_lock(&cs_tab_mx);
    i = M4(g);
    if (!(i >= 1 && i < MAXCS && cs_tab[i])) {
        uint32_t k;
        for (k = 0; k < MAXCS - 1; k++) { i = cs_next + k; if (i >= MAXCS) i -= MAXCS - 1; if (!cs_tab[i]) break; }
        if (k == MAXCS - 1) host_fatal("too many critical sections");
        pthread_mutexattr_t at; pthread_mutexattr_init(&at); pthread_mutexattr_settype(&at, PTHREAD_MUTEX_RECURSIVE);
        pthread_mutex_t *m = malloc(sizeof *m); pthread_mutex_init(m, &at);
        __atomic_store_n(&cs_tab[i], m, __ATOMIC_RELEASE);
        cs_next = i + 1 < MAXCS ? i + 1 : 1;
        M4(g) = i;
    }
    pthread_mutex_unlock(&cs_tab_mx);
    return cs_tab[i];
}
static void cs_init(uint32_t g, uint32_t spin) {
    memset(GP(g), 0, 24); M4(g + 4) = INVALID; M4(g + 20) = spin & 0xffffff;
    cs_get(g);
}
static void cs_enter(Cpu *c, uint32_t g) {
    pthread_mutex_lock(cs_get(g));
    M4(g + 8) += 1; M4(g + 12) = win_tid(c); M4(g + 4) = 0xfffffffeu;
}
static void cs_leave(uint32_t g) {
    if (M4(g + 8) && --M4(g + 8) == 0) { M4(g + 12) = 0; M4(g + 4) = INVALID; }
    pthread_mutex_unlock(cs_get(g));
}
S(InitializeCriticalSection) { cs_init(ARG(0), 0); RET_STD(1, 0); }
S(InitializeCriticalSectionAndSpinCount) { win_image_check(c, M4(ESP)); cs_init(ARG(0), ARG(1)); RET_STD(2, 1); }
S(InitializeCriticalSectionEx) { win_image_check(c, M4(ESP)); cs_init(ARG(0), ARG(1)); RET_STD(3, 1); }
S(DeleteCriticalSection) {
    uint32_t i = M4(ARG(0));
    pthread_mutex_lock(&cs_tab_mx);
    if (i >= 1 && i < MAXCS && cs_tab[i]) { pthread_mutex_destroy(cs_tab[i]); free(cs_tab[i]); cs_tab[i] = 0; M4(ARG(0)) = 0; }
    pthread_mutex_unlock(&cs_tab_mx);
    RET_STD(1, 0);
}
S(EnterCriticalSection) { cs_enter(c, ARG(0)); RET_STD(1, 0); }
S(LeaveCriticalSection) { cs_leave(ARG(0)); RET_STD(1, 0); }
S(TryEnterCriticalSection) {
    uint32_t g = ARG(0);
    if (pthread_mutex_trylock(cs_get(g))) RET_STD(1, 0);
    M4(g + 8) += 1; M4(g + 12) = win_tid(c); M4(g + 4) = 0xfffffffeu;
    RET_STD(1, 1);
}
S(SetCriticalSectionSpinCount) { uint32_t old = M4(ARG(0) + 20); M4(ARG(0) + 20) = ARG(1); RET_STD(2, old); }

/* ================= SRW locks, condition variables, one-time init =================
 * Pointer-sized guest words; 0 is the initial state (static initialisers). Threads that must
 * wait sleep in a "parking lot" bucket chosen by the word's address. */
#define PL_N 256
static struct { pthread_mutex_t m; pthread_cond_t cv; int waiters; } pl[PL_N];
static pthread_once_t pl_once = PTHREAD_ONCE_INIT;
static void pl_init(void) { for (int i = 0; i < PL_N; i++) { pthread_mutex_init(&pl[i].m, 0); pthread_cond_init(&pl[i].cv, 0); } }
static int pl_of(uint32_t a) { pthread_once(&pl_once, pl_init); return (int)(((a >> 2) * 2654435761u) >> 24); }
#if defined(__linux__)
/* Linux/Android: a futex on the guest word itself. Only threads waiting on that address wake, and no
 * shared mutex: the bucket broadcast below woke every waiter of 1 in 256 buckets on each release, and
 * the woken threads fought the releasing thread for the bucket mutex (Quest run 21: the game's main
 * thread spent 24% of its time inside ReleaseSRWLockExclusive). The per-bucket counts only save
 * the wake syscall when nobody waits. */
#include <linux/futex.h>
#include <sys/syscall.h>
#define PLF_N 4096
static int plf_waiters[PLF_N];
static int plf_of(uint32_t a) { return (int)(((a >> 2) * 2654435761u) >> 20); }
static void pl_wake(uint32_t a) {
    __atomic_thread_fence(__ATOMIC_SEQ_CST);   /* the caller's store before the waiter check */
    if (__atomic_load_n(&plf_waiters[plf_of(a)], __ATOMIC_SEQ_CST))
        syscall(SYS_futex, (uint32_t *)GP(a), FUTEX_WAKE_PRIVATE, 0x7fffffff, NULL, NULL, 0);
}
static int pl_wait(uint32_t a, uint32_t v, uint64_t deadline) {
    int b = plf_of(a), r = 0;
    uint32_t *p = GP(a);
    __atomic_add_fetch(&plf_waiters[b], 1, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(p, __ATOMIC_SEQ_CST) == v) {
        struct timespec ts, *tp = NULL;
        if (deadline != UINT64_MAX) {
            uint64_t now = host_time_ns();
            if (now >= deadline) { r = ETIMEDOUT; break; }
            uint64_t d = deadline - now; ts.tv_sec = (time_t)(d / 1000000000ull); ts.tv_nsec = (long)(d % 1000000000ull); tp = &ts;
        }
        syscall(SYS_futex, p, FUTEX_WAIT_PRIVATE, v, tp, NULL, 0);
    }
    __atomic_sub_fetch(&plf_waiters[b], 1, __ATOMIC_SEQ_CST);
    return __atomic_load_n(p, __ATOMIC_SEQ_CST) == v ? r : 0;
}
#else
static void pl_wake(uint32_t a) {
    int b = pl_of(a);
    if (__atomic_load_n(&pl[b].waiters, __ATOMIC_SEQ_CST)) { pthread_mutex_lock(&pl[b].m); pthread_cond_broadcast(&pl[b].cv); pthread_mutex_unlock(&pl[b].m); }
}
/* sleeps while the word at a still equals v (or until the deadline): returns 0 or ETIMEDOUT */
static int pl_wait(uint32_t a, uint32_t v, uint64_t deadline) {
    int b = pl_of(a), r = 0;
    uint32_t *p = GP(a);
    pthread_mutex_lock(&pl[b].m);
    __atomic_add_fetch(&pl[b].waiters, 1, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(p, __ATOMIC_SEQ_CST) == v && r != ETIMEDOUT) r = cond_wait_until(&pl[b].cv, &pl[b].m, deadline);
    __atomic_sub_fetch(&pl[b].waiters, 1, __ATOMIC_SEQ_CST);
    pthread_mutex_unlock(&pl[b].m);
    return __atomic_load_n(p, __ATOMIC_SEQ_CST) == v ? r : 0;
}
#endif
/* SRW word: bit 0 = held exclusively, bits 1.. = 2 x shared holders */
/* who holds each SRW lock exclusively (host thread id), for the stuck-wait log */
#define SRW_OWN_N 1024
static struct { uint32_t a; uint32_t tid; } srw_own[SRW_OWN_N];
static void srw_note(uint32_t a, uint32_t tid) { uint32_t h = ((a >> 2) * 2654435761u) % SRW_OWN_N; srw_own[h].a = a; srw_own[h].tid = tid; }
static uint32_t srw_owner(uint32_t a) { uint32_t h = ((a >> 2) * 2654435761u) % SRW_OWN_N; return srw_own[h].a == a ? srw_own[h].tid : 0; }
static void srw_excl(uint32_t a) {
    uint32_t *p = GP(a);
    uint64_t t0 = 0; int logged = 0;
    for (;;) {
        uint32_t v = 0;
        if (__atomic_compare_exchange_n(p, &v, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) { srw_note(a, (uint32_t)(uintptr_t)pthread_self()); return; }
        if (!t0) t0 = host_time_ns();
        pl_wait(a, v, deadline_of(5000));
        if (!logged && host_time_ns() - t0 > 5000000000ull) {
            logged = 1;
            host_log("srw: thread %lu waits >5 s for lock %08x (word %08x, last exclusive owner thread %u)",
                     (unsigned long)(uintptr_t)pthread_self(), a, __atomic_load_n(p, __ATOMIC_RELAXED), srw_owner(a));
        }
    }
}
static void srw_shared(uint32_t a) {
    uint32_t *p = GP(a);
    for (;;) {
        uint32_t v = __atomic_load_n(p, __ATOMIC_RELAXED);
        if (!(v & 1)) { if (__atomic_compare_exchange_n(p, &v, v + 2, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return; continue; }
        pl_wait(a, v, UINT64_MAX);
    }
}
static void srw_release_excl(uint32_t a) { __atomic_store_n((uint32_t *)GP(a), 0, __ATOMIC_RELEASE); pl_wake(a); }
static void srw_release_shared(uint32_t a) { __atomic_sub_fetch((uint32_t *)GP(a), 2, __ATOMIC_RELEASE); pl_wake(a); }
S(InitializeSRWLock) { M4(ARG(0)) = 0; RET_STD(1, 0); }
S(AcquireSRWLockExclusive) { srw_excl(ARG(0)); RET_STD(1, 0); }
S(AcquireSRWLockShared) { srw_shared(ARG(0)); RET_STD(1, 0); }
S(ReleaseSRWLockExclusive) { srw_release_excl(ARG(0)); RET_STD(1, 0); }
S(ReleaseSRWLockShared) { srw_release_shared(ARG(0)); RET_STD(1, 0); }
S(TryAcquireSRWLockExclusive) { uint32_t v = 0; RET_STD(1, __atomic_compare_exchange_n((uint32_t *)GP(ARG(0)), &v, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED) ? 1 : 0); }
S(TryAcquireSRWLockShared) {
    uint32_t *p = GP(ARG(0));
    for (;;) {
        uint32_t v = __atomic_load_n(p, __ATOMIC_RELAXED);
        if (v & 1) RET_STD(1, 0);
        if (__atomic_compare_exchange_n(p, &v, v + 2, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) RET_STD(1, 1);
    }
}
/* condition variable word: a wake counter */
static uint32_t cv_begin(uint32_t cv) { return __atomic_load_n((uint32_t *)GP(cv), __ATOMIC_SEQ_CST); }
static int cv_sleep(uint32_t cv, uint32_t seq, uint32_t ms) {
    if (ms == 0) return ETIMEDOUT;
    return pl_wait(cv, seq, deadline_of(ms));
}
static void cv_wake(uint32_t cv) { __atomic_add_fetch((uint32_t *)GP(cv), 1, __ATOMIC_SEQ_CST); pl_wake(cv); }
S(InitializeConditionVariable) { M4(ARG(0)) = 0; RET_STD(1, 0); }
S(WakeConditionVariable) { cv_wake(ARG(0)); RET_STD(1, 0); }
S(WakeAllConditionVariable) { cv_wake(ARG(0)); RET_STD(1, 0); }
/* (cv, srw, ms, flags: 1 = CONDITION_VARIABLE_LOCKMODE_SHARED) */
S(SleepConditionVariableSRW) {
    uint32_t cv = ARG(0), lk = ARG(1), ms = ARG(2), shared = ARG(3) & 1;
    uint32_t seq = cv_begin(cv);
    if (shared) srw_release_shared(lk); else srw_release_excl(lk);
    int r;
    if (ms == 0xffffffffu) {
        /* infinite: sleep in 5 s slices so a stuck wait is logged once */
        uint64_t t0 = host_time_ns(); int logged = 0;
        while ((r = pl_wait(cv, seq, deadline_of(5000))) == ETIMEDOUT) {
            if (!logged && host_time_ns() - t0 > 30000000000ull) {
                logged = 1;
                host_log("cv: thread %lu waits >30 s on cv %08x (word %08x, seq %08x) lock %08x (word %08x) from %08x",
                         (unsigned long)(uintptr_t)pthread_self(), cv, M4(cv), seq, lk, M4(lk), M4(ESP));
            }
        }
    } else r = cv_sleep(cv, seq, ms);
    if (shared) srw_shared(lk); else srw_excl(lk);
    if (r == ETIMEDOUT) { g_last_error = 1460; RET_STD(4, 0); }
    RET_STD(4, 1);
}
S(SleepConditionVariableCS) {
    uint32_t cv = ARG(0), cs = ARG(1), ms = ARG(2);
    uint32_t seq = cv_begin(cv);
    uint32_t rec = M4(cs + 8);
    for (uint32_t i = 0; i < rec; i++) cs_leave(cs);
    int r = cv_sleep(cv, seq, ms);
    for (uint32_t i = 0; i < rec; i++) cs_enter(c, cs);
    if (r == ETIMEDOUT) { g_last_error = 1460; RET_STD(3, 0); }
    RET_STD(3, 1);
}
/* INIT_ONCE word: 0 not started, 1 running, (context & ~3) | 2 done */
S(InitOnceInitialize) { M4(ARG(0)) = 0; RET_STD(1, 0); }
/* InitOnceBeginInitialize(once, flags: 1 check only, 2 async, pending*, context*) */
S(InitOnceBeginInitialize) {
    uint32_t a = ARG(0), flags = ARG(1); uint32_t *p = GP(a);
    for (;;) {
        uint32_t v = __atomic_load_n(p, __ATOMIC_ACQUIRE);
        if ((v & 3) == 2) { if (ARG(2)) M4(ARG(2)) = 0; if (ARG(3)) M4(ARG(3)) = v & ~3u; RET_STD(4, 1); }
        if (flags & 1) { g_last_error = 1006; RET_STD(4, 0); }
        if (v == 0) {
            uint32_t z = 0;
            if (__atomic_compare_exchange_n(p, &z, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) { if (ARG(2)) M4(ARG(2)) = 1; RET_STD(4, 1); }
            continue;
        }
        pl_wait(a, v, UINT64_MAX);
    }
}
/* InitOnceComplete(once, flags: 4 = init failed, context) */
S(InitOnceComplete) {
    uint32_t a = ARG(0);
    __atomic_store_n((uint32_t *)GP(a), (ARG(1) & 4) ? 0 : ((ARG(2) & ~3u) | 2), __ATOMIC_RELEASE);
    pl_wake(a);
    RET_STD(3, 1);
}
/* InitOnceExecuteOnce(once, fn(once, param, context*) -> BOOL, param, context*) */
S(InitOnceExecuteOnce) {
    uint32_t a = ARG(0), fn = ARG(1), param = ARG(2), ctx = ARG(3); uint32_t *p = GP(a);
    for (;;) {
        uint32_t v = __atomic_load_n(p, __ATOMIC_ACQUIRE);
        if ((v & 3) == 2) { if (ctx) M4(ctx) = v & ~3u; RET_STD(4, 1); }
        if (v == 0) {
            uint32_t z = 0;
            if (!__atomic_compare_exchange_n(p, &z, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) continue;
            uint32_t ok = guest_call(c, fn, 3, a, param, ctx);
            uint32_t val = ok ? (((ctx ? M4(ctx) : 0) & ~3u) | 2) : 0;
            __atomic_store_n(p, val, __ATOMIC_RELEASE);
            pl_wake(a);
            RET_STD(4, ok ? 1 : 0);
        }
        pl_wait(a, v, UINT64_MAX);
    }
}

/* ================= interlocked, SList =================
 * The translated code runs LOCK-prefixed instructions as host atomics (pc2c --lean, cpu.h
 * rt_at_*); these use the same ones, so a guest `lock xadd` and an InterlockedExchangeAdd on one
 * word never interleave. The SLists are only touched here and keep the lock. */
S(InterlockedExchange) { uint32_t a = ARG(0); uint32_t o = rt_at_xchg4(MEM(a), ARG(1)); RET_STD(2, o); }
S(InterlockedExchangeAdd) { uint32_t a = ARG(0); uint32_t o = rt_at_xadd4(MEM(a), ARG(1)); RET_STD(2, o); }
S(InterlockedIncrement) { uint32_t a = ARG(0); uint32_t n = rt_at_xadd4(MEM(a), 1) + 1; RET_STD(1, n); }
S(InterlockedDecrement) { uint32_t a = ARG(0); uint32_t n = rt_at_xadd4(MEM(a), 0xffffffffu) - 1; RET_STD(1, n); }
S(InterlockedCompareExchange) { uint32_t a = ARG(0); uint32_t o = rt_at_cas4(MEM(a), ARG(2), ARG(1)); RET_STD(3, o); }
/* (dest, exchange lo, hi, comparand lo, hi) -> EDX:EAX */
S(InterlockedCompareExchange64) {
    uint32_t a = ARG(0); uint64_t x = ARG(1) | (uint64_t)ARG(2) << 32, cmp = ARG(3) | (uint64_t)ARG(4) << 32;
    uint64_t o = rt_at_cas8(MEM(a), cmp, x);
    RET_STD64(5, o);
}
/* SLIST_HEADER (x86, 8 bytes): Next, Depth (16), Sequence (16) */
S(InitializeSListHead) { win_image_check(c, M4(ESP)); M8(ARG(0)) = 0; RET_STD(1, 0); }
S(InterlockedPushEntrySList) {
    uint32_t h = ARG(0), e = ARG(1);
    rt_lock(); uint32_t old = M4(h); M4(e) = old; M4(h) = e; M2(h + 4)++; M2(h + 6)++; rt_unlock();
    RET_STD(2, old);
}
S(InterlockedPopEntrySList) {
    uint32_t h = ARG(0);
    rt_lock(); uint32_t e = M4(h); if (e) { M4(h) = M4(e); M2(h + 4)--; M2(h + 6)++; } rt_unlock();
    RET_STD(1, e);
}
S(InterlockedFlushSList) { uint32_t h = ARG(0); rt_lock(); uint32_t e = M4(h); M4(h) = 0; M2(h + 4) = 0; rt_unlock(); RET_STD(1, e); }
S(QueryDepthSList) { RET_STD(1, M2(ARG(0) + 4)); }
/* (head, first, last, count): fastcall-free x86 export InterlockedPushListSListEx */
S(InterlockedPushListSListEx) {
    uint32_t h = ARG(0), first = ARG(1), last = ARG(2), n = ARG(3);
    rt_lock(); uint32_t old = M4(h); M4(last) = old; M4(h) = first; M2(h + 4) += (uint16_t)n; M2(h + 6)++; rt_unlock();
    RET_STD(4, old);
}

/* ================= threads ================= */
static void thread_finish(Cpu *c, uint32_t code) {
    win_thread_detach(c);
    WObj *o = thread_obj(c);
    pthread_mutex_lock(&o->m); o->exit_code = code; o->signaled = 1; pthread_cond_broadcast(&o->cv); pthread_mutex_unlock(&o->m);
    any_notify(o);
    thread_obj_remove(o);
    win_thread(c)->obj = 0;
    win_cpu_free(c);
    win_obj_unref(o);                                   /* the running thread's reference */
}
static void *thread_main(void *p) {
    WObj *o = p;
    Cpu *c = o->cpu;
    win_thread_bind(c);
#ifdef __ANDROID__
    { void vrb_thread_other(void); vrb_thread_other(); }   /* L4D2_PRIME=1: off the main thread's core */
#endif
    pthread_mutex_lock(&o->m);
    while (o->suspend > 0) pthread_cond_wait(&o->cv, &o->m);
    pthread_mutex_unlock(&o->m);
    win_thread_attach(c);
    uint32_t args[1] = { o->arg };
    cpu_call(c, o->start, 1, args);
    uint32_t code = EAX;
    static int said; if (said++ < 50) host_log("thread %x (start %08x) ended, exit code %u", o->tid, o->start, code);
    thread_finish(c, code);
    return 0;
}
static uint32_t thread_create(Cpu *pc, uint32_t stack, uint32_t start, uint32_t arg, uint32_t flags, uint32_t tid_out) {
    WObj *o = wobj_new(W_THREAD);
    if (stack < 0x100000) stack = 0x100000;
    Cpu *c = cpu_new((stack + 0xffffu) & ~0xffffu);
    WinThread *t = win_thread(c);
    o->cpu = c; o->start = start; o->arg = arg; o->suspend = (flags & 4) ? 1 : 0; o->tid = t->tid;
    t->obj = o;
    o->hdr.refs = 2;                                   /* the handle + the running thread */
    thread_obj_add(o);
    if (tid_out) M4(tid_out) = o->tid;
    uint32_t h = handle_new(H_THREAD, o);
    pthread_t th;
    pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, 16u << 20);   /* host stack for nested C calls */
    if (pthread_create(&th, &at, thread_main, o)) host_fatal("cannot create thread");
    pthread_attr_destroy(&at);
    pthread_detach(th);
    static int said; if (said++ < 100) host_log("thread %x created: start %08x arg %08x flags %x (by %x)", o->tid, start, arg, flags, pc ? win_tid(pc) : 0);
    return h;
}
S(CreateThread) { RET_STD(6, thread_create(c, ARG(1), ARG(2), ARG(3), ARG(4), ARG(5))); }
/* MSVCR _beginthreadex / _endthreadex (shims_crt.c binds these names) */
void shim_beginthreadex(Cpu *c) { RET_CDECL(thread_create(c, ARG(1), ARG(2), ARG(3), ARG(4), ARG(5))); }
static void thread_exit_now(Cpu *c, uint32_t code) {
    thread_finish(c, code);
    pthread_exit(0);
}
void shim_endthreadex(Cpu *c) { thread_exit_now(c, ARG(0)); }
S(ExitThread) { thread_exit_now(c, ARG(0)); }
S(FreeLibraryAndExitThread) { mod_free_library(ARG(0)); thread_exit_now(c, ARG(1)); }
S(TerminateThread) {
    WObj *o = wobj_of(c, ARG(0)); if (!o || o->kind != W_THREAD) { g_last_error = 6; RET_STD(2, 0); }
    if (o->cpu == c) thread_exit_now(c, ARG(1));
    host_log("TerminateThread(%x) not possible here: the thread keeps running", o->tid);
    RET_STD(2, 1);
}
S(GetExitCodeThread) {
    WObj *o = wobj_of(c, ARG(0)); if (!o || (o->kind != W_THREAD && o->kind != W_PROCESS)) { g_last_error = 6; RET_STD(2, 0); }
    M4(ARG(1)) = o->signaled ? o->exit_code : 259;
    RET_STD(2, 1);
}
S(ResumeThread) {
    WObj *o = wobj_of(c, ARG(0)); if (!o || o->kind != W_THREAD) { g_last_error = 6; RET_STD(1, INVALID); }
    pthread_mutex_lock(&o->m); int was = o->suspend; if (o->suspend > 0) o->suspend--; pthread_cond_broadcast(&o->cv); pthread_mutex_unlock(&o->m);
    RET_STD(1, (uint32_t)was);
}
/* a running thread cannot be stopped here; the count is kept so Resume answers match */
S(SuspendThread) {
    WObj *o = wobj_of(c, ARG(0)); if (!o || o->kind != W_THREAD) { g_last_error = 6; RET_STD(1, INVALID); }
    static int said; if (said++ < 5) host_log("SuspendThread(%x): counted, the thread keeps running", o->tid);
    pthread_mutex_lock(&o->m); int was = o->suspend++; pthread_mutex_unlock(&o->m);
    RET_STD(1, (uint32_t)was);
}
S(SetThreadPriority) { WObj *o = wobj_of(c, ARG(0)); if (!o) { g_last_error = 6; RET_STD(2, 0); } o->priority = (int)ARG(1); RET_STD(2, 1); }
S(GetThreadPriority) { WObj *o = wobj_of(c, ARG(0)); if (!o) { g_last_error = 6; RET_STD(1, 0x7fffffff); } RET_STD(1, (uint32_t)o->priority); }
S(SetThreadPriorityBoost) { RET_STD(2, 1); }
S(GetThreadPriorityBoost) { if (ARG(1)) M4(ARG(1)) = 0; RET_STD(2, 1); }
S(SetThreadAffinityMask) { RET_STD(2, 0xf); }
S(SetThreadIdealProcessor) { RET_STD(2, 0); }
S(SetThreadIdealProcessorEx) { if (ARG(2)) { M2(ARG(2)) = 0; M1(ARG(2) + 2) = 0; } RET_STD(3, 1); }
S(SetThreadStackGuarantee) { if (ARG(0)) M4(ARG(0)) = 0; RET_STD(1, 1); }
S(GetCurrentThread) { RET_STD(0, W_CUR_THREAD); }
S(GetCurrentThreadId) { win_image_check(c, M4(ESP)); RET_STD(0, M4(R4(0x110) + 0x24)); }
S(GetThreadId) { WObj *o = wobj_of(c, ARG(0)); if (!o || o->kind != W_THREAD) { g_last_error = 6; RET_STD(1, 0); } RET_STD(1, o->tid); }
S(GetProcessIdOfThread) { RET_STD(1, W_PID); }
S(OpenThread) {
    uint32_t tid = ARG(2); WObj *f = 0;
    pthread_mutex_lock(&threads_mx);
    for (int i = 0; i < MAXTHREADS; i++) if (thread_objs[i] && thread_objs[i]->tid == tid) { f = thread_objs[i]; win_obj_ref(f); break; }
    pthread_mutex_unlock(&threads_mx);
    if (!f && tid == win_tid(c)) { f = thread_obj(c); win_obj_ref(f); }
    if (!f) { g_last_error = 87; RET_STD(3, 0); }
    RET_STD(3, handle_new(H_THREAD, f));
}
/* CONTEXT (i386): only plausible values; other threads cannot be inspected or moved */
S(GetThreadContext) {
    uint32_t ctx = ARG(1), flags = M4(ctx);
    memset(GP(ctx + 4), 0, 0x2cc - 4);
    M4(ctx) = flags;
    M4(ctx + 0xbc) = 0x23; M4(ctx + 0xc8) = 0x2b; M4(ctx + 0x8c) = 0x2b; M4(ctx + 0x90) = 0x53; M4(ctx + 0x94) = 0x2b; M4(ctx + 0x98) = 0x2b;
    M4(ctx + 0xc0) = 0x202;
    WObj *o = wobj_of(c, ARG(0));
    if (o && o->cpu == c) { M4(ctx + 0xb8) = M4(ESP); M4(ctx + 0xc4) = ESP + 12; M4(ctx + 0xb4) = R4(0x14); }
    RET_STD(2, 1);
}
S(SetThreadContext) { static int said; if (said++ < 5) host_log("SetThreadContext ignored"); RET_STD(2, 1); }
static void thread_named(const char *n) {
    host_log("thread named \"%s\"", n);
#ifdef __ANDROID__
    /* DXVK names its threads from inside them: its command stream and submit threads go to the fast cores */
    if (!strcmp(n, "dxvk-cs") || !strcmp(n, "dxvk-submit")) { void vrb_thread_hint(int renderer); vrb_thread_hint(1); }
#endif
}
S(SetThreadDescription) { char n[128]; gw_to_utf8(GP(ARG(1)), n, sizeof n); thread_named(n); RET_STD(2, 0); }
S(GetThreadDescription) { uint32_t p = g_malloc(2); M2(p) = 0; M4(ARG(1)) = p; RET_STD(2, 0); }
S(GetThreadTimes) {
    uint64_t now = (host_wall_ms() + 11644473600000ull) * 10000ull;
    M8(ARG(1)) = now - host_time_ns() / 100; M8(ARG(2)) = 0;
    uint64_t user = 0;
#ifdef CLOCK_THREAD_CPUTIME_ID
    WObj *o = wobj_of(c, ARG(0));
    if (o && o->cpu == c) { struct timespec t; if (!clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t)) user = (uint64_t)t.tv_sec * 10000000ull + (uint64_t)t.tv_nsec / 100; }
#endif
    M8(ARG(3)) = 0; M8(ARG(4)) = user;
    RET_STD(5, 1);
}

/* ---- TLS: slots 0..63 in the TEB (TlsSlots), 64..1087 in the thread record ---- */
#define TLS_MAX (64 + 1024)
static uint8_t tls_used[TLS_MAX];
static pthread_mutex_t tls_mx = PTHREAD_MUTEX_INITIALIZER;
S(TlsAlloc) {
    win_image_check(c, M4(ESP));
    pthread_mutex_lock(&tls_mx);
    for (uint32_t i = 0; i < TLS_MAX; i++) if (!tls_used[i]) { tls_used[i] = 1; pthread_mutex_unlock(&tls_mx); win_tls_clear_slot(i); RET_STD(0, i); }
    pthread_mutex_unlock(&tls_mx);
    g_last_error = 8; RET_STD(0, INVALID);
}
S(TlsFree) {
    uint32_t i = ARG(0);
    if (i >= TLS_MAX || !tls_used[i]) { g_last_error = 87; RET_STD(1, 0); }
    win_tls_clear_slot(i);
    tls_used[i] = 0;
    RET_STD(1, 1);
}
S(TlsGetValue) {
    uint32_t i = ARG(0);
    if (i >= TLS_MAX) { g_last_error = 87; RET_STD(1, 0); }
    g_last_error = 0;
    RET_STD(1, i < 64 ? M4(R4(0x110) + 0xE10 + 4 * i) : win_thread(c)->tls_exp[i - 64]);
}
S(TlsSetValue) {
    uint32_t i = ARG(0);
    if (i >= TLS_MAX) { g_last_error = 87; RET_STD(2, 0); }
    if (i < 64) M4(R4(0x110) + 0xE10 + 4 * i) = ARG(1); else win_thread(c)->tls_exp[i - 64] = ARG(1);
    RET_STD(2, 1);
}
/* ---- FLS (no fibers: per thread), with callbacks run when a thread ends or on FlsFree ---- */
#define FLS_MAX 256
static uint32_t fls_cb[FLS_MAX]; static uint8_t fls_used[FLS_MAX];
static void fls_clear(WinThread *t, void *arg) { t->fls[(uintptr_t)arg] = 0; }
S(FlsAlloc) {
    win_image_check(c, M4(ESP));
    pthread_mutex_lock(&tls_mx);
    for (uint32_t i = 1; i < FLS_MAX; i++)
        if (!fls_used[i]) { fls_used[i] = 1; fls_cb[i] = ARG(0); pthread_mutex_unlock(&tls_mx); win_threads_each(fls_clear, (void *)(uintptr_t)i); RET_STD(1, i); }
    pthread_mutex_unlock(&tls_mx);
    g_last_error = 8; RET_STD(1, INVALID);
}
S(FlsFree) {
    uint32_t i = ARG(0);
    if (i >= FLS_MAX || !fls_used[i]) { g_last_error = 87; RET_STD(1, 0); }
    uint32_t v = win_thread(c)->fls[i];
    if (v && fls_cb[i]) guest_call(c, fls_cb[i], 1, v);
    win_threads_each(fls_clear, (void *)(uintptr_t)i);
    fls_used[i] = 0; fls_cb[i] = 0;
    RET_STD(1, 1);
}
S(FlsGetValue) { uint32_t i = ARG(0); if (i >= FLS_MAX) { g_last_error = 87; RET_STD(1, 0); } g_last_error = 0; RET_STD(1, win_thread(c)->fls[i]); }
S(FlsSetValue) { uint32_t i = ARG(0); if (i >= FLS_MAX || !fls_used[i]) { g_last_error = 87; RET_STD(2, 0); } win_thread(c)->fls[i] = ARG(1); RET_STD(2, 1); }
void win_fls_run_callbacks(Cpu *c) {
    WinThread *t = win_thread(c);
    for (uint32_t i = 1; i < FLS_MAX; i++) {
        uint32_t v = t->fls[i];
        if (v && fls_used[i] && fls_cb[i]) { t->fls[i] = 0; guest_call(c, fls_cb[i], 1, v); }
    }
}

/* ---- toolhelp: threads of this process ---- */
typedef struct { WinObjHdr hdr; uint32_t n, pos; uint32_t tids[256]; } Snap;
static void snap_release(void *p) { free(p); }
S(CreateToolhelp32Snapshot) {
    Snap *s = calloc(1, sizeof *s); s->hdr.refs = 1; s->hdr.release = snap_release;
    if (ARG(0) & 4) s->n = (uint32_t)win_thread_tids(s->tids, 256);
    RET_STD(2, handle_new(H_MISC, s));
}
static Snap *snap_of(uint32_t h) { Handle *x = handle_get(h, H_MISC); return x && ((WinObjHdr *)x->p)->release == snap_release ? x->p : 0; }
/* THREADENTRY32: dwSize, cntUsage, th32ThreadID, th32OwnerProcessID, tpBasePri, tpDeltaPri, dwFlags */
static int snap_thread(uint32_t h, uint32_t out, int first) {
    Snap *s = snap_of(h); if (!s) { g_last_error = 6; return 0; }
    if (first) s->pos = 0;
    if (s->pos >= s->n) { g_last_error = 18; return 0; }
    M4(out + 4) = 0; M4(out + 8) = s->tids[s->pos++]; M4(out + 12) = W_PID; M4(out + 16) = 8; M4(out + 20) = 0; M4(out + 24) = 0;
    return 1;
}
S(Thread32First) { RET_STD(2, snap_thread(ARG(0), ARG(1), 1)); }
S(Thread32Next) { RET_STD(2, snap_thread(ARG(0), ARG(1), 0)); }
S(Module32First) { g_last_error = 18; RET_STD(2, 0); }
S(Module32Next) { g_last_error = 18; RET_STD(2, 0); }
S(Process32First) { g_last_error = 18; RET_STD(2, 0); }
S(Process32Next) { g_last_error = 18; RET_STD(2, 0); }

/* ================= thread pool =================
 * Four worker threads with their own guest CPUs run work items, timer and wait callbacks.
 * Pool objects are small guest blocks whose first 8 bytes hold the host record. */
enum { TP_WORK, TP_TIMER, TP_WAIT, TP_SIMPLE };
typedef struct TpObj {
    int kind; uint32_t guest, fn, ctx;
    int pending, closed;
    uint64_t due; uint32_t period;         /* timer */
    uint32_t wait_h; uint32_t wait_gen;    /* wait */
    struct TpObj *tnext;
} TpObj;
typedef struct TpTask { TpObj *o; uint32_t extra; struct TpTask *next; } TpTask;
static pthread_mutex_t tp_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t tp_cv = PTHREAD_COND_INITIALIZER, tp_done = PTHREAD_COND_INITIALIZER, tp_tcv = PTHREAD_COND_INITIALIZER;
static TpTask *tp_head, *tp_tail;
static int tp_started;
static TpObj *tp_timers;
static TpObj *tp_of(uint32_t g) { TpObj *o; memcpy(&o, GP(g), sizeof o); return o; }
static void tp_queue_locked(TpObj *o, uint32_t extra) {
    TpTask *t = calloc(1, sizeof *t); t->o = o; t->extra = extra;
    if (tp_tail) tp_tail->next = t; else tp_head = t;
    tp_tail = t; o->pending++;
    pthread_cond_signal(&tp_cv);
}
static void *tp_worker(void *p) {
    (void)p;
    Cpu *c = cpu_new(0x100000);
    win_thread_bind(c);
    win_thread_attach(c);
    uint32_t inst = g_malloc(16); memset(GP(inst), 0, 16);
    pthread_mutex_lock(&tp_mx);
    for (;;) {
        while (!tp_head) pthread_cond_wait(&tp_cv, &tp_mx);
        TpTask *t = tp_head; tp_head = t->next; if (!tp_head) tp_tail = 0;
        pthread_mutex_unlock(&tp_mx);
        TpObj *o = t->o;
        switch (o->kind) {
        case TP_SIMPLE: guest_call(c, o->fn, 2, inst, o->ctx); break;
        case TP_WAIT: guest_call(c, o->fn, 4, inst, o->ctx, o->guest, t->extra); break;
        default: guest_call(c, o->fn, 3, inst, o->ctx, o->guest); break;
        }
        free(t);
        pthread_mutex_lock(&tp_mx);
        o->pending--;
        pthread_cond_broadcast(&tp_done);
        if (o->kind == TP_SIMPLE && !o->pending) free(o);
    }
    return 0;
}
static void *tp_timer_thread(void *p) {
    (void)p;
    pthread_mutex_lock(&tp_mx);
    for (;;) {
        uint64_t next = UINT64_MAX, now = host_time_ns();
        for (TpObj *o = tp_timers; o; o = o->tnext) {
            if (!o->due || o->closed) continue;
            if (o->due <= now) { tp_queue_locked(o, 0); o->due = o->period ? now + (uint64_t)o->period * 1000000ull : 0; }
            if (o->due && o->due < next) next = o->due;
        }
        cond_wait_until(&tp_tcv, &tp_mx, next);
    }
    return 0;
}
static void tp_start(void) {
    if (tp_started) return;
    tp_started = 1;
    for (int i = 0; i < 4; i++) { pthread_t th; pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, 16u << 20); pthread_create(&th, &at, tp_worker, 0); pthread_detach(th); }
    pthread_t th; pthread_create(&th, 0, tp_timer_thread, 0); pthread_detach(th);
}
static uint32_t tp_new(int kind, uint32_t fn, uint32_t ctx) {
    TpObj *o = calloc(1, sizeof *o); o->kind = kind; o->fn = fn; o->ctx = ctx;
    o->guest = g_malloc(16); memset(GP(o->guest), 0, 16); memcpy(GP(o->guest), &o, sizeof o);
    pthread_mutex_lock(&tp_mx); tp_start(); pthread_mutex_unlock(&tp_mx);
    return o->guest;
}
static void tp_wait_idle(TpObj *o, int cancel) {
    pthread_mutex_lock(&tp_mx);
    if (cancel) {
        for (TpTask **pp = &tp_head; *pp; ) {
            if ((*pp)->o == o) { TpTask *t = *pp; *pp = t->next; free(t); o->pending--; } else pp = &(*pp)->next;
        }
        tp_tail = 0; for (TpTask *t = tp_head; t; t = t->next) tp_tail = t;
    }
    while (o->pending) pthread_cond_wait(&tp_done, &tp_mx);
    pthread_mutex_unlock(&tp_mx);
}
S(CreateThreadpoolWork) { RET_STD(3, tp_new(TP_WORK, ARG(0), ARG(1))); }
S(SubmitThreadpoolWork) { TpObj *o = tp_of(ARG(0)); pthread_mutex_lock(&tp_mx); tp_queue_locked(o, 0); pthread_mutex_unlock(&tp_mx); RET_STD(1, 0); }
S(WaitForThreadpoolWorkCallbacks) { tp_wait_idle(tp_of(ARG(0)), ARG(1) != 0); RET_STD(2, 0); }
S(CloseThreadpoolWork) { TpObj *o = tp_of(ARG(0)); o->closed = 1; RET_STD(1, 0); }
S(TrySubmitThreadpoolCallback) {
    TpObj *o = calloc(1, sizeof *o); o->kind = TP_SIMPLE; o->fn = ARG(0); o->ctx = ARG(1);
    pthread_mutex_lock(&tp_mx); tp_start(); tp_queue_locked(o, 0); pthread_mutex_unlock(&tp_mx);
    RET_STD(3, 1);
}
S(CreateThreadpoolTimer) {
    uint32_t g = tp_new(TP_TIMER, ARG(0), ARG(1));
    TpObj *o = tp_of(g);
    pthread_mutex_lock(&tp_mx); o->tnext = tp_timers; tp_timers = o; pthread_mutex_unlock(&tp_mx);
    RET_STD(3, g);
}
/* SetThreadpoolTimer(timer, FILETIME *due (0 = cancel), period ms, window ms) */
S(SetThreadpoolTimer) {
    TpObj *o = tp_of(ARG(0));
    pthread_mutex_lock(&tp_mx);
    if (!ARG(1)) o->due = 0;
    else { int64_t d = (int64_t)M8(ARG(1)); o->due = d == 0 ? host_time_ns() : due_from_filetime(d); if (!o->due) o->due = 1; }
    o->period = ARG(2);
    pthread_cond_broadcast(&tp_tcv);
    pthread_mutex_unlock(&tp_mx);
    RET_STD(4, 0);
}
S(IsThreadpoolTimerSet) { TpObj *o = tp_of(ARG(0)); RET_STD(1, o->due != 0); }
S(WaitForThreadpoolTimerCallbacks) { TpObj *o = tp_of(ARG(0)); if (ARG(1)) { pthread_mutex_lock(&tp_mx); o->due = 0; pthread_mutex_unlock(&tp_mx); } tp_wait_idle(o, ARG(1) != 0); RET_STD(2, 0); }
S(CloseThreadpoolTimer) { TpObj *o = tp_of(ARG(0)); pthread_mutex_lock(&tp_mx); o->due = 0; o->closed = 1; pthread_mutex_unlock(&tp_mx); RET_STD(1, 0); }
S(CreateThreadpoolWait) { RET_STD(3, tp_new(TP_WAIT, ARG(0), ARG(1))); }
typedef struct { TpObj *o; uint32_t h, gen; uint32_t ms; } TpWaitArg;
static void *tp_wait_thread(void *p) {
    TpWaitArg *a = p;
    uint32_t r = wait_handles(0, 1, &a->h, 0, a->ms);
    pthread_mutex_lock(&tp_mx);
    if (a->o->wait_gen == a->gen && !a->o->closed) { a->o->wait_h = 0; tp_queue_locked(a->o, r == 0 ? 0 : WAIT_TIMEOUT_); }
    pthread_mutex_unlock(&tp_mx);
    free(a);
    return 0;
}
/* SetThreadpoolWait(wait, handle (0 = cancel), FILETIME *timeout (0 = infinite)) */
S(SetThreadpoolWait) {
    TpObj *o = tp_of(ARG(0));
    pthread_mutex_lock(&tp_mx);
    o->wait_gen++; o->wait_h = ARG(1);
    uint32_t gen = o->wait_gen;
    pthread_mutex_unlock(&tp_mx);
    if (ARG(1)) {
        uint32_t ms = W_INFINITE;
        if (ARG(2)) { uint64_t dl = due_from_filetime((int64_t)M8(ARG(2))), now = host_time_ns(); ms = dl > now ? (uint32_t)((dl - now) / 1000000ull) : 0; }
        TpWaitArg *a = calloc(1, sizeof *a); a->o = o; a->h = ARG(1); a->gen = gen; a->ms = ms;
        pthread_t th; pthread_create(&th, 0, tp_wait_thread, a); pthread_detach(th);
    }
    RET_STD(3, 0);
}
S(WaitForThreadpoolWaitCallbacks) { TpObj *o = tp_of(ARG(0)); if (ARG(1)) { pthread_mutex_lock(&tp_mx); o->wait_gen++; pthread_mutex_unlock(&tp_mx); } tp_wait_idle(o, ARG(1) != 0); RET_STD(2, 0); }
S(CloseThreadpoolWait) { TpObj *o = tp_of(ARG(0)); pthread_mutex_lock(&tp_mx); o->wait_gen++; o->closed = 1; pthread_mutex_unlock(&tp_mx); RET_STD(1, 0); }
S(FreeLibraryWhenCallbackReturns) { RET_STD(2, 0); }
S(SetEventWhenCallbackReturns) { wobj_event_set(ARG(1)); RET_STD(2, 0); }
S(CallbackMayRunLong) { RET_STD(1, 1); }

/* a guest CPU for a host thread that calls guest code (audio callbacks) */
Cpu *win_helper_cpu(void) {
    Cpu *c = win_cpu_self();
    if (c) return c;
    c = cpu_new(0x100000);
    win_thread_bind(c);
    win_thread_attach(c);
    return c;
}

/* ================= handles ================= */
int win_close_handle(uint32_t h) {
    Handle *x = handle_get(h, 0);
    if (!x) { g_last_error = 6; return 0; }
    void *p = x->p;
    handle_free(h);
    if (p) win_obj_unref(p);
    return 1;
}
S(CloseHandle) {
    if (ARG(0) == W_CUR_PROC || ARG(0) == W_CUR_THREAD) RET_STD(1, 1);
    RET_STD(1, win_close_handle(ARG(0)));
}
/* DuplicateHandle(srcProc, src, dstProc, dst*, access, inherit, options: 1 close source, 2 same access) */
S(DuplicateHandle) {
    uint32_t src = ARG(1), out = ARG(3);
    void *p = 0; int type = 0;
    if (src == W_CUR_THREAD) { p = thread_obj(c); type = H_THREAD; }
    else if (src == W_CUR_PROC) { p = process_obj(); type = H_THREAD; }
    else { Handle *x = handle_get(src, 0); if (!x) { g_last_error = 6; RET_STD(7, 0); } p = x->p; type = x->type; }
    win_obj_ref(p);
    uint32_t h = handle_new(type, p);
    if (out) M4(out) = h;
    if ((ARG(6) & 1) && src != W_CUR_THREAD && src != W_CUR_PROC) win_close_handle(src);
    RET_STD(7, 1);
}
S(GetHandleInformation) { if (!handle_get(ARG(0), 0)) { g_last_error = 6; RET_STD(2, 0); } if (ARG(1)) M4(ARG(1)) = 0; RET_STD(2, 1); }
S(SetHandleInformation) { RET_STD(3, handle_get(ARG(0), 0) != 0); }

/* ================= modules ================= */
static uint32_t handle_or_error(uint32_t h) { if (!h) g_last_error = 126; else g_last_error = 0; return h; }
S(GetModuleHandleW) { win_image_check(c, M4(ESP)); if (!ARG(0)) RET_STD(1, G_IMAGE); char t[512]; gw_to_utf8(GP(ARG(0)), t, sizeof t); RET_STD(1, handle_or_error(mod_get_handle(t))); }
S(GetModuleHandleA) { win_image_check(c, M4(ESP)); RET_STD(1, ARG(0) ? handle_or_error(mod_get_handle(GP(ARG(0)))) : G_IMAGE); }
/* flags: 4 = FROM_ADDRESS (lpModuleName is an address inside the module) */
static uint32_t module_ex(uint32_t flags, uint32_t name, int wide) {
    if (!name) return G_IMAGE;
    if (flags & 4) return mod_from_address(name);
    char t[512];
    if (wide) gw_to_utf8(GP(name), t, sizeof t); else snprintf(t, sizeof t, "%s", (char *)GP(name));
    return mod_get_handle(t);
}
S(GetModuleHandleExA) { uint32_t h = handle_or_error(module_ex(ARG(0), ARG(1), 0)); if (ARG(2)) M4(ARG(2)) = h; RET_STD(3, h != 0); }
S(GetModuleHandleExW) { uint32_t h = handle_or_error(module_ex(ARG(0), ARG(1), 1)); if (ARG(2)) M4(ARG(2)) = h; RET_STD(3, h != 0); }
/* A DLL's start-up code (DllMain, CRT init) may LoadLibrary again while modules.c is still
 * loading it. modules.c's lock is not recursive, so a nested load of a module that is already
 * mapped (or a host DLL) is answered here by handle; only a nested load of a new image has to
 * go through modules.c (and would wait on its lock). */
static __thread int load_depth;
static uint32_t load_library(Cpu *c, const char *name) {
    if (getenv("L4D2_LOG_LOADLIB")) host_log("LoadLibrary(\"%s\") depth %d", name, load_depth);
    win_loader_lock();
    uint32_t h;
    if (load_depth > 0 && (h = mod_get_handle(name)) != 0) {
        host_log("LoadLibrary(%s) inside another load -> %08x (already mapped)", name, h);
    } else {
        if (load_depth > 0) host_log("LoadLibrary(%s) inside another load: a new image, modules.c must take its lock again", name);
        load_depth++;
        h = mod_load_library(c, name);
        load_depth--;
    }
    win_images_scan(c);
    win_loader_unlock();
    return handle_or_error(h);
}
S(LoadLibraryA) { RET_STD(1, load_library(c, GP(ARG(0)))); }
S(LoadLibraryW) { char t[512]; gw_to_utf8(GP(ARG(0)), t, sizeof t); RET_STD(1, load_library(c, t)); }
S(LoadLibraryExA) {
    if (getenv("L4D2_LOG_LOADLIB")) host_log("LoadLibraryExA(%08x, %08x, %08x)", ARG(0), ARG(1), ARG(2));
    RET_STD(3, load_library(c, GP(ARG(0))));
}
S(LoadLibraryExW) { char t[512]; gw_to_utf8(GP(ARG(0)), t, sizeof t); RET_STD(3, load_library(c, t)); }
S(FreeLibrary) { RET_STD(1, mod_free_library(ARG(0))); }
S(DisableThreadLibraryCalls) { win_disable_thread_calls(ARG(0)); RET_STD(1, 1); }
/* A host module (kernel32, user32, ...) answers only names that have a shim: optional functions
 * the C runtimes look up (and fall back from) must read as missing, as on an older Windows. */
S(GetProcAddress) {
    uint32_t h = ARG(0), nm = ARG(1);
    /* L4D2VR (d3d9, 0x20000000..0x21400000) rewrites tier0's command line from its own thread
     * (RemoveParm + AppendParm "-heapsize 2097151") while the main thread reads it: run 32 died
     * in CCommandLine::FindParm on a freed argument. The host command line already carries
     * that value, so the mod is told there is no CommandLine_Tier0 and skips the rewrite. */
    uint32_t caller = M4(ESP);
    if (nm > 0xffff && caller >= 0x20000000u && caller < 0x21400000u && !strcmp(GP(nm), "CommandLine_Tier0")) {
        host_log("GetProcAddress(CommandLine_Tier0) from the mod -> 0 (-heapsize is on the host command line)");
        g_last_error = 127; RET_STD(2, 0);
    }
    uint32_t p = nm > 0xffff ? mod_get_proc(h, GP(nm), 0) : mod_get_proc(h, 0, nm);
    if (p && p >= G_IMPORT && p < 0xF8000000u && h >= 0xF8000000u && !import_has_shim(p)) p = 0;
    if (!p) {
        g_last_error = 127;
        static int said; if (said++ < 200) host_log("GetProcAddress(%08x, %s) -> 0", h, nm > 0xffff ? (char *)GP(nm) : "(ordinal)");
    }
    RET_STD(2, p);
}
static uint32_t module_file_name(uint32_t h, uint32_t buf, uint32_t size, int wide) {
    char p[600]; int n = mod_file_name(h, p, sizeof p);
    if (n <= 0) { g_last_error = 126; return 0; }
    if (!size) { g_last_error = 122; return 0; }
    if ((uint32_t)n >= size) {                          /* truncated, like Windows: nSize chars incl. the 0 */
        p[size - 1] = 0;
        if (wide) utf8_to_gw(p, GP(buf), size); else memcpy(GP(buf), p, size);
        g_last_error = 122;
        return size;
    }
    if (wide) utf8_to_gw(p, GP(buf), size); else memcpy(GP(buf), p, (size_t)n + 1);
    g_last_error = 0;
    return (uint32_t)n;
}
S(GetModuleFileNameA) { RET_STD(3, module_file_name(ARG(0), ARG(1), ARG(2), 0)); }
S(GetModuleFileNameW) { RET_STD(3, module_file_name(ARG(0), ARG(1), ARG(2), 1)); }
/* psapi (K32*) */
S(K32EnumProcessModules) {
    uint32_t list[64]; int n = win_module_list(list, 64);
    uint32_t cap = ARG(2) / 4;
    for (uint32_t i = 0; i < (uint32_t)n && i < cap; i++) M4(ARG(1) + 4 * i) = list[i];
    M4(ARG(3)) = (uint32_t)n * 4;
    RET_STD(4, 1);
}
S(K32GetModuleInformation) {   /* MODULEINFO: base, size, entry */
    uint32_t h = ARG(1) ? ARG(1) : G_IMAGE;
    if (h >= 0xF0000000u || mod_from_address(h) != h) { g_last_error = 6; RET_STD(4, 0); }
    uint32_t nt = h + M4(h + 0x3c);
    M4(ARG(2)) = h; M4(ARG(2) + 4) = M4(nt + 24 + 56); M4(ARG(2) + 8) = M4(nt + 24 + 16) ? h + M4(nt + 24 + 16) : 0;
    RET_STD(4, 1);
}
S(K32GetModuleFileNameExA) { RET_STD(4, module_file_name(ARG(1), ARG(2), ARG(3), 0)); }
S(K32GetModuleFileNameExW) { RET_STD(4, module_file_name(ARG(1), ARG(2), ARG(3), 1)); }
S(K32GetModuleBaseNameA) {
    char p[600]; if (mod_file_name(ARG(1), p, sizeof p) <= 0) { g_last_error = 126; RET_STD(4, 0); }
    char *b = strrchr(p, '\\'); b = b ? b + 1 : p;
    snprintf(GP(ARG(2)), ARG(3), "%s", b);
    RET_STD(4, w_min((uint32_t)strlen(b), ARG(3) ? ARG(3) - 1 : 0));
}

/* ---- resources: any loaded image's .rsrc, read from guest memory.
 * HRSRC = guest address of the IMAGE_RESOURCE_DATA_ENTRY; HGLOBAL = guest address of the data. */
static int res_name_match(uint32_t rsrc, uint32_t entry, uint32_t want) {
    uint32_t name = M4(entry);
    if (want < 0x10000u) return !(name & 0x80000000u) && (name & 0xffff) == want;         /* integer id */
    if (!(name & 0x80000000u)) {                                                          /* "#101" form */
        const gwchar *w = GP(want);
        if (w[0] != '#') return 0;
        uint32_t v = 0; for (int i = 1; w[i]; i++) v = v * 10 + (w[i] - '0');
        return (name & 0xffff) == v;
    }
    uint32_t s = rsrc + (name & 0x7fffffffu);
    uint16_t len = M2(s);
    const gwchar *a = GP(s + 2), *b = GP(want);
    for (uint16_t i = 0; i < len; i++) {
        gwchar x = a[i], y = b[i];
        if (!y) return 0;
        if (x >= 'a' && x <= 'z') x -= 32;
        if (y >= 'a' && y <= 'z') y -= 32;
        if (x != y) return 0;
    }
    return b[len] == 0;
}
static uint32_t res_find(uint32_t rsrc, uint32_t dir, uint32_t want) {
    uint32_t n = (uint32_t)M2(dir + 12) + M2(dir + 14);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t e = dir + 16 + 8 * i;
        if (want == 0xffffffffu || res_name_match(rsrc, e, want)) return e;
    }
    return 0;
}
static uint32_t res_rva(uint32_t mod) { return M4(mod + M4(mod + 0x3c) + 24 + 96 + 16); }
uint32_t win_find_resource(uint32_t mod, uint32_t name, uint32_t type) {
    if (!mod) mod = G_IMAGE;
    if (mod >= 0xF0000000u || mod_from_address(mod) != mod || !res_rva(mod)) { g_last_error = 1812; return 0; }
    uint32_t rsrc = mod + res_rva(mod);
    uint32_t t = res_find(rsrc, rsrc, type);
    if (!t || !(M4(t + 4) & 0x80000000u)) { g_last_error = 1813; return 0; }
    uint32_t nm = res_find(rsrc, rsrc + (M4(t + 4) & 0x7fffffffu), name);
    if (!nm || !(M4(nm + 4) & 0x80000000u)) { g_last_error = 1814; return 0; }
    uint32_t lg = res_find(rsrc, rsrc + (M4(nm + 4) & 0x7fffffffu), 0xffffffffu);
    if (!lg || (M4(lg + 4) & 0x80000000u)) { g_last_error = 1815; return 0; }
    return rsrc + M4(lg + 4);
}
/* A names in guest scratch memory as UTF-16 for the matcher */
static uint32_t res_name_a(uint32_t a, uint32_t scratch) {
    if (a < 0x10000u) return a;
    utf8_to_gw(GP(a), GP(scratch), 128);
    return scratch;
}
S(FindResourceW) { RET_STD(3, win_find_resource(ARG(0), ARG(1), ARG(2))); }
S(FindResourceExW) { RET_STD(4, win_find_resource(ARG(0), ARG(2), ARG(1))); }
S(FindResourceA) {
    uint32_t s = g_malloc(520);
    uint32_t r = win_find_resource(ARG(0), res_name_a(ARG(1), s), res_name_a(ARG(2), s + 260));
    g_free(s); RET_STD(3, r);
}
static uint32_t res_module(uint32_t m) { return m ? m : G_IMAGE; }
S(SizeofResource) { RET_STD(2, ARG(1) ? M4(ARG(1) + 4) : 0); }
S(LoadResource) { RET_STD(2, ARG(1) ? res_module(ARG(0)) + M4(ARG(1)) : 0); }
S(LockResource) { RET_STD(1, ARG(0)); }
S(FreeResource) { RET_STD(1, 0); }

/* ================= exceptions ================= */
static uint32_t top_filter;
#define MAXVEH 32
static uint32_t veh[MAXVEH];
S(RaiseException) {
    uint32_t code = ARG(0), n = ARG(2), args = ARG(3);
    if (code == 0x406D1388u) {   /* MSVC "set thread name" for debuggers: swallowed by its own __except */
        if (n >= 2 && args && M4(args + 4)) thread_named((char *)GP(M4(args + 4)));
        RET_STD(4, 0);
    }
    uint32_t params[15] = { 0 };
    for (uint32_t i = 0; i < n && i < 15; i++) params[i] = M4(args + 4 * i);
    static int said; if (said++ < 20) host_log("RaiseException(%08x) from before %08x", code, M4(ESP));
    /* a C++ exception (MSVC: params = magic, object, ThrowInfo): print a text the object carries.
     * DXVK's DxvkError is a bare std::string (MSVC x86: 16-byte buffer or pointer, size +16, cap +20);
     * std::exception keeps a char* at +4 (after the vtable). */
    if (code == 0xe06d7363u && n >= 3 && said <= 20) {
        uint32_t o = params[1];
        if (o >= 0x10000u && o < 0xF0000000u) {
            char txt[200] = "";
            uint32_t len = M4(o + 16), cap = M4(o + 20);
            if (len && len < 4096 && cap >= len && cap < 0x10000000u) {
                uint32_t s = cap >= 16 ? M4(o) : o;
                if (s >= 0x10000u && s < 0xF0000000u) { uint32_t k = len < sizeof txt - 1 ? len : sizeof txt - 1; memcpy(txt, GP(s), k); txt[k] = 0; }
            } else {
                uint32_t s = M4(o + 4);
                if (s >= 0x10000u && s < 0xF0000000u) { strncpy(txt, (const char *)GP(s), sizeof txt - 1); txt[sizeof txt - 1] = 0; }
            }
            for (char *q = txt; *q; q++) if ((unsigned char)*q < 32 || (unsigned char)*q > 126) { *q = 0; break; }
            if (txt[0]) host_log("  C++ exception: %s", txt);
        }
    }
    dispatch_exception(c, code, M4(ESP), M4(ESP), n > 15 ? 15 : n, params);
    RET_STD(4, EAX);   /* a handler chose "continue execution": back to the caller */
}
/* RtlUnwind(target frame, target ip, record, return value): calls the handlers of the frames
 * above the target with EXCEPTION_UNWINDING and unlinks them, then returns normally. */
S(RtlUnwind) {
    uint32_t target = ARG(0), rec = ARG(2), retval = ARG(3), teb = R4(0x110);
    uint32_t sp0 = ESP;
    uint32_t ctx = ((ESP - 0x400) & ~15u) - 0x2d0, r = ctx - 0x60;
    memset(GP(r), 0, 0x50);
    if (rec) memcpy(GP(r), GP(rec), 0x50); else M4(r) = 0xC0000027u;      /* STATUS_UNWIND */
    M4(r + 4) |= target ? 2 : 6;                                          /* UNWINDING (| EXIT_UNWIND) */
    memset(GP(ctx), 0, 0x2cc); M4(ctx) = 0x10007;
    static const uint32_t off[8] = { 0xb0, 0xac, 0xa8, 0xa4, 0xc4, 0xb4, 0xa0, 0x9c };   /* EAX ECX EDX EBX ESP EBP ESI EDI */
    for (int i = 0; i < 8; i++) M4(ctx + off[i]) = R4(i * 4);
    M4(ctx + 0xb8) = M4(sp0);
    ESP = r - 0x20;
    for (uint32_t f = M4(teb); f && f != 0xffffffffu && f != target; f = M4(teb)) {
        uint32_t disp = ESP - 4;
        guest_call(c, M4(f + 4), 4, r, f, ctx, disp);
        M4(teb) = M4(f);
    }
    ESP = sp0;
    RET_STD(4, retval);
}
S(RtlCaptureContext) {
    uint32_t ctx = ARG(0);
    memset(GP(ctx), 0, 0x2cc); M4(ctx) = 0x10007;
    static const uint32_t off[8] = { 0xb0, 0xac, 0xa8, 0xa4, 0xc4, 0xb4, 0xa0, 0x9c };
    for (int i = 0; i < 8; i++) M4(ctx + off[i]) = R4(i * 4);
    M4(ctx + 0xc4) = ESP + 8; M4(ctx + 0xb8) = M4(ESP); M4(ctx + 0xbc) = 0x23; M4(ctx + 0xc8) = 0x2b; M4(ctx + 0xc0) = 0x202;
    RET_STD(1, 0);
}
/* the frame chain of translated code is not reliable: no frames */
S(RtlCaptureStackBackTrace) { if (ARG(3)) M4(ARG(3)) = 0; RET_STD(4, 0); }
S(UnhandledExceptionFilter) {
    uint32_t ep = ARG(0), rec = ep ? M4(ep) : 0;
    host_log("UnhandledExceptionFilter: exception %08x at %08x", rec ? M4(rec) : 0, rec ? M4(rec + 12) : 0);
    RET_STD(1, 1);                                                         /* EXCEPTION_EXECUTE_HANDLER */
}
S(SetUnhandledExceptionFilter) { uint32_t old = top_filter; top_filter = ARG(0); RET_STD(1, old); }
S(AddVectoredExceptionHandler) {
    for (int i = 0; i < MAXVEH; i++) if (!veh[i]) { veh[i] = ARG(1); RET_STD(2, 0x00130000u + 4 * (uint32_t)i); }
    RET_STD(2, 0);
}
S(RemoveVectoredExceptionHandler) {
    uint32_t i = (ARG(0) - 0x00130000u) / 4;
    if (i < MAXVEH && veh[i]) { veh[i] = 0; RET_STD(1, 1); }
    RET_STD(1, 0);
}
S(AddVectoredContinueHandler) { RET_STD(2, 0x00138000u); }
S(RemoveVectoredContinueHandler) { RET_STD(1, 1); }
S(IsDebuggerPresent) { RET_STD(0, 0); }
S(CheckRemoteDebuggerPresent) { if (ARG(1)) M4(ARG(1)) = 0; RET_STD(2, 1); }
S(DebugBreak) { host_log("DebugBreak from before %08x (ignored)", M4(ESP)); RET_STD(0, 0); }
static void debug_text(const char *s) {
    size_t n = strlen(s);
    while (n && (s[n - 1] == '\n' || s[n - 1] == '\r')) n--;
    host_log("[game] %.*s", (int)n, s);
}
S(OutputDebugStringA) { char u[4096]; win_ansi_to_utf8(GP(ARG(0)), u, sizeof u); debug_text(u); RET_STD(1, 0); }
S(OutputDebugStringW) { char t[4096]; gw_to_utf8(GP(ARG(0)), t, sizeof t); debug_text(t); RET_STD(1, 0); }
/* ntdll!__wine_dbg_output(const char *) (cdecl): DXVK's logger writes through it when it exists,
 * so its messages (DXVK_LOG_LEVEL, default info) land in the host log */
static void shim_NTDLL___wine_dbg_output(Cpu *c) {
    uint32_t s = M4(ESP + 4); char t[1100] = "";
    if (s) { strncpy(t, (const char *)GP(s), sizeof t - 1); size_t n = strlen(t); while (n && (t[n - 1] == '\n' || t[n - 1] == '\r')) t[--n] = 0; }
    host_log("[dxvk] %s", t);
    RET_CDECL((uint32_t)strlen(t));
}
S(EncodePointer) { win_image_check(c, M4(ESP)); RET_STD(1, ARG(0)); }
S(DecodePointer) { RET_STD(1, ARG(0)); }
S(EncodeSystemPointer) { RET_STD(1, ARG(0)); }
S(DecodeSystemPointer) { RET_STD(1, ARG(0)); }
S(GetLastError) { RET_STD(0, g_last_error); }   /* not win_last_error_ptr_c(c): c is not always the thread's bound Cpu, MinHook then failed (Thread32Next -> 18) */
S(SetLastError) { g_last_error = ARG(0); RET_STD(1, 0); }
S(RestoreLastError) { g_last_error = ARG(0); RET_STD(1, 0); }
static uint32_t error_mode;
S(SetErrorMode) { uint32_t o = error_mode; error_mode = ARG(0); RET_STD(1, o); }
S(GetErrorMode) { RET_STD(0, error_mode); }
S(SetThreadErrorMode) { if (ARG(1)) M4(ARG(1)) = 0; RET_STD(2, 1); }

const ShimEnt shims_kernel[] = {
    E(CreateEventA), E(CreateEventW), E(CreateEventExA), E(CreateEventExW), E(OpenEventA), E(OpenEventW),
    E(SetEvent), E(ResetEvent), E(PulseEvent),
    E(CreateMutexA), E(CreateMutexW), E(CreateMutexExA), E(CreateMutexExW), E(OpenMutexA), E(OpenMutexW), E(ReleaseMutex),
    E(CreateSemaphoreA), E(CreateSemaphoreW), E(CreateSemaphoreExA), E(CreateSemaphoreExW), E(OpenSemaphoreA), E(OpenSemaphoreW),
    E(ReleaseSemaphore),
    E(CreateWaitableTimerA), E(CreateWaitableTimerW), E(CreateWaitableTimerExA), E(CreateWaitableTimerExW),
    E(SetWaitableTimer), E(SetWaitableTimerEx), E(CancelWaitableTimer),
    E(WaitForSingleObject), E(WaitForSingleObjectEx), E(WaitForMultipleObjects), E(WaitForMultipleObjectsEx),
    E(SignalObjectAndWait), E(Sleep), E(SleepEx), E(SwitchToThread),
    E(InitializeCriticalSection), E(InitializeCriticalSectionAndSpinCount), E(InitializeCriticalSectionEx),
    E(DeleteCriticalSection), E(EnterCriticalSection), E(LeaveCriticalSection), E(TryEnterCriticalSection),
    E(SetCriticalSectionSpinCount),
    E(InitializeSRWLock), E(AcquireSRWLockExclusive), E(AcquireSRWLockShared), E(ReleaseSRWLockExclusive),
    E(ReleaseSRWLockShared), E(TryAcquireSRWLockExclusive), E(TryAcquireSRWLockShared),
    E(InitializeConditionVariable), E(WakeConditionVariable), E(WakeAllConditionVariable),
    E(SleepConditionVariableSRW), E(SleepConditionVariableCS),
    E(InitOnceInitialize), E(InitOnceBeginInitialize), E(InitOnceComplete), E(InitOnceExecuteOnce),
    E(InterlockedExchange), E(InterlockedExchangeAdd), E(InterlockedIncrement), E(InterlockedDecrement),
    E(InterlockedCompareExchange), E(InterlockedCompareExchange64),
    E(InitializeSListHead), E(InterlockedPushEntrySList), E(InterlockedPopEntrySList), E(InterlockedFlushSList),
    E(QueryDepthSList), E(InterlockedPushListSListEx),
    E(CreateThread), E(ExitThread), E(FreeLibraryAndExitThread), E(TerminateThread), E(GetExitCodeThread),
    E(ResumeThread), E(SuspendThread), E(SetThreadPriority), E(GetThreadPriority), E(SetThreadPriorityBoost),
    E(GetThreadPriorityBoost), E(SetThreadAffinityMask), E(SetThreadIdealProcessor), E(SetThreadIdealProcessorEx),
    E(SetThreadStackGuarantee), E(GetCurrentThread), E(GetCurrentThreadId), E(GetThreadId), E(GetProcessIdOfThread),
    E(OpenThread), E(GetThreadContext), E(SetThreadContext), E(SetThreadDescription), E(GetThreadDescription),
    E(GetThreadTimes),
    E(TlsAlloc), E(TlsFree), E(TlsGetValue), E(TlsSetValue), E(FlsAlloc), E(FlsFree), E(FlsGetValue), E(FlsSetValue),
    E(CreateToolhelp32Snapshot), E(Thread32First), E(Thread32Next), E(Module32First), E(Module32Next),
    E(Process32First), E(Process32Next),
    E(CreateThreadpoolWork), E(SubmitThreadpoolWork), E(WaitForThreadpoolWorkCallbacks), E(CloseThreadpoolWork),
    E(TrySubmitThreadpoolCallback), E(CreateThreadpoolTimer), E(SetThreadpoolTimer), E(IsThreadpoolTimerSet),
    E(WaitForThreadpoolTimerCallbacks), E(CloseThreadpoolTimer), E(CreateThreadpoolWait), E(SetThreadpoolWait),
    E(WaitForThreadpoolWaitCallbacks), E(CloseThreadpoolWait), E(FreeLibraryWhenCallbackReturns),
    E(SetEventWhenCallbackReturns), E(CallbackMayRunLong),
    E(CloseHandle), E(DuplicateHandle), E(GetHandleInformation), E(SetHandleInformation),
    E(GetModuleHandleW), E(GetModuleHandleA), E(GetModuleHandleExA), E(GetModuleHandleExW),
    E(LoadLibraryA), E(LoadLibraryW), E(LoadLibraryExA), E(LoadLibraryExW), E(FreeLibrary), E(DisableThreadLibraryCalls),
    E(GetProcAddress), E(GetModuleFileNameA), E(GetModuleFileNameW),
    E(K32EnumProcessModules), E(K32GetModuleInformation), E(K32GetModuleFileNameExA), E(K32GetModuleFileNameExW),
    E(K32GetModuleBaseNameA),
    E(FindResourceW), E(FindResourceExW), E(FindResourceA), E(SizeofResource), E(LoadResource), E(LockResource), E(FreeResource),
    E(RaiseException), E(RtlUnwind), E(RtlCaptureContext), E(RtlCaptureStackBackTrace), E(UnhandledExceptionFilter),
    E(SetUnhandledExceptionFilter), E(AddVectoredExceptionHandler), E(RemoveVectoredExceptionHandler),
    E(AddVectoredContinueHandler), E(RemoveVectoredContinueHandler),
    E(IsDebuggerPresent), E(CheckRemoteDebuggerPresent), E(DebugBreak), E(OutputDebugStringA), E(OutputDebugStringW),
    { "NTDLL", "__wine_dbg_output", shim_NTDLL___wine_dbg_output },
    E(EncodePointer), E(DecodePointer), E(EncodeSystemPointer), E(DecodeSystemPointer),
    E(GetLastError), E(SetLastError), E(RestoreLastError), E(SetErrorMode), E(GetErrorMode), E(SetThreadErrorMode),
    { 0, 0, 0 }
};
