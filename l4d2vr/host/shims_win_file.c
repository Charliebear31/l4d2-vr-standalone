/* KERNEL32 (stdcall), part 2: files, directories, paths, console, pipes, file mappings.
 *
 * The game believes it lives in C:\L4D2 (GAME_WIN_DIR). Reads go through host_path (user folder,
 * then the port's mod folder, then the copied base game). Every write, create, delete or rename
 * goes to the user folder (host_write_redirect); a file that only exists in a lower layer can be
 * read and overwritten (copied up first) but not deleted or moved. win_write_allowed refuses any
 * write whose final path is inside the game or mod folder, as a last check. */
#define _FILE_OFFSET_BITS 64
#include "shims_win_common.h"
#include <time.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <dirent.h>
#include <unistd.h>
#include <ctype.h>
#include <strings.h>
#include <utime.h>
#ifdef _WIN32
#include <io.h>
#define lseek64_ _lseeki64
#define ftrunc_(fd, n) _chsize_s(fd, n)
#define O_BIN O_BINARY
static int mkdir_(const char *p) { return mkdir(p); }
#else
#define lseek64_ lseek
#define ftrunc_(fd, n) ftruncate(fd, n)
#define O_BIN 0
static int mkdir_(const char *p) { return mkdir(p, 0777); }
#endif

#define S(name) static void shim_KERNEL32_##name(Cpu *c)
#define E(name) { "KERNEL32", #name, shim_KERNEL32_##name }
#define INVALID 0xffffffffu

/* ================= paths ================= */
static pthread_mutex_t cwd_mx = PTHREAD_MUTEX_INITIALIZER;
static char cur_dir[1024] = GAME_WIN_DIR;            /* guest form, no trailing backslash */

static int is_sep(char ch) { return ch == '\\' || ch == '/'; }
/* a full guest path: backslashes, "." and ".." resolved, relative to the current directory */
static void full_path(const char *in, char *out, size_t cap) {
    char tmp[2048];
    if (!strncmp(in, "\\\\?\\", 4) || !strncmp(in, "\\\\.\\", 4)) in += 4;
    if (isalpha((unsigned char)in[0]) && in[1] == ':') {
        if (is_sep(in[2]) || !in[2]) snprintf(tmp, sizeof tmp, "%c:\\%s", toupper((unsigned char)in[0]), in[2] ? in + 3 : "");
        else { pthread_mutex_lock(&cwd_mx); snprintf(tmp, sizeof tmp, "%s\\%s", cur_dir, in + 2); pthread_mutex_unlock(&cwd_mx); }
    } else if (is_sep(in[0]) && is_sep(in[1])) snprintf(tmp, sizeof tmp, "%s", in);           /* UNC */
    else if (is_sep(in[0])) { pthread_mutex_lock(&cwd_mx); snprintf(tmp, sizeof tmp, "%.2s%s", cur_dir, in); pthread_mutex_unlock(&cwd_mx); }
    else { pthread_mutex_lock(&cwd_mx); snprintf(tmp, sizeof tmp, "%s\\%s", cur_dir, in); pthread_mutex_unlock(&cwd_mx); }
    for (char *p = tmp; *p; p++) if (*p == '/') *p = '\\';
    /* split into components and rebuild */
    int unc = tmp[0] == '\\' && tmp[1] == '\\';
    char *parts[256]; int np = 0;
    char *s = tmp + (unc ? 2 : 3);
    char root[8]; if (unc) snprintf(root, sizeof root, "\\\\"); else snprintf(root, sizeof root, "%.2s\\", tmp);
    for (char *tok = s; tok && *tok; ) {
        char *e = strchr(tok, '\\'); if (e) *e = 0;
        if (!strcmp(tok, "..")) { if (np) np--; }
        else if (tok[0] && strcmp(tok, ".")) { if (np < 256) parts[np++] = tok; }
        tok = e ? e + 1 : 0;
    }
    size_t o = (size_t)snprintf(out, cap, "%s", root);
    for (int i = 0; i < np && o < cap; i++) o += (size_t)snprintf(out + o, cap - o, "%s%s", i ? "\\" : "", parts[i]);
    /* keep a trailing separator the caller gave (directory names) */
    size_t n = strlen(in);
    if (n && is_sep(in[n - 1]) && np && o + 1 < cap) { out[o++] = '\\'; out[o] = 0; }
    /* trailing dots and spaces are dropped by Windows */
    n = strlen(out);
    while (n > 3 && (out[n - 1] == '.' || out[n - 1] == ' ')) out[--n] = 0;
}
void win_host_path_a(const char *g, char *out, size_t cap) {
    char full[2048]; full_path(g, full, sizeof full);
    host_path(full, out, cap);
    size_t n = strlen(out);
    while (n > 1 && out[n - 1] == '/' && !(n == 3 && out[1] == ':')) out[--n] = 0;
}
static void wpath(uint32_t g, char *out, size_t cap) { char t[2048]; gw_to_utf8(GP(g), t, sizeof t); win_host_path_a(t, out, cap); }
static void apath(uint32_t g, char *out, size_t cap) { char t[2048]; win_ansi_to_utf8(GP(g), t, sizeof t); win_host_path_a(t, out, cap); }
static void gpath(uint32_t g, int wide, char *out, size_t cap) { if (wide) wpath(g, out, cap); else apath(g, out, cap); }

static int prefix_of(const char *dir, const char *p) {
    size_t n = strlen(dir);
    while (n && (dir[n - 1] == '/' || dir[n - 1] == '\\')) n--;
    if (!n) return 0;
    for (size_t i = 0; i < n; i++) {
        char a = dir[i] == '\\' ? '/' : (char)tolower((unsigned char)dir[i]), b = p[i] == '\\' ? '/' : (char)tolower((unsigned char)p[i]);
        if (!p[i] || a != b) return 0;
    }
    return p[n] == 0 || p[n] == '/' || p[n] == '\\';
}
int win_write_allowed(const char *hp) {
    if (prefix_of(g_user_dir, hp)) return 1;
    if (prefix_of(g_game_dir, hp) || prefix_of(g_mod_dir, hp)) {
        host_log("REFUSED a write into the game/port folder: %s", hp);
        return 0;
    }
    return 1;
}
static int in_user_layer(const char *hp) { return prefix_of(g_user_dir, hp); }
/* where a write to hp goes, without copying anything up (delete, rename targets) */
static void user_target(const char *hp, char *out, size_t cap) {
    host_user_layer_changed();
    if (in_user_layer(hp)) { snprintf(out, cap, "%s", hp); return; }
    const char *rel = host_layer_rel(hp);
    if (rel) { snprintf(out, cap, "%s/%s", g_user_dir, rel); return; }
    const char *p = hp; if (isalpha((unsigned char)p[0]) && p[1] == ':') p += 2;
    while (*p == '/') p++;
    snprintf(out, cap, "%s/_abs/%s", g_user_dir, p);
}
/* host path -> the path the game knows: C:\L4D2\... */
void win_guest_path(const char *hp, char *out, size_t cap) {
    const char *rel = host_layer_rel(hp);
    if (rel) snprintf(out, cap, rel[0] ? "%s\\%s" : "%s", GAME_WIN_DIR, rel);
    else {
        size_t n = strlen(g_user_dir);
        if (n && !strncasecmp(hp, g_user_dir, n) && !strncmp(hp + n, "/_abs/", 6)) snprintf(out, cap, "C:\\%s", hp + n + 6);
        else snprintf(out, cap, "%s", hp);
    }
    for (char *p = out; *p; p++) if (*p == '/') *p = '\\';
}
static int exists(const char *hp, struct stat *st) { struct stat s; if (!st) st = &s; return stat(hp, st) == 0; }
/* exists() for file_open, which only reads st_mode: read-only layers answer from the folder listings */
int host_ro_lookup(const char *path, char *out, size_t cap, int *isdir);
static int exists_mode(const char *hp, struct stat *st) {
    int isdir, r = host_ro_lookup(hp, 0, 0, &isdir);
    if (r < 0) return exists(hp, st);
    if (r) st->st_mode = isdir ? S_IFDIR : S_IFREG;
    return r;
}
static int parent_exists(const char *hp) {
    char d[1200]; snprintf(d, sizeof d, "%s", hp);
    char *s = strrchr(d, '/'); if (!s) return 1;
    if (s == d || (s == d + 2 && d[1] == ':')) return 1;
    *s = 0;
    { int isdir, r = host_ro_lookup(d, 0, 0, &isdir); if (r >= 0) return r && isdir; }
    struct stat st; return stat(d, &st) == 0 && S_ISDIR(st.st_mode);
}
static void mkdir_parents(const char *path) {
    host_user_layer_changed();
    char t[1200]; snprintf(t, sizeof t, "%s", path);
    for (char *p = t + 1; *p; p++)
        if (*p == '/') { *p = 0; if (!(p == t + 2 && t[1] == ':')) mkdir_(t); *p = '/'; }
}
static uint64_t ft_of(time_t t) { return ((uint64_t)t + 11644473600ull) * 10000000ull; }
static time_t time_of_ft(uint64_t ft) { return (time_t)(ft / 10000000ull - 11644473600ull); }
static uint32_t attrs_of_st(const struct stat *st) { return S_ISDIR(st->st_mode) ? 0x10 : 0x20; }
static uint32_t name_hash(const char *s) { uint32_t h = 2166136261u; for (; *s; s++) h = (h ^ (uint32_t)tolower((unsigned char)*s)) * 16777619u; return h; }
static uint32_t put_str(uint32_t buf, uint32_t cap, const char *s, int wide) {
    /* Windows convention: fits -> chars without the 0; too small -> needed size with the 0 */
    if (wide) {
        gwchar w[2048]; utf8_to_gw(s, w, 2048); uint32_t n = (uint32_t)gw_len(w);
        if (n + 1 > cap) return n + 1;
        memcpy(GP(buf), w, (n + 1) * 2); return n;
    }
    char a[2048]; win_utf8_to_ansi(s, a, sizeof a); uint32_t n = (uint32_t)strlen(a);
    if (n + 1 > cap) return n + 1;
    memcpy(GP(buf), a, n + 1); return n;
}

/* ================= file objects ================= */
enum { F_DISK, F_DIR, F_CON_IN, F_CON_OUT, F_NUL, F_PIPE_R, F_PIPE_W };
typedef struct Pipe { pthread_mutex_t m; pthread_cond_t cv; uint8_t buf[65536]; uint32_t head, n; int readers, writers; } Pipe;
typedef struct WFile {
    WinObjHdr hdr;
    int kind, fd, write, delete_on_close;
    pthread_mutex_t m;
    char path[1200];
    Pipe *pipe;
    char line[1024]; int linen;           /* console output being collected */
} WFile;
static void pipe_drop(Pipe *p, int reader) {
    pthread_mutex_lock(&p->m);
    if (reader) p->readers--; else p->writers--;
    int gone = !p->readers && !p->writers;
    pthread_cond_broadcast(&p->cv);
    pthread_mutex_unlock(&p->m);
    if (gone) { pthread_mutex_destroy(&p->m); pthread_cond_destroy(&p->cv); free(p); }
}
static void wfile_release(void *p) {
    WFile *f = p;
    if (f->kind == F_CON_IN || f->kind == F_CON_OUT) return;          /* console objects are permanent */
    if (f->fd >= 0) close(f->fd);
    if (f->pipe) pipe_drop(f->pipe, f->kind == F_PIPE_R);
    if (f->delete_on_close && in_user_layer(f->path)) { host_user_layer_changed(); if (f->kind == F_DIR) rmdir(f->path); else remove(f->path); }
    pthread_mutex_destroy(&f->m);
    free(f);
}
static WFile *wfile_new(int kind) {
    WFile *f = calloc(1, sizeof *f);
    if (!f) host_fatal("out of memory");
    f->hdr.refs = 1; f->hdr.release = wfile_release; f->kind = kind; f->fd = -1;
    pthread_mutex_init(&f->m, 0);
    return f;
}
static WFile *wf(uint32_t h) { Handle *x = handle_get(h, H_FILE); return x ? x->p : 0; }

/* console: stdin reads nothing, stdout/stderr lines go to the host log */
static WFile con_in = { { 1 << 30, wfile_release }, F_CON_IN, -1 }, con_out = { { 1 << 30, wfile_release }, F_CON_OUT, -1 },
             con_err = { { 1 << 30, wfile_release }, F_CON_OUT, -1 };
