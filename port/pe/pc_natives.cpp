#include "pc_natives.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "../../host/core/watch.h"
#include "../win32/pcimage.h"
#include "abi.h"
#include "host_pc_natives.h"
#include "host_slack.h"
#include "pc_script.h"
#include "pc_text.h"
#include "thread.h"

namespace vp { uint64_t any_native_va(uint64_t id); }

extern "C" {
void nativeInit(uint64_t id);
}

namespace vp {
namespace pe {
void logf(const char* format, ...) __attribute__((format(printf, 1, 2)));
namespace {

static_assert(offsetof(PcNativeContext, argc) == 0x10 && offsetof(PcNativeContext, room) == 0x14, "contexto de PC");
constexpr uint32_t kMostArgs = 16, kMostResults = 16, kResults = 2;
PcNativeStats g_stats;
volatile uint64_t g_game_home = VP_HOME;

struct RevNative { uint32_t ps5, pc; };
RevNative* g_rev_natives;
int g_rev_count;
bool g_rev_built;

void rev_sift(RevNative* a, int root, int n) {
    while (true) {
        int big = root;
        const int l = root * 2 + 1, r = l + 1;
        if (l < n && a[l].ps5 > a[big].ps5) big = l;
        if (r < n && a[r].ps5 > a[big].ps5) big = r;
        if (big == root) break;
        const RevNative tmp = a[root];
        a[root] = a[big], a[big] = tmp;
        root = big;
    }
}
void build_rev_natives() {
    if (g_rev_built) return;
    g_rev_built = true;
    if (vp_pc_native_count <= 0) return;
    g_rev_natives = static_cast<RevNative*>(malloc(sizeof(RevNative) * static_cast<size_t>(vp_pc_native_count)));
    if (!g_rev_natives) return;
    const uint64_t home = g_game_home;
    int n = 0;
    for (int i = 0; i < vp_pc_native_count; i++) {
        const uint64_t va = any_native_va(vp_pc_native_id[i]);
        if (va > home && va - home < 0x100000000ull)
            g_rev_natives[n++] = {static_cast<uint32_t>(va - home), vp_pc_native_rva[i]};
    }
    for (int i = n / 2 - 1; i >= 0; i--) rev_sift(g_rev_natives, i, n);
    for (int i = n - 1; i > 0; i--) {
        const RevNative tmp = g_rev_natives[0];
        g_rev_natives[0] = g_rev_natives[i], g_rev_natives[i] = tmp;
        rev_sift(g_rev_natives, 0, i);
    }
    g_rev_count = n;
}

void run(const PcNativeContext* c, uint64_t id) {
    if (!c || !c->ret || (c->argc && !c->args)) return;
    if (c->argc > kMostArgs) {
        if (g_stats.refused++ == 0) logf("[pe] un native con %u argumentos: no caben", c->argc);
        return;
    }
    g_stats.calls++;
    nativeInit(id);
    for (uint32_t i = 0; i < c->argc; i++) text_push(c->args[i]);
    const uint64_t* const r = text_call();
    const uint32_t room = c->room ? c->room : kResults;
    if (r) memcpy(c->ret, r, (room < kMostResults ? room : kMostResults) * sizeof *r);
}

constexpr int kHookSlots = 24;
struct NativeSlot {
    uint32_t pc_rva;
    uint8_t first_byte;
    bool watched, logged;
    uint64_t id, ps5_fn, orig_ps5;
};
NativeSlot g_slots[kHookSlots];
int g_slot_count;

template <int I>
void call_orig(PcNativeContext* ctx) {
    NativeSlot& s = g_slots[I];
    uint64_t fn = __atomic_load_n(&s.orig_ps5, __ATOMIC_ACQUIRE);
    if (!fn && s.ps5_fn) fn = watch_original(s.ps5_fn);
    if (!fn) fn = s.ps5_fn ? s.ps5_fn : watch_address_of(s.id);
    if (fn) reinterpret_cast<void (*)(NativeCtx*)>(fn)(reinterpret_cast<NativeCtx*>(ctx));
}

template <int I>
void bridge_ps5(NativeCtx* ctx) {
    NativeSlot& s = g_slots[I];
    if (s.pc_rva && pc_base()) {
        pc_script_sync_live();
        if (thread_ensure_gs()) {
            reinterpret_cast<MsFn<void, PcNativeContext*>>(pc_base() + s.pc_rva)(reinterpret_cast<PcNativeContext*>(ctx));
            return;
        }
    }
    call_orig<I>(reinterpret_cast<PcNativeContext*>(ctx));
}

#define SLOT_ORIG(i) reinterpret_cast<uint64_t>(&Ms<&call_orig<i>>::call)
#define SLOT_BRIDGE(i) reinterpret_cast<uint64_t>(&bridge_ps5<i>)
const uint64_t kOrigFns[kHookSlots] = {
    SLOT_ORIG(0),  SLOT_ORIG(1),  SLOT_ORIG(2),  SLOT_ORIG(3),  SLOT_ORIG(4),  SLOT_ORIG(5),
    SLOT_ORIG(6),  SLOT_ORIG(7),  SLOT_ORIG(8),  SLOT_ORIG(9),  SLOT_ORIG(10), SLOT_ORIG(11),
    SLOT_ORIG(12), SLOT_ORIG(13), SLOT_ORIG(14), SLOT_ORIG(15), SLOT_ORIG(16), SLOT_ORIG(17),
    SLOT_ORIG(18), SLOT_ORIG(19), SLOT_ORIG(20), SLOT_ORIG(21), SLOT_ORIG(22), SLOT_ORIG(23),
};
const uint64_t kBridgeFns[kHookSlots] = {
    SLOT_BRIDGE(0),  SLOT_BRIDGE(1),  SLOT_BRIDGE(2),  SLOT_BRIDGE(3),  SLOT_BRIDGE(4),  SLOT_BRIDGE(5),
    SLOT_BRIDGE(6),  SLOT_BRIDGE(7),  SLOT_BRIDGE(8),  SLOT_BRIDGE(9),  SLOT_BRIDGE(10), SLOT_BRIDGE(11),
    SLOT_BRIDGE(12), SLOT_BRIDGE(13), SLOT_BRIDGE(14), SLOT_BRIDGE(15), SLOT_BRIDGE(16), SLOT_BRIDGE(17),
    SLOT_BRIDGE(18), SLOT_BRIDGE(19), SLOT_BRIDGE(20), SLOT_BRIDGE(21), SLOT_BRIDGE(22), SLOT_BRIDGE(23),
};
#undef SLOT_ORIG
#undef SLOT_BRIDGE

}

bool pc_native_at(uint32_t rva, uint64_t* id) {
    int lo = 0, hi = vp_pc_native_count;
    while (lo < hi) {
        const int mid = (lo + hi) / 2;
        if (vp_pc_native_rva[mid] < rva) lo = mid + 1;
        else hi = mid;
    }
    if (lo == vp_pc_native_count || vp_pc_native_rva[lo] != rva) return false;
    *id = vp_pc_native_id[lo];
    return true;
}
uint64_t pc_ps5_game_base() { return g_game_home; }
bool pc_native_to_ps5_rva(uint32_t pc_rva, uint32_t* ps5_rva) {
    uint64_t id = 0;
    if (!pc_native_at(pc_rva, &id)) return false;
    const uint64_t va = any_native_va(id);
    if (va <= g_game_home || va - g_game_home >= 0x100000000ull) return false;
    *ps5_rva = static_cast<uint32_t>(va - g_game_home);
    return true;
}
bool ps5_rva_to_pc_native(uint32_t ps5_rva, uint32_t* pc_rva) {
    build_rev_natives();
    if (!g_rev_natives || !g_rev_count) return false;
    int lo = 0, hi = g_rev_count;
    while (lo < hi) {
        const int mid = (lo + hi) / 2;
        if (g_rev_natives[mid].ps5 < ps5_rva) lo = mid + 1;
        else hi = mid;
    }
    if (lo == g_rev_count || g_rev_natives[lo].ps5 != ps5_rva) return false;
    *pc_rva = g_rev_natives[lo].pc;
    return true;
}
uint64_t pc_native_gate() { return reinterpret_cast<uint64_t>(&Ms<&run>::call); }
uint64_t pc_native_register(uint32_t pc_rva, uint8_t first_byte) {
    uint64_t id = 0;
    if (!pc_native_at(pc_rva, &id)) return 0;
    for (int i = 0; i < g_slot_count; i++)
        if (g_slots[i].pc_rva == pc_rva) return kOrigFns[i];
    if (g_slot_count >= kHookSlots) return 0;
    const int i = g_slot_count++;
    g_slots[i] = {pc_rva, first_byte, false, false, id, watch_address_of(id), 0};
    return kOrigFns[i];
}
void pc_natives_frame() {
    const uint64_t base = pc_base();
    if (!base) return;
    for (int i = 0; i < g_slot_count; i++) {
        NativeSlot& s = g_slots[i];
        if (!s.ps5_fn) s.ps5_fn = watch_address_of(s.id);
        if (!s.ps5_fn) continue;
        if (!s.watched) {
            const uint8_t now = *reinterpret_cast<const uint8_t*>(base + s.pc_rva);
            if (now == s.first_byte || (now != 0xE9 && now != 0xFF)) continue;
            s.watched = true;
            watch_native(s.id, kBridgeFns[i]);
        }
        if (s.watched && !s.logged) {
            const uint64_t orig = watch_original(s.ps5_fn);
            if (orig) {
                __atomic_store_n(&s.orig_ps5, orig, __ATOMIC_RELEASE);
                s.logged = true;
                logf("[pe] native de PC +%#x enganchado (id %016llx)", s.pc_rva, static_cast<unsigned long long>(s.id));
            }
        }
    }
}
PcNativeStats pc_native_stats() { return g_stats; }

}
}
