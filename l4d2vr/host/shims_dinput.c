/* DINPUT8.dll: keyboard and mouse for the game, kept entirely in guest memory.
 * IDirectInput8W hands out devices for GUID_SysKeyboard / GUID_SysMouse; no joysticks are
 * listed (gamepads come through XInput). Device state comes from the platform layer
 * (PC: the real keyboard while the game window has focus; Quest: nothing, the controllers map
 * to XInput). */
#include "shim.h"

void platform_keys(uint8_t dik[256]);                 /* 0x80 = down */
void script_keys(uint8_t dik[256]);                   /* FGM_INPUT (input_script.c) */
void script_mouse(int32_t *dx, int32_t *dy, uint8_t b[4]);
void platform_mouse(int32_t *dx, int32_t *dy, int32_t *dz, uint8_t buttons[4]);

#define DI_OK 0
#define DI_NOEFFECT 1
#define E_POINTER_ 0x80004003u
#define DIERR_UNSUPPORTED 0x80004001u
#define DIERR_DEVICENOTREG 0x80040154u
#define DIERR_OBJECTNOTFOUND 0x80070002u
#define E_NOINTERFACE_ 0x80004002u

/* GUID_SysKeyboard {6F1D2B61-D5A0-11CF-BFC7-444553540000}, GUID_SysMouse {6F1D2B60-...} */
static const uint8_t guid_kb[16] = { 0x61,0x2B,0x1D,0x6F, 0xA0,0xD5, 0xCF,0x11, 0xBF,0xC7,0x44,0x45,0x53,0x54,0x00,0x00 };
static const uint8_t guid_mouse[16] = { 0x60,0x2B,0x1D,0x6F, 0xA0,0xD5, 0xCF,0x11, 0xBF,0xC7,0x44,0x45,0x53,0x54,0x00,0x00 };

enum { DEV_KB = 1, DEV_MOUSE = 2 };
/* guest objects: DirectInput [vtbl][refcount]; device [vtbl][refcount][kind][acquired] */
static uint32_t vt_di, vt_dev;

static void unk_QueryInterface(Cpu *c) { if (ARG(2)) M4(ARG(2)) = 0; RET_STD(3, E_NOINTERFACE_); }
static void unk_AddRef(Cpu *c) { RET_STD(1, ++M4(ARG(0) + 4)); }
static void unk_Release(Cpu *c) { uint32_t o = ARG(0), r = --M4(o + 4); if (!r) g_free(o); RET_STD(1, r); }

static void build_dev_vt(void);
static void di_CreateDevice(Cpu *c) {
    const uint8_t *g = GP(ARG(1));
    int kind = !memcmp(g, guid_kb, 16) ? DEV_KB : !memcmp(g, guid_mouse, 16) ? DEV_MOUSE : 0;
    if (!kind) { if (ARG(2)) M4(ARG(2)) = 0; RET_STD(4, DIERR_DEVICENOTREG); }
    if (!vt_dev) build_dev_vt();
    uint32_t o = g_malloc(16);
    M4(o) = vt_dev; M4(o + 4) = 1; M4(o + 8) = (uint32_t)kind; M4(o + 12) = 0;
    M4(ARG(2)) = o;
    host_log("DirectInput: %s created", kind == DEV_KB ? "keyboard" : "mouse");
    RET_STD(4, DI_OK);
}
static void di_EnumDevices(Cpu *c) { RET_STD(5, DI_OK); }                 /* nothing to list */
static void di_GetDeviceStatus(Cpu *c) { RET_STD(2, DI_OK); }
static void di_RunControlPanel(Cpu *c) { RET_STD(3, DI_OK); }
static void di_Initialize(Cpu *c) { RET_STD(3, DI_OK); }
static void di_FindDevice(Cpu *c) { RET_STD(4, DIERR_DEVICENOTREG); }
static void di_EnumDevicesBySemantics(Cpu *c) { RET_STD(6, DI_OK); }
static void di_ConfigureDevices(Cpu *c) { RET_STD(5, DIERR_UNSUPPORTED); }

#define KIND M4(ARG(0) + 8)
#define PTR(i) GPN(ARG(i))
static void dv_GetCapabilities(Cpu *c) {
    uint32_t p = ARG(1), sz = M4(p);
    memset(GP(p + 4), 0, sz - 4);
    M4(p + 4) = 1;                                                     /* DIDC_ATTACHED */
    M4(p + 8) = KIND == DEV_KB ? 0x13 : 0x12;                          /* DI8DEVTYPE_KEYBOARD / MOUSE */
    M4(p + 12) = KIND == DEV_KB ? 0 : 3;                               /* axes */
    M4(p + 16) = KIND == DEV_KB ? 128 : 4;                             /* buttons */
    RET_STD(2, DI_OK);
}
static void dv_EnumObjects(Cpu *c) { RET_STD(4, DI_OK); }
static void dv_GetProperty(Cpu *c) { RET_STD(3, DIERR_UNSUPPORTED); }
static void dv_SetProperty(Cpu *c) { RET_STD(3, DI_OK); }
static void dv_Acquire(Cpu *c) { M4(ARG(0) + 12) = 1; RET_STD(1, DI_OK); }
static void dv_Unacquire(Cpu *c) { M4(ARG(0) + 12) = 0; RET_STD(1, DI_OK); }
static void dv_GetDeviceState(Cpu *c) {
    uint32_t n = ARG(1), p = ARG(2);
    { static int said[2]; if (!said[KIND == DEV_KB]++) host_log("dinput: game reads %s state (%u bytes)", KIND == DEV_KB ? "keyboard" : "mouse", n); }
    memset(GP(p), 0, n);
    if (KIND == DEV_KB) {
        uint8_t k[256]; platform_keys(k); script_keys(k);
        memcpy(GP(p), k, n < 256 ? n : 256);
    } else {
        int32_t dx, dy, dz; uint8_t b[4]; platform_mouse(&dx, &dy, &dz, b); script_mouse(&dx, &dy, b);
        if (n >= 12) { M4(p) = (uint32_t)dx; M4(p + 4) = (uint32_t)dy; M4(p + 8) = (uint32_t)dz; }
        for (uint32_t i = 0; i < 4 && 12 + i < n; i++) M1(p + 12 + i) = b[i];
    }
    RET_STD(3, DI_OK);
}
static void dv_GetDeviceData(Cpu *c) {
    static int said[2]; if (!said[KIND == DEV_KB]++) host_log("dinput: game reads buffered %s data (size %u, count %u)", KIND == DEV_KB ? "keyboard" : "mouse", ARG(1), ARG(3) ? M4(ARG(3)) : 0);
    if (ARG(3)) M4(ARG(3)) = 0; RET_STD(5, DI_OK); }   /* buffered events: none */
