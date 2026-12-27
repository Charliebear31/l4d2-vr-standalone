/* ADVAPI32 (registry, user name), OLE32 (COM start-up, GUIDs, task memory), SHELL32 (folders,
 * ShellExecute, drag and drop), IMM32 (no input method editor) and SHLWAPI.
 * The registry starts empty: every key under the predefined roots is "not found" until the game
 * creates it. What the game writes is kept in memory for the run only (never on the PC registry). */
#include "shims_win_common.h"
#include <ctype.h>
#include <strings.h>

#define S(dll, name) static void shim_##dll##_##name(Cpu *c)
#define E(dll, name) { #dll, #name, shim_##dll##_##name }

/* ================= registry ================= */
typedef struct RVal { char name[256]; uint32_t type, size; uint8_t *data; struct RVal *next; } RVal;
typedef struct RKey { char path[512]; RVal *vals; int deleted; } RKey;
#define MAXKEY 1024
static RKey *keys[MAXKEY];
static struct { uint32_t h; int key; } opened[4096];
static uint32_t next_hkey = 0x00030010u;
static pthread_mutex_t reg_mx = PTHREAD_MUTEX_INITIALIZER;
static const char *root_name(uint32_t h) {
    switch (h) {
    case 0x80000000u: return "HKCR"; case 0x80000001u: return "HKCU"; case 0x80000002u: return "HKLM";
    case 0x80000003u: return "HKU"; case 0x80000005u: return "HKCC";
    }
    return 0;
}
/* full path of a handle (root or opened key); 0 if the handle is not known. reg_mx held */
static int key_path(uint32_t h, char *out, size_t cap) {
    const char *r = root_name(h);
    if (r) { snprintf(out, cap, "%s", r); return 1; }
    for (int i = 0; i < 4096; i++) if (opened[i].h == h && keys[opened[i].key] && !keys[opened[i].key]->deleted) { snprintf(out, cap, "%s", keys[opened[i].key]->path); return 1; }
    return 0;
}
static int key_find(const char *path) {
    for (int i = 0; i < MAXKEY; i++) if (keys[i] && !keys[i]->deleted && !strcasecmp(keys[i]->path, path)) return i;
    return -1;
}
static void join(char *out, size_t cap, const char *base, const char *sub) {
    char s[512]; snprintf(s, sizeof s, "%s", sub ? sub : "");
    for (char *p = s; *p; p++) if (*p == '/') *p = '\\';
    char *t = s; while (*t == '\\') t++;
    size_t n = strlen(t); while (n && t[n - 1] == '\\') t[--n] = 0;
    if (*t) snprintf(out, cap, "%s\\%s", base, t); else snprintf(out, cap, "%s", base);
}
static uint32_t handle_for(int k) {
    for (int i = 0; i < 4096; i++) if (!opened[i].h) { opened[i].h = next_hkey; next_hkey += 4; opened[i].key = k; return opened[i].h; }
    return 0;
}
/* open (create=0) or create: returns a Win32 error */
static uint32_t reg_open(uint32_t root, const char *sub, int create, uint32_t *out, uint32_t *disp) {
    pthread_mutex_lock(&reg_mx);
    char base[512], path[512];
    if (!key_path(root, base, sizeof base)) { pthread_mutex_unlock(&reg_mx); return 6; }
    join(path, sizeof path, base, sub);
    int k = key_find(path);
    if (k < 0 && root_name(root) && !strcmp(path, base)) {      /* the root itself */
        for (int i = 0; i < MAXKEY && k < 0; i++) if (!keys[i]) { keys[i] = calloc(1, sizeof(RKey)); snprintf(keys[i]->path, 512, "%s", path); k = i; }
    }
    if (k < 0) {
        if (!create) { pthread_mutex_unlock(&reg_mx); return 2; }
        /* create every missing level */
        char part[512]; size_t n = strlen(path);
        for (size_t i = 0; i <= n; i++) {
            if (path[i] != '\\' && path[i]) continue;
            snprintf(part, sizeof part, "%.*s", (int)i, path);
            if (key_find(part) >= 0) continue;
            int slot = -1; for (int j = 0; j < MAXKEY; j++) if (!keys[j] || keys[j]->deleted) { slot = j; break; }
            if (slot < 0) { pthread_mutex_unlock(&reg_mx); return 14; }
            if (!keys[slot]) keys[slot] = calloc(1, sizeof(RKey));
            memset(keys[slot], 0, sizeof(RKey)); snprintf(keys[slot]->path, 512, "%s", part);
            k = slot;
        }
        k = key_find(path);
        if (disp) *disp = 1;                                     /* REG_CREATED_NEW_KEY */
    } else if (disp) *disp = 2;                                  /* REG_OPENED_EXISTING_KEY */
    uint32_t h = handle_for(k);
    pthread_mutex_unlock(&reg_mx);
    if (!h) return 1450;
    *out = h;
    return 0;
}
static RKey *key_of(uint32_t h) {          /* reg_mx held */
    char p[512]; if (!key_path(h, p, sizeof p)) return 0;
    int k = key_find(p);
    if (k < 0 && root_name(h)) for (int i = 0; i < MAXKEY && k < 0; i++) if (!keys[i]) { keys[i] = calloc(1, sizeof(RKey)); snprintf(keys[i]->path, 512, "%s", p); k = i; }
    return k >= 0 ? keys[k] : 0;
}
static void sub_a(uint32_t g, char *out, size_t cap) { out[0] = 0; if (g) win_ansi_to_utf8(GP(g), out, cap); }
static void sub_w(uint32_t g, char *out, size_t cap) { out[0] = 0; if (g) gw_to_utf8(GP(g), out, cap); }
static void reg_log(const char *what, uint32_t root, const char *sub, uint32_t r) {
    static int said; if (said++ > 200) return;
    char base[512] = "?"; pthread_mutex_lock(&reg_mx); key_path(root, base, sizeof base); pthread_mutex_unlock(&reg_mx);
    host_log("registry: %s(%s\\%s) -> %u", what, base, sub, r);
}
S(ADVAPI32, RegOpenKeyExA) { char s[512]; sub_a(ARG(1), s, sizeof s); uint32_t h = 0, r = reg_open(ARG(0), s, 0, &h, 0); if (!r) M4(ARG(4)) = h; reg_log("RegOpenKeyExA", ARG(0), s, r); RET_STD(5, r); }
S(ADVAPI32, RegOpenKeyExW) { char s[512]; sub_w(ARG(1), s, sizeof s); uint32_t h = 0, r = reg_open(ARG(0), s, 0, &h, 0); if (!r) M4(ARG(4)) = h; reg_log("RegOpenKeyExW", ARG(0), s, r); RET_STD(5, r); }
S(ADVAPI32, RegOpenKeyA) { char s[512]; sub_a(ARG(1), s, sizeof s); uint32_t h = 0, r = reg_open(ARG(0), s, 0, &h, 0); if (!r) M4(ARG(2)) = h; reg_log("RegOpenKeyA", ARG(0), s, r); RET_STD(3, r); }
S(ADVAPI32, RegOpenKeyW) { char s[512]; sub_w(ARG(1), s, sizeof s); uint32_t h = 0, r = reg_open(ARG(0), s, 0, &h, 0); if (!r) M4(ARG(2)) = h; reg_log("RegOpenKeyW", ARG(0), s, r); RET_STD(3, r); }
S(ADVAPI32, RegCreateKeyA) { char s[512]; sub_a(ARG(1), s, sizeof s); uint32_t h = 0, r = reg_open(ARG(0), s, 1, &h, 0); if (!r) M4(ARG(2)) = h; RET_STD(3, r); }
S(ADVAPI32, RegCreateKeyW) { char s[512]; sub_w(ARG(1), s, sizeof s); uint32_t h = 0, r = reg_open(ARG(0), s, 1, &h, 0); if (!r) M4(ARG(2)) = h; RET_STD(3, r); }
/* RegCreateKeyEx(root, sub, reserved, class, options, sam, security, phk, disposition) */
S(ADVAPI32, RegCreateKeyExA) { char s[512]; sub_a(ARG(1), s, sizeof s); uint32_t h = 0, d = 0, r = reg_open(ARG(0), s, 1, &h, &d); if (!r) { M4(ARG(7)) = h; if (ARG(8)) M4(ARG(8)) = d; } reg_log("RegCreateKeyExA", ARG(0), s, r); RET_STD(9, r); }
S(ADVAPI32, RegCreateKeyExW) { char s[512]; sub_w(ARG(1), s, sizeof s); uint32_t h = 0, d = 0, r = reg_open(ARG(0), s, 1, &h, &d); if (!r) { M4(ARG(7)) = h; if (ARG(8)) M4(ARG(8)) = d; } RET_STD(9, r); }
S(ADVAPI32, RegCloseKey) {
    uint32_t h = ARG(0);
    if (root_name(h)) RET_STD(1, 0);
    pthread_mutex_lock(&reg_mx);
    uint32_t r = 6;
    for (int i = 0; i < 4096; i++) if (opened[i].h == h) { opened[i].h = 0; r = 0; break; }
    pthread_mutex_unlock(&reg_mx);
    RET_STD(1, r);
}
static uint32_t query_value(uint32_t hk, const char *name, uint32_t type_out, uint32_t data, uint32_t size_p, int wide) {
    pthread_mutex_lock(&reg_mx);
    RKey *k = key_of(hk);
    if (!k) { pthread_mutex_unlock(&reg_mx); return 6; }
    RVal *v = k->vals; while (v && strcasecmp(v->name, name)) v = v->next;
    if (!v) { pthread_mutex_unlock(&reg_mx); return 2; }
    /* strings are stored as UTF-8 plus NUL; converted to the caller's form */
    uint8_t buf[8192]; uint32_t n = v->size; const uint8_t *src = v->data;
    int str = v->type == 1 || v->type == 2 || v->type == 7;
    if (str) {
        if (wide) { utf8_to_gw((const char *)v->data, (gwchar *)buf, sizeof buf / 2); n = 2 * ((uint32_t)gw_len((gwchar *)buf) + 1); }
        else { win_utf8_to_ansi((const char *)v->data, (char *)buf, sizeof buf); n = (uint32_t)strlen((char *)buf) + 1; }
        src = buf;
    }
    if (type_out) M4(type_out) = v->type;
    uint32_t r = 0;
    if (size_p) {
        uint32_t cap = M4(size_p);
        if (data && cap < n) r = 234;                            /* ERROR_MORE_DATA */
        else if (data) memcpy(GP(data), src, n);
        M4(size_p) = n;
    } else if (data) r = 87;
    pthread_mutex_unlock(&reg_mx);
    return r;
}
S(ADVAPI32, RegQueryValueExA) { char s[256]; sub_a(ARG(1), s, sizeof s); RET_STD(6, query_value(ARG(0), s, ARG(3), ARG(4), ARG(5), 0)); }
S(ADVAPI32, RegQueryValueExW) { char s[256]; sub_w(ARG(1), s, sizeof s); RET_STD(6, query_value(ARG(0), s, ARG(3), ARG(4), ARG(5), 1)); }
static uint32_t set_value(uint32_t hk, const char *name, uint32_t type, uint32_t data, uint32_t n, int wide) {
    pthread_mutex_lock(&reg_mx);
    RKey *k = key_of(hk);
    if (!k) { pthread_mutex_unlock(&reg_mx); return 6; }
    RVal *v = k->vals; while (v && strcasecmp(v->name, name)) v = v->next;
    if (!v) { v = calloc(1, sizeof *v); snprintf(v->name, sizeof v->name, "%s", name); v->next = k->vals; k->vals = v; }
    free(v->data);
    v->type = type;
    if (type == 1 || type == 2 || type == 7) {
        char u[8192] = "";
        if (n && data) {
            if (wide) { gwchar w[4096]; uint32_t m = n / 2 < 4095 ? n / 2 : 4095; memcpy(w, GP(data), m * 2); w[m] = 0; gw_to_utf8(w, u, sizeof u); }
            else { char a[8192]; uint32_t m = n < 8191 ? n : 8191; memcpy(a, GP(data), m); a[m] = 0; win_ansi_to_utf8(a, u, sizeof u); }
        }
        v->size = (uint32_t)strlen(u) + 1; v->data = malloc(v->size); memcpy(v->data, u, v->size);
    } else {
        v->size = n; v->data = malloc(n ? n : 1); if (n && data) memcpy(v->data, GP(data), n);
    }
    pthread_mutex_unlock(&reg_mx);
    return 0;
}
S(ADVAPI32, RegSetValueExA) { char s[256]; sub_a(ARG(1), s, sizeof s); RET_STD(6, set_value(ARG(0), s, ARG(3), ARG(4), ARG(5), 0)); }
S(ADVAPI32, RegSetValueExW) { char s[256]; sub_w(ARG(1), s, sizeof s); RET_STD(6, set_value(ARG(0), s, ARG(3), ARG(4), ARG(5), 1)); }
static uint32_t delete_value(uint32_t hk, const char *name) {
    pthread_mutex_lock(&reg_mx);
    RKey *k = key_of(hk);
    if (!k) { pthread_mutex_unlock(&reg_mx); return 6; }
    for (RVal **pv = &k->vals; *pv; pv = &(*pv)->next)
        if (!strcasecmp((*pv)->name, name)) { RVal *d = *pv; *pv = d->next; free(d->data); free(d); pthread_mutex_unlock(&reg_mx); return 0; }
    pthread_mutex_unlock(&reg_mx);
    return 2;
}
S(ADVAPI32, RegDeleteValueA) { char s[256]; sub_a(ARG(1), s, sizeof s); RET_STD(2, delete_value(ARG(0), s)); }
S(ADVAPI32, RegDeleteValueW) { char s[256]; sub_w(ARG(1), s, sizeof s); RET_STD(2, delete_value(ARG(0), s)); }
/* deletes the key and everything under it */
static uint32_t delete_tree(uint32_t root, const char *sub, int need_leaf) {
    pthread_mutex_lock(&reg_mx);
    char base[512], path[512];
    if (!key_path(root, base, sizeof base)) { pthread_mutex_unlock(&reg_mx); return 6; }
    join(path, sizeof path, base, sub);
    if (key_find(path) < 0) { pthread_mutex_unlock(&reg_mx); return 2; }
    size_t n = strlen(path);
    if (need_leaf) for (int i = 0; i < MAXKEY; i++) if (keys[i] && !keys[i]->deleted && !strncasecmp(keys[i]->path, path, n) && keys[i]->path[n] == '\\') { pthread_mutex_unlock(&reg_mx); return 5; }
    for (int i = 0; i < MAXKEY; i++)
        if (keys[i] && !keys[i]->deleted && !strncasecmp(keys[i]->path, path, n) && (keys[i]->path[n] == '\\' || !keys[i]->path[n])) {
            for (RVal *v = keys[i]->vals, *nx; v; v = nx) { nx = v->next; free(v->data); free(v); }
            keys[i]->vals = 0; keys[i]->deleted = 1;
        }
    pthread_mutex_unlock(&reg_mx);
    return 0;
}
S(ADVAPI32, RegDeleteKeyA) { char s[512]; sub_a(ARG(1), s, sizeof s); RET_STD(2, delete_tree(ARG(0), s, 1)); }
S(ADVAPI32, RegDeleteKeyW) { char s[512]; sub_w(ARG(1), s, sizeof s); RET_STD(2, delete_tree(ARG(0), s, 1)); }
S(SHLWAPI, SHDeleteKeyA) { char s[512]; sub_a(ARG(1), s, sizeof s); RET_STD(2, delete_tree(ARG(0), s, 0)); }
S(SHLWAPI, SHDeleteKeyW) { char s[512]; sub_w(ARG(1), s, sizeof s); RET_STD(2, delete_tree(ARG(0), s, 0)); }
/* the direct children of a key, in creation order. reg_mx held */
static int child_name(uint32_t hk, uint32_t idx, char *out, size_t cap) {
    char p[512]; if (!key_path(hk, p, sizeof p)) return -1;
    size_t n = strlen(p); uint32_t k = 0;
    for (int i = 0; i < MAXKEY; i++) {
        if (!keys[i] || keys[i]->deleted || strncasecmp(keys[i]->path, p, n) || keys[i]->path[n] != '\\') continue;
        if (strchr(keys[i]->path + n + 1, '\\')) continue;
        if (k++ == idx) { snprintf(out, cap, "%s", keys[i]->path + n + 1); return 1; }
    }
    return 0;
}
static uint32_t enum_key(uint32_t hk, uint32_t idx, uint32_t buf, uint32_t cap, uint32_t cap_p, int wide) {
    char name[256];
    pthread_mutex_lock(&reg_mx); int r = child_name(hk, idx, name, sizeof name); pthread_mutex_unlock(&reg_mx);
    if (r < 0) return 6;
    if (!r) return 259;                                          /* ERROR_NO_MORE_ITEMS */
    if (cap_p) cap = M4(cap_p);
    size_t n = strlen(name);
    if (n + 1 > cap) return 234;
    if (wide) utf8_to_gw(name, GP(buf), cap); else win_utf8_to_ansi(name, GP(buf), cap);
    if (cap_p) M4(cap_p) = (uint32_t)n;
    return 0;
}
S(ADVAPI32, RegEnumKeyA) { RET_STD(4, enum_key(ARG(0), ARG(1), ARG(2), ARG(3), 0, 0)); }
S(ADVAPI32, RegEnumKeyW) { RET_STD(4, enum_key(ARG(0), ARG(1), ARG(2), ARG(3), 0, 1)); }
S(ADVAPI32, RegEnumKeyExA) { RET_STD(8, enum_key(ARG(0), ARG(1), ARG(2), 0, ARG(3), 0)); }
S(ADVAPI32, RegEnumKeyExW) { RET_STD(8, enum_key(ARG(0), ARG(1), ARG(2), 0, ARG(3), 1)); }
/* RegEnumValueA(hk, idx, name, name_cap*, reserved, type*, data, size*) */
S(ADVAPI32, RegEnumValueA) {
    pthread_mutex_lock(&reg_mx);
    RKey *k = key_of(ARG(0));
    if (!k) { pthread_mutex_unlock(&reg_mx); RET_STD(8, 6); }
    RVal *v = k->vals; for (uint32_t i = 0; v && i < ARG(1); i++) v = v->next;
    if (!v) { pthread_mutex_unlock(&reg_mx); RET_STD(8, 259); }
    char name[256]; snprintf(name, sizeof name, "%s", v->name);
    pthread_mutex_unlock(&reg_mx);
    uint32_t cap = M4(ARG(3)); size_t n = strlen(name);
    if (n + 1 > cap) RET_STD(8, 234);
    win_utf8_to_ansi(name, GP(ARG(2)), cap); M4(ARG(3)) = (uint32_t)n;
    RET_STD(8, query_value(ARG(0), name, ARG(5), ARG(6), ARG(7), 0));
}
/* RegQueryInfoKeyA(hk, class, class_cap*, reserved, subkeys*, maxsub*, maxclass*, values*, maxname*, maxdata*, sd*, time*) */
S(ADVAPI32, RegQueryInfoKeyA) {
    pthread_mutex_lock(&reg_mx);
    RKey *k = key_of(ARG(0));
    if (!k) { pthread_mutex_unlock(&reg_mx); RET_STD(12, 6); }
    uint32_t nsub = 0, maxsub = 0, nval = 0, maxname = 0, maxdata = 0; char nm[256];
    while (child_name(ARG(0), nsub, nm, sizeof nm) == 1) { if (strlen(nm) > maxsub) maxsub = (uint32_t)strlen(nm); nsub++; }
    for (RVal *v = k->vals; v; v = v->next) { nval++; if (strlen(v->name) > maxname) maxname = (uint32_t)strlen(v->name); if (v->size > maxdata) maxdata = v->size; }
    pthread_mutex_unlock(&reg_mx);
    if (ARG(1) && ARG(2) && M4(ARG(2))) M1(ARG(1)) = 0;
    if (ARG(2)) M4(ARG(2)) = 0;
    if (ARG(4)) M4(ARG(4)) = nsub; if (ARG(5)) M4(ARG(5)) = maxsub; if (ARG(6)) M4(ARG(6)) = 0;
    if (ARG(7)) M4(ARG(7)) = nval; if (ARG(8)) M4(ARG(8)) = maxname; if (ARG(9)) M4(ARG(9)) = maxdata;
    if (ARG(10)) M4(ARG(10)) = 0; if (ARG(11)) { M4(ARG(11)) = 0; M4(ARG(11) + 4) = 0; }
    RET_STD(12, 0);
}
/* change notification: nothing else changes this registry; an event given is never signalled */
S(ADVAPI32, RegNotifyChangeKeyValue) { RET_STD(5, 0); }
S(ADVAPI32, RegFlushKey) { RET_STD(1, 0); }
S(ADVAPI32, InitializeSecurityDescriptor) { if (ARG(0)) memset(GP(ARG(0)), 0, 20); if (ARG(0)) M1(ARG(0)) = 1; RET_STD(2, 1); }
S(ADVAPI32, SetSecurityDescriptorDacl) { RET_STD(4, 1); }
S(ADVAPI32, GetUserNameA) {
    static const char nm[] = "Player";
    uint32_t cap = M4(ARG(1));
    M4(ARG(1)) = sizeof nm;
    if (cap < sizeof nm) { g_last_error = 122; RET_STD(2, 0); }
    memcpy(GP(ARG(0)), nm, sizeof nm);
    RET_STD(2, 1);
}
S(ADVAPI32, GetUserNameW) {
    uint32_t cap = M4(ARG(1));
    M4(ARG(1)) = 7;
    if (cap < 7) { g_last_error = 122; RET_STD(2, 0); }
    utf8_to_gw("Player", GP(ARG(0)), 7);
    RET_STD(2, 1);
}
static pthread_mutex_t luid_mx = PTHREAD_MUTEX_INITIALIZER;
S(ADVAPI32, AllocateLocallyUniqueId) {
    static uint64_t next = 0x10000;
    pthread_mutex_lock(&luid_mx); uint64_t v = next++; pthread_mutex_unlock(&luid_mx);
    M4(ARG(0)) = (uint32_t)v; M4(ARG(0) + 4) = (uint32_t)(v >> 32);
    RET_STD(1, 1);
}
S(ADVAPI32, OpenProcessToken) { M4(ARG(2)) = 0x00040001u; RET_STD(3, 1); }
S(ADVAPI32, GetTokenInformation) { if (ARG(4)) M4(ARG(4)) = 0; g_last_error = 87; RET_STD(5, 0); }
/* SystemFunction036 = RtlGenRandom */
S(ADVAPI32, SystemFunction036) {
    static uint64_t s = 0x9E3779B97F4A7C15ull; s ^= host_time_ns();
    for (uint32_t i = 0; i < ARG(1); i++) { s ^= s << 13; s ^= s >> 7; s ^= s << 17; M1(ARG(0) + i) = (uint8_t)s; }
    RET_STD(2, 1);
}

