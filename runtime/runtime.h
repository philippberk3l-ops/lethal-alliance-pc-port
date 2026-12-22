/* runtime.h - what the translated game code needs: the CPU state, guest memory
   access and the helpers psp2c.py's output calls. */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <math.h>
#include <string.h>

typedef uint8_t u8;   typedef int8_t s8;
typedef uint16_t u16; typedef int16_t s16;
typedef uint32_t u32; typedef int32_t s32;
typedef uint64_t u64; typedef int64_t s64;

/* One PSP CPU context. Every guest thread has its own. */
typedef struct CPU {
    u32 r[32];
    u32 hi, lo;
    union { float f[32]; u32 fu[32]; s32 fi[32]; };
    u32 fcr31;
    int fpcond;
    u32 ic;                 /* interrupt-enable flag read by mfic */
    u32 jt;                 /* target of an indirect jump (JUMP) */
    union { float v[128]; u32 vu[128]; };   /* VFPU registers */
    u32 vfpu_cc;            /* VFPU condition bits */
    u32 vpfx[3];            /* VFPU prefixes: s, t, d */
    int vpfx_on[3];
    u32 vctrl[16];
    struct Thread *thread;
} CPU;

/* Guest memory: the PSP's address space lives at MEM. The top three address
   bits (cached/uncached/kernel mirrors) are ignored. */
extern u8 *MEM;
#define ADDR_MASK 0x1FFFFFFFu
#define PTR(a)    (MEM + ((u32)(a) & ADDR_MASK))
/* video memory is mirrored four times; the GE compares addresses, so it uses one of them */
static inline u32 guest_addr(u32 a) { a &= ADDR_MASK; return (a & 0x1F800000u) == 0x04000000u ? 0x04000000u | (a & 0x001FFFFFu) : a; }
#define LB(a)     (*(s8  *)PTR(a))
#define LBU(a)    (*(u8  *)PTR(a))
#define LH(a)     (*(s16 *)PTR(a))
#define LHU(a)    (*(u16 *)PTR(a))
#define LW(a)     (*(u32 *)PTR(a))
#define SB(a, v)  (*(u8  *)PTR(a) = (u8)(v))
#define SH(a, v)  (*(u16 *)PTR(a) = (u16)(v))
#define SW(a, v)  (*(u32 *)PTR(a) = (u32)(v))
#define LF(a)     (*(float *)PTR(a))

static inline u32 LWL(u32 rt, u32 a) { u32 s = a & 3, m = LW(a & ~3u); return (rt & (0x00FFFFFFu >> (s * 8))) | (m << (24 - s * 8)); }
static inline u32 LWR(u32 rt, u32 a) { u32 s = a & 3, m = LW(a & ~3u); return (rt & (0xFFFFFF00u << (24 - s * 8))) | (m >> (s * 8)); }
static inline void SWL(u32 a, u32 rt) { u32 s = a & 3, m = LW(a & ~3u); SW(a & ~3u, (m & (0xFFFFFF00u << (s * 8))) | (rt >> (24 - s * 8))); }
static inline void SWR(u32 a, u32 rt) { u32 s = a & 3, m = LW(a & ~3u); SW(a & ~3u, (m & (0x00FFFFFFu >> (24 - s * 8))) | (rt << (s * 8))); }

#define ROTR(x, n) ((n) ? (((x) >> (n)) | ((x) << (32 - (n)))) : (x))
static inline u32 CLZ(u32 x) { return x ? (u32)__builtin_clz(x) : 32u; }
static inline u32 WSBH(u32 x) { return ((x & 0xFF00FF00u) >> 8) | ((x & 0x00FF00FFu) << 8); }
static inline u32 BITREV(u32 x) {
    x = ((x >> 1) & 0x55555555u) | ((x & 0x55555555u) << 1);
    x = ((x >> 2) & 0x33333333u) | ((x & 0x33333333u) << 2);
    x = ((x >> 4) & 0x0F0F0F0Fu) | ((x & 0x0F0F0F0Fu) << 4);
    return __builtin_bswap32(x);
}
/* Float to int the way the PSP does it: out of range (and NaN) saturates. */
static inline s32 F2I(float f) {
    if (f != f) return 0x7FFFFFFF;
    if (f >= 2147483648.0f) return 0x7FFFFFFF;
    if (f < -2147483648.0f) return (s32)0x80000000;
    return (s32)f;
}
#define HILO()      ((((u64)c->hi) << 32) | c->lo)
#define SETHILO(x)  do { u64 _t = (x); c->lo = (u32)_t; c->hi = (u32)(_t >> 32); } while (0)

/* Control flow. Guest functions chain into each other with guaranteed tail calls. */
#define TAILCALL(call) { __attribute__((musttail)) return call; }
#define JUMP(a)        { c->jt = (a); __attribute__((musttail)) return dispatch_jump(c); }

typedef void (*GuestFn)(CPU *c);
typedef struct { u32 addr; GuestFn fn; } GuestFunc;
typedef struct { u32 addr, nid; const char *lib, *name; } HleImport;
typedef struct {
    const char *path, *module_name;
    u32 crc, base, memsz, entry, gp, module_info;
    const GuestFunc *funcs; int nfuncs;
    const HleImport *imports; int nimports;
} ModuleDesc;

void dispatch_jump(CPU *c);              /* jump to c->jt */
void dispatch_call(CPU *c, u32 addr);    /* call a guest function by address */
void HLE(CPU *c, int import_index);      /* a PSP system call */
void rt_syscall(CPU *c, u32 pc, u32 code);
void rt_break(CPU *c, u32 pc);
void rt_unknown(CPU *c, u32 pc, u32 word);
void rt_div(CPU *c, u32 a, u32 b);
void rt_divu(CPU *c, u32 a, u32 b);
u32  rt_cfc1(CPU *c, int reg);
void rt_ctc1(CPU *c, int reg, u32 v);
float rt_round_mode(CPU *c, float f);
void vf_exec(CPU *c, u32 op);            /* one VFPU instruction */
void vf_mem(CPU *c, u32 op, u32 addr);   /* one VFPU load or store */
