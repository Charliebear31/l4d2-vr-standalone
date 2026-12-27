/* WINMM.dll (stdcall): timers, waveOut (played through the platform audio layer, or consumed in
 * real time when there is none), PlaySound, and the devices the port does not have: waveIn
 * (no microphone), mixers, joysticks (pads go through XInput), MCI (no CD audio). */
#include "shims_win_common.h"
#include <time.h>
#include <errno.h>
#include <strings.h>

#define S(name) static void shim_WINMM_##name(Cpu *c)
#define E(name) { "WINMM", #name, shim_WINMM_##name }

typedef void (*AudioFill)(uint8_t *dst, uint32_t bytes);
int platform_audio_open(uint32_t rate, uint32_t channels, AudioFill fill);
int user_post_message(uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp);          /* shims_user.c */
int user_post_thread_message(uint32_t tid, uint32_t msg, uint32_t wp, uint32_t lp);

/* ================= time ================= */
S(timeGetTime) { RET_STD(0, (uint32_t)(host_time_ns() / 1000000ull)); }
S(timeBeginPeriod) { RET_STD(1, ARG(0) >= 1 ? 0 : 97); }        /* TIMERR_NOCANDO 97 */
S(timeEndPeriod) { RET_STD(1, ARG(0) >= 1 ? 0 : 97); }
S(timeGetDevCaps) { if (ARG(1) < 8) RET_STD(2, 97); M4(ARG(0)) = 1; M4(ARG(0) + 4) = 1000000; RET_STD(2, 0); }
/* MMTIME: wType, then a union (TIME_MS 1: ms) */
S(timeGetSystemTime) { M4(ARG(0)) = 1; M4(ARG(0) + 4) = (uint32_t)(host_time_ns() / 1000000ull); RET_STD(2, 0); }
/* timeSetEvent(delay, resolution, proc(id, msg, user, 0, 0), user, flags: 1 periodic,
 * 0x10 CALLBACK_EVENT_SET, 0x20 CALLBACK_EVENT_PULSE) */
typedef struct MmTimer { uint32_t id, delay, proc, user, flags; volatile int dead; struct MmTimer *next; } MmTimer;
static pthread_mutex_t mmt_mx = PTHREAD_MUTEX_INITIALIZER;
static MmTimer *mm_timers; static uint32_t mmt_next = 1;
static void *mmt_thread(void *p) {
    MmTimer *t = p;
    Cpu *c = win_helper_cpu();
    uint64_t due = host_time_ns() + (uint64_t)t->delay * 1000000ull;
    for (;;) {
        uint64_t now = host_time_ns();
        if (due > now) { uint64_t left = due - now; struct timespec ts = { (time_t)(left / 1000000000ull), (long)(left % 1000000000ull) }; nanosleep(&ts, 0); }
        if (t->dead) break;
        if (t->flags & 0x30) wobj_event_set(t->proc);
        else guest_call(c, t->proc, 5, t->id, 0, t->user, 0, 0);
        if (!(t->flags & 1)) break;
        due += (uint64_t)(t->delay ? t->delay : 1) * 1000000ull;
    }
    t->dead = 1;
    return 0;
}
S(timeSetEvent) {
    MmTimer *t = calloc(1, sizeof *t);
    pthread_mutex_lock(&mmt_mx); t->id = mmt_next++; t->next = mm_timers; mm_timers = t; pthread_mutex_unlock(&mmt_mx);
    t->delay = ARG(0); t->proc = ARG(2); t->user = ARG(3); t->flags = ARG(4);
    pthread_t th; pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, 8u << 20);
    pthread_create(&th, &at, mmt_thread, t); pthread_attr_destroy(&at); pthread_detach(th);
    RET_STD(5, t->id);
}
S(timeKillEvent) {
    pthread_mutex_lock(&mmt_mx);
    for (MmTimer *t = mm_timers; t; t = t->next) if (t->id == ARG(0) && !t->dead) { t->dead = 1; pthread_mutex_unlock(&mmt_mx); RET_STD(1, 0); }
    pthread_mutex_unlock(&mmt_mx);
    RET_STD(1, 97);
}

/* ================= waveOut ================= */
#define NSTREAM 16
#define WHDR_DONE 1
#define WHDR_PREPARED 2
#define WHDR_INQUEUE 0x10
#define WOM_OPEN 0x3BB
#define WOM_CLOSE 0x3BC
#define WOM_DONE 0x3BD
#define WAVE_BASE 0x00C00000u
typedef struct {
    int used, open;                    /* stream exists (platform side), device open (game side) */
    uint32_t out_rate, out_ch;         /* what the platform stream plays */
    uint32_t rate, ch, bits, flt;      /* the game's format */
    uint32_t cb, inst, flags;          /* callback */
    uint32_t q[1024]; int qh, qn;      /* queued WAVEHDRs */
    uint32_t off;                      /* bytes consumed of q[qh] */
    uint64_t played;                   /* bytes of the game's format played since open/reset */
    int paused;
    uint32_t vol;                      /* left in low word, right in high */
    uint32_t frac;                     /* resampling phase (16.16) */
    pthread_t cb_thread; int cb_started;
    uint32_t cbq[256][3]; int cbh, cbn;   /* pending callback messages: msg, p1, p2 */
    pthread_cond_t cb_cv;
    /* The engine's own sound (no callback) never queues more than 16 KB = 93 ms and mixes once a picture: below ~12 pictures a
     * second there were holes . Its blocks are copied on arrival and reported done `early` ms before they are
     * heard, so the engine stays that much further ahead. early grows with every hole and shrinks when there is room to spare. */
    uint8_t *ring; uint64_t rd, wr, qe[1024]; uint32_t early, calm;   /* bytes played / received; end of each queued block */
} Wave;
#define RING (1u << 20)
static Wave waves[NSTREAM];
static pthread_mutex_t wave_mx = PTHREAD_MUTEX_INITIALIZER;

