/* Offline Steam for the headset (there is no Steam client on the Quest; the user owns the game).
 *
 * steam_api.dll is not loaded: its exports are these shims. Interfaces (ISteamUser021, ...) are
 * guest objects whose vtable slots are host stubs. Every slot knows its 32-bit MSVC signature
 * from steam_sigs.h (tools/gen-steam-sigs.py), so a method without its own code still pops the
 * right number of argument bytes and returns 0/false/null (or a zero CSteamID through the hidden
 * return pointer). Methods the game depends on have real answers below (STEAM_METHOD).
 *
 * What the game sees: Steam running, user logged on, a local SteamID, persona name
 * L4D2_STEAM_NAME (default "Survivor"), app 550 with every DLC owned, language english, no cloud,
 * no workshop, no friends, no networking. Stats/achievements live in the user folder
 * (steam_stats.txt). */
#include "host.h"
#include "steam_sigs.h"
#include <stdlib.h>
#include <time.h>

#define N_STEAM_IF (sizeof steam_ifaces / sizeof *steam_ifaces)
/* Individual account, public universe. The account number is random, made once per install and kept in
 * <user>/steam_id.txt: two players with the same id cannot share a server. L4D2_STEAM_ID sets it. */
static uint64_t steam_user_id(void) {
    static pthread_mutex_t mx = PTHREAD_MUTEX_INITIALIZER; static uint32_t acc;
    pthread_mutex_lock(&mx);
    if (!acc) {
        const char *e = getenv("L4D2_STEAM_ID"); char p[1100]; unsigned v = e ? (unsigned)strtoul(e, 0, 10) : 0;
        snprintf(p, sizeof p, "%s/steam_id.txt", g_user_dir);
        if (!v) { FILE *f = fopen(p, "r"); if (f) { if (fscanf(f, "%u", &v) != 1) v = 0; fclose(f); } }
        if (!v) {
            struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
            uint64_t x = (uint64_t)ts.tv_sec * 1000000007ull ^ (uint64_t)ts.tv_nsec << 20 ^ (uint64_t)(uintptr_t)&ts;
            x ^= x >> 33; x *= 0xff51afd7ed558ccdull; x ^= x >> 33; x *= 0xc4ceb9fe1a85ec53ull; x ^= x >> 33;
            v = 0x10000000u + (unsigned)(x % 0x60000000u);
            FILE *f = fopen(p, "w"); if (f) { fprintf(f, "%u\n", v); fclose(f); }
        }
        acc = v; host_log("steam: account number %u", v);
    }
    pthread_mutex_unlock(&mx);
    return 0x0110000100000000ull | acc;
}
#define STEAM_USER_ID steam_user_id()
#define STEAM_SERVER_ID 0x0090000000000001ull     /* anonymous game server */
#define APP_ID 550u

typedef struct SteamCall SteamCall;
typedef void (*SteamFn)(Cpu *c, uint32_t self, SteamCall *r);
/* a method's result: what the dispatcher puts in EAX/EDX/ST0 or the hidden return block */
struct SteamCall { uint64_t v; double f; uint8_t sret[40]; const SteamSlot *s; uint32_t argbase; };
#define A(i) M4(r->argbase + 4 * (i))           /* explicit argument i (after the hidden pointer) */

static pthread_mutex_t steam_lock = PTHREAD_MUTEX_INITIALIZER;

/* ---- one host stub per vtable slot; the import index finds the slot's signature ---- */
static const SteamSlot **slot_of;               /* by import index */
static SteamFn *fn_of;
static uint32_t iface_obj[64];                  /* guest object per steam_ifaces[] entry */

static void steam_dispatch(Cpu *c) {
    unsigned n = c->in_import - 1;
    const SteamSlot *s = slot_of[n];
    SteamCall r; memset(&r, 0, sizeof r); r.s = s;
    uint32_t ret_addr = M4(ESP), sret = s->ret == R_SRET ? M4(ESP + 4) : 0;
    r.argbase = ESP + 4 + (sret ? 4 : 0);
    if (fn_of[n]) fn_of[n](c, ECX, &r);
    else {
        static unsigned said[65536 / 8];
        if (!(said[n / 8] & (1u << (n % 8)))) { said[n / 8] |= 1u << (n % 8); host_log("steam: %s::%s (default answer)", g_imports[n].dll, s->name); }
    }
    R4(0x284) = ret_addr;
    ESP += 4 + s->argb;
    switch (s->ret) {
    case R_EAX: EAX = (uint32_t)r.v; break;
    case R_U64: EAX = (uint32_t)r.v; EDX = (uint32_t)(r.v >> 32); break;
    case R_F32: case R_F64: x87_push(c, r.f); break;
    case R_SRET: memcpy(GP(sret), r.sret, s->sret_size); EAX = sret; break;
    default: break;
    }
}

