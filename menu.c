/* menu.c - the start menu for Lethal Alliance PC.
   A plain Windows program: it edits the game's settings (native_settings.txt) and starts the
   launcher (LethalAlliancePC.exe). It lives in the same folder, next to your ISO.
   Build: zig cc -target x86_64-windows-gnu -O2 -municode -Wl,--subsystem,windows menu.c
          -lgdi32 -luser32 -lshell32 -ladvapi32 -o LethalAllianceMenu.exe */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W0 920
#define H0 560
#define SIDE 230                          /* the width of the menu at the left */
#define TITLE L"Lethal Alliance PC"

static wchar_t dir[1024];                 /* the folder this program is in */
static HWND wnd;
static int dpi = 96;
static HANDLE game;                       /* the started launcher, while it runs */
static int hover = -1;
static int page;                          /* 0 play, 1 settings, 2 updates, 3 controls */

static int scale_sel = 2, wide_sel, smooth_sel = 1, full_sel, lang_sel = 1;
static wchar_t last_when[64], last_why[200], cpu_name[128], built_when[64], iso_name[260];
static int has_avx2, built, update_waiting;

enum { B_NAV0, B_NAV1, B_NAV2, B_NAV3, B_PLAY, B_LOG, B_FOLDER, B_CLEAN,
       B_SC1, B_SC2, B_SC3, B_SC4, B_WS0, B_WS1, B_SM1, B_SM0, B_WIN, B_FULL,
       B_L1, B_L2, B_L3, B_L4, B_L5, B_N };
