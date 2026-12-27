/* Shim helpers: guest callbacks, UTF-16, printf formatting from guest arguments, paths,
 * handles, time. */
#include "shim.h"
#include <stdarg.h>
#include <time.h>
#include <ctype.h>
#include <strings.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <windows.h>
#endif

uint32_t g_last_error;

uint32_t guest_call(Cpu *c, uint32_t fn, int nargs, ...) {
    uint32_t args[16];
    va_list ap; va_start(ap, nargs);
    for (int i = 0; i < nargs && i < 16; i++) args[i] = va_arg(ap, uint32_t);
    va_end(ap);
    cpu_call(c, fn, nargs, args);
    return EAX;
}

size_t gw_len(const gwchar *s) { size_t n = 0; while (s[n]) n++; return n; }

void gw_to_utf8(const gwchar *s, char *out, size_t cap) {
    size_t o = 0;
    while (*s && o + 4 < cap) {
        uint32_t cp = *s++;
        if (cp >= 0xD800 && cp < 0xDC00 && *s >= 0xDC00 && *s < 0xE000) cp = 0x10000 + ((cp - 0xD800) << 10) + (*s++ - 0xDC00);
        if (cp < 0x80) out[o++] = (char)cp;
        else if (cp < 0x800) { out[o++] = (char)(0xC0 | cp >> 6); out[o++] = (char)(0x80 | (cp & 63)); }
        else if (cp < 0x10000) { out[o++] = (char)(0xE0 | cp >> 12); out[o++] = (char)(0x80 | (cp >> 6 & 63)); out[o++] = (char)(0x80 | (cp & 63)); }
        else { out[o++] = (char)(0xF0 | cp >> 18); out[o++] = (char)(0x80 | (cp >> 12 & 63)); out[o++] = (char)(0x80 | (cp >> 6 & 63)); out[o++] = (char)(0x80 | (cp & 63)); }
    }
    if (cap) out[o] = 0;
}

void utf8_to_gw(const char *s, gwchar *out, size_t cap) {
    size_t o = 0;
    const unsigned char *p = (const unsigned char *)s;
    while (*p && o + 2 < cap) {
        uint32_t cp;
        if (*p < 0x80) cp = *p++;
        else if ((*p & 0xE0) == 0xC0 && p[1]) { cp = (*p & 31) << 6 | (p[1] & 63); p += 2; }
        else if ((*p & 0xF0) == 0xE0 && p[1] && p[2]) { cp = (*p & 15) << 12 | (p[1] & 63) << 6 | (p[2] & 63); p += 3; }
        else if ((*p & 0xF8) == 0xF0 && p[1] && p[2] && p[3]) { cp = (*p & 7) << 18 | (p[1] & 63) << 12 | (p[2] & 63) << 6 | (p[3] & 63); p += 4; }
        else cp = *p++;                       /* not UTF-8: take the byte as Latin-1 */
        if (cp >= 0x10000) { cp -= 0x10000; out[o++] = (gwchar)(0xD800 + (cp >> 10)); out[o++] = (gwchar)(0xDC00 + (cp & 0x3ff)); }
        else out[o++] = (gwchar)cp;
    }
    if (cap) out[o] = 0;
}

/* ---- formatting ----
 * One engine for the narrow and wide printf families. Each conversion is rendered with the
 * host's snprintf using a rebuilt narrow format; %s / %S take guest strings. */
typedef struct { char *o; size_t cap, n; } Out;
static void put(Out *w, const char *s, size_t len) {
    for (size_t i = 0; i < len; i++) { if (w->n + 1 < w->cap) w->o[w->n] = s[i]; w->n++; }
}

