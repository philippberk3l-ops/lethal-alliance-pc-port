/* kernel.c - the PSP kernel's threads, waiting, time and memory.

   Every PSP thread runs on its own Windows fiber with its own CPU context, so
   a thread that blocks inside a system call simply switches fibers; its C
   stack (the translated game code) stays exactly where it was. Like the PSP,
   the highest-priority ready thread runs until it blocks or a higher-priority
   thread wakes up. */
#include "rt.h"
#include "kernel.h"
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

Thread *g_cur;
static void *g_sched_fiber;
static Thread *g_threads[MAX_THREADS];
static int g_nthreads;
static u64 g_seq;
static int g_need_resched;
static int g_quit;
u32 g_vcount;
static u64 g_next_vblank;
#define VBLANK_US 16683

/* ------------------------------------------------------------------ objects */

static KObj g_objs[MAX_OBJS];

u32 kobj_new(int type, void *p, const char *name)
{
    for (int i = 1; i < MAX_OBJS; i++) {
        if (!g_objs[i].type) {
            g_objs[i].type = type;
            g_objs[i].p = p;
            snprintf(g_objs[i].name, sizeof g_objs[i].name, "%s", name ? name : "");
            return OBJ_BASE + i;
        }
    }
    rt_fatal("too many kernel objects");
    return 0;
}

void *kobj_get(u32 uid, int type)
{
    u32 i = uid - OBJ_BASE;
    if (i >= MAX_OBJS || g_objs[i].type != type) return NULL;
    return g_objs[i].p;
}

const char *kobj_name(u32 uid)
{
    u32 i = uid - OBJ_BASE;
    return i < MAX_OBJS ? g_objs[i].name : "?";
}

void kobj_free(u32 uid)
{
    u32 i = uid - OBJ_BASE;
    if (i < MAX_OBJS) { g_objs[i].type = 0; g_objs[i].p = NULL; }
}

/* ------------------------------------------------------------------ time */

static LARGE_INTEGER g_qpf, g_qp0;

extern u64 g_vb_early;
u64 g_perf_ge, g_perf_check, g_perf_present, g_perf_idle, g_perf_sas;
u32 g_perf_flips;
u64 g_perf_pixels, g_perf_prims;

static void perf_report(void)
{
    static u64 t0, vb0;
    static u64 vblanks;
    u64 now = now_us();
    vblanks++;
    if (!t0) { t0 = now; return; }
    if (now - t0 < 5000000) return;
    double sec = (now - t0) / 1e6;
    u64 other = (now - t0) - g_perf_ge - g_perf_present - g_perf_idle - g_perf_sas;
    { extern u64 g_perf_flushes, g_perf_flush_us, g_perf_jobs;
      rt_log("perf: %.1f Mpixels/s, %.0f draws/s, %.0f flushes/s (%.0f jobs each), drawing %.0f ms/s", g_perf_pixels / sec / 1e6, g_perf_prims / sec,
             g_perf_flushes / sec, g_perf_flushes ? (double)g_perf_jobs / g_perf_flushes : 0, g_perf_flush_us / sec / 1000);
      g_perf_pixels = g_perf_prims = 0; g_perf_flushes = g_perf_flush_us = g_perf_jobs = 0;
      { extern u64 g_flush_why[64]; char b[256] = ""; int o = 0; for (int i = 0; i < 64; i++) if (g_flush_why[i]) { o += snprintf(b + o, sizeof b - o, " %d:%llu", i, (unsigned long long)g_flush_why[i]); g_flush_why[i] = 0; } rt_log("flush reasons:%s", b); }
      { extern u64 g_perf_tex_us, g_perf_vtx_us, g_tex_fast, g_tex_hash, g_tex_hashbytes, g_tex_decode, g_tex_decodepx; rt_log("GE prep: textures %.0f ms/s, vertices %.0f ms/s | tex/s: %.0f quick, %.0f hashed (%.1f MB), %.0f decoded (%.1f Mpx)", g_perf_tex_us / sec / 1000, g_perf_vtx_us / sec / 1000, g_tex_fast / sec, g_tex_hash / sec, g_tex_hashbytes / sec / 1e6, g_tex_decode / sec, g_tex_decodepx / sec / 1e6); g_perf_tex_us = g_perf_vtx_us = 0; g_tex_fast = g_tex_hash = g_tex_hashbytes = g_tex_decode = g_tex_decodepx = 0; } }
    { extern void gd_area_report(double); gd_area_report(sec); }
    { extern u64 g_gd_presents, g_gd_snaps, g_gd_batches, g_gd_zout, g_gd_present_us, g_gd_fastclears; rt_log("draw: %.0f fast clears/s, %.0f batches/s, %.0f target copies/s, %.0f vertices outside the depth range/s, window handover %.0f ms/s (%.0f pictures/s)", g_gd_fastclears / sec, g_gd_batches / sec, g_gd_snaps / sec, g_gd_zout / sec, g_gd_present_us / 1000.0 / sec, g_gd_presents / sec); g_gd_presents = 0; g_gd_snaps = g_gd_batches = g_gd_zout = g_gd_present_us = g_gd_fastclears = 0; }
    { extern u64 g_perf_down_us, g_perf_downs, g_perf_newrt_us, g_perf_newrts, g_perf_submit_us, g_range_culled;
      rt_log("GE time: submit %.0f ms/s, read back %.0f ms/s (%.0f/s), new targets %.0f ms/s (%.0f/s), %.0f triangles/s outside the PSP drawing range skipped", g_perf_submit_us / 1000.0 / sec, g_perf_down_us / 1000.0 / sec, g_perf_downs / sec, g_perf_newrt_us / 1000.0 / sec, g_perf_newrts / sec, g_range_culled / sec);
      g_perf_down_us = g_perf_downs = g_perf_newrt_us = g_perf_newrts = g_perf_submit_us = g_range_culled = 0; }
    { extern u64 g_snd_blocks; extern int g_snd_peak; extern u32 g_snd_gaps; rt_log("sound: %.0f blocks/s, loudest %d, %u gaps", g_snd_blocks / sec, g_snd_peak, g_snd_gaps); g_snd_blocks = 0; g_snd_peak = 0; g_snd_gaps = 0; }
    rt_log("perf: %.0f vblank/s (%.0f caught up), %.0f game frames/s | per second: GE %.0f ms (VRAM checks %.0f), present %.0f ms, sas %.0f ms, idle %.0f ms, game code+rest %.0f ms",
           (vblanks - vb0) / sec, g_vb_early / sec, g_perf_flips / sec, g_perf_ge / sec / 1000, g_perf_check / sec / 1000,
           g_perf_present / sec / 1000, g_perf_sas / sec / 1000, g_perf_idle / sec / 1000, other / sec / 1000);
    {   /* processor time of all threads: unlike frames per second it hardly depends on what else the PC does */
        static u64 cpu0; FILETIME ft[4];
        if (GetProcessTimes(GetCurrentProcess(), &ft[0], &ft[1], &ft[2], &ft[3])) {
            u64 cpu = (((u64)ft[2].dwHighDateTime << 32 | ft[2].dwLowDateTime) + ((u64)ft[3].dwHighDateTime << 32 | ft[3].dwLowDateTime)) / 10;
            rt_log("processor: %.1f ms a frame", g_perf_flips ? (cpu - cpu0) / 1000.0 / (double)g_perf_flips : 0.0);
            cpu0 = cpu;
        }
    }
    t0 = now; vb0 = vblanks;
    { void idle_why_report(void); idle_why_report(); }
    g_perf_ge = g_perf_check = g_perf_present = g_perf_idle = g_perf_sas = 0; g_perf_flips = 0; g_vb_early = 0;
}

