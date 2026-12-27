/* OpenVR for the headset: openvr_api.dll is not loaded (there is no SteamVR on the Quest); its
 * exports are these shims and the interfaces the mod asks for (IVRSystem_022, IVRCompositor_028,
 * IVRInput_010, IVROverlay_027, IVRRenderModels_006, IVRApplications_007, ...) are guest objects
 * whose vtable slots are host stubs. openvr_sigs.h (tools/gen-openvr-sigs.py, from the mod's own
 * openvr_capi.h) gives each slot its 32-bit thiscall signature, so a method without code here still
 * pops its arguments and answers 0.
 *
 * What SteamVR did for the mod and this file does instead:
 *  - tracking: HMD = device 0, left Touch = 1, right Touch = 2, standing (floor) space;
 *  - SteamVR Input: reads the mod's action manifest and bindings_oculus_touch.json (the user folder
 *    can override it, the layered file system picks that first) and evaluates button / joystick /
 *    dpad bindings on the Touch controllers;
 *  - overlays: kept here and handed to the compositor as quads each frame; Mouse-input overlays get
 *    the SteamVR laser pointer (MouseMove / MouseButtonDown / Up events in mouse-scale units, y up)
 *    from the controller aim ray, trigger = left button. The game's menus are such overlays.
 *  - the compositor: WaitGetPoses paces frames, Submit takes the eyes (Vulkan images from DXVK),
 *    PostPresentHandoff ends the frame.
 * The headset side is vr_backend.h (OpenXR on the Quest, vr_desk.c on PC). */
#include "host.h"
#include "openvr_sigs.h"
#include "vr_backend.h"
#include "json_mini.h"
#include <math.h>
#include <stdlib.h>

#define N_VR_IF (sizeof vr_ifaces / sizeof *vr_ifaces)
typedef struct VrCall VrCall;
typedef void (*VrFn)(Cpu *c, uint32_t self, VrCall *r);
struct VrCall { uint64_t v; double f; uint8_t sret[96]; const VrSlot *s; uint32_t argbase; };
#define A(i) M4(r->argbase + 4 * (i))
#define A64(i) ((uint64_t)A(i) | (uint64_t)A((i) + 1) << 32)
#define AF(i) ({ uint32_t u_ = A(i); float f_; memcpy(&f_, &u_, 4); f_; })

static pthread_mutex_t vr_lock = PTHREAD_MUTEX_INITIALIZER;
#define LOCK() pthread_mutex_lock(&vr_lock)
#define UNLOCK() pthread_mutex_unlock(&vr_lock)

/* ---------------------------------------------------------------- dispatch */
static const VrSlot **slot_of;
static VrFn *fn_of;
static uint32_t iface_obj[64];

static void vr_dispatch(Cpu *c) {
    unsigned n = c->in_import - 1;
    const VrSlot *s = slot_of[n];
    VrCall r; memset(&r, 0, sizeof r); r.s = s;
    uint32_t ret_addr = M4(ESP), sret = s->ret == VR_SRET ? M4(ESP + 4) : 0;
    r.argbase = ESP + 4 + (sret ? 4 : 0);
    if (fn_of[n]) fn_of[n](c, ECX, &r);
    else {
        static unsigned char said[65536 / 8];
        if (!(said[n / 8] & (1u << (n % 8)))) { said[n / 8] |= 1u << (n % 8); host_log("openvr: %s::%s (default answer)", g_imports[n].dll, s->name); }
    }
    R4(0x284) = ret_addr;
    ESP += 4 + s->argb + (sret ? 4 : 0);
    switch (s->ret) {
    case VR_EAX: EAX = (uint32_t)r.v; break;
    case VR_U64: EAX = (uint32_t)r.v; EDX = (uint32_t)(r.v >> 32); break;
    case VR_F32: case VR_F64: x87_push(c, r.f); break;
    case VR_SRET: memcpy(GP(sret), r.sret, s->sret_size); EAX = sret; break;
    default: break;
    }
}

/* ---------------------------------------------------------------- maths */
typedef float M34[3][4];
static void m_ident(M34 m) { memset(m, 0, sizeof(M34)); m[0][0] = m[1][1] = m[2][2] = 1; }
static void m_mul(M34 o, const M34 a, const M34 b) {   /* o = a * b (rigid 3x4) */
    M34 t;
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 4; j++) t[i][j] = a[i][0] * b[0][j] + a[i][1] * b[1][j] + a[i][2] * b[2][j];
        t[i][3] += a[i][3];
    }
    memcpy(o, t, sizeof t);
}
static void m_inv(M34 o, const M34 a) {   /* rigid inverse */
    M34 t;
    for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) t[i][j] = a[j][i];
    for (int i = 0; i < 3; i++) t[i][3] = -(t[i][0] * a[0][3] + t[i][1] * a[1][3] + t[i][2] * a[2][3]);
    memcpy(o, t, sizeof t);
}
static void put_m34(uint32_t g, const M34 m) { if (g) memcpy(GP(g), m, 48); }
static void get_m34(uint32_t g, M34 m) { if (g) memcpy(m, GP(g), 48); else m_ident(m); }

/* ---------------------------------------------------------------- state */
static int vr_up;                          /* VR_InitInternal2 succeeded */
static uint32_t init_token = 1;
static int tracking_space = 1;             /* TrackingUniverseStanding */
static VrbPose poses[3], aim[2];           /* last WaitGetPoses (render) poses; aim rays */
static VrbPads pads, pads_prev;
static int frame_open, eyes_in;
static double frame_start;

static int dev_ok(uint32_t d) { return d < 3; }

/* ---------------------------------------------------------------- IVRSystem */
static void sys_rt_size(Cpu *c, uint32_t self, VrCall *r) {
    (void)c; (void)self; uint32_t w, h; vrb_render_size(&w, &h);
    if (A(0)) M4(A(0)) = w;
    if (A(1)) M4(A(1)) = h;
}
static void sys_proj_raw(Cpu *c, uint32_t self, VrCall *r) {   /* (eye, *l, *r, *t, *b) */
    (void)c; (void)self; float l, rr, t, b; vrb_eye_tangents((int)A(0), &l, &rr, &t, &b);
    float v[4] = { l, rr, t, b };
    for (int i = 0; i < 4; i++) if (A(1 + i)) memcpy(GP(A(1 + i)), &v[i], 4);
}
static void sys_proj_matrix(Cpu *c, uint32_t self, VrCall *r) {   /* (eye, near, far) -> HmdMatrix44_t */
    (void)c; (void)self; float l, rr, t, b; vrb_eye_tangents((int)A(0), &l, &rr, &t, &b);
    float zn = AF(1), zf = AF(2), m[4][4] = {{0}};
    float idx = 1.0f / (rr - l), idy = 1.0f / (b - t), sx = rr + l, sy = b + t;
    m[0][0] = 2 * idx; m[0][2] = sx * idx;
    m[1][1] = 2 * idy; m[1][2] = sy * idy;
    m[2][2] = -zf / (zf - zn); m[2][3] = -zf * zn / (zf - zn);
    m[3][2] = -1;
    memcpy(r->sret, m, 64);
}
static void sys_eye_to_head(Cpu *c, uint32_t self, VrCall *r) {
    (void)c; (void)self; M34 m; vrb_eye_to_head((int)A(0), m); memcpy(r->sret, m, 48);
}
static void write_pose(uint32_t g, const VrbPose *p, int connected) {
    uint8_t b[80]; memset(b, 0, sizeof b);
    memcpy(b, p->m, 48); memcpy(b + 48, p->vel, 12); memcpy(b + 60, p->angvel, 12);
    uint32_t res = p->valid ? 200u : 101u;     /* TrackingResult_Running_OK / Uninitialized */
    memcpy(b + 72, &res, 4); b[76] = (uint8_t)(p->valid != 0); b[77] = (uint8_t)connected;
    memcpy(GP(g), b, 80);
}
static void fill_poses(uint32_t arr, uint32_t n, const VrbPose *src) {
    if (!arr) return;
    for (uint32_t i = 0; i < n && i < 64; i++) {
        if (i < 3) write_pose(arr + 80 * i, &src[i], 1);
        else { VrbPose z; memset(&z, 0, sizeof z); m_ident(z.m); write_pose(arr + 80 * i, &z, 0); }
    }
}
static void sys_device_poses(Cpu *c, uint32_t self, VrCall *r) {   /* (origin, predict, poses*, n) */
    (void)c; (void)self; VrbPose p[3]; vrb_poses(p, AF(1));
    fill_poses(A(2), A(3), p);
}
static void sys_zero_pose(Cpu *c, uint32_t self, VrCall *r) { (void)c; (void)self; M34 m; m_ident(m); memcpy(r->sret, m, 48); }
static void sys_index_for_role(Cpu *c, uint32_t self, VrCall *r) {
    (void)c; (void)self; uint32_t role = A(0);
    r->v = role == 1 ? 1 : role == 2 ? 2 : 0xFFFFFFFFu;   /* k_unTrackedDeviceIndexInvalid */
}
static void sys_role_for_index(Cpu *c, uint32_t self, VrCall *r) { (void)c; (void)self; uint32_t d = A(0); r->v = d == 1 ? 1 : d == 2 ? 2 : 0; }
static void sys_device_class(Cpu *c, uint32_t self, VrCall *r) { (void)c; (void)self; uint32_t d = A(0); r->v = d == 0 ? 1 : d < 3 ? 2 : 0; }
static void sys_connected(Cpu *c, uint32_t self, VrCall *r) { (void)c; (void)self; r->v = dev_ok(A(0)); }
static void set_prop_err(uint32_t g, uint32_t e) { if (g) M4(g) = e; }
static void sys_prop_float(Cpu *c, uint32_t self, VrCall *r) {   /* (dev, prop, err*) */
    (void)c; (void)self; uint32_t prop = A(1); float v = 0; uint32_t err = 0;
    if (prop == 2002) v = vrb_display_hz();
    else if (prop == 2003) v = 0.063f;
    else if (prop == 2001) v = 0.0f;
    else err = 4;   /* TrackedProp_UnknownProperty */
    set_prop_err(A(2), err); r->f = v;
}
static void sys_prop_int(Cpu *c, uint32_t self, VrCall *r) {
    (void)c; (void)self; uint32_t d = A(0), prop = A(1), err = 0; int32_t v = 0;
    if (prop == 1029) v = d == 0 ? 1 : d < 3 ? 2 : 0;
    else if (prop == 3007) v = d == 1 ? 1 : d == 2 ? 2 : 0;
    else err = 4;
    set_prop_err(A(2), err); r->v = (uint32_t)v;
}
static void sys_prop_bool(Cpu *c, uint32_t self, VrCall *r) { (void)c; (void)self; set_prop_err(A(2), 4); r->v = 0; }
static void sys_prop_string(Cpu *c, uint32_t self, VrCall *r) {   /* (dev, prop, buf, size, err*) */
    (void)c; (void)self; uint32_t d = A(0), prop = A(1), buf = A(2), size = A(3);
    const char *s = 0;
    switch (prop) {
    case 1000: s = "oculus"; break;
    case 1001: s = d == 0 ? vrb_name() : d == 1 ? "Oculus Quest2 (Left Controller)" : "Oculus Quest2 (Right Controller)"; break;
    case 1002: s = d == 0 ? "L4D2VR-HMD" : d == 1 ? "L4D2VR-LEFT" : "L4D2VR-RIGHT"; break;
    case 1003: s = d == 0 ? "oculusHmdRift" : d == 1 ? "oculus_quest2_controller_left" : "oculus_quest2_controller_right"; break;
    case 1005: s = "Oculus"; break;
    case 1007: s = "1"; break;
    case 7000: s = d == 0 ? "" : "oculus_touch"; break;
    }
    if (!dev_ok(d) || !s) { set_prop_err(A(4), dev_ok(d) ? 4 : 2); if (buf && size) M1(buf) = 0; r->v = 0; return; }
    uint32_t need = (uint32_t)strlen(s) + 1;
    if (buf && size >= need) { memcpy(GP(buf), s, need); set_prop_err(A(4), 0); }
    else set_prop_err(A(4), 1);   /* TrackedProp_BufferTooSmall */
    r->v = need;
}
static void sys_haptic_pulse(Cpu *c, uint32_t self, VrCall *r) {   /* (dev, axis, usDuration) */
    (void)c; (void)self; uint32_t d = A(0);
    if (d == 1 || d == 2) vrb_haptic((int)d - 1, (float)(A(2) & 0xffff) / 1e6f, 0, 1.0f);
}
static void sys_true(Cpu *c, uint32_t self, VrCall *r) { (void)c; (void)self; (void)r; r->v = 1; }
static void sys_false(Cpu *c, uint32_t self, VrCall *r) { (void)c; (void)self; r->v = 0; }
static void sys_poll_event(Cpu *c, uint32_t self, VrCall *r) { (void)c; (void)self; r->v = 0; }
static void sys_ctrl_state(Cpu *c, uint32_t self, VrCall *r);   /* below (legacy input) */

