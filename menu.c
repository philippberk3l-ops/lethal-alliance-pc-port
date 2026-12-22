/* menu.c - the start menu (manager) for Lethal Alliance PC.
   A plain Windows program: it edits the game's settings (native_settings.txt) and starts the
   launcher (LethalAlliancePC.exe). It lives in the same folder, next to your ISO.
   Its pictures come from your own ISO (PSP_GAME/PIC1.PNG, the picture the PSP shows behind the
   game in its menu); none are shipped with it. Mouse, keyboard or an Xbox controller.
   Build: zig cc -target x86_64-windows-gnu -O2 -municode -Wl,--subsystem,windows menu.c
          -lgdi32 -luser32 -lshell32 -ladvapi32 -o LethalAllianceMenu.exe */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W0 1180
#define H0 700
#define SIDE 240                          /* the width of the side bar at the left */
#define MX 290                            /* where the page starts */
#define TITLE L"Lethal Alliance PC"

static wchar_t dir[1024];                 /* the folder this program is in */
static HWND wnd;
static int dpi = 96;
static HANDLE game;                       /* the started launcher, while it runs */
static int hover = -1;
static int page;                          /* 0 play, 1 settings, 2 updates, 3 controls */

static int scale_sel = 2, wide_sel, smooth_sel = 1, hd_sel = 1, full_sel, lang_sel = 1;
static wchar_t last_when[64], last_why[200], cpu_name[128], built_when[64], iso_name[260];
static int has_avx2, built, update_waiting;

enum { B_NAV0, B_NAV1, B_NAV2, B_NAV3, B_PLAY, B_LOG, B_FOLDER, B_CLEAN,
       B_SC1, B_SC2, B_SC3, B_SC4, B_WS0, B_WS1, B_SM1, B_SM0, B_WIN, B_FULL,
       B_L1, B_L2, B_L3, B_L4, B_L5, B_CK_FULL, B_CK_WIDE, B_CK_SMOOTH, B_MIN, B_CLOSE, B_HD, B_N };
/* left, top, width, height at 96 dpi; and the page each one is on (-1: all) */
static const struct { int x, y, w, h, page; } box[B_N] = {
    {22, 140, 196, 44, -1}, {22, 196, 196, 44, -1}, {22, 252, 196, 44, -1}, {22, 308, 196, 44, -1},
    {MX, 156, 360, 62, 0}, {MX, 284, 150, 34, 0}, {MX + 160, 284, 150, 34, 0},
    {MX, 300, 300, 44, 2},
    {MX, 178, 150, 38, 1}, {MX + 160, 178, 150, 38, 1}, {MX + 320, 178, 150, 38, 1}, {MX + 480, 178, 160, 38, 1},
    {MX, 262, 230, 38, 1}, {MX + 240, 262, 230, 38, 1},
    {MX, 346, 230, 38, 1}, {MX + 240, 346, 230, 38, 1},
    {MX, 430, 230, 38, 1}, {MX + 240, 430, 230, 38, 1},
    {MX, 514, 120, 38, 1}, {MX + 130, 514, 120, 38, 1}, {MX + 260, 514, 120, 38, 1}, {MX + 390, 514, 120, 38, 1}, {MX + 520, 514, 120, 38, 1},
    {MX, 236, 120, 22, 0}, {MX + 130, 236, 110, 22, 0}, {MX + 250, 236, 150, 22, 0},
    {W0 - 92, 6, 40, 32, -1}, {W0 - 48, 6, 40, 32, -1},
    {MX + 480, 346, 160, 38, 1},
};

static int S(int v) { return MulDiv(v, dpi, 96); }

static void in_dir(wchar_t *out, size_t n, const wchar_t *name) { _snwprintf(out, n, L"%ls\\%ls", dir, name); out[n - 1] = 0; }

static int read_text(const wchar_t *name, char *buf, size_t n)
{
    wchar_t p[1200];
    in_dir(p, 1200, name);
    FILE *f = _wfopen(p, L"rb");
    buf[0] = 0;
    if (!f) return 0;
    size_t got = fread(buf, 1, n - 1, f);
    buf[got] = 0;
    fclose(f);
    return 1;
}

static int write_text(const wchar_t *name, const char *text)
{
    wchar_t p[1200];
    in_dir(p, 1200, name);
    FILE *f = _wfopen(p, L"wb");
    if (!f) { MessageBoxW(wnd, L"Couldn't save the setting. Is the folder write-protected?", TITLE, MB_ICONWARNING); return 0; }
    fputs(text, f);
    fclose(f);
    return 1;
}

/* ---- settings: native_settings.txt, "key=value" lines; the game writes the same defaults ---- */

static const char defaults[] =
    "# Lethal Alliance PC settings. Change a value, save, start the game again.\n"
    "# scale: inner picture size, 1 = PSP (480x272), 2 = 960x544, 3 = 1440x816, 4 = 1920x1088\n"
    "scale=2\n"
    "# widescreen: 1 = fill a 16:9 screen\nwidescreen=0\n"
    "# smooth: 1 = smooth (filtered) textures\nsmooth=1\n"
    "# hd: 1 = use the HD textures in the textures folder, if there is one\nhd=1\n"
    "fullscreen=0\nvsync=1\nvolume=80\n"
    "# language: 1 English, 2 French, 3 Spanish, 4 German, 5 Italian\nlanguage=1\n"
    "# confirm_cross: 1 = Cross confirms, Circle cancels\nconfirm_cross=1\n"
    "# args: start-up options for the game, such as -lang en\nargs=\n"
    "log_hle=0\n";

static int get_setting(const char *b, const char *key, int def)
{
    size_t k = strlen(key);
    for (const char *l = b; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : NULL)
        if (!strncmp(l, key, k) && l[k] == '=') return atoi(l + k + 1);
    return def;
}

