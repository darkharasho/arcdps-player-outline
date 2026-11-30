// THROWAWAY SPIKE CODE — see src/spike/replay_tint.hpp.
#include <windows.h>
#include <d3d11.h>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "replay_tint.hpp"
#include "MinHook.h"

namespace spike {
namespace {

// ID3D11DeviceContext vtable slots (see d3d11.h): 12 DrawIndexed,
// 20 DrawIndexedInstanced.
constexpr int kDrawIndexedSlot          = 12;
constexpr int kDrawIndexedInstancedSlot = 20;
constexpr int kMapSlot = 14, kUnmapSlot = 15, kUpdateSubresourceSlot = 48;

// Draws smaller than this are UI quads, particles and full-screen passes.
constexpr UINT kMinIndices = 90;
// A PS constant-buffer slot GW2 is unlikely to use; saved and restored anyway.
constexpr UINT kCbSlot = 13;

// Cylinder standing on the avatar's feet, in metres.
constexpr float kBelow  = 0.25f;

using DrawIndexed_t = void (STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, INT);
using DrawIndexedInstanced_t =
    void (STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT, INT, UINT);
using D3DCompile_t = HRESULT (WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const void*, void*,
                                       LPCSTR, LPCSTR, UINT, UINT,
                                       ID3D10Blob**, ID3D10Blob**);

using Map_t = HRESULT (STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT,
                                           D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE*);
using Unmap_t = void (STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT);
using UpdateSubresource_t = void (STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*,
                                                      UINT, const D3D11_BOX*, const void*,
                                                      UINT, UINT);

const GUID kIID_ID3D11Device =
    {0xdb6f6ddb, 0xac77, 0x4e88, {0x82, 0x53, 0x81, 0x9d, 0xf9, 0xbb, 0xf1, 0x40}};

const char kPixelShader[] =
    "cbuffer P : register(b13) {\n"
    "  float4 cam_pos;\n"
    "  float4 cam_right;\n"    // xyz pre-scaled by tan(fov_x / 2)
    "  float4 cam_up;\n"       // xyz pre-scaled by tan(fov_y / 2)
    "  float4 cam_front;\n"
    "  float4 avatar;\n"       // xyz feet, w radius
    "  float4 vp;\n"           // viewport x, y, width, height
    "  float4 misc;\n"         // x metres above feet, y metres below feet
    "  float4 color;\n"
    "  float4 fill_color;\n"
    "};\n"
    "float inside(float3 world) {\n"
    "  float3 d = world - avatar.xyz;\n"
    "  float r2 = d.x * d.x + d.z * d.z;\n"
    "  if (r2 < avatar.w * avatar.w && d.y > -misc.y && d.y < misc.x) return 1.0;\n"
    "  return 0.0;\n"
    "}\n"
    "float in_cyl(float4 p) {\n"
    "  float nx = (p.x - vp.x) / vp.z * 2.0 - 1.0;\n"
    "  float ny = 1.0 - (p.y - vp.y) / vp.w * 2.0;\n"
    "  float3 dir = cam_front.xyz + cam_right.xyz * nx + cam_up.xyz * ny;\n"
    // Probe 3a result: SV_Position.w is view depth in inches.
    "  return inside(cam_pos.xyz + dir * (p.w / 39.3701));\n"
    "}\n"
    "float4 main(float4 p : SV_Position) : SV_Target {\n"
    "  if (in_cyl(p) < 0.5) discard;\n"
    "  return color;\n"
    "}\n"
    // Probe 3b result: with no depth buffer bound, occlusion queries counted
    // pixels the shader had discarded. The counting variant therefore never
    // discards: it writes depth 0 inside the cylinder and 1 outside, and a
    // private depth buffer cleared to 1 with a LESS test does the rejecting.
    "struct CountOut { float4 c : SV_Target; float d : SV_Depth; };\n"
    "CountOut main_count(float4 p : SV_Position) {\n"
    "  CountOut o;\n"
    "  o.c = color;\n"
    "  o.d = 1.0;\n"
    "  if (in_cyl(p) > 0.5) o.d = 0.0;\n"
    "  return o;\n"
    "}\n"
    // Probe 3e: outline pass. The mask holds 1 where a learned piece was
    // redrawn. For this entry point vp.xy = mask pixels per backbuffer pixel,
    // misc.z = thickness in pixels, misc.w = fill opacity.
    // misc.x = 1 when the held mask (the last frame with all its pieces) is
    // merged in, so a frame missing pieces does not blink the fill.
    "Texture2D mask_tex : register(t0);\n"
    "Texture2D hold_tex : register(t1);\n"
    "float mask_at(int2 c) {\n"
    "  return max(mask_tex.Load(int3(c, 0)).r, hold_tex.Load(int3(c, 0)).r * misc.x);\n"
    "}\n"
    "float4 vs_full(uint id : SV_VertexID) : SV_Position {\n"
    "  float2 uv = float2((id << 1) & 2, id & 2);\n"
    "  return float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);\n"
    "}\n"
    "float4 main_edge(float4 p : SV_Position) : SV_Target {\n"
    "  int2 c = int2(p.xy * vp.xy);\n"
    "  float m = mask_at(c);\n"
    "  if (m > 0.5) {\n"
    "    if (misc.w <= 0.0) discard;\n"
    "    return float4(fill_color.rgb, misc.w);\n"
    "  }\n"
    "  float mx = 0.0;\n"
    "  for (int i = 0; i < 16; i++) {\n"
    "    float a = i * 0.3926991;\n"
    "    float2 d = float2(cos(a), sin(a)) * misc.z;\n"
    "    mx = max(mx, mask_at(c + int2(round(d))));\n"
    "    mx = max(mx, mask_at(c + int2(round(d * 0.5))));\n"
    "  }\n"
    "  if (mx < 0.5) discard;\n"
    "  return float4(color.rgb, 1.0);\n"
    "}\n";

struct Params {
    float cam_pos[4];
    float cam_right[4];
    float cam_up[4];
    float cam_front[4];
    float avatar[4];
    float vp[4];
    float misc[4];
    float color[4];
    float fill_color[4];   // inside of the outline (edge pass only)
};

ID3D11Device*        g_dev  = nullptr;
ID3D11DeviceContext* g_ctx  = nullptr;   // immediate context only
void**               g_vtbl = nullptr;
DrawIndexed_t          g_orig     = nullptr;
DrawIndexedInstanced_t g_orig_dii = nullptr;

ID3D11PixelShader* g_ps    = nullptr;
ID3D11Buffer*      g_cb    = nullptr;
ID3D11BlendState*  g_blend = nullptr;
// Counting path, used only during a logged frame.
ID3D11PixelShader*       g_ps_count   = nullptr;
ID3D11BlendState*        g_blend_none = nullptr;   // colour writes off
ID3D11DepthStencilState* g_ds_less    = nullptr;   // passes only inside the cylinder
ID3D11DepthStencilState* g_ds_always  = nullptr;   // passes every rasterised pixel
ID3D11Texture2D*         g_count_tex  = nullptr;
ID3D11DepthStencilView*  g_count_dsv  = nullptr;
UINT g_count_w = 0, g_count_h = 0, g_count_samples = 0;
bool g_count_cleared = false;                      // this logged frame
char g_dump_text[320] = "learning...";

// Probe 3e: outline.
IDXGISwapChain*           g_sc       = nullptr;   // arcdps's, not owned
ID3D11VertexShader*       g_vs_full  = nullptr;
ID3D11PixelShader*        g_ps_edge  = nullptr;
ID3D11RasterizerState*    g_rs_plain = nullptr;
ID3D11Texture2D*          g_mask_tex = nullptr;
ID3D11RenderTargetView*   g_mask_rtv = nullptr;
ID3D11ShaderResourceView* g_mask_srv = nullptr;
UINT  g_mask_w = 0, g_mask_h = 0;
float g_mask_vp_w = 0.0f, g_mask_vp_h = 0.0f;     // viewport the mask was drawn with
bool  g_outline   = true;
float g_thickness = 3.0f;
float g_margin    = 1.2f;   // metres the mask cylinder is wider than the learning one
float g_learn_pct = 85.0f;  // share of a draw that must be inside to be learned
float g_fill      = 0.15f;
float g_rgb[3]    = {0.2f, 1.0f, 0.9f};
float g_fill_rgb[3] = {0.2f, 1.0f, 0.9f};
int   g_masked = 0;                               // mask draws this frame
// The mask as it was on the last frame that had all its pieces. A frame that
// comes up short (a piece rejected, or nothing drawn at all) merges it in for
// a few frames: one such frame blinked the whole fill, very visible at high
// fill opacity.
ID3D11Texture2D*          g_hold_tex = nullptr;
ID3D11ShaderResourceView* g_hold_srv = nullptr;
int g_mask_n = 0;           // mask draws since the last composite
int g_hold_n = 0;           // mask draws the held copy had
int g_hold_age = 0;         // frames the held copy has stood in
constexpr int kHoldFrames = 2;
int g_held_frames = 0, g_empty_frames = 0, g_skipped_frames = 0;   // for the 3r log line

// Learned set: draws that sat (almost) wholly inside the cylinder when last
// sampled. A key is shaders + index buffer + index range.
struct Mine { uint64_t key; int ttl; UINT count; uint64_t mk; };
constexpr int kMaxMine = 256;
constexpr int kMineTtl = 8;                       // samples a key survives unseen
Mine g_mine[kMaxMine];
int  g_n_mine = 0;

// Sample frames: every kSampleEvery frames each candidate draw is counted.
struct Sample { ID3D11Query* q_in; ID3D11Query* q_all; uint64_t key; UINT count; uint64_t mk; };
constexpr int kMaxSample   = 2048;
constexpr int kSampleEvery = 20;
Sample g_samp[kMaxSample];                        // queries are pooled, made lazily
int  g_n_samp = 0;
int  g_samp_age = -1;                             // frames since the sample; -1 = none
bool g_sampling = false;
int  g_frame_no = 0;
int  g_last_sampled = 0, g_last_qualified = 0;
bool g_ready = false;      // shader, buffer and blend state all exist

char  g_log_path[MAX_PATH] = {0};
char  g_summary[256] = "probe 3: not installed";

// Frame parameters handed over by the imgui callback.
core::Vec3 g_avatar{}, g_cam_pos{}, g_right{}, g_up{}, g_front{};
float g_tan_y = 0.0f;
float g_bb_w = 0.0f, g_bb_h = 0.0f;
ULONGLONG g_frame_ms = 0;          // when set_frame last ran

float g_radius = 0.6f;
constexpr float kDropGrow = 1.0f;   // extra cylinder radius for the "walked off" check
float g_above  = 2.7f;
int   g_skipped_blend = 0;
bool g_in_hook = false;

// Per-frame counters, published to the summary line at the next set_frame.
int g_draws = 0, g_replayed = 0;

int g_log_limit = 0, g_log_lines = 0;   // 0 = no limit (dev build)

void log_line(const char* fmt, ...) {
    if (!g_log_path[0]) return;
    if (g_log_limit > 0 && ++g_log_lines > g_log_limit) return;
    FILE* f = std::fopen(g_log_path, "a");
    if (!f) return;
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(f, fmt, ap);
    va_end(ap);
    std::fputc('\n', f);
    std::fclose(f);
}

void put3(float* dst, const core::Vec3& v, float w) {
    dst[0] = v.x; dst[1] = v.y; dst[2] = v.z; dst[3] = w;
}

void upload_params(ID3D11DeviceContext* ctx, const D3D11_VIEWPORT& vp, const float* rgb,
                   float grow = 0.0f) {
    Params p;
    const float tan_x = g_tan_y * (vp.Width / vp.Height);
    put3(p.cam_pos, g_cam_pos, 0.0f);
    put3(p.cam_right, g_right * tan_x, 0.0f);
    put3(p.cam_up, g_up * g_tan_y, 0.0f);
    put3(p.cam_front, g_front, 0.0f);
    put3(p.avatar, g_avatar, g_radius + grow);
    p.vp[0] = vp.TopLeftX; p.vp[1] = vp.TopLeftY; p.vp[2] = vp.Width; p.vp[3] = vp.Height;
    p.misc[0] = g_above + grow; p.misc[1] = kBelow + grow * 0.5f; p.misc[2] = 0.0f; p.misc[3] = 0.0f;
    p.color[0] = rgb[0]; p.color[1] = rgb[1]; p.color[2] = rgb[2]; p.color[3] = 1.0f;
    ctx->UpdateSubresource(g_cb, 0, nullptr, &p, 0, 0);
}

// Makes sure g_count_dsv matches the colour target's size and sample count.
bool ensure_count_depth(ID3D11RenderTargetView* rtv) {
    ID3D11Resource* res = nullptr;
    rtv->GetResource(&res);
    if (!res) return false;
    ID3D11Texture2D* tex = nullptr;
    HRESULT hr = res->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&tex);
    res->Release();
    if (FAILED(hr) || !tex) return false;
    D3D11_TEXTURE2D_DESC td{};
    tex->GetDesc(&td);
    tex->Release();
    if (g_count_dsv && td.Width == g_count_w && td.Height == g_count_h &&
        td.SampleDesc.Count == g_count_samples)
        return true;

    if (g_count_dsv) { g_count_dsv->Release(); g_count_dsv = nullptr; }
    if (g_count_tex) { g_count_tex->Release(); g_count_tex = nullptr; }
    D3D11_TEXTURE2D_DESC dd{};
    dd.Width = td.Width; dd.Height = td.Height;
    dd.MipLevels = 1; dd.ArraySize = 1;
    dd.Format = DXGI_FORMAT_D32_FLOAT;
    dd.SampleDesc = td.SampleDesc;
    dd.Usage = D3D11_USAGE_DEFAULT;
    dd.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    if (FAILED(g_dev->CreateTexture2D(&dd, nullptr, &g_count_tex))) {
        log_line("# count depth texture %ux%u x%u failed", td.Width, td.Height, td.SampleDesc.Count);
        return false;
    }
    if (FAILED(g_dev->CreateDepthStencilView(g_count_tex, nullptr, &g_count_dsv))) {
        log_line("# count depth view failed");
        g_count_tex->Release(); g_count_tex = nullptr;
        return false;
    }
    g_count_w = td.Width; g_count_h = td.Height; g_count_samples = td.SampleDesc.Count;
    g_count_cleared = false;
    return true;
}

bool ensure_mask(ID3D11RenderTargetView* rtv) {
    ID3D11Resource* res = nullptr;
    rtv->GetResource(&res);
    if (!res) return false;
    ID3D11Texture2D* tex = nullptr;
    HRESULT hr = res->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&tex);
    res->Release();
    if (FAILED(hr) || !tex) return false;
    D3D11_TEXTURE2D_DESC td{};
    tex->GetDesc(&td);
    tex->Release();
    if (g_mask_rtv && td.Width == g_mask_w && td.Height == g_mask_h) return true;

    if (g_mask_srv) { g_mask_srv->Release(); g_mask_srv = nullptr; }
    if (g_mask_rtv) { g_mask_rtv->Release(); g_mask_rtv = nullptr; }
    if (g_mask_tex) { g_mask_tex->Release(); g_mask_tex = nullptr; }
    if (g_hold_srv) { g_hold_srv->Release(); g_hold_srv = nullptr; }
    if (g_hold_tex) { g_hold_tex->Release(); g_hold_tex = nullptr; }
    g_hold_n = 0; g_hold_age = 0; g_mask_n = 0;
    D3D11_TEXTURE2D_DESC md{};
    md.Width = td.Width; md.Height = td.Height;
    md.MipLevels = 1; md.ArraySize = 1;
    md.Format = DXGI_FORMAT_R8_UNORM;
    md.SampleDesc.Count = 1;
    md.Usage = D3D11_USAGE_DEFAULT;
    md.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(g_dev->CreateTexture2D(&md, nullptr, &g_mask_tex)) ||
        FAILED(g_dev->CreateRenderTargetView(g_mask_tex, nullptr, &g_mask_rtv)) ||
        FAILED(g_dev->CreateShaderResourceView(g_mask_tex, nullptr, &g_mask_srv)) ||
        FAILED(g_dev->CreateTexture2D(&md, nullptr, &g_hold_tex)) ||
        FAILED(g_dev->CreateShaderResourceView(g_hold_tex, nullptr, &g_hold_srv))) {
        log_line("# mask target %ux%u failed", td.Width, td.Height);
        if (g_hold_srv) { g_hold_srv->Release(); g_hold_srv = nullptr; }
        if (g_hold_tex) { g_hold_tex->Release(); g_hold_tex = nullptr; }
        if (g_mask_srv) { g_mask_srv->Release(); g_mask_srv = nullptr; }
        if (g_mask_rtv) { g_mask_rtv->Release(); g_mask_rtv = nullptr; }
        if (g_mask_tex) { g_mask_tex->Release(); g_mask_tex = nullptr; }
        return false;
    }
    g_mask_w = td.Width; g_mask_h = td.Height;
    const FLOAT zero[4] = {0, 0, 0, 0};
    g_ctx->ClearRenderTargetView(g_mask_rtv, zero);
    log_line("# mask target %ux%u created (scene target has %u samples)",
             td.Width, td.Height, td.SampleDesc.Count);
    return true;
}

// Probe 3g: what does one character's set of draws have in common that another
// character's does not? Logs everything bound to the vertex stage for a draw.
bool g_detail_armed = false, g_detail = false;
int  g_detail_no = 0, g_detail_rows = 0;

void log_detail(ID3D11DeviceContext* ctx, UINT count, UINT start, INT base, uint64_t key) {
    FILE* f = g_log_path[0] ? std::fopen(g_log_path, "a") : nullptr;
    if (!f) return;
    ID3D11DepthStencilState* dss = nullptr; UINT ref = 0;
    ctx->OMGetDepthStencilState(&dss, &ref);
    D3D11_DEPTH_STENCIL_DESC dd{};
    if (dss) { dss->GetDesc(&dd); dss->Release(); }
    ID3D11InputLayout* il = nullptr; ctx->IAGetInputLayout(&il); if (il) il->Release();
    std::fprintf(f, "DRAW #%d seq=%d key=%016llx idx=%u start=%u base=%d stencil=%d ref=%u il=%p\n",
                 g_detail_no, g_detail_rows, (unsigned long long)key, count, start, base,
                 dd.StencilEnable ? 1 : 0, ref, (void*)il);
    ID3D11Buffer* vbs[4] = {}; UINT strides[4] = {}, offs[4] = {};
    ctx->IAGetVertexBuffers(0, 4, vbs, strides, offs);
    for (int i = 0; i < 4; ++i) if (vbs[i]) {
        std::fprintf(f, "  vb%d=%p stride=%u off=%u\n", i, (void*)vbs[i], strides[i], offs[i]);
        vbs[i]->Release();
    }
    ID3D11ShaderResourceView* srvs[4] = {};
    ctx->VSGetShaderResources(0, 4, srvs);
    for (int i = 0; i < 4; ++i) if (srvs[i]) {
        std::fprintf(f, "  vs_srv%d=%p\n", i, (void*)srvs[i]);
        srvs[i]->Release();
    }
    for (int stage = 0; stage < 2; ++stage) {
        ID3D11Buffer* cbs[8] = {};
        if (stage == 0) ctx->VSGetConstantBuffers(0, 8, cbs);
        else            ctx->PSGetConstantBuffers(0, 8, cbs);
        for (int i = 0; i < 8; ++i) {
            if (!cbs[i]) continue;
            D3D11_BUFFER_DESC bd{};
            cbs[i]->GetDesc(&bd);
            std::fprintf(f, "  %s_cb%d=%p size=%u", stage ? "ps" : "vs", i, (void*)cbs[i], bd.ByteWidth);
            D3D11_BUFFER_DESC sd{};
            sd.ByteWidth = bd.ByteWidth;
            sd.Usage = D3D11_USAGE_STAGING;
            sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            ID3D11Buffer* st = nullptr;
            if (bd.ByteWidth <= 65536 && SUCCEEDED(g_dev->CreateBuffer(&sd, nullptr, &st)) && st) {
                ctx->CopyResource(st, cbs[i]);
                D3D11_MAPPED_SUBRESOURCE m{};
                if (SUCCEEDED(ctx->Map(st, 0, D3D11_MAP_READ, 0, &m)) && m.pData) {
                    const auto* b = static_cast<const unsigned char*>(m.pData);
                    uint64_t h = 1469598103934665603ULL;
                    for (UINT k = 0; k < bd.ByteWidth; ++k) { h ^= b[k]; h *= 1099511628211ULL; }
                    std::fprintf(f, " hash=%016llx blocks=", (unsigned long long)h);
                    // One short hash per 64 bytes (a 4x4 matrix), so matrices
                    // shared between otherwise different buffers show up.
                    for (UINT o = 0; o + 64 <= bd.ByteWidth && o < 64 * 12; o += 64) {
                        uint32_t bh = 2166136261u;
                        for (UINT k = 0; k < 64; ++k) { bh ^= b[o + k]; bh *= 16777619u; }
                        std::fprintf(f, "%08x ", bh);
                    }
                    if (stage == 0) {
                        std::fprintf(f, "\n     floats:");
                        const UINT nf = bd.ByteWidth / 4 < 64 ? bd.ByteWidth / 4 : 64;
                        for (UINT k = 0; k < nf; ++k) {
                            float v; std::memcpy(&v, b + k * 4, 4);
                            std::fprintf(f, " %.4g", v);
                        }
                    }
                    ctx->Unmap(st, 0);
                }
                st->Release();
            }
            std::fputc('\n', f);
            cbs[i]->Release();
        }
    }
    std::fclose(f);
    ++g_detail_rows;
}

