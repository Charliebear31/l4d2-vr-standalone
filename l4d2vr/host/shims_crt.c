/* MSVCR100.dll: the C runtime functions the game imports. All cdecl unless noted. */
#include "shim.h"
#include <math.h>
#include <ctype.h>
#include <time.h>
#include <errno.h>

#define D MSVCR100
#define S(name) static void shim_MSVCR100_##name(Cpu *c)
#define E(name) { "MSVCR100", #name, shim_MSVCR100_##name }
#define EX(sym, fn) { "MSVCR100", sym, fn }

/* ---- imported variables: the import slot holds the address of the variable ---- */
static uint32_t v_acmdln, v_commode, v_fmode, v_argv, v_argc, v_errno, v_iob;
uint32_t crt_data_import(const char *name) {
    if (!v_errno) {
        v_errno = g_malloc(4); M4(v_errno) = 0;
        v_acmdln = g_malloc(4); M4(v_acmdln) = g_strdup("FGUY.exe");
        v_commode = g_malloc(4); M4(v_commode) = 0;
        v_fmode = g_malloc(4); M4(v_fmode) = 0;
        uint32_t arr = g_malloc(8); M4(arr) = g_strdup("FGUY.exe"); M4(arr + 4) = 0;
        v_argv = g_malloc(4); M4(v_argv) = arr;
        v_argc = g_malloc(4); M4(v_argc) = 1;
        v_iob = g_malloc(32 * 3); memset(GP(v_iob), 0, 96);
    }
    if (!strcmp(name, "_iob")) return v_iob;
    if (!strcmp(name, "_adjust_fdiv")) { static uint32_t v; if (!v) { v = g_malloc(4); M4(v) = 0; } return v; }   /* no Pentium FDIV bug */
    if (!strcmp(name, "_acmdln")) return v_acmdln;
    if (!strcmp(name, "_commode")) return v_commode;
    if (!strcmp(name, "_fmode")) return v_fmode;
    if (!strcmp(name, "__argv")) return v_argv;
    if (!strcmp(name, "__argc")) return v_argc;
    return 0;
}

/* ---- startup / exit ---- */
S(__set_app_type) { RET_CDECL(0); }
S(__setusermatherr) { RET_CDECL(0); }
S(_configthreadlocale) { RET_CDECL(0); }
S(_controlfp_s) { if (ARG(0)) M4(ARG(0)) = 0x9001f; RET_CDECL(0); }
S(_crt_debugger_hook) { RET_CDECL(0); }
S(_initterm) {
    uint32_t p = ARG(0), end = ARG(1);
    for (; p < end; p += 4) if (M4(p)) guest_call(c, M4(p), 0);
    RET_CDECL(0);
}
S(_initterm_e) {
    uint32_t p = ARG(0), end = ARG(1), r = 0;
    for (; p < end && !r; p += 4) if (M4(p)) r = guest_call(c, M4(p), 0);
    RET_CDECL(r);
}
S(__getmainargs) {
    M4(ARG(0)) = M4(v_argc); M4(ARG(1)) = M4(v_argv);
    uint32_t env = g_malloc(4); M4(env) = 0; M4(ARG(2)) = env;
    RET_CDECL(0);
}
static uint32_t atexit_fns[256]; static int n_atexit;
S(_onexit) { uint32_t f = ARG(0); if (n_atexit < 256) atexit_fns[n_atexit++] = f; RET_CDECL(f); }
S(__dllonexit) { uint32_t f = ARG(0); if (n_atexit < 256) atexit_fns[n_atexit++] = f; RET_CDECL(f); }
static void run_atexit(Cpu *c) { while (n_atexit > 0) guest_call(c, atexit_fns[--n_atexit], 0); }
S(exit) { uint32_t code = ARG(0); run_atexit(c); host_log("game called exit(%u)", code); exit((int)code); }
S(_exit) { exit((int)ARG(0)); }
S(_cexit) { run_atexit(c); RET_CDECL(0); }
S(_amsg_exit) { host_fatal("C runtime error %u (_amsg_exit)", ARG(0)); }
S(_purecall) { host_fatal("pure virtual function call (return address %08x)", M4(ESP)); }
S(_invoke_watson) { host_fatal("_invoke_watson: invalid parameter in a C runtime call"); }
static void sh_terminate(Cpu *c) { (void)c; host_fatal("terminate() called"); }
static void sh_set_se_translator(Cpu *c) { RET_CDECL(0); }
static void sh_type_info_dtor(Cpu *c) { R4(0x284) = M4(ESP); ESP += 4; }      /* thiscall, no args */
S(_XcptFilter) { RET_CDECL(0); }
S(_lock) { RET_CDECL(0); }
S(_unlock) { RET_CDECL(0); }
S(_errno) { RET_CDECL(v_errno); }
/* exception handlers: Windows calls these while an exception unwinds; none is raised yet */
S(_except_handler3) { host_fatal("_except_handler3 reached (structured exception)"); }
S(_except_handler4_common) { host_fatal("_except_handler4_common reached (structured exception)"); }
S(__CxxFrameHandler3) { host_fatal("__CxxFrameHandler3 reached (C++ exception)"); }