u64 now_us(void)
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return (u64)((t.QuadPart - g_qp0.QuadPart) * 1000000 / g_qpf.QuadPart);
}

/* ------------------------------------------------------------------ guest memory (SysMem) */

typedef struct Block { u32 addr, size; u32 uid; char name[32]; struct Block *next; } Block;
static Block *g_blocks;              /* sorted by address */
static u32 g_user_lo, g_user_hi;

static u32 mem_alloc(u32 size, int type, u32 want, const char *name)
{
    size = (size + 255) & ~255u;
    u32 best = 0;
    if (type == 2) {                 /* at a given address */
        best = want & ADDR_MASK;
        for (Block *b = g_blocks; b; b = b->next)
            if (best < b->addr + b->size && b->addr < best + size) return 0;
        if (best < g_user_lo || best + size > g_user_hi) return 0;
    } else {
        u32 prev_end = g_user_lo;
        Block *b = g_blocks;
        for (;;) {
            u32 gap_end = b ? b->addr : g_user_hi;
            if (gap_end >= prev_end + size) {
                if (type == 1) best = gap_end - size;          /* high: keep the last fit */
                else { best = prev_end; break; }
            }
            if (!b) break;
            prev_end = b->addr + b->size;
            b = b->next;
        }
        if (!best) return 0;
    }
    Block *nb = calloc(1, sizeof *nb);
    nb->addr = best; nb->size = size;
    snprintf(nb->name, sizeof nb->name, "%s", name ? name : "");
    Block **pp = &g_blocks;
    while (*pp && (*pp)->addr < best) pp = &(*pp)->next;
    nb->next = *pp; *pp = nb;
    nb->uid = kobj_new(K_MEMBLOCK, nb, name);
    return nb->uid;
}

static void mem_free(u32 uid)
{
    Block *b = kobj_get(uid, K_MEMBLOCK);
    if (!b) return;
    for (Block **pp = &g_blocks; *pp; pp = &(*pp)->next)
        if (*pp == b) { *pp = b->next; break; }
    kobj_free(uid);
    free(b);
}

u32 kalloc_user(u32 size, int high, const char *what)
{
    u32 uid = mem_alloc(size, high ? 1 : 0, 0, what);
    if (!uid) rt_fatal("out of guest memory allocating %u bytes for %s", size, what);
    return ((Block *)kobj_get(uid, K_MEMBLOCK))->addr;
}

static u32 mem_max_free(void)
{
    u32 best = 0, prev_end = g_user_lo;
    for (Block *b = g_blocks;; b = b->next) {
        u32 gap_end = b ? b->addr : g_user_hi;
        if (gap_end > prev_end && gap_end - prev_end > best) best = gap_end - prev_end;
        if (!b) break;
        prev_end = b->addr + b->size;
    }
    return best;
}

/* ------------------------------------------------------------------ threads */

CPU *cur_cpu(void) { return &g_cur->cpu; }
CPU *cur_cpu_or_null(void) { return g_cur ? &g_cur->cpu : NULL; }

static Thread *thread_of(u32 uid)
{
    if (uid == 0) return g_cur;
    return kobj_get(uid, K_THREAD);
}

static void make_ready(Thread *t, int front)
{
    t->status = T_READY;
    t->seq = front ? 0 : ++g_seq;
    if (g_cur && t != g_cur && t->prio < g_cur->prio) g_need_resched = 1;
}

static void to_scheduler(void)
{
    Thread *me = g_cur;
    SwitchToFiber(g_sched_fiber);
    g_cur = me;
}

static void WINAPI thread_fiber(void *arg)
{
    Thread *t = arg;
    for (;;) {
        g_cur = t;
        t->cpu.r[31] = 0;
        run_guest(&t->cpu, t->entry);
        thread_exit(t, t->cpu.r[2], 0);
    }
}

