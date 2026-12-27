/* GDI32.dll (stdcall): device contexts, bitmaps (DIB sections live in guest memory), brushes,
 * pens, regions and TrueType text. vgui2/vguimatsurface draw their font glyphs with GDI
 * (CreateFont, GetGlyphOutline, ExtTextOut into a DIB section) and Bink can blit with it, so the
 * drawing really happens: glyphs come from stb_truetype with the game's own fonts
 * (platform\vgui\fonts), fonts added with AddFontMemResourceEx, and on PC the Windows fonts.
 * Window DCs (GetDC of the game window) have no pixels: drawing into them does nothing. */
#include "shims_win_common.h"
#include <math.h>
#include <ctype.h>
#include <strings.h>
#include <sys/stat.h>
#include <dirent.h>

#define STBTT_STATIC
#define STB_TRUETYPE_IMPLEMENTATION
#include "../../bb/tools/third_party/stb_truetype.h"

#define S(name) static void shim_GDI32_##name(Cpu *c)
#define E(name) { "GDI32", #name, shim_GDI32_##name }
#define GDI_ERROR 0xffffffffu

extern uint32_t g_screen_w, g_screen_h;

/* ================= objects ================= */
enum { G_NONE, G_DC, G_BITMAP, G_FONT, G_BRUSH, G_PEN, G_RGN, G_PAL };
typedef struct Font Font;
typedef struct {
    uint32_t w, h, bpp, stride, bits;     /* bits: guest address of row 0 as stored */
    int top_down, owned, dib;
    uint32_t pal[256];
    uint32_t bmi_hdr[10];                 /* BITMAPINFOHEADER as given (DIB sections) */
    uint32_t masks[3];
    int selected;                         /* selected into a DC */
} Bmp;
typedef struct {
    uint32_t bitmap, font, brush, pen, rgn, pal;
    uint32_t text_color, bk_color, dc_brush, dc_pen;
    int bk_mode, align, map_mode, stretch_mode, rop2;
    int32_t cx, cy, vx, vy;
    uint32_t hwnd;
    int memory;
} Dc;
typedef struct { uint32_t style, color, hatch; } Brush;
typedef struct { uint32_t style, width, color; } Pen;
typedef struct { int32_t l, t, r, b; } Rgn;
typedef struct GObj {
    int type, stock, deleted;
    union { Dc dc; Bmp bmp; Brush brush; Pen pen; Rgn rgn; } u;
    Font *font;
    uint8_t logfont[92];                  /* LOGFONTW-sized copy (A form stored in the first 60 bytes when ansi) */
} GObj;
#define GMAX 16384
#define GBASE 0x04010000u
static GObj *gobjs[GMAX];
static pthread_mutex_t gdi_mx = PTHREAD_MUTEX_INITIALIZER;
static int ghint = 1;
static uint32_t gnew(int type, GObj **out) {
    pthread_mutex_lock(&gdi_mx);
    for (int k = 1; k < GMAX; k++) {
        int i = ghint + k - 1; if (i >= GMAX) i -= GMAX - 1;
        if (!gobjs[i]) {
            GObj *o = calloc(1, sizeof *o); o->type = type; gobjs[i] = o; ghint = i + 1 < GMAX ? i + 1 : 1;
            pthread_mutex_unlock(&gdi_mx);
            *out = o;
            return GBASE + 4u * (uint32_t)i;
        }
    }
    pthread_mutex_unlock(&gdi_mx);
    host_fatal("out of GDI handles");
    return 0;
}
static GObj *gget(uint32_t h, int type) {
    if (h < GBASE || (h - GBASE) % 4) return 0;
    uint32_t i = (h - GBASE) / 4;
    if (i >= GMAX) return 0;
    GObj *o = gobjs[i];
    if (!o || (type && o->type != type)) return 0;
    return o;
}
static void gfree(uint32_t h) {
    uint32_t i = (h - GBASE) / 4;
    pthread_mutex_lock(&gdi_mx);
    free(gobjs[i]); gobjs[i] = 0;
    pthread_mutex_unlock(&gdi_mx);
}

/* ================= fonts ================= */
struct Font {
    stbtt_fontinfo info;
    uint8_t *data;                       /* the whole file (not freed) */
    float scale;
    int ascent, descent, height, int_leading, ave_w, max_w, em;
    int weight, italic, underline, strike, aa;
    int sym;                             /* Marlett drawn here */
    char face[64];
};
typedef struct FontFile { char family[64]; int bold, italic; uint8_t *data; int index; struct FontFile *next; } FontFile;
static FontFile *font_files;
static pthread_mutex_t font_mx = PTHREAD_MUTEX_INITIALIZER;
static int fonts_scanned;
static uint8_t *read_all(const char *path, size_t *n) {
    FILE *f = fopen(path, "rb"); if (!f) return 0;
    fseek(f, 0, SEEK_END); long len = ftell(f); fseek(f, 0, SEEK_SET);
    if (len <= 0 || len > (64 << 20)) { fclose(f); return 0; }
    uint8_t *d = malloc((size_t)len);
    if (fread(d, 1, (size_t)len, f) != (size_t)len) { fclose(f); free(d); return 0; }
    fclose(f); if (n) *n = (size_t)len;
    return d;
}
/* family name and style from the name table (ids 1 and 2, or 16/17), Windows English */
static void font_names(const stbtt_fontinfo *fi, char *fam, size_t cap, int *bold, int *italic) {
    fam[0] = 0; *bold = *italic = 0;
    int ids[2] = { 1, 16 };
    for (int k = 0; k < 2 && !fam[0]; k++) {
        int len; const char *s = stbtt_GetFontNameString(fi, &len, 3, 1, 0x409, ids[k]);
        if (!s) s = stbtt_GetFontNameString(fi, &len, 3, 0, 0x409, ids[k]);
        if (s) { size_t o = 0; for (int i = 0; i + 1 < len && o + 1 < cap; i += 2) fam[o++] = s[i + 1] ? s[i + 1] : '?'; fam[o] = 0; if (s && 0) {} }
        else { s = stbtt_GetFontNameString(fi, &len, 1, 0, 0, ids[k]); if (s) snprintf(fam, cap, "%.*s", len, s); }
    }
    uint32_t os2 = stbtt__find_table(fi->data, (stbtt_uint32)fi->fontstart, "OS/2");
    if (os2) { uint16_t sel = ttUSHORT(fi->data + os2 + 62); *bold = (sel & 0x20) != 0; *italic = (sel & 1) != 0; }
    else {
        uint32_t head = stbtt__find_table(fi->data, (stbtt_uint32)fi->fontstart, "head");
        if (head) { uint16_t ms = ttUSHORT(fi->data + head + 44); *bold = ms & 1; *italic = (ms & 2) != 0; }
    }
}
static void font_add_data(uint8_t *data, const char *what) {
    int n = stbtt_GetNumberOfFonts(data); if (n <= 0) n = 1;
    for (int i = 0; i < n; i++) {
        stbtt_fontinfo fi;
        int off = stbtt_GetFontOffsetForIndex(data, i);
        if (off < 0 || !stbtt_InitFont(&fi, data, off)) continue;
        FontFile *ff = calloc(1, sizeof *ff);
        font_names(&fi, ff->family, sizeof ff->family, &ff->bold, &ff->italic);
        ff->data = data; ff->index = i;
        pthread_mutex_lock(&font_mx); ff->next = font_files; font_files = ff; pthread_mutex_unlock(&font_mx);
        static int said; if (said++ < 60) host_log("font: \"%s\"%s%s (%s)", ff->family, ff->bold ? " bold" : "", ff->italic ? " italic" : "", what);
    }
}
static void font_scan_dir(const char *guest_dir) {
    char hp[1200]; win_host_path_a(guest_dir, hp, sizeof hp);
    char dirs[HOST_LAYERS][1200]; int nd = host_layer_dirs(hp, dirs);
    for (int k = 0; k < nd; k++) {
        DIR *d = opendir(dirs[k]); if (!d) continue;
        struct dirent *e;
        while ((e = readdir(d))) {
            size_t l = strlen(e->d_name);
            if (l < 5 || (strcasecmp(e->d_name + l - 4, ".ttf") && strcasecmp(e->d_name + l - 4, ".otf") && strcasecmp(e->d_name + l - 4, ".ttc"))) continue;
            char p[1400]; snprintf(p, sizeof p, "%s/%s", dirs[k], e->d_name);
            uint8_t *data = read_all(p, 0);
            if (data) font_add_data(data, e->d_name);
        }
        closedir(d);
    }
}
static void fonts_scan(void) {
    pthread_mutex_lock(&font_mx);
    int done = fonts_scanned; fonts_scanned = 1;
    pthread_mutex_unlock(&font_mx);
    if (done) return;
    font_scan_dir(GAME_WIN_DIR "\\platform\\vgui\\fonts");
    font_scan_dir(GAME_WIN_DIR "\\left4dead2\\resource");
    font_scan_dir(GAME_WIN_DIR "\\platform\\resource");
}
/* system fonts by file name (not scanned: the folder is large) */
static FontFile *font_system(const char *face, int bold) {
    static const struct { const char *face, *reg, *bd; } map[] = {
        { "arial", "arial.ttf", "arialbd.ttf" }, { "tahoma", "tahoma.ttf", "tahomabd.ttf" }, { "verdana", "verdana.ttf", "verdanab.ttf" },
        { "courier new", "cour.ttf", "courbd.ttf" }, { "lucida console", "lucon.ttf", "lucon.ttf" }, { "marlett", "marlett.ttf", "marlett.ttf" },
        { "times new roman", "times.ttf", "timesbd.ttf" }, { "trebuchet ms", "trebuc.ttf", "trebucbd.ttf" }, { "segoe ui", "segoeui.ttf", "segoeuib.ttf" },
        { "microsoft sans serif", "micross.ttf", "micross.ttf" }, { "ms sans serif", "micross.ttf", "micross.ttf" }, { "system", "arial.ttf", "arialbd.ttf" },
    };
    for (size_t i = 0; i < sizeof map / sizeof map[0]; i++) {
        if (strcasecmp(face, map[i].face)) continue;
        const char *dirs[] = {
#ifdef _WIN32
            "C:/Windows/Fonts",
#else
            "/system/fonts",
#endif
        };
        for (size_t k = 0; k < sizeof dirs / sizeof dirs[0]; k++) {
            char p[600]; snprintf(p, sizeof p, "%s/%s", dirs[k], bold ? map[i].bd : map[i].reg);
            uint8_t *data = read_all(p, 0);
            if (!data) continue;
            font_add_data(data, p);
            pthread_mutex_lock(&font_mx); FontFile *f = font_files; pthread_mutex_unlock(&font_mx);
            return f;
        }
    }
    return 0;
}
static int face_is(const char *a, const char *b) {   /* names match without regard to case or spaces */
    for (;; a++, b++) {
        while (*a == ' ') a++;
        while (*b == ' ') b++;
        char x = *a >= 'A' && *a <= 'Z' ? *a + 32 : *a, y = *b >= 'A' && *b <= 'Z' ? *b + 32 : *b;
        if (x != y) return 0;
        if (!x) return 1;
    }
}
static FontFile *font_find(const char *face, int bold, int italic) {
    fonts_scan();
    FontFile *best = 0; int best_score = -1;
    pthread_mutex_lock(&font_mx);
    for (FontFile *f = font_files; f; f = f->next) {
        if (!face_is(f->family, face)) continue;
        int score = 10 - 2 * (f->bold != bold) - (f->italic != italic);
        if (score > best_score) { best = f; best_score = score; }
    }
    pthread_mutex_unlock(&font_mx);
    if (best && best->bold == bold) return best;
    FontFile *sys = font_system(face, bold);
    if (sys) return sys;
    if (best) return best;
    return 0;
}
static FontFile *font_fallback(int bold) {
    static const char *const names[] = { "Tahoma", "Verdana", "Arial", "Roboto", "Droid Sans", "Trebuchet MS" };
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) { FontFile *f = font_find(names[i], bold, 0); if (f) return f; }
#ifndef _WIN32
    uint8_t *data = read_all("/system/fonts/Roboto-Regular.ttf", 0);
    if (data) { font_add_data(data, "Roboto-Regular.ttf"); return font_files; }