static uint32_t std_h[3];
static pthread_mutex_t std_mx = PTHREAD_MUTEX_INITIALIZER;
static void con_write(WFile *f, const char *s, uint32_t n) {
    pthread_mutex_lock(&std_mx);
    for (uint32_t i = 0; i < n; i++) {
        char ch = s[i];
        if (ch == '\n' || f->linen >= (int)sizeof f->line - 1) { f->line[f->linen] = 0; host_log("[console] %s", f->line);
            { /* debug: L4D2_DUMP_ON=text L4D2_DUMP_AT=hexaddr logs 16 guest dwords when that line is printed */
              const char *on = getenv("L4D2_DUMP_ON"), *at = getenv("L4D2_DUMP_AT");
              if (on && at && strstr(f->line, on)) { uint32_t a = (uint32_t)strtoul(at, 0, 16); char s[200]; int n = 0;
                  for (int k = 0; k < 16; k++) n += snprintf(s + n, sizeof s - n, " %08x", M4(a + 4 * k));
                  host_log("dump %08x:%s", a, s); } }
            f->linen = 0; if (ch == '\n') continue; }
        if (ch != '\r') f->line[f->linen++] = ch;
    }
    pthread_mutex_unlock(&std_mx);
}

/* CreateFile: access GENERIC_READ 0x80000000 / GENERIC_WRITE 0x40000000 / GENERIC_ALL 0x10000000 /
 * FILE_WRITE_DATA 2 / FILE_APPEND_DATA 4; disposition 1 CREATE_NEW, 2 CREATE_ALWAYS,
 * 3 OPEN_EXISTING, 4 OPEN_ALWAYS, 5 TRUNCATE_EXISTING; flags 0x02000000 BACKUP_SEMANTICS
 * (directories), 0x04000000 DELETE_ON_CLOSE */
static int log_files = -1;
/* Files that are not there (2026-12-17). The game asks for the same missing material files in all six search folders
 * again and again (about 200 opens a second on the main thread, ~2 ms a frame in the kernel on the headset). A plain
 * read-only open of an existing file that failed with "not found" is remembered for 10 s; any open that creates or
 * writes forgets everything. L4D2_NEGCACHE=0 = off. */
#include <pthread.h>
#define NEG_N 4096
static struct { uint64_t h; uint32_t until; uint8_t err; } neg_tab[NEG_N]; static pthread_mutex_t neg_mx = PTHREAD_MUTEX_INITIALIZER; static int neg_on = -1; static unsigned long long neg_hits;
static uint64_t neg_hash(const char *s) { uint64_t h = 1469598103934665603ull; for (; *s; s++) { unsigned char ch = (unsigned char)*s; if (ch >= 'A' && ch <= 'Z') ch += 32; if (ch == '/') ch = '\\'; h = (h ^ ch) * 1099511628211ull; } return h ? h : 1; }
static uint32_t neg_now(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (uint32_t)ts.tv_sec; }
static int neg_get(uint64_t h) { int e = 0; pthread_mutex_lock(&neg_mx); if (neg_tab[h % NEG_N].h == h && neg_tab[h % NEG_N].until > neg_now()) { e = neg_tab[h % NEG_N].err; neg_hits++; } pthread_mutex_unlock(&neg_mx); return e; }
static void neg_put(uint64_t h, int err) { pthread_mutex_lock(&neg_mx); neg_tab[h % NEG_N].h = h; neg_tab[h % NEG_N].until = neg_now() + 10; neg_tab[h % NEG_N].err = (uint8_t)err; pthread_mutex_unlock(&neg_mx); }
static void neg_clear(void) { pthread_mutex_lock(&neg_mx); memset(neg_tab, 0, sizeof neg_tab); pthread_mutex_unlock(&neg_mx); }
/* picture.txt "threads" (2026-12-18): the engine only goes to its second drawing thread when mat_queue_mode is set
 * after start-up (on the command line it is taken but nothing changes). listenserver.cfg runs at every map start, so a
 * plain read of it gets the user's own file (if any) with "mat_queue_mode 2" added. The text goes to a file in the user
 * folder that is removed again as soon as it is open. */
/* Also always (unlocked frame rate): "fps_max 0". The mod sets fps_max to the headset's
 * refresh rate (72) in the main menu (vr_lifecycle_init.inl), which would cap the game at 72; map start comes after
 * that, and the mod sends it again only if the rate changes. L4D2_FPS_MAX=n keeps a cap of n instead. */
/* L4D2_DEVCVARS=name,name,...: the release game hides developer-only cvars (FCVAR_DEVELOPMENTONLY, "Unknown command"),
 * among them the engine's own thread switches (cl_threaded_bone_setup ...). At map start, before listenserver.cfg runs,
 * each named cvar's object is found in engine/client/server memory (a ConCommandBase whose name pointer at +0x0C points
 * at the name; vtable inside the module; flags at +0x14) and its developer-only and hidden bits are cleared, so the cfg
 * (or the console) can read and set it. */
static int bone_threads(void) { const char *b = getenv("L4D2_BONETHREADS"); return !(b && !atoi(b)); }
static void dev_cvars_unlock(void) {
    const char *e0 = getenv("L4D2_DEVCVARS");
    char e[1024]; snprintf(e, sizeof e, "%s%s%s%s", e0 ? e0 : "", e0 && *e0 ? "," : "", bone_threads() ? "cl_threaded_bone_setup," : "", getenv("L4D2_HOSTTHREAD") ? "host_thread_mode" : "");
    if (!*e) return;
    static const uint32_t bases[] = { 0x21a00000u, 0x25800000u, 0x26300000u };
    char list[1024]; snprintf(list, sizeof list, "%s", e);
    for (char *nm = strtok(list, ",; "); nm; nm = strtok(0, ",; ")) {
        size_t nl = strlen(nm); int found = 0;
        for (int m = 0; m < 3 && !found; m++) {
            uint32_t b = bases[m], sz = win_image_size(b); const uint8_t *p = GP(b);
            if (!sz || sz > 0x4000000u) continue;
            for (uint32_t o = 1; o + nl + 1 < sz && !found; o++) {
                if (p[o] != (uint8_t)nm[0] || p[o - 1] || p[o + nl] || memcmp(p + o, nm, nl)) continue;
                uint32_t sva = b + o;
                for (uint32_t q = 0xC; q + 0x10 < sz; q += 4) {
                    if (M4(b + q) != sva) continue;
                    uint32_t obj = b + q - 0xC, vt = M4(obj);
                    if (vt < b || vt >= b + sz) continue;
                    uint32_t fl = M4(obj + 0x14);
                    M4(obj + 0x14) = fl & ~0x12u;                  /* FCVAR_DEVELOPMENTONLY (1<<1), FCVAR_HIDDEN (1<<4) */
                    host_log("devcvars: %s at %08x flags %08x -> %08x", nm, obj, fl, fl & ~0x12u);
                    found = 1;
                }
            }
        }
        if (!found) host_log("devcvars: %s not found", nm);
    }
}
static int threads_cfg(const char *name, uint32_t access, uint32_t disp, uint32_t flags) {
    static int on = -1, thr = 0; if (on < 0) { thr = getenv("L4D2_THREADS_CFG") != NULL; on = 1; }
    size_t n = strlen(name), k = strlen("left4dead2\\cfg\\listenserver.cfg");
    if (!on || disp != 3 || (access & 0x50000006u) || (flags & 0x06000000u) || n < 20) return -1;
    char tail[48]; snprintf(tail, sizeof tail, "%s", name + (n > k ? n - k : 0)); for (char *q = tail; *q; q++) if (*q == '/') *q = '\\';
    if (strlen(tail) < 20 || strcasecmp(tail + strlen(tail) - 20, "cfg\\listenserver.cfg")) return -1;
    /* the engine looks in each search folder in turn: answer where the file really is, else at left4dead2\cfg */
    char hp[1200]; win_host_path_a(name, hp, sizeof hp);
    struct stat st; int real = !stat(hp, &st) && S_ISREG(st.st_mode);
    if (!real && (strlen(tail) != k || (n > k && name[n - k - 1] != '\\' && name[n - k - 1] != '/'))) return -1;
    dev_cvars_unlock();
    const char *u = getenv("L4D2_USER_DIR"); if (!u) return -1;
    char tmp[700]; snprintf(tmp, sizeof tmp, "%s/.threads-cfg.tmp", u);
    int out = open(tmp, O_BIN | O_RDWR | O_CREAT | O_TRUNC, 0666); if (out < 0) return -1;
    remove(tmp);
    int in = real ? open(hp, O_BIN | O_RDONLY) : -1;
    if (in >= 0) { char buf[4096]; ssize_t r; while ((r = read(in, buf, sizeof buf)) > 0) if (write(out, buf, (size_t)r) != r) break; close(in); }
    /* cl_threaded_bone_setup 1 (2026-12-19): the engine works out the animated models' skeletons on its job threads
     * (the Xbox 360 build did); horde 23.6 -> 25.3 pairs/s. L4D2_BONETHREADS=0 = off */
    /* picture.txt "hostthread" (L4D2_HOSTTHREAD=n): host_thread_mode n, the server tick on its own thread next to the
     * client; horde 24.6 -> 27.3 pairs/s (mode 2, 3 runs each). Default since 2026-12-19 (main_android.c; "nohostthread" = off) */
    /* gl_clear 1 tried 2026-12-19: no change (the mod's eye views do not use it); vk13emu.c eye clear does the job */
    char add[200], ht[40] = ""; const char *fm = getenv("L4D2_FPS_MAX"), *hm = getenv("L4D2_HOSTTHREAD");
    if (hm) snprintf(ht, sizeof ht, "host_thread_mode %d\n", atoi(hm));
    int an = snprintf(add, sizeof add, "\n%s%s%sfps_max %d\n", thr ? "mat_queue_mode 2\n" : "", bone_threads() ? "cl_threaded_bone_setup 1\n" : "", ht, fm ? atoi(fm) : 0);
    if (write(out, add, (size_t)an) != (ssize_t)an) { close(out); return -1; }
    lseek(out, 0, SEEK_SET);
    host_log("listenserver.cfg read%s, added:%s", in >= 0 ? " (the user's own)" : "", add);
    return out;
}
static uint32_t file_open(const char *name_utf8, uint32_t access, uint32_t disp, uint32_t flags) {
    { int fd = threads_cfg(name_utf8, access, disp, flags);
      if (fd >= 0) { WFile *f = wfile_new(F_DISK); f->fd = fd; snprintf(f->path, sizeof f->path, "%s", name_utf8); g_last_error = 0; return handle_new(H_FILE, f); } }
    if (log_files < 0) log_files = getenv("FGM_LOG_FILES") || getenv("L4D2_LOG_FILES");
    /* devices */
    const char *dev = name_utf8;
    if (!strncmp(dev, "\\\\.\\", 4)) dev += 4;
    if (!strcasecmp(dev, "NUL")) { WFile *f = wfile_new(F_NUL); g_last_error = 0; return handle_new(H_FILE, f); }
    if (!strcasecmp(dev, "CONIN$") || !strcasecmp(dev, "CONOUT$") || !strcasecmp(dev, "CON")) {
        WFile *f = !strcasecmp(dev, "CONIN$") ? &con_in : &con_out; win_obj_ref(f); g_last_error = 0; return handle_new(H_FILE, f);
    }
    if (dev != name_utf8 || !strncasecmp(name_utf8, "\\\\.\\pipe\\", 9)) { g_last_error = 2; return INVALID; }   /* other devices, named pipes */
    if (disp < 1 || disp > 5) { g_last_error = 87; return INVALID; }
    if (neg_on < 0) { const char *e = getenv("L4D2_NEGCACHE"); neg_on = !(e && !atoi(e)); }
    uint64_t nh = 0;
    if (neg_on && disp == 3 && !(access & 0x50000006u) && !(flags & 0x06000000u)) { nh = neg_hash(name_utf8); int e = neg_get(nh); if (e) { g_last_error = (uint32_t)e; return INVALID; } }
    char hp[1200]; win_host_path_a(name_utf8, hp, sizeof hp);
    int write = (access & 0x50000006u) != 0;
    {   /* a map file read: the level is loading (vr_xr_android.c stops pacing the loading screen) */
        extern void vrb_map_loading(const char *what) __attribute__((weak));
        size_t hl = strlen(hp);
        if (vrb_map_loading && !write && hl > 4 && !strcasecmp(hp + hl - 4, ".bsp")) vrb_map_loading(hp);
    }
    struct stat st; int ex = exists_mode(hp, &st);
    if (ex && S_ISDIR(st.st_mode)) {
        if (!(flags & 0x02000000u) || disp == 1 || disp == 2 || disp == 5) { g_last_error = 5; return INVALID; }
        WFile *f = wfile_new(F_DIR); snprintf(f->path, sizeof f->path, "%s", hp);
        g_last_error = disp == 4 ? 183 : 0;
        return handle_new(H_FILE, f);
    }
    if (disp == 1 && ex) { g_last_error = 80; return INVALID; }
    if ((disp == 3 || disp == 5) && !ex) { g_last_error = parent_exists(hp) ? 2 : 3; if (nh) neg_put(nh, (int)g_last_error); if (log_files) host_log("open %s: not found", hp); return INVALID; }
    int creates = disp == 1 || disp == 2 || (disp == 4 && !ex);
    if (neg_on && (creates || write || disp == 5)) neg_clear();
    if (write || creates || disp == 5 || (flags & 0x04000000u)) {
        if (!ex && !parent_exists(hp) && !host_layer_rel(hp) && !in_user_layer(hp)) { g_last_error = 3; return INVALID; }
        host_write_redirect(hp, sizeof hp);              /* user folder, copied up if it exists below */
        if (!win_write_allowed(hp)) { g_last_error = 5; return INVALID; }
        write = 1;
    }
    int of = O_BIN | (write ? O_RDWR : O_RDONLY);
    if (creates) of |= O_CREAT;
    if (disp == 2 || disp == 5) of |= O_TRUNC;
    if (disp == 1) of |= O_EXCL;
    int fd = open(hp, of, 0666);
    if (fd < 0) { g_last_error = errno == ENOENT ? 3 : errno == EEXIST ? 80 : 5; if (log_files) host_log("open %s: failed (%d)", hp, errno); return INVALID; }
    WFile *f = wfile_new(F_DISK); f->fd = fd; f->write = write; f->delete_on_close = (flags & 0x04000000u) != 0;
    snprintf(f->path, sizeof f->path, "%s", hp);
    g_last_error = (ex && (disp == 2 || disp == 4)) ? 183 : 0;
    if (log_files) host_log("open %s %s", write ? "w" : "r", hp);
    return handle_new(H_FILE, f);
}
S(CreateFileA) { char n[2048]; win_ansi_to_utf8(GP(ARG(0)), n, sizeof n); { extern int g_waitlog; static unsigned k; if (g_waitlog > 0 && c->tid == 1 && (k++ % 50) < 6) host_log("waitlog: open #%u %s (from %08x)", k, n, M4(ESP)); } RET_STD(7, file_open(n, ARG(1), ARG(4), ARG(5))); }
S(CreateFileW) { char n[2048]; gw_to_utf8(GP(ARG(0)), n, sizeof n); RET_STD(7, file_open(n, ARG(1), ARG(4), ARG(5))); }
/* CreateFile2(name, access, share, disposition, CREATEFILE2_EXTENDED_PARAMETERS*: size, attrs, flags, ...) */
S(CreateFile2) {
    char n[2048]; gw_to_utf8(GP(ARG(0)), n, sizeof n);
    uint32_t p = ARG(4), flags = p ? (M4(p + 8) | M4(p + 4)) : 0;
    RET_STD(5, file_open(n, ARG(1), ARG(3), flags));
}
/* OpenFile(name, OFSTRUCT*, style): OF_EXIST 0x4000, OF_READWRITE 2, OF_WRITE 1, OF_CREATE 0x1000 */
S(OpenFile) {
    char n[1024]; win_ansi_to_utf8(GP(ARG(0)), n, sizeof n);
    uint32_t st = ARG(2), of = ARG(1);
    if (of) { memset(GP(of), 0, 136); M1(of) = 136; }
    if (st & 0x4000) { char hp[1200]; win_host_path_a(n, hp, sizeof hp); if (!exists(hp, 0)) { if (of) M2(of + 2) = 2; RET_STD(3, INVALID); } RET_STD(3, 1); }
    uint32_t h = file_open(n, (st & 3) ? 0xC0000000u : 0x80000000u, (st & 0x1000) ? 2 : 3, 0);
    if (h == INVALID && of) M2(of + 2) = (uint16_t)g_last_error;
    RET_STD(3, h);
}

