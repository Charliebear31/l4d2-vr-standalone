/* PE loading into guest memory and import stubs (from fgm/host/loader.c). Which DLLs get
 * loaded, and when, is modules.c. Code bytes are loaded too (the game and the mod read and
 * sig-scan them) but never executed: execution is the translated C. */
#include "host.h"
#include <stdlib.h>
#include <ctype.h>

Image g_exe;
char g_game_dir[1024];
Import *g_imports;
unsigned g_nimports;
static pthread_mutex_t imp_lock = PTHREAD_MUTEX_INITIALIZER;

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t rd32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

/* load at `base` (0 = the file's preferred base), applying relocations when it moves */
int load_image_at(const char *path, Image *img, uint32_t base) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc((size_t)n);
    if (fread(b, 1, (size_t)n, f) != (size_t)n) { fclose(f); free(b); return 0; }
    fclose(f);
    if (n < 0x400 || b[0] != 'M' || b[1] != 'Z') { free(b); return 0; }
    const uint8_t *nt = b + rd32(b + 0x3c);
    if (rd32(nt) != 0x4550 || rd16(nt + 4) != 0x14c) { free(b); return 0; }       /* PE, i386 */
    unsigned nsec = rd16(nt + 6), optsz = rd16(nt + 20);
    const uint8_t *opt = nt + 24;
    uint32_t pref = rd32(opt + 28);
    img->base = base ? base : pref;
    img->size = rd32(opt + 56);
    img->entry = img->base + rd32(opt + 16);
    img->export_rva = rd32(opt + 96);         img->export_size = rd32(opt + 96 + 4);
    img->import_rva = rd32(opt + 96 + 8 * 1); img->import_size = rd32(opt + 96 + 8 * 1 + 4);
    img->rsrc_rva = rd32(opt + 96 + 8 * 2);   img->rsrc_size = rd32(opt + 96 + 8 * 2 + 4);
    img->tls_rva = rd32(opt + 96 + 8 * 9);
    uint32_t reloc_rva = rd32(opt + 96 + 8 * 5), reloc_size = rd32(opt + 96 + 8 * 5 + 4);
    mem_commit(img->base, img->size);
    memcpy(GP(img->base), b, rd32(opt + 60));                                    /* headers */
    const uint8_t *s = opt + optsz;
    for (unsigned i = 0; i < nsec; i++, s += 40) {
        uint32_t vsize = rd32(s + 8), va = rd32(s + 12), rsize = rd32(s + 16), raw = rd32(s + 20);
        uint32_t cp = rsize < vsize ? rsize : vsize;
        if (raw + cp > (uint32_t)n) { free(b); return 0; }
        memcpy(GP(img->base + va), b + raw, cp);
        if (rd32(s + 36) & 0x20000000u) { img->code_lo = img->base + va; img->code_hi = img->base + va + vsize; }  /* executable */
    }
    free(b);
    if (img->base != pref) {
        if (!reloc_rva) host_fatal("%s cannot move from %08x: no relocations", path, pref);
        uint32_t delta = img->base - pref, p = img->base + reloc_rva, end = p + reloc_size, fixed = 0;
        while (p < end) {
            uint32_t page = M4(p), size = M4(p + 4);
            if (!size) break;
            for (uint32_t k = 0; k < (size - 8) / 2; k++) {
                uint16_t e = M2(p + 8 + 2 * k);
                if (e >> 12 == 3) { M4(img->base + page + (e & 0xfff)) += delta; fixed++; }
                else if (e >> 12 != 0) host_fatal("%s: relocation type %u", path, e >> 12);
            }
            p += size;
        }
        host_log("%s loaded at %08x (relocated %u sites)", path, img->base, fixed);
        { extern volatile uint32_t g_engine_loaded; if (strstr(path, "bin/engine.dll")) g_engine_loaded = 1; }
    }
    return 1;
}
int load_image(const char *path, Image *img) { return load_image_at(path, img, 0); }

static void dll_upper(const char *dll, char *d, size_t cap) {
    size_t i;
    for (i = 0; dll[i] && dll[i] != '.' && i < cap - 1; i++) d[i] = (char)toupper((unsigned char)dll[i]);
    d[i] = 0;
}

/* shim lookup by DLL + name. API sets: api-ms-win-core-* (ucrtbase's imports) are KERNEL32
 * functions; api-ms-win-crt-* never get here (modules.c maps them to the translated ucrtbase). */
static Shim find_shim(const char *dll, const char *name) {
    char d[48]; dll_upper(dll, d, sizeof d);
    if (!strncmp(d, "API-MS-WIN-CORE-", 16)) snprintf(d, sizeof d, "KERNEL32");
    const char *alias = !strcmp(d, "WSOCK32") ? "WS2_32" : 0;
    /* WSOCK32 and WS2_32 number three functions differently: WSOCK32 10 inet_addr, 11 inet_ntoa,
     * 12 ioctlsocket; WS2_32 10 ioctlsocket, 11 inet_addr, 12 inet_ntoa. Run 20: the engine's
     * ioctlsocket(s, FIONBIO, &v) ran inet_ntoa (1 arg popped, not 3) and lost EBX. */
    if (alias) {
        if (!strcmp(name, "ordinal_10")) name = "ordinal_11";
        else if (!strcmp(name, "ordinal_11")) name = "ordinal_12";
        else if (!strcmp(name, "ordinal_12")) name = "ordinal_10";
    }
    for (int pass = 0; pass < 2; pass++) {
        const char *want = pass ? alias : d;
        if (!want) break;
        for (const ShimEnt *const *t = g_shim_tables; *t; t++)
            for (const ShimEnt *e = *t; e->dll; e++)
                if (!strcmp(e->name, name) && !strcmp(e->dll, want)) return e->fn;
    }
    return 0;
}

/* Every imported function that is not translated code gets a fake address G_IMPORT + 16*index;
 * call_ind() hands calls there to the import hook (main.c), which runs the shim. */
static uint32_t add_import(const char *dll, const char *name, uint32_t ordinal, Shim fn, int force) {
    pthread_mutex_lock(&imp_lock);
    static unsigned cap;
    if (!force)
        for (unsigned i = 0; i < g_nimports; i++)
            if (!strcmp(g_imports[i].name, name) && !strcasecmp(g_imports[i].dll, dll)) { pthread_mutex_unlock(&imp_lock); return G_IMPORT + 16 * i; }
    if (g_nimports == cap) {
        /* never moved while other threads read it: grown only here, under the lock, and
         * readers index it by stub number. Reserve generously once. */
        if (cap) host_fatal("more than %u imports/COM methods", cap);
        cap = 65536; g_imports = calloc(cap, sizeof *g_imports);
    }
    Import *im = &g_imports[g_nimports];
    snprintf(im->dll, sizeof im->dll, "%s", dll);
    snprintf(im->name, sizeof im->name, "%s", name);
    im->ordinal = ordinal;
    im->fn = fn ? fn : find_shim(dll, name);
    uint32_t a = G_IMPORT + 16 * g_nimports++;
    pthread_mutex_unlock(&imp_lock);
    return a;
}

uint32_t import_stub_for(const char *dll, const char *name) { return add_import(dll, name, 0, 0, 0); }
int import_has_shim(uint32_t stub) { return g_imports[(stub - G_IMPORT) / 16].fn != 0; }
/* a guest-callable address for a host function: COM methods, OpenVR/Steam interface slots */
uint32_t stub_new(const char *iface, const char *method, Shim fn) { return add_import(iface, method, 0, fn, 1); }
