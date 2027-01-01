// VIModLoader. Copyright (C) 2026 flashierpeak. GPL-3.0: see LICENSE.
// https://github.com/flashierpeak/VIModLoader
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace vp {
namespace ui {

using SceneDepthReadFn = bool (*)(uint64_t addr, uint64_t size);

// Supported PS5 RDNA2 (GFX10 Oberon) 2D swizzle modes without pipe/bank XOR.
constexpr uint32_t kDepthSwLinear = 0u;
constexpr uint32_t kDepthSw256BS  = 1u;  // GTA VI permanent depth_pyramid (R32_FLOAT, no HTILE)
constexpr uint32_t kDepthSw256BD  = 2u;
constexpr uint32_t kDepthSw4KBS   = 5u;
constexpr uint32_t kDepthSw4KBD   = 6u;
constexpr uint32_t kDepthSw64KBS  = 9u;
constexpr uint32_t kDepthSw64KBD  = 10u;

constexpr uint8_t kDepthSourceNone     = 0u;
constexpr uint8_t kDepthSourcePyramid  = 1u;  // GTA VI permanent depth_pyramid (R32F SW_256B_S)
constexpr uint8_t kDepthSourceOverride = 2u;  // Synthetic override (unit tests / offline fixtures)

constexpr uint8_t kDepthFailOk          = 0u;
constexpr uint8_t kDepthFailUnsupported = 1u;  // Non-PS5 or version without mapped depth VAs
constexpr uint8_t kDepthFailNoReader    = 2u;  // No readable() callback installed/supplied
constexpr uint8_t kDepthFailNullPtr     = 3u;  // Target or texture pointer is null/non-canonical
constexpr uint8_t kDepthFailUnreadable  = 4u;  // Memory not CPU-readable (prot=0 / unmapped)
constexpr uint8_t kDepthFailBadMeta     = 5u;  // Unexpected dimensions, dim!=2D, format, or T# mismatch
constexpr uint8_t kDepthFailCompressed  = 6u;  // T# COMPRESSION_EN=1 (DCC/HTILE active)
constexpr uint8_t kDepthFailBadSwizzle  = 7u;  // Unsupported RDNA2 swizzle mode
constexpr uint8_t kDepthFailBadLayout   = 8u;  // Reverse-mip layout / tex_bytes invariant failed
constexpr uint8_t kDepthFailBadValues   = 9u;  // Probe samples non-finite or outside Reverse-Z [0,1]

struct SceneDepthDesc {
    const uint8_t* mip0_ptr;   // Validated CPU-readable base of mip 0
    uint64_t base_va;          // Base allocation VA (tex + 0x18)
    uint64_t mip0_offset;      // Byte offset from base_va to mip 0 (AGC reverse-mip order)
    uint64_t mip0_bytes;       // Byte size of mip 0 (aligned_w * aligned_h * bpp)
    uint32_t width;            // Logical mip 0 width in texels (e.g. 1024)
    uint32_t height;           // Logical mip 0 height in texels (e.g. 512)
    uint32_t aligned_w;        // Tile-aligned mip 0 pitch in texels
    uint32_t aligned_h;        // Tile-aligned mip 0 height in texels
    uint32_t main_w;           // Main scene depth target width (e.g. 2560)
    uint32_t main_h;           // Main scene depth target height (e.g. 1440)
    float active_u_scale;      // Dynamic Resolution Scaling ratio (vp_w / main_w, clamped [0.25, 1.0])
    float active_v_scale;      // Dynamic Resolution Scaling ratio (vp_h / main_h, clamped [0.25, 1.0])
    float near_plane;          // Active camera near clip in metres (default 0.15)
    float far_plane;           // Active camera far clip in metres (default 10000.0)
    float probe_center;        // Center-screen Reverse-Z sample (diagnostics)
    float probe_min;           // Min across 5-point probe
    float probe_max;           // Max across 5-point probe
    uint8_t sw_mode;           // RDNA2 swizzle mode from T# WORD3[24:20]
    uint8_t dxgi_format;       // DXGI_FORMAT from tex + 0x3f (41 = R32_FLOAT)
    uint8_t mip_count;         // Total mip count from tex + 0x42
    uint8_t bpp;               // Bytes per texel (4 for R32_FLOAT / D32_FLOAT)
    uint8_t source;            // kDepthSource*
    uint8_t fail_reason;       // kDepthFail*
    uint8_t valid;             // 1 iff safe to read mip0_ptr for this frame
    uint8_t snapshotted;       // 1 iff mip0_ptr now points to a frozen cached Onion RAM snapshot
};

// Live GTA VI HDR scene color / environment surface (for real round_him IBL & reflections).
constexpr uint8_t kEnvSourceNone     = 0u;
constexpr uint8_t kEnvSourceHalfHdrB = 1u;  // 0x0bd08328: permanent half-res R11G11B10F (Bloom HDR input)
constexpr uint8_t kEnvSourceHalfHdrA = 2u;  // 0x0bd08318: permanent half-res R11G11B10F
constexpr uint8_t kEnvSourceMainHdr  = 3u;  // 0x0c277220: permanent full-res R16G16B16A16F
constexpr uint8_t kEnvSourceOverride = 4u;  // Synthetic override (unit tests)

struct SceneEnvDesc {
    const uint8_t* mip0_ptr;   // Validated CPU-readable base of mip 0
    uint64_t base_va;
    uint64_t mip0_offset;
    uint64_t mip0_bytes;
    uint32_t width;
    uint32_t height;
    uint32_t aligned_w;
    uint32_t aligned_h;
    float active_u_scale;      // DRS U ratio
    float active_v_scale;      // DRS V ratio
    float probe_rgb[3];        // Center-screen decoded linear HDR RGB (diagnostics)
    uint8_t sw_mode;           // RDNA2 swizzle mode
    uint8_t dxgi_format;       // 26=R11G11B10F, 10=R16G16B16A16F, 28/29=RGBA8, 87/91=BGRA8
    uint8_t mip_count;
    uint8_t bpp;               // 4 or 8 bytes per texel
    uint8_t source;            // kEnvSource*
    uint8_t fail_reason;       // kDepthFail*
    uint8_t valid;             // 1 iff safe to read mip0_ptr
    uint8_t _pad;
};

// Optional default reader callback and test override hook.
void scene_depth_install(SceneDepthReadFn readable);
void scene_depth_set_override(const SceneDepthDesc* desc);

// Acquire & validate GTA VI's live PS5 scene depth surface for the current frame.
// Call once per frame on the caller thread before dispatching tile workers.
// Zero heap allocations, zero .text hooks; every pointer dereference is guarded by readable().
// Returns true iff out->valid == 1.
bool scene_depth_acquire(SceneDepthDesc* out, SceneDepthReadFn readable = nullptr);

// Parallel worker-sliced Onion RAM snapshot of mip 0 (eliminates mid-frame GPU overwrite
// flicker and slow WC Garlic reads across tile workers, with 0.00 ms Main Thread cost!).
// Usage:
//   1. Main thread calls scene_depth_acquire(&d) (0.001 ms, metadata + 5-pt probe only).
//   2. Phase A workers call scene_depth_snapshot_slice(d, buf, cap, worker_id, num_workers).
//   3. After Phase A barrier, worker 0 calls scene_depth_commit_snapshot(&d, buf, cap).
size_t scene_depth_snapshot_bytes(const SceneDepthDesc& d);
void scene_depth_snapshot_slice(const SceneDepthDesc& d,
                                uint8_t* dst_buf, size_t dst_cap,
                                uint32_t worker_id, uint32_t num_workers);
bool scene_depth_commit_snapshot(SceneDepthDesc* d,
                                 const uint8_t* snapshot_buf, size_t snapshot_cap);

// Pure object-graph parser & validator (used by scene_depth_acquire and host unit tests).
// Parses a grcRenderTarget / grcTextureView wrapper (+0x08 -> grcTexture*), validates T# card,
// computes AGC reverse-mip mip-0 offset, applies DRS sub-rect scaling, and runs 5-point sanity probe.
bool scene_depth_acquire_from_objects(uint64_t rt_or_srv_va, uint64_t main_dsv_va,
                                      float vp_w, float vp_h, float near_p, float far_p,
                                      SceneDepthReadFn readable, SceneDepthDesc* out);

// Exact PS5 RDNA2 (GFX10 Oberon) 32bpp & 64bpp swizzle & reverse-mip layout math.
bool scene_depth_sw_supported(uint32_t sw_mode);
void scene_depth_tile_dims_32bpp(uint32_t sw_mode, uint32_t* out_tile_w, uint32_t* out_tile_h);
void scene_depth_tile_dims_64bpp(uint32_t sw_mode, uint32_t* out_tile_w, uint32_t* out_tile_h);
uint64_t scene_depth_mip0_layout_32bpp(uint32_t width, uint32_t height, uint32_t mips,
                                       uint32_t sw_mode, uint64_t* out_mip0_offset,
                                       uint64_t* out_mip0_bytes, uint32_t* out_aligned_w,
                                       uint32_t* out_aligned_h);
uint64_t scene_depth_mip0_layout_64bpp(uint32_t width, uint32_t height, uint32_t mips,
                                       uint32_t sw_mode, uint64_t* out_mip0_offset,
                                       uint64_t* out_mip0_bytes, uint32_t* out_aligned_w,
                                       uint32_t* out_aligned_h);
uint32_t scene_depth_swizzle_offset_32bpp(uint32_t x, uint32_t y, uint32_t aligned_w, uint32_t sw_mode);
uint32_t scene_depth_swizzle_offset_64bpp(uint32_t x, uint32_t y, uint32_t aligned_w, uint32_t sw_mode);

// Lazy per-64x64-tile Reverse-Z depth pre-fill (thread-safe across workers, read-only on `d`).
// Writes Reverse-Z depth [0.0 = far, 1.0 = near] into out_depth[ly * 64 + lx] for
// lx in [0, tile_w), ly in [0, tile_h), zeroing any unused right/bottom margin.
// Point-sampled (no bilinear filtering across depth edges) with L1-resident tile-first untiling.
// If !d.valid, clears out_depth to 0.0f.
void scene_depth_fill_tile(const SceneDepthDesc& d,
                           uint32_t screen_w, uint32_t screen_h,
                           uint32_t tile_x0, uint32_t tile_y0,
                           uint32_t tile_w, uint32_t tile_h,
                           float out_depth[64 * 64],
                           float z_bias = 0.0f);

// Push a Reverse-Z scene depth sample farther away by `bias_metres` linear metres, matching
// VIronMan shader_09 L601-605 (`suit_m < scene_m + tol_m` <=> `suit_rz > biased_scene_rz`).
// Uses SuitCB::lens[0..1] (lens_x = near*far/(far-near), lens_y = 1/far).
float scene_depth_apply_metre_bias(float rev_z, float bias_metres,
                                   float lens_x, float lens_y);

// Lazy per-64x64-tile Reverse-Z depth pre-fill with linear-metre depth tolerance `bias_metres`
// (exact parity with VIronMan shader_09: 0.008m full suit, 0.040m standalone chest reactor,
// 0.050m open helmet, 0.250m forming wave). Applies the bias ONCE on the L1-resident scratch
// grid (~34x30 texels) via baseline SSE2 before expanding to 64x64 (<0.003 ms for 60 tiles).
// If lens_x <= 0.0f, derives (lens_x, lens_y) from d.near_plane and d.far_plane.
void scene_depth_fill_tile_metres_bias(const SceneDepthDesc& d,
                                       uint32_t screen_w, uint32_t screen_h,
                                       uint32_t tile_x0, uint32_t tile_y0,
                                       uint32_t tile_w, uint32_t tile_h,
                                       float out_depth[64 * 64],
                                       float bias_metres,
                                       float lens_x = 0.0f, float lens_y = 0.0f);

// Single-point Reverse-Z query at normalized screen UV in [0, 1] x [0, 1] (for CsHudDepth / diag).
// Returns 0.0f when !d.valid or texel is non-finite / out of range.
float scene_depth_sample_uv(const SceneDepthDesc& d, float u, float v);

// Exact VIronMan shader_24 (L509-575) 2x2 bilinear soft depth visibility factor in [0, 1]
// for 3D raymarched plasma/laser beams (P.w > 4.5: depth_m = depth_cam, behind_keep = 0.0f)
// and 3D world HUD scanner markers (Q.x > 0: depth_m = 1/Q.x, behind_keep = Q.y).
// Averages per-tap visibility across 2x2 depth_pyramid neighbors (DRS-aware, no depth edge
// smearing). Returns 1.0f when !d.valid or depth_m <= 0.0f.
float scene_depth_hud_visibility(const SceneDepthDesc& d,
                                 float u, float v,
                                 float depth_m,
                                 float self_m,
                                 float behind_keep);

// Convert Reverse-Z depth [0..1] to linear camera-space metres (exact match to VIronMan shader_26).
float scene_depth_to_metres(float rev_z, float near_plane, float far_plane);

// Concise freestanding single-line diagnostic status (legacy short form).
void scene_depth_format_diag(const SceneDepthDesc& d, char* buf, size_t cap);

// Dedicated non-truncated audit line for `[pe] d3d12-z:` (<200 chars): active depth layout,
// snap status, live probe values (center/min/max/top/bot/right95), plus live cross-check of
// full-res depth_copy_rt (0x0c39fc68) and half_depth_rt (0x0c2772b8).
void scene_depth_format_audit(const SceneDepthDesc& d, char* buf, size_t cap,
                              SceneDepthReadFn readable = nullptr);

// -----------------------------------------------------------------------------
// Live GTA VI HDR Scene Color / Environment Acquisition (for real round_him IBL)
// -----------------------------------------------------------------------------

void scene_env_set_override(const SceneEnvDesc* desc);

// Acquire & validate GTA VI's permanent live HDR scene color surface (half-res R11G11B10F
// Bloom input 0x0bd08328 -> 0x0bd08318 -> main HDR R16G16B16A16F 0x0c277220).
bool scene_env_acquire(SceneEnvDesc* out, SceneDepthReadFn readable = nullptr);
bool scene_env_acquire_from_objects(uint64_t rt_or_srv_va, uint64_t main_dsv_va,
                                    float vp_w, float vp_h, uint8_t source_tag,
                                    SceneDepthReadFn readable, SceneEnvDesc* out);

// Exact freestanding HDR pixel decoders (R11G11B10_FLOAT & R16G16B16A16_FLOAT).
void scene_env_decode_r11g11b10f(uint32_t packed, float out_rgb[3]);
void scene_env_decode_rgba16f(uint64_t packed, float out_rgb[3]);

// Subsample a gw x gh linear HDR radiance grid (out_rgb optional, size gw*gh*3) plus
// sky/horizon/ground average linear RGB & mean luminance (<0.02 ms for 16x9 or 32x18!).
bool scene_env_sample_grid(const SceneEnvDesc& env,
                           uint32_t gw, uint32_t gh,
                           float* out_rgb,
                           float out_sky_rgb[3],
                           float out_hor_rgb[3],
                           float out_gnd_rgb[3],
                           float* out_mean_luma);

// Dedicated non-truncated audit line for `[pe] d3d12-env:` (<200 chars): active HDR surface
// metrics + sky/hor/gnd linear RGB + probe of sky_cube (0x0c1a2870) & env_cube (0x0c258a08).
void scene_env_format_audit(const SceneEnvDesc& env, char* buf, size_t cap,
                            SceneDepthReadFn readable = nullptr);

} // namespace ui
} // namespace vp
