#include "bc7.h"

#include <string.h>

#ifdef __SSE4_1__
#include <smmintrin.h>
#endif

namespace vp {
namespace ui {
namespace {

constexpr int kWeight[16] = {0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64};

struct InvAlphaTable {
    float v[256];
    constexpr InvAlphaTable() : v{} {
        v[0] = 0.0f;
        for (int i = 1; i < 256; i++) v[i] = 255.0f / static_cast<float>(i);
    }
};
constexpr InvAlphaTable kInvAlpha;

struct Sw4kbTable {
    uint16_t off[256];
    constexpr Sw4kbTable() : off{} {
        for (uint32_t by = 0; by < 16; by++) {
            for (uint32_t bx = 0; bx < 16; bx++) {
                off[by * 16 + bx] = static_cast<uint16_t>(
                    ((by & 1u) << 4) | (((by >> 1) & 1u) << 5) |
                    ((bx & 1u) << 6) | (((bx >> 1) & 1u) << 7) |
                    (((by >> 2) & 1u) << 8) | (((bx >> 2) & 1u) << 9) |
                    (((by >> 3) & 1u) << 10) | (((bx >> 3) & 1u) << 11));
            }
        }
    }
};
constexpr Sw4kbTable kSw4kb;

constexpr uint8_t kTransparentBlock[16] = {0x40, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};

struct Bits {
    uint64_t v[2];
    int at;
    uint32_t get(int n) {
        uint32_t x = 0;
        for (int i = 0; i < n; i++, at++) x |= static_cast<uint32_t>(v[at >> 6] >> (at & 63) & 1) << i;
        return x;
    }
};

struct End {
    int c[4];
    int low;
};
inline int value(const End& e, int c) { return e.c[c] * 2 + e.low; }

inline void write_mode6(End a, End b, uint64_t tones, uint8_t out[16]) {
    if (tones & 8u) {
        const End t = a;
        a = b;
        b = t;
        tones = ~tones;
    }
    uint64_t v[2] = {
        1ull << 6,
        static_cast<uint64_t>(b.low) | ((tones & 7ull) << 1) | (tones & ~15ull)
    };
    for (int c = 0; c < 4; c++)
        v[0] |= static_cast<uint64_t>(a.c[c] | (b.c[c] << 7)) << (7 + 14 * c);
    v[0] |= static_cast<uint64_t>(a.low) << 63;
    memcpy(out, v, 16);
}

inline int clamp_u8_int(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

inline void encode_flat_u8(int r, int g, int b, int a, uint8_t out[16]) {
    if (a <= 0) {
        memcpy(out, kTransparentBlock, 16);
        return;
    }
    const int odd = (r & 1) + (g & 1) + (b & 1) + (a & 1);
    const int low = (a >= 255) ? 1 : (odd >= 2 ? 1 : 0);
    const int add = 1 - low;
    auto q7 = [&](int v) {
        const int c = (v + add) >> 1;
        return c > 127 ? 127 : c < 0 ? 0 : c;
    };
    const End e = {{q7(r), q7(g), q7(b), q7(a)}, low};
    write_mode6(e, e, 0, out);
}

inline void encode_flat_pixel(uint32_t px, bool straight_in, uint8_t out[16]) {
    int b = static_cast<int>(px & 255u);
    int g = static_cast<int>((px >> 8) & 255u);
    int r = static_cast<int>((px >> 16) & 255u);
    int a = static_cast<int>(px >> 24);
    if (!straight_in && a < 255) {
        int m = r > g ? r : g;
        if (b > m) m = b;
        const int ae = a > m ? a : m;
        if (ae == 0) {
            memcpy(out, kTransparentBlock, 16);
            return;
        }
        const float k = kInvAlpha.v[ae];
        r = clamp_u8_int(static_cast<int>(static_cast<float>(r) * k + 0.5f));
        g = clamp_u8_int(static_cast<int>(static_cast<float>(g) * k + 0.5f));
        b = clamp_u8_int(static_cast<int>(static_cast<float>(b) * k + 0.5f));
        a = ae;
    }
    encode_flat_u8(r, g, b, a, out);
}

#ifdef __SSE4_1__

inline float hsum_ps(__m128 v) {
    __m128 shuf = _mm_movehdup_ps(v);
    __m128 sums = _mm_add_ps(v, shuf);
    shuf = _mm_movehl_ps(shuf, sums);
    sums = _mm_add_ss(sums, shuf);
    return _mm_cvtss_f32(sums);
}

inline float hmin_ps(__m128 v) {
    __m128 shuf = _mm_movehdup_ps(v);
    __m128 m = _mm_min_ps(v, shuf);
    shuf = _mm_movehl_ps(shuf, m);
    m = _mm_min_ss(m, shuf);
    return _mm_cvtss_f32(m);
}

inline float hmax_ps(__m128 v) {
    __m128 shuf = _mm_movehdup_ps(v);
    __m128 m = _mm_max_ps(v, shuf);
    shuf = _mm_movehl_ps(shuf, m);
    m = _mm_max_ss(m, shuf);
    return _mm_cvtss_f32(m);
}

inline float dot4_ps(__m128 a, __m128 b) { return hsum_ps(_mm_mul_ps(a, b)); }

inline End nearest_end_sse(__m128 v) {
    const __m128 half = _mm_set1_ps(0.5f);
    const __m128 zero = _mm_setzero_ps();
    const __m128 max127 = _mm_set1_ps(127.0f);
    const __m128 vh = _mm_mul_ps(v, half);
    const __m128i c0 = _mm_cvttps_epi32(_mm_max_ps(_mm_min_ps(_mm_add_ps(vh, half), max127), zero));
    const __m128i c1 = _mm_cvttps_epi32(_mm_max_ps(_mm_min_ps(vh, max127), zero));
    const __m128 d0 = _mm_sub_ps(v, _mm_cvtepi32_ps(_mm_add_epi32(c0, c0)));
    const __m128 d1 = _mm_sub_ps(v, _mm_cvtepi32_ps(_mm_add_epi32(_mm_add_epi32(c1, c1), _mm_set1_epi32(1))));
    const float err0 = dot4_ps(d0, d0);
    const float err1 = dot4_ps(d1, d1);
    const float a_val = _mm_cvtss_f32(_mm_shuffle_ps(v, v, 0xff));
    const int low = (a_val >= 254.5f) ? 1 : (a_val <= 0.5f) ? 0 : (err1 < err0 ? 1 : 0);
    const __m128i c = low ? c1 : c0;
    return End{{_mm_cvtsi128_si32(c), _mm_extract_epi32(c, 1), _mm_extract_epi32(c, 2), _mm_extract_epi32(c, 3)}, low};
}

template <bool kHasAlpha>
inline void encode_shaded_sse(__m128 r[4], __m128 g[4], __m128 b[4], __m128 a[4], uint8_t out[16]) {
    const __m128 r_sum = _mm_add_ps(_mm_add_ps(r[0], r[1]), _mm_add_ps(r[2], r[3]));
    const __m128 g_sum = _mm_add_ps(_mm_add_ps(g[0], g[1]), _mm_add_ps(g[2], g[3]));
    const __m128 b_sum = _mm_add_ps(_mm_add_ps(b[0], b[1]), _mm_add_ps(b[2], b[3]));
    const float mr = hsum_ps(r_sum) * 0.0625f;
    const float mg = hsum_ps(g_sum) * 0.0625f;
    const float mb = hsum_ps(b_sum) * 0.0625f;
    const float ma = kHasAlpha ? hsum_ps(_mm_add_ps(_mm_add_ps(a[0], a[1]), _mm_add_ps(a[2], a[3]))) * 0.0625f : 255.0f;

    auto span_minmax = [](const __m128 v[4], float& lo_out, float& hi_out) __attribute__((always_inline)) -> float {
        const __m128 lo = _mm_min_ps(_mm_min_ps(v[0], v[1]), _mm_min_ps(v[2], v[3]));
        const __m128 hi = _mm_max_ps(_mm_max_ps(v[0], v[1]), _mm_max_ps(v[2], v[3]));
        lo_out = hmin_ps(lo);
        hi_out = hmax_ps(hi);
        return hi_out - lo_out;
    };
    float r_lo, r_hi, g_lo, g_hi, b_lo, b_hi, a_lo = 255.0f, a_hi = 255.0f;
    const float sr = span_minmax(r, r_lo, r_hi);
    const float sg = span_minmax(g, g_lo, g_hi);
    const float sb = span_minmax(b, b_lo, b_hi);
    const float sa = kHasAlpha ? span_minmax(a, a_lo, a_hi) : 0.0f;

    float wide = sr;
    int dom = 0;
    if (sg > wide) wide = sg, dom = 1;
    if (sb > wide) wide = sb, dom = 2;
    if (kHasAlpha && sa > wide) wide = sa, dom = 3;
    if (wide < 1.0f) {
        encode_flat_u8(static_cast<int>(mr + 0.5f), static_cast<int>(mg + 0.5f),
                       static_cast<int>(mb + 0.5f), static_cast<int>(ma + 0.5f), out);
        return;
    }

    const __m128 zero = _mm_setzero_ps();
    const __m128 v64 = _mm_set1_ps(64.0f);
    const __m128i v15 = _mm_set1_epi32(15);
    const __m128i v26 = _mm_set1_epi32(26);

    auto dot16 = [](const __m128 x[4], const __m128 y[4]) __attribute__((always_inline)) -> float {
        const __m128 s0 = _mm_add_ps(_mm_mul_ps(x[0], y[0]), _mm_mul_ps(x[1], y[1]));
        const __m128 s1 = _mm_add_ps(_mm_mul_ps(x[2], y[2]), _mm_mul_ps(x[3], y[3]));
        return hsum_ps(_mm_add_ps(s0, s1));
    };

    // Ultra-fast constant-RGB varying-alpha path (exact optimal for HUD text/lines/glows & flight plumes/cones!):
    // Checks raw span OR alpha-weighted premultiplied deviation <= 2.0/255 (handles low-alpha unpremult quantization!).
    if constexpr (kHasAlpha) {
        bool const_rgb = (sr <= 2.5f && sg <= 2.5f && sb <= 2.5f);
        float er_c = mr, eg_c = mg, eb_c = mb;
        if (!const_rgb && sa >= 1.0f && a_lo < 160.0f && ma > 0.25f) {
            const float inv_wa = 1.0f / (ma * 16.0f);
            er_c = dot16(r, a) * inv_wa;
            eg_c = dot16(g, a) * inv_wa;
            eb_c = dot16(b, a) * inv_wa;
            const __m128 abs_mask = _mm_set1_ps(-0.0f);
            const __m128 ver = _mm_set1_ps(er_c), veg = _mm_set1_ps(eg_c), veb = _mm_set1_ps(eb_c);
            __m128 merr = zero;
            for (int k = 0; k < 4; k++) {
                const __m128 er = _mm_andnot_ps(abs_mask, _mm_sub_ps(r[k], ver));
                const __m128 eg = _mm_andnot_ps(abs_mask, _mm_sub_ps(g[k], veg));
                const __m128 eb = _mm_andnot_ps(abs_mask, _mm_sub_ps(b[k], veb));
                const __m128 em = _mm_max_ps(er, _mm_max_ps(eg, eb));
                merr = _mm_max_ps(merr, _mm_mul_ps(em, a[k]));
            }
            const_rgb = (hmax_ps(merr) <= 510.0f); // <= 2.0/255 max premultiplied channel error!
        }
        if (const_rgb) {
            const End e0 = nearest_end_sse(_mm_setr_ps(er_c, eg_c, eb_c, a_lo));
            const End e1 = nearest_end_sse(_mm_setr_ps(er_c, eg_c, eb_c, a_hi));
            const float s0w = static_cast<float>(e0.c[3] * 2 + e0.low);
            const float dw = static_cast<float>(e1.c[3] * 2 + e1.low) - s0w;
            uint64_t tones = 0;
            if (dw > 0.0f || dw < 0.0f) {
                const __m128 vk = _mm_set1_ps(64.0f / dw);
                const __m128 vbias = _mm_set1_ps(0.5f - s0w * (64.0f / dw));
                __m128i idx[4];
                for (int row = 0; row < 4; row++) {
                    const __m128 t = _mm_add_ps(_mm_mul_ps(a[row], vk), vbias);
                    const __m128i w = _mm_cvttps_epi32(_mm_max_ps(_mm_min_ps(t, v64), zero));
                    idx[row] = _mm_srli_epi32(_mm_add_epi32(_mm_mullo_epi32(w, v15), v26), 6);
                }
                const __m128i p01 = _mm_packus_epi32(idx[0], idx[1]);
                const __m128i p23 = _mm_packus_epi32(idx[2], idx[3]);
                const __m128i bytes = _mm_packus_epi16(p01, p23);
                const __m128i nibs16 = _mm_maddubs_epi16(bytes, _mm_set1_epi16(0x1001));
                const __m128i nibs8 = _mm_packus_epi16(nibs16, nibs16);
                tones = static_cast<uint64_t>(_mm_cvtsi128_si64(nibs8));
            }
            write_mode6(e0, e1, tones, out);
            return;
        }
    }

    const __m128 vmr = _mm_set1_ps(mr), vmg = _mm_set1_ps(mg), vmb = _mm_set1_ps(mb), vma = _mm_set1_ps(ma);
    __m128 dr[4], dg[4], db[4], da[4];
    for (int k = 0; k < 4; k++) {
        dr[k] = _mm_sub_ps(r[k], vmr);
        dg[k] = _mm_sub_ps(g[k], vmg);
        db[k] = _mm_sub_ps(b[k], vmb);
        if constexpr (kHasAlpha) da[k] = _mm_sub_ps(a[k], vma);
    }

    // 1-step dominant-column covariance PCA (3 dot16s opaque / 4 dot16s alpha vs 6/10 full covariance!)
    const __m128* const d_dom = (dom == 0) ? dr : (dom == 1) ? dg : (dom == 2) ? db : da;
    const float wx = dot16(d_dom, dr);
    const float wy = dot16(d_dom, dg);
    const float wz = dot16(d_dom, db);
    const float ww = kHasAlpha ? dot16(d_dom, da) : 0.0f;
    const float w2 = wx * wx + wy * wy + wz * wz + ww * ww;
    if (w2 < 1e-6f) {
        encode_flat_u8(static_cast<int>(mr + 0.5f), static_cast<int>(mg + 0.5f),
                       static_cast<int>(mb + 0.5f), static_cast<int>(ma + 0.5f), out);
        return;
    }

    const __m128 vwx = _mm_set1_ps(wx), vwy = _mm_set1_ps(wy), vwz = _mm_set1_ps(wz), vww = _mm_set1_ps(ww);
    __m128 lo_a = _mm_set1_ps(1e30f), hi_a = _mm_set1_ps(-1e30f);
    for (int k = 0; k < 4; k++) {
        __m128 p = _mm_add_ps(_mm_add_ps(_mm_mul_ps(dr[k], vwx), _mm_mul_ps(dg[k], vwy)), _mm_mul_ps(db[k], vwz));
        if constexpr (kHasAlpha) p = _mm_add_ps(p, _mm_mul_ps(da[k], vww));
        lo_a = _mm_min_ps(lo_a, p);
        hi_a = _mm_max_ps(hi_a, p);
    }
    const float t_min = hmin_ps(lo_a);
    const float t_max = hmax_ps(hi_a);
    const float inv_w2 = 1.0f / w2;

    const __m128 mid = _mm_setr_ps(mr, mg, mb, ma);
    const __m128 way = _mm_setr_ps(wx, wy, wz, ww);
    const __m128 full = _mm_set1_ps(255.0f);
    const __m128 va = _mm_max_ps(_mm_min_ps(_mm_add_ps(mid, _mm_mul_ps(way, _mm_set1_ps(t_min * inv_w2))), full), zero);
    const __m128 vb = _mm_max_ps(_mm_min_ps(_mm_add_ps(mid, _mm_mul_ps(way, _mm_set1_ps(t_max * inv_w2))), full), zero);

    const End e0 = nearest_end_sse(va);
    const End e1 = nearest_end_sse(vb);

    const float s0x = static_cast<float>(e0.c[0] * 2 + e0.low);
    const float s0y = static_cast<float>(e0.c[1] * 2 + e0.low);
    const float s0z = static_cast<float>(e0.c[2] * 2 + e0.low);
    const float s0w = static_cast<float>(e0.c[3] * 2 + e0.low);
    const float dx = static_cast<float>(e1.c[0] * 2 + e1.low) - s0x;
    const float dy = static_cast<float>(e1.c[1] * 2 + e1.low) - s0y;
    const float dz = static_cast<float>(e1.c[2] * 2 + e1.low) - s0z;
    const float dw = static_cast<float>(e1.c[3] * 2 + e1.low) - s0w;
    const float span2 = dx * dx + dy * dy + dz * dz + dw * dw;

    uint64_t tones = 0;
    if (span2 > 0.0f) {
        const float k = 64.0f / span2;
        const float bx = dx * k, by = dy * k, bz = dz * k, bw = dw * k;
        const float bias = (mr - s0x) * bx + (mg - s0y) * by + (mb - s0z) * bz + (ma - s0w) * bw + 0.5f;
        const __m128 vbx = _mm_set1_ps(bx), vby = _mm_set1_ps(by), vbz = _mm_set1_ps(bz), vbw = _mm_set1_ps(bw);
        const __m128 vbias = _mm_set1_ps(bias);
        __m128i idx[4];
        for (int row = 0; row < 4; row++) {
            __m128 t = _mm_add_ps(_mm_add_ps(_mm_mul_ps(dr[row], vbx), _mm_mul_ps(dg[row], vby)),
                                  _mm_add_ps(_mm_mul_ps(db[row], vbz), vbias));
            if constexpr (kHasAlpha) t = _mm_add_ps(t, _mm_mul_ps(da[row], vbw));
            const __m128i w = _mm_cvttps_epi32(_mm_max_ps(_mm_min_ps(t, v64), zero));
            idx[row] = _mm_srli_epi32(_mm_add_epi32(_mm_mullo_epi32(w, v15), v26), 6);
        }
        const __m128i p01 = _mm_packus_epi32(idx[0], idx[1]);
        const __m128i p23 = _mm_packus_epi32(idx[2], idx[3]);
        const __m128i bytes = _mm_packus_epi16(p01, p23);
        const __m128i nibs16 = _mm_maddubs_epi16(bytes, _mm_set1_epi16(0x1001));
        const __m128i nibs8 = _mm_packus_epi16(nibs16, nibs16);
        tones = static_cast<uint64_t>(_mm_cvtsi128_si64(nibs8));
    }
    write_mode6(e0, e1, tones, out);
}

inline void encode_rows_sse(__m128i r0, __m128i r1, __m128i r2, __m128i r3, bool straight_in, uint8_t out[16]) {
    const __m128i alpha_mask = _mm_set1_epi32(static_cast<int>(0xff000000u));
    const __m128i any = _mm_or_si128(_mm_or_si128(r0, r1), _mm_or_si128(r2, r3));
    if (straight_in) {
        if (_mm_testz_si128(any, alpha_mask)) {
            memcpy(out, kTransparentBlock, 16);
            return;
        }
    } else {
        if (_mm_testz_si128(any, any)) {
            memcpy(out, kTransparentBlock, 16);
            return;
        }
    }

    const __m128i p0 = _mm_shuffle_epi32(r0, 0);
    const __m128i diff = _mm_or_si128(_mm_or_si128(_mm_xor_si128(r0, p0), _mm_xor_si128(r1, p0)),
                                      _mm_or_si128(_mm_xor_si128(r2, p0), _mm_xor_si128(r3, p0)));
    if (_mm_testz_si128(diff, diff)) {
        encode_flat_pixel(static_cast<uint32_t>(_mm_cvtsi128_si32(r0)), straight_in, out);
        return;
    }

    const __m128i shuf_b = _mm_setr_epi8(0, -1, -1, -1, 4, -1, -1, -1, 8, -1, -1, -1, 12, -1, -1, -1);
    const __m128i shuf_g = _mm_setr_epi8(1, -1, -1, -1, 5, -1, -1, -1, 9, -1, -1, -1, 13, -1, -1, -1);
    const __m128i shuf_r = _mm_setr_epi8(2, -1, -1, -1, 6, -1, -1, -1, 10, -1, -1, -1, 14, -1, -1, -1);
    const __m128i shuf_a = _mm_setr_epi8(3, -1, -1, -1, 7, -1, -1, -1, 11, -1, -1, -1, 15, -1, -1, -1);

    const __m128i rows[4] = {r0, r1, r2, r3};
    __m128 rf[4], gf[4], bf[4], af[4];
    for (int k = 0; k < 4; k++) {
        rf[k] = _mm_cvtepi32_ps(_mm_shuffle_epi8(rows[k], shuf_r));
        gf[k] = _mm_cvtepi32_ps(_mm_shuffle_epi8(rows[k], shuf_g));
        bf[k] = _mm_cvtepi32_ps(_mm_shuffle_epi8(rows[k], shuf_b));
    }

    const __m128i all_and = _mm_and_si128(_mm_and_si128(r0, r1), _mm_and_si128(r2, r3));
    const bool opaque = (_mm_movemask_epi8(_mm_cmpeq_epi32(_mm_and_si128(all_and, alpha_mask), alpha_mask)) == 0xffff);
    if (opaque) {
        encode_shaded_sse<false>(rf, gf, bf, af, out);
        return;
    }

    const __m128 zero = _mm_setzero_ps();
    const __m128 vone = _mm_set1_ps(1.0f);
    const __m128 vtwo = _mm_set1_ps(2.0f);
    const __m128 full = _mm_set1_ps(255.0f);
    __m128 min_a_vec = full;
    for (int k = 0; k < 4; k++) {
        __m128 a = _mm_cvtepi32_ps(_mm_shuffle_epi8(rows[k], shuf_a));
        if (!straight_in) {
            // Effective straight alpha = max(a, max(r, g, b)) so pure additive glow pixels (rgb > a)
            // preserve their emitted brightness under straight-alpha SRC_ALPHA blending without halos.
            // Pure SSE4.1 255/a via rcp + 1 NR step (eliminates store-forwarding stall on scalar LUT!)
            a = _mm_max_ps(a, _mm_max_ps(rf[k], _mm_max_ps(gf[k], bf[k])));
            const __m128 nz = _mm_cmpgt_ps(a, zero);
            const __m128 a_safe = _mm_max_ps(a, vone);
            const __m128 rcp0 = _mm_rcp_ps(a_safe);
            const __m128 rcp1 = _mm_mul_ps(rcp0, _mm_sub_ps(vtwo, _mm_mul_ps(a_safe, rcp0)));
            const __m128 inv = _mm_and_ps(nz, _mm_mul_ps(full, rcp1));
            rf[k] = _mm_min_ps(_mm_mul_ps(rf[k], inv), full);
            gf[k] = _mm_min_ps(_mm_mul_ps(gf[k], inv), full);
            bf[k] = _mm_min_ps(_mm_mul_ps(bf[k], inv), full);
        }
        af[k] = a;
        min_a_vec = _mm_min_ps(min_a_vec, a);
    }

    if (hmin_ps(min_a_vec) <= 0.0f) {
        const float weight = hsum_ps(_mm_add_ps(_mm_add_ps(af[0], af[1]), _mm_add_ps(af[2], af[3])));
        if (weight <= 0.0f) {
            memcpy(out, kTransparentBlock, 16);
            return;
        }
        const float inv_w = 1.0f / weight;
        auto weighted_mean = [&](const __m128 ch[4]) -> __m128 {
            const __m128 s0 = _mm_add_ps(_mm_mul_ps(ch[0], af[0]), _mm_mul_ps(ch[1], af[1]));
            const __m128 s1 = _mm_add_ps(_mm_mul_ps(ch[2], af[2]), _mm_mul_ps(ch[3], af[3]));
            return _mm_set1_ps(hsum_ps(_mm_add_ps(s0, s1)) * inv_w);
        };
        const __m128 mean_r = weighted_mean(rf);
        const __m128 mean_g = weighted_mean(gf);
        const __m128 mean_b = weighted_mean(bf);
        for (int k = 0; k < 4; k++) {
            const __m128 unseen = _mm_cmpeq_ps(af[k], zero);
            rf[k] = _mm_blendv_ps(rf[k], mean_r, unseen);
            gf[k] = _mm_blendv_ps(gf[k], mean_g, unseen);
            bf[k] = _mm_blendv_ps(bf[k], mean_b, unseen);
        }
    }

    encode_shaded_sse<true>(rf, gf, bf, af, out);
}

#else

inline End nearest_end_scalar(const float v[4]) {
    int c0[4], c1[4];
    float err0 = 0.0f, err1 = 0.0f;
    for (int i = 0; i < 4; i++) {
        float e = v[i] * 0.5f + 0.5f;
        c0[i] = e < 0.0f ? 0 : e > 127.0f ? 127 : static_cast<int>(e);
        float o = v[i] * 0.5f;
        c1[i] = o < 0.0f ? 0 : o > 127.0f ? 127 : static_cast<int>(o);
        const float d0 = v[i] - static_cast<float>(c0[i] * 2);
        const float d1 = v[i] - static_cast<float>(c1[i] * 2 + 1);
        err0 += d0 * d0;
        err1 += d1 * d1;
    }
    const int low = (v[3] >= 254.5f) ? 1 : (v[3] <= 0.5f) ? 0 : (err1 < err0 ? 1 : 0);
    const int* const c = low ? c1 : c0;
    return End{{c[0], c[1], c[2], c[3]}, low};
}

inline void encode_block_scalar(const uint32_t px[16], bool straight_in, uint8_t out[16]) {
    uint32_t any = 0, differ = 0, all_and = px[0];
    for (int i = 0; i < 16; i++) {
        any |= px[i];
        differ |= px[i] ^ px[0];
        all_and &= px[i];
    }
    if ((straight_in ? (any >> 24) : any) == 0) {
        memcpy(out, kTransparentBlock, 16);
        return;
    }
    if (differ == 0) {
        encode_flat_pixel(px[0], straight_in, out);
        return;
    }

    float ch[4][16];
    const bool opaque = (all_and >> 24) == 255u;
    bool has_zero = false;
    float weight = 0.0f;
    for (int i = 0; i < 16; i++) {
        const uint32_t p = px[i];
        float b = static_cast<float>(p & 255u);
        float g = static_cast<float>((p >> 8) & 255u);
        float r = static_cast<float>((p >> 16) & 255u);
        float a = static_cast<float>(p >> 24);
        if (!opaque && !straight_in) {
            float m = r > g ? r : g;
            if (b > m) m = b;
            if (m > a) a = m;
            const int ai = static_cast<int>(a);
            const float k = kInvAlpha.v[ai];
            r = r * k > 255.0f ? 255.0f : r * k;
            g = g * k > 255.0f ? 255.0f : g * k;
            b = b * k > 255.0f ? 255.0f : b * k;
        }
        ch[0][i] = r;
        ch[1][i] = g;
        ch[2][i] = b;
        ch[3][i] = a;
        if (a <= 0.0f) has_zero = true;
        weight += a;
    }

    if (!opaque && has_zero) {
        if (weight <= 0.0f) {
            memcpy(out, kTransparentBlock, 16);
            return;
        }
        float mean[3] = {};
        for (int c = 0; c < 3; c++) {
            float s = 0.0f;
            for (int i = 0; i < 16; i++) s += ch[c][i] * ch[3][i];
            mean[c] = s / weight;
        }
        for (int i = 0; i < 16; i++) {
            if (ch[3][i] <= 0.0f) {
                ch[0][i] = mean[0];
                ch[1][i] = mean[1];
                ch[2][i] = mean[2];
            }
        }
    }

    const int nch = opaque ? 3 : 4;
    float mid[4] = {0, 0, 0, 255.0f};
    for (int c = 0; c < nch; c++) {
        float s = 0.0f;
        for (int i = 0; i < 16; i++) s += ch[c][i];
        mid[c] = s * 0.0625f;
        for (int i = 0; i < 16; i++) ch[c][i] -= mid[c];
    }

    float wide = 0.0f;
    int dom = 0;
    for (int c = 0; c < nch; c++) {
        float lo = ch[c][0], hi = ch[c][0];
        for (int i = 1; i < 16; i++) {
            if (ch[c][i] < lo) lo = ch[c][i];
            if (ch[c][i] > hi) hi = ch[c][i];
        }
        if (hi - lo > wide) wide = hi - lo, dom = c;
    }
    if (wide < 1.0f) {
        encode_flat_u8(static_cast<int>(mid[0] + 0.5f), static_cast<int>(mid[1] + 0.5f),
                       static_cast<int>(mid[2] + 0.5f), static_cast<int>(mid[3] + 0.5f), out);
        return;
    }

    float along[16];
    for (int i = 0; i < 16; i++) along[i] = ch[dom][i];
    float way[4] = {};
    for (int turn = 0; turn < 2; turn++) {
        float norm = 0.0f;
        for (int c = 0; c < nch; c++) {
            float s = 0.0f;
            for (int i = 0; i < 16; i++) s += along[i] * ch[c][i];
            way[c] = s;
            norm += s < 0.0f ? -s : s;
        }
        if (norm < 1e-6f) {
            encode_flat_u8(static_cast<int>(mid[0] + 0.5f), static_cast<int>(mid[1] + 0.5f),
                           static_cast<int>(mid[2] + 0.5f), static_cast<int>(mid[3] + 0.5f), out);
            return;
        }
        const float inv = 1.0f / norm;
        for (int c = 0; c < nch; c++) way[c] *= inv;
        for (int i = 0; i < 16; i++) {
            float p = ch[0][i] * way[0] + ch[1][i] * way[1] + ch[2][i] * way[2];
            if (!opaque) p += ch[3][i] * way[3];
            along[i] = p;
        }
    }

    float t_min = along[0], t_max = along[0];
    for (int i = 1; i < 16; i++) {
        if (along[i] < t_min) t_min = along[i];
        if (along[i] > t_max) t_max = along[i];
    }
    const float inv_w2 = 1.0f / (way[0] * way[0] + way[1] * way[1] + way[2] * way[2] + way[3] * way[3]);
    float va[4], vb[4];
    for (int c = 0; c < 4; c++) {
        float a0 = mid[c] + t_min * inv_w2 * way[c];
        float b0 = mid[c] + t_max * inv_w2 * way[c];
        va[c] = a0 < 0.0f ? 0.0f : a0 > 255.0f ? 255.0f : a0;
        vb[c] = b0 < 0.0f ? 0.0f : b0 > 255.0f ? 255.0f : b0;
    }

    const End e0 = nearest_end_scalar(va);
    const End e1 = nearest_end_scalar(vb);
    float s0[4], step[4], span2 = 0.0f;
    for (int c = 0; c < 4; c++) {
        s0[c] = static_cast<float>(e0.c[c] * 2 + e0.low);
        step[c] = static_cast<float>(e1.c[c] * 2 + e1.low) - s0[c];
        span2 += step[c] * step[c];
    }
    uint64_t tones = 0;
    if (span2 > 0.0f) {
        const float k = 64.0f / span2;
        float by[4], bias = 0.5f;
        for (int c = 0; c < 4; c++) {
            by[c] = step[c] * k;
            bias += (mid[c] - s0[c]) * by[c];
        }
        for (int i = 0; i < 16; i++) {
            float t = ch[0][i] * by[0] + ch[1][i] * by[1] + ch[2][i] * by[2] + bias;
            if (!opaque) t += ch[3][i] * by[3];
            const int w = t <= 0.0f ? 0 : t >= 64.0f ? 64 : static_cast<int>(t);
            const uint64_t idx = static_cast<uint64_t>((w * 15 + 26) >> 6);
            tones |= idx << (4 * i);
        }
    }
    write_mode6(e0, e1, tones, out);
}

#endif

inline void encode_block_4x4(const uint32_t px[16], bool straight_in, uint8_t out[16]) {
#ifdef __SSE4_1__
    const __m128i r0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(px + 0));
    const __m128i r1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(px + 4));
    const __m128i r2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(px + 8));
    const __m128i r3 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(px + 12));
    encode_rows_sse(r0, r1, r2, r3, straight_in, out);
#else
    encode_block_scalar(px, straight_in, out);
#endif
}

}