/* ---- memory and strings: the host C library works directly on guest memory ---- */
S(malloc) { RET_CDECL(g_malloc(ARG(0))); }
S(free) { g_free(ARG(0)); RET_CDECL(0); }
S(memcpy) { memcpy(GP(ARG(0)), GP(ARG(1)), ARG(2)); RET_CDECL(ARG(0)); }
S(memmove) { memmove(GP(ARG(0)), GP(ARG(1)), ARG(2)); RET_CDECL(ARG(0)); }
S(memset) { memset(GP(ARG(0)), (int)ARG(1), ARG(2)); RET_CDECL(ARG(0)); }
#define STRRET(expr) do { const char *r_ = (expr); RET_CDECL(r_ ? GA(r_) : 0); } while (0)
S(strchr) { STRRET(strchr(GP(ARG(0)), (int)ARG(1))); }
S(strrchr) { STRRET(strrchr(GP(ARG(0)), (int)ARG(1))); }
S(strstr) { STRRET(strstr(GP(ARG(0)), GP(ARG(1)))); }
S(strncmp) { RET_CDECL(strncmp(GP(ARG(0)), GP(ARG(1)), ARG(2))); }
S(strncpy) { strncpy(GP(ARG(0)), GP(ARG(1)), ARG(2)); RET_CDECL(ARG(0)); }
S(strncat) { strncat(GP(ARG(0)), GP(ARG(1)), ARG(2)); RET_CDECL(ARG(0)); }
S(strcspn) { RET_CDECL(strcspn(GP(ARG(0)), GP(ARG(1)))); }
S(strspn) { RET_CDECL(strspn(GP(ARG(0)), GP(ARG(1)))); }
static int ci_cmp(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        int x = tolower((unsigned char)a[i]), y = tolower((unsigned char)b[i]);
        if (x != y) return x < y ? -1 : 1;
        if (!x) break;
    }
    return 0;
}
S(_stricmp) { RET_CDECL(ci_cmp(GP(ARG(0)), GP(ARG(1)), (size_t)-1)); }
S(_strnicmp) { RET_CDECL(ci_cmp(GP(ARG(0)), GP(ARG(1)), ARG(2))); }
S(strcpy_s) {
    char *d = GP(ARG(0)); const char *s = GP(ARG(2)); uint32_t cap = ARG(1);
    if (strlen(s) >= cap) { if (cap) d[0] = 0; RET_CDECL(34); }
    strcpy(d, s); RET_CDECL(0);
}
S(strncpy_s) {
    char *d = GP(ARG(0)); const char *s = GP(ARG(2)); uint32_t cap = ARG(1), n = ARG(3);
    size_t len = strlen(s);
    if (n != 0xffffffffu && len > n) len = n;
    if (len >= cap) { if (n == 0xffffffffu && cap) { memcpy(d, s, cap - 1); d[cap - 1] = 0; RET_CDECL(80); } if (cap) d[0] = 0; RET_CDECL(34); }
    memcpy(d, s, len); d[len] = 0; RET_CDECL(0);
}
/* per thread, as in MSVCR100 (the game tokenizes on its main and loader threads at once) */
static __thread uint32_t strtok_save;
S(strtok) {
    char *s = ARG(0) ? GP(ARG(0)) : (strtok_save ? GP(strtok_save) : 0);
    const char *delim = GP(ARG(1));
    if (!s) RET_CDECL(0);
    s += strspn(s, delim);
    if (!*s) { strtok_save = 0; RET_CDECL(0); }
    char *e = s + strcspn(s, delim);
    if (*e) { *e = 0; strtok_save = GA(e + 1); } else strtok_save = 0;
    RET_CDECL(GA(s));
}
S(isxdigit) { RET_CDECL(ARG(0) < 256 && isxdigit((int)ARG(0))); }
S(isprint) { RET_CDECL(ARG(0) < 256 && isprint((int)ARG(0))); }
S(isspace) { RET_CDECL(ARG(0) < 256 && isspace((int)ARG(0))); }
S(isdigit) { RET_CDECL(ARG(0) < 256 && isdigit((int)ARG(0))); }
S(toupper) { RET_CDECL(ARG(0) < 256 ? (uint32_t)toupper((int)ARG(0)) : ARG(0)); }
S(tolower) { RET_CDECL(ARG(0) < 256 ? (uint32_t)tolower((int)ARG(0)) : ARG(0)); }
S(_ismbblead) { RET_CDECL(0); }
S(atoi) { RET_CDECL(atoi(GP(ARG(0)))); }
#define ENDP(e, s) do { if (ARG(1)) M4(ARG(1)) = GA(e); } while (0)
S(strtol) { char *e; long v = strtol(GP(ARG(0)), &e, (int)ARG(2)); ENDP(e, 0); RET_CDECL(v); }
S(strtoul) { char *e; unsigned long v = strtoul(GP(ARG(0)), &e, (int)ARG(2)); ENDP(e, 0); RET_CDECL(v); }
S(_strtoi64) { char *e; long long v = strtoll(GP(ARG(0)), &e, (int)ARG(2)); ENDP(e, 0); R4(0x284) = M4(ESP); ESP += 4; EAX = (uint32_t)v; EDX = (uint32_t)((uint64_t)v >> 32); }
S(_strtoui64) { char *e; unsigned long long v = strtoull(GP(ARG(0)), &e, (int)ARG(2)); ENDP(e, 0); R4(0x284) = M4(ESP); ESP += 4; EAX = (uint32_t)v; EDX = (uint32_t)(v >> 32); }
S(strtod) { char *e; double v = strtod(GP(ARG(0)), &e); ENDP(e, 0); RET_CDECL_F(v); }
S(atof) { RET_CDECL_F(atof(GP(ARG(0)))); }
S(_itoa_s) {
    int v = (int)ARG(0); char *d = GP(ARG(1)); uint32_t cap = ARG(2), radix = ARG(3);
    char tmp[40]; int n = 0; unsigned u = (radix == 10 && v < 0) ? (unsigned)-v : (unsigned)v;
    do { unsigned r = u % radix; tmp[n++] = (char)(r < 10 ? '0' + r : 'a' + r - 10); u /= radix; } while (u);
    if (radix == 10 && v < 0) tmp[n++] = '-';
    if ((uint32_t)n >= cap) { if (cap) d[0] = 0; RET_CDECL(34); }
    for (int i = 0; i < n; i++) d[i] = tmp[n - 1 - i];
    d[n] = 0; RET_CDECL(0);
}
/* MSVC's rand: must be this exact generator, the game's behaviour depends on it */
static uint32_t rand_seed = 1;
S(srand) { rand_seed = ARG(0); RET_CDECL(0); }
S(rand) { rand_seed = rand_seed * 214013u + 2531011u; RET_CDECL((rand_seed >> 16) & 0x7fff); }

