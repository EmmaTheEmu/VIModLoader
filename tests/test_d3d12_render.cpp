#include "test_harness.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

#include "../host/ui/bc7.h"
#include "../host/ui/d3d_overlay.h"
#include "../host/ui/texobj.h"
#include "../host/ui/ui.h"
#include "../port/pe/abi.h"
#include "../port/pe/gone.h"
#include "../port/pe/pc_ironman.h"
#include "../port/pe/thread.h"
#include "../port/pe/win.h"
#include "../port/pe/win_d3d12.h"
#include "../port/pe/d3d12/d3d12_internal.h"
#include "../port/pe/win_gdi.h"
#include "../port/rt/host_api.h"
#include "../port/web/font.h"

using namespace vp;
using namespace vp::pe;

namespace {

// ---------------------------------------------------------------------------
// Host bridge: forwards host_d3d_overlay_* -> REAL vp::ui::d3d_overlay_*
// and host_os_thread/usleep -> real std::thread / usleep
// ---------------------------------------------------------------------------

float g_screen_w = 1920.0f;
float g_screen_h = 1080.0f;
bool g_paused = false;
int g_sync_frame_calls = 0;
int g_breathe_calls = 0;
void* g_signaled_event = nullptr;
uint8_t g_hwnd_dummy = 0;
Thread g_thread{};
void (*g_script_fn)() = nullptr;

// Keep loaded TTF buffers alive for real HUD glyph rasterization
std::vector<uint8_t> g_ttf_400, g_ttf_700;
bool g_fonts_inited = false;

void init_hud_fonts() {
    if (g_fonts_inited) return;
    g_fonts_inited = true;
    const std::string r = vtest::repo_dir() + "/ref/";
    if (vtest::read_file_bytes(r + "selawik/selawk.ttf", &g_ttf_400))
        web::font_add(400, g_ttf_400.data(), web::Cut::Plain);
    if (vtest::read_file_bytes(r + "selawik/selawkb.ttf", &g_ttf_700))
        web::font_add(700, g_ttf_700.data(), web::Cut::Plain);
}

// Track host_os_thread spawns (detached so worker loops exit cleanly or wait on forget)
std::atomic<int> g_os_threads_spawned{0};

} // namespace

// web::host is defined in port/web/base.cpp; configured in main().

