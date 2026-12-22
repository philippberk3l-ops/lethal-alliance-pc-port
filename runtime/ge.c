/* ge.c - the PSP's GE graphics chip, drawn by the processor.

   The game builds display lists of GE commands in memory and hands them to
   sceGeListEnQueue. They are run here: vertices are decoded, transformed and
   lit, clipped, and drawn with textures, blending, alpha/depth/stencil tests
   and fog.

   Better picture: every framebuffer the game draws to has a high-resolution
   copy (g_set.scale times the PSP's size) that is drawn into instead of VRAM.
   The screen shows that copy. When the game reads a framebuffer back (as a
   texture, or by copying it), the copy is first shrunk into VRAM. */
#define COBJMACROS                    /* C helpers for Direct3D interfaces (ge_d3d.inc) */
#include "kernel.h"
#include <stdlib.h>
#include <stdio.h>
#include <float.h>
#include <stdint.h>
#include <windows.h>
extern char g_exe_dir[];

#define A(n) (c->r[4 + (n)])

/* ------------------------------------------------------------------ state */

static u32 cmd[256];                 /* last data written by each command */
static float worldm[12], viewm[12], projm[16], tgenm[12], bones[8][12];
static int world_i, view_i, proj_i, tgen_i, bone_i;
static float morphw[8];
static u32 vaddr, iaddr, base_reg, offset_addr;
static u32 clut[1024];               /* loaded palette, 32-bit entries */
static int clut_loaded_bytes;

/* ------------------------------------------------------------------ render targets */

typedef struct {
    u32 addr;                        /* VRAM address (0x04xxxxxx) */
    int stride, fmt, w, h;           /* native size */
    int s;                           /* scale */
    u32 *color;                      /* w*s x h*s, 0xAARRGGBB */
    u16 *depth;
    int dirty_vram;                  /* unused: drawing writes through to VRAM */
    u64 last_used;
    u64 vhash;                       /* VRAM contents as last seen or written by the GE */
    u64 write_version;               /* changes whenever a draw is queued to this target */
    u64 checked, touched;            /* list run in which it was last checked / drawn to */
    int queued;                      /* has draws waiting in the queue */
    struct GdTarget *gd;             /* Direct3D copy (when drawing with Direct3D) */
    int gpu_dirty;                   /* drawn in Direct3D since VRAM was last written */
    /* work buffers for effects (glow, blur): only ever drawn with 2D copies of other targets.
       Those are drawn at the PSP's own size: a blur gains nothing from more pixels. */
    int post_draws, not_post;
} Target;

#define MAX_TARGETS 24
static Target g_rt[MAX_TARGETS];
static Target *g_cur_rt;
static u64 g_frame;
static u64 g_target_write_clock;
int g_ge_dump;
static int g_ge_dump_len = 60;          /* frames to log (--gedump: 60, F12 bug report: 3) */
static char g_bug_base[MAX_PATH];        /* F12: bug_reports\\<time>, without extension */
static u64 g_frame_dummy;
static u64 g_prims, g_lists_run;
static u64 g_list_serial = 1;        /* counts display-list runs */
u32 g_ge_fb, g_ge_fb_stride;

static void ge_flush(void);
static void ge_flush_r(int why);
/* Direct3D renderer (ge_d3d.inc) */
static int g_gd;                          /* 1: drawing with Direct3D WARP */
struct GdTarget; struct GdTex;
static struct GdTarget *gd_target_new(int W, int H);
static void gd_target_free(struct GdTarget *g);
static void gd_target_upload(struct GdTarget *g, const u32 *px);
static void gd_target_download(struct GdTarget *g, u32 *px);
static void gd_tex_free(struct GdTex *t);
static void *g_defer[4096];
static int g_ndefer;
static void defer_free(void *p) { if (!p) return; if (g_ndefer == 4096) ge_flush_r(6); g_defer[g_ndefer++] = p; }

static int bpp_of_fb(int fmt) { return fmt == 3 ? 4 : 2; }

static u32 fb_to_argb(u32 p, int fmt)
{
    u32 r, g, b, a;
    switch (fmt) {
    case 0: r = (p & 31) << 3; g = ((p >> 5) & 63) << 2; b = ((p >> 11) & 31) << 3; a = 255; r |= r >> 5; g |= g >> 6; b |= b >> 5; break;
    case 1: r = (p & 31) << 3; g = ((p >> 5) & 31) << 3; b = ((p >> 10) & 31) << 3; a = (p >> 15) ? 255 : 0; r |= r >> 5; g |= g >> 5; b |= b >> 5; break;
    case 2: r = (p & 15) * 17; g = ((p >> 4) & 15) * 17; b = ((p >> 8) & 15) * 17; a = ((p >> 12) & 15) * 17; break;
    default: r = p & 255; g = (p >> 8) & 255; b = (p >> 16) & 255; a = p >> 24; break;
    }
    return (a << 24) | (r << 16) | (g << 8) | b;
}

static u32 argb_to_fb(u32 c, int fmt)
{
    u32 a = c >> 24, r = (c >> 16) & 255, g = (c >> 8) & 255, b = c & 255;
    switch (fmt) {
    case 0: return (r >> 3) | ((g >> 2) << 5) | ((b >> 3) << 11);
    case 1: return (r >> 3) | ((g >> 3) << 5) | ((b >> 3) << 10) | ((a >> 7) << 15);
    case 2: return (r >> 4) | ((g >> 4) << 4) | ((b >> 4) << 8) | ((a >> 4) << 12);
    default: return r | (g << 8) | (b << 16) | (a << 24);
    }
}

static u32 target_bytes(Target *t) { return (u32)(t->stride * t->h * bpp_of_fb(t->fmt)); }

/* Shrink the high-resolution copy into VRAM (each VRAM pixel takes the centre sample). */
/* Drawing writes every pixel through to VRAM as it goes (the centre sample of each
   high-resolution block), so VRAM always holds what the PSP would have, and the copy is
   never flushed over memory the game itself wrote in the meantime. The game uses VRAM as
   scratch space while loading levels, so a flush of a stale copy corrupts its data. */
static u64 vram_hash(Target *t);
/* With Direct3D, drawing stays in Direct3D: VRAM is written when something reads it. */
u64 g_perf_down_us, g_perf_downs, g_perf_newrt_us, g_perf_newrts, g_perf_submit_us;
static void target_to_vram(Target *t)
{
    if (!g_gd || !t->gd || !t->gpu_dirty) return;
    ge_flush_r(13);
    u64 t0 = now_us();
    gd_target_download(t->gd, t->color);
    g_perf_down_us += now_us() - t0; g_perf_downs++;
    { void prof_readback(void *who, u32 addr, int fmt); prof_readback(__builtin_return_address(0), t->addr, t->fmt); }
    int s = t->s, h = s >> 1, W = t->w * s, bpp = bpp_of_fb(t->fmt);
    for (int y = 0; y < t->h; y++)
        for (int x = 0; x < t->w; x++) {
            u32 col = t->color[(y * s + h) * W + x * s + h];
            u32 a = t->addr + (u32)((y * t->stride + x) * bpp);
            if (bpp == 4) SW(a, argb_to_fb(col, 3)); else SH(a, (u16)argb_to_fb(col, t->fmt));
        }
    t->vhash = vram_hash(t);
    t->gpu_dirty = 0;
}

static u64 vram_hash(Target *t)
{
    const u8 *p = PTR(t->addr);
    size_t n = target_bytes(t) & ~7u;
    u64 h = 0x9E3779B97F4A7C15ull;
    for (size_t i = 0; i < n; i += 8) { u64 x; memcpy(&x, p + i, 8); h = (h ^ x) * 0x100000001B3ull; h ^= h >> 31; }
    return h;
}

/* Load VRAM into the copy (after the game or a block transfer wrote VRAM itself). */
static void vram_to_target(Target *t)
{
    t->write_version = ++g_target_write_clock;
    int s = t->s, W = t->w * s, bpp = bpp_of_fb(t->fmt);
    for (int y = 0; y < t->h; y++)
        for (int x = 0; x < t->w; x++) {
            u32 a = t->addr + (u32)((y * t->stride + x) * bpp);
            u32 col = fb_to_argb(bpp == 4 ? LW(a) : LHU(a), t->fmt);
            for (int yy = 0; yy < s; yy++)
                for (int xx = 0; xx < s; xx++) t->color[(y * s + yy) * W + x * s + xx] = col;
        }
    t->vhash = vram_hash(t);
    if (g_gd && t->gd) { gd_target_upload(t->gd, t->color); t->gpu_dirty = 0; }
}

/* If the game changed this target's VRAM since the GE last saw it, take the game's version. */
static void target_check(Target *t)
{
    ge_flush_r(1);
    u64 t0 = now_us();
    if (vram_hash(t) != t->vhash) vram_to_target(t);
    g_perf_check += now_us() - t0;
}

static Target *find_target(u32 addr)
{
    addr = 0x04000000u | (addr & 0x1FFFFF);
    for (int i = 0; i < MAX_TARGETS; i++) if (g_rt[i].color && g_rt[i].addr == addr) return &g_rt[i];
    return NULL;
}

/* Any target whose VRAM range overlaps [lo, hi). */
static void sync_targets_overlapping(u32 lo, u32 hi, int to_vram)
{
    hi = (0x04000000u | (lo & 0x1FFFFF)) + (hi - lo);
    lo = 0x04000000u | (lo & 0x1FFFFF);
    /* only finish the queue when queued draws write to this memory */
    for (int i = 0; i < MAX_TARGETS; i++) {
        Target *t = &g_rt[i];
        if (t->color && t->queued && lo < t->addr + target_bytes(t) && t->addr < hi) { ge_flush_r(2); break; }
    }
    for (int i = 0; i < MAX_TARGETS; i++) {
        Target *t = &g_rt[i];
        if (!t->color) continue;
        if (lo < t->addr + target_bytes(t) && t->addr < hi) {
            if (to_vram) target_to_vram(t);
            else vram_to_target(t);
        }
    }
}

static Target *get_target(u32 addr, int stride, int fmt)
{
    addr = 0x04000000u | (addr & 0x1FFFFF);
    Target *t = find_target(addr);
    int want = g_set.scale;
    int post_draws = 0, not_post = 0;
    if (t) {
        int disp_was_shown(u32 addr);
        post_draws = t->post_draws; not_post = t->not_post;
        if (g_gd && post_draws >= 16 && !not_post && !disp_was_shown(addr) && !getenv("NATIVE_FULL_POST")) want = 1;
    }
    if (t && t->stride == stride && t->fmt == fmt && t->s == want) { t->last_used = g_frame; return t; }
    ge_flush_r(3);                                  /* queued draws may still use the target being replaced */
    u64 nt0 = now_us();
    /* The target changes its format or size and is loaded again from VRAM below: what was drawn into
       it has to be there first. Without this the glow pass lost the first of its eight strips. */
    if (t) target_to_vram(t);
    if (!t) {
        Target *old = NULL;
        for (int i = 0; i < MAX_TARGETS; i++) {
            if (!g_rt[i].color) { t = &g_rt[i]; break; }
            if (!old || g_rt[i].last_used < old->last_used) old = &g_rt[i];
        }
        if (!t) { t = old; target_to_vram(t); }
    }
    free(t->color); free(t->depth);
    if (t->gd) gd_target_free(t->gd);
    memset(t, 0, sizeof *t);
    t->addr = addr; t->stride = stride ? stride : 512; t->fmt = fmt; t->s = want;
    t->post_draws = post_draws; t->not_post = not_post;     /* a new format is still the same effect buffer */
    t->w = t->stride > 512 ? 512 : t->stride;
    if (t->w > 480) t->w = 480;
    t->h = t->stride >= 480 ? 272 : t->stride;
    if (t->addr + target_bytes(t) > 0x04200000u) t->h = (int)((0x04200000u - t->addr) / (u32)(t->stride * bpp_of_fb(fmt)));
    if (t->h < 1) t->h = 1;
    t->write_version = ++g_target_write_clock;
    t->color = calloc((size_t)t->w * t->s * t->h * t->s, 4);
    t->depth = calloc((size_t)t->w * t->s * t->h * t->s, 2);
    if (g_gd) t->gd = gd_target_new(t->w * t->s, t->h * t->s);
    vram_to_target(t);
    t->last_used = g_frame;
    g_perf_newrt_us += now_us() - nt0; g_perf_newrts++;
    rt_log("GE: render target %08X, %dx%d (stride %d, format %d), drawn at %dx%d", t->addr, t->w, t->h, t->stride, fmt, t->w * t->s, t->h * t->s);
    return t;
}

/* Test runs: save every render target's high-resolution copy as a BMP. */
static int gd_my_thread(void);
static void ge_dump_targets_to(const char *prefix);
void ge_dump_targets(void) { ge_dump_targets_to(NULL); }
static void ge_dump_targets_to(const char *prefix)
{
    ge_flush_r(4);
    for (int i = 0; i < MAX_TARGETS; i++) {
        Target *t = &g_rt[i];
        if (!t->color) continue;
        if (g_gd && t->gd && gd_my_thread()) gd_target_download(t->gd, t->color);
        char name[MAX_PATH + 64];
        if (prefix) snprintf(name, sizeof name, "%s_target_%08X.bmp", prefix, t->addr);
        else snprintf(name, sizeof name, "native_rt_%08X_f%d.bmp", t->addr, t->fmt);
        FILE *f = fopen(name, "wb");
        if (!f) continue;
        int w = t->w * t->s, h = t->h * t->s;
        u32 size = 54 + (u32)w * h * 4;
        u8 hdr[54] = {'B', 'M'};
        memcpy(hdr + 2, &size, 4); hdr[10] = 54; hdr[14] = 40;
        memcpy(hdr + 18, &w, 4); s32 nh = -h; memcpy(hdr + 22, &nh, 4);
        hdr[26] = 1; hdr[28] = 32;
        fwrite(hdr, 1, 54, f);
        for (int k = 0; k < w * h; k++) { u32 px = t->color[k] | 0xFF000000u; fwrite(&px, 4, 1, f); }
        fclose(f);
    }
}