#endif
    pthread_mutex_lock(&font_mx); FontFile *f = font_files; pthread_mutex_unlock(&font_mx);
    return f;
}
static int iround(float v) { return (int)floorf(v + 0.5f); }
static Font *font_open(const char *face, int height, int width, int weight, int italic, int underline, int strike, int quality) {
    int bold = weight >= 600;
    FontFile *ff = face[0] ? font_find(face, bold, italic) : 0;
    if (!ff) {
        ff = font_fallback(bold);
        static int said; if (said++ < 20) host_log("font \"%s\" not found: using \"%s\"", face, ff ? ff->family : "(none)");
    }
    if (!ff) return 0;
    Font *f = calloc(1, sizeof *f);
    if (!stbtt_InitFont(&f->info, ff->data, stbtt_GetFontOffsetForIndex(ff->data, ff->index))) { free(f); return 0; }
    f->data = ff->data;
    snprintf(f->face, sizeof f->face, "%s", face[0] ? face : ff->family);
    stbtt_fontinfo *fi = &f->info;
    int asc, desc, gap; stbtt_GetFontVMetrics(fi, &asc, &desc, &gap);
    int wasc = asc, wdesc = -desc, avgw = 0;
    uint32_t os2 = stbtt__find_table(fi->data, (stbtt_uint32)fi->fontstart, "OS/2");
    if (os2) { wasc = ttUSHORT(fi->data + os2 + 74); wdesc = ttUSHORT(fi->data + os2 + 76); avgw = ttSHORT(fi->data + os2 + 2); }
    uint32_t head = stbtt__find_table(fi->data, (stbtt_uint32)fi->fontstart, "head");
    int upem = head ? ttUSHORT(fi->data + head + 18) : 2048;
    uint32_t hhea = stbtt__find_table(fi->data, (stbtt_uint32)fi->fontstart, "hhea");
    int maxadv = hhea ? ttUSHORT(fi->data + hhea + 10) : upem;
    if (height == 0) height = -12;
    if (height < 0) f->scale = (float)(-height) / (float)upem;
    else f->scale = (float)height / (float)(wasc + wdesc);
    f->ascent = iround(wasc * f->scale); f->descent = iround(wdesc * f->scale);
    f->height = f->ascent + f->descent;
    f->em = iround(upem * f->scale);
    f->int_leading = f->height - f->em; if (f->int_leading < 0) f->int_leading = 0;
    if (!avgw) { int adv, lsb; stbtt_GetCodepointHMetrics(fi, 'x', &adv, &lsb); avgw = adv; }
    f->ave_w = iround(avgw * f->scale); f->max_w = iround(maxadv * f->scale);
    (void)width;
    f->weight = weight ? weight : 400; f->italic = italic; f->underline = underline; f->strike = strike;
    f->aa = quality != 3;                                  /* NONANTIALIASED_QUALITY */
    f->sym = face_is(face, "Marlett") && !face_is(ff->family, "Marlett");
    return f;
}
/* the selected font of a DC (the stock system font when none) */
static uint32_t stock_get(int i);
static Font *dc_font(Dc *d) {
    GObj *o = gget(d->font, G_FONT);
    if (!o) o = gget(stock_get(13), G_FONT);
    return o ? o->font : 0;
}
static uint32_t ansi_char(uint32_t ch) {
    gwchar w = 0; char b = (char)ch;
    win_mb_to_wide(1252, &b, 1, &w, 1);
    return w;
}
/* coverage of one Marlett sign in a square of n pixels: the ones the game's menus use; others stay blank */
static void sym_cov(uint32_t cp, int n, uint8_t *cov) {
    float line = n > 12 ? 1.6f / n : 1.0f / n;
    for (int y = 0; y < n; y++)
        for (int x = 0; x < n; x++) {
            float u = (x + 0.5f) / n, v = (y + 0.5f) / n, du = u - 0.5f, dv = v - 0.5f, au = du < 0 ? -du : du, av = dv < 0 ? -dv : dv;
            int on = 0;
            switch (cp) {
            case '3': on = du > -0.2f && du < 0.15f && av < du + 0.2f; break;                        /* left, right, up, down */
            case '4': on = du < 0.2f && du > -0.15f && av < 0.2f - du; break;
            case '5': on = dv > -0.2f && dv < 0.15f && au < dv + 0.2f; break;
            case '6': case 'u': on = dv < 0.2f && dv > -0.15f && au < 0.2f - dv; break;
            case '0': on = au < 0.25f && v > 0.66f && v < 0.8f; break;                               /* minimise */
            case '1': on = au < 0.3f && av < 0.3f && (au > 0.3f - 2 * line || av > 0.3f - 2 * line); break;
            case 'r': on = au < 0.27f && av < 0.27f && (au - av < line && av - au < line); break;    /* close */
            case 'a': case 'b': {                                                                    /* tick */
                float d1 = v - (u + 0.28f), d2 = v - (1.07f - u);
                on = (u > 0.2f && u < 0.42f && d1 < 1.5f * line && d1 > -1.5f * line) ||
                     (u >= 0.38f && u < 0.82f && d2 < 1.5f * line && d2 > -1.5f * line);
                break;
            }
            case 'g': on = au < 0.36f && av < 0.36f; break;                                          /* box fill */
            case 'e': on = au < 0.42f && av < 0.42f && (u < 0.08f + line || v < 0.08f + line); break; /* box edges: top left */
            case 'f': on = au < 0.42f && av < 0.42f && (u > 0.92f - line || v > 0.92f - line); break; /* bottom right */
            case 'n': on = du * du + dv * dv < 0.16f; break;                                         /* round buttons */
            case 'h': on = du * du + dv * dv < 0.03f; break;
            case 'i': on = du * du + dv * dv < 0.16f; break;
            case 'j': case 'k': { float r = du * du + dv * dv; on = r < 0.18f && r > 0.11f && ((cp == 'j') == (du + dv < 0)); break; }
            default: break;
            }
            cov[y * n + x] = on ? 255 : 0;
        }
}
static int glyph_adv(Font *f, uint32_t cp) {
    if (f->sym) return f->height;
    int adv, lsb; stbtt_GetCodepointHMetrics(&f->info, (int)cp, &adv, &lsb);
    return iround(adv * f->scale);
}

/* ================= stock objects ================= */
static uint32_t stock[20];
static uint32_t make_font(const char *face, int h, int weight, int italic, int underline, int strike, int quality, const uint8_t *logfont_w);
static uint32_t stock_get(int i) {
    if (i < 0 || i >= 20 || i == 9) return 0;
    pthread_mutex_lock(&gdi_mx); uint32_t h = stock[i]; pthread_mutex_unlock(&gdi_mx);
    if (h) return h;
    GObj *o = 0;
    switch (i) {
    case 0: case 1: case 2: case 3: case 4: case 5: case 18: {
        static const uint32_t col[6] = { 0xFFFFFF, 0xC0C0C0, 0x808080, 0x404040, 0, 0 };
        h = gnew(G_BRUSH, &o); o->u.brush.style = i == 5 ? 1 : 0; o->u.brush.color = i == 18 ? 0xFFFFFF : col[i]; break;
    }
    case 6: case 7: case 8: case 19:
        h = gnew(G_PEN, &o); o->u.pen.style = i == 8 ? 5 : 0; o->u.pen.width = 1; o->u.pen.color = i == 6 ? 0xFFFFFF : 0; break;
    case 15:
        h = gnew(G_PAL, &o); break;
    default:                                                       /* fonts 10..17 */
        h = make_font((i == 10 || i == 11 || i == 16) ? "Courier New" : "Tahoma", i == 17 ? -11 : 16, 400, 0, 0, 0, 0, 0);
        o = gget(h, G_FONT);
        break;
    }
    o->stock = 1;
    pthread_mutex_lock(&gdi_mx); if (!stock[i]) stock[i] = h; else { uint32_t keep = stock[i]; pthread_mutex_unlock(&gdi_mx); return keep; } pthread_mutex_unlock(&gdi_mx);
    return h;
}
static uint32_t stock_bitmap(void) {
    static uint32_t h;
    pthread_mutex_lock(&gdi_mx); uint32_t r = h; pthread_mutex_unlock(&gdi_mx);
    if (r) return r;
    GObj *o; r = gnew(G_BITMAP, &o);
    o->stock = 1; o->u.bmp.w = 1; o->u.bmp.h = 1; o->u.bmp.bpp = 1; o->u.bmp.stride = 2; o->u.bmp.bits = g_malloc(4); M4(o->u.bmp.bits) = 0;
    o->u.bmp.pal[0] = 0; o->u.bmp.pal[1] = 0xFFFFFF;
    pthread_mutex_lock(&gdi_mx); if (!h) h = r; r = h; pthread_mutex_unlock(&gdi_mx);
    return r;
}
S(GetStockObject) { RET_STD(1, stock_get((int)ARG(0))); }