/* left, top, width, height at 96 dpi; and the page each one is on (-1: all) */
static const struct { int x, y, w, h, page; } box[B_N] = {
    {0, 140, SIDE, 48, -1}, {0, 188, SIDE, 48, -1}, {0, 236, SIDE, 48, -1}, {0, 284, SIDE, 48, -1},
    {266, 140, 618, 92, 0}, {266, 400, 150, 42, 0}, {428, 400, 150, 42, 0},
    {266, 300, 300, 46, 2},
    {266, 128, 142, 38, 1}, {418, 128, 142, 38, 1}, {570, 128, 142, 38, 1}, {722, 128, 142, 38, 1},
    {266, 212, 210, 38, 1}, {488, 212, 210, 38, 1},
    {266, 296, 210, 38, 1}, {488, 296, 210, 38, 1},
    {266, 380, 210, 38, 1}, {488, 380, 210, 38, 1},
    {266, 464, 112, 38, 1}, {386, 464, 112, 38, 1}, {506, 464, 112, 38, 1}, {626, 464, 112, 38, 1}, {746, 464, 112, 38, 1},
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

/* ---- your own picture in the side bar: menu_cover.png or menu_cover.jpg next to this program ---- */
static void *cover;                       /* a GDI+ picture, NULL: none */
static int (WINAPI *gp_load)(const wchar_t *, void **);
static int (WINAPI *gp_from)(HDC, void **);
static int (WINAPI *gp_mode)(void *, int);
static int (WINAPI *gp_draw)(void *, void *, int, int, int, int);
static int (WINAPI *gp_end)(void *);
static int (WINAPI *gp_width)(void *, UINT *);
static int (WINAPI *gp_height)(void *, UINT *);
static int (WINAPI *gp_free)(void *);

static void load_cover(void)
{
    static int started;
    HMODULE m = LoadLibraryW(L"gdiplus.dll");
    if (!m) return;
#define GP(var, name) *(void **)&var = (void *)GetProcAddress(m, name)
    if (!started) {
        int (WINAPI *startup)(ULONG_PTR *, const void *, void *);
        struct { UINT32 version; void *callback; BOOL no_thread, no_codecs; } in = {1, NULL, FALSE, FALSE};
        ULONG_PTR token;
        GP(startup, "GdiplusStartup");
        GP(gp_load, "GdipLoadImageFromFile"); GP(gp_from, "GdipCreateFromHDC"); GP(gp_mode, "GdipSetInterpolationMode");
        GP(gp_draw, "GdipDrawImageRectI"); GP(gp_end, "GdipDeleteGraphics"); GP(gp_width, "GdipGetImageWidth");
        GP(gp_height, "GdipGetImageHeight"); GP(gp_free, "GdipDisposeImage");
        if (!startup || !gp_load || !gp_from || !gp_mode || !gp_draw || !gp_end || !gp_width || !gp_height || !gp_free || startup(&token, &in, NULL)) return;
        started = 1;
    }
#undef GP
    if (cover) { gp_free(cover); cover = NULL; }
    const wchar_t *names[2] = {L"menu_cover.png", L"menu_cover.jpg"};
    FILETIME newest = {0, 0};
    const wchar_t *pick = NULL;
    static wchar_t path[1200];
    for (int i = 0; i < 2; i++) {                          /* both there: the one saved last */
        WIN32_FILE_ATTRIBUTE_DATA a;
        in_dir(path, 1200, names[i]);
        if (GetFileAttributesExW(path, GetFileExInfoStandard, &a) && (!pick || CompareFileTime(&a.ftLastWriteTime, &newest) > 0)) { pick = names[i]; newest = a.ftLastWriteTime; }
    }
    if (!pick) return;
    in_dir(path, 1200, pick);
    if (gp_load(path, &cover)) cover = NULL;
}

/* fitted into the box, shape kept */
static int draw_cover(HDC dc, int x, int y, int w, int h)
{
    UINT iw = 0, ih = 0;
    void *g = NULL;
    if (!cover || gp_width(cover, &iw) || gp_height(cover, &ih) || !iw || !ih || gp_from(dc, &g)) return 0;
    int dw = S(w), dh = MulDiv(dw, (int)ih, (int)iw);
    if (dh > S(h)) { dh = S(h); dw = MulDiv(dh, (int)iw, (int)ih); }
    gp_mode(g, 7);                                        /* 7: high quality */
    gp_draw(g, cover, S(x) + (S(w) - dw) / 2, S(y) + (S(h) - dh) / 2, dw, dh);
    gp_end(g);
    return 1;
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

static void reload(void) { load_settings(); load_report(); load_build(); load_cover(); InvalidateRect(wnd, NULL, FALSE); }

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
    case B_WIN: case B_FULL: full_sel = b == B_FULL; set_setting("fullscreen", full_sel); break;
    case B_L1: case B_L2: case B_L3: case B_L4: case B_L5: lang_sel = b - B_L1 + 1; set_setting("language", lang_sel); break;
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

static HFONT font(int px, int weight)
{
    return CreateFontW(-S(px), 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
}

static void text(HDC dc, int x, int y, int w, int h, const wchar_t *s, int px, int weight, COLORREF c, UINT flags)
{
    HFONT f = font(px, weight), old = SelectObject(dc, f);
    RECT r = {S(x), S(y), S(x + w), S(y + h)};
    SetTextColor(dc, c);
    DrawTextW(dc, s, -1, &r, flags | DT_NOPREFIX);
    SelectObject(dc, old);
    DeleteObject(f);
}

static void panel(HDC dc, int x, int y, int w, int h, COLORREF fill, COLORREF edge)
{
    HBRUSH b = CreateSolidBrush(fill);
    HPEN p = CreatePen(PS_SOLID, S(1) > 0 ? S(1) : 1, edge);
    HGDIOBJ ob = SelectObject(dc, b), op = SelectObject(dc, p);
    const int r = h > 60 ? 28 : h > 30 ? 18 : 12;
    RoundRect(dc, S(x), S(y), S(x + w), S(y + h), S(r), S(r));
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

static void line(HDC dc, int x0, int y0, int x1, int y1, int width, COLORREF c)
{
    LOGBRUSH lb = {BS_SOLID, c, 0};
    HPEN p = ExtCreatePen(PS_GEOMETRIC | PS_SOLID | PS_ENDCAP_ROUND, S(width), &lb, 0, NULL);
    HGDIOBJ op = SelectObject(dc, p);
    MoveToEx(dc, S(x0), S(y0), NULL);
    LineTo(dc, S(x1), S(y1));
    SelectObject(dc, op);
    DeleteObject(p);
}

/* a glowing blade: wide and dim first, narrow and bright last */
static void blade(HDC dc, int x0, int y0, int x1, int y1, int r, int g, int b)
{
    line(dc, x0, y0, x1, y1, 16, RGB(14 + r / 8, 14 + g / 8, 18 + b / 8));
    line(dc, x0, y0, x1, y1, 10, RGB(r / 2, g / 2, b / 2));
    line(dc, x0, y0, x1, y1, 6, RGB(r, g, b));
    line(dc, x0, y0, x1, y1, 2, RGB(255, 248, 232));
}

/* the gold bar from the game's title screen, with a hilt */
static void saber(HDC dc, int x, int y, int len)
{
    line(dc, x + 36, y, x + len, y, 11, RGB(58, 40, 14));
    line(dc, x + 36, y, x + len, y, 7, RGB(150, 104, 36));
    line(dc, x + 36, y, x + len, y, 4, RGB(236, 176, 72));
    line(dc, x + 36, y, x + len, y, 2, RGB(255, 242, 210));
    fill(dc, x, y - 5, 34, 10, RGB(150, 156, 170));
    fill(dc, x, y - 5, 34, 2, RGB(208, 214, 226));
    for (int i = 0; i < 4; i++) fill(dc, x + 6 + 5 * i, y - 3, 2, 8, RGB(36, 40, 50));
    fill(dc, x + 30, y - 7, 4, 14, RGB(190, 196, 210));
}

#define BG RGB(18, 15, 20)
#define SIDEBG RGB(12, 10, 14)
#define ACCENT RGB(236, 176, 72)          /* the title's gold */
#define DIM RGB(160, 148, 140)
#define MID RGB(222, 212, 200)
#define WHITE RGB(250, 244, 236)
#define ONE(x, y, s, px, weight, colour) text(dc, x, y, W0 - (x) - 30, (px) + 12, s, px, weight, colour, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS)

static void choice(HDC dc, int b, const wchar_t *label, int on)
{
    if (on) panel(dc, box[b].x - 2, box[b].y - 2, box[b].w + 4, box[b].h + 4, BG, RGB(150, 104, 36));   /* the glow */
    panel(dc, box[b].x, box[b].y, box[b].w, box[b].h, on ? RGB(88, 60, 20) : hover == b ? RGB(52, 42, 40) : RGB(32, 27, 30),
          on ? RGB(255, 214, 140) : RGB(116, 104, 100));
    text(dc, box[b].x, box[b].y, box[b].w, box[b].h, label, 15, on ? 600 : 400, on ? WHITE : RGB(214, 202, 190), DT_CENTER | DT_VCENTER | DT_SINGLELINE);
}

static void page_play(HDC dc)
{
    wchar_t s[1400];
    const int running = game_running();
    ONE(266, 92, built ? L"Ready to play" : L"Not built yet", 26, 600, WHITE);
    panel(dc, box[B_PLAY].x, box[B_PLAY].y, box[B_PLAY].w, box[B_PLAY].h,
          running ? RGB(36, 32, 34) : hover == B_PLAY ? RGB(104, 72, 26) : RGB(78, 54, 20), running ? RGB(96, 90, 88) : RGB(255, 214, 140));
    if (!running) saber(dc, 292, 222, hover == B_PLAY ? 566 : 540);
    text(dc, 266, 146, 618, 42, running ? L"RUNNING" : L"LAUNCH LETHAL ALLIANCE", 30, 700, WHITE, DT_CENTER | DT_SINGLELINE);
    text(dc, 266, 190, 618, 22, running ? L"close its windows to start again" : update_waiting || !built ? L"builds first, this can take a few minutes" : L"press Enter",
         14, 400, running ? RGB(170, 160, 156) : RGB(255, 236, 200), DT_CENTER | DT_SINGLELINE);
    _snwprintf(s, 1399, L"Game: %ls", iso_name[0] ? iso_name : L"no ISO in this folder yet"); s[1399] = 0;
    ONE(266, 252, s, 14, 400, iso_name[0] ? MID : RGB(255, 140, 110));
    _snwprintf(s, 1399, L"Installed in %ls", dir); s[1399] = 0;
    ONE(266, 276, s, 14, 400, DIM);
    _snwprintf(s, 1399, L"CPU: %ls   %ls", cpu_name, has_avx2 ? L"(AVX2: yes)" : L"(AVX2: no, the game needs it)"); s[1399] = 0;
    ONE(266, 300, s, 14, 400, DIM);
    if (last_when[0]) _snwprintf(s, 1399, L"Last run %ls: %ls", last_when, last_why);
    else _snwprintf(s, 1399, L"No run yet.");
    s[1399] = 0;
    ONE(266, 350, s, 14, 400, MID);
    choice(dc, B_LOG, L"Open log", 0);
    choice(dc, B_FOLDER, L"Open folder", 0);
}

static void page_settings(HDC dc)
{
    static const wchar_t *lang[5] = {L"English", L"Fran\x00E7" L"ais", L"Espa\x00F1ol", L"Deutsch", L"Italiano"};
    ONE(266, 78, L"Used at the next start", 14, 400, DIM);
    ONE(266, 104, L"Picture size  (the processor draws it: bigger is sharper, but slower)", 14, 400, MID);
    choice(dc, B_SC1, L"PSP  480\x00D7" L"272", scale_sel == 1);
    choice(dc, B_SC2, L"2\x00D7  960\x00D7" L"544", scale_sel == 2);
    choice(dc, B_SC3, L"3\x00D7  1440\x00D7" L"816", scale_sel == 3);
    choice(dc, B_SC4, L"4\x00D7  1920\x00D7" L"1088", scale_sel == 4);
    ONE(266, 188, L"Picture shape", 14, 400, MID);
    choice(dc, B_WS0, L"As the PSP", !wide_sel);
    choice(dc, B_WS1, L"Fill 16:9", wide_sel);
    ONE(266, 272, L"Textures", 14, 400, MID);
    choice(dc, B_SM1, L"Smooth", smooth_sel);
    choice(dc, B_SM0, L"Sharp, as the PSP", !smooth_sel);
    ONE(266, 356, L"Screen", 14, 400, MID);
    choice(dc, B_WIN, L"Window", !full_sel);
    choice(dc, B_FULL, L"Full screen", full_sel);
    ONE(266, 440, L"Language", 14, 400, MID);
    for (int i = 0; i < 5; i++) choice(dc, B_L1 + i, lang[i], lang_sel == i + 1);
    ONE(266, 518, L"More settings (sound volume, vsync) are in native_settings.txt.", 13, 400, DIM);
}

static void page_updates(HDC dc)
{
    wchar_t s[300];
    ONE(266, 92, update_waiting ? L"Update waiting" : L"Up to date", 26, 600, update_waiting ? RGB(255, 200, 90) : WHITE);
    ONE(266, 140, update_waiting ? L"A newer version is in LethalAlliancePC_update. It is built at the next launch." : L"No newer version than your last build is waiting.", 15, 400, MID);
    _snwprintf(s, 299, L"Last build: %ls", built ? built_when : L"none"); s[299] = 0;
    ONE(266, 172, s, 14, 400, DIM);
    ONE(266, 262, L"Something wrong with the build? Build the whole game again from your ISO:", 14, 400, MID);
    choice(dc, B_CLEAN, game_running() ? L"Running" : L"Build again from scratch", 0);
    ONE(266, 372, L"A newer LethalAlliancePC.exe puts its newer translator in by itself the next time you start it.", 13, 400, DIM);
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
    const int cx[3] = {270, 470, 680}, cw[3] = {190, 200, 200};
    static const wchar_t *head[3] = {L"PSP", L"KEYBOARD", L"CONTROLLER"};
    for (int c = 0; c < 3; c++) text(dc, cx[c], 84, cw[c], 18, head[c], 11, 700, ACCENT, DT_LEFT | DT_SINGLELINE);
    for (int r = 0; r < (int)(sizeof rows / sizeof rows[0]); r++) {
        const int y = 108 + r * 32;
        if (r & 1) fill(dc, 260, y - 3, 630, 32, RGB(30, 25, 28));
        for (int c = 0; c < 3; c++)
            text(dc, cx[c], y, cw[c], 26, rows[r][c], 14, c ? 600 : 400, c ? WHITE : MID, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    }
    ONE(266, 470, L"Xbox controllers work as they are. For a PlayStation controller, use DS4Windows or Steam Input.", 13, 400, DIM);
    ONE(266, 492, L"Changing keys and modern aiming with the right stick and mouse come later.", 13, 400, DIM);
}

static void paint(HDC dc)
{
    static const wchar_t *nav[4] = {L"01    Play", L"02    Settings", L"03    Updates", L"04    Controls"};
    fill(dc, 0, 0, W0, H0, BG);
    fill(dc, 0, 0, SIDE, H0, SIDEBG);
    SetBkMode(dc, TRANSPARENT);
    text(dc, 24, 26, 200, 34, L"LETHAL", 25, 700, ACCENT, DT_LEFT | DT_SINGLELINE);
    text(dc, 24, 56, 200, 34, L"ALLIANCE PC", 25, 700, ACCENT, DT_LEFT | DT_SINGLELINE);
    text(dc, 25, 92, 200, 22, L"native port", 14, 400, DIM, DT_LEFT | DT_SINGLELINE);
    for (int i = 0; i < 4; i++) {
        if (page == i || hover == i) fill(dc, 0, box[i].y, SIDE, box[i].h, page == i ? RGB(44, 34, 30) : RGB(26, 21, 24));
        if (page == i) {
            line(dc, 4, box[i].y + 8, 4, box[i].y + box[i].h - 8, 8, RGB(150, 104, 36));
            line(dc, 4, box[i].y + 8, 4, box[i].y + box[i].h - 8, 5, RGB(236, 176, 72));
            line(dc, 4, box[i].y + 8, 4, box[i].y + box[i].h - 8, 2, RGB(255, 242, 210));
        }
        text(dc, 26, box[i].y, 196, box[i].h, nav[i], 17, page == i ? 700 : 400, page == i ? WHITE : MID, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    }
    if (!draw_cover(dc, 20, 340, SIDE - 40, 208)) {
        blade(dc, 34, 520, 150, 420, 236, 176, 72);
        blade(dc, 190, 522, 82, 418, 230, 60, 50);
    }
    static const wchar_t *head[4] = {L"PLAY", L"SETTINGS", L"UPDATES", L"CONTROLS"};
    ONE(266, 34, head[page], 14, 700, DIM);
    saber(dc, 266, 62, 618);
    if (page == 0) page_play(dc);
    else if (page == 1) page_settings(dc);
    else if (page == 2) page_updates(dc);
    else page_controls(dc);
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
    load_cover();
    if (args && args[0] >= L'1' && args[0] <= L'4') page = args[0] - L'1';   /* open on a page */

    WNDCLASSW wc = {0};
    wc.lpfnWndProc = proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
    wc.lpszClassName = L"LethalAllianceMenu";
    RegisterClassW(&wc);
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    RECT r = {0, 0, S(W0), S(H0)};
    AdjustWindowRect(&r, style, FALSE);
    wnd = CreateWindowExW(0, wc.lpszClassName, TITLE, style, CW_USEDEFAULT, CW_USEDEFAULT,
                          r.right - r.left, r.bottom - r.top, NULL, NULL, inst, NULL);
    if (!wnd) return 1;
    HMODULE dwm = LoadLibraryW(L"dwmapi.dll");
    if (dwm) {
        HRESULT (WINAPI *attr)(HWND, DWORD, LPCVOID, DWORD) = (HRESULT (WINAPI *)(HWND, DWORD, LPCVOID, DWORD))(void *)GetProcAddress(dwm, "DwmSetWindowAttribute");
        BOOL dark = TRUE;
        if (attr) attr(wnd, 20, &dark, sizeof dark);
    }
    ShowWindow(wnd, show);
    SetTimer(wnd, 1, 500, NULL);
    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    return 0;
}
