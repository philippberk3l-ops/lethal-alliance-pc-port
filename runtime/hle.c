/* hle.c - binds the game's imports to the runtime and implements the
   smaller system libraries: display, controls, clock, power, save data,
   modules, audio channels, and stand-ins for video and networking. */
#include "kernel.h"
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define A(n) (c->r[4 + (n)])
typedef u32 (*HleFn)(CPU *c);

u32 g_module_uid;
char g_set_args[256];
Settings g_set = { 2, 0, 1, 0, 1, 80, 0, 1 };
static int g_language = 1, g_confirm_cross = 1;

/* The options the disc's loader starts the game with: the start map, read from the disc
   (-umd) through its file list (-ufl), and the language from native_settings.txt. */
const char *default_game_args(void)
{
    static char buf[96];
    static const char *lang[] = {"en", "en", "fr", "sp", "ge", "it"};
    snprintf(buf, sizeof buf, "LvS00A1_Menu.unr  -umd  -lang %s  -ufl ",
             g_language >= 1 && g_language <= 5 ? lang[g_language] : "en");
    return buf;
}

/* ------------------------------------------------------------------ the disc loader's block

   On the PSP a small loader (BOOT.BIN) starts the game. The game keeps a block in its own
   memory (pointer at 08C16CB4) that the loader carries across restarts: a marker, the
   next start options (the level to load, language) and "travel data" (the player's state
   between levels). To start a level the game fills in the block and starts itself again.
   Here the block is set up at the first start as the loader leaves it, saved to a file
   when the game restarts itself (LoadExec), and put back when the new process starts. */

#define LDR_PTR    0x08C16CB4u
#define LDR_MAGIC  0x19771225u
#define LDR_SIZE   0x2754u

static void travel_path(char *out, size_t n) { snprintf(out, n, "%s\\LethalAlliancePC_build\\travel.bin", g_exe_dir); }

/* called after the game is loaded, before it starts; returns 1 when a saved block was
   put back (the game restarted itself for a new level) */
int loader_prepare(void)
{
    u32 lp = LW(LDR_PTR);
    if (lp < 0x08800000u || lp > 0x09F00000u) return 0;
    char tp[MAX_PATH];
    travel_path(tp, sizeof tp);
    FILE *f = fopen(tp, "rb");
    if (f) {
        size_t got = fread(PTR(lp), 1, LDR_SIZE, f);
        fclose(f);
        DeleteFileA(tp);
        if (got == LDR_SIZE && LW(lp) == LDR_MAGIC) {
            rt_log("loader block restored: starting \"%s\"", (char *)PTR(lp + 0xC));
            return 1;
        }
    }
    /* first start: what the game's own set-up (088084DC with 1) writes */
    memset(PTR(lp), 0, LDR_SIZE);
    SW(lp, LDR_MAGIC);
    SW(lp + 4, LDR_SIZE);
    static const u32 langcode[] = {0, 0, 1, 4, 2, 3};      /* en en fr sp ge it -> game codes */
    SW(lp + 0x2210, g_language >= 1 && g_language <= 5 ? langcode[g_language] : 0);
    SW(lp + 0x26B0, LW(0x08BA41F8));
    SB(lp + 0x26B4, *(u8 *)PTR(0x08BA421D));
    SB(lp + 0x26B5, *(u8 *)PTR(0x08BA421C));
    const char *opts = default_game_args();
    snprintf((char *)PTR(lp + 0xC), 0x200, "%s", opts);
    SW(lp + 8, (u32)strlen(opts));
    /* the travel defaults the game sets when no loader is present */
    SW(lp + 0x2224, 100); SW(lp + 0x2228, 100); SW(lp + 0x222C, 100); SW(lp + 0x2230, 100);
    SW(lp + 0x2234, 50); SW(lp + 0x2220, 1); SW(lp + 0x221C, 12);
    return 0;
}

/* LoadExec of the game itself: keep the block for the new process and return its options */
static const char *loader_save(void)
{
    u32 lp = LW(LDR_PTR);
    if (lp < 0x08800000u || lp > 0x09F00000u || LW(lp) != LDR_MAGIC) return NULL;
    char tp[MAX_PATH];
    travel_path(tp, sizeof tp);
    { char d[MAX_PATH]; snprintf(d, sizeof d, "%s\\LethalAlliancePC_build", g_exe_dir); CreateDirectoryA(d, NULL); }
    FILE *f = fopen(tp, "wb");
    if (!f) return NULL;
    fwrite(PTR(lp), 1, LDR_SIZE, f);
    fclose(f);
    return (const char *)PTR(lp + 0xC);
}

/* ------------------------------------------------------------------ settings */

void settings_load(void)
{
    char p[MAX_PATH], line[512];
    snprintf(p, sizeof p, "%s\\native_settings.txt", g_exe_dir);
    FILE *f = fopen(p, "r");
    if (!f) {
        f = fopen(p, "w");
        if (f) {
            fputs("# Lethal Alliance PC settings. Change a value, save, start the game again.\n"
                  "# scale: inner picture size, 1 = PSP (480x272), 2 = 960x544, 3 = 1440x816, 4 = 1920x1088\n"
                  "scale=2\n"
                  "# widescreen: 1 = fill a 16:9 screen\nwidescreen=0\n"
                  "# smooth: 1 = smooth (filtered) textures\nsmooth=1\n"
                  "fullscreen=0\nvsync=1\nvolume=80\n"
                  "# language: 1 English, 2 French, 3 Spanish, 4 German, 5 Italian\nlanguage=1\n"
                  "# confirm_cross: 1 = Cross confirms, Circle cancels\nconfirm_cross=1\n"
                  "# args: start-up options for the game, such as -lang en\nargs=\n"
                  "log_hle=0\n", f);
            fclose(f);
        }
        return;
    }
    while (fgets(line, sizeof line, f)) {
        char *eq = strchr(line, '=');
        if (line[0] == '#' || !eq) continue;
        *eq = 0;
        char *v = eq + 1;
        v[strcspn(v, "\r\n")] = 0;
        int n = atoi(v);
        if (!strcmp(line, "scale")) g_set.scale = n < 1 ? 1 : n > 4 ? 4 : n;
        else if (!strcmp(line, "widescreen")) g_set.widescreen = n;
        else if (!strcmp(line, "smooth")) g_set.smooth = n;
        else if (!strcmp(line, "fullscreen")) g_set.fullscreen = n;
        else if (!strcmp(line, "vsync")) g_set.vsync = n;
        else if (!strcmp(line, "volume")) g_set.volume = n;
        else if (!strcmp(line, "language")) g_language = n;
        else if (!strcmp(line, "confirm_cross")) g_confirm_cross = n;
        else if (!strcmp(line, "args")) snprintf(g_set_args, sizeof g_set_args, "%s", v);
        else if (!strcmp(line, "log_hle")) g_set.log_hle = n;
    }
    fclose(f);
}