/* ================= device contexts ================= */
static uint32_t dc_new(uint32_t hwnd, int memory) {
    GObj *o; uint32_t h = gnew(G_DC, &o);
    Dc *d = &o->u.dc;
    d->hwnd = hwnd; d->memory = memory;
    d->bitmap = memory ? stock_bitmap() : 0;
    d->font = stock_get(13); d->brush = stock_get(0); d->pen = stock_get(7);
    d->text_color = 0; d->bk_color = 0xFFFFFF; d->dc_brush = 0xFFFFFF; d->dc_pen = 0;
    d->bk_mode = 2; d->map_mode = 1; d->stretch_mode = 1; d->rop2 = 13;
    return h;
}
/* for USER32: GetDC/BeginPaint and their release */
uint32_t gdi_window_dc(uint32_t hwnd) { return dc_new(hwnd, 0); }
void gdi_release_dc(uint32_t hdc) { GObj *o = gget(hdc, G_DC); if (o && !o->u.dc.memory) gfree(hdc); }
static Dc *dc_of(uint32_t h) { GObj *o = gget(h, G_DC); return o ? &o->u.dc : 0; }
static Bmp *dc_bmp(Dc *d) { GObj *o = d ? gget(d->bitmap, G_BITMAP) : 0; return o ? &o->u.bmp : 0; }
S(CreateCompatibleDC) { RET_STD(1, dc_new(0, 1)); }
S(CreateDCA) { RET_STD(4, dc_new(0, 0)); }
S(CreateDCW) { RET_STD(4, dc_new(0, 0)); }
S(DeleteDC) {
    GObj *o = gget(ARG(0), G_DC); if (!o) RET_STD(1, 0);
    Bmp *b = dc_bmp(&o->u.dc); if (b) b->selected--;
    gfree(ARG(0));
    RET_STD(1, 1);
}
static uint32_t sys_metric_res(int idx) {
    switch (idx) {
    case 2: return 1;                       /* TECHNOLOGY: DT_RASDISPLAY */
    case 4: return g_screen_w * 254 / 960;  /* HORZSIZE mm at 96 dpi */
    case 6: return g_screen_h * 254 / 960;
    case 8: case 118: return g_screen_w;    /* HORZRES, DESKTOPHORZRES */
    case 10: case 117: return g_screen_h;
    case 12: return 32;                     /* BITSPIXEL */
    case 14: return 1;                      /* PLANES */
    case 24: return 0xffffffffu;            /* NUMCOLORS */
    case 38: return 0x7E99;                 /* RASTERCAPS */
    case 40: case 42: return 36; case 44: return 51;
    case 88: case 90: return 96;            /* LOGPIXELSX/Y */
    case 104: return 0; case 108: return 24;
    case 116: return 60;                    /* VREFRESH */
    default: return 0;
    }
}
S(GetDeviceCaps) { RET_STD(2, sys_metric_res((int)ARG(1))); }
S(SetMapMode) { Dc *d = dc_of(ARG(0)); if (!d) RET_STD(2, 0); int o = d->map_mode; d->map_mode = (int)ARG(1); RET_STD(2, (uint32_t)o); }
S(GetMapMode) { Dc *d = dc_of(ARG(0)); RET_STD(1, d ? (uint32_t)d->map_mode : 0); }
S(SetViewportOrgEx) {
    Dc *d = dc_of(ARG(0)); if (!d) RET_STD(4, 0);
    if (ARG(3)) { M4(ARG(3)) = (uint32_t)d->vx; M4(ARG(3) + 4) = (uint32_t)d->vy; }
    d->vx = (int32_t)ARG(1); d->vy = (int32_t)ARG(2);
    RET_STD(4, 1);
}
S(SetStretchBltMode) { Dc *d = dc_of(ARG(0)); if (!d) RET_STD(2, 0); int o = d->stretch_mode; d->stretch_mode = (int)ARG(1); RET_STD(2, (uint32_t)o); }
S(SetBkColor) { Dc *d = dc_of(ARG(0)); if (!d) RET_STD(2, 0xffffffffu); uint32_t o = d->bk_color; d->bk_color = ARG(1) & 0xFFFFFF; RET_STD(2, o); }
S(GetBkColor) { Dc *d = dc_of(ARG(0)); RET_STD(1, d ? d->bk_color : 0xffffffffu); }
S(SetTextColor) { Dc *d = dc_of(ARG(0)); if (!d) RET_STD(2, 0xffffffffu); uint32_t o = d->text_color; d->text_color = ARG(1) & 0xFFFFFF; RET_STD(2, o); }
S(GetTextColor) { Dc *d = dc_of(ARG(0)); RET_STD(1, d ? d->text_color : 0xffffffffu); }
S(SetBkMode) { Dc *d = dc_of(ARG(0)); if (!d) RET_STD(2, 0); int o = d->bk_mode; d->bk_mode = (int)ARG(1); RET_STD(2, (uint32_t)o); }
S(GetBkMode) { Dc *d = dc_of(ARG(0)); RET_STD(1, d ? (uint32_t)d->bk_mode : 0); }
S(SetTextAlign) { Dc *d = dc_of(ARG(0)); if (!d) RET_STD(2, GDI_ERROR); int o = d->align; d->align = (int)ARG(1); RET_STD(2, (uint32_t)o); }
S(GetTextAlign) { Dc *d = dc_of(ARG(0)); RET_STD(1, d ? (uint32_t)d->align : GDI_ERROR); }
S(SetDCBrushColor) { Dc *d = dc_of(ARG(0)); if (!d) RET_STD(2, 0xffffffffu); uint32_t o = d->dc_brush; d->dc_brush = ARG(1) & 0xFFFFFF; RET_STD(2, o); }
S(SetDCPenColor) { Dc *d = dc_of(ARG(0)); if (!d) RET_STD(2, 0xffffffffu); uint32_t o = d->dc_pen; d->dc_pen = ARG(1) & 0xFFFFFF; RET_STD(2, o); }
S(SetROP2) { Dc *d = dc_of(ARG(0)); if (!d) RET_STD(2, 0); int o = d->rop2; d->rop2 = (int)ARG(1); RET_STD(2, (uint32_t)o); }
S(MoveToEx) {
    Dc *d = dc_of(ARG(0)); if (!d) RET_STD(4, 0);
    if (ARG(3)) { M4(ARG(3)) = (uint32_t)d->cx; M4(ARG(3) + 4) = (uint32_t)d->cy; }
    d->cx = (int32_t)ARG(1); d->cy = (int32_t)ARG(2);
    RET_STD(4, 1);
}
S(GdiFlush) { RET_STD(0, 1); }
S(SaveDC) { RET_STD(1, 1); }
S(RestoreDC) { RET_STD(2, 1); }

