/* Run-time module system for the Source engine (it loads its DLLs itself: the exe loads
 * launcher.dll, which loads engine.dll, which loads the rest, each through LoadLibrary +
 * GetProcAddress("CreateInterface")). Every translated DLL has a fixed guest slot
 * (dll-bases.txt -> modules_gen.h); LoadLibrary maps the user's file there on first use,
 * applies its relocations, binds its imports (loading the DLLs it imports first), registers its
 * translated functions and runs its DllMain, in the same order as the Windows loader.
 *
 * DLLs that are not translated but answered by the host (steam_api, openvr_api, vulkan-1, ...)
 * are "host modules": a fake handle, and GetProcAddress gives import stubs that run shims.
 * Everything else fails to load (ERROR_MOD_NOT_FOUND), like a missing DLL on Windows.
 *
 * The mod's d3d9.dll is read from the port's own mod folder (g_mod_dir, the APK's assets on the
 * Quest), never from the game folder: the user's folder may hold an older copy of the mod. */
#include "host.h"
#include <stdlib.h>
#include <ctype.h>

typedef struct {
    const char *name;          /* lower-case file name without .dll */
    const char *rel;           /* path relative to the game folder, "MOD:" = mod folder */
    uint32_t base;
    const FnEnt *table; const unsigned *count;
    Image img;
    int state;                 /* 0 not loaded, 1 loading (imports bound), 2 started */
    unsigned refs;
} Module;
#include "modules_gen.h"       /* static Module g_modules[] = {...}; NMOD */

char g_mod_dir[1024];
/* recursive: a DllMain/TLS callback may call LoadLibrary while its own module is being loaded */
static pthread_mutex_t mod_lock;
static pthread_once_t mod_lock_once = PTHREAD_ONCE_INIT;
static void mod_lock_init(void) { pthread_mutexattr_t a; pthread_mutexattr_init(&a); pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE); pthread_mutex_init(&mod_lock, &a); }

static const char *const host_modules[] = {
    "steam_api", "openvr_api", "vulkan-1", "kernel32", "user32", "gdi32", "advapi32", "shell32",
    "ole32", "oleaut32", "winmm", "ws2_32", "wsock32", "imm32", "setupapi", "bcrypt", "winhttp",
    "wininet", "rpcrt4", "iphlpapi", "shlwapi", "msvcp140", "vcruntime140", "ucrtbase", "ntdll",
    "dinput8", "xinput1_3", "xinput1_4", "dsound", "dwmapi", 0 };
#define G_HOSTMOD 0xF8000000u   /* host module handles: G_HOSTMOD + 0x10000 * index (never mapped) */

/* "C:\x\bin\Engine.DLL" -> "engine" */
static void mod_key(const char *path, char *out, size_t cap) {
    const char *b = path;
    for (const char *p = path; *p; p++) if (*p == '/' || *p == '\\') b = p + 1;
    size_t i = 0;
    for (; b[i] && i < cap - 1; i++) out[i] = (char)tolower((unsigned char)b[i]);
    out[i] = 0;
    size_t n = strlen(out);
    if (n > 4 && (!strcmp(out + n - 4, ".dll") || !strcmp(out + n - 4, ".exe") || !strcmp(out + n - 4, ".asi"))) out[n - 4] = 0;   /* .asi: Miles codec (mssmp3) */
    if (!strncmp(out, "api-ms-win-crt-", 15)) snprintf(out, cap, "ucrtbase");
    /* other API sets resolve to kernel32 (as loader.c find_shim binds them); the mod's ucrtbase
     * LoadLibrary's api-ms-win-core-synch/fibers/localization... by name at start-up */
    if (!strncmp(out, "api-ms-win-core-", 16)) snprintf(out, cap, "kernel32");
}