/* ---------------------------------------------------------------- SteamVR Input */
enum { AT_BOOL, AT_V1, AT_V2, AT_POSE, AT_SKEL, AT_VIB, AT_OTHER };
typedef struct { char name[96]; int type; int set; int state, prev, origin; float x, y, px, py; int changed; } Action;
static Action acts[128]; static unsigned nacts;
static char sets[16][64]; static unsigned nsets;

/* a physical input on the Touch controllers */
enum { IN_TRIGGER, IN_GRIP, IN_JOY, IN_A, IN_B, IN_X, IN_Y, IN_MENU, IN_THUMBREST };
typedef struct { int act; int hand; int input; int mode; char key[12]; float deadzone; } Bind;
enum { MODE_BUTTON, MODE_JOYSTICK, MODE_DPAD, MODE_TRIGGER };
static Bind binds[256]; static unsigned nbinds;
static int input_ready;
static uint64_t src_left = 0x1001, src_right = 0x1002;

static unsigned action_index(const char *name, int create) {
    for (unsigned i = 0; i < nacts; i++) if (!strcasecmp(acts[i].name, name)) return i;
    if (!create || nacts >= 128) return 0xffffffffu;
    memset(&acts[nacts], 0, sizeof acts[nacts]);
    snprintf(acts[nacts].name, sizeof acts[nacts].name, "%s", name);
    acts[nacts].type = AT_OTHER;
    return nacts++;
}
static int parse_input(const char *path, int *hand, int *input) {   /* /user/hand/left/input/joystick */
    if (!strncmp(path, "/user/hand/left/", 16)) *hand = 0;
    else if (!strncmp(path, "/user/hand/right/", 17)) *hand = 1;
    else return 0;
    const char *p = strstr(path, "/input/");
    if (!p) return 0;
    p += 7;
    if (!strcmp(p, "trigger")) *input = IN_TRIGGER;
    else if (!strcmp(p, "grip")) *input = IN_GRIP;
    else if (!strcmp(p, "joystick")) *input = IN_JOY;
    else if (!strcmp(p, "a")) *input = IN_A;
    else if (!strcmp(p, "b")) *input = IN_B;
    else if (!strcmp(p, "x")) *input = IN_X;
    else if (!strcmp(p, "y")) *input = IN_Y;
    else if (!strcmp(p, "system") || !strcmp(p, "application_menu")) *input = IN_MENU;
    else if (!strcmp(p, "thumbrest")) *input = IN_THUMBREST;
    else return 0;
    return 1;
}
static void load_bindings(const char *manifest_host) {
    /* the manifest: action names and types */
    JNode *man = json_parse_file(manifest_host);
    if (!man) { host_log("openvr: cannot read action manifest %s", manifest_host); return; }
    JNode *list = json_get(man, "actions");
    for (JNode *a = list ? list->child : 0; a; a = a->next) {
        unsigned i = action_index(json_str(a, "name"), 1);
        if (i == 0xffffffffu) continue;
        const char *t = json_str(a, "type");
        acts[i].type = !strcmp(t, "boolean") ? AT_BOOL : !strcmp(t, "vector1") ? AT_V1 : !strcmp(t, "vector2") ? AT_V2 :
                       !strcmp(t, "pose") ? AT_POSE : !strcmp(t, "skeleton") ? AT_SKEL : !strcmp(t, "vibration") ? AT_VIB : AT_OTHER;
    }
    /* default bindings for the Touch controllers, next to the manifest */
    char dir[1200]; snprintf(dir, sizeof dir, "%s", manifest_host);
    char *slash = strrchr(dir, '/'); if (!slash) slash = strrchr(dir, '\\');
    if (slash) slash[1] = 0; else dir[0] = 0;
    const char *bfile = "bindings_oculus_touch.json";
    JNode *db = json_get(man, "default_bindings");
    for (JNode *b = db ? db->child : 0; b; b = b->next)
        if (!strcmp(json_str(b, "controller_type"), "oculus_touch")) { bfile = json_str(b, "binding_url"); break; }
    char bpath[1400]; snprintf(bpath, sizeof bpath, "%s%s", dir, bfile);
    JNode *bj = json_parse_file(bpath);
    if (!bj) { host_log("openvr: cannot read %s", bpath); json_free(man); return; }
    JNode *bindings = json_get(bj, "bindings");
    for (JNode *set = bindings ? bindings->child : 0; set; set = set->next) {
        JNode *srcs = json_get(set, "sources");
        for (JNode *s = srcs ? srcs->child : 0; s; s = s->next) {
            int hand, input;
            if (!parse_input(json_str(s, "path"), &hand, &input)) continue;
            const char *mode = json_str(s, "mode");
            int m = !strcmp(mode, "joystick") ? MODE_JOYSTICK : !strcmp(mode, "dpad") ? MODE_DPAD :
                    !strcmp(mode, "trigger") ? MODE_TRIGGER : MODE_BUTTON;
            float dz = 0;
            JNode *par = json_get(s, "parameters");
            if (par) { const char *d = json_str(par, "deadzone_pct"); if (*d) dz = (float)atof(d) / 100.0f; }
            JNode *ins = json_get(s, "inputs");
            for (JNode *in = ins ? ins->child : 0; in; in = in->next) {
                unsigned ai = action_index(json_str(in, "output"), 1);
                if (ai == 0xffffffffu || nbinds >= 256) continue;
                Bind *b = &binds[nbinds++];
                b->act = (int)ai; b->hand = hand; b->input = input; b->mode = m; b->deadzone = dz;
                snprintf(b->key, sizeof b->key, "%s", in->key ? in->key : "");
            }
        }
    }
    host_log("openvr: input %u actions, %u bindings (%s)", nacts, nbinds, bfile);
    input_ready = 1;
    json_free(bj); json_free(man);
}

