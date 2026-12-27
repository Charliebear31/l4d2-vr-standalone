/* Scripted input for test runs: FGM_INPUT="frame:action[;frame:action...]", each action held
 * for 10 presented frames (or N with a "/N" suffix, e.g. key=11/300), on top of the real input.
 *   click        left mouse button
 *   key=HEX      DirectInput key code (1C = Enter, 01 = Esc, 39 = Space, C8/D0 = Up/Down)
 *   pad=HEX      XInput button mask (1000 = A, 2000 = B, 0010 = Start, 0001/0002 = D-pad up/down)
 *   move=X,Y     put the cursor there (GetCursorPos, and once as a DirectInput mouse delta)
 *   stick=X,Y    left stick, -100..100 each (up is +Y, as XInput)
 * Platform independent: the DirectInput and XInput shims call it after the platform layer. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "host.h"

extern volatile unsigned long long g_frames;
typedef struct { unsigned long long at; int kind; uint32_t v; int x, y, done, hold; } Act;   /* kind 1 click, 2 key, 3 pad, 4 move */
extern uint32_t g_screen_w, g_screen_h;
static int cur_x = -1, cur_y = -1, sent_x, sent_y;
static Act acts[256]; static int nacts, parsed;

static void parse(void) {
    parsed = 1;
    const char *s = getenv("FGM_INPUT");
    while (s && *s && nacts < 256) {
        Act a = { 0 }; char what[32] = { 0 }; int used = 0;
        if (sscanf(s, "%llu:%31[^;]%n", &a.at, what, &used) < 2) break;
        char *sl = strchr(what, '/');                  /* "key=11/300": hold for 300 frames */
        a.hold = 10;
        if (sl) { a.hold = atoi(sl + 1); *sl = 0; }
        if (!strcmp(what, "click")) a.kind = 1;
        else if (!strncmp(what, "key=", 4)) { a.kind = 2; a.v = (uint32_t)strtoul(what + 4, 0, 16); }
        else if (!strncmp(what, "pad=", 4)) { a.kind = 3; a.v = (uint32_t)strtoul(what + 4, 0, 16); }
        else if (!strncmp(what, "move=", 5) && sscanf(what + 5, "%d,%d", &a.x, &a.y) == 2) a.kind = 4;
        else if (!strncmp(what, "stick=", 6) && sscanf(what + 6, "%d,%d", &a.x, &a.y) == 2) a.kind = 5;   /* left stick, -100..100 */
        else if (!strncmp(what, "rstick=", 7) && sscanf(what + 7, "%d,%d", &a.x, &a.y) == 2) a.kind = 6;  /* right stick */
        else if (!strncmp(what, "lt=", 3)) { a.kind = 7; a.v = (uint32_t)strtoul(what + 3, 0, 10); }   /* left trigger 0..255 */
        else if (!strncmp(what, "rt=", 3)) { a.kind = 8; a.v = (uint32_t)strtoul(what + 3, 0, 10); }   /* right trigger 0..255 */
        if (a.kind) { acts[nacts++] = a; host_log("input script: frame %llu %s", a.at, what); }
        s += used; if (*s == ';') s++;
    }
}
static int active(const Act *a) { return g_frames >= a->at && g_frames < a->at + (unsigned)a->hold; }

void script_keys(uint8_t dik[256]) {
    if (!parsed) parse();
    for (int i = 0; i < nacts; i++) if (acts[i].kind == 2 && active(&acts[i])) dik[acts[i].v & 0xff] = 0x80;
}
static void moves(void) {
    for (int i = 0; i < nacts; i++) if (acts[i].kind == 4 && g_frames >= acts[i].at && !acts[i].done) { acts[i].done = 1; cur_x = acts[i].x; cur_y = acts[i].y; }
}
void script_mouse(int32_t *dx, int32_t *dy, uint8_t b[4]) {
    if (!parsed) parse();
    moves();
    for (int i = 0; i < nacts; i++) if (acts[i].kind == 1 && active(&acts[i])) b[0] = 0x80;
    if (cur_x >= 0) {   /* relative motion toward the scripted spot, from the screen centre */
        int tx = cur_x - (int)g_screen_w / 2, ty = cur_y - (int)g_screen_h / 2;
        *dx += tx - sent_x; *dy += ty - sent_y; sent_x = tx; sent_y = ty;
    }
}
/* GetCursorPos: the scripted spot, if any (returns 1) */
int script_cursor(int32_t *x, int32_t *y) {
    if (!parsed) parse();
    moves();
    if (cur_x < 0) return 0;
    *x = cur_x; *y = cur_y; return 1;
}
/* XINPUT_STATE: dwPacketNumber, then wButtons. Returns 1 if the script holds a button (pad 0). */
/* FGM_AUTOBOOT=first,last,every: press A every `every` frames from frame `first` to `last`, to go
 * through the title, menus (their default choices: Story Mode, first save, NEW GAME) and the
 * cutscenes into the first level. Stops for good as soon as a real pad button is pressed. */