static int vformat_core(Out *w, const uint32_t *fmt, int wide_default, uint32_t va) {
    /* fmt is the format widened to 32-bit units so both callers share this loop */
    while (*fmt) {
        if (*fmt != '%') {
            char u[8]; gwchar one[2] = { (gwchar)*fmt, 0 };
            if (*fmt < 0x80) { u[0] = (char)*fmt; put(w, u, 1); } else { gw_to_utf8(one, u, sizeof u); put(w, u, strlen(u)); }
            fmt++; continue;
        }
        fmt++;
        if (*fmt == '%') { put(w, "%", 1); fmt++; continue; }
        char spec[40]; int si = 0; spec[si++] = '%';
        while (*fmt && strchr("-+ #0", (int)*fmt) && si < 8) spec[si++] = (char)*fmt++;
        if (*fmt == '*') { si += snprintf(spec + si, 12, "%d", (int)M4(va)); va += 4; fmt++; }
        else while (*fmt >= '0' && *fmt <= '9' && si < 16) spec[si++] = (char)*fmt++;
        if (*fmt == '.') {
            spec[si++] = '.'; fmt++;
            if (*fmt == '*') { si += snprintf(spec + si, 12, "%d", (int)M4(va)); va += 4; fmt++; }
            else while (*fmt >= '0' && *fmt <= '9' && si < 24) spec[si++] = (char)*fmt++;
        }
        int size = 0;                          /* 0 int, 1 long long, -1 short, 'l' / 'w' / 'h' string width */
        int lmod = 0, hmod = 0;
        for (;;) {
            if (*fmt == 'l') { lmod++; fmt++; }
            else if (*fmt == 'h') { hmod++; fmt++; }
            else if (*fmt == 'I' && fmt[1] == '6' && fmt[2] == '4') { size = 1; fmt += 3; }
            else if (*fmt == 'I' && fmt[1] == '3' && fmt[2] == '2') { fmt += 3; }
            else if (*fmt == 'L' || *fmt == 'z' || *fmt == 't' || *fmt == 'w') { if (*fmt == 'w') lmod++; fmt++; }
            else break;
        }
        if (lmod >= 2) size = 1;
        char conv = (char)*fmt;
        if (!conv) break;
        fmt++;
        char buf[512];
        switch (conv) {
        case 'd': case 'i': case 'u': case 'x': case 'X': case 'o':
            if (size == 1) {
                uint64_t v = M8(va); va += 8;
                spec[si++] = 'l'; spec[si++] = 'l'; spec[si++] = conv; spec[si] = 0;
                snprintf(buf, sizeof buf, spec, (unsigned long long)v);
            } else {
                uint32_t v = M4(va); va += 4;
                if (hmod == 1) v = (conv == 'd' || conv == 'i') ? (uint32_t)(int16_t)v : (uint16_t)v;
                spec[si++] = conv; spec[si] = 0;
                snprintf(buf, sizeof buf, spec, v);
            }
            put(w, buf, strlen(buf)); break;
        case 'p': { uint32_t v = M4(va); va += 4; snprintf(buf, sizeof buf, "%08X", v); put(w, buf, strlen(buf)); break; }
        case 'e': case 'E': case 'f': case 'g': case 'G': {
            double v = F8(M8(va)); va += 8;
            spec[si++] = conv; spec[si] = 0;
            snprintf(buf, sizeof buf, spec, v);
            put(w, buf, strlen(buf)); break;
        }
        case 'c': case 'C': {
            uint32_t v = M4(va); va += 4;
            int isw = (conv == 'C') ? !wide_default : wide_default;
            if (lmod) isw = 1; if (hmod) isw = 0;
            gwchar one[2] = { (gwchar)(isw ? v & 0xffff : v & 0xff), 0 };
            gw_to_utf8(one, buf, sizeof buf); put(w, buf, strlen(buf)); break;
        }
        case 's': case 'S': {
            uint32_t p = M4(va); va += 4;
            int isw = (conv == 'S') ? !wide_default : wide_default;
            if (lmod) isw = 1; if (hmod) isw = 0;
            char *str; char *tmp = 0;
            if (!p) str = "(null)";
            else if (isw) { size_t n = gw_len(GP(p)); tmp = malloc(n * 4 + 4); gw_to_utf8(GP(p), tmp, n * 4 + 4); str = tmp; }
            else str = GP(p);
            spec[si++] = 's'; spec[si] = 0;
            int need = snprintf(0, 0, spec, str);
            char *big = malloc((size_t)need + 1);
            snprintf(big, (size_t)need + 1, spec, str);
            put(w, big, (size_t)need);
            free(big); free(tmp); break;
        }
        case 'n': va += 4; break;
        default: put(w, "?", 1); break;
        }
    }
    if (w->cap) w->o[w->n < w->cap ? w->n : w->cap - 1] = 0;
    return (int)w->n;
}

int g_vformat(char *out, size_t cap, const char *fmt, uint32_t va) {
    size_t n = strlen(fmt);
    uint32_t *f = malloc((n + 1) * 4);
    for (size_t i = 0; i <= n; i++) f[i] = (unsigned char)fmt[i];
    Out w = { out, cap, 0 };
    int r = vformat_core(&w, f, 0, va);
    free(f);
    return r;
}