// Probe 3g result: every character piece's vertex constant buffer 0 holds
// row-major world transforms whose translation is the model's position in
// inches, axes (x, z, -y) relative to MumbleLink. Reading buffers back from
// the GPU per draw is far too slow, so the first floats of each constant
// buffer are copied as the game writes them.
Map_t               g_orig_map    = nullptr;
Unmap_t             g_orig_unmap  = nullptr;
UpdateSubresource_t g_orig_update = nullptr;
// Native D3D11 does not keep one fixed vtable on the immediate context, so the
// hooks are tracked per vtable and checked again every frame. Each hook calls
// the original that belongs to the vtable it was reached through.
struct VtHook {
    void** vt; DrawIndexed_t di; DrawIndexedInstanced_t dii;
    Map_t map; Unmap_t unmap; UpdateSubresource_t upd;
};
constexpr int kMaxVt = 8;
VtHook g_vts[kMaxVt] = {};
int g_n_vt = 0, g_rehooked = 0, g_vt_logs = 0;
// Inline mode. Native Windows D3D11 keeps the immediate context's vtable on
// the heap and writes its own functions back into the draw and update slots,
// so a vtable hook there is gone within the frame. For those three calls the
// function itself is hooked instead (MinHook), and the vtable is left alone.
// g_inl_target[k] is the hooked function, g_inl_tramp[k] calls its original.
bool  g_inline = false, g_inline_failed = false;
int   g_lost_frames = 0;
void* g_inl_target[3] = {};   // DrawIndexed, DrawIndexedInstanced, UpdateSubresource
void* g_inl_tramp[3]  = {};
// Inline mode can start in steps, each announced in the log, so that a crash
// can be pinned on one of them: nothing hooked for kInlineWait frames, then
// hooks that only pass the call on, then reading constant buffers, then the
// outline. kStageFrames = 0 turns everything on at once (the steps were used
// to diagnose a Windows crash and are kept for the next one).
constexpr int kInlineWait = 3, kStageFrames = 0;
int g_hook_frames = 0;    // frames since install
int g_inl_frames = -1;    // frames since inline hooks went live, -1 = not inline
inline bool stage_ok(int stage) { return !g_inline || g_inl_frames >= (stage - 1) * kStageFrames; }
inline const VtHook& vt_of(ID3D11DeviceContext* ctx) {
    void** v = *reinterpret_cast<void***>(ctx);
    for (int i = 0; i < g_n_vt; ++i) if (g_vts[i].vt == v) return g_vts[i];
    return g_vts[0];
}
constexpr int kCbFloats = 160;
struct CbShadow { ID3D11Resource* res; int n; int seen; float f[kCbFloats]; };
// Entries are never told when a buffer is released, so a slot whose buffer
// has not been written for kCbStale frames is reused. Without that the table
// filled after a map change or two and new buffers (our gear's bone palettes
// among them) were never copied: their pieces had no readable transform, the
// gear was lost, and pieces learned without a transform lit up on others.
constexpr int kCbTable = 4096;                 // power of two
constexpr int kCbStale = 120;
CbShadow g_cbs[kCbTable];
struct OpenMap { ID3D11Resource* res; const void* data; UINT bytes; };
OpenMap g_open[16];
bool  g_use_tf    = true;
float g_tf_radius = 0.5f;                      // metres, horizontal
bool  g_body_only = true;                      // skinned pieces only, no learned fallback
// Probe 3j: gear lock. The transforms are bone positions, so position alone
// lets a neighbour's limb through and loses our own pieces mid-animation.
// Meshes (index buffer + range) seen near the avatar while nothing else is
// close are remembered; once any are known, only those are outlined, at a
// looser distance, nearest instance winning.
struct LockedMesh {
    uint64_t mk; float prev, cur;
    bool notf;            // learned from the cylinder: carries no readable transform
    uint64_t k1;          // full key (with shaders) of this frame's first sighting = pass 1
    bool had2, had2_prev; // seen again with other shaders (pass 2) this / last frame
    int n1, best_i, n2; int prev_n1, prev_best; int far_frames;
    bool s_seen, s_in; int out_n;   // cylinder samples of a piece without a transform   // copies seen in pass 1, which of them was nearest, copies seen in pass 2
};
int g_foreign_near = 0, g_quiet = 0, g_p2_rej = 0, g_demoted = 0;
bool g_mounted = false;
// Frames left in which nothing is learned, marked or dropped: after our
// position jumps or frames stop coming (waypoint, portal, loading screen) the
// drawn character and the reported position disagree for a while.
int g_settle = 0;
int g_other_draws = 0;   // draws seen on a context that is not the immediate one
unsigned g_map_id = 0, g_char_id = 0;
unsigned long long g_last_tick = 0;
int g_rej_range = 0, g_rej_order = 0, g_lost_tf = 0, g_diag_lines = 0;   // probe 3r diagnostics
int g_cam_rel = 0, g_world_rel = 0;   // near draws matched in camera / world space, per 3r line
constexpr float kForeignDist = 1.5f;           // an unknown mesh with no copy this close is someone else's
bool g_nearest = true;                         // of several copies of a mesh, outline the nearest only
constexpr float kPass2Slack = 0.75f;           // metres a second-pass copy may be farther than the first-pass one
constexpr int kMaxLock = 512, kMaxPend = 128, kLearnFrames = 60;
// A big character's own pieces (charr tail, head, arms) measure well over
// g_tf_radius from the avatar for much of the time while moving, and used to
// count as someone else's and hold learning up. A mesh that has stayed inside
// the ring without a break for kStayFrames and was within g_tf_radius in at
// least 1 frame in kStayShare of them is taken to be ours: a passer-by does not
// stay, and a bystander never gets that close.
struct Stay { uint64_t mk; int start, last, in_frames, last_in; };
constexpr int kMaxStay = 256, kStayFrames = 120, kStayGap = 5, kStayShare = 20;
Stay g_stay[kMaxStay];
int g_n_stay = 0;
bool g_long_body = false;   // charr: the only race this rule is used for
unsigned g_far_frame = 0;
bool stays_with_us(uint64_t mk, bool inside) {
    const int f = (int)g_far_frame;
    Stay* e = nullptr;
    for (int i = 0; i < g_n_stay; ++i) if (g_stay[i].mk == mk) { e = &g_stay[i]; break; }
    if (!e) {
        if (g_n_stay < kMaxStay) e = &g_stay[g_n_stay++];
        else { e = &g_stay[0]; for (int i = 1; i < kMaxStay; ++i) if (g_stay[i].last < e->last) e = &g_stay[i]; }
        *e = Stay{mk, f, f, 0, -1};
    } else if (f - e->last > kStayGap) { e->start = f; e->in_frames = 0; e->last_in = -1; }
    e->last = f;
    if (inside && e->last_in != f) { ++e->in_frames; e->last_in = f; }
    const int span = f - e->start;
    return g_long_body && span >= kStayFrames && e->in_frames * kStayShare >= span;
}
// Diagnostic: where each not-yet-known mesh was seen while waiting to be
// learned, so the log can say whether our own pieces held learning up.
struct SeenStat { uint64_t mk; int n_in, n_out; float maxd; };
constexpr int kMaxSeen = 256;
SeenStat g_seen[kMaxSeen];
int g_n_seen = 0;
void note_seen(uint64_t mk, float d, bool inside) {
    SeenStat* e = nullptr;
    for (int i = 0; i < g_n_seen; ++i) if (g_seen[i].mk == mk) { e = &g_seen[i]; break; }
    if (!e) { if (g_n_seen >= kMaxSeen) return; e = &g_seen[g_n_seen++]; *e = SeenStat{mk, 0, 0, 0.0f}; }
    if (inside) ++e->n_in; else ++e->n_out;
    if (d > e->maxd) e->maxd = d;
}
LockedMesh g_lock[kMaxLock];
int   g_n_lock = 0;
uint64_t g_pend[kMaxPend];
int   g_n_pend = 0, g_ring = 0, g_last_ring = 0, g_alone_streak = 0;
bool  g_lock_on = true;
float g_lock_radius = 3.0f;                    // metres a known mesh may be from the avatar
float g_ring_radius = 2.5f;                    // anything skinned this close blocks learning
LockedMesh* find_lock(uint64_t mk) {
    for (int i = 0; i < g_n_lock; ++i)
        if (g_lock[i].mk == mk) return &g_lock[i];
    return nullptr;
}
// Probe 3k: a mesh whose every instance in a frame is further than the lock
// radius belongs to someone else (ours never leaves us). It is never learned,
// so a player who walks up and stands on us stays out.
template <int N> struct KeySet {           // N a power of two; 0 is "empty"
    uint64_t k[N];
    int n;
    bool has(uint64_t v) const {
        for (size_t i = (size_t)(v * 0x9E3779B97F4A7C15ULL >> 40) & (N - 1), p = 0; p < 64;
             ++p, i = (i + 1) & (N - 1)) {
            if (k[i] == v) return true;
            if (!k[i]) return false;
        }
        return false;
    }
    void add(uint64_t v) {
        if (n >= N / 2) return;
        for (size_t i = (size_t)(v * 0x9E3779B97F4A7C15ULL >> 40) & (N - 1), p = 0; p < 64;
             ++p, i = (i + 1) & (N - 1)) {
            if (k[i] == v) return;
            if (!k[i]) { k[i] = v; ++n; return; }
        }
    }
    void clear() { if (n) { std::memset(k, 0, sizeof(k)); n = 0; } }
};
KeySet<8192> g_foreign;
KeySet<2048> g_close;
// How many frames in a row an unknown mesh was seen only away from us. One such
// frame is not proof it is someone else's: around map loads and mounting our
// own gear is briefly drawn away from the reported position.
struct FarStreak {
    enum { N = 4096 };
    uint64_t k[N] = {}; unsigned short c[N] = {}; unsigned f[N] = {}; int n = 0;
    int slot(uint64_t v, bool make) {
        for (size_t i = (size_t)(v * 0x9E3779B97F4A7C15ULL >> 40) & (N - 1), p = 0; p < 64;
             ++p, i = (i + 1) & (N - 1)) {
            if (k[i] == v) return (int)i;
            if (!k[i]) { if (!make) return -1; k[i] = v; c[i] = 0; f[i] = 0; ++n; return (int)i; }
        }
        return -1;
    }
    void clear() { if (n) { std::memset(k, 0, sizeof(k)); n = 0; } }
    // Counts one far-only frame for v; returns the streak so far.
    int bump(uint64_t v, unsigned frame) {
        if (n >= N / 2) clear();
        const int i = slot(v, true);
        if (i < 0) return 0;
        if (f[i] != frame) { f[i] = frame; if (c[i] < 60000) ++c[i]; }
        return c[i];
    }
    void reset(uint64_t v) { const int i = slot(v, false); if (i >= 0) c[i] = 0; }
};
FarStreak g_far_streak;
constexpr int kForeignFrames = 45;
constexpr int kMaxFar = 1024;
uint64_t g_far[kMaxFar];
int  g_n_far = 0;
bool  g_rigid = false;   // rigid pieces (weapons, props) report unreliable positions: left out
constexpr UINT kSkinnedBytes = 4096;           // bone-palette buffers are ~16 KB, rigid ones < 500 B
int   g_cap_map = 0, g_cap_upd = 0, g_tf_found = 0, g_tf_near = 0;

// Constant buffer size in bytes, or 0 for anything else.
UINT cb_bytes(ID3D11Resource* res) {
    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
    res->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_BUFFER) return 0;
    D3D11_BUFFER_DESC bd{};
    static_cast<ID3D11Buffer*>(res)->GetDesc(&bd);
    return (bd.BindFlags & D3D11_BIND_CONSTANT_BUFFER) ? bd.ByteWidth : 0;
}

CbShadow* cb_slot(ID3D11Resource* res, bool create) {
    size_t i = ((uintptr_t)res >> 4) * 0x9E3779B1u & (kCbTable - 1);
    CbShadow* oldest = nullptr;
    for (int probe = 0; probe < 32; ++probe, i = (i + 1) & (kCbTable - 1)) {
        CbShadow& e = g_cbs[i];
        if (e.res == res) return &e;
        if (!e.res) {
            if (!create) return nullptr;
            e.res = res; e.n = 0; e.seen = g_hook_frames;
            return &e;
        }
        if (create && (!oldest || e.seen < oldest->seen)) oldest = &e;
    }
    if (create && oldest && g_hook_frames - oldest->seen > kCbStale) {
        oldest->res = res; oldest->n = 0; oldest->seen = g_hook_frames;
        return oldest;
    }
    return nullptr;
}

void cb_store(ID3D11Resource* res, const void* data, UINT bytes) {
    if (!data || bytes < 48) return;
    CbShadow* c = cb_slot(res, true);
    if (!c) return;
    const UINT n = bytes / 4 < (UINT)kCbFloats ? bytes / 4 : (UINT)kCbFloats;
    std::memcpy(c->f, data, n * 4);
    c->n = (int)n;
    c->seen = g_hook_frames;
}

HRESULT STDMETHODCALLTYPE hk_Map(ID3D11DeviceContext* ctx, ID3D11Resource* res, UINT sub,
                                 D3D11_MAP type, UINT flags, D3D11_MAPPED_SUBRESOURCE* out) {
    const HRESULT hr = vt_of(ctx).map(ctx, res, sub, type, flags, out);
    if (hr == S_OK && ctx == g_ctx && !g_in_hook && g_use_tf && res && out && sub == 0 && stage_ok(2) &&
        (type == D3D11_MAP_WRITE_DISCARD || type == D3D11_MAP_WRITE ||
         type == D3D11_MAP_WRITE_NO_OVERWRITE)) {
        const UINT bytes = cb_bytes(res);
        if (bytes)
            for (auto& o : g_open)
                if (!o.res) { o = {res, out->pData, bytes}; break; }
    }
    return hr;
}

void STDMETHODCALLTYPE hk_Unmap(ID3D11DeviceContext* ctx, ID3D11Resource* res, UINT sub) {
    if (ctx == g_ctx && sub == 0 && stage_ok(2))
        for (auto& o : g_open)
            if (o.res == res) {
                cb_store(res, o.data, o.bytes);
                ++g_cap_map;
                o.res = nullptr;
                break;
            }
    vt_of(ctx).unmap(ctx, res, sub);
}

void STDMETHODCALLTYPE hk_UpdateSubresource(ID3D11DeviceContext* ctx, ID3D11Resource* res,
                                            UINT sub, const D3D11_BOX* box, const void* src,
                                            UINT row_pitch, UINT depth_pitch) {
    if (ctx == g_ctx && !g_in_hook && g_use_tf && res && src && sub == 0 && !box && stage_ok(2)) {
        const UINT bytes = cb_bytes(res);
        if (bytes) { cb_store(res, src, bytes); ++g_cap_upd; }
    }
    vt_of(ctx).upd(ctx, res, sub, box, src, row_pitch, depth_pitch);
}

// Horizontal distance in metres from the avatar to the nearest world transform
// in the draw's vertex constant buffer 0, or a negative number if none is
// anywhere near.
float transform_distance(ID3D11DeviceContext* ctx, bool* skinned) {
    ID3D11Buffer* cb = nullptr;
    ctx->VSGetConstantBuffers(0, 1, &cb);
    *skinned = false;
    if (!cb) return -1.0f;
    D3D11_BUFFER_DESC bd{};
    cb->GetDesc(&bd);
    *skinned = bd.ByteWidth >= kSkinnedBytes;
    const CbShadow* c = cb_slot(cb, false);
    cb->Release();
    if (!c || c->n < 12) return -1.0f;
    const float k = 39.3701f;
    // Some maps hand over transforms relative to the camera, not the world:
    // there our own pieces measured as far as the camera is behind us (5-9 m)
    // and were dropped as someone else's. Measure in both spaces.
    const core::Vec3 rel = g_avatar - g_cam_pos;
    const float tgt[2][3] = {{g_avatar.x * k, g_avatar.z * k, -g_avatar.y * k},
                             {rel.x * k, rel.z * k, -rel.y * k}};
    float best = -1.0f;
    bool best_rel = false;
    for (int s = 0; s < 2; ++s) {
        const float tx = tgt[s][0], ty = tgt[s][1], tz = tgt[s][2];
        for (int o = 0; o + 8 < c->n; ++o) {
            const float dv = c->f[o + 8] - tz;        // negative is up
            if (!(dv > -160.0f && dv < 80.0f)) continue;
            const float dx = c->f[o] - tx, dy = c->f[o + 4] - ty;
            const float d2 = dx * dx + dy * dy;
            if (!(d2 < 400.0f * 400.0f)) continue;
            const float d = std::sqrt(d2) / k;
            if (best < 0.0f || d < best) { best = d; best_rel = s == 1; }
        }
    }
    if (best_rel && best <= g_lock_radius) ++g_cam_rel;
    else if (best >= 0.0f && best <= g_lock_radius) ++g_world_rel;
    return best;
}

uint64_t mix(uint64_t h, uint64_t v) {
    h ^= v + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2);
    return h;
}

// Capes (and some hair) are cloth. The game simulates them on the
// CPU and uploads world-space vertices to a dynamic vertex buffer each frame,
// so cb0 holds no world transform (they measure as far as the camera, like
// terrain) and no bones (GrTrans never sees them). Their own vertices say
// whose they are: a candidate draw copies its indices and vertices to staging,
// and a few frames later the CPU stores how far the vertices' centre is from
// the avatar under the mesh's key. The cape is one 1452-index draw just
// before the body's, in both scene passes.
// Zoomed out in a crowd 8 slots were always full and our cape missed its
// turn; each mesh now waits kClothEvery frames between measurements.
constexpr int kClothSlots = 16, kClothSets = 4, kClothSeen = 256, kClothEvery = 8;
constexpr UINT kClothVbBytes = 65536, kClothIbBytes = 16384, kClothMinIdx = 192;
constexpr float kClothRadius = 1.0f;   // metres, horizontal, vertices' centre to avatar
// Once a mesh is ours it stays ours out to this: mid-jump the cape trails
// behind and its centre measured up to 1.17 m away.
constexpr float kClothKeep = 1.6f;
struct ClothCopy { ID3D11Buffer* vb; ID3D11Buffer* ib; uint64_t ck; UINT stride, count, vb_bytes, ib_bytes; bool i32; core::Vec3 av, cam; };
struct ClothSet { ClothCopy c[kClothSlots]; int n; };
// owner: what the game said about the vertices last read back (probe 4o):
// 1 our model's cloth, 0 someone else's, -1 not known (no hook, or no match).
struct ClothSeen { uint64_t ck; float d; int frame; int asked; int logged; bool ours; int body_adj; int owner; };
// Probe 4o: the game names each cloth's owning model as it writes the vertices.
// Returns 1/0/-1 as ClothSeen::owner for the first bytes of a read-back copy.
int cloth_owner(const uint8_t* v, UINT bytes);
bool g_co_on = false;   // both cloth hooks are in
long long g_co_ours = 0, g_co_other = 0, g_co_miss = 0, g_co_flips = 0, g_co_by_owner = 0, g_co_refused = 0,
          g_co_undecided = 0;