Thread *thread_create(const char *name, u32 entry, int prio, u32 stack_size, u32 attr, u32 gp)
{
    Thread *t = calloc(1, sizeof *t);
    snprintf(t->name, sizeof t->name, "%s", name);
    t->entry = entry; t->prio = t->init_prio = prio; t->attr = attr; t->gp = gp;
    t->stack_size = (stack_size + 0xFF) & ~0xFFu;
    if (t->stack_size < 0x1000) t->stack_size = 0x1000;
    t->stack_block = mem_alloc(t->stack_size, 1, 0, name);
    if (!t->stack_block) { free(t); return NULL; }
    t->stack_addr = ((Block *)kobj_get(t->stack_block, K_MEMBLOCK))->addr;
    memset(PTR(t->stack_addr), 0xFF, t->stack_size);
    t->status = T_DORMANT;
    t->uid = kobj_new(K_THREAD, t, name);
    t->cpu.thread = t;
    for (int i = 0; i < MAX_THREADS; i++)
        if (!g_threads[i]) { g_threads[i] = t; if (i >= g_nthreads) g_nthreads = i + 1; break; }
    return t;
}

void thread_start(Thread *t, u32 argsize, u32 argp)
{
    CPU *c = &t->cpu;
    memset(c->r, 0, sizeof c->r);
    /* The top 0x100 bytes of the stack are the thread's context block; k0 points at it
       for the thread's whole life and games keep their own per-thread data there. */
    u32 k0 = t->stack_addr + t->stack_size - 0x100;
    memset(PTR(k0), 0, 0x100);
    SW(k0 + 0xC0, t->uid);
    SW(k0 + 0xC8, t->stack_addr);
    SW(k0 + 0xF8, 0xFFFFFFFFu);
    SW(k0 + 0xFC, 0xFFFFFFFFu);
    u32 sp = k0;
    /* The kernel copies the argument block just below it. */
    if (argp && argsize) {
        sp -= (argsize + 15) & ~15u;
        memmove(PTR(sp), PTR(argp), argsize);
        c->r[5] = sp;
    }
    c->r[4] = argsize;
    c->r[29] = sp - 64;
    c->r[28] = t->gp;
    c->r[26] = k0;                                   /* k0 is register 26 (k1 is 27) */
    c->fcr31 = 0;
    t->exit_status = ERR_DORMANT;
    if (t->fiber) { t->dead_fiber = t->fiber; }
    t->fiber = CreateFiberEx(64 * 1024, 16 * 1024 * 1024, 0, thread_fiber, t);
    if (!t->fiber) rt_fatal("could not create a fiber for thread %s", t->name);
    make_ready(t, 0);
}

static void wake_end_waiters(Thread *t)
{
    for (int i = 0; i < g_nthreads; i++) {
        Thread *w = g_threads[i];
        if (w && w->status == T_WAIT && w->wait_type == W_THREADEND && w->wait_id == t->uid)
            thread_wake(w, t->exit_status);
    }
}

static void thread_free(Thread *t)
{
    for (int i = 0; i < g_nthreads; i++)
        if (g_threads[i] == t) g_threads[i] = NULL;
    mem_free(t->stack_block);
    kobj_free(t->uid);
    t->deleted = 1;
}

void thread_exit(Thread *t, u32 status, int del)
{
    t->exit_status = status;
    t->status = T_DORMANT;
    wake_end_waiters(t);
    if (g_set.log_hle) rt_log("thread %s exits (%X)%s", t->name, status, del ? " and is deleted" : "");
    if (del) thread_free(t);
    t->dead_fiber = t->fiber;
    t->fiber = NULL;
    if (t == g_cur) {
        SwitchToFiber(g_sched_fiber);
        rt_fatal("a finished thread was resumed");
    }
    if (t->dead_fiber) { DeleteFiber(t->dead_fiber); t->dead_fiber = NULL; }
    if (del) free(t);
}

u32 thread_wait(int type, u32 id, u64 timeout_us, int cb)
{
    {   /* NATIVE_WAIT_TRACE=SECONDS: every wait of the main thread for a while (finding lost time) */
        static double at = -1; static int left = 90; static u64 last;
        if (at < 0) { const char *e = getenv("NATIVE_WAIT_TRACE"); at = e ? atof(e) : 0; }
        if (at > 0 && left > 0 && now_us() > (u64)(at * 1e6) && !strcmp(g_cur->name, "user_main")) {
            u64 n = now_us(); left--;
            rt_log("wait: +%.1f ms, type %d, timeout %.1f ms, called from %08X, vblanks %u", (n - last) / 1000.0, type, timeout_us / 1000.0, g_cur->cpu.r[31], g_vcount); last = n;
        }
    }
    Thread *t = g_cur;
    u64 deadline = timeout_us ? now_us() + timeout_us : 0;
    for (;;) {
        if (cb) run_callbacks();
        t->status = T_WAIT;
        t->wait_type = type;
        t->wait_id = id;
        t->wake_at = deadline;
        t->wait_cb = cb;
        t->wait_result = 0;
        to_scheduler();
        if (t->wait_result != WAKE_FOR_CALLBACK) break;
    }
    t->wait_type = 0;
    return t->wait_result;
}

void thread_wake(Thread *t, u32 result)
{
    if (t->status != T_WAIT) return;
    t->wait_result = result;
    make_ready(t, 0);
}

void thread_yield(void)
{
    make_ready(g_cur, 0);
    to_scheduler();
}

void reschedule(void)
{
    if (!g_need_resched || !g_cur) return;
    g_need_resched = 0;
    for (int i = 0; i < g_nthreads; i++) {
        Thread *t = g_threads[i];
        if (t && t->status == T_READY && !t->suspended && t->prio < g_cur->prio) {
            make_ready(g_cur, 1);
            to_scheduler();
            return;
        }
    }
}

static Thread *pick_ready(void)
{
    Thread *best = NULL;
    for (int i = 0; i < g_nthreads; i++) {
        Thread *t = g_threads[i];
        if (!t || t->status != T_READY || t->suspended) continue;
        if (!best || t->prio < best->prio || (t->prio == best->prio && t->seq < best->seq)) best = t;
    }
    return best;
}

/* ------------------------------------------------------------------ callbacks */

typedef struct { u32 func, arg, owner, count, notify_arg; } Callback;

u32 callback_create(const char *name, u32 func, u32 arg)
{
    Callback *cb = calloc(1, sizeof *cb);
    cb->func = func; cb->arg = arg; cb->owner = g_cur ? g_cur->uid : 0;
    return kobj_new(K_CALLBACK, cb, name);
}