/* For the screen: the high-resolution copy if there is one. */
int ge_display_image(u32 addr, int stride, int fmt, u32 **pixels, int *w, int *h)
{
    Target *t = find_target(addr);
    if (!t || t->stride != stride) return 0;
    target_check(t);                      /* the game may have drawn this frame itself */
    if (g_gd && t->gd && gd_my_thread()) { ge_flush_r(14); gd_target_download(t->gd, t->color); }
    *pixels = t->color; *w = t->w * t->s; *h = t->h * t->s;
    return 1;
}

/* ------------------------------------------------------------------ helpers */

static float f24(u32 d) { u32 x = d << 8; float f; memcpy(&f, &x, 4); return f; }
static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }
static float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

static u32 rel_addr(u32 data) { return (((base_reg << 8) & 0x0F000000u) | (data & 0x00FFFFFFu)) + offset_addr; }

/* ------------------------------------------------------------------ textures */

typedef struct { u64 key, hash, sample, target_sig; int w, h, bufw, texw, texh; u32 *px; u64 used; u64 seen_list, seen_epoch; struct GdTex *gd; } TexEntry;
/* bumped by anything that can change memory while a list runs: block copies, palette loads, GE interrupts */
static u64 g_mem_epoch = 1;
/* 8 ways per set, least recently used goes: a level's few hundred textures (and the same
   picture with different palettes) live side by side instead of pushing each other out */
#define TEX_WAYS 8
#define TEX_SETS 256
static TexEntry g_tex[TEX_SETS * TEX_WAYS];
static u64 g_clut_hash;               /* fingerprint of the palette, taken when it is loaded */
static u64 g_tex_tick;

/* Most meshes in a display list reuse the same texture on many consecutive draws. The normal
   cache still validates once per list, but repeating it for each tiny primitive costs a large
   part of this game's frame time. Reuse the last entry while guest memory and the display list
   are unchanged. For VRAM textures, also snapshot overlapping render-target versions. */
static struct {
    u64 key, list, epoch, clut;
    u32 addr, bufw;
    int w, h, fmt, swz;
    TexEntry *entry;
    u32 target_addr[MAX_TARGETS];
    u64 target_version[MAX_TARGETS];
} g_last_tex;

static u64 texture_key(u32 addr, int fmt, int w, int h, int swz, u64 clut)
{
    addr = guest_addr(addr);
    u64 key = (u64)addr | ((u64)fmt << 32) | ((u64)w << 36) | ((u64)h << 46) | ((u64)swz << 56);
    if (fmt >= 4 && fmt <= 7) key ^= clut * 0x9E3779B97F4A7C15ull;
    return key;
}

/* A replacement file is named after the texture's decoded pixels, not its address: the game
   loads different textures to the same address (level loads reuse memory), and address-named files put one character's textures on
   another (Anakin drawn with the Apprentice's). */
static u64 texture_pixels_hash(const u32 *px, int w, int h)
{
    u64 hh = 0xCBF29CE484222325ull;
    for (size_t i = 0, n = (size_t)w * h; i < n; i++) { hh ^= px[i]; hh *= 0x100000001B3ull; }
    return hh;
}

static void texture_asset_name(char *name, size_t cap, const u32 *px, int fmt, int w, int h)
{
    snprintf(name, cap, "tex_%016llX_f%d_%dx%d.bmp", (unsigned long long)texture_pixels_hash(px, w, h), fmt, w, h);
}

/* Optional replacement files are ordinary 24-bit or 32-bit BMPs, named from the
   PSP texture address and source format/size. Their own dimensions may be larger. */
static u32 *texture_override(u32 addr, int fmt, int w, int h, const u32 *px0, int *outw, int *outh)
{
    /* Render targets are live images, not art assets; replacing them freezes the frame. */
    if ((guest_addr(addr) & 0x1F000000u) == 0x04000000u) return NULL;
    char name[96], path[MAX_PATH + 128];
    static int have_dir = -1;
    if (have_dir < 0) {
        snprintf(path, sizeof path, "%s\\textures", g_exe_dir);
        DWORD at = GetFileAttributesA(path);
        have_dir = g_set.hd && at != INVALID_FILE_ATTRIBUTES && (at & FILE_ATTRIBUTE_DIRECTORY);
        rt_log("HD textures: %s", have_dir ? "on" : g_set.hd ? "no textures folder" : "off");
    }
    if (!have_dir) return NULL;
    texture_asset_name(name, sizeof name, px0, fmt, w, h);
    snprintf(path, sizeof path, "%s\\textures\\%s", g_exe_dir, name);
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    u8 hdr[54];
    if (fread(hdr, 1, sizeof hdr, f) != sizeof hdr || hdr[0] != 'B' || hdr[1] != 'M') { fclose(f); return NULL; }
    u32 off = (u32)hdr[10] | (u32)hdr[11] << 8 | (u32)hdr[12] << 16 | (u32)hdr[13] << 24;
    u32 dib = (u32)hdr[14] | (u32)hdr[15] << 8 | (u32)hdr[16] << 16 | (u32)hdr[17] << 24;
    s32 iw = (s32)((u32)hdr[18] | (u32)hdr[19] << 8 | (u32)hdr[20] << 16 | (u32)hdr[21] << 24);
    s32 sh = (s32)((u32)hdr[22] | (u32)hdr[23] << 8 | (u32)hdr[24] << 16 | (u32)hdr[25] << 24);
    int bpp = hdr[28] | hdr[29] << 8;
    u32 compression = (u32)hdr[30] | (u32)hdr[31] << 8 | (u32)hdr[32] << 16 | (u32)hdr[33] << 24;
    int ih = sh < 0 ? -sh : sh;
    if (dib < 40 || iw < 1 || ih < 1 || iw > 4096 || ih > 4096 || (u64)iw * ih > 16000000 ||
        (bpp != 24 && bpp != 32) || compression != 0 || (hdr[26] | hdr[27] << 8) != 1) { fclose(f); return NULL; }
    u32 rowbytes = ((u32)iw * (u32)bpp + 31) / 32 * 4;
    u8 *row = malloc(rowbytes);
    u32 *px = malloc((size_t)iw * ih * sizeof *px);
    if (!row || !px || fseek(f, (long)off, SEEK_SET)) { free(row); free(px); fclose(f); return NULL; }
    int top_down = sh < 0;
    for (int y = 0; y < ih; y++) {
        if (fread(row, 1, rowbytes, f) != rowbytes) { free(row); free(px); fclose(f); return NULL; }
        int dy = top_down ? y : ih - 1 - y;
        for (int x = 0; x < iw; x++) {
            u8 *q = row + (size_t)x * (bpp / 8);
            u8 a = bpp == 32 ? q[3] : 255;
            px[(size_t)dy * iw + x] = (u32)a << 24 | (u32)q[2] << 16 | (u32)q[1] << 8 | q[0];
        }
    }
    free(row); fclose(f);
    *outw = iw; *outh = ih;
    return px;
}

static void write_texture_bmp(const char *path, const u32 *px, int w, int h)
{
    FILE *f = fopen(path, "wb");
    if (!f) return;
    u32 size = 54 + (u32)w * h * 4; u8 hdr[54] = {'B', 'M'};
    memcpy(hdr + 2, &size, 4); hdr[10] = 54; hdr[14] = 40; memcpy(hdr + 18, &w, 4);
    s32 nh = -h; memcpy(hdr + 22, &nh, 4); hdr[26] = 1; hdr[28] = 32;
    fwrite(hdr, 1, 54, f); fwrite(px, 4, (size_t)w * h, f); fclose(f);
}

static void dump_texture_if_requested(u32 addr, int fmt, int w, int h, int swz, const u32 *px)
{
    static const char *want; static u64 dumped[4096]; static int ndump, naddr;
    if ((guest_addr(addr) & 0x1F000000u) == 0x04000000u) return;
    if (!want) want = getenv("NATIVE_DUMP_TEX") ? getenv("NATIVE_DUMP_TEX") : "";
    if (!*want || (strcmp(want, "all") && (u32)strtoul(want, NULL, 16) != addr)) return;
    u64 key = texture_key(addr, fmt, w, h, swz, g_clut_hash + cmd[0xC5]);
    if (!strcmp(want, "all")) {
        if (w * h < 256 || ndump >= (int)(sizeof dumped / sizeof dumped[0])) return;
        for (int i = 0; i < ndump; i++) if (dumped[i] == key) return;
        dumped[ndump++] = key;
    } else if (naddr >= 4) return;
    char name[96], path[MAX_PATH + 128];
    texture_asset_name(name, sizeof name, px, fmt, w, h);
    if (!strcmp(want, "all")) {
        snprintf(path, sizeof path, "%s\\textures_dump\\%s", g_exe_dir, name);
        char dir[MAX_PATH + 32]; snprintf(dir, sizeof dir, "%s\\textures_dump", g_exe_dir); CreateDirectoryA(dir, NULL);
    } else {
        snprintf(path, sizeof path, "native_tex_%08X_%d.bmp", addr, naddr++);
        snprintf(name, sizeof name, "%s", path);
    }
    write_texture_bmp(path, px, w, h);
    if (!strcmp(want, "all")) rt_log("texture dump %s (%dx%d)", name, w, h);
    else rt_log("tex dump %s: fmt %d %dx%d swz %d", name, fmt, w, h, swz);
}

static u32 texture_bytes(int fmt, int w, int h, int bufw)
{
    static const int bits[] = {16, 16, 16, 32, 4, 8, 16, 32, 4, 8, 8};
    if (fmt >= 8) return (u32)(((bufw + 3) / 4) * ((h + 3) / 4) * (fmt == 8 ? 8 : 16));
    return (u32)(bufw * h * (fmt <= 10 ? bits[fmt] : 16) / 8);
}

static void texture_targets_snapshot(u32 addr, u32 bytes)
{
    addr = guest_addr(addr);
    u64 end = (u64)addr + bytes;
    for (int i = 0; i < MAX_TARGETS; i++) {
        Target *t = &g_rt[i];
        u64 lo = t->addr, hi = lo + (t->color ? target_bytes(t) : 0);
        if (t->color && (u64)addr < hi && lo < end) {
            g_last_tex.target_addr[i] = t->addr;
            g_last_tex.target_version[i] = t->write_version;
        } else {
            g_last_tex.target_addr[i] = 0;
            g_last_tex.target_version[i] = 0;
        }
    }
}

static int texture_targets_unchanged(u32 addr, u32 bytes)
{
    addr = guest_addr(addr);
    u64 end = (u64)addr + bytes;
    for (int i = 0; i < MAX_TARGETS; i++) {
        Target *t = &g_rt[i];
        u64 lo = t->addr, hi = lo + (t->color ? target_bytes(t) : 0);
        u32 overlap = t->color && (u64)addr < hi && lo < end ? t->addr : 0;
        u64 version = overlap ? t->write_version : 0;
        if (overlap != g_last_tex.target_addr[i] || version != g_last_tex.target_version[i]) return 0;
    }
    return 1;
}

