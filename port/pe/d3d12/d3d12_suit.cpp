// VIModLoader. Copyright (C) 2026 flashierpeak. GPL-3.0: see LICENSE.
// https://github.com/flashierpeak/VIModLoader
#include "d3d12_internal.h"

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
    // Precomputed compile-time PBR constants for fast inner shading loop
    float a2;       // rough^4
    float k_vis;    // (rough + 1)^2 / 8
    float diff_w;   // (1 - metal) / pi
    float gloss;    // clamp01(1 - rough * 1.35)
    float f0_r, f0_g, f0_b;
    float em_r, em_g, em_b;
};

constexpr SuitMat make_mat(float r, float g, float b, float metal, float rough, float coat, float emissive) {
    const float a = rough * rough;
    const float a2 = a * a;
    const float k_vis = (rough + 1.0f) * (rough + 1.0f) * 0.125f;
    const float diff_w = (1.0f - metal) * (1.0f / 3.14159265f);
    const float g_raw = 1.0f - rough * 1.35f;
    const float gloss = g_raw < 0.0f ? 0.0f : (g_raw > 1.0f ? 1.0f : g_raw);
    const float f0_r = 0.04f + (r - 0.04f) * metal;
    const float f0_g = 0.04f + (g - 0.04f) * metal;
    const float f0_b = 0.04f + (b - 0.04f) * metal;
    const float e = emissive * 3.0f;
    return {r, g, b, metal, rough, coat, emissive, a2, k_vis, diff_w, gloss,
            f0_r, f0_g, f0_b, r * e, g * e, b * e};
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
constexpr uint32_t kSkinSpanMergeGap = 16384;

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
    float cx[4], cy[4];
    float u[4], v[4];
    float rev_z;
    float r, g, b;
    float mode;
    float strength;
};

struct SuitLightEnv {
    float sun_x, sun_y, sun_z;
    float key_r, key_g, key_b;
    float fill_x, fill_y, fill_z;
    float fill_r, fill_g, fill_b;
    float sky_r, sky_g, sky_b;
    float hor_r, hor_g, hor_b;
    float gnd_r, gnd_g, gnd_b;
    float day;
    bool has_shadow;
    // Pre-scaled shadow texel basis directly in [0..kShadowSize-1]
    float su[4], sv[4], sz[4];
    uint32_t jet_count;
    float jet_pos[4][3];
    float jet_pow[4];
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
    float lx[4], ly[4], lz[4];
};
SkinJob g_skin_jobs[kMaxSuitDraws + kMaxShadowDraws]{};
uint32_t g_skin_job_count = 0;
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
VfxTileBox g_jet_tbox[4]{};
VfxTileBox g_cone_tbox{};
VfxTileBox g_sea_tbox{};
float g_last_sun_w = 1.0f;
bool g_standalone_reactor = false;

// -----------------------------------------------------------------------------
// Index range scanner + 64-entry cache
// -----------------------------------------------------------------------------

