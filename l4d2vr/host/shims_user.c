/* USER32.dll (stdcall): windows, window classes, message queues, keyboard, cursor, displays,
 * clipboard and the small helpers.
 * There is no real Win32 window: the platform layer (PC window / Quest OpenXR session) owns the
 * display. Windows are records here; their window procedures are called with guest_call, and
 * each guest thread has its own message queue. The keyboard (platform + L4D2_INPUT script) turns
 * into WM_KEYDOWN/UP messages for the focus window. */
#include "shims_win_common.h"
#include <time.h>
#include <ctype.h>
#include <strings.h>

#define S(name) static void shim_USER32_##name(Cpu *c)
#define E(name) { "USER32", #name, shim_USER32_##name }

uint32_t g_screen_w = 1280, g_screen_h = 720;
int g_cursor_hidden;                 /* the game hid the cursor (in play): platform_mouse recentres it */
volatile unsigned long long g_cursor_polled;   /* last frame the game asked GetCursorPos (menus) */
extern volatile unsigned long long g_frames;

uint32_t gdi_window_dc(uint32_t hwnd);
void gdi_release_dc(uint32_t hdc);
int gdi_fill_rect(uint32_t hdc, int l, int t, int r, int b, uint32_t hbrush);
int gdi_draw_text(uint32_t hdc, const gwchar *s, int n, uint32_t rect, uint32_t fmt);
uint32_t gdi_dib_from_packed(uint32_t bmi);
int script_cursor(int32_t *x, int32_t *y);   /* L4D2_INPUT move=x,y (input_script.c) */
int platform_cursor(int32_t *x, int32_t *y, int32_t sw, int32_t sh);
void platform_keys(uint8_t dik[256]);
void script_keys(uint8_t dik[256]);

#define WM_NULL 0x00
#define WM_CREATE 0x01
#define WM_DESTROY 0x02
#define WM_MOVE 0x03
#define WM_SIZE 0x05
#define WM_ACTIVATE 0x06
#define WM_SETFOCUS 0x07
#define WM_KILLFOCUS 0x08
#define WM_SETTEXT 0x0C
#define WM_GETTEXT 0x0D
#define WM_GETTEXTLENGTH 0x0E
#define WM_PAINT 0x0F
#define WM_CLOSE 0x10
#define WM_QUIT 0x12
#define WM_ERASEBKGND 0x14
#define WM_SHOWWINDOW 0x18
#define WM_ACTIVATEAPP 0x1C
#define WM_SETCURSOR 0x20
#define WM_MOUSEACTIVATE 0x21
#define WM_GETMINMAXINFO 0x24
#define WM_WINDOWPOSCHANGING 0x46
#define WM_WINDOWPOSCHANGED 0x47
#define WM_STYLECHANGING 0x7C
#define WM_STYLECHANGED 0x7D
#define WM_NCCREATE 0x81
#define WM_NCDESTROY 0x82
#define WM_NCCALCSIZE 0x83
#define WM_NCHITTEST 0x84
#define WM_NCACTIVATE 0x86
#define WM_KEYDOWN 0x100
#define WM_KEYUP 0x101
#define WM_CHAR 0x102
#define WM_SYSKEYDOWN 0x104
#define WM_SYSKEYUP 0x105
#define WM_SYSCHAR 0x106
#define WM_SYSCOMMAND 0x112
#define WM_TIMER 0x113
#define WM_MOUSEMOVE 0x200

/* ================= classes ================= */
typedef struct {
    int used; char name[128]; uint16_t atom;
    uint32_t proc, style, cls_extra, wnd_extra, inst, icon, cursor, brush, icon_sm; int unicode;
    uint8_t extra[64];
} WClass;
#define MAXCLS 128
static WClass classes[MAXCLS];
static pthread_mutex_t user_mx = PTHREAD_MUTEX_INITIALIZER;
static uint16_t next_atom = 0xC001;

/* ================= windows ================= */
typedef struct {
    int used; uint32_t hwnd;
    int cls; uint32_t proc; int unicode;
    uint32_t style, exstyle, parent, owner, id, inst, userdata;
    int32_t x, y, w, h;                  /* window rect: screen (top level) or parent client coordinates */
    int visible, enabled, minimized, maximized, invalid, destroying;
    uint32_t tid;
    char title[256];
    uint8_t extra[128];
} Win;
#define MAXWIN 512
static Win wins[MAXWIN];
static uint32_t active_hwnd, focus_hwnd, capture_hwnd, fg_hwnd;
#define HWND_DESKTOP_ 0x00010010u
#define HWND_SHELL_ 0x00010012u
static uint32_t hwnd_of(int i) { return 0x00020001u + 2u * (uint32_t)i; }
static Win *win(uint32_t h) {
    if (h < 0x00020001u || !(h & 1)) return 0;
    uint32_t i = (h - 0x00020001u) / 2;
    if (i >= MAXWIN || !wins[i].used) return 0;
    return &wins[i];
}
static int is_top(Win *w) { return !(w->style & 0x40000000u); }       /* not WS_CHILD */
/* non-client insets of a window style (Windows 10 metrics) */
static void nc_insets(uint32_t style, uint32_t ex, int menu, int32_t *l, int32_t *t, int32_t *r, int32_t *b) {
    int32_t e = 0;
    if (style & 0x00040000u) e = 8;                                   /* WS_THICKFRAME (with padding) */
    else if (style & 0x00400000u) e = 3;                              /* WS_DLGFRAME */
    else if (style & 0x00800000u) e = 1;                              /* WS_BORDER */
    if (ex & 0x200) e += 2;                                           /* WS_EX_CLIENTEDGE */
    *l = *r = *b = e; *t = e;
    if ((style & 0x00C00000u) == 0x00C00000u) *t += 23;               /* WS_CAPTION */
    if (menu) *t += 20;
}
static void client_size(Win *w, int32_t *cw, int32_t *ch) {
    int32_t l, t, r, b; nc_insets(w->style, w->exstyle, 0, &l, &t, &r, &b);
    *cw = w->w - l - r; *ch = w->h - t - b;
    if (*cw < 0) *cw = 0; if (*ch < 0) *ch = 0;
}
/* the screen position of a window's client origin */
static void client_origin(Win *w, int32_t *x, int32_t *y) {
    int32_t l, t, r, b; nc_insets(w->style, w->exstyle, 0, &l, &t, &r, &b);
    int32_t px = 0, py = 0;
    Win *p = is_top(w) ? 0 : win(w->parent);
    if (p) client_origin(p, &px, &py);
    *x = px + w->x + l; *y = py + w->y + t;
}

/* ================= message queues (one per guest thread) ================= */
typedef struct { uint32_t hwnd, msg, wp, lp, time, x, y; } Msg;
typedef struct { uint32_t hwnd, id, ms, proc; uint64_t due; } Timer;
typedef struct Queue {
    uint32_t tid;
    Msg q[2048]; int qh, qn;
    int quit; uint32_t quit_code;
    Timer timers[64]; int ntimers;
    pthread_cond_t cv;
    struct Queue *next;
} Queue;
static Queue *queues;
static Queue *queue_of(uint32_t tid) {          /* user_mx held */
    for (Queue *q = queues; q; q = q->next) if (q->tid == tid) return q;
    Queue *q = calloc(1, sizeof *q); q->tid = tid; pthread_cond_init(&q->cv, 0);
    q->next = queues; queues = q;
    return q;
}
static uint32_t msg_time(void) { return (uint32_t)(host_time_ns() / 1000000ull); }
static void post_locked(Queue *q, uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp) {
    if (q->qn >= 2048) { static int said; if (said++ < 5) host_log("message queue of thread %x full: %x dropped", q->tid, msg); return; }
    Msg *m = &q->q[(q->qh + q->qn) % 2048]; q->qn++;
    m->hwnd = hwnd; m->msg = msg; m->wp = wp; m->lp = lp; m->time = msg_time(); m->x = m->y = 0;
    pthread_cond_broadcast(&q->cv);
}
int user_post_message(uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp) {
    pthread_mutex_lock(&user_mx);
    Win *w = win(hwnd);
    if (!w) { pthread_mutex_unlock(&user_mx); return 0; }
    post_locked(queue_of(w->tid), hwnd, msg, wp, lp);
    pthread_mutex_unlock(&user_mx);
    return 1;
}
int user_post_thread_message(uint32_t tid, uint32_t msg, uint32_t wp, uint32_t lp) {
    pthread_mutex_lock(&user_mx);
    post_locked(queue_of(tid), 0, msg, wp, lp);
    pthread_mutex_unlock(&user_mx);
    return 1;
}

/* ================= calling window procedures ================= */
static uint32_t def_window_proc(Cpu *c, uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp, int unicode);
static uint32_t send_msg(Cpu *c, uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp) {
    pthread_mutex_lock(&user_mx);
    Win *w = win(hwnd);
    uint32_t proc = w ? w->proc : 0; int uni = w ? w->unicode : 1;
    pthread_mutex_unlock(&user_mx);
    if (!w) return 0;
    if (!proc) return def_window_proc(c, hwnd, msg, wp, lp, uni);
    return guest_call(c, proc, 4, hwnd, msg, wp, lp);
}
/* the internal "DefWindowProc" stub address (classes without a procedure) */
static uint32_t def_proc_stub;
uint32_t user_def_proc_stub(void);
static void def_proc_shim(Cpu *c);

/* ================= window state changes ================= */
static void set_focus(Cpu *c, uint32_t hwnd) {
    uint32_t old = focus_hwnd;
    if (old == hwnd) return;
    focus_hwnd = hwnd;
    if (old && win(old)) send_msg(c, old, WM_KILLFOCUS, hwnd, 0);
    if (hwnd) send_msg(c, hwnd, WM_SETFOCUS, old, 0);
}
static void activate(Cpu *c, uint32_t hwnd) {
    uint32_t old = active_hwnd;
    if (old == hwnd) return;
    if (old && win(old)) {
        send_msg(c, old, WM_NCACTIVATE, 0, 0);
        send_msg(c, old, WM_ACTIVATE, 0, hwnd);
        if (!hwnd) send_msg(c, old, WM_ACTIVATEAPP, 0, 0);
    }
    active_hwnd = hwnd; fg_hwnd = hwnd;
    if (hwnd) {
        if (!old) send_msg(c, hwnd, WM_ACTIVATEAPP, 1, 0);
        send_msg(c, hwnd, WM_NCACTIVATE, 1, 0);
        send_msg(c, hwnd, WM_ACTIVATE, 1, old);              /* WA_ACTIVE; DefWindowProc sets the focus */
    }
}
static void send_size_move(Cpu *c, uint32_t hwnd) {
    pthread_mutex_lock(&user_mx);
    Win *w = win(hwnd);
    if (!w) { pthread_mutex_unlock(&user_mx); return; }
    int32_t cw, ch; client_size(w, &cw, &ch);
    int32_t ox, oy; client_origin(w, &ox, &oy);
    if (!is_top(w)) { Win *p = win(w->parent); int32_t px = 0, py = 0; if (p) client_origin(p, &px, &py); ox -= px; oy -= py; }
    uint32_t kind = w->minimized ? 1 : w->maximized ? 2 : 0;
    pthread_mutex_unlock(&user_mx);
    send_msg(c, hwnd, WM_SIZE, kind, (uint32_t)(ch & 0xffff) << 16 | (uint32_t)(cw & 0xffff));
    send_msg(c, hwnd, WM_MOVE, 0, (uint32_t)(oy & 0xffff) << 16 | (uint32_t)(ox & 0xffff));
}
/* SetWindowPos core. flags: SWP_NOSIZE 1, NOMOVE 2, NOZORDER 4, NOACTIVATE 0x10, SHOWWINDOW 0x40, HIDEWINDOW 0x80 */
static int set_window_pos(Cpu *c, uint32_t hwnd, uint32_t after, int32_t x, int32_t y, int32_t cx, int32_t cy, uint32_t flags) {
    Win *w = win(hwnd);
    if (!w) { g_last_error = 1400; return 0; }
    uint32_t wp = g_malloc(28);
    M4(wp) = hwnd; M4(wp + 4) = after; M4(wp + 8) = (uint32_t)x; M4(wp + 12) = (uint32_t)y; M4(wp + 16) = (uint32_t)cx; M4(wp + 20) = (uint32_t)cy; M4(wp + 24) = flags;
    send_msg(c, hwnd, WM_WINDOWPOSCHANGING, 0, wp);
    pthread_mutex_lock(&user_mx);
    w = win(hwnd);
    if (w) {
        flags = M4(wp + 24);
        if (!(flags & 2)) { w->x = (int32_t)M4(wp + 8); w->y = (int32_t)M4(wp + 12); }
        if (!(flags & 1)) { w->w = (int32_t)M4(wp + 16); w->h = (int32_t)M4(wp + 20); }
        M4(wp + 8) = (uint32_t)w->x; M4(wp + 12) = (uint32_t)w->y; M4(wp + 16) = (uint32_t)w->w; M4(wp + 20) = (uint32_t)w->h;
    }
    int show = flags & 0x40, hide = flags & 0x80;
    int was_visible = w ? w->visible : 0;
    if (w && show) w->visible = 1;
    if (w && hide) w->visible = 0;
    int top = w && is_top(w);
    pthread_mutex_unlock(&user_mx);
    if (show && !was_visible) send_msg(c, hwnd, WM_SHOWWINDOW, 1, 0);
    if (hide && was_visible) send_msg(c, hwnd, WM_SHOWWINDOW, 0, 0);
    send_msg(c, hwnd, WM_WINDOWPOSCHANGED, 0, wp);
    g_free(wp);
    if (top && !(flags & 0x10) && !hide) activate(c, hwnd);
    return 1;
}
static int show_window(Cpu *c, uint32_t hwnd, uint32_t cmd) {
    pthread_mutex_lock(&user_mx);
    Win *w = win(hwnd);
    if (!w) { pthread_mutex_unlock(&user_mx); return 0; }
    int was = w->visible, top = is_top(w);
    int min = cmd == 2 || cmd == 6 || cmd == 7 || cmd == 11, max = cmd == 3;
    int restore = cmd == 1 || cmd == 9;
    int changed_size = (min && !w->minimized) || (max && !w->maximized) || (restore && (w->minimized || w->maximized));
    if (cmd == 0) w->visible = 0; else { if (!w->visible) w->invalid = 1; w->visible = 1; }
    if (min) { w->minimized = 1; w->maximized = 0; }
    if (max) { w->maximized = 1; w->minimized = 0; w->x = -8; w->y = -8; w->w = (int32_t)g_screen_w + 16; w->h = (int32_t)g_screen_h + 16; }
    if (restore) { w->minimized = 0; w->maximized = 0; }
    int vis = w->visible;
    pthread_mutex_unlock(&user_mx);
    if (vis != was) send_msg(c, hwnd, WM_SHOWWINDOW, (uint32_t)vis, 0);
    if (changed_size) send_size_move(c, hwnd);
    int activates = cmd == 1 || cmd == 3 || cmd == 5 || cmd == 9 || cmd == 10;
    if (top && vis && activates && !min) activate(c, hwnd);
    if (cmd == 0 && hwnd == active_hwnd) activate(c, 0);
    return was;
}

