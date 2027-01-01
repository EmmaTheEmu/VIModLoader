#pragma once

#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <sys/stat.h>
#include <zlib.h>

namespace vtest {

// ---------------------------------------------------------------------------
// Test runner & assertions
// ---------------------------------------------------------------------------

struct Stats {
    int passed = 0;
    int failed = 0;
    int checks = 0;
    int cur_failed = 0;
};

inline Stats& stats() {
    static Stats s;
    return s;
}

inline void fail_msg(const char* file, int line, const char* fmt, ...) {
    stats().cur_failed++;
    std::fprintf(stderr, "  [FAIL] %s:%d: ", file, line);
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(stderr, fmt, ap);
    va_end(ap);
    std::fprintf(stderr, "\n");
}

#define T_CHECK(cond)                                                               \
    do {                                                                            \
        ::vtest::stats().checks++;                                                  \
        if (!(cond)) ::vtest::fail_msg(__FILE__, __LINE__, "check failed: %s", #cond); \
    } while (0)

#define T_CHECK_MSG(cond, fmt, ...)                                                 \
    do {                                                                            \
        ::vtest::stats().checks++;                                                  \
        if (!(cond)) ::vtest::fail_msg(__FILE__, __LINE__, "%s (" fmt ")", #cond, ##__VA_ARGS__); \
    } while (0)

#define T_EQ(a, b)                                                                  \
    do {                                                                            \
        ::vtest::stats().checks++;                                                  \
        const auto _va = (a);                                                       \
        const auto _vb = (b);                                                       \
        if (!(_va == _vb)) {                                                        \
            ::vtest::fail_msg(__FILE__, __LINE__, "%s == %s (actual=%lld expected=%lld)", \
                              #a, #b, static_cast<long long>(_va), static_cast<long long>(_vb)); \
        }                                                                           \
    } while (0)

#define T_NE(a, b)                                                                  \
    do {                                                                            \
        ::vtest::stats().checks++;                                                  \
        const auto _va = (a);                                                       \
        const auto _vb = (b);                                                       \
        if (_va == _vb) {                                                           \
            ::vtest::fail_msg(__FILE__, __LINE__, "%s != %s (both=%lld)",           \
                              #a, #b, static_cast<long long>(_va));                 \
        }                                                                           \
    } while (0)

#define T_NEAR(a, b, eps)                                                           \
    do {                                                                            \
        ::vtest::stats().checks++;                                                  \
        const double _va = static_cast<double>(a);                                  \
        const double _vb = static_cast<double>(b);                                  \
        const double _ve = static_cast<double>(eps);                                \
        if (!std::isfinite(_va) || !std::isfinite(_vb) || std::fabs(_va - _vb) > _ve) { \
            ::vtest::fail_msg(__FILE__, __LINE__, "|%s - %s| <= %g (actual=%.6f expected=%.6f diff=%.6f)", \
                              #a, #b, _ve, _va, _vb, std::fabs(_va - _vb));         \
        }                                                                           \
    } while (0)

#define T_GE(a, b)                                                                  \
    do {                                                                            \
        ::vtest::stats().checks++;                                                  \
        const double _va = static_cast<double>(a);                                  \
        const double _vb = static_cast<double>(b);                                  \
        if (!(_va >= _vb)) {                                                        \
            ::vtest::fail_msg(__FILE__, __LINE__, "%s >= %s (actual=%.6f limit=%.6f)", #a, #b, _va, _vb); \
        }                                                                           \
    } while (0)

#define T_LE(a, b)                                                                  \
    do {                                                                            \
        ::vtest::stats().checks++;                                                  \
        const double _va = static_cast<double>(a);                                  \
        const double _vb = static_cast<double>(b);                                  \
        if (!(_va <= _vb)) {                                                        \
            ::vtest::fail_msg(__FILE__, __LINE__, "%s <= %s (actual=%.6f limit=%.6f)", #a, #b, _va, _vb); \
        }                                                                           \
    } while (0)

#define T_GT(a, b)                                                                  \
    do {                                                                            \
        ::vtest::stats().checks++;                                                  \
        const double _va = static_cast<double>(a);                                  \
        const double _vb = static_cast<double>(b);                                  \
        if (!(_va > _vb)) {                                                         \
            ::vtest::fail_msg(__FILE__, __LINE__, "%s > %s (actual=%.6f limit=%.6f)", #a, #b, _va, _vb); \
        }                                                                           \
    } while (0)

#define T_LT(a, b)                                                                  \
    do {                                                                            \
        ::vtest::stats().checks++;                                                  \
        const double _va = static_cast<double>(a);                                  \
        const double _vb = static_cast<double>(b);                                  \
        if (!(_va < _vb)) {                                                         \
            ::vtest::fail_msg(__FILE__, __LINE__, "%s < %s (actual=%.6f limit=%.6f)", #a, #b, _va, _vb); \
        }                                                                           \
    } while (0)

inline void run_test(const char* name, void (*fn)()) {
    stats().cur_failed = 0;
    const auto t0 = std::chrono::steady_clock::now();
    fn();
    const auto t1 = std::chrono::steady_clock::now();
    const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    if (stats().cur_failed == 0) {
        stats().passed++;
        std::printf("[PASS] %-44s (%.2f ms)\n", name, ms);
    } else {
        stats().failed++;
        std::printf("[FAIL] %-44s (%d failure(s), %.2f ms)\n", name, stats().cur_failed, ms);
    }
    std::fflush(stdout);
}

#define T_RUN(fn) ::vtest::run_test(#fn, &(fn))

inline int summary(const char* suite_name) {
    const auto& s = stats();
    std::printf("\n=== %s: %d passed, %d failed (%d checks) ===\n",
                suite_name, s.passed, s.failed, s.checks);
    return s.failed == 0 ? 0 : 1;
}

// ---------------------------------------------------------------------------
// Path & File I/O helpers
// ---------------------------------------------------------------------------

inline std::string env_or(const char* key, const char* fallback) {
    const char* v = std::getenv(key);
    return (v && *v) ? std::string(v) : std::string(fallback);
}

inline std::string repo_dir() {
    return env_or("VI_REPO_DIR", "/home/emma/ps5dev/VIModLoader");
}

inline std::string analysis_dir() {
    return env_or("VIRONMAN_ANALYSIS_DIR", "/home/emma/ps5dev/tmp/VIronMan-analysis");
}

inline std::string render_out_dir() {
    return env_or("TEST_OUT_DIR", "/home/emma/ps5dev/tmp/vironman_renders");
}

inline bool ensure_dir(const std::string& path) {
    if (path.empty()) return false;
    std::string cur;
    for (size_t i = 0; i < path.size(); i++) {
        cur.push_back(path[i]);
        if (path[i] == '/' && cur.size() > 1) {
            mkdir(cur.c_str(), 0755);
        }
    }
    struct stat st{};
    if (stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) return true;
    return mkdir(path.c_str(), 0755) == 0;
}

inline bool read_file_bytes(const std::string& path, std::vector<uint8_t>* out) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    if (std::fseek(f, 0, SEEK_END) != 0) { std::fclose(f); return false; }
    const long sz = std::ftell(f);
    if (sz < 0) { std::fclose(f); return false; }
    std::fseek(f, 0, SEEK_SET);
    out->resize(static_cast<size_t>(sz));
    const size_t got = sz > 0 ? std::fread(out->data(), 1, static_cast<size_t>(sz), f) : 0;
    std::fclose(f);
    return got == static_cast<size_t>(sz);
}

// ---------------------------------------------------------------------------
// PNG Writer (zlib compressed RGB / RGBA)
// ---------------------------------------------------------------------------

inline bool write_png_raw(const std::string& path, const uint8_t* raw_scanlines, size_t raw_len,
                          int w, int h, uint8_t color_type) {
    uLongf zlen = compressBound(static_cast<uLong>(raw_len));
    std::vector<uint8_t> zbuf(zlen);
    if (compress2(zbuf.data(), &zlen, raw_scanlines, static_cast<uLong>(raw_len), 6) != Z_OK)
        return false;

    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    static const uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    std::fwrite(sig, 1, 8, f);

    auto write_chunk = [&](const char type[4], const uint8_t* data, uint32_t len) {
        uint8_t hdr[8] = {
            static_cast<uint8_t>((len >> 24) & 255), static_cast<uint8_t>((len >> 16) & 255),
            static_cast<uint8_t>((len >> 8) & 255), static_cast<uint8_t>(len & 255),
            static_cast<uint8_t>(type[0]), static_cast<uint8_t>(type[1]),
            static_cast<uint8_t>(type[2]), static_cast<uint8_t>(type[3])
        };
        std::fwrite(hdr, 1, 8, f);
        if (len) std::fwrite(data, 1, len, f);
        uLong c = crc32(0L, hdr + 4, 4);
        if (len) c = crc32(c, data, len);
        uint8_t crc_b[4] = {
            static_cast<uint8_t>((c >> 24) & 255), static_cast<uint8_t>((c >> 16) & 255),
            static_cast<uint8_t>((c >> 8) & 255), static_cast<uint8_t>(c & 255)
        };
        std::fwrite(crc_b, 1, 4, f);
    };

    uint8_t ihdr[13] = {
        static_cast<uint8_t>((w >> 24) & 255), static_cast<uint8_t>((w >> 16) & 255),
        static_cast<uint8_t>((w >> 8) & 255), static_cast<uint8_t>(w & 255),
        static_cast<uint8_t>((h >> 24) & 255), static_cast<uint8_t>((h >> 16) & 255),
        static_cast<uint8_t>((h >> 8) & 255), static_cast<uint8_t>(h & 255),
        8, color_type, 0, 0, 0
    };
    write_chunk("IHDR", ihdr, 13);
    write_chunk("IDAT", zbuf.data(), static_cast<uint32_t>(zlen));
    write_chunk("IEND", nullptr, 0);
    std::fclose(f);
    return true;
}

// Writes premultiplied ARGB (0xAARRGGBB) composited over an RGB background.
inline bool write_png_pargb_over_bg(const std::string& path, const uint32_t* pargb, int w, int h,
                                    uint8_t bg_r, uint8_t bg_g, uint8_t bg_b, int stride = 0) {
    if (stride <= 0) stride = w;
    const size_t row_bytes = 1 + static_cast<size_t>(w) * 3;
    std::vector<uint8_t> raw(row_bytes * static_cast<size_t>(h));
    for (int y = 0; y < h; y++) {
        uint8_t* dst = raw.data() + static_cast<size_t>(y) * row_bytes;
        *dst++ = 0;
        const uint32_t* src = pargb + static_cast<size_t>(y) * stride;
        for (int x = 0; x < w; x++) {
            const uint32_t px = src[x];
            const uint32_t a = px >> 24;
            const uint32_t r = (px >> 16) & 255u;
            const uint32_t g = (px >> 8) & 255u;
            const uint32_t b = px & 255u;
            const uint32_t inv = 255u - a;
            const uint32_t cr = r + (bg_r * inv + 127u) / 255u;
            const uint32_t cg = g + (bg_g * inv + 127u) / 255u;
            const uint32_t cb = b + (bg_b * inv + 127u) / 255u;
            dst[x * 3 + 0] = static_cast<uint8_t>(cr > 255u ? 255u : cr);
            dst[x * 3 + 1] = static_cast<uint8_t>(cg > 255u ? 255u : cg);
            dst[x * 3 + 2] = static_cast<uint8_t>(cb > 255u ? 255u : cb);
        }
    }
    return write_png_raw(path, raw.data(), raw.size(), w, h, 2);
}

// Writes straight ARGB (0xAARRGGBB) composited over an RGB background (for BC7 decoded buffers).
inline bool write_png_straight_argb_over_bg(const std::string& path, const uint32_t* argb, int w, int h,
                                            uint8_t bg_r, uint8_t bg_g, uint8_t bg_b, int stride = 0) {
    if (stride <= 0) stride = w;
    const size_t row_bytes = 1 + static_cast<size_t>(w) * 3;
    std::vector<uint8_t> raw(row_bytes * static_cast<size_t>(h));
    for (int y = 0; y < h; y++) {
        uint8_t* dst = raw.data() + static_cast<size_t>(y) * row_bytes;
        *dst++ = 0;
        const uint32_t* src = argb + static_cast<size_t>(y) * stride;
        for (int x = 0; x < w; x++) {
            const uint32_t px = src[x];
            const uint32_t a = px >> 24;
            const uint32_t r = (px >> 16) & 255u;
            const uint32_t g = (px >> 8) & 255u;
            const uint32_t b = px & 255u;
            const uint32_t inv = 255u - a;
            const uint32_t cr = (r * a + bg_r * inv + 127u) / 255u;
            const uint32_t cg = (g * a + bg_g * inv + 127u) / 255u;
            const uint32_t cb = (b * a + bg_b * inv + 127u) / 255u;
            dst[x * 3 + 0] = static_cast<uint8_t>(cr > 255u ? 255u : cr);
            dst[x * 3 + 1] = static_cast<uint8_t>(cg > 255u ? 255u : cg);
            dst[x * 3 + 2] = static_cast<uint8_t>(cb > 255u ? 255u : cb);
        }
    }
    return write_png_raw(path, raw.data(), raw.size(), w, h, 2);
}

// ---------------------------------------------------------------------------
// Independent Khronos-Spec BC7 Mode-6 Software Decoder & PSNR Evaluation
// ---------------------------------------------------------------------------

struct BitReader128 {
    uint64_t lo = 0, hi = 0;
    int pos = 0;
    explicit BitReader128(const uint8_t blk[16]) {
        std::memcpy(&lo, blk, 8);
        std::memcpy(&hi, blk + 8, 8);
    }
    uint32_t read(int nbits) {
        uint32_t out = 0;
        for (int i = 0; i < nbits; i++, pos++) {
            const uint64_t w = (pos < 64) ? lo : hi;
            out |= static_cast<uint32_t>((w >> (pos & 63)) & 1ull) << i;
        }
        return out;
    }
};

// Decodes a 16-byte BC7 Mode-6 block into 16 straight-alpha ARGB8888 pixels (0xAARRGGBB).
// Returns false if the block is not Mode 6 (mode bits != 0x40).
inline bool decode_bc7_mode6_independent(const uint8_t blk[16], uint32_t out_argb[16]) {
    // All-zero block is sometimes used for transparent clear? Wait: in BC7 spec, mode byte 0x00 is reserved (outputs 0,0,0,0).
    bool all_zero = true;
    for (int i = 0; i < 16; i++) if (blk[i] != 0) { all_zero = false; break; }
    if (all_zero) {
        std::memset(out_argb, 0, 16 * sizeof(uint32_t));
        return true;
    }
    BitReader128 br(blk);
    const uint32_t mode = br.read(7);
    if (mode != 0x40u) return false; // Mode 6 = 0b1000000

    static constexpr int kW4[16] = {0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64};
    uint32_t ep[2][4]; // [endpoint 0/1][R,G,B,A]
    for (int c = 0; c < 4; c++) {
        ep[0][c] = br.read(7);
        ep[1][c] = br.read(7);
    }
    const uint32_t p0 = br.read(1);
    const uint32_t p1 = br.read(1);
    for (int c = 0; c < 4; c++) {
        ep[0][c] = (ep[0][c] << 1) | p0;
        ep[1][c] = (ep[1][c] << 1) | p1;
    }
    for (int i = 0; i < 16; i++) {
        const uint32_t idx = br.read(i == 0 ? 3 : 4);
        const uint32_t w = static_cast<uint32_t>(kW4[idx]);
        const uint32_t r = ((64u - w) * ep[0][0] + w * ep[1][0] + 32u) >> 6;
        const uint32_t g = ((64u - w) * ep[0][1] + w * ep[1][1] + 32u) >> 6;
        const uint32_t b = ((64u - w) * ep[0][2] + w * ep[1][2] + 32u) >> 6;
        const uint32_t a = ((64u - w) * ep[0][3] + w * ep[1][3] + 32u) >> 6;
        out_argb[i] = (a << 24) | (r << 16) | (g << 8) | b;
    }
    return true;
}

// Converts premultiplied ARGB8888 to straight ARGB8888 for reference comparison against BC7 output.
inline uint32_t pargb_to_straight_argb(uint32_t p) {
    const uint32_t a = p >> 24;
    if (a == 0) return 0;
    if (a == 255) return p;
    auto unp = [a](uint32_t c) -> uint32_t {
        uint32_t v = (c * 255u + a / 2u) / a;
        return v > 255u ? 255u : v;
    };
    const uint32_t r = unp((p >> 16) & 255u);
    const uint32_t g = unp((p >> 8) & 255u);
    const uint32_t b = unp(p & 255u);
    return (a << 24) | (r << 16) | (g << 8) | b;
}

// Computes PSNR (dB) between premultiplied reference ARGB and straight decoded ARGB
// by comparing their premultiplied-over-black RGBA representation (what the GPU blends).
inline double compute_psnr_pargb_vs_straight(const uint32_t* ref_pargb, const uint32_t* dec_straight,
                                             int w, int h, int ref_stride = 0, int dec_stride = 0,
                                             int* out_nonempty_pixels = nullptr) {
    if (ref_stride <= 0) ref_stride = w;
    if (dec_stride <= 0) dec_stride = w;
    double sse = 0.0;
    int64_t count = 0;
    for (int y = 0; y < h; y++) {
        const uint32_t* rp = ref_pargb + static_cast<size_t>(y) * ref_stride;
        const uint32_t* dp = dec_straight + static_cast<size_t>(y) * dec_stride;
        for (int x = 0; x < w; x++) {
            const uint32_t rpx = rp[x];
            const uint32_t dpx = dp[x];
            const uint32_t ra = rpx >> 24;
            const uint32_t da = dpx >> 24;
            if (ra == 0 && da == 0) continue;
            count++;
            const double rr = static_cast<double>((rpx >> 16) & 255u);
            const double rg = static_cast<double>((rpx >> 8) & 255u);
            const double rb = static_cast<double>(rpx & 255u);
            // GPU SRC_ALPHA blend of straight decoded pixel over black:
            const double dr = static_cast<double>((dpx >> 16) & 255u) * (static_cast<double>(da) / 255.0);
            const double dg = static_cast<double>((dpx >> 8) & 255u) * (static_cast<double>(da) / 255.0);
            const double db = static_cast<double>(dpx & 255u) * (static_cast<double>(da) / 255.0);
            const double e_r = rr - dr, e_g = rg - dg, e_b = rb - db;
            const double e_a = static_cast<double>(ra) - static_cast<double>(da);
            sse += e_r * e_r + e_g * e_g + e_b * e_b + e_a * e_a;
        }
    }
    if (out_nonempty_pixels) *out_nonempty_pixels = static_cast<int>(count);
    if (count == 0) return 0.0;
    const double mse = sse / (static_cast<double>(count) * 4.0);
    if (mse <= 1e-12) return 99.0;
    return 10.0 * std::log10((255.0 * 255.0) / mse);
}

// ---------------------------------------------------------------------------
// Real VSU5 (SUIT_IT_1033.bin) & VSL1 (SUIT_HERS_1033.bin) Asset Loaders
// ---------------------------------------------------------------------------

struct SuitVertex {
    float pos[3];
    int16_t nor[4];
    uint8_t bone[4];
    uint8_t weight[4];
    uint8_t kind[4];
};
static_assert(sizeof(SuitVertex) == 32, "VSU5 vertex stride must be 32 bytes");

struct Vsu5Suit {
    uint32_t n_bones = 0;
    uint32_t n_verts = 0;
    uint32_t tri_groups[7] = {};
    uint32_t total_tris = 0;
    uint32_t n_moving = 0;
    uint32_t muzzle_groups[5] = {};
    uint32_t total_muzzles = 0;
    std::vector<SuitVertex> verts;
    std::vector<uint32_t> indices;
    uint32_t group_index_start[7] = {};
    uint32_t group_index_count[7] = {};
};

inline bool load_vsu5(const std::string& path, Vsu5Suit* out) {
    std::vector<uint8_t> raw;
    if (!read_file_bytes(path, &raw) || raw.size() < 64) return false;
    uint32_t hdr[16];
    std::memcpy(hdr, raw.data(), 64);
    if (hdr[0] != 0x35555356u) return false; // "VSU5"
    out->n_bones = hdr[1];
    out->n_verts = hdr[2];
    out->total_tris = 0;
    for (int i = 0; i < 7; i++) {
        out->tri_groups[i] = hdr[3 + i];
        out->group_index_start[i] = out->total_tris * 3u;
        out->group_index_count[i] = out->tri_groups[i] * 3u;
        out->total_tris += out->tri_groups[i];
    }
    out->n_moving = hdr[10];
    out->total_muzzles = 0;
    for (int i = 0; i < 5; i++) {
        out->muzzle_groups[i] = hdr[11 + i];
        out->total_muzzles += out->muzzle_groups[i];
    }
    const size_t off_verts = 64ull + out->n_bones * 52ull + out->n_moving * 224ull + out->total_muzzles * 28ull;
    const size_t bytes_verts = static_cast<size_t>(out->n_verts) * sizeof(SuitVertex);
    const size_t off_idx = off_verts + bytes_verts;
    const size_t bytes_idx = static_cast<size_t>(out->total_tris) * 3ull * sizeof(uint32_t);
    if (off_idx + bytes_idx > raw.size()) return false;
    out->verts.resize(out->n_verts);
    std::memcpy(out->verts.data(), raw.data() + off_verts, bytes_verts);
    out->indices.resize(static_cast<size_t>(out->total_tris) * 3ull);
    std::memcpy(out->indices.data(), raw.data() + off_idx, bytes_idx);
    return true;
}

inline bool apply_vsl1_positions(const std::string& path, Vsu5Suit* suit) {
    std::vector<uint8_t> raw;
    if (!read_file_bytes(path, &raw) || raw.size() < 32) return false;
    uint32_t hdr[8];
    std::memcpy(hdr, raw.data(), 32);
    if (hdr[0] != 0x314C5356u) return false; // "VSL1"
    const uint32_t n_bones = hdr[1], n_moving = hdr[2], n_muzzles = hdr[3], n_verts = hdr[4];
    if (n_verts != suit->n_verts) return false;
    float delta_scale = 0.0f;
    std::memcpy(&delta_scale, &hdr[6], 4);
    if (!(delta_scale > 0.0f && delta_scale < 1.0f)) return false;
    const size_t off_v = 32ull + n_bones * 48ull + n_moving * 96ull + n_muzzles * 28ull;
    const size_t bytes_v = static_cast<size_t>(n_verts) * 12ull;
    if (off_v + bytes_v > raw.size()) return false;
    // Exact VSL1 record (VIronMan.asi 0x91cd0): 3x int16 pos delta (* delta_scale) + 3x int16 SNORM normal
    const int16_t* rec = reinterpret_cast<const int16_t*>(raw.data() + off_v);
    for (uint32_t i = 0; i < n_verts; i++) {
        suit->verts[i].pos[0] += static_cast<float>(rec[i * 6 + 0]) * delta_scale;
        suit->verts[i].pos[1] += static_cast<float>(rec[i * 6 + 1]) * delta_scale;
        suit->verts[i].pos[2] += static_cast<float>(rec[i * 6 + 2]) * delta_scale;
        suit->verts[i].nor[0] = rec[i * 6 + 3];
        suit->verts[i].nor[1] = rec[i * 6 + 4];
        suit->verts[i].nor[2] = rec[i * 6 + 5];
    }
    return true;
}

inline bool load_dxbc_blob(const std::string& filename, std::vector<uint8_t>* out) {
    return read_file_bytes(analysis_dir() + "/dxbc/" + filename, out) && out->size() >= 32;
}

// ---------------------------------------------------------------------------
// Minimal PE64 Image Builder (for .text/.rsrc section & Resource tests)
// ---------------------------------------------------------------------------

struct PeImageBuilder {
    static constexpr uint32_t kPeOff = 0x80;
    static constexpr uint32_t kTextRva = 0x1000;
    static constexpr uint32_t kRsrcRva = 0x20000;

    std::vector<uint8_t> buf;

    void init(size_t total_size = 0x40000, uint32_t text_size = 0x10000, uint32_t rsrc_size = 0x10000) {
        buf.assign(total_size, 0);
        // DOS header
        buf[0] = 'M'; buf[1] = 'Z';
        put<uint32_t>(0x3C, kPeOff);
        // PE signature
        buf[kPeOff + 0] = 'P'; buf[kPeOff + 1] = 'E';
        // COFF FileHeader (20 bytes at kPeOff + 4)
        put<uint16_t>(kPeOff + 4, 0x8664);       // Machine = AMD64
        put<uint16_t>(kPeOff + 6, 2);            // NumberOfSections = 2 (.text, .rsrc)
        put<uint16_t>(kPeOff + 20, 0xF0);        // SizeOfOptionalHeader = 240 (PE32+)
        // OptionalHeader PE32+ (at kPeOff + 24)
        const uint32_t opt = kPeOff + 24;
        put<uint16_t>(opt + 0, 0x20B);           // Magic = PE32+
        put<uint32_t>(opt + 56, static_cast<uint32_t>(total_size)); // SizeOfImage
        put<uint32_t>(opt + 108, 16);            // NumberOfRvaAndSizes
        // DataDirectory[2] = Resource table at opt + 112 + 8*2 = opt + 128
        put<uint32_t>(opt + 112 + 8 * 2, kRsrcRva);
        put<uint32_t>(opt + 112 + 8 * 2 + 4, rsrc_size);
        // Section headers at opt + 0xF0 (40 bytes each)
        const uint32_t sec = opt + 0xF0;
        write_section(sec + 0, ".text", text_size, kTextRva, text_size, kTextRva, 0x60000020u);
        write_section(sec + 40, ".rsrc", rsrc_size, kRsrcRva, rsrc_size, kRsrcRva, 0x40000040u);
    }

    template <class T> void put(size_t off, T v) {
        std::memcpy(buf.data() + off, &v, sizeof(T));
    }

    void write_section(size_t off, const char* name, uint32_t vsize, uint32_t vaddr,
                       uint32_t rsize, uint32_t rptr, uint32_t chars) {
        std::memset(buf.data() + off, 0, 40);
        std::memcpy(buf.data() + off, name, std::strlen(name));
        put<uint32_t>(off + 8, vsize);
        put<uint32_t>(off + 12, vaddr);
        put<uint32_t>(off + 16, rsize);
        put<uint32_t>(off + 20, rptr);
        put<uint32_t>(off + 36, chars);
    }

    // Builds a valid 3-level Windows .rsrc directory tree with named/ID items.
    struct ResSpec {
        std::string type_name; // empty => use type_id
        uint16_t type_id = 0;
        std::string item_name; // empty => use item_id
        uint16_t item_id = 0;
        std::vector<uint8_t> payload;
    };

    void build_rsrc(const std::vector<ResSpec>& specs) {
        // Group by type
        struct TypeGroup {
            std::string name;
            uint16_t id;
            std::vector<const ResSpec*> items;
        };
        std::vector<TypeGroup> groups;
        for (const auto& s : specs) {
            bool found = false;
            for (auto& g : groups) {
                if (g.name == s.type_name && g.id == s.type_id) {
                    g.items.push_back(&s);
                    found = true;
                    break;
                }
            }
            if (!found) groups.push_back({s.type_name, s.type_id, {&s}});
        }

        uint32_t cursor = 0; // relative to kRsrcRva
        auto alloc_rel = [&](uint32_t sz) -> uint32_t {
            cursor = (cursor + 3u) & ~3u;
            const uint32_t r = cursor;
            cursor += sz;
            return r;
        };
        auto put_rsrc = [&](uint32_t rel, const void* p, size_t n) {
            std::memcpy(buf.data() + kRsrcRva + rel, p, n);
        };
        auto put_u16 = [&](uint32_t rel, uint16_t v) { put_rsrc(rel, &v, 2); };
        auto put_u32 = [&](uint32_t rel, uint32_t v) { put_rsrc(rel, &v, 4); };

        auto add_str = [&](const std::string& s) -> uint32_t {
            const uint32_t rel = alloc_rel(2u + static_cast<uint32_t>(s.size()) * 2u);
            put_u16(rel, static_cast<uint16_t>(s.size()));
            for (size_t i = 0; i < s.size(); i++) {
                put_u16(rel + 2u + static_cast<uint32_t>(i) * 2u, static_cast<uint8_t>(s[i]));
            }
            return 0x80000000u | rel;
        };

        // Level 1: Root dir
        const uint32_t root_rel = alloc_rel(16u + static_cast<uint32_t>(groups.size()) * 8u);
        uint16_t n_named_types = 0, n_id_types = 0;
        for (const auto& g : groups) (g.name.empty() ? n_id_types : n_named_types)++;
        put_u16(root_rel + 12, n_named_types);
        put_u16(root_rel + 14, n_id_types);

        for (size_t gi = 0; gi < groups.size(); gi++) {
            const auto& g = groups[gi];
            const uint32_t t_name = g.name.empty() ? static_cast<uint32_t>(g.id) : add_str(g.name);
            const uint32_t l2_rel = alloc_rel(16u + static_cast<uint32_t>(g.items.size()) * 8u);
            put_u32(root_rel + 16u + static_cast<uint32_t>(gi) * 8u, t_name);
            put_u32(root_rel + 16u + static_cast<uint32_t>(gi) * 8u + 4u, 0x80000000u | l2_rel);

            uint16_t n_named = 0, n_id = 0;
            for (const auto* it : g.items) (it->item_name.empty() ? n_id : n_named)++;
            put_u16(l2_rel + 12, n_named);
            put_u16(l2_rel + 14, n_id);

            for (size_t ii = 0; ii < g.items.size(); ii++) {
                const auto* it = g.items[ii];
                const uint32_t i_name = it->item_name.empty() ? static_cast<uint32_t>(it->item_id) : add_str(it->item_name);
                const uint32_t l3_rel = alloc_rel(16u + 8u);
                put_u32(l2_rel + 16u + static_cast<uint32_t>(ii) * 8u, i_name);
                put_u32(l2_rel + 16u + static_cast<uint32_t>(ii) * 8u + 4u, 0x80000000u | l3_rel);

                // Level 3: Lang dir (1 entry: 1033)
                put_u16(l3_rel + 14, 1);
                const uint32_t data_entry_rel = alloc_rel(16u);
                put_u32(l3_rel + 16u, 1033u);
                put_u32(l3_rel + 20u, data_entry_rel);

                // Payload inside .rsrc
                const uint32_t payload_rel = alloc_rel(static_cast<uint32_t>(it->payload.size()));
                if (!it->payload.empty()) put_rsrc(payload_rel, it->payload.data(), it->payload.size());
                put_u32(data_entry_rel + 0, kRsrcRva + payload_rel); // Data RVA
                put_u32(data_entry_rel + 4, static_cast<uint32_t>(it->payload.size()));
            }
        }
    }
};

} // namespace vtest