/* Change one line, keep every other line (and your comments) as it is. */
static void set_setting(const char *key, int val)
{
    static char in[16000], out[17000];
    if (!read_text(L"native_settings.txt", in, sizeof in) || !in[0]) strcpy(in, defaults);
    size_t k = strlen(key), n = 0;
    int found = 0;
    for (const char *l = in; *l;) {
        const char *e = strchr(l, '\n');
        size_t len = e ? (size_t)(e - l + 1) : strlen(l);
        if (!strncmp(l, key, k) && l[k] == '=') { n += snprintf(out + n, sizeof out - n, "%s=%d\n", key, val); found = 1; }
        else { memcpy(out + n, l, len); n += len; }
        l += len;
        if (n > sizeof out - 64) break;
    }
    if (!found) n += snprintf(out + n, sizeof out - n, "%s%s=%d\n", n && out[n - 1] != '\n' ? "\n" : "", key, val);
    out[n] = 0;
    write_text(L"native_settings.txt", out);
}

static void load_settings(void)
{
    static char b[16000];
    if (!read_text(L"native_settings.txt", b, sizeof b)) strcpy(b, defaults);
    scale_sel = get_setting(b, "scale", 2);
    if (scale_sel < 1 || scale_sel > 4) scale_sel = 2;
    wide_sel = get_setting(b, "widescreen", 0) != 0;
    smooth_sel = get_setting(b, "smooth", 1) != 0;
    hd_sel = get_setting(b, "hd", 1) != 0;
    full_sel = get_setting(b, "fullscreen", 0) != 0;
    lang_sel = get_setting(b, "language", 1);
    if (lang_sel < 1 || lang_sel > 5) lang_sel = 1;
}

/* ---- what the play page shows ---- */

static void file_time_text(const FILETIME *ft, wchar_t *out, size_t n)
{
    FILETIME local;
    SYSTEMTIME st;
    FileTimeToLocalFileTime(ft, &local);
    FileTimeToSystemTime(&local, &st);
    _snwprintf(out, n - 1, L"%02d.%02d.%04d %02d:%02d", st.wDay, st.wMonth, st.wYear, st.wHour, st.wMinute);
    out[n - 1] = 0;
}

/* The last run, from the game's log: the FATAL line if it stopped with an error. */
static void load_report(void)
{
    static char b[65536];
    wchar_t p[1200];
    WIN32_FILE_ATTRIBUTE_DATA a;
    last_when[0] = last_why[0] = 0;
    in_dir(p, 1200, L"native_log.txt");
    if (!GetFileAttributesExW(p, GetFileExInfoStandard, &a)) return;
    file_time_text(&a.ftLastWriteTime, last_when, 64);
    FILE *f = _wfopen(p, L"rb");
    if (!f) return;
    long size = (fseek(f, 0, SEEK_END), ftell(f));
    fseek(f, size > (long)sizeof b - 1 ? size - (long)sizeof b + 1 : 0, SEEK_SET);
    size_t got = fread(b, 1, sizeof b - 1, f);
    b[got] = 0;
    fclose(f);
    char *w = NULL;
    for (char *s = strstr(b, "FATAL: "); s; s = strstr(s + 1, "FATAL: ")) w = s;
    if (!w) { wcscpy(last_why, L"closed normally"); return; }
    w += 7;
    w[strcspn(w, "\r\n")] = 0;
    MultiByteToWideChar(CP_ACP, 0, w, -1, last_why, 199);
    last_why[199] = 0;
}

/* Built yet? And is the translator or the runtime newer than the build? */
static void load_build(void)
{
    wchar_t p[1200];
    WIN32_FILE_ATTRIBUTE_DATA exe, up;
    in_dir(p, 1200, L"LethalAllianceNative.exe");
    built = GetFileAttributesExW(p, GetFileExInfoStandard, &exe) != 0;
    built_when[0] = 0;
    if (built) file_time_text(&exe.ftLastWriteTime, built_when, 64);
    update_waiting = 0;
    in_dir(p, 1200, L"LethalAlliancePC_update\\psp2c.py");
    if (GetFileAttributesExW(p, GetFileExInfoStandard, &up) && (!built || CompareFileTime(&up.ftLastWriteTime, &exe.ftLastWriteTime) > 0))
        update_waiting = 1;
    WIN32_FIND_DATAW fd;
    in_dir(p, 1200, L"LethalAlliancePC_update\\runtime\\*");
    HANDLE h = FindFirstFileW(p, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && (!built || CompareFileTime(&fd.ftLastWriteTime, &exe.ftLastWriteTime) > 0))
                update_waiting = 1;
        while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    iso_name[0] = 0;
    in_dir(p, 1200, L"*.iso");
    h = FindFirstFileW(p, &fd);
    if (h != INVALID_HANDLE_VALUE) { wcsncpy(iso_name, fd.cFileName, 259); iso_name[259] = 0; FindClose(h); }
}

/* ---- pictures: from the ISO's PSP_GAME/PIC1.PNG (or your own menu_cover.png/.jpg) ---- */
static void *pic;                         /* a GDI+ picture, NULL: none */
static int pic_is_disc;                   /* 1: the disc's 480x272 title picture */
static int (WINAPI *gp_load)(const wchar_t *, void **);
static int (WINAPI *gp_from)(HDC, void **);
static int (WINAPI *gp_mode)(void *, int);
static int (WINAPI *gp_draw)(void *, void *, int, int, int, int);
static int (WINAPI *gp_draw_part)(void *, void *, int, int, int, int, int, int, int, int, int, void *, void *, void *);
static int (WINAPI *gp_end)(void *);
static int (WINAPI *gp_width)(void *, UINT *);
static int (WINAPI *gp_height)(void *, UINT *);
static int (WINAPI *gp_free)(void *);
static int (WINAPI *gp_brush)(UINT, void **);
static int (WINAPI *gp_fillrect)(void *, void *, int, int, int, int);
static int (WINAPI *gp_brush_free)(void *);
static int (WINAPI *gp_smooth)(void *, int);
static int (WINAPI *gp_ellipse)(void *, void *, int, int, int, int);