/* ---- the methods with real answers ---- */
typedef struct { const char *cls, *method; SteamFn fn; } MethodImpl;
static void set_u64(SteamCall *r, uint64_t v) { memcpy(r->sret, &v, 8); r->v = v; }
static uint32_t g_str(const char *s) { return g_strdup(s); }
static uint32_t str_cached(uint32_t *slot, const char *s) { if (!*slot) *slot = g_str(s); return *slot; }
static int user_logged_on = 1;

static void ret_true(Cpu *c, uint32_t self, SteamCall *r) { (void)c; (void)self; r->v = 1; }
static void ret_user_id(Cpu *c, uint32_t self, SteamCall *r) { (void)c; (void)self; set_u64(r, STEAM_USER_ID); }
static void ret_server_id(Cpu *c, uint32_t self, SteamCall *r) { (void)c; (void)self; set_u64(r, STEAM_SERVER_ID); }
static void ret_logged_on(Cpu *c, uint32_t self, SteamCall *r) { (void)c; (void)self; r->v = (uint64_t)user_logged_on; }

/* ISteamClient020: hands out the other interfaces by version string */
static uint32_t iface_by_version(const char *ver);
static void client_get_generic(Cpu *c, uint32_t self, SteamCall *r) {   /* GetISteamGenericInterface(user, pipe, ver) */
    (void)c; (void)self; r->v = iface_by_version(GP(A(2)));
}
static void client_get_user_ver(Cpu *c, uint32_t self, SteamCall *r) {  /* GetISteamX(user, pipe, ver) */
    (void)c; (void)self; r->v = iface_by_version(GP(A(2)));
}
static void client_get_pipe_ver(Cpu *c, uint32_t self, SteamCall *r) {  /* GetISteamUtils(pipe, ver) */
    (void)c; (void)self; r->v = iface_by_version(GP(A(1)));
}
static void ret_one(Cpu *c, uint32_t self, SteamCall *r) { (void)c; (void)self; r->v = 1; }

static void friends_persona(Cpu *c, uint32_t self, SteamCall *r) {
    (void)c; (void)self; static uint32_t s;
    const char *e = getenv("L4D2_STEAM_NAME");
    r->v = str_cached(&s, e && *e ? e : "Survivor");
}
static void friends_persona_of(Cpu *c, uint32_t self, SteamCall *r) {     /* GetFriendPersonaName(CSteamID) */
    (void)self; uint32_t lo = A(0), hi = A(1);
    if (((uint64_t)hi << 32 | lo) == STEAM_USER_ID) { friends_persona(c, self, r); return; }
    static uint32_t s; r->v = str_cached(&s, "");
}
static void persona_state(Cpu *c, uint32_t self, SteamCall *r) { (void)c; (void)self; r->v = 1; }   /* k_EPersonaStateOnline */

static void utils_appid(Cpu *c, uint32_t self, SteamCall *r) { (void)c; (void)self; r->v = APP_ID; }
static void utils_time(Cpu *c, uint32_t self, SteamCall *r) { (void)c; (void)self; r->v = (uint32_t)time(0); }
static void utils_country(Cpu *c, uint32_t self, SteamCall *r) { (void)c; (void)self; static uint32_t s; r->v = str_cached(&s, "US"); }
static void utils_universe(Cpu *c, uint32_t self, SteamCall *r) { (void)c; (void)self; r->v = 1; }   /* k_EUniversePublic */
static void utils_lang(Cpu *c, uint32_t self, SteamCall *r) { (void)c; (void)self; static uint32_t s; r->v = str_cached(&s, "english"); }
static void utils_secs(Cpu *c, uint32_t self, SteamCall *r) { (void)c; (void)self; r->v = (uint32_t)time(0); }