// Draws outlined (each proven by the game's model id or cloth owner), and draws only the mesh
// learning would have outlined (not drawn).
long long g_proven = 0, g_guess_only = 0;
// Stacked on a commander, other players' capes hang within 1 m of the avatar
// too, so being near is not enough. Our cape is drawn just before our body:
// a cloth mesh counts only if, within the last kClothAdjFrames frames, our
// body model's draw followed it within kClothBodyGap draws.
// Other dynamic draws can come between the cape and the body, so every cloth
// draw of the last few is credited, not only the newest. With nobody else's
// gear near (g_quiet frames in a row) the check is skipped: being near is then
// enough, as it was before.
constexpr int kClothAdjFrames = 30;
constexpr long long kClothBodyGap = 16;
constexpr int kClothRecent = 6, kClothQuiet = 30;
struct ClothRecent { uint64_t ck; long long draw; };
ClothRecent g_cloth_recent[kClothRecent];
int       g_cloth_n_recent = 0;
long long g_body_last_draw = -1000;
long long g_cloth_adj = 0, g_cloth_noadj = 0, g_cloth_alone = 0, g_cloth_body_before = 0, g_cloth_gap_max = 0;
ClothSet  g_cloth[kClothSets];
int       g_cloth_cur = 0;
ClothSeen g_cloth_seen[kClothSeen];
long long g_cloth_ok = 0, g_cloth_far = 0, g_cloth_copies = 0;

ClothSeen* cloth_seen(uint64_t ck, bool create) {
    ClothSeen* oldest = nullptr;
    for (auto& e : g_cloth_seen) {
        if (e.ck == ck) return &e;
        if (!oldest || e.frame < oldest->frame) oldest = &e;
    }
    if (!create) return nullptr;
    *oldest = {ck, -1.0f, g_hook_frames, -1000, 0, false, -1000, -1};
    return oldest;
}

// 1 if the mesh was last judged ours, 0 if not, -1 if unknown; queues a new
// measurement if this frame has none yet. Only dynamic vertex buffers count.
int cloth_check(ID3D11DeviceContext* ctx, UINT count, UINT start, INT base) {
    if (count < kClothMinIdx || base < 0) return -1;
    ID3D11Buffer* vb = nullptr; UINT stride = 0, off = 0;
    ctx->IAGetVertexBuffers(0, 1, &vb, &stride, &off);
    if (!vb) return -1;
    D3D11_BUFFER_DESC vd{}; vb->GetDesc(&vd);
    ID3D11Buffer* ib = nullptr; DXGI_FORMAT ib_fmt = DXGI_FORMAT_UNKNOWN; UINT ib_off = 0;
    ctx->IAGetIndexBuffer(&ib, &ib_fmt, &ib_off);
    int out = -1;
    if (ib && vd.Usage == D3D11_USAGE_DYNAMIC && stride >= 12 && stride <= 256) {
        uint64_t ck = mix(2, (uint64_t)(uintptr_t)ib);
        ck = mix(ck, ((uint64_t)count << 32) | start);
        ck = mix(ck, ib_off);
        ClothSeen* e = cloth_seen(ck, false);
        // Remember it for the body draw that should follow; when full, drop the oldest.
        if (g_cloth_n_recent == kClothRecent) {
            for (int i = 1; i < kClothRecent; ++i) g_cloth_recent[i - 1] = g_cloth_recent[i];
            --g_cloth_n_recent;
        }
        g_cloth_recent[g_cloth_n_recent++] = {ck, (long long)g_draws};
        if (e && g_hook_frames - e->frame < 30 && (e->owner >= 0 || e->ours || e->d >= 0.0f)) {
            if (e->owner >= 0) {
                // The game said whose cloth this is: no guessing.
                out = e->owner;
                if (out) ++g_co_by_owner; else ++g_co_refused;
            } else {
                // No word from the game: not drawn. Where a cape hangs and when it is drawn
                // cannot tell ours from the commander's we stand in.
                out = 0;
                ++g_co_undecided;
            }
        }
        // A mesh key can pass to another character's cloth when the game's
        // buffers shift (someone comes into view), so what may be ours is read
        // back every other frame and keeps the last two slots; meshes known to
        // be someone else's wait kClothEvery frames.
        const bool maybe_ours = e && (e->owner == 1 || (e->owner < 0 && e->ours));
        const int wait = !g_co_on ? kClothEvery : (e && e->owner == 0) ? kClothEvery : 2;
        const int slots = maybe_ours ? kClothSlots : kClothSlots - 2;
        ClothSet& set = g_cloth[g_cloth_cur];
        if (set.n < slots && (!e || g_hook_frames - e->asked >= wait)) {
            ClothCopy& c = set.c[set.n];
            D3D11_BUFFER_DESC sd{};
            sd.Usage = D3D11_USAGE_STAGING; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            if (!c.vb) { sd.ByteWidth = kClothVbBytes; if (FAILED(g_dev->CreateBuffer(&sd, nullptr, &c.vb))) c.vb = nullptr; }
            if (!c.ib) { sd.ByteWidth = kClothIbBytes; if (FAILED(g_dev->CreateBuffer(&sd, nullptr, &c.ib))) c.ib = nullptr; }
            D3D11_BUFFER_DESC id{}; ib->GetDesc(&id);
            const UINT isz = ib_fmt == DXGI_FORMAT_R32_UINT ? 4 : 2;
            const UINT v0 = off + (UINT)base * stride, i0 = ib_off + start * isz;
            if (c.vb && c.ib && v0 < vd.ByteWidth && i0 < id.ByteWidth) {
                UINT vbytes = vd.ByteWidth - v0; if (vbytes > kClothVbBytes) vbytes = kClothVbBytes;
                vbytes -= vbytes % stride;
                UINT ibytes = id.ByteWidth - i0; if (ibytes > count * isz) ibytes = count * isz;
                if (ibytes > kClothIbBytes) ibytes = kClothIbBytes;
                ibytes -= ibytes % isz;
                if (vbytes && ibytes) {
                    D3D11_BOX vbox{v0, 0, 0, v0 + vbytes, 1, 1}, ibox{i0, 0, 0, i0 + ibytes, 1, 1};
                    ctx->CopySubresourceRegion(c.vb, 0, 0, 0, 0, vb, 0, &vbox);
                    ctx->CopySubresourceRegion(c.ib, 0, 0, 0, 0, ib, 0, &ibox);
                    c.ck = ck; c.stride = stride; c.count = count; c.vb_bytes = vbytes; c.ib_bytes = ibytes;
                    c.i32 = isz == 4; c.av = g_avatar; c.cam = g_cam_pos;
                    ++set.n; ++g_cloth_copies;
                    if (!e) e = cloth_seen(ck, true);
                    e->asked = g_hook_frames;
                }
            }
        }
    }
    if (ib) ib->Release();
    vb->Release();
    return out;
}

// Reads the oldest set of copies (kClothSets - 1 frames old) and starts a new set.
void cloth_frame(ID3D11DeviceContext* ctx) {
    g_cloth_cur = (g_cloth_cur + 1) % kClothSets;
    ClothSet& set = g_cloth[g_cloth_cur];
    const float k = 39.3701f;
    for (int s = 0; s < set.n; ++s) {
        ClothCopy& c = set.c[s];
        // Where we were when the copy was made.
        const core::Vec3 rel = c.av - c.cam;
        const float tgt[2][3] = {{c.av.x * k, c.av.z * k, -c.av.y * k},
                                 {rel.x * k, rel.z * k, -rel.y * k}};
        D3D11_MAPPED_SUBRESOURCE mv{}, mi{};
        if (FAILED(ctx->Map(c.vb, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mv))) continue;
        if (FAILED(ctx->Map(c.ib, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mi))) { ctx->Unmap(c.vb, 0); continue; }
        const uint8_t* vp = (const uint8_t*)mv.pData;
        const UINT n_idx = c.ib_bytes / (c.i32 ? 4 : 2);
        double sum[3] = {0, 0, 0}; int n = 0;
        for (UINT i = 0; i < n_idx; ++i) {
            const UINT v = c.i32 ? ((const uint32_t*)mi.pData)[i] : ((const uint16_t*)mi.pData)[i];
            if ((uint64_t)v * c.stride + 12 > c.vb_bytes) continue;
            float p[3]; std::memcpy(p, vp + (size_t)v * c.stride, 12);
            if (!std::isfinite(p[0]) || !std::isfinite(p[1]) || !std::isfinite(p[2])) continue;
            sum[0] += p[0]; sum[1] += p[1]; sum[2] += p[2]; ++n;
        }
        const int owner = g_co_on ? cloth_owner(vp, c.vb_bytes) : -1;
        ctx->Unmap(c.ib, 0);
        ctx->Unmap(c.vb, 0);
        if (g_co_on) {
            ClothSeen* e = cloth_seen(c.ck, true);
            if (owner == 1) ++g_co_ours; else if (owner == 0) ++g_co_other; else ++g_co_miss;
            if (owner >= 0 && e->owner >= 0 && owner != e->owner) ++g_co_flips;
            e->owner = owner; e->frame = g_hook_frames;
        }
        float best = -1.0f;
        if (n > 0) {
            const float cx = (float)(sum[0] / n), cy = (float)(sum[1] / n), cz = (float)(sum[2] / n);
            for (int t = 0; t < 2; ++t) {
                const float dv = cz - tgt[t][2];
                if (!(dv > -160.0f && dv < 80.0f)) continue;
                const float dx = cx - tgt[t][0], dy = cy - tgt[t][1];
                const float d = std::sqrt(dx * dx + dy * dy) / k;
                if (best < 0.0f || d < best) best = d;
            }
            ClothSeen* e = cloth_seen(c.ck, true);
            e->d = best; e->frame = g_hook_frames;
            if (best >= 0.0f) e->ours = best <= (e->ours ? kClothKeep : kClothRadius);
        }
    }
    set.n = 0;
}

// Probe 4c/4d. The game's GrTrans function (RVA 0xa9de90 in build 2026-11-24)
// copies one GrModel's bone matrices into the bone stream that becomes the
// skinned VS cb0 palette. It is called once per draw item from the per-draw
// uniform setup in BgfxDraw.cpp. Hooked read-only, it records the model id
// under a hash of the bones; DrawIndexed looks for that hash in the cb0
// shadow. Both functions are found by their assert strings, never by a fixed
// address. See docs/re/2026-11-24-character-draw-recon.md.
// A character body is one model with a stable id, and gear models sit next
// to it. The lock finds our body model by its root position; draws whose
// model is ours are drawn, and draws whose model sits elsewhere are not.
struct GrtEntry {
    uint64_t h;
    uint32_t model, group, seq, tid, other;   // other: a different model seen with the same hash
    uint32_t amb;                             // 1: two models produced this hash lately
    float pos[3], root[3];                    // translations of bone 0 and of the root output
};
// Per model: where its root is and how many groups it set up per frame.
// calls counts set-ups (an item is set up once per pass); gmask the distinct groups.
struct GrtModel { uint32_t model, seq; int calls, prev_calls; uint64_t gmask, prev_gmask; float root[3]; };
// The tables are 4-way buckets. The hook stores ~5700 set-ups a frame and most
// draws look theirs up a frame later; a direct-mapped 8192-slot table had lost
// a quarter of them by then (rigid weapon draws, which only the model can
// claim, dropped out of the outline in 2 of 9 sampled frames).
constexpr int kGrtTable = 65536, kGrtWays = 4, kGrtDraws = 1024, kGrtEvery = 300;
constexpr int kGrtModels = 4096, kGrtSet = 48;
constexpr int kGrtH2 = 28;   // floats in the strong hash: bone 0 (16) + bone 1's three rows
GrtEntry g_grt[kGrtTable];    // keyed by bone 0
GrtEntry g_grt2[kGrtTable];   // keyed by bones 0 and 1
GrtModel g_grm[kGrtModels];
SRWLOCK  g_grt_lock = SRWLOCK_INIT;
using GrtFn = void(__fastcall*)(uint32_t model, uint32_t group, void* stream, float* out);
GrtFn g_grt_orig = nullptr;
void* g_grt_target = nullptr;
volatile LONG g_grt_calls = 0, g_grt_inflight = 0, g_grt_collide = 0, g_grt_collide2 = 0, g_present_seq = 0;
volatile LONG g_grt_tid0 = 0, g_grt_tid1 = 0;   // first two threads seen in the hook
volatile LONG g_grm_full = 0;

struct GrtDraw {
    uint32_t model, group; float d; int lag, off, via, cbn;   // via: 2 strong hash, 1 bone 0, 0 none
    bool mine, matched, amb, lock, skin, zw0; uint64_t mk; UINT count, cbw; float bd;
};
// 4g: the draw being noted writes no depth (hair cards, soft cape edges).
bool g_cur_zw0 = false;
long long g_zw0_near = 0, g_zw0_ours = 0;
GrtDraw g_gd[kGrtDraws];
int g_n_gd = 0, g_grt_tick = 0, g_grt_no = 0;
// Totals over kGrtEvery frames.
long long g_gs_skin = 0, g_gs_match = 0, g_gs_mine = 0, g_gs_mine_match = 0, g_gs_others_ours = 0;
long long g_gs_lag[3] = {}, g_gs_calls = 0, g_gs_via2 = 0, g_gs_amb = 0;
long long g_gs_mine_nocb = 0;                       // ours, unmatched, cb shadow under 12 floats
long long g_gs_both = 0, g_gs_heur_only = 0, g_gs_heur_only_nomatch = 0, g_gs_heur_only_amb = 0;
long long g_gs_lock_only = 0, g_gs_lock_only_far = 0, g_gs_locked_frames = 0;

// Model lock (render thread only).
uint32_t g_lk_model = 0xffffffffu;   // locked body model
uint32_t g_lk_cand = 0xffffffffu;    // candidate being confirmed
int g_lk_stable = 0, g_lk_lost = 0, g_lk_relocks = 0, g_lk_drops = 0;
float g_lk_root[3] = {}, g_lk_dist = -1.0f;
uint32_t g_lk_set[kGrtSet]; int g_lk_n = 0;   // body + gear, used by the next frame's draws
float g_lk_near = -1.0f;   // last frame: candidate's root distance
int g_lk_votes = 0, g_lk_votes2 = 0, g_lk_disagree = 0, g_lk_bodies = 0;
// Models next to the body, and whether they have earned a place in the set.
// follows/stat: once our body has moved kFollowMove from where it was when the
// model was first seen next to it, the model either moved with it (gear) or
// stayed put (an NPC or prop we walked up to). Only followers join by standing
// close; a stationary model never joins and its draws are not spared the veto.
struct GearTrack { uint32_t model; int close, away, voted; bool in, big, att, follows, stat;
                   float body0[3], root0[3]; };
int g_gt_static = 0;
constexpr int kGearTracks = 32;
GearTrack g_gt[kGearTracks]; int g_n_gt = 0;
int g_gt_admits = 0, g_gt_by_vote = 0, g_gt_expired = 0, g_gt_by_root = 0;
bool g_lk_others = false;

uint64_t hashn(const float* f, int n) {
    uint64_t h = 0;
    for (int k = 0; k < n; ++k) { uint32_t u; std::memcpy(&u, &f[k], 4); h = mix(h, u); }
    return h | 1;   // 0 marks an empty slot
}
uint64_t hash12(const float* f) { return hashn(f, 12); }

GrtEntry* grt_bucket(GrtEntry* tab, uint64_t h) {
    return &tab[(h >> 7) & (kGrtTable - 1) & ~(uint64_t)(kGrtWays - 1)];
}
// Under a lock. The entry with hash h, or nullptr.
const GrtEntry* grt_get(GrtEntry* tab, uint64_t h) {
    GrtEntry* b = grt_bucket(tab, h);
    for (int w = 0; w < kGrtWays; ++w) if (b[w].h == h) return &b[w];
    return nullptr;
}
// Under the exclusive lock. Marks a hash two models produced within two frames
// as ambiguous, and keeps it so while it keeps coming back.
void grt_put(GrtEntry* tab, GrtEntry e, volatile LONG* collide) {
    GrtEntry* b = grt_bucket(tab, e.h);
    GrtEntry* slot = nullptr;
    for (int w = 0; w < kGrtWays && !slot; ++w) if (b[w].h == e.h) slot = &b[w];
    if (slot) {
        if (slot->seq + 2 >= e.seq) {
            if (slot->model != e.model) { e.other = slot->model; e.amb = 1; InterlockedIncrement(collide); }
            else if (slot->amb) { e.other = slot->other; e.amb = 1; }
        }
    } else {   // an empty way, else the one set up longest ago
        slot = &b[0];
        for (int w = 0; w < kGrtWays; ++w) {
            if (!b[w].h) { slot = &b[w]; break; }
            if ((int32_t)(b[w].seq - slot->seq) < 0) slot = &b[w];
        }
    }
    *slot = e;
}

GrtModel* grm_find(uint32_t model, bool make, uint32_t seq) {
    const uint32_t start = (model * 2654435761u) & (kGrtModels - 1);
    GrtModel* stale = nullptr;
    for (int i = 0; i < 16; ++i) {
        GrtModel& m = g_grm[(start + i) & (kGrtModels - 1)];
        if (m.seq && m.model == model) return &m;
        if (!stale && (!m.seq || m.seq + 120 < seq)) stale = &m;
    }
    if (!make) return nullptr;
    if (!stale) { InterlockedIncrement(&g_grm_full); return nullptr; }
    *stale = GrtModel{};
    stale->model = model;
    return stale;
}

void __fastcall hk_grt(uint32_t model, uint32_t group, void* stream, float* out) {
    InterlockedIncrement(&g_grt_inflight);
    g_grt_orig(model, group, stream, out);
    const float* bones = stream ? *reinterpret_cast<float* const*>(static_cast<char*>(stream) + 8) : nullptr;
    if (bones) {
        GrtEntry e{};
        e.h = hash12(bones);
        e.model = model; e.group = group; e.other = 0xffffffffu;
        e.seq = (uint32_t)g_present_seq;
        e.tid = GetCurrentThreadId();
        e.pos[0] = bones[3]; e.pos[1] = bones[7]; e.pos[2] = bones[11];
        if (out) { e.root[0] = out[3]; e.root[1] = out[7]; e.root[2] = out[11]; }
        GrtEntry e2 = e;
        e2.h = hashn(bones, kGrtH2);
        AcquireSRWLockExclusive(&g_grt_lock);
        grt_put(g_grt, e, &g_grt_collide);
        grt_put(g_grt2, e2, &g_grt_collide2);
        if (out) {
            if (GrtModel* m = grm_find(model, true, e.seq)) {
                if (m->seq != e.seq) {
                    const bool last = m->seq + 1 == e.seq;
                    m->prev_calls = last ? m->calls : 0;
                    m->prev_gmask = last ? m->gmask : 0;
                    m->calls = 0; m->gmask = 0;
                }
                ++m->calls; m->seq = e.seq;
                m->gmask |= 1ull << (group < 63 ? group : 63);
                m->root[0] = e.root[0]; m->root[1] = e.root[1]; m->root[2] = e.root[2];
            }
        }
        ReleaseSRWLockExclusive(&g_grt_lock);
        if (InterlockedCompareExchange(&g_grt_tid0, (LONG)e.tid, 0) != 0 && g_grt_tid0 != (LONG)e.tid)
            InterlockedCompareExchange(&g_grt_tid1, (LONG)e.tid, 0);
    }
    InterlockedIncrement(&g_grt_calls);
    InterlockedDecrement(&g_grt_inflight);
}

uint32_t g_grt_last_model = 0xffffffffu;   // model of the last draw noted
bool g_use_model = true;   // probe 4e: the model lock decides what it can
long long g_gs_by_model = 0, g_gs_vetoed = 0, g_gs_rigid = 0, g_gs_rigid_match = 0, g_gs_rigid_ours = 0;
bool in_lock_set(uint32_t model) {
    for (int k = 0; k < g_lk_n; ++k) if (g_lk_set[k] == model) return true;
    return false;
}

