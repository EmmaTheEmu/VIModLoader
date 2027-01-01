#include "world.h"

#include <string.h>

#include "shelf.h"

#ifdef VP_PS5
#include "host_world.h"
#endif

namespace vp {
namespace {

WorldGame g_game;

template <class T> T at(uint64_t p) { T v; memcpy(&v, reinterpret_cast<const void*>(p), sizeof v); return v; }
template <class F> F* fn(uint64_t p) { return reinterpret_cast<F*>(p); }
bool pointer(uint64_t p) { return p >= 0x10000 && !(p >> 47); }

constexpr uint64_t kEntityNumber = 0x9C, kIsClass = 0x10;
uint64_t object_of(const WorldRef& who) {
    if (!g_game.entity_object || !who.a) return 0;
    const WorldRef copy = who;
    const uint64_t object = fn<uint64_t(const WorldRef*)>(g_game.entity_object)(&copy);
    return pointer(object) ? object : 0;
}

constexpr uint64_t kKit = 0x2E0, kPartCount = 0x304, kPartList = 0x308;
constexpr uint64_t kItemAbout = 0x10, kItemAlone = 0x19, kItemNumber = 0x1C, kAboutSlot = 0x0C;
constexpr uint32_t kMostParts = 1024;
struct List { uint64_t file, items; uint32_t count; };
bool parts_of(uint32_t entity, List* out) {
    if (!g_game.vehicle_parts || entity == kNobody) return false;
    out->file = fn<uint64_t(uint32_t)>(g_game.vehicle_parts)(entity);
    if (!pointer(out->file)) return false;
    out->count = at<uint32_t>(out->file + kPartCount);
    out->items = at<uint64_t>(out->file + kPartList);
    return out->count <= kMostParts && (!out->count || pointer(out->items));
}
VehiclePart part_of(uint64_t item) {
    if (!pointer(item)) return {};
    const uint64_t about = at<uint64_t>(item + kItemAbout);
    return {at<uint32_t>(item + kItemNumber), pointer(about) ? at<uint32_t>(about + kAboutSlot) : 0, about, at<uint8_t>(item + kItemAlone)};
}
VehiclePart part_at(const List& l, uint32_t i) { return part_of(at<uint64_t>(l.items + i * 8)); }

constexpr uint32_t kMostInKit = 4096;
uint64_t catalog_item(const ShelfPlaces& c, uint32_t i) {
    const uint32_t place = at<uint32_t>(c.places + uint64_t{i} * 4);
    return place && at<uint8_t>(c.base + place + kItemAlone) == 1 ? c.base + place : 0;
}
uint64_t find_item(uint64_t pointer_at, uint32_t number) {
    const uint64_t item = shelf_find(pointer_at, number);
    return item && at<uint8_t>(item + kItemAlone) == 1 ? item : 0;
}

struct Loose {
    uint8_t* mark[kMostParts];
    uint8_t was[kMostParts];
    uint32_t count = 0;
    void set(uint64_t item) {
        if (!pointer(item) || count == kMostParts || at<uint8_t>(item + kItemAlone) == 1) return;
        mark[count] = reinterpret_cast<uint8_t*>(item + kItemAlone), was[count] = *mark[count];
        *mark[count++] = 1;
    }
    ~Loose() { while (count) count--, *mark[count] = was[count]; }
};

struct Span { uint64_t first; uint32_t count; };
Span span_at(uint64_t p, uint64_t count, uint64_t list) {
    const Span s = {at<uint64_t>(p + list), at<uint32_t>(p + count)};
    return pointer(s.first) && s.count <= kMostInKit ? s : Span{0, 0};
}
Span slots_of(uint64_t set) { const uint64_t about = at<uint64_t>(set + kItemAbout); return pointer(about) ? span_at(about, 0x14, 0x18) : Span{0, 0}; }
Span items_of(uint64_t set) { const uint64_t about = at<uint64_t>(set + kItemAbout); return pointer(about) ? span_at(about, 0x24, 0x28) : Span{0, 0}; }
bool has(const Span& s, uint32_t v) {
    for (uint32_t i = 0; i < s.count; i++)
        if (at<uint32_t>(s.first + i * 4) == v) return true;
    return false;
}
template <class F> void each_in(const Span& list, F f) {
    for (uint32_t i = 0; i < list.count; i++)
        if (const uint64_t one = at<uint64_t>(list.first + i * 8); pointer(one)) f(one);
}
Span kit_groups(uint64_t kit) { return span_at(kit, 0x4C, 0x50); }
Span kit_sets(uint64_t kit) { return span_at(kit, 0x5C, 0x60); }
Span group_sets(uint64_t group) { return span_at(group, 0x2C, 0x30); }
uint64_t kit_of(uint32_t entity) {
    List l;
    return parts_of(entity, &l) ? find_item(g_game.kit_catalog, at<uint32_t>(l.file + kKit)) : 0;
}
struct Few {
    uint32_t* out;
    uint32_t room, count;
    void add(uint32_t v) {
        for (uint32_t i = 0; i < count && i < room; i++) if (out[i] == v) return;
        if (count < room) out[count] = v;
        count++;
    }
};

struct Locked {
    Locked() { fn<void(uint64_t)>(g_game.lock_take)(g_game.police_lock); }
    ~Locked() { fn<void(uint64_t)>(g_game.lock_release)(g_game.police_lock); }
    Locked(const Locked&) = delete;
    Locked& operator=(const Locked&) = delete;
};
constexpr uint64_t kPoliceTable = 0x58, kGroup = 0x110, kInGroup = 16;
constexpr uint8_t kEmpty = 0x80;
constexpr uint32_t kMostGroups = 64, kMostInList = 8;

template <class F> bool each(uint64_t table, F f) {
    const uint32_t groups = at<uint32_t>(table);
    const uint64_t first = at<uint64_t>(table + 8);
    if (groups > kMostGroups || (groups && !pointer(first))) return true;
    for (uint32_t i = 0; i < groups * kInGroup; i++) {
        const uint64_t group = first + i / kInGroup * kGroup, k = i % kInGroup;
        if (at<uint8_t>(group + k) == kEmpty) continue;
        const uint64_t value = at<uint64_t>(group + kInGroup + k * 16 + 8);
        if (pointer(value) && !f(value)) return false;
    }
    return true;
}
template <class F> void each_file(uint64_t police, F f) {
    each(police + kPoliceTable, [&](uint64_t about) {
        return each(about, [&](uint64_t list) {
            const uint32_t n = at<uint32_t>(list + 4);
            const uint64_t files = at<uint64_t>(list + 8);
            for (uint32_t i = 0; pointer(files) && i < n && i < kMostInList; i++) {
                const uint64_t file = at<uint64_t>(files + i * 8);
                if (pointer(file) && !f(file)) return false;
            }
            return true;
        });
    });
}
uint64_t police_of(uint32_t entity) {
    if (!g_game.police_of || entity == kNobody) return 0;
    const uint64_t police = fn<uint64_t(uint32_t)>(g_game.police_of)(entity);
    return pointer(police) ? police : 0;
}
WorldKeepAnimDiag g_keep_anim_last{};
#if defined(VP_PS5) && defined(VP_WORLD_PED_ANIM_HOOK_SLOT) && defined(VP_WORLD_PED_ANIM_HOOK_ORIG) && defined(VP_WORLD_PED_ANIM_COMP6)
WorldAnimLodHookState g_anim_lod_hook{};
uint32_t g_anim_lod_hook_installed = 0;
uint32_t g_vis_clear_hook_installed = 0;

void load_ped_vis_lod_vas(uint64_t* va_pool, uint64_t* va_vis, uint64_t* va_anim_part, uint64_t* va_lod_slot) {
    uint64_t pool = 0, vis = 0, anim_part = 0, lod_slot = 0;
#if defined(VP_WORLD_ENTITY_POOL_TABLE)
    pool = VP_WORLD_ENTITY_POOL_TABLE;
#endif
#if defined(VP_WORLD_VIS_BITSET_TABLE)
    vis = VP_WORLD_VIS_BITSET_TABLE;
#endif
#if defined(VP_WORLD_ENTITY_ANIM_PART)
    anim_part = VP_WORLD_ENTITY_ANIM_PART;
#endif
#if defined(VP_WORLD_ANIM_LOD_SLOT)
    lod_slot = VP_WORLD_ANIM_LOD_SLOT;
#endif
    __asm__("" : "+r"(pool), "+r"(vis), "+r"(anim_part), "+r"(lod_slot));
    *va_pool = pool;
    *va_vis = vis;
    *va_anim_part = anim_part;
    *va_lod_slot = lod_slot;
}

void load_vis_clear_vas(uint64_t* va_vis_graph, uint64_t* va_vis_clear_orig) {
    uint64_t graph = 0, orig = 0;
#if defined(VP_WORLD_VIS_GRAPH)
    graph = VP_WORLD_VIS_GRAPH;
#endif
#if defined(VP_WORLD_VIS_CLEAR_TASK_ORIG)
    orig = VP_WORLD_VIS_CLEAR_TASK_ORIG;
#endif
    __asm__("" : "+r"(graph), "+r"(orig));
    *va_vis_graph = graph;
    *va_vis_clear_orig = orig;
}

bool on_ped_anim_lod(uint64_t lod_node) {
    uint64_t va_comp6 = VP_WORLD_PED_ANIM_COMP6;
    uint64_t va_orig = VP_WORLD_PED_ANIM_HOOK_ORIG;
    __asm__("" : "+r"(va_comp6), "+r"(va_orig));
    uint64_t va_pool = 0, va_vis = 0, va_anim_part = 0, va_lod_slot = 0;
    load_ped_vis_lod_vas(&va_pool, &va_vis, &va_anim_part, &va_lod_slot);
    const auto get_comp6 = [va_comp6](uint32_t eid) -> uint64_t {
        return va_comp6 ? fn<uint64_t(uint32_t)>(va_comp6)(eid) : 0;
    };
    const auto get_anim_part = [va_anim_part](uint32_t eid) -> uint64_t {
        return va_anim_part ? fn<uint64_t(uint32_t)>(va_anim_part)(eid) : 0;
    };
    const auto orig = [va_orig](uint64_t node) -> bool {
        return va_orig ? fn<bool(uint64_t)>(va_orig)(node) : false;
    };
    return world_ped_anim_lod_dispatch(&g_anim_lod_hook, lod_node, get_comp6, get_anim_part,
                                       va_pool, va_vis, va_lod_slot, orig);
}

bool on_vis_clear_task(uint64_t ctx) {
    uint64_t va_vis_graph = 0, va_vis_clear_orig = 0;
    load_vis_clear_vas(&va_vis_graph, &va_vis_clear_orig);
    (void)va_vis_graph;
    uint64_t va_pool = 0, va_vis = 0, va_anim_part = 0, va_lod_slot = 0;
    load_ped_vis_lod_vas(&va_pool, &va_vis, &va_anim_part, &va_lod_slot);
    const auto get_anim_part = [va_anim_part](uint32_t eid) -> uint64_t {
        return va_anim_part ? fn<uint64_t(uint32_t)>(va_anim_part)(eid) : 0;
    };
    const auto orig = [va_vis_clear_orig](uint64_t c) -> bool {
        return va_vis_clear_orig ? fn<bool(uint64_t)>(va_vis_clear_orig)(c) : false;
    };
    return world_vis_clear_post_dispatch(&g_anim_lod_hook, ctx, get_anim_part,
                                         va_pool, va_vis, va_lod_slot, orig);
}
#endif
}

void world_install(const WorldGame& game) {
    g_game = game;
    shelf_install({{game.item_catalog, game.kit_catalog, game.colour_catalog}, game.item_base});
}

uint64_t world_thing(const WorldRef& who) { return object_of(who); }
uint32_t world_entity(const WorldRef& who) {
    const uint64_t object = object_of(who);
    return object ? at<uint32_t>(object + kEntityNumber) : kNobody;
}
uint64_t world_object(const WorldRef& who, uint32_t what) {
    const uint64_t object = object_of(who);
    if (!object) return 0;
    const uint64_t is = at<uint64_t>(at<uint64_t>(object) + kIsClass);
    return fn<bool(uint64_t, uint32_t)>(is)(object, what) ? object : 0;
}
uint32_t world_vehicle(const WorldRef& who) {
    const uint64_t object = world_object(who, g_game.vehicle_class);
    return object ? at<uint32_t>(object + kEntityNumber) : kNobody;
}

bool world_vehicle_parts(uint32_t entity, VehicleParts* info, VehiclePart* out, uint32_t room) {
    List l;
    if (!parts_of(entity, &l)) return false;
    *info = {at<uint32_t>(l.file + kKit), l.count};
    for (uint32_t i = 0; i < l.count && i < room; i++) out[i] = part_at(l, i);
    return true;
}
uint32_t world_vehicle_part(uint32_t entity, uint32_t slot) {
    List l;
    if (!slot || !parts_of(entity, &l)) return 0;
    for (uint32_t i = 0; i < l.count; i++) {
        const VehiclePart p = part_at(l, i);
        if (p.slot == slot) return p.item;
    }
    return 0;
}

bool world_vehicle_fit(uint32_t entity, uint32_t item, uint32_t how, uint8_t also) {
    List l;
    const uint64_t what = g_game.fit_part && parts_of(entity, &l) ? find_item(g_game.item_catalog, item) : 0;
    if (!what) return false;
    fn<void(uint64_t, uint64_t, uint32_t, uint32_t)>(g_game.fit_part)(l.file, what, how, also);
    return true;
}
bool world_vehicle_unfit(uint32_t entity, uint32_t item) {
    List l;
    if (!g_game.unfit_part || !parts_of(entity, &l) || !find_item(g_game.item_catalog, item)) return false;
    fn<void(uint64_t, uint32_t, uint32_t)>(g_game.unfit_part)(l.file, item, 0);
    return true;
}
bool world_vehicle_add(uint32_t entity, uint32_t item) {
    List l;
    const uint64_t what = g_game.fit_part && parts_of(entity, &l) ? shelf_find(g_game.item_catalog, item) : 0;
    if (!what) return false;
    const uint8_t expand = at<uint8_t>(what + kItemAlone) == 1;
    Loose loose;
    for (uint32_t i = 0; i < l.count; i++) loose.set(at<uint64_t>(l.items + i * 8));
    fn<void(uint64_t, uint64_t, uint32_t, uint32_t)>(g_game.fit_part)(l.file, what, 0, expand);
    return true;
}
bool world_vehicle_remove(uint32_t entity, uint32_t item) {
    List l;
    const uint64_t what = g_game.unfit_part && parts_of(entity, &l) ? shelf_find(g_game.item_catalog, item) : 0;
    if (!what) return false;
    Loose loose;
    loose.set(what);
    fn<void(uint64_t, uint32_t, uint32_t)>(g_game.unfit_part)(l.file, item, 0);
    return true;
}
bool world_vehicle_takes(uint32_t entity, uint32_t item) {
    const uint32_t slot = part_of(find_item(g_game.item_catalog, item)).slot;
    const uint64_t kit = slot ? kit_of(entity) : 0;
    if (!kit) return false;
    bool found = false;
    const auto look = [&](uint64_t set) { found = found || (has(slots_of(set), slot) && has(items_of(set), item)); };
    each_in(kit_groups(kit), [&](uint64_t group) { if (has(slots_of(group), slot)) each_in(group_sets(group), look); });
    each_in(kit_sets(kit), look);
    return found;
}
uint32_t world_vehicle_slots(uint32_t entity, uint32_t* out, uint32_t room) {
    Few few = {out, room, 0};
    const auto add = [&](uint64_t set) {
        const Span s = slots_of(set);
        for (uint32_t i = 0; i < s.count; i++) few.add(at<uint32_t>(s.first + i * 4));
    };
    if (const uint64_t kit = kit_of(entity)) each_in(kit_groups(kit), add), each_in(kit_sets(kit), add);
    return few.count;
}
uint32_t world_vehicle_choices(uint32_t entity, uint32_t slot, uint32_t* out, uint32_t room) {
    Few few = {out, room, 0};
    const auto add = [&](uint64_t set) {
        if (!has(slots_of(set), slot)) return;
        const Span s = items_of(set);
        for (uint32_t i = 0; i < s.count; i++) {
            const uint32_t number = at<uint32_t>(s.first + i * 4);
            if (part_of(find_item(g_game.item_catalog, number)).slot == slot) few.add(number);
        }
    };
    const uint64_t kit = slot ? kit_of(entity) : 0;
    if (!kit) return 0;
    each_in(kit_groups(kit), [&](uint64_t group) { if (has(slots_of(group), slot)) each_in(group_sets(group), add); });
    each_in(kit_sets(kit), add);
    return few.count;
}
CatalogStates world_catalogs() { return {shelf_state(g_game.item_catalog), shelf_state(g_game.kit_catalog), shelf_state(g_game.colour_catalog)}; }
uint64_t world_all_parts_id() {
    ShelfPlaces c;
    return shelf_places(g_game.item_catalog, &c) ? c.places : 0;
}
uint32_t world_all_parts(VehiclePart* out, uint32_t room) {
    ShelfPlaces c;
    uint32_t n = 0;
    if (!shelf_places(g_game.item_catalog, &c)) return 0;
    for (uint32_t i = 0; i < c.count; i++) {
        const uint64_t item = catalog_item(c, i);
        if (!item) continue;
        if (out && n < room) out[n] = part_of(item);
        n++;
    }
    return n;
}

uint64_t world_script_heap() { return g_game.script_heap ? at<uint64_t>(g_game.script_heap) : 0; }
uint64_t world_script_heap_size() { return g_game.script_heap_size; }
uint64_t world_script_list_type() { return g_game.script_list_type; }
uint8_t* world_weather() { return reinterpret_cast<uint8_t*>(g_game.weather); }

bool world_police_files(uint32_t entity, PoliceFiles* out) {
    out->count = 0;
    const uint64_t police = police_of(entity);
    if (!police) return false;
    const Locked locked;
    each_file(police, [&](uint64_t file) {
        out->id[out->count] = file;
        memcpy(out->data[out->count], reinterpret_cast<const void*>(file), kPoliceFile);
        return ++out->count < kPoliceFiles;
    });
    return true;
}
bool world_police_change(uint32_t entity, uint64_t id, uint32_t where, uint32_t was, uint32_t now) {
    const uint64_t police = police_of(entity);
    if (!police || where % 4 || where >= kPoliceFile) return false;
    const Locked locked;
    bool done = false;
    each_file(police, [&](uint64_t file) {
        if (file != id) return true;
        done = __sync_bool_compare_and_swap(reinterpret_cast<uint32_t*>(file + where), was, now);
        return false;
    });
    return done;
}

bool world_update_render_mask(uint64_t real_entity) {
#if defined(VP_PS5) && defined(VP_WORLD_UPDATE_RENDER_MASK)
    uint64_t va = VP_WORLD_UPDATE_RENDER_MASK;
    if (!va || !pointer(real_entity)) return false;
    __asm__("" : "+r"(va));
    fn<void(uint64_t)>(va)(real_entity);
    return true;
#else
    (void)real_entity;
    return false;
#endif
}

uint32_t world_entity_attached_props(uint64_t real_entity, uint64_t* out, uint32_t room) {
#if defined(VP_PS5)
    uint64_t va_attach = 0;
#if defined(VP_WORLD_ENTITY_ATTACH)
    va_attach = VP_WORLD_ENTITY_ATTACH;
#endif
    uint64_t va_sub = 0;
#if defined(VP_WORLD_ENTITY_SUBENTITIES)
    va_sub = VP_WORLD_ENTITY_SUBENTITIES;
#endif
    if ((!va_attach && !va_sub) || !pointer(real_entity) || !out || !room) return 0;
    __asm__("" : "+r"(va_attach), "+r"(va_sub));
    const auto get_attach = [va_attach](uint32_t eid) -> uint64_t {
        return va_attach ? fn<uint64_t(uint32_t)>(va_attach)(eid) : 0;
    };
    const auto get_sub = [va_sub](uint32_t eid) -> uint64_t {
        return va_sub ? fn<uint64_t(uint32_t)>(va_sub)(eid) : 0;
    };
    return world_collect_attached_props(real_entity, out, room, get_attach, get_sub);
#else
    (void)real_entity;
    (void)out;
    (void)room;
    return 0;
#endif
}

bool world_ped_keep_anim(uint32_t entity_id, bool on) {
#if defined(VP_PS5) && defined(VP_WORLD_PED_ANIM_COMP6)
    if (entity_id == kNobody) return false;
    uint64_t comp6 = 0;
    uint64_t va = VP_WORLD_PED_ANIM_COMP6;
    if (va) {
        __asm__("" : "+r"(va));
        comp6 = fn<uint64_t(uint32_t)>(va)(entity_id);
        if (!pointer(comp6)) comp6 = 0;
    }
    uint64_t ped_flags = 0;
#if defined(VP_WORLD_PED_FLAGS)
    uint64_t va_flags = VP_WORLD_PED_FLAGS;
    if (va_flags) {
        __asm__("" : "+r"(va_flags));
        ped_flags = fn<uint64_t(uint32_t)>(va_flags)(entity_id);
        if (!pointer(ped_flags)) ped_flags = 0;
    }
#endif
    if (!comp6 && !ped_flags) return false;
    const uint8_t c_before = comp6 ? at<uint8_t>(comp6 + kPedComp6AnimFlagOff) : 0;
    const uint8_t f_before = ped_flags ? at<uint8_t>(ped_flags + kPedFlagsKeepAnimOff) : 0;
    world_ped_apply_keep_anim(comp6, ped_flags, on);
    const uint8_t c_after = comp6 ? at<uint8_t>(comp6 + kPedComp6AnimFlagOff) : 0;
    const uint8_t f_after = ped_flags ? at<uint8_t>(ped_flags + kPedFlagsKeepAnimOff) : 0;
    g_keep_anim_last.comp6 = comp6;
    g_keep_anim_last.ped_flags = ped_flags;
    g_keep_anim_last.comp6_before = c_before;
    g_keep_anim_last.comp6_after = c_after;
    g_keep_anim_last.ped_flags_before = f_before;
    g_keep_anim_last.ped_flags_after = f_after;
    return true;
#else
    (void)entity_id;
    (void)on;
    return false;
#endif
}

bool world_ped_keep_anim_target(uint64_t real_entity) {
    if (real_entity && !pointer(real_entity)) return false;
#if defined(VP_PS5) && defined(VP_WORLD_PED_ANIM_HOOK_SLOT) && defined(VP_WORLD_PED_ANIM_HOOK_ORIG) && defined(VP_WORLD_PED_ANIM_COMP6)
    uint64_t va_slot = VP_WORLD_PED_ANIM_HOOK_SLOT;
    uint64_t va_orig = VP_WORLD_PED_ANIM_HOOK_ORIG;
    uint64_t va_comp6 = VP_WORLD_PED_ANIM_COMP6;
    __asm__("" : "+r"(va_slot), "+r"(va_orig), "+r"(va_comp6));
    if (!va_slot || !va_orig || !va_comp6) return false;

    if (!real_entity) {
        __atomic_store_n(&g_anim_lod_hook.target_entity, uint64_t{0}, __ATOMIC_RELEASE);
        return __atomic_load_n(&g_anim_lod_hook_installed, __ATOMIC_ACQUIRE) != 0u;
    }

    const uint64_t prev_target = __atomic_load_n(&g_anim_lod_hook.target_entity, __ATOMIC_ACQUIRE);
    if (prev_target != real_entity) {
        __atomic_store_n(&g_anim_lod_hook.lod_comp, uint64_t{0}, __ATOMIC_RELAXED);
        __atomic_store_n(&g_anim_lod_hook.hits, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&g_anim_lod_hook.reasserted, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&g_anim_lod_hook.vis_reasserted, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&g_anim_lod_hook.vis_clear_hits, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&g_anim_lod_hook.last_prev, uint8_t{0}, __ATOMIC_RELAXED);
        __atomic_store_n(&g_anim_lod_hook.vis_last_prev, uint8_t{0}, __ATOMIC_RELAXED);
        __atomic_store_n(&g_anim_lod_hook.lod_e2_prev, uint8_t{0}, __ATOMIC_RELAXED);
        __atomic_store_n(&g_anim_lod_hook.lod_e8_prev, uint8_t{0}, __ATOMIC_RELAXED);
        __atomic_store_n(&g_anim_lod_hook.lod_f119_prev, uint8_t{0}, __ATOMIC_RELAXED);
        __atomic_store_n(&g_anim_lod_hook.lod_cd116_prev, uint8_t{0}, __ATOMIC_RELAXED);
    }
    __atomic_store_n(&g_anim_lod_hook.target_entity, real_entity, __ATOMIC_RELEASE);

    if (__atomic_load_n(&g_anim_lod_hook_installed, __ATOMIC_ACQUIRE) == 0u) {
        const uint64_t rep = reinterpret_cast<uint64_t>(&on_ped_anim_lod);
        if (world_swap_fn_slot(va_slot, va_orig, rep) || at<uint64_t>(va_slot) == rep) {
            __atomic_store_n(&g_anim_lod_hook_installed, 1u, __ATOMIC_RELEASE);
        }
    }

    if (__atomic_load_n(&g_vis_clear_hook_installed, __ATOMIC_ACQUIRE) == 0u) {
        uint64_t va_vis_graph = 0, va_vis_clear_orig = 0;
        load_vis_clear_vas(&va_vis_graph, &va_vis_clear_orig);
        const uint64_t rep_vis = reinterpret_cast<uint64_t>(&on_vis_clear_task);
        const uint64_t vis_slot = world_resolve_vis_clear_fn_slot(va_vis_graph, va_vis_clear_orig, rep_vis);
        if (vis_slot && (world_swap_fn_slot(vis_slot, va_vis_clear_orig, rep_vis) || at<uint64_t>(vis_slot) == rep_vis)) {
            __atomic_store_n(&g_vis_clear_hook_installed, 1u, __ATOMIC_RELEASE);
        }
    }

    // Immediately assert visibility bitset + anim_lod_comp so there is zero gap before the next cb[0] pass.
    uint64_t va_pool = 0, va_vis = 0, va_anim_part = 0, va_lod_slot = 0;
    load_ped_vis_lod_vas(&va_pool, &va_vis, &va_anim_part, &va_lod_slot);
    uint8_t vis_prev = 0;
    if (world_entity_mark_vis_drawn(real_entity, va_pool, va_vis, &vis_prev)) {
        g_keep_anim_last.vis_last_prev = vis_prev;
    }
    const uint32_t eid = at<uint32_t>(real_entity + kEntityNumber);
    if (eid != kNobody && va_anim_part && va_lod_slot) {
        const auto get_anim_part = [va_anim_part](uint32_t id) -> uint64_t {
            return fn<uint64_t(uint32_t)>(va_anim_part)(id);
        };
        const uint64_t lod_comp = world_ped_resolve_anim_lod_comp(eid, get_anim_part, va_lod_slot);
        uint8_t pe2 = 0, pe8 = 0, pf119 = 0, pcd116 = 0;
        if (lod_comp && world_ped_force_anim_lod_comp(lod_comp, &pe2, &pe8, &pf119, &pcd116)) {
            g_keep_anim_last.lod_comp = lod_comp;
            g_keep_anim_last.lod_e2_prev = pe2;
            g_keep_anim_last.lod_e8_prev = pe8;
            g_keep_anim_last.lod_f119_prev = pf119;
            g_keep_anim_last.lod_cd116_prev = pcd116;
        }
    }
    return __atomic_load_n(&g_anim_lod_hook_installed, __ATOMIC_ACQUIRE) != 0u;
#else
    (void)real_entity;
    return false;
#endif
}

void world_ped_keep_anim_uninstall() {
#if defined(VP_PS5) && defined(VP_WORLD_PED_ANIM_HOOK_SLOT) && defined(VP_WORLD_PED_ANIM_HOOK_ORIG) && defined(VP_WORLD_PED_ANIM_COMP6)
    __atomic_store_n(&g_anim_lod_hook.target_entity, uint64_t{0}, __ATOMIC_RELEASE);
    uint64_t va_slot = VP_WORLD_PED_ANIM_HOOK_SLOT;
    uint64_t va_orig = VP_WORLD_PED_ANIM_HOOK_ORIG;
    __asm__("" : "+r"(va_slot), "+r"(va_orig));
    if (va_slot && va_orig && __atomic_exchange_n(&g_anim_lod_hook_installed, 0u, __ATOMIC_ACQ_REL) != 0u) {
        const uint64_t rep = reinterpret_cast<uint64_t>(&on_ped_anim_lod);
        world_swap_fn_slot(va_slot, rep, va_orig);
        for (uint32_t spins = 0; spins < 100000u && __atomic_load_n(&g_anim_lod_hook.inflight, __ATOMIC_ACQUIRE) != 0u; spins++)
            __builtin_ia32_pause();
    }
    if (__atomic_exchange_n(&g_vis_clear_hook_installed, 0u, __ATOMIC_ACQ_REL) != 0u) {
        uint64_t va_vis_graph = 0, va_vis_clear_orig = 0;
        load_vis_clear_vas(&va_vis_graph, &va_vis_clear_orig);
        const uint64_t rep_vis = reinterpret_cast<uint64_t>(&on_vis_clear_task);
        const uint64_t vis_slot = world_resolve_vis_clear_fn_slot(va_vis_graph, rep_vis, va_vis_clear_orig);
        if (vis_slot && va_vis_clear_orig) world_swap_fn_slot(vis_slot, rep_vis, va_vis_clear_orig);
        for (uint32_t spins = 0; spins < 100000u && __atomic_load_n(&g_anim_lod_hook.vis_clear_inflight, __ATOMIC_ACQUIRE) != 0u; spins++)
            __builtin_ia32_pause();
    }
#endif
}

WorldKeepAnimDiag world_ped_keep_anim_diag() {
    WorldKeepAnimDiag d = g_keep_anim_last;
#if defined(VP_PS5) && defined(VP_WORLD_PED_ANIM_HOOK_SLOT) && defined(VP_WORLD_PED_ANIM_HOOK_ORIG) && defined(VP_WORLD_PED_ANIM_COMP6)
    uint64_t va_slot = VP_WORLD_PED_ANIM_HOOK_SLOT;
    uint64_t va_orig = VP_WORLD_PED_ANIM_HOOK_ORIG;
    __asm__("" : "+r"(va_slot), "+r"(va_orig));
    d.target_entity = __atomic_load_n(&g_anim_lod_hook.target_entity, __ATOMIC_ACQUIRE);
    d.hook_slot = va_slot;
    d.hook_slot_val = va_slot ? at<uint64_t>(va_slot) : 0;
    d.hook_orig = va_orig;
    d.hook_hits = __atomic_load_n(&g_anim_lod_hook.hits, __ATOMIC_RELAXED);
    d.hook_reasserted = __atomic_load_n(&g_anim_lod_hook.reasserted, __ATOMIC_RELAXED);
    d.vis_reasserted = __atomic_load_n(&g_anim_lod_hook.vis_reasserted, __ATOMIC_RELAXED);
    d.vis_clear_hits = __atomic_load_n(&g_anim_lod_hook.vis_clear_hits, __ATOMIC_RELAXED);
    d.hook_last_prev = __atomic_load_n(&g_anim_lod_hook.last_prev, __ATOMIC_RELAXED);
    if (d.hook_hits > 0u || d.vis_clear_hits > 0u) {
        d.vis_last_prev = __atomic_load_n(&g_anim_lod_hook.vis_last_prev, __ATOMIC_RELAXED);
        const uint64_t h_lod = __atomic_load_n(&g_anim_lod_hook.lod_comp, __ATOMIC_RELAXED);
        if (h_lod) {
            d.lod_comp = h_lod;
            d.lod_e2_prev = __atomic_load_n(&g_anim_lod_hook.lod_e2_prev, __ATOMIC_RELAXED);
            d.lod_e8_prev = __atomic_load_n(&g_anim_lod_hook.lod_e8_prev, __ATOMIC_RELAXED);
            d.lod_f119_prev = __atomic_load_n(&g_anim_lod_hook.lod_f119_prev, __ATOMIC_RELAXED);
            d.lod_cd116_prev = __atomic_load_n(&g_anim_lod_hook.lod_cd116_prev, __ATOMIC_RELAXED);
        }
    }
    d.hook_installed = __atomic_load_n(&g_anim_lod_hook_installed, __ATOMIC_ACQUIRE) != 0u;
    d.vis_clear_installed = __atomic_load_n(&g_vis_clear_hook_installed, __ATOMIC_ACQUIRE) != 0u;
#endif
    return d;
}

bool world_ped_flight_step(uint64_t real_entity, const float cmd_vel[4], bool set_in_air) {
#if defined(VP_PS5) && defined(VP_WORLD_PED_MOTION)
    uint64_t va = VP_WORLD_PED_MOTION;
    if (!va || !pointer(real_entity) || !cmd_vel) return false;
    __asm__("" : "+r"(va));
    const uint64_t phys = at<uint64_t>(real_entity + 0x38);
    if (pointer(phys)) {
        uint64_t flags = at<uint64_t>(phys + 0x18);
        flags |= 0x40ull;
        memcpy(reinterpret_cast<void*>(phys + 0x18), &flags, sizeof flags);
    }
    const uint32_t entity_id = at<uint32_t>(real_entity + kEntityNumber);
    if (entity_id == kNobody) return false;
    const uint64_t motion = fn<uint64_t(uint32_t)>(va)(entity_id);
    if (!pointer(motion)) return false;
    uint32_t f214 = at<uint32_t>(motion + 0x214);
    f214 |= 0x1000u;
    memcpy(reinterpret_cast<void*>(motion + 0x214), &f214, sizeof f214);
    uint32_t f228 = at<uint32_t>(motion + 0x228);
    f228 |= 0x10000000u;
    if (set_in_air) {
        f228 |= 0x10u;
        f228 &= ~0x20u;
    }
    memcpy(reinterpret_cast<void*>(motion + 0x228), &f228, sizeof f228);
    const float v[4] = {cmd_vel[0], cmd_vel[1], cmd_vel[2], 0.0f};
    memcpy(reinterpret_cast<void*>(motion + 0x610), v, sizeof v);
    memcpy(reinterpret_cast<void*>(motion + 0x620), v, sizeof v);
    return true;
#else
    (void)real_entity;
    (void)cmd_vel;
    (void)set_in_air;
    return false;
#endif
}

void world_ped_flight_end(uint64_t real_entity) {
#if defined(VP_PS5) && defined(VP_WORLD_PED_MOTION)
    uint64_t va = VP_WORLD_PED_MOTION;
    if (!va || !pointer(real_entity)) return;
    __asm__("" : "+r"(va));
    const uint64_t phys = at<uint64_t>(real_entity + 0x38);
    if (pointer(phys)) {
        uint64_t flags = at<uint64_t>(phys + 0x18);
        flags &= ~0x40ull;
        memcpy(reinterpret_cast<void*>(phys + 0x18), &flags, sizeof flags);
    }
    const uint32_t entity_id = at<uint32_t>(real_entity + kEntityNumber);
    if (entity_id == kNobody) return;
    const uint64_t motion = fn<uint64_t(uint32_t)>(va)(entity_id);
    if (!pointer(motion)) return;
    uint32_t f214 = at<uint32_t>(motion + 0x214);
    f214 &= ~0x1000u;
    memcpy(reinterpret_cast<void*>(motion + 0x214), &f214, sizeof f214);
    uint32_t f228 = at<uint32_t>(motion + 0x228);
    f228 &= ~0x10000000u;
    memcpy(reinterpret_cast<void*>(motion + 0x228), &f228, sizeof f228);
#else
    (void)real_entity;
#endif
}

uint64_t world_ui_mgr() {
#if defined(VP_PS5) && defined(VP_WORLD_UI_MGR)
    uint64_t va = VP_WORLD_UI_MGR;
    if (!va) return 0;
    __asm__("" : "+r"(va));
    const uint64_t mgr = at<uint64_t>(va);
    return pointer(mgr) ? mgr : 0;
#else
    return 0;
#endif
}

bool world_entity_set_orientation(uint64_t real_entity, const float right[4], const float fwd[4], const float up[4]) {
#if defined(VP_PS5) && defined(VP_WORLD_ENTITY_SET_MATRIX)
    uint64_t va_expected = VP_WORLD_ENTITY_SET_MATRIX;
    if (!va_expected || !pointer(real_entity)) return false;
    __asm__("" : "+r"(va_expected));
    return world_entity_apply_orientation(
        real_entity, right, fwd, up, va_expected,
        [](uint64_t vfn, uint64_t ent, const float mat[16]) {
            fn<void(uint64_t, const float*, uint8_t, uint8_t, uint8_t)>(vfn)(ent, mat, 1, 1, 0);
        });
#else
    (void)real_entity;
    (void)right;
    (void)fwd;
    (void)up;
    return false;
#endif
}

}