namespace vp {

void host_screen(float* w, float* h) {
    if (w) *w = g_screen_w;
    if (h) *h = g_screen_h;
}
bool host_in_pause() { return g_paused; }
bool host_start_script(void (*main)(), bool) { g_script_fn = main; return true; }
bool host_readable(uint64_t p, uint64_t n) { return p != 0 && n > 0; }
uint32_t host_ms() {
    using namespace std::chrono;
    return static_cast<uint32_t>(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

// Real OS worker thread bridge for d3d12_present.cpp
bool host_os_thread(void (*fn)(void*), void* arg, const char*, int) {
    if (!fn) return false;
    g_os_threads_spawned.fetch_add(1, std::memory_order_relaxed);
    std::thread([fn, arg]() { fn(arg); }).detach();
    return true;
}
void host_os_usleep(uint32_t us) {
    if (us > 0) usleep(us);
}

// Real triple-buffered full-res BC7 D3D12 overlay bridge (NO memcpy mocks!)
bool host_d3d_overlay_configure(int width, int height) {
    return ui::d3d_overlay_configure(width, height);
}
HostD3dOverlayInfo host_d3d_overlay_info() {
    const ui::D3dOverlayInfo i = ui::d3d_overlay_info();
    return {i.width, i.height, i.tiles_x, i.tiles_y, i.ready};
}
int host_d3d_overlay_acquire() { return ui::d3d_overlay_acquire(); }
bool host_d3d_overlay_write_tile(int slot, int tx, int ty, const uint32_t* px, int stride_px, uint32_t flags) {
    return ui::d3d_overlay_write_tile(slot, tx, ty, px, stride_px, flags);
}
void host_d3d_overlay_clear_tile(int slot, int tx, int ty) { ui::d3d_overlay_clear_tile(slot, tx, ty); }
void host_d3d_overlay_commit(int slot, bool visible, float opacity) {
    ui::d3d_overlay_commit(slot, visible, opacity);
}
void host_d3d_overlay_cancel(int slot) { ui::d3d_overlay_cancel(slot); }
void host_d3d_overlay_hide() { ui::d3d_overlay_hide(); }

// Controllable scene depth & live HDR env mocks for host D3D12 render tests
// (real PS5 RDNA2 32bpp/64bpp untilers are verified in tests/test_scene_depth.cpp).
static bool g_mock_depth_enabled = false;
static uint32_t g_mock_depth_split_x = 0; // pixels with x < split_x get g_mock_depth_near
static uint32_t g_mock_depth_ref_w = 1920;
static float g_mock_depth_near = 0.0f;
static float g_mock_depth_far = 0.0f;
static float g_mock_depth_near_plane = 0.05f;
static float g_mock_depth_far_plane = 5000.0f;
static std::atomic<uint32_t> g_mock_snap_slices{0};
static std::atomic<uint32_t> g_mock_snap_commits{0};

static bool g_mock_env_enabled = false;
static float g_mock_env_sky[3] = {0.2f, 0.4f, 0.9f};
static float g_mock_env_hor[3] = {0.5f, 0.45f, 0.4f};
static float g_mock_env_gnd[3] = {0.08f, 0.08f, 0.09f};

static float mock_apply_metre_bias(float z, float bias_metres, float lens_x, float lens_y) {
    if (!std::isfinite(z) || z <= 0.0f || !std::isfinite(bias_metres) || bias_metres == 0.0f) return z > 0.0f ? z : 0.0f;
    const float lx = (std::isfinite(lens_x) && lens_x > 1e-6f) ? lens_x : 0.0500005f;
    const float ly = (std::isfinite(lens_y) && lens_y >= 0.0f) ? lens_y : 0.0002f;
    const float lxy = lx * ly;
    const float t_ly = bias_metres * ly;
    const float num = z - t_ly * (z + lxy);
    const float den = (1.0f + t_ly) + (bias_metres / lx) * z;
    if (den <= 1e-8f) return (bias_metres < 0.0f) ? 1.0f : 0.0f;
    const float out = num / den;
    return out <= 0.0f ? 0.0f : (out >= 1.0f ? 1.0f : out);
}

static float mock_depth_to_metres(float z) {
    if (!std::isfinite(z) || z <= 0.0f) return g_mock_depth_far_plane;
    const float inv_n = 1.0f / g_mock_depth_near_plane;
    const float inv_f = 1.0f / g_mock_depth_far_plane;
    const float denom = z * (inv_n - inv_f) + inv_f;
    return denom > 1e-8f ? (1.0f / denom) : g_mock_depth_far_plane;
}

bool host_scene_depth_begin_frame() { return g_mock_depth_enabled; }
void host_scene_depth_snapshot_slice(uint32_t, uint32_t) {
    if (g_mock_depth_enabled) g_mock_snap_slices.fetch_add(1u, std::memory_order_relaxed);
}
bool host_scene_depth_commit_snapshot() {
    if (!g_mock_depth_enabled) return false;
    g_mock_snap_commits.fetch_add(1u, std::memory_order_relaxed);
    return true;
}
bool host_scene_depth_available() { return g_mock_depth_enabled; }
void host_scene_depth_fill_tile(uint32_t, uint32_t, uint32_t x0, uint32_t, uint32_t tw, uint32_t th,
                                float out[64 * 64], float) {
    if (!out) return;
    memset(out, 0, 64 * 64 * sizeof(float));
    if (!g_mock_depth_enabled) return;
    for (uint32_t ly = 0; ly < th; ly++) {
        float* const row = out + ly * 64u;
        for (uint32_t lx = 0; lx < tw; lx++) {
            row[lx] = (x0 + lx < g_mock_depth_split_x) ? g_mock_depth_near : g_mock_depth_far;
        }
    }
}
void host_scene_depth_fill_tile_metres(uint32_t, uint32_t, uint32_t x0, uint32_t, uint32_t tw, uint32_t th,
                                       float out[64 * 64], float bias_metres, float lens_x, float lens_y) {
    if (!out) return;
    memset(out, 0, 64 * 64 * sizeof(float));
    if (!g_mock_depth_enabled) return;
    const float near_b = mock_apply_metre_bias(g_mock_depth_near, bias_metres, lens_x, lens_y);
    const float far_b  = mock_apply_metre_bias(g_mock_depth_far,  bias_metres, lens_x, lens_y);
    for (uint32_t ly = 0; ly < th; ly++) {
        float* const row = out + ly * 64u;
        for (uint32_t lx = 0; lx < tw; lx++) {
            row[lx] = (x0 + lx < g_mock_depth_split_x) ? near_b : far_b;
        }
    }
}
float host_scene_depth_sample_uv(float u, float) {
    if (!g_mock_depth_enabled) return 0.0f;
    return (u * static_cast<float>(g_mock_depth_ref_w) < static_cast<float>(g_mock_depth_split_x))
        ? g_mock_depth_near : g_mock_depth_far;
}
float host_scene_depth_hud_vis(float u, float, float depth_m, float self_m, float behind_keep) {
    if (!g_mock_depth_enabled || !std::isfinite(depth_m) || depth_m <= 0.0f) return 1.0f;
    const float rz = (u * static_cast<float>(g_mock_depth_ref_w) < static_cast<float>(g_mock_depth_split_x))
        ? g_mock_depth_near : g_mock_depth_far;
    const float sm = mock_depth_to_metres(rz);
    const float bias = depth_m * 0.012f + 0.10f;
    const float soft = depth_m * 0.010f + 0.12f;
    float t = (depth_m - bias - sm) / soft;
    if (t < 0.0f) t = 0.0f; else if (t > 1.0f) t = 1.0f;
    const float safe_self = (std::isfinite(self_m) && self_m > 0.0f) ? self_m : 0.0f;
    float keep = std::isfinite(behind_keep) ? behind_keep : 0.0f;
    if (keep < 0.0f) keep = 0.0f; else if (keep > 1.0f) keep = 1.0f;
    const float w_occ = (sm < safe_self) ? 1.0f : (1.0f - keep);
    return 1.0f - t * w_occ;
}
void host_scene_depth_diag(char* buf, size_t cap) {
    if (buf && cap) snprintf(buf, cap, g_mock_depth_enabled ? "mock" : "stub");
}
void host_scene_depth_audit(char* buf, size_t cap) {
    if (buf && cap) snprintf(buf, cap, g_mock_depth_enabled ? "depth=mock snap=1" : "depth=off");
}

bool host_scene_env_begin_frame() { return g_mock_env_enabled; }
bool host_scene_env_available() { return g_mock_env_enabled; }
bool host_scene_env_sample_grid(uint32_t gw, uint32_t gh, float* out_rgb,
                                float out_sky[3], float out_hor[3], float out_gnd[3],
                                float* out_mean_luma) {
    if (!g_mock_env_enabled || gw == 0u || gh == 0u) return false;
    float lsum = 0.0f;
    for (uint32_t gy = 0; gy < gh; gy++) {
        const float v = (static_cast<float>(gy) + 0.5f) / static_cast<float>(gh);
        const float* band = (v < 0.333f) ? g_mock_env_sky : ((v < 0.666f) ? g_mock_env_hor : g_mock_env_gnd);
        for (uint32_t gx = 0; gx < gw; gx++) {
            const float r = band[0], g = band[1], b = band[2];
            if (out_rgb) {
                const size_t base = (static_cast<size_t>(gy) * gw + gx) * 3u;
                out_rgb[base + 0u] = r;
                out_rgb[base + 1u] = g;
                out_rgb[base + 2u] = b;
            }
            lsum += 0.2126f * r + 0.7152f * g + 0.0722f * b;
        }
    }
    if (out_sky) std::memcpy(out_sky, g_mock_env_sky, 12);
    if (out_hor) std::memcpy(out_hor, g_mock_env_hor, 12);
    if (out_gnd) std::memcpy(out_gnd, g_mock_env_gnd, 12);
    if (out_mean_luma) *out_mean_luma = lsum / static_cast<float>(gw * gh);
    return true;
}
void host_scene_env_audit(char* buf, size_t cap) {
    if (buf && cap) snprintf(buf, cap, g_mock_env_enabled ? "env=mock" : "env=off");
}

// Legacy surface stubs (should NOT be used by new d3d12 path; fail loudly if called unexpectedly)
int g_legacy_surface_puts = 0;
int host_surface_open() { return -1; }
void host_surface_close(int) {}
void host_surface_raise(int) {}
void host_surface_place(int, float, float, float, float, float) {}
bool host_surface_pending(int) { return false; }
bool host_surface_put(int, const uint32_t*, int, int, int, void (*)()) {
    g_legacy_surface_puts++;
    return false;
}

// Needed by host/ui/d3d_overlay.cpp on PS5 own_tex path (unused in host-memory mode)
namespace ui {
uint64_t own_tex_lookup(uint64_t, uint32_t) { return 0; }
TexLookup ui_texture_lookup() { return nullptr; }
}

namespace pe {
static VP_MS int mock_set_event(void* h) { g_signaled_event = h; return 1; }
static VP_MS void* mock_get_fg() { return &g_hwnd_dummy; }
static const Row kSyncRows[] = {{"SetEvent", reinterpret_cast<void*>(&mock_set_event)}};
static const Table kSyncTbl = table_of(kSyncRows);
static const Row kWinRows[] = {{"GetForegroundWindow", reinterpret_cast<void*>(&mock_get_fg)}};
static const Table kWinTbl = table_of(kWinRows);
const Table* sync_table() { return &kSyncTbl; }
const Table* window_table() { return &kWinTbl; }
void* find_row(const Table& t, const char* name) {
    for (size_t i = 0; i < t.count; i++)
        if (std::strcmp(t.rows[i].name, name) == 0) return t.rows[i].fn;
    return nullptr;
}
Thread* thread_game() { return &g_thread; }
Thread* thread_now() { return &g_thread; }
bool thread_enter(Thread*) { return true; }
bool thread_yield(uint32_t) { return false; }
void thread_breathe() { g_breathe_calls++; }
uint32_t clock_ms() { return host_ms(); }
uint64_t clock_fine_us() {
    using namespace std::chrono;
    return static_cast<uint64_t>(duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count());
}
void pc_ironman_sync_frame() { g_sync_frame_calls++; }
void logf(const char*, ...) {}
} // namespace pe
} // namespace vp

namespace {

// ---------------------------------------------------------------------------
// Standard D3D12 / DXGI ABI structs (exact Windows x64 layout)
// ---------------------------------------------------------------------------

struct ComObj { void** vtbl; };
struct Guid { uint32_t d1; uint16_t d2, d3; uint8_t d4[8]; };
struct CpuHandle { uint64_t ptr; };
struct GpuHandle { uint64_t ptr; };
struct SampleDesc { uint32_t count, quality; };
struct ModeDesc { uint32_t w, h, rn, rd, fmt, sl, sc; };
struct SwapChainDesc { ModeDesc mode; SampleDesc sample; uint32_t usage, count; void* hwnd; int32_t windowed; uint32_t effect, flags; };
struct SwapChainDesc1 { uint32_t w, h, fmt; int32_t stereo; SampleDesc sample; uint32_t usage, count, scaling, effect, alpha, flags; };
struct QueueDesc { uint32_t type; int32_t prio; uint32_t flags, mask; };
struct HeapDesc { uint32_t type, num, flags, mask; };
struct HeapProps { uint32_t type, cpu, pool, cmask, vmask; };
struct ResDesc { uint32_t dim, p0; uint64_t align, w; uint32_t h; uint16_t depth, mips; uint32_t fmt; SampleDesc sample; uint32_t layout, flags, p1; };
struct Bytecode { const void* p; size_t len; };
struct SoDesc { const void* a; uint32_t b, p0; const uint32_t* c; uint32_t d, e; };
struct RtBlend { int32_t en, lo; uint32_t sb, db, bo, sba, dba, boa, lop; uint8_t mask, p[3]; };
struct BlendDesc { int32_t atc, ib; RtBlend rt[8]; };
struct RastDesc { uint32_t fill, cull; int32_t ccw, bias; float clamp, slope; int32_t dclip, ms, aa; uint32_t forced, cons; };
struct DsOp { uint32_t f, df, p, fn; };
struct DsDesc { int32_t den; uint32_t dwm, dfn; int32_t sen; uint8_t srm, swm, p[2]; DsOp fr, bk; };
struct InputElem { const char* semantic; uint32_t idx, fmt, slot, off, cls, step; };
struct InputLayout { const InputElem* el; uint32_t n, p; };
struct GfxPsoDesc {
    void* rs; Bytecode vs, ps, ds, hs, gs; SoDesc so; BlendDesc blend; uint32_t smask;
    RastDesc rast; DsDesc ds_st; InputLayout il; uint32_t strip, topo, nrts;
    uint32_t rtv_fmts[8]; uint32_t dsv_fmt; SampleDesc sample; uint32_t nmask, p0; Bytecode cached; uint32_t flags, p1;
};
struct ComputePsoDesc {
    void* rs; Bytecode cs; uint32_t nmask, p0; Bytecode cached; uint32_t flags, p1;
};
struct Viewport { float x, y, w, h, mn, mx; };
struct Rect { int32_t l, t, r, b; };
struct D3dBox { uint32_t left, top, front, right, bottom, back; };
struct VbView { uint64_t va; uint32_t sz, stride; };
struct IbView { uint64_t va; uint32_t sz, fmt; };
struct SrvDesc {
    uint32_t fmt, dim, map, p0;
    union {
        struct { uint64_t fe; uint32_t ne, st, fl; } buf;
        struct { uint32_t m0, ml, ps; float lod; } tex;
    };
};
struct Footprint { uint32_t fmt, w, h, d, pitch; };
struct PlacedFp { uint64_t off; Footprint fp; };
struct TexCopyLoc { ComObj* res; uint32_t type, p0; union { PlacedFp placed; uint32_t sub; }; };

// Exact VIronMan cbuffer K (2464 bytes) from cbuffers_and_rts0.txt
struct alignas(16) SuitK {
    float right[4], up[4], back[4];
    float right0[4], up0[4], back0[4];
    float lens[4], shift[4];
    float size[2], jitter[2], per_dot[2], bell[2];
    float sun[4], lx[4], ly[4], lz[4];
    float jet[4][4], jet_to[4][4], jet0[4][4], jet0_to[4][4];
    float form[4], part[4], own[4], onto[4], finer[4];
    float veil[4], veil_to[4], veil_side[4], veil_up[4], veil0[4];
    float sea[4], sea_at[4], sea_go[4], sea_box[4];
    float way[32][4], way_much[8][4];
    float cone[4], cone_to[4], cone0[4], wave[4];
    float sick[64][4];
    float by[4], from[4];
};
static_assert(sizeof(SuitK) == 2464, "SuitK must be exactly 2464 bytes");

// Exact VIronMan HUD vertex (52 bytes) & cbuffer C (176 bytes = 44 dwords)
struct HudVertex {
    float pos[2], uv[2], p[4];
    uint8_t col[4];
    float q[2], on[2];
};
static_assert(sizeof(HudVertex) == 52, "HudVertex must be 52 bytes");

struct HudC {
    float size[2], opacity, hdr, time, known, self, with_him;
    float right[3], half0, up[3], him_x, back[3], him_y, at[3], him_z;
    float to_part[4];
    uint32_t part[16];
};
static_assert(sizeof(HudC) == 176, "HudC must be 176 bytes");

// Format constants
constexpr uint32_t kFmtR16G16B16A16Float = 10;
constexpr uint32_t kFmtR8G8B8A8Unorm     = 28;
constexpr uint32_t kFmtR16G16Float       = 34;
constexpr uint32_t kFmtD32Float          = 40;
constexpr uint32_t kFmtR32Uint           = 42;
constexpr uint32_t kFmtR16Uint           = 57;
constexpr uint32_t kFmtR8Unorm           = 61;

// Helper COM dispatchers
template <class R, class... A>
R com_call(ComObj* obj, int idx, A... a) {
    return reinterpret_cast<MsFn<R, ComObj*, A...>>(obj->vtbl[idx])(obj, a...);
}
void com_release(ComObj*& obj) {
    if (obj) { com_call<uint32_t>(obj, 2); obj = nullptr; }
}

ComObj* make_buffer(ComObj* dev, uint64_t bytes) {
    HeapProps hp{2, 0, 0, 1, 1}; // UPLOAD
    ResDesc rd{};
    rd.dim = 1; // BUFFER
    rd.w = bytes;
    rd.h = 1; rd.depth = 1; rd.mips = 1;
    rd.sample = {1, 0}; rd.layout = 1; // ROW_MAJOR
    ComObj* res = nullptr;
    const int32_t hr = com_call<int32_t>(dev, 27, &hp, 0u, &rd, 0u, nullptr, nullptr, reinterpret_cast<void**>(&res));
    T_EQ(hr, 0);
    return res;
}

ComObj* make_tex2d(ComObj* dev, uint32_t w, uint32_t h, uint32_t fmt, uint32_t flags) {
    HeapProps hp{1, 0, 0, 1, 1}; // DEFAULT
    ResDesc rd{};
    rd.dim = 3; // TEX2D
    rd.w = w; rd.h = h; rd.depth = 1; rd.mips = 1;
    rd.fmt = fmt; rd.sample = {1, 0}; rd.flags = flags;
    ComObj* res = nullptr;
    const int32_t hr = com_call<int32_t>(dev, 27, &hp, 0u, &rd, 0u, nullptr, nullptr, reinterpret_cast<void**>(&res));
    T_EQ(hr, 0);
    return res;
}

void* map_res(ComObj* res) {
    void* p = nullptr;
    T_EQ(com_call<int32_t>(res, 8, 0u, nullptr, &p), 0);
    return p;
}
uint64_t gpu_va(ComObj* res) { return com_call<uint64_t>(res, 11); }
ResDesc res_desc(ComObj* res) {
    ResDesc out{};
    com_call<ResDesc*>(res, 10, &out);
    return out;
}
CpuHandle cpu_start(ComObj* heap) {
    CpuHandle h{};
    com_call<CpuHandle*>(heap, 9, &h);
    return h;
}
GpuHandle gpu_start(ComObj* heap) {
    GpuHandle h{};
    com_call<GpuHandle*>(heap, 10, &h);
    return h;
}

// ---------------------------------------------------------------------------
// Camera / Bone / Shader Setup
// ---------------------------------------------------------------------------

struct CameraSpec {
    float pos[3];
    float target[3];
    float fov_deg;
    float near_z;
    float far_z;
};

void build_cam_basis(const CameraSpec& cam, float right[3], float up[3], float back[3]) {
    float fx = cam.target[0] - cam.pos[0];
    float fy = cam.target[1] - cam.pos[1];
    float fz = cam.target[2] - cam.pos[2];
    const float fl = std::sqrt(fx*fx + fy*fy + fz*fz);
    fx /= fl; fy /= fl; fz /= fl;
    back[0] = -fx; back[1] = -fy; back[2] = -fz;
    // right = normalize(forward x (0,0,1)) = (fy, -fx, 0)
    float rx = fy, ry = -fx, rz = 0.0f;
    const float rl = std::sqrt(rx*rx + ry*ry + rz*rz);
    if (rl > 1e-6f) { rx /= rl; ry /= rl; } else { rx = 1.0f; ry = 0.0f; }
    right[0] = rx; right[1] = ry; right[2] = rz;
    // up = back x right (so right x up = back, det = +1)
    up[0] = back[1]*right[2] - back[2]*right[1];
    up[1] = back[2]*right[0] - back[0]*right[2];
    up[2] = back[0]*right[1] - back[1]*right[0];
}

void fill_suit_k(SuitK* K, const CameraSpec& cam, int render_w, int render_h,
                 float vp_x = 0.0f, float vp_y = 0.0f,
                 const float* sun_dir_override = nullptr, float sun_reach = 1.0f) {
    std::memset(K, 0, sizeof(*K));
    float R[3], U[3], B[3];
    build_cam_basis(cam, R, U, B);
    const float tan_y = std::tan(cam.fov_deg * 3.14159265358979323846f / 360.0f);
    const float tan_x = tan_y * (static_cast<float>(render_w) / static_cast<float>(render_h));

    K->right[0] = R[0]; K->right[1] = R[1]; K->right[2] = R[2]; K->right[3] = tan_x;
    K->up[0]    = U[0]; K->up[1]    = U[1]; K->up[2]    = U[2]; K->up[3]    = tan_y;
    K->back[0]  = B[0]; K->back[1]  = B[1]; K->back[2]  = B[2]; K->back[3]  = 0.0f;
    std::memcpy(K->right0, K->right, 16);
    std::memcpy(K->up0, K->up, 16);
    std::memcpy(K->back0, K->back, 16);

    K->lens[0] = (cam.near_z * cam.far_z) / (cam.far_z - cam.near_z);
    K->lens[1] = 1.0f / cam.far_z;
    K->size[0] = static_cast<float>(render_w);
    K->size[1] = static_cast<float>(render_h);
    K->per_dot[0] = 1.0f / K->size[0];
    K->per_dot[1] = 1.0f / K->size[1];

    // Key sunlight direction + VIronMan's sun_reaches_him factor (K.sun.w in [0..1])
    const float sx = sun_dir_override ? sun_dir_override[0] : 0.48f;
    const float sy = sun_dir_override ? sun_dir_override[1] : -0.58f;
    const float sz = sun_dir_override ? sun_dir_override[2] : 0.66f;
    const float sl = std::sqrt(sx*sx + sy*sy + sz*sz);
    K->sun[0] = sx / sl; K->sun[1] = sy / sl; K->sun[2] = sz / sl; K->sun[3] = sun_reach;

    // Ortho shadow basis centered on suit (camera-relative origin = -cam.pos)
    // lx/ly/lz: project (P - suit_origin) into [-1, 1] over 1.6m radius
    const float inv_r = 1.0f / 1.6f;
    const float l_back[3] = {K->sun[0], K->sun[1], K->sun[2]};
    float l_rx = -l_back[1], l_ry = l_back[0], l_rz = 0.0f;
    const float l_rl = std::sqrt(l_rx*l_rx + l_ry*l_ry);
    l_rx /= l_rl; l_ry /= l_rl;
    const float l_ux = l_back[1]*l_rz - l_back[2]*l_ry;
    const float l_uy = l_back[2]*l_rx - l_back[0]*l_rz;
    const float l_uz = l_back[0]*l_ry - l_back[1]*l_rx;
    const float ocx = -cam.pos[0], ocy = -cam.pos[1], ocz = -cam.pos[2];
    K->lx[0] = l_rx * inv_r; K->lx[1] = l_ry * inv_r; K->lx[2] = l_rz * inv_r;
    K->lx[3] = -(ocx*K->lx[0] + ocy*K->lx[1] + ocz*K->lx[2]);
    K->ly[0] = l_ux * inv_r; K->ly[1] = l_uy * inv_r; K->ly[2] = l_uz * inv_r;
    K->ly[3] = -(ocx*K->ly[0] + ocy*K->ly[1] + ocz*K->ly[2]);
    K->lz[0] = -l_back[0] * 0.25f; K->lz[1] = -l_back[1] * 0.25f; K->lz[2] = -l_back[2] * 0.25f;
    K->lz[3] = 0.5f - (ocx*K->lz[0] + ocy*K->lz[1] + ocz*K->lz[2]);

    K->own[1] = 1.0f; // sRGB output
    K->onto[0] = vp_x;
    K->onto[1] = vp_y;
    K->onto[2] = 200.0f;
}

// Fill 256 camera-relative rigid identity bones at suit_origin - cam_pos
void fill_identity_bones(float* bones_f4, const float cam_pos[3], const float suit_origin[3]) {
    const float tx = suit_origin[0] - cam_pos[0];
    const float ty = suit_origin[1] - cam_pos[1];
    const float tz = suit_origin[2] - cam_pos[2];
    for (int b = 0; b < 256; b++) {
        float* m = bones_f4 + b * 12;
        m[0] = 1.f; m[1] = 0.f; m[2] = 0.f; m[3] = tx;
        m[4] = 0.f; m[5] = 1.f; m[6] = 0.f; m[7] = ty;
        m[8] = 0.f; m[9] = 0.f; m[10] = 1.f; m[11] = tz;
    }
}

// ---------------------------------------------------------------------------
// Global loaded assets & DXBC blobs
// ---------------------------------------------------------------------------

struct Assets {
    vtest::Vsu5Suit suit_it;
    vtest::Vsu5Suit suit_hers;
    std::vector<uint8_t> sh01, sh02, sh04, sh09, sh10, sh11, sh12, sh14, sh15, sh16, sh18, sh19, sh20, sh21, sh24, sh25;
};
Assets g_assets;

void load_all_assets() {
    const std::string rsrc = vtest::analysis_dir() + "/rsrc/";
    T_CHECK(vtest::load_vsu5(rsrc + "SUIT_IT_1033.bin", &g_assets.suit_it));
    T_EQ(g_assets.suit_it.n_verts, 366110u);
    T_EQ(g_assets.suit_it.tri_groups[0], 269540u);
    T_EQ(g_assets.suit_it.total_tris, 449820u);

    g_assets.suit_hers = g_assets.suit_it;
    T_CHECK(vtest::apply_vsl1_positions(rsrc + "SUIT_HERS_1033.bin", &g_assets.suit_hers));

    T_CHECK(vtest::load_dxbc_blob("shader_01_rva_123bc0.dxbc", &g_assets.sh01));
    T_CHECK(vtest::load_dxbc_blob("shader_02_rva_1253b0.dxbc", &g_assets.sh02));
    T_CHECK(vtest::load_dxbc_blob("shader_04_rva_131550.dxbc", &g_assets.sh04));
    T_CHECK(vtest::load_dxbc_blob("shader_09_rva_152ae0.dxbc", &g_assets.sh09));
    T_CHECK(vtest::load_dxbc_blob("shader_10_rva_17c0e0.dxbc", &g_assets.sh10));
    T_CHECK(vtest::load_dxbc_blob("shader_11_rva_180020.dxbc", &g_assets.sh11));
    T_CHECK(vtest::load_dxbc_blob("shader_12_rva_1860b0.dxbc", &g_assets.sh12));
    T_CHECK(vtest::load_dxbc_blob("shader_14_rva_18e5c0.dxbc", &g_assets.sh14));
    T_CHECK(vtest::load_dxbc_blob("shader_15_rva_18fae0.dxbc", &g_assets.sh15));
    T_CHECK(vtest::load_dxbc_blob("shader_16_rva_192420.dxbc", &g_assets.sh16));
    T_CHECK(vtest::load_dxbc_blob("shader_18_rva_195a70.dxbc", &g_assets.sh18));
    T_CHECK(vtest::load_dxbc_blob("shader_19_rva_197760.dxbc", &g_assets.sh19));
    T_CHECK(vtest::load_dxbc_blob("shader_20_rva_19a840.dxbc", &g_assets.sh20));
    T_CHECK(vtest::load_dxbc_blob("shader_21_rva_1aab30.dxbc", &g_assets.sh21));
    T_CHECK(vtest::load_dxbc_blob("shader_24_rva_1ae650.dxbc", &g_assets.sh24));
    T_CHECK(vtest::load_dxbc_blob("shader_25_rva_1b2b00.dxbc", &g_assets.sh25));
}

// ---------------------------------------------------------------------------
// D3D12 Hook Harness driving REAL win_d3d12 + d3d12/* + d3d_overlay + bc7
// ---------------------------------------------------------------------------

struct FramePlan {
    int render_w = 1920, render_h = 1080;
    float vp_x = 0.0f, vp_y = 0.0f;
    CameraSpec cam = {{0.0f, 2.0f, 1.0f}, {0.0f, 0.0f, 0.2f}, 55.0f, 0.05f, 5000.0f};
    float suit_origin[3] = {0.0f, 0.0f, 0.0f};
    bool draw_suit = true;
    bool use_hers = false;
    bool all_7_groups = true;
    const std::vector<uint32_t>* custom_indices = nullptr;
    const std::vector<vtest::SuitVertex>* custom_verts = nullptr;
    bool run_shadow = true;
    bool mode_forming = false;
    float form_progress = 0.55f;
    bool mode_damaged = false;
    bool draw_thrusters = false;
    bool jets_zero_len = false;
    bool draw_veil = false;
    bool draw_sparks = false;
    bool draw_repair_motes = false;
    bool draw_composite_vfx = false;
    bool draw_hud = false;
    bool hud_upload_atlas = false;
    bool use_custom_sun = false;
    float sun_dir[3] = {0.48f, -0.58f, 0.66f};
    float sun_reach = 1.0f;
    float depth_tol_m = 0.0f;
    float part_tol_m = 0.0f;
    bool simulate_env_capture_copy = false;
    std::vector<HudVertex> hud_verts;
    HudC hud_c{};
    // Optional explicit SwapChain::ResizeBuffers call inside Present hook
    uint32_t explicit_resize_w = 0, explicit_resize_h = 0;
    // Observed swapchain & RT dims inside Present hook
    uint32_t seen_bb_w = 0, seen_bb_h = 0;
};

struct D3dHarness {
    MsFn<int32_t, ComObj*, uint32_t, uint32_t> orig_present = nullptr;
    void** hooked_vtbl = nullptr;
    ComObj* dev = nullptr;
    ComObj* alloc = nullptr;
    ComObj* cl = nullptr;
    ComObj* rs_suit = nullptr;
    ComObj* rs_comp = nullptr;
    ComObj* rs_hud = nullptr;
    ComObj* pso_shadow = nullptr;
    ComObj* pso_solid = nullptr;
    ComObj* pso_shell = nullptr;
    ComObj* pso_forming = nullptr;
    ComObj* pso_damaged = nullptr;
    ComObj* pso_sparks = nullptr;
    ComObj* pso_dmg_sparks = nullptr;
    ComObj* pso_cs_comp = nullptr;
    ComObj* pso_blit = nullptr;
    ComObj* pso_hud = nullptr;
    ComObj* rtv_heap = nullptr;
    ComObj* dsv_heap = nullptr;
    ComObj* srv_heap = nullptr;
    uint32_t inc = 0;

    // Static geometry upload buffers
    ComObj* vb_it = nullptr;
    ComObj* vb_hers = nullptr;
    ComObj* ib_suit = nullptr;
    ComObj* vb_custom = nullptr;
    ComObj* ib_custom = nullptr;
    ComObj* vb_hud = nullptr;
    ComObj* ib_hud = nullptr;
    ComObj* cb_suit = nullptr;
    ComObj* bones_now = nullptr;
    ComObj* bones_before = nullptr;
    ComObj* spark_buf = nullptr;

    // Render targets (recreated when render_w/render_h changes)
    int rt_w = 0, rt_h = 0;
    ComObj* tex_suit_col = nullptr;
    ComObj* tex_suit_mv = nullptr;
    ComObj* tex_suit_dsv = nullptr;
    ComObj* tex_shell_dsv = nullptr;
    ComObj* tex_comp_uav = nullptr;
    ComObj* tex_shadow = nullptr;

    // Full 1024x10304 R8_UNORM HUD atlas + upload scratch + env-capture Tex2D (0x33dc30)
    ComObj* tex_atlas = nullptr;
    ComObj* buf_atlas_up = nullptr;
    ComObj* tex_env_capture = nullptr;
    bool atlas_inited = false;

    FramePlan* active_plan = nullptr;

    void ensure_rts(int w, int h) {
        if (rt_w == w && rt_h == h && tex_suit_col) return;
        com_release(tex_suit_col);
        com_release(tex_suit_mv);
        com_release(tex_suit_dsv);
        com_release(tex_shell_dsv);
        com_release(tex_comp_uav);
        rt_w = w; rt_h = h;
        tex_suit_col  = make_tex2d(dev, w, h, kFmtR16G16B16A16Float, 0x1u | 0x4u); // ALLOW_RT | ALLOW_UAV
        tex_suit_mv   = make_tex2d(dev, w, h, kFmtR16G16Float, 0x1u);
        tex_suit_dsv  = make_tex2d(dev, w, h, kFmtD32Float, 0x2u);
        tex_shell_dsv = make_tex2d(dev, w, h, kFmtD32Float, 0x2u);
        tex_comp_uav  = make_tex2d(dev, w, h, kFmtR16G16B16A16Float, 0x1u | 0x4u);
        if (!tex_shadow) tex_shadow = make_tex2d(dev, 512, 512, kFmtD32Float, 0x2u);

        CpuHandle rtv0 = cpu_start(rtv_heap);
        // RTV[0] = suit color, RTV[1] = suit MV, RTV[2] = backbuffer (bound per frame)
        com_call<void>(dev, 20, tex_suit_col, nullptr, rtv0);
        com_call<void>(dev, 20, tex_suit_mv, nullptr, CpuHandle{rtv0.ptr + inc});

        CpuHandle dsv0 = cpu_start(dsv_heap);
        // DSV[0] = suit DSV, DSV[1] = shell DSV, DSV[2] = shadow DSV
        com_call<void>(dev, 21, tex_suit_dsv, nullptr, dsv0);
        com_call<void>(dev, 21, tex_shell_dsv, nullptr, CpuHandle{dsv0.ptr + inc});
        com_call<void>(dev, 21, tex_shadow, nullptr, CpuHandle{dsv0.ptr + 2ull * inc});

        // SRV/UAV heap slots:
        // [0..1] suit table (t2 = suit_col or round_him, t3 = shadow)
        // [2..3] composite blit table (t2 = tex_comp_uav / suit_col, t3 = shadow)
        // [4..5] hud table (t0 = tex_atlas, t1 = null/depth)
        // [8..19] compute table: t0..t8 (9 SRVs) + u0..u2 (3 UAVs)
        CpuHandle srv0 = cpu_start(srv_heap);
        SrvDesc sd{}; sd.dim = 4; sd.map = 0x1688u; sd.tex = {0, 1, 0, 0.f};
        sd.fmt = kFmtR16G16B16A16Float;
        com_call<void>(dev, 18, tex_suit_col, &sd, CpuHandle{srv0.ptr + 0ull * inc});
        sd.fmt = kFmtD32Float;
        com_call<void>(dev, 18, tex_shadow, &sd, CpuHandle{srv0.ptr + 1ull * inc});

        sd.fmt = kFmtR16G16B16A16Float;
        com_call<void>(dev, 18, tex_comp_uav, &sd, CpuHandle{srv0.ptr + 2ull * inc});
        sd.fmt = kFmtD32Float;
        com_call<void>(dev, 18, tex_shadow, &sd, CpuHandle{srv0.ptr + 3ull * inc});

        // Compute table at slot 8: t0..t8 (8..16), u0..u2 (17..19)
        // In shader_09: t3 = suit_col (slot 8+3=11), t5 = suit_dsv (slot 8+5=13), u0 = comp_uav (slot 8+9=17)
        sd.fmt = kFmtR16G16B16A16Float;
        com_call<void>(dev, 18, tex_suit_col, &sd, CpuHandle{srv0.ptr + 11ull * inc});
        sd.fmt = kFmtD32Float;
        com_call<void>(dev, 18, tex_suit_dsv, &sd, CpuHandle{srv0.ptr + 13ull * inc});
        com_call<void>(dev, 19, tex_comp_uav, nullptr, nullptr, CpuHandle{srv0.ptr + 17ull * inc});
    }

    void init_device_objects(ComObj* device) {
        if (dev) return;
        dev = device;
        com_call<uint32_t>(dev, 1); // AddRef

        T_EQ(com_call<int32_t>(dev, 9, 0u, nullptr, reinterpret_cast<void**>(&alloc)), 0);
        T_EQ(com_call<int32_t>(dev, 12, 0u, 0u, alloc, nullptr, nullptr, reinterpret_cast<void**>(&cl)), 0);
        com_call<int32_t>(cl, 9); // Close initially

        HeapDesc hd{2, 8, 0, 0}; // RTV
        T_EQ(com_call<int32_t>(dev, 14, &hd, nullptr, reinterpret_cast<void**>(&rtv_heap)), 0);
        hd = {3, 8, 0, 0}; // DSV
        T_EQ(com_call<int32_t>(dev, 14, &hd, nullptr, reinterpret_cast<void**>(&dsv_heap)), 0);
        hd = {0, 32, 1, 0}; // CBV_SRV_UAV
        T_EQ(com_call<int32_t>(dev, 14, &hd, nullptr, reinterpret_cast<void**>(&srv_heap)), 0);
        inc = com_call<uint32_t>(dev, 15, 0u);

        // Create root signatures from real DXBC blobs
        T_EQ(com_call<int32_t>(dev, 16, 0u, g_assets.sh18.data(), g_assets.sh18.size(), nullptr, reinterpret_cast<void**>(&rs_suit)), 0);
        T_EQ(com_call<int32_t>(dev, 16, 0u, g_assets.sh09.data(), g_assets.sh09.size(), nullptr, reinterpret_cast<void**>(&rs_comp)), 0);
        T_EQ(com_call<int32_t>(dev, 16, 0u, g_assets.sh25.data(), g_assets.sh25.size(), nullptr, reinterpret_cast<void**>(&rs_hud)), 0);

        // Exact 32B suit input layout
        static const InputElem kSuitIL[5] = {
            {"POS",    0, 6,  0, 0,  0, 0},
            {"NOR",    0, 13, 0, 12, 0, 0},
            {"BONE",   0, 30, 0, 20, 0, 0},
            {"WEIGHT", 0, 28, 0, 24, 0, 0},
            {"KIND",   0, 30, 0, 28, 0, 0},
        };
        static const InputElem kHudIL[6] = {
            {"POS", 0, 16, 0, 0,  0, 0},
            {"UV",  0, 16, 0, 8,  0, 0},
            {"P",   0, 2,  0, 16, 0, 0},
            {"COL", 0, 28, 0, 32, 0, 0},
            {"Q",   0, 16, 0, 36, 0, 0},
            {"ON",  0, 16, 0, 44, 0, 0},
        };

        auto make_suit_pso = [&](const std::vector<uint8_t>& vs, const std::vector<uint8_t>* ps,
                                 uint32_t cull, uint32_t depth_fn, uint32_t nrts, bool additive = false) -> ComObj* {
            GfxPsoDesc d{};
            d.rs = rs_suit;
            d.vs = {vs.data(), vs.size()};
            if (ps) d.ps = {ps->data(), ps->size()};
            d.blend.rt[0].mask = 0xFu;
            if (additive) {
                d.blend.rt[0].en = 1;
                d.blend.rt[0].sb = 2; d.blend.rt[0].db = 2; d.blend.rt[0].bo = 1; // ONE, ONE, ADD
                d.blend.rt[0].sba = 2; d.blend.rt[0].dba = 2; d.blend.rt[0].boa = 1;
            }
            d.smask = 0xFFFFFFFFu;
            d.rast.fill = 3; d.rast.cull = cull; d.rast.dclip = 1;
            d.ds_st.den = depth_fn ? 1 : 0;
            d.ds_st.dwm = additive ? 0 : 1;
            d.ds_st.dfn = depth_fn;
            d.il = {kSuitIL, 5, 0};
            d.topo = 3; // TRIANGLE
            d.nrts = nrts;
            if (nrts >= 1) d.rtv_fmts[0] = kFmtR16G16B16A16Float;
            if (nrts >= 2) d.rtv_fmts[1] = kFmtR16G16Float;
            d.dsv_fmt = kFmtD32Float;
            d.sample = {1, 0};
            ComObj* pso = nullptr;
            T_EQ(com_call<int32_t>(dev, 10, &d, nullptr, reinterpret_cast<void**>(&pso)), 0);
            return pso;
        };

        // Main suit PSOs: CullMode=NONE(1), Reverse-Z GREATER(5)!
        pso_shadow  = make_suit_pso(g_assets.sh16, nullptr, 2 /*FRONT*/, 2 /*LESS*/, 0);
        pso_solid   = make_suit_pso(g_assets.sh18, &g_assets.sh10, 1 /*NONE*/, 5 /*GREATER*/, 2);
        pso_shell   = make_suit_pso(g_assets.sh01, nullptr, 1 /*NONE*/, 5 /*GREATER*/, 0);
        pso_forming = make_suit_pso(g_assets.sh04, &g_assets.sh02, 1 /*NONE*/, 5 /*GREATER*/, 2);
        pso_damaged = make_suit_pso(g_assets.sh21, &g_assets.sh20, 1 /*NONE*/, 5 /*GREATER*/, 2);
        pso_dmg_sparks = make_suit_pso(g_assets.sh19, &g_assets.sh14, 1 /*NONE*/, 5 /*GREATER*/, 1, true);

        // Procedural instanced sparks (shader_15 + shader_14, no vertex layout)
        {
            GfxPsoDesc d{};
            d.rs = rs_suit;
            d.vs = {g_assets.sh15.data(), g_assets.sh15.size()};
            d.ps = {g_assets.sh14.data(), g_assets.sh14.size()};
            d.blend.rt[0] = {1, 0, 2, 2, 1, 2, 2, 1, 0, 0xFu, {}};
            d.smask = 0xFFFFFFFFu;
            d.rast.fill = 3; d.rast.cull = 1;
            d.ds_st.den = 1; d.ds_st.dwm = 0; d.ds_st.dfn = 5;
            d.topo = 3; d.nrts = 1; d.rtv_fmts[0] = kFmtR16G16B16A16Float; d.dsv_fmt = kFmtD32Float;
            d.sample = {1, 0};
            T_EQ(com_call<int32_t>(dev, 10, &d, nullptr, reinterpret_cast<void**>(&pso_sparks)), 0);
        }

        // Composite compute PSO (shader_09)
        {
            ComputePsoDesc cd{};
            cd.rs = rs_comp;
            cd.cs = {g_assets.sh09.data(), g_assets.sh09.size()};
            T_EQ(com_call<int32_t>(dev, 11, &cd, nullptr, reinterpret_cast<void**>(&pso_cs_comp)), 0);
        }

        // Finished-picture blit PSO (shader_12 + shader_11)
        {
            GfxPsoDesc d{};
            d.rs = rs_suit;
            d.vs = {g_assets.sh12.data(), g_assets.sh12.size()};
            d.ps = {g_assets.sh11.data(), g_assets.sh11.size()};
            d.blend.rt[0].mask = 0xFu;
            d.smask = 0xFFFFFFFFu;
            d.rast.fill = 3; d.rast.cull = 1;
            d.ds_st.den = 0;
            d.topo = 3; d.nrts = 1; d.rtv_fmts[0] = kFmtR8G8B8A8Unorm;
            d.sample = {1, 0};
            T_EQ(com_call<int32_t>(dev, 10, &d, nullptr, reinterpret_cast<void**>(&pso_blit)), 0);
        }

        // HUD PSO (shader_25 + shader_24): premultiplied ONE, INV_SRC_ALPHA, CullMode=NONE, DepthEnable=FALSE
        {
            GfxPsoDesc d{};
            d.rs = rs_hud;
            d.vs = {g_assets.sh25.data(), g_assets.sh25.size()};
            d.ps = {g_assets.sh24.data(), g_assets.sh24.size()};
            d.blend.rt[0] = {1, 0, 2 /*ONE*/, 6 /*INV_SRC_ALPHA*/, 1 /*ADD*/, 2, 6, 1, 0, 0xFu, {}};
            d.smask = 0xFFFFFFFFu;
            d.rast.fill = 3; d.rast.cull = 1;
            d.ds_st.den = 0;
            d.il = {kHudIL, 6, 0};
            d.topo = 3; d.nrts = 1; d.rtv_fmts[0] = kFmtR8G8B8A8Unorm;
            d.sample = {1, 0};
            T_EQ(com_call<int32_t>(dev, 10, &d, nullptr, reinterpret_cast<void**>(&pso_hud)), 0);
        }

        // Upload VSU5 & VSL1 suit buffers
        const size_t vb_bytes = g_assets.suit_it.verts.size() * sizeof(vtest::SuitVertex);
        const size_t ib_bytes = g_assets.suit_it.indices.size() * sizeof(uint32_t);
        vb_it = make_buffer(dev, vb_bytes);
        std::memcpy(map_res(vb_it), g_assets.suit_it.verts.data(), vb_bytes);
        vb_hers = make_buffer(dev, vb_bytes);
        std::memcpy(map_res(vb_hers), g_assets.suit_hers.verts.data(), vb_bytes);
        ib_suit = make_buffer(dev, ib_bytes);
        std::memcpy(map_res(ib_suit), g_assets.suit_it.indices.data(), ib_bytes);

        vb_custom = make_buffer(dev, 65536 * sizeof(vtest::SuitVertex));
        ib_custom = make_buffer(dev, 450000 * 3 * sizeof(uint32_t));
        cb_suit = make_buffer(dev, 4096);
        bones_now = make_buffer(dev, 0x3000);
        bones_before = make_buffer(dev, 0x3000);
        spark_buf = make_buffer(dev, 0x600);

        // HUD dynamic VB (15k quads) + static R16_UINT IB
        vb_hud = make_buffer(dev, 60000 * sizeof(HudVertex));
        ib_hud = make_buffer(dev, 90000 * sizeof(uint16_t));
        uint16_t* hi = static_cast<uint16_t*>(map_res(ib_hud));
        for (uint32_t q = 0; q < 15000; q++) {
            const uint16_t base = static_cast<uint16_t>(q * 4);
            hi[q * 6 + 0] = base + 0; hi[q * 6 + 1] = base + 1; hi[q * 6 + 2] = base + 2;
            hi[q * 6 + 3] = base + 0; hi[q * 6 + 4] = base + 2; hi[q * 6 + 5] = base + 3;
        }

        // Full 1024 x 10304 R8_UNORM HUD font/silhouette atlas!
        tex_atlas = make_tex2d(dev, 1024, 10304, kFmtR8Unorm, 0);
        buf_atlas_up = make_buffer(dev, 1024 * 512); // staging for dirty-rect uploads
        tex_env_capture = make_tex2d(dev, 1920, 1080, kFmtR8G8B8A8Unorm, 0); // matches VIronMan 0x33dc30!
        CpuHandle srv0 = cpu_start(srv_heap);
        SrvDesc sd{}; sd.fmt = kFmtR8Unorm; sd.dim = 4; sd.map = 0x1688u; sd.tex = {0, 1, 0, 0.f};
        com_call<void>(dev, 18, tex_atlas, &sd, CpuHandle{srv0.ptr + 4ull * inc});
    }

    void release_all() {
        if (hooked_vtbl && orig_present) {
            hooked_vtbl[8] = reinterpret_cast<void*>(orig_present);
            hooked_vtbl = nullptr;
            orig_present = nullptr;
        }
        com_release(tex_atlas); com_release(buf_atlas_up); com_release(tex_env_capture);
        com_release(tex_suit_col); com_release(tex_suit_mv);
        com_release(tex_suit_dsv); com_release(tex_shell_dsv);
        com_release(tex_comp_uav); com_release(tex_shadow);
        com_release(vb_it); com_release(vb_hers); com_release(ib_suit);
        com_release(vb_custom); com_release(ib_custom);
        com_release(vb_hud); com_release(ib_hud);
        com_release(cb_suit); com_release(bones_now); com_release(bones_before); com_release(spark_buf);
        com_release(pso_shadow); com_release(pso_solid); com_release(pso_shell);
        com_release(pso_forming); com_release(pso_damaged); com_release(pso_sparks);
        com_release(pso_dmg_sparks); com_release(pso_cs_comp); com_release(pso_blit); com_release(pso_hud);
        com_release(rs_suit); com_release(rs_comp); com_release(rs_hud);
        com_release(rtv_heap); com_release(dsv_heap); com_release(srv_heap);
        com_release(cl); com_release(alloc); com_release(dev);
        rt_w = rt_h = 0;
        atlas_inited = false;
    }
};

D3dHarness g_h;

// Helper to upload a subrect into the 1024x10304 R8_UNORM atlas via real D3D12 CopyTextureRegion
void record_atlas_upload(ComObj* cl, const uint8_t* src_r8, uint32_t w, uint32_t h,
                         uint32_t dst_x, uint32_t dst_y, uint32_t buf_offset) {
    const uint32_t pitch = (w + 255u) & ~255u;
    uint8_t* dst = static_cast<uint8_t*>(map_res(g_h.buf_atlas_up)) + buf_offset;
    for (uint32_t y = 0; y < h; y++) {
        std::memcpy(dst + static_cast<size_t>(y) * pitch, src_r8 + static_cast<size_t>(y) * w, w);
    }
    TexCopyLoc dst_loc{}; dst_loc.res = g_h.tex_atlas; dst_loc.type = 0; dst_loc.sub = 0;
    TexCopyLoc src_loc{}; src_loc.res = g_h.buf_atlas_up; src_loc.type = 1;
    src_loc.placed = {buf_offset, {kFmtR8Unorm, w, h, 1, pitch}};
    D3dBox box{0, 0, 0, w, h, 1};
    com_call<void>(cl, 16, &dst_loc, dst_x, dst_y, 0u, &src_loc, &box);
}

// Rasterize a string using REAL repo Selawik TTF into an R8 buffer
void rasterize_text_r8(const char* text, float px_size, std::vector<uint8_t>* out, int* out_w, int* out_h) {
    init_hud_fonts();
    web::Style st{};
    st.font = px_size;
    st.weight = 700;
    const int H = static_cast<int>(std::ceil(px_size * 1.4f));
    const int W = std::max(32, static_cast<int>(std::ceil(web::text_width(text, st))) + 16);
    out->assign(static_cast<size_t>(W) * H, 0);
    float pen_x = 4.0f;
    const float base_y = px_size * 1.05f;
    for (const char* p = text; *p; p++) {
        const uint32_t ch = static_cast<uint8_t>(*p);
        const web::Mask* m = web::glyph(ch, st, 1.f, 1.f, pen_x);
        if (m && m->w > 0 && m->h > 0) {
            const int ox = static_cast<int>(std::floor(pen_x)) + m->x;
            const int oy = static_cast<int>(std::floor(base_y)) + m->y;
            for (int y = 0; y < m->h; y++) {
                const int dy = oy + y;
                if (dy < 0 || dy >= H) continue;
                for (int x = 0; x < m->w; x++) {
                    const int dx = ox + x;
                    if (dx < 0 || dx >= W) continue;
                    const uint8_t c = m->cover[static_cast<size_t>(y) * m->w + x];
                    uint8_t& dst = (*out)[static_cast<size_t>(dy) * W + dx];
                    if (c > dst) dst = c;
                }
            }
        }
        pen_x += web::char_width(ch, st);
    }
    *out_w = W;
    *out_h = H;
}

// Build a clean humanoid Integrity Silhouette in R8 with encoded part IDs 1..7 (via v = round(id / 7.96875 * 255))
void build_integrity_silhouette_r8(std::vector<uint8_t>* out, int w, int h) {
    out->assign(static_cast<size_t>(w) * h, 0);
    auto enc = [](int id) -> uint8_t {
        const int v = static_cast<int>(std::lround(static_cast<double>(id) * 255.0 / 7.96875));
        return static_cast<uint8_t>(std::clamp(v, 0, 255));
    };
    auto fill_rect = [&](int x0, int y0, int x1, int y1, int id) {
        for (int y = std::max(0, y0); y < std::min(h, y1); y++)
            for (int x = std::max(0, x0); x < std::min(w, x1); x++)
                (*out)[static_cast<size_t>(y) * w + x] = enc(id);
    };
    // Part IDs: 2=head, 3=torso, 4=left arm, 5=right arm, 6=left leg, 7=right leg
    fill_rect(w * 38 / 100, h * 4 / 100,  w * 62 / 100, h * 19 / 100, 2); // head
    fill_rect(w * 30 / 100, h * 21 / 100, w * 70 / 100, h * 54 / 100, 3); // chest/torso
    fill_rect(w * 12 / 100, h * 23 / 100, w * 28 / 100, h * 58 / 100, 4); // L arm
    fill_rect(w * 72 / 100, h * 23 / 100, w * 88 / 100, h * 58 / 100, 5); // R arm
    fill_rect(w * 31 / 100, h * 56 / 100, w * 48 / 100, h * 95 / 100, 6); // L leg
    fill_rect(w * 52 / 100, h * 56 / 100, w * 69 / 100, h * 95 / 100, 7); // R leg
}

VP_MS int32_t test_present_hook(ComObj* sc, uint32_t sync, uint32_t flags) {
    if (!g_h.active_plan) return g_h.orig_present(sc, sync, flags);
    FramePlan& plan = *g_h.active_plan;

    ComObj* device = nullptr;
    T_EQ(com_call<int32_t>(sc, 7, nullptr, reinterpret_cast<void**>(&device)), 0);
    g_h.init_device_objects(device);
    com_release(device);

    if (plan.explicit_resize_w && plan.explicit_resize_h) {
        T_EQ(com_call<int32_t>(sc, 13, 2u, plan.explicit_resize_w, plan.explicit_resize_h,
                               kFmtR8G8B8A8Unorm, 0u), 0);
    }

    // Grab backbuffer & verify desc dimensions
    const uint32_t bb_idx = com_call<uint32_t>(sc, 36);
    ComObj* bb = nullptr;
    T_EQ(com_call<int32_t>(sc, 9, bb_idx, nullptr, reinterpret_cast<void**>(&bb)), 0);
    const ResDesc bbd = res_desc(bb);
    plan.seen_bb_w = static_cast<uint32_t>(bbd.w);
    plan.seen_bb_h = bbd.h;

    // Grab queue from swapchain + 0x8 (exact VIronMan.asi offset discovery!)
    ComObj* queue = nullptr;
    std::memcpy(&queue, reinterpret_cast<const uint8_t*>(sc) + 8, sizeof(queue));
    T_CHECK(queue != nullptr);

    g_h.ensure_rts(plan.render_w, plan.render_h);

    // Bind backbuffer RTV into RTV[2]
    CpuHandle rtv0 = cpu_start(g_h.rtv_heap);
    CpuHandle rtv_bb{rtv0.ptr + 2ull * g_h.inc};
    com_call<void>(g_h.dev, 20, bb, nullptr, rtv_bb);

    // Prepare cbuffer K + camera-relative bones
    SuitK K{};
    fill_suit_k(&K, plan.cam, plan.render_w, plan.render_h, plan.vp_x, plan.vp_y,
                plan.use_custom_sun ? plan.sun_dir : nullptr, plan.sun_reach);
    if (plan.mode_forming) {
        K.form[0] = plan.form_progress; // wave progress in [0..1]
        K.form[1] = 0.08f;              // rim width
        K.form[2] = 0.25f;              // active forming linear-metre tolerance (0.25m)
        K.from[0] = -plan.cam.pos[0]; K.from[1] = -plan.cam.pos[1]; K.from[2] = 0.35f - plan.cam.pos[2];
    } else if (plan.depth_tol_m > 0.0f) {
        K.form[2] = plan.depth_tol_m;
    }
    if (plan.part_tol_m > 0.0f) {
        K.part[2] = plan.part_tol_m;
    }
    if (plan.mode_damaged || plan.draw_repair_motes) {
        // 8 heated battle-damage crack impact sites across chest, shoulders, helmet
        const float sites[8][4] = {
            { 0.00f, -0.10f,  0.35f, 0.95f},
            { 0.14f, -0.08f,  0.42f, 0.85f},
            {-0.15f, -0.08f,  0.40f, 0.90f},
            { 0.05f, -0.12f,  0.66f, 0.80f},
            {-0.08f,  0.12f,  0.38f, 0.90f},
            { 0.12f,  0.12f,  0.30f, 0.85f},
            { 0.00f,  0.11f,  0.10f, 0.75f},
            {-0.22f,  0.00f,  0.45f, 0.80f},
        };
        for (int i = 0; i < 8; i++) std::memcpy(K.sick[i], sites[i], 16);
    }
    if (plan.draw_thrusters || plan.draw_composite_vfx) {
        // Exact shader_09 L4277-4790 nozzle units:
        //   jet[j].w    = nozzle radius in metres (~0.042m palms, ~0.055m boots)
        //   jet_to[j].w = plume length in metres (~0.85m palms, ~1.35m boots; 0 = OFF!)
        const float ox = plan.suit_origin[0] - plan.cam.pos[0];
        const float oy = plan.suit_origin[1] - plan.cam.pos[1];
        const float oz = plan.suit_origin[2] - plan.cam.pos[2];
        const float jpos[4][4] = {
            {ox - 0.45f, oy + 0.02f, oz - 0.10f, 0.045f},
            {ox + 0.45f, oy + 0.02f, oz - 0.10f, 0.045f},
            {ox - 0.16f, oy + 0.02f, oz - 1.15f, 0.055f},
            {ox + 0.16f, oy + 0.02f, oz - 1.15f, 0.055f},
        };
        const float lp = plan.jets_zero_len ? 0.0f : 0.85f;
        const float lb = plan.jets_zero_len ? 0.0f : 1.35f;
        const float jdir[4][4] = {
            {-0.18f, 0.05f, -0.98f, lp},
            { 0.18f, 0.05f, -0.98f, lp},
            {-0.05f, 0.05f, -0.99f, lb},
            { 0.05f, 0.05f, -0.99f, lb},
        };
        for (int i = 0; i < 4; i++) {
            std::memcpy(K.jet[i], jpos[i], 16);
            std::memcpy(K.jet_to[i], jdir[i], 16);
            std::memcpy(K.jet0[i], jpos[i], 16);
            std::memcpy(K.jet0_to[i], jdir[i], 16);
        }
    }
    if (plan.draw_veil) {
        // Exact shader_09 L4792-4960 veil OBB slipstream around shoulders & fingertips
        const float ox = plan.suit_origin[0] - plan.cam.pos[0];
        const float oy = plan.suit_origin[1] - plan.cam.pos[1];
        const float oz = plan.suit_origin[2] - plan.cam.pos[2];
        K.veil[0] = ox; K.veil[1] = oy; K.veil[2] = oz + 0.10f; K.veil[3] = 0.85f;
        K.veil_to[0] = 0.0f; K.veil_to[1] = 0.25f; K.veil_to[2] = -0.968f; K.veil_to[3] = 1.40f;
        K.veil_side[0] = 1.0f; K.veil_side[1] = 0.0f; K.veil_side[2] = 0.0f; K.veil_side[3] = 0.55f;
        K.veil_up[0] = 0.0f; K.veil_up[1] = 0.968f; K.veil_up[2] = 0.25f; K.veil_up[3] = 0.35f;
    }
    if (plan.draw_composite_vfx) {
        const float ox = plan.suit_origin[0] - plan.cam.pos[0];
        const float oy = plan.suit_origin[1] - plan.cam.pos[1];
        const float oz = plan.suit_origin[2] - plan.cam.pos[2];
        // Supersonic vapor trail points trailing downward-back
        for (int i = 0; i < 16; i++) {
            const float t = static_cast<float>(i) / 15.0f;
            K.way[i][0] = ox - 0.35f - t * 0.4f;
            K.way[i][1] = oy + t * 0.6f;
            K.way[i][2] = oz - 0.1f - t * 1.4f;
            K.way[i][3] = 0.14f * (1.0f - t * 0.5f);
        }
        K.way_much[0][0] = 1.0f; K.way_much[0][1] = 16.0f;
        // Mach shock cone around torso
        K.cone[0] = ox; K.cone[1] = oy; K.cone[2] = oz + 0.15f; K.cone[3] = 0.85f;
        K.cone_to[0] = 0.0f; K.cone_to[1] = 0.0f; K.cone_to[2] = 1.0f; K.cone_to[3] = 0.9f;
    }

    std::memcpy(map_res(g_h.cb_suit), &K, sizeof(K));
    fill_identity_bones(static_cast<float*>(map_res(g_h.bones_now)), plan.cam.pos, plan.suit_origin);
    fill_identity_bones(static_cast<float*>(map_res(g_h.bones_before)), plan.cam.pos, plan.suit_origin);

    if (plan.draw_sparks) {
        // Exact shader_15 64-byte impact burst layout: [0..2]=pos, [3]=age, [8..10]=normal, [11]=seed, [12..14]=vel, [15]=scale
        float* sp = static_cast<float*>(map_res(g_h.spark_buf));
        std::memset(sp, 0, 0x600);
        const float ox = plan.suit_origin[0] - plan.cam.pos[0];
        const float oy = plan.suit_origin[1] - plan.cam.pos[1];
        const float oz = plan.suit_origin[2] - plan.cam.pos[2];
        for (int i = 0; i < 6; i++) {
            const float ang = static_cast<float>(i) * 1.047f;
            float* s = sp + i * 16;
            s[0] = ox + std::cos(ang) * 0.22f;
            s[1] = oy - 0.15f;
            s[2] = oz + 0.22f + std::sin(ang) * 0.22f;
            s[3] = 0.14f + 0.04f * static_cast<float>(i % 3); // active burst age in (0, 0.70s)
            s[8] = std::cos(ang) * 0.7f;
            s[9] = -0.6f;
            s[10] = std::sin(ang) * 0.4f;
            s[11] = 17.3f + static_cast<float>(i) * 9.7f;
            s[12] = std::cos(ang) * 1.2f;
            s[13] = -0.5f;
            s[14] = 0.8f;
            s[15] = 1.0f;
        }
    }

    // Record command list
    com_call<int32_t>(g_h.alloc, 8); // Reset allocator
    com_call<int32_t>(g_h.cl, 10, g_h.alloc, nullptr); // Reset CL

    // Upload dirty-rect glyphs & integrity silhouette into 1024x10304 R8_UNORM atlas if requested
    if (plan.hud_upload_atlas) {
        std::vector<uint8_t> txt1, txt2, sil_ids, sil_alpha;
        int w1 = 0, h1 = 0, w2 = 0, h2 = 0;
        rasterize_text_r8("F.R.I.D.A.Y. // MK-85", 28.0f, &txt1, &w1, &h1);
        rasterize_text_r8("MACH 1.25  ALT 1420 FT  N 000", 24.0f, &txt2, &w2, &h2);
        build_integrity_silhouette_r8(&sil_ids, 96, 224);
        sil_alpha.resize(sil_ids.size());
        for (size_t i = 0; i < sil_ids.size(); i++) sil_alpha[i] = sil_ids[i] ? 255u : 0u;
        // Dirty rect #1 near top (y=16)
        record_atlas_upload(g_h.cl, txt1.data(), static_cast<uint32_t>(w1), static_cast<uint32_t>(h1), 16, 16, 0);
        // Dirty rect #2 DEEP in atlas (y=9200 > 8192!) to catch 8192 height clamping!
        record_atlas_upload(g_h.cl, txt2.data(), static_cast<uint32_t>(w2), static_cast<uint32_t>(h2), 16, 9200, 128 * 1024);
        // Dirty rect #3 Integrity Silhouette coverage mask at (512, 16) + part-ID map at (640, 16) (offset = to_part.w = 128)
        record_atlas_upload(g_h.cl, sil_alpha.data(), 96, 224, 512, 16, 256 * 1024);
        record_atlas_upload(g_h.cl, sil_ids.data(), 96, 224, 640, 16, 320 * 1024);
        g_h.atlas_inited = true;
    }

    // Simulate VIronMan dis_suit_draw_finished.asm:636 per-frame CopyTextureRegion(0x33dc30, backbuffer)
    if (plan.simulate_env_capture_copy && g_h.tex_env_capture) {
        TexCopyLoc dst_loc{}; dst_loc.res = g_h.tex_env_capture; dst_loc.type = 0; dst_loc.sub = 0;
        TexCopyLoc src_loc{}; src_loc.res = bb; src_loc.type = 0; src_loc.sub = 0;
        const uint32_t cw = std::min<uint32_t>(plan.seen_bb_w, 1920u);
        const uint32_t ch = std::min<uint32_t>(plan.seen_bb_h, 1080u);
        D3dBox box{0, 0, 0, cw, ch, 1};
        com_call<void>(g_h.cl, 16, &dst_loc, 0u, 0u, 0u, &src_loc, &box);
    }

    // Clear swapchain backbuffer to transparent (0,0,0,0)
    const float kClearZero[4] = {0.f, 0.f, 0.f, 0.f};
    com_call<void>(g_h.cl, 48, rtv_bb, kClearZero, 0u, nullptr);

    GpuHandle srv_gpu = gpu_start(g_h.srv_heap);
    CpuHandle dsv0 = cpu_start(g_h.dsv_heap);

    if (plan.draw_suit) {
        ComObj* active_vb = plan.use_hers ? g_h.vb_hers : g_h.vb_it;
        uint32_t vb_sz = static_cast<uint32_t>(g_assets.suit_it.verts.size() * sizeof(vtest::SuitVertex));
        ComObj* active_ib = g_h.ib_suit;
        uint32_t ib_sz = static_cast<uint32_t>(g_assets.suit_it.indices.size() * sizeof(uint32_t));
        uint32_t draw_idx_count = plan.all_7_groups ? (g_assets.suit_it.total_tris * 3u)
                                                    : g_assets.suit_it.group_index_count[0];
        if (plan.custom_verts) {
            vb_sz = static_cast<uint32_t>(plan.custom_verts->size() * sizeof(vtest::SuitVertex));
            std::memcpy(map_res(g_h.vb_custom), plan.custom_verts->data(), vb_sz);
            active_vb = g_h.vb_custom;
        }
        if (plan.custom_indices) {
            ib_sz = static_cast<uint32_t>(plan.custom_indices->size() * sizeof(uint32_t));
            std::memcpy(map_res(g_h.ib_custom), plan.custom_indices->data(), ib_sz);
            active_ib = g_h.ib_custom;
            draw_idx_count = static_cast<uint32_t>(plan.custom_indices->size());
        }

        VbView vbv{gpu_va(active_vb), vb_sz, sizeof(vtest::SuitVertex)};
        IbView ibv{gpu_va(active_ib), ib_sz, kFmtR32Uint};

        // 1. Optional Shadow Map pass (512x512, standard-Z cleared to 1.0f)
        if (plan.run_shadow) {
            CpuHandle dsv_sh{dsv0.ptr + 2ull * g_h.inc};
            Viewport vp_sh{0.f, 0.f, 512.f, 512.f, 0.f, 1.f};
            Rect sc_sh{0, 0, 512, 512};
            com_call<void>(g_h.cl, 46, 0u, nullptr, 0, &dsv_sh);
            com_call<void>(g_h.cl, 47, dsv_sh, 1u, 1.0f, static_cast<uint8_t>(0), 0u, nullptr);
            com_call<void>(g_h.cl, 21, 1u, &vp_sh);
            com_call<void>(g_h.cl, 22, 1u, &sc_sh);
            com_call<void>(g_h.cl, 30, g_h.rs_suit);
            com_call<void>(g_h.cl, 25, g_h.pso_shadow);
            com_call<void>(g_h.cl, 38, 0u, gpu_va(g_h.cb_suit));
            com_call<void>(g_h.cl, 40, 1u, gpu_va(g_h.bones_now));
            com_call<void>(g_h.cl, 20, 4u); // TRIANGLELIST
            com_call<void>(g_h.cl, 44, 0u, 1u, &vbv);
            com_call<void>(g_h.cl, 43, &ibv);
            com_call<void>(g_h.cl, 13, draw_idx_count, 1u, 0u, 0, 0u);
        }

        // 2. Main Suit pass (Reverse-Z DSV cleared to 0.0f!)
        Viewport vp{0.f, 0.f, static_cast<float>(plan.render_w), static_cast<float>(plan.render_h), 0.f, 1.f};
        Rect sc_r{0, 0, plan.render_w, plan.render_h};
        CpuHandle suit_rtvs[2] = {rtv0, CpuHandle{rtv0.ptr + g_h.inc}};
        com_call<void>(g_h.cl, 46, 2u, suit_rtvs, 0, &dsv0);
        com_call<void>(g_h.cl, 48, suit_rtvs[0], kClearZero, 0u, nullptr);
        com_call<void>(g_h.cl, 47, dsv0, 1u, 0.0f, static_cast<uint8_t>(0), 0u, nullptr); // Reverse-Z clear = 0.0f!
        com_call<void>(g_h.cl, 21, 1u, &vp);
        com_call<void>(g_h.cl, 22, 1u, &sc_r);
        com_call<void>(g_h.cl, 30, g_h.rs_suit);
        com_call<void>(g_h.cl, 38, 0u, gpu_va(g_h.cb_suit));
        com_call<void>(g_h.cl, 40, 1u, gpu_va(g_h.bones_now));
        com_call<void>(g_h.cl, 40, 2u, gpu_va(g_h.bones_before));
        com_call<void>(g_h.cl, 32, 3u, srv_gpu); // t2, t3 (shadow)
        com_call<void>(g_h.cl, 20, 4u);
        com_call<void>(g_h.cl, 44, 0u, 1u, &vbv);
        com_call<void>(g_h.cl, 43, &ibv);

        if (plan.mode_forming) {
            // Optional shell prepass (shader_01) into 2nd DSV, then forming wave (shader_04 + shader_02)
            CpuHandle dsv_shell{dsv0.ptr + g_h.inc};
            com_call<void>(g_h.cl, 47, dsv_shell, 1u, 0.0f, static_cast<uint8_t>(0), 0u, nullptr);
            com_call<void>(g_h.cl, 46, 0u, nullptr, 0, &dsv_shell);
            com_call<void>(g_h.cl, 25, g_h.pso_shell);
            com_call<void>(g_h.cl, 13, draw_idx_count, 2u, 0u, 0, 0u);
            com_call<void>(g_h.cl, 46, 2u, suit_rtvs, 0, &dsv0);
            com_call<void>(g_h.cl, 25, g_h.pso_forming);
            com_call<void>(g_h.cl, 13, draw_idx_count, 1u, 0u, 0, 0u);
        } else if (plan.mode_damaged) {
            com_call<void>(g_h.cl, 25, g_h.pso_damaged);
            com_call<void>(g_h.cl, 13, draw_idx_count, 1u, 0u, 0, 0u);
        } else {
            com_call<void>(g_h.cl, 25, g_h.pso_solid);
            com_call<void>(g_h.cl, 13, draw_idx_count, 1u, 0u, 0, 0u);
        }

        // 3. Optional procedural sparks (shader_15 + shader_14 impact streaks, shader_19 + shader_14 nanotech motes)
        if (plan.draw_sparks) {
            com_call<void>(g_h.cl, 25, g_h.pso_sparks);
            com_call<void>(g_h.cl, 40, 1u, gpu_va(g_h.spark_buf));
            com_call<void>(g_h.cl, 12, 6u, 6u * 46u, 0u, 0u);
            com_call<void>(g_h.cl, 40, 1u, gpu_va(g_h.bones_now));
        }
        if (plan.draw_repair_motes) {
            com_call<void>(g_h.cl, 25, g_h.pso_dmg_sparks);
            com_call<void>(g_h.cl, 40, 1u, gpu_va(g_h.bones_now));
            com_call<void>(g_h.cl, 12, 6u, 120u, 0u, 0u);
        }

        // 4. Composite CS (shader_09): suit + volumetric trails + Mach cone + thruster halos -> comp_uav
        com_call<void>(g_h.cl, 29, g_h.rs_comp);
        com_call<void>(g_h.cl, 25, g_h.pso_cs_comp);
        com_call<void>(g_h.cl, 37, 0u, gpu_va(g_h.cb_suit));
        com_call<void>(g_h.cl, 31, 2u, GpuHandle{srv_gpu.ptr + 8ull * g_h.inc});
        com_call<void>(g_h.cl, 14, static_cast<uint32_t>((plan.render_w + 7) / 8),
                                   static_cast<uint32_t>((plan.render_h + 7) / 8), 1u);

        // 5. Finished-picture blit onto swapchain backbuffer (shader_12 + shader_11) honoring K.onto.xy!
        Viewport vp_bb{plan.vp_x, plan.vp_y, static_cast<float>(plan.render_w), static_cast<float>(plan.render_h), 0.f, 1.f};
        Rect sc_bb{static_cast<int32_t>(plan.vp_x), static_cast<int32_t>(plan.vp_y),
                   static_cast<int32_t>(plan.vp_x) + plan.render_w, static_cast<int32_t>(plan.vp_y) + plan.render_h};
        com_call<void>(g_h.cl, 46, 1u, &rtv_bb, 0, nullptr);
        com_call<void>(g_h.cl, 21, 1u, &vp_bb);
        com_call<void>(g_h.cl, 22, 1u, &sc_bb);
        com_call<void>(g_h.cl, 30, g_h.rs_suit);
        com_call<void>(g_h.cl, 25, g_h.pso_blit);
        com_call<void>(g_h.cl, 38, 0u, gpu_va(g_h.cb_suit));
        com_call<void>(g_h.cl, 32, 3u, GpuHandle{srv_gpu.ptr + 2ull * g_h.inc}); // t2 = comp_uav
        com_call<void>(g_h.cl, 20, 4u);
        com_call<void>(g_h.cl, 12, 3u, 1u, 0u, 0u); // 3-vert fullscreen triangle
    }

    // 6. Optional HUD pass (shader_25 + shader_24) in 1 DrawIndexedInstanced on full backbuffer!
    if (plan.draw_hud && !plan.hud_verts.empty()) {
        const uint32_t n_verts = static_cast<uint32_t>(plan.hud_verts.size());
        const uint32_t n_quads = n_verts / 4u;
        std::memcpy(map_res(g_h.vb_hud), plan.hud_verts.data(), n_verts * sizeof(HudVertex));
        Viewport vp_hud{0.f, 0.f, static_cast<float>(plan.seen_bb_w), static_cast<float>(plan.seen_bb_h), 0.f, 1.f};
        Rect sc_hud{0, 0, static_cast<int32_t>(plan.seen_bb_w), static_cast<int32_t>(plan.seen_bb_h)};
        VbView hvb{gpu_va(g_h.vb_hud), n_verts * static_cast<uint32_t>(sizeof(HudVertex)), sizeof(HudVertex)};
        IbView hib{gpu_va(g_h.ib_hud), n_quads * 6u * 2u, kFmtR16Uint};

        com_call<void>(g_h.cl, 46, 1u, &rtv_bb, 0, nullptr);
        com_call<void>(g_h.cl, 21, 1u, &vp_hud);
        com_call<void>(g_h.cl, 22, 1u, &sc_hud);
        com_call<void>(g_h.cl, 30, g_h.rs_hud);
        com_call<void>(g_h.cl, 25, g_h.pso_hud);
        com_call<void>(g_h.cl, 36, 0u, 44u, &plan.hud_c, 0u); // 44 dwords cbuffer C
        com_call<void>(g_h.cl, 32, 1u, GpuHandle{srv_gpu.ptr + 4ull * g_h.inc}); // t0 = 1024x10304 atlas
        com_call<void>(g_h.cl, 20, 4u);
        com_call<void>(g_h.cl, 44, 0u, 1u, &hvb);
        com_call<void>(g_h.cl, 43, &hib);
        com_call<void>(g_h.cl, 13, n_quads * 6u, 1u, 0u, 0, 0u);
    }

    com_call<int32_t>(g_h.cl, 9); // Close
    ComObj* lists[1] = {g_h.cl};
    com_call<void>(queue, 10, 1u, lists); // ExecuteCommandLists
    com_release(bb);
    return g_h.orig_present(sc, sync, flags);
}

void install_d3d12_hook() {
    if (g_h.hooked_vtbl) return;
    const Table* t = d3d12_table();
    auto CreateDXGIFactory1 = reinterpret_cast<MsFn<int32_t, const Guid*, void**>>(find_row(*t, "CreateDXGIFactory1"));
    auto D3D12CreateDevice  = reinterpret_cast<MsFn<int32_t, void*, uint32_t, const Guid*, void**>>(find_row(*t, "D3D12CreateDevice"));
    T_CHECK(CreateDXGIFactory1 && D3D12CreateDevice);

    ComObj* factory = nullptr;
    ComObj* dev = nullptr;
    ComObj* queue = nullptr;
    ComObj* dummy_sc = nullptr;
    T_EQ(CreateDXGIFactory1(nullptr, reinterpret_cast<void**>(&factory)), 0);
    T_EQ(D3D12CreateDevice(nullptr, 0xb000u, nullptr, reinterpret_cast<void**>(&dev)), 0);
    QueueDesc qd{0, 0, 0, 0};
    T_EQ(com_call<int32_t>(dev, 8, &qd, nullptr, reinterpret_cast<void**>(&queue)), 0);
    SwapChainDesc1 scd{};
    scd.w = 8; scd.h = 8; scd.fmt = kFmtR8G8B8A8Unorm; scd.sample = {1, 0};
    scd.usage = 0x20u; scd.count = 2; scd.effect = 4;
    T_EQ(com_call<int32_t>(factory, 15, queue, &g_hwnd_dummy, &scd, nullptr, nullptr, reinterpret_cast<void**>(&dummy_sc)), 0);

    g_h.hooked_vtbl = dummy_sc->vtbl;
    g_h.orig_present = reinterpret_cast<MsFn<int32_t, ComObj*, uint32_t, uint32_t>>(dummy_sc->vtbl[8]);
    dummy_sc->vtbl[8] = reinterpret_cast<void*>(&test_present_hook);

    com_release(dummy_sc);
    com_release(queue);
    com_release(dev);
    com_release(factory);
}

// Run one frame through REAL d3d12_present_once() + async worker + REAL d3d_overlay commit,
// and decode the committed BC7 front buffer into straight ARGB8888!
struct FrameTiming {
    double submit_ms = 0.0;
    double total_worker_ms = 0.0;
    double skin_ms = 0.0;
    double bin_ms = 0.0;
    double suit_ms = 0.0;
    double hud_ms = 0.0;
    double bc7_ms = 0.0;
    uint32_t hud_quads = 0;
    uint32_t hud_tris = 0;
    uint32_t hud_hits = 0;
    uint32_t hud_misses = 0;
    uint32_t hud_tri_px = 0;
    uint64_t tiles_encoded = 0;
    uint64_t tiles_skipped_empty = 0;
    uint64_t tiles_propagated = 0;
    uint64_t tiles_cleared = 0;
};

void pump_overlay_draws(int count = 3) {
    auto noop_draw = [](ui::SpriteTex, float, float, float, float, ui::UvRect, uint8_t) -> bool { return true; };
    for (int i = 0; i < count; i++) ui::d3d_overlay_paint(noop_draw);
}

FrameTiming run_frame_and_decode(FramePlan* plan, std::vector<uint32_t>* out_straight_argb, int* out_w, int* out_h) {
    g_h.active_plan = plan;
    const ui::D3dOverlayStats before = ui::d3d_overlay_stats();

    // Rotate overlay draws so triple-buffered ring always has a free write slot
    pump_overlay_draws(3);

    const auto t0 = std::chrono::steady_clock::now();
    const uint64_t tsc0 = __builtin_ia32_rdtsc();
    d3d12_present_once();
    const auto t_sub = std::chrono::steady_clock::now();

    // Wait for async worker commit (timeout 5 seconds)
    bool committed = false;
    for (int tries = 0; tries < 50000; tries++) {
        if (ui::d3d_overlay_stats().commits > before.commits) { committed = true; break; }
        usleep(100);
    }
    const auto t_done = std::chrono::steady_clock::now();
    const uint64_t tsc1 = __builtin_ia32_rdtsc();
    g_h.active_plan = nullptr;
    T_CHECK_MSG(committed, "Timed out waiting for d3d12 worker commit to d3d_overlay");

    const ui::D3dOverlayStats after = ui::d3d_overlay_stats();
    const ui::D3dOverlayInfo info = ui::d3d_overlay_info();
    if (out_w) *out_w = info.width;
    if (out_h) *out_h = info.height;
    if (out_straight_argb && info.width > 0 && info.height > 0) {
        out_straight_argb->assign(static_cast<size_t>(info.width) * info.height, 0);
        T_CHECK(ui::d3d_overlay_decode_front(out_straight_argb->data(), info.width));
    }

    FrameTiming tm{};
    tm.submit_ms = std::chrono::duration<double, std::milli>(t_sub - t0).count();
    tm.total_worker_ms = std::chrono::duration<double, std::milli>(t_done - t0).count();
    d3d12::LastFramePerf lp{};
    d3d12::present_get_last_perf(lp);
    const double ms_per_tick = (tsc1 > tsc0) ? (tm.total_worker_ms / static_cast<double>(tsc1 - tsc0)) : 0.0;
    if (lp.worker_ticks > 0 && ms_per_tick > 0.0) {
        tm.skin_ms = static_cast<double>(lp.skin_ticks) * ms_per_tick;
        tm.bin_ms  = static_cast<double>(lp.bin_ticks)  * ms_per_tick;
        tm.suit_ms = static_cast<double>(lp.suit_ticks) * ms_per_tick;
        tm.hud_ms  = static_cast<double>(lp.hud_ticks)  * ms_per_tick;
        tm.bc7_ms  = static_cast<double>(lp.bc7_ticks)  * ms_per_tick;
    }
    tm.hud_quads  = lp.hud_quads;
    tm.hud_tris   = lp.hud_tris;
    tm.hud_hits   = lp.hud_hits;
    tm.hud_misses = lp.hud_misses;
    tm.hud_tri_px = lp.hud_tri_px;
    tm.tiles_encoded = after.tiles_encoded - before.tiles_encoded;
    tm.tiles_skipped_empty = after.tiles_skipped_empty - before.tiles_skipped_empty;
    tm.tiles_propagated = after.tiles_propagated - before.tiles_propagated;
    tm.tiles_cleared = after.tiles_cleared - before.tiles_cleared;
    return tm;
}

// Compute pixel bounding box of all non-empty pixels (alpha >= thresh) in region [x0..x1, y0..y1)
struct PixelBox { int min_x = 1e9, min_y = 1e9, max_x = -1, max_y = -1, count = 0; };
PixelBox measure_box(const std::vector<uint32_t>& img, int w, int h,
                     int x0 = 0, int y0 = 0, int x1 = -1, int y1 = -1, uint8_t alpha_thresh = 32) {
    if (x1 < 0) x1 = w;
    if (y1 < 0) y1 = h;
    PixelBox b;
    for (int y = std::max(0, y0); y < std::min(h, y1); y++) {
        for (int x = std::max(0, x0); x < std::min(w, x1); x++) {
            const uint8_t a = static_cast<uint8_t>(img[static_cast<size_t>(y) * w + x] >> 24);
            if (a >= alpha_thresh) {
                if (x < b.min_x) b.min_x = x;
                if (x > b.max_x) b.max_x = x;
                if (y < b.min_y) b.min_y = y;
                if (y > b.max_y) b.max_y = y;
                b.count++;
            }
        }
    }
    return b;
}

// Helper to append a HUD quad into a HudVertex vector
void push_hud_quad(std::vector<HudVertex>& v, float x0, float y0, float x1, float y1,
                   float u0, float v0, float u1, float v1,
                   float px, float py, float pz, float pw,
                   uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    const HudVertex q[4] = {
        {{x0, y0}, {u0, v0}, {px, py, pz, pw}, {r, g, b, a}, {0.f, 0.f}, {0.f, 0.f}},
        {{x1, y0}, {u1, v0}, {px, py, pz, pw}, {r, g, b, a}, {0.f, 0.f}, {0.f, 0.f}},
        {{x1, y1}, {u1, v1}, {px, py, pz, pw}, {r, g, b, a}, {0.f, 0.f}, {0.f, 0.f}},
        {{x0, y1}, {u0, v1}, {px, py, pz, pw}, {r, g, b, a}, {0.f, 0.f}, {0.f, 0.f}},
    };
    v.insert(v.end(), q, q + 4);
}

// Independent software BC7 Mode-6 decode of the active d3d_overlay front buffer directly from raw SW_4KB_S cells
bool independent_decode_front_overlay(std::vector<uint32_t>* out_argb, int* out_w, int* out_h, int* out_valid_blocks) {
    const ui::D3dOverlayInfo info = ui::d3d_overlay_info();
    const int front = ui::d3d_overlay_front_slot();
    if (!info.ready || front < 0) return false;
    *out_w = info.width;
    *out_h = info.height;
    out_argb->assign(static_cast<size_t>(info.width) * info.height, 0);
    int blocks_ok = 0;
    const int cells_x = (info.width + ui::kD3dOverlayCellSide - 1) / ui::kD3dOverlayCellSide;
    const int cells_y = (info.height + ui::kD3dOverlayCellSide - 1) / ui::kD3dOverlayCellSide;
    for (int cy = 0; cy < cells_y; cy++) {
        for (int cx = 0; cx < cells_x; cx++) {
            const uint8_t* cell = ui::d3d_overlay_slot_cell_bc7(front, cx, cy);
            if (!cell) return false;
            const int x_base = cx * ui::kD3dOverlayCellSide;
            const int y_base = cy * ui::kD3dOverlayCellSide;
            const int cell_w = std::min(ui::kD3dOverlayCellSide, info.width - x_base);
            const int cell_h = std::min(ui::kD3dOverlayCellSide, info.height - y_base);
            for (int by = 0; by < (cell_h + 3) / 4; by++) {
                for (int bx = 0; bx < (cell_w + 3) / 4; bx++) {
                    const uint32_t off = ui::block16_offset(static_cast<uint32_t>(bx), static_cast<uint32_t>(by), ui::kD3dOverlayCellSide);
                    uint32_t blk_px[16];
                    if (!vtest::decode_bc7_mode6_independent(cell + off, blk_px)) return false;
                    blocks_ok++;
                    for (int py = 0; py < 4; py++) {
                        const int dy = y_base + by * 4 + py;
                        if (dy >= info.height) continue;
                        for (int px = 0; px < 4; px++) {
                            const int dx = x_base + bx * 4 + px;
                            if (dx >= info.width) continue;
                            (*out_argb)[static_cast<size_t>(dy) * info.width + dx] = blk_px[py * 4 + px];
                        }
                    }
                }
            }
        }
    }
    if (out_valid_blocks) *out_valid_blocks = blocks_ok;
    return true;
}

// ---------------------------------------------------------------------------
// Test 1: Console 1080p Aspect-Preserving Cap + Explicit ResizeBuffers up to 4K
// ---------------------------------------------------------------------------
void test_native_resolutions_and_sizing() {
    struct CapCase { int screen_w, screen_h, expect_w, expect_h; };
    const CapCase cap_cases[] = {
        {1280,  720, 1280,  720},
        {1920, 1080, 1920, 1080},
        {2560, 1440, 1920, 1080}, // capped to 1080p preserving 16:9
        {3840, 2160, 1920, 1080}, // 4K TV capped to 1080p (4x fewer pixels/tiles, 12 MB own_tex)
        {3440, 1440, 2580, 1080}, // ultrawide capped preserving exact 21:9 aspect
    };
    for (const auto& c : cap_cases) {
        g_h.release_all();
        const Gone all_gone{0, ~0ull};
        d3d12_forget(all_gone);
        ui::d3d_overlay_reset();
        ui::d3d_overlay_use_memory(&std::malloc, &std::free);

        g_screen_w = static_cast<float>(c.screen_w);
        g_screen_h = static_cast<float>(c.screen_h);
        install_d3d12_hook();

        FramePlan plan{};
        plan.render_w = c.expect_w;
        plan.render_h = c.expect_h;
        plan.all_7_groups = (c.expect_w <= 1920);
        std::vector<uint32_t> img;
        int ow = 0, oh = 0;
        run_frame_and_decode(&plan, &img, &ow, &oh);

        T_EQ(plan.seen_bb_w, static_cast<uint32_t>(c.expect_w));
        T_EQ(plan.seen_bb_h, static_cast<uint32_t>(c.expect_h));
        T_EQ(ow, c.expect_w);
        T_EQ(oh, c.expect_h);

        const ui::D3dOverlayInfo info = ui::d3d_overlay_info();
        T_EQ(info.width, c.expect_w);
        T_EQ(info.height, c.expect_h);
        T_EQ(info.tiles_x, (c.expect_w + 63) / 64);
        T_EQ(info.tiles_y, (c.expect_h + 63) / 64);
        T_EQ(g_legacy_surface_puts, 0);

        const PixelBox box = measure_box(img, ow, oh);
        T_GT(box.count, 10000);
        std::printf("    [res-cap] screen=%dx%d -> bb=%ux%u overlay=%dx%d (%dx%d tiles) suit_px=%d\n",
                    c.screen_w, c.screen_h, plan.seen_bb_w, plan.seen_bb_h, info.width, info.height,
                    info.tiles_x, info.tiles_y, box.count);
    }

    // Explicit ResizeBuffers up to 1440p and 4K must still be honored cleanly
    const int explicit_res[2][2] = {{2560, 1440}, {3840, 2160}};
    for (const auto& r : explicit_res) {
        g_h.release_all();
        d3d12_forget(Gone{0, ~0ull});
        ui::d3d_overlay_reset();
        ui::d3d_overlay_use_memory(&std::malloc, &std::free);

        g_screen_w = static_cast<float>(r[0]);
        g_screen_h = static_cast<float>(r[1]);
        install_d3d12_hook();

        FramePlan plan{};
        plan.explicit_resize_w = static_cast<uint32_t>(r[0]);
        plan.explicit_resize_h = static_cast<uint32_t>(r[1]);
        plan.render_w = r[0];
        plan.render_h = r[1];
        plan.all_7_groups = false;
        std::vector<uint32_t> img;
        int ow = 0, oh = 0;
        run_frame_and_decode(&plan, &img, &ow, &oh);

        T_EQ(plan.seen_bb_w, static_cast<uint32_t>(r[0]));
        T_EQ(plan.seen_bb_h, static_cast<uint32_t>(r[1]));
        T_EQ(ow, r[0]);
        T_EQ(oh, r[1]);

        const ui::D3dOverlayInfo info = ui::d3d_overlay_info();
        T_EQ(info.width, r[0]);
        T_EQ(info.height, r[1]);
        T_EQ(info.tiles_x, (r[0] + 63) / 64);
        T_EQ(info.tiles_y, (r[1] + 63) / 64);
        T_EQ(g_legacy_surface_puts, 0);

        const PixelBox box = measure_box(img, ow, oh);
        T_GT(box.count, 10000);
        std::printf("    [res-explicit] ResizeBuffers %dx%d verified: bb=%ux%u overlay=%dx%d (%dx%d tiles) suit_px=%d\n",
                    r[0], r[1], plan.seen_bb_w, plan.seen_bb_h, info.width, info.height,
                    info.tiles_x, info.tiles_y, box.count);
    }

    // Leave configured at 1920x1080 for subsequent tests
    g_h.release_all();
    d3d12_forget(Gone{0, ~0ull});
    ui::d3d_overlay_reset();
    ui::d3d_overlay_use_memory(&std::malloc, &std::free);
    g_screen_w = 1920.0f;
    g_screen_h = 1080.0f;
    install_d3d12_hook();
}

// ---------------------------------------------------------------------------
// Test 2: Full 449,820-Tri Suit Back & Front + Exact 1:1 Unstretched Geometry + SUIT_HERS
// ---------------------------------------------------------------------------
void test_full_poly_suit_back_front_and_aspect() {
    const std::string out_dir = vtest::render_out_dir();
    vtest::ensure_dir(out_dir);

    // A. Back view matching PS5 hardware angle (cam = (0, +2.0, +1.0) -> (0, 0, +0.2))
    // First submit ALL 7 groups (449,820 tris) to prove ZERO polygon loss / truncation across entire VSU5 mesh!
    FramePlan all7_plan{};
    all7_plan.render_w = 1920; all7_plan.render_h = 1080;
    all7_plan.cam = {{0.0f, 2.0f, 1.0f}, {0.0f, 0.0f, 0.2f}, 55.0f, 0.05f, 5000.0f};
    all7_plan.all_7_groups = true;
    std::vector<uint32_t> img_all7;
    int ow = 0, oh = 0;
    const FrameTiming tm_all7 = run_frame_and_decode(&all7_plan, &img_all7, &ow, &oh);
    const PixelBox all7_box = measure_box(img_all7, ow, oh);
    T_GT(all7_box.count, 100000);
    std::printf("    [all-7-groups 1080p] 449,820 tris: submit=%.2fms worker=%.2fms px=%d\n",
                tm_all7.submit_ms, tm_all7.total_worker_ms, all7_box.count);

    // Clean Mark 85 main suit (269,540 tris) back view matching PS5 hardware angle
    FramePlan back_plan = all7_plan;
    back_plan.all_7_groups = false;
    std::vector<uint32_t> img_back;
    const FrameTiming tm_back = run_frame_and_decode(&back_plan, &img_back, &ow, &oh);
    T_CHECK(vtest::write_png_straight_argb_over_bg(out_dir + "/01_suit_back_1080p.png", img_back.data(), ow, oh, 24, 34, 48));

    const PixelBox suit_box = measure_box(img_back, ow, oh);
    T_GT(suit_box.count, 80000);
    T_GT(all7_box.count, suit_box.count); // Groups 1..6 genuinely added geometry over Group 0!
    std::printf("    [back 1080p] 269,540 main tris: submit=%.2fms worker=%.2fms px=%d bbox=%dx%d\n",
                tm_back.submit_ms, tm_back.total_worker_ms, suit_box.count,
                suit_box.max_x - suit_box.min_x + 1, suit_box.max_y - suit_box.min_y + 1);

    // B. Exact 1:1 unstretched geometry checks:
    // B1. Isolated SKEL_Head helmet (bone == 11) -> W/H ≈ 0.75 ± 0.08!
    std::vector<uint32_t> helm_idx;
    std::vector<uint32_t> gold_back_idx;
    const auto& verts = g_assets.suit_it.verts;
    const auto& idx = g_assets.suit_it.indices;
    const uint32_t main_idx_n = g_assets.suit_it.group_index_count[0];
    for (uint32_t i = 0; i + 2 < main_idx_n; i += 3) {
        const auto& v0 = verts[idx[i + 0]];
        const auto& v1 = verts[idx[i + 1]];
        const auto& v2 = verts[idx[i + 2]];
        if (v0.bone[0] == 11 && v1.bone[0] == 11 && v2.bone[0] == 11) {
            helm_idx.push_back(idx[i + 0]);
            helm_idx.push_back(idx[i + 1]);
            helm_idx.push_back(idx[i + 2]);
        }
        if ((v0.kind[0] & 63) == 1 && v0.bone[0] == 6 && v0.pos[1] > 0.05f &&
            (v1.kind[0] & 63) == 1 && v1.bone[0] == 6 && v1.pos[1] > 0.05f &&
            (v2.kind[0] & 63) == 1 && v2.bone[0] == 6 && v2.pos[1] > 0.05f) {
            gold_back_idx.push_back(idx[i + 0]);
            gold_back_idx.push_back(idx[i + 1]);
            gold_back_idx.push_back(idx[i + 2]);
        }
    }
    T_GT(helm_idx.size(), 10000u);
    T_GT(gold_back_idx.size(), 300u);

    FramePlan helm_plan = back_plan;
    helm_plan.custom_indices = &helm_idx;
    helm_plan.run_shadow = false;
    std::vector<uint32_t> img_helm;
    run_frame_and_decode(&helm_plan, &img_helm, &ow, &oh);
    const PixelBox hbox = measure_box(img_helm, ow, oh);
    T_GT(hbox.count, 3000);
    const double helm_wh = static_cast<double>(hbox.max_x - hbox.min_x + 1) /
                           static_cast<double>(hbox.max_y - hbox.min_y + 1);
    std::printf("    [aspect] SKEL_Head helmet bbox=%dx%d W/H=%.3f (expect 0.75 +/- 0.08)\n",
                hbox.max_x - hbox.min_x + 1, hbox.max_y - hbox.min_y + 1, helm_wh);
    T_NEAR(helm_wh, 0.75, 0.08);

    // B2. Isolated upper-back gold triangle (SKEL_Spine3 bone==6, mat==1, y>0.05) -> W/H ≈ 1.27 ± 0.12!
    FramePlan gold_plan = back_plan;
    gold_plan.custom_indices = &gold_back_idx;
    gold_plan.run_shadow = false;
    std::vector<uint32_t> img_gold;
    run_frame_and_decode(&gold_plan, &img_gold, &ow, &oh);
    const PixelBox gbox = measure_box(img_gold, ow, oh);
    T_GT(gbox.count, 1000);
    const double gold_wh = static_cast<double>(gbox.max_x - gbox.min_x + 1) /
                           static_cast<double>(gbox.max_y - gbox.min_y + 1);
    std::printf("    [aspect] Upper-back gold triangle bbox=%dx%d W/H=%.3f (expect 1.27 +/- 0.12)\n",
                gbox.max_x - gbox.min_x + 1, gbox.max_y - gbox.min_y + 1, gold_wh);
    T_NEAR(gold_wh, 1.27, 0.12);

    // C. Front view (cam at -Y looking +Y) showing red/gold/silver PBR + glowing cyan Arc Reactor & eyes!
    FramePlan front_plan{};
    front_plan.render_w = 1920; front_plan.render_h = 1080;
    front_plan.cam = {{0.0f, -2.55f, 0.02f}, {0.0f, 0.0f, -0.18f}, 55.0f, 0.05f, 5000.0f};
    front_plan.all_7_groups = false;
    std::vector<uint32_t> img_front;
    run_frame_and_decode(&front_plan, &img_front, &ow, &oh);
    T_CHECK(vtest::write_png_straight_argb_over_bg(out_dir + "/02_suit_front_1080p.png", img_front.data(), ow, oh, 20, 26, 36));

    // Verify rich color diversity (red metallic + gold metallic + bright cyan reactor)
    int red_px = 0, gold_px = 0, cyan_px = 0;
    for (uint32_t px : img_front) {
        const uint32_t a = px >> 24, r = (px >> 16) & 255u, g = (px >> 8) & 255u, b = px & 255u;
        if (a < 180) continue;
        if (r > g + 35 && r > b + 35) red_px++;
        else if (r > 110 && g > 75 && b < g - 20 && r > b + 40) gold_px++;
        else if (b > 160 && g > 140 && b >= r) cyan_px++;
    }
    std::printf("    [front PBR] red_px=%d gold_px=%d cyan_emissive_px=%d\n", red_px, gold_px, cyan_px);
    T_GT(red_px, 10000);
    T_GT(gold_px, 2000);
    T_GT(cyan_px, 100);

    // D. Lucia suit (SUIT_HERS_1033.bin VSL1) front view
    FramePlan hers_plan = front_plan;
    hers_plan.use_hers = true;
    std::vector<uint32_t> img_hers;
    run_frame_and_decode(&hers_plan, &img_hers, &ow, &oh);
    T_CHECK(vtest::write_png_straight_argb_over_bg(out_dir + "/08_suit_hers_front_1080p.png", img_hers.data(), ow, oh, 20, 26, 36));
    const PixelBox hers_box = measure_box(img_hers, ow, oh);
    T_GT(hers_box.count, 50000);
}

// ---------------------------------------------------------------------------
// Test 3: Non-16:9 K.onto Letterboxed & Pillarboxed Viewports (Exact Aspect & Placement)
// ---------------------------------------------------------------------------
void test_non_16x9_letterbox_onto_aspect() {
    const std::string out_dir = vtest::render_out_dir();
    vtest::ensure_dir(out_dir);

    // Build helmet indices (bone == 11)
    std::vector<uint32_t> helm_idx;
    const auto& verts = g_assets.suit_it.verts;
    const auto& idx = g_assets.suit_it.indices;
    for (uint32_t i = 0; i + 2 < g_assets.suit_it.group_index_count[0]; i += 3) {
        if (verts[idx[i]].bone[0] == 11 && verts[idx[i + 1]].bone[0] == 11 && verts[idx[i + 2]].bone[0] == 11) {
            helm_idx.push_back(idx[i]); helm_idx.push_back(idx[i + 1]); helm_idx.push_back(idx[i + 2]);
        }
    }

    // Case 1: 4:3 pillarboxed (1440x1080) inside 1920x1080 at K.onto = (240, 0)
    FramePlan p43{};
    p43.render_w = 1440; p43.render_h = 1080;
    p43.vp_x = 240.0f; p43.vp_y = 0.0f;
    p43.cam = {{0.0f, 2.0f, 1.0f}, {0.0f, 0.0f, 0.2f}, 55.0f, 0.05f, 5000.0f};
    p43.custom_indices = &helm_idx;
    p43.run_shadow = false;
    std::vector<uint32_t> img;
    int ow = 0, oh = 0;
    run_frame_and_decode(&p43, &img, &ow, &oh);
    const PixelBox hb43 = measure_box(img, ow, oh);
    const double wh43 = static_cast<double>(hb43.max_x - hb43.min_x + 1) /
                        static_cast<double>(hb43.max_y - hb43.min_y + 1);
    const double cx43 = 0.5 * (hb43.min_x + hb43.max_x);
    std::printf("    [onto 4:3 pillarbox] helmet bbox=%dx%d W/H=%.3f center_x=%.1f (expect ~960)\n",
                hb43.max_x - hb43.min_x + 1, hb43.max_y - hb43.min_y + 1, wh43, cx43);
    T_NEAR(wh43, 0.75, 0.08);
    T_NEAR(cx43, 960.0, 20.0); // Centered in full 1920 width via K.onto.x=240 (NOT shifted to top-left!)

    // Case 2: 21:9 letterboxed (1920x810) inside 1920x1080 at K.onto = (0, 135) with full suit saved to PNG!
    FramePlan p219{};
    p219.render_w = 1920; p219.render_h = 810;
    p219.vp_x = 0.0f; p219.vp_y = 135.0f;
    p219.cam = {{0.0f, 2.0f, 1.0f}, {0.0f, 0.0f, 0.2f}, 55.0f, 0.05f, 5000.0f};
    p219.custom_indices = &helm_idx;
    p219.run_shadow = false;
    run_frame_and_decode(&p219, &img, &ow, &oh);
    const PixelBox hb219 = measure_box(img, ow, oh);
    const double wh219 = static_cast<double>(hb219.max_x - hb219.min_x + 1) /
                         static_cast<double>(hb219.max_y - hb219.min_y + 1);
    std::printf("    [onto 21:9 letterbox] helmet bbox=%dx%d W/H=%.3f\n",
                hb219.max_x - hb219.min_x + 1, hb219.max_y - hb219.min_y + 1, wh219);
    T_NEAR(wh219, 0.75, 0.08);

    // Save full suit in 21:9 letterboxed K.onto viewport & verify top/bottom letterbox bars are clean empty!
    // Keep all_7_groups=true so geometry extends past y=945 and ruthlessly verifies per-pixel K.onto scissor clipping!
    p219.custom_indices = nullptr;
    p219.all_7_groups = true;
    run_frame_and_decode(&p219, &img, &ow, &oh);
    T_CHECK(vtest::write_png_straight_argb_over_bg(out_dir + "/07_suit_letterbox_onto_1080p.png", img.data(), ow, oh, 16, 20, 28));
    const PixelBox top_bar = measure_box(img, ow, oh, 0, 0, ow, 134, 8);
    const PixelBox bot_bar = measure_box(img, ow, oh, 0, 946, ow, oh, 8);
    T_EQ(top_bar.count, 0);
    T_EQ(bot_bar.count, 0);
}

// ---------------------------------------------------------------------------
// Test 4: Near-Plane Clipping (vz = 0.05f — 1-in/2-out & 2-in/1-out zero popped holes)
// ---------------------------------------------------------------------------
void test_near_plane_clipping() {
    const std::string out_dir = vtest::render_out_dir();
    vtest::ensure_dir(out_dir);

    // A. Analytical quad explicitly crossing vz = 0.05f:
    // Camera at (0, 0, 0) looking +Y (so vz = +y). Build 2 triangles spanning y = -0.25 (BEHIND camera!) to y = +0.55!
    // One triangle has 1 vertex in front (+0.55) & 2 behind (-0.25); the other has 2 in front (+0.55) & 1 behind (-0.25)!
    std::vector<vtest::SuitVertex> qverts(4);
    std::memset(qverts.data(), 0, qverts.size() * sizeof(vtest::SuitVertex));
    auto set_v = [&](int i, float x, float y, float z) {
        qverts[i].pos[0] = x; qverts[i].pos[1] = y; qverts[i].pos[2] = z;
        qverts[i].nor[0] = 0; qverts[i].nor[1] = -32767; qverts[i].nor[2] = 0; qverts[i].nor[3] = 32767;
        qverts[i].bone[0] = 0; qverts[i].weight[0] = 255; qverts[i].kind[0] = 0; // red metallic
    };
    set_v(0, -0.60f, -0.25f, -0.30f); // BEHIND near plane
    set_v(1,  0.60f, -0.25f, -0.30f); // BEHIND near plane
    set_v(2,  0.60f,  0.55f,  0.30f); // IN FRONT
    set_v(3, -0.60f,  0.55f,  0.30f); // IN FRONT
    // Tri 0: (0, 1, 2) = 1-in, 2-out; Tri 1: (0, 2, 3) = 2-in, 1-out!
    std::vector<uint32_t> qidx = {0, 1, 2, 0, 2, 3};

    FramePlan qplan{};
    qplan.render_w = 1920; qplan.render_h = 1080;
    qplan.cam = {{0.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}, 60.0f, 0.05f, 1000.0f};
    qplan.custom_verts = &qverts;
    qplan.custom_indices = &qidx;
    qplan.run_shadow = false;

    std::vector<uint32_t> img_q;
    int ow = 0, oh = 0;
    run_frame_and_decode(&qplan, &img_q, &ow, &oh);
    // Both clipped triangles must cover the lower-center band cleanly (zero dropped triangles!)
    const PixelBox center_left = measure_box(img_q, ow, oh, 640, 480, 960, 880, 180);
    const PixelBox center_right = measure_box(img_q, ow, oh, 960, 480, 1280, 880, 180);
    std::printf("    [near-clip quad] 2-in/1-out left_px=%d, 1-in/2-out right_px=%d (of 128000 each)\n",
                center_left.count, center_right.count);
    T_GT(center_left.count, 80000);
    T_GT(center_right.count, 80000);

    // B. Extreme-coordinate UBSan regression: huge vertices crossing near plane must never overflow float->int!
    {
        std::vector<vtest::SuitVertex> xverts(3);
        std::memset(xverts.data(), 0, xverts.size() * sizeof(vtest::SuitVertex));
        xverts[0].pos[0] = -1e18f; xverts[0].pos[1] = 0.05f; xverts[0].pos[2] = -1e18f;
        xverts[1].pos[0] =  1e18f; xverts[1].pos[1] = 0.05f; xverts[1].pos[2] =  1e18f;
        xverts[2].pos[0] =  0.0f;  xverts[2].pos[1] = 0.50f; xverts[2].pos[2] =  0.0f;
        for (auto& v : xverts) { v.nor[1] = -32767; v.nor[3] = 32767; v.weight[0] = 255; }
        std::vector<uint32_t> xidx = {0, 1, 2};
        FramePlan xplan = qplan;
        xplan.custom_verts = &xverts;
        xplan.custom_indices = &xidx;
        std::vector<uint32_t> img_x;
        run_frame_and_decode(&xplan, &img_x, &ow, &oh);
    }

    // C. Real SUIT_IT close-up where chest & shoulder armor plates cross vz = 0.05f
    FramePlan close_plan{};
    close_plan.render_w = 1920; close_plan.render_h = 1080;
    close_plan.cam = {{0.0f, -0.32f, 0.42f}, {0.0f, 0.0f, 0.42f}, 65.0f, 0.05f, 5000.0f};
    close_plan.all_7_groups = false;
    std::vector<uint32_t> img_close;
    run_frame_and_decode(&close_plan, &img_close, &ow, &oh);
    T_CHECK(vtest::write_png_straight_argb_over_bg(out_dir + "/03_suit_closeup_clip_1080p.png", img_close.data(), ow, oh, 20, 26, 36));
    const PixelBox cbox = measure_box(img_close, ow, oh, 560, 200, 1360, 900, 180);
    T_GT(cbox.count, 250000);
}

// ---------------------------------------------------------------------------
// Test 5: Visual Shader Modes (Forming Wave, Battle Damage, Thrusters, Sparks, Trail/Cone)
// ---------------------------------------------------------------------------
void test_vfx_forming_damage_thrusters_sparks_cone() {
    const std::string out_dir = vtest::render_out_dir();
    vtest::ensure_dir(out_dir);

    int ow = 0, oh = 0;

    // A. Solid reference front view
    FramePlan base{};
    base.render_w = 1920; base.render_h = 1080;
    base.cam = {{0.0f, -2.50f, 0.05f}, {0.0f, 0.0f, -0.10f}, 55.0f, 0.05f, 5000.0f};
    base.all_7_groups = false;
    std::vector<uint32_t> img_solid;
    run_frame_and_decode(&base, &img_solid, &ow, &oh);
    const PixelBox solid_box = measure_box(img_solid, ow, oh);

    // B. Nanotech Forming Wave (shader_04 + shader_02 + shader_01 shell)
    FramePlan form = base;
    form.mode_forming = true;
    form.form_progress = 0.55f;
    std::vector<uint32_t> img_form;
    run_frame_and_decode(&form, &img_form, &ow, &oh);
    T_CHECK(vtest::write_png_straight_argb_over_bg(out_dir + "/04a_suit_forming_1080p.png", img_form.data(), ow, oh, 10, 14, 24));
    const PixelBox form_box = measure_box(img_form, ow, oh);
    // Forming wave at 55% should render visibly fewer pixels than full solid suit, yet > 20% of it
    T_GT(form_box.count, solid_box.count / 5);
    T_LT(form_box.count, solid_box.count * 98 / 100);

    // C. Battle-damaged suit (shader_21 + shader_20) + Thrusters + Sparks + Volumetric Trail/Cone (shader_09)
    FramePlan vfx = base;
    vfx.mode_damaged = true;
    vfx.draw_thrusters = true;
    vfx.draw_sparks = true;
    vfx.draw_composite_vfx = true;
    std::vector<uint32_t> img_vfx;
    run_frame_and_decode(&vfx, &img_vfx, &ow, &oh);
    T_CHECK(vtest::write_png_straight_argb_over_bg(out_dir + "/04_suit_vfx_forming_damage_1080p.png", img_vfx.data(), ow, oh, 10, 14, 24));

    // Verify VFX adds bright pixels outside the bare suit silhouette (thrusters/trails/cone/sparks)
    int diff_px = 0, extra_vfx_px = 0;
    for (size_t i = 0; i < img_vfx.size(); i++) {
        if (img_vfx[i] != img_solid[i]) diff_px++;
        if ((img_solid[i] >> 24) < 16 && (img_vfx[i] >> 24) >= 16) extra_vfx_px++;
    }
    std::printf("    [VFX] solid_px=%d forming_px=%d vfx_diff_px=%d extra_vfx_px=%d\n",
                solid_box.count, form_box.count, diff_px, extra_vfx_px);
    T_GT(diff_px, 5000);
    T_GT(extra_vfx_px, 1000);
}

// ---------------------------------------------------------------------------
// Test 6: All 8 HUD Modes + Deep Atlas (>8192) + No Dark Halo + No Bottom-Edge Strip
// ---------------------------------------------------------------------------
void test_all_8_hud_modes_and_no_bottom_strip() {
    const std::string out_dir = vtest::render_out_dir();
    vtest::ensure_dir(out_dir);

    FramePlan plan{};
    plan.render_w = 1920; plan.render_h = 1080;
    plan.cam = {{0.0f, 2.25f, 0.85f}, {0.0f, 0.0f, -0.10f}, 55.0f, 0.05f, 5000.0f};
    plan.all_7_groups = false;
    plan.draw_hud = true;
    plan.hud_upload_atlas = true;

    plan.hud_c = {};
    plan.hud_c.size[0] = 1920.0f;
    plan.hud_c.size[1] = 1080.0f;
    plan.hud_c.opacity = 1.0f;
    plan.hud_c.hdr = 0.0f;
    plan.hud_c.time = 2.5f;
    plan.hud_c.known = 0.0f;
    // Populate exact camera basis for Mode 8 3D raymarched plasma beam (shader_24)!
    build_cam_basis(plan.cam, plan.hud_c.right, plan.hud_c.up, plan.hud_c.back);
    plan.hud_c.half0 = std::tan(plan.cam.fov_deg * 3.14159265358979323846f / 360.0f);
    plan.hud_c.to_part[0] = 1.0f; // scale=1, offset=0
    plan.hud_c.to_part[3] = 128.0f; // part-ID map offset (+128 px from coverage mask in atlas!)
    // 16-entry integrity silhouette RGBA8 palette (distinct colors per limb!)
    // R | (G<<8) | (B<<16) | (A<<24)
    auto rgba8 = [](uint8_t r, uint8_t g, uint8_t b, uint8_t a) -> uint32_t {
        return uint32_t{r} | (uint32_t{g} << 8) | (uint32_t{b} << 16) | (uint32_t{a} << 24);
    };
    plan.hud_c.part[0] = rgba8(0, 0, 0, 0);
    plan.hud_c.part[1] = rgba8(0, 210, 255, 220);
    plan.hud_c.part[2] = rgba8(80, 255, 160, 240); // head: healthy green-cyan
    plan.hud_c.part[3] = rgba8(0, 220, 255, 240);  // torso: cyan
    plan.hud_c.part[4] = rgba8(255, 210, 50, 240); // L arm: amber warning
    plan.hud_c.part[5] = rgba8(0, 220, 255, 240);  // R arm: cyan
    plan.hud_c.part[6] = rgba8(255, 70, 50, 240);  // L leg: red damage
    plan.hud_c.part[7] = rgba8(0, 220, 255, 240);  // R leg: cyan
    for (int i = 8; i < 16; i++) plan.hud_c.part[i] = plan.hud_c.part[i - 6];

    auto& hv = plan.hud_verts;
    constexpr float kAtlasW = 1024.0f, kAtlasH = 10304.0f;

    // Mode 2 (0 <= P.w < 0.5): SDF rounded F.R.I.D.A.Y. panel + glow + cosine scanline (top-left)
    push_hud_quad(hv, 60.f, 50.f, 480.f, 210.f, -1.f, -1.f, 1.f, 1.f, 20.f, 6.f, 0.0f, 0.2f, 40, 210, 255, 190);
    // Mode 1 (P.w < -0.5): Crisp bitmap glyphs from TOP of atlas (y=16)
    push_hud_quad(hv, 80.f, 70.f, 440.f, 118.f,
                  16.f / kAtlasW, 16.f / kAtlasH, 376.f / kAtlasW, 64.f / kAtlasH,
                  1.f, 0.f, 0.f, -1.0f, 180, 245, 255, 255);
    // Mode 1b (P.w < -0.5): Crisp bitmap glyphs from DEEP atlas (y=9200 > 8192!) — catches 8192 clamp bugs!
    push_hud_quad(hv, 700.f, 42.f, 1220.f, 84.f,
                  16.f / kAtlasW, 9200.f / kAtlasH, 536.f / kAtlasW, 9242.f / kAtlasH,
                  1.f, 0.f, 0.f, -1.0f, 160, 240, 255, 255);
    // Mode 3 (0.5 <= P.w < 1.5): SDF glyph with glow
    push_hud_quad(hv, 80.f, 132.f, 440.f, 180.f,
                  16.f / kAtlasW, 16.f / kAtlasH, 376.f / kAtlasW, 64.f / kAtlasH,
                  4.0f, 0.5f, 0.f, 1.0f, 100, 235, 255, 240);
    // Mode 4 (1.5 <= P.w < 2.5): Flat solid altitude/speed bar (left side)
    push_hud_quad(hv, 60.f, 300.f, 92.f, 620.f, 0.f, 0.f, 1.f, 1.f, 1.f, 0.f, 0.f, 2.0f, 0, 200, 255, 210);
    // Mode 5 (2.5 <= P.w < 3.5): Radial Arc Reactor circular gauge (bottom-right, EXACT 190x190 square -> W/H == 1.00!)
    push_hud_quad(hv, 1620.f, 760.f, 1810.f, 950.f, -1.f, -1.f, 1.f, 1.f, 0.7f, 0.15f, 0.f, 3.0f, 90, 235, 255, 255);
    // Mode 6 (3.5 <= P.w <= 4.5): Quadratic additive glow (top-right, isolated over transparent area for dark-halo check!)
    push_hud_quad(hv, 1580.f, 80.f, 1840.f, 340.f, -1.f, -1.f, 1.f, 1.f, 1.5f, 0.f, 0.f, 4.0f, 60, 220, 255, 200);
    // Mode 7 (P.z > 0.5): Integrity Silhouette reading C.part0..part3 (COL.r=0 => zero highlight mix, pure palette!)
    push_hud_quad(hv, 1660.f, 400.f, 1780.f, 680.f,
                  512.f / kAtlasW, 16.f / kAtlasH, 608.f / kAtlasW, 240.f / kAtlasH,
                  1.f, 0.f, 1.0f, -1.0f, 0, 0, 0, 255);
    // Mode 8 (P.w > 4.5): 3D raymarched plasma/laser beam (endpoints A=(UV.x,UV.y,P.x), B=(P.y,P.z,Q.y) in cam-rel coords!)
    // Compute 3D points along camera rays passing through screen (200, 790) and (740, 790) at depth 3.0m!
    {
        auto screen_to_camrel = [&](float sx, float sy, float depth, float out[3]) {
            const float half_y = plan.hud_c.size[1] * 0.5f;
            const float scale = plan.hud_c.half0 / half_y;
            const float dx_s = (sx - plan.hud_c.size[0] * 0.5f) * scale;
            const float dy_s = -(sy - half_y) * scale;
            for (int k = 0; k < 3; k++) {
                out[k] = (plan.hud_c.right[k] * dx_s + plan.hud_c.up[k] * dy_s - plan.hud_c.back[k]) * depth;
            }
        };
        float A[3], B[3];
        screen_to_camrel(200.f, 820.f, 3.0f, A);
        screen_to_camrel(740.f, 750.f, 3.0f, B);
        const float beam_pw = 5.06f; // r_core = 0.06m
        const HudVertex bq[4] = {
            {{140.f, 690.f}, {A[0], A[1]}, {A[2], B[0], B[1], beam_pw}, {120, 235, 255, 240}, {0.f, B[2]}, {0.f, 0.f}},
            {{780.f, 690.f}, {A[0], A[1]}, {A[2], B[0], B[1], beam_pw}, {120, 235, 255, 240}, {0.f, B[2]}, {0.f, 0.f}},
            {{780.f, 890.f}, {A[0], A[1]}, {A[2], B[0], B[1], beam_pw}, {120, 235, 255, 240}, {0.f, B[2]}, {0.f, 0.f}},
            {{140.f, 890.f}, {A[0], A[1]}, {A[2], B[0], B[1], beam_pw}, {120, 235, 255, 240}, {0.f, B[2]}, {0.f, 0.f}},
        };
        hv.insert(hv.end(), bq, bq + 4);
    }

    std::vector<uint32_t> img;
    int ow = 0, oh = 0;
    run_frame_and_decode(&plan, &img, &ow, &oh);
    T_CHECK(vtest::write_png_straight_argb_over_bg(out_dir + "/05_full_hud_and_suit_1080p.png", img.data(), ow, oh, 14, 20, 30));

    // Check EVERY ONE of the 8 HUD widget regions rendered visible pixels!
    T_GT(measure_box(img, ow, oh, 60, 50, 480, 210).count, 5000);       // Mode 2 SDF panel + Mode 1/3 text
    T_GT(measure_box(img, ow, oh, 700, 42, 1220, 84).count, 300);       // Mode 1b DEEP atlas (y=9200 > 8192)!
    T_GT(measure_box(img, ow, oh, 60, 300, 92, 620).count, 5000);       // Mode 4 flat solid bar
    const PixelBox arc_box = measure_box(img, ow, oh, 1620, 760, 1810, 950, 40);
    T_GT(arc_box.count, 4000);                                          // Mode 5 radial Arc Reactor
    const double arc_wh = static_cast<double>(arc_box.max_x - arc_box.min_x + 1) /
                          static_cast<double>(arc_box.max_y - arc_box.min_y + 1);
    std::printf("    [HUD Arc Reactor] bbox=%dx%d W/H=%.3f (expect 1.00 +/- 0.05)\n",
                arc_box.max_x - arc_box.min_x + 1, arc_box.max_y - arc_box.min_y + 1, arc_wh);
    T_NEAR(arc_wh, 1.00, 0.05);

    // Mode 6 quadratic additive glow: verify NO dark-halo alpha clamp bug!
    // Outer ring pixels of a cyan glow (r=60,g=220,b=255) must NEVER be dark opaque (high alpha + low RGB)!
    const PixelBox glow_box = measure_box(img, ow, oh, 1580, 80, 1840, 340, 16);
    T_GT(glow_box.count, 2000);
    int dark_halo_px = 0;
    for (int y = 80; y < 340; y++) {
        for (int x = 1580; x < 1840; x++) {
            const uint32_t px = img[static_cast<size_t>(y) * ow + x];
            const uint32_t a = px >> 24, r = (px >> 16) & 255u, g = (px >> 8) & 255u, b = px & 255u;
            const uint32_t lum = std::max({r, g, b});
            if (a > 80 && lum < 40) dark_halo_px++;
        }
    }
    T_EQ(dark_halo_px, 0);

    // Mode 7 Integrity Silhouette: verify distinct colored limbs (cyan torso + red leg + amber arm!)
    int sil_cyan = 0, sil_red = 0, sil_amber = 0;
    for (int y = 400; y < 680; y++) {
        for (int x = 1660; x < 1780; x++) {
            const uint32_t px = img[static_cast<size_t>(y) * ow + x];
            const uint32_t a = px >> 24, r = (px >> 16) & 255u, g = (px >> 8) & 255u, b = px & 255u;
            if (a < 100) continue;
            if (b > 160 && g > 150 && r < 100) sil_cyan++;
            else if (r > 180 && g < 110 && b < 100) sil_red++;
            else if (r > 180 && g > 150 && b < 110) sil_amber++;
        }
    }
    std::printf("    [HUD Silhouette] cyan=%d red=%d amber=%d\n", sil_cyan, sil_red, sil_amber);
    T_GT(sil_cyan, 1000);
    T_GT(sil_red, 300);
    T_GT(sil_amber, 300);

    // Mode 8 3D plasma beam
    T_GT(measure_box(img, ow, oh, 140, 700, 780, 880, 16).count, 1000);

    // ZERO bottom-edge garbage strip! Check bottom 4 scanlines (y = 1076..1079)
    const PixelBox bottom_strip = measure_box(img, ow, oh, 0, oh - 4, ow, oh, 8);
    T_EQ(bottom_strip.count, 0);
}

// ---------------------------------------------------------------------------
// Test 7: Real BC7 + d3d_overlay Independent Round-Trip PSNR (>= 34 dB) & Perf Benchmark
// ---------------------------------------------------------------------------
void test_bc7_roundtrip_psnr_and_perf_benchmark() {
    const std::string out_dir = vtest::render_out_dir();
    vtest::ensure_dir(out_dir);

    // A. Independent Khronos-spec BC7 Mode-6 decode of the live 1080p front buffer
    //    vs d3d_overlay_decode_front() — MUST match bit-for-bit!
    std::vector<uint32_t> indep_img, api_img;
    int iw = 0, ih = 0, valid_blocks = 0;
    T_CHECK(independent_decode_front_overlay(&indep_img, &iw, &ih, &valid_blocks));
    T_EQ(iw, 1920);
    T_EQ(ih, 1080);
    T_GT(valid_blocks, 100000);

    api_img.assign(static_cast<size_t>(iw) * ih, 0);
    T_CHECK(ui::d3d_overlay_decode_front(api_img.data(), iw));
    int mismatches = 0;
    for (size_t i = 0; i < api_img.size(); i++) {
        if (api_img[i] != indep_img[i]) mismatches++;
    }
    T_EQ(mismatches, 0);
    T_CHECK(vtest::write_png_straight_argb_over_bg(out_dir + "/06_bc7_roundtrip_decoded_1080p.png", indep_img.data(), iw, ih, 14, 20, 30));

    // B. Quantitative PSNR >= 34 dB on rich premultiplied tile (metallic suit gradient + cyan HUD glow + alpha edge)
    std::vector<uint32_t> src_tile(64 * 64, 0);
    for (int y = 0; y < 64; y++) {
        for (int x = 0; x < 64; x++) {
            if (y < 32 && x < 48) {
                // Opaque metallic crimson-to-gold armor plate gradient
                const uint32_t r = 140 + static_cast<uint32_t>(x * 2);
                const uint32_t g = 25 + static_cast<uint32_t>(y * 4);
                const uint32_t b = 18 + static_cast<uint32_t>(y);
                src_tile[y * 64 + x] = (255u << 24) | (r << 16) | (g << 8) | b;
            } else if (y >= 36 && y < 60 && x >= 8 && x < 56) {
                // Semi-transparent premultiplied cyan HUD glow
                const float dx = (static_cast<float>(x) - 32.f) / 24.f;
                const float dy = (static_cast<float>(y) - 48.f) / 12.f;
                const float d = std::sqrt(dx*dx + dy*dy);
                const float a = std::max(0.f, 1.f - d);
                const uint32_t au = static_cast<uint32_t>(a * 220.f);
                const uint32_t r = static_cast<uint32_t>(40.f * a);
                const uint32_t g = static_cast<uint32_t>(215.f * a);
                const uint32_t b = static_cast<uint32_t>(255.f * a);
                src_tile[y * 64 + x] = (au << 24) | (r << 16) | (g << 8) | b;
            }
        }
    }
    alignas(64) uint8_t bc7_tile[4096];
    T_CHECK(ui::bc7_encode_tile_64x64_sw4kb(src_tile.data(), 64, 64, 64, bc7_tile, ui::kBc7Premul));

    // Decode with our independent Khronos Mode-6 decoder!
    std::vector<uint32_t> dec_tile(64 * 64, 0);
    for (int by = 0; by < 16; by++) {
        for (int bx = 0; bx < 16; bx++) {
            const uint32_t off = ui::block16_offset(static_cast<uint32_t>(bx), static_cast<uint32_t>(by), 64);
            uint32_t blk[16];
            T_CHECK(vtest::decode_bc7_mode6_independent(bc7_tile + off, blk));
            for (int py = 0; py < 4; py++)
                for (int px = 0; px < 4; px++)
                    dec_tile[(by * 4 + py) * 64 + (bx * 4 + px)] = blk[py * 4 + px];
        }
    }
    int nonempty = 0;
    const double psnr = vtest::compute_psnr_pargb_vs_straight(src_tile.data(), dec_tile.data(), 64, 64, 64, 64, &nonempty);
    std::printf("    [BC7 round-trip] non-empty px=%d PSNR=%.2f dB (requirement >= 34.0 dB)\n", nonempty, psnr);
    T_GE(psnr, 34.0);

    // C. Real Per-Frame Latency & Dirty-Tile Performance Benchmark (1920x1080)
    // C1. Moving suit + HUD (6 frames)
    double sum_sub_move = 0.0, sum_tot_move = 0.0;
    uint64_t sum_enc_move = 0, sum_skip_move = 0;
    for (int f = 0; f < 6; f++) {
        FramePlan p{};
        p.render_w = 1920; p.render_h = 1080;
        const float ang = static_cast<float>(f) * 0.12f;
        p.cam = {{std::sin(ang) * 2.2f, std::cos(ang) * 2.2f, 0.8f}, {0.0f, 0.0f, 0.1f}, 55.0f, 0.05f, 5000.0f};
        p.all_7_groups = false; // 269,540 main-suit tris
        p.draw_hud = true;
        p.hud_c.size[0] = 1920.f; p.hud_c.size[1] = 1080.f; p.hud_c.opacity = 1.f;
        push_hud_quad(p.hud_verts, 60.f, 50.f, 220.f, 90.f, 0.f, 0.f, 1.f, 1.f, 0.f, 0.f, 0.f, 2.0f, 40, 210, 255, 200);
        const FrameTiming tm = run_frame_and_decode(&p, nullptr, nullptr, nullptr);
        if (f >= 1) { // skip warmup frame 0
            sum_sub_move += tm.submit_ms;
            sum_tot_move += tm.total_worker_ms;
            sum_enc_move += tm.tiles_encoded;
            sum_skip_move += tm.tiles_skipped_empty;
        }
    }

    // C2. HUD-only frames (no 3D suit moving; small speed bar updating in 2 tiles -> tiny dirty tile count!)
    double sum_sub_hud = 0.0, sum_tot_hud = 0.0;
    uint64_t sum_enc_hud = 0, sum_prop_hud = 0;
    for (int f = 0; f < 6; f++) {
        FramePlan p{};
        p.render_w = 1920; p.render_h = 1080;
        p.draw_suit = false;
        p.draw_hud = true;
        p.hud_c.size[0] = 1920.f; p.hud_c.size[1] = 1080.f; p.hud_c.opacity = 1.f;
        push_hud_quad(p.hud_verts, 64.f, 64.f, 180.f + static_cast<float>(f * 4), 116.f,
                      0.f, 0.f, 1.f, 1.f, 0.f, 0.f, 0.f, 2.0f, 0, 220, 255, 220);
        const FrameTiming tm = run_frame_and_decode(&p, nullptr, nullptr, nullptr);
        if (f >= 2) { // steady state after initial clear of suit tiles
            sum_sub_hud += tm.submit_ms;
            sum_tot_hud += tm.total_worker_ms;
            sum_enc_hud += tm.tiles_encoded;
            sum_prop_hud += tm.tiles_propagated;
        }
    }

    const double avg_sub_move = sum_sub_move / 5.0;
    const double avg_tot_move = sum_tot_move / 5.0;
    const double avg_enc_move = static_cast<double>(sum_enc_move) / 5.0;
    const double avg_sub_hud  = sum_sub_hud / 4.0;
    const double avg_tot_hud  = sum_tot_hud / 4.0;
    const double avg_enc_hud  = static_cast<double>(sum_enc_hud) / 4.0;
    const double avg_prop_hud = static_cast<double>(sum_prop_hud) / 4.0;

    std::printf("    [perf 1080p moving-suit 269k tris] submit=%.2fms worker=%.2fms encoded_tiles=%.1f skipped_empty=%.1f\n",
                avg_sub_move, avg_tot_move, avg_enc_move, static_cast<double>(sum_skip_move) / 5.0);
    std::printf("    [perf 1080p HUD-only steady-state] submit=%.2fms worker=%.2fms encoded_tiles=%.1f propagated=%.1f (of 510 total)\n",
                avg_sub_hud, avg_tot_hud, avg_enc_hud, avg_prop_hud);

    // HUD-only dirty tile count MUST be drastically smaller than full 510 tiles!
    T_LT(avg_enc_hud, 25.0);
    // Game-thread submit must be lightweight (non-blocking)
    T_LT(avg_sub_hud, 15.0);
}

// ---------------------------------------------------------------------------
// Test 8: End-to-end Reverse-Z Scene Depth Occlusion (suit + VFX + sparks + reactor)
// ---------------------------------------------------------------------------

void test_scene_depth_occlusion() {
    constexpr uint32_t W = 1920, H = 1080;
    auto count_region = [&](const std::vector<uint32_t>& img, uint32_t x0, uint32_t x1) -> uint32_t {
        uint32_t n = 0;
        for (uint32_t y = 0; y < H; y++) {
            const uint32_t* row = img.data() + static_cast<size_t>(y) * W;
            for (uint32_t x = x0; x < x1; x++) {
                if ((row[x] >> 24) != 0u) n++;
            }
        }
        return n;
    };

    auto make_plan = [&](bool with_vfx) {
        FramePlan p{};
        p.render_w = W; p.render_h = H;
        p.cam = {{0.0f, 2.2f, 0.25f}, {0.0f, 0.0f, 0.05f}, 55.0f, 0.05f, 5000.0f};
        p.draw_suit = true;
        p.all_7_groups = false;
        if (with_vfx) {
            p.draw_thrusters = true;
            p.draw_composite_vfx = true;
            p.draw_sparks = true;
        }
        return p;
    };

    // 1. Unoccluded baseline (suit + jets + sparks + cone)
    g_mock_depth_enabled = false;
    std::vector<uint32_t> img_base, img_full_occ, img_half_occ;
    FramePlan p_base = make_plan(true);
    run_frame_and_decode(&p_base, &img_base, nullptr, nullptr);
    const uint32_t base_l = count_region(img_base, 0, W / 2);
    const uint32_t base_r = count_region(img_base, W / 2, W);
    T_GT(base_l, 5000u);
    T_GT(base_r, 5000u);

    // 2. Full-screen near occluder (Reverse-Z 0.99 > suit depth) clips suit, VFX, and sparks completely
    g_mock_depth_enabled = true;
    g_mock_depth_split_x = W;
    g_mock_depth_near = 0.99f;
    g_mock_depth_far = 0.0f;
    FramePlan p_full = make_plan(true);
    run_frame_and_decode(&p_full, &img_full_occ, nullptr, nullptr);
    const uint32_t full_any = count_region(img_full_occ, 0, W);
    std::printf("    [scene-depth full occluder] base=(L:%u, R:%u) full_occ=%u\n", base_l, base_r, full_any);
    T_EQ(full_any, 0u);

    // 3. Left-half occluder clips left half to alpha==0 while preserving right-half suit+VFX pixels
    g_mock_depth_split_x = W / 2;
    FramePlan p_half = make_plan(true);
    run_frame_and_decode(&p_half, &img_half_occ, nullptr, nullptr);
    const uint32_t half_l = count_region(img_half_occ, 0, W / 2);
    const uint32_t half_r = count_region(img_half_occ, W / 2, W);
    std::printf("    [scene-depth half occluder] half_occ=(L:%u, R:%u)\n", half_l, half_r);
    T_EQ(half_l, 0u);
    T_EQ(half_r, base_r);

    // 4. Linear-metre bias (#51): scene surface at 2.04m (just ~1cm in front of suit front at ~2.05m):
    //    With tol_m=0.0m -> clips front chest; with tol_m=0.06m -> front chest stays visible!
    //    With closer wall at 1.40m (65cm closer) -> tol_m=0.06m STILL 100% clips!
    auto metres_to_rz = [](float m) -> float {
        const float lx = (0.05f * 5000.0f) / (5000.0f - 0.05f);
        const float ly = 1.0f / 5000.0f;
        return (1.0f - m * ly) * lx / m;
    };
    g_mock_depth_split_x = W;
    g_mock_depth_near = metres_to_rz(1.98f);
    FramePlan p_nobias = make_plan(false);
    p_nobias.depth_tol_m = 0.0f;
    std::vector<uint32_t> img_nb, img_bias, img_close;
    run_frame_and_decode(&p_nobias, &img_nb, nullptr, nullptr);
    FramePlan p_bias = make_plan(false);
    p_bias.depth_tol_m = 0.15f; // pushes 1.98m wall to 2.13m -> reveals front suit!
    run_frame_and_decode(&p_bias, &img_bias, nullptr, nullptr);
    g_mock_depth_near = metres_to_rz(1.40f); // far closer than 1.40 + 0.15 = 1.55m < suit (~2.0m)!
    run_frame_and_decode(&p_bias, &img_close, nullptr, nullptr);
    const uint32_t cnt_nb = count_region(img_nb, 0, W);
    const uint32_t cnt_bias = count_region(img_bias, 0, W);
    const uint32_t cnt_close = count_region(img_close, 0, W);
    std::printf("    [scene-depth metre bias] wall@1.98m tol=0:%u tol=0.15m:%u wall@1.40m tol=0.15m:%u\n",
                cnt_nb, cnt_bias, cnt_close);
    T_GT(cnt_bias, cnt_nb + 10000u);
    T_EQ(cnt_close, 0u);

    // 5. shader_24 3D HUD Plasma Beam (P.w > 4.5, behind_keep=0) & 3D Scanner Marker (Q.x > 0, Q.y = behind_keep) (#51):
    //    Wall on left half at 2.0m, open sky on right half.
    g_mock_depth_split_x = W / 2;
    g_mock_depth_near = metres_to_rz(2.0f);
    g_mock_depth_far = 0.0f;
    FramePlan p_hud3d{};
    p_hud3d.render_w = W; p_hud3d.render_h = H;
    p_hud3d.draw_suit = false;
    p_hud3d.draw_hud = true;
    p_hud3d.hud_c.size[0] = static_cast<float>(W);
    p_hud3d.hud_c.size[1] = static_cast<float>(H);
    p_hud3d.hud_c.opacity = 1.0f;
    p_hud3d.hud_c.self = 0.5f;
    p_hud3d.hud_c.half0 = 0.52f;
    p_hud3d.hud_c.right[0] = 1.0f; p_hud3d.hud_c.up[1] = 1.0f; p_hud3d.hud_c.back[2] = 1.0f; // looking along -Z
    // 3D Plasma Beam spanning left->right at camera depth z = 5.0m (behind 2.0m left wall, in front of right sky!)
    {
        const HudVertex bq[4] = {
            {{400.f, 440.f}, {-2.0f, 0.0f}, {-5.0f, 2.0f, 0.0f, 5.10f}, {80, 220, 255, 255}, {0.0f, -5.0f}, {0.f, 0.f}},
            {{1520.f, 440.f}, {-2.0f, 0.0f}, {-5.0f, 2.0f, 0.0f, 5.10f}, {80, 220, 255, 255}, {0.0f, -5.0f}, {0.f, 0.f}},
            {{1520.f, 640.f}, {-2.0f, 0.0f}, {-5.0f, 2.0f, 0.0f, 5.10f}, {80, 220, 255, 255}, {0.0f, -5.0f}, {0.f, 0.f}},
            {{400.f, 640.f}, {-2.0f, 0.0f}, {-5.0f, 2.0f, 0.0f, 5.10f}, {80, 220, 255, 255}, {0.0f, -5.0f}, {0.f, 0.f}},
        };
        p_hud3d.hud_verts.insert(p_hud3d.hud_verts.end(), bq, bq + 4);
    }
    // Two identical 3D scanner markers (Mode 6 solid rect, depth = 10m -> Q.x = 0.1f, behind_keep = Q.y = 0.25f):
    // Left marker at x=[200..280] (behind 2m wall -> dimmed to ~25%), right marker at x=[1640..1720] (sky -> 100%)
    auto push_3d_marker = [&](float x0, float y0, float x1, float y1, float inv_d, float keep) {
        const HudVertex mq[4] = {
            {{x0, y0}, {0.f, 0.f}, {0.f, 0.f, 0.f, 2.0f}, {80, 230, 255, 240}, {inv_d, keep}, {0.f, 0.f}},
            {{x1, y0}, {1.f, 0.f}, {0.f, 0.f, 0.f, 2.0f}, {80, 230, 255, 240}, {inv_d, keep}, {0.f, 0.f}},
            {{x1, y1}, {1.f, 1.f}, {0.f, 0.f, 0.f, 2.0f}, {80, 230, 255, 240}, {inv_d, keep}, {0.f, 0.f}},
            {{x0, y1}, {0.f, 1.f}, {0.f, 0.f, 0.f, 2.0f}, {80, 230, 255, 240}, {inv_d, keep}, {0.f, 0.f}},
        };
        p_hud3d.hud_verts.insert(p_hud3d.hud_verts.end(), mq, mq + 4);
    };
    push_3d_marker(200.f, 150.f, 280.f, 230.f, 0.1f, 0.25f);
    push_3d_marker(1640.f, 150.f, 1720.f, 230.f, 0.1f, 0.25f);

    std::vector<uint32_t> img_hud3d;
    run_frame_and_decode(&p_hud3d, &img_hud3d, nullptr, nullptr);
    const PixelBox beam_l = measure_box(img_hud3d, W, H, 400, 440, 920, 640, 16);
    const PixelBox beam_r = measure_box(img_hud3d, W, H, 1000, 440, 1520, 640, 16);
    const uint32_t mark_l_a = img_hud3d[190u * W + 240u] >> 24;
    const uint32_t mark_r_a = img_hud3d[190u * W + 1680u] >> 24;
    std::printf("    [scene-depth HUD 3D] beam=(L:%d, R:%d) marker_alpha=(behind_wall:%u, sky:%u)\n",
                beam_l.count, beam_r.count, mark_l_a, mark_r_a);
    T_EQ(beam_l.count, 0);
    T_GT(beam_r.count, 2000);
    T_GT(mark_r_a, 200u);
    T_GT(mark_l_a, 35u);
    T_LT(mark_l_a, 90u);

    // 6. 3-frame HUD tile cache stale-hash ghosting regression (2D -> 2D+3D beam/marker -> 2D with scene depth):
    //    Verifies Frame 2 (3D beam/marker enters tile T) invalidates cacheability so hud_tile_commit_cache()
    //    NEVER re-commits Frame 1's 2D hash H_2D and causes Frame 3 to falsely hit & freeze the 3D beam/marker!
    {
        // 6a. Direct HUD tile cache state machine verification on shared tile (tx=18, ty=8 => x=[1152..1216), y=[512..576))
        const uint32_t tx = 18u, ty = 8u;
        const uint32_t tile_idx = ty * ((W + 63u) >> 6) + tx;
        d3d12::hud_invalidate_tile_cache();

        std::vector<d3d12::HudVertex> hv2d(4), hv3d_beam(8), hv3d_mark(8);
        std::vector<uint32_t> hi2d = {0, 1, 2, 0, 2, 3};
        std::vector<uint32_t> hi3d = {0, 1, 2, 0, 2, 3, 4, 5, 6, 4, 6, 7};
        auto set_q = [](d3d12::HudVertex* dst, float x0, float y0, float x1, float y1,
                        float pw, float qx, float qy, uint32_t col) {
            dst[0] = {{x0, y0}, {0.f, 0.f}, {0.f, 0.f, 0.f, pw}, col, {qx, qy}, {0.f, 0.f}};
            dst[1] = {{x1, y0}, {1.f, 0.f}, {0.f, 0.f, 0.f, pw}, col, {qx, qy}, {0.f, 0.f}};
            dst[2] = {{x1, y1}, {1.f, 1.f}, {0.f, 0.f, 0.f, pw}, col, {qx, qy}, {0.f, 0.f}};
            dst[3] = {{x0, y1}, {0.f, 1.f}, {0.f, 0.f, 0.f, pw}, col, {qx, qy}, {0.f, 0.f}};
        };
        set_q(hv2d.data(), 1160.f, 520.f, 1200.f, 560.f, 2.0f, 0.f, 0.f, 0xff40d0ffu);
        std::memcpy(hv3d_beam.data(), hv2d.data(), 4 * sizeof(d3d12::HudVertex));
        set_q(hv3d_beam.data() + 4, 1152.f, 512.f, 1216.f, 576.f, 5.10f, 0.f, -5.0f, 0xffffe050u);
        std::memcpy(hv3d_mark.data(), hv2d.data(), 4 * sizeof(d3d12::HudVertex));
        set_q(hv3d_mark.data() + 4, 1152.f, 512.f, 1216.f, 576.f, 2.0f, 0.1f, 0.25f, 0xffff6060u);

        auto run_cache_step = [&](std::vector<d3d12::HudVertex>& v, std::vector<uint32_t>& idx, bool& out_nonempty) -> bool {
            d3d12::FramePacket fp{};
            fp.width = W; fp.height = H; fp.is_main_overlay = true;
            fp.hud_draw_count = 1u;
            fp.hud_verts = v.data();
            fp.hud_vert_count = static_cast<uint32_t>(v.size());
            fp.hud_indices = idx.data();
            fp.hud_index_count = static_cast<uint32_t>(idx.size());
            fp.hud_draws[0].cb.size[0] = static_cast<float>(W);
            fp.hud_draws[0].cb.size[1] = static_cast<float>(H);
            fp.hud_draws[0].cb.opacity = 1.0f;
            fp.hud_draws[0].vb_count = fp.hud_vert_count;
            fp.hud_draws[0].idx_count = fp.hud_index_count;
            d3d12::hud_prepare_frame(fp, 1u);
            d3d12::hud_run_bin_worker(fp, 0u, 1u);
            const bool hit = d3d12::hud_tile_unchanged(fp, tile_idx, 1u, out_nonempty);
            if (!hit) d3d12::hud_tile_commit_cache(tile_idx, true);
            return hit;
        };

        bool ne = false;
        // Frame 1: 2D HUD only -> cold miss + commit H_2D; repeated Frame 1b -> cache HIT!
        T_CHECK(!run_cache_step(hv2d, hi2d, ne));
        T_CHECK( run_cache_step(hv2d, hi2d, ne));
        T_CHECK(ne);
        // Frame 2 (3D beam enters tile while depth active) -> MUST miss & NOT re-commit H_2D!
        T_CHECK(!run_cache_step(hv3d_beam, hi3d, ne));
        // Frame 3 (3D beam leaves, back to plain 2D) -> MUST miss (zero ghosting!), then Frame 4 hits cleanly!
        T_CHECK(!run_cache_step(hv2d, hi2d, ne));
        T_CHECK( run_cache_step(hv2d, hi2d, ne));
        // Same 3-frame cycle for 3D scanner marker (Q.x > 0)
        T_CHECK(!run_cache_step(hv3d_mark, hi3d, ne));
        T_CHECK(!run_cache_step(hv2d, hi2d, ne));
        T_CHECK( run_cache_step(hv2d, hi2d, ne));
        d3d12::hud_invalidate_tile_cache();

        // 6b. Full end-to-end 3-frame BC7 decode: 2D -> 2D+3D beam -> 2D proves pixel-level zero ghosting!
        FramePlan p2d{};
        p2d.render_w = W; p2d.render_h = H;
        p2d.draw_suit = false; p2d.draw_hud = true;
        p2d.hud_c = p_hud3d.hud_c;
        push_hud_quad(p2d.hud_verts, 1160.f, 520.f, 1200.f, 560.f, 0.f, 0.f, 1.f, 1.f,
                      0.f, 0.f, 0.f, 2.0f, 80, 220, 255, 220);
        std::vector<uint32_t> img_f1, img_f2, img_f3;
        run_frame_and_decode(&p2d, &img_f1, nullptr, nullptr);
        run_frame_and_decode(&p_hud3d, &img_f2, nullptr, nullptr);
        run_frame_and_decode(&p2d, &img_f3, nullptr, nullptr);
        const PixelBox f2_beam = measure_box(img_f2, W, H, 1260, 440, 1500, 640, 16);
        const PixelBox f3_ghost = measure_box(img_f3, W, H, 1260, 440, 1500, 640, 16);
        std::printf("    [scene-depth HUD 3-frame] f2_beam=%d f3_ghost=%d (expect 0)\n", f2_beam.count, f3_ghost.count);
        T_GT(f2_beam.count, 1000);
        T_EQ(f3_ghost.count, 0);
        T_CHECK(img_f1 == img_f3);
    }

    // Restore default stub state
    g_mock_depth_enabled = false;
    g_mock_depth_split_x = 0;
    g_mock_depth_near = 0.0f;
    g_mock_depth_far = 0.0f;
}

// ---------------------------------------------------------------------------
// Test 9: Realistic Full-VIronMan Stress Benchmark (Standing + Flying)
//   Reproduces exact VIronMan tilted/curved/gradient HUD + 269k/449k suit +
//   shadow + env-capture CopyTextureRegion + flight VFX + scene depth + BC7!
// ---------------------------------------------------------------------------

void push_hud_tilted_quad(std::vector<HudVertex>& v,
                          float x0, float y0, float x1, float y1,
                          float x2, float y2, float x3, float y3,
                          float u0, float v0, float u1, float v1,
                          float px, float py, float pz, float pw,
                          uint8_t r0, uint8_t g0, uint8_t b0, uint8_t a0,
                          uint8_t r1, uint8_t g1, uint8_t b1, uint8_t a1) {
    const HudVertex q[4] = {
        {{x0, y0}, {u0, v0}, {px, py, pz, pw}, {r0, g0, b0, a0}, {0.f, 0.f}, {0.f, 0.f}},
        {{x1, y1}, {u1, v0}, {px, py, pz, pw}, {r0, g0, b0, a0}, {0.f, 0.f}, {0.f, 0.f}},
        {{x2, y2}, {u1, v1}, {px, py, pz, pw}, {r1, g1, b1, a1}, {0.f, 0.f}, {0.f, 0.f}},
        {{x3, y3}, {u0, v1}, {px, py, pz, pw}, {r1, g1, b1, a1}, {0.f, 0.f}, {0.f, 0.f}},
    };
    v.insert(v.end(), q, q + 4);
}

void build_realistic_ironman_hud(std::vector<HudVertex>& hv, HudC& hc, float jitter_x, float jitter_y) {
    hv.clear();
    hc = {};
    hc.size[0] = 1920.0f;
    hc.size[1] = 1080.0f;
    hc.opacity = 1.0f;
    hc.time = 3.2f;
    hc.to_part[0] = 1.0f;
    hc.to_part[3] = 128.0f;
    auto rgba8 = [](uint8_t r, uint8_t g, uint8_t b, uint8_t a) -> uint32_t {
        return uint32_t{r} | (uint32_t{g} << 8) | (uint32_t{b} << 16) | (uint32_t{a} << 24);
    };
    hc.part[0] = 0;
    for (int i = 1; i < 16; i++) hc.part[i] = rgba8(0, 215, 255, 230);
    constexpr float kAW = 1024.0f, kAH = 10304.0f;

    // 1. Full-edge tilted visor gradient border & corner glows (Mode 6 gradient + Mode 8 glow)
    push_hud_tilted_quad(hv, 0.f + jitter_x, 0.f + jitter_y, 1920.f + jitter_x, 0.f + jitter_y,
                         1860.f + jitter_x, 90.f + jitter_y, 60.f + jitter_x, 90.f + jitter_y,
                         0.f, 0.f, 1.f, 1.f, 0.8f, 0.f, 0.f, 2.0f,
                         10, 90, 140, 95, 10, 90, 140, 0);
    push_hud_tilted_quad(hv, 60.f + jitter_x, 990.f + jitter_y, 1860.f + jitter_x, 990.f + jitter_y,
                         1920.f + jitter_x, 1080.f + jitter_y, 0.f + jitter_x, 1080.f + jitter_y,
                         0.f, 0.f, 1.f, 1.f, 0.8f, 0.f, 0.f, 2.0f,
                         10, 90, 140, 0, 10, 90, 140, 95);
    // 4 tilted corner quadratic glows (Mode 8)
    for (int c = 0; c < 4; c++) {
        const float cx = (c & 1) ? 1740.f : 180.f;
        const float cy = (c & 2) ? 920.f : 160.f;
        push_hud_tilted_quad(hv, cx - 180.f + jitter_x, cy - 110.f + jitter_y,
                             cx + 190.f + jitter_x, cy - 95.f + jitter_y,
                             cx + 175.f + jitter_x, cy + 120.f + jitter_y,
                             cx - 190.f + jitter_x, cy + 105.f + jitter_y,
                             -1.f, -1.f, 1.f, 1.f, 1.f, 0.f, 0.f, 4.0f,
                             40, 210, 255, 130, 40, 210, 255, 130);
    }

    // 2. Perspective-tilted Top-Left F.R.I.D.A.Y. panel + SDF border (realistic P.z=240px!) + 80 gradient/crisp/SDF glyphs
    push_hud_tilted_quad(hv, 52.f + jitter_x, 42.f + jitter_y, 560.f + jitter_x, 66.f + jitter_y,
                         542.f + jitter_x, 265.f + jitter_y, 44.f + jitter_x, 232.f + jitter_y,
                         -1.f, -1.f, 1.f, 1.f, 18.f, 5.f, 240.f, 0.2f,
                         30, 200, 255, 170, 30, 200, 255, 170);
    for (int row = 0; row < 5; row++) {
        for (int col = 0; col < 16; col++) {
            const float bx = 72.f + static_cast<float>(col) * 28.f + jitter_x;
            const float by = 72.f + static_cast<float>(row) * 34.f + static_cast<float>(col) * 1.1f + jitter_y;
            const float mode = (row == 0) ? 1.0f : -1.0f; // Mode 5 SDF header + Mode 3 crisp glyphs
            const float p0 = (row == 0) ? 4.0f : 1.0f;
            const float p1 = (row == 0) ? 0.5f : 0.0f;
            // Include per-vertex gradient glyphs (top bright cyan -> bottom deep blue) to verify gradient fast path!
            push_hud_tilted_quad(hv, bx, by, bx + 26.f, by + 1.4f, bx + 25.f, by + 27.4f, bx - 1.f, by + 26.f,
                                 (16.f + static_cast<float>(col * 18)) / kAW, 16.f / kAH,
                                 (38.f + static_cast<float>(col * 18)) / kAW, 54.f / kAH,
                                 p0, p1, 0.f, mode, 170, 242, 255, 245, 90, 195, 255, 220);
        }
    }

    // 3. Curved Bottom Compass Arc + Speed/Alt Gauges (90 rotated Mode 4 ticks with REALISTIC P.z = 12..24 px!)
    for (int i = 0; i < 90; i++) {
        const float a = -0.9f + static_cast<float>(i) * (1.8f / 89.0f);
        const float ca = std::cos(a), sa = std::sin(a);
        const float rx = 960.f + sa * 520.f + jitter_x;
        const float ry = 1320.f - ca * 420.f + jitter_y;
        const float len = (i % 5 == 0) ? 24.f : 12.f;
        const float wid = (i % 5 == 0) ? 3.5f : 2.0f;
        const float tx = ca * wid, ty = sa * wid;
        const float nx = sa * len, ny = -ca * len;
        push_hud_tilted_quad(hv, rx - tx, ry - ty, rx + tx, ry + ty,
                             rx + nx + tx, ry + ny + ty, rx + nx - tx, ry + ny - ty,
                             -1.f, 0.f, 1.f, 1.f, 0.4f, 1.5f, len, 0.0f,
                             80, 230, 255, 210, 80, 230, 255, 210);
    }
    for (int i = 0; i < 40; i++) {
        const float bx = 460.f + static_cast<float>(i) * 25.f + jitter_x;
        const float by = 928.f + std::sin(static_cast<float>(i) * 0.15f) * 18.f + jitter_y;
        push_hud_tilted_quad(hv, bx, by, bx + 22.f, by - 1.5f, bx + 23.f, by + 24.5f, bx + 1.f, by + 26.f,
                             (16.f + static_cast<float>((i & 15) * 20)) / kAW, 9200.f / kAH,
                             (38.f + static_cast<float>((i & 15) * 20)) / kAW, 9236.f / kAH,
                             1.f, 0.f, 0.f, -1.0f, 150, 238, 255, 235, 150, 238, 255, 235);
    }

    // 4. Top-Right Rotated Arc Reactor Dial (Mode 7 radial dot + 24 rotated Mode 4 bars with REALISTIC P.z = 22px!)
    push_hud_tilted_quad(hv, 1615.f + jitter_x, 75.f + jitter_y, 1825.f + jitter_x, 60.f + jitter_y,
                         1840.f + jitter_x, 270.f + jitter_y, 1630.f + jitter_x, 285.f + jitter_y,
                         -1.f, -1.f, 1.f, 1.f, 0.7f, 0.15f, 0.f, 3.0f,
                         90, 235, 255, 240, 90, 235, 255, 240);
    for (int i = 0; i < 24; i++) {
        const float a = static_cast<float>(i) * (6.2831853f / 24.0f);
        const float ca = std::cos(a), sa = std::sin(a);
        const float cx = 1727.f + ca * 82.f + jitter_x;
        const float cy = 172.f + sa * 82.f + jitter_y;
        const float tx = -sa * 4.0f, ty = ca * 4.0f;
        const float nx = ca * 22.f, ny = sa * 22.f;
        push_hud_tilted_quad(hv, cx - tx, cy - ty, cx + tx, cy + ty,
                             cx + nx + tx, cy + ny + ty, cx + nx - tx, cy + ny - ty,
                             -1.f, 0.f, 1.f, 1.f, 0.5f, 1.2f, 22.0f, 0.0f,
                             100, 240, 255, 225, 100, 240, 255, 225);
    }

    // 5. Axis-aligned Quad Integrity Silhouette (P.z > 0.5, P.w < -0.5) + Tilted Integrity Silhouette
    push_hud_quad(hv, 1480.f + jitter_x, 670.f + jitter_y, 1595.f + jitter_x, 935.f + jitter_y,
                  512.f / kAW, 16.f / kAH, 608.f / kAW, 240.f / kAH,
                  1.f, 0.f, 1.0f, -1.0f, 0, 0, 0, 255);
    push_hud_tilted_quad(hv, 1650.f + jitter_x, 670.f + jitter_y, 1790.f + jitter_x, 658.f + jitter_y,
                         1780.f + jitter_x, 935.f + jitter_y, 1640.f + jitter_x, 947.f + jitter_y,
                         512.f / kAW, 16.f / kAH, 608.f / kAW, 240.f / kAH,
                         1.f, 0.f, 1.0f, -1.0f, 0, 0, 0, 255, 0, 0, 0, 255);
}

void test_realistic_vironman_stress_benchmark() {
    // Upload HUD atlas once
    {
        FramePlan up{};
        up.render_w = 1920; up.render_h = 1080;
        up.draw_suit = false; up.draw_hud = true; up.hud_upload_atlas = true;
        build_realistic_ironman_hud(up.hud_verts, up.hud_c, 0.f, 0.f);
        run_frame_and_decode(&up, nullptr, nullptr, nullptr);
    }
    const auto* atlas_res = reinterpret_cast<const d3d12::Resource*>(g_h.tex_atlas);
    const uint64_t atlas_gen_before = atlas_res->upload_gen;
    T_GT(atlas_gen_before, 0ull);
    const std::string out_dir = vtest::render_out_dir();
    vtest::ensure_dir(out_dir);

    // Scenario A: STANDING STILL (269,540 tris + shadow + env-capture CopyTextureRegion + full tilted HUD + depth + BC7)
    g_mock_depth_enabled = true;
    g_mock_depth_split_x = 1920;
    g_mock_depth_near = 0.0f; // far background depth (unoccluded, exercises depth tile fill!)
    g_mock_depth_far = 0.0f;

    double st_tot = 0, st_skin = 0, st_bin = 0, st_suit = 0, st_hud = 0, st_bc7 = 0;
    uint32_t st_hq = 0, st_ht = 0, st_tpx = 0;
    constexpr int kN = 8;
    for (int f = 0; f < kN; f++) {
        FramePlan p{};
        p.render_w = 1920; p.render_h = 1080;
        p.cam = {{0.0f, 2.25f, 0.85f}, {0.0f, 0.0f, -0.10f}, 55.0f, 0.05f, 5000.0f};
        p.draw_suit = true;
        p.all_7_groups = false; // 269,540 main tris
        p.run_shadow = true;
        p.simulate_env_capture_copy = true;
        p.draw_hud = true;
        build_realistic_ironman_hud(p.hud_verts, p.hud_c, 0.0f, 0.0f);
        std::vector<uint32_t> snap;
        int sw = 0, sh = 0;
        const FrameTiming tm = run_frame_and_decode(&p, f == 0 ? &snap : nullptr,
                                                    f == 0 ? &sw : nullptr, f == 0 ? &sh : nullptr);
        if (f == 0) {
            T_CHECK(vtest::write_png_straight_argb_over_bg(out_dir + "/08_realistic_tilted_hud_stress.png",
                                                           snap.data(), sw, sh, 14, 18, 26));
        }
        if (f >= 2) {
            st_tot  += tm.total_worker_ms;
            st_skin += tm.skin_ms;
            st_bin  += tm.bin_ms;
            st_suit += tm.suit_ms;
            st_hud  += tm.hud_ms;
            st_bc7  += tm.bc7_ms;
            st_hq = tm.hud_quads; st_ht = tm.hud_tris; st_tpx = tm.hud_tri_px;
        }
    }
    // Verify per-frame CopyTextureRegion(env_capture, bb) NEVER invalidates the HUD atlas upload_gen!
    T_EQ(atlas_res->upload_gen, atlas_gen_before);
    const double sn = static_cast<double>(kN - 2);
    std::printf("    [STRESS Standing 269k+HUD] total=%.2fms (skin=%.2f bin=%.2f suit=%.2f hud=%.2f bc7=%.2f) hq=%u ht=%u tpx=%u\n",
                st_tot / sn, st_skin / sn, st_bin / sn, st_suit / sn, st_hud / sn, st_bc7 / sn, st_hq, st_ht, st_tpx);

    // Scenario B: FLYING (449,820 tris + shadow + 4 jets + cone + sparks + vibrating tilted HUD 0% cache + depth + BC7)
    double fl_tot = 0, fl_skin = 0, fl_bin = 0, fl_suit = 0, fl_hud = 0, fl_bc7 = 0;
    uint32_t fl_hq = 0, fl_ht = 0, fl_tpx = 0;
    uint64_t fl_enc = 0;
    for (int f = 0; f < kN; f++) {
        FramePlan p{};
        p.render_w = 1920; p.render_h = 1080;
        const float ang = static_cast<float>(f) * 0.11f;
        p.cam = {{std::sin(ang) * 2.1f, std::cos(ang) * 2.1f, 0.70f}, {0.0f, 0.0f, 0.05f}, 55.0f, 0.05f, 5000.0f};
        p.draw_suit = true;
        p.all_7_groups = true; // 449,820 tris (airbrakes open!)
        p.run_shadow = true;
        p.draw_thrusters = true;
        p.draw_sparks = true;
        p.draw_composite_vfx = true;
        p.simulate_env_capture_copy = true;
        p.draw_hud = true;
        // Flight vibration shifts entire HUD every frame (forces 100% HUD raster + dirty BC7!)
        const float jx = std::sin(static_cast<float>(f) * 1.9f) * 1.4f;
        const float jy = std::cos(static_cast<float>(f) * 2.3f) * 1.4f;
        build_realistic_ironman_hud(p.hud_verts, p.hud_c, jx, jy);
        std::vector<uint32_t> snap;
        int sw = 0, sh = 0;
        const FrameTiming tm = run_frame_and_decode(&p, f == 0 ? &snap : nullptr,
                                                    f == 0 ? &sw : nullptr, f == 0 ? &sh : nullptr);
        if (f == 0) {
            T_CHECK(vtest::write_png_straight_argb_over_bg(out_dir + "/09_realistic_flying_vfx_hud_stress.png",
                                                           snap.data(), sw, sh, 14, 18, 26));
        }
        if (f >= 2) {
            fl_tot  += tm.total_worker_ms;
            fl_skin += tm.skin_ms;
            fl_bin  += tm.bin_ms;
            fl_suit += tm.suit_ms;
            fl_hud  += tm.hud_ms;
            fl_bc7  += tm.bc7_ms;
            fl_enc  += tm.tiles_encoded;
            fl_hq = tm.hud_quads; fl_ht = tm.hud_tris; fl_tpx = tm.hud_tri_px;
        }
    }
    T_EQ(atlas_res->upload_gen, atlas_gen_before);
    T_EQ(st_tpx, 0u);
    T_EQ(fl_tpx, 0u);
    std::printf("    [STRESS Flying 449k+VFX+HUD] total=%.2fms (skin=%.2f bin=%.2f suit=%.2f hud=%.2f bc7=%.2f) enc=%.1f hq=%u ht=%u tpx=%u\n",
                fl_tot / sn, fl_skin / sn, fl_bin / sn, fl_suit / sn, fl_hud / sn, fl_bc7 / sn,
                static_cast<double>(fl_enc) / sn, fl_hq, fl_ht, fl_tpx);

    g_mock_depth_enabled = false;
    T_GT(st_ht, 100u);
    T_GT(fl_ht, 100u);
}

// ---------------------------------------------------------------------------
// Test 10: shader_10 PBR Lighting, Shadow, Indoor & Night Parity Diagnostics
// ---------------------------------------------------------------------------
void test_shader10_pbr_lighting_and_contrast_parity() {
    const std::string out_dir = vtest::render_out_dir();
    vtest::ensure_dir(out_dir);

    auto measure_suit_luma = [](const std::vector<uint32_t>& img, int w, int h,
                                double& out_mean_luma, double& out_red_luma, double& out_p10, double& out_p90,
                                double& out_cyan_luma, int& out_cyan_px) {
        std::vector<uint8_t> lumas;
        double sum_l = 0.0, sum_r = 0.0, sum_c = 0.0;
        int n_r = 0, n_c = 0;
        for (int i = 0; i < w * h; i++) {
            const uint32_t px = img[i];
            if ((px >> 24) < 200u) continue;
            const uint32_t r = (px >> 16) & 255u;
            const uint32_t g = (px >> 8) & 255u;
            const uint32_t b = px & 255u;
            const double l = 0.2126 * r + 0.7152 * g + 0.0722 * b;
            lumas.push_back(static_cast<uint8_t>(l + 0.5));
            sum_l += l;
            if (b > 150u && g > 135u && b >= r + 8u) {
                sum_c += l;
                n_c++;
            } else if (r > g + 20u && r > b + 20u) {
                sum_r += l;
                n_r++;
            }
        }
        std::sort(lumas.begin(), lumas.end());
        out_mean_luma = lumas.empty() ? 0.0 : sum_l / static_cast<double>(lumas.size());
        out_red_luma  = n_r ? sum_r / static_cast<double>(n_r) : 0.0;
        out_p10       = lumas.empty() ? 0.0 : lumas[lumas.size() / 10];
        out_p90       = lumas.empty() ? 0.0 : lumas[(lumas.size() * 9) / 10];
        out_cyan_luma = n_c ? sum_c / static_cast<double>(n_c) : 0.0;
        out_cyan_px   = n_c;
    };

    auto run_lit = [&](const char* tag, float sx, float sy, float sz, float reach, const char* png) {
        FramePlan p{};
        p.render_w = 1920; p.render_h = 1080;
        // Front 3/4 view showing red armor, gold faceplate/abs, Arc Reactor, eyes, and self-shadows
        p.cam = {{0.0f, -2.15f, 0.55f}, {0.0f, 0.0f, 0.08f}, 55.0f, 0.05f, 5000.0f};
        p.all_7_groups = false;
        p.run_shadow = true;
        p.use_custom_sun = true;
        p.sun_dir[0] = sx; p.sun_dir[1] = sy; p.sun_dir[2] = sz;
        p.sun_reach = reach;
        std::vector<uint32_t> img;
        int ow = 0, oh = 0;
        run_frame_and_decode(&p, &img, &ow, &oh);
        T_CHECK(vtest::write_png_straight_argb_over_bg(out_dir + "/" + png, img.data(), ow, oh, 18, 22, 30));
        double mean_l = 0, red_l = 0, p10 = 0, p90 = 0, cyan_l = 0;
        int cyan_px = 0;
        measure_suit_luma(img, ow, oh, mean_l, red_l, p10, p90, cyan_l, cyan_px);
        std::printf("    [PBR %-12s] mean=%.1f red=%.1f p10=%.1f p90=%.1f contrast=%.2fx cyan=%.1f (%dpx)\n",
                    tag, mean_l, red_l, p10, p90, p10 > 1.0 ? (p90 / p10) : p90, cyan_l, cyan_px);
        return std::make_tuple(mean_l, red_l, p10, p90, cyan_l, cyan_px);
    };

    // 1. Sunlit outdoor midday (side-front light -> bright sunlit side + dark self-shadowed side!)
    auto sunlit = run_lit("sunlit-day", 0.72f, -0.35f, 0.60f, 1.0f, "07a_pbr_sunlit_day.png");
    // 2. Backlit outdoor midday (sun behind suit -> camera sees shadowed front!)
    auto backlit = run_lit("backlit-day", 0.25f, 0.85f, 0.46f, 1.0f, "07b_pbr_backlit_day.png");
    // 3. Indoors / building shadow (daytime sun_z > 0, sun_reaches_him == 0.0!)
    auto shadow = run_lit("indoor-shd", 0.48f, -0.58f, 0.66f, 0.0f, "07c_pbr_indoor_shadow.png");
    // 4. Night (sun below horizon, sun_reaches_him == 0.0 -> dark armor + glowing Arc Reactor!)
    auto night = run_lit("night", 0.30f, -0.40f, -0.50f, 0.0f, "07d_pbr_night.png");

    // Strict shader_10 PBR lighting & contrast parity assertions (eliminating full-bright):
    // 1. Directional sunlit red armor must be dramatically brighter than backlit red armor (>= 1.40x)
    T_GT(std::get<1>(sunlit), std::get<1>(backlit) * 1.40);
    // 2. Direct sun outdoor mean must be significantly brighter than indoor shadow (>= 1.60x)
    T_GT(std::get<0>(sunlit), std::get<0>(shadow) * 1.60);
    // 3. Indoor/shadow and night armor must stay grounded & dark (no washed-out full bright!)
    T_LT(std::get<0>(shadow), 45.0);
    T_LT(std::get<0>(night), 25.0);
    T_GT(std::get<0>(shadow), std::get<0>(night));
    // 4. Strong specular/shadow dynamic range on sunlit suit (p90 / p10 > 3.5)
    T_GT(std::get<3>(sunlit), std::get<2>(sunlit) * 3.5);
    // 5. Crisp glowing cyan Arc Reactor & eyes clearly visible at night (luma > 6x armor mean)
    T_GT(std::get<5>(night), 500);
    T_GT(std::get<4>(night), std::get<0>(night) * 6.0);
}

// ---------------------------------------------------------------------------
// Test 11: Run 4 Exact shader_09 Thrusters (jet.w radius / jet_to.w length),
//          Veil Slipstream, and shader_14/15/19 Analytic Sparks & Repair Motes
// ---------------------------------------------------------------------------
void test_run4_thrusters_veil_and_analytic_sparks() {
    const std::string out_dir = vtest::render_out_dir();
    vtest::ensure_dir(out_dir);

    int ow = 0, oh = 0;
    FramePlan base{};
    base.render_w = 1920; base.render_h = 1080;
    base.cam = {{0.0f, -2.90f, -0.15f}, {0.0f, 0.0f, -0.35f}, 58.0f, 0.05f, 5000.0f};
    base.all_7_groups = false;

    std::vector<uint32_t> img_base, img_off, img_jets, img_all_fx;
    run_frame_and_decode(&base, &img_base, &ow, &oh);

    // 1. Verify jet[j].w = 0.045m (radius) with jet_to[j].w = 0.0m (length == 0) emits ZERO plumes!
    FramePlan off_plan = base;
    off_plan.draw_thrusters = true;
    off_plan.jets_zero_len = true;
    run_frame_and_decode(&off_plan, &img_off, &ow, &oh);
    d3d12::SuitAuditSnap snap_off{};
    d3d12::suit_get_audit_snap(snap_off);
    T_EQ(snap_off.active_jets, 0u);
    int off_extra = 0;
    for (size_t i = 0; i < img_off.size(); i++) {
        if ((img_base[i] >> 24) < 8 && (img_off[i] >> 24) >= 16) off_extra++;
    }
    T_EQ(off_extra, 0);

    // 2. Active 4-nozzle thrusters (palms + boots): bright white-gold Mach core + warm orange halo!
    FramePlan jet_plan = base;
    jet_plan.draw_thrusters = true;
    run_frame_and_decode(&jet_plan, &img_jets, &ow, &oh);
    d3d12::SuitAuditSnap snap_jets{};
    d3d12::suit_get_audit_snap(snap_jets);
    T_EQ(snap_jets.active_jets, 4u);
    T_NEAR(snap_jets.jet_r[0], 0.045, 0.002);
    T_NEAR(snap_jets.jet_len[2], 1.35, 0.02);

    int jet_extra = 0, jet_hot_core = 0, jet_orange = 0;
    for (size_t i = 0; i < img_jets.size(); i++) {
        if ((img_base[i] >> 24) < 8 && (img_jets[i] >> 24) >= 24) {
            jet_extra++;
            const uint32_t r = (img_jets[i] >> 16) & 255u;
            const uint32_t g = (img_jets[i] >> 8) & 255u;
            const uint32_t b = img_jets[i] & 255u;
            if (r > 215 && g > 175) jet_hot_core++;
            if (r > 130 && r > b + 35) jet_orange++;
        }
    }
    std::printf("    [Run4 Jets] active=%u extra_px=%d hot_core=%d warm_orange=%d\n",
                snap_jets.active_jets, jet_extra, jet_hot_core, jet_orange);
    T_GT(jet_extra, 1500);
    T_GT(jet_hot_core, 150);
    T_GT(jet_orange, 800);

    // 3. Full flight VFX combo: 4 thrusters + veil slipstream + shader_15 ballistic sparks + shader_19 nanotech repair motes!
    FramePlan fx_plan = base;
    fx_plan.draw_thrusters = true;
    fx_plan.draw_veil = true;
    fx_plan.draw_sparks = true;
    fx_plan.draw_repair_motes = true;
    run_frame_and_decode(&fx_plan, &img_all_fx, &ow, &oh);
    d3d12::SuitAuditSnap snap_fx{};
    d3d12::suit_get_audit_snap(snap_fx);
    T_CHECK(vtest::write_png_straight_argb_over_bg(out_dir + "/10_run4_thrusters_veil_sparks.png",
                                                   img_all_fx.data(), ow, oh, 10, 14, 24));
    T_EQ(snap_fx.veil_active, 1u);
    T_GT(snap_fx.spark_quads, 100u);
    int fx_over_jets = 0;
    for (size_t i = 0; i < img_all_fx.size(); i++) {
        if (img_all_fx[i] != img_jets[i]) fx_over_jets++;
    }
    std::printf("    [Run4 Veil+Sparks+Motes] veil=%u spark_quads=%u diff_over_jets=%d bloom_tiles=%u\n",
                snap_fx.veil_active, snap_fx.spark_quads, fx_over_jets, snap_fx.bloom_tiles);
    T_GT(fx_over_jets, 2000);
    T_GT(snap_fx.bloom_tiles, 0u);
}

// ---------------------------------------------------------------------------
// Test 12: Run 4 Standalone Arc Reactor Depth Tolerance (part.z == 0.040m),
//          Parallel Onion Snapshot, Emissive Bloom Halo, and Silhouette FXAA
// ---------------------------------------------------------------------------
void test_run4_reactor_depth_tol_bloom_and_fxaa() {
    // Isolate chest Arc Reactor triangles (mat_id == 3 near chest z in [0.15, 0.55], y < 0)
    std::vector<uint32_t> reactor_idx;
    const auto& verts = g_assets.suit_it.verts;
    const auto& idx = g_assets.suit_it.indices;
    const uint32_t n_idx = g_assets.suit_it.group_index_count[0];
    for (uint32_t i = 0; i + 2 < n_idx; i += 3) {
        const auto& v0 = verts[idx[i + 0]];
        const auto& v1 = verts[idx[i + 1]];
        const auto& v2 = verts[idx[i + 2]];
        if ((v0.kind[0] & 63u) == 3u && v0.pos[1] < -0.05f && v0.pos[2] > 0.15f && v0.pos[2] < 0.50f &&
            (v1.kind[0] & 63u) == 3u && (v2.kind[0] & 63u) == 3u) {
            reactor_idx.push_back(idx[i + 0]);
            reactor_idx.push_back(idx[i + 1]);
            reactor_idx.push_back(idx[i + 2]);
        }
    }
    T_GT(reactor_idx.size(), 90u);
    T_LT(reactor_idx.size(), 60000u); // triggers g_standalone_reactor == true!

    auto metres_to_rz = [](float m) -> float {
        const float lx = (0.05f * 5000.0f) / (5000.0f - 0.05f);
        const float ly = 1.0f / 5000.0f;
        return (1.0f - m * ly) * lx / m;
    };

    // Camera at y = -1.60 -> chest reactor sits at ~1.43m depth!
    FramePlan rp{};
    rp.render_w = 1920; rp.render_h = 1080;
    rp.cam = {{0.0f, -1.60f, 0.35f}, {0.0f, 0.0f, 0.35f}, 55.0f, 0.05f, 5000.0f};
    rp.custom_indices = &reactor_idx;
    rp.run_shadow = false;
    rp.part_tol_m = 0.040f; // Exact VIronMan standalone reactor part.z (previously rejected by strict pm > 0.04f!)

    // A. Unoccluded baseline + verify emissive bloom halo & FXAA!
    g_mock_depth_enabled = false;
    std::vector<uint32_t> img_r_open, img_r_shirt, img_r_back;
    int ow = 0, oh = 0;
    run_frame_and_decode(&rp, &img_r_open, &ow, &oh);
    const PixelBox open_box = measure_box(img_r_open, ow, oh, 0, 0, -1, -1, 16);
    d3d12::SuitAuditSnap s_open{};
    d3d12::suit_get_audit_snap(s_open);
    T_EQ(s_open.standalone_reactor, 1u);
    T_GE(s_open.tol_m, 0.10f);
    T_GT(s_open.bloom_tiles, 0u);
    T_GT(open_box.count, 500);

    // Count translucent antialiased/bloom halo pixels (0 < a < 240)
    int soft_halo_px = 0;
    for (uint32_t p : img_r_open) {
        const uint32_t a = p >> 24;
        if (a >= 8u && a <= 235u) soft_halo_px++;
    }
    T_GT(soft_halo_px, 100);

    // B. Shirt / pyramid-dilated chest 5cm closer than reactor (~1.38m): MUST SURVIVE!
    g_mock_snap_slices.store(0u, std::memory_order_relaxed);
    g_mock_snap_commits.store(0u, std::memory_order_relaxed);
    g_mock_depth_enabled = true;
    g_mock_depth_split_x = 1920u;
    g_mock_depth_near = metres_to_rz(1.38f);
    run_frame_and_decode(&rp, &img_r_shirt, &ow, &oh);
    const PixelBox shirt_box = measure_box(img_r_shirt, ow, oh, 0, 0, -1, -1, 16);
    T_GT(g_mock_snap_slices.load(std::memory_order_relaxed), 0u);
    T_GT(g_mock_snap_commits.load(std::memory_order_relaxed), 0u);

    // C. Jason's back / wall 30cm closer than reactor (~1.10m): MUST BE 100% OCCLUDED!
    g_mock_depth_near = metres_to_rz(1.10f);
    run_frame_and_decode(&rp, &img_r_back, &ow, &oh);
    const PixelBox back_box = measure_box(img_r_back, ow, oh, 0, 0, -1, -1, 16);
    d3d12::SuitAuditSnap s_back{};
    d3d12::suit_get_audit_snap(s_back);

    std::printf("    [Run4 Reactor Z+Bloom+FXAA] tol=%.3f open=%d shirt@5cm=%d back@30cm=%d halo_px=%d zcull=%u/%u snap=%u/%u\n",
                s_open.tol_m, open_box.count, shirt_box.count, back_box.count, soft_halo_px,
                s_back.z_culled_px, s_back.z_tested_px,
                g_mock_snap_slices.load(), g_mock_snap_commits.load());
    T_GT(shirt_box.count, open_box.count / 2);
    T_EQ(back_box.count, 0);
    T_GT(s_back.z_culled_px, 100u);

    g_mock_depth_enabled = false;
}

// ---------------------------------------------------------------------------
// Test 13: Run 4 Live GTA VI HDR Scene Color / IBL Reflections Parity
// ---------------------------------------------------------------------------
void test_run4_live_hdr_ibl_reflections() {
    const std::string out_dir = vtest::render_out_dir();
    vtest::ensure_dir(out_dir);

    auto measure_rb = [](const std::vector<uint32_t>& img) {
        double sum_r = 0.0, sum_g = 0.0, sum_b = 0.0;
        int n = 0;
        for (uint32_t p : img) {
            if ((p >> 24) < 220u) continue;
            const uint32_t r = (p >> 16) & 255u;
            const uint32_t g = (p >> 8) & 255u;
            const uint32_t b = p & 255u;
            // Exclude emissive cyan Arc Reactor/eyes so we measure metallic armor reflection tint!
            if (b > 165u && g > 155u && b > r + 25u) continue;
            sum_r += r; sum_g += g; sum_b += b;
            n++;
        }
        return std::make_tuple(n ? sum_r / n : 0.0, n ? sum_g / n : 0.0, n ? sum_b / n : 0.0);
    };

    FramePlan p{};
    p.render_w = 1920; p.render_h = 1080;
    p.cam = {{0.0f, -2.10f, 0.50f}, {0.0f, 0.0f, 0.08f}, 55.0f, 0.05f, 5000.0f};
    p.all_7_groups = false;
    p.use_custom_sun = true;
    p.sun_dir[0] = 0.3f; p.sun_dir[1] = -0.4f; p.sun_dir[2] = 0.5f;
    p.sun_reach = 0.0f; // shaded/indirect so reflections dominate!

    // A. Cool cyan Vice City ocean/sky HDR environment
    g_mock_env_enabled = true;
    g_mock_env_sky[0] = 0.10f; g_mock_env_sky[1] = 0.75f; g_mock_env_sky[2] = 2.40f;
    g_mock_env_hor[0] = 0.12f; g_mock_env_hor[1] = 0.90f; g_mock_env_hor[2] = 1.90f;
    g_mock_env_gnd[0] = 0.04f; g_mock_env_gnd[1] = 0.12f; g_mock_env_gnd[2] = 0.25f;
    std::vector<uint32_t> img_cool, img_warm, img_huge_hdr;
    int ow = 0, oh = 0;
    run_frame_and_decode(&p, &img_cool, &ow, &oh);
    d3d12::SuitAuditSnap s_live{};
    d3d12::suit_get_audit_snap(s_live);
    T_EQ(s_live.live_ibl, 1u);

    // B. Warm magenta/orange Vice City sunset neon HDR environment
    g_mock_env_sky[0] = 2.60f; g_mock_env_sky[1] = 0.32f; g_mock_env_sky[2] = 0.85f;
    g_mock_env_hor[0] = 3.20f; g_mock_env_hor[1] = 0.70f; g_mock_env_hor[2] = 0.18f;
    g_mock_env_gnd[0] = 0.35f; g_mock_env_gnd[1] = 0.10f; g_mock_env_gnd[2] = 0.08f;
    run_frame_and_decode(&p, &img_warm, &ow, &oh);
    T_CHECK(vtest::write_png_straight_argb_over_bg(out_dir + "/11_run4_live_hdr_ibl_sunset.png",
                                                   img_warm.data(), ow, oh, 28, 12, 24));

    // C. Extreme raw unexposed HDR values (e.g. 24.0 linear!) MUST NOT blow out shaded armor!
    g_mock_env_sky[0] = 24.0f; g_mock_env_sky[1] = 24.0f; g_mock_env_sky[2] = 24.0f;
    g_mock_env_hor[0] = 20.0f; g_mock_env_hor[1] = 20.0f; g_mock_env_hor[2] = 20.0f;
    g_mock_env_gnd[0] = 8.0f;  g_mock_env_gnd[1] = 8.0f;  g_mock_env_gnd[2] = 8.0f;
    run_frame_and_decode(&p, &img_huge_hdr, &ow, &oh);
    g_mock_env_enabled = false;

    auto cool_rgb = measure_rb(img_cool);
    auto warm_rgb = measure_rb(img_warm);
    auto huge_rgb = measure_rb(img_huge_hdr);
    const double cool_rb = std::get<0>(cool_rgb) / std::max(1.0, std::get<2>(cool_rgb));
    const double warm_rb = std::get<0>(warm_rgb) / std::max(1.0, std::get<2>(warm_rgb));
    const double huge_luma = 0.2126 * std::get<0>(huge_rgb) + 0.7152 * std::get<1>(huge_rgb) + 0.0722 * std::get<2>(huge_rgb);
    std::printf("    [Run4 Live HDR IBL] cool=(%.1f,%.1f,%.1f R/B=%.2f) warm=(%.1f,%.1f,%.1f R/B=%.2f) hugeHDR_luma=%.1f\n",
                std::get<0>(cool_rgb), std::get<1>(cool_rgb), std::get<2>(cool_rgb), cool_rb,
                std::get<0>(warm_rgb), std::get<1>(warm_rgb), std::get<2>(warm_rgb), warm_rb, huge_luma);
    T_GT(warm_rb, cool_rb * 1.45);
    T_LT(huge_luma, 75.0);
}

// ---------------------------------------------------------------------------
// Test 14: Run 4 Mod-Agnostic D3D12 Coverage & Debug Auditor Self-Test
// ---------------------------------------------------------------------------
void test_run4_d3d12_coverage_auditor() {
    T_CHECK(!d3d12::d3d12_get_audit_verbose());
    d3d12::d3d12_set_audit_verbose(true);
    T_CHECK(d3d12::d3d12_get_audit_verbose());
    d3d12::d3d12_set_audit_verbose(false);
    T_CHECK(!d3d12::d3d12_get_audit_verbose());

    uint64_t impl_c = 0, stub_c = 0;
    uint32_t notimpl_c = 0;
    d3d12::audit_get_com_counts(impl_c, stub_c, notimpl_c);
    T_GT(impl_c, 50ull);
    T_EQ(notimpl_c, 0u);
    T_GT(d3d12::audit_get_shader_draws(d3d12::ShaderId::PsSolid), 0ull);
    T_GT(d3d12::audit_get_shader_draws(d3d12::ShaderId::PsHud), 0ull);

    const uint32_t unk_before = d3d12::audit_get_unknown_shaders();
    d3d12::audit_shader_created(d3d12::ShaderId::Unknown, 0x123456789abcdef0ull);
    T_EQ(d3d12::audit_get_unknown_shaders(), unk_before + 1u);

    d3d12::SuitAuditSnap s{};
    d3d12::HudAuditSnap h{};
    d3d12::suit_get_audit_snap(s);
    d3d12::hud_get_audit_snap(h);

    char l_ztol[256]{}, l_cov[256]{}, l_fx[256]{}, l_sh[256]{};
    d3d12::audit_format_depth_line(s, nullptr, 0u, 0u, l_ztol, sizeof(l_ztol));
    d3d12::audit_format_coverage_line(s, h, l_cov, sizeof(l_cov));
    d3d12::audit_format_vfx_hud_line(s, h, l_fx, sizeof(l_fx));
    d3d12::audit_format_shader_line(l_sh, sizeof(l_sh));

    std::printf("    [Auditor lines]\n      %s (%zuB)\n      %s (%zuB)\n      %s (%zuB)\n      %s (%zuB)\n",
                l_ztol, std::strlen(l_ztol), l_cov, std::strlen(l_cov),
                l_fx, std::strlen(l_fx), l_sh, std::strlen(l_sh));
    // Every audit line MUST stay well under logf()'s 256B truncation limit!
    T_GT(std::strlen(l_ztol), 20u);
    T_LT(std::strlen(l_ztol), 230u);
    T_GT(std::strlen(l_cov), 30u);
    T_LT(std::strlen(l_cov), 230u);
    T_GT(std::strlen(l_fx), 20u);
    T_LT(std::strlen(l_fx), 230u);
    T_GT(std::strlen(l_sh), 15u);
    T_LT(std::strlen(l_sh), 230u);
}

} // namespace

int main(int argc, char** argv) {
    web::host = {
        []() { g_breathe_calls++; },
        [](const char*) {},
        []() -> uint32_t { return 1000; },
        nullptr, nullptr, nullptr, nullptr
    };
    if (argc > 1 && argv[1] && argv[1][0]) {
        setenv("TEST_OUT_DIR", argv[1], 1);
    }

    ui::d3d_overlay_use_memory(&std::malloc, &std::free);
    load_all_assets();

    T_RUN(test_native_resolutions_and_sizing);
    T_RUN(test_full_poly_suit_back_front_and_aspect);
    T_RUN(test_non_16x9_letterbox_onto_aspect);
    T_RUN(test_near_plane_clipping);
    T_RUN(test_vfx_forming_damage_thrusters_sparks_cone);
    T_RUN(test_all_8_hud_modes_and_no_bottom_strip);
    T_RUN(test_bc7_roundtrip_psnr_and_perf_benchmark);
    T_RUN(test_scene_depth_occlusion);
    T_RUN(test_realistic_vironman_stress_benchmark);
    T_RUN(test_shader10_pbr_lighting_and_contrast_parity);
    T_RUN(test_run4_thrusters_veil_and_analytic_sparks);
    T_RUN(test_run4_reactor_depth_tol_bloom_and_fxaa);
    T_RUN(test_run4_live_hdr_ibl_reflections);
    T_RUN(test_run4_d3d12_coverage_auditor);

    g_h.release_all();
    d3d12_forget(Gone{0, ~0ull});
    ui::d3d_overlay_reset();
    return vtest::summary("test_d3d12_render");
}