static void apps_lang(Cpu *c, uint32_t self, SteamCall *r) { (void)c; (void)self; static uint32_t s; r->v = str_cached(&s, "english"); }
static void apps_install_dir(Cpu *c, uint32_t self, SteamCall *r) {      /* GetAppInstallDir(app, buf, size) */
    (void)c; (void)self; uint32_t buf = A(1), n = A(2);
    if (buf && n) snprintf(GP(buf), n, "%s", GAME_WIN_DIR);
    r->v = (uint32_t)strlen(GAME_WIN_DIR);
}
static void apps_owner(Cpu *c, uint32_t self, SteamCall *r) { ret_user_id(c, self, r); }
static void apps_build(Cpu *c, uint32_t self, SteamCall *r) { (void)c; (void)self; r->v = 1; }
static void apps_beta(Cpu *c, uint32_t self, SteamCall *r) { (void)c; (void)self; r->v = 0; }     /* GetCurrentBetaName: none */

/* ---- stats and achievements (ISteamUserStats012), kept in the user folder ---- */
typedef struct { char name[64]; int is_float; int32_t i; float f; } Stat;
static Stat stats[512]; static unsigned nstats;
typedef struct { char name[64]; uint8_t got; uint32_t when; } Ach;
static Ach achs[256]; static unsigned nachs;
static void stats_path(char *p, size_t n) { snprintf(p, n, "%s/steam_stats.txt", g_user_dir); }
static void stats_load(void) {
    static int done; if (done) return; done = 1;
    char p[1100]; stats_path(p, sizeof p);
    FILE *f = fopen(p, "r"); if (!f) return;
    char line[256];
    while (fgets(line, sizeof line, f)) {
        char kind, name[64]; double v; unsigned when = 0;
        if (sscanf(line, "%c %63s %lf %u", &kind, name, &v, &when) < 3) continue;
        if (kind == 'A' && nachs < 256) { snprintf(achs[nachs].name, 64, "%s", name); achs[nachs].got = v != 0; achs[nachs++].when = when; }
        else if ((kind == 'I' || kind == 'F') && nstats < 512) { Stat *s = &stats[nstats++]; snprintf(s->name, 64, "%s", name); s->is_float = kind == 'F'; s->i = (int32_t)v; s->f = (float)v; }
    }
    fclose(f);
}
static void stats_save(void) {
    char p[1100]; stats_path(p, sizeof p);
    FILE *f = fopen(p, "w"); if (!f) return;
    for (unsigned i = 0; i < nstats; i++) fprintf(f, "%c %s %.9g\n", stats[i].is_float ? 'F' : 'I', stats[i].name, stats[i].is_float ? (double)stats[i].f : (double)stats[i].i);
    for (unsigned i = 0; i < nachs; i++) fprintf(f, "A %s %d %u\n", achs[i].name, achs[i].got, achs[i].when);
    fclose(f);
}
static Stat *stat_get(const char *name, int create, int is_float) {
    stats_load();
    for (unsigned i = 0; i < nstats; i++) if (!strcmp(stats[i].name, name)) return &stats[i];
    if (!create || nstats >= 512) return 0;
    Stat *s = &stats[nstats++]; memset(s, 0, sizeof *s); snprintf(s->name, 64, "%s", name); s->is_float = is_float;
    return s;
}
static Ach *ach_get(const char *name, int create) {
    stats_load();
    for (unsigned i = 0; i < nachs; i++) if (!strcmp(achs[i].name, name)) return &achs[i];
    if (!create || nachs >= 256) return 0;
    Ach *a = &achs[nachs++]; memset(a, 0, sizeof *a); snprintf(a->name, 64, "%s", name);
    return a;
}
/* Overloads (int32 / float): the headers declare the int32 one first and MSVC reverses
 * overloads, so in steam_sigs.h the first slot of a same-name pair is the float one. */
