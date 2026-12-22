/* mpeg.c - the PSP's movie player (sceMpeg) for the disc's PMF movies.

   A PMF file is an MPEG program stream: H.264 video (stream E0) and ATRAC3plus sound
   (private stream 1). The game reads the file into a ring buffer through its own callback
   (sceMpegRingbufferPut), then asks for one video frame at a time (sceMpegGetAvcAu +
   sceMpegAvcDecode) and one sound frame (sceMpegGetAtracAu + sceMpegAtracDecode).

   Here every packet the game puts is copied out and split into a video and a sound queue
   (the demuxer). Video frames are decoded by Windows' own H.264 decoder (Media Foundation,
   part of Windows) and written into the game's picture buffer as RGBA. Packets count as
   still in the ring buffer until the video has been taken past them, so the game reads
   the file at the pace the movie plays, as on the PSP. */
#define COBJMACROS
#include "kernel.h"
#include <windows.h>
#include <mfapi.h>
#include <mftransform.h>
#include <mferror.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define A(n) (c->r[4 + (n)])
#define NO_DATA 0x80618001u

/* the sound frame last taken: 8-byte header (0F D0, channels and size) and the ATRAC3plus frame */
static u8 g_snd_frame[4096];
static size_t g_snd_len;
void *la_at3p_open(int channels, int block_align);
void la_at3p_close(void *ctx);
void la_at3p_reset(void *ctx);
int la_at3p_decode(void *ctx, const unsigned char *frame, int size, float *left, float *right);
static void *g_at3; static int g_at3_ch, g_at3_ba;

static int mlog(void) { static int v = -1; if (v < 0) v = getenv("NATIVE_LOG_MPEG") != NULL; return v; }

/* ------------------------------------------------------------------ byte queues */

typedef struct { u8 *b; size_t len, cap; } Buf;
static void buf_add(Buf *q, const u8 *p, size_t n)
{
    if (q->len + n > q->cap) { q->cap = (q->len + n) * 2 + 65536; q->b = realloc(q->b, q->cap); }
    memcpy(q->b + q->len, p, n); q->len += n;
}

/* where each PES packet's payload landed in its queue, with its time and the end of the
   packet in the program stream: frames get their time, and packets leave the ring buffer */
typedef struct { size_t at; u64 pts; size_t ps_end; } Mark;
typedef struct { Buf q; size_t pos; Mark *m; int nm, cm, mi; } Stream;

static Buf g_ps;                       /* the program stream as the game put it */
static size_t g_ps_parsed;             /* demuxed up to here */
static size_t g_ps_used;               /* the video has been taken up to here */
static u32 g_stream_size;              /* the movie's size (sceMpegQueryStreamSize) */
static u32 g_rb;                       /* the game's ring buffer */
static Stream g_v, g_a;
static int g_audio_skip = 4;           /* bytes before the sound data in a private stream 1 packet */

static void mark_add(Stream *s, u64 pts, size_t ps_end)
{
    if (s->nm == s->cm) { s->cm = s->cm * 2 + 256; s->m = realloc(s->m, (size_t)s->cm * sizeof *s->m); }
    s->m[s->nm].at = s->q.len; s->m[s->nm].pts = pts; s->m[s->nm].ps_end = ps_end; s->nm++;
}

/* the mark of the packet that holds queue byte `at` */
static Mark *mark_for(Stream *s, size_t at)
{
    while (s->mi + 1 < s->nm && s->m[s->mi + 1].at <= at) s->mi++;
    return s->nm ? &s->m[s->mi] : NULL;
}

static void stream_reset(Stream *s) { s->q.len = 0; s->pos = 0; s->nm = 0; s->mi = 0; }

static void mpeg_reset(void)
{
    g_ps.len = 0; g_ps_parsed = 0; g_ps_used = 0;
    stream_reset(&g_v); stream_reset(&g_a);
}

