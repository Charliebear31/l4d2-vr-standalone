/* What the OpenVR stand-in (shims_openvr.c) needs from the real headset.
 *
 * Two implementations: vr_desk.c (PC test build: a fixed standing headset, controllers in front,
 * pads from L4D2_VR_SCRIPT / keyboard) and the OpenXR one for the Quest. Space is OpenVR's standing
 * space: metres, +Y up, -Z forward, origin on the floor (OpenXR STAGE space has the same axes). */
#pragma once
#include <stdint.h>

typedef struct { float m[3][4]; float vel[3], angvel[3]; int valid; } VrbPose;

enum {   /* VrbPads.btn / .touch bits */
    VRB_A = 1, VRB_B = 2, VRB_X = 4, VRB_Y = 8, VRB_LSTICK = 16, VRB_RSTICK = 32, VRB_MENU = 64,
    VRB_LTRIGGER = 128, VRB_RTRIGGER = 256, VRB_LGRIP = 512, VRB_RGRIP = 1024,
    VRB_LTHUMBREST = 2048, VRB_RTHUMBREST = 4096,
};
typedef struct {
    float stick[2][2];           /* [hand 0 left, 1 right][x, y], -1..1, y up */
    float trigger[2], grip[2];   /* 0..1 */
    unsigned btn, touch;
} VrbPads;

/* a Vulkan image the game rendered (guest handles from VRVulkanTextureData_t) */
typedef struct {
    uint64_t image;
    uint32_t device, physdev, instance, queue, qfamily;
    uint32_t width, height, format, samples;
} VrbVkTex;

/* an overlay quad the compositor draws this frame */
typedef struct {
    VrbVkTex tex;
    float bounds[4];             /* uMin vMin uMax vMax */
    float m[3][4];               /* overlay centre in standing space (already resolved) */
    float width_m, height_m;     /* height from the texture aspect */
    float alpha, curvature;
    int sort;
} VrbQuad;

int vrb_init(char *err, unsigned errn);        /* 0 = no headset */
void vrb_shutdown(void);
/* Quest: the calling thread is the game's main (0) or a render (1) thread: the big cores and
 * XR_KHR_android_thread_settings (headset run 17: the main thread ran 80% on the 1.8 GHz cores) */
void vrb_thread_hint(int renderer);
void vrb_render_size(uint32_t *w, uint32_t *h);   /* per eye */
void vrb_eye_tangents(int eye, float *l, float *r, float *t, float *b);   /* OpenVR GetProjectionRaw */
void vrb_eye_to_head(int eye, float m[3][4]);
float vrb_display_hz(void);
const char *vrb_name(void);                    /* model / system name */

/* frame loop: wait_frame blocks until the next frame should start and refreshes the predicted
 * poses; submit_eye takes each eye; end_frame shows the eyes plus quads. */
void vrb_wait_frame(void);
void vrb_poses(VrbPose out[3], float extra_predict_s);   /* 0 HMD, 1 left hand, 2 right hand */
void vrb_aim_poses(VrbPose out[2]);                    /* controller pointing rays (laser) */
void vrb_pads(VrbPads *p);
void vrb_haptic(int hand, float secs, float freq, float amp);
void vrb_submit_eye(int eye, const VrbVkTex *t, const float bounds[4]);
void vrb_eye_pose(const float *head34);
void vrb_main_mark(void);             /* the game's main thread starts a frame (UpdateActionState) */   /* before vrb_submit_eye on the same thread: the head pose this eye was drawn with (0 = not given) */
void vrb_end_frame(const VrbQuad *quads, unsigned n);
double vrb_seconds(void);                      /* monotonic */

/* Vulkan extensions the runtime needs (space separated); vkthunk adds them to DXVK's own */
const char *vrb_vk_instance_exts(void);
const char *vrb_vk_device_exts(void);
/* vkthunk: DXVK made its device (host handles; qfamily = its graphics queue family) */
void vrb_vk_device(void *instance, void *physdev, void *device, uint32_t qfamily);
