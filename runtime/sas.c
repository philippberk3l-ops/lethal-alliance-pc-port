/* sas.c - the PSP's SAS sound library: up to 32 voices that play VAG ADPCM
   samples at their own pitch, each with a volume envelope (attack, decay,
   sustain, release), mixed to stereo one "grain" at a time. The game sends
   the mixed result to the audio channels itself. */
#include "kernel.h"

#define A(n) (c->r[4 + (n)])
#define NV 32
#define ENV_MAX 0x40000000

enum { C_LIN_INC, C_LIN_DEC, C_BENT, C_EXP_DEC, C_EXP_INC, C_DIRECT };
enum { E_OFF, E_ATTACK, E_DECAY, E_SUSTAIN, E_RELEASE };

typedef struct {
    u32 vag, size, pos;        /* sample data in guest memory; pos = byte offset of the current block */
    int loop, on, paused, ended, noise;
    s16 dec[28];
    int dec_valid;
    int hist1, hist2;
    u32 loop_pos;              /* block where looping restarts */
    u32 frac;                  /* 12-bit fraction for the pitch step */
    int idx;                   /* sample index inside dec[] */
    int pitch, lvol, rvol;
    int env_state, env_h;
    int rate[4], mode[4], sustain_level;
    u32 noise_state;
    int w[4], tail;            /* the four samples around the play position; samples since the data ended */
    int nowl, nowr;            /* volume in use, on its way to lvol, rvol */
} Voice;

static Voice g_v[NV];
static int g_grain = 256;

static const int coef[16][2] = {{0, 0}, {60, 0}, {115, -52}, {98, -55}, {122, -60}};

static void decode_block(Voice *v)
{
    if (v->pos + 16 > v->size) { v->pos = v->size; return; }
    u8 *b = PTR(v->vag + v->pos);
    int shift = b[0] & 15, pred = (b[0] >> 4) & 15, flags = b[1];
    if (pred > 4) pred = 0;
    if (shift > 12) shift = 9;
    if (flags & 4) v->loop_pos = v->pos;
    for (int i = 0; i < 28; i++) {
        int nib = (b[2 + i / 2] >> ((i & 1) * 4)) & 15;
        int s = (s16)(nib << 12) >> shift;
        s += (v->hist1 * coef[pred][0] + v->hist2 * coef[pred][1]) / 64;
        if (s > 32767) s = 32767;
        if (s < -32768) s = -32768;
        v->dec[i] = (s16)s;
        v->hist2 = v->hist1;
        v->hist1 = s;
    }
    v->dec_valid = 1;
    v->pos += 16;
    if (flags & 1) {                         /* end of this block */
        if ((flags & 2) && v->loop) v->pos = v->loop_pos;
        else v->pos = v->size;               /* finish after these samples */
    }
    if (flags == 7) { v->pos = v->size; v->dec_valid = 0; }
}

/* The next sample of the voice's data; silence once it has ended. */
static int raw_sample(Voice *v)
{
    if (v->tail) { v->tail++; return 0; }
    if (!v->dec_valid) {
        if (v->pos < v->size) { v->idx = 0; decode_block(v); }
        if (!v->dec_valid) { v->tail = 1; return 0; }
    }
    int s = v->dec[v->idx];
    if (++v->idx >= 28) { v->idx = 0; v->dec_valid = 0; }
    return s;
}

static void voice_rewind(Voice *v)
{
    v->pos = 0; v->dec_valid = 0; v->idx = 0; v->frac = 0; v->hist1 = v->hist2 = 0; v->ended = 0;
    v->tail = 0; v->w[0] = v->w[1] = v->w[2] = v->w[3] = 0;
    v->nowl = v->lvol; v->nowr = v->rvol;
}

/* A curve through the four samples around the play position (Catmull-Rom). Taking the nearest sample instead
   made every effect that is not played at its own pitch sound harsh. */
static int next_sample(Voice *v)
{
    if (v->noise) {
        v->noise_state = v->noise_state * 1103515245u + 12345u;
        return (s16)(v->noise_state >> 16);
    }
    v->frac += (u32)v->pitch;
    while (v->frac >= 0x1000) {
        v->frac -= 0x1000;
        v->w[0] = v->w[1]; v->w[1] = v->w[2]; v->w[2] = v->w[3]; v->w[3] = raw_sample(v);
    }
    if (v->tail > 3) { v->ended = 1; return 0; }          /* the last sample has left the window */
    float t = (float)v->frac / 4096.f, a = (float)v->w[0], b = (float)v->w[1], c = (float)v->w[2], d = (float)v->w[3];
    return (int)(b + 0.5f * t * (c - a + t * (2 * a - 5 * b + 4 * c - d + t * (3 * (b - c) + d - a))));
}

