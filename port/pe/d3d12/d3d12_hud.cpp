// VIModLoader. Copyright (C) 2026 flashierpeak. GPL-3.0: see LICENSE.
// https://github.com/flashierpeak/VIModLoader
#include "d3d12_internal.h"
#include "host_api.h"

namespace vp {
namespace pe {
namespace d3d12 {

namespace {

constexpr uint32_t kHudChunkLen = 16;

// -----------------------------------------------------------------------------
// Compact tile-binned HUD primitive (axis-aligned quad fast path + general tri)
// -----------------------------------------------------------------------------

struct HudPrim {
    uint16_t draw_idx;
    uint16_t is_quad;      // 1 = axis-aligned uniform quad (fast path), 0 = general triangle
    union {
        struct {
            float x0, y0, x1, y1;
            float u0, v0, du_dx, dv_dy;
            float p[4];
            float q[2];
            uint32_t col;
        } quad;
        struct {
            float sx[3], sy[3];
            uint32_t vidx[3]; // indices into pkt.hud_verts
        } tri;
    };
};

struct HudChunk {
    uint32_t next;
    uint32_t count;
    uint32_t prims[kHudChunkLen];
};

struct alignas(64) WorkerHudBins {
    HudPrim* prims;
    uint32_t prim_cap;
    uint32_t prim_count;

    HudChunk* chunks;
    uint32_t chunk_cap;
    uint32_t chunk_count;

    uint32_t tile_head[kMaxTiles];
    uint32_t tile_tail[kMaxTiles];
};

struct HudDrawXform {
    float scale_x, scale_y;
    float off_x, off_y;
    int32_t clip_x0, clip_y0, clip_x1, clip_y1;
};

WorkerHudBins g_hbins[kMaxWorkers]{};
HudDrawXform g_hxform[kMaxHudDraws]{};
uint32_t g_htiles_x = 0;
uint32_t g_htiles_y = 0;
uint32_t g_htotal_tiles = 0;

// Per-tile static HUD cache (main overlay, HUD-only tiles)
uint64_t g_hud_prev_hash[kMaxTiles]{};
uint8_t g_hud_prev_valid[kMaxTiles]{};
uint8_t g_hud_prev_nonempty[kMaxTiles]{};
uint64_t g_hud_cur_hash[kMaxTiles]{};
uint8_t g_hud_cur_cacheable[kMaxTiles]{};

// Per-frame HUD perf & audit counters (reset in hud_prepare_frame, read by d3d12_present.cpp)
uint32_t g_hud_stat_quads = 0;
uint32_t g_hud_stat_tris = 0;
uint32_t g_hud_stat_cache_hits = 0;
uint32_t g_hud_stat_cache_misses = 0;
uint32_t g_hud_stat_qgen_px = 0;
uint32_t g_hud_stat_tri_px = 0;
uint32_t g_hud_audit_mode_fb[9]{};
uint32_t g_hud_audit_q_pos_prims = 0;
uint32_t g_hud_audit_q_pos_px = 0;

inline uint32_t classify_hud_mode(float pz, float pw) {
    if (pw > 4.5f) return 1u; // 3D raymarched beam
    const bool is_crisp = (pw < -0.5f);
    const bool is_sdf_g = (pw > 0.5f && pw < 1.5f);
    if (pz > 0.5f && (is_crisp || is_sdf_g)) return 2u; // integrity silhouette
    if (is_crisp) return 3u;  // crisp glyph
    if (pw < 0.5f) return 4u; // SDF rounded rect / line
    if (pw < 1.5f) return 5u; // SDF glyph
    if (pw < 2.5f) return 6u; // flat solid
    if (pw <= 3.5f) return 7u;// radial dot
    return 8u;                // quad glow
}

// -----------------------------------------------------------------------------
// SSE4.1 premultiplied-over blending helpers (exact match to blend_premul_over)
// -----------------------------------------------------------------------------

__attribute__((always_inline)) inline __m128i mul255_epi16(__m128i a, __m128i b) {
    const __m128i t = _mm_add_epi16(_mm_mullo_epi16(a, b), _mm_set1_epi16(128));
    return _mm_srli_epi16(_mm_add_epi16(t, _mm_srli_epi16(t, 8)), 8);
}

// Blend 4 identical premultiplied pixels (sr,sg,sb,sa in 0..255) onto dst_ptr
__attribute__((always_inline)) inline void blend_premul_over_4_const(
    uint32_t* dst_ptr, uint32_t sr, uint32_t sg, uint32_t sb, uint32_t sa) {
    if ((sr | sg | sb | sa) == 0u) return;
    const __m128i src_px = _mm_set1_epi32(static_cast<int>(pack_pargb(sr, sg, sb, sa)));
    if (sa >= 255u) {
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst_ptr), src_px);
        return;
    }
    const __m128i dst = _mm_loadu_si128(reinterpret_cast<const __m128i*>(dst_ptr));
    if (_mm_testz_si128(dst, dst)) {
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst_ptr), src_px);
        return;
    }
    const __m128i z = _mm_setzero_si128();
    const __m128i inv = _mm_set1_epi16(static_cast<int16_t>(255u - sa));
    const __m128i d_lo = _mm_unpacklo_epi8(dst, z);
    const __m128i d_hi = _mm_unpackhi_epi8(dst, z);
    const __m128i s_lo = _mm_unpacklo_epi8(src_px, z);
    const __m128i s_hi = _mm_unpackhi_epi8(src_px, z);
    const __m128i o_lo = _mm_adds_epu16(s_lo, mul255_epi16(d_lo, inv));
    const __m128i o_hi = _mm_adds_epu16(s_hi, mul255_epi16(d_hi, inv));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(dst_ptr), _mm_packus_epi16(o_lo, o_hi));
}

// Blend 4 varying premultiplied pixels (sr,sg,sb,sa each in 0..255 int32 lanes) onto dst_ptr
__attribute__((always_inline)) inline void blend_premul_over_4_var(
    uint32_t* dst_ptr, __m128i sr, __m128i sg, __m128i sb, __m128i sa) {
    const __m128i src_px = _mm_or_si128(
        _mm_or_si128(sb, _mm_slli_epi32(sg, 8)),
        _mm_or_si128(_mm_slli_epi32(sr, 16), _mm_slli_epi32(sa, 24)));
    if (_mm_testz_si128(src_px, src_px)) return;
    const __m128i dst = _mm_loadu_si128(reinterpret_cast<const __m128i*>(dst_ptr));
    if (_mm_testz_si128(dst, dst)) {
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst_ptr), src_px);
        return;
    }
    const __m128i z = _mm_setzero_si128();
    const __m128i inv32 = _mm_sub_epi32(_mm_set1_epi32(255), sa);
    // Broadcast per-pixel inv alpha across its 4 uint16 channel lanes
    const __m128i inv16 = _mm_packs_epi32(inv32, inv32); // 4x int16 in low 64 bits
    const __m128i inv_lo = _mm_shuffle_epi8(inv16,
        _mm_setr_epi8(0,1,0,1,0,1,0,1, 2,3,2,3,2,3,2,3));
    const __m128i inv_hi = _mm_shuffle_epi8(inv16,
        _mm_setr_epi8(4,5,4,5,4,5,4,5, 6,7,6,7,6,7,6,7));
    const __m128i d_lo = _mm_unpacklo_epi8(dst, z);
    const __m128i d_hi = _mm_unpackhi_epi8(dst, z);
    const __m128i s_lo = _mm_unpacklo_epi8(src_px, z);
    const __m128i s_hi = _mm_unpackhi_epi8(src_px, z);
    const __m128i o_lo = _mm_adds_epu16(s_lo, mul255_epi16(d_lo, inv_lo));
    const __m128i o_hi = _mm_adds_epu16(s_hi, mul255_epi16(d_hi, inv_hi));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(dst_ptr), _mm_packus_epi16(o_lo, o_hi));
}

__attribute__((always_inline)) inline __m128i clamp_f_u8_4(__m128 v) {
    const __m128 scaled = _mm_add_ps(_mm_mul_ps(_mm_min_ps(_mm_max_ps(v, _mm_setzero_ps()), _mm_set1_ps(1.0f)),
                                                _mm_set1_ps(255.0f)), _mm_set1_ps(0.5f));
    return _mm_cvttps_epi32(scaled);
}

// Compute tight |u|, |v| cutoff radius for quadratic glow (Mode 8) where alpha < 0.0019f (rounds to 0 in uint8)
inline float quad_glow_max_r(float k_a) {
    if (k_a <= 0.0019f) return 0.0f;
    const float min_gf = fast_sqrt(0.0019f / k_a);
    if (min_gf >= 1.0f) return 0.0f;
    return fast_sqrt(1.0f - min_gf);
}

// Compute tight |u|, |v| cutoff radius for radial dot/glow (Mode 7) where alpha & RGB < 0.0019f
inline float radial_dot_max_r(float k_a, float p0, float p1, float p3) {
    const float core_max = k_a * (p0 > 0.0f ? p0 : 0.0f);
    if (k_a <= 0.0019f && core_max <= 0.0019f) return 0.0f;
    const float py_eff = (p3 > 2.5f && p1 > 0.0f) ? p1 : 0.0f;
    const float g2_coeff = 0.45f * (1.0f + py_eff);
    const float core_r = (core_max > 0.0019f) ? 0.45f : 0.0f;
    if (g2_coeff <= 1e-6f || k_a <= 0.0019f) return core_r;
    const float max_g2 = 0.0019f / (k_a * g2_coeff);
    if (max_g2 >= 1.0f) return core_r;
    const float min_g = fast_sqrt(max_g2);
    const float r = 1.0f - min_g;
    return r > core_r ? r : core_r;
}

// Tighten axis-aligned screen bbox when UV bounds exceed the zero-alpha cutoff radius
inline void tighten_radial_bbox(float& qx0, float& qy0, float& qx1, float& qy1,
                                float u0, float v0, float du_dx, float dv_dy,
                                float max_r) {
    if (max_r <= 0.0f) { qx1 = qx0; qy1 = qy0; return; }
    if (du_dx > 1e-7f) {
        const float tx0 = qx0 + (-max_r - u0) / du_dx;
        const float tx1 = qx0 + ( max_r - u0) / du_dx;
        if (tx0 > qx0) qx0 = tx0;
        if (tx1 < qx1) qx1 = tx1;
    } else if (du_dx < -1e-7f) {
        const float tx0 = qx0 + ( max_r - u0) / du_dx;
        const float tx1 = qx0 + (-max_r - u0) / du_dx;
        if (tx0 > qx0) qx0 = tx0;
        if (tx1 < qx1) qx1 = tx1;
    }
    if (dv_dy > 1e-7f) {
        const float ty0 = qy0 + (-max_r - v0) / dv_dy;
        const float ty1 = qy0 + ( max_r - v0) / dv_dy;
        if (ty0 > qy0) qy0 = ty0;
        if (ty1 < qy1) qy1 = ty1;
    } else if (dv_dy < -1e-7f) {
        const float ty0 = qy0 + ( max_r - v0) / dv_dy;
        const float ty1 = qy0 + (-max_r - v0) / dv_dy;
        if (ty0 > qy0) qy0 = ty0;
        if (ty1 < qy1) qy1 = ty1;
    }
}

inline uint64_t hash_mix(uint64_t h, const void* data, size_t len) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < len; i++) {
        h ^= p[i];
        h *= 0x100000001b3ull;
    }
    return h;
}

// -----------------------------------------------------------------------------
// Exact R8_UNORM atlas sampling & palette unpacking
// -----------------------------------------------------------------------------

__attribute__((always_inline)) inline uint8_t load_atlas_clamp(
    const uint8_t* data, uint32_t pitch, int32_t w, int32_t h, int32_t x, int32_t y) {
    if (x < 0) x = 0;
    else if (x >= w) x = w - 1;
    if (y < 0) y = 0;
    else if (y >= h) y = h - 1;
    return data[static_cast<size_t>(y) * pitch + static_cast<size_t>(x)];
}

__attribute__((always_inline)) inline float sample_atlas_bilinear(const Resource* atlas, float u, float v) {
    if (!atlas || !atlas->data || atlas->width == 0 || atlas->height == 0) return 0.0f;
    const int32_t w = static_cast<int32_t>(atlas->width);
    const int32_t h = static_cast<int32_t>(atlas->height);
    const uint32_t pitch = atlas->row_pitch;
    const uint8_t* const data = atlas->data;

    const float fx = fast_min(fast_max(u * static_cast<float>(w) - 0.5f, 0.0f), static_cast<float>(w - 1));
    const float fy = fast_min(fast_max(v * static_cast<float>(h) - 0.5f, 0.0f), static_cast<float>(h - 1));
    if (!is_finite_f(fx) || !is_finite_f(fy)) return 0.0f;
    const int32_t x0 = fast_floor_i(fx);
    const int32_t y0 = fast_floor_i(fy);
    const float tx = fx - static_cast<float>(x0);
    const float ty = fy - static_cast<float>(y0);

    const float s00 = static_cast<float>(load_atlas_clamp(data, pitch, w, h, x0,     y0));
    const float s10 = static_cast<float>(load_atlas_clamp(data, pitch, w, h, x0 + 1, y0));
    const float s01 = static_cast<float>(load_atlas_clamp(data, pitch, w, h, x0,     y0 + 1));
    const float s11 = static_cast<float>(load_atlas_clamp(data, pitch, w, h, x0 + 1, y0 + 1));

    const float top = s00 + (s10 - s00) * tx;
    const float bot = s01 + (s11 - s01) * tx;
    return (top + (bot - top) * ty) * (1.0f / 255.0f);
}

__attribute__((always_inline)) inline void unpack_rgba8(uint32_t c, float& r, float& g, float& b, float& a) {
    r = static_cast<float>(c & 0xffu) * (1.0f / 255.0f);
    g = static_cast<float>((c >> 8) & 0xffu) * (1.0f / 255.0f);
    b = static_cast<float>((c >> 16) & 0xffu) * (1.0f / 255.0f);
    a = static_cast<float>((c >> 24) & 0xffu) * (1.0f / 255.0f);
}

__attribute__((always_inline)) inline void fetch_silhouette_tap(
    const uint8_t* data, uint32_t pitch, int32_t w, int32_t h,
    int32_t x, int32_t y, uint32_t shift_hi, const HudCB& cb,
    float& r, float& g, float& b, float& a) {
    if (x < 0 || y < 0 || x >= w || y >= h) {
        r = g = b = a = 0.0f;
        return;
    }
    const float raw = static_cast<float>(data[static_cast<size_t>(y) * pitch + static_cast<size_t>(x)]) * (1.0f / 255.0f);
    uint32_t idx = static_cast<uint32_t>(raw * 7.96875f + 0.5f);
    if (idx > 1u) idx += shift_hi;
    if (idx > 15u) idx = 15u;
    unpack_rgba8(cb.part[idx >> 2][idx & 3u], r, g, b, a);
}

// Fast cosine approximation for scanlines & beam ripples
inline float fast_cosf(float x) {
    if (!is_finite_f(x) || fast_abs(x) > 1e7f) return 1.0f;
    // Wrap to [-pi, pi]
    constexpr float kInvTwoPi = 0.15915494309189534f;
    constexpr float kTwoPi = 6.283185307179586f;
    x -= static_cast<float>(fast_floor_i(x * kInvTwoPi + 0.5f)) * kTwoPi;
    const float ax = fast_abs(x);
    if (ax > 1.5707963f) {
        const float y = 3.14159265f - ax;
        const float y2 = y * y;
        return -(1.0f - y2 * (0.5f - y2 * (0.04166667f - y2 * 0.00138889f)));
    }
    const float x2 = ax * ax;
    return 1.0f - x2 * (0.5f - x2 * (0.04166667f - x2 * 0.00138889f));
}

inline float fast_sinf(float x) {
    return fast_cosf(x - 1.5707963f);
}

// -----------------------------------------------------------------------------
// Exact shader_24 Pixel Shader (ALL 8 modes verbatim from DXBC)
// -----------------------------------------------------------------------------