/* ================= DefWindowProc ================= */
static void win_destroy(Cpu *c, uint32_t hwnd);
static uint32_t text_into(uint32_t buf, uint32_t cap, const char *utf8, int unicode) {
    if (!cap || !buf) return 0;
    if (unicode) { utf8_to_gw(utf8, GP(buf), cap); return (uint32_t)gw_len(GP(buf)); }
    win_utf8_to_ansi(utf8, GP(buf), cap); return (uint32_t)strlen(GP(buf));
}
static uint32_t def_window_proc(Cpu *c, uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp, int unicode) {
    switch (msg) {
    case WM_NCCREATE: {
        /* the window title from CREATESTRUCT */
        uint32_t name = lp ? M4(lp + 36) : 0;
        if (name && name >= 0x10000) {
            pthread_mutex_lock(&user_mx); Win *w = win(hwnd);
            if (w) { if (unicode) gw_to_utf8(GP(name), w->title, sizeof w->title); else win_ansi_to_utf8(GP(name), w->title, sizeof w->title); }
            pthread_mutex_unlock(&user_mx);
        }
        return 1;
    }
    case WM_CLOSE: win_destroy(c, hwnd); return 0;
    case WM_PAINT: { pthread_mutex_lock(&user_mx); Win *w = win(hwnd); if (w) w->invalid = 0; pthread_mutex_unlock(&user_mx); return 0; }
    case WM_ERASEBKGND: return 1;
    case WM_SETTEXT: {
        pthread_mutex_lock(&user_mx); Win *w = win(hwnd);
        if (w) { if (!lp) w->title[0] = 0; else if (unicode) gw_to_utf8(GP(lp), w->title, sizeof w->title); else win_ansi_to_utf8(GP(lp), w->title, sizeof w->title); }
        pthread_mutex_unlock(&user_mx);
        return 1;
    }
    case WM_GETTEXT: {
        char t[256] = ""; pthread_mutex_lock(&user_mx); Win *w = win(hwnd); if (w) snprintf(t, sizeof t, "%s", w->title); pthread_mutex_unlock(&user_mx);
        return text_into(lp, wp, t, unicode);
    }
    case WM_GETTEXTLENGTH: {
        char t[256] = ""; pthread_mutex_lock(&user_mx); Win *w = win(hwnd); if (w) snprintf(t, sizeof t, "%s", w->title); pthread_mutex_unlock(&user_mx);
        if (unicode) { gwchar g[256]; utf8_to_gw(t, g, 256); return (uint32_t)gw_len(g); }
        char a[256]; win_utf8_to_ansi(t, a, sizeof a); return (uint32_t)strlen(a);
    }
    case WM_WINDOWPOSCHANGED: {
        uint32_t f = M4(lp + 24);
        if ((f & 3) != 3) send_size_move(c, hwnd);
        return 0;
    }
    case WM_ACTIVATE: if ((wp & 0xffff) && !(wp >> 16)) set_focus(c, hwnd); return 0;
    case WM_SYSCOMMAND:
        if ((wp & 0xFFF0) == 0xF060) send_msg(c, hwnd, WM_CLOSE, 0, 0);       /* SC_CLOSE */
        else if ((wp & 0xFFF0) == 0xF020) show_window(c, hwnd, 6);             /* SC_MINIMIZE */
        else if ((wp & 0xFFF0) == 0xF030) show_window(c, hwnd, 3);             /* SC_MAXIMIZE */
        else if ((wp & 0xFFF0) == 0xF120) show_window(c, hwnd, 9);             /* SC_RESTORE */
        return 0;
    case WM_SYSKEYDOWN:
        if (wp == 0x73 && (lp & (1u << 29))) send_msg(c, hwnd, WM_SYSCOMMAND, 0xF060, 0);   /* Alt+F4 */
        return 0;
    case WM_NCHITTEST: return 1;                                                /* HTCLIENT */
    case WM_MOUSEACTIVATE: return 1;                                            /* MA_ACTIVATE */
    case WM_NCACTIVATE: return 1;
    case 0x11: return 1;                                                        /* WM_QUERYENDSESSION */
    case 0x3B: return 1;                                                        /* WM_QUERYOPEN */
    default: return 0;
    }
}
static void def_proc_shim(Cpu *c) { RET_STD(4, def_window_proc(c, ARG(0), ARG(1), ARG(2), ARG(3), 1)); }
S(DefWindowProcW) { RET_STD(4, def_window_proc(c, ARG(0), ARG(1), ARG(2), ARG(3), 1)); }
S(DefWindowProcA) { RET_STD(4, def_window_proc(c, ARG(0), ARG(1), ARG(2), ARG(3), 0)); }
S(CallWindowProcA) { RET_STD(5, ARG(0) ? guest_call(c, ARG(0), 4, ARG(1), ARG(2), ARG(3), ARG(4)) : 0); }
S(CallWindowProcW) { RET_STD(5, ARG(0) ? guest_call(c, ARG(0), 4, ARG(1), ARG(2), ARG(3), ARG(4)) : 0); }

/* ================= class registration ================= */
static void cls_name(uint32_t g, int wide, char *out, size_t cap) {
    if (g < 0x10000) { snprintf(out, cap, "#%u", g); return; }
    if (wide) gw_to_utf8(GP(g), out, cap); else win_ansi_to_utf8(GP(g), out, cap);
}
static int cls_find(const char *name) {
    for (int i = 0; i < MAXCLS; i++) {
        if (!classes[i].used) continue;
        if (!strcasecmp(classes[i].name, name)) return i;
        if (name[0] == '#' && (unsigned)atoi(name + 1) == classes[i].atom) return i;
    }
    return -1;
}
static uint32_t register_class(uint32_t wc, int ex, int wide) {
    uint32_t b = ex ? wc + 4 : wc;
    char name[128]; cls_name(M4(b + 36), wide, name, sizeof name);
    pthread_mutex_lock(&user_mx);
    if (cls_find(name) >= 0) { pthread_mutex_unlock(&user_mx); g_last_error = 1410; return 0; }
    int k = -1; for (int i = 0; i < MAXCLS; i++) if (!classes[i].used) { k = i; break; }
    if (k < 0) { pthread_mutex_unlock(&user_mx); g_last_error = 8; return 0; }
    WClass *cl = &classes[k]; memset(cl, 0, sizeof *cl);
    cl->used = 1; snprintf(cl->name, sizeof cl->name, "%s", name); cl->atom = next_atom++;
    cl->style = M4(b); cl->proc = M4(b + 4); cl->cls_extra = M4(b + 8); cl->wnd_extra = M4(b + 12); cl->inst = M4(b + 16);
    cl->icon = M4(b + 20); cl->cursor = M4(b + 24); cl->brush = M4(b + 28); cl->icon_sm = ex ? M4(wc + 44) : 0; cl->unicode = wide;
    uint16_t atom = cl->atom;
    pthread_mutex_unlock(&user_mx);
    host_log("RegisterClass%s%s(\"%s\") -> %04x, proc %08x", ex ? "Ex" : "", wide ? "W" : "A", name, atom, M4(b + 4));
    return atom;
}
S(RegisterClassA) { RET_STD(1, register_class(ARG(0), 0, 0)); }
S(RegisterClassW) { RET_STD(1, register_class(ARG(0), 0, 1)); }
S(RegisterClassExA) { RET_STD(1, register_class(ARG(0), 1, 0)); }
S(RegisterClassExW) { RET_STD(1, register_class(ARG(0), 1, 1)); }
static int unregister_class(uint32_t g, int wide) {
    char name[128]; cls_name(g, wide, name, sizeof name);
    pthread_mutex_lock(&user_mx);
    int k = cls_find(name);
    if (k >= 0) for (int i = 0; i < MAXWIN; i++) if (wins[i].used && wins[i].cls == k) k = -2;
    if (k >= 0) classes[k].used = 0;
    pthread_mutex_unlock(&user_mx);
    if (k == -1) { g_last_error = 1411; return 0; }
    if (k == -2) { g_last_error = 1412; return 0; }
    return 1;
}
S(UnregisterClassA) { RET_STD(2, unregister_class(ARG(0), 0)); }
S(UnregisterClassW) { RET_STD(2, unregister_class(ARG(0), 1)); }
static int class_info(uint32_t name, uint32_t out, int ex, int wide) {
    char n[128]; cls_name(name, wide, n, sizeof n);
    pthread_mutex_lock(&user_mx);
    int k = cls_find(n);
    if (k < 0) { pthread_mutex_unlock(&user_mx); g_last_error = 1411; return 0; }
    WClass *cl = &classes[k]; uint32_t b = ex ? out + 4 : out;
    M4(b) = cl->style; M4(b + 4) = cl->proc; M4(b + 8) = cl->cls_extra; M4(b + 12) = cl->wnd_extra; M4(b + 16) = cl->inst;
    M4(b + 20) = cl->icon; M4(b + 24) = cl->cursor; M4(b + 28) = cl->brush; M4(b + 32) = 0; M4(b + 36) = name;
    if (ex) M4(out + 44) = cl->icon_sm;
    uint32_t atom = cl->atom;
    pthread_mutex_unlock(&user_mx);
    return (int)atom;
}
S(GetClassInfoA) { RET_STD(3, class_info(ARG(1), ARG(2), 0, 0) != 0); }
S(GetClassInfoW) { RET_STD(3, class_info(ARG(1), ARG(2), 0, 1) != 0); }
S(GetClassInfoExA) { RET_STD(3, (uint32_t)class_info(ARG(1), ARG(2), 1, 0)); }
S(GetClassInfoExW) { RET_STD(3, (uint32_t)class_info(ARG(1), ARG(2), 1, 1)); }