/* ------------------------------------------------------------------ display */

static u32 g_fb_addr = 0x04000000u, g_fb_stride = 512, g_fb_fmt = 3;

u32 disp_SetMode(CPU *c) { return 0; }
u32 disp_SetFrameBuf(CPU *c)
{
    g_perf_flips++;
    { extern int ge_dumping(void); if (ge_dumping()) rt_log("flip -> %08X stride %d format %d sync %d", A(0), A(1), A(2), A(3)); }
    if (A(0)) { g_fb_addr = A(0); g_fb_stride = A(1); g_fb_fmt = A(2); }
    return 0;
}
u32 disp_GetFrameBuf(CPU *c)
{
    if (A(0)) SW(A(0), g_fb_addr);
    if (A(1)) SW(A(1), g_fb_stride);
    if (A(2)) SW(A(2), g_fb_fmt);
    return 0;
}
u32 disp_WaitVblankStart(CPU *c) { vblank_wait(0); return 0; }
u32 disp_WaitVblankStartCB(CPU *c) { vblank_wait(1); return 0; }
u32 disp_One(CPU *c) { return 1; }

void display_vblank(void)
{
    ge_run_pending();
    u64 t = now_us();
    video_present(g_fb_addr, (int)g_fb_stride, (int)g_fb_fmt);
    g_perf_present += now_us() - t;
}

/* ------------------------------------------------------------------ controls */

static u32 g_ctrl_mode;

u32 ctrl_SetSamplingMode(CPU *c) { u32 old = g_ctrl_mode; g_ctrl_mode = A(0); return old; }

u32 ctrl_ReadBufferPositive(CPU *c)
{
    vblank_wait(0);                 /* the PSP samples the pad once per frame */
    int n = (int)A(1);
    if (n < 1) n = 1;
    for (int i = 0; i < n; i++) {
        u32 p = A(0) + 16 * i, buttons;
        u8 lx, ly, rx, ry;
        input_read(&buttons, &lx, &ly, &rx, &ry);
        if (getenv("NATIVE_LOG_INPUT")) {                       /* test runs: every change the game sees */
            static u32 last = 0xFFFFFFFF;
            u32 now = buttons | (u32)lx << 16 | (u32)ly << 24;
            if (now != last) { rt_log("pad: buttons %04X stick %d,%d (mode %u, %d samples)", buttons, lx, ly, g_ctrl_mode, n); last = now; }
        }
        SW(p, (u32)now_us());
        SW(p + 4, buttons);
        SB(p + 8, g_ctrl_mode ? lx : 128);
        SB(p + 9, g_ctrl_mode ? ly : 128);
        for (int k = 10; k < 16; k++) SB(p + k, 0);
    }
    return (u32)n;
}

/* ------------------------------------------------------------------ clock */

#define RTC_UNIX_OFFSET 62135596800000000ull   /* microseconds from year 1 to 1970 */

