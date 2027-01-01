#include "camera.h"

#include <string.h>

#ifdef VP_PS5
#include "host_camera.h"
#endif

namespace vp {
namespace {

CameraGame g_game;

constexpr uint32_t kGroup = 0x110, kPlaces = 16, kCells = 0x10, kCell = 0x10, kPointer = 8;
constexpr uint8_t kFree = 0x80;
constexpr uint32_t kMostGroups = 1u << 16, kMostSteps = 64;
constexpr uint32_t kBefore = 0x9C;

template <class T> T at(uint64_t p) { T v; memcpy(&v, reinterpret_cast<const void*>(p), sizeof v); return v; }
bool pointer(uint64_t p) { return p >= 0x10000 && !(p >> 47) && p % 8 == 0; }
bool finite_f(float x) {
    uint32_t bits = 0;
    memcpy(&bits, &x, sizeof bits);
    return (bits & 0x7F800000u) != 0x7F800000u;
}
bool finite3(const float v[4]) { return finite_f(v[0]) && finite_f(v[1]) && finite_f(v[2]); }
float len2_3(const float v[4]) { return v[0] * v[0] + v[1] * v[1] + v[2] * v[2]; }

}

void camera_install(const CameraGame& game) { g_game = game; }
bool camera_known() { return g_game.components && g_game.functions && g_game.active && g_game.active < kCameraSize; }

uint64_t camera_component(bool (*readable)(uint64_t, uint64_t)) {
    if (!camera_known() || !readable(g_game.components, 2 * sizeof(uint64_t))) return 0;
    const uint32_t groups = at<uint32_t>(g_game.components);
    const uint64_t table = at<uint64_t>(g_game.components + 8);
    if (!groups || groups & (groups - 1) || groups > kMostGroups || !pointer(table)) return 0;
    const uint8_t mark = g_game.key & 0x7f;
    for (uint32_t step = 0; step < groups && step < kMostSteps; step++) {
        const uint64_t group = table + uint64_t{((g_game.key >> 7) + step) & (groups - 1)} * kGroup;
        if (!readable(group, kGroup)) return 0;
        bool last = false;
        for (uint32_t i = 0; i < kPlaces; i++) {
            const uint8_t now = at<uint8_t>(group + i);
            last |= now == kFree;
            const uint64_t cell = group + kCells + i * kCell;
            if (now != mark || at<uint32_t>(cell) != g_game.key) continue;
            const uint64_t found = at<uint64_t>(cell + kPointer);
            return pointer(found) && readable(found, kCameraSize) && at<uint64_t>(found) == g_game.functions ? found : 0;
        }
        if (last) return 0;
    }
    return 0;
}

bool camera_ask(uint64_t component, uint32_t field, int32_t was, int32_t view) {
    if (field != kCameraOnce && field != kCameraRequest) return false;
    if (view != kViewNone && view != kViewThird && view != kViewFirst) return false;
    if (!__atomic_compare_exchange_n(reinterpret_cast<int32_t*>(component + field), &was, view, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) return false;
    const auto active = [&](uint8_t on) { __atomic_store_n(reinterpret_cast<uint8_t*>(component + g_game.active), on, __ATOMIC_SEQ_CST); };
    if (field == kCameraRequest && view == kViewNone) {
        int32_t first = kViewFirst;
        __atomic_compare_exchange_n(reinterpret_cast<int32_t*>(component + kBefore), &first, kViewThird, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
        active(0);
    }
    if (field == kCameraOnce && view != kViewNone) active(1);
    return true;
}

bool camera_viewport(CameraViewport* out, bool (*readable)(uint64_t, uint64_t)) {
    if (!out || !readable) return false;
#if defined(VP_PS5) && defined(VP_CAMERA_VP_SLOT) && defined(VP_CAMERA_VIEWPORTS)
    uint64_t slot_va = VP_CAMERA_VP_SLOT;
    uint64_t vps_va = VP_CAMERA_VIEWPORTS;
    if (!slot_va || !vps_va) return false;
    __asm__("" : "+r"(slot_va), "+r"(vps_va));
    if (!readable(slot_va, 8)) return false;
    constexpr uint32_t kStride = 0x730;
    const uint32_t primary = at<uint32_t>(slot_va) & 1u;
    for (uint32_t attempt = 0; attempt < 2; attempt++) {
        const uint32_t idx = primary ^ attempt;
        const uint64_t vp = vps_va + static_cast<uint64_t>(idx) * kStride;
        if (!readable(vp + 0xC0, 0x40) || !readable(vp + 0x6D0, 0x10)) continue;
        CameraViewport c{};
        memcpy(c.right, reinterpret_cast<const void*>(vp + 0xC0), 16);
        memcpy(c.up, reinterpret_cast<const void*>(vp + 0xD0), 16);
        memcpy(c.back, reinterpret_cast<const void*>(vp + 0xE0), 16);
        memcpy(c.pos, reinterpret_cast<const void*>(vp + 0xF0), 16);
        memcpy(c.frustum, reinterpret_cast<const void*>(vp + 0x6D0), 16);
        c.right[3] = 0.0f;
        c.up[3] = 0.0f;
        c.back[3] = 0.0f;
        c.pos[3] = 1.0f;
        const float r2 = len2_3(c.right), u2 = len2_3(c.up), b2 = len2_3(c.back);
        if (!finite3(c.right) || !finite3(c.up) || !finite3(c.back) || !finite3(c.pos)) continue;
        if (r2 < 0.5f || r2 > 1.5f || u2 < 0.5f || u2 > 1.5f || b2 < 0.5f || b2 > 1.5f) continue;
        if (!finite_f(c.frustum[0]) || !finite_f(c.frustum[1]) || !finite_f(c.frustum[2]) || !finite_f(c.frustum[3])) continue;
        if (c.frustum[2] < 5.0f || c.frustum[2] > 150.0f || c.frustum[3] < 0.5f || c.frustum[3] > 5.0f) continue;
        if (c.frustum[0] <= 0.005f || c.frustum[0] >= 50.0f) c.frustum[0] = 0.15f;
        if (c.frustum[1] <= c.frustum[0] + 1.0f || c.frustum[1] >= 200000.0f) c.frustum[1] = 10000.0f;
        *out = c;
        return true;
    }
#endif
    return false;
}

}