/* callbacks run on a helper thread per device (the audio thread never runs guest code) */
static void *wave_cb_thread(void *p) {
    Wave *w = p; uint32_t hwo = WAVE_BASE + (uint32_t)(w - waves);
    Cpu *c = win_helper_cpu();
    pthread_mutex_lock(&wave_mx);
    for (;;) {
        while (!w->cbn) pthread_cond_wait(&w->cb_cv, &wave_mx);
        uint32_t msg = w->cbq[w->cbh][0], p1 = w->cbq[w->cbh][1];
        w->cbh = (w->cbh + 1) % 256; w->cbn--;
        uint32_t cb = w->cb, inst = w->inst;
        pthread_mutex_unlock(&wave_mx);
        guest_call(c, cb, 5, hwo, msg, inst, p1, 0);
        pthread_mutex_lock(&wave_mx);
    }
    return 0;
}
/* called with wave_mx held */
static void wave_notify(Wave *w, uint32_t msg, uint32_t p1) {
    uint32_t hwo = WAVE_BASE + (uint32_t)(w - waves);
    switch (w->flags & 0x70000) {
    case 0x50000: wobj_event_set(w->cb); break;                          /* CALLBACK_EVENT */
    case 0x10000: user_post_message(w->cb, msg, hwo, p1); break;         /* CALLBACK_WINDOW */
    case 0x20000: user_post_thread_message(w->cb, msg, hwo, p1); break;  /* CALLBACK_THREAD */
    case 0x30000:                                                        /* CALLBACK_FUNCTION */
        if (!w->cb) break;
        if (!w->cb_started) {
            w->cb_started = 1; pthread_cond_init(&w->cb_cv, 0);
            pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setstacksize(&at, 8u << 20);
            pthread_create(&w->cb_thread, &at, wave_cb_thread, w); pthread_attr_destroy(&at); pthread_detach(w->cb_thread);
        }
        if (w->cbn < 256) { int k = (w->cbh + w->cbn) % 256; w->cbq[k][0] = msg; w->cbq[k][1] = p1; w->cbq[k][2] = 0; w->cbn++; }
        pthread_cond_signal(&w->cb_cv);
        break;
    }
}
static float sample_at(Wave *w, const uint8_t *frame, int ch) {
    if (ch >= (int)w->ch) ch = (int)w->ch - 1;
    if (w->flt) { float f; memcpy(&f, frame + 4 * ch, 4); return f; }
    if (w->bits == 8) return ((int)frame[ch] - 128) / 128.0f;
    if (w->bits == 16) { int16_t v; memcpy(&v, frame + 2 * ch, 2); return v / 32768.0f; }
    if (w->bits == 24) { int32_t v = (int32_t)((uint32_t)frame[3 * ch] << 8 | (uint32_t)frame[3 * ch + 1] << 16 | (uint32_t)frame[3 * ch + 2] << 24); return (float)v / 2147483648.0f; }
    int32_t v; memcpy(&v, frame + 4 * ch, 4); return (float)v / 2147483648.0f;
}
/* with wave_mx held: hand back every block that is heard within the next `early` ms */
static void ring_done(Wave *w) {
    uint64_t lim = w->rd + (uint64_t)w->rate * w->early / 1000 * (w->ch * (w->flt ? 4 : w->bits / 8));
    while (w->qn && w->qe[w->qh] <= lim) { uint32_t hdr = w->q[w->qh]; M4(hdr + 16) = (M4(hdr + 16) & ~WHDR_INQUEUE) | WHDR_DONE; w->qh = (w->qh + 1) % 1024; w->qn--; }
}
/* the platform asks for `bytes` of 16-bit PCM at out_rate/out_ch */
static void wave_fill(int k, uint8_t *dst, uint32_t bytes) {
    Wave *w = &waves[k];
    int16_t *o = (int16_t *)dst;
    uint32_t frames = bytes / (2 * w->out_ch);
    memset(dst, 0, bytes);
    pthread_mutex_lock(&wave_mx);
    if (!w->open || w->paused) { pthread_mutex_unlock(&wave_mx); return; }
    uint32_t fsz = w->ch * (w->flt ? 4 : w->bits / 8);
    uint32_t step = (uint32_t)(((uint64_t)w->rate << 16) / w->out_rate);
    float gl = (w->vol & 0xffff) / 65535.0f, gr = (w->vol >> 16) / 65535.0f;
    uint32_t got = 0;
    if (w->ring) for (; got < frames && w->wr - w->rd >= fsz; got++) {
        const uint8_t *fr = w->ring + w->rd % RING;        /* block sizes are whole frames and RING is a power of two */
        for (uint32_t ch = 0; ch < w->out_ch; ch++) {
            float v = (w->out_ch == 2 && w->ch == 1 ? sample_at(w, fr, 0) : sample_at(w, fr, (int)ch)) * (ch == 0 ? gl : gr);
            if (v > 1) v = 1; if (v < -1) v = -1;
            o[got * w->out_ch + ch] = (int16_t)(v * 32767.0f);
        }
        w->frac += step; uint32_t adv = (w->frac >> 16) * fsz; w->frac &= 0xffff;
        w->rd += adv; w->played += adv; if (w->rd > w->wr) w->rd = w->wr;
    }
    else for (uint32_t i = 0; i < frames && w->qn; i++) {
        uint32_t hdr = w->q[w->qh], len = M4(hdr + 4);
        if (w->off + fsz > len) {
            M4(hdr + 16) = (M4(hdr + 16) & ~WHDR_INQUEUE) | WHDR_DONE;
            w->qh = (w->qh + 1) % 1024; w->qn--; w->off = 0;
            wave_notify(w, WOM_DONE, hdr);
            i--; continue;
        }
        const uint8_t *fr = GP(M4(hdr) + w->off);
        for (uint32_t ch = 0; ch < w->out_ch; ch++) {
            float v = w->out_ch == 2 && w->ch == 1 ? sample_at(w, fr, 0) : sample_at(w, fr, (int)ch);
            v *= ch == 0 ? gl : gr;
            if (v > 1) v = 1; if (v < -1) v = -1;
            o[i * w->out_ch + ch] = (int16_t)(v * 32767.0f);
        }
        w->frac += step;
        uint32_t adv = w->frac >> 16; w->frac &= 0xffff;
        w->off += adv * fsz; w->played += adv * fsz; got = i + 1;
    }
    /* the game mixes once a picture: when it is late the queue runs dry and the player hears a hole */
    { static struct { uint32_t all, miss, holes, low; int dry; } u[NSTREAM]; static int said;
      uint32_t left = w->ring ? (uint32_t)((w->wr - w->rd) / fsz * 1000 / w->rate) : w->qn * (w->qn ? M4(w->q[w->qh] + 4) : 0) / fsz * 1000 / w->rate;
      if (!u[k].all || left < u[k].low) u[k].low = left;
      u[k].all += frames; u[k].miss += frames - got; if (got < frames && !u[k].dry) { u[k].holes++; if (w->ring && w->early && w->early < 220) { w->early += 40; w->calm = 0; } } u[k].dry = got < frames;
      if (u[k].all >= 5 * w->out_rate) {
          if (w->ring && w->early > 40) { if (u[k].low > 130) { w->early -= w->early > 80 ? 40 : w->early - 40; w->calm = 0; } else if (u[k].low > 80) { if (++w->calm >= 2) { w->early -= w->early > 60 ? 20 : w->early - 40; w->calm = 0; } } else w->calm = 0; }
          if (u[k].miss && u[k].miss < u[k].all && said++ < 400) host_log("audio: %u holes, %u ms of 5 s missing, queue at least %u ms, early %u", u[k].holes, u[k].miss * 1000 / w->out_rate, u[k].low, w->early);
          else if (!u[k].miss && said++ < 400) host_log("audio: no holes in 5 s, queue at least %u ms, early %u", u[k].low, w->early);
          u[k].all = u[k].miss = u[k].holes = 0; } }
    /* L4D2_AUDIO_DUMP=path: the first 20 s of stream 0 as raw 16-bit PCM (what the game mixed) */
    if (k == 0) { static FILE *df; static int dstate; static uint64_t dbytes;
      if (!dstate) { const char *e = getenv("L4D2_AUDIO_DUMP"); dstate = 2; if (e && (df = fopen(e, "wb"))) dstate = 1; }
      static int loud; if (dstate == 1 && !loud) for (uint32_t i = 0; i < bytes; i++) if (dst[i]) { loud = 1; break; }   /* from the first real sound on */
      if (dstate == 1 && loud) { fwrite(dst, 1, bytes, df); dbytes += bytes;
                         if (dbytes > 20ull * w->out_rate * w->out_ch * 2) { fclose(df); dstate = 2; host_log("audio: dump written"); } } }
    if (w->ring) ring_done(w);
    /* a buffer finished exactly at the end */
    else while (w->qn) {
        uint32_t hdr = w->q[w->qh];
        if (w->off + fsz <= M4(hdr + 4)) break;
        M4(hdr + 16) = (M4(hdr + 16) & ~WHDR_INQUEUE) | WHDR_DONE;
        w->qh = (w->qh + 1) % 1024; w->qn--; w->off = 0;
        wave_notify(w, WOM_DONE, hdr);
    }
    pthread_mutex_unlock(&wave_mx);
}
#define FILL(k) static void fill_##k(uint8_t *d, uint32_t n) { wave_fill(k, d, n); }
FILL(0) FILL(1) FILL(2) FILL(3) FILL(4) FILL(5) FILL(6) FILL(7) FILL(8) FILL(9) FILL(10) FILL(11) FILL(12) FILL(13) FILL(14) FILL(15)
static const AudioFill fills[NSTREAM] = { fill_0, fill_1, fill_2, fill_3, fill_4, fill_5, fill_6, fill_7, fill_8, fill_9, fill_10, fill_11, fill_12, fill_13, fill_14, fill_15 };
/* no platform audio: buffers are consumed at the real rate so the game's queue keeps moving */
static void *null_audio(void *p) {
    int k = (int)(intptr_t)p; Wave *w = &waves[k];
    uint32_t bytes = (w->out_rate / 100) * w->out_ch * 2;
    uint8_t *buf = malloc(bytes);
    uint64_t next = host_time_ns();
    for (;;) {
        next += 10000000ull;
        uint64_t now = host_time_ns();
        if (next > now) { struct timespec ts = { 0, (long)(next - now) }; nanosleep(&ts, 0); }
        fills[k](buf, bytes);
    }
    return 0;
}
static int wave_format(uint32_t fmt, uint32_t *rate, uint32_t *ch, uint32_t *bits, uint32_t *flt) {
    uint32_t tag = M2(fmt);
    *ch = M2(fmt + 2); *rate = M4(fmt + 4); *bits = M2(fmt + 14); *flt = 0;
    if (tag == 0xFFFE && M2(fmt + 16) >= 22) {                 /* WAVE_FORMAT_EXTENSIBLE: SubFormat GUID's first DWORD */
        uint32_t sub = M4(fmt + 24);
        if (sub == 3) tag = 3; else if (sub == 1) tag = 1; else return 0;
    }
    if (tag == 3) { if (*bits != 32) return 0; *flt = 1; }
    else if (tag != 1 || !(*bits == 8 || *bits == 16 || *bits == 24 || *bits == 32)) return 0;
    return *ch >= 1 && *ch <= 8 && *rate >= 4000 && *rate <= 192000;
}
S(waveOutGetNumDevs) { RET_STD(0, 1); }
/* WAVEOUTCAPSA (52): mid, pid, driver version, name[32], formats, channels, reserved, support */
S(waveOutGetDevCapsA) {
    uint32_t id = ARG(0), o = ARG(1), n = ARG(2);
    if (id != 0 && id != 0xffffffffu && !(id >= WAVE_BASE && id < WAVE_BASE + NSTREAM)) RET_STD(3, 2);
    uint8_t caps[52] = { 0 };
    caps[0] = 1; caps[2] = 100; caps[4] = 0; caps[5] = 6;
    memcpy(caps + 8, "Speakers", 9);
    uint32_t fmts = 0xFFFFF, sup = 0x2C; memcpy(caps + 40, &fmts, 4); caps[44] = 2; memcpy(caps + 48, &sup, 4);
    memcpy(GP(o), caps, n < 52 ? n : 52);
    RET_STD(3, 0);
}
S(waveOutGetDevCapsW) {
    uint32_t id = ARG(0), o = ARG(1), n = ARG(2);
    if (id != 0 && id != 0xffffffffu && !(id >= WAVE_BASE && id < WAVE_BASE + NSTREAM)) RET_STD(3, 2);
    uint8_t caps[84] = { 0 };
    caps[0] = 1; caps[2] = 100; caps[5] = 6;
    const char *nm = "Speakers"; for (int i = 0; nm[i]; i++) caps[8 + 2 * i] = (uint8_t)nm[i];
    uint32_t fmts = 0xFFFFF, sup = 0x2C; memcpy(caps + 72, &fmts, 4); caps[76] = 2; memcpy(caps + 80, &sup, 4);
    memcpy(GP(o), caps, n < 84 ? n : 84);
    RET_STD(3, 0);
}
/* waveOutOpen(hwo*, device, format, callback, instance, flags) */
S(waveOutOpen) {
    uint32_t rate, ch, bits, flt, flags = ARG(5);
    if (ARG(1) != 0 && ARG(1) != 0xffffffffu) RET_STD(6, 2);                 /* MMSYSERR_BADDEVICEID */
    if (!ARG(2) || !wave_format(ARG(2), &rate, &ch, &bits, &flt)) RET_STD(6, 32);   /* WAVERR_BADFORMAT */
    if (flags & 1) RET_STD(6, 0);                                            /* WAVE_FORMAT_QUERY */
    uint32_t out_ch = ch >= 2 ? 2 : 1;
    pthread_mutex_lock(&wave_mx);
    int k = -1;
    for (int i = 0; i < NSTREAM && k < 0; i++) if (waves[i].used && !waves[i].open && waves[i].out_rate == rate && waves[i].out_ch == out_ch) k = i;
    for (int i = 0; i < NSTREAM && k < 0; i++) if (!waves[i].used) k = i;
    for (int i = 0; i < NSTREAM && k < 0; i++) if (waves[i].used && !waves[i].open) k = i;   /* resample on an old stream */
    if (k < 0) { pthread_mutex_unlock(&wave_mx); RET_STD(6, 4); }           /* MMSYSERR_ALLOCATED */
    Wave *w = &waves[k];
    int need_stream = !w->used;
    w->rate = rate; w->ch = ch; w->bits = bits; w->flt = flt;
    w->cb = ARG(3); w->inst = ARG(4); w->flags = flags;
    w->qh = w->qn = 0; w->off = 0; w->played = 0; w->paused = 0; w->vol = 0xFFFFFFFFu; w->frac = 0; w->cbh = w->cbn = 0;
    if (need_stream) { w->used = 1; w->out_rate = rate; w->out_ch = out_ch; }
    w->rd = w->wr = 0; w->calm = 0;
    { const char *e = getenv("L4D2_AUDIO_EARLY"); w->early = e ? (uint32_t)atoi(e) : 60; if (w->early > 220) w->early = 220;   /* 0 = as Windows */
      uint32_t fsz = ch * (flt ? 4 : bits / 8); int own = !(flags & 0x70000) && w->early && !(fsz & (fsz - 1));
      if (own && !w->ring) w->ring = malloc(RING); else if (!own && w->ring) { free(w->ring); w->ring = 0; } }
    w->open = 1;
    pthread_mutex_unlock(&wave_mx);
    if (need_stream && !platform_audio_open(w->out_rate, w->out_ch, fills[k])) {
        host_log("waveOut: no audio output, buffers are consumed silently");
        pthread_t th; pthread_create(&th, 0, null_audio, (void *)(intptr_t)k); pthread_detach(th);
    }
    host_log("waveOutOpen: %u Hz, %u ch, %u bit%s -> stream %d", rate, ch, bits, flt ? " float" : "", k);
    M4(ARG(0)) = WAVE_BASE + (uint32_t)k;
    pthread_mutex_lock(&wave_mx); wave_notify(w, WOM_OPEN, 0); pthread_mutex_unlock(&wave_mx);
    RET_STD(6, 0);
}
static Wave *wave_of(uint32_t h) {
    if (h < WAVE_BASE || h >= WAVE_BASE + NSTREAM) return 0;
    Wave *w = &waves[h - WAVE_BASE];
    return w->open ? w : 0;
}
S(waveOutClose) {
    pthread_mutex_lock(&wave_mx);
    Wave *w = wave_of(ARG(0));
    if (!w) { pthread_mutex_unlock(&wave_mx); RET_STD(1, 5); }
    if (w->qn) { pthread_mutex_unlock(&wave_mx); RET_STD(1, 33); }          /* WAVERR_STILLPLAYING */
    wave_notify(w, WOM_CLOSE, 0);
    w->open = 0;
    pthread_mutex_unlock(&wave_mx);
    RET_STD(1, 0);
}
S(waveOutPrepareHeader) { if (!wave_of(ARG(0))) RET_STD(3, 5); M4(ARG(1) + 16) |= WHDR_PREPARED; M4(ARG(1) + 16) &= ~WHDR_DONE; RET_STD(3, 0); }
S(waveOutUnprepareHeader) {
    if (!wave_of(ARG(0))) RET_STD(3, 5);
    if (M4(ARG(1) + 16) & WHDR_INQUEUE) RET_STD(3, 33);
    M4(ARG(1) + 16) &= ~WHDR_PREPARED;
    RET_STD(3, 0);
}
S(waveOutWrite) {
    pthread_mutex_lock(&wave_mx);
    Wave *w = wave_of(ARG(0)); uint32_t hdr = ARG(1);
    if (!w) { pthread_mutex_unlock(&wave_mx); RET_STD(3, 5); }
    if (!(M4(hdr + 16) & WHDR_PREPARED)) { pthread_mutex_unlock(&wave_mx); RET_STD(3, 34); }   /* WAVERR_UNPREPARED */
    if (M4(hdr + 16) & WHDR_INQUEUE) { pthread_mutex_unlock(&wave_mx); RET_STD(3, 33); }
    if (w->qn >= 1024) { pthread_mutex_unlock(&wave_mx); RET_STD(3, 7); }
    M4(hdr + 16) = (M4(hdr + 16) & ~WHDR_DONE) | WHDR_INQUEUE;
    uint32_t len = M4(hdr + 4);
    if (w->ring && w->wr - w->rd + len <= RING) {
        uint32_t at = (uint32_t)(w->wr % RING), n1 = len < RING - at ? len : RING - at; memcpy(w->ring + at, GP(M4(hdr)), n1); memcpy(w->ring, GP(M4(hdr) + n1), len - n1); w->wr += len;
    }
    w->q[(w->qh + w->qn) % 1024] = hdr; w->qe[(w->qh + w->qn) % 1024] = w->wr; w->qn++;
    if (w->ring) ring_done(w);
    pthread_mutex_unlock(&wave_mx);
    RET_STD(3, 0);
}
S(waveOutReset) {
    pthread_mutex_lock(&wave_mx);
    Wave *w = wave_of(ARG(0));
    if (!w) { pthread_mutex_unlock(&wave_mx); RET_STD(1, 5); }
    while (w->qn) {
        uint32_t hdr = w->q[w->qh];
        M4(hdr + 16) = (M4(hdr + 16) & ~WHDR_INQUEUE) | WHDR_DONE;
        w->qh = (w->qh + 1) % 1024; w->qn--;
        wave_notify(w, WOM_DONE, hdr);
    }
    w->off = 0; w->played = 0; w->paused = 0; w->rd = w->wr = 0;
    pthread_mutex_unlock(&wave_mx);
    RET_STD(1, 0);
}
S(waveOutPause) { pthread_mutex_lock(&wave_mx); Wave *w = wave_of(ARG(0)); if (w) w->paused = 1; pthread_mutex_unlock(&wave_mx); RET_STD(1, w ? 0 : 5); }
S(waveOutRestart) { pthread_mutex_lock(&wave_mx); Wave *w = wave_of(ARG(0)); if (w) w->paused = 0; pthread_mutex_unlock(&wave_mx); RET_STD(1, w ? 0 : 5); }
/* waveOutGetPosition(hwo, MMTIME*, size): TIME_MS 1, TIME_SAMPLES 2, TIME_BYTES 4 */
S(waveOutGetPosition) {
    pthread_mutex_lock(&wave_mx);
    Wave *w = wave_of(ARG(0));
    if (!w) { pthread_mutex_unlock(&wave_mx); RET_STD(3, 5); }
    uint32_t fsz = w->ch * (w->flt ? 4 : w->bits / 8);
    uint64_t bytes = w->played, frames = bytes / fsz;
    uint32_t o = ARG(1), type = M4(o);
    if (type == 1) M4(o + 4) = (uint32_t)(frames * 1000 / w->rate);
    else if (type == 2) M4(o + 4) = (uint32_t)frames;
    else { M4(o) = 4; M4(o + 4) = (uint32_t)bytes; }
    pthread_mutex_unlock(&wave_mx);
    RET_STD(3, 0);
}
S(waveOutSetVolume) {
    uint32_t h = ARG(0);
    pthread_mutex_lock(&wave_mx);
    if (h < NSTREAM) { for (int i = 0; i < NSTREAM; i++) waves[i].vol = ARG(1); }            /* a device id: every stream */
    else { Wave *w = wave_of(h); if (w) w->vol = ARG(1); else { pthread_mutex_unlock(&wave_mx); RET_STD(2, 5); } }
    pthread_mutex_unlock(&wave_mx);
    RET_STD(2, 0);
}
S(waveOutGetVolume) {
    Wave *w = wave_of(ARG(0));
    if (ARG(1)) M4(ARG(1)) = w ? w->vol : 0xFFFFFFFFu;
    RET_STD(2, 0);
}
S(waveOutGetID) { if (!wave_of(ARG(0))) RET_STD(2, 5); if (ARG(1)) M4(ARG(1)) = 0; RET_STD(2, 0); }
S(waveOutMessage) { RET_STD(4, 8); }                                         /* MMSYSERR_NOTSUPPORTED */
S(waveOutGetErrorTextA) { if (ARG(1) && ARG(2)) snprintf(GP(ARG(1)), ARG(2), "WinMM error %u", ARG(0)); RET_STD(3, 0); }