// Records which model the current skinned draw belongs to, if a window of its
// cb0 shadow has a hash the hook stored: the strong hash first, then bone 0
// alone unless two models produced it.
// Returns the model lock's verdict on the draw: 1 its model is ours, -1 its
// model is set up somewhere that is not next to our body, 0 no verdict (no
// lock, no match, or a model next to the body that has not earned a place yet).
float root_dist(const float* r);
int grt_note_draw(ID3D11DeviceContext* ctx, bool mine, float d, uint64_t mk, UINT count, bool skin) {
    if (!g_grt_target) return 0;
    ID3D11Buffer* cb = nullptr;
    ctx->VSGetConstantBuffers(0, 1, &cb);
    if (!cb) return 0;
    D3D11_BUFFER_DESC bd{};
    cb->GetDesc(&bd);
    const CbShadow* c = cb_slot(cb, false);
    cb->Release();
    GrtDraw g{};
    g.skin = skin; g.cbw = bd.ByteWidth;
    g.mine = mine; g.d = d; g.mk = mk; g.count = count; g.off = -1;
    g.cbn = c ? c->n : 0;
    g.zw0 = g_cur_zw0;
    const LONG now = g_present_seq;
    for (int o = 0; c && o + 12 <= c->n && !g.matched; o += 4) {
        const uint64_t h1 = hash12(&c->f[o]);
        const uint64_t h2 = o + kGrtH2 <= c->n ? hashn(&c->f[o], kGrtH2) : 0;
        GrtEntry e1{}, e2{};
        AcquireSRWLockShared(&g_grt_lock);
        if (h2) if (const GrtEntry* p = grt_get(g_grt2, h2)) e2 = *p;
        if (const GrtEntry* p = grt_get(g_grt, h1)) e1 = *p;
        ReleaseSRWLockShared(&g_grt_lock);
        const GrtEntry* e = nullptr;
        if (h2 && e2.h == h2 && !e2.amb) { e = &e2; g.via = 2; }
        else if (e1.h == h1) {
            if (e1.amb) { g.amb = true; continue; }
            e = &e1; g.via = 1;
        }
        if (!e) continue;
        g.matched = true; g.amb = false; g.model = e->model; g.group = e->group; g.off = o;
        g.lag = (int)(now - (LONG)e->seq);
    }
    g.lock = g.matched && in_lock_set(g.model);
    // Where the matched palette's first bone is. `d` is the nearest bone
    // anywhere in the buffer, and the game packs several characters into one
    // buffer: another player's shoulders measured 0.2 m from us because our
    // own bones sat further along in the same buffer.
    float pal_d = -1.0f;
    if (g.matched && c && g.off >= 0 && g.off + 12 <= c->n) {
        const float r[3] = {c->f[g.off + 3], c->f[g.off + 7], c->f[g.off + 11]};
        pal_d = root_dist(r);
    }
    g.bd = pal_d;
    g_grt_last_model = g.matched ? g.model : 0xffffffffu;
    if (g_n_gd < kGrtDraws) g_gd[g_n_gd++] = g;
    if (!g_use_model || g_lk_n == 0 || !g.matched) return 0;
    if (g.lock) return 1;
    // Candidates are spared only once they have come along with us (or hang
    // on our skeleton); an NPC we stand next to is not.
    for (int t = 0; t < g_n_gt; ++t)
        if (g_gt[t].model == g.model && (g_gt[t].in || g_gt[t].follows || g_gt[t].att)) return 0;
    // 4e: zoomed in, our hair, face and some armour are drawn with bones
    // identical to our body's, but matched to other models whose root is
    // nowhere near us. A draw whose own bones sit at us is not vetoed.
    (void)d;
    if (pal_d >= 0.0f && pal_d <= 1.0f) return 0;
    return -1;
}

// Horizontal metres from the avatar to a root translation (inches), in world
// or camera-relative space, whichever is nearer; negative if the height is off.
float root_dist(const float* r) {
    const float k = 39.3701f;
    const core::Vec3 rel = g_avatar - g_cam_pos;
    const float tgt[2][3] = {{g_avatar.x * k, g_avatar.z * k, -g_avatar.y * k},
                             {rel.x * k, rel.z * k, -rel.y * k}};
    float best = -1.0f;
    for (int s = 0; s < 2; ++s) {
        const float dv = r[2] - tgt[s][2];
        if (!(dv > -160.0f && dv < 80.0f)) continue;
        const float dx = r[0] - tgt[s][0], dy = r[1] - tgt[s][1];
        const float d = std::sqrt(dx * dx + dy * dy) / k;
        if (best < 0.0f || d < best) best = d;
    }
    return best;
}

int grm_groups(const GrtModel& m) {
    return __builtin_popcountll(m.gmask) > __builtin_popcountll(m.prev_gmask)
               ? __builtin_popcountll(m.gmask) : __builtin_popcountll(m.prev_gmask);
}

// Once a frame, before g_gd is cleared: find our body model and what goes with it.
// 4d showed the lone-body rule cannot work: with nobody around, our own mount
// and weapon models also sit at the avatar and set up as many items as a body.
// So the cylinder heuristic votes: each skinned draw it takes as ours whose own
// transform is within kVoteDist counts for that draw's model. The body is the
// model with the most votes (at least kMinVotes, twice the runner-up) and its
// root within kAcquire of the avatar, kStable frames running. It is kept while
// its root stays within kKeep and it keeps being set up, dropped after kLost
// frames without. The set: the body plus models whose root is within kSetH
// horizontally and kSetV vertically of the body's root and that earned it:
// either the heuristic voted for them in kAdmitVotes frames, or they stayed
// there kAdmitFast frames running while no other body was next to ours.
// Body-sized models (one of our own items has 11 groups, more than the body)
// only join by votes, so a player stacked on us stays out. A member is
// dropped after kAway frames more than kKeepH from the body.
// A candidate's track is dropped the first frame it is beyond kCandH (1.5 m)
// of the body, so one still tracked after the body has moved kFollowMove from
// where it first saw it has come along: something standing still cannot be
// within 1.5 m of both ends of a 3.2 m walk. Comparing root offsets did not
// work: in some animations our cape's root stays put while the body's moves
// ~1 m, and the cape was taken for something standing still.

// The game's own record of our character (docs/re/2026-11-29-own-character-model-recon.md).
// Nothing here guesses by position: the body is the GrModel of the avatar the client controls,
// and the gear is the models the engine links under it. Every object on the way is checked by
// the code its vtable points at, so a patch that moves a field fails the check and nothing is
// outlined, instead of someone else.
//   avatar = *(AvContext + field)    (both decoded from code by own_find)
//   acm    = *(avatar + 0x820)       AvCharModel: vtable slot 0x1c0 is `mov rax,[rcx+0x40]; ret`
//   model  = *(acm + 0x40)           engine Model: vtable slot 0x668 is `mov rax,[rcx+0x200]; ret`
//   gr     = *(model + 0x200)        GrModel: type byte at +0x14 is 9
//   body   = *(u32*)(gr + 0x10)      the id GrTrans and the cloth draws carry
enum OwnState { kOwnOff, kOwnLocked, kOwnNoChar, kOwnChanged, kOwnNotHere };
bool g_own_on = false;            // own_find decoded the roots
uintptr_t g_own_ctx = 0; uint32_t g_own_field = 0;
int g_own_state = kOwnOff; const char* g_own_why = "";
uint32_t g_own_gear[32]; int g_own_ngear = 0;
long long g_own_us = 0;           // last read's microseconds

bool own_copy(uintptr_t a, void* out, size_t n) {
    if (a < 0x10000) return false;
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), (const void*)a, out, n, &got) && got == n;
}
uintptr_t own_ptr(uintptr_t a) { uint64_t v = 0; return own_copy(a, &v, 8) && v >= 0x10000 ? (uintptr_t)v : 0; }
bool own_starts(uintptr_t a, const uint8_t* want, size_t n) {
    uint8_t b[16]; return n <= sizeof(b) && own_copy(a, b, n) && std::memcmp(b, want, n) == 0;
}
bool own_vcheck(uintptr_t obj, size_t slot, const uint8_t* code, size_t n) {
    const uintptr_t vt = own_ptr(obj); const uintptr_t f = vt ? own_ptr(vt + slot) : 0;
    return f && own_starts(f, code, n);
}
const uint8_t kGetInstance[] = {0x48, 0x8B, 0x41, 0x40, 0xC3};
const uint8_t kGetGr[] = {0x48, 0x8B, 0x81, 0x00, 0x02, 0x00, 0x00, 0xC3};
// The GrModel id of an engine Model, or 0xffffffff.
uint32_t own_model_id(uintptr_t model) {
    if (!own_vcheck(model, 0x668, kGetGr, sizeof(kGetGr))) return 0xffffffffu;
    const uintptr_t gr = own_ptr(model + 0x200);
    uint8_t type = 0; uint32_t id = 0;
    if (!gr || !own_copy(gr + 0x14, &type, 1) || type != 9 || !own_copy(gr + 0x10, &id, 4) || !id) return 0xffffffffu;
    return id;
}
// The engine's own child walk (Model.cpp, assert `childModel->m_flags & MODEL_FLAG_LINKED &&
// childModel->m_model`): links = M+0x1a0; nodes from links+0x18 (bit 0 tags the end), each with
// node+0x2c entries of 0x80 bytes at node+0x20 whose first word is the child Model; the next node
// at node + (i32)links+0x8 + 8.
void own_walk(uintptr_t model, uint32_t body, int depth) {
    if (depth >= 4) return;
    const uintptr_t links = own_ptr(model + 0x1a0);
    int32_t step = 0; uint64_t node = 1;
    if (!links || !own_copy(links + 0x8, &step, 4) || !own_copy(links + 0x18, &node, 8)) return;
    for (int k = 0; k < 16 && !(node & 1) && node >= 0x10000; ++k) {
        const uintptr_t arr = own_ptr((uintptr_t)node + 0x20); uint32_t n = 0;
        if (!arr || !own_copy((uintptr_t)node + 0x2c, &n, 4)) return;
        for (uint32_t e = 0; e < n && e < 64; ++e) {
            const uintptr_t child = own_ptr(arr + e * 0x80); uint64_t flags = 0;
            if (!child || child == model || !own_copy(child + 0x90, &flags, 8) || !(flags & (1ull << 34))) continue;
            const uint32_t id = own_model_id(child);
            bool dup = id == body;
            for (int g = 0; g < g_own_ngear && !dup; ++g) dup = g_own_gear[g] == id;
            if (id != 0xffffffffu && !dup && g_own_ngear < 32) g_own_gear[g_own_ngear++] = id;
            own_walk(child, body, depth + 1);
        }
        if (!own_copy((uintptr_t)node + step + 8, &node, 8)) return;
    }
}
// This frame's read: the body id, or 0xffffffff with g_own_state saying why.
uint32_t own_read() {
    LARGE_INTEGER t0, t1, fq; QueryPerformanceCounter(&t0);
    g_own_ngear = 0;
    uint32_t body = 0xffffffffu;
    const uintptr_t avatar = own_ptr(g_own_ctx + g_own_field);
    const uintptr_t acm = avatar ? own_ptr(avatar + 0x820) : 0;
    if (!avatar) { g_own_state = kOwnNoChar; g_own_why = "no character"; }
    else if (!acm || !own_vcheck(acm, 0x1c0, kGetInstance, sizeof(kGetInstance))) { g_own_state = kOwnChanged; g_own_why = "avatar model"; }
    else if (const uintptr_t model = own_ptr(acm + 0x40); !model) { g_own_state = kOwnNoChar; g_own_why = "model not built"; }
    else if ((body = own_model_id(model)) == 0xffffffffu) { g_own_state = kOwnChanged; g_own_why = "body model"; }
    else { g_own_state = kOwnLocked; own_walk(model, body, 0); }
    QueryPerformanceCounter(&t1); QueryPerformanceFrequency(&fq);
    g_own_us = (t1.QuadPart - t0.QuadPart) * 1000000 / fq.QuadPart;
    return body;
}

const char* lk_set_str() {
    static char o[kGrtSet * 11 + 1];
    int n = 0; o[0] = 0;
    for (int i = 0; i < g_lk_n && n < (int)sizeof(o) - 12; ++i)
        n += std::snprintf(o + n, sizeof(o) - n, i ? " %u" : "%u", g_lk_set[i]);
    return o;
}
const char* own_state_str() {
    static char o[160];
    switch (g_own_state) {
    case kOwnLocked: return "locked on the character the game says you control";
    case kOwnNoChar: return "the game names no character yet";
    case kOwnNotHere: return "the named body is not set up at your position";
    case kOwnChanged: std::snprintf(o, sizeof(o), "the game's record failed its check (%s); outlining nothing", g_own_why); return o;
    default: return "waiting";
    }
}

void gt_follow_check(GearTrack& gt) {
    constexpr float kFollowMove = 3.2f * 39.3701f;
    const float bx = g_lk_root[0] - gt.body0[0], by = g_lk_root[1] - gt.body0[1];
    if (!gt.follows && bx * bx + by * by >= kFollowMove * kFollowMove) { gt.follows = true; ++g_gt_static; }
}

void grt_update_lock() {
    constexpr int kBodyGroups = 9, kStable = 30, kLost = 60, kMinVotes = 3;
    constexpr int kAdmitFast = 20, kAdmitVotes = 10, kAway = 30;
    constexpr float kVoteDist = 1.0f, kAcquire = 1.0f, kKeep = 5.0f;
    constexpr float kSetH = 1.0f * 39.3701f, kSetV = 2.0f * 39.3701f;
    // A member keeps its place out to kKeepH: in some animations the body's
    // root moves ~1 m from the avatar while the cape's stays put, and at the
    // 1 m admission edge the cape kept dropping out (4e, seventh build).
    constexpr float kKeepH = 2.5f * 39.3701f;
    const uint32_t now = (uint32_t)g_present_seq;

    uint32_t vm[16]; int vn[16]; int n_v = 0;
    for (int i = 0; i < g_n_gd; ++i) {
        const GrtDraw& g = g_gd[i];
        if (!g.mine || !g.matched || g.d < 0.0f || g.d > kVoteDist) continue;
        int k = 0;
        while (k < n_v && vm[k] != g.model) ++k;
        if (k == n_v) { if (n_v == 16) continue; vm[n_v] = g.model; vn[n_v++] = 0; }
        ++vn[k];
    }
    int best = -1, second = 0;
    for (int k = 0; k < n_v; ++k) {
        if (best < 0 || vn[k] > vn[best]) { if (best >= 0) second = vn[best]; best = k; }
        else if (vn[k] > second) second = vn[k];
    }
    g_lk_votes = best >= 0 ? vn[best] : 0; g_lk_votes2 = second;

    if (g_own_on) {
        // The game names the body; the vote counts above are only logged.
        const uint32_t body = own_read();
        if (body != g_lk_model) {
            if (body != 0xffffffffu) log_line("# own: the game names body model %u (was %d), %d linked", body, (int)g_lk_model, g_own_ngear);
            g_n_gt = 0;
        }
        g_lk_model = body;
        g_lk_n = 0; g_lk_bodies = 0;
        if (body == 0xffffffffu) return;
        float r[3]; bool seen = false;
        AcquireSRWLockShared(&g_grt_lock);
        if (const GrtModel* m = grm_find(body, false, now))
            if (m->seq + 2 >= now) { seen = true; std::memcpy(r, m->root, sizeof(r)); }
        ReleaseSRWLockShared(&g_grt_lock);
        const float d = seen ? root_dist(r) : -1.0f;
        if (!seen || d < 0.0f || d > kKeep) { g_own_state = kOwnNotHere; g_lk_lost = 1; return; }
        g_lk_lost = 0; g_lk_dist = d;
        std::memcpy(g_lk_root, r, sizeof(g_lk_root));
        n_v = 0;   // nothing joins by votes
        goto build_set;
    }
    // Without the game's record nothing is outlined: the votes alone picked someone else's body
    // often enough in a crowd.
    g_lk_model = 0xffffffffu; g_lk_n = 0; g_lk_bodies = 0; g_n_gt = 0;
    g_own_state = kOwnChanged; g_own_why = "not found on this build";
    return;
build_set:
    g_lk_set[g_lk_n++] = g_lk_model;
    if (g_own_on)
        for (int g = 0; g < g_own_ngear && g_lk_n < kGrtSet; ++g) g_lk_set[g_lk_n++] = g_own_gear[g];
    for (int t = 0; t < g_n_gt; ++t) ++g_gt[t].away;   // cleared below for those still near
    AcquireSRWLockShared(&g_grt_lock);
    for (const GrtModel& m : g_grm) {
        if (!m.seq || m.seq + 2 < now || m.model == g_lk_model) continue;
        const float dx = m.root[0] - g_lk_root[0], dy = m.root[1] - g_lk_root[1], dz = m.root[2] - g_lk_root[2];
        if (std::fabs(dz) > kSetV) continue;
        if (dx * dx + dy * dy > kSetH * kSetH) {
            // Members keep their place out to kKeepH, candidates out to
            // kCandH (a lagging cape root), where they can still show they
            // come along.
            constexpr float kCandH = 1.5f * 39.3701f;
            const float h2 = dx * dx + dy * dy;
            for (int t = 0; t < g_n_gt; ++t)
                if (g_gt[t].model == m.model) {
                    if (g_gt[t].in ? h2 <= kKeepH * kKeepH : h2 <= kCandH * kCandH) {
                        g_gt[t].away = 0;
                        gt_follow_check(g_gt[t]);
                    }
                    break;
                }
            continue;
        }
        const bool big = grm_groups(m) >= kBodyGroups;
        // Same root as the body to the inch: hung on our own skeleton (4e:
        // every weapon, and a back item). Someone else's never lines up.
        const bool att = std::fabs(dx) < 1.0f && std::fabs(dy) < 1.0f && std::fabs(dz) < 1.0f;
        if (big) ++g_lk_bodies;
        int t = 0;
        while (t < g_n_gt && g_gt[t].model != m.model) ++t;
        if (t == g_n_gt) {
            if (g_n_gt == kGearTracks) continue;
            GearTrack nt{m.model, 0, 0, 0, false, false, false, false, false, {}, {}};
            std::memcpy(nt.body0, g_lk_root, sizeof(nt.body0));
            std::memcpy(nt.root0, m.root, sizeof(nt.root0));
            g_gt[g_n_gt++] = nt;
        }
        gt_follow_check(g_gt[t]);
        g_gt[t].away = 0;
        g_gt[t].big = g_gt[t].big || big;
        g_gt[t].att = att;
        ++g_gt[t].close;
    }
    ReleaseSRWLockShared(&g_grt_lock);
    // Someone else's body next to ours: while it is there, nothing joins by
    // standing close, only by votes (a player stacked on us for seconds would
    // otherwise bring their weapons in).
    bool others = false;
    for (int t = 0; t < g_n_gt; ++t)
        if (g_gt[t].big && !g_gt[t].in && !g_gt[t].att && !g_gt[t].away) { others = true; break; }
    g_lk_others = others;
    int w = 0;
    for (int t = 0; t < g_n_gt; ++t) {
        GearTrack& gt = g_gt[t];
        if (gt.away > kAway || (!gt.in && gt.away)) {   // a candidate must stay put
            if (gt.in) ++g_gt_expired;
            continue;
        }
        if (!gt.away)
            for (int k = 0; k < n_v; ++k)
                if (vm[k] == gt.model) { ++gt.voted; break; }
        // Body-sized models (our 11-group back item) only join by votes.
        const bool by_vote = !g_own_on && gt.voted >= kAdmitVotes && gt.follows;
        // (Joining by standing close went: in a moving zerg other players' weapons stand close
        // and come along too.)
        if (!gt.in && (by_vote || (gt.att && gt.close >= 2))) {
            gt.in = true; ++g_gt_admits;
            log_line("# 4e admitted: model %u by %s (big %d, votes %d, close %d, follows %d, others %d)",
                     gt.model, by_vote ? "votes" : gt.att ? "root" : "standing close", gt.big ? 1 : 0,
                     gt.voted, gt.close, gt.follows ? 1 : 0, others ? 1 : 0);
            if (by_vote) ++g_gt_by_vote;
            else if (gt.att) ++g_gt_by_root;
        }
        bool listed = false;
        for (int k = 0; k < g_lk_n && !listed; ++k) listed = g_lk_set[k] == gt.model;
        if (gt.in && !listed && g_lk_n < kGrtSet) g_lk_set[g_lk_n++] = gt.model;
        g_gt[w++] = gt;
    }
    g_n_gt = w;
}

// Once a frame from set_frame.
void grt_end_frame() {
    if (!g_grt_target) return;
    grt_update_lock();
    g_n_gd = 0;
}

// --- finding GrTrans by its asserts ---
struct Sec { const uint8_t* p = nullptr; size_t n = 0; };