static u64 unix_us(void)
{
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    u64 t = ((u64)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    return t / 10 - 11644473600000000ull;
}

u32 rtc_GetCurrentTick(CPU *c)
{
    u64 t = unix_us() + RTC_UNIX_OFFSET;
    SW(A(0), (u32)t); SW(A(0) + 4, (u32)(t >> 32));
    return 0;
}

u32 rtc_GetCurrentClockLocalTime(CPU *c)
{
    SYSTEMTIME st;
    GetLocalTime(&st);
    u32 p = A(0);
    SH(p, st.wYear); SH(p + 2, st.wMonth); SH(p + 4, st.wDay);
    SH(p + 6, st.wHour); SH(p + 8, st.wMinute); SH(p + 10, st.wSecond);
    SW(p + 12, st.wMilliseconds * 1000u);
    return 0;
}

u32 rtc_GetDayOfWeek(CPU *c)
{
    int y = (int)A(0), m = (int)A(1), d = (int)A(2);
    static const int t[] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
    if (m < 3) y--;
    return (u32)((y + y / 4 - y / 100 + y / 400 + t[(m - 1) % 12] + d) % 7);
}

u32 utils_LibcTime(CPU *c) { u32 t = (u32)(unix_us() / 1000000); if (A(0)) SW(A(0), t); return t; }
u32 utils_LibcClock(CPU *c) { return (u32)now_us(); }
u32 utils_Gettimeofday(CPU *c)
{
    u64 t = unix_us();
    if (A(0)) { SW(A(0), (u32)(t / 1000000)); SW(A(0) + 4, (u32)(t % 1000000)); }
    return 0;
}

/* ------------------------------------------------------------------ small kernel bits */

u32 hle_Zero(CPU *c) { return 0; }
u32 hle_One(CPU *c) { return 1; }
u32 k_Stdin(CPU *c) { return 0; }
u32 k_Stdout(CPU *c) { return 1; }
u32 k_Stderr(CPU *c) { return 2; }
u32 k_CpuSuspendIntr(CPU *c) { u32 old = c->ic; c->ic = 0; return old ? old : 1; }
u32 k_CpuResumeIntr(CPU *c) { c->ic = A(0); return 0; }
u32 k_Printf(CPU *c) { rt_log("game printf: %s", (const char *)PTR(A(0))); return 0; }
u32 power_CpuFreq(CPU *c) { return 333; }

u32 k_VolatileMemLock(CPU *c)
{
    if (getenv("NATIVE_LOG_TRAVEL")) {
        u32 lp = LW(0x08c16cb4);
        rt_log("travel: loader %08X magic %08X len %u cmd \"%.200s\" | args \"%.200s\" | flag4258 %u",
               lp, LW(lp), LW(lp + 8), (char *)PTR(lp + 0xC), (char *)PTR(0x08c14120), LW(0x08ba4258));
    }
    if (A(1)) SW(A(1), 0x08400000u);
    if (A(2)) SW(A(2), 0x00400000u);
    return 0;
}

u32 dmac_Memcpy(CPU *c) { memmove(PTR(A(0)), PTR(A(1)), A(2)); return 0; }

/* Modules: the PSP's own libraries are part of the runtime, so loading one only
   hands back an ID. */
u32 mod_LoadModule(CPU *c)
{
    const char *p = (const char *)PTR(A(0));
    rt_log("load module %s (built in)", p);
    return kobj_new(K_MODULE, NULL, p);
}
u32 mod_GetModuleId(CPU *c) { return g_module_uid; }

u32 mod_QueryModuleInfo(CPU *c)
{
    if (A(1)) { memset(PTR(A(1) + 4), 0, 0x3C); }
    return 0;
}

/* LoadExec restarts the program: the game uses it to start itself again with new
   options (language, memory). The program starts again with those options. */
u32 exec_LoadExec(CPU *c)
{
    const char *path = (const char *)PTR(A(0));
    char opts[512] = "";
    if (A(1)) {
        u32 argsz = LW(A(1) + 4), argp = LW(A(1) + 8);
        if (argp && argsz) {
            /* the options are NUL-separated strings; join them with spaces */
            u32 n = argsz < sizeof opts - 1 ? argsz : sizeof opts - 1;
            memcpy(opts, PTR(argp), n);
            for (u32 i = 0; i + 1 < n; i++) if (!opts[i]) opts[i] = ' ';
            opts[n] = 0;
        }
    }
    { const char *lo = loader_save(); if (lo) snprintf(opts, sizeof opts, "%s", lo); }
    rt_log("LoadExec %s with options \"%s\"", path, opts);
    if (strstr(path, "_M.PRX") || strstr(path, "_m.prx"))
        rt_log("note: the _M program is not translated; starting the main program instead");
    char exe[MAX_PATH], cmd[2048];
    GetModuleFileNameA(NULL, exe, sizeof exe);
    int cn = snprintf(cmd, sizeof cmd, "\"%s\" --args \"%s\"", exe, opts);
    /* keep the other command-line switches (test runs: --mute, --seconds) */
    for (int i = 1; i < __argc && cn < (int)sizeof cmd - 64; i++) {
        if (!strcmp(__argv[i], "--args") || !strcmp(__argv[i], "--press")) { i++; continue; }
        cn += snprintf(cmd + cn, sizeof cmd - cn, " \"%s\"", __argv[i]);
    }
    STARTUPINFOA si = { sizeof si };
    PROCESS_INFORMATION pi;
    if (CreateProcessA(exe, cmd, NULL, NULL, FALSE, 0, NULL, g_exe_dir, &si, &pi)) {
        CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    }
    rt_shutdown();
    ExitProcess(0);
    return 0;
}

u32 exec_ExitGame(CPU *c) { rt_log("the game asked to exit"); rt_shutdown(); ExitProcess(0); return 0; }

/* ------------------------------------------------------------------ system settings and save data */

u32 util_GetSystemParamInt(CPU *c)
{
    u32 v = 0;
    switch (A(0)) {
    case 8: v = (u32)g_language; break;                 /* language */
    case 9: v = g_confirm_cross ? 1 : 0; break;         /* which button confirms */
    case 4: v = 0; break;                               /* date format */
    case 5: v = 0; break;                               /* 24-hour clock */
    case 2: v = 1; break;                               /* ad hoc channel */
    default: v = 0;
    }
    SW(A(1), v);
    return 0;
}

static int g_sd_status, g_gs_status;

static void sd_folder(char *out, size_t n, u32 prm, const char *save)
{
    char game[16] = {0};
    memcpy(game, PTR(prm + 0x3C), 13);
    snprintf(out, n, "%s\\LethalAlliancePC_saves\\PSP\\SAVEDATA\\%s%s", g_exe_dir, game, save);
}

static u32 sd_do(u32 prm)
{
    int mode = (int)LW(prm + 0x30);
    char save[24] = {0}, file[16] = {0}, dir[MAX_PATH], path[MAX_PATH];
    memcpy(save, PTR(prm + 0x4C), 20);
    memcpy(file, PTR(prm + 0x64), 13);
    u32 buf = LW(prm + 0x74), bufsize = LW(prm + 0x78), size = LW(prm + 0x7C);
    /* list modes: use the first name in the list that exists (load) or the first name (save) */
    if ((mode == 4 || mode == 5 || mode == 0 || mode == 1) && (!save[0] || save[0] == '<') && LW(prm + 0x60)) {
        u32 list = LW(prm + 0x60);
        char first[24] = {0};
        for (int i = 0; i < 64; i++) {
            char nm[24] = {0};
            memcpy(nm, PTR(list + 20 * i), 20);
            if (!nm[0]) break;
            if (!first[0]) strcpy(first, nm);
            sd_folder(dir, sizeof dir, prm, nm);
            if (mode == 4 || mode == 0) {
                if (GetFileAttributesA(dir) != INVALID_FILE_ATTRIBUTES) { strcpy(save, nm); break; }
            }
        }
        if (!save[0] || save[0] == '<') strcpy(save, first);
        memcpy(PTR(prm + 0x4C), save, 20);
    }
    sd_folder(dir, sizeof dir, prm, save);
    snprintf(path, sizeof path, "%s\\%s", dir, file);
    rt_log("save data: mode %d, %s", mode, path);
    if (LW(prm + 0x60)) { char nm[24] = {0}; memcpy(nm, PTR(LW(prm + 0x60)), 20); rt_log("  list starts with \"%s\", saveName \"%s\"", nm, (char *)PTR(prm + 0x4C)); }
    switch (mode) {
    case 0: case 2: case 4: {                              /* load */
        FILE *f = fopen(path, "rb");
        if (!f) return 0x80110307u;                         /* no data */
        size_t got = fread(PTR(buf), 1, bufsize, f);
        fclose(f);
        SW(prm + 0x7C, (u32)got);
        return 0;
    }
    case 1: case 3: case 5: {                              /* save */
        CreateDirectoryA(dir, NULL);
        char tmp[MAX_PATH];
        snprintf(tmp, sizeof tmp, "%s\\..", dir);
        FILE *f = fopen(path, "wb");
        if (!f) {
            /* make the parent folders and try again */
            char p2[MAX_PATH];
            snprintf(p2, sizeof p2, "%s\\LethalAlliancePC_saves", g_exe_dir); CreateDirectoryA(p2, NULL);
            snprintf(p2, sizeof p2, "%s\\LethalAlliancePC_saves\\PSP", g_exe_dir); CreateDirectoryA(p2, NULL);
            snprintf(p2, sizeof p2, "%s\\LethalAlliancePC_saves\\PSP\\SAVEDATA", g_exe_dir); CreateDirectoryA(p2, NULL);
            CreateDirectoryA(dir, NULL);
            f = fopen(path, "wb");
        }
        if (!f) return 0x8011038Cu;
        fwrite(PTR(buf), 1, size, f);
        fclose(f);
        return 0;
    }
    case 6: case 7:                                        /* delete */
        DeleteFileA(path);
        RemoveDirectoryA(dir);
        return 0;
    case 8: {                                              /* sizes: free space, and the size of one save */
        u32 msf = LW(prm + 0x5D0), msd = LW(prm + 0x5D4), ud = LW(prm + 0x5D8);
        u32 ret = 0;
        if (msf) { SW(msf, 0x8000); SW(msf + 4, 0x10000); SW(msf + 8, 0x200000); strcpy((char *)PTR(msf + 12), "2 GB"); }
        if (msd) {
            /* the save asked about is named in msData itself (game name + save name), not in the
               main parameters: look in that folder and add up its files */
            char g[16] = {0}, sn[24] = {0}, d[MAX_PATH], pat[MAX_PATH];
            memcpy(g, PTR(msd), 13); memcpy(sn, PTR(msd + 16), 20);
            if (!strcmp(sn, "<>")) sn[0] = 0;
            snprintf(d, sizeof d, "%s\\LethalAlliancePC_saves\\PSP\\SAVEDATA\\%s%s", g_exe_dir, g, sn);
            snprintf(pat, sizeof pat, "%s\\*", d);
            u64 total = 0; int found = 0;
            WIN32_FIND_DATAA fd; HANDLE h = FindFirstFileA(pat, &fd);
            if (h != INVALID_HANDLE_VALUE) {
                do if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) { found = 1; total += ((u64)fd.nFileSizeHigh << 32 | fd.nFileSizeLow); }
                while (FindNextFileA(h, &fd));
                FindClose(h);
            }
            u32 clusters = found ? (u32)((total + 0x7FFF) / 0x8000) + 1 : 0, kb = clusters * 32;
            SW(msd + 0x24, clusters); SW(msd + 0x28, kb);
            snprintf((char *)PTR(msd + 0x2C), 8, "%u KB", kb);
            SW(msd + 0x34, kb); snprintf((char *)PTR(msd + 0x38), 8, "%u KB", kb);
            rt_log("save data sizes: %s%s %s", g, sn, found ? "exists" : "does not exist");
            { char hx[200]; int o = 0; for (int i = 0; i < 0x24; i++) o += snprintf(hx + o, sizeof hx - o, "%02X", *(u8 *)PTR(msd + i)); rt_log("  msData %s", hx); }
            if (!found) ret = 0x801103C8u;                  /* no data */
        }
        if (ud) { SW(ud, 64); SW(ud + 4, 2048); strcpy((char *)PTR(ud + 8), "2 MB"); SW(ud + 16, 2048); strcpy((char *)PTR(ud + 20), "2 MB"); }
        return ret;
    }
    }
    rt_log("save data mode %d is not handled", mode);
    return 0;
}

