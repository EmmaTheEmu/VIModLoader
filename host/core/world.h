#pragma once
#include <stdint.h>

namespace vp {

struct WorldGame {
    uint64_t entity_object;
    uint32_t vehicle_class;
    uint64_t vehicle_parts;
    uint64_t police_of;
    uint64_t police_lock, lock_take, lock_release;
    uint64_t fit_part, unfit_part;
    uint64_t item_catalog, kit_catalog, item_base;
    uint64_t colour_catalog;
    uint64_t weather;
    uint64_t script_heap, script_list_type;
    uint64_t script_heap_size;
};
void world_install(const WorldGame& game);

struct WorldRef { uint64_t a, b; };
constexpr uint32_t kNobody = 0;
uint64_t world_object(const WorldRef& who, uint32_t what);
uint64_t world_thing(const WorldRef& who);
uint32_t world_entity(const WorldRef& who);
uint32_t world_vehicle(const WorldRef& who);

struct VehiclePart {
    uint32_t item, slot;
    uint64_t about;
    uint8_t alone;
};
struct VehicleParts { uint32_t kit, count; };
bool world_vehicle_parts(uint32_t entity, VehicleParts* info, VehiclePart* out, uint32_t room);
uint32_t world_vehicle_part(uint32_t entity, uint32_t slot);
bool world_vehicle_fit(uint32_t entity, uint32_t item, uint32_t how, uint8_t also);
bool world_vehicle_unfit(uint32_t entity, uint32_t item);
bool world_vehicle_add(uint32_t entity, uint32_t item);
bool world_vehicle_remove(uint32_t entity, uint32_t item);
uint32_t world_vehicle_slots(uint32_t entity, uint32_t* out, uint32_t room);
uint32_t world_vehicle_choices(uint32_t entity, uint32_t slot, uint32_t* out, uint32_t room);
bool world_vehicle_takes(uint32_t entity, uint32_t item);
uint32_t world_all_parts(VehiclePart* out, uint32_t room);
struct CatalogStates { int items, kits, colours; };
CatalogStates world_catalogs();
uint64_t world_all_parts_id();

constexpr uint32_t kWeatherSize = 0x410, kSnowAt = 0x2C8;
uint8_t* world_weather();

uint64_t world_script_heap();
uint64_t world_script_heap_size();
uint64_t world_script_list_type();

constexpr uint32_t kPoliceFile = 0xD8;
constexpr uint32_t kPoliceFiles = 16;
struct PoliceFiles {
    uint64_t id[kPoliceFiles];
    alignas(16) uint8_t data[kPoliceFiles][kPoliceFile];
    uint32_t count;
};
bool world_police_files(uint32_t entity, PoliceFiles* out);
bool world_police_change(uint32_t entity, uint64_t id, uint32_t at, uint32_t was, uint32_t now);

// Verified PS5 01.003.001 ECS component & visibility/LOD offsets:
// - Ped comp6 (0x723780): +0x210..+0x213 is uint32_t anim/LOD flags (bit 0x04 at +0x213 = 0x04000000,
//   checked by 0x721a90 @ 0x721eb4 & 0x5ddfca6; cleared every frame by 0x5cfd269 via mask 0xb44bb30 =
//   0xeb07ffffffffffff; set by native 0x545b9df63bf0c37a @ 0x6f88d3d).
//   +0x218 is a 64-bit pointer returned by 0x725510 (NEVER touch +0x218..+0x21F!).
// - Ped anim/LOD callback slot: .bss 0xe959088 (cb[0] in 0xe959028+0x60) -> 0x54c230 (registered once
//   at boot in 0x4923120; dispatched first by 0x54e8e0 as bool(uint64_t lod_node), with entity at
//   *(*(lod_node + 0x40))). Runs BEFORE 0x54c230 copies 0xdacea70 & 0x7 into lod_node+0xc8 and BEFORE
//   cb[2] (0x721a90) and downstream anim/MoVE/IK/LOD passes (0x7146a0, 0x714420, 0x5ddeb70, 0x714180,
//   0x684e70, 0x5cff6d0, 0x6d29d10).
// - Post-cull entity visibility bitset: 0xeab5c20 (pool table by entity+0x30 type 1..14; pool+0x00 base,
//   +0x08 stride) + 0xdacea70 (16-byte entries: +0x00 words ptr, +0x08 dwords, +0x0C bits; 4-bit nibble
//   per entity). Cleared synchronously inside VIS[83] (0x6546f50 -> sole callers of 0x6a129c0 at
//   0x6547165 & 0x654952b) before async culling (0x546140, which only atomically ORs bits); never read
//   by GPU drawlists. Setting bits 0|3 (0x9, matching Rockstar 0x6abaa61..0x6abaac5) keeps hidden ped
//   animations unthrottled without making the hidden ped draw.
// - VIS[83] task node slot (zero-gap post-clear hook): .bss 0xcd1fde0 -> VIS graph (+0x3C count, +0x40
//   TaskNode**, +0x838 task index for 0x6546f50). TaskNode+0xDC == 0x0692AC8F, TaskNode+0x50 == 0x6546f50
//   (invoked by 0x4e70d0 @ 0x4e7299 as bool(uint64_t ctx)). Post-hooking 0x6546f50 re-marks 0xdacea70 |= 0x9
//   and forces anim_lod_comp immediately after 0x6a129c0 zeros 0xdacea70, closing the arc across VIS[84..106]
//   (incl. 0x654ab20->0x714420) and Frame N+1 MAIN[00..58] (incl. MAIN[56..57] 0x6197060/0x6194490) before
//   MAIN[59] cb[0] runs.
// - Ped anim LOD component: 0x714640(entity_id) -> +0x30 lod_table; current slot byte at 0xe998f68 (0..21);
//   6-byte slot map at +0x18 + slot*6 (0x1E = empty); 30-entry ptr array at +0xA0. Matches Rockstar
//   0x6abaae1..0x6abab76, 0x551015..0x551039, and 0x714420 (+0x9A=0, +0xA0=0, +0xA6=0, +0xE2|=0x0B,
//   +0xE8|=0x0B, +0x119|=0x40; +0x116 read-only skip countdown telemetry).
// - Ped flags (0x45b6a0): +0x4C bit 0x80 is persistent always-update config flag (0x6f88d25 / 0x48e3c95).
// - Attachment ext (0x413850): +0x18 m_AttachChild, +0x20 m_AttachSibling (0x492d8a9 / 0x5d77bd6).
// - Sub-entities (0x55e800): +0x2C/+0x30 array A, +0x3C/+0x40 array B (0x907ccf / 0x6e81904).
// - CPed::SetMatrix (0x559ae0, CPed vtable 0xa4b7f50[+0x178]): void(CEntity*, const float mat[16],
//   uint8_t updateRender, uint8_t updatePhys, uint8_t warpAnim). Updates [real+0x40..0x7F], spatial
//   comp (0x55d1e0), phInst/phCollider via vtable[+0x1c8] (0x3a4b450 -> 0x28397e0 SyncPhysMatrix),
//   and drawable/renderables (0x5514c0). Preserving row W lanes (+0x4C/+0x5C/+0x6C) and row 3 (+0x70
//   local pos + packed int16 sector) matches Rockstar's SET_ENTITY_ROTATION (0x6e82c17..0x6e82cb1).
constexpr uint64_t kPedComp6AnimFlagOff   = 0x213;
constexpr uint8_t  kPedComp6AnimKeepBit   = 0x04;
constexpr uint64_t kPedFlagsKeepAnimOff   = 0x4C;
constexpr uint8_t  kPedFlagsKeepAnimBit   = 0x80;
constexpr uint64_t kPedLodNodeHolderOff   = 0x40;
constexpr uint64_t kEntityTypeOff         = 0x30;
constexpr uint8_t  kVisEntityTypeMin      = 1;
constexpr uint8_t  kVisEntityTypeMax      = 14;
constexpr uint64_t kEntityPoolBaseOff     = 0x00;
constexpr uint64_t kEntityPoolStrideOff   = 0x08;
constexpr uint32_t kEntityPoolMinStride   = 0xA0;
constexpr uint64_t kVisTableEntrySize     = 0x10;
constexpr uint64_t kVisTableWordsOff      = 0x00;
constexpr uint64_t kVisTableDwordsOff     = 0x08;
constexpr uint64_t kVisTableBitsOff       = 0x0C;
constexpr uint32_t kVisDrawnBits          = 0x9u;
constexpr uint64_t kAnimLodTableOff       = 0x30;
constexpr uint64_t kAnimLodSlotMapOff     = 0x18;
constexpr uint32_t kAnimLodSlotStride     = 6;
constexpr uint8_t  kAnimLodSlotMax        = 21;
constexpr uint8_t  kAnimLodCompNone       = 0x1E;
constexpr uint64_t kAnimLodCompListOff    = 0xA0;
constexpr uint64_t kAnimLodCompFlags12Off = 0x12;
constexpr uint8_t  kAnimLodCompDeadBit    = 0x04;
constexpr uint64_t kAnimLodTargetOff      = 0x9A;
constexpr uint64_t kAnimLodBlendOff       = 0xA0;
constexpr uint64_t kAnimLodStateOff       = 0xA6;
constexpr uint64_t kAnimLodPendingVisOff  = 0xE2;
constexpr uint64_t kAnimLodActiveVisOff   = 0xE8;
constexpr uint8_t  kAnimLodVisBits        = 0x0B;
constexpr uint64_t kAnimLodSkipCountOff     = 0x116;
constexpr uint64_t kAnimLodFlagsOff         = 0x119;
constexpr uint8_t  kAnimLodForceFullBit     = 0x40;
constexpr uint64_t kTaskGraphCountOff       = 0x3C;
constexpr uint64_t kTaskGraphNodesOff       = 0x40;
constexpr uint64_t kVisGraphClearTaskIdxOff = 0x838;
constexpr uint64_t kTaskNodeFnOff           = 0x50;
constexpr uint64_t kTaskNodeHashOff         = 0xDC;
constexpr uint32_t kVisClearTaskHash        = 0x0692AC8Fu;
constexpr uint64_t kAttachExtChildOff       = 0x18;
constexpr uint64_t kAttachExtSiblingOff     = 0x20;
constexpr uint64_t kSubEntCountAOff         = 0x2C;
constexpr uint64_t kSubEntListAOff          = 0x30;
constexpr uint64_t kSubEntCountBOff         = 0x3C;
constexpr uint64_t kSubEntListBOff          = 0x40;
constexpr uint64_t kEntitySetMatrixVoff     = 0x178;

struct WorldAnimLodHookState {
    uint64_t target_entity;
    uint64_t lod_comp;
    uint32_t hits;
    uint32_t reasserted;
    uint32_t vis_reasserted;
    uint32_t vis_clear_hits;
    uint32_t inflight;
    uint32_t vis_clear_inflight;
    uint8_t  last_prev;
    uint8_t  vis_last_prev;
    uint8_t  lod_e2_prev;
    uint8_t  lod_e8_prev;
    uint8_t  lod_f119_prev;
    uint8_t  lod_cd116_prev;
};

struct WorldKeepAnimDiag {
    uint64_t target_entity;
    uint64_t comp6;
    uint64_t ped_flags;
    uint64_t lod_comp;
    uint64_t hook_slot;
    uint64_t hook_slot_val;
    uint64_t hook_orig;
    uint32_t hook_hits;
    uint32_t hook_reasserted;
    uint32_t vis_reasserted;
    uint32_t vis_clear_hits;
    uint8_t  comp6_before;
    uint8_t  comp6_after;
    uint8_t  ped_flags_before;
    uint8_t  ped_flags_after;
    uint8_t  hook_last_prev;
    uint8_t  vis_last_prev;
    uint8_t  lod_e2_prev;
    uint8_t  lod_e8_prev;
    uint8_t  lod_f119_prev;
    uint8_t  lod_cd116_prev;
    bool     hook_installed;
    bool     vis_clear_installed;
};

inline bool world_valid_ptr(uint64_t p) { return p >= 0x10000 && !(p >> 47); }

inline bool world_finite_f(float x) {
    uint32_t bits = 0;
    __builtin_memcpy(&bits, &x, sizeof bits);
    return (bits & 0x7F800000u) != 0x7F800000u;
}

inline bool world_valid_orthonormal_basis(const float right[4], const float fwd[4], const float up[4]) {
    if (!right || !fwd || !up) return false;
    for (int i = 0; i < 3; i++) {
        if (!world_finite_f(right[i]) || !world_finite_f(fwd[i]) || !world_finite_f(up[i])) return false;
    }
    auto dot3 = [](const float a[4], const float b[4]) {
        return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
    };
    const float r2 = dot3(right, right);
    const float f2 = dot3(fwd, fwd);
    const float u2 = dot3(up, up);
    if (r2 < 0.5f || r2 > 2.0f || f2 < 0.5f || f2 > 2.0f || u2 < 0.5f || u2 > 2.0f) return false;
    const float rf = dot3(right, fwd);
    const float ru = dot3(right, up);
    const float fu = dot3(fwd, up);
    if (rf < -0.25f || rf > 0.25f || ru < -0.25f || ru > 0.25f || fu < -0.25f || fu > 0.25f) return false;
    const float cx = right[1] * fwd[2] - right[2] * fwd[1];
    const float cy = right[2] * fwd[0] - right[0] * fwd[2];
    const float cz = right[0] * fwd[1] - right[1] * fwd[0];
    const float det = cx * up[0] + cy * up[1] + cz * up[2];
    return det > 0.5f && det < 2.0f;
}

template <class SetMatrixFn>
bool world_entity_apply_orientation(uint64_t real_entity, const float right[4], const float fwd[4], const float up[4],
                                    uint64_t expected_vfn, SetMatrixFn call_set_matrix) {
    if (!world_valid_ptr(real_entity) || !world_valid_orthonormal_basis(right, fwd, up)) return false;
    uint64_t vtable = 0;
    __builtin_memcpy(&vtable, reinterpret_cast<const void*>(real_entity), sizeof vtable);
    if (!world_valid_ptr(vtable)) return false;
    uint64_t vfn = 0;
    __builtin_memcpy(&vfn, reinterpret_cast<const void*>(vtable + kEntitySetMatrixVoff), sizeof vfn);
    if (!world_valid_ptr(vfn)) return false;
    if (expected_vfn && vfn != expected_vfn) return false;

    alignas(16) float mat[16];
    __builtin_memcpy(mat, reinterpret_cast<const void*>(real_entity + 0x40), sizeof mat);
    mat[0] = right[0]; mat[1] = right[1]; mat[2] = right[2];
    mat[4] = fwd[0];   mat[5] = fwd[1];   mat[6] = fwd[2];
    mat[8] = up[0];    mat[9] = up[1];    mat[10] = up[2];
    call_set_matrix(vfn, real_entity, mat);
    return true;
}

inline bool world_swap_fn_slot(uint64_t slot_va, uint64_t expected, uint64_t replacement) {
    if (!world_valid_ptr(slot_va) || !world_valid_ptr(expected) || !world_valid_ptr(replacement)) return false;
    uint64_t cur = expected;
    return __atomic_compare_exchange_n(reinterpret_cast<uint64_t*>(slot_va), &cur, replacement,
                                       false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

inline bool world_entity_mark_vis_drawn(uint64_t entity, uint64_t pool_table_va, uint64_t vis_table_va,
                                        uint8_t* prev_nibble_out = nullptr) {
    if (!world_valid_ptr(entity) || !world_valid_ptr(pool_table_va) || !world_valid_ptr(vis_table_va)) return false;
    uint8_t etype = 0;
    __builtin_memcpy(&etype, reinterpret_cast<const void*>(entity + kEntityTypeOff), sizeof etype);
    if (etype < kVisEntityTypeMin || etype > kVisEntityTypeMax) return false;

    uint64_t pool = 0;
    __builtin_memcpy(&pool, reinterpret_cast<const void*>(pool_table_va + static_cast<uint64_t>(etype) * 8u), sizeof pool);
    if (!world_valid_ptr(pool)) return false;

    uint64_t pool_base = 0;
    uint32_t stride = 0;
    __builtin_memcpy(&pool_base, reinterpret_cast<const void*>(pool + kEntityPoolBaseOff), sizeof pool_base);
    __builtin_memcpy(&stride, reinterpret_cast<const void*>(pool + kEntityPoolStrideOff), sizeof stride);
    if (!world_valid_ptr(pool_base) || stride < kEntityPoolMinStride || entity < pool_base) return false;

    const uint64_t delta = entity - pool_base;
    if ((delta % stride) != 0) return false;
    const uint64_t pool_idx = delta / stride;
    if (pool_idx > 0x0FFFFFFFull) return false;

    const uint64_t vis_entry = vis_table_va + static_cast<uint64_t>(etype) * kVisTableEntrySize;
    uint64_t words = 0;
    uint32_t dwords = 0;
    uint32_t bits = 0;
    __builtin_memcpy(&words, reinterpret_cast<const void*>(vis_entry + kVisTableWordsOff), sizeof words);
    __builtin_memcpy(&dwords, reinterpret_cast<const void*>(vis_entry + kVisTableDwordsOff), sizeof dwords);
    __builtin_memcpy(&bits, reinterpret_cast<const void*>(vis_entry + kVisTableBitsOff), sizeof bits);
    if (!world_valid_ptr(words) || dwords == 0) return false;

    const uint64_t bit_off = pool_idx * 4ull;
    const uint64_t word_idx = bit_off >> 5;
    if (word_idx >= dwords) return false;
    if (bits != 0 && bit_off + 3ull >= bits) return false;

    const uint32_t shift = static_cast<uint32_t>(bit_off & 0x1Cu);
    auto* const word_ptr = reinterpret_cast<uint32_t*>(words) + word_idx;
    const uint32_t prev_word = __atomic_fetch_or(word_ptr, kVisDrawnBits << shift, __ATOMIC_ACQ_REL);
    if (prev_nibble_out) *prev_nibble_out = static_cast<uint8_t>((prev_word >> shift) & 0xFu);
    return true;
}

template <class GetAnimPartFn>
uint64_t world_ped_resolve_anim_lod_comp(uint32_t entity_id, GetAnimPartFn get_anim_part, uint64_t slot_va) {
    if (entity_id == kNobody || !world_valid_ptr(slot_va)) return 0;
    const uint64_t container = get_anim_part(entity_id);
    if (!world_valid_ptr(container)) return 0;
    uint64_t lod_table = 0;
    __builtin_memcpy(&lod_table, reinterpret_cast<const void*>(container + kAnimLodTableOff), sizeof lod_table);
    if (!world_valid_ptr(lod_table)) return 0;
    uint8_t slot = 0;
    __builtin_memcpy(&slot, reinterpret_cast<const void*>(slot_va), sizeof slot);
    if (slot > kAnimLodSlotMax) return 0;

    const uint64_t slot_off = static_cast<uint64_t>(slot) * kAnimLodSlotStride;
    for (uint32_t k = 0; k < kAnimLodSlotStride; k++) {
        uint8_t idx = kAnimLodCompNone;
        __builtin_memcpy(&idx, reinterpret_cast<const void*>(lod_table + kAnimLodSlotMapOff + slot_off + k), sizeof idx);
        if (idx >= kAnimLodCompNone) continue;
        uint64_t comp = 0;
        __builtin_memcpy(&comp, reinterpret_cast<const void*>(lod_table + kAnimLodCompListOff + static_cast<uint64_t>(idx) * 8u), sizeof comp);
        if (!world_valid_ptr(comp)) continue;
        uint8_t flags12 = 0;
        __builtin_memcpy(&flags12, reinterpret_cast<const void*>(comp + kAnimLodCompFlags12Off), sizeof flags12);
        if (flags12 & kAnimLodCompDeadBit) continue;
        return comp;
    }
    return 0;
}

inline bool world_ped_force_anim_lod_comp(uint64_t comp,
                                          uint8_t* prev_e2 = nullptr,
                                          uint8_t* prev_e8 = nullptr,
                                          uint8_t* prev_f119 = nullptr,
                                          uint8_t* prev_cd116 = nullptr) {
    if (!world_valid_ptr(comp)) return false;
    uint8_t cd116 = 0;
    __builtin_memcpy(&cd116, reinterpret_cast<const void*>(comp + kAnimLodSkipCountOff), sizeof cd116);
    __atomic_store_n(reinterpret_cast<uint8_t*>(comp + kAnimLodTargetOff), uint8_t{0}, __ATOMIC_RELEASE);
    __atomic_store_n(reinterpret_cast<uint32_t*>(comp + kAnimLodBlendOff), uint32_t{0}, __ATOMIC_RELEASE);
    __atomic_store_n(reinterpret_cast<uint8_t*>(comp + kAnimLodStateOff), uint8_t{0}, __ATOMIC_RELEASE);
    const uint8_t pe2 = __atomic_fetch_or(reinterpret_cast<uint8_t*>(comp + kAnimLodPendingVisOff), kAnimLodVisBits, __ATOMIC_ACQ_REL);
    const uint8_t pe8 = __atomic_fetch_or(reinterpret_cast<uint8_t*>(comp + kAnimLodActiveVisOff), kAnimLodVisBits, __ATOMIC_ACQ_REL);
    const uint8_t pf119 = __atomic_fetch_or(reinterpret_cast<uint8_t*>(comp + kAnimLodFlagsOff), kAnimLodForceFullBit, __ATOMIC_ACQ_REL);
    if (prev_e2) *prev_e2 = pe2;
    if (prev_e8) *prev_e8 = pe8;
    if (prev_f119) *prev_f119 = pf119;
    if (prev_cd116) *prev_cd116 = cd116;
    return true;
}

template <class GetComp6Fn, class GetAnimPartFn, class OrigFn>
bool world_ped_anim_lod_dispatch(WorldAnimLodHookState* state, uint64_t lod_node,
                                 GetComp6Fn get_comp6, GetAnimPartFn get_anim_part,
                                 uint64_t pool_table_va, uint64_t vis_table_va,
                                 uint64_t anim_lod_slot_va, OrigFn orig) {
    if (!state) return orig(lod_node);
    __atomic_add_fetch(&state->inflight, 1u, __ATOMIC_ACQ_REL);
    const uint64_t target = __atomic_load_n(&state->target_entity, __ATOMIC_ACQUIRE);
    if (target && world_valid_ptr(lod_node)) {
        uint64_t holder = 0;
        __builtin_memcpy(&holder, reinterpret_cast<const void*>(lod_node + kPedLodNodeHolderOff), sizeof holder);
        if (world_valid_ptr(holder)) {
            uint64_t ent = 0;
            __builtin_memcpy(&ent, reinterpret_cast<const void*>(holder), sizeof ent);
            if (ent == target) {
                bool touched = false;
                uint8_t vis_prev = 0;
                if (world_entity_mark_vis_drawn(ent, pool_table_va, vis_table_va, &vis_prev)) {
                    touched = true;
                    __atomic_store_n(&state->vis_last_prev, vis_prev, __ATOMIC_RELAXED);
                    if (!(vis_prev & 0x1u))
                        __atomic_add_fetch(&state->vis_reasserted, 1u, __ATOMIC_RELAXED);
                }

                uint32_t eid = kNobody;
                __builtin_memcpy(&eid, reinterpret_cast<const void*>(ent + 0x9C), sizeof eid);
                if (eid != kNobody) {
                    const uint64_t comp6 = get_comp6(eid);
                    if (world_valid_ptr(comp6)) {
                        touched = true;
                        auto* const flag = reinterpret_cast<uint8_t*>(comp6 + kPedComp6AnimFlagOff);
                        const uint8_t prev = __atomic_fetch_or(flag, kPedComp6AnimKeepBit, __ATOMIC_ACQ_REL);
                        __atomic_store_n(&state->last_prev, prev, __ATOMIC_RELAXED);
                        if (!(prev & kPedComp6AnimKeepBit))
                            __atomic_add_fetch(&state->reasserted, 1u, __ATOMIC_RELAXED);
                    }

                    const uint64_t lod_comp = world_ped_resolve_anim_lod_comp(eid, get_anim_part, anim_lod_slot_va);
                    uint8_t pe2 = 0, pe8 = 0, pf119 = 0, pcd116 = 0;
                    if (lod_comp && world_ped_force_anim_lod_comp(lod_comp, &pe2, &pe8, &pf119, &pcd116)) {
                        touched = true;
                        __atomic_store_n(&state->lod_comp, lod_comp, __ATOMIC_RELAXED);
                        __atomic_store_n(&state->lod_e2_prev, pe2, __ATOMIC_RELAXED);
                        __atomic_store_n(&state->lod_e8_prev, pe8, __ATOMIC_RELAXED);
                        __atomic_store_n(&state->lod_f119_prev, pf119, __ATOMIC_RELAXED);
                        __atomic_store_n(&state->lod_cd116_prev, pcd116, __ATOMIC_RELAXED);
                    }
                }
                if (touched) __atomic_add_fetch(&state->hits, 1u, __ATOMIC_RELAXED);
            }
        }
    }
    const bool res = orig(lod_node);
    __atomic_sub_fetch(&state->inflight, 1u, __ATOMIC_ACQ_REL);
    return res;
}

template <class GetComp6Fn, class OrigFn>
bool world_ped_anim_lod_dispatch(WorldAnimLodHookState* state, uint64_t lod_node,
                                 GetComp6Fn get_comp6, OrigFn orig) {
    return world_ped_anim_lod_dispatch(
        state, lod_node, get_comp6, [](uint32_t) -> uint64_t { return 0; }, 0ull, 0ull, 0ull, orig);
}

inline uint64_t world_resolve_vis_clear_fn_slot(uint64_t vis_graph_ptr_va, uint64_t expected_fn,
                                                uint64_t alt_fn = 0) {
    if (!world_valid_ptr(vis_graph_ptr_va) || !world_valid_ptr(expected_fn)) return 0;
    uint64_t graph = 0;
    __builtin_memcpy(&graph, reinterpret_cast<const void*>(vis_graph_ptr_va), sizeof graph);
    if (!world_valid_ptr(graph)) return 0;

    uint32_t count = 0;
    uint64_t nodes = 0;
    uint32_t idx = 0;
    __builtin_memcpy(&count, reinterpret_cast<const void*>(graph + kTaskGraphCountOff), sizeof count);
    __builtin_memcpy(&nodes, reinterpret_cast<const void*>(graph + kTaskGraphNodesOff), sizeof nodes);
    __builtin_memcpy(&idx, reinterpret_cast<const void*>(graph + kVisGraphClearTaskIdxOff), sizeof idx);
    if (count == 0 || count > 0x400u || idx >= count || !world_valid_ptr(nodes)) return 0;

    uint64_t node = 0;
    __builtin_memcpy(&node, reinterpret_cast<const void*>(nodes + static_cast<uint64_t>(idx) * 8u), sizeof node);
    if (!world_valid_ptr(node)) return 0;

    uint32_t hash = 0;
    uint64_t cur_fn = 0;
    __builtin_memcpy(&hash, reinterpret_cast<const void*>(node + kTaskNodeHashOff), sizeof hash);
    __builtin_memcpy(&cur_fn, reinterpret_cast<const void*>(node + kTaskNodeFnOff), sizeof cur_fn);
    if (hash != kVisClearTaskHash) return 0;
    if (cur_fn != expected_fn && (!alt_fn || cur_fn != alt_fn)) return 0;
    return node + kTaskNodeFnOff;
}

template <class GetAnimPartFn, class OrigFn>
bool world_vis_clear_post_dispatch(WorldAnimLodHookState* state, uint64_t ctx,
                                   GetAnimPartFn get_anim_part,
                                   uint64_t pool_table_va, uint64_t vis_table_va,
                                   uint64_t anim_lod_slot_va, OrigFn orig) {
    if (!state) return orig(ctx);
    __atomic_add_fetch(&state->vis_clear_inflight, 1u, __ATOMIC_ACQ_REL);
    const bool res = orig(ctx);
    const uint64_t target = __atomic_load_n(&state->target_entity, __ATOMIC_ACQUIRE);
    if (target && world_valid_ptr(target)) {
        bool touched = false;
        uint8_t vis_prev = 0;
        if (world_entity_mark_vis_drawn(target, pool_table_va, vis_table_va, &vis_prev)) {
            touched = true;
            __atomic_store_n(&state->vis_last_prev, vis_prev, __ATOMIC_RELAXED);
            if (!(vis_prev & 0x1u))
                __atomic_add_fetch(&state->vis_reasserted, 1u, __ATOMIC_RELAXED);
        }
        uint32_t eid = kNobody;
        __builtin_memcpy(&eid, reinterpret_cast<const void*>(target + 0x9C), sizeof eid);
        if (eid != kNobody) {
            const uint64_t lod_comp = world_ped_resolve_anim_lod_comp(eid, get_anim_part, anim_lod_slot_va);
            uint8_t pe2 = 0, pe8 = 0, pf119 = 0, pcd116 = 0;
            if (lod_comp && world_ped_force_anim_lod_comp(lod_comp, &pe2, &pe8, &pf119, &pcd116)) {
                touched = true;
                __atomic_store_n(&state->lod_comp, lod_comp, __ATOMIC_RELAXED);
                __atomic_store_n(&state->lod_e2_prev, pe2, __ATOMIC_RELAXED);
                __atomic_store_n(&state->lod_e8_prev, pe8, __ATOMIC_RELAXED);
                __atomic_store_n(&state->lod_f119_prev, pf119, __ATOMIC_RELAXED);
                __atomic_store_n(&state->lod_cd116_prev, pcd116, __ATOMIC_RELAXED);
            }
        }
        if (touched) __atomic_add_fetch(&state->vis_clear_hits, 1u, __ATOMIC_RELAXED);
    }
    __atomic_sub_fetch(&state->vis_clear_inflight, 1u, __ATOMIC_ACQ_REL);
    return res;
}

inline void world_ped_apply_keep_anim(uint64_t comp6, uint64_t ped_flags, bool on) {
    if (world_valid_ptr(comp6)) {
        auto* const flag = reinterpret_cast<uint8_t*>(comp6 + kPedComp6AnimFlagOff);
        if (on) __atomic_or_fetch(flag, kPedComp6AnimKeepBit, __ATOMIC_ACQ_REL);
        else __atomic_and_fetch(flag, static_cast<uint8_t>(~kPedComp6AnimKeepBit), __ATOMIC_ACQ_REL);
    }
    if (world_valid_ptr(ped_flags)) {
        auto* const cfg = reinterpret_cast<uint8_t*>(ped_flags + kPedFlagsKeepAnimOff);
        if (on) __atomic_or_fetch(cfg, kPedFlagsKeepAnimBit, __ATOMIC_ACQ_REL);
        else __atomic_and_fetch(cfg, static_cast<uint8_t>(~kPedFlagsKeepAnimBit), __ATOMIC_ACQ_REL);
    }
}

template <class AttachFn, class SubEntFn>
uint32_t world_collect_attached_props(uint64_t root_entity, uint64_t* out, uint32_t room,
                                      AttachFn get_attach, SubEntFn get_subents) {
    if (!world_valid_ptr(root_entity) || !out || !room) return 0;
    constexpr uint32_t kMaxDepth = 4;
    constexpr uint32_t kMaxSubEnts = 64;
    constexpr uint32_t kMaxSiblings = 64;
    constexpr uint32_t kMaxQueue = 64;
    constexpr uint8_t  kTypeVehicle = 2;
    constexpr uint8_t  kTypePed = 3;
    auto read_u8  = [](uint64_t p) { uint8_t  v = 0; __builtin_memcpy(&v, reinterpret_cast<const void*>(p), sizeof v); return v; };
    auto read_u32 = [](uint64_t p) { uint32_t v = 0; __builtin_memcpy(&v, reinterpret_cast<const void*>(p), sizeof v); return v; };
    auto read_u64 = [](uint64_t p) { uint64_t v = 0; __builtin_memcpy(&v, reinterpret_cast<const void*>(p), sizeof v); return v; };

    uint32_t count = 0;
    uint64_t queue[kMaxQueue];
    uint8_t  depth[kMaxQueue];
    uint32_t qhead = 0, qtail = 0;
    queue[qtail] = root_entity;
    depth[qtail++] = 0;

    auto enqueue_child = [&](uint64_t child, uint8_t next_depth) {
        if (!world_valid_ptr(child) || child == root_entity) return;
        const uint8_t etype = read_u8(child + 0x30);
        if (etype == kTypePed || etype == kTypeVehicle) return;
        if (read_u32(child + 0x9C) == kNobody) return;
        for (uint32_t i = 0; i < count; i++)
            if (out[i] == child) return;
        if (count < room) out[count++] = child;
        if (next_depth < kMaxDepth && qtail < kMaxQueue) {
            queue[qtail] = child;
            depth[qtail++] = next_depth;
        }
    };

    while (qhead < qtail) {
        const uint64_t cur = queue[qhead];
        const uint8_t  d   = depth[qhead++];
        const uint32_t cur_id = read_u32(cur + 0x9C);
        if (cur_id == kNobody) continue;

        const uint64_t ext = get_attach(cur_id);
        if (world_valid_ptr(ext)) {
            uint64_t child = read_u64(ext + kAttachExtChildOff);
            uint32_t steps = 0;
            uint64_t seen_sib[kMaxSiblings];
            uint32_t seen_n = 0;
            while (world_valid_ptr(child) && steps++ < kMaxSiblings) {
                bool dup = false;
                for (uint32_t k = 0; k < seen_n; k++)
                    if (seen_sib[k] == child) { dup = true; break; }
                if (dup) break;
                seen_sib[seen_n++] = child;

                enqueue_child(child, static_cast<uint8_t>(d + 1));

                const uint32_t cid = read_u32(child + 0x9C);
                if (cid == kNobody) break;
                const uint64_t cext = get_attach(cid);
                if (!world_valid_ptr(cext)) break;
                child = read_u64(cext + kAttachExtSiblingOff);
            }
        }

        const uint64_t sub = get_subents(cur_id);
        if (world_valid_ptr(sub)) {
            const uint32_t cnt_a = read_u32(sub + kSubEntCountAOff);
            const uint64_t arr_a = read_u64(sub + kSubEntListAOff);
            if (cnt_a > 0 && cnt_a <= kMaxSubEnts && world_valid_ptr(arr_a)) {
                for (uint32_t i = 0; i < cnt_a; i++)
                    enqueue_child(read_u64(arr_a + static_cast<uint64_t>(i) * 8), static_cast<uint8_t>(d + 1));
            }
            const uint32_t cnt_b = read_u32(sub + kSubEntCountBOff);
            const uint64_t arr_b = read_u64(sub + kSubEntListBOff);
            if (cnt_b > 0 && cnt_b <= kMaxSubEnts && world_valid_ptr(arr_b)) {
                for (uint32_t i = 0; i < cnt_b; i++)
                    enqueue_child(read_u64(arr_b + static_cast<uint64_t>(i) * 8), static_cast<uint8_t>(d + 1));
            }
        }
    }
    return count;
}

bool world_update_render_mask(uint64_t real_entity);
uint32_t world_entity_attached_props(uint64_t real_entity, uint64_t* out, uint32_t room);
bool world_ped_keep_anim(uint32_t entity_id, bool on);
bool world_ped_keep_anim_target(uint64_t real_entity);
void world_ped_keep_anim_uninstall();
WorldKeepAnimDiag world_ped_keep_anim_diag();
bool world_ped_flight_step(uint64_t real_entity, const float cmd_vel[4], bool set_in_air);
void world_ped_flight_end(uint64_t real_entity);
bool world_entity_set_orientation(uint64_t real_entity, const float right[4], const float fwd[4], const float up[4]);
uint64_t world_ui_mgr();

}