/* One file from an ISO 9660 image: "PSP_GAME/PIC1.PNG". Returns malloc'd bytes, or NULL. */
static unsigned char *iso_file(const wchar_t *iso, const char *path, unsigned *size)
{
    FILE *f = _wfopen(iso, L"rb");
    if (!f) return NULL;
    unsigned char pvd[2048];
    unsigned lba = 0, len = 0;
    if (_fseeki64(f, 16 * 2048LL, SEEK_SET) || fread(pvd, 1, 2048, f) != 2048 || memcmp(pvd + 1, "CD001", 5)) { fclose(f); return NULL; }
    memcpy(&lba, pvd + 156 + 2, 4); memcpy(&len, pvd + 156 + 10, 4);
    char part[64];
    while (*path) {
        size_t n = strcspn(path, "/");
        if (n >= sizeof part) { fclose(f); return NULL; }
        memcpy(part, path, n); part[n] = 0;
        path += n + (path[n] == '/');
        if (len > (1u << 20)) { fclose(f); return NULL; }
        unsigned char *d = malloc(len);
        if (!d || _fseeki64(f, (long long)lba * 2048, SEEK_SET) || fread(d, 1, len, f) != len) { free(d); fclose(f); return NULL; }
        int found = 0;
        for (unsigned i = 0; i < len;) {
            unsigned rl = d[i];
            if (!rl) { i = (i / 2048 + 1) * 2048; continue; }
            unsigned nl = d[i + 32];
            char name[64] = {0};
            if (nl < sizeof name) memcpy(name, d + i + 33, nl);
            char *semi = strchr(name, ';');
            if (semi) *semi = 0;
            if (!_stricmp(name, part)) { memcpy(&lba, d + i + 2, 4); memcpy(&len, d + i + 10, 4); found = 1; break; }
            i += rl;
        }
        free(d);
        if (!found) { fclose(f); return NULL; }
    }
    unsigned char *out = len < (16u << 20) ? malloc(len) : NULL;
    if (!out || _fseeki64(f, (long long)lba * 2048, SEEK_SET) || fread(out, 1, len, f) != len) { free(out); fclose(f); return NULL; }
    fclose(f);
    *size = len;
    return out;
}

static int gdiplus_start(void)
{
    static int started;
    if (started) return started > 0;
    started = -1;
    HMODULE m = LoadLibraryW(L"gdiplus.dll");
    if (!m) return 0;
#define GP(var, name) *(void **)&var = (void *)GetProcAddress(m, name)
    int (WINAPI *startup)(ULONG_PTR *, const void *, void *);
    struct { UINT32 version; void *callback; BOOL no_thread, no_codecs; } in = {1, NULL, FALSE, FALSE};
    ULONG_PTR token;
    GP(startup, "GdiplusStartup");
    GP(gp_load, "GdipLoadImageFromFile"); GP(gp_from, "GdipCreateFromHDC"); GP(gp_mode, "GdipSetInterpolationMode");
    GP(gp_draw, "GdipDrawImageRectI"); GP(gp_draw_part, "GdipDrawImageRectRectI"); GP(gp_end, "GdipDeleteGraphics");
    GP(gp_width, "GdipGetImageWidth"); GP(gp_height, "GdipGetImageHeight"); GP(gp_free, "GdipDisposeImage");
    GP(gp_brush, "GdipCreateSolidFill"); GP(gp_fillrect, "GdipFillRectangleI"); GP(gp_brush_free, "GdipDeleteBrush");
    GP(gp_smooth, "GdipSetSmoothingMode"); GP(gp_ellipse, "GdipFillEllipseI");
#undef GP
    if (!startup || !gp_load || !gp_from || !gp_mode || !gp_draw || !gp_draw_part || !gp_end || !gp_width || !gp_height ||
        !gp_free || !gp_brush || !gp_fillrect || !gp_brush_free || !gp_smooth || !gp_ellipse || startup(&token, &in, NULL)) return 0;
    started = 1;
    return 1;
}

static void load_pictures(void)
{
    static int tried_disc;
    if (!gdiplus_start()) return;
    if (pic) { gp_free(pic); pic = NULL; }
    pic_is_disc = 0;
    wchar_t path[1200];
    /* your own picture wins: menu_cover.png or .jpg next to this program */
    const wchar_t *own[2] = {L"menu_cover.png", L"menu_cover.jpg"};
    for (int i = 0; i < 2 && !pic; i++) {
        in_dir(path, 1200, own[i]);
        if (GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES && gp_load(path, &pic)) pic = NULL;
    }
    if (pic) return;
    /* the disc's picture, kept in the build folder after the first time */
    in_dir(path, 1200, L"LethalAlliancePC_build\\menu_pic1.png");
    if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES && iso_name[0] && !tried_disc) {
        tried_disc = 1;
        wchar_t iso[1200];
        unsigned n = 0;
        in_dir(iso, 1200, iso_name);
        unsigned char *png = iso_file(iso, "PSP_GAME/PIC1.PNG", &n);
        if (png) {
            wchar_t d[1200];
            in_dir(d, 1200, L"LethalAlliancePC_build");
            CreateDirectoryW(d, NULL);
            FILE *f = _wfopen(path, L"wb");
            if (f) { fwrite(png, 1, n, f); fclose(f); }
            free(png);
        }
    }
    if (GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES && !gp_load(path, &pic)) {
        UINT w = 0, h = 0;
        gp_width(pic, &w); gp_height(pic, &h);
        pic_is_disc = w == 480 && h == 272;
    }
}

/* Part (sx, sy, sw, sh) of the picture, in pixels of the picture, into a box at 96 dpi. */
static void draw_pic(void *g, int x, int y, int w, int h, int sx, int sy, int sw, int sh)
{
    gp_draw_part(g, pic, S(x), S(y), S(w), S(h), sx, sy, sw, sh, 2, NULL, NULL, NULL);
}

static void shade(void *g, int x, int y, int w, int h, UINT argb)
{
    void *b = NULL;
    if (gp_brush(argb, &b)) return;
    gp_fillrect(g, b, S(x), S(y), S(w), S(h));
    gp_brush_free(b);
}

static void load_cpu(void)
{
    HKEY k;
    DWORD n = sizeof cpu_name - sizeof *cpu_name, type = 0;
    wcscpy(cpu_name, L"unknown");
    if (!RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", 0, KEY_READ, &k)) {
        wchar_t b[128] = {0};
        if (!RegQueryValueExW(k, L"ProcessorNameString", NULL, &type, (BYTE *)b, &n) && type == REG_SZ && b[0]) wcscpy(cpu_name, b);
        RegCloseKey(k);
    }
    has_avx2 = IsProcessorFeaturePresent(40) != 0;          /* 40: AVX2 */
}