static int hand_laser_busy[2];   /* the trigger drives the overlay laser, not actions */
static int btn_down(const VrbPads *p, int hand, int input) {
    static const unsigned trig[2] = { VRB_LTRIGGER, VRB_RTRIGGER }, grip[2] = { VRB_LGRIP, VRB_RGRIP };
    switch (input) {
    case IN_TRIGGER: return !hand_laser_busy[hand] && (p->btn & trig[hand]);
    case IN_GRIP: return (p->btn & grip[hand]) != 0;
    case IN_JOY: return (p->btn & (hand ? VRB_RSTICK : VRB_LSTICK)) != 0;
    case IN_A: return hand == 1 && (p->btn & VRB_A);
    case IN_B: return hand == 1 && (p->btn & VRB_B);
    case IN_X: return hand == 0 && (p->btn & VRB_X);
    case IN_Y: return hand == 0 && (p->btn & VRB_Y);
    case IN_MENU: return hand == 0 && (p->btn & VRB_MENU);
    case IN_THUMBREST: return (p->touch & (hand ? VRB_RTHUMBREST : VRB_LTHUMBREST)) != 0;
    }
    return 0;
}
static float analog_of(const VrbPads *p, int hand, int input) {
    if (input == IN_TRIGGER) return hand_laser_busy[hand] ? 0 : p->trigger[hand];
    if (input == IN_GRIP) return p->grip[hand];
    return btn_down(p, hand, input) ? 1.0f : 0.0f;
}
/* evaluate every action from the controllers (UpdateActionState) */
static void eval_actions(void) {
    for (unsigned i = 0; i < nacts; i++) { acts[i].prev = acts[i].state; acts[i].px = acts[i].x; acts[i].py = acts[i].y; acts[i].state = 0; acts[i].x = acts[i].y = 0; }
    for (unsigned k = 0; k < nbinds; k++) {
        Bind *b = &binds[k]; Action *a = &acts[b->act];
        int on = 0; float x = 0, y = 0;
        if (b->mode == MODE_JOYSTICK && b->input == IN_JOY) {
            float sx = pads.stick[b->hand][0], sy = pads.stick[b->hand][1], len = sqrtf(sx * sx + sy * sy);
            if (!strcmp(b->key, "position")) {
                if (len > b->deadzone && len > 0) {
                    float sc = (len - b->deadzone) / (1 - b->deadzone) / len; if (sc * len > 1) sc = 1 / len;
                    x = sx * sc; y = sy * sc;
                }
            } else if (!strcmp(b->key, "click")) on = btn_down(&pads, b->hand, IN_JOY);
            else if (!strcmp(b->key, "touch")) on = len > 0.05f;
        } else if (b->mode == MODE_DPAD && b->input == IN_JOY) {
            float sx = pads.stick[b->hand][0], sy = pads.stick[b->hand][1], len = sqrtf(sx * sx + sy * sy);
            if (len > b->deadzone) {
                const char *dir = fabsf(sx) > fabsf(sy) ? (sx > 0 ? "east" : "west") : (sy > 0 ? "north" : "south");
                on = !strcmp(b->key, dir);
            }
        } else {
            if (!strcmp(b->key, "click") || !strcmp(b->key, "touch")) on = btn_down(&pads, b->hand, b->input);
            else if (!strcmp(b->key, "pull")) { x = analog_of(&pads, b->hand, b->input); on = x > 0.75f; }
        }
        if (on) { a->state = 1; a->origin = b->hand + 1; }
        if (fabsf(x) + fabsf(y) > fabsf(a->x) + fabsf(a->y)) { a->x = x; a->y = y; a->origin = b->hand + 1; }
        if (a->type == AT_BOOL && on) a->x = 1;
    }
    for (unsigned i = 0; i < nacts; i++) acts[i].changed = acts[i].state != acts[i].prev;
}

static void in_manifest(Cpu *c, uint32_t self, VrCall *r) {   /* SetActionManifestPath(path) */
    (void)c; (void)self; char hp[1200]; host_path(GP(A(0)), hp, sizeof hp);
    LOCK(); if (!input_ready) load_bindings(hp); UNLOCK(); r->v = 0;
}
static void in_set_handle(Cpu *c, uint32_t self, VrCall *r) {   /* GetActionSetHandle(name, u64*) */
    (void)c; (void)self; const char *n = GP(A(0)); uint32_t out = A(1);
    LOCK();
    unsigned i; for (i = 0; i < nsets; i++) if (!strcasecmp(sets[i], n)) break;
    if (i == nsets && nsets < 16) snprintf(sets[nsets++], 64, "%s", n);
    UNLOCK();
    if (out) M8(out) = 0x100 + i;
    r->v = 0;
}
static void in_action_handle(Cpu *c, uint32_t self, VrCall *r) {   /* GetActionHandle(name, u64*) */
    (void)c; (void)self; LOCK(); unsigned i = action_index(GP(A(0)), 1); UNLOCK();
    if (A(1)) M8(A(1)) = i == 0xffffffffu ? 0 : 0x10000 + i;
    r->v = i == 0xffffffffu ? 1 : 0;
}
static Action *act_of(uint64_t h) { return h >= 0x10000 && h < 0x10000 + nacts ? &acts[h - 0x10000] : 0; }
static void in_source_handle(Cpu *c, uint32_t self, VrCall *r) {   /* GetInputSourceHandle(path, u64*) */
    (void)c; (void)self; const char *p = GP(A(0)); uint64_t h = 0;
    if (!strcmp(p, "/user/hand/left")) h = src_left;
    else if (!strcmp(p, "/user/hand/right")) h = src_right;
    else if (!strcmp(p, "/user/head")) h = 0x1000;
    if (A(1)) M8(A(1)) = h;
    r->v = h ? 0 : 1;
}
static void in_update(Cpu *c, uint32_t self, VrCall *r) {   /* UpdateActionState(sets*, size, count) */
    (void)c; (void)self; vrb_main_mark(); LOCK(); pads_prev = pads; vrb_pads(&pads); eval_actions(); UNLOCK(); r->v = 0;
}
static uint64_t origin_handle(int o) { return o == 1 ? src_left : o == 2 ? src_right : 0; }
static void in_digital(Cpu *c, uint32_t self, VrCall *r) {   /* GetDigitalActionData(action, data*, size, restrict) */
    (void)c; (void)self; uint32_t out = A(2); uint64_t restrict_ = A64(4);
    LOCK(); Action *a = act_of(A64(0));
    uint8_t b[24]; memset(b, 0, sizeof b);
    if (a) {
        int st = a->state, ch = a->changed;
        if (restrict_ && origin_handle(a->origin) != restrict_) st = ch = 0;
        uint64_t o = origin_handle(a->origin);
        b[0] = 1; memcpy(b + 8, &o, 8); b[16] = (uint8_t)st; b[17] = (uint8_t)ch;
    }
    UNLOCK();
    if (out) memcpy(GP(out), b, A(3) < 24 ? A(3) : 24);
    r->v = a ? 0 : 3;
}
static void in_analog(Cpu *c, uint32_t self, VrCall *r) {   /* GetAnalogActionData(action, data*, size, restrict) */
    (void)c; (void)self; uint32_t out = A(2);
    LOCK(); Action *a = act_of(A64(0));
    uint8_t b[48]; memset(b, 0, sizeof b);
    if (a) {
        float v[6] = { a->x, a->y, 0, a->x - a->px, a->y - a->py, 0 };
        uint64_t o = origin_handle(a->origin);
        b[0] = 1; memcpy(b + 8, &o, 8); memcpy(b + 16, v, 24);
    }
    UNLOCK();
    if (out) memcpy(GP(out), b, A(3) < 48 ? A(3) : 48);
    r->v = a ? 0 : 3;
}
static void in_origin_info(Cpu *c, uint32_t self, VrCall *r) {   /* GetOriginTrackedDeviceInfo(origin, info*, size) */
    (void)c; (void)self; uint64_t o = A64(0); uint32_t out = A(2);
    uint8_t b[144]; memset(b, 0, sizeof b);
    uint32_t idx = o == src_left ? 1 : o == src_right ? 2 : o == 0x1000 ? 0 : 0xFFFFFFFFu;
    memcpy(b, &o, 8); memcpy(b + 8, &idx, 4);
    if (out) memcpy(GP(out), b, A(3) < 144 ? A(3) : 144);
    r->v = idx == 0xFFFFFFFFu ? 3 : 0;
}
static void in_binding_info(Cpu *c, uint32_t self, VrCall *r) {   /* GetActionBindingInfo(action, info*, size, count, *returned) */
    (void)c; (void)self; uint32_t out = A(2), size = A(3), count = A(4), ret = A(5), n = 0;
    LOCK(); Action *a = act_of(A64(0)); unsigned ai = a ? (unsigned)(a - acts) : 0xffffffffu;
    for (unsigned k = 0; k < nbinds && out && n < count; k++) {
        if ((unsigned)binds[k].act != ai) continue;
        static const char *in_names[] = { "trigger", "grip", "joystick", "a", "b", "x", "y", "system", "thumbrest" };
        static const char *modes[] = { "button", "joystick", "dpad", "trigger" };
        uint8_t b[544]; memset(b, 0, sizeof b);
        snprintf((char *)b, 128, "%s", binds[k].hand ? "/user/hand/right" : "/user/hand/left");
        snprintf((char *)b + 128, 128, "/input/%s", in_names[binds[k].input]);
        snprintf((char *)b + 256, 128, "%s", modes[binds[k].mode]);
        snprintf((char *)b + 384, 128, "%s", binds[k].key);
        snprintf((char *)b + 512, 32, "%s", binds[k].input == IN_JOY ? "joystick" : "button");
        memcpy(GP(out + n * size), b, size < 544 ? size : 544); n++;
    }
    UNLOCK();
    if (ret) M4(ret) = n;
    r->v = a ? 0 : 3;
}
static void in_vibrate(Cpu *c, uint32_t self, VrCall *r) {   /* TriggerHapticVibrationAction(action, start, dur, freq, amp, restrict) */
    (void)c; (void)self; uint64_t restrict_ = A64(6);
    float dur = AF(3), freq = AF(4), amp = AF(5);   /* fStartSecondsFromNow = A(2) */
    LOCK(); Action *a = act_of(A64(0)); int hand = -1;
    if (a) {
        if (restrict_ == src_left) hand = 0; else if (restrict_ == src_right) hand = 1;
        else if (strstr(a->name, "left")) hand = 0; else hand = 1;
    }
    UNLOCK();
    if (hand >= 0) vrb_haptic(hand, dur, freq, amp);
    r->v = a ? 0 : 3;
}
static void in_pose(Cpu *c, uint32_t self, VrCall *r) {   /* GetPoseActionDataRelativeToNow(action, origin, predict, data*, size, restrict) */
    (void)c; (void)self; uint32_t out = A(4);
    LOCK(); Action *a = act_of(A64(0)); int hand = a && strstr(a->name, "left") ? 0 : 1; UNLOCK();
    VrbPose p[3]; vrb_poses(p, AF(3));
    uint8_t b[96]; memset(b, 0, sizeof b);
    uint64_t o = hand ? src_right : src_left;
    b[0] = a != 0; memcpy(b + 8, &o, 8);
    if (out) { memcpy(GP(out), b, 16); write_pose(out + 16, &p[1 + hand], 1); }
    r->v = a ? 0 : 3;
}
static void in_pose_next(Cpu *c, uint32_t self, VrCall *r) {   /* GetPoseActionDataForNextFrame(action, origin, data*, size, restrict) */
    (void)c; (void)self; uint32_t out = A(3);
    LOCK(); Action *a = act_of(A64(0)); int hand = a && strstr(a->name, "left") ? 0 : 1; VrbPose p = poses[1 + hand]; UNLOCK();
    uint64_t o = hand ? src_right : src_left; uint8_t b[16]; memset(b, 0, sizeof b);
    b[0] = a != 0; memcpy(b + 8, &o, 8);
    if (out) { memcpy(GP(out), b, 16); write_pose(out + 16, &p, 1); }
    r->v = a ? 0 : 3;
}

