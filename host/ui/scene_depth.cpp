// VIModLoader. Copyright (C) 2026 flashierpeak. GPL-3.0: see LICENSE.
// https://github.com/flashierpeak/VIModLoader
#include "scene_depth.h"

#include <emmintrin.h>
#include <string.h>

#include "texobj.h"

#ifdef VP_PS5
#include "host_depth.h"
#endif

namespace vp {
namespace ui {
namespace {

// GTA VI grcRenderTarget / grcTextureView / grcTexture offsets (verified in eboot_01003001.bin
// and shared with host/ui/texobj.h & host/ui/own_tex.cpp).
constexpr size_t kWrapperTex   = 0x08;  // grcRenderTarget+0x08 / grcTextureView+0x08 -> grcTexture*
constexpr size_t kTexDim       = 0x3e;  // uint8_t dimension (1 = 2D)
constexpr size_t kTexMipCount  = 0x42;  // uint8_t total mip levels (1..15)
constexpr size_t kTexObjProbe  = 0x80;  // Minimum readable byte span of grcTexture (covers +0x78 card ptr)

// DXGI_FORMAT values acceptable for 32-bit float Reverse-Z depth textures.
constexpr uint8_t kDxgiR32Typeless = 39u;
constexpr uint8_t kDxgiD32Float    = 40u;
constexpr uint8_t kDxgiR32Float    = 41u;

// RDNA2 (GFX10) SQ_IMG_RSRC_WORD3 / WORD6 / WORD7 fields (verified at 0x14ef080..0x14ecf13):
//   WORD3[24:20] = SW_MODE, WORD3[31:28] = TYPE (9 = 2D)
//   WORD6[31:24] = META_DATA_ADDRESS[15:8], WORD7[31:0] = META_DATA_ADDRESS[47:16]
// Uncompressed surfaces (no HTILE / no DCC) have META_DATA_ADDRESS == 0.
constexpr uint32_t kCardSwModeMask = 0x1fu;

constexpr uint32_t kMaxDepthDim  = 8192u;
constexpr uint32_t kMinDepthDim  = 32u;
constexpr uint32_t kMaxMips      = 15u;
constexpr uint32_t kTileSide     = 64u;
constexpr uint32_t kTileShift    = 6u;

SceneDepthReadFn g_readable = nullptr;
bool g_has_override = false;
SceneDepthDesc g_override{};

inline bool canonical_ptr(uint64_t p) {
    return p >= 0x10000ull && !(p >> 47) && (p & 7ull) == 0ull;
}

inline bool canonical_data_ptr(uint64_t p) {
    return p >= 0x10000ull && !(p >> 47) && (p & 3ull) == 0ull;
}

template <class T>
inline T read_at(uint64_t addr) {
    T v;
    memcpy(&v, reinterpret_cast<const void*>(addr), sizeof v);
    return v;
}

inline bool finite_f(float x) {
    uint32_t bits = 0u;
    memcpy(&bits, &x, sizeof bits);
    return (bits & 0x7f800000u) != 0x7f800000u;
}

inline float sanitize_rev_z(float z) {
    // NaN fails both comparisons; clamp out-of-range / sky / negative to 0.0f (far)
    // and values slightly > 1.0f (never expected on valid Reverse-Z) safely to 0.0f
    // so corrupted/unexpected floats can never erase geometry.
    if (z > 0.0f && z <= 1.0f) return z;
    return 0.0f;
}

inline uint32_t align_up_u32(uint32_t v, uint32_t a) {
    return (v + a - 1u) & ~(a - 1u);
}

inline bool is_32f_depth_dxgi(uint8_t fmt) {
    return fmt == kDxgiR32Float || fmt == kDxgiD32Float || fmt == kDxgiR32Typeless;
}

inline float load_texel_32f(const uint8_t* mip0, uint32_t x, uint32_t y,
                            uint32_t aligned_w, uint32_t sw_mode) {
    const uint32_t off = scene_depth_swizzle_offset_32bpp(x, y, aligned_w, sw_mode);
    float z = 0.0f;
    memcpy(&z, mip0 + off, sizeof z);
    return z;
}

// Fast micro-tile walker for SW_256B_S (sw_mode == 1, GTA VI's depth_pyramid format).
// In 32bpp SW_256B_S (8x8 = 256B):
//   bit2=x0, bit3=x1, bit4=y0, bit5=y1, bit6=y2, bit7=x2.
// Therefore each half-row (x=0..3 and x=4..7) of an 8x8 micro-tile is a CONTIGUOUS
// 16-byte aligned float[4] vector! Walking each touched 8x8 micro-tile ONCE into an
// L1-resident scratch grid avoids redundant Garlic reads across screen pixels.
void untile_rect_sw256b_s(const uint8_t* mip0, uint32_t aligned_w,
                          uint32_t sx0, uint32_t sy0, uint32_t span_x, uint32_t span_y,
                          float* dst, uint32_t dst_stride) {
    const uint32_t tiles_across = aligned_w >> 3;
    const uint32_t sx1 = sx0 + span_x;
    const uint32_t sy1 = sy0 + span_y;
    const uint32_t mtx0 = sx0 >> 3;
    const uint32_t mty0 = sy0 >> 3;
    const uint32_t mtx1 = (sx1 - 1u) >> 3;
    const uint32_t mty1 = (sy1 - 1u) >> 3;

    for (uint32_t mty = mty0; mty <= mty1; mty++) {
        const uint32_t tile_y_base = mty << 3;
        const uint32_t ry0 = (sy0 > tile_y_base) ? (sy0 - tile_y_base) : 0u;
        const uint32_t ry1 = (sy1 < tile_y_base + 8u) ? (sy1 - tile_y_base) : 8u;
        const uint32_t row_tile_base = mty * tiles_across;

        for (uint32_t mtx = mtx0; mtx <= mtx1; mtx++) {
            const uint32_t tile_x_base = mtx << 3;
            const uint32_t rx0 = (sx0 > tile_x_base) ? (sx0 - tile_x_base) : 0u;
            const uint32_t rx1 = (sx1 < tile_x_base + 8u) ? (sx1 - tile_x_base) : 8u;
            const uint8_t* const mt = mip0 + static_cast<size_t>(row_tile_base + mtx) * 256u;

            // Left half of 8x8 micro-tile: rx in [0..4), stored at mt + ry * 16 + rx * 4
            if (rx0 < 4u) {
                const uint32_t lx1 = rx1 < 4u ? rx1 : 4u;
                const bool full_quad = (rx0 == 0u && lx1 == 4u);
                for (uint32_t ry = ry0; ry < ry1; ry++) {
                    const uint8_t* const src = mt + (ry << 4);
                    float* const row_dst = dst + (tile_y_base + ry - sy0) * dst_stride;
                    if (full_quad) {
                        alignas(16) float q[4];
                        _mm_store_ps(q, _mm_loadu_ps(reinterpret_cast<const float*>(src)));
                        const uint32_t dx0 = tile_x_base - sx0;
                        row_dst[dx0 + 0u] = sanitize_rev_z(q[0]);
                        row_dst[dx0 + 1u] = sanitize_rev_z(q[1]);
                        row_dst[dx0 + 2u] = sanitize_rev_z(q[2]);
                        row_dst[dx0 + 3u] = sanitize_rev_z(q[3]);
                    } else {
                        for (uint32_t rx = rx0; rx < lx1; rx++) {
                            float z = 0.0f;
                            memcpy(&z, src + (rx << 2), sizeof z);
                            row_dst[(tile_x_base + rx) - sx0] = sanitize_rev_z(z);
                        }
                    }
                }
            }

            // Right half of 8x8 micro-tile: rx in [4..8), stored at mt + 128 + ry * 16 + (rx - 4) * 4
            if (rx1 > 4u) {
                const uint32_t lx0 = rx0 > 4u ? rx0 : 4u;
                const bool full_quad = (lx0 == 4u && rx1 == 8u);
                for (uint32_t ry = ry0; ry < ry1; ry++) {
                    const uint8_t* const src = mt + 128u + (ry << 4);
                    float* const row_dst = dst + (tile_y_base + ry - sy0) * dst_stride;
                    if (full_quad) {
                        alignas(16) float q[4];
                        _mm_store_ps(q, _mm_loadu_ps(reinterpret_cast<const float*>(src)));
                        const uint32_t dx0 = (tile_x_base + 4u) - sx0;
                        row_dst[dx0 + 0u] = sanitize_rev_z(q[0]);
                        row_dst[dx0 + 1u] = sanitize_rev_z(q[1]);
                        row_dst[dx0 + 2u] = sanitize_rev_z(q[2]);
                        row_dst[dx0 + 3u] = sanitize_rev_z(q[3]);
                    } else {
                        for (uint32_t rx = lx0; rx < rx1; rx++) {
                            float z = 0.0f;
                            memcpy(&z, src + ((rx - 4u) << 2), sizeof z);
                            row_dst[(tile_x_base + rx) - sx0] = sanitize_rev_z(z);
                        }
                    }
                }
            }
        }
    }
}

void untile_rect_generic(const uint8_t* mip0, uint32_t aligned_w, uint32_t sw_mode,
                         uint32_t sx0, uint32_t sy0, uint32_t span_x, uint32_t span_y,
                         float* dst, uint32_t dst_stride) {
    if (sw_mode == kDepthSwLinear) {
        for (uint32_t dy = 0u; dy < span_y; dy++) {
            const uint8_t* const row = mip0 + static_cast<size_t>((sy0 + dy) * aligned_w + sx0) * 4u;
            float* const out = dst + dy * dst_stride;
            for (uint32_t dx = 0u; dx < span_x; dx++) {
                float z = 0.0f;
                memcpy(&z, row + (dx << 2), sizeof z);
                out[dx] = sanitize_rev_z(z);
            }
        }
        return;
    }
    for (uint32_t dy = 0u; dy < span_y; dy++) {
        const uint32_t sy = sy0 + dy;
        float* const out = dst + dy * dst_stride;
        for (uint32_t dx = 0u; dx < span_x; dx++) {
            out[dx] = sanitize_rev_z(load_texel_32f(mip0, sx0 + dx, sy, aligned_w, sw_mode));
        }
    }
}

// Freestanding mini string builder helpers (zero <stdio.h> dependency in PS5 blob).
struct StrOut {
    char* p;
    size_t n;
    size_t cap;
    void ch(char c) {
        if (n + 1u < cap) p[n++] = c;
    }
    void str(const char* s) {
        while (s && *s) ch(*s++);
    }
    void u64_dec(uint64_t v) {
        char tmp[24];
        size_t len = 0u;
        do {
            tmp[len++] = static_cast<char>('0' + (v % 10u));
            v /= 10u;
        } while (v != 0u);
        while (len > 0u) ch(tmp[--len]);
    }
    void u64_hex(uint64_t v) {
        static constexpr char kHex[] = "0123456789abcdef";
        char tmp[16];
        size_t len = 0u;
        do {
            tmp[len++] = kHex[v & 0xfu];
            v >>= 4;
        } while (v != 0u);
        str("0x");
        while (len > 0u) ch(tmp[--len]);
    }
    void fixed2(float v) {
        if (!finite_f(v)) {
            str("nan");
            return;
        }
        if (v < 0.0f) {
            ch('-');
            v = -v;
        }
        const uint64_t scaled = static_cast<uint64_t>(v * 100.0f + 0.5f);
        u64_dec(scaled / 100u);
        ch('.');
        const uint64_t frac = scaled % 100u;
        ch(static_cast<char>('0' + (frac / 10u)));
        ch(static_cast<char>('0' + (frac % 10u)));
    }
    void fixed4(float v) {
        if (!finite_f(v)) {
            str("nan");
            return;
        }
        if (v < 0.0f) {
            ch('-');
            v = -v;
        }
        const uint64_t scaled = static_cast<uint64_t>(v * 10000.0f + 0.5f);
        u64_dec(scaled / 10000u);
        ch('.');
        const uint64_t frac = scaled % 10000u;
        ch(static_cast<char>('0' + ((frac / 1000u) % 10u)));
        ch(static_cast<char>('0' + ((frac / 100u) % 10u)));
        ch(static_cast<char>('0' + ((frac / 10u) % 10u)));
        ch(static_cast<char>('0' + (frac % 10u)));
    }
    void finish() {
        if (cap > 0u) p[n < cap ? n : cap - 1u] = '\0';
    }
};

#if defined(VP_PS5) && defined(VP_DEPTH_PYRAMID_RT) && (VP_DEPTH_PYRAMID_RT != 0)
bool read_active_viewport_rect(SceneDepthReadFn readable,
                               float* out_vp_w, float* out_vp_h,
                               float* out_near, float* out_far) {
    *out_vp_w = 0.0f;
    *out_vp_h = 0.0f;
    *out_near = 0.15f;
    *out_far = 10000.0f;
#if defined(VP_DEPTH_VIEWPORTS) && (VP_DEPTH_VIEWPORTS != 0)
    uint64_t rend_slot_va = VP_DEPTH_VP_SLOT;
    uint64_t game_slot_va = VP_DEPTH_VP_GAME_SLOT;
    uint64_t vps_va = VP_DEPTH_VIEWPORTS;
    __asm__("" : "+r"(rend_slot_va), "+r"(game_slot_va), "+r"(vps_va));

    uint32_t primary = 0u;
    if (rend_slot_va && readable(rend_slot_va, 4u)) {
        primary = read_at<uint32_t>(rend_slot_va) & 1u;
    } else if (game_slot_va && readable(game_slot_va, 4u)) {
        primary = read_at<uint32_t>(game_slot_va) & 1u;
    }

    constexpr uint32_t kStride = 0x730u;
    for (uint32_t attempt = 0u; attempt < 2u; attempt++) {
        const uint32_t idx = primary ^ attempt;
        const uint64_t vp = vps_va + static_cast<uint64_t>(idx) * kStride;
        if (!readable(vp + 0x6d0u, 16u) || !readable(vp + 0x720u, 16u)) continue;
        float fr[4] = {};
        float rc[4] = {};
        memcpy(fr, reinterpret_cast<const void*>(vp + 0x6d0u), sizeof fr);
        memcpy(rc, reinterpret_cast<const void*>(vp + 0x720u), sizeof rc);
        if (!finite_f(rc[0]) || !finite_f(rc[1]) || rc[0] < 64.0f || rc[1] < 64.0f ||
            rc[0] > 8192.0f || rc[1] > 8192.0f) {
            continue;
        }
        *out_vp_w = rc[0];
        *out_vp_h = rc[1];
        if (finite_f(fr[0]) && fr[0] > 0.005f && fr[0] < 50.0f) *out_near = fr[0];
        if (finite_f(fr[1]) && fr[1] > *out_near + 1.0f && fr[1] < 200000.0f) *out_far = fr[1];
        return true;
    }
#else
    (void)readable;
#endif
    return false;
}
#endif

} // namespace

void scene_depth_install(SceneDepthReadFn readable) {
    g_readable = readable;
}

void scene_depth_set_override(const SceneDepthDesc* desc) {
    if (!desc) {
        g_has_override = false;
        g_override = SceneDepthDesc{};
        return;
    }
    g_override = *desc;
    g_has_override = true;
}

bool scene_depth_sw_supported(uint32_t sw_mode) {
    switch (sw_mode) {
        case kDepthSwLinear:
        case kDepthSw256BS:
        case kDepthSw256BD:
        case kDepthSw4KBS:
        case kDepthSw4KBD:
        case kDepthSw64KBS:
        case kDepthSw64KBD:
            return true;
        default:
            return false;
    }
}

void scene_depth_tile_dims_32bpp(uint32_t sw_mode, uint32_t* out_tile_w, uint32_t* out_tile_h) {
    uint32_t tw = 1u, th = 1u;
    switch (sw_mode) {
        case kDepthSwLinear: tw = 64u;  th = 1u;   break; // AgcCore 0xa2258e0[2]: 64x1 (256B row pitch align)
        case kDepthSw256BS:
        case kDepthSw256BD:  tw = 8u;   th = 8u;   break; // AgcCore 0xa225b50[2]: 8x8  (256B)
        case kDepthSw4KBS:
        case kDepthSw4KBD:   tw = 32u;  th = 32u;  break; // AgcCore 0xa225a50[2]: 32x32 (4KB)
        case kDepthSw64KBS:
        case kDepthSw64KBD:  tw = 128u; th = 128u; break; // AgcCore 0xa225ad0[2]: 128x128 (64KB)
        default:             tw = 0u;   th = 0u;   break;
    }
    if (out_tile_w) *out_tile_w = tw;
    if (out_tile_h) *out_tile_h = th;
}

uint64_t scene_depth_mip0_layout_32bpp(uint32_t width, uint32_t height, uint32_t mips,
                                       uint32_t sw_mode, uint64_t* out_mip0_offset,
                                       uint64_t* out_mip0_bytes, uint32_t* out_aligned_w,
                                       uint32_t* out_aligned_h) {
    if (width == 0u || height == 0u || mips == 0u || mips > kMaxMips || !scene_depth_sw_supported(sw_mode)) {
        if (out_mip0_offset) *out_mip0_offset = 0u;
        if (out_mip0_bytes)  *out_mip0_bytes  = 0u;
        if (out_aligned_w)   *out_aligned_w   = 0u;
        if (out_aligned_h)   *out_aligned_h   = 0u;
        return 0u;
    }

    uint32_t tw = 0u, th = 0u;
    scene_depth_tile_dims_32bpp(sw_mode, &tw, &th);
    const uint32_t aw0 = align_up_u32(width, tw);
    const uint32_t ah0 = align_up_u32(height, th);
    const uint64_t mip0_sz = static_cast<uint64_t>(aw0) * static_cast<uint64_t>(ah0) * 4ull;

    if (out_aligned_w) *out_aligned_w = aw0;
    if (out_aligned_h) *out_aligned_h = ah0;
    if (out_mip0_bytes) *out_mip0_bytes = mip0_sz;

    if (mips == 1u) {
        if (out_mip0_offset) *out_mip0_offset = 0u;
        return mip0_sz;
    }

    // Sony libSceAgcCore (0x014efc20) reverse-mip layout: smallest mip / tail at offset 0, mip 0 at END.
    if (sw_mode == kDepthSwLinear || sw_mode == kDepthSw256BS || sw_mode == kDepthSw256BD) {
        // Verified directly from 0x014eff6e..0x014f0088 (Linear) and 0x014f0121..0x014f01c9 (256B):
        // no packed mip tail; every level m = mips-1 down to 0 is laid out sequentially.
        uint64_t offset = 0u;
        for (uint32_t m = mips - 1u; m > 0u; m--) {
            // Exact match to 0x014f0172: ceil(dim / 2^m) = ((dim - 1) >> m) + 1
            const uint32_t mw = ((width - 1u) >> m) + 1u;
            const uint32_t mh = ((height - 1u) >> m) + 1u;
            const uint32_t aw = align_up_u32(mw, tw);
            const uint32_t ah = align_up_u32(mh, th);
            offset += static_cast<uint64_t>(aw) * static_cast<uint64_t>(ah) * 4ull;
        }
        if (out_mip0_offset) *out_mip0_offset = offset;
        return offset + mip0_sz;
    }

    // SW_4KB_S/D (max_tail = 8, 4KB tail tile) and SW_64KB_S/D (max_tail = 12, 64KB tail tile).
    const uint64_t tile_bytes = static_cast<uint64_t>(tw) * static_cast<uint64_t>(th) * 4ull;
    const uint32_t max_tail = (tile_bytes == 4096ull) ? 8u : 12u;
    uint32_t tail_start = mips;
    for (uint32_t m = 0u; m < mips; m++) {
        const uint32_t mw = ((width - 1u) >> m) + 1u;
        const uint32_t mh = ((height - 1u) >> m) + 1u;
        if (mw <= (tw >> 1) && mh <= th && (mips - m) <= max_tail) {
            tail_start = m;
            break;
        }
    }
    uint64_t offset = (tail_start < mips) ? tile_bytes : 0ull;
    if (tail_start == 0u) {
        // Mip 0 itself lives inside the single tail tile (not expected for scene depth, handle cleanly).
        if (out_mip0_offset) *out_mip0_offset = 0u;
        if (out_mip0_bytes) *out_mip0_bytes = tile_bytes;
        return tile_bytes;
    }
    for (uint32_t m = tail_start - 1u; m > 0u; m--) {
        const uint32_t mw = ((width - 1u) >> m) + 1u;
        const uint32_t mh = ((height - 1u) >> m) + 1u;
        const uint32_t aw = align_up_u32(mw, tw);
        const uint32_t ah = align_up_u32(mh, th);
        offset += static_cast<uint64_t>(aw) * static_cast<uint64_t>(ah) * 4ull;
    }
    if (out_mip0_offset) *out_mip0_offset = offset;
    return offset + mip0_sz;
}

uint32_t scene_depth_swizzle_offset_32bpp(uint32_t x, uint32_t y, uint32_t aligned_w, uint32_t sw_mode) {
    // Verified bit-for-bit against Mesa addrlib GFX10 (PATTERNS_4K[2] & PATTERNS_64K[2]),
    // Microsoft D3D12 Standard Swizzle 32bpp (xBytesMask=0xAA8F, yMask=0x5570),
    // host/ui/texobj.h, and Sony libSceAgcCore tables (0xa2258e0..0xa225b90).
    switch (sw_mode) {
        case kDepthSwLinear:
            return (y * aligned_w + x) << 2;

        case kDepthSw256BS: {
            // 8x8 tile (256B): [byte0, byte1, x0, x1, y0, y1, y2, x2]
            const uint32_t tile_idx = (y >> 3) * (aligned_w >> 3) + (x >> 3);
            const uint32_t in_tile = ((x & 3u) << 2) | ((y & 7u) << 4) | ((x & 4u) << 5);
            return (tile_idx << 8) | in_tile;
        }

        case kDepthSw256BD: {
            // 8x8 tile (256B): [byte0, byte1, x0, x1, y0, y1, x2, y2]
            const uint32_t tile_idx = (y >> 3) * (aligned_w >> 3) + (x >> 3);
            const uint32_t in_tile = ((x & 3u) << 2) | ((y & 3u) << 4) | ((x & 4u) << 4) | ((y & 4u) << 5);
            return (tile_idx << 8) | in_tile;
        }

        case kDepthSw4KBS: {
            // 32x32 tile (4KB): [b0, b1, x0, x1, y0, y1, y2, x2, y3, x3, y4, x4]
            const uint32_t tile_idx = (y >> 5) * (aligned_w >> 5) + (x >> 5);
            const uint32_t in_tile = ((x & 3u) << 2)  | ((y & 7u) << 4)  | ((x & 4u) << 5) |
                                     ((y & 8u) << 5)  | ((x & 8u) << 6)  |
                                     ((y & 16u) << 6) | ((x & 16u) << 7);
            return (tile_idx << 12) | in_tile;
        }

        case kDepthSw4KBD: {
            // 32x32 tile (4KB): [b0, b1, x0, x1, y0, y1, x2, y2, y3, x3, y4, x4]
            const uint32_t tile_idx = (y >> 5) * (aligned_w >> 5) + (x >> 5);
            const uint32_t in_tile = ((x & 3u) << 2)  | ((y & 3u) << 4)  | ((x & 4u) << 4) | ((y & 4u) << 5) |
                                     ((y & 8u) << 5)  | ((x & 8u) << 6)  |
                                     ((y & 16u) << 6) | ((x & 16u) << 7);
            return (tile_idx << 12) | in_tile;
        }

        case kDepthSw64KBS: {
            // 128x128 tile (64KB): [b0, b1, x0, x1, y0, y1, y2, x2, y3, x3, y4, x4, y5, x5, y6, x6]
            const uint32_t tile_idx = (y >> 7) * (aligned_w >> 7) + (x >> 7);
            const uint32_t in_tile = ((x & 3u) << 2)  | ((y & 7u) << 4)  | ((x & 4u) << 5) |
                                     ((y & 8u) << 5)  | ((x & 8u) << 6)  |
                                     ((y & 16u) << 6) | ((x & 16u) << 7) |
                                     ((y & 32u) << 7) | ((x & 32u) << 8) |
                                     ((y & 64u) << 8) | ((x & 64u) << 9);
            return (tile_idx << 16) | in_tile;
        }

        case kDepthSw64KBD: {
            // 128x128 tile (64KB): [b0, b1, x0, x1, y0, y1, x2, y2, y3, x3, y4, x4, y5, x5, y6, x6]
            const uint32_t tile_idx = (y >> 7) * (aligned_w >> 7) + (x >> 7);
            const uint32_t in_tile = ((x & 3u) << 2)  | ((y & 3u) << 4)  | ((x & 4u) << 4) | ((y & 4u) << 5) |
                                     ((y & 8u) << 5)  | ((x & 8u) << 6)  |
                                     ((y & 16u) << 6) | ((x & 16u) << 7) |
                                     ((y & 32u) << 7) | ((x & 32u) << 8) |
                                     ((y & 64u) << 8) | ((x & 64u) << 9);
            return (tile_idx << 16) | in_tile;
        }

        default:
            return 0u;
    }
}

bool scene_depth_acquire_from_objects(uint64_t rt_or_srv_va, uint64_t main_dsv_va,
                                      float vp_w, float vp_h, float near_p, float far_p,
                                      SceneDepthReadFn readable, SceneDepthDesc* out) {
    if (!out) return false;
    *out = SceneDepthDesc{};
    out->active_u_scale = 1.0f;
    out->active_v_scale = 1.0f;
    out->near_plane = (finite_f(near_p) && near_p > 0.005f && near_p < 50.0f) ? near_p : 0.15f;
    out->far_plane  = (finite_f(far_p)  && far_p > out->near_plane + 1.0f && far_p < 200000.0f) ? far_p : 10000.0f;

    if (!readable) {
        out->fail_reason = kDepthFailNoReader;
        return false;
    }
    if (!canonical_ptr(rt_or_srv_va)) {
        out->fail_reason = kDepthFailNullPtr;
        return false;
    }
    if (!readable(rt_or_srv_va, 0x10u)) {
        out->fail_reason = kDepthFailUnreadable;
        return false;
    }

    const uint64_t tex_va = read_at<uint64_t>(rt_or_srv_va + kWrapperTex);
    if (!canonical_ptr(tex_va)) {
        out->fail_reason = kDepthFailNullPtr;
        return false;
    }
    if (!readable(tex_va, kTexObjProbe)) {
        out->fail_reason = kDepthFailUnreadable;
        return false;
    }

    const uint64_t pixels_va = read_at<uint64_t>(tex_va + kTexPixels);
    const uint16_t tex_w     = read_at<uint16_t>(tex_va + kTexWidth);
    const uint16_t tex_h     = read_at<uint16_t>(tex_va + kTexHeight);
    const uint8_t  tex_dim   = read_at<uint8_t>(tex_va + kTexDim);
    const uint8_t  tex_fmt   = read_at<uint8_t>(tex_va + kTexFormat);
    const uint8_t  tex_mips  = read_at<uint8_t>(tex_va + kTexMipCount);
    const uint32_t tex_bytes = read_at<uint32_t>(tex_va + kTexBytes);
    const uint64_t card_va   = read_at<uint64_t>(tex_va + kTexCard);

    out->base_va     = pixels_va;
    out->width       = tex_w;
    out->height      = tex_h;
    out->dxgi_format = tex_fmt;
    out->mip_count   = tex_mips;
    out->bpp         = 4u;

    if (tex_dim != 1u || !is_32f_depth_dxgi(tex_fmt) ||
        tex_w < kMinDepthDim || tex_w > kMaxDepthDim ||
        tex_h < kMinDepthDim || tex_h > kMaxDepthDim ||
        tex_mips == 0u || tex_mips > kMaxMips) {
        out->fail_reason = kDepthFailBadMeta;
        return false;
    }

    if (!canonical_ptr(card_va) || (card_va & 15ull) != 0ull) {
        out->fail_reason = kDepthFailBadMeta;
        return false;
    }
    if (!readable(card_va, kCardWords * sizeof(uint32_t))) {
        out->fail_reason = kDepthFailUnreadable;
        return false;
    }

    uint32_t card[kCardWords] = {};
    memcpy(card, reinterpret_cast<const void*>(card_va), sizeof card);

    const uint64_t c_pixels = card_pixels(card);
    const uint32_t c_width  = card_width(card);
    const uint32_t c_height = card_height(card);
    const uint32_t c_sw     = (card[3] >> kOrderAt) & kCardSwModeMask;
    const uint32_t c_kind   = (card[3] >> kKindAt) & 0xfu;
    const uint64_t c_meta   = (static_cast<uint64_t>(card[7]) << 16) |
                              static_cast<uint64_t>((card[6] >> 16) & 0xff00u);

    out->sw_mode = static_cast<uint8_t>(c_sw);

    if (c_kind != kCardFlat || c_width != tex_w || c_height != tex_h) {
        out->fail_reason = kDepthFailBadMeta;
        return false;
    }
    if (c_meta != 0ull) {
        out->fail_reason = kDepthFailCompressed;
        return false;
    }
    if (!scene_depth_sw_supported(c_sw)) {
        out->fail_reason = kDepthFailBadSwizzle;
        return false;
    }

    uint64_t calc_mip0_off = 0u;
    uint64_t calc_mip0_sz  = 0u;
    uint32_t aligned_w     = 0u;
    uint32_t aligned_h     = 0u;
    const uint64_t calc_total = scene_depth_mip0_layout_32bpp(
        tex_w, tex_h, tex_mips, c_sw, &calc_mip0_off, &calc_mip0_sz, &aligned_w, &aligned_h);
    if (calc_total == 0u || calc_mip0_sz == 0u) {
        out->fail_reason = kDepthFailBadLayout;
        return false;
    }

    const uint64_t base_va = canonical_data_ptr(pixels_va) ? pixels_va : c_pixels;
    if (!canonical_data_ptr(base_va)) {
        out->fail_reason = kDepthFailNullPtr;
        return false;
    }

    uint64_t mip0_off = calc_mip0_off;
    if (tex_bytes != 0u) {
        if (tex_bytes == calc_mip0_sz) {
            mip0_off = 0u;
        } else if (tex_bytes == calc_total) {
            mip0_off = calc_mip0_off;
        } else {
            uint32_t tw = 0u, th = 0u;
            scene_depth_tile_dims_32bpp(c_sw, &tw, &th);
            const uint64_t tile_bytes = static_cast<uint64_t>(tw) * static_cast<uint64_t>(th) * 4ull;
            if (static_cast<uint64_t>(tex_bytes) > calc_mip0_sz &&
                tile_bytes > 0u &&
                ((static_cast<uint64_t>(tex_bytes) - calc_mip0_sz) % tile_bytes) == 0u) {
                mip0_off = static_cast<uint64_t>(tex_bytes) - calc_mip0_sz;
            } else {
                out->fail_reason = kDepthFailBadLayout;
                return false;
            }
        }
    }

    // Validate T# base address matches either allocation base (standard AGC) or mip-0 base.
    if (canonical_data_ptr(pixels_va) && c_pixels != 0ull &&
        c_pixels != pixels_va && c_pixels != pixels_va + mip0_off) {
        out->fail_reason = kDepthFailBadMeta;
        return false;
    }
    out->base_va = base_va;

    const uint64_t mip0_va = (c_pixels == base_va + mip0_off) ? c_pixels : (base_va + mip0_off);
    if (mip0_va < base_va || !readable(mip0_va, calc_mip0_sz)) {
        out->fail_reason = kDepthFailUnreadable;
        return false;
    }

    // Optional DRS ratio from main scene depth target vs active grcViewport render rect.
    uint32_t main_w = 0u, main_h = 0u;
    if (canonical_ptr(main_dsv_va) && readable(main_dsv_va, 0x10u)) {
        const uint64_t mtex = read_at<uint64_t>(main_dsv_va + kWrapperTex);
        if (canonical_ptr(mtex) && readable(mtex + kTexWidth, 4u)) {
            main_w = read_at<uint16_t>(mtex + kTexWidth);
            main_h = read_at<uint16_t>(mtex + kTexHeight);
        }
    }
    out->main_w = main_w;
    out->main_h = main_h;

    if (finite_f(vp_w) && finite_f(vp_h) && vp_w >= 64.0f && vp_h >= 64.0f &&
        main_w >= 64u && main_h >= 64u &&
        vp_w <= static_cast<float>(main_w) + 0.5f &&
        vp_h <= static_cast<float>(main_h) + 0.5f) {
        float su = vp_w / static_cast<float>(main_w);
        float sv = vp_h / static_cast<float>(main_h);
        if (su < 0.25f) su = 0.25f; else if (su > 1.0f) su = 1.0f;
        if (sv < 0.25f) sv = 0.25f; else if (sv > 1.0f) sv = 1.0f;
        out->active_u_scale = su;
        out->active_v_scale = sv;
    }

    // 5-point content sanity probe across active UV rect:
    // guards against non-finite garbage or aliased HDR color / pointer buffers (> 1.05).
    const uint8_t* const mip0_ptr = reinterpret_cast<const uint8_t*>(mip0_va);
    static constexpr float kProbeUV[5][2] = {
        {0.50f, 0.50f},
        {0.25f, 0.50f},
        {0.75f, 0.50f},
        {0.50f, 0.25f},
        {0.50f, 0.75f},
    };
    const float eff_w = static_cast<float>(tex_w) * out->active_u_scale;
    const float eff_h = static_cast<float>(tex_h) * out->active_v_scale;
    float pmin = 2.0f;
    float pmax = -2.0f;
    float pcenter = 0.0f;
    for (int i = 0; i < 5; i++) {
        int32_t sx = static_cast<int32_t>(kProbeUV[i][0] * eff_w);
        int32_t sy = static_cast<int32_t>(kProbeUV[i][1] * eff_h);
        if (sx < 0) sx = 0;
        else if (static_cast<uint32_t>(sx) >= tex_w) sx = static_cast<int32_t>(tex_w - 1u);
        if (sy < 0) sy = 0;
        else if (static_cast<uint32_t>(sy) >= tex_h) sy = static_cast<int32_t>(tex_h - 1u);
        const float z = load_texel_32f(mip0_ptr, static_cast<uint32_t>(sx), static_cast<uint32_t>(sy),
                                       aligned_w, c_sw);
        if (!finite_f(z) || z < -0.05f || z > 1.05f) {
            out->probe_center = z;
            out->fail_reason = kDepthFailBadValues;
            return false;
        }
        if (i == 0) pcenter = z;
        if (z < pmin) pmin = z;
        if (z > pmax) pmax = z;
    }

    out->mip0_ptr     = mip0_ptr;
    out->mip0_offset  = mip0_off;
    out->mip0_bytes   = calc_mip0_sz;
    out->aligned_w    = aligned_w;
    out->aligned_h    = aligned_h;
    out->probe_center = pcenter;
    out->probe_min    = pmin;
    out->probe_max    = pmax;
    out->source       = kDepthSourcePyramid;
    out->fail_reason  = kDepthFailOk;
    out->valid        = 1u;
    return true;
}

bool scene_depth_acquire(SceneDepthDesc* out, SceneDepthReadFn readable) {
    if (!out) return false;
    if (g_has_override) {
        *out = g_override;
        return out->valid != 0u;
    }
    *out = SceneDepthDesc{};
    out->active_u_scale = 1.0f;
    out->active_v_scale = 1.0f;
    out->near_plane = 0.15f;
    out->far_plane = 10000.0f;

    SceneDepthReadFn const rd = readable ? readable : g_readable;
    if (!rd) {
        out->fail_reason = kDepthFailNoReader;
        return false;
    }

#if defined(VP_PS5) && defined(VP_DEPTH_PYRAMID_RT) && (VP_DEPTH_PYRAMID_RT != 0)
    // Load game VAs with an optimization barrier so clang emits exact 32-bit movable
    // immediates for tools/mover.py ASLR relocation (same idiom as host/core/camera.cpp).
    uint64_t pyr_rt_va  = VP_DEPTH_PYRAMID_RT;
    uint64_t pyr_srv_va = VP_DEPTH_PYRAMID_SRV;
    uint64_t main_va    = VP_DEPTH_MAIN_DSV;
    __asm__("" : "+r"(pyr_rt_va), "+r"(pyr_srv_va), "+r"(main_va));

    uint64_t wrapper_va = 0ull;
    if (pyr_rt_va && rd(pyr_rt_va, 8u)) {
        wrapper_va = read_at<uint64_t>(pyr_rt_va);
    }
    if (!canonical_ptr(wrapper_va) && pyr_srv_va && rd(pyr_srv_va, 8u)) {
        wrapper_va = read_at<uint64_t>(pyr_srv_va);
    }
    if (!canonical_ptr(wrapper_va)) {
        out->fail_reason = kDepthFailNullPtr;
        return false;
    }

    uint64_t main_dsv_obj = 0ull;
    if (main_va && rd(main_va, 8u)) {
        main_dsv_obj = read_at<uint64_t>(main_va);
    }

    float vp_w = 0.0f, vp_h = 0.0f, near_p = 0.15f, far_p = 10000.0f;
    read_active_viewport_rect(rd, &vp_w, &vp_h, &near_p, &far_p);

    return scene_depth_acquire_from_objects(wrapper_va, main_dsv_obj, vp_w, vp_h, near_p, far_p, rd, out);
#else
    out->fail_reason = kDepthFailUnsupported;
    return false;
#endif
}

void scene_depth_fill_tile(const SceneDepthDesc& d,
                           uint32_t screen_w, uint32_t screen_h,
                           uint32_t tile_x0, uint32_t tile_y0,
                           uint32_t tile_w, uint32_t tile_h,
                           float out_depth[64 * 64],
                           float z_bias) {
    if (!out_depth) return;
    if (!d.valid || !d.mip0_ptr || d.width == 0u || d.height == 0u ||
        d.aligned_w == 0u || screen_w == 0u || screen_h == 0u ||
        tile_w == 0u || tile_h == 0u || !scene_depth_sw_supported(d.sw_mode)) {
        memset(out_depth, 0, kTileSide * kTileSide * sizeof(float));
        return;
    }

    if (tile_w > kTileSide) tile_w = kTileSide;
    if (tile_h > kTileSide) tile_h = kTileSide;
    if (tile_x0 >= screen_w || tile_y0 >= screen_h) {
        memset(out_depth, 0, kTileSide * kTileSide * sizeof(float));
        return;
    }
    if (tile_x0 + tile_w > screen_w) tile_w = screen_w - tile_x0;
    if (tile_y0 + tile_h > screen_h) tile_h = screen_h - tile_y0;

    const float u_scale = (d.active_u_scale >= 0.25f && d.active_u_scale <= 1.0f) ? d.active_u_scale : 1.0f;
    const float v_scale = (d.active_v_scale >= 0.25f && d.active_v_scale <= 1.0f) ? d.active_v_scale : 1.0f;
    const float step_x  = (static_cast<float>(d.width)  * u_scale) / static_cast<float>(screen_w);
    const float step_y  = (static_cast<float>(d.height) * v_scale) / static_cast<float>(screen_h);
    const uint32_t max_sx = d.width - 1u;
    const uint32_t max_sy = d.height - 1u;

    // Precompute exact nearest-center depth coordinates for each screen column & row in this tile.
    uint32_t sx_map[kTileSide];
    uint32_t sy_map[kTileSide];
    for (uint32_t lx = 0u; lx < tile_w; lx++) {
        int32_t sx = static_cast<int32_t>((static_cast<float>(tile_x0 + lx) + 0.5f) * step_x);
        if (sx < 0) sx = 0;
        else if (static_cast<uint32_t>(sx) > max_sx) sx = static_cast<int32_t>(max_sx);
        sx_map[lx] = static_cast<uint32_t>(sx);
    }
    for (uint32_t ly = 0u; ly < tile_h; ly++) {
        int32_t sy = static_cast<int32_t>((static_cast<float>(tile_y0 + ly) + 0.5f) * step_y);
        if (sy < 0) sy = 0;
        else if (static_cast<uint32_t>(sy) > max_sy) sy = static_cast<int32_t>(max_sy);
        sy_map[ly] = static_cast<uint32_t>(sy);
    }

    const uint32_t sx0 = sx_map[0];
    const uint32_t sx1 = sx_map[tile_w - 1u];
    const uint32_t sy0 = sy_map[0];
    const uint32_t sy1 = sy_map[tile_h - 1u];
    const uint32_t span_x = (sx1 >= sx0) ? (sx1 - sx0 + 1u) : 1u;
    const uint32_t span_y = (sy1 >= sy0) ? (sy1 - sy0 + 1u) : 1u;
    const bool apply_bias = (finite_f(z_bias) && z_bias != 0.0f);

    if (span_x <= kTileSide && span_y <= kTileSide) {
        // Fast L1-cached path: untile the small source rectangle ONCE (typically ~34x30 texels = 4KB),
        // then expand into the 64x64 tile buffer with zero redundant Garlic reads!
        alignas(16) float scratch[kTileSide * kTileSide];
        if (d.sw_mode == kDepthSw256BS) {
            untile_rect_sw256b_s(d.mip0_ptr, d.aligned_w, sx0, sy0, span_x, span_y, scratch, span_x);
        } else {
            untile_rect_generic(d.mip0_ptr, d.aligned_w, d.sw_mode, sx0, sy0, span_x, span_y, scratch, span_x);
        }

        for (uint32_t ly = 0u; ly < tile_h; ly++) {
            const float* const srow = scratch + (sy_map[ly] - sy0) * span_x;
            float* const drow = out_depth + (ly << kTileShift);
            if (!apply_bias) {
                for (uint32_t lx = 0u; lx < tile_w; lx++) {
                    drow[lx] = srow[sx_map[lx] - sx0];
                }
            } else {
                for (uint32_t lx = 0u; lx < tile_w; lx++) {
                    float z = srow[sx_map[lx] - sx0];
                    if (z > 0.0f) {
                        z -= z_bias;
                        if (z < 0.0f) z = 0.0f;
                        else if (z > 1.0f) z = 1.0f;
                    }
                    drow[lx] = z;
                }
            }
            if (tile_w < kTileSide) {
                memset(drow + tile_w, 0, static_cast<size_t>(kTileSide - tile_w) * sizeof(float));
            }
        }
    } else {
        // General fallback when source resolution >> screen resolution (span > 64 texels).
        for (uint32_t ly = 0u; ly < tile_h; ly++) {
            const uint32_t sy = sy_map[ly];
            float* const drow = out_depth + (ly << kTileShift);
            for (uint32_t lx = 0u; lx < tile_w; lx++) {
                float z = sanitize_rev_z(load_texel_32f(d.mip0_ptr, sx_map[lx], sy, d.aligned_w, d.sw_mode));
                if (apply_bias && z > 0.0f) {
                    z -= z_bias;
                    if (z < 0.0f) z = 0.0f;
                    else if (z > 1.0f) z = 1.0f;
                }
                drow[lx] = z;
            }
            if (tile_w < kTileSide) {
                memset(drow + tile_w, 0, static_cast<size_t>(kTileSide - tile_w) * sizeof(float));
            }
        }
    }

    if (tile_h < kTileSide) {
        memset(out_depth + (tile_h << kTileShift), 0,
               static_cast<size_t>(kTileSide - tile_h) * kTileSide * sizeof(float));
    }
}

namespace {

inline int32_t floor_to_i32(float x) {
    const int32_t i = static_cast<int32_t>(x);
    return (x < static_cast<float>(i)) ? (i - 1) : i;
}

inline void resolve_lens(const SceneDepthDesc& d, float lens_x, float lens_y,
                         float* out_lx, float* out_ly) {
    if (finite_f(lens_x) && lens_x > 1e-6f && finite_f(lens_y) && lens_y >= 0.0f) {
        *out_lx = lens_x;
        *out_ly = lens_y;
        return;
    }
    const float near_p = (finite_f(d.near_plane) && d.near_plane > 1e-5f) ? d.near_plane : 0.15f;
    const float far_p  = (finite_f(d.far_plane)  && d.far_plane > near_p + 1e-3f) ? d.far_plane : 10000.0f;
    *out_lx = (near_p * far_p) / (far_p - near_p);
    *out_ly = 1.0f / far_p;
}

} // namespace

float scene_depth_apply_metre_bias(float rev_z, float bias_metres,
                                   float lens_x, float lens_y) {
    const float z = sanitize_rev_z(rev_z);
    if (z <= 0.0f || !finite_f(bias_metres) || bias_metres == 0.0f) return z;
    const float lx = (finite_f(lens_x) && lens_x > 1e-6f) ? lens_x : 0.15000225f;
    const float ly = (finite_f(lens_y) && lens_y >= 0.0f) ? lens_y : 0.0001f;
    const float lxy = lx * ly;
    const float t_ly = bias_metres * ly;
    const float num = z - t_ly * (z + lxy);
    const float den = (1.0f + t_ly) + (bias_metres / lx) * z;
    if (den <= 1e-8f) return (bias_metres < 0.0f) ? 1.0f : 0.0f;
    const float out = num / den;
    if (out <= 0.0f) return 0.0f;
    if (out >= 1.0f) return 1.0f;
    return out;
}

void scene_depth_fill_tile_metres_bias(const SceneDepthDesc& d,
                                       uint32_t screen_w, uint32_t screen_h,
                                       uint32_t tile_x0, uint32_t tile_y0,
                                       uint32_t tile_w, uint32_t tile_h,
                                       float out_depth[64 * 64],
                                       float bias_metres,
                                       float lens_x, float lens_y) {
    if (!finite_f(bias_metres) || bias_metres == 0.0f) {
        scene_depth_fill_tile(d, screen_w, screen_h, tile_x0, tile_y0, tile_w, tile_h, out_depth, 0.0f);
        return;
    }
    if (!out_depth) return;
    if (!d.valid || !d.mip0_ptr || d.width == 0u || d.height == 0u ||
        d.aligned_w == 0u || screen_w == 0u || screen_h == 0u ||
        tile_w == 0u || tile_h == 0u || !scene_depth_sw_supported(d.sw_mode)) {
        memset(out_depth, 0, kTileSide * kTileSide * sizeof(float));
        return;
    }

    if (tile_w > kTileSide) tile_w = kTileSide;
    if (tile_h > kTileSide) tile_h = kTileSide;
    if (tile_x0 >= screen_w || tile_y0 >= screen_h) {
        memset(out_depth, 0, kTileSide * kTileSide * sizeof(float));
        return;
    }
    if (tile_x0 + tile_w > screen_w) tile_w = screen_w - tile_x0;
    if (tile_y0 + tile_h > screen_h) tile_h = screen_h - tile_y0;

    float lx = 0.0f, ly = 0.0f;
    resolve_lens(d, lens_x, lens_y, &lx, &ly);

    const float u_scale = (d.active_u_scale >= 0.25f && d.active_u_scale <= 1.0f) ? d.active_u_scale : 1.0f;
    const float v_scale = (d.active_v_scale >= 0.25f && d.active_v_scale <= 1.0f) ? d.active_v_scale : 1.0f;
    const float step_x  = (static_cast<float>(d.width)  * u_scale) / static_cast<float>(screen_w);
    const float step_y  = (static_cast<float>(d.height) * v_scale) / static_cast<float>(screen_h);
    const uint32_t max_sx = d.width - 1u;
    const uint32_t max_sy = d.height - 1u;

    uint32_t sx_map[kTileSide];
    uint32_t sy_map[kTileSide];
    for (uint32_t i = 0u; i < tile_w; i++) {
        int32_t sx = static_cast<int32_t>((static_cast<float>(tile_x0 + i) + 0.5f) * step_x);
        if (sx < 0) sx = 0;
        else if (static_cast<uint32_t>(sx) > max_sx) sx = static_cast<int32_t>(max_sx);
        sx_map[i] = static_cast<uint32_t>(sx);
    }
    for (uint32_t i = 0u; i < tile_h; i++) {
        int32_t sy = static_cast<int32_t>((static_cast<float>(tile_y0 + i) + 0.5f) * step_y);
        if (sy < 0) sy = 0;
        else if (static_cast<uint32_t>(sy) > max_sy) sy = static_cast<int32_t>(max_sy);
        sy_map[i] = static_cast<uint32_t>(sy);
    }

    const uint32_t sx0 = sx_map[0];
    const uint32_t sx1 = sx_map[tile_w - 1u];
    const uint32_t sy0 = sy_map[0];
    const uint32_t sy1 = sy_map[tile_h - 1u];
    const uint32_t span_x = (sx1 >= sx0) ? (sx1 - sx0 + 1u) : 1u;
    const uint32_t span_y = (sy1 >= sy0) ? (sy1 - sy0 + 1u) : 1u;

    if (span_x <= kTileSide && span_y <= kTileSide) {
        alignas(16) float scratch[kTileSide * kTileSide];
        if (d.sw_mode == kDepthSw256BS) {
            untile_rect_sw256b_s(d.mip0_ptr, d.aligned_w, sx0, sy0, span_x, span_y, scratch, span_x);
        } else {
            untile_rect_generic(d.mip0_ptr, d.aligned_w, d.sw_mode, sx0, sy0, span_x, span_y, scratch, span_x);
        }

        // Apply exact linear-metre tolerance ONCE on the compact L1 scratch grid (~35x31 texels)
        // before expanding to 64x64 (4x fewer ops than per-pixel biasing; baseline SSE2 only).
        const uint32_t count = span_x * span_y;
        if (bias_metres > 0.0f) {
            const uint32_t count4 = (count + 3u) & ~3u;
            for (uint32_t i = count; i < count4; i++) scratch[i] = 0.0f;
            const float t_ly = bias_metres * ly;
            const __m128 vt_ly     = _mm_set1_ps(t_ly);
            const __m128 vlxy      = _mm_set1_ps(lx * ly);
            const __m128 vone_tly  = _mm_set1_ps(1.0f + t_ly);
            const __m128 vt_inv_lx = _mm_set1_ps(bias_metres / lx);
            const __m128 vzero     = _mm_setzero_ps();
            for (uint32_t i = 0u; i < count4; i += 4u) {
                const __m128 vz  = _mm_load_ps(scratch + i);
                const __m128 num = _mm_sub_ps(vz, _mm_mul_ps(vt_ly, _mm_add_ps(vz, vlxy)));
                const __m128 den = _mm_add_ps(vone_tly, _mm_mul_ps(vt_inv_lx, vz));
                _mm_store_ps(scratch + i, _mm_max_ps(vzero, _mm_div_ps(num, den)));
            }
        } else {
            for (uint32_t i = 0u; i < count; i++) {
                scratch[i] = scene_depth_apply_metre_bias(scratch[i], bias_metres, lx, ly);
            }
        }

        for (uint32_t ry = 0u; ry < tile_h; ry++) {
            const float* const srow = scratch + (sy_map[ry] - sy0) * span_x;
            float* const drow = out_depth + (ry << kTileShift);
            for (uint32_t rx = 0u; rx < tile_w; rx++) {
                drow[rx] = srow[sx_map[rx] - sx0];
            }
            if (tile_w < kTileSide) {
                memset(drow + tile_w, 0, static_cast<size_t>(kTileSide - tile_w) * sizeof(float));
            }
        }
    } else {
        for (uint32_t ry = 0u; ry < tile_h; ry++) {
            const uint32_t sy = sy_map[ry];
            float* const drow = out_depth + (ry << kTileShift);
            for (uint32_t rx = 0u; rx < tile_w; rx++) {
                const float z = load_texel_32f(d.mip0_ptr, sx_map[rx], sy, d.aligned_w, d.sw_mode);
                drow[rx] = scene_depth_apply_metre_bias(z, bias_metres, lx, ly);
            }
            if (tile_w < kTileSide) {
                memset(drow + tile_w, 0, static_cast<size_t>(kTileSide - tile_w) * sizeof(float));
            }
        }
    }

    if (tile_h < kTileSide) {
        memset(out_depth + (tile_h << kTileShift), 0,
               static_cast<size_t>(kTileSide - tile_h) * kTileSide * sizeof(float));
    }
}

float scene_depth_sample_uv(const SceneDepthDesc& d, float u, float v) {
    if (!d.valid || !d.mip0_ptr || d.width == 0u || d.height == 0u ||
        d.aligned_w == 0u || !scene_depth_sw_supported(d.sw_mode)) {
        return 0.0f;
    }
    if (!finite_f(u) || !finite_f(v)) return 0.0f;
    if (u < 0.0f) u = 0.0f; else if (u > 1.0f) u = 1.0f;
    if (v < 0.0f) v = 0.0f; else if (v > 1.0f) v = 1.0f;
    const float u_scale = (d.active_u_scale >= 0.25f && d.active_u_scale <= 1.0f) ? d.active_u_scale : 1.0f;
    const float v_scale = (d.active_v_scale >= 0.25f && d.active_v_scale <= 1.0f) ? d.active_v_scale : 1.0f;

    int32_t sx = static_cast<int32_t>(u * u_scale * static_cast<float>(d.width));
    int32_t sy = static_cast<int32_t>(v * v_scale * static_cast<float>(d.height));
    if (sx < 0) sx = 0;
    else if (static_cast<uint32_t>(sx) >= d.width) sx = static_cast<int32_t>(d.width - 1u);
    if (sy < 0) sy = 0;
    else if (static_cast<uint32_t>(sy) >= d.height) sy = static_cast<int32_t>(d.height - 1u);

    return sanitize_rev_z(load_texel_32f(d.mip0_ptr, static_cast<uint32_t>(sx),
                                         static_cast<uint32_t>(sy), d.aligned_w, d.sw_mode));
}

float scene_depth_hud_visibility(const SceneDepthDesc& d,
                                 float u, float v,
                                 float depth_m,
                                 float self_m,
                                 float behind_keep) {
    if (!d.valid || !d.mip0_ptr || d.width == 0u || d.height == 0u ||
        d.aligned_w == 0u || !scene_depth_sw_supported(d.sw_mode)) {
        return 1.0f;
    }
    if (!finite_f(u) || !finite_f(v) || !finite_f(depth_m) || depth_m <= 0.0f) {
        return 1.0f;
    }
    if (u < 0.0f) u = 0.0f; else if (u > 1.0f) u = 1.0f;
    if (v < 0.0f) v = 0.0f; else if (v > 1.0f) v = 1.0f;

    const float u_scale = (d.active_u_scale >= 0.25f && d.active_u_scale <= 1.0f) ? d.active_u_scale : 1.0f;
    const float v_scale = (d.active_v_scale >= 0.25f && d.active_v_scale <= 1.0f) ? d.active_v_scale : 1.0f;
    const float eff_w = static_cast<float>(d.width)  * u_scale;
    const float eff_h = static_cast<float>(d.height) * v_scale;

    int32_t max_x = static_cast<int32_t>(eff_w) - 1;
    int32_t max_y = static_cast<int32_t>(eff_h) - 1;
    if (max_x < 0) max_x = 0;
    else if (static_cast<uint32_t>(max_x) >= d.width) max_x = static_cast<int32_t>(d.width - 1u);
    if (max_y < 0) max_y = 0;
    else if (static_cast<uint32_t>(max_y) >= d.height) max_y = static_cast<int32_t>(d.height - 1u);

    const float fx = u * eff_w - 0.5f;
    const float fy = v * eff_h - 0.5f;
    const int32_t ix0 = floor_to_i32(fx);
    const int32_t iy0 = floor_to_i32(fy);
    float tx = fx - static_cast<float>(ix0);
    float ty = fy - static_cast<float>(iy0);
    if (tx < 0.0f) tx = 0.0f; else if (tx > 1.0f) tx = 1.0f;
    if (ty < 0.0f) ty = 0.0f; else if (ty > 1.0f) ty = 1.0f;

    auto clamp_i = [](int32_t c, int32_t hi) -> uint32_t {
        if (c < 0) return 0u;
        if (c > hi) return static_cast<uint32_t>(hi);
        return static_cast<uint32_t>(c);
    };
    const uint32_t cx0 = clamp_i(ix0,     max_x);
    const uint32_t cx1 = clamp_i(ix0 + 1, max_x);
    const uint32_t cy0 = clamp_i(iy0,     max_y);
    const uint32_t cy1 = clamp_i(iy0 + 1, max_y);

    // Exact shader_24 L514-572 soft visibility constants:
    //   bias = depth_m * 0.012 + 0.10, soft = depth_m * 0.010 + 0.12
    const float bias = depth_m * 0.012f + 0.10f;
    const float soft = depth_m * 0.010f + 0.12f;
    const float inv_soft = 1.0f / soft;
    const float d_cmp = depth_m - bias;
    const float safe_self = (finite_f(self_m) && self_m > 0.0f) ? self_m : 0.0f;
    float keep = finite_f(behind_keep) ? behind_keep : 0.0f;
    if (keep < 0.0f) keep = 0.0f; else if (keep > 1.0f) keep = 1.0f;
    const float far_occ_w = 1.0f - keep;

    auto tap_vis = [&](uint32_t cx, uint32_t cy) -> float {
        const float rz = load_texel_32f(d.mip0_ptr, cx, cy, d.aligned_w, d.sw_mode);
        const float sm = scene_depth_to_metres(rz, d.near_plane, d.far_plane);
        float t = (d_cmp - sm) * inv_soft;
        if (t < 0.0f) t = 0.0f; else if (t > 1.0f) t = 1.0f;
        const float w_occ = (sm < safe_self) ? 1.0f : far_occ_w;
        return 1.0f - t * w_occ;
    };

    const float v00 = tap_vis(cx0, cy0);
    const float v10 = tap_vis(cx1, cy0);
    const float v01 = tap_vis(cx0, cy1);
    const float v11 = tap_vis(cx1, cy1);

    const float omx = 1.0f - tx;
    const float omy = 1.0f - ty;
    return (omx * omy) * v00 + (tx * omy) * v10 + (omx * ty) * v01 + (tx * ty) * v11;
}

float scene_depth_to_metres(float rev_z, float near_plane, float far_plane) {
    if (!finite_f(near_plane) || near_plane <= 1e-5f) near_plane = 0.15f;
    if (!finite_f(far_plane)  || far_plane <= near_plane + 1e-3f) far_plane = 10000.0f;
    const float z = sanitize_rev_z(rev_z);
    if (z <= 0.0f) return far_plane;
    const float inv_n = 1.0f / near_plane;
    const float inv_f = 1.0f / far_plane;
    const float denom = z * (inv_n - inv_f) + inv_f;
    return denom > 1e-8f ? (1.0f / denom) : far_plane;
}

void scene_depth_format_diag(const SceneDepthDesc& d, char* buf, size_t cap) {
    if (!buf || cap == 0u) return;
    StrOut s{buf, 0u, cap};
    if (!d.valid) {
        s.str("depth=off err=");
        s.u64_dec(d.fail_reason);
        if (d.width || d.height) {
            s.str(" ");
            s.u64_dec(d.width);
            s.ch('x');
            s.u64_dec(d.height);
        }
        if (d.dxgi_format) {
            s.str(" fmt=");
            s.u64_dec(d.dxgi_format);
        }
        if (d.sw_mode) {
            s.str(" sw=");
            s.u64_dec(d.sw_mode);
        }
        s.finish();
        return;
    }

    s.str(d.source == kDepthSourceOverride ? "depth=ovr " : "depth=pyr ");
    s.u64_dec(d.width);
    s.ch('x');
    s.u64_dec(d.height);
    s.str(" sw=");
    s.u64_dec(d.sw_mode);
    s.str(" fmt=");
    s.u64_dec(d.dxgi_format);
    s.str(" mips=");
    s.u64_dec(d.mip_count);
    s.str(" drs=");
    s.fixed2(d.active_u_scale);
    s.ch('x');
    s.fixed2(d.active_v_scale);
    s.str(" zc=");
    s.fixed4(d.probe_center);
    s.str(" [");
    s.fixed4(d.probe_min);
    s.ch(',');
    s.fixed4(d.probe_max);
    s.str("] va=");
    s.u64_hex(d.base_va + d.mip0_offset);
    s.finish();
}

} // namespace ui
} // namespace vp