/* ================= pixels ================= */
/* COLORREF is 0x00BBGGRR; 32/24-bit DIB pixels are B,G,R(,A) in memory */
static uint8_t *px_row(Bmp *b, int y) {
    int row = b->top_down ? y : (int)b->h - 1 - y;
    return GP(b->bits + (uint32_t)row * b->stride);
}
static int pal_nearest(Bmp *b, uint32_t c) {
    int n = b->bpp == 1 ? 2 : b->bpp == 4 ? 16 : 256, best = 0; int bd = 1 << 30;
    for (int i = 0; i < n; i++) {
        int dr = (int)(b->pal[i] & 255) - (int)(c & 255), dg = (int)(b->pal[i] >> 8 & 255) - (int)(c >> 8 & 255), db = (int)(b->pal[i] >> 16 & 255) - (int)(c >> 16 & 255);
        int dd = dr * dr + dg * dg + db * db; if (dd < bd) { bd = dd; best = i; }
    }
    return best;
}
static uint32_t get_px(Bmp *b, int x, int y) {
    if (x < 0 || y < 0 || (uint32_t)x >= b->w || (uint32_t)y >= b->h) return 0xFFFFFFFFu;
    uint8_t *r = px_row(b, y);
    switch (b->bpp) {
    case 32: case 24: { uint8_t *p = r + x * (int)(b->bpp / 8); return p[2] | p[1] << 8 | (uint32_t)p[0] << 16; }
    case 16: { uint16_t v; memcpy(&v, r + 2 * x, 2); uint32_t R = (v >> 10 & 31) * 255 / 31, G = (v >> 5 & 31) * 255 / 31, B = (v & 31) * 255 / 31; return R | G << 8 | B << 16; }
    case 8: return b->pal[r[x]];
    case 4: return b->pal[(r[x / 2] >> (x & 1 ? 0 : 4)) & 15];
    case 1: return b->pal[(r[x / 8] >> (7 - (x & 7))) & 1];
    }
    return 0;
}
static void set_px(Bmp *b, int x, int y, uint32_t c) {
    if (x < 0 || y < 0 || (uint32_t)x >= b->w || (uint32_t)y >= b->h) return;
    uint8_t *r = px_row(b, y);
    switch (b->bpp) {
    case 32: case 24: { uint8_t *p = r + x * (int)(b->bpp / 8); p[0] = (uint8_t)(c >> 16); p[1] = (uint8_t)(c >> 8); p[2] = (uint8_t)c; break; }
    case 16: { uint16_t v = (uint16_t)(((c & 255) >> 3) << 10 | ((c >> 8 & 255) >> 3) << 5 | ((c >> 16 & 255) >> 3)); memcpy(r + 2 * x, &v, 2); break; }
    case 8: r[x] = (uint8_t)pal_nearest(b, c); break;
    case 4: { int i = pal_nearest(b, c); if (x & 1) r[x / 2] = (uint8_t)((r[x / 2] & 0xF0) | i); else r[x / 2] = (uint8_t)((r[x / 2] & 0x0F) | i << 4); break; }
    case 1: { int i = pal_nearest(b, c); if (i) r[x / 8] |= (uint8_t)(0x80 >> (x & 7)); else r[x / 8] &= (uint8_t)~(0x80 >> (x & 7)); break; }
    }
}
static uint32_t blend(uint32_t dst, uint32_t src, int a) {   /* a 0..255 */
    uint32_t o = 0;
    for (int s = 0; s < 24; s += 8) { int d = (int)(dst >> s & 255), v = (int)(src >> s & 255); o |= (uint32_t)((d * (255 - a) + v * a + 127) / 255) << s; }
    return o;
}
static uint32_t brush_color(Dc *d, uint32_t hbrush, int *null_brush) {
    *null_brush = 0;
    if (hbrush == stock_get(18)) return d->dc_brush;
    GObj *o = gget(hbrush, G_BRUSH);
    if (!o) {
        /* a system color index + 1 (FillRect with COLOR_xxx + 1) */
        static const uint32_t sysc[31] = { 0xC8C8C8, 0xA56E3A, 0x6A240A, 0x808080, 0xF0F0F0, 0xFFFFFF, 0x000000, 0x000000, 0x000000,
            0xFFFFFF, 0xB4B4B4, 0xF4F7FC, 0xABABAB, 0xD77800, 0xFFFFFF, 0xF0F0F0, 0xA0A0A0, 0x6D6D6D, 0x000000, 0x000000,
            0xFFFFFF, 0x696969, 0xE3E3E3, 0x000000, 0xE1FFFF, 0x000000, 0xCC6600, 0xEAD1B9, 0xF2E4D7, 0xD77800, 0xF0F0F0 };
        if (hbrush >= 1 && hbrush <= 31) return sysc[hbrush - 1];
        *null_brush = 1; return 0;
    }
    if (o->u.brush.style == 1) { *null_brush = 1; return 0; }
    return o->u.brush.color;
}
static void fill(Dc *d, int l, int t, int r, int bt, uint32_t c) {
    Bmp *b = dc_bmp(d); if (!b) return;
    l += d->vx; r += d->vx; t += d->vy; bt += d->vy;
    if (l < 0) l = 0; if (t < 0) t = 0; if (r > (int)b->w) r = (int)b->w; if (bt > (int)b->h) bt = (int)b->h;
    for (int y = t; y < bt; y++) for (int x = l; x < r; x++) set_px(b, x, y, c);
}
/* for USER32 FillRect: brush or COLOR_* + 1 */
int gdi_fill_rect(uint32_t hdc, int l, int t, int r, int b, uint32_t hbrush) {
    Dc *d = dc_of(hdc); if (!d) return 0;
    int nb; uint32_t c = brush_color(d, hbrush, &nb);
    if (!nb) fill(d, l, t, r, b, c);
    return 1;
}
static uint32_t pen_color(Dc *d, int *null_pen) {
    *null_pen = 0;
    if (d->pen == stock_get(19)) return d->dc_pen;
    GObj *o = gget(d->pen, G_PEN);
    if (!o || o->u.pen.style == 5) { *null_pen = 1; return 0; }
    return o->u.pen.color;
}
static void line(Dc *d, int x0, int y0, int x1, int y1, int last) {
    int np; uint32_t c = pen_color(d, &np); if (np) return;
    Bmp *b = dc_bmp(d); if (!b) return;
    x0 += d->vx; x1 += d->vx; y0 += d->vy; y1 += d->vy;
    int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1, dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1, err = dx + dy;
    for (;;) {
        if (x0 == x1 && y0 == y1) { if (last) set_px(b, x0, y0, c); break; }
        set_px(b, x0, y0, c);
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}
S(LineTo) { Dc *d = dc_of(ARG(0)); if (!d) RET_STD(3, 0); line(d, d->cx, d->cy, (int)ARG(1), (int)ARG(2), 0); d->cx = (int)ARG(1); d->cy = (int)ARG(2); RET_STD(3, 1); }
S(Rectangle) {
    Dc *d = dc_of(ARG(0)); if (!d) RET_STD(5, 0);
    int l = (int)ARG(1), t = (int)ARG(2), r = (int)ARG(3), b = (int)ARG(4);
    int nb; uint32_t col = brush_color(d, d->brush, &nb);
    if (!nb) fill(d, l + 1, t + 1, r - 1, b - 1, col);
    line(d, l, t, r - 1, t, 1); line(d, r - 1, t, r - 1, b - 1, 1); line(d, r - 1, b - 1, l, b - 1, 1); line(d, l, b - 1, l, t, 1);
    RET_STD(5, 1);
}
S(Polyline) {
    Dc *d = dc_of(ARG(0)); uint32_t pts = ARG(1), n = ARG(2);
    if (!d || n < 2) RET_STD(3, 0);
    for (uint32_t i = 0; i + 1 < n; i++) line(d, (int)M4(pts + 8 * i), (int)M4(pts + 8 * i + 4), (int)M4(pts + 8 * i + 8), (int)M4(pts + 8 * i + 12), 0);
    RET_STD(3, 1);
}
/* even-odd scanline fill, then the outline */
S(Polygon) {
    Dc *d = dc_of(ARG(0)); uint32_t pts = ARG(1), n = ARG(2);
    if (!d || n < 2 || n > 4096) RET_STD(3, 0);
    int nb; uint32_t col = brush_color(d, d->brush, &nb);
    if (!nb) {
        int ymin = 1 << 30, ymax = -(1 << 30);
        for (uint32_t i = 0; i < n; i++) { int y = (int)M4(pts + 8 * i + 4); if (y < ymin) ymin = y; if (y > ymax) ymax = y; }
        int *xs = malloc(sizeof(int) * n);
        for (int y = ymin; y < ymax; y++) {
            int k = 0; float yc = (float)y + 0.5f;
            for (uint32_t i = 0; i < n; i++) {
                uint32_t j = (i + 1) % n;
                float x0 = (float)(int)M4(pts + 8 * i), y0 = (float)(int)M4(pts + 8 * i + 4), x1 = (float)(int)M4(pts + 8 * j), y1 = (float)(int)M4(pts + 8 * j + 4);
                if ((y0 <= yc && y1 > yc) || (y1 <= yc && y0 > yc)) xs[k++] = (int)floorf(x0 + (yc - y0) * (x1 - x0) / (y1 - y0) + 0.5f);
            }
            for (int a = 1; a < k; a++) for (int q = a; q > 0 && xs[q] < xs[q - 1]; q--) { int t = xs[q]; xs[q] = xs[q - 1]; xs[q - 1] = t; }
            for (int a = 0; a + 1 < k; a += 2) fill(d, xs[a], y, xs[a + 1], y + 1, col);
        }
        free(xs);
    }
    for (uint32_t i = 0; i < n; i++) { uint32_t j = (i + 1) % n; line(d, (int)M4(pts + 8 * i), (int)M4(pts + 8 * i + 4), (int)M4(pts + 8 * j), (int)M4(pts + 8 * j + 4), 0); }
    RET_STD(3, 1);
}
S(SetPixel) {
    Dc *d = dc_of(ARG(0)); Bmp *b = dc_bmp(d);
    if (!b) RET_STD(4, 0xffffffffu);
    set_px(b, (int)ARG(1) + d->vx, (int)ARG(2) + d->vy, ARG(3) & 0xFFFFFF);
    RET_STD(4, get_px(b, (int)ARG(1) + d->vx, (int)ARG(2) + d->vy));
}
S(SetPixelV) { Dc *d = dc_of(ARG(0)); Bmp *b = dc_bmp(d); if (!b) RET_STD(4, 0); set_px(b, (int)ARG(1) + d->vx, (int)ARG(2) + d->vy, ARG(3) & 0xFFFFFF); RET_STD(4, 1); }
S(GetPixel) { Dc *d = dc_of(ARG(0)); Bmp *b = dc_bmp(d); if (!b) RET_STD(3, 0xffffffffu); RET_STD(3, get_px(b, (int)ARG(1) + d->vx, (int)ARG(2) + d->vy)); }

/* raster operations on COLORREFs: SRCCOPY, SRCPAINT, SRCAND, SRCINVERT, NOTSRCCOPY, MERGECOPY,
 * PATCOPY, PATINVERT, DSTINVERT, BLACKNESS, WHITENESS */
static uint32_t rop3(uint32_t rop, uint32_t s, uint32_t d, uint32_t p) {
    switch (rop) {
    case 0x00CC0020: return s;
    case 0x00EE0086: return s | d;
    case 0x008800C6: return s & d;
    case 0x00660046: return s ^ d;
    case 0x00330008: return ~s & 0xFFFFFF;
    case 0x00C000CA: return s & p;
    case 0x00F00021: return p;
    case 0x005A0049: return p ^ d;
    case 0x00550009: return ~d & 0xFFFFFF;
    case 0x00000042: return 0;
    case 0x00FF0062: return 0xFFFFFF;
    case 0x00AA0029: return d;
    default: return s;
    }
}
static int rop_uses_src(uint32_t rop) { uint32_t r = rop >> 16 & 255; return ((r >> 2) ^ r) & 0x33; }
S(PatBlt) {
    Dc *d = dc_of(ARG(0)); Bmp *b = dc_bmp(d); if (!b) RET_STD(6, d != 0);
    int nb; uint32_t p = brush_color(d, d->brush, &nb);
    int x0 = (int)ARG(1), y0 = (int)ARG(2), w = (int)ARG(3), h = (int)ARG(4);
    if (w < 0) { x0 += w; w = -w; } if (h < 0) { y0 += h; h = -h; }
    for (int y = y0; y < y0 + h; y++) for (int x = x0; x < x0 + w; x++) {
        int X = x + d->vx, Y = y + d->vy;
        uint32_t dv = get_px(b, X, Y); if (dv == 0xFFFFFFFFu) continue;
        set_px(b, X, Y, rop3(ARG(5), 0, dv, p));
    }
    RET_STD(6, 1);
}
static void blit(Dc *dd, int dx, int dy, int dw, int dh, Bmp *sb, int sx, int sy, int sw, int sh, uint32_t rop, Dc *pd) {
    Bmp *db = dc_bmp(dd); if (!db || !dw || !dh) return;
    int nb; uint32_t p = brush_color(pd, pd->brush, &nb);
    int use_src = rop_uses_src(rop) && sb;
    int fx = (dw < 0) != (sw < 0), fy = (dh < 0) != (sh < 0);
    if (dw < 0) { dx += dw; dw = -dw; } if (dh < 0) { dy += dh; dh = -dh; }
    if (sw < 0) { sx += sw; sw = -sw; } if (sh < 0) { sy += sh; sh = -sh; }
    for (int y = 0; y < dh; y++) {
        int Y = dy + y + dd->vy; if (Y < 0 || Y >= (int)db->h) continue;
        int syy = sy + (fy ? dh - 1 - y : y) * sh / dh;
        for (int x = 0; x < dw; x++) {
            int X = dx + x + dd->vx; if (X < 0 || X >= (int)db->w) continue;
            uint32_t s = 0;
            if (use_src) { int sxx = sx + (fx ? dw - 1 - x : x) * sw / dw; s = get_px(sb, sxx, syy); if (s == 0xFFFFFFFFu) continue; }
            uint32_t dv = get_px(db, X, Y);
            set_px(db, X, Y, rop == 0x00CC0020 ? s : rop3(rop, s, dv, p));
        }
    }
}
S(BitBlt) {
    Dc *d = dc_of(ARG(0)), *s = dc_of(ARG(5));
    if (!d) RET_STD(9, 0);
    blit(d, (int)ARG(1), (int)ARG(2), (int)ARG(3), (int)ARG(4), s ? dc_bmp(s) : 0, (int)ARG(6) + (s ? s->vx : 0), (int)ARG(7) + (s ? s->vy : 0), (int)ARG(3), (int)ARG(4), ARG(8), d);
    RET_STD(9, 1);
}
S(StretchBlt) {
    Dc *d = dc_of(ARG(0)), *s = dc_of(ARG(5));
    if (!d) RET_STD(11, 0);
    blit(d, (int)ARG(1), (int)ARG(2), (int)ARG(3), (int)ARG(4), s ? dc_bmp(s) : 0, (int)ARG(6) + (s ? s->vx : 0), (int)ARG(7) + (s ? s->vy : 0), (int)ARG(8), (int)ARG(9), ARG(10), d);
    RET_STD(11, 1);
}

/* ================= bitmaps ================= */
/* BITMAPINFOHEADER: size, width, height, planes(2) bitcount(2), compression, sizeimage,
 * xppm, yppm, clrused, clrimportant; then the color table (RGBQUAD) or 3 masks (BI_BITFIELDS) */
static int bmp_from_info(Bmp *b, uint32_t bmi, uint32_t usage) {
    int32_t w = (int32_t)M4(bmi + 4), h = (int32_t)M4(bmi + 8);
    uint32_t bpp = M2(bmi + 14), comp = M4(bmi + 16), hs = M4(bmi);
    if (w <= 0 || h == 0 || !(bpp == 1 || bpp == 4 || bpp == 8 || bpp == 16 || bpp == 24 || bpp == 32) || (comp != 0 && comp != 3)) return 0;
    b->w = (uint32_t)w; b->h = (uint32_t)(h < 0 ? -h : h); b->top_down = h < 0; b->bpp = bpp;
    b->stride = ((b->w * bpp + 31) / 32) * 4;
    memcpy(b->bmi_hdr, GP(bmi), 40);
    if (comp == 3) for (int i = 0; i < 3; i++) b->masks[i] = M4(bmi + hs + 4 * (uint32_t)i);
    if (bpp <= 8) {
        uint32_t n = M4(bmi + 32); if (!n || n > (1u << bpp)) n = 1u << bpp;
        for (uint32_t i = 0; i < n; i++) {
            if (usage == 1) { b->pal[i] = (i * 255 / (n - 1)) * 0x010101u; continue; }       /* DIB_PAL_COLORS: gray */
            uint32_t q = M4(bmi + hs + 4 * i);                                                /* RGBQUAD: B G R x */
            b->pal[i] = (q >> 16 & 255) | (q & 0xFF00) | (q & 255) << 16;
        }
    }
    return 1;
}
/* CreateDIBSection(hdc, bmi, usage, bits*, section, offset) */
S(CreateDIBSection) {
    GObj *o; Bmp tmp; memset(&tmp, 0, sizeof tmp);
    if (!bmp_from_info(&tmp, ARG(1), ARG(2))) { g_last_error = 87; RET_STD(6, 0); }
    uint32_t size = tmp.stride * tmp.h;
    uint32_t bits = g_malloc(size ? size : 4);
    if (!bits) { g_last_error = 8; RET_STD(6, 0); }
    memset(GP(bits), 0, size);
    uint32_t h = gnew(G_BITMAP, &o);
    o->u.bmp = tmp; o->u.bmp.bits = bits; o->u.bmp.owned = 1; o->u.bmp.dib = 1;
    if (ARG(4)) { static int said; if (!said++) host_log("CreateDIBSection on a file mapping: private memory used"); }
    if (ARG(3)) M4(ARG(3)) = bits;
    RET_STD(6, h);
}
/* for USER32 LoadImage/LoadBitmap: a DIB section from a packed DIB (BITMAPINFO + colors + bits) */
uint32_t gdi_dib_from_packed(uint32_t bmi) {
    GObj *o; Bmp tmp; memset(&tmp, 0, sizeof tmp);
    if (!bmp_from_info(&tmp, bmi, 0)) return 0;
    uint32_t hs = M4(bmi), ncol = 0;
    if (tmp.bpp <= 8) { ncol = M4(bmi + 32); if (!ncol || ncol > (1u << tmp.bpp)) ncol = 1u << tmp.bpp; }
    if (M4(bmi + 16) == 3 && hs == 40) ncol = 3;
    uint32_t src = bmi + hs + 4 * ncol, size = tmp.stride * tmp.h;
    uint32_t bits = g_malloc(size ? size : 4);
    memcpy(GP(bits), GP(src), size);
    uint32_t h = gnew(G_BITMAP, &o);
    o->u.bmp = tmp; o->u.bmp.bits = bits; o->u.bmp.owned = 1; o->u.bmp.dib = 1;
    return h;
}
static uint32_t bitmap_new(uint32_t w, uint32_t h, uint32_t bpp, uint32_t init) {
    if (!w) w = 1; if (!h) h = 1;
    GObj *o; uint32_t hb = gnew(G_BITMAP, &o);
    Bmp *b = &o->u.bmp;
    b->w = w; b->h = h; b->bpp = bpp; b->stride = bpp == 1 ? ((w + 15) / 16) * 2 : ((w * bpp + 31) / 32) * 4;
    b->top_down = 1; b->owned = 1;
    b->bits = g_malloc(b->stride * h);
    if (init) memcpy(GP(b->bits), GP(init), b->stride * h); else memset(GP(b->bits), 0, b->stride * h);
    b->pal[0] = 0; b->pal[1] = 0xFFFFFF;
    return hb;
}
S(CreateCompatibleBitmap) {
    Dc *d = dc_of(ARG(0));
    Bmp *cur = d ? dc_bmp(d) : 0;
    uint32_t bpp = d && d->memory && cur ? cur->bpp : 32;
    if (bpp != 1) bpp = 32;
    RET_STD(3, bitmap_new(ARG(1), ARG(2), bpp, 0));
}
/* CreateBitmap(w, h, planes, bpp, bits): device-dependent rows are WORD aligned */
S(CreateBitmap) {
    uint32_t bpp = ARG(3) * (ARG(2) ? ARG(2) : 1);
    if (bpp != 1 && bpp != 32) bpp = bpp <= 8 ? 8 : 32;
    uint32_t h = bitmap_new(ARG(0), ARG(1), bpp, 0);
    if (ARG(4)) {
        Bmp *b = &gget(h, G_BITMAP)->u.bmp;
        uint32_t src_stride = ((ARG(0) * ARG(3) + 15) / 16) * 2;
        for (uint32_t y = 0; y < b->h; y++) memcpy(GP(b->bits + y * b->stride), GP(ARG(4) + y * src_stride), w_min(src_stride, b->stride));
    }
    RET_STD(5, h);
}
/* pixel transfer between a bitmap and a DIB described by bmi */
static uint32_t dib_rows(Bmp *b, uint32_t start, uint32_t lines, uint32_t bits, uint32_t bmi, uint32_t usage, int to_bitmap) {
    Bmp dib; memset(&dib, 0, sizeof dib);
    if (!bmp_from_info(&dib, bmi, usage)) return 0;
    dib.bits = bits;
    uint32_t n = 0;
    for (uint32_t i = 0; i < lines; i++) {
        uint32_t scan = start + i;                     /* scan lines count from the bottom for bottom-up DIBs */
        if (scan >= dib.h) break;
        int dy = dib.top_down ? (int)scan : (int)(dib.h - 1 - scan);
        int by = dy;
        if (by >= (int)b->h) continue;
        for (uint32_t x = 0; x < dib.w && x < b->w; x++) {
            if (to_bitmap) set_px(b, (int)x, by, get_px(&dib, (int)x, dy));
            else set_px(&dib, (int)x, dy, get_px(b, (int)x, by));
        }
        n++;
    }
    return n;
}
/* SetDIBits(hdc, hbm, start, lines, bits, bmi, usage) */
S(SetDIBits) {
    GObj *o = gget(ARG(1), G_BITMAP); if (!o) RET_STD(7, 0);
    RET_STD(7, dib_rows(&o->u.bmp, ARG(2), ARG(3), ARG(4), ARG(5), ARG(6), 1));
}
/* GetDIBits(hdc, hbm, start, lines, bits (0 = fill in the header only), bmi, usage) */
S(GetDIBits) {
    GObj *o = gget(ARG(1), G_BITMAP); if (!o) RET_STD(7, 0);
    Bmp *b = &o->u.bmp; uint32_t bmi = ARG(5);
    if (!ARG(4)) {
        if (M2(bmi + 14) == 0) {
            M4(bmi + 4) = b->w; M4(bmi + 8) = b->h; M2(bmi + 12) = 1; M2(bmi + 14) = (uint16_t)b->bpp;
            M4(bmi + 16) = 0; M4(bmi + 20) = b->stride * b->h; M4(bmi + 24) = M4(bmi + 28) = 0; M4(bmi + 32) = M4(bmi + 36) = 0;
        }
        RET_STD(7, b->h);
    }
    RET_STD(7, dib_rows(b, ARG(2), ARG(3), ARG(4), bmi, ARG(6), 0));
}
/* StretchDIBits(hdc, xd, yd, wd, hd, xs, ys, ws, hs, bits, bmi, usage, rop) */
S(StretchDIBits) {
    Dc *d = dc_of(ARG(0)); if (!d) RET_STD(13, 0);
    Bmp dib; memset(&dib, 0, sizeof dib);
    if (!bmp_from_info(&dib, ARG(10), ARG(11))) RET_STD(13, 0);
    dib.bits = ARG(9);
    /* source coordinates are bottom-up for bottom-up DIBs */
    int ys = (int)ARG(6), hs = (int)ARG(8);
    if (!dib.top_down) ys = (int)dib.h - ys - hs;
    blit(d, (int)ARG(1), (int)ARG(2), (int)ARG(3), (int)ARG(4), &dib, (int)ARG(5), ys, (int)ARG(7), hs, ARG(12), d);
    RET_STD(13, (uint32_t)abs((int)ARG(4)));
}
S(SetDIBitsToDevice) {
    Dc *d = dc_of(ARG(0)); if (!d) RET_STD(12, 0);
    Bmp dib; memset(&dib, 0, sizeof dib);
    if (!bmp_from_info(&dib, ARG(10), ARG(11))) RET_STD(12, 0);
    dib.bits = ARG(9);
    int ys = (int)ARG(6); int h = (int)ARG(4);
    if (!dib.top_down) ys = (int)dib.h - ys - h;
    blit(d, (int)ARG(1), (int)ARG(2), (int)ARG(3), h, &dib, (int)ARG(5), ys, (int)ARG(3), h, 0x00CC0020, d);
    RET_STD(12, ARG(8));
}

/* ================= brushes, pens, regions ================= */
S(CreateSolidBrush) { GObj *o; uint32_t h = gnew(G_BRUSH, &o); o->u.brush.color = ARG(0) & 0xFFFFFF; RET_STD(1, h); }
S(CreateHatchBrush) { GObj *o; uint32_t h = gnew(G_BRUSH, &o); o->u.brush.style = 2; o->u.brush.hatch = ARG(0); o->u.brush.color = ARG(1) & 0xFFFFFF; RET_STD(2, h); }
S(CreatePen) { GObj *o; uint32_t h = gnew(G_PEN, &o); o->u.pen.style = ARG(0); o->u.pen.width = ARG(1); o->u.pen.color = ARG(2) & 0xFFFFFF; RET_STD(3, h); }
S(CreateRectRgn) { GObj *o; uint32_t h = gnew(G_RGN, &o); o->u.rgn.l = (int32_t)ARG(0); o->u.rgn.t = (int32_t)ARG(1); o->u.rgn.r = (int32_t)ARG(2); o->u.rgn.b = (int32_t)ARG(3); RET_STD(4, h); }
S(SetRectRgn) {
    GObj *o = gget(ARG(0), G_RGN); if (!o) RET_STD(5, 0);
    o->u.rgn.l = (int32_t)ARG(1); o->u.rgn.t = (int32_t)ARG(2); o->u.rgn.r = (int32_t)ARG(3); o->u.rgn.b = (int32_t)ARG(4);
    RET_STD(5, 1);
}
S(SelectClipRgn) { RET_STD(2, 2); }
S(IntersectClipRect) { RET_STD(5, 2); }

/* ================= SelectObject, GetObject, DeleteObject ================= */
S(SelectObject) {
    Dc *d = dc_of(ARG(0)); GObj *o = gget(ARG(1), 0);
    if (!d || !o) RET_STD(2, 0);
    uint32_t old = 0;
    switch (o->type) {
    case G_BITMAP:
        if (!d->memory) RET_STD(2, 0);
        { Bmp *ob = dc_bmp(d); if (ob) ob->selected--; }
        old = d->bitmap; d->bitmap = ARG(1); o->u.bmp.selected++; break;
    case G_FONT: old = d->font; d->font = ARG(1); break;
    case G_BRUSH: old = d->brush; d->brush = ARG(1); break;
    case G_PEN: old = d->pen; d->pen = ARG(1); break;
    case G_RGN: d->rgn = ARG(1); RET_STD(2, 2);      /* SIMPLEREGION */
    case G_PAL: old = d->pal; d->pal = ARG(1); break;
    default: RET_STD(2, 0);
    }
    RET_STD(2, old);
}
S(GetCurrentObject) {
    Dc *d = dc_of(ARG(0)); if (!d) RET_STD(2, 0);
    switch (ARG(1)) { case 1: RET_STD(2, d->pen); case 2: RET_STD(2, d->brush); case 5: RET_STD(2, d->pal); case 6: RET_STD(2, d->font); case 7: RET_STD(2, d->bitmap); }
    RET_STD(2, 0);
}
S(DeleteObject) {
    GObj *o = gget(ARG(0), 0);
    if (!o || o->type == G_DC) RET_STD(1, 0);
    if (o->stock) RET_STD(1, 1);
    if (o->type == G_BITMAP) {
        if (o->u.bmp.selected > 0) RET_STD(1, 1);            /* still in a DC: kept (as Windows effectively does) */
        if (o->u.bmp.owned && o->u.bmp.bits) g_free(o->u.bmp.bits);
    }
    if (o->type == G_FONT) free(o->font);
    gfree(ARG(0));
    RET_STD(1, 1);
}
static uint32_t get_object(uint32_t h, uint32_t size, uint32_t buf, int wide) {
    GObj *o = gget(h, 0);
    if (!o) return 0;
    switch (o->type) {
    case G_BITMAP: {
        Bmp *b = &o->u.bmp;
        uint32_t need = b->dib && size >= 84 ? 84 : 24;
        if (!buf) return need;
        if (size < 24) return 0;
        memset(GP(buf), 0, need);
        M4(buf + 4) = b->w; M4(buf + 8) = b->h; M4(buf + 12) = b->dib ? b->stride : ((b->w * b->bpp + 15) / 16) * 2;
        M2(buf + 16) = 1; M2(buf + 18) = (uint16_t)b->bpp; M4(buf + 20) = b->dib ? b->bits : 0;
        if (need == 84) {
            memcpy(GP(buf + 24), b->bmi_hdr, 40);
            M4(buf + 64) = b->masks[0]; M4(buf + 68) = b->masks[1]; M4(buf + 72) = b->masks[2];
        }
        return need;
    }
    case G_FONT: {
        uint32_t need = wide ? 92 : 60;
        if (!buf) return need;
        uint32_t n = w_min(size, need);
        if (wide) memcpy(GP(buf), o->logfont, n);
        else {
            uint8_t lf[60]; memcpy(lf, o->logfont, 28);
            char face[64]; gw_to_utf8((const gwchar *)(o->logfont + 28), face, sizeof face);
            memset(lf + 28, 0, 32); win_utf8_to_ansi(face, (char *)lf + 28, 32);
            memcpy(GP(buf), lf, n);
        }
        return n;
    }
    case G_BRUSH: if (!buf) return 12; if (size < 12) return 0; M4(buf) = o->u.brush.style; M4(buf + 4) = o->u.brush.color; M4(buf + 8) = o->u.brush.hatch; return 12;
    case G_PEN: if (!buf) return 16; if (size < 16) return 0; M4(buf) = o->u.pen.style; M4(buf + 4) = o->u.pen.width; M4(buf + 8) = 0; M4(buf + 12) = o->u.pen.color; return 16;
    case G_PAL: if (!buf) return 2; if (size >= 2) M2(buf) = 0; return 2;
    }
    return 0;
}
S(GetObjectA) { RET_STD(3, get_object(ARG(0), ARG(1), ARG(2), 0)); }
S(GetObjectW) { RET_STD(3, get_object(ARG(0), ARG(1), ARG(2), 1)); }
S(GetObjectType) { GObj *o = gget(ARG(0), 0); static const uint8_t t[8] = { 0, 3, 7, 6, 2, 1, 8, 5 }; RET_STD(1, o ? t[o->type] : 0); }

/* ================= fonts: creation ================= */
/* LOGFONTW is kept for GetObject: 28 bytes of numbers + 32 UTF-16 face chars */
static uint32_t make_font(const char *face, int h, int weight, int italic, int underline, int strike, int quality, const uint8_t *lf28) {
    Font *f = font_open(face, h, 0, weight, italic, underline, strike, quality);
    GObj *o; uint32_t hf = gnew(G_FONT, &o);
    o->font = f;
    if (lf28) memcpy(o->logfont, lf28, 28);
    else { int32_t v[5] = { h, 0, 0, 0, weight }; memcpy(o->logfont, v, 20); o->logfont[20] = (uint8_t)italic; o->logfont[21] = (uint8_t)underline; o->logfont[22] = (uint8_t)strike; o->logfont[26] = (uint8_t)quality; }
    utf8_to_gw(face, (gwchar *)(o->logfont + 28), 32);
    if (!f) host_log("CreateFont(\"%s\", %d): no font file at all", face, h);
    return hf;
}
static uint32_t create_font_args(Cpu *c, int wide) {
    char face[128] = "";
    if (ARG(13)) { if (wide) gw_to_utf8(GP(ARG(13)), face, sizeof face); else win_ansi_to_utf8(GP(ARG(13)), face, sizeof face); }
    uint8_t lf[28]; int32_t v[5] = { (int32_t)ARG(0), (int32_t)ARG(1), (int32_t)ARG(2), (int32_t)ARG(3), (int32_t)ARG(4) };
    memcpy(lf, v, 20);
    for (int i = 0; i < 8; i++) lf[20 + i] = (uint8_t)ARG(5 + i);
    return make_font(face, (int)ARG(0), (int)ARG(4), ARG(5) != 0, ARG(6) != 0, ARG(7) != 0, (int)(ARG(11) & 0xff), lf);
}
S(CreateFontA) { RET_STD(14, create_font_args(c, 0)); }
S(CreateFontW) { RET_STD(14, create_font_args(c, 1)); }
S(CreateFontIndirectA) {
    uint32_t p = ARG(0); char face[64]; char a[33]; memcpy(a, GP(p + 28), 32); a[32] = 0; win_ansi_to_utf8(a, face, sizeof face);
    RET_STD(1, make_font(face, (int)M4(p), (int)M4(p + 16), M1(p + 20), M1(p + 21), M1(p + 22), M1(p + 26), GP(p)));
}
S(CreateFontIndirectW) {
    uint32_t p = ARG(0); char face[64]; gwchar w[33]; memcpy(w, GP(p + 28), 64); w[32] = 0; gw_to_utf8(w, face, sizeof face);
    RET_STD(1, make_font(face, (int)M4(p), (int)M4(p + 16), M1(p + 20), M1(p + 21), M1(p + 22), M1(p + 26), GP(p)));
}
/* AddFontMemResourceEx(data, size, reserved, count*): the font stays until the run ends */
S(AddFontMemResourceEx) {
    uint32_t n = ARG(1);
    if (!ARG(0) || !n) { g_last_error = 87; RET_STD(4, 0); }
    uint8_t *d = malloc(n); memcpy(d, GP(ARG(0)), n);
    fonts_scan();
    int k = stbtt_GetNumberOfFonts(d); if (k <= 0) k = 1;
    font_add_data(d, "AddFontMemResourceEx");
    if (ARG(3)) M4(ARG(3)) = (uint32_t)k;
    static uint32_t next = 0x00F01000u;
    RET_STD(4, next++);
}
S(RemoveFontMemResourceEx) { RET_STD(1, 1); }
/* AddFontResource(Ex)(path): a font file from the game folders */
static uint32_t add_font_file(const char *g) {
    char hp[1200]; win_host_path_a(g, hp, sizeof hp);
    uint8_t *d = read_all(hp, 0);
    if (!d) return 0;
    fonts_scan();
    font_add_data(d, g);
    int k = stbtt_GetNumberOfFonts(d);
    return k > 0 ? (uint32_t)k : 1;
}
S(AddFontResourceA) { char g[1024]; win_ansi_to_utf8(GP(ARG(0)), g, sizeof g); RET_STD(1, add_font_file(g)); }
S(AddFontResourceW) { char g[1024]; gw_to_utf8(GP(ARG(0)), g, sizeof g); RET_STD(1, add_font_file(g)); }
S(AddFontResourceExA) { char g[1024]; win_ansi_to_utf8(GP(ARG(0)), g, sizeof g); RET_STD(3, add_font_file(g)); }
S(AddFontResourceExW) { char g[1024]; gw_to_utf8(GP(ARG(0)), g, sizeof g); RET_STD(3, add_font_file(g)); }
S(RemoveFontResourceA) { RET_STD(1, 1); }
S(RemoveFontResourceW) { RET_STD(1, 1); }
S(RemoveFontResourceExA) { RET_STD(3, 1); }

/* ================= text metrics ================= */
/* TEXTMETRICA (56 bytes) / TEXTMETRICW (60) */
static int text_metrics(uint32_t hdc, uint32_t o, int wide) {
    Dc *d = dc_of(hdc); Font *f = d ? dc_font(d) : 0;
    if (!f) return 0;
    memset(GP(o), 0, wide ? 60 : 56);
    M4(o) = (uint32_t)f->height; M4(o + 4) = (uint32_t)f->ascent; M4(o + 8) = (uint32_t)f->descent;
    M4(o + 12) = (uint32_t)f->int_leading; M4(o + 16) = 0; M4(o + 20) = (uint32_t)f->ave_w; M4(o + 24) = (uint32_t)f->max_w;
    M4(o + 28) = (uint32_t)f->weight; M4(o + 32) = 0; M4(o + 36) = 96; M4(o + 40) = 96;
    if (wide) {
        M2(o + 44) = 0x20; M2(o + 46) = 0xFFFC; M2(o + 48) = 0x1F; M2(o + 50) = 0x20;
        M1(o + 52) = (uint8_t)f->italic; M1(o + 53) = (uint8_t)f->underline; M1(o + 54) = (uint8_t)f->strike; M1(o + 55) = 0x26; M1(o + 56) = 0;
    } else {
        M1(o + 44) = 0x20; M1(o + 45) = 0xFF; M1(o + 46) = 0x1F; M1(o + 47) = 0x20;
        M1(o + 48) = (uint8_t)f->italic; M1(o + 49) = (uint8_t)f->underline; M1(o + 50) = (uint8_t)f->strike; M1(o + 51) = 0x26; M1(o + 52) = 0;
    }
    return 1;
}
S(GetTextMetricsA) { RET_STD(2, text_metrics(ARG(0), ARG(1), 0)); }
S(GetTextMetricsW) { RET_STD(2, text_metrics(ARG(0), ARG(1), 1)); }
S(GetTextFaceA) { Dc *d = dc_of(ARG(0)); Font *f = d ? dc_font(d) : 0; if (!f) RET_STD(3, 0); if (!ARG(2)) RET_STD(3, (uint32_t)strlen(f->face) + 1); snprintf(GP(ARG(2)), ARG(1), "%s", f->face); RET_STD(3, (uint32_t)strlen(GP(ARG(2)))); }
/* ABC: A (left bearing), B (black box), C (right bearing) */
static void abc_of(Font *f, uint32_t cp, int32_t *a, uint32_t *b, int32_t *cc) {
    int adv = glyph_adv(f, cp);
    if (f->sym) { *a = 0; *b = (uint32_t)adv; *cc = 0; return; }
    int x0, y0, x1, y1;
    stbtt_GetCodepointBitmapBox(&f->info, (int)cp, f->scale, f->scale, &x0, &y0, &x1, &y1);
    if (x1 <= x0) { *a = 0; *b = (uint32_t)(adv > 0 ? adv : 1); *cc = adv - (int32_t)*b; return; }
    *a = x0; *b = (uint32_t)(x1 - x0); *cc = adv - x0 - (x1 - x0);
}
static int char_abc(uint32_t hdc, uint32_t first, uint32_t last, uint32_t out, int ansi) {
    Dc *d = dc_of(hdc); Font *f = d ? dc_font(d) : 0;
    if (!f || last < first) return 0;
    for (uint32_t ch = first; ch <= last; ch++) {
        int32_t a, cc; uint32_t b;
        abc_of(f, ansi ? ansi_char(ch) : ch, &a, &b, &cc);
        uint32_t o = out + 12 * (ch - first);
        M4(o) = (uint32_t)a; M4(o + 4) = b; M4(o + 8) = (uint32_t)cc;
    }
    return 1;
}
S(GetCharABCWidthsA) { RET_STD(4, char_abc(ARG(0), ARG(1), ARG(2), ARG(3), 1)); }
S(GetCharABCWidthsW) { RET_STD(4, char_abc(ARG(0), ARG(1), ARG(2), ARG(3), 0)); }
static int char_widths(uint32_t hdc, uint32_t first, uint32_t last, uint32_t out, int ansi) {
    Dc *d = dc_of(hdc); Font *f = d ? dc_font(d) : 0;
    if (!f || last < first) return 0;
    for (uint32_t ch = first; ch <= last; ch++) M4(out + 4 * (ch - first)) = (uint32_t)glyph_adv(f, ansi ? ansi_char(ch) : ch);
    return 1;
}
S(GetCharWidth32A) { RET_STD(4, char_widths(ARG(0), ARG(1), ARG(2), ARG(3), 1)); }
S(GetCharWidth32W) { RET_STD(4, char_widths(ARG(0), ARG(1), ARG(2), ARG(3), 0)); }
S(GetCharWidthA) { RET_STD(4, char_widths(ARG(0), ARG(1), ARG(2), ARG(3), 1)); }
S(GetCharWidthW) { RET_STD(4, char_widths(ARG(0), ARG(1), ARG(2), ARG(3), 0)); }
/* text width of UTF-16 units (surrogate pairs combined) */
static int text_width(Font *f, const gwchar *s, int n) {
    int w = 0;
    for (int i = 0; i < n; i++) {
        uint32_t cp = s[i];
        if (cp >= 0xD800 && cp < 0xDC00 && i + 1 < n) { cp = 0x10000 + ((cp - 0xD800) << 10) + (s[i + 1] - 0xDC00); i++; }
        w += glyph_adv(f, cp);
    }
    return w;
}
static gwchar *to_wide_a(uint32_t s, int n) {
    gwchar *w = malloc((size_t)(n + 1) * 2);
    win_mb_to_wide(1252, GP(s), n, w, n);
    w[n] = 0;
    return w;
}
S(GetTextExtentPoint32W) {
    Dc *d = dc_of(ARG(0)); Font *f = d ? dc_font(d) : 0;
    if (!f) RET_STD(4, 0);
    M4(ARG(3)) = (uint32_t)text_width(f, GP(ARG(1)), (int)ARG(2)); M4(ARG(3) + 4) = (uint32_t)f->height;
    RET_STD(4, 1);
}
S(GetTextExtentPoint32A) {
    Dc *d = dc_of(ARG(0)); Font *f = d ? dc_font(d) : 0;
    if (!f) RET_STD(4, 0);
    gwchar *w = to_wide_a(ARG(1), (int)ARG(2));
    M4(ARG(3)) = (uint32_t)text_width(f, w, (int)ARG(2)); M4(ARG(3) + 4) = (uint32_t)f->height;
    free(w);
    RET_STD(4, 1);
}
S(GetTextExtentPointA) {
    Dc *d = dc_of(ARG(0)); Font *f = d ? dc_font(d) : 0;
    if (!f) RET_STD(4, 0);
    gwchar *w = to_wide_a(ARG(1), (int)ARG(2));
    M4(ARG(3)) = (uint32_t)text_width(f, w, (int)ARG(2)); M4(ARG(3) + 4) = (uint32_t)f->height;
    free(w);
    RET_STD(4, 1);
}
S(GetTextExtentPointW) {
    Dc *d = dc_of(ARG(0)); Font *f = d ? dc_font(d) : 0;
    if (!f) RET_STD(4, 0);
    M4(ARG(3)) = (uint32_t)text_width(f, GP(ARG(1)), (int)ARG(2)); M4(ARG(3) + 4) = (uint32_t)f->height;
    RET_STD(4, 1);
}

/* GetGlyphOutline(hdc, ch, format, GLYPHMETRICS*, size, buf, MAT2*): GGO_METRICS 0,
 * GGO_BITMAP 1, GGO_GRAY2/4/8 4/5/6 (levels 0..4/16/64), | GGO_GLYPH_INDEX 0x80 */
static uint32_t glyph_outline(uint32_t hdc, uint32_t ch, uint32_t format, uint32_t gm, uint32_t size, uint32_t buf, int ansi) {
    Dc *d = dc_of(hdc); Font *f = d ? dc_font(d) : 0;
    if (!f) return GDI_ERROR;
    int glyph = (format & 0x80) ? (int)ch : stbtt_FindGlyphIndex(&f->info, (int)(ansi ? ansi_char(ch & 0xff) : ch));
    uint32_t format_in = format;
    format &= 0x7f;
    int adv, lsb; stbtt_GetGlyphHMetrics(&f->info, glyph, &adv, &lsb);
    int x0, y0, x1, y1;
    stbtt_GetGlyphBitmapBox(&f->info, glyph, f->scale, f->scale, &x0, &y0, &x1, &y1);
    uint32_t sym = 0;
    if (f->sym) { sym = (format_in & 0x80) ? 0 : ch & 0xff; x0 = 0; y0 = -f->ascent; x1 = f->height; y1 = y0 + f->height; adv = (int)(f->height / f->scale + 0.5f); }
    int w = x1 - x0, h = y1 - y0;
    int empty = w <= 0 || h <= 0;
    if (gm) {
        M4(gm) = empty ? 1 : (uint32_t)w; M4(gm + 4) = empty ? 1 : (uint32_t)h;
        M4(gm + 8) = empty ? 0 : (uint32_t)x0; M4(gm + 12) = empty ? 0 : (uint32_t)(-y0);
        M2(gm + 16) = (uint16_t)iround(adv * f->scale); M2(gm + 18) = 0;
    }
    if (format == 0) return 0;
    if (format != 1 && (format < 4 || format > 6)) return GDI_ERROR;
    if (empty) return 0;
    uint32_t pitch = format == 1 ? ((uint32_t)(w + 31) / 32) * 4 : ((uint32_t)w + 3) & ~3u;
    uint32_t need = pitch * (uint32_t)h;
    if (!buf || !size) return need;
    if (size < need) return GDI_ERROR;
    uint8_t *cov = calloc((size_t)w * (size_t)h, 1);
    if (f->sym) sym_cov(sym, w, cov);
    else stbtt_MakeGlyphBitmap(&f->info, cov, w, h, w, f->scale, f->scale, glyph);
    uint8_t *o = GP(buf); memset(o, 0, need);
    int levels = format == 4 ? 4 : format == 5 ? 16 : 64;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            uint8_t v = cov[y * w + x];
            if (!f->aa) v = v >= 128 ? 255 : 0;
            if (format == 1) { if (v >= 128) o[(uint32_t)y * pitch + (uint32_t)x / 8] |= (uint8_t)(0x80 >> (x & 7)); }
            else o[(uint32_t)y * pitch + (uint32_t)x] = (uint8_t)((v * levels + 127) / 255);
        }
    free(cov);
    return need;
}
S(GetGlyphOutlineA) { RET_STD(7, glyph_outline(ARG(0), ARG(1), ARG(2), ARG(3), ARG(4), ARG(5), 1)); }
S(GetGlyphOutlineW) { RET_STD(7, glyph_outline(ARG(0), ARG(1), ARG(2), ARG(3), ARG(4), ARG(5), 0)); }
S(GetFontData) { RET_STD(5, GDI_ERROR); }
S(GetKerningPairsA) { RET_STD(3, 0); }
S(GetKerningPairsW) { RET_STD(3, 0); }