void bc7_encode(const uint32_t px[16], uint8_t out[16]) { encode_block_4x4(px, false, out); }
void bc7_encode_straight(const uint32_t px[16], uint8_t out[16]) { encode_block_4x4(px, true, out); }

void bc7_fill_transparent_tile_4kb(uint8_t dst_sw4kb[4096]) {
#ifdef __SSE4_1__
    const __m128i blk = _mm_setr_epi32(0x40, 0, 0, 0);
    for (int off = 0; off < 4096; off += 64) {
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst_sw4kb + off + 0), blk);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst_sw4kb + off + 16), blk);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst_sw4kb + off + 32), blk);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst_sw4kb + off + 48), blk);
    }
#else
    memset(dst_sw4kb, 0, 4096);
    for (int off = 0; off < 4096; off += 16) dst_sw4kb[off] = 0x40;
#endif
}

bool bc7_tile_is_empty(const uint32_t* px, int stride_px, int valid_w, int valid_h, uint32_t flags) {
    if (!px || valid_w <= 0 || valid_h <= 0 || stride_px < valid_w) return true;
    const bool straight_in = (flags & kBc7Straight) != 0;
#ifdef __SSE4_1__
    __m128i acc = _mm_setzero_si128();
    const int vec_w = valid_w & ~3;
    uint32_t tail = 0;
    for (int y = 0; y < valid_h; y++) {
        const uint32_t* const row = px + static_cast<size_t>(y) * static_cast<size_t>(stride_px);
        int x = 0;
        for (; x < vec_w; x += 4) acc = _mm_or_si128(acc, _mm_loadu_si128(reinterpret_cast<const __m128i*>(row + x)));
        for (; x < valid_w; x++) tail |= row[x];
    }
    acc = _mm_or_si128(acc, _mm_set1_epi32(static_cast<int>(tail)));
    if (straight_in) {
        const __m128i alpha_mask = _mm_set1_epi32(static_cast<int>(0xff000000u));
        return _mm_testz_si128(acc, alpha_mask) != 0;
    }
    return _mm_testz_si128(acc, acc) != 0;
#else
    uint32_t any = 0;
    for (int y = 0; y < valid_h; y++) {
        const uint32_t* const row = px + static_cast<size_t>(y) * static_cast<size_t>(stride_px);
        for (int x = 0; x < valid_w; x++) any |= row[x];
    }
    return straight_in ? ((any >> 24) == 0) : (any == 0);
#endif
}