static u64 read_pts(const u8 *p)
{
    return ((u64)(p[0] & 0x0E) << 29) | ((u64)p[1] << 22) | ((u64)(p[2] & 0xFE) << 14) | ((u64)p[3] << 7) | (p[4] >> 1);
}

/* split whole packets of the program stream into the video and sound queues */
static void demux(void)
{
    const u8 *d = g_ps.b;
    size_t n = g_ps.len, p = g_ps_parsed;
    while (p + 6 <= n) {
        if (d[p] || d[p + 1] || d[p + 2] != 1) { p++; continue; }
        u8 id = d[p + 3];
        if (id == 0xBA) {                                     /* pack header */
            if (p + 14 > n) break;
            p += 14 + (d[p + 13] & 7);
            continue;
        }
        if (id == 0xB9) { p += 4; continue; }                 /* end code */
        size_t len = (size_t)d[p + 4] << 8 | d[p + 5];
        if (p + 6 + len > n) break;
        if (id == 0xE0 || id == 0xBD) {
            size_t hl = d[p + 8];
            u64 pts = (d[p + 7] & 0x80) ? read_pts(d + p + 9) : (u64)-1;
            size_t at = p + 9 + hl, end = p + 6 + len;
            if (id == 0xBD) {
                if (at + g_audio_skip <= end && d[at] == 0) {   /* sound channel 0 */
                    mark_add(&g_a, pts, end);
                    buf_add(&g_a.q, d + at + g_audio_skip, end - at - g_audio_skip);
                }
            } else if (at <= end) {
                mark_add(&g_v, pts, end);
                buf_add(&g_v.q, d + at, end - at);
            }
        }
        p += 6 + len;
    }
    g_ps_parsed = p;
}

static int all_read(void) { return g_stream_size && g_ps.len >= g_stream_size; }

/* packets the video has been taken past leave the ring buffer */
static void ring_update(void)
{
    if (!g_rb) return;
    size_t held = g_ps.len - g_ps_used;
    u32 packets = (u32)((held + 2047) / 2048);
    if (packets > LW(g_rb)) packets = LW(g_rb);
    SW(g_rb + 0x0C, packets);
}

/* ------------------------------------------------------------------ Windows' H.264 decoder */

static const GUID kH264Dec = {0x62CE7E72, 0x4C71, 0x4D20, {0xB1, 0x5D, 0x45, 0x28, 0x31, 0xA8, 0x7D, 0x9D}};
static const GUID kLowLatency = {0x9C27891A, 0xED7A, 0x40E1, {0x88, 0xE8, 0xB2, 0x27, 0x27, 0xA0, 0x24, 0xEE}};
static IMFTransform *g_dec;
static int g_dec_failed;
static u32 g_out_w, g_out_h;
static int g_out_pitch_hint;

static int dec_pick_output(void)
{
    for (DWORD i = 0;; i++) {
        IMFMediaType *t = NULL;
        if (FAILED(IMFTransform_GetOutputAvailableType(g_dec, 0, i, &t))) return 0;
        GUID sub;
        int ok = SUCCEEDED(IMFMediaType_GetGUID(t, &MF_MT_SUBTYPE, &sub)) && IsEqualGUID(&sub, &MFVideoFormat_NV12) &&
                 SUCCEEDED(IMFTransform_SetOutputType(g_dec, 0, t, 0));
        if (ok) {
            UINT64 fs = 0;
            IMFMediaType_GetUINT64(t, &MF_MT_FRAME_SIZE, &fs);
            g_out_w = (u32)(fs >> 32); g_out_h = (u32)fs;
            UINT32 st = 0;
            if (SUCCEEDED(IMFMediaType_GetUINT32(t, &MF_MT_DEFAULT_STRIDE, &st))) g_out_pitch_hint = (int)st;
            rt_log("mpeg: decoding H.264 to %ux%u", g_out_w, g_out_h);
        }
        IMFMediaType_Release(t);
        if (ok) return 1;
    }
}