static int float_overload(const SteamSlot *s) { return !strcmp(s[1].name, s->name); }
static void us_get_stat(Cpu *c, uint32_t self, SteamCall *r) {   /* GetStat(name, out*) */
    (void)c; (void)self; pthread_mutex_lock(&steam_lock);
    int fl = float_overload(r->s);
    Stat *s = stat_get(GP(A(0)), 0, fl);
    uint32_t out = A(1);
    if (out) {
        if (fl) { float v = s ? (s->is_float ? s->f : (float)s->i) : 0.0f; memcpy(GP(out), &v, 4); }
        else M4(out) = s ? (uint32_t)(s->is_float ? (int32_t)s->f : s->i) : 0;
    }
    pthread_mutex_unlock(&steam_lock); r->v = 1;
}
static void us_set_stat(Cpu *c, uint32_t self, SteamCall *r) {   /* SetStat(name, int32 or float) */
    (void)c; (void)self; pthread_mutex_lock(&steam_lock);
    int fl = float_overload(r->s);
    Stat *s = stat_get(GP(A(0)), 1, fl);
    if (s) { uint32_t raw = A(1); s->is_float = fl; if (fl) memcpy(&s->f, &raw, 4); else s->i = (int32_t)raw; }
    pthread_mutex_unlock(&steam_lock); r->v = 1;
}
static void us_get_ach(Cpu *c, uint32_t self, SteamCall *r) {    /* GetAchievement(name, bool*) */
    (void)c; (void)self; pthread_mutex_lock(&steam_lock);
    Ach *a = ach_get(GP(A(0)), 0);
    if (A(1)) M1(A(1)) = a ? a->got : 0;
    pthread_mutex_unlock(&steam_lock); r->v = 1;
}
static void us_get_ach_time(Cpu *c, uint32_t self, SteamCall *r) {   /* GetAchievementAndUnlockTime(name, bool*, uint32*) */
    (void)c; (void)self; pthread_mutex_lock(&steam_lock);
    Ach *a = ach_get(GP(A(0)), 0);
    if (A(1)) M1(A(1)) = a ? a->got : 0;
    if (A(2)) M4(A(2)) = a ? a->when : 0;
    pthread_mutex_unlock(&steam_lock); r->v = 1;
}
static void us_set_ach(Cpu *c, uint32_t self, SteamCall *r) {
    (void)c; (void)self; pthread_mutex_lock(&steam_lock);
    Ach *a = ach_get(GP(A(0)), 1);
    if (a && !a->got) { a->got = 1; a->when = (uint32_t)time(0); host_log("steam: achievement %s", a->name); }
    pthread_mutex_unlock(&steam_lock); r->v = 1;
}
static void us_clear_ach(Cpu *c, uint32_t self, SteamCall *r) {
    (void)c; (void)self; pthread_mutex_lock(&steam_lock);
    Ach *a = ach_get(GP(A(0)), 0); if (a) a->got = 0;
    pthread_mutex_unlock(&steam_lock); r->v = 1;
}
static void us_store(Cpu *c, uint32_t self, SteamCall *r) {
    (void)c; (void)self; pthread_mutex_lock(&steam_lock); stats_save(); pthread_mutex_unlock(&steam_lock); r->v = 1;
}
static void post_user_stats_received(void);
static void us_request(Cpu *c, uint32_t self, SteamCall *r) { (void)c; (void)self; post_user_stats_received(); r->v = 1; }
static void us_ach_display(Cpu *c, uint32_t self, SteamCall *r) {     /* GetAchievementDisplayAttribute(name, key) */
    (void)c; (void)self; static uint32_t empty; r->v = str_cached(&empty, "");
}

/* GetAuthSessionTicket(buf, max, *len): the client puts steamid + ticket in its connect packet,
 * and the listen server rejects an empty one ("Invalid Steam key length"). An offline ticket:
 * fixed bytes, accepted by the game server's BeginAuthSession (0 = k_EBeginAuthSessionResultOK). */
static void user_auth_ticket(Cpu *c, uint32_t self, SteamCall *r) {
    (void)c; (void)self; uint32_t buf = A(0), max = A(1), plen = A(2);
    uint32_t n = max < 64 ? max : 64;
    if (buf) for (uint32_t i = 0; i < n; i++) ((uint8_t *)GP(buf))[i] = (uint8_t)(0x4c + i);
    if (plen) M4(plen) = n;
    static int said; if (!said++) host_log("steam: offline auth ticket (%u bytes)", n);
    r->v = 1;   /* HAuthTicket */
}
static void ret_zero(Cpu *c, uint32_t self, SteamCall *r) { (void)c; (void)self; r->v = 0; }
/* ISteamUtils::CheckFileSignature(path) -> SteamAPICall_t. The engine checks every game DLL before
 * loading it; without an answer it printed "Loading unsigned module client.dll", turned secure
 * servers off and the menu showed the "-insecure" warning box (headset: the user could not press
 * its OK). Steam's answer, CheckFileSignature_t (705) = k_ECheckFileSignatureValidSignature (1). */