/* OVERLAPPED: +0 Internal, +4 InternalHigh, +8 Offset, +12 OffsetHigh, +16 hEvent.
 * I/O is done at once; the event is set so the game's wait returns immediately. */
static void ov_done(uint32_t ov, uint32_t n, uint32_t status) {
    M4(ov) = status; M4(ov + 4) = n;
    if (M4(ov + 16)) wobj_event_set(M4(ov + 16) & ~1u);
}
static int pipe_read(Pipe *p, uint8_t *dst, uint32_t want, uint32_t *got) {
    pthread_mutex_lock(&p->m);
    while (!p->n && p->writers) pthread_cond_wait(&p->cv, &p->m);
    if (!p->n) { pthread_mutex_unlock(&p->m); *got = 0; return 0; }   /* broken pipe */
    uint32_t n = 0;
    while (n < want && p->n) { dst[n++] = p->buf[p->head]; p->head = (p->head + 1) % sizeof p->buf; p->n--; }
    pthread_cond_broadcast(&p->cv);
    pthread_mutex_unlock(&p->m);
    *got = n; return 1;
}
static int pipe_write(Pipe *p, const uint8_t *src, uint32_t n) {
    pthread_mutex_lock(&p->m);
    for (uint32_t i = 0; i < n; ) {
        if (!p->readers) { pthread_mutex_unlock(&p->m); return 0; }
        if (p->n == sizeof p->buf) { pthread_cond_wait(&p->cv, &p->m); continue; }
        p->buf[(p->head + p->n) % sizeof p->buf] = src[i++]; p->n++;
        pthread_cond_broadcast(&p->cv);
    }
    pthread_mutex_unlock(&p->m);
    return 1;
}
static int file_rw(WFile *f, uint32_t buf, uint32_t n, uint32_t *done, uint32_t ov, int wr) {
    *done = 0;
    switch (f->kind) {
    case F_NUL: *done = wr ? n : 0; return 1;
    case F_CON_IN: return 1;
    case F_CON_OUT: if (wr) { con_write(f, GP(buf), n); *done = n; } return 1;
    case F_PIPE_R: if (wr) { g_last_error = 5; return 0; } if (!pipe_read(f->pipe, GP(buf), n, done)) { g_last_error = 109; return 0; } return 1;
    case F_PIPE_W: if (!wr) { g_last_error = 5; return 0; } if (!pipe_write(f->pipe, GP(buf), n)) { g_last_error = 232; return 0; } *done = n; return 1;
    case F_DIR: g_last_error = 5; return 0;
    }
    if (wr && !f->write) { g_last_error = 5; return 0; }
    pthread_mutex_lock(&f->m);
    if (ov) lseek64_(f->fd, (int64_t)(M4(ov + 8) | (uint64_t)M4(ov + 12) << 32), SEEK_SET);
    uint32_t tot = 0;
    while (tot < n) {
        long r = wr ? (long)write(f->fd, GP(buf + tot), n - tot) : (long)read(f->fd, GP(buf + tot), n - tot);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        tot += (uint32_t)r;
    }
    pthread_mutex_unlock(&f->m);
    *done = tot;
    if (wr && tot < n) { g_last_error = 112; return 0; }                 /* disk full */
    return 1;
}
S(ReadFile) {
    WFile *f = wf(ARG(0)); uint32_t ov = ARG(4), n = 0;
    if (!f) { g_last_error = 6; RET_STD(5, 0); }
    int ok = file_rw(f, ARG(1), ARG(2), &n, ov, 0);
    if (ARG(3)) M4(ARG(3)) = n;
    if (ov) ov_done(ov, n, ok ? (n || !ARG(2) ? 0 : 0xC0000011u) : 0xC0000001u);
    if (ok && ov && !n && ARG(2) && f->kind == F_DISK) { g_last_error = 38; RET_STD(5, 0); }   /* ERROR_HANDLE_EOF */
    RET_STD(5, ok);
}
S(WriteFile) {
    WFile *f = wf(ARG(0)); uint32_t ov = ARG(4), n = 0;
    if (!f) { g_last_error = 6; RET_STD(5, 0); }
    int ok = file_rw(f, ARG(1), ARG(2), &n, ov, 1);
    if (ARG(3)) M4(ARG(3)) = n;
    if (ov) ov_done(ov, n, ok ? 0 : 0xC0000001u);
    RET_STD(5, ok);
}
/* GetOverlappedResult(h, ov, n*, wait) */
S(GetOverlappedResult) {
    uint32_t ov = ARG(1);
    if (ARG(2)) M4(ARG(2)) = M4(ov + 4);
    if (M4(ov) == 0xC0000011u) { g_last_error = 38; RET_STD(4, 0); }
    if (M4(ov)) { g_last_error = 31; RET_STD(4, 0); }
    RET_STD(4, 1);
}
S(GetOverlappedResultEx) {
    uint32_t ov = ARG(1);
    if (ARG(2)) M4(ARG(2)) = M4(ov + 4);
    if (M4(ov) == 0xC0000011u) { g_last_error = 38; RET_STD(5, 0); }
    RET_STD(5, M4(ov) == 0);
}
S(CancelIo) { RET_STD(1, wf(ARG(0)) != 0); }
S(CancelIoEx) { if (!wf(ARG(0))) { g_last_error = 6; RET_STD(2, 0); } g_last_error = 1168; RET_STD(2, 0); }   /* nothing pending */
static int64_t fd_size(WFile *f) {
    if (f->fd < 0) return 0;
    struct stat st; if (fstat(f->fd, &st)) return 0;
    return (int64_t)st.st_size;
}
S(GetFileSize) {
    WFile *f = wf(ARG(0)); if (!f) { g_last_error = 6; RET_STD(2, INVALID); }
    int64_t n = fd_size(f); if (ARG(1)) M4(ARG(1)) = (uint32_t)(n >> 32);
    g_last_error = 0;
    RET_STD(2, (uint32_t)n);
}
S(GetFileSizeEx) { WFile *f = wf(ARG(0)); if (!f) { g_last_error = 6; RET_STD(2, 0); } M8(ARG(1)) = (uint64_t)fd_size(f); RET_STD(2, 1); }
static int seek_to(WFile *f, int64_t off, uint32_t how, int64_t *res) {
    if (f->kind != F_DISK) { *res = 0; return 1; }
    pthread_mutex_lock(&f->m);
    int64_t base = how == 0 ? 0 : how == 1 ? (int64_t)lseek64_(f->fd, 0, SEEK_CUR) : fd_size(f);
    if (base + off < 0) { pthread_mutex_unlock(&f->m); g_last_error = 131; return 0; }
    *res = (int64_t)lseek64_(f->fd, base + off, SEEK_SET);
    pthread_mutex_unlock(&f->m);
    return 1;
}
S(SetFilePointer) {
    WFile *f = wf(ARG(0)); if (!f) { g_last_error = 6; RET_STD(4, INVALID); }
    int64_t off = ARG(2) ? (int64_t)(ARG(1) | (uint64_t)M4(ARG(2)) << 32) : (int64_t)(int32_t)ARG(1), p;
    if (!seek_to(f, off, ARG(3), &p)) RET_STD(4, INVALID);
    if (ARG(2)) M4(ARG(2)) = (uint32_t)((uint64_t)p >> 32);
    g_last_error = 0;
    RET_STD(4, (uint32_t)p);
}
S(SetFilePointerEx) {
    WFile *f = wf(ARG(0)); if (!f) { g_last_error = 6; RET_STD(5, 0); }
    int64_t off = (int64_t)(ARG(1) | (uint64_t)ARG(2) << 32), p;
    if (!seek_to(f, off, ARG(4), &p)) RET_STD(5, 0);
    if (ARG(3)) M8(ARG(3)) = (uint64_t)p;
    RET_STD(5, 1);
}
S(SetEndOfFile) {
    WFile *f = wf(ARG(0)); if (!f || f->kind != F_DISK) { g_last_error = 6; RET_STD(1, 0); }
    if (!f->write) { g_last_error = 5; RET_STD(1, 0); }
    pthread_mutex_lock(&f->m);
    int r = ftrunc_(f->fd, lseek64_(f->fd, 0, SEEK_CUR));
    pthread_mutex_unlock(&f->m);
    RET_STD(1, r == 0);
}
S(FlushFileBuffers) {
    WFile *f = wf(ARG(0)); if (!f) { g_last_error = 6; RET_STD(1, 0); }
#ifdef _WIN32
    if (f->fd >= 0) _commit(f->fd);
#else
    if (f->fd >= 0) fsync(f->fd);
#endif
    RET_STD(1, 1);
}
/* FILE_TYPE_DISK 1, CHAR 2, PIPE 3 */
S(GetFileType) {
    WFile *f = wf(ARG(0)); if (!f) { g_last_error = 6; RET_STD(1, 0); }
    g_last_error = 0;
    RET_STD(1, f->kind == F_DISK || f->kind == F_DIR ? 1 : (f->kind == F_PIPE_R || f->kind == F_PIPE_W) ? 3 : 2);
}
/* BY_HANDLE_FILE_INFORMATION: attrs, ctime, atime, mtime, volume serial, size hi/lo, links, index hi/lo */
static int file_stat(WFile *f, struct stat *st) {
    if (f->fd >= 0) return fstat(f->fd, st) == 0;
    if (f->kind == F_DIR) return stat(f->path, st) == 0;
    memset(st, 0, sizeof *st); return 1;
}
S(GetFileInformationByHandle) {
    WFile *f = wf(ARG(0)); if (!f) { g_last_error = 6; RET_STD(2, 0); }
    struct stat st; if (!file_stat(f, &st)) { g_last_error = 5; RET_STD(2, 0); }
    uint32_t o = ARG(1); memset(GP(o), 0, 52);
    M4(o) = attrs_of_st(&st);
    M8(o + 4) = ft_of(st.st_ctime); M8(o + 12) = ft_of(st.st_atime); M8(o + 20) = ft_of(st.st_mtime);
    M4(o + 28) = 0x4C344432u;
    M4(o + 32) = (uint32_t)((uint64_t)st.st_size >> 32); M4(o + 36) = (uint32_t)st.st_size; M4(o + 40) = 1;
    M4(o + 48) = name_hash(f->path);
    RET_STD(2, 1);
}
/* class 0 FileBasicInfo, 1 FileStandardInfo, 2 FileNameInfo, 9 FileAttributeTagInfo, 18 FileIdInfo */
S(GetFileInformationByHandleEx) {
    WFile *f = wf(ARG(0)); if (!f) { g_last_error = 6; RET_STD(4, 0); }
    struct stat st; if (!file_stat(f, &st)) { g_last_error = 5; RET_STD(4, 0); }
    uint32_t o = ARG(2), sz = ARG(3);
    switch (ARG(1)) {
    case 0: if (sz < 40) break; memset(GP(o), 0, 40);
        M8(o) = ft_of(st.st_ctime); M8(o + 8) = ft_of(st.st_atime); M8(o + 16) = ft_of(st.st_mtime); M8(o + 24) = ft_of(st.st_mtime); M4(o + 32) = attrs_of_st(&st);
        RET_STD(4, 1);
    case 1: if (sz < 24) break; memset(GP(o), 0, 24);
        M8(o) = ((uint64_t)st.st_size + 4095) & ~4095ull; M8(o + 8) = (uint64_t)st.st_size; M4(o + 16) = 1; M1(o + 21) = S_ISDIR(st.st_mode) ? 1 : 0;
        RET_STD(4, 1);
    case 2: {
        char g[1200]; win_guest_path(f->path, g, sizeof g);
        const char *p = isalpha((unsigned char)g[0]) && g[1] == ':' ? g + 2 : g;
        gwchar w[1200]; utf8_to_gw(p, w, 1200); uint32_t n = (uint32_t)gw_len(w) * 2;
        if (sz < 4) break;
        M4(o) = n;
        if (sz < 4 + n) { memcpy(GP(o + 4), w, sz - 4); g_last_error = 234; RET_STD(4, 0); }
        memcpy(GP(o + 4), w, n);
        RET_STD(4, 1);
    }
    case 9: if (sz < 8) break; M4(o) = attrs_of_st(&st); M4(o + 4) = 0; RET_STD(4, 1);
    case 18: if (sz < 24) break; memset(GP(o), 0, 24); M8(o) = 0x4C344432u; M4(o + 8) = name_hash(f->path); RET_STD(4, 1);
    default: g_last_error = 87; RET_STD(4, 0);
    }
    g_last_error = 24; RET_STD(4, 0);
}
static int do_rename(const char *from_hp, const char *to_g, int replace);
/* class 0 basic (times), 3 rename, 4 disposition, 5 allocation, 6 end of file, 21 disposition ex */
S(SetFileInformationByHandle) {
    WFile *f = wf(ARG(0)); if (!f) { g_last_error = 6; RET_STD(4, 0); }
    uint32_t o = ARG(2);
    switch (ARG(1)) {
    case 0: RET_STD(4, 1);
    case 4: f->delete_on_close = M1(o) != 0; RET_STD(4, 1);
    case 21: f->delete_on_close = (M4(o) & 1) != 0; RET_STD(4, 1);
    case 5: RET_STD(4, 1);
    case 6:
        if (f->kind != F_DISK || !f->write) { g_last_error = 5; RET_STD(4, 0); }
        RET_STD(4, ftrunc_(f->fd, (int64_t)M8(o)) == 0);
    case 3: {   /* FILE_RENAME_INFO: ReplaceIfExists (BOOLEAN, 4 bytes on x86), RootDirectory, FileNameLength, FileName */
        char to[1200]; gwchar w[600]; uint32_t n = M4(o + 8) / 2; if (n > 599) n = 599;
        memcpy(w, GP(o + 12), n * 2); w[n] = 0; gw_to_utf8(w, to, sizeof to);
        RET_STD(4, do_rename(f->path, to, M1(o) != 0));
    }
    }
    g_last_error = 87; RET_STD(4, 0);
}
/* GetFinalPathNameByHandle(h, buf, cch, flags: 0 DOS "\\?\C:\..", 1 GUID, 2 NT "\Device\..", 4 none "\L4D2\..") */
static uint32_t final_path(uint32_t h, uint32_t buf, uint32_t cch, uint32_t flags, int wide) {
    WFile *f = wf(h); if (!f || (f->kind != F_DISK && f->kind != F_DIR)) { g_last_error = 6; return 0; }
    char g[1200], o[1300]; win_guest_path(f->path, g, sizeof g);
    const char *nodrive = isalpha((unsigned char)g[0]) && g[1] == ':' ? g + 2 : g;
    if ((flags & 7) == 2) snprintf(o, sizeof o, "\\Device\\HarddiskVolume3%s", nodrive);
    else if ((flags & 7) == 4) snprintf(o, sizeof o, "%s", nodrive);
    else snprintf(o, sizeof o, "\\\\?\\%s", g);
    return put_str(buf, cch, o, wide);
}
S(GetFinalPathNameByHandleW) { RET_STD(4, final_path(ARG(0), ARG(1), ARG(2), ARG(3), 1)); }
S(GetFinalPathNameByHandleA) { RET_STD(4, final_path(ARG(0), ARG(1), ARG(2), ARG(3), 0)); }
S(SetFileTime) {
    WFile *f = wf(ARG(0)); if (!f) { g_last_error = 6; RET_STD(4, 0); }
    if (f->kind == F_DISK && f->write && in_user_layer(f->path) && (ARG(2) || ARG(3))) {
        struct stat st; fstat(f->fd, &st);
        struct utimbuf u = { ARG(2) ? time_of_ft(M8(ARG(2))) : st.st_atime, ARG(3) ? time_of_ft(M8(ARG(3))) : st.st_mtime };
        utime(f->path, &u);
    }
    RET_STD(4, 1);
}
S(GetFileTime) {
    WFile *f = wf(ARG(0)); if (!f) { g_last_error = 6; RET_STD(4, 0); }
    struct stat st; if (!file_stat(f, &st)) { g_last_error = 5; RET_STD(4, 0); }
    if (ARG(1)) M8(ARG(1)) = ft_of(st.st_ctime); if (ARG(2)) M8(ARG(2)) = ft_of(st.st_atime); if (ARG(3)) M8(ARG(3)) = ft_of(st.st_mtime);
    RET_STD(4, 1);
}
S(LockFile) { RET_STD(5, wf(ARG(0)) != 0); }
S(UnlockFile) { RET_STD(5, wf(ARG(0)) != 0); }
S(LockFileEx) { if (ARG(5)) ov_done(ARG(5), 0, 0); RET_STD(6, wf(ARG(0)) != 0); }
S(UnlockFileEx) { RET_STD(5, wf(ARG(0)) != 0); }
S(DeviceIoControl) { g_last_error = 1; RET_STD(8, 0); }

