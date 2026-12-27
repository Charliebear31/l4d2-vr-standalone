/* Small DLLs: steam_api (old stand-in), XInput, and the Bink frame hooks.
 * The Windows DLLs (ADVAPI32, OLE32, SHELL32, IMM32, WINMM, GDI32, USER32) are in shims_win_*.c and shims_user.c. */
#include <time.h>
#include "shim.h"

/* BinkDoFrameAsync(bink, thread1, thread2) / BinkDoFrameAsyncWait(bink, us): the frame is
 * decoded right away by BinkDoFrame on this thread (loader.c binds the game's imports here) */
uint32_t g_bink_doframe;
/* when the last video frame was decoded: a cutscene video is on screen, so the frame is a flat
 * picture, not the 3D world (fp_camera.c fp_frame_begin; the Quest shows it on a big screen) */
volatile uint64_t g_bink_last_ns;
void bink_doframe_async(Cpu *c) { g_bink_last_ns = host_time_ns(); guest_call(c, g_bink_doframe, 1, ARG(0)); RET_STD(3, 1); }
void bink_doframe_async_wait(Cpu *c) { RET_STD(2, 1); }
/* BinkDoFrame(bink): the game's own decode call, passed on (loader.c binds it here to see videos play) */
uint32_t g_bink_doframe_real;
void bink_doframe_seen(Cpu *c) {
    uint64_t now = host_time_ns();
    if (now - g_bink_last_ns > 1000000000ull) { extern volatile unsigned long long g_frames; host_log("bink: video frames start (frame %llu, bink %08x)", g_frames, ARG(0)); }
    g_bink_last_ns = now; uint32_t r = guest_call(c, g_bink_doframe_real, 1, ARG(0)); RET_STD(1, r); }
void bink_should_skip(Cpu *c) { RET_STD(1, 0); }

#define S(dll, name) static void shim_##dll##_##name(Cpu *c)
#define E(dll, name) { #dll, #name, shim_##dll##_##name }

/* FGM_GAMEPAD / FGM_KEYBOARD: whether the player uses a pad (kept for the platform layers) */
int host_pad_mode(void) {
#ifdef __ANDROID__
    return !getenv("FGM_KEYBOARD");
#else
    return getenv("FGM_GAMEPAD") != 0;
#endif
}

/* ---- Steam: a stand-in that says "running, offline". The interface getters return objects
 * whose virtual methods are filled in as the game turns out to call them; an unwritten one
 * stops the run naming its slot (ISteamX!slotN = Nth virtual function of that interface).
 * Methods are thiscall: `this` in ECX, arguments on the stack, the method pops them. ---- */
#define RET_THIS(n, v) RET_STD(n, v)
static uint32_t fake_iface(const char *name, int nslots, const Shim *known) {
    uint32_t obj = g_malloc(8), vt = g_malloc(4 * (uint32_t)nslots);
    for (int i = 0; i < nslots; i++) {
        char m[24]; snprintf(m, sizeof m, "slot%d", i);
        M4(vt + 4 * (uint32_t)i) = stub_new(name, m, known ? known[i] : 0);
    }
    M4(obj) = vt; M4(obj + 4) = 0;
    return obj;
}
static uint32_t steam_utils, steam_stats, steam_apps;

S(STEAM_API, SteamAPI_Init) { RET_CDECL(1); }
S(STEAM_API, SteamAPI_Shutdown) { RET_CDECL(0); }
S(STEAM_API, SteamAPI_RestartAppIfNecessary) { RET_CDECL(0); }
/* Steam callbacks: the game registers CCallback objects (vtable: Run(param, bIOFailure, hCall),
 * Run(param), GetCallbackSizeBytes; +8 = callback id). Steam answers requests like
 * RequestCurrentStats with a callback during SteamAPI_RunCallbacks; the stand-in does the same:
 * results are queued by the request and delivered to every object registered for that id. */