u32 util_SavedataInitStart(CPU *c)
{
    u32 r = sd_do(A(0));
    SW(A(0) + 0x1C, r);
    g_sd_status = 1;
    return 0;
}
u32 util_SavedataGetStatus(CPU *c)
{
    int s = g_sd_status;
    if (g_sd_status == 1 || g_sd_status == 2) g_sd_status++;
    else if (g_sd_status == 4) g_sd_status = 0;
    return (u32)s;
}
u32 util_SavedataShutdownStart(CPU *c) { g_sd_status = 4; return 0; }

/* Game Sharing (download play) is not available. */
u32 util_GameSharingInitStart(CPU *c) { SW(A(0) + 0x1C, 0x80110001u); g_gs_status = 3; return 0; }
u32 util_GameSharingGetStatus(CPU *c) { int s = g_gs_status; if (s == 4) g_gs_status = 0; return (u32)s; }
u32 util_GameSharingShutdownStart(CPU *c) { g_gs_status = 4; return 0; }

/* ------------------------------------------------------------------ audio channels */

typedef struct { int reserved, samples, mono, lvol, rvol; } AudioCh;
static AudioCh g_ach[9];

u32 audio_ChReserve(CPU *c)
{
    int ch = (int)A(0);
    if (ch < 0) { for (ch = 0; ch < 8 && g_ach[ch].reserved; ch++); }
    if (ch >= 8 || g_ach[ch].reserved) return 0x80260002u;
    g_ach[ch].reserved = 1;
    g_ach[ch].samples = (int)A(1);
    g_ach[ch].mono = A(2) == 0x10;
    return (u32)ch;
}

u32 audio_ChRelease(CPU *c) { if (A(0) < 8) g_ach[A(0)].reserved = 0; return 0; }
u32 audio_SetChannelDataLen(CPU *c) { if (A(0) < 8) g_ach[A(0)].samples = (int)A(1); return 0; }
u32 audio_ChangeChannelConfig(CPU *c) { if (A(0) < 8) g_ach[A(0)].mono = A(1) == 0x10; return 0; }
u32 audio_ChangeChannelVolume(CPU *c) { if (A(0) < 8) { g_ach[A(0)].lvol = (int)A(1); g_ach[A(0)].rvol = (int)A(2); } return 0; }
u32 audio_GetChannelRestLength(CPU *c) { return A(0) < 9 ? (u32)audio_queued((int)A(0)) : 0; }

static void audio_out(int ch, int lvol, int rvol, u32 buf, int block)
{
    AudioCh *a = &g_ach[ch];
    int n = a->samples;
    if (n <= 0 || !buf) return;
    /* Like the PSP, a channel holds one buffer while another plays: wait for room. */
    /* Let the game run up to 4 blocks ahead, so a slow frame does not leave the device empty. */
    while (block && audio_queued(ch) >= 4 * n) thread_wait(W_DELAY, 0, 1000, 0);
    static s16 tmp[2 * 4096];
    if (n > 4096) n = 4096;
    if (a->mono) {
        s16 *src = (s16 *)PTR(buf);
        for (int i = 0; i < n; i++) tmp[2 * i] = tmp[2 * i + 1] = src[i];
        audio_submit(ch, tmp, n, lvol, rvol);
    } else audio_submit(ch, (s16 *)PTR(buf), n, lvol, rvol);
}