/* ================= OLE32 ================= */
S(OLE32, CoInitialize) { RET_STD(1, 0); }
S(OLE32, CoInitializeEx) { RET_STD(2, 0); }
S(OLE32, OleInitialize) { RET_STD(1, 0); }
S(OLE32, OleUninitialize) { RET_STD(0, 0); }
S(OLE32, CoUninitialize) { RET_STD(0, 0); }
S(OLE32, CoInitializeSecurity) { RET_STD(9, 0); }
static void guid_str(uint32_t g, char *out) {
    snprintf(out, 40, "%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X", M4(g), M2(g + 4), M2(g + 6), M1(g + 8), M1(g + 9),
             M1(g + 10), M1(g + 11), M1(g + 12), M1(g + 13), M1(g + 14), M1(g + 15));
}
/* COM classes the host provides (com.c); everything else is "not registered" */
uint32_t com_create(Cpu *c, const char *clsid, const char *iid);
S(OLE32, CoCreateInstance) {
    char cl[40], ii[40]; guid_str(ARG(0), cl); guid_str(ARG(3), ii);
    uint32_t o = com_create(c, cl, ii);
    if (ARG(4)) M4(ARG(4)) = o;
    host_log("CoCreateInstance(%s, iid %s) -> %s", cl, ii, o ? "ok" : "not registered");
    RET_STD(5, o ? 0 : 0x80040154u);                                  /* REGDB_E_CLASSNOTREG */
}
S(OLE32, CoSetProxyBlanket) { RET_STD(8, 0x80004005u); }
S(OLE32, CoCreateGuid) {
    static uint64_t s = 0; if (!s) s = host_time_ns() | 1;
    for (int i = 0; i < 16; i++) { s ^= s << 13; s ^= s >> 7; s ^= s << 17; M1(ARG(0) + (uint32_t)i) = (uint8_t)(s >> 24); }
    M1(ARG(0) + 7) = (uint8_t)((M1(ARG(0) + 7) & 0x0F) | 0x40);         /* version 4 */
    M1(ARG(0) + 8) = (uint8_t)((M1(ARG(0) + 8) & 0x3F) | 0x80);
    RET_STD(1, 0);
}
S(OLE32, CoTaskMemAlloc) { RET_STD(1, g_malloc(ARG(0) ? ARG(0) : 1)); }
S(OLE32, CoTaskMemRealloc) { RET_STD(2, g_realloc(ARG(0), ARG(1))); }
S(OLE32, CoTaskMemFree) { if (ARG(0)) g_free(ARG(0)); RET_STD(1, 0); }
/* PROPVARIANT: strings and blobs the game gets are freed; then VT_EMPTY */
S(OLE32, PropVariantClear) {
    uint32_t p = ARG(0);
    if (p) {
        uint16_t vt = M2(p);
        if ((vt == 31 || vt == 30) && M4(p + 8)) g_free(M4(p + 8));       /* VT_LPWSTR / VT_LPSTR */
        memset(GP(p), 0, 16);
    }
    RET_STD(1, 0);
}
static int hexv(int ch) { return ch >= '0' && ch <= '9' ? ch - '0' : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 : ch >= 'A' && ch <= 'F' ? ch - 'A' + 10 : -1; }
/* "{XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX}" -> GUID */
S(OLE32, CLSIDFromString) {
    char s[64]; gw_to_utf8(GP(ARG(0)), s, sizeof s);
    static const int pos[16] = { 1, 3, 5, 7, 10, 12, 15, 17, 20, 22, 25, 27, 29, 31, 33, 35 };
    if (strlen(s) != 38 || s[0] != '{' || s[37] != '}') RET_STD(2, 0x800401F3u);
    uint8_t b[16];
    for (int i = 0; i < 16; i++) { int h = hexv(s[pos[i]]), l = hexv(s[pos[i] + 1]); if (h < 0 || l < 0) RET_STD(2, 0x800401F3u); b[i] = (uint8_t)(h << 4 | l); }
    uint32_t g = ARG(1);
    M4(g) = (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3];
    M2(g + 4) = (uint16_t)(b[4] << 8 | b[5]); M2(g + 6) = (uint16_t)(b[6] << 8 | b[7]);
    for (int i = 8; i < 16; i++) M1(g + (uint32_t)i) = b[i];
    RET_STD(2, 0);
}
S(OLE32, StringFromGUID2) {
    char s[40], t[48]; guid_str(ARG(0), s); snprintf(t, sizeof t, "{%s}", s);
    if (ARG(2) < 39) RET_STD(3, 0);
    utf8_to_gw(t, GP(ARG(1)), ARG(2));
    RET_STD(3, 39);
}
/* drag and drop onto the window: accepted, nothing is ever dropped */
S(OLE32, RegisterDragDrop) { RET_STD(2, 0); }
S(OLE32, RevokeDragDrop) { RET_STD(1, 0); }
/* STGMEDIUM: tymed, union, pUnkForRelease. TYMED_HGLOBAL 1 is freed */
S(OLE32, ReleaseStgMedium) {
    uint32_t m = ARG(0);
    if (m && M4(m) == 1 && M4(m + 4) && !M4(m + 8)) g_free(M4(m + 4));
    if (m && M4(m + 8)) { uint32_t unk = M4(m + 8); guest_call(c, M4(M4(unk) + 8), 1, unk); }   /* IUnknown::Release */
    RET_STD(1, 0);
}