/* ---- wide strings ---- */
static int gw_cmp(const gwchar *a, const gwchar *b, int ci) {
    for (;; a++, b++) {
        unsigned x = *a, y = *b;
        if (ci) { if (x < 128) x = (unsigned)tolower((int)x); if (y < 128) y = (unsigned)tolower((int)y); }
        if (x != y) return x < y ? -1 : 1;
        if (!x) return 0;
    }
}
S(wcscoll) { RET_CDECL(gw_cmp(GP(ARG(0)), GP(ARG(1)), 0)); }
S(_wcsicoll) { RET_CDECL(gw_cmp(GP(ARG(0)), GP(ARG(1)), 1)); }
S(wcsstr) {
    gwchar *h = GP(ARG(0)); const gwchar *n = GP(ARG(1)); size_t nl = gw_len(n);
    for (; ; h++) { if (!memcmp(h, n, nl * 2)) RET_CDECL(GA(h)); if (!*h) break; }
    RET_CDECL(0);
}
S(wcsncpy) {
    gwchar *d = GP(ARG(0)); const gwchar *s = GP(ARG(1)); uint32_t n = ARG(2), i = 0;
    for (; i < n && s[i]; i++) d[i] = s[i];
    for (; i < n; i++) d[i] = 0;
    RET_CDECL(ARG(0));
}
S(wcsncpy_s) {
    gwchar *d = GP(ARG(0)); const gwchar *s = GP(ARG(2)); uint32_t cap = ARG(1), n = ARG(3);
    size_t len = gw_len(s);
    if (n != 0xffffffffu && len > n) len = n;
    if (len >= cap) { if (!cap) RET_CDECL(22); if (n == 0xffffffffu) { memcpy(d, s, (cap - 1) * 2); d[cap - 1] = 0; RET_CDECL(80); } d[0] = 0; RET_CDECL(34); }
    memcpy(d, s, len * 2); d[len] = 0; RET_CDECL(0);
}