u32 audio_OutputPannedBlocking(CPU *c) { if (A(0) >= 8) return 0x80260003u; audio_out((int)A(0), (int)A(1), (int)A(2), A(3), 1); return (u32)g_ach[A(0)].samples; }
u32 audio_OutputBlocking(CPU *c) { if (A(0) >= 8) return 0x80260003u; audio_out((int)A(0), (int)A(1), (int)A(1), A(2), 1); return (u32)g_ach[A(0)].samples; }
u32 audio_OutputPanned(CPU *c)
{
    if (A(0) >= 8) return 0x80260003u;
    if (audio_queued((int)A(0)) >= g_ach[A(0)].samples) return 0x80260009u;   /* busy */
    audio_out((int)A(0), (int)A(1), (int)A(2), A(3), 0);
    return (u32)g_ach[A(0)].samples;
}
u32 audio_Output2Reserve(CPU *c) { g_ach[8].reserved = 1; g_ach[8].samples = (int)A(0); return 0; }
u32 audio_Output2Release(CPU *c) { g_ach[8].reserved = 0; return 0; }
u32 audio_Output2OutputBlocking(CPU *c) { audio_out(8, (int)A(0), (int)A(0), A(1), 1); return (u32)g_ach[8].samples; }

u64 audio_next_event(u64 now) { return 0; }
void wait_timed_out(Thread *t) { }

/* ------------------------------------------------------------------ video (MPEG) stand-ins */

/* Videos are not decoded yet: the stream reports that it has ended, so the game
   moves on as if the video had finished. */
u32 mpeg_QueryMemSize(CPU *c) { return 0x10000; }
u32 mpeg_RingbufferQueryMemSize(CPU *c) { return A(0) * 2048u; }
/* Videos are not decoded yet. The ring buffer still works like the PSP's (layout as
   SceMpegRingbuffer): putting data calls the game's reader, taking video or audio drains
   it, so the game reads the whole movie file quickly, sees the stream end and goes on. */
static u32 g_mpeg_rb;
u32 mpeg_RingbufferConstruct(CPU *c)
{
    u32 rb = A(0);
    memset(PTR(rb), 0, 0x2C);
    SW(rb + 0x00, A(1));     /* packets */
    SW(rb + 0x10, 2048);     /* packet size */
    SW(rb + 0x14, A(2));     /* data */
    SW(rb + 0x18, A(4));     /* fill callback */
    SW(rb + 0x1C, A(5));     /* callback argument */
    SW(rb + 0x20, A(2) + A(1) * 2048u);
    return 0;
}
u32 mpeg_RingbufferAvailableSize(CPU *c)
{
    if (getenv("NATIVE_LOG_MPEG")) { u32 pl = A(0) - 0x28; static u32 last; u32 v = LW(pl + 0x1C);
        if (v != last) { last = v; rt_log("mpeg: read %X of %X, buffered %u", v, LW(LW(pl + 0x170) + 0x108), LW(A(0) + 0x0C)); } }
    return LW(A(0)) - LW(A(0) + 0x0C);
}
u32 mpeg_RingbufferPut(CPU *c)
{
    /* videos can't be decoded yet: report a read error, and the game's player marks the
       movie finished (state 5) and goes on, which skips it */
    /* videos can't be decoded yet: take every packet as if it was shown at once, so the
       game's count reaches the movie's size within a second or two and the movie ends */
    if (!getenv("NATIVE_MPEG_READ")) {
        static int told; if (!told++) rt_log("videos are skipped for now");
        u32 want = A(1), avail = LW(A(0)) - LW(A(0) + 0x0C);
        return want < avail ? want : avail;
    }
    u32 rb = A(0), want = A(1), avail = LW(rb) - LW(rb + 0x0C);
    if (want > avail) want = avail;
    if (!want || !LW(rb + 0x18)) return 0;
    u32 got = guest_call(c, LW(rb + 0x18), LW(rb + 0x14), want, LW(rb + 0x1C), 0);
    if ((s32)got <= 0) return got;
    if (got > want) got = want;
    SW(rb + 0x0C, LW(rb + 0x0C) + got);
    SW(rb + 0x08, LW(rb + 0x08) + got);
    return got;
}
static u32 mpeg_drain(void)
{
    if (g_mpeg_rb) { SW(g_mpeg_rb + 0x04, LW(g_mpeg_rb + 0x04) + LW(g_mpeg_rb + 0x0C)); SW(g_mpeg_rb + 0x0C, 0); }
    return 0x80618001u;                                   /* no more data */
}
u32 mpeg_Create(CPU *c) { if (A(0)) SW(A(0), A(1)); g_mpeg_rb = A(3); return 0; }
u32 mpeg_QueryStreamOffset(CPU *c)
{
    u8 *h = PTR(A(1));
    SW(A(2), (u32)h[8] << 24 | (u32)h[9] << 16 | (u32)h[10] << 8 | h[11]);
    return 0;
}
u32 mpeg_QueryStreamSize(CPU *c)
{
    u8 *h = PTR(A(0));
    SW(A(1), (u32)h[12] << 24 | (u32)h[13] << 16 | (u32)h[14] << 8 | h[15]);
    return 0;
}
u32 mpeg_RegistStream(CPU *c) { return 0x34340000u | A(1); }
u32 mpeg_MallocAvcEsBuf(CPU *c) { return 1; }
u32 mpeg_NoData(CPU *c) { return mpeg_drain(); }
u32 mpeg_AvcDecode(CPU *c) { if (A(4)) SW(A(4), 0); return mpeg_drain(); }
u32 mpeg_QueryAtracEsSize(CPU *c) { if (A(1)) SW(A(1), 2112); if (A(2)) SW(A(2), 8192); return 0; }

/* ------------------------------------------------------------------ networking stand-ins */

u32 net_Unavailable(CPU *c) { return ERR_NET_UNAVAILABLE; }
u32 net_GetLocalEtherAddr(CPU *c) { static const u8 mac[6] = {0x02, 0x00, 0x4C, 0x41, 0x50, 0x43}; memcpy(PTR(A(0)), mac, 6); return 0; }
u32 net_AdhocctlGetState(CPU *c) { if (A(0)) SW(A(0), 0); return 0; }