static u64 hash_bytes(const u8 *p, size_t n)
{
    u64 h = 0xcbf29ce484222325ull;
    size_t i = 0;
    for (; i + 8 <= n; i += 8) { u64 x; memcpy(&x, p + i, 8); h = (h ^ x) * 0x100000001b3ull; h ^= h >> 29; }
    for (; i < n; i++) h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

/* Across display lists, validate large textures with 256 spread-out samples before paying for a
   full content hash. VRAM targets are synchronized to guest memory before this lookup, so the
   sample also sees GE writes. Broad texture updates are caught without re-hashing static art. */
static u64 texture_sample(u32 addr, u32 bytes)
{
    const u8 *p = PTR(addr);
    u64 h = 0x9E3779B97F4A7C15ull ^ bytes;
    for (u32 i = 0; i < 256; i++) {
        u32 off = (u32)(((u64)(bytes - 4) * i) / 255);
        u32 v; memcpy(&v, p + off, sizeof v);
        h = (h ^ v) * 0x100000001B3ull;
        h ^= h >> 29;
    }
    return h;
}

/* A framebuffer texture may have changed through Direct3D even when a small local edit falls
   between sample points. Record every overlapping target's write version as part of validation. */
static u64 texture_target_signature(u32 addr, u32 bytes)
{
    addr = guest_addr(addr);
    u64 end = (u64)addr + bytes;
    u64 sig = 0xD6E8FEB86659FD93ull ^ addr ^ ((u64)bytes << 32);
    for (int i = 0; i < MAX_TARGETS; i++) {
        Target *t = &g_rt[i];
        u64 lo = t->addr, hi = lo + (t->color ? target_bytes(t) : 0);
        if (t->color && (u64)addr < hi && lo < end) {
            sig ^= ((u64)t->addr << 17) ^ t->write_version;
            sig *= 0x9E3779B185EBCA87ull;
            sig ^= sig >> 31;
        }
    }
    return sig;
}

static u32 clut_color(u32 idx)
{
    u32 f = cmd[0xC5];
    int fmt = f & 3, shift = (f >> 2) & 31, mask = (f >> 8) & 0xFF, start = (f >> 16) & 31;
    idx = ((idx >> shift) & mask) | (u32)(start << 4);
    if (fmt == 3) return fb_to_argb(clut[idx & 255], 3);
    u16 *c16 = (u16 *)clut;
    return fb_to_argb(c16[idx & 511], fmt);
}

static u32 tex_byte_offset(int x, int y, int bufw, int bpp_bits, int swz)
{
    u32 bx = (u32)x * (u32)bpp_bits / 8u;
    if (!swz) return (u32)y * (u32)bufw * (u32)bpp_bits / 8u + bx;
    u32 rowbytes = (u32)bufw * (u32)bpp_bits / 8u;
    if (rowbytes < 16) rowbytes = 16;
    return ((u32)(y / 8) * (rowbytes / 16) + bx / 16) * 128u + (u32)(y % 8) * 16u + bx % 16;
}

static void decode_dxt(u32 addr, int w, int h, int bufw, int kind, u32 *out)
{
    int blocks_w = (bufw + 3) / 4;
    int bsize = kind == 8 ? 8 : 16;
    for (int by = 0; by < h / 4 || (by == 0 && h < 4); by++)
        for (int bx = 0; bx < w / 4 || (bx == 0 && w < 4); bx++) {
            u8 *b = PTR(addr + (u32)((by * blocks_w + bx) * bsize));
            u8 *cb = kind == 8 ? b : b + 8;         /* colour block: 4-byte indices then two 565 colours */
            u32 idxbits = *(u32 *)cb;
            u16 c0 = *(u16 *)(cb + 4), c1 = *(u16 *)(cb + 6);
            u32 pal[4];
            int r0 = (c0 >> 11) & 31, g0 = (c0 >> 5) & 63, b0 = c0 & 31, r1 = (c1 >> 11) & 31, g1 = (c1 >> 5) & 63, b1 = c1 & 31;
            r0 = r0 << 3 | r0 >> 2; g0 = g0 << 2 | g0 >> 4; b0 = b0 << 3 | b0 >> 2;
            r1 = r1 << 3 | r1 >> 2; g1 = g1 << 2 | g1 >> 4; b1 = b1 << 3 | b1 >> 2;
            pal[0] = 0xFF000000u | (u32)(b0 << 16 | g0 << 8 | r0);
            pal[1] = 0xFF000000u | (u32)(b1 << 16 | g1 << 8 | r1);
            if (c0 > c1 || kind != 8) {
                pal[2] = 0xFF000000u | (u32)(((2 * b0 + b1) / 3) << 16 | ((2 * g0 + g1) / 3) << 8 | (2 * r0 + r1) / 3);
                pal[3] = 0xFF000000u | (u32)(((b0 + 2 * b1) / 3) << 16 | ((g0 + 2 * g1) / 3) << 8 | (r0 + 2 * r1) / 3);
            } else {
                pal[2] = 0xFF000000u | (u32)(((b0 + b1) / 2) << 16 | ((g0 + g1) / 2) << 8 | (r0 + r1) / 2);
                pal[3] = 0;
            }
            for (int py = 0; py < 4; py++)
                for (int px = 0; px < 4; px++) {
                    int x = bx * 4 + px, y = by * 4 + py;
                    if (x >= w || y >= h) continue;
                    u32 col = pal[(idxbits >> (2 * (py * 4 + px))) & 3];
                    if (kind == 9) {
                        u32 a4 = (*(u64 *)b >> (4 * (py * 4 + px))) & 15;
                        col = (col & 0xFFFFFF) | (a4 * 17) << 24;
                    } else if (kind == 10) {
                        u8 a0 = b[6], a1 = b[7];
                        u64 abits = 0; memcpy(&abits, b, 6);
                        int ai = (int)((abits >> (3 * (py * 4 + px))) & 7);
                        u32 av;
                        if (ai == 0) av = a0; else if (ai == 1) av = a1;
                        else if (a0 > a1) av = ((8 - ai) * a0 + (ai - 1) * a1) / 7;
                        else av = ai == 6 ? 0 : ai == 7 ? 255 : ((6 - ai) * a0 + (ai - 1) * a1) / 5;
                        col = (col & 0xFFFFFF) | av << 24;
                    }
                    /* palette entries were built as ABGR; swap to ARGB */
                    out[y * w + x] = (col & 0xFF00FF00u) | ((col >> 16) & 0xFF) | ((col & 0xFF) << 16);
                }
        }
}

u64 g_perf_tex_us, g_perf_vtx_us, g_tex_fast, g_tex_hash, g_tex_hashbytes, g_tex_decode, g_tex_decodepx;
static int g_safe_tex_cache = -1;
static int texture_cache_safe(void)
{
    if (g_safe_tex_cache < 0) g_safe_tex_cache = getenv("NATIVE_SAFE_TEXTURE_CACHE") != NULL;
    return g_safe_tex_cache;
}
static TexEntry *get_texture_inner(void);
static TexEntry *get_texture(void)
{
    u32 addr = (cmd[0xA0] & 0xFFFFF0) | ((cmd[0xA8] << 8) & 0x0F000000u);
    addr = guest_addr(addr);
    int bufw = cmd[0xA8] & 0x7FF;
    int w = 1 << (cmd[0xB8] & 15), h = 1 << ((cmd[0xB8] >> 8) & 15);
    int fmt = cmd[0xC3] & 15, swz = cmd[0xC2] & 1;
    if (w > 512) w = 512;
    if (h > 512) h = 512;
    if (!bufw) bufw = w;
    u64 clut = fmt >= 4 && fmt <= 7 ? (g_clut_hash + cmd[0xC5]) : 0;
    u64 key = texture_key(addr, fmt, w, h, swz, clut);
    u32 bytes = texture_bytes(fmt, w, h, bufw);
    int framebuffer = (addr & 0x1F000000u) == 0x04000000u;
    if (framebuffer && bufw >= 480 && h > 272 && fmt < 8 && !getenv("NATIVE_FULL_TEX_RANGE")) bytes = texture_bytes(fmt, w, 272, bufw);   /* see get_texture_inner */
    if (!texture_cache_safe() && g_last_tex.entry && g_last_tex.entry->px && g_last_tex.entry->key == key &&
        g_last_tex.entry->w == w && g_last_tex.entry->h == h && g_last_tex.entry->seen_list == g_list_serial &&
        g_last_tex.entry->bufw == bufw && g_last_tex.entry->seen_epoch == g_mem_epoch &&
        (!framebuffer || texture_targets_unchanged(addr, bytes)) && g_last_tex.addr == addr && g_last_tex.bufw == bufw &&
        g_last_tex.w == w && g_last_tex.h == h && g_last_tex.fmt == fmt && g_last_tex.swz == swz &&
        g_last_tex.clut == clut && g_last_tex.list == g_list_serial && g_last_tex.epoch == g_mem_epoch) {
        g_last_tex.entry->used = ++g_tex_tick;
        g_tex_fast++;
        return g_last_tex.entry;
    }

    u64 t0 = now_us();
    TexEntry *e = get_texture_inner();
    g_perf_tex_us += now_us() - t0;
    if (e && e->px && e->key == key && e->w == w && e->h == h && e->bufw == bufw) {
        g_last_tex.key = key; g_last_tex.list = g_list_serial; g_last_tex.epoch = g_mem_epoch; g_last_tex.clut = clut;
        g_last_tex.addr = addr; g_last_tex.bufw = bufw; g_last_tex.w = w; g_last_tex.h = h;
        g_last_tex.fmt = fmt; g_last_tex.swz = swz; g_last_tex.entry = e;
        texture_targets_snapshot(addr, bytes);
    } else g_last_tex.entry = NULL;
    return e;
}
static TexEntry *get_texture_inner(void)
{
    u32 addr = (cmd[0xA0] & 0xFFFFF0) | ((cmd[0xA8] << 8) & 0x0F000000u);
    addr = guest_addr(addr);
    int bufw = cmd[0xA8] & 0x7FF;
    int w = 1 << (cmd[0xB8] & 15), h = 1 << ((cmd[0xB8] >> 8) & 15);
    int fmt = cmd[0xC3] & 15, swz = cmd[0xC2] & 1;
    static const int bits[] = {16, 16, 16, 32, 4, 8, 16, 32, 4, 8, 8};
    int bpp = fmt <= 10 ? bits[fmt] : 16;
    if (w > 512) w = 512;
    if (h > 512) h = 512;
    if (!bufw) bufw = w;
    u32 bytes = texture_bytes(fmt, w, h, bufw);
    /* a texture inside a framebuffer the GE draws to: bring VRAM up to date first */
    /* A texture in VRAM as wide as the screen is a copy of the screen: the game declares it
       512x512 but uses the top 272 rows. The rows below run into the effect buffers stored
       after it (04154000, 04164000 here); counted as read, each use made Direct3D finish all
       queued drawing and copy those buffers back, 16 times a frame (as PPSSPP does, the
       height is taken as at most the screen's). */
    u32 vram_bytes = bytes;
    if ((addr & 0x1F000000u) == 0x04000000u && bufw >= 480 && h > 272 && fmt < 8 && !getenv("NATIVE_FULL_TEX_RANGE"))
        vram_bytes = texture_bytes(fmt, w, 272, bufw);
    if ((addr & 0x1F000000u) == 0x04000000u) sync_targets_overlapping(addr, addr + vram_bytes, 1);
    u64 target_sig = texture_target_signature(addr, vram_bytes);
    u64 key = texture_key(addr, fmt, w, h, swz, g_clut_hash + cmd[0xC5]);   /* palette is part of the texture */
    TexEntry *set = &g_tex[((key ^ (key >> 23) ^ (key >> 41)) % TEX_SETS) * TEX_WAYS];
    TexEntry *slot = NULL;
    for (int i = 0; i < TEX_WAYS; i++)
        if (set[i].px && set[i].key == key && set[i].w == w && set[i].h == h && set[i].bufw == bufw) { slot = &set[i]; break; }
    g_tex_tick++;
    /* already checked in this list run, and nothing could have changed it since: no need to hash again */
    if (!texture_cache_safe() && slot && (addr & 0x1F000000u) != 0x04000000u && slot->seen_list == g_list_serial && slot->seen_epoch == g_mem_epoch) {
        slot->used = g_tex_tick; g_tex_fast++; return slot;
    }
    if (!texture_cache_safe() && slot && bytes >= 16384 && slot->target_sig == target_sig && slot->sample == texture_sample(addr, bytes)) {
        slot->seen_list = g_list_serial; slot->seen_epoch = g_mem_epoch; slot->used = g_tex_tick; g_tex_fast++; return slot;
    }
    g_tex_hash++; g_tex_hashbytes += bytes;
    u64 hash = hash_bytes(PTR(addr), bytes);
    if (slot && slot->hash == hash) {
        slot->sample = bytes >= 16384 ? texture_sample(addr, bytes) : 0;
        slot->target_sig = target_sig;
        slot->seen_list = g_list_serial; slot->seen_epoch = g_mem_epoch; slot->used = g_tex_tick; return slot;
    }
    if (!slot) {                                 /* a new texture: take the free or least recently used way */
        slot = &set[0];
        for (int i = 0; i < TEX_WAYS; i++) {
            if (!set[i].px) { slot = &set[i]; break; }
            if (set[i].used < slot->used) slot = &set[i];
        }
    }
    defer_free(slot->px);                        /* queued draws may still sample it: freed at the next flush */
    if (slot->gd) { ge_flush_r(6); gd_tex_free(slot->gd); slot->gd = NULL; }
    slot->key = key; slot->hash = hash; slot->w = w; slot->h = h; slot->bufw = bufw;
    slot->texw = w; slot->texh = h;
    slot->sample = bytes >= 16384 ? texture_sample(addr, bytes) : 0; slot->target_sig = target_sig; slot->used = g_tex_tick;
    slot->seen_list = g_list_serial; slot->seen_epoch = g_mem_epoch;
    g_tex_decode++; g_tex_decodepx += (u64)w * h;
    { static int nlog; if (getenv("NATIVE_LOG_TEX") && w * h >= 65536 && nlog < 200) { nlog++;
        rt_log("tex decode %08X fmt %d %dx%d bufw %d swz %d bytes %u list %llu", addr, fmt, w, h, bufw, swz, bytes, (unsigned long long)g_list_serial); } }
    slot->px = malloc((size_t)w * h * 4);
    u32 *o = slot->px;
    if (fmt >= 8) { memset(o, 0, (size_t)w * h * 4); decode_dxt(addr, w, h, bufw, fmt, o); goto decoded; }
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            u32 off = tex_byte_offset(x, y, bufw, bpp, swz), p;
            u8 *src = PTR(addr + off);
            switch (fmt) {
            case 0: case 1: case 2: p = fb_to_argb(*(u16 *)src, fmt); break;
            case 3: p = fb_to_argb(*(u32 *)src, 3); break;
            case 4: p = clut_color((*src >> ((x & 1) * 4)) & 15); break;
            case 5: p = clut_color(*src); break;
            case 6: p = clut_color(*(u16 *)src); break;
            default: p = clut_color(*(u32 *)src); break;
            }
            o[y * w + x] = p;
        }
decoded:
    dump_texture_if_requested(addr, fmt, w, h, swz, slot->px);
    int ow = w, oh = h;
    u32 *replacement = texture_override(addr, fmt, w, h, slot->px, &ow, &oh);
    if (replacement) {
        char nm[96]; texture_asset_name(nm, sizeof nm, slot->px, fmt, w, h);
        free(slot->px); slot->px = replacement; slot->texw = ow; slot->texh = oh;
        rt_log("HD texture: %08X f%d %dx%d -> %dx%d (%s)", guest_addr(addr), fmt, w, h, ow, oh, nm);
    }
    return slot;
}

/* ------------------------------------------------------------------ vertices */

typedef struct {
    float x, y, z, w;        /* clip space, or screen space after projection */
    float u, v, q;           /* texture coords (q for projective mapping) */
    float r, g, b, a;        /* 0..255 */
    float fog;               /* 1 = no fog */
    float vz;                /* view-space z, for fog */
} Vtx;

static int sz_of(int fmt, const int *t) { return t[fmt]; }

typedef struct { int size, wo, to, co, no, po; int wfmt, tfmt, cfmt, nfmt, pfmt, nw, nm, through, align; } VFmt;