__attribute__((always_inline)) inline void eval_hud_pixel(
    float screen_x, float screen_y,
    float u, float v,
    float px, float py, float pz, float pw,
    float cr, float cg, float cb_c, float ca,
    float qx, float qy,
    const HudCB& cb, const Resource* atlas, bool use_scene_depth,
    float& out_r, float& out_g, float& out_b, float& out_a) {

    // 1. Integrity Silhouette palette lookup (P.z > 0.5 && (P.w < -0.5 || 0.5 < P.w < 1.5))
    const bool is_crisp = (pw < -0.5f);
    const bool is_sdf_glyph = (pw > 0.5f && pw < 1.5f);
    if (pz > 0.5f && (is_crisp || is_sdf_glyph) && atlas && atlas->data && atlas->width && atlas->height) {
        const uint32_t shift_hi = (pz > 1.5f) ? 6u : 0u;
        const float aw = static_cast<float>(atlas->width);
        const float ah = static_cast<float>(atlas->height);
        float tx, ty;
        if (pw > 0.0f) {
            tx = u * aw * cb.to_part[0] + cb.to_part[1];
            ty = v * ah * cb.to_part[0] + cb.to_part[2];
        } else {
            tx = u * aw + cb.to_part[3];
            ty = v * ah;
        }
        tx -= 0.5f;
        ty -= 0.5f;
        if (!is_finite_f(tx) || !is_finite_f(ty)) {
            out_r = out_g = out_b = out_a = 0.0f;
            return;
        }
        tx = fast_min(fast_max(tx, -2.0f), aw + 1.0f);
        ty = fast_min(fast_max(ty, -2.0f), ah + 1.0f);
        const int32_t x0 = fast_floor_i(tx);
        const int32_t y0 = fast_floor_i(ty);
        const float fx = tx - static_cast<float>(x0);
        const float fy = ty - static_cast<float>(y0);
        const float omx = 1.0f - fx;
        const float omy = 1.0f - fy;

        const int32_t w = static_cast<int32_t>(atlas->width);
        const int32_t h = static_cast<int32_t>(atlas->height);
        const uint32_t pitch = atlas->row_pitch;
        const uint8_t* const data = atlas->data;

        float r00, g00, b00, a00, r10, g10, b10, a10;
        float r01, g01, b01, a01, r11, g11, b11, a11;
        fetch_silhouette_tap(data, pitch, w, h, x0,     y0,     shift_hi, cb, r00, g00, b00, a00);
        fetch_silhouette_tap(data, pitch, w, h, x0 + 1, y0,     shift_hi, cb, r10, g10, b10, a10);
        fetch_silhouette_tap(data, pitch, w, h, x0,     y0 + 1, shift_hi, cb, r01, g01, b01, a01);
        fetch_silhouette_tap(data, pitch, w, h, x0 + 1, y0 + 1, shift_hi, cb, r11, g11, b11, a11);

        const float w00 = omx * omy, w10 = fx * omy, w01 = omx * fy, w11 = fx * fy;
        const float pr = r00 * w00 + r10 * w10 + r01 * w01 + r11 * w11;
        const float pg = g00 * w00 + g10 * w10 + g01 * w01 + g11 * w11;
        const float pb = b00 * w00 + b10 * w10 + b01 * w01 + b11 * w11;
        const float pa = a00 * w00 + a10 * w10 + a01 * w01 + a11 * w11;

        float hr, hg, hb, ha;
        unpack_rgba8(cb.part[3][2], hr, hg, hb, ha);
        (void)ha;
        const float mix_t = cr;
        cr   = pr + (hr - pr) * mix_t;
        cg   = pg + (hg - pg) * mix_t;
        cb_c = pb + (hb - pb) * mix_t;
        ca   = (pa + (1.0f - pa) * mix_t) * ca;
    }

    float r = 0.0f, g = 0.0f, b = 0.0f, a = 0.0f;

    // 2. 3D Raymarched Plasma / Laser Beam (P.w > 4.5)
    if (pw > 4.5f) {
        const float half_y = cb.size[1] * 0.5f;
        const float scale = (half_y > 1e-4f) ? (cb.half0 / half_y) : 0.001f;
        const float dx_s = (screen_x - cb.size[0] * 0.5f) * scale;
        const float dy_s = -(screen_y - half_y) * scale;

        float rdx = cb.right[0] * dx_s + cb.up[0] * dy_s - cb.back[0];
        float rdy = cb.right[1] * dx_s + cb.up[1] * dy_s - cb.back[1];
        float rdz = cb.right[2] * dx_s + cb.up[2] * dy_s - cb.back[2];
        const float rinv = fast_rsqrt(rdx * rdx + rdy * rdy + rdz * rdz + 1e-8f);
        rdx *= rinv; rdy *= rinv; rdz *= rinv;

        // Camera-relative endpoints A=(u, v, px), B=(py, pz, qy)
        const float ax = u, ay = v, az = px;
        float sx = py - ax, sy = pz - ay, sz = qy - az;
        float seg_len = fast_sqrt(sx * sx + sy * sy + sz * sz);
        if (seg_len < 0.001f) seg_len = 0.001f;
        const float inv_sl = fast_rcp(seg_len);
        sx *= inv_sl; sy *= inv_sl; sz *= inv_sl;

        // Ray-segment closest point: cross(R, S) and cross(A, R) (exact shader_24 lines 269-275)
        const float cx = rdy * sz - rdz * sy;
        const float cy = rdz * sx - rdx * sz;
        const float cz = rdx * sy - rdy * sx;
        const float c2 = cx * cx + cy * cy + cz * cz;
        const float tx = ay * rdz - az * rdy;
        const float ty = az * rdx - ax * rdz;
        const float tz = ax * rdy - ay * rdx;
        float s_param = (c2 > 1e-8f) ? ((tx * cx + ty * cy + tz * cz) / c2) : 0.0f;
        if (s_param < 0.0f) s_param = 0.0f;
        else if (s_param > seg_len) s_param = seg_len;

        const float px_b = ax + sx * s_param;
        const float py_b = ay + sy * s_param;
        const float pz_b = az + sz * s_param;
        float t_ray = px_b * rdx + py_b * rdy + pz_b * rdz;
        if (t_ray < 0.02f) t_ray = 0.02f;

        const float ex = px_b - rdx * t_ray;
        const float ey = py_b - rdy * t_ray;
        const float ez = pz_b - rdz * t_ray;
        const float dist2 = ex * ex + ey * ey + ez * ez;

        const float depth_cam = fast_max(-(cb.back[0] * rdx + cb.back[1] * rdy + cb.back[2] * rdz) * t_ray, 0.02f);
        const float px_world = scale * depth_cam;
        const float r_core = fast_max(pw - 5.0f, px_world * 0.80f);
        const float r_halo = fast_max(px_world * 4.0f, fast_min(r_core + 0.16f, r_core * 9.0f));
        if (dist2 >= r_halo * r_halo) {
            out_r = out_g = out_b = out_a = 0.0f;
            return;
        }
        const float dist = fast_sqrt(dist2);

        const float inside = fast_sqrt(fast_max(1.0f - dist2 / (r_core * r_core + 1e-8f), 0.0f));
        const float sin_ang = fast_max(fast_sqrt(c2), 0.25f);
        const float thick = inside / sin_ang;
        const float pulse = 1.0f + 0.10f * fast_cosf(s_param * 2.2f - cb.time * 47.0f);
        const float core_a = fast_min((1.0f - fast_expf(-3.751f * thick)) * pulse, 1.0f);

        const float halo_num = fast_max(dist - r_core * 0.80f, 0.0f);
        const float halo_den = fast_max(r_halo - r_core * 0.80f, 0.0001f);
        const float halo_lin = fast_max(1.0f - halo_num / halo_den, 0.0f);
        const float halo_w = halo_lin * halo_lin * 0.62f * (1.0f + 0.12f * fast_sinf(s_param * 5.0f - cb.time * 38.0f));

        const float hot = clamp01(inside * 2.6f - 0.25f) * 0.92f;
        const float core_r = cr + (1.0f - cr) * hot;
        const float core_g = cg + (1.0f - cg) * hot;
        const float core_b = cb_c + (1.0f - cb_c) * hot;

        r = ca * (core_a * (core_r - cr * halo_w) + cr * halo_w);
        g = ca * (core_a * (core_g - cg * halo_w) + cg * halo_w);
        b = ca * (core_a * (core_b - cb_c * halo_w) + cb_c * halo_w);
        a = ca * fast_max(core_a, halo_w * 0.55f);
        if (use_scene_depth && cb.size[0] > 1.0f && cb.size[1] > 1.0f) {
            // Exact shader_24 L509-575: 3D beam occluded by real PS5 scene depth (behind_keep = 0.0f!)
            const float vis = host_scene_depth_hud_vis(screen_x / cb.size[0], screen_y / cb.size[1],
                                                       depth_cam, cb.self, 0.0f);
            r *= vis; g *= vis; b *= vis; a *= vis;
        }
    } else if (is_crisp) {
        // 3. Crisp Bitmap Glyph (P.w < -0.5)
        const float s = sample_atlas_bilinear(atlas, u, v);
        r = cr * s * ca;
        g = cg * s * ca;
        b = cb_c * s * ca;
        a = ca * clamp01(s * 8.0f) * px;
    } else if (pw > 3.5f) {
        // 8. Quadratic Falloff Glow (3.5 < P.w <= 4.5)
        const float g_f = fast_max(1.0f - (u * u + v * v), 0.0f);
        a = ca * g_f * g_f;
        r = cr * a;
        g = cg * a;
        b = cb_c * a;
    } else if (pw > 1.5f && pw < 2.5f) {
        // 6. Flat Solid Quad (1.5 < P.w < 2.5)
        r = cr * ca;
        g = cg * ca;
        b = cb_c * ca;
        a = ca * px;
    } else {
        // Modes 4 (SDF Box), 5 (SDF Glyph), 7 (Radial Dot / Glow)
        float core = 0.0f;
        float glow = 0.0f;
        if (pw < 0.5f) {
            // 4. SDF Rounded Rect / Line (-0.5 <= P.w < 0.5)
            const float dx = fast_abs(u) - px;
            const float dy = fast_max(v - pz, -v);
            const float m = fast_max(dx, dy);
            float d = m;
            if (m > 0.0f) {
                const float ex = dx > 0.0f ? dx : 0.0f;
                const float ey = dy > 0.0f ? dy : 0.0f;
                d = fast_sqrt(ex * ex + ey * ey);
            }
            core = clamp01(0.5f - d);
            if (py > 0.0f) glow = clamp01(1.0f - (d > 0.0f ? d : 0.0f) / py);
        } else if (pw < 1.5f) {
            // 5. SDF Glyph (0.5 <= P.w < 1.5)
            const float s = sample_atlas_bilinear(atlas, u, v);
            const float d = (0.5f - s) * px;
            const float d16 = d * 16.0f;
            core = clamp01(0.55f - d16);
            if (py > 0.0f) glow = clamp01(1.0f - (d16 > 0.0f ? d16 : 0.0f) / py);
        } else {
            // 7. Radial Dot / Glow (2.5 <= P.w <= 3.5)
            glow = fast_max(1.0f - fast_sqrt(u * u + v * v), 0.0f);
            const float t = clamp01((glow - 0.55f) * 2.857143f);
            core = (t * t * (3.0f - 2.0f * t)) * px;
        }

        const float g2 = glow * glow;
        const float core_hi = core * 0.22f;
        const float cr_hi = cr + (1.0f - cr) * core_hi;
        const float cg_hi = cg + (1.0f - cg) * core_hi;
        const float cb_hi = cb_c + (1.0f - cb_c) * core_hi;

        r = ca * (cr_hi * core + cr * g2 * 0.42f);
        g = ca * (cg_hi * core + cg * g2 * 0.42f);
        b = ca * (cb_hi * core + cb_c * g2 * 0.42f);
        a = ca * (core * 0.92f + g2 * 0.45f);

        if (pw > 2.5f) {
            const float extra_g = g2 * py;
            r += ca * cr * extra_g * 0.40f;
            g += ca * cg * extra_g * 0.40f;
            b += ca * cb_c * extra_g * 0.40f;
            a += ca * (g2 * 0.45f) * py;
        }

        // Exact shader_24 cosine scanline modulation (when Q.x <= 0 || P.w < 2.5)
        if (qx <= 0.0f || pw < 2.5f) {
            const float scan = fast_cosf(screen_y * 2.0944f) * 0.05f + 0.95f;
            r *= scan;
            g *= scan;
            b *= scan;
        }
    }

    // Exact shader_24 L509-575: 3D world HUD scanner markers / target brackets (Q.x = 1/depth_m, Q.y = behind_keep)
    if (use_scene_depth && pw <= 4.5f && qx > 0.0f && cb.size[0] > 1.0f && cb.size[1] > 1.0f) {
        const float vis = host_scene_depth_hud_vis(screen_x / cb.size[0], screen_y / cb.size[1],
                                                   fast_rcp(qx), cb.self, qy);
        r *= vis; g *= vis; b *= vis; a *= vis;
    }

    out_r = r * cb.opacity;
    out_g = g * cb.opacity;
    out_b = b * cb.opacity;
    out_a = clamp01(a * cb.opacity);
}

inline void bin_hud_prim(WorkerHudBins& wb, uint32_t prim_id,
                         int32_t bx0, int32_t by0, int32_t bx1, int32_t by1) {
    const uint32_t tx0 = static_cast<uint32_t>(bx0) >> kTileShift;
    const uint32_t ty0 = static_cast<uint32_t>(by0) >> kTileShift;
    const uint32_t tx1 = static_cast<uint32_t>(bx1 - 1) >> kTileShift;
    const uint32_t ty1 = static_cast<uint32_t>(by1 - 1) >> kTileShift;

    for (uint32_t ty = ty0; ty <= ty1; ty++) {
        const uint32_t row_off = ty * g_htiles_x;
        for (uint32_t tx = tx0; tx <= tx1; tx++) {
            const uint32_t tile_idx = row_off + tx;
            uint32_t tail = wb.tile_tail[tile_idx];
            if (tail == 0xffffffffu || wb.chunks[tail].count >= kHudChunkLen) {
                if (wb.chunk_count >= wb.chunk_cap) return;
                const uint32_t nc = wb.chunk_count++;
                wb.chunks[nc].next = 0xffffffffu;
                wb.chunks[nc].count = 0u;
                if (tail == 0xffffffffu) {
                    wb.tile_head[tile_idx] = nc;
                } else {
                    wb.chunks[tail].next = nc;
                }
                wb.tile_tail[tile_idx] = nc;
                tail = nc;
            }
            HudChunk& ch = wb.chunks[tail];
            ch.prims[ch.count++] = prim_id;
        }
    }
}

inline bool same_hud_attrs(const HudVertex& a, const HudVertex& b) {
    return a.col == b.col &&
           a.p[0] == b.p[0] && a.p[1] == b.p[1] && a.p[2] == b.p[2] && a.p[3] == b.p[3] &&
           a.q[0] == b.q[0] && a.q[1] == b.q[1];
}

// Detect axis-aligned rectangle formed by 6 indices (2 triangles) with uniform attributes
bool try_build_axis_aligned_quad(const HudVertex* verts, const uint32_t* idx6,
                                 uint32_t max_v, const HudDrawXform& xf,
                                 uint16_t draw_idx, HudPrim& out) {
    // Collect up to 4 unique vertex indices
    uint32_t uniq[4];
    uint32_t nu = 0;
    for (int i = 0; i < 6; i++) {
        const uint32_t vi = idx6[i];
        if (vi >= max_v) return false;
        bool seen = false;
        for (uint32_t j = 0; j < nu; j++) {
            if (uniq[j] == vi) { seen = true; break; }
        }
        if (!seen) {
            if (nu >= 4u) return false;
            uniq[nu++] = vi;
        }
    }
    if (nu != 4u) return false;

    const HudVertex& v0 = verts[uniq[0]];
    const HudVertex& v1 = verts[uniq[1]];
    const HudVertex& v2 = verts[uniq[2]];
    const HudVertex& v3 = verts[uniq[3]];
    if (!same_hud_attrs(v0, v1) || !same_hud_attrs(v0, v2) || !same_hud_attrs(v0, v3)) return false;

    const float xs[4] = {
        v0.pos[0] * xf.scale_x + xf.off_x,
        v1.pos[0] * xf.scale_x + xf.off_x,
        v2.pos[0] * xf.scale_x + xf.off_x,
        v3.pos[0] * xf.scale_x + xf.off_x
    };
    const float ys[4] = {
        v0.pos[1] * xf.scale_y + xf.off_y,
        v1.pos[1] * xf.scale_y + xf.off_y,
        v2.pos[1] * xf.scale_y + xf.off_y,
        v3.pos[1] * xf.scale_y + xf.off_y
    };

    const float min_x = fast_min(fast_min(xs[0], xs[1]), fast_min(xs[2], xs[3]));
    const float max_x = fast_max(fast_max(xs[0], xs[1]), fast_max(xs[2], xs[3]));
    const float min_y = fast_min(fast_min(ys[0], ys[1]), fast_min(ys[2], ys[3]));
    const float max_y = fast_max(fast_max(ys[0], ys[1]), fast_max(ys[2], ys[3]));
    if (max_x - min_x < 1e-3f || max_y - min_y < 1e-3f) return false;

    // Locate the 4 corners (TL, TR, BL, BR) and verify exact axis alignment
    int tl = -1, tr = -1, bl = -1, br = -1;
    const float eps = 1e-3f;
    for (int i = 0; i < 4; i++) {
        const bool is_l = fast_abs(xs[i] - min_x) <= eps;
        const bool is_r = fast_abs(xs[i] - max_x) <= eps;
        const bool is_t = fast_abs(ys[i] - min_y) <= eps;
        const bool is_b = fast_abs(ys[i] - max_y) <= eps;
        if (is_l && is_t) tl = i;
        else if (is_r && is_t) tr = i;
        else if (is_l && is_b) bl = i;
        else if (is_r && is_b) br = i;
        else return false;
    }
    if (tl < 0 || tr < 0 || bl < 0 || br < 0) return false;

    const HudVertex* const cv[4] = {&v0, &v1, &v2, &v3};
    // Verify U varies only with X and V varies only with Y (no 90-degree rotated UV quad)
    const float u_tl = cv[tl]->uv[0], v_tl = cv[tl]->uv[1];
    const float u_tr = cv[tr]->uv[0], v_tr = cv[tr]->uv[1];
    const float u_bl = cv[bl]->uv[0], v_bl = cv[bl]->uv[1];
    const float u_br = cv[br]->uv[0], v_br = cv[br]->uv[1];
    if (fast_abs(u_tl - u_bl) > 1e-5f || fast_abs(u_tr - u_br) > 1e-5f ||
        fast_abs(v_tl - v_tr) > 1e-5f || fast_abs(v_bl - v_br) > 1e-5f) {
        return false;
    }

    out.draw_idx = draw_idx;
    out.is_quad = 1u;
    out.quad.x0 = min_x;
    out.quad.y0 = min_y;
    out.quad.x1 = max_x;
    out.quad.y1 = max_y;
    out.quad.u0 = u_tl;
    out.quad.v0 = v_tl;
    out.quad.du_dx = (u_tr - u_tl) / (max_x - min_x);
    out.quad.dv_dy = (v_bl - v_tl) / (max_y - min_y);
    memcpy(out.quad.p, v0.p, 16);
    memcpy(out.quad.q, v0.q, 8);
    out.quad.col = v0.col;
    return true;
}

void emit_hud_tri(WorkerHudBins& wb, uint16_t draw_idx, const HudVertex* verts,
                  uint32_t vb_off, uint32_t max_v, const HudDrawXform& xf,
                  uint32_t i0, uint32_t i1, uint32_t i2) {
    if (i0 >= max_v || i1 >= max_v || i2 >= max_v) return;
    const HudVertex& v0 = verts[i0];
    const HudVertex& v1 = verts[i1];
    const HudVertex& v2 = verts[i2];
    if (((v0.col | v1.col | v2.col) >> 24) == 0u) return;
    const float x0 = v0.pos[0] * xf.scale_x + xf.off_x;
    const float y0 = v0.pos[1] * xf.scale_y + xf.off_y;
    const float x1 = v1.pos[0] * xf.scale_x + xf.off_x;
    const float y1 = v1.pos[1] * xf.scale_y + xf.off_y;
    const float x2 = v2.pos[0] * xf.scale_x + xf.off_x;
    const float y2 = v2.pos[1] * xf.scale_y + xf.off_y;

    const float area = (x1 - x0) * (y2 - y0) - (y1 - y0) * (x2 - x0);
    if (!is_finite_f(area) || fast_abs(area) < 1e-4f) return;

    int32_t bx0, by0, bx1, by1;
    if (!clip_bbox_inclusive(fast_min(x0, fast_min(x1, x2)), fast_min(y0, fast_min(y1, y2)),
                             fast_max(x0, fast_max(x1, x2)), fast_max(y0, fast_max(y1, y2)),
                             xf.clip_x0, xf.clip_y0, xf.clip_x1, xf.clip_y1,
                             bx0, by0, bx1, by1)) return;

    if (wb.prim_count >= wb.prim_cap) return;
    const uint32_t pid = wb.prim_count++;
    HudPrim& pr = wb.prims[pid];
    pr.draw_idx = draw_idx;
    pr.is_quad = 0u;
    if (area > 0.0f) {
        pr.tri.sx[0] = x0; pr.tri.sy[0] = y0; pr.tri.vidx[0] = vb_off + i0;
        pr.tri.sx[1] = x1; pr.tri.sy[1] = y1; pr.tri.vidx[1] = vb_off + i1;
        pr.tri.sx[2] = x2; pr.tri.sy[2] = y2; pr.tri.vidx[2] = vb_off + i2;
    } else {
        pr.tri.sx[0] = x0; pr.tri.sy[0] = y0; pr.tri.vidx[0] = vb_off + i0;
        pr.tri.sx[1] = x2; pr.tri.sy[1] = y2; pr.tri.vidx[1] = vb_off + i2;
        pr.tri.sx[2] = x1; pr.tri.sy[2] = y1; pr.tri.vidx[2] = vb_off + i1;
    }
    bin_hud_prim(wb, pid, bx0, by0, bx1, by1);
}

} // namespace

// -----------------------------------------------------------------------------
// Public HUD Engine Interface
// -----------------------------------------------------------------------------

bool hud_ensure_storage(uint32_t max_prims, uint32_t num_workers) {
    if (num_workers < 1u) num_workers = 1u;
    if (num_workers > kMaxWorkers) num_workers = kMaxWorkers;

    const uint32_t per_worker_prims = (max_prims / num_workers) + 4096u;
    const uint32_t per_worker_chunks = (per_worker_prims / 2u) + 4096u;
    for (uint32_t w = 0; w < num_workers; w++) {
        WorkerHudBins& wb = g_hbins[w];
        if (per_worker_prims > wb.prim_cap) {
            HudPrim* const np = static_cast<HudPrim*>(malloc(static_cast<size_t>(per_worker_prims) * sizeof(HudPrim)));
            if (!np) return false;
            free(wb.prims);
            wb.prims = np;
            wb.prim_cap = per_worker_prims;
        }
        if (per_worker_chunks > wb.chunk_cap) {
            HudChunk* const nc = static_cast<HudChunk*>(malloc(static_cast<size_t>(per_worker_chunks) * sizeof(HudChunk)));
            if (!nc) return false;
            free(wb.chunks);
            wb.chunks = nc;
            wb.chunk_cap = per_worker_chunks;
        }
    }
    return true;
}

void hud_free_storage() {
    for (uint32_t w = 0; w < kMaxWorkers; w++) {
        free(g_hbins[w].prims);
        free(g_hbins[w].chunks);
        g_hbins[w] = {};
    }
}