int g_vformat_w(gwchar *out, size_t cap, const gwchar *fmt, uint32_t va) {
    size_t n = gw_len(fmt);
    uint32_t *f = malloc((n + 1) * 4);
    for (size_t i = 0; i <= n; i++) f[i] = fmt[i];
    size_t bcap = 8192;
    char *tmp = malloc(bcap);
    Out w = { tmp, bcap, 0 };
    vformat_core(&w, f, 1, va);
    free(f);
    gwchar *wide = malloc((strlen(tmp) + 2) * sizeof(gwchar));
    utf8_to_gw(tmp, wide, strlen(tmp) + 2);
    size_t len = gw_len(wide);
    if (cap) {
        size_t cp = len < cap - 1 ? len : cap - 1;
        memcpy(out, wide, cp * sizeof(gwchar)); out[cp] = 0;
    }
    free(wide); free(tmp);
    return (int)len;
}

/* stat() that also finds the file when its name differs only in case: the game asks for
 * "media/EN_US/..." while the folder is "Media" (Windows does not care; the Quest's storage may). */
#include <dirent.h>                      /* mingw has it too (addons_scan) */
int host_stat_nocase(const char *path, struct stat *st) {
    if (!stat(path, st)) return 0;
#ifdef _WIN32
    return -1;
#else
    char out[1200] = "", rest[1200]; snprintf(rest, sizeof rest, "%s", path);
    char *save = 0, *part = strtok_r(rest, "/", &save);
    if (path[0] == '/') strcpy(out, "");
    else strcpy(out, ".");
    for (; part; part = strtok_r(0, "/", &save)) {
        DIR *d = opendir(out[0] ? out : "/"); if (!d) return -1;
        struct dirent *e; int found = 0;
        while ((e = readdir(d))) if (!strcasecmp(e->d_name, part)) { found = 1; break; }
        if (found) { size_t l = strlen(out); snprintf(out + l, sizeof out - l, "/%s", e->d_name); }
        closedir(d);
        if (!found) return -1;
    }
    return stat(out, st);
#endif
}
/* ---- the game folder as the game sees it: three layers ----
 *   1. user folder (g_user_dir): everything the game and the mod write (cfg, logs, caches, the
 *      mod's vr/config.txt). Read first, so a written file replaces the one below it.
 *   2. port folder (g_mod_dir): the bundled L4D2VR files, laid out like the game folder
 *      (vr/, left4dead2/cfg/cam.cfg, left4dead2/sound/vrmod, ...).
 *   3. the copied base game (g_game_dir), read only.
 * The game believes it lives in C:\L4D2 (GAME_WIN_DIR). Writes never reach layers 2 and 3. */
char g_user_dir[1024];
static const char *layer_dir(int i) { return i == 0 ? g_user_dir : i == 1 ? g_mod_dir : g_game_dir; }

/* the path relative to the game folder for a host path inside any layer, or 0 */
const char *host_layer_rel(const char *hp) {
    for (int i = 0; i < 3; i++) {
        const char *d = layer_dir(i); size_t n = strlen(d);
        if (n && !strncasecmp(hp, d, n) && (hp[n] == '/' || !hp[n])) return hp[n] ? hp + n + 1 : hp + n;
    }
    return 0;
}
/* exists in some casing? fills `out` with the real path (Android storage is case-sensitive,
 * the game is not) */
static int resolve_nocase(const char *path, char *out, size_t cap) {
    struct stat st;
    if (!stat(path, &st)) { snprintf(out, cap, "%s", path); return 1; }
#ifdef _WIN32
    return 0;
#else
    char res[1200] = "", rest[1200]; snprintf(rest, sizeof rest, "%s", path);
    char *save = 0, *part = strtok_r(rest, "/", &save);
    if (path[0] != '/') strcpy(res, ".");
    for (; part; part = strtok_r(0, "/", &save)) {
        /* the exact name first: Android apps may not list /data (opendir fails), so a walk that
         * scans every folder from / never found the APK's "vr" folder asked for as "VR" (headset:
         * no controller bindings, the game's error box could not be answered) */
        { char ex[1200]; snprintf(ex, sizeof ex, "%s/%s", res, part); struct stat s2;
          if (!lstat(ex, &s2)) { snprintf(res, sizeof res, "%s", ex); continue; } }
        DIR *d = opendir(res[0] ? res : "/"); if (!d) return 0;
        struct dirent *e; int found = 0;
        while ((e = readdir(d))) if (!strcasecmp(e->d_name, part)) { found = 1; break; }
        if (found) { size_t l = strlen(res); snprintf(res + l, sizeof res - l, "/%s", e->d_name); }
        closedir(d);
        if (!found) return 0;
    }
    snprintf(out, cap, "%s", res);
    return 1;
#endif
}
static void mkdir_parents(const char *path) {
    char t[1200]; snprintf(t, sizeof t, "%s", path);
    for (char *p = t + 1; *p; p++)
        if (*p == '/') {
            *p = 0;
#ifdef _WIN32
            if (!(p == t + 2 && t[1] == ':')) mkdir(t);
#else
            mkdir(t, 0777);
#endif
            *p = '/';
        }
}
/* The user folder (layer 1, see host_path): L4D2_USER_DIR, else %LOCALAPPDATA%\l4d2vr-port\Game
 * on PC. The Quest build sets L4D2_USER_DIR to the app's own storage. Created if missing. */