void exe_sections(Sec* text, Sec* rdata) {
    const auto* base = reinterpret_cast<const uint8_t*>(GetModuleHandleW(nullptr));
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    const IMAGE_SECTION_HEADER* s = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++s) {
        Sec x{base + s->VirtualAddress, s->Misc.VirtualSize};
        if (!std::memcmp(s->Name, ".text", 6)) *text = x;
        if (!std::memcmp(s->Name, ".rdata", 7)) *rdata = x;
    }
}

// Start addresses of every NUL-terminated string in `s` that equals `str`
// (whole) or, with `suffix`, ends with it.
int find_strings(Sec s, const char* str, bool suffix, const uint8_t** out, int max) {
    const size_t len = std::strlen(str) + 1;   // with the NUL
    int n = 0;
    for (size_t i = 1; i + len <= s.n && n < max; ++i) {
        if (s.p[i] != (uint8_t)str[0] || std::memcmp(s.p + i, str, len)) continue;
        size_t b = i;
        if (suffix) while (b > 0 && s.p[b - 1]) --b;
        else if (s.p[i - 1]) continue;
        out[n++] = s.p + b;
    }
    return n;
}

const uint8_t* rip_target(const uint8_t* insn, int len) {   // rel32 in the last 4 bytes
    int32_t rel; std::memcpy(&rel, insn + len - 4, 4);
    return insn + len + rel;
}

bool in_set(const uint8_t* p, const uint8_t* const* set, int n) {
    for (int i = 0; i < n; ++i) if (set[i] == p) return true;
    return false;
}

// The start of the function owning `pc`, following chained unwind entries.
const uint8_t* function_start(const uint8_t* pc) {
    DWORD64 image = 0;
    PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry((DWORD64)pc, &image, nullptr);
    for (int k = 0; rf && k < 8; ++k) {
        const uint8_t* ui = reinterpret_cast<const uint8_t*>(image + rf->UnwindData);
        if (!((ui[0] >> 3) & UNW_FLAG_CHAININFO)) return reinterpret_cast<const uint8_t*>(image + rf->BeginAddress);
        const int codes = (ui[2] + 1) & ~1;
        rf = (PRUNTIME_FUNCTION)(ui + 4 + codes * 2);
    }
    return nullptr;
}

// `lea rdx,[file]; lea rcx,[expr]; call` within the first `span` bytes of `fn`.
bool has_assert(const uint8_t* fn, size_t span, Sec text, const uint8_t* const* files, int nf,
                const uint8_t* const* exprs, int ne) {
    for (size_t i = 0; i + 19 <= span; ++i) {
        const uint8_t* q = fn + i;
        if (q + 19 > text.p + text.n) return false;
        if (q[0] != 0x48 || q[1] != 0x8D || q[2] != 0x15 || q[7] != 0x48 || q[8] != 0x8D || q[9] != 0x0D ||
            q[14] != 0xE8) continue;
        if (in_set(rip_target(q, 7), files, nf) && in_set(rip_target(q + 7, 7), exprs, ne)) return true;
    }
    return false;
}

void hook_grtrans() {
    Sec text, rdata;
    exe_sections(&text, &rdata);
    if (!text.p || !rdata.p) { log_line("# 4c: exe sections not found"); return; }
    const uint8_t* base = reinterpret_cast<const uint8_t*>(GetModuleHandleW(nullptr));
    const uint8_t *stencil[2], *files[4], *models[4];
    const int ns = find_strings(rdata, "data.item->stencilFlags <= 255", false, stencil, 2);
    const int nf = find_strings(rdata, "\\GrTrans.cpp", true, files, 4);
    const int nm = find_strings(rdata, "model", false, models, 4);
    if (ns != 1 || nf < 1 || nm < 1) {
        log_line("# 4c: anchor strings missing (stencilFlags %d, GrTrans.cpp %d, model %d); no hook", ns, nf, nm);
        return;
    }
    // The per-draw function: the one loading the stencilFlags assert string.
    const uint8_t* site = nullptr;
    for (size_t i = 0; i + 7 <= text.n; ++i) {
        const uint8_t* q = text.p + i;
        if (q[0] == 0x48 && q[1] == 0x8D && q[2] == 0x0D && rip_target(q, 7) == stencil[0]) { site = q; break; }
    }
    const uint8_t* per_draw = site ? function_start(site) : nullptr;
    if (!per_draw) { log_line("# 4c: stencilFlags assert site %p has no function; no hook", (const void*)site); return; }
    // Its call to GrTrans: a call near the start whose target asserts `model` in GrTrans.cpp.
    const uint8_t* target = nullptr;
    int found = 0;
    for (size_t i = 0; i + 5 <= 0x600; ++i) {
        const uint8_t* q = per_draw + i;
        if (q[0] != 0xE8) continue;
        const uint8_t* t = rip_target(q, 5);
        if (t < text.p || t >= text.p + text.n || t == target) continue;
        if (!has_assert(t, 0x80, text, files, nf, models, nm)) continue;
        if (!target) target = t;
        ++found;
    }
    log_line("# 4c: per-draw fn rva %llx (assert at %llx), GrTrans bone fn rva %llx, %d candidate(s); "
             "build 2026-11-24 had ab3ec0 / a9de90",
             (unsigned long long)(per_draw - base), (unsigned long long)(site - base),
             (unsigned long long)(target ? target - base : 0), found);
    if (found != 1) { log_line("# 4c: not exactly one candidate; no hook"); return; }
    const MH_STATUS init = MH_Initialize();
    if (init != MH_OK && init != MH_ERROR_ALREADY_INITIALIZED) {
        log_line("# 4c: MinHook init failed (%s)", MH_StatusToString(init));
        return;
    }
    MH_STATUS st = MH_CreateHook((void*)target, (void*)&hk_grt, (void**)&g_grt_orig);
    if (st == MH_OK) {
        g_grt_target = (void*)target;
        st = MH_EnableHook(g_grt_target);
        if (st != MH_OK) { MH_RemoveHook(g_grt_target); g_grt_target = nullptr; }
    }
    log_line("# 4c: GrTrans hook %s (%s)", g_grt_target ? "on" : "FAILED", MH_StatusToString(st));
}

void unhook_grtrans() {
    if (!g_grt_target) return;
    MH_DisableHook(g_grt_target);
    MH_RemoveHook(g_grt_target);
    // A game thread may still be inside the hook.
    for (int k = 0; k < 200 && g_grt_inflight; ++k) Sleep(1);
    g_grt_target = nullptr;
}

// --- probe 4o: who owns each cloth (docs/re/2026-11-27-cloth-ownership-recon.md) ---
// The game draws cloth (GrDyn) through one BgfxBuffer function, ProcessDynDraw
// (ctx, record, state, out); the record names the owning GrModel at +0x8. It
// calls a helper (vertex count, vertex memory, ...) that has the cloth copy its
// CPU vertices into that memory, which bgfx then uploads unchanged. So: the
// first hook notes the record's model for this thread, the second fingerprints
// the first kCoBytes of the vertices just written, and the readback of a cloth
// draw looks its own first bytes up. World-space positions change every frame
// and differ between characters, so a match is exact.
constexpr int kCoSlots = 8192, kCoBytes = 32;
struct CoEntry { uint64_t h; uint32_t model; uint32_t seq; };
CoEntry g_co[kCoSlots];
SRWLOCK g_co_lock = SRWLOCK_INIT;
DWORD g_co_tls = TLS_OUT_OF_INDEXES;
using PddFn = uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
using CoFillFn = uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                              uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
PddFn g_pdd_orig = nullptr; CoFillFn g_cofill_orig = nullptr;
void *g_pdd_target = nullptr, *g_cofill_target = nullptr;
volatile LONG g_co_inflight = 0, g_co_fills = 0, g_co_fills_model = 0;

uint64_t co_hash(const uint8_t* p) {
    uint64_t h = 1469598103934665603ULL;
    for (int i = 0; i < kCoBytes; ++i) { h ^= p[i]; h *= 1099511628211ULL; }
    return h ? h : 1;
}

uint64_t hk_pdd(uint64_t ctx, uint64_t rec, uint64_t state, uint64_t out, uint64_t a5, uint64_t a6) {
    InterlockedIncrement(&g_co_inflight);
    void* prev = TlsGetValue(g_co_tls);
    const uint32_t model = rec ? *reinterpret_cast<const uint32_t*>(rec + 8) : 0xffffffffu;
    // Stored as model + 1 so that "no model" is null.
    TlsSetValue(g_co_tls, model == 0xffffffffu ? nullptr : reinterpret_cast<void*>((uintptr_t)model + 1));
    const uint64_t r = g_pdd_orig(ctx, rec, state, out, a5, a6);
    TlsSetValue(g_co_tls, prev);
    InterlockedDecrement(&g_co_inflight);
    return r;
}

uint64_t hk_cofill(uint64_t n_verts, uint64_t vtx, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7,
                   uint64_t a8, uint64_t a9, uint64_t a10, uint64_t a11, uint64_t a12, uint64_t a13, uint64_t a14) {
    InterlockedIncrement(&g_co_inflight);
    const uint64_t r = g_cofill_orig(n_verts, vtx, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13, a14);
    InterlockedIncrement(&g_co_fills);
    const uintptr_t m = reinterpret_cast<uintptr_t>(TlsGetValue(g_co_tls));
    // At least 4 vertices of 12+ bytes, so kCoBytes are all ours to read.
    if (m && vtx && (uint32_t)n_verts >= 4) {
        InterlockedIncrement(&g_co_fills_model);
        CoEntry e{co_hash(reinterpret_cast<const uint8_t*>(vtx)), (uint32_t)(m - 1), (uint32_t)g_present_seq};
        AcquireSRWLockExclusive(&g_co_lock);
        // 4-way: replace the same hash or the oldest of the four.
        CoEntry* slot = nullptr;
        for (int w = 0; w < 4; ++w) {
            CoEntry& c = g_co[(e.h + w) & (kCoSlots - 1)];
            if (c.h == e.h) { slot = &c; break; }
            if (!slot || (int32_t)(c.seq - slot->seq) < 0) slot = &c;
        }
        *slot = e;
        ReleaseSRWLockExclusive(&g_co_lock);
    }
    InterlockedDecrement(&g_co_inflight);
    return r;
}

int cloth_owner(const uint8_t* v, UINT bytes) {
    if (bytes < (UINT)kCoBytes) return -1;
    const uint64_t h = co_hash(v);
    uint32_t model = 0xffffffffu;
    AcquireSRWLockShared(&g_co_lock);
    for (int w = 0; w < 4; ++w) {
        const CoEntry& c = g_co[(h + w) & (kCoSlots - 1)];
        if (c.h == h) { model = c.model; break; }
    }
    ReleaseSRWLockShared(&g_co_lock);
    if (model == 0xffffffffu) return -1;
    return model == g_lk_model || in_lock_set(model) ? 1 : 0;
}

// Finds ProcessDynDraw (the function calling the one that asserts
// `size == tvb->size`) and, inside it, the fill helper (a call whose target
// looks up a GrDyn and a material: `mov ecx,2; ... call X` and `mov ecx,3; ... call X`).
void hook_cloth_owner() {
    if (!g_grt_target) { log_line("# 4o: no GrTrans hook, so no model lock; cloth owner hooks skipped"); return; }
    Sec text, rdata;
    exe_sections(&text, &rdata);
    const uint8_t* base = reinterpret_cast<const uint8_t*>(GetModuleHandleW(nullptr));
    const uint8_t* str[2];
    if (find_strings(rdata, "size == tvb->size", false, str, 2) != 1) { log_line("# 4o: anchor string missing; no hook"); return; }
    const uint8_t* site = nullptr;
    for (size_t i = 0; i + 7 <= text.n && !site; ++i) {
        const uint8_t* q = text.p + i;
        if (q[0] == 0x48 && q[1] == 0x8D && (q[2] & 0xC7) == 0x05 && rip_target(q, 7) == str[0]) site = q;
    }
    const uint8_t* size_fn = site ? function_start(site) : nullptr;
    if (!size_fn) { log_line("# 4o: assert site not found; no hook"); return; }
    // The helper test, on one call target.
    auto is_helper = [&](const uint8_t* t) {
        if (function_start(t) != t) return false;
        const uint8_t* x[2] = {nullptr, nullptr};
        for (int k = 0; k < 2; ++k) {
            for (int i = 0; i + 5 <= 0x60 && !x[k]; ++i) {
                const uint8_t* q = t + i;
                if (q[0] != 0xB9 || q[1] != 2 + k || q[2] || q[3] || q[4]) continue;
                for (int j = 5; j < 20 && !x[k]; ++j)
                    if (q[j] == 0xE8) x[k] = rip_target(q + j, 5);
            }
        }
        return x[0] && x[0] == x[1];
    };
    const uint8_t *pdd = nullptr, *fill = nullptr;
    int n_pdd = 0, n_fill = 0;
    for (size_t i = 0; i + 5 <= text.n; ++i) {
        const uint8_t* q = text.p + i;
        if (q[0] != 0xE8 || rip_target(q, 5) != size_fn) continue;
        const uint8_t* f = function_start(q);
        if (!f || f == pdd) continue;
        DWORD64 image = 0;
        PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry((DWORD64)f, &image, nullptr);
        const uint8_t* end = rf ? reinterpret_cast<const uint8_t*>(image + rf->EndAddress) : f;
        const uint8_t* h = nullptr; int nh = 0;
        for (const uint8_t* c = f; c + 5 <= end; ++c) {
            if (c[0] != 0xE8) continue;
            const uint8_t* t = rip_target(c, 5);
            if (t < text.p || t >= text.p + text.n || t == h || !is_helper(t)) continue;
            h = t; ++nh;
        }
        if (nh == 1) { pdd = f; fill = h; ++n_pdd; }
        n_fill += nh;
    }
    log_line("# 4o: ProcessDynDraw rva %llx, fill helper rva %llx (%d / %d found); build 2026-11-24 had b9bd60 / ba8970",
             (unsigned long long)(pdd ? pdd - base : 0), (unsigned long long)(fill ? fill - base : 0), n_pdd, n_fill);
    if (n_pdd != 1 || n_fill != 1) { log_line("# 4o: not exactly one of each; no hook"); return; }
    g_co_tls = TlsAlloc();
    if (g_co_tls == TLS_OUT_OF_INDEXES) { log_line("# 4o: no TLS slot; no hook"); return; }
    MH_STATUS st = MH_CreateHook((void*)pdd, (void*)&hk_pdd, (void**)&g_pdd_orig);
    MH_STATUS st2 = st == MH_OK ? MH_CreateHook((void*)fill, (void*)&hk_cofill, (void**)&g_cofill_orig) : st;
    if (st == MH_OK && st2 == MH_OK) {
        // The helper first, so a fill never sees a stale model.
        st2 = MH_EnableHook((void*)fill);
        st = st2 == MH_OK ? MH_EnableHook((void*)pdd) : st2;
    }
    if (st == MH_OK && st2 == MH_OK) {
        g_pdd_target = (void*)pdd; g_cofill_target = (void*)fill; g_co_on = true;
    } else {
        MH_RemoveHook((void*)pdd); MH_RemoveHook((void*)fill);
    }
    log_line("# 4o: cloth owner hooks %s (%s / %s)", g_co_on ? "on" : "FAILED", MH_StatusToString(st), MH_StatusToString(st2));
}


// Finds where the own-character chain starts: the AvTest.cpp commands asserting `avCharacter`
// do `call getter; mov rcx,rax; call reader`. The getter is `lea rax,[rip+X]; ret` (X is
// AvContext); the reader's fallback is `mov rax,[rbx+B]; add rsp,0x20; pop rbx; ret` (B is the
// controlled avatar's field). Every function that does this must give the same answer.
void own_find() {
    Sec text, rdata;
    exe_sections(&text, &rdata);
    const uint8_t* base = reinterpret_cast<const uint8_t*>(GetModuleHandleW(nullptr));
    const uint8_t* str[4];
    const int ns = find_strings(rdata, "avCharacter", false, str, 4);
    static const uint8_t kReader[] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0xD9, 0x48, 0x8B, 0x89};
    static const uint8_t kTail[] = {0x48, 0x83, 0xC4, 0x20, 0x5B, 0xC3};
    uintptr_t ctx = 0; uint32_t field = 0; int hits = 0; bool clash = false;
    for (size_t i = 0; i + 7 <= text.n; ++i) {
        const uint8_t* q = text.p + i;
        if (q[0] != 0x48 || q[1] != 0x8D || (q[2] & 0xC7) != 0x05) continue;
        const uint8_t* t = rip_target(q, 7);
        bool is_str = false;
        for (int k = 0; k < ns && !is_str; ++k) is_str = t == str[k];
        if (!is_str) continue;
        const uint8_t* f = function_start(q);
        if (!f) continue;
        for (int j = 0; j + 13 <= 0x180; ++j) {
            const uint8_t* c = f + j;
            if (c[0] != 0xE8 || c[5] != 0x48 || c[6] != 0x8B || c[7] != 0xC8 || c[8] != 0xE8) continue;
            const uint8_t* g = rip_target(c, 5);
            const uint8_t* r = rip_target(c + 8, 5);
            if (g < text.p || g + 8 > text.p + text.n || r < text.p || r + 0x60 > text.p + text.n) continue;
            if (g[0] != 0x48 || g[1] != 0x8D || g[2] != 0x05 || g[7] != 0xC3) continue;
            if (std::memcmp(r, kReader, sizeof(kReader)) != 0) continue;
            int nf = 0; uint32_t fld = 0;
            for (int k = 0; k + 13 <= 0x60; ++k)
                if (r[k] == 0x48 && r[k + 1] == 0x8B && r[k + 2] == 0x83 && std::memcmp(r + k + 7, kTail, sizeof(kTail)) == 0) {
                    std::memcpy(&fld, r + k + 3, 4); ++nf;
                }
            if (nf != 1) continue;
            const uintptr_t cx = (uintptr_t)rip_target(g, 7);
            if (hits && (cx != ctx || fld != field)) clash = true;
            ctx = cx; field = fld; ++hits;
        }
    }
    log_line("# own: AvContext rva %llx, controlled avatar at +%x (%d calls found, strings %d%s); build 2026-11-24 had 25c3680 / 4b0",
             (unsigned long long)(ctx ? ctx - (uintptr_t)base : 0), field, hits, ns, clash ? ", they DISAGREE" : "");
    if (!hits || clash) { log_line("# own: the game's record of your character was not found; outlining nothing"); return; }
    g_own_ctx = ctx; g_own_field = field; g_own_on = true;
}

void unhook_cloth_owner() {
    if (!g_co_on) return;
    g_co_on = false;
    MH_DisableHook(g_pdd_target); MH_DisableHook(g_cofill_target);
    MH_RemoveHook(g_pdd_target); MH_RemoveHook(g_cofill_target);
    for (int k = 0; k < 200 && g_co_inflight; ++k) Sleep(1);
    g_pdd_target = g_cofill_target = nullptr;
}

bool is_mine(uint64_t key) {
    for (int i = 0; i < g_n_mine; ++i)
        if (g_mine[i].key == key) return true;
    return false;
}