/* ------------------------------------------------------------------ binding */

/* kernel.c */
u32 k_CreateThread(CPU *), k_StartThread(CPU *), k_ExitThread(CPU *), k_ExitDeleteThread(CPU *),
    k_DeleteThread(CPU *), k_TerminateDeleteThread(CPU *), k_WaitThreadEnd(CPU *), k_DelayThread(CPU *),
    k_DelaySysClockThread(CPU *), k_GetThreadId(CPU *), k_RotateThreadReadyQueue(CPU *),
    k_ChangeThreadPriority(CPU *), k_SuspendThread(CPU *), k_ResumeThread(CPU *), k_ReferThreadStatus(CPU *),
    k_CreateSema(CPU *), k_DeleteSema(CPU *), k_SignalSema(CPU *), k_WaitSema(CPU *), k_PollSema(CPU *),
    k_CreateEventFlag(CPU *), k_DeleteEventFlag(CPU *), k_SetEventFlag(CPU *), k_ClearEventFlag(CPU *),
    k_WaitEventFlag(CPU *), k_PollEventFlag(CPU *), k_ReferEventFlagStatus(CPU *), k_CreateMutex(CPU *),
    k_DeleteMutex(CPU *), k_LockMutex(CPU *), k_UnlockMutex(CPU *), k_CreateFpl(CPU *), k_DeleteFpl(CPU *),
    k_TryAllocateFpl(CPU *), k_CreateCallback(CPU *), k_DeleteCallback(CPU *), k_CheckCallback(CPU *),
    k_GetSystemTimeLow(CPU *), k_GetSystemTimeWide(CPU *), k_AllocPartitionMemory(CPU *),
    k_FreePartitionMemory(CPU *), k_GetBlockHeadAddr(CPU *), k_MaxFreeMemSize(CPU *);
/* io.c */
u32 io_Open(CPU *), io_Close(CPU *), io_Read(CPU *), io_Write(CPU *), io_Lseek(CPU *), io_OpenAsync(CPU *),
    io_ReadAsync(CPU *), io_LseekAsync(CPU *), io_CloseAsync(CPU *), io_WaitAsync(CPU *), io_PollAsync(CPU *),
    io_ChangeAsyncPriority(CPU *), io_Chdir(CPU *), io_Rename(CPU *), io_Ioctl(CPU *), io_Devctl(CPU *),
    io_Dopen(CPU *), io_Dread(CPU *), io_Dclose(CPU *), umd_DriveStat(CPU *), umd_Zero(CPU *), umd_One(CPU *);
/* ge.c */
u32 ge_EdramGetAddr(CPU *), ge_ListEnQueue(CPU *), ge_ListEnQueueHead(CPU *), ge_ListSync(CPU *),
    ge_DrawSync(CPU *), ge_ListUpdateStallAddr(CPU *), ge_SetCallback(CPU *), ge_UnsetCallback(CPU *),
    ge_Break(CPU *), ge_Continue(CPU *);
/* sas.c */
u32 sas_Init(CPU *), sas_Core(CPU *), sas_CoreWithMix(CPU *), sas_SetVoice(CPU *), sas_SetKeyOn(CPU *),
    sas_SetKeyOff(CPU *), sas_SetPause(CPU *), sas_GetPauseFlag(CPU *), sas_SetVolume(CPU *), sas_SetPitch(CPU *),
    sas_SetNoise(CPU *), sas_SetADSR(CPU *), sas_SetADSRmode(CPU *), sas_SetSL(CPU *), sas_SetSimpleADSR(CPU *),
    sas_GetEnvelopeHeight(CPU *), sas_GetEndFlag(CPU *);