static wchar_t version[32];
static void load_version(void)
{
    char b[64];
    version[0] = 0;
    if (read_text(L"VERSION.txt", b, sizeof b) || read_text(L"LethalAlliancePC_update\\VERSION.txt", b, sizeof b)) {
        b[strcspn(b, "\r\n")] = 0;
        MultiByteToWideChar(CP_UTF8, 0, b, -1, version, 31);
    }
}

static void reload(void) { load_settings(); load_report(); load_build(); load_version(); InvalidateRect(wnd, NULL, FALSE); }

/* ---- starting the launcher ---- */

static int game_running(void)
{
    if (game && WaitForSingleObject(game, 0) != WAIT_TIMEOUT) { CloseHandle(game); game = NULL; }
    return game != NULL;
}

static void start(const wchar_t *mode)
{
    if (game_running()) return;
    wchar_t exe[1200], cmd[1400];
    in_dir(exe, 1200, L"LethalAlliancePC.exe");
    if (GetFileAttributesW(exe) == INVALID_FILE_ATTRIBUTES) {
        MessageBoxW(wnd, L"LethalAlliancePC.exe is not in this folder. Put this menu next to it.", TITLE, MB_ICONWARNING);
        return;
    }
    if (!iso_name[0]) {
        MessageBoxW(wnd, L"There is no ISO in this folder. Put your own dump of Star Wars: Lethal Alliance (an .iso file) here.", TITLE, MB_ICONWARNING);
        return;
    }
    _snwprintf(cmd, 1400, L"\"%ls\" %ls", exe, mode);
    cmd[1399] = 0;
    STARTUPINFOW si = {0};
    PROCESS_INFORMATION pi = {0};
    si.cb = sizeof si;
    if (!CreateProcessW(exe, cmd, NULL, NULL, FALSE, CREATE_NEW_CONSOLE, NULL, dir, &si, &pi)) {
        MessageBoxW(wnd, L"Windows couldn't start LethalAlliancePC.exe.", TITLE, MB_ICONWARNING);
        return;
    }
    CloseHandle(pi.hThread);
    game = pi.hProcess;
}

static void click(int b)
{
    wchar_t p[1200];
    switch (b) {
    case B_PLAY: start(L"--play"); break;
    case B_CLEAN:
        if (MessageBoxW(wnd, L"Build the whole game again from your ISO? That takes a few minutes, then the game starts.", TITLE, MB_YESNO | MB_ICONQUESTION) == IDYES)
            start(L"--clean");
        break;
    case B_LOG:
        in_dir(p, 1200, L"native_log.txt");
        if ((INT_PTR)ShellExecuteW(wnd, L"open", p, NULL, dir, SW_SHOWNORMAL) <= 32)
            MessageBoxW(wnd, L"There is no log yet. Play once first.", TITLE, MB_ICONINFORMATION);
        break;
    case B_FOLDER: ShellExecuteW(wnd, L"open", dir, NULL, NULL, SW_SHOWNORMAL); break;
    case B_NAV0: case B_NAV1: case B_NAV2: case B_NAV3: page = b - B_NAV0; reload(); break;
    case B_SC1: case B_SC2: case B_SC3: case B_SC4: scale_sel = b - B_SC1 + 1; set_setting("scale", scale_sel); break;
    case B_WS0: case B_WS1: wide_sel = b == B_WS1; set_setting("widescreen", wide_sel); break;
    case B_SM1: case B_SM0: smooth_sel = b == B_SM1; set_setting("smooth", smooth_sel); break;
    case B_HD: hd_sel = !hd_sel; set_setting("hd", hd_sel); break;
    case B_WIN: case B_FULL: full_sel = b == B_FULL; set_setting("fullscreen", full_sel); break;
    case B_L1: case B_L2: case B_L3: case B_L4: case B_L5: lang_sel = b - B_L1 + 1; set_setting("language", lang_sel); break;
    case B_CK_FULL: full_sel = !full_sel; set_setting("fullscreen", full_sel); break;
    case B_CK_WIDE: wide_sel = !wide_sel; set_setting("widescreen", wide_sel); break;
    case B_CK_SMOOTH: smooth_sel = !smooth_sel; set_setting("smooth", smooth_sel); break;
    case B_MIN: ShowWindow(wnd, SW_MINIMIZE); break;
    case B_CLOSE: DestroyWindow(wnd); break;
    }
    InvalidateRect(wnd, NULL, FALSE);
}

static int hit(int x, int y)
{
    for (int i = 0; i < B_N; i++)
        if ((box[i].page < 0 || box[i].page == page) && x >= S(box[i].x) && x < S(box[i].x + box[i].w) && y >= S(box[i].y) && y < S(box[i].y + box[i].h)) return i;
    return -1;
}

/* ---- drawing ---- */

static HFONT font(int px, int weight, const wchar_t *face)
{
    return CreateFontW(-S(px), 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, face);
}

#define UI L"Segoe UI"
#define WIDE L"Bahnschrift"                /* Windows' own DIN-like face: the titles and buttons */

static void text(HDC dc, int x, int y, int w, int h, const wchar_t *s, int px, int weight, COLORREF c, UINT flags, const wchar_t *face)
{
    HFONT f = font(px, weight, face), old = SelectObject(dc, f);
    RECT r = {S(x), S(y), S(x + w), S(y + h)};
    SetTextColor(dc, c);
    DrawTextW(dc, s, -1, &r, flags | DT_NOPREFIX);
    SelectObject(dc, old);
    DeleteObject(f);
}

static void panel(HDC dc, int x, int y, int w, int h, int radius, COLORREF fill, COLORREF edge)
{
    HBRUSH b = CreateSolidBrush(fill);
    HPEN p = CreatePen(PS_SOLID, S(1) > 0 ? S(1) : 1, edge);
    HGDIOBJ ob = SelectObject(dc, b), op = SelectObject(dc, p);
    RoundRect(dc, S(x), S(y), S(x + w), S(y + h), S(radius), S(radius));
    SelectObject(dc, ob);
    SelectObject(dc, op);
    DeleteObject(b);
    DeleteObject(p);
}