/* Finger tracking. SteamVR estimates it for Touch controllers from what they feel: trigger -> index finger,
 * grip -> the other three, a thumb on a button, the stick or the thumb rest -> thumb. The mod bends the
 * left hand's fingers with the summary (0 straight .. 1 curled); it needs the bones only for SteamVR's glove
 * models, which are not on the headset. Without this the left hand stayed frozen in one pose. */
static int skel_hand(uint64_t h) { Action *a = act_of(h); return !a || a->type != AT_SKEL ? -1 : strstr(a->name, "left") ? 0 : 1; }
static void in_skel_data(Cpu *c, uint32_t self, VrCall *r) {   /* GetSkeletalActionData(action, data*, size) */
    (void)c; (void)self; uint32_t out = A(2); VrbPose p[3]; vrb_poses(p, 0);
    LOCK(); int h = skel_hand(A64(0)); UNLOCK();
    uint8_t b[16]; memset(b, 0, sizeof b); uint64_t o = h ? src_right : src_left;
    if (h >= 0 && p[1 + h].valid) { b[0] = 1; memcpy(b + 8, &o, 8); }
    if (out) memcpy(GP(out), b, A(3) < 16 ? A(3) : 16);
    r->v = h < 0 ? 3 : 0;
}
static void in_skel_summary(Cpu *c, uint32_t self, VrCall *r) {   /* GetSkeletalSummaryData(action, type, data*): curl[5], splay[4] */
    (void)c; (void)self; uint32_t out = A(3);
    static float cur_[2][5]; static double at[2];
    LOCK(); int h = skel_hand(A64(0));
    if (h >= 0) {
        unsigned thumb = h ? VRB_A | VRB_B | VRB_RSTICK | VRB_RTHUMBREST : VRB_X | VRB_Y | VRB_LSTICK | VRB_LTHUMBREST;
        float tr = pads.trigger[h], gr = pads.grip[h], want[5];
        want[0] = pads.touch & thumb ? 0.7f : 0;
        want[1] = tr > 0.02f || (pads.touch & (h ? VRB_RTRIGGER : VRB_LTRIGGER)) ? 0.35f + 0.65f * tr : 0;
        want[2] = want[3] = want[4] = gr;
        double now = vrb_seconds(); float k = at[h] ? (float)(now - at[h]) * 14 : 1; if (k > 1) k = 1; if (k < 0) k = 0; at[h] = now;
        for (int i = 0; i < 5; i++) cur_[h][i] += (want[i] - cur_[h][i]) * k;   /* fingers move, not jump */
        float b[9]; memset(b, 0, sizeof b); memcpy(b, cur_[h], 20);
        if (out) memcpy(GP(out), b, 36);
    }
    UNLOCK();
    r->v = h < 0 ? 3 : 0;
}

/* legacy IVRSystem::GetControllerState (dev, state*, size): k_EButton ids: System 0, AppMenu 1,
 * Grip 2, A 7, Axis0 (stick) 32, Axis1 (trigger) 33 */
static void sys_ctrl_state(Cpu *c, uint32_t self, VrCall *r) {
    (void)c; (void)self; uint32_t d = A(0), out = A(1); if (d != 1 && d != 2) { r->v = 0; return; }
    int h = (int)d - 1; VrbPads p; LOCK(); p = pads; UNLOCK();
    uint64_t pr = 0, tc = 0;
    if (p.btn & (h ? VRB_RGRIP : VRB_LGRIP)) pr |= 1ull << 2;
    if (p.btn & (h ? VRB_A : VRB_X)) pr |= 1ull << 7;
    if (p.btn & (h ? VRB_B : VRB_Y)) pr |= 1ull << 1;
    if (p.btn & (h ? VRB_RSTICK : VRB_LSTICK)) pr |= 1ull << 32;
    if (p.btn & (h ? VRB_RTRIGGER : VRB_LTRIGGER)) pr |= 1ull << 33;
    tc = pr;
    uint8_t b[64]; memset(b, 0, sizeof b);
    static uint32_t packet; packet++; memcpy(b, &packet, 4);
    memcpy(b + 8, &pr, 8); memcpy(b + 16, &tc, 8);
    float ax[10] = { p.stick[h][0], p.stick[h][1], p.trigger[h], 0, p.grip[h], 0 };
    memcpy(b + 24, ax, 40);
    if (out) memcpy(GP(out), b, A(2) < 64 ? A(2) : 64);
    r->v = 1;
}

/* ---------------------------------------------------------------- overlays */
typedef struct { uint32_t type; uint32_t dev; float x, y; uint32_t button; } OvEvent;
typedef struct {
    int used; char key[128], name[128];
    int visible; float width, alpha, aspect, curvature, bounds[4], mouse[2]; int sort;
    int xform;           /* 0 none, 1 absolute, 2 device relative */
    uint32_t dev; M34 m; int input; uint32_t flags; int queried;
    VrbVkTex tex; int has_tex;
    OvEvent ev[64]; unsigned nev;
    int hover_hand; float hx, hy; int hovered, pressed;
} Overlay;
#define MAXOV 64
static Overlay ovs[MAXOV];
static Overlay *ov_of(uint64_t h) { return h >= 1 && h <= MAXOV && ovs[h - 1].used ? &ovs[h - 1] : 0; }
static void ov_push(Overlay *o, uint32_t type, uint32_t dev, float x, float y, uint32_t button) {
    if (o->nev >= 64) memmove(o->ev, o->ev + 1, (--o->nev) * sizeof *o->ev);
    OvEvent *e = &o->ev[o->nev++]; e->type = type; e->dev = dev; e->x = x; e->y = y; e->button = button;
}
static void ov_world(const Overlay *o, M34 out) {   /* overlay centre in standing space */
    if (o->xform == 2 && o->dev < 3) { VrbPose p = poses[o->dev]; m_mul(out, p.m, o->m); }
    else memcpy(out, o->m, sizeof(M34));
}
static float ov_height(const Overlay *o) {
    float tw = (float)(o->tex.width ? o->tex.width : 1), th = (float)(o->tex.height ? o->tex.height : 1);
    float bw = fabsf(o->bounds[2] - o->bounds[0]), bh = fabsf(o->bounds[3] - o->bounds[1]);
    return o->width * (th * bh) / (tw * bw * (o->aspect > 0 ? o->aspect : 1));
}
/* ray (standing space) vs overlay plane -> uv (0..1, v up) and distance */
static int ov_hit(const Overlay *o, const float src[3], const float dir[3], float *u, float *v, float *dist, float pt[3]) {
    if (!o->visible || o->width <= 0) return 0;
    M34 w, inv; ov_world(o, w); m_inv(inv, w);
    float ls[3], ld[3];
    for (int i = 0; i < 3; i++) {
        ls[i] = inv[i][0] * src[0] + inv[i][1] * src[1] + inv[i][2] * src[2] + inv[i][3];
        ld[i] = inv[i][0] * dir[0] + inv[i][1] * dir[1] + inv[i][2] * dir[2];
    }
    if (fabsf(ld[2]) < 1e-6f) return 0;
    float t = -ls[2] / ld[2];
    if (t <= 0) return 0;
    float hx = ls[0] + ld[0] * t, hy = ls[1] + ld[1] * t, hh = ov_height(o);
    float uu = hx / o->width + 0.5f, vv = hy / hh + 0.5f;
    if (uu < 0 || uu > 1 || vv < 0 || vv > 1) return 0;
    *u = uu; *v = vv; *dist = t;
    if (pt) for (int i = 0; i < 3; i++) pt[i] = src[i] + dir[i] * t;
    return 1;
}
static void ray_of(int hand, float src[3], float dir[3]) {
    const VrbPose *p = &aim[hand];
    for (int i = 0; i < 3; i++) { src[i] = p->m[i][3]; dir[i] = -p->m[i][2]; }
}
static float laser_len[2];
/* Pointing (beam, hover, clicks) works only in menus. The HUD panels take mouse input too, so a beam
 * showed whenever a controller crossed them in a level. The mod asks for overlay intersections only
 * while the game is paused or has a cursor up (VR::ProcessMenuInput): that marks "in a menu". Its own
 * settings panels (never asked about, flagged MakeOverlaysInteractiveIfVisible) always count. */
