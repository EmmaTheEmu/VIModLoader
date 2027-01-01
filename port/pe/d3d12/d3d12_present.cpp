// VIModLoader. Copyright (C) 2026 flashierpeak. GPL-3.0: see LICENSE.
// https://github.com/flashierpeak/VIModLoader
#include "d3d12_internal.h"

#include "host_api.h"
#include "../win.h"

namespace vp {
namespace pe {
namespace d3d12 {

namespace {

// -----------------------------------------------------------------------------
// Lock-free persistent OS worker pool (ZERO std::mutex, ZERO malloc in workers)
// -----------------------------------------------------------------------------

constexpr uint32_t kWorkerPrio = 700;          // Match default GTA VI prio (700) to avoid 4x barrier convoy
constexpr uint32_t kActiveWorkers = 4;         // Use all 4 workers cleanly once HUD/VFX work is lean
constexpr uint32_t kEmptyFramesBeforeHide = 10; // Hysteresis: never flash-hide suit/HUD on transient empty Present!

FramePacket g_active_pkt{};
WorkerTileBuf g_tile_bufs[kMaxWorkers]{};

// Per-tile dirty tracking across frames for main PS5 overlay (skip unchanged BC7 encodes!)
// and per-backbuffer CPU tile tracking so alternating swapchain slots never skip clearing stale tiles.
uint64_t g_prev_tile_hash[kMaxTiles]{};
uint8_t g_prev_tile_nonempty[kMaxTiles]{};
uint8_t g_bb_tile_nonempty[kBackBuffers][kMaxTiles]{};
uint32_t g_prev_overlay_w = 0;
uint32_t g_prev_overlay_h = 0;

// Lock-free atomic job dispatch state (POD globals in BSS)
uint64_t g_job_gen = 0;
uint32_t g_stop_workers = 0;
uint32_t g_busy = 0;
uint32_t g_bar1 = 0;
uint32_t g_bar1_rel = 0;
uint32_t g_bar2 = 0;
uint32_t g_bar2_rel = 0;
uint32_t g_next_tile = 0;
uint32_t g_done_workers = 0;
uint32_t g_frame_has_pixels = 0;

uint32_t g_num_workers = 0;
bool g_workers_inited = false;
int g_active_overlay_slot = -1;
uint32_t g_active_tiles_x = 0;
uint32_t g_active_tiles_y = 0;
uint32_t g_active_total_tiles = 0;
bool g_active_is_async = false;
bool g_active_write_rt = true;

bool g_async_present = false;
bool g_d3d12_running = false;
bool g_had_overlay_pixels = false;
uint32_t g_empty_presents = 0;

// Per-frame RDTSC phase timing (lock-free, self-calibrated against host_ms() on 5s summary)
uint64_t g_frame_t0 = 0;
uint64_t g_frame_t_bar1 = 0;
uint64_t g_frame_t_bar2 = 0;
uint64_t g_cur_suit_ticks = 0;
uint64_t g_cur_hud_ticks = 0;
uint64_t g_cur_bc7_ticks = 0;

struct PerfWindow {
    uint32_t start_ms;
    uint64_t start_tsc;
    uint32_t frames;
    uint32_t total_submit_ms;
    uint32_t suit_draws;
    uint32_t hud_draws;
    uint32_t completed_frames;
    uint64_t worker_ticks;
    uint64_t skin_ticks;
    uint64_t bin_ticks;
    uint64_t suit_ticks;
    uint64_t hud_ticks;
    uint64_t bc7_ticks;
    uint32_t hud_quads;
    uint32_t hud_tris;
    uint32_t hud_hits;
    uint32_t hud_misses;
    uint32_t hud_qgen_px;
    uint32_t hud_tri_px;
    uint32_t empty_presents;
    uint32_t acquire_fails;
    uint32_t summary_count;
};
PerfWindow g_perf{};
LastFramePerf g_last_perf{};
bool g_logged_shader_summary = false;

inline uint64_t rdtsc_now() {
    return __builtin_ia32_rdtsc();
}

// Phase A barrier: last arriver commits the parallel Onion RAM depth snapshot before releasing peers!
inline void atomic_barrier_and_commit(uint32_t& counter, uint32_t& rel_flag,
                                      uint32_t nworkers, bool is_main_overlay) {
    if (nworkers <= 1u) {
        if (is_main_overlay) host_scene_depth_commit_snapshot();
        g_frame_t_bar1 = rdtsc_now();
        return;
    }
    if (__atomic_add_fetch(&counter, 1u, __ATOMIC_ACQ_REL) == nworkers) {
        if (is_main_overlay) host_scene_depth_commit_snapshot();
        g_frame_t_bar1 = rdtsc_now();
        __atomic_store_n(&rel_flag, 1u, __ATOMIC_RELEASE);
    } else {
        uint32_t spins = 0;
        while (__atomic_load_n(&rel_flag, __ATOMIC_ACQUIRE) == 0u) {
            if (++spins < 512u) {
                __builtin_ia32_pause();
            } else {
                host_os_usleep(50u);
            }
        }
    }
}

// Phase B barrier: last arriver performs the ~3 us SSE shadow-map merge before releasing peers!
inline void atomic_barrier_and_merge(uint32_t& counter, uint32_t& rel_flag, uint32_t nworkers) {
    if (nworkers <= 1u) {
        suit_merge_shadows(1u);
        g_frame_t_bar2 = rdtsc_now();
        return;
    }
    if (__atomic_add_fetch(&counter, 1u, __ATOMIC_ACQ_REL) == nworkers) {
        suit_merge_shadows(nworkers);
        g_frame_t_bar2 = rdtsc_now();
        __atomic_store_n(&rel_flag, 1u, __ATOMIC_RELEASE);
    } else {
        uint32_t spins = 0;
        while (__atomic_load_n(&rel_flag, __ATOMIC_ACQUIRE) == 0u) {
            if (++spins < 512u) {
                __builtin_ia32_pause();
            } else {
                host_os_usleep(50u);
            }
        }
    }
}

// SSE4.1 64-bit hash + non-zero check over a 64x64 ARGB32 tile (16 KB, L2-resident)
inline uint64_t hash_tile_and_check_nonzero(const uint32_t* px, uint32_t tw, uint32_t th, bool& out_nonzero) {
    __m128i any_v = _mm_setzero_si128();
    uint64_t h0 = 0xcbf29ce484222325ull;
    uint64_t h1 = 0x9e3779b97f4a7c15ull;
    const uint32_t vec_w = tw & ~3u;
    uint32_t tail_any = 0u;

    for (uint32_t y = 0; y < th; y++) {
        const uint32_t* const row = px + (y << kTileShift);
        uint32_t x = 0;
        for (; x < vec_w; x += 4u) {
            const __m128i v = _mm_load_si128(reinterpret_cast<const __m128i*>(row + x));
            any_v = _mm_or_si128(any_v, v);
            const uint64_t lo = static_cast<uint64_t>(_mm_cvtsi128_si64(v));
            const uint64_t hi = static_cast<uint64_t>(_mm_cvtsi128_si64(_mm_srli_si128(v, 8)));
            h0 = (h0 ^ lo) * 0x100000001b3ull;
            h1 = (h1 ^ hi) * 0x100000001b3ull;
        }
        for (; x < tw; x++) {
            const uint32_t p = row[x];
            tail_any |= p;
            h0 = (h0 ^ p) * 0x100000001b3ull;
        }
    }
    any_v = _mm_or_si128(any_v, _mm_set1_epi32(static_cast<int>(tail_any)));
    out_nonzero = (_mm_testz_si128(any_v, any_v) == 0);
    return h0 ^ (h1 >> 17) ^ (h1 << 13);
}

inline void write_tile_to_output_rt(Resource* rt, uint32_t tx, uint32_t ty,
                                    const WorkerTileBuf& buf, bool is_fp16) {
    if (!rt || !rt->data) return;
    const uint32_t x0 = tx << kTileShift;
    const uint32_t y0 = ty << kTileShift;
    const uint32_t tw = (x0 + kTileSize < rt->width) ? kTileSize : (rt->width - x0);
    const uint32_t th = (y0 + kTileSize < rt->height) ? kTileSize : (rt->height - y0);

    if (is_fp16 && rt->bpp == 8u) {
        for (uint32_t ly = 0; ly < th; ly++) {
            uint16_t* const dst = reinterpret_cast<uint16_t*>(
                rt->data + static_cast<size_t>(y0 + ly) * rt->row_pitch + static_cast<size_t>(x0) * 8u);
            const uint32_t ro = ly << kTileShift;
            for (uint32_t lx = 0; lx < tw; lx++) {
                const uint32_t idx = ro + lx;
                dst[lx * 4u + 0u] = f32_to_f16(buf.hdr_r[idx]);
                dst[lx * 4u + 1u] = f32_to_f16(buf.hdr_g[idx]);
                dst[lx * 4u + 2u] = f32_to_f16(buf.hdr_b[idx]);
                dst[lx * 4u + 3u] = f32_to_f16(buf.hdr_a[idx]);
            }
        }
        return;
    }

    if (rt->bpp == 4u) {
        for (uint32_t ly = 0; ly < th; ly++) {
            uint32_t* const dst = reinterpret_cast<uint32_t*>(
                rt->data + static_cast<size_t>(y0 + ly) * rt->row_pitch) + x0;
            memcpy(dst, buf.rgba + (ly << kTileShift), static_cast<size_t>(tw) * 4u);
        }
    }
}

inline void zero_tile_in_output_rt(Resource* rt, uint32_t tx, uint32_t ty) {
    if (!rt || !rt->data) return;
    const uint32_t x0 = tx << kTileShift;
    const uint32_t y0 = ty << kTileShift;
    const uint32_t tw = (x0 + kTileSize < rt->width) ? kTileSize : (rt->width - x0);
    const uint32_t th = (y0 + kTileSize < rt->height) ? kTileSize : (rt->height - y0);
    const size_t row_bytes = static_cast<size_t>(tw) * rt->bpp;
    for (uint32_t ly = 0; ly < th; ly++) {
        memset(rt->data + static_cast<size_t>(y0 + ly) * rt->row_pitch + static_cast<size_t>(x0) * rt->bpp,
               0, row_bytes);
    }
}

void run_frame_lane(uint32_t wid, uint32_t nworkers) {
    const FramePacket& pkt = g_active_pkt;
    const uint32_t tiles_x = g_active_tiles_x;
    const uint32_t total_tiles = g_active_total_tiles;
    const int overlay_slot = g_active_overlay_slot;
    const bool write_rt = g_active_write_rt;
    const bool is_fp16 = (pkt.output_rt && pkt.output_rt->desc.format == kFmtR16G16B16A16Float &&
                          !pkt.composite.active);

    // Phase A: Freeze PS5 Garlic depth_pyramid into cached Onion RAM FIRST (~0.15ms parallel),
    // then run dynamic work-stealing SSE4.1 suit vertex skinning + projection!
    if (pkt.is_main_overlay) {
        host_scene_depth_snapshot_slice(wid, nworkers);
    }
    suit_run_skin_worker(pkt, wid, nworkers);
    atomic_barrier_and_commit(g_bar1, g_bar1_rel, nworkers, pkt.is_main_overlay);

    // Phase B: Parallel 128x128 self-shadow + suit near-clip/tile binning + HUD tile binning
    suit_run_bin_worker(pkt, wid, nworkers);
    hud_run_bin_worker(pkt, wid, nworkers);
    atomic_barrier_and_merge(g_bar2, g_bar2_rel, nworkers);

    // Phase C: Dynamic work-stealing 64x64 tile raster + tonemap + HUD + parallel BC7 encode
    WorkerTileBuf& buf = g_tile_bufs[wid];
    uint32_t clear_px = 0u;
    if (pkt.clear_output) {
        const uint32_t cr = clamp_f_u8(pkt.clear_color[0]);
        const uint32_t cg = clamp_f_u8(pkt.clear_color[1]);
        const uint32_t cb = clamp_f_u8(pkt.clear_color[2]);
        const uint32_t ca = clamp_f_u8(pkt.clear_color[3]);
        clear_px = pack_pargb(cr, cg, cb, ca);
    }

    const uint32_t bb_idx = (pkt.output_rt == &g_backbuffers[1]) ? 1u : 0u;
    uint64_t loc_suit_ticks = 0;
    uint64_t loc_hud_ticks = 0;
    uint64_t loc_bc7_ticks = 0;

    for (;;) {
        const uint32_t tile_idx = __atomic_fetch_add(&g_next_tile, 1u, __ATOMIC_RELAXED);
        if (tile_idx >= total_tiles) break;

        const uint32_t tx = tile_idx % tiles_x;
        const uint32_t ty = tile_idx / tiles_x;
        const uint32_t x0 = tx << kTileShift;
        const uint32_t y0 = ty << kTileShift;
        const uint32_t tw = (x0 + kTileSize < pkt.width) ? kTileSize : (pkt.width - x0);
        const uint32_t th = (y0 + kTileSize < pkt.height) ? kTileSize : (pkt.height - y0);

        const bool has_suit = suit_tile_has_work(tile_idx, nworkers);
        const bool has_hud  = !is_fp16 && hud_tile_has_work(tile_idx, nworkers);

        if (!has_suit && !has_hud && clear_px == 0u) {
            hud_invalidate_tile(tile_idx);
            if (pkt.is_main_overlay) {
                if (write_rt && g_bb_tile_nonempty[bb_idx][tile_idx]) {
                    zero_tile_in_output_rt(pkt.output_rt, tx, ty);
                    g_bb_tile_nonempty[bb_idx][tile_idx] = 0u;
                }
                if (overlay_slot >= 0 && g_prev_tile_nonempty[tile_idx]) {
                    const uint64_t tb0 = rdtsc_now();
                    host_d3d_overlay_clear_tile(overlay_slot, static_cast<int>(tx), static_cast<int>(ty));
                    loc_bc7_ticks += rdtsc_now() - tb0;
                    g_prev_tile_nonempty[tile_idx] = 0u;
                    g_prev_tile_hash[tile_idx] = 0ull;
                }
            } else if (write_rt) {
                zero_tile_in_output_rt(pkt.output_rt, tx, ty);
            }
            continue;
        }

        // Fast skip for unchanged static HUD-only tiles on main async overlay
        const bool check_hud_cache = (!has_suit && has_hud && clear_px == 0u &&
                                      !is_fp16 && pkt.is_main_overlay && overlay_slot >= 0 && !write_rt);
        if (check_hud_cache) {
            const uint64_t th0 = rdtsc_now();
            bool cached_nonempty = false;
            const bool unchanged = hud_tile_unchanged(pkt, tile_idx, nworkers, cached_nonempty);
            loc_hud_ticks += rdtsc_now() - th0;
            if (unchanged) {
                if (cached_nonempty) {
                    __atomic_store_n(&g_frame_has_pixels, 1u, __ATOMIC_RELAXED);
                }
                continue;
            }
        } else {
            hud_invalidate_tile(tile_idx);
        }

        if (has_suit) {
            const uint64_t ts0 = rdtsc_now();
            suit_raster_tile(pkt, tx, ty, nworkers, buf, !is_fp16);
            loc_suit_ticks += rdtsc_now() - ts0;
        } else if (!is_fp16) {
            if (clear_px == 0u) {
                memset(buf.rgba, 0, sizeof(buf.rgba));
            } else {
                for (uint32_t i = 0; i < kTileSize * kTileSize; i++) buf.rgba[i] = clear_px;
            }
        } else {
            memset(buf.hdr_r, 0, sizeof(buf.hdr_r));
            memset(buf.hdr_g, 0, sizeof(buf.hdr_g));
            memset(buf.hdr_b, 0, sizeof(buf.hdr_b));
            memset(buf.hdr_a, 0, sizeof(buf.hdr_a));
        }

        if (has_hud) {
            const uint64_t th0 = rdtsc_now();
            hud_raster_tile(pkt, tx, ty, nworkers, buf);
            loc_hud_ticks += rdtsc_now() - th0;
        }

        // Skip CPU backbuffer DRAM writes on PS5 async main overlay (VIronMan never Maps swapchain BBs!)
        if (write_rt) {
            write_tile_to_output_rt(pkt.output_rt, tx, ty, buf, is_fp16);
            if (pkt.is_main_overlay) {
                g_bb_tile_nonempty[bb_idx][tile_idx] = 1u;
            }
        }

        // Parallel BC7 tile encode into triple-buffered PS5 overlay (skip unchanged tiles!)
        if (overlay_slot >= 0 && !is_fp16) {
            const uint64_t tb0 = rdtsc_now();
            bool any_nonzero = false;
            const uint64_t thash = hash_tile_and_check_nonzero(buf.rgba, tw, th, any_nonzero);
            if (check_hud_cache) {
                hud_tile_commit_cache(tile_idx, any_nonzero);
            }
            if (!any_nonzero) {
                if (g_prev_tile_nonempty[tile_idx]) {
                    host_d3d_overlay_clear_tile(overlay_slot, static_cast<int>(tx), static_cast<int>(ty));
                    g_prev_tile_nonempty[tile_idx] = 0u;
                    g_prev_tile_hash[tile_idx] = 0ull;
                }
            } else {
                __atomic_store_n(&g_frame_has_pixels, 1u, __ATOMIC_RELAXED);
                if (!g_prev_tile_nonempty[tile_idx] || g_prev_tile_hash[tile_idx] != thash) {
                    host_d3d_overlay_write_tile(overlay_slot, static_cast<int>(tx), static_cast<int>(ty),
                                                buf.rgba, static_cast<int>(kTileSize), kHostD3dOverlayPremul);
                    g_prev_tile_nonempty[tile_idx] = 1u;
                    g_prev_tile_hash[tile_idx] = thash;
                }
            }
            loc_bc7_ticks += rdtsc_now() - tb0;
        }
    }

    __atomic_fetch_add(&g_cur_suit_ticks, loc_suit_ticks, __ATOMIC_RELAXED);
    __atomic_fetch_add(&g_cur_hud_ticks, loc_hud_ticks, __ATOMIC_RELAXED);
    __atomic_fetch_add(&g_cur_bc7_ticks, loc_bc7_ticks, __ATOMIC_RELAXED);

    // Last finishing worker commits the overlay frame atomically, records phase ticks, and marks workers idle.
    if (__atomic_add_fetch(&g_done_workers, 1u, __ATOMIC_ACQ_REL) == nworkers) {
        if (overlay_slot >= 0) {
            const bool visible = (__atomic_load_n(&g_frame_has_pixels, __ATOMIC_RELAXED) != 0u);
            if (visible) {
                g_empty_presents = 0u;
                host_d3d_overlay_commit(overlay_slot, true, 1.0f);
                g_had_overlay_pixels = true;
            } else if (g_active_is_async && g_had_overlay_pixels && ++g_empty_presents < kEmptyFramesBeforeHide) {
                // Transient empty Present: keep previous suit/HUD rock-solid on screen (ZERO flicker!)
                // Force full tile resync on next real frame so cancelled clear_tile tracking never ghosts.
                audit_empty_present();
                __atomic_fetch_add(&g_perf.empty_presents, 1u, __ATOMIC_RELAXED);
                host_d3d_overlay_cancel(overlay_slot);
                hud_invalidate_tile_cache();
                memset(g_prev_tile_nonempty, 1, total_tiles);
                memset(g_prev_tile_hash, 0, static_cast<size_t>(total_tiles) * sizeof(uint64_t));
            } else {
                host_d3d_overlay_commit(overlay_slot, false, 1.0f);
                g_had_overlay_pixels = false;
                hud_invalidate_tile_cache();
                memset(g_prev_tile_nonempty, 0, sizeof(g_prev_tile_nonempty));
                memset(g_prev_tile_hash, 0, sizeof(g_prev_tile_hash));
            }
        }

        if (pkt.is_main_overlay) {
            const uint64_t t_end = rdtsc_now();
            const uint64_t t0 = g_frame_t0;
            const uint64_t tb1 = g_frame_t_bar1;
            const uint64_t tb2 = g_frame_t_bar2;
            const uint64_t div = nworkers > 0u ? nworkers : 1u;
            g_perf.completed_frames++;
            if (t_end > t0) g_perf.worker_ticks += (t_end - t0);
            if (tb1 > t0)   g_perf.skin_ticks   += (tb1 - t0);
            if (tb2 > tb1)  g_perf.bin_ticks    += (tb2 - tb1);
            g_perf.suit_ticks += __atomic_load_n(&g_cur_suit_ticks, __ATOMIC_RELAXED) / div;
            g_perf.hud_ticks  += __atomic_load_n(&g_cur_hud_ticks, __ATOMIC_RELAXED) / div;
            g_perf.bc7_ticks  += __atomic_load_n(&g_cur_bc7_ticks, __ATOMIC_RELAXED) / div;
            uint32_t hq = 0, ht = 0, hh = 0, hm = 0, hqg = 0, htp = 0;
            hud_get_stats(hq, ht, hh, hm, hqg, htp);
            g_perf.hud_quads   += hq;
            g_perf.hud_tris    += ht;
            g_perf.hud_hits    += hh;
            g_perf.hud_misses  += hm;
            g_perf.hud_qgen_px += hqg;
            g_perf.hud_tri_px  += htp;
            g_last_perf = {
                (t_end > t0) ? (t_end - t0) : 0ull,
                (tb1 > t0)   ? (tb1 - t0)   : 0ull,
                (tb2 > tb1)  ? (tb2 - tb1)  : 0ull,
                __atomic_load_n(&g_cur_suit_ticks, __ATOMIC_RELAXED) / div,
                __atomic_load_n(&g_cur_hud_ticks, __ATOMIC_RELAXED) / div,
                __atomic_load_n(&g_cur_bc7_ticks, __ATOMIC_RELAXED) / div,
                hq, ht, hh, hm, hqg, htp, nworkers
            };
        }
        __atomic_store_n(&g_busy, 0u, __ATOMIC_RELEASE);
    }
}

void worker_thread_main(void* arg) {
    const uint32_t wid = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(arg));
    uint64_t seen_gen = 0;
    for (;;) {
        uint64_t cur = __atomic_load_n(&g_job_gen, __ATOMIC_ACQUIRE);
        if (cur == seen_gen) {
            uint32_t spins = 0;
            while ((cur = __atomic_load_n(&g_job_gen, __ATOMIC_ACQUIRE)) == seen_gen) {
                if (__atomic_load_n(&g_stop_workers, __ATOMIC_ACQUIRE)) return;
                if (++spins < 32u) {
                    __builtin_ia32_pause();
                } else if (spins < 2000u) {
                    host_os_usleep(100u);
                } else {
                    host_os_usleep(1000u);
                }
            }
        }
        if (__atomic_load_n(&g_stop_workers, __ATOMIC_ACQUIRE)) return;
        seen_gen = cur;
        const uint32_t nworkers = __atomic_load_n(&g_num_workers, __ATOMIC_ACQUIRE);
        if (wid < nworkers) {
            run_frame_lane(wid, nworkers);
        }
    }
}

void ensure_workers_started() {
    if (g_workers_inited) return;
    g_workers_inited = true;
    __atomic_store_n(&g_stop_workers, 0u, __ATOMIC_RELEASE);

    uint32_t started = 0;
    const uint32_t target_workers = kActiveWorkers < kMaxWorkers ? kActiveWorkers : kMaxWorkers;
    for (uint32_t w = 0; w < target_workers; w++) {
        static const char* const kNames[kMaxWorkers] = {"vp_d3d0", "vp_d3d1", "vp_d3d2", "vp_d3d3"};
        if (host_os_thread(&worker_thread_main,
                           reinterpret_cast<void*>(static_cast<uintptr_t>(w)),
                           kNames[w], static_cast<int>(kWorkerPrio))) {
            started++;
        } else {
            break;
        }
    }
    __atomic_store_n(&g_num_workers, started, __ATOMIC_RELEASE);
}

void swap_staging_into_active(FramePacket& src) {
    reset_packet(g_active_pkt);

    HudVertex* const saved_v = g_active_pkt.hud_verts;
    const uint32_t saved_vc = g_active_pkt.hud_vert_cap;
    uint32_t* const saved_i = g_active_pkt.hud_indices;
    const uint32_t saved_ic = g_active_pkt.hud_index_cap;

    g_active_pkt = src;

    src.hud_verts = saved_v;
    src.hud_vert_cap = saved_vc;
    src.hud_indices = saved_i;
    src.hud_index_cap = saved_ic;
    src.hud_vert_count = 0;
    src.hud_index_count = 0;
    src.hud_draw_count = 0;
    reset_packet(src);
}

void dispatch_active_packet(bool wait_for_done) {
    FramePacket& pkt = g_active_pkt;
    if (!pkt.output_rt || pkt.width == 0 || pkt.height == 0) return;

    int overlay_slot = -1;
    if (pkt.is_main_overlay) {
        bool configured = host_d3d_overlay_configure(static_cast<int>(pkt.width), static_cast<int>(pkt.height));
        while (!configured && fallback_main_overlay_resolution()) {
            pkt.width = g_main_swapchain.width;
            pkt.height = g_main_swapchain.height;
            configured = host_d3d_overlay_configure(static_cast<int>(pkt.width), static_cast<int>(pkt.height));
        }
        if (configured) {
            if (g_prev_overlay_w != pkt.width || g_prev_overlay_h != pkt.height) {
                hud_invalidate_tile_cache();
                memset(g_prev_tile_nonempty, 0, sizeof(g_prev_tile_nonempty));
                memset(g_prev_tile_hash, 0, sizeof(g_prev_tile_hash));
                memset(g_bb_tile_nonempty, 0, sizeof(g_bb_tile_nonempty));
                g_prev_overlay_w = pkt.width;
                g_prev_overlay_h = pkt.height;
            }
            overlay_slot = host_d3d_overlay_acquire();
        }
        // On PS5 async overlay, if no ring slot is free yet (GPU still resting slots),
        // bail immediately instead of burning 4 cores for an unpresentable frame!
        if (!wait_for_done && overlay_slot < 0) {
            audit_acquire_fail();
            __atomic_fetch_add(&g_perf.acquire_fails, 1u, __ATOMIC_RELAXED);
            return;
        }
    }

    const bool write_rt = !(!wait_for_done && pkt.is_main_overlay && overlay_slot >= 0);
    if (write_rt && !ensure_resource_data(pkt.output_rt)) {
        if (overlay_slot >= 0) host_d3d_overlay_cancel(overlay_slot);
        return;
    }

    ensure_workers_started();
    const uint32_t nw = __atomic_load_n(&g_num_workers, __ATOMIC_ACQUIRE);
    const uint32_t eff_workers = nw > 0u ? nw : 1u;

    const uint32_t tiles_x = (pkt.width + kTileSize - 1u) >> kTileShift;
    const uint32_t tiles_y = (pkt.height + kTileSize - 1u) >> kTileShift;
    const uint32_t total_tiles = tiles_x * tiles_y;
    if (total_tiles == 0 || total_tiles > kMaxTiles) {
        if (overlay_slot >= 0) host_d3d_overlay_cancel(overlay_slot);
        return;
    }

    // Acquire GTA VI's live PS5 scene depth + live HDR scene color/IBL on caller thread (0.00ms GPU copy!)
    if (pkt.is_main_overlay) {
        host_scene_depth_begin_frame();
        host_scene_env_begin_frame();
    }

    // Prepare single-threaded storage sizing & deduplication on caller thread (zero malloc in workers!)
    suit_prepare_frame(pkt, eff_workers);
    hud_prepare_frame(pkt, eff_workers);

    g_active_overlay_slot = overlay_slot;
    g_active_tiles_x = tiles_x;
    g_active_tiles_y = tiles_y;
    g_active_total_tiles = total_tiles;
    g_active_is_async = !wait_for_done;
    g_active_write_rt = write_rt;
    __atomic_store_n(&g_bar1, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&g_bar1_rel, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&g_bar2, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&g_bar2_rel, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&g_next_tile, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&g_done_workers, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&g_frame_has_pixels, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&g_cur_suit_ticks, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&g_cur_hud_ticks, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&g_cur_bc7_ticks, 0ull, __ATOMIC_RELAXED);
    g_frame_t0 = rdtsc_now();
    g_frame_t_bar1 = g_frame_t0;
    g_frame_t_bar2 = g_frame_t0;
    __atomic_store_n(&g_busy, 1u, __ATOMIC_RELEASE);

    if (nw == 0u) {
        run_frame_lane(0u, 1u);
    } else {
        __atomic_add_fetch(&g_job_gen, 1u, __ATOMIC_RELEASE);
        if (wait_for_done) present_wait_idle();
    }
}

void hide_overlay_now() {
    host_d3d_overlay_hide();
    hud_invalidate_tile_cache();
    memset(g_prev_tile_nonempty, 0, sizeof(g_prev_tile_nonempty));
    memset(g_prev_tile_hash, 0, sizeof(g_prev_tile_hash));
    memset(g_bb_tile_nonempty, 0, sizeof(g_bb_tile_nonempty));
    g_had_overlay_pixels = false;
    g_empty_presents = 0u;
}

void d3d12_run() {
    if (!thread_enter(thread_game())) {
        g_d3d12_running = false;
        return;
    }
    d3d12_audit_probe_config();
    logf("[pe] d3d12: presente activo (tile-binned async 1080p)");
    do {
        if (host_in_pause()) {
            present_wait_idle();
            if (g_had_overlay_pixels) {
                hide_overlay_now();
            }
            continue;
        }
        // Never stall GTA VI's script fiber while background workers are finishing the previous frame
        if (present_is_busy()) continue;

        g_async_present = true;
        present_once_entry();
        g_async_present = false;
    } while (thread_yield(0));
    g_d3d12_running = false;
}

} // namespace

// -----------------------------------------------------------------------------
// SwapChain::Present & internal synchronization entry points
// -----------------------------------------------------------------------------

bool present_is_busy() {
    return __atomic_load_n(&g_busy, __ATOMIC_ACQUIRE) != 0u;
}

void present_get_last_perf(LastFramePerf& out) {
    out = g_last_perf;
}

void present_wait_idle() {
    uint32_t spins = 0;
    while (__atomic_load_n(&g_busy, __ATOMIC_ACQUIRE) != 0u) {
        if (++spins < 64u) {
            __builtin_ia32_pause();
        } else {
            host_os_usleep(50u);
        }
    }
}

void present_execute_sync(FramePacket& pkt) {
    present_wait_idle();
    swap_staging_into_active(pkt);
    dispatch_active_packet(true);
}

VP_MS int32_t sc_present(SwapChain* self, uint32_t, uint32_t) {
    audit_com_impl();
    if (!self) return kOk;
    const uint32_t slot = self->back_idx % kBackBuffers;
    self->back_idx ^= 1u;

    Resource* bb = self->is_main ? &g_backbuffers[slot] : self->own_buffers[slot];
    FramePacket& stg = staging_packet();

    // If non-main probe swapchain (e.g. VIronMan's 8x8 dummy hook probe) with zero recorded work, return immediately.
    if (!self->is_main && !stg.has_work()) return kOk;

    if (!bb) bb = stg.output_rt;
    if (!bb) return kOk;

    // On async PS5 present, if previous worker frame is somehow still busy, drop gracefully without stalling game
    if (g_async_present && self->is_main && present_is_busy()) {
        reset_packet(stg);
        return kOk;
    }

    present_wait_idle();
    const uint32_t t0_ms = host_ms();

    stg.output_rt = bb;
    stg.width = bb->width;
    stg.height = bb->height;
    stg.is_main_overlay = self->is_main;

    const uint32_t s_draws = stg.suit_draw_count;
    const uint32_t h_draws = stg.hud_draw_count;

    // Anti-flicker guard: on live PS5 async overlay, NEVER flash-hide on a single empty/clear-only Present!
    // Only hide after kEmptyFramesBeforeHide consecutive empty frames (or immediately on host_in_pause()).
    if (self->is_main && host_in_pause()) {
        if (g_had_overlay_pixels) hide_overlay_now();
        reset_packet(stg);
        return kOk;
    }
    if (self->is_main && g_async_present) {
        if (!stg.has_draws() && !stg.has_nonzero_clear()) {
            audit_empty_present();
            g_perf.empty_presents++;
            if (g_had_overlay_pixels && ++g_empty_presents >= kEmptyFramesBeforeHide) {
                hide_overlay_now();
            }
            reset_packet(stg);
            return kOk;
        }
    } else if (!stg.has_work()) {
        if (self->is_main && g_had_overlay_pixels) {
            hide_overlay_now();
        }
        reset_packet(stg);
        return kOk;
    }

    swap_staging_into_active(stg);
    const bool wait_sync = !(g_async_present && self->is_main);
    dispatch_active_packet(wait_sync);

    if (self->is_main) {
        const uint32_t now_ms = host_ms();
        const uint64_t now_tsc = rdtsc_now();
        g_perf.frames++;
        g_perf.total_submit_ms += (now_ms - t0_ms);
        g_perf.suit_draws += s_draws;
        g_perf.hud_draws += h_draws;
        if (g_perf.start_ms == 0u) {
            g_perf.start_ms = now_ms;
            g_perf.start_tsc = now_tsc;
        } else if (now_ms - g_perf.start_ms >= 5000u && g_perf.frames > 0u) {
            const uint32_t dt_ms = now_ms - g_perf.start_ms;
            const uint64_t dt_tsc = (now_tsc > g_perf.start_tsc) ? (now_tsc - g_perf.start_tsc) : 1ull;
            const double ms_per_tick = static_cast<double>(dt_ms) / static_cast<double>(dt_tsc);
            const double avg_sub = static_cast<double>(g_perf.total_submit_ms) / static_cast<double>(g_perf.frames);
            const double cf = g_perf.completed_frames > 0u ? static_cast<double>(g_perf.completed_frames) : 1.0;
            const double avg_wrk  = (static_cast<double>(g_perf.worker_ticks) * ms_per_tick) / cf;
            const double avg_skin = (static_cast<double>(g_perf.skin_ticks)   * ms_per_tick) / cf;
            const double avg_bin  = (static_cast<double>(g_perf.bin_ticks)    * ms_per_tick) / cf;
            const double avg_suit = (static_cast<double>(g_perf.suit_ticks)   * ms_per_tick) / cf;
            const double avg_hud  = (static_cast<double>(g_perf.hud_ticks)    * ms_per_tick) / cf;
            const double avg_bc7  = (static_cast<double>(g_perf.bc7_ticks)    * ms_per_tick) / cf;
            char z_aud[216]{};
            host_scene_depth_audit(z_aud, sizeof(z_aud));
            SuitAuditSnap s_aud{};
            HudAuditSnap h_aud{};
            suit_get_audit_snap(s_aud);
            hud_get_audit_snap(h_aud);

            const uint32_t c_div = g_perf.completed_frames ? g_perf.completed_frames : 1u;
            logf("[pe] d3d12: %ux%u frames=%u worker=%.2fms (skin=%.2f bin=%.2f suit=%.2f hud=%.2f bc7=%.2f) submit=%.2fms suit=%u hud=%u sun=%.2f hq=%u ht=%u hhit=%u hmiss=%u qgen=%u tpx=%u w=%u",
                 g_main_swapchain.width, g_main_swapchain.height, g_perf.frames,
                 avg_wrk, avg_skin, avg_bin, avg_suit, avg_hud, avg_bc7,
                 avg_sub, g_perf.suit_draws, g_perf.hud_draws, s_aud.sun_w,
                 g_perf.hud_quads / c_div,
                 g_perf.hud_tris / c_div,
                 g_perf.hud_hits / c_div,
                 g_perf.hud_misses / c_div,
                 g_perf.hud_qgen_px / c_div,
                 g_perf.hud_tri_px / c_div,
                 __atomic_load_n(&g_num_workers, __ATOMIC_RELAXED));

            // Split non-truncated depth, tolerance, live HDR env, and coverage/FX lines (every line <230B!)
            logf("[pe] d3d12-z: %s", z_aud);
            char line[240]{};
            audit_format_depth_line(s_aud, nullptr, g_perf.empty_presents, g_perf.acquire_fails, line, sizeof(line));
            logf("%s", line);

            const uint32_t s_cnt = g_perf.summary_count + 1u;
            if (d3d12_get_audit_verbose() || !g_logged_shader_summary || (s_cnt % 3u == 1u)) {
                char e_aud[216]{};
                host_scene_env_audit(e_aud, sizeof(e_aud));
                logf("[pe] d3d12-env: %s", e_aud);
                audit_format_coverage_line(s_aud, h_aud, line, sizeof(line));
                logf("%s", line);
                if (g_perf.suit_draws > 0u || g_perf.hud_draws > 0u) {
                    audit_format_vfx_hud_line(s_aud, h_aud, line, sizeof(line));
                    logf("%s", line);
                }
                if ((!g_logged_shader_summary && (g_perf.suit_draws > 0u || g_perf.hud_draws > 0u)) ||
                    d3d12_get_audit_verbose()) {
                    audit_format_shader_line(line, sizeof(line));
                    logf("%s", line);
                    if (g_perf.suit_draws > 0u && g_perf.hud_draws > 0u) g_logged_shader_summary = true;
                }
            }

            g_perf = {};
            g_perf.start_ms = now_ms;
            g_perf.start_tsc = now_tsc;
            g_perf.summary_count = s_cnt;
        }
    }
    return kOk;
}

VP_MS int32_t sc_present1(SwapChain* self, uint32_t sync, uint32_t flags, const void*) {
    return sc_present(self, sync, flags);
}

void present_shutdown() {
    present_wait_idle();
    hide_overlay_now();
    g_prev_overlay_w = 0;
    g_prev_overlay_h = 0;
    g_perf = {};
    reset_main_overlay_resolution_state();
    free_packet_buffers(staging_packet());
    free_packet_buffers(g_active_pkt);
    suit_free_storage();
    hud_free_storage();
}

void present_once_entry() {
    if (!g_hook_ready || !g_orig_present) return;
    void* const present_slot = __atomic_load_n(&g_swapchain_vtable[8], __ATOMIC_ACQUIRE);
    if (!present_slot || present_slot == g_orig_present) return;
    init_main_overlay();
    sync_main_overlay_resolution();
    if (!g_main_swapchain.hwnd) g_main_swapchain.hwnd = game_hwnd();
    reinterpret_cast<MsFn<int32_t, SwapChain*, uint32_t, uint32_t>>(present_slot)(&g_main_swapchain, 0, 0);
}

void present_frame_entry() {
    static bool told = false;
    if (!g_hook_ready || !g_orig_present) return;
    void* const present_slot = __atomic_load_n(&g_swapchain_vtable[8], __ATOMIC_ACQUIRE);
    if (!present_slot || present_slot == g_orig_present) return;
    if (g_d3d12_running || (g_d3d12_running = host_start_script(&d3d12_run, true)) || told) return;
    told = true;
    logf("[pe] no cabe el turno de d3d12");
}

void present_forget_entry(const Gone& g) {
    if (!g_orig_present) return;
    bool hooked_by_gone = false;
    if (g.holds(g_swapchain_vtable[8])) {
        g_swapchain_vtable[8] = g_orig_present;
        hooked_by_gone = true;
    }
    if (g.holds(g_swapchain_vtable[22])) {
        g_swapchain_vtable[22] = g_orig_present1;
        hooked_by_gone = true;
    }
    if (g.holds(g_swapchain_vtable[38])) {
        g_swapchain_vtable[38] = g_orig_resize1;
        hooked_by_gone = true;
    }
    if (hooked_by_gone) {
        present_shutdown();
    }
}

} // namespace d3d12
} // namespace pe
} // namespace vp
