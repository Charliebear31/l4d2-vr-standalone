/* The mod's run-time code patches, in translated code.
 *
 * L4D2VR detours game functions with MinHook: it writes a 5-byte `E9 rel32` over a function's
 * entry (or, for a function too short, `EB F9` at the entry and `E9 rel32` in the 5 bytes before
 * it) and calls the original through a trampoline: the copied first instructions, then `E9` back
 * into the function. Every write is followed by FlushInstructionCache, so that is where we look.
 *
 * Translated code never reads its own bytes, so:
 *  - every function is generated with a detour slot (pc2c --hookable: f_X checks hk_X, which
 *    holds the guest address of the detour, else runs f_X_orig);
 *  - a call into a trampoline (an address no table knows) is mapped back to f_X_orig;
 *  - a write that is not at a function entry is an immediate patch: it is logged as
 *    "code patch" and tools\find-code-patches.py turns those lines into patched\<name>.txt, which
 *    makes pc2c read that immediate from the (patched) guest bytes. */
#include "host.h"
#include <stdlib.h>
#include <pthread.h>
#include <math.h>
#include "hooks_gen.h"

typedef struct { uint32_t addr; const HookEnt *e; } HEnt;
static HEnt *hmap; static uint32_t hmask;
/* the first 16 bytes of every function entry as loaded (relocated, before any detour): a
 * trampoline that copied a whole short function (ends in RET, so no jump back) is matched by them */
static uint8_t (*orig16)[16]; static uint8_t *have16;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
extern void (*g_flush_icache_hook)(uint32_t addr, uint32_t size);

static uint32_t hh(uint32_t a) { return (a * 2654435761u) & hmask; }
static void build(void) {
    unsigned n = 0;
    for (int i = 0; g_hook_tables[i].name; i++) n += *g_hook_tables[i].n;
    unsigned cap = 1024; while (cap < n * 2) cap <<= 1;
    hmap = calloc(cap, sizeof *hmap); hmask = cap - 1;
    orig16 = calloc(cap, sizeof *orig16); have16 = calloc(cap, 1);
    for (int i = 0; g_hook_tables[i].name; i++)
        for (unsigned k = 0; k < *g_hook_tables[i].n; k++) {
            const HookEnt *e = &g_hook_tables[i].t[k];
            uint32_t h = hh(e->addr);
            while (hmap[h].e) h = (h + 1) & hmask;
            hmap[h].addr = e->addr; hmap[h].e = e;
        }
    host_log("hooks: %u functions can be detoured", n);
}
static const HookEnt *ent_at(uint32_t a) {
    if (!hmap) return NULL;
    for (uint32_t h = hh(a); hmap[h].e; h = (h + 1) & hmask) if (hmap[h].addr == a) return hmap[h].e;
    return NULL;
}
static uint32_t rel32_dest(uint32_t at) { return at + 5 + M4(at + 1); }

/* what the bytes at a function entry now say: 0 = run the translated body */
static uint32_t detour_of(uint32_t e) {
    if (M1(e) == 0xE9) return rel32_dest(e);
    if (M1(e) == 0xEB && M1(e + 1) == 0xF9 && M1(e - 5) == 0xE9) return rel32_dest(e - 5);
    return 0;
}

/* The resolution setting: changing it in the game froze it. A change while the engine
 * draws on its second thread (mat_queue_mode 2) never finished: main thread waiting for the render thread, which waited on a
 * lock. In the headset the setting changes nothing you see (the eye size is the app's), so the engine's mat_setvideomode
 * command (engine.dll of Steam build 26770911, +0xe14b0) is detoured to an empty function. L4D2_RESLOCK=0 = off. */
#define RV_MAGIC 0xFEED0001u                 /* the client RenderView's detour: the host first, then the mod (rv_mod) */
static uint32_t rv_mod; static float rv_eye[3]; static int rv_have, rv_over;
static int is_renderview(uint32_t a);
static void res_lock(void) {
    static int done;
    if (done) return;
    { const char *e = getenv("L4D2_RESLOCK"); if (e && !atoi(e)) { done = 1; return; } }
    uint32_t base = mod_get_handle("engine.dll");
    if (!base) return;
    done = 1;
    const HookEnt *cmd = ent_at(base + 0xe14b0), *ret = NULL; uint32_t at = 0;
    for (uint32_t a = base + 0x1010; a < base + 0x300000 && !ret; a += 16)
        if (M1(a) == 0xC3 && M1(a + 1) == 0xCC && M1(a - 1) == 0xCC && (ret = ent_at(a))) at = a;   /* a bare `ret` */
    if (!cmd || !ret || M1(base + 0xe14b0) != 0x55) { host_log("hooks: resolution lock not set (command %d, empty function %d)", !!cmd, !!ret); return; }
    __atomic_store_n(cmd->hook, at, __ATOMIC_RELEASE);
    host_log("hooks: resolution changes are ignored (mat_setvideomode -> %08x)", at);
}

