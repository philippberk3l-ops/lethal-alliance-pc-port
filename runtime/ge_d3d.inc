/* ge_d3d.inc: the GE drawn with Direct3D 11 WARP, on the processor (never the graphics card).

   Included into ge.c (it uses the Raster state and Target records directly). It compiles
   shaders once, and uses WARP only.

   Each render target lives in a Direct3D texture with its own depth/stencil buffer. The
   copy in Target.color is only refreshed when someone needs the pixels (VRAM write-back,
   screenshots). VRAM is written back when the game or the GE reads a target's memory as
   anything other than a texture of the same format; drawing into a target that is then
   used as a texture stays in Direct3D. */

#include <d3d11.h>
#include <d3dcompiler.h>

typedef struct GdTarget {
    int W, H;
    ID3D11Texture2D *color, *depth, *snap, *stage;
    ID3D11RenderTargetView *rtv;
    ID3D11DepthStencilView *dsv;
    ID3D11ShaderResourceView *snap_srv, *color_srv;
    int snap_stale;                     /* drawn to since the sampling copy was taken */
} GdTarget;

typedef struct { float x, y, z, w; float r, g, b, a; float u, v, fog, pad; } GdVert;

typedef struct {
    int m0[4];      /* tex_on, tfunc, talpha, tdouble */
    int m1[4];      /* fog_on, atest_on, afunc, clear */
    int m2[4];      /* aref, amask, stencil value into alpha (on, value) */
    float tenv[4], fogc[4], uvxf[4];
    int m3[4];      /* palette lookup: on (2: one byte of a 32-bit pixel), shift, mask, start | target format << 8 */
    float ex[4];    /* texture width in texels */
} GdConst;

static DWORD g_gd_thread;
static ID3D11Device *g_dev;
static ID3D11DeviceContext *g_ctx;
static ID3D11VertexShader *g_vs, *g_vs_blit;
static ID3D11PixelShader *g_ps, *g_ps_blit;
static ID3D11InputLayout *g_il;
static ID3D11Buffer *g_vb, *g_cb, *g_cb_blit;
static ID3D11RasterizerState *g_rs;
static ID3D11SamplerState *g_samp[8];
static IDXGISwapChain *g_swap;
static ID3D11RenderTargetView *g_back_rtv;
static int g_swap_w, g_swap_h;
static UINT g_vb_pos;
static u64 g_gd_draws;   /* counts batches drawn: a new picture since the last present? */
u64 g_gd_presents, g_gd_snaps, g_gd_batches, g_gd_zout, g_gd_present_us;
static u64 gd_now_us(void) { LARGE_INTEGER f, c; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c); return (u64)(c.QuadPart * 1000000.0 / f.QuadPart); }   /* for the speed log */
#define GD_VB_BYTES (8u << 20)

static const char *g_gd_hlsl =
"cbuffer C : register(b0) { int4 m0; int4 m1; int4 m2; float4 tenv; float4 fogc; float4 uvxf; int4 m3; float4 ex; };\n"
/* Each mode is a number in a specialised shader (gd_pixel_shader), or read from the constants in the general one. */
"#ifndef SPECIAL\n"
"#define TEX_ON m0.x\n#define TFUNC m0.y\n#define TALPHA m0.z\n#define TDOUBLE m0.w\n#define FOG_ON m1.x\n#define ATEST m1.y\n"
"#define AFUNC m1.z\n#define CLEARING m1.w\n#define DEPAL m3.x\n#define VRAMDATA (fogc.w > 0)\n#define STALPHA m2.z\n#define TWO_OUTPUTS 1\n"
"#endif\n"
"Texture2D tx : register(t0); SamplerState sm : register(s0); Texture2D pal : register(t1);\n"
/* a render target read as palette indices: rebuild the PSP pixel value, then look it up */
"float4 depal(float4 t, float u) {\n"
"  int f = m3.w >> 8; uint v;\n"
"  if (f == 3) { uint4 q = (uint4)round(t * 255); v = q.r | q.g << 8 | q.b << 16 | q.a << 24; }\n"
"  else if (f == 0) { uint3 q = (uint3)round(t.rgb * float3(31, 63, 31)); v = q.r | q.g << 5 | q.b << 11; }\n"
"  else if (f == 1) { uint4 q = (uint4)round(t * float4(31, 31, 31, 1)); v = q.r | q.g << 5 | q.b << 10 | q.a << 15; }\n"
"  else { uint4 q = (uint4)round(t * 15); v = q.r | q.g << 4 | q.b << 8 | q.a << 12; }\n"
"  if (m3.x == 2) v = (v >> (((uint)floor(u * ex.x) & 3) * 8)) & 255;\n"
"  uint i = (((v >> (uint)m3.y) & (uint)m3.z) | ((uint)(m3.w & 31) << 4)) & 511;\n"
"  return pal.Load(int3(i, 0, 0)); }\n"
"struct VI { float4 p : POSITION; float4 c : COLOR; float3 t : TEXCOORD0; };\n"
"struct VO { float4 p : SV_Position; float4 c : COLOR; float3 t : TEXCOORD0; };\n"
"VO vs(VI i) { VO o; o.p = i.p; o.c = i.c / 255.0; o.t = i.t; return o; }\n"
"bool cmp(int f, int a, int b) {\n"
"  if (f == 0) return false; if (f == 1) return true; if (f == 2) return a == b; if (f == 3) return a != b;\n"
"  if (f == 4) return a < b; if (f == 5) return a <= b; if (f == 6) return a > b; return a >= b; }\n"
/* two outputs (dual-source blending): o.c0 is stored, its alpha the stencil value when the
   draw writes the stencil (the PSP keeps the stencil in the picture's alpha); blending
   uses the draw's own alpha from o.c1 */
"struct PO { float4 c0 : SV_Target0;\n"
"#if TWO_OUTPUTS\n#define C1(v) o.c1 = v;\n  float4 c1 : SV_Target1;\n#else\n#define C1(v)\n#endif\n};\n"
"PO ps(VO i) {\n"
"  PO o; float4 c = saturate(i.c);\n"
"  if (CLEARING) { o.c0 = c; C1(c) return o; }\n"
"  if (TEX_ON) {\n"
/* video memory read as data (fogc.w: the picture's scale): every pixel of a PSP pixel's block
   reads the texel the PSP read at its centre. Read in between, a pass that steps 4 bytes per
   pixel to pick one colour channel hits two others in turn: vertical stripes. */