/* ================= CreateWindowEx ================= */
static uint32_t create_window(Cpu *c, uint32_t ex, uint32_t cls, uint32_t title, uint32_t style, int32_t x, int32_t y,
                              int32_t cw, int32_t ch, uint32_t parent, uint32_t menu, uint32_t inst, uint32_t param, int wide) {
    char cname[128]; cls_name(cls, wide, cname, sizeof cname);
    pthread_mutex_lock(&user_mx);
    int k = cls_find(cname);
    if (k < 0) {
        /* system classes (BUTTON, STATIC, EDIT, #32770 ...): plain windows with DefWindowProc */
        static const char *const sys[] = { "BUTTON", "STATIC", "EDIT", "LISTBOX", "COMBOBOX", "SCROLLBAR", "#32770", "MDICLIENT", "RichEdit20A", "RichEdit20W", "msctls_progress32", "SysListView32", "Message" };
        int known = 0; for (size_t i = 0; i < sizeof sys / sizeof sys[0]; i++) if (!strcasecmp(cname, sys[i])) known = 1;
        if (!known) { pthread_mutex_unlock(&user_mx); host_log("CreateWindowEx: class \"%s\" not registered", cname); g_last_error = 1407; return 0; }
        for (int i = 0; i < MAXCLS; i++) if (!classes[i].used) { k = i; break; }
        if (k < 0) { pthread_mutex_unlock(&user_mx); g_last_error = 8; return 0; }
        memset(&classes[k], 0, sizeof classes[k]); classes[k].used = 1; snprintf(classes[k].name, sizeof classes[k].name, "%s", cname);
        classes[k].atom = next_atom++; classes[k].unicode = 1;
    }
    int i = -1; for (int j = 0; j < MAXWIN; j++) if (!wins[j].used) { i = j; break; }
    if (i < 0) { pthread_mutex_unlock(&user_mx); g_last_error = 1158; return 0; }
    Win *w = &wins[i]; memset(w, 0, sizeof *w);
    w->used = 1; w->hwnd = hwnd_of(i); w->cls = k; w->proc = classes[k].proc; w->unicode = classes[k].proc ? classes[k].unicode : wide;
    w->style = style & ~0x10000000u; w->exstyle = ex; w->inst = inst; w->tid = win_tid(c); w->enabled = !(style & 0x08000000u);
    if (style & 0x40000000u) { w->parent = parent; w->id = menu; } else { w->owner = parent; }
    if ((uint32_t)x == 0x80000000u) { x = 0; y = 0; }
    if ((uint32_t)cw == 0x80000000u) { cw = (int32_t)g_screen_w; ch = (int32_t)g_screen_h; }
    w->x = x; w->y = y; w->w = cw; w->h = ch;
    uint32_t hwnd = w->hwnd;
    pthread_mutex_unlock(&user_mx);
    host_log("CreateWindowEx%s(\"%s\", style %08x ex %08x, %d,%d %dx%d, parent %08x) -> %08x", wide ? "W" : "A", cname, style, ex, x, y, cw, ch, parent, hwnd);
    /* MINMAXINFO, then the creation messages */
    uint32_t mmi = g_malloc(40); memset(GP(mmi), 0, 40);
    M4(mmi + 8) = g_screen_w; M4(mmi + 12) = g_screen_h; M4(mmi + 24) = 136; M4(mmi + 28) = 39; M4(mmi + 32) = g_screen_w + 16; M4(mmi + 36) = g_screen_h + 16;
    send_msg(c, hwnd, WM_GETMINMAXINFO, 0, mmi);
    g_free(mmi);
    uint32_t cs = g_malloc(48);
    M4(cs) = param; M4(cs + 4) = inst; M4(cs + 8) = menu; M4(cs + 12) = parent; M4(cs + 16) = (uint32_t)ch; M4(cs + 20) = (uint32_t)cw;
    M4(cs + 24) = (uint32_t)y; M4(cs + 28) = (uint32_t)x; M4(cs + 32) = style; M4(cs + 36) = title; M4(cs + 40) = cls; M4(cs + 44) = ex;
    if (!send_msg(c, hwnd, WM_NCCREATE, 0, cs)) {
        host_log("CreateWindowEx: WM_NCCREATE refused");
        pthread_mutex_lock(&user_mx); Win *ww = win(hwnd); if (ww) ww->used = 0; pthread_mutex_unlock(&user_mx);
        g_free(cs); return 0;
    }
    uint32_t rc = g_malloc(16); M4(rc) = (uint32_t)x; M4(rc + 4) = (uint32_t)y; M4(rc + 8) = (uint32_t)(x + cw); M4(rc + 12) = (uint32_t)(y + ch);
    send_msg(c, hwnd, WM_NCCALCSIZE, 0, rc); g_free(rc);
    if (send_msg(c, hwnd, WM_CREATE, 0, cs) == 0xffffffffu) {
        host_log("CreateWindowEx: WM_CREATE failed");
        g_free(cs); win_destroy(c, hwnd); return 0;
    }
    g_free(cs);
    send_size_move(c, hwnd);
    if (style & 0x10000000u) show_window(c, hwnd, 5);                /* WS_VISIBLE */
    return hwnd;
}
S(CreateWindowExA) { RET_STD(12, create_window(c, ARG(0), ARG(1), ARG(2), ARG(3), (int32_t)ARG(4), (int32_t)ARG(5), (int32_t)ARG(6), (int32_t)ARG(7), ARG(8), ARG(9), ARG(10), ARG(11), 0)); }
S(CreateWindowExW) { RET_STD(12, create_window(c, ARG(0), ARG(1), ARG(2), ARG(3), (int32_t)ARG(4), (int32_t)ARG(5), (int32_t)ARG(6), (int32_t)ARG(7), ARG(8), ARG(9), ARG(10), ARG(11), 1)); }
static void win_destroy(Cpu *c, uint32_t hwnd) {
    pthread_mutex_lock(&user_mx);
    Win *w = win(hwnd);
    if (!w || w->destroying) { pthread_mutex_unlock(&user_mx); return; }
    w->destroying = 1;
    int vis = w->visible;
    uint32_t kids[MAXWIN]; int nk = 0;
    for (int i = 0; i < MAXWIN; i++) if (wins[i].used && (wins[i].parent == hwnd || wins[i].owner == hwnd)) kids[nk++] = wins[i].hwnd;
    pthread_mutex_unlock(&user_mx);
    if (vis) send_msg(c, hwnd, WM_SHOWWINDOW, 0, 0);
    if (hwnd == active_hwnd) activate(c, 0);
    if (hwnd == focus_hwnd) focus_hwnd = 0;
    if (hwnd == capture_hwnd) capture_hwnd = 0;
    send_msg(c, hwnd, WM_DESTROY, 0, 0);
    for (int i = 0; i < nk; i++) win_destroy(c, kids[i]);
    send_msg(c, hwnd, WM_NCDESTROY, 0, 0);
    pthread_mutex_lock(&user_mx);
    w = win(hwnd); if (w) w->used = 0;
    /* drop its queued messages and timers */
    for (Queue *q = queues; q; q = q->next) {
        for (int i = 0; i < q->qn; i++) if (q->q[(q->qh + i) % 2048].hwnd == hwnd) q->q[(q->qh + i) % 2048].msg = WM_NULL | 0x80000000u;
        for (int i = 0; i < q->ntimers; i++) if (q->timers[i].hwnd == hwnd) q->timers[i--] = q->timers[--q->ntimers];
    }
    pthread_mutex_unlock(&user_mx);
    host_log("window %08x destroyed", hwnd);
}
S(DestroyWindow) { if (!win(ARG(0))) { g_last_error = 1400; RET_STD(1, 0); } win_destroy(c, ARG(0)); RET_STD(1, 1); }
S(ShowWindow) { RET_STD(2, (uint32_t)show_window(c, ARG(0), ARG(1))); }
S(UpdateWindow) {
    Win *w = win(ARG(0)); if (!w) RET_STD(1, 0);
    if (w->invalid && w->visible) send_msg(c, ARG(0), WM_PAINT, 0, 0);
    RET_STD(1, 1);
}
S(SetWindowPos) { RET_STD(7, set_window_pos(c, ARG(0), ARG(1), (int32_t)ARG(2), (int32_t)ARG(3), (int32_t)ARG(4), (int32_t)ARG(5), ARG(6))); }
S(MoveWindow) { RET_STD(6, set_window_pos(c, ARG(0), 0, (int32_t)ARG(1), (int32_t)ARG(2), (int32_t)ARG(3), (int32_t)ARG(4), 0x14)); }
S(BringWindowToTop) { if (!win(ARG(0))) RET_STD(1, 0); activate(c, ARG(0)); RET_STD(1, 1); }
S(SetForegroundWindow) { Win *w = win(ARG(0)); if (!w) RET_STD(1, 0); if (is_top(w)) activate(c, ARG(0)); RET_STD(1, 1); }
S(GetForegroundWindow) { RET_STD(0, fg_hwnd); }
S(SetActiveWindow) { uint32_t old = active_hwnd; Win *w = win(ARG(0)); if (ARG(0) && !w) RET_STD(1, 0); activate(c, ARG(0)); RET_STD(1, old); }
S(GetActiveWindow) { RET_STD(0, active_hwnd); }
S(SetFocus) { uint32_t old = focus_hwnd; if (ARG(0) && !win(ARG(0))) RET_STD(1, 0); set_focus(c, ARG(0)); RET_STD(1, old); }
S(GetFocus) { RET_STD(0, focus_hwnd); }
S(SetCapture) { uint32_t old = capture_hwnd; capture_hwnd = ARG(0); RET_STD(1, old); }
S(GetCapture) { RET_STD(0, capture_hwnd); }
S(ReleaseCapture) { capture_hwnd = 0; RET_STD(0, 1); }
S(EnableWindow) { Win *w = win(ARG(0)); if (!w) RET_STD(2, 0); int was = !w->enabled; w->enabled = ARG(1) != 0; RET_STD(2, (uint32_t)was); }
S(IsWindow) { RET_STD(1, win(ARG(0)) != 0 || ARG(0) == HWND_DESKTOP_); }
S(IsWindowEnabled) { Win *w = win(ARG(0)); RET_STD(1, w ? (uint32_t)w->enabled : 0); }
S(IsWindowUnicode) { Win *w = win(ARG(0)); RET_STD(1, w ? (uint32_t)w->unicode : 0); }
S(IsWindowVisible) {
    Win *w = win(ARG(0));
    while (w && w->visible && !is_top(w)) w = win(w->parent);
    RET_STD(1, w ? (uint32_t)w->visible : 0);
}
S(IsIconic) { Win *w = win(ARG(0)); RET_STD(1, w ? (uint32_t)w->minimized : 0); }
S(IsZoomed) { Win *w = win(ARG(0)); RET_STD(1, w ? (uint32_t)w->maximized : 0); }
S(FlashWindow) { RET_STD(2, 0); }
S(FlashWindowEx) { RET_STD(1, 0); }
S(GetDesktopWindow) { RET_STD(0, HWND_DESKTOP_); }
S(GetShellWindow) { RET_STD(0, HWND_SHELL_); }
S(GetParent) { Win *w = win(ARG(0)); RET_STD(1, w ? (is_top(w) ? w->owner : w->parent) : 0); }
S(GetAncestor) {
    Win *w = win(ARG(0)); if (!w) RET_STD(2, 0);
    if (ARG(1) == 1) RET_STD(2, is_top(w) ? HWND_DESKTOP_ : w->parent);         /* GA_PARENT */
    while (!is_top(w) && win(w->parent)) w = win(w->parent);                     /* GA_ROOT(OWNER) */
    if (ARG(1) == 3) while (w->owner && win(w->owner)) w = win(w->owner);
    RET_STD(2, w->hwnd);
}
S(IsChild) {
    Win *w = win(ARG(1));
    while (w && !is_top(w)) { if (w->parent == ARG(0)) RET_STD(2, 1); w = win(w->parent); }
    RET_STD(2, 0);
}
/* windows in creation order; a parent's children are the windows whose parent it is */
static int list_children(uint32_t parent, uint32_t *out, int max) {
    int n = 0;
    pthread_mutex_lock(&user_mx);
    for (int i = 0; i < MAXWIN && n < max; i++) {
        if (!wins[i].used || wins[i].destroying) continue;
        int top = is_top(&wins[i]);
        if ((parent == 0 || parent == HWND_DESKTOP_) ? top : (!top && wins[i].parent == parent)) out[n++] = wins[i].hwnd;
    }
    pthread_mutex_unlock(&user_mx);
    return n;
}
S(GetTopWindow) { uint32_t l[MAXWIN]; int n = list_children(ARG(0), l, MAXWIN); RET_STD(1, n ? l[0] : 0); }
/* GetWindow(hwnd, cmd): GW_HWNDFIRST 0, LAST 1, NEXT 2, PREV 3, OWNER 4, CHILD 5 */
S(GetWindow) {
    Win *w = win(ARG(0)); uint32_t cmd = ARG(1);
    if (!w) RET_STD(2, 0);
    if (cmd == 4) RET_STD(2, w->owner);
    uint32_t l[MAXWIN]; int n;
    if (cmd == 5) { n = list_children(ARG(0), l, MAXWIN); RET_STD(2, n ? l[0] : 0); }
    n = list_children(is_top(w) ? 0 : w->parent, l, MAXWIN);
    int at = -1; for (int i = 0; i < n; i++) if (l[i] == ARG(0)) at = i;
    switch (cmd) {
    case 0: RET_STD(2, n ? l[0] : 0);
    case 1: RET_STD(2, n ? l[n - 1] : 0);
    case 2: RET_STD(2, at >= 0 && at + 1 < n ? l[at + 1] : 0);
    case 3: RET_STD(2, at > 0 ? l[at - 1] : 0);
    }
    RET_STD(2, 0);
}
S(EnumWindows) {
    uint32_t l[MAXWIN]; int n = list_children(0, l, MAXWIN);
    for (int i = 0; i < n; i++) if (win(l[i]) && !guest_call(c, ARG(0), 2, l[i], ARG(1))) break;
    RET_STD(2, 1);
}
static int enum_children(Cpu *c, uint32_t parent, uint32_t proc, uint32_t lp) {
    uint32_t l[MAXWIN]; int n = list_children(parent, l, MAXWIN);
    for (int i = 0; i < n; i++) {
        if (!win(l[i])) continue;
        if (!guest_call(c, proc, 2, l[i], lp)) return 0;
        if (!enum_children(c, l[i], proc, lp)) return 0;
    }
    return 1;
}
S(EnumChildWindows) { enum_children(c, ARG(0), ARG(1), ARG(2)); RET_STD(3, 1); }
S(EnumThreadWindows) {
    uint32_t l[MAXWIN]; int n = list_children(0, l, MAXWIN);
    for (int i = 0; i < n; i++) { Win *w = win(l[i]); if (w && w->tid == ARG(0) && !guest_call(c, ARG(1), 2, l[i], ARG(2))) break; }
    RET_STD(3, 1);
}
static uint32_t find_window(uint32_t cls, uint32_t title, int wide) {
    char cn[128] = "", tn[256] = "";
    if (cls) cls_name(cls, wide, cn, sizeof cn);
    if (title) { if (wide) gw_to_utf8(GP(title), tn, sizeof tn); else win_ansi_to_utf8(GP(title), tn, sizeof tn); }
    uint32_t r = 0;
    pthread_mutex_lock(&user_mx);
    int k = cls ? cls_find(cn) : -1;
    for (int i = 0; i < MAXWIN && !r; i++) {
        Win *w = &wins[i];
        if (!w->used || !is_top(w)) continue;
        if (cls && w->cls != k) continue;
        if (title && strcmp(w->title, tn)) continue;
        r = w->hwnd;
    }
    pthread_mutex_unlock(&user_mx);
    return r;
}
S(FindWindowA) { RET_STD(2, find_window(ARG(0), ARG(1), 0)); }
S(FindWindowW) { RET_STD(2, find_window(ARG(0), ARG(1), 1)); }
S(FindWindowExA) { RET_STD(4, find_window(ARG(2), ARG(3), 0)); }
S(FindWindowExW) { RET_STD(4, find_window(ARG(2), ARG(3), 1)); }
S(GetClassNameW) {
    Win *w = win(ARG(0)); if (!w || !ARG(2)) RET_STD(3, 0);
    utf8_to_gw(classes[w->cls].name, GP(ARG(1)), ARG(2));
    RET_STD(3, (uint32_t)gw_len(GP(ARG(1))));
}
S(GetClassNameA) {
    Win *w = win(ARG(0)); if (!w || !ARG(2)) RET_STD(3, 0);
    win_utf8_to_ansi(classes[w->cls].name, GP(ARG(1)), ARG(2));
    RET_STD(3, (uint32_t)strlen(GP(ARG(1))));
}
S(GetWindowTextW) {
    Win *w = win(ARG(0)); if (!w) RET_STD(3, 0);
    RET_STD(3, text_into(ARG(1), ARG(2), w->title, 1));
}
S(GetWindowTextA) {
    Win *w = win(ARG(0)); if (!w) RET_STD(3, 0);
    RET_STD(3, text_into(ARG(1), ARG(2), w->title, 0));
}
S(GetWindowTextLengthW) { Win *w = win(ARG(0)); if (!w) RET_STD(1, 0); gwchar g[256]; utf8_to_gw(w->title, g, 256); RET_STD(1, (uint32_t)gw_len(g)); }
/* SetWindowText sends WM_SETTEXT in the window's character set */
static int set_text(Cpu *c, uint32_t hwnd, uint32_t s, int wide) {
    Win *w = win(hwnd); if (!w) { g_last_error = 1400; return 0; }
    char t[512] = ""; if (s) { if (wide) gw_to_utf8(GP(s), t, sizeof t); else win_ansi_to_utf8(GP(s), t, sizeof t); }
    uint32_t g = 0;
    if (s && w->unicode != wide) {
        g = g_malloc(1024);
        if (w->unicode) utf8_to_gw(t, GP(g), 512); else win_utf8_to_ansi(t, GP(g), 1024);
    }
    send_msg(c, hwnd, WM_SETTEXT, 0, g ? g : s);
    if (g) g_free(g);
    return 1;
}
S(SetWindowTextA) { RET_STD(2, set_text(c, ARG(0), ARG(1), 0)); }
S(SetWindowTextW) { RET_STD(2, set_text(c, ARG(0), ARG(1), 1)); }
S(GetWindowThreadProcessId) {
    Win *w = win(ARG(0));
    if (!w) { if (ARG(0) == HWND_DESKTOP_ || ARG(0) == HWND_SHELL_) { if (ARG(1)) M4(ARG(1)) = 4; RET_STD(2, 8); } RET_STD(2, 0); }
    if (ARG(1)) M4(ARG(1)) = W_PID;
    RET_STD(2, w->tid);
}

/* ---- window longs: GWL_WNDPROC -4, HINSTANCE -6, HWNDPARENT -8, ID -12, STYLE -16, EXSTYLE -20, USERDATA -21 ---- */
static uint32_t get_long(uint32_t hwnd, int32_t idx) {
    Win *w = win(hwnd);
    if (!w) { g_last_error = 1400; return 0; }
    g_last_error = 0;
    switch (idx) {
    case -4: return w->proc ? w->proc : user_def_proc_stub();
    case -6: return w->inst;
    case -8: return is_top(w) ? w->owner : w->parent;
    case -12: return w->id;
    case -16: return w->style | (w->visible ? 0x10000000u : 0) | (w->minimized ? 0x20000000u : 0) | (w->maximized ? 0x01000000u : 0) | (w->enabled ? 0 : 0x08000000u);
    case -20: return w->exstyle;
    case -21: return w->userdata;
    }
    if (idx >= 0 && (uint32_t)idx + 4 <= sizeof w->extra) { uint32_t v; memcpy(&v, w->extra + idx, 4); return v; }
    g_last_error = 1413;
    return 0;
}
static uint32_t set_long(Cpu *c, uint32_t hwnd, int32_t idx, uint32_t v) {
    Win *w = win(hwnd);
    if (!w) { g_last_error = 1400; return 0; }
    uint32_t old = get_long(hwnd, idx);
    switch (idx) {
    case -4: w->proc = v == def_proc_stub ? 0 : v; break;
    case -6: w->inst = v; break;
    case -8: if (is_top(w)) w->owner = v; else w->parent = v; break;
    case -12: w->id = v; break;
    case -16: case -20: {
        uint32_t ss = g_malloc(8); M4(ss) = old; M4(ss + 4) = v;
        send_msg(c, hwnd, WM_STYLECHANGING, (uint32_t)idx, ss);
        v = M4(ss + 4);
        if (idx == -16) { w->style = v & ~0x31000000u & ~0x08000000u; w->visible = (v & 0x10000000u) != 0; w->enabled = !(v & 0x08000000u); }
        else w->exstyle = v;
        send_msg(c, hwnd, WM_STYLECHANGED, (uint32_t)idx, ss);
        g_free(ss);
        break;
    }
    case -21: w->userdata = v; break;
    default:
        if (idx >= 0 && (uint32_t)idx + 4 <= sizeof w->extra) memcpy(w->extra + idx, &v, 4);
        else { g_last_error = 1413; return 0; }
    }
    return old;
}
S(GetWindowLongA) { RET_STD(2, get_long(ARG(0), (int32_t)ARG(1))); }
S(GetWindowLongW) { RET_STD(2, get_long(ARG(0), (int32_t)ARG(1))); }
S(SetWindowLongA) { RET_STD(3, set_long(c, ARG(0), (int32_t)ARG(1), ARG(2))); }
S(SetWindowLongW) { RET_STD(3, set_long(c, ARG(0), (int32_t)ARG(1), ARG(2))); }
/* GetClassLong: GCL_HBRBACKGROUND -10, HCURSOR -12, HICON -14, HMODULE -16, CBWNDEXTRA -18,
 * CBCLSEXTRA -20, WNDPROC -24, STYLE -26, GCW_ATOM -32, HICONSM -34 */
static uint32_t class_long(uint32_t hwnd, int32_t idx, int set, uint32_t v) {
    Win *w = win(hwnd); if (!w) { g_last_error = 1400; return 0; }
    WClass *cl = &classes[w->cls];
    uint32_t *f = 0;
    switch (idx) {
    case -10: f = &cl->brush; break; case -12: f = &cl->cursor; break; case -14: f = &cl->icon; break; case -16: f = &cl->inst; break;
    case -18: f = &cl->wnd_extra; break; case -20: f = &cl->cls_extra; break; case -24: f = &cl->proc; break; case -26: f = &cl->style; break;
    case -34: f = &cl->icon_sm; break;
    case -32: return cl->atom;
    default:
        if (idx >= 0 && (uint32_t)idx + 4 <= sizeof cl->extra) { uint32_t o; memcpy(&o, cl->extra + idx, 4); if (set) memcpy(cl->extra + idx, &v, 4); return o; }
        return 0;
    }
    uint32_t o = *f; if (set) *f = v;
    return o;
}
S(GetClassLongA) { RET_STD(2, class_long(ARG(0), (int32_t)ARG(1), 0, 0)); }
S(GetClassLongW) { RET_STD(2, class_long(ARG(0), (int32_t)ARG(1), 0, 0)); }
S(SetClassLongA) { RET_STD(3, class_long(ARG(0), (int32_t)ARG(1), 1, ARG(2))); }
S(SetClassLongW) { RET_STD(3, class_long(ARG(0), (int32_t)ARG(1), 1, ARG(2))); }
static uint32_t props_dummy;
S(SetPropA) { props_dummy = ARG(2); RET_STD(3, 1); }
S(GetPropA) { RET_STD(2, 0); }
S(RemovePropA) { RET_STD(2, 0); }

