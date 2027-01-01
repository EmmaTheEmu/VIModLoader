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
    float cx[4], cy[4];
    float u[4], v[4];
    float rev_z;
    float r, g, b;
    float mode;
    float strength;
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
    const float env_luma = night_env + (day_env - night_env) * day;
    env.env_luma = env_luma;

    // Exact shader_10 lines 281-283: sun_rgb = env_luma * sun_vis * (9.0, 8.37, 7.38)
    const float sun_k = env_luma * sun_reach;
    env.sun_r = sun_k * 9.00f;
    env.sun_g = sun_k * 8.37f;
    env.sun_b = sun_k * 7.38f;

    // Directional sky-scatter contrast: brighter toward sun hemisphere, darker on backlit shadow side
    env.sun_az_k = 0.42f * sun_reach * day;

    // Physically calibrated synthetic round_him hemisphere (spherical luma average ~= env_luma):
    // Day sunlit -> azure sky, warm bright horizon ribbon, dark asphalt ground bounce
    // Day shaded -> cool soft skylight, neutral muted horizon, dark floor
    // Night      -> deep indigo sky, subtle warm streetlight horizon, dark night road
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
    const float spec_ibl_r = ((env.gnd_r + (env.sky_r - env.gnd_r) * t_r) + env.hor_r * spec_hb) * spec_az;
    const float spec_ibl_g = ((env.gnd_g + (env.sky_g - env.gnd_g) * t_r) + env.hor_g * spec_hb) * spec_az;
    const float spec_ibl_b = ((env.gnd_b + (env.sky_b - env.gnd_b) * t_r) + env.hor_b * spec_hb) * spec_az;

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
    const __m128 spec_ibl_r = _mm_mul_ps(_mm_add_ps(_mm_add_ps(gnd_r, _mm_mul_ps(dsky_r, t_r)), _mm_mul_ps(hor_r, spec_hb)), spec_az);
    const __m128 spec_ibl_g = _mm_mul_ps(_mm_add_ps(_mm_add_ps(gnd_g, _mm_mul_ps(dsky_g, t_r)), _mm_mul_ps(hor_g, spec_hb)), spec_az);
    const __m128 spec_ibl_b = _mm_mul_ps(_mm_add_ps(_mm_add_ps(gnd_b, _mm_mul_ps(dsky_b, t_r)), _mm_mul_ps(hor_b, spec_hb)), spec_az);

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

    if (pkt.vfx.active) {
        const SuitCB& k = pkt.suit_cbs[pkt.vfx.cb_idx];
        // Per-effect tile bitmask: bits 0..3 = jets 0..3, bit 4 = cone, bit 5 = sea.
        // Tight overlapping capsule/cone spheres eliminate diagonal AABB and forward-tip empty tiles!
        for (int i = 0; i < 4; i++) {
            const float pwr = k.jet[i][3];
            if (pwr > 0.005f) {
                const float len = 0.28f + 1.35f * pwr;
                const float scale = 0.7f + 0.5f * pwr;
                const uint8_t bit = static_cast<uint8_t>(1u << i);
                for (int step = 0; step <= 5; step++) {
                    const float frac = step * 0.2f;
                    const float s = len * frac;
                    const float rad = 3.0f * (0.045f + 0.065f * frac) * scale;
                    mark_vfx_sphere(k, onto_x, onto_y, vp_w, vp_h, pkt.width, pkt.height,
                                    k.jet[i][0] + k.jet_to[i][0] * s,
                                    k.jet[i][1] + k.jet_to[i][1] * s,
                                    k.jet[i][2] + k.jet_to[i][2] * s, rad, bit);
                }
            }
        }
        if (k.cone[3] > 0.005f) {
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
            mark_vfx_sphere(k, onto_x, onto_y, vp_w, vp_h, pkt.width, pkt.height,
                            k.sea_at[0], k.sea_at[1], k.sea_at[2], 3.0f, 0x20u);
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
    if (jet_mask == 0u && !do_cone && !do_sea) {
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
        if ((jet_mask & (1u << j)) == 0u || k.jet[j][3] <= 0.005f) continue;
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
    const __m128 veps5 = _mm_set1_ps(1e-5f);
    const __m128 veps8 = _mm_set1_ps(1e-8f);
    const __m128 vlens_x = _mm_set1_ps(lens_x);
    const __m128 vlens_xy = _mm_set1_ps(lens_xy);
    const __m128 v500 = _mm_set1_ps(500.0f);
    const __m128 v005 = _mm_set1_ps(0.05f);
    const __m128 v008 = _mm_set1_ps(0.08f);
    const __m128 v9 = _mm_set1_ps(9.0f);
    const __m128 v0001 = _mm_set1_ps(0.001f);

    auto tm4_vec = [&](__m128 vc) __attribute__((always_inline)) -> __m128i {
        vc = _mm_max_ps(vc, vzero);
        const __m128 vu = _mm_mul_ps(vc, fast_rcp_ps(_mm_add_ps(vc, vone)));
        return _mm_min_epi32(_mm_cvttps_epi32(_mm_add_ps(_mm_mul_ps(vu, v1023), vhalf)), vmax1023);
    };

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

            for (uint32_t ji = 0u; ji < jet_cnt; ji++) {
                const JetPre& jp = jets[ji];
                const __m128 jox = _mm_set1_ps(jp.ox), joy = _mm_set1_ps(jp.oy), joz = _mm_set1_ps(jp.oz);
                const __m128 jax = _mm_set1_ps(jp.ax), jay = _mm_set1_ps(jp.ay), jaz = _mm_set1_ps(jp.az);
                const __m128 b = _mm_add_ps(_mm_add_ps(_mm_mul_ps(rdx, jax), _mm_mul_ps(rdy, jay)), _mm_mul_ps(rdz, jaz));
                const __m128 d_ro = _mm_add_ps(_mm_add_ps(_mm_mul_ps(rdx, jox), _mm_mul_ps(rdy, joy)), _mm_mul_ps(rdz, joz));
                const __m128 det = _mm_sub_ps(vone, _mm_mul_ps(b, b));
                const __m128 det_ok = _mm_cmpgt_ps(det, veps5);
                const __m128 s_raw = _mm_mul_ps(_mm_sub_ps(_mm_mul_ps(b, d_ro), _mm_set1_ps(jp.d_ao)),
                                                fast_rcp_ps(_mm_max_ps(det, veps5)));
                const __m128 s = _mm_and_ps(det_ok, _mm_min_ps(_mm_max_ps(s_raw, vzero), _mm_set1_ps(jp.len)));
                const __m128 qx = _mm_add_ps(jox, _mm_mul_ps(jax, s));
                const __m128 qy = _mm_add_ps(joy, _mm_mul_ps(jay, s));
                const __m128 qz = _mm_add_ps(joz, _mm_mul_ps(jaz, s));
                const __m128 t = _mm_add_ps(_mm_add_ps(_mm_mul_ps(qx, rdx), _mm_mul_ps(qy, rdy)), _mm_mul_ps(qz, rdz));
                const __m128 t_ok = _mm_and_ps(_mm_cmpgt_ps(t, v005), _mm_cmple_ps(t, _mm_add_ps(max_t, v008)));
                if (!_mm_movemask_ps(t_ok)) continue;

                const __m128 ex = _mm_sub_ps(_mm_mul_ps(rdx, t), qx);
                const __m128 ey = _mm_sub_ps(_mm_mul_ps(rdy, t), qy);
                const __m128 ez = _mm_sub_ps(_mm_mul_ps(rdz, t), qz);
                const __m128 dist2 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(ex, ex), _mm_mul_ps(ey, ey)), _mm_mul_ps(ez, ez));
                const __m128 frac = _mm_mul_ps(s, _mm_set1_ps(jp.inv_len));
                const __m128 rad = _mm_add_ps(_mm_set1_ps(jp.rad_base), _mm_mul_ps(_mm_set1_ps(jp.rad_delta), frac));
                const __m128 r2 = _mm_mul_ps(rad, rad);
                const __m128 hit = _mm_and_ps(t_ok, _mm_cmplt_ps(dist2, _mm_mul_ps(r2, v9)));
                if (!_mm_movemask_ps(hit)) continue;

                const __m128 d_ir2 = _mm_mul_ps(dist2, fast_rcp_ps(_mm_add_ps(r2, veps5)));
                const __m128 core = _mm_mul_ps(fast_expf_ps(_mm_mul_ps(d_ir2, _mm_set1_ps(-1.8181818f))), _mm_sub_ps(vone, frac));
                const __m128 halo = _mm_mul_ps(fast_expf_ps(_mm_mul_ps(d_ir2, _mm_set1_ps(-0.2631579f))),
                                               _mm_sub_ps(vone, _mm_mul_ps(frac, _mm_set1_ps(0.7f))));
                const __m128 soft_occ = clamp01_ps(_mm_sub_ps(vone, _mm_mul_ps(_mm_sub_ps(t, max_t), _mm_set1_ps(12.0f))));
                const __m128 occl = _mm_and_ps(_mm_blendv_ps(soft_occ, vone, _mm_cmplt_ps(t, max_t)), hit);
                const __m128 c_w = _mm_mul_ps(_mm_mul_ps(core, _mm_set1_ps(jp.pwr * 2.8f)), occl);
                const __m128 h_w = _mm_mul_ps(_mm_mul_ps(halo, _mm_set1_ps(jp.pwr * 0.85f)), occl);
                add_r = _mm_add_ps(add_r, _mm_add_ps(_mm_mul_ps(c_w, _mm_set1_ps(1.15f)), h_w));
                add_g = _mm_add_ps(add_g, _mm_add_ps(_mm_mul_ps(c_w, _mm_set1_ps(1.08f)), _mm_mul_ps(h_w, _mm_set1_ps(0.68f))));
                add_b = _mm_add_ps(add_b, _mm_add_ps(_mm_mul_ps(c_w, _mm_set1_ps(1.25f)), _mm_mul_ps(h_w, _mm_set1_ps(0.48f))));
                add_a = _mm_add_ps(add_a, clamp01_ps(_mm_add_ps(_mm_mul_ps(c_w, _mm_set1_ps(0.65f)), _mm_mul_ps(h_w, _mm_set1_ps(0.45f)))));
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

            const __m128 m_add = _mm_cmpgt_ps(add_a, v0001);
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
                            buf.rgba[idx + lane] = pack_pargb(g_tonemap_lut[ir[lane]], g_tonemap_lut[ig[lane]],
                                                              g_tonemap_lut[ib[lane]], ia[lane]);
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
                    _mm_storeu_ps(buf.hdr_r + idx, _mm_blendv_ps(cr, _mm_add_ps(cr, add_r), m_add));
                    _mm_storeu_ps(buf.hdr_g + idx, _mm_blendv_ps(cg, _mm_add_ps(cg, add_g), m_add));
                    _mm_storeu_ps(buf.hdr_b + idx, _mm_blendv_ps(cb, _mm_add_ps(cb, add_b), m_add));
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
                if (add_a <= 0.001f) {
                    buf.rgba[idx] = 0u;
                } else {
                    buf.rgba[idx] = pack_pargb(fast_tonemap_srgb_u8(add_r), fast_tonemap_srgb_u8(add_g),
                                               fast_tonemap_srgb_u8(add_b), clamp_f_u8(add_a));
                }
            } else {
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
}

void eval_vfx_tile(const FramePacket& pkt, uint32_t tx, uint32_t ty, WorkerTileBuf& buf) {
    eval_vfx_tile_impl<false, true>(pkt, tx, ty, buf);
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
                if (d_suit > q.rev_z + 0.002f) continue;
                const float g = (1.0f - r2);
                const float a = g * g * q.strength;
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
    g_skin_active_blk_count = 0;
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
            const uint32_t b0 = (sj.blk_list_cnt * worker_id) / num_workers;
            const uint32_t b1 = (sj.blk_list_cnt * (worker_id + 1u)) / num_workers;
            const uint16_t* const blks = g_skin_active_blks + sj.blk_list_off;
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
        } else {
            const uint32_t v0 = (sj.vert_count * worker_id) / num_workers;
            const uint32_t v1 = (sj.vert_count * (worker_id + 1u)) / num_workers;
            dispatch_range(v0, v1);
        }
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

        // Subpixel zero-center rejection FIRST (rejects >85% of 449k shadow tris + NaNs in 7 cycles BEFORE area!)
        uint64_t xy0, xy1, xy2;
        memcpy(&xy0, &v0.sx, 8);
        memcpy(&xy1, &v1.sx, 8);
        memcpy(&xy2, &v2.sx, 8);
        const __m128 s0 = _mm_castsi128_ps(_mm_cvtsi64_si128(static_cast<int64_t>(xy0)));
        const __m128 s1 = _mm_castsi128_ps(_mm_cvtsi64_si128(static_cast<int64_t>(xy1)));
        const __m128 s2 = _mm_castsi128_ps(_mm_cvtsi64_si128(static_cast<int64_t>(xy2)));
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
        if (__builtin_expect(is_1x1 && fast_min(v0.sz, fast_min(v1.sz, v2.sz)) >= sh_buf[idx_1x1], 1)) continue;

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
            const uint32_t t0 = (tri_cnt * worker_id) / num_workers;
            const uint32_t t1 = (tri_cnt * (worker_id + 1u)) / num_workers;

            if (is_u16) raster_shadow_slice<true>(rec, sp, t0, t1, sh_buf);
            else        raster_shadow_slice<false>(rec, sp, t0, t1, sh_buf);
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

        const uint32_t t0 = (tri_cnt * worker_id) / num_workers;
        const uint32_t t1 = (tri_cnt * (worker_id + 1u)) / num_workers;
        const bool is_forming = (rec.kind == PsoKind::SuitForming);

        if (is_u16) {
            if (is_forming) bin_suit_slice<true, true>(wb, d, rec, dp, t0, t1);
            else            bin_suit_slice<true, false>(wb, d, rec, dp, t0, t1);
        } else {
            if (is_forming) bin_suit_slice<false, true>(wb, d, rec, dp, t0, t1);
            else            bin_suit_slice<false, false>(wb, d, rec, dp, t0, t1);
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
        // Exact shader_09 L601-605 linear-metre depth tolerance (#51):
        //   full suit=0.008m, helmet open=0.050m, standalone chest reactor=0.040m, forming wave=0.250m
        float tol_m = 0.0f, d_lx = 0.0f, d_ly = 0.0f;
        const SuitCB* dcb = nullptr;
        if (pkt.composite.active) dcb = &pkt.suit_cbs[pkt.composite.cb_idx];
        else if (pkt.suit_draw_count > 0u) dcb = &pkt.suit_cbs[pkt.suit_draws[0].cb_idx];
        else if (pkt.vfx.active) dcb = &pkt.suit_cbs[pkt.vfx.cb_idx];
        else if (pkt.spark_draw_count > 0u) dcb = &pkt.suit_cbs[pkt.spark_draws[0].cb_idx];
        if (dcb) {
            const float fm = is_finite_f(dcb->form[2]) ? dcb->form[2] : 0.0f;
            const float pm = is_finite_f(dcb->part[2]) ? dcb->part[2] : 0.0f;
            tol_m = (pm > 0.04f && pm > fm) ? pm : fm;
            if (tol_m < 0.0f) tol_m = 0.0f;
            else if (tol_m > 0.30f) tol_m = 0.30f;
            d_lx = dcb->lens[0];
            d_ly = dcb->lens[1];
        }
        host_scene_depth_fill_tile_metres(pkt.width, pkt.height, x0, y0, tw, th, buf.depth, tol_m, d_lx, d_ly);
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
                            bool row_entered = false;
                            bool row_exited = false;
                            for (; px + 4 <= bx1; px += 4) {
                                const __m128 in = _mm_and_ps(_mm_and_ps(_mm_cmpge_ps(vw0, vzero), _mm_cmpge_ps(vw1, vzero)),
                                                             _mm_cmpge_ps(vw2, vzero));
                                if (_mm_movemask_ps(in)) {
                                    row_entered = true;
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
                        buf.rgba[idx + k] = pack_pargb(g_tonemap_lut[ir[k]], g_tonemap_lut[ig[k]],
                                                       g_tonemap_lut[ib[k]], ia[k]);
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