static int dec_open(void)
{
    if (g_dec) return 1;
    if (g_dec_failed) return 0;
    g_dec_failed = 1;
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) { rt_log("mpeg: Media Foundation did not start"); return 0; }
    if (FAILED(CoCreateInstance(&kH264Dec, NULL, CLSCTX_INPROC_SERVER, &IID_IMFTransform, (void **)&g_dec))) {
        rt_log("mpeg: Windows' H.264 decoder is not available (Media Foundation)"); g_dec = NULL; return 0;
    }
    IMFAttributes *at = NULL;
    if (SUCCEEDED(IMFTransform_GetAttributes(g_dec, &at)) && at) { IMFAttributes_SetUINT32(at, &kLowLatency, TRUE); IMFAttributes_Release(at); }
    IMFMediaType *in = NULL;
    MFCreateMediaType(&in);
    IMFMediaType_SetGUID(in, &MF_MT_MAJOR_TYPE, &MFMediaType_Video);
    IMFMediaType_SetGUID(in, &MF_MT_SUBTYPE, &MFVideoFormat_H264);
    IMFMediaType_SetUINT64(in, &MF_MT_FRAME_SIZE, ((UINT64)480 << 32) | 272);
    IMFMediaType_SetUINT32(in, &MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    HRESULT hr = IMFTransform_SetInputType(g_dec, 0, in, 0);
    IMFMediaType_Release(in);
    if (FAILED(hr) || !dec_pick_output()) { rt_log("mpeg: H.264 decoder set-up failed (%08lX)", hr); IMFTransform_Release(g_dec); g_dec = NULL; return 0; }
    IMFTransform_ProcessMessage(g_dec, MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    IMFTransform_ProcessMessage(g_dec, MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    g_dec_failed = 0;
    return 1;
}

static void dec_restart(void)
{
    if (!g_dec) return;
    IMFTransform_ProcessMessage(g_dec, MFT_MESSAGE_COMMAND_FLUSH, 0);
    IMFTransform_ProcessMessage(g_dec, MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
}

static inline u8 clamp8(int v) { return v < 0 ? 0 : v > 255 ? 255 : (u8)v; }

/* NV12 (BT.601, studio range) to the game's 32-bit RGBA picture */
static void nv12_to_rgba(const u8 *y, const u8 *uv, int pitch, int w, int h, u32 dst, int dst_stride)
{
    for (int j = 0; j < h; j++) {
        u8 *o = PTR(dst + (u32)(j * dst_stride * 4));
        const u8 *yr = y + (size_t)j * pitch, *cr = uv + (size_t)(j / 2) * pitch;
        for (int i = 0; i < w; i++) {
            int Y = (yr[i] - 16) * 298, U = cr[i & ~1] - 128, V = cr[(i & ~1) + 1] - 128;
            o[i * 4 + 0] = clamp8((Y + 409 * V + 128) >> 8);
            o[i * 4 + 1] = clamp8((Y - 100 * U - 208 * V + 128) >> 8);
            o[i * 4 + 2] = clamp8((Y + 516 * U + 128) >> 8);
            o[i * 4 + 3] = 255;
        }
    }
}

/* one decoded picture, if the decoder has one ready: written to dst, returns 1 */
static int dec_take(u32 dst, int dst_stride)
{
    for (int tries = 0; tries < 3; tries++) {
        MFT_OUTPUT_STREAM_INFO si;
        memset(&si, 0, sizeof si);
        IMFTransform_GetOutputStreamInfo(g_dec, 0, &si);
        IMFSample *s = NULL;
        IMFMediaBuffer *mb = NULL;
        if (!(si.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES))) {
            MFCreateSample(&s);
            MFCreateMemoryBuffer(si.cbSize ? si.cbSize : 480 * 272 * 2, &mb);
            IMFSample_AddBuffer(s, mb);
            IMFMediaBuffer_Release(mb);
        }
        MFT_OUTPUT_DATA_BUFFER ob;
        memset(&ob, 0, sizeof ob);
        ob.pSample = s;
        DWORD status = 0;
        HRESULT hr = IMFTransform_ProcessOutput(g_dec, 0, 1, &ob, &status);
        if (ob.pEvents) IMFCollection_Release(ob.pEvents);
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) { if (s) IMFSample_Release(s); dec_pick_output(); continue; }
        if (FAILED(hr)) { if (s) IMFSample_Release(s); return 0; }
        IMFSample *got = ob.pSample;
        int ok = 0;
        IMFMediaBuffer *buf = NULL;
        if (got && SUCCEEDED(IMFSample_ConvertToContiguousBuffer(got, &buf))) {
            IMF2DBuffer *b2 = NULL;
            BYTE *p = NULL; LONG pitch = 0;
            u32 w = g_out_w ? g_out_w : 480, h = g_out_h ? g_out_h : 272;
            if (SUCCEEDED(IMFMediaBuffer_QueryInterface(buf, &IID_IMF2DBuffer, (void **)&b2)) && SUCCEEDED(IMF2DBuffer_Lock2D(b2, &p, &pitch))) {
                DWORD cur = 0;
                IMFMediaBuffer_GetCurrentLength(buf, &cur);
                u32 rows = pitch > 0 ? (u32)(cur / ((DWORD)pitch * 3 / 2)) : h;   /* allocated height, may be padded */
                if (rows < h) rows = h;
                nv12_to_rgba(p, p + (size_t)pitch * rows, (int)pitch, w > 480 ? 480 : (int)w, h > 272 ? 272 : (int)h, dst, dst_stride);
                IMF2DBuffer_Unlock2D(b2);
                ok = 1;
            } else {
                DWORD maxl = 0, cur = 0;
                if (SUCCEEDED(IMFMediaBuffer_Lock(buf, &p, &maxl, &cur))) {
                    int pt = g_out_pitch_hint > 0 ? g_out_pitch_hint : (int)w;
                    nv12_to_rgba(p, p + (size_t)pt * h, pt, w > 480 ? 480 : (int)w, h > 272 ? 272 : (int)h, dst, dst_stride);
                    IMFMediaBuffer_Unlock(buf);
                    ok = 1;
                }
            }
            if (b2) IMF2DBuffer_Release(b2);
            IMFMediaBuffer_Release(buf);
        }
        if (got) IMFSample_Release(got);
        return ok;
    }
    return 0;
}

static void dec_feed(const u8 *p, size_t n, u64 pts)
{
    IMFMediaBuffer *mb = NULL;
    IMFSample *s = NULL;
    if (FAILED(MFCreateMemoryBuffer((DWORD)n, &mb))) return;
    BYTE *q; DWORD ml, cl;
    IMFMediaBuffer_Lock(mb, &q, &ml, &cl);
    memcpy(q, p, n);
    IMFMediaBuffer_Unlock(mb);
    IMFMediaBuffer_SetCurrentLength(mb, (DWORD)n);
    MFCreateSample(&s);
    IMFSample_AddBuffer(s, mb);
    if (pts != (u64)-1) IMFSample_SetSampleTime(s, (LONGLONG)(pts * 1000 / 9));   /* 90 kHz -> 100 ns */
    HRESULT hr = IMFTransform_ProcessInput(g_dec, 0, s, 0);
    if (hr == MF_E_NOTACCEPTING) {          /* a picture is waiting: it was taken by the caller already */
        hr = IMFTransform_ProcessInput(g_dec, 0, s, 0);
    }
    if (FAILED(hr) && mlog()) rt_log("mpeg: decoder refused a frame (%08lX)", hr);
    IMFSample_Release(s);
    IMFMediaBuffer_Release(mb);
}

/* ------------------------------------------------------------------ access units */

static int find_aud(const u8 *b, size_t from, size_t len)
{
    for (size_t i = from; i + 5 <= len; i++)
        if (!b[i] && !b[i + 1] && !b[i + 2] && b[i + 3] == 1 && (b[i + 4] & 0x1F) == 9) return (int)i;
    return -1;
}

static u8 *g_au; static size_t g_au_len, g_au_cap; static u64 g_au_pts;
static int g_au_ready;
static u64 g_frames_in, g_frames_out;

static void write_au(u32 au, u64 pts, u32 size)
{
    if (!au) return;
    SW(au + 0x00, (u32)(pts >> 32)); SW(au + 0x04, (u32)pts);
    SW(au + 0x08, (u32)(pts >> 32)); SW(au + 0x0C, (u32)pts);
    SW(au + 0x14, size);
}

/* ------------------------------------------------------------------ the system calls */

u32 mpeg_QueryMemSize(CPU *c) { return 0x10000; }
u32 mpeg_RingbufferQueryMemSize(CPU *c) { return A(0) * 2048u; }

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
    ring_update();
    return LW(A(0)) - LW(A(0) + 0x0C);
}