static void env_step(Voice *v)
{
    int st = v->env_state;
    if (st == E_OFF) return;
    int k = st - 1, r = v->rate[k];
    s64 h = v->env_h;
    switch (v->mode[k]) {
    case C_LIN_INC: h += r; break;
    case C_LIN_DEC: h -= r; break;
    case C_BENT: case C_EXP_INC: h += h < (ENV_MAX / 4) * 3 ? r : r / 4; break;
    case C_EXP_DEC: h -= ((s64)r * h) >> 30; if (r && h > 0 && ((s64)r * h >> 30) == 0) h--; break;
    case C_DIRECT: h = r; break;
    }
    if (h > ENV_MAX) h = ENV_MAX;
    if (h < 0) h = 0;
    v->env_h = (int)h;
    if (st == E_ATTACK && h >= ENV_MAX) v->env_state = E_DECAY;
    else if (st == E_DECAY && h <= v->sustain_level) v->env_state = E_SUSTAIN;
    else if (st == E_RELEASE && h <= 0) { v->env_state = E_OFF; v->on = 0; v->ended = 1; }
}

static void mix(s32 *outl, s32 *outr, int n)
{
    for (int vi = 0; vi < NV; vi++) {
        Voice *v = &g_v[vi];
        if (!v->on || v->paused) continue;
        int fl = v->nowl, fr = v->nowr;                   /* a new volume is reached over one grain: a jump clicks */
        for (int i = 0; i < n; i++) {
            if (v->ended && !v->noise) { v->on = 0; v->env_state = E_OFF; v->env_h = 0; break; }
            int s = next_sample(v);
            env_step(v);
            s64 e = ((s64)s * v->env_h) >> 30;
            outl[i] += (s32)((e * (fl + (v->lvol - fl) * (i + 1) / n)) >> 12);
            outr[i] += (s32)((e * (fr + (v->rvol - fr) * (i + 1) / n)) >> 12);
        }
        v->nowl = v->lvol; v->nowr = v->rvol;
    }
}

static s16 clamp16(s32 x) { return (s16)(x > 32767 ? 32767 : x < -32768 ? -32768 : x); }

/* PS1-style rates (as in sceSasSetSimpleADSR) to per-sample steps on the 0..0x40000000 scale. */
static int ps1_rate(int rate, int increase)
{
    int step = increase ? 7 - (rate & 3) : -8 + (rate & 3);
    int shift = rate >> 2;
    s64 inc = (s64)(step < 0 ? -step : step) << (shift < 11 ? 11 - shift : 0);
    if (shift > 11) inc = inc / (1 << (shift - 11 > 30 ? 30 : shift - 11));
    inc <<= 15;                              /* 0x7FFF scale -> 0x40000000 scale */
    if (!inc) inc = 1;
    return inc > 0x7FFFFFFF ? 0x7FFFFFFF : (int)inc;
}

/* ------------------------------------------------------------------ system calls */

u32 sas_Init(CPU *c)
{
    memset(g_v, 0, sizeof g_v);
    g_grain = (int)A(1) ? (int)A(1) : 256;
    for (int i = 0; i < NV; i++) {
        g_v[i].pitch = 0x1000;
        g_v[i].lvol = g_v[i].rvol = 0x1000;
        g_v[i].rate[0] = 0x7FFFFFFF; g_v[i].mode[0] = C_LIN_INC;
        g_v[i].rate[1] = 0; g_v[i].mode[1] = C_LIN_DEC;
        g_v[i].rate[2] = 0; g_v[i].mode[2] = C_LIN_DEC;
        g_v[i].rate[3] = 0x7FFFFFFF; g_v[i].mode[3] = C_LIN_DEC;
        g_v[i].sustain_level = ENV_MAX;
    }
    rt_log("SAS: %d voices, %d samples per grain, %d Hz", A(2), A(1), A(4));
    return 0;
}

/* with_mix: the buffer already holds the game's music. The two volumes are the music's (the game fades it with them);
   the voices, the sound effects, have their own. The other way round the music covered every effect. */
static void core(u32 out, int with_mix, int lvol, int rvol)
{
    static s32 l[4096], r[4096];
    int n = g_grain > 4096 ? 4096 : g_grain;
    memset(l, 0, n * 4); memset(r, 0, n * 4);
    mix(l, r, n);
    s16 *o = (s16 *)PTR(out);
    static int ml, mr;                                    /* the music's volume so far */
    for (int i = 0; i < n; i++) {
        if (with_mix) {
            o[2 * i] = clamp16(((o[2 * i] * (ml + (lvol - ml) * (i + 1) / n)) >> 12) + l[i]);
            o[2 * i + 1] = clamp16(((o[2 * i + 1] * (mr + (rvol - mr) * (i + 1) / n)) >> 12) + r[i]);
        } else {
            o[2 * i] = clamp16(l[i]);
            o[2 * i + 1] = clamp16(r[i]);
        }
    }
    if (with_mix) { ml = lvol; mr = rvol; }
}

