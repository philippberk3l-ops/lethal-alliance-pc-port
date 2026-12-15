/* vfpu.c - the PSP's vector unit (VFPU): 128 floats seen as 8 4x4 matrices,
   read as rows, columns or whole matrices, with per-instruction prefixes that
   swizzle, negate or replace source lanes and saturate or mask results.
   The translator hands every VFPU instruction to vf_exec / vf_mem. */
#include "rt.h"
#include <float.h>

#define PI_2 1.57079632679489661923f

/* ------------------------------------------------------------------ registers */

static void vregs(int reg, int n, int *idx)
{
    int mtx = (reg >> 2) & 7, col = reg & 3, row, tr = (reg >> 5) & 1;
    switch (n) {
    case 1: tr = 0; row = (reg >> 5) & 3; break;
    case 2: row = (reg >> 5) & 2; break;
    case 3: row = (reg >> 6) & 1; break;
    default: row = (reg >> 5) & 2; break;
    }
    for (int i = 0; i < n; i++)
        idx[i] = mtx * 4 + (tr ? ((row + i) & 3) + col * 32 : col + ((row + i) & 3) * 32);
}

/* idx[j*4 + i]: column j, row i of the matrix */
static void mregs(int reg, int n, int *idx)
{
    int mtx = (reg >> 2) & 7, col = reg & 3, row, tr = (reg >> 5) & 1;
    switch (n) {
    case 1: tr = 0; row = (reg >> 5) & 3; break;
    case 2: row = (reg >> 5) & 2; break;
    case 3: row = (reg >> 6) & 1; break;
    default: row = (reg >> 5) & 2; break;
    }
    for (int i = 0; i < n; i++)
        for (int j = 0; j < n; j++)
            idx[j * 4 + i] = mtx * 4 + (tr ? ((row + i) & 3) + ((col + j) & 3) * 32 : ((col + j) & 3) + ((row + i) & 3) * 32);
}

static const float pfx_const[8] = {0.0f, 1.0f, 2.0f, 0.5f, 3.0f, 1.0f / 3.0f, 0.25f, 1.0f / 6.0f};

static void apply_src_prefix(CPU *c, int which, float *v, int n)
{
    if (!c->vpfx_on[which]) return;
    u32 p = c->vpfx[which];
    float src[4] = {v[0], v[1], v[2], v[3]};
    for (int i = 0; i < n; i++) {
        int swz = (p >> (i * 2)) & 3, ab = (p >> (8 + i)) & 1, cst = (p >> (12 + i)) & 1, neg = (p >> (16 + i)) & 1;
        float x = cst ? pfx_const[swz + ab * 4] : (ab ? fabsf(src[swz]) : src[swz]);
        v[i] = neg ? -x : x;
    }
}

static void read_vec(CPU *c, int reg, int n, float *out, int which)
{
    int idx[4];
    vregs(reg, n, idx);
    for (int i = 0; i < 4; i++) out[i] = i < n ? c->v[idx[i]] : 0.0f;
    if (which >= 0) apply_src_prefix(c, which, out, n);
}

static void write_vec(CPU *c, int reg, int n, const float *in)
{
    int idx[4];
    vregs(reg, n, idx);
    u32 p = c->vpfx[2];
    for (int i = 0; i < n; i++) {
        float x = in[i];
        if (c->vpfx_on[2]) {
            int sat = (p >> (i * 2)) & 3, mask = (p >> (8 + i)) & 1;
            if (mask) continue;
            if (sat == 1) x = x != x ? x : x < 0.0f ? 0.0f : x > 1.0f ? 1.0f : x;
            else if (sat == 3) x = x != x ? x : x < -1.0f ? -1.0f : x > 1.0f ? 1.0f : x;
        }
        c->v[idx[i]] = x;
    }
}

static void write_vec_u(CPU *c, int reg, int n, const u32 *in)
{
    int idx[4];
    vregs(reg, n, idx);
    for (int i = 0; i < n; i++) {
        if (c->vpfx_on[2] && ((c->vpfx[2] >> (8 + i)) & 1)) continue;
        c->vu[idx[i]] = in[i];
    }
}

static void read_mtx(CPU *c, int reg, int n, float *m)
{
    int idx[16];
    mregs(reg, n, idx);
    for (int j = 0; j < n; j++) for (int i = 0; i < n; i++) m[j * 4 + i] = c->v[idx[j * 4 + i]];
}