static void dv_SetDataFormat(Cpu *c) { RET_STD(2, DI_OK); }
static void dv_SetEventNotification(Cpu *c) { RET_STD(2, DI_OK); }
static void dv_SetCooperativeLevel(Cpu *c) { RET_STD(3, DI_OK); }
static void dv_GetObjectInfo(Cpu *c) { RET_STD(4, DIERR_OBJECTNOTFOUND); }
static void dv_GetDeviceInfo(Cpu *c) {
    uint32_t p = ARG(1), sz = M4(p);
    memset(GP(p + 4), 0, sz - 4);
    memcpy(GP(p + 4), KIND == DEV_KB ? guid_kb : guid_mouse, 16);
    memcpy(GP(p + 20), KIND == DEV_KB ? guid_kb : guid_mouse, 16);
    M4(p + 36) = KIND == DEV_KB ? 0x13 : 0x12;
    utf8_to_gw(KIND == DEV_KB ? "Keyboard" : "Mouse", GP(p + 40), 260);
    utf8_to_gw(KIND == DEV_KB ? "Keyboard" : "Mouse", GP(p + 40 + 520), 260);
    RET_STD(2, DI_OK);
}
static void dv_Poll(Cpu *c) { RET_STD(1, DI_NOEFFECT); }

static uint32_t make_vt(const char *iface, const char *const *names, const Shim *fns, int n) {
    uint32_t vt = g_malloc(4 * (uint32_t)n);
    for (int i = 0; i < n; i++) M4(vt + 4 * (uint32_t)i) = stub_new(iface, names[i], fns[i]);
    return vt;
}
static void build_dev_vt(void) {
    static const char *const names[] = { "QueryInterface", "AddRef", "Release", "GetCapabilities", "EnumObjects", "GetProperty",
        "SetProperty", "Acquire", "Unacquire", "GetDeviceState", "GetDeviceData", "SetDataFormat", "SetEventNotification",
        "SetCooperativeLevel", "GetObjectInfo", "GetDeviceInfo", "RunControlPanel", "Initialize", "CreateEffect", "EnumEffects",
        "GetEffectInfo", "GetForceFeedbackState", "SendForceFeedbackCommand", "EnumEffectsInObjects", "Escape", "Poll",
        "SendDeviceData", "EnumEffectsInFile", "WriteEffectToFile", "BuildActionMap", "SetActionMap", "GetImageInfo" };
    static const Shim fns[] = { unk_QueryInterface, unk_AddRef, unk_Release, dv_GetCapabilities, dv_EnumObjects, dv_GetProperty,
        dv_SetProperty, dv_Acquire, dv_Unacquire, dv_GetDeviceState, dv_GetDeviceData, dv_SetDataFormat, dv_SetEventNotification,
        dv_SetCooperativeLevel, dv_GetObjectInfo, dv_GetDeviceInfo, 0, 0, 0, 0, 0, 0, 0, 0, 0, dv_Poll, 0, 0, 0, 0, 0, 0 };
    vt_dev = make_vt("IDirectInputDevice8W", names, fns, 32);
}

static void shim_DINPUT8_DirectInput8Create(Cpu *c) {
    if (!vt_di) {
        static const char *const names[] = { "QueryInterface", "AddRef", "Release", "CreateDevice", "EnumDevices", "GetDeviceStatus",
            "RunControlPanel", "Initialize", "FindDevice", "EnumDevicesBySemantics", "ConfigureDevices" };
        static const Shim fns[] = { unk_QueryInterface, unk_AddRef, unk_Release, di_CreateDevice, di_EnumDevices, di_GetDeviceStatus,
            di_RunControlPanel, di_Initialize, di_FindDevice, di_EnumDevicesBySemantics, di_ConfigureDevices };
        vt_di = make_vt("IDirectInput8W", names, fns, 11);
    }
    uint32_t o = g_malloc(8);
    M4(o) = vt_di; M4(o + 4) = 1;
    M4(ARG(3)) = o;
    RET_STD(5, DI_OK);
}

const ShimEnt shims_dinput[] = {
    { "DINPUT8", "DirectInput8Create", shim_DINPUT8_DirectInput8Create },
    { 0, 0, 0 }
};