static double menu_seen = -1;
static int ov_points(const Overlay *o) {
    if (!o->used || o->input != 1) return 0;
    return (menu_seen >= 0 && vrb_seconds() - menu_seen < 0.4) || (!o->queried && (o->flags & (1u << 16)));
}
/* SteamVR's laser pointer for Mouse-input overlays (called once per frame) */
static void overlay_pointer(void) {
    static unsigned prev_btn;
    unsigned now = pads.btn;
    { static int was = -1; static unsigned said; int on = menu_seen >= 0 && vrb_seconds() - menu_seen < 0.4;
      if (on != was) { was = on; if (said++ < 40) host_log("openvr: menu pointers %s", on ? "on" : "off"); } }
    float best_d[2] = { 1e9f, 1e9f }; int best[2] = { -1, -1 }; float bu[2] = {0}, bv[2] = {0};
    for (int h = 0; h < 2; h++) {
        if (!aim[h].valid) continue;
        float s[3], d[3]; ray_of(h, s, d);
        for (int i = 0; i < MAXOV; i++) {
            Overlay *o = &ovs[i]; float u, v, dist;
            if (!ov_points(o) || !ov_hit(o, s, d, &u, &v, &dist, 0)) continue;
            if (dist < best_d[h]) { best_d[h] = dist; best[h] = i; bu[h] = u; bv[h] = v; }
        }
    }
    /* one pointing hand, like SteamVR: the last hand that pulled its trigger on an overlay (the
     * other one only when the active hand points at nothing). Both hands used to drive the
     * cursor and the right one always won, so a resting right hand aimed at the menu pulled
     * the cursor away from the left hand's laser (headset, 2026-12-16). */
    static int active = 1;
    for (int h = 0; h < 2; h++) {
        unsigned tr = h ? VRB_RTRIGGER : VRB_LTRIGGER;
        if (best[h] >= 0 && (now & tr) && !(prev_btn & tr)) active = h;
    }
    if (best[active] < 0 && best[!active] >= 0) active = !active;
    best[!active] = -1;
    for (int h = 0; h < 2; h++) {
        hand_laser_busy[h] = best[h] >= 0 && (ovs[best[h]].flags & (1u << 16)) != 0;   /* MakeOverlaysInteractiveIfVisible */
        laser_len[h] = best[h] >= 0 ? best_d[h] : 0;
    }
    for (int i = 0; i < MAXOV; i++) {
        Overlay *o = &ovs[i];
        if (!o->used) continue;
        int h = best[1] == i ? 1 : best[0] == i ? 0 : -1;
        if (h < 0) {
            if (o->pressed) { ov_push(o, 302, 0, o->hx, o->hy, 1); o->pressed = 0; }
            o->hovered = 0; continue;
        }
        unsigned trig = h ? VRB_RTRIGGER : VRB_LTRIGGER;
        float x = bu[h] * o->mouse[0], y = bv[h] * o->mouse[1];
        uint32_t dev = (uint32_t)h + 1;
        if (!o->hovered || x != o->hx || y != o->hy) ov_push(o, 300, dev, x, y, 0);
        o->hovered = 1; o->hx = x; o->hy = y; o->hover_hand = h;
        if ((now & trig) && !(prev_btn & trig)) { ov_push(o, 301, dev, x, y, 1); o->pressed = 1; }
        if (!(now & trig) && (prev_btn & trig) && o->pressed) { ov_push(o, 302, dev, x, y, 1); o->pressed = 0; }
        /* stick up/down scrolls, like the SteamVR dashboard */
        float sy = pads.stick[h][1];
        static double last_scroll;
        if (fabsf(sy) > 0.6f && vrb_seconds() - last_scroll > 0.15) {
            last_scroll = vrb_seconds();
            if (o->nev < 64) { OvEvent *e = &o->ev[o->nev++]; e->type = 305; e->dev = dev; e->x = 0; e->y = sy > 0 ? 1.0f : -1.0f; e->button = 0; }
        }
    }
    prev_btn = now;
}

static uint32_t ov_err(Overlay *o) { return o ? 0 : 10; }
static void ov_create(Cpu *c, uint32_t self, VrCall *r) {   /* CreateOverlay(key, name, u64*) */
    (void)c; (void)self; const char *k = GP(A(0)), *n = GP(A(1));
    LOCK();
    for (int i = 0; i < MAXOV; i++) if (ovs[i].used && !strcmp(ovs[i].key, k)) { UNLOCK(); r->v = 17; return; }
    int i; for (i = 0; i < MAXOV && ovs[i].used; i++) {}
    if (i == MAXOV) { UNLOCK(); r->v = 23; return; }
    Overlay *o = &ovs[i]; memset(o, 0, sizeof *o);
    o->used = 1; snprintf(o->key, sizeof o->key, "%s", k); snprintf(o->name, sizeof o->name, "%s", n);
    o->width = 1; o->alpha = 1; o->aspect = 1; o->bounds[2] = o->bounds[3] = 1; o->mouse[0] = o->mouse[1] = 1;
    m_ident(o->m);
    UNLOCK();
    if (A(2)) M8(A(2)) = (uint64_t)(i + 1);
    r->v = 0;
}
static void ov_find(Cpu *c, uint32_t self, VrCall *r) {   /* FindOverlay(key, u64*) */
    (void)c; (void)self; const char *k = GP(A(0)); int f = -1;
    LOCK(); for (int i = 0; i < MAXOV; i++) if (ovs[i].used && !strcmp(ovs[i].key, k)) f = i; UNLOCK();
    if (A(1)) M8(A(1)) = f >= 0 ? (uint64_t)(f + 1) : 0;
    r->v = f >= 0 ? 0 : 10;
}
static void ov_destroy(Cpu *c, uint32_t self, VrCall *r) { (void)c; (void)self; LOCK(); Overlay *o = ov_of(A64(0)); if (o) o->used = 0; UNLOCK(); r->v = ov_err(o); }
#define OV_SETTER(fname, body) static void fname(Cpu *c, uint32_t self, VrCall *r) { (void)c; (void)self; LOCK(); Overlay *o = ov_of(A64(0)); if (o) { body; } UNLOCK(); r->v = ov_err(o); }
OV_SETTER(ov_show, o->visible = 1)
OV_SETTER(ov_hide, o->visible = 0)
OV_SETTER(ov_set_alpha, o->alpha = AF(2))
OV_SETTER(ov_set_width, o->width = AF(2))
OV_SETTER(ov_set_aspect, o->aspect = AF(2))
OV_SETTER(ov_set_curv, o->curvature = AF(2))
OV_SETTER(ov_set_sort, o->sort = (int)A(2))
OV_SETTER(ov_set_input, o->input = (int)A(2))
OV_SETTER(ov_set_flag, if (A(3) & 0xff) o->flags |= A(2); else o->flags &= ~A(2))
OV_SETTER(ov_set_bounds, if (A(2)) memcpy(o->bounds, GP(A(2)), 16))
OV_SETTER(ov_set_mouse, if (A(2)) memcpy(o->mouse, GP(A(2)), 8))
/* The mod's menu transform carries a scale (x by window/render width, y by window/render height,
 * vr_lifecycle_update.inl RepositionOverlays). The compositor quad drops it (m_to_pose), but the
 * laser test inverted it as if rigid, so hits drifted from the drawn menu more and more toward
 * its edges (the pointer missed near the edges). Keep only the
 * rotation, for both. */