#define SIG_CALL 0x4c34445356ull
static void utils_check_sig(Cpu *c, uint32_t self, SteamCall *r) { (void)c; (void)self; host_log("steam: CheckFileSignature(%s): valid", (const char *)GP(A(0))); r->v = SIG_CALL; }
/* IsAPICallCompleted(call, *failed): every call is finished; only ours succeeded */
static void utils_call_done(Cpu *c, uint32_t self, SteamCall *r) {
    (void)c; (void)self; uint64_t call = (uint64_t)A(1) << 32 | A(0);
    if (A(2)) M1(A(2)) = call != SIG_CALL;
    r->v = 1;
}
/* GetAPICallResult(call, out, size, expected callback, *failed) */
static void utils_call_result(Cpu *c, uint32_t self, SteamCall *r) {
    (void)c; (void)self; uint64_t call = (uint64_t)A(1) << 32 | A(0);
    int ok = call == SIG_CALL && A(4) == 705 && A(3) >= 4 && A(2);
    if (ok) M4(A(2)) = 1;
    if (A(5)) M1(A(5)) = !ok;
    r->v = ok;
}
static void post_callback(int id, const void *data, uint32_t size);
/* ISteamGameServer::BeginAuthSession(ticket, len, CSteamID): OK, and the answer Steam would send
 * later, ValidateAuthTicketResponse_t {steamID, k_EAuthSessionResponseOK, (pad), owner} */
static void gs_begin_auth(Cpu *c, uint32_t self, SteamCall *r) {
    (void)c; (void)self; uint64_t id = (uint64_t)A(3) << 32 | A(2);
    uint8_t b[24] = {0}; memcpy(b, &id, 8); memcpy(b + 16, &id, 8);
    post_callback(143, b, sizeof b);
    host_log("steam: server auth session for %016llx accepted", (unsigned long long)id);
    r->v = 0;
}