static Module *find_module(const char *path) {
    char k[64]; mod_key(path, k, sizeof k);
    for (unsigned i = 0; i < NMOD; i++) if (!strcmp(g_modules[i].name, k)) return &g_modules[i];
    return 0;
}
static Module *module_at(uint32_t h) {
    for (unsigned i = 0; i < NMOD; i++)
        if (g_modules[i].state && h >= g_modules[i].img.base && h < g_modules[i].img.base + g_modules[i].img.size) return &g_modules[i];
    return 0;
}
/* profiler (main.c t1prof): name and base of the module that holds a guest address */
const char *mod_name_at(uint32_t a, uint32_t *base) { Module *m = module_at(a); if (!m) return 0; if (base) *base = m->img.base; return m->name; }
static int host_module_index(const char *path) {
    char k[64]; mod_key(path, k, sizeof k);
    for (int i = 0; host_modules[i]; i++) if (!strcmp(host_modules[i], k)) return i;
    return -1;
}

static uint32_t export_of(Module *m, const char *name, uint32_t ord) {
    uint32_t base = m->img.base, ed = base + m->img.export_rva;
    if (!m->img.export_rva) return 0;
    uint32_t nfn = M4(ed + 20), nnames = M4(ed + 24), fns = base + M4(ed + 28), names = base + M4(ed + 32), ords = base + M4(ed + 36);
    uint32_t idx = 0xffffffffu;
    if (name) {
        for (uint32_t i = 0; i < nnames; i++) if (!strcmp(GP(base + M4(names + 4 * i)), name)) { idx = M2(ords + 2 * i); break; }
    } else idx = ord - M4(ed + 16);
    if (idx >= nfn) return 0;
    uint32_t rva = M4(fns + 4 * idx);
    if (!rva) return 0;
    if (rva >= m->img.export_rva && rva < m->img.export_rva + m->img.export_size) {
        /* forwarder "DLL.Function" */
        const char *fw = GP(base + rva); const char *dot = strchr(fw, '.');
        char dll[64]; snprintf(dll, sizeof dll, "%.*s", dot ? (int)(dot - fw) : 0, fw);
        Module *t = find_module(dll);
        if (t && dot) return export_of(t, dot + 1, 0);
        return dot ? import_stub_for(dll, dot + 1) : 0;
    }
    return base + rva;
}

static int module_load(Cpu *c, Module *m);

/* fills an image's import table: translated DLLs give their real exports (loaded first),
 * everything else a host stub (a missing shim stops the run when it is first called) */
static unsigned bind_image(Cpu *c, Image *img, const char *who) {
    unsigned missing = 0, to_code = 0;
    for (uint32_t d = img->base + img->import_rva; img->import_rva && M4(d + 12); d += 20) {
        const char *dll = GP(img->base + M4(d + 12));
        Module *m = find_module(dll);
        if (m && !module_load(c, m)) host_fatal("%s needs %s, which could not be loaded", who, dll);
        uint32_t ilt = M4(d) ? M4(d) : M4(d + 16), iat = M4(d + 16);
        for (unsigned i = 0;; i++) {
            uint32_t e = M4(img->base + ilt + 4 * i);
            if (!e) break;
            char ordname[24]; const char *name;
            if (e & 0x80000000u) { snprintf(ordname, sizeof ordname, "ordinal_%u", e & 0xffff); name = ordname; }
            else name = GP(img->base + e + 2);
            /* exports of a translated DLL that the host runs instead (coro.c: vstdlib coroutines,
             * which switch stacks with longjmp) */
            if (m && !(e & 0x80000000u) && !strcasecmp(m->name, "vstdlib") && !strncmp(name, "Coroutine_", 10)) {
                uint32_t stub = import_stub_for(dll, name);
                if (import_has_shim(stub)) { M4(img->base + iat + 4 * i) = stub; continue; }
            }
            if (m) {
                uint32_t a = export_of(m, (e & 0x80000000u) ? 0 : name, e & 0xffff);
                if (!a) host_fatal("%s imports %s!%s, which it does not export", who, dll, name);
                M4(img->base + iat + 4 * i) = a; to_code++;
                continue;
            }
            uint32_t dv = crt_data_import_dll(dll, name);   /* imported variables (CRT) */
            if (dv) { M4(img->base + iat + 4 * i) = dv; continue; }
            uint32_t stub = import_stub_for(dll, name);
            M4(img->base + iat + 4 * i) = stub;
            if (!import_has_shim(stub)) missing++;
        }
    }
    host_log("%s: %u imports to translated code, %u without a shim yet", who, to_code, missing);
    return missing;
}

