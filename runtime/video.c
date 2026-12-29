/* video.c - the window, the picture, the controls and the sound output. */
#include "rt.h"
#include <windows.h>
#include <mmsystem.h>
#include <stdio.h>
#include <stdlib.h>

int ge_display_image(u32 addr, int stride, int fmt, u32 **pixels, int *w, int *h);
int ge_present(u32 addr, int stride, HWND hwnd);
int ge_snapshot(u32 **px, int *w, int *h, int *sw, int *sh);

/* ------------------------------------------------------------------ window */

static HWND g_hwnd;
static int g_closed, g_fullscreen;
static WINDOWPLACEMENT g_prev_place = { sizeof g_prev_place };
static u32 *g_conv;                      /* VRAM converted for display */
static u8 g_keys[256];

static void toggle_fullscreen(void)
{
    DWORD style = GetWindowLong(g_hwnd, GWL_STYLE);
    if (!g_fullscreen) {
        MONITORINFO mi = { sizeof mi };
        GetWindowPlacement(g_hwnd, &g_prev_place);
        GetMonitorInfo(MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTOPRIMARY), &mi);
        SetWindowLong(g_hwnd, GWL_STYLE, style & ~WS_OVERLAPPEDWINDOW);
        SetWindowPos(g_hwnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        g_fullscreen = 1;
    } else {
        SetWindowLong(g_hwnd, GWL_STYLE, style | WS_OVERLAPPEDWINDOW);
        SetWindowPlacement(g_hwnd, &g_prev_place);
        SetWindowPos(g_hwnd, NULL, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        g_fullscreen = 0;
    }
}

static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_CLOSE: rt_log("window: close requested"); g_closed = 1; return 0;
    case WM_KEYDOWN: case WM_SYSKEYDOWN:
        if (w == VK_RETURN && (GetKeyState(VK_MENU) & 0x8000)) { toggle_fullscreen(); return 0; }
        if (w == VK_F11) { toggle_fullscreen(); return 0; }
        g_keys[w & 255] = 1;
        if (m == WM_SYSKEYDOWN && w != VK_F4) return 0;
        break;
    case WM_KEYUP: case WM_SYSKEYUP: g_keys[w & 255] = 0; break;
    case WM_KILLFOCUS: memset(g_keys, 0, sizeof g_keys); break;
    case WM_ERASEBKGND: return 1;
    }
    return DefWindowProcA(h, m, w, l);
}

void video_init(void)
{
    WNDCLASSA wc = {0};
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandle(NULL);
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hIcon = LoadIcon(NULL, IDI_APPLICATION);
    wc.lpszClassName = "LethalAlliancePC";
    RegisterClassA(&wc);
    RECT r = {0, 0, 480 * 2, 272 * 2};
    if (g_set.scale >= 3) { r.right = 480 * 3; r.bottom = 272 * 3; }
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    extern const char g_port_version[];
    char title[96]; snprintf(title, sizeof title, "Star Wars: Lethal Alliance - PC %s", g_port_version);
    g_hwnd = CreateWindowA("LethalAlliancePC", title, WS_OVERLAPPEDWINDOW | (getenv("NATIVE_HIDDEN") ? 0 : WS_VISIBLE),      /* NATIVE_HIDDEN=1: test runs without a window on the screen */
                           CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, NULL, NULL, wc.hInstance, NULL);
    g_conv = calloc(512 * 512, 4);
    if (g_set.fullscreen) toggle_fullscreen();
}

/* Screenshots for test runs. With Direct3D only the game thread may read its pictures back, so
   another thread (the test timer, --shots) asks for one and the game thread takes it here. */
static volatile LONG g_shot_req;
static char g_shot_path[MAX_PATH];
static HANDLE g_shot_done;

int video_request_shot(const char *path, unsigned wait_ms)
{
    if (!g_shot_done) g_shot_done = CreateEventA(NULL, FALSE, FALSE, NULL);
    snprintf(g_shot_path, sizeof g_shot_path, "%s", path);
    ResetEvent(g_shot_done);
    InterlockedExchange(&g_shot_req, 1);
    return WaitForSingleObject(g_shot_done, wait_ms) == WAIT_OBJECT_0;
}

