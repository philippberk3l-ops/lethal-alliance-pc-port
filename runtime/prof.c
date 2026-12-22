/* prof.c - a sampling profiler for test runs (NATIVE_PROFILE=1).

   A thread stops the game thread 1000 times a second, reads where it is executing and
   counts the sample against the module there (the port's exe, d3d10warp.dll, ntdll.dll
   ...) and, inside the exe, against its 4 KB page. Every 5 seconds the top modules and
   exe pages are written to the log, with the share of samples. Pages map to functions
   through the linker's map or "llvm-nm -n LethalAllianceNative.exe". */
#include "kernel.h"
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <dbghelp.h>

typedef BOOL (WINAPI *SymInitFn)(HANDLE, PCSTR, BOOL);
typedef BOOL (WINAPI *SymFromAddrFn)(HANDLE, DWORD64, PDWORD64, PSYMBOL_INFO);
static SymFromAddrFn g_symfrom;
/* "name+0x12" for an address in the exe, from its .pdb */
static const char *sym_name(u64 off, char *buf, size_t cap)
{
    static int tried;
    if (!tried) {
        tried = 1;
        HMODULE d = LoadLibraryA("dbghelp.dll");
        SymInitFn init = d ? (SymInitFn)GetProcAddress(d, "SymInitialize") : NULL;
        if (init && init(GetCurrentProcess(), NULL, TRUE)) g_symfrom = (SymFromAddrFn)GetProcAddress(d, "SymFromAddr");
    }
    snprintf(buf, cap, "+%llX", (unsigned long long)off);
    if (!g_symfrom) return buf;
    union { SYMBOL_INFO si; char b[sizeof(SYMBOL_INFO) + 128]; } u;
    memset(&u, 0, sizeof u); u.si.SizeOfStruct = sizeof(SYMBOL_INFO); u.si.MaxNameLen = 127;
    DWORD64 disp = 0;
    if (g_symfrom(GetCurrentProcess(), (DWORD64)(uintptr_t)GetModuleHandleA(NULL) + off, &disp, &u.si)) snprintf(buf, cap, "%s+%llX", u.si.Name, (unsigned long long)disp);
    return buf;
}

#define NMOD 32
#define NPAGE 8192
static struct { HMODULE m; char name[40]; u32 n; } g_mod[NMOD];
static int g_nmod;
static u32 g_page[NPAGE];
static u32 g_total, g_other;
static HANDLE g_target;
#define NCALL 512
static struct { u64 off; u32 n; } g_call[NCALL];
static int g_ncall;
static void add_caller(u64 off)
{
    for (int i = 0; i < g_ncall; i++) if (g_call[i].off == off) { g_call[i].n++; return; }
    if (g_ncall < NCALL) { g_call[g_ncall].off = off; g_call[g_ncall].n = 1; g_ncall++; }
}

static void add_sample(DWORD64 ip)
{
    HMODULE m = NULL;
    g_total++;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)(uintptr_t)ip, &m) || !m) { g_other++; return; }
    if (m == GetModuleHandleA(NULL)) {
        u64 page = (ip - (DWORD64)(uintptr_t)m) >> 12;
        if (page < NPAGE) g_page[page]++;
    }
    for (int i = 0; i < g_nmod; i++) if (g_mod[i].m == m) { g_mod[i].n++; return; }
    if (g_nmod < NMOD) {
        char path[MAX_PATH]; GetModuleFileNameA(m, path, sizeof path);
        const char *b = strrchr(path, '\\'); b = b ? b + 1 : path;
        g_mod[g_nmod].m = m; snprintf(g_mod[g_nmod].name, sizeof g_mod[g_nmod].name, "%s", b); g_mod[g_nmod].n = 1; g_nmod++;
    } else g_other++;
}