void callback_delete(u32 uid)
{
    Callback *cb = kobj_get(uid, K_CALLBACK);
    if (cb) { free(cb); kobj_free(uid); }
}

void notify_callback(u32 uid, u32 arg)
{
    Callback *cb = kobj_get(uid, K_CALLBACK);
    if (!cb) return;
    cb->count++;
    cb->notify_arg = arg;
    Thread *t = kobj_get(cb->owner, K_THREAD);
    if (t && t->status == T_WAIT && t->wait_cb)
        thread_wake(t, WAKE_FOR_CALLBACK);
}

int run_callbacks(void)
{
    int ran = 0;
    for (int i = 1; i < MAX_OBJS; i++) {
        if (g_objs[i].type != K_CALLBACK) continue;
        Callback *cb = g_objs[i].p;
        if (cb->owner != g_cur->uid || !cb->count) continue;
        u32 n = cb->count, a = cb->notify_arg;
        cb->count = 0; cb->notify_arg = 0;
        u32 r = guest_call(&g_cur->cpu, cb->func, n, a, cb->arg, 0);
        ran = 1;
        if (r) callback_delete(OBJ_BASE + i);
    }
    return ran;
}

/* ------------------------------------------------------------------ vblank and timed events */

static int g_vb_missed;      /* refreshes that passed while nobody waited for one (see vblank_wait) */

static void on_vblank(void)
{
    g_vcount++;
    int waited = 0;
    for (int i = 0; i < g_nthreads; i++) {
        Thread *t = g_threads[i];
        if (t && t->status == T_WAIT && t->wait_type == W_VBLANK) {
            thread_wake(t, 0);
            waited = 1;
        }
    }
    if (waited) g_vb_missed = 0; else if (g_vb_missed < 2) g_vb_missed++;
    display_vblank();
    perf_report();
}

/* a thread that would get to run if t waits */
static int others_ready(const Thread *t)
{
    for (int i = 0; i < g_nthreads; i++) {
        const Thread *o = g_threads[i];
        if (o && o != t && o->status == T_READY && !o->suspended && o->prio >= t->prio) return 1;
    }
    return 0;
}

/* A read from the disc takes time on a PSP, and the threads below the reading one run meanwhile. Games
   count on it: this one starts its movie reading thread and only then sets the number of bytes read to 0.
   With reads that take no time, the first read came before that 0, the count never reached the movie's
   size, and the screen stayed black after the last picture. The wait ends only after another thread has
   run, however late the PC is; when no thread is ready there is no wait, so loading stays fast. */
void thread_let_others(u32 us)
{
    if (!g_cur || !others_ready(g_cur)) return;
    g_cur->behind = 1;
    thread_wait(W_DELAY, 0, us, 0);
    if (g_cur->behind) g_cur->behind = 0;
}

static u64 time_events(void)
{
    u64 now = now_us(), next = g_next_vblank;
    while (now >= g_next_vblank) {
        on_vblank();
        g_next_vblank += VBLANK_US;
        if (now > g_next_vblank + 10 * VBLANK_US) g_next_vblank = now + VBLANK_US;   /* fell far behind */
        next = g_next_vblank;
    }
    for (int i = 0; i < g_nthreads; i++) {
        Thread *t = g_threads[i];
        if (!t || t->status != T_WAIT || !t->wake_at) continue;
        if (t->behind) { if (others_ready(t)) continue; t->behind = 0; }
        if (now >= t->wake_at) {
            u32 r = t->wait_type == W_DELAY ? 0 : ERR_WAIT_TIMEOUT;
            t->wake_at = 0;
            thread_wake(t, r);
            wait_timed_out(t);
        } else if (t->wake_at < next) next = t->wake_at;
    }
    u64 a = audio_next_event(now);
    if (a && a < next) next = a;
    return next;
}

/* Called around every system call so time keeps moving while a thread runs
   without blocking. */
void kernel_tick(void)
{
    static u64 last;
    u64 now = now_us();
    if (now - last < 500) { reschedule(); return; }
    last = now;
    time_events();
    reschedule();
}

/* Catch-up: the game waits for two refreshes (vblanks) a frame, one in the pad read and one after
   showing its picture, which holds it at 30 frames a second. A refresh that already passed while the
   game was still busy counts for the next wait: waiting for yet another one only loses time (about
   20 ms a frame). A frame ready within two refreshes waits as before, so 30 stays the limit, and the
   refreshes themselves always come at the PSP's 60 a second. */
u64 g_vb_early;

void vblank_wait(int cb)
{
    static int off = -1; if (off < 0) off = getenv("NATIVE_NO_CATCHUP") != NULL;
    if (!off && g_vb_missed > 0) {
        g_vb_missed--;
        g_vb_early++;
        display_vblank();                               /* a new picture is shown now, not at the next tick */
        if (cb) run_callbacks();
        reschedule();
        return;
    }
    thread_wait(W_VBLANK, 0, 0, cb);
}

/* ------------------------------------------------------------------ the scheduler */

void kernel_quit(void) { rt_log("kernel: quit requested"); g_quit = 1; if (g_cur) to_scheduler(); }

/* Sleeping until the next event (a vblank, a thread's timeout, sound). Sleep() wakes on Windows' timer
   tick, which is 15.6 ms unless the 1 ms request is honoured, and Windows 11 ignores that request for
   windows it thinks are in the background: 80% of the idle time was sleeping past the event, so the
   game missed vblanks it was ready for. A high-resolution waitable timer wakes on time either way. */
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
static void idle_sleep(u64 us)
{
    static HANDLE timer; static int tried;
    if (!tried) {
        tried = 1;
        if (!getenv("NATIVE_PLAIN_SLEEP"))
            timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        rt_log("idle: %s", timer ? "high-resolution timer" : "Sleep()");
    }
    if (us < 200) { SwitchToThread(); return; }
    if (timer) {
        LARGE_INTEGER due; due.QuadPart = -(LONGLONG)((us - 100) * 10);    /* relative, in 100 ns; wake a little early */
        if (SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE)) { WaitForSingleObject(timer, 20); return; }
    }
    Sleep((DWORD)(us / 1000));
}

