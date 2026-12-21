/* main.c - start-up, guest memory, function dispatch and learning new code.

   The game's program is read straight from the ISO and copied into guest
   memory, exactly as the PSP's loader would. When the game jumps to code the
   translator did not see, its address is saved to native_learned.txt and the
   program exits with code 76: the build script translates it and starts again. */
#include "rt.h"
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>

extern const ModuleDesc g_module;

u8 *MEM;
char g_exe_dir[MAX_PATH];
static FILE *g_log;
#ifndef PORT_VERSION
#define PORT_VERSION "dev"
#endif
const char g_port_version[] = PORT_VERSION;

void rt_log(const char *fmt, ...)
{
    va_list ap;
    char buf[2048];
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (!g_log) {
        char p[MAX_PATH];
        snprintf(p, sizeof p, "%s\\native_log.txt", g_exe_dir);
        g_log = fopen(p, "w");
        if (g_log) fprintf(g_log, "Star Wars: Lethal Alliance - PC %s\n", PORT_VERSION);
    }
    if (g_log) { fputs(buf, g_log); fputc('\n', g_log); fflush(g_log); }
    fputs(buf, stderr); fputc('\n', stderr);
}

static int g_quiet;           /* test runs: no message boxes */

void rt_fatal(const char *fmt, ...)
{
    va_list ap;
    char buf[2048];
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    rt_log("FATAL: %s", buf);
    if (!g_quiet) MessageBoxA(NULL, buf, "Lethal Alliance PC", MB_ICONERROR);
    ExitProcess(1);
}

/* ------------------------------------------------------------------ memory */

static void commit(u32 lo, u32 hi)
{
    if (!VirtualAlloc(MEM + lo, hi - lo, MEM_COMMIT, PAGE_READWRITE))
        rt_fatal("could not commit guest memory %08X-%08X", lo, hi);
}

static void memory_init(void)
{
    MEM = VirtualAlloc(NULL, 0x20000000u, MEM_RESERVE, PAGE_NOACCESS);
    if (!MEM) rt_fatal("could not reserve 512 MB of address space");
    commit(0x00010000u, 0x00014000u);       /* scratchpad */
    commit(0x04000000u, 0x04800000u);       /* VRAM and its mirrors */
    commit(0x08000000u, 0x0C000000u);       /* main RAM (64 MB, like a PSP-2000) */
}

/* ------------------------------------------------------------------ dispatch */

static const ModuleDesc *g_mod;

static GuestFn find_func(u32 addr)
{
    int lo = 0, hi = g_mod->nfuncs - 1;
    while (lo <= hi) {
        int mid = (lo + hi) >> 1;
        u32 a = g_mod->funcs[mid].addr;
        if (a == addr) return g_mod->funcs[mid].fn;
        if (a < addr) lo = mid + 1; else hi = mid - 1;
    }
    return NULL;
}

static void learn(CPU *c, u32 addr, const char *how)
{
    char p[MAX_PATH];
    if (addr < g_mod->base || addr >= g_mod->base + g_mod->memsz || (addr & 3)) {
        rt_log("%s to %08X, which is not game code (ra=%08X sp=%08X)", how, addr, c->r[31], c->r[29]);
        rt_fatal("The game jumped to %08X, outside its code. See native_log.txt.", addr);
    }
    snprintf(p, sizeof p, "%s\\native_learned.txt", g_exe_dir);
    FILE *f = fopen(p, "a");
    if (f) { fprintf(f, "%08X\n", addr); fclose(f); }
    rt_log("learned new code at %08X (%s, ra=%08X); exiting so it can be translated", addr, how, c->r[31]);
    rt_shutdown();
    /* Started by hand, not by the launcher: hand over to it, so it builds the new code in and starts again. */
    if (!getenv("NATIVE_LAUNCHER")) {
        char exe[MAX_PATH], cmd[MAX_PATH + 16];
        snprintf(exe, sizeof exe, "%s\\LethalAlliancePC.exe", g_exe_dir);
        snprintf(cmd, sizeof cmd, "\"%s\" --play", exe);
        STARTUPINFOA si = {0};
        PROCESS_INFORMATION pi = {0};
        si.cb = sizeof si;
        if (GetFileAttributesA(exe) != INVALID_FILE_ATTRIBUTES &&
            CreateProcessA(exe, cmd, NULL, NULL, FALSE, CREATE_NEW_CONSOLE, NULL, g_exe_dir, &si, &pi)) {
            CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
        }
    }
    ExitProcess(76);
}