/* ================= names: attributes, delete, move, copy, directories ================= */
static uint32_t attrs_path(const char *hp) { struct stat st; if (stat(hp, &st)) return INVALID; return attrs_of_st(&st); }
static uint32_t get_attrs(uint32_t name, int wide) {
    char hp[1200]; gpath(name, wide, hp, sizeof hp);
    uint32_t a = attrs_path(hp);
    if (a == INVALID) g_last_error = parent_exists(hp) ? 2 : 3;
    return a;
}
S(GetFileAttributesA) { RET_STD(1, get_attrs(ARG(0), 0)); }
S(GetFileAttributesW) { RET_STD(1, get_attrs(ARG(0), 1)); }
/* WIN32_FILE_ATTRIBUTE_DATA: attrs, ctime, atime, mtime, size hi, size lo */
static int get_attrs_ex(uint32_t name, uint32_t out, int wide) {
    char hp[1200]; gpath(name, wide, hp, sizeof hp);
    struct stat st; if (stat(hp, &st)) { g_last_error = parent_exists(hp) ? 2 : 3; return 0; }
    M4(out) = attrs_of_st(&st); M8(out + 4) = ft_of(st.st_ctime); M8(out + 12) = ft_of(st.st_atime); M8(out + 20) = ft_of(st.st_mtime);
    M4(out + 28) = S_ISDIR(st.st_mode) ? 0 : (uint32_t)((uint64_t)st.st_size >> 32); M4(out + 32) = S_ISDIR(st.st_mode) ? 0 : (uint32_t)st.st_size;
    return 1;
}
S(GetFileAttributesExA) { RET_STD(3, get_attrs_ex(ARG(0), ARG(2), 0)); }
S(GetFileAttributesExW) { RET_STD(3, get_attrs_ex(ARG(0), ARG(2), 1)); }
/* attributes are not stored (read-only, hidden, ...): the file only has to exist */
S(SetFileAttributesA) { RET_STD(2, get_attrs(ARG(0), 0) != INVALID); }
S(SetFileAttributesW) { RET_STD(2, get_attrs(ARG(0), 1) != INVALID); }
static int delete_file(const char *hp) {
    struct stat st;
    if (stat(hp, &st)) { g_last_error = parent_exists(hp) ? 2 : 3; return 0; }
    if (S_ISDIR(st.st_mode)) { g_last_error = 5; return 0; }
    if (!in_user_layer(hp)) { host_log("DeleteFile %s refused: not in the user folder", hp); g_last_error = 5; return 0; }
    host_user_layer_changed(); if (!win_write_allowed(hp) || remove(hp)) { g_last_error = 5; return 0; }
    return 1;
}
S(DeleteFileA) { char hp[1200]; apath(ARG(0), hp, sizeof hp); RET_STD(1, delete_file(hp)); }
S(DeleteFileW) { char hp[1200]; wpath(ARG(0), hp, sizeof hp); RET_STD(1, delete_file(hp)); }
static int create_dir(const char *hp_in) {
    char hp[1200]; snprintf(hp, sizeof hp, "%s", hp_in);
    if (exists(hp, 0)) { g_last_error = 183; return 0; }
    if (!parent_exists(hp)) {
        /* the parent may exist in another layer only */
        char u[1200]; user_target(hp, u, sizeof u);
        char par[1200]; snprintf(par, sizeof par, "%s", hp); char *s = strrchr(par, '/'); if (s) *s = 0;
        char gp[1200]; win_guest_path(par, gp, sizeof gp); char hpar[1200]; win_host_path_a(gp, hpar, sizeof hpar);
        if (!exists(hpar, 0)) { g_last_error = 3; return 0; }
    }
    host_write_redirect(hp, sizeof hp);
    if (!win_write_allowed(hp)) { g_last_error = 5; return 0; }
    host_user_layer_changed(); if (mkdir_(hp)) { g_last_error = errno == EEXIST ? 183 : 3; return 0; }
    return 1;
}
S(CreateDirectoryA) { char hp[1200]; apath(ARG(0), hp, sizeof hp); RET_STD(2, create_dir(hp)); }
S(CreateDirectoryW) { char hp[1200]; wpath(ARG(0), hp, sizeof hp); RET_STD(2, create_dir(hp)); }
S(CreateDirectoryExW) { char hp[1200]; wpath(ARG(1), hp, sizeof hp); RET_STD(3, create_dir(hp)); }
static int remove_dir(const char *hp) {
    struct stat st;
    if (stat(hp, &st)) { g_last_error = 2; return 0; }
    if (!S_ISDIR(st.st_mode)) { g_last_error = 267; return 0; }
    if (!in_user_layer(hp)) { g_last_error = 5; return 0; }
    host_user_layer_changed(); if (!win_write_allowed(hp) || rmdir(hp)) { g_last_error = errno == ENOTEMPTY || errno == EEXIST ? 145 : 5; return 0; }
    return 1;
}
S(RemoveDirectoryA) { char hp[1200]; apath(ARG(0), hp, sizeof hp); RET_STD(1, remove_dir(hp)); }
S(RemoveDirectoryW) { char hp[1200]; wpath(ARG(0), hp, sizeof hp); RET_STD(1, remove_dir(hp)); }
/* rename: only a file in the user folder can be moved (a lower-layer one cannot disappear) */
static int do_rename(const char *from, const char *to_g, int replace) {
    struct stat st;
    if (stat(from, &st)) { g_last_error = 2; return 0; }
    if (!in_user_layer(from)) { host_log("MoveFile %s refused: not in the user folder", from); g_last_error = 5; return 0; }
    char to[1200]; win_host_path_a(to_g, to, sizeof to);
    int to_exists = exists(to, 0);
    if (to_exists && !replace) { g_last_error = 183; return 0; }
    char ut[1200]; user_target(to, ut, sizeof ut);
    if (!win_write_allowed(ut) || !win_write_allowed(from)) { g_last_error = 5; return 0; }
    mkdir_parents(ut);
    if (exists(ut, 0)) { if (!replace) { g_last_error = 183; return 0; } remove(ut); }
    host_user_layer_changed(); if (rename(from, ut)) { g_last_error = 5; return 0; }
    return 1;
}
static int move_file(uint32_t from, uint32_t to, uint32_t flags, int wide) {
    char hp[1200]; gpath(from, wide, hp, sizeof hp);
    if (!to) { if (flags & 4) { g_last_error = 5; return 0; } return delete_file(hp); }   /* delayed delete: refused */
    char t[2048]; if (wide) gw_to_utf8(GP(to), t, sizeof t); else win_ansi_to_utf8(GP(to), t, sizeof t);
    if ((flags & 2) && !in_user_layer(hp)) {                       /* MOVEFILE_COPY_ALLOWED: copy, cannot remove */
        g_last_error = 5; return 0;
    }
    return do_rename(hp, t, flags & 1);
}
S(MoveFileA) { RET_STD(2, move_file(ARG(0), ARG(1), 0, 0)); }
S(MoveFileW) { RET_STD(2, move_file(ARG(0), ARG(1), 0, 1)); }
S(MoveFileExA) { RET_STD(3, move_file(ARG(0), ARG(1), ARG(2), 0)); }
S(MoveFileExW) { RET_STD(3, move_file(ARG(0), ARG(1), ARG(2), 1)); }
static int copy_file(const char *src, const char *dst_g, int fail_if_exists) {
    struct stat st;
    if (stat(src, &st)) { g_last_error = 2; return 0; }
    if (S_ISDIR(st.st_mode)) { g_last_error = 5; return 0; }
    char dst[1200]; win_host_path_a(dst_g, dst, sizeof dst);
    if (fail_if_exists && exists(dst, 0)) { g_last_error = 80; return 0; }
    char ut[1200]; user_target(dst, ut, sizeof ut);
    if (!win_write_allowed(ut)) { g_last_error = 5; return 0; }
    mkdir_parents(ut);
    FILE *in = fopen(src, "rb"); if (!in) { g_last_error = 5; return 0; }
    FILE *out = fopen(ut, "wb"); if (!out) { fclose(in); g_last_error = 5; return 0; }
    char buf[65536]; size_t n; int ok = 1;
    while ((n = fread(buf, 1, sizeof buf, in)) > 0) if (fwrite(buf, 1, n, out) != n) { ok = 0; break; }
    fclose(in); fclose(out);
    if (!ok) { g_last_error = 112; return 0; }
    return 1;
}
static int copy_names(uint32_t a, uint32_t b, int fail, int wide) {
    char hp[1200]; gpath(a, wide, hp, sizeof hp);
    char t[2048]; if (wide) gw_to_utf8(GP(b), t, sizeof t); else win_ansi_to_utf8(GP(b), t, sizeof t);
    return copy_file(hp, t, fail);
}
S(CopyFileA) { RET_STD(3, copy_names(ARG(0), ARG(1), ARG(2) != 0, 0)); }
S(CopyFileW) { RET_STD(3, copy_names(ARG(0), ARG(1), ARG(2) != 0, 1)); }
/* (src, dst, progress, data, cancel*, flags: 1 = COPY_FILE_FAIL_IF_EXISTS) */
S(CopyFileExA) { RET_STD(6, copy_names(ARG(0), ARG(1), ARG(5) & 1, 0)); }
S(CopyFileExW) { RET_STD(6, copy_names(ARG(0), ARG(1), ARG(5) & 1, 1)); }
/* CopyFile2(src, dst, COPYFILE2_EXTENDED_PARAMETERS*: size, flags, ...) -> HRESULT */
S(CopyFile2) {
    uint32_t flags = ARG(2) ? M4(ARG(2) + 4) : 0;
    if (copy_names(ARG(0), ARG(1), flags & 1, 1)) RET_STD(3, 0);
    RET_STD(3, 0x80070000u | (g_last_error & 0xffff));
}
/* ReplaceFile(replaced, replacement, backup, flags, 0, 0) */
static int replace_file(uint32_t replaced, uint32_t replacement, uint32_t backup, int wide) {
    char a[2048], b[1200], bk[2048];
    if (wide) gw_to_utf8(GP(replaced), a, sizeof a); else win_ansi_to_utf8(GP(replaced), a, sizeof a);
    char ahp[1200]; win_host_path_a(a, ahp, sizeof ahp);
    if (!exists(ahp, 0)) { g_last_error = 1176; return 0; }
    gpath(replacement, wide, b, sizeof b);
    if (backup) {
        if (wide) gw_to_utf8(GP(backup), bk, sizeof bk); else win_ansi_to_utf8(GP(backup), bk, sizeof bk);
        if (!copy_file(ahp, bk, 0)) return 0;
    }
    if (!do_rename(b, a, 1)) { g_last_error = 1177; return 0; }
    return 1;
}
S(ReplaceFileW) { RET_STD(6, replace_file(ARG(0), ARG(1), ARG(2), 1)); }
S(ReplaceFileA) { RET_STD(6, replace_file(ARG(0), ARG(1), ARG(2), 0)); }
S(CreateHardLinkA) { g_last_error = 1; RET_STD(3, 0); }
S(CreateHardLinkW) { g_last_error = 1; RET_STD(3, 0); }
S(CreateSymbolicLinkA) { g_last_error = 1314; RET_STD(3, 0); }
S(CreateSymbolicLinkW) { g_last_error = 1314; RET_STD(3, 0); }