void host_user_dir_init(void) {
    const char *e = getenv("L4D2_USER_DIR");
#ifdef _WIN32
    const char *la = getenv("LOCALAPPDATA");
    if (e) snprintf(g_user_dir, sizeof g_user_dir, "%s", e);
    else if (la) snprintf(g_user_dir, sizeof g_user_dir, "%s/l4d2vr-port/Game", la);
#else
    if (e) snprintf(g_user_dir, sizeof g_user_dir, "%s", e);
#endif
    for (char *q = g_user_dir; *q; q++) if (*q == '\\') *q = '/';
    if (!g_user_dir[0]) host_fatal("no user folder (set L4D2_USER_DIR)");
    char t[1100]; snprintf(t, sizeof t, "%s/x", g_user_dir); mkdir_parents(t);
    host_log("user folder: %s", g_user_dir);
}
/* A write to `hp` (a path host_path gave): the same relative path in the user folder, parents
 * created, and the file copied up first when it exists in a lower layer (opened for update). */
void host_user_layer_changed(void);
void host_write_redirect(char *hp, size_t cap) {
    host_user_layer_changed();
    const char *rel = host_layer_rel(hp);
    char u[1200];
    if (!rel) {
        /* outside the game folder (e.g. %TEMP%, C:\Users\...): kept inside the user folder too */
        const char *p = hp; if (isalpha((unsigned char)p[0]) && p[1] == ':') p += 2;
        while (*p == '/') p++;
        snprintf(u, sizeof u, "%s/_abs/%s", g_user_dir, p);
    } else snprintf(u, sizeof u, "%s/%s", g_user_dir, rel);
    if (!strcmp(u, hp)) { mkdir_parents(u); return; }
    mkdir_parents(u);
    struct stat st, su;
    if (rel && !stat(hp, &st) && S_ISREG(st.st_mode) && stat(u, &su)) {
        FILE *in = fopen(hp, "rb"), *out = in ? fopen(u, "wb") : 0;
        if (in && out) { char buf[65536]; size_t n; while ((n = fread(buf, 1, sizeof buf, in)) > 0) fwrite(buf, 1, n, out); }
        if (in) fclose(in);
        if (out) fclose(out);
    }
    snprintf(hp, cap, "%s", u);
}
/* kept for the copied shims: every write now goes through host_write_redirect */
void host_check_write(const char *hp) { (void)hp; }

/* resolve_nocase for the read-only layers (mod files, base game), remembered: the engine probes
 * thousands of names that do not exist (every search path, every DLC folder), and each miss was
 * a chain of stat/opendir calls on the Quest's FUSE storage (headset profile 2026-12-16: 9% of
 * a level load). Those folders do not change while the game runs. */
typedef struct { uint64_t h; char *key, *val; unsigned gen; int user; } RcEnt;
static RcEnt *rc_tab; static uint32_t rc_cap, rc_n;
/* the user layer (saves, configs) changes while the game runs: its entries only count while the
 * generation they were made in is current; every write/delete/mkdir there bumps it */
static volatile unsigned rc_user_gen;
void host_user_layer_changed(void) { __atomic_add_fetch(&rc_user_gen, 1, __ATOMIC_SEQ_CST); }

/* ---- folder listings of the read-only layers (port files, base game), read once ----
 * A level load asked for thousands of different names, most of them missing; each new name cost a
 * stat, an lstat per path part and a whole-folder scan on the Quest's FUSE storage (headset load
 * profile 2026-12-18: ~18 s of a 58 s start-to-play). With every folder listed once, a lookup is
 * a few hash probes. L4D2_DIRCACHE=0 = the old way. */