void dispatch_call(CPU *c, u32 addr)
{
    GuestFn f = find_func(addr & ADDR_MASK);
    if (!f) learn(c, addr, "call");
    f(c);
}

void dispatch_jump(CPU *c)
{
    GuestFn f = find_func(c->jt & ADDR_MASK);
    if (!f) learn(c, c->jt, "jump");
    __attribute__((musttail)) return f(c);
}

/* Call a guest function from the runtime (thread entries, callbacks, interrupt
   handlers). The caller's registers are kept; the result comes back in v0. */
/* Run game code entered with ra = 0 until it really returns there. When hand-written code
   returns to an address no C frame is waiting for, keep going from that address. */
void run_guest(CPU *c, u32 func)
{
    dispatch_call(c, func);
    while (c->r[31] != 0) {
        c->jt = c->r[31];
        dispatch_jump(c);
    }
}

u32 guest_call(CPU *c, u32 func, u32 a0, u32 a1, u32 a2, u32 a3)
{
    u32 saved[32], hi = c->hi, lo = c->lo;
    memcpy(saved, c->r, sizeof saved);
    c->r[4] = a0; c->r[5] = a1; c->r[6] = a2; c->r[7] = a3;
    c->r[29] -= 64;                      /* keep the caller's stack frame safe */
    c->r[31] = 0;
    run_guest(c, func);
    u32 v0 = c->r[2];
    memcpy(c->r, saved, sizeof saved);
    c->hi = hi; c->lo = lo;
    return v0;
}

/* ------------------------------------------------------------------ odd instructions */

void rt_syscall(CPU *c, u32 pc, u32 code) { rt_log("syscall %X at %08X ignored", code, pc); }
void rt_break(CPU *c, u32 pc) { rt_log("break at %08X (ra=%08X) ignored", pc, c->r[31]); }
void rt_unknown(CPU *c, u32 pc, u32 w) { rt_log("unknown instruction %08X at %08X", w, pc); }

void rt_div(CPU *c, u32 a, u32 b)
{
    s32 x = (s32)a, y = (s32)b;
    if (y == 0) { c->lo = x < 0 ? 1 : 0xFFFFFFFFu; c->hi = a; }
    else if (x == (s32)0x80000000 && y == -1) { c->lo = 0x80000000u; c->hi = 0; }
    else { c->lo = (u32)(x / y); c->hi = (u32)(x % y); }
}

void rt_divu(CPU *c, u32 a, u32 b)
{
    if (b == 0) { c->lo = a <= 0xFFFF ? 0xFFFF : 0xFFFFFFFFu; c->hi = a; }
    else { c->lo = a / b; c->hi = a % b; }
}

u32 rt_cfc1(CPU *c, int reg)
{
    if (reg == 31) return (c->fcr31 & ~(1u << 23)) | (c->fpcond ? 1u << 23 : 0);
    if (reg == 0) return 0x00003351;     /* FPU implementation/revision */
    return 0;
}

void rt_ctc1(CPU *c, int reg, u32 v)
{
    if (reg == 31) { c->fcr31 = v; c->fpcond = (v >> 23) & 1; }
}

float rt_round_mode(CPU *c, float f)
{
    switch (c->fcr31 & 3) {
    case 0: return rintf(f);
    case 1: return truncf(f);
    case 2: return ceilf(f);
    default: return floorf(f);
    }
}

/* ------------------------------------------------------------------ crashes */

static u8 *g_image_lo, *g_image_hi;
CPU *cur_cpu_or_null(void);
static CPU *(*g_cur_safe)(void) = cur_cpu_or_null;