static void fill(HDC dc, int x, int y, int w, int h, COLORREF c)
{
    RECT r = {S(x), S(y), S(x + w), S(y + h)};
    HBRUSH b = CreateSolidBrush(c);
    FillRect(dc, &r, b);
    DeleteObject(b);
}

/* colours: the Battlefront-style steel blue */
#define BG       RGB(11, 16, 23)
#define SIDEBG   RGB(19, 27, 37)
#define TEAL     RGB(92, 176, 222)
#define BTN      RGB(27, 44, 60)
#define BTN_HI   RGB(36, 60, 80)
#define BTN_EDGE RGB(58, 92, 118)
#define SEL      RGB(38, 84, 110)
#define SEL_EDGE RGB(126, 196, 230)
#define DIM      RGB(138, 152, 166)
#define MID      RGB(196, 206, 216)
#define WHITE    RGB(232, 238, 244)
#define ONE(x, y, s, px, weight, colour) text(dc, x, y, W0 - (x) - 40, (px) + 14, s, px, weight, colour, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS, UI)

static void choice(HDC dc, int b, const wchar_t *label, int on)
{
    panel(dc, box[b].x, box[b].y, box[b].w, box[b].h, 8, on ? SEL : hover == b ? BTN_HI : BTN, on ? SEL_EDGE : hover == b ? RGB(90, 136, 168) : BTN_EDGE);
    text(dc, box[b].x, box[b].y, box[b].w, box[b].h, label, 16, on ? 500 : 300, on ? WHITE : MID, DT_CENTER | DT_VCENTER | DT_SINGLELINE, WIDE);
}

static void checkbox(HDC dc, int b, const wchar_t *label, int on)
{
    int x = box[b].x, y = box[b].y + 4;
    panel(dc, x, y, 14, 14, 3, on ? RGB(232, 240, 248) : RGB(22, 30, 40), hover == b ? SEL_EDGE : RGB(170, 184, 198));
    if (on) {
        HPEN p = CreatePen(PS_SOLID, S(2), RGB(20, 40, 56));
        HGDIOBJ op = SelectObject(dc, p);
        MoveToEx(dc, S(x + 3), S(y + 7), NULL); LineTo(dc, S(x + 6), S(y + 10)); LineTo(dc, S(x + 11), S(y + 3));
        SelectObject(dc, op); DeleteObject(p);
    }
    text(dc, x + 20, box[b].y, box[b].w - 20, box[b].h, label, 14, 400, MID, DT_LEFT | DT_VCENTER | DT_SINGLELINE, UI);
}

static void page_play(HDC dc)
{
    wchar_t s[1400];
    const int running = game_running();
    const int b = B_PLAY;
    panel(dc, box[b].x, box[b].y, box[b].w, box[b].h, 6,
          running ? RGB(30, 40, 50) : hover == b ? RGB(52, 132, 168) : RGB(40, 110, 144), running ? RGB(80, 96, 110) : SEL_EDGE);
    if (!running) {                                          /* the play arrow */
        POINT t[3] = {{S(box[b].x + 108), S(box[b].y + 22)}, {S(box[b].x + 108), S(box[b].y + 40)}, {S(box[b].x + 122), S(box[b].y + 31)}};
        HBRUSH br = CreateSolidBrush(WHITE);
        HPEN pn = CreatePen(PS_SOLID, 1, WHITE);
        HGDIOBJ ob = SelectObject(dc, br), op = SelectObject(dc, pn);
        Polygon(dc, t, 3);
        SelectObject(dc, ob); SelectObject(dc, op); DeleteObject(br); DeleteObject(pn);
    }
    text(dc, box[b].x + (running ? 0 : 34), box[b].y, box[b].w - (running ? 0 : 34), box[b].h, running ? L"RUNNING" : L"LAUNCH", 24, 300, WHITE,
         DT_CENTER | DT_VCENTER | DT_SINGLELINE, WIDE);
    checkbox(dc, B_CK_FULL, L"Full screen", full_sel);
    checkbox(dc, B_CK_WIDE, L"Fill 16:9", wide_sel);
    checkbox(dc, B_CK_SMOOTH, L"Smooth textures", smooth_sel);
    choice(dc, B_LOG, L"Open log  \x25B8", 0);
    choice(dc, B_FOLDER, L"Open folder  \x25B8", 0);
    if (running) ONE(MX, 340, L"The game is running. Close it to start it again.", 14, 400, TEAL);
    else if (update_waiting || !built) ONE(MX, 340, L"It builds first: this can take a few minutes.", 14, 400, TEAL);
    _snwprintf(s, 1399, L"Game:  %ls", iso_name[0] ? iso_name : L"no ISO in this folder yet"); s[1399] = 0;
    ONE(MX, 376, s, 14, 400, iso_name[0] ? MID : RGB(255, 140, 110));
    _snwprintf(s, 1399, L"Processor:  %ls   %ls", cpu_name, has_avx2 ? L"(AVX2: yes)" : L"(AVX2: no, the game needs it)"); s[1399] = 0;
    ONE(MX, 400, s, 14, 400, DIM);
    if (last_when[0]) _snwprintf(s, 1399, L"Last run %ls:  %ls", last_when, last_why);
    else _snwprintf(s, 1399, L"No run yet.");
    s[1399] = 0;
    ONE(MX, 424, s, 14, 400, DIM);
}

static void label(HDC dc, int y, const wchar_t *s) { text(dc, MX, y, 600, 22, s, 13, 600, TEAL, DT_LEFT | DT_SINGLELINE, UI); }