/* ---- printf family ---- */
S(sprintf) { char *d = GP(ARG(0)); int n = g_vformat(d, 0x7fffffff, GP(ARG(1)), ESP + 12); RET_CDECL(n); }
S(vsprintf) { char *d = GP(ARG(0)); int n = g_vformat(d, 0x7fffffff, GP(ARG(1)), ARG(2)); RET_CDECL(n); }
static int snp(char *d, uint32_t cap, const char *f, uint32_t va) {
    int n = g_vformat(0, 0, f, va);
    char *t = malloc((size_t)n + 1);
    g_vformat(t, (size_t)n + 1, f, va);
    if ((uint32_t)n < cap) { memcpy(d, t, (size_t)n + 1); }
    else { memcpy(d, t, cap); n = -1; }       /* MSVC: no terminator, returns -1 */
    free(t);
    return n;
}
S(_snprintf) { RET_CDECL(snp(GP(ARG(0)), ARG(1), GP(ARG(2)), ESP + 16)); }
S(_vsnprintf) { RET_CDECL(snp(GP(ARG(0)), ARG(1), GP(ARG(2)), ARG(3))); }
S(_vsnprintf_s) {
    char *d = GP(ARG(0)); uint32_t cap = ARG(1), count = ARG(2);
    int n = g_vformat(0, 0, GP(ARG(3)), ARG(4));
    char *t = malloc((size_t)n + 1);
    g_vformat(t, (size_t)n + 1, GP(ARG(3)), ARG(4));
    uint32_t lim = (count == 0xffffffffu || count >= cap) ? cap - 1 : count;
    int r = n;
    if ((uint32_t)n > lim) { memcpy(d, t, lim); d[lim] = 0; r = -1; } else memcpy(d, t, (size_t)n + 1);
    free(t);
    RET_CDECL(r);
}
S(_snwprintf) {
    gwchar *d = GP(ARG(0)); uint32_t cap = ARG(1);
    gwchar *t = malloc(8192 * sizeof(gwchar));
    int n = g_vformat_w(t, 8192, GP(ARG(2)), ESP + 16);
    if ((uint32_t)n < cap) memcpy(d, t, ((size_t)n + 1) * 2); else { memcpy(d, t, cap * 2); n = -1; }
    free(t);
    RET_CDECL(n);
}
S(printf) {
    char buf[4096];
    int n = g_vformat(buf, sizeof buf, GP(ARG(0)), ESP + 8);
    fputs(buf, stdout);
    RET_CDECL(n);
}
S(swscanf) { host_fatal("swscanf not implemented (format at %08x)", ARG(1)); }