/* "game function 0880FBC0+0x123" or "KERNELBASE.dll+0x1234" */
static const char *where(u8 *a)
{
    static char buf[300];
    if (a >= g_image_lo && a < g_image_hi) {
        const GuestFunc *best = NULL;
        for (int i = 0; i < g_module.nfuncs; i++) {
            u8 *f = (u8 *)(void *)g_module.funcs[i].fn;
            if (f <= a && (!best || f > (u8 *)(void *)best->fn)) best = &g_module.funcs[i];
        }
        long long off = best ? (long long)(a - (u8 *)(void *)best->fn) : 0;
        if (best && off < 0x40000) snprintf(buf, sizeof buf, "game function %08X (+0x%llX)", best->addr, off);
        else snprintf(buf, sizeof buf, "runtime code at exe+0x%llX", (long long)(a - g_image_lo));
        return buf;
    }
    HMODULE m = NULL;
    char name[MAX_PATH] = "?";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)a, &m)) {
        GetModuleFileNameA(m, name, sizeof name);
        const char *b = strrchr(name, '\\');
        snprintf(buf, sizeof buf, "%s+0x%llX", b ? b + 1 : name, (long long)(a - (u8 *)m));
    } else snprintf(buf, sizeof buf, "%p", (void *)a);
    return buf;
}

/* Debug watchpoints: guard pages on guest memory, re-armed after each access by single-stepping.
   Each write into a watched range is logged with the writer and the value it stored. */
#define MAX_WATCH 4
static volatile u32 g_watch_at[MAX_WATCH], g_watch_len[MAX_WATCH];
static volatile int g_nwatch;
static volatile LONG g_watch_hits;
static volatile u32 g_watch_pending;               /* address of the write being stepped over */
static char g_watch_who[400];
static u32 g_watch_ra;

static void watch_arm(void)
{
    DWORD old;
    for (int i = 0; i < g_nwatch; i++)
        for (u32 p = g_watch_at[i] & ~0xFFFu; p < g_watch_at[i] + g_watch_len[i]; p += 0x1000)
            VirtualProtect(MEM + p, 4096, PAGE_READWRITE | PAGE_GUARD, &old);
}

void debug_watch_range(u32 guest, u32 len)
{
    if (g_nwatch >= MAX_WATCH) return;
    g_watch_at[g_nwatch] = guest & 0x1FFFFFFFu; g_watch_len[g_nwatch] = len; g_nwatch++;
    watch_arm();
    rt_log("watch: guarding guest %08X..%08X", guest, guest + len);
}