#define CB_MAX 32
static struct { uint32_t obj; int id; } cbs[CB_MAX]; static int ncbs;
static struct { int id; uint8_t data[160]; uint32_t size; } cbq[16]; static int ncbq;
static pthread_mutex_t cbmx = PTHREAD_MUTEX_INITIALIZER;
#define FG_APPID 214230u
#define FAKE_STEAMID 0x0110000100000001ull
static void cb_queue(int id, const void *data, uint32_t size) {
    pthread_mutex_lock(&cbmx);
    if (ncbq < 16) { cbq[ncbq].id = id; memcpy(cbq[ncbq].data, data, size); cbq[ncbq].size = size; ncbq++; }
    pthread_mutex_unlock(&cbmx);
}
static void cb_stats_received(void) {      /* UserStatsReceived_t: gameID, EResult, CSteamID (24 bytes) */
    uint8_t d[24] = { 0 }; uint64_t gid = FG_APPID, sid = FAKE_STEAMID; uint32_t ok = 1;
    memcpy(d, &gid, 8); memcpy(d + 8, &ok, 4); memcpy(d + 16, &sid, 8);
    cb_queue(1101, d, 24);
}
static void cb_stats_stored(void) {        /* UserStatsStored_t: gameID, EResult */
    uint8_t d[16] = { 0 }; uint64_t gid = FG_APPID; uint32_t ok = 1;
    memcpy(d, &gid, 8); memcpy(d + 8, &ok, 4);
    cb_queue(1102, d, 16);
}
S(STEAM_API, SteamAPI_RegisterCallback) {   /* (CCallbackBase *cb, int id) */
    uint32_t cb = ARG(0); int id = (int)ARG(1);
    pthread_mutex_lock(&cbmx);
    if (ncbs < CB_MAX) { cbs[ncbs].obj = cb; cbs[ncbs].id = id; ncbs++; }
    pthread_mutex_unlock(&cbmx);
    host_log("Steam: callback %d registered (object %08x)", id, cb);
    RET_CDECL(0);
}
S(STEAM_API, SteamAPI_UnregisterCallback) {
    pthread_mutex_lock(&cbmx);
    for (int i = 0; i < ncbs; i++) if (cbs[i].obj == ARG(0)) { cbs[i] = cbs[--ncbs]; break; }
    pthread_mutex_unlock(&cbmx);
    RET_CDECL(0);
}
S(STEAM_API, SteamAPI_RunCallbacks) {
    for (;;) {
        pthread_mutex_lock(&cbmx);
        if (!ncbq) { pthread_mutex_unlock(&cbmx); break; }
        int id = cbq[0].id; uint32_t size = cbq[0].size; uint8_t data[160]; memcpy(data, cbq[0].data, size);
        memmove(&cbq[0], &cbq[1], (size_t)(--ncbq) * sizeof cbq[0]);
        uint32_t objs[CB_MAX]; int n = 0;
        for (int i = 0; i < ncbs; i++) if (cbs[i].id == id) objs[n++] = cbs[i].obj;
        pthread_mutex_unlock(&cbmx);
        uint32_t param = g_malloc(size);
        memcpy(GP(param), data, size);
        for (int i = 0; i < n; i++) {
            host_log("Steam: callback %d delivered to %08x", id, objs[i]);
            R4(0x4) = objs[i];                                  /* ECX = this */
            guest_call(c, M4(M4(objs[i]) + 4), 1, param);       /* Run(void *param) */
        }
        g_free(param);
    }
    RET_CDECL(0);
}
S(STEAM_API, SteamAPI_WriteMiniDump) { RET_CDECL(0); }
S(STEAM_API, SteamAPI_SetMiniDumpComment) { RET_CDECL(0); }
/* ISteamUserStats (Steamworks 2012 layout; MSVC puts overloads in reverse order, so the
 * float/int pairs may be swapped, which does not matter here: every read says "no data").
 * Achievements are not kept anywhere yet; unlocking one just succeeds. */
static void us_request(Cpu *c)   { cb_stats_received(); RET_THIS(0, 1); }   /* RequestCurrentStats() */
static void us_get2(Cpu *c)      { RET_THIS(2, 0); }   /* GetStat(name, out) */
static void us_set2(Cpu *c)      { RET_THIS(2, 1); }   /* SetStat(name, value) */
static void us_avgrate(Cpu *c)   { RET_THIS(4, 1); }   /* UpdateAvgRateStat(name, float, double) */
static void us_getach(Cpu *c)    { if (ARG(1)) M1(ARG(1)) = 0; RET_THIS(2, 1); }   /* GetAchievement(name, bool*) */
static void us_setach(Cpu *c)    { host_log("achievement unlocked: %s", (char *)GP(ARG(0))); RET_THIS(1, 1); }
static void us_clearach(Cpu *c)  { RET_THIS(1, 1); }
static void us_getachtime(Cpu *c){ if (ARG(1)) M1(ARG(1)) = 0; if (ARG(2)) M4(ARG(2)) = 0; RET_THIS(3, 1); }
static void us_store(Cpu *c)     { cb_stats_stored(); RET_THIS(0, 1); }   /* StoreStats() */
static void us_icon(Cpu *c)      { RET_THIS(1, 0); }   /* GetAchievementIcon(name) */
static void us_attr(Cpu *c)      { static uint32_t empty; if (!empty) { empty = g_malloc(4); M4(empty) = 0; } RET_THIS(2, empty); }
static void us_progress(Cpu *c)  { RET_THIS(3, 1); }   /* IndicateAchievementProgress(name, cur, max) */
static const Shim user_stats_slots[48] = {
    us_request, us_get2, us_get2, us_set2, us_set2, us_avgrate, us_getach, us_setach, us_clearach,
    us_getachtime, us_store, us_icon, us_attr, us_progress,
};
/* ISteamApps. Ownership: the base game (214230) only. A DLC check for another app id is
 * logged and answered "not owned", so no paid add-on is unlocked by the stand-in. */