/* ================= text drawing ================= */
static void draw_glyphs(Dc *d, Font *f, int x, int y, const gwchar *s, int n, uint32_t dx) {
    Bmp *b = dc_bmp(d); if (!b) return;
    int pen = x;
    for (int i = 0; i < n; i++) {
        uint32_t cp = s[i];
        if (cp >= 0xD800 && cp < 0xDC00 && i + 1 < n) { cp = 0x10000 + ((cp - 0xD800) << 10) + (s[i + 1] - 0xDC00); i++; }
        int x0, y0, x1, y1;
        stbtt_GetCodepointBitmapBox(&f->info, (int)cp, f->scale, f->scale, &x0, &y0, &x1, &y1);
        if (f->sym) { x0 = 0; y0 = -f->ascent; x1 = f->height; y1 = y0 + f->height; }
        int w = x1 - x0, h = y1 - y0;
        if (w > 0 && h > 0) {
            uint8_t *cov = calloc((size_t)w * (size_t)h, 1);
            if (f->sym) sym_cov(cp, w, cov);
            else stbtt_MakeCodepointBitmap(&f->info, cov, w, h, w, f->scale, f->scale, (int)cp);
            for (int yy = 0; yy < h; yy++)
                for (int xx = 0; xx < w; xx++) {
                    int a = cov[yy * w + xx]; if (!f->aa) a = a >= 128 ? 255 : 0;
                    if (!a) continue;
                    int X = pen + x0 + xx + d->vx, Y = y + y0 + yy + d->vy;
                    uint32_t dv = get_px(b, X, Y); if (dv == 0xFFFFFFFFu) continue;
                    set_px(b, X, Y, blend(dv, d->text_color, a));
                }
            free(cov);
        }
        pen += dx ? (int)M4(dx + 4u * (uint32_t)i) : glyph_adv(f, cp);
    }
    if (f->underline || f->strike) {
        int wtot = pen - x;
        if (f->underline) for (int xx = 0; xx < wtot; xx++) set_px(b, x + xx + d->vx, y + 1 + d->vy, d->text_color);
        if (f->strike) for (int xx = 0; xx < wtot; xx++) set_px(b, x + xx + d->vx, y - f->ascent / 3 + d->vy, d->text_color);
    }
}
/* ExtTextOut: x,y is the reference point given by the text alignment; ETO_OPAQUE 2 fills the
 * rectangle with the background color, ETO_GLYPH_INDEX 0x10 is not supported (drawn as chars) */