void video_pump(void)
{
    MSG msg;
    if (g_shot_req) {
        video_screenshot(g_shot_path);
        InterlockedExchange(&g_shot_req, 0);
        SetEvent(g_shot_done);
    }
    while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
}

int video_closed(void) { return g_closed; }

static u32 px_to_argb(u32 p, int fmt)
{
    u32 r, g, b;
    switch (fmt) {
    case 0: r = (p & 31) << 3; g = ((p >> 5) & 63) << 2; b = ((p >> 11) & 31) << 3; break;
    case 1: r = (p & 31) << 3; g = ((p >> 5) & 31) << 3; b = ((p >> 10) & 31) << 3; break;
    case 2: r = (p & 15) * 17; g = ((p >> 4) & 15) * 17; b = ((p >> 8) & 15) * 17; break;
    default: r = p & 255; g = (p >> 8) & 255; b = (p >> 16) & 255; break;
    }
    return 0xFF000000u | (r << 16) | (g << 8) | b;
}

static u32 *g_last_px;
static int g_last_w, g_last_h, g_last_sw, g_last_sh;

/* Save the last frame shown (its visible part) as a 32-bit BMP. */
void video_screenshot(const char *path)
{
    { u32 *px; int w, h, sw, sh;
      if (ge_snapshot(&px, &w, &h, &sw, &sh)) { g_last_px = px; g_last_w = w; g_last_h = h; g_last_sw = sw; g_last_sh = sh; } }
    if (!g_last_px || g_last_sw <= 0 || g_last_sh <= 0) return;
    FILE *f = fopen(path, "wb");
    if (!f) return;
    int w = g_last_sw, h = g_last_sh;
    u32 size = 54 + (u32)w * h * 4;
    u8 hdr[54] = {'B', 'M'};
    memcpy(hdr + 2, &size, 4); hdr[10] = 54; hdr[14] = 40;
    memcpy(hdr + 18, &w, 4); s32 nh = -h; memcpy(hdr + 22, &nh, 4);
    hdr[26] = 1; hdr[28] = 32;
    fwrite(hdr, 1, 54, f);
    for (int y = 0; y < h; y++) fwrite(g_last_px + (size_t)y * g_last_w, 4, (size_t)w, f);
    fclose(f);
}

void video_present(u32 fb, int stride, int fmt)
{
    u32 *px;
    int w, h;
    if (ge_present(fb, stride, g_hwnd)) { g_last_px = NULL; video_pump(); return; }   /* Direct3D showed it */
    if (!ge_display_image(fb, stride, fmt, &px, &w, &h)) {
        /* the game drew this frame itself (videos, loading screens): show VRAM */
        int bpp = fmt == 3 ? 4 : 2;
        if (stride <= 0 || stride > 1024) stride = 512;
        for (int y = 0; y < 272; y++)
            for (int x = 0; x < 480; x++) {
                u32 a = fb + (u32)((y * stride + x) * bpp);
                g_conv[y * 480 + x] = px_to_argb(bpp == 4 ? LW(a) : LHU(a), fmt);
            }
        px = g_conv; w = 480; h = 272;
    }
    RECT rc;
    GetClientRect(g_hwnd, &rc);
    int cw = rc.right, ch = rc.bottom, dw = cw, dh = ch, dx = 0, dy = 0;
    /* the PSP picture is 480x272; keep its shape unless widescreen fill is on */
    int pw = w, ph = h;
    if (pw > 480 * 4) pw = 480 * 4;
    double aspect = g_set.widescreen ? 16.0 / 9.0 : 480.0 / 272.0;
    if ((double)cw / ch > aspect) { dw = (int)(ch * aspect); dx = (cw - dw) / 2; }
    else { dh = (int)(cw / aspect); dy = (ch - dh) / 2; }
    HDC dc = GetDC(g_hwnd);
    BITMAPINFO bi = {0};
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    SetStretchBltMode(dc, HALFTONE);
    SetBrushOrgEx(dc, 0, 0, NULL);
    /* black bars */
    if (dx) { PatBlt(dc, 0, 0, dx, ch, BLACKNESS); PatBlt(dc, dx + dw, 0, cw - dx - dw, ch, BLACKNESS); }
    if (dy) { PatBlt(dc, 0, 0, cw, dy, BLACKNESS); PatBlt(dc, 0, dy + dh, cw, ch - dy - dh, BLACKNESS); }
    /* only the visible 480x272 part of the target, scaled */
    int s = w / 480 > 0 && w % 480 == 0 ? w / 480 : 1;
    int sw = w >= 480 * s ? 480 * s : w, sh = h >= 272 * s ? 272 * s : h;
    StretchDIBits(dc, dx, dy, dw, dh, 0, h - sh, sw, sh, px, &bi, DIB_RGB_COLORS, SRCCOPY);
    g_last_px = px; g_last_w = w; g_last_h = h; g_last_sw = sw; g_last_sh = sh;
    ReleaseDC(g_hwnd, dc);
    video_pump();
}