static const MethodImpl impls[] = {
    { "ISteamUser", "GetAuthSessionTicket", user_auth_ticket }, { "ISteamUser", "BeginAuthSession", ret_zero },
    { "ISteamGameServer", "BeginAuthSession", gs_begin_auth },
    { "ISteamClient", "GetISteamGenericInterface", client_get_generic },
    { "ISteamClient", "GetISteamUser", client_get_user_ver }, { "ISteamClient", "GetISteamGameServer", client_get_user_ver },
    { "ISteamClient", "GetISteamFriends", client_get_user_ver }, { "ISteamClient", "GetISteamMatchmaking", client_get_user_ver },
    { "ISteamClient", "GetISteamMatchmakingServers", client_get_user_ver }, { "ISteamClient", "GetISteamUserStats", client_get_user_ver },
    { "ISteamClient", "GetISteamGameServerStats", client_get_user_ver }, { "ISteamClient", "GetISteamApps", client_get_user_ver },
    { "ISteamClient", "GetISteamNetworking", client_get_user_ver }, { "ISteamClient", "GetISteamRemoteStorage", client_get_user_ver },
    { "ISteamClient", "GetISteamScreenshots", client_get_user_ver }, { "ISteamClient", "GetISteamGameSearch", client_get_user_ver },
    { "ISteamClient", "GetISteamHTTP", client_get_user_ver }, { "ISteamClient", "GetISteamController", client_get_user_ver },
    { "ISteamClient", "GetISteamUGC", client_get_user_ver }, { "ISteamClient", "GetISteamAppList", client_get_user_ver },
    { "ISteamClient", "GetISteamMusic", client_get_user_ver }, { "ISteamClient", "GetISteamMusicRemote", client_get_user_ver },
    { "ISteamClient", "GetISteamHTMLSurface", client_get_user_ver }, { "ISteamClient", "GetISteamInventory", client_get_user_ver },
    { "ISteamClient", "GetISteamVideo", client_get_user_ver }, { "ISteamClient", "GetISteamParentalSettings", client_get_user_ver },
    { "ISteamClient", "GetISteamInput", client_get_user_ver }, { "ISteamClient", "GetISteamParties", client_get_user_ver },
    { "ISteamClient", "GetISteamRemotePlay", client_get_user_ver },
    { "ISteamClient", "GetISteamUtils", client_get_pipe_ver },
    { "ISteamClient", "CreateSteamPipe", ret_one }, { "ISteamClient", "ConnectToGlobalUser", ret_one },
    { "ISteamClient", "CreateLocalUser", ret_one }, { "ISteamClient", "BReleaseSteamPipe", ret_true },
    { "ISteamUser", "GetHSteamUser", ret_one }, { "ISteamUser", "BLoggedOn", ret_logged_on },
    { "ISteamUser", "GetSteamID", ret_user_id }, { "ISteamUser", "BIsBehindNAT", ret_true },
    { "ISteamFriends", "GetPersonaName", friends_persona }, { "ISteamFriends", "GetFriendPersonaName", friends_persona_of },
    { "ISteamFriends", "GetPersonaState", persona_state },
    { "ISteamUtils", "GetAppID", utils_appid }, { "ISteamUtils", "GetServerRealTime", utils_time },
    { "ISteamUtils", "GetIPCountry", utils_country }, { "ISteamUtils", "GetConnectedUniverse", utils_universe },
    { "ISteamUtils", "GetSteamUILanguage", utils_lang }, { "ISteamUtils", "GetSecondsSinceAppActive", utils_secs },
    { "ISteamUtils", "GetSecondsSinceComputerActive", utils_secs },
    { "ISteamUtils", "CheckFileSignature", utils_check_sig }, { "ISteamUtils", "IsAPICallCompleted", utils_call_done },
    { "ISteamUtils", "GetAPICallResult", utils_call_result },
    { "ISteamApps", "BIsSubscribed", ret_true }, { "ISteamApps", "BIsSubscribedApp", ret_true },
    { "ISteamApps", "BIsDlcInstalled", ret_true }, { "ISteamApps", "BIsAppInstalled", ret_true },
    { "ISteamApps", "GetCurrentGameLanguage", apps_lang }, { "ISteamApps", "GetAvailableGameLanguages", apps_lang },
    { "ISteamApps", "GetAppInstallDir", apps_install_dir }, { "ISteamApps", "GetAppOwner", apps_owner },
    { "ISteamApps", "GetAppBuildId", apps_build }, { "ISteamApps", "GetCurrentBetaName", apps_beta },
    { "ISteamUserStats", "RequestCurrentStats", us_request }, { "ISteamUserStats", "StoreStats", us_store },
    { "ISteamUserStats", "GetStat", us_get_stat }, { "ISteamUserStats", "SetStat", us_set_stat },
    { "ISteamUserStats", "GetUserStat", us_get_stat },
    { "ISteamUserStats", "GetAchievement", us_get_ach }, { "ISteamUserStats", "SetAchievement", us_set_ach },
    { "ISteamUserStats", "ClearAchievement", us_clear_ach }, { "ISteamUserStats", "GetAchievementAndUnlockTime", us_get_ach_time },
    { "ISteamUserStats", "GetAchievementDisplayAttribute", us_ach_display },
    { "ISteamGameServer", "BLoggedOn", ret_true }, { "ISteamGameServer", "GetSteamID", ret_server_id },
    { 0, 0, 0 }
};

/* ---- interface objects ---- */
static uint32_t make_iface(unsigned k) {
    const SteamIfaceSig *sig = &steam_ifaces[k];
    if (!slot_of) { slot_of = calloc(65536, sizeof *slot_of); fn_of = calloc(65536, sizeof *fn_of); }
    uint32_t vt = g_malloc(4 * sig->n), obj = g_malloc(16);
    for (unsigned i = 0; i < sig->n; i++) {
        char nm[96]; snprintf(nm, sizeof nm, "%s", sig->slots[i].name);
        uint32_t stub = stub_new(sig->cls, nm, steam_dispatch);
        unsigned n = (stub - G_IMPORT) / 16;
        slot_of[n] = &sig->slots[i];
        for (const MethodImpl *m = impls; m->cls; m++)
            if (!strncmp(sig->cls, m->cls, strlen(m->cls)) && !strcmp(m->method, sig->slots[i].name)) { fn_of[n] = m->fn; break; }
        M4(vt + 4 * i) = stub;
    }
    M4(obj) = vt; M4(obj + 4) = k; M4(obj + 8) = 0; M4(obj + 12) = 0;
    return obj;
}
static uint32_t iface_by_version(const char *ver) {
    if (!ver) return 0;
    pthread_mutex_lock(&steam_lock);
    uint32_t o = 0;
    for (unsigned k = 0; k < N_STEAM_IF; k++)
        if (!strcmp(steam_ifaces[k].ver, ver)) { if (!iface_obj[k]) iface_obj[k] = make_iface(k); o = iface_obj[k]; break; }
    pthread_mutex_unlock(&steam_lock);
    if (!o) host_log("steam: interface %s not provided", ver);
    else if (getenv("L4D2_STEAM_IFLOG")) host_log("steam: %s at %08x", ver, o);
    return o;
}