static void m_orthonorm(M34 m) {
    float c[3][3];
    for (int j = 0; j < 3; j++) for (int i = 0; i < 3; i++) c[j][i] = m[i][j];
    for (int j = 0; j < 3; j++) {
        for (int k = 0; k < j; k++) { float d = c[j][0] * c[k][0] + c[j][1] * c[k][1] + c[j][2] * c[k][2]; for (int i = 0; i < 3; i++) c[j][i] -= d * c[k][i]; }
        float l = sqrtf(c[j][0] * c[j][0] + c[j][1] * c[j][1] + c[j][2] * c[j][2]);
        if (l < 1e-6f) { M34 id; m_ident(id); for (int i = 0; i < 3; i++) for (int k = 0; k < 3; k++) m[i][k] = id[i][k]; return; }
        for (int i = 0; i < 3; i++) c[j][i] /= l;
    }
    for (int j = 0; j < 3; j++) for (int i = 0; i < 3; i++) m[i][j] = c[j][i];
}
OV_SETTER(ov_set_abs, o->xform = 1; get_m34(A(3), o->m); m_orthonorm(o->m))                    /* (h, origin, mat*) */
OV_SETTER(ov_set_rel, o->xform = 2; o->dev = A(2); get_m34(A(3), o->m); m_orthonorm(o->m))     /* (h, device, mat*) */
OV_SETTER(ov_clear_tex, o->has_tex = 0)
static void ov_visible(Cpu *c, uint32_t self, VrCall *r) { (void)c; (void)self; LOCK(); Overlay *o = ov_of(A64(0)); r->v = o && o->visible; UNLOCK(); }
static void ov_get_width(Cpu *c, uint32_t self, VrCall *r) { (void)c; (void)self; LOCK(); Overlay *o = ov_of(A64(0)); if (o && A(2)) memcpy(GP(A(2)), &o->width, 4); UNLOCK(); r->v = ov_err(o); }
static void ov_get_flag(Cpu *c, uint32_t self, VrCall *r) { (void)c; (void)self; LOCK(); Overlay *o = ov_of(A64(0)); if (o && A(3)) M1(A(3)) = (o->flags & A(2)) != 0; UNLOCK(); r->v = ov_err(o); }
static void ov_get_alpha(Cpu *c, uint32_t self, VrCall *r) { (void)c; (void)self; LOCK(); Overlay *o = ov_of(A64(0)); if (o && A(2)) memcpy(GP(A(2)), &o->alpha, 4); UNLOCK(); r->v = ov_err(o); }
static void ov_get_type(Cpu *c, uint32_t self, VrCall *r) {   /* GetOverlayTransformType(h, *type): Absolute 0, TrackedDeviceRelative 1 */
    (void)c; (void)self; LOCK(); Overlay *o = ov_of(A64(0)); if (o && A(2)) M4(A(2)) = o->xform == 2 ? 1 : 0; UNLOCK(); r->v = ov_err(o);
}
static void ov_get_abs(Cpu *c, uint32_t self, VrCall *r) {   /* (h, *origin, mat*) */
    (void)c; (void)self; LOCK(); Overlay *o = ov_of(A64(0));
    if (o) { M34 w; ov_world(o, w); if (A(2)) M4(A(2)) = (uint32_t)tracking_space; put_m34(A(3), w); }
    UNLOCK(); r->v = ov_err(o);
}
static void ov_get_rel(Cpu *c, uint32_t self, VrCall *r) {   /* (h, *device, mat*) */
    (void)c; (void)self; LOCK(); Overlay *o = ov_of(A64(0));
    if (o) { if (A(2)) M4(A(2)) = o->xform == 2 ? o->dev : 0xFFFFFFFFu; put_m34(A(3), o->m); }
    UNLOCK(); r->v = ov_err(o);
}
static void read_vk_tex(uint32_t tex_t, VrbVkTex *t) {   /* Texture_t* -> VRVulkanTextureData_t */
    memset(t, 0, sizeof *t);
    if (!tex_t) return;
    uint32_t h = M4(tex_t), type = M4(tex_t + 4);
    if (type != 2 || !h) return;    /* TextureType_Vulkan */
    t->image = M8(h); t->device = M4(h + 8); t->physdev = M4(h + 12); t->instance = M4(h + 16); t->queue = M4(h + 20);
    t->qfamily = M4(h + 24); t->width = M4(h + 28); t->height = M4(h + 32); t->format = M4(h + 36); t->samples = M4(h + 40);
}
static void ov_set_tex(Cpu *c, uint32_t self, VrCall *r) {   /* SetOverlayTexture(h, Texture_t*) */
    (void)c; (void)self; VrbVkTex t; read_vk_tex(A(2), &t);
    LOCK(); Overlay *o = ov_of(A64(0)); if (o) { o->tex = t; o->has_tex = t.image != 0; } UNLOCK();
    r->v = ov_err(o);
}
static void ov_poll(Cpu *c, uint32_t self, VrCall *r) {   /* PollNextOverlayEvent(h, VREvent_t*, size) */
    (void)c; (void)self; uint32_t out = A(2), size = A(3);
    LOCK(); Overlay *o = ov_of(A64(0)); OvEvent e; int got = 0;
    if (o && o->nev) { e = o->ev[0]; memmove(o->ev, o->ev + 1, (--o->nev) * sizeof *o->ev); got = 1; }
    UNLOCK();
    if (got && out && size >= 32) {
        memset(GP(out), 0, size);
        M4(out) = e.type; M4(out + 4) = e.dev;
        if (e.type == 305) { memcpy(GP(out + 16), &e.x, 4); memcpy(GP(out + 20), &e.y, 4); float one = 1; memcpy(GP(out + 28), &one, 4); }
        else { memcpy(GP(out + 16), &e.x, 4); memcpy(GP(out + 20), &e.y, 4); M4(out + 24) = e.button; }
    }
    r->v = got;
}
static void ov_intersect(Cpu *c, uint32_t self, VrCall *r) {   /* ComputeOverlayIntersection(h, params*, results*) */
    (void)c; (void)self; uint32_t pp = A(2), rp = A(3);
    float s[3], d[3]; if (pp) { memcpy(s, GP(pp), 12); memcpy(d, GP(pp + 12), 12); } else { r->v = 0; return; }
    LOCK(); Overlay *o = ov_of(A64(0)); if (o) { o->queried = 1; menu_seen = vrb_seconds(); } float u, v, dist, pt[3]; int hit = o && ov_hit(o, s, d, &u, &v, &dist, pt);
    M34 w; if (hit) ov_world(o, w);
    UNLOCK();
    if (hit && rp) {
        float res[9] = { pt[0], pt[1], pt[2], w[0][2], w[1][2], w[2][2], u, v, dist };
        memcpy(GP(rp), res, 36);
    }
    r->v = hit;
}
static void ov_keyboard(Cpu *c, uint32_t self, VrCall *r) { (void)c; (void)self; r->v = 23; }   /* no VR keyboard yet */
static void ov_dashboard_visible(Cpu *c, uint32_t self, VrCall *r) { (void)c; (void)self; r->v = 0; }

/* ---------------------------------------------------------------- compositor */
static VrbQuad quads[MAXOV + 4];
static unsigned build_quads(void) {
    unsigned n = 0;
    {   /* test, L4D2_SUBLOG=1: every overlay's state every 5 s */
        static int lg = -1; static double t0; if (lg < 0) lg = getenv("L4D2_SUBLOG") != NULL;
        double now = vrb_seconds();
        if (lg && now - t0 >= 5) { t0 = now; for (int i = 0; i < MAXOV; i++) if (ovs[i].used) if (ovs[i].visible || ovs[i].has_tex) host_log("ovlog: %s visible %d tex %d (%llx %ux%u) alpha %.2f width %.3f bounds %.3f %.3f %.3f %.3f", ovs[i].key, ovs[i].visible, ovs[i].has_tex, (unsigned long long)ovs[i].tex.image, ovs[i].tex.width, ovs[i].tex.height, ovs[i].alpha, ovs[i].width, ovs[i].bounds[0], ovs[i].bounds[1], ovs[i].bounds[2], ovs[i].bounds[3]); }
    }
    for (int i = 0; i < MAXOV; i++) {
        Overlay *o = &ovs[i];
        if (!o->used || !o->visible || !o->has_tex || o->alpha <= 0) continue;
        VrbQuad *q = &quads[n++];
        q->tex = o->tex; memcpy(q->bounds, o->bounds, 16); ov_world(o, q->m);
        q->width_m = o->width; q->height_m = ov_height(o); q->alpha = o->alpha; q->curvature = o->curvature; q->sort = o->sort;
    }
    /* laser beams: a solid quad from the aim pose along -Z, when pointing at a Mouse overlay */
    for (int h = 0; h < 2; h++) {
        if (laser_len[h] <= 0) continue;
        VrbQuad *q = &quads[n++]; memset(q, 0, sizeof *q);
        M34 rot, beam; m_ident(rot);
        /* quad lies in its XY plane: turn it so +Y runs along the ray (-Z of the aim pose) */
        rot[1][1] = 0; rot[1][2] = 1; rot[2][1] = -1; rot[2][2] = 0;
        rot[2][3] = -laser_len[h] * 0.5f;
        m_mul(beam, aim[h].m, rot);
        memcpy(q->m, beam, sizeof beam);
        q->width_m = 0.003f; q->height_m = laser_len[h]; q->alpha = 0.8f; q->sort = 1000;
        q->bounds[2] = q->bounds[3] = 1;
    }
    return n;
}
static void end_frame_locked(void) {
    if (!frame_open) return;
    unsigned n = build_quads();
    { extern volatile unsigned g_vr_quads; g_vr_quads = n; }   /* overlay layers this frame (watchdog log) */
    frame_open = 0; eyes_in = 0;
    UNLOCK();
    vrb_end_frame(quads, n);
    LOCK();
}
static void comp_space(Cpu *c, uint32_t self, VrCall *r) { (void)c; (void)self; r->v = (uint32_t)tracking_space; }
static void comp_set_space(Cpu *c, uint32_t self, VrCall *r) { (void)c; (void)self; tracking_space = (int)A(0); }
/* yaw of the head pose last handed to the mod (degrees, about the up axis): hooks.c cam_smooth keeps head turning out
 * of its intro-camera glide */