static int module_path(const Module *m, char *path, size_t cap) {
    if (!strncmp(m->rel, "MOD:", 4)) return snprintf(path, cap, "%s/%s", g_mod_dir, m->rel + 4) < (int)cap;
    if (!strncmp(m->rel, "SYS:", 4)) return snprintf(path, cap, "%s/sys/%s", g_mod_dir, m->rel + 4) < (int)cap;
    return snprintf(path, cap, "%s/%s", g_game_dir, m->rel) < (int)cap;
}

/* Port tuning of the mod's own constants, written into the loaded image before DllMain. Each
 * address is also in patched\<module>.txt, so the translated code reads the value from memory.
 * The original bytes must match or nothing is written.
 *  - d3d9 0x202dad07: CMP ESI,500 in the wait for client.dll's g_pClientMode (500 x Sleep(10)).
 *    Translated client init takes longer than 5 s on PC ("Timed out waiting for g_pClientMode;
 *    CreateMove hook not installed", then 40 "Failed to enable hook"), so wait up to 10 min. */
typedef struct { const char *mod; uint32_t addr, was, now; } PortPatch;
static const PortPatch port_patches[] = {
    { "d3d9", 0x202dad07u, 500u, 60000u },
    { 0, 0, 0, 0 }
};
static void apply_port_patches(const Module *m) {
    for (const PortPatch *p = port_patches; p->mod; p++) {
        if (strcmp(p->mod, m->name)) continue;
        if (M4(p->addr) != p->was) { host_log("port patch %s %08x: found %08x, not %08x; left alone", p->mod, p->addr, M4(p->addr), p->was); continue; }
        M4(p->addr) = p->now;
        host_log("port patch %s %08x: %u -> %u", p->mod, p->addr, p->was, p->now);
    }
}

/* load + bind + DllMain; returns 1 when the module is (or already was) loaded */
static int module_load(Cpu *c, Module *m) {
    if (m->state) { m->refs++; return 1; }
    char path[1200];
    if (!module_path(m, path, sizeof path)) return 0;
    for (char *p = path; *p; p++) if (*p == '\\') *p = '/';
    if (m->base == G_IMAGE) return 0;                      /* the exe is never LoadLibrary'd */
    if (!load_image_at(path, &m->img, m->base)) { host_log("cannot load %s", path); return 0; }
    if (!m->table || !*m->count) host_fatal("%s has no translated code in this build", m->name);
    rt_add_table(m->table, *m->count);
    m->state = 1; m->refs = 1;
    bind_image(c, &m->img, m->name);
    apply_port_patches(m);
    { void hooks_snapshot(uint32_t lo, uint32_t hi); hooks_snapshot(m->img.base, m->img.base + m->img.size); }
    if (m->img.entry != m->img.base) {
        uint32_t args[3] = { m->img.base, 1, 0 };          /* DllMain(h, DLL_PROCESS_ATTACH, 0) */
        cpu_call(c, m->img.entry, 3, args);
        host_log("%s started at %08x (DllMain returned %u)", m->name, m->img.base, R4(0));
        if (!R4(0)) { m->state = 0; return 0; }
    }
    m->state = 2;
    return 1;
}

/* --check-imports: map and bind every module (no DllMain, no code needed) and print every
 * imported function that has no shim yet, by DLL: the to-do list for the Windows layer. */