"    float2 uv = i.t.xy;\n"
"    if (VRAMDATA) { float2 d = (floor(i.p.xy / fogc.w) + 0.5) * fogc.w - i.p.xy; uv += ddx(i.t.xy) * d.x + ddy(i.t.xy) * d.y + tenv.w; }\n"
"    float4 t = tx.Sample(sm, uv * uvxf.xy + uvxf.zw);\n"
"    if (DEPAL) t = depal(t, uv.x);\n"
"    float3 x;\n"
"    if (TFUNC == 0) x = c.rgb * t.rgb;\n"
"    else if (TFUNC == 1) x = TALPHA ? lerp(c.rgb, t.rgb, t.a) : t.rgb;\n"
"    else if (TFUNC == 2) x = c.rgb * (1 - t.rgb) + tenv.rgb * t.rgb;\n"
"    else if (TFUNC == 3) x = t.rgb;\n"
"    else x = c.rgb + t.rgb;\n"
"    if (TDOUBLE) x *= 2;\n"
"    c.rgb = saturate(x);\n"
"    if (TALPHA) { if (TFUNC == 0 || TFUNC == 2 || TFUNC == 4) c.a *= t.a; else if (TFUNC == 3) c.a = t.a; }\n"
"  }\n"
"  if (FOG_ON) { float f = saturate(i.t.z); c.rgb = c.rgb * f + fogc.rgb * (1 - f); }\n"
"  if (ATEST) { int a = (int)(c.a * 255 + 0.5) & m2.y; if (!cmp(AFUNC, a, m2.x & m2.y)) discard; }\n"
"  o.c0 = c; C1(c)\n"
"  if (STALPHA) o.c0.a = m2.w / 255.0;\n"
"  return o;\n"
"}\n"
/* the final picture onto the window */
"cbuffer B : register(b0) { float4 rect; float4 uvr; };\n"
"struct BO { float4 p : SV_Position; float2 t : TEXCOORD0; };\n"
"BO vs_blit(uint id : SV_VertexID) { BO o; float2 q = float2(id & 1, id >> 1);\n"
"  o.p = float4(rect.x + q.x * rect.z, rect.y - q.y * rect.w, 0, 1); o.t = q * uvr.xy; return o; }\n"
"float4 ps_blit(BO i) : SV_Target { return float4(tx.Sample(sm, i.t).rgb, 1); }\n";

static void *gd_compile_with(const char *entry, const char *model, const D3D_SHADER_MACRO *mac)
{
    ID3DBlob *b = NULL, *err = NULL;
    if (FAILED(D3DCompile(g_gd_hlsl, strlen(g_gd_hlsl), "ge", mac, NULL, entry, model, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &b, &err))) {
        rt_log("GE (Direct3D): shader %s did not compile: %s", entry, err ? (char *)ID3D10Blob_GetBufferPointer(err) : "?");
        return NULL;
    }
    return b;
}
static void *gd_compile(const char *entry, const char *model) { return gd_compile_with(entry, model, NULL); }

/* One small pixel shader per way of drawing, made the first time it is needed. The general shader
   contains "discard", so WARP can't test depth before shading, and it shades every hidden pixel;
   it also decides everything again for each pixel. NATIVE_ONE_SHADER=1 draws with that one only. */
static ID3D11PixelShader *gd_pixel_shader(const GdConst *k)
{
    static int one = -1; if (one < 0) one = getenv("NATIVE_ONE_SHADER") != NULL;
    static struct { u32 key; ID3D11PixelShader *ps; } made[256];
    static int nmade;
    if (one) return g_ps;
    int clear = k->m1[3] != 0, tex = !clear && k->m0[0], atest = !clear && k->m1[1];
    if (atest && (k->m1[2] == 1 || (k->m1[2] == 7 && (k->m2[0] & k->m2[1]) == 0))) atest = 0;   /* always passes */
    int v[11] = {tex, tex ? k->m0[1] > 4 ? 4 : k->m0[1] : 0, tex && k->m0[2], tex && k->m0[3], !clear && k->m1[0], atest,
                 atest ? k->m1[2] : 0, clear, tex ? k->m3[0] : 0, tex && k->fogc[3] > 0, !clear && k->m2[2]};
    u32 key = 1;
    for (int i = 0; i < 11; i++) key = key * (i == 1 ? 5 : i == 6 ? 8 : i == 8 ? 3 : 2) + (u32)v[i];
    for (int i = 0; i < nmade; i++)
        if (made[i].key == key) {
            if (i) { ID3D11PixelShader *p = made[i].ps; made[i] = made[i - 1]; made[i - 1].key = key; made[i - 1].ps = p; return p; }
            return made[i].ps;
        }
    if (nmade == 256) return g_ps;
    static const char *names[11] = {"TEX_ON", "TFUNC", "TALPHA", "TDOUBLE", "FOG_ON", "ATEST", "AFUNC", "CLEARING", "DEPAL", "VRAMDATA", "STALPHA"};
    static const char *num[8] = {"0", "1", "2", "3", "4", "5", "6", "7"};
    D3D_SHADER_MACRO mac[14] = {{"SPECIAL", "1"}};
    for (int i = 0; i < 11; i++) { mac[i + 1].Name = names[i]; mac[i + 1].Definition = num[v[i] & 7]; }
    mac[12].Name = "TWO_OUTPUTS"; mac[12].Definition = num[v[10]];
    u64 t0 = gd_now_us();
    ID3DBlob *b = gd_compile_with("ps", "ps_4_0", mac);
    ID3D11PixelShader *p = NULL;
    if (b) { ID3D11Device_CreatePixelShader(g_dev, ID3D10Blob_GetBufferPointer(b), ID3D10Blob_GetBufferSize(b), NULL, &p); ID3D10Blob_Release(b); }
    if (!p) p = g_ps;
    made[nmade].key = key; made[nmade++].ps = p;
    rt_log("GE: pixel shader %d made in %.1f ms (texture %d mode %d alpha %d double %d, fog %d, alpha test %d/%d, clear %d, palette %d, data %d, stencil %d)", nmade,
           (gd_now_us() - t0) / 1000.0, v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9], v[10]);
    return p;
}