static int text_out(uint32_t hdc, int x, int y, uint32_t opts, uint32_t rect, const gwchar *s, int n, uint32_t dx) {
    Dc *d = dc_of(hdc); if (!d) return 0;
    Font *f = dc_font(d);
    if ((opts & 2) && rect) fill(d, (int)M4(rect), (int)M4(rect + 4), (int)M4(rect + 8), (int)M4(rect + 12), d->bk_color);
    if (!f || !n) return 1;
    if (d->align & 1) { x = d->cx; y = d->cy; }                    /* TA_UPDATECP */
    int w = 0;
    if (dx) for (int i = 0; i < n; i++) w += (int)M4(dx + 4u * (uint32_t)i); else w = text_width(f, s, n);
    int left = x;
    if ((d->align & 6) == 6) left = x - w / 2; else if (d->align & 2) left = x - w;   /* TA_CENTER, TA_RIGHT */
    int base = y + f->ascent;                                       /* TA_TOP */
    if ((d->align & 24) == 24) base = y; else if (d->align & 8) base = y - f->descent;  /* TA_BASELINE, TA_BOTTOM */
    if (d->bk_mode == 2 && !(opts & 2)) fill(d, left, base - f->ascent, left + w, base + f->descent, d->bk_color);
    draw_glyphs(d, f, left, base, s, n, dx);
    if (d->align & 1) d->cx = (d->align & 6) == 6 ? x : (d->align & 2) ? x - w : x + w;
    return 1;
}
S(ExtTextOutW) { RET_STD(8, text_out(ARG(0), (int)ARG(1), (int)ARG(2), ARG(3), ARG(4), ARG(5) ? GP(ARG(5)) : 0, ARG(5) ? (int)ARG(6) : 0, ARG(7))); }
S(ExtTextOutA) {
    int n = ARG(5) ? (int)ARG(6) : 0;
    gwchar *w = n ? to_wide_a(ARG(5), n) : 0;
    int r = text_out(ARG(0), (int)ARG(1), (int)ARG(2), ARG(3), ARG(4), w, n, ARG(7));
    free(w);
    RET_STD(8, r);
}
S(TextOutA) {
    int n = (int)ARG(4);
    gwchar *w = n > 0 ? to_wide_a(ARG(3), n) : 0;
    int r = text_out(ARG(0), (int)ARG(1), (int)ARG(2), 0, 0, w, n > 0 ? n : 0, 0);
    free(w);
    RET_STD(5, r);
}
S(TextOutW) { RET_STD(5, text_out(ARG(0), (int)ARG(1), (int)ARG(2), 0, 0, GP(ARG(3)), (int)ARG(4), 0)); }

