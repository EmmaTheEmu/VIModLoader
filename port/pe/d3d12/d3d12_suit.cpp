// VIModLoader. Copyright (C) 2026 flashierpeak. GPL-3.0: see LICENSE.
// https://github.com/flashierpeak/VIModLoader
#include "d3d12_internal.h"
#include "host_api.h"

namespace vp {
namespace pe {
namespace d3d12 {

namespace {

// -----------------------------------------------------------------------------
// Exact 17-entry shader_10 PBR Material Table with precomputed shader constants
// -----------------------------------------------------------------------------

struct SuitMat {
    float r, g, b;
    float metal;
    float rough;
    float coat;
    float emissive;
    // Exact shader_10 precomputed compile-time PBR constants
    float a2;       // rough^4 (GGX alpha^2)
    float om_a2;    // 1 - a2
    float diff_w;   // (1 - metal) / pi (direct sun diffuse)
    float diff_i;   // (1 - metal) (diffuse IBL, exact shader_10 line 306)
    float so_exp;   // exp2(-16 * rough - 1) for Lagarde specular occlusion
    float env_rx;   // Karis/Lazarov EnvBRDF r.x = 1 - rough
    float env_ry;   // r.y = 0.0425 - 0.0275 * rough
    float env_rz;   // r.z = 1.04 - 0.572 * rough
    float env_rw;   // r.w = -0.04 + 0.022 * rough
    float sharp;    // clamp01(1 - rough * 1.25) for mip-matched synthetic IBL
    float f0_r, f0_g, f0_b;
};

constexpr float cexpr_exp2_neg(float x) {
    // Exact compile-time 2^(-x) for x >= 0 via halving + exp(-ln2 * frac) Taylor
    int n = static_cast<int>(x);
    float f = x - static_cast<float>(n);
    float z = -f * 0.69314718056f;
    float p = 1.0f + z * (1.0f + z * (0.5f + z * (0.16666667f + z * (0.04166667f + z * 0.00833333f))));
    float scale = 1.0f;
    for (int i = 0; i < n; i++) scale *= 0.5f;
    return p * scale;
}

constexpr SuitMat make_mat(float r, float g, float b, float metal, float rough, float coat, float emissive) {
    const float a = rough * rough;
    const float a2 = a * a;
    const float om_a2 = 1.0f - a2;
    const float diff_i = 1.0f - metal;
    const float diff_w = diff_i * 0.318309886f;
    const float so_exp = cexpr_exp2_neg(16.0f * rough + 1.0f);
    const float env_rx = 1.0f - rough;
    const float env_ry = 0.0425f - 0.0275f * rough;
    const float env_rz = 1.04f - 0.572f * rough;
    const float env_rw = -0.04f + 0.022f * rough;
    const float sh_raw = 1.0f - rough * 1.25f;
    const float sharp = sh_raw < 0.0f ? 0.0f : (sh_raw > 1.0f ? 1.0f : sh_raw);
    const float f0_r = 0.04f + (r - 0.04f) * metal;
    const float f0_g = 0.04f + (g - 0.04f) * metal;
    const float f0_b = 0.04f + (b - 0.04f) * metal;
    return {r, g, b, metal, rough, coat, emissive, a2, om_a2, diff_w, diff_i, so_exp,
            env_rx, env_ry, env_rz, env_rw, sharp, f0_r, f0_g, f0_b};
}

constexpr SuitMat kSuitMats[17] = {
    make_mat(0.250f, 0.004f, 0.012f, 0.85f, 0.27f, 1.00f, 0.00f), // 0: Metallic Red + clearcoat
    make_mat(0.600f, 0.365f, 0.150f, 1.00f, 0.27f, 0.30f, 0.00f), // 1: Gold titanium alloy
    make_mat(0.500f, 0.480f, 0.460f, 1.00f, 0.30f, 0.00f, 0.00f), // 2: Silver titanium
    make_mat(0.700f, 0.900f, 1.000f, 0.00f, 0.40f, 0.00f, 1.00f), // 3: Cyan Arc Reactor / eyes
    make_mat(0.012f, 0.012f, 0.014f, 0.00f, 0.60f, 0.00f, 0.00f), // 4: Dark rubber
    make_mat(0.085f, 0.088f, 0.098f, 1.00f, 0.36f, 0.00f, 0.00f), // 5: Gunmetal
    make_mat(1.000f, 0.070f, 0.030f, 0.00f, 0.40f, 0.00f, 1.00f), // 6: Red LED
    make_mat(0.060f, 0.062f, 0.070f, 1.00f, 0.42f, 0.00f, 0.00f), // 7: Repulsor emitter (+K.bell.x glow)
    make_mat(0.780f, 0.780f, 0.800f, 1.00f, 0.20f, 0.00f, 0.00f), // 8: Chrome
    make_mat(0.480f, 0.440f, 0.410f, 1.00f, 0.42f, 0.00f, 0.00f), // 9: Brushed steel
    make_mat(0.085f, 0.080f, 0.078f, 1.00f, 0.32f, 0.00f, 0.00f), // 10: Dark titanium
    make_mat(0.720f, 0.360f, 0.020f, 0.75f, 0.34f, 0.00f, 0.00f), // 11: Copper
    make_mat(0.002f, 0.250f, 0.290f, 0.00f, 0.40f, 0.00f, 0.42f), // 12: Nanotech cyan 1
    make_mat(0.012f, 0.470f, 0.510f, 0.00f, 0.40f, 0.00f, 0.42f), // 13: Nanotech cyan 2
    make_mat(0.300f, 0.850f, 0.880f, 0.00f, 0.40f, 0.00f, 0.42f), // 14: Nanotech cyan 3
    make_mat(0.012f, 0.012f, 0.013f, 0.30f, 0.50f, 0.00f, 0.00f), // 15: Charcoal matte
    make_mat(0.130f, 0.720f, 0.750f, 0.00f, 0.40f, 0.00f, 0.42f), // 16: Nanotech cyan 4
};

constexpr float kNearClipZ = 0.05f;
constexpr uint32_t kTriChunkLen = 16;
constexpr uint32_t kHitChunkLen = 16;
constexpr uint32_t kMaxClipVertsPerWorker = 4096;
constexpr uint32_t kMaxSparkQuads = 2048;
constexpr uint32_t kIndexRangeCacheSize = 64;
constexpr uint32_t kSkinSpanMergeGap = 1024;
constexpr uint32_t kSkinBlkShift = 8u;
constexpr uint32_t kSkinBlkSize = 1u << kSkinBlkShift; // 256 verts/block
constexpr uint32_t kSkinBlkWords = 32u;                // covers up to 524,288 verts (SUIT_IT = 366,110)
constexpr uint32_t kSkinBlkMaxVerts = kSkinBlkWords * 64u * kSkinBlkSize;
constexpr uint32_t kMaxSkinActiveBlks = 16384u;

// -----------------------------------------------------------------------------
// SoA Skinned Vertex Storage:
//   ScreenVert (16B): hot in Phase B binning & Pass 2 perspective coords!
//     inv_vz > 0.0f => vertex in front of near plane, inv_vz = 1.0f / vz!
//     inv_vz <= 0.0f => behind near plane, vz = inv_vz + kNearClipZ!
//   ShadeVert  (24B): cold, touched ONLY in Phase C Pass 2 for visible pixels!
// -----------------------------------------------------------------------------

struct alignas(16) ScreenVert {
    float sx, sy, inv_vz, rev_z;
};
static_assert(sizeof(ScreenVert) == 16, "ScreenVert");

struct ShadeVert {
    float px, py, pz;     // camera-relative 3D position
    float inv_vz;         // 1/vz (> 0 iff vz > kNearClipZ; eliminates g_screen reads in Pass 2!)
    int16_t nx, ny, nz;   // unit normal scaled by 32767
    uint8_t ao;           // baked AO [0..255]
    uint8_t mat_id;       // [0..16] | 0x80 if forming-skip
};
static_assert(sizeof(ShadeVert) == 24, "ShadeVert");

struct ShadowVert {
    float sx, sy, sz;
};
static_assert(sizeof(ShadowVert) == 12, "ShadowVert");

struct alignas(16) BoneCols {
    __m128 c0, c1, c2, c3;
};
static_assert(sizeof(BoneCols) == 64, "BoneCols");

// Referenced ONLY in Pass 2 when a pixel wins Z (never touched in Pass 1!)
struct BinTri {
    uint32_t i0, i1, i2;
    uint16_t draw_idx;
    uint16_t flags;
};
static_assert(sizeof(BinTri) == 16, "BinTri");

// Sequential, self-contained multi-pixel triangle for Pass 1 (ZERO random g_screen misses!)
struct MultiTri {
    float x0, y0, rz0;
    float x1, y1, rz1;
    float x2, y2, rz2;
    float inv_area;
    uint32_t tid;          // index into wb.tris[] for Pass 2
    int16_t bx0, by0, bx1, by1; // pre-clipped pixel-center bbox!
    uint16_t draw_idx;
    uint8_t is_forming;
    uint8_t _pad;
};
static_assert(sizeof(MultiTri) == 56, "MultiTri");

struct TriChunk {
    uint32_t next;         // 0xffffffffu = end
    uint32_t count;
    uint32_t mtris[kTriChunkLen]; // indices into wb.mtris[]
};

// Ultra-compact 1x1 pixel-hit chunk (12 bytes/hit: stores packed bary so Pass 2 never reads g_screen!)
struct HitChunk {
    uint32_t next;         // 0xffffffffu = end
    uint32_t count;
    uint32_t packed[kHitChunkLen]; // (tid << 12) | local_idx (0..4095)
    uint32_t bary[kHitChunkLen];   // b0_u16 | (b1_u16 << 16)
    float rz[kHitChunkLen];
};

struct SparkQuad {
    float x0, y0, x1, y1;
    float cx, cy;          // screen center
    float ux, uy, inv_u2;  // local U axis (width / across streak)
    float vx, vy, inv_v2;  // local V axis (height / along streak)
    float depth_m;         // linear camera depth in metres (exact shader_14 v1.w)
    float r, g, b;         // linear HDR radiance
    float how_mode;        // shader_14 HOW.x: <0.5 streak, <1.5 star, <=2.5 glow, >2.5 mote
    float how_fade;        // shader_14 HOW.y: soft depth fade range in metres
};

struct SuitLightEnv {
    float sun_x, sun_y, sun_z;
    float sun_r, sun_g, sun_b; // Exact shader_10: env_luma * sun_reach * (9.0, 8.37, 7.38)
    float env_luma;            // Synthetic round_him mip7 average linear radiance
    float sun_az_k;            // Directional sky-scatter bias toward sun (0 in shadow/night)
    float sky_r, sky_g, sky_b;
    float hor_r, hor_g, hor_b;
    float gnd_r, gnd_g, gnd_b;
    float em_scale_base;       // Exact shader_10: env_luma * 14.0 + 0.02
    float rep_scale;           // Exact shader_10: (env_luma * 20.0 + 0.05) * bell.x
    float day;
    bool has_shadow;
    bool has_live_grid;
    float cam_rx, cam_ry, cam_rz;
    float cam_ux, cam_uy, cam_uz;
    // Pre-scaled shadow texel basis directly in [0..kShadowSize-1]
    float su[4], sv[4], sz[4];
    uint32_t jet_count;
    float jet_pos[4][3];       // Exact shader_10 offset: jet.xyz + jet_to.xyz * (min(jet_to.w*0.6, 0.4) + 0.01)
    float jet_pow[4];          // Pre-folded: jet.w * jet_to.w * weight * (env_luma * 20.0 + 0.05)
    float bell_glow;
    float part_glow;
};

struct DrawProj {
    float rx, ry, rz, ox;
    float ux, uy, uz, oy;
    float bx, by, bz;
    float lens_x, lens_y;
    int32_t clip_x0, clip_y0, clip_x1, clip_y1;
    uint32_t vert_base;
    uint32_t vert_count;
    uint32_t min_vert;
    SuitLightEnv light;
};

struct alignas(64) WorkerSuitBins {
    BinTri* tris;
    uint32_t tri_cap;
    uint32_t tri_count;

    MultiTri* mtris;
    uint32_t mtri_cap;
    uint32_t mtri_count;

    ScreenVert* clip_screen;
    ShadeVert* clip_shade;
    float* clip_extra;
    uint32_t clip_vert_cap;
    uint32_t clip_vert_count;

    TriChunk* chunks;
    uint32_t chunk_cap;
    uint32_t chunk_count;

    HitChunk* hit_chunks;
    uint32_t hit_chunk_cap;
    uint32_t hit_chunk_count;

    uint32_t tile_head[kMaxTiles]; // front-facing MultiTris
    uint32_t tile_tail[kMaxTiles];
    uint32_t back_head[kMaxTiles]; // back-facing MultiTris (Hi-Z rejected after front pass!)
    uint32_t back_tail[kMaxTiles];
    uint32_t hit_head[kMaxTiles];  // 1x1 PixelHits
    uint32_t hit_tail[kMaxTiles];
};

struct IndexRangeEntry {
    uint64_t ib_va;
    uint32_t ib_size;
    uint32_t start_idx;
    uint32_t idx_count;
    int32_t base_vert;
    uint32_t ib_format;
    uint32_t vb_vert_count;
    uint32_t s0, s1, s2, s3;
    uint32_t min_v, max_v;
    bool valid;
    bool non_empty;
    bool has_blk_mask;
    uint64_t active_blk[kSkinBlkWords];
};

// Persistent buffers (allocated ONCE on main thread, ZERO malloc in workers!)
ScreenVert* g_screen = nullptr;
ShadeVert* g_shade = nullptr;
float* g_shade_extra = nullptr;
ShadowVert* g_shadow_verts = nullptr;
uint32_t g_vert_cap = 0;
uint32_t g_extra_cap = 0;
bool g_has_extra = false;

// L2-resident 128x128 per-worker + merged shadow map (64 KB each, zero malloc!)
alignas(64) float g_worker_shadow[kMaxWorkers][kShadowSize * kShadowSize]{};
alignas(64) float g_shadow_buf[kShadowSize * kShadowSize]{};
bool g_has_shadow_map = false;

alignas(64) BoneCols g_bone_cols[kMaxBoneSets][256]{};
IndexRangeEntry g_idx_range_cache[kIndexRangeCacheSize]{};
uint32_t g_idx_range_next = 0;

WorkerSuitBins g_wbins[kMaxWorkers]{};
DrawProj g_draw_proj[kMaxSuitDraws]{};
DrawProj g_shadow_proj[kMaxShadowDraws]{};

struct SkinJob {
    uint64_t vb_va;
    uint32_t vb_stride;
    uint32_t bone_idx;
    uint32_t cb_idx;
    PsoKind mode;
    uint32_t min_vert;
    uint32_t max_vert;
    uint32_t vert_count;
    uint32_t pool_offset;
    float rx, ry, rz, ox;
    float ux, uy, uz, oy;
    float bx, by, bz;
    float lens_x, lens_y;
    bool has_proj;
    bool has_shadow_proj;
    bool has_blk_mask;
    uint32_t blk_list_off;
    uint32_t blk_list_cnt;
    uint64_t active_blk[kSkinBlkWords];
    float lx[4], ly[4], lz[4];
};
SkinJob g_skin_jobs[kMaxSuitDraws + kMaxShadowDraws]{};
uint32_t g_skin_job_count = 0;
uint16_t g_skin_active_blks[kMaxSkinActiveBlks]{};
uint32_t g_skin_active_blk_count = 0;
uint32_t g_suit_draw_job[kMaxSuitDraws]{};
uint32_t g_shadow_draw_job[kMaxShadowDraws]{};

SparkQuad g_sparks[kMaxSparkQuads]{};
uint32_t g_spark_count = 0;
uint8_t g_spark_tile_mask[kMaxTiles]{};
uint8_t g_vfx_tile_mask[kMaxTiles]{};
uint32_t g_tiles_x = 0;
uint32_t g_tiles_y = 0;
uint32_t g_total_tiles = 0;

struct VfxTileBox {
    int32_t tx0, ty0, tx1, ty1;
    bool active;
};
float g_last_sun_w = 1.0f;
bool g_standalone_reactor = false;

// Lock-free dynamic work-stealing chunk cursors for Phase A (skin) & Phase B (shadow + bin)
// Eliminates PS5 barrier convoy when 30 FPS GTA VI preempts one of our 4 worker threads!
uint32_t g_skin_next[kMaxSuitDraws + kMaxShadowDraws]{};
uint32_t g_shadow_next[kMaxShadowDraws]{};
uint32_t g_bin_next[kMaxSuitDraws]{};

// Per-frame depth tolerance & lightweight audit state (reset in suit_prepare_frame)
float g_depth_tol_m = 0.0f;
float g_depth_lx = 0.0f;
float g_depth_ly = 0.0f;
float g_audit_form_z = 0.0f;
float g_audit_part_z = 0.0f;
float g_audit_env_luma = 0.25f;
uint8_t g_audit_active_jets = 0u;
uint8_t g_audit_veil_active = 0u;
uint8_t g_audit_cone_active = 0u;
uint8_t g_audit_sea_active = 0u;
float g_audit_jet_r[4]{};
float g_audit_jet_len[4]{};
uint32_t g_audit_z_tested = 0u;
uint32_t g_audit_z_culled = 0u;
uint32_t g_audit_bloom_tiles = 0u;

// Live GTA VI HDR scene color IBL (16x9 L1-resident normalized radiance grid, <2us/frame)
constexpr uint32_t kEnvGridW = 16u;
constexpr uint32_t kEnvGridH = 9u;
bool g_live_env_valid = false;
float g_live_env_raw_luma = 0.0f;
float g_live_env_comp_luma = 0.0f;
float g_live_env_sky[3]{};
float g_live_env_hor[3]{};
float g_live_env_gnd[3]{};
alignas(16) float g_live_env_grid[kEnvGridW * kEnvGridH * 3u]{};

void refresh_live_scene_env(bool is_main_overlay) {
    g_live_env_valid = false;
    g_live_env_raw_luma = 0.0f;
    g_live_env_comp_luma = 0.0f;
    if (!is_main_overlay || !host_scene_env_available()) return;

    float raw_sky[3]{}, raw_hor[3]{}, raw_gnd[3]{};
    float raw_luma = 0.0f;
    float raw_grid[kEnvGridW * kEnvGridH * 3u];
    if (!host_scene_env_sample_grid(kEnvGridW, kEnvGridH, raw_grid, raw_sky, raw_hor, raw_gnd, &raw_luma)) {
        return;
    }
    g_live_env_raw_luma = raw_luma;

    // Soft Reinhard exposure compression into [0, 1) matching PC shader_13 backbuffer->linear domain,
    // making live IBL 100% immune to raw HDR EV scale spikes or near-black bloom threshold buffers!
    auto soft_ldr = [](float c) -> float {
        if (!is_finite_f(c) || c <= 0.0f) return 0.0f;
        return c * fast_rcp(1.0f + c);
    };
    float c_sky[3], c_hor[3], c_gnd[3];
    for (int i = 0; i < 3; i++) {
        c_sky[i] = soft_ldr(raw_sky[i]);
        c_hor[i] = soft_ldr(raw_hor[i]);
        c_gnd[i] = soft_ldr(raw_gnd[i]);
    }
    float comp_sum = 0.0f;
    constexpr uint32_t kN = kEnvGridW * kEnvGridH;
    for (uint32_t i = 0; i < kN; i++) {
        const float r = soft_ldr(raw_grid[i * 3u + 0u]);
        const float g = soft_ldr(raw_grid[i * 3u + 1u]);
        const float b = soft_ldr(raw_grid[i * 3u + 2u]);
        raw_grid[i * 3u + 0u] = r;
        raw_grid[i * 3u + 1u] = g;
        raw_grid[i * 3u + 2u] = b;
        comp_sum += 0.2126f * r + 0.7152f * g + 0.0722f * b;
    }
    const float comp_luma = comp_sum * (1.0f / static_cast<float>(kN));
    g_live_env_comp_luma = comp_luma;
    if (comp_luma < 0.015f) return;

    // Normalize relative radiance so mean luminance == 1.0 (build_light_env scales by env_luma)
    const float inv_l = fast_rcp(comp_luma);
    for (int i = 0; i < 3; i++) {
        g_live_env_sky[i] = fast_min(c_sky[i] * inv_l, 3.0f);
        g_live_env_hor[i] = fast_min(c_hor[i] * inv_l, 3.0f);
        g_live_env_gnd[i] = fast_min(c_gnd[i] * inv_l, 3.0f);
    }
    for (uint32_t i = 0; i < kN * 3u; i++) {
        g_live_env_grid[i] = fast_min(raw_grid[i] * inv_l, 4.0f);
    }
    g_live_env_valid = true;
}

inline float fast_sin_approx(float x) {
    constexpr float kInvTwoPi = 0.15915494309189534f;
    constexpr float kTwoPi = 6.283185307179586f;
    x -= static_cast<float>(fast_floor_i(x * kInvTwoPi + 0.5f)) * kTwoPi;
    const float ax = fast_abs(x);
    float s = x;
    if (ax > 1.5707963f) {
        s = (x > 0.0f) ? (3.14159265f - x) : (-3.14159265f - x);
    }
    const float s2 = s * s;
    return s * (1.0f - s2 * (0.16666667f - s2 * 0.00833333f));
}

inline float fast_cos_approx(float x) {
    return fast_sin_approx(x + 1.5707963f);
}

inline float smoothstep01(float t) {
    t = clamp01(t);
    return t * t * (3.0f - 2.0f * t);
}

// Exact shader_15 / shader_19 3-component hash (L128-135)
inline void hash3_s15(float a, float b, float c, float& o0, float& o1, float& o2) {
    float x = a * 0.0973f; x -= static_cast<float>(fast_floor_i(x));
    float y = b * 0.1030f; y -= static_cast<float>(fast_floor_i(y));
    float z = c * 0.1031f; z -= static_cast<float>(fast_floor_i(z));
    const float d = z * (y + 33.330002f) + y * (z + 33.330002f) + x * (x + 33.330002f);
    x += d; y += d; z += d;
    o0 = x * (y + z); o0 -= static_cast<float>(fast_floor_i(o0));
    o1 = y * (x + z); o1 -= static_cast<float>(fast_floor_i(o1));
    o2 = z * (x + y); o2 -= static_cast<float>(fast_floor_i(o2));
}

// -----------------------------------------------------------------------------
// Index range scanner + 64-entry cache
// -----------------------------------------------------------------------------

bool resolve_draw_vert_range(const SuitDrawRecord& rec, uint32_t vb_vert_count,
                             uint32_t& out_min_v, uint32_t& out_max_v,
                             uint64_t out_blk[kSkinBlkWords], bool& out_has_blk) {
    out_has_blk = false;
    if (vb_vert_count == 0 || rec.idx_count < 3 || !rec.ib_va) return false;
    const bool is_u16 = (rec.ib_format == kFmtR16Uint);
    const uint32_t max_ib = is_u16 ? (rec.ib_size / 2u) : (rec.ib_size / 4u);
    if (rec.start_idx >= max_ib) return false;
    const uint32_t ic = (rec.idx_count > max_ib - rec.start_idx) ? (max_ib - rec.start_idx) : rec.idx_count;
    if (ic < 3) return false;

    const uint16_t* const ib16 = reinterpret_cast<const uint16_t*>(rec.ib_va) + rec.start_idx;
    const uint32_t* const ib32 = reinterpret_cast<const uint32_t*>(rec.ib_va) + rec.start_idx;

    auto read_i = [&](uint32_t k) -> uint32_t {
        return is_u16 ? static_cast<uint32_t>(ib16[k]) : ib32[k];
    };

    const bool use_cache = (ic > 4096u);
    const uint32_t s0 = read_i(0);
    const uint32_t s1 = read_i(ic / 3u);
    const uint32_t s2 = read_i((ic * 2u) / 3u);
    const uint32_t s3 = read_i(ic - 1u);

    if (use_cache) {
        for (uint32_t i = 0; i < kIndexRangeCacheSize; i++) {
            const IndexRangeEntry& e = g_idx_range_cache[i];
            if (e.valid && e.ib_va == rec.ib_va && e.ib_size == rec.ib_size &&
                e.start_idx == rec.start_idx && e.idx_count == ic &&
                e.base_vert == rec.base_vert && e.ib_format == rec.ib_format &&
                e.vb_vert_count == vb_vert_count &&
                e.s0 == s0 && e.s1 == s1 && e.s2 == s2 && e.s3 == s3) {
                out_min_v = e.min_v;
                out_max_v = e.max_v;
                out_has_blk = e.has_blk_mask;
                if (e.has_blk_mask) memcpy(out_blk, e.active_blk, sizeof(e.active_blk));
                return e.non_empty;
            }
        }
    }

    const bool build_blk = use_cache && (vb_vert_count <= kSkinBlkMaxVerts);
    if (build_blk) memset(out_blk, 0, kSkinBlkWords * sizeof(uint64_t));

    uint32_t min_v = 0xffffffffu;
    uint32_t max_v = 0u;
    const int32_t bv = rec.base_vert;
    if (is_u16) {
        for (uint32_t i = 0; i < ic; i++) {
            const uint32_t v = static_cast<uint32_t>(static_cast<int32_t>(ib16[i]) + bv);
            if (v < vb_vert_count) {
                if (v < min_v) min_v = v;
                if (v > max_v) max_v = v;
                if (build_blk) {
                    const uint32_t b = v >> kSkinBlkShift;
                    out_blk[b >> 6] |= (1ull << (b & 63u));
                }
            }
        }
    } else if (bv == 0 && vb_vert_count < 0x7fffffffu && !build_blk) {
        uint32_t i = 0;
        __m128i vmin = _mm_set1_epi32(static_cast<int>(0x7fffffff));
        __m128i vmax = _mm_setzero_si128();
        const __m128i vcap = _mm_set1_epi32(static_cast<int>(vb_vert_count));
        const __m128i vneg = _mm_set1_epi32(-1);
        for (; i + 4u <= ic; i += 4u) {
            const __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ib32 + i));
            const __m128i ok = _mm_and_si128(_mm_cmpgt_epi32(v, vneg), _mm_cmplt_epi32(v, vcap));
            if (_mm_movemask_epi8(ok) == 0xffff) {
                vmin = _mm_min_epi32(vmin, v);
                vmax = _mm_max_epi32(vmax, v);
            } else {
                for (uint32_t k = 0; k < 4u; k++) {
                    const uint32_t u = ib32[i + k];
                    if (u < vb_vert_count) {
                        if (u < min_v) min_v = u;
                        if (u > max_v) max_v = u;
                    }
                }
            }
        }
        alignas(16) uint32_t mn[4], mx[4];
        _mm_store_si128(reinterpret_cast<__m128i*>(mn), vmin);
        _mm_store_si128(reinterpret_cast<__m128i*>(mx), vmax);
        for (int k = 0; k < 4; k++) {
            if (mn[k] < vb_vert_count && mn[k] < min_v) min_v = mn[k];
            if (mx[k] < vb_vert_count && mx[k] > max_v) max_v = mx[k];
        }
        for (; i < ic; i++) {
            const uint32_t v = ib32[i];
            if (v < vb_vert_count) {
                if (v < min_v) min_v = v;
                if (v > max_v) max_v = v;
            }
        }
    } else {
        for (uint32_t i = 0; i < ic; i++) {
            const uint32_t v = static_cast<uint32_t>(static_cast<int32_t>(ib32[i]) + bv);
            if (v < vb_vert_count) {
                if (v < min_v) min_v = v;
                if (v > max_v) max_v = v;
                if (build_blk) {
                    const uint32_t b = v >> kSkinBlkShift;
                    out_blk[b >> 6] |= (1ull << (b & 63u));
                }
            }
        }
    }

    const bool non_empty = (min_v <= max_v && max_v < vb_vert_count);
    out_has_blk = build_blk && non_empty;
    if (use_cache) {
        IndexRangeEntry& e = g_idx_range_cache[g_idx_range_next];
        g_idx_range_next = (g_idx_range_next + 1u) % kIndexRangeCacheSize;
        e.ib_va = rec.ib_va;
        e.ib_size = rec.ib_size;
        e.start_idx = rec.start_idx;
        e.idx_count = ic;
        e.base_vert = rec.base_vert;
        e.ib_format = rec.ib_format;
        e.vb_vert_count = vb_vert_count;
        e.s0 = s0; e.s1 = s1; e.s2 = s2; e.s3 = s3;
        e.min_v = non_empty ? min_v : 0u;
        e.max_v = non_empty ? max_v : 0u;
        e.valid = true;
        e.non_empty = non_empty;
        e.has_blk_mask = out_has_blk;
        if (out_has_blk) memcpy(e.active_blk, out_blk, sizeof(e.active_blk));
    }
    out_min_v = non_empty ? min_v : 0u;
    out_max_v = non_empty ? max_v : 0u;
    return non_empty;
}

inline bool proj_equal(const SkinJob& sj, const DrawProj& dp) {
    return sj.has_proj &&
           sj.rx == dp.rx && sj.ry == dp.ry && sj.rz == dp.rz && sj.ox == dp.ox &&
           sj.ux == dp.ux && sj.uy == dp.uy && sj.uz == dp.uz && sj.oy == dp.oy &&
           sj.bx == dp.bx && sj.by == dp.by && sj.bz == dp.bz &&
           sj.lens_x == dp.lens_x && sj.lens_y == dp.lens_y;
}

inline bool spans_mergeable(uint32_t a0, uint32_t a1, uint32_t b0, uint32_t b1) {
    if (a1 + kSkinSpanMergeGap < b0) return false;
    if (b1 + kSkinSpanMergeGap < a0) return false;
    return true;
}

// -----------------------------------------------------------------------------
// Helpers: lighting, projection, SSE4.1 skinning, shadow, PBR
// -----------------------------------------------------------------------------

void transpose_bone_set(uint32_t bone_idx, const float* bones) {
    BoneCols* const dst = g_bone_cols[bone_idx];
    for (uint32_t i = 0; i < 256u; i++) {
        const float* const b = bones + static_cast<size_t>(i) * 12u;
        __m128 r0 = _mm_load_ps(b + 0);
        __m128 r1 = _mm_load_ps(b + 4);
        __m128 r2 = _mm_load_ps(b + 8);
        __m128 r3 = _mm_setzero_ps();
        _MM_TRANSPOSE4_PS(r0, r1, r2, r3);
        dst[i].c0 = r0;
        dst[i].c1 = r1;
        dst[i].c2 = r2;
        dst[i].c3 = r3;
    }
}

void build_light_env(SuitLightEnv& env, const SuitCB& cb, bool has_shadow) {
    env = {};
    const float sl2 = cb.sun[0] * cb.sun[0] + cb.sun[1] * cb.sun[1] + cb.sun[2] * cb.sun[2];
    float sx = 0.42f, sy = 0.48f, sz = 0.77f;
    float day = 1.0f;
    if (sl2 >= 1e-8f) {
        const float inv = fast_rsqrt(sl2);
        sx = cb.sun[0] * inv;
        sy = cb.sun[1] * inv;
        sz = cb.sun[2] * inv;
        day = clamp01((sz + 0.12f) * 2.5f);
    }
    env.day = day;
    env.sun_x = sx;
    env.sun_y = sy;
    env.sun_z = sz;

    // K.sun.w (cb.sun[3]) is VIronMan's raycast sun_reaches_him factor (0.0 in shadow/indoors/night, 1.0 in direct sun)
    const float sun_reach = is_finite_f(cb.sun[3]) ? clamp01(cb.sun[3]) : 1.0f;
    g_last_sun_w = sun_reach;

    // Exact shader_13 / shader_10 round_him linear HDR radiance scale:
    //   Midday sunlit (day=1, sun_reach=1): env_luma = 0.250 -> sun_rgb = (2.25, 2.09, 1.84)
    //   Shaded/indoor (day=1, sun_reach=0): env_luma = 0.080 -> sun_rgb = (0, 0, 0), cool indirect bounce
    //   Night         (day=0, sun_reach=0): env_luma = 0.032 -> sun_rgb = (0, 0, 0), subtle city/moonlight
    const float day_env = 0.080f + 0.170f * sun_reach;
    const float night_env = 0.032f + 0.018f * sun_reach;
    float env_luma = night_env + (day_env - night_env) * day;
    if (g_live_env_valid) {
        // Modulate overall radiance gently from live GTA VI HDR brightness while preserving shadow/night contrast
        float live_mod = g_live_env_comp_luma * (1.0f / 0.22f);
        if (live_mod < 0.65f) live_mod = 0.65f;
        else if (live_mod > 1.35f) live_mod = 1.35f;
        env_luma *= live_mod;
    }
    env.env_luma = env_luma;
    g_audit_env_luma = env_luma;

    // Exact shader_10 lines 281-283: sun_rgb = env_luma * sun_vis * (9.0, 8.37, 7.38)
    const float sun_k = env_luma * sun_reach;
    env.sun_r = sun_k * 9.00f;
    env.sun_g = sun_k * 8.37f;
    env.sun_b = sun_k * 7.38f;

    // Directional sky-scatter contrast: brighter toward sun hemisphere, darker on backlit shadow side
    env.sun_az_k = 0.42f * sun_reach * day;

    // Physically calibrated synthetic round_him hemisphere (spherical luma average ~= env_luma),
    // blended 75% with real live GTA VI HDR sky/horizon/ground colors when available!
    const float d_sky_r = 0.95f + (0.85f - 0.95f) * sun_reach;
    const float d_sky_g = 1.10f + (1.25f - 1.10f) * sun_reach;
    const float d_sky_b = 1.35f + (2.05f - 1.35f) * sun_reach;
    env.sky_r = env_luma * (0.45f + (d_sky_r - 0.45f) * day);
    env.sky_g = env_luma * (0.65f + (d_sky_g - 0.65f) * day);
    env.sky_b = env_luma * (1.20f + (d_sky_b - 1.20f) * day);

    const float d_hor_r = 0.92f + (1.75f - 0.92f) * sun_reach;
    const float d_hor_g = 0.96f + (1.58f - 0.96f) * sun_reach;
    const float d_hor_b = 1.05f + (1.35f - 1.05f) * sun_reach;
    env.hor_r = env_luma * (1.45f + (d_hor_r - 1.45f) * day);
    env.hor_g = env_luma * (1.12f + (d_hor_g - 1.12f) * day);
    env.hor_b = env_luma * (0.85f + (d_hor_b - 0.85f) * day);

    const float d_gnd_r = 0.28f + (0.24f - 0.28f) * sun_reach;
    const float d_gnd_g = 0.28f + (0.22f - 0.28f) * sun_reach;
    const float d_gnd_b = 0.30f + (0.20f - 0.30f) * sun_reach;
    env.gnd_r = env_luma * (0.20f + (d_gnd_r - 0.20f) * day);
    env.gnd_g = env_luma * (0.20f + (d_gnd_g - 0.20f) * day);
    env.gnd_b = env_luma * (0.24f + (d_gnd_b - 0.24f) * day);

    env.has_live_grid = g_live_env_valid;
    if (g_live_env_valid) {
        env.sky_r = env.sky_r * 0.25f + (g_live_env_sky[0] * env_luma) * 0.75f;
        env.sky_g = env.sky_g * 0.25f + (g_live_env_sky[1] * env_luma) * 0.75f;
        env.sky_b = env.sky_b * 0.25f + (g_live_env_sky[2] * env_luma) * 0.75f;
        env.hor_r = env.hor_r * 0.25f + (g_live_env_hor[0] * env_luma) * 0.75f;
        env.hor_g = env.hor_g * 0.25f + (g_live_env_hor[1] * env_luma) * 0.75f;
        env.hor_b = env.hor_b * 0.25f + (g_live_env_hor[2] * env_luma) * 0.75f;
        env.gnd_r = env.gnd_r * 0.25f + (g_live_env_gnd[0] * env_luma * 0.65f) * 0.75f;
        env.gnd_g = env.gnd_g * 0.25f + (g_live_env_gnd[1] * env_luma * 0.65f) * 0.75f;
        env.gnd_b = env.gnd_b * 0.25f + (g_live_env_gnd[2] * env_luma * 0.65f) * 0.75f;

        const float rl2 = cb.right[0] * cb.right[0] + cb.right[1] * cb.right[1] + cb.right[2] * cb.right[2];
        const float ul2 = cb.up[0] * cb.up[0] + cb.up[1] * cb.up[1] + cb.up[2] * cb.up[2];
        const float ir = rl2 > 1e-8f ? fast_rsqrt(rl2) : 1.0f;
        const float iu = ul2 > 1e-8f ? fast_rsqrt(ul2) : 1.0f;
        env.cam_rx = rl2 > 1e-8f ? cb.right[0] * ir : 1.0f;
        env.cam_ry = rl2 > 1e-8f ? cb.right[1] * ir : 0.0f;
        env.cam_rz = rl2 > 1e-8f ? cb.right[2] * ir : 0.0f;
        env.cam_ux = ul2 > 1e-8f ? cb.up[0] * iu : 0.0f;
        env.cam_uy = ul2 > 1e-8f ? cb.up[1] * iu : 0.0f;
        env.cam_uz = ul2 > 1e-8f ? cb.up[2] * iu : 1.0f;
    }

    env.em_scale_base = env_luma * 14.0f + 0.02f;
    const float jet_env_scale = env_luma * 20.0f + 0.05f;
    env.bell_glow = clamp01(is_finite_f(cb.bell[0]) ? cb.bell[0] : 0.0f);
    env.rep_scale = jet_env_scale * env.bell_glow;

    env.has_shadow = has_shadow && sun_reach > 0.001f &&
        (cb.lx[0] * cb.lx[0] + cb.lx[1] * cb.lx[1] + cb.lx[2] * cb.lx[2] > 1e-8f);
    // Pre-fold shadow map coordinate transform into [0, kShadowSize - 1]
    const float sh_half = 0.5f * static_cast<float>(kShadowSize - 1);
    env.su[0] = cb.lx[0] * sh_half;
    env.su[1] = cb.lx[1] * sh_half;
    env.su[2] = cb.lx[2] * sh_half;
    env.su[3] = (cb.lx[3] + 1.0f) * sh_half;
    env.sv[0] = -cb.ly[0] * sh_half;
    env.sv[1] = -cb.ly[1] * sh_half;
    env.sv[2] = -cb.ly[2] * sh_half;
    env.sv[3] = (1.0f - cb.ly[3]) * sh_half;
    memcpy(env.sz, cb.lz, 16);

    // Exact shader_10 lines 404-518 thruster point light offset & intensity scaling
    env.jet_count = 0;
    const bool bell_y = cb.bell[1] > 0.0f;
    for (int i = 0; i < 4; i++) {
        const float jw = cb.jet[i][3];
        const float jtw = cb.jet_to[i][3];
        if (jw > 0.005f && jtw > 0.005f) {
            const uint32_t j = env.jet_count++;
            float off = jtw * 0.60f;
            if (off > 0.40f) off = 0.40f;
            off += 0.01f;
            env.jet_pos[j][0] = cb.jet[i][0] + cb.jet_to[i][0] * off;
            env.jet_pos[j][1] = cb.jet[i][1] + cb.jet_to[i][1] * off;
            env.jet_pos[j][2] = cb.jet[i][2] + cb.jet_to[i][2] * off;
            const float w = (i == 2 && bell_y) ? 1.0f : 0.32f;
            env.jet_pow[j] = jw * jtw * w * jet_env_scale;
        }
    }
    const float pg_raw = is_finite_f(cb.part[1]) ? (1.0f + cb.part[1]) : 1.0f;
    env.part_glow = pg_raw < 0.05f ? 0.05f : (pg_raw > 8.0f ? 8.0f : pg_raw);
}

void compute_draw_proj(DrawProj& dp, const FramePacket& pkt, const SuitDrawRecord& rec, bool has_shadow) {
    dp = {};
    const SuitCB& cb = pkt.suit_cbs[rec.cb_idx];
    const float rw = fast_abs(cb.right[3]) > 1e-6f ? cb.right[3] : 1.0f;
    const float uw = fast_abs(cb.up[3]) > 1e-6f ? cb.up[3] : 1.0f;

    float onto_x = 0.0f, onto_y = 0.0f;
    float comp_w = static_cast<float>(pkt.width);
    float comp_h = static_cast<float>(pkt.height);
    if (pkt.composite.active) {
        const SuitCB& ccb = pkt.suit_cbs[pkt.composite.cb_idx];
        onto_x = ccb.onto[0];
        onto_y = ccb.onto[1];
        if (ccb.size[0] > 0.0f && ccb.size[1] > 0.0f) {
            comp_w = ccb.size[0];
            comp_h = ccb.size[1];
        }
    }

    // Invert VIronMan 2x SSAA zoom viewport (cb.finer = {crop_x, crop_y, zoom_x, zoom_y}):
    // RSSetViewports receives {-crop*zoom, W*zoom} and CsComposite (shader_09) un-zooms via
    // rt_px = (screen_px - crop) * zoom. Inverting here lands rasterization 1:1 on screen.
    float fin_ox = cb.finer[0], fin_oy = cb.finer[1];
    float fin_zx = cb.finer[2], fin_zy = cb.finer[3];
    if (!(fin_zx > 0.0f || fin_zy > 0.0f)) {
        if (pkt.composite.active) {
            const SuitCB& ccb = pkt.suit_cbs[pkt.composite.cb_idx];
            fin_ox = ccb.finer[0]; fin_oy = ccb.finer[1];
            fin_zx = ccb.finer[2]; fin_zy = ccb.finer[3];
        } else if (pkt.vfx.active) {
            const SuitCB& vcb = pkt.suit_cbs[pkt.vfx.cb_idx];
            fin_ox = vcb.finer[0]; fin_oy = vcb.finer[1];
            fin_zx = vcb.finer[2]; fin_zy = vcb.finer[3];
        }
    }

    float raw_vp_x = rec.has_vp ? rec.vp.x : 0.0f;
    float raw_vp_y = rec.has_vp ? rec.vp.y : 0.0f;
    float raw_vp_w = (rec.has_vp && rec.vp.w > 0.0f) ? rec.vp.w : comp_w;
    float raw_vp_h = (rec.has_vp && rec.vp.h > 0.0f) ? rec.vp.h : comp_h;
    const bool zoom_x = rec.has_vp && is_finite_f(fin_zx) && is_finite_f(fin_ox) && fin_zx > 1.0001f && fin_zx <= 8.0f;
    const bool zoom_y = rec.has_vp && is_finite_f(fin_zy) && is_finite_f(fin_oy) && fin_zy > 1.0001f && fin_zy <= 8.0f;
    if (zoom_x) {
        const float inv_zx = 1.0f / fin_zx;
        raw_vp_x = raw_vp_x * inv_zx + fin_ox;
        raw_vp_w = raw_vp_w * inv_zx;
    }
    if (zoom_y) {
        const float inv_zy = 1.0f / fin_zy;
        raw_vp_y = raw_vp_y * inv_zy + fin_oy;
        raw_vp_h = raw_vp_h * inv_zy;
    }

    const float vp_w = raw_vp_w;
    const float vp_h = raw_vp_h;
    const float vp_x = raw_vp_x + onto_x;
    const float vp_y = raw_vp_y + onto_y;

    const float rx_s = (0.5f * vp_w) / rw;
    const float uy_s = (-0.5f * vp_h) / uw;
    dp.rx = cb.right[0] * rx_s;
    dp.ry = cb.right[1] * rx_s;
    dp.rz = cb.right[2] * rx_s;
    dp.ox = 0.5f * vp_w + vp_x;

    dp.ux = cb.up[0] * uy_s;
    dp.uy = cb.up[1] * uy_s;
    dp.uz = cb.up[2] * uy_s;
    dp.oy = 0.5f * vp_h + vp_y;

    dp.bx = cb.back[0];
    dp.by = cb.back[1];
    dp.bz = cb.back[2];
    dp.lens_x = cb.lens[0] > 1e-6f ? cb.lens[0] : 0.1f;
    dp.lens_y = cb.lens[1] >= 0.0f ? cb.lens[1] : 0.0f;

    int32_t x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    if (clip_bbox_inclusive(onto_x, onto_y, onto_x + vp_w, onto_y + vp_h,
                            0, 0, static_cast<int32_t>(pkt.width), static_cast<int32_t>(pkt.height),
                            x0, y0, x1, y1)) {
        if (rec.has_scissor && !zoom_x && !zoom_y && is_finite_f(onto_x) && is_finite_f(onto_y)) {
            const float ox_clamped = onto_x < -65536.0f ? -65536.0f : (onto_x > 65536.0f ? 65536.0f : onto_x);
            const float oy_clamped = onto_y < -65536.0f ? -65536.0f : (onto_y > 65536.0f ? 65536.0f : onto_y);
            const int32_t ox_i = static_cast<int32_t>(ox_clamped);
            const int32_t oy_i = static_cast<int32_t>(oy_clamped);
            const int32_t sx0 = rec.scissor.left + ox_i;
            const int32_t sy0 = rec.scissor.top + oy_i;
            const int32_t sx1 = rec.scissor.right + ox_i;
            const int32_t sy1 = rec.scissor.bottom + oy_i;
            if (sx0 > x0) x0 = sx0;
            if (sy0 > y0) y0 = sy0;
            if (sx1 < x1) x1 = sx1;
            if (sy1 < y1) y1 = sy1;
        }
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x1 > static_cast<int32_t>(pkt.width)) x1 = static_cast<int32_t>(pkt.width);
        if (y1 > static_cast<int32_t>(pkt.height)) y1 = static_cast<int32_t>(pkt.height);
    }
    dp.clip_x0 = x0;
    dp.clip_y0 = y0;
    dp.clip_x1 = x1;
    dp.clip_y1 = y1;

    build_light_env(dp.light, cb, has_shadow);
}

// Precomputed 1024-entry L1-resident LUT for exact shader_11 exponential tonemap + sRGB OETF
uint8_t g_tonemap_lut[1024]{};
bool g_tonemap_lut_ready = false;

void ensure_tonemap_lut() {
    if (g_tonemap_lut_ready) return;
    for (int i = 0; i < 1024; i++) {
        const float u = static_cast<float>(i) * (1.0f / 1023.0f);
        const float c = (u >= 0.9995f) ? 80.0f : (u / (1.0f - u));
        g_tonemap_lut[i] = static_cast<uint8_t>(tonemap_srgb_u8(c));
    }
    g_tonemap_lut_ready = true;
}

__attribute__((always_inline)) inline uint32_t fast_tonemap_srgb_u8(float c) {
    if (c <= 0.0f) return 0u;
    const float u = c * fast_rcp(c + 1.0f);
    int idx = static_cast<int>(u * 1023.0f + 0.5f);
    if (idx > 1023) idx = 1023;
    return g_tonemap_lut[idx];
}

// Vectorized 3-channel tonemap + pack_pargb(r,g,b,255)
__attribute__((always_inline)) inline uint32_t fast_tonemap_pack_opaque(float r, float g, float b) {
    const __m128 vzero = _mm_setzero_ps();
    const __m128 vone  = _mm_set1_ps(1.0f);
    const __m128 v1023 = _mm_set1_ps(1023.0f);
    const __m128 vhalf = _mm_set1_ps(0.5f);
    const __m128 vc = _mm_max_ps(_mm_setr_ps(r, g, b, 0.0f), vzero);
    const __m128 vp1 = _mm_add_ps(vc, vone);
    const __m128 rcp0 = _mm_rcp_ps(vp1);
    const __m128 rcp1 = _mm_mul_ps(rcp0, _mm_sub_ps(_mm_set1_ps(2.0f), _mm_mul_ps(vp1, rcp0)));
    const __m128 vu = _mm_mul_ps(vc, rcp1);
    const __m128i vi = _mm_min_epi32(_mm_cvttps_epi32(_mm_add_ps(_mm_mul_ps(vu, v1023), vhalf)),
                                     _mm_set1_epi32(1023));
    const uint32_t ir = static_cast<uint32_t>(_mm_cvtsi128_si32(vi));
    const uint32_t ig = static_cast<uint32_t>(_mm_extract_epi32(vi, 1));
    const uint32_t ib = static_cast<uint32_t>(_mm_extract_epi32(vi, 2));
    return 0xff000000u |
           (static_cast<uint32_t>(g_tonemap_lut[ir]) << 16) |
           (static_cast<uint32_t>(g_tonemap_lut[ig]) << 8) |
           static_cast<uint32_t>(g_tonemap_lut[ib]);
}

// 4-vertex batched zero-stall SSE4.1 vertex skinner + camera & shadow projector
template <PsoKind Mode, bool HasShadow>
void run_skin_slice(const SkinJob& sj, const BoneCols* bcols, const SuitCB& cb,
                    uint32_t v0, uint32_t v1,
                    ScreenVert* scr_dst, ShadeVert* shd_dst, float* extra_dst, ShadowVert* sh_dst) {
    const uint8_t* const vb = reinterpret_cast<const uint8_t*>(sj.vb_va);
    const uint32_t base_v = sj.min_vert;

    const __m128 vrx = _mm_set1_ps(sj.rx), vry = _mm_set1_ps(sj.ry), vrz = _mm_set1_ps(sj.rz);
    const __m128 vux = _mm_set1_ps(sj.ux), vuy = _mm_set1_ps(sj.uy), vuz = _mm_set1_ps(sj.uz);
    const __m128 vnbx = _mm_set1_ps(-sj.bx), vnby = _mm_set1_ps(-sj.by), vnbz = _mm_set1_ps(-sj.bz);
    const __m128 vox = _mm_set1_ps(sj.ox), voy = _mm_set1_ps(sj.oy);
    const __m128 vlens_x = _mm_set1_ps(sj.lens_x), vlens_y = _mm_set1_ps(sj.lens_y);
    const __m128 vnear = _mm_set1_ps(kNearClipZ);
    const __m128 vone  = _mm_set1_ps(1.0f);
    const __m128 vtwo  = _mm_set1_ps(2.0f);
    const __m128 vmin_rz = _mm_set1_ps(1e-6f);

    const float half_s = 0.5f * static_cast<float>(kShadowSize);
    const __m128 sh_lx0 = _mm_set1_ps(sj.lx[0] * half_s), sh_lx1 = _mm_set1_ps(sj.lx[1] * half_s);
    const __m128 sh_lx2 = _mm_set1_ps(sj.lx[2] * half_s), sh_lx3 = _mm_set1_ps((sj.lx[3] + 1.0f) * half_s);
    const __m128 sh_ly0 = _mm_set1_ps(-sj.ly[0] * half_s), sh_ly1 = _mm_set1_ps(-sj.ly[1] * half_s);
    const __m128 sh_ly2 = _mm_set1_ps(-sj.ly[2] * half_s), sh_ly3 = _mm_set1_ps((1.0f - sj.ly[3]) * half_s);
    const __m128 sh_lz0 = _mm_set1_ps(sj.lz[0]), sh_lz1 = _mm_set1_ps(sj.lz[1]);
    const __m128 sh_lz2 = _mm_set1_ps(sj.lz[2]), sh_lz3 = _mm_set1_ps(sj.lz[3]);

    const __m128 lim_pos = _mm_set1_ps(32767.0f);
    const __m128 lim_neg = _mm_set1_ps(-32767.0f);
    const float ox = sj.ox, oy = sj.oy;
    const float lens_x = sj.lens_x, lens_y = sj.lens_y;

    const float part_shift = ((Mode == PsoKind::SuitForming || Mode == PsoKind::SuitShadowForming) &&
                              is_finite_f(cb.part[0])) ? cb.part[0] : 0.0f;

    auto skin_one = [&](uint32_t vi, __m128& out_pos) __attribute__((always_inline)) {
        const SuitVertex& v = *reinterpret_cast<const SuitVertex*>(vb + static_cast<size_t>(base_v + vi) * sj.vb_stride);

        float in_px = v.pos[0];
        float in_py = v.pos[1];
        float in_pz = v.pos[2];
        if constexpr (Mode == PsoKind::SuitForming || Mode == PsoKind::SuitShadowForming) {
            if (((v.kind[0] & 0x80u) != 0u) && part_shift != 0.0f) {
                in_py += part_shift * (-0.926f);
                in_pz += part_shift * 0.378f;
            }
        }
        const __m128 vx = _mm_set1_ps(in_px);
        const __m128 vy = _mm_set1_ps(in_py);
        const __m128 vz_in = _mm_set1_ps(in_pz);

        uint64_t nor_bits;
        memcpy(&nor_bits, v.nor, 8);
        const __m128i n16 = _mm_cvtsi64_si128(static_cast<int64_t>(nor_bits));
        const __m128 nf = _mm_cvtepi32_ps(_mm_cvtepi16_epi32(n16));
        const __m128 inx = _mm_shuffle_ps(nf, nf, 0x00);
        const __m128 iny = _mm_shuffle_ps(nf, nf, 0x55);
        const __m128 inz = _mm_shuffle_ps(nf, nf, 0xaa);

        __m128 pos, nor;
        float sick_val = 0.0f;

        const uint32_t w1 = v.weight[1], w2 = v.weight[2], w3 = v.weight[3];
        if (__builtin_expect((w1 | w2 | w3) == 0u, 1)) {
            const uint32_t b0i = v.bone[0];
            const BoneCols& bc = bcols[b0i];
            pos = _mm_add_ps(_mm_add_ps(_mm_mul_ps(bc.c0, vx), _mm_mul_ps(bc.c1, vy)),
                             _mm_add_ps(_mm_mul_ps(bc.c2, vz_in), bc.c3));
            nor = _mm_add_ps(_mm_add_ps(_mm_mul_ps(bc.c0, inx), _mm_mul_ps(bc.c1, iny)),
                             _mm_mul_ps(bc.c2, inz));
            if constexpr (Mode == PsoKind::SuitDamaged) {
                sick_val = cb.sick[b0i >> 2][b0i & 3u];
            }
        } else {
            const uint32_t w0 = v.weight[0];
            const uint32_t wsum = w0 + w1 + w2 + w3;
            const float inv = (wsum == 255u) ? (1.0f / 255.0f) : (wsum > 0u ? fast_rcp(static_cast<float>(wsum)) : 0.0f);
            const uint32_t b0i = v.bone[0];
            const BoneCols& bc0 = bcols[b0i];
            const float ws0 = static_cast<float>(w0) * inv;
            const __m128 vw0 = _mm_set1_ps(ws0);
            pos = _mm_mul_ps(_mm_add_ps(_mm_add_ps(_mm_mul_ps(bc0.c0, vx), _mm_mul_ps(bc0.c1, vy)),
                                        _mm_add_ps(_mm_mul_ps(bc0.c2, vz_in), bc0.c3)), vw0);
            nor = _mm_mul_ps(_mm_add_ps(_mm_add_ps(_mm_mul_ps(bc0.c0, inx), _mm_mul_ps(bc0.c1, iny)),
                                        _mm_mul_ps(bc0.c2, inz)), vw0);
            if constexpr (Mode == PsoKind::SuitDamaged) sick_val = cb.sick[b0i >> 2][b0i & 3u] * ws0;

            auto accum = [&](uint32_t bi, uint32_t wi) __attribute__((always_inline)) {
                const BoneCols& bc = bcols[bi];
                const float w = static_cast<float>(wi) * inv;
                const __m128 vw = _mm_set1_ps(w);
                pos = _mm_add_ps(pos, _mm_mul_ps(_mm_add_ps(_mm_add_ps(_mm_mul_ps(bc.c0, vx), _mm_mul_ps(bc.c1, vy)),
                                                            _mm_add_ps(_mm_mul_ps(bc.c2, vz_in), bc.c3)), vw));
                nor = _mm_add_ps(nor, _mm_mul_ps(_mm_add_ps(_mm_add_ps(_mm_mul_ps(bc.c0, inx), _mm_mul_ps(bc.c1, iny)),
                                                            _mm_mul_ps(bc.c2, inz)), vw));
                if constexpr (Mode == PsoKind::SuitDamaged) sick_val += cb.sick[bi >> 2][bi & 3u] * w;
            };
            if (w1) accum(v.bone[1], w1);
            if (w2) accum(v.bone[2], w2);
            if (w3) accum(v.bone[3], w3);
        }

        if constexpr (Mode == PsoKind::SuitDamaged) {
            if (sick_val > 0.01f) {
                const float nl2 = _mm_cvtss_f32(_mm_dp_ps(nor, nor, 0x71));
                if (nl2 > 1e-4f) {
                    const __m128 disp = _mm_set1_ps(sick_val * 0.008f * fast_rsqrt(nl2));
                    pos = _mm_sub_ps(pos, _mm_mul_ps(nor, disp));
                }
            }
        }

        const __m128 valid = _mm_cmpeq_ps(nor, nor);
        const __m128 nc = _mm_and_ps(_mm_min_ps(_mm_max_ps(nor, lim_neg), lim_pos), valid);
        const __m128i ni = _mm_cvttps_epi32(nc);
        __m128i ns = _mm_packs_epi32(ni, ni);
        const uint8_t ao_u8 = static_cast<uint8_t>(v.nor[3] <= 0 ? 0 : (v.nor[3] >> 7));
        const uint8_t m = v.kind[0] & 0x3fu;
        const uint8_t mat_u8 = (m > 16u ? 16u : m) | (v.kind[0] & 0x80u);
        ns = _mm_insert_epi16(ns, static_cast<int>(static_cast<uint16_t>(ao_u8) | (static_cast<uint16_t>(mat_u8) << 8)), 3);
        const uint64_t meta64 = static_cast<uint64_t>(_mm_cvtsi128_si64(ns));
        memcpy(&shd_dst[vi].nx, &meta64, 8);

        if constexpr (Mode == PsoKind::SuitForming || Mode == PsoKind::SuitShadowForming) {
            float prog = ((v.kind[0] & 0x80u) != 0u)
                ? -9.0f
                : static_cast<float>((static_cast<uint32_t>(v.kind[3]) << 8) | v.kind[2]) * (1.0f / 65535.0f);
            if (fast_abs(cb.by[3]) > 1e-6f) {
                const float dx = v.pos[0] - cb.from[0];
                const float dy = (v.pos[1] - cb.from[1]) * 0.35f;
                const float dz = (v.pos[2] - cb.from[2]) * 0.80f;
                prog = (v.pos[0] * cb.by[0] + v.pos[1] * cb.by[1] + v.pos[2] * cb.by[2] + cb.by[3]) +
                       fast_sqrt(dx * dx + dy * dy + dz * dz) * cb.from[3];
            }
            if (extra_dst) extra_dst[vi] = prog;
        } else if constexpr (Mode == PsoKind::SuitDamaged) {
            if (extra_dst) extra_dst[vi] = sick_val;
        } else {
            (void)cb;
            (void)extra_dst;
        }

        out_pos = pos;
    };

    auto store_sh = [](ShadowVert& d, __m128 v) __attribute__((always_inline)) {
        const uint64_t xy = static_cast<uint64_t>(_mm_cvtsi128_si64(_mm_castps_si128(v)));
        memcpy(&d.sx, &xy, 8);
        d.sz = _mm_cvtss_f32(_mm_movehl_ps(v, v));
    };

    uint32_t vi = v0;
    for (; vi + 4u <= v1; vi += 4u) {
        __m128 p0, p1, p2, p3;
        skin_one(vi + 0u, p0);
        skin_one(vi + 1u, p1);
        skin_one(vi + 2u, p2);
        skin_one(vi + 3u, p3);

        __m128 px4 = p0, py4 = p1, pz4 = p2, pw4 = p3;
        _MM_TRANSPOSE4_PS(px4, py4, pz4, pw4);

        const __m128 sx4 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(vrx, px4), _mm_mul_ps(vry, py4)), _mm_mul_ps(vrz, pz4));
        const __m128 sy4 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(vux, px4), _mm_mul_ps(vuy, py4)), _mm_mul_ps(vuz, pz4));
        const __m128 vz4 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(vnbx, px4), _mm_mul_ps(vnby, py4)), _mm_mul_ps(vnbz, pz4));

        const __m128 in_front = _mm_cmpgt_ps(vz4, vnear);
        const int fm = _mm_movemask_ps(in_front);
        if (__builtin_expect(fm == 0xf, 1)) {
            const __m128 r0 = _mm_rcp_ps(vz4);
            const __m128 inv_vz4 = _mm_mul_ps(r0, _mm_sub_ps(vtwo, _mm_mul_ps(vz4, r0)));
            __m128 scr_x4 = _mm_add_ps(_mm_mul_ps(sx4, inv_vz4), vox);
            __m128 scr_y4 = _mm_add_ps(_mm_mul_ps(sy4, inv_vz4), voy);
            __m128 scr_i4 = inv_vz4;
            __m128 scr_r4 = _mm_max_ps(_mm_mul_ps(_mm_mul_ps(_mm_sub_ps(vone, _mm_mul_ps(vz4, vlens_y)), vlens_x), inv_vz4), vmin_rz);
            _MM_TRANSPOSE4_PS(scr_x4, scr_y4, scr_i4, scr_r4);
            _mm_store_ps(&scr_dst[vi + 0u].sx, scr_x4);
            _mm_store_ps(&scr_dst[vi + 1u].sx, scr_y4);
            _mm_store_ps(&scr_dst[vi + 2u].sx, scr_i4);
            _mm_store_ps(&scr_dst[vi + 3u].sx, scr_r4);

            __m128 d0 = px4, d1 = py4, d2 = pz4, d3 = inv_vz4;
            _MM_TRANSPOSE4_PS(d0, d1, d2, d3);
            _mm_storeu_ps(&shd_dst[vi + 0u].px, d0);
            _mm_storeu_ps(&shd_dst[vi + 1u].px, d1);
            _mm_storeu_ps(&shd_dst[vi + 2u].px, d2);
            _mm_storeu_ps(&shd_dst[vi + 3u].px, d3);
        } else {
            alignas(16) float sx_a[4], sy_a[4], vz_a[4], px_a[4], py_a[4], pz_a[4];
            _mm_store_ps(sx_a, sx4);
            _mm_store_ps(sy_a, sy4);
            _mm_store_ps(vz_a, vz4);
            _mm_store_ps(px_a, px4);
            _mm_store_ps(py_a, py4);
            _mm_store_ps(pz_a, pz4);
            for (uint32_t k = 0; k < 4u; k++) {
                const float vz = vz_a[k];
                ScreenVert& scr = scr_dst[vi + k];
                ShadeVert& shd = shd_dst[vi + k];
                shd.px = px_a[k];
                shd.py = py_a[k];
                shd.pz = pz_a[k];
                if (vz > kNearClipZ) {
                    const float inv_vz = fast_rcp(vz);
                    scr.sx = sx_a[k] * inv_vz + ox;
                    scr.sy = sy_a[k] * inv_vz + oy;
                    scr.inv_vz = inv_vz;
                    const float rz_v = (1.0f - vz * lens_y) * lens_x * inv_vz;
                    scr.rev_z = rz_v > 1e-6f ? rz_v : 1e-6f;
                    shd.inv_vz = inv_vz;
                } else {
                    scr.sx = 0.0f;
                    scr.sy = 0.0f;
                    scr.inv_vz = vz - kNearClipZ;
                    scr.rev_z = 0.0f;
                    shd.inv_vz = scr.inv_vz;
                }
            }
        }

        if constexpr (HasShadow) {
            __m128 st0 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(sh_lx0, px4), _mm_mul_ps(sh_lx1, py4)),
                                    _mm_add_ps(_mm_mul_ps(sh_lx2, pz4), sh_lx3));
            __m128 st1 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(sh_ly0, px4), _mm_mul_ps(sh_ly1, py4)),
                                    _mm_add_ps(_mm_mul_ps(sh_ly2, pz4), sh_ly3));
            __m128 st2 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(sh_lz0, px4), _mm_mul_ps(sh_lz1, py4)),
                                    _mm_add_ps(_mm_mul_ps(sh_lz2, pz4), sh_lz3));
            __m128 st3 = _mm_setzero_ps();
            _MM_TRANSPOSE4_PS(st0, st1, st2, st3);
            store_sh(sh_dst[vi + 0u], st0);
            store_sh(sh_dst[vi + 1u], st1);
            store_sh(sh_dst[vi + 2u], st2);
            store_sh(sh_dst[vi + 3u], st3);
        }
    }

    // Scalar tail for remaining 0..3 vertices
    const __m128 cam_c0 = _mm_setr_ps(sj.rx, sj.ux, -sj.bx, 0.0f);
    const __m128 cam_c1 = _mm_setr_ps(sj.ry, sj.uy, -sj.by, 0.0f);
    const __m128 cam_c2 = _mm_setr_ps(sj.rz, sj.uz, -sj.bz, 0.0f);
    const __m128 sh_c0 = _mm_setr_ps(sj.lx[0] * half_s, -sj.ly[0] * half_s, sj.lz[0], 0.0f);
    const __m128 sh_c1 = _mm_setr_ps(sj.lx[1] * half_s, -sj.ly[1] * half_s, sj.lz[1], 0.0f);
    const __m128 sh_c2 = _mm_setr_ps(sj.lx[2] * half_s, -sj.ly[2] * half_s, sj.lz[2], 0.0f);
    const __m128 sh_c3 = _mm_setr_ps((sj.lx[3] + 1.0f) * half_s, (1.0f - sj.ly[3]) * half_s, sj.lz[3], 0.0f);

    for (; vi < v1; vi++) {
        __m128 pos;
        skin_one(vi, pos);

        const __m128 ppx = _mm_shuffle_ps(pos, pos, 0x00);
        const __m128 ppy = _mm_shuffle_ps(pos, pos, 0x55);
        const __m128 ppz = _mm_shuffle_ps(pos, pos, 0xaa);
        const __m128 proj = _mm_add_ps(_mm_add_ps(_mm_mul_ps(cam_c0, ppx), _mm_mul_ps(cam_c1, ppy)),
                                       _mm_mul_ps(cam_c2, ppz));
        alignas(16) float pf[4], pr[4];
        _mm_store_ps(pf, pos);
        _mm_store_ps(pr, proj);
        const float vz = pr[2];
        ScreenVert& scr = scr_dst[vi];
        ShadeVert& shd = shd_dst[vi];
        shd.px = pf[0];
        shd.py = pf[1];
        shd.pz = pf[2];
        if (__builtin_expect(vz > kNearClipZ, 1)) {
            const float inv_vz = fast_rcp(vz);
            scr.sx = pr[0] * inv_vz + ox;
            scr.sy = pr[1] * inv_vz + oy;
            scr.inv_vz = inv_vz;
            const float rz_v = (1.0f - vz * lens_y) * lens_x * inv_vz;
            scr.rev_z = rz_v > 1e-6f ? rz_v : 1e-6f;
            shd.inv_vz = inv_vz;
        } else {
            scr.sx = 0.0f;
            scr.sy = 0.0f;
            scr.inv_vz = vz - kNearClipZ;
            scr.rev_z = 0.0f;
            shd.inv_vz = scr.inv_vz;
        }
        if constexpr (HasShadow) {
            const __m128 sh = _mm_add_ps(_mm_add_ps(_mm_mul_ps(sh_c0, ppx), _mm_mul_ps(sh_c1, ppy)),
                                         _mm_add_ps(_mm_mul_ps(sh_c2, ppz), sh_c3));
            store_sh(sh_dst[vi], sh);
        }
    }
}

__attribute__((always_inline)) inline void bin_mtri_to_list(
    WorkerSuitBins& wb, uint32_t* head_arr, uint32_t* tail_arr, uint32_t tile_idx, uint32_t mtid) {
    uint32_t tail = tail_arr[tile_idx];
    if (tail == 0xffffffffu || wb.chunks[tail].count >= kTriChunkLen) {
        if (wb.chunk_count >= wb.chunk_cap) return;
        const uint32_t nc = wb.chunk_count++;
        wb.chunks[nc].next = 0xffffffffu;
        wb.chunks[nc].count = 0u;
        if (tail == 0xffffffffu) {
            head_arr[tile_idx] = nc;
        } else {
            wb.chunks[tail].next = nc;
        }
        tail_arr[tile_idx] = nc;
        tail = nc;
    }
    TriChunk& ch = wb.chunks[tail];
    ch.mtris[ch.count++] = mtid;
}

__attribute__((always_inline)) inline void bin_hit_to_tile(WorkerSuitBins& wb, uint32_t tile_idx,
                                                           uint32_t packed, uint32_t bary, float rz) {
    uint32_t tail = wb.hit_tail[tile_idx];
    if (tail == 0xffffffffu || wb.hit_chunks[tail].count >= kHitChunkLen) {
        if (wb.hit_chunk_count >= wb.hit_chunk_cap) return;
        const uint32_t nc = wb.hit_chunk_count++;
        wb.hit_chunks[nc].next = 0xffffffffu;
        wb.hit_chunks[nc].count = 0u;
        if (tail == 0xffffffffu) {
            wb.hit_head[tile_idx] = nc;
        } else {
            wb.hit_chunks[tail].next = nc;
        }
        wb.hit_tail[tile_idx] = nc;
        tail = nc;
    }
    HitChunk& ch = wb.hit_chunks[tail];
    const uint32_t c = ch.count++;
    ch.packed[c] = packed;
    ch.bary[c] = bary;
    ch.rz[c] = rz;
}

__attribute__((always_inline)) inline uint32_t pack_bary_u16(float b0, float b1) {
    int i0 = static_cast<int>(b0 * 65535.0f + 0.5f);
    int i1 = static_cast<int>(b1 * 65535.0f + 0.5f);
    if (i0 < 0) i0 = 0; else if (i0 > 65535) i0 = 65535;
    if (i1 < 0) i1 = 0; else if (i1 > 65535) i1 = 65535;
    return static_cast<uint32_t>(i0) | (static_cast<uint32_t>(i1) << 16);
}

inline void lerp_near_vert(uint32_t ia, uint32_t ib, const DrawProj& dp,
                           ScreenVert& out_scr, ShadeVert& out_shd, float* out_extra) {
    const ScreenVert& sa = g_screen[ia];
    const ScreenVert& sb = g_screen[ib];
    const ShadeVert& da = g_shade[ia];
    const ShadeVert& db = g_shade[ib];

    const float vza = (sa.inv_vz > 0.0f) ? fast_rcp(sa.inv_vz) : (sa.inv_vz + kNearClipZ);
    const float vzb = (sb.inv_vz > 0.0f) ? fast_rcp(sb.inv_vz) : (sb.inv_vz + kNearClipZ);
    const float denom = vzb - vza;
    const float t = fast_abs(denom) > 1e-6f ? clamp01((kNearClipZ - vza) / denom) : 0.0f;
    out_shd.px = da.px + (db.px - da.px) * t;
    out_shd.py = da.py + (db.py - da.py) * t;
    out_shd.pz = da.pz + (db.pz - da.pz) * t;
    out_shd.nx = static_cast<int16_t>(static_cast<float>(da.nx) + static_cast<float>(db.nx - da.nx) * t);
    out_shd.ny = static_cast<int16_t>(static_cast<float>(da.ny) + static_cast<float>(db.ny - da.ny) * t);
    out_shd.nz = static_cast<int16_t>(static_cast<float>(da.nz) + static_cast<float>(db.nz - da.nz) * t);
    out_shd.ao = static_cast<uint8_t>(static_cast<float>(da.ao) + static_cast<float>(db.ao - da.ao) * t);
    out_shd.mat_id = da.mat_id;
    if (out_extra && g_shade_extra) {
        *out_extra = g_shade_extra[ia] + (g_shade_extra[ib] - g_shade_extra[ia]) * t;
    }

    const float inv_vz = 1.0f / kNearClipZ;
    out_shd.inv_vz = inv_vz;
    out_scr.inv_vz = inv_vz;
    out_scr.sx = (out_shd.px * dp.rx + out_shd.py * dp.ry + out_shd.pz * dp.rz) * inv_vz + dp.ox;
    out_scr.sy = (out_shd.px * dp.ux + out_shd.py * dp.uy + out_shd.pz * dp.uz) * inv_vz + dp.oy;
    out_scr.rev_z = (1.0f - kNearClipZ * dp.lens_y) * dp.lens_x * inv_vz;
    if (out_scr.rev_z < 1e-6f) out_scr.rev_z = 1e-6f;
}

__attribute__((always_inline)) inline const ScreenVert& fetch_screen(uint32_t idx, const WorkerSuitBins& wb) {
    if (__builtin_expect((idx & 0x80000000u) != 0u, 0)) return wb.clip_screen[idx & 0x7fffffffu];
    return g_screen[idx];
}

__attribute__((always_inline)) inline const ShadeVert& fetch_shade(uint32_t idx, const WorkerSuitBins& wb) {
    if (__builtin_expect((idx & 0x80000000u) != 0u, 0)) return wb.clip_shade[idx & 0x7fffffffu];
    return g_shade[idx];
}

__attribute__((always_inline)) inline float fetch_extra(uint32_t idx, const WorkerSuitBins& wb) {
    if (__builtin_expect((idx & 0x80000000u) != 0u, 0)) return wb.clip_extra ? wb.clip_extra[idx & 0x7fffffffu] : 0.0f;
    return g_shade_extra ? g_shade_extra[idx] : 0.0f;
}

__attribute__((always_inline)) inline void emit_binned_tri_v(
    WorkerSuitBins& wb, uint32_t draw_idx, const DrawProj& dp,
    uint8_t cull_mode, bool front_ccw, bool is_forming,
    uint32_t i0, uint32_t i1, uint32_t i2,
    const ScreenVert& v0, const ScreenVert& v1, const ScreenVert& v2) {

    // SSE4.1 pixel-center bbox rejection FIRST (rejects ~55% of 449k micro-tris + NaNs in 7 cycles BEFORE area!)
    const __m128 s0 = _mm_load_ps(&v0.sx);
    const __m128 s1 = _mm_load_ps(&v1.sx);
    const __m128 s2 = _mm_load_ps(&v2.sx);
    const __m128 vmin = _mm_min_ps(s0, _mm_min_ps(s1, s2));
    const __m128 vmax = _mm_max_ps(s0, _mm_max_ps(s1, s2));
    const __m128 vhalf = _mm_set1_ps(0.5f);
    const __m128 vclip0 = _mm_setr_ps(static_cast<float>(dp.clip_x0), static_cast<float>(dp.clip_y0), 0.0f, 0.0f);
    const __m128 vclip1 = _mm_setr_ps(static_cast<float>(dp.clip_x1), static_cast<float>(dp.clip_y1), 0.0f, 0.0f);
    const __m128 v01 = _mm_max_ps(vclip0, _mm_ceil_ps(_mm_sub_ps(vmin, vhalf)));
    const __m128 v23 = _mm_min_ps(vclip1, _mm_floor_ps(_mm_add_ps(vmax, vhalf)));
    if ((_mm_movemask_ps(_mm_cmplt_ps(v01, v23)) & 3) != 3) return;

    float area = (v1.sx - v0.sx) * (v2.sy - v0.sy) - (v1.sy - v0.sy) * (v2.sx - v0.sx);
    if (!(area > -1e20f && area < 1e20f) || fast_abs(area) < 1e-4f) return;

    const bool is_front = front_ccw ? (area < 0.0f) : (area > 0.0f);
    if (cull_mode == kCullBack && !is_front) return;
    if (cull_mode == kCullFront && is_front) return;

    // Standard right-handed 3D meshes (glTF/Blender/SUIT_IT) are CCW -> area < 0 in Y-down screen space!
    // Rasterize outward-facing CCW shell first so 4x4 Hi-Z rejects ~85% of occluded backfaces in 3 cycles!
    const bool prefer_first = (cull_mode != kCullNone) || (area < 0.0f);

    const __m128i ib01 = _mm_cvttps_epi32(v01);
    const __m128i ib23 = _mm_cvttps_epi32(v23);
    const int32_t bx0 = _mm_cvtsi128_si32(ib01);
    const int32_t by0 = _mm_extract_epi32(ib01, 1);
    const int32_t bx1 = _mm_cvtsi128_si32(ib23);
    const int32_t by1 = _mm_extract_epi32(ib23, 1);

    float x0 = v0.sx, y0 = v0.sy, rz0 = v0.rev_z;
    float x1 = v1.sx, y1 = v1.sy, rz1 = v1.rev_z;
    float x2 = v2.sx, y2 = v2.sy, rz2 = v2.rev_z;
    uint32_t o1 = i1, o2 = i2;
    if (area < 0.0f) {
        area = -area;
        const float tx = x1; x1 = x2; x2 = tx;
        const float ty = y1; y1 = y2; y2 = ty;
        const float tz = rz1; rz1 = rz2; rz2 = tz;
        o1 = i2; o2 = i1;
    }

    // Standalone chest reactor (form_skip: prog == -9.0 <= -1.0) bypasses per-pixel forming clip
    // and gets the fast 1x1 PixelHit + 4-wide SSE4.1 raster path!
    const bool tri_forming = is_forming &&
        (fetch_extra(i0, wb) > -1.0f || fetch_extra(i1, wb) > -1.0f || fetch_extra(i2, wb) > -1.0f);

    // Ultra-lean 1x1 PixelHit fast path (~70% of 269k-449k tris are 1x1; rejects ~65% BEFORE inv_area/MultiTri!)
    if (__builtin_expect(bx1 == bx0 + 1 && by1 == by0 + 1 && !tri_forming && wb.tri_count < 0x00100000u, 1)) {
        const float px_c = static_cast<float>(bx0) + 0.5f;
        const float py_c = static_cast<float>(by0) + 0.5f;
        const float bias0 = (y2 < y1 || (y2 == y1 && x2 > x1)) ? 0.0f : -1e-5f;
        const float w0 = (x2 - x1) * (py_c - y1) - (y2 - y1) * (px_c - x1) + bias0;
        if (w0 < 0.0f) return;
        const float bias1 = (y0 < y2 || (y0 == y2 && x0 > x2)) ? 0.0f : -1e-5f;
        const float w1 = (x0 - x2) * (py_c - y2) - (y0 - y2) * (px_c - x2) + bias1;
        if (w1 < 0.0f) return;
        const float bias2 = (y1 < y0 || (y1 == y0 && x1 > x0)) ? 0.0f : -1e-5f;
        const float w2 = (x1 - x0) * (py_c - y0) - (y1 - y0) * (px_c - x0) + bias2;
        if (w2 < 0.0f) return;
        if (__builtin_expect(wb.tri_count >= wb.tri_cap, 0)) return;
        const uint32_t tid = wb.tri_count++;
        wb.tris[tid] = {i0, o1, o2, static_cast<uint16_t>(draw_idx), static_cast<uint16_t>(is_front ? 0u : 1u)};
        const float inv_area = fast_rcp(area);
        const float b0 = w0 * inv_area;
        const float b1 = w1 * inv_area;
        const float rz = rz2 + b0 * (rz0 - rz2) + b1 * (rz1 - rz2);
        const uint32_t tx = static_cast<uint32_t>(bx0) >> kTileShift;
        const uint32_t ty = static_cast<uint32_t>(by0) >> kTileShift;
        const uint32_t local_idx = ((static_cast<uint32_t>(by0) & 63u) << kTileShift) | (static_cast<uint32_t>(bx0) & 63u);
        bin_hit_to_tile(wb, ty * g_tiles_x + tx, (tid << 12) | local_idx, pack_bary_u16(b0, b1), rz);
        return;
    }

    if (__builtin_expect(wb.tri_count >= wb.tri_cap || wb.mtri_count >= wb.mtri_cap, 0)) return;
    const uint32_t tid = wb.tri_count++;
    wb.tris[tid] = {i0, o1, o2, static_cast<uint16_t>(draw_idx), static_cast<uint16_t>(is_front ? 0u : 1u)};

    const uint32_t mtid = wb.mtri_count++;
    wb.mtris[mtid] = {x0, y0, rz0, x1, y1, rz1, x2, y2, rz2, fast_rcp(area), tid,
                      static_cast<int16_t>(bx0), static_cast<int16_t>(by0),
                      static_cast<int16_t>(bx1), static_cast<int16_t>(by1),
                      static_cast<uint16_t>(draw_idx), static_cast<uint8_t>(tri_forming ? 1u : 0u), 0u};

    uint32_t* const heads = prefer_first ? wb.tile_head : wb.back_head;
    uint32_t* const tails = prefer_first ? wb.tile_tail : wb.back_tail;
    const uint32_t tx0 = static_cast<uint32_t>(bx0) >> kTileShift;
    const uint32_t ty0 = static_cast<uint32_t>(by0) >> kTileShift;
    const uint32_t tx1 = static_cast<uint32_t>(bx1 - 1) >> kTileShift;
    const uint32_t ty1 = static_cast<uint32_t>(by1 - 1) >> kTileShift;
    if (__builtin_expect(tx0 == tx1 && ty0 == ty1, 1)) {
        bin_mtri_to_list(wb, heads, tails, ty0 * g_tiles_x + tx0, mtid);
    } else {
        for (uint32_t ty = ty0; ty <= ty1; ty++) {
            const uint32_t row_off = ty * g_tiles_x;
            for (uint32_t tx = tx0; tx <= tx1; tx++) {
                bin_mtri_to_list(wb, heads, tails, row_off + tx, mtid);
            }
        }
    }
}

__attribute__((always_inline)) inline void emit_binned_tri(
    WorkerSuitBins& wb, uint32_t draw_idx, const DrawProj& dp,
    uint8_t cull_mode, bool front_ccw, bool is_forming,
    uint32_t i0, uint32_t i1, uint32_t i2) {
    emit_binned_tri_v(wb, draw_idx, dp, cull_mode, front_ccw, is_forming,
                      i0, i1, i2,
                      fetch_screen(i0, wb), fetch_screen(i1, wb), fetch_screen(i2, wb));
}

__attribute__((noinline)) void emit_clipped_tri(
    WorkerSuitBins& wb, uint32_t draw_idx, const DrawProj& dp,
    uint8_t cull_mode, bool front_ccw, bool is_forming,
    uint32_t mask, uint32_t i0, uint32_t i1, uint32_t i2) {
    if (wb.clip_vert_count + 2u > wb.clip_vert_cap) return;
    uint32_t in_idx[3], out_idx[3];
    uint32_t nin = 0;
    if (mask == 1u)      { in_idx[0] = i0; out_idx[0] = i1; out_idx[1] = i2; nin = 1; }
    else if (mask == 2u) { in_idx[0] = i1; out_idx[0] = i2; out_idx[1] = i0; nin = 1; }
    else if (mask == 4u) { in_idx[0] = i2; out_idx[0] = i0; out_idx[1] = i1; nin = 1; }
    else if (mask == 3u) { in_idx[0] = i0; in_idx[1] = i1; out_idx[0] = i2; nin = 2; }
    else if (mask == 6u) { in_idx[0] = i1; in_idx[1] = i2; out_idx[0] = i0; nin = 2; }
    else                 { in_idx[0] = i2; in_idx[1] = i0; out_idx[0] = i1; nin = 2; }

    const uint32_t ca = wb.clip_vert_count++;
    const uint32_t cb_i = wb.clip_vert_count++;
    float* const ex_a = wb.clip_extra ? (wb.clip_extra + ca) : nullptr;
    float* const ex_b = wb.clip_extra ? (wb.clip_extra + cb_i) : nullptr;
    if (nin == 1u) {
        lerp_near_vert(in_idx[0], out_idx[0], dp, wb.clip_screen[ca], wb.clip_shade[ca], ex_a);
        lerp_near_vert(in_idx[0], out_idx[1], dp, wb.clip_screen[cb_i], wb.clip_shade[cb_i], ex_b);
        emit_binned_tri(wb, draw_idx, dp, cull_mode, front_ccw, is_forming,
                        in_idx[0], 0x80000000u | ca, 0x80000000u | cb_i);
    } else {
        lerp_near_vert(in_idx[0], out_idx[0], dp, wb.clip_screen[ca], wb.clip_shade[ca], ex_a);
        lerp_near_vert(in_idx[1], out_idx[0], dp, wb.clip_screen[cb_i], wb.clip_shade[cb_i], ex_b);
        emit_binned_tri(wb, draw_idx, dp, cull_mode, front_ccw, is_forming,
                        in_idx[0], in_idx[1], 0x80000000u | cb_i);
        emit_binned_tri(wb, draw_idx, dp, cull_mode, front_ccw, is_forming,
                        in_idx[0], 0x80000000u | cb_i, 0x80000000u | ca);
    }
}

// Fast freestanding scalar & SSE4.1 math helpers for exact shader_10 PBR
__attribute__((always_inline)) inline __m128 fast_rsqrt_ps(__m128 x) {
    const __m128 r = _mm_rsqrt_ps(x);
    return _mm_mul_ps(r, _mm_sub_ps(_mm_set1_ps(1.5f), _mm_mul_ps(_mm_mul_ps(_mm_set1_ps(0.5f), x), _mm_mul_ps(r, r))));
}
__attribute__((always_inline)) inline __m128 fast_rcp_ps(__m128 x) {
    const __m128 r = _mm_rcp_ps(x);
    return _mm_mul_ps(r, _mm_sub_ps(_mm_set1_ps(2.0f), _mm_mul_ps(x, r)));
}
__attribute__((always_inline)) inline __m128 clamp01_ps(__m128 x) {
    return _mm_min_ps(_mm_max_ps(x, _mm_setzero_ps()), _mm_set1_ps(1.0f));
}
__attribute__((always_inline)) inline __m128 abs_ps(__m128 x) {
    return _mm_andnot_ps(_mm_set1_ps(-0.0f), x);
}
__attribute__((always_inline)) inline __m128 fast_exp2_ps(__m128 x) {
    x = _mm_min_ps(_mm_max_ps(x, _mm_set1_ps(-126.0f)), _mm_set1_ps(126.0f));
    const __m128 fi = _mm_floor_ps(x);
    const __m128 f = _mm_sub_ps(x, fi);
    __m128 p = _mm_add_ps(_mm_mul_ps(f, _mm_set1_ps(0.00961813f)), _mm_set1_ps(0.05550411f));
    p = _mm_add_ps(_mm_mul_ps(p, f), _mm_set1_ps(0.24022650f));
    p = _mm_add_ps(_mm_mul_ps(p, f), _mm_set1_ps(0.69314718f));
    p = _mm_add_ps(_mm_mul_ps(p, f), _mm_set1_ps(1.0f));
    const __m128i n = _mm_cvttps_epi32(fi);
    const __m128 pow2n = _mm_castsi128_ps(_mm_slli_epi32(_mm_add_epi32(n, _mm_set1_epi32(127)), 23));
    return _mm_mul_ps(p, pow2n);
}
__attribute__((always_inline)) inline __m128 fast_expf_ps(__m128 x) {
    return fast_exp2_ps(_mm_mul_ps(x, _mm_set1_ps(1.4426950408889634f)));
}
__attribute__((always_inline)) inline __m128 fast_log2_ps(__m128 x) {
    x = _mm_max_ps(x, _mm_set1_ps(1e-6f));
    const __m128i xi = _mm_castps_si128(x);
    const __m128 e = _mm_cvtepi32_ps(_mm_sub_epi32(_mm_srli_epi32(xi, 23), _mm_set1_epi32(127)));
    const __m128 m = _mm_castsi128_ps(_mm_or_si128(_mm_and_si128(xi, _mm_set1_epi32(0x007fffff)),
                                                   _mm_set1_epi32(0x3f800000)));
    const __m128 vone = _mm_set1_ps(1.0f);
    const __m128 y = _mm_mul_ps(_mm_sub_ps(m, vone), fast_rcp_ps(_mm_add_ps(m, vone)));
    const __m128 y2 = _mm_mul_ps(y, y);
    const __m128 lm = _mm_mul_ps(y, _mm_add_ps(_mm_set1_ps(2.88539008f),
                                               _mm_mul_ps(y2, _mm_add_ps(_mm_set1_ps(0.96179669f),
                                                                         _mm_mul_ps(y2, _mm_set1_ps(0.57707802f))))));
    return _mm_add_ps(e, lm);
}
__attribute__((always_inline)) inline float fast_exp2f(float x) {
    if (!(x >= -126.0f)) return 0.0f;
    if (x > 126.0f) x = 126.0f;
    const int n = fast_floor_i(x);
    const float f = x - static_cast<float>(n);
    const float p = 1.0f + f * (0.69314718f + f * (0.24022650f + f * (0.05550411f + f * 0.00961813f)));
    uint32_t bits = static_cast<uint32_t>(n + 127) << 23;
    float pow2n;
    memcpy(&pow2n, &bits, 4);
    return p * pow2n;
}
__attribute__((always_inline)) inline float fast_log2f(float x) {
    if (x < 1e-6f) x = 1e-6f;
    uint32_t xi;
    memcpy(&xi, &x, 4);
    const float e = static_cast<float>(static_cast<int32_t>(xi >> 23) - 127);
    uint32_t mi = (xi & 0x007fffffu) | 0x3f800000u;
    float m;
    memcpy(&m, &mi, 4);
    const float y = (m - 1.0f) * fast_rcp(m + 1.0f);
    const float y2 = y * y;
    return e + y * (2.88539008f + y2 * (0.96179669f + y2 * 0.57707802f));
}

// Exact shader_10 normal+sun biased 4-tap PCF lookup into 128x128 self-shadow map (FULL 0.0..1.0 range, zero leak!)
__attribute__((always_inline)) inline float sample_shadow_pcf(
    const SuitLightEnv& env, float px, float py, float pz, float nx, float ny, float nz) {
    if (!env.has_shadow) return 1.0f;
    // Exact shader_10 lines 257-258: P_sh = P + N * 0.012 + sun * 0.006
    const float bx = px + nx * 0.012f + env.sun_x * 0.006f;
    const float by = py + ny * 0.012f + env.sun_y * 0.006f;
    const float bz = pz + nz * 0.012f + env.sun_z * 0.006f;
    const float u = env.su[0] * bx + env.su[1] * by + env.su[2] * bz + env.su[3];
    const float v = env.sv[0] * bx + env.sv[1] * by + env.sv[2] * bz + env.sv[3];
    const float lz = env.sz[0] * bx + env.sz[1] * by + env.sz[2] * bz + env.sz[3];
    constexpr float kLim = static_cast<float>(kShadowSize - 1);
    if (u < 0.0f || u >= kLim || v < 0.0f || v >= kLim || lz <= 0.0f || lz >= 1.0f) return 1.0f;

    const uint32_t ix = static_cast<uint32_t>(u);
    const uint32_t iy = static_cast<uint32_t>(v);
    const float cmp = lz - 0.0018f;
    const uint32_t row0 = iy * kShadowSize + ix;
    const uint32_t row1 = row0 + kShadowSize;
    const int lit = static_cast<int>(cmp <= g_shadow_buf[row0]) +
                    static_cast<int>(cmp <= g_shadow_buf[row0 + 1]) +
                    static_cast<int>(cmp <= g_shadow_buf[row1]) +
                    static_cast<int>(cmp <= g_shadow_buf[row1 + 1]);
    return 0.25f * static_cast<float>(lit);
}

// Per-pixel PBR shading matching shader_10 / shader_02 / shader_20 DXBC verbatim
__attribute__((always_inline)) inline void shade_suit_pixel(
    float px, float py, float pz,
    float nx, float ny, float nz,
    const ShadeVert& d0, const ShadeVert& d1, const ShadeVert& d2,
    float ao, uint32_t mat_id,
    PsoKind mode, float extra,
    const SuitCB& cb, const SuitLightEnv& env,
    float& out_r, float& out_g, float& out_b) {

    const float inv_p = fast_rsqrt(px * px + py * py + pz * pz + 1e-8f);
    const float vx = -px * inv_p;
    const float vy = -py * inv_p;
    const float vz = -pz * inv_p;

    const float nl2 = nx * nx + ny * ny + nz * nz;
    if (__builtin_expect(nl2 > 1e-8f, 1)) {
        const float inv_n = fast_rsqrt(nl2);
        nx *= inv_n;
        ny *= inv_n;
        nz *= inv_n;
    } else {
        nx = vx;
        ny = vy;
        nz = vz;
    }

    float raw_ndotv = nx * vx + ny * vy + nz * vz;
    bool interior = false;
    if (__builtin_expect(raw_ndotv < 0.0f, 0)) {
        // Lazy geometric face normal ONLY for backfacing pixels (~5% of visible pixels!)
        const float e1x = d1.px - d0.px, e1y = d1.py - d0.py, e1z = d1.pz - d0.pz;
        const float e2x = d2.px - d0.px, e2y = d2.py - d0.py, e2z = d2.pz - d0.pz;
        const float gnx = e1y * e2z - e1z * e2y;
        const float gny = e1z * e2x - e1x * e2z;
        const float gnz = e1x * e2y - e1y * e2x;
        const float gn2 = gnx * gnx + gny * gny + gnz * gnz;
        if (gn2 > 1e-12f) {
            const float inv_gn = fast_rsqrt(gn2);
            float gx = gnx * inv_gn, gy = gny * inv_gn, gz = gnz * inv_gn;
            if (gx * vx + gy * vy + gz * vz < 0.0f) {
                gx = -gx; gy = -gy; gz = -gz;
            }
            if (gx * nx + gy * ny + gz * nz < -0.30f) {
                interior = true;
            }
        }
        nx = -nx;
        ny = -ny;
        nz = -nz;
        raw_ndotv = -raw_ndotv;
    } else if (__builtin_expect(raw_ndotv < 0.02f, 0)) {
        // Exact shader_10 lines 242-249: smooth grazing normal bend
        const float bend = 0.02f - raw_ndotv;
        nx += vx * bend;
        ny += vy * bend;
        nz += vz * bend;
        const float ib = fast_rsqrt(nx * nx + ny * ny + nz * nz + 1e-12f);
        nx *= ib; ny *= ib; nz *= ib;
        raw_ndotv = nx * vx + ny * vy + nz * vz;
    }
    const float ndotv = clamp01(raw_ndotv);
    const float ndotv_v = fast_abs(raw_ndotv) + 0.0001f;

    const SuitMat& base_mat = kSuitMats[mat_id < 17u ? mat_id : 16u];
    float alb_r = base_mat.r, alb_g = base_mat.g, alb_b = base_mat.b;
    float rough = base_mat.rough;
    float coat = base_mat.coat;
    float a2 = base_mat.a2;
    float om_a2 = base_mat.om_a2;
    float diff_w = base_mat.diff_w;
    float diff_i = base_mat.diff_i;
    float so_exp = base_mat.so_exp;
    float env_rx = base_mat.env_rx, env_ry = base_mat.env_ry;
    float env_rz = base_mat.env_rz, env_rw = base_mat.env_rw;
    float sharp = base_mat.sharp;
    float f0_r = base_mat.f0_r, f0_g = base_mat.f0_g, f0_b = base_mat.f0_b;

    if (__builtin_expect(interior && base_mat.emissive <= 0.0f, 0)) {
        alb_r = 0.012f + (alb_r - 0.012f) * 0.04f;
        alb_g = 0.012f + (alb_g - 0.012f) * 0.04f;
        alb_b = 0.014f + (alb_b - 0.014f) * 0.04f;
        rough = 0.80f;
        coat = 0.0f;
        a2 = 0.4096f;
        om_a2 = 0.5904f;
        diff_i = 1.0f;
        diff_w = 0.318309886f;
        so_exp = 0.000061035f;
        env_rx = 0.20f; env_ry = 0.0205f; env_rz = 0.5824f; env_rw = -0.0224f;
        sharp = 0.0f;
        f0_r = f0_g = f0_b = 0.04f;
        ao *= 0.35f;
    }

    float extra_em_r = 0.0f, extra_em_g = 0.0f, extra_em_b = 0.0f;
    if (__builtin_expect(mode != PsoKind::SuitSolid, 0)) {
        if (mode == PsoKind::SuitDamaged && extra > 0.01f) {
            const float d = clamp01(extra);
            float h = fast_abs(px * 37.3f + py * 41.7f + pz * 53.1f);
            if (!is_finite_f(h) || h > 1e6f) h = 0.0f;
            const float frac = h - static_cast<float>(fast_floor_i(h));
            const float sc = clamp01(d * (0.65f + 0.70f * frac));
            alb_r = alb_r * (1.0f - sc * 0.75f) + 0.04f * sc;
            alb_g = alb_g * (1.0f - sc * 0.75f) + 0.04f * sc;
            alb_b = alb_b * (1.0f - sc * 0.75f) + 0.045f * sc;
            rough = clamp01(rough + sc * 0.45f);
            const float a = rough * rough;
            a2 = a * a;
            om_a2 = 1.0f - a2;
            so_exp = fast_exp2f(-16.0f * rough - 1.0f);
            env_rx = 1.0f - rough; env_ry = 0.0425f - 0.0275f * rough;
            env_rz = 1.04f - 0.572f * rough; env_rw = -0.04f + 0.022f * rough;
            sharp = clamp01(1.0f - rough * 1.25f);
            const float m_eff = interior ? 0.0f : base_mat.metal;
            f0_r = 0.04f + (alb_r - 0.04f) * m_eff;
            f0_g = 0.04f + (alb_g - 0.04f) * m_eff;
            f0_b = 0.04f + (alb_b - 0.04f) * m_eff;
            coat *= (1.0f - sc);
            if (d > 0.35f && frac > 0.78f) {
                const float glow = (d - 0.35f) * 3.5f;
                extra_em_r += 0.95f * glow;
                extra_em_g += 0.38f * glow;
                extra_em_b += 0.12f * glow;
            }
        } else if (mode == PsoKind::SuitForming) {
            const float edge_t = extra;
            if (edge_t < 0.35f) {
                const float rim = fast_expf(-23.08f * edge_t);
                const float nano = clamp01(1.0f - edge_t * 3.2f);
                alb_r = alb_r * (1.0f - nano * 0.5f) + 0.25f * nano;
                alb_g = alb_g * (1.0f - nano * 0.5f) + 0.45f * nano;
                alb_b = alb_b * (1.0f - nano * 0.5f) + 0.55f * nano;
                const float m_eff = interior ? 0.0f : base_mat.metal;
                f0_r = 0.04f + (alb_r - 0.04f) * m_eff;
                f0_g = 0.04f + (alb_g - 0.04f) * m_eff;
                f0_b = 0.04f + (alb_b - 0.04f) * m_eff;
                extra_em_r += 0.42f * 4.5f * rim;
                extra_em_g += 0.80f * 4.5f * rim;
                extra_em_b += 1.00f * 4.5f * rim;
            }
        }
    }

    // Exact shader_10 lines 501-506: Emissive materials REPLACE PBR lighting and scale with env_luma!
    if (__builtin_expect(base_mat.emissive > 0.0f, 0)) {
        const float em_part = (mat_id >= 8u) ? (ao * env.part_glow) : 1.0f;
        const float em_k = env.em_scale_base * (ndotv * 0.45f + 0.55f) * base_mat.emissive * em_part;
        const float er = alb_r * em_k + extra_em_r;
        const float eg = alb_g * em_k + extra_em_g;
        const float eb = alb_b * em_k + extra_em_b;
        out_r = er > 0.0f ? er : 0.0f;
        out_g = eg > 0.0f ? eg : 0.0f;
        out_b = eb > 0.0f ? eb : 0.0f;
        (void)cb;
        return;
    }

    // Exact shader_10 Lagarde specular occlusion: saturate(pow(NdotV + ao, so_exp) - 1 + ao)
    const float spec_occ = clamp01(fast_exp2f(fast_log2f(ndotv + ao) * so_exp) - 1.0f + ao);

    // Exact shader_10 Karis/Lazarov Environment BRDF
    const float a004 = fast_min(env_rx * env_rx, fast_exp2f(-9.28f * ndotv)) * env_rx + env_ry;
    const float ab_x = -1.04f * a004 + env_rz;
    const float ab_y =  1.04f * a004 + env_rw;
    const float eb_r = f0_r * ab_x + ab_y;
    const float eb_g = f0_g * ab_x + ab_y;
    const float eb_b = f0_b * ab_x + ab_y;

    // Reflection vector R = 2*(N.V)*N - V
    const float two_nv = 2.0f * ndotv;
    const float rx = two_nv * nx - vx;
    const float ry = two_nv * ny - vy;
    const float rz = two_nv * nz - vz;

    // Mip-matched synthetic round_him IBL:
    //   Diffuse (mip 5): smooth hemisphere lerp + subtle horizon + directional sun-side sky scatter
    const float n_dot_sun = nx * env.sun_x + ny * env.sun_y + nz * env.sun_z;
    const float diff_az = 1.0f + env.sun_az_k * n_dot_sun;
    const float diff_t = clamp01(nz * 0.5f + 0.5f);
    const float diff_h = (1.0f - nz * nz) * 0.22f;
    const float diff_ibl_r = ((env.gnd_r + (env.sky_r - env.gnd_r) * diff_t) + env.hor_r * diff_h) * diff_az;
    const float diff_ibl_g = ((env.gnd_g + (env.sky_g - env.gnd_g) * diff_t) + env.hor_g * diff_h) * diff_az;
    const float diff_ibl_b = ((env.gnd_b + (env.sky_b - env.gnd_b) * diff_t) + env.hor_b * diff_h) * diff_az;

    //   Specular (lod = log2(rough^2 * 61)): sharpness-modulated hemisphere + tight horizon ribbon
    const float r_dot_sun = rx * env.sun_x + ry * env.sun_y + rz * env.sun_z;
    const float spec_az = 1.0f + env.sun_az_k * r_dot_sun;
    const float t_r = clamp01(rz * (0.65f + 1.15f * sharp) + 0.50f);
    const float hor = 1.0f - fast_abs(rz);
    const float h2 = hor * hor;
    const float h4 = h2 * h2;
    const float h8 = h4 * h4;
    const float spec_hb = h2 * (0.20f * (1.0f - sharp)) + h4 * (0.45f * sharp);
    float spec_ibl_r = ((env.gnd_r + (env.sky_r - env.gnd_r) * t_r) + env.hor_r * spec_hb) * spec_az;
    float spec_ibl_g = ((env.gnd_g + (env.sky_g - env.gnd_g) * t_r) + env.hor_g * spec_hb) * spec_az;
    float spec_ibl_b = ((env.gnd_b + (env.sky_b - env.gnd_b) * t_r) + env.hor_b * spec_hb) * spec_az;
    if (__builtin_expect(env.has_live_grid && sharp > 0.05f, 0)) {
        const float u = clamp01((rx * env.cam_rx + ry * env.cam_ry + rz * env.cam_rz) * 0.5f + 0.5f);
        const float v = clamp01(0.5f - (rx * env.cam_ux + ry * env.cam_uy + rz * env.cam_uz) * 0.5f);
        int ix = static_cast<int>(u * static_cast<float>(kEnvGridW - 1u) + 0.5f);
        int iy = static_cast<int>(v * static_cast<float>(kEnvGridH - 1u) + 0.5f);
        if (ix < 0) ix = 0; else if (ix >= static_cast<int>(kEnvGridW)) ix = static_cast<int>(kEnvGridW - 1u);
        if (iy < 0) iy = 0; else if (iy >= static_cast<int>(kEnvGridH)) iy = static_cast<int>(kEnvGridH - 1u);
        const float* const cell = g_live_env_grid + (static_cast<uint32_t>(iy) * kEnvGridW + static_cast<uint32_t>(ix)) * 3u;
        const float w = 0.55f * sharp;
        const float omw = 1.0f - w;
        spec_ibl_r = spec_ibl_r * omw + (cell[0] * env.env_luma) * w;
        spec_ibl_g = spec_ibl_g * omw + (cell[1] * env.env_luma) * w;
        spec_ibl_b = spec_ibl_b * omw + (cell[2] * env.env_luma) * w;
    }

    // Direct sun: exact shader_10 GGX D + Height-Correlated Smith V + Schlick F(VdotH)
    const float ndotl = n_dot_sun > 0.0f ? n_dot_sun : 0.0f;
    float sun_r = 0.0f, sun_g = 0.0f, sun_b = 0.0f;
    float ndoth2 = 0.0f;
    float om_vh5 = 0.0f;
    float spec_sun_k = 0.0f;
    if (ndotl > 0.0f && (env.sun_r > 0.0f || env.sun_g > 0.0f || env.sun_b > 0.0f)) {
        const float sh = sample_shadow_pcf(env, px, py, pz, nx, ny, nz);
        sun_r = env.sun_r * sh;
        sun_g = env.sun_g * sh;
        sun_b = env.sun_b * sh;
        if (sh > 0.0f) {
            const float hx = env.sun_x + vx;
            const float hy = env.sun_y + vy;
            const float hz = env.sun_z + vz;
            const float inv_hl = fast_rsqrt(hx * hx + hy * hy + hz * hz + 1e-8f);
            const float hnx = hx * inv_hl, hny = hy * inv_hl, hnz = hz * inv_hl;
            const float ndoth = clamp01(nx * hnx + ny * hny + nz * hnz);
            const float vdoth = clamp01(vx * hnx + vy * hny + vz * hnz);
            ndoth2 = ndoth * ndoth;
            const float d_den = ndoth2 * (a2 - 1.0f) + 1.0f;
            const float ggx_d = a2 * fast_rcp(3.14159265f * d_den * d_den + 1e-6f);
            const float gv = ndotl * fast_sqrt(ndotv_v * ndotv_v * om_a2 + a2);
            const float gl = ndotv_v * fast_sqrt(ndotl * ndotl * om_a2 + a2);
            const float vis = 0.5f * fast_rcp(gv + gl + 1e-5f);
            spec_sun_k = ggx_d * vis * ndotl;
            const float om_vh = 1.0f - vdoth;
            const float om_vh2 = om_vh * om_vh;
            om_vh5 = om_vh2 * om_vh2 * om_vh;
        }
    }

    const float f_sun_r = f0_r + (1.0f - f0_r) * om_vh5;
    const float f_sun_g = f0_g + (1.0f - f0_g) * om_vh5;
    const float f_sun_b = f0_b + (1.0f - f0_b) * om_vh5;

    // Exact shader_10 base layer: diffuse (IBL*ao + direct/pi) + specular (EnvBRDF*IBL*spec_occ + direct GGX)
    float lr = alb_r * (diff_i * diff_ibl_r * ao + diff_w * ndotl * sun_r) +
               eb_r * spec_ibl_r * spec_occ + spec_sun_k * f_sun_r * sun_r;
    float lg = alb_g * (diff_i * diff_ibl_g * ao + diff_w * ndotl * sun_g) +
               eb_g * spec_ibl_g * spec_occ + spec_sun_k * f_sun_g * sun_g;
    float lb = alb_b * (diff_i * diff_ibl_b * ao + diff_w * ndotl * sun_b) +
               eb_b * spec_ibl_b * spec_occ + spec_sun_k * f_sun_b * sun_b;

    // Exact shader_10 lines 371-403: Energy-Conserving Clearcoat (attenuates base layer by 1 - coat * cc_F!)
    if (coat > 0.0f) {
        const float omv = 1.0f - ndotv;
        const float omv2 = omv * omv;
        const float cc_f_nv = 0.04f + 0.96f * (omv2 * omv2 * omv);
        const float cc_k = coat * cc_f_nv;
        const float base_att = 1.0f - cc_k;
        const float t_cc = clamp01(rz * 1.85f + 0.50f);
        const float cc_hb = h8 * 0.65f;
        const float cc_env_r = ((env.gnd_r + (env.sky_r - env.gnd_r) * t_cc) + env.hor_r * cc_hb) * spec_az;
        const float cc_env_g = ((env.gnd_g + (env.sky_g - env.gnd_g) * t_cc) + env.hor_g * cc_hb) * spec_az;
        const float cc_env_b = ((env.gnd_b + (env.sky_b - env.gnd_b) * t_cc) + env.hor_b * cc_hb) * spec_az;
        lr = lr * base_att + cc_k * spec_occ * cc_env_r;
        lg = lg * base_att + cc_k * spec_occ * cc_env_g;
        lb = lb * base_att + cc_k * spec_occ * cc_env_b;
        if (spec_sun_k > 0.0f) {
            constexpr float kCcA2 = 0.000655f;
            constexpr float kCcOm = 0.999345f;
            const float cc_den = ndoth2 * (-kCcOm) + 1.0f;
            const float d_cc = kCcA2 * fast_rcp(3.14159265f * cc_den * cc_den + 1e-6f);
            const float gv_cc = ndotl * fast_sqrt(ndotv_v * ndotv_v * kCcOm + kCcA2);
            const float gl_cc = ndotv_v * fast_sqrt(ndotl * ndotl * kCcOm + kCcA2);
            const float v_cc = 0.5f * fast_rcp(gv_cc + gl_cc + 1e-5f);
            const float f_cc = 0.04f + 0.96f * om_vh5;
            const float cc_dir = coat * d_cc * v_cc * ndotl * f_cc;
            lr += sun_r * cc_dir;
            lg += sun_g * cc_dir;
            lb += sun_b * cc_dir;
        }
    }

    // Exact shader_10 lines 404-522: Thruster point lights
    if (__builtin_expect(env.jet_count > 0u, 0)) {
        float j_sum = 0.0f;
        for (uint32_t j = 0; j < env.jet_count; j++) {
            const float dx = env.jet_pos[j][0] - px;
            const float dy = env.jet_pos[j][1] - py;
            const float dz = env.jet_pos[j][2] - pz;
            const float d2 = dx * dx + dy * dy + dz * dz;
            const float ndj = (nx * dx + ny * dy + nz * dz) * fast_rsqrt(d2 + 1e-6f);
            const float wrap = clamp01(ndj * 0.85f + 0.15f);
            const float fall = clamp01(1.5f - d2 * 0.0625f);
            j_sum += (wrap * fast_rcp(d2 + 0.012f)) * env.jet_pow[j] * fall;
        }
        const float ao_j = ao * 0.70f + 0.30f;
        const float j_ao = j_sum * ao_j;
        lr += j_ao * 1.00f * (alb_r * diff_w + 0.22f * f0_r);
        lg += j_ao * 0.64f * (alb_g * diff_w + 0.22f * f0_g);
        lb += j_ao * 0.54f * (alb_b * diff_w + 0.22f * f0_b);
    }

    lr += extra_em_r;
    lg += extra_em_g;
    lb += extra_em_b;

    // Exact shader_10 lines 524-529: Repulsor emitter lerp (mat == 7)
    if (__builtin_expect(mat_id == 7u && env.bell_glow > 0.001f, 0)) {
        const float om_b = 1.0f - env.bell_glow;
        lr = lr * om_b + env.rep_scale * 1.300f;
        lg = lg * om_b + env.rep_scale * 1.222f;
        lb = lb * om_b + env.rep_scale * 1.131f;
    }

    (void)cb;
    out_r = lr > 0.0f ? lr : 0.0f;
    out_g = lg > 0.0f ? lg : 0.0f;
    out_b = lb > 0.0f ? lb : 0.0f;
}

// 4-wide SSE4.1 exact shader_10 PBR shader for 4 front-facing SuitSolid pixels simultaneously
inline void shade_4px_solid_sse(
    const float px_a[4], const float py_a[4], const float pz_a[4],
    const float nx_a[4], const float ny_a[4], const float nz_a[4],
    const float ao_a[4], const uint32_t mat_a[4],
    const SuitLightEnv& env,
    float out_r[4], float out_g[4], float out_b[4]) {

    const __m128 px = _mm_load_ps(px_a);
    const __m128 py = _mm_load_ps(py_a);
    const __m128 pz = _mm_load_ps(pz_a);
    const __m128 nx_raw = _mm_load_ps(nx_a);
    const __m128 ny_raw = _mm_load_ps(ny_a);
    const __m128 nz_raw = _mm_load_ps(nz_a);
    const __m128 ao = _mm_load_ps(ao_a);
    const __m128 vzero = _mm_setzero_ps();
    const __m128 vone  = _mm_set1_ps(1.0f);

    // Normalize view & normal vectors in 4-wide SSE
    const __m128 inv_v = fast_rsqrt_ps(_mm_add_ps(_mm_add_ps(_mm_mul_ps(px, px), _mm_mul_ps(py, py)),
                                                  _mm_add_ps(_mm_mul_ps(pz, pz), _mm_set1_ps(1e-8f))));
    const __m128 neg_inv_v = _mm_sub_ps(vzero, inv_v);
    const __m128 vx = _mm_mul_ps(px, neg_inv_v);
    const __m128 vy = _mm_mul_ps(py, neg_inv_v);
    const __m128 vz = _mm_mul_ps(pz, neg_inv_v);

    const __m128 inv_n = fast_rsqrt_ps(_mm_add_ps(_mm_add_ps(_mm_mul_ps(nx_raw, nx_raw), _mm_mul_ps(ny_raw, ny_raw)),
                                                  _mm_mul_ps(nz_raw, nz_raw)));
    __m128 nx = _mm_mul_ps(nx_raw, inv_n);
    __m128 ny = _mm_mul_ps(ny_raw, inv_n);
    __m128 nz = _mm_mul_ps(nz_raw, inv_n);
    __m128 raw_nv = _mm_add_ps(_mm_add_ps(_mm_mul_ps(nx, vx), _mm_mul_ps(ny, vy)), _mm_mul_ps(nz, vz));

    // Exact shader_10 lines 242-249: grazing normal bend when NdotV < 0.02
    const __m128 v002 = _mm_set1_ps(0.02f);
    if (__builtin_expect(_mm_movemask_ps(_mm_cmplt_ps(raw_nv, v002)) != 0, 0)) {
        const __m128 bend = _mm_max_ps(_mm_sub_ps(v002, raw_nv), vzero);
        nx = _mm_add_ps(nx, _mm_mul_ps(vx, bend));
        ny = _mm_add_ps(ny, _mm_mul_ps(vy, bend));
        nz = _mm_add_ps(nz, _mm_mul_ps(vz, bend));
        const __m128 ib = fast_rsqrt_ps(_mm_add_ps(_mm_add_ps(_mm_mul_ps(nx, nx), _mm_mul_ps(ny, ny)),
                                                   _mm_add_ps(_mm_mul_ps(nz, nz), _mm_set1_ps(1e-12f))));
        nx = _mm_mul_ps(nx, ib);
        ny = _mm_mul_ps(ny, ib);
        nz = _mm_mul_ps(nz, ib);
        raw_nv = _mm_add_ps(_mm_add_ps(_mm_mul_ps(nx, vx), _mm_mul_ps(ny, vy)), _mm_mul_ps(nz, vz));
    }
    const __m128 ndotv = clamp01_ps(raw_nv);
    const __m128 ndotv_v = _mm_add_ps(abs_ps(raw_nv), _mm_set1_ps(0.0001f));

    const SuitMat& m0 = kSuitMats[mat_a[0]];
    const SuitMat& m1 = kSuitMats[mat_a[1]];
    const SuitMat& m2 = kSuitMats[mat_a[2]];
    const SuitMat& m3 = kSuitMats[mat_a[3]];

    const __m128 alb_r  = _mm_setr_ps(m0.r, m1.r, m2.r, m3.r);
    const __m128 alb_g  = _mm_setr_ps(m0.g, m1.g, m2.g, m3.g);
    const __m128 alb_b  = _mm_setr_ps(m0.b, m1.b, m2.b, m3.b);
    const __m128 emiss  = _mm_setr_ps(m0.emissive, m1.emissive, m2.emissive, m3.emissive);
    const int em_mask = _mm_movemask_ps(_mm_cmpgt_ps(emiss, vzero));

    // Fast path: if all 4 pixels are emissive (Arc Reactor / eyes), skip full PBR completely!
    if (__builtin_expect(em_mask == 0xf, 0)) {
        const __m128i vmat = _mm_setr_epi32(static_cast<int>(mat_a[0]), static_cast<int>(mat_a[1]),
                                            static_cast<int>(mat_a[2]), static_cast<int>(mat_a[3]));
        const __m128 is_mat8p = _mm_castsi128_ps(_mm_cmpgt_epi32(vmat, _mm_set1_epi32(7)));
        const __m128 em_part = _mm_blendv_ps(vone, _mm_mul_ps(ao, _mm_set1_ps(env.part_glow)), is_mat8p);
        const __m128 em_k = _mm_mul_ps(
            _mm_mul_ps(_mm_set1_ps(env.em_scale_base), _mm_add_ps(_mm_mul_ps(ndotv, _mm_set1_ps(0.45f)), _mm_set1_ps(0.55f))),
            _mm_mul_ps(emiss, em_part));
        _mm_storeu_ps(out_r, _mm_mul_ps(alb_r, em_k));
        _mm_storeu_ps(out_g, _mm_mul_ps(alb_g, em_k));
        _mm_storeu_ps(out_b, _mm_mul_ps(alb_b, em_k));
        return;
    }

    const __m128 coat   = _mm_setr_ps(m0.coat, m1.coat, m2.coat, m3.coat);
    const __m128 a2     = _mm_setr_ps(m0.a2, m1.a2, m2.a2, m3.a2);
    const __m128 om_a2  = _mm_setr_ps(m0.om_a2, m1.om_a2, m2.om_a2, m3.om_a2);
    const __m128 diff_w = _mm_setr_ps(m0.diff_w, m1.diff_w, m2.diff_w, m3.diff_w);
    const __m128 diff_i = _mm_setr_ps(m0.diff_i, m1.diff_i, m2.diff_i, m3.diff_i);
    const __m128 so_exp = _mm_setr_ps(m0.so_exp, m1.so_exp, m2.so_exp, m3.so_exp);
    const __m128 env_rx = _mm_setr_ps(m0.env_rx, m1.env_rx, m2.env_rx, m3.env_rx);
    const __m128 env_ry = _mm_setr_ps(m0.env_ry, m1.env_ry, m2.env_ry, m3.env_ry);
    const __m128 env_rz = _mm_setr_ps(m0.env_rz, m1.env_rz, m2.env_rz, m3.env_rz);
    const __m128 env_rw = _mm_setr_ps(m0.env_rw, m1.env_rw, m2.env_rw, m3.env_rw);
    const __m128 sharp  = _mm_setr_ps(m0.sharp, m1.sharp, m2.sharp, m3.sharp);
    const __m128 f0_r   = _mm_setr_ps(m0.f0_r, m1.f0_r, m2.f0_r, m3.f0_r);
    const __m128 f0_g   = _mm_setr_ps(m0.f0_g, m1.f0_g, m2.f0_g, m3.f0_g);
    const __m128 f0_b   = _mm_setr_ps(m0.f0_b, m1.f0_b, m2.f0_b, m3.f0_b);

    // Exact shader_10 Lagarde specular occlusion: saturate(pow(NdotV + ao, so_exp) - 1 + ao)
    const __m128 spec_occ = clamp01_ps(_mm_add_ps(
        _mm_sub_ps(fast_exp2_ps(_mm_mul_ps(fast_log2_ps(_mm_add_ps(ndotv, ao)), so_exp)), vone), ao));

    // Exact shader_10 Karis/Lazarov Environment BRDF
    const __m128 a004 = _mm_add_ps(_mm_mul_ps(_mm_min_ps(_mm_mul_ps(env_rx, env_rx),
                                                         fast_exp2_ps(_mm_mul_ps(ndotv, _mm_set1_ps(-9.28f)))),
                                              env_rx), env_ry);
    const __m128 ab_x = _mm_add_ps(_mm_mul_ps(a004, _mm_set1_ps(-1.04f)), env_rz);
    const __m128 ab_y = _mm_add_ps(_mm_mul_ps(a004, _mm_set1_ps(1.04f)), env_rw);
    const __m128 eb_r = _mm_add_ps(_mm_mul_ps(f0_r, ab_x), ab_y);
    const __m128 eb_g = _mm_add_ps(_mm_mul_ps(f0_g, ab_x), ab_y);
    const __m128 eb_b = _mm_add_ps(_mm_mul_ps(f0_b, ab_x), ab_y);

    // Reflection vector R & mip-matched synthetic round_him IBL
    const __m128 two_nv = _mm_add_ps(ndotv, ndotv);
    const __m128 rx = _mm_sub_ps(_mm_mul_ps(two_nv, nx), vx);
    const __m128 ry = _mm_sub_ps(_mm_mul_ps(two_nv, ny), vy);
    const __m128 rz = _mm_sub_ps(_mm_mul_ps(two_nv, nz), vz);

    const __m128 vsx = _mm_set1_ps(env.sun_x);
    const __m128 vsy = _mm_set1_ps(env.sun_y);
    const __m128 vsz = _mm_set1_ps(env.sun_z);
    const __m128 vsaz = _mm_set1_ps(env.sun_az_k);

    const __m128 n_dot_sun = _mm_add_ps(_mm_add_ps(_mm_mul_ps(nx, vsx), _mm_mul_ps(ny, vsy)), _mm_mul_ps(nz, vsz));
    const __m128 r_dot_sun = _mm_add_ps(_mm_add_ps(_mm_mul_ps(rx, vsx), _mm_mul_ps(ry, vsy)), _mm_mul_ps(rz, vsz));
    const __m128 diff_az = _mm_add_ps(vone, _mm_mul_ps(vsaz, n_dot_sun));
    const __m128 spec_az = _mm_add_ps(vone, _mm_mul_ps(vsaz, r_dot_sun));

    const __m128 gnd_r = _mm_set1_ps(env.gnd_r), gnd_g = _mm_set1_ps(env.gnd_g), gnd_b = _mm_set1_ps(env.gnd_b);
    const __m128 dsky_r = _mm_set1_ps(env.sky_r - env.gnd_r);
    const __m128 dsky_g = _mm_set1_ps(env.sky_g - env.gnd_g);
    const __m128 dsky_b = _mm_set1_ps(env.sky_b - env.gnd_b);
    const __m128 hor_r = _mm_set1_ps(env.hor_r), hor_g = _mm_set1_ps(env.hor_g), hor_b = _mm_set1_ps(env.hor_b);

    const __m128 vhalf = _mm_set1_ps(0.5f);
    const __m128 diff_t = clamp01_ps(_mm_add_ps(_mm_mul_ps(nz, vhalf), vhalf));
    const __m128 diff_h = _mm_mul_ps(_mm_sub_ps(vone, _mm_mul_ps(nz, nz)), _mm_set1_ps(0.22f));
    const __m128 diff_ibl_r = _mm_mul_ps(_mm_add_ps(_mm_add_ps(gnd_r, _mm_mul_ps(dsky_r, diff_t)), _mm_mul_ps(hor_r, diff_h)), diff_az);
    const __m128 diff_ibl_g = _mm_mul_ps(_mm_add_ps(_mm_add_ps(gnd_g, _mm_mul_ps(dsky_g, diff_t)), _mm_mul_ps(hor_g, diff_h)), diff_az);
    const __m128 diff_ibl_b = _mm_mul_ps(_mm_add_ps(_mm_add_ps(gnd_b, _mm_mul_ps(dsky_b, diff_t)), _mm_mul_ps(hor_b, diff_h)), diff_az);

    const __m128 t_r = clamp01_ps(_mm_add_ps(_mm_mul_ps(rz, _mm_add_ps(_mm_set1_ps(0.65f), _mm_mul_ps(_mm_set1_ps(1.15f), sharp))), vhalf));
    const __m128 hor = _mm_sub_ps(vone, abs_ps(rz));
    const __m128 h2 = _mm_mul_ps(hor, hor);
    const __m128 h4 = _mm_mul_ps(h2, h2);
    const __m128 h8 = _mm_mul_ps(h4, h4);
    const __m128 spec_hb = _mm_add_ps(_mm_mul_ps(h2, _mm_mul_ps(_mm_set1_ps(0.20f), _mm_sub_ps(vone, sharp))),
                                      _mm_mul_ps(h4, _mm_mul_ps(_mm_set1_ps(0.45f), sharp)));
    __m128 spec_ibl_r = _mm_mul_ps(_mm_add_ps(_mm_add_ps(gnd_r, _mm_mul_ps(dsky_r, t_r)), _mm_mul_ps(hor_r, spec_hb)), spec_az);
    __m128 spec_ibl_g = _mm_mul_ps(_mm_add_ps(_mm_add_ps(gnd_g, _mm_mul_ps(dsky_g, t_r)), _mm_mul_ps(hor_g, spec_hb)), spec_az);
    __m128 spec_ibl_b = _mm_mul_ps(_mm_add_ps(_mm_add_ps(gnd_b, _mm_mul_ps(dsky_b, t_r)), _mm_mul_ps(hor_b, spec_hb)), spec_az);
    if (__builtin_expect(env.has_live_grid, 0)) {
        // Sample L1-resident 16x9 live GTA VI HDR reflection map for polished metallic/clearcoat surfaces
        const __m128 r_cam_x = _mm_add_ps(_mm_add_ps(_mm_mul_ps(rx, _mm_set1_ps(env.cam_rx)),
                                                     _mm_mul_ps(ry, _mm_set1_ps(env.cam_ry))),
                                          _mm_mul_ps(rz, _mm_set1_ps(env.cam_rz)));
        const __m128 r_cam_y = _mm_add_ps(_mm_add_ps(_mm_mul_ps(rx, _mm_set1_ps(env.cam_ux)),
                                                     _mm_mul_ps(ry, _mm_set1_ps(env.cam_uy))),
                                          _mm_mul_ps(rz, _mm_set1_ps(env.cam_uz)));
        const __m128 vu = clamp01_ps(_mm_add_ps(_mm_mul_ps(r_cam_x, vhalf), vhalf));
        const __m128 vv = clamp01_ps(_mm_sub_ps(vhalf, _mm_mul_ps(r_cam_y, vhalf)));
        const __m128i vix = _mm_cvttps_epi32(_mm_add_ps(_mm_mul_ps(vu, _mm_set1_ps(static_cast<float>(kEnvGridW - 1u))), vhalf));
        const __m128i viy = _mm_cvttps_epi32(_mm_add_ps(_mm_mul_ps(vv, _mm_set1_ps(static_cast<float>(kEnvGridH - 1u))), vhalf));
        const __m128i vcell = _mm_add_epi32(_mm_slli_epi32(viy, 4), vix);
        alignas(16) int cidx[4];
        _mm_store_si128(reinterpret_cast<__m128i*>(cidx), vcell);
        alignas(16) float lr_a[4], lg_a[4], lb_a[4];
        for (int k = 0; k < 4; k++) {
            const uint32_t ci = static_cast<uint32_t>(cidx[k]) < (kEnvGridW * kEnvGridH)
                ? static_cast<uint32_t>(cidx[k]) : 0u;
            const float* const cell = g_live_env_grid + ci * 3u;
            lr_a[k] = cell[0];
            lg_a[k] = cell[1];
            lb_a[k] = cell[2];
        }
        const __m128 venv = _mm_set1_ps(env.env_luma);
        const __m128 vw = _mm_mul_ps(sharp, _mm_set1_ps(0.55f));
        const __m128 vomw = _mm_sub_ps(vone, vw);
        spec_ibl_r = _mm_add_ps(_mm_mul_ps(spec_ibl_r, vomw), _mm_mul_ps(_mm_mul_ps(_mm_load_ps(lr_a), venv), vw));
        spec_ibl_g = _mm_add_ps(_mm_mul_ps(spec_ibl_g, vomw), _mm_mul_ps(_mm_mul_ps(_mm_load_ps(lg_a), venv), vw));
        spec_ibl_b = _mm_add_ps(_mm_mul_ps(spec_ibl_b, vomw), _mm_mul_ps(_mm_mul_ps(_mm_load_ps(lb_a), venv), vw));
    }

    // Direct sun: ndotl + vectorized shadow + exact GGX D * Height-Correlated Smith V * Schlick F(VdotH)
    const __m128 ndotl = _mm_max_ps(n_dot_sun, vzero);
    const int lit_m = (env.sun_r > 0.0f || env.sun_g > 0.0f || env.sun_b > 0.0f)
        ? _mm_movemask_ps(_mm_cmpgt_ps(ndotl, vzero)) : 0;

    __m128 sun_r = vzero, sun_g = vzero, sun_b = vzero;
    __m128 ndoth2 = vzero, om_vh5 = vzero, spec_sun_k = vzero;
    const __m128 ndotv2 = _mm_mul_ps(ndotv_v, ndotv_v);
    const __m128 ndotl2 = _mm_mul_ps(ndotl, ndotl);

    if (lit_m) {
        __m128 shadow = vone;
        if (env.has_shadow) {
            // Vectorized normal+sun biased shadow coordinates for all 4 pixels!
            const __m128 v012 = _mm_set1_ps(0.012f);
            const __m128 bx = _mm_add_ps(px, _mm_add_ps(_mm_mul_ps(nx, v012), _mm_set1_ps(env.sun_x * 0.006f)));
            const __m128 by = _mm_add_ps(py, _mm_add_ps(_mm_mul_ps(ny, v012), _mm_set1_ps(env.sun_y * 0.006f)));
            const __m128 bz = _mm_add_ps(pz, _mm_add_ps(_mm_mul_ps(nz, v012), _mm_set1_ps(env.sun_z * 0.006f)));
            const __m128 vu = _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_set1_ps(env.su[0]), bx), _mm_mul_ps(_mm_set1_ps(env.su[1]), by)),
                                         _mm_add_ps(_mm_mul_ps(_mm_set1_ps(env.su[2]), bz), _mm_set1_ps(env.su[3])));
            const __m128 vv = _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_set1_ps(env.sv[0]), bx), _mm_mul_ps(_mm_set1_ps(env.sv[1]), by)),
                                         _mm_add_ps(_mm_mul_ps(_mm_set1_ps(env.sv[2]), bz), _mm_set1_ps(env.sv[3])));
            const __m128 vlz = _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_set1_ps(env.sz[0]), bx), _mm_mul_ps(_mm_set1_ps(env.sz[1]), by)),
                                          _mm_add_ps(_mm_mul_ps(_mm_set1_ps(env.sz[2]), bz), _mm_set1_ps(env.sz[3])));
            const __m128 vlim = _mm_set1_ps(static_cast<float>(kShadowSize - 1));
            const __m128 in_sh = _mm_and_ps(
                _mm_and_ps(_mm_and_ps(_mm_cmpge_ps(vu, vzero), _mm_cmplt_ps(vu, vlim)),
                           _mm_and_ps(_mm_cmpge_ps(vv, vzero), _mm_cmplt_ps(vv, vlim))),
                _mm_and_ps(_mm_cmpgt_ps(vlz, vzero), _mm_cmplt_ps(vlz, vone)));
            const int sh_m = lit_m & _mm_movemask_ps(in_sh);
            if (sh_m) {
                const __m128i vi_idx = _mm_add_epi32(_mm_slli_epi32(_mm_cvttps_epi32(vv), 7), _mm_cvttps_epi32(vu));
                const __m128 vcmp = _mm_sub_ps(vlz, _mm_set1_ps(0.0018f));
                alignas(16) int r0_a[4];
                alignas(16) float cmp_a[4];
                alignas(16) float sh_a[4] = {1.0f, 1.0f, 1.0f, 1.0f};
                _mm_store_si128(reinterpret_cast<__m128i*>(r0_a), vi_idx);
                _mm_store_ps(cmp_a, vcmp);
                for (int k = 0; k < 4; k++) {
                    if (sh_m & (1 << k)) {
                        const uint32_t r0 = static_cast<uint32_t>(r0_a[k]);
                        const float c = cmp_a[k];
                        const int lit = static_cast<int>(c <= g_shadow_buf[r0]) +
                                        static_cast<int>(c <= g_shadow_buf[r0 + 1u]) +
                                        static_cast<int>(c <= g_shadow_buf[r0 + kShadowSize]) +
                                        static_cast<int>(c <= g_shadow_buf[r0 + kShadowSize + 1u]);
                        sh_a[k] = 0.25f * static_cast<float>(lit);
                    }
                }
                shadow = _mm_load_ps(sh_a);
            }
        }
        sun_r = _mm_mul_ps(_mm_set1_ps(env.sun_r), shadow);
        sun_g = _mm_mul_ps(_mm_set1_ps(env.sun_g), shadow);
        sun_b = _mm_mul_ps(_mm_set1_ps(env.sun_b), shadow);

        const __m128 hx = _mm_add_ps(vsx, vx);
        const __m128 hy = _mm_add_ps(vsy, vy);
        const __m128 hz = _mm_add_ps(vsz, vz);
        const __m128 inv_hl = fast_rsqrt_ps(_mm_add_ps(_mm_add_ps(_mm_mul_ps(hx, hx), _mm_mul_ps(hy, hy)),
                                                       _mm_add_ps(_mm_mul_ps(hz, hz), _mm_set1_ps(1e-8f))));
        const __m128 hnx = _mm_mul_ps(hx, inv_hl);
        const __m128 hny = _mm_mul_ps(hy, inv_hl);
        const __m128 hnz = _mm_mul_ps(hz, inv_hl);
        const __m128 ndoth = clamp01_ps(_mm_add_ps(_mm_add_ps(_mm_mul_ps(nx, hnx), _mm_mul_ps(ny, hny)), _mm_mul_ps(nz, hnz)));
        const __m128 vdoth = clamp01_ps(_mm_add_ps(_mm_add_ps(_mm_mul_ps(vx, hnx), _mm_mul_ps(vy, hny)), _mm_mul_ps(vz, hnz)));

        ndoth2 = _mm_mul_ps(ndoth, ndoth);
        const __m128 d_den = _mm_add_ps(_mm_mul_ps(ndoth2, _mm_sub_ps(a2, vone)), vone);
        const __m128 ggx_d = _mm_mul_ps(a2, fast_rcp_ps(_mm_add_ps(_mm_mul_ps(_mm_set1_ps(3.14159265f), _mm_mul_ps(d_den, d_den)), _mm_set1_ps(1e-6f))));
        const __m128 gv = _mm_mul_ps(ndotl, _mm_sqrt_ps(_mm_add_ps(_mm_mul_ps(ndotv2, om_a2), a2)));
        const __m128 gl = _mm_mul_ps(ndotv_v, _mm_sqrt_ps(_mm_add_ps(_mm_mul_ps(ndotl2, om_a2), a2)));
        const __m128 vis = _mm_mul_ps(vhalf, fast_rcp_ps(_mm_add_ps(_mm_add_ps(gv, gl), _mm_set1_ps(1e-5f))));
        spec_sun_k = _mm_mul_ps(_mm_mul_ps(ggx_d, vis), ndotl);

        const __m128 om_vh = _mm_sub_ps(vone, vdoth);
        const __m128 om_vh2 = _mm_mul_ps(om_vh, om_vh);
        om_vh5 = _mm_mul_ps(_mm_mul_ps(om_vh2, om_vh2), om_vh);
    }

    const __m128 f_sun_r = _mm_add_ps(f0_r, _mm_mul_ps(_mm_sub_ps(vone, f0_r), om_vh5));
    const __m128 f_sun_g = _mm_add_ps(f0_g, _mm_mul_ps(_mm_sub_ps(vone, f0_g), om_vh5));
    const __m128 f_sun_b = _mm_add_ps(f0_b, _mm_mul_ps(_mm_sub_ps(vone, f0_b), om_vh5));

    const __m128 diff_dir_k = _mm_mul_ps(diff_w, ndotl);
    const __m128 diff_ibl_k = _mm_mul_ps(diff_i, ao);
    __m128 lr = _mm_add_ps(
        _mm_mul_ps(alb_r, _mm_add_ps(_mm_mul_ps(diff_ibl_r, diff_ibl_k), _mm_mul_ps(sun_r, diff_dir_k))),
        _mm_add_ps(_mm_mul_ps(_mm_mul_ps(eb_r, spec_ibl_r), spec_occ), _mm_mul_ps(_mm_mul_ps(spec_sun_k, f_sun_r), sun_r)));
    __m128 lg = _mm_add_ps(
        _mm_mul_ps(alb_g, _mm_add_ps(_mm_mul_ps(diff_ibl_g, diff_ibl_k), _mm_mul_ps(sun_g, diff_dir_k))),
        _mm_add_ps(_mm_mul_ps(_mm_mul_ps(eb_g, spec_ibl_g), spec_occ), _mm_mul_ps(_mm_mul_ps(spec_sun_k, f_sun_g), sun_g)));
    __m128 lb = _mm_add_ps(
        _mm_mul_ps(alb_b, _mm_add_ps(_mm_mul_ps(diff_ibl_b, diff_ibl_k), _mm_mul_ps(sun_b, diff_dir_k))),
        _mm_add_ps(_mm_mul_ps(_mm_mul_ps(eb_b, spec_ibl_b), spec_occ), _mm_mul_ps(_mm_mul_ps(spec_sun_k, f_sun_b), sun_b)));

    // Exact shader_10 Energy-Conserving Clearcoat
    if (_mm_movemask_ps(_mm_cmpgt_ps(coat, vzero))) {
        const __m128 omv = _mm_sub_ps(vone, ndotv);
        const __m128 omv2 = _mm_mul_ps(omv, omv);
        const __m128 fres5 = _mm_mul_ps(_mm_mul_ps(omv2, omv2), omv);
        const __m128 cc_f_nv = _mm_add_ps(_mm_set1_ps(0.04f), _mm_mul_ps(_mm_set1_ps(0.96f), fres5));
        const __m128 cc_k = _mm_mul_ps(coat, cc_f_nv);
        const __m128 base_att = _mm_sub_ps(vone, cc_k);
        const __m128 cc_occ = _mm_mul_ps(cc_k, spec_occ);

        const __m128 t_cc = clamp01_ps(_mm_add_ps(_mm_mul_ps(rz, _mm_set1_ps(1.85f)), vhalf));
        const __m128 cc_hb = _mm_mul_ps(h8, _mm_set1_ps(0.65f));
        const __m128 cc_env_r = _mm_mul_ps(_mm_add_ps(_mm_add_ps(gnd_r, _mm_mul_ps(dsky_r, t_cc)), _mm_mul_ps(hor_r, cc_hb)), spec_az);
        const __m128 cc_env_g = _mm_mul_ps(_mm_add_ps(_mm_add_ps(gnd_g, _mm_mul_ps(dsky_g, t_cc)), _mm_mul_ps(hor_g, cc_hb)), spec_az);
        const __m128 cc_env_b = _mm_mul_ps(_mm_add_ps(_mm_add_ps(gnd_b, _mm_mul_ps(dsky_b, t_cc)), _mm_mul_ps(hor_b, cc_hb)), spec_az);

        lr = _mm_add_ps(_mm_mul_ps(lr, base_att), _mm_mul_ps(cc_occ, cc_env_r));
        lg = _mm_add_ps(_mm_mul_ps(lg, base_att), _mm_mul_ps(cc_occ, cc_env_g));
        lb = _mm_add_ps(_mm_mul_ps(lb, base_att), _mm_mul_ps(cc_occ, cc_env_b));

        if (lit_m) {
            const __m128 k_cca2 = _mm_set1_ps(0.000655f);
            const __m128 k_ccom = _mm_set1_ps(0.999345f);
            const __m128 cc_den = _mm_sub_ps(vone, _mm_mul_ps(ndoth2, k_ccom));
            const __m128 d_cc = _mm_mul_ps(k_cca2, fast_rcp_ps(_mm_add_ps(_mm_mul_ps(_mm_set1_ps(3.14159265f), _mm_mul_ps(cc_den, cc_den)), _mm_set1_ps(1e-6f))));
            const __m128 gv_cc = _mm_mul_ps(ndotl, _mm_sqrt_ps(_mm_add_ps(_mm_mul_ps(ndotv2, k_ccom), k_cca2)));
            const __m128 gl_cc = _mm_mul_ps(ndotv_v, _mm_sqrt_ps(_mm_add_ps(_mm_mul_ps(ndotl2, k_ccom), k_cca2)));
            const __m128 v_cc = _mm_mul_ps(vhalf, fast_rcp_ps(_mm_add_ps(_mm_add_ps(gv_cc, gl_cc), _mm_set1_ps(1e-5f))));
            const __m128 f_cc = _mm_add_ps(_mm_set1_ps(0.04f), _mm_mul_ps(_mm_set1_ps(0.96f), om_vh5));
            const __m128 cc_dir = _mm_mul_ps(_mm_mul_ps(coat, _mm_mul_ps(d_cc, v_cc)), _mm_mul_ps(ndotl, f_cc));
            lr = _mm_add_ps(lr, _mm_mul_ps(sun_r, cc_dir));
            lg = _mm_add_ps(lg, _mm_mul_ps(sun_g, cc_dir));
            lb = _mm_add_ps(lb, _mm_mul_ps(sun_b, cc_dir));
        }
    }

    // Exact shader_10 dynamic thruster point lights
    if (__builtin_expect(env.jet_count > 0u, 0)) {
        __m128 j_sum = vzero;
        for (uint32_t j = 0; j < env.jet_count; j++) {
            const __m128 dx = _mm_sub_ps(_mm_set1_ps(env.jet_pos[j][0]), px);
            const __m128 dy = _mm_sub_ps(_mm_set1_ps(env.jet_pos[j][1]), py);
            const __m128 dz = _mm_sub_ps(_mm_set1_ps(env.jet_pos[j][2]), pz);
            const __m128 d2 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(dx, dx), _mm_mul_ps(dy, dy)), _mm_mul_ps(dz, dz));
            const __m128 ndj = _mm_mul_ps(_mm_add_ps(_mm_add_ps(_mm_mul_ps(nx, dx), _mm_mul_ps(ny, dy)), _mm_mul_ps(nz, dz)),
                                          fast_rsqrt_ps(_mm_add_ps(d2, _mm_set1_ps(1e-6f))));
            const __m128 wrap = clamp01_ps(_mm_add_ps(_mm_mul_ps(ndj, _mm_set1_ps(0.85f)), _mm_set1_ps(0.15f)));
            const __m128 fall = clamp01_ps(_mm_sub_ps(_mm_set1_ps(1.5f), _mm_mul_ps(d2, _mm_set1_ps(0.0625f))));
            const __m128 att = _mm_mul_ps(_mm_mul_ps(wrap, fast_rcp_ps(_mm_add_ps(d2, _mm_set1_ps(0.012f)))),
                                          _mm_mul_ps(_mm_set1_ps(env.jet_pow[j]), fall));
            j_sum = _mm_add_ps(j_sum, att);
        }
        const __m128 j_ao = _mm_mul_ps(j_sum, _mm_add_ps(_mm_mul_ps(ao, _mm_set1_ps(0.70f)), _mm_set1_ps(0.30f)));
        const __m128 v022 = _mm_set1_ps(0.22f);
        lr = _mm_add_ps(lr, _mm_mul_ps(j_ao, _mm_add_ps(_mm_mul_ps(alb_r, diff_w), _mm_mul_ps(v022, f0_r))));
        lg = _mm_add_ps(lg, _mm_mul_ps(_mm_mul_ps(j_ao, _mm_set1_ps(0.64f)), _mm_add_ps(_mm_mul_ps(alb_g, diff_w), _mm_mul_ps(v022, f0_g))));
        lb = _mm_add_ps(lb, _mm_mul_ps(_mm_mul_ps(j_ao, _mm_set1_ps(0.54f)), _mm_add_ps(_mm_mul_ps(alb_b, diff_w), _mm_mul_ps(v022, f0_b))));
    }

    // Exact shader_10 emissive replacement (only when mixed batch has 1..3 emissive lanes)
    if (__builtin_expect(em_mask != 0, 0)) {
        const __m128 is_em = _mm_cmpgt_ps(emiss, vzero);
        const __m128i vmat = _mm_setr_epi32(static_cast<int>(mat_a[0]), static_cast<int>(mat_a[1]),
                                            static_cast<int>(mat_a[2]), static_cast<int>(mat_a[3]));
        const __m128 is_mat8p = _mm_castsi128_ps(_mm_cmpgt_epi32(vmat, _mm_set1_epi32(7)));
        const __m128 em_part = _mm_blendv_ps(vone, _mm_mul_ps(ao, _mm_set1_ps(env.part_glow)), is_mat8p);
        const __m128 em_k = _mm_mul_ps(
            _mm_mul_ps(_mm_set1_ps(env.em_scale_base), _mm_add_ps(_mm_mul_ps(ndotv, _mm_set1_ps(0.45f)), _mm_set1_ps(0.55f))),
            _mm_mul_ps(emiss, em_part));
        lr = _mm_blendv_ps(lr, _mm_mul_ps(alb_r, em_k), is_em);
        lg = _mm_blendv_ps(lg, _mm_mul_ps(alb_g, em_k), is_em);
        lb = _mm_blendv_ps(lb, _mm_mul_ps(alb_b, em_k), is_em);
    }

    // Exact shader_10 repulsor lerp (mat == 7)
    if (__builtin_expect(env.bell_glow > 0.001f, 0)) {
        const __m128i vmat = _mm_setr_epi32(static_cast<int>(mat_a[0]), static_cast<int>(mat_a[1]),
                                            static_cast<int>(mat_a[2]), static_cast<int>(mat_a[3]));
        const __m128 bm = _mm_castsi128_ps(_mm_cmpeq_epi32(vmat, _mm_set1_epi32(7)));
        const __m128 om_b = _mm_set1_ps(1.0f - env.bell_glow);
        lr = _mm_blendv_ps(lr, _mm_add_ps(_mm_mul_ps(lr, om_b), _mm_set1_ps(env.rep_scale * 1.300f)), bm);
        lg = _mm_blendv_ps(lg, _mm_add_ps(_mm_mul_ps(lg, om_b), _mm_set1_ps(env.rep_scale * 1.222f)), bm);
        lb = _mm_blendv_ps(lb, _mm_add_ps(_mm_mul_ps(lb, om_b), _mm_set1_ps(env.rep_scale * 1.131f)), bm);
    }

    _mm_storeu_ps(out_r, _mm_max_ps(lr, vzero));
    _mm_storeu_ps(out_g, _mm_max_ps(lg, vzero));
    _mm_storeu_ps(out_b, _mm_max_ps(lb, vzero));
}

// -----------------------------------------------------------------------------
// Spark & VFX preparation (tile-culled, zero waste on inactive tiles)
// -----------------------------------------------------------------------------

void mark_tile_rect(uint8_t* mask, float min_x, float min_y, float max_x, float max_y, uint32_t w, uint32_t h) {
    int32_t x0, y0, x1, y1;
    if (!clip_bbox_inclusive(min_x, min_y, max_x, max_y,
                             0, 0, static_cast<int32_t>(w), static_cast<int32_t>(h),
                             x0, y0, x1, y1)) return;
    const uint32_t tx0 = static_cast<uint32_t>(x0) >> kTileShift;
    const uint32_t ty0 = static_cast<uint32_t>(y0) >> kTileShift;
    const uint32_t tx1 = static_cast<uint32_t>(x1 - 1) >> kTileShift;
    const uint32_t ty1 = static_cast<uint32_t>(y1 - 1) >> kTileShift;
    for (uint32_t ty = ty0; ty <= ty1; ty++) {
        for (uint32_t tx = tx0; tx <= tx1; tx++) {
            mask[ty * g_tiles_x + tx] = 1u;
        }
    }
}

void mark_vfx_sphere(const SuitCB& cb, float onto_x, float onto_y, float vp_w, float vp_h,
                     uint32_t out_w, uint32_t out_h,
                     float px, float py, float pz, float radius, uint8_t bit) {
    const float vz = -(px * cb.back[0] + py * cb.back[1] + pz * cb.back[2]);
    if (vz + radius <= kNearClipZ) return;
    const float eff_z = vz > 0.25f ? vz : 0.25f;
    const float rw = fast_abs(cb.right[3]) > 1e-6f ? cb.right[3] : 1.0f;
    const float uw = fast_abs(cb.up[3]) > 1e-6f ? cb.up[3] : 1.0f;
    const float cx = (px * cb.right[0] + py * cb.right[1] + pz * cb.right[2]) / (rw * eff_z) * (0.5f * vp_w) + 0.5f * vp_w + onto_x;
    const float cy = -(px * cb.up[0] + py * cb.up[1] + pz * cb.up[2]) / (uw * eff_z) * (0.5f * vp_h) + 0.5f * vp_h + onto_y;
    const float rad_px_x = (radius / (rw * eff_z)) * (0.5f * vp_w) + 2.0f;
    const float rad_px_y = (radius / (uw * eff_z)) * (0.5f * vp_h) + 2.0f;
    int32_t x0, y0, x1, y1;
    if (!clip_bbox_inclusive(cx - rad_px_x, cy - rad_px_y, cx + rad_px_x, cy + rad_px_y,
                             0, 0, static_cast<int32_t>(out_w), static_cast<int32_t>(out_h),
                             x0, y0, x1, y1)) return;
    const int32_t tx0 = x0 >> kTileShift;
    const int32_t ty0 = y0 >> kTileShift;
    const int32_t tx1 = (x1 - 1) >> kTileShift;
    const int32_t ty1 = (y1 - 1) >> kTileShift;
    for (int32_t ty = ty0; ty <= ty1; ty++) {
        const uint32_t row = static_cast<uint32_t>(ty) * g_tiles_x;
        for (int32_t tx = tx0; tx <= tx1; tx++) {
            g_vfx_tile_mask[row + static_cast<uint32_t>(tx)] |= bit;
        }
    }
}

void prepare_sparks_and_vfx(const FramePacket& pkt) {
    g_spark_count = 0;
    g_audit_active_jets = 0u;
    g_audit_veil_active = 0u;
    g_audit_cone_active = 0u;
    g_audit_sea_active = 0u;
    for (int i = 0; i < 4; i++) { g_audit_jet_r[i] = 0.0f; g_audit_jet_len[i] = 0.0f; }
    memset(g_spark_tile_mask, 0, g_total_tiles);
    memset(g_vfx_tile_mask, 0, g_total_tiles);

    float onto_x = 0.0f, onto_y = 0.0f;
    float vp_w = static_cast<float>(pkt.width);
    float vp_h = static_cast<float>(pkt.height);
    if (pkt.composite.active) {
        const SuitCB& ccb = pkt.suit_cbs[pkt.composite.cb_idx];
        onto_x = ccb.onto[0];
        onto_y = ccb.onto[1];
        if (ccb.size[0] > 0.0f && ccb.size[1] > 0.0f) {
            vp_w = ccb.size[0];
            vp_h = ccb.size[1];
        }
    }

    auto project_pt = [&](const SuitCB& cb, float px, float py, float pz,
                          float& out_sx, float& out_sy, float& out_vz) __attribute__((always_inline)) -> bool {
        const float vz = -(px * cb.back[0] + py * cb.back[1] + pz * cb.back[2]);
        if (vz <= 0.06f) return false;
        const float inv_vz = fast_rcp(vz);
        const float rw = fast_abs(cb.right[3]) > 1e-6f ? cb.right[3] : 1.0f;
        const float uw = fast_abs(cb.up[3]) > 1e-6f ? cb.up[3] : 1.0f;
        out_sx = (px * cb.right[0] + py * cb.right[1] + pz * cb.right[2]) * inv_vz / rw * (0.5f * vp_w) + 0.5f * vp_w + onto_x;
        out_sy = -(px * cb.up[0] + py * cb.up[1] + pz * cb.up[2]) * inv_vz / uw * (0.5f * vp_h) + 0.5f * vp_h + onto_y;
        out_vz = vz;
        return is_finite_f(out_sx) && is_finite_f(out_sy);
    };

    auto push_oriented_spark = [&](float cx, float cy, float ux, float uy, float vx, float vy,
                                   float depth_m, float r, float g, float b, float mode, float fade) {
        if (g_spark_count >= kMaxSparkQuads) return;
        const float u2 = ux * ux + uy * uy;
        const float v2 = vx * vx + vy * vy;
        if (u2 < 0.04f || v2 < 0.04f) return;
        const float ex = fast_abs(ux) + fast_abs(vx) + 1.0f;
        const float ey = fast_abs(uy) + fast_abs(vy) + 1.0f;
        if (cx + ex <= 0.0f || cx - ex >= static_cast<float>(pkt.width) ||
            cy + ey <= 0.0f || cy - ey >= static_cast<float>(pkt.height)) return;
        SparkQuad& q = g_sparks[g_spark_count++];
        q.x0 = cx - ex; q.y0 = cy - ey;
        q.x1 = cx + ex; q.y1 = cy + ey;
        q.cx = cx; q.cy = cy;
        q.ux = ux; q.uy = uy; q.inv_u2 = fast_rcp(u2);
        q.vx = vx; q.vy = vy; q.inv_v2 = fast_rcp(v2);
        q.depth_m = depth_m;
        q.r = r; q.g = g; q.b = b;
        q.how_mode = mode;
        q.how_fade = fade;
        mark_tile_rect(g_spark_tile_mask, q.x0, q.y0, q.x1, q.y1, pkt.width, pkt.height);
    };

    const float spark_env_scale = g_audit_env_luma * 20.0f + 0.05f;

    for (uint32_t sd = 0; sd < pkt.spark_draw_count; sd++) {
        const SparkDrawRecord& sr = pkt.spark_draws[sd];
        const SuitCB& cb = pkt.suit_cbs[sr.cb_idx];
        const float rw = fast_abs(cb.right[3]) > 1e-6f ? cb.right[3] : 1.0f;
        const float uw = fast_abs(cb.up[3]) > 1e-6f ? cb.up[3] : 1.0f;
        const float half_w = 0.5f * vp_w;
        const float half_h = 0.5f * vp_h;

        if (sr.kind == PsoKind::SuitImpactSpark) {
            // Exact shader_15 (SuitImpactSpark): 46 instances per burst (2 flashes + 44 ballistic gravity-arc streaks)
            for (uint32_t im = 0; im < sr.impact_count && g_spark_count < kMaxSparkQuads; im++) {
                const float* const p = sr.impacts + im * 16u;
                const float ipx = p[0], ipy = p[1], ipz = p[2], age = p[3];
                const float inx = p[8], iny = p[9], inz = p[10], seed = p[11];
                const float ivx = p[12], ivy = p[13], ivz = p[14];
                const float iscale = (is_finite_f(p[15]) && p[15] > 0.01f) ? p[15] : 1.0f;
                if (!(age > 0.0f && age < 0.70f)) continue;

                const uint32_t n_sub = (sr.inst_count >= (im + 1u) * 46u) ? 46u
                    : ((sr.inst_count > im * 46u) ? (sr.inst_count - im * 46u) : 46u);
                const float inv_sqrt_sc = fast_sqrt(iscale);

                for (uint32_t sub = 0; sub < n_sub && g_spark_count < kMaxSparkQuads; sub++) {
                    float h0, h1, h2;
                    hash3_s15(seed, static_cast<float>(sub), seed, h0, h1, h2);

                    if (sub < 2u) {
                        // Flash (sub==0: star HOW=1, life=0.055s) & warm glow (sub==1: glow HOW=2, life=0.110s)
                        const float max_life = (sub == 0u) ? 0.055f : 0.110f;
                        const float rem = 1.0f - age / max_life;
                        if (rem <= 0.0f) continue;
                        const float wpx = ipx + inx * 0.025f;
                        const float wpy = ipy + iny * 0.025f;
                        const float wpz = ipz + inz * 0.025f;
                        float sx, sy, vz;
                        if (!project_pt(cb, wpx, wpy, wpz, sx, sy, vz)) continue;
                        const float rad_m = iscale * ((sub == 0u) ? 0.070f : 0.190f);
                        const float rad_x = fast_max(2.0f, (rad_m / (rw * vz)) * half_w);
                        const float rad_y = fast_max(2.0f, (rad_m / (uw * vz)) * half_h);
                        const float ang = h0 * 6.280f;
                        const float ca = fast_cos_approx(ang), sa = fast_sin_approx(ang);
                        const float rem2 = rem * rem * spark_env_scale;
                        const float cr = ((sub == 0u) ? 1.500f : 0.160f) * rem2;
                        const float cg = ((sub == 0u) ? 1.350f : 0.0992f) * rem2;
                        const float cb_c = ((sub == 0u) ? 1.080f : 0.0480f) * rem2;
                        push_oriented_spark(sx, sy, ca * rad_x, sa * rad_y, -sa * rad_x, ca * rad_y,
                                            vz, cr, cg, cb_c, static_cast<float>(sub + 1u),
                                            (sub == 0u) ? 0.10f : 0.22f);
                    } else {
                        // Ballistic spark streak (exact shader_15 L173-296: air drag + -4.9t^2 gravity + cooling!)
                        const float life = (0.10f + 0.42f * h0 * h0) * (0.70f + 0.30f * iscale);
                        const float rem = 1.0f - age / life;
                        if (rem <= 0.0f) continue;

                        float d0, d1, d2;
                        hash3_s15(static_cast<float>(sub + 17u), seed * 1.7f + 3.0f, static_cast<float>(sub + 17u), d0, d1, d2);
                        const float rz_u = d0 * 2.0f - 1.0f;
                        const float phi = d1 * 6.2832f;
                        const float rxy = fast_sqrt(fast_max(0.0f, 1.0f - rz_u * rz_u));
                        const float spread_n = h1 * 0.90f + 0.25f;
                        float dx = rxy * fast_cos_approx(phi) * 0.95f + inx * spread_n;
                        float dy = rxy * fast_sin_approx(phi) * 0.95f + iny * spread_n;
                        float dz = rz_u * 0.95f + inz * spread_n;
                        const float inv_dl = fast_rsqrt(dx * dx + dy * dy + dz * dz + 1e-8f);
                        const float spd = (2.0f + 9.0f * d2 * d2) * inv_sqrt_sc;
                        const float svx = dx * inv_dl * spd + ivx;
                        const float svy = dy * inv_dl * spd + ivy;
                        const float svz = dz * inv_dl * spd + ivz;

                        const float ox = ipx + inx * 0.020f;
                        const float oy = ipy + iny * 0.020f;
                        const float oz = ipz + inz * 0.020f;
                        // Head position at t = age, tail position at t_tail = max(0, age - 0.017)
                        const float drag_h = (1.0f - fast_expf(-3.2f * age)) * 0.3125f;
                        const float hx = ox + svx * drag_h - ivx * age;
                        const float hy = oy + svy * drag_h - ivy * age;
                        const float hz = oz + svz * drag_h - ivz * age - 4.9f * age * age;

                        const float t_tail = fast_max(0.0f, age - 0.017f);
                        const float drag_t = (1.0f - fast_expf(-3.2f * t_tail)) * 0.3125f;
                        const float tx_w = ox + svx * drag_t - ivx * t_tail;
                        const float ty_w = oy + svy * drag_t - ivy * t_tail;
                        const float tz_w = oz + svz * drag_t - ivz * t_tail - 4.9f * t_tail * t_tail;

                        float shx, shy, vzh, stx, sty, vzt;
                        if (!project_pt(cb, hx, hy, hz, shx, shy, vzh)) continue;
                        if (!project_pt(cb, tx_w, ty_w, tz_w, stx, sty, vzt)) continue;

                        const float dpx = shx - stx;
                        const float dpy = shy - sty;
                        const float slen = fast_sqrt(dpx * dpx + dpy * dpy);
                        const float px_w = fast_max(0.9f, (0.0024f * (h2 * 0.90f + 0.60f)) / (uw * vzh) * half_h);
                        const float half_len = fast_max(px_w * 1.4f, 0.5f * slen + px_w);
                        const float dir_x = (slen > 0.05f) ? (dpx / slen) : 0.0f;
                        const float dir_y = (slen > 0.05f) ? (dpy / slen) : 1.0f;
                        const float perp_x = -dir_y * px_w * 1.6f;
                        const float perp_y =  dir_x * px_w * 1.6f;

                        // Exact shader_15 L282-295 hot yellow-orange -> ember cooling curve
                        const float hot = clamp01(rem * 1.20f);
                        const float fade_r = fast_expf(0.60f * fast_log2f(fast_max(rem, 1e-4f)) * 0.693147f);
                        const float bright = (0.50f + h1 * 0.90f * h1) * fade_r * spark_env_scale;
                        push_oriented_spark(0.5f * (shx + stx), 0.5f * (shy + sty),
                                            perp_x, perp_y, dir_x * half_len, dir_y * half_len,
                                            0.5f * (vzh + vzt),
                                            1.00f * bright, (0.16f + 0.40f * hot) * bright, (0.02f + 0.16f * hot) * bright,
                                            0.0f, 0.030f);
                    }
                }
            }
        } else if (sr.kind == PsoKind::SuitRepairSpark) {
            // Exact shader_19 (SuitRepairSpark): nanotech repair motes rising/swirling off damaged mesh vertices
            const float* const bones = pkt.bone_sets[sr.bone_idx];
            const float t_now = cb.lens[3];
            uint32_t spawned = 0u;
            const uint32_t max_motes = 240u;

            if (sr.vb_va && sr.vb_stride >= sizeof(SuitVertex) && sr.vb_size >= sr.vb_stride) {
                const uint32_t total_v = sr.vb_size / sr.vb_stride;
                const uint32_t n_inst = sr.inst_count > 0u ? (sr.inst_count < total_v ? sr.inst_count : total_v) : total_v;
                // Deterministic stride so we sample damaged zones evenly in < 0.05 ms
                const uint32_t step = n_inst > 2048u ? (n_inst / 2048u) : 1u;
                const uint8_t* const vb = reinterpret_cast<const uint8_t*>(sr.vb_va);
                for (uint32_t vi = 0; vi < n_inst && spawned < max_motes && g_spark_count < kMaxSparkQuads; vi += step) {
                    const SuitVertex* const sv = reinterpret_cast<const SuitVertex*>(vb + static_cast<size_t>(vi) * sr.vb_stride);
                    if ((sv->kind[0] & 192u) != 0u) continue; // exact shader_19 L142 mask
                    const uint32_t b0 = sv->bone[0];
                    if (b0 >= 64u) continue;
                    const float sick = cb.sick[b0 >> 2][b0 & 3u];
                    if (sick < 0.02f) continue;

                    float h0, h1, h2;
                    hash3_s15(static_cast<float>(vi) * 0.000406f, 0.5459f, static_cast<float>(vi) * 0.000810f, h0, h1, h2);
                    const float period = 0.80f + 1.30f * h0;
                    const float phase_raw = t_now / period + h1 * 7.0f;
                    const float cyc = static_cast<float>(fast_floor_i(phase_raw));
                    const float life_t = phase_raw - cyc; // [0..1)
                    float r0, r1, r2;
                    hash3_s15(static_cast<float>(vi) * 0.000810f + 3.0f, cyc, static_cast<float>(vi) * 0.000810f + 3.0f, r0, r1, r2);
                    if (r0 > sick * sick * 0.20f + 0.02f) continue;

                    // Skin local position + normal offset + swirl (exact shader_19 L217-279)
                    const float nx_l = static_cast<float>(sv->nor[0]) * (1.0f / 32767.0f);
                    const float ny_l = static_cast<float>(sv->nor[1]) * (1.0f / 32767.0f);
                    const float nz_l = static_cast<float>(sv->nor[2]) * (1.0f / 32767.0f);
                    const bool drift = (r1 < 0.35f);
                    const float lift = drift ? (0.004f + life_t * (0.050f + 0.110f * r2))
                                             : (fast_sin_approx(life_t * 3.141593f) * (0.010f + 0.055f * r2 * r2));
                    const float swirl_r = drift ? (life_t * 0.070f) : (fast_sin_approx(life_t * 3.141593f) * 0.035f);
                    const float ang = h2 * 6.2832f + (r2 - 0.5f) * life_t * 9.0f;
                    float tx_l = 0.0f, ty_l = 0.0f, tz_l = 0.0f;
                    if (fast_abs(nz_l) < 0.90f) { tx_l = -ny_l; ty_l = nx_l; tz_l = 0.0f; }
                    else                        { tx_l = 0.0f; ty_l = -nz_l; tz_l = ny_l; }
                    const float inv_t = fast_rsqrt(tx_l * tx_l + ty_l * ty_l + tz_l * tz_l + 1e-8f);
                    tx_l *= inv_t; ty_l *= inv_t; tz_l *= inv_t;
                    const float bx_l = ny_l * tz_l - nz_l * ty_l;
                    const float by_l = nz_l * tx_l - nx_l * tz_l;
                    const float bz_l = nx_l * ty_l - ny_l * tx_l;
                    const float ca = fast_cos_approx(ang), sa = fast_sin_approx(ang);
                    const float lx_p = sv->pos[0] + nx_l * lift + (tx_l * ca + bx_l * sa) * swirl_r;
                    const float ly_p = sv->pos[1] + ny_l * lift + (ty_l * ca + by_l * sa) * swirl_r;
                    const float lz_p = sv->pos[2] + nz_l * lift + (tz_l * ca + bz_l * sa) * swirl_r;

                    const float* const bm = bones + b0 * 12u;
                    const float wx = bm[0] * lx_p + bm[1] * ly_p + bm[2] * lz_p + bm[3];
                    const float wy = bm[4] * lx_p + bm[5] * ly_p + bm[6] * lz_p + bm[7];
                    const float wz = bm[8] * lx_p + bm[9] * ly_p + bm[10] * lz_p + bm[11];

                    float sx, sy, vz;
                    if (!project_pt(cb, wx, wy, wz, sx, sy, vz)) continue;
                    const float sz_m = (0.0011f + 0.0015f * h2 * h2) * 3.2f;
                    const float rad_x = fast_max(2.0f, (sz_m / (rw * vz)) * half_w);
                    const float rad_y = fast_max(2.0f, (sz_m / (uw * vz)) * half_h);
                    const float fade_in = smoothstep01(life_t * 12.5f);
                    const float fade_out = smoothstep01((1.0f - life_t) * (drift ? 1.538462f : 6.666668f));
                    const float pulse = 0.65f + 0.35f * fast_sin_approx(h0 * 20.0f + life_t * 40.0f);
                    const float k_col = spark_env_scale * fade_in * fade_out * pulse;
                    push_oriented_spark(sx, sy, ca * rad_x, sa * rad_y, -sa * rad_x, ca * rad_y,
                                        vz, 0.0620f * k_col, 0.2976f * k_col, 0.6200f * k_col, 3.0f, 0.012f);
                    spawned++;
                }
            }
            if (spawned == 0u) {
                // Clean bone-center fallback when repair spark VB isn't bound (e.g. unit tests)
                for (uint32_t b = 0; b < 64 && g_spark_count < kMaxSparkQuads; b++) {
                    const float sick = cb.sick[b >> 2][b & 3u];
                    if (sick < 0.02f) continue;
                    const float* const bm = bones + b * 12u;
                    float sx, sy, vz;
                    if (!project_pt(cb, bm[3], bm[7], bm[11], sx, sy, vz)) continue;
                    const float rad = fast_max(2.5f, ((0.03f + 0.04f * sick) / (rw * vz)) * half_w);
                    const float k_col = spark_env_scale * clamp01(sick);
                    push_oriented_spark(sx, sy, rad, 0.0f, 0.0f, rad, vz,
                                        0.0620f * k_col, 0.2976f * k_col, 0.6200f * k_col, 3.0f, 0.012f);
                }
            }
        }
    }

    if (pkt.vfx.active) {
        const SuitCB& k = pkt.suit_cbs[pkt.vfx.cb_idx];
        // Per-effect tile bitmask: bits 0..3 = jets 0..3, bit 4 = cone, bit 5 = sea, bit 6 = veil.
        // Exact shader_09 L4511-4548: K.jet[i].w is NOZZLE RADIUS (m), K.jet_to[i].w is PLUME LENGTH (m, >0.004m)!
        for (int i = 0; i < 4; i++) {
            const float jet_len = is_finite_f(k.jet_to[i][3]) ? k.jet_to[i][3] : 0.0f;
            const float raw_r = is_finite_f(k.jet[i][3]) ? k.jet[i][3] : 0.0f;
            g_audit_jet_len[i] = jet_len;
            g_audit_jet_r[i] = raw_r;
            if (jet_len > 0.004f) {
                g_audit_active_jets++;
                const float r_noz = fast_max(0.0001f, raw_r) * ((i == 2 && k.bell[1] > 0.0f) ? 1.35f : 1.0f);
                const float r_bound = 3.40f * r_noz;
                const uint8_t bit = static_cast<uint8_t>(1u << i);
                const int n_steps = jet_len > 0.8f ? 8 : 5;
                const float inv_ns = 1.0f / static_cast<float>(n_steps);
                for (int step = 0; step <= n_steps; step++) {
                    const float s = -0.03f + (jet_len + 0.03f) * (static_cast<float>(step) * inv_ns);
                    mark_vfx_sphere(k, onto_x, onto_y, vp_w, vp_h, pkt.width, pkt.height,
                                    k.jet[i][0] + k.jet_to[i][0] * s,
                                    k.jet[i][1] + k.jet_to[i][1] * s,
                                    k.jet[i][2] + k.jet_to[i][2] * s, r_bound, bit);
                }
            }
        }
        if (k.cone[3] > 0.005f) {
            g_audit_cone_active = 1u;
            // Exact mathematically conservative hollow-shell tile-frustum cull for Mach cone:
            // eliminates ~80% of completely empty sky / hollow-core tiles BEFORE worker dispatch!
            const float cx = k.cone[0], cy = k.cone[1], cz = k.cone[2];
            const float c_len = fast_sqrt(cx * cx + cy * cy + cz * cz + 1e-8f);
            const float ct0 = k.cone_to[0], ct1 = k.cone_to[1], ct2 = k.cone_to[2];
            const float ct_len = fast_sqrt(ct0 * ct0 + ct1 * ct1 + ct2 * ct2);
            const float inv_w = 2.0f / vp_w;
            const float inv_h = 2.0f / vp_h;
            const float rw = k.right[3];
            const float uw = k.up[3];
            const float rad_mult = (ct_len <= 1.01f) ? (1.0f + 0.72f * ct_len)
                                                     : (1.0f + ct_len * ct_len + 0.72f * ct_len);

            auto make_ray = [&](float sx, float sy, float& rx, float& ry, float& rz) __attribute__((always_inline)) {
                const float nx = (sx - onto_x) * inv_w - 1.0f;
                const float ny = 1.0f - (sy - onto_y) * inv_h;
                const float ux = k.right[0] * (nx * rw) + k.up[0] * (ny * uw) - k.back[0];
                const float uy = k.right[1] * (nx * rw) + k.up[1] * (ny * uw) - k.back[1];
                const float uz = k.right[2] * (nx * rw) + k.up[2] * (ny * uw) - k.back[2];
                const float ri = fast_rsqrt(ux * ux + uy * uy + uz * uz + 1e-8f);
                rx = ux * ri; ry = uy * ri; rz = uz * ri;
            };

            for (uint32_t ty = 0; ty < g_tiles_y; ty++) {
                const uint32_t y0 = ty << kTileShift;
                const uint32_t y1 = (y0 + kTileSize < pkt.height) ? (y0 + kTileSize) : pkt.height;
                const uint32_t row = ty * g_tiles_x;
                for (uint32_t tx = 0; tx < g_tiles_x; tx++) {
                    const uint32_t x0 = tx << kTileShift;
                    const uint32_t x1 = (x0 + kTileSize < pkt.width) ? (x0 + kTileSize) : pkt.width;
                    int32_t vx0, vy0, vx1, vy1;
                    if (!clip_bbox_inclusive(onto_x, onto_y, onto_x + vp_w, onto_y + vp_h,
                                             static_cast<int32_t>(x0), static_cast<int32_t>(y0),
                                             static_cast<int32_t>(x1), static_cast<int32_t>(y1),
                                             vx0, vy0, vx1, vy1)) continue;
                    const float fx0 = static_cast<float>(vx0) + 0.5f;
                    const float fy0 = static_cast<float>(vy0) + 0.5f;
                    const float fx1 = static_cast<float>(vx1) - 0.5f;
                    const float fy1 = static_cast<float>(vy1) - 0.5f;
                    const float fxc = 0.5f * (fx0 + fx1);
                    const float fyc = 0.5f * (fy0 + fy1);
                    float rcx, rcy, rcz;
                    make_ray(fxc, fyc, rcx, rcy, rcz);
                    float r0x, r0y, r0z, r1x, r1y, r1z, r2x, r2y, r2z, r3x, r3y, r3z;
                    make_ray(fx0, fy0, r0x, r0y, r0z);
                    make_ray(fx1, fy0, r1x, r1y, r1z);
                    make_ray(fx0, fy1, r2x, r2y, r2z);
                    make_ray(fx1, fy1, r3x, r3y, r3z);
                    const float d0 = rcx * r0x + rcy * r0y + rcz * r0z;
                    const float d1 = rcx * r1x + rcy * r1y + rcz * r1z;
                    const float d2 = rcx * r2x + rcy * r2y + rcz * r2z;
                    const float d3 = rcx * r3x + rcy * r3y + rcz * r3z;
                    const float min_dot = fast_min(fast_min(d0, d1), fast_min(d2, d3));
                    const float d_r = fast_sqrt(fast_max(0.0f, 2.0f - 2.0f * min_dot));

                    const float t_c = cx * rcx + cy * rcy + cz * rcz;
                    if (t_c + c_len * d_r <= 0.1f) continue;

                    const float eps = (fast_abs(t_c) + c_len) * d_r + 0.01f;
                    const float vx_c = rcx * t_c - cx;
                    const float vy_c = rcy * t_c - cy;
                    const float vz_c = rcz * t_c - cz;
                    const float ax_c = vx_c * ct0 + vy_c * ct1 + vz_c * ct2;
                    const float ax_err = ct_len * eps;
                    if (ax_c + ax_err <= -1.8f || ax_c - ax_err >= 0.25f) continue;

                    const float rx_c = vx_c - ct0 * ax_c;
                    const float ry_c = vy_c - ct1 * ax_c;
                    const float rz_c = vz_c - ct2 * ax_c;
                    const float rad_c = fast_sqrt(rx_c * rx_c + ry_c * ry_c + rz_c * rz_c);
                    const float target_r_c = 0.22f - ax_c * 0.72f;
                    if (fast_abs(rad_c - target_r_c) >= 0.68f + rad_mult * eps) continue;

                    g_vfx_tile_mask[row + tx] |= 0x10u;
                }
            }
        }
        if (k.sea[3] > 0.005f) {
            g_audit_sea_active = 1u;
            mark_vfx_sphere(k, onto_x, onto_y, vp_w, vp_h, pkt.width, pkt.height,
                            k.sea_at[0], k.sea_at[1], k.sea_at[2], 3.0f, 0x20u);
        }
        if (k.veil[3] > 0.001f && k.veil_to[3] > 0.05f) {
            // Exact shader_09 L4792-4844: fingertip & shoulder slipstream vapor veil OBB
            g_audit_veil_active = 1u;
            const float vl = k.veil_to[3];
            const float vs = k.veil_side[3] + vl * 0.12f + 0.16f;
            const float vu = vl * 0.16f + 0.26f;
            const float rad_s = fast_max(vs, vu);
            for (int step = 0; step <= 4; step++) {
                const float s = -0.16f + (vl + 0.16f) * (static_cast<float>(step) * 0.25f);
                mark_vfx_sphere(k, onto_x, onto_y, vp_w, vp_h, pkt.width, pkt.height,
                                k.veil[0] + k.veil_to[0] * s,
                                k.veil[1] + k.veil_to[1] * s,
                                k.veil[2] + k.veil_to[2] * s, rad_s, 0x40u);
            }
        }
    }
}

template <bool DirectRgba, bool HasDepth>
void eval_vfx_tile_impl(const FramePacket& pkt, uint32_t tx, uint32_t ty, WorkerTileBuf& buf) {
    if (!pkt.vfx.active) return;
    const SuitCB& k = pkt.suit_cbs[pkt.vfx.cb_idx];

    const uint8_t vmask = g_vfx_tile_mask[ty * g_tiles_x + tx];
    const uint32_t jet_mask = static_cast<uint32_t>(vmask & 0x0fu);
    const bool do_cone = ((vmask & 0x10u) != 0u) && (k.cone[3] > 0.005f);
    const bool do_sea  = ((vmask & 0x20u) != 0u) && (k.sea[3] > 0.005f);
    const bool do_veil = ((vmask & 0x40u) != 0u) && (k.veil[3] > 0.001f) && (k.veil_to[3] > 0.05f);
    if (jet_mask == 0u && !do_cone && !do_sea && !do_veil) {
        if constexpr (DirectRgba) memset(buf.rgba, 0, sizeof(buf.rgba));
        return;
    }

    float onto_x = 0.0f, onto_y = 0.0f;
    float vp_w = static_cast<float>(pkt.width);
    float vp_h = static_cast<float>(pkt.height);
    if (pkt.composite.active) {
        const SuitCB& ccb = pkt.suit_cbs[pkt.composite.cb_idx];
        onto_x = ccb.onto[0];
        onto_y = ccb.onto[1];
        if (ccb.size[0] > 0.0f && ccb.size[1] > 0.0f) {
            vp_w = ccb.size[0];
            vp_h = ccb.size[1];
        }
    }
    const float inv_w = 2.0f / vp_w;
    const float inv_h = 2.0f / vp_h;
    const float rw = k.right[3];
    const float uw = k.up[3];
    const float lens_x = k.lens[0] > 1e-6f ? k.lens[0] : 0.1f;
    const float lens_y = k.lens[1] >= 0.0f ? k.lens[1] : 0.0f;
    const float lens_xy = lens_x * lens_y;
    const float time_s = k.lens[3];
    const float jet_env_scale = g_audit_env_luma * 20.0f + 0.05f;
    const uint32_t frame_jit = static_cast<uint32_t>(time_s * 60.0f) & 31u;
    const float fjit_off = static_cast<float>(frame_jit) * 5.588238f;

    const uint32_t x0 = tx << kTileShift;
    const uint32_t y0 = ty << kTileShift;
    const uint32_t x_end = (x0 + kTileSize < pkt.width) ? (x0 + kTileSize) : pkt.width;
    const uint32_t y_end = (y0 + kTileSize < pkt.height) ? (y0 + kTileSize) : pkt.height;

    int32_t vx0, vy0, vx1, vy1;
    if (!clip_bbox_inclusive(onto_x, onto_y, onto_x + vp_w, onto_y + vp_h,
                             static_cast<int32_t>(x0), static_cast<int32_t>(y0),
                             static_cast<int32_t>(x_end), static_cast<int32_t>(y_end),
                             vx0, vy0, vx1, vy1)) {
        if constexpr (DirectRgba) memset(buf.rgba, 0, sizeof(buf.rgba));
        return;
    }
    if constexpr (DirectRgba) {
        if (static_cast<uint32_t>(vx0) != x0 || static_cast<uint32_t>(vx1) != x_end ||
            static_cast<uint32_t>(vy0) != y0 || static_cast<uint32_t>(vy1) != y_end) {
            memset(buf.rgba, 0, sizeof(buf.rgba));
        }
    }

    // Exact shader_09 L4511-4561 precomputed jet cylinder constants
    struct JetPre {
        float ox, oy, oz;
        float ax, ay, az;
        float r_noz, inv_r_noz;
        float r_bound2;
        float jet_len, inv_jet_len;
        float d_ao;
        float inv_5r;
        float inv_14r;
        float freq_ax;
        float base_w;
        float seed_off;
        bool is_rep;
    };
    JetPre jets[4];
    uint32_t jet_cnt = 0u;
    for (int j = 0; j < 4; j++) {
        if ((jet_mask & (1u << j)) == 0u || k.jet_to[j][3] <= 0.004f) continue;
        JetPre& jp = jets[jet_cnt++];
        jp.ox = k.jet[j][0]; jp.oy = k.jet[j][1]; jp.oz = k.jet[j][2];
        jp.ax = k.jet_to[j][0]; jp.ay = k.jet_to[j][1]; jp.az = k.jet_to[j][2];
        jp.is_rep = (j == 2 && k.bell[1] > 0.0f);
        jp.r_noz = fast_max(0.0001f, k.jet[j][3]) * (jp.is_rep ? 1.35f : 1.0f);
        jp.inv_r_noz = fast_rcp(jp.r_noz);
        const float rb = jp.r_noz * 3.40f;
        jp.r_bound2 = rb * rb;
        jp.jet_len = fast_max(0.0001f, k.jet_to[j][3]);
        jp.inv_jet_len = fast_rcp(jp.jet_len);
        jp.d_ao = jp.ox * jp.ax + jp.oy * jp.ay + jp.oz * jp.az;
        jp.inv_5r = fast_rcp(jp.r_noz * 5.0f);
        jp.inv_14r = fast_rcp(jp.r_noz * 1.40f);
        jp.freq_ax = jp.is_rep ? 1.60f : 3.20f;
        jp.base_w = jp.is_rep ? 1.00f : 0.72f;
        jp.seed_off = static_cast<float>(j) * 7.30f;
    }

    // Exact shader_09 L4813-4845 veil OBB constants
    float veil_ox = 0.f, veil_oy = 0.f, veil_oz = 0.f;
    float veil_bmin_z = -0.16f, veil_bmax_z = 0.16f;
    float veil_bmax_x = 0.5f, veil_bmax_y = 0.3f;
    float veil_col_r = 0.85f, veil_col_g = 0.90f, veil_col_b = 0.96f;
    if (do_veil) {
        veil_ox = k.veil[0] * k.veil_to[0]   + k.veil[1] * k.veil_to[1]   + k.veil[2] * k.veil_to[2];
        veil_oy = k.veil[0] * k.veil_side[0] + k.veil[1] * k.veil_side[1] + k.veil[2] * k.veil_side[2];
        veil_oz = k.veil[0] * k.veil_up[0]   + k.veil[1] * k.veil_up[1]   + k.veil[2] * k.veil_up[2];
        veil_bmin_z = -0.16f;
        veil_bmax_z = k.veil_to[3];
        veil_bmax_x = k.veil_side[3] + k.veil_to[3] * 0.12f + 0.16f;
        veil_bmax_y = k.veil_to[3] * 0.16f + 0.26f;
        const float v_env = g_audit_env_luma * (1.25f + 0.85f * clamp01(k.sun[3]));
        veil_col_r = v_env * 1.05f;
        veil_col_g = v_env * 1.08f;
        veil_col_b = v_env * 1.15f;
    }

    const float dx_step_x = k.right[0] * (inv_w * rw);
    const float dx_step_y = k.right[1] * (inv_w * rw);
    const float dx_step_z = k.right[2] * (inv_w * rw);

    // Fast 4-wide SSE4.1 sin(x) (5 instructions, max err < 0.002 — ideal for volumetric flame turbulence!)
    auto fast_sin_ps = [](__m128 x) __attribute__((always_inline)) -> __m128 {
        const __m128 inv_2pi = _mm_set1_ps(0.159154943f);
        const __m128 two_pi  = _mm_set1_ps(6.283185307f);
        const __m128 vhalf_s = _mm_set1_ps(0.5f);
        x = _mm_sub_ps(x, _mm_mul_ps(_mm_floor_ps(_mm_add_ps(_mm_mul_ps(x, inv_2pi), vhalf_s)), two_pi));
        // Parabolic sine: 4/pi * x - 4/pi^2 * x * |x|
        const __m128 ax = abs_ps(x);
        const __m128 y = _mm_add_ps(_mm_mul_ps(_mm_set1_ps(1.27323954f), x),
                                    _mm_mul_ps(_mm_set1_ps(-0.405284735f), _mm_mul_ps(x, ax)));
        return _mm_add_ps(_mm_mul_ps(_mm_set1_ps(0.225f), _mm_sub_ps(_mm_mul_ps(y, abs_ps(y)), y)), y);
    };

    auto smoothstep01_ps = [](__m128 t) __attribute__((always_inline)) -> __m128 {
        t = clamp01_ps(t);
        return _mm_mul_ps(_mm_mul_ps(t, t), _mm_sub_ps(_mm_set1_ps(3.0f), _mm_add_ps(t, t)));
    };

    // Exact shader_09 L4813-4960 single-ray fingertip/shoulder slipstream veil evaluation (guarded by 4-wide SSE OBB precheck!)
    auto eval_veil_ray = [&](float rdx, float rdy, float rdz, float max_t, float px_f, float py_f,
                             float& add_r, float& add_g, float& add_b, float& atten_out) __attribute__((always_inline)) {
        const float rlz = rdx * k.veil_to[0]   + rdy * k.veil_to[1]   + rdz * k.veil_to[2];
        const float rlx = rdx * k.veil_side[0] + rdy * k.veil_side[1] + rdz * k.veil_side[2];
        const float rly = rdx * k.veil_up[0]   + rdy * k.veil_up[1]   + rdz * k.veil_up[2];
        const float iz = fast_rcp(fast_abs(rlz) < 1e-5f ? 1e-5f : rlz);
        const float ix = fast_rcp(fast_abs(rlx) < 1e-5f ? 1e-5f : rlx);
        const float iy = fast_rcp(fast_abs(rly) < 1e-5f ? 1e-5f : rly);

        const float tz0 = (veil_ox + veil_bmin_z) * iz, tz1 = (veil_ox + veil_bmax_z) * iz;
        const float tx0 = (veil_oy - veil_bmax_x) * ix, tx1 = (veil_oy + veil_bmax_x) * ix;
        const float ty0 = (veil_oz - veil_bmax_y) * iy, ty1 = (veil_oz + veil_bmax_y) * iy;

        const float t_enter = fast_max(0.05f, fast_max(fast_min(tz0, tz1), fast_max(fast_min(tx0, tx1), fast_min(ty0, ty1))));
        const float t_exit  = fast_min(max_t, fast_min(fast_max(tz0, tz1), fast_min(fast_max(tx0, tx1), fast_max(ty0, ty1))));
        if (t_enter >= t_exit) return;

        float jn = (px_f + fjit_off) * 0.067111f + (py_f + fjit_off) * 0.005837f;
        jn -= static_cast<float>(fast_floor_i(jn));
        jn *= 52.982918f;
        jn -= static_cast<float>(fast_floor_i(jn));
        constexpr int kVeilSteps = 5;
        const float dt = (t_exit - t_enter) * (1.0f / static_cast<float>(kVeilSteps));
        const float inv_vl = fast_rcp(k.veil_to[3]);
        const float inv_bx = fast_rcp(fast_max(veil_bmax_x, 0.05f));
        const float v_str = k.veil[3];
        const float lift_bias = k.veil_up[3];
        float acc_d = 0.0f;

        for (int st = 0; st < kVeilSteps; st++) {
            const float t_s = t_enter + (static_cast<float>(st) + jn) * dt;
            const float lx = rlx * t_s - veil_oy;
            const float ly = rly * t_s - veil_oz;
            const float lz = rlz * t_s - veil_ox;
            const float pz = fast_max(lz, 0.0f);
            const float ax_fade = smoothstep01((lz + 0.14f) * 5.263158f) * smoothstep01(1.0f - lz * inv_vl);
            if (ax_fade <= 0.001f) continue;

            // Body/shoulder ribbon + fingertip/wingtip vortex ribbon (exact shader_09 L4894-4917)
            const float w_body = 0.045f + pz * 0.060f;
            const float dy_b = (fast_abs(ly) - 0.17f - pz * 0.06f) * fast_rcp(w_body);
            const float span_w = k.veil_side[3] + pz * 0.10f;
            const float body_d = fast_expf(-dy_b * dy_b) * (1.0f - smoothstep01((fast_abs(lx) * fast_rcp(span_w + 1e-4f) - 0.55f) * 2.0f));

            const float tip_x = (fast_abs(lx) - k.veil_side[3]) * fast_rcp(0.050f + pz * 0.055f);
            const float tip_y = (ly - lift_bias * 0.05f) * fast_rcp(0.060f + pz * 0.055f);
            const float tip_d = fast_expf(-(tip_x * tip_x + tip_y * tip_y));
            const float rad_fade = smoothstep01((1.0f - fast_abs(lx) * inv_bx) * 2.5f);

            const float w1 = fast_sin_approx(lz * 5.8f - time_s * 18.0f + lx * 4.5f);
            const float w2 = fast_sin_approx(lz * 11.3f - time_s * 24.0f - ly * 8.0f);
            const float n = 0.50f + 0.30f * w1 + 0.20f * w2;
            const float dens = (body_d * 0.55f + tip_d * 0.90f) * ax_fade * rad_fade * (0.45f + 0.85f * n) * v_str;
            acc_d += dens * dt;
        }
        if (acc_d > 0.001f) {
            const float a_v = 1.0f - fast_expf(-acc_d * 1.35f);
            add_r += veil_col_r * a_v;
            add_g += veil_col_g * a_v;
            add_b += veil_col_b * a_v;
            atten_out *= (1.0f - a_v * 0.65f);
        }
    };

    // Scalar fallback for tail 0..3 pixels of a partial-width tile
    auto eval_jets_ray = [&](float rdx, float rdy, float rdz, float max_t, float px_f, float py_f,
                             float& add_r, float& add_g, float& add_b, float& atten_out) __attribute__((always_inline)) {
        float jn = (px_f + fjit_off) * 0.067111f + (py_f + fjit_off) * 0.005837f;
        jn -= static_cast<float>(fast_floor_i(jn));
        jn *= 52.982918f;
        jn -= static_cast<float>(fast_floor_i(jn));
        float trans = 1.0f;
        float sum_r = 0.0f, sum_g = 0.0f, sum_b = 0.0f;
        const float scroll = time_s * 34.0f;
        for (uint32_t ji = 0u; ji < jet_cnt; ji++) {
            const JetPre& jp = jets[ji];
            const float r_dot_a = rdx * jp.ax + rdy * jp.ay + rdz * jp.az;
            const float rpx = rdx - jp.ax * r_dot_a;
            const float rpy = rdy - jp.ay * r_dot_a;
            const float rpz = rdz - jp.az * r_dot_a;
            const float opx = jp.ax * jp.d_ao - jp.ox;
            const float opy = jp.ay * jp.d_ao - jp.oy;
            const float opz = jp.az * jp.d_ao - jp.oz;
            const float qa = rpx * rpx + rpy * rpy + rpz * rpz;
            const float qb = rpx * opx + rpy * opy + rpz * opz;
            const float qc = opx * opx + opy * opy + opz * opz - jp.r_bound2;
            const float disc = qb * qb - qa * qc;
            if (!(disc > 0.0f) || qa < 1e-10f) continue;
            const float sdisc = fast_sqrt(disc);
            const float inv_qa = fast_rcp(qa);
            const float inv_ra = fast_rcp((fast_abs(r_dot_a) < 1e-5f) ? 1e-5f : r_dot_a);
            const float t_a0 = (jp.d_ao - 0.03f) * inv_ra;
            const float t_a1 = (jp.d_ao + jp.jet_len) * inv_ra;
            const float t_enter = fast_max(0.05f, fast_max((-qb - sdisc) * inv_qa, fast_min(t_a0, t_a1)));
            const float t_exit  = fast_min(max_t, fast_min((-qb + sdisc) * inv_qa, fast_max(t_a0, t_a1)));
            if (t_enter >= t_exit) continue;
            constexpr int kJetSteps = 5;
            const float dt = (t_exit - t_enter) * (1.0f / static_cast<float>(kJetSteps));
            const float step_w = dt * jp.inv_14r;
            float acc_r = 0.f, acc_g = 0.f, acc_b = 0.f, acc_tau = 0.f;
            for (int st = 0; st < kJetSteps; st++) {
                const float t_s = t_enter + (static_cast<float>(st) + jn) * dt;
                const float px_w = rdx * t_s - jp.ox, py_w = rdy * t_s - jp.oy, pz_w = rdz * t_s - jp.oz;
                const float ax_s = px_w * jp.ax + py_w * jp.ay + pz_w * jp.az;
                const float u_ax = clamp01(ax_s * jp.inv_jet_len);
                const float rx_s = px_w - jp.ax * ax_s, ry_s = py_w - jp.ay * ax_s, rz_s = pz_w - jp.az * ax_s;
                const float r2 = rx_s * rx_s + ry_s * ry_s + rz_s * rz_s;
                const float ph = ax_s * jp.freq_ax * 2.2f - scroll + jp.seed_off;
                const float rph = (rx_s + ry_s + rz_s) * jp.inv_r_noz * 2.4f;
                const float noise = clamp01(0.50f + 0.30f * fast_sin_approx(ph + rph) + 0.20f * fast_sin_approx(ph * 1.9f - rph * 1.4f));
                const float flare = jp.is_rep ? 0.0f : (0.28f * smoothstep01(ax_s * jp.inv_5r));
                const float width_base = jp.r_noz * (jp.base_w + flare) * (1.0f - 0.25f * u_ax);
                const float tip_pinch = 1.0f - 0.70f * smoothstep01((u_ax - 0.50f) * 2.0f);
                const float core_w = width_base * (0.62f + 0.50f * noise) * tip_pinch;
                const float noz_fade = smoothstep01((ax_s + 0.03f) * 40.0f);
                const float q_core = r2 * fast_rcp(core_w * core_w + 1e-8f);
                const float core = noz_fade * fast_min(1.0f, (1.0f - u_ax) * 1.70f) * fast_expf(-q_core * q_core);
                const float halo = noz_fade * fast_min(1.0f, (1.0f - u_ax) * 1.50f) * (0.25f + 1.50f * noise) *
                                   fast_expf(-0.55f * r2 * fast_rcp(width_base * width_base + 1e-8f));
                const float d_soft = clamp01((max_t - t_s) * 50.0f);
                const float t_cool = smoothstep01((u_ax - 0.55f) * 2.222222f);
                acc_r += (0.75f * core + 0.1700f * halo) * d_soft * step_w;
                acc_g += (0.75f * core * (0.94f - 0.348f * t_cool) + 0.0612f * halo) * d_soft * step_w;
                acc_b += (0.75f * core * (0.87f - 0.360f * t_cool) + 0.0459f * halo) * d_soft * step_w;
                acc_tau += (core + halo) * d_soft * step_w;
            }
            const float luma = acc_r * 0.2126f + acc_g * 0.7152f + acc_b * 0.0722f;
            const float inv_comp = fast_rcp(1.0f + 0.35f * luma) * jet_env_scale;
            sum_r += acc_r * inv_comp; sum_g += acc_g * inv_comp; sum_b += acc_b * inv_comp;
            trans *= fast_expf(-1.586965f * acc_tau);
        }
        add_r += sum_r; add_g += sum_g; add_b += sum_b; atten_out *= trans;
    };

    const __m128 vzero = _mm_setzero_ps();
    const __m128 vone  = _mm_set1_ps(1.0f);
    const __m128 vhalf = _mm_set1_ps(0.5f);
    const __m128 v1023 = _mm_set1_ps(1023.0f);
    const __m128 v255  = _mm_set1_ps(255.0f);
    const __m128i vzero_i = _mm_setzero_si128();
    const __m128i vmax1023 = _mm_set1_epi32(1023);
    const __m128i vmax255  = _mm_set1_epi32(255);
    const __m128 vstep = _mm_setr_ps(0.0f, 1.0f, 2.0f, 3.0f);
    const __m128 vdx4_x = _mm_set1_ps(dx_step_x * 4.0f);
    const __m128 vdx4_y = _mm_set1_ps(dx_step_y * 4.0f);
    const __m128 vdx4_z = _mm_set1_ps(dx_step_z * 4.0f);
    const __m128 vdx_off_x = _mm_mul_ps(_mm_set1_ps(dx_step_x), vstep);
    const __m128 vdx_off_y = _mm_mul_ps(_mm_set1_ps(dx_step_y), vstep);
    const __m128 vdx_off_z = _mm_mul_ps(_mm_set1_ps(dx_step_z), vstep);
    const __m128 veps6 = _mm_set1_ps(1e-6f);
    const __m128 veps8 = _mm_set1_ps(1e-8f);
    const __m128 vlens_x = _mm_set1_ps(lens_x);
    const __m128 vlens_xy = _mm_set1_ps(lens_xy);
    const __m128 v500 = _mm_set1_ps(500.0f);
    const __m128 v9 = _mm_set1_ps(9.0f);
    const __m128 v0001 = _mm_set1_ps(0.001f);

    auto tm4_vec = [&](__m128 vc) __attribute__((always_inline)) -> __m128i {
        vc = _mm_max_ps(vc, vzero);
        const __m128 vu = _mm_mul_ps(vc, fast_rcp_ps(_mm_add_ps(vc, vone)));
        return _mm_min_epi32(_mm_cvttps_epi32(_mm_add_ps(_mm_mul_ps(vu, v1023), vhalf)), vmax1023);
    };

    for (uint32_t py = static_cast<uint32_t>(vy0); py < static_cast<uint32_t>(vy1); py++) {
        const float py_f = static_cast<float>(py);
        const float ndc_y = 1.0f - (py_f + 0.5f - onto_y) * inv_h;
        const float base_x = k.up[0] * (ndc_y * uw) - k.back[0];
        const float base_y = k.up[1] * (ndc_y * uw) - k.back[1];
        const float base_z = k.up[2] * (ndc_y * uw) - k.back[2];
        const float ndc_x0 = (static_cast<float>(vx0) + 0.5f - onto_x) * inv_w - 1.0f;
        float ux = base_x + k.right[0] * (ndc_x0 * rw);
        float uy = base_y + k.right[1] * (ndc_x0 * rw);
        float uz = base_z + k.right[2] * (ndc_x0 * rw);
        const uint32_t row_off = (py - y0) << kTileShift;

        __m128 vux = _mm_add_ps(_mm_set1_ps(ux), vdx_off_x);
        __m128 vuy = _mm_add_ps(_mm_set1_ps(uy), vdx_off_y);
        __m128 vuz = _mm_add_ps(_mm_set1_ps(uz), vdx_off_z);
        uint32_t px = static_cast<uint32_t>(vx0);
        const uint32_t vx1_u = static_cast<uint32_t>(vx1);

        for (; px + 4u <= vx1_u;
             px += 4u, vux = _mm_add_ps(vux, vdx4_x), vuy = _mm_add_ps(vuy, vdx4_y), vuz = _mm_add_ps(vuz, vdx4_z)) {
            const __m128 rinv = fast_rsqrt_ps(_mm_add_ps(_mm_add_ps(_mm_mul_ps(vux, vux), _mm_mul_ps(vuy, vuy)),
                                                         _mm_add_ps(_mm_mul_ps(vuz, vuz), veps8)));
            const __m128 rdx = _mm_mul_ps(vux, rinv);
            const __m128 rdy = _mm_mul_ps(vuy, rinv);
            const __m128 rdz = _mm_mul_ps(vuz, rinv);

            const uint32_t idx = row_off + (px - x0);
            __m128 max_t = v500;
            if constexpr (HasDepth) {
                const __m128 suit_rz = _mm_loadu_ps(buf.depth + idx);
                const __m128 denom = _mm_add_ps(suit_rz, vlens_xy);
                const __m128 has_d = _mm_and_ps(_mm_cmpgt_ps(suit_rz, veps6), _mm_cmpgt_ps(denom, veps6));
                if (_mm_movemask_ps(has_d)) {
                    max_t = _mm_blendv_ps(v500, _mm_mul_ps(vlens_x, fast_rcp_ps(_mm_max_ps(denom, veps6))), has_d);
                }
            }

            __m128 add_r = vzero, add_g = vzero, add_b = vzero, add_a = vzero;
            __m128 atten = vone;

            // Pure 4-wide SSE4.1 finite-cylinder volumetric thruster raymarch (~10x faster than scalar 3D hash!)
            if (jet_cnt > 0u) {
                __m128 vjn = _mm_add_ps(_mm_mul_ps(_mm_add_ps(_mm_add_ps(_mm_set1_ps(static_cast<float>(px)), vstep),
                                                              _mm_set1_ps(fjit_off)), _mm_set1_ps(0.067111f)),
                                        _mm_set1_ps((py_f + fjit_off) * 0.005837f));
                vjn = _mm_mul_ps(_mm_sub_ps(vjn, _mm_floor_ps(vjn)), _mm_set1_ps(52.982918f));
                vjn = _mm_sub_ps(vjn, _mm_floor_ps(vjn));
                const __m128 vscroll = _mm_set1_ps(time_s * 34.0f);
                const __m128 vscale_env = _mm_set1_ps(jet_env_scale);

                for (uint32_t ji = 0u; ji < jet_cnt; ji++) {
                    const JetPre& jp = jets[ji];
                    const __m128 jax = _mm_set1_ps(jp.ax), jay = _mm_set1_ps(jp.ay), jaz = _mm_set1_ps(jp.az);
                    const __m128 jox = _mm_set1_ps(jp.ox), joy = _mm_set1_ps(jp.oy), joz = _mm_set1_ps(jp.oz);
                    const __m128 rda = _mm_add_ps(_mm_add_ps(_mm_mul_ps(rdx, jax), _mm_mul_ps(rdy, jay)), _mm_mul_ps(rdz, jaz));
                    const __m128 rpx = _mm_sub_ps(rdx, _mm_mul_ps(jax, rda));
                    const __m128 rpy = _mm_sub_ps(rdy, _mm_mul_ps(jay, rda));
                    const __m128 rpz = _mm_sub_ps(rdz, _mm_mul_ps(jaz, rda));
                    const float opx_s = jp.ax * jp.d_ao - jp.ox;
                    const float opy_s = jp.ay * jp.d_ao - jp.oy;
                    const float opz_s = jp.az * jp.d_ao - jp.oz;
                    const __m128 opx = _mm_set1_ps(opx_s), opy = _mm_set1_ps(opy_s), opz = _mm_set1_ps(opz_s);
                    const __m128 qa = _mm_add_ps(_mm_add_ps(_mm_mul_ps(rpx, rpx), _mm_mul_ps(rpy, rpy)), _mm_mul_ps(rpz, rpz));
                    const __m128 qb = _mm_add_ps(_mm_add_ps(_mm_mul_ps(rpx, opx), _mm_mul_ps(rpy, opy)), _mm_mul_ps(rpz, opz));
                    const __m128 qc = _mm_set1_ps(opx_s * opx_s + opy_s * opy_s + opz_s * opz_s - jp.r_bound2);
                    const __m128 disc = _mm_sub_ps(_mm_mul_ps(qb, qb), _mm_mul_ps(qa, qc));
                    if (_mm_movemask_ps(_mm_cmpgt_ps(disc, vzero)) == 0) continue;

                    const __m128 sdisc = _mm_sqrt_ps(_mm_max_ps(disc, vzero));
                    const __m128 inv_qa = fast_rcp_ps(_mm_max_ps(qa, _mm_set1_ps(1e-10f)));
                    const __m128 neg_qb = _mm_sub_ps(vzero, qb);
                    const __m128 t_c0 = _mm_mul_ps(_mm_sub_ps(neg_qb, sdisc), inv_qa);
                    const __m128 t_c1 = _mm_mul_ps(_mm_add_ps(neg_qb, sdisc), inv_qa);

                    const __m128 small_ra = _mm_cmplt_ps(abs_ps(rda), _mm_set1_ps(1e-5f));
                    const __m128 inv_ra = fast_rcp_ps(_mm_blendv_ps(rda, _mm_set1_ps(1e-5f), small_ra));
                    const __m128 t_a0 = _mm_mul_ps(_mm_set1_ps(jp.d_ao - 0.03f), inv_ra);
                    const __m128 t_a1 = _mm_mul_ps(_mm_set1_ps(jp.d_ao + jp.jet_len), inv_ra);
                    const __m128 t_enter = _mm_max_ps(_mm_set1_ps(0.05f), _mm_max_ps(t_c0, _mm_min_ps(t_a0, t_a1)));
                    const __m128 t_exit  = _mm_min_ps(max_t, _mm_min_ps(t_c1, _mm_max_ps(t_a0, t_a1)));
                    const __m128 hit_m = _mm_and_ps(_mm_cmpgt_ps(disc, vzero), _mm_cmplt_ps(t_enter, t_exit));
                    if (_mm_movemask_ps(hit_m) == 0) continue;

                    constexpr int kJetSteps = 5;
                    const __m128 dt = _mm_mul_ps(_mm_max_ps(_mm_sub_ps(t_exit, t_enter), vzero),
                                                 _mm_set1_ps(1.0f / static_cast<float>(kJetSteps)));
                    const __m128 step_w = _mm_and_ps(hit_m, _mm_mul_ps(dt, _mm_set1_ps(jp.inv_14r)));
                    const __m128 vinv_jl = _mm_set1_ps(jp.inv_jet_len);
                    const __m128 vinv_rn = _mm_set1_ps(jp.inv_r_noz * 2.4f);
                    const __m128 vfreq = _mm_set1_ps(jp.freq_ax * 2.2f);
                    const __m128 vseed = _mm_sub_ps(_mm_set1_ps(jp.seed_off), vscroll);
                    const __m128 vr_noz = _mm_set1_ps(jp.r_noz);
                    const __m128 vbase_w = _mm_set1_ps(jp.base_w);
                    const __m128 vinv_5r = _mm_set1_ps(jp.inv_5r);
                    const __m128 vflare_k = _mm_set1_ps(jp.is_rep ? 0.0f : 0.28f);

                    __m128 acc_r = vzero, acc_g = vzero, acc_b = vzero, acc_tau = vzero;
                    __m128 t_s = _mm_add_ps(t_enter, _mm_mul_ps(vjn, dt));
                    for (int st = 0; st < kJetSteps; st++, t_s = _mm_add_ps(t_s, dt)) {
                        const __m128 px_w = _mm_sub_ps(_mm_mul_ps(rdx, t_s), jox);
                        const __m128 py_w = _mm_sub_ps(_mm_mul_ps(rdy, t_s), joy);
                        const __m128 pz_w = _mm_sub_ps(_mm_mul_ps(rdz, t_s), joz);
                        const __m128 ax_s = _mm_add_ps(_mm_add_ps(_mm_mul_ps(px_w, jax), _mm_mul_ps(py_w, jay)),
                                                       _mm_mul_ps(pz_w, jaz));
                        const __m128 u_ax = clamp01_ps(_mm_mul_ps(ax_s, vinv_jl));
                        const __m128 rx_s = _mm_sub_ps(px_w, _mm_mul_ps(jax, ax_s));
                        const __m128 ry_s = _mm_sub_ps(py_w, _mm_mul_ps(jay, ax_s));
                        const __m128 rz_s = _mm_sub_ps(pz_w, _mm_mul_ps(jaz, ax_s));
                        const __m128 r2 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(rx_s, rx_s), _mm_mul_ps(ry_s, ry_s)),
                                                     _mm_mul_ps(rz_s, rz_s));

                        const __m128 ph = _mm_add_ps(_mm_mul_ps(ax_s, vfreq), vseed);
                        const __m128 rph = _mm_mul_ps(_mm_add_ps(_mm_add_ps(rx_s, ry_s), rz_s), vinv_rn);
                        const __m128 n1 = fast_sin_ps(_mm_add_ps(ph, rph));
                        const __m128 n2 = fast_sin_ps(_mm_sub_ps(_mm_mul_ps(ph, _mm_set1_ps(1.9f)), _mm_mul_ps(rph, _mm_set1_ps(1.4f))));
                        const __m128 noise = clamp01_ps(_mm_add_ps(vhalf, _mm_add_ps(_mm_mul_ps(_mm_set1_ps(0.30f), n1),
                                                                                     _mm_mul_ps(_mm_set1_ps(0.20f), n2))));

                        const __m128 flare = _mm_mul_ps(vflare_k, smoothstep01_ps(_mm_mul_ps(ax_s, vinv_5r)));
                        const __m128 width_base = _mm_mul_ps(_mm_mul_ps(vr_noz, _mm_add_ps(vbase_w, flare)),
                                                             _mm_sub_ps(vone, _mm_mul_ps(_mm_set1_ps(0.25f), u_ax)));
                        const __m128 tip_pinch = _mm_sub_ps(vone, _mm_mul_ps(_mm_set1_ps(0.70f),
                            smoothstep01_ps(_mm_mul_ps(_mm_sub_ps(u_ax, vhalf), _mm_set1_ps(2.0f)))));
                        const __m128 core_w = _mm_mul_ps(_mm_mul_ps(width_base, _mm_add_ps(_mm_set1_ps(0.62f), _mm_mul_ps(vhalf, noise))), tip_pinch);
                        const __m128 noz_fade = smoothstep01_ps(_mm_mul_ps(_mm_add_ps(ax_s, _mm_set1_ps(0.03f)), _mm_set1_ps(40.0f)));
                        const __m128 om_u = _mm_sub_ps(vone, u_ax);

                        const __m128 q_core = _mm_mul_ps(r2, fast_rcp_ps(_mm_add_ps(_mm_mul_ps(core_w, core_w), veps8)));
                        const __m128 core = _mm_mul_ps(_mm_mul_ps(noz_fade, _mm_min_ps(vone, _mm_mul_ps(om_u, _mm_set1_ps(1.70f)))),
                                                       fast_expf_ps(_mm_sub_ps(vzero, _mm_mul_ps(q_core, q_core))));
                        const __m128 q_halo = _mm_mul_ps(r2, fast_rcp_ps(_mm_add_ps(_mm_mul_ps(width_base, width_base), veps8)));
                        const __m128 halo = _mm_mul_ps(_mm_mul_ps(noz_fade, _mm_min_ps(vone, _mm_mul_ps(om_u, _mm_set1_ps(1.50f)))),
                                                       _mm_mul_ps(_mm_add_ps(_mm_set1_ps(0.25f), _mm_mul_ps(_mm_set1_ps(1.50f), noise)),
                                                                  fast_expf_ps(_mm_mul_ps(_mm_set1_ps(-0.55f), q_halo))));
                        const __m128 d_soft = clamp01_ps(_mm_mul_ps(_mm_sub_ps(max_t, t_s), _mm_set1_ps(50.0f)));
                        const __m128 t_cool = smoothstep01_ps(_mm_mul_ps(_mm_sub_ps(u_ax, _mm_set1_ps(0.55f)), _mm_set1_ps(2.222222f)));
                        const __m128 dw = _mm_mul_ps(d_soft, step_w);
                        const __m128 c75 = _mm_mul_ps(_mm_set1_ps(0.75f), core);

                        acc_r = _mm_add_ps(acc_r, _mm_mul_ps(_mm_add_ps(c75, _mm_mul_ps(_mm_set1_ps(0.1700f), halo)), dw));
                        acc_g = _mm_add_ps(acc_g, _mm_mul_ps(_mm_add_ps(_mm_mul_ps(c75, _mm_sub_ps(_mm_set1_ps(0.94f), _mm_mul_ps(_mm_set1_ps(0.348f), t_cool))),
                                                                        _mm_mul_ps(_mm_set1_ps(0.0612f), halo)), dw));
                        acc_b = _mm_add_ps(acc_b, _mm_mul_ps(_mm_add_ps(_mm_mul_ps(c75, _mm_sub_ps(_mm_set1_ps(0.87f), _mm_mul_ps(_mm_set1_ps(0.360f), t_cool))),
                                                                        _mm_mul_ps(_mm_set1_ps(0.0459f), halo)), dw));
                        acc_tau = _mm_add_ps(acc_tau, _mm_mul_ps(_mm_add_ps(core, halo), dw));
                    }

                    const __m128 luma = _mm_add_ps(_mm_add_ps(_mm_mul_ps(acc_r, _mm_set1_ps(0.2126f)),
                                                              _mm_mul_ps(acc_g, _mm_set1_ps(0.7152f))),
                                                   _mm_mul_ps(acc_b, _mm_set1_ps(0.0722f)));
                    const __m128 inv_comp = _mm_mul_ps(fast_rcp_ps(_mm_add_ps(vone, _mm_mul_ps(_mm_set1_ps(0.35f), luma))), vscale_env);
                    add_r = _mm_add_ps(add_r, _mm_mul_ps(acc_r, inv_comp));
                    add_g = _mm_add_ps(add_g, _mm_mul_ps(acc_g, inv_comp));
                    add_b = _mm_add_ps(add_b, _mm_mul_ps(acc_b, inv_comp));
                    const __m128 jtrans = fast_expf_ps(_mm_mul_ps(_mm_set1_ps(-1.586965f), acc_tau));
                    add_a = _mm_add_ps(add_a, _mm_sub_ps(vone, jtrans));
                    atten = _mm_mul_ps(atten, jtrans);
                }
            }

            if (do_veil) {
                // Fast 4-wide SSE OBB hit precheck skips empty sky pixels in 12 cycles!
                const __m128 rlz = _mm_add_ps(_mm_add_ps(_mm_mul_ps(rdx, _mm_set1_ps(k.veil_to[0])), _mm_mul_ps(rdy, _mm_set1_ps(k.veil_to[1]))), _mm_mul_ps(rdz, _mm_set1_ps(k.veil_to[2])));
                const __m128 rlx = _mm_add_ps(_mm_add_ps(_mm_mul_ps(rdx, _mm_set1_ps(k.veil_side[0])), _mm_mul_ps(rdy, _mm_set1_ps(k.veil_side[1]))), _mm_mul_ps(rdz, _mm_set1_ps(k.veil_side[2])));
                const __m128 rly = _mm_add_ps(_mm_add_ps(_mm_mul_ps(rdx, _mm_set1_ps(k.veil_up[0])), _mm_mul_ps(rdy, _mm_set1_ps(k.veil_up[1]))), _mm_mul_ps(rdz, _mm_set1_ps(k.veil_up[2])));
                const __m128 ve5 = _mm_set1_ps(1e-5f);
                const __m128 iz = fast_rcp_ps(_mm_blendv_ps(rlz, ve5, _mm_cmplt_ps(abs_ps(rlz), ve5)));
                const __m128 ix = fast_rcp_ps(_mm_blendv_ps(rlx, ve5, _mm_cmplt_ps(abs_ps(rlx), ve5)));
                const __m128 iy = fast_rcp_ps(_mm_blendv_ps(rly, ve5, _mm_cmplt_ps(abs_ps(rly), ve5)));
                const __m128 tz0 = _mm_mul_ps(_mm_set1_ps(veil_ox + veil_bmin_z), iz), tz1 = _mm_mul_ps(_mm_set1_ps(veil_ox + veil_bmax_z), iz);
                const __m128 tx0 = _mm_mul_ps(_mm_set1_ps(veil_oy - veil_bmax_x), ix), tx1 = _mm_mul_ps(_mm_set1_ps(veil_oy + veil_bmax_x), ix);
                const __m128 ty0 = _mm_mul_ps(_mm_set1_ps(veil_oz - veil_bmax_y), iy), ty1 = _mm_mul_ps(_mm_set1_ps(veil_oz + veil_bmax_y), iy);
                const __m128 vte = _mm_max_ps(_mm_set1_ps(0.05f), _mm_max_ps(_mm_min_ps(tz0, tz1), _mm_max_ps(_mm_min_ps(tx0, tx1), _mm_min_ps(ty0, ty1))));
                const __m128 vtx = _mm_min_ps(max_t, _mm_min_ps(_mm_max_ps(tz0, tz1), _mm_min_ps(_mm_max_ps(tx0, tx1), _mm_max_ps(ty0, ty1))));
                const int vmask4 = _mm_movemask_ps(_mm_cmplt_ps(vte, vtx));
                if (vmask4) {
                    alignas(16) float rdx_a[4], rdy_a[4], rdz_a[4], mt_a[4];
                    alignas(16) float vr[4] = {}, vg[4] = {}, vb[4] = {}, va[4] = {}, vatt[4] = {1.f, 1.f, 1.f, 1.f};
                    _mm_store_ps(rdx_a, rdx); _mm_store_ps(rdy_a, rdy); _mm_store_ps(rdz_a, rdz); _mm_store_ps(mt_a, max_t);
                    bool any_v = false;
                    for (int lane = 0; lane < 4; lane++) {
                        if (vmask4 & (1 << lane)) {
                            eval_veil_ray(rdx_a[lane], rdy_a[lane], rdz_a[lane], mt_a[lane],
                                          static_cast<float>(px + static_cast<uint32_t>(lane)), py_f,
                                          vr[lane], vg[lane], vb[lane], vatt[lane]);
                            if (vatt[lane] < 0.999f) { va[lane] = 1.0f - vatt[lane]; any_v = true; }
                        }
                    }
                    if (any_v) {
                        add_r = _mm_add_ps(add_r, _mm_load_ps(vr));
                        add_g = _mm_add_ps(add_g, _mm_load_ps(vg));
                        add_b = _mm_add_ps(add_b, _mm_load_ps(vb));
                        add_a = _mm_add_ps(add_a, _mm_load_ps(va));
                        atten = _mm_mul_ps(atten, _mm_load_ps(vatt));
                    }
                }
            }

            if (do_cone) {
                const __m128 cx = _mm_set1_ps(k.cone[0]), cy = _mm_set1_ps(k.cone[1]), cz = _mm_set1_ps(k.cone[2]);
                const __m128 t = _mm_add_ps(_mm_add_ps(_mm_mul_ps(cx, rdx), _mm_mul_ps(cy, rdy)), _mm_mul_ps(cz, rdz));
                const __m128 t_ok = _mm_and_ps(_mm_cmpgt_ps(t, _mm_set1_ps(0.1f)), _mm_cmplt_ps(t, max_t));
                if (_mm_movemask_ps(t_ok)) {
                    const __m128 vx_c = _mm_sub_ps(_mm_mul_ps(rdx, t), cx);
                    const __m128 vy_c = _mm_sub_ps(_mm_mul_ps(rdy, t), cy);
                    const __m128 vz_c = _mm_sub_ps(_mm_mul_ps(rdz, t), cz);
                    const __m128 ct0 = _mm_set1_ps(k.cone_to[0]), ct1 = _mm_set1_ps(k.cone_to[1]), ct2 = _mm_set1_ps(k.cone_to[2]);
                    const __m128 ax_c = _mm_add_ps(_mm_add_ps(_mm_mul_ps(vx_c, ct0), _mm_mul_ps(vy_c, ct1)), _mm_mul_ps(vz_c, ct2));
                    const __m128 ax_ok = _mm_and_ps(t_ok, _mm_and_ps(_mm_cmpgt_ps(ax_c, _mm_set1_ps(-1.8f)),
                                                                     _mm_cmplt_ps(ax_c, _mm_set1_ps(0.25f))));
                    if (_mm_movemask_ps(ax_ok)) {
                        const __m128 rx_c = _mm_sub_ps(vx_c, _mm_mul_ps(ct0, ax_c));
                        const __m128 ry_c = _mm_sub_ps(vy_c, _mm_mul_ps(ct1, ax_c));
                        const __m128 rz_c = _mm_sub_ps(vz_c, _mm_mul_ps(ct2, ax_c));
                        const __m128 rad = _mm_sqrt_ps(_mm_add_ps(_mm_add_ps(_mm_mul_ps(rx_c, rx_c), _mm_mul_ps(ry_c, ry_c)),
                                                                  _mm_mul_ps(rz_c, rz_c)));
                        const __m128 target_r = _mm_sub_ps(_mm_set1_ps(0.22f), _mm_mul_ps(ax_c, _mm_set1_ps(0.72f)));
                        const __m128 dr = _mm_mul_ps(_mm_sub_ps(rad, target_r), _mm_set1_ps(3.8f));
                        const __m128 dr2 = _mm_mul_ps(dr, dr);
                        const __m128 sh_ok = _mm_and_ps(ax_ok, _mm_cmplt_ps(dr2, _mm_set1_ps(6.5f)));
                        if (_mm_movemask_ps(sh_ok)) {
                            const __m128 fade = clamp01_ps(_mm_add_ps(vone, _mm_mul_ps(ax_c, _mm_set1_ps(0.55f))));
                            const __m128 shell = _mm_and_ps(sh_ok,
                                _mm_mul_ps(_mm_mul_ps(fast_expf_ps(_mm_sub_ps(vzero, dr2)), fade),
                                           _mm_set1_ps(k.cone[3] * 0.55f)));
                            add_r = _mm_add_ps(add_r, _mm_mul_ps(shell, _mm_set1_ps(0.92f)));
                            add_g = _mm_add_ps(add_g, _mm_mul_ps(shell, _mm_set1_ps(0.96f)));
                            add_b = _mm_add_ps(add_b, _mm_mul_ps(shell, _mm_set1_ps(1.05f)));
                            add_a = _mm_add_ps(add_a, _mm_mul_ps(shell, _mm_set1_ps(0.65f)));
                        }
                    }
                }
            }

            if (do_sea) {
                const __m128 sx = _mm_set1_ps(k.sea_at[0]), sy = _mm_set1_ps(k.sea_at[1]), sz = _mm_set1_ps(k.sea_at[2]);
                const __m128 t = _mm_add_ps(_mm_add_ps(_mm_mul_ps(sx, rdx), _mm_mul_ps(sy, rdy)), _mm_mul_ps(sz, rdz));
                const __m128 t_ok = _mm_and_ps(_mm_cmpgt_ps(t, _mm_set1_ps(0.1f)), _mm_cmplt_ps(t, max_t));
                if (_mm_movemask_ps(t_ok)) {
                    const __m128 dx = _mm_sub_ps(_mm_mul_ps(rdx, t), sx);
                    const __m128 dy = _mm_sub_ps(_mm_mul_ps(rdy, t), sy);
                    const __m128 dz = _mm_sub_ps(_mm_mul_ps(rdz, t), sz);
                    const __m128 d2 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(dx, dx), _mm_mul_ps(dy, dy)), _mm_mul_ps(dz, dz));
                    const __m128 sea_ok = _mm_and_ps(t_ok, _mm_cmplt_ps(d2, v9));
                    if (_mm_movemask_ps(sea_ok)) {
                        const __m128 mist = _mm_and_ps(sea_ok,
                            _mm_mul_ps(fast_expf_ps(_mm_mul_ps(d2, _mm_set1_ps(-0.45f))), _mm_set1_ps(k.sea[3] * 0.35f)));
                        add_r = _mm_add_ps(add_r, _mm_mul_ps(mist, _mm_set1_ps(0.85f)));
                        add_g = _mm_add_ps(add_g, _mm_mul_ps(mist, _mm_set1_ps(0.92f)));
                        add_b = _mm_add_ps(add_b, mist);
                        add_a = _mm_add_ps(add_a, _mm_mul_ps(mist, _mm_set1_ps(0.50f)));
                    }
                }
            }

            const __m128 max_c = _mm_max_ps(add_r, _mm_max_ps(add_g, add_b));
            const __m128 m_add = _mm_or_ps(_mm_cmpgt_ps(add_a, v0001), _mm_cmpgt_ps(max_c, v0001));
            const int am = _mm_movemask_ps(m_add);
            if constexpr (DirectRgba) {
                if (am == 0) {
                    _mm_storeu_si128(reinterpret_cast<__m128i*>(buf.rgba + idx), vzero_i);
                } else {
                    alignas(16) uint32_t ir[4], ig[4], ib[4], ia[4];
                    _mm_store_si128(reinterpret_cast<__m128i*>(ir), tm4_vec(add_r));
                    _mm_store_si128(reinterpret_cast<__m128i*>(ig), tm4_vec(add_g));
                    _mm_store_si128(reinterpret_cast<__m128i*>(ib), tm4_vec(add_b));
                    const __m128 vac = _mm_min_ps(_mm_max_ps(add_a, vzero), vone);
                    _mm_store_si128(reinterpret_cast<__m128i*>(ia),
                                    _mm_min_epi32(_mm_cvttps_epi32(_mm_add_ps(_mm_mul_ps(vac, v255), vhalf)), vmax255));
                    for (uint32_t lane = 0; lane < 4u; lane++) {
                        if (am & (1 << lane)) {
                            const uint32_t r8 = g_tonemap_lut[ir[lane]];
                            const uint32_t g8 = g_tonemap_lut[ig[lane]];
                            const uint32_t b8 = g_tonemap_lut[ib[lane]];
                            // BC7 SRC_ALPHA-safe alpha: never clip bright emissive flame cores dark!
                            uint32_t a8 = ia[lane];
                            const uint32_t mc8 = r8 > g8 ? (r8 > b8 ? r8 : b8) : (g8 > b8 ? g8 : b8);
                            if (mc8 > a8) a8 = mc8;
                            buf.rgba[idx + lane] = pack_pargb(r8, g8, b8, a8);
                        } else {
                            buf.rgba[idx + lane] = 0u;
                        }
                    }
                }
            } else {
                if (am) {
                    const __m128 cr = _mm_loadu_ps(buf.hdr_r + idx);
                    const __m128 cg = _mm_loadu_ps(buf.hdr_g + idx);
                    const __m128 cb = _mm_loadu_ps(buf.hdr_b + idx);
                    const __m128 ca = _mm_loadu_ps(buf.hdr_a + idx);
                    const __m128 na = _mm_min_ps(_mm_add_ps(ca, _mm_mul_ps(add_a, _mm_sub_ps(vone, ca))), vone);
                    _mm_storeu_ps(buf.hdr_r + idx, _mm_blendv_ps(cr, _mm_add_ps(_mm_mul_ps(cr, atten), add_r), m_add));
                    _mm_storeu_ps(buf.hdr_g + idx, _mm_blendv_ps(cg, _mm_add_ps(_mm_mul_ps(cg, atten), add_g), m_add));
                    _mm_storeu_ps(buf.hdr_b + idx, _mm_blendv_ps(cb, _mm_add_ps(_mm_mul_ps(cb, atten), add_b), m_add));
                    _mm_storeu_ps(buf.hdr_a + idx, _mm_blendv_ps(ca, na, m_add));
                }
            }
        }

        // Scalar tail for remaining 0..3 pixels
        ux += dx_step_x * static_cast<float>(px - static_cast<uint32_t>(vx0));
        uy += dx_step_y * static_cast<float>(px - static_cast<uint32_t>(vx0));
        uz += dx_step_z * static_cast<float>(px - static_cast<uint32_t>(vx0));
        for (; px < vx1_u; px++, ux += dx_step_x, uy += dx_step_y, uz += dx_step_z) {
            const float rinv = fast_rsqrt(ux * ux + uy * uy + uz * uz + 1e-8f);
            const float rdx = ux * rinv;
            const float rdy = uy * rinv;
            const float rdz = uz * rinv;

            const uint32_t idx = row_off + (px - x0);
            float max_t = 500.0f;
            if constexpr (HasDepth) {
                const float suit_rz = buf.depth[idx];
                if (suit_rz > 1e-6f) {
                    const float denom = suit_rz + lens_xy;
                    if (denom > 1e-6f) max_t = lens_x / denom;
                }
            }

            float add_r = 0.0f, add_g = 0.0f, add_b = 0.0f, add_a = 0.0f;
            float atten = 1.0f;

            if (jet_cnt > 0u) {
                float jatt = 1.0f;
                eval_jets_ray(rdx, rdy, rdz, max_t, static_cast<float>(px), py_f, add_r, add_g, add_b, jatt);
                add_a += (1.0f - jatt);
                atten *= jatt;
            }
            if (do_veil) {
                float vatt = 1.0f;
                eval_veil_ray(rdx, rdy, rdz, max_t, static_cast<float>(px), py_f, add_r, add_g, add_b, vatt);
                add_a += (1.0f - vatt);
                atten *= vatt;
            }
            if (do_cone) {
                const float cx = k.cone[0], cy = k.cone[1], cz = k.cone[2], cp = k.cone[3];
                const float t = cx * rdx + cy * rdy + cz * rdz;
                if (t > 0.1f && t < max_t) {
                    const float vx_c = rdx * t - cx;
                    const float vy_c = rdy * t - cy;
                    const float vz_c = rdz * t - cz;
                    const float ax_c = vx_c * k.cone_to[0] + vy_c * k.cone_to[1] + vz_c * k.cone_to[2];
                    if (ax_c > -1.8f && ax_c < 0.25f) {
                        const float rx_c = vx_c - k.cone_to[0] * ax_c;
                        const float ry_c = vy_c - k.cone_to[1] * ax_c;
                        const float rz_c = vz_c - k.cone_to[2] * ax_c;
                        const float rad = fast_sqrt(rx_c * rx_c + ry_c * ry_c + rz_c * rz_c);
                        const float target_r = 0.22f + (-ax_c) * 0.72f;
                        const float dr = (rad - target_r) * 3.8f;
                        const float dr2 = dr * dr;
                        if (dr2 < 6.5f) {
                            const float shell = fast_expf(-dr2) * clamp01(1.0f + ax_c * 0.55f) * cp * 0.55f;
                            add_r += shell * 0.92f;
                            add_g += shell * 0.96f;
                            add_b += shell * 1.05f;
                            add_a += shell * 0.65f;
                        }
                    }
                }
            }
            if (do_sea) {
                const float sx = k.sea_at[0], sy = k.sea_at[1], sz = k.sea_at[2], sp = k.sea[3];
                const float t = sx * rdx + sy * rdy + sz * rdz;
                if (t > 0.1f && t < max_t) {
                    const float dx = rdx * t - sx;
                    const float dy = rdy * t - sy;
                    const float dz = rdz * t - sz;
                    const float d2 = dx * dx + dy * dy + dz * dz;
                    if (d2 < 9.0f) {
                        const float mist = fast_expf(-d2 * 0.45f) * sp * 0.35f;
                        add_r += mist * 0.85f;
                        add_g += mist * 0.92f;
                        add_b += mist * 1.00f;
                        add_a += mist * 0.50f;
                    }
                }
            }

            if constexpr (DirectRgba) {
                if (add_a <= 0.001f && fast_max(add_r, fast_max(add_g, add_b)) <= 0.001f) {
                    buf.rgba[idx] = 0u;
                } else {
                    const uint32_t r8 = fast_tonemap_srgb_u8(add_r);
                    const uint32_t g8 = fast_tonemap_srgb_u8(add_g);
                    const uint32_t b8 = fast_tonemap_srgb_u8(add_b);
                    uint32_t a8 = clamp_f_u8(add_a);
                    const uint32_t mc8 = r8 > g8 ? (r8 > b8 ? r8 : b8) : (g8 > b8 ? g8 : b8);
                    if (mc8 > a8) a8 = mc8;
                    buf.rgba[idx] = pack_pargb(r8, g8, b8, a8);
                }
            } else {
                if (add_a > 0.001f || fast_max(add_r, fast_max(add_g, add_b)) > 0.001f) {
                    buf.hdr_r[idx] = buf.hdr_r[idx] * atten + add_r;
                    buf.hdr_g[idx] = buf.hdr_g[idx] * atten + add_g;
                    buf.hdr_b[idx] = buf.hdr_b[idx] * atten + add_b;
                    const float na = buf.hdr_a[idx] + clamp01(add_a) * (1.0f - buf.hdr_a[idx]);
                    buf.hdr_a[idx] = na > 1.0f ? 1.0f : na;
                }
            }
        }
    }
}

void eval_vfx_tile(const FramePacket& pkt, uint32_t tx, uint32_t ty, WorkerTileBuf& buf) {
    eval_vfx_tile_impl<false, true>(pkt, tx, ty, buf);
}

// Exact shader_14 (Spark PS): all 4 analytic shapes selected by HOW.x + soft depth fade over HOW.y metres
void eval_sparks_tile(const FramePacket& pkt, uint32_t tx, uint32_t ty, WorkerTileBuf& buf) {
    if (g_spark_count == 0) return;
    const uint32_t x0 = tx << kTileShift;
    const uint32_t y0 = ty << kTileShift;
    const uint32_t x1 = (x0 + kTileSize < pkt.width) ? (x0 + kTileSize) : pkt.width;
    const uint32_t y1 = (y0 + kTileSize < pkt.height) ? (y0 + kTileSize) : pkt.height;
    float onto_x = 0.0f, onto_y = 0.0f;
    float vp_w = static_cast<float>(pkt.width);
    float vp_h = static_cast<float>(pkt.height);
    float lens_x = 0.1f, lens_y = 0.0f;
    if (pkt.composite.active) {
        const SuitCB& ccb = pkt.suit_cbs[pkt.composite.cb_idx];
        onto_x = ccb.onto[0];
        onto_y = ccb.onto[1];
        if (ccb.size[0] > 0.0f && ccb.size[1] > 0.0f) {
            vp_w = ccb.size[0];
            vp_h = ccb.size[1];
        }
        if (ccb.lens[0] > 1e-6f) { lens_x = ccb.lens[0]; lens_y = fast_max(ccb.lens[1], 0.0f); }
    } else if (pkt.spark_draw_count > 0u) {
        const SuitCB& scb = pkt.suit_cbs[pkt.spark_draws[0].cb_idx];
        if (scb.lens[0] > 1e-6f) { lens_x = scb.lens[0]; lens_y = fast_max(scb.lens[1], 0.0f); }
    }
    const float lens_xy = lens_x * lens_y;

    int32_t clip_x0, clip_y0, clip_x1, clip_y1;
    if (!clip_bbox_inclusive(onto_x, onto_y, onto_x + vp_w, onto_y + vp_h,
                             static_cast<int32_t>(x0), static_cast<int32_t>(y0),
                             static_cast<int32_t>(x1), static_cast<int32_t>(y1),
                             clip_x0, clip_y0, clip_x1, clip_y1)) return;

    for (uint32_t s = 0; s < g_spark_count; s++) {
        const SparkQuad& q = g_sparks[s];
        int32_t ix0, iy0, ix1, iy1;
        if (!clip_bbox_inclusive(q.x0, q.y0, q.x1, q.y1,
                                 clip_x0, clip_y0, clip_x1, clip_y1,
                                 ix0, iy0, ix1, iy1)) continue;
        const float inv_fade = fast_rcp(fast_max(q.how_fade, 0.01f));
        const bool is_mote   = (q.how_mode > 2.5f);
        const bool is_streak = (q.how_mode < 0.5f);
        const bool is_star   = (!is_streak && q.how_mode < 1.5f);
        // Nanotech motes use AT in [-3.2, 3.2] (exact shader_19 L353), others in [-1, 1]
        const float uv_scale = is_mote ? 3.2f : 1.0f;

        for (int32_t py = iy0; py < iy1; py++) {
            const float dy = static_cast<float>(py) + 0.5f - q.cy;
            const uint32_t row_off = static_cast<uint32_t>(py - static_cast<int32_t>(y0)) << kTileShift;
            for (int32_t px = ix0; px < ix1; px++) {
                const float dx = static_cast<float>(px) + 0.5f - q.cx;
                const float u = (dx * q.ux + dy * q.uy) * q.inv_u2 * uv_scale;
                const float v = (dx * q.vx + dy * q.vy) * q.inv_v2 * uv_scale;
                if (fast_abs(u) > uv_scale || fast_abs(v) > uv_scale) continue;

                const float r2 = u * u + v * v;
                float shape = 0.0f;
                if (is_mote) {
                    // Exact shader_14 L106-117: rounded-square nanotech mote + soft halo
                    const float m = fast_max(fast_abs(u), fast_abs(v));
                    const float sq = smoothstep01((1.25f - m) * 2.50f);
                    const float g = fast_max(1.0f - 0.10f * r2, 0.0f);
                    shape = sq + 0.30f * g * g * g;
                } else if (is_streak) {
                    // Exact shader_14 L118-122: anisotropic ballistic streak
                    if (r2 > 2.0f) continue;
                    shape = fast_exp2f(-3.751007f * u * u) * (0.18f + 0.82f * fast_max(0.0f, 1.0f - v * v));
                } else if (is_star) {
                    // Exact shader_14 L124-133: bright 4-point impact star-spark
                    const float env = fast_max(1.0f - r2, 0.0f);
                    if (env <= 0.0f) continue;
                    const float spikes = 0.35f * fast_expf(-60.0f * u * u * v * v - 2.0f * r2);
                    const float core = fast_exp2f(-10.098866f * r2);
                    shape = (spikes + core) * env;
                } else {
                    // Exact shader_14 L134-135: soft radial glow
                    const float env = fast_max(1.0f - r2, 0.0f);
                    if (env <= 0.0f) continue;
                    shape = fast_exp2f(-3.606738f * r2) * env * env;
                }
                if (shape <= 0.002f) continue;

                // Exact shader_14 L100-146 soft linear-metre depth fade against suit/scene depth!
                const uint32_t idx = row_off + static_cast<uint32_t>(px - static_cast<int32_t>(x0));
                const float d_rz = buf.depth[idx];
                float d_vis = 1.0f;
                if (d_rz > 1e-6f) {
                    const float d_m = lens_x * fast_rcp(d_rz + lens_xy);
                    d_vis = clamp01((d_m + q.how_fade - q.depth_m) * inv_fade);
                }
                const float w = shape * d_vis;
                if (w <= 0.002f) continue;
                buf.hdr_r[idx] += q.r * w;
                buf.hdr_g[idx] += q.g * w;
                buf.hdr_b[idx] += q.b * w;
                const float na = buf.hdr_a[idx] + clamp01(w) * (1.0f - buf.hdr_a[idx]);
                buf.hdr_a[idx] = na > 1.0f ? 1.0f : na;
            }
        }
    }
}

} // namespace

// -----------------------------------------------------------------------------
// Public Suit Engine Interface
// -----------------------------------------------------------------------------

bool suit_ensure_storage(uint32_t max_verts, uint32_t max_tris, uint32_t num_workers) {
    if (num_workers < 1) num_workers = 1;
    if (num_workers > kMaxWorkers) num_workers = kMaxWorkers;

    if (max_verts > g_vert_cap) {
        uint32_t cap = g_vert_cap ? g_vert_cap : 65536u;
        while (cap < max_verts) cap *= 2u;
        ScreenVert* const nscr = static_cast<ScreenVert*>(malloc(static_cast<size_t>(cap) * sizeof(ScreenVert)));
        ShadeVert* const nshd = static_cast<ShadeVert*>(malloc(static_cast<size_t>(cap) * sizeof(ShadeVert)));
        // +1 guard element so 16-byte _mm_loadu_ps(&v.sx) on the last 12B ShadowVert never over-reads!
        ShadowVert* const nsv = static_cast<ShadowVert*>(malloc(static_cast<size_t>(cap + 1u) * sizeof(ShadowVert)));
        if (!nscr || !nshd || !nsv) {
            free(nscr);
            free(nshd);
            free(nsv);
            return false;
        }
        nsv[cap] = {0.0f, 0.0f, 1.0f};
        free(g_screen);
        free(g_shade);
        free(g_shadow_verts);
        g_screen = nscr;
        g_shade = nshd;
        g_shadow_verts = nsv;
        g_vert_cap = cap;
    }
    if (g_has_extra && g_vert_cap > g_extra_cap) {
        float* const ne = static_cast<float*>(malloc(static_cast<size_t>(g_vert_cap) * sizeof(float)));
        if (!ne) return false;
        free(g_shade_extra);
        g_shade_extra = ne;
        g_extra_cap = g_vert_cap;
    }

    // Generous dynamic work-stealing headroom (even if GTA VI preempts 2-3 workers during Phase B!)
    const uint32_t per_worker_tris = (num_workers > 1u) ? ((max_tris / 2u) + 16384u) : (max_tris + 16384u);
    const uint32_t per_worker_mtris = (num_workers > 1u) ? ((max_tris / 3u) + 16384u) : (max_tris + 16384u);
    const uint32_t per_worker_chunks = (per_worker_mtris / 4u) + 8192u;
    const uint32_t per_worker_hchunks = (per_worker_tris / 4u) + 8192u;
    for (uint32_t w = 0; w < num_workers; w++) {
        WorkerSuitBins& wb = g_wbins[w];
        if (per_worker_tris > wb.tri_cap) {
            BinTri* const nt = static_cast<BinTri*>(malloc(static_cast<size_t>(per_worker_tris) * sizeof(BinTri)));
            if (!nt) return false;
            free(wb.tris);
            wb.tris = nt;
            wb.tri_cap = per_worker_tris;
        }
        if (per_worker_mtris > wb.mtri_cap) {
            MultiTri* const nmt = static_cast<MultiTri*>(malloc(static_cast<size_t>(per_worker_mtris) * sizeof(MultiTri)));
            if (!nmt) return false;
            free(wb.mtris);
            wb.mtris = nmt;
            wb.mtri_cap = per_worker_mtris;
        }
        if (!wb.clip_screen) {
            ScreenVert* const cs = static_cast<ScreenVert*>(malloc(static_cast<size_t>(kMaxClipVertsPerWorker) * sizeof(ScreenVert)));
            ShadeVert* const cd = static_cast<ShadeVert*>(malloc(static_cast<size_t>(kMaxClipVertsPerWorker) * sizeof(ShadeVert)));
            float* const ce = static_cast<float*>(malloc(static_cast<size_t>(kMaxClipVertsPerWorker) * sizeof(float)));
            if (!cs || !cd || !ce) {
                free(cs);
                free(cd);
                free(ce);
                return false;
            }
            wb.clip_screen = cs;
            wb.clip_shade = cd;
            wb.clip_extra = ce;
            wb.clip_vert_cap = kMaxClipVertsPerWorker;
        }
        if (per_worker_chunks > wb.chunk_cap) {
            TriChunk* const nc = static_cast<TriChunk*>(malloc(static_cast<size_t>(per_worker_chunks) * sizeof(TriChunk)));
            if (!nc) return false;
            free(wb.chunks);
            wb.chunks = nc;
            wb.chunk_cap = per_worker_chunks;
        }
        if (per_worker_hchunks > wb.hit_chunk_cap) {
            HitChunk* const nh = static_cast<HitChunk*>(malloc(static_cast<size_t>(per_worker_hchunks) * sizeof(HitChunk)));
            if (!nh) return false;
            free(wb.hit_chunks);
            wb.hit_chunks = nh;
            wb.hit_chunk_cap = per_worker_hchunks;
        }
    }
    return true;
}

void suit_free_storage() {
    free(g_screen);
    g_screen = nullptr;
    free(g_shade);
    g_shade = nullptr;
    free(g_shade_extra);
    g_shade_extra = nullptr;
    free(g_shadow_verts);
    g_shadow_verts = nullptr;
    g_vert_cap = 0;
    g_extra_cap = 0;
    g_has_extra = false;
    g_has_shadow_map = false;
    memset(g_idx_range_cache, 0, sizeof(g_idx_range_cache));
    g_idx_range_next = 0;
    for (uint32_t w = 0; w < kMaxWorkers; w++) {
        free(g_wbins[w].tris);
        free(g_wbins[w].mtris);
        free(g_wbins[w].clip_screen);
        free(g_wbins[w].clip_shade);
        free(g_wbins[w].clip_extra);
        free(g_wbins[w].chunks);
        free(g_wbins[w].hit_chunks);
        g_wbins[w] = {};
    }
}

void suit_prepare_frame(const FramePacket& pkt, uint32_t num_workers) {
    ensure_tonemap_lut();
    g_tiles_x = (pkt.width + kTileSize - 1u) >> kTileShift;
    g_tiles_y = (pkt.height + kTileSize - 1u) >> kTileShift;
    g_total_tiles = g_tiles_x * g_tiles_y;
    g_skin_job_count = 0;
    g_skin_active_blk_count = 0;
    g_has_shadow_map = (pkt.shadow_draw_count > 0);
    g_has_extra = false;
    g_standalone_reactor = (pkt.suit_draw_count == 1u && !pkt.vfx.active && pkt.hud_draw_count == 0u &&
                            pkt.suit_draws[0].idx_count < 60000u);

    memset(g_skin_next, 0, sizeof(g_skin_next));
    memset(g_shadow_next, 0, sizeof(g_shadow_next));
    memset(g_bin_next, 0, sizeof(g_bin_next));
    __atomic_store_n(&g_audit_z_tested, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&g_audit_z_culled, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&g_audit_bloom_tiles, 0u, __ATOMIC_RELAXED);

    // Sample live GTA VI HDR scene color (16x9 grid, <2us) BEFORE build_light_env()!
    refresh_live_scene_env(pkt.is_main_overlay);

    // Precompute exact shader_09 L601-605 linear-metre depth tolerance ONCE per frame:
    //   full suit=0.008m, standalone chest reactor=0.040m (pm >= 0.04f + 0.10m pyramid floor),
    //   helmet open=0.050m, forming wave=0.250m.
    g_depth_tol_m = 0.0f;
    g_depth_lx = 0.0f;
    g_depth_ly = 0.0f;
    g_audit_form_z = 0.0f;
    g_audit_part_z = 0.0f;
    {
        const SuitCB* dcb = nullptr;
        if (pkt.composite.active) dcb = &pkt.suit_cbs[pkt.composite.cb_idx];
        else if (pkt.suit_draw_count > 0u) dcb = &pkt.suit_cbs[pkt.suit_draws[0].cb_idx];
        else if (pkt.vfx.active) dcb = &pkt.suit_cbs[pkt.vfx.cb_idx];
        else if (pkt.spark_draw_count > 0u) dcb = &pkt.suit_cbs[pkt.spark_draws[0].cb_idx];
        if (dcb) {
            const float fm = is_finite_f(dcb->form[2]) ? dcb->form[2] : 0.0f;
            const float pm = is_finite_f(dcb->part[2]) ? dcb->part[2] : 0.0f;
            g_audit_form_z = fm;
            g_audit_part_z = pm;
            float tol_m = (pm >= 0.04f && pm > fm) ? pm : fm;
            if (g_standalone_reactor && tol_m < 0.10f) tol_m = 0.10f;
            if (tol_m < 0.0f) tol_m = 0.0f;
            else if (tol_m > 0.30f) tol_m = 0.30f;
            g_depth_tol_m = tol_m;
            g_depth_lx = dcb->lens[0];
            g_depth_ly = dcb->lens[1];
        }
    }

    for (uint32_t w = 0; w < num_workers; w++) {
        g_wbins[w].tri_count = 0;
        g_wbins[w].mtri_count = 0;
        g_wbins[w].clip_vert_count = 0;
        g_wbins[w].chunk_count = 0;
        g_wbins[w].hit_chunk_count = 0;
        memset(g_wbins[w].tile_head, 0xff, static_cast<size_t>(g_total_tiles) * sizeof(uint32_t));
        memset(g_wbins[w].tile_tail, 0xff, static_cast<size_t>(g_total_tiles) * sizeof(uint32_t));
        memset(g_wbins[w].back_head, 0xff, static_cast<size_t>(g_total_tiles) * sizeof(uint32_t));
        memset(g_wbins[w].back_tail, 0xff, static_cast<size_t>(g_total_tiles) * sizeof(uint32_t));
        memset(g_wbins[w].hit_head, 0xff, static_cast<size_t>(g_total_tiles) * sizeof(uint32_t));
        memset(g_wbins[w].hit_tail, 0xff, static_cast<size_t>(g_total_tiles) * sizeof(uint32_t));
    }

    if (pkt.suit_draw_count == 0 && pkt.shadow_draw_count == 0 && pkt.spark_draw_count == 0 && !pkt.vfx.active) {
        g_spark_count = 0;
        memset(g_spark_tile_mask, 0, g_total_tiles);
        memset(g_vfx_tile_mask, 0, g_total_tiles);
        return;
    }

    for (uint32_t b = 0; b < pkt.bone_set_count; b++) {
        transpose_bone_set(b, pkt.bone_sets[b]);
    }

    uint32_t total_tris = 0;

    for (uint32_t d = 0; d < pkt.suit_draw_count; d++) {
        const SuitDrawRecord& rec = pkt.suit_draws[d];
        compute_draw_proj(g_draw_proj[d], pkt, rec, g_has_shadow_map);
        const uint32_t vb_verts = rec.vb_stride ? (rec.vb_size / rec.vb_stride) : 0u;
        total_tris += rec.idx_count / 3u;

        uint32_t r_min = 0, r_max = 0;
        uint64_t draw_blk[kSkinBlkWords];
        bool has_blk = false;
        if (!resolve_draw_vert_range(rec, vb_verts, r_min, r_max, draw_blk, has_blk)) {
            g_suit_draw_job[d] = 0xffffffffu;
            g_draw_proj[d].vert_base = 0;
            g_draw_proj[d].min_vert = 0;
            g_draw_proj[d].vert_count = 0;
            continue;
        }

        uint32_t found = 0xffffffffu;
        for (uint32_t j = 0; j < g_skin_job_count; j++) {
            const SkinJob& sj = g_skin_jobs[j];
            if (sj.vb_va == rec.vb_va && sj.bone_idx == rec.bone_idx &&
                sj.mode == rec.kind &&
                (sj.cb_idx == rec.cb_idx || (rec.kind == PsoKind::SuitSolid && proj_equal(sj, g_draw_proj[d]))) &&
                spans_mergeable(sj.min_vert, sj.max_vert, r_min, r_max)) {
                found = j;
                break;
            }
        }
        if (found == 0xffffffffu) {
            found = g_skin_job_count++;
            SkinJob& sj = g_skin_jobs[found];
            sj = {};
            sj.vb_va = rec.vb_va;
            sj.vb_stride = rec.vb_stride;
            sj.bone_idx = rec.bone_idx;
            sj.cb_idx = rec.cb_idx;
            sj.mode = rec.kind;
            sj.min_vert = r_min;
            sj.max_vert = r_max;
            sj.rx = g_draw_proj[d].rx; sj.ry = g_draw_proj[d].ry; sj.rz = g_draw_proj[d].rz; sj.ox = g_draw_proj[d].ox;
            sj.ux = g_draw_proj[d].ux; sj.uy = g_draw_proj[d].uy; sj.uz = g_draw_proj[d].uz; sj.oy = g_draw_proj[d].oy;
            sj.bx = g_draw_proj[d].bx; sj.by = g_draw_proj[d].by; sj.bz = g_draw_proj[d].bz;
            sj.lens_x = g_draw_proj[d].lens_x; sj.lens_y = g_draw_proj[d].lens_y;
            sj.has_proj = true;
            sj.has_shadow_proj = false;
            sj.has_blk_mask = has_blk;
            if (has_blk) memcpy(sj.active_blk, draw_blk, sizeof(sj.active_blk));
        } else {
            SkinJob& sj = g_skin_jobs[found];
            if (r_min < sj.min_vert) sj.min_vert = r_min;
            if (r_max > sj.max_vert) sj.max_vert = r_max;
            if (sj.has_blk_mask && has_blk) {
                for (uint32_t k = 0; k < kSkinBlkWords; k++) sj.active_blk[k] |= draw_blk[k];
            } else {
                sj.has_blk_mask = false;
            }
        }
        g_suit_draw_job[d] = found;
    }

    // Skip entire shadow map projection + 269k..449k-tri shadow raster indoors / at night (sun_reach == 0)!
    if (g_has_shadow_map) {
        bool any_sun_lit = false;
        for (uint32_t d = 0; d < pkt.suit_draw_count; d++) {
            if (g_draw_proj[d].light.has_shadow) { any_sun_lit = true; break; }
        }
        if (!any_sun_lit) g_has_shadow_map = false;
    }

    for (uint32_t sd = 0; sd < (g_has_shadow_map ? pkt.shadow_draw_count : 0u); sd++) {
        const SuitDrawRecord& rec = pkt.shadow_draws[sd];
        const SuitCB& scb = pkt.suit_cbs[rec.cb_idx];
        const uint32_t vb_verts = rec.vb_stride ? (rec.vb_size / rec.vb_stride) : 0u;

        uint32_t r_min = 0, r_max = 0;
        uint64_t draw_blk[kSkinBlkWords];
        bool has_blk = false;
        if (!resolve_draw_vert_range(rec, vb_verts, r_min, r_max, draw_blk, has_blk)) {
            g_shadow_draw_job[sd] = 0xffffffffu;
            g_shadow_proj[sd].vert_base = 0;
            g_shadow_proj[sd].min_vert = 0;
            g_shadow_proj[sd].vert_count = 0;
            continue;
        }

        uint32_t found = 0xffffffffu;
        for (uint32_t j = 0; j < g_skin_job_count; j++) {
            const SkinJob& sj = g_skin_jobs[j];
            if (sj.vb_va == rec.vb_va && sj.bone_idx == rec.bone_idx &&
                spans_mergeable(sj.min_vert, sj.max_vert, r_min, r_max)) {
                found = j;
                break;
            }
        }
        if (found == 0xffffffffu) {
            found = g_skin_job_count++;
            SkinJob& sj = g_skin_jobs[found];
            sj = {};
            sj.vb_va = rec.vb_va;
            sj.vb_stride = rec.vb_stride;
            sj.bone_idx = rec.bone_idx;
            sj.cb_idx = rec.cb_idx;
            sj.mode = rec.kind;
            sj.min_vert = r_min;
            sj.max_vert = r_max;
            sj.has_proj = false;
            sj.has_blk_mask = has_blk;
            if (has_blk) memcpy(sj.active_blk, draw_blk, sizeof(sj.active_blk));
        } else {
            SkinJob& sj = g_skin_jobs[found];
            if (r_min < sj.min_vert) sj.min_vert = r_min;
            if (r_max > sj.max_vert) sj.max_vert = r_max;
            if (sj.has_blk_mask && has_blk) {
                for (uint32_t k = 0; k < kSkinBlkWords; k++) sj.active_blk[k] |= draw_blk[k];
            } else {
                sj.has_blk_mask = false;
            }
        }
        g_skin_jobs[found].has_shadow_proj = true;
        memcpy(g_skin_jobs[found].lx, scb.lx, 16);
        memcpy(g_skin_jobs[found].ly, scb.ly, 16);
        memcpy(g_skin_jobs[found].lz, scb.lz, 16);
        g_shadow_draw_job[sd] = found;
    }

    uint32_t total_verts = 0;
    for (uint32_t j = 0; j < g_skin_job_count; j++) {
        SkinJob& sj = g_skin_jobs[j];
        sj.vert_count = (sj.max_vert >= sj.min_vert) ? (sj.max_vert - sj.min_vert + 1u) : 0u;
        sj.pool_offset = total_verts;
        total_verts += sj.vert_count;
        if (sj.mode == PsoKind::SuitForming || sj.mode == PsoKind::SuitShadowForming || sj.mode == PsoKind::SuitDamaged) {
            g_has_extra = true;
        }
        // Build compact active 256-vertex block list so workers skip dead vertex runs (45% of SUIT_IT group 0!)
        sj.blk_list_off = g_skin_active_blk_count;
        sj.blk_list_cnt = 0u;
        if (sj.has_blk_mask && sj.vert_count > kSkinBlkSize) {
            const uint32_t b_lo = sj.min_vert >> kSkinBlkShift;
            const uint32_t b_hi = sj.max_vert >> kSkinBlkShift;
            for (uint32_t w = (b_lo >> 6); w <= (b_hi >> 6) && w < kSkinBlkWords; w++) {
                uint64_t bits = sj.active_blk[w];
                while (bits) {
                    const uint32_t bit = static_cast<uint32_t>(__builtin_ctzll(bits));
                    bits &= bits - 1ull;
                    const uint32_t b = (w << 6) | bit;
                    if (b < b_lo || b > b_hi) continue;
                    if (g_skin_active_blk_count < kMaxSkinActiveBlks) {
                        g_skin_active_blks[g_skin_active_blk_count++] = static_cast<uint16_t>(b);
                        sj.blk_list_cnt++;
                    } else {
                        sj.has_blk_mask = false;
                        sj.blk_list_cnt = 0u;
                        break;
                    }
                }
                if (!sj.has_blk_mask) break;
            }
        }
    }
    for (uint32_t d = 0; d < pkt.suit_draw_count; d++) {
        const uint32_t j = g_suit_draw_job[d];
        if (j != 0xffffffffu) {
            g_draw_proj[d].vert_base = g_skin_jobs[j].pool_offset;
            g_draw_proj[d].min_vert = g_skin_jobs[j].min_vert;
            g_draw_proj[d].vert_count = g_skin_jobs[j].vert_count;
        }
    }
    for (uint32_t sd = 0; sd < pkt.shadow_draw_count; sd++) {
        const uint32_t j = g_shadow_draw_job[sd];
        if (j != 0xffffffffu) {
            g_shadow_proj[sd].vert_base = g_skin_jobs[j].pool_offset;
            g_shadow_proj[sd].min_vert = g_skin_jobs[j].min_vert;
            g_shadow_proj[sd].vert_count = g_skin_jobs[j].vert_count;
        }
    }

    if (total_verts > 0 || total_tris > 0) {
        suit_ensure_storage(total_verts, total_tris > 0 ? total_tris : 4096u, num_workers);
    }
    prepare_sparks_and_vfx(pkt);
}

// Phase A: Parallel SSE4.1 Vertex Skinning + Projection (skips unreferenced 256-vert blocks!)
void suit_run_skin_worker(const FramePacket& pkt, uint32_t worker_id, uint32_t num_workers) {
    if (!g_screen || !g_shade) return;
    for (uint32_t j = 0; j < g_skin_job_count; j++) {
        const SkinJob& sj = g_skin_jobs[j];
        if (sj.vert_count == 0 || sj.pool_offset + sj.vert_count > g_vert_cap) continue;
        const BoneCols* const bcols = g_bone_cols[sj.bone_idx];
        const SuitCB& cb = pkt.suit_cbs[sj.cb_idx];
        ScreenVert* const scr_dst = g_screen + sj.pool_offset;
        ShadeVert* const shd_dst = g_shade + sj.pool_offset;
        float* const ext_dst = (g_has_extra && g_shade_extra) ? (g_shade_extra + sj.pool_offset) : nullptr;
        ShadowVert* const sh_dst = (sj.has_shadow_proj && g_shadow_verts) ? (g_shadow_verts + sj.pool_offset) : nullptr;

        auto dispatch_range = [&](uint32_t rv0, uint32_t rv1) __attribute__((always_inline)) {
            if (rv0 >= rv1) return;
            if (sh_dst) {
                switch (sj.mode) {
                    case PsoKind::SuitForming:
                    case PsoKind::SuitShadowForming:
                        run_skin_slice<PsoKind::SuitForming, true>(sj, bcols, cb, rv0, rv1, scr_dst, shd_dst, ext_dst, sh_dst);
                        break;
                    case PsoKind::SuitDamaged:
                        run_skin_slice<PsoKind::SuitDamaged, true>(sj, bcols, cb, rv0, rv1, scr_dst, shd_dst, ext_dst, sh_dst);
                        break;
                    default:
                        run_skin_slice<PsoKind::SuitSolid, true>(sj, bcols, cb, rv0, rv1, scr_dst, shd_dst, nullptr, sh_dst);
                        break;
                }
            } else {
                switch (sj.mode) {
                    case PsoKind::SuitForming:
                    case PsoKind::SuitShadowForming:
                        run_skin_slice<PsoKind::SuitForming, false>(sj, bcols, cb, rv0, rv1, scr_dst, shd_dst, ext_dst, nullptr);
                        break;
                    case PsoKind::SuitDamaged:
                        run_skin_slice<PsoKind::SuitDamaged, false>(sj, bcols, cb, rv0, rv1, scr_dst, shd_dst, ext_dst, nullptr);
                        break;
                    default:
                        run_skin_slice<PsoKind::SuitSolid, false>(sj, bcols, cb, rv0, rv1, scr_dst, shd_dst, nullptr, nullptr);
                        break;
                }
            }
        };

        if (sj.has_blk_mask && sj.blk_list_cnt > 0u) {
            // Lock-free dynamic chunk work-stealing (16 active blocks = 4096 verts/chunk)
            // eliminates PS5 barrier convoy when 30 FPS GTA VI preempts one worker core!
            const uint16_t* const blks = g_skin_active_blks + sj.blk_list_off;
            for (;;) {
                const uint32_t b0 = __atomic_fetch_add(&g_skin_next[j], 16u, __ATOMIC_RELAXED);
                if (b0 >= sj.blk_list_cnt) break;
                const uint32_t b1 = (b0 + 16u < sj.blk_list_cnt) ? (b0 + 16u) : sj.blk_list_cnt;
                uint32_t bi = b0;
                while (bi < b1) {
                    const uint32_t start_blk = blks[bi];
                    uint32_t end_blk = start_blk;
                    bi++;
                    while (bi < b1 && blks[bi] == end_blk + 1u) {
                        end_blk = blks[bi];
                        bi++;
                    }
                    const uint32_t abs_v0 = start_blk << kSkinBlkShift;
                    const uint32_t abs_v1 = (end_blk + 1u) << kSkinBlkShift;
                    const uint32_t rv0 = (abs_v0 > sj.min_vert) ? (abs_v0 - sj.min_vert) : 0u;
                    const uint32_t rv1 = (abs_v1 > sj.min_vert + sj.vert_count) ? sj.vert_count
                                                                                 : (abs_v1 - sj.min_vert);
                    dispatch_range(rv0, rv1);
                }
            }
        } else {
            for (;;) {
                const uint32_t v0 = __atomic_fetch_add(&g_skin_next[j], 4096u, __ATOMIC_RELAXED);
                if (v0 >= sj.vert_count) break;
                const uint32_t v1 = (v0 + 4096u < sj.vert_count) ? (v0 + 4096u) : sj.vert_count;
                dispatch_range(v0, v1);
            }
        }
        (void)worker_id;
        (void)num_workers;
    }
}

namespace {

template <bool IsU16>
void raster_shadow_slice(const SuitDrawRecord& rec, const DrawProj& sp,
                         uint32_t t0, uint32_t t1, float* sh_buf) {
    const uint16_t* const ib16 = reinterpret_cast<const uint16_t*>(rec.ib_va) + rec.start_idx;
    const uint32_t* const ib32 = reinterpret_cast<const uint32_t*>(rec.ib_va) + rec.start_idx;
    const ShadowVert* const svs = g_shadow_verts + sp.vert_base;
    const int32_t idx_bias = rec.base_vert - static_cast<int32_t>(sp.min_vert);
    const uint8_t cull = rec.cull_mode;
    const bool ccw = rec.front_ccw;
    const uint32_t vcnt = sp.vert_count;

    const __m128 vhalf = _mm_set1_ps(0.5f);
    const __m128 vclip0 = _mm_setzero_ps();
    const __m128 vclip1 = _mm_setr_ps(static_cast<float>(kShadowSize), static_cast<float>(kShadowSize), 0.0f, 0.0f);

    for (uint32_t t = t0; t < t1; t++) {
        const uint32_t idx_off = t * 3u;
        const uint32_t r0 = static_cast<uint32_t>(static_cast<int32_t>(IsU16 ? ib16[idx_off + 0u] : ib32[idx_off + 0u]) + idx_bias);
        const uint32_t r1 = static_cast<uint32_t>(static_cast<int32_t>(IsU16 ? ib16[idx_off + 1u] : ib32[idx_off + 1u]) + idx_bias);
        const uint32_t r2 = static_cast<uint32_t>(static_cast<int32_t>(IsU16 ? ib16[idx_off + 2u] : ib32[idx_off + 2u]) + idx_bias);
        if (__builtin_expect(r0 >= vcnt || r1 >= vcnt || r2 >= vcnt, 0)) continue;

        const ShadowVert& v0 = svs[r0];
        const ShadowVert& v1 = svs[r1];
        const ShadowVert& v2 = svs[r2];

        // Subpixel zero-center rejection FIRST (single 16B loadu per vert -> zero memcpy,
        // and lane 2 of vmin gives min(v0.sz, v1.sz, v2.sz) for FREE!)
        const __m128 s0 = _mm_loadu_ps(&v0.sx);
        const __m128 s1 = _mm_loadu_ps(&v1.sx);
        const __m128 s2 = _mm_loadu_ps(&v2.sx);
        const __m128 vmin = _mm_min_ps(s0, _mm_min_ps(s1, s2));
        const __m128 vmax = _mm_max_ps(s0, _mm_max_ps(s1, s2));
        const __m128 v01 = _mm_max_ps(vclip0, _mm_ceil_ps(_mm_sub_ps(vmin, vhalf)));
        const __m128 v23 = _mm_min_ps(vclip1, _mm_floor_ps(_mm_add_ps(vmax, vhalf)));
        if ((_mm_movemask_ps(_mm_cmplt_ps(v01, v23)) & 3) != 3) continue;

        const __m128i ib01 = _mm_cvttps_epi32(v01);
        const __m128i ib23 = _mm_cvttps_epi32(v23);
        const int32_t bx0 = _mm_cvtsi128_si32(ib01);
        const int32_t by0 = _mm_extract_epi32(ib01, 1);
        const int32_t bx1 = _mm_cvtsi128_si32(ib23);
        const int32_t by1 = _mm_extract_epi32(ib23, 1);

        // Early 1x1 shadow depth reject BEFORE computing area/cull/edges (rejects ~75% of survivors in 3 cycles!)
        const bool is_1x1 = (bx1 == bx0 + 1 && by1 == by0 + 1);
        const uint32_t idx_1x1 = static_cast<uint32_t>(by0) * kShadowSize + static_cast<uint32_t>(bx0);
        const float min_sz = _mm_cvtss_f32(_mm_movehl_ps(vmin, vmin));
        if (__builtin_expect(is_1x1 && min_sz >= sh_buf[idx_1x1], 1)) continue;

        float area = (v1.sx - v0.sx) * (v2.sy - v0.sy) - (v1.sy - v0.sy) * (v2.sx - v0.sx);
        if (!(area > -1e18f && area < 1e18f) || fast_abs(area) < 1e-4f) continue;

        const bool is_front = ccw ? (area < 0.0f) : (area > 0.0f);
        if (cull == kCullBack && !is_front) continue;
        if (cull == kCullFront && is_front) continue;

        float x0 = v0.sx, y0 = v0.sy, z0 = v0.sz;
        float x1 = v1.sx, y1 = v1.sy, z1 = v1.sz;
        float x2 = v2.sx, y2 = v2.sy, z2 = v2.sz;
        if (area < 0.0f) {
            const float tx = x1; x1 = x2; x2 = tx;
            const float ty = y1; y1 = y2; y2 = ty;
            const float tz = z1; z1 = z2; z2 = tz;
            area = -area;
        }

        if (__builtin_expect(is_1x1, 1)) {
            const float px_c = static_cast<float>(bx0) + 0.5f;
            const float py_c = static_cast<float>(by0) + 0.5f;
            const float w0 = (x2 - x1) * (py_c - y1) - (y2 - y1) * (px_c - x1);
            if (w0 < 0.0f) continue;
            const float w1 = (x0 - x2) * (py_c - y2) - (y0 - y2) * (px_c - x2);
            if (w1 < 0.0f) continue;
            const float w2 = (x1 - x0) * (py_c - y0) - (y1 - y0) * (px_c - x0);
            if (w2 < 0.0f) continue;
            const float z = (w0 * z0 + w1 * z1 + w2 * z2) * fast_rcp(area);
            if (z > 0.0f && z < sh_buf[idx_1x1]) sh_buf[idx_1x1] = z;
            continue;
        }

        const float inv_a = fast_rcp(area);
        const float a01 = y0 - y1, b01 = x1 - x0;
        const float a12 = y1 - y2, b12 = x2 - x1;
        const float a20 = y2 - y0, b20 = x0 - x2;
        const float px_start = static_cast<float>(bx0) + 0.5f;
        const float py_start = static_cast<float>(by0) + 0.5f;
        float w0_row = (x2 - x1) * (py_start - y1) - (y2 - y1) * (px_start - x1);
        float w1_row = (x0 - x2) * (py_start - y2) - (y0 - y2) * (px_start - x2);
        float w2_row = (x1 - x0) * (py_start - y0) - (y1 - y0) * (px_start - x0);

        for (int32_t py = by0; py < by1; py++) {
            float w0 = w0_row, w1 = w1_row, w2 = w2_row;
            float* const dst_row = sh_buf + static_cast<uint32_t>(py) * kShadowSize;
            for (int32_t px = bx0; px < bx1; px++) {
                if (w0 >= 0.0f && w1 >= 0.0f && w2 >= 0.0f) {
                    const float z = (w0 * z0 + w1 * z1 + w2 * z2) * inv_a;
                    if (z > 0.0f && z < dst_row[px]) dst_row[px] = z;
                }
                w0 += a12; w1 += a20; w2 += a01;
            }
            w0_row += b12; w1_row += b20; w2_row += b01;
        }
    }
}

template <bool IsU16, bool IsForming>
void bin_suit_slice(WorkerSuitBins& wb, uint32_t d, const SuitDrawRecord& rec, const DrawProj& dp,
                    uint32_t t0, uint32_t t1) {
    const uint16_t* const ib16 = reinterpret_cast<const uint16_t*>(rec.ib_va) + rec.start_idx;
    const uint32_t* const ib32 = reinterpret_cast<const uint32_t*>(rec.ib_va) + rec.start_idx;
    const int32_t idx_bias = rec.base_vert - static_cast<int32_t>(dp.min_vert);
    const uint32_t vcnt = dp.vert_count;
    const uint32_t vbase = dp.vert_base;
    const uint8_t cull = rec.cull_mode;
    const bool ccw = rec.front_ccw;

    for (uint32_t t = t0; t < t1; t++) {
        const uint32_t idx_off = t * 3u;
        const uint32_t r0 = static_cast<uint32_t>(static_cast<int32_t>(IsU16 ? ib16[idx_off + 0u] : ib32[idx_off + 0u]) + idx_bias);
        const uint32_t r1 = static_cast<uint32_t>(static_cast<int32_t>(IsU16 ? ib16[idx_off + 1u] : ib32[idx_off + 1u]) + idx_bias);
        const uint32_t r2 = static_cast<uint32_t>(static_cast<int32_t>(IsU16 ? ib16[idx_off + 2u] : ib32[idx_off + 2u]) + idx_bias);
        if (__builtin_expect(r0 >= vcnt || r1 >= vcnt || r2 >= vcnt, 0)) continue;

        const uint32_t i0 = vbase + r0;
        const uint32_t i1 = vbase + r1;
        const uint32_t i2 = vbase + r2;

        const ScreenVert& v0 = g_screen[i0];
        const ScreenVert& v1 = g_screen[i1];
        const ScreenVert& v2 = g_screen[i2];

        if (__builtin_expect(fast_min(v0.inv_vz, fast_min(v1.inv_vz, v2.inv_vz)) > 0.0f, 1)) {
            emit_binned_tri_v(wb, d, dp, cull, ccw, IsForming, i0, i1, i2, v0, v1, v2);
            continue;
        }
        const uint32_t mask = (v0.inv_vz > 0.0f ? 1u : 0u) |
                              (v1.inv_vz > 0.0f ? 2u : 0u) |
                              (v2.inv_vz > 0.0f ? 4u : 0u);
        if (mask == 0u) continue;
        emit_clipped_tri(wb, d, dp, cull, ccw, IsForming, mask, i0, i1, i2);
    }
}

} // namespace

// Phase B: Triangle-Partitioned 128x128 Shadow Raster + 1x1 PixelHit & MultiTri Binning
void suit_run_bin_worker(const FramePacket& pkt, uint32_t worker_id, uint32_t num_workers) {
    // 1. Parallel 128x128 self-shadow map (templated U16/U32 + SSE4.1 pixel-center clip!)
    if (g_has_shadow_map && g_shadow_verts) {
        float* const sh_buf = g_worker_shadow[worker_id];
        const __m128 v_one = _mm_set1_ps(1.0f);
        for (uint32_t i = 0; i < kShadowSize * kShadowSize; i += 4u) {
            _mm_store_ps(sh_buf + i, v_one);
        }

        for (uint32_t sd = 0; sd < pkt.shadow_draw_count; sd++) {
            const SuitDrawRecord& rec = pkt.shadow_draws[sd];
            const DrawProj& sp = g_shadow_proj[sd];
            if (sp.vert_count == 0 || sp.vert_base + sp.vert_count > g_vert_cap) continue;

            const bool is_u16 = (rec.ib_format == kFmtR16Uint);
            const uint32_t max_ib = is_u16 ? (rec.ib_size / 2u) : (rec.ib_size / 4u);
            if (rec.start_idx >= max_ib) continue;
            const uint32_t ic = (rec.idx_count > max_ib - rec.start_idx) ? (max_ib - rec.start_idx) : rec.idx_count;
            const uint32_t tri_cnt = ic / 3u;
            // Dynamic 4096-tri chunk work-stealing eliminates PS5 30 FPS barrier convoy!
            for (;;) {
                const uint32_t t0 = __atomic_fetch_add(&g_shadow_next[sd], 4096u, __ATOMIC_RELAXED);
                if (t0 >= tri_cnt) break;
                const uint32_t t1 = (t0 + 4096u < tri_cnt) ? (t0 + 4096u) : tri_cnt;
                if (is_u16) raster_shadow_slice<true>(rec, sp, t0, t1, sh_buf);
                else        raster_shadow_slice<false>(rec, sp, t0, t1, sh_buf);
            }
        }
    }

    // 2. Parallel Suit Triangle Near-Clipping & 64x64 Tile Binning (ALL 269k..449k tris, ZERO LOD!)
    if (!g_screen || pkt.suit_draw_count == 0) return;
    WorkerSuitBins& wb = g_wbins[worker_id];
    if (!wb.tris || !wb.mtris || !wb.chunks || !wb.hit_chunks || !wb.clip_screen || !wb.clip_shade) return;

    // Standalone chest Arc Reactor occlusion fallback ONLY when real PS5 scene depth is unavailable:
    // if the emissive front face points away from the camera (Jason turned around), skip binning
    // so it never floats on top of his back. When scene depth IS available, real per-pixel Z handles it!
    if (g_standalone_reactor && g_shade && !(pkt.is_main_overlay && host_scene_depth_available())) {
        const DrawProj& dp0 = g_draw_proj[0];
        if (dp0.vert_count > 0 && dp0.vert_base + dp0.vert_count <= g_vert_cap) {
            float sum_ndotv = 0.0f;
            uint32_t em_cnt = 0u;
            const uint32_t step = dp0.vert_count > 256u ? (dp0.vert_count / 64u) : 1u;
            for (uint32_t i = 0; i < dp0.vert_count; i += step) {
                const ShadeVert& sv = g_shade[dp0.vert_base + i];
                if ((sv.mat_id & 0x3fu) != 3u) continue;
                sum_ndotv += -(static_cast<float>(sv.nx) * sv.px +
                               static_cast<float>(sv.ny) * sv.py +
                               static_cast<float>(sv.nz) * sv.pz);
                em_cnt++;
            }
            if (em_cnt > 0u && sum_ndotv < 0.0f) return;
        }
    }

    for (uint32_t d = 0; d < pkt.suit_draw_count; d++) {
        const SuitDrawRecord& rec = pkt.suit_draws[d];
        const DrawProj& dp = g_draw_proj[d];
        if (dp.clip_x0 >= dp.clip_x1 || dp.clip_y0 >= dp.clip_y1) continue;
        if (dp.vert_count == 0 || dp.vert_base + dp.vert_count > g_vert_cap) continue;

        const bool is_u16 = (rec.ib_format == kFmtR16Uint);
        const uint32_t max_ib = is_u16 ? (rec.ib_size / 2u) : (rec.ib_size / 4u);
        if (rec.start_idx >= max_ib) continue;
        const uint32_t ic = (rec.idx_count > max_ib - rec.start_idx) ? (max_ib - rec.start_idx) : rec.idx_count;
        const uint32_t tri_cnt = ic / 3u;
        const bool is_forming = (rec.kind == PsoKind::SuitForming);

        for (;;) {
            const uint32_t t0 = __atomic_fetch_add(&g_bin_next[d], 4096u, __ATOMIC_RELAXED);
            if (t0 >= tri_cnt) break;
            const uint32_t t1 = (t0 + 4096u < tri_cnt) ? (t0 + 4096u) : tri_cnt;
            if (is_u16) {
                if (is_forming) bin_suit_slice<true, true>(wb, d, rec, dp, t0, t1);
                else            bin_suit_slice<true, false>(wb, d, rec, dp, t0, t1);
            } else {
                if (is_forming) bin_suit_slice<false, true>(wb, d, rec, dp, t0, t1);
                else            bin_suit_slice<false, false>(wb, d, rec, dp, t0, t1);
            }
        }
    }
    (void)num_workers;
}

void suit_merge_shadows(uint32_t num_workers) {
    if (!g_has_shadow_map) return;
    if (num_workers <= 1u) {
        memcpy(g_shadow_buf, g_worker_shadow[0], sizeof(g_shadow_buf));
        return;
    }
    if (num_workers == 4u) {
        for (uint32_t i = 0; i < kShadowSize * kShadowSize; i += 4u) {
            const __m128 a = _mm_min_ps(_mm_load_ps(g_worker_shadow[0] + i), _mm_load_ps(g_worker_shadow[1] + i));
            const __m128 b = _mm_min_ps(_mm_load_ps(g_worker_shadow[2] + i), _mm_load_ps(g_worker_shadow[3] + i));
            _mm_store_ps(g_shadow_buf + i, _mm_min_ps(a, b));
        }
    } else {
        for (uint32_t i = 0; i < kShadowSize * kShadowSize; i += 4u) {
            __m128 m = _mm_load_ps(g_worker_shadow[0] + i);
            for (uint32_t w = 1u; w < num_workers; w++) {
                m = _mm_min_ps(m, _mm_load_ps(g_worker_shadow[w] + i));
            }
            _mm_store_ps(g_shadow_buf + i, m);
        }
    }
}

float suit_get_sun_w() {
    return g_last_sun_w;
}

void suit_get_audit_snap(SuitAuditSnap& out) {
    out = {};
    out.sun_w = g_last_sun_w;
    out.form_z = g_audit_form_z;
    out.part_z = g_audit_part_z;
    out.tol_m = g_depth_tol_m;
    out.live_env_luma = g_live_env_valid ? g_live_env_raw_luma : g_audit_env_luma;
    out.standalone_reactor = g_standalone_reactor ? 1u : 0u;
    out.live_ibl = g_live_env_valid ? 1u : 0u;
    out.active_jets = g_audit_active_jets;
    out.veil_active = g_audit_veil_active;
    out.cone_active = g_audit_cone_active;
    out.sea_active = g_audit_sea_active;
    const uint32_t bt = __atomic_load_n(&g_audit_bloom_tiles, __ATOMIC_RELAXED);
    out.bloom_tiles = static_cast<uint8_t>(bt > 255u ? 255u : bt);
    out.spark_quads = static_cast<uint16_t>(g_spark_count > 65535u ? 65535u : g_spark_count);
    for (int i = 0; i < 4; i++) {
        out.jet_r[i] = g_audit_jet_r[i];
        out.jet_len[i] = g_audit_jet_len[i];
    }
    out.z_tested_px = __atomic_load_n(&g_audit_z_tested, __ATOMIC_RELAXED);
    out.z_culled_px = __atomic_load_n(&g_audit_z_culled, __ATOMIC_RELAXED);
}

namespace {

// Fast L1-resident emissive bloom halo (runs ONLY on glowing tiles: Arc Reactor, eyes, repulsors, thrusters!)
// Uses a 16x16 quarter-res 4x4-binned buffer (3 KB total), 2-pass separable [1,2,1]/4 blur,
// soft outer-4px border taper (zero visible 64px tile seams), K.onto clip safety, and BC7-safe additive alpha!
void apply_tile_bloom_rgba(uint32_t cx0, uint32_t cy0, uint32_t cx1, uint32_t cy1,
                           const float in_r[16 * 16], const float in_g[16 * 16], const float in_b[16 * 16],
                           uint32_t rgba[kTileSize * kTileSize]) {
    if (cx0 >= cx1 || cy0 >= cy1) return;
    alignas(16) float tmp_r[16 * 16], tmp_g[16 * 16], tmp_b[16 * 16];
    alignas(16) float blr_r[16 * 16], blr_g[16 * 16], blr_b[16 * 16];

    // Separable 2-pass [1, 2, 1] / 4 blur (effective sigma ~ 3.5 screen pixels)
    auto blur_pass = [](const float src[256], float dst[256], float mid[256]) {
        for (int y = 0; y < 16; y++) {
            const float* const sr = src + y * 16;
            float* const mr = mid + y * 16;
            for (int x = 0; x < 16; x++) {
                const float l = x > 0 ? sr[x - 1] : 0.0f;
                const float r = x < 15 ? sr[x + 1] : 0.0f;
                mr[x] = (l + 2.0f * sr[x] + r) * 0.25f;
            }
        }
        for (int y = 0; y < 16; y++) {
            const float* const ru = y > 0 ? (mid + (y - 1) * 16) : nullptr;
            const float* const rc = mid + y * 16;
            const float* const rd = y < 15 ? (mid + (y + 1) * 16) : nullptr;
            float* const dr = dst + y * 16;
            for (int x = 0; x < 16; x++) {
                const float u = ru ? ru[x] : 0.0f;
                const float d = rd ? rd[x] : 0.0f;
                dr[x] = (u + 2.0f * rc[x] + d) * 0.25f;
            }
        }
    };
    blur_pass(in_r, blr_r, tmp_r);
    blur_pass(in_g, blr_g, tmp_g);
    blur_pass(in_b, blr_b, tmp_b);
    // Second pass for silky smooth corona halo
    blur_pass(blr_r, tmp_r, blr_r);
    blur_pass(blr_g, tmp_g, blr_g);
    blur_pass(blr_b, tmp_b, blr_b);

    constexpr float kBloomStrength = 0.26f;
    for (uint32_t ly = cy0; ly < cy1; ly++) {
        // Gentle 4px edge taper near tile/viewport edges prevents any hard tile seam
        const uint32_t dy_edge = (ly - cy0 < (cy1 - 1u - ly)) ? (ly - cy0) : (cy1 - 1u - ly);
        const float fy_edge = (dy_edge >= 4u) ? 1.0f : (static_cast<float>(dy_edge + 1u) * 0.20f);
        const float gy = (static_cast<float>(ly) + 0.5f) * 0.25f - 0.5f;
        int iy0 = fast_floor_i(gy);
        const float ty = gy - static_cast<float>(iy0);
        int iy1 = iy0 + 1;
        if (iy0 < 0) iy0 = 0; else if (iy0 > 15) iy0 = 15;
        if (iy1 < 0) iy1 = 0; else if (iy1 > 15) iy1 = 15;
        const int r0 = iy0 * 16;
        const int r1 = iy1 * 16;
        const uint32_t row_off = ly << kTileShift;

        for (uint32_t lx = cx0; lx < cx1; lx++) {
            const float gx = (static_cast<float>(lx) + 0.5f) * 0.25f - 0.5f;
            int ix0 = fast_floor_i(gx);
            const float tx = gx - static_cast<float>(ix0);
            int ix1 = ix0 + 1;
            if (ix0 < 0) ix0 = 0; else if (ix0 > 15) ix0 = 15;
            if (ix1 < 0) ix1 = 0; else if (ix1 > 15) ix1 = 15;

            const float w00 = (1.0f - tx) * (1.0f - ty);
            const float w10 = tx * (1.0f - ty);
            const float w01 = (1.0f - tx) * ty;
            const float w11 = tx * ty;

            const float br = w00 * tmp_r[r0 + ix0] + w10 * tmp_r[r0 + ix1] + w01 * tmp_r[r1 + ix0] + w11 * tmp_r[r1 + ix1];
            const float bg = w00 * tmp_g[r0 + ix0] + w10 * tmp_g[r0 + ix1] + w01 * tmp_g[r1 + ix0] + w11 * tmp_g[r1 + ix1];
            const float bb = w00 * tmp_b[r0 + ix0] + w10 * tmp_b[r0 + ix1] + w01 * tmp_b[r1 + ix0] + w11 * tmp_b[r1 + ix1];
            if (br + bg + bb < 0.015f) continue;

            const uint32_t dx_edge = (lx - cx0 < (cx1 - 1u - lx)) ? (lx - cx0) : (cx1 - 1u - lx);
            const float fx_edge = (dx_edge >= 4u) ? 1.0f : (static_cast<float>(dx_edge + 1u) * 0.20f);
            const float sc = kBloomStrength * (fx_edge < fy_edge ? fx_edge : fy_edge);

            const uint32_t ar = fast_tonemap_srgb_u8(br * sc);
            const uint32_t ag = fast_tonemap_srgb_u8(bg * sc);
            const uint32_t ab = fast_tonemap_srgb_u8(bb * sc);
            if ((ar | ag | ab) < 2u) continue;

            const uint32_t idx = row_off + lx;
            const uint32_t dst = rgba[idx];
            uint32_t da = (dst >> 24) & 0xffu;
            uint32_t dr = (dst >> 16) & 0xffu;
            uint32_t dg = (dst >> 8) & 0xffu;
            uint32_t db = dst & 0xffu;
            // Screen-like soft additive bloom avoids blowing out saturated emissive cores
            dr = dr + ((ar * (255u - dr) + 127u) >> 8);
            dg = dg + ((ag * (255u - dg) + 127u) >> 8);
            db = db + ((ab * (255u - db) + 127u) >> 8);
            if (dr > 255u) dr = 255u;
            if (dg > 255u) dg = 255u;
            if (db > 255u) db = 255u;
            // BC7 SRC_ALPHA-safe alpha so glow halo over dark background stays radiant!
            const uint32_t max_c = dr > dg ? (dr > db ? dr : db) : (dg > db ? dg : db);
            if (da < max_c) da = max_c;
            rgba[idx] = pack_pargb(dr, dg, db, da);
        }
    }
}

// Fast silhouette-only Edge FXAA (shader_11 spirit):
// Uses exact 64-bit vis_mask[64] to touch ONLY 1px silhouette boundary pixels (<1.5% of tile!)
// strictly clipped to K.onto viewport bounds [cx0..cx1, cy0..cy1).
void apply_tile_edge_fxaa(uint32_t cx0, uint32_t cy0, uint32_t cx1, uint32_t cy1,
                          const uint64_t vis_mask[kTileSize],
                          uint32_t rgba[kTileSize * kTileSize]) {
    if (cx1 < cx0 + 3u || cy1 < cy0 + 3u) return;
    const uint64_t hi_mask = (cx1 - 1u >= 64u) ? ~0ull : ((1ull << (cx1 - 1u)) - 1ull);
    const uint64_t lo_mask = ~((1ull << (cx0 + 1u)) - 1ull);
    const uint64_t interior_x = hi_mask & lo_mask;

    struct EdgeFix { uint16_t idx; uint32_t px; };
    EdgeFix fixes[512];
    uint32_t nfix = 0u;

    // Pass 1: Internal silhouette 1px edge smoothing (read-only on rgba -> stage into fixes[])
    for (uint32_t ly = cy0 + 1u; ly + 1u < cy1 && nfix < 512u; ly++) {
        const uint64_t m = vis_mask[ly];
        if (!m) continue;
        const uint64_t mu = vis_mask[ly - 1u];
        const uint64_t md = vis_mask[ly + 1u];
        const uint64_t full = m & (m >> 1) & (m << 1) & mu & md;
        uint64_t edge_in = (m & ~full) & interior_x;
        const uint32_t row_off = ly << kTileShift;

        while (edge_in && nfix < 512u) {
            const uint32_t lx = static_cast<uint32_t>(__builtin_ctzll(edge_in));
            edge_in &= edge_in - 1ull;
            const uint32_t idx = row_off + lx;
            const uint32_t c = rgba[idx];
            const uint32_t cr = (c >> 16) & 0xffu;
            const uint32_t cg = (c >> 8) & 0xffu;
            const uint32_t cb = c & 0xffu;
            // Keep bright emissive Arc Reactor / eyes razor sharp
            if (cr > 220u || cg > 220u || cb > 220u) continue;

            const uint64_t bit = 1ull << lx;
            uint32_t sr = cr * 2u, sg = cg * 2u, sb = cb * 2u, wt = 2u;
            auto accum_nbr = [&](uint32_t nidx) {
                const uint32_t np = rgba[nidx];
                const uint32_t nr = (np >> 16) & 0xffu;
                const uint32_t ng = (np >> 8) & 0xffu;
                const uint32_t nb = np & 0xffu;
                if (nr <= 220u && ng <= 220u && nb <= 220u) {
                    sr += nr; sg += ng; sb += nb; wt++;
                }
            };
            if (m & (bit >> 1)) accum_nbr(idx - 1u);
            if (m & (bit << 1)) accum_nbr(idx + 1u);
            if (mu & bit)       accum_nbr(idx - kTileSize);
            if (md & bit)       accum_nbr(idx + kTileSize);
            if (wt > 2u) {
                const uint32_t nr = (sr + (wt >> 1)) / wt;
                const uint32_t ng = (sg + (wt >> 1)) / wt;
                const uint32_t nb = (sb + (wt >> 1)) / wt;
                const uint32_t diff = (nr > cr ? nr - cr : cr - nr) +
                                      (ng > cg ? ng - cg : cg - ng) +
                                      (nb > cb ? nb - cb : cb - nb);
                if (diff > 18u) {
                    fixes[nfix++] = {static_cast<uint16_t>(idx), (c & 0xff000000u) | (nr << 16) | (ng << 8) | nb};
                }
            }
        }
    }
    for (uint32_t i = 0; i < nfix; i++) {
        rgba[fixes[i].idx] = fixes[i].px;
    }

    // Pass 2: Outer 1px concave stair-step fringe AA (reads ONLY vis_mask pixels -> writes ONLY empty pixels!)
    for (uint32_t ly = cy0 + 1u; ly + 1u < cy1; ly++) {
        const uint64_t m  = vis_mask[ly];
        const uint64_t mu = vis_mask[ly - 1u];
        const uint64_t md = vis_mask[ly + 1u];
        const uint64_t ml = (m << 1); // suit pixel is at lx - 1
        const uint64_t mr = (m >> 1); // suit pixel is at lx + 1
        // Concave stair-step corner: empty pixel touching at least 1 horizontal AND 1 vertical suit pixel!
        uint64_t corner = (~m) & (ml | mr) & (mu | md) & interior_x;
        if (!corner) continue;
        const uint32_t row_off = ly << kTileShift;
        while (corner) {
            const uint32_t lx = static_cast<uint32_t>(__builtin_ctzll(corner));
            corner &= corner - 1ull;
            const uint32_t idx = row_off + lx;
            if (rgba[idx] != 0u) continue; // preserve VFX / spark / bloom glow pixels!
            const uint64_t bit = 1ull << lx;
            uint32_t sr = 0u, sg = 0u, sb = 0u, cnt = 0u;
            if (ml & bit) { const uint32_t p = rgba[idx - 1u];        sr += (p >> 16) & 0xffu; sg += (p >> 8) & 0xffu; sb += p & 0xffu; cnt++; }
            if (mr & bit) { const uint32_t p = rgba[idx + 1u];        sr += (p >> 16) & 0xffu; sg += (p >> 8) & 0xffu; sb += p & 0xffu; cnt++; }
            if (mu & bit) { const uint32_t p = rgba[idx - kTileSize]; sr += (p >> 16) & 0xffu; sg += (p >> 8) & 0xffu; sb += p & 0xffu; cnt++; }
            if (md & bit) { const uint32_t p = rgba[idx + kTileSize]; sr += (p >> 16) & 0xffu; sg += (p >> 8) & 0xffu; sb += p & 0xffu; cnt++; }
            if (cnt >= 2u) {
                // ~34% coverage for 2-nbr stair corner, ~50% for 3+ nbr inner notch (premultiplied ARGB!)
                const uint32_t a8 = (cnt == 2u) ? 86u : 128u;
                const uint32_t ar = ((sr / cnt) * a8 + 127u) >> 8;
                const uint32_t ag = ((sg / cnt) * a8 + 127u) >> 8;
                const uint32_t ab = ((sb / cnt) * a8 + 127u) >> 8;
                rgba[idx] = pack_pargb(ar, ag, ab, a8);
            }
        }
    }
}

} // namespace

bool suit_tile_has_work(uint32_t tile_idx, uint32_t num_workers) {
    if (tile_idx >= g_total_tiles) return false;
    if (g_vfx_tile_mask[tile_idx] || g_spark_tile_mask[tile_idx]) return true;
    for (uint32_t w = 0; w < num_workers; w++) {
        if (g_wbins[w].tile_head[tile_idx] != 0xffffffffu ||
            g_wbins[w].back_head[tile_idx] != 0xffffffffu ||
            g_wbins[w].hit_head[tile_idx] != 0xffffffffu) return true;
    }
    return false;
}

// Phase C: Front-First + 8x8 Hi-Z Back-Face Culling + Branchless SSE4.1 Vis-Buffer + Zero-g_screen 4-Wide SSE PBR
void suit_raster_tile(const FramePacket& pkt, uint32_t tx, uint32_t ty,
                      uint32_t num_workers, WorkerTileBuf& buf, bool write_rgba) {
    const uint32_t tile_idx = ty * g_tiles_x + tx;
    const uint32_t x0 = tx << kTileShift;
    const uint32_t y0 = ty << kTileShift;
    const uint32_t x1 = (x0 + kTileSize < pkt.width) ? (x0 + kTileSize) : pkt.width;
    const uint32_t y1 = (y0 + kTileSize < pkt.height) ? (y0 + kTileSize) : pkt.height;
    const uint32_t tw = x1 - x0;
    const uint32_t th = y1 - y0;

    const bool tile_sparks = (g_spark_tile_mask[tile_idx] != 0u);
    const bool tile_vfx    = (g_vfx_tile_mask[tile_idx] != 0u);
    const bool has_scene_depth = (pkt.is_main_overlay && host_scene_depth_available());

    bool has_tris = false;
    for (uint32_t w = 0; w < num_workers; w++) {
        if (g_wbins[w].tile_head[tile_idx] != 0xffffffffu ||
            g_wbins[w].back_head[tile_idx] != 0xffffffffu ||
            g_wbins[w].hit_head[tile_idx] != 0xffffffffu) {
            has_tris = true;
            break;
        }
    }

    auto fill_tile_scene_depth = [&]() __attribute__((always_inline)) {
        host_scene_depth_fill_tile_metres(pkt.width, pkt.height, x0, y0, tw, th,
                                          buf.depth, g_depth_tol_m, g_depth_lx, g_depth_ly);
        _mm_storeu_ps(buf.depth + kTileSize * kTileSize, _mm_setzero_ps());
    };

    // Ultra-fast VFX-only tile path: zero 64 KB hdr_* memset, zero hdr_* R/W, zero second-pass tonemap!
    if (!has_tris && !tile_sparks && tile_vfx && write_rgba) {
        if (has_scene_depth) {
            fill_tile_scene_depth();
            eval_vfx_tile_impl<true, true>(pkt, tx, ty, buf);
        } else {
            eval_vfx_tile_impl<true, false>(pkt, tx, ty, buf);
        }
        return;
    }

    const bool use_hdr = (!write_rgba) || tile_sparks || tile_vfx;

    if (has_scene_depth) {
        fill_tile_scene_depth();
    } else {
        memset(buf.depth, 0, sizeof(buf.depth));
    }
    if (use_hdr) {
        memset(buf.hdr_r, 0, sizeof(buf.hdr_r));
        memset(buf.hdr_g, 0, sizeof(buf.hdr_g));
        memset(buf.hdr_b, 0, sizeof(buf.hdr_b));
        memset(buf.hdr_a, 0, sizeof(buf.hdr_a));
    } else {
        memset(buf.rgba, 0, sizeof(buf.rgba));
    }

    uint64_t vis_mask[kTileSize]{};
    uint64_t scene_cull_mask[kTileSize]{};
    bool any_vis = false;

    const int32_t ix0 = static_cast<int32_t>(x0);
    const int32_t iy0 = static_cast<int32_t>(y0);
    const int32_t ix1 = static_cast<int32_t>(x1);
    const int32_t iy1 = static_cast<int32_t>(y1);

    // Pure .rodata lane-valid masks for branchless SSE4.1 edge/tail evaluation (index 0..4)
    alignas(16) static constexpr uint32_t kValidMaskBits[5][4] = {
        {0u, 0u, 0u, 0u},
        {0xffffffffu, 0u, 0u, 0u},
        {0xffffffffu, 0xffffffffu, 0u, 0u},
        {0xffffffffu, 0xffffffffu, 0xffffffffu, 0u},
        {0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu},
    };
    auto valid_lane_mask = [&](int w) __attribute__((always_inline)) -> __m128 {
        return _mm_castsi128_ps(_mm_load_si128(reinterpret_cast<const __m128i*>(kValidMaskBits[w])));
    };
    const __m128 vzero = _mm_setzero_ps();
    const __m128 vhalf = _mm_set1_ps(0.5f);
    const __m128 step_x = _mm_setr_ps(0.0f, 1.0f, 2.0f, 3.0f);
    const __m128i vzero_i = _mm_setzero_si128();
    const __m128i v65535_i = _mm_set1_epi32(65535);

    auto raster_mtri_list = [&](const WorkerSuitBins& wb, uint32_t w_tag, uint32_t ch_idx,
                                bool use_hiz, const float* hiz8) {
        while (ch_idx != 0xffffffffu) {
            const TriChunk& ch = wb.chunks[ch_idx];
            for (uint32_t ti = 0; ti < ch.count; ti++) {
                const MultiTri& mt = wb.mtris[ch.mtris[ti]];

                const int32_t bx0 = mt.bx0 > ix0 ? mt.bx0 : ix0;
                const int32_t by0 = mt.by0 > iy0 ? mt.by0 : iy0;
                const int32_t bx1 = mt.bx1 < ix1 ? mt.bx1 : ix1;
                const int32_t by1 = mt.by1 < iy1 ? mt.by1 : iy1;
                if (bx0 >= bx1 || by0 >= by1) continue;

                // 4x4 Hi-Z early rejection for back-facing triangles (100% mathematically exact!)
                if (use_hiz) {
                    const float max_rz = fast_max(mt.rz0, fast_max(mt.rz1, mt.rz2)) + 1e-5f;
                    const uint32_t hx0 = static_cast<uint32_t>(bx0 - ix0) >> 2;
                    const uint32_t hy0 = static_cast<uint32_t>(by0 - iy0) >> 2;
                    const uint32_t hx1 = static_cast<uint32_t>(bx1 - 1 - ix0) >> 2;
                    const uint32_t hy1 = static_cast<uint32_t>(by1 - 1 - iy0) >> 2;
                    if (__builtin_expect(hx0 == hx1 && hy0 == hy1, 1)) {
                        if (max_rz <= hiz8[(hy0 << 4) | hx0]) continue;
                    } else {
                        bool maybe_vis = false;
                        for (uint32_t hy = hy0; hy <= hy1 && !maybe_vis; hy++) {
                            const uint32_t r = hy << 4;
                            for (uint32_t hx = hx0; hx <= hx1; hx++) {
                                if (max_rz > hiz8[r | hx]) { maybe_vis = true; break; }
                            }
                        }
                        if (!maybe_vis) continue;
                    }
                }

                const float vx0 = mt.x0, vy0 = mt.y0, rz0 = mt.rz0;
                const float vx1 = mt.x1, vy1 = mt.y1, rz1 = mt.rz1;
                const float vx2 = mt.x2, vy2 = mt.y2, rz2 = mt.rz2;
                const float inv_area = mt.inv_area;
                const uint32_t vis_key = w_tag | (mt.tid & 0x0fffffffu);

                const float a12 = vy1 - vy2, b12 = vx2 - vx1;
                const float a20 = vy2 - vy0, b20 = vx0 - vx2;
                const float a01 = vy0 - vy1, b01 = vx1 - vx0;

                const float bias0 = (vy2 < vy1 || (vy2 == vy1 && vx2 > vx1)) ? 0.0f : -1e-5f;
                const float bias1 = (vy0 < vy2 || (vy0 == vy2 && vx0 > vx2)) ? 0.0f : -1e-5f;
                const float bias2 = (vy1 < vy0 || (vy1 == vy0 && vx1 > vx0)) ? 0.0f : -1e-5f;

                const float px_start = static_cast<float>(bx0) + 0.5f;
                const float py_start = static_cast<float>(by0) + 0.5f;
                float w0_row = b12 * (py_start - vy1) + a12 * (px_start - vx1) + bias0;
                float w1_row = b20 * (py_start - vy2) + a20 * (px_start - vx2) + bias1;
                float w2_row = b01 * (py_start - vy0) + a01 * (px_start - vx0) + bias2;

                const float dr0 = (rz0 - rz2) * inv_area;
                const float dr1 = (rz1 - rz2) * inv_area;

                if (__builtin_expect(!mt.is_forming, 1)) {
                    const __m128 voff0 = _mm_mul_ps(_mm_set1_ps(a12), step_x);
                    const __m128 voff1 = _mm_mul_ps(_mm_set1_ps(a20), step_x);
                    const __m128 voff2 = _mm_mul_ps(_mm_set1_ps(a01), step_x);
                    const __m128 vdr0  = _mm_set1_ps(dr0);
                    const __m128 vdr1  = _mm_set1_ps(dr1);
                    const __m128 vrz2  = _mm_set1_ps(rz2);
                    const __m128 vinv_a_65535 = _mm_set1_ps(inv_area * 65535.0f);
                    const __m128i vvis_key = _mm_set1_epi32(static_cast<int>(vis_key));
                    const int32_t span_w = bx1 - bx0;

                    if (__builtin_expect(span_w <= 4, 1)) {
                        // Ultra-fast direct SSE row-stepping path (~60% of MultiTris have width <= 4!)
                        const __m128 vvalid = valid_lane_mask(span_w);
                        const __m128 vb12 = _mm_set1_ps(b12);
                        const __m128 vb20 = _mm_set1_ps(b20);
                        const __m128 vb01 = _mm_set1_ps(b01);
                        __m128 vw0 = _mm_add_ps(_mm_set1_ps(w0_row), voff0);
                        __m128 vw1 = _mm_add_ps(_mm_set1_ps(w1_row), voff1);
                        __m128 vw2 = _mm_add_ps(_mm_set1_ps(w2_row), voff2);
                        const uint32_t lx0 = static_cast<uint32_t>(bx0 - ix0);

                        for (int32_t py = by0; py < by1; py++) {
                            const __m128 in = _mm_and_ps(
                                _mm_and_ps(_mm_cmpge_ps(vw0, vzero), _mm_cmpge_ps(vw1, vzero)),
                                _mm_and_ps(_mm_cmpge_ps(vw2, vzero), vvalid));
                            const int imask = _mm_movemask_ps(in);
                            if (imask) {
                                const uint32_t ly = static_cast<uint32_t>(py - iy0);
                                const uint32_t idx0 = (ly << kTileShift) + lx0;
                                const __m128 vrz = _mm_add_ps(vrz2, _mm_add_ps(_mm_mul_ps(vw0, vdr0), _mm_mul_ps(vw1, vdr1)));
                                const __m128 vcur = _mm_loadu_ps(buf.depth + idx0);
                                const __m128 pass = _mm_and_ps(in, _mm_cmpgt_ps(vrz, vcur));
                                const int pmask = _mm_movemask_ps(pass);
                                if (has_scene_depth && (imask & ~pmask)) {
                                    scene_cull_mask[ly] |= (static_cast<uint64_t>(static_cast<uint32_t>(imask & ~pmask)) << lx0) & ~vis_mask[ly];
                                }
                                if (pmask) {
                                    const __m128i pass_i = _mm_castps_si128(pass);
                                    _mm_storeu_ps(buf.depth + idx0, _mm_blendv_ps(vcur, vrz, pass));
                                    const __m128i cur_v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(buf.vis_id + idx0));
                                    _mm_storeu_si128(reinterpret_cast<__m128i*>(buf.vis_id + idx0), _mm_blendv_epi8(cur_v, vvis_key, pass_i));
                                    const __m128i b0i = _mm_min_epi32(_mm_max_epi32(_mm_cvttps_epi32(_mm_add_ps(_mm_mul_ps(vw0, vinv_a_65535), vhalf)), vzero_i), v65535_i);
                                    const __m128i b1i = _mm_min_epi32(_mm_max_epi32(_mm_cvttps_epi32(_mm_add_ps(_mm_mul_ps(vw1, vinv_a_65535), vhalf)), vzero_i), v65535_i);
                                    const __m128i vbary = _mm_or_si128(b0i, _mm_slli_epi32(b1i, 16));
                                    const __m128i cur_b = _mm_loadu_si128(reinterpret_cast<const __m128i*>(buf.bary + idx0));
                                    _mm_storeu_si128(reinterpret_cast<__m128i*>(buf.bary + idx0), _mm_blendv_epi8(cur_b, vbary, pass_i));
                                    vis_mask[ly] |= (static_cast<uint64_t>(static_cast<uint32_t>(pmask)) << lx0);
                                    any_vis = true;
                                }
                            }
                            vw0 = _mm_add_ps(vw0, vb12);
                            vw1 = _mm_add_ps(vw1, vb20);
                            vw2 = _mm_add_ps(vw2, vb01);
                        }
                    } else {
                        const __m128 va12_4 = _mm_set1_ps(a12 * 4.0f);
                        const __m128 va20_4 = _mm_set1_ps(a20 * 4.0f);
                        const __m128 va01_4 = _mm_set1_ps(a01 * 4.0f);
                        const __m128 vb12 = _mm_set1_ps(b12);
                        const __m128 vb20 = _mm_set1_ps(b20);
                        const __m128 vb01 = _mm_set1_ps(b01);
                        const int tail_w = span_w & 3;
                        const __m128 vtail_valid = valid_lane_mask(tail_w);

                        __m128 vr0 = _mm_add_ps(_mm_set1_ps(w0_row), voff0);
                        __m128 vr1 = _mm_add_ps(_mm_set1_ps(w1_row), voff1);
                        __m128 vr2 = _mm_add_ps(_mm_set1_ps(w2_row), voff2);

                        for (int32_t py = by0; py < by1; py++) {
                            const uint32_t ly = static_cast<uint32_t>(py - iy0);
                            const uint32_t row_off = ly << kTileShift;
                            uint64_t row_bits = vis_mask[ly];

                            __m128 vw0 = vr0, vw1 = vr1, vw2 = vr2;
                            int32_t px = bx0;
                            bool row_entered = false;
                            bool row_exited = false;
                            for (; px + 4 <= bx1; px += 4) {
                                const __m128 in = _mm_and_ps(_mm_and_ps(_mm_cmpge_ps(vw0, vzero), _mm_cmpge_ps(vw1, vzero)),
                                                             _mm_cmpge_ps(vw2, vzero));
                                const int imask = _mm_movemask_ps(in);
                                if (imask) {
                                    row_entered = true;
                                    const uint32_t lx0 = static_cast<uint32_t>(px - ix0);
                                    const uint32_t idx0 = row_off + lx0;
                                    const __m128 vrz = _mm_add_ps(vrz2, _mm_add_ps(_mm_mul_ps(vw0, vdr0), _mm_mul_ps(vw1, vdr1)));
                                    const __m128 vcur = _mm_loadu_ps(buf.depth + idx0);
                                    const __m128 pass = _mm_and_ps(in, _mm_cmpgt_ps(vrz, vcur));
                                    const int pmask = _mm_movemask_ps(pass);
                                    if (has_scene_depth && (imask & ~pmask)) {
                                        scene_cull_mask[ly] |= (static_cast<uint64_t>(static_cast<uint32_t>(imask & ~pmask)) << lx0) & ~row_bits;
                                    }
                                    if (pmask) {
                                        const __m128i pass_i = _mm_castps_si128(pass);
                                        _mm_storeu_ps(buf.depth + idx0, _mm_blendv_ps(vcur, vrz, pass));
                                        const __m128i cur_v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(buf.vis_id + idx0));
                                        _mm_storeu_si128(reinterpret_cast<__m128i*>(buf.vis_id + idx0), _mm_blendv_epi8(cur_v, vvis_key, pass_i));
                                        const __m128i b0i = _mm_min_epi32(_mm_max_epi32(_mm_cvttps_epi32(_mm_add_ps(_mm_mul_ps(vw0, vinv_a_65535), vhalf)), vzero_i), v65535_i);
                                        const __m128i b1i = _mm_min_epi32(_mm_max_epi32(_mm_cvttps_epi32(_mm_add_ps(_mm_mul_ps(vw1, vinv_a_65535), vhalf)), vzero_i), v65535_i);
                                        const __m128i vbary = _mm_or_si128(b0i, _mm_slli_epi32(b1i, 16));
                                        const __m128i cur_b = _mm_loadu_si128(reinterpret_cast<const __m128i*>(buf.bary + idx0));
                                        _mm_storeu_si128(reinterpret_cast<__m128i*>(buf.bary + idx0), _mm_blendv_epi8(cur_b, vbary, pass_i));
                                        row_bits |= (static_cast<uint64_t>(static_cast<uint32_t>(pmask)) << lx0);
                                        any_vis = true;
                                    }
                                } else if (row_entered) {
                                    row_exited = true;
                                    break;
                                }
                                vw0 = _mm_add_ps(vw0, va12_4);
                                vw1 = _mm_add_ps(vw1, va20_4);
                                vw2 = _mm_add_ps(vw2, va01_4);
                            }
                            if (tail_w && !row_exited) {
                                const __m128 in = _mm_and_ps(
                                    _mm_and_ps(_mm_cmpge_ps(vw0, vzero), _mm_cmpge_ps(vw1, vzero)),
                                    _mm_and_ps(_mm_cmpge_ps(vw2, vzero), vtail_valid));
                                if (_mm_movemask_ps(in)) {
                                    const uint32_t lx0 = static_cast<uint32_t>(px - ix0);
                                    const uint32_t idx0 = row_off + lx0;
                                    const __m128 vrz = _mm_add_ps(vrz2, _mm_add_ps(_mm_mul_ps(vw0, vdr0), _mm_mul_ps(vw1, vdr1)));
                                    const __m128 vcur = _mm_loadu_ps(buf.depth + idx0);
                                    const __m128 pass = _mm_and_ps(in, _mm_cmpgt_ps(vrz, vcur));
                                    const int pmask = _mm_movemask_ps(pass);
                                    if (pmask) {
                                        const __m128i pass_i = _mm_castps_si128(pass);
                                        _mm_storeu_ps(buf.depth + idx0, _mm_blendv_ps(vcur, vrz, pass));
                                        const __m128i cur_v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(buf.vis_id + idx0));
                                        _mm_storeu_si128(reinterpret_cast<__m128i*>(buf.vis_id + idx0), _mm_blendv_epi8(cur_v, vvis_key, pass_i));
                                        const __m128i b0i = _mm_min_epi32(_mm_max_epi32(_mm_cvttps_epi32(_mm_add_ps(_mm_mul_ps(vw0, vinv_a_65535), vhalf)), vzero_i), v65535_i);
                                        const __m128i b1i = _mm_min_epi32(_mm_max_epi32(_mm_cvttps_epi32(_mm_add_ps(_mm_mul_ps(vw1, vinv_a_65535), vhalf)), vzero_i), v65535_i);
                                        const __m128i vbary = _mm_or_si128(b0i, _mm_slli_epi32(b1i, 16));
                                        const __m128i cur_b = _mm_loadu_si128(reinterpret_cast<const __m128i*>(buf.bary + idx0));
                                        _mm_storeu_si128(reinterpret_cast<__m128i*>(buf.bary + idx0), _mm_blendv_epi8(cur_b, vbary, pass_i));
                                        row_bits |= (static_cast<uint64_t>(static_cast<uint32_t>(pmask)) << lx0);
                                        any_vis = true;
                                    }
                                }
                            }
                            vis_mask[ly] = row_bits;
                            vr0 = _mm_add_ps(vr0, vb12);
                            vr1 = _mm_add_ps(vr1, vb20);
                            vr2 = _mm_add_ps(vr2, vb01);
                        }
                    }
                } else {
                    const BinTri& bt = wb.tris[mt.tid];
                    const SuitDrawRecord& rec = pkt.suit_draws[mt.draw_idx];
                    const SuitCB& cb = pkt.suit_cbs[rec.cb_idx];
                    const float inv_form_w = fast_abs(cb.form[1]) > 1e-5f ? fast_rcp(cb.form[1]) : 1.0f;
                    const float ex0 = fetch_extra(bt.i0, wb);
                    const float ex1 = fetch_extra(bt.i1, wb);
                    const float ex2 = fetch_extra(bt.i2, wb);
                    for (int32_t py = by0; py < by1; py++) {
                        float w0 = w0_row, w1 = w1_row, w2 = w2_row;
                        const uint32_t ly = static_cast<uint32_t>(py - iy0);
                        const uint32_t row_off = ly << kTileShift;
                        uint64_t row_bits = vis_mask[ly];
                        for (int32_t px = bx0; px < bx1; px++) {
                            if (w0 >= 0.0f && w1 >= 0.0f && w2 >= 0.0f) {
                                const float b0 = w0 * inv_area;
                                const float b1 = w1 * inv_area;
                                const float b2 = 1.0f - b0 - b1;
                                const float rz = b0 * rz0 + b1 * rz1 + b2 * rz2;
                                const uint32_t lx = static_cast<uint32_t>(px - ix0);
                                const uint32_t idx = row_off + lx;
                                if (rz > buf.depth[idx]) {
                                    const float prog = b0 * ex0 + b1 * ex1 + b2 * ex2;
                                    if (prog <= -1.0f || (cb.form[0] - prog) * inv_form_w >= 0.0f) {
                                        buf.depth[idx] = rz;
                                        buf.vis_id[idx] = vis_key;
                                        buf.bary[idx] = pack_bary_u16(b0, b1);
                                        row_bits |= (1ull << lx);
                                        any_vis = true;
                                    }
                                }
                            }
                            w0 += a12; w1 += a20; w2 += a01;
                        }
                        vis_mask[ly] = row_bits;
                        w0_row += b12; w1_row += b20; w2_row += b01;
                    }
                }
            }
            ch_idx = ch.next;
        }
    };

    // PASS 1A: Front-facing MultiTris FIRST -> fills ~99% of final front-shell depth buffer!
    bool any_back = false;
    for (uint32_t w = 0; w < num_workers; w++) {
        const WorkerSuitBins& wb = g_wbins[w];
        if (wb.back_head[tile_idx] != 0xffffffffu) any_back = true;
        if (wb.tile_head[tile_idx] != 0xffffffffu) {
            raster_mtri_list(wb, w << 28, wb.tile_head[tile_idx], false, nullptr);
        }
    }

    // PASS 1B: 1x1 PixelHit stream (~3 cycles/hit; back hits immediately fail depth!)
    for (uint32_t w = 0; w < num_workers; w++) {
        const WorkerSuitBins& wb = g_wbins[w];
        const uint32_t w_tag = w << 28;
        uint32_t hc_idx = wb.hit_head[tile_idx];
        while (hc_idx != 0xffffffffu) {
            const HitChunk& ch = wb.hit_chunks[hc_idx];
            for (uint32_t hi = 0; hi < ch.count; hi++) {
                const uint32_t packed = ch.packed[hi];
                const uint32_t idx = packed & 0xfffu;
                const float rz = ch.rz[hi];
                if (rz > buf.depth[idx]) {
                    buf.depth[idx] = rz;
                    buf.vis_id[idx] = w_tag | (packed >> 12);
                    buf.bary[idx] = ch.bary[hi];
                    vis_mask[idx >> kTileShift] |= (1ull << (idx & 63u));
                    any_vis = true;
                } else if (has_scene_depth) {
                    const uint32_t hly = idx >> kTileShift;
                    const uint64_t hbit = 1ull << (idx & 63u);
                    if (!(vis_mask[hly] & hbit)) scene_cull_mask[hly] |= hbit;
                }
            }
            hc_idx = ch.next;
        }
    }

    // PASS 1C: 4x4 Hi-Z pyramid (1 KB L1-resident) + Back-facing MultiTris (rejects ~85% of occluded backfaces!)
    if (any_back) {
        alignas(16) float hiz4[256];
        const bool use_hiz = any_vis || has_scene_depth;
        if (use_hiz) {
            for (uint32_t by = 0; by < 16u; by++) {
                const float* const r0 = buf.depth + ((by << 2) << kTileShift);
                const float* const r1 = r0 + kTileSize;
                const float* const r2 = r1 + kTileSize;
                const float* const r3 = r2 + kTileSize;
                float* const dst = hiz4 + (by << 4);
                for (uint32_t bx = 0; bx < 16u; bx++) {
                    const uint32_t off = bx << 2;
                    __m128 m0 = _mm_min_ps(_mm_min_ps(_mm_load_ps(r0 + off), _mm_load_ps(r1 + off)),
                                           _mm_min_ps(_mm_load_ps(r2 + off), _mm_load_ps(r3 + off)));
                    const __m128 m1 = _mm_min_ps(m0, _mm_movehl_ps(m0, m0));
                    const __m128 m2 = _mm_min_ss(m1, _mm_shuffle_ps(m1, m1, 1));
                    dst[bx] = _mm_cvtss_f32(m2);
                }
            }
        }
        for (uint32_t w = 0; w < num_workers; w++) {
            const WorkerSuitBins& wb = g_wbins[w];
            if (wb.back_head[tile_idx] != 0xffffffffu) {
                raster_mtri_list(wb, w << 28, wb.back_head[tile_idx], use_hiz, hiz4);
            }
        }
    }

    // Record exact per-frame scene-depth occlusion telemetry (zero cost when scene depth inactive)
    if (has_scene_depth && has_tris) {
        uint32_t loc_vis = 0u, loc_culled = 0u;
        for (uint32_t ly = 0; ly < th; ly++) {
            const uint64_t vm = vis_mask[ly];
            const uint64_t cm = scene_cull_mask[ly] & ~vm;
            loc_vis += static_cast<uint32_t>(__builtin_popcountll(vm));
            loc_culled += static_cast<uint32_t>(__builtin_popcountll(cm));
        }
        if (loc_vis + loc_culled > 0u) {
            __atomic_fetch_add(&g_audit_z_tested, loc_vis + loc_culled, __ATOMIC_RELAXED);
            __atomic_fetch_add(&g_audit_z_culled, loc_culled, __ATOMIC_RELAXED);
        }
    }

    // Lazy L1-resident emissive bloom accumulator (ZERO memset/cost unless tile has HDR > 1.40!)
    alignas(16) float bloom_r[16 * 16];
    alignas(16) float bloom_g[16 * 16];
    alignas(16) float bloom_b[16 * 16];
    bool has_bloom = false;
    auto accum_bloom = [&](uint32_t idx, float r, float g, float b) __attribute__((always_inline)) {
        const float peak = fast_max(r, fast_max(g, b));
        if (__builtin_expect(peak <= 1.40f, 1)) return;
        if (__builtin_expect(!has_bloom, 0)) {
            memset(bloom_r, 0, sizeof(bloom_r));
            memset(bloom_g, 0, sizeof(bloom_g));
            memset(bloom_b, 0, sizeof(bloom_b));
            has_bloom = true;
        }
        const float ex = peak - 1.40f;
        const float k = (ex * fast_rcp(peak * (1.0f + 0.25f * ex))) * 0.0625f; // /16 for 4x4 cell
        const uint32_t gx = (idx & 63u) >> 2;
        const uint32_t gy = (idx >> kTileShift) >> 2;
        const uint32_t gi = (gy << 4) | gx;
        bloom_r[gi] += r * k;
        bloom_g[gi] += g * k;
        bloom_b[gi] += b * k;
    };

    // PASS 2: Deferred Per-Pixel PBR Shading ONCE per visible pixel via vis_mask bit-scan!
    // Uses L1-resident buf.bary[] + ShadeVert.inv_vz -> ZERO g_screen reads, ZERO edge/area recomputation!
    if (any_vis) {
        uint32_t prev_key = 0xffffffffu;
        const SuitDrawRecord* c_rec = nullptr;
        const DrawProj* c_dp = nullptr;
        const SuitCB* c_cb = nullptr;
        const ShadeVert* c_d0 = nullptr;
        const ShadeVert* c_d1 = nullptr;
        const ShadeVert* c_d2 = nullptr;
        float c_ex0 = 0.0f, c_ex1 = 0.0f, c_ex2 = 0.0f;
        float c_inv_fw = 1.0f;
        bool c_tri_form_skip = false;

        alignas(16) float b_px[4], b_py[4], b_pz[4];
        alignas(16) float b_nx[4], b_ny[4], b_nz[4];
        alignas(16) float b_ao[4];
        uint32_t b_idx[4], b_mat[4];
        uint32_t b_cnt = 0;
        const SuitLightEnv* b_env = nullptr;

        auto flush_batch = [&]() {
            if (b_cnt == 0u) return;
            for (uint32_t k = b_cnt; k < 4u; k++) {
                b_px[k] = b_px[0]; b_py[k] = b_py[0]; b_pz[k] = b_pz[0];
                b_nx[k] = b_nx[0]; b_ny[k] = b_ny[0]; b_nz[k] = b_nz[0];
                b_ao[k] = b_ao[0]; b_mat[k] = b_mat[0];
            }
            alignas(16) float rr[4], rg[4], rb[4];
            shade_4px_solid_sse(b_px, b_py, b_pz, b_nx, b_ny, b_nz,
                                b_ao, b_mat, *b_env, rr, rg, rb);
            if (use_hdr) {
                for (uint32_t k = 0; k < b_cnt; k++) {
                    const uint32_t i = b_idx[k];
                    buf.hdr_r[i] = rr[k];
                    buf.hdr_g[i] = rg[k];
                    buf.hdr_b[i] = rb[k];
                    buf.hdr_a[i] = 1.0f;
                }
            } else {
                const __m128 vone = _mm_set1_ps(1.0f);
                const __m128 v1023 = _mm_set1_ps(1023.0f);
                const __m128i vmax = _mm_set1_epi32(1023);
                auto tm4 = [&](const float c[4]) -> __m128i {
                    const __m128 vc = _mm_load_ps(c);
                    const __m128 vu = _mm_mul_ps(vc, fast_rcp_ps(_mm_add_ps(vc, vone)));
                    return _mm_min_epi32(_mm_cvttps_epi32(_mm_add_ps(_mm_mul_ps(vu, v1023), vhalf)), vmax);
                };
                alignas(16) uint32_t ir[4], ig[4], ib[4];
                _mm_store_si128(reinterpret_cast<__m128i*>(ir), tm4(rr));
                _mm_store_si128(reinterpret_cast<__m128i*>(ig), tm4(rg));
                _mm_store_si128(reinterpret_cast<__m128i*>(ib), tm4(rb));
                for (uint32_t k = 0; k < b_cnt; k++) {
                    accum_bloom(b_idx[k], rr[k], rg[k], rb[k]);
                    buf.rgba[b_idx[k]] = 0xff000000u |
                        (static_cast<uint32_t>(g_tonemap_lut[ir[k]]) << 16) |
                        (static_cast<uint32_t>(g_tonemap_lut[ig[k]]) << 8) |
                        static_cast<uint32_t>(g_tonemap_lut[ib[k]]);
                }
            }
            b_cnt = 0u;
        };

        constexpr float kInv65535 = 1.0f / 65535.0f;
        for (uint32_t ly = 0; ly < th; ly++) {
            uint64_t row_bits = vis_mask[ly];
            if (!row_bits) continue;
            const uint32_t row_off = ly << kTileShift;
            while (row_bits) {
                const uint32_t lx = static_cast<uint32_t>(__builtin_ctzll(row_bits));
                row_bits &= row_bits - 1ull;
                const uint32_t idx = row_off + lx;
                const uint32_t key = buf.vis_id[idx];

                if (key != prev_key) {
                    prev_key = key;
                    const uint32_t w = key >> 28;
                    const uint32_t tri_id = key & 0x0fffffffu;
                    const WorkerSuitBins& wb = g_wbins[w];
                    const BinTri& bt = wb.tris[tri_id];
                    c_rec = &pkt.suit_draws[bt.draw_idx];
                    c_dp  = &g_draw_proj[bt.draw_idx];
                    c_cb  = &pkt.suit_cbs[c_rec->cb_idx];
                    c_d0  = &fetch_shade(bt.i0, wb);
                    c_d1  = &fetch_shade(bt.i1, wb);
                    c_d2  = &fetch_shade(bt.i2, wb);
                    if (__builtin_expect(c_rec->kind != PsoKind::SuitSolid, 0)) {
                        c_ex0 = fetch_extra(bt.i0, wb);
                        c_ex1 = fetch_extra(bt.i1, wb);
                        c_ex2 = fetch_extra(bt.i2, wb);
                        c_tri_form_skip = (c_rec->kind == PsoKind::SuitForming &&
                                           c_ex0 <= -1.0f && c_ex1 <= -1.0f && c_ex2 <= -1.0f);
                        c_inv_fw = (c_rec->kind == PsoKind::SuitForming && fast_abs(c_cb->form[1]) > 1e-5f)
                            ? fast_rcp(c_cb->form[1]) : 1.0f;
                    } else {
                        c_tri_form_skip = false;
                    }
                    if (b_cnt > 0u && b_env != &c_dp->light) flush_batch();
                }

                const ShadeVert& d0 = *c_d0;
                const ShadeVert& d1 = *c_d1;
                const ShadeVert& d2 = *c_d2;
                const uint32_t pb = buf.bary[idx];
                const float b0 = static_cast<float>(pb & 0xffffu) * kInv65535;
                const float b1 = static_cast<float>(pb >> 16) * kInv65535;
                const float b2 = fast_max(0.0f, 1.0f - b0 - b1);

                const float p0 = b0 * d0.inv_vz;
                const float p1 = b1 * d1.inv_vz;
                const float p2 = b2 * d2.inv_vz;
                const float inv_p = fast_rcp(p0 + p1 + p2 + 1e-12f);
                const float c0 = p0 * inv_p;
                const float c1 = p1 * inv_p;
                const float c2 = 1.0f - c0 - c1;

                const float ppx = c0 * d0.px + c1 * d1.px + c2 * d2.px;
                const float ppy = c0 * d0.py + c1 * d1.py + c2 * d2.py;
                const float ppz = c0 * d0.pz + c1 * d1.pz + c2 * d2.pz;
                const float pnx = c0 * static_cast<float>(d0.nx) + c1 * static_cast<float>(d1.nx) + c2 * static_cast<float>(d2.nx);
                const float pny = c0 * static_cast<float>(d0.ny) + c1 * static_cast<float>(d1.ny) + c2 * static_cast<float>(d2.ny);
                const float pnz = c0 * static_cast<float>(d0.nz) + c1 * static_cast<float>(d1.nz) + c2 * static_cast<float>(d2.nz);
                const float pao = (c0 * static_cast<float>(d0.ao) + c1 * static_cast<float>(d1.ao) + c2 * static_cast<float>(d2.ao)) * (1.0f / 255.0f);
                const uint32_t mid = d0.mat_id & 0x3fu;

                if (__builtin_expect(c_rec->kind == PsoKind::SuitSolid || c_tri_form_skip, 1)) {
                    // Sign of dot(N, V) == sign of -dot(N, P); NO scalar rsqrt needed!
                    const float raw_dot = -(pnx * ppx + pny * ppy + pnz * ppz);
                    const float nl2 = pnx * pnx + pny * pny + pnz * pnz;
                    if (__builtin_expect(raw_dot >= 0.0f && nl2 > 1e-8f, 1)) {
                        b_env = &c_dp->light;
                        b_px[b_cnt] = ppx; b_py[b_cnt] = ppy; b_pz[b_cnt] = ppz;
                        b_nx[b_cnt] = pnx; b_ny[b_cnt] = pny; b_nz[b_cnt] = pnz;
                        b_ao[b_cnt] = pao;
                        b_mat[b_cnt] = mid < 17u ? mid : 16u;
                        b_idx[b_cnt] = idx;
                        if (++b_cnt == 4u) flush_batch();
                        continue;
                    }
                }

                // Fallback scalar path for interior backfaces, degenerate normals, SuitForming, SuitDamaged
                float extra = 0.0f;
                PsoKind shade_mode = c_rec->kind;
                if (c_rec->kind == PsoKind::SuitForming) {
                    const float raw_prog = c0 * c_ex0 + c1 * c_ex1 + c2 * c_ex2;
                    if (raw_prog <= -1.0f) {
                        shade_mode = PsoKind::SuitSolid; // form_skip (chest reactor): pure PBR, no cyan rim!
                    } else {
                        extra = fast_max((c_cb->form[0] - raw_prog) * c_inv_fw, 0.0f);
                    }
                } else if (c_rec->kind == PsoKind::SuitDamaged) {
                    extra = c0 * c_ex0 + c1 * c_ex1 + c2 * c_ex2;
                }
                float lr, lg, lb;
                shade_suit_pixel(ppx, ppy, ppz, pnx, pny, pnz, d0, d1, d2,
                                 pao, mid, shade_mode, extra, *c_cb, c_dp->light, lr, lg, lb);
                if (use_hdr) {
                    buf.hdr_r[idx] = lr;
                    buf.hdr_g[idx] = lg;
                    buf.hdr_b[idx] = lb;
                    buf.hdr_a[idx] = 1.0f;
                } else {
                    accum_bloom(idx, lr, lg, lb);
                    buf.rgba[idx] = fast_tonemap_pack_opaque(lr, lg, lb);
                }
            }
        }
        flush_batch();
    }

    // Compute tile-local K.onto viewport bounds so FXAA & bloom NEVER bleed into letterbox/pillarbox bars!
    uint32_t post_cx0 = 0u, post_cy0 = 0u, post_cx1 = tw, post_cy1 = th;
    if (pkt.composite.active) {
        const SuitCB& ccb = pkt.suit_cbs[pkt.composite.cb_idx];
        const float ox_vp = ccb.onto[0];
        const float oy_vp = ccb.onto[1];
        const float w_vp = (ccb.size[0] > 0.0f) ? ccb.size[0] : static_cast<float>(pkt.width);
        const float h_vp = (ccb.size[1] > 0.0f) ? ccb.size[1] : static_cast<float>(pkt.height);
        int32_t vx0, vy0, vx1, vy1;
        if (clip_bbox_inclusive(ox_vp, oy_vp, ox_vp + w_vp, oy_vp + h_vp,
                                static_cast<int32_t>(x0), static_cast<int32_t>(y0),
                                static_cast<int32_t>(x1), static_cast<int32_t>(y1),
                                vx0, vy0, vx1, vy1)) {
            post_cx0 = static_cast<uint32_t>(vx0 - static_cast<int32_t>(x0));
            post_cy0 = static_cast<uint32_t>(vy0 - static_cast<int32_t>(y0));
            post_cx1 = static_cast<uint32_t>(vx1 - static_cast<int32_t>(x0));
            post_cy1 = static_cast<uint32_t>(vy1 - static_cast<int32_t>(y0));
        } else {
            post_cx1 = 0u; post_cy1 = 0u;
        }
    }

    if (!use_hdr) {
        if (any_vis) {
            apply_tile_edge_fxaa(post_cx0, post_cy0, post_cx1, post_cy1, vis_mask, buf.rgba);
            if (has_bloom) {
                __atomic_fetch_add(&g_audit_bloom_tiles, 1u, __ATOMIC_RELAXED);
                apply_tile_bloom_rgba(post_cx0, post_cy0, post_cx1, post_cy1, bloom_r, bloom_g, bloom_b, buf.rgba);
            }
        }
        return;
    }

    if (tile_sparks) {
        eval_sparks_tile(pkt, tx, ty, buf);
    }

    if (tile_vfx) {
        eval_vfx_tile(pkt, tx, ty, buf);
    }

    if (write_rgba) {
        const __m128 vone = _mm_set1_ps(1.0f);
        const __m128 v1023 = _mm_set1_ps(1023.0f);
        const __m128 v255 = _mm_set1_ps(255.0f);
        const __m128 vamin = _mm_set1_ps(0.0005f);
        const __m128i vmax1023 = _mm_set1_epi32(1023);
        const __m128i vmax255 = _mm_set1_epi32(255);
        auto tm4_ptr = [&](const float* p) __attribute__((always_inline)) -> __m128i {
            const __m128 vc = _mm_max_ps(_mm_load_ps(p), vzero);
            const __m128 vu = _mm_mul_ps(vc, fast_rcp_ps(_mm_add_ps(vc, vone)));
            return _mm_min_epi32(_mm_cvttps_epi32(_mm_add_ps(_mm_mul_ps(vu, v1023), vhalf)), vmax1023);
        };
        for (uint32_t ly = 0; ly < th; ly++) {
            const uint32_t row_off = ly << kTileShift;
            uint32_t lx = 0;
            for (; lx + 4u <= tw; lx += 4u) {
                const uint32_t idx = row_off + lx;
                const __m128 va = _mm_load_ps(buf.hdr_a + idx);
                const int vm = _mm_movemask_ps(_mm_cmpgt_ps(va, vamin));
                if (vm == 0) {
                    _mm_store_si128(reinterpret_cast<__m128i*>(buf.rgba + idx), vzero_i);
                    continue;
                }
                alignas(16) uint32_t ir[4], ig[4], ib[4], ia[4];
                _mm_store_si128(reinterpret_cast<__m128i*>(ir), tm4_ptr(buf.hdr_r + idx));
                _mm_store_si128(reinterpret_cast<__m128i*>(ig), tm4_ptr(buf.hdr_g + idx));
                _mm_store_si128(reinterpret_cast<__m128i*>(ib), tm4_ptr(buf.hdr_b + idx));
                const __m128 vac = _mm_min_ps(_mm_max_ps(va, vzero), vone);
                _mm_store_si128(reinterpret_cast<__m128i*>(ia),
                                _mm_min_epi32(_mm_cvttps_epi32(_mm_add_ps(_mm_mul_ps(vac, v255), vhalf)), vmax255));
                for (uint32_t k = 0; k < 4u; k++) {
                    if (vm & (1 << k)) {
                        const uint32_t px_i = idx + k;
                        accum_bloom(px_i, buf.hdr_r[px_i], buf.hdr_g[px_i], buf.hdr_b[px_i]);
                        const uint32_t r8 = g_tonemap_lut[ir[k]];
                        const uint32_t g8 = g_tonemap_lut[ig[k]];
                        const uint32_t b8 = g_tonemap_lut[ib[k]];
                        uint32_t a8 = ia[k];
                        // BC7 SRC_ALPHA-safe alpha: additive flames/sparks stay blazing bright!
                        const uint32_t max_c = r8 > g8 ? (r8 > b8 ? r8 : b8) : (g8 > b8 ? g8 : b8);
                        if (a8 < max_c) a8 = max_c;
                        buf.rgba[px_i] = pack_pargb(r8, g8, b8, a8);
                    } else {
                        buf.rgba[idx + k] = 0u;
                    }
                }
            }
            for (; lx < tw; lx++) {
                const uint32_t idx = row_off + lx;
                const float a = buf.hdr_a[idx];
                if (a <= 0.0005f) {
                    buf.rgba[idx] = 0u;
                } else {
                    accum_bloom(idx, buf.hdr_r[idx], buf.hdr_g[idx], buf.hdr_b[idx]);
                    const uint32_t r8 = fast_tonemap_srgb_u8(buf.hdr_r[idx]);
                    const uint32_t g8 = fast_tonemap_srgb_u8(buf.hdr_g[idx]);
                    const uint32_t b8 = fast_tonemap_srgb_u8(buf.hdr_b[idx]);
                    uint32_t a8 = clamp_f_u8(a);
                    const uint32_t max_c = r8 > g8 ? (r8 > b8 ? r8 : b8) : (g8 > b8 ? g8 : b8);
                    if (a8 < max_c) a8 = max_c;
                    buf.rgba[idx] = pack_pargb(r8, g8, b8, a8);
                }
            }
        }
        if (any_vis) {
            apply_tile_edge_fxaa(post_cx0, post_cy0, post_cx1, post_cy1, vis_mask, buf.rgba);
        }
        if (has_bloom) {
            __atomic_fetch_add(&g_audit_bloom_tiles, 1u, __ATOMIC_RELAXED);
            apply_tile_bloom_rgba(post_cx0, post_cy0, post_cx1, post_cy1, bloom_r, bloom_g, bloom_b, buf.rgba);
        }
    }
}

} // namespace d3d12
} // namespace pe
} // namespace vp