u32 mpeg_RingbufferPut(CPU *c)
{
    u32 rb = A(0), want = A(1);
    g_rb = rb;
    ring_update();
    u32 avail = LW(rb) - LW(rb + 0x0C);
    if (want > avail) want = avail;
    if (!want || !LW(rb + 0x18)) return 0;
    u32 got = guest_call(c, LW(rb + 0x18), LW(rb + 0x14), want, LW(rb + 0x1C), 0);
    if ((s32)got <= 0) return got;
    if (got > want) got = want;
    size_t bytes = (size_t)got * 2048;
    if (g_stream_size && g_ps.len + bytes > g_stream_size) bytes = g_stream_size - g_ps.len;
    buf_add(&g_ps, PTR(LW(rb + 0x14)), bytes);
    demux();
    SW(rb + 0x08, LW(rb + 0x08) + got);
    ring_update();
    if (mlog()) { static u32 lastrb; if (rb != lastrb) { lastrb = rb; u32 pl = rb - 0x28; rt_log("mpeg: player %08X skip buttons %08X (all needed: %d)", pl, LW(pl + 0xD8), *(u8 *)PTR(pl + 0xDC)); } }
    if (mlog()) rt_log("mpeg: put %u packets, %zu of %u bytes read, video %zu bytes queued, the game had counted %u of %u, thread %s", got, g_ps.len, g_stream_size,
                       g_v.q.len - g_v.pos, LW(rb - 0x28 + 28), LW(LW(rb - 0x28 + 368) + 264), g_cur->name);
    return got;
}