/* ================= waveIn: no capture device ================= */
S(waveInGetNumDevs) { RET_STD(0, 0); }
S(waveInGetDevCapsA) { RET_STD(3, 2); }
S(waveInGetDevCapsW) { RET_STD(3, 2); }
S(waveInOpen) { if (ARG(0)) M4(ARG(0)) = 0; RET_STD(6, 2); }                 /* MMSYSERR_BADDEVICEID */
S(waveInClose) { RET_STD(1, 5); }
S(waveInPrepareHeader) { RET_STD(3, 5); }
S(waveInUnprepareHeader) { RET_STD(3, 5); }
S(waveInAddBuffer) { RET_STD(3, 5); }
S(waveInStart) { RET_STD(1, 5); }
S(waveInStop) { RET_STD(1, 5); }
S(waveInReset) { RET_STD(1, 5); }
S(waveInGetPosition) { RET_STD(3, 5); }

/* ================= mixer: none ================= */
S(mixerGetNumDevs) { RET_STD(0, 0); }
S(mixerOpen) { if (ARG(0)) M4(ARG(0)) = 0; RET_STD(5, 2); }
S(mixerClose) { RET_STD(1, 5); }
S(mixerGetDevCapsA) { RET_STD(3, 2); }
S(mixerGetLineInfoA) { RET_STD(3, 5); }
S(mixerGetLineControlsA) { RET_STD(3, 5); }
S(mixerGetControlDetailsA) { RET_STD(3, 5); }
S(mixerSetControlDetails) { RET_STD(3, 5); }