/* NATIVE_IDLE_WHY: while nothing can run, what the threads are waiting for (each second, in native_log.txt) */
static int g_idle_why_on = -1;
static struct { const Thread *t; int type; u64 us; } g_iw[32];
static u64 g_iw_over;
static void idle_why_add(u64 slept, u64 wanted)
{
    if (slept > wanted) g_iw_over += slept - wanted;
    for (int i = 0; i < g_nthreads; i++) {
        Thread *t = g_threads[i];
        if (!t || t->status != T_WAIT) continue;
        for (int j = 0; j < 32; j++)
            if ((g_iw[j].t == t && g_iw[j].type == t->wait_type) || !g_iw[j].t) { g_iw[j].t = t; g_iw[j].type = t->wait_type; g_iw[j].us += slept; break; }
    }
}
void idle_why_report(void)
{
    if (g_idle_why_on <= 0) return;
    rt_log("idle: slept past the next event %llu ms", (unsigned long long)(g_iw_over / 1000));
    for (int j = 0; j < 32 && g_iw[j].t; j++)
        if (g_iw[j].us > 20000) rt_log("   idle %4llu ms: thread %-24s prio %2X waits %d on %X", (unsigned long long)(g_iw[j].us / 1000),
                                       g_iw[j].t->name, g_iw[j].t->prio, g_iw[j].type, g_iw[j].t->wait_id);
    memset(g_iw, 0, sizeof g_iw); g_iw_over = 0;
}

void kernel_run(void)
{
    if (g_idle_why_on < 0) g_idle_why_on = getenv("NATIVE_IDLE_WHY") != NULL;
    while (!g_quit) {
        u64 next = time_events();
        Thread *t = pick_ready();
        if (t) {
            for (int i = 0; i < g_nthreads; i++)
                if (g_threads[i] && g_threads[i]->behind && g_threads[i] != t && t->prio >= g_threads[i]->prio) g_threads[i]->behind = 0;
            g_cur = t;
            t->status = T_RUNNING;
            SwitchToFiber(t->fiber);
            /* back in the scheduler: free the fibers of finished threads */
            if (t->dead_fiber) { DeleteFiber(t->dead_fiber); t->dead_fiber = NULL; if (t->deleted) free(t); }
            g_cur = NULL;
            g_need_resched = 0;
            if (video_closed()) break;
            continue;
        }
        video_pump();
        if (video_closed()) break;
        u64 now = now_us();
        if (next > now) {
            u64 us = next - now;
            if (us > 10000) us = 10000;
            u64 s0 = now_us();
            idle_sleep(us);
            u64 slept = now_us() - s0;
            g_perf_idle += slept;
            if (g_idle_why_on) idle_why_add(slept, next - now);
        }
    }
}

void kernel_dump_threads(void)
{
    static const char *st[] = {"?", "running", "ready", "?", "waiting", "?", "?", "?", "suspended",
                               "?", "?", "?", "?", "?", "?", "?", "dormant"};
    for (int i = 0; i < g_nthreads; i++) {
        Thread *t = g_threads[i];
        if (!t) continue;
        rt_log("  thread %-24s uid %X prio %2X %s wait %d on %X  pc~ra %08X sp %08X%s", t->name, t->uid, t->prio,
               t->status <= 16 ? st[t->status] : "?", t->wait_type, t->wait_id, t->cpu.r[31], t->cpu.r[29],
               t == g_cur ? "  <- current" : "");
    }
}

/* ------------------------------------------------------------------ start-up */

void kernel_init(const ModuleDesc *m, int argc, char **argv)
{
    QueryPerformanceFrequency(&g_qpf);
    QueryPerformanceCounter(&g_qp0);
    g_next_vblank = VBLANK_US;
    g_user_lo = 0x08800000u;
    g_user_hi = 0x0A000000u;
    /* The game's own image occupies the start of user memory. */
    Block *img = calloc(1, sizeof *img);
    img->addr = g_user_lo;
    img->size = ((m->base + m->memsz + 0xFFFF) & ~0xFFFFu) - g_user_lo;
    snprintf(img->name, sizeof img->name, "%s", m->module_name);
    img->uid = kobj_new(K_MEMBLOCK, img, m->module_name);
    g_blocks = img;
    g_module_uid = kobj_new(K_MODULE, (void *)m, m->module_name);
    rt_log("user memory free after loading: %u KB", mem_max_free() / 1024);

    g_sched_fiber = ConvertThreadToFiber(NULL);
    hle_kernel_init();
    ge_init();

    /* Start the game the way the PSP's loader does: a "user_main" thread runs
       the module's entry with the program path and options as its argument. */
    Thread *t = thread_create("user_main", m->entry, 0x20, 0x40000, 0x80000000u, m->gp);
    char args[512];
    int n = snprintf(args, sizeof args, "disc0:/PSP_GAME/USRDIR/SYSTEM/STARWARS_PSP.PRX");
    n++;
    const char *default_game_args(void);
    int loader_prepare(void);
    loader_prepare();
    const char *opts = g_set_args[0] ? g_set_args : default_game_args();
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], "--args") && i + 1 < argc) opts = argv[i + 1];
    n += snprintf(args + n, sizeof args - n, "%s", opts) + 1;
    u32 tmp = t->stack_addr;                       /* copied to the stack top by thread_start */
    memcpy(PTR(tmp), args, n);
    rt_log("starting %s with options \"%s\"", m->module_name, opts);
    thread_start(t, (u32)n, tmp);
}

/* ------------------------------------------------------------------ system calls: threads */

#define A(n) (c->r[4 + (n)])

u32 k_CreateThread(CPU *c)
{
    const char *name = A(0) ? (const char *)PTR(A(0)) : "thread";
    Thread *t = thread_create(name, A(1), (int)A(2), A(3), A(4), c->r[28]);
    if (!t) return ERR_NO_MEMORY;
    if (g_set.log_hle) rt_log("thread %s created: entry %08X prio %X stack %X", name, A(1), A(2), A(3));
    return t->uid;
}