u32 mpeg_Create(CPU *c)
{
    if (A(0)) SW(A(0), A(1));
    g_rb = A(3);
    mpeg_reset();
    return 0;
}

u32 mpeg_QueryStreamOffset(CPU *c)
{
    u8 *h = PTR(A(1));
    SW(A(2), (u32)h[8] << 24 | (u32)h[9] << 16 | (u32)h[10] << 8 | h[11]);
    /* a new movie starts here */
    mpeg_reset();
    dec_restart();
    g_au_ready = 0;
    la_at3p_reset(g_at3);
    g_snd_len = 0;
    return 0;
}

u32 mpeg_QueryStreamSize(CPU *c)
{
    u8 *h = PTR(A(0));
    g_stream_size = (u32)h[12] << 24 | (u32)h[13] << 16 | (u32)h[14] << 8 | h[15];
    SW(A(1), g_stream_size);
    if (mlog()) rt_log("mpeg: new movie, %u bytes", g_stream_size);
    return 0;
}

u32 mpeg_RegistStream(CPU *c) { return 0x34340000u | A(1); }
u32 mpeg_MallocAvcEsBuf(CPU *c) { return 1; }
u32 mpeg_QueryAtracEsSize(CPU *c) { if (A(1)) SW(A(1), 2112); if (A(2)) SW(A(2), 8192); return 0; }