/* ------------------------------------------------------------------ controls */

/* PSP buttons */
#define PSP_SELECT 0x0001
#define PSP_START  0x0008
#define PSP_UP     0x0010
#define PSP_RIGHT  0x0020
#define PSP_DOWN   0x0040
#define PSP_LEFT   0x0080
#define PSP_L      0x0100
#define PSP_R      0x0200
#define PSP_TRI    0x1000
#define PSP_CIRCLE 0x2000
#define PSP_CROSS  0x4000
#define PSP_SQUARE 0x8000

typedef struct { WORD buttons; BYTE lt, rt; SHORT lx, ly, rx, ry; } XPad;
typedef struct { DWORD packet; XPad pad; } XState;
typedef DWORD (WINAPI *XInputGetStateFn)(DWORD, XState *);
static XInputGetStateFn g_xinput;
static int g_xinput_tried;

static u8 stick(int v, int invert)
{
    if (v > -7000 && v < 7000) return 128;                 /* dead zone */
    int x = invert ? -v : v;
    x = 128 + x / 256;
    return (u8)(x < 0 ? 0 : x > 255 ? 255 : x);
}

/* Scripted presses for test runs: "--press start@25,cross@32.5,down@40:0.08" holds each
   button for 0.25 seconds by default (or the duration after ':') and saves a screenshot
   (native_press_N.bmp) just before it. */
#define MAX_PRESS 64
static struct { double at, duration; u32 btn; int shot; } g_press[MAX_PRESS];
static int g_npress;
static double g_t0;

static double now_s(void)
{
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c);
    return (double)c.QuadPart / (double)f.QuadPart;
}

void input_script(const char *spec)
{
    static const struct { const char *n; u32 b; } names[] = {
        {"select", PSP_SELECT}, {"start", PSP_START}, {"up", PSP_UP}, {"right", PSP_RIGHT},
        {"down", PSP_DOWN}, {"left", PSP_LEFT}, {"l", PSP_L}, {"r", PSP_R},
        {"triangle", PSP_TRI}, {"circle", PSP_CIRCLE}, {"cross", PSP_CROSS}, {"square", PSP_SQUARE},
        {"bug", 1u << 27}, {"sup", 1u << 28}, {"sdown", 1u << 29}, {"sleft", 1u << 30}, {"sright", 1u << 31},   /* left stick */
        {"shot", 0}};                                   /* shot@T: only a screenshot */
    g_t0 = now_s();
    char buf[1024];
    snprintf(buf, sizeof buf, "%s", spec);
    for (char *tok = strtok(buf, ","); tok && g_npress < MAX_PRESS; tok = strtok(NULL, ",")) {
        char *at = strchr(tok, '@');
        if (!at) continue;
        *at = 0;
        double duration = 0.25;
        char *dur = strchr(at + 1, ':');
        if (dur) { *dur = 0; duration = atof(dur + 1); }
        if (duration < 0.01) duration = 0.01;
        if (duration > 1.0) duration = 1.0;
        for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
            if (!_stricmp(tok, names[i].n)) {
                g_press[g_npress].at = atof(at + 1);
                g_press[g_npress].duration = duration;
                g_press[g_npress].btn = names[i].b;
                g_npress++;
            }
    }
    rt_log("input script: %d presses", g_npress);
}