u32 k_StartThread(CPU *c)
{
    Thread *t = kobj_get(A(0), K_THREAD);
    if (!t) return ERR_NOT_FOUND_THREAD;
    if (t->status != T_DORMANT) return ERR_NOT_DORMANT;
    thread_start(t, A(1), A(2));
    return 0;
}

u32 k_ExitThread(CPU *c) { thread_exit(g_cur, A(0), 0); return 0; }
u32 k_ExitDeleteThread(CPU *c) { thread_exit(g_cur, A(0), 1); return 0; }

u32 k_DeleteThread(CPU *c)
{
    Thread *t = kobj_get(A(0), K_THREAD);
    if (!t) return ERR_NOT_FOUND_THREAD;
    if (t->status != T_DORMANT) return ERR_NOT_DORMANT;
    thread_free(t);
    if (t->fiber) DeleteFiber(t->fiber);
    if (t->dead_fiber) DeleteFiber(t->dead_fiber);
    free(t);
    return 0;
}

u32 k_TerminateDeleteThread(CPU *c)
{
    Thread *t = kobj_get(A(0), K_THREAD);
    if (!t) return ERR_NOT_FOUND_THREAD;
    if (t == g_cur) return ERR_INVALID_ARGUMENT;
    t->exit_status = 0x800201ACu;
    t->status = T_DORMANT;
    wake_end_waiters(t);
    thread_free(t);
    if (t->fiber) DeleteFiber(t->fiber);
    if (t->dead_fiber) DeleteFiber(t->dead_fiber);
    free(t);
    return 0;
}

u32 k_WaitThreadEnd(CPU *c)
{
    Thread *t = kobj_get(A(0), K_THREAD);
    if (!t) return ERR_NOT_FOUND_THREAD;
    if (t->status == T_DORMANT) return t->exit_status;
    u32 timeout = A(1) ? LW(A(1)) : 0;
    u32 r = thread_wait(W_THREADEND, t->uid, timeout, 0);
    if (A(1) && r == ERR_WAIT_TIMEOUT) SW(A(1), 0);
    return r;
}

u32 k_DelayThread(CPU *c)
{
    u32 us = A(0) < 200 ? 200 : A(0);       /* the PSP never sleeps less than ~200 us */
    thread_wait(W_DELAY, 0, us, 0);
    return 0;
}

u32 k_DelaySysClockThread(CPU *c)
{
    u64 us = LW(A(0)) | ((u64)LW(A(0) + 4) << 32);
    thread_wait(W_DELAY, 0, us < 200 ? 200 : us, 0);
    return 0;
}

u32 k_GetThreadId(CPU *c) { return g_cur->uid; }

u32 k_RotateThreadReadyQueue(CPU *c) { thread_yield(); return 0; }

u32 k_ChangeThreadPriority(CPU *c)
{
    Thread *t = thread_of(A(0));
    if (!t) return ERR_NOT_FOUND_THREAD;
    t->prio = A(1) ? (int)A(1) : t->prio;
    if (t->status == T_READY && g_cur && t->prio < g_cur->prio) g_need_resched = 1;
    if (t == g_cur) {
        for (int i = 0; i < g_nthreads; i++)
            if (g_threads[i] && g_threads[i]->status == T_READY && g_threads[i]->prio < t->prio) g_need_resched = 1;
    }
    return 0;
}

u32 k_SuspendThread(CPU *c)
{
    Thread *t = thread_of(A(0));
    if (!t || t == g_cur) return ERR_NOT_FOUND_THREAD;
    t->suspended = 1;
    return 0;
}

u32 k_ResumeThread(CPU *c)
{
    Thread *t = thread_of(A(0));
    if (!t) return ERR_NOT_FOUND_THREAD;
    t->suspended = 0;
    if (t->status == T_READY && t->prio < g_cur->prio) g_need_resched = 1;
    return 0;
}

u32 k_ReferThreadStatus(CPU *c)
{
    Thread *t = thread_of(A(0));
    if (!t) return ERR_NOT_FOUND_THREAD;
    u32 p = A(1);
    u32 size = LW(p);
    u8 info[0x68] = {0};
    *(u32 *)(info + 0) = size;
    memcpy(info + 4, t->name, 31);
    *(u32 *)(info + 0x24) = t->attr;
    *(u32 *)(info + 0x28) = t->status | (t->suspended ? T_SUSPEND : 0);
    *(u32 *)(info + 0x2C) = t->entry;
    *(u32 *)(info + 0x30) = t->stack_addr;
    *(u32 *)(info + 0x34) = t->stack_size;
    *(u32 *)(info + 0x38) = t->gp;
    *(u32 *)(info + 0x3C) = t->init_prio;
    *(u32 *)(info + 0x40) = t->prio;
    *(u32 *)(info + 0x44) = t->status == T_WAIT ? t->wait_type : 0;
    *(u32 *)(info + 0x48) = t->wait_id;
    *(u32 *)(info + 0x50) = t->exit_status;
    memcpy(PTR(p), info, size < sizeof info ? size : sizeof info);
    return 0;
}

/* ------------------------------------------------------------------ semaphores */

typedef struct { int count, max; u32 attr; } Sema;

u32 k_CreateSema(CPU *c)
{
    Sema *s = calloc(1, sizeof *s);
    s->attr = A(1); s->count = (int)A(2); s->max = (int)A(3);
    return kobj_new(K_SEMA, s, A(0) ? (const char *)PTR(A(0)) : "sema");
}

static void wake_waiting_for(int type, u32 id);

u32 k_DeleteSema(CPU *c)
{
    if (!kobj_get(A(0), K_SEMA)) return ERR_UNKNOWN_UID;
    for (int i = 0; i < g_nthreads; i++) {
        Thread *t = g_threads[i];
        if (t && t->status == T_WAIT && t->wait_type == W_SEMA && t->wait_id == A(0)) thread_wake(t, ERR_WAIT_DELETE);
    }
    free(kobj_get(A(0), K_SEMA));
    kobj_free(A(0));
    return 0;
}

