#include "pc_world.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "../../host/core/look.h"
#include "../../host/core/shelf.h"
#include "../../host/core/watch.h"
#include "abi.h"
#include "host_api.h"
#include "pc_natives.h"
#include "pc_script.h"
#include "thread.h"

extern "C" {
void nativeInit(uint64_t id);
uint64_t* nativeCall();
}

namespace vp {
namespace pe {
void logf(const char* format, ...) __attribute__((format(printf, 1, 2)));
uint32_t clock_ms();
namespace {

constexpr uint64_t kPlayerPedId = 0x6471F11FF69D8A77ull;
constexpr uint32_t kUnknownPlayer = 0x60001;
struct alignas(16) Object { uint8_t unknown[0x20]; uint64_t model; uint8_t gap[0x74]; uint32_t entity; uint8_t rest[0x730]; uint64_t self; uint8_t gap2[0x18]; uint8_t node[0x10]; };
static_assert(offsetof(Object, model) == 0x20 && offsetof(Object, entity) == 0x9C && offsetof(Object, node) == kPcPersonNode && offsetof(Object, node) - offsetof(Object, self) == 0x20 && sizeof(Object) == 0x800, "objeto");
constexpr int kPedSlots = 1024, kOtherObjects = 64, kObjects = kPedSlots + kOtherObjects;
Object g_objects[kObjects];
WorldRef g_refs[kObjects];
int g_next_object;
int g_player_slot;

struct Pool { const Object* items; uint32_t size, capacity; uint64_t other[3]; const uint32_t* lives; uint32_t mask; };
static_assert(offsetof(Pool, lives) == 0x28, "almacen de PC");
uint32_t g_lives[kPedSlots];
Pool g_pool = {g_objects, sizeof(Object), kPedSlots, {}, g_lives, 0};

WorldRef player_ref() {
    nativeInit(kPlayerPedId);
    const uint64_t* const me = nativeCall();
    return me ? WorldRef{me[0], me[1]} : WorldRef{};
}
bool same(const WorldRef& a, const WorldRef& b) { return a.a == b.a && a.b == b.b; }
uint64_t object_view(const WorldRef& who, uint32_t entity, bool is_ped) {
    if (entity == kNobody) return 0;
    const bool is_player = same(who, player_ref());
    int i = -1;
    if ((is_ped || is_player) && (entity & 0x1FFFFu) < kPedSlots) {
        i = static_cast<int>(entity & 0x1FFFFu);
        if (is_player) g_player_slot = i;
    } else {
        for (int k = kPedSlots; k < kObjects; k++)
            if (same(g_refs[k], who) && g_objects[k].entity == entity) { i = k; break; }
        if (i < 0) i = kPedSlots + g_next_object++ % kOtherObjects;
    }
    Object& o = g_objects[i];
    if (o.entity != entity || !same(g_refs[i], who)) {
        memset(static_cast<void*>(&o), 0, sizeof o);
        o.entity = entity;
        o.self = reinterpret_cast<uint64_t>(&o);
        g_refs[i] = who;
    }
    o.model = look_model_of(who);
    return reinterpret_cast<uint64_t>(&o);
}
uint64_t entity_object(const WorldRef* who) { return who ? object_view(*who, world_entity(*who), look_ped(*who)) : 0; }
uint64_t vehicle_object(const WorldRef* who) { return who ? object_view(*who, world_vehicle(*who), false) : 0; }
const WorldRef* ref_of(uint64_t object) {
    const uint64_t first = reinterpret_cast<uint64_t>(g_objects), i = (object - first) / sizeof(Object);
    return object >= first && i < kObjects && object == first + i * sizeof(Object) && g_objects[i].entity && g_refs[i].a ? &g_refs[i] : nullptr;
}

struct Categories { const uint32_t* first; uint32_t count; };
uint64_t pieces_of(uint32_t entity) { return look_pieces(entity); }
void take_off(uint64_t object, const Categories* what, void*, uint8_t how) {
    if (ref_of(object) && what) look_take_off(world_entity(*ref_of(object)), what->first, what->count, how);
}
void take_off_item(uint32_t entity, uint32_t item, uint32_t how) { look_take_off_item(entity, item, how); }
PieceKey* piece_key(PieceKey* out, uint32_t item, uint32_t sex, uint32_t pack) { return look_key(out, item, sex, pack), out; }
uint32_t piece_ready(const PieceKey* key) { return key && look_ready(*key); }
PieceKey* piece_load(PieceKey* out, const PieceKey* key) {
    constexpr PieceKey kRefused = {0, 0, 0x25, 4, 3, 0xFF};
    const PieceKey asked = *key;
    return *out = look_load(asked) ? asked : kRefused, out;
}

uint64_t model_info(uint64_t name, uint32_t* number, uint8_t) { return look_model(name, number); }
PieceKey* look_key_of(PieceKey* out, uint32_t model, uint32_t which) { return look_whole(out, model, which), out; }
uint64_t look_file_of(const PieceKey* key) { return key ? look_file(*key) : 0; }

struct Later { const void* context; uint64_t run, copy, drop; };
struct WearContext { uint32_t ped, outfit; uint8_t how, pad[3]; uint32_t none[2]; };
uint64_t g_image;
uint32_t put_on(uint64_t object, const PieceKey* key, uint8_t how, uint64_t mark, const Later* done, const Later* failed) {
    if (!ref_of(object) || !key) return 0;
    if ((done && done->run) || (failed && failed->run)) {
        logf("[pe] el mod quiere saber cuando acaba de vestirse alguien: aun no se le avisa, no se hace");
        return 0;
    }
    return look_put_on(*ref_of(object), *key, how, mark);
}
uint32_t* outfit_new(uint32_t* out, uint8_t* created, uint8_t kind) { return *out = look_outfit(kind, created), out; }
uint32_t outfit_tie(uint64_t object, uint32_t outfit, uint8_t how) { return ref_of(object) && look_tie(*ref_of(object), outfit, how); }
void outfit_fill(uint32_t outfit, uint64_t object, const uint32_t* item) {
    if (ref_of(object)) look_fill(outfit, *ref_of(object), item);
}
bool wear(const WearContext& c) {
    const uint32_t i = c.ped & 0x1FFFF;
    return i < kObjects && g_objects[i].entity && look_wear(c.outfit, g_refs[i], c.how);
}
uint32_t outfit_build(uint32_t outfit, uint8_t, const Later* built, const Later*) {
    if (!built || built->run != g_image + kPcOutfitBuilt) {
        logf("[pe] el mod monta un conjunto de ropa para algo que no conozco: no se hace");
        return 0;
    }
    WearContext c;
    memcpy(&c, built->context, sizeof c);
    return c.outfit == outfit && wear(c);
}
void outfit_built(const WearContext* c) { if (c) wear(*c); }
void outfit_free(uint32_t outfit) { look_drop(outfit); }

uint64_t object_by_entity(uint32_t entity) {
    if (!entity || entity == kNobody) return 0;
    for (int i = 0; i < kObjects; i++)
        if (g_objects[i].entity == entity) return reinterpret_cast<uint64_t>(&g_objects[i]);
    return 0;
}

uint8_t kit_has_tag(uint32_t item, uint32_t group, uint32_t tag) {
    const uint64_t fn = look_game().kit_has_tag;
    return fn ? reinterpret_cast<uint8_t (*)(uint32_t, uint32_t, uint32_t)>(fn)(item, group, tag) : 0;
}
uint64_t outfit_of(uint64_t, uint32_t item) {
    const LookGame& g = look_game();
    if (!g.outfit_of || !g.outfit_catalog || !host_readable(g.outfit_catalog, 8)) return 0;
    uint64_t cat = 0;
    memcpy(&cat, reinterpret_cast<const void*>(g.outfit_catalog), 8);
    return cat ? reinterpret_cast<uint64_t (*)(uint64_t, uint32_t)>(g.outfit_of)(cat, item) : 0;
}
uint64_t kit_of(uint64_t, uint32_t item) {
    const LookGame& g = look_game();
    if (!g.kit_of || !g.kit_catalog || !host_readable(g.kit_catalog, 8)) return 0;
    uint64_t cat = 0;
    memcpy(&cat, reinterpret_cast<const void*>(g.kit_catalog), 8);
    return cat ? reinterpret_cast<uint64_t (*)(uint64_t, uint32_t)>(g.kit_of)(cat, item) : 0;
}
uint64_t set_list_of(uint32_t set) {
    const uint64_t pool = look_game().set_pool;
    if (!pool || !host_readable(pool, 8)) return 0;
    const uint32_t idx = set & 0xFFFFu, gen = set >> 16;
    uint32_t cap = 0;
    memcpy(&cap, reinterpret_cast<const void*>(pool + 4), 4);
    if (idx >= cap) return 0;
    const uint64_t entry = pool + (uint64_t{idx} << 7);
    if (!host_readable(entry, 0x88)) return 0;
    uint16_t cur_gen = 0;
    memcpy(&cur_gen, reinterpret_cast<const void*>(entry + 0x80), 2);
    return cur_gen == gen ? entry + 0x50 : 0;
}
void set_of(uint32_t* out, uint32_t ped_hash, uint32_t look_hash) {
    if (!out) return;
    *out = ~0u;
    const uint64_t map = look_game().set_map;
    if (!map || !host_readable(map, 16)) return;
    uint64_t base = 0;
    uint16_t count = 0;
    memcpy(&base, reinterpret_cast<const void*>(map), 8);
    memcpy(&count, reinterpret_cast<const void*>(map + 8), 2);
    if (!base || !count) return;
    uint32_t lo = 0, hi = count;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2;
        uint32_t key = 0;
        memcpy(&key, reinterpret_cast<const void*>(base + uint64_t{mid} * 0x948), 4);
        if (key < ped_hash) lo = mid + 1;
        else hi = mid;
    }
    if (lo >= count) return;
    const uint64_t row = base + uint64_t{lo} * 0x948;
    uint32_t key = 0;
    memcpy(&key, reinterpret_cast<const void*>(row), 4);
    if (key != ped_hash) return;
    uint64_t pairs = 0;
    uint16_t pcount = 0;
    memcpy(&pairs, reinterpret_cast<const void*>(row + 0x10), 8);
    memcpy(&pcount, reinterpret_cast<const void*>(row + 0x18), 2);
    if (!pairs || !pcount) return;
    uint32_t plo = 0, phi = pcount;
    while (plo < phi) {
        const uint32_t mid = plo + (phi - plo) / 2;
        uint32_t lk = 0;
        memcpy(&lk, reinterpret_cast<const void*>(pairs + uint64_t{mid} * 16), 4);
        if (lk < look_hash) plo = mid + 1;
        else phi = mid;
    }
    if (plo >= pcount) return;
    uint32_t lk = 0, val = ~0u;
    memcpy(&lk, reinterpret_cast<const void*>(pairs + uint64_t{plo} * 16), 4);
    if (lk != look_hash) return;
    memcpy(&val, reinterpret_cast<const void*>(pairs + uint64_t{plo} * 16 + 4), 4);
    *out = val;
}
uint8_t* unlock_find(uint64_t mgr, uint32_t id) {
    if (!mgr || !id || !host_readable(mgr, 16)) return nullptr;
    uint32_t cap = 0, count = 0;
    uint64_t table = 0;
    memcpy(&cap, reinterpret_cast<const void*>(mgr), 4);
    memcpy(&count, reinterpret_cast<const void*>(mgr + 4), 4);
    memcpy(&table, reinterpret_cast<const void*>(mgr + 8), 8);
    if (!cap || !count || !table || (cap & (cap - 1))) return nullptr;
    const uint32_t mask = cap - 1;
    uint32_t idx = id & mask;
    for (uint32_t tries = 0; tries < cap; tries++, idx = (idx + 1) & mask) {
        uint32_t k = 0;
        memcpy(&k, reinterpret_cast<const void*>(table + uint64_t{idx} * 16), 4);
        if (!k) return nullptr;
        if (k == id) {
            uint8_t* ptr = nullptr;
            memcpy(&ptr, reinterpret_cast<const void*>(table + uint64_t{idx} * 16 + 8), 8);
            return ptr;
        }
    }
    return nullptr;
}
uint64_t item_of_id(uint64_t list, const uint64_t* guid) {
    const uint64_t fn = look_game().item_of_id;
    return fn && list && guid ? reinterpret_cast<uint64_t (*)(uint64_t, uint64_t, uint64_t)>(fn)(list, guid[0], guid[1]) : 0;
}

bool g_fill_watched, g_vest_watched, g_strip_watched, g_text_watched, g_eye_watched, g_label_watched;
uint16_t g_save_branch_was = 0x840Fu;
uint64_t g_fill_orig, g_vest_orig, g_strip_orig, g_text_orig, g_eye_orig, g_label_orig[2];

struct UiSwissBucket { uint8_t ctrl[16]; struct { uint32_t hash, a, b; } slots[16]; };
static_assert(sizeof(UiSwissBucket) == 0xD0, "cubo swiss de UI");
struct UiSwissHeader { uint8_t pad[0x38]; uint32_t count, pad2; uint64_t buckets; };
static_assert(offsetof(UiSwissHeader, count) == 0x38 && offsetof(UiSwissHeader, buckets) == 0x40, "cabecera swiss de UI");
constexpr uint32_t kUiBuckets = 64;
UiSwissBucket g_ui_buckets[2][kUiBuckets];
UiSwissHeader g_ui_header;
int g_ui_buf;

void sync_eye_count() {
    const uint64_t at = look_game().eye_count;
    if (!g_image || !at) return;
    uint16_t count = 0;
    memcpy(&count, reinterpret_cast<const void*>(at), 2);
    memcpy(reinterpret_cast<void*>(g_image + kPcEyeCount), &count, 2);
}

void eye_take_pc(void* table) {
    uint64_t orig = __atomic_load_n(&g_eye_orig, __ATOMIC_ACQUIRE);
    if (!orig) orig = watch_original(look_game().eye_take);
    if (!orig) orig = look_game().eye_take;
    if (orig && table) reinterpret_cast<void (*)(void*)>(orig)(table);
    sync_eye_count();
}
void eye_take_ps5(void* table) {
    uint64_t orig = __atomic_load_n(&g_eye_orig, __ATOMIC_ACQUIRE);
    if (!orig) orig = watch_original(look_game().eye_take);
    if (g_image && table && thread_ensure_gs()) {
        reinterpret_cast<MsFn<void, void*>>(g_image + kPcEyeTake)(table);
        sync_eye_count();
        return;
    }
    if (orig && table) reinterpret_cast<void (*)(void*)>(orig)(table);
    sync_eye_count();
}

NativeCtx* g_label_ctx;
uint64_t g_label_fn;
void set_label_pc(uint32_t option, uint32_t label) {
    NativeCtx* const ctx = g_label_ctx;
    const uint64_t fn = g_label_fn;
    if (!ctx || !fn || !ctx->args || ctx->argc < 2) return;
    ctx->args[0] = (ctx->args[0] & ~0xFFFFFFFFull) | option;
    ctx->args[1] = (ctx->args[1] & ~0xFFFFFFFFull) | label;
    reinterpret_cast<void (*)(NativeCtx*)>(fn)(ctx);
}
template <int I>
void set_label_nat_ps5(NativeCtx* ctx) {
    const LookGame& g = look_game();
    const uint64_t id = I == 0 ? g.set_label_nat1 : g.set_label_nat2;
    uint64_t orig = __atomic_load_n(&g_label_orig[I], __ATOMIC_ACQUIRE);
    if (!orig && id) orig = watch_original(watch_address_of(id));
    if (g_image && orig && ctx && ctx->args && ctx->argc >= 2) {
        pc_script_sync_live();
        if (thread_ensure_gs()) {
            NativeCtx* const prev_ctx = g_label_ctx;
            const uint64_t prev_fn = g_label_fn;
            g_label_ctx = ctx, g_label_fn = orig;
            reinterpret_cast<MsFn<void, uint32_t, uint32_t>>(g_image + kPcSetLabel)(
                static_cast<uint32_t>(ctx->args[0]), static_cast<uint32_t>(ctx->args[1]));
            g_label_ctx = prev_ctx, g_label_fn = prev_fn;
            return;
        }
    }
    if (orig) reinterpret_cast<void (*)(NativeCtx*)>(orig)(ctx);
}

uint64_t find_child(uint64_t children, uint64_t n64, uint32_t item, uint32_t slot) {
    const uint32_t n = static_cast<uint32_t>(n64 & 0xFFFFu);
    if (!children || !n || !host_readable(children, uint64_t{n} * 8)) return 0;
    uint32_t no_item = 0;
    if (g_image) memcpy(&no_item, reinterpret_cast<const void*>(g_image + kPcNoItem), 4);
    const auto* const list = reinterpret_cast<const uint64_t*>(children);
    for (uint32_t i = 0; i < n; i++) {
        const uint64_t c = list[i];
        if (!c || !host_readable(c, 0x58)) continue;
        uint64_t def = 0;
        uint32_t c_slot = 0;
        memcpy(&def, reinterpret_cast<const void*>(c + 0x18), 8);
        memcpy(&c_slot, reinterpret_cast<const void*>(c + 0x50), 4);
        if (c_slot != slot) continue;
        uint32_t c_item = no_item;
        if (def && host_readable(def + 0x50, 4)) memcpy(&c_item, reinterpret_cast<const void*>(def + 0x50), 4);
        if (c_item == item) return c;
    }
    return 0;
}
uint64_t find_item(uint64_t list, uint64_t, uint32_t*, uint32_t item, const uint64_t* parent, uint32_t slot) {
    if (!list || !item || !parent || !parent[0] || !parent[1]) return 0;
    const uint64_t p = item_of_id(list, parent);
    if (!p || !host_readable(p, 0x12)) return 0;
    uint64_t children = 0;
    uint16_t n = 0;
    memcpy(&children, reinterpret_cast<const void*>(p + 8), 8);
    memcpy(&n, reinterpret_cast<const void*>(p + 0x10), 2);
    return find_child(children, n, item, slot);
}
int64_t room_in_slot(const uint64_t*, const uint64_t*, uint64_t, uint8_t* flag) {
    if (flag) *flag = 0;
    return -1;
}
int32_t slot_limit(uint64_t, uint32_t, uint32_t, uint64_t) { return -1; }
uint8_t slot_pending(uint64_t, uint64_t, const uint64_t*) { return 0; }

uint32_t g_last_ui_ms, g_last_ped_ms, g_last_glob_ms;
uint64_t g_checked_ui_arr, g_checked_ped_base;

void sync_ui_registry(bool live) {
    if (!g_image) return;
    if (live) {
        const uint32_t now = clock_ms();
        if (now - g_last_ui_ms < 100) return;
        g_last_ui_ms = now;
    }
    const int next = g_ui_buf ^ 1;
    UiSwissBucket* const buckets = g_ui_buckets[next];
    for (uint32_t i = 0; i < kUiBuckets; i++) {
        memset(buckets[i].ctrl, 0x80, sizeof buckets[i].ctrl);
        memset(buckets[i].slots, 0, sizeof buckets[i].slots);
    }
    const uint64_t reg = live ? look_game().ui_registry : 0;
    const uint64_t home = pc_ps5_game_base();
    if (reg) {
        uint64_t ui = 0;
        memcpy(&ui, reinterpret_cast<const void*>(reg), 8);
        if (ui >= 0x10000 && !(ui >> 47)) {
            uint64_t arr = 0;
            uint16_t cnt = 0;
            memcpy(&arr, reinterpret_cast<const void*>(ui + 0x20), 8);
            memcpy(&cnt, reinterpret_cast<const void*>(ui + 0x28), 2);
            if (cnt > 256) cnt = 256;
            if (arr >= 0x10000 && !(arr >> 47) && cnt) {
                if (arr != g_checked_ui_arr) {
                    if (!host_readable(arr, uint64_t{cnt} * 16)) arr = 0;
                    else g_checked_ui_arr = arr;
                }
            } else arr = 0;
            if (arr) {
                for (uint32_t i = 0; i < cnt; i++) {
                    uint32_t hash = 0;
                    uint64_t menu = 0;
                    memcpy(&hash, reinterpret_cast<const void*>(arr + uint64_t{i} * 16), 4);
                    memcpy(&menu, reinterpret_cast<const void*>(arr + uint64_t{i} * 16 + 8), 8);
                    if (!hash || menu < 0x10000 || (menu >> 47)) continue;
                    uint64_t vt = 0;
                    memcpy(&vt, reinterpret_cast<const void*>(menu), 8);
                    if (vt < home || vt >= home + 0x10000000ull) continue;
                    uint64_t getter = 0;
                    memcpy(&getter, reinterpret_cast<const void*>(vt + 0x38), 8);
                    if (getter < home || getter >= home + 0x10000000ull) continue;
                    const uint64_t state = reinterpret_cast<uint64_t (*)(uint64_t)>(getter)(menu);
                    if (state < 0x10000 || (state >> 47)) continue;
                    uint8_t s22 = 0;
                    uint16_t s20 = 0;
                    uint32_t s1c = 0;
                    memcpy(&s22, reinterpret_cast<const void*>(state + 0x22), 1);
                    memcpy(&s20, reinterpret_cast<const void*>(state + 0x20), 2);
                    memcpy(&s1c, reinterpret_cast<const void*>(state + 0x1C), 4);
                    if (s22 != 2 || s20 != 0 || (s1c & 3u) == 1u) continue;
                    for (uint32_t b = hash >> 7, tries = 0; tries < kUiBuckets; b++, tries++) {
                        UiSwissBucket& dst = buckets[b & (kUiBuckets - 1)];
                        bool put = false;
                        for (uint32_t k = 0; k < 16; k++) {
                            if (dst.ctrl[k] == 0x80) {
                                dst.ctrl[k] = static_cast<uint8_t>(hash & 0x7Fu);
                                dst.slots[k].hash = hash;
                                put = true;
                                break;
                            }
                        }
                        if (put) break;
                    }
                }
            }
        }
    }
    g_ui_header.count = kUiBuckets;
    __atomic_store_n(&g_ui_header.buckets, reinterpret_cast<uint64_t>(buckets), __ATOMIC_RELEASE);
    g_ui_buf = next;
    const uint64_t hdr = reinterpret_cast<uint64_t>(&g_ui_header);
    memcpy(reinterpret_cast<void*>(g_image + kPcUiRegistry), &hdr, 8);
}

void sync_ped_pool() {
    const uint32_t now = clock_ms();
    if (now - g_last_ped_ms < 100) return;
    g_last_ped_ms = now;
    const LookGame& g = look_game();
    if (!g.ped_pool) return;
    uint64_t pool = 0;
    memcpy(&pool, reinterpret_cast<const void*>(g.ped_pool), 8);
    if (pool < 0x10000 || (pool >> 47)) return;
    uint64_t base = 0, lives = 0;
    uint32_t sz = 0, cap = 0;
    memcpy(&base, reinterpret_cast<const void*>(pool), 8);
    memcpy(&sz, reinterpret_cast<const void*>(pool + 8), 4);
    memcpy(&cap, reinterpret_cast<const void*>(pool + 0xC), 4);
    memcpy(&lives, reinterpret_cast<const void*>(pool + 0x20), 8);
    if (base < 0x10000 || (base >> 47) || !sz || !cap || cap > 4096) return;
    const uint32_t lim = cap < kPedSlots ? cap : kPedSlots;
    if (base != g_checked_ped_base) {
        if (!host_readable(base, uint64_t{lim} * sz)) return;
        g_checked_ped_base = base;
    }
    g_pool.capacity = lim;
    const bool has_lives = lives >= 0x10000 && !(lives >> 47);
    for (uint32_t i = 0; i < lim; i++) {
        const uint64_t real_ped = base + uint64_t{sz} * i;
        uint64_t model = 0;
        uint32_t ecs = 0;
        memcpy(&model, reinterpret_cast<const void*>(real_ped + 0x20), 8);
        memcpy(&ecs, reinterpret_cast<const void*>(real_ped + 0x9C), 4);
        if (model && (ecs & 0x1FFFFu) == i) {
            Object& o = g_objects[i];
            if (o.entity != ecs) {
                memset(static_cast<void*>(&o), 0, sizeof o);
                o.entity = ecs;
                o.self = reinterpret_cast<uint64_t>(&o);
                g_refs[i] = {};
                if (g.handle_of) reinterpret_cast<void (*)(uint64_t, WorldRef*, uint32_t)>(g.handle_of)(real_ped, &g_refs[i], 2);
            } else if (!g_refs[i].a && g.handle_of) {
                reinterpret_cast<void (*)(uint64_t, WorldRef*, uint32_t)>(g.handle_of)(real_ped, &g_refs[i], 2);
            }
            o.model = model;
            if (has_lives) memcpy(&g_lives[i], reinterpret_cast<const void*>(lives + uint64_t{i} * 4), 4);
        } else if (g_objects[i].entity && static_cast<int>(i) != g_player_slot) {
            g_objects[i].entity = 0;
            g_objects[i].model = 0;
            g_refs[i] = {};
        }
    }
}

__attribute__((noinline)) void call_fill_site(uint64_t target, void* frame, uint64_t ped, const void* item) {
    __asm__ volatile(
        "pushq %%rbp\n\t"
        "pushq %%rbx\n\t"
        "pushq %%r12\n\t"
        "pushq %%r13\n\t"
        "pushq %%r14\n\t"
        "pushq %%r15\n\t"
        "movq %%rsp, %%rbx\n\t"
        "andq $-16, %%rsp\n\t"
        "subq $8, %%rsp\n\t"
        "movq %%rsi, %%rbp\n\t"
        "movq %%rdx, %%rsi\n\t"
        "movq %%rcx, %%r8\n\t"
        "callq *%%rdi\n\t"
        "movq %%rbx, %%rsp\n\t"
        "popq %%r15\n\t"
        "popq %%r14\n\t"
        "popq %%r13\n\t"
        "popq %%r12\n\t"
        "popq %%rbx\n\t"
        "popq %%rbp\n\t"
        : "+D"(target), "+S"(frame), "+d"(ped), "+c"(item)
        :
        : "rax", "r8", "r9", "r10", "r11", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "memory", "cc");
}

void outfit_fill_ps5(uint32_t outfit, uint64_t ped, const uint32_t* item, uint64_t a3, uint64_t a4, uint32_t flags) {
    uint64_t orig = __atomic_load_n(&g_fill_orig, __ATOMIC_ACQUIRE);
    if (!orig) orig = watch_original(look_game().outfit_fill);
    if (g_image && ped) {
        pc_script_sync_live();
        if (thread_ensure_gs()) {
            alignas(16) uint8_t frame[0x100] = {};
            const uint64_t caller = g_image + kPcFillSite;
            memcpy(frame + 0x68, &caller, 8);
            memcpy(frame + 0x98, &flags, 4);
            call_fill_site(g_image + kPcFillSite, frame, ped, item);
            uint32_t new_flags = flags, out_shoes = 0;
            memcpy(&new_flags, frame + 0x98, 4);
            memcpy(&out_shoes, frame + 0x18, 4);
            if ((new_flags & 0x80u) && out_shoes == 0x80u) new_flags &= ~0x80u;
            flags = new_flags;
        }
    }
    if (orig) reinterpret_cast<void (*)(uint32_t, uint64_t, const uint32_t*, uint64_t, uint64_t, uint32_t)>(orig)(outfit, ped, item, a3, a4, flags);
}

uint64_t g_vest_real_ped;
void vest_off_pc(uint64_t pc_ped) {
    uint64_t orig = __atomic_load_n(&g_vest_orig, __ATOMIC_ACQUIRE);
    if (!orig) orig = watch_original(look_game().vest_off);
    if (!orig) orig = look_game().vest_off;
    const uint64_t real_ped = __atomic_load_n(&g_vest_real_ped, __ATOMIC_ACQUIRE);
    const uint64_t target = real_ped ? real_ped : pc_ped;
    if (orig && target) reinterpret_cast<void (*)(uint64_t, uint32_t)>(orig)(target, 0xF8BB65BEu);
}
void vest_off_ps5(uint64_t real_ped, uint32_t category) {
    uint64_t orig = __atomic_load_n(&g_vest_orig, __ATOMIC_ACQUIRE);
    if (!orig) orig = watch_original(look_game().vest_off);
    if (category != 0xF8BB65BEu || !g_image || !real_ped) {
        if (orig) reinterpret_cast<void (*)(uint64_t, uint32_t)>(orig)(real_ped, category);
        return;
    }
    const uint64_t ret = reinterpret_cast<uint64_t>(__builtin_return_address(0));
    const LookGame& g = look_game();
    uint32_t entry_rva = kPcVestOff;
    if (ret == g.vest_after_hit) entry_rva = kPcVestAfterHit;
    else if (ret == g.vest_after_look) entry_rva = kPcVestAfterLook;
    uint32_t ecs = 0;
    if (host_readable(real_ped + 0x9C, 4)) memcpy(&ecs, reinterpret_cast<const void*>(real_ped + 0x9C), 4);
    const uint64_t pc_ped = object_by_entity(ecs);
    if (!thread_ensure_gs()) {
        if (orig) reinterpret_cast<void (*)(uint64_t, uint32_t)>(orig)(real_ped, category);
        return;
    }
    const uint64_t prev = __atomic_exchange_n(&g_vest_real_ped, real_ped, __ATOMIC_ACQ_REL);
    reinterpret_cast<MsFn<void, uint64_t>>(g_image + entry_rva)(pc_ped ? pc_ped : real_ped);
    __atomic_store_n(&g_vest_real_ped, prev, __ATOMIC_RELEASE);
}

void strip_pc(uint32_t set, uint8_t own_back, uint64_t ped) {
    uint64_t orig = __atomic_load_n(&g_strip_orig, __ATOMIC_ACQUIRE);
    if (!orig) orig = watch_original(look_game().strip);
    if (!orig) orig = look_game().strip;
    if (orig) reinterpret_cast<void (*)(uint32_t*, uint8_t, uint64_t)>(orig)(&set, own_back, ped);
}
void strip_ps5(uint32_t* set_ptr, uint8_t own_back, uint64_t ped) {
    uint64_t orig = __atomic_load_n(&g_strip_orig, __ATOMIC_ACQUIRE);
    if (!orig) orig = watch_original(look_game().strip);
    if (!g_image || !set_ptr || !thread_ensure_gs()) {
        if (orig) reinterpret_cast<void (*)(uint32_t*, uint8_t, uint64_t)>(orig)(set_ptr, own_back, ped);
        return;
    }
    const uint64_t ret = reinterpret_cast<uint64_t>(__builtin_return_address(0));
    const uint32_t entry_rva = ret == look_game().strip_asked ? kPcStripAskedCall : kPcStrip;
    reinterpret_cast<MsFn<void, uint32_t, uint8_t, uint64_t>>(g_image + entry_rva)(*set_ptr, own_back, ped);
}

uint64_t g_text_extra;
void* make_text_pc(void* out, uint32_t table, uint32_t label, void* values) {
    uint64_t orig = __atomic_load_n(&g_text_orig, __ATOMIC_ACQUIRE);
    if (!orig) orig = watch_original(look_game().make_text);
    if (!orig) orig = look_game().make_text;
    const uint64_t extra = g_text_extra;
    return orig ? reinterpret_cast<void* (*)(void*, uint32_t, uint32_t, uint64_t, void*)>(orig)(out, table, label, extra, values) : out;
}
void* make_text_ps5(void* out, uint32_t table, uint32_t label, uint64_t extra, void* values) {
    uint64_t orig = __atomic_load_n(&g_text_orig, __ATOMIC_ACQUIRE);
    if (!orig) orig = watch_original(look_game().make_text);
    if (g_image) {
        pc_script_sync_live();
        if (thread_ensure_gs()) {
            const uint64_t prev = g_text_extra;
            g_text_extra = extra;
            void* const r = reinterpret_cast<MsFn<void*, void*, uint32_t, uint32_t, void*>>(g_image + kPcMakeText)(out, table, label, values);
            g_text_extra = prev;
            return r;
        }
    }
    return orig ? reinterpret_cast<void* (*)(void*, uint32_t, uint32_t, uint64_t, void*)>(orig)(out, table, label, extra, values) : out;
}

void sync_look_globals(bool live) {
    if (live) {
        sync_ui_registry(true);
        const uint32_t now = clock_ms();
        if (now - g_last_glob_ms < 250) return;
        g_last_glob_ms = now;
    }
    const LookGame& g = look_game();
    auto sync_ptr = [&](uint64_t ps5_addr, uint32_t pc_rva) {
        if (!ps5_addr) return;
        uint64_t v = 0;
        memcpy(&v, reinterpret_cast<const void*>(ps5_addr), 8);
        memcpy(reinterpret_cast<void*>(g_image + pc_rva), &v, 8);
    };
    sync_ptr(g.inventories, kPcInventories);
    sync_ptr(g.unlock_mgr, kPcUnlockMgr);
    sync_ptr(g.limit_table, kPcLimitTable);
    sync_ptr(g.awards_root, kPcAwardsRoot);
    sync_ptr(g.stock, kPcStock);
    if (g.no_item) {
        uint32_t no_item = 0;
        memcpy(&no_item, reinterpret_cast<const void*>(g.no_item), 4);
        memcpy(reinterpret_cast<void*>(g_image + kPcNoItem), &no_item, 4);
    }
    sync_eye_count();
    if (!live) sync_ui_registry(false);
}

void watch_look_hooks() {
    const LookGame& g = look_game();
    if (g.outfit_fill) {
        if (!g_fill_watched) {
            const uint8_t b0 = *reinterpret_cast<const uint8_t*>(g_image + kPcFillSite);
            const uint8_t b_shoes = *reinterpret_cast<const uint8_t*>(g_image + kPcFillShoes + 2);
            if (b0 == 0xE9 || b0 == 0xFF || b_shoes != 0x78) {
                g_fill_watched = true;
                watch_function(g.outfit_fill, reinterpret_cast<uint64_t>(&outfit_fill_ps5));
            }
        } else if (!__atomic_load_n(&g_fill_orig, __ATOMIC_ACQUIRE)) {
            if (const uint64_t o = watch_original(g.outfit_fill)) {
                __atomic_store_n(&g_fill_orig, o, __ATOMIC_RELEASE);
                logf("[pe] relleno de ropa enganchado");
            }
        }
    }
    if (g.vest_off) {
        if (!g_vest_watched) {
            const uint8_t b0 = *reinterpret_cast<const uint8_t*>(g_image + kPcVestOff);
            if (b0 == 0xE9 || b0 == 0xFF) {
                g_vest_watched = true;
                watch_function(g.vest_off, reinterpret_cast<uint64_t>(&vest_off_ps5));
            }
        } else if (!__atomic_load_n(&g_vest_orig, __ATOMIC_ACQUIRE)) {
            if (const uint64_t o = watch_original(g.vest_off)) {
                __atomic_store_n(&g_vest_orig, o, __ATOMIC_RELEASE);
                logf("[pe] quitar chaleco enganchado");
            }
        }
    }
    if (g.strip) {
        if (!g_strip_watched) {
            const uint8_t b0 = *reinterpret_cast<const uint8_t*>(g_image + kPcStrip);
            if (b0 == 0xE9 || b0 == 0xFF) {
                g_strip_watched = true;
                watch_function(g.strip, reinterpret_cast<uint64_t>(&strip_ps5));
            }
        } else if (!__atomic_load_n(&g_strip_orig, __ATOMIC_ACQUIRE)) {
            if (const uint64_t o = watch_original(g.strip)) {
                __atomic_store_n(&g_strip_orig, o, __ATOMIC_RELEASE);
                logf("[pe] maquillaje de cara enganchado");
            }
        }
    }
    if (g.save_branch) {
        uint16_t now = 0;
        memcpy(&now, reinterpret_cast<const void*>(g_image + kPcSaveBranch), 2);
        if (now != g_save_branch_was && (now == 0xE990u || now == 0x840Fu)) {
            g_save_branch_was = now;
            watch_patch(g.save_branch, now, 2);
        }
    }
    if (g.make_text) {
        if (!g_text_watched) {
            const uint8_t b0 = *reinterpret_cast<const uint8_t*>(g_image + kPcMakeText);
            if (b0 == 0xE9 || b0 == 0xFF) {
                g_text_watched = true;
                watch_function(g.make_text, reinterpret_cast<uint64_t>(&make_text_ps5));
            }
        } else if (!__atomic_load_n(&g_text_orig, __ATOMIC_ACQUIRE)) {
            if (const uint64_t o = watch_original(g.make_text)) {
                __atomic_store_n(&g_text_orig, o, __ATOMIC_RELEASE);
                logf("[pe] textos de salon enganchados");
            }
        }
    }
    if (g.eye_take) {
        if (!g_eye_watched) {
            const uint8_t b0 = *reinterpret_cast<const uint8_t*>(g_image + kPcEyeTake);
            if (b0 == 0xE9 || b0 == 0xFF) {
                g_eye_watched = true;
                watch_function(g.eye_take, reinterpret_cast<uint64_t>(&eye_take_ps5));
            }
        } else if (!__atomic_load_n(&g_eye_orig, __ATOMIC_ACQUIRE)) {
            if (const uint64_t o = watch_original(g.eye_take)) {
                __atomic_store_n(&g_eye_orig, o, __ATOMIC_RELEASE);
                logf("[pe] tabla de ojos enganchada");
            }
        }
    }
    if (g.set_label_nat1 || g.set_label_nat2) {
        if (!g_label_watched) {
            const uint8_t b0 = *reinterpret_cast<const uint8_t*>(g_image + kPcSetLabel);
            if (b0 == 0xE9 || b0 == 0xFF) {
                g_label_watched = true;
                if (g.set_label_nat1) watch_native(g.set_label_nat1, reinterpret_cast<uint64_t>(&set_label_nat_ps5<0>));
                if (g.set_label_nat2) watch_native(g.set_label_nat2, reinterpret_cast<uint64_t>(&set_label_nat_ps5<1>));
            }
        } else {
            const uint64_t ids[2] = {g.set_label_nat1, g.set_label_nat2};
            for (int i = 0; i < 2; i++) {
                if (!ids[i] || __atomic_load_n(&g_label_orig[i], __ATOMIC_ACQUIRE)) continue;
                const uint64_t fn = watch_address_of(ids[i]);
                if (const uint64_t o = fn ? watch_original(fn) : 0) {
                    __atomic_store_n(&g_label_orig[i], o, __ATOMIC_RELEASE);
                    logf("[pe] etiqueta de salon %d enganchada", i);
                }
            }
        }
    }
}

constexpr uint32_t kMostParts = 384;
struct Item { uint8_t head[0x10]; uint64_t about; uint8_t gap, alone, gap2[6]; uint32_t item; uint8_t rest[0x5C]; };
struct Parts { uint8_t unknown[0x2E0]; uint32_t kit; uint8_t gap[0x20]; uint32_t count; uint64_t items; uint8_t rest[0xF0]; };
static_assert(offsetof(Item, about) == 0x10 && offsetof(Item, alone) == 0x19 && offsetof(Item, item) == 0x20 && sizeof(Item) == 0x80, "pieza");
static_assert(offsetof(Parts, kit) == 0x2E0 && offsetof(Parts, count) == 0x304 && offsetof(Parts, items) == 0x308, "ficha de piezas");
struct PartsView {
    uint32_t entity;
    Parts parts;
    uint64_t list[kMostParts];
    Item items[kMostParts];
};
constexpr int kPartsViews = 4;
PartsView g_parts[kPartsViews];
int g_next_parts;

PartsView& parts_view(uint32_t entity) {
    for (PartsView& v : g_parts)
        if (v.entity == entity) return v;
    PartsView& v = g_parts[g_next_parts++ % kPartsViews];
    v.entity = entity;
    return v;
}
uint64_t parts_of(uint32_t entity) {
    static VehiclePart now[kMostParts];
    VehicleParts info;
    if (!world_vehicle_parts(entity, &info, now, kMostParts)) return 0;
    PartsView& v = parts_view(entity);
    const uint32_t n = info.count < kMostParts ? info.count : kMostParts;
    memset(static_cast<void*>(&v.parts), 0, sizeof v.parts);
    for (uint32_t i = 0; i < n; i++) {
        memset(static_cast<void*>(&v.items[i]), 0, sizeof v.items[i]);
        v.items[i].about = now[i].about, v.items[i].alone = now[i].alone, v.items[i].item = now[i].item;
        v.list[i] = reinterpret_cast<uint64_t>(&v.items[i]);
    }
    v.parts.kit = info.kit, v.parts.count = n, v.parts.items = reinterpret_cast<uint64_t>(v.list);
    return reinterpret_cast<uint64_t>(&v.parts);
}
void part_in(uint32_t* out, uint32_t entity, uint32_t slot) {
    if (out) *out = world_vehicle_part(entity, slot);
}

void fit_part(uint64_t file, const Item* part, uint32_t how, uint8_t also) {
    for (const PartsView& v : g_parts)
        if (part && v.entity && file == reinterpret_cast<uint64_t>(&v.parts)) {
            const uint32_t item = part->item;
            world_vehicle_fit(v.entity, item, how, also);
            return;
        }
}
struct NumberList { uint32_t room, count; uint32_t* data; };
constexpr uint32_t kMostNumbers = 4096;
uint32_t g_numbers[2][kMostNumbers];
int g_next_numbers;
template <class F> void number_list(NumberList* out, F fill) {
    if (!out) return;
    uint32_t* const data = g_numbers[g_next_numbers++ % 2];
    const uint32_t n = fill(data);
    *out = {kMostNumbers, n < kMostNumbers ? n : kMostNumbers, n ? data : nullptr};
}
void part_slots(uint32_t entity, NumberList* out) {
    number_list(out, [&](uint32_t* data) { return world_vehicle_slots(entity, data, kMostNumbers); });
}
void slot_parts(uint32_t entity, uint32_t slot, NumberList* out) {
    number_list(out, [&](uint32_t* data) { return world_vehicle_choices(entity, slot, data, kMostNumbers); });
}

struct Catalog { uint8_t unknown[0x14]; uint32_t count; const uint32_t* places; uint8_t sorted[8]; };
static_assert(offsetof(Catalog, count) == 0x14 && offsetof(Catalog, places) == 0x18, "catalogo");
Catalog g_catalog;
uint64_t g_catalog_id;
void show_catalog() {
    const uint64_t id = world_all_parts_id();
    if (!id || id == g_catalog_id) return;
    g_catalog_id = id;
    const uint32_t n = world_all_parts(nullptr, 0);
    const size_t places = (n * sizeof(uint32_t) + 0x7F) & ~size_t{0x7F}, size = 0x80 + places + n * sizeof(Item);
    uint8_t* const block = n ? static_cast<uint8_t*>(malloc(size + sizeof(VehiclePart) * n)) : nullptr;
    if (!block) return logf("[pe] sin catalogo de piezas de coche: %u piezas", n);
    memset(block, 0, size);
    VehiclePart* const parts = reinterpret_cast<VehiclePart*>(block + size);
    world_all_parts(parts, n);
    uint32_t* const at = reinterpret_cast<uint32_t*>(block + 0x80);
    Item* const items = reinterpret_cast<Item*>(block + 0x80 + places);
    for (uint32_t i = 0; i < n; i++) {
        items[i].about = parts[i].about, items[i].alone = parts[i].alone, items[i].item = parts[i].item;
        at[i] = static_cast<uint32_t>(reinterpret_cast<uint8_t*>(&items[i]) - block);
    }
    g_catalog.count = n, g_catalog.places = at;
    const uint64_t shown[2] = {reinterpret_cast<uint64_t>(&g_catalog), reinterpret_cast<uint64_t>(block)};
    memcpy(reinterpret_cast<void*>(g_image + kPcItemCatalog), shown, sizeof shown);
    logf("[pe] catalogo de piezas de coche: %u, %u KB", n, static_cast<uint32_t>(size >> 10));
}

uint8_t g_weather[kWeatherSize];
void sync_weather() {
    uint8_t* const game = world_weather();
    if (!game) return;
    uint8_t* const mod = reinterpret_cast<uint8_t*>(g_image + kPcWeather);
    for (uint32_t i = 0; i < kWeatherSize; i += 4) {
        if (memcmp(mod + i, g_weather + i, 4)) memcpy(game + i, mod + i, 4);
        else memcpy(mod + i, game + i, 4);
        memcpy(g_weather + i, mod + i, 4);
    }
}

void show_script_heap() {
    const uint64_t shown[2] = {world_script_heap(), world_script_heap_size()};
    memcpy(reinterpret_cast<void*>(g_image + kPcScriptHeap), &shown[0], 8);
    memcpy(reinterpret_cast<void*>(g_image + kPcScriptHeapSize), &shown[1], 8);
}

constexpr uint32_t kApart = 0xE0;
constexpr uint32_t kEvery = 10, kForget = 60000;
static_assert(kPoliceFiles * kApart <= kPcLowSize && kApart >= kPoliceFile, "las fichas no caben");
uint64_t g_low;
uint64_t g_ids[kPoliceFiles];
alignas(16) uint8_t g_was[kPoliceFiles][kPoliceFile];
bool g_asked;
uint32_t g_asked_at, g_done_at;

uint8_t* copy_at(uint32_t i) { return reinterpret_cast<uint8_t*>(g_low + i * kApart); }

void hand_over(uint32_t entity, uint32_t i) {
    for (uint32_t at = 0; at < kPoliceFile; at += 4) {
        uint32_t was, now;
        memcpy(&was, g_was[i] + at, 4), memcpy(&now, copy_at(i) + at, 4);
        if (was == now) continue;
        const bool done = world_police_change(entity, g_ids[i], at, was, now);
        static int told;
        if (told < 20) told++, logf("[pe] ficha de la policia: +%#x de %08X a %08X%s", at, was, now, done ? "" : ", pero el juego la habia cambiado");
    }
}
void show(uint32_t i, uint64_t id, const uint8_t* data) {
    g_ids[i] = id;
    memcpy(g_was[i], data, kPoliceFile);
    memcpy(copy_at(i), data, kPoliceFile);
}
void drop(uint32_t i) {
    g_ids[i] = 0;
    memset(g_was[i], 0, kPoliceFile);
    memset(copy_at(i), 0, kPoliceFile);
}
int index_of(const uint64_t* ids, uint32_t n, uint64_t id) {
    for (uint32_t i = 0; i < n; i++)
        if (ids[i] == id) return static_cast<int>(i);
    return -1;
}
void tell(const PoliceFiles& now) {
    static uint32_t before;
    if (now.count == before) return;
    before = now.count;
    uint32_t head[2] = {}, seen[2] = {}, tier[2] = {};
    if (now.count) memcpy(head, now.data[0], 8), memcpy(seen, now.data[0] + 0xC0, 8), memcpy(tier, now.data[0] + 0xD0, 8);
    static int told;
    if (told < 20) told++, logf("[pe] fichas de la policia: %u; la primera %u/%u, %u/%u, nivel %08X %08X", now.count, head[0], head[1], seen[0], seen[1], tier[0], tier[1]);
}
void update() {
    static PoliceFiles now;
    g_done_at = clock_ms();
    const uint32_t entity = world_entity(player_ref());
    for (uint32_t i = 0; i < kPoliceFiles; i++)
        if (g_ids[i]) hand_over(entity, i);
    if (!world_police_files(entity, &now)) now.count = 0;
    tell(now);
    for (uint32_t i = 0; i < kPoliceFiles; i++)
        if (g_ids[i] && index_of(now.id, now.count, g_ids[i]) < 0) drop(i);
    for (uint32_t k = 0; k < now.count; k++) {
        int i = index_of(g_ids, kPoliceFiles, now.id[k]);
        if (i < 0) i = index_of(g_ids, kPoliceFiles, 0);
        if (i >= 0) show(static_cast<uint32_t>(i), now.id[k], now.data[k]);
    }
    if (now.count) g_asked_at = g_done_at;
}
}

void pc_world_install(uint64_t image) {
    shelf_memory(&malloc, &free);
    g_image = image;
    g_low = image + kPcLowPage;
    g_fill_watched = g_vest_watched = g_strip_watched = g_text_watched = g_eye_watched = g_label_watched = false;
    g_fill_orig = g_vest_orig = g_strip_orig = g_text_orig = g_eye_orig = g_label_orig[0] = g_label_orig[1] = 0;
    g_player_slot = 0;
    const uint32_t zero = 0;
    memcpy(reinterpret_cast<void*>(image + kPcNoItem), &zero, 4);
    sync_look_globals(false);
    memset(g_weather, 0, sizeof g_weather);
    if (const uint8_t* const game = world_weather()) memcpy(g_weather, game, sizeof g_weather);
    memcpy(reinterpret_cast<void*>(image + kPcWeather), g_weather, sizeof g_weather);
}
uint64_t pc_world_ped_pool() {
    for (int i = 0; i < kPedSlots; i++) g_lives[i] = 1u << 17;
    return reinterpret_cast<uint64_t>(&g_pool);
}
uint64_t pc_world_ped(const uint64_t* who) {
    const WorldRef ref = {who[0], who[1]};
    return look_ped(ref) || same(ref, player_ref()) ? object_view(ref, world_entity(ref), true) : 0;
}
bool pc_world_who(uint64_t object, WorldRef* who) {
    const WorldRef* const r = ref_of(object);
    return r && (*who = *r, true);
}
uint64_t pc_world_player(uint32_t* number) {
    Object& me = g_objects[g_player_slot];
    if (!me.entity) me.entity = kUnknownPlayer;
    *number = me.entity;
    return reinterpret_cast<uint64_t>(&me);
}

void pc_world_look(uint64_t from, uint64_t end) {
    if (!g_low || end <= g_low || from >= g_low + kPcLowSize) return;
    g_asked = true;
    g_asked_at = clock_ms();
    update();
}
void pc_world_read(uint64_t from, void* to, uint64_t n) {
    const uint64_t heap = world_script_heap(), ours = world_script_list_type(), theirs = g_image + kPcScriptListType;
    if (!g_image || !heap || from < heap || from >= heap + world_script_heap_size()) return;
    uint8_t* const out = static_cast<uint8_t*>(to);
    for (uint64_t at = -from & 7; at + 8 <= n; at += 8)
        if (!memcmp(out + at, &ours, 8)) memcpy(out + at, &theirs, 8);
}
void pc_world_frame() {
    if (g_image) show_catalog(), sync_weather(), show_script_heap(), sync_look_globals(true), sync_ped_pool(), watch_look_hooks();
    if (shelf_frame()) {
        const CatalogStates now = world_catalogs();
        logf("[pe] catalogos en orden (el juego: piezas %d, juegos %d, colores %d)", now.items, now.kits, now.colours);
    }
    if (!g_asked) return;
    const uint32_t now = clock_ms();
    if (now - g_asked_at > kForget) g_asked = false;
    else if (now - g_done_at >= kEvery) update();
}

uint64_t pc_world_call(PcCall which) {
    switch (which) {
    case PcCall::EntityObject: return reinterpret_cast<uint64_t>(&Ms<&entity_object>::call);
    case PcCall::VehicleObject: return reinterpret_cast<uint64_t>(&Ms<&vehicle_object>::call);
    case PcCall::PartsOf: return reinterpret_cast<uint64_t>(&Ms<&parts_of>::call);
    case PcCall::PartIn: return reinterpret_cast<uint64_t>(&Ms<&part_in>::call);
    case PcCall::ModelInfo: return reinterpret_cast<uint64_t>(&Ms<&model_info>::call);
    case PcCall::LookKey: return reinterpret_cast<uint64_t>(&Ms<&look_key_of>::call);
    case PcCall::LookFile: return reinterpret_cast<uint64_t>(&Ms<&look_file_of>::call);
    case PcCall::PutOn: return reinterpret_cast<uint64_t>(&Ms<&put_on>::call);
    case PcCall::FitPart: return reinterpret_cast<uint64_t>(&Ms<&fit_part>::call);
    case PcCall::PartSlots: return reinterpret_cast<uint64_t>(&Ms<&part_slots>::call);
    case PcCall::SlotParts: return reinterpret_cast<uint64_t>(&Ms<&slot_parts>::call);
    case PcCall::PiecesOf: return reinterpret_cast<uint64_t>(&Ms<&pieces_of>::call);
    case PcCall::TakeOff: return reinterpret_cast<uint64_t>(&Ms<&take_off>::call);
    case PcCall::TakeOffItem: return reinterpret_cast<uint64_t>(&Ms<&take_off_item>::call);
    case PcCall::PieceKeyOf: return reinterpret_cast<uint64_t>(&Ms<&piece_key>::call);
    case PcCall::PieceReady: return reinterpret_cast<uint64_t>(&Ms<&piece_ready>::call);
    case PcCall::PieceLoad: return reinterpret_cast<uint64_t>(&Ms<&piece_load>::call);
    case PcCall::OutfitNew: return reinterpret_cast<uint64_t>(&Ms<&outfit_new>::call);
    case PcCall::OutfitTie: return reinterpret_cast<uint64_t>(&Ms<&outfit_tie>::call);
    case PcCall::OutfitFill: return reinterpret_cast<uint64_t>(&Ms<&outfit_fill>::call);
    case PcCall::OutfitBuild: return reinterpret_cast<uint64_t>(&Ms<&outfit_build>::call);
    case PcCall::OutfitBuilt: return reinterpret_cast<uint64_t>(&Ms<&outfit_built>::call);
    case PcCall::OutfitFree: return reinterpret_cast<uint64_t>(&Ms<&outfit_free>::call);
    case PcCall::KitHasTag: return reinterpret_cast<uint64_t>(&Ms<&kit_has_tag>::call);
    case PcCall::OutfitOf: return reinterpret_cast<uint64_t>(&Ms<&outfit_of>::call);
    case PcCall::KitOf: return reinterpret_cast<uint64_t>(&Ms<&kit_of>::call);
    case PcCall::SetListOf: return reinterpret_cast<uint64_t>(&Ms<&set_list_of>::call);
    case PcCall::SetOf: return reinterpret_cast<uint64_t>(&Ms<&set_of>::call);
    case PcCall::UnlockFind: return reinterpret_cast<uint64_t>(&Ms<&unlock_find>::call);
    case PcCall::ItemOfId: return reinterpret_cast<uint64_t>(&Ms<&item_of_id>::call);
    case PcCall::VestOff: return reinterpret_cast<uint64_t>(&Ms<&vest_off_pc>::call);
    case PcCall::Strip: return reinterpret_cast<uint64_t>(&Ms<&strip_pc>::call);
    case PcCall::MakeText: return reinterpret_cast<uint64_t>(&Ms<&make_text_pc>::call);
    case PcCall::EyeTake: return reinterpret_cast<uint64_t>(&Ms<&eye_take_pc>::call);
    case PcCall::SetLabel: return reinterpret_cast<uint64_t>(&Ms<&set_label_pc>::call);
    case PcCall::FindChild: return reinterpret_cast<uint64_t>(&Ms<&find_child>::call);
    case PcCall::FindItem: return reinterpret_cast<uint64_t>(&Ms<&find_item>::call);
    case PcCall::RoomInSlot: return reinterpret_cast<uint64_t>(&Ms<&room_in_slot>::call);
    case PcCall::SlotLimit: return reinterpret_cast<uint64_t>(&Ms<&slot_limit>::call);
    case PcCall::SlotPending: return reinterpret_cast<uint64_t>(&Ms<&slot_pending>::call);
    default: return 0;
    }
}

}
}