static void write_mtx(CPU *c, int reg, int n, const float *m)
{
    int idx[16];
    mregs(reg, n, idx);
    for (int j = 0; j < n; j++) for (int i = 0; i < n; i++) c->v[idx[j * 4 + i]] = m[j * 4 + i];
}

static void end_prefixes(CPU *c) { c->vpfx_on[0] = c->vpfx_on[1] = c->vpfx_on[2] = 0; }

/* ------------------------------------------------------------------ loads and stores */

void vf_mem(CPU *c, u32 op, u32 addr)
{
    int idx[4];
    switch (op >> 26) {
    case 0x32: vregs(((op >> 16) & 31) | ((op & 3) << 5), 1, idx); c->vu[idx[0]] = LW(addr); return;     /* lv.s */
    case 0x3A: vregs(((op >> 16) & 31) | ((op & 3) << 5), 1, idx); SW(addr, c->vu[idx[0]]); return;      /* sv.s */
    case 0x36:                                                                                          /* lv.q */
        vregs(((op >> 16) & 31) | ((op & 1) << 5), 4, idx);
        for (int i = 0; i < 4; i++) c->vu[idx[i]] = LW(addr + 4 * i);
        return;
    case 0x3E:                                                                                          /* sv.q */
        vregs(((op >> 16) & 31) | ((op & 1) << 5), 4, idx);
        for (int i = 0; i < 4; i++) SW(addr + 4 * i, c->vu[idx[i]]);
        return;
    case 0x35: case 0x3D: {                                                                             /* lvl/lvr.q, svl/svr.q */
        vregs(((op >> 16) & 31) | ((op & 1) << 5), 4, idx);
        int offset = (addr >> 2) & 3, right = (op >> 1) & 1, store = (op >> 26) == 0x3D;
        u32 base = addr & ~15u;
        if (!right) {
            for (int i = 0; i <= offset; i++) {
                if (store) SW(base + 4 * i, c->vu[idx[3 - offset + i]]);
                else c->vu[idx[3 - offset + i]] = LW(base + 4 * i);
            }
        } else {
            for (int i = offset; i < 4; i++) {
                if (store) SW(base + 4 * i, c->vu[idx[i - offset]]);
                else c->vu[idx[i - offset]] = LW(base + 4 * i);
            }
        }
        return;
    }
    }
}

/* ------------------------------------------------------------------ helpers */

static int cmp_lane(int cond, float s, float t)
{
    switch (cond) {
    case 0: return 0;
    case 1: return s == t;
    case 2: return s < t;
    case 3: return s <= t;
    case 4: return 1;
    case 5: return s != t;
    case 6: return s >= t;
    case 7: return s > t;
    case 8: return s == 0.0f;
    case 9: return s != s;
    case 10: return isinf(s);
    case 11: return s != s || isinf(s);
    case 12: return s != 0.0f;
    case 13: return s == s;
    case 14: return !isinf(s);
    default: return !(s != s || isinf(s));
    }
}

static float vcst(int k)
{
    static const float t[32] = {
        0.0f, FLT_MAX, 1.41421356f, 0.70710678f, 1.12837917f, 0.63661977f, 0.31830989f, 0.78539816f,
        1.57079633f, 3.14159265f, 2.71828183f, 1.44269504f, 0.43429448f, 0.69314718f, 2.30258509f, 6.28318531f,
        0.52359878f, 0.30103000f, 3.32192809f, 0.86602540f};
    return t[k & 31];
}

static u32 f2h(float f)
{
    u32 x; memcpy(&x, &f, 4);
    u32 sign = (x >> 16) & 0x8000; int e = (int)((x >> 23) & 0xFF) - 127 + 15; u32 m = x & 0x7FFFFF;
    if (((x >> 23) & 0xFF) == 0xFF) return sign | 0x7C00 | (m ? 0x200 : 0);
    if (e >= 31) return sign | 0x7C00;
    if (e <= 0) return sign;
    return sign | (u32)(e << 10) | (m >> 13);
}

static u32 h2f(u32 h)
{
    u32 sign = (h & 0x8000) << 16, e = (h >> 10) & 31, m = h & 0x3FF, x;
    if (e == 0) x = sign;
    else if (e == 31) x = sign | 0x7F800000 | (m << 13);
    else x = sign | ((e - 15 + 127) << 23) | (m << 13);
    return x;
}