/* tools/hookset.py takes the detour check out of every function the mod does not detour */
#if __has_include("hookset.h")
#include "hookset.h"
static int in_hookset(uint32_t a) { for (unsigned i = 0; i < sizeof g_hookset / sizeof *g_hookset; i++) if (g_hookset[i] == a) return 1; return 0; }
#else
static int in_hookset(uint32_t a) { (void)a; return 1; }
#endif
static void flushed(uint32_t addr, uint32_t size) {
    res_lock();
    if (size > 4096) size = 4096;
    pthread_mutex_lock(&lock);
    int found = 0;
    for (uint32_t i = 0; i < size + 5; i++) {
        uint32_t e = addr + i;
        const HookEnt *he = ent_at(e);
        if (!he) continue;
        /* past the range: only the hot-patch form (long jump in the 5 bytes before the entry) */
        if (i >= size && !(M1(e) == 0xEB && M1(e + 1) == 0xF9)) continue;
        found = 1;
        uint32_t d = detour_of(e), was = __atomic_load_n(he->hook, __ATOMIC_RELAXED);
        if (d && is_renderview(e)) { rv_mod = d; d = RV_MAGIC; }
        if (d == was) continue;
        __atomic_store_n(he->hook, d, __ATOMIC_RELEASE);
        if (d && !in_hookset(e)) host_log("hooks: ERROR %08x is detoured but was built with no check (tools/hookset.py)", e);
        if (d) host_log("hooks: %08x detoured to %08x", e, d);
        else host_log("hooks: %08x restored", e);
    }
    if (!found) {
        char hex[3 * 16 + 1] = ""; uint32_t n = size < 16 ? size : 16;
        for (uint32_t i = 0; i < n; i++) snprintf(hex + 3 * i, 4, "%02x ", M1(addr + i));
        if (size == 5 && M1(addr) == 0xE9)
            host_log("hooks: detour at %08x is not a translated function entry (add it with AddEntries) -> %08x", addr, rel32_dest(addr));
        else
            host_log("code patch: %08x size %u bytes %s", addr, size, hex);
    }
    pthread_mutex_unlock(&lock);
}

/* trampolines: guest address -> original body */
typedef struct { uint32_t t; GenFn fn; int view; } Tramp;
/* the client's CViewRender::RenderView(CViewSetup&, CViewSetup& hud, flags, what): its camera goes to the headset's
 * movement map (vr_xr_android.c). Known by the mod's own signature, offsets.h "RenderView" */
void __attribute__((weak)) vrb_ws_view(int w, int h, const float *cam);
static int is_renderview(uint32_t a) {
    if (!have16) return 0;
    for (uint32_t h = hh(a); hmap[h].e; h = (h + 1) & hmask) if (hmap[h].addr == a) {
        const uint8_t *b = orig16[h];
        return have16[h] && b[0] == 0x55 && b[1] == 0x8B && b[2] == 0xEC && b[3] == 0x81 && b[4] == 0xEC && b[9] == 0x53 && b[10] == 0x56 && b[11] == 0x57 && b[12] == 0x8B && b[13] == 0xD9;
    }
    return 0;
}
static Tramp tramps[1024]; static unsigned ntramps;
/* lock-free cache trampoline address -> tramps[] index (only added to, under lock): every call
 * the mod makes to an original goes through hooks_call_unknown, on the main and render threads */
