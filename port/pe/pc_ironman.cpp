#include "pc_ironman.h"

#include <math.h>
#include <string.h>

#include "../../host/core/camera.h"
#include "../../host/core/world.h"
#include "../win32/pcimage.h"
#include "abi.h"
#include "gone.h"
#include "host_api.h"
#include "pc_pose.h"
#include "pc_tick.h"
#include "pc_world.h"
#include "thread.h"
#include "win.h"

#if defined(VP_PS5) || defined(__FreeBSD__)
#define VP_IRON_PS5 1
#endif

extern "C" {
void nativeInit(uint64_t id);
void nativePush64(uint64_t value);
uint64_t* nativeCall();
}

namespace vp {
namespace pe {
namespace {

constexpr uint32_t kPlayerAt = 0x0AB56E38;
constexpr uint64_t kNativePlayerPedId              = 0x6471F11FF69D8A77ull;
constexpr uint64_t kNativeGetEntityCoords          = 0x6C660BB25792A0F9ull;
constexpr uint64_t kNativeGetEntitySpeedVector     = 0x95BE623A0D24F67Eull;
constexpr uint64_t kNativeSetEntityCoordsNoOffset  = 0x53E25C7ADC65CCAEull;
constexpr uint64_t kNativeSetEntityVelocity        = 0x91692E90E3664484ull;
constexpr uint64_t kNativeSetEntityAngularVelocity = 0x6C024422F1CAC1EAull;
constexpr uint64_t kNativeSetEntityHeading         = 0xBA3B9AE430D463F9ull;
constexpr uint64_t kNativeSetEntityRotation        = 0x0121BBE16337CEB2ull;
constexpr uint64_t kNativeIsEntityInAir            = 0xB68DFF497791C813ull;
constexpr uint64_t kNativeSetEntityMaxSpeed        = 0x92685101D5F8B3BFull;
constexpr uint64_t kNativeSetEntityHasGravity      = 0x5EF7C058F31248D7ull;
constexpr uint64_t kNativeSetPedGravity            = 0x495269F5600BB849ull;
constexpr uint64_t kNativeSetPedCanRagdoll         = 0xA95AB1D54ED7C88Full;
constexpr uint64_t kNativeClearPedTasks            = 0xE9500D321E10C3EDull;
constexpr uint64_t kNativeIsPedInAnyVehicle        = 0xE2DA35F466854298ull;
constexpr uint64_t kNativeGetHeightAboveGround     = 0x5F709C16F2C4A451ull;
#ifdef VP_IRON_PS5
constexpr uint64_t kNativeSetEntityAlpha           = 0xE2618458F20896D4ull;
constexpr uint64_t kNativeResetEntityAlpha         = 0xB88626548BB4610Bull;
#endif
constexpr uint64_t kNativeGetFinalRenderedCamCoord = 0x13D4BE90ACAD1FDAull;
constexpr uint64_t kNativeGetFinalRenderedCamRot   = 0x7A22D9359FD97A42ull;
constexpr uint64_t kNativeGetFinalRenderedCamFov   = 0xE1AF7095FB508868ull;
constexpr uint64_t kNativeGetFinalRenderedCamNear  = 0x5C1AA3DF0CD60C71ull;
constexpr uint64_t kNativeGetFinalRenderedCamFar   = 0x8F2AF5909D142522ull;
constexpr uint64_t kNativeGetGameplayCamCoord      = 0xF467A691A6ACDFDFull;
constexpr uint64_t kNativeGetGameplayCamRot        = 0xA7D6A859FDAD2D4Aull;
constexpr uint64_t kNativeGetGameplayCamFov        = 0x311391AF095691A5ull;
constexpr uint64_t kNativeGetAspectRatio           = 0xF9F0FE6C20641BA6ull;
constexpr uint64_t kNativeStartExpSyncLosProbe     = 0x5CE1AA79C886F927ull;
constexpr uint64_t kNativeGetShapeTestResult       = 0xAEF704E212175383ull;
constexpr uint64_t kNativeUseParticleFxAsset       = 0x3DCB22ED5EF24F80ull;
constexpr uint64_t kNativeStartPtfxLoopedEntBone   = 0x4F8D9BFB6F7973B3ull;
constexpr uint64_t kNativeStopPtfxLooped           = 0xF774ECC4DD68F0C5ull;

constexpr uint8_t kOrigFrame      = 0x56;
constexpr uint8_t kOrigController = 0x4C;
constexpr uint8_t kOrigIntegrator = 0xC5;
constexpr uint8_t kOrigCloth      = 0x41;
constexpr uint8_t kOrigPart       = 0x41;

constexpr uint32_t kPhysHandle = 0x00010001u;
constexpr uint16_t kPhysGen    = 1;
constexpr uint32_t kRaySlots   = 64;

struct Site { uint32_t rva, room; };
constexpr Site kSites[] = {
    {kPcIronFrame, 11},
    {kPcIronController, 11},
    {kPcIronAnim1, 13},
    {kPcIronAnim2, 13},
    {kPcIronIntegrator, 17},
    {kPcIronSkel2, 36},
    {kPcIronSkel6, 13},
    {kPcIronSkel5, 13},
    {kPcIronSkelUpdate, 13},
    {kPcIronCloth, 13},
    {kPcIronPart, 13},
    {kPcIronSkel4, 13},
    {kPcIronSkel3, 13},
};
constexpr size_t kSiteCount = sizeof kSites / sizeof kSites[0];
constexpr uint32_t kMaxSiteRoom = 48;

struct alignas(8) FakeUiApp {
    uint8_t pad0[0x08];
    uint32_t hash0;
    uint8_t pad1[0x24];
    uint32_t hash1;
    uint32_t flags;
    uint16_t flags2;
    uint8_t state;
    uint8_t pad2[5];
};
static_assert(offsetof(FakeUiApp, hash0) == 0x08 && offsetof(FakeUiApp, hash1) == 0x30 &&
              offsetof(FakeUiApp, flags) == 0x34 && offsetof(FakeUiApp, flags2) == 0x38 &&
              offsetof(FakeUiApp, state) == 0x3A, "FakeUiApp");
struct alignas(8) FakeUiEntry { uint32_t hash, pad; uint64_t app; };
struct alignas(8) FakeUiMgr { uint8_t pad0[0x20]; uint64_t entries; uint16_t count, cap; uint8_t pad1[4]; };
static_assert(offsetof(FakeUiMgr, entries) == 0x20 && offsetof(FakeUiMgr, count) == 0x28, "FakeUiMgr");

struct alignas(16) PhysEntry {
    uint64_t inst;
    uint16_t gen;
    uint8_t pad[6];
};
static_assert(sizeof(PhysEntry) == 16, "PhysEntry");

alignas(16) uint8_t g_fake_ctrl[0x1000];
alignas(16) uint8_t g_fake_body[0x200];
alignas(16) uint8_t g_fake_inst[0x100];
alignas(16) uint8_t g_fake_ped_phys[0x80];
alignas(16) uint64_t g_fake_drawn[4] = {1, 1, 1, 1};
alignas(16) uint8_t g_fake_ray_insts[kRaySlots][0x40];
alignas(16) PhysEntry g_fake_phys_entries[2 + kRaySlots];
alignas(16) uint8_t g_fake_phys_level[0x80];
FakeUiApp g_fake_ui_apps[2];
FakeUiEntry g_fake_ui_entries[2];
FakeUiMgr g_fake_ui_mgr;
WorldRef g_ray_whats[kRaySlots];
uint16_t g_ray_gen[kRaySlots];
uint32_t g_ray_next;

uint8_t g_site_orig[kSiteCount][kMaxSiteRoom];
uint8_t g_eval_orig[kPcEvalEntry];
bool g_orig_saved;

uint64_t g_image;
bool g_running;
bool g_flying;
bool g_told;
bool g_reactor_searched;
uint8_t* g_reactor_on_chest;
const uint64_t* g_wheel_item;
bool g_reactor_logged;

constexpr uint32_t kMaxVisProps = 32;
struct SavedVisProp {
    uint64_t entity;
    uint32_t entity_id;
    uint16_t saved_mask;
};

bool g_vis_hidden;
bool g_vis_has_saved;
bool g_vis_alpha_fallback;
uint16_t g_vis_saved_mask;
uint16_t g_vis_hidden_mask;
WorldRef g_vis_ref;
uint32_t g_vis_entity_id;
SavedVisProp g_vis_props[kMaxVisProps];
uint32_t g_vis_prop_count;
bool g_vis_diag_logged;
bool g_vis_hook_diag_logged;
uint32_t g_vis_hidden_ticks;

template <class T> void store(void* dst, T v) { memcpy(dst, &v, sizeof v); }
template <class T> T load(const void* src) { T v; memcpy(&v, src, sizeof v); return v; }

bool patched(uint32_t rva, uint8_t orig) {
    return g_image && *reinterpret_cast<const volatile uint8_t*>(g_image + rva) != orig;
}
bool any_active() {
    return patched(kPcIronController, kOrigController) ||
           patched(kPcIronIntegrator, kOrigIntegrator) ||
           patched(kPcIronFrame, kOrigFrame);
}

bool finite_f(float x) {
    uint32_t bits;
    memcpy(&bits, &x, sizeof bits);
    return (bits & 0x7F800000u) != 0x7F800000u;
}
bool finite3(const float v[4]) { return finite_f(v[0]) && finite_f(v[1]) && finite_f(v[2]); }
float dist2_3(const float a[4], const float b[4]) {
    const float dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2];
    return dx * dx + dy * dy + dz * dz;
}
float len2_3(const float v[4]) { return v[0] * v[0] + v[1] * v[1] + v[2] * v[2]; }

void push_float(float v) {
    uint32_t bits = 0;
    memcpy(&bits, &v, sizeof bits);
    nativePush64(bits);
}
void push_vec3(const float v[4]) {
    uint64_t c[2] = {};
    memcpy(&c[0], &v[0], 8);
    memcpy(&c[1], &v[2], 4);
    nativePush64(c[0]);
    nativePush64(c[1]);
}
WorldRef native_player_ped() {
    nativeInit(kNativePlayerPedId);
    const uint64_t* const r = nativeCall();
    return r ? WorldRef{r[0], r[1]} : WorldRef{};
}
bool native_entity_coords(const WorldRef& ped, float out[4]) {
    nativeInit(kNativeGetEntityCoords);
    nativePush64(ped.a);
    nativePush64(ped.b);
    nativePush64(1);
    const uint64_t* const r = nativeCall();
    if (!r) return false;
    memcpy(out, r, 12);
    out[3] = 0.0f;
    return finite3(out);
}
bool native_entity_velocity(const WorldRef& ped, float out[4]) {
    nativeInit(kNativeGetEntitySpeedVector);
    nativePush64(ped.a);
    nativePush64(ped.b);
    nativePush64(0);
    const uint64_t* const r = nativeCall();
    if (!r) return false;
    memcpy(out, r, 12);
    out[3] = 0.0f;
    return finite3(out);
}
void native_set_velocity(const WorldRef& ped, const float v[4]) {
    nativeInit(kNativeSetEntityVelocity);
    nativePush64(ped.a);
    nativePush64(ped.b);
    push_vec3(v);
    nativeCall();
}
void native_set_angular_velocity(const WorldRef& ped, const float w[4]) {
    nativeInit(kNativeSetEntityAngularVelocity);
    nativePush64(ped.a);
    nativePush64(ped.b);
    push_vec3(w);
    nativeCall();
}
void native_set_heading(const WorldRef& ped, float heading_rad) {
    if (!finite_f(heading_rad) || heading_rad < -25.0f || heading_rad > 25.0f) return;
    nativeInit(kNativeSetEntityHeading);
    nativePush64(ped.a);
    nativePush64(ped.b);
    push_float(heading_rad);
    nativeCall();
}
void native_set_rotation(const WorldRef& ped, const float rot_rad[4], int order, bool p5) {
    if (!finite3(rot_rad)) return;
    nativeInit(kNativeSetEntityRotation);
    nativePush64(ped.a);
    nativePush64(ped.b);
    push_vec3(rot_rad);
    nativePush64(static_cast<uint64_t>(static_cast<uint32_t>(order)));
    nativePush64(p5 ? 1u : 0u);
    nativeCall();
}
bool native_is_entity_in_air(const WorldRef& ped) {
    nativeInit(kNativeIsEntityInAir);
    nativePush64(ped.a);
    nativePush64(ped.b);
    const uint64_t* const r = nativeCall();
    return r && (r[0] & 0xFFu) != 0;
}
void native_set_max_speed(const WorldRef& ped, float speed) {
    nativeInit(kNativeSetEntityMaxSpeed);
    nativePush64(ped.a);
    nativePush64(ped.b);
    push_float(speed);
    nativeCall();
}
void native_set_gravity(const WorldRef& ped, bool on) {
    nativeInit(kNativeSetEntityHasGravity);
    nativePush64(ped.a);
    nativePush64(ped.b);
    nativePush64(on ? 1 : 0);
    nativeCall();
}
void native_set_ped_gravity(const WorldRef& ped, bool on) {
    nativeInit(kNativeSetPedGravity);
    nativePush64(ped.a);
    nativePush64(ped.b);
    nativePush64(on ? 1 : 0);
    nativeCall();
}
void native_set_ragdoll(const WorldRef& ped, bool on) {
    nativeInit(kNativeSetPedCanRagdoll);
    nativePush64(ped.a);
    nativePush64(ped.b);
    nativePush64(on ? 1 : 0);
    nativeCall();
}
void native_set_coords_no_offset(const WorldRef& ped, const float pos[4]) {
    nativeInit(kNativeSetEntityCoordsNoOffset);
    nativePush64(ped.a);
    nativePush64(ped.b);
    push_vec3(pos);
    nativePush64(0);
    nativePush64(0);
    nativePush64(0);
    nativeCall();
}
void native_clear_ped_tasks(const WorldRef& ped) {
    nativeInit(kNativeClearPedTasks);
    nativePush64(ped.a);
    nativePush64(ped.b);
    nativeCall();
}
bool native_is_ped_in_vehicle(const WorldRef& ped) {
    nativeInit(kNativeIsPedInAnyVehicle);
    nativePush64(ped.a);
    nativePush64(ped.b);
    nativePush64(0);
    const uint64_t* const r = nativeCall();
    return r && (r[0] & 0xFFu) != 0;
}
float native_height_above_ground(const WorldRef& ped) {
    nativeInit(kNativeGetHeightAboveGround);
    nativePush64(ped.a);
    nativePush64(ped.b);
    nativePush64(0);
    const uint64_t* const r = nativeCall();
    if (!r) return 0.0f;
    float v = 0.0f;
    memcpy(&v, r, sizeof v);
    return finite_f(v) ? v : 0.0f;
}
#ifdef VP_IRON_PS5
void native_set_entity_alpha(const WorldRef& ped, int alpha) {
    nativeInit(kNativeSetEntityAlpha);
    nativePush64(ped.a);
    nativePush64(ped.b);
    nativePush64(static_cast<uint64_t>(static_cast<uint32_t>(alpha)));
    nativePush64(0);
    nativeCall();
}
void native_reset_entity_alpha(const WorldRef& ped) {
    nativeInit(kNativeResetEntityAlpha);
    nativePush64(ped.a);
    nativePush64(ped.b);
    nativeCall();
}
#endif

void raycast_step(const WorldRef& ped, const float pos[4], const float vel[4], float dt, float out_pos[4], float out_vel[4]) {
    const float step[3] = {vel[0] * dt, vel[1] * dt, vel[2] * dt};
    out_pos[0] = pos[0] + step[0];
    out_pos[1] = pos[1] + step[1];
    out_pos[2] = pos[2] + step[2];
    out_pos[3] = 0.0f;
    memcpy(out_vel, vel, 16);

    const float dist2 = step[0] * step[0] + step[1] * step[1] + step[2] * step[2];
    if (dist2 < 1e-8f) return;
    const float dist = sqrtf(dist2);
    const float inv_d = 1.0f / dist;
    const float dir[3] = {step[0] * inv_d, step[1] * inv_d, step[2] * inv_d};
    const float pad = dir[2] < -0.45f ? 0.95f : 0.55f;
    const float probe_to[4] = {pos[0] + dir[0] * (dist + pad), pos[1] + dir[1] * (dist + pad), pos[2] + dir[2] * (dist + pad), 0.0f};

    nativeInit(kNativeStartExpSyncLosProbe);
    push_vec3(pos);
    push_vec3(probe_to);
    nativePush64(1u | 16u);
    nativePush64(ped.a);
    nativePush64(ped.b);
    nativePush64(7u);
    const uint64_t* const hr = nativeCall();
    const uint32_t handle = hr ? static_cast<uint32_t>(hr[0]) : 0;
    if (!handle) return;

    alignas(16) int64_t touched = 0;
    alignas(16) float hit_at[4] = {};
    alignas(16) float hit_nrm[4] = {};
    alignas(16) WorldRef hit_ent = {};
    nativeInit(kNativeGetShapeTestResult);
    nativePush64(handle);
    nativePush64(reinterpret_cast<uint64_t>(&touched));
    nativePush64(reinterpret_cast<uint64_t>(hit_at));
    nativePush64(reinterpret_cast<uint64_t>(hit_nrm));
    nativePush64(reinterpret_cast<uint64_t>(&hit_ent));
    nativePush64(0);
    const uint64_t* const rr = nativeCall();
    if (!rr || static_cast<int32_t>(rr[0]) != 2 || !(touched & 0xFF) || !finite3(hit_at) || !finite3(hit_nrm)) return;

    const float hit_dist = (hit_at[0] - pos[0]) * dir[0] + (hit_at[1] - pos[1]) * dir[1] + (hit_at[2] - pos[2]) * dir[2];
    float safe_d = hit_dist - pad;
    if (safe_d < 0.0f) safe_d = 0.0f;
    if (safe_d > dist) safe_d = dist;

    const float n2 = len2_3(hit_nrm);
    float n[3] = {0.0f, 0.0f, 1.0f};
    if (n2 > 1e-6f) {
        const float inv_n = 1.0f / sqrtf(n2);
        n[0] = hit_nrm[0] * inv_n;
        n[1] = hit_nrm[1] * inv_n;
        n[2] = hit_nrm[2] * inv_n;
    }

    const float rem[3] = {step[0] - dir[0] * safe_d, step[1] - dir[1] * safe_d, step[2] - dir[2] * safe_d};
    const float rn = rem[0] * n[0] + rem[1] * n[1] + rem[2] * n[2];
    const float slide[3] = {
        rn < 0.0f ? rem[0] - n[0] * rn : rem[0],
        rn < 0.0f ? rem[1] - n[1] * rn : rem[1],
        rn < 0.0f ? rem[2] - n[2] * rn : rem[2],
    };
    out_pos[0] = pos[0] + dir[0] * safe_d + slide[0];
    out_pos[1] = pos[1] + dir[1] * safe_d + slide[1];
    out_pos[2] = pos[2] + dir[2] * safe_d + slide[2];
    if (n[2] > 0.7f && out_pos[2] < hit_at[2] + 0.92f) out_pos[2] = hit_at[2] + 0.92f;

    const float vn = vel[0] * n[0] + vel[1] * n[1] + vel[2] * n[2];
    if (vn < 0.0f) {
        out_vel[0] = vel[0] - n[0] * vn;
        out_vel[1] = vel[1] - n[1] * vn;
        out_vel[2] = vel[2] - n[2] * vn;
    }
}

bool native_cam_coord(float out[4], bool final_cam) {
    nativeInit(final_cam ? kNativeGetFinalRenderedCamCoord : kNativeGetGameplayCamCoord);
    const uint64_t* const r = nativeCall();
    if (!r) return false;
    memcpy(out, r, 12);
    out[3] = 1.0f;
    return finite3(out);
}
bool native_cam_rot(float out[4], bool final_cam) {
    nativeInit(final_cam ? kNativeGetFinalRenderedCamRot : kNativeGetGameplayCamRot);
    nativePush64(2);
    const uint64_t* const r = nativeCall();
    if (!r) return false;
    memcpy(out, r, 12);
    out[3] = 0.0f;
    return finite3(out);
}
float native_float0(uint64_t hash) {
    nativeInit(hash);
    const uint64_t* const r = nativeCall();
    if (!r) return 0.0f;
    float v = 0.0f;
    memcpy(&v, r, sizeof v);
    return finite_f(v) ? v : 0.0f;
}
float native_cam_near_clip() {
    const float n = native_float0(kNativeGetFinalRenderedCamNear);
    return n > 0.005f && n < 50.0f ? n : 0.15f;
}
float native_cam_far_clip(float near_clip) {
    const float f = native_float0(kNativeGetFinalRenderedCamFar);
    return f > near_clip + 1.0f && f < 200000.0f ? f : 10000.0f;
}
float native_cam_aspect() {
    const float a = native_float0(kNativeGetAspectRatio);
    if (a > 0.5f && a < 5.0f) return a;
    float w = 0.0f, h = 0.0f;
    host_screen(&w, &h);
    if (finite_f(w) && finite_f(h) && w > 1.0f && h > 1.0f) {
        const float sa = w / h;
        if (sa > 0.5f && sa < 5.0f) return sa;
    }
    return 16.0f / 9.0f;
}

uint32_t iron_ray_result(uint32_t handle, void* out) {
    if (!out) return 0;
    uint8_t* const dst = static_cast<uint8_t*>(out);
    memset(dst, 0, 0x30);

    alignas(16) int64_t touched = 0;
    alignas(16) float at[4] = {};
    alignas(16) float normal[4] = {};
    alignas(16) WorldRef what = {};
    nativeInit(kNativeGetShapeTestResult);
    nativePush64(handle);
    nativePush64(reinterpret_cast<uint64_t>(&touched));
    nativePush64(reinterpret_cast<uint64_t>(at));
    nativePush64(reinterpret_cast<uint64_t>(normal));
    nativePush64(reinterpret_cast<uint64_t>(&what));
    nativePush64(0);
    const uint64_t* const r = nativeCall();
    if (!r || static_cast<int32_t>(r[0]) != 2 || !(touched & 0xFF)) return 0;

    const uint32_t slot = g_ray_next++ % kRaySlots;
    uint16_t gen = static_cast<uint16_t>(g_ray_gen[slot] + 1u);
    if (gen == 0) gen = 1;
    g_ray_gen[slot] = gen;
    g_ray_whats[slot] = what;

    const uint32_t idx = 2u + slot;
    g_fake_phys_entries[idx] = {reinterpret_cast<uint64_t>(g_fake_ray_insts[slot]), gen, {}};
    const uint32_t phys_handle = (static_cast<uint32_t>(gen) << 16) | idx;

    memcpy(dst + 0x00, at, 12);
    memcpy(dst + 0x10, normal, 12);
    store(dst + 0x20, phys_handle);
    return 2;
}

uint64_t iron_phys_entity(uint32_t phys_handle) {
    const uint32_t idx = phys_handle & 0xFFFFu;
    const uint16_t gen = static_cast<uint16_t>(phys_handle >> 16);
    if (idx == 1u && gen == kPhysGen) return pc_world_player(nullptr);
    if (idx >= 2u && idx < 2u + kRaySlots) {
        const uint32_t slot = idx - 2u;
        if (gen && g_ray_gen[slot] == gen && (g_ray_whats[slot].a || g_ray_whats[slot].b))
            return pc_world_entity_view(g_ray_whats[slot]);
    }
    return 0;
}

uint64_t iron_entity_query(const WorldRef* who) {
    if (!who || (!who->a && !who->b)) return 0;
    const uint64_t obj = pc_world_entity_view(*who);
    if (!obj) return 0;
    const uint64_t drawn = load<uint64_t>(reinterpret_cast<const void*>(obj + 0x28));
    if (!drawn || !load<uint64_t>(reinterpret_cast<const void*>(drawn + 0x08))) {
        store(reinterpret_cast<void*>(obj + 0x28), reinterpret_cast<uint64_t>(g_fake_drawn));
    }
    return obj;
}

void sync_attached_props_hidden(uint64_t real, uint16_t mask) {
    if (!real) return;
    uint64_t props[kMaxVisProps];
    const uint32_t n = vp::world_entity_attached_props(real, props, kMaxVisProps);
    for (uint32_t i = 0; i < n; i++) {
        const uint64_t child = props[i];
        const uint32_t cid = load<uint32_t>(reinterpret_cast<const void*>(child + 0x9C));
        const uint16_t cur = load<uint16_t>(reinterpret_cast<const void*>(child + 0x98));

        bool found = false;
        for (uint32_t k = 0; k < g_vis_prop_count; k++) {
            if (g_vis_props[k].entity == child && g_vis_props[k].entity_id == cid) {
                found = true;
                break;
            }
        }
        if (!found) {
            if (g_vis_prop_count >= kMaxVisProps) {
                uint32_t kept = 0;
                for (uint32_t k = 0; k < g_vis_prop_count; k++) {
                    bool live = false;
                    for (uint32_t j = 0; j < n; j++) {
                        if (props[j] == g_vis_props[k].entity) { live = true; break; }
                    }
                    if (live) g_vis_props[kept++] = g_vis_props[k];
                }
                g_vis_prop_count = kept;
            }
            if (g_vis_prop_count < kMaxVisProps) {
                const uint16_t orig = (cur & 0x0FF3u) ? cur : (g_vis_saved_mask ? g_vis_saved_mask : uint16_t{0x0FFFu});
                g_vis_props[g_vis_prop_count++] = {child, cid, orig};
            }
        }
        if (cur != mask) {
            store(reinterpret_cast<void*>(child + 0x98), mask);
            vp::world_update_render_mask(child);
        }
    }
}

void restore_attached_props(uint64_t real) {
    if (real) {
        uint64_t live[kMaxVisProps];
        const uint32_t n = vp::world_entity_attached_props(real, live, kMaxVisProps);
        for (uint32_t i = 0; i < n; i++) {
            const uint64_t child = live[i];
            const uint32_t cid = load<uint32_t>(reinterpret_cast<const void*>(child + 0x9C));
            bool found = false;
            uint16_t restore_mask = g_vis_saved_mask ? g_vis_saved_mask : uint16_t{0x0FFFu};
            for (uint32_t k = 0; k < g_vis_prop_count; k++) {
                if (g_vis_props[k].entity == child && g_vis_props[k].entity_id == cid) {
                    restore_mask = g_vis_props[k].saved_mask;
                    found = true;
                    break;
                }
            }
            const uint16_t cur = load<uint16_t>(reinterpret_cast<const void*>(child + 0x98));
            if (found || (cur & 0x0FF3u) == 0) {
                store(reinterpret_cast<void*>(child + 0x98), restore_mask);
                vp::world_update_render_mask(child);
            }
        }
    }
    g_vis_prop_count = 0;
}

void restore_hidden_ped() {
    if (!g_vis_hidden && !g_vis_alpha_fallback && !g_vis_prop_count) return;
    const uint64_t real = (g_vis_ref.a || g_vis_ref.b) ? world_thing(g_vis_ref) : 0;
    if (real) {
        if (g_vis_has_saved) {
            store(reinterpret_cast<void*>(real + 0x98), g_vis_saved_mask);
            vp::world_update_render_mask(real);
        }
        restore_attached_props(real);
    } else {
        g_vis_prop_count = 0;
    }
#ifdef VP_IRON_PS5
    if (g_vis_alpha_fallback && (g_vis_ref.a || g_vis_ref.b)) native_reset_entity_alpha(g_vis_ref);
#endif
    vp::world_ped_keep_anim_target(0);
    if (g_vis_entity_id != kNobody) vp::world_ped_keep_anim(g_vis_entity_id, false);
    g_vis_hidden = false;
    g_vis_has_saved = false;
    g_vis_alpha_fallback = false;
    g_vis_saved_mask = 0;
    g_vis_hidden_mask = 0;
    g_vis_ref = {};
    g_vis_entity_id = kNobody;
    g_vis_diag_logged = false;
    g_vis_hook_diag_logged = false;
    g_vis_hidden_ticks = 0;
}

void refresh_hidden_ped(const WorldRef& ped) {
    if (!g_vis_hidden) return;
    const WorldRef ref = (ped.a || ped.b) ? ped : g_vis_ref;
    const uint64_t real = (ref.a || ref.b) ? world_thing(ref) : 0;
    uint32_t eid = g_vis_entity_id;
    if (real) {
        const uint32_t live_id = load<uint32_t>(reinterpret_cast<const void*>(real + 0x9C));
        if (live_id != kNobody) {
            if (eid != kNobody && eid != live_id) vp::world_ped_keep_anim(eid, false);
            eid = live_id;
            g_vis_entity_id = live_id;
            g_vis_ref = ref;
        }
        vp::world_ped_keep_anim_target(real);
        sync_attached_props_hidden(real, g_vis_hidden_mask);
    }
    if (eid != kNobody) vp::world_ped_keep_anim(eid, true);
    if (!g_vis_hook_diag_logged && (ped.a || ped.b)) {
        g_vis_hidden_ticks++;
        const WorldKeepAnimDiag d = vp::world_ped_keep_anim_diag();
        if (d.hook_hits >= 30u || g_vis_hidden_ticks >= 120u) {
            g_vis_hook_diag_logged = true;
            logf("[pe] ironman: keep-anim hook %s (cb0_hits=%u reasserted=%u last_prev=%02X vis_clr=%d (hits=%u) vis_reasserted=%u vis_prev=%X lod=%#llx e2=%02X e8=%02X f119=%02X cd116=%02X frames=%u target=%#llx)",
                 (d.hook_hits || d.vis_clear_hits) ? "active" : "silent",
                 d.hook_hits, d.hook_reasserted, d.hook_last_prev,
                 d.vis_clear_installed ? 1 : 0, d.vis_clear_hits,
                 d.vis_reasserted, d.vis_last_prev,
                 static_cast<unsigned long long>(d.lod_comp),
                 d.lod_e2_prev, d.lod_e8_prev, d.lod_f119_prev, d.lod_cd116_prev,
                 g_vis_hidden_ticks,
                 static_cast<unsigned long long>(d.target_entity));
        }
    }
}

void iron_vis_sync(uint64_t pc_ped_view) {
    if (!pc_ped_view) return;
    const uint16_t mask = load<uint16_t>(reinterpret_cast<const void*>(pc_ped_view + 0x98));
    WorldRef who{};
    if (!pc_world_who(pc_ped_view, &who)) return;
    const uint64_t real = world_thing(who);
    if (!real) return;

    if (g_vis_hidden && (who.a != g_vis_ref.a || who.b != g_vis_ref.b))
        restore_hidden_ped();

    if (!g_vis_has_saved) {
        const uint16_t cur = load<uint16_t>(reinterpret_cast<const void*>(real + 0x98));
        g_vis_saved_mask = (cur & 0x0FF3u) ? cur : uint16_t{0x0FFFu};
        g_vis_has_saved = true;
    }
    const bool hidden = (mask & 0x0FF3u) == 0;
    store(reinterpret_cast<void*>(real + 0x98), mask);
    g_vis_hidden = hidden;
    g_vis_hidden_mask = hidden ? mask : uint16_t{0};
    g_vis_ref = who;
    g_vis_entity_id = load<uint32_t>(reinterpret_cast<const void*>(real + 0x9C));

    const bool updated = vp::world_update_render_mask(real);
#ifdef VP_IRON_PS5
    if (!updated) {
        if (hidden) {
            native_set_entity_alpha(who, 0);
            g_vis_alpha_fallback = true;
        } else if (g_vis_alpha_fallback) {
            native_reset_entity_alpha(who);
            g_vis_alpha_fallback = false;
        }
    }
#else
    (void)updated;
#endif
    if (hidden) {
        sync_attached_props_hidden(real, mask);
        vp::world_ped_keep_anim_target(real);
        vp::world_ped_keep_anim(g_vis_entity_id, true);
        if (!g_vis_diag_logged) {
            g_vis_diag_logged = true;
            const WorldKeepAnimDiag d = vp::world_ped_keep_anim_diag();
            logf("[pe] ironman: keep-anim comp6=%#llx (+213:%02X->%02X) pflags=%#llx (+4c:%02X->%02X) vis=%X lod=%#llx (e2:%02X e8:%02X f119:%02X cd116:%02X) cb0=%d vis_clr=%d (slot=%#llx cur=%#llx orig=%#llx)",
                 static_cast<unsigned long long>(d.comp6), d.comp6_before, d.comp6_after,
                 static_cast<unsigned long long>(d.ped_flags), d.ped_flags_before, d.ped_flags_after,
                 d.vis_last_prev,
                 static_cast<unsigned long long>(d.lod_comp),
                 d.lod_e2_prev, d.lod_e8_prev, d.lod_f119_prev, d.lod_cd116_prev,
                 d.hook_installed ? 1 : 0,
                 d.vis_clear_installed ? 1 : 0,
                 static_cast<unsigned long long>(d.hook_slot),
                 static_cast<unsigned long long>(d.hook_slot_val),
                 static_cast<unsigned long long>(d.hook_orig));
        }
    } else {
        restore_attached_props(real);
        vp::world_ped_keep_anim_target(0);
        vp::world_ped_keep_anim(g_vis_entity_id, false);
        g_vis_has_saved = false;
        g_vis_diag_logged = false;
        g_vis_hook_diag_logged = false;
        g_vis_hidden_ticks = 0;
    }
}

uint32_t ptfx_asset_for_effect(uint32_t fx_hash) {
    switch (fx_hash) {
    case 0xF9CAF3EAu: // veh_plane_afterburner
    case 0x05A9AD92u: // veh_plane_wingtip
        return 0x8D7EEA35u; // veh_core
    case 0x04F6FCB2u: // exp_sht_rocket_trail
        return 0x4F527C3Cu; // exp_core
    case 0x4AD10240u: // proj_trail_mgl
        return 0xB6383A18u; // weap_core
    case 0xC839B2AFu: // ped_parachute_smoke_trail
        return 0xC27BFEA1u; // core
    default:
        return 0;
    }
}

int32_t iron_ptfx_start(uint32_t fx_hash, uint64_t pc_ent, int32_t bone_idx,
                        const float* off4, const float* rot4, float scale,
                        uint8_t inv_x, uint8_t inv_y, uint8_t inv_z, uint32_t flags) {
    WorldRef who{};
    if (!pc_ent || !pc_world_who(pc_ent, &who) || (!who.a && !who.b)) who = native_player_ped();
    if (!who.a && !who.b) return -1;

    if (const uint32_t asset = ptfx_asset_for_effect(fx_hash)) {
        nativeInit(kNativeUseParticleFxAsset);
        nativePush64(asset);
        nativeCall();
    }

    const float zero4[4] = {};
    const float* const off = off4 ? off4 : zero4;
    const float* const rot = rot4 ? rot4 : zero4;
    nativeInit(kNativeStartPtfxLoopedEntBone);
    nativePush64(fx_hash);
    nativePush64(who.a);
    nativePush64(who.b);
    nativePush64(static_cast<uint64_t>(static_cast<uint32_t>(bone_idx)));
    push_vec3(off);
    push_vec3(rot);
    push_float(scale);
    nativePush64(inv_x ? 1u : 0u);
    nativePush64(inv_y ? 1u : 0u);
    nativePush64(inv_z ? 1u : 0u);
    nativePush64(0u);
    nativePush64(flags);
    const uint64_t* const r = nativeCall();
    const int32_t handle = r ? static_cast<int32_t>(r[0]) : 0;
    return handle > 0 ? handle : -1;
}

void iron_ptfx_stop(int32_t handle) {
    if (handle <= 0) return;
    nativeInit(kNativeStopPtfxLooped);
    nativePush64(static_cast<uint64_t>(static_cast<uint32_t>(handle)));
    nativeCall();
}

void sync_ui_mgr() {
    if (!g_image) return;
#ifdef VP_IRON_PS5
    if (const uint64_t real_mgr = vp::world_ui_mgr()) {
        store(reinterpret_cast<void*>(g_image + kPcIronUiMgr), real_mgr);
        return;
    }
#endif
    g_fake_ui_apps[0].state = host_in_pause() ? 2u : 0u;
    g_fake_ui_apps[1].state = 0u;
    store(reinterpret_cast<void*>(g_image + kPcIronUiMgr), reinterpret_cast<uint64_t>(&g_fake_ui_mgr));
}

void write_frame_dt(float dt) {
    if (!g_image) return;
    struct { float dt[3]; uint32_t idx; } block = {{dt, dt, dt}, 0};
    memcpy(reinterpret_cast<void*>(g_image + kPcIronFrameDt), &block, sizeof block);
}

void write_cam_mirror(const float right[4], const float up[4], const float back[4], const float pos[4],
                      float near_clip, float far_clip, float fov_deg, float aspect) {
    if (!g_image) return;
    alignas(16) float basis[16];
    memcpy(&basis[0], right, 16);
    memcpy(&basis[4], up, 16);
    memcpy(&basis[8], back, 16);
    memcpy(&basis[12], pos, 16);
    const uint32_t slots[2] = {0, 0};
    const float frustum[4] = {near_clip, far_clip, fov_deg, aspect};
    memcpy(reinterpret_cast<void*>(g_image + kPcIronCamSlot), slots, sizeof slots);
    memcpy(reinterpret_cast<void*>(g_image + kPcIronCamBasis), basis, sizeof basis);
    memcpy(reinterpret_cast<void*>(g_image + kPcIronCamFrustum), frustum, sizeof frustum);
}

bool sync_camera_viewport_fast() {
#ifdef VP_IRON_PS5
    if (!g_image) return false;
    CameraViewport vp_cam{};
    if (!vp::camera_viewport(&vp_cam, &host_readable)) return false;
    write_cam_mirror(vp_cam.right, vp_cam.up, vp_cam.back, vp_cam.pos,
                     vp_cam.frustum[0], vp_cam.frustum[1], vp_cam.frustum[2], vp_cam.frustum[3]);
    return true;
#else
    return false;
#endif
}

void sync_camera_mirror() {
    if (sync_camera_viewport_fast()) return;
    alignas(16) float cam_pos[4] = {};
    alignas(16) float cam_rot[4] = {};
    float fov = 0.0f;
    bool got = false;
    if (native_cam_coord(cam_pos, true) && native_cam_rot(cam_rot, true)) {
        const float ffov = native_float0(kNativeGetFinalRenderedCamFov);
        if (ffov >= 5.0f && ffov <= 150.0f) {
            fov = ffov;
            got = true;
        } else if (len2_3(cam_pos) > 1e-6f || len2_3(cam_rot) > 1e-6f) {
            const float gfov = native_float0(kNativeGetGameplayCamFov);
            fov = gfov >= 5.0f && gfov <= 150.0f ? gfov : 50.0f;
            got = true;
        }
    }
    if (!got) {
        if (!native_cam_coord(cam_pos, false) || !native_cam_rot(cam_rot, false)) return;
        const float gfov = native_float0(kNativeGetGameplayCamFov);
        fov = gfov >= 5.0f && gfov <= 150.0f ? gfov : 50.0f;
    }

    const float near_clip = native_cam_near_clip();
    const float far_clip = native_cam_far_clip(near_clip);
    const float aspect = native_cam_aspect();

    // PS5 GTA VI camera rotation natives return Euler angles in radians (YXZ / order 2).
    const float px = cam_rot[0];
    const float ry = cam_rot[1];
    const float yz = cam_rot[2];
    const float cx = cosf(px), sx = sinf(px);
    const float cy = cosf(ry), sy = sinf(ry);
    const float cz = cosf(yz), sz = sinf(yz);
    const float right[4] = {cz * cy - sz * sx * sy, sz * cy + cz * sx * sy, -cx * sy, 0.0f};
    const float up[4]    = {cz * sy + sz * sx * cy, sz * sy - cz * sx * cy,  cx * cy, 0.0f};
    const float back[4]  = {sz * cx, -cz * cx, -sx, 0.0f};
    write_cam_mirror(right, up, back, cam_pos, near_clip, far_clip, fov, aspect);
}

void normalize_row(float v[4]) {
    const float inv = 1.0f / sqrtf(len2_3(v));
    v[0] *= inv;
    v[1] *= inv;
    v[2] *= inv;
    v[3] = 0.0f;
}

bool apply_entity_orientation(const WorldRef& ped, uint64_t real,
                              const float right[4], const float fwd[4], const float up[4]) {
    const float yaw_rad = pc_ironman_basis_yaw(right, fwd);
    native_set_heading(ped, yaw_rad);
    if (real && vp::world_entity_set_orientation(real, right, fwd, up)) return true;
    alignas(16) float euler_rad[4] = {};
    pc_ironman_basis_to_euler_yxz(right, fwd, up, euler_rad);
    native_set_rotation(ped, euler_rad, 2, false);
    return false;
}

bool read_entity_up_z(uint64_t real, float* out_up_z) {
    if (!real || !out_up_z) return false;
    alignas(16) float up[4] = {};
    memcpy(up, reinterpret_cast<const void*>(real + 0x60), sizeof up);
    const float u2 = len2_3(up);
    if (!finite3(up) || u2 < 0.01f || u2 > 100.0f) return false;
    *out_up_z = up[2] / sqrtf(u2);
    return true;
}

bool read_entity_yaw(uint64_t real, float* out_yaw) {
    if (!real || !out_yaw) return false;
    alignas(16) float raw[12] = {};
    memcpy(raw, reinterpret_cast<const void*>(real + 0x40), sizeof raw);
    const float r2 = len2_3(&raw[0]);
    const float f2 = len2_3(&raw[4]);
    if (!finite3(&raw[0]) || !finite3(&raw[4]) || r2 < 0.01f || r2 > 100.0f || f2 < 0.01f || f2 > 100.0f) return false;
    alignas(16) float r[4] = {raw[0], raw[1], raw[2], 0.0f};
    alignas(16) float f[4] = {raw[4], raw[5], raw[6], 0.0f};
    normalize_row(r);
    normalize_row(f);
    *out_yaw = pc_ironman_basis_yaw(r, f);
    return true;
}

uint64_t ensure_player_slot() {
    if (!g_image) return 0;
    uint32_t num = 0;
    uint64_t ped = load<uint64_t>(reinterpret_cast<const void*>(g_image + kPlayerAt));
    if (!ped) {
        ped = pc_world_player(&num);
        store(reinterpret_cast<void*>(g_image + kPlayerAt), ped);
    }
    if (ped) store(reinterpret_cast<void*>(ped + 0x38), reinterpret_cast<uint64_t>(g_fake_ped_phys));
    return ped;
}

void sync_player_mirror(const WorldRef& ped_ref, const float* pos) {
    if (!g_image || !pos) return;
    const uint64_t ped = ensure_player_slot();
    if (!ped) return;

    alignas(16) float body_mat[16];
    memcpy(body_mat, g_fake_body + 0x90, sizeof body_mat);

    const uint64_t real = (ped_ref.a || ped_ref.b) ? world_thing(ped_ref) : 0;
    if (real) {
        uint8_t etype = load<uint8_t>(reinterpret_cast<const void*>(real + 0x30));
        if (!etype) etype = 3;
        store(reinterpret_cast<void*>(ped + 0x30), etype);
        const uint16_t vis = load<uint16_t>(reinterpret_cast<const void*>(real + 0x98));
        if (vis || g_vis_hidden) store(reinterpret_cast<void*>(ped + 0x98), vis);

        alignas(16) float raw[16];
        memcpy(raw, reinterpret_cast<const void*>(real + 0x40), sizeof raw);
        const float r2 = len2_3(&raw[0]);
        const float f2 = len2_3(&raw[4]);
        const float u2 = len2_3(&raw[8]);
        if (finite3(&raw[0]) && finite3(&raw[4]) && finite3(&raw[8]) &&
            r2 > 0.01f && r2 < 100.0f && f2 > 0.01f && f2 < 100.0f && u2 > 0.01f && u2 < 100.0f) {
            memcpy(&body_mat[0], &raw[0], 12);
            memcpy(&body_mat[4], &raw[4], 12);
            memcpy(&body_mat[8], &raw[8], 12);
            normalize_row(&body_mat[0]);
            normalize_row(&body_mat[4]);
            normalize_row(&body_mat[8]);
        }
    }
    body_mat[3] = 0.0f;
    body_mat[7] = 0.0f;
    body_mat[11] = 0.0f;
    body_mat[12] = pos[0];
    body_mat[13] = pos[1];
    body_mat[14] = pos[2];
    body_mat[15] = 0.0f;

    memcpy(g_fake_body + 0x90, body_mat, sizeof body_mat);
    memcpy(reinterpret_cast<void*>(ped + 0x40), body_mat, sizeof body_mat);
}

void sync_reactor_unlock() {
    if (!g_reactor_searched) {
        const Module* const m = module_find("VIronMan.asi");
        if (m && m->base && m->size) {
            g_reactor_searched = true;
            pc_ironman_find_reactor(m->base, m->size, &g_reactor_on_chest, &g_wheel_item);
        }
    }
    if (g_reactor_on_chest && g_wheel_item && *g_wheel_item == 0 && *g_reactor_on_chest == 0) {
        *g_reactor_on_chest = 1;
        if (!g_reactor_logged) {
            g_reactor_logged = true;
            logf("[pe] ironman: reactor listo en el pecho (sin rueda de armas)");
        }
    }
}

void reset_fake_state() {
    memset(g_fake_ctrl, 0, sizeof g_fake_ctrl);
    memset(g_fake_body, 0, sizeof g_fake_body);
    memset(g_fake_inst, 0, sizeof g_fake_inst);
    memset(g_fake_ped_phys, 0, sizeof g_fake_ped_phys);
    memset(g_fake_ray_insts, 0, sizeof g_fake_ray_insts);
    memset(g_fake_phys_entries, 0, sizeof g_fake_phys_entries);
    memset(g_fake_phys_level, 0, sizeof g_fake_phys_level);
    memset(g_ray_whats, 0, sizeof g_ray_whats);
    memset(g_ray_gen, 0, sizeof g_ray_gen);
    g_ray_next = 0;

    alignas(16) const float kBodyIdentity[16] = {
        1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f,
        0.0f, 0.0f, 0.0f, 0.0f,
    };
    memcpy(g_fake_body + 0x90, kBodyIdentity, sizeof kBodyIdentity);

    store(g_fake_inst + 0x20, reinterpret_cast<uint64_t>(g_fake_body));
    store(g_fake_ped_phys + 0x10, kPhysHandle);
    g_fake_phys_entries[1] = {reinterpret_cast<uint64_t>(g_fake_inst), kPhysGen, {}};
    store(g_fake_phys_level + 0x28, reinterpret_cast<uint64_t>(g_fake_phys_entries));

    memset(g_fake_ui_apps, 0, sizeof g_fake_ui_apps);
    memset(g_fake_ui_entries, 0, sizeof g_fake_ui_entries);
    memset(&g_fake_ui_mgr, 0, sizeof g_fake_ui_mgr);
    g_fake_ui_apps[0].hash0 = g_fake_ui_apps[0].hash1 = 0x8646B488u;
    g_fake_ui_apps[1].hash0 = g_fake_ui_apps[1].hash1 = 0x2C790E9Cu;
    g_fake_ui_entries[0] = {0x8646B488u, 0u, reinterpret_cast<uint64_t>(&g_fake_ui_apps[0])};
    g_fake_ui_entries[1] = {0x2C790E9Cu, 0u, reinterpret_cast<uint64_t>(&g_fake_ui_apps[1])};
    g_fake_ui_mgr.entries = reinterpret_cast<uint64_t>(g_fake_ui_entries);
    g_fake_ui_mgr.count = 2;
    g_fake_ui_mgr.cap = 2;
}

bool in_spare(uint64_t at, uint64_t n) {
    return g_image && at >= g_image + kPcSpare && n <= kPcSpareSize && at + n <= g_image + kPcSpare + kPcSpareSize;
}
uint64_t near_of(uint64_t at, uint32_t size) {
    return at + size + static_cast<uint64_t>(static_cast<int64_t>(load<int32_t>(reinterpret_cast<const void*>(at + size - 4))));
}
uint64_t next_hop(uint64_t at) {
    const uint32_t head = load<uint32_t>(reinterpret_cast<const void*>(at));
    if ((head & 0xFEu) == 0xE8u) return near_of(at, 5);
    if ((head & 0xFFFFu) == 0x25FFu) {
        const uint64_t slot = near_of(at, 6);
        return slot == at + 6 || in_spare(slot, 8) ? load<uint64_t>(reinterpret_cast<const void*>(slot)) : 0;
    }
    if ((head & 0xFFFFu) == 0xB848u || (head & 0xFFFFu) == 0xBB49u || (head & 0xFFFFu) == 0xBA49u)
        return load<uint64_t>(reinterpret_cast<const void*>(at + 2));
    return 0;
}
bool leads_to(uint64_t at, const Gone& g) {
    constexpr int kHops = 4;
    constexpr uint32_t kJump = 14;
    for (int i = 0; i < kHops; i++) {
        at = next_hop(at);
        if (g.holds(at)) return true;
        if (!at || !in_spare(at, kJump)) return false;
    }
    return false;
}

void run() {
    if (!thread_enter(thread_game())) return;
    logf("[pe] ironman: puente activo (ctrl=%d integ=%d frame=%d cloth=%d part=%d)",
         patched(kPcIronController, kOrigController) ? 1 : 0,
         patched(kPcIronIntegrator, kOrigIntegrator) ? 1 : 0,
         patched(kPcIronFrame, kOrigFrame) ? 1 : 0,
         patched(kPcIronCloth, kOrigCloth) ? 1 : 0,
         patched(kPcIronPart, kOrigPart) ? 1 : 0);

    bool has_prev = false;
    uint32_t prev_ms = clock_ms();
    alignas(16) float prev_pos[4] = {};
    alignas(16) float last_vel[4] = {};
    bool kinematic_mode = false;
    int resist_ticks = 0;
    bool has_prev_cmd = false;
    alignas(16) float prev_cmd_vel[4] = {};
    alignas(16) float kin_pos[4] = {};
    bool has_kin_pos = false;
    alignas(16) float kin_applied_vel[4] = {};
    float last_fly_yaw = 0.0f;
    bool has_fly_yaw = false;
    uint32_t last_fly_log_ms = 0;

    do {
        sync_ui_mgr();
        if (host_in_pause()) continue;

        sync_reactor_unlock();

        const uint32_t now_ms = clock_ms();
        const uint32_t diff_ms = now_ms - prev_ms;
        if (has_prev && diff_ms == 0) continue;
        prev_ms = now_ms;
        float dt = diff_ms ? static_cast<float>(diff_ms) * 0.001f : (1.0f / 60.0f);
        if (dt < (1.0f / 240.0f)) dt = 1.0f / 240.0f;
        if (dt > 0.1f) dt = 0.1f;
        write_frame_dt(dt);
        sync_camera_mirror();

        const WorldRef ped = native_player_ped();
        if (!ped.a && !ped.b) continue;

        alignas(16) float pos[4] = {};
        if (!native_entity_coords(ped, pos)) continue;
        float prev_ped_up_z = 1.0f;
        if (const uint64_t real_before = world_thing(ped))
            read_entity_up_z(real_before, &prev_ped_up_z);
        sync_player_mirror(ped, pos);
        refresh_hidden_ped(ped);

        alignas(16) float obs_vel[4] = {};
        if (has_prev) {
            obs_vel[0] = (pos[0] - prev_pos[0]) / dt;
            obs_vel[1] = (pos[1] - prev_pos[1]) / dt;
            obs_vel[2] = (pos[2] - prev_pos[2]) / dt;
        }

        alignas(16) float vel_in[4] = {};
        if (kinematic_mode && has_kin_pos && finite3(kin_applied_vel)) {
            memcpy(vel_in, kin_applied_vel, sizeof vel_in);
        } else {
            const bool got_vel = native_entity_velocity(ped, vel_in);
            if (!got_vel || (len2_3(vel_in) < 1e-8f && has_prev && dist2_3(pos, prev_pos) > 1e-6f)) {
                memset(vel_in, 0, sizeof vel_in);
                if (has_prev) {
                    const float d2 = dist2_3(pos, prev_pos);
                    if (d2 < 100.0f * 100.0f) {
                        memcpy(vel_in, obs_vel, sizeof vel_in);
                    } else if (g_flying) {
                        memcpy(vel_in, last_vel, sizeof vel_in);
                    }
                }
            }
        }
        const bool had_prev = has_prev;
        memcpy(prev_pos, pos, sizeof prev_pos);
        has_prev = true;

        if (patched(kPcIronFrame, kOrigFrame))
            reinterpret_cast<MsFn<void>>(g_image + kPcIronFrame)();

        bool flight_flag = false;
        bool ctrl_vel_changed = false;
        bool ctrl_angvel_changed = false;
        alignas(16) float ctrl_vel[4] = {vel_in[0], vel_in[1], vel_in[2], 0.0f};
        alignas(16) float ctrl_angvel[4] = {};

        if (patched(kPcIronController, kOrigController)) {
            IronCtrlCall cc = {};
            cc.site = g_image + kPcIronController;
            cc.inst = reinterpret_cast<uint64_t>(g_fake_inst);
            cc.ctrl = reinterpret_cast<uint64_t>(g_fake_ctrl);
            memcpy(cc.vel_in, vel_in, sizeof cc.vel_in);
            memcpy(g_fake_ctrl + 0x620, vel_in, 16);
            pc_ironman_call_controller(&cc);
            flight_flag = (g_fake_ctrl[0x222] & 0x20u) != 0;
            memcpy(ctrl_vel, cc.vel_out, sizeof ctrl_vel);
            memcpy(ctrl_angvel, cc.angvel_out, sizeof ctrl_angvel);
            ctrl_vel_changed = finite3(ctrl_vel) && dist2_3(ctrl_vel, vel_in) > 1e-6f;
            ctrl_angvel_changed = finite3(ctrl_angvel) && len2_3(ctrl_angvel) > 1e-6f;
        }

        bool integ_linvel_changed = false;
        bool integ_angvel_changed = false;
        bool integ_mat_valid = false;
        alignas(16) float integ_linvel[4] = {ctrl_vel[0], ctrl_vel[1], ctrl_vel[2], 0.0f};
        alignas(16) float integ_angvel[4] = {};
        alignas(16) float integ_right[4] = {};
        alignas(16) float integ_fwd[4] = {};
        alignas(16) float integ_up[4] = {};

        if (patched(kPcIronIntegrator, kOrigIntegrator)) {
            const float* const body_vel = ctrl_vel_changed ? ctrl_vel : vel_in;
            alignas(16) const float zero4[4] = {};
            memcpy(g_fake_body + 0xD0, body_vel, 16);
            memcpy(g_fake_body + 0xE0, zero4, 16);
            IronIntegCall ic = {};
            ic.site = g_image + kPcIronIntegrator;
            ic.body = reinterpret_cast<uint64_t>(g_fake_body);
            pc_ironman_call_integrator(&ic);
            memcpy(integ_linvel, ic.linvel_out, sizeof integ_linvel);
            memcpy(integ_angvel, ic.angvel_out, sizeof integ_angvel);
            integ_linvel_changed = finite3(integ_linvel) && dist2_3(integ_linvel, body_vel) > 1e-6f;
            integ_angvel_changed = finite3(integ_angvel) && len2_3(integ_angvel) > 1e-6f;
            integ_mat_valid = pc_ironman_extract_basis(ic.mat_out, integ_right, integ_fwd, integ_up);
        }

        const bool want_fly = flight_flag || ctrl_vel_changed || integ_linvel_changed;
        if (want_fly) {
            if (!g_flying) {
                kinematic_mode = false;
                resist_ticks = 0;
                has_prev_cmd = false;
                has_kin_pos = false;
                has_fly_yaw = false;
                last_fly_log_ms = 0;
                if (!native_is_ped_in_vehicle(ped)) native_clear_ped_tasks(ped);
                g_flying = true;
                logf("[pe] ironman: vuelo activo");
            }
            native_set_gravity(ped, false);
            native_set_ped_gravity(ped, false);
            native_set_ragdoll(ped, false);
            native_set_max_speed(ped, 1000.0f);

            alignas(16) float cmd_vel[4] = {};
            if (integ_linvel_changed) memcpy(cmd_vel, integ_linvel, sizeof cmd_vel);
            else if (ctrl_vel_changed) memcpy(cmd_vel, ctrl_vel, sizeof cmd_vel);
            else if (flight_flag) memcpy(cmd_vel, finite3(ctrl_vel) ? ctrl_vel : vel_in, sizeof cmd_vel);

            alignas(16) float cmd_angvel[4] = {};
            if (integ_angvel_changed) memcpy(cmd_angvel, integ_angvel, sizeof cmd_angvel);
            else if (ctrl_angvel_changed) memcpy(cmd_angvel, ctrl_angvel, sizeof cmd_angvel);

            alignas(16) float cur_pos[4] = {pos[0], pos[1], pos[2], 0.0f};
            bool pos_updated = false;
            alignas(16) const float zero4[4] = {};

            if (finite3(cmd_vel)) {
                const float v2 = len2_3(cmd_vel);
                if (v2 > 1000.0f * 1000.0f) {
                    const float scale = 1000.0f / sqrtf(v2);
                    cmd_vel[0] *= scale;
                    cmd_vel[1] *= scale;
                    cmd_vel[2] *= scale;
                }
                if (!kinematic_mode && has_prev_cmd && had_prev) {
                    const float err = sqrtf(dist2_3(obs_vel, prev_cmd_vel));
                    const float mag = sqrtf(len2_3(prev_cmd_vel));
                    const float tol = mag * 0.30f > 3.0f ? mag * 0.30f : 3.0f;
                    const bool z_resisted = prev_cmd_vel[2] >= -0.25f && obs_vel[2] < prev_cmd_vel[2] - 2.0f;
                    if (err > tol || z_resisted) resist_ticks++;
                    else resist_ticks = 0;
                }

                if (!kinematic_mode && resist_ticks >= 2) {
                    kinematic_mode = true;
                    has_kin_pos = true;
                    memcpy(kin_pos, pos, sizeof kin_pos);
                    memcpy(kin_applied_vel, cmd_vel, sizeof kin_applied_vel);
                    native_set_velocity(ped, zero4);
                    memcpy(last_vel, cmd_vel, sizeof last_vel);
                } else if (kinematic_mode) {
                    if (!has_kin_pos || dist2_3(pos, kin_pos) > 3.0f * 3.0f) {
                        memcpy(kin_pos, pos, sizeof kin_pos);
                        has_kin_pos = true;
                    }
                    alignas(16) float next_pos[4] = {};
                    alignas(16) float applied_vel[4] = {};
                    raycast_step(ped, kin_pos, cmd_vel, dt, next_pos, applied_vel);
                    native_set_velocity(ped, zero4);
                    native_set_coords_no_offset(ped, next_pos);
                    memcpy(kin_pos, next_pos, sizeof kin_pos);
                    memcpy(kin_applied_vel, applied_vel, sizeof kin_applied_vel);
                    memcpy(last_vel, applied_vel, sizeof last_vel);
                    memcpy(cur_pos, next_pos, sizeof cur_pos);
                    pos_updated = true;
                } else {
                    native_set_velocity(ped, cmd_vel);
                    memcpy(last_vel, cmd_vel, sizeof last_vel);
                }
                memcpy(prev_cmd_vel, cmd_vel, sizeof prev_cmd_vel);
                has_prev_cmd = true;
            }

            const uint64_t real = world_thing(ped);
            if (real && finite3(cmd_vel)) {
                const bool lift = cmd_vel[2] > 0.25f || native_height_above_ground(ped) > 1.25f;
                vp::world_ped_flight_step(real, kinematic_mode ? zero4 : cmd_vel, lift);
            }

            const char* ori_mode = "none";
            if (integ_mat_valid) {
                const bool used_mat = apply_entity_orientation(ped, real, integ_right, integ_fwd, integ_up);
                ori_mode = used_mat ? "mat" : "rot";
                native_set_angular_velocity(ped, zero4);
                last_fly_yaw = pc_ironman_basis_yaw(integ_right, integ_fwd);
                has_fly_yaw = true;
                sync_player_mirror(ped, cur_pos);
            } else {
                if (pos_updated) sync_player_mirror(ped, cur_pos);
                if (finite3(cmd_angvel) && len2_3(cmd_angvel) > 1e-6f && len2_3(cmd_angvel) < 1000.0f * 1000.0f) {
                    native_set_angular_velocity(ped, cmd_angvel);
                }
            }

            if (last_fly_log_ms == 0 || now_ms - last_fly_log_ms >= 2000u) {
                last_fly_log_ms = now_ms;
                const WorldKeepAnimDiag kd = vp::world_ped_keep_anim_diag();
                const float yaw_deg = (integ_mat_valid ? last_fly_yaw : 0.0f) * 57.2957795f;
                const float set_up_z = integ_mat_valid ? integ_up[2] : 1.0f;
                const float spd = finite3(cmd_vel) ? sqrtf(len2_3(cmd_vel)) : 0.0f;
                const int air = native_is_entity_in_air(ped) ? 1 : 0;
                logf("[pe] ironman-fly: kin=%d ori=%s yaw=%.1f upz=%.2f prev_upz=%.2f air=%d spd=%.1f cb0=%u vis=%u",
                     kinematic_mode ? 1 : 0, ori_mode, yaw_deg, set_up_z, prev_ped_up_z, air, spd,
                     kd.hook_hits, kd.vis_clear_hits);
            }
        } else if (g_flying) {
            const uint64_t real = world_thing(ped);
            if (real) vp::world_ped_flight_end(real);
            float level_yaw = last_fly_yaw;
            const bool have_yaw = read_entity_yaw(real, &level_yaw) || has_fly_yaw;
            if (have_yaw) native_set_heading(ped, level_yaw);
            alignas(16) const float zero4[4] = {};
            native_set_angular_velocity(ped, zero4);
            native_set_gravity(ped, true);
            native_set_ped_gravity(ped, true);
            native_set_ragdoll(ped, true);
            if (kinematic_mode && finite3(last_vel)) native_set_velocity(ped, last_vel);
            sync_player_mirror(ped, pos);
            g_flying = false;
            kinematic_mode = false;
            resist_ticks = 0;
            has_prev_cmd = false;
            has_kin_pos = false;
            has_fly_yaw = false;
            last_fly_log_ms = 0;
            logf("[pe] ironman: vuelo terminado");
        }
    } while (g_running && any_active() && thread_yield(0));
    g_running = false;
}

}

void pc_ironman_install(uint64_t image) {
    g_image = image;
    g_running = false;
    g_flying = false;
    g_told = false;
    g_reactor_searched = false;
    g_reactor_on_chest = nullptr;
    g_wheel_item = nullptr;
    g_reactor_logged = false;
    g_vis_hidden = false;
    g_vis_has_saved = false;
    g_vis_alpha_fallback = false;
    g_vis_saved_mask = 0;
    g_vis_hidden_mask = 0;
    g_vis_ref = {};
    g_vis_entity_id = kNobody;
    g_vis_prop_count = 0;
    g_vis_diag_logged = false;
    g_vis_hook_diag_logged = false;
    g_vis_hidden_ticks = 0;
    vp::world_ped_keep_anim_target(0);

    for (size_t i = 0; i < kSiteCount; i++)
        memcpy(g_site_orig[i], reinterpret_cast<const void*>(image + kSites[i].rva), kSites[i].room);
    memcpy(g_eval_orig, reinterpret_cast<const void*>(image + kPcEvalPose), kPcEvalEntry);
    g_orig_saved = true;

    reset_fake_state();

    store(reinterpret_cast<void*>(image + kPcIronHasRun), uint32_t{1});
    pc_known(kPcIronHasRun, 4);
    sync_ui_mgr();
    pc_known(kPcIronUiMgr, 8);
    store(reinterpret_cast<void*>(image + kPcIronPhysLevel), reinterpret_cast<uint64_t>(g_fake_phys_level));
    pc_known(kPcIronPhysLevel, 8);
    write_frame_dt(1.0f / 60.0f);
    pc_known(kPcIronFrameDt, 16);

    const float kCamRight[4] = {1.0f, 0.0f, 0.0f, 0.0f};
    const float kCamUp[4]    = {0.0f, 0.0f, 1.0f, 0.0f};
    const float kCamBack[4]  = {0.0f, -1.0f, 0.0f, 0.0f};
    const float kCamPos[4]   = {0.0f, 0.0f, 0.0f, 1.0f};
    write_cam_mirror(kCamRight, kCamUp, kCamBack, kCamPos, 0.15f, 10000.0f, 50.0f, 16.0f / 9.0f);
    pc_known(kPcIronCamSlot, 8);
    pc_known(kPcIronCamBasis, 64);
    pc_known(kPcIronCamFrustum, 16);
}

uint64_t pc_ironman_call(uint32_t rva) {
    if (rva == kPcIronQuery) return reinterpret_cast<uint64_t>(&Ms<&iron_entity_query>::call);
    if (rva == kPcIronRayResult) return reinterpret_cast<uint64_t>(&Ms<&iron_ray_result>::call);
    if (rva == kPcIronRenderMask) return reinterpret_cast<uint64_t>(&Ms<&iron_vis_sync>::call);
    if (rva == kPcIronPtfxStart) return reinterpret_cast<uint64_t>(&Ms<&iron_ptfx_start>::call);
    if (rva == kPcIronPtfxStop) return reinterpret_cast<uint64_t>(&Ms<&iron_ptfx_stop>::call);
    if (rva == kPcIronPhysEntity) return reinterpret_cast<uint64_t>(&Ms<&iron_phys_entity>::call);
    return 0;
}

bool pc_ironman_opens(uint64_t at, uint64_t size) {
    if (!g_image) return false;
    for (const Site& s : kSites) {
        const uint64_t from = g_image + s.rva;
        if (at >= from && size <= s.room && at + size <= from + s.room) return true;
    }
    return false;
}

bool pc_ironman_active() { return g_image != 0 && any_active(); }

uint64_t pc_ironman_player_phys() {
    return pc_ironman_active() ? reinterpret_cast<uint64_t>(g_fake_ped_phys) : 0;
}

void pc_ironman_forget(const Gone& g) {
    if (!g_image) return;
    const bool owned_reactor = (g_reactor_on_chest && g.holds(g_reactor_on_chest)) ||
                               (g_wheel_item && g.holds(g_wheel_item));
    bool restored = false;
    if (g_orig_saved) {
        for (size_t i = 0; i < kSiteCount; i++) {
            const uint64_t at = g_image + kSites[i].rva;
            if (!memcmp(reinterpret_cast<const void*>(at), g_site_orig[i], kSites[i].room)) continue;
            if (!owned_reactor && !leads_to(at, g)) continue;
            memcpy(reinterpret_cast<void*>(at), g_site_orig[i], kSites[i].room);
            restored = true;
        }
        const uint64_t eval_at = g_image + kPcEvalPose;
        if (memcmp(reinterpret_cast<const void*>(eval_at), g_eval_orig, kPcEvalEntry) && leads_to(eval_at, g))
            memcpy(reinterpret_cast<void*>(eval_at), g_eval_orig, kPcEvalEntry);
    }
    if (!restored && !owned_reactor) return;
    restore_hidden_ped();
    vp::world_ped_keep_anim_uninstall();
    if (g_flying) {
        const WorldRef ped = native_player_ped();
        if (const uint64_t real = (ped.a || ped.b) ? world_thing(ped) : 0) {
            vp::world_ped_flight_end(real);
            float level_yaw = 0.0f;
            if (read_entity_yaw(real, &level_yaw)) native_set_heading(ped, level_yaw);
        }
    }
    g_running = false;
    g_flying = false;
    g_told = false;
    g_reactor_searched = false;
    g_reactor_on_chest = nullptr;
    g_wheel_item = nullptr;
    g_reactor_logged = false;
    reset_fake_state();
    logf("[pe] ironman: modulo descargado, sitios restaurados");
}

bool pc_ironman_find_reactor(uint8_t* base, uint64_t size, uint8_t** out_reactor, const uint64_t** out_item) {
    if (!base || !out_reactor || !out_item || size < 14) return false;

    struct Range { uint64_t lo, hi; };
    Range ranges[16];
    int range_count = 0;

    if (size >= 0x40 && base[0] == 'M' && base[1] == 'Z') {
        const uint32_t pe = load<uint32_t>(base + 0x3C);
        if (pe <= size - 24u && load<uint32_t>(base + pe) == 0x00004550u) {
            const uint16_t nsec = load<uint16_t>(base + pe + 6);
            const uint16_t opt = load<uint16_t>(base + pe + 20);
            const uint64_t sec_off = static_cast<uint64_t>(pe) + 24u + opt;
            if (sec_off <= size && static_cast<uint64_t>(nsec) * 40u <= size - sec_off) {
                for (int pass = 0; pass < 2 && range_count == 0; pass++) {
                    for (uint16_t i = 0; i < nsec && range_count < 16; i++) {
                        const uint8_t* const s = base + sec_off + static_cast<uint64_t>(i) * 40u;
                        const uint32_t vsz = load<uint32_t>(s + 8);
                        const uint32_t va = load<uint32_t>(s + 12);
                        const uint32_t rsz = load<uint32_t>(s + 16);
                        const uint32_t chars = load<uint32_t>(s + 36);
                        const bool is_text = memcmp(s, ".text\0\0\0", 8) == 0;
                        const bool is_exec = (chars & 0x20000000u) != 0;
                        if (pass == 0 ? !is_text : !is_exec) continue;
                        if (va >= size) continue;
                        const uint64_t span = vsz ? vsz : rsz;
                        const uint64_t hi = span < size - va ? static_cast<uint64_t>(va) + span : size;
                        if (hi > va) ranges[range_count++] = {va, hi};
                    }
                }
            }
        }
    }
    if (range_count == 0) ranges[range_count++] = {0, size};

    uint64_t p1_off = 0, p1_lo = 0, p1_hi = 0, reactor_rva = 0;
    int p1_matches = 0;
    for (int r = 0; r < range_count; r++) {
        if (ranges[r].hi < ranges[r].lo + 14u) continue;
        const uint64_t end = ranges[r].hi - 14u;
        for (uint64_t off = ranges[r].lo; off <= end; off++) {
            if (base[off] != 0x80 || base[off + 1] != 0x3D || base[off + 6] != 0x00 ||
                base[off + 7] != 0x0F || base[off + 8] != 0x94 || base[off + 9] != 0x05)
                continue;
            const int32_t d1 = load<int32_t>(base + off + 2);
            const int32_t d2 = load<int32_t>(base + off + 10);
            const int64_t t1 = static_cast<int64_t>(off) + 7 + d1;
            const int64_t t2 = static_cast<int64_t>(off) + 14 + d2;
            if (t1 == t2 && t1 >= 0 && static_cast<uint64_t>(t1) < size) {
                p1_matches++;
                p1_off = off;
                p1_lo = ranges[r].lo;
                p1_hi = ranges[r].hi;
                reactor_rva = static_cast<uint64_t>(t1);
            }
        }
    }
    if (p1_matches != 1) return false;

    const uint64_t back = p1_off > 0x1000u ? p1_off - 0x1000u : 0;
    const uint64_t start = back > p1_lo ? back : p1_lo;
    uint64_t item_rva = 0;
    int p2_matches = 0;
    for (uint64_t off = start; off < p1_off && off + 27u <= p1_hi; off++) {
        if (base[off] != 0x83 || base[off + 1] != 0x3D || base[off + 6] != 0x00 ||
            base[off + 7] != 0x0F || base[off + 8] != 0x84 ||
            base[off + 13] != 0x48 || base[off + 14] != 0x83 || base[off + 15] != 0x3D ||
            base[off + 20] != 0x00 || base[off + 21] != 0x0F || base[off + 22] != 0x84)
            continue;
        const int32_t d_item = load<int32_t>(base + off + 16);
        const int64_t t_item = static_cast<int64_t>(off) + 21 + d_item;
        if (t_item >= 0 && static_cast<uint64_t>(t_item) + 8u <= size) {
            p2_matches++;
            item_rva = static_cast<uint64_t>(t_item);
        }
    }
    if (p2_matches != 1) return false;

    *out_reactor = base + reactor_rva;
    *out_item = reinterpret_cast<const uint64_t*>(base + item_rva);
    return true;
}

bool pc_ironman_extract_basis(const float mat_out[12], float right[4], float fwd[4], float up[4]) {
    if (!mat_out || !right || !fwd || !up) return false;
    if (!vp::world_valid_orthonormal_basis(&mat_out[0], &mat_out[4], &mat_out[8])) return false;

    alignas(16) float f[4] = {mat_out[4], mat_out[5], mat_out[6], 0.0f};
    normalize_row(f);

    alignas(16) float r[4] = {
        f[1] * mat_out[10] - f[2] * mat_out[9],
        f[2] * mat_out[8]  - f[0] * mat_out[10],
        f[0] * mat_out[9]  - f[1] * mat_out[8],
        0.0f,
    };
    if (len2_3(r) < 1e-4f) return false;
    normalize_row(r);
    if (r[0] * mat_out[0] + r[1] * mat_out[1] + r[2] * mat_out[2] < 0.5f) return false;

    alignas(16) float u[4] = {
        r[1] * f[2] - r[2] * f[1],
        r[2] * f[0] - r[0] * f[2],
        r[0] * f[1] - r[1] * f[0],
        0.0f,
    };
    if (len2_3(u) < 1e-4f) return false;
    normalize_row(u);

    memcpy(right, r, sizeof r);
    memcpy(fwd, f, sizeof f);
    memcpy(up, u, sizeof u);
    return true;
}

float pc_ironman_basis_yaw(const float right[4], const float fwd[4]) {
    if (fwd && finite3(fwd) && fwd[0] * fwd[0] + fwd[1] * fwd[1] > 1e-4f)
        return atan2f(-fwd[0], fwd[1]);
    if (right && finite3(right) && right[0] * right[0] + right[1] * right[1] > 1e-4f)
        return atan2f(right[1], right[0]);
    return 0.0f;
}

void pc_ironman_basis_to_euler_yxz(const float right[4], const float fwd[4], const float up[4], float out_rad[4]) {
    if (!right || !fwd || !up || !out_rad) return;
    float fz = fwd[2];
    if (fz < -1.0f) fz = -1.0f;
    if (fz > 1.0f) fz = 1.0f;
    const float rx = asinf(fz);
    float ry = 0.0f;
    float rz = 0.0f;
    if (cosf(rx) > 1e-4f) {
        rz = atan2f(-fwd[0], fwd[1]);
        ry = atan2f(-right[2], up[2]);
    } else {
        rz = atan2f(right[1], right[0]);
    }
    out_rad[0] = rx;
    out_rad[1] = ry;
    out_rad[2] = rz;
    out_rad[3] = 0.0f;
}

void pc_ironman_frame() {
    if (!any_active()) return;
    ensure_player_slot();
    sync_ui_mgr();
    sync_camera_viewport_fast();
    refresh_hidden_ped(WorldRef{});
    if (g_running || (g_running = host_start_script(&run)) || g_told) return;
    g_told = true;
    logf("[pe] no cabe el turno de ironman");
}

void pc_ironman_sync_frame() {
    if (!g_image || !any_active()) return;
    sync_camera_mirror();
    const WorldRef ped = native_player_ped();
    if (!ped.a && !ped.b) return;
    alignas(16) float pos[4] = {};
    if (native_entity_coords(ped, pos)) sync_player_mirror(ped, pos);
}

}
}
