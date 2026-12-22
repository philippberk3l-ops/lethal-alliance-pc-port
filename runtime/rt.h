/* rt.h - the runtime's own header (not seen by the translated game code). */
#pragma once
#include "runtime.h"

/* main.c */
extern char g_exe_dir[];
void rt_log(const char *fmt, ...);
void rt_fatal(const char *fmt, ...);
void rt_shutdown(void);
u32  guest_call(CPU *c, u32 func, u32 a0, u32 a1, u32 a2, u32 a3);

/* PSP error codes the runtime returns */
#define ERR_NOT_FOUND_FILE      0x80010002u
#define ERR_BAD_FILE            0x80010009u
#define ERR_INVALID_ARGUMENT    0x80010016u
#define ERR_UNKNOWN_UID         0x800200CBu
#define ERR_NOT_FOUND_THREAD    0x80020198u
#define ERR_NO_MEMORY           0x800200D9u
#define ERR_WAIT_TIMEOUT        0x800201A8u
#define ERR_WAIT_CANCEL         0x800201A9u
#define ERR_WAIT_DELETE         0x800201B5u
#define ERR_SEMA_ZERO           0x800201ADu
#define ERR_SEMA_OVF            0x800201AEu
#define ERR_EVF_COND            0x800201AFu
#define ERR_EVF_MULTI           0x800201B0u
#define ERR_EVF_ILPAT           0x800201B1u
#define ERR_MBOX_NOMSG          0x800201B2u
#define ERR_MUTEX_LOCKED        0x800201C4u
#define ERR_MUTEX_UNLOCKED      0x800201C5u
#define ERR_LWMUTEX_LOCKED      0x800201C4u
#define ERR_LWMUTEX_UNLOCKED    0x800201C5u
#define ERR_DORMANT             0x800201A4u
#define ERR_NOT_DORMANT         0x800201A5u
#define ERR_NET_UNAVAILABLE     0x80410001u

/* kernel.c: threads, waiting, time and kernel objects */
typedef struct Thread Thread;
extern Thread *g_cur;
void kernel_init(const ModuleDesc *m, int argc, char **argv);
void kernel_run(void);
void kernel_dump_threads(void);
u64  now_us(void);
/* time accounting for the perf report (microseconds) */
extern u64 g_perf_ge, g_perf_check, g_perf_present, g_perf_idle, g_perf_sas;
extern u32 g_perf_flips;
extern u64 g_perf_pixels, g_perf_prims;
CPU *cur_cpu(void);
void run_guest(CPU *c, u32 func);       /* call game code with ra = 0, following stray returns */
/* Block the current thread until wake_thread() or the timeout (0 = none).
   Returns the value given to wake_thread, or ERR_WAIT_TIMEOUT. Runs this
   thread's callbacks first when cb is set. */
u32  thread_wait(int type, u32 id, u64 timeout_us, int cb);
void thread_wake(Thread *t, u32 result);
void thread_yield(void);                 /* let another ready thread of the same priority run */
void reschedule(void);                   /* switch if a higher-priority thread became ready */
int  run_callbacks(void);
void notify_callback(u32 id, u32 arg);
u32  kalloc_user(u32 size, int high, const char *what);   /* guest memory for the runtime */
void vblank_wait(int cb);
extern u32 g_vcount;

/* io.c: the ISO and file system */
int  iso_open(const char *path);
u8  *iso_read_whole(const char *path, u32 *size);

/* video.c: window, screen, input, sound out */
void video_init(void);
void video_present(u32 fb_addr, int stride, int fmt);
void video_pump(void);
void video_screenshot(const char *path);                    /* handle window messages; returns quickly */
int  video_closed(void);
void input_read(u32 *buttons, u8 *lx, u8 *ly, u8 *rx, u8 *ry);
void audio_init(void);
void audio_submit(int ch, const s16 *stereo, int samples, int lvol, int rvol);
int  audio_queued(int ch);                /* samples still queued on a channel */

/* ge.c: the graphics chip */
void ge_init(void);
u32  ge_enqueue(u32 list, u32 stall, int cbid, u32 arg, int head);
void ge_update_stall(u32 id, u32 stall);
void ge_run_pending(void);
int  ge_list_state(u32 id);
extern u32 g_ge_fb, g_ge_fb_stride;

/* settings.c: native_settings.txt */
typedef struct {
    int scale;          /* internal render resolution: 1 = PSP's 480x272, 2 = 960x544, ... */
    int widescreen;     /* stretch to 16:9 */
    int smooth;         /* bilinear texture filtering everywhere */
    int fullscreen;
    int vsync;
    int volume;         /* 0-100 */
    int log_hle;        /* log every system call */
    int renderer;       /* always 1 (Direct3D WARP); the built-in renderer is only the backup when WARP fails */
    int hd;             /* use the replacement textures in textures\ */
} Settings;
extern Settings g_set;
void settings_load(void);

/* hle.c */
void hle_bind(const ModuleDesc *m);