static void page_settings(HDC dc)
{
    static const wchar_t *lang[5] = {L"English", L"Fran\x00E7" L"ais", L"Espa\x00F1ol", L"Deutsch", L"Italiano"};
    label(dc, 154, L"PICTURE SIZE   \x2013   bigger is sharper, but slower");
    choice(dc, B_SC1, L"PSP  480\x00D7" L"272", scale_sel == 1);
    choice(dc, B_SC2, L"2\x00D7  960\x00D7" L"544", scale_sel == 2);
    choice(dc, B_SC3, L"3\x00D7  1440\x00D7" L"816", scale_sel == 3);
    choice(dc, B_SC4, L"4\x00D7  1920\x00D7" L"1088", scale_sel == 4);
    label(dc, 238, L"PICTURE SHAPE");
    choice(dc, B_WS0, L"As the PSP", !wide_sel);
    choice(dc, B_WS1, L"Fill 16:9", wide_sel);
    label(dc, 322, L"TEXTURES");
    choice(dc, B_SM1, L"Smooth", smooth_sel);
    choice(dc, B_SM0, L"Sharp, as the PSP", !smooth_sel);
    choice(dc, B_HD, hd_sel ? L"HD pack: on" : L"HD pack: off", hd_sel);
    label(dc, 406, L"SCREEN");
    choice(dc, B_WIN, L"Window", !full_sel);
    choice(dc, B_FULL, L"Full screen", full_sel);
    label(dc, 490, L"LANGUAGE");
    for (int i = 0; i < 5; i++) choice(dc, B_L1 + i, lang[i], lang_sel == i + 1);
    ONE(MX, 574, L"Used at the next start. More settings (sound volume, vsync) are in native_settings.txt.", 13, 400, DIM);
}

static void page_updates(HDC dc)
{
    wchar_t s[300];
    text(dc, MX, 154, 700, 34, update_waiting ? L"UPDATE WAITING" : L"UP TO DATE", 24, 300, update_waiting ? RGB(255, 200, 110) : WHITE, DT_LEFT | DT_SINGLELINE, WIDE);
    ONE(MX, 196, update_waiting ? L"A newer version is in LethalAlliancePC_update. It is built at the next launch." : L"No newer version than your last build is waiting.", 15, 400, MID);
    _snwprintf(s, 299, L"Last build: %ls", built ? built_when : L"none"); s[299] = 0;
    ONE(MX, 224, s, 14, 400, DIM);
    label(dc, 276, L"SOMETHING WRONG WITH THE BUILD?");
    choice(dc, B_CLEAN, game_running() ? L"Running" : L"Build again from scratch", 0);
    ONE(MX, 356, L"Builds the whole game again from your ISO.", 14, 400, DIM);
    ONE(MX, 380, L"A newer LethalAlliancePC.exe puts its newer translator in by itself the next time you start it.", 14, 400, DIM);
}

static void page_controls(HDC dc)
{
    static const wchar_t *rows[][3] = {
        {L"Move", L"W A S D", L"Left stick"},
        {L"D-pad", L"Arrow keys", L"D-pad"},
        {L"\x2715  Cross", L"K  or  Space", L"A"},
        {L"\x25CB  Circle", L"L", L"B"},
        {L"\x25A1  Square", L"J", L"X"},
        {L"\x25B3  Triangle", L"I", L"Y"},
        {L"L button", L"Q", L"LB  or  LT"},
        {L"R button", L"E", L"RB  or  RT"},
        {L"Start", L"Enter  or  Esc", L"Start"},
        {L"Select", L"Backspace  or  Tab", L"Back"},
        {L"Full screen", L"F11  or  Alt+Enter", L"\x2013"},
    };
    const int cx[3] = {MX + 12, MX + 232, MX + 462}, cw[3] = {210, 220, 220};
    static const wchar_t *head[3] = {L"PSP", L"KEYBOARD", L"CONTROLLER"};
    for (int c = 0; c < 3; c++) text(dc, cx[c], 152, cw[c], 18, head[c], 12, 700, TEAL, DT_LEFT | DT_SINGLELINE, UI);
    for (int r = 0; r < (int)(sizeof rows / sizeof rows[0]); r++) {
        const int y = 176 + r * 32;
        if (!(r & 1)) panel(dc, MX, y - 3, 700, 32, 6, RGB(20, 30, 41), RGB(20, 30, 41));
        for (int c = 0; c < 3; c++)
            text(dc, cx[c], y, cw[c], 26, rows[r][c], 14, c ? 600 : 400, c ? WHITE : MID, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS, UI);
    }
    ONE(MX, 540, L"Xbox controllers work as they are. For a PlayStation controller, use DS4Windows or Steam Input.", 13, 400, DIM);
    ONE(MX, 562, L"Changing keys and modern aiming with the right stick and mouse come later.", 13, 400, DIM);
}

/* a controller button in the hint bar: round (A, B) or a small plate (LB RB, START) */
static int hint(HDC dc, void *g, int x, int y, const wchar_t *btn, COLORREF c, const wchar_t *what)
{
    int round = wcslen(btn) == 1, w = round ? 20 : 12 + 8 * (int)wcslen(btn);
    if (round) {
        void *br = NULL;
        if (g && !gp_brush(0xFF000000u | (GetRValue(c) << 16) | (GetGValue(c) << 8) | GetBValue(c), &br)) {
            gp_ellipse(g, br, S(x), S(y), S(20), S(20));
            gp_brush_free(br);
        }
    } else panel(dc, x, y + 1, w, 19, 5, c, c);
    text(dc, x, y, w, 20, btn, round ? 12 : 10, 700, WHITE, DT_CENTER | DT_VCENTER | DT_SINGLELINE, UI);
    text(dc, x + w + 8, y - 1, 120, 22, what, 15, 400, MID, DT_LEFT | DT_VCENTER | DT_SINGLELINE, UI);
    SIZE sz = {0};
    HFONT f = font(15, 400, UI), old = SelectObject(dc, f);
    GetTextExtentPoint32W(dc, what, (int)wcslen(what), &sz);
    SelectObject(dc, old); DeleteObject(f);
    return x + w + 8 + MulDiv(sz.cx, 96, dpi) + 22;
}

