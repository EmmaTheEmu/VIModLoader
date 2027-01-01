#include "d3d_overlay.h"

#include <string.h>

#include "bc7.h"
#include "texobj.h"
#include "ui.h"

namespace vp {
namespace ui {
namespace {

constexpr uint64_t kRestDraws = 2;
constexpr uint32_t kCellBytes = kD3dOverlayCellSide * kD3dOverlayCellSide;
constexpr uint32_t kPageAlign = 4096;
constexpr int kTilesPerCell = kD3dOverlayCellSide / kD3dOverlayTile; // 16

SpriteTex g_tex[kD3dOverlayTextures];
bool g_tex_installed;

void* (*g_mem_take)(size_t);
void (*g_mem_give)(void*);
void* g_mem_raw[kD3dOverlaySlots][kD3dOverlayMaxCells];

uint8_t* g_pixels[kD3dOverlaySlots][kD3dOverlayMaxCells];
uint8_t g_cell_cleared[kD3dOverlaySlots][kD3dOverlayMaxCells];

int g_width;
int g_height;
int g_tex_cols;
int g_tex_rows;
int g_tiles_x;
int g_tiles_y;

int g_bound;
uint32_t g_front_packed;
int g_painting_slot = -1;
int g_active_write_slot = -1;
int g_next_rr;
uint32_t g_frame_gen;
uint8_t g_pending_clear;

uint64_t g_draw_count;
uint64_t g_slot_last_draw[kD3dOverlaySlots];

uint32_t g_slot_tile_gen[kD3dOverlaySlots][kD3dOverlayMaxTiles];
uint8_t g_slot_tile_nonempty[kD3dOverlaySlots][kD3dOverlayMaxTiles];
uint32_t g_latest_tile_gen[kD3dOverlayMaxTiles];
uint8_t g_latest_tile_nonempty[kD3dOverlayMaxTiles];
uint32_t g_frame_written_gen[kD3dOverlayMaxTiles];
uint8_t g_slot_cell_nonempty[kD3dOverlaySlots][kD3dOverlayMaxCells];

D3dOverlayStats g_stats;

inline int slot_cell_tex_index(int slot, int cell) { return slot * kD3dOverlayMaxCells + cell; }

inline uint8_t* tile_ptr(int slot, int tx, int ty) {
    const int cx = tx / kTilesPerCell;
    const int cy = ty / kTilesPerCell;
    const int cell = cy * g_tex_cols + cx;
    uint8_t* const base = g_pixels[slot][cell];
    if (!base) return nullptr;
    const int lx = tx % kTilesPerCell;
    const int ly = ty % kTilesPerCell;
    return base + static_cast<size_t>(ly * kTilesPerCell + lx) * 4096u;
}

void clear_cell_pixels(uint8_t* base) {
    for (uint32_t off = 0; off < kCellBytes; off += 4096u) bc7_fill_transparent_tile_4kb(base + off);
    tex_publish(base, kCellBytes);
}

void free_mem_buffers() {
    for (int s = 0; s < kD3dOverlaySlots; s++) {
        for (int c = 0; c < kD3dOverlayMaxCells; c++) {
            if (g_mem_raw[s][c] && g_mem_give) g_mem_give(g_mem_raw[s][c]);
            g_mem_raw[s][c] = nullptr;
            if (g_mem_take) g_pixels[s][c] = nullptr;
            g_cell_cleared[s][c] = 0;
        }
    }
}

bool bind_textures() {
    if (g_width <= 0 || g_height <= 0) return false;
    const int cells = g_tex_cols * g_tex_rows;
    if (g_mem_take) {
        for (int s = 0; s < kD3dOverlaySlots; s++) {
            for (int c = 0; c < cells; c++) {
                if (!g_pixels[s][c]) {
                    void* const raw = g_mem_take(kCellBytes + kPageAlign);
                    if (!raw) {
                        free_mem_buffers();
                        return false;
                    }
                    g_mem_raw[s][c] = raw;
                    const uintptr_t aligned = (reinterpret_cast<uintptr_t>(raw) + kPageAlign - 1) & ~static_cast<uintptr_t>(kPageAlign - 1);
                    g_pixels[s][c] = reinterpret_cast<uint8_t*>(aligned);
                    clear_cell_pixels(g_pixels[s][c]);
                    g_cell_cleared[s][c] = 1;
                } else if (!g_cell_cleared[s][c]) {
                    clear_cell_pixels(g_pixels[s][c]);
                    g_cell_cleared[s][c] = 1;
                }
            }
        }
        __atomic_store_n(&g_bound, 1, __ATOMIC_RELEASE);
        return true;
    }

    if (!g_tex_installed) return false;
    const TexLookup lookup = ui_texture_lookup();
    if (!lookup) return false;
    for (int s = 0; s < kD3dOverlaySlots; s++) {
        for (int c = 0; c < cells; c++) {
            const SpriteTex t = g_tex[slot_cell_tex_index(s, c)];
            const uint64_t obj = sprite_tex_set(t) ? lookup(t.dict, t.tex) : 0;
            uint8_t* const px = obj ? reinterpret_cast<uint8_t*>(bc7_pixels(obj, kD3dOverlayCellSide)) : nullptr;
            if (!px) return false;
            if (g_pixels[s][c] != px || !g_cell_cleared[s][c]) {
                g_pixels[s][c] = px;
                clear_cell_pixels(px);
                g_cell_cleared[s][c] = 1;
            }
        }
    }
    __atomic_store_n(&g_bound, 1, __ATOMIC_RELEASE);
    return true;
}

void reset_tile_tracking() {
    memset(g_slot_tile_gen, 0, sizeof g_slot_tile_gen);
    memset(g_slot_tile_nonempty, 0, sizeof g_slot_tile_nonempty);
    memset(g_latest_tile_gen, 0, sizeof g_latest_tile_gen);
    memset(g_latest_tile_nonempty, 0, sizeof g_latest_tile_nonempty);
    memset(g_frame_written_gen, 0, sizeof g_frame_written_gen);
    memset(g_slot_cell_nonempty, 0, sizeof g_slot_cell_nonempty);
    for (int s = 0; s < kD3dOverlaySlots; s++) __atomic_store_n(&g_slot_last_draw[s], 0ull, __ATOMIC_RELAXED);
    g_frame_gen = 0;
    g_next_rr = 0;
    __atomic_store_n(&g_pending_clear, 0, __ATOMIC_RELAXED);
}

}

void d3d_overlay_install(const SpriteTex tex[kD3dOverlayTextures]) {
    if (!tex) return;
    memcpy(g_tex, tex, sizeof g_tex);
    g_tex_installed = true;
    if (g_width > 0 && g_height > 0 && !__atomic_load_n(&g_bound, __ATOMIC_ACQUIRE)) bind_textures();
}

void d3d_overlay_use_memory(void* (*take)(size_t), void (*give)(void*)) {
    free_mem_buffers();
    g_mem_take = take;
    g_mem_give = give;
    __atomic_store_n(&g_bound, 0, __ATOMIC_RELEASE);
    if (g_width > 0 && g_height > 0 && g_mem_take) bind_textures();
}

bool d3d_overlay_configure(int width, int height) {
    if (width <= 0 || height <= 0 || width > kD3dOverlayMaxW || height > kD3dOverlayMaxH) return false;
    if (width == g_width && height == g_height) {
        if (__atomic_load_n(&g_bound, __ATOMIC_ACQUIRE)) return true;
        return bind_textures();
    }
    __atomic_store_n(&g_front_packed, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&g_bound, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_active_write_slot, -1, __ATOMIC_RELEASE);
    g_width = width;
    g_height = height;
    g_tex_cols = (width + kD3dOverlayCellSide - 1) / kD3dOverlayCellSide;
    g_tex_rows = (height + kD3dOverlayCellSide - 1) / kD3dOverlayCellSide;
    g_tiles_x = (width + kD3dOverlayTile - 1) / kD3dOverlayTile;
    g_tiles_y = (height + kD3dOverlayTile - 1) / kD3dOverlayTile;
    memset(g_cell_cleared, 0, sizeof g_cell_cleared);
    reset_tile_tracking();
    if (bind_textures()) return true;
    // If texture backing was available (own_tex installed or memory allocator registered) and bind failed (OOM),
    // clear configured dims so callers can immediately fall back to a smaller resolution (e.g. 720p / 540p).
    if (g_mem_take || (g_tex_installed && ui_texture_lookup())) {
        g_width = g_height = g_tex_cols = g_tex_rows = g_tiles_x = g_tiles_y = 0;
    }
    return false;
}

D3dOverlayInfo d3d_overlay_info() {
    D3dOverlayInfo info{};
    info.ready = __atomic_load_n(&g_bound, __ATOMIC_ACQUIRE);
    info.width = g_width;
    info.height = g_height;
    info.tiles_x = g_tiles_x;
    info.tiles_y = g_tiles_y;
    return info;
}

int d3d_overlay_acquire() {
    if (!__atomic_load_n(&g_bound, __ATOMIC_ACQUIRE)) return -1;
    if (__atomic_load_n(&g_active_write_slot, __ATOMIC_ACQUIRE) >= 0) return -1;
    const uint32_t packed = __atomic_load_n(&g_front_packed, __ATOMIC_SEQ_CST);
    const int front = static_cast<int>(packed & 0xfu) - 1;
    const int painting = __atomic_load_n(&g_painting_slot, __ATOMIC_SEQ_CST);
    const uint64_t now_draw = __atomic_load_n(&g_draw_count, __ATOMIC_ACQUIRE);

    for (int attempt = 0; attempt < kD3dOverlaySlots; attempt++) {
        const int s = (g_next_rr + attempt) % kD3dOverlaySlots;
        if (s == front || s == painting) continue;
        const uint64_t last = __atomic_load_n(&g_slot_last_draw[s], __ATOMIC_ACQUIRE);
        if (last != 0 && now_draw - last < kRestDraws) continue;
        if (__atomic_exchange_n(&g_pending_clear, 0, __ATOMIC_ACQ_REL)) {
            if (++g_frame_gen == 0) {
                g_frame_gen = 1;
                memset(g_frame_written_gen, 0, sizeof g_frame_written_gen);
            }
            const int total_tiles = g_tiles_x * g_tiles_y;
            for (int t = 0; t < total_tiles; t++) {
                g_latest_tile_gen[t] = g_frame_gen;
                g_latest_tile_nonempty[t] = 0;
            }
        }
        g_next_rr = (s + 1) % kD3dOverlaySlots;
        if (++g_frame_gen == 0) {
            // Generation wrap-around safety (after ~2.2 years at 60 FPS).
            g_frame_gen = 1;
            memset(g_frame_written_gen, 0, sizeof g_frame_written_gen);
        }
        __atomic_store_n(&g_active_write_slot, s, __ATOMIC_RELEASE);
        __atomic_fetch_add(&g_stats.acquires, 1, __ATOMIC_RELAXED);
        return s;
    }
    return -1;
}

bool d3d_overlay_write_tile(int slot, int tx, int ty, const uint32_t* px, int stride_px, uint32_t flags) {
    if (slot < 0 || slot >= kD3dOverlaySlots || slot != __atomic_load_n(&g_active_write_slot, __ATOMIC_ACQUIRE)) return false;
    if (tx < 0 || tx >= g_tiles_x || ty < 0 || ty >= g_tiles_y) return false;
    uint8_t* const dst = tile_ptr(slot, tx, ty);
    if (!dst) return false;

    const int valid_w = (g_width - tx * kD3dOverlayTile < kD3dOverlayTile) ? (g_width - tx * kD3dOverlayTile) : kD3dOverlayTile;
    const int valid_h = (g_height - ty * kD3dOverlayTile < kD3dOverlayTile) ? (g_height - ty * kD3dOverlayTile) : kD3dOverlayTile;
    const int tile_idx = ty * g_tiles_x + tx;
    const uint32_t bc7_flags = (flags & kD3dOverlayStraight) ? kBc7Straight : kBc7Premul;

    const bool nonempty = px && stride_px >= valid_w &&
                          bc7_encode_tile_64x64_sw4kb(px, stride_px, valid_w, valid_h, dst, bc7_flags);
    if (nonempty) {
        tex_publish(dst, 4096u);
        g_slot_tile_nonempty[slot][tile_idx] = 1;
        __atomic_fetch_add(&g_stats.tiles_encoded, 1, __ATOMIC_RELAXED);
    } else if (g_slot_tile_nonempty[slot][tile_idx]) {
        bc7_fill_transparent_tile_4kb(dst);
        tex_publish(dst, 4096u);
        g_slot_tile_nonempty[slot][tile_idx] = 0;
        __atomic_fetch_add(&g_stats.tiles_cleared, 1, __ATOMIC_RELAXED);
    } else {
        __atomic_fetch_add(&g_stats.tiles_skipped_empty, 1, __ATOMIC_RELAXED);
    }

    g_slot_tile_gen[slot][tile_idx] = g_frame_gen;
    g_frame_written_gen[tile_idx] = g_frame_gen;
    return nonempty;
}

void d3d_overlay_clear_tile(int slot, int tx, int ty) {
    if (slot < 0 || slot >= kD3dOverlaySlots || slot != __atomic_load_n(&g_active_write_slot, __ATOMIC_ACQUIRE)) return;
    if (tx < 0 || tx >= g_tiles_x || ty < 0 || ty >= g_tiles_y) return;
    const int tile_idx = ty * g_tiles_x + tx;
    if (g_slot_tile_nonempty[slot][tile_idx]) {
        uint8_t* const dst = tile_ptr(slot, tx, ty);
        if (dst) {
            bc7_fill_transparent_tile_4kb(dst);
            tex_publish(dst, 4096u);
        }
        g_slot_tile_nonempty[slot][tile_idx] = 0;
        __atomic_fetch_add(&g_stats.tiles_cleared, 1, __ATOMIC_RELAXED);
    } else {
        __atomic_fetch_add(&g_stats.tiles_skipped_empty, 1, __ATOMIC_RELAXED);
    }
    g_slot_tile_gen[slot][tile_idx] = g_frame_gen;
    g_frame_written_gen[tile_idx] = g_frame_gen;
}

void d3d_overlay_commit(int slot, bool visible, float opacity) {
    if (slot < 0 || slot >= kD3dOverlaySlots || slot != __atomic_load_n(&g_active_write_slot, __ATOMIC_ACQUIRE)) return;

    const uint32_t old_packed = __atomic_load_n(&g_front_packed, __ATOMIC_ACQUIRE);
    const int prev_front = static_cast<int>(old_packed & 0xfu) - 1;
    const int total_tiles = g_tiles_x * g_tiles_y;
    const int cells = g_tex_cols * g_tex_rows;
    uint8_t cell_nonempty[kD3dOverlayMaxCells] = {};
    bool flushed = false;

    for (int t = 0; t < total_tiles; t++) {
        const int tx = t % g_tiles_x;
        const int ty = t / g_tiles_x;
        if (g_frame_written_gen[t] == g_frame_gen) {
            g_latest_tile_gen[t] = g_frame_gen;
            g_latest_tile_nonempty[t] = g_slot_tile_nonempty[slot][t];
        } else if (g_slot_tile_gen[slot][t] != g_latest_tile_gen[t]) {
            uint8_t* const dst = tile_ptr(slot, tx, ty);
            if (dst) {
                if (!g_latest_tile_nonempty[t]) {
                    if (g_slot_tile_nonempty[slot][t]) {
                        bc7_fill_transparent_tile_4kb(dst);
                        for (uint32_t off = 0; off < 4096u; off += kTexLine) tex_line(dst + off);
                        flushed = true;
                        g_slot_tile_nonempty[slot][t] = 0;
                        __atomic_fetch_add(&g_stats.tiles_cleared, 1, __ATOMIC_RELAXED);
                    }
                } else if (prev_front >= 0 && prev_front != slot) {
                    const uint8_t* const src = tile_ptr(prev_front, tx, ty);
                    if (src) {
                        memcpy(dst, src, 4096u);
                        for (uint32_t off = 0; off < 4096u; off += kTexLine) tex_line(dst + off);
                        flushed = true;
                        g_slot_tile_nonempty[slot][t] = 1;
                        __atomic_fetch_add(&g_stats.tiles_propagated, 1, __ATOMIC_RELAXED);
                    }
                }
            }
            g_slot_tile_gen[slot][t] = g_latest_tile_gen[t];
        }

        if (g_slot_tile_nonempty[slot][t]) {
            const int cell = (ty / kTilesPerCell) * g_tex_cols + (tx / kTilesPerCell);
            if (cell >= 0 && cell < cells) cell_nonempty[cell] = 1;
        }
    }
    if (flushed) tex_fence();

    memcpy(g_slot_cell_nonempty[slot], cell_nonempty, static_cast<size_t>(cells));

    const float clamped = opacity < 0.0f ? 0.0f : opacity > 1.0f ? 1.0f : opacity;
    const uint32_t alpha_u8 = static_cast<uint32_t>(clamped * 255.0f + 0.5f);
    const uint32_t new_packed = static_cast<uint32_t>(slot + 1) | (visible ? 0x10u : 0u) | (alpha_u8 << 8);
    __atomic_store_n(&g_front_packed, new_packed, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_active_write_slot, -1, __ATOMIC_RELEASE);
    __atomic_fetch_add(&g_stats.commits, 1, __ATOMIC_RELAXED);
}

void d3d_overlay_cancel(int slot) {
    if (slot < 0 || slot >= kD3dOverlaySlots || slot != __atomic_load_n(&g_active_write_slot, __ATOMIC_ACQUIRE)) return;
    __atomic_store_n(&g_active_write_slot, -1, __ATOMIC_RELEASE);
}

void d3d_overlay_hide() {
    __atomic_store_n(&g_front_packed, 0u, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_pending_clear, 1, __ATOMIC_RELEASE);
}

void d3d_overlay_paint(D3dOverlayDraw draw) {
    const uint64_t cur_draw = __atomic_add_fetch(&g_draw_count, 1, __ATOMIC_ACQ_REL);
    __atomic_fetch_add(&g_stats.draws, 1, __ATOMIC_RELAXED);
    if (g_width > 0 && g_height > 0 && !__atomic_load_n(&g_bound, __ATOMIC_ACQUIRE)) bind_textures();
    if (!draw || !__atomic_load_n(&g_bound, __ATOMIC_ACQUIRE) || g_width <= 0 || g_height <= 0) return;

    int front = -1;
    uint32_t packed = 0;
    for (;;) {
        packed = __atomic_load_n(&g_front_packed, __ATOMIC_SEQ_CST);
        front = static_cast<int>(packed & 0xfu) - 1;
        if (front < 0 || front >= kD3dOverlaySlots) {
            __atomic_store_n(&g_painting_slot, -1, __ATOMIC_RELEASE);
            return;
        }
        __atomic_store_n(&g_painting_slot, front, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&g_front_packed, __ATOMIC_SEQ_CST) == packed) break;
    }