/* ================= rectangles and coordinates ================= */
static void put_rect(uint32_t o, int32_t l, int32_t t, int32_t r, int32_t b) { M4(o) = (uint32_t)l; M4(o + 4) = (uint32_t)t; M4(o + 8) = (uint32_t)r; M4(o + 12) = (uint32_t)b; }
S(GetClientRect) {
    Win *w = win(ARG(0));
    if (!w) { if (ARG(0) == HWND_DESKTOP_) { put_rect(ARG(1), 0, 0, (int32_t)g_screen_w, (int32_t)g_screen_h); RET_STD(2, 1); } g_last_error = 1400; RET_STD(2, 0); }
    int32_t cw, ch; client_size(w, &cw, &ch);
    put_rect(ARG(1), 0, 0, cw, ch);
    RET_STD(2, 1);
}
S(GetWindowRect) {
    Win *w = win(ARG(0));
    if (!w) { if (ARG(0) == HWND_DESKTOP_) { put_rect(ARG(1), 0, 0, (int32_t)g_screen_w, (int32_t)g_screen_h); RET_STD(2, 1); } g_last_error = 1400; RET_STD(2, 0); }
    int32_t px = 0, py = 0;
    if (!is_top(w)) { Win *p = win(w->parent); if (p) client_origin(p, &px, &py); }
    put_rect(ARG(1), px + w->x, py + w->y, px + w->x + w->w, py + w->y + w->h);
    RET_STD(2, 1);
}
/* WINDOWINFO: cbSize, rcWindow, rcClient, dwStyle, dwExStyle, dwWindowStatus, borders, atom, version */
S(GetWindowInfo) {
    Win *w = win(ARG(0)); uint32_t o = ARG(1);
    if (!w) RET_STD(2, 0);
    memset(GP(o + 4), 0, 56);
    int32_t ox, oy, cw, ch; client_origin(w, &ox, &oy); client_size(w, &cw, &ch);
    int32_t l, t, r, b; nc_insets(w->style, w->exstyle, 0, &l, &t, &r, &b);
    put_rect(o + 4, ox - l, oy - t, ox + cw + r, oy + ch + b); put_rect(o + 20, ox, oy, ox + cw, oy + ch);
    M4(o + 36) = get_long(ARG(0), -16); M4(o + 40) = w->exstyle; M4(o + 44) = ARG(0) == active_hwnd;
    M4(o + 48) = (uint32_t)l; M4(o + 52) = (uint32_t)b; M2(o + 56) = classes[w->cls].atom; M2(o + 58) = 0x0500;
    RET_STD(2, 1);
}
static void map_points(uint32_t from, uint32_t to, int32_t *x, int32_t *y) {
    int32_t fx = 0, fy = 0, tx = 0, ty = 0;
    Win *a = win(from), *b = win(to);
    if (a) client_origin(a, &fx, &fy);
    if (b) client_origin(b, &tx, &ty);
    *x += fx - tx; *y += fy - ty;
}
S(ClientToScreen) { int32_t x = (int32_t)M4(ARG(1)), y = (int32_t)M4(ARG(1) + 4); map_points(ARG(0), 0, &x, &y); M4(ARG(1)) = (uint32_t)x; M4(ARG(1) + 4) = (uint32_t)y; RET_STD(2, 1); }
S(ScreenToClient) { int32_t x = (int32_t)M4(ARG(1)), y = (int32_t)M4(ARG(1) + 4); map_points(0, ARG(0), &x, &y); M4(ARG(1)) = (uint32_t)x; M4(ARG(1) + 4) = (uint32_t)y; RET_STD(2, 1); }
S(MapWindowPoints) {
    int32_t dx = 0, dy = 0; map_points(ARG(0), ARG(1), &dx, &dy);
    for (uint32_t i = 0; i < ARG(3); i++) { M4(ARG(2) + 8 * i) += (uint32_t)dx; M4(ARG(2) + 8 * i + 4) += (uint32_t)dy; }
    RET_STD(4, (uint32_t)(dy & 0xffff) << 16 | (uint32_t)(dx & 0xffff));
}
static int adjust_rect(uint32_t r, uint32_t style, uint32_t menu, uint32_t ex) {
    int32_t l, t, rr, b; nc_insets(style, ex, menu != 0, &l, &t, &rr, &b);
    M4(r) -= (uint32_t)l; M4(r + 4) -= (uint32_t)t; M4(r + 8) += (uint32_t)rr; M4(r + 12) += (uint32_t)b;
    return 1;
}
S(AdjustWindowRect) { RET_STD(3, adjust_rect(ARG(0), ARG(1), ARG(2), 0)); }
S(AdjustWindowRectEx) { RET_STD(4, adjust_rect(ARG(0), ARG(1), ARG(2), ARG(3))); }
S(SetRect) { put_rect(ARG(0), (int32_t)ARG(1), (int32_t)ARG(2), (int32_t)ARG(3), (int32_t)ARG(4)); RET_STD(5, 1); }
S(SetRectEmpty) { put_rect(ARG(0), 0, 0, 0, 0); RET_STD(1, 1); }
S(OffsetRect) { M4(ARG(0)) += ARG(1); M4(ARG(0) + 8) += ARG(1); M4(ARG(0) + 4) += ARG(2); M4(ARG(0) + 12) += ARG(2); RET_STD(3, 1); }
S(CopyRect) { if (!ARG(0) || !ARG(1)) RET_STD(2, 0); memcpy(GP(ARG(0)), GP(ARG(1)), 16); RET_STD(2, 1); }
S(InflateRect) { M4(ARG(0)) -= ARG(1); M4(ARG(0) + 8) += ARG(1); M4(ARG(0) + 4) -= ARG(2); M4(ARG(0) + 12) += ARG(2); RET_STD(3, 1); }
S(IsRectEmpty) { RET_STD(1, (int32_t)M4(ARG(0) + 8) <= (int32_t)M4(ARG(0)) || (int32_t)M4(ARG(0) + 12) <= (int32_t)M4(ARG(0) + 4)); }
S(PtInRect) { int32_t x = (int32_t)ARG(1), y = (int32_t)ARG(2); uint32_t r = ARG(0); RET_STD(3, x >= (int32_t)M4(r) && x < (int32_t)M4(r + 8) && y >= (int32_t)M4(r + 4) && y < (int32_t)M4(r + 12)); }
S(IntersectRect) {
    uint32_t d = ARG(0), a = ARG(1), b = ARG(2);
    int32_t l = (int32_t)M4(a) > (int32_t)M4(b) ? (int32_t)M4(a) : (int32_t)M4(b), t = (int32_t)M4(a + 4) > (int32_t)M4(b + 4) ? (int32_t)M4(a + 4) : (int32_t)M4(b + 4);
    int32_t r = (int32_t)M4(a + 8) < (int32_t)M4(b + 8) ? (int32_t)M4(a + 8) : (int32_t)M4(b + 8), bt = (int32_t)M4(a + 12) < (int32_t)M4(b + 12) ? (int32_t)M4(a + 12) : (int32_t)M4(b + 12);
    if (r <= l || bt <= t) { put_rect(d, 0, 0, 0, 0); RET_STD(3, 0); }
    put_rect(d, l, t, r, bt); RET_STD(3, 1);
}
/* WindowFromPoint(POINT by value): the top-level visible window under it */
S(WindowFromPoint) {
    int32_t x = (int32_t)ARG(0), y = (int32_t)ARG(1); uint32_t r = 0;
    pthread_mutex_lock(&user_mx);
    for (int i = 0; i < MAXWIN; i++) {
        Win *w = &wins[i];
        if (w->used && is_top(w) && w->visible && x >= w->x && x < w->x + w->w && y >= w->y && y < w->y + w->h) r = w->hwnd;
    }
    pthread_mutex_unlock(&user_mx);
    RET_STD(2, r);
}
S(ChildWindowFromPoint) { RET_STD(3, ARG(0)); }

/* ================= painting ================= */
S(GetDC) { RET_STD(1, gdi_window_dc(ARG(0))); }
S(GetDCEx) { RET_STD(3, gdi_window_dc(ARG(0))); }
S(GetWindowDC) { RET_STD(1, gdi_window_dc(ARG(0))); }
S(ReleaseDC) { gdi_release_dc(ARG(1)); RET_STD(2, 1); }
/* PAINTSTRUCT (64): hdc, fErase, rcPaint, fRestore, fIncUpdate, reserved */
S(BeginPaint) {
    Win *w = win(ARG(0)); uint32_t ps = ARG(1);
    if (!w) RET_STD(2, 0);
    uint32_t hdc = gdi_window_dc(ARG(0));
    memset(GP(ps), 0, 64);
    int32_t cw, ch; client_size(w, &cw, &ch);
    M4(ps) = hdc; M4(ps + 4) = send_msg(c, ARG(0), WM_ERASEBKGND, hdc, 0) ? 0 : 1;
    put_rect(ps + 8, 0, 0, cw, ch);
    w = win(ARG(0)); if (w) w->invalid = 0;
    RET_STD(2, hdc);
}
S(EndPaint) { gdi_release_dc(M4(ARG(1))); RET_STD(2, 1); }
S(InvalidateRect) {
    pthread_mutex_lock(&user_mx);
    if (!ARG(0)) { for (int i = 0; i < MAXWIN; i++) if (wins[i].used) wins[i].invalid = 1; }
    else { Win *w = win(ARG(0)); if (w) w->invalid = 1; }
    pthread_mutex_unlock(&user_mx);
    RET_STD(3, 1);
}
S(ValidateRect) { Win *w = win(ARG(0)); if (w) w->invalid = 0; RET_STD(2, 1); }
S(RedrawWindow) { Win *w = win(ARG(0)); if (w && (ARG(3) & 1)) w->invalid = 1; RET_STD(4, 1); }
S(FillRect) { uint32_t r = ARG(1); RET_STD(3, gdi_fill_rect(ARG(0), (int)M4(r), (int)M4(r + 4), (int)M4(r + 8), (int)M4(r + 12), ARG(2))); }
S(FrameRect) { RET_STD(3, 1); }
S(DrawTextW) { RET_STD(5, (uint32_t)gdi_draw_text(ARG(0), GP(ARG(1)), (int)ARG(2), ARG(3), ARG(4))); }
S(DrawTextA) {
    int n = (int)ARG(2); const char *s = GP(ARG(1));
    if (n < 0) n = (int)strlen(s);
    gwchar *w = malloc((size_t)(n + 1) * 2);
    int k = win_mb_to_wide(1252, s, n, w, n + 1); w[k] = 0;
    int r = gdi_draw_text(ARG(0), w, k, ARG(3), ARG(4));
    free(w);
    RET_STD(5, (uint32_t)r);
}
S(DrawIconEx) { RET_STD(9, 1); }
S(DrawIcon) { RET_STD(4, 1); }
S(GetSysColor) {
    static const uint32_t sysc[31] = { 0xC8C8C8, 0xA56E3A, 0x6A240A, 0x808080, 0xF0F0F0, 0xFFFFFF, 0x646464, 0x000000, 0x000000,
        0xFFFFFF, 0xB4B4B4, 0xF4F7FC, 0xABABAB, 0xD77800, 0xFFFFFF, 0xF0F0F0, 0xA0A0A0, 0x6D6D6D, 0x000000, 0x000000,
        0xFFFFFF, 0x696969, 0xE3E3E3, 0x000000, 0xE1FFFF, 0x000000, 0xCC6600, 0xEAD1B9, 0xF2E4D7, 0xD77800, 0xF0F0F0 };
    RET_STD(1, ARG(0) < 31 ? sysc[ARG(0)] : 0);
}
S(GetSysColorBrush) { RET_STD(1, ARG(0) + 1); }

/* ================= messages ================= */
/* registered message names (shared by the A and W forms, case-insensitive) */
static struct { char name[128]; uint32_t id; } msg_names[256]; static int msg_n; static uint32_t msg_next = 0xC100;
static uint32_t register_message(const char *t) {
    pthread_mutex_lock(&user_mx);
    uint32_t id = 0;
    for (int i = 0; i < msg_n; i++) if (!strcasecmp(msg_names[i].name, t)) id = msg_names[i].id;
    if (!id) { id = msg_next++; if (msg_n < 256) { snprintf(msg_names[msg_n].name, 128, "%s", t); msg_names[msg_n].id = id; msg_n++; } }
    pthread_mutex_unlock(&user_mx);
    return id;
}
S(RegisterWindowMessageA) { char t[128]; win_ansi_to_utf8(GP(ARG(0)), t, sizeof t); RET_STD(1, register_message(t)); }
S(RegisterWindowMessageW) { char t[128]; gw_to_utf8(GP(ARG(0)), t, sizeof t); RET_STD(1, register_message(t)); }
S(SendMessageA) { RET_STD(4, send_msg(c, ARG(0), ARG(1), ARG(2), ARG(3))); }
S(SendMessageW) { RET_STD(4, send_msg(c, ARG(0), ARG(1), ARG(2), ARG(3))); }
S(SendMessageTimeoutA) { uint32_t r = send_msg(c, ARG(0), ARG(1), ARG(2), ARG(3)); if (ARG(6)) M4(ARG(6)) = r; RET_STD(7, 1); }
S(SendMessageTimeoutW) { uint32_t r = send_msg(c, ARG(0), ARG(1), ARG(2), ARG(3)); if (ARG(6)) M4(ARG(6)) = r; RET_STD(7, 1); }
/* notify: sent now when the window belongs to this thread, else posted */
static int send_notify(Cpu *c, uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp) {
    Win *w = win(hwnd); if (!w) return hwnd == 0xFFFF;
    if (w->tid == win_tid(c)) { send_msg(c, hwnd, msg, wp, lp); return 1; }
    return user_post_message(hwnd, msg, wp, lp);
}
S(SendNotifyMessageA) { RET_STD(4, (uint32_t)send_notify(c, ARG(0), ARG(1), ARG(2), ARG(3))); }
S(SendNotifyMessageW) { RET_STD(4, (uint32_t)send_notify(c, ARG(0), ARG(1), ARG(2), ARG(3))); }
static int post_message(Cpu *c, uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp) {
    if (!hwnd) return user_post_thread_message(win_tid(c), msg, wp, lp);
    if (hwnd == 0xFFFF) {                                          /* HWND_BROADCAST: every top-level window */
        uint32_t l[MAXWIN]; int n = list_children(0, l, MAXWIN);
        for (int i = 0; i < n; i++) user_post_message(l[i], msg, wp, lp);
        return 1;
    }
    if (!user_post_message(hwnd, msg, wp, lp)) { g_last_error = 1400; return 0; }
    return 1;
}
S(PostMessageA) { RET_STD(4, (uint32_t)post_message(c, ARG(0), ARG(1), ARG(2), ARG(3))); }
S(PostMessageW) { RET_STD(4, (uint32_t)post_message(c, ARG(0), ARG(1), ARG(2), ARG(3))); }
S(PostThreadMessageA) { RET_STD(4, (uint32_t)user_post_thread_message(ARG(0), ARG(1), ARG(2), ARG(3))); }
S(PostThreadMessageW) { RET_STD(4, (uint32_t)user_post_thread_message(ARG(0), ARG(1), ARG(2), ARG(3))); }
S(PostQuitMessage) {
    pthread_mutex_lock(&user_mx);
    Queue *q = queue_of(win_tid(c)); q->quit = 1; q->quit_code = ARG(0); pthread_cond_broadcast(&q->cv);
    pthread_mutex_unlock(&user_mx);
    RET_STD(1, 0);
}
S(GetMessageExtraInfo) { RET_STD(0, 0); }
S(GetMessageTime) { RET_STD(0, msg_time()); }
S(GetMessagePos) { RET_STD(0, 0); }
S(InSendMessage) { RET_STD(0, 0); }
S(ReplyMessage) { RET_STD(1, 0); }
S(WaitMessage) { struct timespec t = { 0, 2000000L }; nanosleep(&t, 0); RET_STD(0, 1); }

/* ---- keyboard: key state from the platform + script, as messages to the focus window ---- */
#define EXT 0x100
static const uint16_t vk_sc[256] = {
    [0x08] = 0x0E, [0x09] = 0x0F, [0x0D] = 0x1C, [0x10] = 0x2A, [0x11] = 0x1D, [0x12] = 0x38, [0x13] = 0x45, [0x14] = 0x3A,
    [0x1B] = 0x01, [0x20] = 0x39, [0x21] = 0x49 | EXT, [0x22] = 0x51 | EXT, [0x23] = 0x4F | EXT, [0x24] = 0x47 | EXT,
    [0x25] = 0x4B | EXT, [0x26] = 0x48 | EXT, [0x27] = 0x4D | EXT, [0x28] = 0x50 | EXT, [0x2C] = 0x37 | EXT,
    [0x2D] = 0x52 | EXT, [0x2E] = 0x53 | EXT,
    ['0'] = 0x0B, ['1'] = 0x02, ['2'] = 0x03, ['3'] = 0x04, ['4'] = 0x05, ['5'] = 0x06, ['6'] = 0x07, ['7'] = 0x08, ['8'] = 0x09, ['9'] = 0x0A,
    ['A'] = 0x1E, ['B'] = 0x30, ['C'] = 0x2E, ['D'] = 0x20, ['E'] = 0x12, ['F'] = 0x21, ['G'] = 0x22, ['H'] = 0x23, ['I'] = 0x17,
    ['J'] = 0x24, ['K'] = 0x25, ['L'] = 0x26, ['M'] = 0x32, ['N'] = 0x31, ['O'] = 0x18, ['P'] = 0x19, ['Q'] = 0x10, ['R'] = 0x13,
    ['S'] = 0x1F, ['T'] = 0x14, ['U'] = 0x16, ['V'] = 0x2F, ['W'] = 0x11, ['X'] = 0x2D, ['Y'] = 0x15, ['Z'] = 0x2C,
    [0x5B] = 0x5B | EXT, [0x5C] = 0x5C | EXT, [0x5D] = 0x5D | EXT,
    [0x60] = 0x52, [0x61] = 0x4F, [0x62] = 0x50, [0x63] = 0x51, [0x64] = 0x4B, [0x65] = 0x4C, [0x66] = 0x4D, [0x67] = 0x47,
    [0x68] = 0x48, [0x69] = 0x49, [0x6A] = 0x37, [0x6B] = 0x4E, [0x6D] = 0x4A, [0x6E] = 0x53, [0x6F] = 0x35 | EXT,
    [0x70] = 0x3B, [0x71] = 0x3C, [0x72] = 0x3D, [0x73] = 0x3E, [0x74] = 0x3F, [0x75] = 0x40, [0x76] = 0x41, [0x77] = 0x42,
    [0x78] = 0x43, [0x79] = 0x44, [0x7A] = 0x57, [0x7B] = 0x58, [0x90] = 0x45, [0x91] = 0x46,
    [0xA0] = 0x2A, [0xA1] = 0x36, [0xA2] = 0x1D, [0xA3] = 0x1D | EXT, [0xA4] = 0x38, [0xA5] = 0x38 | EXT,
    [0xBA] = 0x27, [0xBB] = 0x0D, [0xBC] = 0x33, [0xBD] = 0x0C, [0xBE] = 0x34, [0xBF] = 0x35, [0xC0] = 0x29,
    [0xDB] = 0x1A, [0xDC] = 0x2B, [0xDD] = 0x1B, [0xDE] = 0x28 };