static uint64_t rc_hash(const char *s);
#ifndef _WIN32
typedef struct { uint64_t lh; char *name; unsigned char isdir; } DcEnt;
typedef struct { uint64_t h; char *path; DcEnt *e; uint32_t cap; int ok; } DcDir;
static DcDir *dc_tab; static uint32_t dc_cap, dc_n;
static pthread_mutex_t dc_mx = PTHREAD_MUTEX_INITIALIZER;
static int dc_on = -1;
static uint64_t dc_hash(const char *s) { uint64_t h = 1469598103934665603ull; for (; *s; s++) h = (h ^ (uint8_t)*s) * 1099511628211ull; return h | 1; }
static void dc_read(DcDir *d) {
    DIR *dir = opendir(d->path);
    if (!dir) { d->ok = 0; return; }
    uint32_t n = 0, cap = 16; DcEnt *e = calloc(cap, sizeof *e);
    struct dirent *x;
    while ((x = readdir(dir))) {
        if (!strcmp(x->d_name, ".") || !strcmp(x->d_name, "..")) continue;
        if ((n + 1) * 2 > cap) {
            uint32_t nc = cap * 2; DcEnt *ne = calloc(nc, sizeof *ne);
            for (uint32_t i = 0; i < cap; i++) if (e[i].lh) { uint32_t j = (uint32_t)e[i].lh & (nc - 1); while (ne[j].lh) j = (j + 1) & (nc - 1); ne[j] = e[i]; }
            free(e); e = ne; cap = nc;
        }
        int isdir = x->d_type == DT_DIR;
        if (x->d_type == DT_UNKNOWN || x->d_type == DT_LNK) {
            char p[1400]; struct stat st; snprintf(p, sizeof p, "%s/%s", d->path, x->d_name);
            isdir = !stat(p, &st) && S_ISDIR(st.st_mode);
        }
        uint64_t lh = rc_hash(x->d_name);
        uint32_t j = (uint32_t)lh & (cap - 1); while (e[j].lh) j = (j + 1) & (cap - 1);
        e[j].lh = lh; e[j].name = strdup(x->d_name); e[j].isdir = (unsigned char)isdir; n++;
    }
    closedir(dir);
    d->e = e; d->cap = cap; d->ok = 1;
}
/* the listing of real folder `path` (under dc_mx) */
static DcDir *dc_dir(const char *path) {
    uint64_t h = dc_hash(path);
    if (dc_tab) for (uint32_t i = (uint32_t)h & (dc_cap - 1); dc_tab[i].h; i = (i + 1) & (dc_cap - 1))
        if (dc_tab[i].h == h && !strcmp(dc_tab[i].path, path)) return &dc_tab[i];
    if ((dc_n + 1) * 2 > dc_cap) {
        uint32_t nc = dc_cap ? dc_cap * 2 : 1024; DcDir *nt = calloc(nc, sizeof *nt);
        for (uint32_t i = 0; i < dc_cap; i++) if (dc_tab[i].h) { uint32_t j = (uint32_t)dc_tab[i].h & (nc - 1); while (nt[j].h) j = (j + 1) & (nc - 1); nt[j] = dc_tab[i]; }
        free(dc_tab); dc_tab = nt; dc_cap = nc;
    }
    uint32_t i = (uint32_t)h & (dc_cap - 1); while (dc_tab[i].h) i = (i + 1) & (dc_cap - 1);
    dc_tab[i].h = h; dc_tab[i].path = strdup(path); dc_n++;
    dc_read(&dc_tab[i]);
    return &dc_tab[i];
}
static const DcEnt *dc_find(const DcDir *d, const char *name) {
    uint64_t lh = rc_hash(name); const DcEnt *any = 0;
    for (uint32_t j = (uint32_t)lh & (d->cap - 1); d->e[j].lh; j = (j + 1) & (d->cap - 1))
        if (d->e[j].lh == lh && !strcasecmp(d->e[j].name, name)) { if (!strcmp(d->e[j].name, name)) return &d->e[j]; if (!any) any = &d->e[j]; }
    return any;
}
/* path inside a read-only layer: 1 found (real-case path in out, *isdir), 0 missing, -1 not
 * answerable here (other folder, "..", a folder that cannot be listed) */