static VFmt vfmt_decode(u32 vt)
{
    static const int wsz[] = {0, 1, 2, 4}, tsz[] = {0, 2, 4, 8}, csz[] = {0, 0, 0, 0, 2, 2, 2, 4}, nsz[] = {0, 3, 6, 12}, psz[] = {0, 3, 6, 12};
    static const int wal[] = {1, 1, 2, 4}, tal[] = {1, 1, 2, 4}, cal[] = {1, 1, 1, 1, 2, 2, 2, 4}, nal[] = {1, 1, 2, 4};
    VFmt f;
    memset(&f, 0, sizeof f);
    f.tfmt = vt & 3; f.cfmt = (vt >> 2) & 7; f.nfmt = (vt >> 5) & 3; f.pfmt = (vt >> 7) & 3;
    f.wfmt = (vt >> 9) & 3; f.nw = ((vt >> 14) & 7) + 1; f.nm = ((vt >> 18) & 7) + 1; f.through = (vt >> 23) & 1;
    int off = 0, al = 1;
#define PLACE(o, sz, a) do { if (sz) { off = (off + (a) - 1) & ~((a) - 1); o = off; off += sz; if ((a) > al) al = (a); } } while (0)
    PLACE(f.wo, f.wfmt ? wsz[f.wfmt] * f.nw : 0, wal[f.wfmt]);
    PLACE(f.to, tsz[f.tfmt], tal[f.tfmt]);
    PLACE(f.co, csz[f.cfmt], cal[f.cfmt]);
    PLACE(f.no, nsz[f.nfmt], nal[f.nfmt]);
    PLACE(f.po, psz[f.pfmt], nal[f.pfmt]);
#undef PLACE
    f.align = al;
    f.size = (off + al - 1) & ~(al - 1);
    (void)sz_of;
    return f;
}

static float rd(const u8 *p, int fmt, int i, int is_signed, float scale_ns, int through)
{
    switch (fmt) {
    case 1: { float x = is_signed ? (float)((s8 *)p)[i] : (float)p[i]; return through ? x : x * scale_ns / 128.0f; }
    case 2: { float x = is_signed ? (float)((s16 *)p)[i] : (float)((u16 *)p)[i]; return through ? x : x * scale_ns / 32768.0f; }
    case 3: return ((float *)p)[i];
    }
    return 0;
}

static void mul43(const float *m, const float *v, float *o)
{
    o[0] = m[0] * v[0] + m[3] * v[1] + m[6] * v[2] + m[9];
    o[1] = m[1] * v[0] + m[4] * v[1] + m[7] * v[2] + m[10];
    o[2] = m[2] * v[0] + m[5] * v[1] + m[8] * v[2] + m[11];
}

static void mul43n(const float *m, const float *v, float *o)
{
    o[0] = m[0] * v[0] + m[3] * v[1] + m[6] * v[2];
    o[1] = m[1] * v[0] + m[4] * v[1] + m[7] * v[2];
    o[2] = m[2] * v[0] + m[5] * v[1] + m[8] * v[2];
}

static void unpack_color(u32 c, float *rgba)
{
    rgba[0] = (float)(c & 255); rgba[1] = (float)((c >> 8) & 255); rgba[2] = (float)((c >> 16) & 255); rgba[3] = (float)(c >> 24);
}

static void light_vertex(const float *pos, const float *nrm, float *col)
{
    float ma[4], md[4], ms[4], em[4], amb[4];
    u32 upd = cmd[0x53];
    unpack_color(cmd[0x55] | (cmd[0x58] << 24), ma);
    unpack_color(cmd[0x56], md);
    unpack_color(cmd[0x57], ms);
    unpack_color(cmd[0x54], em);
    unpack_color(cmd[0x5C] | (cmd[0x5D] << 24), amb);
    if (upd & 1) memcpy(ma, col, sizeof ma);
    if (upd & 2) { md[0] = col[0]; md[1] = col[1]; md[2] = col[2]; }
    if (upd & 4) { ms[0] = col[0]; ms[1] = col[1]; ms[2] = col[2]; }
    float out[4] = {em[0] + amb[0] * ma[0] / 255, em[1] + amb[1] * ma[1] / 255, em[2] + amb[2] * ma[2] / 255, amb[3] * ma[3] / 255};
    float spec[3] = {0};
    float shin = f24(cmd[0x5B]);
    for (int l = 0; l < 4; l++) {
        if (!(cmd[0x18 + l] & 1)) continue;
        int type = (cmd[0x5F + l] >> 8) & 3, kind = cmd[0x5F + l] & 3;
        float lp[3] = {f24(cmd[0x63 + 3 * l]), f24(cmd[0x64 + 3 * l]), f24(cmd[0x65 + 3 * l])};
        float L[3], att = 1.0f;
        if (type == 0) { L[0] = lp[0]; L[1] = lp[1]; L[2] = lp[2]; }
        else {
            L[0] = lp[0] - pos[0]; L[1] = lp[1] - pos[1]; L[2] = lp[2] - pos[2];
            float d = sqrtf(L[0] * L[0] + L[1] * L[1] + L[2] * L[2]);
            float k0 = f24(cmd[0x7B + 3 * l]), k1 = f24(cmd[0x7C + 3 * l]), k2 = f24(cmd[0x7D + 3 * l]);
            float den = k0 + k1 * d + k2 * d * d;
            att = den > 0 ? clampf(1.0f / den, 0, 1) : 1.0f;
            if (d > 0) { L[0] /= d; L[1] /= d; L[2] /= d; }
            if (type == 2) {
                float sd[3] = {f24(cmd[0x6F + 3 * l]), f24(cmd[0x70 + 3 * l]), f24(cmd[0x71 + 3 * l])};
                float sl = sqrtf(sd[0] * sd[0] + sd[1] * sd[1] + sd[2] * sd[2]);
                float cosang = sl > 0 ? -(L[0] * sd[0] + L[1] * sd[1] + L[2] * sd[2]) / sl : 1;
                if (cosang < f24(cmd[0x8B + l])) att = 0;
                else att *= powf(cosang, f24(cmd[0x87 + l]));
            }
        }
        float ll = sqrtf(L[0] * L[0] + L[1] * L[1] + L[2] * L[2]);
        if (type == 0 && ll > 0) { L[0] /= ll; L[1] /= ll; L[2] /= ll; }
        float ndl = nrm[0] * L[0] + nrm[1] * L[1] + nrm[2] * L[2];
        if (ndl < 0) ndl = 0;
        float la[4], ld[4], ls[4];
        unpack_color(cmd[0x8F + 3 * l], la);
        unpack_color(cmd[0x90 + 3 * l], ld);
        unpack_color(cmd[0x91 + 3 * l], ls);
        for (int k = 0; k < 3; k++)
            out[k] += att * (la[k] * ma[k] / 255 + ld[k] * md[k] / 255 * ndl);
        if (kind >= 1 && ndl > 0) {
            float H[3] = {L[0], L[1], L[2] + 1.0f};
            float hl = sqrtf(H[0] * H[0] + H[1] * H[1] + H[2] * H[2]);
            float ndh = hl > 0 ? (nrm[0] * H[0] + nrm[1] * H[1] + nrm[2] * H[2]) / hl : 0;
            if (ndh > 0) {
                float sp = powf(ndh, shin);
                for (int k = 0; k < 3; k++) spec[k] += att * ls[k] * ms[k] / 255 * sp;
            }
        }
    }
    int separate = cmd[0x5E] & 1;
    for (int k = 0; k < 3; k++) col[k] = clampf(out[k] + (separate ? 0 : spec[k]), 0, 255);
    col[3] = clampf(out[3], 0, 255);
}

static void read_vertex(const VFmt *f, u32 addr, Vtx *o, float *raw_pos_out)
{
    const u8 *p = PTR(addr);
    float pos[3] = {0}, nrm[3] = {0, 0, 1}, uv[2] = {0, 0}, col[4] = {255, 255, 255, 255};
    float w[8] = {0};
    int nm = f->nm > 1 ? f->nm : 1;
    /* morphing: the vertex repeats nm times; blend with the morph weights */
    for (int m = 0; m < nm; m++) {
        const u8 *q = p + m * f->size;
        float mw = nm > 1 ? morphw[m] : 1.0f;
        if (m == 0 && f->wfmt) for (int i = 0; i < f->nw; i++) w[i] = rd(q + f->wo, f->wfmt, i, 0, 1.0f, 0);
        if (f->tfmt) { uv[0] += mw * rd(q + f->to, f->tfmt, 0, 0, 1.0f, f->through); uv[1] += mw * rd(q + f->to, f->tfmt, 1, 0, 1.0f, f->through); }
        else if (m == 0) { uv[0] = uv[1] = 0; }
        if (f->cfmt) {
            float cc[4];
            if (f->cfmt == 7) unpack_color(*(u32 *)(q + f->co), cc);
            else { u32 c16 = *(u16 *)(q + f->co); unpack_color(fb_to_argb(c16, f->cfmt - 4), cc); float t = cc[0]; cc[0] = cc[2]; cc[2] = t; }
            if (m == 0) for (int k = 0; k < 4; k++) col[k] = 0;
            for (int k = 0; k < 4; k++) col[k] += mw * cc[k];
        }
        if (f->nfmt) for (int k = 0; k < 3; k++) { if (m == 0) nrm[k] = 0; nrm[k] += mw * rd(q + f->no, f->nfmt, k, 1, 1.0f, 0); }
        for (int k = 0; k < 3; k++) { float v = rd(q + f->po, f->pfmt, k, 1, 1.0f, f->through); pos[k] += mw * v; }
    }
    if (!f->cfmt) unpack_color(cmd[0x55] | (cmd[0x58] << 24), col);   /* material ambient as the default colour */
    o->fog = 1.0f;
    if (f->through) {
        o->x = pos[0]; o->y = pos[1]; o->z = pos[2]; o->w = 1.0f;
        o->u = uv[0]; o->v = uv[1]; o->q = 1.0f;
        o->r = col[0]; o->g = col[1]; o->b = col[2]; o->a = col[3];
        return;
    }
    /* skinning */
    if (f->wfmt) {
        float sp[3] = {0}, sn[3] = {0};
        for (int i = 0; i < f->nw; i++) {
            if (w[i] == 0) continue;
            float tp[3], tn[3];
            mul43(bones[i], pos, tp); mul43n(bones[i], nrm, tn);
            for (int k = 0; k < 3; k++) { sp[k] += w[i] * tp[k]; sn[k] += w[i] * tn[k]; }
        }
        memcpy(pos, sp, sizeof pos); memcpy(nrm, sn, sizeof nrm);
    }
    float wp[3], wn[3], vp[3];
    mul43(worldm, pos, wp);
    mul43n(worldm, nrm, wn);
    if (cmd[0x51] & 1) { wn[0] = -wn[0]; wn[1] = -wn[1]; wn[2] = -wn[2]; }
    float nl = sqrtf(wn[0] * wn[0] + wn[1] * wn[1] + wn[2] * wn[2]);
    if (nl > 0) { wn[0] /= nl; wn[1] /= nl; wn[2] /= nl; }
    if (raw_pos_out) memcpy(raw_pos_out, wp, sizeof wp);
    mul43(viewm, wp, vp);
    o->x = projm[0] * vp[0] + projm[4] * vp[1] + projm[8] * vp[2] + projm[12];
    o->y = projm[1] * vp[0] + projm[5] * vp[1] + projm[9] * vp[2] + projm[13];
    o->z = projm[2] * vp[0] + projm[6] * vp[1] + projm[10] * vp[2] + projm[14];
    o->w = projm[3] * vp[0] + projm[7] * vp[1] + projm[11] * vp[2] + projm[15];
    o->vz = vp[2];
    if (cmd[0x17] & 1) light_vertex(wp, wn, col);
    o->r = col[0]; o->g = col[1]; o->b = col[2]; o->a = col[3];
    /* texture coordinates */
    int mapmode = cmd[0xC0] & 3;
    if (mapmode == 0) {
        o->u = uv[0] * f24(cmd[0x48]) + f24(cmd[0x4A]);
        o->v = uv[1] * f24(cmd[0x49]) + f24(cmd[0x4B]);
        o->q = 1.0f;
    } else if (mapmode == 1) {
        int src = (cmd[0xC0] >> 8) & 3;
        float in[3];
        if (src == 0) memcpy(in, pos, sizeof in);
        else if (src == 1) { in[0] = uv[0]; in[1] = uv[1]; in[2] = 0; }
        else { memcpy(in, nrm, sizeof in); }
        float tq[3];
        mul43(tgenm, in, tq);
        o->u = tq[0]; o->v = tq[1]; o->q = tq[2];
        if (o->q == 0) o->q = 1;
        o->u /= o->q; o->v /= o->q; o->q = 1;
    } else {
        int l0 = cmd[0xC1] & 3, l1 = (cmd[0xC1] >> 8) & 3;
        float L0[3] = {f24(cmd[0x63 + 3 * l0]), f24(cmd[0x64 + 3 * l0]), f24(cmd[0x65 + 3 * l0])};
        float L1[3] = {f24(cmd[0x63 + 3 * l1]), f24(cmd[0x64 + 3 * l1]), f24(cmd[0x65 + 3 * l1])};
        float a = sqrtf(L0[0] * L0[0] + L0[1] * L0[1] + L0[2] * L0[2]), b = sqrtf(L1[0] * L1[0] + L1[1] * L1[1] + L1[2] * L1[2]);
        o->u = (1.0f + (a > 0 ? (wn[0] * L0[0] + wn[1] * L0[1] + wn[2] * L0[2]) / a : 0)) * 0.5f;
        o->v = (1.0f + (b > 0 ? (wn[0] * L1[0] + wn[1] * L1[1] + wn[2] * L1[2]) / b : 0)) * 0.5f;
        o->q = 1;
    }
    if (cmd[0x1F] & 1) {
        float fe = f24(cmd[0xCD]), fs = f24(cmd[0xCE]);
        o->fog = clampf((vp[2] + fe) * fs, 0, 1);
    }
}