static const char vk_ch[256] = { [0x08] = 8, [0x09] = 9, [0x0D] = 13, [0x1B] = 27, [0x20] = ' ',
    [0x6A] = '*', [0x6B] = '+', [0x6D] = '-', [0x6E] = '.', [0x6F] = '/',
    [0xBA] = ';', [0xBB] = '=', [0xBC] = ',', [0xBD] = '-', [0xBE] = '.', [0xBF] = '/', [0xC0] = '`',
    [0xDB] = '[', [0xDC] = '\\', [0xDD] = ']', [0xDE] = '\'' };
static const char vk_shift_ch[256] = { [0xBA] = ':', [0xBB] = '+', [0xBC] = '<', [0xBD] = '_', [0xBE] = '>', [0xBF] = '?', [0xC0] = '~',
    [0xDB] = '{', [0xDC] = '|', [0xDD] = '}', [0xDE] = '"',
    ['0'] = ')', ['1'] = '!', ['2'] = '@', ['3'] = '#', ['4'] = '$', ['5'] = '%', ['6'] = '^', ['7'] = '&', ['8'] = '*', ['9'] = '(' };
static uint32_t map_vk(uint32_t code, uint32_t type) {
    switch (type) {
    case 0: case 4:                                     /* VK_TO_VSC(_EX) */
        if (code > 255) return 0;
        if (type == 0 && (code == 0x10 || code == 0x11 || code == 0x12)) return vk_sc[code];
        return type == 4 && (vk_sc[code] & EXT) ? 0xE000u | (vk_sc[code] & 0xff) : vk_sc[code] & 0xff;
    case 1: case 3: {                                   /* VSC_TO_VK(_EX): sided keys only in _EX */
        int ext = (code & 0xff00) == 0xE000; uint32_t sc = code & 0xff;
        if (type == 1) { if (sc == 0x2A || sc == 0x36) return 0x10; if (sc == 0x1D) return 0x11; if (sc == 0x38) return 0x12; }
        for (int pass = 0; pass < 2; pass++)            /* exact E0 match first, then the plain key */
            for (int vk = 1; vk < 256; vk++)
                if (vk_sc[vk] && (vk_sc[vk] & 0xff) == sc && (pass || !!(vk_sc[vk] & EXT) == ext)
                    && !(vk >= 0x10 && vk <= 0x12 && type == 3) && !(vk >= 0x60 && vk <= 0x6E && ext)) return (uint32_t)vk;
        return 0;
    }
    case 2:                                             /* VK_TO_CHAR */
        if ((code >= '0' && code <= '9') || (code >= 'A' && code <= 'Z')) return code;
        return code < 256 ? (uint8_t)vk_ch[code] : 0;
    }
    return 0;
}
S(MapVirtualKeyW) { RET_STD(2, map_vk(ARG(0), ARG(1))); }
S(MapVirtualKeyA) { RET_STD(2, map_vk(ARG(0), ARG(1))); }
S(MapVirtualKeyExA) { RET_STD(3, map_vk(ARG(0), ARG(1))); }
S(MapVirtualKeyExW) { RET_STD(3, map_vk(ARG(0), ARG(1))); }
static uint8_t vk_down[256], vk_toggle[256];
static uint8_t dik_prev[256];
static int32_t mouse_x = -1, mouse_y = -1, set_cursor_x = -1, set_cursor_y = -1;
static pthread_mutex_t key_mx = PTHREAD_MUTEX_INITIALIZER;
static uint32_t input_target(void) {
    if (capture_hwnd && win(capture_hwnd)) return capture_hwnd;
    if (focus_hwnd && win(focus_hwnd)) return focus_hwnd;
    if (active_hwnd && win(active_hwnd)) return active_hwnd;
    for (int i = 0; i < MAXWIN; i++) if (wins[i].used && is_top(&wins[i]) && wins[i].visible) return wins[i].hwnd;
    return 0;
}
static int cursor_pos(int32_t *x, int32_t *y) {
    *x = set_cursor_x >= 0 ? set_cursor_x : (int32_t)g_screen_w / 2; *y = set_cursor_y >= 0 ? set_cursor_y : (int32_t)g_screen_h / 2;
    return script_cursor(x, y) || platform_cursor(x, y, (int32_t)g_screen_w, (int32_t)g_screen_h);
}
static void key_scan(void) {
    uint8_t k[256]; platform_keys(k); script_keys(k);
    pthread_mutex_lock(&key_mx);
    pthread_mutex_lock(&user_mx);
    uint32_t target = input_target();
    Queue *q = 0; Win *tw = win(target);
    if (tw) q = queue_of(tw->tid);
    for (int d = 1; d < 256; d++) {
        if ((k[d] & 0x80) == (dik_prev[d] & 0x80)) continue;
        int down = (k[d] & 0x80) != 0; dik_prev[d] = k[d];
        uint32_t sc = (uint32_t)d & 0x7f, ext = (d & 0x80) != 0;
        uint32_t vk = map_vk(ext ? 0xE000u | sc : sc, 3);
        if (!vk) continue;
        uint32_t side = vk;
        if (vk == 0xA0 || vk == 0xA1) vk = 0x10; else if (vk == 0xA2 || vk == 0xA3) vk = 0x11; else if (vk == 0xA4 || vk == 0xA5) vk = 0x12;
        int was = vk_down[vk] != 0;
        vk_down[side] = down ? 0x80 : 0;
        vk_down[vk] = (side != vk) ? ((vk_down[side == 0xA0 || side == 0xA1 ? 0xA0 : side == 0xA2 || side == 0xA3 ? 0xA2 : 0xA4] |
                                       vk_down[side == 0xA0 || side == 0xA1 ? 0xA1 : side == 0xA2 || side == 0xA3 ? 0xA3 : 0xA5]) ? 0x80 : 0) : (down ? 0x80 : 0);
        if (down && !was) vk_toggle[vk] ^= 1;
        if (!q) continue;
        int alt = vk == 0x12 || vk_down[0x12];
        uint32_t msg = (down ? WM_KEYDOWN : WM_KEYUP) + (alt && !vk_down[0x11] ? 4 : 0);
        uint32_t lp = 1u | sc << 16 | ext << 24 | (alt && msg >= WM_SYSKEYDOWN ? 1u << 29 : 0) | (down ? (was ? 1u << 30 : 0) : 0xC0000000u);
        post_locked(q, target, msg, vk, lp);
    }
    /* cursor movement -> WM_MOUSEMOVE (client coordinates of the target) */
    int32_t x, y;
    if (q && cursor_pos(&x, &y) && (x != mouse_x || y != mouse_y)) {
        mouse_x = x; mouse_y = y;
        int32_t ox = 0, oy = 0; if (tw) client_origin(tw, &ox, &oy);
        uint32_t lp = (uint32_t)((y - oy) & 0xffff) << 16 | (uint32_t)((x - ox) & 0xffff);
        post_locked(q, target, WM_MOUSEMOVE, 0, lp);
    }
    pthread_mutex_unlock(&user_mx);
    pthread_mutex_unlock(&key_mx);
}
S(GetKeyState) {
    uint32_t v = ARG(0) & 0xff;
    RET_STD(1, (vk_down[v] ? 0xFFFF8000u : 0) | vk_toggle[v]);
}
S(GetAsyncKeyState) { key_scan(); RET_STD(1, vk_down[ARG(0) & 0xff] ? 0xFFFF8000u : 0); }
S(GetKeyboardState) { key_scan(); for (int i = 0; i < 256; i++) M1(ARG(0) + (uint32_t)i) = (uint8_t)(vk_down[i] | vk_toggle[i]); RET_STD(1, 1); }
/* GetKeyNameText(lParam, buf, size): US key names, as Windows gives them */
static const char *key_name(uint32_t sc, int ext) {
    static const char *const base[0x59] = {
        [0x01] = "Esc", [0x02] = "1", [0x03] = "2", [0x04] = "3", [0x05] = "4", [0x06] = "5", [0x07] = "6", [0x08] = "7", [0x09] = "8", [0x0A] = "9",
        [0x0B] = "0", [0x0C] = "-", [0x0D] = "=", [0x0E] = "Backspace", [0x0F] = "Tab", [0x10] = "Q", [0x11] = "W", [0x12] = "E", [0x13] = "R",
        [0x14] = "T", [0x15] = "Y", [0x16] = "U", [0x17] = "I", [0x18] = "O", [0x19] = "P", [0x1A] = "[", [0x1B] = "]", [0x1C] = "Enter",
        [0x1D] = "Ctrl", [0x1E] = "A", [0x1F] = "S", [0x20] = "D", [0x21] = "F", [0x22] = "G", [0x23] = "H", [0x24] = "J", [0x25] = "K",
        [0x26] = "L", [0x27] = ";", [0x28] = "'", [0x29] = "`", [0x2A] = "Shift", [0x2B] = "\\", [0x2C] = "Z", [0x2D] = "X", [0x2E] = "C",
        [0x2F] = "V", [0x30] = "B", [0x31] = "N", [0x32] = "M", [0x33] = ",", [0x34] = ".", [0x35] = "/", [0x36] = "Right Shift",
        [0x37] = "Num *", [0x38] = "Alt", [0x39] = "Space", [0x3A] = "Caps Lock", [0x3B] = "F1", [0x3C] = "F2", [0x3D] = "F3", [0x3E] = "F4",
        [0x3F] = "F5", [0x40] = "F6", [0x41] = "F7", [0x42] = "F8", [0x43] = "F9", [0x44] = "F10", [0x45] = "Pause", [0x46] = "Scroll Lock",
        [0x47] = "Num 7", [0x48] = "Num 8", [0x49] = "Num 9", [0x4A] = "Num -", [0x4B] = "Num 4", [0x4C] = "Num 5", [0x4D] = "Num 6",
        [0x4E] = "Num +", [0x4F] = "Num 1", [0x50] = "Num 2", [0x51] = "Num 3", [0x52] = "Num 0", [0x53] = "Num Del", [0x57] = "F11", [0x58] = "F12" };
    if (ext) switch (sc) {
        case 0x1C: return "Num Enter"; case 0x1D: return "Right Ctrl"; case 0x35: return "Num /"; case 0x37: return "Prnt Scrn";
        case 0x38: return "Right Alt"; case 0x45: return "Num Lock"; case 0x47: return "Home"; case 0x48: return "Up"; case 0x49: return "Page Up";
        case 0x4B: return "Left"; case 0x4D: return "Right"; case 0x4F: return "End"; case 0x50: return "Down"; case 0x51: return "Page Down";
        case 0x52: return "Insert"; case 0x53: return "Delete"; case 0x5B: return "Left Windows"; case 0x5C: return "Right Windows"; case 0x5D: return "Application";
    }
    return sc < 0x59 ? base[sc] : 0;
}
static uint32_t key_name_text(uint32_t lp, uint32_t buf, uint32_t size, int wide) {
    const char *n = key_name(lp >> 16 & 0xff, (lp >> 24) & 1);
    if (!n || !size) { if (size) { if (wide) M2(buf) = 0; else M1(buf) = 0; } return 0; }
    if (wide) { utf8_to_gw(n, GP(buf), size); return (uint32_t)gw_len(GP(buf)); }
    snprintf(GP(buf), size, "%s", n); return (uint32_t)strlen(GP(buf));
}
S(GetKeyNameTextW) { RET_STD(3, key_name_text(ARG(0), ARG(1), ARG(2), 1)); }
S(GetKeyNameTextA) { RET_STD(3, key_name_text(ARG(0), ARG(1), ARG(2), 0)); }
#define HKL_US 0x04090409u
S(GetKeyboardLayout) { RET_STD(1, HKL_US); }
S(GetKeyboardLayoutList) { if (ARG(0) >= 1 && ARG(1)) M4(ARG(1)) = HKL_US; RET_STD(2, 1); }
S(LoadKeyboardLayoutA) { RET_STD(2, HKL_US); }
S(LoadKeyboardLayoutW) { RET_STD(2, HKL_US); }
S(ActivateKeyboardLayout) { RET_STD(2, HKL_US); }
S(GetKeyboardLayoutNameA) { snprintf(GP(ARG(0)), 9, "00000409"); RET_STD(1, 1); }
S(GetKeyboardType) { uint32_t t = ARG(0); RET_STD(1, t == 0 ? 4 : t == 1 ? 0 : 12); }
S(VkKeyScanA) { uint8_t ch = (uint8_t)ARG(0); if (ch >= 'a' && ch <= 'z') RET_STD(1, ch - 32u); if (ch >= 'A' && ch <= 'Z') RET_STD(1, 0x100u | ch); if (ch >= '0' && ch <= '9') RET_STD(1, ch);
    for (int v = 0; v < 256; v++) { if (vk_ch[v] == (char)ch) RET_STD(1, (uint32_t)v); if (vk_shift_ch[v] == (char)ch) RET_STD(1, 0x100u | (uint32_t)v); }
    RET_STD(1, 0xFFFFu); }
/* TranslateMessage: WM_(SYS)KEYDOWN -> WM_(SYS)CHAR with the US layout */
S(TranslateMessage) {
    uint32_t m = ARG(0), msg = M4(m + 4), vk = M4(m + 8);
    if (msg != WM_KEYDOWN && msg != WM_SYSKEYDOWN) RET_STD(1, 0);
    int shift = vk_down[0x10] != 0, ctrl = vk_down[0x11] != 0, caps = vk_toggle[0x14] & 1;
    uint32_t ch = 0;
    if (vk >= 'A' && vk <= 'Z') { ch = (shift ^ caps) ? vk : vk + 32; if (ctrl && !vk_down[0x12]) ch = vk - 'A' + 1; }
    else if (vk < 256 && shift && vk_shift_ch[vk]) ch = (uint8_t)vk_shift_ch[vk];
    else if (vk >= '0' && vk <= '9') ch = vk;
    else if (vk >= 0x60 && vk <= 0x69) ch = vk_toggle[0x90] & 1 ? '0' + vk - 0x60 : 0;
    else if (vk < 256) ch = (uint8_t)vk_ch[vk];
    if (!ch) RET_STD(1, 1);
    pthread_mutex_lock(&user_mx);
    Win *w = win(M4(m));
    Queue *q = queue_of(w ? w->tid : win_tid(c));
    post_locked(q, M4(m), msg == WM_KEYDOWN ? WM_CHAR : WM_SYSCHAR, ch, M4(m + 12));
    pthread_mutex_unlock(&user_mx);
    RET_STD(1, 1);
}
/* SendInput: synthetic input is not delivered */
S(SendInput) { static int said; if (said++ < 5) host_log("SendInput(%u events) ignored", ARG(0)); RET_STD(3, ARG(0)); }
S(keybd_event) { RET_STD(4, 0); }
S(mouse_event) { RET_STD(5, 0); }
/* raw input: never registered, so there is no WM_INPUT data */
S(GetRawInputData) { g_last_error = 6; RET_STD(5, 0xffffffffu); }
S(RegisterRawInputDevices) { RET_STD(3, 1); }
S(GetRawInputDeviceList) { if (ARG(1)) M4(ARG(1)) = 0; RET_STD(3, 0); }
S(TrackMouseEvent) { RET_STD(1, 1); }
S(AttachThreadInput) { RET_STD(3, 1); }
/* GUITHREADINFO (48) */
S(GetGUIThreadInfo) {
    uint32_t o = ARG(1);
    if (M4(o) != 48) { g_last_error = 87; RET_STD(2, 0); }
    memset(GP(o + 4), 0, 44);
    M4(o + 8) = active_hwnd; M4(o + 12) = focus_hwnd; M4(o + 16) = capture_hwnd;
    RET_STD(2, 1);
}