float vr_last_head_yaw(void) {
    LOCK(); float y = atan2f(poses[0].m[0][2], poses[0].m[2][2]) * 57.2957795f; UNLOCK();
    return y;
}
static void comp_wait_poses(Cpu *c, uint32_t self, VrCall *r) {   /* WaitGetPoses(render*, n, game*, n2) */
    (void)c; (void)self;
    double wl_t0 = vrb_seconds();
    LOCK(); end_frame_locked(); UNLOCK();     /* a frame without PostPresentHandoff ends here */
    vrb_wait_frame();
    {   /* test, L4D2_SUBLOG=1: who asks for poses, how often, how long it waits, and from where */
        static int lg = -1; if (lg < 0) lg = getenv("L4D2_SUBLOG") != NULL;
        if (lg) {
            static struct { uint32_t tid, ra, n; double w; } w[8]; static double t0; static pthread_mutex_t mx = PTHREAD_MUTEX_INITIALIZER;
            double now = vrb_seconds(); uint32_t ra = 0; for (uint32_t z = 0; z < 200; z++) { uint32_t v = M4(R4(0x10) + 4 * z); if (v >= 0x20001000u && v < 0x205e3000u) { ra = v; break; } }
            pthread_mutex_lock(&mx); int i; for (i = 0; i < 8 && w[i].n && !(w[i].tid == c->tid && w[i].ra == ra); i++) ;
            if (i < 8) { w[i].tid = c->tid; w[i].ra = ra; w[i].n++; w[i].w += now - wl_t0; }
            if (!t0) t0 = now;
            if (now - t0 >= 5) { for (i = 0; i < 8; i++) if (w[i].n) host_log("poselog: thread %u from %08x: %.1f asks a second, %.1f ms waited each", w[i].tid, w[i].ra, w[i].n / (now - t0), 1000 * w[i].w / w[i].n); memset(w, 0, sizeof w); t0 = now; }
            pthread_mutex_unlock(&mx);
        }
    }
    { extern volatile unsigned long long g_vr_waits; g_vr_waits++; }
    VrbPose p[3]; vrb_poses(p, 0);
    LOCK();
    memcpy(poses, p, sizeof p);
    vrb_aim_poses(aim);
    vrb_pads(&pads);
    overlay_pointer();
    frame_open = 1; eyes_in = 0; frame_start = vrb_seconds();
    UNLOCK();
    fill_poses(A(0), A(1), p);
    fill_poses(A(2), A(3), p);
    r->v = 0;
}
static void comp_last_poses(Cpu *c, uint32_t self, VrCall *r) {
    (void)c; (void)self; VrbPose p[3]; LOCK(); memcpy(p, poses, sizeof p); UNLOCK();
    fill_poses(A(0), A(1), p); fill_poses(A(2), A(3), p); r->v = 0;
}
static void comp_submit(Cpu *c, uint32_t self, VrCall *r) {   /* Submit(eye, Texture_t*, bounds*, flags) */
    (void)c; (void)self; VrbVkTex t; read_vk_tex(A(1), &t);
    float b[4] = { 0, 0, 1, 1 }; if (A(2)) memcpy(b, GP(A(2)), 16);
    if (!t.image) { r->v = 102; return; }    /* VRCompositorError_InvalidTexture */
    /* Submit_TextureWithPose (0x08): a VRTextureWithPose_t, the head pose the picture was drawn with follows the Texture_t */
    { float hp[12]; if (A(3) & 8) { memcpy(hp, GP(A(1) + 12), 48); vrb_eye_pose(hp); } else vrb_eye_pose(0); }
    vrb_submit_eye((int)A(0), &t, b);
    { extern volatile unsigned long long g_vr_submits; g_vr_submits++; }
    LOCK(); eyes_in |= 1 << (A(0) & 1); UNLOCK();
    r->v = 0;
}
static void comp_handoff(Cpu *c, uint32_t self, VrCall *r) { (void)c; (void)self; (void)r; LOCK(); end_frame_locked(); UNLOCK(); }
static void comp_clear(Cpu *c, uint32_t self, VrCall *r) { (void)c; (void)self; (void)r; }
static void comp_time_left(Cpu *c, uint32_t self, VrCall *r) {
    (void)c; (void)self; double per = 1.0 / vrb_display_hz(), left = per - (vrb_seconds() - frame_start);
    r->f = left > 0 ? left : 0;
}
static void comp_vk_inst(Cpu *c, uint32_t self, VrCall *r) {   /* (buf, size) -> needed */
    (void)c; (void)self; const char *s = vrb_vk_instance_exts(); uint32_t need = (uint32_t)strlen(s) + 1;
    if (A(0) && A(1) >= need) memcpy(GP(A(0)), s, need);
    r->v = need;
}
static void comp_vk_dev(Cpu *c, uint32_t self, VrCall *r) {   /* (physdev, buf, size) */
    (void)c; (void)self; const char *s = vrb_vk_device_exts(); uint32_t need = (uint32_t)strlen(s) + 1;
    if (A(1) && A(2) >= need) memcpy(GP(A(1)), s, need);
    r->v = need;
}
static void ret_zero(Cpu *c, uint32_t self, VrCall *r) { (void)c; (void)self; r->v = 0; }

/* ---------------------------------------------------------------- render models, chaperone */
static void rm_component_state(Cpu *c, uint32_t self, VrCall *r) {   /* (model, component, devicePath, ctrlState*, compState*) */
    (void)c; (void)self; uint64_t dp = A64(2); uint32_t out = A(5);
    int h = dp == src_left ? 0 : dp == src_right ? 1 : -1;
    if (h < 0 || !out) { r->v = 0; return; }
    LOCK(); M34 grip_inv, rel; m_inv(grip_inv, poses[1 + h].m); m_mul(rel, grip_inv, aim[h].m); UNLOCK();
    uint8_t b[100]; memset(b, 0, sizeof b);
    memcpy(b, rel, 48); memcpy(b + 48, rel, 48);
    uint32_t props = 2; memcpy(b + 96, &props, 4);   /* VRComponentProperty_IsVisible */
    memcpy(GP(out), b, 100);
    r->v = 1;
}
static void ch_play_area(Cpu *c, uint32_t self, VrCall *r) {   /* GetPlayAreaSize(*x, *z) */
    (void)c; (void)self; float two = 2.0f; if (A(0)) memcpy(GP(A(0)), &two, 4); if (A(1)) memcpy(GP(A(1)), &two, 4); r->v = 1;
}
static void ch_calibration(Cpu *c, uint32_t self, VrCall *r) { (void)c; (void)self; r->v = 1; }   /* ChaperoneCalibrationState_OK */