/* On the PSP the Media Engine does the mixing while the caller waits, so a mix takes real
   time and lets lower-priority threads run. Without this wait the game's audio thread
   (priority 0x10) busy-loops while sound is paused and the main thread never runs. */
#define SAS_MIX_US 1000
u32 sas_Core(CPU *c) { u64 t = now_us(); core(A(1), 0, 0, 0); g_perf_sas += now_us() - t; thread_wait(W_DELAY, 0, SAS_MIX_US, 0); return 0; }
u32 sas_CoreWithMix(CPU *c) { u64 t = now_us(); core(A(1), 1, (int)A(2), (int)A(3)); g_perf_sas += now_us() - t; thread_wait(W_DELAY, 0, SAS_MIX_US, 0); return 0; }

static Voice *V(CPU *c) { return A(1) < NV ? &g_v[A(1)] : NULL; }
#define VOICE Voice *v = V(c); if (!v) return 0x80420010u

u32 sas_SetVoice(CPU *c)
{
    VOICE;
    v->vag = A(2); v->size = A(3); v->loop = (int)A(4);
    v->loop_pos = 0; v->noise = 0;
    voice_rewind(v);
    return 0;
}

u32 sas_SetKeyOn(CPU *c)
{
    VOICE;
    v->on = 1; v->paused = 0;
    voice_rewind(v);
    v->env_state = E_ATTACK; v->env_h = 0;
    return 0;
}

u32 sas_SetKeyOff(CPU *c) { VOICE; if (v->on) v->env_state = E_RELEASE; return 0; }

u32 sas_SetPause(CPU *c)
{
    for (int i = 0; i < NV; i++) if (A(1) & (1u << i)) g_v[i].paused = (int)A(2);
    return 0;
}

u32 sas_GetPauseFlag(CPU *c)
{
    u32 f = 0;
    for (int i = 0; i < NV; i++) if (g_v[i].paused) f |= 1u << i;
    return f;
}

u32 sas_SetVolume(CPU *c) { VOICE; v->lvol = (s16)A(2); v->rvol = (s16)A(3); return 0; }
u32 sas_SetPitch(CPU *c) { VOICE; v->pitch = (int)A(2); return 0; }
u32 sas_SetNoise(CPU *c) { VOICE; v->noise = 1; v->noise_state = 1; return 0; }

u32 sas_SetADSR(CPU *c)
{
    VOICE;
    u32 flag = A(2);
    for (int k = 0; k < 4; k++) if (flag & (1u << k)) v->rate[k] = (int)c->r[7 + k];   /* a3, t0, t1, t2 */
    return 0;
}

u32 sas_SetADSRmode(CPU *c)
{
    VOICE;
    u32 flag = A(2);
    for (int k = 0; k < 4; k++) if (flag & (1u << k)) v->mode[k] = (int)c->r[7 + k];
    return 0;
}

u32 sas_SetSL(CPU *c) { VOICE; v->sustain_level = (int)A(2); return 0; }

u32 sas_SetSimpleADSR(CPU *c)
{
    VOICE;
    u32 e1 = A(2) & 0xFFFF, e2 = A(3) & 0xFFFF;
    v->mode[0] = (e1 & 0x8000) ? C_BENT : C_LIN_INC;
    v->rate[0] = ps1_rate((e1 >> 8) & 0x7F, 1);
    v->mode[1] = C_EXP_DEC;
    v->rate[1] = ps1_rate(((e1 >> 4) & 0xF) << 2, 0);
    v->sustain_level = (int)(((e1 & 0xF) + 1) << 26);
    int sdec = (e2 >> 14) & 1;
    v->mode[2] = sdec ? ((e2 & 0x8000) ? C_EXP_DEC : C_LIN_DEC) : ((e2 & 0x8000) ? C_BENT : C_LIN_INC);
    v->rate[2] = ps1_rate((e2 >> 6) & 0x7F, !sdec);
    v->mode[3] = (e2 & 0x20) ? C_EXP_DEC : C_LIN_DEC;
    v->rate[3] = ps1_rate((e2 & 0x1F) << 2, 0);
    return 0;
}

u32 sas_GetEnvelopeHeight(CPU *c) { VOICE; return (u32)v->env_h; }

u32 sas_GetEndFlag(CPU *c)
{
    u32 f = 0;
    for (int i = 0; i < NV; i++) if (!g_v[i].on) f |= 1u << i;
    return f;
}