/* ---- files: a guest FILE* is a 32-byte guest block; the host FILE* is kept beside it ---- */
#define MAXF 256
static struct { uint32_t g; FILE *f; } files[MAXF];
static FILE *hf(uint32_t g) {
    if (g >= v_iob && g < v_iob + 96) { int i = (int)(g - v_iob) / 32; return i == 0 ? stdin : i == 1 ? stdout : stderr; }
    for (int i = 0; i < MAXF; i++) if (files[i].g == g) return files[i].f;
    return 0;
}
static uint32_t file_open(const char *path, const char *mode) {
    char hp[1200]; host_path(path, hp, sizeof hp);
    if (strpbrk(mode, "wa+")) host_write_redirect(hp, sizeof hp);
    char m[8]; int j = 0; int hasb = 0;
    for (int i = 0; mode[i] && j < 6; i++) { if (mode[i] == 't') continue; if (mode[i] == 'b') hasb = 1; m[j++] = mode[i]; }
    if (!hasb && j < 7) m[j++] = 'b';          /* text mode translation is not wanted: data files */
    m[j] = 0;
    FILE *f = fopen(hp, m);
    if (getenv("FGM_LOG_FILES")) host_log("fopen %s %s -> %s", m, hp, f ? "ok" : "FAILED");
    if (!f) { M4(v_errno) = 2; return 0; }
    for (int i = 0; i < MAXF; i++) if (!files[i].g) { files[i].g = g_malloc(32); memset(GP(files[i].g), 0, 32); files[i].f = f; return files[i].g; }
    host_fatal("too many open files");
    return 0;
}
S(fopen) { RET_CDECL(file_open(GP(ARG(0)), GP(ARG(1)))); }
S(_wfopen_s) {
    char p[1024], m[16]; gw_to_utf8(GP(ARG(1)), p, sizeof p); gw_to_utf8(GP(ARG(2)), m, sizeof m);
    uint32_t g = file_open(p, m);
    M4(ARG(0)) = g;
    RET_CDECL(g ? 0 : 2);
}
S(fclose) {
    uint32_t g = ARG(0);
    for (int i = 0; i < MAXF; i++) if (files[i].g == g) { fclose(files[i].f); g_free(g); files[i].g = 0; RET_CDECL(0); }
    RET_CDECL((uint32_t)-1);
}
S(fread) { FILE *f = hf(ARG(3)); RET_CDECL(f ? fread(GP(ARG(0)), ARG(1), ARG(2), f) : 0); }
S(fwrite) { FILE *f = hf(ARG(3)); RET_CDECL(f ? fwrite(GP(ARG(0)), ARG(1), ARG(2), f) : 0); }
S(fseek) { FILE *f = hf(ARG(0)); RET_CDECL(f ? fseek(f, (long)(int32_t)ARG(1), (int)ARG(2)) : -1); }
S(ftell) { FILE *f = hf(ARG(0)); RET_CDECL(f ? ftell(f) : -1); }
S(rewind) { FILE *f = hf(ARG(0)); if (f) rewind(f); RET_CDECL(0); }
S(fflush) { FILE *f = ARG(0) ? hf(ARG(0)) : 0; fflush(f); RET_CDECL(0); }
S(__iob_func) { RET_CDECL(v_iob); }
S(_wstat64) { host_fatal("_wstat64 not implemented"); }

/* ---- time ---- */
S(_time64) {
    uint64_t t = host_wall_ms() / 1000;
    if (ARG(0)) M8(ARG(0)) = t;
    R4(0x284) = M4(ESP); ESP += 4; EAX = (uint32_t)t; EDX = (uint32_t)(t >> 32);
}
S(_ftime64) { uint64_t ms = host_wall_ms(); uint32_t p = ARG(0); M8(p) = ms / 1000; M2(p + 8) = (uint16_t)(ms % 1000); M2(p + 10) = 0; M2(p + 12) = 0; RET_CDECL(0); }
S(_localtime64) {
    static __thread uint32_t buf;
    if (!buf) buf = g_malloc(36);
    time_t t = (time_t)M8(ARG(0));
    struct tm *tm = localtime(&t);
    int32_t *o = GP(buf);
    if (!tm) RET_CDECL(0);
    o[0] = tm->tm_sec; o[1] = tm->tm_min; o[2] = tm->tm_hour; o[3] = tm->tm_mday; o[4] = tm->tm_mon;
    o[5] = tm->tm_year; o[6] = tm->tm_wday; o[7] = tm->tm_yday; o[8] = tm->tm_isdst;
    RET_CDECL(buf);
}
S(localeconv) {
    static uint32_t lc;
    if (!lc) { lc = g_malloc(96); memset(GP(lc), 0, 96); M4(lc) = g_strdup("."); M4(lc + 4) = g_strdup(""); M4(lc + 8) = g_strdup(""); }
    RET_CDECL(lc);
}

/* ---- math ----
 * floor/ceil/modf take doubles on the stack. The _CI* helpers are the compiler's intrinsic
 * forms: argument(s) already on the x87 stack, result left there, nothing on the guest stack. */