/* ================= joysticks: none plugged (pads are read with XInput) ================= */
S(joyGetNumDevs) { RET_STD(0, 16); }
S(joyGetDevCapsA) { RET_STD(3, ARG(0) < 16 ? 165 : 2); }                     /* JOYERR_PARMS */
S(joyGetDevCapsW) { RET_STD(3, ARG(0) < 16 ? 165 : 2); }
S(joyGetPosEx) { RET_STD(2, ARG(0) < 16 ? 167 : 165); }                      /* JOYERR_UNPLUGGED */
S(joyGetPos) { RET_STD(2, ARG(0) < 16 ? 167 : 165); }

/* ================= MCI: no devices ================= */
S(mciSendStringA) {
    char cmd[512] = ""; if (ARG(0)) win_ansi_to_utf8(GP(ARG(0)), cmd, sizeof cmd);
    static int said; if (said++ < 20) host_log("mciSendString(\"%s\"): no MCI devices", cmd);
    if (ARG(1) && ARG(2)) M1(ARG(1)) = 0;
    RET_STD(4, 263);                                                         /* MCIERR_INVALID_DEVICE_NAME */
}
S(mciSendStringW) { if (ARG(1) && ARG(2)) M2(ARG(1)) = 0; RET_STD(4, 263); }
S(mciSendCommandA) { RET_STD(4, 263); }
S(mciGetErrorStringA) { if (ARG(1) && ARG(2)) snprintf(GP(ARG(1)), ARG(2), "The specified device is not open or is not recognized by MCI."); RET_STD(3, 1); }