/* ================= SHELL32 ================= */
/* CommandLineToArgvW: one block, pointer array then the strings (freed with LocalFree) */
S(SHELL32, CommandLineToArgvW) {
    const gwchar *s = GP(ARG(0));
    uint32_t n = (uint32_t)gw_len(s);
    gwchar *buf = malloc((n + 1) * 2 * 2 + 4); uint32_t starts[512]; int argc = 0; uint32_t o = 0;
    uint32_t i = 0;
    /* the program name: up to the next space, quotes only group */
    if (n) {
        starts[argc++] = o;
        if (s[0] == '"') { i = 1; while (i < n && s[i] != '"') buf[o++] = s[i++]; if (i < n) i++; }
        else while (i < n && s[i] != ' ' && s[i] != '\t') buf[o++] = s[i++];
        buf[o++] = 0;
    }
    for (;;) {
        while (i < n && (s[i] == ' ' || s[i] == '\t')) i++;
        if (i >= n || argc >= 512) break;
        starts[argc++] = o;
        int inq = 0;
        while (i < n) {
            if (!inq && (s[i] == ' ' || s[i] == '\t')) break;
            if (s[i] == '\\') {
                uint32_t bs = 0; while (i < n && s[i] == '\\') { bs++; i++; }
                if (i < n && s[i] == '"') { for (uint32_t k = 0; k < bs / 2; k++) buf[o++] = '\\'; if (bs & 1) { buf[o++] = '"'; i++; } }
                else for (uint32_t k = 0; k < bs; k++) buf[o++] = '\\';
                continue;
            }
            if (s[i] == '"') {
                i++;
                if (inq && i < n && s[i] == '"') { buf[o++] = '"'; i++; }   /* "" inside quotes */
                else inq = !inq;
                continue;
            }
            buf[o++] = s[i++];
        }
        buf[o++] = 0;
    }
    if (!argc) { starts[argc++] = o; buf[o++] = 0; }
    uint32_t blk = g_malloc(4 * ((uint32_t)argc + 1) + o * 2);
    uint32_t strs = blk + 4 * ((uint32_t)argc + 1);
    memcpy(GP(strs), buf, o * 2);
    for (int k = 0; k < argc; k++) M4(blk + 4 * (uint32_t)k) = strs + 2 * starts[k];
    M4(blk + 4 * (uint32_t)argc) = 0;
    free(buf);
    if (ARG(1)) M4(ARG(1)) = (uint32_t)argc;
    RET_STD(2, blk);
}
S(SHELL32, DragAcceptFiles) { RET_STD(2, 0); }
S(SHELL32, DragFinish) { RET_STD(1, 0); }
S(SHELL32, DragQueryFileA) { if (ARG(2) && ARG(3)) M1(ARG(2)) = 0; RET_STD(4, 0); }
S(SHELL32, DragQueryFileW) { if (ARG(2) && ARG(3)) M2(ARG(2)) = 0; RET_STD(4, 0); }
/* folders the game may ask for: all inside the game's C:\L4D2 tree, so they land in the user layer */
static const char *folder_of_csidl(uint32_t csidl) {
    switch (csidl & 0xff) {
    case 0x05: return "C:\\L4D2\\profile\\Documents";               /* CSIDL_PERSONAL */
    case 0x1A: return "C:\\L4D2\\profile\\AppData\\Roaming";        /* CSIDL_APPDATA */
    case 0x1C: return "C:\\L4D2\\profile\\AppData\\Local";          /* CSIDL_LOCAL_APPDATA */
    case 0x23: return "C:\\L4D2\\profile\\ProgramData";             /* CSIDL_COMMON_APPDATA */
    case 0x2E: return "C:\\L4D2\\profile\\Public\\Documents";       /* CSIDL_COMMON_DOCUMENTS */
    case 0x10: case 0x00: return "C:\\L4D2\\profile\\Desktop";      /* CSIDL_DESKTOPDIRECTORY, DESKTOP */
    case 0x27: return "C:\\L4D2\\profile\\Pictures";                /* CSIDL_MYPICTURES */
    case 0x0D: return "C:\\L4D2\\profile\\Music";
    case 0x0E: return "C:\\L4D2\\profile\\Videos";
    case 0x28: return "C:\\L4D2\\profile";                           /* CSIDL_PROFILE */
    case 0x24: return "C:\\Windows";
    case 0x25: case 0x29: return "C:\\Windows\\System32";
    case 0x26: case 0x2A: return "C:\\Program Files (x86)";
    case 0x14: return "C:\\Windows\\Fonts";
    case 0x20: return "C:\\L4D2\\profile\\AppData\\Local\\Microsoft\\Windows\\INetCache";
    }
    return 0;
}
S(SHELL32, SHGetSpecialFolderPathA) {
    const char *f = folder_of_csidl(ARG(2));
    if (!f) { M1(ARG(1)) = 0; RET_STD(4, 0); }
    win_utf8_to_ansi(f, GP(ARG(1)), 260);
    RET_STD(4, 1);
}
S(SHELL32, SHGetSpecialFolderPathW) {
    const char *f = folder_of_csidl(ARG(2));
    if (!f) { M2(ARG(1)) = 0; RET_STD(4, 0); }
    utf8_to_gw(f, GP(ARG(1)), 260);
    RET_STD(4, 1);
}
S(SHELL32, SHGetFolderPathA) {
    const char *f = folder_of_csidl(ARG(1));
    if (!f) { M1(ARG(4)) = 0; RET_STD(5, 0x80070057u); }
    win_utf8_to_ansi(f, GP(ARG(4)), 260);
    RET_STD(5, 0);
}
S(SHELL32, SHGetFolderPathW) {
    const char *f = folder_of_csidl(ARG(1));
    if (!f) { M2(ARG(4)) = 0; RET_STD(5, 0x80070057u); }
    utf8_to_gw(f, GP(ARG(4)), 260);
    RET_STD(5, 0);
}
/* SHGetKnownFolderPath(KNOWNFOLDERID*, flags, token, PWSTR*): the result is CoTaskMemAlloc memory */
S(SHELL32, SHGetKnownFolderPath) {
    static const struct { uint32_t d1; uint32_t csidl; } kf[] = {
        { 0xFDD39AD0, 0x05 }, { 0x3EB685DB, 0x1A }, { 0xF1B32785, 0x1C }, { 0x62AB5D82, 0x23 }, { 0xB4BFCC3A, 0x10 },
        { 0x33E28130, 0x27 }, { 0x4BD8D571, 0x0D }, { 0x18989B1D, 0x0E }, { 0x5E6C858F, 0x28 }, { 0xF38BF404, 0x24 },
        { 0x1AC14E77, 0x25 }, { 0x7C5A40EF, 0x26 }, { 0xFD228CB7, 0x14 }, { 0xED4824AF, 0x2E }, { 0xA520A1A4, 0x1C },
    };
    uint32_t id = M4(ARG(0)); const char *f = 0;
    for (size_t i = 0; i < sizeof kf / sizeof kf[0]; i++) if (kf[i].d1 == id) f = folder_of_csidl(kf[i].csidl);
    if (!f) { M4(ARG(3)) = 0; RET_STD(4, 0x80070002u); }
    if (id == 0xA520A1A4) f = "C:\\L4D2\\profile\\AppData\\LocalLow";
    uint32_t n = (uint32_t)strlen(f) + 1, p = g_malloc(n * 2);
    utf8_to_gw(f, GP(p), n);
    M4(ARG(3)) = p;
    RET_STD(4, 0);
}
/* SHGetFileInfo: attributes / display name / type name only; no icons (system image list) */
static uint32_t file_info(uint32_t path, uint32_t attrs, uint32_t out, uint32_t flags, int wide) {
    char p[1024] = "";
    if (wide) gw_to_utf8(GP(path), p, sizeof p); else win_ansi_to_utf8(GP(path), p, sizeof p);
    uint32_t sz = wide ? 692 : 352;
    memset(GP(out), 0, sz);
    if (flags & 0x4000) {                                        /* SHGFI_SYSICONINDEX: no image list */
        return 0;
    }
    const char *base = p; for (const char *q = p; *q; q++) if (*q == '\\' || *q == '/') base = q + 1;
    const char *ext = strrchr(base, '.');
    char type[80];
    if (ext && ext[1]) { snprintf(type, sizeof type, "%s File", ext + 1); for (char *t = type; *t && *t != ' '; t++) *t = (char)toupper((unsigned char)*t); }
    else snprintf(type, sizeof type, "File");
    if (flags & 0x10) M4(out + 8) = (attrs & 0x10) ? 0x10 : 0x20;           /* SHGFI_USEFILEATTRIBUTES path given */
    if (wide) { utf8_to_gw(base, GP(out + 12), 260); utf8_to_gw(type, GP(out + 12 + 520), 80); }
    else { win_utf8_to_ansi(base, GP(out + 12), 260); win_utf8_to_ansi(type, GP(out + 12 + 260), 80); }
    return 1;
}
S(SHELL32, SHGetFileInfoA) { RET_STD(5, file_info(ARG(0), ARG(1), ARG(2), ARG(4), 0)); }
S(SHELL32, SHGetFileInfoW) { RET_STD(5, file_info(ARG(0), ARG(1), ARG(2), ARG(4), 1)); }
/* ShellExecute (open a web page, a folder, Steam): nothing is started from the port; logged.
 * The answer is "file not found" (2), so the game knows nothing opened. */