// Runs after the game's own draw. `instanced` picks which original to replay
// through.
void after_draw(ID3D11DeviceContext* ctx, bool instanced, UINT count,
                UINT instances, UINT start, INT base, UINT start_inst) {
    if (ctx != g_ctx) { ++g_other_draws; return; }
    if (g_in_hook) return;
    ++g_draws;
    if (!stage_ok(3)) return;
    if (!g_ready || !g_outline || count < kMinIndices || instances != 1) return;
    if (GetTickCount64() - g_frame_ms > 250) return;
    g_in_hook = true;

    UINT n_vp = 1;
    D3D11_VIEWPORT vp{};
    ctx->RSGetViewports(&n_vp, &vp);

    ID3D11RenderTargetView* rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* dsv = nullptr;
    ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, &dsv);

    // The main scene pass: colour + depth bound, viewport shaped like the
    // backbuffer and at least half its size (covers reduced render scale).
    bool scene = n_vp >= 1 && rtvs[0] && dsv &&
                 vp.Width >= g_bb_w * 0.5f && vp.Height > 1.0f && g_bb_h > 1.0f;
    if (scene) {
        const float a = vp.Width / vp.Height, b = g_bb_w / g_bb_h;
        if (std::fabs(a - b) > 0.02f * b) scene = false;
    }

    // Probe 3b/3c result: only geometry that writes depth. Sprites, particles
    // and glows do not, and they fill the whole cylinder.
    // Zoomed in, the hair's soft cards and the cape's outer edge are drawn
    // without depth writes. Such a draw is kept only if it is skinned and its
    // model is ours.
    bool nozw = false;
    if (scene) {
        ID3D11DepthStencilState* dss = nullptr;
        UINT ref = 0;
        ctx->OMGetDepthStencilState(&dss, &ref);
        if (dss) {
            D3D11_DEPTH_STENCIL_DESC dd{};
            dss->GetDesc(&dd);
            dss->Release();
            if (!dd.DepthEnable || dd.DepthWriteMask != D3D11_DEPTH_WRITE_MASK_ALL) {
                nozw = true;
                if (!(g_use_tf && g_body_only && g_lock_on && g_grt_target && g_use_model)) {
                    scene = false; ++g_skipped_blend;
                }
            }
        }
    }

    if (scene) {
        ++g_replayed;   // candidates this frame
        ID3D11VertexShader* vs = nullptr;
        ID3D11PixelShader* old_ps = nullptr;
        ID3D11Buffer* ib = nullptr;
        DXGI_FORMAT ib_fmt = DXGI_FORMAT_UNKNOWN;
        UINT ib_off = 0;
        ctx->VSGetShader(&vs, nullptr, nullptr);
        ctx->PSGetShader(&old_ps, nullptr, nullptr);
        ctx->IAGetIndexBuffer(&ib, &ib_fmt, &ib_off);
        uint64_t key = mix(0, (uint64_t)(uintptr_t)vs);
        key = mix(key, (uint64_t)(uintptr_t)old_ps);
        key = mix(key, (uint64_t)(uintptr_t)ib);
        key = mix(key, ((uint64_t)count << 32) | start);
        key = mix(key, ((uint64_t)(uint32_t)base << 32) | ib_off);
        uint64_t mk = mix(1, (uint64_t)(uintptr_t)ib);
        mk = mix(mk, ((uint64_t)count << 32) | start);
        mk = mix(mk, ((uint64_t)(uint32_t)base << 32) | ib_off);
        if (vs) vs->Release();           // identity only
        if (ib) ib->Release();

        // A draw that carries a world transform is judged by where that
        // transform is: instant for newly spawned pieces, and it rejects other
        // characters that merely overlap the cylinder. Draws with no
        // recognisable transform fall back to the learned set.
        //
        // Body only (3i): body and armour are skinned (16 KB bone-palette
        // buffer) and every one logged carried a transform; weapons are rigid
        // and some carry none. So take skinned pieces near the avatar and
        // nothing else: no learned set, no sample frames.
        const bool body_only = g_use_tf && g_body_only;
        const bool lock_mode = body_only && g_lock_on;
        bool accept = !body_only && is_mine(key);
        bool want_sample = !body_only;
        bool known_notf = false;   // a learned piece without a transform
        bool tight = false;   // piece with no transform: clip its mask close to the avatar
        bool roomy = false;   // piece with no transform, only copy on screen: wide clip
        bool sure = false;    // identified by its own position or as the only copy: no mask clip
        float grt_d = -1.0f; bool grt_skin = false;
        // Drawn only on the game's word: the draw's model is in the lock's set, or the game
        // named a set model as this cloth's owner. The mesh learning still runs, to vote for
        // the body and to sample, but never draws on its own.
        bool proven = false;
        if (nozw) {
            accept = false; want_sample = false;
            bool skinned = false;
            const float d = transform_distance(ctx, &skinned);
            if (skinned && d >= 0.0f && d <= 3.0f) {
                g_cur_zw0 = true;
                const int v = grt_note_draw(ctx, false, d, mk, count, true);
                g_cur_zw0 = false;
                if (v > 0) { accept = true; sure = true; proven = true; }
                grt_d = d; grt_skin = true;
            }
            if (!accept) ++g_skipped_blend;
        } else if (g_use_tf) {
            bool skinned = false;
            const float d = transform_distance(ctx, &skinned);
            grt_d = d; grt_skin = skinned;
            if (d >= 0.0f) {
                ++g_tf_found;
                const bool kind_ok = skinned || g_rigid;
                accept = d <= g_tf_radius && (kind_ok || !body_only);
                if (lock_mode && kind_ok) {
                    LockedMesh* lm = find_lock(mk);
                    if (lm && !lm->notf) {
                        // Probe 3l: nearest instance wins. The scene is drawn
                        // in two passes, all of pass 1 first. Pass 1 only
                        // measures; pass 2 masks the instance that was nearest.
                        // Skinned pieces only: a rigid prop's buffer can hold
                        // a position near us that is not the prop's own.
                        sure = skinned;
                        if (!lm->k1) lm->k1 = key;
                        if (key == lm->k1) {
                            const int i1 = lm->n1;
                            if (d < lm->cur) { lm->cur = d; lm->best_i = lm->n1; }
                            ++lm->n1;
                            // A mesh with a single copy last frame is masked here
                            // too: its second-pass draw is not there every frame
                            // (capes while running), and waiting for it flickers.
                            // Several copies (someone else wears the same piece):
                            // take the one about as near as ours was last frame.
                            // Distances in this pass are steady frame to frame,
                            // unlike the draw order between the two passes, which
                            // made a shared cape vanish in groups.
                            (void)i1;
                            accept = d <= g_lock_radius &&
                                     (!g_nearest || lm->prev_n1 <= 1 || d <= lm->prev + 0.3f);
                            if (d > g_lock_radius) {
                                ++g_rej_range;
                                if (g_diag_lines < 300) { ++g_diag_lines;
                                    log_line("# 3p out of range: mesh %016llx idx %u d %.2f pass 1 (copy %d)",
                                             (unsigned long long)mk, count, d, lm->n1); }
                            }
                        } else {
                            lm->had2 = true;
                            // Probe 3m: pass 2's transforms are not the same numbers
                            // as pass 1's while moving, so distances cannot be
                            // compared across passes. One copy: take it. Several:
                            // take the one in the same position in the draw order.
                            const int i2 = lm->n2++;
                            // With several copies the first pass has already
                            // picked ours; nothing is added here.
                            // A copy drawn with other shaders or textures lands here
                            // too (another charr with the same eyes or face): it is
                            // ours only if it is about as near as our first-pass copy.
                            accept = d <= g_lock_radius && (!g_nearest || lm->n1 <= 1) &&
                                     (lm->n1 == 0 || d <= lm->cur + kPass2Slack);
                            if (!accept) {
                                ++g_p2_rej;
                                if (d > g_lock_radius) ++g_rej_range; else ++g_rej_order;
                                if (g_diag_lines < 300) { ++g_diag_lines;
                                    log_line("# 3p rejected: mesh %016llx idx %u d %.2f pass 2 copy %d of pass-1 %d, nearest was %d at %.2f",
                                             (unsigned long long)mk, count, d, i2, lm->n1, lm->best_i, lm->cur); }
                            }
                        }
                    } else if (!lm) {
                        if (d > kForeignDist) { if (g_n_far < kMaxFar) g_far[g_n_far++] = mk; }
                        else { g_close.add(mk); g_far_streak.reset(mk); }
                        const bool foreign = g_foreign.has(mk);
                        if (foreign) {
                            accept = false;
                            if (d <= g_ring_radius) ++g_foreign_near;
                        } else if (d <= g_ring_radius) {
                            const bool inside = d <= g_tf_radius;
                            note_seen(mk, d, inside);
                            const bool ours = stays_with_us(mk, inside);
                            if (inside || ours) {
                                bool have = false;
                                for (int i = 0; i < g_n_pend; ++i) if (g_pend[i] == mk) { have = true; break; }
                                if (!have && g_n_pend < kMaxPend) g_pend[g_n_pend++] = mk;
                                if (ours) accept = true;
                            } else {
                                ++g_ring;
                            }
                        }
                        if (g_n_lock > 0) accept = false;
                    }
                }
                if (accept) ++g_tf_near;
            } else if (lock_mode) {
                // No readable transform (some head pieces): known ones are
                // drawn, clipped by the mask cylinder; unknown ones are counted
                // against the cylinder on sample frames.
                LockedMesh* lm = find_lock(mk);
                accept = lm != nullptr;
                // Count this mesh's copies per frame. The tight clip is only
                // needed when someone else is drawing the same mesh; applied to
                // our only copy it cuts off a cape streaming out behind us.
                if (lm && lm->notf) {
                    if (!lm->k1) lm->k1 = key;
                    if (key == lm->k1) ++lm->n1;
                }
                tight = lm && lm->notf && (lm->prev_n1 > 1 || lm->n1 > 1);
                // The only copy on screen is not proof it is ours: a banner or
                // prop learned by mistake has single copies far away too. Give
                // it room for a streaming cape, but keep it near the avatar.
                roomy = lm && lm->notf && !tight;
                // Known pieces of this kind keep being sampled: one that is on
                // screen but nowhere inside our cylinder belongs to someone else.
                want_sample = !lm || lm->notf;
                known_notf = lm && lm->notf;
                // A known mesh whose transform could not be read this time is
                // still drawn; the mask cylinder keeps distant copies out.
                if (lm && !lm->notf) ++g_lost_tf;
            }
        }
        // Rigid draws near us too: a back item is set up next to the body and
        // never appears among the skinned draws.
        if (!nozw && (grt_skin || (grt_d >= 0.0f && grt_d <= 3.0f))) {
            // A draw whose model is ours is drawn even if its mesh was never
            // learned (a swapped weapon, a cape in a crowd); one whose model
            // sits away from our body is not, whatever the cylinder said.
            const int v = grt_note_draw(ctx, accept, grt_d, mk, count, grt_skin);
            // Our body's draw: the cloth mesh drawn just before it is our cape.
            if (v > 0 && g_grt_last_model == g_lk_model) {
                for (int i = 0; i < g_cloth_n_recent; ++i) {
                    const long long gap = (long long)g_draws - g_cloth_recent[i].draw;
                    if (gap < 0 || gap > kClothBodyGap) continue;
                    // only meshes already measured: don't evict entries for unknown draws
                    if (ClothSeen* ce = cloth_seen(g_cloth_recent[i].ck, false)) ce->body_adj = g_hook_frames;
                    if (gap > g_cloth_gap_max) g_cloth_gap_max = gap;
                }
                g_cloth_n_recent = 0;
                g_body_last_draw = g_draws;
            }
            if (v > 0) proven = true;
        }
        // Cloth (capes) carries neither a transform nor bones.
        if (!proven && g_grt_target && !nozw && !grt_skin) {
            if (cloth_check(ctx, count, start, base) > 0) proven = true;
        }
        if (accept && !proven) ++g_guess_only;
        if (proven) { ++g_proven; sure = true; }
        accept = proven;
        const bool mine = accept && ensure_mask(rtvs[0]);
        const bool sample = want_sample && g_sampling && g_n_samp < kMaxSample && g_ps_count &&
                            ensure_count_depth(rtvs[0]);
        if (mine || sample) {
            ID3D11Buffer*     old_cb = nullptr;
            ID3D11BlendState* old_bs = nullptr;
            FLOAT old_factor[4] = {0, 0, 0, 0};
            UINT  old_mask = 0xffffffff;
            ctx->PSGetConstantBuffers(kCbSlot, 1, &old_cb);
            ctx->OMGetBlendState(&old_bs, old_factor, &old_mask);

            const float white[3] = {1.0f, 1.0f, 1.0f};
            upload_params(ctx, vp, white);
            const FLOAT factor[4] = {0, 0, 0, 0};
            ctx->PSSetConstantBuffers(kCbSlot, 1, &g_cb);

            if (sample) {
                // Two colourless passes against a private depth buffer: every
                // rasterised pixel, then only the pixels inside the cylinder.
                Sample& sm = g_samp[g_n_samp];
                D3D11_QUERY_DESC qd{D3D11_QUERY_OCCLUSION, 0};
                if (!sm.q_in)  g_dev->CreateQuery(&qd, &sm.q_in);
                if (!sm.q_all) g_dev->CreateQuery(&qd, &sm.q_all);
                if (sm.q_in && sm.q_all) {
                    if (!g_count_cleared) {
                        ctx->ClearDepthStencilView(g_count_dsv, D3D11_CLEAR_DEPTH, 1.0f, 0);
                        g_count_cleared = true;
                    }
                    ID3D11DepthStencilState* old_ds = nullptr;
                    UINT old_ref = 0;
                    ctx->OMGetDepthStencilState(&old_ds, &old_ref);

                    ctx->OMSetRenderTargets(1, &rtvs[0], g_count_dsv);
                    ctx->PSSetShader(g_ps_count, nullptr, 0);
                    ctx->OMSetBlendState(g_blend_none, factor, 0xffffffff);

                    // A piece already learned is only being checked for having
                    // walked off with someone else. Use a wide cylinder for that:
                    // a charr's head and tail sit outside the learning one.
                    if (known_notf) upload_params(ctx, vp, white, kDropGrow);
                    ctx->OMSetDepthStencilState(g_ds_always, 0);
                    ctx->Begin(sm.q_all);
                    if (instanced) vt_of(ctx).dii(ctx, count, 1, start, base, start_inst);
                    else           vt_of(ctx).di(ctx, count, start, base);
                    ctx->End(sm.q_all);

                    ctx->OMSetDepthStencilState(g_ds_less, 0);
                    ctx->Begin(sm.q_in);
                    if (instanced) vt_of(ctx).dii(ctx, count, 1, start, base, start_inst);
                    else           vt_of(ctx).di(ctx, count, start, base);
                    ctx->End(sm.q_in);

                    ctx->OMSetDepthStencilState(old_ds, old_ref);
                    if (old_ds) old_ds->Release();
                    sm.key = key; sm.count = count;
                    sm.mk = mk;
                    ++g_n_samp;
                }
            }
            if (mine && g_detail && g_detail_rows < 400) log_detail(ctx, count, start, base, key);
            if (mine) {
                // Mask only, no depth view: occluded parts are drawn too, which
                // is what makes the outline show through other things. The
                // cylinder test still applies, so someone else wearing the
                // same piece elsewhere on screen is not included.
                // Probe 3e result: clipping the mask to the learning cylinder
                // cut the outline through capes and weapons. The mask uses a
                // roomier cylinder so a whole piece survives.
                // A piece already picked out as ours gets a wide clip (the normal
                // one cut long capes in half), but never none at all: with no
                // clip, wrongly learned props lit up across the whole map.
                upload_params(ctx, vp, white, tight ? 0.2f : (sure || roomy) ? 4.0f : g_margin);
                ctx->OMSetRenderTargets(1, &g_mask_rtv, nullptr);
                ctx->OMSetBlendState(nullptr, factor, 0xffffffff);
                ctx->PSSetShader(g_ps, nullptr, 0);
                // No culling: the game draws nearly all of a character with
                // back faces culled, and seen from behind the hair strands and
                // the inside of a cape are back faces, so they never reached
                // the mask and the outline had holes there.
                ID3D11RasterizerState* game_rs = nullptr;
                ctx->RSGetState(&game_rs);
                ctx->RSSetState(g_rs_plain);
                if (instanced) vt_of(ctx).dii(ctx, count, 1, start, base, start_inst);
                else           vt_of(ctx).di(ctx, count, start, base);
                ctx->RSSetState(game_rs);
                if (game_rs) game_rs->Release();
                g_mask_vp_w = vp.Width; g_mask_vp_h = vp.Height;
                ++g_masked;
                ++g_mask_n;
            }

            ctx->PSSetConstantBuffers(kCbSlot, 1, &old_cb);
            ctx->PSSetShader(old_ps, nullptr, 0);
            ctx->OMSetBlendState(old_bs, old_factor, old_mask);
            ctx->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, dsv);
            if (old_cb) old_cb->Release();
            if (old_bs) old_bs->Release();
        }
        if (old_ps) old_ps->Release();
    }

    for (auto* r : rtvs) if (r) r->Release();
    if (dsv) dsv->Release();
    g_in_hook = false;
}

// Draws the outline onto the backbuffer from the mask, then clears the mask.
// Runs at Present time from the imgui callback; every piece of state it
// touches is put back.
void composite() {
    if (!g_mask_rtv) return;
    ID3D11DeviceContext* ctx = g_ctx;
    const FLOAT zero[4] = {0, 0, 0, 0};
    const int n = g_mask_n;
    g_mask_n = 0;
    if (!g_outline || !g_sc || !g_vs_full || !g_ps_edge || !g_rs_plain) {
        ctx->ClearRenderTargetView(g_mask_rtv, zero);
        g_hold_n = 0; g_hold_age = 0;
        return;
    }
    // Fewer pieces than the held frame had: merge the held copy in, for a few
    // frames at most (a piece really gone, a mount, a gear change).
    // Only when most of the mask is missing. In WvW one piece fewer happened in
    // half the frames, and merging a copy up to 4 frames old each time drew the
    // outline behind the character whenever it or the camera moved.
    const bool use_hold = n * 2 < g_hold_n && g_hold_age < kHoldFrames && g_hold_tex;
    if (use_hold) {
        ++g_hold_age; ++g_held_frames;
        if (n == 0) ++g_empty_frames;
    } else {
        if (n > 0 && g_hold_tex) ctx->CopyResource(g_hold_tex, g_mask_tex);
        g_hold_n = n; g_hold_age = 0;
        if (n == 0) {
            if (g_n_lock > 0) ++g_empty_frames;
            ctx->ClearRenderTargetView(g_mask_rtv, zero);
            return;
        }
    }
    ID3D11Texture2D* bb = nullptr;
    if (FAILED(g_sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb)) || !bb) return;
    D3D11_TEXTURE2D_DESC bd{};
    bb->GetDesc(&bd);
    ID3D11RenderTargetView* bb_rtv = nullptr;
    g_dev->CreateRenderTargetView(bb, nullptr, &bb_rtv);
    bb->Release();
    if (!bb_rtv) return;

    g_in_hook = true;
    ID3D11RenderTargetView* o_rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* o_dsv = nullptr;
    ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, o_rtvs, &o_dsv);
    UINT o_nvp = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    D3D11_VIEWPORT o_vps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
    ctx->RSGetViewports(&o_nvp, o_vps);
    ID3D11RasterizerState* o_rs = nullptr;        ctx->RSGetState(&o_rs);
    ID3D11BlendState* o_bs = nullptr; FLOAT o_bf[4]; UINT o_bm = 0;
    ctx->OMGetBlendState(&o_bs, o_bf, &o_bm);
    ID3D11DepthStencilState* o_ds = nullptr; UINT o_ref = 0;
    ctx->OMGetDepthStencilState(&o_ds, &o_ref);
    ID3D11InputLayout* o_il = nullptr;            ctx->IAGetInputLayout(&o_il);
    D3D11_PRIMITIVE_TOPOLOGY o_topo;              ctx->IAGetPrimitiveTopology(&o_topo);
    ID3D11VertexShader* o_vs = nullptr;           ctx->VSGetShader(&o_vs, nullptr, nullptr);
    ID3D11PixelShader* o_ps = nullptr;            ctx->PSGetShader(&o_ps, nullptr, nullptr);
    ID3D11GeometryShader* o_gs = nullptr;         ctx->GSGetShader(&o_gs, nullptr, nullptr);
    ID3D11ShaderResourceView* o_srv[2] = {};      ctx->PSGetShaderResources(0, 2, o_srv);
    ID3D11Buffer* o_cb = nullptr;                 ctx->PSGetConstantBuffers(kCbSlot, 1, &o_cb);

    Params p{};
    p.misc[0] = use_hold ? 1.0f : 0.0f;
    p.vp[0] = g_mask_vp_w / (float)bd.Width;
    p.vp[1] = g_mask_vp_h / (float)bd.Height;
    p.misc[2] = g_thickness * p.vp[1];
    p.misc[3] = g_fill;
    p.color[0] = g_rgb[0]; p.color[1] = g_rgb[1]; p.color[2] = g_rgb[2]; p.color[3] = 1.0f;
    p.fill_color[0] = g_fill_rgb[0]; p.fill_color[1] = g_fill_rgb[1];
    p.fill_color[2] = g_fill_rgb[2]; p.fill_color[3] = 1.0f;
    ctx->UpdateSubresource(g_cb, 0, nullptr, &p, 0, 0);

    D3D11_VIEWPORT vp{0.0f, 0.0f, (float)bd.Width, (float)bd.Height, 0.0f, 1.0f};
    const FLOAT factor[4] = {0, 0, 0, 0};
    ctx->OMSetRenderTargets(1, &bb_rtv, nullptr);
    ctx->RSSetViewports(1, &vp);
    ctx->RSSetState(g_rs_plain);
    ctx->OMSetBlendState(g_blend, factor, 0xffffffff);
    ctx->OMSetDepthStencilState(g_ds_always, 0);
    ctx->IASetInputLayout(nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(g_vs_full, nullptr, 0);
    ctx->GSSetShader(nullptr, nullptr, 0);
    ctx->PSSetShader(g_ps_edge, nullptr, 0);
    ID3D11ShaderResourceView* srvs[2] = {g_mask_srv, g_hold_srv};
    ctx->PSSetShaderResources(0, 2, srvs);
    ctx->PSSetConstantBuffers(kCbSlot, 1, &g_cb);
    ctx->Draw(3, 0);

    ctx->PSSetShaderResources(0, 2, o_srv);
    ctx->PSSetConstantBuffers(kCbSlot, 1, &o_cb);
    ctx->PSSetShader(o_ps, nullptr, 0);
    ctx->GSSetShader(o_gs, nullptr, 0);
    ctx->VSSetShader(o_vs, nullptr, 0);
    ctx->IASetPrimitiveTopology(o_topo);
    ctx->IASetInputLayout(o_il);
    ctx->OMSetDepthStencilState(o_ds, o_ref);
    ctx->OMSetBlendState(o_bs, o_bf, o_bm);
    ctx->RSSetState(o_rs);
    ctx->RSSetViewports(o_nvp, o_vps);
    ctx->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, o_rtvs, o_dsv);
    ctx->ClearRenderTargetView(g_mask_rtv, zero);

    for (auto* r : o_rtvs) if (r) r->Release();
    if (o_dsv) o_dsv->Release();
    if (o_rs) o_rs->Release();
    if (o_bs) o_bs->Release();
    if (o_ds) o_ds->Release();
    if (o_il) o_il->Release();
    if (o_vs) o_vs->Release();
    if (o_ps) o_ps->Release();
    if (o_gs) o_gs->Release();
    for (auto* v : o_srv) if (v) v->Release();
    if (o_cb) o_cb->Release();
    bb_rtv->Release();
    g_in_hook = false;
}

