/* PC platform: the window the game draws into. (The Quest build replaces this file with the
 * OpenXR session.) */
#ifdef _WIN32
#include <windows.h>
#include <stdlib.h>
#include "host.h"

static HWND hwnd;

static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_CLOSE) { host_log("window closed"); exit(0); }
    return DefWindowProcW(h, m, w, l);
}

void *platform_window(int w, int h) {
    if (hwnd) {
        RECT r = { 0, 0, w, h };
        AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
        SetWindowPos(hwnd, 0, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER);
        return hwnd;
    }
    WNDCLASSW wc = { 0 };
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleW(0);
    wc.hCursor = LoadCursor(0, IDC_ARROW);
    wc.lpszClassName = L"fguy-port";
    RegisterClassW(&wc);
    RECT r = { 0, 0, w, h };
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    hwnd = CreateWindowW(L"fguy-port", L"Family Guy: Back to the Multiverse (port, PC test build)", WS_OVERLAPPEDWINDOW,
                         CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, 0, 0, wc.hInstance, 0);
    /* twice: the first ShowWindow of a process can be overridden by how it was started */
    ShowWindow(hwnd, SW_SHOWNORMAL);
    ShowWindow(hwnd, SW_SHOWNORMAL);
    SetForegroundWindow(hwnd);
    return hwnd;
}