/* ================= FindFirstFile =================
 * pattern = folder + "\" + name with * and ?. The folder is listed in every layer that has it
 * (user, port, game: util.c host_path), each name once, upper layer first. */
typedef struct {
    WinObjHdr hdr;
    DIR *d; char dir[1200]; char pat[260]; char dirs[HOST_LAYERS][1200]; int ndirs, cur, dirs_only;
    char **seen; uint32_t seen_cap, seen_n;
} Find;
static int seen_add(Find *fd, const char *name) {
    if (fd->seen_n * 2 >= fd->seen_cap) {
        uint32_t nc = fd->seen_cap ? fd->seen_cap * 2 : 256; char **ns = calloc(nc, sizeof *ns);
        for (uint32_t i = 0; i < fd->seen_cap; i++) if (fd->seen[i]) { uint32_t j = name_hash(fd->seen[i]) & (nc - 1); while (ns[j]) j = (j + 1) & (nc - 1); ns[j] = fd->seen[i]; }
        free(fd->seen); fd->seen = ns; fd->seen_cap = nc;
    }
    uint32_t j = name_hash(name) & (fd->seen_cap - 1);
    while (fd->seen[j]) { if (!strcasecmp(fd->seen[j], name)) return 0; j = (j + 1) & (fd->seen_cap - 1); }
    fd->seen[j] = strdup(name); fd->seen_n++;
    return 1;
}
static void find_release(void *p) {
    Find *fd = p;
    if (fd->d) closedir(fd->d);
    for (uint32_t i = 0; i < fd->seen_cap; i++) free(fd->seen[i]);
    free(fd->seen); free(fd);
}
static int wild(const char *p, const char *s) {
    if (!*p) return !*s;
    if (*p == '*') { for (;; s++) { if (wild(p + 1, s)) return 1; if (!*s) return 0; } }
    if (!*s) return *p == '.' && !p[1];                        /* "name." matches "name" */
    if (*p == '?' || tolower((unsigned char)*p) == tolower((unsigned char)*s)) return wild(p + 1, s + 1);
    return 0;
}
static int pat_match(const char *pat, const char *name) {
    if (!strcmp(pat, "*.*") || !strcmp(pat, "*")) return 1;
    if (wild(pat, name)) return 1;
    if (!strchr(name, '.')) { char t[300]; snprintf(t, sizeof t, "%s.", name); return wild(pat, t); }
    return 0;
}
/* WIN32_FIND_DATA: attrs 0, ctime 4, atime 12, mtime 20, size hi 28, lo 32, reserved 36/40, name 44
 * (A: 260 chars + 14 alternate = 320 bytes; W: 520 + 28 bytes = 592) */