#define TC_N 4096u
static uint32_t tc_key[TC_N]; static uint16_t tc_idx[TC_N];
static uint32_t tc_hash(uint32_t t) { return (t * 2654435761u) >> 20; }
static void tc_add(uint32_t t, unsigned idx) {
    for (uint32_t k = tc_hash(t);; k = (k + 1) & (TC_N - 1)) {
        uint32_t key = tc_key[k];
        if (key == t) return;
        if (!key) { tc_idx[k] = (uint16_t)idx; __atomic_store_n(&tc_key[k], t, __ATOMIC_RELEASE); return; }
    }
}
static const Tramp *tc_find(uint32_t t) {
    for (uint32_t k = tc_hash(t);; k = (k + 1) & (TC_N - 1)) {
        uint32_t key = __atomic_load_n(&tc_key[k], __ATOMIC_ACQUIRE);
        if (!key) return NULL;
        if (key == t) return &tramps[tc_idx[k]];
    }
}
static GenFn tramp_lookup(uint32_t t) {
    for (unsigned i = 0; i < ntramps; i++) if (tramps[i].t == t) return tramps[i].fn;
    const HookEnt *he = NULL;
    /* hot-patch form: the trampoline is the entry + 2 (after the 2-byte `mov edi,edi`) */
    if ((he = ent_at(t - 2)) && M1(t - 2) == 0xEB) goto hit;
    he = NULL;
    /* MinHook trampolines sit in 32-byte slots; the jump back is inside the trampoline's own slot.
     * (client GetModel 0x258424e0 is MOV EAX,[ECX+0x5c]; RET: copied whole, no jump back; the old
     * 64-byte scan found the next slot's jump and ran ShouldDraw 0x25a53140 for every GetModel.) */
    uint32_t lim = 32 - (t & 31);
    for (uint32_t i = 0; i < lim && !he; i++) {
        if (M1(t + i) != 0xE9) continue;
        uint32_t d = rel32_dest(t + i);
        /* the jump back lands a few bytes into a detoured function */
        for (uint32_t e = d - 1; e + i + 16 >= d && e < d; e--) {
            const HookEnt *x = ent_at(e);
            if (x && __atomic_load_n(x->hook, __ATOMIC_RELAXED)) { he = x; break; }
        }
    }
    if (!he && have16) {
        /* no jump back: a whole copied function. The detoured entry whose loaded bytes equal the
         * trampoline up to and including their first RET (C3, or C2 imm16) */
        unsigned best = 0;
        for (uint32_t h = 0; h <= hmask; h++) {
            const HookEnt *x = hmap[h].e;
            if (!x || !have16[h] || !__atomic_load_n(x->hook, __ATOMIC_RELAXED)) continue;
            unsigned k = 0;
            for (unsigned j = 0; j < 16; j++) if (orig16[h][j] == 0xC3 || orig16[h][j] == 0xC2) { k = j + (orig16[h][j] == 0xC2 ? 3 : 1); break; }
            if (!k || k > 16 || k <= best) continue;
            if (!memcmp(GP(t), orig16[h], k)) { best = k; he = x; }
        }
    }
    if (!he) return NULL;
hit:
    if (ntramps < 1024) { tramps[ntramps].t = t; tramps[ntramps].view = is_renderview(he->addr); if (tramps[ntramps].view) host_log("hooks: %08x is the game's RenderView", he->addr); tramps[ntramps].fn = he->orig; tc_add(t, ntramps); ntramps++; }
    host_log("hooks: trampoline %08x = original %08x", t, he->addr);
    return he->orig;
}
/* Teammate outlines in both eyes (2026-12-17). The client's outline code (client.dll 0x10275230) marks a player's shape in
 * the stencil only if that player was not drawn yet in this frame (player + 0x1bac == gpGlobals->framecount, 0x10252750).
 * The left eye's own marking counts as "drawn", so the right eye (same frame) marked nothing and showed no outline.
 * Before each eye's RenderView the "drawn this frame" stamp of every player is set back; the eye's scene sets it again
 * for the players it really draws. Offsets are for the client.dll of Steam build 26770911. L4D2_GLOWFIX=0 = off. */
static void glow_per_eye(void) {
    static int on = -1; static uint32_t base, said;
    if (on < 0) { const char *e = getenv("L4D2_GLOWFIX"); on = !(e && !atoi(e)); }
    if (!on) return;
    if (!base) base = mod_get_handle("client.dll");
    if (!base) return;
    uint32_t gl = M4(base + 0x6c49a8), el = M4(base + 0x6c50a8);   /* gpGlobals, the entity list */
    if (gl < 0x10000 || el < 0x10000) return;
    uint32_t fc = M4(gl + 4), n = M4(gl + 0x14), hit = 0;
    if (n > 32) n = 32;
    for (uint32_t i = 1; i <= n; i++) {
        uint32_t ent = M4(el + i * 0x10 + 4);
        if (ent < 0x10000) continue;
        if (M4(ent + 0x1bac) == fc) { M4(ent + 0x1bac) = fc - 1; hit++; }
    }
    if (hit && !said) { said = 1; host_log("hooks: outline fix active (players' drawn-this-frame stamp is set back before each eye)"); }
}
/* Smooth intro cameras (keep the intro, smooth its end). Map intros (c1m1: point_viewcontrol_survivor on a
 * flying animation) end with the camera covering the last ~6 m into the player's eyes in ~0.5 s while turning; at the
 * headset's frame rate that reads as a cut. While any player has a view entity (+0x142c m_hViewEntity, as the mod reads
 * it) and for 3 s after, the eye cameras the mod hands to RenderView glide: per frame one reference (the first eye's
 * origin and yaw) eases toward where the game puts it (time constant 0.25 s), and every eye of that frame gets the
 * same shift and turn about it. Jumps over 1200 units (30 m: the camera's start far away) snap. L4D2_CAMSMOOTH=0 = off */