static float rnd_state(CPU *c)
{
    c->vctrl[8] = c->vctrl[8] * 1103515245u + 12345u;
    return (float)(c->vctrl[8] >> 8) / 16777216.0f;
}

static int g_logged[64];
static void unknown(CPU *c, u32 op)
{
    int k = (int)(op >> 26) & 63;
    if (!g_logged[k]++) rt_log("VFPU instruction %08X is not implemented", op);
}

/* ------------------------------------------------------------------ one instruction */

void vf_exec(CPU *c, u32 op)
{
    int vd = op & 0x7F, vs = (op >> 8) & 0x7F, vt = (op >> 16) & 0x7F;
    int n = (((op >> 7) & 1) | ((op >> 14) & 2)) + 1;
    float s[4], t[4], d[4] = {0};
    int idx[4];

    switch (op >> 26) {
    case 0x12: {                                   /* mfv/mfvc, mtv/mtvc */
        int rt = (op >> 16) & 31, imm = op & 0xFF, rs = (op >> 21) & 31;
        if (rs == 3) {
            u32 v;
            if (imm < 128) { vregs(imm, 1, idx); v = c->vu[idx[0]]; }
            else { int k = imm - 128; v = k == 3 ? c->vfpu_cc : k < 3 ? c->vpfx[k] : c->vctrl[k & 15]; }
            if (rt) c->r[rt] = v;
        } else if (rs == 7) {
            u32 v = c->r[rt];
            if (imm < 128) { vregs(imm, 1, idx); c->vu[idx[0]] = v; }
            else { int k = imm - 128; if (k == 3) c->vfpu_cc = v; else if (k < 3) { c->vpfx[k] = v; c->vpfx_on[k] = 1; } else c->vctrl[k & 15] = v; }
        } else unknown(c, op);
        return;
    }
    case 0x18:                                     /* vadd vsub vsbn vdiv */
        read_vec(c, vs, n, s, 0); read_vec(c, vt, n, t, 1);
        switch ((op >> 23) & 7) {
        case 0: for (int i = 0; i < n; i++) d[i] = s[i] + t[i]; break;
        case 1: for (int i = 0; i < n; i++) d[i] = s[i] - t[i]; break;
        case 2: for (int i = 0; i < n; i++) { s32 e; memcpy(&e, &t[i], 4); d[i] = ldexpf(s[i], e); } break;   /* vsbn: t is an integer exponent */
        case 7: for (int i = 0; i < n; i++) d[i] = s[i] / t[i]; break;
        default: unknown(c, op); break;
        }
        write_vec(c, vd, n, d);
        break;
    case 0x19:                                     /* vmul vdot vscl vhdp vcrs vdet */
        read_vec(c, vs, n, s, 0); read_vec(c, vt, n, t, 1);
        switch ((op >> 23) & 7) {
        case 0: for (int i = 0; i < n; i++) d[i] = s[i] * t[i]; write_vec(c, vd, n, d); break;
        case 1: { float sum = 0; for (int i = 0; i < n; i++) sum += s[i] * t[i]; d[0] = sum; write_vec(c, vd, 1, d); break; }
        case 2: { read_vec(c, vt, 1, t, 1); for (int i = 0; i < n; i++) d[i] = s[i] * t[0]; write_vec(c, vd, n, d); break; }
        case 3: { float sum = 0; for (int i = 0; i < n - 1; i++) sum += s[i] * t[i]; d[0] = sum + t[n - 1]; write_vec(c, vd, 1, d); break; }
        case 4: d[0] = s[1] * t[2]; d[1] = s[2] * t[0]; d[2] = s[0] * t[1]; write_vec(c, vd, 3, d); break;
        case 5: d[0] = s[0] * t[1] - s[1] * t[0]; write_vec(c, vd, 1, d); break;
        default: unknown(c, op); break;
        }
        break;
    case 0x1B: {                                   /* vcmp vmin vmax vscmp vsge vslt */
        read_vec(c, vs, n, s, 0); read_vec(c, vt, n, t, 1);
        switch ((op >> 23) & 7) {
        case 0: {
            int cond = op & 15, any = 0, all = 1;
            u32 cc = c->vfpu_cc & ~0x3Fu;
            for (int i = 0; i < n; i++) {
                int r = cmp_lane(cond, s[i], t[i]);
                if (r) { cc |= 1u << i; any = 1; } else all = 0;
            }
            if (any) cc |= 1u << 4;
            if (all) cc |= 1u << 5;
            c->vfpu_cc = cc;
            end_prefixes(c);
            return;
        }
        case 2: for (int i = 0; i < n; i++) d[i] = s[i] < t[i] ? s[i] : t[i]; break;
        case 3: for (int i = 0; i < n; i++) d[i] = s[i] > t[i] ? s[i] : t[i]; break;
        case 5: for (int i = 0; i < n; i++) { float x = s[i] - t[i]; d[i] = x > 0 ? 1.0f : x < 0 ? -1.0f : 0.0f; } break;
        case 6: for (int i = 0; i < n; i++) d[i] = s[i] >= t[i] ? 1.0f : 0.0f; break;
        case 7: for (int i = 0; i < n; i++) d[i] = s[i] < t[i] ? 1.0f : 0.0f; break;
        default: unknown(c, op); break;
        }
        write_vec(c, vd, n, d);
        break;
    }
    case 0x34: {
        int grp = (op >> 21) & 31, sub = (op >> 16) & 31;
        if (grp == 0) {                            /* one-source operations */
            read_vec(c, vs, n, s, 0);
            for (int i = 0; i < n; i++) {
                float x = s[i];
                switch (sub) {
                case 0: d[i] = x; break;
                case 1: d[i] = fabsf(x); break;
                case 2: d[i] = -x; break;
                case 3: d[i] = (vd & 3) == i ? 1.0f : 0.0f; break;           /* vidt: one row of the identity */
                case 4: d[i] = x != x ? x : x < 0 ? 0.0f : x > 1 ? 1.0f : x; break;
                case 5: d[i] = x != x ? x : x < -1 ? -1.0f : x > 1 ? 1.0f : x; break;
                case 6: d[i] = 0.0f; break;
                case 7: d[i] = 1.0f; break;
                case 16: d[i] = 1.0f / x; break;
                case 17: d[i] = 1.0f / sqrtf(x); break;
                case 18: d[i] = sinf(x * PI_2); break;
                case 19: d[i] = cosf(x * PI_2); break;
                case 20: d[i] = exp2f(x); break;
                case 21: d[i] = log2f(x); break;
                case 22: d[i] = sqrtf(x); break;
                case 23: d[i] = asinf(x) / PI_2; break;
                case 24: d[i] = -1.0f / x; break;
                case 26: d[i] = -sinf(x * PI_2); break;
                case 28: d[i] = 1.0f / exp2f(x); break;
                default: unknown(c, op); d[i] = x; break;
                }
            }
            write_vec(c, vd, n, d);
        } else if (grp == 1) {                     /* VFPU7: random numbers and conversions */
            read_vec(c, vs, n, s, 0);
            u32 su[4], du[4] = {0};
            memcpy(su, s, sizeof su);
            switch (sub) {
            case 0: c->vctrl[8] = su[0]; break;                                     /* vrnds */
            case 1: for (int i = 0; i < n; i++) du[i] = (u32)(rnd_state(c) * 4294967295.0f); write_vec_u(c, vd, n, du); break;
            case 2: for (int i = 0; i < n; i++) d[i] = 1.0f + rnd_state(c); write_vec(c, vd, n, d); break;
            case 3: for (int i = 0; i < n; i++) d[i] = 2.0f + 2.0f * rnd_state(c); write_vec(c, vd, n, d); break;
            case 0x12: for (int i = 0; i < n / 2; i++) du[i] = f2h(s[2 * i]) | (f2h(s[2 * i + 1]) << 16); write_vec_u(c, vd, n / 2, du); break;
            case 0x13: for (int i = 0; i < n; i++) { du[2 * i] = h2f(su[i] & 0xFFFF); du[2 * i + 1] = h2f(su[i] >> 16); } write_vec_u(c, vd, n * 2 > 4 ? 4 : n * 2, du); break;
            case 0x18: for (int i = 0; i < 4; i++) { u32 b = (su[0] >> (8 * i)) & 0xFF; du[i] = (b | (b << 8) | (b << 16) | (b << 24)) >> 1; } write_vec_u(c, vd, 4, du); break;
            case 0x19: for (int i = 0; i < 4; i++) du[i] = ((su[0] >> (8 * i)) & 0xFF) << 24; write_vec_u(c, vd, 4, du); break;
            case 0x1A: for (int i = 0; i < 2 * n && i < 4; i++) du[i] = ((su[i / 2] >> (16 * (i & 1))) & 0xFFFF) << 15; write_vec_u(c, vd, 2 * n > 4 ? 4 : 2 * n, du); break;
            case 0x1B: for (int i = 0; i < 2 * n && i < 4; i++) du[i] = ((su[i / 2] >> (16 * (i & 1))) & 0xFFFF) << 16; write_vec_u(c, vd, 2 * n > 4 ? 4 : 2 * n, du); break;
            case 0x1C: { u32 r = 0; for (int i = 0; i < 4; i++) { s32 x = (s32)su[i]; u32 b = x < 0 ? 0 : (u32)x >> 23; r |= (b > 255 ? 255 : b) << (8 * i); } du[0] = r; write_vec_u(c, vd, 1, du); break; }
            case 0x1D: { u32 r = 0; for (int i = 0; i < 4; i++) r |= ((su[i] >> 24) & 0xFF) << (8 * i); du[0] = r; write_vec_u(c, vd, 1, du); break; }
            case 0x1E: for (int i = 0; i < n / 2; i++) { u32 r = 0; for (int k = 0; k < 2; k++) { s32 x = (s32)su[2 * i + k]; u32 h = x < 0 ? 0 : (u32)x >> 15; r |= (h > 0xFFFF ? 0xFFFF : h) << (16 * k); } du[i] = r; } write_vec_u(c, vd, n / 2, du); break;
            case 0x1F: for (int i = 0; i < n / 2; i++) du[i] = (su[2 * i] >> 16) | (su[2 * i + 1] & 0xFFFF0000u); write_vec_u(c, vd, n / 2, du); break;
            default: unknown(c, op); break;
            }
        } else if (grp == 2) {                     /* VFPU9 */
            read_vec(c, vs, n, s, 0);
            u32 su[4], du[4] = {0};
            memcpy(su, s, sizeof su);
            switch (sub) {
            case 0: d[0] = fminf(s[0], s[1]); d[1] = fmaxf(s[0], s[1]); d[2] = fminf(s[2], s[3]); d[3] = fmaxf(s[2], s[3]); write_vec(c, vd, 4, d); break;
            case 1: d[0] = fminf(s[0], s[3]); d[1] = fminf(s[1], s[2]); d[2] = fmaxf(s[1], s[2]); d[3] = fmaxf(s[0], s[3]); write_vec(c, vd, 4, d); break;
            case 2: d[0] = s[0] + s[1]; d[1] = s[0] - s[1]; d[2] = s[2] + s[3]; d[3] = s[2] - s[3]; write_vec(c, vd, n, d); break;
            case 3: d[0] = s[0] + s[2]; d[1] = s[1] + s[3]; d[2] = s[0] - s[2]; d[3] = s[1] - s[3]; write_vec(c, vd, 4, d); break;
            case 4: for (int i = 0; i < n; i++) d[i] = 1.0f - s[i]; write_vec(c, vd, n, d); break;
            case 5: for (int i = 0; i < n; i++) { float x = 1.0f - s[i]; d[2 * i] = x < 0 ? 0 : x > 1 ? 1 : x; d[2 * i + 1] = s[i] < 0 ? 0 : s[i] > 1 ? 1 : s[i]; } write_vec(c, vd, n * 2 > 4 ? 4 : n * 2, d); break;
            case 6: { float sum = 0; for (int i = 0; i < n; i++) sum += s[i]; d[0] = sum; write_vec(c, vd, 1, d); break; }
            case 7: { float sum = 0; for (int i = 0; i < n; i++) sum += s[i]; d[0] = sum / n; write_vec(c, vd, 1, d); break; }
            case 8: d[0] = fmaxf(s[0], s[1]); d[1] = fminf(s[0], s[1]); d[2] = fmaxf(s[2], s[3]); d[3] = fminf(s[2], s[3]); write_vec(c, vd, 4, d); break;
            case 9: d[0] = fmaxf(s[0], s[3]); d[1] = fmaxf(s[1], s[2]); d[2] = fminf(s[1], s[2]); d[3] = fminf(s[0], s[3]); write_vec(c, vd, 4, d); break;
            case 10: for (int i = 0; i < n; i++) d[i] = s[i] > 0 ? 1.0f : s[i] < 0 ? -1.0f : 0.0f; write_vec(c, vd, n, d); break;
            case 0x10: { int k = (op >> 8) & 15; du[0] = k == 3 ? c->vfpu_cc : k < 3 ? c->vpfx[k] : c->vctrl[k]; write_vec_u(c, vd, 1, du); break; }  /* vmfvc */
            case 0x11: { int k = vd & 15; if (k == 3) c->vfpu_cc = su[0]; else if (k < 3) c->vpfx[k] = su[0]; else c->vctrl[k] = su[0]; break; }      /* vmtvc */
            case 0x19: case 0x1A: case 0x1B:       /* vt4444 vt5551 vt5650: pack 8888 colours */
                for (int i = 0; i < n; i++) {
                    u32 x = su[i], r = x & 0xFF, g = (x >> 8) & 0xFF, b = (x >> 16) & 0xFF, a = x >> 24, p;
                    if (sub == 0x19) p = (r >> 4) | ((g >> 4) << 4) | ((b >> 4) << 8) | ((a >> 4) << 12);
                    else if (sub == 0x1A) p = (r >> 3) | ((g >> 3) << 5) | ((b >> 3) << 10) | ((a >> 7) << 15);
                    else p = (r >> 3) | ((g >> 2) << 5) | ((b >> 3) << 11);
                    if (i & 1) du[i / 2] |= p << 16; else du[i / 2] = p;
                }
                write_vec_u(c, vd, (n + 1) / 2, du);
                break;
            default: unknown(c, op); break;
            }
        } else if (grp == 3) {                     /* vcst */
            for (int i = 0; i < n; i++) d[i] = vcst(sub);
            write_vec(c, vd, n, d);
        } else if (grp >= 0x10 && grp <= 0x13) {   /* vf2in vf2iz vf2iu vf2id */
            read_vec(c, vs, n, s, 0);
            u32 du[4];
            for (int i = 0; i < n; i++) {
                double x = (double)s[i] * (double)(1u << sub);
                if (s[i] != s[i]) { du[i] = 0x7FFFFFFF; continue; }
                x = grp == 0x10 ? nearbyint(x) : grp == 0x11 ? trunc(x) : grp == 0x12 ? ceil(x) : floor(x);
                du[i] = x >= 2147483647.0 ? 0x7FFFFFFFu : x <= -2147483648.0 ? 0x80000000u : (u32)(s32)x;
            }
            write_vec_u(c, vd, n, du);
        } else if (grp == 0x14) {                  /* vi2f */
            int vidx[4];
            vregs(vs, n, vidx);
            for (int i = 0; i < n; i++) d[i] = (float)(s32)c->vu[vidx[i]] / (float)(1u << sub);
            write_vec(c, vd, n, d);
        } else if (grp == 0x15) {                  /* vcmovt / vcmovf */
            int imm3 = (op >> 16) & 7, tf = (op >> 19) & 1;
            read_vec(c, vs, n, s, 0);
            read_vec(c, vd, n, d, -1);
            for (int i = 0; i < n; i++) {
                int cc = imm3 == 6 ? (c->vfpu_cc >> i) & 1 : imm3 == 7 ? 1 : (c->vfpu_cc >> imm3) & 1;
                if (cc != tf) d[i] = s[i];
            }
            write_vec(c, vd, n, d);
        } else if (grp >= 0x18) {                  /* vwbn: rarely used */
            unknown(c, op);
        } else unknown(c, op);
        break;
    }
    case 0x37: {                                   /* prefixes and immediates */
        int k = (op >> 23) & 7;
        if (k < 6) { int w = k >> 1; c->vpfx[w] = op & 0xFFFFF; c->vpfx_on[w] = 1; return; }
        if (k == 6) { vregs((op >> 16) & 0x7F, 1, idx); c->v[idx[0]] = (float)(s16)(op & 0xFFFF); }       /* viim */
        else { vregs((op >> 16) & 0x7F, 1, idx); c->vu[idx[0]] = h2f(op & 0xFFFF); }                       /* vfim */
        break;
    }
    case 0x3C: {
        int k = (op >> 23) & 7;
        float m1[16] = {0}, m2[16] = {0}, md[16] = {0};
        switch (k) {
        case 0:                                    /* vmmul: d = transpose(s) * t */
            read_mtx(c, vs, n, m1); read_mtx(c, vt, n, m2);
            for (int a = 0; a < n; a++)
                for (int b = 0; b < n; b++) {
                    float sum = 0;
                    for (int e = 0; e < n; e++) sum += m1[b * 4 + e] * m2[a * 4 + e];
                    md[a * 4 + b] = sum;
                }
            write_mtx(c, vd, n, md);
            break;
        case 1: case 2: case 3: {                  /* vtfm / vhtfm */
            int ins = k + 1;                       /* matrix size */
            read_mtx(c, vs, ins, m1);
            int hom = n < ins;
            read_vec(c, vt, n, t, 1);
            /* Like vmmul, the matrix operand is used transposed: d[i] = dot(matrix column i, t),
               where m1[i*4 + e] is column i, row e. (Games load a row-major matrix with lv.q
               into C000..C030 and pass E000, so the translation in floats 12..14 reaches x,y,z.) */
            for (int i = 0; i < ins; i++) {
                float sum = 0;
                for (int e = 0; e < (hom ? ins - 1 : ins); e++) sum += m1[i * 4 + e] * t[e];
                if (hom) sum += m1[i * 4 + ins - 1];
                d[i] = sum;
            }
            write_vec(c, vd, ins, d);
            break;
        }
        case 4:                                    /* vmscl */
            read_mtx(c, vs, n, m1);
            read_vec(c, vt, 1, t, 1);
            for (int j = 0; j < n; j++) for (int i = 0; i < n; i++) md[j * 4 + i] = m1[j * 4 + i] * t[0];
            write_mtx(c, vd, n, md);
            break;
        case 5:                                    /* vcrsp.t / vqmul.q */
            read_vec(c, vs, n, s, 0); read_vec(c, vt, n, t, 1);
            if (n == 3) {
                d[0] = s[1] * t[2] - s[2] * t[1];
                d[1] = s[2] * t[0] - s[0] * t[2];
                d[2] = s[0] * t[1] - s[1] * t[0];
            } else {
                d[0] = s[0] * t[3] + s[1] * t[2] - s[2] * t[1] + s[3] * t[0];
                d[1] = -s[0] * t[2] + s[1] * t[3] + s[2] * t[0] + s[3] * t[1];
                d[2] = s[0] * t[1] - s[1] * t[0] + s[2] * t[3] + s[3] * t[2];
                d[3] = -s[0] * t[0] - s[1] * t[1] - s[2] * t[2] + s[3] * t[3];
            }
            write_vec(c, vd, n, d);
            break;
        case 7:
            if ((op >> 21) & 1) {                  /* vrot */
                int imm = (op >> 16) & 31;
                read_vec(c, vs, 1, s, 0);
                float a = s[0] * PI_2, sn = sinf(a), cs = cosf(a);
                if (imm & 0x10) sn = -sn;
                int sl = (imm >> 2) & 3, cl = imm & 3;
                for (int i = 0; i < 4; i++) d[i] = sl == cl ? sn : 0.0f;
                if (sl != cl) d[sl] = sn;
                d[cl] = cs;
                write_vec(c, vd, n, d);
            } else {
                switch ((op >> 16) & 31) {
                case 0: read_mtx(c, vs, n, m1); write_mtx(c, vd, n, m1); break;                     /* vmmov */
                case 3: for (int j = 0; j < n; j++) md[j * 4 + j] = 1.0f; write_mtx(c, vd, n, md); break;   /* vmidt */
                case 6: write_mtx(c, vd, n, md); break;                                             /* vmzero */
                case 7: for (int j = 0; j < 16; j++) md[j] = 1.0f; write_mtx(c, vd, n, md); break;     /* vmone */
                default: unknown(c, op); break;
                }
            }
            break;
        default: unknown(c, op); break;
        }
        break;
    }
    case 0x3F:                                     /* vnop, vsync, vflush */
        return;
    default:
        unknown(c, op);
        break;
    }
    end_prefixes(c);
}