/* ================= PlaySound: one voice, 44.1 kHz stereo ================= */
static pthread_mutex_t ps_mx = PTHREAD_MUTEX_INITIALIZER;
static int16_t *ps_buf; static uint32_t ps_frames, ps_pos; static int ps_loop, ps_stream;
static void ps_fill(uint8_t *dst, uint32_t bytes) {
    int16_t *o = (int16_t *)dst; uint32_t n = bytes / 4;
    pthread_mutex_lock(&ps_mx);
    for (uint32_t i = 0; i < n; i++) {
        if (ps_buf && ps_pos >= ps_frames && ps_loop) ps_pos = 0;
        if (ps_buf && ps_pos < ps_frames) { o[2 * i] = ps_buf[2 * ps_pos]; o[2 * i + 1] = ps_buf[2 * ps_pos + 1]; ps_pos++; }
        else o[2 * i] = o[2 * i + 1] = 0;
    }
    pthread_mutex_unlock(&ps_mx);
}
/* RIFF/WAVE PCM -> 44.1 kHz stereo 16-bit; returns frames */
static int16_t *wav_decode(const uint8_t *d, uint32_t n, uint32_t *frames) {
    if (n < 12 || memcmp(d, "RIFF", 4) || memcmp(d + 8, "WAVE", 4)) return 0;
    uint32_t fmt = 0, data = 0, dlen = 0;
    for (uint32_t p = 12; p + 8 <= n; ) {
        uint32_t len; memcpy(&len, d + p + 4, 4);
        if (!memcmp(d + p, "fmt ", 4)) fmt = p + 8;
        if (!memcmp(d + p, "data", 4)) { data = p + 8; dlen = len; }
        p += 8 + len + (len & 1);
    }
    if (!fmt || !data) return 0;
    if (data + dlen > n) dlen = n - data;
    uint16_t tag, ch, bits; uint32_t rate;
    memcpy(&tag, d + fmt, 2); memcpy(&ch, d + fmt + 2, 2); memcpy(&rate, d + fmt + 4, 4); memcpy(&bits, d + fmt + 14, 2);
    if (tag != 1 || !ch || (bits != 8 && bits != 16) || rate < 1000) return 0;
    uint32_t fsz = ch * bits / 8, in_frames = dlen / fsz;
    uint32_t out = (uint32_t)((uint64_t)in_frames * 44100 / rate);
    int16_t *o = malloc((size_t)out * 4 + 4);
    for (uint32_t i = 0; i < out; i++) {
        uint32_t s = (uint32_t)((uint64_t)i * rate / 44100);
        const uint8_t *f = d + data + s * fsz;
        for (int k = 0; k < 2; k++) {
            int c2 = k < ch ? k : 0; int v;
            if (bits == 8) v = ((int)f[c2] - 128) << 8; else { int16_t t; memcpy(&t, f + 2 * c2, 2); v = t; }
            o[2 * i + k] = (int16_t)v;
        }
    }
    *frames = out;
    return o;
}
/* PlaySoundA(sound, module, flags): SND_ASYNC 1, NODEFAULT 2, MEMORY 4, LOOP 8, NOSTOP 0x10,
 * PURGE 0x40, ALIAS 0x10000, FILENAME 0x20000, RESOURCE 0x40004 */