static int autoboot_parsed, ab_first, ab_last, ab_every, ab_off;
volatile unsigned long long g_level_opened;   /* frame+1 when the first FGUY/Levels file was opened (shims_kernel.c) */
static uint16_t autoboot(const uint8_t *state) {
    if (!autoboot_parsed) {
        autoboot_parsed = 1;
        const char *e = getenv("FGM_AUTOBOOT");
        if (e && sscanf(e, "%d,%d,%d", &ab_first, &ab_last, &ab_every) == 3 && ab_every > 10)
            host_log("autoboot: A every %d frames, frames %d..%d (any real button stops it)", ab_every, ab_first, ab_last);
        else ab_off = 1;
    }
    if (ab_off) return 0;
    uint16_t real; memcpy(&real, state + 4, 2);
    /* only face buttons and Start count as the player taking over: holding a Touch controller
     * squeezes its grip (LB/RB), which must not stop the boot */
    if (real & 0xF010) { ab_off = 1; host_log("autoboot: stopped at frame %llu (player pressed buttons %04x)", g_frames, real); return 0; }
    long long f = (long long)g_frames;
    /* the level is loading: stop (A would only make the player jump once it is in) */
    if (g_level_opened && f > (long long)g_level_opened + 60) { ab_off = 1; host_log("autoboot: level loading, stopped at frame %llu", g_frames); return 0; }
    if (f > ab_last) { ab_off = 1; host_log("autoboot: done at frame %llu", g_frames); return 0; }
    return f >= ab_first && (f - ab_first) % ab_every < 10 ? 0x1000 : 0;
}
/* FGM_AUTOFIRE=delay,frames (test runs): hold the right trigger (fire) for `frames` frames,
 * starting `delay` frames after the first level file opened; in bursts of 40 on / 20 off */
static int autofire(void) {
    static int parsed_af = 0, d = -1, len = 0;
    if (!parsed_af) { parsed_af = 1; const char *e = getenv("FGM_AUTOFIRE"); if (!e || sscanf(e, "%d,%d", &d, &len) != 2) d = -1; else host_log("autofire: RT from %d frames after the level opens, %d frames", d, len); }
    if (d < 0 || !g_level_opened) return 0;
    long long t = (long long)g_frames - (long long)g_level_opened - d;
    return t >= 0 && t < len && t % 60 < 40;
}
/* FGM_TITLE_SKIP=first,every (Quest default 600,60; skips the press-a-key
 * screen): A every `every` frames from frame `first` until the title is passed (the
 * game opens the save, shims_kernel.c). Unlike autoboot, the player's own buttons do not stop it. */
static uint16_t title_skip(void) {
    static int p, first, every;
    extern volatile int g_title_passed;
    if (!p) { p = 1; const char *e = getenv("FGM_TITLE_SKIP"); if (!e || sscanf(e, "%d,%d", &first, &every) != 2 || every < 20) every = 0; else host_log("title skip: A every %d frames from frame %d until the title is passed", every, first); }
    if (!every || g_title_passed) return 0;
    long long f = (long long)g_frames;
    return f >= first && (f - first) % every < 6 ? 0x1000 : 0;
}
int script_pad(uint32_t user, uint8_t *state) {
    if (!parsed) parse();
    if (user == 0 && autofire()) state[7] = 255;   /* bRightTrigger */
    uint16_t btn = user == 0 ? (uint16_t)(autoboot(state) | title_skip()) : 0;
    for (int i = 0; i < nacts; i++) if (acts[i].kind == 3 && active(&acts[i])) btn |= (uint16_t)acts[i].v;
    if (btn && user == 0 && !nacts) {   /* autoboot only: pad 0 is there */
        uint16_t cur; memcpy(&cur, state + 4, 2); cur |= btn; memcpy(state + 4, &cur, 2);
        uint32_t pk = (uint32_t)g_frames; memcpy(state, &pk, 4);
        return 1;
    }
    if (user != 0 || !nacts || getenv("FGM_NO_PAD")) return 0;   /* FGM_NO_PAD: no gamepad, like a real keyboard+mouse player */
    uint16_t cur; memcpy(&cur, state + 4, 2); cur |= btn; memcpy(state + 4, &cur, 2);
    for (int i = 0; i < nacts; i++) if (acts[i].kind == 5 && active(&acts[i])) {   /* sThumbLX/LY at +8/+10 */
        int16_t lx = (int16_t)(acts[i].x * 327), ly = (int16_t)(acts[i].y * 327);
        memcpy(state + 8, &lx, 2); memcpy(state + 10, &ly, 2);
    }
    for (int i = 0; i < nacts; i++) if (acts[i].kind == 6 && active(&acts[i])) {   /* sThumbRX/RY at +12/+14 */
        int16_t rx = (int16_t)(acts[i].x * 327), ry = (int16_t)(acts[i].y * 327);
        memcpy(state + 12, &rx, 2); memcpy(state + 14, &ry, 2);
    }
    for (int i = 0; i < nacts; i++) if ((acts[i].kind == 7 || acts[i].kind == 8) && active(&acts[i])) state[acts[i].kind == 7 ? 6 : 7] = (uint8_t)acts[i].v;
    uint32_t pk = (uint32_t)g_frames; memcpy(state, &pk, 4);
    return 1;
}