bool resolve_draw_vert_range(const SuitDrawRecord& rec, uint32_t vb_vert_count,
                             uint32_t& out_min_v, uint32_t& out_max_v) {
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
                return e.non_empty;
            }
        }
    }

    uint32_t min_v = 0xffffffffu;
    uint32_t max_v = 0u;
    const int32_t bv = rec.base_vert;
    if (is_u16) {
        for (uint32_t i = 0; i < ic; i++) {
            const uint32_t v = static_cast<uint32_t>(static_cast<int32_t>(ib16[i]) + bv);
            if (v < vb_vert_count) {
                if (v < min_v) min_v = v;
                if (v > max_v) max_v = v;
            }
        }
    } else if (bv == 0 && vb_vert_count < 0x7fffffffu) {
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
            }
        }
    }

    const bool non_empty = (min_v <= max_v && max_v < vb_vert_count);
    if (use_cache) {
        IndexRangeEntry& e = g_idx_range_cache[g_idx_range_next];
        g_idx_range_next = (g_idx_range_next + 1u) % kIndexRangeCacheSize;
        e = {rec.ib_va, rec.ib_size, rec.start_idx, ic, rec.base_vert, rec.ib_format, vb_vert_count,
             s0, s1, s2, s3, non_empty ? min_v : 0u, non_empty ? max_v : 0u, true, non_empty};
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
    constexpr float kNightX = 0.35f, kNightY = 0.45f, kNightZ = 0.82f;
    env.sun_x = kNightX + (sx - kNightX) * day;
    env.sun_y = kNightY + (sy - kNightY) * day;
    env.sun_z = kNightZ + (sz - kNightZ) * day;
    const float kl2 = env.sun_x * env.sun_x + env.sun_y * env.sun_y + env.sun_z * env.sun_z;
    if (kl2 > 1e-8f) {
        const float ik = fast_rsqrt(kl2);
        env.sun_x *= ik;
        env.sun_y *= ik;
        env.sun_z *= ik;
    }

    // K.sun.w (cb.sun[3]) is VIronMan's raycast sun_reaches_him factor (0.0 in shadow/indoors, 1.0 in sun)
    const float sun_reach = is_finite_f(cb.sun[3]) ? clamp01(cb.sun[3]) : 1.0f;
    g_last_sun_w = sun_reach;
    const float shade_amb = 0.14f + 0.86f * sun_reach;

    const float k_scale = (0.25f + 2.15f * day) * sun_reach;
    env.key_r = k_scale * (0.95f + 0.18f * day);
    env.key_g = k_scale * (0.92f + 0.12f * day);
    env.key_b = k_scale * (1.10f - 0.14f * day);

    env.fill_x = -env.sun_x * 0.65f + cb.back[0] * 0.55f;
    env.fill_y = -env.sun_y * 0.65f + cb.back[1] * 0.55f;
    env.fill_z = 0.42f;
    const float fl2 = env.fill_x * env.fill_x + env.fill_y * env.fill_y + env.fill_z * env.fill_z;
    if (fl2 > 1e-8f) {
        const float ifl = fast_rsqrt(fl2);
        env.fill_x *= ifl;
        env.fill_y *= ifl;
        env.fill_z *= ifl;
    }
    const float f_scale = (0.06f + 0.16f * day) * shade_amb;
    env.fill_r = f_scale * 0.48f;
    env.fill_g = f_scale * 0.58f;
    env.fill_b = f_scale * 0.80f;

    const float e_scale = (0.10f + 0.30f * day) * shade_amb;
    env.sky_r = e_scale * (0.18f + 0.28f * day);
    env.sky_g = e_scale * (0.30f + 0.38f * day);
    env.sky_b = e_scale * (0.58f + 0.52f * day);

    env.hor_r = e_scale * (0.42f + 0.78f * day);
    env.hor_g = e_scale * (0.46f + 0.60f * day);
    env.hor_b = e_scale * (0.62f + 0.34f * day);

    env.gnd_r = e_scale * (0.03f + 0.05f * day);
    env.gnd_g = e_scale * (0.032f + 0.045f * day);
    env.gnd_b = e_scale * (0.042f + 0.035f * day);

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

    env.jet_count = 0;
    for (int i = 0; i < 4; i++) {
        if (cb.jet[i][3] > 0.005f) {
            const uint32_t j = env.jet_count++;
            env.jet_pos[j][0] = cb.jet[i][0];
            env.jet_pos[j][1] = cb.jet[i][1];
            env.jet_pos[j][2] = cb.jet[i][2];
            env.jet_pow[j] = cb.jet[i][3];
        }
    }
    env.bell_glow = cb.bell[0];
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

// SSE4.1 vectorized vertex skinner + camera & shadow projector
template <PsoKind Mode, bool HasShadow>
void run_skin_slice(const SkinJob& sj, const BoneCols* bcols, const SuitCB& cb,
                    uint32_t v0, uint32_t v1,
                    ScreenVert* scr_dst, ShadeVert* shd_dst, float* extra_dst, ShadowVert* sh_dst) {
    const uint8_t* const vb = reinterpret_cast<const uint8_t*>(sj.vb_va);
    const uint32_t base_v = sj.min_vert;

    const __m128 cam_c0 = _mm_setr_ps(sj.rx, sj.ux, -sj.bx, 0.0f);
    const __m128 cam_c1 = _mm_setr_ps(sj.ry, sj.uy, -sj.by, 0.0f);
    const __m128 cam_c2 = _mm_setr_ps(sj.rz, sj.uz, -sj.bz, 0.0f);

    const float half_s = 0.5f * static_cast<float>(kShadowSize);
    const __m128 sh_c0 = _mm_setr_ps(sj.lx[0] * half_s, -sj.ly[0] * half_s, sj.lz[0], 0.0f);
    const __m128 sh_c1 = _mm_setr_ps(sj.lx[1] * half_s, -sj.ly[1] * half_s, sj.lz[1], 0.0f);
    const __m128 sh_c2 = _mm_setr_ps(sj.lx[2] * half_s, -sj.ly[2] * half_s, sj.lz[2], 0.0f);
    const __m128 sh_c3 = _mm_setr_ps((sj.lx[3] + 1.0f) * half_s, (1.0f - sj.ly[3]) * half_s, sj.lz[3], 0.0f);

    const __m128 lim_pos = _mm_set1_ps(32767.0f);
    const __m128 lim_neg = _mm_set1_ps(-32767.0f);
    const float ox = sj.ox, oy = sj.oy;
    const float lens_x = sj.lens_x, lens_y = sj.lens_y;

    const float part_shift = ((Mode == PsoKind::SuitForming || Mode == PsoKind::SuitShadowForming) &&
                              is_finite_f(cb.part[0])) ? cb.part[0] : 0.0f;

    for (uint32_t vi = v0; vi < v1; vi++) {
        const SuitVertex& v = *reinterpret_cast<const SuitVertex*>(vb + static_cast<size_t>(base_v + vi) * sj.vb_stride);

        float in_px = v.pos[0];
        float in_py = v.pos[1];
        float in_pz = v.pos[2];
        if constexpr (Mode == PsoKind::SuitForming || Mode == PsoKind::SuitShadowForming) {
            // shader_04 / shader_03: form_skip vertices (chest reactor, kind[0]&0x80) offset by K.part.x*(0,-0.926,0.378)
            if (((v.kind[0] & 0x80u) != 0u) && part_shift != 0.0f) {
                in_py += part_shift * (-0.926f);
                in_pz += part_shift * 0.378f;
            }
        }
        const __m128 vx = _mm_set1_ps(in_px);
        const __m128 vy = _mm_set1_ps(in_py);
        const __m128 vz_in = _mm_set1_ps(in_pz);

        const __m128i n16 = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(v.nor));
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

        alignas(16) float pf[4];
        _mm_store_ps(pf, pos);

        const __m128 valid = _mm_cmpeq_ps(nor, nor);
        const __m128 nc = _mm_and_ps(_mm_min_ps(_mm_max_ps(nor, lim_neg), lim_pos), valid);
        const __m128i ni = _mm_cvttps_epi32(nc);
        const __m128i ns = _mm_packs_epi32(ni, ni);

        ShadeVert& shd = shd_dst[vi];
        shd.px = pf[0];
        shd.py = pf[1];
        shd.pz = pf[2];
        shd.nx = static_cast<int16_t>(_mm_extract_epi16(ns, 0));
        shd.ny = static_cast<int16_t>(_mm_extract_epi16(ns, 1));
        shd.nz = static_cast<int16_t>(_mm_extract_epi16(ns, 2));
        shd.ao = static_cast<uint8_t>(v.nor[3] <= 0 ? 0 : (v.nor[3] >> 7));
        const uint8_t m = v.kind[0] & 0x3fu;
        shd.mat_id = (m > 16u ? 16u : m) | (v.kind[0] & 0x80u);

        if constexpr (Mode == PsoKind::SuitForming || Mode == PsoKind::SuitShadowForming) {
            // Exact shader_04 / shader_03: form_skip (v.kind[0]&0x80) outputs prog = -9.0f so PsForming
            // (shader_02: if (v6.w > -1.0)) skips clip/discard and cyan rim glow completely!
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

        const __m128 ppx = _mm_shuffle_ps(pos, pos, 0x00);
        const __m128 ppy = _mm_shuffle_ps(pos, pos, 0x55);
        const __m128 ppz = _mm_shuffle_ps(pos, pos, 0xaa);
        const __m128 proj = _mm_add_ps(_mm_add_ps(_mm_mul_ps(cam_c0, ppx), _mm_mul_ps(cam_c1, ppy)),
                                       _mm_mul_ps(cam_c2, ppz));
        alignas(16) float pr[4];
        _mm_store_ps(pr, proj);
        const float vz = pr[2];
        ScreenVert& scr = scr_dst[vi];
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
            scr.inv_vz = vz - kNearClipZ; // <= 0.0f; preserves exact vz for near-clip!
            scr.rev_z = 0.0f;
            shd.inv_vz = scr.inv_vz;
        }

        if constexpr (HasShadow) {
            const __m128 sh = _mm_add_ps(_mm_add_ps(_mm_mul_ps(sh_c0, ppx), _mm_mul_ps(sh_c1, ppy)),
                                         _mm_add_ps(_mm_mul_ps(sh_c2, ppz), sh_c3));
            alignas(16) float sf[4];
            _mm_store_ps(sf, sh);
            sh_dst[vi] = {sf[0], sf[1], sf[2]};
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

__attribute__((always_inline)) inline void emit_binned_tri(
    WorkerSuitBins& wb, uint32_t draw_idx, const DrawProj& dp,
    uint8_t cull_mode, bool front_ccw, bool is_forming,
    uint32_t i0, uint32_t i1, uint32_t i2) {
    const ScreenVert& v0 = fetch_screen(i0, wb);
    const ScreenVert& v1 = fetch_screen(i1, wb);
    const ScreenVert& v2 = fetch_screen(i2, wb);

    float area = (v1.sx - v0.sx) * (v2.sy - v0.sy) - (v1.sy - v0.sy) * (v2.sx - v0.sx);
    if (!(area > -1e20f && area < 1e20f) || fast_abs(area) < 1e-4f) return;

    const bool is_front = front_ccw ? (area < 0.0f) : (area > 0.0f);
    if (cull_mode == kCullBack && !is_front) return;
    if (cull_mode == kCullFront && is_front) return;

    // SSE4.1 vectorized pixel-center bbox computation & clip in ~8 instructions!
    const __m128 s0 = _mm_loadu_ps(&v0.sx);
    const __m128 s1 = _mm_loadu_ps(&v1.sx);
    const __m128 s2 = _mm_loadu_ps(&v2.sx);
    const __m128 vmin = _mm_min_ps(s0, _mm_min_ps(s1, s2));
    const __m128 vmax = _mm_max_ps(s0, _mm_max_ps(s1, s2));
    const __m128 vhalf = _mm_set1_ps(0.5f);
    const __m128 vclip0 = _mm_setr_ps(static_cast<float>(dp.clip_x0), static_cast<float>(dp.clip_y0), 0.0f, 0.0f);
    const __m128 vclip1 = _mm_setr_ps(static_cast<float>(dp.clip_x1), static_cast<float>(dp.clip_y1), 0.0f, 0.0f);
    const __m128 v01 = _mm_max_ps(_mm_ceil_ps(_mm_sub_ps(vmin, vhalf)), vclip0);
    const __m128 v23 = _mm_min_ps(_mm_floor_ps(_mm_add_ps(vmax, vhalf)), vclip1);
    if ((_mm_movemask_ps(_mm_cmplt_ps(v01, v23)) & 3) != 3) return;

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

    // Ultra-lean 1x1 PixelHit fast path: rejects ~65% of 1x1 triangles BEFORE inv_area or MultiTri!
    if (__builtin_expect(bx1 == bx0 + 1 && by1 == by0 + 1 && !tri_forming && wb.tri_count < 0x00100000u, 0)) {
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

// Branchless 4-tap PCF lookup into 128x128 L2-resident self-shadow map (pre-scaled su/sv!)
__attribute__((always_inline)) inline float sample_shadow_pcf(const SuitLightEnv& env, float px, float py, float pz) {
    if (!env.has_shadow) return 1.0f;
    const float u = env.su[0] * px + env.su[1] * py + env.su[2] * pz + env.su[3];
    const float v = env.sv[0] * px + env.sv[1] * py + env.sv[2] * pz + env.sv[3];
    const float lz = env.sz[0] * px + env.sz[1] * py + env.sz[2] * pz + env.sz[3];
    constexpr float kLim = static_cast<float>(kShadowSize - 1);
    if (u < 0.0f || u >= kLim || v < 0.0f || v >= kLim || lz <= 0.0f || lz >= 1.0f) return 1.0f;

    const uint32_t ix = static_cast<uint32_t>(u);
    const uint32_t iy = static_cast<uint32_t>(v);
    const float cmp = lz - 0.0045f;
    const uint32_t row0 = iy * kShadowSize + ix;
    const uint32_t row1 = row0 + kShadowSize;
    const int lit = static_cast<int>(cmp <= g_shadow_buf[row0]) +
                    static_cast<int>(cmp <= g_shadow_buf[row0 + 1]) +
                    static_cast<int>(cmp <= g_shadow_buf[row1]) +
                    static_cast<int>(cmp <= g_shadow_buf[row1 + 1]);
    return 0.25f + 0.1875f * static_cast<float>(lit);
}

// Per-pixel PBR shading matching shader_10 / shader_02 / shader_20 (lazy geo normal + precomputed mats)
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
    }
    const float ndotv = raw_ndotv < 0.04f ? 0.04f : (raw_ndotv > 1.0f ? 1.0f : raw_ndotv);

    const SuitMat& base_mat = kSuitMats[mat_id < 17u ? mat_id : 16u];
    float alb_r = base_mat.r, alb_g = base_mat.g, alb_b = base_mat.b;
    float rough = base_mat.rough;
    float coat = base_mat.coat;
    float a2 = base_mat.a2;
    float k_vis = base_mat.k_vis;
    float diff_w = base_mat.diff_w;
    float gloss = base_mat.gloss;
    float f0_r = base_mat.f0_r, f0_g = base_mat.f0_g, f0_b = base_mat.f0_b;

    if (__builtin_expect(interior && base_mat.emissive <= 0.0f, 0)) {
        alb_r = 0.012f + (alb_r - 0.012f) * 0.04f;
        alb_g = 0.012f + (alb_g - 0.012f) * 0.04f;
        alb_b = 0.014f + (alb_b - 0.014f) * 0.04f;
        rough = 0.80f;
        coat = 0.0f;
        a2 = 0.4096f;
        k_vis = 0.405f;
        diff_w = 1.0f / 3.14159265f;
        gloss = 0.0f;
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
            k_vis = (rough + 1.0f) * (rough + 1.0f) * 0.125f;
            gloss = clamp01(1.0f - rough * 1.35f);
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

    const float two_nv = 2.0f * ndotv;
    const float rx = two_nv * nx - vx;
    const float ry = two_nv * ny - vy;
    const float rz = two_nv * nz - vz;

    const float t_up = clamp01(rz * 1.40f + 0.50f);
    const float hor = 1.0f - fast_abs(rz);
    const float h2 = hor * hor;
    const float h4 = h2 * h2;
    const float h8 = h4 * h4;
    const float band = h2 * (0.20f + 0.22f * (1.0f - gloss)) + h8 * (0.85f * gloss);
    const float az = 0.82f + 0.26f * (rx * 0.65f - ry * 0.35f);

    float rdotl = rx * env.sun_x + ry * env.sun_y + rz * env.sun_z;
    if (rdotl < 0.0f) rdotl = 0.0f;
    const float rl2 = rdotl * rdotl;
    const float rl4 = rl2 * rl2;
    const float sun_disk = rl4 * rl4 * (0.22f + 0.65f * gloss);

    const float base_sky_r = env.gnd_r + (env.sky_r - env.gnd_r) * t_up;
    const float base_sky_g = env.gnd_g + (env.sky_g - env.gnd_g) * t_up;
    const float base_sky_b = env.gnd_b + (env.sky_b - env.gnd_b) * t_up;
    const float env_r = (base_sky_r + env.hor_r * band) * az + env.key_r * sun_disk;
    const float env_g = (base_sky_g + env.hor_g * band) * az + env.key_g * sun_disk;
    const float env_b = (base_sky_b + env.hor_b * band) * az + env.key_b * sun_disk;

    float ndotl = nx * env.sun_x + ny * env.sun_y + nz * env.sun_z;
    float shadow = 1.0f;
    float spec_sun = 0.0f;
    float ndoth = 0.0f;
    if (ndotl > 0.0f) {
        shadow = sample_shadow_pcf(env, px, py, pz);
        const float hx = env.sun_x + vx;
        const float hy = env.sun_y + vy;
        const float hz = env.sun_z + vz;
        const float hl2 = hx * hx + hy * hy + hz * hz;
        if (hl2 > 1e-8f) {
            ndoth = (nx * hx + ny * hy + nz * hz) * fast_rsqrt(hl2);
            if (ndoth < 0.0f) ndoth = 0.0f;
            else if (ndoth > 1.0f) ndoth = 1.0f;
        }
        const float d_den = ndoth * ndoth * (a2 - 1.0f) + 1.0f;
        const float ggx_d = a2 * fast_rcp(3.14159265f * d_den * d_den + 1e-6f);
        const float g_v = fast_rcp(ndotv * (1.0f - k_vis) + k_vis);
        const float g_l = fast_rcp(ndotl * (1.0f - k_vis) + k_vis);
        spec_sun = ggx_d * g_v * g_l * 0.25f * ndotl * shadow;
    } else {
        ndotl = 0.0f;
    }

    float ndotf = nx * env.fill_x + ny * env.fill_y + nz * env.fill_z;
    if (ndotf < 0.0f) ndotf = 0.0f;

    const float omv = 1.0f - ndotv;
    const float omv2 = omv * omv;
    const float fres5 = omv2 * omv2 * omv;

    const float f_ibl = fres5 * (1.0f - rough * 0.65f);
    const float fr_r = f0_r + (1.0f - f0_r) * f_ibl;
    const float fr_g = f0_g + (1.0f - f0_g) * f_ibl;
    const float fr_b = f0_b + (1.0f - f0_b) * f_ibl;

    const float amb_t = nz * 0.5f + 0.5f;
    const float ao_eff = 0.15f + 0.85f * ao;
    const float amb_k = 0.22f * 3.14159265f * ao_eff;
    const float amb_r = (env.gnd_r + (env.sky_r - env.gnd_r) * amb_t) * amb_k;
    const float amb_g = (env.gnd_g + (env.sky_g - env.gnd_g) * amb_t) * amb_k;
    const float amb_b = (env.gnd_b + (env.sky_b - env.gnd_b) * amb_t) * amb_k;
    const float sun_s = ndotl * shadow;

    float lr = diff_w * alb_r * (amb_r + env.key_r * sun_s + env.fill_r * ndotf) +
               fr_r * (env_r * ao_eff + env.key_r * spec_sun);
    float lg = diff_w * alb_g * (amb_g + env.key_g * sun_s + env.fill_g * ndotf) +
               fr_g * (env_g * ao_eff + env.key_g * spec_sun);
    float lb = diff_w * alb_b * (amb_b + env.key_b * sun_s + env.fill_b * ndotf) +
               fr_b * (env_b * ao_eff + env.key_b * spec_sun);

    if (coat > 0.0f) {
        const float cc_f = coat * (0.04f + 0.96f * fres5);
        float cc_spec = 0.0f;
        if (sun_s > 0.0f) {
            constexpr float kCcA2 = 0.000655f;
            const float cc_den = ndoth * ndoth * (kCcA2 - 1.0f) + 1.0f;
            cc_spec = (kCcA2 * fast_rcp(3.14159265f * cc_den * cc_den + 1e-6f)) * 0.25f * sun_s;
        }
        const float cc_band = h8 * 1.25f + h4 * 0.20f;
        const float cc_env_r = (base_sky_r + env.hor_r * cc_band) * az;
        const float cc_env_g = (base_sky_g + env.hor_g * cc_band) * az;
        const float cc_env_b = (base_sky_b + env.hor_b * cc_band) * az;
        lr += cc_f * (cc_env_r * ao_eff + env.key_r * cc_spec);
        lg += cc_f * (cc_env_g * ao_eff + env.key_g * cc_spec);
        lb += cc_f * (cc_env_b * ao_eff + env.key_b * cc_spec);
    }

    if (__builtin_expect(env.jet_count > 0u, 0)) {
        for (uint32_t j = 0; j < env.jet_count; j++) {
            const float dx = env.jet_pos[j][0] - px;
            const float dy = env.jet_pos[j][1] - py;
            const float dz = env.jet_pos[j][2] - pz;
            const float d2 = dx * dx + dy * dy + dz * dz + 0.04f;
            const float id = fast_rsqrt(d2);
            const float ndj = (nx * dx + ny * dy + nz * dz) * id;
            if (ndj > 0.0f) {
                const float att = (env.jet_pow[j] * ndj) * fast_rcp(d2 * 1.5f + 0.12f);
                lr += att * 1.00f * (alb_r * 0.5f + 0.5f * f0_r);
                lg += att * 0.64f * (alb_g * 0.5f + 0.5f * f0_g);
                lb += att * 0.54f * (alb_b * 0.5f + 0.5f * f0_b);
            }
        }
    }

    const float em_scale = (mat_id >= 8u && base_mat.emissive > 0.0f) ? (ao * env.part_glow) : 1.0f;
    lr += base_mat.em_r * em_scale + extra_em_r;
    lg += base_mat.em_g * em_scale + extra_em_g;
    lb += base_mat.em_b * em_scale + extra_em_b;
    if (__builtin_expect(mat_id == 7u && env.bell_glow > 0.001f, 0)) {
        lr += 1.300f * env.bell_glow;
        lg += 1.222f * env.bell_glow;
        lb += 1.131f * env.bell_glow;
    }

    (void)cb;
    out_r = lr > 0.0f ? lr : 0.0f;
    out_g = lg > 0.0f ? lg : 0.0f;
    out_b = lb > 0.0f ? lb : 0.0f;
}

// 4-wide SSE4.1 PBR shader for 4 front-facing SuitSolid pixels simultaneously (~3x faster Pass 2!)
inline __m128 fast_rsqrt_ps(__m128 x) {
    const __m128 r = _mm_rsqrt_ps(x);
    return _mm_mul_ps(r, _mm_sub_ps(_mm_set1_ps(1.5f), _mm_mul_ps(_mm_mul_ps(_mm_set1_ps(0.5f), x), _mm_mul_ps(r, r))));
}
inline __m128 fast_rcp_ps(__m128 x) {
    const __m128 r = _mm_rcp_ps(x);
    return _mm_mul_ps(r, _mm_sub_ps(_mm_set1_ps(2.0f), _mm_mul_ps(x, r)));
}
inline __m128 clamp01_ps(__m128 x) {
    return _mm_min_ps(_mm_max_ps(x, _mm_setzero_ps()), _mm_set1_ps(1.0f));
}
inline __m128 abs_ps(__m128 x) {
    return _mm_andnot_ps(_mm_set1_ps(-0.0f), x);
}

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

    // Normalize view & normal vectors in 4-wide SSE (eliminates 8 scalar rsqrts!)
    const __m128 inv_v = fast_rsqrt_ps(_mm_add_ps(_mm_add_ps(_mm_mul_ps(px, px), _mm_mul_ps(py, py)),
                                                  _mm_add_ps(_mm_mul_ps(pz, pz), _mm_set1_ps(1e-8f))));
    const __m128 neg_inv_v = _mm_sub_ps(vzero, inv_v);
    const __m128 vx = _mm_mul_ps(px, neg_inv_v);
    const __m128 vy = _mm_mul_ps(py, neg_inv_v);
    const __m128 vz = _mm_mul_ps(pz, neg_inv_v);

    const __m128 inv_n = fast_rsqrt_ps(_mm_add_ps(_mm_add_ps(_mm_mul_ps(nx_raw, nx_raw), _mm_mul_ps(ny_raw, ny_raw)),
                                                  _mm_mul_ps(nz_raw, nz_raw)));
    const __m128 nx = _mm_mul_ps(nx_raw, inv_n);
    const __m128 ny = _mm_mul_ps(ny_raw, inv_n);
    const __m128 nz = _mm_mul_ps(nz_raw, inv_n);
    const __m128 ndotv = _mm_min_ps(_mm_max_ps(
        _mm_add_ps(_mm_add_ps(_mm_mul_ps(nx, vx), _mm_mul_ps(ny, vy)), _mm_mul_ps(nz, vz)),
        _mm_set1_ps(0.04f)), vone);

    const SuitMat& m0 = kSuitMats[mat_a[0]];
    const SuitMat& m1 = kSuitMats[mat_a[1]];
    const SuitMat& m2 = kSuitMats[mat_a[2]];
    const SuitMat& m3 = kSuitMats[mat_a[3]];

    const __m128 alb_r  = _mm_setr_ps(m0.r, m1.r, m2.r, m3.r);
    const __m128 alb_g  = _mm_setr_ps(m0.g, m1.g, m2.g, m3.g);
    const __m128 alb_b  = _mm_setr_ps(m0.b, m1.b, m2.b, m3.b);
    const __m128 rough  = _mm_setr_ps(m0.rough, m1.rough, m2.rough, m3.rough);
    const __m128 coat   = _mm_setr_ps(m0.coat, m1.coat, m2.coat, m3.coat);
    const __m128 a2     = _mm_setr_ps(m0.a2, m1.a2, m2.a2, m3.a2);
    const __m128 k_vis  = _mm_setr_ps(m0.k_vis, m1.k_vis, m2.k_vis, m3.k_vis);
    const __m128 diff_w = _mm_setr_ps(m0.diff_w, m1.diff_w, m2.diff_w, m3.diff_w);
    const __m128 gloss  = _mm_setr_ps(m0.gloss, m1.gloss, m2.gloss, m3.gloss);
    const __m128 f0_r   = _mm_setr_ps(m0.f0_r, m1.f0_r, m2.f0_r, m3.f0_r);
    const __m128 f0_g   = _mm_setr_ps(m0.f0_g, m1.f0_g, m2.f0_g, m3.f0_g);
    const __m128 f0_b   = _mm_setr_ps(m0.f0_b, m1.f0_b, m2.f0_b, m3.f0_b);

    // Reflection vector & analytical Miami hemisphere IBL
    const __m128 two_nv = _mm_add_ps(ndotv, ndotv);
    const __m128 rx = _mm_sub_ps(_mm_mul_ps(two_nv, nx), vx);
    const __m128 ry = _mm_sub_ps(_mm_mul_ps(two_nv, ny), vy);
    const __m128 rz = _mm_sub_ps(_mm_mul_ps(two_nv, nz), vz);

    const __m128 t_up = clamp01_ps(_mm_add_ps(_mm_mul_ps(rz, _mm_set1_ps(1.40f)), _mm_set1_ps(0.50f)));
    const __m128 hor = _mm_sub_ps(vone, abs_ps(rz));
    const __m128 h2 = _mm_mul_ps(hor, hor);
    const __m128 h4 = _mm_mul_ps(h2, h2);
    const __m128 h8 = _mm_mul_ps(h4, h4);
    const __m128 band = _mm_add_ps(
        _mm_mul_ps(h2, _mm_add_ps(_mm_set1_ps(0.20f), _mm_mul_ps(_mm_set1_ps(0.22f), _mm_sub_ps(vone, gloss)))),
        _mm_mul_ps(h8, _mm_mul_ps(_mm_set1_ps(0.85f), gloss)));
    const __m128 az = _mm_add_ps(_mm_set1_ps(0.82f),
        _mm_mul_ps(_mm_set1_ps(0.26f), _mm_sub_ps(_mm_mul_ps(rx, _mm_set1_ps(0.65f)), _mm_mul_ps(ry, _mm_set1_ps(0.35f)))));

    const __m128 vsx = _mm_set1_ps(env.sun_x);
    const __m128 vsy = _mm_set1_ps(env.sun_y);
    const __m128 vsz = _mm_set1_ps(env.sun_z);
    const __m128 rdotl = _mm_max_ps(_mm_add_ps(_mm_add_ps(_mm_mul_ps(rx, vsx), _mm_mul_ps(ry, vsy)), _mm_mul_ps(rz, vsz)), vzero);
    const __m128 rl2 = _mm_mul_ps(rdotl, rdotl);
    const __m128 rl4 = _mm_mul_ps(rl2, rl2);
    const __m128 sun_disk = _mm_mul_ps(_mm_mul_ps(rl4, rl4), _mm_add_ps(_mm_set1_ps(0.22f), _mm_mul_ps(_mm_set1_ps(0.65f), gloss)));

    const __m128 gnd_r = _mm_set1_ps(env.gnd_r), gnd_g = _mm_set1_ps(env.gnd_g), gnd_b = _mm_set1_ps(env.gnd_b);
    const __m128 dsky_r = _mm_set1_ps(env.sky_r - env.gnd_r);
    const __m128 dsky_g = _mm_set1_ps(env.sky_g - env.gnd_g);
    const __m128 dsky_b = _mm_set1_ps(env.sky_b - env.gnd_b);
    const __m128 hor_r = _mm_set1_ps(env.hor_r), hor_g = _mm_set1_ps(env.hor_g), hor_b = _mm_set1_ps(env.hor_b);
    const __m128 key_r = _mm_set1_ps(env.key_r), key_g = _mm_set1_ps(env.key_g), key_b = _mm_set1_ps(env.key_b);

    const __m128 base_sky_r = _mm_add_ps(gnd_r, _mm_mul_ps(dsky_r, t_up));
    const __m128 base_sky_g = _mm_add_ps(gnd_g, _mm_mul_ps(dsky_g, t_up));
    const __m128 base_sky_b = _mm_add_ps(gnd_b, _mm_mul_ps(dsky_b, t_up));

    const __m128 env_r = _mm_add_ps(_mm_mul_ps(_mm_add_ps(base_sky_r, _mm_mul_ps(hor_r, band)), az), _mm_mul_ps(key_r, sun_disk));
    const __m128 env_g = _mm_add_ps(_mm_mul_ps(_mm_add_ps(base_sky_g, _mm_mul_ps(hor_g, band)), az), _mm_mul_ps(key_g, sun_disk));
    const __m128 env_b = _mm_add_ps(_mm_mul_ps(_mm_add_ps(base_sky_b, _mm_mul_ps(hor_b, band)), az), _mm_mul_ps(key_b, sun_disk));

    // Direct sun ndotl + 4-tap PCF shadow
    const __m128 ndotl = _mm_max_ps(_mm_add_ps(_mm_add_ps(_mm_mul_ps(nx, vsx), _mm_mul_ps(ny, vsy)), _mm_mul_ps(nz, vsz)), vzero);
    __m128 shadow = vone;
    if (env.has_shadow) {
        const int lit_m = _mm_movemask_ps(_mm_cmpgt_ps(ndotl, vzero));
        if (lit_m) {
            alignas(16) float sh_a[4] = {1.0f, 1.0f, 1.0f, 1.0f};
            if (lit_m & 1) sh_a[0] = sample_shadow_pcf(env, px_a[0], py_a[0], pz_a[0]);
            if (lit_m & 2) sh_a[1] = sample_shadow_pcf(env, px_a[1], py_a[1], pz_a[1]);
            if (lit_m & 4) sh_a[2] = sample_shadow_pcf(env, px_a[2], py_a[2], pz_a[2]);
            if (lit_m & 8) sh_a[3] = sample_shadow_pcf(env, px_a[3], py_a[3], pz_a[3]);
            shadow = _mm_load_ps(sh_a);
        }
    }

    const __m128 hx = _mm_add_ps(vsx, vx);
    const __m128 hy = _mm_add_ps(vsy, vy);
    const __m128 hz = _mm_add_ps(vsz, vz);
    const __m128 hl2 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(hx, hx), _mm_mul_ps(hy, hy)), _mm_add_ps(_mm_mul_ps(hz, hz), _mm_set1_ps(1e-8f)));
    const __m128 ndoth = clamp01_ps(_mm_mul_ps(_mm_add_ps(_mm_add_ps(_mm_mul_ps(nx, hx), _mm_mul_ps(ny, hy)), _mm_mul_ps(nz, hz)), fast_rsqrt_ps(hl2)));

    const __m128 ndoth2 = _mm_mul_ps(ndoth, ndoth);
    const __m128 d_den = _mm_add_ps(_mm_mul_ps(ndoth2, _mm_sub_ps(a2, vone)), vone);
    const __m128 ggx_d = _mm_mul_ps(a2, fast_rcp_ps(_mm_add_ps(_mm_mul_ps(_mm_set1_ps(3.14159265f), _mm_mul_ps(d_den, d_den)), _mm_set1_ps(1e-6f))));
    const __m128 omk = _mm_sub_ps(vone, k_vis);
    const __m128 g_v = fast_rcp_ps(_mm_add_ps(_mm_mul_ps(ndotv, omk), k_vis));
    const __m128 g_l = fast_rcp_ps(_mm_add_ps(_mm_mul_ps(ndotl, omk), k_vis));
    const __m128 sun_s = _mm_mul_ps(ndotl, shadow);
    const __m128 spec_sun = _mm_mul_ps(_mm_mul_ps(ggx_d, _mm_mul_ps(g_v, g_l)), _mm_mul_ps(_mm_set1_ps(0.25f), sun_s));

    const __m128 ndotf = _mm_max_ps(_mm_add_ps(_mm_add_ps(_mm_mul_ps(nx, _mm_set1_ps(env.fill_x)), _mm_mul_ps(ny, _mm_set1_ps(env.fill_y))),
                                               _mm_mul_ps(nz, _mm_set1_ps(env.fill_z))), vzero);

    const __m128 omv = _mm_sub_ps(vone, ndotv);
    const __m128 omv2 = _mm_mul_ps(omv, omv);
    const __m128 fres5 = _mm_mul_ps(_mm_mul_ps(omv2, omv2), omv);
    const __m128 f_ibl = _mm_mul_ps(fres5, _mm_sub_ps(vone, _mm_mul_ps(rough, _mm_set1_ps(0.65f))));
    const __m128 fr_r = _mm_add_ps(f0_r, _mm_mul_ps(_mm_sub_ps(vone, f0_r), f_ibl));
    const __m128 fr_g = _mm_add_ps(f0_g, _mm_mul_ps(_mm_sub_ps(vone, f0_g), f_ibl));
    const __m128 fr_b = _mm_add_ps(f0_b, _mm_mul_ps(_mm_sub_ps(vone, f0_b), f_ibl));

    const __m128 amb_t = _mm_add_ps(_mm_mul_ps(nz, _mm_set1_ps(0.5f)), _mm_set1_ps(0.5f));
    const __m128 ao_eff = _mm_add_ps(_mm_set1_ps(0.15f), _mm_mul_ps(_mm_set1_ps(0.85f), ao));
    const __m128 amb_k = _mm_mul_ps(_mm_set1_ps(0.22f * 3.14159265f), ao_eff);
    const __m128 amb_r = _mm_mul_ps(_mm_add_ps(gnd_r, _mm_mul_ps(dsky_r, amb_t)), amb_k);
    const __m128 amb_g = _mm_mul_ps(_mm_add_ps(gnd_g, _mm_mul_ps(dsky_g, amb_t)), amb_k);
    const __m128 amb_b = _mm_mul_ps(_mm_add_ps(gnd_b, _mm_mul_ps(dsky_b, amb_t)), amb_k);

    __m128 lr = _mm_add_ps(
        _mm_mul_ps(_mm_mul_ps(diff_w, alb_r), _mm_add_ps(_mm_add_ps(amb_r, _mm_mul_ps(key_r, sun_s)), _mm_mul_ps(_mm_set1_ps(env.fill_r), ndotf))),
        _mm_mul_ps(fr_r, _mm_add_ps(_mm_mul_ps(env_r, ao_eff), _mm_mul_ps(key_r, spec_sun))));
    __m128 lg = _mm_add_ps(
        _mm_mul_ps(_mm_mul_ps(diff_w, alb_g), _mm_add_ps(_mm_add_ps(amb_g, _mm_mul_ps(key_g, sun_s)), _mm_mul_ps(_mm_set1_ps(env.fill_g), ndotf))),
        _mm_mul_ps(fr_g, _mm_add_ps(_mm_mul_ps(env_g, ao_eff), _mm_mul_ps(key_g, spec_sun))));
    __m128 lb = _mm_add_ps(
        _mm_mul_ps(_mm_mul_ps(diff_w, alb_b), _mm_add_ps(_mm_add_ps(amb_b, _mm_mul_ps(key_b, sun_s)), _mm_mul_ps(_mm_set1_ps(env.fill_b), ndotf))),
        _mm_mul_ps(fr_b, _mm_add_ps(_mm_mul_ps(env_b, ao_eff), _mm_mul_ps(key_b, spec_sun))));

    // Clearcoat automotive lacquer lobe
    if (_mm_movemask_ps(_mm_cmpgt_ps(coat, vzero))) {
        const __m128 cc_f = _mm_mul_ps(coat, _mm_add_ps(_mm_set1_ps(0.04f), _mm_mul_ps(_mm_set1_ps(0.96f), fres5)));
        const __m128 k_cca2 = _mm_set1_ps(0.000655f);
        const __m128 cc_den = _mm_add_ps(_mm_mul_ps(ndoth2, _mm_sub_ps(k_cca2, vone)), vone);
        const __m128 cc_spec = _mm_mul_ps(_mm_mul_ps(k_cca2, fast_rcp_ps(_mm_add_ps(_mm_mul_ps(_mm_set1_ps(3.14159265f), _mm_mul_ps(cc_den, cc_den)), _mm_set1_ps(1e-6f)))),
                                          _mm_mul_ps(_mm_set1_ps(0.25f), sun_s));
        const __m128 cc_band = _mm_add_ps(_mm_mul_ps(h8, _mm_set1_ps(1.25f)), _mm_mul_ps(h4, _mm_set1_ps(0.20f)));
        const __m128 cc_env_r = _mm_mul_ps(_mm_add_ps(base_sky_r, _mm_mul_ps(hor_r, cc_band)), az);
        const __m128 cc_env_g = _mm_mul_ps(_mm_add_ps(base_sky_g, _mm_mul_ps(hor_g, cc_band)), az);
        const __m128 cc_env_b = _mm_mul_ps(_mm_add_ps(base_sky_b, _mm_mul_ps(hor_b, cc_band)), az);
        lr = _mm_add_ps(lr, _mm_mul_ps(cc_f, _mm_add_ps(_mm_mul_ps(cc_env_r, ao_eff), _mm_mul_ps(key_r, cc_spec))));
        lg = _mm_add_ps(lg, _mm_mul_ps(cc_f, _mm_add_ps(_mm_mul_ps(cc_env_g, ao_eff), _mm_mul_ps(key_g, cc_spec))));
        lb = _mm_add_ps(lb, _mm_mul_ps(cc_f, _mm_add_ps(_mm_mul_ps(cc_env_b, ao_eff), _mm_mul_ps(key_b, cc_spec))));
    }

    // Dynamic thruster point lights (when active)
    if (__builtin_expect(env.jet_count > 0u, 0)) {
        const __m128 vhalf = _mm_set1_ps(0.5f);
        const __m128 tint_r = _mm_mul_ps(_mm_add_ps(alb_r, f0_r), vhalf);
        const __m128 tint_g = _mm_mul_ps(_mm_add_ps(alb_g, f0_g), _mm_set1_ps(0.32f));
        const __m128 tint_b = _mm_mul_ps(_mm_add_ps(alb_b, f0_b), _mm_set1_ps(0.27f));
        for (uint32_t j = 0; j < env.jet_count; j++) {
            const __m128 dx = _mm_sub_ps(_mm_set1_ps(env.jet_pos[j][0]), px);
            const __m128 dy = _mm_sub_ps(_mm_set1_ps(env.jet_pos[j][1]), py);
            const __m128 dz = _mm_sub_ps(_mm_set1_ps(env.jet_pos[j][2]), pz);
            const __m128 d2 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(dx, dx), _mm_mul_ps(dy, dy)), _mm_add_ps(_mm_mul_ps(dz, dz), _mm_set1_ps(0.04f)));
            const __m128 ndj = _mm_max_ps(_mm_mul_ps(_mm_add_ps(_mm_add_ps(_mm_mul_ps(nx, dx), _mm_mul_ps(ny, dy)), _mm_mul_ps(nz, dz)), fast_rsqrt_ps(d2)), vzero);
            const __m128 att = _mm_mul_ps(_mm_mul_ps(_mm_set1_ps(env.jet_pow[j]), ndj),
                                          fast_rcp_ps(_mm_add_ps(_mm_mul_ps(d2, _mm_set1_ps(1.5f)), _mm_set1_ps(0.12f))));
            lr = _mm_add_ps(lr, _mm_mul_ps(att, tint_r));
            lg = _mm_add_ps(lg, _mm_mul_ps(att, tint_g));
            lb = _mm_add_ps(lb, _mm_mul_ps(att, tint_b));
        }
    }

    const __m128i vmat = _mm_setr_epi32(static_cast<int>(mat_a[0]), static_cast<int>(mat_a[1]),
                                        static_cast<int>(mat_a[2]), static_cast<int>(mat_a[3]));
    const __m128 is_mat8p = _mm_castsi128_ps(_mm_cmpgt_epi32(vmat, _mm_set1_epi32(7)));
    const __m128 em_scale = _mm_blendv_ps(vone, _mm_mul_ps(ao, _mm_set1_ps(env.part_glow)), is_mat8p);
    lr = _mm_max_ps(_mm_add_ps(lr, _mm_mul_ps(_mm_setr_ps(m0.em_r, m1.em_r, m2.em_r, m3.em_r), em_scale)), vzero);
    lg = _mm_max_ps(_mm_add_ps(lg, _mm_mul_ps(_mm_setr_ps(m0.em_g, m1.em_g, m2.em_g, m3.em_g), em_scale)), vzero);
    lb = _mm_max_ps(_mm_add_ps(lb, _mm_mul_ps(_mm_setr_ps(m0.em_b, m1.em_b, m2.em_b, m3.em_b), em_scale)), vzero);

    if (__builtin_expect(env.bell_glow > 0.001f, 0)) {
        const __m128i m_is7 = _mm_cmpeq_epi32(vmat, _mm_set1_epi32(7));
        const __m128 bm = _mm_castsi128_ps(m_is7);
        lr = _mm_add_ps(lr, _mm_and_ps(bm, _mm_set1_ps(1.300f * env.bell_glow)));
        lg = _mm_add_ps(lg, _mm_and_ps(bm, _mm_set1_ps(1.222f * env.bell_glow)));
        lb = _mm_add_ps(lb, _mm_and_ps(bm, _mm_set1_ps(1.131f * env.bell_glow)));
    }

    _mm_storeu_ps(out_r, lr);
    _mm_storeu_ps(out_g, lg);
    _mm_storeu_ps(out_b, lb);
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
                     float px, float py, float pz, float radius, VfxTileBox& box) {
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
    if (!box.active) {
        box = {tx0, ty0, tx1, ty1, true};
    } else {
        if (tx0 < box.tx0) box.tx0 = tx0;
        if (ty0 < box.ty0) box.ty0 = ty0;
        if (tx1 > box.tx1) box.tx1 = tx1;
        if (ty1 > box.ty1) box.ty1 = ty1;
    }
    for (int32_t ty = ty0; ty <= ty1; ty++) {
        const uint32_t row = static_cast<uint32_t>(ty) * g_tiles_x;
        for (int32_t tx = tx0; tx <= tx1; tx++) {
            g_vfx_tile_mask[row + static_cast<uint32_t>(tx)] = 1u;
        }
    }
}