bool bc7_encode_tile_64x64_sw4kb(const uint32_t* px, int stride_px, int valid_w, int valid_h,
                                 uint8_t dst_sw4kb[4096], uint32_t flags) {
    if (valid_w > 64) valid_w = 64;
    if (valid_h > 64) valid_h = 64;
    if (bc7_tile_is_empty(px, stride_px, valid_w, valid_h, flags)) return false;

    const bool straight_in = (flags & kBc7Straight) != 0;
    const size_t stride = static_cast<size_t>(stride_px);

    for (int lby = 0; lby < 16; lby++) {
        const int y0 = lby * 4;
        const bool y_inside = (y0 + 4 <= valid_h);
        for (int lbx = 0; lbx < 16; lbx++) {
            const int x0 = lbx * 4;
            uint8_t* const out = dst_sw4kb + kSw4kb.off[lby * 16 + lbx];
            if (y_inside && x0 + 4 <= valid_w) {
                const uint32_t* const p = px + static_cast<size_t>(y0) * stride + x0;
#ifdef __SSE4_1__
                const __m128i r0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p));
                const __m128i r1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + stride));
                const __m128i r2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + stride * 2));
                const __m128i r3 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + stride * 3));
                encode_rows_sse(r0, r1, r2, r3, straight_in, out);