/* ---- the message loop ---- */
static int msg_match(Msg *m, uint32_t hwnd, uint32_t lo, uint32_t hi) {
    if (m->msg & 0x80000000u) return 0;                          /* dropped (window destroyed) */
    if (hwnd == 0xffffffffu) { if (m->hwnd) return 0; }
    else if (hwnd) { if (m->hwnd != hwnd) { Win *w = win(m->hwnd); int child = 0; while (w && !is_top(w)) { if (w->parent == hwnd) { child = 1; break; } w = win(w->parent); } if (!child) return 0; } }
    if (lo || hi) { if (m->msg < lo || m->msg > hi) return 0; }
    return 1;
}
/* one message for this thread: posted ones first, then WM_QUIT, timers and WM_PAINT.
 * remove: PM_REMOVE. Returns 1 with *out filled. user_mx held. */
static int take_message(uint32_t tid, uint32_t hwnd, uint32_t lo, uint32_t hi, int remove, Msg *out) {
    Queue *q = queue_of(tid);
    while (q->qn && (q->q[q->qh].msg & 0x80000000u)) { q->qh = (q->qh + 1) % 2048; q->qn--; }
    for (int i = 0; i < q->qn; i++) {
        Msg *m = &q->q[(q->qh + i) % 2048];
        if (!msg_match(m, hwnd, lo, hi)) continue;
        *out = *m;
        if (remove) {
            for (int j = i; j > 0; j--) q->q[(q->qh + j) % 2048] = q->q[(q->qh + j - 1) % 2048];
            q->qh = (q->qh + 1) % 2048; q->qn--;
        }
        return 1;
    }
    if (q->quit && (!lo && !hi ? 1 : (WM_QUIT >= lo && WM_QUIT <= hi))) {
        memset(out, 0, sizeof *out); out->msg = WM_QUIT; out->wp = q->quit_code; out->time = msg_time();
        if (remove) q->quit = 0;
        return 1;
    }
    uint64_t now = host_time_ns();
    for (int i = 0; i < q->ntimers; i++) {
        Timer *t = &q->timers[i];
        if (t->due > now) continue;
        Msg m = { t->hwnd, WM_TIMER, t->id, t->proc, msg_time(), 0, 0 };
        if (!msg_match(&m, hwnd, lo, hi)) continue;
        *out = m;
        if (remove) t->due = now + (uint64_t)(t->ms ? t->ms : 1) * 1000000ull;
        return 1;
    }
    for (int i = 0; i < MAXWIN; i++) {
        Win *w = &wins[i];
        if (!w->used || !w->invalid || !w->visible || w->tid != tid) continue;
        Msg m = { w->hwnd, WM_PAINT, 0, 0, msg_time(), 0, 0 };
        if (!msg_match(&m, hwnd, lo, hi)) continue;
        *out = m;
        return 1;
    }
    return 0;
}
static void put_msg(uint32_t g, const Msg *m) {
    int32_t x, y; cursor_pos(&x, &y);
    M4(g) = m->hwnd; M4(g + 4) = m->msg; M4(g + 8) = m->wp; M4(g + 12) = m->lp; M4(g + 16) = m->time; M4(g + 20) = (uint32_t)x; M4(g + 24) = (uint32_t)y;
}
static int this_thread_gets_input(uint32_t tid) {
    pthread_mutex_lock(&user_mx);
    Win *w = win(input_target());
    int r = !w || w->tid == tid;
    pthread_mutex_unlock(&user_mx);
    return r;
}
static int peek(Cpu *c, uint32_t g, uint32_t hwnd, uint32_t lo, uint32_t hi, uint32_t flags) {
    uint32_t tid = win_tid(c);
    if (this_thread_gets_input(tid)) key_scan();
    Msg m;
    pthread_mutex_lock(&user_mx);
    int r = take_message(tid, hwnd, lo, hi, flags & 1, &m);
    pthread_mutex_unlock(&user_mx);
    if (r) put_msg(g, &m);
    return r;
}
S(PeekMessageW) { RET_STD(5, (uint32_t)peek(c, ARG(0), ARG(1), ARG(2), ARG(3), ARG(4))); }
S(PeekMessageA) { RET_STD(5, (uint32_t)peek(c, ARG(0), ARG(1), ARG(2), ARG(3), ARG(4))); }
static uint32_t get_message(Cpu *c, uint32_t g, uint32_t hwnd, uint32_t lo, uint32_t hi) {
    uint32_t tid = win_tid(c);
    for (;;) {
        if (peek(c, g, hwnd, lo, hi, 1)) return M4(g + 4) == WM_QUIT ? 0 : 1;
        /* sleep until something is posted, polling the keyboard every few ms */
        pthread_mutex_lock(&user_mx);
        Queue *q = queue_of(tid);
        struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 4000000L; if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        if (!q->qn && !q->quit) pthread_cond_timedwait(&q->cv, &user_mx, &ts);
        pthread_mutex_unlock(&user_mx);
    }
}
S(GetMessageW) { RET_STD(4, get_message(c, ARG(0), ARG(1), ARG(2), ARG(3))); }
S(GetMessageA) { RET_STD(4, get_message(c, ARG(0), ARG(1), ARG(2), ARG(3))); }
static uint32_t dispatch(Cpu *c, uint32_t m) {
    uint32_t hwnd = M4(m), msg = M4(m + 4), wp = M4(m + 8), lp = M4(m + 12);
    if (msg == WM_TIMER && lp) return guest_call(c, lp, 4, hwnd, WM_TIMER, wp, msg_time());
    if (!hwnd) return 0;
    return send_msg(c, hwnd, msg, wp, lp);
}
S(DispatchMessageW) { RET_STD(1, dispatch(c, ARG(0))); }
S(DispatchMessageA) { RET_STD(1, dispatch(c, ARG(0))); }
S(IsDialogMessageA) { RET_STD(2, 0); }
S(IsDialogMessageW) { RET_STD(2, 0); }
S(TranslateAcceleratorA) { RET_STD(3, 0); }
S(TranslateAcceleratorW) { RET_STD(3, 0); }
static int queue_has_input(uint32_t tid, uint32_t mask) {
    (void)mask;
    pthread_mutex_lock(&user_mx);
    Msg m; int r = take_message(tid, 0, 0, 0, 0, &m);
    pthread_mutex_unlock(&user_mx);
    return r;
}
/* MsgWaitForMultipleObjects(Ex): the handles, or a message for this thread (WAIT_OBJECT_0+n) */
static uint32_t msg_wait(Cpu *c, uint32_t n, uint32_t handles, int all, uint32_t ms, uint32_t mask) {
    uint32_t tid = win_tid(c);
    uint64_t end = ms == W_INFINITE ? UINT64_MAX : host_time_ns() + (uint64_t)ms * 1000000ull;
    for (;;) {
        if (this_thread_gets_input(tid)) key_scan();
        if (mask && queue_has_input(tid, mask)) return n;
        uint64_t now = host_time_ns();
        uint32_t slice = 4;
        if (end != UINT64_MAX) { if (now >= end) slice = 0; else if ((end - now) / 1000000ull < slice) slice = (uint32_t)((end - now) / 1000000ull); }
        if (n) {
            uint32_t r = wait_multiple(n, handles, all, slice);
            if (r != 0x102u) return r;
        } else if (slice) { struct timespec t = { 0, (long)slice * 1000000L }; nanosleep(&t, 0); }
        if (host_time_ns() >= end) return mask && queue_has_input(tid, mask) ? n : 0x102u;
    }
}
S(MsgWaitForMultipleObjects) { RET_STD(5, msg_wait(c, ARG(0), ARG(1), (int)ARG(2), ARG(3), ARG(4))); }
S(MsgWaitForMultipleObjectsEx) { RET_STD(5, msg_wait(c, ARG(0), ARG(1), (ARG(4) & 1) != 0, ARG(2), ARG(3))); }
S(GetQueueStatus) { RET_STD(1, queue_has_input(win_tid(c), ARG(0)) ? (ARG(0) & 0xff) << 16 | (ARG(0) & 0xff) : 0); }
S(GetInputState) { RET_STD(0, (uint32_t)queue_has_input(win_tid(c), 0xff)); }

/* ---- timers ---- */
static uint32_t timer_ids = 0x7000;
S(SetTimer) {
    uint32_t hwnd = ARG(0), id = ARG(1), ms = ARG(2), proc = ARG(3);
    if (ms < 10) ms = 10;
    pthread_mutex_lock(&user_mx);
    Win *w = win(hwnd);
    if (hwnd && !w) { pthread_mutex_unlock(&user_mx); g_last_error = 1400; RET_STD(4, 0); }
    if (!hwnd) id = timer_ids++;
    Queue *q = queue_of(w ? w->tid : win_tid(c));
    Timer *t = 0;
    for (int i = 0; i < q->ntimers; i++) if (q->timers[i].hwnd == hwnd && q->timers[i].id == id) t = &q->timers[i];
    if (!t && q->ntimers < 64) t = &q->timers[q->ntimers++];
    if (t) { t->hwnd = hwnd; t->id = id; t->ms = ms; t->proc = proc; t->due = host_time_ns() + (uint64_t)ms * 1000000ull; }
    pthread_mutex_unlock(&user_mx);
    RET_STD(4, t ? (hwnd ? (id ? id : 1) : id) : 0);
}
S(KillTimer) {
    pthread_mutex_lock(&user_mx);
    int found = 0;
    for (Queue *q = queues; q; q = q->next)
        for (int i = 0; i < q->ntimers; i++) if (q->timers[i].hwnd == ARG(0) && q->timers[i].id == ARG(1)) { q->timers[i--] = q->timers[--q->ntimers]; found = 1; }
    pthread_mutex_unlock(&user_mx);
    RET_STD(2, (uint32_t)found);
}
/* ---- hooks: kept, never called (no system-wide input here) ---- */
static uint32_t hook_next = 0x00050001;
S(SetWindowsHookExA) { static int said; if (said++ < 5) host_log("SetWindowsHookExA(type %d) kept, not called", (int)ARG(0)); RET_STD(4, hook_next++); }
S(SetWindowsHookExW) { static int said; if (said++ < 5) host_log("SetWindowsHookExW(type %d) kept, not called", (int)ARG(0)); RET_STD(4, hook_next++); }
S(UnhookWindowsHookEx) { RET_STD(1, 1); }
S(CallNextHookEx) { RET_STD(4, 0); }

/* ================= cursor, icons, images ================= */
static int cursor_count;
S(ShowCursor) { cursor_count += ARG(0) ? 1 : -1; g_cursor_hidden = cursor_count < 0; RET_STD(1, (uint32_t)cursor_count); }
static uint32_t cur_cursor = 0x00060000u + 32512;
S(SetCursor) { uint32_t o = cur_cursor; cur_cursor = ARG(0); RET_STD(1, o); }
S(GetCursor) { RET_STD(0, cur_cursor); }
S(ClipCursor) { RET_STD(1, 1); }
S(GetClipCursor) { put_rect(ARG(0), 0, 0, (int32_t)g_screen_w, (int32_t)g_screen_h); RET_STD(1, 1); }
S(GetCursorPos) {
    int32_t x, y;
    g_cursor_polled = g_frames;
    cursor_pos(&x, &y);
    M4(ARG(0)) = (uint32_t)x; M4(ARG(0) + 4) = (uint32_t)y; RET_STD(1, 1);
}
S(SetCursorPos) { set_cursor_x = (int32_t)ARG(0); set_cursor_y = (int32_t)ARG(1); RET_STD(2, 1); }
/* CURSORINFO (20): cbSize, flags (CURSOR_SHOWING 1), hCursor, ptScreenPos */
S(GetCursorInfo) {
    uint32_t o = ARG(0); int32_t x, y; cursor_pos(&x, &y);
    M4(o + 4) = cursor_count >= 0; M4(o + 8) = cur_cursor; M4(o + 12) = (uint32_t)x; M4(o + 16) = (uint32_t)y;
    RET_STD(1, 1);
}
/* cursors 0x0006xxxx, icons 0x0007xxxx: handles only (nothing draws them) */
static uint32_t res_handle(uint32_t base, uint32_t name) { static uint32_t next = 0x8000; return base + (name < 0x10000 ? (name & 0x7fff) : next++ & 0xffff); }
S(LoadCursorA) { RET_STD(2, res_handle(0x00060000u, ARG(1))); }
S(LoadCursorW) { RET_STD(2, res_handle(0x00060000u, ARG(1))); }
S(LoadCursorFromFileA) { RET_STD(1, res_handle(0x00060000u, 0x10000)); }
S(LoadCursorFromFileW) { RET_STD(1, res_handle(0x00060000u, 0x10000)); }
S(LoadIconA) { RET_STD(2, res_handle(0x00070000u, ARG(1))); }
S(LoadIconW) { RET_STD(2, res_handle(0x00070000u, ARG(1))); }
S(CopyIcon) { RET_STD(1, ARG(0)); }
S(CreateIconIndirect) { RET_STD(1, res_handle(0x00070000u, 0x10000)); }
S(CreateIconFromResourceEx) { RET_STD(7, res_handle(0x00070000u, 0x10000)); }
S(CreateCursor) { RET_STD(7, res_handle(0x00060000u, 0x10000)); }
S(DestroyIcon) { RET_STD(1, 1); }
S(DestroyCursor) { RET_STD(1, 1); }
/* ICONINFO (20): fIcon, xHotspot, yHotspot, hbmMask, hbmColor */
S(GetIconInfo) {
    uint32_t o = ARG(1); memset(GP(o), 0, 20);
    M4(o) = (ARG(0) & 0xffff0000u) == 0x00070000u;
    RET_STD(2, 1);
}
/* LoadImage(inst, name, type, cx, cy, flags): IMAGE_BITMAP 0 (resource or LR_LOADFROMFILE 0x10),
 * IMAGE_ICON 1, IMAGE_CURSOR 2 */
static uint32_t user_load_image(uint32_t inst, uint32_t name, uint32_t type, uint32_t flags, int wide) {
    if (type == 1) return res_handle(0x00070000u, name);
    if (type == 2) return res_handle(0x00060000u, name);
    if (type != 0) return 0;
    if (flags & 0x10) {
        char g[1024]; if (wide) gw_to_utf8(GP(name), g, sizeof g); else win_ansi_to_utf8(GP(name), g, sizeof g);
        char hp[1200]; win_host_path_a(g, hp, sizeof hp);
        FILE *f = fopen(hp, "rb"); if (!f) { g_last_error = 2; return 0; }
        fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
        if (n < 54 || n > (64 << 20)) { fclose(f); return 0; }
        uint32_t buf = g_malloc((uint32_t)n);
        size_t got = fread(GP(buf), 1, (size_t)n, f); fclose(f);
        uint32_t r = 0;
        if (got == (size_t)n && M1(buf) == 'B' && M1(buf + 1) == 'M') r = gdi_dib_from_packed(buf + 14);
        g_free(buf);
        return r;
    }
    uint32_t nm = name, tmp = 0;
    if (!wide && name >= 0x10000) { tmp = g_malloc(520); char t[256]; win_ansi_to_utf8(GP(name), t, sizeof t); utf8_to_gw(t, GP(tmp), 260); nm = tmp; }
    uint32_t r = win_find_resource(inst, nm, 2);                       /* RT_BITMAP */
    if (tmp) g_free(tmp);
    if (!r) return 0;
    return gdi_dib_from_packed((inst ? inst : G_IMAGE) + M4(r));
}
S(LoadImageA) { RET_STD(6, user_load_image(ARG(0), ARG(1), ARG(2), ARG(5), 0)); }
S(LoadImageW) { RET_STD(6, user_load_image(ARG(0), ARG(1), ARG(2), ARG(5), 1)); }
S(LoadBitmapA) { RET_STD(2, user_load_image(ARG(0), ARG(1), 0, 0, 0)); }