static void exec_log(const char *verb, const char *file, const char *params) {
    host_log("ShellExecute(%s, \"%s\" %s): not started", verb[0] ? verb : "open", file, params);
}
S(SHELL32, ShellExecuteA) {
    char v[64] = "", f[1024] = "", p[1024] = "";
    if (ARG(1)) win_ansi_to_utf8(GP(ARG(1)), v, sizeof v);
    if (ARG(2)) win_ansi_to_utf8(GP(ARG(2)), f, sizeof f);
    if (ARG(3)) win_ansi_to_utf8(GP(ARG(3)), p, sizeof p);
    exec_log(v, f, p);
    RET_STD(6, 2);
}
S(SHELL32, ShellExecuteW) {
    char v[64] = "", f[1024] = "", p[1024] = "";
    if (ARG(1)) gw_to_utf8(GP(ARG(1)), v, sizeof v);
    if (ARG(2)) gw_to_utf8(GP(ARG(2)), f, sizeof f);
    if (ARG(3)) gw_to_utf8(GP(ARG(3)), p, sizeof p);
    exec_log(v, f, p);
    RET_STD(6, 2);
}
/* SHELLEXECUTEINFOA: cbSize, fMask, hwnd, lpVerb, lpFile, lpParameters, lpDirectory, nShow, hInstApp ... hProcess(+56) */
S(SHELL32, ShellExecuteExA) {
    uint32_t i = ARG(0);
    char v[64] = "", f[1024] = "", p[1024] = "";
    if (M4(i + 12)) win_ansi_to_utf8(GP(M4(i + 12)), v, sizeof v);
    if (M4(i + 16)) win_ansi_to_utf8(GP(M4(i + 16)), f, sizeof f);
    if (M4(i + 20)) win_ansi_to_utf8(GP(M4(i + 20)), p, sizeof p);
    exec_log(v, f, p);
    M4(i + 32) = 2;
    if (M4(i) >= 60) M4(i + 56) = 0;
    g_last_error = 2;
    RET_STD(1, 0);
}
S(SHELL32, Shell_NotifyIconA) { RET_STD(2, 1); }
S(SHELL32, Shell_NotifyIconW) { RET_STD(2, 1); }
/* ordinal 680 = IsUserAnAdmin: no */
S(SHELL32, ordinal_680) { RET_STD(0, 0); }
S(SHELL32, IsUserAnAdmin) { RET_STD(0, 0); }
S(SHELL32, SHCreateDirectoryExA) { RET_STD(3, 0); }