/* ---- callbacks: CCallbackBase vtable (MSVC order) = Run(p, bIOFailure, hCall), Run(p),
 * GetCallbackSizeBytes; +4 flags, +8 callback id ---- */
typedef struct { uint32_t obj; int id; } Reg;
static Reg regs[512]; static unsigned nregs;
typedef struct { int id; uint32_t data, size; } Pending;
static Pending pend[64]; static unsigned npend;
static void post_callback(int id, const void *data, uint32_t size) {
    pthread_mutex_lock(&steam_lock);
    if (npend < 64) { uint32_t g = g_malloc(size); memcpy(GP(g), data, size); pend[npend].id = id; pend[npend].data = g; pend[npend++].size = size; }
    pthread_mutex_unlock(&steam_lock);
}
static void post_user_stats_received(void) {
    uint8_t b[24] = {0}; uint64_t game = APP_ID, user = STEAM_USER_ID; uint32_t ok = 1;   /* k_EResultOK */
    memcpy(b, &game, 8); memcpy(b + 8, &ok, 4); memcpy(b + 16, &user, 8);
    post_callback(1101, b, sizeof b);                                         /* UserStatsReceived_t */
}
static void run_callbacks(Cpu *c) {
    for (;;) {
        pthread_mutex_lock(&steam_lock);
        if (!npend) { pthread_mutex_unlock(&steam_lock); return; }
        Pending p = pend[0]; memmove(pend, pend + 1, (--npend) * sizeof *pend);
        Reg list[512]; unsigned n = 0;
        for (unsigned i = 0; i < nregs; i++) if (regs[i].id == p.id) list[n++] = regs[i];
        pthread_mutex_unlock(&steam_lock);
        for (unsigned i = 0; i < n; i++) {
            uint32_t vt = M4(list[i].obj), saved_ecx = ECX;
            ECX = list[i].obj;
            uint32_t a[1] = { p.data };
            cpu_call(c, M4(vt + 4), 1, a);                                    /* Run(void *pvParam) */
            ECX = saved_ecx;
        }
        g_free(p.data);
    }
}