void modules_check_imports(Cpu *c) {
    for (unsigned i = 0; i < NMOD; i++) {
        Module *m = &g_modules[i];
        if (m->base == G_IMAGE || m->state) continue;
        char path[1200];
        if (!module_path(m, path, sizeof path) || !load_image_at(path, &m->img, m->base)) { host_log("cannot load %s", path); continue; }
        m->state = 1;
    }
    for (unsigned i = 0; i < NMOD; i++) if (g_modules[i].state == 1) bind_image(c, &g_modules[i].img, g_modules[i].name);
    unsigned missing = 0;
    for (unsigned i = 0; i < g_nimports; i++)
        if (!g_imports[i].fn) { printf("missing %s!%s\n", g_imports[i].dll, g_imports[i].name); missing++; }
    printf("%u of %u imported functions have no shim\n", missing, g_nimports);
}

/* the exe: its imports, then nothing else (it LoadLibrary's launcher.dll itself) */
void modules_bind_exe(Cpu *c) {
    for (unsigned i = 0; i < NMOD; i++)
        if (g_modules[i].base == G_IMAGE) {
            g_modules[i].img = g_exe; g_modules[i].state = 2; g_modules[i].refs = 1;
            if (g_modules[i].table) rt_add_table(g_modules[i].table, *g_modules[i].count);
        }
    bind_image(c, &g_exe, "left4dead2.exe");
}

/* ---- the KERNEL32 side (called from shims_kernel.c) ---- */
uint32_t mod_load_library(Cpu *c, const char *path) {
    pthread_once(&mod_lock_once, mod_lock_init);
    pthread_mutex_lock(&mod_lock);
    uint32_t h = 0;
    Module *m = find_module(path);
    if (m) h = module_load(c, m) ? m->img.base : 0;
    else { int k = host_module_index(path); if (k >= 0) h = G_HOSTMOD + 0x10000u * (uint32_t)k; }
    pthread_mutex_unlock(&mod_lock);
    host_log("LoadLibrary(%s) -> %08x", path, h);
    return h;
}
uint32_t mod_get_handle(const char *path) {
    if (!path) return G_IMAGE;
    Module *m = find_module(path);
    if (m) return m->state ? m->img.base : 0;
    int k = host_module_index(path);
    return k >= 0 ? G_HOSTMOD + 0x10000u * (uint32_t)k : 0;
}
uint32_t mod_get_proc(uint32_t h, const char *name, uint32_t ord) {
    if (h >= G_HOSTMOD) {
        uint32_t k = (h - G_HOSTMOD) / 0x10000u;
        char on[24]; if (!name) { snprintf(on, sizeof on, "ordinal_%u", ord); name = on; }
        return import_stub_for(host_modules[k], name);
    }
    Module *m = h == G_IMAGE ? 0 : module_at(h);
    if (!m && h == G_IMAGE) for (unsigned i = 0; i < NMOD; i++) if (g_modules[i].base == G_IMAGE) m = &g_modules[i];
    return m ? export_of(m, name, ord) : 0;
}
/* the module containing a guest address (GetModuleHandleEx FROM_ADDRESS, GetModuleFileName) */
uint32_t mod_from_address(uint32_t a) { Module *m = module_at(a); return m ? m->img.base : 0; }
/* the Windows path the game sees for a module handle (0 = the exe) */
int mod_file_name(uint32_t h, char *out, size_t cap) {
    if (!h || h == G_IMAGE) return snprintf(out, cap, "%s\\left4dead2.exe", GAME_WIN_DIR);
    if (h >= G_HOSTMOD) return snprintf(out, cap, "C:\\Windows\\System32\\%s.dll", host_modules[(h - G_HOSTMOD) / 0x10000u]);
    Module *m = module_at(h);
    if (!m) return 0;
    if (!strncmp(m->rel, "MOD:", 4)) return snprintf(out, cap, "%s\\%s", GAME_WIN_DIR, m->rel + 4);
    if (!strncmp(m->rel, "SYS:", 4)) return snprintf(out, cap, "C:\\Windows\\SysWOW64\\%s", m->rel + 4);
    int n = snprintf(out, cap, "%s\\%s", GAME_WIN_DIR, m->rel);
    for (char *p = out; *p; p++) if (*p == '/') *p = '\\';
    return n;
}
int mod_free_library(uint32_t h) { Module *m = module_at(h); if (m && m->refs > 1) m->refs--; return 1; }