static const struct { const char *name; HleFn fn; } g_impl[] = {
    /* threads and synchronisation */
    {"sceKernelCreateThread", k_CreateThread}, {"sceKernelStartThread", k_StartThread},
    {"sceKernelExitThread", k_ExitThread}, {"sceKernelExitDeleteThread", k_ExitDeleteThread},
    {"sceKernelDeleteThread", k_DeleteThread}, {"sceKernelTerminateDeleteThread", k_TerminateDeleteThread},
    {"sceKernelWaitThreadEnd", k_WaitThreadEnd}, {"sceKernelDelayThread", k_DelayThread},
    {"sceKernelDelaySysClockThread", k_DelaySysClockThread}, {"sceKernelGetThreadId", k_GetThreadId},
    {"sceKernelRotateThreadReadyQueue", k_RotateThreadReadyQueue}, {"sceKernelChangeThreadPriority", k_ChangeThreadPriority},
    {"sceKernelSuspendThread", k_SuspendThread}, {"sceKernelResumeThread", k_ResumeThread},
    {"sceKernelReferThreadStatus", k_ReferThreadStatus},
    {"sceKernelCreateSema", k_CreateSema}, {"sceKernelDeleteSema", k_DeleteSema}, {"sceKernelSignalSema", k_SignalSema},
    {"sceKernelWaitSema", k_WaitSema}, {"sceKernelPollSema", k_PollSema},
    {"sceKernelCreateEventFlag", k_CreateEventFlag}, {"sceKernelDeleteEventFlag", k_DeleteEventFlag},
    {"sceKernelSetEventFlag", k_SetEventFlag}, {"sceKernelClearEventFlag", k_ClearEventFlag},
    {"sceKernelWaitEventFlag", k_WaitEventFlag}, {"sceKernelPollEventFlag", k_PollEventFlag},
    {"sceKernelReferEventFlagStatus", k_ReferEventFlagStatus},
    {"sceKernelCreateMutex", k_CreateMutex}, {"sceKernelDeleteMutex", k_DeleteMutex},
    {"sceKernelLockMutex", k_LockMutex}, {"sceKernelUnlockMutex", k_UnlockMutex},
    {"sceKernelCreateFpl", k_CreateFpl}, {"sceKernelDeleteFpl", k_DeleteFpl}, {"sceKernelTryAllocateFpl", k_TryAllocateFpl},
    {"sceKernelCreateCallback", k_CreateCallback}, {"sceKernelDeleteCallback", k_DeleteCallback},
    {"sceKernelCheckCallback", k_CheckCallback},
    {"sceKernelGetSystemTimeLow", k_GetSystemTimeLow}, {"sceKernelGetSystemTimeWide", k_GetSystemTimeWide},
    {"sceKernelCpuSuspendIntr", k_CpuSuspendIntr}, {"sceKernelCpuResumeIntr", k_CpuResumeIntr},
    /* memory */
    {"sceKernelAllocPartitionMemory", k_AllocPartitionMemory}, {"sceKernelFreePartitionMemory", k_FreePartitionMemory},
    {"sceKernelGetBlockHeadAddr", k_GetBlockHeadAddr}, {"sceKernelMaxFreeMemSize", k_MaxFreeMemSize},
    {"sceKernelPrintf", k_Printf}, {"sceKernelSetCompiledSdkVersion", hle_Zero}, {"sceKernelSetCompilerVersion", hle_Zero},
    {"sceKernelVolatileMemLock", k_VolatileMemLock}, {"sceKernelVolatileMemUnlock", hle_Zero},
    {"sceKernelPowerLock", hle_Zero}, {"sceKernelPowerUnlock", hle_Zero}, {"sceKernelPowerTick", hle_Zero},
    {"sceDmacMemcpy", dmac_Memcpy},
    {"sceKernelStdin", k_Stdin}, {"sceKernelStdout", k_Stdout}, {"sceKernelStderr", k_Stderr},
    {"sceKernelLibcTime", utils_LibcTime}, {"sceKernelLibcClock", utils_LibcClock},
    {"sceKernelLibcGettimeofday", utils_Gettimeofday}, {"sceKernelDcacheWritebackAll", hle_Zero},
    {"sceKernelDcacheWritebackInvalidateRange", hle_Zero}, {"sceKernelSetGPO", hle_Zero},
    /* modules and starting/stopping */
    {"sceKernelLoadModule", mod_LoadModule}, {"sceKernelStartModule", hle_Zero}, {"sceKernelStopModule", hle_Zero},
    {"sceKernelUnloadModule", hle_Zero}, {"sceKernelGetModuleId", mod_GetModuleId},
    {"sceKernelGetModuleIdByAddress", mod_GetModuleId}, {"sceKernelQueryModuleInfo", mod_QueryModuleInfo},
    {"sceKernelLoadExec", exec_LoadExec}, {"sceKernelExitGame", exec_ExitGame}, {"sceKernelRegisterExitCallback", hle_Zero},
    /* files and the UMD */
    {"sceIoOpen", io_Open}, {"sceIoClose", io_Close}, {"sceIoRead", io_Read}, {"sceIoWrite", io_Write},
    {"sceIoLseek", io_Lseek}, {"sceIoOpenAsync", io_OpenAsync}, {"sceIoReadAsync", io_ReadAsync},
    {"sceIoLseekAsync", io_LseekAsync}, {"sceIoCloseAsync", io_CloseAsync}, {"sceIoWaitAsync", io_WaitAsync},
    {"sceIoPollAsync", io_PollAsync}, {"sceIoChangeAsyncPriority", io_ChangeAsyncPriority}, {"sceIoChdir", io_Chdir},
    {"sceIoRename", io_Rename}, {"sceIoIoctl", io_Ioctl}, {"sceIoDevctl", io_Devctl},
    {"sceIoDopen", io_Dopen}, {"sceIoDread", io_Dread}, {"sceIoDclose", io_Dclose},
    {"sceUmdActivate", umd_Zero}, {"sceUmdDeactivate", umd_Zero}, {"sceUmdGetDriveStat", umd_DriveStat},
    {"sceUmdWaitDriveStat", umd_Zero}, {"sceUmdWaitDriveStatWithTimer", umd_Zero}, {"sceUmdGetErrorStat", umd_Zero},
    {"sceUmdCheckMedium", umd_One},
    /* display and controls */
    {"sceDisplaySetMode", disp_SetMode}, {"sceDisplaySetFrameBuf", disp_SetFrameBuf},
    {"sceDisplayGetFrameBuf", disp_GetFrameBuf}, {"sceDisplayWaitVblankStart", disp_WaitVblankStart},
    {"sceDisplayWaitVblankStartCB", disp_WaitVblankStartCB}, {"sceDisplaySetHoldMode", hle_Zero},
    {"sceDisplayIsForeground", disp_One},
    {"sceCtrlSetSamplingMode", ctrl_SetSamplingMode}, {"sceCtrlReadBufferPositive", ctrl_ReadBufferPositive},
    /* graphics chip */
    {"sceGeEdramGetAddr", ge_EdramGetAddr}, {"sceGeListEnQueue", ge_ListEnQueue}, {"sceGeListEnQueueHead", ge_ListEnQueueHead},
    {"sceGeListSync", ge_ListSync}, {"sceGeDrawSync", ge_DrawSync}, {"sceGeListUpdateStallAddr", ge_ListUpdateStallAddr},
    {"sceGeSetCallback", ge_SetCallback}, {"sceGeUnsetCallback", ge_UnsetCallback}, {"sceGeBreak", ge_Break},
    {"sceGeContinue", ge_Continue},
    /* sound */
    {"sceAudioChReserve", audio_ChReserve}, {"sceAudioChRelease", audio_ChRelease},
    {"sceAudioOutputBlocking", audio_OutputBlocking}, {"sceAudioOutputPannedBlocking", audio_OutputPannedBlocking},
    {"sceAudioOutputPanned", audio_OutputPanned}, {"sceAudioSetChannelDataLen", audio_SetChannelDataLen},
    {"sceAudioChangeChannelConfig", audio_ChangeChannelConfig}, {"sceAudioChangeChannelVolume", audio_ChangeChannelVolume},
    {"sceAudioGetChannelRestLength", audio_GetChannelRestLength}, {"sceAudioOutput2Reserve", audio_Output2Reserve},
    {"sceAudioOutput2Release", audio_Output2Release}, {"sceAudioOutput2OutputBlocking", audio_Output2OutputBlocking},
    {"__sceSasInit", sas_Init}, {"__sceSasCore", sas_Core}, {"__sceSasCoreWithMix", sas_CoreWithMix},
    {"__sceSasSetVoice", sas_SetVoice}, {"__sceSasSetKeyOn", sas_SetKeyOn}, {"__sceSasSetKeyOff", sas_SetKeyOff},
    {"__sceSasSetPause", sas_SetPause}, {"__sceSasGetPauseFlag", sas_GetPauseFlag}, {"__sceSasSetVolume", sas_SetVolume},
    {"__sceSasSetPitch", sas_SetPitch}, {"__sceSasSetNoise", sas_SetNoise}, {"__sceSasSetADSR", sas_SetADSR},
    {"__sceSasSetADSRmode", sas_SetADSRmode}, {"__sceSasSetSL", sas_SetSL}, {"__sceSasSetSimpleADSR", sas_SetSimpleADSR},
    {"__sceSasGetEnvelopeHeight", sas_GetEnvelopeHeight}, {"__sceSasGetEndFlag", sas_GetEndFlag},
    {"__sceSasRevType", hle_Zero}, {"__sceSasRevParam", hle_Zero}, {"__sceSasRevEVOL", hle_Zero}, {"__sceSasRevVON", hle_Zero},
    /* power, clock, system */
    {"scePowerRegisterCallback", hle_Zero}, {"scePowerUnregisterCallback", hle_Zero},
    {"scePowerGetCpuClockFrequencyInt", power_CpuFreq},
    {"sceRtcGetCurrentTick", rtc_GetCurrentTick}, {"sceRtcGetCurrentClockLocalTime", rtc_GetCurrentClockLocalTime},
    {"sceRtcGetDayOfWeek", rtc_GetDayOfWeek}, {"sceRtcSetDosTime", hle_Zero},
    {"sceUtilityGetSystemParamInt", util_GetSystemParamInt},
    {"sceUtilitySavedataInitStart", util_SavedataInitStart}, {"sceUtilitySavedataGetStatus", util_SavedataGetStatus},
    {"sceUtilitySavedataShutdownStart", util_SavedataShutdownStart}, {"sceUtilitySavedataUpdate", hle_Zero},
    {"sceUtilityGameSharingInitStart", util_GameSharingInitStart}, {"sceUtilityGameSharingGetStatus", util_GameSharingGetStatus},
    {"sceUtilityGameSharingShutdownStart", util_GameSharingShutdownStart}, {"sceUtilityGameSharingUpdate", hle_Zero},
    {"sceUtilityLoadAvModule", hle_Zero}, {"sceUtilityUnloadAvModule", hle_Zero},
    {"sceUtilityLoadNetModule", hle_Zero}, {"sceUtilityUnloadNetModule", hle_Zero},
    /* video */
    {"sceMpegInit", hle_Zero}, {"sceMpegFinish", hle_Zero}, {"sceMpegQueryMemSize", mpeg_QueryMemSize},
    {"sceMpegCreate", mpeg_Create}, {"sceMpegDelete", hle_Zero}, {"sceMpegRingbufferQueryMemSize", mpeg_RingbufferQueryMemSize},
    {"sceMpegRingbufferConstruct", mpeg_RingbufferConstruct}, {"sceMpegRingbufferDestruct", hle_Zero},
    {"sceMpegRingbufferPut", mpeg_RingbufferPut}, {"sceMpegRingbufferAvailableSize", mpeg_RingbufferAvailableSize},
    {"sceMpegQueryStreamOffset", mpeg_QueryStreamOffset}, {"sceMpegQueryStreamSize", mpeg_QueryStreamSize},
    {"sceMpegRegistStream", mpeg_RegistStream}, {"sceMpegUnRegistStream", hle_Zero},
    {"sceMpegMallocAvcEsBuf", mpeg_MallocAvcEsBuf}, {"sceMpegFreeAvcEsBuf", hle_Zero}, {"sceMpegInitAu", hle_Zero},
    {"sceMpegGetAvcAu", mpeg_NoData}, {"sceMpegGetAtracAu", mpeg_NoData}, {"sceMpegAvcDecode", mpeg_AvcDecode},
    {"sceMpegAvcDecodeStop", hle_Zero}, {"sceMpegAtracDecode", hle_Zero}, {"sceMpegFlushAllStream", hle_Zero},
    {"sceMpegQueryAtracEsSize", mpeg_QueryAtracEsSize},
    /* networking: no ad hoc play */
    {"sceNetInit", hle_Zero}, {"sceNetTerm", hle_Zero}, {"sceNetGetLocalEtherAddr", net_GetLocalEtherAddr},
    {"sceNetEtherStrton", hle_Zero}, {"sceWlanGetSwitchState", hle_Zero},
    {"sceNetAdhocInit", net_Unavailable}, {"sceNetAdhocTerm", hle_Zero}, {"sceNetAdhocctlInit", net_Unavailable},
    {"sceNetAdhocctlTerm", hle_Zero}, {"sceNetAdhocctlGetState", net_AdhocctlGetState},
    {"sceNetAdhocMatchingInit", net_Unavailable},
};