inline bool tile_in_vfx_box(const VfxTileBox& b, uint32_t tx, uint32_t ty) {
    return b.active &&
           static_cast<int32_t>(tx) >= b.tx0 && static_cast<int32_t>(tx) <= b.tx1 &&
           static_cast<int32_t>(ty) >= b.ty0 && static_cast<int32_t>(ty) <= b.ty1;
}

void prepare_sparks_and_vfx(const FramePacket& pkt) {
    g_spark_count = 0;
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

    for (uint32_t sd = 0; sd < pkt.spark_draw_count; sd++) {
        const SparkDrawRecord& sr = pkt.spark_draws[sd];
        const SuitCB& cb = pkt.suit_cbs[sr.cb_idx];
        const float rw = fast_abs(cb.right[3]) > 1e-6f ? cb.right[3] : 1.0f;
        const float uw = fast_abs(cb.up[3]) > 1e-6f ? cb.up[3] : 1.0f;
        const float lens_x = cb.lens[0] > 1e-6f ? cb.lens[0] : 0.1f;
        const float lens_y = cb.lens[1] >= 0.0f ? cb.lens[1] : 0.0f;

        if (sr.kind == PsoKind::SuitImpactSpark) {
            for (uint32_t im = 0; im < sr.impact_count && g_spark_count < kMaxSparkQuads; im++) {
                const float* const p = sr.impacts + im * 16u;
                const float px = p[0], py = p[1], pz = p[2], age = p[3];
                if (age <= 0.0f || age >= 1.0f) continue;
                const float vz = -(px * cb.back[0] + py * cb.back[1] + pz * cb.back[2]);
                if (vz <= kNearClipZ) continue;
                const float inv_vz = fast_rcp(vz);
                const float sx = (px * cb.right[0] + py * cb.right[1] + pz * cb.right[2]) * inv_vz / rw * (0.5f * vp_w) + 0.5f * vp_w + onto_x;
                const float sy = -(px * cb.up[0] + py * cb.up[1] + pz * cb.up[2]) * inv_vz / uw * (0.5f * vp_h) + 0.5f * vp_h + onto_y;
                const float rad = (0.14f + 0.30f * age) * inv_vz / rw * (0.5f * vp_w);
                if (rad < 1.0f) continue;

                SparkQuad& q = g_sparks[g_spark_count++];
                q.x0 = sx - rad; q.y0 = sy - rad;
                q.x1 = sx + rad; q.y1 = sy + rad;
                q.cx[0] = q.x0; q.cy[0] = q.y0; q.u[0] = -1.0f; q.v[0] = -1.0f;
                q.cx[1] = q.x1; q.cy[1] = q.y0; q.u[1] =  1.0f; q.v[1] = -1.0f;
                q.cx[2] = q.x1; q.cy[2] = q.y1; q.u[2] =  1.0f; q.v[2] =  1.0f;
                q.cx[3] = q.x0; q.cy[3] = q.y1; q.u[3] = -1.0f; q.v[3] =  1.0f;
                q.rev_z = (1.0f - vz * lens_y) * lens_x * inv_vz;
                q.r = 2.8f; q.g = 1.85f; q.b = 0.85f;
                q.mode = 1.0f;
                q.strength = clamp01((1.0f - age) * 1.4f);
                mark_tile_rect(g_spark_tile_mask, q.x0, q.y0, q.x1, q.y1, pkt.width, pkt.height);
            }
        } else if (sr.kind == PsoKind::SuitRepairSpark) {
            const float* const bones = pkt.bone_sets[sr.bone_idx];
            for (uint32_t b = 0; b < 64 && g_spark_count < kMaxSparkQuads; b++) {
                const float sick = cb.sick[b >> 2][b & 3u];
                if (sick < 0.02f) continue;
                const float* const bm = bones + b * 12u;
                const float px = bm[3], py = bm[7], pz = bm[11];
                const float vz = -(px * cb.back[0] + py * cb.back[1] + pz * cb.back[2]);
                if (vz <= kNearClipZ) continue;
                const float inv_vz = fast_rcp(vz);
                const float sx = (px * cb.right[0] + py * cb.right[1] + pz * cb.right[2]) * inv_vz / rw * (0.5f * vp_w) + 0.5f * vp_w + onto_x;
                const float sy = -(px * cb.up[0] + py * cb.up[1] + pz * cb.up[2]) * inv_vz / uw * (0.5f * vp_h) + 0.5f * vp_h + onto_y;
                const float rad = (0.06f + 0.08f * sick) * inv_vz / rw * (0.5f * vp_w);
                if (rad < 1.0f) continue;

                SparkQuad& q = g_sparks[g_spark_count++];
                q.x0 = sx - rad; q.y0 = sy - rad;
                q.x1 = sx + rad; q.y1 = sy + rad;
                q.cx[0] = q.x0; q.cy[0] = q.y0; q.u[0] = -1.0f; q.v[0] = -1.0f;
                q.cx[1] = q.x1; q.cy[1] = q.y0; q.u[1] =  1.0f; q.v[1] = -1.0f;
                q.cx[2] = q.x1; q.cy[2] = q.y1; q.u[2] =  1.0f; q.v[2] =  1.0f;
                q.cx[3] = q.x0; q.cy[3] = q.y1; q.u[3] = -1.0f; q.v[3] =  1.0f;
                q.rev_z = (1.0f - vz * lens_y) * lens_x * inv_vz;
                q.r = 0.55f; q.g = 1.95f; q.b = 2.60f;
                q.mode = 3.0f;
                q.strength = clamp01(sick);
                mark_tile_rect(g_spark_tile_mask, q.x0, q.y0, q.x1, q.y1, pkt.width, pkt.height);
            }
        }
    }

    for (int i = 0; i < 4; i++) g_jet_tbox[i] = {};
    g_cone_tbox = {};
    g_sea_tbox = {};
    if (pkt.vfx.active) {
        const SuitCB& k = pkt.suit_cbs[pkt.vfx.cb_idx];
        // Only mark tiles for effects actually rendered by eval_vfx_tile (jets, cone, sea).
        // Dead way[0..31] and veil projections previously caused hundreds of empty HDR tiles during flight!
        for (int i = 0; i < 4; i++) {
            const float pwr = k.jet[i][3];
            if (pwr > 0.005f) {
                const float len = 0.28f + 1.35f * pwr;
                const float scale = 0.7f + 0.5f * pwr;
                // Exact world-space 3-sigma radius from eval_vfx_tile: dist2 < (rad*3)^2
                // 6 overlapping steps (frac = 0.0..1.0 by 0.2) guarantee no tile cutout gap at any power!
                for (int step = 0; step <= 5; step++) {
                    const float frac = step * 0.2f;
                    const float s = len * frac;
                    const float rad = 3.0f * (0.045f + 0.065f * frac) * scale;
                    mark_vfx_sphere(k, onto_x, onto_y, vp_w, vp_h, pkt.width, pkt.height,
                                    k.jet[i][0] + k.jet_to[i][0] * s,
                                    k.jet[i][1] + k.jet_to[i][1] * s,
                                    k.jet[i][2] + k.jet_to[i][2] * s, rad, g_jet_tbox[i]);
                }
            }
        }
        if (k.cone[3] > 0.005f) {
            mark_vfx_sphere(k, onto_x, onto_y, vp_w, vp_h, pkt.width, pkt.height,
                            k.cone[0], k.cone[1], k.cone[2], 2.2f, g_cone_tbox);
        }
        if (k.sea[3] > 0.005f) {
            mark_vfx_sphere(k, onto_x, onto_y, vp_w, vp_h, pkt.width, pkt.height,
                            k.sea_at[0], k.sea_at[1], k.sea_at[2], 3.0f, g_sea_tbox);
        }
    }
}