int host_ro_lookup(const char *path, char *out, size_t cap, int *isdir) {
    if (dc_on < 0) { const char *e = getenv("L4D2_DIRCACHE"); dc_on = !(e && !atoi(e)); }
    if (!dc_on) return -1;
    const char *root = 0;
    for (int i = 1; i < 3 && !root; i++) {
        const char *d = layer_dir(i); size_t n = strlen(d);
        if (n && !strncmp(path, d, n) && (path[n] == '/' || !path[n])) root = d;
    }
    if (!root) return -1;
    size_t ul = strlen(g_user_dir);
    if (ul && !strncmp(path, g_user_dir, ul) && (path[ul] == '/' || !path[ul])) return -1;   /* user folder inside a layer */
    char res[1200]; snprintf(res, sizeof res, "%s", root);
    const char *p = path + strlen(root);
    int dir = 1, r = 1;
    pthread_mutex_lock(&dc_mx);
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char *q = strchr(p, '/'); size_t l = q ? (size_t)(q - p) : strlen(p);
        char part[512]; if (l >= sizeof part) { r = -1; break; }
        memcpy(part, p, l); part[l] = 0; p += l;
        if (!strcmp(part, ".")) continue;
        if (!strcmp(part, "..")) { r = -1; break; }
        if (!dir) { r = 0; break; }
        DcDir *d = dc_dir(res);
        if (!d->ok) { r = -1; break; }
        const DcEnt *e = dc_find(d, part);
        if (!e) { r = 0; break; }
        size_t rl = strlen(res); snprintf(res + rl, sizeof res - rl, "/%s", e->name);
        dir = e->isdir;
    }
    pthread_mutex_unlock(&dc_mx);
    if (r == 1) { if (out) snprintf(out, cap, "%s", res); if (isdir) *isdir = dir; }
    return r;
}
#else
int host_ro_lookup(const char *path, char *out, size_t cap, int *isdir) { (void)path; (void)out; (void)cap; (void)isdir; return -1; }
#endif
static pthread_mutex_t rc_mx = PTHREAD_MUTEX_INITIALIZER;
static uint64_t rc_hash(const char *s) { uint64_t h = 1469598103934665603ull; for (; *s; s++) h = (h ^ (uint8_t)tolower((unsigned char)*s)) * 1099511628211ull; return h | 1; }
static int resolve_cached(const char *path, char *out, size_t cap) {
    { int r = host_ro_lookup(path, out, cap, 0); if (r >= 0) return r; }
    uint64_t h = rc_hash(path);
    pthread_mutex_lock(&rc_mx);
    if (rc_tab) for (uint32_t i = (uint32_t)h & (rc_cap - 1); rc_tab[i].h; i = (i + 1) & (rc_cap - 1))
        if (rc_tab[i].h == h && !strcmp(rc_tab[i].key, path)) {
            if (rc_tab[i].user && rc_tab[i].gen != rc_user_gen) break;       /* stale: look again */
            int ok = rc_tab[i].val != 0; if (ok) snprintf(out, cap, "%s", rc_tab[i].val);
            pthread_mutex_unlock(&rc_mx); return ok;
        }
    pthread_mutex_unlock(&rc_mx);
    size_t ul = strlen(g_user_dir);
    int user = ul && !strncmp(path, g_user_dir, ul);
    unsigned gen = rc_user_gen;
    char res[1200]; int ok = resolve_nocase(path, res, sizeof res);
    pthread_mutex_lock(&rc_mx);
    if (rc_tab) for (uint32_t i = (uint32_t)h & (rc_cap - 1); rc_tab[i].h; i = (i + 1) & (rc_cap - 1))
        if (rc_tab[i].h == h && !strcmp(rc_tab[i].key, path)) {          /* refresh a stale entry in place */
            free(rc_tab[i].val); rc_tab[i].val = ok ? strdup(res) : 0; rc_tab[i].gen = gen;
            pthread_mutex_unlock(&rc_mx); if (ok) snprintf(out, cap, "%s", res); return ok;
        }
    if ((rc_n + 1) * 2 > rc_cap) {                              /* grow (and start) at half full */
        uint32_t nc = rc_cap ? rc_cap * 2 : 16384; RcEnt *nt = calloc(nc, sizeof *nt);
        for (uint32_t i = 0; i < rc_cap; i++) if (rc_tab[i].h) { uint32_t j = (uint32_t)rc_tab[i].h & (nc - 1); while (nt[j].h) j = (j + 1) & (nc - 1); nt[j] = rc_tab[i]; }
        free(rc_tab); rc_tab = nt; rc_cap = nc;
    }
    uint32_t i = (uint32_t)h & (rc_cap - 1); while (rc_tab[i].h) i = (i + 1) & (rc_cap - 1);
    rc_tab[i].h = h; rc_tab[i].key = strdup(path); rc_tab[i].val = ok ? strdup(res) : 0; rc_tab[i].gen = gen; rc_tab[i].user = user; rc_n++;
    pthread_mutex_unlock(&rc_mx);
    if (ok) snprintf(out, cap, "%s", res);
    return ok;
}
/* folders inside left4dead2/addons (Steam's "workshop", one per mod): the engine only loads workshop
 * files Steam says are subscribed, so it is shown their .vpk files as if they were in addons itself */