/* ================= strings and resources ================= */
/* LoadString: RT_STRING (6) block id/16+1, entry id%16, each a counted UTF-16 string */
static int load_string(uint32_t inst, uint32_t id, uint32_t buf, uint32_t max, int wide) {
    uint32_t r = win_find_resource(inst, id / 16 + 1, 6);
    if (!r) { if (max && buf) { if (wide) M2(buf) = 0; else M1(buf) = 0; } return 0; }
    uint32_t p = (inst ? inst : G_IMAGE) + M4(r);
    for (uint32_t k = 0; k < id % 16; k++) p += 2 + 2u * M2(p);
    uint32_t len = M2(p);
    if (wide && !max) { M4(buf) = p + 2; return (int)len; }               /* read-only pointer form */
    if (!max) return 0;
    if (len >= max) len = max - 1;
    if (wide) { memcpy(GP(buf), GP(p + 2), len * 2); M2(buf + 2 * len) = 0; return (int)len; }
    gwchar *w = malloc((len + 1) * 2); memcpy(w, GP(p + 2), len * 2); w[len] = 0;
    int n = win_wide_to_mb(1252, w, (int)len, GP(buf), (int)max - 1); M1(buf + (uint32_t)n) = 0;
    free(w);
    return n;
}
S(LoadStringA) { RET_STD(4, (uint32_t)load_string(ARG(0), ARG(1), ARG(2), ARG(3), 0)); }
S(LoadStringW) { RET_STD(4, (uint32_t)load_string(ARG(0), ARG(1), ARG(2), ARG(3), 1)); }
S(wsprintfW) { int n = g_vformat_w(GP(ARG(0)), 1024, GP(ARG(1)), ESP + 12); RET_CDECL(n); }
S(wsprintfA) { int n = g_vformat(GP(ARG(0)), 1025, GP(ARG(1)), ESP + 12); RET_CDECL(n); }
S(wvsprintfA) { int n = g_vformat(GP(ARG(0)), 1025, GP(ARG(1)), ARG(2)); RET_STD(3, n); }
S(wvsprintfW) { int n = g_vformat_w(GP(ARG(0)), 1024, GP(ARG(1)), ARG(2)); RET_STD(3, n); }
S(CharLowerBuffA) { char *s = GP(ARG(0)); for (uint32_t i = 0; i < ARG(1); i++) if (s[i] >= 'A' && s[i] <= 'Z') s[i] += 32; RET_STD(2, ARG(1)); }
S(CharUpperBuffA) { char *s = GP(ARG(0)); for (uint32_t i = 0; i < ARG(1); i++) if (s[i] >= 'a' && s[i] <= 'z') s[i] -= 32; RET_STD(2, ARG(1)); }
S(CharLowerA) { if (ARG(0) < 0x10000) RET_STD(1, (uint32_t)tolower((int)ARG(0))); char *s = GP(ARG(0)); for (; *s; s++) *s = (char)tolower((unsigned char)*s); RET_STD(1, ARG(0)); }
S(CharUpperA) { if (ARG(0) < 0x10000) RET_STD(1, (uint32_t)toupper((int)ARG(0))); char *s = GP(ARG(0)); for (; *s; s++) *s = (char)toupper((unsigned char)*s); RET_STD(1, ARG(0)); }
S(CharNextA) { const char *s = GP(ARG(0)); RET_STD(1, *s ? ARG(0) + 1 : ARG(0)); }
S(CharPrevA) { RET_STD(2, ARG(1) > ARG(0) ? ARG(1) - 1 : ARG(0)); }
S(IsCharAlphaA) { RET_STD(1, isalpha((int)(ARG(0) & 0xff)) != 0); }
S(IsCharAlphaNumericA) { RET_STD(1, isalnum((int)(ARG(0) & 0xff)) != 0); }

/* ================= message boxes and dialogs ================= */
static uint32_t box_answer(uint32_t type) {
    switch (type & 0xF) { case 2: return 5; case 3: case 4: return 6; case 5: return 2; case 6: return 11; default: return 1; }
}
S(MessageBoxA) {
    char t[512] = "", m[2048] = "";
    if (ARG(2)) win_ansi_to_utf8(GP(ARG(2)), t, sizeof t);
    if (ARG(1)) win_ansi_to_utf8(GP(ARG(1)), m, sizeof m);
    host_log("MessageBox: %s: %s", t, m);
    { char st[256]; int o = 0; uint32_t sp = R4(16);   /* code addresses on the stack: who asked */
      for (int i = 0; i < 48 && o < 220; i++) { uint32_t v = M4(sp + i * 4); if (v >= 0x20000000u && v < 0x28000000u) o += snprintf(st + o, sizeof st - o, " %08x", v); }
      host_log("  from:%s", st); }
    RET_STD(4, box_answer(ARG(3)));
}
S(MessageBoxW) {
    char t[512] = "", m[2048] = "";
    if (ARG(2)) gw_to_utf8(GP(ARG(2)), t, sizeof t);
    if (ARG(1)) gw_to_utf8(GP(ARG(1)), m, sizeof m);
    host_log("MessageBox: %s: %s", t, m);
    RET_STD(4, box_answer(ARG(3)));
}
S(MessageBoxExA) { char m[2048] = ""; if (ARG(1)) win_ansi_to_utf8(GP(ARG(1)), m, sizeof m); host_log("MessageBox: %s", m); RET_STD(5, box_answer(ARG(3))); }
S(MessageBeep) { RET_STD(1, 1); }
/* dialogs from templates are not built: the dialog "is cancelled" */
S(DialogBoxParamA) { host_log("DialogBoxParamA(template %08x) not shown: answered IDCANCEL", ARG(1)); RET_STD(5, 2); }
S(DialogBoxParamW) { host_log("DialogBoxParamW(template %08x) not shown: answered IDCANCEL", ARG(1)); RET_STD(5, 2); }
S(CreateDialogParamA) { RET_STD(5, 0); }
S(EndDialog) { RET_STD(2, 1); }
S(GetDlgItem) { RET_STD(2, 0); }
S(GetDlgItemInt) { if (ARG(2)) M4(ARG(2)) = 0; RET_STD(4, 0); }
S(SetDlgItemInt) { RET_STD(4, 1); }
S(SetDlgItemTextA) { RET_STD(3, 1); }
S(GetDlgItemTextA) { if (ARG(3)) M1(ARG(2)) = 0; RET_STD(4, 0); }
S(SendDlgItemMessageA) { RET_STD(5, 0); }
S(CheckDlgButton) { RET_STD(3, 1); }
S(IsDlgButtonChecked) { RET_STD(2, 0); }

/* ================= displays and monitors ================= */
#define HMON 0x00080001u
static const uint32_t modes[][2] = { { 640, 480 }, { 720, 480 }, { 800, 600 }, { 1024, 768 }, { 1152, 864 }, { 1280, 720 }, { 1280, 768 },
    { 1280, 800 }, { 1280, 960 }, { 1280, 1024 }, { 1360, 768 }, { 1366, 768 }, { 1440, 900 }, { 1600, 900 }, { 1600, 1200 },
    { 1680, 1050 }, { 1920, 1080 }, { 1920, 1200 }, { 2560, 1440 }, { 3840, 2160 } };
/* the modes the display offers: every standard mode up to the desktop size, then the desktop */
static int mode_get(uint32_t i, uint32_t *w, uint32_t *h) {
    uint32_t n = 0;
    for (size_t k = 0; k < sizeof modes / sizeof modes[0]; k++) {
        if (modes[k][0] > g_screen_w || modes[k][1] > g_screen_h) continue;
        if (modes[k][0] == g_screen_w && modes[k][1] == g_screen_h) continue;
        if (n++ == i) { *w = modes[k][0]; *h = modes[k][1]; return 1; }
    }
    if (n == i) { *w = g_screen_w; *h = g_screen_h; return 1; }
    return 0;
}
/* DEVMODE: W has 32-char names (offsets as below), A has 32-byte names (64 bytes less in total) */
static int enum_settings(uint32_t mode, uint32_t o, int wide) {
    uint32_t w, h;
    if (mode == 0xffffffffu || mode == 0xfffffffeu) { w = g_screen_w; h = g_screen_h; }
    else if (!mode_get(mode, &w, &h)) return 0;
    uint32_t d = wide ? 0 : 32, f = wide ? 0 : 64;
    uint32_t size = wide ? 220 : 156;
    uint16_t extra = M2(o + 70 - d);
    memset(GP(o), 0, size);
    if (wide) utf8_to_gw("\\\\.\\DISPLAY1", GP(o), 32); else snprintf(GP(o), 32, "\\\\.\\DISPLAY1");
    M2(o + 64 - d) = 0x0401; M2(o + 68 - d) = (uint16_t)size; M2(o + 70 - d) = extra;
    M4(o + 72 - d) = 0x5C0000 | 0x20;                       /* BITSPERPEL, PELSWIDTH/HEIGHT, DISPLAYFREQUENCY, POSITION */
    M4(o + 168 - f) = 32; M4(o + 172 - f) = w; M4(o + 176 - f) = h; M4(o + 184 - f) = 60;
    return 1;
}
S(EnumDisplaySettingsW) { RET_STD(3, (uint32_t)enum_settings(ARG(1), ARG(2), 1)); }
S(EnumDisplaySettingsA) { RET_STD(3, (uint32_t)enum_settings(ARG(1), ARG(2), 0)); }
S(EnumDisplaySettingsExW) { RET_STD(4, (uint32_t)enum_settings(ARG(1), ARG(2), 1)); }
S(EnumDisplaySettingsExA) { RET_STD(4, (uint32_t)enum_settings(ARG(1), ARG(2), 0)); }
/* the display mode does not really change; a mode from the list "succeeds" */
static uint32_t change_settings(uint32_t dm, uint32_t flags, int wide) {
    if (!dm) return 0;
    uint32_t f = wide ? 0 : 64, w = M4(dm + 172 - f), h = M4(dm + 176 - f), fields = M4(dm + (wide ? 72 : 40));
    if (!(fields & 0x180000)) return 0;
    for (uint32_t i = 0;; i++) { uint32_t mw, mh; if (!mode_get(i, &mw, &mh)) break; if (mw == w && mh == h) { host_log("ChangeDisplaySettings(%ux%u, %x): accepted", w, h, flags); return 0; } }
    host_log("ChangeDisplaySettings(%ux%u): not a mode of this display", w, h);
    return 0xfffffffeu;                                                 /* DISP_CHANGE_BADMODE */
}
S(ChangeDisplaySettingsA) { RET_STD(2, change_settings(ARG(0), ARG(1), 0)); }
S(ChangeDisplaySettingsW) { RET_STD(2, change_settings(ARG(0), ARG(1), 1)); }
S(ChangeDisplaySettingsExA) { RET_STD(5, change_settings(ARG(1), ARG(3), 0)); }
S(ChangeDisplaySettingsExW) { RET_STD(5, change_settings(ARG(1), ARG(3), 1)); }
/* DISPLAY_DEVICEA (424): cb, DeviceName[32], DeviceString[128], StateFlags, DeviceID[128], DeviceKey[128] */
static int display_device(uint32_t dev, uint32_t idx, uint32_t o, int wide) {
    char dn[64] = ""; if (dev) { if (wide) gw_to_utf8(GP(dev), dn, sizeof dn); else win_ansi_to_utf8(GP(dev), dn, sizeof dn); }
    if (idx != 0) return 0;
    const char *name, *str, *id; uint32_t flags;
    if (!dn[0]) { name = "\\\\.\\DISPLAY1"; str = "Display Adapter"; flags = 1 | 4; id = "PCI\\VEN_0000&DEV_0000"; }
    else if (!strcasecmp(dn, "\\\\.\\DISPLAY1")) { name = "\\\\.\\DISPLAY1\\Monitor0"; str = "Generic PnP Monitor"; flags = 1 | 2; id = "MONITOR\\Default_Monitor"; }
    else return 0;
    if (wide) {
        uint32_t cb = M4(o); memset(GP(o + 4), 0, cb > 4 && cb <= 840 ? cb - 4 : 836);
        utf8_to_gw(name, GP(o + 4), 32); utf8_to_gw(str, GP(o + 68), 128); M4(o + 324) = flags; utf8_to_gw(id, GP(o + 328), 128);
    } else {
        uint32_t cb = M4(o); memset(GP(o + 4), 0, cb > 4 && cb <= 424 ? cb - 4 : 420);
        snprintf(GP(o + 4), 32, "%s", name); snprintf(GP(o + 36), 128, "%s", str); M4(o + 164) = flags; snprintf(GP(o + 168), 128, "%s", id);
    }
    return 1;
}
S(EnumDisplayDevicesA) { RET_STD(4, (uint32_t)display_device(ARG(0), ARG(1), ARG(2), 0)); }
S(EnumDisplayDevicesW) { RET_STD(4, (uint32_t)display_device(ARG(0), ARG(1), ARG(2), 1)); }
S(MonitorFromPoint) {
    int32_t x = (int32_t)ARG(0), y = (int32_t)ARG(1);
    int in = x >= 0 && y >= 0 && x < (int32_t)g_screen_w && y < (int32_t)g_screen_h;
    RET_STD(3, in || ARG(2) ? HMON : 0);
}
S(MonitorFromWindow) { RET_STD(2, HMON); }
S(MonitorFromRect) { RET_STD(2, HMON); }
/* MONITORINFO (40) / MONITORINFOEXA (72) / MONITORINFOEXW (104) */
static int monitor_info(uint32_t h, uint32_t o, int wide) {
    if (h != HMON) return 0;
    uint32_t cb = M4(o);
    put_rect(o + 4, 0, 0, (int32_t)g_screen_w, (int32_t)g_screen_h); put_rect(o + 20, 0, 0, (int32_t)g_screen_w, (int32_t)g_screen_h);
    M4(o + 36) = 1;                                                     /* MONITORINFOF_PRIMARY */
    if (wide && cb >= 104) utf8_to_gw("\\\\.\\DISPLAY1", GP(o + 40), 32);
    if (!wide && cb >= 72) snprintf(GP(o + 40), 32, "\\\\.\\DISPLAY1");
    return 1;
}
S(GetMonitorInfoA) { RET_STD(2, (uint32_t)monitor_info(ARG(0), ARG(1), 0)); }
S(GetMonitorInfoW) { RET_STD(2, (uint32_t)monitor_info(ARG(0), ARG(1), 1)); }
S(EnumDisplayMonitors) {
    uint32_t r = g_malloc(16); put_rect(r, 0, 0, (int32_t)g_screen_w, (int32_t)g_screen_h);
    guest_call(c, ARG(2), 4, HMON, ARG(0), r, ARG(3));
    g_free(r);
    RET_STD(4, 1);
}
/* the DisplayConfig API (HDR, refresh queries): not supported here */
S(GetDisplayConfigBufferSizes) { if (ARG(1)) M4(ARG(1)) = 0; if (ARG(2)) M4(ARG(2)) = 0; RET_STD(3, 50); }
S(QueryDisplayConfig) { RET_STD(6, 50); }
S(DisplayConfigGetDeviceInfo) { RET_STD(1, 50); }
S(SetProcessDPIAware) { RET_STD(0, 1); }
S(SetProcessDpiAwarenessContext) { RET_STD(1, 1); }
S(GetDpiForWindow) { RET_STD(1, 96); }
S(GetSystemMetrics) {
    uint32_t i = ARG(0), w = g_screen_w, h = g_screen_h, r = 0;
    switch (i) {
    case 0: case 16: case 78: r = w; break;
    case 1: case 79: r = h; break;
    case 17: r = h - 23; break;
    case 2: case 3: r = 17; break;
    case 4: r = 23; break;
    case 5: case 6: r = 1; break;
    case 7: case 8: r = 3; break;
    case 11: case 12: case 13: case 14: r = 32; break;
    case 15: r = 20; break;
    case 19: r = 1; break;
    case 28: case 34: r = 136; break;
    case 29: case 35: r = 39; break;
    case 30: r = 36; break;
    case 31: r = 22; break;
    case 32: case 33: r = 4; break;
    case 36: case 37: case 68: case 69: r = 4; break;
    case 43: r = 3; break;
    case 49: case 50: r = 16; break;
    case 59: case 61: r = w + 16; break;
    case 60: case 62: r = h + 16; break;
    case 63: r = 3; break;
    case 75: r = 1; break;
    case 80: case 81: r = 1; break;
    case 92: r = 4; break;
    default: r = 0;
    }
    RET_STD(1, r);
}
/* SystemParametersInfoA(action, uiParam, pv, winini) */
static uint8_t sticky[8] = { 8, 0, 0, 0, 0xFA, 0x01, 0, 0 }, toggle[8] = { 8, 0, 0, 0, 0x5E, 0, 0, 0 }, filter[24] = { 24, 0, 0, 0, 0x7E };
S(SystemParametersInfoA) {
    uint32_t a = ARG(0), ui = ARG(1), pv = ARG(2);
    switch (a) {
    case 0x30: put_rect(pv, 0, 0, (int32_t)g_screen_w, (int32_t)g_screen_h); break;     /* SPI_GETWORKAREA */
    case 0x10: case 0x1A: case 0x4A: case 0x5F: case 0x2000: if (pv) M4(pv) = a == 0x4A ? 1 : 0; break;
    case 0x03: if (pv) { M4(pv) = 6; M4(pv + 4) = 10; M4(pv + 8) = 1; } break;               /* SPI_GETMOUSE */
    case 0x70: if (pv) M4(pv) = 10; break;                                                 /* SPI_GETMOUSESPEED */
    case 0x16: if (pv) M4(pv) = 1; break;                                                  /* SPI_GETKEYBOARDDELAY */
    case 0x0A: if (pv) M4(pv) = 31; break;                                                 /* SPI_GETKEYBOARDSPEED */
    case 0x68: if (pv) M4(pv) = 3; break;                                                  /* SPI_GETWHEELSCROLLLINES */
    case 0x3A: if (pv) memcpy(GP(pv), sticky, 8); break;                                   /* SPI_GETSTICKYKEYS */
    case 0x3B: if (pv) memcpy(sticky, GP(pv), 8); break;
    case 0x34: if (pv) memcpy(GP(pv), toggle, 8); break;                                   /* SPI_GETTOGGLEKEYS */
    case 0x35: if (pv) memcpy(toggle, GP(pv), 8); break;
    case 0x32: if (pv) memcpy(GP(pv), filter, 24); break;                                  /* SPI_GETFILTERKEYS */
    case 0x33: if (pv) memcpy(filter, GP(pv), 24); break;
    case 0x42: if (pv) { M4(pv + 4) = 0; M4(pv + 8) = 0; } break;                          /* SPI_GETHIGHCONTRAST */
    case 0x29: if (pv && M4(pv) >= 340) { uint32_t n = M4(pv); memset(GP(pv + 4), 0, n - 4); M4(pv + 4) = 1; M4(pv + 8) = 17; M4(pv + 12) = 17; M4(pv + 16) = 22; M4(pv + 20) = 22; } break;
    default:
        if (!(a & 1) || a >= 0x1000) { static int said; if (said++ < 20) host_log("SystemParametersInfoA(%x, %u) not known: no change", a, ui); }
    }
    RET_STD(4, 1);
}
S(SystemParametersInfoW) { RET_STD(4, 1); }