/* ---------------------------------------------------------------- method table */
typedef struct { const char *cls, *method; VrFn fn; } MethodImpl;
static const MethodImpl impls[] = {
    { "IVRSystem", "GetRecommendedRenderTargetSize", sys_rt_size }, { "IVRSystem", "GetProjectionRaw", sys_proj_raw },
    { "IVRSystem", "GetProjectionMatrix", sys_proj_matrix }, { "IVRSystem", "GetEyeToHeadTransform", sys_eye_to_head },
    { "IVRSystem", "GetDeviceToAbsoluteTrackingPose", sys_device_poses },
    { "IVRSystem", "GetSeatedZeroPoseToStandingAbsoluteTrackingPose", sys_zero_pose },
    { "IVRSystem", "GetRawZeroPoseToStandingAbsoluteTrackingPose", sys_zero_pose },
    { "IVRSystem", "GetTrackedDeviceIndexForControllerRole", sys_index_for_role },
    { "IVRSystem", "GetControllerRoleForTrackedDeviceIndex", sys_role_for_index },
    { "IVRSystem", "GetTrackedDeviceClass", sys_device_class }, { "IVRSystem", "IsTrackedDeviceConnected", sys_connected },
    { "IVRSystem", "GetFloatTrackedDeviceProperty", sys_prop_float }, { "IVRSystem", "GetInt32TrackedDeviceProperty", sys_prop_int },
    { "IVRSystem", "GetBoolTrackedDeviceProperty", sys_prop_bool }, { "IVRSystem", "GetStringTrackedDeviceProperty", sys_prop_string },
    { "IVRSystem", "TriggerHapticPulse", sys_haptic_pulse }, { "IVRSystem", "PollNextEvent", sys_poll_event },
    { "IVRSystem", "PollNextEventWithPose", sys_poll_event }, { "IVRSystem", "GetControllerState", sys_ctrl_state },
    { "IVRSystem", "IsInputAvailable", sys_true }, { "IVRSystem", "IsSteamVRDrawingControllers", sys_false },
    { "IVRSystem", "ShouldApplicationPause", sys_false }, { "IVRSystem", "ShouldApplicationReduceRenderingWork", sys_false },
    { "IVRSystem", "IsDisplayOnDesktop", sys_false },
    { "IVRInput", "SetActionManifestPath", in_manifest }, { "IVRInput", "GetActionSetHandle", in_set_handle },
    { "IVRInput", "GetActionHandle", in_action_handle }, { "IVRInput", "GetInputSourceHandle", in_source_handle },
    { "IVRInput", "UpdateActionState", in_update }, { "IVRInput", "GetDigitalActionData", in_digital },
    { "IVRInput", "GetAnalogActionData", in_analog }, { "IVRInput", "GetOriginTrackedDeviceInfo", in_origin_info },
    { "IVRInput", "GetSkeletalActionData", in_skel_data }, { "IVRInput", "GetSkeletalSummaryData", in_skel_summary },
    { "IVRInput", "GetActionBindingInfo", in_binding_info }, { "IVRInput", "TriggerHapticVibrationAction", in_vibrate },
    { "IVRInput", "GetPoseActionDataRelativeToNow", in_pose }, { "IVRInput", "GetPoseActionDataForNextFrame", in_pose_next },
    { "IVROverlay", "CreateOverlay", ov_create }, { "IVROverlay", "FindOverlay", ov_find }, { "IVROverlay", "DestroyOverlay", ov_destroy },
    { "IVROverlay", "ShowOverlay", ov_show }, { "IVROverlay", "HideOverlay", ov_hide }, { "IVROverlay", "IsOverlayVisible", ov_visible },
    { "IVROverlay", "SetOverlayAlpha", ov_set_alpha }, { "IVROverlay", "GetOverlayAlpha", ov_get_alpha },
    { "IVROverlay", "SetOverlayWidthInMeters", ov_set_width }, { "IVROverlay", "GetOverlayWidthInMeters", ov_get_width },
    { "IVROverlay", "SetOverlayTexelAspect", ov_set_aspect }, { "IVROverlay", "SetOverlayCurvature", ov_set_curv },
    { "IVROverlay", "SetOverlaySortOrder", ov_set_sort }, { "IVROverlay", "SetOverlayInputMethod", ov_set_input },
    { "IVROverlay", "SetOverlayFlag", ov_set_flag }, { "IVROverlay", "GetOverlayFlag", ov_get_flag },
    { "IVROverlay", "SetOverlayTextureBounds", ov_set_bounds }, { "IVROverlay", "SetOverlayMouseScale", ov_set_mouse },
    { "IVROverlay", "SetOverlayTransformAbsolute", ov_set_abs }, { "IVROverlay", "GetOverlayTransformAbsolute", ov_get_abs },
    { "IVROverlay", "SetOverlayTransformTrackedDeviceRelative", ov_set_rel },
    { "IVROverlay", "GetOverlayTransformTrackedDeviceRelative", ov_get_rel },
    { "IVROverlay", "GetOverlayTransformType", ov_get_type }, { "IVROverlay", "SetOverlayTexture", ov_set_tex },
    { "IVROverlay", "ClearOverlayTexture", ov_clear_tex }, { "IVROverlay", "PollNextOverlayEvent", ov_poll },
    { "IVROverlay", "ComputeOverlayIntersection", ov_intersect }, { "IVROverlay", "ShowKeyboardForOverlay", ov_keyboard },
    { "IVROverlay", "ShowKeyboard", ov_keyboard }, { "IVROverlay", "IsDashboardVisible", ov_dashboard_visible },
    { "IVRCompositor", "GetTrackingSpace", comp_space }, { "IVRCompositor", "SetTrackingSpace", comp_set_space },
    { "IVRCompositor", "WaitGetPoses", comp_wait_poses }, { "IVRCompositor", "GetLastPoses", comp_last_poses },
    { "IVRCompositor", "Submit", comp_submit }, { "IVRCompositor", "PostPresentHandoff", comp_handoff },
    { "IVRCompositor", "ClearLastSubmittedFrame", comp_clear }, { "IVRCompositor", "GetFrameTimeRemaining", comp_time_left },
    { "IVRCompositor", "GetVulkanInstanceExtensionsRequired", comp_vk_inst },
    { "IVRCompositor", "GetVulkanDeviceExtensionsRequired", comp_vk_dev },
    { "IVRCompositor", "SubmitExplicitTimingData", ret_zero }, { "IVRCompositor", "CanRenderScene", sys_true },
    { "IVRCompositor", "IsFullscreen", sys_true },
    { "IVRRenderModels", "GetComponentStateForDevicePath", rm_component_state },
    { "IVRChaperone", "GetPlayAreaSize", ch_play_area }, { "IVRChaperone", "GetCalibrationState", ch_calibration },
    { 0, 0, 0 }
};

/* ---------------------------------------------------------------- interface objects */
static uint32_t make_iface(unsigned k) {
    const VrIfaceSig *sig = &vr_ifaces[k];
    if (!slot_of) { slot_of = calloc(65536, sizeof *slot_of); fn_of = calloc(65536, sizeof *fn_of); }
    uint32_t vt = g_malloc(4 * sig->n), obj = g_malloc(16);
    for (unsigned i = 0; i < sig->n; i++) {
        uint32_t stub = stub_new(sig->cls, sig->slots[i].name, vr_dispatch);
        unsigned n = (stub - G_IMPORT) / 16;
        slot_of[n] = &sig->slots[i];
        for (const MethodImpl *m = impls; m->cls; m++)
            if (!strcmp(sig->cls, m->cls) && !strcmp(m->method, sig->slots[i].name)) { fn_of[n] = m->fn; break; }
        M4(vt + 4 * i) = stub;
    }
    M4(obj) = vt; M4(obj + 4) = k;
    return obj;
}
static uint32_t iface_by_version(const char *ver) {
    if (!ver) return 0;
    if (!strncmp(ver, "FnTable:", 8)) { host_log("openvr: C function tables (%s) not provided", ver); return 0; }
    LOCK();
    uint32_t o = 0;
    for (unsigned k = 0; k < N_VR_IF; k++)
        if (!strcmp(vr_ifaces[k].ver, ver)) { if (!iface_obj[k]) iface_obj[k] = make_iface(k); o = iface_obj[k]; break; }
    UNLOCK();
    if (!o) host_log("openvr: interface %s not provided", ver);
    return o;
}

/* ---------------------------------------------------------------- openvr_api.dll exports (cdecl) */
#define S(name) static void shim_OPENVR_API_##name(Cpu *c)
#define E(name) { "OPENVR_API", #name, shim_OPENVR_API_##name }
static void set_err(uint32_t g, uint32_t e) { if (g) M4(g) = e; }
S(VR_InitInternal2) {   /* (EVRInitError *, EVRApplicationType, const char *startupInfo) -> token */
    uint32_t perr = ARG(0);
    if (!vr_up) {
        char err[256] = "";
        if (!vrb_init(err, sizeof err)) { host_log("openvr: no headset (%s)", err); set_err(perr, 108); RET_CDECL(0); }   /* VRInitError_Init_HmdNotFound */
        vr_up = 1;
        uint32_t w, h; vrb_render_size(&w, &h);
        host_log("openvr: %s, %ux%u per eye, %.0f Hz", vrb_name(), w, h, vrb_display_hz());
    }
    set_err(perr, 0);
    RET_CDECL(++init_token);
}
S(VR_ShutdownInternal) { if (vr_up) { vrb_shutdown(); vr_up = 0; } RET_CDECL(0); }
S(VR_GetGenericInterface) {   /* (version, EVRInitError *) */
    uint32_t o = vr_up ? iface_by_version(GP(ARG(0))) : 0;
    set_err(ARG(1), o ? 0 : vr_up ? 105 : 109);   /* Init_InterfaceNotFound / Init_NotInitialized */
    RET_CDECL(o);
}
S(VR_IsInterfaceVersionValid) {
    const char *v = GP(ARG(0)); int ok = 0;
    for (unsigned k = 0; k < N_VR_IF; k++) if (!strcmp(vr_ifaces[k].ver, v)) ok = 1;
    RET_CDECL(ok);
}
S(VR_GetInitToken) { RET_CDECL(init_token); }
S(VR_IsHmdPresent) { RET_CDECL(1); }
S(VR_IsRuntimeInstalled) { RET_CDECL(1); }
S(VR_GetVRInitErrorAsEnglishDescription) {
    static uint32_t s[4];
    uint32_t e = ARG(0);
    const char *t = e == 0 ? "No Error (0)" : e == 108 ? "Hmd Not Found (108)" : e == 105 ? "Interface Not Found (105)" : "VR init error";
    unsigned i = e == 0 ? 0 : e == 108 ? 1 : e == 105 ? 2 : 3;
    if (!s[i]) s[i] = g_strdup(t);
    RET_CDECL(s[i]);
}
S(VR_GetVRInitErrorAsSymbol) { static uint32_t s; if (!s) s = g_strdup("VRInitError"); RET_CDECL(s); }
/* VR_GetRuntimePath(buf, size, *required): the mod looks for SteamVR's glove models under
 * <runtime>/resources/rendermodels/vr_glove; copy-game-files can put the user's own copy in
 * the game folder's steamvr/ */
S(VR_GetRuntimePath) {
    const char *p = GAME_WIN_DIR "\\steamvr";
    uint32_t buf = ARG(0), size = ARG(1), need = (uint32_t)strlen(p) + 1;
    if (ARG(2)) M4(ARG(2)) = need;
    if (buf && size >= need) { memcpy(GP(buf), p, need); RET_CDECL(1); }
    RET_CDECL(0);
}
const ShimEnt shims_openvr[] = {
    E(VR_InitInternal2), E(VR_ShutdownInternal), E(VR_GetGenericInterface), E(VR_IsInterfaceVersionValid),
    E(VR_GetInitToken), E(VR_IsHmdPresent), E(VR_IsRuntimeInstalled), E(VR_GetVRInitErrorAsEnglishDescription),
    E(VR_GetVRInitErrorAsSymbol), E(VR_GetRuntimePath),
    { 0, 0, 0 }
};