/* ---- the steam_api.dll exports (cdecl) ---- */
#define S(name) static void shim_STEAM_API_##name(Cpu *c)
#define E(name) { "STEAM_API", #name, shim_STEAM_API_##name }
S(SteamAPI_Init) { host_log("steam: offline stand-in (user logged on, app %u)", APP_ID); RET_CDECL(1); }
S(SteamAPI_Shutdown) { pthread_mutex_lock(&steam_lock); stats_save(); pthread_mutex_unlock(&steam_lock); RET_CDECL(0); }
S(SteamAPI_IsSteamRunning) { RET_CDECL(1); }
S(SteamAPI_GetHSteamPipe) { RET_CDECL(1); }
S(SteamAPI_GetHSteamUser) { RET_CDECL(1); }
S(SteamAPI_GetSteamInstallPath) { static uint32_t s; RET_CDECL(str_cached(&s, "C:\\Program Files (x86)\\Steam")); }
S(SteamAPI_RunCallbacks) { run_callbacks(c); RET_CDECL(0); }
S(SteamAPI_RegisterCallback) {
    pthread_mutex_lock(&steam_lock);
    uint32_t obj = ARG(0); int id = (int)ARG(1);
    if (nregs < 512) { regs[nregs].obj = obj; regs[nregs++].id = id; }
    M1(obj + 4) |= 1;                    /* k_ECallbackFlagsRegistered */
    M4(obj + 8) = (uint32_t)id;
    pthread_mutex_unlock(&steam_lock);
    RET_CDECL(0);
}
S(SteamAPI_UnregisterCallback) {
    pthread_mutex_lock(&steam_lock);
    for (unsigned i = 0; i < nregs; i++) if (regs[i].obj == ARG(0)) { regs[i] = regs[--nregs]; i--; }
    M1(ARG(0) + 4) &= ~1;
    pthread_mutex_unlock(&steam_lock);
    RET_CDECL(0);
}
/* async call results: every async request answers k_uAPICallInvalid (0), so none is ever pending */
S(SteamAPI_RegisterCallResult) { RET_CDECL(0); }
S(SteamAPI_UnregisterCallResult) { RET_CDECL(0); }
S(SteamAPI_SetBreakpadAppID) { RET_CDECL(0); }
S(SteamAPI_SetMiniDumpComment) { RET_CDECL(0); }
S(SteamAPI_SetTryCatchCallbacks) { RET_CDECL(0); }
S(SteamAPI_UseBreakpadCrashHandler) { RET_CDECL(0); }
S(SteamAPI_WriteMiniDump) { RET_CDECL(0); }
S(SteamGameServer_GetHSteamPipe) { RET_CDECL(2); }
S(SteamGameServer_GetHSteamUser) { RET_CDECL(2); }
S(SteamGameServer_GetIPCCallCount) { RET_CDECL(0); }
S(SteamGameServer_RunCallbacks) { RET_CDECL(0); }
S(SteamGameServer_Shutdown) { RET_CDECL(0); }
/* SteamInternal_GameServer_Init(ip, steamPort, gamePort, queryPort, serverMode, version):
 * the listen server of a local game; works without Steam auth (-insecure) */
S(SteamInternal_GameServer_Init) { host_log("steam: game server init (offline)"); RET_CDECL(1); }
S(SteamInternal_CreateInterface) { RET_CDECL(iface_by_version(GP(ARG(0)))); }
S(SteamInternal_FindOrCreateUserInterface) { RET_CDECL(iface_by_version(GP(ARG(1)))); }
S(SteamInternal_FindOrCreateGameServerInterface) { RET_CDECL(iface_by_version(GP(ARG(1)))); }
/* SteamInternal_ContextInit(CSteamAPIContextInitData *): { void (*init)(void *ctx); uintp counter;
 * context... }. The game's init function fills its context by calling FindOrCreate*Interface. */
static uint32_t context_counter = 1;
S(SteamInternal_ContextInit) {
    uint32_t d = ARG(0);
    if (M4(d + 4) != context_counter) {
        uint32_t a[1] = { d + 8 };
        uint32_t esp = ESP;
        cpu_call(c, M4(d), 1, a);
        ESP = esp;
        M4(d + 4) = context_counter;
    }
    RET_CDECL(d + 8);
}

const ShimEnt shims_steam[] = {
    E(SteamAPI_Init), E(SteamAPI_Shutdown), E(SteamAPI_IsSteamRunning), E(SteamAPI_GetHSteamPipe), E(SteamAPI_GetHSteamUser),
    E(SteamAPI_GetSteamInstallPath), E(SteamAPI_RunCallbacks), E(SteamAPI_RegisterCallback), E(SteamAPI_UnregisterCallback),
    E(SteamAPI_RegisterCallResult), E(SteamAPI_UnregisterCallResult), E(SteamAPI_SetBreakpadAppID), E(SteamAPI_SetMiniDumpComment),
    E(SteamAPI_SetTryCatchCallbacks), E(SteamAPI_UseBreakpadCrashHandler), E(SteamAPI_WriteMiniDump),
    E(SteamGameServer_GetHSteamPipe), E(SteamGameServer_GetHSteamUser), E(SteamGameServer_GetIPCCallCount),
    E(SteamGameServer_RunCallbacks), E(SteamGameServer_Shutdown), E(SteamInternal_GameServer_Init),
    E(SteamInternal_CreateInterface), E(SteamInternal_FindOrCreateUserInterface),
    E(SteamInternal_FindOrCreateGameServerInterface), E(SteamInternal_ContextInit),
    { 0, 0, 0 }
};
