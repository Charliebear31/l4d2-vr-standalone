/* PC test backend for the OpenVR stand-in: a Quest 2 shaped headset standing still at 1.7 m,
 * controllers held in front, frames paced at 72 Hz. Buttons come from the keyboard while the game
 * window has focus (or always with L4D2_VR_KEYS=1):
 *   right trigger Enter, right grip Shift, A Space, B Backspace, left trigger Ctrl, left grip Q,
 *   X Tab, Y Escape, left stick WASD, right stick arrows, stick clicks F / R.
 * Submitted eyes are counted, not shown (the Quest backend shows them). */
#include "vr_backend.h"
#include <windows.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void host_log(const char *fmt, ...);
static LARGE_INTEGER qpf, t0;
static double next_frame, hz = 72.0;
static unsigned long long submits, frames;

double vrb_seconds(void) {
    LARGE_INTEGER n; QueryPerformanceCounter(&n);
    if (!qpf.QuadPart) { QueryPerformanceFrequency(&qpf); t0 = n; }
    return (double)(n.QuadPart - t0.QuadPart) / (double)qpf.QuadPart;
}
int vrb_init(char *err, unsigned errn) {
    (void)err; (void)errn;
    const char *e = getenv("L4D2_VR_HZ"); if (e && atof(e) > 10) hz = atof(e);
    next_frame = vrb_seconds();
    return 1;
}
void vrb_shutdown(void) { host_log("vr desk: %llu frames, %llu eye submits", frames, submits); }
void vrb_render_size(uint32_t *w, uint32_t *h) { *w = 1832; *h = 1920; }   /* Quest 2 default eye buffer */
void vrb_eye_tangents(int eye, float *l, float *r, float *t, float *b) {
    float in = 0.90f, out = 1.19f;   /* about 42 deg nasal, 50 deg temporal */
    *l = eye == 0 ? -out : -in; *r = eye == 0 ? in : out; *t = -1.07f; *b = 1.33f;
}
void vrb_eye_to_head(int eye, float m[3][4]) {
    memset(m, 0, 48); m[0][0] = m[1][1] = m[2][2] = 1; m[0][3] = eye == 0 ? -0.0315f : 0.0315f;
}
float vrb_display_hz(void) { return (float)hz; }
void vrb_vk_device(void *instance, void *physdev, void *device, uint32_t qfamily) { (void)instance; (void)physdev; (void)device; (void)qfamily; }
const char *vrb_name(void) { return "Oculus Quest2 (desk test)"; }

static void pose_at(VrbPose *p, float x, float y, float z, float pitch_deg) {
    memset(p, 0, sizeof *p);
    float a = pitch_deg * 3.14159265f / 180.0f, c = cosf(a), s = sinf(a);
    p->m[0][0] = 1; p->m[1][1] = c; p->m[1][2] = -s; p->m[2][1] = s; p->m[2][2] = c;
    p->m[0][3] = x; p->m[1][3] = y; p->m[2][3] = z; p->valid = 1;
}
void vrb_wait_frame(void) {
    double now = vrb_seconds(), per = 1.0 / hz;
    next_frame += per;
    if (next_frame < now) next_frame = now;          /* fell behind: don't run ahead to catch up */
    double wait = next_frame - now;
    if (wait > 0.002) Sleep((DWORD)((wait - 0.001) * 1000));
    while (vrb_seconds() < next_frame) SwitchToThread();
    frames++;
}
void vrb_poses(VrbPose out[3], float extra) {
    (void)extra;
    pose_at(&out[0], 0, 1.7f, 0, 0);
    pose_at(&out[1], -0.18f, 1.25f, -0.35f, 0);
    pose_at(&out[2], 0.18f, 1.25f, -0.35f, 0);
}
void vrb_aim_poses(VrbPose out[2]) {   /* Touch aim rays point a little down from the grip */
    pose_at(&out[0], -0.18f, 1.27f, -0.40f, -10);
    pose_at(&out[1], 0.18f, 1.27f, -0.40f, -10);
}
static int key(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }
static int keys_on(void) {
    const char *e = getenv("L4D2_VR_KEYS");
    if (e && *e == '1') return 1;
    DWORD pid = 0; GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    return pid == GetCurrentProcessId();
}
void vrb_pads(VrbPads *p) {
    memset(p, 0, sizeof *p);
    if (!keys_on()) return;
    p->stick[0][0] = (float)(key('D') - key('A')); p->stick[0][1] = (float)(key('W') - key('S'));
    p->stick[1][0] = (float)(key(VK_RIGHT) - key(VK_LEFT)); p->stick[1][1] = (float)(key(VK_UP) - key(VK_DOWN));
    if (key(VK_RETURN)) { p->btn |= VRB_RTRIGGER; p->trigger[1] = 1; }
    if (key(VK_CONTROL)) { p->btn |= VRB_LTRIGGER; p->trigger[0] = 1; }
    if (key(VK_SHIFT)) { p->btn |= VRB_RGRIP; p->grip[1] = 1; }
    if (key('Q')) { p->btn |= VRB_LGRIP; p->grip[0] = 1; }
    if (key(VK_SPACE)) p->btn |= VRB_A;
    if (key(VK_BACK)) p->btn |= VRB_B;
    if (key(VK_TAB)) p->btn |= VRB_X;
    if (key(VK_ESCAPE)) p->btn |= VRB_Y;
    if (key('F')) p->btn |= VRB_LSTICK;
    if (key('R')) p->btn |= VRB_RSTICK;
    p->touch = p->btn;
}
void vrb_haptic(int hand, float secs, float freq, float amp) { (void)hand; (void)secs; (void)freq; (void)amp; }
void vrb_main_mark(void) {}
void vrb_eye_pose(const float *head34) { (void)head34; }
void vrb_submit_eye(int eye, const VrbVkTex *t, const float bounds[4]) {
    (void)bounds;
    if (!submits) host_log("vr desk: first eye %d submit: image %llx %ux%u fmt %u", eye, (unsigned long long)t->image, t->width, t->height, t->format);
    submits++;
}
void vrb_end_frame(const VrbQuad *q, unsigned n) { (void)q; (void)n; }
const char *vrb_vk_instance_exts(void) { return ""; }
const char *vrb_vk_device_exts(void) { return ""; }