#else
                uint32_t blk[16];
                memcpy(blk + 0, p, 16);
                memcpy(blk + 4, p + stride, 16);
                memcpy(blk + 8, p + stride * 2, 16);
                memcpy(blk + 12, p + stride * 3, 16);
                encode_block_scalar(blk, straight_in, out);
#endif
                continue;
            }
            // Past the 1px border pad beyond active viewport: pure transparent.
            if (x0 > valid_w || y0 > valid_h) {
                memcpy(out, kTransparentBlock, 16);
                continue;
            }
            // Partial or immediate edge block: clamp-replicate screen edge pixel so bilinear
            // filtering at the right/bottom edge of the screen never bleeds garbage or dark strips.
            uint32_t blk[16];
            for (int dy = 0; dy < 4; dy++) {
                const int sy = (y0 + dy < valid_h) ? (y0 + dy) : (valid_h - 1);
                const uint32_t* const row = px + static_cast<size_t>(sy) * stride;
                for (int dx = 0; dx < 4; dx++) {
                    const int sx = (x0 + dx < valid_w) ? (x0 + dx) : (valid_w - 1);
                    blk[dy * 4 + dx] = row[sx];
                }
            }
            encode_block_4x4(blk, straight_in, out);
        }
    }
    return true;
}

void bc7_decode(const uint8_t in[16], uint32_t px[16]) {
    if ((in[0] & 0x7fu) != 0x40u) {
        memset(px, 0, 16 * sizeof(uint32_t));
        return;
    }
    Bits r{};
    memcpy(r.v, in, 16);
    r.at = 7;
    End e[2];
    for (int c = 0; c < 4; c++) {
        e[0].c[c] = static_cast<int>(r.get(7));
        e[1].c[c] = static_cast<int>(r.get(7));
    }
    e[0].low = static_cast<int>(r.get(1));
    e[1].low = static_cast<int>(r.get(1));
    for (int i = 0; i < 16; i++) {
        const int w = kWeight[r.get(i ? 4 : 3)];
        uint32_t p = 0;
        for (int c = 0; c < 4; c++) {
            const uint32_t v = static_cast<uint32_t>((value(e[0], c) * (64 - w) + value(e[1], c) * w + 32) >> 6);
            p |= v << (c == 3 ? 24 : 16 - 8 * c);
        }
        px[i] = p;
    }
}

