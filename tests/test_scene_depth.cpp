// VIModLoader. Copyright (C) 2026 flashierpeak. GPL-3.0: see LICENSE.
// https://github.com/flashierpeak/VIModLoader
//
// Host ASan+UBSan verification suite for PS5 RDNA2 (GFX10 Oberon) real scene depth
// acquisition, reverse-mip layout, swizzle/untile math, DRS sub-rect scaling,
// crash-safety guards, 3D world/ped/VFX occlusion, and per-tile performance.
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <vector>

#include "scene_depth.h"
#include "texobj.h"

namespace {

int g_pass = 0;
int g_fail = 0;

#define EXPECT(cond, msg)                                                                  \
    do {                                                                                   \
        if (cond) {                                                                        \
            g_pass++;                                                                      \
        } else {                                                                           \
            fprintf(stderr, "[FAIL] %s:%d: %s (%s)\n", __FILE__, __LINE__, msg, #cond);    \
            g_fail++;                                                                      \
        }                                                                                  \
    } while (0)

#define EXPECT_EQ(a, b, msg)                                                               \
    do {                                                                                   \
        const auto _a = (a);                                                               \
        const auto _b = (b);                                                               \
        if (_a == _b) {                                                                    \
            g_pass++;                                                                      \
        } else {                                                                           \
            fprintf(stderr, "[FAIL] %s:%d: %s (got %llu, expected %llu)\n",                \
                    __FILE__, __LINE__, msg,                                               \
                    static_cast<unsigned long long>(_a),                                   \
                    static_cast<unsigned long long>(_b));                                  \
            g_fail++;                                                                      \
        }                                                                                  \
    } while (0)

#define EXPECT_NEAR(a, b, eps, msg)                                                        \
    do {                                                                                   \
        const double _a = static_cast<double>(a);                                          \
        const double _b = static_cast<double>(b);                                          \
        if (fabs(_a - _b) <= static_cast<double>(eps)) {                                   \
            g_pass++;                                                                      \
        } else {                                                                           \
            fprintf(stderr, "[FAIL] %s:%d: %s (got %.8f, expected %.8f, eps %.8f)\n",      \
                    __FILE__, __LINE__, msg, _a, _b, static_cast<double>(eps));            \
            g_fail++;                                                                      \
        }                                                                                  \
    } while (0)

// Reference bit-deposit helper (identical to Intel BMI2 PDEP / Microsoft D3D12 Standard Swizzle spec).
uint32_t ref_pdep_u32(uint32_t src, uint32_t mask) {
    uint32_t res = 0u;
    uint32_t bit = 0u;
    for (uint32_t m = 0u; m < 32u; m++) {
        if (mask & (1u << m)) {
            if (src & (1u << bit)) res |= (1u << m);
            bit++;
        }
    }
    return res;
}

// Reference Mesa addrlib pattern evaluator (copied from ref/vise/scripts/stream-texture/ttpf.py).
uint32_t ref_addrlib_in_tile(const int8_t* pat, size_t n, uint32_t x, uint32_t y) {
    uint32_t acc = 0u;
    for (size_t bit = 0u; bit < n; bit++) {
        const int8_t s = pat[bit];
        if (s > 0) acc |= ((x >> static_cast<uint32_t>(s - 1)) & 1u) << bit;
        else if (s < 0) acc |= ((y >> static_cast<uint32_t>(-s - 1)) & 1u) << bit;
    }
    return acc;
}

// Reverse-Z projection formula identical to GTA VI & d3d12_suit.cpp.
float metres_to_rev_z(float z_metres, float near_p, float far_p) {
    if (z_metres <= near_p) return 1.0f;
    if (z_metres >= far_p) return 0.0f;
    const float lens_x = (near_p * far_p) / (far_p - near_p);
    const float lens_y = 1.0f / far_p;
    return (1.0f - z_metres * lens_y) * lens_x / z_metres;
}

// Simulated PS5 sceKernelVirtualQuery region table for strict crash-safety tests.
struct SimRegion {
    uint64_t begin;
    uint64_t end;
    bool readable;
};
std::vector<SimRegion> g_regions;

bool sim_readable(uint64_t addr, uint64_t size) {
    if (size == 0u || addr + size < addr) return false;
    for (const SimRegion& r : g_regions) {
        if (r.readable && addr >= r.begin && addr + size <= r.end) return true;
    }
    return false;
}

void add_region(const void* ptr, size_t bytes, bool readable = true) {
    const uint64_t base = reinterpret_cast<uint64_t>(ptr);
    g_regions.push_back({base, base + bytes, readable});
}

// Helper to write a valid PS5 RDNA2 T# card for a 2D surface.
void make_rdna2_card(uint32_t card[8], uint64_t base_va, uint32_t w, uint32_t h,
                     uint32_t sw_mode, uint32_t rsrc_type = 9u, uint64_t meta_va = 0ull) {
    memset(card, 0, 8u * sizeof(uint32_t));
    const uint32_t wm1 = w - 1u;
    const uint32_t hm1 = h - 1u;
    card[0] = static_cast<uint32_t>(base_va >> 8);
    card[1] = static_cast<uint32_t>((base_va >> 40) & 0xffu) | (16u << 20) | ((wm1 & 3u) << 30);
    card[2] = ((wm1 >> 2) & 0xfffu) | ((hm1 & 0x3fffu) << 14);
    card[3] = (rsrc_type << 28) | ((sw_mode & 0x1fu) << 20) | (4u << 0);
    card[6] = static_cast<uint32_t>((meta_va & 0xff00ull) << 16);
    card[7] = static_cast<uint32_t>(meta_va >> 16);
}

// Helper to encode a linear float depth buffer into any supported PS5 RDNA2 32bpp swizzle mode.
void swizzle_depth_32f(const float* linear, uint32_t w, uint32_t h,
                       uint32_t aligned_w, uint32_t sw_mode, uint8_t* dst_mip0) {
    for (uint32_t y = 0u; y < h; y++) {
        for (uint32_t x = 0u; x < w; x++) {
            const uint32_t off = vp::ui::scene_depth_swizzle_offset_32bpp(x, y, aligned_w, sw_mode);
            memcpy(dst_mip0 + off, &linear[y * w + x], sizeof(float));
        }
    }
}

// =============================================================================
// TEST 1: Bijection + D3D12 Standard Swizzle + Mesa AddrLib Golden Equations
// =============================================================================
void test_swizzle_equations() {
    using namespace vp::ui;
    printf("[TEST 1] PS5 RDNA2 32bpp swizzle equations & bijections...\n");

    // Mesa addrlib PATTERNS_4K[2] (SW_*_S 32bpp) and PATTERNS_64K[2] (SW_*_D 32bpp)
    static constexpr int8_t kPatS[16] = {0, 0, 1, 2, -1, -2, -3, 3, -4, 4, -5, 5, -6, 6, -7, 7};
    static constexpr int8_t kPatD[16] = {0, 0, 1, 2, -1, -2, 3, -3, -4, 4, -5, 5, -6, 6, -7, 7};

    // Microsoft D3D12_TEXTURE_LAYOUT_64KB_STANDARD_SWIZZLE 32bpp masks:
    constexpr uint32_t kDx12XBytesMask = 0xAA8Fu;
    constexpr uint32_t kDx12YMask      = 0x5570u;

    // 1A: Verify SW_256B_S, SW_4KB_S, SW_64KB_S against BOTH D3D12 masks & Mesa PATTERNS_4K[2]!
    for (uint32_t y = 0u; y < 128u; y++) {
        for (uint32_t x = 0u; x < 128u; x++) {
            const uint32_t dx12_64k = ref_pdep_u32(x * 4u, kDx12XBytesMask) | ref_pdep_u32(y, kDx12YMask);
            const uint32_t mesa_64k = ref_addrlib_in_tile(kPatS, 16u, x, y);
            const uint32_t got_64k  = scene_depth_swizzle_offset_32bpp(x, y, 128u, kDepthSw64KBS);
            if (dx12_64k != mesa_64k || got_64k != dx12_64k) {
                EXPECT_EQ(got_64k, dx12_64k, "SW_64KB_S mismatch vs D3D12 0xAA8F/0x5570");
                return;
            }
            if (x < 32u && y < 32u) {
                const uint32_t dx12_4k = dx12_64k & 0xfffu;
                const uint32_t got_4k  = scene_depth_swizzle_offset_32bpp(x, y, 32u, kDepthSw4KBS);
                if (got_4k != dx12_4k) {
                    EXPECT_EQ(got_4k, dx12_4k, "SW_4KB_S mismatch vs D3D12");
                    return;
                }
            }
            if (x < 8u && y < 8u) {
                const uint32_t dx12_256 = dx12_64k & 0xffu;
                const uint32_t got_256  = scene_depth_swizzle_offset_32bpp(x, y, 8u, kDepthSw256BS);
                if (got_256 != dx12_256) {
                    EXPECT_EQ(got_256, dx12_256, "SW_256B_S mismatch vs D3D12");
                    return;
                }
            }
            // Verify SW_256B_D, SW_4KB_D, SW_64KB_D against Mesa PATTERNS_64K[2]!
            const uint32_t mesa_d_64k = ref_addrlib_in_tile(kPatD, 16u, x, y);
            const uint32_t got_d_64k  = scene_depth_swizzle_offset_32bpp(x, y, 128u, kDepthSw64KBD);
            if (got_d_64k != mesa_d_64k) {
                EXPECT_EQ(got_d_64k, mesa_d_64k, "SW_64KB_D mismatch vs Mesa addrlib");
                return;
            }
            if (x < 32u && y < 32u) {
                const uint32_t got_d_4k = scene_depth_swizzle_offset_32bpp(x, y, 32u, kDepthSw4KBD);
                if (got_d_4k != (mesa_d_64k & 0xfffu)) {
                    EXPECT_EQ(got_d_4k, mesa_d_64k & 0xfffu, "SW_4KB_D mismatch vs Mesa addrlib");
                    return;
                }
            }
            if (x < 8u && y < 8u) {
                const uint32_t got_d_256 = scene_depth_swizzle_offset_32bpp(x, y, 8u, kDepthSw256BD);
                if (got_d_256 != (mesa_d_64k & 0xffu)) {
                    EXPECT_EQ(got_d_256, mesa_d_64k & 0xffu, "SW_256B_D mismatch vs Mesa addrlib");
                    return;
                }
            }
        }
    }
    EXPECT(true, "All 128x128 SW_*_S and SW_*_D 32bpp coordinates match D3D12 + Mesa addrlib bit-for-bit");

    // 1B: Full multi-tile bijection check over 256x256 for all 7 supported modes
    const uint32_t modes[] = {
        kDepthSwLinear, kDepthSw256BS, kDepthSw256BD,
        kDepthSw4KBS, kDepthSw4KBD, kDepthSw64KBS, kDepthSw64KBD
    };
    for (uint32_t m : modes) {
        EXPECT(scene_depth_sw_supported(m), "Mode supported");
        constexpr uint32_t W = 256u, H = 256u;
        std::vector<uint8_t> seen(W * H, 0u);
        bool ok = true;
        for (uint32_t y = 0u; y < H && ok; y++) {
            for (uint32_t x = 0u; x < W && ok; x++) {
                const uint32_t off = scene_depth_swizzle_offset_32bpp(x, y, W, m);
                if ((off & 3u) != 0u || (off >> 2) >= W * H || seen[off >> 2] != 0u) {
                    ok = false;
                } else {
                    seen[off >> 2] = 1u;
                }
            }
        }
        EXPECT(ok, "Multi-tile 256x256 swizzle is a strict bijection");
    }
    EXPECT(!scene_depth_sw_supported(24u), "SW_64KB_Z_X (24) properly marked unsupported");
    EXPECT(!scene_depth_sw_supported(27u), "SW_64KB_R_X (27) properly marked unsupported");
}

// =============================================================================
// TEST 2: Sony libSceAgcCore Reverse-Mip Layout Verification (0x014efc20)
// =============================================================================
void test_reverse_mip_layout() {
    using namespace vp::ui;
    printf("[TEST 2] Sony AgcCore reverse-mip mip0_offset & total bytes...\n");

    uint64_t off = 0u, sz = 0u, tot = 0u;
    uint32_t aw = 0u, ah = 0u;

    // GTA VI depth_pyramid @ 2560x1440 render res -> 1024x512, 10 mips, R32F, SW_256B_S:
    //   m9(2x1->8x8)=256 + m8(4x2->8x8)=256 + m7(8x4->8x8)=256 + m6(16x8)=512 +
    //   m5(32x16)=2048 + m4(64x32)=8192 + m3(128x64)=32768 + m2(256x128)=131072 +
    //   m1(512x256)=524288 = 699648 (0xaad00)
    constexpr uint64_t kMip10Off = 256ull + 256ull + 256ull + 512ull + 2048ull +
                                   8192ull + 32768ull + 131072ull + 524288ull;
    tot = scene_depth_mip0_layout_32bpp(1024u, 512u, 10u, kDepthSw256BS, &off, &sz, &aw, &ah);
    EXPECT_EQ(aw, 1024u, "1024x512 SW_256B_S aligned_w");
    EXPECT_EQ(ah, 512u, "1024x512 SW_256B_S aligned_h");
    EXPECT_EQ(off, kMip10Off, "1024x512 10-mip SW_256B_S mip0_offset (0xaad00)");
    EXPECT_EQ(sz, 2097152ull, "1024x512 10-mip SW_256B_S mip0_bytes (0x200000)");
    EXPECT_EQ(tot, kMip10Off + 2097152ull, "1024x512 10-mip SW_256B_S total (0x2aad00)");

    // 1024x512, 11 mips (includes 1x1 mip 10 -> +256B)
    tot = scene_depth_mip0_layout_32bpp(1024u, 512u, 11u, kDepthSw256BS, &off, &sz, &aw, &ah);
    EXPECT_EQ(off, kMip10Off + 256ull, "1024x512 11-mip SW_256B_S mip0_offset (0xaae00)");
    EXPECT_EQ(tot, kMip10Off + 256ull + 2097152ull, "1024x512 11-mip SW_256B_S total (0x2aae00)");

    // 2560x1440 single mip SW_256B_S
    tot = scene_depth_mip0_layout_32bpp(2560u, 1440u, 1u, kDepthSw256BS, &off, &sz, &aw, &ah);
    EXPECT_EQ(off, 0ull, "Single-mip mip0_offset == 0");
    EXPECT_EQ(sz, 14745600ull, "2560x1440 1-mip mip0_bytes");
    EXPECT_EQ(tot, 14745600ull, "2560x1440 1-mip total");

    // Non-pow2 1280x720, 2 mips, SW_256B_S (m1 = 640x360 -> 921600, m0 = 1280x720 -> 3686400)
    tot = scene_depth_mip0_layout_32bpp(1280u, 720u, 2u, kDepthSw256BS, &off, &sz, &aw, &ah);
    EXPECT_EQ(off, 921600ull, "1280x720 2-mip SW_256B_S mip0_offset");
    EXPECT_EQ(tot, 4608000ull, "1280x720 2-mip SW_256B_S total");

    // 1024x512, 10 mips, SW_4KB_S:
    // m0: 1024x512 (2097152), m1: 512x256 (524288), m2: 256x128 (131072), m3: 128x64 (32768),
    // m4: 64x32 (8192), m5: 32x16 -> 32x32 (4096), m6..9: 16x8..2x1 <= 16x32 & 4<=8 -> 1 tail tile (4096)
    tot = scene_depth_mip0_layout_32bpp(1024u, 512u, 10u, kDepthSw4KBS, &off, &sz, &aw, &ah);
    EXPECT_EQ(off, 4096ull + 4096ull + 8192ull + 32768ull + 131072ull + 524288ull, "1024x512 SW_4KB_S mip0_offset");
    EXPECT_EQ(tot, off + 2097152ull, "1024x512 SW_4KB_S total");

    // 1024x512, 10 mips, SW_64KB_S:
    // m0: 1024x512 (2097152), m1: 512x256 (524288), m2: 256x128 (131072), m3: 128x64 -> 128x128 (65536),
    // m4..9: 64x32..2x1 <= 64x128 & 6<=12 -> 1 tail tile (65536)
    tot = scene_depth_mip0_layout_32bpp(1024u, 512u, 10u, kDepthSw64KBS, &off, &sz, &aw, &ah);
    EXPECT_EQ(off, 65536ull + 65536ull + 131072ull + 524288ull, "1024x512 SW_64KB_S mip0_offset");
    EXPECT_EQ(tot, off + 2097152ull, "1024x512 SW_64KB_S total");
}

// =============================================================================
// TEST 3: Synthetic PS5 Object Acquisition, DRS Scaling, and Crash-Safety Guards
// =============================================================================
void test_acquisition_and_safety() {
    using namespace vp::ui;
    printf("[TEST 3] Synthetic PS5 grcRenderTarget/grcTexture/T# acquisition & crash safety...\n");

    constexpr uint32_t kPyrW = 1024u, kPyrH = 512u, kMips = 10u;
    uint64_t mip0_off = 0u, mip0_sz = 0u;
    uint32_t aw = 0u, ah = 0u;
    const uint64_t total_sz = scene_depth_mip0_layout_32bpp(
        kPyrW, kPyrH, kMips, kDepthSw256BS, &mip0_off, &mip0_sz, &aw, &ah);

    // 256-byte aligned backing allocation (exact PS5 AGC T# alignment requirement!)
    void* raw_alloc = nullptr;
    EXPECT_EQ(posix_memalign(&raw_alloc, 256u, static_cast<size_t>(total_sz)), 0, "256B-aligned alloc");
    uint8_t* const vram = static_cast<uint8_t*>(raw_alloc);
    memset(vram, 0, static_cast<size_t>(total_sz));

    // Populate mip 0 with known realistic Reverse-Z gradient (near=0.15, far=10000)
    std::vector<float> linear(kPyrW * kPyrH, 0.0f);
    for (uint32_t y = 0u; y < kPyrH; y++) {
        for (uint32_t x = 0u; x < kPyrW; x++) {
            const float z_m = 5.0f + 0.05f * static_cast<float>(x) + 0.02f * static_cast<float>(y);
            linear[y * kPyrW + x] = metres_to_rev_z(z_m, 0.15f, 10000.0f);
        }
    }
    swizzle_depth_32f(linear.data(), kPyrW, kPyrH, aw, kDepthSw256BS, vram + mip0_off);

    alignas(16) uint32_t card[8]{};
    make_rdna2_card(card, reinterpret_cast<uint64_t>(vram), kPyrW, kPyrH, kDepthSw256BS, 9u, 0ull);

    alignas(16) uint8_t tex_obj[0x100]{};
    const uint64_t vram_va = reinterpret_cast<uint64_t>(vram);
    const uint64_t card_va = reinterpret_cast<uint64_t>(card);
    const uint16_t w16 = kPyrW, h16 = kPyrH;
    const uint32_t tb32 = static_cast<uint32_t>(total_sz);
    memcpy(tex_obj + kTexPixels, &vram_va, 8u);
    memcpy(tex_obj + kTexWidth, &w16, 2u);
    memcpy(tex_obj + kTexHeight, &h16, 2u);
    tex_obj[0x3e] = 1u;  // 2D
    tex_obj[kTexFormat] = 41u; // DXGI_FORMAT_R32_FLOAT
    tex_obj[0x42] = static_cast<uint8_t>(kMips);
    memcpy(tex_obj + kTexBytes, &tb32, 4u);
    memcpy(tex_obj + kTexCard, &card_va, 8u);

    alignas(16) uint8_t rt_wrapper[0x20]{};
    const uint64_t tex_va = reinterpret_cast<uint64_t>(tex_obj);
    memcpy(rt_wrapper + 0x08, &tex_va, 8u);

    // Main scene DSV (2560x1440) for DRS scaling check
    alignas(16) uint8_t main_tex[0x80]{};
    const uint16_t mw16 = 2560u, mh16 = 1440u;
    memcpy(main_tex + kTexWidth, &mw16, 2u);
    memcpy(main_tex + kTexHeight, &mh16, 2u);
    alignas(16) uint8_t main_dsv[0x20]{};
    const uint64_t main_tex_va = reinterpret_cast<uint64_t>(main_tex);
    memcpy(main_dsv + 0x08, &main_tex_va, 8u);

    g_regions.clear();
    add_region(vram, static_cast<size_t>(total_sz), true);
    add_region(card, sizeof card, true);
    add_region(tex_obj, sizeof tex_obj, true);
    add_region(rt_wrapper, sizeof rt_wrapper, true);
    add_region(main_tex, sizeof main_tex, true);
    add_region(main_dsv, sizeof main_dsv, true);

    const uint64_t rt_va = reinterpret_cast<uint64_t>(rt_wrapper);
    const uint64_t md_va = reinterpret_cast<uint64_t>(main_dsv);

    // 3A: Happy path @ 100% DRS (2560x1440)
    SceneDepthDesc desc{};
    EXPECT(scene_depth_acquire_from_objects(rt_va, md_va, 2560.0f, 1440.0f, 0.15f, 10000.0f, &sim_readable, &desc),
           "Happy-path acquisition succeeds");
    EXPECT_EQ(desc.valid, 1u, "desc.valid == 1");
    EXPECT_EQ(desc.fail_reason, kDepthFailOk, "fail_reason == OK");
    EXPECT_EQ(desc.width, kPyrW, "desc.width");
    EXPECT_EQ(desc.height, kPyrH, "desc.height");
    EXPECT_EQ(desc.mip0_offset, mip0_off, "desc.mip0_offset");
    EXPECT_EQ(desc.sw_mode, kDepthSw256BS, "desc.sw_mode == SW_256B_S");
    EXPECT_NEAR(desc.active_u_scale, 1.0f, 1e-6f, "DRS U scale 1.0");
    EXPECT_NEAR(desc.active_v_scale, 1.0f, 1e-6f, "DRS V scale 1.0");
    const float expect_center = linear[(kPyrH / 2u) * kPyrW + (kPyrW / 2u)];
    EXPECT_NEAR(desc.probe_center, expect_center, 1e-6f, "Center probe matches swizzled mip0 exactly");

    char diag[160]{};
    scene_depth_format_diag(desc, diag, sizeof diag);
    printf("  diag(ok): %s\n", diag);
    EXPECT(strstr(diag, "depth=pyr 1024x512 sw=1 fmt=41 mips=10 drs=1.00x1.00") != nullptr, "Diag string format");

    // 3B: DRS 80% sub-rect (2048x1152 inside 2560x1440)
    SceneDepthDesc drs_desc{};
    EXPECT(scene_depth_acquire_from_objects(rt_va, md_va, 2048.0f, 1152.0f, 0.15f, 10000.0f, &sim_readable, &drs_desc),
           "DRS 80% acquisition succeeds");
    EXPECT_NEAR(drs_desc.active_u_scale, 0.8f, 1e-5f, "DRS U scale 0.8");
    EXPECT_NEAR(drs_desc.active_v_scale, 0.8f, 1e-5f, "DRS V scale 0.8");
    const uint32_t drs_cx = static_cast<uint32_t>(0.5f * 0.8f * kPyrW);
    const uint32_t drs_cy = static_cast<uint32_t>(0.5f * 0.8f * kPyrH);
    EXPECT_NEAR(scene_depth_sample_uv(drs_desc, 0.5f, 0.5f), linear[drs_cy * kPyrW + drs_cx], 1e-6f,
                "DRS sample_uv hits exact 0.8x sub-rect texel");

    // 3C: Crash-safety & validation rejection tests
    SceneDepthDesc bad{};
    EXPECT(!scene_depth_acquire_from_objects(rt_va, md_va, 2560.0f, 1440.0f, 0.15f, 10000.0f, nullptr, &bad),
           "Null reader rejected");
    EXPECT_EQ(bad.fail_reason, kDepthFailNoReader, "NoReader code");

    EXPECT(!scene_depth_acquire_from_objects(0ull, md_va, 2560.0f, 1440.0f, 0.15f, 10000.0f, &sim_readable, &bad),
           "Null RT rejected");
    EXPECT_EQ(bad.fail_reason, kDepthFailNullPtr, "NullPtr code");

    // Unreadable prot=0 VRAM buffer (must NOT dereference!)
    g_regions[0].readable = false;
    EXPECT(!scene_depth_acquire_from_objects(rt_va, md_va, 2560.0f, 1440.0f, 0.15f, 10000.0f, &sim_readable, &bad),
           "prot=0 VRAM rejected safely");
    EXPECT_EQ(bad.fail_reason, kDepthFailUnreadable, "Unreadable code");
    g_regions[0].readable = true;

    // HTILE / DCC metadata present (c_meta != 0)
    make_rdna2_card(card, vram_va, kPyrW, kPyrH, kDepthSw256BS, 9u, 0x1050000000ull);
    EXPECT(!scene_depth_acquire_from_objects(rt_va, md_va, 2560.0f, 1440.0f, 0.15f, 10000.0f, &sim_readable, &bad),
           "Compressed HTILE/DCC rejected");
    EXPECT_EQ(bad.fail_reason, kDepthFailCompressed, "Compressed code");

    // Unsupported SW_64KB_Z_X (24)
    make_rdna2_card(card, vram_va, kPyrW, kPyrH, 24u, 9u, 0ull);
    EXPECT(!scene_depth_acquire_from_objects(rt_va, md_va, 2560.0f, 1440.0f, 0.15f, 10000.0f, &sim_readable, &bad),
           "SW_64KB_Z_X rejected");
    EXPECT_EQ(bad.fail_reason, kDepthFailBadSwizzle, "BadSwizzle code");

    // Wrong format (BC7 = 98)
    make_rdna2_card(card, vram_va, kPyrW, kPyrH, kDepthSw256BS, 9u, 0ull);
    tex_obj[kTexFormat] = 98u;
    EXPECT(!scene_depth_acquire_from_objects(rt_va, md_va, 2560.0f, 1440.0f, 0.15f, 10000.0f, &sim_readable, &bad),
           "BC7 format rejected");
    EXPECT_EQ(bad.fail_reason, kDepthFailBadMeta, "BadMeta code");
    tex_obj[kTexFormat] = 41u;

    // Corrupted aliased HDR value (5.0f) at center probe
    const uint32_t center_off = scene_depth_swizzle_offset_32bpp(kPyrW / 2u, kPyrH / 2u, aw, kDepthSw256BS);
    const float bad_val = 5.0f;
    float saved_center = 0.0f;
    memcpy(&saved_center, vram + mip0_off + center_off, sizeof(float));
    memcpy(vram + mip0_off + center_off, &bad_val, sizeof(float));
    EXPECT(!scene_depth_acquire_from_objects(rt_va, md_va, 2560.0f, 1440.0f, 0.15f, 10000.0f, &sim_readable, &bad),
           "Aliased HDR float (>1.05) rejected by content sanity probe");
    EXPECT_EQ(bad.fail_reason, kDepthFailBadValues, "BadValues code");
    memcpy(vram + mip0_off + center_off, &saved_center, sizeof(float));

    // Override mechanism test
    SceneDepthDesc ovr = desc;
    ovr.source = kDepthSourceOverride;
    scene_depth_set_override(&ovr);
    SceneDepthDesc got{};
    EXPECT(scene_depth_acquire(&got, nullptr), "Override acquisition succeeds without reader");
    EXPECT_EQ(got.source, kDepthSourceOverride, "Override source preserved");
    scene_depth_set_override(nullptr);

    free(raw_alloc);
}

// =============================================================================
// TEST 4: Full 3D World Occlusion (Car, Wall, Pole, Jason's Back, VFX Rays, Edge Tiles)
//         + Bit-Exact Cross-Mode Equivalence (SW_256B_S SSE2 fast path vs all modes)
// =============================================================================
void test_world_occlusion_and_cross_mode() {
    using namespace vp::ui;
    printf("[TEST 4] Real 3D occlusion (car/pole/Jason/VFX/NaN) + cross-mode bit-identity...\n");

    constexpr uint32_t kScreenW = 1920u, kScreenH = 1080u;
    constexpr uint32_t kPyrW = 1024u, kPyrH = 512u;
    constexpr float kNear = 0.15f, kFar = 10000.0f;

    const float rz_sky   = 0.0f;
    const float rz_bldg  = metres_to_rev_z(40.0f, kNear, kFar);
    const float rz_jason_front = metres_to_rev_z(3.00f, kNear, kFar);
    const float rz_jason_back  = metres_to_rev_z(2.75f, kNear, kFar);
    const float rz_car   = metres_to_rev_z(2.00f, kNear, kFar);
    const float rz_pole  = metres_to_rev_z(2.20f, kNear, kFar);

    std::vector<float> scene(kPyrW * kPyrH, rz_sky);
    for (uint32_t y = 0u; y < kPyrH; y++) {
        for (uint32_t x = 0u; x < kPyrW; x++) {
            // Far building across lower 60% of frame
            if (y >= 200u) scene[y * kPyrW + x] = rz_bldg;
            // Foreground car on left half (x in [180..480), y in [220..440))
            if (x >= 180u && x < 480u && y >= 220u && y < 440u) scene[y * kPyrW + x] = rz_car;
            // Streetlamp pole (narrow vertical occluder x in [620..628), y in [60..480))
            if (x >= 620u && x < 628u && y >= 60u && y < 480u) scene[y * kPyrW + x] = rz_pole;
            // Jason facing camera on center-right (x in [500..560), y in [180..360))
            if (x >= 500u && x < 560u && y >= 180u && y < 360u) scene[y * kPyrW + x] = rz_jason_front;
            // Jason turned around (back closer to camera) at (x in [700..760), y in [180..360))
            if (x >= 700u && x < 760u && y >= 180u && y < 360u) scene[y * kPyrW + x] = rz_jason_back;
        }
    }

    // Inject NaN, +Inf, negative, and >1.0 garbage texels in a dedicated region
    const uint32_t nan_bits = 0x7fc00000u;
    const uint32_t inf_bits = 0x7f800000u;
    float nan_f = 0.0f, inf_f = 0.0f;
    memcpy(&nan_f, &nan_bits, 4u);
    memcpy(&inf_f, &inf_bits, 4u);
    scene[10u * kPyrW + 10u] = nan_f;
    scene[10u * kPyrW + 11u] = inf_f;
    scene[10u * kPyrW + 12u] = -0.25f;
    scene[10u * kPyrW + 13u] = 1.75f;

    // Encode into SW_256B_S and SW_LINEAR (and SW_4KB_S, SW_64KB_D) and compare ALL tiles bit-for-bit!
    auto make_desc = [&](uint32_t sw_mode, std::vector<uint8_t>& storage) -> SceneDepthDesc {
        uint64_t off = 0u, sz = 0u;
        uint32_t aw = 0u, ah = 0u;
        scene_depth_mip0_layout_32bpp(kPyrW, kPyrH, 1u, sw_mode, &off, &sz, &aw, &ah);
        storage.assign(static_cast<size_t>(sz), 0u);
        swizzle_depth_32f(scene.data(), kPyrW, kPyrH, aw, sw_mode, storage.data());
        SceneDepthDesc d{};
        d.mip0_ptr = storage.data();
        d.width = kPyrW;
        d.height = kPyrH;
        d.aligned_w = aw;
        d.aligned_h = ah;
        d.active_u_scale = 1.0f;
        d.active_v_scale = 1.0f;
        d.near_plane = kNear;
        d.far_plane = kFar;
        d.sw_mode = static_cast<uint8_t>(sw_mode);
        d.dxgi_format = 41u;
        d.mip_count = 1u;
        d.bpp = 4u;
        d.source = kDepthSourceOverride;
        d.valid = 1u;
        return d;
    };

    std::vector<uint8_t> buf_256s, buf_lin, buf_4ks, buf_64kd;
    const SceneDepthDesc d_256s = make_desc(kDepthSw256BS, buf_256s);
    const SceneDepthDesc d_lin  = make_desc(kDepthSwLinear, buf_lin);
    const SceneDepthDesc d_4ks  = make_desc(kDepthSw4KBS, buf_4ks);
    const SceneDepthDesc d_64kd = make_desc(kDepthSw64KBD, buf_64kd);

    // Check bit-for-bit identity across EVERY 64x64 tile (including partial edge tiles on 1920x1080!)
    const uint32_t tiles_x = (kScreenW + 63u) / 64u; // 30
    const uint32_t tiles_y = (kScreenH + 63u) / 64u; // 17 (last row tile_h = 56!)
    bool all_identical = true;
    bool margin_zeroed = true;
    for (uint32_t ty = 0u; ty < tiles_y && all_identical; ty++) {
        for (uint32_t tx = 0u; tx < tiles_x && all_identical; tx++) {
            const uint32_t x0 = tx * 64u, y0 = ty * 64u;
            const uint32_t tw = (x0 + 64u <= kScreenW) ? 64u : (kScreenW - x0);
            const uint32_t th = (y0 + 64u <= kScreenH) ? 64u : (kScreenH - y0);
            alignas(16) float t_256s[64 * 64], t_lin[64 * 64], t_4ks[64 * 64], t_64kd[64 * 64];
            // Pre-poison output buffers to guarantee scene_depth_fill_tile overwrites & zeros margins!
            for (int i = 0; i < 64 * 64; i++) t_256s[i] = t_lin[i] = t_4ks[i] = t_64kd[i] = 999.0f;

            scene_depth_fill_tile(d_256s, kScreenW, kScreenH, x0, y0, tw, th, t_256s);
            scene_depth_fill_tile(d_lin,  kScreenW, kScreenH, x0, y0, tw, th, t_lin);
            scene_depth_fill_tile(d_4ks,  kScreenW, kScreenH, x0, y0, tw, th, t_4ks);
            scene_depth_fill_tile(d_64kd, kScreenW, kScreenH, x0, y0, tw, th, t_64kd);

            if (memcmp(t_256s, t_lin, sizeof t_256s) != 0 ||
                memcmp(t_256s, t_4ks, sizeof t_256s) != 0 ||
                memcmp(t_256s, t_64kd, sizeof t_256s) != 0) {
                all_identical = false;
            }
            for (uint32_t ly = th; ly < 64u; ly++) {
                for (uint32_t lx = 0u; lx < 64u; lx++) {
                    if (t_256s[ly * 64u + lx] != 0.0f) margin_zeroed = false;
                }
            }
        }
    }
    EXPECT(all_identical, "SW_256B_S SSE2 fast path is bit-identical to Linear / SW_4KB_S / SW_64KB_D on all 510 tiles");
    EXPECT(margin_zeroed, "Partial bottom edge tile (th=56) margins strictly zeroed");

    // Helper to query the filled tile buffer at screen pixel (px, py)
    auto tile_z_at = [&](uint32_t px, uint32_t py) -> float {
        const uint32_t tx = px / 64u, ty = py / 64u;
        const uint32_t x0 = tx * 64u, y0 = ty * 64u;
        const uint32_t tw = (x0 + 64u <= kScreenW) ? 64u : (kScreenW - x0);
        const uint32_t th = (y0 + 64u <= kScreenH) ? 64u : (kScreenH - y0);
        alignas(16) float zbuf[64 * 64];
        scene_depth_fill_tile(d_256s, kScreenW, kScreenH, x0, y0, tw, th, zbuf);
        return zbuf[(py - y0) * 64u + (px - x0)];
    };

    // 4A: Suit at 3.0m vs sky, far building, foreground car (2.0m), streetlamp pole (2.2m)
    const float suit_rz = metres_to_rev_z(3.0f, kNear, kFar);
    const float z_sky_px  = tile_z_at(960u, 100u);   // sky
    const float z_bldg_px = tile_z_at(200u, 800u);   // far building (40m)
    const float z_car_px  = tile_z_at(600u, 650u);   // foreground car (2.0m): sx~320, sy~308
    const float z_pole_px = tile_z_at(1170u, 500u);  // pole (2.2m): sx~624, sy~237
    EXPECT(suit_rz > z_sky_px,  "Iron Man visible against sky");
    EXPECT(suit_rz > z_bldg_px, "Iron Man visible in front of 40m building");
    EXPECT(!(suit_rz > z_car_px),  "Iron Man OCCLUDED behind 2.0m foreground car");
    EXPECT(!(suit_rz > z_pole_px), "Iron Man OCCLUDED behind 2.2m streetlamp pole");

    // 4B: Standalone chest Arc Reactor:
    //   - Facing camera: chest at 3.00m, reactor sits 2cm in front at 2.98m -> VISIBLE!
    //   - Turned around: Jason's back at 2.75m, reactor on chest at 3.02m -> OCCLUDED!
    const float reactor_front_rz = metres_to_rev_z(2.98f, kNear, kFar);
    const float reactor_back_rz  = metres_to_rev_z(3.02f, kNear, kFar);
    const float z_jason_f_px = tile_z_at(994u, 570u);  // sx~530, sy~270 (front chest 3.00m)
    const float z_jason_b_px = tile_z_at(1369u, 570u); // sx~730, sy~270 (back 2.75m)
    EXPECT(reactor_front_rz > z_jason_f_px,    "Standalone Arc Reactor VISIBLE on Jason's front chest");
    EXPECT(!(reactor_back_rz > z_jason_b_px),  "Standalone Arc Reactor OCCLUDED behind Jason's back");

    // 4C: Flight VFX ray max_t truncation against foreground car (exact d3d12_suit.cpp formula!)
    const float lens_x = (kNear * kFar) / (kFar - kNear);
    const float lens_xy = lens_x * (1.0f / kFar);
    const float max_t_car = lens_x / (z_car_px + lens_xy);
    EXPECT_NEAR(max_t_car, 2.0f, 1e-3f, "VFX jet ray max_t truncates cleanly at 2.0m foreground car");
    EXPECT_NEAR(scene_depth_to_metres(z_car_px, kNear, kFar), 2.0f, 1e-3f, "scene_depth_to_metres exact match");
    EXPECT_NEAR(scene_depth_to_metres(0.0f, kNear, kFar), kFar, 1e-2f, "scene_depth_to_metres(0) == far");

    // 4D: NaN / Inf / negative / >1.0 texels sanitized to 0.0f (never falsely clip!)
    EXPECT_EQ(tile_z_at(19u, 22u), 0.0f, "NaN texel sanitized to 0.0f");
    EXPECT_EQ(tile_z_at(21u, 22u), 0.0f, "+Inf texel sanitized to 0.0f");
    EXPECT_EQ(tile_z_at(23u, 22u), 0.0f, "Negative texel sanitized to 0.0f");
    EXPECT_EQ(tile_z_at(25u, 22u), 0.0f, ">1.0 texel sanitized to 0.0f");
}

// =============================================================================
// TEST 5: Exact VIronMan shader_09 Linear-Metre Bias & shader_24 3D HUD Occlusion
// =============================================================================
void test_metre_bias_and_hud_visibility() {
    using namespace vp::ui;
    printf("[TEST 5] VIronMan shader_09 linear-metre bias & shader_24 3D HUD visibility...\n");

    constexpr uint32_t kScreenW = 1920u, kScreenH = 1080u;
    constexpr uint32_t kPyrW = 1024u, kPyrH = 512u;
    constexpr float kNear = 0.15f, kFar = 10000.0f;
    const float lens_x = (kNear * kFar) / (kFar - kNear);
    const float lens_y = 1.0f / kFar;

    // 5A: Exact algebraic equivalence: suit_rz > biased_scene_rz <=> suit_m < scene_m + tol_m
    //     across 0.5m .. 500m and all 4 upstream VIronMan tolerances (0.008, 0.040, 0.050, 0.250m)
    const float dists[] = {0.5f, 1.5f, 3.0f, 12.0f, 50.0f, 500.0f};
    const float tols[]  = {0.008f, 0.040f, 0.050f, 0.250f};
    bool eq_ok = true;
    for (float zm : dists) {
        const float scene_rz = metres_to_rev_z(zm, kNear, kFar);
        for (float tol : tols) {
            const float biased = scene_depth_apply_metre_bias(scene_rz, tol, lens_x, lens_y);
            const float expect = metres_to_rev_z(zm + tol, kNear, kFar);
            if (fabs(static_cast<double>(biased - expect)) > 1e-6) eq_ok = false;
            // Inside tolerance: suit slightly behind scene by (tol - 2mm) -> suit WINS
            const float rz_inside  = metres_to_rev_z(zm + tol - 0.002f, kNear, kFar);
            // Beyond tolerance: suit behind scene by (tol + 2mm) -> scene OCCLUDES
            const float rz_outside = metres_to_rev_z(zm + tol + 0.002f, kNear, kFar);
            if (!(rz_inside > biased) || (rz_outside > biased)) eq_ok = false;
        }
    }
    EXPECT(eq_ok, "scene_depth_apply_metre_bias matches shader_09 linear-metre math across 0.5m..500m");
    EXPECT_EQ(scene_depth_apply_metre_bias(0.0f, 0.040f, lens_x, lens_y), 0.0f, "Sky stays 0.0f under metre bias");

    // 5B: Tile-level SSE2 metre-bias verification on realistic standalone reactor / forming / wall scene
    std::vector<float> scene(kPyrW * kPyrH, 0.0f);
    for (uint32_t y = 0u; y < kPyrH; y++) {
        for (uint32_t x = 0u; x < kPyrW; x++) {
            if (x < 340u)      scene[y * kPyrW + x] = metres_to_rev_z(2.00f, kNear, kFar); // foreground wall (2.0m)
            else if (x < 680u) scene[y * kPyrW + x] = metres_to_rev_z(3.00f, kNear, kFar); // Jason front chest (3.0m)
            else               scene[y * kPyrW + x] = metres_to_rev_z(2.75f, kNear, kFar); // Jason back (2.75m)
        }
    }
    uint64_t off = 0u, sz = 0u;
    uint32_t aw = 0u, ah = 0u;
    scene_depth_mip0_layout_32bpp(kPyrW, kPyrH, 1u, kDepthSw256BS, &off, &sz, &aw, &ah);
    std::vector<uint8_t> buf_256s(static_cast<size_t>(sz), 0u);
    swizzle_depth_32f(scene.data(), kPyrW, kPyrH, aw, kDepthSw256BS, buf_256s.data());

    SceneDepthDesc d{};
    d.mip0_ptr = buf_256s.data();
    d.width = kPyrW;
    d.height = kPyrH;
    d.aligned_w = aw;
    d.aligned_h = ah;
    d.active_u_scale = 1.0f;
    d.active_v_scale = 1.0f;
    d.near_plane = kNear;
    d.far_plane = kFar;
    d.sw_mode = kDepthSw256BS;
    d.dxgi_format = 41u;
    d.mip_count = 1u;
    d.bpp = 4u;
    d.source = kDepthSourceOverride;
    d.valid = 1u;

    auto biased_tile_z = [&](uint32_t px, uint32_t py, float tol_m) -> float {
        const uint32_t x0 = (px / 64u) * 64u;
        const uint32_t y0 = (py / 64u) * 64u;
        const uint32_t tw = (x0 + 64u <= kScreenW) ? 64u : (kScreenW - x0);
        const uint32_t th = (y0 + 64u <= kScreenH) ? 64u : (kScreenH - y0);
        alignas(16) float z_sse[64 * 64], z_raw[64 * 64];
        scene_depth_fill_tile_metres_bias(d, kScreenW, kScreenH, x0, y0, tw, th, z_sse, tol_m, lens_x, lens_y);
        scene_depth_fill_tile(d, kScreenW, kScreenH, x0, y0, tw, th, z_raw, 0.0f);
        // Verify SSE2 scratch-grid path matches scalar apply_metre_bias on every pixel of the tile!
        bool tile_match = true;
        for (uint32_t ly = 0u; ly < th && tile_match; ly++) {
            for (uint32_t lx = 0u; lx < tw; lx++) {
                const float exp_z = scene_depth_apply_metre_bias(z_raw[ly * 64u + lx], tol_m, lens_x, lens_y);
                if (fabs(static_cast<double>(z_sse[ly * 64u + lx] - exp_z)) > 1e-6) {
                    tile_match = false;
                    break;
                }
            }
        }
        EXPECT(tile_match, "SSE2 scene_depth_fill_tile_metres_bias matches scalar apply_metre_bias across tile");
        return z_sse[(py - y0) * 64u + (px - x0)];
    };

    // Standalone chest Arc Reactor (K.form.z = 0.040m):
    //   - On Jason's front chest (3.00m): even if reactor vertex sits 1.5cm embedded in shirt (3.015m),
    //     +4cm tolerance keeps it 100% VISIBLE (zero z-fighting / depth-pyramid quantization clipping!).
    //   - Behind Jason's back (2.75m vs reactor at 3.00m): 25cm > 4cm -> 100% OCCLUDED!
    //   - Behind foreground wall (2.00m vs reactor at 3.00m): 100cm > 4cm -> 100% OCCLUDED!
    const float rz_reactor_embedded = metres_to_rev_z(3.015f, kNear, kFar);
    const float rz_reactor_center   = metres_to_rev_z(3.000f, kNear, kFar);
    EXPECT(rz_reactor_embedded > biased_tile_z(960u, 540u, 0.040f),
           "Standalone Arc Reactor (+4cm) visible on Jason's front chest with zero shirt z-fighting");
    EXPECT(!(rz_reactor_center > biased_tile_z(1600u, 540u, 0.040f)),
           "Standalone Arc Reactor (+4cm) 100% occluded behind Jason's back");
    EXPECT(!(rz_reactor_center > biased_tile_z(300u, 540u, 0.040f)),
           "Standalone Arc Reactor (+4cm) 100% occluded behind foreground wall");

    // Suit forming wave (K.form.z = 0.250m):
    //   - Forming plate at 3.15m over Jason's visible torso (3.00m) -> VISIBLE (+25cm tolerance)
    //   - Forming plate behind foreground wall (2.00m) -> OCCLUDED (115cm >> 25cm)
    const float rz_forming = metres_to_rev_z(3.15f, kNear, kFar);
    EXPECT(rz_forming > biased_tile_z(960u, 540u, 0.250f),
           "Forming nanotech plate (+25cm) cleanly visible over Jason's torso");
    EXPECT(!(rz_forming > biased_tile_z(300u, 540u, 0.250f)),
           "Forming nanotech plate (+25cm) still occluded behind foreground wall");

    // 5C: Exact VIronMan shader_24 (L509-575) 3D plasma beam & 3D HUD scanner marker occlusion
    //   Wall at x<340 (u < 0.332) is 2.0m; Jason chest at u=0.50 is 3.0m; sky if depth==0.
    //   1) 3D repulsor/unibeam beam (behind_keep=0.0, self_m=3.0):
    const float vis_beam_behind_wall = scene_depth_hud_visibility(d, 0.15f, 0.50f, 5.0f, 3.0f, 0.0f);
    const float vis_beam_in_front    = scene_depth_hud_visibility(d, 0.50f, 0.50f, 2.5f, 3.0f, 0.0f);
    const float vis_beam_at_hand     = scene_depth_hud_visibility(d, 0.50f, 0.50f, 3.05f, 3.0f, 0.0f);
    EXPECT_NEAR(vis_beam_behind_wall, 0.0f, 1e-4f, "shader_24 3D beam at 5m is 100% occluded behind 2m wall");
    EXPECT_NEAR(vis_beam_in_front,    1.0f, 1e-4f, "shader_24 3D beam at 2.5m is 100% visible in front of 3m scene");
    EXPECT_NEAR(vis_beam_at_hand,     1.0f, 1e-4f, "shader_24 3D beam at 3.05m does not self-clip within bias");

    //   2) 3D scanner target marker (Q.x = 1/30m -> depth=30m, Q.y = 0.35 behind_keep):
    //      - Behind 2.0m foreground (< self_m=3.0m): hard-occluded -> vis == 0.0!
    //      - Behind 10.0m distant wall (>= self_m=3.0m): dimmed to Q.y == 0.35!
    const float vis_marker_near_occ = scene_depth_hud_visibility(d, 0.15f, 0.50f, 30.0f, 3.0f, 0.35f);
    EXPECT_NEAR(vis_marker_near_occ, 0.0f, 1e-4f, "shader_24 3D marker occluded by foreground (< self_m) -> 0.0");

    // Place a 10m wall in a tiny synthetic depth buffer for >= self_m behind_keep check
    std::vector<float> wall10(64u * 64u, metres_to_rev_z(10.0f, kNear, kFar));
    SceneDepthDesc d10 = d;
    d10.mip0_ptr = reinterpret_cast<const uint8_t*>(wall10.data());
    d10.width = 64u; d10.height = 64u; d10.aligned_w = 64u; d10.aligned_h = 64u;
    d10.sw_mode = kDepthSwLinear;
    const float vis_marker_far_occ = scene_depth_hud_visibility(d10, 0.50f, 0.50f, 30.0f, 3.0f, 0.35f);
    EXPECT_NEAR(vis_marker_far_occ, 0.35f, 1e-4f, "shader_24 3D marker behind 10m wall (>= self_m) dims to Q.y=0.35");

    //   3) Invalid depth descriptor safely returns 1.0f (fail-open visibility)
    SceneDepthDesc inv{};
    EXPECT_EQ(scene_depth_hud_visibility(inv, 0.5f, 0.5f, 10.0f, 3.0f, 0.0f), 1.0f,
              "shader_24 hud_visibility returns 1.0f when scene depth unavailable");
}

// =============================================================================
// TEST 6: Performance Benchmark (60 touched 64x64 tiles @ 1920x1080, raw & metre-biased)
// =============================================================================
void test_performance_budget() {
    using namespace vp::ui;
    printf("[TEST 6] Performance benchmark (60 touched 64x64 tiles @ 1920x1080, SW_256B_S)...\n");

    constexpr uint32_t kPyrW = 1024u, kPyrH = 512u;
    uint64_t off = 0u, sz = 0u;
    uint32_t aw = 0u, ah = 0u;
    scene_depth_mip0_layout_32bpp(kPyrW, kPyrH, 1u, kDepthSw256BS, &off, &sz, &aw, &ah);
    std::vector<uint8_t> buf(static_cast<size_t>(sz), 0u);
    const float fill_z = metres_to_rev_z(4.0f, 0.15f, 10000.0f);
    for (size_t i = 0u; i < sz; i += 4u) memcpy(buf.data() + i, &fill_z, 4u);

    SceneDepthDesc d{};
    d.mip0_ptr = buf.data();
    d.width = kPyrW;
    d.height = kPyrH;
    d.aligned_w = aw;
    d.aligned_h = ah;
    d.active_u_scale = 1.0f;
    d.active_v_scale = 1.0f;
    d.near_plane = 0.15f;
    d.far_plane = 10000.0f;
    d.sw_mode = kDepthSw256BS;
    d.dxgi_format = 41u;
    d.mip_count = 1u;
    d.bpp = 4u;
    d.source = kDepthSourceOverride;
    d.valid = 1u;

    alignas(16) float out_tile[64 * 64];
    constexpr int kIters = 100;
    constexpr int kTouchedTiles = 60;

    // Warmup
    scene_depth_fill_tile(d, 1920u, 1080u, 640u, 256u, 64u, 64u, out_tile);

    struct timespec t0{}, t1{};
    clock_gettime(CLOCK_MONOTONIC, &t0);
    volatile float sink = 0.0f;
    for (int it = 0; it < kIters; it++) {
        for (int t = 0; t < kTouchedTiles; t++) {
            const uint32_t tx = 10u + static_cast<uint32_t>(t % 10);
            const uint32_t ty = 4u + static_cast<uint32_t>(t / 10);
            scene_depth_fill_tile(d, 1920u, 1080u, tx * 64u, ty * 64u, 64u, 64u, out_tile);
            sink += out_tile[0];
        }
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    const double elapsed_ms =
        (static_cast<double>(t1.tv_sec - t0.tv_sec) * 1000.0) +
        (static_cast<double>(t1.tv_nsec - t0.tv_nsec) * 1e-6);
    const double per_frame_ms = elapsed_ms / static_cast<double>(kIters);
    const double per_tile_us  = (per_frame_ms * 1000.0) / static_cast<double>(kTouchedTiles);
    printf("  60 tiles raw    (1 thread): %.3f ms/frame (%.2f us/tile; 4 workers ~= %.3f ms) [sink=%.1f]\n",
           per_frame_ms, per_tile_us, per_frame_ms * 0.25, static_cast<double>(sink));
    EXPECT(per_frame_ms < 5.0, "Single-threaded ASan 60-tile raw decode well within budget");

    // Metre-biased 60-tile benchmark (matching standalone reactor / full suit / forming)
    clock_gettime(CLOCK_MONOTONIC, &t0);
    volatile float sink_b = 0.0f;
    for (int it = 0; it < kIters; it++) {
        for (int t = 0; t < kTouchedTiles; t++) {
            const uint32_t tx = 10u + static_cast<uint32_t>(t % 10);
            const uint32_t ty = 4u + static_cast<uint32_t>(t / 10);
            scene_depth_fill_tile_metres_bias(d, 1920u, 1080u, tx * 64u, ty * 64u, 64u, 64u,
                                              out_tile, 0.040f, 0.15000225f, 0.0001f);
            sink_b += out_tile[0];
        }
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    const double elapsed_b_ms =
        (static_cast<double>(t1.tv_sec - t0.tv_sec) * 1000.0) +
        (static_cast<double>(t1.tv_nsec - t0.tv_nsec) * 1e-6);
    const double per_frame_b_ms = elapsed_b_ms / static_cast<double>(kIters);
    const double per_tile_b_us  = (per_frame_b_ms * 1000.0) / static_cast<double>(kTouchedTiles);
    printf("  60 tiles biased (1 thread): %.3f ms/frame (%.2f us/tile; 4 workers ~= %.3f ms) [sink=%.1f]\n",
           per_frame_b_ms, per_tile_b_us, per_frame_b_ms * 0.25, static_cast<double>(sink_b));
    EXPECT(per_frame_b_ms < 5.0, "Single-threaded ASan 60-tile metre-biased decode well within budget");
}

// Helper encoders for R11G11B10_FLOAT and R16G16B16A16_FLOAT golden unit tests.
uint32_t encode_uf11(float f) {
    if (f <= 0.0f) return 0u;
    uint32_t bits = 0u;
    memcpy(&bits, &f, 4u);
    const uint32_t e = (bits >> 23) & 0xffu;
    const uint32_t m = bits & 0x7fffffu;
    if (e == 255u) return (31u << 6) | (m ? 1u : 0u);
    if (e < 113u) {
        // Subnormal
        const int shift = 113 - static_cast<int>(e);
        if (shift > 7) return 0u;
        const uint32_t sig = (0x800000u | m) >> (17 + shift);
        return sig & 0x3fu;
    }
    const uint32_t e5 = e - 112u;
    if (e5 >= 31u) return (30u << 6) | 0x3fu;
    return (e5 << 6) | (m >> 17);
}

uint32_t encode_uf10(float f) {
    if (f <= 0.0f) return 0u;
    uint32_t bits = 0u;
    memcpy(&bits, &f, 4u);
    const uint32_t e = (bits >> 23) & 0xffu;
    const uint32_t m = bits & 0x7fffffu;
    if (e == 255u) return (31u << 5) | (m ? 1u : 0u);
    if (e < 113u) {
        const int shift = 113 - static_cast<int>(e);
        if (shift > 6) return 0u;
        const uint32_t sig = (0x800000u | m) >> (18 + shift);
        return sig & 0x1fu;
    }
    const uint32_t e5 = e - 112u;
    if (e5 >= 31u) return (30u << 5) | 0x1fu;
    return (e5 << 5) | (m >> 18);
}

uint32_t pack_r11g11b10f(float r, float g, float b) {
    return (encode_uf11(r) & 0x7ffu) |
           ((encode_uf11(g) & 0x7ffu) << 11) |
           ((encode_uf10(b) & 0x3ffu) << 22);
}

uint16_t encode_f16(float f) {
    uint32_t bits = 0u;
    memcpy(&bits, &f, 4u);
    const uint16_t sign = static_cast<uint16_t>((bits >> 16) & 0x8000u);
    const uint32_t e = (bits >> 23) & 0xffu;
    const uint32_t m = bits & 0x7fffffu;
    if (e == 255u) return static_cast<uint16_t>(sign | (31u << 10) | (m ? 1u : 0u));
    if (e < 113u) {
        const int shift = 113 - static_cast<int>(e);
        if (shift > 11) return sign;
        const uint32_t sig = (0x800000u | m) >> (13 + shift);
        return static_cast<uint16_t>(sign | (sig & 0x3ffu));
    }
    const uint32_t e5 = e - 112u;
    if (e5 >= 31u) return static_cast<uint16_t>(sign | (30u << 10) | 0x3ffu);
    return static_cast<uint16_t>(sign | (e5 << 10) | (m >> 13));
}

uint64_t pack_rgba16f(float r, float g, float b, float a = 1.0f) {
    return static_cast<uint64_t>(encode_f16(r)) |
           (static_cast<uint64_t>(encode_f16(g)) << 16) |
           (static_cast<uint64_t>(encode_f16(b)) << 32) |
           (static_cast<uint64_t>(encode_f16(a)) << 48);
}

// =============================================================================
// TEST 7: 4-Worker Parallel Onion RAM Snapshot & Mid-Frame GPU Mutation Immunity
// =============================================================================
void test_parallel_onion_snapshot() {
    using namespace vp::ui;
    printf("[TEST 7] 4-worker parallel Onion RAM snapshot & source-mutation immunity...\n");

    constexpr uint32_t kPyrW = 1024u, kPyrH = 512u;
    uint64_t off = 0u, sz = 0u;
    uint32_t aw = 0u, ah = 0u;
    scene_depth_mip0_layout_32bpp(kPyrW, kPyrH, 1u, kDepthSw256BS, &off, &sz, &aw, &ah);
    EXPECT_EQ(sz, 2097152ull, "1024x512 SW_256B_S mip0 size is 2MB");

    std::vector<float> linear(kPyrW * kPyrH, 0.0f);
    for (uint32_t y = 0u; y < kPyrH; y++) {
        for (uint32_t x = 0u; x < kPyrW; x++) {
            const float z_m = 2.0f + 0.03f * static_cast<float>(x) + 0.05f * static_cast<float>(y);
            linear[y * kPyrW + x] = metres_to_rev_z(z_m, 0.15f, 10000.0f);
        }
    }
    std::vector<uint8_t> vram(static_cast<size_t>(sz), 0u);
    swizzle_depth_32f(linear.data(), kPyrW, kPyrH, aw, kDepthSw256BS, vram.data());

    SceneDepthDesc d{};
    d.mip0_ptr = vram.data();
    d.base_va = reinterpret_cast<uint64_t>(vram.data());
    d.mip0_bytes = sz;
    d.width = kPyrW;
    d.height = kPyrH;
    d.aligned_w = aw;
    d.aligned_h = ah;
    d.active_u_scale = 1.0f;
    d.active_v_scale = 1.0f;
    d.near_plane = 0.15f;
    d.far_plane = 10000.0f;
    d.probe_center = linear[(kPyrH / 2u) * kPyrW + (kPyrW / 2u)];
    d.probe_min = 0.002f;
    d.probe_max = 0.075f;
    d.sw_mode = kDepthSw256BS;
    d.dxgi_format = 41u;
    d.mip_count = 10u;
    d.bpp = 4u;
    d.source = kDepthSourcePyramid;
    d.valid = 1u;

    EXPECT_EQ(scene_depth_snapshot_bytes(d), static_cast<size_t>(sz), "snapshot_bytes matches mip0_bytes");
    SceneDepthDesc invalid_d{};
    EXPECT_EQ(scene_depth_snapshot_bytes(invalid_d), 0u, "snapshot_bytes(invalid) == 0");

    // Capture golden reference tile BEFORE snapshot/mutation
    alignas(16) float ref_tile[64 * 64];
    scene_depth_fill_tile(d, 1920u, 1080u, 640u, 320u, 64u, 64u, ref_tile);

    // Undersized buffer must be rejected cleanly
    std::vector<uint8_t> too_small(1024u, 0xAAu);
    EXPECT(!scene_depth_commit_snapshot(&d, too_small.data(), too_small.size()),
           "Undersized snapshot buffer rejected");
    EXPECT_EQ(d.snapshotted, 0u, "snapshotted remains 0 on rejected commit");

    // Test exact partition across worker counts 1, 3, 4, 7 on full 2MB buffer
    std::vector<uint8_t> snap(static_cast<size_t>(sz), 0xCCu);
    const uint32_t worker_counts[] = {1u, 3u, 4u, 7u};
    for (uint32_t nw : worker_counts) {
        memset(snap.data(), 0xCC, snap.size());
        for (uint32_t w = 0u; w < nw; w++) {
            scene_depth_snapshot_slice(d, snap.data(), snap.size(), w, nw);
        }
        EXPECT(memcmp(snap.data(), vram.data(), snap.size()) == 0,
               "Parallel snapshot slices reconstruct exact bit-identical 2MB buffer");
    }

    // Test non-64B-aligned tail sizes (16B & 137B) under 4 workers
    {
        const size_t odd_sizes[] = {16u, 137u, 255u};
        for (size_t osz : odd_sizes) {
            std::vector<uint8_t> src(osz), dst(osz, 0x55u);
            for (size_t i = 0u; i < osz; i++) src[i] = static_cast<uint8_t>((i * 37u + 11u) & 0xffu);
            SceneDepthDesc td = d;
            td.mip0_ptr = src.data();
            td.mip0_bytes = osz;
            for (uint32_t w = 0u; w < 4u; w++) {
                scene_depth_snapshot_slice(td, dst.data(), dst.size(), w, 4u);
            }
            EXPECT(memcmp(dst.data(), src.data(), osz) == 0, "Odd-size 4-worker slice copy exact");
        }
    }

    // Commit snapshot and mutate source VRAM (simulating mid-frame GPU Pass 0x41/0x42/0x52 overwrite!)
    EXPECT(scene_depth_commit_snapshot(&d, snap.data(), snap.size()), "Commit snapshot succeeds");
    EXPECT_EQ(d.snapshotted, 1u, "d.snapshotted == 1 after commit");
    EXPECT(d.mip0_ptr == snap.data(), "d.mip0_ptr points to frozen Onion RAM buffer");

    memset(vram.data(), 0xFF, vram.size()); // Destroy source Garlic VRAM!
    alignas(16) float post_tile[64 * 64];
    scene_depth_fill_tile(d, 1920u, 1080u, 640u, 320u, 64u, 64u, post_tile);
    EXPECT(memcmp(ref_tile, post_tile, sizeof ref_tile) == 0,
           "Frozen Onion snapshot is 100% immune to mid-frame GPU VRAM overwrite");

    // Audit line check (must include snap=1, zc=, t=, b=, r95= and stay < 200 chars!)
    char audit[256]{};
    scene_depth_format_audit(d, audit, sizeof audit, nullptr);
    printf("  audit(z): %s (len=%zu)\n", audit, strlen(audit));
    EXPECT(strlen(audit) > 40u && strlen(audit) < 200u, "Depth audit line strictly < 200 chars");
    EXPECT(strstr(audit, "src=pyr 1024x512 sw=1 m=10 drs=1.00x1.00 snap=1") != nullptr,
           "Depth audit includes layout + snap=1");
    EXPECT(strstr(audit, " t=") != nullptr && strstr(audit, " b=") != nullptr && strstr(audit, " r95=") != nullptr,
           "Depth audit includes top/bot/r95 samples");

    // Benchmark 2MB snapshot copy (4 slices sequentially; 4 workers ~= 1/4)
    SceneDepthDesc bench_d = d;
    bench_d.mip0_ptr = vram.data();
    struct timespec t0{}, t1{};
    clock_gettime(CLOCK_MONOTONIC, &t0);
    constexpr int kCopyIters = 40;
    for (int it = 0; it < kCopyIters; it++) {
        for (uint32_t w = 0u; w < 4u; w++) {
            scene_depth_snapshot_slice(bench_d, snap.data(), snap.size(), w, 4u);
        }
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    const double copy_ms =
        ((static_cast<double>(t1.tv_sec - t0.tv_sec) * 1000.0) +
         (static_cast<double>(t1.tv_nsec - t0.tv_nsec) * 1e-6)) /
        static_cast<double>(kCopyIters);
    printf("  2MB snapshot (1 thread): %.3f ms (4 workers ~= %.3f ms)\n", copy_ms, copy_ms * 0.25);
    EXPECT(copy_ms < 25.0, "2MB Onion snapshot well within budget even under ASan");
}

// =============================================================================
// TEST 8: 64bpp RDNA2 Swizzle, HDR Decoders, Live Scene Env Acquisition & IBL Grid
// =============================================================================
void test_64bpp_swizzle_and_hdr_env_ibl() {
    using namespace vp::ui;
    printf("[TEST 8] 64bpp RDNA2 swizzle, HDR decoders, SceneEnvDesc acquisition & IBL sampling...\n");

    // 8A: Exact 64bpp swizzle vs Mesa PATTERNS_4K[3], PATTERNS_64K[3], & D3D12 64bpp Standard Swizzle!
    static constexpr int8_t kPatS64[16] = {0, 0, 0, 1, -1, -2, 2, 3, -3, 4, -4, 5, -5, 6, -6, 7};
    static constexpr int8_t kPatD64[16] = {0, 0, 0, 1, -1, 2, 3, -2, -3, 4, -4, 5, -5, 6, -6, 7};
    constexpr uint32_t kDx12XBytes64 = 0xAACFu;
    constexpr uint32_t kDx12Y64      = 0x5530u;

    for (uint32_t y = 0u; y < 64u; y++) {
        for (uint32_t x = 0u; x < 128u; x++) {
            const uint32_t dx12_64k = ref_pdep_u32(x * 8u, kDx12XBytes64) | ref_pdep_u32(y, kDx12Y64);
            const uint32_t mesa_64k = ref_addrlib_in_tile(kPatS64, 16u, x, y);
            const uint32_t got_64k  = scene_depth_swizzle_offset_64bpp(x, y, 128u, kDepthSw64KBS);
            if (dx12_64k != mesa_64k || got_64k != dx12_64k) {
                EXPECT_EQ(got_64k, dx12_64k, "64bpp SW_64KB_S mismatch vs D3D12 0xAACF/0x5530");
                return;
            }
            if (x < 32u && y < 16u) {
                const uint32_t got_4k = scene_depth_swizzle_offset_64bpp(x, y, 32u, kDepthSw4KBS);
                if (got_4k != (dx12_64k & 0xfffu)) {
                    EXPECT_EQ(got_4k, dx12_64k & 0xfffu, "64bpp SW_4KB_S mismatch");
                    return;
                }
            }
            if (x < 8u && y < 4u) {
                const uint32_t got_256 = scene_depth_swizzle_offset_64bpp(x, y, 8u, kDepthSw256BS);
                if (got_256 != (dx12_64k & 0xffu)) {
                    EXPECT_EQ(got_256, dx12_64k & 0xffu, "64bpp SW_256B_S mismatch");
                    return;
                }
            }
            const uint32_t mesa_d = ref_addrlib_in_tile(kPatD64, 16u, x, y);
            const uint32_t got_d  = scene_depth_swizzle_offset_64bpp(x, y, 128u, kDepthSw64KBD);
            if (got_d != mesa_d) {
                EXPECT_EQ(got_d, mesa_d, "64bpp SW_64KB_D mismatch vs Mesa PATTERNS_64K[3]");
                return;
            }
            if (x < 32u && y < 16u) {
                const uint32_t got_d4 = scene_depth_swizzle_offset_64bpp(x, y, 32u, kDepthSw4KBD);
                if (got_d4 != (mesa_d & 0xfffu)) {
                    EXPECT_EQ(got_d4, mesa_d & 0xfffu, "64bpp SW_4KB_D mismatch");
                    return;
                }
            }
            if (x < 8u && y < 4u) {
                const uint32_t got_d256 = scene_depth_swizzle_offset_64bpp(x, y, 8u, kDepthSw256BD);
                if (got_d256 != (mesa_d & 0xffu)) {
                    EXPECT_EQ(got_d256, mesa_d & 0xffu, "64bpp SW_256B_D mismatch");
                    return;
                }
            }
        }
    }
    EXPECT(true, "All 128x64 SW_*_S and SW_*_D 64bpp coordinates match D3D12 + Mesa addrlib bit-for-bit");

    // 64bpp multi-tile 256x128 bijections for all 7 supported modes
    const uint32_t modes[] = {
        kDepthSwLinear, kDepthSw256BS, kDepthSw256BD,
        kDepthSw4KBS, kDepthSw4KBD, kDepthSw64KBS, kDepthSw64KBD
    };
    for (uint32_t m : modes) {
        constexpr uint32_t W = 256u, H = 128u;
        std::vector<uint8_t> seen(W * H, 0u);
        bool ok = true;
        for (uint32_t y = 0u; y < H && ok; y++) {
            for (uint32_t x = 0u; x < W && ok; x++) {
                const uint32_t off64 = scene_depth_swizzle_offset_64bpp(x, y, W, m);
                if ((off64 & 7u) != 0u || (off64 >> 3) >= W * H || seen[off64 >> 3] != 0u) {
                    ok = false;
                } else {
                    seen[off64 >> 3] = 1u;
                }
            }
        }
        EXPECT(ok, "Multi-tile 256x128 64bpp swizzle is a strict bijection");
    }

    // 64bpp mip0 layout checks (GTA VI main_hdr 2560x1440 1-mip SW_64KB_S aligns 1440 -> 1472!)
    {
        uint64_t off64 = 0u, sz64 = 0u;
        uint32_t aw64 = 0u, ah64 = 0u;
        const uint64_t tot64 = scene_depth_mip0_layout_64bpp(2560u, 1440u, 1u, kDepthSw64KBS, &off64, &sz64, &aw64, &ah64);
        EXPECT_EQ(aw64, 2560u, "2560x1440 64bpp SW_64KB_S aligned_w");
        EXPECT_EQ(ah64, 1472u, "2560x1440 64bpp SW_64KB_S aligned_h (1440 -> 1472)");
        EXPECT_EQ(off64, 0ull, "1-mip 64bpp mip0_offset == 0");
        EXPECT_EQ(tot64, 2560ull * 1472ull * 8ull, "2560x1440 64bpp SW_64KB_S total bytes");
    }

    // 8B: Golden tests for R11G11B10_FLOAT & R16G16B16A16_FLOAT decoders
    {
        float rgb[3] = {};
        scene_env_decode_r11g11b10f(pack_r11g11b10f(0.0f, 1.0f, 1.5f), rgb);
        EXPECT_NEAR(rgb[0], 0.0f, 1e-6f, "R11G11B10F decode 0.0");
        EXPECT_NEAR(rgb[1], 1.0f, 1e-6f, "R11G11B10F decode 1.0");
        EXPECT_NEAR(rgb[2], 1.5f, 1e-6f, "R11G11B10F decode 1.5");

        scene_env_decode_r11g11b10f(pack_r11g11b10f(0.25f, 16.0f, 64.0f), rgb);
        EXPECT_NEAR(rgb[0], 0.25f, 1e-6f, "R11G11B10F decode 0.25");
        EXPECT_NEAR(rgb[1], 16.0f, 1e-5f, "R11G11B10F decode 16.0");
        EXPECT_NEAR(rgb[2], 64.0f, 1e-4f, "R11G11B10F decode 64.0");

        // Subnormals: m=1 -> 1/1048576 (uf11), 1/524288 (uf10)
        scene_env_decode_r11g11b10f(1u | (1u << 11) | (1u << 22), rgb);
        EXPECT_NEAR(rgb[0], 1.0f / 1048576.0f, 1e-9f, "uf11 smallest subnormal");
        EXPECT_NEAR(rgb[1], 1.0f / 1048576.0f, 1e-9f, "uf11 G smallest subnormal");
        EXPECT_NEAR(rgb[2], 1.0f / 524288.0f,  1e-9f, "uf10 B smallest subnormal");

        // Inf / NaN -> 0.0f
        scene_env_decode_r11g11b10f((31u << 6) | ((31u << 6 | 5u) << 11) | ((31u << 5) << 22), rgb);
        EXPECT_EQ(rgb[0], 0.0f, "uf11 +Inf -> 0.0");
        EXPECT_EQ(rgb[1], 0.0f, "uf11 NaN -> 0.0");
        EXPECT_EQ(rgb[2], 0.0f, "uf10 +Inf -> 0.0");

        // RGBA16F normal, subnormal, negative, Inf/NaN
        scene_env_decode_rgba16f(pack_rgba16f(0.25f, 1.5f, 16.0f), rgb);
        EXPECT_NEAR(rgb[0], 0.25f, 1e-6f, "RGBA16F decode 0.25");
        EXPECT_NEAR(rgb[1], 1.5f,  1e-6f, "RGBA16F decode 1.5");
        EXPECT_NEAR(rgb[2], 16.0f, 1e-5f, "RGBA16F decode 16.0");

        const uint64_t sub_neg_inf =
            static_cast<uint64_t>(1u) |                               // f16 smallest subnormal 2^-24
            (static_cast<uint64_t>(encode_f16(-2.0f)) << 16) |        // negative -> clamped to 0
            (static_cast<uint64_t>(31u << 10) << 32);                 // +Inf -> 0
        scene_env_decode_rgba16f(sub_neg_inf, rgb);
        EXPECT_NEAR(rgb[0], 1.0f / 16777216.0f, 1e-10f, "f16 smallest subnormal");
        EXPECT_EQ(rgb[1], 0.0f, "f16 negative clamped to 0.0");
        EXPECT_EQ(rgb[2], 0.0f, "f16 +Inf -> 0.0");
    }

    // 8C & 8D: Synthetic PS5 half-res R11G11B10F (Bloom HDR input) acquisition + IBL grid
    {
        constexpr uint32_t kW = 1280u, kH = 720u;
        uint64_t off = 0u, sz = 0u;
        uint32_t aw = 0u, ah = 0u;
        scene_depth_mip0_layout_32bpp(kW, kH, 1u, kDepthSw256BS, &off, &sz, &aw, &ah);

        void* raw = nullptr;
        EXPECT_EQ(posix_memalign(&raw, 256u, static_cast<size_t>(sz)), 0, "256B alloc half-HDR");
        uint8_t* const vram = static_cast<uint8_t*>(raw);
        memset(vram, 0, static_cast<size_t>(sz));

        // Paint Vice City scene: top 1/3 bright sky (1.5, 2.5, 4.0), middle 1/3 golden horizon
        // (2.0, 1.25, 0.5), bottom 1/3 dark road (0.25, 0.25, 0.25)
        const uint32_t p_sky = pack_r11g11b10f(1.5f, 2.5f, 4.0f);
        const uint32_t p_hor = pack_r11g11b10f(2.0f, 1.25f, 0.5f);
        const uint32_t p_gnd = pack_r11g11b10f(0.25f, 0.25f, 0.25f);
        for (uint32_t y = 0u; y < kH; y++) {
            const uint32_t px = (y < kH / 3u) ? p_sky : ((y < (2u * kH) / 3u) ? p_hor : p_gnd);
            for (uint32_t x = 0u; x < kW; x++) {
                const uint32_t o = scene_depth_swizzle_offset_32bpp(x, y, aw, kDepthSw256BS);
                memcpy(vram + o, &px, 4u);
            }
        }

        alignas(16) uint32_t card[8]{};
        const uint64_t vram_va = reinterpret_cast<uint64_t>(vram);
        make_rdna2_card(card, vram_va, kW, kH, kDepthSw256BS, 9u, 0ull);

        alignas(16) uint8_t tex_obj[0x100]{};
        const uint64_t card_va = reinterpret_cast<uint64_t>(card);
        const uint16_t w16 = kW, h16 = kH;
        const uint32_t tb32 = static_cast<uint32_t>(sz);
        memcpy(tex_obj + kTexPixels, &vram_va, 8u);
        memcpy(tex_obj + kTexWidth, &w16, 2u);
        memcpy(tex_obj + kTexHeight, &h16, 2u);
        tex_obj[0x3e] = 1u;
        tex_obj[kTexFormat] = 26u; // DXGI_FORMAT_R11G11B10_FLOAT
        tex_obj[0x42] = 1u;
        memcpy(tex_obj + kTexBytes, &tb32, 4u);
        memcpy(tex_obj + kTexCard, &card_va, 8u);

        alignas(16) uint8_t rt_wrap[0x20]{};
        const uint64_t tex_va = reinterpret_cast<uint64_t>(tex_obj);
        memcpy(rt_wrap + 0x08, &tex_va, 8u);

        g_regions.clear();
        add_region(vram, static_cast<size_t>(sz), true);
        add_region(card, sizeof card, true);
        add_region(tex_obj, sizeof tex_obj, true);
        add_region(rt_wrap, sizeof rt_wrap, true);

        const uint64_t rt_va = reinterpret_cast<uint64_t>(rt_wrap);
        SceneEnvDesc env{};
        EXPECT(scene_env_acquire_from_objects(rt_va, 0ull, 0.0f, 0.0f, kEnvSourceHalfHdrB, &sim_readable, &env),
               "Half-res R11G11B10F env acquisition succeeds");
        EXPECT_EQ(env.valid, 1u, "env.valid == 1");
        EXPECT_EQ(env.bpp, 4u, "R11G11B10F bpp == 4");
        EXPECT_NEAR(env.probe_rgb[0], 2.0f,  1e-3f, "Center probe horizon R");
        EXPECT_NEAR(env.probe_rgb[1], 1.25f, 1e-3f, "Center probe horizon G");
        EXPECT_NEAR(env.probe_rgb[2], 0.5f,  1e-3f, "Center probe horizon B");

        // Sample 16x9 linear HDR grid + sky/hor/gnd band averages
        std::vector<float> grid(16u * 9u * 3u, 0.0f);
        float sky[3] = {}, hor[3] = {}, gnd[3] = {}, luma = 0.0f;
        EXPECT(scene_env_sample_grid(env, 16u, 9u, grid.data(), sky, hor, gnd, &luma),
               "scene_env_sample_grid(16x9) succeeds");
        EXPECT_NEAR(sky[0], 1.5f,  1e-3f, "Sky band R == 1.5");
        EXPECT_NEAR(sky[1], 2.5f,  1e-3f, "Sky band G == 2.5");
        EXPECT_NEAR(sky[2], 4.0f,  1e-3f, "Sky band B == 4.0");
        EXPECT_NEAR(hor[0], 2.0f,  1e-3f, "Horizon band R == 2.0");
        EXPECT_NEAR(hor[1], 1.25f, 1e-3f, "Horizon band G == 1.25");
        EXPECT_NEAR(hor[2], 0.5f,  1e-3f, "Horizon band B == 0.5");
        EXPECT_NEAR(gnd[0], 0.25f, 1e-3f, "Ground band R == 0.25");
        EXPECT_NEAR(gnd[1], 0.25f, 1e-3f, "Ground band G == 0.25");
        EXPECT_NEAR(gnd[2], 0.25f, 1e-3f, "Ground band B == 0.25");
        const float exp_luma =
            ((0.2126f * 1.5f + 0.7152f * 2.5f + 0.0722f * 4.0f) +
             (0.2126f * 2.0f + 0.7152f * 1.25f + 0.0722f * 0.5f) +
             (0.2126f * 0.25f + 0.7152f * 0.25f + 0.0722f * 0.25f)) / 3.0f;
        EXPECT_NEAR(luma, exp_luma, 1e-3f, "Mean Rec.709 luminance matches analytical value");

        // Audit line check (<200 chars, env=hdrB + sky/hor/gnd/L)
        char env_audit[256]{};
        scene_env_format_audit(env, env_audit, sizeof env_audit, nullptr);
        printf("  audit(env): %s (len=%zu)\n", env_audit, strlen(env_audit));
        EXPECT(strlen(env_audit) > 40u && strlen(env_audit) < 200u, "Env audit line strictly < 200 chars");
        EXPECT(strstr(env_audit, "env=hdrB 1280x720 f=26 s=1") != nullptr, "Env audit header");
        EXPECT(strstr(env_audit, "sky=1.50,2.50,4.00") != nullptr, "Env audit sky RGB");

        // Rejection tests: DCC active, unreadable prot=0, NaN at center probe
        SceneEnvDesc bad{};
        make_rdna2_card(card, vram_va, kW, kH, kDepthSw256BS, 9u, 0x1050000000ull);
        EXPECT(!scene_env_acquire_from_objects(rt_va, 0ull, 0.0f, 0.0f, kEnvSourceHalfHdrB, &sim_readable, &bad),
               "DCC-compressed HDR target rejected");
        EXPECT_EQ(bad.fail_reason, kDepthFailCompressed, "DCC fail_reason == Compressed");
        make_rdna2_card(card, vram_va, kW, kH, kDepthSw256BS, 9u, 0ull);

        g_regions[0].readable = false;
        EXPECT(!scene_env_acquire_from_objects(rt_va, 0ull, 0.0f, 0.0f, kEnvSourceHalfHdrB, &sim_readable, &bad),
               "Unreadable HDR VRAM safely rejected");
        EXPECT_EQ(bad.fail_reason, kDepthFailUnreadable, "Unreadable HDR fail_reason");
        g_regions[0].readable = true;

        const uint32_t c_off = scene_depth_swizzle_offset_32bpp(kW / 2u, kH / 2u, aw, kDepthSw256BS);
        const uint32_t nan_px = (31u << 6) | 1u;
        memcpy(vram + c_off, &nan_px, 4u);
        EXPECT(!scene_env_acquire_from_objects(rt_va, 0ull, 0.0f, 0.0f, kEnvSourceHalfHdrB, &sim_readable, &bad),
               "NaN in HDR center probe rejected");
        EXPECT_EQ(bad.fail_reason, kDepthFailBadValues, "NaN HDR fail_reason == BadValues");

        // Benchmark 32x18 HDR IBL grid sampling
        struct timespec t0{}, t1{};
        std::vector<float> grid32(32u * 18u * 3u, 0.0f);
        clock_gettime(CLOCK_MONOTONIC, &t0);
        constexpr int kEnvIters = 1000;
        for (int it = 0; it < kEnvIters; it++) {
            scene_env_sample_grid(env, 32u, 18u, grid32.data(), sky, hor, gnd, &luma);
        }
        clock_gettime(CLOCK_MONOTONIC, &t1);
        const double env_us =
            (((static_cast<double>(t1.tv_sec - t0.tv_sec) * 1000.0) +
              (static_cast<double>(t1.tv_nsec - t0.tv_nsec) * 1e-6)) * 1000.0) /
            static_cast<double>(kEnvIters);
        printf("  32x18 HDR IBL grid sample: %.2f us/frame\n", env_us);
        EXPECT(env_us < 500.0, "32x18 HDR IBL grid sample < 0.5 ms even under ASan");

        free(raw);
    }

    // 8E: Full-res RGBA16F (64bpp, SW_4KB_S) end-to-end acquisition + IBL sampling
    {
        constexpr uint32_t kW = 256u, kH = 144u;
        uint64_t off = 0u, sz = 0u;
        uint32_t aw = 0u, ah = 0u;
        scene_depth_mip0_layout_64bpp(kW, kH, 1u, kDepthSw4KBS, &off, &sz, &aw, &ah);

        void* raw = nullptr;
        EXPECT_EQ(posix_memalign(&raw, 256u, static_cast<size_t>(sz)), 0, "256B alloc RGBA16F");
        uint8_t* const vram = static_cast<uint8_t*>(raw);
        memset(vram, 0, static_cast<size_t>(sz));

        const uint64_t px_top = pack_rgba16f(0.5f, 1.0f, 3.0f);
        const uint64_t px_bot = pack_rgba16f(100.0f, 0.5f, 0.25f); // R=100 clamped to 64.0 in sample_grid!
        for (uint32_t y = 0u; y < kH; y++) {
            const uint64_t px = (y < kH / 2u) ? px_top : px_bot;
            for (uint32_t x = 0u; x < kW; x++) {
                const uint32_t o = scene_depth_swizzle_offset_64bpp(x, y, aw, kDepthSw4KBS);
                memcpy(vram + o, &px, 8u);
            }
        }

        alignas(16) uint32_t card[8]{};
        const uint64_t vram_va = reinterpret_cast<uint64_t>(vram);
        make_rdna2_card(card, vram_va, kW, kH, kDepthSw4KBS, 9u, 0ull);

        alignas(16) uint8_t tex_obj[0x100]{};
        const uint64_t card_va = reinterpret_cast<uint64_t>(card);
        const uint16_t w16 = kW, h16 = kH;
        const uint32_t tb32 = static_cast<uint32_t>(sz);
        memcpy(tex_obj + kTexPixels, &vram_va, 8u);
        memcpy(tex_obj + kTexWidth, &w16, 2u);
        memcpy(tex_obj + kTexHeight, &h16, 2u);
        tex_obj[0x3e] = 1u;
        tex_obj[kTexFormat] = 10u; // DXGI_FORMAT_R16G16B16A16_FLOAT
        tex_obj[0x42] = 1u;
        memcpy(tex_obj + kTexBytes, &tb32, 4u);
        memcpy(tex_obj + kTexCard, &card_va, 8u);

        alignas(16) uint8_t rt_wrap[0x20]{};
        const uint64_t tex_va = reinterpret_cast<uint64_t>(tex_obj);
        memcpy(rt_wrap + 0x08, &tex_va, 8u);

        g_regions.clear();
        add_region(vram, static_cast<size_t>(sz), true);
        add_region(card, sizeof card, true);
        add_region(tex_obj, sizeof tex_obj, true);
        add_region(rt_wrap, sizeof rt_wrap, true);

        SceneEnvDesc env{};
        EXPECT(scene_env_acquire_from_objects(reinterpret_cast<uint64_t>(rt_wrap), 0ull, 0.0f, 0.0f,
                                              kEnvSourceMainHdr, &sim_readable, &env),
               "RGBA16F SW_4KB_S acquisition succeeds");
        EXPECT_EQ(env.bpp, 8u, "RGBA16F bpp == 8");
        float sky[3] = {}, hor[3] = {}, gnd[3] = {}, luma = 0.0f;
        EXPECT(scene_env_sample_grid(env, 8u, 6u, nullptr, sky, hor, gnd, &luma), "RGBA16F grid sample succeeds");
        EXPECT_NEAR(sky[0], 0.5f,  1e-3f, "RGBA16F sky R");
        EXPECT_NEAR(sky[2], 3.0f,  1e-3f, "RGBA16F sky B");
        EXPECT_NEAR(gnd[0], 64.0f, 1e-3f, "RGBA16F sun spike (100.0) safely clamped to 64.0");
        EXPECT_NEAR(gnd[1], 0.5f,  1e-3f, "RGBA16F ground G");

        // Override test
        SceneEnvDesc ovr = env;
        ovr.source = kEnvSourceOverride;
        scene_env_set_override(&ovr);
        SceneEnvDesc got{};
        EXPECT(scene_env_acquire(&got, nullptr), "Env override succeeds without reader");
        EXPECT_EQ(got.source, kEnvSourceOverride, "Env override source preserved");
        scene_env_set_override(nullptr);

        free(raw);
    }
}

} // namespace

int main() {
    test_swizzle_equations();
    test_reverse_mip_layout();
    test_acquisition_and_safety();
    test_world_occlusion_and_cross_mode();
    test_metre_bias_and_hud_visibility();
    test_performance_budget();
    test_parallel_onion_snapshot();
    test_64bpp_swizzle_and_hdr_env_ibl();

    printf("\n================================================================\n");
    printf("test_scene_depth: %d passed, %d failed\n", g_pass, g_fail);
    printf("================================================================\n");
    return g_fail == 0 ? 0 : 1;
}
