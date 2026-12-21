/* pspad.c - PlayStation controllers read directly (no Steam needed): the DualSense
   (PS5, also the DualSense Edge) and the DualShock 4 (PS4), over USB or Bluetooth.

   The buttons map one to one onto the PSP's: Cross = Cross, Circle = Circle,
   Square = Square, Triangle = Triangle, L1 or L2 = L, R1 or R2 = R, Options = START,
   Create/Share = SELECT, the d-pad and the left stick. The right stick is passed on;
   the PSP has none, so the game does not read it.

   A thread finds the controller through the Windows HID functions (hid.dll and
   setupapi.dll, loaded when needed) and keeps reading its input reports; input_read
   takes the latest state. A controller plugged in later is found within 2 seconds. */
#include "kernel.h"
#include <windows.h>
#include <setupapi.h>
#include <stdio.h>
#include <string.h>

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

typedef struct { ULONG Size; USHORT VendorID, ProductID, VersionNumber; } HidAttr;
typedef void (WINAPI *HidGuidFn)(GUID *);
typedef BOOLEAN (WINAPI *HidAttrFn)(HANDLE, HidAttr *);
typedef HDEVINFO (WINAPI *GetClassDevsFn)(const GUID *, PCSTR, HWND, DWORD);
typedef BOOL (WINAPI *EnumIfFn)(HDEVINFO, PSP_DEVINFO_DATA, const GUID *, DWORD, PSP_DEVICE_INTERFACE_DATA);
typedef BOOL (WINAPI *IfDetailFn)(HDEVINFO, PSP_DEVICE_INTERFACE_DATA, PSP_DEVICE_INTERFACE_DETAIL_DATA_A, DWORD, PDWORD, PSP_DEVINFO_DATA);
typedef BOOL (WINAPI *DestroyFn)(HDEVINFO);

enum { PAD_NONE, PAD_DUALSENSE, PAD_DS4 };

static CRITICAL_SECTION g_lock;
static volatile int g_have;            /* a controller is connected and has sent a report */
static u32 g_btn;
static u8 g_lx = 128, g_ly = 128, g_rx = 128, g_ry = 128;

static int pad_kind(USHORT vid, USHORT pid)
{
    if (vid != 0x054C) return PAD_NONE;                        /* Sony */
    if (pid == 0x0CE6 || pid == 0x0DF2) return PAD_DUALSENSE;  /* DualSense, DualSense Edge */
    if (pid == 0x05C4 || pid == 0x09CC || pid == 0x0BA0) return PAD_DS4;  /* DualShock 4 v1, v2, USB adapter */
    return PAD_NONE;
}

/* One input report -> PSP buttons and sticks. Returns 0 for reports that carry no input. */
int pspad_parse(int kind, const u8 *r, int len, u32 *btn, u8 *lx, u8 *ly, u8 *rx, u8 *ry)
{
    int st, bt, l2, r2;                     /* offsets: sticks, the three button bytes, the triggers */
    if (len < 10) return 0;
    if (kind == PAD_DUALSENSE) {
        if (r[0] == 0x01 && len >= 64) { st = 1; bt = 8; l2 = 5; r2 = 6; }        /* USB */
        else if (r[0] == 0x31 && len >= 12) { st = 2; bt = 9; l2 = 6; r2 = 7; }   /* Bluetooth, full report */
        else if (r[0] == 0x01) { st = 1; bt = 5; l2 = 8; r2 = 9; }                /* Bluetooth, short report */
        else return 0;
    } else {
        if (r[0] == 0x01) { st = 1; bt = 5; l2 = 8; r2 = 9; }                     /* USB, and Bluetooth short */
        else if (r[0] == 0x11 && len >= 12) { st = 3; bt = 7; l2 = 10; r2 = 11; } /* Bluetooth, full report */
        else return 0;
    }
    if (bt + 2 >= len || r2 >= len) return 0;
    u8 b0 = r[bt], b1 = r[bt + 1];
    u32 b = 0;
    static const u32 hat[8] = {PSP_UP, PSP_UP | PSP_RIGHT, PSP_RIGHT, PSP_DOWN | PSP_RIGHT,
                               PSP_DOWN, PSP_DOWN | PSP_LEFT, PSP_LEFT, PSP_UP | PSP_LEFT};
    if ((b0 & 15) < 8) b |= hat[b0 & 15];
    if (b0 & 0x10) b |= PSP_SQUARE;
    if (b0 & 0x20) b |= PSP_CROSS;
    if (b0 & 0x40) b |= PSP_CIRCLE;
    if (b0 & 0x80) b |= PSP_TRI;
    if (b1 & 0x01) b |= PSP_L;                       /* L1 */
    if (b1 & 0x02) b |= PSP_R;                       /* R1 */
    if ((b1 & 0x04) || r[l2] > 60) b |= PSP_L;       /* L2 */
    if ((b1 & 0x08) || r[r2] > 60) b |= PSP_R;       /* R2 */
    if (b1 & 0x10) b |= PSP_SELECT;                  /* Create (PS5) / Share (PS4) */
    if (b1 & 0x20) b |= PSP_START;                   /* Options */
    *btn = b;
    *lx = r[st]; *ly = r[st + 1]; *rx = r[st + 2]; *ry = r[st + 3];
    return 1;
}