    const bool visible = (packed & 0x10u) != 0;
    const uint8_t alpha = static_cast<uint8_t>((packed >> 8) & 0xffu);
    bool drew_any = false;

    if (visible && alpha > 0) {
        const float inv_w = 1.0f / static_cast<float>(g_width);
        const float inv_h = 1.0f / static_cast<float>(g_height);
        const float inv_cell = 1.0f / static_cast<float>(kD3dOverlayCellSide);
        const float half_texel = 0.5f * inv_cell;
        for (int cy = 0; cy < g_tex_rows; cy++) {
            const int py0 = cy * kD3dOverlayCellSide;
            const int qh = (g_height - py0 < kD3dOverlayCellSide) ? (g_height - py0) : kD3dOverlayCellSide;
            const float y0 = static_cast<float>(py0) * inv_h;
            const float y1 = static_cast<float>(py0 + qh) * inv_h;
            const float v0 = half_texel;
            const float v1 = (qh > 1) ? (static_cast<float>(qh) - 0.5f) * inv_cell : half_texel;
            for (int cx = 0; cx < g_tex_cols; cx++) {
                const int cell = cy * g_tex_cols + cx;
                if (!g_slot_cell_nonempty[front][cell]) continue;
                const int px0 = cx * kD3dOverlayCellSide;
                const int qw = (g_width - px0 < kD3dOverlayCellSide) ? (g_width - px0) : kD3dOverlayCellSide;
                const float x0 = static_cast<float>(px0) * inv_w;
                const float x1 = static_cast<float>(px0 + qw) * inv_w;
                const float u0 = half_texel;
                const float u1 = (qw > 1) ? (static_cast<float>(qw) - 0.5f) * inv_cell : half_texel;
                const SpriteTex tex = g_mem_take
                    ? SpriteTex{static_cast<uint64_t>(0xD3D0u + static_cast<uint32_t>(front)), static_cast<uint32_t>(cell + 1)}
                    : g_tex[slot_cell_tex_index(front, cell)];
                const UvRect uv = {u0, v0, u1, v1};
                if (draw(tex, x0, y0, x1 - x0, y1 - y0, uv, alpha)) {
                    drew_any = true;
                    __atomic_fetch_add(&g_stats.sprites_drawn, 1, __ATOMIC_RELAXED);
                }
            }
        }
    }