static void sema_update(u32 uid, Sema *s)
{
    for (;;) {
        Thread *best = NULL;
        for (int i = 0; i < g_nthreads; i++) {
            Thread *t = g_threads[i];
            if (!t || t->status != T_WAIT || t->wait_type != W_SEMA || t->wait_id != uid) continue;
            if (!best || ((s->attr & 0x100) ? t->prio < best->prio : t->wait_seq < best->wait_seq)) best = t;
        }
        if (!best || (int)best->wait_a > s->count) return;
        s->count -= (int)best->wait_a;
        thread_wake(best, 0);
    }
}

u32 k_SignalSema(CPU *c)
{
    Sema *s = kobj_get(A(0), K_SEMA);
    if (!s) return ERR_UNKNOWN_UID;
    if (s->count + (int)A(1) > s->max) return ERR_SEMA_OVF;
    s->count += (int)A(1);
    sema_update(A(0), s);
    return 0;
}

u32 k_WaitSema(CPU *c)
{
    Sema *s = kobj_get(A(0), K_SEMA);
    if (!s) return ERR_UNKNOWN_UID;
    int need = (int)A(1);
    if (need <= 0 || need > s->max) return ERR_INVALID_ARGUMENT;
    if (s->count >= need) { s->count -= need; return 0; }
    u32 timeout = A(2) ? LW(A(2)) : 0;
    g_cur->wait_a = need;
    g_cur->wait_seq = ++g_seq;
    u32 r = thread_wait(W_SEMA, A(0), A(2) ? (timeout ? timeout : 1) : 0, 0);
    if (A(2)) SW(A(2), r == ERR_WAIT_TIMEOUT ? 0 : timeout);
    return r;
}

u32 k_PollSema(CPU *c)
{
    Sema *s = kobj_get(A(0), K_SEMA);
    if (!s) return ERR_UNKNOWN_UID;
    if ((int)A(1) <= 0) return ERR_INVALID_ARGUMENT;
    if (s->count >= (int)A(1)) { s->count -= (int)A(1); return 0; }
    return ERR_SEMA_ZERO;
}

/* ------------------------------------------------------------------ event flags */

typedef struct { u32 attr, init, pattern; } EventFlag;

u32 k_CreateEventFlag(CPU *c)
{
    EventFlag *e = calloc(1, sizeof *e);
    e->attr = A(1); e->init = e->pattern = A(2);
    return kobj_new(K_EVF, e, A(0) ? (const char *)PTR(A(0)) : "evf");
}

u32 k_DeleteEventFlag(CPU *c)
{
    EventFlag *e = kobj_get(A(0), K_EVF);
    if (!e) return ERR_UNKNOWN_UID;
    for (int i = 0; i < g_nthreads; i++) {
        Thread *t = g_threads[i];
        if (t && t->status == T_WAIT && t->wait_type == W_EVF && t->wait_id == A(0)) thread_wake(t, ERR_WAIT_DELETE);
    }
    free(e);
    kobj_free(A(0));
    return 0;
}

static int evf_match(EventFlag *e, u32 bits, u32 mode, u32 out)
{
    int ok = (mode & 1) ? (e->pattern & bits) != 0 : (e->pattern & bits) == bits;
    if (!ok) return 0;
    if (out) SW(out, e->pattern);
    if (mode & 0x10) e->pattern = 0;
    else if (mode & 0x20) e->pattern &= ~bits;
    return 1;
}

u32 k_SetEventFlag(CPU *c)
{
    EventFlag *e = kobj_get(A(0), K_EVF);
    if (!e) return ERR_UNKNOWN_UID;
    e->pattern |= A(1);
    for (int i = 0; i < g_nthreads; i++) {
        Thread *t = g_threads[i];
        if (t && t->status == T_WAIT && t->wait_type == W_EVF && t->wait_id == A(0))
            if (evf_match(e, t->wait_a, t->wait_b, t->wait_c)) thread_wake(t, 0);
    }
    return 0;
}

u32 k_ClearEventFlag(CPU *c)
{
    EventFlag *e = kobj_get(A(0), K_EVF);
    if (!e) return ERR_UNKNOWN_UID;
    e->pattern &= A(1);
    return 0;
}

u32 k_WaitEventFlag(CPU *c)
{
    EventFlag *e = kobj_get(A(0), K_EVF);
    if (!e) return ERR_UNKNOWN_UID;
    if (!A(1)) return ERR_EVF_ILPAT;
    if (evf_match(e, A(1), A(2), A(3))) return 0;
    u32 timeout = A(4) ? LW(A(4)) : 0;
    g_cur->wait_a = A(1); g_cur->wait_b = A(2); g_cur->wait_c = A(3);
    u32 r = thread_wait(W_EVF, A(0), A(4) ? (timeout ? timeout : 1) : 0, 0);
    if (r == ERR_WAIT_TIMEOUT && A(3)) SW(A(3), e->pattern);
    if (A(4)) SW(A(4), r == ERR_WAIT_TIMEOUT ? 0 : timeout);
    return r;
}

u32 k_PollEventFlag(CPU *c)
{
    EventFlag *e = kobj_get(A(0), K_EVF);
    if (!e) return ERR_UNKNOWN_UID;
    if (!A(1)) return ERR_EVF_ILPAT;
    if (evf_match(e, A(1), A(2), A(3))) return 0;
    if (A(3)) SW(A(3), e->pattern);
    return ERR_EVF_COND;
}

u32 k_ReferEventFlagStatus(CPU *c)
{
    EventFlag *e = kobj_get(A(0), K_EVF);
    if (!e) return ERR_UNKNOWN_UID;
    u32 p = A(1);
    int waiting = 0;
    for (int i = 0; i < g_nthreads; i++)
        if (g_threads[i] && g_threads[i]->status == T_WAIT && g_threads[i]->wait_type == W_EVF && g_threads[i]->wait_id == A(0)) waiting++;
    memset(PTR(p + 4), 0, 32);
    strncpy((char *)PTR(p + 4), kobj_name(A(0)), 31);
    SW(p + 36, e->attr); SW(p + 40, e->init); SW(p + 44, e->pattern); SW(p + 48, waiting);
    return 0;
}