void bc7_decode_tile_64x64_sw4kb(const uint8_t src_sw4kb[4096], uint32_t* dst_argb, int stride_px,
                                 int valid_w, int valid_h) {
    if (!src_sw4kb || !dst_argb || valid_w <= 0 || valid_h <= 0 || stride_px < valid_w) return;
    if (valid_w > 64) valid_w = 64;
    if (valid_h > 64) valid_h = 64;
    const size_t stride = static_cast<size_t>(stride_px);
    for (int lby = 0; lby < 16; lby++) {
        const int y0 = lby * 4;
        if (y0 >= valid_h) break;
        const int copy_h = (valid_h - y0 < 4) ? (valid_h - y0) : 4;
        for (int lbx = 0; lbx < 16; lbx++) {
            const int x0 = lbx * 4;
            if (x0 >= valid_w) break;
            const int copy_w = (valid_w - x0 < 4) ? (valid_w - x0) : 4;
            uint32_t blk[16];
            bc7_decode(src_sw4kb + kSw4kb.off[lby * 16 + lbx], blk);
            for (int dy = 0; dy < copy_h; dy++) {
                memcpy(dst_argb + static_cast<size_t>(y0 + dy) * stride + x0, blk + dy * 4,
                       static_cast<size_t>(copy_w) * sizeof(uint32_t));
            }
        }
    }
}

}
}