#define DARG(i) F8(M8(ESP + 4 + 4 * (i)))
S(floor) { RET_CDECL_F(floor(DARG(0))); }
S(ceil) { RET_CDECL_F(ceil(DARG(0))); }
S(modf) { double ip; double fr = modf(DARG(0), &ip); M8(ARG(2)) = B8(ip); RET_CDECL_F(fr); }
S(_finite) { RET_CDECL(isfinite(DARG(0)) ? 1 : 0); }
S(_isnan) { RET_CDECL(isnan(DARG(0)) ? 1 : 0); }
#define CI1(name, fn) S(name) { R10(0x1100) = fn(R10(0x1100)); R4(0x284) = M4(ESP); ESP += 4; }
#define CI2(name, fn) S(name) { double y = x87_pop(c); R10(0x1100) = fn(R10(0x1100), y); R4(0x284) = M4(ESP); ESP += 4; }
CI1(_CIacos, acos) CI1(_CIasin, asin) CI1(_CIatan, atan) CI1(_CIcos, cos) CI1(_CIsin, sin) CI1(_CItan, tan)
CI1(_CIexp, exp) CI1(_CIlog, log) CI1(_CIsqrt, sqrt)
CI2(_CIatan2, atan2) CI2(_CIfmod, fmod) CI2(_CIpow, pow)

/* ---- qsort with a guest comparison function ----
 * NOTE: this is a plain insertion/merge-free implementation (binary insertion sort). MSVC's
 * qsort is not stable and orders equal elements its own way; if recorded runs ever differ
 * because of sort order, port MSVC's exact algorithm here. */
S(qsort) {
    uint32_t base = ARG(0), n = ARG(1), sz = ARG(2), cmp = ARG(3);
    uint8_t *tmp = malloc(sz);
    for (uint32_t i = 1; i < n; i++) {
        uint32_t key = g_malloc(sz);
        memcpy(GP(key), GP(base + i * sz), sz);
        uint32_t lo = 0, hi = i;
        while (lo < hi) {
            uint32_t mid = (lo + hi) / 2;
            if ((int32_t)guest_call(c, cmp, 2, key, base + mid * sz) < 0) hi = mid; else lo = mid + 1;
        }
        memmove(GP(base + (lo + 1) * sz), GP(base + lo * sz), (size_t)(i - lo) * sz);
        memcpy(GP(base + lo * sz), GP(key), sz);
        g_free(key);
    }
    free(tmp);
    RET_CDECL(0);
}