static int g_last_chance;
static LONG WINAPI on_crash(EXCEPTION_POINTERS *e);
static LONG WINAPI on_last_chance(EXCEPTION_POINTERS *e) { g_last_chance = 1; return on_crash(e); }
static LONG WINAPI on_crash(EXCEPTION_POINTERS *e)
{
    DWORD code = e->ExceptionRecord->ExceptionCode;
    if (code == STATUS_GUARD_PAGE_VIOLATION && g_nwatch) {
        u8 *at = (u8 *)e->ExceptionRecord->ExceptionInformation[1];
        u32 ga = (u32)(at - MEM);
        InterlockedIncrement(&g_watch_hits);
        g_watch_pending = 0;
        if (e->ExceptionRecord->ExceptionInformation[0] == 1)
            for (int i = 0; i < g_nwatch; i++)
                if (ga >= g_watch_at[i] && ga < g_watch_at[i] + g_watch_len[i]) {
                    CPU *c = g_cur_safe();
                    g_watch_pending = ga;
                    g_watch_ra = c ? c->r[31] : 0;
                    int k = snprintf(g_watch_who, sizeof g_watch_who, "%s <", where((u8 *)e->ExceptionRecord->ExceptionAddress));
                    u8 **sp = (u8 **)e->ContextRecord->Rsp;
                    MEMORY_BASIC_INFORMATION mbi;
                    int lim = 0;
                    if (VirtualQuery(sp, &mbi, sizeof mbi) && mbi.State == MEM_COMMIT)
                        lim = (int)(((u8 *)mbi.BaseAddress + mbi.RegionSize - (u8 *)sp) / sizeof(void *));
                    if (lim > 400) lim = 400;
                    for (int j = 0, shown = 0; j < lim && shown < 5 && k < (int)sizeof g_watch_who - 40; j++) {
                        u8 *v = sp[j];
                        if (v >= g_image_lo && v < g_image_hi) {
                            const char *w = where(v);
                            if (!strncmp(w, "game function ", 14)) { k += snprintf(g_watch_who + k, sizeof g_watch_who - k, " %.8s", w + 14); shown++; }
                        }
                    }
                }
        e->ContextRecord->EFlags |= 0x100;      /* step one instruction, then re-arm */
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (code == EXCEPTION_SINGLE_STEP && g_nwatch) {
        if (g_watch_pending) {
            u32 a = g_watch_pending & ~3u;
            u32 v; memcpy(&v, MEM + a, 4); float f; memcpy(&f, &v, 4);
            rt_log("watch: %08X = %08X (%g) by %s ra=%08X", a, v, f, g_watch_who, g_watch_ra);
            g_watch_pending = 0;
        }
        watch_arm();
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_ILLEGAL_INSTRUCTION &&
        code != EXCEPTION_STACK_OVERFLOW && code != EXCEPTION_INT_DIVIDE_BY_ZERO)
        return EXCEPTION_CONTINUE_SEARCH;
    /* Outside our own code (a Windows driver, say), the code there may handle it itself: let it.
       If nobody does, the unhandled-exception filter calls us again, with g_last_chance set. */
    u8 *pc = (u8 *)e->ExceptionRecord->ExceptionAddress;
    if (!g_last_chance && !(pc >= g_image_lo && pc < g_image_hi)) return EXCEPTION_CONTINUE_SEARCH;
    u8 *at = (u8 *)e->ExceptionRecord->ExceptionInformation[1];
    rt_log("crash %08lX at host %p; data address %p (guest %08llX)", code,
           e->ExceptionRecord->ExceptionAddress, at,
           (unsigned long long)(at >= MEM && at < MEM + 0x20000000u ? at - MEM : 0));
    static volatile LONG busy;
    if (InterlockedExchange(&busy, 1)) ExitProcess(3);       /* the handler itself crashed */
    u8 *rip = (u8 *)e->ExceptionRecord->ExceptionAddress;
    rt_log("  %s at %s", e->ExceptionRecord->ExceptionInformation[0] == 1 ? "write" : "read", where(rip));
    /* a rough call chain: return addresses into the program found on the host stack */
    u8 **sp = (u8 **)e->ContextRecord->Rsp;
    for (int i = 0, shown = 0; i < 512 && shown < 12; i++) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery(&sp[i], &mbi, sizeof mbi) || mbi.State != MEM_COMMIT) break;
        u8 *v = sp[i];
        if (v >= g_image_lo && v < g_image_hi) { rt_log("    called from %s", where(v)); shown++; }
    }
    CPU *c = g_cur_safe ? g_cur_safe() : NULL;
    if (c) {
        static const char *rn[32] = {"zr","at","v0","v1","a0","a1","a2","a3","t0","t1","t2","t3","t4","t5","t6","t7",
                                     "s0","s1","s2","s3","s4","s5","s6","s7","t8","t9","k0","k1","gp","sp","fp","ra"};
        char line[512]; int n = 0;
        for (int i = 0; i < 32; i++) {
            n += snprintf(line + n, sizeof line - n, "%s=%08X ", rn[i], c->r[i]);
            if (i % 8 == 7) { rt_log("  %s", line); n = 0; }
        }
    }
    kernel_dump_threads();
    if (g_quiet) {                                  /* test runs: keep VRAM for comparison */
        FILE *f = fopen("native_crash_vram.bin", "wb");
        if (f) { fwrite(MEM + 0x04000000, 1, 0x200000, f); fclose(f); }
    }
    rt_fatal("The game crashed (code %08lX). Details are in native_log.txt.", code);
    return EXCEPTION_CONTINUE_SEARCH;
}

/* ------------------------------------------------------------------ loading */

static u32 crc32_of(const u8 *p, size_t n)
{
    u32 crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) {
        crc ^= p[i];
        for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320u & -(crc & 1));
    }
    return ~crc;
}