static int find_next(Find *fd, uint32_t out, int wide) {
    struct dirent *e;
    for (;;) {
        if (!fd->d) {
            if (fd->cur >= fd->ndirs) return 0;
            snprintf(fd->dir, sizeof fd->dir, "%s", fd->dirs[fd->cur++]);
            fd->d = opendir(fd->dir);
            if (!fd->d) continue;
        }
        e = readdir(fd->d);
        if (!e) { closedir(fd->d); fd->d = 0; continue; }
        if (!pat_match(fd->pat, e->d_name)) continue;
        if (!strcasecmp(e->d_name, "3724995607.vpk")) continue;      /* the VR mod's workshop file: already in this app */
        char full[1400]; snprintf(full, sizeof full, "%s/%s", fd->dir, e->d_name);
        struct stat st; if (stat(full, &st)) continue;
        if (fd->dirs_only && !S_ISDIR(st.st_mode)) continue;
        if (fd->ndirs > 1 && !seen_add(fd, e->d_name)) continue;
        memset(GP(out), 0, wide ? 592 : 320);
        M4(out) = attrs_of_st(&st);
        M8(out + 4) = ft_of(st.st_ctime); M8(out + 12) = ft_of(st.st_atime); M8(out + 20) = ft_of(st.st_mtime);
        if (!S_ISDIR(st.st_mode)) { M4(out + 28) = (uint32_t)((uint64_t)st.st_size >> 32); M4(out + 32) = (uint32_t)st.st_size; }
        if (wide) utf8_to_gw(e->d_name, GP(out + 44), 260); else win_utf8_to_ansi(e->d_name, GP(out + 44), 260);
        return 1;
    }
}
static uint32_t find_first(const char *name_utf8, uint32_t out, int wide, int dirs_only) {
    char full[2048]; full_path(name_utf8, full, sizeof full);
    char *bs = strrchr(full, '\\');
    if (!bs || !bs[1]) { g_last_error = 2; return INVALID; }
    Find *fd = calloc(1, sizeof *fd); fd->hdr.refs = 1; fd->hdr.release = find_release; fd->dirs_only = dirs_only;
    snprintf(fd->pat, sizeof fd->pat, "%s", bs + 1);
    *bs = 0;
    if (strlen(full) == 2 && full[1] == ':') strcat(full, "\\");
    char hdir[1200]; win_host_path_a(full, hdir, sizeof hdir);
    struct stat st;
    { int isdir, r = host_ro_lookup(hdir, 0, 0, &isdir);
      if (r < 0 ? (stat(hdir, &st) || !S_ISDIR(st.st_mode)) : !(r && isdir)) { find_release(fd); g_last_error = 3; return INVALID; } }
    fd->ndirs = host_layer_dirs(hdir, fd->dirs);
    /* one exact name (no wildcard): the engine's file-exists checks. Answered from the folder listings
     * (util.c host_ro_lookup) instead of listing every layer's folder on the FUSE storage */
    if (!strpbrk(fd->pat, "*?") && fd->pat[0] && fd->pat[strlen(fd->pat) - 1] != '.' && strcasecmp(fd->pat, "3724995607.vpk")) {
        int sure = 1; char hit[1400] = "";
        for (int i = 0; i < fd->ndirs && !hit[0]; i++) {
            char cand[1400], real[1400]; snprintf(cand, sizeof cand, "%s/%s", fd->dirs[i], fd->pat);
            int isdir, r = host_ro_lookup(cand, real, sizeof real, &isdir);
            if (r == 1) { if (!fd->dirs_only || isdir) snprintf(hit, sizeof hit, "%s", real); }
            else if (r < 0) { if (!stat(cand, &st)) { if (!fd->dirs_only || S_ISDIR(st.st_mode)) snprintf(hit, sizeof hit, "%s", cand); } else sure = 0; }
        }
        if (hit[0] && !stat(hit, &st)) {
            const char *nm = strrchr(hit, '/') + 1;
            memset(GP(out), 0, wide ? 592 : 320);
            M4(out) = attrs_of_st(&st);
            M8(out + 4) = ft_of(st.st_ctime); M8(out + 12) = ft_of(st.st_atime); M8(out + 20) = ft_of(st.st_mtime);
            if (!S_ISDIR(st.st_mode)) { M4(out + 28) = (uint32_t)((uint64_t)st.st_size >> 32); M4(out + 32) = (uint32_t)st.st_size; }
            if (wide) utf8_to_gw(nm, GP(out + 44), 260); else win_utf8_to_ansi(nm, GP(out + 44), 260);
            fd->cur = fd->ndirs;                                       /* nothing more to list */
            return handle_new(H_FIND, fd);
        }
        if (sure && !hit[0]) { find_release(fd); g_last_error = 2; return INVALID; }
    }
    if (!find_next(fd, out, wide)) { find_release(fd); g_last_error = 2; return INVALID; }
    return handle_new(H_FIND, fd);
}
static void find_name(uint32_t g, int wide, char *out, size_t cap) { if (wide) gw_to_utf8(GP(g), out, cap); else win_ansi_to_utf8(GP(g), out, cap); }
S(FindFirstFileA) { char n[2048]; find_name(ARG(0), 0, n, sizeof n); { extern int g_waitlog; static unsigned k; if (g_waitlog > 0 && c->tid == 1 && (k++ % 50) < 4) host_log("waitlog: find #%u %s (from %08x)", k, n, M4(ESP)); } RET_STD(2, find_first(n, ARG(1), 0, 0)); }
S(FindFirstFileW) { char n[2048]; find_name(ARG(0), 1, n, sizeof n); RET_STD(2, find_first(n, ARG(1), 1, 0)); }
/* FindFirstFileEx(name, info level, data, search op (1 = directories only), filter, flags) */
S(FindFirstFileExA) { char n[2048]; find_name(ARG(0), 0, n, sizeof n); RET_STD(6, find_first(n, ARG(2), 0, ARG(3) == 1)); }
S(FindFirstFileExW) { char n[2048]; find_name(ARG(0), 1, n, sizeof n); RET_STD(6, find_first(n, ARG(2), 1, ARG(3) == 1)); }
static Find *find_of(uint32_t h) { Handle *x = handle_get(h, H_FIND); return x ? x->p : 0; }
S(FindNextFileA) { Find *f = find_of(ARG(0)); if (!f) { g_last_error = 6; RET_STD(2, 0); } if (!find_next(f, ARG(1), 0)) { g_last_error = 18; RET_STD(2, 0); } RET_STD(2, 1); }
S(FindNextFileW) { Find *f = find_of(ARG(0)); if (!f) { g_last_error = 6; RET_STD(2, 0); } if (!find_next(f, ARG(1), 1)) { g_last_error = 18; RET_STD(2, 0); } RET_STD(2, 1); }
S(FindClose) { if (!find_of(ARG(0))) { g_last_error = 6; RET_STD(1, 0); } RET_STD(1, win_close_handle(ARG(0))); }
/* change notifications: an event that is never signaled (nothing else changes the folders) */
S(FindFirstChangeNotificationA) { RET_STD(3, wobj_handle_new_event(1, 0)); }
S(FindFirstChangeNotificationW) { RET_STD(3, wobj_handle_new_event(1, 0)); }
S(FindNextChangeNotification) { RET_STD(1, 1); }
S(FindCloseChangeNotification) { RET_STD(1, win_close_handle(ARG(0))); }

/* ================= path queries ================= */
static uint32_t full_path_name(uint32_t name, uint32_t cap, uint32_t buf, uint32_t filepart, int wide) {
    char in[2048], out[2048];
    if (wide) gw_to_utf8(GP(name), in, sizeof in); else win_ansi_to_utf8(GP(name), in, sizeof in);
    if (!in[0]) { g_last_error = 123; return 0; }
    full_path(in, out, sizeof out);
    uint32_t r = put_str(buf, cap, out, wide);
    if (r < cap && filepart) {
        uint32_t i = 0, last = 0;
        if (wide) { const gwchar *w = GP(buf); for (; w[i]; i++) if (w[i] == '\\') last = i + 1; M4(filepart) = w[last] ? buf + 2 * last : 0; }
        else { const char *a = GP(buf); for (; a[i]; i++) if (a[i] == '\\') last = i + 1; M4(filepart) = a[last] ? buf + last : 0; }
    }
    return r;
}
S(GetFullPathNameA) { RET_STD(4, full_path_name(ARG(0), ARG(1), ARG(2), ARG(3), 0)); }
S(GetFullPathNameW) { RET_STD(4, full_path_name(ARG(0), ARG(1), ARG(2), ARG(3), 1)); }
static uint32_t long_path(uint32_t in, uint32_t out, uint32_t cap, int wide) {
    char t[2048]; if (wide) gw_to_utf8(GP(in), t, sizeof t); else win_ansi_to_utf8(GP(in), t, sizeof t);
    char hp[1200]; win_host_path_a(t, hp, sizeof hp);
    if (!exists(hp, 0)) { g_last_error = 2; return 0; }
    return put_str(out, cap, t, wide);
}
S(GetLongPathNameA) { RET_STD(3, long_path(ARG(0), ARG(1), ARG(2), 0)); }
S(GetLongPathNameW) { RET_STD(3, long_path(ARG(0), ARG(1), ARG(2), 1)); }
S(GetShortPathNameA) { RET_STD(3, long_path(ARG(0), ARG(1), ARG(2), 0)); }
S(GetShortPathNameW) { RET_STD(3, long_path(ARG(0), ARG(1), ARG(2), 1)); }
static uint32_t get_cwd(uint32_t cap, uint32_t buf, int wide) {
    char d[1100]; pthread_mutex_lock(&cwd_mx); snprintf(d, sizeof d, "%s", cur_dir); pthread_mutex_unlock(&cwd_mx);
    if (strlen(d) == 2) strcat(d, "\\");
    return put_str(buf, cap, d, wide);
}
S(GetCurrentDirectoryA) { RET_STD(2, get_cwd(ARG(0), ARG(1), 0)); }
S(GetCurrentDirectoryW) { RET_STD(2, get_cwd(ARG(0), ARG(1), 1)); }
static int set_cwd(uint32_t g, int wide) {
    char in[2048], full[2048]; if (wide) gw_to_utf8(GP(g), in, sizeof in); else win_ansi_to_utf8(GP(g), in, sizeof in);
    full_path(in, full, sizeof full);
    size_t n = strlen(full); if (n > 3 && full[n - 1] == '\\') full[--n] = 0;
    char hp[1200]; win_host_path_a(full, hp, sizeof hp);
    struct stat st; if (stat(hp, &st) || !S_ISDIR(st.st_mode)) { g_last_error = stat(hp, &st) ? 2 : 267; return 0; }
    pthread_mutex_lock(&cwd_mx); snprintf(cur_dir, sizeof cur_dir, "%s", full); if (strlen(cur_dir) == 3) cur_dir[2] = 0; pthread_mutex_unlock(&cwd_mx);
    return 1;
}
S(SetCurrentDirectoryA) { RET_STD(1, set_cwd(ARG(0), 0)); }
S(SetCurrentDirectoryW) { RET_STD(1, set_cwd(ARG(0), 1)); }
#define TEMP_DIR GAME_WIN_DIR "\\temp\\"
S(GetTempPathA) { RET_STD(2, put_str(ARG(1), ARG(0), TEMP_DIR, 0)); }
S(GetTempPathW) { RET_STD(2, put_str(ARG(1), ARG(0), TEMP_DIR, 1)); }
/* GetTempFileName(dir, prefix, unique, out): unique 0 = pick a free name and create the file */
static uint32_t temp_file(uint32_t dir, uint32_t pre, uint32_t uniq, uint32_t out, int wide) {
    char d[1024], p[16]; if (wide) { gw_to_utf8(GP(dir), d, sizeof d); gw_to_utf8(GP(pre), p, sizeof p); } else { win_ansi_to_utf8(GP(dir), d, sizeof d); win_ansi_to_utf8(GP(pre), p, sizeof p); }
    p[3] = 0;
    size_t n = strlen(d); if (n && is_sep(d[n - 1])) d[--n] = 0;
    static uint32_t counter; uint32_t u = uniq & 0xffff;
    char name[1200];
    for (int tries = 0; tries < 65535; tries++) {
        uint32_t v = u ? u : ((uint32_t)(host_time_ns() / 1000) + __sync_add_and_fetch(&counter, 1)) & 0xffff;
        if (!v) v = 1;
        snprintf(name, sizeof name, "%s\\%s%X.tmp", d, p, v);
        if (u) { u = v; break; }
        char hp[1200]; win_host_path_a(name, hp, sizeof hp);
        if (exists(hp, 0)) continue;
        uint32_t h = file_open(name, 0x40000000u, 1, 0);
        if (h == INVALID) { if (g_last_error == 80) continue; return 0; }
        win_close_handle(h); u = v; break;
    }
    if (wide) utf8_to_gw(name, GP(out), 260); else win_utf8_to_ansi(name, GP(out), 260);
    return u;
}
S(GetTempFileNameA) { RET_STD(4, temp_file(ARG(0), ARG(1), ARG(2), ARG(3), 0)); }
S(GetTempFileNameW) { RET_STD(4, temp_file(ARG(0), ARG(1), ARG(2), ARG(3), 1)); }
/* SearchPath(path, file, ext, cch, buf, filepart*): the given path, else the current directory,
 * the exe's folder and its bin folder */