/* ================= IMM32: no input method editor (US keyboard) ================= */
#define HIMC 0x000B0001u
S(IMM32, ImmGetContext) { RET_STD(1, HIMC); }
S(IMM32, ImmReleaseContext) { RET_STD(2, 1); }
S(IMM32, ImmCreateContext) { RET_STD(0, HIMC + 2); }
S(IMM32, ImmDestroyContext) { RET_STD(1, 1); }
S(IMM32, ImmAssociateContext) { static uint32_t cur = HIMC; uint32_t o = cur; cur = ARG(1); RET_STD(2, o); }
S(IMM32, ImmAssociateContextEx) { RET_STD(3, 1); }
S(IMM32, ImmIsIME) { RET_STD(1, 0); }
S(IMM32, ImmIsUIMessageA) { RET_STD(4, 0); }
S(IMM32, ImmIsUIMessageW) { RET_STD(4, 0); }
S(IMM32, ImmGetCompositionStringW) { RET_STD(4, 0); }
S(IMM32, ImmGetCompositionStringA) { RET_STD(4, 0); }
S(IMM32, ImmGetCandidateListCountW) { if (ARG(1)) M4(ARG(1)) = 0; RET_STD(2, 0); }
S(IMM32, ImmGetCandidateListW) { RET_STD(4, 0); }
S(IMM32, ImmGetConversionStatus) { if (ARG(1)) M4(ARG(1)) = 0; if (ARG(2)) M4(ARG(2)) = 0; RET_STD(3, 1); }
S(IMM32, ImmSetConversionStatus) { RET_STD(3, 1); }
S(IMM32, ImmGetOpenStatus) { RET_STD(1, 0); }
S(IMM32, ImmSetOpenStatus) { RET_STD(2, 1); }
S(IMM32, ImmGetProperty) { RET_STD(2, 0); }
S(IMM32, ImmNotifyIME) { RET_STD(4, 1); }
S(IMM32, ImmSetCandidateWindow) { RET_STD(2, 1); }
S(IMM32, ImmSetCompositionWindow) { RET_STD(2, 1); }
S(IMM32, ImmGetDefaultIMEWnd) { RET_STD(1, 0); }