    if (drew_any) __atomic_store_n(&g_slot_last_draw[front], cur_draw, __ATOMIC_RELEASE);
    __atomic_store_n(&g_painting_slot, -1, __ATOMIC_RELEASE);
}

bool d3d_overlay_decode_front(uint32_t* dst_argb, int stride_px) {
    if (!dst_argb || g_width <= 0 || g_height <= 0 || stride_px < g_width) return false;
    const uint32_t packed = __atomic_load_n(&g_front_packed, __ATOMIC_ACQUIRE);
    const int front = static_cast<int>(packed & 0xfu) - 1;
    if (front < 0 || front >= kD3dOverlaySlots || !__atomic_load_n(&g_bound, __ATOMIC_ACQUIRE)) return false;

    const size_t stride = static_cast<size_t>(stride_px);
    for (int ty = 0; ty < g_tiles_y; ty++) {
        const int y0 = ty * kD3dOverlayTile;
        const int valid_h = (g_height - y0 < kD3dOverlayTile) ? (g_height - y0) : kD3dOverlayTile;
        for (int tx = 0; tx < g_tiles_x; tx++) {
            const int x0 = tx * kD3dOverlayTile;
            const int valid_w = (g_width - x0 < kD3dOverlayTile) ? (g_width - x0) : kD3dOverlayTile;
            const uint8_t* const src = tile_ptr(front, tx, ty);
            if (!src) return false;
            bc7_decode_tile_64x64_sw4kb(src, dst_argb + static_cast<size_t>(y0) * stride + x0, stride_px, valid_w, valid_h);
        }
    }
    return true;
}

const uint8_t* d3d_overlay_slot_cell_bc7(int slot, int cx, int cy) {
    if (slot < 0 || slot >= kD3dOverlaySlots || cx < 0 || cx >= g_tex_cols || cy < 0 || cy >= g_tex_rows) return nullptr;
    return g_pixels[slot][cy * g_tex_cols + cx];
}

int d3d_overlay_front_slot() { return static_cast<int>(__atomic_load_n(&g_front_packed, __ATOMIC_ACQUIRE) & 0xfu) - 1; }

D3dOverlayStats d3d_overlay_stats() { return g_stats; }

void d3d_overlay_reset() {
    __atomic_store_n(&g_front_packed, 0u, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_painting_slot, -1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_active_write_slot, -1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&g_bound, 0, __ATOMIC_RELEASE);
    free_mem_buffers();
    memset(g_pixels, 0, sizeof g_pixels);
    memset(g_tex, 0, sizeof g_tex);
    memset(g_cell_cleared, 0, sizeof g_cell_cleared);
    g_tex_installed = false;
    g_mem_take = nullptr;
    g_mem_give = nullptr;
    g_width = g_height = g_tex_cols = g_tex_rows = g_tiles_x = g_tiles_y = 0;
    __atomic_store_n(&g_draw_count, 0ull, __ATOMIC_RELAXED);
    reset_tile_tracking();
    g_stats = D3dOverlayStats{};
}

}
}