/* clip space -> screen (in high-resolution pixels) */
static int to_screen(Vtx *v, int s)
{
    if (v->w <= 0) return 0;
    float iw = 1.0f / v->w;
    float sx = v->x * iw * f24(cmd[0x42]) + f24(cmd[0x45]);
    float sy = v->y * iw * f24(cmd[0x43]) + f24(cmd[0x46]);
    float sz = v->z * iw * f24(cmd[0x44]) + f24(cmd[0x47]);
    v->x = (sx - (float)(cmd[0x4C] & 0xFFFF) / 16.0f) * s;
    v->y = (sy - (float)(cmd[0x4D] & 0xFFFF) / 16.0f) * s;
    v->z = sz;
    v->w = iw;                       /* keep 1/w for perspective-correct texturing */
    return 1;
}

/* ------------------------------------------------------------------ pixels */

static int ztest(int f, u16 src, u16 dst)
{
    switch (f) {
    case 0: return 0; case 1: return 1; case 2: return src == dst; case 3: return src != dst;
    case 4: return src < dst; case 5: return src <= dst; case 6: return src > dst; default: return src >= dst;
    }
}

static int atest(int f, int a, int ref)
{
    switch (f) {
    case 0: return 0; case 1: return 1; case 2: return a == ref; case 3: return a != ref;
    case 4: return a < ref; case 5: return a <= ref; case 6: return a > ref; default: return a >= ref;
    }
}

static void blend_factor(int k, int is_src, const int *s, const int *d, u32 fix, int *out)
{
    int fx[3] = {(int)(fix & 255), (int)((fix >> 8) & 255), (int)((fix >> 16) & 255)};
    for (int i = 0; i < 3; i++) {
        int v;
        switch (k) {
        case 0: v = is_src ? d[i] : s[i]; break;
        case 1: v = 255 - (is_src ? d[i] : s[i]); break;
        case 2: v = s[3]; break;
        case 3: v = 255 - s[3]; break;
        case 4: v = d[3]; break;
        case 5: v = 255 - d[3]; break;
        case 6: v = 2 * s[3]; break;
        case 7: v = 2 * (255 - s[3]); break;
        case 8: v = 2 * d[3]; break;
        case 9: v = 2 * (255 - d[3]); break;
        default: v = fx[i]; break;
        }
        out[i] = v;
    }
}

typedef struct {
    Target *t;
    int s, clear, clear_bits;
    int tex_vram;       /* the texture is video memory read in another format (one colour channel as palette indices, depth) */
    int tex_on, tex_w, tex_h, uv_w, uv_h, tex_linear, clamp_u, clamp_v, tfunc, talpha, tdouble;
    u32 *tex;
    float tenv[3];
    int blend_on, bsrc, bdst, beq; u32 fixa, fixb;
    int atest_on, afunc, aref, amask;
    int ztest_on, zfunc, zwrite;
    int stencil_on, sfunc, sref, smask, sfail, szfail, szpass;
    int fog_on; float fogc[3];
    u32 rgbmask, amaskw;
    int sx0, sy0, sx1, sy1;          /* scissor, high-res pixels, inclusive */
    int flat;
    int colortest_on;
    int cull_on, cull_cw;
    Target *tex_rt;                  /* Direct3D: texture is this render target */
    void *gd_tex;                    /* Direct3D: the texture */
    float uvxf[4];                   /* Direct3D: texture coordinate scale and offset */
    int depal, dp_shift, dp_mask, dp_start;   /* Direct3D: render target read through the palette */
    void *gd_pal;                    /* Direct3D: that palette */
} Raster;

static Raster R;

#include "ge_d3d.inc"
static int gd_my_thread(void) { return GetCurrentThreadId() == g_gd_thread; }

static u32 sample_tex(const Raster *Q, float u, float v)
{
    int w = Q->tex_w, h = Q->tex_h;
    float fu = u * w - 0.5f, fv = v * h - 0.5f;
    if (!Q->tex_linear) {
        int x = (int)floorf(u * w), y = (int)floorf(v * h);
        x = Q->clamp_u ? clampi(x, 0, w - 1) : x & (w - 1);
        y = Q->clamp_v ? clampi(y, 0, h - 1) : y & (h - 1);
        return Q->tex[y * w + x];
    }
    int x0 = (int)floorf(fu), y0 = (int)floorf(fv);
    int fx = (int)((fu - x0) * 256), fy = (int)((fv - y0) * 256);
    int x1 = x0 + 1, y1 = y0 + 1;
    if (Q->clamp_u) { x0 = clampi(x0, 0, w - 1); x1 = clampi(x1, 0, w - 1); } else { x0 &= w - 1; x1 &= w - 1; }
    if (Q->clamp_v) { y0 = clampi(y0, 0, h - 1); y1 = clampi(y1, 0, h - 1); } else { y0 &= h - 1; y1 &= h - 1; }
    u32 a = Q->tex[y0 * w + x0], b = Q->tex[y0 * w + x1], c2 = Q->tex[y1 * w + x0], d = Q->tex[y1 * w + x1];
    u32 out = 0;
    for (int sh = 0; sh < 32; sh += 8) {
        int ca = (a >> sh) & 255, cb = (b >> sh) & 255, cc = (c2 >> sh) & 255, cd = (d >> sh) & 255;
        int top = ca * (256 - fx) + cb * fx, bot = cc * (256 - fx) + cd * fx;
        out |= (u32)(((top * (256 - fy) + bot * fy) >> 16) & 255) << sh;
    }
    return out;
}

static void stencil_op(const Raster *Q, int op, u32 *px)
{
    u32 st = *px >> 24;
    switch (op) {
    case 0: return;                          /* keep */
    case 1: st = 0; break;
    case 2: st = (u32)Q->sref; break;
    case 3: st = ~st & 255; break;
    case 4: st = st < 255 ? st + 1 : 255; break;
    case 5: st = st ? st - 1 : 0; break;
    }
    *px = (*px & 0xFFFFFF) | (st << 24);
}

/* Write a pixel through to VRAM when it is the centre sample of its high-resolution block. */
static inline void write_through(const Raster *Q, int x, int y, u32 col)
{
    Target *t = Q->t;
    int s = t->s, h = s >> 1;
    if (x % s != h || y % s != h) return;
    u32 a = t->addr + (u32)(((y / s) * t->stride + x / s) * bpp_of_fb(t->fmt));
    if (t->fmt == 3) SW(a, argb_to_fb(col, 3)); else SH(a, (u16)argb_to_fb(col, t->fmt));
}

static inline void shade_pixel(const Raster *Q, int x, int y, float z, float r, float g, float b, float a, float u, float v, float fog)
{
    Target *t = Q->t;
    int W = t->w * t->s;
    u32 *px = &t->color[y * W + x];
    u16 *dp = &t->depth[y * W + x];
    u16 zi = (u16)clampi((int)z, 0, 65535);
    int c[4] = {clampi((int)r, 0, 255), clampi((int)g, 0, 255), clampi((int)b, 0, 255), clampi((int)a, 0, 255)};
    if (Q->clear) {
        u32 col = (u32)c[3] << 24 | (u32)c[0] << 16 | (u32)c[1] << 8 | (u32)c[2];
        u32 keep = 0;
        if (!(Q->clear_bits & 1)) keep |= 0x00FFFFFF;
        if (!(Q->clear_bits & 2)) keep |= 0xFF000000;
        *px = (*px & keep) | (col & ~keep);
        write_through(Q, x, y, *px);
        if (Q->clear_bits & 4) *dp = zi;
        return;
    }
    if (Q->tex_on) {
        u32 tc = sample_tex(Q, u, v);
        int ta = (int)(tc >> 24), tr = (tc >> 16) & 255, tg = (tc >> 8) & 255, tb = tc & 255;
        int tcol[3] = {tr, tg, tb};
        for (int k = 0; k < 3; k++) {
            switch (Q->tfunc) {
            case 0: c[k] = c[k] * tcol[k] / 255; break;
            case 1: c[k] = Q->talpha ? (c[k] * (255 - ta) + tcol[k] * ta) / 255 : tcol[k]; break;
            case 2: c[k] = (c[k] * (255 - tcol[k]) + (int)Q->tenv[k] * tcol[k]) / 255; break;
            case 3: c[k] = tcol[k]; break;
            default: c[k] = c[k] + tcol[k]; break;
            }
            if (Q->tdouble) c[k] *= 2;
            if (c[k] > 255) c[k] = 255;
        }
        if (Q->talpha) {
            if (Q->tfunc == 0 || Q->tfunc == 2 || Q->tfunc == 4) c[3] = c[3] * ta / 255;
            else if (Q->tfunc == 3) c[3] = ta;
        }
    }
    if (Q->fog_on && fog < 1.0f) {
        for (int k = 0; k < 3; k++) c[k] = (int)(c[k] * fog + Q->fogc[k] * (1.0f - fog));
    }
    if (Q->atest_on && !atest(Q->afunc, c[3] & Q->amask, Q->aref & Q->amask)) return;
    if (Q->stencil_on) {
        int st = (int)(*px >> 24) & Q->smask, ref = Q->sref & Q->smask;
        if (!atest(Q->sfunc, ref, st)) { stencil_op(Q, Q->sfail, px); write_through(Q, x, y, *px); return; }
    }
    if (Q->ztest_on && !ztest(Q->zfunc, zi, *dp)) { if (Q->stencil_on) { stencil_op(Q, Q->szfail, px); write_through(Q, x, y, *px); } return; }
    if (Q->stencil_on) stencil_op(Q, Q->szpass, px);
    u32 dst = *px;
    int d[4] = {(int)((dst >> 16) & 255), (int)((dst >> 8) & 255), (int)(dst & 255), (int)(dst >> 24)};
    if (Q->blend_on) {
        int sf[3], df[3];
        blend_factor(Q->bsrc, 1, c, d, Q->fixa, sf);
        blend_factor(Q->bdst, 0, c, d, Q->fixb, df);
        for (int k = 0; k < 3; k++) {
            int s = c[k] * sf[k] / 255, dd = d[k] * df[k] / 255, o;
            switch (Q->beq) {
            case 0: o = s + dd; break;
            case 1: o = s - dd; break;
            case 2: o = dd - s; break;
            case 3: o = c[k] < d[k] ? c[k] : d[k]; break;
            case 4: o = c[k] > d[k] ? c[k] : d[k]; break;
            default: o = c[k] > d[k] ? c[k] - d[k] : d[k] - c[k]; break;
            }
            c[k] = clampi(o, 0, 255);
        }
    }
    u32 out = (u32)c[0] << 16 | (u32)c[1] << 8 | (u32)c[2];
    u32 keep = Q->rgbmask;
    out |= dst & 0xFF000000u;           /* alpha holds the stencil: only stencil operations change it */
    keep |= 0xFF000000u;
    *px = (out & ~keep) | (dst & keep);
    write_through(Q, x, y, *px);
    if (Q->ztest_on && Q->zwrite) *dp = zi;
}

/* ------------------------------------------------------------------ triangles and rectangles */