static int gd_init(void)
{
    /* WARP only, on the processor: this PC bluescreens when its NVIDIA graphics card is
       under load, so the port never creates a hardware device. */
    D3D_FEATURE_LEVEL fl;
    HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT, NULL, 0,
                                   D3D11_SDK_VERSION, &g_dev, &fl, &g_ctx);
    int warp = 1;
    if (FAILED(hr)) {
        rt_log("GE: Direct3D 11 is not available; drawing with the older renderer");
        return 0;
    }
    ID3DBlob *vs = gd_compile("vs", "vs_4_0"), *ps = gd_compile("ps", "ps_4_0");
    ID3DBlob *vsb = gd_compile("vs_blit", "vs_4_0"), *psb = gd_compile("ps_blit", "ps_4_0");
    if (!vs || !ps || !vsb || !psb) return 0;
    ID3D11Device_CreateVertexShader(g_dev, ID3D10Blob_GetBufferPointer(vs), ID3D10Blob_GetBufferSize(vs), NULL, &g_vs);
    ID3D11Device_CreatePixelShader(g_dev, ID3D10Blob_GetBufferPointer(ps), ID3D10Blob_GetBufferSize(ps), NULL, &g_ps);
    ID3D11Device_CreateVertexShader(g_dev, ID3D10Blob_GetBufferPointer(vsb), ID3D10Blob_GetBufferSize(vsb), NULL, &g_vs_blit);
    ID3D11Device_CreatePixelShader(g_dev, ID3D10Blob_GetBufferPointer(psb), ID3D10Blob_GetBufferSize(psb), NULL, &g_ps_blit);
    D3D11_INPUT_ELEMENT_DESC el[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 32, D3D11_INPUT_PER_VERTEX_DATA, 0},
    };
    ID3D11Device_CreateInputLayout(g_dev, el, 3, ID3D10Blob_GetBufferPointer(vs), ID3D10Blob_GetBufferSize(vs), &g_il);
    D3D11_BUFFER_DESC bd = {GD_VB_BYTES, D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
    ID3D11Device_CreateBuffer(g_dev, &bd, NULL, &g_vb);
    D3D11_BUFFER_DESC cd = {sizeof(GdConst), D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
    ID3D11Device_CreateBuffer(g_dev, &cd, NULL, &g_cb);
    cd.ByteWidth = 32;
    ID3D11Device_CreateBuffer(g_dev, &cd, NULL, &g_cb_blit);
    D3D11_RASTERIZER_DESC rd = {D3D11_FILL_SOLID, D3D11_CULL_NONE, FALSE, 0, 0, 0, FALSE, TRUE, FALSE, FALSE};
    ID3D11Device_CreateRasterizerState(g_dev, &rd, &g_rs);
    for (int i = 0; i < 8; i++) {
        D3D11_SAMPLER_DESC s = {0};
        /* the nearest size of an enlarged texture, not a blend of two: a blend costs WARP twice the reading */
        s.Filter = !(i & 1) ? D3D11_FILTER_MIN_MAG_MIP_POINT : getenv("NATIVE_TRILINEAR") ? D3D11_FILTER_MIN_MAG_MIP_LINEAR : D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
        s.AddressU = (i & 2) ? D3D11_TEXTURE_ADDRESS_CLAMP : D3D11_TEXTURE_ADDRESS_WRAP;
        s.AddressV = (i & 4) ? D3D11_TEXTURE_ADDRESS_CLAMP : D3D11_TEXTURE_ADDRESS_WRAP;
        s.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        s.MaxLOD = D3D11_FLOAT32_MAX;
        ID3D11Device_CreateSamplerState(g_dev, &s, &g_samp[i]);
    }
    g_gd_thread = GetCurrentThreadId();
    { void prof_start(void); prof_start(); }
    rt_log("GE: drawing with Direct3D 11 %s", warp ? "WARP (software)" : "hardware acceleration");
    return 1;
}

/* ------------------------------------------------------------------ targets and textures */

static GdTarget *gd_target_new(int W, int H)
{
    GdTarget *g = calloc(1, sizeof *g);
    g->W = W; g->H = H;
    D3D11_TEXTURE2D_DESC d = {(UINT)W, (UINT)H, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT,
                              D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0};
    ID3D11Device_CreateTexture2D(g_dev, &d, NULL, &g->color);
    ID3D11Device_CreateRenderTargetView(g_dev, (ID3D11Resource *)g->color, NULL, &g->rtv);
    ID3D11Device_CreateShaderResourceView(g_dev, (ID3D11Resource *)g->color, NULL, &g->color_srv);
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    ID3D11Device_CreateTexture2D(g_dev, &d, NULL, &g->snap);
    ID3D11Device_CreateShaderResourceView(g_dev, (ID3D11Resource *)g->snap, NULL, &g->snap_srv);
    d.Format = DXGI_FORMAT_D24_UNORM_S8_UINT; d.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    ID3D11Device_CreateTexture2D(g_dev, &d, NULL, &g->depth);
    ID3D11Device_CreateDepthStencilView(g_dev, (ID3D11Resource *)g->depth, NULL, &g->dsv);
    ID3D11DeviceContext_ClearDepthStencilView(g_ctx, g->dsv, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.0f, 0);
    g->snap_stale = 1;
    return g;
}

#define GD_RELEASE(p) do { if (p) { IUnknown_Release((IUnknown *)(p)); (p) = NULL; } } while (0)

static void gd_target_free(GdTarget *g)
{
    if (!g) return;
    GD_RELEASE(g->rtv); GD_RELEASE(g->dsv); GD_RELEASE(g->snap_srv); GD_RELEASE(g->color_srv);
    GD_RELEASE(g->color); GD_RELEASE(g->depth); GD_RELEASE(g->snap); GD_RELEASE(g->stage);
    free(g);
}

static void gd_target_upload(GdTarget *g, const u32 *px)
{
    ID3D11DeviceContext_UpdateSubresource(g_ctx, (ID3D11Resource *)g->color, 0, NULL, px, (UINT)g->W * 4, 0);
    g->snap_stale = 1;
}

static void gd_target_download(GdTarget *g, u32 *px)
{
    if (!g->stage) {
        D3D11_TEXTURE2D_DESC d = {(UINT)g->W, (UINT)g->H, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0}, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0};
        ID3D11Device_CreateTexture2D(g_dev, &d, NULL, &g->stage);
    }
    ID3D11DeviceContext_CopyResource(g_ctx, (ID3D11Resource *)g->stage, (ID3D11Resource *)g->color);
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ID3D11DeviceContext_Map(g_ctx, (ID3D11Resource *)g->stage, 0, D3D11_MAP_READ, 0, &m))) return;
    for (int y = 0; y < g->H; y++) memcpy(px + (size_t)y * g->W, (u8 *)m.pData + (size_t)y * m.RowPitch, (size_t)g->W * 4);
    ID3D11DeviceContext_Unmap(g_ctx, (ID3D11Resource *)g->stage, 0);
}

typedef struct GdTex { ID3D11Texture2D *tex; ID3D11ShaderResourceView *srv; } GdTex;

static GdTex *gd_tex_new(int w, int h, const u32 *px)
{
    GdTex *t = calloc(1, sizeof *t);
    D3D11_TEXTURE2D_DESC d = {(UINT)w, (UINT)h, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0}, D3D11_USAGE_IMMUTABLE, D3D11_BIND_SHADER_RESOURCE, 0, 0};
    D3D11_SUBRESOURCE_DATA sd = {px, (UINT)w * 4, 0};
    ID3D11Device_CreateTexture2D(g_dev, &d, &sd, &t->tex);
    ID3D11Device_CreateShaderResourceView(g_dev, (ID3D11Resource *)t->tex, NULL, &t->srv);
    return t;
}

/* An enlarged texture, with smaller copies for the distance down to the size the game made: one big
   picture alone would shimmer far away and be slow to read. Not smaller than that, because pictures
   that share one texture would run into each other. Colours are weighted by alpha. */
static GdTex *gd_tex_new_hd(int w, int h, const u32 *px, int gamew, int gameh)
{
    D3D11_SUBRESOURCE_DATA sd[8]; u32 *own[8] = {0};
    int n = 1, lw = w, lh = h;
    sd[0].pSysMem = px; sd[0].SysMemPitch = (UINT)w * 4; sd[0].SysMemSlicePitch = 0;
    const u32 *from = px;
    while (n < 8 && lw / 2 >= gamew && lh / 2 >= gameh && !(lw & 1) && !(lh & 1)) {
        int nw = lw / 2, nh = lh / 2;
        u32 *to = malloc((size_t)nw * nh * 4);
        if (!to) break;
        for (int y = 0; y < nh; y++) for (int x = 0; x < nw; x++) {
            const u32 *q = from + (size_t)y * 2 * lw + x * 2;
            u32 p[4] = {q[0], q[1], q[lw], q[lw + 1]}, a = 0, c[3] = {0, 0, 0}, r = 0;
            for (int i = 0; i < 4; i++) a += p[i] >> 24;
            for (int i = 0; i < 4; i++) { u32 k = a ? p[i] >> 24 : 1; for (int j = 0; j < 3; j++) c[j] += ((p[i] >> (j * 8)) & 255) * k; }
            u32 d = a ? a : 4;
            for (int j = 0; j < 3; j++) r |= ((c[j] + d / 2) / d) << (j * 8);
            to[(size_t)y * nw + x] = r | ((a + 2) / 4) << 24;
        }
        sd[n].pSysMem = to; sd[n].SysMemPitch = (UINT)nw * 4; sd[n].SysMemSlicePitch = 0;
        own[n++] = to; from = to; lw = nw; lh = nh;
    }
    GdTex *t = calloc(1, sizeof *t);
    D3D11_TEXTURE2D_DESC d = {(UINT)w, (UINT)h, (UINT)n, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0}, D3D11_USAGE_IMMUTABLE, D3D11_BIND_SHADER_RESOURCE, 0, 0};
    if (SUCCEEDED(ID3D11Device_CreateTexture2D(g_dev, &d, sd, &t->tex)))
        ID3D11Device_CreateShaderResourceView(g_dev, (ID3D11Resource *)t->tex, NULL, &t->srv);
    for (int i = 1; i < n; i++) free(own[i]);
    return t;
}

