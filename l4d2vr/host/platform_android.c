/* Quest platform: no desktop window, keyboard or mouse (the game is played through the VR
 * controllers: shims_openvr.c); sound through AAudio. */
#include <aaudio/AAudio.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "host.h"

void *platform_window(int w, int h) { (void)w; (void)h; return (void *)1; }
void platform_pump(void) {}
void platform_keys(uint8_t dik[256]) { memset(dik, 0, 256); }
void platform_mouse(int32_t *dx, int32_t *dy, int32_t *dz, uint8_t b[4]) { *dx = *dy = *dz = 0; memset(b, 0, 4); }
int platform_cursor(int32_t *x, int32_t *y, int32_t sw, int32_t sh) { *x = sw / 2; *y = sh / 2; return 0; }
int platform_capture_window(const char *path) { (void)path; return 0; }
/* The Touch controllers as an Xbox pad, only while no eye image is being submitted (the main
 * menu is an overlay then): the mod's menu takes only laser clicks, and the game's own menu
 * moves with a pad (the joysticks did nothing on the main menu). In game the
 * pad is "not connected", so the mod's VR actions stay the only input. */
#include "vr_backend.h"
extern volatile unsigned long long g_vr_submits;
uint32_t platform_xinput_get(uint32_t user, void *state) {
    static unsigned long long last_sub; static double last_change = -10;
    double now = vrb_seconds();
    if (g_vr_submits != last_sub) { last_sub = g_vr_submits; last_change = now; }
    if (user != 0 || now - last_change < 1.0) return 1167;              /* ERROR_DEVICE_NOT_CONNECTED */
    VrbPads p; vrb_pads(&p);
    static uint32_t packet; uint8_t s[16] = { 0 };
    uint16_t b = 0;
    if (p.btn & VRB_A) b |= 0x1000;
    if (p.btn & VRB_B) b |= 0x2000;
    if (p.btn & VRB_X) b |= 0x4000;
    if (p.btn & VRB_Y) b |= 0x8000;
    if (p.btn & VRB_MENU) b |= 0x0010;
    if (p.btn & VRB_LSTICK) b |= 0x0040;
    if (p.btn & VRB_RSTICK) b |= 0x0080;
    if (p.btn & VRB_LGRIP) b |= 0x0100;
    if (p.btn & VRB_RGRIP) b |= 0x0200;
    /* either stick moves the menu: the stronger one is the left stick, the other the right */
    int m = fabsf(p.stick[1][0]) + fabsf(p.stick[1][1]) > fabsf(p.stick[0][0]) + fabsf(p.stick[0][1]);
    int16_t ax[4];
    for (int i = 0; i < 4; i++) {
        float v = p.stick[i < 2 ? m : !m][i & 1];
        if (v > 1) v = 1; if (v < -1) v = -1;
        ax[i] = (int16_t)(v * 32767);
    }
    uint32_t pk = ++packet; memcpy(s, &pk, 4); memcpy(s + 4, &b, 2);
    s[6] = (uint8_t)(p.trigger[0] * 255); s[7] = (uint8_t)(p.trigger[1] * 255);
    memcpy(s + 8, ax, 8);
    memcpy(state, s, 16);
    return 0;
}
uint32_t platform_xinput_set(uint32_t user, void *vib) { (void)user; (void)vib; return 1167; }

typedef void (*AudioFill)(uint8_t *dst, uint32_t bytes);   /* as platform_win.c (C11 allows the repeat) */
/* 16-bit interleaved PCM pulled from the game's mixer (shims_win_mm.c) on AAudio's thread */
typedef struct { AudioFill fill; uint32_t frame_bytes; } Stream;
static aaudio_data_callback_result_t audio_cb(AAudioStream *st, void *user, void *data, int32_t frames) {
    (void)st; Stream *s = user;
    s->fill(data, (uint32_t)frames * s->frame_bytes);
    /* output gain: the game mixes at full scale and the headset speakers were far too loud at the
     * game's default volume 1.0. L4D2_VOLUME=0..1 in env.txt, default 0.5. */
    static int gain = -1;
    if (gain < 0) { const char *e = getenv("L4D2_VOLUME"); double v = e ? atof(e) : 0.5; if (v < 0) v = 0; if (v > 1) v = 1; gain = (int)(v * 32768); }
    if (gain < 32768) { int16_t *p = data; for (uint32_t i = 0, n = (uint32_t)frames * s->frame_bytes / 2; i < n; i++) p[i] = (int16_t)((p[i] * gain) >> 15); }
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}
static void audio_error(AAudioStream *st, void *user, aaudio_result_t err) {
    (void)st; (void)user; host_log("audio: stream error %d", (int)err);
}
int platform_audio_open(uint32_t rate, uint32_t channels, AudioFill fill) {
    AAudioStreamBuilder *b;
    if (AAudio_createStreamBuilder(&b) != AAUDIO_OK) return 0;
    Stream *s = calloc(1, sizeof *s);
    s->fill = fill; s->frame_bytes = channels * 2;
    AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
    AAudioStreamBuilder_setChannelCount(b, (int32_t)channels);
    AAudioStreamBuilder_setSampleRate(b, (int32_t)rate);
    AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    AAudioStreamBuilder_setSharingMode(b, AAUDIO_SHARING_MODE_SHARED);
    AAudioStreamBuilder_setDataCallback(b, audio_cb, s);
    AAudioStreamBuilder_setErrorCallback(b, audio_error, s);
    AAudioStream *st = NULL;
    aaudio_result_t r = AAudioStreamBuilder_openStream(b, &st);
    AAudioStreamBuilder_delete(b);
    if (r != AAUDIO_OK) { host_log("audio: AAudio open failed (%d)", (int)r); free(s); return 0; }
    r = AAudioStream_requestStart(st);
    host_log("audio: AAudio %u Hz %u channels, start %d", rate, channels, (int)r);
    return r == AAUDIO_OK;
}