static float cs_s[3], cs_sy;                 /* smoothed reference: position, yaw */
static float cs_d[3], cs_dy, cs_ref[3];      /* this frame's shift, turn, raw reference */
static uint32_t cs_frame; static int cs_have, cs_act; static float cs_last_rt, cs_until;
float __attribute__((weak)) vr_last_head_yaw(void);
static float wrap180(float a) { while (a > 180) a -= 360; while (a < -180) a += 360; return a; }
/* The mod keeps drawing from the player's eyes for about the first 10 s of a map's intro camera: the game already asks for the flying camera then. So the view the game asks
 * for is noted before the mod's RenderView runs, and while a player looks through a view entity and the mod's eye is more
 * than 90 units from it, the eyes go where the game asks. */
static void cam_smooth(uint32_t vs) {
    static int on = -1; static uint32_t base;
    if (on < 0) { const char *e = getenv("L4D2_CAMSMOOTH"); on = !(e && !atoi(e)); }
    if (!on) return;
    if (!base) base = mod_get_handle("client.dll");
    if (!base) return;
    uint32_t gl = M4(base + 0x6c49a8), el = M4(base + 0x6c50a8);
    if (gl < 0x10000 || el < 0x10000) return;
    float rt; memcpy(&rt, GP(gl), 4); uint32_t fc = M4(gl + 4);
    /* the eye's yaw = camera/body yaw + head yaw: only the first part glides (head turning stays instant).
     * L4D2_CS_SIGN=-1 if the mod turned out to add the head yaw the other way round */
    static float sg = 0; if (!sg) { const char *e = getenv("L4D2_CS_SIGN"); sg = e && atof(e) < 0 ? -1.0f : 1.0f; }
    float hy = vr_last_head_yaw ? sg * vr_last_head_yaw() : 0;
    float o[3], a[3]; memcpy(o, GP(vs + 0x3C), 12); memcpy(a, GP(vs + 0x48), 12);
    if (fc != cs_frame) {                                          /* first eye of a new frame */
        cs_frame = fc;
        uint32_t n = M4(gl + 0x14); if (n > 32) n = 32;
        int ve = 0;
        for (uint32_t i = 1; i <= n && !ve; i++) {
            uint32_t ent = M4(el + i * 0x10 + 4);
            if (ent < 0x10000) continue;
            uint32_t h = M4(ent + 0x142c);
            if (h && h != 0xFFFFFFFFu) ve = 1;
        }
        {
            float ex = rv_eye[0] - o[0], ey = rv_eye[1] - o[1], ez = rv_eye[2] - o[2];
            int over = ve && rv_have && ex * ex + ey * ey + ez * ez > 90.0f * 90.0f;
            if (over != rv_over) { rv_over = over; host_log("hooks: intro camera: %s", over ? "the mod draws from the player, shown from the game's camera" : "the mod follows the game's camera"); }
        }
        const float *goal = rv_over ? rv_eye : o;
        if (ve) { if (!cs_act) host_log("hooks: intro camera: view glides"); cs_act = 1; cs_until = rt + 3.0f; }
        float dt = cs_have ? rt - cs_last_rt : 0; cs_last_rt = rt;
        float dist = cs_have ? sqrtf((goal[0] - cs_s[0]) * (goal[0] - cs_s[0]) + (goal[1] - cs_s[1]) * (goal[1] - cs_s[1]) + (goal[2] - cs_s[2]) * (goal[2] - cs_s[2])) : 0;
        int glide = cs_act && rt < cs_until && cs_have && dt > 0 && dt < 0.5f && dist < 1200;
        float by = wrap180(a[1] - hy);                             /* camera/body yaw without the head */
        static int lg = -1; static float lg_t; if (lg < 0) lg = getenv("L4D2_CSLOG") != NULL;
        if (lg && rt - lg_t > 0.5f) { lg_t = rt; host_log("camsmooth: eye yaw %.1f head yaw %.1f -> body yaw %.1f, glide %d, eye at %.0f %.0f %.0f, time %.1f", a[1], hy, by, glide, o[0], o[1], o[2], rt); }
        if (!glide) { memcpy(cs_s, goal, 12); cs_sy = by; cs_have = 1; }
        else {
            float k = 1.0f - expf(-dt / 0.25f);
            for (int j = 0; j < 3; j++) cs_s[j] += (goal[j] - cs_s[j]) * k;
            cs_sy = wrap180(cs_sy + wrap180(by - cs_sy) * k);
        }
        memcpy(cs_ref, o, 12);
        for (int j = 0; j < 3; j++) cs_d[j] = cs_s[j] - o[j];
        cs_dy = wrap180(cs_sy - by);
        /* over: 3 s after the last view entity, or as soon as the glide has caught up once the camera is gone */
        if (cs_act && !ve && (rt >= cs_until || (fabsf(cs_d[0]) + fabsf(cs_d[1]) + fabsf(cs_d[2]) < 1.0f && fabsf(cs_dy) < 0.5f))) { cs_act = 0; host_log("hooks: intro camera over"); }
    }
    if (!cs_act || (fabsf(cs_d[0]) + fabsf(cs_d[1]) + fabsf(cs_d[2]) < 0.05f && fabsf(cs_dy) < 0.05f)) return;
    /* this eye: turn its offset from the reference by the yaw difference, then shift */
    float r = cs_dy * 3.14159265f / 180.0f, cr = cosf(r), sr = sinf(r);
    float px = o[0] - cs_ref[0], py = o[1] - cs_ref[1];
    float no[3] = { cs_ref[0] + cs_d[0] + px * cr - py * sr, cs_ref[1] + cs_d[1] + px * sr + py * cr, o[2] + cs_d[2] };
    a[1] = wrap180(a[1] + cs_dy);
    memcpy(GP(vs + 0x3C), no, 12); memcpy(GP(vs + 0x48), a, 12);
}
int hooks_call_unknown(Cpu *c, uint32_t target) {
    GenFn f; int view = 0;
    if (target == RV_MAGIC) {
        uint32_t vs = M4(R4(0x10) + 4);
        if (vs > 0x10000) { memcpy(rv_eye, GP(vs + 0x3C), 12); rv_have = 1; }
        call_ind(c, rv_mod);
        return 1;
    }
    const Tramp *tr = tc_find(target);
    if (tr) { f = tr->fn; view = tr->view; }
    else {
        pthread_mutex_lock(&lock);
        f = hmap ? tramp_lookup(target) : NULL;
        if (f) for (unsigned i = 0; i < ntramps; i++) if (tramps[i].t == target) { view = tramps[i].view; break; }
        pthread_mutex_unlock(&lock);
    }
    if (!f) return 0;
    if (view) { uint32_t vs0 = M4(R4(0x10) + 4); if (vs0 > 0x10000) cam_smooth(vs0); glow_per_eye(); }
    if (view && vrb_ws_view) {
        uint32_t vs = M4(R4(0x10) + 4);   /* [esp+4] */
        if (vs > 0x10000) { float cam[9]; memcpy(cam, GP(vs + 0x3C), 24); memcpy(cam + 6, GP(vs + 0x54), 8); memcpy(cam + 8, GP(vs + 0x34), 4); float as; memcpy(&as, GP(vs + 0x64), 4); float v[10]; memcpy(v, cam, 36); v[9] = as; vrb_ws_view((int)M4(vs + 0x10), (int)M4(vs + 0x18), v); }
    }
    f(c);
    return 1;
}

/* modules.c, after a module is relocated and before its DllMain: keep its entries' first bytes */
void hooks_snapshot(uint32_t lo, uint32_t hi) {
    if (!hmap) return;
    unsigned n = 0;
    for (uint32_t h = 0; h <= hmask; h++)
        if (hmap[h].e && hmap[h].addr >= lo && hmap[h].addr + 16 <= hi) { memcpy(orig16[h], GP(hmap[h].addr), 16); have16[h] = 1; n++; }
    (void)n;
}

void hooks_init(void) {
    build();
    g_flush_icache_hook = flushed;
}