static uint32_t gstr(const char *s) { return g_strdup(s); }
static void ap_true0(Cpu *c)   { RET_THIS(0, 1); }                     /* BIsSubscribed */
static void ap_false0(Cpu *c)  { RET_THIS(0, 0); }                     /* BIsLowViolence, BIsCybercafe, BIsVACBanned, free weekend */
static void ap_lang(Cpu *c)    { static uint32_t s; if (!s) s = gstr("english"); RET_THIS(0, s); }
static void ap_langs(Cpu *c)   { static uint32_t s; if (!s) s = gstr("english,spanish"); RET_THIS(0, s); }
static void ap_subapp(Cpu *c)  {
    uint32_t id = ARG(0);
    if (id != FG_APPID) host_log("Steam: ownership check for app %u -> not owned", id);
    RET_THIS(1, id == FG_APPID);
}
static void ap_dlcinst(Cpu *c) { host_log("Steam: DLC installed check for app %u -> no", ARG(0)); RET_THIS(1, 0); }
static void ap_purchase(Cpu *c){ RET_THIS(1, 1355000000u); }          /* GetEarliestPurchaseUnixTime */
static void ap_dlccount(Cpu *c){ RET_THIS(0, 0); }
static void ap_dlcdata(Cpu *c) { RET_THIS(5, 0); }
static void ap_appid1(Cpu *c)  { RET_THIS(1, 0); }                     /* Install/UninstallDLC, RequestAppProofOfPurchaseKey */
static void ap_beta(Cpu *c)    { if (ARG(0) && ARG(1)) M1(ARG(0)) = 0; RET_THIS(2, 0); }
static void ap_corrupt(Cpu *c) { RET_THIS(1, 0); }
static const Shim apps_slots[32] = {
    ap_true0, ap_false0, ap_false0, ap_false0, ap_lang, ap_langs, ap_subapp, ap_dlcinst, ap_purchase,
    ap_false0, ap_dlccount, ap_dlcdata, ap_appid1, ap_appid1, ap_appid1, ap_beta, ap_corrupt,
};
/* ISteamUtils005 (Steamworks 2012) */
static void ut_secs(Cpu *c)     { RET_THIS(0, (uint32_t)(host_time_ns() / 1000000000ull)); }   /* GetSecondsSinceApp/ComputerActive */
static void ut_universe(Cpu *c) { RET_THIS(0, 1); }                     /* k_EUniversePublic */
static void ut_time(Cpu *c)     { RET_THIS(0, (uint32_t)time(0)); }     /* GetServerRealTime */
static void ut_country(Cpu *c)  { static uint32_t s; if (!s) s = g_strdup("US"); RET_THIS(0, s); }
static void ut_imgsize(Cpu *c)  { RET_THIS(3, 0); }                     /* GetImageSize(img, w*, h*) */
static void ut_imgrgba(Cpu *c)  { RET_THIS(3, 0); }                     /* GetImageRGBA(img, buf, size) */
static void ut_cserip(Cpu *c)   { RET_THIS(2, 0); }
static void ut_battery(Cpu *c)  { RET_THIS(0, 255); }                   /* on AC power */
static void ut_appid(Cpu *c)    { RET_THIS(0, FG_APPID); }
static void ut_notifpos(Cpu *c) { RET_THIS(1, 0); }
static void ut_callcomplete(Cpu *c) { if (ARG(2)) M1(ARG(2)) = 1; RET_THIS(3, 0); }   /* IsAPICallCompleted(hCall64, bFailed*) */
static void ut_callfail(Cpu *c) { RET_THIS(2, 0); }
static void ut_callresult(Cpu *c) { if (ARG(5)) M1(ARG(5)) = 1; RET_THIS(6, 0); }      /* GetAPICallResult(hCall64, p, size, id, bFailed*) */
static void ut_runframe(Cpu *c) { RET_THIS(0, 0); }
static void ut_ipc(Cpu *c)      { RET_THIS(0, 0); }
static void ut_hook(Cpu *c)     { RET_THIS(1, 0); }
static void ut_overlay(Cpu *c)  { RET_THIS(0, 0); }                     /* IsOverlayEnabled / BOverlayNeedsPresent: no overlay */
static const Shim utils_slots[32] = {
    ut_secs, ut_secs, ut_universe, ut_time, ut_country, ut_imgsize, ut_imgrgba, ut_cserip, ut_battery, ut_appid,
    ut_notifpos, ut_callcomplete, ut_callfail, ut_callresult, ut_runframe, ut_ipc, ut_hook, ut_overlay, ut_overlay,
};
S(STEAM_API, SteamUtils) { if (!steam_utils) steam_utils = fake_iface("ISteamUtils", 32, utils_slots); RET_CDECL(steam_utils); }
S(STEAM_API, SteamUserStats) { if (!steam_stats) steam_stats = fake_iface("ISteamUserStats", 48, user_stats_slots); RET_CDECL(steam_stats); }
S(STEAM_API, SteamApps) { if (!steam_apps) steam_apps = fake_iface("ISteamApps", 32, apps_slots); RET_CDECL(steam_apps); }

