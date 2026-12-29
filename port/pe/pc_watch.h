#pragma once
#include <stdint.h>
#include <string.h>

#include "../../host/core/watch.h"

namespace vp {
namespace pe {

void logf(const char* format, ...) __attribute__((format(printf, 1, 2)));

struct PcWatchBridge {
    static constexpr size_t kSnapBytes = 14;
    uint32_t pc_rva;
    uint64_t ps5_target; // function VA when !is_native; native ID when is_native
    uint64_t bridge_fn;
    const char* label;
    bool is_native;
    bool watched;
    bool have_snap;
    uint8_t snap[kSnapBytes];
    uint64_t ps5_fn;
    uint64_t orig;

    void init(uint64_t image, uint32_t rva, uint64_t target, uint64_t bridge, bool native, const char* msg) {
        pc_rva = rva;
        ps5_target = target;
        bridge_fn = bridge;
        label = msg;
        is_native = native;
        watched = false;
        have_snap = false;
        ps5_fn = 0;
        orig = 0;
        if (image && rva) snapshot(image);
    }

    void snapshot(uint64_t image) {
        if (!image || !pc_rva) return;
        memcpy(snap, reinterpret_cast<const void*>(image + pc_rva), kSnapBytes);
        have_snap = true;
    }

    bool poll(uint64_t image, bool extra_trigger = false) {
        if (!image || !ps5_target) return false;
        if (!ps5_fn) ps5_fn = is_native ? watch_address_of(ps5_target) : ps5_target;
        if (!ps5_fn) return false;
        if (!watched) {
            const auto* const site = reinterpret_cast<const uint8_t*>(image + pc_rva);
            const bool changed = !have_snap || memcmp(site, snap, kSnapBytes) != 0;
            const bool jump = site[0] == 0xE9 || site[0] == 0xFF;
            if (!extra_trigger && !(changed && jump)) return false;
            watched = true;
            if (is_native) watch_native(ps5_target, bridge_fn);
            else watch_function(ps5_target, bridge_fn);
        }
        if (!__atomic_load_n(&orig, __ATOMIC_ACQUIRE)) {
            if (const uint64_t o = watch_original(ps5_fn)) {
                __atomic_store_n(&orig, o, __ATOMIC_RELEASE);
                if (label) logf("[pe] %s", label);
                return true;
            }
        }
        return false;
    }

    // Returns the unpatched/trampoline callable for *_ps5 hooks; returns 0 if unavailable (never recurses into ps5_fn).
    uint64_t trampoline() const {
        if (const uint64_t o = __atomic_load_n(&orig, __ATOMIC_ACQUIRE)) return o;
        const uint64_t fn = ps5_fn ? ps5_fn : (is_native ? watch_address_of(ps5_target) : ps5_target);
        return fn ? watch_original(fn) : 0;
    }

    // Returns the callable for *_pc bridges: trampoline when hooked, or the unhooked PS5 function directly.
    uint64_t target() const {
        if (const uint64_t o = trampoline()) return o;
        return ps5_fn ? ps5_fn : (is_native ? watch_address_of(ps5_target) : ps5_target);
    }
};

}
}