void platform_pump(void) {
    MSG m;
    while (PeekMessageW(&m, 0, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageW(&m); }
}

/* keyboard as DirectInput sees it: DIK codes are scan codes, extended keys get 0x80 */
void platform_keys(uint8_t dik[256]) {
    memset(dik, 0, 256);
    if (!hwnd || GetForegroundWindow() != hwnd) return;
    for (int vk = 1; vk < 256; vk++) {
        if (vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU) continue;   /* use the left/right versions */
        if (!(GetAsyncKeyState(vk) & 0x8000)) continue;
        UINT sc = MapVirtualKeyW((UINT)vk, MAPVK_VK_TO_VSC_EX);
        if (!sc) continue;
        uint8_t k = (uint8_t)((sc & 0xE000) ? 0x80 | (sc & 0x7f) : sc & 0xff);
        switch (vk) {                                   /* keys MapVirtualKey reports without the extended bit */
        case VK_LEFT: k = 0xCB; break; case VK_RIGHT: k = 0xCD; break; case VK_UP: k = 0xC8; break; case VK_DOWN: k = 0xD0; break;
        case VK_INSERT: k = 0xD2; break; case VK_DELETE: k = 0xD3; break; case VK_HOME: k = 0xC7; break; case VK_END: k = 0xCF; break;
        case VK_PRIOR: k = 0xC9; break; case VK_NEXT: k = 0xD1; break; case VK_RCONTROL: k = 0x9D; break; case VK_RMENU: k = 0xB8; break;
        }
        dik[k] = 0x80;
    }
}

/* Mouse motion for DirectInput: cursor movement since the last read. While the game hides the
 * cursor (in play) the cursor is put back at the window centre each read, so it never hits the
 * screen edge (like DirectInput exclusive mode). */
extern int g_cursor_hidden;
extern volatile unsigned long long g_frames, g_cursor_polled;
void platform_mouse(int32_t *dx, int32_t *dy, int32_t *dz, uint8_t b[4]) {
    static POINT last; static int have;
    *dx = *dy = *dz = 0; memset(b, 0, 4);
    if (!hwnd || GetForegroundWindow() != hwnd) { have = 0; return; }
    POINT p; GetCursorPos(&p);
    if (have) { *dx = p.x - last.x; *dy = p.y - last.y; }
    last = p; have = 1;
    if (g_cursor_hidden && g_frames > g_cursor_polled + 30) {   /* in play, not in a menu that reads the cursor */
        RECT r; GetClientRect(hwnd, &r);
        POINT c0 = { (r.right - r.left) / 2, (r.bottom - r.top) / 2 }; ClientToScreen(hwnd, &c0);
        if (p.x != c0.x || p.y != c0.y) { SetCursorPos(c0.x, c0.y); last = c0; }
    }
    if (GetAsyncKeyState(VK_LBUTTON) & 0x8000) b[0] = 0x80;
    if (GetAsyncKeyState(VK_RBUTTON) & 0x8000) b[1] = 0x80;
    if (GetAsyncKeyState(VK_MBUTTON) & 0x8000) b[2] = 0x80;
}

/* the real cursor in game-screen coordinates (for GetCursorPos); 0 if the window is not in front */
int platform_cursor(int32_t *x, int32_t *y, int32_t sw, int32_t sh) {
    if (!hwnd || GetForegroundWindow() != hwnd) return 0;
    POINT p; RECT r; GetCursorPos(&p); ScreenToClient(hwnd, &p); GetClientRect(hwnd, &r);
    if (r.right <= 0 || r.bottom <= 0) return 0;
    *x = p.x * sw / r.right; *y = p.y * sh / r.bottom;
    return 1;
}

/* what the game window shows (client area only, nothing else on the screen), as a 24-bit BMP */
int platform_capture_window(const char *path) {
    if (!hwnd) return 0;
    RECT r; GetClientRect(hwnd, &r);
    int w = r.right, h = r.bottom;
    if (w <= 0 || h <= 0) return 0;
    HDC wdc = GetDC(hwnd), mdc = CreateCompatibleDC(wdc);
    HBITMAP bmp = CreateCompatibleBitmap(wdc, w, h);
    HGDIOBJ old = SelectObject(mdc, bmp);
    BOOL ok = PrintWindow(hwnd, mdc, PW_CLIENTONLY | 2 /* PW_RENDERFULLCONTENT */);
    if (!ok) ok = BitBlt(mdc, 0, 0, w, h, wdc, 0, 0, SRCCOPY);
    SelectObject(mdc, old);
    BITMAPINFOHEADER bi = { sizeof bi, w, h, 1, 24, BI_RGB };
    int stride = (w * 3 + 3) & ~3;
    unsigned char *px = malloc((size_t)stride * h);
    int got = ok && px && GetDIBits(mdc, bmp, 0, (UINT)h, px, (BITMAPINFO *)&bi, DIB_RGB_COLORS);
    if (got) {
        FILE *f = fopen(path, "wb");
        if (f) {
            BITMAPFILEHEADER fh = { 0x4D42, (DWORD)(sizeof fh + sizeof bi + (size_t)stride * h), 0, 0, sizeof fh + sizeof bi };
            fwrite(&fh, sizeof fh, 1, f); fwrite(&bi, sizeof bi, 1, f); fwrite(px, (size_t)stride, (size_t)h, f); fclose(f);
        } else got = 0;
    }
    host_log("window client area %dx%d", w, h);
    free(px); DeleteObject(bmp); DeleteDC(mdc); ReleaseDC(hwnd, wdc);
    return got;
}

/* Audio streams: each one (FMOD's WASAPI client, the DirectSound mixer) gets its own WinMM
 * device and a thread that keeps 4 buffers of 10 ms queued, refilled from its `fill`.
 * (These used to share one set of globals, so opening DirectSound for the first video
 * silently stopped FMOD's stream for the rest of the run.) */
#include <mmsystem.h>
typedef void (*AudioFill)(uint8_t *dst, uint32_t bytes);
typedef struct { AudioFill fill; HWAVEOUT wo; uint32_t block; WAVEFORMATEX fmt; HANDLE ev; } AudioStream;
static DWORD WINAPI audio_loop(void *p) {
    AudioStream *s = p;
    enum { NB = 4 };
    WAVEHDR *h = calloc(NB, sizeof *h);
    uint8_t *mem = calloc(NB, s->block);
    for (int i = 0; i < NB; i++) {
        h[i].lpData = (char *)mem + i * s->block; h[i].dwBufferLength = s->block;
        waveOutPrepareHeader(s->wo, &h[i], sizeof h[i]);
        s->fill((uint8_t *)h[i].lpData, s->block);
        waveOutWrite(s->wo, &h[i], sizeof h[i]);
    }
    for (;;) {
        WaitForSingleObject(s->ev, 50);
        for (int i = 0; i < NB; i++)
            if (h[i].dwFlags & WHDR_DONE) { s->fill((uint8_t *)h[i].lpData, s->block); waveOutWrite(s->wo, &h[i], sizeof h[i]); }
    }
    return 0;
}
int platform_audio_open(uint32_t rate, uint32_t channels, AudioFill fill) {
    AudioStream *s = calloc(1, sizeof *s);
    s->fill = fill;
    s->fmt.wFormatTag = WAVE_FORMAT_PCM; s->fmt.nChannels = (WORD)channels; s->fmt.nSamplesPerSec = rate;
    s->fmt.wBitsPerSample = 16; s->fmt.nBlockAlign = (WORD)(channels * 2); s->fmt.nAvgBytesPerSec = rate * channels * 2;
    s->block = (rate / 100) * channels * 2;
    s->ev = CreateEventA(0, FALSE, FALSE, 0);
    if (waveOutOpen(&s->wo, WAVE_MAPPER, &s->fmt, (DWORD_PTR)s->ev, 0, CALLBACK_EVENT)) { free(s); return 0; }
    CreateThread(0, 0, audio_loop, s, 0, 0);
    return 1;
}

/* XInput: the real controller on PC (xinput1_4 ships with Windows 10). XINPUT_STATE and
 * XINPUT_VIBRATION have the same layout for 32- and 64-bit code. */
typedef DWORD (WINAPI *XGetState)(DWORD, void *);
typedef DWORD (WINAPI *XSetState)(DWORD, void *);
static XGetState xget; static XSetState xset; static int xtried;
static void xload(void) {
    if (xtried) return;
    xtried = 1;
    HMODULE m = LoadLibraryW(L"xinput1_4.dll");
    if (!m) m = LoadLibraryW(L"xinput1_3.dll");
    if (m) { xget = (XGetState)(void *)GetProcAddress(m, "XInputGetState"); xset = (XSetState)(void *)GetProcAddress(m, "XInputSetState"); }
    host_log("XInput: %s", xget ? "using the PC's controllers" : "not available");
}
uint32_t platform_xinput_get(uint32_t user, void *state) { xload(); return xget ? xget(user, state) : 1167; }
uint32_t platform_xinput_set(uint32_t user, void *vib) { xload(); return xset ? xset(user, vib) : 1167; }
#endif