// Reads a finished sample frame and updates the learned set.
void read_samples() {
    for (int i = 0; i < g_n_mine; ++i) --g_mine[i].ttl;
    int qualified = 0;
    for (int i = 0; i < g_n_lock; ++i) { g_lock[i].s_seen = false; g_lock[i].s_in = false; }
    for (int i = 0; i < g_n_samp; ++i) {
        Sample& sm = g_samp[i];
        UINT64 in = 0, all = 0;
        if (g_ctx->GetData(sm.q_in, &in, sizeof(in), 0) != S_OK) continue;
        if (g_ctx->GetData(sm.q_all, &all, sizeof(all), 0) != S_OK) continue;
        if (LockedMesh* lm = find_lock(sm.mk)) {
            // Any copy with a real share of its pixels inside counts as ours.
            if (lm->notf && all >= 8) { lm->s_seen = true; if (in >= 8 && in * 50 >= all) lm->s_in = true; }
            continue;
        }
        if (all < 8 || (double)in < 0.01 * g_learn_pct * (double)all) continue;
        ++qualified;
        int j = 0;
        for (; j < g_n_mine; ++j) if (g_mine[j].key == sm.key) break;
        if (j == g_n_mine) {
            if (g_n_mine == kMaxMine) continue;
            ++g_n_mine;
        }
        g_mine[j] = {sm.key, kMineTtl, sm.count, sm.mk};
    }
    for (int i = 0; i < g_n_mine;) {
        if (g_mine[i].ttl <= 0) g_mine[i] = g_mine[--g_n_mine];
        else ++i;
    }
    // A learned piece without a transform that was drawn three samples running
    // (about a second) with nothing inside our cylinder was never ours: it
    // belonged to someone who stood on our spot and has walked off. Drop it and
    // remember it as theirs. Not while mounted: the rider sits off the spot.
    for (int i = 0; i < g_n_lock;) {
        LockedMesh& l = g_lock[i];
        if (!l.notf || !l.s_seen || g_mounted || g_settle > 0) { l.out_n = 0; ++i; continue; }
        if (l.s_in) { l.out_n = 0; ++i; continue; }
        if (++l.out_n < 3) { ++i; continue; }
        g_foreign.add(l.mk); ++g_demoted;
        log_line("# dropped piece %016llx: outside the cylinder", (unsigned long long)l.mk);
        g_lock[i] = g_lock[--g_n_lock];
    }
    g_last_sampled = g_n_samp; g_last_qualified = qualified;
    g_n_samp = 0;
}

void STDMETHODCALLTYPE hk_DrawIndexed(ID3D11DeviceContext* ctx, UINT index_count,
                                      UINT start, INT base) {
    vt_of(ctx).di(ctx, index_count, start, base);
    after_draw(ctx, false, index_count, 1, start, base, 0);
}

void STDMETHODCALLTYPE hk_DrawIndexedInstanced(ID3D11DeviceContext* ctx,
                                               UINT ipi, UINT instances,
                                               UINT start, INT base, UINT start_inst) {
    vt_of(ctx).dii(ctx, ipi, instances, start, base, start_inst);
    after_draw(ctx, true, ipi, instances, start, base, start_inst);
}

bool write_slot(void** vt, int slot, void* fn) {
    DWORD old = 0;
    if (!VirtualProtect(&vt[slot], sizeof(void*), PAGE_READWRITE, &old)) return false;
    vt[slot] = fn;
    VirtualProtect(&vt[slot], sizeof(void*), old, &old);
    return true;
}

// Puts our five hooks into one vtable, remembering what was there. Returns how
// many slots had to be written, or -1 if the table is full or protected.
int hook_vtable(void** vt) {
    VtHook* h = nullptr;
    for (int i = 0; i < g_n_vt; ++i) if (g_vts[i].vt == vt) { h = &g_vts[i]; break; }
    if (!h) {
        if (g_n_vt >= kMaxVt) return -1;
        h = &g_vts[g_n_vt]; *h = VtHook{}; h->vt = vt;
    }
    struct { int slot; void* fn; void** saved; } slots[] = {
        {kDrawIndexedSlot,          (void*)&hk_DrawIndexed,          (void**)&h->di},
        {kDrawIndexedInstancedSlot, (void*)&hk_DrawIndexedInstanced, (void**)&h->dii},
        {kMapSlot,                  (void*)&hk_Map,                  (void**)&h->map},
        {kUnmapSlot,                (void*)&hk_Unmap,                (void**)&h->unmap},
        {kUpdateSubresourceSlot,    (void*)&hk_UpdateSubresource,    (void**)&h->upd},
    };
    // A slot holding a function that is hooked inline is not hooked a second
    // time here (our hook would call the function, which jumps back into our
    // hook): its original is the inline trampoline.
    auto inline_tramp = [&](void* cur) -> void* {
        if (!g_inline) return nullptr;
        for (int k = 0; k < 3; ++k) if (cur == g_inl_target[k]) return g_inl_tramp[k];
        return nullptr;
    };
    // Originals first, so a hook reached mid-way always has one to call.
    for (auto& sl : slots) {
        if (vt[sl.slot] == sl.fn) continue;
        void* t = inline_tramp(vt[sl.slot]);
        *sl.saved = t ? t : vt[sl.slot];
    }
    if (h == &g_vts[g_n_vt]) ++g_n_vt;
    int n = 0;
    for (auto& sl : slots) {
        if (vt[sl.slot] == sl.fn || inline_tramp(vt[sl.slot])) continue;
        if (!write_slot(vt, sl.slot, sl.fn)) return -1;
        ++n;
    }
    return n;
}

const char* module_of(void* addr) {
    static char path[MAX_PATH];
    HMODULE m = nullptr;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCSTR)addr, &m) || !m || !GetModuleFileNameA(m, path, sizeof(path)))
        return "?";
    const char* b = std::strrchr(path, '\\');
    return b ? b + 1 : path;
}

// Switches DrawIndexed, DrawIndexedInstanced and UpdateSubresource from vtable
// hooks to inline hooks on the functions the first vtable originally held.
bool go_inline(const char* why) {
    if (g_inline || g_inline_failed || g_n_vt == 0) return g_inline;
    static const int kSl[3] = {kDrawIndexedSlot, kDrawIndexedInstancedSlot, kUpdateSubresourceSlot};
    void* const hooks[3] = {(void*)&hk_DrawIndexed, (void*)&hk_DrawIndexedInstanced,
                            (void*)&hk_UpdateSubresource};
    void* const targets[3] = {(void*)g_vts[0].di, (void*)g_vts[0].dii, (void*)g_vts[0].upd};
    const MH_STATUS init = MH_Initialize();
    if (init != MH_OK && init != MH_ERROR_ALREADY_INITIALIZED) {
        g_inline_failed = true;
        log_line("# inline hooks: MinHook init failed (%s)", MH_StatusToString(init));
        return false;
    }
    void* tramp[3] = {};
    for (int k = 0; k < 3; ++k) {
        const MH_STATUS st = MH_CreateHook(targets[k], hooks[k], &tramp[k]);
        if (st != MH_OK) {
            g_inline_failed = true;
            log_line("# inline hooks: could not hook %p in %s (%s)", targets[k], module_of(targets[k]),
                     MH_StatusToString(st));
            for (int m = 0; m < k; ++m) MH_RemoveHook(targets[m]);
            return false;
        }
    }
    // Before the jumps go live: every vtable entry that still holds our hook
    // gets the function back, and every saved original that is one of the
    // functions becomes its trampoline. Otherwise hook -> function -> hook.
    for (int k = 0; k < 3; ++k) { g_inl_target[k] = targets[k]; g_inl_tramp[k] = tramp[k]; }
    for (int i = 0; i < g_n_vt; ++i) {
        VtHook& h = g_vts[i];
        void** saved[3] = {(void**)&h.di, (void**)&h.dii, (void**)&h.upd};
        for (int k = 0; k < 3; ++k) {
            if (*saved[k] != targets[k]) continue;
            if (h.vt[kSl[k]] == hooks[k]) write_slot(h.vt, kSl[k], targets[k]);
            *saved[k] = tramp[k];
        }
    }
    g_orig = g_vts[0].di; g_orig_dii = g_vts[0].dii; g_orig_update = g_vts[0].upd;
    g_inline = true; g_inl_frames = 0;
    log_line("# inline hooks: about to patch %p, %p, %p in %s (%s)", targets[0], targets[1], targets[2],
             module_of(targets[0]), why);
    for (int k = 0; k < 3; ++k) {
        const MH_STATUS st = MH_EnableHook(targets[k]);
        if (st != MH_OK) log_line("# inline hooks: enabling %p failed (%s)", targets[k], MH_StatusToString(st));
    }
    log_line(kStageFrames > 0 ? "# inline hooks on, step 1 of 3: calls are only passed on" : "# inline hooks on");
    return true;
}

// Once a frame: the context may have moved to another vtable, or something may
// have written over our slots. A new vtable is hooked. If the runtime itself
// put its functions back, switch to inline hooks; anything else is logged.
void ensure_hooks() {
    if (!g_ctx || g_n_vt == 0) return;
    void** cur = *reinterpret_cast<void***>(g_ctx);
    bool known = false;
    for (int i = 0; i < g_n_vt; ++i) if (g_vts[i].vt == cur) known = true;
    if (!known) {
        const int n = hook_vtable(cur);
        if (g_vt_logs < 40) { ++g_vt_logs;
            log_line("# context vtable changed to %p: hooked %d slots, %d vtables known", (void*)cur, n, g_n_vt); }
    }
    // A slot someone else wrote over is reported, not taken back: if their hook
    // calls ours and ours is made to call theirs, the two recurse until the
    // stack runs out, and two addons each restoring their own hook never settle.
    static const int kSlots[] = {kDrawIndexedSlot, kDrawIndexedInstancedSlot, kMapSlot, kUnmapSlot,
                                 kUpdateSubresourceSlot};
    static void* const kFns[] = {(void*)&hk_DrawIndexed, (void*)&hk_DrawIndexedInstanced, (void*)&hk_Map,
                                 (void*)&hk_Unmap, (void*)&hk_UpdateSubresource};
    int lost = 0;
    bool restored = false;   // the runtime put its own function back in a draw/update slot
    for (int i = 0; i < g_n_vt; ++i) {
        const VtHook& h = g_vts[i];
        void* const orig[5] = {(void*)h.di, (void*)h.dii, (void*)h.map, (void*)h.unmap, (void*)h.upd};
        for (int k = 0; k < 5; ++k) {
            void* now = h.vt[kSlots[k]];
            if (now == kFns[k]) continue;
            if (g_inline && k != 2 && k != 3) {
                bool ours = false;
                for (int t = 0; t < 3; ++t) if (now == g_inl_target[t]) ours = true;
                if (ours) continue;   // reached through the inline hook
            }
            ++lost;
            if (!g_inline && k != 2 && k != 3 && now == orig[k]) restored = true;
            if (g_vt_logs < 40) { ++g_vt_logs;
                log_line("# hook slot %d on vtable %p now holds %p in %s (not ours, left alone)",
                         kSlots[k], (void*)h.vt, now, module_of(now)); }
        }
    }
    g_rehooked = lost;
    ++g_hook_frames;
    if (g_inline) {
        ++g_inl_frames;
        if (kStageFrames > 0 && g_inl_frames == kStageFrames) log_line("# inline hooks, step 2 of 3: reading constant buffers (%d draws last frame)", g_draws);
        if (kStageFrames > 0 && g_inl_frames == 2 * kStageFrames) log_line("# inline hooks, step 3 of 3: outline on");
    }
    if (restored) {
        if (g_lost_frames++ == 0)
            log_line("# the runtime restored its own draw functions; inline hooks in %d frames", kInlineWait);
        if (g_hook_frames >= kInlineWait) go_inline("the runtime restored its own functions");
    } else g_lost_frames = 0;
}

// Compiles the pixel shader and creates the buffer and blend state. Any
// failure is logged and leaves g_ready false: the hooks then pass through.
bool create_resources() {
    HMODULE comp = LoadLibraryA("d3dcompiler_47.dll");
    if (!comp) comp = LoadLibraryA("d3dcompiler_43.dll");
    if (!comp) { log_line("# no d3dcompiler dll could be loaded (err %lu)", GetLastError()); return false; }
    auto compile = reinterpret_cast<D3DCompile_t>(
        reinterpret_cast<void*>(GetProcAddress(comp, "D3DCompile")));
    if (!compile) { log_line("# D3DCompile export not found"); return false; }

    auto make_ps = [&](const char* entry, ID3D11PixelShader** out) -> bool {
        ID3D10Blob* code = nullptr;
        ID3D10Blob* err  = nullptr;
        HRESULT chr = compile(kPixelShader, sizeof(kPixelShader) - 1, "probe3_ps", nullptr,
                              nullptr, entry, "ps_4_0", 0, 0, &code, &err);
        if (FAILED(chr) || !code) {
            log_line("# shader %s compile failed hr=0x%08lx: %s", entry, (unsigned long)chr,
                     err ? (const char*)err->GetBufferPointer() : "(no message)");
            if (err) err->Release();
            if (code) code->Release();
            return false;
        }
        if (err) err->Release();
        chr = g_dev->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(),
                                       nullptr, out);
        code->Release();
        if (FAILED(chr)) {
            log_line("# CreatePixelShader %s failed hr=0x%08lx", entry, (unsigned long)chr);
            return false;
        }
        return true;
    };
    if (!make_ps("main", &g_ps)) return false;
    // The counting shader only matters for logged frames; without it the tint
    // still works and a logged frame falls back to having no pixel counts.
    if (!make_ps("main_count", &g_ps_count)) g_ps_count = nullptr;
    if (!make_ps("main_edge", &g_ps_edge)) return false;
    HRESULT hr = S_OK;
    {
        ID3D10Blob* code = nullptr;
        ID3D10Blob* err  = nullptr;
        hr = compile(kPixelShader, sizeof(kPixelShader) - 1, "probe3_vs", nullptr,
                     nullptr, "vs_full", "vs_4_0", 0, 0, &code, &err);
        if (FAILED(hr) || !code) {
            log_line("# vs_full compile failed hr=0x%08lx: %s", (unsigned long)hr,
                     err ? (const char*)err->GetBufferPointer() : "(no message)");
            if (err) err->Release();
            if (code) code->Release();
            return false;
        }
        if (err) err->Release();
        hr = g_dev->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(),
                                       nullptr, &g_vs_full);
        code->Release();
        if (FAILED(hr)) { log_line("# CreateVertexShader failed hr=0x%08lx", (unsigned long)hr); return false; }
    }
    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    hr = g_dev->CreateRasterizerState(&rd, &g_rs_plain);
    if (FAILED(hr)) { log_line("# CreateRasterizerState failed hr=0x%08lx", (unsigned long)hr); return false; }

    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = sizeof(Params);
    bd.Usage     = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    hr = g_dev->CreateBuffer(&bd, nullptr, &g_cb);
    if (FAILED(hr)) { log_line("# CreateBuffer failed hr=0x%08lx", (unsigned long)hr); return false; }

    D3D11_BLEND_DESC bl{};
    bl.RenderTarget[0].BlendEnable    = TRUE;
    bl.RenderTarget[0].SrcBlend       = D3D11_BLEND_SRC_ALPHA;
    bl.RenderTarget[0].DestBlend      = D3D11_BLEND_INV_SRC_ALPHA;
    bl.RenderTarget[0].BlendOp        = D3D11_BLEND_OP_ADD;
    bl.RenderTarget[0].SrcBlendAlpha  = D3D11_BLEND_ZERO;
    bl.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
    bl.RenderTarget[0].BlendOpAlpha   = D3D11_BLEND_OP_ADD;
    bl.RenderTarget[0].RenderTargetWriteMask =
        D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN |
        D3D11_COLOR_WRITE_ENABLE_BLUE;
    hr = g_dev->CreateBlendState(&bl, &g_blend);
    if (FAILED(hr)) { log_line("# CreateBlendState failed hr=0x%08lx", (unsigned long)hr); return false; }

    bl.RenderTarget[0].BlendEnable = FALSE;
    bl.RenderTarget[0].RenderTargetWriteMask = 0;
    D3D11_DEPTH_STENCIL_DESC ds{};
    ds.DepthEnable    = TRUE;
    ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    ds.DepthFunc      = D3D11_COMPARISON_LESS;
    bool count_ok = g_ps_count &&
                    SUCCEEDED(g_dev->CreateBlendState(&bl, &g_blend_none)) &&
                    SUCCEEDED(g_dev->CreateDepthStencilState(&ds, &g_ds_less));
    ds.DepthFunc = D3D11_COMPARISON_ALWAYS;
    count_ok = count_ok && SUCCEEDED(g_dev->CreateDepthStencilState(&ds, &g_ds_always));
    if (!count_ok) {
        log_line("# counting path unavailable; nothing can be learned, so no outline");
        if (g_ps_count) { g_ps_count->Release(); g_ps_count = nullptr; }
    }
    return true;
}

}  // namespace