static void gd_tex_free(GdTex *t)
{
    if (!t) return;
    GD_RELEASE(t->srv); GD_RELEASE(t->tex);
    free(t);
}

/* ------------------------------------------------------------------ state objects (cached) */

typedef struct { D3D11_BLEND_DESC d; ID3D11BlendState *s; } BlendCache;
typedef struct { D3D11_DEPTH_STENCIL_DESC d; ID3D11DepthStencilState *s; } DepthCache;
static BlendCache g_bc[256]; static int g_nbc;
static DepthCache g_dc[256]; static int g_ndc;

static ID3D11BlendState *gd_blend(const D3D11_BLEND_DESC *d)
{
    for (int i = 0; i < g_nbc; i++) if (!memcmp(&g_bc[i].d, d, sizeof *d)) return g_bc[i].s;
    ID3D11BlendState *s = NULL;
    ID3D11Device_CreateBlendState(g_dev, d, &s);
    if (g_nbc < 256) { g_bc[g_nbc].d = *d; g_bc[g_nbc++].s = s; }
    return s;
}

static ID3D11DepthStencilState *gd_depth(const D3D11_DEPTH_STENCIL_DESC *d)
{
    for (int i = 0; i < g_ndc; i++) if (!memcmp(&g_dc[i].d, d, sizeof *d)) return g_dc[i].s;
    ID3D11DepthStencilState *s = NULL;
    ID3D11Device_CreateDepthStencilState(g_dev, d, &s);
    if (g_ndc < 256) { g_dc[g_ndc].d = *d; g_dc[g_ndc++].s = s; }
    return s;
}

static const D3D11_COMPARISON_FUNC k_cmp[8] = {
    D3D11_COMPARISON_NEVER, D3D11_COMPARISON_ALWAYS, D3D11_COMPARISON_EQUAL, D3D11_COMPARISON_NOT_EQUAL,
    D3D11_COMPARISON_LESS, D3D11_COMPARISON_LESS_EQUAL, D3D11_COMPARISON_GREATER, D3D11_COMPARISON_GREATER_EQUAL};
static const D3D11_STENCIL_OP k_sop[8] = {
    D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_ZERO, D3D11_STENCIL_OP_REPLACE, D3D11_STENCIL_OP_INVERT,
    D3D11_STENCIL_OP_INCR_SAT, D3D11_STENCIL_OP_DECR_SAT, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP};

/* One PSP blend factor. The doubled ones (2 x alpha) have no Direct3D match: plain alpha. */
static D3D11_BLEND gd_factor(int k, int is_src, u32 fix, u32 other_fix, int other_is_fix, int *use_const)
{
    switch (k) {
    case 0: return is_src ? D3D11_BLEND_DEST_COLOR : D3D11_BLEND_SRC_COLOR;
    case 1: return is_src ? D3D11_BLEND_INV_DEST_COLOR : D3D11_BLEND_INV_SRC_COLOR;
    case 2: case 6: return D3D11_BLEND_SRC1_ALPHA;
    case 3: case 7: return D3D11_BLEND_INV_SRC1_ALPHA;
    case 4: case 8: return D3D11_BLEND_DEST_ALPHA;
    case 5: case 9: return D3D11_BLEND_INV_DEST_ALPHA;
    default:
        fix &= 0xFFFFFF;
        if (fix == 0xFFFFFF) return D3D11_BLEND_ONE;
        if (fix == 0) return D3D11_BLEND_ZERO;
        /* one constant colour per draw: the other factor may already hold it, or its inverse */
        if (other_is_fix && (other_fix & 0xFFFFFF) != 0 && (other_fix & 0xFFFFFF) != 0xFFFFFF && *use_const) {
            if ((fix ^ 0xFFFFFF) == (other_fix & 0xFFFFFF)) return D3D11_BLEND_INV_BLEND_FACTOR;
            return D3D11_BLEND_BLEND_FACTOR;
        }
        *use_const = 1;
        return D3D11_BLEND_BLEND_FACTOR;
    }
}

/* ------------------------------------------------------------------ drawing */

#define GD_BATCH 65536
static GdVert g_gb[GD_BATCH];
static int g_ngb;
static Raster g_gb_state;                 /* the state the batched vertices are drawn with */
static GdTex *g_gb_tex;

extern u64 g_gd_zout;
static void gd_vertex(GdVert *o, const Vtx *v, const Raster *Q, int through, const Vtx *colsrc)
{
    float W = (float)(Q->t->w * Q->s), H = (float)(Q->t->h * Q->s);
    float iw = through ? 1.0f : v->w, w = iw > 0 ? 1.0f / iw : 1.0f;
    /* Not clamped here: clamping a corner moves the whole triangle's depth plane, so objects
       behind a large wall could win the depth test and show through it. With depth clipping
       off, Direct3D clamps each pixel's depth to 0..1 instead, as the PSP does. */
    float z = v->z / 65535.0f;
    if (!through && (z < 0 || z > 1)) g_gd_zout++;
    o->x = (v->x / W * 2 - 1) * w;
    o->y = (1 - v->y / H * 2) * w;
    o->z = z * w;
    o->w = w;
    o->r = colsrc->r; o->g = colsrc->g; o->b = colsrc->b; o->a = colsrc->a;
    o->u = through && Q->uv_w ? v->u / Q->uv_w : v->u;
    o->v = through && Q->uv_h ? v->v / Q->uv_h : v->v;
    o->fog = v->fog;
    o->pad = 0;
}

static void gd_submit(void);
static void gd_detail_add(const Raster *Q, u64 px, u64 tris);
/* pixels drawn per render target (PSP pixels; times scale^2 on screen), for the speed log */
static struct { u32 addr; double px; } g_area[8];
static void gd_count_area(const Target *t, float a)
{
    for (int i = 0; i < 8; i++) {
        if (g_area[i].addr == t->addr || !g_area[i].addr) { g_area[i].addr = t->addr; g_area[i].px += a * t->s * t->s; return; }
    }
}
void gd_area_report(double sec)
{
    char b[512]; int n = 0;
    for (int i = 0; i < 8 && g_area[i].addr; i++) { n += snprintf(b + n, sizeof b - n, " %08X %.1f Mpx/s", g_area[i].addr, g_area[i].px / sec / 1e6); g_area[i].px = 0; g_area[i].addr = 0; }
    if (n) rt_log("drawn:%s", b);
}