/* for USER32 DrawText: DT_CENTER 1, DT_RIGHT 2, DT_VCENTER 4, DT_BOTTOM 8, DT_WORDBREAK 0x10,
 * DT_SINGLELINE 0x20, DT_CALCRECT 0x400, DT_NOPREFIX 0x800. Returns the text height. */
int gdi_draw_text(uint32_t hdc, const gwchar *s, int n, uint32_t rect, uint32_t fmt) {
    Dc *d = dc_of(hdc); Font *f = d ? dc_font(d) : 0;
    if (!f) return 0;
    if (n < 0) n = (int)gw_len(s);
    int l = (int)M4(rect), t = (int)M4(rect + 4), r = (int)M4(rect + 8), b = (int)M4(rect + 12);
    int maxw = r - l;
    /* split into lines */
    int starts[256], lens[256], nl = 0, i = 0;
    gwchar *clean = malloc((size_t)(n + 1) * 2); int cn = 0;
    for (int k = 0; k < n; k++) {
        if (!(fmt & 0x800) && s[k] == '&') { if (k + 1 < n && s[k + 1] == '&') k++; else continue; }
        clean[cn++] = s[k];
    }
    while (i <= cn && nl < 256) {
        int st = i, last_space = -1, w = 0, k = i;
        for (; k < cn; k++) {
            if (!(fmt & 0x20) && (clean[k] == '\n' || clean[k] == '\r')) break;
            int cw = glyph_adv(f, clean[k]);
            if ((fmt & 0x10) && !(fmt & 0x20) && w + cw > maxw && k > st) { if (last_space > st) k = last_space; break; }
            if (clean[k] == ' ') last_space = k;
            w += cw;
        }
        starts[nl] = st; lens[nl] = k - st; nl++;
        if (k >= cn) break;
        i = k;
        if (clean[i] == '\r' && i + 1 < cn && clean[i + 1] == '\n') i += 2; else i++;
    }
    int lh = f->height, total = lh * nl, wmax = 0;
    for (int k = 0; k < nl; k++) { int w = text_width(f, clean + starts[k], lens[k]); if (w > wmax) wmax = w; }
    if (fmt & 0x400) {
        M4(rect + 8) = (uint32_t)(l + wmax); M4(rect + 12) = (uint32_t)(t + total);
        free(clean);
        return total;
    }
    int y = t;
    if (fmt & 0x20) { if (fmt & 4) y = t + (b - t - lh) / 2; else if (fmt & 8) y = b - lh; }
    int save_align = d->align; d->align = 0;
    for (int k = 0; k < nl; k++) {
        int w = text_width(f, clean + starts[k], lens[k]);
        int x = (fmt & 1) ? l + (maxw - w) / 2 : (fmt & 2) ? r - w : l;
        text_out(hdc, x, y, 0, 0, clean + starts[k], lens[k], 0);
        y += lh;
    }
    d->align = save_align;
    free(clean);
    return total;
}