bool install(void* swapchain, const char* log_path) {
    if (!swapchain || g_orig) return false;
    std::snprintf(g_log_path, sizeof(g_log_path), "%s", log_path ? log_path : "");
    log_line("# install starting on thread %lu", GetCurrentThreadId());

    auto* sc = static_cast<IDXGISwapChain*>(swapchain);
    g_sc = sc;
    if (FAILED(sc->GetDevice(kIID_ID3D11Device, (void**)&g_dev)) || !g_dev) {
        std::snprintf(g_summary, sizeof(g_summary), "probe 3: no D3D11 device");
        return false;
    }
    g_dev->GetImmediateContext(&g_ctx);
    if (!g_ctx) { g_dev->Release(); g_dev = nullptr; return false; }
    log_line("# device creation flags %x; compiling shaders", g_dev->GetCreationFlags());

    g_ready = create_resources();
    log_line("# probe 3r install: resources %s", g_ready ? "ok" : "FAILED (see above)");
    if (!g_ready) {
        // Without a shader there is nothing to replay with, so leave the
        // game's vtable untouched.
        std::snprintf(g_summary, sizeof(g_summary),
                      "probe 3: shader setup FAILED, see _scan.log");
        return false;
    }

    g_vtbl = *reinterpret_cast<void***>(g_ctx);
    if (hook_vtable(g_vtbl) < 0) {
        std::snprintf(g_summary, sizeof(g_summary), "probe 3: vtable patch failed");
        g_vtbl = nullptr; g_n_vt = 0;
        return false;
    }
    g_orig = g_vts[0].di; g_orig_dii = g_vts[0].dii;
    g_orig_map = g_vts[0].map; g_orig_unmap = g_vts[0].unmap; g_orig_update = g_vts[0].upd;
    log_line("# context vtable %p in %s; DrawIndexed original %p in %s", (void*)g_vtbl, module_of(g_vtbl),
             (void*)g_orig, module_of((void*)g_orig));
    {   // Test switch: a file "<this dll>.inline" next to the DLL forces inline hooks.
        char path[MAX_PATH + 16] = {};
        HMODULE self = nullptr;
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCSTR)&module_of, &self) && self &&
            GetModuleFileNameA(self, path, MAX_PATH)) {
            std::strcat(path, ".inline");
            if (GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES) go_inline("forced by file");
        }
    }
    {   // Why no draws might reach the hooks: the game recording on deferred contexts.
        D3D11_FEATURE_DATA_THREADING th{};
        const HRESULT hr = g_dev->CheckFeatureSupport(D3D11_FEATURE_THREADING, &th, sizeof(th));
        log_line("# device: feature level %x, driver command lists %d, concurrent creates %d (hr %lx), context type %d",
                 (unsigned)g_dev->GetFeatureLevel(), (int)th.DriverCommandLists, (int)th.DriverConcurrentCreates,
                 (unsigned long)hr, (int)g_ctx->GetType());
    }
    log_line("# probe 3r hooks: map %d unmap %d update %d", g_orig_map ? 1 : 0,
             g_orig_unmap ? 1 : 0, g_orig_update ? 1 : 0);
    hook_grtrans();
    hook_cloth_owner();
    own_find();
    std::snprintf(g_summary, sizeof(g_summary), "probe 3: installed, waiting for MumbleLink");
    return true;
}

void shutdown() {
    const bool grt = g_grt_target != nullptr;
    unhook_cloth_owner();
    unhook_grtrans();
    if (grt && !g_inline) MH_Uninitialize();
    if (g_inline) {
        MH_DisableHook(MH_ALL_HOOKS);
        MH_Uninitialize();
        // The saved originals are trampolines that no longer exist.
        for (int i = 0; i < g_n_vt; ++i) {
            VtHook& h = g_vts[i];
            void** saved[3] = {(void**)&h.di, (void**)&h.dii, (void**)&h.upd};
            for (int k = 0; k < 3; ++k) if (*saved[k] == g_inl_tramp[k]) *saved[k] = nullptr;
        }
        g_inline = false;
    }
    for (int i = 0; i < g_n_vt; ++i) {
        const VtHook& h = g_vts[i];
        if (h.di)    write_slot(h.vt, kDrawIndexedSlot, (void*)h.di);
        if (h.dii)   write_slot(h.vt, kDrawIndexedInstancedSlot, (void*)h.dii);
        if (h.map)   write_slot(h.vt, kMapSlot, (void*)h.map);
        if (h.unmap) write_slot(h.vt, kUnmapSlot, (void*)h.unmap);
        if (h.upd)   write_slot(h.vt, kUpdateSubresourceSlot, (void*)h.upd);
    }
    g_n_vt = 0;
    g_orig = nullptr; g_orig_dii = nullptr; g_vtbl = nullptr;
    g_orig_map = nullptr; g_orig_unmap = nullptr; g_orig_update = nullptr;
    g_ready = false;
    for (auto& sm : g_samp) {
        if (sm.q_in)  { sm.q_in->Release();  sm.q_in = nullptr; }
        if (sm.q_all) { sm.q_all->Release(); sm.q_all = nullptr; }
    }
    g_n_samp = 0; g_samp_age = -1; g_sampling = false; g_n_mine = 0;
    if (g_mask_srv) { g_mask_srv->Release(); g_mask_srv = nullptr; }
    if (g_mask_rtv) { g_mask_rtv->Release(); g_mask_rtv = nullptr; }
    if (g_mask_tex) { g_mask_tex->Release(); g_mask_tex = nullptr; }
    if (g_hold_srv) { g_hold_srv->Release(); g_hold_srv = nullptr; }
    for (auto& set : g_cloth) {
        for (auto& c : set.c) {
            if (c.vb) { c.vb->Release(); c.vb = nullptr; }
            if (c.ib) { c.ib->Release(); c.ib = nullptr; }
        }
        set.n = 0;
    }
    if (g_hold_tex) { g_hold_tex->Release(); g_hold_tex = nullptr; }
    g_hold_n = 0; g_hold_age = 0; g_mask_n = 0;
    if (g_rs_plain) { g_rs_plain->Release(); g_rs_plain = nullptr; }
    if (g_ps_edge)  { g_ps_edge->Release();  g_ps_edge = nullptr; }
    if (g_vs_full)  { g_vs_full->Release();  g_vs_full = nullptr; }
    g_sc = nullptr;
    if (g_count_dsv)  { g_count_dsv->Release();  g_count_dsv = nullptr; }
    if (g_count_tex)  { g_count_tex->Release();  g_count_tex = nullptr; }
    if (g_ds_always)  { g_ds_always->Release();  g_ds_always = nullptr; }
    if (g_ds_less)    { g_ds_less->Release();    g_ds_less = nullptr; }
    if (g_blend_none) { g_blend_none->Release(); g_blend_none = nullptr; }
    if (g_ps_count)   { g_ps_count->Release();   g_ps_count = nullptr; }
    if (g_blend) { g_blend->Release(); g_blend = nullptr; }
    if (g_cb)    { g_cb->Release();    g_cb = nullptr; }
    if (g_ps)    { g_ps->Release();    g_ps = nullptr; }
    if (g_ctx)   { g_ctx->Release();   g_ctx = nullptr; }
    if (g_dev)   { g_dev->Release();   g_dev = nullptr; }
}

void present_only(bool draw) {
    if (!g_ready) return;
    if (draw) { ++g_skipped_frames; composite(); return; }
    // Hidden or loading: throw this frame's mask away so it does not pile up.
    if (g_mask_rtv) {
        const FLOAT zero[4] = {0, 0, 0, 0};
        g_ctx->ClearRenderTargetView(g_mask_rtv, zero);
    }
    g_mask_n = 0; g_hold_n = 0; g_hold_age = 0;
}

void set_frame(const core::Vec3& avatar, const core::CameraState& cam,
               float backbuffer_w, float backbuffer_h) {
    ensure_hooks();
    // Close out the frame that just finished.
    if (g_ready) composite();
    if (g_sampling) { g_sampling = false; g_samp_age = 0; }
    else if (g_samp_age >= 0 && ++g_samp_age >= 5) { read_samples(); g_samp_age = -1; }
    std::snprintf(g_summary, sizeof(g_summary),
                  "probe 3r %s | draws %d, candidates %d, masked %d | buffers seen map %d upd %d | "
                  "with transform %d, near %d",
                  !g_ready ? "NOT READY" : g_outline ? "ON" : "off", g_draws, g_replayed, g_masked,
                  g_cap_map, g_cap_upd, g_tf_found, g_tf_near);
    g_cap_map = 0; g_cap_upd = 0; g_tf_found = 0; g_tf_near = 0;
    // Gear lock bookkeeping: learn the unknown near meshes once nothing else
    // skinned has been close for kLearnFrames frames in a row.
    // Probe 3o: our own meshes never leave us. A known mesh whose nearest copy
    // this frame was out of range was learned by mistake: drop it for good.
    // A mesh is only dropped after being far for a while, and never when most
    // of the gear is far at once: that is our own position jumping (waypoint,
    // portal, teleport skill), and dropping then lost the whole body for good.
    {
        const unsigned long long now = GetTickCount64();
        const core::Vec3 dv = avatar - g_avatar;
        const bool moved = dv.x * dv.x + dv.y * dv.y + dv.z * dv.z > 5.0f * 5.0f;
        const bool gap = g_last_tick != 0 && now - g_last_tick > 500;
        if (moved || gap) {
            if (g_settle == 0) log_line("# settle: %s", moved ? "position jumped" : "frames resumed");
            g_settle = 120;
        } else if (g_settle > 0) --g_settle;
        g_last_tick = now;
    }
    if (g_settle == 0) {
        const float lim = g_mounted ? 8.0f : g_lock_radius;
        int seen = 0, n_away = 0;
        for (int i = 0; i < g_n_lock; ++i)
            if (!g_lock[i].notf && g_lock[i].n1 > 0) { ++seen; if (g_lock[i].cur > lim) ++n_away; }
        const bool jump = n_away * 2 > seen;
        for (int i = 0; i < g_n_lock;) {
            LockedMesh& l = g_lock[i];
            const bool is_far = !l.notf && l.n1 > 0 && l.cur > lim;
            if (!is_far || jump) { if (!is_far) l.far_frames = 0; ++i; continue; }
            if (++l.far_frames < 45) { ++i; continue; }
            g_foreign.add(l.mk); ++g_demoted;
            log_line("# dropped mesh %016llx: nearest copy %.2f m", (unsigned long long)l.mk, l.cur);
            g_lock[i] = g_lock[--g_n_lock];
        }
    }
    for (int i = 0; i < g_n_lock; ++i) {
        LockedMesh& l = g_lock[i];
        l.prev = l.cur; l.cur = 1e9f; l.k1 = 0; l.had2_prev = l.had2; l.had2 = false;
        l.prev_n1 = l.n1; l.prev_best = l.best_i;
        l.n1 = 0; l.best_i = 0; l.n2 = 0;
    }
    // Once the gear is known, later additions also need nobody else's pieces
    // close by. Otherwise a piece of a player standing on us that was never seen
    // at a distance gets learned.
    bool has_tf = false;
    for (int i = 0; i < g_n_lock; ++i) if (!g_lock[i].notf) { has_tf = true; break; }
    const bool crowded = has_tf && g_foreign_near > 0;
    // Pieces with no transform: promote what the cylinder samples found once
    // nobody else has been close for a while.
    // Probe 3q: a mount is too big to judge by distance and would be learned in
    // bits; while mounted the gear set is frozen and only the rider is outlined.
    if (g_mounted || g_settle > 0) { g_ring = 1; g_n_far = 0; }
    // Pieces without a position are judged by the cylinder alone, so they are
    // never learned while anyone else's gear is close, known gear or not.
    g_quiet = (g_ring == 0 && g_foreign_near == 0) ? g_quiet + 1 : 0;
    // Cylinder samples taken while someone else was close may be their pieces
    // (a head on the same spot). Throw them away; samples are read back a few
    // frames late, so keep discarding for the first frames of a quiet spell.
    if (g_use_tf && g_body_only && g_lock_on && g_quiet < 10) g_n_mine = 0;
    if (g_use_tf && g_body_only && g_lock_on && g_quiet >= kLearnFrames) {
        int added = 0;
        for (int i = 0; i < g_n_mine && g_n_lock < kMaxLock; ++i)
            if (g_mine[i].mk && !find_lock(g_mine[i].mk) && !g_foreign.has(g_mine[i].mk)) {
                LockedMesh l{}; l.mk = g_mine[i].mk; l.prev = l.cur = 1e9f; l.notf = true;
                g_lock[g_n_lock++] = l; ++added;
            }
        if (added) log_line("# gear lock: learned %d pieces without a transform, %d known", added, g_n_lock);
    }
    ++g_far_frame;
    for (int i = 0; i < g_n_far; ++i)
        if (!g_close.has(g_far[i]) && g_far_streak.bump(g_far[i], g_far_frame) >= kForeignFrames)
            g_foreign.add(g_far[i]);
    g_n_far = 0; g_close.clear();
    if (g_ring == 0 && !crowded && g_n_pend > 0) {
        if (++g_alone_streak >= kLearnFrames) {
            int added = 0;
            for (int i = 0; i < g_n_pend && g_n_lock < kMaxLock; ++i)
                if (!find_lock(g_pend[i]) && !g_foreign.has(g_pend[i])) {
                    LockedMesh l{}; l.mk = g_pend[i]; l.prev = l.cur = 1e9f; g_lock[g_n_lock++] = l; ++added;
                }
            if (added) log_line("# gear lock: learned %d meshes, %d known, %d foreign", added,
                                g_n_lock, g_foreign.n);
            if (added) {
                int own_ring = 0, other = 0;
                for (int i = 0; i < g_n_seen; ++i) {
                    const SeenStat& e = g_seen[i];
                    if (find_lock(e.mk)) {
                        if (e.n_out > 0) ++own_ring;
                        log_line("#   learned %016llx: draws near %d, beyond %.1f m %d, farthest %.2f m",
                                 (unsigned long long)e.mk, e.n_in, g_tf_radius, e.n_out, e.maxd);
                    } else ++other;
                }
                log_line("#   while waiting: %d learned pieces were seen beyond %.1f m, %d other meshes seen within %.1f m",
                         own_ring, g_tf_radius, other, g_ring_radius);
            }
            g_n_seen = 0;
            g_alone_streak = 0;
        }
    } else if (g_ring > 0 || crowded) {
        g_alone_streak = 0;
    }
    std::snprintf(g_dump_text, sizeof(g_dump_text),
                  "gear: %d known, %d waiting, %d others within %.1f m (+%d seen before), %d foreign, %d dropped%s\n"
                  "this frame: out of range %d, wrong copy %d, no position %d",
                  g_n_lock, g_n_pend, g_ring, g_ring_radius, g_foreign_near, g_foreign.n, g_demoted, g_mounted ? ", MOUNTED (frozen)" : "",
                  g_rej_range, g_rej_order, g_lost_tf);
    {   // Probe 3r: say why nothing is being learned, every ~5 s.
        static int tick = 0;
        if (++tick >= 300) { tick = 0;
            log_line("# 3r state: known %d, waiting %d, others %d, seen-before near %d, foreign %d, dropped %d, mounted %d, map %u, other-context draws %d, vtables %d, hook slots lost %d, inline %d, held %d, empty %d, no-link %d, near by world %d / by camera %d | %s",
                     g_n_lock, g_n_pend, g_ring, g_foreign_near, g_foreign.n, g_demoted, (int)g_mounted, g_map_id, g_other_draws, g_n_vt, g_rehooked, (int)g_inline, g_held_frames, g_empty_frames, g_skipped_frames, g_world_rel, g_cam_rel, g_summary);
            log_line("# cloth: near and after our body %lld, near with nobody close %lld, near but not after it (refused) %lld (of those, body drawn just before %lld), widest gap %lld draws",
                     g_cloth_adj, g_cloth_alone, g_cloth_noadj, g_cloth_body_before, g_cloth_gap_max);
            log_line("# only you: %s (read in %lld us), body %u, models %d [%s] | drawn %lld (all by model), guesses refused %lld | cape: owner hooks %d, "
                     "game fills %ld (fingerprinted %ld), read back ours %lld / someone else's %lld / unnamed %lld, "
                     "mesh changed owner %lld, draws ours %lld / refused %lld / no owner yet %lld",
                     own_state_str(), g_own_us, g_lk_model, g_lk_n, lk_set_str(), g_proven, g_guess_only, (int)g_co_on, (long)g_co_fills, (long)g_co_fills_model,
                     g_co_ours, g_co_other, g_co_miss, g_co_flips, g_co_by_owner, g_co_refused, g_co_undecided);
            g_proven = 0; g_guess_only = 0; g_co_undecided = 0;
            InterlockedExchange(&g_co_fills, 0); InterlockedExchange(&g_co_fills_model, 0);
            g_co_ours = 0; g_co_other = 0; g_co_miss = 0; g_co_flips = 0; g_co_by_owner = 0; g_co_refused = 0;
            g_cloth_adj = 0; g_cloth_alone = 0; g_cloth_noadj = 0; g_cloth_body_before = 0; g_cloth_gap_max = 0;
            g_world_rel = 0; g_cam_rel = 0;
            g_other_draws = 0; g_held_frames = 0; g_empty_frames = 0; g_skipped_frames = 0; }
    }
    g_p2_rej = 0; g_rej_range = 0; g_rej_order = 0; g_lost_tf = 0;
    g_last_ring = g_ring; g_n_pend = 0; g_ring = 0; g_foreign_near = 0;
    if (g_detail) {
        g_detail = false;
        log_line("# ===== end detail #%d: %d learned draws, avatar=(%.2f,%.2f,%.2f) camera=(%.2f,%.2f,%.2f) =====\n",
                 g_detail_no, g_detail_rows, g_avatar.x, g_avatar.y, g_avatar.z,
                 g_cam_pos.x, g_cam_pos.y, g_cam_pos.z);
    }
    grt_end_frame();
    if (g_ctx && g_use_tf) cloth_frame(g_ctx);
    InterlockedIncrement(&g_present_seq);
    if (g_detail_armed) { g_detail_armed = false; g_detail = true; g_detail_rows = 0; ++g_detail_no; }
    g_draws = 0; g_replayed = 0; g_skipped_blend = 0; g_masked = 0;
    g_cloth_n_recent = 0; g_body_last_draw = -1000;
    if (g_ready && g_outline && g_samp_age < 0 && ++g_frame_no % kSampleEvery == 0) {
        g_sampling = true; g_n_samp = 0; g_count_cleared = false;
    }

    // Same basis the marker's look_at uses: left-handed, right = up x front.
    g_front = core::normalized(cam.front);
    g_right = core::normalized(core::cross(cam.up, g_front));
    g_up    = core::cross(g_front, g_right);
    g_cam_pos = cam.position;
    g_avatar  = avatar;
    g_tan_y   = std::tan(cam.fov_y * 0.5f);
    g_bb_w = backbuffer_w; g_bb_h = backbuffer_h;
    g_frame_ms = GetTickCount64();
}

bool*  outline_flag() { return &g_outline; }
float* radius()    { return &g_radius; }
float* height()    { return &g_above; }
float* thickness() { return &g_thickness; }
float* fill()      { return &g_fill; }
float* margin()    { return &g_margin; }
bool*  use_transforms() { return &g_use_tf; }
bool*  body_only() { return &g_body_only; }
bool*  gear_lock() { return &g_lock_on; }
float* gear_radius() { return &g_lock_radius; }
float* learn_range() { return &g_ring_radius; }
void set_mounted(bool m) { g_mounted = m; }
void set_long_body(bool b) { g_long_body = b; }
void set_log_limit(int lines) { g_log_limit = lines; }
void forget_gear() {
    if (g_n_lock > 0) log_line("# gear lock: forgetting %d known pieces", g_n_lock);
    g_diag_lines = 0;
    g_n_lock = 0; g_alone_streak = 0; g_quiet = 0; g_n_mine = 0; g_foreign.clear(); g_far_streak.clear(); g_n_seen = 0; g_n_stay = 0;
}
// A new map reloads every model, and another character wears other gear:
// either way every mesh id we hold is stale.
void set_map(unsigned id, unsigned who) {
    if (id == 0 || who == 0) return;
    if (id == g_map_id && who == g_char_id) return;
    if (g_map_id != 0) {
        forget_gear(); g_settle = 120;
        log_line("# %s: gear forgotten (map %u -> %u)", who != g_char_id ? "character changed" : "map changed",
                 g_map_id, id);
    }
    g_map_id = id; g_char_id = who;
}
bool*  rigid_pieces() { return &g_rigid; }
bool*  nearest_only() { return &g_nearest; }
float* transform_radius() { return &g_tf_radius; }
float* learn_pct() { return &g_learn_pct; }
float* outline_rgb() { return g_rgb; }
float* fill_rgb()    { return g_fill_rgb; }
int detail_count() { return g_detail_no; }
void log_learned() {
    g_detail_armed = true;
    log_line("# probe 3e learned set: %d pieces (last sample %d counted, %d inside), radius %.2f",
             g_n_mine, g_last_sampled, g_last_qualified, g_radius);
    for (int i = 0; i < g_n_mine; ++i)
        log_line("  key=%016llx idx=%6u ttl=%d", (unsigned long long)g_mine[i].key,
                 g_mine[i].count, g_mine[i].ttl);
}
const char* last_summary() { return g_summary; }
const char* dump_status() { return g_dump_text; }

}  // namespace spike