/* ---- functions only the older MSVCRT.dll (used by fmodex / fmod_event) needs ---- */
S(_ftol) {                         /* ST0 -> int64 in EDX:EAX, truncating; pops ST0 */
    double v = x87_pop(c); int64_t r = (int64_t)TRUNC8(v);
    R4(0x284) = M4(ESP); ESP += 4; EAX = (uint32_t)r; EDX = (uint32_t)((uint64_t)r >> 32);
}
S(abs) { RET_CDECL((uint32_t)abs((int32_t)ARG(0))); }
S(strlen) { RET_CDECL(strlen(GP(ARG(0)))); }
S(strcpy) { strcpy(GP(ARG(0)), GP(ARG(1))); RET_CDECL(ARG(0)); }
S(strcat) { strcat(GP(ARG(0)), GP(ARG(1))); RET_CDECL(ARG(0)); }
S(strcmp) { int r = strcmp(GP(ARG(0)), GP(ARG(1))); RET_CDECL(r < 0 ? -1 : r > 0); }
S(memcmp) { int r = memcmp(GP(ARG(0)), GP(ARG(1)), ARG(2)); RET_CDECL(r < 0 ? -1 : r > 0); }
S(memchr) { STRRET(memchr(GP(ARG(0)), (int)ARG(1), ARG(2))); }
S(calloc) { uint32_t n = ARG(0) * ARG(1), a = g_malloc(n); if (a) memset(GP(a), 0, n); RET_CDECL(a); }
S(realloc) { RET_CDECL(g_realloc(ARG(0), ARG(1))); }
S(getenv) { RET_CDECL(0); }
S(time) { uint32_t t = (uint32_t)(host_wall_ms() / 1000); if (ARG(0)) M4(ARG(0)) = t; RET_CDECL(t); }
S(_itoa) {
    int v = (int)ARG(0); char *d = GP(ARG(1)); uint32_t radix = ARG(2);
    char tmp[40]; int n = 0; unsigned u = (radix == 10 && v < 0) ? (unsigned)-v : (unsigned)v;
    do { unsigned r = u % radix; tmp[n++] = (char)(r < 10 ? '0' + r : 'a' + r - 10); u /= radix; } while (u);
    if (radix == 10 && v < 0) tmp[n++] = '-';
    for (int i = 0; i < n; i++) d[i] = tmp[n - 1 - i];
    d[n] = 0; RET_CDECL(ARG(1));
}
S(wcstoul) {
    const gwchar *s = GP(ARG(0)); char t[64]; int i = 0;
    while (s[i] && i < 63) { t[i] = s[i] < 128 ? (char)s[i] : '?'; i++; }
    t[i] = 0; char *e; unsigned long v = strtoul(t, &e, (int)ARG(2));
    if (ARG(1)) M4(ARG(1)) = ARG(0) + 2 * (uint32_t)(e - t);
    RET_CDECL(v);
}
S(wcstombs) {
    const gwchar *s = GP(ARG(1)); uint32_t n = ARG(2), i = 0;
    if (!ARG(0)) { RET_CDECL(gw_len(s)); }
    char *d = GP(ARG(0));
    for (; i < n && s[i]; i++) d[i] = s[i] < 256 ? (char)s[i] : '?';
    if (i < n) d[i] = 0;
    RET_CDECL(i);
}
S(_fullpath) {
    const char *in = GP(ARG(1)); char full[600];
    if (isalpha((unsigned char)in[0]) && in[1] == ':') snprintf(full, sizeof full, "%s", in);
    else snprintf(full, sizeof full, "C:\\FGUY\\%s", in);
    uint32_t d = ARG(0) ? ARG(0) : g_malloc(600);
    snprintf(GP(d), ARG(0) ? ARG(2) : 600, "%s", full);
    RET_CDECL(d);
}
S(_mkdir) { RET_CDECL((uint32_t)-1); }
S(_stat) { M4(v_errno) = 2; RET_CDECL((uint32_t)-1); }
S(_findfirst) { M4(v_errno) = 2; RET_CDECL((uint32_t)-1); }
S(_findnext) { RET_CDECL((uint32_t)-1); }
S(__CxxFrameHandler) { host_fatal("__CxxFrameHandler reached (C++ exception in a DLL)"); }
/* double-argument math (cdecl, result in ST0) */
#define M1D(n, f) S(n) { RET_CDECL_F(f(DARG(0))); }
#define M2D(n, f) S(n) { RET_CDECL_F(f(DARG(0), DARG(2))); }
M1D(sin, sin) M1D(cos, cos) M1D(tan, tan) M1D(fabs, fabs) M1D(sqrt, sqrt) M1D(log, log) M1D(exp, exp)
M1D(atan, atan) M1D(log10, log10) M1D(acos, acos)
M2D(pow, pow) M2D(atan2, atan2)
S(ldexp) { RET_CDECL_F(ldexp(DARG(0), (int)ARG(2))); }
/* sscanf: the conversions FMOD's text parsing uses (%d %i %u %x %f %s %c %n, widths) */
S(sscanf) {
    const char *s = GP(ARG(0)), *f = GP(ARG(1)), *s0 = s;
    uint32_t va = ESP + 12; int n = 0;
    while (*f) {
        if (isspace((unsigned char)*f)) { while (isspace((unsigned char)*s)) s++; f++; continue; }
        if (*f != '%') { if (*s != *f) break; s++; f++; continue; }
        f++;
        int suppress = 0, width = 0, lmod = 0;
        if (*f == '*') { suppress = 1; f++; }
        while (isdigit((unsigned char)*f)) width = width * 10 + (*f++ - '0');
        while (*f == 'l' || *f == 'h') { if (*f == 'l') lmod++; f++; }
        char conv = *f++;
        if (conv != 'c' && conv != 'n') while (isspace((unsigned char)*s)) s++;
        if (!*s && conv != 'n') break;
        char *e; char buf[128];
        if (width > 0 && width < (int)sizeof buf && conv != 'c') { snprintf(buf, (size_t)width + 1, "%s", s); } else snprintf(buf, sizeof buf, "%s", s);
        switch (conv) {
        case 'd': case 'i': case 'u': case 'x': {
            long long v = conv == 'x' ? (long long)strtoull(buf, &e, 16) : conv == 'u' ? (long long)strtoull(buf, &e, 10) : strtoll(buf, &e, conv == 'i' ? 0 : 10);
            if (e == buf) goto done;
            s += e - buf;
            if (!suppress) { M4(M4(va)) = (uint32_t)v; va += 4; n++; }
            break;
        }
        case 'f': case 'e': case 'g': {
            double v = strtod(buf, &e);
            if (e == buf) goto done;
            s += e - buf;
            if (!suppress) { if (lmod) M8(M4(va)) = B8(v); else M4(M4(va)) = B4((float)v); va += 4; n++; }
            break;
        }
        case 's': {
            int k = 0; char *d = suppress ? 0 : GP(M4(va));
            while (*s && !isspace((unsigned char)*s) && (!width || k < width)) { if (d) d[k] = *s; k++; s++; }
            if (d) { d[k] = 0; va += 4; n++; }
            break;
        }
        case 'c': { int w = width ? width : 1; if (!suppress) { memcpy(GP(M4(va)), s, (size_t)w); va += 4; n++; } s += w; break; }
        case 'n': if (!suppress) { M4(M4(va)) = (uint32_t)(s - s0); va += 4; } break;
        default: host_fatal("sscanf conversion %%%c", conv);
        }
    }
done:
    RET_CDECL(n);
}