static HleFn *g_bound;
static const HleImport *g_imports;
static int *g_unimpl_logged;

static u32 hle_unimplemented(CPU *c) { return 0; }

void hle_bind(const ModuleDesc *m)
{
    g_imports = m->imports;
    g_bound = calloc(m->nimports, sizeof *g_bound);
    g_unimpl_logged = calloc(m->nimports, sizeof *g_unimpl_logged);
    int missing = 0;
    for (int i = 0; i < m->nimports; i++) {
        for (size_t k = 0; k < sizeof g_impl / sizeof g_impl[0]; k++)
            if (!strcmp(g_impl[k].name, m->imports[i].name)) { g_bound[i] = g_impl[k].fn; break; }
        if (!g_bound[i]) {
            g_bound[i] = strstr(m->imports[i].lib, "sceNet") ? net_Unavailable : hle_unimplemented;
            missing++;
        }
    }
    rt_log("%d of %d system calls are implemented", m->nimports - missing, m->nimports);
}

void HLE(CPU *c, int i)
{
    HleFn f = g_bound[i];
    if (f == hle_unimplemented && !g_unimpl_logged[i]) {
        g_unimpl_logged[i] = 1;
        rt_log("system call %s (%s) is not implemented; returning 0 (a0=%X a1=%X a2=%X ra=%08X)",
               g_imports[i].name, g_imports[i].lib, A(0), A(1), A(2), c->r[31]);
    }
    if (g_set.log_hle) {
        u32 a[5] = {A(0), A(1), A(2), A(3), A(4)}, ra = c->r[31];
        c->r[2] = f(c);
        rt_log("[%s] %s(%X, %X, %X, %X, %X) = %X ra=%08X", g_cur ? g_cur->name : "-", g_imports[i].name,
               a[0], a[1], a[2], a[3], a[4], c->r[2], ra);
    } else
        c->r[2] = f(c);
    kernel_tick();
}

void hle_kernel_init(void) { }