void hud_prepare_frame(const FramePacket& pkt, uint32_t num_workers) {
    g_htiles_x = (pkt.width + kTileSize - 1u) >> kTileShift;
    g_htiles_y = (pkt.height + kTileSize - 1u) >> kTileShift;
    g_htotal_tiles = g_htiles_x * g_htiles_y;
    g_hud_stat_quads = 0;
    g_hud_stat_tris = 0;
    g_hud_stat_cache_hits = 0;
    g_hud_stat_cache_misses = 0;
    g_hud_stat_qgen_px = 0;
    g_hud_stat_tri_px = 0;
    memset(g_hud_audit_mode_fb, 0, sizeof(g_hud_audit_mode_fb));
    g_hud_audit_q_pos_prims = 0;
    g_hud_audit_q_pos_px = 0;

    for (uint32_t w = 0; w < num_workers; w++) {
        g_hbins[w].prim_count = 0;
        g_hbins[w].chunk_count = 0;
        memset(g_hbins[w].tile_head, 0xff, static_cast<size_t>(g_htotal_tiles) * sizeof(uint32_t));
        memset(g_hbins[w].tile_tail, 0xff, static_cast<size_t>(g_htotal_tiles) * sizeof(uint32_t));
    }

    if (pkt.hud_draw_count == 0) return;

    uint32_t total_prims = 0;
    for (uint32_t d = 0; d < pkt.hud_draw_count; d++) {
        const HudDrawRecord& rec = pkt.hud_draws[d];
        HudDrawXform& xf = g_hxform[d];
        const float vp_w = (rec.has_vp && rec.vp.w > 0.0f) ? rec.vp.w : static_cast<float>(pkt.width);
        const float vp_h = (rec.has_vp && rec.vp.h > 0.0f) ? rec.vp.h : static_cast<float>(pkt.height);
        const float vp_x = rec.has_vp ? rec.vp.x : 0.0f;
        const float vp_y = rec.has_vp ? rec.vp.y : 0.0f;

        xf.scale_x = (rec.cb.size[0] > 1e-4f) ? (vp_w / rec.cb.size[0]) : 1.0f;
        xf.scale_y = (rec.cb.size[1] > 1e-4f) ? (vp_h / rec.cb.size[1]) : 1.0f;
        xf.off_x = vp_x;
        xf.off_y = vp_y;

        int32_t x0 = 0, y0 = 0;
        int32_t x1 = static_cast<int32_t>(pkt.width);
        int32_t y1 = static_cast<int32_t>(pkt.height);
        if (rec.has_scissor) {
            if (rec.scissor.left > x0) x0 = rec.scissor.left;
            if (rec.scissor.top > y0) y0 = rec.scissor.top;
            if (rec.scissor.right < x1) x1 = rec.scissor.right;
            if (rec.scissor.bottom < y1) y1 = rec.scissor.bottom;
        }
        xf.clip_x0 = x0;
        xf.clip_y0 = y0;
        xf.clip_x1 = x1;
        xf.clip_y1 = y1;
        total_prims += (rec.idx_count / 3u) + 1u;
    }
    hud_ensure_storage(total_prims, num_workers);
}

void hud_run_bin_worker(const FramePacket& pkt, uint32_t worker_id, uint32_t num_workers) {
    if (pkt.hud_draw_count == 0) return;
    WorkerHudBins& wb = g_hbins[worker_id];
    if (!wb.prims || !wb.chunks) return;

    for (uint32_t d = 0; d < pkt.hud_draw_count; d++) {
        const HudDrawRecord& rec = pkt.hud_draws[d];
        const HudDrawXform& xf = g_hxform[d];
        if (xf.clip_x0 >= xf.clip_x1 || xf.clip_y0 >= xf.clip_y1) continue;
        if (rec.cb.opacity <= 0.001f) continue;

        const HudVertex* const verts = pkt.hud_verts + rec.vb_off;
        const uint32_t* const idxs = pkt.hud_indices + rec.ib_off;
        const uint32_t n_pairs = rec.idx_count / 6u;

        // Partition quad-pairs cleanly across workers to preserve exact draw order (worker 0..N-1)
        const uint32_t p0 = (n_pairs * worker_id) / num_workers;
        const uint32_t p1 = (n_pairs * (worker_id + 1u)) / num_workers;

        for (uint32_t p = p0; p < p1; p++) {
            const uint32_t* const idx6 = idxs + p * 6u;
            HudPrim qp{};
            if (try_build_axis_aligned_quad(verts, idx6, rec.vb_count, xf, static_cast<uint16_t>(d), qp)) {
                const uint32_t a8 = qp.quad.col >> 24;
                if (a8 == 0u) continue;
                float qx0 = qp.quad.x0, qy0 = qp.quad.y0, qx1 = qp.quad.x1, qy1 = qp.quad.y1;
                const float p3 = qp.quad.p[3];
                const float k_a = static_cast<float>(a8) * (1.0f / 255.0f) * rec.cb.opacity;
                if (p3 > 3.5f && p3 <= 4.5f) {
                    const float mr = quad_glow_max_r(k_a);
                    if (mr <= 0.0f) continue;
                    tighten_radial_bbox(qx0, qy0, qx1, qy1, qp.quad.u0, qp.quad.v0,
                                        qp.quad.du_dx, qp.quad.dv_dy, mr);
                } else if (p3 >= 2.5f && p3 <= 3.5f) {
                    const float mr = radial_dot_max_r(k_a, qp.quad.p[0], qp.quad.p[1], p3);
                    if (mr <= 0.0f) continue;
                    tighten_radial_bbox(qx0, qy0, qx1, qy1, qp.quad.u0, qp.quad.v0,
                                        qp.quad.du_dx, qp.quad.dv_dy, mr);
                }
                int32_t bx0, by0, bx1, by1;
                if (clip_bbox_inclusive(qx0, qy0, qx1, qy1,
                                        xf.clip_x0, xf.clip_y0, xf.clip_x1, xf.clip_y1,
                                        bx0, by0, bx1, by1) &&
                    wb.prim_count < wb.prim_cap) {
                    const uint32_t pid = wb.prim_count++;
                    wb.prims[pid] = qp;
                    bin_hud_prim(wb, pid, bx0, by0, bx1, by1);
                }
            } else {
                emit_hud_tri(wb, static_cast<uint16_t>(d), verts, rec.vb_off, rec.vb_count, xf,
                             idx6[0], idx6[1], idx6[2]);
                emit_hud_tri(wb, static_cast<uint16_t>(d), verts, rec.vb_off, rec.vb_count, xf,
                             idx6[3], idx6[4], idx6[5]);
            }
        }

        // Trailing single triangle (if idx_count % 6 == 3), handled by last worker
        if (worker_id + 1u == num_workers && (rec.idx_count % 6u) >= 3u) {
            const uint32_t tail = n_pairs * 6u;
            emit_hud_tri(wb, static_cast<uint16_t>(d), verts, rec.vb_off, rec.vb_count, xf,
                         idxs[tail + 0u], idxs[tail + 1u], idxs[tail + 2u]);
        }
    }
}

void hud_invalidate_tile_cache() {
    memset(g_hud_prev_valid, 0, sizeof(g_hud_prev_valid));
    memset(g_hud_prev_nonempty, 0, sizeof(g_hud_prev_nonempty));
    memset(g_hud_cur_cacheable, 0, sizeof(g_hud_cur_cacheable));
}

void hud_invalidate_tile(uint32_t tile_idx) {
    if (tile_idx >= kMaxTiles) return;
    g_hud_prev_valid[tile_idx] = 0u;
    g_hud_prev_nonempty[tile_idx] = 0u;
    g_hud_cur_cacheable[tile_idx] = 0u;
}

void hud_get_stats(uint32_t& out_quads, uint32_t& out_tris,
                   uint32_t& out_hits, uint32_t& out_misses,
                   uint32_t& out_qgen_px, uint32_t& out_tri_px) {
    out_quads = __atomic_load_n(&g_hud_stat_quads, __ATOMIC_RELAXED);
    out_tris = __atomic_load_n(&g_hud_stat_tris, __ATOMIC_RELAXED);
    out_hits = __atomic_load_n(&g_hud_stat_cache_hits, __ATOMIC_RELAXED);
    out_misses = __atomic_load_n(&g_hud_stat_cache_misses, __ATOMIC_RELAXED);
    out_qgen_px = __atomic_load_n(&g_hud_stat_qgen_px, __ATOMIC_RELAXED);
    out_tri_px = __atomic_load_n(&g_hud_stat_tri_px, __ATOMIC_RELAXED);
}

void hud_get_audit_snap(HudAuditSnap& out) {
    for (int m = 0; m < 9; m++) {
        out.mode_fallback_px[m] = __atomic_load_n(&g_hud_audit_mode_fb[m], __ATOMIC_RELAXED);
    }
    out.q_pos_prims = __atomic_load_n(&g_hud_audit_q_pos_prims, __ATOMIC_RELAXED);
    out.q_pos_px = __atomic_load_n(&g_hud_audit_q_pos_px, __ATOMIC_RELAXED);
}

bool hud_tile_unchanged(const FramePacket& pkt, uint32_t tile_idx, uint32_t num_workers, bool& out_nonempty) {
    if (tile_idx >= g_htotal_tiles) {
        out_nonempty = false;
        return false;
    }
    uint64_t h = 0xcbf29ce484222325ull;
    uint32_t seen_draw_mask = 0u;
    bool has_beam = false;
    bool has_depth_3d = false;
    const bool depth_active = (pkt.is_main_overlay && host_scene_depth_available());
    uint32_t prim_total = 0u;

    for (uint32_t w = 0; w < num_workers; w++) {
        const WorkerHudBins& wb = g_hbins[w];
        uint32_t ch_idx = wb.tile_head[tile_idx];
        while (ch_idx != 0xffffffffu) {
            const HudChunk& ch = wb.chunks[ch_idx];
            for (uint32_t pi = 0; pi < ch.count; pi++) {
                const HudPrim& pr = wb.prims[ch.prims[pi]];
                prim_total++;
                seen_draw_mask |= (1u << (pr.draw_idx & 31u));
                h = hash_mix(h, &pr.draw_idx, 4);
                if (pr.is_quad) {
                    h = hash_mix(h, &pr.quad, sizeof(pr.quad));
                    if (pr.quad.p[3] > 4.5f) { has_beam = true; has_depth_3d = true; }
                    if (pr.quad.q[0] > 0.0f) has_depth_3d = true;
                } else {
                    h = hash_mix(h, pr.tri.sx, sizeof(pr.tri.sx));
                    h = hash_mix(h, pr.tri.sy, sizeof(pr.tri.sy));
                    for (int k = 0; k < 3; k++) {
                        const HudVertex& hv = pkt.hud_verts[pr.tri.vidx[k]];
                        h = hash_mix(h, &hv, sizeof(hv));
                        if (hv.p[3] > 4.5f) { has_beam = true; has_depth_3d = true; }
                        if (hv.q[0] > 0.0f) has_depth_3d = true;
                    }
                }
            }
            ch_idx = ch.next;
        }
    }
    // Never serve stale HUD tile cache when tile contains a 3D depth-tested beam or scanner marker;
    // mark tile uncacheable and invalidate prev so hud_tile_commit_cache() never re-commits a stale 2D hash!
    if (depth_active && has_depth_3d) {
        g_hud_cur_cacheable[tile_idx] = 0u;
        g_hud_prev_valid[tile_idx] = 0u;
        g_hud_prev_nonempty[tile_idx] = 0u;
        __atomic_fetch_add(&g_hud_stat_cache_misses, 1u, __ATOMIC_RELAXED);
        out_nonempty = false;
        return false;
    }
    h = hash_mix(h, &prim_total, sizeof(prim_total));
    for (uint32_t d = 0; d < pkt.hud_draw_count; d++) {
        if ((seen_draw_mask & (1u << (d & 31u))) == 0u) continue;
        const HudDrawRecord& rec = pkt.hud_draws[d];
        h = hash_mix(h, &g_hxform[d], sizeof(g_hxform[d]));
        // Hash non-camera CB fields only! Camera (right/up/back/at/him_xyz) & time change every frame
        // when moving/turning and are only read by 3D beams (pw > 4.5f). known/self/with_him unused in PS.
        h = hash_mix(h, rec.cb.size, 16);        // size, opacity, hdr
        h = hash_mix(h, rec.cb.to_part, 16 + 64);// to_part + part[4][4] palette
        if (has_beam) {
            h = hash_mix(h, &rec.cb.time, 4);
            h = hash_mix(h, rec.cb.right, 64);   // right, half0, up, him_x, back, him_y, at, him_z
        }
        const void* atlas_ptr = rec.atlas_res ? rec.atlas_res->data : nullptr;
        const uint32_t aw = rec.atlas_res ? rec.atlas_res->width : 0u;
        const uint32_t ah = rec.atlas_res ? rec.atlas_res->height : 0u;
        h = hash_mix(h, &atlas_ptr, sizeof(atlas_ptr));
        h = hash_mix(h, &rec.atlas_upload_gen, sizeof(rec.atlas_upload_gen));
        h = hash_mix(h, &aw, 4);
        h = hash_mix(h, &ah, 4);
    }

    g_hud_cur_hash[tile_idx] = h;
    g_hud_cur_cacheable[tile_idx] = 1u;
    if (g_hud_prev_valid[tile_idx] && g_hud_prev_hash[tile_idx] == h) {
        out_nonempty = (g_hud_prev_nonempty[tile_idx] != 0u);
        __atomic_fetch_add(&g_hud_stat_cache_hits, 1u, __ATOMIC_RELAXED);
        return true;
    }
    __atomic_fetch_add(&g_hud_stat_cache_misses, 1u, __ATOMIC_RELAXED);
    out_nonempty = false;
    return false;
}

void hud_tile_commit_cache(uint32_t tile_idx, bool nonempty) {
    if (tile_idx >= g_htotal_tiles) return;
    if (!g_hud_cur_cacheable[tile_idx]) {
        g_hud_prev_valid[tile_idx] = 0u;
        g_hud_prev_nonempty[tile_idx] = 0u;
        return;
    }
    g_hud_prev_hash[tile_idx] = g_hud_cur_hash[tile_idx];
    g_hud_prev_valid[tile_idx] = 1u;
    g_hud_prev_nonempty[tile_idx] = nonempty ? 1u : 0u;
}

bool hud_tile_has_work(uint32_t tile_idx, uint32_t num_workers) {
    if (tile_idx >= g_htotal_tiles) return false;
    for (uint32_t w = 0; w < num_workers; w++) {
        if (g_hbins[w].tile_head[tile_idx] != 0xffffffffu) return true;
    }
    return false;
}