/* threads: in shims_kernel.c */
void shim_beginthreadex(Cpu *c);
void shim_endthreadex(Cpu *c);

const ShimEnt shims_crt[] = {
    E(__set_app_type), E(__setusermatherr), E(_configthreadlocale), E(_controlfp_s), E(_crt_debugger_hook),
    E(_initterm), E(_initterm_e), E(__getmainargs), E(_onexit), E(__dllonexit), E(exit), E(_exit), E(_cexit),
    E(_amsg_exit), E(_purecall), E(_invoke_watson), E(_XcptFilter), E(_lock), E(_unlock), E(_errno),
    E(_except_handler3), E(_except_handler4_common), E(__CxxFrameHandler3),
    EX("?terminate@@YAXXZ", sh_terminate),
    EX("?_set_se_translator@@YAP6AXIPAU_EXCEPTION_POINTERS@@@ZP6AXI0@Z@Z", sh_set_se_translator),
    EX("?_type_info_dtor_internal_method@type_info@@QAEXXZ", sh_type_info_dtor),
    E(malloc), E(free), E(memcpy), E(memmove), E(memset), E(strchr), E(strrchr), E(strstr), E(strncmp),
    E(strncpy), E(strncat), E(strcspn), E(strspn), E(_stricmp), E(_strnicmp), E(strcpy_s), E(strncpy_s),
    E(strtok), E(isxdigit), E(isprint), E(isspace), E(isdigit), E(toupper), E(tolower), E(_ismbblead),
    E(atoi), E(strtol), E(strtoul), E(_strtoi64), E(_strtoui64), E(strtod), E(atof), E(_itoa_s), E(srand), E(rand),
    E(wcscoll), E(_wcsicoll), E(wcsstr), E(wcsncpy), E(wcsncpy_s),
    E(sprintf), E(vsprintf), E(_snprintf), E(_vsnprintf), E(_vsnprintf_s), E(_snwprintf), E(printf), E(swscanf),
    E(fopen), E(_wfopen_s), E(fclose), E(fread), E(fwrite), E(fseek), E(ftell), E(rewind), E(fflush), E(__iob_func), E(_wstat64),
    E(_time64), E(_ftime64), E(_localtime64), E(localeconv),
    E(floor), E(ceil), E(modf), E(_finite), E(_isnan),
    E(_CIacos), E(_CIasin), E(_CIatan), E(_CIcos), E(_CIsin), E(_CItan), E(_CIexp), E(_CIlog), E(_CIsqrt),
    E(_CIatan2), E(_CIfmod), E(_CIpow), E(qsort),
    EX("_beginthreadex", shim_beginthreadex), EX("_endthreadex", shim_endthreadex),
    E(_ftol), E(abs), E(strlen), E(strcpy), E(strcat), E(strcmp), E(memcmp), E(memchr), E(calloc), E(realloc), E(getenv),
    E(time), E(_itoa), E(wcstoul), E(wcstombs), E(_fullpath), E(_mkdir), E(_stat), E(_findfirst), E(_findnext),
    E(__CxxFrameHandler), E(sin), E(cos), E(tan), E(fabs), E(sqrt), E(log), E(exp), E(atan), E(log10), E(acos),
    E(pow), E(atan2), E(ldexp), E(sscanf),
    { 0, 0, 0 }
};