static uint32_t search_path(uint32_t path, uint32_t file, uint32_t ext, uint32_t cch, uint32_t buf, uint32_t part, int wide) {
    char f[1024], e[32] = "", p[1024] = "";
    if (wide) gw_to_utf8(GP(file), f, sizeof f); else win_ansi_to_utf8(GP(file), f, sizeof f);
    if (ext) { if (wide) gw_to_utf8(GP(ext), e, sizeof e); else win_ansi_to_utf8(GP(ext), e, sizeof e); }
    if (path) { if (wide) gw_to_utf8(GP(path), p, sizeof p); else win_ansi_to_utf8(GP(path), p, sizeof p); }
    char name[1100]; snprintf(name, sizeof name, "%s%s", f, strchr(f, '.') ? "" : e);
    char dirs[8][1024]; int nd = 0;
    if (p[0]) { for (char *tok = strtok(p, ";"); tok && nd < 8; tok = strtok(0, ";")) snprintf(dirs[nd++], 1024, "%s", tok); }
    else {
        pthread_mutex_lock(&cwd_mx); snprintf(dirs[nd++], 1024, "%s", cur_dir); pthread_mutex_unlock(&cwd_mx);
        snprintf(dirs[nd++], 1024, "%s", GAME_WIN_DIR); snprintf(dirs[nd++], 1024, "%s\\bin", GAME_WIN_DIR);
    }
    for (int i = 0; i < nd; i++) {
        char cand[2200], full[2200], hp[1200];
        if ((isalpha((unsigned char)name[0]) && name[1] == ':') || is_sep(name[0])) snprintf(cand, sizeof cand, "%s", name);
        else snprintf(cand, sizeof cand, "%s\\%s", dirs[i], name);
        full_path(cand, full, sizeof full);
        win_host_path_a(full, hp, sizeof hp);
        struct stat st;
        if (!stat(hp, &st) && !S_ISDIR(st.st_mode)) {
            uint32_t r = put_str(buf, cch, full, wide);
            if (r < cch && part) {
                char *b = strrchr(full, '\\'); uint32_t off = b ? (uint32_t)(b + 1 - full) : 0;
                M4(part) = buf + (wide ? 2 * off : off);
            }
            return r;
        }
    }
    g_last_error = 2;
    return 0;
}
S(SearchPathA) { RET_STD(6, search_path(ARG(0), ARG(1), ARG(2), ARG(3), ARG(4), ARG(5), 0)); }
S(SearchPathW) { RET_STD(6, search_path(ARG(0), ARG(1), ARG(2), ARG(3), ARG(4), ARG(5), 1)); }

/* ================= volumes ================= */
#define FREE_BYTES  (64ull << 30)
#define TOTAL_BYTES (256ull << 30)
/* (root, sectors per cluster, bytes per sector, free clusters, total clusters) */
static void disk_free(uint32_t spc, uint32_t bps, uint32_t fc, uint32_t tc) {
    if (spc) M4(spc) = 8; if (bps) M4(bps) = 512;
    if (fc) M4(fc) = (uint32_t)(FREE_BYTES / 4096); if (tc) M4(tc) = (uint32_t)(TOTAL_BYTES / 4096);
}
S(GetDiskFreeSpaceA) { disk_free(ARG(1), ARG(2), ARG(3), ARG(4)); RET_STD(5, 1); }
S(GetDiskFreeSpaceW) { disk_free(ARG(1), ARG(2), ARG(3), ARG(4)); RET_STD(5, 1); }
static void disk_free_ex(uint32_t a, uint32_t b, uint32_t d) { if (a) M8(a) = FREE_BYTES; if (b) M8(b) = TOTAL_BYTES; if (d) M8(d) = FREE_BYTES; }
S(GetDiskFreeSpaceExA) { disk_free_ex(ARG(1), ARG(2), ARG(3)); RET_STD(4, 1); }
S(GetDiskFreeSpaceExW) { disk_free_ex(ARG(1), ARG(2), ARG(3)); RET_STD(4, 1); }
/* DRIVE_NO_ROOT_DIR 1, DRIVE_FIXED 3: there is one drive, C: */
static uint32_t drive_type(const char *r) { return !r || !r[0] || toupper((unsigned char)r[0]) == 'C' || is_sep(r[0]) ? 3 : 1; }
S(GetDriveTypeA) { RET_STD(1, drive_type(ARG(0) ? (char *)GP(ARG(0)) : 0)); }
S(GetDriveTypeW) { char t[16] = ""; if (ARG(0)) gw_to_utf8(GP(ARG(0)), t, sizeof t); RET_STD(1, drive_type(ARG(0) ? t : 0)); }
S(GetLogicalDrives) { RET_STD(0, 1u << 2); }
S(GetLogicalDriveStringsA) { if (ARG(0) < 5) RET_STD(2, 5); memcpy(GP(ARG(1)), "C:\\\0", 5); RET_STD(2, 4); }
S(GetLogicalDriveStringsW) { if (ARG(0) < 5) RET_STD(2, 5); static const gwchar s[5] = { 'C', ':', '\\', 0, 0 }; memcpy(GP(ARG(1)), s, 10); RET_STD(2, 4); }
/* (root, name, name size, serial*, max component*, flags*, fs name, fs size) */
static uint32_t vol_info(uint32_t name, uint32_t nsz, uint32_t serial, uint32_t maxc, uint32_t flags, uint32_t fs, uint32_t fssz, int wide) {
    if (name && nsz) put_str(name, nsz, "Local Disk", wide);
    if (serial) M4(serial) = 0x4C344432u;
    if (maxc) M4(maxc) = 255;
    if (flags) M4(flags) = 0x3E700FF;
    if (fs && fssz) put_str(fs, fssz, "NTFS", wide);
    return 1;
}
S(GetVolumeInformationA) { RET_STD(8, vol_info(ARG(1), ARG(2), ARG(3), ARG(4), ARG(5), ARG(6), ARG(7), 0)); }
S(GetVolumeInformationW) { RET_STD(8, vol_info(ARG(1), ARG(2), ARG(3), ARG(4), ARG(5), ARG(6), ARG(7), 1)); }

/* ================= console ================= */
static uint32_t std_handle(int i) {
    pthread_mutex_lock(&std_mx);
    if (!std_h[i]) { WFile *f = i == 0 ? &con_in : i == 1 ? &con_out : &con_err; std_h[i] = handle_new(H_FILE, f); }
    uint32_t h = std_h[i];
    pthread_mutex_unlock(&std_mx);
    return h;
}
/* STD_INPUT_HANDLE -10, STD_OUTPUT_HANDLE -11, STD_ERROR_HANDLE -12 */
S(GetStdHandle) { uint32_t k = ARG(0); if (k < 0xfffffff4u || k > 0xfffffff6u) { g_last_error = 6; RET_STD(1, INVALID); } RET_STD(1, std_handle((int)(0xfffffff6u - k))); }
S(SetStdHandle) {
    uint32_t k = ARG(0); if (k < 0xfffffff4u || k > 0xfffffff6u) { g_last_error = 6; RET_STD(2, 0); }
    std_handle(0);
    pthread_mutex_lock(&std_mx); std_h[0xfffffff6u - k] = ARG(1); pthread_mutex_unlock(&std_mx);
    RET_STD(2, 1);
}
S(AllocConsole) { RET_STD(0, 1); }
S(FreeConsole) { RET_STD(0, 1); }
S(AttachConsole) { RET_STD(1, 1); }
S(GetConsoleWindow) { RET_STD(0, 0); }
S(GetConsoleCP) { RET_STD(0, 437); }
S(GetConsoleOutputCP) { RET_STD(0, 437); }
S(SetConsoleCP) { RET_STD(1, 1); }
S(SetConsoleOutputCP) { RET_STD(1, 1); }
static int is_console(uint32_t h) { WFile *f = wf(h); return f && (f->kind == F_CON_IN || f->kind == F_CON_OUT); }
S(GetConsoleMode) { if (!is_console(ARG(0))) { g_last_error = 6; RET_STD(2, 0); } M4(ARG(1)) = wf(ARG(0))->kind == F_CON_IN ? 0x1f7 : 3; RET_STD(2, 1); }
S(SetConsoleMode) { RET_STD(2, is_console(ARG(0))); }
S(WriteConsoleA) {
    WFile *f = wf(ARG(0)); if (!f) { g_last_error = 6; RET_STD(5, 0); }
    con_write(f->kind == F_CON_OUT ? f : &con_out, GP(ARG(1)), ARG(2));
    if (ARG(3)) M4(ARG(3)) = ARG(2);
    RET_STD(5, 1);
}
S(WriteConsoleW) {
    WFile *f = wf(ARG(0)); if (!f) { g_last_error = 6; RET_STD(5, 0); }
    uint32_t n = ARG(2); gwchar *w = malloc((n + 1) * 2); memcpy(w, GP(ARG(1)), n * 2); w[n] = 0;
    char *u = malloc(n * 4 + 4); gw_to_utf8(w, u, n * 4 + 4);
    con_write(f->kind == F_CON_OUT ? f : &con_out, u, (uint32_t)strlen(u));
    free(w); free(u);
    if (ARG(3)) M4(ARG(3)) = n;
    RET_STD(5, 1);
}
/* nobody types into the console: reads return nothing */
S(ReadConsoleA) { if (ARG(3)) M4(ARG(3)) = 0; RET_STD(5, 1); }
S(ReadConsoleW) { if (ARG(3)) M4(ARG(3)) = 0; RET_STD(5, 1); }
S(ReadConsoleInputA) { if (ARG(3)) M4(ARG(3)) = 0; RET_STD(4, 1); }
S(ReadConsoleInputW) { if (ARG(3)) M4(ARG(3)) = 0; RET_STD(4, 1); }
S(PeekConsoleInputA) { if (ARG(3)) M4(ARG(3)) = 0; RET_STD(4, 1); }
S(PeekConsoleInputW) { if (ARG(3)) M4(ARG(3)) = 0; RET_STD(4, 1); }
S(GetNumberOfConsoleInputEvents) { if (ARG(1)) M4(ARG(1)) = 0; RET_STD(2, 1); }
S(FlushConsoleInputBuffer) { RET_STD(1, 1); }
S(SetConsoleCtrlHandler) { RET_STD(2, 1); }
S(SetConsoleTitleA) { RET_STD(1, 1); }
S(SetConsoleTitleW) { RET_STD(1, 1); }
S(SetConsoleTextAttribute) { RET_STD(2, 1); }
/* CONSOLE_SCREEN_BUFFER_INFO: size, cursor, attributes, window rect, max size (22 bytes) */
S(GetConsoleScreenBufferInfo) {
    uint32_t o = ARG(1); memset(GP(o), 0, 22);
    M2(o) = 80; M2(o + 2) = 300; M2(o + 8) = 7; M2(o + 14) = 79; M2(o + 16) = 24; M2(o + 18) = 80; M2(o + 20) = 300;
    RET_STD(2, 1);
}

/* ================= pipes ================= */
S(CreatePipe) {
    Pipe *p = calloc(1, sizeof *p); pthread_mutex_init(&p->m, 0); pthread_cond_init(&p->cv, 0);
    p->readers = 1; p->writers = 1;
    WFile *r = wfile_new(F_PIPE_R), *w = wfile_new(F_PIPE_W); r->pipe = w->pipe = p;
    M4(ARG(0)) = handle_new(H_FILE, r); M4(ARG(1)) = handle_new(H_FILE, w);
    RET_STD(4, 1);
}
/* PeekNamedPipe(h, buf, size, read*, avail*, left*) */
S(PeekNamedPipe) {
    WFile *f = wf(ARG(0)); if (!f) { g_last_error = 6; RET_STD(6, 0); }
    uint32_t avail = 0, got = 0;
    if (f->pipe) {
        Pipe *p = f->pipe; pthread_mutex_lock(&p->m);
        avail = p->n;
        for (; got < avail && got < ARG(2) && ARG(1); got++) M1(ARG(1) + got) = p->buf[(p->head + got) % sizeof p->buf];
        int broken = !p->n && !p->writers;
        pthread_mutex_unlock(&p->m);
        if (broken) { g_last_error = 109; RET_STD(6, 0); }
    } else if (f->kind != F_CON_IN) { g_last_error = 1; RET_STD(6, 0); }
    if (ARG(3)) M4(ARG(3)) = got; if (ARG(4)) M4(ARG(4)) = avail; if (ARG(5)) M4(ARG(5)) = 0;
    RET_STD(6, 1);
}
/* named pipes: no other process to talk to */
S(CreateNamedPipeA) { g_last_error = 5; RET_STD(8, INVALID); }
S(CreateNamedPipeW) { g_last_error = 5; RET_STD(8, INVALID); }
S(ConnectNamedPipe) { g_last_error = 6; RET_STD(2, 0); }
S(DisconnectNamedPipe) { RET_STD(1, 1); }
S(WaitNamedPipeA) { g_last_error = 2; RET_STD(2, 0); }
S(WaitNamedPipeW) { g_last_error = 2; RET_STD(2, 0); }
S(SetNamedPipeHandleState) { RET_STD(4, 1); }