u32 mpeg_FlushAllStream(CPU *c)
{
    mpeg_reset();
    dec_restart();
    g_au_ready = 0;
    if (g_rb) SW(g_rb + 0x0C, 0);
    return 0;
}

/* sceMpegGetAvcAu(mpeg, stream, au, attr): the next picture's data */
u32 mpeg_GetAvcAu(CPU *c)
{
    u32 au = A(2), attr = A(3);
    Stream *s = &g_v;
    demux();
    int start = find_aud(s->q.b, s->pos, s->q.len);
    if (start < 0) goto none;
    int next = find_aud(s->q.b, (size_t)start + 5, s->q.len);
    if (next < 0) {
        if (!all_read() || g_ps_parsed < g_ps.len) goto none;
        next = (int)s->q.len;                                /* the last picture */
    }
    size_t n = (size_t)(next - start);
    if (n > g_au_cap) { g_au_cap = n * 2; g_au = realloc(g_au, g_au_cap); }
    memcpy(g_au, s->q.b + start, n);
    g_au_len = n;
    Mark *m = mark_for(s, (size_t)start);
    g_au_pts = m && m->pts != (u64)-1 ? m->pts : g_au_pts + 3003;
    g_au_ready = 1;
    s->pos = (size_t)next;
    Mark *e = mark_for(s, s->pos ? s->pos - 1 : 0);
    if (e && e->ps_end > g_ps_used) g_ps_used = e->ps_end;
    if ((size_t)next >= s->q.len && all_read()) g_ps_used = g_ps.len;
    ring_update();
    write_au(au, g_au_pts, (u32)n);
    if (attr) SW(attr, 1);
    g_frames_in++;
    return 0;
none:
    if (mlog()) { static u64 lastn; if (g_frames_in != lastn) { lastn = g_frames_in;
        rt_log("mpeg: no picture ready after %llu (read %zu of %u, used %zu, video left %zu, audio left %zu)", (unsigned long long)g_frames_in,
               g_ps.len, g_stream_size, g_ps_used, g_v.q.len - g_v.pos, g_a.q.len - g_a.pos); } }
    if (all_read() && g_ps_parsed >= g_ps.len) {           /* the movie is over: empty the ring buffer */
        g_ps_used = g_ps.len;
        ring_update();
    }
    return NO_DATA;
}

/* sceMpegAvcDecode(mpeg, au, frame width, &buffer, &done) */
u32 mpeg_AvcDecode(CPU *c)
{
    u32 width = A(2), bufp = A(3), donep = A(4);
    int done = 0;
    if (g_au_ready && dec_open()) {
        u32 dst = bufp ? LW(bufp) : 0;
        int stride = width ? (int)width : 512;
        /* a picture the decoder still holds goes out first, then the new data goes in */
        if (dst) done = dec_take(dst, stride);
        dec_feed(g_au, g_au_len, g_au_pts);
        if (!done && dst) done = dec_take(dst, stride);
        g_au_ready = 0;
        if (done) g_frames_out++;
        if (mlog() && (g_frames_in % 30) == 1)
            rt_log("mpeg: frame %llu in, %llu out, picture at %08X width %u", (unsigned long long)g_frames_in, (unsigned long long)g_frames_out, dst, width);
    }
    if (donep) SW(donep, done ? 1 : 0);
    return 0;
}

u32 mpeg_AvcDecodeStop(CPU *c)
{
    if (mlog()) rt_log("mpeg: picture decoding stopped after %llu pictures", (unsigned long long)g_frames_in);
    if (A(3)) SW(A(3), 0);
    return 0;
}