static void load_module(const ModuleDesc *m)
{
    u32 size;
    u8 *elf = iso_read_whole(m->path, &size);
    if (!elf) rt_fatal("%s was not found in the ISO", m->path);
    u32 crc = crc32_of(elf, size);
    if (crc != m->crc)
        rt_fatal("%s in this ISO is not the one the port was built from (CRC %08X, expected %08X).\n"
                 "Rebuild with build.py for your copy of the game.", m->path, crc, m->crc);
    u32 phoff = *(u32 *)(elf + 28);
    u16 phnum = *(u16 *)(elf + 44);
    for (int i = 0; i < phnum; i++) {
        u32 *ph = (u32 *)(elf + phoff + 32 * i);
        if (ph[0] != 1) continue;
        memcpy(PTR(ph[2]), elf + ph[1], ph[4]);
        memset(PTR(ph[2] + ph[4]), 0, ph[5] - ph[4]);
    }
    /* Import stubs are `jr ra; nop` in the file; they are translated to HLE calls. */
    free(elf);
    g_mod = m;
    rt_log("loaded %s (%s) at %08X-%08X, entry %08X", m->path, m->module_name, m->base, m->base + m->memsz, m->entry);
}

/* --profile T: from T seconds on, sample the game thread's instruction pointer every
   millisecond; the test-run timer prints the hottest functions (names from the .pdb). */
static HANDLE g_main_thread;
static DWORD g_prof_start;
static u64 *g_prof;
static volatile LONG g_nprof;
#define PROF_MAX 400000

static DWORD WINAPI profiler(void *arg)
{
    (void)arg;
    Sleep(g_prof_start * 1000);
    g_prof = malloc(PROF_MAX * sizeof *g_prof);
    while (g_nprof < PROF_MAX) {
        Sleep(1);
        if (SuspendThread(g_main_thread) == (DWORD)-1) break;
        CONTEXT ctx; ctx.ContextFlags = CONTEXT_CONTROL;
        if (GetThreadContext(g_main_thread, &ctx)) g_prof[g_nprof++] = ctx.Rip;
        ResumeThread(g_main_thread);
    }
    return 0;
}

typedef struct { DWORD SizeOfStruct, TypeIndex; u64 Reserved[2]; DWORD Index, Size; u64 ModBase; DWORD Flags;
                 u64 Value, Address; DWORD Register, Scope, Tag, NameLen, MaxNameLen; char Name[1]; } SymInfo;

static void profile_report(void)
{
    LONG n = g_nprof;
    if (!n) return;
    HMODULE dh = LoadLibraryA("dbghelp.dll");
    BOOL (WINAPI *init)(HANDLE, const char *, BOOL) = dh ? (void *)GetProcAddress(dh, "SymInitialize") : NULL;
    BOOL (WINAPI *from)(HANDLE, u64, u64 *, SymInfo *) = dh ? (void *)GetProcAddress(dh, "SymFromAddr") : NULL;
    if (init) init(GetCurrentProcess(), g_exe_dir, TRUE);
    enum { NB = 4096 };
    static char names[NB][64];
    static int counts[NB];
    int nb = 0;
    for (LONG i = 0; i < n; i++) {
        char nm[64];
        union { SymInfo si; char buf[sizeof(SymInfo) + 256]; } u;
        memset(&u.si, 0, sizeof u.si);
        u.si.SizeOfStruct = 88; u.si.MaxNameLen = 200;
        u64 disp;
        u8 *a = (u8 *)(uintptr_t)g_prof[i];
        if (from && from(GetCurrentProcess(), g_prof[i], &disp, &u.si)) snprintf(nm, sizeof nm, "%s", u.si.Name);
        else snprintf(nm, sizeof nm, "%s", where(a));
        int k;
        for (k = 0; k < nb && strcmp(names[k], nm); k++) {}
        if (k == nb) { if (nb == NB) continue; snprintf(names[nb++], 64, "%s", nm); }
        counts[k]++;
    }
    rt_log("profile: %ld samples", n);
    for (int shown = 0; shown < 30; shown++) {
        int best = -1;
        for (int k = 0; k < nb; k++) if (counts[k] && (best < 0 || counts[k] > counts[best])) best = k;
        if (best < 0) break;
        rt_log("  %5.1f%%  %s", 100.0 * counts[best] / n, names[best]);
        counts[best] = 0;
    }
}

