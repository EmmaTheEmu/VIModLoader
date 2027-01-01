#pragma once
#include <stddef.h>
#include <stdint.h>

#include "ui_natives.h"

namespace vp {
namespace ui {

constexpr int kD3dOverlayTile = 64;
constexpr int kD3dOverlaySlots = 3;
constexpr int kD3dOverlayCellSide = 1024;
constexpr int kD3dOverlayMaxCols = 4;
constexpr int kD3dOverlayMaxRows = 3;
constexpr int kD3dOverlayMaxCells = kD3dOverlayMaxCols * kD3dOverlayMaxRows;
constexpr int kD3dOverlayTextures = kD3dOverlaySlots * kD3dOverlayMaxCells;
constexpr int kD3dOverlayMaxW = kD3dOverlayMaxCols * kD3dOverlayCellSide;
constexpr int kD3dOverlayMaxH = kD3dOverlayMaxRows * kD3dOverlayCellSide;
constexpr int kD3dOverlayMaxTilesX = kD3dOverlayMaxW / kD3dOverlayTile;
constexpr int kD3dOverlayMaxTilesY = kD3dOverlayMaxH / kD3dOverlayTile;
constexpr int kD3dOverlayMaxTiles = kD3dOverlayMaxTilesX * kD3dOverlayMaxTilesY;

constexpr uint32_t kD3dOverlayPremul = 0u;
constexpr uint32_t kD3dOverlayStraight = 1u;

using D3dOverlayDraw = bool (*)(SpriteTex tex, float x, float y, float w, float h, UvRect uv, uint8_t alpha);

struct D3dOverlayInfo {
    int width, height;
    int tiles_x, tiles_y;
    int ready;
};

struct D3dOverlayStats {
    uint64_t acquires;
    uint64_t commits;
    uint64_t tiles_encoded;
    uint64_t tiles_cleared;
    uint64_t tiles_skipped_empty;
    uint64_t tiles_propagated;
    uint64_t draws;
    uint64_t sprites_drawn;
};

// PS5 hardware path: register the 36 dedicated 1024x1024 BC7_UNORM own_tex handles.
void d3d_overlay_install(const SpriteTex tex[kD3dOverlayTextures]);

// Host-test / external-memory path: allocate 1024x1024 SW_4KB_S BC7 buffers via take/give.
void d3d_overlay_use_memory(void* (*take)(size_t), void (*give)(void*));

// Game-thread lifecycle & configuration.
bool d3d_overlay_configure(int width, int height);
D3dOverlayInfo d3d_overlay_info();
void d3d_overlay_hide();
void d3d_overlay_paint(D3dOverlayDraw draw);
void d3d_overlay_reset();

// Producer / worker-thread ring-buffer tile presentation API.
int d3d_overlay_acquire();
bool d3d_overlay_write_tile(int slot, int tx, int ty, const uint32_t* px, int stride_px,
                            uint32_t flags = kD3dOverlayPremul);
void d3d_overlay_clear_tile(int slot, int tx, int ty);
void d3d_overlay_commit(int slot, bool visible, float opacity = 1.0f);
void d3d_overlay_cancel(int slot);

// Inspection & host-test BC7 round-trip decode helpers.
bool d3d_overlay_decode_front(uint32_t* dst_argb, int stride_px);
const uint8_t* d3d_overlay_slot_cell_bc7(int slot, int cx, int cy);
int d3d_overlay_front_slot();
D3dOverlayStats d3d_overlay_stats();

}
}