/* ================= clipboard (inside the game only) ================= */
static uint32_t clip_fmt[8], clip_data[8]; static int clip_n;
S(OpenClipboard) { RET_STD(1, 1); }
S(CloseClipboard) { RET_STD(0, 1); }
S(EmptyClipboard) { pthread_mutex_lock(&user_mx); for (int i = 0; i < clip_n; i++) g_free(clip_data[i]); clip_n = 0; pthread_mutex_unlock(&user_mx); RET_STD(0, 1); }
S(SetClipboardData) {
    uint32_t fmt = ARG(0), h = ARG(1);
    pthread_mutex_lock(&user_mx);
    for (int i = 0; i < clip_n; i++) if (clip_fmt[i] == fmt) { g_free(clip_data[i]); clip_data[i] = clip_data[--clip_n]; clip_fmt[i] = clip_fmt[clip_n]; break; }
    if (h && clip_n < 8) { clip_fmt[clip_n] = fmt; clip_data[clip_n] = h; clip_n++; }   /* the system owns the block now */
    pthread_mutex_unlock(&user_mx);
    RET_STD(2, h);
}
S(GetClipboardData) {
    uint32_t fmt = ARG(0), r = 0;
    pthread_mutex_lock(&user_mx);
    for (int i = 0; i < clip_n; i++) if (clip_fmt[i] == fmt) r = clip_data[i];
    if (!r && (fmt == 1 || fmt == 13)) {                       /* CF_TEXT <-> CF_UNICODETEXT */
        for (int i = 0; i < clip_n; i++) {
            if (fmt == 1 && clip_fmt[i] == 13) { char u[8192], a[8192]; gw_to_utf8(GP(clip_data[i]), u, sizeof u); win_utf8_to_ansi(u, a, sizeof a); r = g_strdup(a); }
            if (fmt == 13 && clip_fmt[i] == 1) { char u[8192]; win_ansi_to_utf8(GP(clip_data[i]), u, sizeof u); size_t n = strlen(u) + 1; r = g_malloc((uint32_t)n * 2); utf8_to_gw(u, GP(r), n); }
            if (r && clip_n < 8) { clip_fmt[clip_n] = fmt; clip_data[clip_n] = r; clip_n++; break; }
        }
    }
    pthread_mutex_unlock(&user_mx);
    RET_STD(1, r);
}
S(IsClipboardFormatAvailable) {
    int r = 0; pthread_mutex_lock(&user_mx);
    for (int i = 0; i < clip_n; i++) if (clip_fmt[i] == ARG(0) || ((ARG(0) == 1 || ARG(0) == 13) && (clip_fmt[i] == 1 || clip_fmt[i] == 13))) r = 1;
    pthread_mutex_unlock(&user_mx);
    RET_STD(1, (uint32_t)r);
}
S(GetClipboardOwner) { RET_STD(0, 0); }
S(GetOpenClipboardWindow) { RET_STD(0, 0); }
S(GetProcessWindowStation) { RET_STD(0, 0x00090001u); }
S(GetUserObjectInformationA) { if (ARG(4)) M4(ARG(4)) = 0; RET_STD(5, 1); }
S(GetUserObjectInformationW) { if (ARG(2) && ARG(3) >= 12 && ARG(1) == 1) { M4(ARG(2)) = 1; M4(ARG(2) + 4) = 0; M4(ARG(2) + 8) = 1; } if (ARG(4)) M4(ARG(4)) = 12; RET_STD(5, 1); }
S(GetLastInputInfo) { M4(ARG(0) + 4) = msg_time(); RET_STD(1, 1); }
S(GetDoubleClickTime) { RET_STD(0, 500); }
S(GetCaretBlinkTime) { RET_STD(0, 530); }
S(CreateCaret) { RET_STD(4, 1); }
S(DestroyCaret) { RET_STD(0, 1); }
S(SetCaretPos) { RET_STD(2, 1); }
S(ShowCaret) { RET_STD(1, 1); }
S(HideCaret) { RET_STD(1, 1); }
S(GetMenu) { RET_STD(1, 0); }
S(SetMenu) { RET_STD(2, 1); }
S(GetSystemMenu) { RET_STD(2, 0); }
S(EnableMenuItem) { RET_STD(3, 0xffffffffu); }
S(DrawMenuBar) { RET_STD(1, 1); }
S(DestroyMenu) { RET_STD(1, 1); }
S(UserHandleGrantAccess) { RET_STD(3, 1); }
S(ChangeWindowMessageFilter) { RET_STD(2, 1); }
S(ChangeWindowMessageFilterEx) { RET_STD(4, 1); }
S(RegisterDeviceNotificationA) { RET_STD(3, 0x000A0001u); }
S(RegisterDeviceNotificationW) { RET_STD(3, 0x000A0001u); }
S(UnregisterDeviceNotification) { RET_STD(1, 1); }
S(LockWindowUpdate) { RET_STD(1, 1); }
S(SetWindowRgn) { RET_STD(3, 1); }
S(SetLayeredWindowAttributes) { RET_STD(4, 1); }
S(ShowOwnedPopups) { RET_STD(2, 1); }
S(OpenIcon) { show_window(c, ARG(0), 9); RET_STD(1, 1); }
S(CloseWindow) { show_window(c, ARG(0), 6); RET_STD(1, 1); }
S(AllowSetForegroundWindow) { RET_STD(1, 1); }
S(LockSetForegroundWindow) { RET_STD(1, 1); }
S(SwitchToThisWindow) { activate(c, ARG(0)); RET_STD(2, 0); }

const ShimEnt shims_user[] = {
    E(DefWindowProcW), E(DefWindowProcA), E(CallWindowProcA), E(CallWindowProcW),
    E(RegisterClassA), E(RegisterClassW), E(RegisterClassExA), E(RegisterClassExW), E(UnregisterClassA), E(UnregisterClassW),
    E(GetClassInfoA), E(GetClassInfoW), E(GetClassInfoExA), E(GetClassInfoExW),
    E(CreateWindowExA), E(CreateWindowExW), E(DestroyWindow), E(ShowWindow), E(UpdateWindow), E(SetWindowPos), E(MoveWindow),
    E(BringWindowToTop), E(SetForegroundWindow), E(GetForegroundWindow), E(SetActiveWindow), E(GetActiveWindow), E(SetFocus),
    E(GetFocus), E(SetCapture), E(GetCapture), E(ReleaseCapture), E(EnableWindow), E(IsWindow), E(IsWindowEnabled),
    E(IsWindowUnicode), E(IsWindowVisible), E(IsIconic), E(IsZoomed), E(FlashWindow), E(FlashWindowEx), E(GetDesktopWindow),
    E(GetShellWindow), E(GetParent), E(GetAncestor), E(IsChild), E(GetTopWindow), E(GetWindow), E(EnumWindows),
    E(EnumChildWindows), E(EnumThreadWindows), E(FindWindowA), E(FindWindowW), E(FindWindowExA), E(FindWindowExW),
    E(GetClassNameW), E(GetClassNameA), E(GetWindowTextW), E(GetWindowTextA), E(GetWindowTextLengthW), E(SetWindowTextA),
    E(SetWindowTextW), E(GetWindowThreadProcessId), E(GetWindowLongA), E(GetWindowLongW), E(SetWindowLongA), E(SetWindowLongW),
    E(GetClassLongA), E(GetClassLongW), E(SetClassLongA), E(SetClassLongW), E(SetPropA), E(GetPropA), E(RemovePropA),
    E(GetClientRect), E(GetWindowRect), E(GetWindowInfo), E(ClientToScreen), E(ScreenToClient), E(MapWindowPoints),
    E(AdjustWindowRect), E(AdjustWindowRectEx), E(SetRect), E(SetRectEmpty), E(OffsetRect), E(CopyRect), E(InflateRect),
    E(IsRectEmpty), E(PtInRect), E(IntersectRect), E(WindowFromPoint), E(ChildWindowFromPoint),
    E(GetDC), E(GetDCEx), E(GetWindowDC), E(ReleaseDC), E(BeginPaint), E(EndPaint), E(InvalidateRect), E(ValidateRect),
    E(RedrawWindow), E(FillRect), E(FrameRect), E(DrawTextW), E(DrawTextA), E(DrawIconEx), E(DrawIcon), E(GetSysColor),
    E(GetSysColorBrush),
    E(RegisterWindowMessageA), E(RegisterWindowMessageW), E(SendMessageA), E(SendMessageW), E(SendMessageTimeoutA),
    E(SendMessageTimeoutW), E(SendNotifyMessageA), E(SendNotifyMessageW), E(PostMessageA), E(PostMessageW),
    E(PostThreadMessageA), E(PostThreadMessageW), E(PostQuitMessage), E(GetMessageExtraInfo), E(GetMessageTime),
    E(GetMessagePos), E(InSendMessage), E(ReplyMessage), E(WaitMessage),
    E(MapVirtualKeyW), E(MapVirtualKeyA), E(MapVirtualKeyExA), E(MapVirtualKeyExW), E(GetKeyState), E(GetAsyncKeyState),
    E(GetKeyboardState), E(GetKeyNameTextW), E(GetKeyNameTextA), E(GetKeyboardLayout), E(GetKeyboardLayoutList),
    E(LoadKeyboardLayoutA), E(LoadKeyboardLayoutW), E(ActivateKeyboardLayout), E(GetKeyboardLayoutNameA), E(GetKeyboardType),
    E(VkKeyScanA), E(TranslateMessage), E(SendInput), E(keybd_event), E(mouse_event), E(GetRawInputData),
    E(RegisterRawInputDevices), E(GetRawInputDeviceList), E(TrackMouseEvent), E(AttachThreadInput), E(GetGUIThreadInfo),
    E(PeekMessageW), E(PeekMessageA), E(GetMessageW), E(GetMessageA), E(DispatchMessageW), E(DispatchMessageA),
    E(IsDialogMessageA), E(IsDialogMessageW), E(TranslateAcceleratorA), E(TranslateAcceleratorW),
    E(MsgWaitForMultipleObjects), E(MsgWaitForMultipleObjectsEx), E(GetQueueStatus), E(GetInputState),
    E(SetTimer), E(KillTimer), E(SetWindowsHookExA), E(SetWindowsHookExW), E(UnhookWindowsHookEx), E(CallNextHookEx),
    E(ShowCursor), E(SetCursor), E(GetCursor), E(ClipCursor), E(GetClipCursor), E(GetCursorPos), E(SetCursorPos),
    E(GetCursorInfo), E(LoadCursorA), E(LoadCursorW), E(LoadCursorFromFileA), E(LoadCursorFromFileW), E(LoadIconA),
    E(LoadIconW), E(CopyIcon), E(CreateIconIndirect), E(CreateIconFromResourceEx), E(CreateCursor), E(DestroyIcon),
    E(DestroyCursor), E(GetIconInfo), E(LoadImageA), E(LoadImageW), E(LoadBitmapA),
    E(LoadStringA), E(LoadStringW), E(wsprintfW), E(wsprintfA), E(wvsprintfA), E(wvsprintfW), E(CharLowerBuffA),
    E(CharUpperBuffA), E(CharLowerA), E(CharUpperA), E(CharNextA), E(CharPrevA), E(IsCharAlphaA), E(IsCharAlphaNumericA),
    E(MessageBoxA), E(MessageBoxW), E(MessageBoxExA), E(MessageBeep), E(DialogBoxParamA), E(DialogBoxParamW),
    E(CreateDialogParamA), E(EndDialog), E(GetDlgItem), E(GetDlgItemInt), E(SetDlgItemInt), E(SetDlgItemTextA),
    E(GetDlgItemTextA), E(SendDlgItemMessageA), E(CheckDlgButton), E(IsDlgButtonChecked),
    E(EnumDisplaySettingsW), E(EnumDisplaySettingsA), E(EnumDisplaySettingsExW), E(EnumDisplaySettingsExA),
    E(ChangeDisplaySettingsA), E(ChangeDisplaySettingsW), E(ChangeDisplaySettingsExA), E(ChangeDisplaySettingsExW),
    E(EnumDisplayDevicesA), E(EnumDisplayDevicesW), E(MonitorFromPoint), E(MonitorFromWindow), E(MonitorFromRect),
    E(GetMonitorInfoA), E(GetMonitorInfoW), E(EnumDisplayMonitors), E(GetDisplayConfigBufferSizes), E(QueryDisplayConfig),
    E(DisplayConfigGetDeviceInfo), E(SetProcessDPIAware), E(SetProcessDpiAwarenessContext), E(GetDpiForWindow),
    E(GetSystemMetrics), E(SystemParametersInfoA), E(SystemParametersInfoW),
    E(OpenClipboard), E(CloseClipboard), E(EmptyClipboard), E(SetClipboardData), E(GetClipboardData),
    E(IsClipboardFormatAvailable), E(GetClipboardOwner), E(GetOpenClipboardWindow), E(GetProcessWindowStation),
    E(GetUserObjectInformationA), E(GetUserObjectInformationW), E(GetLastInputInfo), E(GetDoubleClickTime),
    E(GetCaretBlinkTime), E(CreateCaret), E(DestroyCaret), E(SetCaretPos), E(ShowCaret), E(HideCaret), E(GetMenu), E(SetMenu),
    E(GetSystemMenu), E(EnableMenuItem), E(DrawMenuBar), E(DestroyMenu), E(UserHandleGrantAccess),
    E(ChangeWindowMessageFilter), E(ChangeWindowMessageFilterEx), E(RegisterDeviceNotificationA),
    E(RegisterDeviceNotificationW), E(UnregisterDeviceNotification), E(LockWindowUpdate), E(SetWindowRgn),
    E(SetLayeredWindowAttributes), E(ShowOwnedPopups), E(OpenIcon), E(CloseWindow), E(AllowSetForegroundWindow),
    E(LockSetForegroundWindow), E(SwitchToThisWindow),
    { 0, 0, 0 }
};

/* the address GetWindowLong(GWL_WNDPROC) gives for a window that has no procedure of its own */
uint32_t user_def_proc_stub(void) {
    if (!def_proc_stub) def_proc_stub = stub_new("USER32", "DefWindowProcW", def_proc_shim);
    return def_proc_stub;
}