/* A clear that fills the whole picture with one colour: Direct3D's own clear commands are a plain
   memory fill in WARP, where drawing the same rectangles shades every pixel (3 full-screen clears a
   frame were about a quarter of all the pixel work at scale 4). Anything partial goes the normal way. */
u64 g_gd_fastclears;
static int gd_fast_clear(const Raster *Q, GdTarget *g, int n)
{
    static int off = -1; if (off < 0) off = getenv("NATIVE_NO_FAST_CLEAR") != NULL;
    int rgb = Q->clear_bits & 1, a = (Q->clear_bits >> 1) & 1, z = (Q->clear_bits >> 2) & 1;
    if (off || rgb != a || Q->rgbmask || (Q->amaskw >> 24)) return 0;      /* colour and alpha together, unmasked */
    if (Q->sx0 > 0 || Q->sy0 > 0 || Q->sx1 + 1 < g->W || Q->sy1 + 1 < g->H) return 0;   /* scissor: whole picture */
    const GdVert *v = g_gb;
    float x0 = 9, x1 = -9, y0 = 9, y1 = -9, area = 0;
    for (int i = 0; i < n; i++) {
        if (v[i].r != v[0].r || v[i].g != v[0].g || v[i].b != v[0].b || v[i].a != v[0].a || v[i].z != v[0].z || v[i].w != 1) return 0;
        if (v[i].x < x0) x0 = v[i].x; if (v[i].x > x1) x1 = v[i].x;
        if (v[i].y < y0) y0 = v[i].y; if (v[i].y > y1) y1 = v[i].y;
    }
    for (int i = 0; i + 2 < n; i += 3) {
        float ar = ((v[i + 1].x - v[i].x) * (v[i + 2].y - v[i].y) - (v[i + 1].y - v[i].y) * (v[i + 2].x - v[i].x)) * 0.5f;
        area += ar < 0 ? -ar : ar;
    }
    /* clip space: the whole picture is -1..1 both ways, area 4; side-by-side strips add up to it */
    if (x0 > -0.999f || x1 < 0.999f || y0 > -0.999f || y1 < 0.999f || area < 3.99f || area > 4.0f * (x1 - x0) * (y1 - y0) / 4.0f + 0.01f) return 0;
    if (rgb) {
        float c[4] = {v[0].r / 255.0f, v[0].g / 255.0f, v[0].b / 255.0f, v[0].a / 255.0f};
        ID3D11DeviceContext_ClearRenderTargetView(g_ctx, g->rtv, c);
    }
    UINT flags = (z ? D3D11_CLEAR_DEPTH : 0) | (a ? D3D11_CLEAR_STENCIL : 0);
    if (flags) {
        float d = v[0].z; d = d < 0 ? 0 : d > 1 ? 1 : d;
        ID3D11DeviceContext_ClearDepthStencilView(g_ctx, g->dsv, flags, d, (UINT8)(v[0].a < 0 ? 0 : v[0].a > 255 ? 255 : v[0].a));
    }
    g_gd_fastclears++;
    return 1;
}

static int g_gb_through;                  /* the batch's draws are 2D (through mode): for the speed log */
static void gd_add_triangle(const Vtx *a, const Vtx *b, const Vtx *c, int through)
{
    g_gb_through = through;
    const Raster *Q = &g_gb_state;
    float area = (b->x - a->x) * (c->y - a->y) - (b->y - a->y) * (c->x - a->x);
    if (area == 0) return;
    static int no_cull = -1; if (no_cull < 0) no_cull = getenv("NATIVE_NO_CULL") != NULL;
    if (!through && Q->cull_on && !no_cull) {
        int cw = area < 0;
        if (Q->cull_cw ? !cw : cw) return;
    }
    if (g_ngb + 3 > GD_BATCH) gd_submit();
    gd_count_area(Q->t, area < 0 ? -area / 2 : area / 2);
    const Vtx *col = Q->flat ? c : NULL;
    gd_vertex(&g_gb[g_ngb++], a, Q, through, col ? col : a);
    gd_vertex(&g_gb[g_ngb++], b, Q, through, col ? col : b);
    gd_vertex(&g_gb[g_ngb++], c, Q, through, col ? col : c);
}

static void gd_add_sprite(const Vtx *a, const Vtx *b, int through)
{
    g_gb_through = through;
    const Raster *Q = &g_gb_state;
    if (g_ngb + 6 > GD_BATCH) gd_submit();
    gd_count_area(Q->t, fabsf((b->x - a->x) * (b->y - a->y)));
    Vtx q[4] = {*b, *b, *b, *b};
    q[0].x = a->x; q[0].y = a->y; q[0].u = a->u; q[0].v = a->v;
    q[1].x = b->x; q[1].y = a->y; q[1].u = b->u; q[1].v = a->v;
    q[2].x = a->x; q[2].y = b->y; q[2].u = a->u; q[2].v = b->v;
    q[3].x = b->x; q[3].y = b->y; q[3].u = b->u; q[3].v = b->v;
    for (int i = 0; i < 4; i++) q[i].w = 1.0f;       /* sprites are flat on the screen: no perspective */
    static const int ix[6] = {0, 1, 2, 1, 3, 2};
    for (int i = 0; i < 6; i++) {
        gd_vertex(&g_gb[g_ngb], &q[ix[i]], Q, through, b);
        if (!through) { g_gb[g_ngb].u = q[ix[i]].u; g_gb[g_ngb].v = q[ix[i]].v; }
        g_ngb++;
    }
}