static char addon_sub[16][1200]; static int naddon_sub;
/* guest path -> host path for reading (first layer that has it; else the game layer path) */
void host_path(const char *g, char *out, size_t cap) {
    char tmp[1024];
    size_t n = 0;
    for (; g[n] && n < sizeof tmp - 1; n++) tmp[n] = g[n] == '\\' ? '/' : g[n];
    tmp[n] = 0;
    /* collapse "/./" and "//" (Source builds paths like "c:/l4d2/left4dead2/./cfg") */
    for (char *q; (q = strstr(tmp, "/./")); ) memmove(q, q + 2, strlen(q + 2) + 1);
    for (char *q = tmp + 1; *q; ) { if (q[0] == '/' && q[-1] == '/' && q - 1 != tmp) memmove(q, q + 1, strlen(q)); else q++; }
    const char *p = tmp;
    int has_drive = isalpha((unsigned char)p[0]) && p[1] == ':';
    /* C:\L4D2 is where the game believes it lives (GetModuleFileName, GetCurrentDirectory) */
    size_t gl = strlen(GAME_WIN_DIR) - 2;                          /* "\L4D2" without the drive */
    if (has_drive && !strncasecmp(p + 2, "/L4D2", gl) && (p[2 + gl] == '/' || !p[2 + gl])) { p += 2 + gl; has_drive = 0; }
    if (!has_drive && p[0] == '/' && host_layer_rel(p)) { snprintf(out, cap, "%s", p); return; }   /* already a host path */
#ifdef _WIN32
    if (has_drive || (p[0] == '/' && p[1] == '/')) { snprintf(out, cap, "%s", p); return; }
#else
    if (has_drive) p += 2;
#endif
    while (*p == '/') p++;
    if (p[0] == '.' && p[1] == '/') p += 2;
    for (int i = 0; i < 3; i++) {
        const char *d = layer_dir(i);
        if (!d[0]) continue;
        char cand[1200]; snprintf(cand, sizeof cand, "%s/%s", d, p);
        if (resolve_cached(cand, out, cap)) return;
    }
    if (naddon_sub && !strncasecmp(p, "left4dead2/addons/", 18) && !strchr(p + 18, '/')) for (int i = 0; i < naddon_sub; i++) {
        char cand[1400]; snprintf(cand, sizeof cand, "%s/%s", addon_sub[i], p + 18);
        if (resolve_cached(cand, out, cap)) return;
    }
    snprintf(out, cap, "%s/%s", g_game_dir, p);
}
/* the same relative folder in every layer that has it (FindFirstFile merges them) */
int host_layer_dirs(const char *hp_dir, char out[HOST_LAYERS][1200]) {
    const char *rel = host_layer_rel(hp_dir);
    if (!rel) { snprintf(out[0], 1200, "%s", hp_dir); return 1; }
    int n = 0;
    for (int i = 0; i < 3; i++) {
        const char *d = layer_dir(i);
        if (!d[0]) continue;
        char cand[1200]; snprintf(cand, sizeof cand, rel[0] ? "%s/%s" : "%s%s", d, rel);
        struct stat st; int isdir, r = host_ro_lookup(cand, out[n], 1200, &isdir);
        if (r >= 0) { if (r && isdir) n++; continue; }
        if (resolve_nocase(cand, out[n], 1200) && !stat(out[n], &st) && S_ISDIR(st.st_mode)) n++;
    }
    if (!strcasecmp(rel, "left4dead2/addons")) for (int i = 0; i < naddon_sub && n < HOST_LAYERS; i++) snprintf(out[n++], 1200, "%s", addon_sub[i]);
    return n;
}

/* ---- Steam mods ----
 * The engine loads the addons that left4dead2/addonlist.txt turns on ("name.vpk" "1"). Steam and the
 * game's own Add-ons menu keep that list on a PC; here it is brought up to date at every start:
 * a .vpk that is new in left4dead2/addons is turned on, one that is gone is taken out, and the rest
 * keep what the user chose in the menu and their order. Looked for in the folder itself and one
 * level down (Steam's "workshop", or one folder per mod). Written to the user folder. */
