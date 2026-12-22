/* kernel.h - threads and kernel objects, shared by kernel.c and hle.c */
#pragma once
#include "rt.h"

#define MAX_THREADS 256
#define MAX_OBJS    4096
#define OBJ_BASE    0x01000100u

enum { K_THREAD = 1, K_SEMA, K_EVF, K_MUTEX, K_FPL, K_CALLBACK, K_MEMBLOCK, K_MODULE, K_FILE };
enum { T_RUNNING = 1, T_READY = 2, T_WAIT = 4, T_SUSPEND = 8, T_DORMANT = 16 };
enum { W_SLEEP = 1, W_DELAY = 2, W_SEMA = 3, W_EVF = 4, W_MBX = 5, W_VPL = 6, W_FPL = 7, W_MSGPIPE = 8,
       W_THREADEND = 9, W_MUTEX = 13, W_VBLANK = 20, W_GE = 21, W_AUDIO = 22, W_IO = 23, W_UMD = 24 };
#define WAKE_FOR_CALLBACK 0xC0FFEE01u

struct Thread {
    u32 uid;
    char name[32];
    int prio, init_prio;
    u32 entry, attr, gp;
    u32 stack_addr, stack_size, stack_block;
    int status, suspended, deleted;
    int wait_type, wait_cb;
    u32 wait_id, wait_result;
    u32 wait_a, wait_b, wait_c;
    u64 wake_at, seq, wait_seq;
    int behind;                 /* waits until a thread of its own or lower priority has run (thread_let_others) */
    u32 exit_status;
    void *fiber, *dead_fiber;
    CPU cpu;
};

typedef struct { int type; void *p; char name[32]; } KObj;

u32  kobj_new(int type, void *p, const char *name);
void *kobj_get(u32 uid, int type);
const char *kobj_name(u32 uid);
void kobj_free(u32 uid);

Thread *thread_create(const char *name, u32 entry, int prio, u32 stack_size, u32 attr, u32 gp);
void thread_start(Thread *t, u32 argsize, u32 argp);
void thread_exit(Thread *t, u32 status, int del);
u32  callback_create(const char *name, u32 func, u32 arg);
void callback_delete(u32 uid);
void kernel_tick(void);
void thread_let_others(u32 us);
void kernel_quit(void);

/* provided elsewhere */
extern u32 g_module_uid;
extern char g_set_args[256];
void hle_kernel_init(void);
void display_vblank(void);               /* hle.c: shows the frame */
void wait_timed_out(Thread *t);          /* hle.c: clean up after a timed-out wait */
u64  audio_next_event(u64 now);          /* hle.c: when a blocked audio output finishes */