static u32 script_buttons(void)
{
    if (!g_npress) return 0;
    double t = now_s() - g_t0;
    u32 b = 0;
    for (int i = 0; i < g_npress; i++) {
        if (t >= g_press[i].at - 0.05 && !g_press[i].shot) {
            g_press[i].shot = 1;
            char name[64];
            snprintf(name, sizeof name, "native_press_%d.bmp", i);
            video_screenshot(name);
            rt_log("input script: t=%.1f press %04X (screenshot %s)", t, g_press[i].btn, name);
        }
        if (t >= g_press[i].at && t < g_press[i].at + g_press[i].duration) b |= g_press[i].btn;
    }
    return b;
}

/* F12: save a bug report (screenshot + every draw of the next frames) in bug_reports. */
static void bug_report_key(void)
{
    static int was_down;
    int down = g_keys[VK_F12] || (script_buttons() & (1u << 27));   /* test runs: "bug@T" */
    if (down && !was_down) {
        extern char g_exe_dir[];
        void ge_bug_report(const char *base);
        char dir[MAX_PATH], base[MAX_PATH], shot[MAX_PATH + 8];
        SYSTEMTIME st; GetLocalTime(&st);
        snprintf(dir, sizeof dir, "%s\\bug_reports", g_exe_dir);
        CreateDirectoryA(dir, NULL);
        snprintf(base, sizeof base, "%s\\%04d-%02d-%02d_%02d-%02d-%02d", dir, st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        snprintf(shot, sizeof shot, "%s.bmp", base);
        video_screenshot(shot);
        ge_bug_report(base);
        { extern const char g_port_version[]; char t[128]; snprintf(t, sizeof t, "Star Wars: Lethal Alliance - PC %s  (bug report saved)", g_port_version); SetWindowTextA(g_hwnd, t); }
    }
    was_down = down;
}

/* An Xbox controller as a PSP: A = Cross (confirm on European PSPs), B = Circle, X = Square, Y = Triangle,
   Start = START, Back = SELECT, LB or LT = L, RB or RT = R, d-pad, left stick = the PSP's stick. The PSP has
   no right stick; it is passed on but the game does not read it. */
static u32 map_xpad(const XPad *p, u8 *lx, u8 *ly, u8 *rx, u8 *ry)
{
    u32 b = 0;
    WORD w = p->buttons;
    if (w & 0x0001) b |= PSP_UP;
    if (w & 0x0002) b |= PSP_DOWN;
    if (w & 0x0004) b |= PSP_LEFT;
    if (w & 0x0008) b |= PSP_RIGHT;
    if (w & 0x0010) b |= PSP_START;
    if (w & 0x0020) b |= PSP_SELECT;
    if (w & 0x0100) b |= PSP_L;
    if (w & 0x0200) b |= PSP_R;
    if (p->lt > 60) b |= PSP_L;
    if (p->rt > 60) b |= PSP_R;
    if (w & 0x1000) b |= PSP_CROSS;
    if (w & 0x2000) b |= PSP_CIRCLE;
    if (w & 0x4000) b |= PSP_SQUARE;
    if (w & 0x8000) b |= PSP_TRI;
    u8 x = stick(p->lx, 0), y = stick(p->ly, 1);
    if (x != 128 || y != 128) { *lx = x; *ly = y; }
    *rx = stick(p->rx, 0); *ry = stick(p->ry, 1);
    return b;
}

/* --xpad "a@28,start@45,lt@50,lup@55": a made-up Xbox controller for test runs, fed through map_xpad
   like a real one. Names: a b x y start back lb rb lt rt up down left right lup ldown lleft lright;
   each is held for a quarter second at its time. */
static struct { double at; WORD btn; int lt, rt, lx, ly; } g_xs[64];
static int g_nxs;
static double g_xs_t0;

void xpad_script_set(const char *spec)
{
    static const struct { const char *n; WORD b; int lt, rt, lx, ly; } names[] = {
        {"a", 0x1000}, {"b", 0x2000}, {"x", 0x4000}, {"y", 0x8000}, {"start", 0x0010}, {"back", 0x0020},
        {"lb", 0x0100}, {"rb", 0x0200}, {"lt", 0, 255}, {"rt", 0, 0, 255}, {"up", 0x0001}, {"down", 0x0002},
        {"left", 0x0004}, {"right", 0x0008}, {"lup", 0, 0, 0, 0, 32767}, {"ldown", 0, 0, 0, 0, -32768},
        {"lleft", 0, 0, 0, -32768}, {"lright", 0, 0, 0, 32767}};
    char buf[1024];
    snprintf(buf, sizeof buf, "%s", spec);
    g_xs_t0 = now_s();
    for (char *tok = strtok(buf, ","); tok && g_nxs < 64; tok = strtok(NULL, ",")) {
        char *at = strchr(tok, '@');
        if (!at) continue;
        *at = 0;
        for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
            if (!_stricmp(tok, names[i].n)) {
                g_xs[g_nxs].at = atof(at + 1); g_xs[g_nxs].btn = names[i].b; g_xs[g_nxs].lt = names[i].lt;
                g_xs[g_nxs].rt = names[i].rt; g_xs[g_nxs].lx = names[i].lx; g_xs[g_nxs].ly = names[i].ly; g_nxs++;
            }
    }
    rt_log("controller script: %d presses", g_nxs);
}

static int xpad_script(XPad *p)
{
    if (!g_nxs) return 0;
    double t = now_s() - g_xs_t0;
    memset(p, 0, sizeof *p);
    for (int i = 0; i < g_nxs; i++)
        if (t >= g_xs[i].at && t < g_xs[i].at + 0.25) {
            p->buttons |= g_xs[i].btn;
            if (g_xs[i].lt) p->lt = (BYTE)g_xs[i].lt;
            if (g_xs[i].rt) p->rt = (BYTE)g_xs[i].rt;
            if (g_xs[i].lx) p->lx = (SHORT)g_xs[i].lx;
            if (g_xs[i].ly) p->ly = (SHORT)g_xs[i].ly;
        }
    return 1;
}

void input_read(u32 *buttons, u8 *lx, u8 *ly, u8 *rx, u8 *ry)
{
    bug_report_key();
    u32 b = script_buttons() & ~(1u << 27);   /* the bug-report press is not a PSP button */
    int ax = 0, ay = 0;
    if (b & (1u << 28)) ay -= 127;
    if (b & (1u << 29)) ay += 127;
    if (b & (1u << 30)) ax -= 127;
    if (b & (1u << 31)) ax += 127;
    b &= 0x0FFFFFFF;
    if (GetForegroundWindow() == g_hwnd) {
        /* keyboard: WASD move, arrows d-pad, J/K/L/I = Square/Cross/Circle/Triangle */
        if (g_keys['W']) ay -= 127;
        if (g_keys['S']) ay += 127;
        if (g_keys['A']) ax -= 127;
        if (g_keys['D']) ax += 127;
        if (g_keys[VK_UP]) b |= PSP_UP;
        if (g_keys[VK_DOWN]) b |= PSP_DOWN;
        if (g_keys[VK_LEFT]) b |= PSP_LEFT;
        if (g_keys[VK_RIGHT]) b |= PSP_RIGHT;
        if (g_keys['K'] || g_keys[VK_SPACE]) b |= PSP_CROSS;
        if (g_keys['L']) b |= PSP_CIRCLE;
        if (g_keys['J']) b |= PSP_SQUARE;
        if (g_keys['I']) b |= PSP_TRI;
        if (g_keys['Q']) b |= PSP_L;
        if (g_keys['E']) b |= PSP_R;
        if (g_keys[VK_RETURN] || g_keys[VK_ESCAPE]) b |= PSP_START;
        if (g_keys[VK_BACK] || g_keys[VK_TAB]) b |= PSP_SELECT;
    }
    *lx = (u8)(128 + ax); *ly = (u8)(128 + ay);
    *rx = *ry = 128;
    if (!g_xinput_tried) {
        g_xinput_tried = 1;
        HMODULE m = LoadLibraryA("xinput1_4.dll");
        if (!m) m = LoadLibraryA("xinput9_1_0.dll");
        if (m) g_xinput = (XInputGetStateFn)GetProcAddress(m, "XInputGetState");
    }
    { void pspad_read(u32 *, u8 *, u8 *, u8 *, u8 *); pspad_read(&b, lx, ly, rx, ry); }   /* DualSense / DualShock 4 */
    XPad fake;
    if (xpad_script(&fake)) { b |= map_xpad(&fake, lx, ly, rx, ry); *buttons = b; return; }
    if (g_xinput) {
        /* XInputGetState is slow on an empty slot, so slots without a pad are tried once a second */
        static DWORD missing_since[4];
        DWORD now = GetTickCount();
        for (DWORD i = 0; i < 4; i++) {
            if (missing_since[i] && now - missing_since[i] < 1000) continue;
            XState st;
            if (g_xinput(i, &st) != 0) { missing_since[i] = now ? now : 1; continue; }
            missing_since[i] = 0;
            b |= map_xpad(&st.pad, lx, ly, rx, ry);
            break;
        }
    }
    *buttons = b;
}

/* ------------------------------------------------------------------ sound */

#define NCH 9
#define RING (44100)
#define ABUF 512
#define FADE 64
#define NBUF 8                      /* 8 x 512 samples: about 93 ms of slack when a frame is slow */
static s16 g_ring[NCH][RING * 2];
static int g_rd[NCH], g_cnt[NCH];
static int g_live[NCH], g_lastl[NCH], g_lastr[NCH], g_fade[NCH];   /* playing; its last sample; samples of fade-in left */
u32 g_snd_gaps;                      /* times a playing channel ran dry (speed log) */
static CRITICAL_SECTION g_alock;
static HWAVEOUT g_wave;
static HANDLE g_aevent, g_athread;
static volatile int g_audio_quit;
static int g_audio_busy[NBUF];

void audio_submit(int ch, const s16 *st, int n, int lvol, int rvol)
{
    if (ch < 0 || ch >= NCH) return;
    EnterCriticalSection(&g_alock);
    for (int i = 0; i < n && g_cnt[ch] < RING; i++) {
        int w = (g_rd[ch] + g_cnt[ch]) % RING;
        g_ring[ch][2 * w] = (s16)(st[2 * i] * lvol / 0x8000);
        g_ring[ch][2 * w + 1] = (s16)(st[2 * i + 1] * rvol / 0x8000);
        g_cnt[ch]++;
    }
    if (n > 0 && !g_live[ch]) { g_live[ch] = 1; g_fade[ch] = FADE; }
    LeaveCriticalSection(&g_alock);
}

int audio_queued(int ch)
{
    EnterCriticalSection(&g_alock);
    int n = ch >= 0 && ch < NCH ? g_cnt[ch] : 0;
    LeaveCriticalSection(&g_alock);
    return n;
}

static DWORD WINAPI audio_thread(void *arg)
{
    static s16 bufs[NBUF][ABUF * 2];
    static WAVEHDR hdr[NBUF];            /* Windows reads these until the device is reset: never on a stack */
    memset(hdr, 0, sizeof hdr);
    for (int i = 0; i < NBUF; i++) {
        hdr[i].lpData = (LPSTR)bufs[i];
        hdr[i].dwBufferLength = ABUF * 4;
        MMRESULT r = waveOutPrepareHeader(g_wave, &hdr[i], sizeof hdr[i]);
        if (r != MMSYSERR_NOERROR) {
            rt_log("audio: waveOutPrepareHeader failed (%u)", (unsigned)r);
            return 0;
        }
    }
    static int write_errors;
    static int turn;                     /* the buffers are filled in the order they play */
    while (!g_audio_quit) {
        for (int k0 = 0; k0 < NBUF; k0++) {
            int i = turn, waiting = 0;
            if (g_audio_busy[i] && !(hdr[i].dwFlags & WHDR_DONE)) break;
            g_audio_busy[i] = 0;
            for (int k = 0; k < NBUF; k++) waiting += g_audio_busy[k] && !(hdr[k].dwFlags & WHDR_DONE);
            if (waiting > 2) {
                /* Sound is still queued in Windows: rather wait for a full buffer than fill one up with silence. */
                int part = 0;
                EnterCriticalSection(&g_alock);
                for (int ch = 0; ch < NCH; ch++) part |= g_live[ch] && g_cnt[ch] < ABUF;
                LeaveCriticalSection(&g_alock);
                if (part) break;
            }
            turn = (turn + 1) % NBUF;
            static int mix[ABUF * 2];
            memset(mix, 0, sizeof mix);
            EnterCriticalSection(&g_alock);
            for (int ch = 0; ch < NCH; ch++) {
                int n = g_cnt[ch] < ABUF ? g_cnt[ch] : ABUF;
                for (int k = 0; k < n; k++) {
                    int r = (g_rd[ch] + k) % RING;
                    int sl = g_ring[ch][2 * r], sr = g_ring[ch][2 * r + 1];
                    if (g_fade[ch]) { g_fade[ch]--; sl = sl * (FADE - g_fade[ch]) / FADE; sr = sr * (FADE - g_fade[ch]) / FADE; }
                    mix[2 * k] += g_lastl[ch] = sl;
                    mix[2 * k + 1] += g_lastr[ch] = sr;
                }
                if (n < ABUF && g_live[ch]) {              /* dry: the last sample fades out, the next sound fades in */
                    for (int k = n; k < ABUF && k < n + FADE; k++) {
                        mix[2 * k] += g_lastl[ch] * (n + FADE - k) / FADE;
                        mix[2 * k + 1] += g_lastr[ch] * (n + FADE - k) / FADE;
                    }
                    g_live[ch] = 0; g_snd_gaps++;
                }
                g_rd[ch] = (g_rd[ch] + n) % RING;
                g_cnt[ch] -= n;
            }
            LeaveCriticalSection(&g_alock);
            int vol = g_set.volume;
            for (int k = 0; k < ABUF * 2; k++) {
                int v = mix[k] * vol / 100;
                bufs[i][k] = (s16)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
            }
            MMRESULT r = waveOutWrite(g_wave, &hdr[i], sizeof hdr[i]);
            if (r == MMSYSERR_NOERROR) g_audio_busy[i] = 1;
            else if (write_errors++ < 5) rt_log("audio: waveOutWrite failed (%u)", (unsigned)r);
        }
        WaitForSingleObject(g_aevent, 3);
    }
    return 0;
}

void audio_init(void)
{
    InitializeCriticalSection(&g_alock);
    WAVEFORMATEX wf = {0};
    wf.wFormatTag = WAVE_FORMAT_PCM;
    wf.nChannels = 2;
    wf.nSamplesPerSec = 44100;
    wf.wBitsPerSample = 16;
    wf.nBlockAlign = 4;
    wf.nAvgBytesPerSec = 44100 * 4;
    g_aevent = CreateEventA(NULL, FALSE, FALSE, NULL);
    if (waveOutOpen(&g_wave, WAVE_MAPPER, &wf, (DWORD_PTR)g_aevent, 0, CALLBACK_EVENT) != MMSYSERR_NOERROR) {
        rt_log("no sound device; the game runs without sound");
        return;
    }
    g_athread = CreateThread(NULL, 0, audio_thread, NULL, 0, NULL);
    if (g_athread) rt_log("audio: Windows output opened at 44100 Hz, volume %d%%", g_set.volume);
    else rt_log("audio: could not start the Windows output thread");
}

void rt_shutdown(void)
{
    /* The buffer headers are static, so Windows may go on reading them while the process ends:
       nothing to wait for here (waiting could hang on a lock the stopped game thread holds). */
    g_audio_quit = 1;
}
