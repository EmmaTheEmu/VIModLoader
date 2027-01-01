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

// Verified PS5 01.003.001 ECS component offsets:
// - Ped comp6 (0x723780): +0x210..+0x213 is uint32_t anim/LOD flags (bit 0x04 at +0x213 = 0x04000000,
//   checked by 0x721a90 @ 0x721eb4 & 0x5ddfca6; cleared every frame by 0x5cfd269 via mask 0xb44bb30 =
//   0xeb07ffffffffffff; set by native 0x545b9df63bf0c37a @ 0x6f88d3d).
//   +0x218 is a 64-bit pointer returned by 0x725510 (NEVER touch +0x218..+0x21F!).
// - Ped anim/LOD callback slot: .bss 0xe959098 (cb[2] in 0xe959028+0x60) -> 0x721a90 (sole ref in eboot;
//   dispatched by 0x54e8e0 as bool(uint64_t lod_node), with entity at *(*(lod_node + 0x40))).
// - Ped flags (0x45b6a0): +0x4C bit 0x80 is persistent always-update config flag (0x6f88d25 / 0x48e3c95).
// - Attachment ext (0x413850): +0x18 m_AttachChild, +0x20 m_AttachSibling (0x492d8a9 / 0x5d77bd6).
// - Sub-entities (0x55e800): +0x2C/+0x30 array A, +0x3C/+0x40 array B (0x907ccf / 0x6e81904).
constexpr uint64_t kPedComp6AnimFlagOff = 0x213;
constexpr uint8_t  kPedComp6AnimKeepBit = 0x04;
constexpr uint64_t kPedFlagsKeepAnimOff = 0x4C;
constexpr uint8_t  kPedFlagsKeepAnimBit = 0x80;
constexpr uint64_t kPedLodNodeHolderOff = 0x40;
constexpr uint64_t kAttachExtChildOff   = 0x18;
constexpr uint64_t kAttachExtSiblingOff = 0x20;
constexpr uint64_t kSubEntCountAOff     = 0x2C;
constexpr uint64_t kSubEntListAOff      = 0x30;
constexpr uint64_t kSubEntCountBOff     = 0x3C;
constexpr uint64_t kSubEntListBOff      = 0x40;

struct WorldAnimLodHookState {
    uint64_t target_entity;
    uint32_t hits;
    uint32_t reasserted;
    uint32_t inflight;
    uint8_t  last_prev;
};

struct WorldKeepAnimDiag {
    uint64_t target_entity;
    uint64_t comp6;
    uint64_t ped_flags;
    uint64_t hook_slot;
    uint64_t hook_slot_val;
    uint64_t hook_orig;
    uint32_t hook_hits;
    uint32_t hook_reasserted;
    uint8_t  comp6_before;
    uint8_t  comp6_after;
    uint8_t  ped_flags_before;
    uint8_t  ped_flags_after;
    uint8_t  hook_last_prev;
    bool     hook_installed;
};

inline bool world_valid_ptr(uint64_t p) { return p >= 0x10000 && !(p >> 47); }

inline bool world_swap_fn_slot(uint64_t slot_va, uint64_t expected, uint64_t replacement) {
    if (!world_valid_ptr(slot_va) || !world_valid_ptr(expected) || !world_valid_ptr(replacement)) return false;
    uint64_t cur = expected;
    return __atomic_compare_exchange_n(reinterpret_cast<uint64_t*>(slot_va), &cur, replacement,
                                       false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

template <class GetComp6Fn, class OrigFn>
bool world_ped_anim_lod_dispatch(WorldAnimLodHookState* state, uint64_t lod_node,
                                 GetComp6Fn get_comp6, OrigFn orig) {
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
                uint32_t eid = kNobody;
                __builtin_memcpy(&eid, reinterpret_cast<const void*>(ent + 0x9C), sizeof eid);
                if (eid != kNobody) {
                    const uint64_t comp6 = get_comp6(eid);
                    if (world_valid_ptr(comp6)) {
                        auto* const flag = reinterpret_cast<uint8_t*>(comp6 + kPedComp6AnimFlagOff);
                        const uint8_t prev = __atomic_fetch_or(flag, kPedComp6AnimKeepBit, __ATOMIC_ACQ_REL);
                        __atomic_store_n(&state->last_prev, prev, __ATOMIC_RELAXED);
                        __atomic_add_fetch(&state->hits, 1u, __ATOMIC_RELAXED);
                        if (!(prev & kPedComp6AnimKeepBit))
                            __atomic_add_fetch(&state->reasserted, 1u, __ATOMIC_RELAXED);
                    }
                }
            }
        }
    }
    const bool res = orig(lod_node);
    __atomic_sub_fetch(&state->inflight, 1u, __ATOMIC_ACQ_REL);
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
uint64_t world_ui_mgr();

}