static void gd_submit_(void);
static void gd_submit(void)
{
    if (!g_ngb) return;
    extern u64 g_perf_submit_us;
    u64 t0 = now_us();
    gd_submit_();
    g_perf_submit_us += now_us() - t0;
}
static D3D11_BLEND gd_one_output(D3D11_BLEND b)
{
    return b == D3D11_BLEND_SRC1_COLOR ? D3D11_BLEND_SRC_COLOR : b == D3D11_BLEND_INV_SRC1_COLOR ? D3D11_BLEND_INV_SRC_COLOR :
           b == D3D11_BLEND_SRC1_ALPHA ? D3D11_BLEND_SRC_ALPHA : b == D3D11_BLEND_INV_SRC1_ALPHA ? D3D11_BLEND_INV_SRC_ALPHA : b;
}
static void gd_submit_(void)
{
    if (!g_ngb) return;
    const Raster *Q = &g_gb_state;
    Target *t = Q->t;
    GdTarget *g = t->gd;
    int n = g_ngb;
    g_ngb = 0;
    if (!g) return;
    if (Q->clear && gd_fast_clear(Q, g, n)) { g->snap_stale = 1; t->gpu_dirty = 1; return; }

    /* vertices */
    UINT bytes = (UINT)n * sizeof(GdVert);
    D3D11_MAP how = D3D11_MAP_WRITE_NO_OVERWRITE;
    if (g_vb_pos + bytes > GD_VB_BYTES) { g_vb_pos = 0; how = D3D11_MAP_WRITE_DISCARD; }
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ID3D11DeviceContext_Map(g_ctx, (ID3D11Resource *)g_vb, 0, how, 0, &m))) return;
    memcpy((u8 *)m.pData + g_vb_pos, g_gb, bytes);
    ID3D11DeviceContext_Unmap(g_ctx, (ID3D11Resource *)g_vb, 0);
    UINT first = g_vb_pos / sizeof(GdVert), stride = sizeof(GdVert), off = 0;
    g_vb_pos += bytes;

    /* constants */
    GdConst k = {{0}};
    k.m0[0] = Q->tex_on; k.m0[1] = Q->tfunc; k.m0[2] = Q->talpha; k.m0[3] = Q->tdouble;
    k.m1[0] = Q->fog_on; k.m1[1] = Q->atest_on; k.m1[2] = Q->afunc; k.m1[3] = Q->clear;
    k.m2[0] = Q->aref; k.m2[1] = Q->amask;
    /* the stencil's new value goes into alpha too, where the PSP keeps it (zero or replace on pass) */
    int st_alpha = !Q->clear && Q->stencil_on && (Q->szpass == 1 || Q->szpass == 2) && (Q->amaskw >> 24) != 255;
    if (st_alpha) { k.m2[2] = 1; k.m2[3] = Q->szpass == 2 ? Q->sref : 0; }
    for (int i = 0; i < 3; i++) { k.tenv[i] = Q->tenv[i] / 255.0f; k.fogc[i] = Q->fogc[i] / 255.0f; }
    k.ex[0] = (float)Q->uv_w;
    if (Q->tex_on && (Q->tex_vram || (Q->tex_rt && Q->depal == 2))) { k.fogc[3] = (float)Q->s; k.tenv[3] = 0.05f / (float)(Q->uv_w ? Q->uv_w : 1); }
    if (Q->tex_on && Q->tex_rt && Q->depal) { k.m3[0] = Q->depal; k.m3[1] = Q->dp_shift; k.m3[2] = Q->dp_mask; k.m3[3] = Q->dp_start | Q->tex_rt->fmt << 8; }
    k.uvxf[0] = Q->uvxf[0]; k.uvxf[1] = Q->uvxf[1]; k.uvxf[2] = Q->uvxf[2]; k.uvxf[3] = Q->uvxf[3];
    if (SUCCEEDED(ID3D11DeviceContext_Map(g_ctx, (ID3D11Resource *)g_cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        memcpy(m.pData, &k, sizeof k);
        ID3D11DeviceContext_Unmap(g_ctx, (ID3D11Resource *)g_cb, 0);
    }

    /* texture */
    ID3D11ShaderResourceView *srv = NULL;
    if (Q->tex_on) {
        if (Q->tex_rt && Q->tex_rt->gd) {
            GdTarget *src = Q->tex_rt->gd;
            if (src != g && !getenv("NATIVE_SNAP_ALL")) srv = src->color_srv;   /* another target: read it directly, no copy */
            else {                                 /* reading the target being drawn: from a copy */
                if (src->snap_stale) { ID3D11DeviceContext_CopyResource(g_ctx, (ID3D11Resource *)src->snap, (ID3D11Resource *)src->color); src->snap_stale = 0; }
                srv = src->snap_srv;
                g_gd_snaps++;
            }
        } else if (Q->gd_tex) srv = ((GdTex *)Q->gd_tex)->srv;
    }

    /* blending and masks */
    D3D11_BLEND_DESC bd;
    memset(&bd, 0, sizeof bd);
    D3D11_RENDER_TARGET_BLEND_DESC *rb = &bd.RenderTarget[0];
    float bf[4] = {0, 0, 0, 0};
    u8 wm = 0;
    if (Q->clear) {
        if (Q->clear_bits & 1) wm |= D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
        if (Q->clear_bits & 2) wm |= D3D11_COLOR_WRITE_ENABLE_ALPHA;
    } else {
        if (((Q->rgbmask >> 16) & 255) != 255) wm |= D3D11_COLOR_WRITE_ENABLE_RED;
        if (((Q->rgbmask >> 8) & 255) != 255) wm |= D3D11_COLOR_WRITE_ENABLE_GREEN;
        if ((Q->rgbmask & 255) != 255) wm |= D3D11_COLOR_WRITE_ENABLE_BLUE;
        /* Alpha is the PSP's stencil: it changes only through stencil operations. With the stencil
           test off nothing is written there (as on the PSP and in PPSSPP). Writing the draw's own
           alpha made blob shadows leave their soft alpha behind, which the game's glow pass then
           looked up in a colour table: coloured speckles under every character's feet. */
        if (k.m2[2]) wm |= D3D11_COLOR_WRITE_ENABLE_ALPHA;
    }
    rb->RenderTargetWriteMask = wm;
    rb->SrcBlendAlpha = D3D11_BLEND_ONE; rb->DestBlendAlpha = D3D11_BLEND_ZERO; rb->BlendOpAlpha = D3D11_BLEND_OP_ADD;
    if (Q->blend_on) {
        int use_const = 0;
        u32 cst;
        rb->BlendEnable = TRUE;
        rb->SrcBlend = gd_factor(Q->bsrc, 1, Q->fixa, Q->fixb, 0, &use_const);
        cst = Q->fixa;
        int had = use_const;
        rb->DestBlend = gd_factor(Q->bdst, 0, Q->fixb, Q->fixa, Q->bsrc == 10, &use_const);
        if (!had && use_const) cst = Q->fixb;
        static const D3D11_BLEND_OP ops[8] = {D3D11_BLEND_OP_ADD, D3D11_BLEND_OP_SUBTRACT, D3D11_BLEND_OP_REV_SUBTRACT,
                                              D3D11_BLEND_OP_MIN, D3D11_BLEND_OP_MAX, D3D11_BLEND_OP_MAX, D3D11_BLEND_OP_ADD, D3D11_BLEND_OP_ADD};
        rb->BlendOp = ops[Q->beq & 7];
        bf[0] = (cst & 255) / 255.0f; bf[1] = ((cst >> 8) & 255) / 255.0f; bf[2] = ((cst >> 16) & 255) / 255.0f; bf[3] = 1;
    } else {
        rb->SrcBlend = D3D11_BLEND_ONE; rb->DestBlend = D3D11_BLEND_ZERO; rb->BlendOp = D3D11_BLEND_OP_ADD;
    }

    ID3D11PixelShader *special = gd_pixel_shader(&k);
    if (special != g_ps && !k.m2[2]) {           /* it has one output: its own alpha is what the blending uses */
        rb->SrcBlend = gd_one_output(rb->SrcBlend); rb->DestBlend = gd_one_output(rb->DestBlend);
    }

    /* depth and stencil */
    D3D11_DEPTH_STENCIL_DESC dd;
    memset(&dd, 0, sizeof dd);
    UINT sref = 0;
    dd.FrontFace.StencilFunc = dd.BackFace.StencilFunc = D3D11_COMPARISON_ALWAYS;
    dd.FrontFace.StencilFailOp = dd.FrontFace.StencilDepthFailOp = dd.FrontFace.StencilPassOp = D3D11_STENCIL_OP_KEEP;
    dd.BackFace = dd.FrontFace;
    if (Q->clear) {
        dd.DepthEnable = (Q->clear_bits & 4) != 0;
        dd.DepthFunc = D3D11_COMPARISON_ALWAYS;
        dd.DepthWriteMask = (Q->clear_bits & 4) ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
        if (Q->clear_bits & 2) {              /* the stencil is cleared to the colour's alpha */
            dd.StencilEnable = TRUE; dd.StencilReadMask = dd.StencilWriteMask = 0xFF;
            dd.FrontFace.StencilPassOp = D3D11_STENCIL_OP_REPLACE;
            dd.BackFace = dd.FrontFace;
            float a = g_gb[0].a;              /* g_gb still holds this batch's vertices */
            sref = (UINT)(a < 0 ? 0 : a > 255 ? 255 : a);
        }
    } else {
        dd.DepthEnable = Q->ztest_on;
        dd.DepthFunc = k_cmp[Q->zfunc & 7];
        dd.DepthWriteMask = Q->ztest_on && Q->zwrite ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
        if (Q->stencil_on) {
            dd.StencilEnable = TRUE;
            dd.StencilReadMask = (UINT8)Q->smask; dd.StencilWriteMask = 0xFF;
            dd.FrontFace.StencilFunc = k_cmp[Q->sfunc & 7];
            dd.FrontFace.StencilFailOp = k_sop[Q->sfail & 7];
            dd.FrontFace.StencilDepthFailOp = k_sop[Q->szfail & 7];
            dd.FrontFace.StencilPassOp = k_sop[Q->szpass & 7];
            dd.BackFace = dd.FrontFace;
            sref = (UINT)Q->sref;
        }
    }
    D3D11_VIEWPORT vp = {0, 0, (float)g->W, (float)g->H, 0, 1};
    D3D11_RECT sc = {Q->sx0, Q->sy0, Q->sx1 + 1, Q->sy1 + 1};
    { ID3D11ShaderResourceView *none[2] = {NULL, NULL}; ID3D11DeviceContext_PSSetShaderResources(g_ctx, 0, 2, none); }
    ID3D11DeviceContext_OMSetRenderTargets(g_ctx, 1, &g->rtv, g->dsv);
    ID3D11DeviceContext_RSSetViewports(g_ctx, 1, &vp);
    ID3D11DeviceContext_RSSetScissorRects(g_ctx, 1, &sc);
    ID3D11DeviceContext_RSSetState(g_ctx, g_rs);
    ID3D11DeviceContext_OMSetBlendState(g_ctx, gd_blend(&bd), bf, 0xFFFFFFFF);
    ID3D11DeviceContext_OMSetDepthStencilState(g_ctx, gd_depth(&dd), sref);
    ID3D11DeviceContext_IASetInputLayout(g_ctx, g_il);
    ID3D11DeviceContext_IASetPrimitiveTopology(g_ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_IASetVertexBuffers(g_ctx, 0, 1, &g_vb, &stride, &off);
    ID3D11DeviceContext_VSSetShader(g_ctx, g_vs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(g_ctx, special, NULL, 0);
    ID3D11DeviceContext_PSSetConstantBuffers(g_ctx, 0, 1, &g_cb);
    ID3D11ShaderResourceView *srvs[2] = {srv, k.m3[0] && Q->gd_pal ? ((GdTex *)Q->gd_pal)->srv : NULL};
    ID3D11DeviceContext_PSSetShaderResources(g_ctx, 0, 2, srvs);
    int si = (Q->tex_linear ? 1 : 0) | (Q->clamp_u ? 2 : 0) | (Q->clamp_v ? 4 : 0);
    if (Q->tex_rt) si |= 6;
    if (k.m3[0]) si &= ~1;                    /* indices can't be blended: read single pixels */
    ID3D11DeviceContext_PSSetSamplers(g_ctx, 0, 1, &g_samp[si]);
    {   /* NATIVE_GPU_STATS=2: pixels shaded per picture buffer and kind of draw (slow; for finding overdraw) */
        static int detail = -1; if (detail < 0) detail = getenv("NATIVE_GPU_STATS") && atoi(getenv("NATIVE_GPU_STATS")) >= 2;
        ID3D11Query *q = NULL;
        if (detail) { D3D11_QUERY_DESC qd = {D3D11_QUERY_PIPELINE_STATISTICS, 0}; ID3D11Device_CreateQuery(g_dev, &qd, &q); if (q) ID3D11DeviceContext_Begin(g_ctx, (ID3D11Asynchronous *)q); }
        ID3D11DeviceContext_Draw(g_ctx, (UINT)n, first);
        if (q) {
            ID3D11DeviceContext_End(g_ctx, (ID3D11Asynchronous *)q);
            D3D11_QUERY_DATA_PIPELINE_STATISTICS st;
            while (ID3D11DeviceContext_GetData(g_ctx, (ID3D11Asynchronous *)q, &st, sizeof st, 0) == S_FALSE) SwitchToThread();
            ID3D11Query_Release(q);
            gd_detail_add(Q, st.PSInvocations, (u64)n / 3);
        }
    }
    g_gd_batches++;
    g->snap_stale = 1;
    t->gpu_dirty = 1;
    g_gd_draws++;
}

/* ------------------------------------------------------------------ speed log: what Direct3D really did */

static struct { u32 key; u64 px, tris, batches; } g_det[48];
static void gd_detail_add(const Raster *Q, u64 px, u64 tris)
{
    u32 key = (Q->t->addr & 0x3FFFFF) << 8 | (Q->clear ? 0x80 : 0) | (Q->tex_rt ? 0x40 : 0) | (Q->blend_on ? 0x20 : 0) | (Q->tex_on ? 0x10 : 0) | (g_gb_through ? 1 : 0);
    for (int i = 0; i < 48; i++)
        if (g_det[i].key == key || !g_det[i].batches) { g_det[i].key = key; g_det[i].px += px; g_det[i].tris += tris; g_det[i].batches++; return; }
}
static void gd_detail_report(int frames)
{
    for (int i = 0; i < 48 && g_det[i].batches; i++) {
        u32 k = g_det[i].key;
        rt_log("   shaded %6.2f Mpx/picture  target 04%06X %s%s%s%s%s  (%llu batches, %llu triangles)", g_det[i].px / (double)frames / 1e6,
               k >> 8, k & 1 ? "2D" : "3D", k & 0x80 ? " clear" : "", k & 0x40 ? " reads-target" : "", k & 0x20 ? " blend" : "", k & 0x10 ? " textured" : "",
               (unsigned long long)g_det[i].batches, (unsigned long long)g_det[i].tris);
    }
    memset(g_det, 0, sizeof g_det);
}

static ID3D11Query *g_pq;
static int g_pq_frames;
u64 g_pq_ps, g_pq_prims, g_pq_frames_done;      /* pixels shaded and triangles drawn, last measured stretch */
static void gd_stats_tick(void)
{
    if (!getenv("NATIVE_GPU_STATS")) return;
    if (!g_pq) {
        D3D11_QUERY_DESC qd = {D3D11_QUERY_PIPELINE_STATISTICS, 0};
        if (FAILED(ID3D11Device_CreateQuery(g_dev, &qd, &g_pq))) return;
        ID3D11DeviceContext_Begin(g_ctx, (ID3D11Asynchronous *)g_pq);
        g_pq_frames = 0;
        return;
    }
    if (++g_pq_frames < 30) return;
    ID3D11DeviceContext_End(g_ctx, (ID3D11Asynchronous *)g_pq);
    D3D11_QUERY_DATA_PIPELINE_STATISTICS st;
    while (ID3D11DeviceContext_GetData(g_ctx, (ID3D11Asynchronous *)g_pq, &st, sizeof st, 0) == S_FALSE) SwitchToThread();
    rt_log("Direct3D, per picture: %.2f M pixels shaded, %.0f triangles drawn (%.0f after clipping)",
           st.PSInvocations / 30.0 / 1e6, st.CInvocations / 30.0, st.CPrimitives / 30.0);
    gd_detail_report(30);
    ID3D11DeviceContext_Begin(g_ctx, (ID3D11Asynchronous *)g_pq);
    g_pq_frames = 0;
}

/* ------------------------------------------------------------------ the window */

static int gd_present(Target *t, HWND hwnd, int widescreen)
{
    GdTarget *g = t->gd;
    if (!g || !hwnd) return 0;
    RECT rc;
    GetClientRect(hwnd, &rc);
    int cw = rc.right > 0 ? rc.right : 1, ch = rc.bottom > 0 ? rc.bottom : 1;
    if (!g_swap) {
        IDXGIDevice *dd = NULL; IDXGIAdapter *ad = NULL; IDXGIFactory *fa = NULL;
        ID3D11Device_QueryInterface(g_dev, &IID_IDXGIDevice, (void **)&dd);
        if (dd) IDXGIDevice_GetAdapter(dd, &ad);
        if (ad) IDXGIAdapter_GetParent(ad, &IID_IDXGIFactory, (void **)&fa);
        DXGI_SWAP_CHAIN_DESC sd = {0};
        sd.BufferDesc.Width = (UINT)cw; sd.BufferDesc.Height = (UINT)ch;
        sd.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 2;
        sd.OutputWindow = hwnd;
        sd.Windowed = TRUE;
        /* Flip model: the compositor takes the picture as it is, no extra copy through the
           desktop (the old blit model cost more than drawing the whole frame in Direct3D). */
        sd.SwapEffect = getenv("NATIVE_BLIT_PRESENT") ? DXGI_SWAP_EFFECT_DISCARD : DXGI_SWAP_EFFECT_FLIP_DISCARD;
        if (sd.SwapEffect == DXGI_SWAP_EFFECT_DISCARD) sd.BufferCount = 1;
        if (fa) {
            IDXGIFactory_CreateSwapChain(fa, (IUnknown *)g_dev, &sd, &g_swap);
            if (!g_swap && sd.SwapEffect != DXGI_SWAP_EFFECT_DISCARD) {   /* older Windows: blit model */
                sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD; sd.BufferCount = 1;
                IDXGIFactory_CreateSwapChain(fa, (IUnknown *)g_dev, &sd, &g_swap);
            }
            if (g_swap) rt_log("GE: window shown with the %s model", sd.SwapEffect == DXGI_SWAP_EFFECT_DISCARD ? "blit" : "flip");
            IDXGIFactory_MakeWindowAssociation(fa, hwnd, DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);
        }
        GD_RELEASE(fa); GD_RELEASE(ad); GD_RELEASE(dd);
        if (!g_swap) { rt_log("GE: no Direct3D swap chain; showing frames the older way"); return 0; }
        g_swap_w = cw; g_swap_h = ch;
    }
    if (cw != g_swap_w || ch != g_swap_h) {
        GD_RELEASE(g_back_rtv);
        ID3D11DeviceContext_OMSetRenderTargets(g_ctx, 0, NULL, NULL);
        IDXGISwapChain_ResizeBuffers(g_swap, 0, (UINT)cw, (UINT)ch, DXGI_FORMAT_UNKNOWN, 0);
        g_swap_w = cw; g_swap_h = ch;
    }
    if (!g_back_rtv) {
        ID3D11Texture2D *bb = NULL;
        IDXGISwapChain_GetBuffer(g_swap, 0, &IID_ID3D11Texture2D, (void **)&bb);
        if (!bb) return 0;
        ID3D11Device_CreateRenderTargetView(g_dev, (ID3D11Resource *)bb, NULL, &g_back_rtv);
        GD_RELEASE(bb);
    }
    /* keep the PSP's shape (or 16:9), black bars around */
    int dw = cw, dh = ch;
    double aspect = widescreen ? 16.0 / 9.0 : 480.0 / 272.0;
    if ((double)cw / ch > aspect) dw = (int)(ch * aspect); else dh = (int)(cw / aspect);
    int s = t->s;
    float vis_w = (float)((t->w >= 480 ? 480 : t->w) * s), vis_h = (float)((t->h >= 272 ? 272 : t->h) * s);
    float cbuf[8] = {-(float)dw / cw, (float)dh / ch, 2.0f * dw / cw, 2.0f * dh / ch, vis_w / g->W, vis_h / g->H, 0, 0};
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(ID3D11DeviceContext_Map(g_ctx, (ID3D11Resource *)g_cb_blit, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        memcpy(m.pData, cbuf, sizeof cbuf);
        ID3D11DeviceContext_Unmap(g_ctx, (ID3D11Resource *)g_cb_blit, 0);
    }
    float black[4] = {0, 0, 0, 1};
    ID3D11DeviceContext_ClearRenderTargetView(g_ctx, g_back_rtv, black);
    D3D11_VIEWPORT vp = {0, 0, (float)cw, (float)ch, 0, 1};
    D3D11_RECT sc = {0, 0, cw, ch};
    ID3D11DeviceContext_OMSetRenderTargets(g_ctx, 1, &g_back_rtv, NULL);
    ID3D11DeviceContext_RSSetViewports(g_ctx, 1, &vp);
    ID3D11DeviceContext_RSSetScissorRects(g_ctx, 1, &sc);
    ID3D11DeviceContext_RSSetState(g_ctx, g_rs);
    ID3D11DeviceContext_OMSetBlendState(g_ctx, NULL, NULL, 0xFFFFFFFF);
    ID3D11DeviceContext_OMSetDepthStencilState(g_ctx, NULL, 0);
    ID3D11DeviceContext_IASetPrimitiveTopology(g_ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    ID3D11DeviceContext_IASetInputLayout(g_ctx, NULL);
    ID3D11DeviceContext_VSSetShader(g_ctx, g_vs_blit, NULL, 0);
    ID3D11DeviceContext_PSSetShader(g_ctx, g_ps_blit, NULL, 0);
    ID3D11DeviceContext_VSSetConstantBuffers(g_ctx, 0, 1, &g_cb_blit);
    ID3D11DeviceContext_PSSetShaderResources(g_ctx, 0, 1, &g->color_srv);
    ID3D11DeviceContext_PSSetSamplers(g_ctx, 0, 1, &g_samp[1 | 6]);
    ID3D11DeviceContext_Draw(g_ctx, 4, 0);
    ID3D11ShaderResourceView *none = NULL;
    ID3D11DeviceContext_PSSetShaderResources(g_ctx, 0, 1, &none);
    ID3D11DeviceContext_Flush(g_ctx);
    { u64 t0 = gd_now_us(); IDXGISwapChain_Present(g_swap, 0, 0); g_gd_present_us += gd_now_us() - t0; g_gd_presents++; }
    /* flip model: the back buffer's view must be bound again each frame (kept, D3D11 rotates it) */
    gd_stats_tick();
    return 1;
}