const ShimEnt shims_win_adv[] = {
    E(ADVAPI32, RegOpenKeyExA), E(ADVAPI32, RegOpenKeyExW), E(ADVAPI32, RegOpenKeyA), E(ADVAPI32, RegOpenKeyW),
    E(ADVAPI32, RegCreateKeyA), E(ADVAPI32, RegCreateKeyW), E(ADVAPI32, RegCreateKeyExA), E(ADVAPI32, RegCreateKeyExW),
    E(ADVAPI32, RegCloseKey), E(ADVAPI32, RegQueryValueExA), E(ADVAPI32, RegQueryValueExW), E(ADVAPI32, RegSetValueExA),
    E(ADVAPI32, RegSetValueExW), E(ADVAPI32, RegDeleteValueA), E(ADVAPI32, RegDeleteValueW), E(ADVAPI32, RegDeleteKeyA),
    E(ADVAPI32, RegDeleteKeyW), E(ADVAPI32, RegEnumKeyA), E(ADVAPI32, RegEnumKeyW), E(ADVAPI32, RegEnumKeyExA),
    E(ADVAPI32, RegEnumKeyExW), E(ADVAPI32, RegEnumValueA), E(ADVAPI32, RegQueryInfoKeyA), E(ADVAPI32, RegNotifyChangeKeyValue),
    E(ADVAPI32, RegFlushKey), E(ADVAPI32, InitializeSecurityDescriptor), E(ADVAPI32, SetSecurityDescriptorDacl),
    E(ADVAPI32, GetUserNameA), E(ADVAPI32, GetUserNameW), E(ADVAPI32, AllocateLocallyUniqueId), E(ADVAPI32, OpenProcessToken),
    E(ADVAPI32, GetTokenInformation), E(ADVAPI32, SystemFunction036),
    E(SHLWAPI, SHDeleteKeyA), E(SHLWAPI, SHDeleteKeyW),
    E(OLE32, CoInitialize), E(OLE32, CoInitializeEx), E(OLE32, OleInitialize), E(OLE32, OleUninitialize), E(OLE32, CoUninitialize),
    E(OLE32, CoInitializeSecurity), E(OLE32, CoCreateInstance), E(OLE32, CoSetProxyBlanket), E(OLE32, CoCreateGuid),
    E(OLE32, CoTaskMemAlloc), E(OLE32, CoTaskMemRealloc), E(OLE32, CoTaskMemFree), E(OLE32, PropVariantClear),
    E(OLE32, CLSIDFromString), E(OLE32, StringFromGUID2), E(OLE32, RegisterDragDrop), E(OLE32, RevokeDragDrop),
    E(OLE32, ReleaseStgMedium),
    E(SHELL32, CommandLineToArgvW), E(SHELL32, DragAcceptFiles), E(SHELL32, DragFinish), E(SHELL32, DragQueryFileA),
    E(SHELL32, DragQueryFileW), E(SHELL32, SHGetSpecialFolderPathA), E(SHELL32, SHGetSpecialFolderPathW),
    E(SHELL32, SHGetFolderPathA), E(SHELL32, SHGetFolderPathW), E(SHELL32, SHGetKnownFolderPath), E(SHELL32, SHGetFileInfoA),
    E(SHELL32, SHGetFileInfoW), E(SHELL32, ShellExecuteA), E(SHELL32, ShellExecuteW), E(SHELL32, ShellExecuteExA),
    E(SHELL32, Shell_NotifyIconA), E(SHELL32, Shell_NotifyIconW), E(SHELL32, ordinal_680), E(SHELL32, IsUserAnAdmin),
    E(SHELL32, SHCreateDirectoryExA),
    E(IMM32, ImmGetContext), E(IMM32, ImmReleaseContext), E(IMM32, ImmCreateContext), E(IMM32, ImmDestroyContext),
    E(IMM32, ImmAssociateContext), E(IMM32, ImmAssociateContextEx), E(IMM32, ImmIsIME), E(IMM32, ImmIsUIMessageA),
    E(IMM32, ImmIsUIMessageW), E(IMM32, ImmGetCompositionStringW), E(IMM32, ImmGetCompositionStringA),
    E(IMM32, ImmGetCandidateListCountW), E(IMM32, ImmGetCandidateListW), E(IMM32, ImmGetConversionStatus),
    E(IMM32, ImmSetConversionStatus), E(IMM32, ImmGetOpenStatus), E(IMM32, ImmSetOpenStatus), E(IMM32, ImmGetProperty),
    E(IMM32, ImmNotifyIME), E(IMM32, ImmSetCandidateWindow), E(IMM32, ImmSetCompositionWindow), E(IMM32, ImmGetDefaultIMEWnd),
    { 0, 0, 0 }
};