/* ---- XInput (ordinal 2 = XInputGetState, 3 = XInputSetState) from the platform layer ---- */
uint32_t platform_xinput_get(uint32_t user, void *state);
uint32_t platform_xinput_set(uint32_t user, void *vib);
int script_pad(uint32_t user, uint8_t *state);
volatile int g_title_passed;
S(XINPUT1_3, ordinal_2) {
    uint32_t r = platform_xinput_get(ARG(0), GP(ARG(1)));
    { static unsigned said; if (said++ < 4) host_log("xinput: XInputGetState(%u) called", ARG(0)); }
    if (r) memset(GP(ARG(1)), 0, 16);                     /* XINPUT_STATE: 4 + 12 bytes */
    if (script_pad(ARG(0), GP(ARG(1)))) r = 0;            /* L4D2_INPUT pad=... (input_script.c) */
    if (getenv("FGM_LOG_PAD") && ARG(0) == 0) {           /* every ~300 calls: what the game got from pad 0 */
        static unsigned n; extern volatile unsigned long long g_frames;
        const uint8_t *s = GP(ARG(1)); int16_t lx, ly; uint16_t b; memcpy(&b, s + 4, 2); memcpy(&lx, s + 8, 2); memcpy(&ly, s + 10, 2);
        if (n++ % 300 == 0 || (lx | ly) && n % 30 == 0) host_log("xinput: frame %llu pad0 r=%u buttons %04x LX %d LY %d (call %u)", g_frames, r, b, lx, ly, n);
    }
    RET_STD(2, r);
}
S(XINPUT1_3, ordinal_3) { RET_STD(2, platform_xinput_set(ARG(0), GP(ARG(1)))); }
/* XInput1_4 by name: inputsystem LoadLibrary's it and GetProcAddress's these (it never used
 * the ordinals, so the game saw no pad and the menu ignored the sticks) */
S(XINPUT1_4, XInputGetState) { shim_XINPUT1_3_ordinal_2(c); }
S(XINPUT1_4, XInputSetState) { shim_XINPUT1_3_ordinal_3(c); }
/* XInputGetCapabilities(user, flags, XINPUT_CAPABILITIES* (20 bytes)): a gamepad on user 0 */
S(XINPUT1_4, XInputGetCapabilities) {
    uint8_t st[16]; uint32_t r = platform_xinput_get(ARG(0), st);
    if (ARG(0) != 0) r = 1167;
    if (!r && ARG(2)) { uint8_t cap[20] = { 1, 1 }; uint16_t all = 0xf3ff; memcpy(cap + 4, &all, 2); cap[6] = cap[7] = 255;
        int16_t m = 0x7fc0; for (int i = 0; i < 4; i++) memcpy(cap + 8 + 2 * i, &m, 2); memcpy(GP(ARG(2)), cap, 20); }
    RET_STD(3, r);
}

const ShimEnt shims_misc[] = {
    E(STEAM_API, SteamAPI_Init), E(STEAM_API, SteamAPI_Shutdown), E(STEAM_API, SteamAPI_RunCallbacks),
    E(STEAM_API, SteamAPI_RestartAppIfNecessary), E(STEAM_API, SteamAPI_RegisterCallback),
    E(STEAM_API, SteamAPI_UnregisterCallback), E(STEAM_API, SteamAPI_WriteMiniDump),
    E(STEAM_API, SteamAPI_SetMiniDumpComment), E(STEAM_API, SteamUtils), E(STEAM_API, SteamUserStats), E(STEAM_API, SteamApps),
    E(XINPUT1_3, ordinal_2), E(XINPUT1_3, ordinal_3),
    E(XINPUT1_4, XInputGetState), E(XINPUT1_4, XInputSetState), E(XINPUT1_4, XInputGetCapabilities),
    { 0, 0, 0 }
};