/* ================= palettes, misc ================= */
S(CreatePalette) { GObj *o; RET_STD(1, gnew(G_PAL, &o)); }
S(SelectPalette) { Dc *d = dc_of(ARG(0)); if (!d) RET_STD(3, 0); uint32_t o = d->pal ? d->pal : stock_get(15); d->pal = ARG(1); RET_STD(3, o); }
S(RealizePalette) { RET_STD(1, 0); }
S(GetSystemPaletteEntries) { RET_STD(4, 0); }
S(SetDeviceGammaRamp) { RET_STD(2, 1); }
S(GetDeviceGammaRamp) { uint16_t *r = GP(ARG(1)); for (int k = 0; k < 3; k++) for (int i = 0; i < 256; i++) r[k * 256 + i] = (uint16_t)(i * 257); RET_STD(2, 1); }
/* pixel formats: OpenGL is not offered */
S(ChoosePixelFormat) { RET_STD(2, 0); }
S(SetPixelFormat) { RET_STD(3, 0); }
S(DescribePixelFormat) { RET_STD(4, 0); }
S(SwapBuffers) { RET_STD(1, 1); }

const ShimEnt shims_win_gdi[] = {
    E(GetStockObject), E(CreateCompatibleDC), E(CreateDCA), E(CreateDCW), E(DeleteDC), E(GetDeviceCaps), E(SetMapMode),
    E(GetMapMode), E(SetViewportOrgEx), E(SetStretchBltMode), E(SetBkColor), E(GetBkColor), E(SetTextColor), E(GetTextColor),
    E(SetBkMode), E(GetBkMode), E(SetTextAlign), E(GetTextAlign), E(SetDCBrushColor), E(SetDCPenColor), E(SetROP2), E(MoveToEx),
    E(GdiFlush), E(SaveDC), E(RestoreDC),
    E(LineTo), E(Rectangle), E(Polyline), E(Polygon), E(SetPixel), E(SetPixelV), E(GetPixel), E(PatBlt), E(BitBlt), E(StretchBlt),
    E(CreateDIBSection), E(CreateCompatibleBitmap), E(CreateBitmap), E(SetDIBits), E(GetDIBits), E(StretchDIBits),
    E(SetDIBitsToDevice),
    E(CreateSolidBrush), E(CreateHatchBrush), E(CreatePen), E(CreateRectRgn), E(SetRectRgn), E(SelectClipRgn), E(IntersectClipRect),
    E(SelectObject), E(GetCurrentObject), E(DeleteObject), E(GetObjectA), E(GetObjectW), E(GetObjectType),
    E(CreateFontA), E(CreateFontW), E(CreateFontIndirectA), E(CreateFontIndirectW), E(AddFontMemResourceEx),
    E(RemoveFontMemResourceEx), E(AddFontResourceA), E(AddFontResourceW), E(AddFontResourceExA), E(AddFontResourceExW),
    E(RemoveFontResourceA), E(RemoveFontResourceW), E(RemoveFontResourceExA),
    E(GetTextMetricsA), E(GetTextMetricsW), E(GetTextFaceA), E(GetCharABCWidthsA), E(GetCharABCWidthsW), E(GetCharWidth32A),
    E(GetCharWidth32W), E(GetCharWidthA), E(GetCharWidthW), E(GetTextExtentPoint32W), E(GetTextExtentPoint32A),
    E(GetTextExtentPointA), E(GetTextExtentPointW), E(GetGlyphOutlineA), E(GetGlyphOutlineW), E(GetFontData),
    E(GetKerningPairsA), E(GetKerningPairsW), E(ExtTextOutW), E(ExtTextOutA), E(TextOutA), E(TextOutW),
    E(CreatePalette), E(SelectPalette), E(RealizePalette), E(GetSystemPaletteEntries), E(SetDeviceGammaRamp),
    E(GetDeviceGammaRamp), E(ChoosePixelFormat), E(SetPixelFormat), E(DescribePixelFormat), E(SwapBuffers),
    { 0, 0, 0 }
};