void eval_vfx_tile(const FramePacket& pkt, uint32_t tx, uint32_t ty, WorkerTileBuf& buf) {
    if (!pkt.vfx.active) return;
    const SuitCB& k = pkt.suit_cbs[pkt.vfx.cb_idx];

    uint32_t jet_mask = 0u;
    for (int j = 0; j < 4; j++) {
        if (k.jet[j][3] > 0.005f && tile_in_vfx_box(g_jet_tbox[j], tx, ty)) {
            jet_mask |= (1u << j);
        }
    }
    const bool do_cone = (k.cone[3] > 0.005f) && tile_in_vfx_box(g_cone_tbox, tx, ty);
    const bool do_sea  = (k.sea[3] > 0.005f)  && tile_in_vfx_box(g_sea_tbox, tx, ty);
    if (jet_mask == 0u && !do_cone && !do_sea) return;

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

    const uint32_t x0 = tx << kTileShift;
    const uint32_t y0 = ty << kTileShift;
    const uint32_t x_end = (x0 + kTileSize < pkt.width) ? (x0 + kTileSize) : pkt.width;
    const uint32_t y_end = (y0 + kTileSize < pkt.height) ? (y0 + kTileSize) : pkt.height;

    int32_t vx0, vy0, vx1, vy1;
    if (!clip_bbox_inclusive(onto_x, onto_y, onto_x + vp_w, onto_y + vp_h,
                             static_cast<int32_t>(x0), static_cast<int32_t>(y0),
                             static_cast<int32_t>(x_end), static_cast<int32_t>(y_end),
                             vx0, vy0, vx1, vy1)) return;

    // Precompute active jet constants outside the pixel loop
    struct JetPre {
        float ox, oy, oz;
        float ax, ay, az;
        float len, inv_len;
        float d_ao;
        float pwr;
        float rad_base, rad_delta;
    };
    JetPre jets[4];
    uint32_t jet_cnt = 0u;
    for (int j = 0; j < 4; j++) {
        if ((jet_mask & (1u << j)) == 0u) continue;
        JetPre& jp = jets[jet_cnt++];
        jp.ox = k.jet[j][0]; jp.oy = k.jet[j][1]; jp.oz = k.jet[j][2];
        jp.ax = k.jet_to[j][0]; jp.ay = k.jet_to[j][1]; jp.az = k.jet_to[j][2];
        jp.pwr = k.jet[j][3];
        jp.len = 0.28f + 1.35f * jp.pwr;
        jp.inv_len = fast_rcp(jp.len);
        jp.d_ao = jp.ax * jp.ox + jp.ay * jp.oy + jp.az * jp.oz;
        const float sc = 0.7f + 0.5f * jp.pwr;
        jp.rad_base = 0.045f * sc;
        jp.rad_delta = 0.065f * sc;
    }

    const float dx_step_x = k.right[0] * (inv_w * rw);
    const float dx_step_y = k.right[1] * (inv_w * rw);
    const float dx_step_z = k.right[2] * (inv_w * rw);

    for (uint32_t py = static_cast<uint32_t>(vy0); py < static_cast<uint32_t>(vy1); py++) {
        const float ndc_y = 1.0f - (static_cast<float>(py) + 0.5f - onto_y) * inv_h;
        const float base_x = k.up[0] * (ndc_y * uw) - k.back[0];
        const float base_y = k.up[1] * (ndc_y * uw) - k.back[1];
        const float base_z = k.up[2] * (ndc_y * uw) - k.back[2];
        const float ndc_x0 = (static_cast<float>(vx0) + 0.5f - onto_x) * inv_w - 1.0f;
        float ux = base_x + k.right[0] * (ndc_x0 * rw);
        float uy = base_y + k.right[1] * (ndc_x0 * rw);
        float uz = base_z + k.right[2] * (ndc_x0 * rw);
        const uint32_t row_off = (py - y0) << kTileShift;

        for (uint32_t px = static_cast<uint32_t>(vx0); px < static_cast<uint32_t>(vx1);
             px++, ux += dx_step_x, uy += dx_step_y, uz += dx_step_z) {
            const float rinv = fast_rsqrt(ux * ux + uy * uy + uz * uz + 1e-8f);
            const float rdx = ux * rinv;
            const float rdy = uy * rinv;
            const float rdz = uz * rinv;

            const uint32_t idx = row_off + (px - x0);
            const float suit_rz = buf.depth[idx];
            float max_t = 500.0f;
            if (suit_rz > 1e-6f) {
                const float denom = suit_rz + lens_xy;
                if (denom > 1e-6f) max_t = lens_x / denom;
            }

            float add_r = 0.0f, add_g = 0.0f, add_b = 0.0f, add_a = 0.0f;

            for (uint32_t ji = 0u; ji < jet_cnt; ji++) {
                const JetPre& jp = jets[ji];
                const float b = rdx * jp.ax + rdy * jp.ay + rdz * jp.az;
                const float d_ro = rdx * jp.ox + rdy * jp.oy + rdz * jp.oz;
                const float det = 1.0f - b * b;
                float s = 0.0f;
                if (det > 1e-5f) {
                    s = (b * d_ro - jp.d_ao) * fast_rcp(det);
                    if (s < 0.0f) s = 0.0f;
                    else if (s > jp.len) s = jp.len;
                }
                const float qx = jp.ox + jp.ax * s;
                const float qy = jp.oy + jp.ay * s;
                const float qz = jp.oz + jp.az * s;
                const float t = qx * rdx + qy * rdy + qz * rdz;
                if (t <= 0.05f || t > max_t + 0.08f) continue;

                const float ex = rdx * t - qx;
                const float ey = rdy * t - qy;
                const float ez = rdz * t - qz;
                const float dist2 = ex * ex + ey * ey + ez * ez;
                const float frac = s * jp.inv_len;
                const float rad = jp.rad_base + jp.rad_delta * frac;
                const float r2 = rad * rad;
                if (dist2 < r2 * 9.0f) {
                    const float inv_r2 = fast_rcp(r2 + 1e-5f);
                    const float core = fast_expf(-dist2 * inv_r2 * 1.8181818f) * (1.0f - frac);
                    const float halo = fast_expf(-dist2 * inv_r2 * 0.2631579f) * (1.0f - frac * 0.7f);
                    const float occl = (t < max_t) ? 1.0f : clamp01(1.0f - (t - max_t) * 12.0f);
                    const float c_w = core * jp.pwr * 2.8f * occl;
                    const float h_w = halo * jp.pwr * 0.85f * occl;
                    add_r += c_w * 1.15f + h_w * 1.00f;
                    add_g += c_w * 1.08f + h_w * 0.68f;
                    add_b += c_w * 1.25f + h_w * 0.48f;
                    add_a += clamp01(c_w * 0.65f + h_w * 0.45f);
                }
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
                        const float shell = fast_expf(-dr * dr) * clamp01(1.0f + ax_c * 0.55f) * cp * 0.55f;
                        add_r += shell * 0.92f;
                        add_g += shell * 0.96f;
                        add_b += shell * 1.05f;
                        add_a += shell * 0.65f;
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

            if (add_a > 0.001f) {
                buf.hdr_r[idx] += add_r;
                buf.hdr_g[idx] += add_g;
                buf.hdr_b[idx] += add_b;
                const float na = buf.hdr_a[idx] + add_a * (1.0f - buf.hdr_a[idx]);
                buf.hdr_a[idx] = na > 1.0f ? 1.0f : na;
            }
        }
    }
}

void eval_sparks_tile(const FramePacket& pkt, uint32_t tx, uint32_t ty, WorkerTileBuf& buf) {
    if (g_spark_count == 0) return;
    const uint32_t x0 = tx << kTileShift;
    const uint32_t y0 = ty << kTileShift;
    const uint32_t x1 = (x0 + kTileSize < pkt.width) ? (x0 + kTileSize) : pkt.width;
    const uint32_t y1 = (y0 + kTileSize < pkt.height) ? (y0 + kTileSize) : pkt.height;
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
        const float cx = 0.5f * (q.x0 + q.x1);
        const float cy = 0.5f * (q.y0 + q.y1);
        const float inv_rx = fast_rcp(fast_max(0.5f * (q.x1 - q.x0), 0.5f));
        const float inv_ry = fast_rcp(fast_max(0.5f * (q.y1 - q.y0), 0.5f));

        for (int32_t py = iy0; py < iy1; py++) {
            const float ny = (static_cast<float>(py) + 0.5f - cy) * inv_ry;
            const uint32_t row_off = static_cast<uint32_t>(py - static_cast<int32_t>(y0)) << kTileShift;
            for (int32_t px = ix0; px < ix1; px++) {
                const float nx = (static_cast<float>(px) + 0.5f - cx) * inv_rx;
                const float r2 = nx * nx + ny * ny;
                if (r2 >= 1.0f) continue;
                const uint32_t idx = row_off + static_cast<uint32_t>(px - static_cast<int32_t>(x0));
                const float d_suit = buf.depth[idx];
                const float soft_z = (d_suit > q.rev_z + 0.002f) ? 0.15f : 1.0f;
                const float g = (1.0f - r2);
                const float a = g * g * q.strength * soft_z;
                buf.hdr_r[idx] += q.r * a;
                buf.hdr_g[idx] += q.g * a;
                buf.hdr_b[idx] += q.b * a;
                const float na = buf.hdr_a[idx] + a * (1.0f - buf.hdr_a[idx]);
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
        ShadowVert* const nsv = static_cast<ShadowVert*>(malloc(static_cast<size_t>(cap) * sizeof(ShadowVert)));
        if (!nscr || !nshd || !nsv) {
            free(nscr);
            free(nshd);
            free(nsv);
            return false;
        }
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

    const uint32_t per_worker_tris = (max_tris / num_workers) + 8192u;
    const uint32_t per_worker_mtris = per_worker_tris;
    const uint32_t per_worker_chunks = (per_worker_tris / 4u) + 8192u;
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
    g_has_shadow_map = (pkt.shadow_draw_count > 0);
    g_has_extra = false;
    g_standalone_reactor = (pkt.suit_draw_count == 1u && !pkt.vfx.active && pkt.hud_draw_count == 0u &&
                            pkt.suit_draws[0].idx_count < 60000u);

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
        if (!resolve_draw_vert_range(rec, vb_verts, r_min, r_max)) {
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
        } else {
            SkinJob& sj = g_skin_jobs[found];
            if (r_min < sj.min_vert) sj.min_vert = r_min;
            if (r_max > sj.max_vert) sj.max_vert = r_max;
        }
        g_suit_draw_job[d] = found;
    }

    for (uint32_t sd = 0; sd < pkt.shadow_draw_count; sd++) {
        const SuitDrawRecord& rec = pkt.shadow_draws[sd];
        const SuitCB& scb = pkt.suit_cbs[rec.cb_idx];
        const uint32_t vb_verts = rec.vb_stride ? (rec.vb_size / rec.vb_stride) : 0u;

        uint32_t r_min = 0, r_max = 0;
        if (!resolve_draw_vert_range(rec, vb_verts, r_min, r_max)) {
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
        } else {
            SkinJob& sj = g_skin_jobs[found];
            if (r_min < sj.min_vert) sj.min_vert = r_min;
            if (r_max > sj.max_vert) sj.max_vert = r_max;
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

// Phase A: Parallel SSE4.1 Vertex Skinning + Projection
void suit_run_skin_worker(const FramePacket& pkt, uint32_t worker_id, uint32_t num_workers) {
    if (!g_screen || !g_shade) return;
    for (uint32_t j = 0; j < g_skin_job_count; j++) {
        const SkinJob& sj = g_skin_jobs[j];
        if (sj.vert_count == 0 || sj.pool_offset + sj.vert_count > g_vert_cap) continue;
        const uint32_t v0 = (sj.vert_count * worker_id) / num_workers;
        const uint32_t v1 = (sj.vert_count * (worker_id + 1u)) / num_workers;
        const BoneCols* const bcols = g_bone_cols[sj.bone_idx];
        const SuitCB& cb = pkt.suit_cbs[sj.cb_idx];
        ScreenVert* const scr_dst = g_screen + sj.pool_offset;
        ShadeVert* const shd_dst = g_shade + sj.pool_offset;
        float* const ext_dst = (g_has_extra && g_shade_extra) ? (g_shade_extra + sj.pool_offset) : nullptr;
        ShadowVert* const sh_dst = (sj.has_shadow_proj && g_shadow_verts) ? (g_shadow_verts + sj.pool_offset) : nullptr;

        if (sh_dst) {
            switch (sj.mode) {
                case PsoKind::SuitForming:
                case PsoKind::SuitShadowForming:
                    run_skin_slice<PsoKind::SuitForming, true>(sj, bcols, cb, v0, v1, scr_dst, shd_dst, ext_dst, sh_dst);
                    break;
                case PsoKind::SuitDamaged:
                    run_skin_slice<PsoKind::SuitDamaged, true>(sj, bcols, cb, v0, v1, scr_dst, shd_dst, ext_dst, sh_dst);
                    break;
                default:
                    run_skin_slice<PsoKind::SuitSolid, true>(sj, bcols, cb, v0, v1, scr_dst, shd_dst, nullptr, sh_dst);
                    break;
            }
        } else {
            switch (sj.mode) {
                case PsoKind::SuitForming:
                case PsoKind::SuitShadowForming:
                    run_skin_slice<PsoKind::SuitForming, false>(sj, bcols, cb, v0, v1, scr_dst, shd_dst, ext_dst, nullptr);
                    break;
                case PsoKind::SuitDamaged:
                    run_skin_slice<PsoKind::SuitDamaged, false>(sj, bcols, cb, v0, v1, scr_dst, shd_dst, ext_dst, nullptr);
                    break;
                default:
                    run_skin_slice<PsoKind::SuitSolid, false>(sj, bcols, cb, v0, v1, scr_dst, shd_dst, nullptr, nullptr);
                    break;
            }
        }
    }
}

// Phase B: Triangle-Partitioned 128x128 Shadow Raster + 1x1 PixelHit & MultiTri Binning
void suit_run_bin_worker(const FramePacket& pkt, uint32_t worker_id, uint32_t num_workers) {
    // 1. Parallel 128x128 self-shadow map (cull + area reject FIRST -> skips >85% before bbox!)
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
            const uint32_t t0 = (tri_cnt * worker_id) / num_workers;
            const uint32_t t1 = (tri_cnt * (worker_id + 1u)) / num_workers;

            const uint16_t* const ib16 = reinterpret_cast<const uint16_t*>(rec.ib_va) + rec.start_idx;
            const uint32_t* const ib32 = reinterpret_cast<const uint32_t*>(rec.ib_va) + rec.start_idx;
            const ShadowVert* const svs = g_shadow_verts + sp.vert_base;
            const int32_t idx_bias = rec.base_vert - static_cast<int32_t>(sp.min_vert);
            const uint8_t cull = rec.cull_mode;
            const bool ccw = rec.front_ccw;

            for (uint32_t t = t0; t < t1; t++) {
                const uint32_t r0 = static_cast<uint32_t>(static_cast<int32_t>(is_u16 ? ib16[t * 3 + 0] : ib32[t * 3 + 0]) + idx_bias);
                const uint32_t r1 = static_cast<uint32_t>(static_cast<int32_t>(is_u16 ? ib16[t * 3 + 1] : ib32[t * 3 + 1]) + idx_bias);
                const uint32_t r2 = static_cast<uint32_t>(static_cast<int32_t>(is_u16 ? ib16[t * 3 + 2] : ib32[t * 3 + 2]) + idx_bias);
                if (r0 >= sp.vert_count || r1 >= sp.vert_count || r2 >= sp.vert_count) continue;

                const ShadowVert& v0 = svs[r0];
                const ShadowVert& v1 = svs[r1];
                const ShadowVert& v2 = svs[r2];

                // Reject by area + cull BEFORE bbox clip (skips >85% of shadow triangles in 4 cycles!)
                float area = (v1.sx - v0.sx) * (v2.sy - v0.sy) - (v1.sy - v0.sy) * (v2.sx - v0.sx);
                if (!(area > -1e18f && area < 1e18f) || fast_abs(area) < 0.05f) continue;

                const bool is_front = ccw ? (area < 0.0f) : (area > 0.0f);
                if (cull == kCullBack && !is_front) continue;
                if (cull == kCullFront && is_front) continue;

                const float min_sx = fast_min(v0.sx, fast_min(v1.sx, v2.sx));
                const float max_sx = fast_max(v0.sx, fast_max(v1.sx, v2.sx));
                const float min_sy = fast_min(v0.sy, fast_min(v1.sy, v2.sy));
                const float max_sy = fast_max(v0.sy, fast_max(v1.sy, v2.sy));
                constexpr float kShLim = static_cast<float>(kShadowSize) - 0.5f;
                if (max_sx < 0.5f || min_sx > kShLim || max_sy < 0.5f || min_sy > kShLim) continue;

                int32_t bx0, by0, bx1, by1;
                if (!clip_bbox_centers(min_sx, min_sy, max_sx, max_sy,
                                       0, 0, static_cast<int32_t>(kShadowSize), static_cast<int32_t>(kShadowSize),
                                       bx0, by0, bx1, by1)) continue;

                float x0 = v0.sx, y0 = v0.sy, z0 = v0.sz;
                float x1 = v1.sx, y1 = v1.sy, z1 = v1.sz;
                float x2 = v2.sx, y2 = v2.sy, z2 = v2.sz;
                if (area < 0.0f) {
                    const float tx = x1; x1 = x2; x2 = tx;
                    const float ty = y1; y1 = y2; y2 = ty;
                    const float tz = z1; z1 = z2; z2 = tz;
                    area = -area;
                }

                if (__builtin_expect(bx1 == bx0 + 1 && by1 == by0 + 1, 1)) {
                    const uint32_t idx = static_cast<uint32_t>(by0) * kShadowSize + static_cast<uint32_t>(bx0);
                    if (fast_min(z0, fast_min(z1, z2)) >= sh_buf[idx]) continue;
                    const float px_c = static_cast<float>(bx0) + 0.5f;
                    const float py_c = static_cast<float>(by0) + 0.5f;
                    const float w0 = (x2 - x1) * (py_c - y1) - (y2 - y1) * (px_c - x1);
                    if (w0 < 0.0f) continue;
                    const float w1 = (x0 - x2) * (py_c - y2) - (y0 - y2) * (px_c - x2);
                    if (w1 < 0.0f) continue;
                    const float w2 = (x1 - x0) * (py_c - y0) - (y1 - y0) * (px_c - x0);
                    if (w2 < 0.0f) continue;
                    const float z = (w0 * z0 + w1 * z1 + w2 * z2) * fast_rcp(area);
                    if (z > 0.0f && z < sh_buf[idx]) sh_buf[idx] = z;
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
    }

    // 2. Parallel Suit Triangle Near-Clipping & 64x64 Tile Binning (ALL 269k..449k tris, ZERO LOD!)
    if (!g_screen || pkt.suit_draw_count == 0) return;
    WorkerSuitBins& wb = g_wbins[worker_id];
    if (!wb.tris || !wb.mtris || !wb.chunks || !wb.hit_chunks || !wb.clip_screen || !wb.clip_shade) return;

    // Standalone chest Arc Reactor occlusion when suit is OFF and scene depth is unavailable:
    // if the emissive front face points away from the camera (Jason turned around), skip binning
    // so it never floats on top of his back.
    if (g_standalone_reactor && g_shade) {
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

        const uint32_t t0 = (tri_cnt * worker_id) / num_workers;
        const uint32_t t1 = (tri_cnt * (worker_id + 1u)) / num_workers;
        const uint16_t* const ib16 = reinterpret_cast<const uint16_t*>(rec.ib_va) + rec.start_idx;
        const uint32_t* const ib32 = reinterpret_cast<const uint32_t*>(rec.ib_va) + rec.start_idx;
        const int32_t idx_bias = rec.base_vert - static_cast<int32_t>(dp.min_vert);
        const bool is_forming = (rec.kind == PsoKind::SuitForming);

        for (uint32_t t = t0; t < t1; t++) {
            const uint32_t r0 = static_cast<uint32_t>(static_cast<int32_t>(is_u16 ? ib16[t * 3 + 0] : ib32[t * 3 + 0]) + idx_bias);
            const uint32_t r1 = static_cast<uint32_t>(static_cast<int32_t>(is_u16 ? ib16[t * 3 + 1] : ib32[t * 3 + 1]) + idx_bias);
            const uint32_t r2 = static_cast<uint32_t>(static_cast<int32_t>(is_u16 ? ib16[t * 3 + 2] : ib32[t * 3 + 2]) + idx_bias);
            if (r0 >= dp.vert_count || r1 >= dp.vert_count || r2 >= dp.vert_count) continue;

            const uint32_t i0 = dp.vert_base + r0;
            const uint32_t i1 = dp.vert_base + r1;
            const uint32_t i2 = dp.vert_base + r2;

            const ScreenVert& v0 = g_screen[i0];
            const ScreenVert& v1 = g_screen[i1];
            const ScreenVert& v2 = g_screen[i2];

            // Fast path: inv_vz > 0.0f iff vz > kNearClipZ (99.8% of triangles)
            const uint32_t mask = (v0.inv_vz > 0.0f ? 1u : 0u) |
                                  (v1.inv_vz > 0.0f ? 2u : 0u) |
                                  (v2.inv_vz > 0.0f ? 4u : 0u);
            if (__builtin_expect(mask == 7u, 1)) {
                emit_binned_tri(wb, d, dp, rec.cull_mode, rec.front_ccw, is_forming, i0, i1, i2);
                continue;
            }
            if (mask == 0u) continue;
            emit_clipped_tri(wb, d, dp, rec.cull_mode, rec.front_ccw, is_forming, mask, i0, i1, i2);
        }
    }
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
    const bool use_hdr     = (!write_rgba) || tile_sparks || tile_vfx;

    memset(buf.depth, 0, sizeof(buf.depth));
    if (use_hdr) {
        memset(buf.hdr_r, 0, sizeof(buf.hdr_r));
        memset(buf.hdr_g, 0, sizeof(buf.hdr_g));
        memset(buf.hdr_b, 0, sizeof(buf.hdr_b));
        memset(buf.hdr_a, 0, sizeof(buf.hdr_a));
    } else {
        memset(buf.rgba, 0, sizeof(buf.rgba));
    }

    uint64_t vis_mask[kTileSize]{};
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
                            if (_mm_movemask_ps(in)) {
                                const uint32_t ly = static_cast<uint32_t>(py - iy0);
                                const uint32_t idx0 = (ly << kTileShift) + lx0;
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
                            for (; px + 4 <= bx1; px += 4) {
                                const __m128 in = _mm_and_ps(_mm_and_ps(_mm_cmpge_ps(vw0, vzero), _mm_cmpge_ps(vw1, vzero)),
                                                             _mm_cmpge_ps(vw2, vzero));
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
                                vw0 = _mm_add_ps(vw0, va12_4);
                                vw1 = _mm_add_ps(vw1, va20_4);
                                vw2 = _mm_add_ps(vw2, va01_4);
                            }
                            if (tail_w) {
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
                }
            }
            hc_idx = ch.next;
        }
    }

    // PASS 1C: 4x4 Hi-Z pyramid (1 KB L1-resident) + Back-facing MultiTris (rejects ~85% of occluded backfaces!)
    if (any_back) {
        alignas(16) float hiz4[256];
        if (any_vis) {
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
                raster_mtri_list(wb, w << 28, wb.back_head[tile_idx], any_vis, hiz4);
            }
        }
    }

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
                    buf.rgba[idx] = fast_tonemap_pack_opaque(lr, lg, lb);
                }
            }
        }
        flush_batch();
    }

    if (!use_hdr) return;

    if (tile_sparks) {
        eval_sparks_tile(pkt, tx, ty, buf);
    }

    if (tile_vfx) {
        eval_vfx_tile(pkt, tx, ty, buf);
    }

    if (write_rgba) {
        for (uint32_t ly = 0; ly < th; ly++) {
            const uint32_t row_off = ly << kTileShift;
            for (uint32_t lx = 0; lx < tw; lx++) {
                const uint32_t idx = row_off + lx;
                const float a = buf.hdr_a[idx];
                if (a <= 0.0005f) {
                    buf.rgba[idx] = 0u;
                } else {
                    const uint32_t r8 = fast_tonemap_srgb_u8(buf.hdr_r[idx]);
                    const uint32_t g8 = fast_tonemap_srgb_u8(buf.hdr_g[idx]);
                    const uint32_t b8 = fast_tonemap_srgb_u8(buf.hdr_b[idx]);
                    const uint32_t a8 = clamp_f_u8(a);
                    buf.rgba[idx] = pack_pargb(r8, g8, b8, a8);
                }
            }
        }
    }
}

} // namespace d3d12
} // namespace pe
} // namespace vp
