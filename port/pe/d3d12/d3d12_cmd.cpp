// VIModLoader. Copyright (C) 2026 flashierpeak. GPL-3.0: see LICENSE.
// https://github.com/flashierpeak/VIModLoader
#include "d3d12_internal.h"

namespace vp {
namespace pe {
namespace d3d12 {

// Static HUD cache invalidation defined in d3d12_hud.cpp
void hud_invalidate_tile_cache();

namespace {

FramePacket g_staging{};

bool cmd_push(CommandList* cl, const Cmd& cmd) {
    if (!cl) return false;
    if (cl->cmd_count == cl->cmd_cap) {
        const uint32_t next = cl->cmd_cap ? cl->cmd_cap * 2u : 128u;
        Cmd* const p = static_cast<Cmd*>(malloc(static_cast<size_t>(next) * sizeof(Cmd)));
        if (!p) return false;
        if (cl->cmds && cl->cmd_count) memcpy(p, cl->cmds, static_cast<size_t>(cl->cmd_count) * sizeof(Cmd));
        free(cl->cmds);
        cl->cmds = p;
        cl->cmd_cap = next;
    }
    cl->cmds[cl->cmd_count++] = cmd;
    return true;
}

uint32_t snapshot_suit_cb(FramePacket& pkt, uint64_t cb_va) {
    for (uint32_t i = 0; i < pkt.suit_cb_count; i++) {
        if (pkt.suit_cb_vas[i] == cb_va) return i;
    }
    if (pkt.suit_cb_count >= kMaxSuitCBs) return kMaxSuitCBs - 1u;
    const uint32_t idx = pkt.suit_cb_count++;
    pkt.suit_cb_vas[idx] = cb_va;
    if (cb_va) {
        memcpy(&pkt.suit_cbs[idx], reinterpret_cast<const void*>(cb_va), sizeof(SuitCB));
    } else {
        memset(&pkt.suit_cbs[idx], 0, sizeof(SuitCB));
    }
    return idx;
}

uint32_t snapshot_bones(FramePacket& pkt, uint64_t bones_va) {
    for (uint32_t i = 0; i < pkt.bone_set_count; i++) {
        if (pkt.bone_set_vas[i] == bones_va) return i;
    }
    if (pkt.bone_set_count >= kMaxBoneSets) return kMaxBoneSets - 1u;
    const uint32_t idx = pkt.bone_set_count++;
    pkt.bone_set_vas[idx] = bones_va;
    if (bones_va) {
        memcpy(pkt.bone_sets[idx], reinterpret_cast<const void*>(bones_va), sizeof(pkt.bone_sets[idx]));
    } else {
        memset(pkt.bone_sets[idx], 0, sizeof(pkt.bone_sets[idx]));
    }
    return idx;
}

bool ensure_hud_staging(FramePacket& pkt, uint32_t need_verts, uint32_t need_indices) {
    if (need_verts > pkt.hud_vert_cap) {
        uint32_t cap = pkt.hud_vert_cap ? pkt.hud_vert_cap : 4096u;
        while (cap < need_verts) cap *= 2u;
        HudVertex* const nv = static_cast<HudVertex*>(malloc(static_cast<size_t>(cap) * sizeof(HudVertex)));
        if (!nv) return false;
        if (pkt.hud_verts && pkt.hud_vert_count) {
            memcpy(nv, pkt.hud_verts, static_cast<size_t>(pkt.hud_vert_count) * sizeof(HudVertex));
        }
        free(pkt.hud_verts);
        pkt.hud_verts = nv;
        pkt.hud_vert_cap = cap;
    }
    if (need_indices > pkt.hud_index_cap) {
        uint32_t cap = pkt.hud_index_cap ? pkt.hud_index_cap : 6144u;
        while (cap < need_indices) cap *= 2u;
        uint32_t* const ni = static_cast<uint32_t*>(malloc(static_cast<size_t>(cap) * sizeof(uint32_t)));
        if (!ni) return false;
        if (pkt.hud_indices && pkt.hud_index_count) {
            memcpy(ni, pkt.hud_indices, static_cast<size_t>(pkt.hud_index_count) * sizeof(uint32_t));
        }
        free(pkt.hud_indices);
        pkt.hud_indices = ni;
        pkt.hud_index_cap = cap;
    }
    return true;
}

bool suit_cb_has_vfx(const SuitCB& k) {
    // Exact shader_09 L4277-4280 & L4548: K.jet_to[i].w is plume length in metres (>0.004m active),
    // while K.jet[i].w is nozzle radius (~0.03-0.06m)!
    for (int i = 0; i < 4; i++) {
        if (k.jet_to[i][3] > 0.004f) return true;
    }
    if (k.veil[3] > 0.001f) return true;
    if (k.cone[3] > 0.001f) return true;
    if (k.sea[3] > 0.001f) return true;
    if (k.wave[0] > 0.001f && k.wave[0] < 0.62f) return true;
    for (int i = 0; i < 8; i++) {
        for (int c = 0; c < 4; c++) {
            if (k.way_much[i][c] > 0.001f) return true;
        }
    }
    return false;
}

// Exact CopyBufferRegion
void exec_copy_buffer(Resource* dst, uint64_t dst_off, Resource* src, uint64_t src_off, uint64_t bytes) {
    if (!dst || !src || bytes == 0) return;
    if (!ensure_resource_data(dst) || !ensure_resource_data(src)) return;
    if (dst_off >= dst->data_size || src_off >= src->data_size) return;
    uint64_t n = bytes;
    if (dst_off + n > dst->data_size) n = dst->data_size - dst_off;
    if (src_off + n > src->data_size) n = src->data_size - src_off;
    if (n) memcpy(dst->data + dst_off, src->data + src_off, static_cast<size_t>(n));
}

// Exact CopyTextureRegion supporting D3D12_BOX sub-regions & 256B-aligned placed footprints
// (Critical for 1024x10304 R8_UNORM HUD glyph/silhouette atlas dirty-rect uploads!)
void exec_copy_texture(const D3dTextureCopyLocation& dst_loc, uint32_t dst_x, uint32_t dst_y,
                       const D3dTextureCopyLocation& src_loc, bool has_box, const D3dBox& box) {
    Resource* const dst = dst_loc.resource;
    Resource* const src = src_loc.resource;
    if (!dst || !src) return;

    // Skip redundant backbuffer -> env-capture / scratch copy (e.g. VIronMan 0x33dc30 every frame!):
    // transparent overlay swapchain backbuffer has no GTA VI game color, and blocking here previously
    // stalled the game thread on present_wait_idle() AND wiped the HUD tile cache every single frame!
    if (src->persistent && !dst->persistent && !dst->is_rt) {
        audit_copy_skipped_bb();
        return;
    }

    // Wait for async workers before mutating a texture they may be reading (e.g. HUD font atlas),
    // and bump ONLY this destination resource's upload_gen (never wipe HUD tiles using another atlas!).
    if (dst->desc.dimension == kResDimTex2D && !dst->is_rt && !dst->is_ds) {
        present_wait_idle();
        dst->upload_gen++;
    }
    if (!ensure_resource_data(dst) || !ensure_resource_data(src)) return;

    const bool src_placed = (src_loc.type == 1u);
    const bool dst_placed = (dst_loc.type == 1u);

    const uint32_t src_w = src_placed ? src_loc.placed.footprint.width : src->width;
    const uint32_t src_h = src_placed ? src_loc.placed.footprint.height : src->height;
    const uint32_t src_pitch = src_placed ? src_loc.placed.footprint.row_pitch : src->row_pitch;
    const uint32_t src_bpp = src_placed ? format_bpp(src_loc.placed.footprint.format) : src->bpp;
    const uint64_t src_base_off = src_placed ? src_loc.placed.offset : 0ull;

    const uint32_t dst_w = dst_placed ? dst_loc.placed.footprint.width : dst->width;
    const uint32_t dst_h = dst_placed ? dst_loc.placed.footprint.height : dst->height;
    const uint32_t dst_pitch = dst_placed ? dst_loc.placed.footprint.row_pitch : dst->row_pitch;
    const uint32_t dst_bpp = dst_placed ? format_bpp(dst_loc.placed.footprint.format) : dst->bpp;
    const uint64_t dst_base_off = dst_placed ? dst_loc.placed.offset : 0ull;

    if (src_w == 0 || src_h == 0 || dst_w == 0 || dst_h == 0 || src_bpp == 0 || dst_bpp == 0) return;

    const uint32_t sx0 = has_box ? box.left : 0u;
    const uint32_t sy0 = has_box ? box.top : 0u;
    uint32_t copy_w = has_box ? (box.right > box.left ? box.right - box.left : 0u) : src_w;
    uint32_t copy_h = has_box ? (box.bottom > box.top ? box.bottom - box.top : 0u) : src_h;

    if (sx0 >= src_w || sy0 >= src_h || dst_x >= dst_w || dst_y >= dst_h) return;
    if (copy_w > src_w - sx0) copy_w = src_w - sx0;
    if (copy_w > dst_w - dst_x) copy_w = dst_w - dst_x;
    if (copy_h > src_h - sy0) copy_h = src_h - sy0;
    if (copy_h > dst_h - dst_y) copy_h = dst_h - dst_y;
    if (copy_w == 0 || copy_h == 0) return;

    const uint32_t bpp = src_bpp < dst_bpp ? src_bpp : dst_bpp;
    const uint64_t row_bytes = static_cast<uint64_t>(copy_w) * bpp;

    for (uint32_t row = 0; row < copy_h; row++) {
        const uint64_t s_off = src_base_off +
            static_cast<uint64_t>(sy0 + row) * src_pitch +
            static_cast<uint64_t>(sx0) * src_bpp;
        const uint64_t d_off = dst_base_off +
            static_cast<uint64_t>(dst_y + row) * dst_pitch +
            static_cast<uint64_t>(dst_x) * dst_bpp;
        if (s_off + row_bytes > src->data_size || d_off + row_bytes > dst->data_size) break;
        memcpy(dst->data + d_off, src->data + s_off, static_cast<size_t>(row_bytes));
    }
}

void exec_copy_resource(Resource* dst, Resource* src) {
    if (!dst || !src || dst == src) return;
    // Skip redundant backbuffer -> game_color scratch copy (transparent overlay has no game color)
    if (src->persistent && !dst->persistent) {
        audit_copy_skipped_bb();
        return;
    }
    if (dst->desc.dimension == kResDimTex2D && !dst->is_rt && !dst->is_ds) {
        present_wait_idle();
        dst->upload_gen++;
    }
    if (!ensure_resource_data(dst) || !ensure_resource_data(src)) return;
    const size_t n = dst->data_size < src->data_size ? dst->data_size : src->data_size;
    if (n) memcpy(dst->data, src->data, n);
}

void record_suit_draw(FramePacket& pkt, const ExecState& st,
                      uint32_t idx_count, uint32_t inst_count,
                      uint32_t start_idx, int32_t base_vert, uint32_t start_inst) {
    if (!st.pso || inst_count == 0 || idx_count < 3) return;
    if (!st.vb0.gpu_va || !st.ib.gpu_va || st.vb0.stride < sizeof(SuitVertex)) return;

    const uint64_t cb_va = (st.gfx_root[0].kind == RootKind::Cbv) ? st.gfx_root[0].val : 0ull;
    uint64_t bones_va = (st.gfx_root[1].kind == RootKind::Srv) ? st.gfx_root[1].val : 0ull;
    if (!bones_va && st.gfx_root[3].kind == RootKind::Table && st.gfx_root[3].val) {
        const Descriptor* const d = reinterpret_cast<const Descriptor*>(st.gfx_root[3].val);
        if (d->res && d->res->data) bones_va = reinterpret_cast<uint64_t>(d->res->data);
    }
    if (!cb_va || !bones_va) return;

    const PsoKind k = st.pso->kind;
    if (k == PsoKind::SuitFormingShell) return; // handled cleanly inside SuitForming clip

    const bool is_shadow = (k == PsoKind::SuitShadowSolid || k == PsoKind::SuitShadowForming);
    if (is_shadow) {
        if (pkt.shadow_draw_count >= kMaxShadowDraws) return;
        SuitDrawRecord& rec = pkt.shadow_draws[pkt.shadow_draw_count++];
        rec = {};
        rec.kind = k;
        rec.cull_mode = st.pso->cull_mode;
        rec.front_ccw = st.pso->front_ccw;
        rec.has_vp = st.has_vp;
        rec.vp = st.vp;
        rec.has_scissor = st.has_scissor;
        rec.scissor = st.scissor;
        rec.vb_va = st.vb0.gpu_va;
        rec.vb_size = st.vb0.size;
        rec.vb_stride = st.vb0.stride;
        rec.ib_va = st.ib.gpu_va;
        rec.ib_size = st.ib.size;
        rec.ib_format = st.ib.format;
        rec.idx_count = idx_count;
        rec.inst_count = inst_count;
        rec.start_idx = start_idx;
        rec.base_vert = base_vert;
        rec.start_inst = start_inst;
        rec.cb_idx = snapshot_suit_cb(pkt, cb_va);
        rec.bone_idx = snapshot_bones(pkt, bones_va);
        rec.target_rt = nullptr;
        return;
    }

    if (pkt.suit_draw_count >= kMaxSuitDraws) return;
    SuitDrawRecord& rec = pkt.suit_draws[pkt.suit_draw_count++];
    rec = {};
    rec.kind = k;
    rec.cull_mode = st.pso->cull_mode;
    rec.front_ccw = st.pso->front_ccw;
    rec.has_vp = st.has_vp;
    rec.vp = st.vp;
    rec.has_scissor = st.has_scissor;
    rec.scissor = st.scissor;
    rec.vb_va = st.vb0.gpu_va;
    rec.vb_size = st.vb0.size;
    rec.vb_stride = st.vb0.stride;
    rec.ib_va = st.ib.gpu_va;
    rec.ib_size = st.ib.size;
    rec.ib_format = st.ib.format;
    rec.idx_count = idx_count;
    rec.inst_count = inst_count;
    rec.start_idx = start_idx;
    rec.base_vert = base_vert;
    rec.start_inst = start_inst;
    rec.cb_idx = snapshot_suit_cb(pkt, cb_va);
    rec.bone_idx = snapshot_bones(pkt, bones_va);
    rec.target_rt = st.rtv0;
    if (st.rtv0 && !pkt.output_rt) {
        pkt.output_rt = st.rtv0;
        pkt.width = st.rtv0->width;
        pkt.height = st.rtv0->height;
    }
}

void record_spark_draw(FramePacket& pkt, const ExecState& st,
                       uint32_t vert_count, uint32_t inst_count,
                       uint32_t start_vert, uint32_t start_inst) {
    if (!st.pso || vert_count == 0 || inst_count == 0) return;
    if (pkt.spark_draw_count >= kMaxSparkDraws) return;
    const uint64_t cb_va = (st.gfx_root[0].kind == RootKind::Cbv) ? st.gfx_root[0].val : 0ull;
    const uint64_t srv0_va = (st.gfx_root[1].kind == RootKind::Srv) ? st.gfx_root[1].val : 0ull;
    if (!cb_va || !srv0_va) return;

    SparkDrawRecord& rec = pkt.spark_draws[pkt.spark_draw_count++];
    rec = {};
    rec.kind = st.pso->kind;
    rec.has_vp = st.has_vp;
    rec.vp = st.vp;
    rec.has_scissor = st.has_scissor;
    rec.scissor = st.scissor;
    rec.cb_idx = snapshot_suit_cb(pkt, cb_va);
    rec.vert_count = vert_count;
    rec.inst_count = inst_count;
    rec.start_vert = start_vert;
    rec.start_inst = start_inst;

    if (st.pso->kind == PsoKind::SuitImpactSpark) {
        // 46 instances per impact burst (4 float4s = 64 bytes each)
        uint32_t n_impacts = (inst_count + 45u) / 46u;
        if (n_impacts > kMaxImpacts) n_impacts = kMaxImpacts;
        rec.impact_count = n_impacts;
        memcpy(rec.impacts, reinterpret_cast<const void*>(srv0_va),
               static_cast<size_t>(n_impacts) * 64u);
    } else {
        rec.bone_idx = snapshot_bones(pkt, srv0_va);
        rec.vb_va = st.vb0.gpu_va;
        rec.vb_size = st.vb0.size;
        rec.vb_stride = st.vb0.stride;
    }
}

void record_present_composite(FramePacket& pkt, const ExecState& st) {
    if (!st.rtv0) return;
    const uint64_t cb_va = (st.gfx_root[0].kind == RootKind::Cbv) ? st.gfx_root[0].val : 0ull;
    pkt.composite.active = true;
    pkt.composite.cb_idx = snapshot_suit_cb(pkt, cb_va);
    pkt.composite.dst_rt = st.rtv0;
    pkt.output_rt = st.rtv0;
    pkt.width = st.rtv0->width;
    pkt.height = st.rtv0->height;
}

void record_hud_draw(FramePacket& pkt, const ExecState& st,
                     uint32_t idx_count, uint32_t inst_count,
                     uint32_t start_idx, int32_t base_vert) {
    if (!st.rtv0 || inst_count == 0 || idx_count < 3) return;
    if (!st.vb0.gpu_va || !st.ib.gpu_va || st.vb0.stride < sizeof(HudVertex)) return;
    if (pkt.hud_draw_count >= kMaxHudDraws) return;

    HudCB cb{};
    if (st.gfx_root[0].kind == RootKind::Constants && st.gfx_root[0].const_count >= 2) {
        const uint32_t copy_bytes = st.gfx_root[0].const_count * 4u < sizeof(HudCB)
            ? st.gfx_root[0].const_count * 4u
            : static_cast<uint32_t>(sizeof(HudCB));
        memcpy(&cb, st.gfx_root[0].consts, copy_bytes);
    } else if (st.gfx_root[0].kind == RootKind::Cbv && st.gfx_root[0].val) {
        memcpy(&cb, reinterpret_cast<const void*>(st.gfx_root[0].val), sizeof(HudCB));
    } else {
        return;
    }
    if (cb.size[0] <= 0.0f || cb.size[1] <= 0.0f) {
        cb.size[0] = static_cast<float>(st.rtv0->width);
        cb.size[1] = static_cast<float>(st.rtv0->height);
    }
    if (cb.opacity <= 0.0001f) return;

    // Scene depth is unavailable in transparent overlay mode; guard known == 0 cleanly.
    cb.known = 0.0f;

    Resource* atlas = nullptr;
    if (st.gfx_root[1].kind == RootKind::Table && st.gfx_root[1].val) {
        const Descriptor* const tbl = reinterpret_cast<const Descriptor*>(st.gfx_root[1].val);
        if (tbl[0].kind == DescKind::Srv && tbl[0].res) atlas = tbl[0].res;
    }

    const bool is_u16 = (st.ib.format == kFmtR16Uint);
    const uint32_t max_ib = is_u16 ? (st.ib.size / 2u) : (st.ib.size / 4u);
    if (start_idx >= max_ib) return;
    if (idx_count > max_ib - start_idx) idx_count = max_ib - start_idx;
    if (idx_count < 3) return;

    const uint32_t max_vb = st.vb0.size / st.vb0.stride;
    if (max_vb == 0) return;

    const uint16_t* const ib16 = reinterpret_cast<const uint16_t*>(st.ib.gpu_va) + start_idx;
    const uint32_t* const ib32 = reinterpret_cast<const uint32_t*>(st.ib.gpu_va) + start_idx;

    // Compute exact referenced vertex range [min_v .. max_v] so snapshot copies only active HUD verts.
    uint32_t min_v = 0xffffffffu;
    uint32_t max_v = 0u;
    for (uint32_t i = 0; i < idx_count; i++) {
        const int64_t vi = static_cast<int64_t>(is_u16 ? ib16[i] : ib32[i]) + static_cast<int64_t>(base_vert);
        if (vi < 0 || static_cast<uint64_t>(vi) >= max_vb) continue;
        const uint32_t u = static_cast<uint32_t>(vi);
        if (u < min_v) min_v = u;
        if (u > max_v) max_v = u;
    }
    if (min_v > max_v) return;

    const uint32_t span_v = (max_v - min_v) + 1u;
    if (!ensure_hud_staging(pkt, pkt.hud_vert_count + span_v, pkt.hud_index_count + idx_count)) return;

    const uint32_t v_off = pkt.hud_vert_count;
    const uint32_t i_off = pkt.hud_index_count;
    const uint8_t* const vb_bytes = reinterpret_cast<const uint8_t*>(st.vb0.gpu_va);
    if (st.vb0.stride == sizeof(HudVertex)) {
        memcpy(pkt.hud_verts + v_off,
               vb_bytes + static_cast<size_t>(min_v) * sizeof(HudVertex),
               static_cast<size_t>(span_v) * sizeof(HudVertex));
    } else {
        for (uint32_t v = 0; v < span_v; v++) {
            memcpy(&pkt.hud_verts[v_off + v],
                   vb_bytes + static_cast<size_t>(min_v + v) * st.vb0.stride,
                   sizeof(HudVertex));
        }
    }
    for (uint32_t i = 0; i < idx_count; i++) {
        const int64_t vi = static_cast<int64_t>(is_u16 ? ib16[i] : ib32[i]) + static_cast<int64_t>(base_vert);
        if (vi < static_cast<int64_t>(min_v) || vi > static_cast<int64_t>(max_v)) {
            pkt.hud_indices[i_off + i] = 0u;
        } else {
            pkt.hud_indices[i_off + i] = static_cast<uint32_t>(vi - static_cast<int64_t>(min_v));
        }
    }
    pkt.hud_vert_count += span_v;
    pkt.hud_index_count += idx_count;

    HudDrawRecord& rec = pkt.hud_draws[pkt.hud_draw_count++];
    rec = {};
    rec.cb = cb;
    rec.has_vp = st.has_vp;
    rec.vp = st.vp;
    rec.has_scissor = st.has_scissor;
    rec.scissor = st.scissor;
    rec.atlas_res = atlas;
    rec.atlas_upload_gen = atlas ? atlas->upload_gen : 0ull;
    if (atlas) resource_addref(atlas);
    rec.vb_off = v_off;
    rec.vb_count = span_v;
    rec.ib_off = i_off;
    rec.idx_count = idx_count;
    rec.base_vert = 0;
    rec.dst_rt = st.rtv0;
    pkt.output_rt = st.rtv0;
    pkt.width = st.rtv0->width;
    pkt.height = st.rtv0->height;
}

void record_compute_dispatch(FramePacket& pkt, const ExecState& st, uint32_t gx, uint32_t gy, uint32_t gz) {
    (void)gz;
    if (!st.pso) return;
    if (st.pso->kind == PsoKind::CsHudDepth) {
        // Zero out 'seen' buffer UAV so HUD never sees stale uninitialized depth
        if (st.compute_root[2].kind == RootKind::Uav && st.compute_root[2].val) {
            memset(reinterpret_cast<void*>(st.compute_root[2].val), 0, 128);
        }
        return;
    }
    if (st.pso->kind != PsoKind::CsVfxComposite) return;
    const uint64_t cb_va = (st.compute_root[0].kind == RootKind::Cbv) ? st.compute_root[0].val : 0ull;
    if (!cb_va) return;

    const SuitCB* const cb = reinterpret_cast<const SuitCB*>(cb_va);
    if (!suit_cb_has_vfx(*cb)) return;

    uint32_t w = gx * 8u;
    uint32_t h = gy * 8u;
    if (st.compute_root[1].kind == RootKind::Constants && st.compute_root[1].const_count >= 2) {
        if (st.compute_root[1].consts[0] > 0) w = st.compute_root[1].consts[0];
        if (st.compute_root[1].consts[1] > 0) h = st.compute_root[1].consts[1];
    }
    pkt.vfx.active = true;
    pkt.vfx.cb_idx = snapshot_suit_cb(pkt, cb_va);
    pkt.vfx.width = w;
    pkt.vfx.height = h;
}

// -----------------------------------------------------------------------------
// CommandList COM methods (ALL graphics & compute root slots wired)
// -----------------------------------------------------------------------------

VP_MS int32_t cl_qi(CommandList* self, const ComGuid*, void** ppv) {
    if (!ppv) return kBadArg;
    __atomic_add_fetch(&self->refs, 1u, __ATOMIC_RELAXED);
    *ppv = self;
    return kOk;
}
VP_MS uint32_t cl_addref(CommandList* self) {
    return __atomic_add_fetch(&self->refs, 1u, __ATOMIC_RELAXED);
}
VP_MS uint32_t cl_release(CommandList* self) {
    const uint32_t r = __atomic_sub_fetch(&self->refs, 1u, __ATOMIC_ACQ_REL);
    if (r == 0) {
        free(self->cmds);
        free(self);
    }
    return r;
}
VP_MS int32_t cl_get_device(CommandList* self, const ComGuid*, void** ppv) {
    if (!ppv) return kBadArg;
    Device* const d = self->device ? self->device : &g_main_device;
    __atomic_add_fetch(&d->refs, 1u, __ATOMIC_RELAXED);
    *ppv = d;
    return kOk;
}
VP_MS int32_t cl_stub_ok() { audit_com_stub(AuditStubId::ClOtherOk); return kOk; }
VP_MS void cl_stub_void() { audit_com_stub(AuditStubId::ClOtherVoid); }
template <AuditStubId Id>
VP_MS void cl_stub_void_as() { audit_com_stub(Id); }

VP_MS uint32_t cl_get_type(CommandList* self) { audit_com_impl(); return self->type; }
VP_MS int32_t cl_close(CommandList*) { audit_com_impl(); return kOk; }
VP_MS int32_t cl_reset(CommandList* self, CommandAllocator*, PipelineState* pso) {
    audit_com_impl();
    self->cmd_count = 0;
    self->init_pso = pso;
    return kOk;
}
VP_MS void cl_clear_state(CommandList* self, PipelineState* pso) {
    Cmd c{};
    c.op = CmdOp::SetPso;
    c.set_pso.pso = pso;
    cmd_push(self, c);
}
VP_MS void cl_draw_instanced(CommandList* self, uint32_t vc, uint32_t ic, uint32_t sv, uint32_t si) {
    Cmd c{};
    c.op = CmdOp::DrawInstanced;
    c.draw = {vc, ic, sv, si};
    cmd_push(self, c);
}
VP_MS void cl_draw_indexed(CommandList* self, uint32_t ic, uint32_t inst, uint32_t si, int32_t bv, uint32_t sinst) {
    Cmd c{};
    c.op = CmdOp::DrawIndexed;
    c.draw_idx = {ic, inst, si, bv, sinst};
    cmd_push(self, c);
}
VP_MS void cl_dispatch(CommandList* self, uint32_t gx, uint32_t gy, uint32_t gz) {
    Cmd c{};
    c.op = CmdOp::Dispatch;
    c.dispatch = {gx, gy, gz};
    cmd_push(self, c);
}
VP_MS void cl_copy_buffer(CommandList* self, Resource* dst, uint64_t doff, Resource* src, uint64_t soff, uint64_t bytes) {
    Cmd c{};
    c.op = CmdOp::CopyBuffer;
    c.copy_buf = {dst, doff, src, soff, bytes};
    cmd_push(self, c);
}
VP_MS void cl_copy_texture(CommandList* self, const D3dTextureCopyLocation* dst, uint32_t dx, uint32_t dy, uint32_t dz,
                           const D3dTextureCopyLocation* src, const D3dBox* box) {
    if (!dst || !src) return;
    Cmd c{};
    c.op = CmdOp::CopyTexture;
    c.copy_tex.dst = *dst;
    c.copy_tex.dst_x = dx;
    c.copy_tex.dst_y = dy;
    c.copy_tex.dst_z = dz;
    c.copy_tex.src = *src;
    c.copy_tex.has_box = (box != nullptr);
    if (box) c.copy_tex.box = *box;
    cmd_push(self, c);
}
VP_MS void cl_copy_resource(CommandList* self, Resource* dst, Resource* src) {
    Cmd c{};
    c.op = CmdOp::CopyResource;
    c.copy_res = {dst, src};
    cmd_push(self, c);
}
VP_MS void cl_ia_set_topo(CommandList* self, uint32_t topo) {
    Cmd c{};
    c.op = CmdOp::SetTopology;
    c.topo.topo = topo;
    cmd_push(self, c);
}
VP_MS void cl_rs_set_viewports(CommandList* self, uint32_t num, const D3dViewport* vps) {
    if (!num || !vps) return;
    Cmd c{};
    c.op = CmdOp::SetViewport;
    c.vp.vp = vps[0];
    cmd_push(self, c);
}
VP_MS void cl_rs_set_scissors(CommandList* self, uint32_t num, const D3dRect* rects) {
    if (!num || !rects) return;
    Cmd c{};
    c.op = CmdOp::SetScissor;
    c.scissor.rect = rects[0];
    cmd_push(self, c);
}
VP_MS void cl_set_pso(CommandList* self, PipelineState* pso) {
    Cmd c{};
    c.op = CmdOp::SetPso;
    c.set_pso.pso = pso;
    cmd_push(self, c);
}
VP_MS void cl_set_compute_rs(CommandList* self, RootSignature* rs) {
    Cmd c{};
    c.op = CmdOp::SetComputeRootSig;
    c.set_rs.rs = rs;
    cmd_push(self, c);
}
VP_MS void cl_set_gfx_rs(CommandList* self, RootSignature* rs) {
    Cmd c{};
    c.op = CmdOp::SetGfxRootSig;
    c.set_rs.rs = rs;
    cmd_push(self, c);
}
VP_MS void cl_set_compute_table(CommandList* self, uint32_t slot, D3dGpuHandle base) {
    Cmd c{};
    c.op = CmdOp::SetComputeRootTable;
    c.root_val = {slot, base.ptr};
    cmd_push(self, c);
}
VP_MS void cl_set_gfx_table(CommandList* self, uint32_t slot, D3dGpuHandle base) {
    Cmd c{};
    c.op = CmdOp::SetGfxRootTable;
    c.root_val = {slot, base.ptr};
    cmd_push(self, c);
}
VP_MS void cl_set_compute_const(CommandList* self, uint32_t slot, uint32_t val, uint32_t off) {
    Cmd c{};
    c.op = CmdOp::SetComputeRootConst;
    c.root_consts.slot = slot;
    c.root_consts.offset = off;
    c.root_consts.count = 1;
    c.root_consts.data[0] = val;
    cmd_push(self, c);
}
VP_MS void cl_set_gfx_const(CommandList* self, uint32_t slot, uint32_t val, uint32_t off) {
    Cmd c{};
    c.op = CmdOp::SetGfxRootConst;
    c.root_consts.slot = slot;
    c.root_consts.offset = off;
    c.root_consts.count = 1;
    c.root_consts.data[0] = val;
    cmd_push(self, c);
}
VP_MS void cl_set_compute_consts(CommandList* self, uint32_t slot, uint32_t count, const void* src, uint32_t off) {
    if (!src || !count) return;
    Cmd c{};
    c.op = CmdOp::SetComputeRootConsts;
    c.root_consts.slot = slot;
    c.root_consts.offset = off;
    c.root_consts.count = count < kMaxRootConsts ? count : kMaxRootConsts;
    memcpy(c.root_consts.data, src, static_cast<size_t>(c.root_consts.count) * 4u);
    cmd_push(self, c);
}
VP_MS void cl_set_gfx_consts(CommandList* self, uint32_t slot, uint32_t count, const void* src, uint32_t off) {
    if (!src || !count) return;
    Cmd c{};
    c.op = CmdOp::SetGfxRootConsts;
    c.root_consts.slot = slot;
    c.root_consts.offset = off;
    c.root_consts.count = count < kMaxRootConsts ? count : kMaxRootConsts;
    memcpy(c.root_consts.data, src, static_cast<size_t>(c.root_consts.count) * 4u);
    cmd_push(self, c);
}
VP_MS void cl_set_compute_cbv(CommandList* self, uint32_t slot, uint64_t va) {
    Cmd c{};
    c.op = CmdOp::SetComputeRootCbv;
    c.root_val = {slot, va};
    cmd_push(self, c);
}
VP_MS void cl_set_gfx_cbv(CommandList* self, uint32_t slot, uint64_t va) {
    Cmd c{};
    c.op = CmdOp::SetGfxRootCbv;
    c.root_val = {slot, va};
    cmd_push(self, c);
}
VP_MS void cl_set_compute_srv(CommandList* self, uint32_t slot, uint64_t va) {
    Cmd c{};
    c.op = CmdOp::SetComputeRootSrv;
    c.root_val = {slot, va};
    cmd_push(self, c);
}
VP_MS void cl_set_gfx_srv(CommandList* self, uint32_t slot, uint64_t va) {
    Cmd c{};
    c.op = CmdOp::SetGfxRootSrv;
    c.root_val = {slot, va};
    cmd_push(self, c);
}
VP_MS void cl_set_compute_uav(CommandList* self, uint32_t slot, uint64_t va) {
    Cmd c{};
    c.op = CmdOp::SetComputeRootUav;
    c.root_val = {slot, va};
    cmd_push(self, c);
}
VP_MS void cl_set_gfx_uav(CommandList* self, uint32_t slot, uint64_t va) {
    Cmd c{};
    c.op = CmdOp::SetGfxRootUav;
    c.root_val = {slot, va};
    cmd_push(self, c);
}
VP_MS void cl_ia_set_ib(CommandList* self, const D3dIndexBufferView* view) {
    Cmd c{};
    c.op = CmdOp::SetIB;
    if (view) c.ib.view = *view;
    cmd_push(self, c);
}
VP_MS void cl_ia_set_vbs(CommandList* self, uint32_t start, uint32_t num, const D3dVertexBufferView* views) {
    if (!views || !num || start != 0) return;
    Cmd c{};
    c.op = CmdOp::SetVB;
    c.vb.view = views[0];
    cmd_push(self, c);
}
VP_MS void cl_om_set_rts(CommandList* self, uint32_t num, const D3dCpuHandle* rtvs, int, const D3dCpuHandle* dsv) {
    Cmd c{};
    c.op = CmdOp::SetRenderTargets;
    c.set_rt.num_rtvs = num;
    c.set_rt.rtv0 = (num > 0 && rtvs) ? rtvs[0].ptr : 0;
    c.set_rt.dsv = dsv ? dsv->ptr : 0;
    cmd_push(self, c);
}
VP_MS void cl_clear_dsv(CommandList* self, D3dCpuHandle dsv, uint32_t, float depth, uint8_t, uint32_t, const D3dRect*) {
    Cmd c{};
    c.op = CmdOp::ClearDSV;
    c.clear_dsv = {dsv.ptr, depth};
    cmd_push(self, c);
}
VP_MS void cl_clear_rtv(CommandList* self, D3dCpuHandle rtv, const float color[4], uint32_t, const D3dRect*) {
    Cmd c{};
    c.op = CmdOp::ClearRTV;
    c.clear_rtv.rtv = rtv.ptr;
    if (color) memcpy(c.clear_rtv.color, color, 16);
    cmd_push(self, c);
}

} // namespace

FramePacket& staging_packet() { return g_staging; }

void reset_packet(FramePacket& pkt) {
    for (uint32_t i = 0; i < pkt.hud_draw_count; i++) {
        if (pkt.hud_draws[i].atlas_res) {
            resource_release(pkt.hud_draws[i].atlas_res);
            pkt.hud_draws[i].atlas_res = nullptr;
        }
    }
    pkt.output_rt = nullptr;
    pkt.width = 0;
    pkt.height = 0;
    pkt.clear_output = false;
    pkt.clear_color[0] = pkt.clear_color[1] = pkt.clear_color[2] = pkt.clear_color[3] = 0.0f;
    pkt.has_dsv_clear = false;
    pkt.dsv_clear_depth = 0.0f;
    pkt.is_main_overlay = false;
    pkt.suit_cb_count = 0;
    pkt.bone_set_count = 0;
    pkt.shadow_draw_count = 0;
    pkt.suit_draw_count = 0;
    pkt.spark_draw_count = 0;
    pkt.vfx = {};
    pkt.composite = {};
    pkt.hud_draw_count = 0;
    pkt.hud_vert_count = 0;
    pkt.hud_index_count = 0;
}

void free_packet_buffers(FramePacket& pkt) {
    reset_packet(pkt);
    free(pkt.hud_verts);
    pkt.hud_verts = nullptr;
    pkt.hud_vert_cap = 0;
    free(pkt.hud_indices);
    pkt.hud_indices = nullptr;
    pkt.hud_index_cap = 0;
}

void flush_pending_for_resource(Resource* r) {
    if (!r) return;
    present_wait_idle();
    if (!g_staging.has_work()) return;
    if (g_staging.output_rt == r ||
        (g_staging.composite.active && g_staging.composite.dst_rt == r)) {
        g_staging.output_rt = r;
        g_staging.width = r->width;
        g_staging.height = r->height;
        g_staging.is_main_overlay = false;
        present_execute_sync(g_staging);
        reset_packet(g_staging);
    }
}

void replay_cmdlist(CommandList* cl) {
    if (!cl || cl->cmd_count == 0) return;

    ExecState st{};
    st.pso = cl->init_pso;

    for (uint32_t i = 0; i < cl->cmd_count; i++) {
        const Cmd& c = cl->cmds[i];
        switch (c.op) {
            case CmdOp::SetPso:
                st.pso = c.set_pso.pso;
                break;
            case CmdOp::SetGfxRootSig:
                memset(st.gfx_root, 0, sizeof(st.gfx_root));
                break;
            case CmdOp::SetComputeRootSig:
                memset(st.compute_root, 0, sizeof(st.compute_root));
                break;
            case CmdOp::SetGfxRootTable:
                if (c.root_val.slot < kMaxRootParams) {
                    st.gfx_root[c.root_val.slot].kind = RootKind::Table;
                    st.gfx_root[c.root_val.slot].val = c.root_val.val;
                }
                break;
            case CmdOp::SetComputeRootTable:
                if (c.root_val.slot < kMaxRootParams) {
                    st.compute_root[c.root_val.slot].kind = RootKind::Table;
                    st.compute_root[c.root_val.slot].val = c.root_val.val;
                }
                break;
            case CmdOp::SetGfxRootCbv:
                if (c.root_val.slot < kMaxRootParams) {
                    st.gfx_root[c.root_val.slot].kind = RootKind::Cbv;
                    st.gfx_root[c.root_val.slot].val = c.root_val.val;
                }
                break;
            case CmdOp::SetComputeRootCbv:
                if (c.root_val.slot < kMaxRootParams) {
                    st.compute_root[c.root_val.slot].kind = RootKind::Cbv;
                    st.compute_root[c.root_val.slot].val = c.root_val.val;
                }
                break;
            case CmdOp::SetGfxRootSrv:
                if (c.root_val.slot < kMaxRootParams) {
                    st.gfx_root[c.root_val.slot].kind = RootKind::Srv;
                    st.gfx_root[c.root_val.slot].val = c.root_val.val;
                }
                break;
            case CmdOp::SetComputeRootSrv:
                if (c.root_val.slot < kMaxRootParams) {
                    st.compute_root[c.root_val.slot].kind = RootKind::Srv;
                    st.compute_root[c.root_val.slot].val = c.root_val.val;
                }
                break;
            case CmdOp::SetGfxRootUav:
                if (c.root_val.slot < kMaxRootParams) {
                    st.gfx_root[c.root_val.slot].kind = RootKind::Uav;
                    st.gfx_root[c.root_val.slot].val = c.root_val.val;
                }
                break;
            case CmdOp::SetComputeRootUav:
                if (c.root_val.slot < kMaxRootParams) {
                    st.compute_root[c.root_val.slot].kind = RootKind::Uav;
                    st.compute_root[c.root_val.slot].val = c.root_val.val;
                }
                break;
            case CmdOp::SetGfxRootConst:
            case CmdOp::SetGfxRootConsts:
                if (c.root_consts.slot < kMaxRootParams) {
                    RootParam& rp = st.gfx_root[c.root_consts.slot];
                    rp.kind = RootKind::Constants;
                    for (uint32_t j = 0; j < c.root_consts.count; j++) {
                        const uint32_t dst = c.root_consts.offset + j;
                        if (dst < kMaxRootConsts) {
                            rp.consts[dst] = c.root_consts.data[j];
                            if (dst + 1u > rp.const_count) rp.const_count = dst + 1u;
                        }
                    }
                }
                break;
            case CmdOp::SetComputeRootConst:
            case CmdOp::SetComputeRootConsts:
                if (c.root_consts.slot < kMaxRootParams) {
                    RootParam& rp = st.compute_root[c.root_consts.slot];
                    rp.kind = RootKind::Constants;
                    for (uint32_t j = 0; j < c.root_consts.count; j++) {
                        const uint32_t dst = c.root_consts.offset + j;
                        if (dst < kMaxRootConsts) {
                            rp.consts[dst] = c.root_consts.data[j];
                            if (dst + 1u > rp.const_count) rp.const_count = dst + 1u;
                        }
                    }
                }
                break;
            case CmdOp::SetViewport:
                st.vp = c.vp.vp;
                st.has_vp = true;
                break;
            case CmdOp::SetScissor:
                st.scissor = c.scissor.rect;
                st.has_scissor = true;
                break;
            case CmdOp::SetTopology:
                st.topology = c.topo.topo;
                break;
            case CmdOp::SetVB:
                st.vb0 = c.vb.view;
                break;
            case CmdOp::SetIB:
                st.ib = c.ib.view;
                break;
            case CmdOp::SetRenderTargets: {
                st.rtv0 = nullptr;
                st.dsv = nullptr;
                if (c.set_rt.num_rtvs > 0 && c.set_rt.rtv0) {
                    const Descriptor* const d = reinterpret_cast<const Descriptor*>(c.set_rt.rtv0);
                    st.rtv0 = d->res;
                }
                if (c.set_rt.dsv) {
                    const Descriptor* const d = reinterpret_cast<const Descriptor*>(c.set_rt.dsv);
                    st.dsv = d->res;
                }
                break;
            }
            case CmdOp::ClearRTV: {
                if (!c.clear_rtv.rtv) break;
                const Descriptor* const d = reinterpret_cast<const Descriptor*>(c.clear_rtv.rtv);
                Resource* const r = d->res;
                if (r && (r->persistent || r->desc.format == kFmtR8G8B8A8Unorm || r->desc.format == kFmtB8G8R8A8Unorm)) {
                    g_staging.clear_output = true;
                    memcpy(g_staging.clear_color, c.clear_rtv.color, 16);
                    if (!g_staging.output_rt) {
                        g_staging.output_rt = r;
                        g_staging.width = r->width;
                        g_staging.height = r->height;
                    }
                }
                break;
            }
            case CmdOp::ClearDSV: {
                g_staging.has_dsv_clear = true;
                g_staging.dsv_clear_depth = c.clear_dsv.depth;
                break;
            }
            case CmdOp::CopyBuffer:
                exec_copy_buffer(c.copy_buf.dst, c.copy_buf.dst_off,
                                 c.copy_buf.src, c.copy_buf.src_off, c.copy_buf.bytes);
                break;
            case CmdOp::CopyTexture:
                exec_copy_texture(c.copy_tex.dst, c.copy_tex.dst_x, c.copy_tex.dst_y,
                                  c.copy_tex.src, c.copy_tex.has_box, c.copy_tex.box);
                break;
            case CmdOp::CopyResource:
                exec_copy_resource(c.copy_res.dst, c.copy_res.src);
                break;
            case CmdOp::DrawInstanced: {
                audit_com_impl();
                if (!st.pso) break;
                audit_shader_used(st.pso);
                if (st.pso->kind == PsoKind::PresentComposite) {
                    record_present_composite(g_staging, st);
                } else if (st.pso->kind == PsoKind::SuitImpactSpark || st.pso->kind == PsoKind::SuitRepairSpark) {
                    record_spark_draw(g_staging, st, c.draw.vert_count, c.draw.inst_count,
                                      c.draw.start_vert, c.draw.start_inst);
                }
                break;
            }
            case CmdOp::DrawIndexed: {
                audit_com_impl();
                if (!st.pso) break;
                audit_shader_used(st.pso);
                switch (st.pso->kind) {
                    case PsoKind::SuitSolid:
                    case PsoKind::SuitForming:
                    case PsoKind::SuitDamaged:
                    case PsoKind::SuitFormingShell:
                    case PsoKind::SuitShadowSolid:
                    case PsoKind::SuitShadowForming:
                        record_suit_draw(g_staging, st, c.draw_idx.idx_count, c.draw_idx.inst_count,
                                         c.draw_idx.start_idx, c.draw_idx.base_vert, c.draw_idx.start_inst);
                        break;
                    case PsoKind::HudMain:
                        record_hud_draw(g_staging, st, c.draw_idx.idx_count, c.draw_idx.inst_count,
                                        c.draw_idx.start_idx, c.draw_idx.base_vert);
                        break;
                    default:
                        break;
                }
                break;
            }
            case CmdOp::Dispatch:
                audit_com_impl();
                if (st.pso) audit_shader_used(st.pso);
                record_compute_dispatch(g_staging, st, c.dispatch.x, c.dispatch.y, c.dispatch.z);
                break;
        }
    }
}

void* g_cmdlist_vtable[60] = {
    reinterpret_cast<void*>(&cl_qi),                  // 0  QueryInterface
    reinterpret_cast<void*>(&cl_addref),              // 1  AddRef
    reinterpret_cast<void*>(&cl_release),             // 2  Release
    reinterpret_cast<void*>(&cl_stub_ok),             // 3  GetPrivateData
    reinterpret_cast<void*>(&cl_stub_ok),             // 4  SetPrivateData
    reinterpret_cast<void*>(&cl_stub_ok),             // 5  SetPrivateDataInterface
    reinterpret_cast<void*>(&cl_stub_ok),             // 6  SetName
    reinterpret_cast<void*>(&cl_get_device),          // 7  GetDevice
    reinterpret_cast<void*>(&cl_get_type),            // 8  GetType
    reinterpret_cast<void*>(&cl_close),               // 9  Close
    reinterpret_cast<void*>(&cl_reset),               // 10 Reset
    reinterpret_cast<void*>(&cl_clear_state),         // 11 ClearState
    reinterpret_cast<void*>(&cl_draw_instanced),      // 12 DrawInstanced
    reinterpret_cast<void*>(&cl_draw_indexed),        // 13 DrawIndexedInstanced
    reinterpret_cast<void*>(&cl_dispatch),            // 14 Dispatch
    reinterpret_cast<void*>(&cl_copy_buffer),         // 15 CopyBufferRegion
    reinterpret_cast<void*>(&cl_copy_texture),        // 16 CopyTextureRegion
    reinterpret_cast<void*>(&cl_copy_resource),       // 17 CopyResource
    reinterpret_cast<void*>(&cl_stub_void),           // 18 CopyTiles
    reinterpret_cast<void*>(&cl_stub_void_as<AuditStubId::ClResolveSubres>), // 19 ResolveSubresource
    reinterpret_cast<void*>(&cl_ia_set_topo),         // 20 IASetPrimitiveTopology
    reinterpret_cast<void*>(&cl_rs_set_viewports),    // 21 RSSetViewports
    reinterpret_cast<void*>(&cl_rs_set_scissors),     // 22 RSSetScissorRects
    reinterpret_cast<void*>(&cl_stub_void_as<AuditStubId::ClBlendStencil>),  // 23 OMSetBlendFactor
    reinterpret_cast<void*>(&cl_stub_void_as<AuditStubId::ClBlendStencil>),  // 24 OMSetStencilRef
    reinterpret_cast<void*>(&cl_set_pso),             // 25 SetPipelineState
    reinterpret_cast<void*>(&cl_stub_void_as<AuditStubId::ClResourceBarrier>), // 26 ResourceBarrier
    reinterpret_cast<void*>(&cl_stub_void),           // 27 ExecuteBundle
    reinterpret_cast<void*>(&cl_stub_void_as<AuditStubId::ClSetDescHeaps>),  // 28 SetDescriptorHeaps
    reinterpret_cast<void*>(&cl_set_compute_rs),      // 29 SetComputeRootSignature
    reinterpret_cast<void*>(&cl_set_gfx_rs),          // 30 SetGraphicsRootSignature
    reinterpret_cast<void*>(&cl_set_compute_table),   // 31 SetComputeRootDescriptorTable
    reinterpret_cast<void*>(&cl_set_gfx_table),       // 32 SetGraphicsRootDescriptorTable
    reinterpret_cast<void*>(&cl_set_compute_const),   // 33 SetComputeRoot32BitConstant
    reinterpret_cast<void*>(&cl_set_gfx_const),       // 34 SetGraphicsRoot32BitConstant
    reinterpret_cast<void*>(&cl_set_compute_consts),  // 35 SetComputeRoot32BitConstants
    reinterpret_cast<void*>(&cl_set_gfx_consts),      // 36 SetGraphicsRoot32BitConstants
    reinterpret_cast<void*>(&cl_set_compute_cbv),     // 37 SetComputeRootConstantBufferView
    reinterpret_cast<void*>(&cl_set_gfx_cbv),         // 38 SetGraphicsRootConstantBufferView
    reinterpret_cast<void*>(&cl_set_compute_srv),     // 39 SetComputeRootShaderResourceView
    reinterpret_cast<void*>(&cl_set_gfx_srv),         // 40 SetGraphicsRootShaderResourceView
    reinterpret_cast<void*>(&cl_set_compute_uav),     // 41 SetComputeRootUnorderedAccessView
    reinterpret_cast<void*>(&cl_set_gfx_uav),         // 42 SetGraphicsRootUnorderedAccessView
    reinterpret_cast<void*>(&cl_ia_set_ib),           // 43 IASetIndexBuffer
    reinterpret_cast<void*>(&cl_ia_set_vbs),          // 44 IASetVertexBuffers
    reinterpret_cast<void*>(&cl_stub_void),           // 45 SOSetTargets
    reinterpret_cast<void*>(&cl_om_set_rts),          // 46 OMSetRenderTargets
    reinterpret_cast<void*>(&cl_clear_dsv),           // 47 ClearDepthStencilView
    reinterpret_cast<void*>(&cl_clear_rtv),           // 48 ClearRenderTargetView
    reinterpret_cast<void*>(&cl_stub_void_as<AuditStubId::ClClearUav>),      // 49 ClearUnorderedAccessViewUint
    reinterpret_cast<void*>(&cl_stub_void_as<AuditStubId::ClClearUav>),      // 50 ClearUnorderedAccessViewFloat
    reinterpret_cast<void*>(&cl_stub_void),           // 51 DiscardResource
    reinterpret_cast<void*>(&cl_stub_void_as<AuditStubId::ClQueryOrEvent>),  // 52 BeginQuery
    reinterpret_cast<void*>(&cl_stub_void_as<AuditStubId::ClQueryOrEvent>),  // 53 EndQuery
    reinterpret_cast<void*>(&cl_stub_void_as<AuditStubId::ClQueryOrEvent>),  // 54 ResolveQueryData
    reinterpret_cast<void*>(&cl_stub_void),           // 55 SetPredication
    reinterpret_cast<void*>(&cl_stub_void_as<AuditStubId::ClQueryOrEvent>),  // 56 SetMarker
    reinterpret_cast<void*>(&cl_stub_void_as<AuditStubId::ClQueryOrEvent>),  // 57 BeginEvent
    reinterpret_cast<void*>(&cl_stub_void_as<AuditStubId::ClQueryOrEvent>),  // 58 EndEvent
    reinterpret_cast<void*>(&cl_stub_void_as<AuditStubId::ClExecIndirect>),  // 59 ExecuteIndirect
};

} // namespace d3d12
} // namespace pe
} // namespace vp