static HANDLE open_pad(int *kind)
{
    static HMODULE hid, sa;
    static HidGuidFn get_guid; static HidAttrFn get_attr;
    static GetClassDevsFn get_devs; static EnumIfFn enum_if; static IfDetailFn if_detail; static DestroyFn destroy;
    if (!hid) {
        hid = LoadLibraryA("hid.dll"); sa = LoadLibraryA("setupapi.dll");
        if (!hid || !sa) return INVALID_HANDLE_VALUE;
        get_guid = (HidGuidFn)GetProcAddress(hid, "HidD_GetHidGuid");
        get_attr = (HidAttrFn)GetProcAddress(hid, "HidD_GetAttributes");
        get_devs = (GetClassDevsFn)GetProcAddress(sa, "SetupDiGetClassDevsA");
        enum_if = (EnumIfFn)GetProcAddress(sa, "SetupDiEnumDeviceInterfaces");
        if_detail = (IfDetailFn)GetProcAddress(sa, "SetupDiGetDeviceInterfaceDetailA");
        destroy = (DestroyFn)GetProcAddress(sa, "SetupDiDestroyDeviceInfoList");
    }
    if (!get_guid || !get_attr || !get_devs || !enum_if || !if_detail || !destroy) return INVALID_HANDLE_VALUE;
    GUID g; get_guid(&g);
    HDEVINFO set = get_devs(&g, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE) return INVALID_HANDLE_VALUE;
    HANDLE found = INVALID_HANDLE_VALUE;
    SP_DEVICE_INTERFACE_DATA ifd = {sizeof ifd};
    for (DWORD i = 0; found == INVALID_HANDLE_VALUE && enum_if(set, NULL, &g, i, &ifd); i++) {
        DWORD need = 0;
        if_detail(set, &ifd, NULL, 0, &need, NULL);
        if (!need || need > 4096) continue;
        PSP_DEVICE_INTERFACE_DETAIL_DATA_A d = malloc(need);
        d->cbSize = sizeof *d;
        if (if_detail(set, &ifd, d, need, NULL, NULL)) {
            HANDLE h = CreateFileA(d->DevicePath, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
            if (h == INVALID_HANDLE_VALUE)   /* some drivers only allow reading */
                h = CreateFileA(d->DevicePath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
            if (h != INVALID_HANDLE_VALUE) {
                HidAttr a = {sizeof a};
                int k = get_attr(h, &a) ? pad_kind(a.VendorID, a.ProductID) : PAD_NONE;
                if (k) { found = h; *kind = k; rt_log("controller: %s (%04X:%04X)", k == PAD_DUALSENSE ? "DualSense" : "DualShock 4", a.VendorID, a.ProductID); }
                else CloseHandle(h);
            }
        }
        free(d);
    }
    destroy(set);
    return found;
}

static DWORD WINAPI pad_thread(void *arg)
{
    (void)arg;
    u8 rep[547];
    for (;;) {
        int kind = PAD_NONE;
        HANDLE h = open_pad(&kind);
        if (h == INVALID_HANDLE_VALUE) { Sleep(2000); continue; }
        DWORD got;
        while (ReadFile(h, rep, sizeof rep, &got, NULL)) {
            u32 b; u8 lx, ly, rx, ry;
            if (!pspad_parse(kind, rep, (int)got, &b, &lx, &ly, &rx, &ry)) continue;
            EnterCriticalSection(&g_lock);
            g_btn = b; g_lx = lx; g_ly = ly; g_rx = rx; g_ry = ry; g_have = 1;
            LeaveCriticalSection(&g_lock);
        }
        rt_log("controller: disconnected");
        EnterCriticalSection(&g_lock);
        g_have = 0; g_btn = 0;
        LeaveCriticalSection(&g_lock);
        CloseHandle(h);
    }
    return 0;
}

static u8 dead(u8 v) { return v > 108 && v < 148 ? 128 : v; }   /* the same dead zone as for Xbox sticks */

/* Adds a PlayStation controller's buttons; a stick out of its dead zone replaces the sticks. */
void pspad_read(u32 *buttons, u8 *lx, u8 *ly, u8 *rx, u8 *ry)
{
    static int started;
    if (!started) {
        started = 1;
        InitializeCriticalSection(&g_lock);
        CreateThread(NULL, 0, pad_thread, NULL, 0, NULL);
        return;
    }
    if (!g_have) return;
    EnterCriticalSection(&g_lock);
    *buttons |= g_btn;
    u8 x = dead(g_lx), y = dead(g_ly);
    if (x != 128 || y != 128) { *lx = x; *ly = y; }
    if (dead(g_rx) != 128 || dead(g_ry) != 128) { *rx = dead(g_rx); *ry = dead(g_ry); }
    LeaveCriticalSection(&g_lock);
}

/* --padtest: feed sample DualSense and DualShock 4 reports (USB and Bluetooth) through the parser. */
void pspad_selftest(void)
{
    static const struct { const char *name; int kind; int len; int set[8][2]; u32 want; } t[] = {
        {"DualSense USB: Cross + Options + d-pad left", PAD_DUALSENSE, 64, {{0, 0x01}, {1, 128}, {2, 128}, {8, 0x26}, {9, 0x20}}, PSP_CROSS | PSP_START | PSP_LEFT},
        {"DualSense USB: Circle + L1 + R2 trigger", PAD_DUALSENSE, 64, {{0, 0x01}, {1, 128}, {2, 128}, {8, 0x48}, {9, 0x01}, {6, 255}}, PSP_CIRCLE | PSP_L | PSP_R},
        {"DualSense Bluetooth: Triangle + Create", PAD_DUALSENSE, 78, {{0, 0x31}, {2, 128}, {3, 128}, {9, 0x88}, {10, 0x10}}, PSP_TRI | PSP_SELECT},
        {"DualSense Bluetooth short: Square + up", PAD_DUALSENSE, 10, {{0, 0x01}, {1, 128}, {2, 128}, {5, 0x10}}, PSP_SQUARE | PSP_UP},
        {"DualShock 4 USB: Cross + R1 + d-pad down", PAD_DS4, 64, {{0, 0x01}, {1, 128}, {2, 128}, {5, 0x24}, {6, 0x02}}, PSP_CROSS | PSP_R | PSP_DOWN},
        {"DualShock 4 Bluetooth: Circle + Share + Options", PAD_DS4, 78, {{0, 0x11}, {3, 128}, {4, 128}, {7, 0x48}, {8, 0x30}}, PSP_CIRCLE | PSP_SELECT | PSP_START},
    };
    int ok = 0, n = (int)(sizeof t / sizeof t[0]);
    for (int i = 0; i < n; i++) {
        u8 r[80] = {0};
        r[1] = r[2] = r[3] = r[4] = 128;
        for (int k = 0; k < 8 && (k == 0 || t[i].set[k][0]); k++) r[t[i].set[k][0]] = (u8)t[i].set[k][1];
        u32 b = 0; u8 lx, ly, rx, ry;
        int parsed = pspad_parse(t[i].kind, r, t[i].len, &b, &lx, &ly, &rx, &ry);
        int pass = parsed && b == t[i].want;
        ok += pass;
        rt_log("padtest %s: %s (got %04X, want %04X)", pass ? "ok  " : "FAIL", t[i].name, b, t[i].want);
    }
    rt_log("padtest: %d of %d passed", ok, n);
}