/* ------------------------------------------------------------------ mutexes */

typedef struct { u32 attr, owner; int count; } Mutex;

u32 k_CreateMutex(CPU *c)
{
    Mutex *m = calloc(1, sizeof *m);
    m->attr = A(1);
    if (A(2)) { m->owner = g_cur->uid; m->count = (int)A(2); }
    return kobj_new(K_MUTEX, m, A(0) ? (const char *)PTR(A(0)) : "mutex");
}

u32 k_DeleteMutex(CPU *c)
{
    Mutex *m = kobj_get(A(0), K_MUTEX);
    if (!m) return ERR_UNKNOWN_UID;
    for (int i = 0; i < g_nthreads; i++) {
        Thread *t = g_threads[i];
        if (t && t->status == T_WAIT && t->wait_type == W_MUTEX && t->wait_id == A(0)) thread_wake(t, ERR_WAIT_DELETE);
    }
    free(m);
    kobj_free(A(0));
    return 0;
}

u32 k_LockMutex(CPU *c)
{
    Mutex *m = kobj_get(A(0), K_MUTEX);
    if (!m) return ERR_UNKNOWN_UID;
    int n = (int)A(1);
    if (m->count == 0) { m->owner = g_cur->uid; m->count = n; return 0; }
    if (m->owner == g_cur->uid) {
        if (!(m->attr & 0x200)) return 0x800201C7u;   /* not recursive */
        m->count += n;
        return 0;
    }
    u32 timeout = A(2) ? LW(A(2)) : 0;
    g_cur->wait_a = n;
    g_cur->wait_seq = ++g_seq;
    u32 r = thread_wait(W_MUTEX, A(0), A(2) ? (timeout ? timeout : 1) : 0, 0);
    if (A(2)) SW(A(2), r == ERR_WAIT_TIMEOUT ? 0 : timeout);
    return r;
}

u32 k_UnlockMutex(CPU *c)
{
    Mutex *m = kobj_get(A(0), K_MUTEX);
    if (!m) return ERR_UNKNOWN_UID;
    if (m->owner != g_cur->uid || m->count == 0) return ERR_MUTEX_UNLOCKED;
    m->count -= (int)A(1);
    if (m->count > 0) return 0;
    m->count = 0; m->owner = 0;
    Thread *best = NULL;
    for (int i = 0; i < g_nthreads; i++) {
        Thread *t = g_threads[i];
        if (!t || t->status != T_WAIT || t->wait_type != W_MUTEX || t->wait_id != A(0)) continue;
        if (!best || ((m->attr & 0x100) ? t->prio < best->prio : t->wait_seq < best->wait_seq)) best = t;
    }
    if (best) { m->owner = best->uid; m->count = (int)best->wait_a; thread_wake(best, 0); }
    return 0;
}

/* ------------------------------------------------------------------ fixed-size pools */

typedef struct { u32 base, block, count; u8 *used; u32 mem_uid; } Fpl;

u32 k_CreateFpl(CPU *c)
{
    u32 bsize = (A(3) + 3) & ~3u, n = A(4);
    Fpl *f = calloc(1, sizeof *f);
    f->mem_uid = mem_alloc(bsize * n, (A(2) & 0x4000) ? 1 : 0, 0, "fpl");
    if (!f->mem_uid) { free(f); return ERR_NO_MEMORY; }
    f->base = ((Block *)kobj_get(f->mem_uid, K_MEMBLOCK))->addr;
    f->block = bsize; f->count = n;
    f->used = calloc(n, 1);
    return kobj_new(K_FPL, f, A(0) ? (const char *)PTR(A(0)) : "fpl");
}

u32 k_DeleteFpl(CPU *c)
{
    Fpl *f = kobj_get(A(0), K_FPL);
    if (!f) return ERR_UNKNOWN_UID;
    mem_free(f->mem_uid);
    free(f->used); free(f);
    kobj_free(A(0));
    return 0;
}

u32 k_TryAllocateFpl(CPU *c)
{
    Fpl *f = kobj_get(A(0), K_FPL);
    if (!f) return ERR_UNKNOWN_UID;
    for (u32 i = 0; i < f->count; i++)
        if (!f->used[i]) { f->used[i] = 1; SW(A(1), f->base + i * f->block); return 0; }
    return 0x800201B3u;   /* no free block */
}

/* ------------------------------------------------------------------ callbacks and time */

u32 k_CreateCallback(CPU *c) { return callback_create(A(0) ? (const char *)PTR(A(0)) : "cb", A(1), A(2)); }
u32 k_DeleteCallback(CPU *c) { callback_delete(A(0)); return 0; }
u32 k_CheckCallback(CPU *c) { return run_callbacks(); }

u32 k_GetSystemTimeLow(CPU *c) { return (u32)now_us(); }
u32 k_GetSystemTimeWide(CPU *c) { u64 t = now_us(); c->r[3] = (u32)(t >> 32); return (u32)t; }

/* ------------------------------------------------------------------ SysMem */

u32 k_AllocPartitionMemory(CPU *c)
{
    const char *name = A(1) ? (const char *)PTR(A(1)) : "block";
    u32 uid = mem_alloc(A(3), (int)A(2), A(4), name);
    if (g_set.log_hle) rt_log("alloc %s: %X bytes type %d -> %X", name, A(3), A(2), uid ? ((Block *)kobj_get(uid, K_MEMBLOCK))->addr : 0);
    return uid ? uid : ERR_NO_MEMORY;
}

u32 k_FreePartitionMemory(CPU *c) { mem_free(A(0)); return 0; }

u32 k_GetBlockHeadAddr(CPU *c)
{
    Block *b = kobj_get(A(0), K_MEMBLOCK);
    return b ? b->addr : 0;
}

u32 k_MaxFreeMemSize(CPU *c) { return mem_max_free(); }