static int play_sound(uint32_t snd, uint32_t mod, uint32_t flags, int wide) {
    if (!snd) { pthread_mutex_lock(&ps_mx); free(ps_buf); ps_buf = 0; pthread_mutex_unlock(&ps_mx); return 1; }
    uint8_t *data = 0; uint32_t n = 0; int own = 0;
    if ((flags & 0x40004) == 0x40004) {                     /* a "WAVE" resource */
        uint32_t type = g_malloc(10); utf8_to_gw("WAVE", GP(type), 5);
        uint32_t name = snd;
        if (!wide && snd >= 0x10000) { name = g_malloc(520); char t[256]; win_ansi_to_utf8(GP(snd), t, sizeof t); utf8_to_gw(t, GP(name), 260); }
        uint32_t r = win_find_resource(mod, name, type);
        if (name != snd) g_free(name);
        g_free(type);
        if (!r) return 0;
        data = GP((mod ? mod : G_IMAGE) + M4(r)); n = M4(r + 4);
    } else if (flags & 4) {
        data = GP(snd); memcpy(&n, data + 4, 4); n += 8;
    } else {
        char name[1024];
        if (wide) gw_to_utf8(GP(snd), name, sizeof name); else win_ansi_to_utf8(GP(snd), name, sizeof name);
        if (flags & 0x10000 || !strchr(name, '.')) { static int said; if (said++ < 10) host_log("PlaySound(\"%s\"): system sound, silent", name); return 1; }
        char hp[1200]; win_host_path_a(name, hp, sizeof hp);
        FILE *f = fopen(hp, "rb");
        if (!f) { if (flags & 2) return 0; return 1; }
        fseek(f, 0, SEEK_END); long len = ftell(f); fseek(f, 0, SEEK_SET);
        if (len <= 0 || len > (64 << 20)) { fclose(f); return 0; }
        data = malloc((size_t)len); n = (uint32_t)fread(data, 1, (size_t)len, f); fclose(f); own = 1;
    }
    uint32_t frames = 0;
    int16_t *pcm = wav_decode(data, n, &frames);
    if (own) free(data);
    if (!pcm) return 0;
    pthread_mutex_lock(&ps_mx);
    if ((flags & 0x10) && ps_buf && ps_pos < ps_frames) { pthread_mutex_unlock(&ps_mx); free(pcm); return 0; }
    free(ps_buf); ps_buf = pcm; ps_frames = frames; ps_pos = 0; ps_loop = (flags & 8) != 0;
    int start = !ps_stream; ps_stream = 1;
    pthread_mutex_unlock(&ps_mx);
    if (start && !platform_audio_open(44100, 2, ps_fill)) host_log("PlaySound: no audio output");
    if (!(flags & 1) && !(flags & 8)) {                     /* synchronous: wait until it played */
        uint64_t ms = (uint64_t)frames * 1000 / 44100;
        struct timespec ts = { (time_t)(ms / 1000), (long)(ms % 1000) * 1000000L }; nanosleep(&ts, 0);
    }
    return 1;
}
S(PlaySoundA) { RET_STD(3, play_sound(ARG(0), ARG(1), ARG(2), 0)); }
S(PlaySoundW) { RET_STD(3, play_sound(ARG(0), ARG(1), ARG(2), 1)); }
S(sndPlaySoundA) { RET_STD(2, play_sound(ARG(0), 0, ARG(1), 0)); }