/* band, nb: this thread draws the 8-row strips with (y / 8) % nb == band. Returns the pixels it shaded. */
static u64 draw_triangle(const Raster *Q, int band, int nb, Vtx a, Vtx b, Vtx c, int through)
{
    u64 npix = 0;
    /* perspective-correct attributes: divide by w (here 1/w is stored in .w) */
    Vtx *v[3] = {&a, &b, &c};
    float area = (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
    if (area == 0) return 0;
    if (!through && Q->cull_on) {
        int cw = area < 0;
        if (Q->cull_cw ? !cw : cw) return 0;
    }
    int minx = (int)floorf(fminf(a.x, fminf(b.x, c.x))), maxx = (int)ceilf(fmaxf(a.x, fmaxf(b.x, c.x)));
    int miny = (int)floorf(fminf(a.y, fminf(b.y, c.y))), maxy = (int)ceilf(fmaxf(a.y, fmaxf(b.y, c.y)));
    minx = clampi(minx, Q->sx0, Q->sx1); maxx = clampi(maxx, Q->sx0, Q->sx1);
    miny = clampi(miny, Q->sy0, Q->sy1); maxy = clampi(maxy, Q->sy0, Q->sy1);
    if (minx > maxx || miny > maxy) return 0;
    float ia = 1.0f / area;
    float uq[3], vq[3], iw[3];
    for (int i = 0; i < 3; i++) {
        iw[i] = through ? 1.0f : v[i]->w;
        uq[i] = v[i]->u * iw[i];
        vq[i] = v[i]->v * iw[i];
    }
    float tw = through ? (float)Q->uv_w : 1.0f, th = through ? (float)Q->uv_h : 1.0f;
    for (int y = miny; y <= maxy; y++) {
        if (((y >> 3) % nb) != band) continue;
        float py = y + 0.5f;
        for (int x = minx; x <= maxx; x++) {
            float px = x + 0.5f;
            float w0 = ((b.x - px) * (c.y - py) - (b.y - py) * (c.x - px)) * ia;
            float w1 = ((c.x - px) * (a.y - py) - (c.y - py) * (a.x - px)) * ia;
            float w2 = 1.0f - w0 - w1;
            if (w0 < 0 || w1 < 0 || w2 < 0) {
                /* top-left rule approximation: accept tiny negatives on shared edges */
                if (w0 < -1e-6f || w1 < -1e-6f || w2 < -1e-6f) continue;
            }
            float z = w0 * a.z + w1 * b.z + w2 * c.z;
            float r, g, bl, al;
            if (Q->flat) { r = c.r; g = c.g; bl = c.b; al = c.a; }
            else { r = w0 * a.r + w1 * b.r + w2 * c.r; g = w0 * a.g + w1 * b.g + w2 * c.g; bl = w0 * a.b + w1 * b.b + w2 * c.b; al = w0 * a.a + w1 * b.a + w2 * c.a; }
            float iww = w0 * iw[0] + w1 * iw[1] + w2 * iw[2];
            float u = (w0 * uq[0] + w1 * uq[1] + w2 * uq[2]) / iww / tw;
            float vv = (w0 * vq[0] + w1 * vq[1] + w2 * vq[2]) / iww / th;
            float fog = w0 * a.fog + w1 * b.fog + w2 * c.fog;
            shade_pixel(Q, x, y, z, r, g, bl, al, u, vv, fog);
            npix++;
        }
    }
    return npix;
}

static u64 draw_sprite(const Raster *Q, int band, int nb, Vtx a, Vtx b, int through)
{
    u64 npix = 0;
    float x0 = fminf(a.x, b.x), x1 = fmaxf(a.x, b.x), y0 = fminf(a.y, b.y), y1 = fmaxf(a.y, b.y);
    int ix0 = clampi((int)ceilf(x0 - 0.5f), Q->sx0, Q->sx1 + 1), ix1 = clampi((int)ceilf(x1 - 0.5f), Q->sx0, Q->sx1 + 1);
    int iy0 = clampi((int)ceilf(y0 - 0.5f), Q->sy0, Q->sy1 + 1), iy1 = clampi((int)ceilf(y1 - 0.5f), Q->sy0, Q->sy1 + 1);
    float tw = through ? (float)Q->uv_w : 1.0f, th = through ? (float)Q->uv_h : 1.0f;
    /* texture coordinates go from a to b, whichever corner each is */
    float ua = a.u, ub = b.u, va = a.v, vb = b.v;
    float dx = b.x - a.x, dy = b.y - a.y;
    for (int y = iy0; y < iy1; y++) {
        if (((y >> 3) % nb) != band) continue;
        float ty = dy != 0 ? ((y + 0.5f) - a.y) / dy : 0;
        float v = (va + (vb - va) * ty) / th;
        for (int x = ix0; x < ix1; x++) {
            float tx = dx != 0 ? ((x + 0.5f) - a.x) / dx : 0;
            float u = (ua + (ub - ua) * tx) / tw;
            shade_pixel(Q, x, y, b.z, b.r, b.g, b.b, b.a, u, v, b.fog);
        }
        npix += (u64)(ix1 > ix0 ? ix1 - ix0 : 0);
    }
    return npix;
}

/* ------------------------------------------------------------------ drawing on all cores

   Draws are queued with a copy of the state they need. At a sync point (end of a display
   list, the game or the GE reading what was drawn, a target or texture going away) every
   thread runs the whole queue in order, each on its own 8-row strips, so the result is the
   same as drawing one by one. */

typedef struct { int kind, through, state; Vtx v[3]; } Job;
#define MAX_JOBS 16384
#define MAX_STATES 4096
#define GE_MAX_THREADS 32
static Job g_jobs[MAX_JOBS];
static int g_njobs;
static Raster g_states[MAX_STATES];
static int g_nstates, g_state_dirty = 1;
static int g_nthreads = 1;
static HANDLE g_go[GE_MAX_THREADS];
static u64 g_pix[GE_MAX_THREADS];

static void run_jobs(int band)
{
    u64 n = 0;
    for (int i = 0; i < g_njobs; i++) {
        const Job *j = &g_jobs[i];
        const Raster *Q = &g_states[j->state];
        if (j->kind == 0) n += draw_triangle(Q, band, g_nthreads, j->v[0], j->v[1], j->v[2], j->through);
        else n += draw_sprite(Q, band, g_nthreads, j->v[0], j->v[1], j->through);
    }
    g_pix[band] += n;
}

/* Workers spin for a while after each batch (batches come every few hundred microseconds
   while a frame is drawn) and only then sleep on their event, so waking them is cheap. */
static volatile LONG g_gen, g_left, g_sleepers;

static DWORD WINAPI raster_worker(void *arg)
{
    int id = (int)(intptr_t)arg;
    LONG seen = 0;
    for (;;) {
        int spins = 0;
        while (g_gen == seen) {
            if (++spins < 64) { YieldProcessor(); continue; }
            InterlockedIncrement(&g_sleepers);
            if (g_gen == seen) WaitForSingleObject(g_go[id], INFINITE);
            InterlockedDecrement(&g_sleepers);
            spins = 0;
        }
        seen = g_gen;
        run_jobs(id);
        InterlockedDecrement(&g_left);
    }
    return 0;
}

u64 g_perf_flushes, g_perf_flush_us, g_perf_jobs;
static void ge_flush(void)
{
    if (g_gd) {
        if (!gd_my_thread()) return;          /* only the game thread talks to Direct3D */
        gd_submit();
    } else if (g_njobs) {
        u64 t0 = now_us();
        g_perf_flushes++; g_perf_jobs += (u64)g_njobs;
        g_left = g_nthreads - 1;
        InterlockedIncrement(&g_gen);
        for (int i = 1; i < g_nthreads; i++) SetEvent(g_go[i]);
        run_jobs(0);
        for (int k = 0; g_left; k++) { if (k < 2000) YieldProcessor(); else SwitchToThread(); }
        for (int i = 0; i < g_nthreads; i++) { g_perf_pixels += g_pix[i]; g_pix[i] = 0; }
        g_perf_flush_us += now_us() - t0;
    }
    g_njobs = 0;
    g_nstates = 0;
    for (int i = 0; i < g_ndefer; i++) free(g_defer[i]);
    g_ndefer = 0;
    for (int i = 0; i < MAX_TARGETS; i++) g_rt[i].queued = 0;
    g_state_dirty = 1;
}

u64 g_flush_why[64];
static void ge_flush_r(int why) { if (g_njobs) g_flush_why[why]++; ge_flush(); }

static void enqueue(int kind, const Vtx *a, const Vtx *b, const Vtx *c, int through)
{
    if (g_gd) {
        if (g_state_dirty) {
            /* A primitive whose state equals the waiting batch's joins it instead of being its
               own Direct3D draw: WARP does most of its work inside each draw call, on this
               thread. Clears and draws reading their own target never join. NATIVE_NO_MERGE=1
               turns it off. */
            static int merge = -1; if (merge < 0) merge = getenv("NATIVE_NO_MERGE") == NULL;
            if (!merge || R.clear || (R.tex_on && R.tex_rt == R.t) || memcmp(&R, &g_gb_state, sizeof R)) { gd_submit(); g_gb_state = R; }
            g_state_dirty = 0;
        }
        R.t->write_version = ++g_target_write_clock;
        R.t->queued = 1;
        if (!through || (R.tex_on && !R.tex_rt && !R.tex_vram)) R.t->not_post = 1;
        else if (R.tex_rt) R.t->post_draws++;
        if (kind == 0) gd_add_triangle(a, b, c, through); else gd_add_sprite(a, b, through);
        return;
    }
    if (g_njobs == MAX_JOBS) ge_flush_r(7);
    if (g_state_dirty) {
        if (g_nstates == MAX_STATES) ge_flush_r(8);
        g_states[g_nstates++] = R;
        g_state_dirty = 0;
    }
    R.t->write_version = ++g_target_write_clock;
    R.t->queued = 1;
    Job *j = &g_jobs[g_njobs++];
    j->kind = kind; j->through = through; j->state = g_nstates - 1;
    j->v[0] = *a; j->v[1] = *b;
    if (c) j->v[2] = *c;
}

static void raster_threads_start(void)
{
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    int n = (int)si.dwNumberOfProcessors;
    if (n > GE_MAX_THREADS) n = GE_MAX_THREADS;
    if (n < 1) n = 1;
    for (int i = 1; i < n; i++) {
        g_go[i] = CreateEventA(NULL, FALSE, FALSE, NULL);
        HANDLE h = CreateThread(NULL, 0, raster_worker, (void *)(intptr_t)i, 0, NULL);
        if (!h) { n = i; break; }
        SetThreadPriority(h, THREAD_PRIORITY_ABOVE_NORMAL);
        CloseHandle(h);
    }
    g_nthreads = n;
    rt_log("GE: drawing on %d threads", n);
}



u64 g_range_culled;
/* Clip a triangle against the near plane (z > -w) in clip space. */
static int clip_near(const Vtx *in, int n, Vtx *out)
{
    int m = 0;
    for (int i = 0; i < n; i++) {
        const Vtx *p = &in[i], *q = &in[(i + 1) % n];
        float dp = p->z + p->w, dq = q->z + q->w;
        if (dp >= 0) out[m++] = *p;
        if ((dp >= 0) != (dq >= 0)) {
            float t = dp / (dp - dq);
            Vtx r;
            const float *pa = &p->x, *qa = &q->x;
            float *ra = &r.x;
            for (int k = 0; k < (int)(sizeof(Vtx) / sizeof(float)); k++) ra[k] = pa[k] + (qa[k] - pa[k]) * t;
            out[m++] = r;
        }
    }
    return m;
}

int ge_dumping(void);
static void tri3d(Vtx a, Vtx b, Vtx c, int through)
{
    if (through) {
        Vtx *v[3] = {&a, &b, &c};
        for (int i = 0; i < 3; i++) { v[i]->x *= R.s; v[i]->y *= R.s; }
        enqueue(0, &a, &b, &c, 1);
        return;
    }
    Vtx in[3] = {a, b, c}, poly[8];
    int n = 3;
    if (a.z < -a.w || b.z < -b.w || c.z < -c.w) n = clip_near(in, 3, poly);
    else memcpy(poly, in, sizeof in);
    for (int i = 0; i < n; i++) if (!to_screen(&poly[i], R.s)) { if (g_ge_dump && ge_dumping()) rt_log("   triangle dropped: w %.3f after clipping", poly[i].w); return; }
    /* The PSP draws in a 4096x4096 space (screen offset included) and drops a whole primitive
       that reaches outside it. Drawn anyway, slivers clipped close to the camera became
       triangles many screens wide: full-screen overdraw, the main cost in levels. */
    static int no_range = -1; if (no_range < 0) no_range = getenv("NATIVE_NO_RANGE_CULL") != NULL;
    if (!no_range) {
        float ox = (float)(cmd[0x4C] & 0xFFFF) / 16.0f, oy = (float)(cmd[0x4D] & 0xFFFF) / 16.0f, is = 1.0f / (float)R.s;
        for (int i = 0; i < n; i++) {
            float px = poly[i].x * is + ox, py = poly[i].y * is + oy;
            if (px < 0 || px >= 4096 || py < 0 || py >= 4096) { g_range_culled++; return; }
        }
    }
    for (int i = 1; i + 1 < n; i++) enqueue(0, &poly[0], &poly[i], &poly[i + 1], 0);
}

/* ------------------------------------------------------------------ setting up a draw */

/* Direct3D: a texture that is (part of) a render target of the same pixel format is sampled
   straight from the target, at full resolution, without going through VRAM. */
/* The loaded palette as a 512x1 Direct3D texture, entry i at x = i; kept by fingerprint */
static void *gd_palette(void)
{
    static struct { u64 key; struct GdTex *gd; } cache[32];
    static int next;
    int cf = cmd[0xC5] & 3;
    u64 key = g_clut_hash * 4 + (u64)cf + 1;
    for (int i = 0; i < 32; i++) if (cache[i].gd && cache[i].key == key) return cache[i].gd;
    u32 pal[512];
    for (int i = 0; i < 512; i++) pal[i] = cf == 3 ? fb_to_argb(clut[i & 255], 3) : fb_to_argb(((u16 *)clut)[i], cf);
    int k = next++ & 31;
    if (cache[k].gd) { ge_flush_r(6); gd_tex_free(cache[k].gd); }
    cache[k].key = key; cache[k].gd = gd_tex_new(512, 1, pal);
    return cache[k].gd;
}

static Target *texture_target(float *uvxf, int *depal)
{
    u32 addr = (cmd[0xA0] & 0xFFFFF0) | ((cmd[0xA8] << 8) & 0x0F000000u);
    if ((addr & 0x1F000000u) != 0x04000000u) return NULL;
    addr = 0x04000000u | (addr & 0x1FFFFF);
    int fmt = cmd[0xC3] & 15, bufw = cmd[0xA8] & 0x7FF;
    /* a target read with 16- or 32-bit palette indices (colour filters): the lookup happens in
       the pixel shader, the picture stays in Direct3D */
    *depal = fmt == 6 || fmt == 7;
    if (fmt == 5) *depal = 2;       /* bytes of a 32-bit target as indices: one colour channel (the glow pass) */
    if ((fmt > 3 && !*depal) || (cmd[0xC2] & 1)) return NULL;   /* other palette formats, compressed or swizzled */
    /* targets can overlap (two halves of one buffer): the one starting at the address wins */
    for (int pass = 0; pass < 2; pass++)
    for (int i = 0; i < MAX_TARGETS; i++) {
        Target *t = &g_rt[i];
        if (!t->color || !t->gd || addr < t->addr || addr >= t->addr + target_bytes(t)) continue;
        if (pass == 0 && addr != t->addr) continue;
        if (bpp_of_fb(t->fmt) != (fmt == 3 || fmt == 5 || fmt == 7 ? 4 : 2) || bufw != (fmt == 5 ? t->stride * 4 : t->stride)) continue;
        u32 px = (addr - t->addr) / (u32)bpp_of_fb(t->fmt);
        int ox = (int)(px % (u32)t->stride), oy = (int)(px / (u32)t->stride);
        int tw = 1 << (cmd[0xB8] & 15), th = 1 << ((cmd[0xB8] >> 8) & 15);
        if (fmt == 5) tw /= 4;                  /* four index texels per pixel */
        uvxf[0] = (float)tw / t->w; uvxf[1] = (float)th / t->h;
        uvxf[2] = (float)ox / t->w; uvxf[3] = (float)oy / t->h;
        if (t->checked != g_list_serial) { t->checked = g_list_serial; target_check(t); }
        return t;
    }
    return NULL;
}

static void setup_raster(void)
{
    Raster previous = R;
    u32 fbp = (cmd[0x9C] & 0xFFFFF0) | ((cmd[0x9D] << 8) & 0xFF000000u);
    int stride = cmd[0x9D] & 0x7FF;
    int fmt = cmd[0xD2] & 3;
    R.t = get_target(0x04000000u | (fbp & 0x1FFFFF), stride, fmt);
    R.s = R.t->s;
    if (R.t->checked != g_list_serial) { R.t->checked = g_list_serial; target_check(R.t); }
    R.t->touched = g_list_serial;
    g_cur_rt = R.t;
    R.clear = cmd[0xD3] & 1;
    R.clear_bits = (cmd[0xD3] >> 8) & 7;
    R.tex_on = (cmd[0x1E] & 1) && !R.clear;
    if (R.tex_on) {
        R.tex_rt = NULL; R.gd_tex = NULL; R.depal = 0; R.gd_pal = NULL;
        R.uvxf[0] = R.uvxf[1] = 1; R.uvxf[2] = R.uvxf[3] = 0;
        int depal = 0;
        Target *tt = g_gd ? texture_target(R.uvxf, &depal) : NULL;
        if (tt) {
            R.tex_rt = tt; R.tex = NULL;
            if (depal) {
                u32 f = cmd[0xC5];
                R.depal = depal; R.dp_shift = (f >> 2) & 31; R.dp_mask = (f >> 8) & 0xFF; R.dp_start = (f >> 16) & 31;
                R.gd_pal = gd_palette();
                { static int nl; if (getenv("NATIVE_LOG_TEX") && nl < 60) { nl++;
                    rt_log("depal: tex %08X fmt %d tgt %08X(fmt %d) -> draw %08X | shift %d mask %02X start %d clutfmt %d clut[0..3] %08X %08X %08X %08X clut[255] %08X | blend %d %d/%d eq %d fix %06X %06X tfunc %d talpha %d rgbmask %06X",
                        (cmd[0xA0] & 0xFFFFF0) | ((cmd[0xA8] << 8) & 0x0F000000u), cmd[0xC3] & 15, tt->addr, tt->fmt, R.t->addr,
                        R.dp_shift, R.dp_mask, R.dp_start, f & 3, clut[0], clut[1], clut[2], clut[3], clut[255],
                        cmd[0x21] & 1, cmd[0xDF] & 15, (cmd[0xDF] >> 4) & 15, (cmd[0xDF] >> 8) & 7, cmd[0xE0] & 0xFFFFFF, cmd[0xE1] & 0xFFFFFF, cmd[0xC9] & 7, (cmd[0xC9] >> 8) & 1, cmd[0xE8] & 0xFFFFFF); } }
            }
            R.tex_w = 1 << (cmd[0xB8] & 15); R.tex_h = 1 << ((cmd[0xB8] >> 8) & 15);
            R.uv_w = R.tex_w; R.uv_h = R.tex_h;
        } else {
            TexEntry *te = get_texture();
            R.tex = te->px; R.tex_w = te->texw; R.tex_h = te->texh;
            R.uv_w = te->w; R.uv_h = te->h;     /* through-mode texel coordinates count the game's own texels, not an HD replacement's */
            if (g_gd) { if (!te->gd) te->gd = te->texw > te->w ? gd_tex_new_hd(te->texw, te->texh, te->px, te->w, te->h) : gd_tex_new(te->texw, te->texh, te->px); R.gd_tex = te->gd; }
        }
        R.tex_vram = !R.tex_rt && (cmd[0xA8] & 0x0F0000u) == 0x040000u;
        R.tex_linear = g_set.smooth ? 1 : ((cmd[0xC6] >> 8) & 1);
        if (R.tex_vram) R.tex_linear = 0;       /* data, not a picture: blending neighbours mixes different channels */
        R.clamp_u = cmd[0xC7] & 1; R.clamp_v = (cmd[0xC7] >> 8) & 1;
        R.tfunc = cmd[0xC9] & 7; R.talpha = (cmd[0xC9] >> 8) & 1; R.tdouble = (cmd[0xC9] >> 16) & 1;
        u32 e = cmd[0xCA];
        R.tenv[0] = (float)(e & 255); R.tenv[1] = (float)((e >> 8) & 255); R.tenv[2] = (float)((e >> 16) & 255);
    }
    R.blend_on = (cmd[0x21] & 1) && !R.clear;
    R.bsrc = cmd[0xDF] & 15; R.bdst = (cmd[0xDF] >> 4) & 15; R.beq = (cmd[0xDF] >> 8) & 7;
    R.fixa = cmd[0xE0]; R.fixb = cmd[0xE1];
    R.atest_on = (cmd[0x22] & 1) && !R.clear;
    R.afunc = cmd[0xDB] & 7; R.aref = (cmd[0xDB] >> 8) & 255; R.amask = (cmd[0xDB] >> 16) & 255;
    R.ztest_on = (cmd[0x23] & 1) && !R.clear;
    R.zfunc = cmd[0xDE] & 7; R.zwrite = !(cmd[0xE7] & 1);
    R.stencil_on = (cmd[0x24] & 1) && !R.clear && fmt != 0;
    R.sfunc = cmd[0xDC] & 7; R.sref = (cmd[0xDC] >> 8) & 255; R.smask = (cmd[0xDC] >> 16) & 255;
    R.sfail = cmd[0xDD] & 7; R.szfail = (cmd[0xDD] >> 8) & 7; R.szpass = (cmd[0xDD] >> 16) & 7;
    R.fog_on = (cmd[0x1F] & 1) && !R.clear;
    R.fogc[0] = (float)(cmd[0xCF] & 255); R.fogc[1] = (float)((cmd[0xCF] >> 8) & 255); R.fogc[2] = (float)((cmd[0xCF] >> 16) & 255);
    u32 m = cmd[0xE8];
    R.rgbmask = ((m & 255) << 16) | (m & 0xFF00) | ((m >> 16) & 255);
    R.amaskw = (cmd[0xE9] & 255) << 24;
    R.flat = !(cmd[0x50] & 1);
    int x0 = cmd[0xD4] & 0x3FF, y0 = (cmd[0xD4] >> 10) & 0x3FF, x1 = cmd[0xD5] & 0x3FF, y1 = (cmd[0xD5] >> 10) & 0x3FF;
    R.sx0 = x0 * R.s; R.sy0 = y0 * R.s;
    R.sx1 = clampi((x1 + 1) * R.s - 1, 0, R.t->w * R.s - 1);
    R.sy1 = clampi((y1 + 1) * R.s - 1, 0, R.t->h * R.s - 1);
    /* Cull direction: in screen space (y down) the PSP's CULL bit names the winding that is KEPT,
       so the dropped winding is the other one. Read the wrong way round, every surface drawn
       one-sided vanished (Coruscant's floors and shop fronts) and models showed their insides
       (Rianna's face through the back of her head). Checked: with this, the picture matches
       the one drawn with no culling at all. */
    R.cull_on = cmd[0x1D] & 1; R.cull_cw = !(cmd[0x9B] & 1);
    g_state_dirty = 1;
}

static void do_prim(u32 data)
{
    g_perf_prims++;
    int type = (data >> 16) & 7, count = data & 0xFFFF;
    g_prims++;
    if (!count) return;
    u32 vt = cmd[0x12];
    VFmt f = vfmt_decode(vt);
    int idxfmt = (vt >> 11) & 3;
    int through = f.through;
    setup_raster();
    static Vtx vb[65536];
    u64 tv0 = now_us();
    int stride = f.size * (f.nm > 1 ? f.nm : 1);
    for (int i = 0; i < count; i++) {
        u32 idx = i;
        if (idxfmt == 1) idx = LBU(iaddr + i);
        else if (idxfmt == 2) idx = LHU(iaddr + 2 * i);
        else if (idxfmt == 3) idx = LW(iaddr + 4 * i);
        read_vertex(&f, vaddr + idx * (u32)stride, &vb[i], NULL);
    }
    g_perf_vtx_us += now_us() - tv0;
    if (g_ge_dump && g_frame >= (u64)g_ge_dump && g_frame < (u64)g_ge_dump + g_ge_dump_len) {   /* --gedump FRAME: log draws of 4 frames */
        rt_log("prim type %d n %d vt %06X through %d tex %d %dx%d fmt %d clear %d | fb %08X/%d/%d tex %08X/%d blend %d %X | vp %.1f %.1f c %.1f %.1f off %.2f %.2f",
               type, count, vt, through, R.tex_on, R.tex_w, R.tex_h, cmd[0xC3] & 15, R.clear,
               R.t->addr, R.t->stride, R.t->fmt, (cmd[0xA0] & 0xFFFFF0) | ((cmd[0xA8] << 8) & 0x0F000000u), cmd[0xA8] & 0x7FF,
               R.blend_on, cmd[0xDF],
               f24(cmd[0x42]), f24(cmd[0x43]), f24(cmd[0x45]), f24(cmd[0x46]),
               (cmd[0x4C] & 0xFFFF) / 16.0, (cmd[0x4D] & 0xFFFF) / 16.0);
        rt_log("   depth buffer %06X/%d clear bits %d scissor %d,%d..%d,%d tex min/mag %06X scale %d",
               cmd[0x9E] & 0xFFFFFF, cmd[0x9F] & 0x7FF, R.clear_bits, R.sx0, R.sy0, R.sx1, R.sy1, cmd[0xC6] & 0xFFFFFF, R.s);
        rt_log("   state: stencil %d func %06X ops %06X | amaskw %02X rgbmask %06X | atest %d %06X | z %d func %d zwrite %d | fog %d | tfunc %d talpha %d | fix %06X %06X | mat %06X amb %08X | depal %d",
               cmd[0x24] & 1, cmd[0xDC] & 0xFFFFFF, cmd[0xDD] & 0xFFFFFF, cmd[0xE9] & 255, cmd[0xE8] & 0xFFFFFF,
               cmd[0x22] & 1, cmd[0xDB] & 0xFFFFFF, cmd[0x23] & 1, cmd[0xDE] & 7, !(cmd[0xE7] & 1), cmd[0x1F] & 1,
               cmd[0xC9] & 7, (cmd[0xC9] >> 8) & 1, cmd[0xE0] & 0xFFFFFF, cmd[0xE1] & 0xFFFFFF, cmd[0x53] & 0xFFFFFF, (cmd[0x55] & 0xFFFFFF) | (cmd[0x58] & 255) << 24, R.depal);
        if (!through && type == 6) {
            const float *q = (const float *)PTR(vaddr + (u32)f.po);
            if (f.pfmt == 3 && !idxfmt) rt_log("   raw pos v0 %.3f %.3f %.3f  v1 %.3f %.3f %.3f",
                q[0], q[1], q[2], ((const float *)((const u8 *)q + stride))[0], ((const float *)((const u8 *)q + stride))[1], ((const float *)((const u8 *)q + stride))[2]);
            rt_log("   world %.4f %.4f %.4f | %.4f %.4f %.4f | %.4f %.4f %.4f | %.4f %.4f %.4f", worldm[0], worldm[1], worldm[2], worldm[3], worldm[4], worldm[5], worldm[6], worldm[7], worldm[8], worldm[9], worldm[10], worldm[11]);
            rt_log("   view  %.4f %.4f %.4f | %.4f %.4f %.4f | %.4f %.4f %.4f | %.4f %.4f %.4f", viewm[0], viewm[1], viewm[2], viewm[3], viewm[4], viewm[5], viewm[6], viewm[7], viewm[8], viewm[9], viewm[10], viewm[11]);
            rt_log("   proj  %.5f %.5f %.5f %.5f | %.5f %.5f %.5f %.5f | %.5f %.5f %.5f %.5f | %.5f %.5f %.5f %.5f", projm[0], projm[1], projm[2], projm[3], projm[4], projm[5], projm[6], projm[7], projm[8], projm[9], projm[10], projm[11], projm[12], projm[13], projm[14], projm[15]);
        }
        for (int i = 0; i < count && i < 2; i++) {
            Vtx v = vb[i];
            float sx = v.x, sy = v.y;
            if (!through && v.w != 0) { sx = v.x / v.w; sy = v.y / v.w; }
            rt_log("   v%d pos %.3f %.3f %.3f w %.3f (ndc %.3f %.3f) uv %.3f %.3f col %.0f %.0f %.0f %.0f",
                   i, v.x, v.y, v.z, v.w, sx, sy, v.u, v.v, v.r, v.g, v.b, v.a);
        }
    }
    if (idxfmt) iaddr += (u32)count * (idxfmt == 1 ? 1 : idxfmt == 2 ? 2 : 4);
    else vaddr += (u32)count * (u32)stride;
    switch (type) {
    case 3: for (int i = 0; i + 2 < count; i += 3) tri3d(vb[i], vb[i + 1], vb[i + 2], through); break;
    case 4: for (int i = 0; i + 2 < count; i++) { if (i & 1) tri3d(vb[i + 1], vb[i], vb[i + 2], through); else tri3d(vb[i], vb[i + 1], vb[i + 2], through); } break;
    case 5: for (int i = 1; i + 1 < count; i++) tri3d(vb[0], vb[i], vb[i + 1], through); break;
    case 6:
        for (int i = 0; i + 1 < count; i += 2) {
            Vtx a = vb[i], b = vb[i + 1];
            if (through) { a.x *= R.s; a.y *= R.s; b.x *= R.s; b.y *= R.s; }
            else { if (!to_screen(&a, R.s) || !to_screen(&b, R.s)) continue; }
            enqueue(1, &a, &b, NULL, through);
        }
        break;
    default: break;                            /* points and lines: not drawn yet */
    }
}

/* ------------------------------------------------------------------ block transfer */

static void do_transfer(void)
{
    u32 src = (cmd[0xB2] & 0xFFFFF0) | ((cmd[0xB3] << 8) & 0xFF000000u);
    u32 dst = (cmd[0xB4] & 0xFFFFF0) | ((cmd[0xB5] << 8) & 0xFF000000u);
    int sw = cmd[0xB3] & 0x7FF, dw = cmd[0xB5] & 0x7FF;
    int sx = cmd[0xEB] & 0x3FF, sy = (cmd[0xEB] >> 10) & 0x3FF, dx = cmd[0xEC] & 0x3FF, dy = (cmd[0xEC] >> 10) & 0x3FF;
    int w = (cmd[0xEE] & 0x3FF) + 1, h = ((cmd[0xEE] >> 10) & 0x3FF) + 1;
    int bpp = (cmd[0xEA] & 1) ? 4 : 2;
    g_mem_epoch++;
    ge_flush_r(9);
    sync_targets_overlapping(src, src + (u32)(sw * (sy + h) * bpp), 1);
    sync_targets_overlapping(dst, dst + (u32)(dw * (dy + h) * bpp), 1);   /* Direct3D: VRAM up to date first */
    for (int y = 0; y < h; y++)
        memmove(PTR(dst + (u32)(((dy + y) * dw + dx) * bpp)), PTR(src + (u32)(((sy + y) * sw + sx) * bpp)), (size_t)w * bpp);
    sync_targets_overlapping(dst, dst + (u32)(dw * (dy + h) * bpp), 0);
}

/* ------------------------------------------------------------------ display lists */

typedef struct { u32 id, start, pc, stall; int state, cbid; u32 stack[32]; int sp; u32 signal; } GeList;
enum { L_DONE = 0, L_QUEUED = 1, L_RUNNING = 2, L_STALLED = 3 };
static GeList g_lists[64];
static u32 g_next_id = 1;
static u32 g_cb_signal, g_cb_signal_arg, g_cb_finish, g_cb_finish_arg;
static CPU g_intr_cpu;

static void ge_interrupt(u32 func, u32 a0, u32 a1)
{
    if (!func) return;
    ge_flush_r(10);                                  /* the handler may look at what was drawn */
    g_mem_epoch++;
    /* run the game's GE handler as an interrupt, on its own registers and stack */
    if (!g_intr_cpu.r[29]) g_intr_cpu.r[29] = kalloc_user(0x4000, 1, "GE interrupt stack") + 0x3F00;
    if (g_cur) g_intr_cpu.r[28] = g_cur->cpu.r[28];
    guest_call(&g_intr_cpu, func, a0, a1, 0, 0);
}

static void run_list_inner(GeList *L);

static void run_list(GeList *L)
{
    u64 t = now_us();
    g_list_serial++;
    run_list_inner(L);
    ge_flush_r(11);
    u64 h0 = now_us();
    if (!g_gd)                                /* drawing wrote through to VRAM: remember what is there now */
        for (int i = 0; i < MAX_TARGETS; i++)
            if (g_rt[i].color && g_rt[i].touched == g_list_serial) g_rt[i].vhash = vram_hash(&g_rt[i]);
    g_perf_check += now_us() - h0;
    g_perf_ge += now_us() - t;
}

static void run_list_inner(GeList *L)
{
    g_lists_run++;
    L->state = L_RUNNING;
    for (int guard = 0; guard < 4000000; guard++) {
        if (L->stall && (L->pc & ADDR_MASK) == (L->stall & ADDR_MASK)) { L->state = L_STALLED; return; }
        u32 op = LW(L->pc), c8 = op >> 24, d = op & 0xFFFFFF;
        u32 pc = L->pc;
        L->pc += 4;
        cmd[c8] = d;
        switch (c8) {
        case 0x01: vaddr = rel_addr(d); break;
        case 0x02: iaddr = rel_addr(d); break;
        case 0x04: do_prim(d); break;
        case 0x08: L->pc = rel_addr(d) & 0x0FFFFFFCu; break;
        case 0x0A: if (L->sp < 32) { L->stack[L->sp++] = L->pc; L->stack[L->sp++] = offset_addr; } L->pc = rel_addr(d) & 0x0FFFFFFCu; break;
        case 0x0B: if (L->sp >= 2) { offset_addr = L->stack[--L->sp]; L->pc = L->stack[--L->sp]; } break;
        case 0x0C:                              /* END: the previous command says why */
            if ((LW(pc - 4) >> 24) == 0x0F) {
                L->state = L_DONE;
                ge_interrupt(g_cb_finish, LW(pc - 4) & 0xFFFF, g_cb_finish_arg);
                return;
            }
            if ((LW(pc - 4) >> 24) == 0x0E) {
                u32 sig = LW(pc - 4), beh = (sig >> 16) & 0xFF;
                if (beh == 0x10) L->pc = (((sig & 0xFFFF) << 16) | (d & 0xFFFF)) & 0x0FFFFFFCu;
                else if (beh == 0x11) { if (L->sp < 32) { L->stack[L->sp++] = L->pc; L->stack[L->sp++] = offset_addr; } L->pc = (((sig & 0xFFFF) << 16) | (d & 0xFFFF)) & 0x0FFFFFFCu; }
                else if (beh == 0x12) { if (L->sp >= 2) { offset_addr = L->stack[--L->sp]; L->pc = L->stack[--L->sp]; } }
                else ge_interrupt(g_cb_signal, sig & 0xFFFF, g_cb_signal_arg);
                break;
            }
            L->state = L_DONE;
            return;
        case 0x0F: break;                       /* FINISH: the END after it completes the list */
        case 0x10: base_reg = d; break;
        case 0x13: offset_addr = d << 8; break;
        case 0x14: offset_addr = pc; break;
        case 0x2A: bone_i = (int)d; break;
        case 0x2B: if (bone_i < 96) bones[bone_i / 12][bone_i % 12] = f24(d); bone_i++; break;
        case 0x2C: case 0x2D: case 0x2E: case 0x2F: case 0x30: case 0x31: case 0x32: case 0x33: morphw[c8 - 0x2C] = f24(d); break;
        case 0x3A: world_i = (int)d; break;
        case 0x3B: if (world_i < 12) worldm[world_i] = f24(d); world_i++; break;
        case 0x3C: view_i = (int)d; break;
        case 0x3D: if (view_i < 12) viewm[view_i] = f24(d); view_i++; break;
        case 0x3E: proj_i = (int)d; break;
        case 0x3F: if (proj_i < 16) projm[proj_i] = f24(d); proj_i++; break;
        case 0x40: tgen_i = (int)d; break;
        case 0x41: if (tgen_i < 12) tgenm[tgen_i] = f24(d); tgen_i++; break;
        case 0xC4: {                            /* LOADCLUT */
            u32 ca = (cmd[0xB0] & 0xFFFFF0) | ((cmd[0xB1] << 8) & 0xFF000000u);
            int bytes = (int)(d & 0x7F) * 32;
            if (bytes > (int)sizeof clut) bytes = sizeof clut;
            if ((ca & 0x1F000000u) == 0x04000000u) ge_flush_r(12);
            if (ca) memcpy(clut, PTR(ca), (size_t)bytes);
            clut_loaded_bytes = bytes;
            g_clut_hash = hash_bytes((u8 *)clut, (size_t)(bytes ? bytes : 64)) ^ (u64)bytes;
            break;
        }
        case 0xEA: do_transfer(); break;
        default: break;
        }
    }
    rt_log("GE: display list at %08X did not end", L->start);
    L->state = L_DONE;
}

int ge_dumping(void) { return g_ge_dump && g_frame >= (u64)g_ge_dump && g_frame < (u64)g_ge_dump + g_ge_dump_len; }

u32 ge_enqueue(u32 list, u32 stall, int cbid, u32 arg, int head)
{
    if (ge_dumping()) rt_log("list %08X stall %08X", list, stall);
    GeList *L = &g_lists[g_next_id & 63];
    memset(L, 0, sizeof *L);
    L->id = g_next_id++;
    L->start = L->pc = list & 0x0FFFFFFFu;
    L->stall = stall & 0x0FFFFFFFu;
    L->cbid = cbid;
    run_list(L);
    return L->id;
}

void ge_update_stall(u32 id, u32 stall)
{
    GeList *L = &g_lists[id & 63];
    if (L->id != id) return;
    L->stall = stall & 0x0FFFFFFFu;
    if (L->state == L_STALLED) run_list(L);
}

int ge_list_state(u32 id)
{
    GeList *L = &g_lists[id & 63];
    return L->id == id ? L->state : L_DONE;
}

/* F12: log every draw of the next frames and keep them, with a screenshot, in bug_reports. */
void ge_bug_report(const char *base)
{
    if (g_bug_base[0]) return;                       /* one at a time */
    snprintf(g_bug_base, sizeof g_bug_base, "%s", base);
    g_ge_dump = (int)g_frame + 1; g_ge_dump_len = 3;
    rt_log("F12: bug report %s, logging the draws of frames %d to %d", base, g_ge_dump, g_ge_dump + 2);
}
static void bug_report_done(void)
{
    extern char g_exe_dir[];
    char from[MAX_PATH], to[MAX_PATH];
    rt_log("F12: bug report finished");
    snprintf(from, sizeof from, "%s\\native_log.txt", g_exe_dir);
    snprintf(to, sizeof to, "%s.txt", g_bug_base);
    CopyFileA(from, to, FALSE);
    ge_dump_targets_to(g_bug_base);
    g_bug_base[0] = 0; g_ge_dump = 0; g_ge_dump_len = 60;
}
void ge_run_pending(void) { g_frame++;
    {   /* NATIVE_GEDUMP_AT=SECONDS: log the draws of 12 vblanks that many seconds after the start (test runs) */
        static double at = -1; static u64 t0;
        if (at < 0) { const char *e = getenv("NATIVE_GEDUMP_AT"); at = e ? atof(e) : 0; t0 = GetTickCount64(); }
        if (at > 0 && GetTickCount64() - t0 >= (u64)(at * 1000)) { g_ge_dump = (int)g_frame + 1; g_ge_dump_len = 12; at = 0; rt_log("GE: logging the draws of vblanks %d..%d", g_ge_dump, g_ge_dump + 11); }
    }
    if (g_bug_base[0] && g_frame >= (u64)g_ge_dump + g_ge_dump_len) bug_report_done(); if (g_ge_dump && g_frame % 300 == 0) rt_log("GE: frame %llu, %llu draws, %llu lists so far", (unsigned long long)g_frame, (unsigned long long)g_prims, (unsigned long long)g_lists_run); }

void ge_init(void)
{
    memset(cmd, 0, sizeof cmd);
    cmd[0xD5] = (479) | (271 << 10);
    cmd[0x9D] = 512;
    if (g_set.renderer && gd_init()) g_gd = 1;
    else raster_threads_start();
}

/* The window: Direct3D puts the target on screen itself. Returns 0 to let video.c do it. */
static Target *g_shown;
int ge_present(u32 addr, int stride, HWND hwnd)
{
    if (!g_gd) return 0;
    Target *t = find_target(addr);
    if (!t || t->stride != stride) return 0;
    target_check(t);
    ge_flush_r(15);
    /* nothing new in this picture since the last time: keep it. Counted per target: drawing into the
       hidden buffers used to show the old picture again at every refresh, waiting for WARP each time. */
    static u64 shown_draws;
    static RECT shown_rc;
    RECT rc;
    GetClientRect(hwnd, &rc);
    if (t == g_shown && t->write_version == shown_draws && !memcmp(&rc, &shown_rc, sizeof rc)) return 1;
    if (!gd_present(t, hwnd, g_set.widescreen)) return 0;
    g_shown = t; shown_draws = t->write_version; shown_rc = rc;
    return 1;
}

/* The game finished a picture: hand it to WARP's threads now, so they draw while the game goes on. */
void ge_flip_flush(void)
{
    static int off = -1; if (off < 0) off = getenv("NATIVE_FLIP_FLUSH") == NULL;
    if (!g_gd || off) return;
    ge_flush_r(15);
    ID3D11DeviceContext_Flush(g_ctx);
}

/* Screenshots: the last picture put on screen. */
int ge_snapshot(u32 **px, int *w, int *h, int *sw, int *sh)
{
    Target *t = g_shown;
    if (!g_gd || !t || !t->gd) return 0;
    if (gd_my_thread()) { ge_flush_r(16); gd_target_download(t->gd, t->color); }
    *px = t->color; *w = t->w * t->s; *h = t->h * t->s;
    *sw = (t->w >= 480 ? 480 : t->w) * t->s; *sh = (t->h >= 272 ? 272 : t->h) * t->s;
    return 1;
}

/* ------------------------------------------------------------------ system calls */

u32 ge_EdramGetAddr(CPU *c) { return 0x04000000u; }
u32 ge_ListEnQueue(CPU *c) { return ge_enqueue(A(0), A(1), (int)A(2), A(3), 0); }
u32 ge_ListEnQueueHead(CPU *c) { return ge_enqueue(A(0), A(1), (int)A(2), A(3), 1); }
u32 ge_ListUpdateStallAddr(CPU *c) { ge_update_stall(A(0), A(1)); return 0; }
u32 ge_ListSync(CPU *c)
{
    int st = ge_list_state(A(0));
    if (A(1) == 1) return st == L_DONE ? 0 : st == L_STALLED ? 3 : 2;
    return 0;
}
u32 ge_DrawSync(CPU *c)
{
    if (A(0) == 1) {
        for (int i = 0; i < 64; i++) if (g_lists[i].id && g_lists[i].state != L_DONE) return 2;
        return 0;
    }
    return 0;
}
u32 ge_SetCallback(CPU *c)
{
    u32 p = A(0);
    g_cb_signal = LW(p); g_cb_signal_arg = LW(p + 4); g_cb_finish = LW(p + 8); g_cb_finish_arg = LW(p + 12);
    return 1;
}
u32 ge_UnsetCallback(CPU *c) { g_cb_signal = g_cb_finish = 0; return 0; }
u32 ge_Break(CPU *c) { return 0; }
u32 ge_Continue(CPU *c) { return 0; }