// Rasterize all HUD primitives binned to tile (tx, ty) in exact draw order
void hud_raster_tile(const FramePacket& pkt, uint32_t tx, uint32_t ty,
                     uint32_t num_workers, WorkerTileBuf& buf) {
    if (pkt.hud_draw_count == 0u) return;
    const uint32_t tile_idx = ty * g_htiles_x + tx;
    const int32_t x0 = static_cast<int32_t>(tx << kTileShift);
    const int32_t y0 = static_cast<int32_t>(ty << kTileShift);
    const int32_t x1 = static_cast<int32_t>((tx << kTileShift) + kTileSize < pkt.width ? (tx << kTileShift) + kTileSize : pkt.width);
    const int32_t y1 = static_cast<int32_t>((ty << kTileShift) + kTileSize < pkt.height ? (ty << kTileShift) + kTileSize : pkt.height);
    const bool use_scene_depth = (pkt.is_main_overlay && host_scene_depth_available());

    // Outer draw-order pass when >1 HUD draw exists (zero overhead for single-draw VIronMan).
    const bool multi_draw = (pkt.hud_draw_count > 1u);
    const uint32_t pass_count = multi_draw ? pkt.hud_draw_count : 1u;
    for (uint32_t pass_d = 0; pass_d < pass_count; pass_d++) {
        for (uint32_t w = 0; w < num_workers; w++) {
            const WorkerHudBins& wb = g_hbins[w];
            uint32_t ch_idx = wb.tile_head[tile_idx];
            while (ch_idx != 0xffffffffu) {
                const HudChunk& ch = wb.chunks[ch_idx];
                for (uint32_t pi = 0; pi < ch.count; pi++) {
                    const HudPrim& pr = wb.prims[ch.prims[pi]];
                    if (multi_draw && pr.draw_idx != pass_d) continue;
                    const HudDrawRecord& rec = pkt.hud_draws[pr.draw_idx];
                const HudDrawXform& xf = g_hxform[pr.draw_idx];
                const HudCB& cb = rec.cb;
                const Resource* const atlas = rec.atlas_res;

                const int32_t clip_x0 = x0 > xf.clip_x0 ? x0 : xf.clip_x0;
                const int32_t clip_y0 = y0 > xf.clip_y0 ? y0 : xf.clip_y0;
                const int32_t clip_x1 = x1 < xf.clip_x1 ? x1 : xf.clip_x1;
                const int32_t clip_y1 = y1 < xf.clip_y1 ? y1 : xf.clip_y1;
                if (clip_x0 >= clip_x1 || clip_y0 >= clip_y1) continue;

                if (pr.is_quad) {
                    __atomic_fetch_add(&g_hud_stat_quads, 1u, __ATOMIC_RELAXED);
                    int32_t bx0, by0, bx1, by1;
                    if (!clip_bbox_centers(pr.quad.x0, pr.quad.y0, pr.quad.x1, pr.quad.y1,
                                           clip_x0, clip_y0, clip_x1, clip_y1,
                                           bx0, by0, bx1, by1)) continue;
                    // Strict half-open [x0, x1) x [y0, y1) check matching exact pixel-center convention
                    if (static_cast<float>(bx1 - 1) + 0.5f >= pr.quad.x1) bx1--;
                    if (static_cast<float>(by1 - 1) + 0.5f >= pr.quad.y1) by1--;
                    if (bx0 >= bx1 || by0 >= by1) continue;

                    float cr, cg, cb_c, ca;
                    unpack_rgba8(pr.quad.col, cr, cg, cb_c, ca);
                    const float p0 = pr.quad.p[0], p1 = pr.quad.p[1], p2 = pr.quad.p[2], p3 = pr.quad.p[3];
                    const float q0 = pr.quad.q[0], q1 = pr.quad.q[1];
                    const bool q_fast_ok = !(use_scene_depth && q0 > 0.0f);
                    if (q0 > 0.0f) __atomic_fetch_add(&g_hud_audit_q_pos_prims, 1u, __ATOMIC_RELAXED);

                    // Ultra-fast flat solid quad path (Mode 6: 1.5 < P.w < 2.5, never silhouette!) — SSE4.1 vectorized
                    if (q_fast_ok && p3 > 1.5f && p3 < 2.5f) {
                        const uint32_t sr = clamp_f_u8(cr * ca * cb.opacity);
                        const uint32_t sg = clamp_f_u8(cg * ca * cb.opacity);
                        const uint32_t sb = clamp_f_u8(cb_c * ca * cb.opacity);
                        const uint32_t sa = clamp_f_u8(clamp01(ca * p0 * cb.opacity));
                        if ((sr | sg | sb | sa) == 0u) continue;
                        if (sa == 255u) {
                            const uint32_t solid = pack_pargb(sr, sg, sb, 255u);
                            const __m128i vsolid = _mm_set1_epi32(static_cast<int>(solid));
                            for (int32_t py = by0; py < by1; py++) {
                                uint32_t* const dst_row = buf.rgba + (static_cast<uint32_t>(py - y0) << kTileShift);
                                int32_t px = bx0;
                                for (; px + 4 <= bx1; px += 4) {
                                    _mm_storeu_si128(reinterpret_cast<__m128i*>(dst_row + static_cast<uint32_t>(px - x0)), vsolid);
                                }
                                for (; px < bx1; px++) {
                                    dst_row[static_cast<uint32_t>(px - x0)] = solid;
                                }
                            }
                        } else {
                            for (int32_t py = by0; py < by1; py++) {
                                uint32_t* const dst_row = buf.rgba + (static_cast<uint32_t>(py - y0) << kTileShift);
                                int32_t px = bx0;
                                for (; px + 4 <= bx1; px += 4) {
                                    blend_premul_over_4_const(dst_row + static_cast<uint32_t>(px - x0), sr, sg, sb, sa);
                                }
                                for (; px < bx1; px++) {
                                    const uint32_t lx = static_cast<uint32_t>(px - x0);
                                    dst_row[lx] = blend_premul_over(dst_row[lx], sr, sg, sb, sa);
                                }
                            }
                        }
                        continue;
                    }

                    // Fast crisp bitmap glyph path (P.w < -0.5, P.z <= 0.5: vast majority of HUD text!)
                    if (q_fast_ok && p3 < -0.5f && p2 <= 0.5f) {
                        if (!atlas || !atlas->data || atlas->width == 0 || atlas->height == 0) continue;
                        const float k_r = cr * ca * cb.opacity;
                        const float k_g = cg * ca * cb.opacity;
                        const float k_b = cb_c * ca * cb.opacity;
                        const float k_a = ca * p0 * cb.opacity;
                        const int32_t aw = static_cast<int32_t>(atlas->width);
                        const int32_t ah = static_cast<int32_t>(atlas->height);
                        const uint32_t pitch = atlas->row_pitch;
                        const uint8_t* const adata = atlas->data;
                        const float faw = static_cast<float>(aw);
                        const float fah = static_cast<float>(ah);
                        const float u_start = pr.quad.u0 + (static_cast<float>(bx0) + 0.5f - pr.quad.x0) * pr.quad.du_dx;
                        const float dfx = pr.quad.du_dx * faw;
                        const float fx0_base = u_start * faw - 0.5f;
                        const float fx_end = fx0_base + static_cast<float>(bx1 - bx0 - 1) * dfx;
                        const float fy0_base = (pr.quad.v0 + (static_cast<float>(by0) + 0.5f - pr.quad.y0) * pr.quad.dv_dy) * fah - 0.5f;
                        const float dfy = pr.quad.dv_dy * fah;
                        const float fy_end = fy0_base + static_cast<float>(by1 - by0 - 1) * dfy;
                        const bool interior_uv = is_finite_f(fx0_base) && is_finite_f(fx_end) &&
                                                 is_finite_f(fy0_base) && is_finite_f(fy_end) &&
                                                 fx0_base >= 0.0f && fx_end >= 0.0f &&
                                                 fx0_base < static_cast<float>(aw - 1) && fx_end < static_cast<float>(aw - 1) &&
                                                 fy0_base >= 0.0f && fy_end >= 0.0f &&
                                                 fy0_base < static_cast<float>(ah - 1) && fy_end < static_cast<float>(ah - 1);
                        if (interior_uv) {
                            float fy = fy0_base;
                            for (int32_t py = by0; py < by1; py++, fy += dfy) {
                                const int32_t iy = fast_floor_i(fy);
                                const float ty_f = fy - static_cast<float>(iy);
                                const uint8_t* const r0 = adata + static_cast<size_t>(iy) * pitch;
                                const uint8_t* const r1 = r0 + pitch;
                                uint32_t* const dst_row = buf.rgba + (static_cast<uint32_t>(py - y0) << kTileShift);
                                float fx = fx0_base;
                                for (int32_t px = bx0; px < bx1; px++, fx += dfx) {
                                    const int32_t ix = fast_floor_i(fx);
                                    const uint32_t t00 = r0[ix], t10 = r0[ix + 1], t01 = r1[ix], t11 = r1[ix + 1];
                                    if ((t00 | t10 | t01 | t11) == 0u) continue;
                                    const float tx_f = fx - static_cast<float>(ix);
                                    const float top = static_cast<float>(t00) + static_cast<float>(static_cast<int32_t>(t10) - static_cast<int32_t>(t00)) * tx_f;
                                    const float bot = static_cast<float>(t01) + static_cast<float>(static_cast<int32_t>(t11) - static_cast<int32_t>(t01)) * tx_f;
                                    const float s = (top + (bot - top) * ty_f) * (1.0f / 255.0f);
                                    if (s <= 0.002f) continue;
                                    const uint32_t sr = clamp_f_u8(k_r * s);
                                    const uint32_t sg = clamp_f_u8(k_g * s);
                                    const uint32_t sb = clamp_f_u8(k_b * s);
                                    const uint32_t sa = clamp_f_u8(clamp01(clamp01(s * 8.0f) * k_a));
                                    if ((sr | sg | sb | sa) != 0u) {
                                        const uint32_t lx = static_cast<uint32_t>(px - x0);
                                        dst_row[lx] = blend_premul_over(dst_row[lx], sr, sg, sb, sa);
                                    }
                                }
                            }
                        } else {
                            for (int32_t py = by0; py < by1; py++) {
                                const float cy = static_cast<float>(py) + 0.5f;
                                const float v = pr.quad.v0 + (cy - pr.quad.y0) * pr.quad.dv_dy;
                                uint32_t* const dst_row = buf.rgba + (static_cast<uint32_t>(py - y0) << kTileShift);
                                float u = u_start;
                                for (int32_t px = bx0; px < bx1; px++, u += pr.quad.du_dx) {
                                    const float s = sample_atlas_bilinear(atlas, u, v);
                                    if (s <= 0.002f) continue;
                                    const uint32_t sr = clamp_f_u8(k_r * s);
                                    const uint32_t sg = clamp_f_u8(k_g * s);
                                    const uint32_t sb = clamp_f_u8(k_b * s);
                                    const uint32_t sa = clamp_f_u8(clamp01(clamp01(s * 8.0f) * k_a));
                                    if ((sr | sg | sb | sa) != 0u) {
                                        const uint32_t lx = static_cast<uint32_t>(px - x0);
                                        dst_row[lx] = blend_premul_over(dst_row[lx], sr, sg, sb, sa);
                                    }
                                }
                            }
                        }
                        continue;
                    }

                    // Fast SDF Rounded Rect / Line path (Mode 4: -0.5 <= P.w < 0.5 — P.z is segment length in px!):
                    // Hoists scanline cosine & dy out of inner pixel loop + SSE4.1 interior span!
                    if (q_fast_ok && p3 >= -0.5f && p3 < 0.5f) {
                        if (ca * cb.opacity <= 0.002f) continue;
                        const float max_d = fast_max(0.5f, p1);
                        const float u_start = pr.quad.u0 + (static_cast<float>(bx0) + 0.5f - pr.quad.x0) * pr.quad.du_dx;
                        const float inv_p1 = (p1 > 0.0f) ? fast_rcp(p1) : 0.0f;
                        const float cr_hi_full = cr + (1.0f - cr) * 0.22f;
                        const float cg_hi_full = cg + (1.0f - cg) * 0.22f;
                        const float cb_hi_full = cb_c + (1.0f - cb_c) * 0.22f;
                        const float inner_g2 = (p1 > 0.0f) ? 1.0f : 0.0f;
                        const float inner_r_base = ca * (cr_hi_full + cr * inner_g2 * 0.42f) * cb.opacity;
                        const float inner_g_base = ca * (cg_hi_full + cg * inner_g2 * 0.42f) * cb.opacity;
                        const float inner_b_base = ca * (cb_hi_full + cb_c * inner_g2 * 0.42f) * cb.opacity;
                        const uint32_t inner_sa = clamp_f_u8(clamp01(ca * (0.92f + inner_g2 * 0.45f) * cb.opacity));

                        for (int32_t py = by0; py < by1; py++) {
                            const float cy = static_cast<float>(py) + 0.5f;
                            const float v = pr.quad.v0 + (cy - pr.quad.y0) * pr.quad.dv_dy;
                            const float dy = fast_max(v - p2, -v);
                            if (dy >= max_d) continue;
                            const float scan = fast_cosf(cy * 2.0944f) * 0.05f + 0.95f;
                            const float op_scan = cb.opacity * scan;
                            const uint32_t inner_sr = clamp_f_u8(inner_r_base * scan);
                            const uint32_t inner_sg = clamp_f_u8(inner_g_base * scan);
                            const uint32_t inner_sb = clamp_f_u8(inner_b_base * scan);
                            const bool dy_inside = (dy <= -0.5f);
                            const float ey = dy > 0.0f ? dy : 0.0f;
                            const float ey2 = ey * ey;
                            uint32_t* const dst_row = buf.rgba + (static_cast<uint32_t>(py - y0) << kTileShift);
                            float u = u_start;
                            int32_t px = bx0;
                            while (px < bx1) {
                                const float dx = fast_abs(u) - p0;
                                if (dy_inside && dx <= -0.5f) {
                                    // Batch consecutive interior constant-color pixels via SSE4.1
                                    int32_t run_end = px + 1;
                                    float u_next = u + pr.quad.du_dx;
                                    while (run_end < bx1 && (fast_abs(u_next) - p0) <= -0.5f) {
                                        run_end++;
                                        u_next += pr.quad.du_dx;
                                    }
                                    if ((inner_sr | inner_sg | inner_sb | inner_sa) != 0u) {
                                        int32_t qx = px;
                                        for (; qx + 4 <= run_end; qx += 4) {
                                            blend_premul_over_4_const(dst_row + static_cast<uint32_t>(qx - x0),
                                                                      inner_sr, inner_sg, inner_sb, inner_sa);
                                        }
                                        for (; qx < run_end; qx++) {
                                            const uint32_t lx = static_cast<uint32_t>(qx - x0);
                                            dst_row[lx] = blend_premul_over(dst_row[lx], inner_sr, inner_sg, inner_sb, inner_sa);
                                        }
                                    }
                                    px = run_end;
                                    u = u_next;
                                    continue;
                                }
                                if (dx < max_d) {
                                    const float m = fast_max(dx, dy);
                                    float d = m;
                                    if (m > 0.0f) {
                                        const float ex = dx > 0.0f ? dx : 0.0f;
                                        d = fast_sqrt(ex * ex + ey2);
                                    }
                                    const float core = clamp01(0.5f - d);
                                    const float glow = (p1 > 0.0f) ? clamp01(1.0f - (d > 0.0f ? d : 0.0f) * inv_p1) : 0.0f;
                                    if (core > 0.0f || glow > 0.0f) {
                                        const float g2 = glow * glow;
                                        const float core_hi = core * 0.22f;
                                        const float r = ca * ((cr + (1.0f - cr) * core_hi) * core + cr * g2 * 0.42f) * op_scan;
                                        const float g = ca * ((cg + (1.0f - cg) * core_hi) * core + cg * g2 * 0.42f) * op_scan;
                                        const float b = ca * ((cb_c + (1.0f - cb_c) * core_hi) * core + cb_c * g2 * 0.42f) * op_scan;
                                        const float a = clamp01(ca * (core * 0.92f + g2 * 0.45f) * cb.opacity);
                                        const uint32_t sr = clamp_f_u8(r);
                                        const uint32_t sg = clamp_f_u8(g);
                                        const uint32_t sb = clamp_f_u8(b);
                                        const uint32_t sa = clamp_f_u8(a);
                                        if ((sr | sg | sb | sa) != 0u) {
                                            const uint32_t lx = static_cast<uint32_t>(px - x0);
                                            dst_row[lx] = blend_premul_over(dst_row[lx], sr, sg, sb, sa);
                                        }
                                    }
                                }
                                px++;
                                u += pr.quad.du_dx;
                            }
                        }
                        continue;
                    }

                    // Fast SDF Glyph path (0.5 <= P.w < 1.5, P.z <= 0.5): hoisted scanline + interior zero-skip
                    if (q_fast_ok && p3 >= 0.5f && p3 < 1.5f && p2 <= 0.5f) {
                        if (!atlas || !atlas->data || atlas->width == 0 || atlas->height == 0) continue;
                        if (ca * cb.opacity <= 0.002f) continue;
                        const float inv_p1 = (p1 > 0.0f) ? fast_rcp(p1) : 0.0f;
                        const bool empty_visible = (p1 > 0.0f && (0.5f * p0 * 16.0f) < p1) || (0.5f * p0 * 16.0f < 0.55f);
                        const int32_t aw = static_cast<int32_t>(atlas->width);
                        const int32_t ah = static_cast<int32_t>(atlas->height);
                        const uint32_t pitch = atlas->row_pitch;
                        const uint8_t* const adata = atlas->data;
                        const float faw = static_cast<float>(aw);
                        const float fah = static_cast<float>(ah);
                        const float u_start = pr.quad.u0 + (static_cast<float>(bx0) + 0.5f - pr.quad.x0) * pr.quad.du_dx;
                        const float dfx = pr.quad.du_dx * faw;
                        const float fx0_base = u_start * faw - 0.5f;
                        const float fx_end = fx0_base + static_cast<float>(bx1 - bx0 - 1) * dfx;
                        const float fy0_base = (pr.quad.v0 + (static_cast<float>(by0) + 0.5f - pr.quad.y0) * pr.quad.dv_dy) * fah - 0.5f;
                        const float dfy = pr.quad.dv_dy * fah;
                        const float fy_end = fy0_base + static_cast<float>(by1 - by0 - 1) * dfy;
                        const bool interior_uv = is_finite_f(fx0_base) && is_finite_f(fx_end) &&
                                                 is_finite_f(fy0_base) && is_finite_f(fy_end) &&
                                                 fx0_base >= 0.0f && fx_end >= 0.0f &&
                                                 fx0_base < static_cast<float>(aw - 1) && fx_end < static_cast<float>(aw - 1) &&
                                                 fy0_base >= 0.0f && fy_end >= 0.0f &&
                                                 fy0_base < static_cast<float>(ah - 1) && fy_end < static_cast<float>(ah - 1);
                        const float p0_16 = p0 * 16.0f;
                        if (interior_uv) {
                            float fy = fy0_base;
                            for (int32_t py = by0; py < by1; py++, fy += dfy) {
                                const float cy = static_cast<float>(py) + 0.5f;
                                const float op_scan = cb.opacity * (fast_cosf(cy * 2.0944f) * 0.05f + 0.95f);
                                const int32_t iy = fast_floor_i(fy);
                                const float ty_f = fy - static_cast<float>(iy);
                                const uint8_t* const r0 = adata + static_cast<size_t>(iy) * pitch;
                                const uint8_t* const r1 = r0 + pitch;
                                uint32_t* const dst_row = buf.rgba + (static_cast<uint32_t>(py - y0) << kTileShift);
                                float fx = fx0_base;
                                for (int32_t px = bx0; px < bx1; px++, fx += dfx) {
                                    const int32_t ix = fast_floor_i(fx);
                                    const uint32_t t00 = r0[ix], t10 = r0[ix + 1], t01 = r1[ix], t11 = r1[ix + 1];
                                    if (!empty_visible && (t00 | t10 | t01 | t11) == 0u) continue;
                                    const float tx_f = fx - static_cast<float>(ix);
                                    const float top = static_cast<float>(t00) + static_cast<float>(static_cast<int32_t>(t10) - static_cast<int32_t>(t00)) * tx_f;
                                    const float bot = static_cast<float>(t01) + static_cast<float>(static_cast<int32_t>(t11) - static_cast<int32_t>(t01)) * tx_f;
                                    const float s = (top + (bot - top) * ty_f) * (1.0f / 255.0f);
                                    const float d16 = (0.5f - s) * p0_16;
                                    const float core = clamp01(0.55f - d16);
                                    const float glow = (p1 > 0.0f) ? clamp01(1.0f - (d16 > 0.0f ? d16 : 0.0f) * inv_p1) : 0.0f;
                                    if (core <= 0.0f && glow <= 0.0f) continue;
                                    const float g2 = glow * glow;
                                    const float core_hi = core * 0.22f;
                                    const float r = ca * ((cr + (1.0f - cr) * core_hi) * core + cr * g2 * 0.42f) * op_scan;
                                    const float g = ca * ((cg + (1.0f - cg) * core_hi) * core + cg * g2 * 0.42f) * op_scan;
                                    const float b = ca * ((cb_c + (1.0f - cb_c) * core_hi) * core + cb_c * g2 * 0.42f) * op_scan;
                                    const float a = clamp01(ca * (core * 0.92f + g2 * 0.45f) * cb.opacity);
                                    const uint32_t sr = clamp_f_u8(r);
                                    const uint32_t sg = clamp_f_u8(g);
                                    const uint32_t sb = clamp_f_u8(b);
                                    const uint32_t sa = clamp_f_u8(a);
                                    if ((sr | sg | sb | sa) != 0u) {
                                        const uint32_t lx = static_cast<uint32_t>(px - x0);
                                        dst_row[lx] = blend_premul_over(dst_row[lx], sr, sg, sb, sa);
                                    }
                                }
                            }
                        } else {
                            for (int32_t py = by0; py < by1; py++) {
                                const float cy = static_cast<float>(py) + 0.5f;
                                const float v = pr.quad.v0 + (cy - pr.quad.y0) * pr.quad.dv_dy;
                                const float op_scan = cb.opacity * (fast_cosf(cy * 2.0944f) * 0.05f + 0.95f);
                                uint32_t* const dst_row = buf.rgba + (static_cast<uint32_t>(py - y0) << kTileShift);
                                float u = u_start;
                                for (int32_t px = bx0; px < bx1; px++, u += pr.quad.du_dx) {
                                    const float s = sample_atlas_bilinear(atlas, u, v);
                                    if (s <= 0.001f && !empty_visible) continue;
                                    const float d16 = (0.5f - s) * p0_16;
                                    const float core = clamp01(0.55f - d16);
                                    const float glow = (p1 > 0.0f) ? clamp01(1.0f - (d16 > 0.0f ? d16 : 0.0f) * inv_p1) : 0.0f;
                                    if (core <= 0.0f && glow <= 0.0f) continue;
                                    const float g2 = glow * glow;
                                    const float core_hi = core * 0.22f;
                                    const float r = ca * ((cr + (1.0f - cr) * core_hi) * core + cr * g2 * 0.42f) * op_scan;
                                    const float g = ca * ((cg + (1.0f - cg) * core_hi) * core + cg * g2 * 0.42f) * op_scan;
                                    const float b = ca * ((cb_c + (1.0f - cb_c) * core_hi) * core + cb_c * g2 * 0.42f) * op_scan;
                                    const float a = clamp01(ca * (core * 0.92f + g2 * 0.45f) * cb.opacity);
                                    const uint32_t sr = clamp_f_u8(r);
                                    const uint32_t sg = clamp_f_u8(g);
                                    const uint32_t sb = clamp_f_u8(b);
                                    const uint32_t sa = clamp_f_u8(a);
                                    if ((sr | sg | sb | sa) != 0u) {
                                        const uint32_t lx = static_cast<uint32_t>(px - x0);
                                        dst_row[lx] = blend_premul_over(dst_row[lx], sr, sg, sb, sa);
                                    }
                                }
                            }
                        }
                        continue;
                    }

                    // Fast Radial Dot / Glow path (Mode 7: 2.5 <= P.w <= 3.5, never silhouette!):
                    // Hoists scanline + tight radius culling + SSE4.1 4-pixel inner loop!
                    if (q_fast_ok && p3 >= 2.5f && p3 <= 3.5f) {
                        const float k_a = ca * cb.opacity;
                        const float max_r = radial_dot_max_r(k_a, p0, p1, p3);
                        if (max_r <= 0.0f) continue;
                        const float max_r2 = max_r * max_r;
                        const float u_start = pr.quad.u0 + (static_cast<float>(bx0) + 0.5f - pr.quad.x0) * pr.quad.du_dx;
                        const float du = pr.quad.du_dx;
                        const bool use_scan = (q0 <= 0.0f);
                        const float py_eff = (p3 > 2.5f) ? p1 : 0.0f;
                        const float extra_g_k = 0.42f + 0.40f * py_eff;
                        const float extra_a_k = 0.45f * (1.0f + py_eff);
                        const __m128 vzero = _mm_setzero_ps();
                        const __m128 vone = _mm_set1_ps(1.0f);
                        const __m128 vstep = _mm_setr_ps(0.0f, 1.0f, 2.0f, 3.0f);
                        const __m128 vdu = _mm_set1_ps(du);
                        const __m128 vdu4 = _mm_set1_ps(du * 4.0f);
                        const __m128 vcr = _mm_set1_ps(cr);
                        const __m128 vcg = _mm_set1_ps(cg);
                        const __m128 vcb = _mm_set1_ps(cb_c);
                        const __m128 vp0 = _mm_set1_ps(p0);
                        const __m128 vka = _mm_set1_ps(k_a);
                        const __m128 veg = _mm_set1_ps(extra_g_k);
                        const __m128 vea = _mm_set1_ps(extra_a_k);
                        const __m128 vhi_k = _mm_set1_ps(0.22f);
                        const __m128 vcore_a = _mm_set1_ps(0.92f);
                        const __m128 v055 = _mm_set1_ps(0.55f);
                        const __m128 v285 = _mm_set1_ps(2.857143f);
                        const __m128 v3 = _mm_set1_ps(3.0f);
                        const __m128 v2 = _mm_set1_ps(2.0f);
                        const __m128 vmax_r2 = _mm_set1_ps(max_r2);

                        for (int32_t py = by0; py < by1; py++) {
                            const float cy = static_cast<float>(py) + 0.5f;
                            const float v = pr.quad.v0 + (cy - pr.quad.y0) * pr.quad.dv_dy;
                            const float v2_f = v * v;
                            if (v2_f >= max_r2) continue;
                            const float scan = use_scan ? (fast_cosf(cy * 2.0944f) * 0.05f + 0.95f) : 1.0f;
                            const __m128 vkas = _mm_set1_ps(k_a * scan);
                            const __m128 vv2 = _mm_set1_ps(v2_f);
                            uint32_t* const dst_row = buf.rgba + (static_cast<uint32_t>(py - y0) << kTileShift);
                            int32_t px = bx0;
                            float u = u_start;
                            __m128 vu = _mm_add_ps(_mm_set1_ps(u), _mm_mul_ps(vdu, vstep));
                            for (; px + 4 <= bx1; px += 4, u += du * 4.0f, vu = _mm_add_ps(vu, vdu4)) {
                                const __m128 r2 = _mm_add_ps(_mm_mul_ps(vu, vu), vv2);
                                const __m128 active = _mm_cmplt_ps(r2, vmax_r2);
                                if (_mm_movemask_ps(active) == 0) continue;
                                const __m128 glow = _mm_max_ps(_mm_sub_ps(vone, _mm_sqrt_ps(r2)), vzero);
                                const __m128 t = _mm_min_ps(_mm_max_ps(_mm_mul_ps(_mm_sub_ps(glow, v055), v285), vzero), vone);
                                const __m128 core = _mm_mul_ps(_mm_mul_ps(_mm_mul_ps(t, t), _mm_sub_ps(v3, _mm_mul_ps(v2, t))), vp0);
                                const __m128 g2 = _mm_mul_ps(glow, glow);
                                const __m128 core_hi = _mm_mul_ps(core, vhi_k);
                                const __m128 g_term = _mm_mul_ps(g2, veg);
                                const __m128 vr = _mm_mul_ps(_mm_add_ps(_mm_mul_ps(_mm_add_ps(vcr, _mm_mul_ps(_mm_sub_ps(vone, vcr), core_hi)), core), _mm_mul_ps(vcr, g_term)), vkas);
                                const __m128 vg = _mm_mul_ps(_mm_add_ps(_mm_mul_ps(_mm_add_ps(vcg, _mm_mul_ps(_mm_sub_ps(vone, vcg), core_hi)), core), _mm_mul_ps(vcg, g_term)), vkas);
                                const __m128 vb = _mm_mul_ps(_mm_add_ps(_mm_mul_ps(_mm_add_ps(vcb, _mm_mul_ps(_mm_sub_ps(vone, vcb), core_hi)), core), _mm_mul_ps(vcb, g_term)), vkas);
                                const __m128 va = _mm_mul_ps(_mm_add_ps(_mm_mul_ps(core, vcore_a), _mm_mul_ps(g2, vea)), vka);
                                blend_premul_over_4_var(dst_row + static_cast<uint32_t>(px - x0),
                                                        clamp_f_u8_4(vr), clamp_f_u8_4(vg), clamp_f_u8_4(vb), clamp_f_u8_4(va));
                            }
                            for (; px < bx1; px++, u += du) {
                                const float r2 = u * u + v2_f;
                                if (r2 >= max_r2) continue;
                                const float glow = fast_max(1.0f - fast_sqrt(r2), 0.0f);
                                const float t = clamp01((glow - 0.55f) * 2.857143f);
                                const float core = (t * t * (3.0f - 2.0f * t)) * p0;
                                const float g2 = glow * glow;
                                const float core_hi = core * 0.22f;
                                const float kas = k_a * scan;
                                const float r = kas * ((cr + (1.0f - cr) * core_hi) * core + cr * g2 * extra_g_k);
                                const float g = kas * ((cg + (1.0f - cg) * core_hi) * core + cg * g2 * extra_g_k);
                                const float b = kas * ((cb_c + (1.0f - cb_c) * core_hi) * core + cb_c * g2 * extra_g_k);
                                const float a = clamp01(k_a * (core * 0.92f + g2 * extra_a_k));
                                const uint32_t sr = clamp_f_u8(r);
                                const uint32_t sg = clamp_f_u8(g);
                                const uint32_t sb = clamp_f_u8(b);
                                const uint32_t sa = clamp_f_u8(a);
                                if ((sr | sg | sb | sa) != 0u) {
                                    const uint32_t lx = static_cast<uint32_t>(px - x0);
                                    dst_row[lx] = blend_premul_over(dst_row[lx], sr, sg, sb, sa);
                                }
                            }
                        }
                        continue;
                    }

                    // Fast Quadratic Falloff Glow path (Mode 8: 3.5 < P.w <= 4.5, never silhouette!):
                    // Tight zero-alpha radius culling + SSE4.1 4-pixel inner loop!
                    if (q_fast_ok && p3 > 3.5f && p3 <= 4.5f) {
                        const float k_a = ca * cb.opacity;
                        const float max_r = quad_glow_max_r(k_a);
                        if (max_r <= 0.0f) continue;
                        const float max_r2 = max_r * max_r;
                        const float u_start = pr.quad.u0 + (static_cast<float>(bx0) + 0.5f - pr.quad.x0) * pr.quad.du_dx;
                        const float du = pr.quad.du_dx;
                        const __m128 vzero = _mm_setzero_ps();
                        const __m128 vone = _mm_set1_ps(1.0f);
                        const __m128 vstep = _mm_setr_ps(0.0f, 1.0f, 2.0f, 3.0f);
                        const __m128 vdu = _mm_set1_ps(du);
                        const __m128 vdu4 = _mm_set1_ps(du * 4.0f);
                        const __m128 vka = _mm_set1_ps(k_a);
                        const __m128 vcr = _mm_set1_ps(cr);
                        const __m128 vcg = _mm_set1_ps(cg);
                        const __m128 vcb = _mm_set1_ps(cb_c);
                        const __m128 vmax_r2 = _mm_set1_ps(max_r2);

                        for (int32_t py = by0; py < by1; py++) {
                            const float cy = static_cast<float>(py) + 0.5f;
                            const float v = pr.quad.v0 + (cy - pr.quad.y0) * pr.quad.dv_dy;
                            const float v2 = v * v;
                            if (v2 >= max_r2) continue;
                            const __m128 vv2 = _mm_set1_ps(v2);
                            uint32_t* const dst_row = buf.rgba + (static_cast<uint32_t>(py - y0) << kTileShift);
                            int32_t px = bx0;
                            float u = u_start;
                            __m128 vu = _mm_add_ps(_mm_set1_ps(u), _mm_mul_ps(vdu, vstep));
                            for (; px + 4 <= bx1; px += 4, u += du * 4.0f, vu = _mm_add_ps(vu, vdu4)) {
                                const __m128 r2 = _mm_add_ps(_mm_mul_ps(vu, vu), vv2);
                                const __m128 active = _mm_cmplt_ps(r2, vmax_r2);
                                if (_mm_movemask_ps(active) == 0) continue;
                                const __m128 gf = _mm_max_ps(_mm_sub_ps(vone, r2), vzero);
                                const __m128 va = _mm_mul_ps(vka, _mm_mul_ps(gf, gf));
                                blend_premul_over_4_var(dst_row + static_cast<uint32_t>(px - x0),
                                                        clamp_f_u8_4(_mm_mul_ps(vcr, va)),
                                                        clamp_f_u8_4(_mm_mul_ps(vcg, va)),
                                                        clamp_f_u8_4(_mm_mul_ps(vcb, va)),
                                                        clamp_f_u8_4(va));
                            }
                            for (; px < bx1; px++, u += du) {
                                const float r2 = u * u + v2;
                                if (r2 >= max_r2) continue;
                                const float g_f = 1.0f - r2;
                                const float a = k_a * g_f * g_f;
                                const uint32_t sr = clamp_f_u8(cr * a);
                                const uint32_t sg = clamp_f_u8(cg * a);
                                const uint32_t sb = clamp_f_u8(cb_c * a);
                                const uint32_t sa = clamp_f_u8(clamp01(a));
                                if ((sr | sg | sb | sa) != 0u) {
                                    const uint32_t lx = static_cast<uint32_t>(px - x0);
                                    dst_row[lx] = blend_premul_over(dst_row[lx], sr, sg, sb, sa);
                                }
                            }
                        }
                        continue;
                    }

                    // Fast Integrity Silhouette Quad path (P.z > 0.5 && crisp P.w < -0.5):
                    // Pre-unpacks 16-entry palette once per quad + skips transparent pixels before palette taps!
                    if (q_fast_ok && p2 > 0.5f && p3 < -0.5f) {
                        if (!atlas || !atlas->data || atlas->width == 0 || atlas->height == 0) continue;
                        const int32_t aw = static_cast<int32_t>(atlas->width);
                        const int32_t ah = static_cast<int32_t>(atlas->height);
                        const uint32_t pitch = atlas->row_pitch;
                        const uint8_t* const adata = atlas->data;
                        const float faw = static_cast<float>(aw), fah = static_cast<float>(ah);
                        const uint32_t shift_hi = (p2 > 1.5f) ? 6u : 0u;
                        float pal_r[16], pal_g[16], pal_b[16], pal_a[16];
                        for (uint32_t i = 0; i < 16u; i++) {
                            unpack_rgba8(cb.part[i >> 2][i & 3u], pal_r[i], pal_g[i], pal_b[i], pal_a[i]);
                        }
                        const float hr = pal_r[14], hg = pal_g[14], hb = pal_b[14];
                        const float mix_t = cr;
                        const float u_start = pr.quad.u0 + (static_cast<float>(bx0) + 0.5f - pr.quad.x0) * pr.quad.du_dx;
                        const float dfx = pr.quad.du_dx * faw;
                        const float fx0_base = u_start * faw - 0.5f;
                        const float off_part = cb.to_part[3];
                        for (int32_t py = by0; py < by1; py++) {
                            const float cy = static_cast<float>(py) + 0.5f;
                            const float v = pr.quad.v0 + (cy - pr.quad.y0) * pr.quad.dv_dy;
                            const float fy = v * fah - 0.5f;
                            uint32_t* const dst_row = buf.rgba + (static_cast<uint32_t>(py - y0) << kTileShift);
                            float fx = fx0_base;
                            float u = u_start;
                            for (int32_t px = bx0; px < bx1; px++, fx += dfx, u += pr.quad.du_dx) {
                                const float s = sample_atlas_bilinear(atlas, u, v);
                                if (s <= 0.002f) continue;
                                const float ptx = fast_min(fast_max(fx + off_part, -2.0f), faw + 1.0f);
                                const float pty = fast_min(fast_max(fy, -2.0f), fah + 1.0f);
                                const int32_t ix = fast_floor_i(ptx), iy = fast_floor_i(pty);
                                const float ffx = ptx - static_cast<float>(ix), ffy = pty - static_cast<float>(iy);
                                auto tap = [&](int32_t x, int32_t y, float w, float& ar, float& ag, float& ab, float& aa) __attribute__((always_inline)) {
                                    if (x < 0 || y < 0 || x >= aw || y >= ah) return;
                                    const uint8_t raw_b = adata[static_cast<size_t>(y) * pitch + static_cast<size_t>(x)];
                                    uint32_t idx = static_cast<uint32_t>(static_cast<float>(raw_b) * (7.96875f / 255.0f) + 0.5f);
                                    if (idx > 1u) idx += shift_hi;
                                    if (idx > 15u) idx = 15u;
                                    ar += pal_r[idx] * w; ag += pal_g[idx] * w;
                                    ab += pal_b[idx] * w; aa += pal_a[idx] * w;
                                };
                                float pr_c = 0.f, pg_c = 0.f, pb_c = 0.f, pa_c = 0.f;
                                const float omx = 1.0f - ffx, omy = 1.0f - ffy;
                                tap(ix,     iy,     omx * omy, pr_c, pg_c, pb_c, pa_c);
                                tap(ix + 1, iy,     ffx * omy, pr_c, pg_c, pb_c, pa_c);
                                tap(ix,     iy + 1, omx * ffy, pr_c, pg_c, pb_c, pa_c);
                                tap(ix + 1, iy + 1, ffx * ffy, pr_c, pg_c, pb_c, pa_c);
                                const float r_c = pr_c + (hr - pr_c) * mix_t;
                                const float g_c = pg_c + (hg - pg_c) * mix_t;
                                const float b_c = pb_c + (hb - pb_c) * mix_t;
                                const float a_c = (pa_c + (1.0f - pa_c) * mix_t) * ca * cb.opacity;
                                const uint32_t sr = clamp_f_u8(r_c * s * a_c);
                                const uint32_t sg = clamp_f_u8(g_c * s * a_c);
                                const uint32_t sb = clamp_f_u8(b_c * s * a_c);
                                const uint32_t sa = clamp_f_u8(clamp01(clamp01(s * 8.0f) * a_c * p0));
                                if ((sr | sg | sb | sa) != 0u) {
                                    const uint32_t lx = static_cast<uint32_t>(px - x0);
                                    dst_row[lx] = blend_premul_over(dst_row[lx], sr, sg, sb, sa);
                                }
                            }
                        }
                        continue;
                    }

                    // General axis-aligned HUD quad (remaining shader_24 modes: 3D Beam, 3D depth-tested markers, SDF silhouette)
                    const uint32_t qgen_est = static_cast<uint32_t>(bx1 - bx0) * static_cast<uint32_t>(by1 - by0);
                    __atomic_fetch_add(&g_hud_stat_qgen_px, qgen_est, __ATOMIC_RELAXED);
                    __atomic_fetch_add(&g_hud_audit_mode_fb[classify_hud_mode(p2, p3)], qgen_est, __ATOMIC_RELAXED);
                    if (q0 > 0.0f) __atomic_fetch_add(&g_hud_audit_q_pos_px, qgen_est, __ATOMIC_RELAXED);
                    const float u_start = pr.quad.u0 + (static_cast<float>(bx0) + 0.5f - pr.quad.x0) * pr.quad.du_dx;
                    for (int32_t py = by0; py < by1; py++) {
                        const float cy = static_cast<float>(py) + 0.5f;
                        const float v = pr.quad.v0 + (cy - pr.quad.y0) * pr.quad.dv_dy;
                        uint32_t* const dst_row = buf.rgba + (static_cast<uint32_t>(py - y0) << kTileShift);
                        float u = u_start;
                        for (int32_t px = bx0; px < bx1; px++, u += pr.quad.du_dx) {
                            const float cx = static_cast<float>(px) + 0.5f;
                            float fr, fg, fb, fa;
                            eval_hud_pixel(cx, cy, u, v, p0, p1, p2, p3, cr, cg, cb_c, ca, q0, q1,
                                           cb, atlas, use_scene_depth, fr, fg, fb, fa);
                            const uint32_t sr = clamp_f_u8(fr);
                            const uint32_t sg = clamp_f_u8(fg);
                            const uint32_t sb = clamp_f_u8(fb);
                            const uint32_t sa = clamp_f_u8(fa);
                            if ((sr | sg | sb | sa) != 0u) {
                                const uint32_t lx = static_cast<uint32_t>(px - x0);
                                dst_row[lx] = blend_premul_over(dst_row[lx], sr, sg, sb, sa);
                            }
                        }
                    }
                } else {
                    __atomic_fetch_add(&g_hud_stat_tris, 1u, __ATOMIC_RELAXED);
                    // Arbitrary rotated / tilted / gradient HUD triangle — exact horizontal span solver +
                    // precomputed affine gradients + 4-wide SSE4.1 kernels for ALL hot VIronMan HUD modes!
                    if (cb.opacity <= 0.001f) continue;
                    const float tx0 = pr.tri.sx[0], ty0 = pr.tri.sy[0];
                    const float tx1 = pr.tri.sx[1], ty1 = pr.tri.sy[1];
                    const float tx2 = pr.tri.sx[2], ty2 = pr.tri.sy[2];
                    int32_t bx0, by0, bx1, by1;
                    if (!clip_bbox_inclusive(fast_min(tx0, fast_min(tx1, tx2)), fast_min(ty0, fast_min(ty1, ty2)),
                                             fast_max(tx0, fast_max(tx1, tx2)), fast_max(ty0, fast_max(ty1, ty2)),
                                             clip_x0, clip_y0, clip_x1, clip_y1,
                                             bx0, by0, bx1, by1)) continue;

                    const float area = (tx1 - tx0) * (ty2 - ty0) - (ty1 - ty0) * (tx2 - tx0);
                    if (area <= 1e-5f) continue;
                    const float inv_area = fast_rcp(area);

                    const HudVertex& hv0 = pkt.hud_verts[pr.tri.vidx[0]];
                    const HudVertex& hv1 = pkt.hud_verts[pr.tri.vidx[1]];
                    const HudVertex& hv2 = pkt.hud_verts[pr.tri.vidx[2]];

                    float c0r, c0g, c0b, c0a, c1r, c1g, c1b, c1a, c2r, c2g, c2b, c2a;
                    unpack_rgba8(hv0.col, c0r, c0g, c0b, c0a);
                    unpack_rgba8(hv1.col, c1r, c1g, c1b, c1a);
                    unpack_rgba8(hv2.col, c2r, c2g, c2b, c2a);
                    const bool same_col = (hv0.col == hv1.col && hv0.col == hv2.col);

                    const float a12 = ty1 - ty2, b12 = tx2 - tx1;
                    const float a20 = ty2 - ty0, b20 = tx0 - tx2;
                    const float a01 = ty0 - ty1, b01 = tx1 - tx0;
                    const float inv_a12 = (a12 != 0.0f) ? (1.0f / a12) : 0.0f;
                    const float inv_a20 = (a20 != 0.0f) ? (1.0f / a20) : 0.0f;
                    const float inv_a01 = (a01 != 0.0f) ? (1.0f / a01) : 0.0f;

                    const float bias0 = (ty2 < ty1 || (ty2 == ty1 && tx2 > tx1)) ? 0.0f : -1e-5f;
                    const float bias1 = (ty0 < ty2 || (ty0 == ty2 && tx0 > tx2)) ? 0.0f : -1e-5f;
                    const float bias2 = (ty1 < ty0 || (ty1 == ty0 && tx1 > tx0)) ? 0.0f : -1e-5f;

                    const float px_s = static_cast<float>(bx0) + 0.5f;
                    const float py_s = static_cast<float>(by0) + 0.5f;
                    const float w0_nb0 = b12 * (py_s - ty1) + a12 * (px_s - tx1);
                    const float w1_nb0 = b20 * (py_s - ty2) + a20 * (px_s - tx2);
                    float w0_row = w0_nb0 + bias0;
                    float w1_row = w1_nb0 + bias1;
                    float w2_row = b01 * (py_s - ty0) + a01 * (px_s - tx0) + bias2;

                    // Exact horizontal scanline span solver (bit-exact top-left convention, zero per-pixel edge tests!)
                    auto row_span = [&](float w0r, float w1r, float w2r, int32_t& rx0, int32_t& rx1) __attribute__((always_inline)) -> bool {
                        int32_t lx = bx0, rx = bx1;
                        const float max_d = static_cast<float>(bx1 - bx0);
                        auto clip_e = [&](float w, float a, float inv_a) __attribute__((always_inline)) -> bool {
                            if (a > 0.0f) {
                                if (w < 0.0f) {
                                    const float d = (-w) * inv_a;
                                    if (!(d <= max_d)) return false;
                                    int32_t sx = bx0 + fast_ceil_i(d) - 1;
                                    if (sx > lx) lx = sx;
                                }
                            } else if (a < 0.0f) {
                                if (w < 0.0f) return false;
                                const float d = (-w) * inv_a;
                                if (d < max_d) {
                                    int32_t ex = bx0 + fast_floor_i(d) + 2;
                                    if (ex < rx) rx = ex;
                                }
                            } else {
                                if (w < 0.0f) return false;
                            }
                            return lx < rx;
                        };
                        if (!clip_e(w0r, a12, inv_a12)) return false;
                        if (!clip_e(w1r, a20, inv_a20)) return false;
                        if (!clip_e(w2r, a01, inv_a01)) return false;
                        auto in_pt = [&](int32_t x) __attribute__((always_inline)) -> bool {
                            const float dx = static_cast<float>(x - bx0);
                            return (w0r + dx * a12) >= 0.0f &&
                                   (w1r + dx * a20) >= 0.0f &&
                                   (w2r + dx * a01) >= 0.0f;
                        };
                        while (lx < rx && !in_pt(lx)) lx++;
                        while (rx > lx && !in_pt(rx - 1)) rx--;
                        if (lx >= rx) return false;
                        rx0 = lx; rx1 = rx;
                        return true;
                    };

                    // Precomputed affine screen-space attribute gradients
                    const float l0_0 = w0_nb0 * inv_area;
                    const float l1_0 = w1_nb0 * inv_area;
                    const float l2_0 = 1.0f - l0_0 - l1_0;
                    const float dl0_dx = a12 * inv_area, dl1_dx = a20 * inv_area;
                    const float dl0_dy = b12 * inv_area, dl1_dy = b20 * inv_area;

                    auto attr_grad = [&](float f0, float f1, float f2, float& base, float& dx, float& dy) __attribute__((always_inline)) {
                        base = l0_0 * f0 + l1_0 * f1 + l2_0 * f2;
                        dx = (f0 - f2) * dl0_dx + (f1 - f2) * dl1_dx;
                        dy = (f0 - f2) * dl0_dy + (f1 - f2) * dl1_dy;
                    };

                    const bool same_p23 = (hv0.p[2] == hv1.p[2] && hv0.p[2] == hv2.p[2] &&
                                           hv0.p[3] == hv1.p[3] && hv0.p[3] == hv2.p[3]);
                    const bool same_p01 = (hv0.p[0] == hv1.p[0] && hv0.p[0] == hv2.p[0] &&
                                           hv0.p[1] == hv1.p[1] && hv0.p[1] == hv2.p[1]);
                    const float tp0 = hv0.p[0], tp1 = hv0.p[1], tp2 = hv0.p[2], tp3 = hv0.p[3];
                    const bool t_has_q = (hv0.q[0] > 0.0f || hv1.q[0] > 0.0f || hv2.q[0] > 0.0f);
                    if (t_has_q) __atomic_fetch_add(&g_hud_audit_q_pos_prims, 1u, __ATOMIC_RELAXED);
                    const bool t_fast_ok = !(use_scene_depth && t_has_q);

                    const __m128 vzero = _mm_setzero_ps();
                    const __m128 vone  = _mm_set1_ps(1.0f);
                    const __m128 vstep = _mm_setr_ps(0.0f, 1.0f, 2.0f, 3.0f);

                    // 1. Fast Mode 6 (Flat Solid — uniform OR per-vertex gradient — 4-wide SSE4.1, never silhouette!)
                    if (t_fast_ok && same_p23 && tp3 > 1.5f && tp3 < 2.5f && hv0.p[0] == hv1.p[0] && hv0.p[0] == hv2.p[0]) {
                        if (same_col) {
                            const uint32_t sr = clamp_f_u8(c0r * c0a * cb.opacity);
                            const uint32_t sg = clamp_f_u8(c0g * c0a * cb.opacity);
                            const uint32_t sb = clamp_f_u8(c0b * c0a * cb.opacity);
                            const uint32_t sa = clamp_f_u8(clamp01(c0a * tp0 * cb.opacity));
                            if ((sr | sg | sb | sa) == 0u) continue;
                            for (int32_t py = by0; py < by1; py++, w0_row += b12, w1_row += b20, w2_row += b01) {
                                int32_t rx0, rx1;
                                if (!row_span(w0_row, w1_row, w2_row, rx0, rx1)) continue;
                                uint32_t* const dst_row = buf.rgba + (static_cast<uint32_t>(py - y0) << kTileShift);
                                int32_t px = rx0;
                                for (; px + 4 <= rx1; px += 4) {
                                    blend_premul_over_4_const(dst_row + static_cast<uint32_t>(px - x0), sr, sg, sb, sa);
                                }
                                for (; px < rx1; px++) {
                                    const uint32_t lx = static_cast<uint32_t>(px - x0);
                                    dst_row[lx] = blend_premul_over(dst_row[lx], sr, sg, sb, sa);
                                }
                            }
                        } else {
                            float r_row, dr_dx, dr_dy, g_row, dg_dx, dg_dy, b_row, db_dx, db_dy, a_row, da_dx, da_dy;
                            attr_grad(c0r, c1r, c2r, r_row, dr_dx, dr_dy);
                            attr_grad(c0g, c1g, c2g, g_row, dg_dx, dg_dy);
                            attr_grad(c0b, c1b, c2b, b_row, db_dx, db_dy);
                            attr_grad(c0a, c1a, c2a, a_row, da_dx, da_dy);
                            const __m128 vop = _mm_set1_ps(cb.opacity);
                            const __m128 vtp0 = _mm_set1_ps(tp0);
                            const __m128 vth = _mm_set1_ps(0.0019f);
                            const __m128 vdr4 = _mm_set1_ps(dr_dx * 4.0f), vdg4 = _mm_set1_ps(dg_dx * 4.0f);
                            const __m128 vdb4 = _mm_set1_ps(db_dx * 4.0f), vda4 = _mm_set1_ps(da_dx * 4.0f);
                            for (int32_t py = by0; py < by1; py++, w0_row += b12, w1_row += b20, w2_row += b01,
                                 r_row += dr_dy, g_row += dg_dy, b_row += db_dy, a_row += da_dy) {
                                int32_t rx0, rx1;
                                if (!row_span(w0_row, w1_row, w2_row, rx0, rx1)) continue;
                                uint32_t* const dst_row = buf.rgba + (static_cast<uint32_t>(py - y0) << kTileShift);
                                const float off = static_cast<float>(rx0 - bx0);
                                float cr = r_row + off * dr_dx, cg = g_row + off * dg_dx;
                                float cb_c = b_row + off * db_dx, ca = a_row + off * da_dx;
                                int32_t px = rx0;
                                if (px + 4 <= rx1) {
                                    __m128 vr = _mm_add_ps(_mm_set1_ps(cr), _mm_mul_ps(_mm_set1_ps(dr_dx), vstep));
                                    __m128 vg = _mm_add_ps(_mm_set1_ps(cg), _mm_mul_ps(_mm_set1_ps(dg_dx), vstep));
                                    __m128 vb = _mm_add_ps(_mm_set1_ps(cb_c), _mm_mul_ps(_mm_set1_ps(db_dx), vstep));
                                    __m128 va = _mm_add_ps(_mm_set1_ps(ca), _mm_mul_ps(_mm_set1_ps(da_dx), vstep));
                                    for (; px + 4 <= rx1; px += 4, cr += dr_dx * 4.f, cg += dg_dx * 4.f, cb_c += db_dx * 4.f, ca += da_dx * 4.f,
                                         vr = _mm_add_ps(vr, vdr4), vg = _mm_add_ps(vg, vdg4), vb = _mm_add_ps(vb, vdb4), va = _mm_add_ps(va, vda4)) {
                                        const __m128 vka = _mm_mul_ps(va, vop);
                                        if (_mm_movemask_ps(_mm_cmpgt_ps(vka, vth)) == 0) continue;
                                        blend_premul_over_4_var(dst_row + static_cast<uint32_t>(px - x0),
                                                                clamp_f_u8_4(_mm_mul_ps(vr, vka)),
                                                                clamp_f_u8_4(_mm_mul_ps(vg, vka)),
                                                                clamp_f_u8_4(_mm_mul_ps(vb, vka)),
                                                                clamp_f_u8_4(_mm_mul_ps(vka, vtp0)));
                                    }
                                }
                                for (; px < rx1; px++, cr += dr_dx, cg += dg_dx, cb_c += db_dx, ca += da_dx) {
                                    const float k_a = ca * cb.opacity;
                                    if (k_a <= 0.0019f) continue;
                                    const uint32_t sr = clamp_f_u8(cr * k_a);
                                    const uint32_t sg = clamp_f_u8(cg * k_a);
                                    const uint32_t sb = clamp_f_u8(cb_c * k_a);
                                    const uint32_t sa = clamp_f_u8(clamp01(k_a * tp0));
                                    if ((sr | sg | sb | sa) != 0u) {
                                        const uint32_t lx = static_cast<uint32_t>(px - x0);
                                        dst_row[lx] = blend_premul_over(dst_row[lx], sr, sg, sb, sa);
                                    }
                                }
                            }
                        }
                        continue;
                    }

                    // 2. Fast Mode 3 (Crisp Bitmap Glyph — tilted F.R.I.D.A.Y. / compass / speed / alt text!)
                    if (t_fast_ok && same_p23 && tp2 <= 0.5f && tp3 < -0.5f && hv0.p[0] == hv1.p[0] && hv0.p[0] == hv2.p[0]) {
                        if (!atlas || !atlas->data || atlas->width == 0 || atlas->height == 0) continue;
                        const int32_t aw = static_cast<int32_t>(atlas->width);
                        const int32_t ah = static_cast<int32_t>(atlas->height);
                        const uint32_t pitch = atlas->row_pitch;
                        const uint8_t* const adata = atlas->data;
                        const float faw = static_cast<float>(aw), fah = static_cast<float>(ah);
                        float u_row, du_dx, du_dy, v_row, dv_dx, dv_dy;
                        attr_grad(hv0.uv[0], hv1.uv[0], hv2.uv[0], u_row, du_dx, du_dy);
                        attr_grad(hv0.uv[1], hv1.uv[1], hv2.uv[1], v_row, dv_dx, dv_dy);
                        const float dfx_dx = du_dx * faw, dfx_dy = du_dy * faw;
                        const float dfy_dx = dv_dx * fah, dfy_dy = dv_dy * fah;
                        float fx_row = u_row * faw - 0.5f, fy_row = v_row * fah - 0.5f;
                        const float u_min = fast_min(hv0.uv[0], fast_min(hv1.uv[0], hv2.uv[0])) * faw - 0.5f;
                        const float u_max = fast_max(hv0.uv[0], fast_max(hv1.uv[0], hv2.uv[0])) * faw - 0.5f;
                        const float v_min = fast_min(hv0.uv[1], fast_min(hv1.uv[1], hv2.uv[1])) * fah - 0.5f;
                        const float v_max = fast_max(hv0.uv[1], fast_max(hv1.uv[1], hv2.uv[1])) * fah - 0.5f;
                        const bool interior_uv = is_finite_f(u_min) && is_finite_f(u_max) &&
                                                 is_finite_f(v_min) && is_finite_f(v_max) &&
                                                 u_min >= 0.0f && u_max < static_cast<float>(aw - 1) &&
                                                 v_min >= 0.0f && v_max < static_cast<float>(ah - 1);
                        if (same_col) {
                            const float k_r = c0r * c0a * cb.opacity;
                            const float k_g = c0g * c0a * cb.opacity;
                            const float k_b = c0b * c0a * cb.opacity;
                            const float k_a = c0a * tp0 * cb.opacity;
                            if (c0a * cb.opacity <= 0.002f) continue;
                            for (int32_t py = by0; py < by1; py++, w0_row += b12, w1_row += b20, w2_row += b01,
                                 fx_row += dfx_dy, fy_row += dfy_dy) {
                                int32_t rx0, rx1;
                                if (!row_span(w0_row, w1_row, w2_row, rx0, rx1)) continue;
                                uint32_t* const dst_row = buf.rgba + (static_cast<uint32_t>(py - y0) << kTileShift);
                                const float off = static_cast<float>(rx0 - bx0);
                                float fx = fx_row + off * dfx_dx;
                                float fy = fy_row + off * dfy_dx;
                                if (interior_uv) {
                                    for (int32_t px = rx0; px < rx1; px++, fx += dfx_dx, fy += dfy_dx) {
                                        const int32_t ix = fast_floor_i(fx);
                                        const int32_t iy = fast_floor_i(fy);
                                        const uint8_t* const r0 = adata + static_cast<size_t>(iy) * pitch + ix;
                                        const uint8_t* const r1 = r0 + pitch;
                                        const uint32_t t00 = r0[0], t10 = r0[1], t01 = r1[0], t11 = r1[1];
                                        if ((t00 | t10 | t01 | t11) == 0u) continue;
                                        const float tx_f = fx - static_cast<float>(ix);
                                        const float ty_f = fy - static_cast<float>(iy);
                                        const float top = static_cast<float>(t00) + static_cast<float>(static_cast<int32_t>(t10) - static_cast<int32_t>(t00)) * tx_f;
                                        const float bot = static_cast<float>(t01) + static_cast<float>(static_cast<int32_t>(t11) - static_cast<int32_t>(t01)) * tx_f;
                                        const float s = (top + (bot - top) * ty_f) * (1.0f / 255.0f);
                                        if (s <= 0.002f) continue;
                                        const uint32_t sr = clamp_f_u8(k_r * s);
                                        const uint32_t sg = clamp_f_u8(k_g * s);
                                        const uint32_t sb = clamp_f_u8(k_b * s);
                                        const uint32_t sa = clamp_f_u8(clamp01(clamp01(s * 8.0f) * k_a));
                                        if ((sr | sg | sb | sa) != 0u) {
                                            const uint32_t lx = static_cast<uint32_t>(px - x0);
                                            dst_row[lx] = blend_premul_over(dst_row[lx], sr, sg, sb, sa);
                                        }
                                    }
                                } else {
                                    for (int32_t px = rx0; px < rx1; px++, fx += dfx_dx, fy += dfy_dx) {
                                        const float s = sample_atlas_bilinear(atlas, (fx + 0.5f) / faw, (fy + 0.5f) / fah);
                                        if (s <= 0.002f) continue;
                                        const uint32_t sr = clamp_f_u8(k_r * s);
                                        const uint32_t sg = clamp_f_u8(k_g * s);
                                        const uint32_t sb = clamp_f_u8(k_b * s);
                                        const uint32_t sa = clamp_f_u8(clamp01(clamp01(s * 8.0f) * k_a));
                                        if ((sr | sg | sb | sa) != 0u) {
                                            const uint32_t lx = static_cast<uint32_t>(px - x0);
                                            dst_row[lx] = blend_premul_over(dst_row[lx], sr, sg, sb, sa);
                                        }
                                    }
                                }
                            }
                            continue;
                        } else {
                            // Gradient-colored tilted crisp glyph (!same_col)
                            if (fast_max(c0a, fast_max(c1a, c2a)) * cb.opacity <= 0.002f) continue;
                            float r_row, dr_dx, dr_dy, g_row, dg_dx, dg_dy, b_row, db_dx, db_dy, a_row, da_dx, da_dy;
                            attr_grad(c0r, c1r, c2r, r_row, dr_dx, dr_dy);
                            attr_grad(c0g, c1g, c2g, g_row, dg_dx, dg_dy);
                            attr_grad(c0b, c1b, c2b, b_row, db_dx, db_dy);
                            attr_grad(c0a, c1a, c2a, a_row, da_dx, da_dy);
                            for (int32_t py = by0; py < by1; py++, w0_row += b12, w1_row += b20, w2_row += b01,
                                 fx_row += dfx_dy, fy_row += dfy_dy,
                                 r_row += dr_dy, g_row += dg_dy, b_row += db_dy, a_row += da_dy) {
                                int32_t rx0, rx1;
                                if (!row_span(w0_row, w1_row, w2_row, rx0, rx1)) continue;
                                uint32_t* const dst_row = buf.rgba + (static_cast<uint32_t>(py - y0) << kTileShift);
                                const float off = static_cast<float>(rx0 - bx0);
                                float fx = fx_row + off * dfx_dx, fy = fy_row + off * dfy_dx;
                                float cr = r_row + off * dr_dx, cg = g_row + off * dg_dx;
                                float cb_c = b_row + off * db_dx, ca = a_row + off * da_dx;
                                for (int32_t px = rx0; px < rx1; px++, fx += dfx_dx, fy += dfy_dx,
                                     cr += dr_dx, cg += dg_dx, cb_c += db_dx, ca += da_dx) {
                                    float s;
                                    if (interior_uv) {
                                        const int32_t ix = fast_floor_i(fx), iy = fast_floor_i(fy);
                                        const uint8_t* const r0 = adata + static_cast<size_t>(iy) * pitch + ix;
                                        const uint8_t* const r1 = r0 + pitch;
                                        const uint32_t t00 = r0[0], t10 = r0[1], t01 = r1[0], t11 = r1[1];
                                        if ((t00 | t10 | t01 | t11) == 0u) continue;
                                        const float tx_f = fx - static_cast<float>(ix), ty_f = fy - static_cast<float>(iy);
                                        const float top = static_cast<float>(t00) + static_cast<float>(static_cast<int32_t>(t10) - static_cast<int32_t>(t00)) * tx_f;
                                        const float bot = static_cast<float>(t01) + static_cast<float>(static_cast<int32_t>(t11) - static_cast<int32_t>(t01)) * tx_f;
                                        s = (top + (bot - top) * ty_f) * (1.0f / 255.0f);
                                    } else {
                                        s = sample_atlas_bilinear(atlas, (fx + 0.5f) / faw, (fy + 0.5f) / fah);
                                    }
                                    if (s <= 0.002f) continue;
                                    const float k_a = ca * cb.opacity;
                                    const uint32_t sr = clamp_f_u8(cr * k_a * s);
                                    const uint32_t sg = clamp_f_u8(cg * k_a * s);
                                    const uint32_t sb = clamp_f_u8(cb_c * k_a * s);
                                    const uint32_t sa = clamp_f_u8(clamp01(clamp01(s * 8.0f) * k_a * tp0));
                                    if ((sr | sg | sb | sa) != 0u) {
                                        const uint32_t lx = static_cast<uint32_t>(px - x0);
                                        dst_row[lx] = blend_premul_over(dst_row[lx], sr, sg, sb, sa);
                                    }
                                }
                            }
                            continue;
                        }
                    }

                    // 3. Fast Mode 5 (SDF Glyph — tilted HUD headers/numbers, uniform OR gradient color!)
                    if (t_fast_ok && same_p23 && same_p01 && tp2 <= 0.5f && tp3 >= 0.5f && tp3 < 1.5f) {
                        if (!atlas || !atlas->data || atlas->width == 0 || atlas->height == 0) continue;
                        if (fast_max(c0a, fast_max(c1a, c2a)) * cb.opacity <= 0.002f) continue;
                        const int32_t aw = static_cast<int32_t>(atlas->width);
                        const int32_t ah = static_cast<int32_t>(atlas->height);
                        const uint32_t pitch = atlas->row_pitch;
                        const uint8_t* const adata = atlas->data;
                        const float faw = static_cast<float>(aw), fah = static_cast<float>(ah);
                        const float inv_p1 = (tp1 > 0.0f) ? fast_rcp(tp1) : 0.0f;
                        const float p0_16 = tp0 * 16.0f;
                        const bool empty_visible = (tp1 > 0.0f && (0.5f * p0_16) < tp1) || (0.5f * p0_16 < 0.55f);
                        float u_row, du_dx, du_dy, v_row, dv_dx, dv_dy;
                        attr_grad(hv0.uv[0], hv1.uv[0], hv2.uv[0], u_row, du_dx, du_dy);
                        attr_grad(hv0.uv[1], hv1.uv[1], hv2.uv[1], v_row, dv_dx, dv_dy);
                        float r_row = c0r, dr_dx = 0.f, dr_dy = 0.f;
                        float g_row = c0g, dg_dx = 0.f, dg_dy = 0.f;
                        float b_row = c0b, db_dx = 0.f, db_dy = 0.f;
                        float a_row = c0a, da_dx = 0.f, da_dy = 0.f;
                        if (!same_col) {
                            attr_grad(c0r, c1r, c2r, r_row, dr_dx, dr_dy);
                            attr_grad(c0g, c1g, c2g, g_row, dg_dx, dg_dy);
                            attr_grad(c0b, c1b, c2b, b_row, db_dx, db_dy);
                            attr_grad(c0a, c1a, c2a, a_row, da_dx, da_dy);
                        }
                        const float dfx_dx = du_dx * faw, dfx_dy = du_dy * faw;
                        const float dfy_dx = dv_dx * fah, dfy_dy = dv_dy * fah;
                        float fx_row = u_row * faw - 0.5f, fy_row = v_row * fah - 0.5f;
                        const float u_min = fast_min(hv0.uv[0], fast_min(hv1.uv[0], hv2.uv[0])) * faw - 0.5f;
                        const float u_max = fast_max(hv0.uv[0], fast_max(hv1.uv[0], hv2.uv[0])) * faw - 0.5f;
                        const float v_min = fast_min(hv0.uv[1], fast_min(hv1.uv[1], hv2.uv[1])) * fah - 0.5f;
                        const float v_max = fast_max(hv0.uv[1], fast_max(hv1.uv[1], hv2.uv[1])) * fah - 0.5f;
                        const bool interior_uv = is_finite_f(u_min) && is_finite_f(u_max) &&
                                                 is_finite_f(v_min) && is_finite_f(v_max) &&
                                                 u_min >= 0.0f && u_max < static_cast<float>(aw - 1) &&
                                                 v_min >= 0.0f && v_max < static_cast<float>(ah - 1);
                        for (int32_t py = by0; py < by1; py++, w0_row += b12, w1_row += b20, w2_row += b01,
                             fx_row += dfx_dy, fy_row += dfy_dy,
                             r_row += dr_dy, g_row += dg_dy, b_row += db_dy, a_row += da_dy) {
                            int32_t rx0, rx1;
                            if (!row_span(w0_row, w1_row, w2_row, rx0, rx1)) continue;
                            const float cy = static_cast<float>(py) + 0.5f;
                            const float op_scan = cb.opacity * (fast_cosf(cy * 2.0944f) * 0.05f + 0.95f);
                            uint32_t* const dst_row = buf.rgba + (static_cast<uint32_t>(py - y0) << kTileShift);
                            const float off = static_cast<float>(rx0 - bx0);
                            float fx = fx_row + off * dfx_dx, fy = fy_row + off * dfy_dx;
                            float cr = r_row + off * dr_dx, cg = g_row + off * dg_dx;
                            float cb_c = b_row + off * db_dx, ca = a_row + off * da_dx;
                            for (int32_t px = rx0; px < rx1; px++, fx += dfx_dx, fy += dfy_dx,
                                 cr += dr_dx, cg += dg_dx, cb_c += db_dx, ca += da_dx) {
                                float s;
                                if (interior_uv) {
                                    const int32_t ix = fast_floor_i(fx);
                                    const int32_t iy = fast_floor_i(fy);
                                    const uint8_t* const r0 = adata + static_cast<size_t>(iy) * pitch + ix;
                                    const uint8_t* const r1 = r0 + pitch;
                                    const uint32_t t00 = r0[0], t10 = r0[1], t01 = r1[0], t11 = r1[1];
                                    if (!empty_visible && (t00 | t10 | t01 | t11) == 0u) continue;
                                    const float tx_f = fx - static_cast<float>(ix);
                                    const float ty_f = fy - static_cast<float>(iy);
                                    const float top = static_cast<float>(t00) + static_cast<float>(static_cast<int32_t>(t10) - static_cast<int32_t>(t00)) * tx_f;
                                    const float bot = static_cast<float>(t01) + static_cast<float>(static_cast<int32_t>(t11) - static_cast<int32_t>(t01)) * tx_f;
                                    s = (top + (bot - top) * ty_f) * (1.0f / 255.0f);
                                } else {
                                    s = sample_atlas_bilinear(atlas, (fx + 0.5f) / faw, (fy + 0.5f) / fah);
                                    if (!empty_visible && s <= 0.001f) continue;
                                }
                                const float d16 = (0.5f - s) * p0_16;
                                const float core = clamp01(0.55f - d16);
                                const float glow = (tp1 > 0.0f) ? clamp01(1.0f - (d16 > 0.0f ? d16 : 0.0f) * inv_p1) : 0.0f;
                                if (core <= 0.0f && glow <= 0.0f) continue;
                                const float g2 = glow * glow;
                                const float core_hi = core * 0.22f;
                                const float r = ca * ((cr + (1.0f - cr) * core_hi) * core + cr * g2 * 0.42f) * op_scan;
                                const float g = ca * ((cg + (1.0f - cg) * core_hi) * core + cg * g2 * 0.42f) * op_scan;
                                const float b = ca * ((cb_c + (1.0f - cb_c) * core_hi) * core + cb_c * g2 * 0.42f) * op_scan;
                                const float a = clamp01(ca * (core * 0.92f + g2 * 0.45f) * cb.opacity);
                                const uint32_t sr = clamp_f_u8(r);
                                const uint32_t sg = clamp_f_u8(g);
                                const uint32_t sb = clamp_f_u8(b);
                                const uint32_t sa = clamp_f_u8(a);
                                if ((sr | sg | sb | sa) != 0u) {
                                    const uint32_t lx = static_cast<uint32_t>(px - x0);
                                    dst_row[lx] = blend_premul_over(dst_row[lx], sr, sg, sb, sa);
                                }
                            }
                        }
                        continue;
                    }

                    // 4. Fast Mode 8 (Quadratic Falloff Glow, 3.5 < P.w <= 4.5, never silhouette — 4-wide SSE4.1!)
                    if (t_fast_ok && same_p23 && tp3 > 3.5f && tp3 <= 4.5f) {
                        const float max_ca = fast_max(c0a, fast_max(c1a, c2a)) * cb.opacity;
                        const float max_r = quad_glow_max_r(max_ca);
                        if (max_r <= 0.0f) continue;
                        const float max_r2 = max_r * max_r;
                        float u_row, du_dx, du_dy, v_row, dv_dx, dv_dy;
                        attr_grad(hv0.uv[0], hv1.uv[0], hv2.uv[0], u_row, du_dx, du_dy);
                        attr_grad(hv0.uv[1], hv1.uv[1], hv2.uv[1], v_row, dv_dx, dv_dy);
                        float r_row = c0r, dr_dx = 0.f, dr_dy = 0.f;
                        float g_row = c0g, dg_dx = 0.f, dg_dy = 0.f;
                        float b_row = c0b, db_dx = 0.f, db_dy = 0.f;
                        float a_row = c0a, da_dx = 0.f, da_dy = 0.f;
                        if (!same_col) {
                            attr_grad(c0r, c1r, c2r, r_row, dr_dx, dr_dy);
                            attr_grad(c0g, c1g, c2g, g_row, dg_dx, dg_dy);
                            attr_grad(c0b, c1b, c2b, b_row, db_dx, db_dy);
                            attr_grad(c0a, c1a, c2a, a_row, da_dx, da_dy);
                        }
                        const __m128 vmax_r2 = _mm_set1_ps(max_r2);
                        const __m128 vop = _mm_set1_ps(cb.opacity);
                        const __m128 vdu = _mm_set1_ps(du_dx), vdv = _mm_set1_ps(dv_dx);
                        const __m128 vdu4 = _mm_set1_ps(du_dx * 4.0f), vdv4 = _mm_set1_ps(dv_dx * 4.0f);
                        const __m128 vdr4 = _mm_set1_ps(dr_dx * 4.0f), vdg4 = _mm_set1_ps(dg_dx * 4.0f);
                        const __m128 vdb4 = _mm_set1_ps(db_dx * 4.0f), vda4 = _mm_set1_ps(da_dx * 4.0f);
                        for (int32_t py = by0; py < by1; py++, w0_row += b12, w1_row += b20, w2_row += b01,
                             u_row += du_dy, v_row += dv_dy, r_row += dr_dy, g_row += dg_dy, b_row += db_dy, a_row += da_dy) {
                            int32_t rx0, rx1;
                            if (!row_span(w0_row, w1_row, w2_row, rx0, rx1)) continue;
                            uint32_t* const dst_row = buf.rgba + (static_cast<uint32_t>(py - y0) << kTileShift);
                            const float off = static_cast<float>(rx0 - bx0);
                            float u = u_row + off * du_dx, v = v_row + off * dv_dx;
                            float cr = r_row + off * dr_dx, cg = g_row + off * dg_dx;
                            float cb_c = b_row + off * db_dx, ca = a_row + off * da_dx;
                            int32_t px = rx0;
                            if (px + 4 <= rx1) {
                                __m128 vu = _mm_add_ps(_mm_set1_ps(u), _mm_mul_ps(vdu, vstep));
                                __m128 vv = _mm_add_ps(_mm_set1_ps(v), _mm_mul_ps(vdv, vstep));
                                __m128 vr = same_col ? _mm_set1_ps(c0r) : _mm_add_ps(_mm_set1_ps(cr), _mm_mul_ps(_mm_set1_ps(dr_dx), vstep));
                                __m128 vg = same_col ? _mm_set1_ps(c0g) : _mm_add_ps(_mm_set1_ps(cg), _mm_mul_ps(_mm_set1_ps(dg_dx), vstep));
                                __m128 vb = same_col ? _mm_set1_ps(c0b) : _mm_add_ps(_mm_set1_ps(cb_c), _mm_mul_ps(_mm_set1_ps(db_dx), vstep));
                                __m128 va = same_col ? _mm_set1_ps(c0a) : _mm_add_ps(_mm_set1_ps(ca), _mm_mul_ps(_mm_set1_ps(da_dx), vstep));
                                for (; px + 4 <= rx1; px += 4, u += du_dx * 4.f, v += dv_dx * 4.f,
                                     vu = _mm_add_ps(vu, vdu4), vv = _mm_add_ps(vv, vdv4)) {
                                    const __m128 r2 = _mm_add_ps(_mm_mul_ps(vu, vu), _mm_mul_ps(vv, vv));
                                    if (_mm_movemask_ps(_mm_cmplt_ps(r2, vmax_r2)) != 0) {
                                        const __m128 gf = _mm_max_ps(_mm_sub_ps(vone, r2), vzero);
                                        const __m128 vka = _mm_mul_ps(_mm_mul_ps(va, vop), _mm_mul_ps(gf, gf));
                                        blend_premul_over_4_var(dst_row + static_cast<uint32_t>(px - x0),
                                                                clamp_f_u8_4(_mm_mul_ps(vr, vka)),
                                                                clamp_f_u8_4(_mm_mul_ps(vg, vka)),
                                                                clamp_f_u8_4(_mm_mul_ps(vb, vka)),
                                                                clamp_f_u8_4(vka));
                                    }
                                    if (!same_col) {
                                        cr += dr_dx * 4.f; cg += dg_dx * 4.f; cb_c += db_dx * 4.f; ca += da_dx * 4.f;
                                        vr = _mm_add_ps(vr, vdr4); vg = _mm_add_ps(vg, vdg4);
                                        vb = _mm_add_ps(vb, vdb4); va = _mm_add_ps(va, vda4);
                                    }
                                }
                            }
                            for (; px < rx1; px++, u += du_dx, v += dv_dx, cr += dr_dx, cg += dg_dx, cb_c += db_dx, ca += da_dx) {
                                const float r2 = u * u + v * v;
                                if (r2 >= max_r2) continue;
                                const float gf = 1.0f - r2;
                                const float a = ca * cb.opacity * gf * gf;
                                if (a <= 0.0019f) continue;
                                const uint32_t sr = clamp_f_u8(cr * a);
                                const uint32_t sg = clamp_f_u8(cg * a);
                                const uint32_t sb = clamp_f_u8(cb_c * a);
                                const uint32_t sa = clamp_f_u8(clamp01(a));
                                if ((sr | sg | sb | sa) != 0u) {
                                    const uint32_t lx = static_cast<uint32_t>(px - x0);
                                    dst_row[lx] = blend_premul_over(dst_row[lx], sr, sg, sb, sa);
                                }
                            }
                        }
                        continue;
                    }

                    // 5. Fast Mode 4 (SDF Rounded Rect / Line, -0.5 <= P.w < 0.5 — P.z is line length in px! 4-wide SSE4.1!)
                    if (t_fast_ok && same_p23 && same_p01 && tp3 >= -0.5f && tp3 < 0.5f) {
                        const float inv_p1 = (tp1 > 0.0f) ? fast_rcp(tp1) : 0.0f;
                        const float max_d = fast_max(0.5f, tp1);
                        float u_row, du_dx, du_dy, v_row, dv_dx, dv_dy;
                        attr_grad(hv0.uv[0], hv1.uv[0], hv2.uv[0], u_row, du_dx, du_dy);
                        attr_grad(hv0.uv[1], hv1.uv[1], hv2.uv[1], v_row, dv_dx, dv_dy);
                        float r_row = c0r, dr_dx = 0.f, dr_dy = 0.f;
                        float g_row = c0g, dg_dx = 0.f, dg_dy = 0.f;
                        float b_row = c0b, db_dx = 0.f, db_dy = 0.f;
                        float a_row = c0a, da_dx = 0.f, da_dy = 0.f;
                        if (!same_col) {
                            attr_grad(c0r, c1r, c2r, r_row, dr_dx, dr_dy);
                            attr_grad(c0g, c1g, c2g, g_row, dg_dx, dg_dy);
                            attr_grad(c0b, c1b, c2b, b_row, db_dx, db_dy);
                            attr_grad(c0a, c1a, c2a, a_row, da_dx, da_dy);
                        }
                        const __m128 vabs_m = _mm_set1_ps(-0.0f);
                        const __m128 vp0 = _mm_set1_ps(tp0);
                        const __m128 vp2 = _mm_set1_ps(tp2);
                        const __m128 vinv_p1 = _mm_set1_ps(inv_p1);
                        const __m128 vmax_d = _mm_set1_ps(max_d);
                        const __m128 vhalf = _mm_set1_ps(0.5f);
                        const __m128 vneg_half = _mm_set1_ps(-0.5f);
                        const __m128 vop = _mm_set1_ps(cb.opacity);
                        const __m128 vdu = _mm_set1_ps(du_dx), vdv = _mm_set1_ps(dv_dx);
                        const __m128 vdu4 = _mm_set1_ps(du_dx * 4.0f), vdv4 = _mm_set1_ps(dv_dx * 4.0f);
                        const __m128 vdr4 = _mm_set1_ps(dr_dx * 4.0f), vdg4 = _mm_set1_ps(dg_dx * 4.0f);
                        const __m128 vdb4 = _mm_set1_ps(db_dx * 4.0f), vda4 = _mm_set1_ps(da_dx * 4.0f);
                        const bool has_glow = (tp1 > 0.0f);
                        const float inner_g2 = has_glow ? 1.0f : 0.0f;
                        const float inner_r_base = same_col ? c0a * ((c0r + (1.0f - c0r) * 0.22f) + c0r * inner_g2 * 0.42f) * cb.opacity : 0.0f;
                        const float inner_g_base = same_col ? c0a * ((c0g + (1.0f - c0g) * 0.22f) + c0g * inner_g2 * 0.42f) * cb.opacity : 0.0f;
                        const float inner_b_base = same_col ? c0a * ((c0b + (1.0f - c0b) * 0.22f) + c0b * inner_g2 * 0.42f) * cb.opacity : 0.0f;
                        const uint32_t inner_sa = same_col ? clamp_f_u8(clamp01(c0a * (0.92f + inner_g2 * 0.45f) * cb.opacity)) : 0u;

                        for (int32_t py = by0; py < by1; py++, w0_row += b12, w1_row += b20, w2_row += b01,
                             u_row += du_dy, v_row += dv_dy, r_row += dr_dy, g_row += dg_dy, b_row += db_dy, a_row += da_dy) {
                            int32_t rx0, rx1;
                            if (!row_span(w0_row, w1_row, w2_row, rx0, rx1)) continue;
                            const float cy = static_cast<float>(py) + 0.5f;
                            const float scan = fast_cosf(cy * 2.0944f) * 0.05f + 0.95f;
                            const float op_scan = cb.opacity * scan;
                            const __m128 vop_scan = _mm_set1_ps(op_scan);
                            const uint32_t inner_sr = same_col ? clamp_f_u8(inner_r_base * scan) : 0u;
                            const uint32_t inner_sg = same_col ? clamp_f_u8(inner_g_base * scan) : 0u;
                            const uint32_t inner_sb = same_col ? clamp_f_u8(inner_b_base * scan) : 0u;
                            uint32_t* const dst_row = buf.rgba + (static_cast<uint32_t>(py - y0) << kTileShift);
                            const float off = static_cast<float>(rx0 - bx0);
                            float u = u_row + off * du_dx, v = v_row + off * dv_dx;
                            float cr = r_row + off * dr_dx, cg = g_row + off * dg_dx;
                            float cb_c = b_row + off * db_dx, ca = a_row + off * da_dx;
                            int32_t px = rx0;
                            if (px + 4 <= rx1) {
                                __m128 vu = _mm_add_ps(_mm_set1_ps(u), _mm_mul_ps(vdu, vstep));
                                __m128 vv = _mm_add_ps(_mm_set1_ps(v), _mm_mul_ps(vdv, vstep));
                                __m128 vr = same_col ? _mm_set1_ps(c0r) : _mm_add_ps(_mm_set1_ps(cr), _mm_mul_ps(_mm_set1_ps(dr_dx), vstep));
                                __m128 vg = same_col ? _mm_set1_ps(c0g) : _mm_add_ps(_mm_set1_ps(cg), _mm_mul_ps(_mm_set1_ps(dg_dx), vstep));
                                __m128 vb = same_col ? _mm_set1_ps(c0b) : _mm_add_ps(_mm_set1_ps(cb_c), _mm_mul_ps(_mm_set1_ps(db_dx), vstep));
                                __m128 va = same_col ? _mm_set1_ps(c0a) : _mm_add_ps(_mm_set1_ps(ca), _mm_mul_ps(_mm_set1_ps(da_dx), vstep));
                                for (; px + 4 <= rx1; px += 4, u += du_dx * 4.f, v += dv_dx * 4.f,
                                     vu = _mm_add_ps(vu, vdu4), vv = _mm_add_ps(vv, vdv4)) {
                                    const __m128 vdx = _mm_sub_ps(_mm_andnot_ps(vabs_m, vu), vp0);
                                    const __m128 vdy = _mm_max_ps(_mm_sub_ps(vv, vp2), _mm_sub_ps(vzero, vv));
                                    const __m128 vm = _mm_max_ps(vdx, vdy);
                                    if (_mm_movemask_ps(_mm_cmplt_ps(vm, vmax_d)) != 0) {
                                        if (same_col && _mm_movemask_ps(_mm_cmple_ps(vm, vneg_half)) == 0xf) {
                                            blend_premul_over_4_const(dst_row + static_cast<uint32_t>(px - x0),
                                                                      inner_sr, inner_sg, inner_sb, inner_sa);
                                        } else {
                                            const __m128 vex = _mm_max_ps(vdx, vzero);
                                            const __m128 vey = _mm_max_ps(vdy, vzero);
                                            const __m128 vd_out = _mm_sqrt_ps(_mm_add_ps(_mm_mul_ps(vex, vex), _mm_mul_ps(vey, vey)));
                                            const __m128 vd = _mm_blendv_ps(vm, vd_out, _mm_cmpgt_ps(vm, vzero));
                                            const __m128 vcore = _mm_min_ps(_mm_max_ps(_mm_sub_ps(vhalf, vd), vzero), vone);
                                            const __m128 vglow = has_glow
                                                ? _mm_min_ps(_mm_max_ps(_mm_sub_ps(vone, _mm_mul_ps(_mm_max_ps(vd, vzero), vinv_p1)), vzero), vone)
                                                : vzero;
                                            if (_mm_movemask_ps(_mm_or_ps(_mm_cmpgt_ps(vcore, vzero), _mm_cmpgt_ps(vglow, vzero))) != 0) {
                                                const __m128 vg2 = _mm_mul_ps(vglow, vglow);
                                                const __m128 vhi = _mm_mul_ps(vcore, _mm_set1_ps(0.22f));
                                                const __m128 vg42 = _mm_mul_ps(vg2, _mm_set1_ps(0.42f));
                                                const __m128 vkas = _mm_mul_ps(va, vop_scan);
                                                const __m128 out_r = _mm_mul_ps(vkas, _mm_add_ps(_mm_mul_ps(_mm_add_ps(vr, _mm_mul_ps(_mm_sub_ps(vone, vr), vhi)), vcore), _mm_mul_ps(vr, vg42)));
                                                const __m128 out_g = _mm_mul_ps(vkas, _mm_add_ps(_mm_mul_ps(_mm_add_ps(vg, _mm_mul_ps(_mm_sub_ps(vone, vg), vhi)), vcore), _mm_mul_ps(vg, vg42)));
                                                const __m128 out_b = _mm_mul_ps(vkas, _mm_add_ps(_mm_mul_ps(_mm_add_ps(vb, _mm_mul_ps(_mm_sub_ps(vone, vb), vhi)), vcore), _mm_mul_ps(vb, vg42)));
                                                const __m128 out_a = _mm_mul_ps(_mm_mul_ps(va, vop), _mm_add_ps(_mm_mul_ps(vcore, _mm_set1_ps(0.92f)), _mm_mul_ps(vg2, _mm_set1_ps(0.45f))));
                                                blend_premul_over_4_var(dst_row + static_cast<uint32_t>(px - x0),
                                                                        clamp_f_u8_4(out_r), clamp_f_u8_4(out_g),
                                                                        clamp_f_u8_4(out_b), clamp_f_u8_4(out_a));
                                            }
                                        }
                                    }
                                    if (!same_col) {
                                        cr += dr_dx * 4.f; cg += dg_dx * 4.f; cb_c += db_dx * 4.f; ca += da_dx * 4.f;
                                        vr = _mm_add_ps(vr, vdr4); vg = _mm_add_ps(vg, vdg4);
                                        vb = _mm_add_ps(vb, vdb4); va = _mm_add_ps(va, vda4);
                                    }
                                }
                            }
                            for (; px < rx1; px++, u += du_dx, v += dv_dx, cr += dr_dx, cg += dg_dx, cb_c += db_dx, ca += da_dx) {
                                const float dx = fast_abs(u) - tp0;
                                const float dy = fast_max(v - tp2, -v);
                                const float m = fast_max(dx, dy);
                                if (m >= max_d) continue;
                                float d = m;
                                if (m > 0.0f) {
                                    const float ex = dx > 0.0f ? dx : 0.0f;
                                    const float ey = dy > 0.0f ? dy : 0.0f;
                                    d = fast_sqrt(ex * ex + ey * ey);
                                }
                                const float core = clamp01(0.5f - d);
                                const float glow = has_glow ? clamp01(1.0f - (d > 0.0f ? d : 0.0f) * inv_p1) : 0.0f;
                                if (core <= 0.0f && glow <= 0.0f) continue;
                                const float g2 = glow * glow;
                                const float core_hi = core * 0.22f;
                                const float r = ca * ((cr + (1.0f - cr) * core_hi) * core + cr * g2 * 0.42f) * op_scan;
                                const float g = ca * ((cg + (1.0f - cg) * core_hi) * core + cg * g2 * 0.42f) * op_scan;
                                const float b = ca * ((cb_c + (1.0f - cb_c) * core_hi) * core + cb_c * g2 * 0.42f) * op_scan;
                                const float a = clamp01(ca * (core * 0.92f + g2 * 0.45f) * cb.opacity);
                                const uint32_t sr = clamp_f_u8(r);
                                const uint32_t sg = clamp_f_u8(g);
                                const uint32_t sb = clamp_f_u8(b);
                                const uint32_t sa = clamp_f_u8(a);
                                if ((sr | sg | sb | sa) != 0u) {
                                    const uint32_t lx = static_cast<uint32_t>(px - x0);
                                    dst_row[lx] = blend_premul_over(dst_row[lx], sr, sg, sb, sa);
                                }
                            }
                        }
                        continue;
                    }

                    // 6. Fast Mode 7 (Radial Dot / Glow, 2.5 <= P.w <= 3.5, never silhouette — 4-wide SSE4.1!)
                    if (t_fast_ok && same_p23 && same_p01 && tp3 >= 2.5f && tp3 <= 3.5f &&
                        hv0.q[0] == hv1.q[0] && hv0.q[0] == hv2.q[0] && same_col) {
                        const float k_a = c0a * cb.opacity;
                        const float max_r = radial_dot_max_r(k_a, tp0, tp1, tp3);
                        if (max_r <= 0.0f) continue;
                        const float max_r2 = max_r * max_r;
                        const bool use_scan = (hv0.q[0] <= 0.0f);
                        const float py_eff = (tp3 > 2.5f) ? tp1 : 0.0f;
                        const float extra_g_k = 0.42f + 0.40f * py_eff;
                        const float extra_a_k = 0.45f * (1.0f + py_eff);
                        float u_row, du_dx, du_dy, v_row, dv_dx, dv_dy;
                        attr_grad(hv0.uv[0], hv1.uv[0], hv2.uv[0], u_row, du_dx, du_dy);
                        attr_grad(hv0.uv[1], hv1.uv[1], hv2.uv[1], v_row, dv_dx, dv_dy);
                        const __m128 vdu = _mm_set1_ps(du_dx), vdv = _mm_set1_ps(dv_dx);
                        const __m128 vdu4 = _mm_set1_ps(du_dx * 4.0f), vdv4 = _mm_set1_ps(dv_dx * 4.0f);
                        const __m128 vcr = _mm_set1_ps(c0r), vcg = _mm_set1_ps(c0g), vcb = _mm_set1_ps(c0b);
                        const __m128 vp0 = _mm_set1_ps(tp0), vka = _mm_set1_ps(k_a);
                        const __m128 veg = _mm_set1_ps(extra_g_k), vea = _mm_set1_ps(extra_a_k);
                        const __m128 vhi_k = _mm_set1_ps(0.22f), vcore_a = _mm_set1_ps(0.92f);
                        const __m128 v055 = _mm_set1_ps(0.55f), v285 = _mm_set1_ps(2.857143f);
                        const __m128 v3 = _mm_set1_ps(3.0f), v2 = _mm_set1_ps(2.0f);
                        const __m128 vmax_r2 = _mm_set1_ps(max_r2);
                        for (int32_t py = by0; py < by1; py++, w0_row += b12, w1_row += b20, w2_row += b01,
                             u_row += du_dy, v_row += dv_dy) {
                            int32_t rx0, rx1;
                            if (!row_span(w0_row, w1_row, w2_row, rx0, rx1)) continue;
                            const float cy = static_cast<float>(py) + 0.5f;
                            const float scan = use_scan ? (fast_cosf(cy * 2.0944f) * 0.05f + 0.95f) : 1.0f;
                            const __m128 vkas = _mm_set1_ps(k_a * scan);
                            uint32_t* const dst_row = buf.rgba + (static_cast<uint32_t>(py - y0) << kTileShift);
                            const float off = static_cast<float>(rx0 - bx0);
                            float u = u_row + off * du_dx, v = v_row + off * dv_dx;
                            int32_t px = rx0;
                            if (px + 4 <= rx1) {
                                __m128 vu = _mm_add_ps(_mm_set1_ps(u), _mm_mul_ps(vdu, vstep));
                                __m128 vv = _mm_add_ps(_mm_set1_ps(v), _mm_mul_ps(vdv, vstep));
                                for (; px + 4 <= rx1; px += 4, u += du_dx * 4.f, v += dv_dx * 4.f,
                                     vu = _mm_add_ps(vu, vdu4), vv = _mm_add_ps(vv, vdv4)) {
                                    const __m128 r2 = _mm_add_ps(_mm_mul_ps(vu, vu), _mm_mul_ps(vv, vv));
                                    if (_mm_movemask_ps(_mm_cmplt_ps(r2, vmax_r2)) == 0) continue;
                                    const __m128 glow = _mm_max_ps(_mm_sub_ps(vone, _mm_sqrt_ps(r2)), vzero);
                                    const __m128 t = _mm_min_ps(_mm_max_ps(_mm_mul_ps(_mm_sub_ps(glow, v055), v285), vzero), vone);
                                    const __m128 core = _mm_mul_ps(_mm_mul_ps(_mm_mul_ps(t, t), _mm_sub_ps(v3, _mm_mul_ps(v2, t))), vp0);
                                    const __m128 g2 = _mm_mul_ps(glow, glow);
                                    const __m128 core_hi = _mm_mul_ps(core, vhi_k);
                                    const __m128 g_term = _mm_mul_ps(g2, veg);
                                    const __m128 vr = _mm_mul_ps(_mm_add_ps(_mm_mul_ps(_mm_add_ps(vcr, _mm_mul_ps(_mm_sub_ps(vone, vcr), core_hi)), core), _mm_mul_ps(vcr, g_term)), vkas);
                                    const __m128 vg = _mm_mul_ps(_mm_add_ps(_mm_mul_ps(_mm_add_ps(vcg, _mm_mul_ps(_mm_sub_ps(vone, vcg), core_hi)), core), _mm_mul_ps(vcg, g_term)), vkas);
                                    const __m128 vb = _mm_mul_ps(_mm_add_ps(_mm_mul_ps(_mm_add_ps(vcb, _mm_mul_ps(_mm_sub_ps(vone, vcb), core_hi)), core), _mm_mul_ps(vcb, g_term)), vkas);
                                    const __m128 va = _mm_mul_ps(_mm_add_ps(_mm_mul_ps(core, vcore_a), _mm_mul_ps(g2, vea)), vka);
                                    blend_premul_over_4_var(dst_row + static_cast<uint32_t>(px - x0),
                                                            clamp_f_u8_4(vr), clamp_f_u8_4(vg), clamp_f_u8_4(vb), clamp_f_u8_4(va));
                                }
                            }
                            for (; px < rx1; px++, u += du_dx, v += dv_dx) {
                                const float r2 = u * u + v * v;
                                if (r2 >= max_r2) continue;
                                const float glow = fast_max(1.0f - fast_sqrt(r2), 0.0f);
                                const float t = clamp01((glow - 0.55f) * 2.857143f);
                                const float core = (t * t * (3.0f - 2.0f * t)) * tp0;
                                const float g2 = glow * glow;
                                const float core_hi = core * 0.22f;
                                const float kas = k_a * scan;
                                const float r = kas * ((c0r + (1.0f - c0r) * core_hi) * core + c0r * g2 * extra_g_k);
                                const float g = kas * ((c0g + (1.0f - c0g) * core_hi) * core + c0g * g2 * extra_g_k);
                                const float b = kas * ((c0b + (1.0f - c0b) * core_hi) * core + c0b * g2 * extra_g_k);
                                const float a = clamp01(k_a * (core * 0.92f + g2 * extra_a_k));
                                const uint32_t sr = clamp_f_u8(r);
                                const uint32_t sg = clamp_f_u8(g);
                                const uint32_t sb = clamp_f_u8(b);
                                const uint32_t sa = clamp_f_u8(a);
                                if ((sr | sg | sb | sa) != 0u) {
                                    const uint32_t lx = static_cast<uint32_t>(px - x0);
                                    dst_row[lx] = blend_premul_over(dst_row[lx], sr, sg, sb, sa);
                                }
                            }
                        }
                        continue;
                    }

                    // 7. Fast Mode 7b (Tilted Integrity Silhouette, P.z > 0.5 && crisp P.w < -0.5)
                    if (t_fast_ok && same_p23 && same_col && tp2 > 0.5f && tp3 < -0.5f && hv0.p[0] == hv1.p[0] && hv0.p[0] == hv2.p[0]) {
                        if (!atlas || !atlas->data || atlas->width == 0 || atlas->height == 0) continue;
                        const int32_t aw = static_cast<int32_t>(atlas->width);
                        const int32_t ah = static_cast<int32_t>(atlas->height);
                        const uint32_t pitch = atlas->row_pitch;
                        const uint8_t* const adata = atlas->data;
                        const float faw = static_cast<float>(aw), fah = static_cast<float>(ah);
                        const uint32_t shift_hi = (tp2 > 1.5f) ? 6u : 0u;
                        // Pre-unpack 16-entry palette once per triangle!
                        float pal_r[16], pal_g[16], pal_b[16], pal_a[16];
                        for (uint32_t i = 0; i < 16u; i++) {
                            unpack_rgba8(cb.part[i >> 2][i & 3u], pal_r[i], pal_g[i], pal_b[i], pal_a[i]);
                        }
                        const float hr = pal_r[14], hg = pal_g[14], hb = pal_b[14];
                        const float mix_t = c0r;
                        float u_row, du_dx, du_dy, v_row, dv_dx, dv_dy;
                        attr_grad(hv0.uv[0], hv1.uv[0], hv2.uv[0], u_row, du_dx, du_dy);
                        attr_grad(hv0.uv[1], hv1.uv[1], hv2.uv[1], v_row, dv_dx, dv_dy);
                        const float dfx_dx = du_dx * faw, dfx_dy = du_dy * faw;
                        const float dfy_dx = dv_dx * fah, dfy_dy = dv_dy * fah;
                        float fx_row = u_row * faw - 0.5f, fy_row = v_row * fah - 0.5f;
                        const float off_part = cb.to_part[3];
                        for (int32_t py = by0; py < by1; py++, w0_row += b12, w1_row += b20, w2_row += b01,
                             fx_row += dfx_dy, fy_row += dfy_dy) {
                            int32_t rx0, rx1;
                            if (!row_span(w0_row, w1_row, w2_row, rx0, rx1)) continue;
                            uint32_t* const dst_row = buf.rgba + (static_cast<uint32_t>(py - y0) << kTileShift);
                            const float off = static_cast<float>(rx0 - bx0);
                            float fx = fx_row + off * dfx_dx;
                            float fy = fy_row + off * dfy_dx;
                            for (int32_t px = rx0; px < rx1; px++, fx += dfx_dx, fy += dfy_dx) {
                                // Check crisp coverage mask FIRST — skips ~65% transparent silhouette pixels before palette taps!
                                const float s = sample_atlas_bilinear(atlas, (fx + 0.5f) / faw, (fy + 0.5f) / fah);
                                if (s <= 0.002f) continue;
                                const float ptx = fast_min(fast_max(fx + off_part, -2.0f), faw + 1.0f);
                                const float pty = fast_min(fast_max(fy, -2.0f), fah + 1.0f);
                                const int32_t ix = fast_floor_i(ptx), iy = fast_floor_i(pty);
                                const float ffx = ptx - static_cast<float>(ix), ffy = pty - static_cast<float>(iy);
                                auto tap = [&](int32_t x, int32_t y, float w, float& ar, float& ag, float& ab, float& aa) __attribute__((always_inline)) {
                                    if (x < 0 || y < 0 || x >= aw || y >= ah) return;
                                    const uint8_t raw_b = adata[static_cast<size_t>(y) * pitch + static_cast<size_t>(x)];
                                    uint32_t idx = static_cast<uint32_t>(static_cast<float>(raw_b) * (7.96875f / 255.0f) + 0.5f);
                                    if (idx > 1u) idx += shift_hi;
                                    if (idx > 15u) idx = 15u;
                                    ar += pal_r[idx] * w; ag += pal_g[idx] * w;
                                    ab += pal_b[idx] * w; aa += pal_a[idx] * w;
                                };
                                float pr_c = 0.f, pg_c = 0.f, pb_c = 0.f, pa_c = 0.f;
                                const float omx = 1.0f - ffx, omy = 1.0f - ffy;
                                tap(ix,     iy,     omx * omy, pr_c, pg_c, pb_c, pa_c);
                                tap(ix + 1, iy,     ffx * omy, pr_c, pg_c, pb_c, pa_c);
                                tap(ix,     iy + 1, omx * ffy, pr_c, pg_c, pb_c, pa_c);
                                tap(ix + 1, iy + 1, ffx * ffy, pr_c, pg_c, pb_c, pa_c);
                                const float cr = pr_c + (hr - pr_c) * mix_t;
                                const float cg = pg_c + (hg - pg_c) * mix_t;
                                const float cb_v = pb_c + (hb - pb_c) * mix_t;
                                const float ca_v = (pa_c + (1.0f - pa_c) * mix_t) * c0a * cb.opacity;
                                const uint32_t sr = clamp_f_u8(cr * s * ca_v);
                                const uint32_t sg = clamp_f_u8(cg * s * ca_v);
                                const uint32_t sb = clamp_f_u8(cb_v * s * ca_v);
                                const uint32_t sa = clamp_f_u8(clamp01(clamp01(s * 8.0f) * ca_v * tp0));
                                if ((sr | sg | sb | sa) != 0u) {
                                    const uint32_t lx = static_cast<uint32_t>(px - x0);
                                    dst_row[lx] = blend_premul_over(dst_row[lx], sr, sg, sb, sa);
                                }
                            }
                        }
                        continue;
                    }

                    // Fallback: remaining general HUD triangles (3D plasma beams, varying P, gradient glyphs)
                    uint32_t loc_tri_px = 0u;
                    for (int32_t py = by0; py < by1; py++, w0_row += b12, w1_row += b20, w2_row += b01) {
                        int32_t rx0, rx1;
                        if (!row_span(w0_row, w1_row, w2_row, rx0, rx1)) continue;
                        const float cy = static_cast<float>(py) + 0.5f;
                        uint32_t* const dst_row = buf.rgba + (static_cast<uint32_t>(py - y0) << kTileShift);
                        const float off = static_cast<float>(rx0 - bx0);
                        float w0 = w0_row + off * a12;
                        float w1 = w1_row + off * a20;
                        for (int32_t px = rx0; px < rx1; px++, w0 += a12, w1 += a20) {
                            loc_tri_px++;
                            const float l0 = w0 * inv_area;
                            const float l1 = w1 * inv_area;
                            const float l2 = 1.0f - l0 - l1;
                            const float u = l0 * hv0.uv[0] + l1 * hv1.uv[0] + l2 * hv2.uv[0];
                            const float v = l0 * hv0.uv[1] + l1 * hv1.uv[1] + l2 * hv2.uv[1];
                            const float p0 = l0 * hv0.p[0] + l1 * hv1.p[0] + l2 * hv2.p[0];
                            const float p1 = l0 * hv0.p[1] + l1 * hv1.p[1] + l2 * hv2.p[1];
                            const float p2 = l0 * hv0.p[2] + l1 * hv1.p[2] + l2 * hv2.p[2];
                            const float p3 = l0 * hv0.p[3] + l1 * hv1.p[3] + l2 * hv2.p[3];
                            const float cr = l0 * c0r + l1 * c1r + l2 * c2r;
                            const float cg = l0 * c0g + l1 * c1g + l2 * c2g;
                            const float cb_c = l0 * c0b + l1 * c1b + l2 * c2b;
                            const float ca = l0 * c0a + l1 * c1a + l2 * c2a;
                            const float q0 = l0 * hv0.q[0] + l1 * hv1.q[0] + l2 * hv2.q[0];
                            const float q1 = l0 * hv0.q[1] + l1 * hv1.q[1] + l2 * hv2.q[1];

                            float fr, fg, fb, fa;
                            eval_hud_pixel(static_cast<float>(px) + 0.5f, cy,
                                           u, v, p0, p1, p2, p3, cr, cg, cb_c, ca, q0, q1,
                                           cb, atlas, use_scene_depth, fr, fg, fb, fa);
                            const uint32_t sr = clamp_f_u8(fr);
                            const uint32_t sg = clamp_f_u8(fg);
                            const uint32_t sb = clamp_f_u8(fb);
                            const uint32_t sa = clamp_f_u8(fa);
                            if ((sr | sg | sb | sa) != 0u) {
                                const uint32_t lx = static_cast<uint32_t>(px - x0);
                                dst_row[lx] = blend_premul_over(dst_row[lx], sr, sg, sb, sa);
                            }
                        }
                    }
                    if (loc_tri_px) {
                        __atomic_fetch_add(&g_hud_stat_tri_px, loc_tri_px, __ATOMIC_RELAXED);
                        __atomic_fetch_add(&g_hud_audit_mode_fb[classify_hud_mode(tp2, tp3)], loc_tri_px, __ATOMIC_RELAXED);
                        if (t_has_q) __atomic_fetch_add(&g_hud_audit_q_pos_px, loc_tri_px, __ATOMIC_RELAXED);
                    }
                }
            }
            ch_idx = ch.next;
        }
        }
    }
}

} // namespace d3d12
} // namespace pe
} // namespace vp