const ShimEnt shims_win_mm[] = {
    E(timeGetTime), E(timeBeginPeriod), E(timeEndPeriod), E(timeGetDevCaps), E(timeGetSystemTime), E(timeSetEvent), E(timeKillEvent),
    E(waveOutGetNumDevs), E(waveOutGetDevCapsA), E(waveOutGetDevCapsW), E(waveOutOpen), E(waveOutClose), E(waveOutPrepareHeader),
    E(waveOutUnprepareHeader), E(waveOutWrite), E(waveOutReset), E(waveOutPause), E(waveOutRestart), E(waveOutGetPosition),
    E(waveOutSetVolume), E(waveOutGetVolume), E(waveOutGetID), E(waveOutMessage), E(waveOutGetErrorTextA),
    E(waveInGetNumDevs), E(waveInGetDevCapsA), E(waveInGetDevCapsW), E(waveInOpen), E(waveInClose), E(waveInPrepareHeader),
    E(waveInUnprepareHeader), E(waveInAddBuffer), E(waveInStart), E(waveInStop), E(waveInReset), E(waveInGetPosition),
    E(mixerGetNumDevs), E(mixerOpen), E(mixerClose), E(mixerGetDevCapsA), E(mixerGetLineInfoA), E(mixerGetLineControlsA),
    E(mixerGetControlDetailsA), E(mixerSetControlDetails),
    E(joyGetNumDevs), E(joyGetDevCapsA), E(joyGetDevCapsW), E(joyGetPosEx), E(joyGetPos),
    E(mciSendStringA), E(mciSendStringW), E(mciSendCommandA), E(mciGetErrorStringA),
    E(PlaySoundA), E(PlaySoundW), E(sndPlaySoundA),
    { 0, 0, 0 }
};