static DWORD WINAPI quit_later(void *arg)
{
    Sleep(*(DWORD *)arg * 1000);
    rt_log("test time is up (%lu s)", *(DWORD *)arg);
    int video_request_shot(const char *path, unsigned wait_ms);
    if (!video_request_shot("native_shot.bmp", 3000)) rt_log("the game thread did not take the screenshot in time");
    if (g_main_thread) SuspendThread(g_main_thread);
    profile_report();
    kernel_dump_threads();
    if (!g_set.renderer) { void ge_dump_targets(void); ge_dump_targets(); }   /* Direct3D: only the game thread may read its targets */
    TerminateProcess(GetCurrentProcess(), 0);   /* no orderly exit: game threads are still running */
    return 0;
}

/* --shots N: a screenshot every N seconds (native_shot_<seconds>.bmp), taken by the game thread */
static DWORD WINAPI shots_every(void *arg)
{
    DWORD n = *(DWORD *)arg, t = 0;
    int video_request_shot(const char *path, unsigned wait_ms);
    for (;;) {
        Sleep(n * 1000);
        t += n;
        char p[64];
        snprintf(p, sizeof p, "native_shot_%03lu.bmp", t);
        if (video_request_shot(p, 3000)) rt_log("screenshot %s", p);
    }
    return 0;
}

int main(int argc, char **argv)
{
    {
        u8 *base = (u8 *)GetModuleHandleA(NULL);
        IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(base + ((IMAGE_DOS_HEADER *)base)->e_lfanew);
        g_image_lo = base; g_image_hi = base + nt->OptionalHeader.SizeOfImage;
    }
    GetModuleFileNameA(NULL, g_exe_dir, sizeof g_exe_dir);
    char *slash = strrchr(g_exe_dir, '\\');
    if (slash) *slash = 0;
    timeBeginPeriod(1);
    AddVectoredExceptionHandler(1, on_crash);
    SetUnhandledExceptionFilter(on_last_chance);
    memory_init();
    settings_load();
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--mute")) g_set.volume = 0;
        if (!strcmp(argv[i], "--log")) g_set.log_hle = 1;
        if (!strcmp(argv[i], "--watch") && i + 1 < argc) { void debug_watch_range(u32, u32); debug_watch_range((u32)strtoul(argv[i + 1], NULL, 16), 0x40); }
        if (!strcmp(argv[i], "--press") && i + 1 < argc) { void input_script(const char *); input_script(argv[i + 1]); }
        if (!strcmp(argv[i], "--profile") && i + 1 < argc) {
            DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_main_thread, 0, FALSE, DUPLICATE_SAME_ACCESS);
            g_prof_start = (DWORD)atoi(argv[i + 1]);
            CreateThread(NULL, 0, profiler, NULL, 0, NULL);
        }
        if (!strcmp(argv[i], "--gedump") && i + 1 < argc) { extern int g_ge_dump; g_ge_dump = atoi(argv[i + 1]); }
        if (!strcmp(argv[i], "--padtest")) { void pspad_selftest(void); pspad_selftest(); }
        if (!strcmp(argv[i], "--xpad") && i + 1 < argc) { void xpad_script_set(const char *); xpad_script_set(argv[i + 1]); }
        if (!strcmp(argv[i], "--shots") && i + 1 < argc) {
            static DWORD every;
            every = (DWORD)atoi(argv[i + 1]);
            if (every) CreateThread(NULL, 0, shots_every, &every, 0, NULL);
        }
        if (!strcmp(argv[i], "--seconds") && i + 1 < argc) {
            g_quiet = 1;
            /* testing: close by itself after a while */
            static DWORD secs;
            secs = (DWORD)atoi(argv[i + 1]);
            CreateThread(NULL, 0, (LPTHREAD_START_ROUTINE)(void *)quit_later, &secs, 0, NULL);
        }
    }
    const char *iso = argc > 1 && strstr(argv[1], ".iso") ? argv[1] : NULL;
    if (!iso_open(iso))
        rt_fatal("Put your Star Wars: Lethal Alliance ISO next to this program (or drag it onto it).");
    hle_bind(&g_module);
    load_module(&g_module);
    video_init();
    audio_init();
    kernel_init(&g_module, argc, argv);
    kernel_run();                 /* returns when the game exits */
    rt_log("the game stopped (window closed or quit)");
    rt_shutdown();
    return 0;
}