/* ================= file mappings =================
 * One block of VirtualAlloc memory per mapping; every view of it is the same memory (so views
 * share data like on Windows). File-backed: the file's bytes are read in; a writable mapping of a
 * file opened for writing is written back when its last view goes or the mapping closes. */
typedef struct Mapping {
    WinObjHdr hdr;
    uint32_t base, size;
    int writeback; char path[1200];
    char name[160];
    struct Mapping *next;
} Mapping;
static pthread_mutex_t map_mx = PTHREAD_MUTEX_INITIALIZER;
static Mapping *maps;
static void map_flush(Mapping *m) {
    if (!m->writeback || !win_write_allowed(m->path)) return;
    FILE *f = fopen(m->path, "r+b");
    if (f) { fwrite(GP(m->base), 1, m->size, f); fclose(f); }
}
static void map_release(void *p) {
    Mapping *m = p;
    pthread_mutex_lock(&map_mx);
    for (Mapping **pp = &maps; *pp; pp = &(*pp)->next) if (*pp == m) { *pp = m->next; break; }
    pthread_mutex_unlock(&map_mx);
    map_flush(m);
    uint32_t err; g_vfree(m->base, 0, 0x8000, &err);
    free(m);
}
/* CreateFileMapping(file, sa, protect, size hi, size lo, name) */
static uint32_t map_create(uint32_t file, uint32_t prot, uint64_t size, const char *name) {
    if (name && name[0]) {
        pthread_mutex_lock(&map_mx);
        for (Mapping *m = maps; m; m = m->next)
            if (!strcmp(m->name, name) && m->hdr.refs > 0) { win_obj_ref(m); pthread_mutex_unlock(&map_mx); g_last_error = 183; return handle_new(H_MAPPING, m); }
        pthread_mutex_unlock(&map_mx);
    }
    WFile *f = file != INVALID ? wf(file) : 0;
    if (file != INVALID && (!f || f->kind != F_DISK)) { g_last_error = 6; return 0; }
    if (f && !size) size = (uint64_t)fd_size(f);
    if (!size || size > 0x40000000ull) { g_last_error = f ? 1006 : 87; return 0; }
    uint32_t err, p = prot & 0xff;
    uint32_t base = g_valloc_ex(0, (uint32_t)size, 0x3000, p == 0x02 || p == 0x20 ? 2 : 4, &err);
    if (!base) { g_last_error = 8; return 0; }
    Mapping *m = calloc(1, sizeof *m); m->hdr.refs = 1; m->hdr.release = map_release; m->base = base; m->size = (uint32_t)size;
    if (name) snprintf(m->name, sizeof m->name, "%s", name);
    if (f) {
        pthread_mutex_lock(&f->m);
        int64_t at = lseek64_(f->fd, 0, SEEK_CUR); lseek64_(f->fd, 0, SEEK_SET);
        uint32_t tot = 0; long r;
        while (tot < m->size && (r = (long)read(f->fd, GP(base + tot), m->size - tot)) > 0) tot += (uint32_t)r;
        lseek64_(f->fd, at, SEEK_SET);
        pthread_mutex_unlock(&f->m);
        m->writeback = f->write && (p == 0x04 || p == 0x40);
        snprintf(m->path, sizeof m->path, "%s", f->path);
    }
    pthread_mutex_lock(&map_mx); m->next = maps; maps = m; pthread_mutex_unlock(&map_mx);
    g_last_error = 0;
    return handle_new(H_MAPPING, m);
}
S(CreateFileMappingA) { char n[160] = ""; if (ARG(5)) win_ansi_to_utf8(GP(ARG(5)), n, sizeof n); RET_STD(6, map_create(ARG(0), ARG(2), ARG(4) | (uint64_t)ARG(3) << 32, n)); }
S(CreateFileMappingW) { char n[160] = ""; if (ARG(5)) gw_to_utf8(GP(ARG(5)), n, sizeof n); RET_STD(6, map_create(ARG(0), ARG(2), ARG(4) | (uint64_t)ARG(3) << 32, n)); }
static uint32_t map_open(const char *name) {
    pthread_mutex_lock(&map_mx);
    for (Mapping *m = maps; m; m = m->next)
        if (name[0] && !strcmp(m->name, name) && m->hdr.refs > 0) { win_obj_ref(m); pthread_mutex_unlock(&map_mx); return handle_new(H_MAPPING, m); }
    pthread_mutex_unlock(&map_mx);
    g_last_error = 2; return 0;
}
S(OpenFileMappingA) { char n[160]; win_ansi_to_utf8(GP(ARG(2)), n, sizeof n); RET_STD(3, map_open(n)); }
S(OpenFileMappingW) { char n[160]; gw_to_utf8(GP(ARG(2)), n, sizeof n); RET_STD(3, map_open(n)); }
/* MapViewOfFile(mapping, access, offset hi, offset lo, bytes) */
static uint32_t map_view(uint32_t h, uint64_t off, uint32_t n) {
    Handle *x = handle_get(h, H_MAPPING); if (!x) { g_last_error = 6; return 0; }
    Mapping *m = x->p;
    if (off & 0xffff || off >= m->size || (n && off + n > m->size)) { g_last_error = 87; return 0; }
    win_obj_ref(m);                                   /* each view keeps the mapping */
    return m->base + (uint32_t)off;
}
S(MapViewOfFile) { RET_STD(5, map_view(ARG(0), ARG(3) | (uint64_t)ARG(2) << 32, ARG(4))); }
S(MapViewOfFileEx) { RET_STD(6, map_view(ARG(0), ARG(3) | (uint64_t)ARG(2) << 32, ARG(4))); }
static Mapping *map_at(uint32_t a) {
    pthread_mutex_lock(&map_mx);
    Mapping *r = 0;
    for (Mapping *m = maps; m; m = m->next) if (a >= m->base && a < m->base + m->size) { r = m; break; }
    pthread_mutex_unlock(&map_mx);
    return r;
}
S(UnmapViewOfFile) { Mapping *m = map_at(ARG(0)); if (!m) { g_last_error = 487; RET_STD(1, 0); } map_flush(m); win_obj_unref(m); RET_STD(1, 1); }
S(FlushViewOfFile) { Mapping *m = map_at(ARG(0)); if (m) map_flush(m); RET_STD(2, 1); }
/* K32GetMappedFileName(process, address, buf, size): images and file mappings, as NT device paths */
static uint32_t mapped_name(uint32_t a, uint32_t buf, uint32_t size, int wide) {
    char g[1200], o[1300];
    uint32_t mod = mod_from_address(a);
    Mapping *m;
    if (mod) { if (mod_file_name(mod, g, sizeof g) <= 0) { g_last_error = 87; return 0; } }
    else if ((m = map_at(a)) && m->path[0]) win_guest_path(m->path, g, sizeof g);
    else { g_last_error = 1168; return 0; }
    snprintf(o, sizeof o, "\\Device\\HarddiskVolume3%s", isalpha((unsigned char)g[0]) && g[1] == ':' ? g + 2 : g);
    uint32_t n = (uint32_t)strlen(o);
    if (!size) return 0;
    if (n >= size) { o[size - 1] = 0; n = size - 1; }
    if (wide) utf8_to_gw(o, GP(buf), size); else memcpy(GP(buf), o, n + 1);
    return n;
}
S(K32GetMappedFileNameA) { RET_STD(4, mapped_name(ARG(1), ARG(2), ARG(3), 0)); }
S(K32GetMappedFileNameW) { RET_STD(4, mapped_name(ARG(1), ARG(2), ARG(3), 1)); }

const ShimEnt shims_win_file[] = {
    E(CreateFileA), E(CreateFileW), E(CreateFile2), E(OpenFile), E(ReadFile), E(WriteFile), E(GetOverlappedResult),
    E(GetOverlappedResultEx), E(CancelIo), E(CancelIoEx), E(GetFileSize), E(GetFileSizeEx), E(SetFilePointer),
    E(SetFilePointerEx), E(SetEndOfFile), E(FlushFileBuffers), E(GetFileType), E(GetFileInformationByHandle),
    E(GetFileInformationByHandleEx), E(SetFileInformationByHandle), E(GetFinalPathNameByHandleW),
    E(GetFinalPathNameByHandleA), E(SetFileTime), E(GetFileTime), E(LockFile), E(UnlockFile), E(LockFileEx),
    E(UnlockFileEx), E(DeviceIoControl),
    E(GetFileAttributesA), E(GetFileAttributesW), E(GetFileAttributesExA), E(GetFileAttributesExW),
    E(SetFileAttributesA), E(SetFileAttributesW), E(DeleteFileA), E(DeleteFileW), E(CreateDirectoryA),
    E(CreateDirectoryW), E(CreateDirectoryExW), E(RemoveDirectoryA), E(RemoveDirectoryW), E(MoveFileA), E(MoveFileW),
    E(MoveFileExA), E(MoveFileExW), E(CopyFileA), E(CopyFileW), E(CopyFileExA), E(CopyFileExW), E(CopyFile2),
    E(ReplaceFileW), E(ReplaceFileA), E(CreateHardLinkA), E(CreateHardLinkW), E(CreateSymbolicLinkA), E(CreateSymbolicLinkW),
    E(FindFirstFileA), E(FindFirstFileW), E(FindFirstFileExA), E(FindFirstFileExW), E(FindNextFileA), E(FindNextFileW),
    E(FindClose), E(FindFirstChangeNotificationA), E(FindFirstChangeNotificationW), E(FindNextChangeNotification),
    E(FindCloseChangeNotification),
    E(GetFullPathNameA), E(GetFullPathNameW), E(GetLongPathNameA), E(GetLongPathNameW), E(GetShortPathNameA),
    E(GetShortPathNameW), E(GetCurrentDirectoryA), E(GetCurrentDirectoryW), E(SetCurrentDirectoryA),
    E(SetCurrentDirectoryW), E(GetTempPathA), E(GetTempPathW), E(GetTempFileNameA), E(GetTempFileNameW),
    E(SearchPathA), E(SearchPathW),
    E(GetDiskFreeSpaceA), E(GetDiskFreeSpaceW), E(GetDiskFreeSpaceExA), E(GetDiskFreeSpaceExW), E(GetDriveTypeA),
    E(GetDriveTypeW), E(GetLogicalDrives), E(GetLogicalDriveStringsA), E(GetLogicalDriveStringsW),
    E(GetVolumeInformationA), E(GetVolumeInformationW),
    E(GetStdHandle), E(SetStdHandle), E(AllocConsole), E(FreeConsole), E(AttachConsole), E(GetConsoleWindow),
    E(GetConsoleCP), E(GetConsoleOutputCP), E(SetConsoleCP), E(SetConsoleOutputCP), E(GetConsoleMode), E(SetConsoleMode),
    E(WriteConsoleA), E(WriteConsoleW), E(ReadConsoleA), E(ReadConsoleW), E(ReadConsoleInputA), E(ReadConsoleInputW),
    E(PeekConsoleInputA), E(PeekConsoleInputW), E(GetNumberOfConsoleInputEvents), E(FlushConsoleInputBuffer),
    E(SetConsoleCtrlHandler), E(SetConsoleTitleA), E(SetConsoleTitleW), E(SetConsoleTextAttribute),
    E(GetConsoleScreenBufferInfo),
    E(CreatePipe), E(PeekNamedPipe), E(CreateNamedPipeA), E(CreateNamedPipeW), E(ConnectNamedPipe),
    E(DisconnectNamedPipe), E(WaitNamedPipeA), E(WaitNamedPipeW), E(SetNamedPipeHandleState),
    E(CreateFileMappingA), E(CreateFileMappingW), E(OpenFileMappingA), E(OpenFileMappingW), E(MapViewOfFile),
    E(MapViewOfFileEx), E(UnmapViewOfFile), E(FlushViewOfFile), E(K32GetMappedFileNameA), E(K32GetMappedFileNameW),
    { 0, 0, 0 }
};