static void paint(HDC dc)
{
    static const wchar_t *nav[4] = {L"Play", L"Settings", L"Updates", L"Controls"};
    static const wchar_t *sub[4] = {NULL, L"Settings", L"Updates", L"Controls"};
    wchar_t s[1400];
    void *g = NULL;
    fill(dc, 0, 0, W0, H0, BG);
    SetBkMode(dc, TRANSPARENT);
    if (pic && !gp_from(dc, &g)) {
        gp_mode(g, 7);                                         /* 7: high quality */
        gp_smooth(g, 4);                                       /* 4: anti-aliased shapes */
        UINT iw = 0, ih = 0;
        gp_width(pic, &iw); gp_height(pic, &ih);
        if (pic_is_disc) {
            /* the background: the Death Star side of the disc's picture, large and dark */
            draw_pic(g, SIDE, 0, W0 - SIDE, H0, 0, 54, 196, 146);   /* (the Death Star only, not the logo or the droid) */
            shade(g, SIDE, 0, W0 - SIDE, H0, 0xA80A1018);
            shade(g, SIDE, 0, 520, H0, 0x700A1018);           /* darker behind the text */
            /* the side bar: the logo at the top, the heroine below the buttons */
            shade(g, 0, 0, SIDE, H0, 0xFF131B25);
            draw_pic(g, 18, 18, 204, 54, 194, 8, 286, 76);
            draw_pic(g, 0, 372, SIDE, H0 - 372 - 64, 300, 74, 180, 198);
        } else {
            /* your own picture: behind the page, and fitted into the side bar */
            int bw = W0 - SIDE, bh = (int)((long long)bw * ih / (iw ? iw : 1));
            if (bh < H0) { bh = H0; bw = (int)((long long)bh * iw / (ih ? ih : 1)); }
            draw_pic(g, SIDE, 0, bw, bh, 0, 0, (int)iw, (int)ih);
            shade(g, SIDE, 0, W0 - SIDE, H0, 0xB00A1018);
            shade(g, 0, 0, SIDE, H0, 0xFF131B25);
            int dh = (int)((long long)SIDE * ih / (iw ? iw : 1));
            if (dh > H0 - 372 - 64) dh = H0 - 372 - 64;
            draw_pic(g, 0, 372, SIDE, dh, 0, 0, (int)iw, (int)ih);
        }
    } else fill(dc, 0, 0, SIDE, H0, SIDEBG);
    if (!pic_is_disc) text(dc, 0, 24, SIDE, 40, L"LETHAL ALLIANCE", 22, 600, WHITE, DT_CENTER | DT_SINGLELINE, WIDE);
    text(dc, 0, 86, SIDE, 24, L"LETHAL ALLIANCE PC", 15, 600, TEAL, DT_CENTER | DT_SINGLELINE, UI);
    for (int i = 0; i < 4; i++) {
        int on = page == i;
        panel(dc, box[i].x, box[i].y, box[i].w, box[i].h, 6, on ? SEL : hover == i ? BTN_HI : BTN, on ? SEL_EDGE : BTN_EDGE);
        text(dc, box[i].x, box[i].y, box[i].w, box[i].h, nav[i], 17, on ? 400 : 300, on ? WHITE : MID, DT_CENTER | DT_VCENTER | DT_SINGLELINE, WIDE);
    }
    text(dc, 0, H0 - 56, SIDE, 18, L"UNOFFICIAL COMMUNITY PROJECT", 11, 400, DIM, DT_CENTER | DT_SINGLELINE, UI);
    text(dc, 0, H0 - 36, SIDE, 20, L"NATIVE PSP PORT", 12, 700, TEAL, DT_CENTER | DT_SINGLELINE, UI);

    /* the page */
    text(dc, MX, 40, W0 - MX - 120, 60, L"Star Wars Lethal Alliance", 42, 300, WHITE, DT_LEFT | DT_SINGLELINE, WIDE);
    if (page == 0) _snwprintf(s, 1399, L"Installed in %ls", dir);
    else _snwprintf(s, 1399, L"%ls", sub[page]);
    s[1399] = 0;
    ONE(MX, 106, s, 16, 400, page ? TEAL : MID);
    if (page == 0) page_play(dc);
    else if (page == 1) page_settings(dc);
    else if (page == 2) page_updates(dc);
    else page_controls(dc);

    /* the bottom bar: controller hints, status, version */
    int x = MX, y = H0 - 50;
    x = hint(dc, g, x, y, L"A", RGB(80, 170, 84), page == 0 ? L"Launch" : L"Select");
    x = hint(dc, g, x, y, L"B", RGB(214, 64, 60), L"Back");
    x = hint(dc, g, x, y, L"LB RB", RGB(64, 80, 96), L"Page");
    x = hint(dc, g, x, y, L"START", RGB(64, 80, 96), L"Launch");
    text(dc, 760, y - 1, 200, 22, update_waiting ? L"UPDATE WAITING" : L"UP TO DATE", 14, 300, update_waiting ? RGB(255, 200, 110) : MID, DT_LEFT | DT_VCENTER | DT_SINGLELINE, WIDE);
    _snwprintf(s, 1399, L"Installed version %ls", version[0] ? version : L"?"); s[1399] = 0;
    text(dc, W0 - 260, y - 1, 220, 22, s, 13, 400, DIM, DT_RIGHT | DT_VCENTER | DT_SINGLELINE, UI);

    /* minimise and close, top right */
    if (hover == B_MIN) fill(dc, box[B_MIN].x, box[B_MIN].y, box[B_MIN].w, box[B_MIN].h, RGB(40, 54, 68));
    if (hover == B_CLOSE) fill(dc, box[B_CLOSE].x, box[B_CLOSE].y, box[B_CLOSE].w, box[B_CLOSE].h, RGB(196, 43, 28));
    text(dc, box[B_MIN].x, box[B_MIN].y, box[B_MIN].w, box[B_MIN].h, L"\x2013", 14, 400, MID, DT_CENTER | DT_VCENTER | DT_SINGLELINE, UI);
    text(dc, box[B_CLOSE].x, box[B_CLOSE].y, box[B_CLOSE].w, box[B_CLOSE].h, L"\x2715", 14, 400, MID, DT_CENTER | DT_VCENTER | DT_SINGLELINE, UI);
    /* a thin frame */
    HBRUSH nb = (HBRUSH)GetStockObject(NULL_BRUSH);
    HPEN fp = CreatePen(PS_SOLID, 1, RGB(44, 62, 80));
    HGDIOBJ ob = SelectObject(dc, nb), op = SelectObject(dc, fp);
    Rectangle(dc, 0, 0, S(W0), S(H0));
    SelectObject(dc, ob); SelectObject(dc, op); DeleteObject(fp);
    if (g) gp_end(g);
}