void prof_readback_report(void);
static void report(void)
{
    prof_readback_report();
    if (!g_total) return;
    char line[4096]; int n = snprintf(line, sizeof line, "profile (%u samples):", g_total);
    for (int k = 0; k < 8; k++) {
        int best = -1;
        for (int i = 0; i < g_nmod; i++) if (g_mod[i].n && (best < 0 || g_mod[i].n > g_mod[best].n)) best = i;
        if (best < 0) break;
        n += snprintf(line + n, sizeof line - n, " %s %.1f%%", g_mod[best].name, 100.0 * g_mod[best].n / g_total);
        g_mod[best].n = 0;
    }
    rt_log("%s", line);
    n = snprintf(line, sizeof line, "profile, exe pages:");
    for (int k = 0; k < 12; k++) {
        int best = -1;
        for (int i = 0; i < NPAGE; i++) if (g_page[i] && (best < 0 || g_page[i] > g_page[best])) best = i;
        if (best < 0) break;
        n += snprintf(line + n, sizeof line - n, " +%X %.1f%%", best << 12, 100.0 * g_page[best] / g_total);
        g_page[best] = 0;
    }
    rt_log("%s", line);
    n = snprintf(line, sizeof line, "profile, exe return addresses:");
    for (int k = 0; k < 16; k++) {
        int best = -1;
        for (int i = 0; i < g_ncall; i++) if (g_call[i].n && (best < 0 || g_call[i].n > g_call[best].n)) best = i;
        if (best < 0) break;
        char nm[160];
        n += snprintf(line + n, sizeof line - n, " %s %.1f%%", sym_name(g_call[best].off, nm, sizeof nm), 100.0 * g_call[best].n / g_total);
        g_call[best].n = 0;
    }
    rt_log("%s", line);
    g_ncall = 0;
    for (int i = 0; i < g_nmod; i++) g_mod[i].n = 0;
    memset(g_page, 0, sizeof g_page);
    g_total = g_other = 0;
}

static DWORD WINAPI prof_thread(void *arg)
{
    (void)arg;
    timeBeginPeriod(1);
    DWORD last = GetTickCount();
    for (;;) {
        Sleep(1);
        if (SuspendThread(g_target) == (DWORD)-1) return 0;
        CONTEXT c; c.ContextFlags = CONTEXT_CONTROL;
        c.ContextFlags = CONTEXT_FULL;
        if (GetThreadContext(g_target, &c)) {
            add_sample(c.Rip);
            /* the first return address inside the exe: which of our functions led here */
            HMODULE exe = GetModuleHandleA(NULL);
            CONTEXT u = c;
            for (int d = 0; d < 24; d++) {
                HMODULE m = NULL;
                GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)(uintptr_t)u.Rip, &m);
                if (m == exe) { u64 off = u.Rip - (DWORD64)(uintptr_t)exe; add_caller(off); break; }
                DWORD64 base; PRUNTIME_FUNCTION f = RtlLookupFunctionEntry(u.Rip, &base, NULL);
                if (!f) { u.Rip = *(DWORD64 *)(uintptr_t)u.Rsp; u.Rsp += 8; }
                else { void *hd; DWORD64 est; RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, u.Rip, f, &u, &hd, &est, NULL); }
                if (!u.Rip) break;
            }
        }
        ResumeThread(g_target);
        if (GetTickCount() - last >= 5000) { report(); last = GetTickCount(); }
    }
}

/* Called on the game thread (the one that draws). */
void prof_start(void)
{
    if (!getenv("NATIVE_PROFILE") || g_target) return;
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_target, 0, FALSE, DUPLICATE_SAME_ACCESS);
    CreateThread(NULL, 0, prof_thread, NULL, 0, NULL);
    rt_log("profile: sampling the game thread");
}

/* read-backs of render targets, by caller and target (logged with the profile) */
static struct { void *who; u32 addr; int fmt; u32 n; } g_rb[64];
static int g_nrb;
void prof_readback(void *who, u32 addr, int fmt)
{
    if (!g_target) return;
    for (int i = 0; i < g_nrb; i++) if (g_rb[i].who == who && g_rb[i].addr == addr && g_rb[i].fmt == fmt) { g_rb[i].n++; return; }
    if (g_nrb < 64) { g_rb[g_nrb].who = who; g_rb[g_nrb].addr = addr; g_rb[g_nrb].fmt = fmt; g_rb[g_nrb].n = 1; g_nrb++; }
}
void prof_readback_report(void)
{
    char line[2048]; int n = snprintf(line, sizeof line, "profile, read-backs (caller target format count):");
    for (int i = 0; i < g_nrb; i++)
        n += snprintf(line + n, sizeof line - n, " [+%llX %08X f%d %u]", (unsigned long long)((uintptr_t)g_rb[i].who - (uintptr_t)GetModuleHandleA(NULL)), g_rb[i].addr, g_rb[i].fmt, g_rb[i].n);
    rt_log("%s", line);
    g_nrb = 0;
}