typedef struct { char name[300]; int on, found; } Addon;
static Addon *addons; static unsigned naddons;
static Addon *addon_get(const char *name) {
    for (unsigned i = 0; i < naddons; i++) if (!strcasecmp(addons[i].name, name)) return &addons[i];
    if (!(naddons & 63)) addons = realloc(addons, (naddons + 64) * sizeof *addons);
    Addon *a = &addons[naddons++]; memset(a, 0, sizeof *a); snprintf(a->name, sizeof a->name, "%s", name); a->on = -1;
    return a;
}
static int addon_cmp(const void *a, const void *b) { return strcasecmp(*(char *const *)a, *(char *const *)b); }
static void addons_scan(const char *dir, int sub) {
    DIR *d = opendir(dir); if (!d) return;
    char **names = 0; unsigned n = 0; struct dirent *e;
    while ((e = readdir(d))) if (e->d_name[0] != '.') { if (!(n & 63)) names = realloc(names, (n + 64) * sizeof *names); names[n++] = strdup(e->d_name); }
    closedir(d);
    if (n) qsort(names, n, sizeof *names, addon_cmp);
    for (unsigned i = 0; i < n; i++) {
        char full[1400]; const char *rel = names[i]; snprintf(full, sizeof full, "%s/%s", dir, names[i]);
        struct stat st; size_t l = strlen(names[i]);
        if (stat(full, &st)) { free(names[i]); continue; }
        if (S_ISDIR(st.st_mode)) { if (!sub && naddon_sub < 16) { snprintf(addon_sub[naddon_sub++], 1200, "%s", full); addons_scan(full, 1); } }
        else if (l > 4 && !strcasecmp(names[i] + l - 4, ".vpk")) {
            if (!strcasecmp(names[i], "3724995607.vpk")) host_log("mods: %s is the VR mod itself, already in this app: left out", rel);
            else if (st.st_size < 12) host_log("mods: %s is empty: left out", rel);
            else addon_get(rel)->found = 1;
        }
        free(names[i]);
    }
    free(names);
}
void host_mods_init(void) {
    char list[1200]; snprintf(list, sizeof list, "%s/left4dead2/addonlist.txt", g_user_dir);
    FILE *f = fopen(list, "rb"); char line[1024]; int had = f != 0;
    while (f && fgets(line, sizeof line, f)) {
        char *a = strchr(line, '"'), *b = a ? strchr(a + 1, '"') : 0, *c = b ? strchr(b + 1, '"') : 0;
        if (!c) continue;
        *b = 0; addon_get(a + 1)->on = c[1] != '0';
    }
    if (f) fclose(f);
    char gd[1200], dir[1200]; snprintf(gd, sizeof gd, "%s/left4dead2/addons", g_game_dir);
    if (!resolve_nocase(gd, dir, sizeof dir)) snprintf(dir, sizeof dir, "%s", gd);
    addons_scan(dir, 0);
    unsigned on = 0, off = 0, fresh = 0;
    for (unsigned i = 0; i < naddons; i++) if (addons[i].found) {
        if (addons[i].on < 0) { addons[i].on = 1; fresh++; }
        if (addons[i].on) on++; else off++;
    }
    host_log("mods: %s: %u on (%u new), %u turned off in the Add-ons menu", dir, on, fresh, off);
    if (!on && !off && !had) return;
    mkdir_parents(list);
    if (!(f = fopen(list, "wb"))) { host_log("mods: cannot write %s", list); return; }
    fputs("\"AddonList\"\n{\n", f);
    for (unsigned i = 0; i < naddons; i++) if (addons[i].found) {
        fprintf(f, "\t\"%s\"\t\t\"%d\"\n", addons[i].name, addons[i].on);
        host_log("mods:   %s %s", addons[i].on ? "on " : "off", addons[i].name);
    }
    fputs("}\n", f); fclose(f);
}

/* ---- handles ---- */
#define MAXH 65536
static Handle handles[MAXH];
static pthread_mutex_t hmx = PTHREAD_MUTEX_INITIALIZER;
static int hnext = 1;                    /* search starts here: handles are not reused at once */

uint32_t handle_new(int type, void *p) {
    pthread_mutex_lock(&hmx);
    for (int k = 0; k < MAXH - 1; k++) {
        int i = hnext + k; if (i >= MAXH) i -= MAXH - 1;
        if (handles[i].type == H_FREE) {
            handles[i].type = type; handles[i].p = p; handles[i].a = handles[i].b = 0;
            hnext = i + 1 < MAXH ? i + 1 : 1;
            pthread_mutex_unlock(&hmx);
            return 0x1000u + (uint32_t)i * 4;
        }
    }
    pthread_mutex_unlock(&hmx);
    host_fatal("out of handles");
    return 0;
}

Handle *handle_get(uint32_t h, int type) {
    if (h < 0x1000u || (h & 3)) return 0;
    uint32_t i = (h - 0x1000u) / 4;
    if (i >= MAXH || handles[i].type == H_FREE) return 0;
    if (type && handles[i].type != type) return 0;
    return &handles[i];
}

void handle_free(uint32_t h) {
    Handle *x = handle_get(h, 0);
    if (x) { x->type = H_FREE; x->p = 0; }
}

static struct timespec t0;
uint64_t host_time_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    if (!t0.tv_sec && !t0.tv_nsec) t0 = t;
    return (uint64_t)(t.tv_sec - t0.tv_sec) * 1000000000ull + (uint64_t)t.tv_nsec - (uint64_t)t0.tv_nsec + 1000000000ull;
}
uint64_t host_wall_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    return (uint64_t)t.tv_sec * 1000ull + (uint64_t)t.tv_nsec / 1000000ull;
}