/* ---- an Xbox controller: A/START launch, B back, LB/RB pages ---- */
typedef struct { DWORD packet; WORD buttons; BYTE lt, rt; SHORT lx, ly, rx, ry; } XState;
static DWORD (WINAPI *xget)(DWORD, XState *);

static void pad_poll(void)
{
    static WORD was;
    static int loaded;
    if (!loaded) {
        loaded = 1;
        HMODULE x = LoadLibraryW(L"xinput1_4.dll");
        if (!x) x = LoadLibraryW(L"xinput9_1_0.dll");
        if (x) *(void **)&xget = (void *)GetProcAddress(x, "XInputGetState");
    }
    if (!xget || GetForegroundWindow() != wnd) { was = 0xFFFF; return; }
    XState st;
    WORD now = 0;
    for (DWORD i = 0; i < 4; i++) if (!xget(i, &st)) { now = st.buttons; break; }
    WORD pressed = now & ~was;
    was = now;
    if (was == 0xFFFF) return;
    if (pressed & (0x1000 | 0x0010)) { if (page == 0) start(L"--play"); else { page = 0; reload(); } }   /* A, START */
    if (pressed & 0x2000) { page = 0; reload(); }                                                       /* B */
    if (pressed & 0x0100) { page = (page + 3) % 4; reload(); }                                          /* LB */
    if (pressed & 0x0200) { page = (page + 1) % 4; reload(); }                                          /* RB */
}

static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
    switch (m) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps), mem = CreateCompatibleDC(dc);
        HBITMAP bm = CreateCompatibleBitmap(dc, S(W0), S(H0)), old = SelectObject(mem, bm);
        paint(mem);
        BitBlt(dc, 0, 0, S(W0), S(H0), mem, 0, 0, SRCCOPY);
        SelectObject(mem, old);
        DeleteObject(bm);
        DeleteDC(mem);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_ERASEBKGND: return 1;
    case WM_NCHITTEST: {                        /* no title bar: drag the window by any empty spot */
        LRESULT r = DefWindowProcW(h, m, wp, lp);
        if (r == HTCLIENT) {
            POINT pt = {(short)LOWORD(lp), (short)HIWORD(lp)};
            ScreenToClient(h, &pt);
            if (hit(pt.x, pt.y) < 0) return HTCAPTION;
        }
        return r;
    }
    case WM_NCMOUSEMOVE:
        if (hover >= 0) { hover = -1; InvalidateRect(h, NULL, FALSE); }
        break;
    case WM_MOUSEMOVE: {
        int b = hit((short)LOWORD(lp), (short)HIWORD(lp));
        if (b != hover) { hover = b; InvalidateRect(h, NULL, FALSE); }
        return 0;
    }
    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT && hover >= 0) { SetCursor(LoadCursorW(NULL, (LPCWSTR)IDC_HAND)); return TRUE; }
        break;
    case WM_LBUTTONUP: {
        int b = hit((short)LOWORD(lp), (short)HIWORD(lp));
        if (b >= 0) click(b);
        return 0;
    }
    case WM_KEYDOWN:
        if (wp == VK_RETURN && page == 0) click(B_PLAY);
        if (wp >= '1' && wp <= '4') click(B_NAV0 + (int)(wp - '1'));
        if (wp == VK_ESCAPE) DestroyWindow(h);
        return 0;
    case WM_TIMER: {
        static int was;
        if (wp == 2) { pad_poll(); return 0; }
        int now = game_running();
        if (was && !now) reload();
        if (was != now) InvalidateRect(h, NULL, FALSE);
        was = now;
        return 0;
    }
    case WM_ACTIVATE:
        if (LOWORD(wp) != WA_INACTIVE && wnd) reload();
        break;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, wp, lp);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, PWSTR args, int show)
{
    (void)prev;
    DWORD n = GetModuleFileNameW(NULL, dir, 1024);
    if (!n || n >= 1024) return 1;
    wchar_t *slash = wcsrchr(dir, L'\\');
    if (slash) *slash = 0;

    HMODULE u = GetModuleHandleW(L"user32.dll");
    BOOL (WINAPI *aware)(void) = (BOOL (WINAPI *)(void))(void *)GetProcAddress(u, "SetProcessDPIAware");
    if (aware) aware();
    HDC screen = GetDC(NULL);
    dpi = GetDeviceCaps(screen, LOGPIXELSX);
    ReleaseDC(NULL, screen);

    load_cpu();
    load_settings();
    load_report();
    load_build();
    load_version();
    load_pictures();
    if (args && args[0] >= L'1' && args[0] <= L'4') page = args[0] - L'1';   /* open on a page */

    WNDCLASSW wc = {0};
    wc.lpfnWndProc = proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
    wc.lpszClassName = L"LethalAllianceMenu";
    RegisterClassW(&wc);
    DWORD style = WS_POPUP | WS_SYSMENU | WS_MINIMIZEBOX;
    RECT work;
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    int ww = S(W0), wh = S(H0);
    wnd = CreateWindowExW(WS_EX_APPWINDOW, wc.lpszClassName, TITLE, style, work.left + (work.right - work.left - ww) / 2,
                          work.top + (work.bottom - work.top - wh) / 2, ww, wh, NULL, NULL, inst, NULL);
    if (!wnd) return 1;
    HMODULE dwm = LoadLibraryW(L"dwmapi.dll");
    if (dwm) {
        HRESULT (WINAPI *attr)(HWND, DWORD, LPCVOID, DWORD) = (HRESULT (WINAPI *)(HWND, DWORD, LPCVOID, DWORD))(void *)GetProcAddress(dwm, "DwmSetWindowAttribute");
        BOOL dark = TRUE;
        if (attr) attr(wnd, 20, &dark, sizeof dark);
    }
    ShowWindow(wnd, show);
    SetTimer(wnd, 1, 500, NULL);
    SetTimer(wnd, 2, 50, NULL);                 /* the controller */
    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    return 0;
}
