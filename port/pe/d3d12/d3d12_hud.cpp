// VIModLoader. Copyright (C) 2026 flashierpeak. GPL-3.0: see LICENSE.
// https://github.com/flashierpeak/VIModLoader
#include "d3d12_internal.h"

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

// Per-frame HUD perf counters (reset in hud_prepare_frame, read by d3d12_present.cpp at frame end)
uint32_t g_hud_stat_quads = 0;
uint32_t g_hud_stat_tris = 0;
uint32_t g_hud_stat_cache_hits = 0;
uint32_t g_hud_stat_cache_misses = 0;
uint32_t g_hud_stat_qgen_px = 0;
uint32_t g_hud_stat_tri_px = 0;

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
    const HudCB& cb, const Resource* atlas,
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
                const float p2 = qp.quad.p[2], p3 = qp.quad.p[3];
                if (p2 <= 0.5f) {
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
}

void hud_invalidate_tile(uint32_t tile_idx) {
    if (tile_idx >= kMaxTiles) return;
    g_hud_prev_valid[tile_idx] = 0u;
    g_hud_prev_nonempty[tile_idx] = 0u;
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

bool hud_tile_unchanged(const FramePacket& pkt, uint32_t tile_idx, uint32_t num_workers, bool& out_nonempty) {
    if (tile_idx >= g_htotal_tiles) {
        out_nonempty = false;
        return false;
    }
    uint64_t h = 0xcbf29ce484222325ull;
    uint32_t seen_draw_mask = 0u;
    bool has_beam = false;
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
                    if (pr.quad.p[3] > 4.5f) has_beam = true;
                } else {
                    h = hash_mix(h, pr.tri.sx, sizeof(pr.tri.sx));
                    h = hash_mix(h, pr.tri.sy, sizeof(pr.tri.sy));
                    for (int k = 0; k < 3; k++) {
                        const HudVertex& hv = pkt.hud_verts[pr.tri.vidx[k]];
                        h = hash_mix(h, &hv, sizeof(hv));
                        if (hv.p[3] > 4.5f) has_beam = true;
                    }
                }
            }
            ch_idx = ch.next;
        }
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
        h = hash_mix(h, &aw, 4);
        h = hash_mix(h, &ah, 4);
    }

    g_hud_cur_hash[tile_idx] = h;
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

                    // Ultra-fast flat solid quad path (P.w in (1.5, 2.5), P.z <= 0.5) — SSE4.1 vectorized
                    if (p3 > 1.5f && p3 < 2.5f && p2 <= 0.5f) {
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
                    if (p3 < -0.5f && p2 <= 0.5f) {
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

                    // Fast SDF Rounded Rect / Line path (-0.5 <= P.w < 0.5, P.z <= 0.5):
                    // Hoists scanline cosine & dy out of inner pixel loop + SSE4.1 interior span!
                    if (p3 >= -0.5f && p3 < 0.5f && p2 <= 0.5f) {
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

                    // Fast SDF Glyph path (0.5 <= P.w < 1.5, P.z <= 0.5): hoisted scanline + interior bilinear
                    if (p3 >= 0.5f && p3 < 1.5f && p2 <= 0.5f) {
                        if (!atlas || !atlas->data || atlas->width == 0 || atlas->height == 0) continue;
                        if (ca * cb.opacity <= 0.002f) continue;
                        const float inv_p1 = (p1 > 0.0f) ? fast_rcp(p1) : 0.0f;
                        const bool empty_visible = (p1 > 0.0f && (0.5f * p0 * 16.0f) < p1) || (0.5f * p0 * 16.0f < 0.55f);
                        const float u_start = pr.quad.u0 + (static_cast<float>(bx0) + 0.5f - pr.quad.x0) * pr.quad.du_dx;
                        for (int32_t py = by0; py < by1; py++) {
                            const float cy = static_cast<float>(py) + 0.5f;
                            const float v = pr.quad.v0 + (cy - pr.quad.y0) * pr.quad.dv_dy;
                            const float scan = fast_cosf(cy * 2.0944f) * 0.05f + 0.95f;
                            const float op_scan = cb.opacity * scan;
                            uint32_t* const dst_row = buf.rgba + (static_cast<uint32_t>(py - y0) << kTileShift);
                            float u = u_start;
                            for (int32_t px = bx0; px < bx1; px++, u += pr.quad.du_dx) {
                                const float s = sample_atlas_bilinear(atlas, u, v);
                                if (s <= 0.001f && !empty_visible) continue;
                                const float d16 = (0.5f - s) * p0 * 16.0f;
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
                        continue;
                    }

                    // Fast Radial Dot / Glow path (2.5 <= P.w <= 3.5, P.z <= 0.5):
                    // Hoists scanline + tight radius culling + SSE4.1 4-pixel inner loop!
                    if (p3 >= 2.5f && p3 <= 3.5f && p2 <= 0.5f) {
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

                    // Fast Quadratic Falloff Glow path (3.5 < P.w <= 4.5, P.z <= 0.5):
                    // Tight zero-alpha radius culling + SSE4.1 4-pixel inner loop!
                    if (p3 > 3.5f && p3 <= 4.5f && p2 <= 0.5f) {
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

                    // General axis-aligned HUD quad (remaining shader_24 modes: Silhouette, 3D Beam)
                    const uint32_t qgen_est = static_cast<uint32_t>(bx1 - bx0) * static_cast<uint32_t>(by1 - by0);
                    __atomic_fetch_add(&g_hud_stat_qgen_px, qgen_est, __ATOMIC_RELAXED);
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
                                           cb, atlas, fr, fg, fb, fa);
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
                    // Arbitrary rotated / gradient HUD triangle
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

                    const float a12 = ty1 - ty2, b12 = tx2 - tx1;
                    const float a20 = ty2 - ty0, b20 = tx0 - tx2;
                    const float a01 = ty0 - ty1, b01 = tx1 - tx0;
                    const float bias0 = (ty2 < ty1 || (ty2 == ty1 && tx2 > tx1)) ? 0.0f : -1e-5f;
                    const float bias1 = (ty0 < ty2 || (ty0 == ty2 && tx0 > tx2)) ? 0.0f : -1e-5f;
                    const float bias2 = (ty1 < ty0 || (ty1 == ty0 && tx1 > tx0)) ? 0.0f : -1e-5f;

                    const float px_s = static_cast<float>(bx0) + 0.5f;
                    const float py_s = static_cast<float>(by0) + 0.5f;
                    float w0_row = (tx2 - tx1) * (py_s - ty1) - (ty2 - ty1) * (px_s - tx1) + bias0;
                    float w1_row = (tx0 - tx2) * (py_s - ty2) - (ty0 - ty2) * (px_s - tx2) + bias1;
                    float w2_row = (tx1 - tx0) * (py_s - ty0) - (ty1 - ty0) * (px_s - tx0) + bias2;

                    const bool same_p23 = (hv0.p[2] == hv1.p[2] && hv0.p[2] == hv2.p[2] &&
                                           hv0.p[3] == hv1.p[3] && hv0.p[3] == hv2.p[3]);
                    const bool same_p01 = (hv0.p[0] == hv1.p[0] && hv0.p[0] == hv2.p[0] &&
                                           hv0.p[1] == hv1.p[1] && hv0.p[1] == hv2.p[1]);
                    const float tp2 = hv0.p[2], tp3 = hv0.p[3];

                    // Fast Mode 6 (Flat Solid, uniform OR per-vertex color/alpha gradient!)
                    if (same_p23 && tp2 <= 0.5f && tp3 > 1.5f && tp3 < 2.5f && hv0.p[0] == hv1.p[0] && hv0.p[0] == hv2.p[0]) {
                        const float tp0 = hv0.p[0];
                        if (hv0.col == hv1.col && hv0.col == hv2.col) {
                            const uint32_t sr = clamp_f_u8(c0r * c0a * cb.opacity);
                            const uint32_t sg = clamp_f_u8(c0g * c0a * cb.opacity);
                            const uint32_t sb = clamp_f_u8(c0b * c0a * cb.opacity);
                            const uint32_t sa = clamp_f_u8(clamp01(c0a * tp0 * cb.opacity));
                            if ((sr | sg | sb | sa) == 0u) continue;
                            for (int32_t py = by0; py < by1; py++) {
                                float w0 = w0_row, w1 = w1_row, w2 = w2_row;
                                uint32_t* const dst_row = buf.rgba + (static_cast<uint32_t>(py - y0) << kTileShift);
                                bool entered = false;
                                for (int32_t px = bx0; px < bx1; px++) {
                                    if (w0 >= 0.0f && w1 >= 0.0f && w2 >= 0.0f) {
                                        entered = true;
                                        const uint32_t lx = static_cast<uint32_t>(px - x0);
                                        dst_row[lx] = blend_premul_over(dst_row[lx], sr, sg, sb, sa);
                                    } else if (entered) {
                                        break;
                                    }
                                    w0 += a12; w1 += a20; w2 += a01;
                                }
                                w0_row += b12; w1_row += b20; w2_row += b01;
                            }
                        } else {
                            for (int32_t py = by0; py < by1; py++) {
                                float w0 = w0_row, w1 = w1_row, w2 = w2_row;
                                uint32_t* const dst_row = buf.rgba + (static_cast<uint32_t>(py - y0) << kTileShift);
                                bool entered = false;
                                for (int32_t px = bx0; px < bx1; px++) {
                                    if (w0 >= 0.0f && w1 >= 0.0f && w2 >= 0.0f) {
                                        entered = true;
                                        const float l0 = w0 * inv_area;
                                        const float l1 = w1 * inv_area;
                                        const float l2 = 1.0f - l0 - l1;
                                        const float ca = l0 * c0a + l1 * c1a + l2 * c2a;
                                        const float k_a = ca * cb.opacity;
                                        if (k_a > 0.0019f) {
                                            const float cr = l0 * c0r + l1 * c1r + l2 * c2r;
                                            const float cg = l0 * c0g + l1 * c1g + l2 * c2g;
                                            const float cb_c = l0 * c0b + l1 * c1b + l2 * c2b;
                                            const uint32_t sr = clamp_f_u8(cr * k_a);
                                            const uint32_t sg = clamp_f_u8(cg * k_a);
                                            const uint32_t sb = clamp_f_u8(cb_c * k_a);
                                            const uint32_t sa = clamp_f_u8(clamp01(k_a * tp0));
                                            if ((sr | sg | sb | sa) != 0u) {
                                                const uint32_t lx = static_cast<uint32_t>(px - x0);
                                                dst_row[lx] = blend_premul_over(dst_row[lx], sr, sg, sb, sa);
                                            }
                                        }
                                    } else if (entered) {
                                        break;
                                    }
                                    w0 += a12; w1 += a20; w2 += a01;
                                }
                                w0_row += b12; w1_row += b20; w2_row += b01;
                            }
                        }
                        continue;
                    }

                    // Fast Mode 8 (Quadratic Falloff Glow, 3.5 < P.w <= 4.5, P.z <= 0.5)
                    if (same_p23 && tp2 <= 0.5f && tp3 > 3.5f && tp3 <= 4.5f) {
                        for (int32_t py = by0; py < by1; py++) {
                            float w0 = w0_row, w1 = w1_row, w2 = w2_row;
                            uint32_t* const dst_row = buf.rgba + (static_cast<uint32_t>(py - y0) << kTileShift);
                            bool entered = false;
                            for (int32_t px = bx0; px < bx1; px++) {
                                if (w0 >= 0.0f && w1 >= 0.0f && w2 >= 0.0f) {
                                    entered = true;
                                    const float l0 = w0 * inv_area;
                                    const float l1 = w1 * inv_area;
                                    const float l2 = 1.0f - l0 - l1;
                                    const float u = l0 * hv0.uv[0] + l1 * hv1.uv[0] + l2 * hv2.uv[0];
                                    const float v = l0 * hv0.uv[1] + l1 * hv1.uv[1] + l2 * hv2.uv[1];
                                    const float gf = 1.0f - (u * u + v * v);
                                    if (gf > 0.0f) {
                                        const float ca = l0 * c0a + l1 * c1a + l2 * c2a;
                                        const float a = ca * cb.opacity * gf * gf;
                                        if (a > 0.0019f) {
                                            const float cr = l0 * c0r + l1 * c1r + l2 * c2r;
                                            const float cg = l0 * c0g + l1 * c1g + l2 * c2g;
                                            const float cb_c = l0 * c0b + l1 * c1b + l2 * c2b;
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
                                } else if (entered) {
                                    break;
                                }
                                w0 += a12; w1 += a20; w2 += a01;
                            }
                            w0_row += b12; w1_row += b20; w2_row += b01;
                        }
                        continue;
                    }

                    // Fast Mode 4 (SDF Rounded Rect / Line, -0.5 <= P.w < 0.5, P.z <= 0.5, hoisted scanline!)
                    if (same_p23 && same_p01 && tp2 <= 0.5f && tp3 >= -0.5f && tp3 < 0.5f) {
                        const float tp0 = hv0.p[0], tp1 = hv0.p[1];
                        const float inv_p1 = (tp1 > 0.0f) ? fast_rcp(tp1) : 0.0f;
                        for (int32_t py = by0; py < by1; py++) {
                            float w0 = w0_row, w1 = w1_row, w2 = w2_row;
                            const float cy = static_cast<float>(py) + 0.5f;
                            const float op_scan = cb.opacity * (fast_cosf(cy * 2.0944f) * 0.05f + 0.95f);
                            uint32_t* const dst_row = buf.rgba + (static_cast<uint32_t>(py - y0) << kTileShift);
                            bool entered = false;
                            for (int32_t px = bx0; px < bx1; px++) {
                                if (w0 >= 0.0f && w1 >= 0.0f && w2 >= 0.0f) {
                                    entered = true;
                                    const float l0 = w0 * inv_area;
                                    const float l1 = w1 * inv_area;
                                    const float l2 = 1.0f - l0 - l1;
                                    const float u = l0 * hv0.uv[0] + l1 * hv1.uv[0] + l2 * hv2.uv[0];
                                    const float v = l0 * hv0.uv[1] + l1 * hv1.uv[1] + l2 * hv2.uv[1];
                                    const float dx = fast_abs(u) - tp0;
                                    const float dy = fast_max(v - tp2, -v);
                                    const float m = fast_max(dx, dy);
                                    float d = m;
                                    if (m > 0.0f) {
                                        const float ex = dx > 0.0f ? dx : 0.0f;
                                        const float ey = dy > 0.0f ? dy : 0.0f;
                                        d = fast_sqrt(ex * ex + ey * ey);
                                    }
                                    const float core = clamp01(0.5f - d);
                                    const float glow = (tp1 > 0.0f) ? clamp01(1.0f - (d > 0.0f ? d : 0.0f) * inv_p1) : 0.0f;
                                    if (core > 0.0f || glow > 0.0f) {
                                        const float ca = l0 * c0a + l1 * c1a + l2 * c2a;
                                        const float cr = l0 * c0r + l1 * c1r + l2 * c2r;
                                        const float cg = l0 * c0g + l1 * c1g + l2 * c2g;
                                        const float cb_c = l0 * c0b + l1 * c1b + l2 * c2b;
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
                                } else if (entered) {
                                    break;
                                }
                                w0 += a12; w1 += a20; w2 += a01;
                            }
                            w0_row += b12; w1_row += b20; w2_row += b01;
                        }
                        continue;
                    }

                    uint32_t loc_tri_px = 0u;
                    for (int32_t py = by0; py < by1; py++) {
                        float w0 = w0_row, w1 = w1_row, w2 = w2_row;
                        const float cy = static_cast<float>(py) + 0.5f;
                        uint32_t* const dst_row = buf.rgba + (static_cast<uint32_t>(py - y0) << kTileShift);
                        bool entered = false;
                        for (int32_t px = bx0; px < bx1; px++) {
                            if (w0 >= 0.0f && w1 >= 0.0f && w2 >= 0.0f) {
                                entered = true;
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
                                               cb, atlas, fr, fg, fb, fa);
                                const uint32_t sr = clamp_f_u8(fr);
                                const uint32_t sg = clamp_f_u8(fg);
                                const uint32_t sb = clamp_f_u8(fb);
                                const uint32_t sa = clamp_f_u8(fa);
                                if ((sr | sg | sb | sa) != 0u) {
                                    const uint32_t lx = static_cast<uint32_t>(px - x0);
                                    dst_row[lx] = blend_premul_over(dst_row[lx], sr, sg, sb, sa);
                                }
                            } else if (entered) {
                                break;
                            }
                            w0 += a12; w1 += a20; w2 += a01;
                        }
                        w0_row += b12; w1_row += b20; w2_row += b01;
                    }
                    if (loc_tri_px) __atomic_fetch_add(&g_hud_stat_tri_px, loc_tri_px, __ATOMIC_RELAXED);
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