/* sceMpegGetAtracAu(mpeg, stream, au, attr): the next sound frame */
u32 mpeg_GetAtracAu(CPU *c)
{
    u32 au = A(2), attr = A(3);
    Stream *s = &g_a;
    demux();
    const u8 *b = s->q.b;
    if (s->pos + 8 > s->q.len) return NO_DATA;
    if (b[s->pos] != 0x0F || b[s->pos + 1] != 0xD0) {        /* lost the frame start: look for it */
        size_t i = s->pos;
        while (i + 8 <= s->q.len && !(b[i] == 0x0F && b[i + 1] == 0xD0)) i++;
        s->pos = i;
        if (s->pos + 8 > s->q.len) return NO_DATA;
    }
    size_t fsz = (((size_t)(b[s->pos + 2] & 3) << 8 | b[s->pos + 3]) * 8 + 8) + 8;
    if (s->pos + fsz > s->q.len) return NO_DATA;
    Mark *m = mark_for(s, s->pos);
    u64 pts = m && m->pts != (u64)-1 ? m->pts : 0;
    if (fsz <= sizeof g_snd_frame) { memcpy(g_snd_frame, b + s->pos, fsz); g_snd_len = fsz; }
    s->pos += fsz;
    { static u64 na; na++; if (mlog() && na % 100 == 0) rt_log("mpeg: sound frame %llu, pts %llu, video frame %llu pts %llu", (unsigned long long)na, (unsigned long long)pts, (unsigned long long)g_frames_in, (unsigned long long)g_au_pts); }
    write_au(au, pts, (u32)fsz);
    if (attr) SW(attr, 0);
    return 0;
}

/* sceMpegAtracDecode(mpeg, au, buffer, init): the frame as 2048 stereo 16-bit samples */
u32 mpeg_AtracDecode(CPU *c)
{
    u32 out = A(2);
    if (!out) return 0;
    s16 *o = (s16 *)PTR(out);
    memset(o, 0, 2048 * 4);
    if (g_snd_len < 16) return 0;
    const u8 *h = g_snd_frame;
    int ch = (h[2] >> 2) & 7, ba = (((h[2] & 3) << 8) | h[3]) * 8 + 8;
    if (ch < 1 || ch > 2) ch = 2;
    if (ba > (int)g_snd_len - 8) return 0;
    if (!g_at3 || ch != g_at3_ch || ba != g_at3_ba) {
        la_at3p_close(g_at3);
        g_at3 = la_at3p_open(ch, ba);
        g_at3_ch = ch; g_at3_ba = ba;
        if (!g_at3) { rt_log("mpeg: ATRAC3plus decoder did not start (%d channels, %d bytes a frame)", ch, ba); return 0; }
    }
    static float L[2048 + 64], R[2048 + 64];
    int n = la_at3p_decode(g_at3, h + 8, ba, L, R);
    if (n < 0) { if (mlog()) rt_log("mpeg: bad sound frame (%d)", n); return 0; }
    if (n > 2048) n = 2048;
    for (int i = 0; i < n; i++) {
        float l = L[i], r = ch == 2 ? R[i] : L[i];
        int a = (int)(l * 32768.0f), b = (int)(r * 32768.0f);
        o[2 * i] = (s16)(a > 32767 ? 32767 : a < -32768 ? -32768 : a);
        o[2 * i + 1] = (s16)(b > 32767 ? 32767 : b < -32768 ? -32768 : b);
    }
    { static FILE *dump; static int tried; const char *dp;    /* NATIVE_DUMP_MOVIE_SOUND=file: raw 16-bit stereo, for checking */
      if (!tried) { tried = 1; if ((dp = getenv("NATIVE_DUMP_MOVIE_SOUND"))) dump = fopen(dp, "wb"); }
      if (dump) { fwrite(o, 4, (size_t)n, dump); fflush(dump); } }
    return 0;
}

/* the player closing a movie (logged: tells why a movie ended) */
u32 mpeg_Delete(CPU *c) { if (mlog()) rt_log("mpeg: movie closed after %llu pictures (read %zu of %u)", (unsigned long long)g_frames_in, g_ps.len, g_stream_size); return 0; }
u32 mpeg_UnRegistStream(CPU *c) { if (mlog()) rt_log("mpeg: stream %X closed", A(1)); return 0; }
