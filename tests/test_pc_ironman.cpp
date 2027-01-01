#include "test_harness.h"

#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/mman.h>

#include "../host/core/look.h"
#include "../host/core/shelf.h"
#include "../host/core/world.h"
#include "../port/pe/abi.h"
#include "../port/pe/gone.h"
#include "../port/pe/pc_ironman.h"
#include "../port/pe/pc_money.h"
#include "../port/pe/pc_pose.h"
#include "../port/pe/pc_tick.h"
#include "../port/pe/pc_world.h"
#include "../port/pe/thread.h"
#include "../port/pe/win.h"
#include "../port/rt/host_api.h"
#include "../port/win32/pcimage.h"

using namespace vp;
using namespace vp::pe;

namespace {

// ---------------------------------------------------------------------------
// Mock PS5 / RAGE world & native bridge driving REAL pc_ironman + pc_world
// ---------------------------------------------------------------------------

constexpr size_t kFakeImageSize = 0x0B100000ull; // covers kPcLowPage + kPcLowSize
uint8_t* g_fake_image = nullptr;

// Fake PS5 real CEntity (+0x28 drawn, +0x30 type, +0x38 body, +0x40 place[16], +0x98 render_mask, +0x9C entity_id)
struct alignas(16) FakeRealEntity {
    uint8_t pad0[0x28];
    uint64_t drawn;
    uint8_t entity_type;
    uint8_t gap_type[7];
    uint64_t body;
    float place[16];
    uint8_t pad80[0x18];
    uint16_t render_mask;
    uint16_t pad9a;
    uint32_t entity_id;
    uint8_t tail[0x60];
};
static_assert(offsetof(FakeRealEntity, drawn) == 0x28 &&
              offsetof(FakeRealEntity, entity_type) == 0x30 &&
              offsetof(FakeRealEntity, body) == 0x38 &&
              offsetof(FakeRealEntity, place) == 0x40 &&
              offsetof(FakeRealEntity, render_mask) == 0x98 &&
              offsetof(FakeRealEntity, entity_id) == 0x9C, "FakeRealEntity layout");

struct alignas(16) FakeAttachExt {
    uint8_t pad0[0x18];
    uint64_t attach_child;
    uint64_t attach_sibling;
};
static_assert(offsetof(FakeAttachExt, attach_child) == kAttachExtChildOff &&
              offsetof(FakeAttachExt, attach_sibling) == kAttachExtSiblingOff, "FakeAttachExt layout");

struct alignas(16) FakeSubEntComp {
    uint8_t pad0[0x2C];
    uint32_t count_a;
    uint64_t list_a;
    uint32_t pad38;
    uint32_t count_b;
    uint64_t list_b;
};
static_assert(offsetof(FakeSubEntComp, count_a) == kSubEntCountAOff &&
              offsetof(FakeSubEntComp, list_a) == kSubEntListAOff &&
              offsetof(FakeSubEntComp, count_b) == kSubEntCountBOff &&
              offsetof(FakeSubEntComp, list_b) == kSubEntListBOff, "FakeSubEntComp layout");

FakeRealEntity g_real_player{};
FakeRealEntity g_real_npc_ped{};
FakeRealEntity g_real_vehicle{};
FakeRealEntity g_real_prop{};

// Mock PS5 ECS comp6, ped_flags, render-mask, attachment, and flight-end telemetry
alignas(16) uint8_t g_mock_comp6[0x240];
alignas(16) uint8_t g_mock_ped_flags[0x100];
constexpr uint64_t kCanaryComp6Ptr = 0x000000101181c230ull; // Live Test #2 pre-corruption heap ptr (bit 26 = 0)
int g_update_render_mask_calls = 0;
std::vector<uint64_t> g_update_render_mask_log;
int g_keep_anim_on_calls = 0;
int g_keep_anim_off_calls = 0;
uint32_t g_last_keep_anim_eid = kNobody;
bool g_last_keep_anim_on = false;
uint64_t g_keep_anim_target = 0;
int g_keep_anim_target_calls = 0;
int g_keep_anim_uninstall_calls = 0;
WorldKeepAnimDiag g_mock_keep_anim_diag{};
int g_flight_end_calls = 0;
uint64_t g_last_flight_end_ent = 0;
int g_flight_step_calls = 0;
bool g_last_flight_step_in_air = false;
int g_set_orientation_calls = 0;
bool g_mock_set_orientation_available = true;
bool g_sim_in_air = false;
float g_sim_hag = 0.0f;
bool g_sim_coords_resets_upright_and_air = false;
bool g_sim_engine_clears_comp6_each_tick = false;
uint64_t (*g_mock_get_attach)(uint32_t) = nullptr;
uint64_t (*g_mock_get_subents)(uint32_t) = nullptr;

constexpr WorldRef kPlayerRef  = {0x10001ull, 0xAAAA0001ull};
constexpr WorldRef kNpcPedRef  = {0x20002ull, 0xBBBB0002ull};
constexpr WorldRef kVehicleRef = {0x30003ull, 0xCCCC0003ull};
constexpr WorldRef kPropRef    = {0x40004ull, 0xDDDD0004ull};

constexpr uint32_t kPlayerEnt  = 1001;
constexpr uint32_t kNpcPedEnt  = 2002;
constexpr uint32_t kVehicleEnt = 3003;
constexpr uint32_t kPropEnt    = 4004;

// Native state
uint64_t g_native_id = 0;
uint64_t g_native_args[16] = {};
int g_native_argc = 0;

float g_ped_coords[3] = {100.0f, 200.0f, 15.0f};
float g_ped_vel[3] = {0.0f, 0.0f, 0.0f};
float g_cam_coord[3] = {10.0f, 20.0f, 30.0f};
float g_cam_rot[3] = {0.0f, 0.0f, 0.0f};
float g_cam_fov = 55.0f;
float g_cam_near = 0.15f;
float g_cam_far = 8000.0f;
float g_cam_aspect = 16.0f / 9.0f;
bool g_cam_aspect_valid = true;
float g_screen_w = 1920.0f;
float g_screen_h = 1080.0f;

// Native call telemetry
int g_set_coords_calls = 0;
int g_set_vel_calls = 0;
int g_set_angvel_calls = 0;
int g_set_heading_calls = 0;
int g_set_rot_calls = 0;
int g_set_gravity_calls = 0;
int g_last_gravity = -1;
float g_last_set_coords[3] = {};
float g_last_set_vel[3] = {};
float g_last_set_angvel[3] = {};
float g_last_set_heading = 0.0f;
float g_last_set_rot[3] = {};
int g_last_set_rot_order = -1;
int g_last_set_rot_p5 = -1;
bool g_sim_engine_integrates_vel = false;
int g_both_coords_and_vel_same_tick = 0;
int g_tick_set_coords = 0;
int g_tick_set_vel = 0;

// Shape-test ray mocks (keyed by handle)
struct RayMock {
    uint32_t handle = 0;
    int status = 2;
    int64_t touched = 1;
    float at[3] = {};
    float normal[3] = {};
    WorldRef what = {};
};
std::vector<RayMock> g_ray_mocks;

// Cooperative thread / fiber mock
Thread g_thread{};
void (*g_script_main)() = nullptr;
uint32_t g_clock_ms = 1000;
int g_yield_remaining = 0;
std::vector<uint32_t> g_clock_steps_ms;
size_t g_clock_step_idx = 0;
bool g_paused = false;

// Mock module table for find_reactor / forget
Module g_mock_mod{};
bool g_mock_mod_active = false;

// Captured controller/integrator hook IO
extern "C" {
uint64_t g_hook_ctrl_inst = 0;
uint64_t g_hook_ctrl_ptr = 0;
alignas(16) float g_hook_ctrl_vel_in[4] = {};
alignas(16) float g_hook_ctrl_vel_cmd[4] = {};
alignas(16) float g_hook_ctrl_angvel_cmd[4] = {};
int g_hook_ctrl_calls = 0;
int g_hook_ctrl_set_fly = 0;
int g_hook_frame_calls = 0;
int g_hook_integ_calls = 0;
int g_hook_integ_has_mat = 0;
int g_hook_integ_set_vel = 0;
alignas(16) float g_hook_integ_mat_cmd[12] = {};
alignas(16) float g_hook_integ_linvel_cmd[4] = {};
alignas(16) float g_hook_integ_angvel_cmd[4] = {};
}

void reset_mock_world() {
    std::memset(&g_real_player, 0, sizeof(g_real_player));
    g_real_player.drawn = 0x1122334455667788ull;
    g_real_player.entity_type = 3;
    g_real_player.body = 0xCAFEBABE12345678ull;
    g_real_player.render_mask = 0x0FFFu;
    g_real_player.entity_id = kPlayerEnt;
    // Orthonormal identity + world position + POISONED PS5 padding in place[7] & place[11]
    g_real_player.place[0] = 1.0f;
    g_real_player.place[5] = 1.0f;
    g_real_player.place[7] = 0.95f;  // +0x5C: would stretch XY by 1.95x if leaked!
    g_real_player.place[10] = 1.0f;
    g_real_player.place[11] = -0.45f; // +0x6C: would squash Z to 0.55x if leaked!
    g_real_player.place[12] = 100.0f;
    g_real_player.place[13] = 200.0f;
    g_real_player.place[14] = 15.0f;
    g_real_player.place[15] = 1.0f;

    std::memset(&g_real_npc_ped, 0, sizeof(g_real_npc_ped));
    g_real_npc_ped.entity_type = 3;
    g_real_npc_ped.render_mask = 0x0FFFu;
    g_real_npc_ped.entity_id = kNpcPedEnt;
    std::memset(&g_real_vehicle, 0, sizeof(g_real_vehicle));
    g_real_vehicle.entity_type = 2;
    g_real_vehicle.render_mask = 0x0FFFu;
    g_real_vehicle.entity_id = kVehicleEnt;
    std::memset(&g_real_prop, 0, sizeof(g_real_prop));
    g_real_prop.entity_type = 4;
    g_real_prop.render_mask = 0x0FFFu;
    g_real_prop.entity_id = kPropEnt;

    std::memset(g_mock_comp6, 0, sizeof(g_mock_comp6));
    std::memcpy(g_mock_comp6 + 0x218, &kCanaryComp6Ptr, sizeof(kCanaryComp6Ptr));
    std::memset(g_mock_ped_flags, 0, sizeof(g_mock_ped_flags));
    g_update_render_mask_calls = 0;
    g_update_render_mask_log.clear();
    g_keep_anim_on_calls = 0;
    g_keep_anim_off_calls = 0;
    g_last_keep_anim_eid = kNobody;
    g_last_keep_anim_on = false;
    g_keep_anim_target = 0;
    g_keep_anim_target_calls = 0;
    g_keep_anim_uninstall_calls = 0;
    g_mock_keep_anim_diag = {};
    g_flight_end_calls = 0;
    g_last_flight_end_ent = 0;
    g_flight_step_calls = 0;
    g_last_flight_step_in_air = false;
    g_set_orientation_calls = 0;
    g_mock_set_orientation_available = true;
    g_sim_in_air = false;
    g_sim_hag = 0.0f;
    g_sim_coords_resets_upright_and_air = false;
    g_sim_engine_clears_comp6_each_tick = false;
    g_mock_get_attach = nullptr;
    g_mock_get_subents = nullptr;

    g_ped_coords[0] = 100.0f; g_ped_coords[1] = 200.0f; g_ped_coords[2] = 15.0f;
    g_ped_vel[0] = 0.0f; g_ped_vel[1] = 0.0f; g_ped_vel[2] = 0.0f;
    g_cam_coord[0] = 10.0f; g_cam_coord[1] = 20.0f; g_cam_coord[2] = 30.0f;
    g_cam_rot[0] = 0.0f; g_cam_rot[1] = 0.0f; g_cam_rot[2] = 0.0f;
    g_cam_fov = 55.0f;
    g_cam_near = 0.15f;
    g_cam_far = 8000.0f;
    g_cam_aspect = 16.0f / 9.0f;
    g_cam_aspect_valid = true;
    g_screen_w = 1920.0f;
    g_screen_h = 1080.0f;

    g_set_coords_calls = 0;
    g_set_vel_calls = 0;
    g_set_angvel_calls = 0;
    g_set_heading_calls = 0;
    g_set_rot_calls = 0;
    g_set_gravity_calls = 0;
    g_last_gravity = -1;
    std::memset(g_last_set_angvel, 0, sizeof(g_last_set_angvel));
    g_last_set_heading = 0.0f;
    std::memset(g_last_set_rot, 0, sizeof(g_last_set_rot));
    g_last_set_rot_order = -1;
    g_last_set_rot_p5 = -1;
    g_sim_engine_integrates_vel = false;
    g_both_coords_and_vel_same_tick = 0;
    g_tick_set_coords = 0;
    g_tick_set_vel = 0;
    g_ray_mocks.clear();
    g_script_main = nullptr;
    g_clock_ms = 1000;
    g_yield_remaining = 0;
    g_clock_steps_ms.clear();
    g_clock_step_idx = 0;
    g_paused = false;
    g_mock_mod_active = false;
    g_hook_ctrl_calls = 0;
    g_hook_ctrl_set_fly = 0;
    g_hook_frame_calls = 0;
    g_hook_integ_calls = 0;
    g_hook_integ_has_mat = 0;
    g_hook_integ_set_vel = 0;
    std::memset(g_hook_ctrl_vel_in, 0, sizeof(g_hook_ctrl_vel_in));
    std::memset(g_hook_ctrl_vel_cmd, 0, sizeof(g_hook_ctrl_vel_cmd));
    std::memset(g_hook_ctrl_angvel_cmd, 0, sizeof(g_hook_ctrl_angvel_cmd));
    std::memset(g_hook_integ_mat_cmd, 0, sizeof(g_hook_integ_mat_cmd));
    std::memset(g_hook_integ_linvel_cmd, 0, sizeof(g_hook_integ_linvel_cmd));
    std::memset(g_hook_integ_angvel_cmd, 0, sizeof(g_hook_integ_angvel_cmd));
}

// Reset the fake PC image patch sites to their original unpatched bytes.
void reset_patch_sites() {
    g_fake_image[kPcIronFrame]      = 0x56;
    g_fake_image[kPcIronController] = 0x4C;
    g_fake_image[kPcIronIntegrator] = 0xC5;
    g_fake_image[kPcIronCloth]      = 0x41;
    g_fake_image[kPcIronPart]       = 0x41;
}

// Patches a 12-byte mov rax, imm64; jmp rax trampoline at `image + rva` (fits in 11/17? Wait: use jmp [rip+0] = 14B or rel32 if near, or allocate trampoline near!).
// Even cleaner: use a small trampoline inside g_fake_image (at offset 0x0A000000) and a 5-byte `E9 rel32` at `image + rva` (fits in 11B room!).
void patch_site_to_fn(uint32_t rva, const void* target_fn, uint32_t tramp_rva) {
    // Write 12-byte movabs rax, target_fn; jmp rax at tramp_rva
    uint8_t* t = g_fake_image + tramp_rva;
    t[0] = 0x48; t[1] = 0xB8;
    uint64_t addr = reinterpret_cast<uint64_t>(target_fn);
    std::memcpy(t + 2, &addr, 8);
    t[10] = 0xFF; t[11] = 0xE0;

    // Write 5-byte E9 rel32 at rva -> tramp_rva
    uint8_t* site = g_fake_image + rva;
    int32_t rel = static_cast<int32_t>(static_cast<int64_t>(tramp_rva) - static_cast<int64_t>(rva + 5));
    site[0] = 0xE9;
    std::memcpy(site + 1, &rel, 4);
}

// Simulates VIronMan.asi 0xc5e80 exact CPed scale decoder
void vironman_decode_ped_scale(const uint8_t* ped, float* out_xy, float* out_z) {
    auto decode_one = [](float d) -> float {
        uint32_t bits = 0;
        std::memcpy(&bits, &d, 4);
        if ((bits & 0x7F800000u) == 0x7F800000u) return 1.0f;
        if (!(d > -0.5f)) return 1.0f;
        if (!(d < 1.0f)) return 1.0f;
        return 1.0f + d;
    };
    float d_xy = 0.0f, d_z = 0.0f;
    std::memcpy(&d_xy, ped + 0x5C, 4);
    std::memcpy(&d_z, ped + 0x6C, 4);
    *out_xy = decode_one(d_xy);
    *out_z = decode_one(d_z);
}

// Real x86-64 hook stub matching pc_ironman_call_controller ABI:
// Inputs: rsi = inst, rdi = ctrl, xmm0 = vel_in
// Outputs: xmm0 = vel_out, xmm7 = angvel_out, sets ctrl[0x222] |= 0x20 if g_hook_ctrl_set_fly
extern "C" void mock_ctrl_stub();
__asm__(
    ".text\n"
    ".globl mock_ctrl_stub\n"
    "mock_ctrl_stub:\n"
    "  mov %rsi, g_hook_ctrl_inst(%rip)\n"
    "  mov %rdi, g_hook_ctrl_ptr(%rip)\n"
    "  movaps %xmm0, g_hook_ctrl_vel_in(%rip)\n"
    "  addl $1, g_hook_ctrl_calls(%rip)\n"
    "  movl g_hook_ctrl_set_fly(%rip), %eax\n"
    "  test %eax, %eax\n"
    "  jz 2f\n"
    "  orb $0x20, 0x222(%rdi)\n"
    "  movaps g_hook_ctrl_vel_cmd(%rip), %xmm0\n"
    "  movaps g_hook_ctrl_angvel_cmd(%rip), %xmm7\n"
    "  jmp 1f\n"
    "2:\n"
    "  andb $0xdf, 0x222(%rdi)\n"
    "1:\n"
    "  ret\n"
);

// Real x86-64 hook stub matching VIronMan's kPcIronIntegrator (0x44470E0) ABI:
// Input: rcx = body (loads body+0xD0 -> xmm7, body+0xE0 -> xmm15)
// When g_hook_integ_has_mat != 0, writes 3x3 rows (Right, Fwd, Up) into [rsp+0x20/0x30/0x40]!
extern "C" void mock_integ_stub();
__asm__(
    ".text\n"
    ".globl mock_integ_stub\n"
    "mock_integ_stub:\n"
    "  addl $1, g_hook_integ_calls(%rip)\n"
    "  movups 0xd0(%rcx), %xmm7\n"
    "  movups 0xe0(%rcx), %xmm15\n"
    "  movl g_hook_integ_set_vel(%rip), %eax\n"
    "  test %eax, %eax\n"
    "  jz 1f\n"
    "  movaps g_hook_integ_linvel_cmd(%rip), %xmm7\n"
    "  movaps g_hook_integ_angvel_cmd(%rip), %xmm15\n"
    "1:\n"
    "  movl g_hook_integ_has_mat(%rip), %eax\n"
    "  test %eax, %eax\n"
    "  jz 2f\n"
    "  movaps g_hook_integ_mat_cmd(%rip), %xmm0\n"
    "  movaps %xmm0, 0x20(%rsp)\n"
    "  movaps g_hook_integ_mat_cmd+16(%rip), %xmm0\n"
    "  movaps %xmm0, 0x30(%rsp)\n"
    "  movaps g_hook_integ_mat_cmd+32(%rip), %xmm0\n"
    "  movaps %xmm0, 0x40(%rsp)\n"
    "2:\n"
    "  ret\n"
);

// Exact PS5 0x4935290 order=2 (YXZ) Euler radians -> 3x3 basis (Right, Forward, Up)
void ps5_euler_order2_to_basis(const float rot_rad[3], float right[3], float fwd[3], float up[3]) {
    const float cx = std::cos(rot_rad[0]), sx = std::sin(rot_rad[0]);
    const float cy = std::cos(rot_rad[1]), sy = std::sin(rot_rad[1]);
    const float cz = std::cos(rot_rad[2]), sz = std::sin(rot_rad[2]);
    right[0] =  cy * cz - sx * sy * sz;
    right[1] =  cy * sz + sx * sy * cz;
    right[2] = -cx * sy;
    fwd[0]   = -cx * sz;
    fwd[1]   =  cx * cz;
    fwd[2]   =  sx;
    up[0]    =  sy * cz + sx * cy * sz;
    up[1]    =  sy * sz - sx * cy * cz;
    up[2]    =  cx * cy;
}

VP_MS void mock_frame_stub() {
    g_hook_frame_calls++;
}

} // namespace

// ---------------------------------------------------------------------------
// Extern C native bridge + minimal host/core stubs for linking pc_world & pc_ironman
// ---------------------------------------------------------------------------

extern "C" {
void nativeInit(uint64_t id) {
    g_native_id = id;
    g_native_argc = 0;
}
void nativePush64(uint64_t value) {
    if (g_native_argc < 16) g_native_args[g_native_argc++] = value;
}
uint64_t* nativeCall() {
    alignas(16) static uint64_t ret[4];
    std::memset(ret, 0, sizeof(ret));
    switch (g_native_id) {
    case 0x6471F11FF69D8A77ull: // PLAYER_PED_ID
        ret[0] = kPlayerRef.a;
        ret[1] = kPlayerRef.b;
        break;
    case 0x6C660BB25792A0F9ull: // GET_ENTITY_COORDS
        std::memcpy(ret, g_ped_coords, 12);
        break;
    case 0x27306B56B7FA2D4Eull: // GET_ENTITY_VELOCITY
    case 0x95BE623A0D24F67Eull: // GET_ENTITY_SPEED_VECTOR
        std::memcpy(ret, g_ped_vel, 12);
        break;
    case 0x13D4BE90ACAD1FDAull: // GET_FINAL_RENDERED_CAM_COORD
    case 0xF467A691A6ACDFDFull: // GET_GAMEPLAY_CAM_COORD
        std::memcpy(ret, g_cam_coord, 12);
        break;
    case 0x7A22D9359FD97A42ull: // GET_FINAL_RENDERED_CAM_ROT
    case 0xA7D6A859FDAD2D4Aull: // GET_GAMEPLAY_CAM_ROT
        std::memcpy(ret, g_cam_rot, 12);
        break;
    case 0xE1AF7095FB508868ull: // GET_FINAL_RENDERED_CAM_FOV
    case 0x311391AF095691A5ull: // GET_GAMEPLAY_CAM_FOV
        std::memcpy(ret, &g_cam_fov, 4);
        break;
    case 0x5C1AA3DF0CD60C71ull: // GET_FINAL_RENDERED_CAM_NEAR_CLIP
        std::memcpy(ret, &g_cam_near, 4);
        break;
    case 0x8F2AF5909D142522ull: // GET_FINAL_RENDERED_CAM_FAR_CLIP
        std::memcpy(ret, &g_cam_far, 4);
        break;
    case 0xF9F0FE6C20641BA6ull: { // GRAPHICS::_GET_ASPECT_RATIO
        float asp = g_cam_aspect_valid ? g_cam_aspect : 0.0f;
        std::memcpy(ret, &asp, 4);
        break;
    }
    case 0x53E25C7ADC65CCAEull: // SET_ENTITY_COORDS_NO_OFFSET
        g_set_coords_calls++;
        g_tick_set_coords++;
        std::memcpy(&g_last_set_coords[0], &g_native_args[2], 8);
        std::memcpy(&g_last_set_coords[2], &g_native_args[3], 4);
        std::memcpy(g_ped_coords, g_last_set_coords, 12);
        g_real_player.place[12] = g_last_set_coords[0];
        g_real_player.place[13] = g_last_set_coords[1];
        g_real_player.place[14] = g_last_set_coords[2];
        if (g_sim_coords_resets_upright_and_air) {
            // Match PS5 0x3493af0: clears IS_IN_AIR and writes flat upright matrix from stale heading!
            g_sim_in_air = false;
            g_real_player.place[0] = 1.0f; g_real_player.place[1] = 0.0f; g_real_player.place[2] = 0.0f;
            g_real_player.place[4] = 0.0f; g_real_player.place[5] = 1.0f; g_real_player.place[6] = 0.0f;
            g_real_player.place[8] = 0.0f; g_real_player.place[9] = 0.0f; g_real_player.place[10] = 1.0f;
        }
        break;
    case 0x91692E90E3664484ull: // SET_ENTITY_VELOCITY
        g_set_vel_calls++;
        g_tick_set_vel++;
        std::memcpy(&g_last_set_vel[0], &g_native_args[2], 8);
        std::memcpy(&g_last_set_vel[2], &g_native_args[3], 4);
        std::memcpy(g_ped_vel, g_last_set_vel, 12);
        break;
    case 0x6C024422F1CAC1EAull: // SET_ENTITY_ANGULAR_VELOCITY
        g_set_angvel_calls++;
        std::memcpy(&g_last_set_angvel[0], &g_native_args[2], 8);
        std::memcpy(&g_last_set_angvel[2], &g_native_args[3], 4);
        break;
    case 0xBA3B9AE430D463F9ull: { // SET_ENTITY_HEADING (radians!)
        g_set_heading_calls++;
        float h = 0.0f;
        std::memcpy(&h, &g_native_args[2], 4);
        g_last_set_heading = h;
        // Match PS5 0x39e4150: sets upright matrix from heading_rad (preserving W lanes and pos)
        const float ch = std::cos(h), sh = std::sin(h);
        g_real_player.place[0] = ch;  g_real_player.place[1] = sh;  g_real_player.place[2] = 0.0f;
        g_real_player.place[4] = -sh; g_real_player.place[5] = ch;  g_real_player.place[6] = 0.0f;
        g_real_player.place[8] = 0.0f; g_real_player.place[9] = 0.0f; g_real_player.place[10] = 1.0f;
        break;
    }
    case 0x0121BBE16337CEB2ull: { // SET_ENTITY_ROTATION (radians, order, p5)
        g_set_rot_calls++;
        std::memcpy(&g_last_set_rot[0], &g_native_args[2], 8);
        std::memcpy(&g_last_set_rot[2], &g_native_args[3], 4);
        g_last_set_rot_order = static_cast<int>(g_native_args[4]);
        g_last_set_rot_p5 = static_cast<int>(g_native_args[5]);
        if (g_last_set_rot_order == 2) {
            float r[3], f[3], u[3];
            ps5_euler_order2_to_basis(g_last_set_rot, r, f, u);
            std::memcpy(&g_real_player.place[0], r, 12);
            std::memcpy(&g_real_player.place[4], f, 12);
            std::memcpy(&g_real_player.place[8], u, 12);
        }
        break;
    }
    case 0xB68DFF497791C813ull: // IS_ENTITY_IN_AIR
        ret[0] = g_sim_in_air ? 1ull : 0ull;
        break;
    case 0x5F709C16F2C4A451ull: // GET_ENTITY_HEIGHT_ABOVE_GROUND
        std::memcpy(ret, &g_sim_hag, 4);
        break;
    case 0x5EF7C058F31248D7ull: // SET_ENTITY_HAS_GRAVITY
        g_set_gravity_calls++;
        g_last_gravity = static_cast<int>(g_native_args[2]);
        break;
    case 0xAEF704E212175383ull: { // GET_SHAPE_TEST_RESULT
        const uint32_t handle = static_cast<uint32_t>(g_native_args[0]);
        for (const auto& rm : g_ray_mocks) {
            if (rm.handle == handle) {
                *reinterpret_cast<int64_t*>(g_native_args[1]) = rm.touched;
                std::memcpy(reinterpret_cast<void*>(g_native_args[2]), rm.at, 12);
                std::memcpy(reinterpret_cast<void*>(g_native_args[3]), rm.normal, 12);
                *reinterpret_cast<WorldRef*>(g_native_args[4]) = rm.what;
                ret[0] = static_cast<uint64_t>(rm.status);
                break;
            }
        }
        break;
    }
    default:
        break;
    }
    return ret;
}
}

namespace vp {

uint64_t world_thing(const WorldRef& who) {
    if (who.a == kPlayerRef.a && who.b == kPlayerRef.b) return reinterpret_cast<uint64_t>(&g_real_player);
    if (who.a == kNpcPedRef.a && who.b == kNpcPedRef.b) return reinterpret_cast<uint64_t>(&g_real_npc_ped);
    if (who.a == kVehicleRef.a && who.b == kVehicleRef.b) return reinterpret_cast<uint64_t>(&g_real_vehicle);
    if (who.a == kPropRef.a && who.b == kPropRef.b) return reinterpret_cast<uint64_t>(&g_real_prop);
    return 0;
}
uint32_t world_entity(const WorldRef& who) {
    if (who.a == kPlayerRef.a && who.b == kPlayerRef.b) return kPlayerEnt;
    if (who.a == kNpcPedRef.a && who.b == kNpcPedRef.b) return kNpcPedEnt;
    if (who.a == kVehicleRef.a && who.b == kVehicleRef.b) return kVehicleEnt;
    if (who.a == kPropRef.a && who.b == kPropRef.b) return kPropEnt;
    return kNobody;
}
uint32_t world_vehicle(const WorldRef& who) {
    return (who.a == kVehicleRef.a && who.b == kVehicleRef.b) ? kVehicleEnt : kNobody;
}
uint64_t world_object(const WorldRef& who, uint32_t) { return world_thing(who); }
bool world_vehicle_parts(uint32_t, VehicleParts*, VehiclePart*, uint32_t) { return false; }
uint32_t world_vehicle_part(uint32_t, uint32_t) { return 0; }
bool world_vehicle_fit(uint32_t, uint32_t, uint32_t, uint8_t) { return false; }
bool world_vehicle_unfit(uint32_t, uint32_t) { return false; }
bool world_vehicle_add(uint32_t, uint32_t) { return false; }
bool world_vehicle_remove(uint32_t, uint32_t) { return false; }
uint32_t world_vehicle_slots(uint32_t, uint32_t*, uint32_t) { return 0; }
uint32_t world_vehicle_choices(uint32_t, uint32_t, uint32_t*, uint32_t) { return 0; }
bool world_vehicle_takes(uint32_t, uint32_t) { return false; }
uint32_t world_all_parts(VehiclePart*, uint32_t) { return 0; }
CatalogStates world_catalogs() { return {}; }
uint64_t world_all_parts_id() { return 0; }
uint8_t* world_weather() { return nullptr; }
uint64_t world_script_heap() { return 0; }
uint64_t world_script_heap_size() { return 0; }
uint64_t world_script_list_type() { return 0; }
bool world_police_files(uint32_t, PoliceFiles*) { return false; }
bool world_police_change(uint32_t, uint64_t, uint32_t, uint32_t, uint32_t) { return false; }

bool world_update_render_mask(uint64_t real_entity) {
    if (!world_valid_ptr(real_entity)) return false;
    g_update_render_mask_calls++;
    g_update_render_mask_log.push_back(real_entity);
    return true;
}

uint32_t world_entity_attached_props(uint64_t real_entity, uint64_t* out, uint32_t room) {
    if (!g_mock_get_attach && !g_mock_get_subents) return 0;
    const auto get_attach = [](uint32_t eid) -> uint64_t {
        return g_mock_get_attach ? g_mock_get_attach(eid) : 0;
    };
    const auto get_sub = [](uint32_t eid) -> uint64_t {
        return g_mock_get_subents ? g_mock_get_subents(eid) : 0;
    };
    return world_collect_attached_props(real_entity, out, room, get_attach, get_sub);
}

bool world_ped_keep_anim(uint32_t entity_id, bool on) {
    if (entity_id == kNobody) return false;
    g_last_keep_anim_eid = entity_id;
    g_last_keep_anim_on = on;
    if (on) g_keep_anim_on_calls++;
    else g_keep_anim_off_calls++;
    if (entity_id == kPlayerEnt) {
        g_mock_keep_anim_diag.comp6 = reinterpret_cast<uint64_t>(g_mock_comp6);
        g_mock_keep_anim_diag.ped_flags = reinterpret_cast<uint64_t>(g_mock_ped_flags);
        g_mock_keep_anim_diag.comp6_before = g_mock_comp6[kPedComp6AnimFlagOff];
        g_mock_keep_anim_diag.ped_flags_before = g_mock_ped_flags[kPedFlagsKeepAnimOff];
        world_ped_apply_keep_anim(reinterpret_cast<uint64_t>(g_mock_comp6),
                                  reinterpret_cast<uint64_t>(g_mock_ped_flags), on);
        g_mock_keep_anim_diag.comp6_after = g_mock_comp6[kPedComp6AnimFlagOff];
        g_mock_keep_anim_diag.ped_flags_after = g_mock_ped_flags[kPedFlagsKeepAnimOff];
    }
    return true;
}

bool world_ped_keep_anim_target(uint64_t real_entity) {
    g_keep_anim_target_calls++;
    g_keep_anim_target = real_entity;
    g_mock_keep_anim_diag.target_entity = real_entity;
    if (real_entity) g_mock_keep_anim_diag.hook_installed = true;
    return g_mock_keep_anim_diag.hook_installed;
}

void world_ped_keep_anim_uninstall() {
    g_keep_anim_uninstall_calls++;
    g_keep_anim_target = 0;
    g_mock_keep_anim_diag.target_entity = 0;
    g_mock_keep_anim_diag.hook_installed = false;
}

WorldKeepAnimDiag world_ped_keep_anim_diag() {
    return g_mock_keep_anim_diag;
}

bool world_ped_flight_step(uint64_t, const float[4], bool set_in_air) {
    g_flight_step_calls++;
    g_last_flight_step_in_air = set_in_air;
    if (set_in_air) g_sim_in_air = true;
    return true;
}

void world_ped_flight_end(uint64_t real_entity) {
    g_flight_end_calls++;
    g_last_flight_end_ent = real_entity;
}

bool world_entity_set_orientation(uint64_t real_entity, const float right[4], const float fwd[4], const float up[4]) {
    if (!g_mock_set_orientation_available) return false;
    if (!world_valid_ptr(real_entity) || !world_valid_orthonormal_basis(right, fwd, up)) return false;
    g_set_orientation_calls++;
    auto* const ent = reinterpret_cast<FakeRealEntity*>(real_entity);
    ent->place[0] = right[0]; ent->place[1] = right[1]; ent->place[2] = right[2];
    ent->place[4] = fwd[0];   ent->place[5] = fwd[1];   ent->place[6] = fwd[2];
    ent->place[8] = up[0];    ent->place[9] = up[1];    ent->place[10] = up[2];
    return true;
}

uint64_t world_ui_mgr() { return 0; }

bool look_ped(const WorldRef& who) {
    return (who.a == kPlayerRef.a && who.b == kPlayerRef.b) ||
           (who.a == kNpcPedRef.a && who.b == kNpcPedRef.b);
}
uint64_t look_model_of(const WorldRef&) { return 0x12345678ull; }
uint64_t look_model(uint64_t, uint32_t*) { return 0; }
uint64_t look_name_of(uint32_t) { return 0; }
uint64_t look_pieces(uint32_t) { return 0; }
void look_take_off(uint32_t, const uint32_t*, uint32_t, uint8_t) {}
void look_take_off_item(uint32_t, uint32_t, uint32_t) {}
void look_key(PieceKey* out, uint32_t, uint32_t, uint32_t) { if (out) *out = {}; }
bool look_ready(const PieceKey&) { return false; }
bool look_load(const PieceKey&) { return false; }
void look_whole(PieceKey* out, uint32_t, uint32_t) { if (out) *out = {}; }
uint64_t look_file(const PieceKey&) { return 0; }
bool look_put_on(const WorldRef&, const PieceKey&, uint8_t, uint64_t) { return false; }
uint32_t look_outfit(uint8_t, uint8_t*) { return kNoOutfit; }
bool look_tie(const WorldRef&, uint32_t, uint8_t) { return false; }
void look_fill(uint32_t, const WorldRef&, const uint32_t*) {}
bool look_wear(uint32_t, const WorldRef&, uint8_t) { return false; }
bool look_outfit_load(uint32_t) { return false; }
void look_drop(uint32_t) {}

void shelf_memory(void* (*)(size_t), void (*)(void*)) {}
bool shelf_frame() { return false; }
bool shelf_places(uint64_t, ShelfPlaces*) { return false; }
uint64_t shelf_find(uint64_t, uint32_t) { return 0; }
bool shelf_ready(uint64_t) { return false; }
bool shelf_lend() { return false; }
void shelf_take_back() {}
ShelfStats shelf_stats() { return {}; }
int shelf_state(uint64_t) { return 0; }

bool host_in_pause() { return g_paused; }
bool host_start_script(void (*main)(), bool) { g_script_main = main; return true; }
void host_screen(float* w, float* h) { if (w) *w = g_screen_w; if (h) *h = g_screen_h; }
bool host_readable(uint64_t p, uint64_t n) { return p != 0 && n > 0; }
HostRegion host_region(uint64_t) { return {}; }
void pc_known(uint32_t, uint32_t) {}

namespace pe {
uint64_t pc_pose_call(PcCall) { return 0; }
uint64_t pc_money_player() { return 0; }
const Module* module_find(const char*) { return g_mock_mod_active ? &g_mock_mod : nullptr; }
Thread* thread_game() { return &g_thread; }
bool thread_enter(Thread*) { return true; }
uint32_t clock_ms() { return g_clock_ms; }
bool thread_yield(uint32_t) {
    if (g_tick_set_coords > 0 && g_tick_set_vel > 0) g_both_coords_and_vel_same_tick++;
    g_tick_set_coords = 0;
    g_tick_set_vel = 0;

    uint32_t step = 16;
    if (g_clock_step_idx < g_clock_steps_ms.size()) {
        step = g_clock_steps_ms[g_clock_step_idx++];
    }
    if (g_sim_engine_integrates_vel && step > 0) {
        const float dt = static_cast<float>(step) * 0.001f;
        g_ped_coords[0] += g_ped_vel[0] * dt;
        g_ped_coords[1] += g_ped_vel[1] * dt;
        g_ped_coords[2] += g_ped_vel[2] * dt;
    }
    g_clock_ms += step;
    if (g_yield_remaining <= 0) return false;
    g_yield_remaining--;
    if (g_sim_engine_clears_comp6_each_tick) {
        g_mock_comp6[kPedComp6AnimFlagOff] &= static_cast<uint8_t>(~kPedComp6AnimKeepBit);
    }
    return true;
}
void logf(const char*, ...) {}
} // namespace pe
} // namespace vp

namespace {

// ---------------------------------------------------------------------------
// Test 1: place[7]/place[11] isolation + real PS5 entity untouched + body ptr survival
// ---------------------------------------------------------------------------
void test_ped_mirror_scale_and_phys_survival() {
    reset_mock_world();
    reset_patch_sites();

    const uint64_t img = reinterpret_cast<uint64_t>(g_fake_image);
    pc_world_install(img);
    pc_ironman_install(img);
    patch_site_to_fn(kPcIronController, reinterpret_cast<const void*>(&mock_ctrl_stub), kPcSpare + 0x100u);

    // Trigger initial player view & sync
    const uint64_t ped_addr = pc_world_player(nullptr);
    T_CHECK(ped_addr != 0);
    const uint8_t* ped_bytes = reinterpret_cast<const uint8_t*>(ped_addr);

    for (int tick = 0; tick < 12; tick++) {
        // Poison real PS5 entity each tick (as if RAGE wrote non-zero padding floats)
        g_real_player.place[7] = 0.95f;
        g_real_player.place[11] = -0.45f;
        g_real_player.body = 0xCAFEBABE12345678ull;

        pc_ironman_sync_frame();
        pc_world_leave();
        pc_world_frame();

        // Check IronMan's ped mirror has clean 0.0f scale deltas (=> 1.0x unstretched in 0xc5e80!)
        float p7 = -99.0f, p11 = -99.0f;
        std::memcpy(&p7, ped_bytes + 0x5C, 4);
        std::memcpy(&p11, ped_bytes + 0x6C, 4);
        T_NEAR(p7, 0.0f, 1e-6f);
        T_NEAR(p11, 0.0f, 1e-6f);

        float s_xy = 0.0f, s_z = 0.0f;
        vironman_decode_ped_scale(ped_bytes, &s_xy, &s_z);
        T_NEAR(s_xy, 1.0f, 1e-6f);
        T_NEAR(s_z, 1.0f, 1e-6f);

        // Verify real PS5 entity +0x5C/+0x6C was NEVER clobbered!
        T_NEAR(g_real_player.place[7], 0.95f, 1e-6f);
        T_NEAR(g_real_player.place[11], -0.45f, 1e-6f);

        // Verify g_objects[0].body still points to g_fake_ped_phys (NOT real PS5 body!)
        uint64_t mirror_body = 0;
        std::memcpy(&mirror_body, ped_bytes + 0x38, 8);
        T_NE(mirror_body, 0ull);
        T_NE(mirror_body, 0xCAFEBABE12345678ull);
        uint32_t phys_handle = 0;
        std::memcpy(&phys_handle, reinterpret_cast<const void*>(mirror_body + 0x10), 4);
        T_EQ(phys_handle, 0x00010001u);
    }
}

// ---------------------------------------------------------------------------
// Test 2: g_fake_body + 0x90 survives pc_ironman_frame() fiber yields
// ---------------------------------------------------------------------------
void test_fake_body_survives_fiber_yields() {
    reset_mock_world();
    reset_patch_sites();

    const uint64_t img = reinterpret_cast<uint64_t>(g_fake_image);
    pc_world_install(img);
    pc_ironman_install(img);
    patch_site_to_fn(kPcIronController, reinterpret_cast<const void*>(&mock_ctrl_stub), kPcSpare + 0x100u);

    g_ped_coords[0] = 123.5f;
    g_ped_coords[1] = -456.25f;
    g_ped_coords[2] = 78.75f;
    pc_ironman_sync_frame();

    // Locate g_fake_body via kPcIronPhysLevel -> +0x28 entries[1].inst -> +0x20 body
    uint64_t phys_level = 0;
    std::memcpy(&phys_level, g_fake_image + kPcIronPhysLevel, 8);
    T_CHECK(phys_level != 0);
    uint64_t entries = 0;
    std::memcpy(&entries, reinterpret_cast<const void*>(phys_level + 0x28), 8);
    T_CHECK(entries != 0);
    uint64_t inst = 0;
    std::memcpy(&inst, reinterpret_cast<const void*>(entries + 16), 8); // entries[1].inst
    T_CHECK(inst != 0);
    uint64_t body = 0;
    std::memcpy(&body, reinterpret_cast<const void*>(inst + 0x20), 8);
    T_CHECK(body != 0);

    float mat[16] = {};
    std::memcpy(mat, reinterpret_cast<const void*>(body + 0x90), sizeof(mat));
    T_NEAR(mat[12], 123.5f, 1e-4f);
    T_NEAR(mat[13], -456.25f, 1e-4f);
    T_NEAR(mat[14], 78.75f, 1e-4f);

    // Simulate 25 cooperative fiber yields calling pc_ironman_frame()
    for (int i = 0; i < 25; i++) {
        pc_ironman_frame();
    }

    float mat_after[16] = {};
    std::memcpy(mat_after, reinterpret_cast<const void*>(body + 0x90), sizeof(mat_after));
    T_NEAR(mat_after[12], 123.5f, 1e-4f);
    T_NEAR(mat_after[13], -456.25f, 1e-4f);
    T_NEAR(mat_after[14], 78.75f, 1e-4f);
}

// ---------------------------------------------------------------------------
// Test 3: Camera mirror strictly radians across all headings + orthonormal + aspect
// ---------------------------------------------------------------------------
void test_camera_mirror_radians_and_aspect() {
    reset_mock_world();
    reset_patch_sites();

    const uint64_t img = reinterpret_cast<uint64_t>(g_fake_image);
    pc_world_install(img);
    pc_ironman_install(img);
    patch_site_to_fn(kPcIronController, reinterpret_cast<const void*>(&mock_ctrl_stub), kPcSpare + 0x100u);

    constexpr float kPi = 3.14159265358979323846f;
    struct CamCase { float rx, ry, rz; };
    const CamCase cases[] = {
        {0.0f,  0.0f,  0.0f},         // exact North
        {0.0f,  0.0f,  0.03f},        // near North (+1.72 deg in rad)
        {0.0f,  0.0f, -0.03f},        // near North (-1.72 deg in rad)
        {0.0f,  0.0f,  kPi * 0.5f},   // West (+90 deg)
        {0.0f,  0.0f, -kPi * 0.5f},   // East (-90 deg)
        {0.0f,  0.0f,  kPi},          // South (+180 deg)
        {0.0f,  0.0f, -kPi},          // South (-180 deg)
        {0.35f, 0.12f, 0.03f},        // pitched + rolled near North
        {-0.42f, -0.08f, 2.75f},      // pitched down looking SE
    };

    for (const auto& tc : cases) {
        g_cam_rot[0] = tc.rx;
        g_cam_rot[1] = tc.ry;
        g_cam_rot[2] = tc.rz;
        g_cam_coord[0] = 42.0f; g_cam_coord[1] = -18.5f; g_cam_coord[2] = 6.25f;
        g_cam_fov = 60.0f;
        g_cam_near = 0.2f;
        g_cam_far = 9000.0f;

        pc_ironman_sync_frame();

        uint32_t slot = 0;
        std::memcpy(&slot, g_fake_image + kPcIronCamSlot + 4, 4);
        T_CHECK(slot <= 1);
        float basis[16] = {}, frust[4] = {};
        std::memcpy(basis, g_fake_image + kPcIronCamBasis + slot * 0x730, 64);
        std::memcpy(frust, g_fake_image + kPcIronCamFrustum + slot * 0x730, 16);

        const float* R = &basis[0];
        const float* U = &basis[4];
        const float* B = &basis[8];
        const float* P = &basis[12];

        // Analytical Rz(z) * Rx(x) * Ry(y): right = col0, forward = col1, up = col2, back = -forward
        const float cx = std::cos(tc.rx), sx = std::sin(tc.rx);
        const float cy = std::cos(tc.ry), sy = std::sin(tc.ry);
        const float cz = std::cos(tc.rz), sz = std::sin(tc.rz);
        const float exp_r[3] = {cz * cy - sz * sx * sy, sz * cy + cz * sx * sy, -cx * sy};
        const float exp_f[3] = {-sz * cx,               cz * cx,                 sx};
        const float exp_u[3] = {cz * sy + sz * sx * cy, sz * sy - cz * sx * cy,  cx * cy};
        const float exp_b[3] = {-exp_f[0], -exp_f[1], -exp_f[2]};

        for (int k = 0; k < 3; k++) {
            T_NEAR(R[k], exp_r[k], 1e-4f);
            T_NEAR(U[k], exp_u[k], 1e-4f);
            T_NEAR(B[k], exp_b[k], 1e-4f);
            T_NEAR(P[k], g_cam_coord[k], 1e-4f);
        }

        // Orthonormality & right-handed det == +1
        auto dot3 = [](const float* a, const float* b) { return a[0]*b[0] + a[1]*b[1] + a[2]*b[2]; };
        T_NEAR(dot3(R, R), 1.0f, 1e-4f);
        T_NEAR(dot3(U, U), 1.0f, 1e-4f);
        T_NEAR(dot3(B, B), 1.0f, 1e-4f);
        T_NEAR(dot3(R, U), 0.0f, 1e-4f);
        T_NEAR(dot3(R, B), 0.0f, 1e-4f);
        T_NEAR(dot3(U, B), 0.0f, 1e-4f);

        const float cx_ru[3] = {
            R[1]*U[2] - R[2]*U[1],
            R[2]*U[0] - R[0]*U[2],
            R[0]*U[1] - R[1]*U[0]
        };
        const float det = dot3(cx_ru, B);
        T_NEAR(det, 1.0f, 1e-4f);

        T_NEAR(frust[0], g_cam_near, 1e-4f);
        T_NEAR(frust[1], g_cam_far, 1e-2f);
        T_NEAR(frust[2], g_cam_fov, 1e-4f);
    }

    // Aspect ratio tests: 16:9 (1080p, 4K), 21:9, 4:3, plus fallback to host_screen when native returns 0
    struct AspectCase { float native_asp; bool valid; float sw, sh; float expect; };
    const AspectCase acases[] = {
        {16.0f / 9.0f,   true,  1920.0f, 1080.0f, 16.0f / 9.0f},
        {16.0f / 9.0f,   true,  3840.0f, 2160.0f, 16.0f / 9.0f},
        {3440.0f / 1440.0f, true, 3440.0f, 1440.0f, 3440.0f / 1440.0f},
        {4.0f / 3.0f,    true,  1440.0f, 1080.0f, 4.0f / 3.0f},
        {0.0f,           false, 1920.0f, 1080.0f, 16.0f / 9.0f},
        {0.0f,           false, 3440.0f, 1440.0f, 3440.0f / 1440.0f},
        {0.0f,           false, 1440.0f, 1080.0f, 4.0f / 3.0f},
        {0.0f,           false, 3840.0f, 2160.0f, 16.0f / 9.0f},
    };
    for (const auto& ac : acases) {
        g_cam_aspect = ac.native_asp;
        g_cam_aspect_valid = ac.valid;
        g_screen_w = ac.sw;
        g_screen_h = ac.sh;
        pc_ironman_sync_frame();
        uint32_t slot = 0;
        std::memcpy(&slot, g_fake_image + kPcIronCamSlot + 4, 4);
        float frust[4] = {};
        std::memcpy(frust, g_fake_image + kPcIronCamFrustum + slot * 0x730, 16);
        T_NEAR(frust[3], ac.expect, 1e-3f);
    }
}

// ---------------------------------------------------------------------------
// Test 4: Single-integrated flight kinematics (no 2x velocity feedback, clean diff_ms==0)
// ---------------------------------------------------------------------------
void test_flight_single_integration_and_zero_dt() {
    reset_mock_world();
    reset_patch_sites();

    const uint64_t img = reinterpret_cast<uint64_t>(g_fake_image);
    pc_world_install(img);
    pc_ironman_install(img);
    patch_site_to_fn(kPcIronController, reinterpret_cast<const void*>(&mock_ctrl_stub), kPcSpare + 0x100u);
    patch_site_to_fn(kPcIronFrame, reinterpret_cast<const void*>(&mock_frame_stub), 0x0A000100u);

    g_hook_ctrl_set_fly = 1;
    g_hook_ctrl_vel_cmd[0] = 24.0f;
    g_hook_ctrl_vel_cmd[1] = -12.0f;
    g_hook_ctrl_vel_cmd[2] = 6.0f;
    g_sim_engine_integrates_vel = true;

    // 12 ticks: include a diff_ms == 0 tick in the middle!
    g_clock_steps_ms = {16, 16, 16, 16, 0, 16, 16, 16, 16, 16, 16, 16};
    g_yield_remaining = 11; // runs 12 iterations total

    const float start_x = g_ped_coords[0], start_y = g_ped_coords[1], start_z = g_ped_coords[2];

    pc_ironman_frame();
    T_CHECK(g_script_main != nullptr);
    g_script_main();

    T_GE(g_hook_ctrl_calls, 10);
    // CRITICAL: Must NEVER call BOTH SET_ENTITY_COORDS_NO_OFFSET and SET_ENTITY_VELOCITY on the same tick!
    T_EQ(g_both_coords_and_vel_same_tick, 0);
    T_GE(g_set_vel_calls, 10);

    // Total elapsed time = 11 * 0.016s = 0.176s (ignoring the 0ms tick)
    const float total_t = 11.0f * 0.016f;
    const float dx = g_ped_coords[0] - start_x;
    const float dy = g_ped_coords[1] - start_y;
    const float dz = g_ped_coords[2] - start_z;

    // Must be ~1.0x integration, NEVER 2.0x double-integrated!
    T_NEAR(dx, g_hook_ctrl_vel_cmd[0] * total_t, 1.0f);
    T_NEAR(dy, g_hook_ctrl_vel_cmd[1] * total_t, 0.6f);
    T_NEAR(dz, g_hook_ctrl_vel_cmd[2] * total_t, 0.4f);

    // Controller feedback vel_in must match ~1.0x cmd_vel (no 2x velocity feedback!)
    T_NEAR(g_hook_ctrl_vel_in[0], g_hook_ctrl_vel_cmd[0], 2.0f);
    T_NEAR(g_hook_ctrl_vel_in[1], g_hook_ctrl_vel_cmd[1], 1.5f);
    T_NEAR(g_hook_ctrl_vel_in[2], g_hook_ctrl_vel_cmd[2], 1.0f);

    // Check finite dt written to kPcIronFrameDt
    float dt_written = 0.0f;
    std::memcpy(&dt_written, g_fake_image + kPcIronFrameDt, 4);
    T_CHECK(std::isfinite(dt_written) && dt_written > 0.0f && dt_written <= 0.1f);
}

// ---------------------------------------------------------------------------
// Test 5: Multi-ray ring buffer + peds, vehicles, AND objects resolution
// ---------------------------------------------------------------------------
void test_multi_ray_ring_and_entity_types() {
    reset_mock_world();
    reset_patch_sites();

    const uint64_t img = reinterpret_cast<uint64_t>(g_fake_image);
    pc_world_install(img);
    pc_ironman_install(img);

    const auto ray_result = reinterpret_cast<MsFn<uint32_t, uint32_t, void*>>(pc_ironman_call(kPcIronRayResult));
    const auto phys_entity = reinterpret_cast<MsFn<uint64_t, uint32_t>>(pc_ironman_call(kPcIronPhysEntity));
    T_CHECK(ray_result != nullptr);
    T_CHECK(phys_entity != nullptr);

    // Prepare 18 concurrent rays mixing NPC ped, vehicle, and world object/prop
    const WorldRef targets[3] = {kNpcPedRef, kVehicleRef, kPropRef};
    constexpr int kConcurrent = 18;
    uint32_t handles[kConcurrent] = {};
    for (int i = 0; i < kConcurrent; i++) {
        RayMock rm{};
        rm.handle = 500u + static_cast<uint32_t>(i);
        rm.status = 2;
        rm.touched = 1;
        rm.at[0] = 10.0f + static_cast<float>(i);
        rm.at[1] = 20.0f + static_cast<float>(i) * 2.0f;
        rm.at[2] = 3.0f;
        rm.normal[0] = 0.0f; rm.normal[1] = 0.0f; rm.normal[2] = 1.0f;
        rm.what = targets[i % 3];
        g_ray_mocks.push_back(rm);
    }

    // Submit ALL 18 rays before resolving ANY phys_entity handle!
    for (int i = 0; i < kConcurrent; i++) {
        alignas(16) uint8_t out_buf[0x40];
        std::memset(out_buf, 0xCC, sizeof(out_buf));
        const uint32_t st = ray_result(500u + static_cast<uint32_t>(i), out_buf);
        T_EQ(st, 2u);

        float at[3] = {}, nrm[3] = {};
        std::memcpy(at, out_buf + 0x00, 12);
        std::memcpy(nrm, out_buf + 0x10, 12);
        T_NEAR(at[0], 10.0f + static_cast<float>(i), 1e-5f);
        T_NEAR(at[1], 20.0f + static_cast<float>(i) * 2.0f, 1e-5f);
        T_NEAR(at[2], 3.0f, 1e-5f);
        T_NEAR(nrm[2], 1.0f, 1e-5f);

        // Verify padding bytes at +0x0C, +0x1C, +0x24..0x2F were initialized (not 0xCC poison!)
        uint32_t pad_c = 0, pad_1c = 0, pad_24 = 0;
        std::memcpy(&pad_c, out_buf + 0x0C, 4);
        std::memcpy(&pad_1c, out_buf + 0x1C, 4);
        std::memcpy(&pad_24, out_buf + 0x24, 4);
        T_EQ(pad_c, 0u);
        T_EQ(pad_1c, 0u);
        T_EQ(pad_24, 0u);

        std::memcpy(&handles[i], out_buf + 0x20, 4);
        T_NE(handles[i], 0u);
    }

    // All 18 handles must be unique (no single-global clobber!)
    for (int i = 0; i < kConcurrent; i++) {
        for (int j = i + 1; j < kConcurrent; j++) {
            T_NE(handles[i], handles[j]);
        }
    }

    // Resolve all 18 handles -> MUST succeed for peds, vehicles, AND objects!
    uint64_t obj_ped = 0, obj_veh = 0, obj_prop = 0;
    for (int i = 0; i < kConcurrent; i++) {
        const uint64_t obj = phys_entity(handles[i]);
        T_CHECK_MSG(obj != 0, "ray %d (kind=%d) failed phys_entity resolution", i, i % 3);
        WorldRef got{};
        T_CHECK(pc_world_who(obj, &got));
        T_EQ(got.a, targets[i % 3].a);
        T_EQ(got.b, targets[i % 3].b);
        if (i % 3 == 0) obj_ped = obj;
        else if (i % 3 == 1) obj_veh = obj;
        else obj_prop = obj;
    }
    T_CHECK(obj_ped != 0 && obj_veh != 0 && obj_prop != 0);
    T_CHECK(obj_ped != obj_veh && obj_veh != obj_prop && obj_ped != obj_prop);

    // Ring wrap-around stress test (80 sequential rays > 64 ring slots)
    for (int i = 0; i < 80; i++) {
        RayMock rm{};
        rm.handle = 9000u + static_cast<uint32_t>(i);
        rm.status = 2;
        rm.touched = 1;
        rm.at[0] = static_cast<float>(i);
        rm.normal[2] = 1.0f;
        rm.what = targets[i % 3];
        g_ray_mocks.push_back(rm);
        alignas(16) uint8_t out_buf[0x40] = {};
        T_EQ(ray_result(rm.handle, out_buf), 2u);
        uint32_t h = 0;
        std::memcpy(&h, out_buf + 0x20, 4);
        T_NE(phys_entity(h), 0ull);
    }
}

// ---------------------------------------------------------------------------
// Test 6: pc_ironman_find_reactor() scans .text ONLY (ignores .rsrc)
// ---------------------------------------------------------------------------
void write_reactor_pattern(uint8_t* base, uint32_t p2_off, uint32_t p1_off,
                           uint32_t item_rva, uint32_t reactor_rva) {
    // Pattern 2 (27 bytes at p2_off):
    // 83 3D <0> 00  0F 84 <0>  48 83 3D <d_item> 00  0F 84 <0>
    uint8_t* q = base + p2_off;
    q[0] = 0x83; q[1] = 0x3D; q[6] = 0x00;
    q[7] = 0x0F; q[8] = 0x84;
    q[13] = 0x48; q[14] = 0x83; q[15] = 0x3D;
    const int32_t d_item = static_cast<int32_t>(static_cast<int64_t>(item_rva) - static_cast<int64_t>(p2_off + 21));
    std::memcpy(q + 16, &d_item, 4);
    q[20] = 0x00; q[21] = 0x0F; q[22] = 0x84;

    // Pattern 1 (14 bytes at p1_off):
    // 80 3D <d1> 00  0F 94 05 <d2>
    uint8_t* p = base + p1_off;
    p[0] = 0x80; p[1] = 0x3D;
    const int32_t d1 = static_cast<int32_t>(static_cast<int64_t>(reactor_rva) - static_cast<int64_t>(p1_off + 7));
    std::memcpy(p + 2, &d1, 4);
    p[6] = 0x00;
    p[7] = 0x0F; p[8] = 0x94; p[9] = 0x05;
    const int32_t d2 = static_cast<int32_t>(static_cast<int64_t>(reactor_rva) - static_cast<int64_t>(p1_off + 14));
    std::memcpy(p + 10, &d2, 4);
}

void test_find_reactor_text_only() {
    vtest::PeImageBuilder pe;
    pe.init(0x40000, 0x10000, 0x10000); // .text @ 0x1000..0x11000, .rsrc @ 0x20000..0x30000

    // Case A: pattern exists ONLY in .rsrc -> MUST NOT match!
    const uint32_t rsrc_item = 0x28000;
    const uint32_t rsrc_reactor = 0x28010;
    write_reactor_pattern(pe.buf.data(), 0x21000, 0x21100, rsrc_item, rsrc_reactor);

    uint8_t* out_reactor = nullptr;
    const uint64_t* out_item = nullptr;
    T_CHECK(!pc_ironman_find_reactor(pe.buf.data(), pe.buf.size(), &out_reactor, &out_item));

    // Case B: pattern exists in .text AND decoy remains in .rsrc -> MUST match ONLY .text!
    const uint32_t text_item = 0x18000;
    const uint32_t text_reactor = 0x18010;
    write_reactor_pattern(pe.buf.data(), 0x2000, 0x2100, text_item, text_reactor);

    T_CHECK(pc_ironman_find_reactor(pe.buf.data(), pe.buf.size(), &out_reactor, &out_item));
    T_CHECK(out_reactor == pe.buf.data() + text_reactor);
    T_CHECK(out_item == reinterpret_cast<const uint64_t*>(pe.buf.data() + text_item));

    // Case C: null / tiny buffers
    T_CHECK(!pc_ironman_find_reactor(nullptr, 1024, &out_reactor, &out_item));
    T_CHECK(!pc_ironman_find_reactor(pe.buf.data(), 8, &out_reactor, &out_item));
}

// ---------------------------------------------------------------------------
// Test 7: pc_ironman_forget() clean unload & reload safety (verified under ASan)
// ---------------------------------------------------------------------------
void test_forget_and_reload() {
    reset_mock_world();
    reset_patch_sites();

    const uint64_t img = reinterpret_cast<uint64_t>(g_fake_image);
    pc_world_install(img);
    pc_ironman_install(img);

    // Allocate a heap-backed fake DLL image so ASan immediately traps any UAF after free!
    vtest::PeImageBuilder pe;
    pe.init(0x40000, 0x10000, 0x10000);
    write_reactor_pattern(pe.buf.data(), 0x2000, 0x2100, 0x18000, 0x18010);

    uint8_t* dll1 = static_cast<uint8_t*>(std::malloc(pe.buf.size()));
    T_CHECK(dll1 != nullptr);
    std::memcpy(dll1, pe.buf.data(), pe.buf.size());

    g_mock_mod = {};
    g_mock_mod.name = "VIronMan.asi";
    g_mock_mod.base = dll1;
    g_mock_mod.size = pe.buf.size();
    g_mock_mod_active = true;

    patch_site_to_fn(kPcIronController, reinterpret_cast<const void*>(&mock_ctrl_stub), 0x0A000000u);
    pc_ironman_sync_frame();

    // Unload DLL1
    const Gone gone1{reinterpret_cast<uint64_t>(dll1), pe.buf.size()};
    pc_ironman_forget(gone1);
    g_mock_mod_active = false;
    reset_patch_sites();
    std::free(dll1); // ASan poisons dll1 completely

    // Post-unload calls must NOT touch freed dll1!
    pc_ironman_frame();
    pc_ironman_sync_frame();

    // Reload DLL2 at a brand new heap address
    uint8_t* dll2 = static_cast<uint8_t*>(std::malloc(pe.buf.size()));
    T_CHECK(dll2 != nullptr);
    std::memcpy(dll2, pe.buf.data(), pe.buf.size());
    g_mock_mod.base = dll2;
    g_mock_mod.size = pe.buf.size();
    g_mock_mod_active = true;

    patch_site_to_fn(kPcIronController, reinterpret_cast<const void*>(&mock_ctrl_stub), 0x0A000000u);
    g_cam_rot[2] = 0.25f;
    pc_ironman_sync_frame();
    pc_ironman_frame();
    T_CHECK(g_script_main != nullptr);

    // Cleanly unload DLL2
    const Gone gone2{reinterpret_cast<uint64_t>(dll2), pe.buf.size()};
    pc_ironman_forget(gone2);
    g_mock_mod_active = false;
    std::free(dll2);
}

// ---------------------------------------------------------------------------
// Test 8: P0 Crash Fix — world_ped_apply_keep_anim writes comp6+0x213 (NOT +0x21B)
//         and NEVER corrupts the 64-bit pointer at comp6+0x218
// ---------------------------------------------------------------------------
void test_keep_anim_comp6_offset_no_ptr_corruption() {
    alignas(16) uint8_t comp6[0x240];
    alignas(16) uint8_t pflags[0x100];
    std::memset(comp6, 0, sizeof(comp6));
    std::memset(pflags, 0, sizeof(pflags));

    // Pre-populate comp6+0x218 with a heap pointer whose bit 26 is 0 (Live Test #2 case: 0x101181c230)
    const uint64_t ptr_bit26_zero = 0x000000101181c230ull;
    std::memcpy(comp6 + 0x218, &ptr_bit26_zero, 8);
    // Pre-populate unrelated flag bits in +0x210..+0x213 and +0x4C to confirm only target bits toggle
    const uint32_t init_flags = 0x12345678u; // byte +0x213 = 0x12 (bit 0x04 is 0)
    std::memcpy(comp6 + 0x210, &init_flags, 4);
    pflags[0x4C] = 0x25u;

    world_ped_apply_keep_anim(reinterpret_cast<uint64_t>(comp6),
                              reinterpret_cast<uint64_t>(pflags), true);

    uint32_t flags_on = 0;
    uint64_t ptr_after_on = 0;
    std::memcpy(&flags_on, comp6 + 0x210, 4);
    std::memcpy(&ptr_after_on, comp6 + 0x218, 8);
    T_EQ(flags_on, init_flags | 0x04000000u); // +0x213 bit 0x04 set (checked by 0x721a90 @ 0x721eb4)
    T_EQ(comp6[0x213], uint8_t{0x16u});
    T_EQ(pflags[0x4C], uint8_t{0xA5u});       // +0x4C bit 0x80 set (matches native 0x545b9df63bf0c37a)
    T_EQ(ptr_after_on, ptr_bit26_zero);       // MUST NOT become 0x101581c230!

    world_ped_apply_keep_anim(reinterpret_cast<uint64_t>(comp6),
                              reinterpret_cast<uint64_t>(pflags), false);
    uint32_t flags_off = 0;
    uint64_t ptr_after_off = 0;
    std::memcpy(&flags_off, comp6 + 0x210, 4);
    std::memcpy(&ptr_after_off, comp6 + 0x218, 8);
    T_EQ(flags_off, init_flags);
    T_EQ(pflags[0x4C], uint8_t{0x25u});
    T_EQ(ptr_after_off, ptr_bit26_zero);

    // Also test a valid pointer whose bit 26 IS 1 (e.g. 0x101581c230): clearing MUST NOT subtract 64 MiB!
    const uint64_t ptr_bit26_one = 0x000000101581c230ull;
    std::memcpy(comp6 + 0x218, &ptr_bit26_one, 8);
    world_ped_apply_keep_anim(reinterpret_cast<uint64_t>(comp6),
                              reinterpret_cast<uint64_t>(pflags), false);
    uint64_t ptr_after_clear = 0;
    std::memcpy(&ptr_after_clear, comp6 + 0x218, 8);
    T_EQ(ptr_after_clear, ptr_bit26_one);
}

// ---------------------------------------------------------------------------
// Test 9: P0 Mid-air suit unequip / flight end teardown preserves comp6+0x218
// ---------------------------------------------------------------------------
void test_midair_unequip_flight_end_teardown() {
    reset_mock_world();
    reset_patch_sites();

    const uint64_t img = reinterpret_cast<uint64_t>(g_fake_image);
    pc_world_install(img);
    pc_ironman_install(img);
    patch_site_to_fn(kPcIronController, reinterpret_cast<const void*>(&mock_ctrl_stub), kPcSpare + 0x100u);
    patch_site_to_fn(kPcIronFrame, reinterpret_cast<const void*>(&mock_frame_stub), 0x0A000100u);

    const auto vis_sync = reinterpret_cast<MsFn<void, uint64_t>>(pc_ironman_call(kPcIronRenderMask));
    T_CHECK(vis_sync != nullptr);

    const uint64_t ped_view = pc_world_player(nullptr);
    T_CHECK(ped_view != 0);

    // 1. Equip suit -> hide real player ped (shadow-only 0x000C)
    const uint16_t kShadowOnly = 0x000Cu;
    std::memcpy(reinterpret_cast<void*>(ped_view + 0x98), &kShadowOnly, 2);
    vis_sync(ped_view);
    T_EQ(g_real_player.render_mask, kShadowOnly);
    T_EQ(g_mock_comp6[kPedComp6AnimFlagOff], kPedComp6AnimKeepBit);
    T_EQ(g_mock_ped_flags[kPedFlagsKeepAnimOff], kPedFlagsKeepAnimBit);

    // 2. Fly in mid-air for 4 ticks, then unequip suit mid-air and end flight
    g_hook_ctrl_set_fly = 1;
    g_hook_ctrl_vel_cmd[0] = 10.0f;
    g_hook_ctrl_vel_cmd[1] = 0.0f;
    g_hook_ctrl_vel_cmd[2] = 8.0f;
    g_sim_engine_integrates_vel = true;
    g_yield_remaining = 3; // 4 flying ticks

    pc_ironman_frame();
    T_CHECK(g_script_main != nullptr);
    g_script_main();
    T_EQ(g_last_gravity, 0);
    T_EQ(g_flight_end_calls, 0);

    // 3. Suit unequipped mid-air: restore render mask to 0x0FFF & stop flying
    const uint16_t kVisible = 0x0FFFu;
    std::memcpy(reinterpret_cast<void*>(ped_view + 0x98), &kVisible, 2);
    vis_sync(ped_view);
    T_EQ(g_real_player.render_mask, kVisible);
    T_EQ(g_mock_comp6[kPedComp6AnimFlagOff], uint8_t{0});
    T_EQ(g_mock_ped_flags[kPedFlagsKeepAnimOff], uint8_t{0});

    // Run 2 more ticks so g_flying transitions false -> world_ped_flight_end + gravity restored
    g_hook_ctrl_set_fly = 0;
    g_ped_vel[0] = g_ped_vel[1] = g_ped_vel[2] = 0.0f;
    g_yield_remaining = 1;
    pc_ironman_frame();
    T_CHECK(g_script_main != nullptr);
    g_script_main();

    T_GE(g_flight_end_calls, 1);
    T_EQ(g_last_flight_end_ent, reinterpret_cast<uint64_t>(&g_real_player));
    T_EQ(g_last_gravity, 1);

    // CRITICAL: comp6+0x218 pointer MUST be completely uncorrupted after full mid-air unequip!
    uint64_t ptr_final = 0;
    std::memcpy(&ptr_final, g_mock_comp6 + 0x218, 8);
    T_EQ(ptr_final, kCanaryComp6Ptr);
}

// ---------------------------------------------------------------------------
// Test 10: P1 Idle Animation Sync — stationary player (vel==0) still ticks
//          frame hook, player mirror, and re-asserts comp6+0x213 every frame
// ---------------------------------------------------------------------------
void test_idle_stationary_anim_sync_and_frame_tick() {
    reset_mock_world();
    reset_patch_sites();

    const uint64_t img = reinterpret_cast<uint64_t>(g_fake_image);
    pc_world_install(img);
    pc_ironman_install(img);
    patch_site_to_fn(kPcIronController, reinterpret_cast<const void*>(&mock_ctrl_stub), kPcSpare + 0x100u);
    patch_site_to_fn(kPcIronFrame, reinterpret_cast<const void*>(&mock_frame_stub), 0x0A000100u);

    const auto vis_sync = reinterpret_cast<MsFn<void, uint64_t>>(pc_ironman_call(kPcIronRenderMask));
    const uint64_t ped_view = pc_world_player(nullptr);

    const uint16_t kShadowOnly = 0x000Cu;
    std::memcpy(reinterpret_cast<void*>(ped_view + 0x98), &kShadowOnly, 2);
    vis_sync(ped_view);

    // Standing completely still: vel == 0, coords fixed, flight off, engine clears comp6+0x213 each tick
    g_ped_vel[0] = g_ped_vel[1] = g_ped_vel[2] = 0.0f;
    g_hook_ctrl_set_fly = 0;
    g_sim_engine_clears_comp6_each_tick = true;
    g_keep_anim_on_calls = 0;
    g_hook_frame_calls = 0;
    g_yield_remaining = 9; // 10 stationary ticks

    pc_ironman_frame();
    T_CHECK(g_script_main != nullptr);
    g_script_main();

    // Must keep ticking frame hook & re-asserting keep_anim every single stationary tick!
    T_EQ(g_hook_frame_calls, 10);
    T_GE(g_keep_anim_on_calls, 10);
    T_EQ(g_mock_comp6[kPedComp6AnimFlagOff], kPedComp6AnimKeepBit);
    T_EQ(g_mock_ped_flags[kPedFlagsKeepAnimOff], kPedFlagsKeepAnimBit);

    // Also verify pc_ironman_frame() alone re-asserts comp6+0x213 when stationary
    g_mock_comp6[kPedComp6AnimFlagOff] = 0;
    pc_ironman_frame();
    T_EQ(g_mock_comp6[kPedComp6AnimFlagOff], kPedComp6AnimKeepBit);
}

// ---------------------------------------------------------------------------
// Test 11: P2 Attached Props (Sunglasses/Hats/Sub-entities) Hide & Restore
// ---------------------------------------------------------------------------
namespace prop_test {
FakeRealEntity g_glasses{};
FakeRealEntity g_hat{};
FakeRealEntity g_badge{};
FakeRealEntity g_watch{};
FakeRealEntity g_sub_a{};
FakeRealEntity g_sub_b{};

FakeAttachExt g_ext_player{};
FakeAttachExt g_ext_glasses{};
FakeAttachExt g_ext_hat{};
FakeAttachExt g_ext_badge{};
FakeAttachExt g_ext_npc{};
FakeAttachExt g_ext_veh{};
FakeAttachExt g_ext_watch{};

FakeSubEntComp g_sub_player{};
uint64_t g_sub_list_a[2] = {};
uint64_t g_sub_list_b[2] = {};

constexpr uint32_t kGlassesId = 5001;
constexpr uint32_t kHatId     = 5002;
constexpr uint32_t kBadgeId   = 5003;
constexpr uint32_t kWatchId   = 5004;
constexpr uint32_t kSubAId    = 5005;
constexpr uint32_t kSubBId    = 5006;

uint64_t mock_get_attach(uint32_t eid) {
    switch (eid) {
    case kPlayerEnt:  return reinterpret_cast<uint64_t>(&g_ext_player);
    case kGlassesId:  return reinterpret_cast<uint64_t>(&g_ext_glasses);
    case kHatId:      return reinterpret_cast<uint64_t>(&g_ext_hat);
    case kBadgeId:    return reinterpret_cast<uint64_t>(&g_ext_badge);
    case kNpcPedEnt:  return reinterpret_cast<uint64_t>(&g_ext_npc);
    case kVehicleEnt: return reinterpret_cast<uint64_t>(&g_ext_veh);
    case kWatchId:    return reinterpret_cast<uint64_t>(&g_ext_watch);
    default:          return 0;
    }
}
uint64_t mock_get_subents(uint32_t eid) {
    return eid == kPlayerEnt ? reinterpret_cast<uint64_t>(&g_sub_player) : 0;
}
} // namespace prop_test

void test_attached_props_hide_and_restore() {
    using namespace prop_test;
    reset_mock_world();
    reset_patch_sites();

    std::memset(&g_glasses, 0, sizeof(g_glasses));
    g_glasses.entity_type = 4; g_glasses.render_mask = 0x0FFFu; g_glasses.entity_id = kGlassesId;
    std::memset(&g_hat, 0, sizeof(g_hat));
    g_hat.entity_type = 4; g_hat.render_mask = 0x03FFu; g_hat.entity_id = kHatId;
    std::memset(&g_badge, 0, sizeof(g_badge));
    g_badge.entity_type = 4; g_badge.render_mask = 0x01FFu; g_badge.entity_id = kBadgeId;
    std::memset(&g_watch, 0, sizeof(g_watch));
    g_watch.entity_type = 4; g_watch.render_mask = 0x07FFu; g_watch.entity_id = kWatchId;
    std::memset(&g_sub_a, 0, sizeof(g_sub_a));
    g_sub_a.entity_type = 4; g_sub_a.render_mask = 0x05FFu; g_sub_a.entity_id = kSubAId;
    std::memset(&g_sub_b, 0, sizeof(g_sub_b));
    g_sub_b.entity_type = 4; g_sub_b.render_mask = 0x09FFu; g_sub_b.entity_id = kSubBId;

    std::memset(&g_ext_player, 0, sizeof(g_ext_player));
    std::memset(&g_ext_glasses, 0, sizeof(g_ext_glasses));
    std::memset(&g_ext_hat, 0, sizeof(g_ext_hat));
    std::memset(&g_ext_badge, 0, sizeof(g_ext_badge));
    std::memset(&g_ext_npc, 0, sizeof(g_ext_npc));
    std::memset(&g_ext_veh, 0, sizeof(g_ext_veh));
    std::memset(&g_ext_watch, 0, sizeof(g_ext_watch));

    // Attachment tree on player:
    //   player -> glasses -> hat -> npc_ped (SKIP!) -> vehicle (SKIP!)
    //                        `-> badge (depth 2 child of hat)
    g_ext_player.attach_child    = reinterpret_cast<uint64_t>(&g_glasses);
    g_ext_glasses.attach_sibling = reinterpret_cast<uint64_t>(&g_hat);
    g_ext_hat.attach_child       = reinterpret_cast<uint64_t>(&g_badge);
    g_ext_hat.attach_sibling     = reinterpret_cast<uint64_t>(&g_real_npc_ped);
    g_ext_npc.attach_sibling     = reinterpret_cast<uint64_t>(&g_real_vehicle);

    // Sub-entity arrays (0x55e800): Array A has g_sub_a, Array B has g_sub_b
    std::memset(&g_sub_player, 0, sizeof(g_sub_player));
    g_sub_list_a[0] = reinterpret_cast<uint64_t>(&g_sub_a);
    g_sub_list_b[0] = reinterpret_cast<uint64_t>(&g_sub_b);
    g_sub_player.count_a = 1;
    g_sub_player.list_a  = reinterpret_cast<uint64_t>(g_sub_list_a);
    g_sub_player.count_b = 1;
    g_sub_player.list_b  = reinterpret_cast<uint64_t>(g_sub_list_b);

    g_mock_get_attach = &mock_get_attach;
    g_mock_get_subents = &mock_get_subents;

    const uint64_t img = reinterpret_cast<uint64_t>(g_fake_image);
    pc_world_install(img);
    pc_ironman_install(img);
    patch_site_to_fn(kPcIronController, reinterpret_cast<const void*>(&mock_ctrl_stub), kPcSpare + 0x100u);

    const auto vis_sync = reinterpret_cast<MsFn<void, uint64_t>>(pc_ironman_call(kPcIronRenderMask));
    const uint64_t ped_view = pc_world_player(nullptr);

    // 1. Hide player ped -> all non-ped/non-vehicle attached props + sub-entities MUST hide!
    const uint16_t kShadowOnly = 0x000Cu;
    std::memcpy(reinterpret_cast<void*>(ped_view + 0x98), &kShadowOnly, 2);
    vis_sync(ped_view);

    T_EQ(g_real_player.render_mask, kShadowOnly);
    T_EQ(g_glasses.render_mask, kShadowOnly);
    T_EQ(g_hat.render_mask, kShadowOnly);
    T_EQ(g_badge.render_mask, kShadowOnly);
    T_EQ(g_sub_a.render_mask, kShadowOnly);
    T_EQ(g_sub_b.render_mask, kShadowOnly);
    // Attached ped & vehicle MUST NOT be masked!
    T_EQ(g_real_npc_ped.render_mask, uint16_t{0x0FFFu});
    T_EQ(g_real_vehicle.render_mask, uint16_t{0x0FFFu});
    T_GE(g_update_render_mask_calls, 6);

    // 2. Dynamically attach a new prop (watch) while suit is already on -> frame refresh hides it!
    g_ext_veh.attach_sibling = reinterpret_cast<uint64_t>(&g_watch);
    pc_ironman_frame();
    T_EQ(g_watch.render_mask, kShadowOnly);

    // 3. Detach hat (and its child badge) before unequip -> restore MUST NOT touch detached props,
    //    and MUST restore all still-attached props to their exact original masks!
    g_ext_glasses.attach_sibling = reinterpret_cast<uint64_t>(&g_real_npc_ped);
    g_hat.render_mask = 0xBEEFu; // sentinel to prove detached entity is not overwritten!

    const uint16_t kVisible = 0x0FFFu;
    std::memcpy(reinterpret_cast<void*>(ped_view + 0x98), &kVisible, 2);
    vis_sync(ped_view);

    T_EQ(g_real_player.render_mask, kVisible);
    T_EQ(g_glasses.render_mask, uint16_t{0x0FFFu});
    T_EQ(g_watch.render_mask, uint16_t{0x07FFu});
    T_EQ(g_sub_a.render_mask, uint16_t{0x05FFu});
    T_EQ(g_sub_b.render_mask, uint16_t{0x09FFu});
    T_EQ(g_hat.render_mask, uint16_t{0xBEEFu}); // detached prop untouched

    // 4. Equip again and trigger pc_ironman_forget() -> MUST cleanly restore ped, props, and keep_anim!
    std::memcpy(reinterpret_cast<void*>(ped_view + 0x98), &kShadowOnly, 2);
    vis_sync(ped_view);
    T_EQ(g_glasses.render_mask, kShadowOnly);
    T_EQ(g_mock_comp6[kPedComp6AnimFlagOff], kPedComp6AnimKeepBit);

    const Gone gone_all{reinterpret_cast<uint64_t>(&mock_ctrl_stub), 64};
    pc_ironman_forget(gone_all);
    T_EQ(g_real_player.render_mask, uint16_t{0x0FFFu});
    T_EQ(g_glasses.render_mask, uint16_t{0x0FFFu});
    T_EQ(g_watch.render_mask, uint16_t{0x07FFu});
    T_EQ(g_sub_a.render_mask, uint16_t{0x05FFu});
    T_EQ(g_sub_b.render_mask, uint16_t{0x09FFu});
    T_EQ(g_mock_comp6[kPedComp6AnimFlagOff], uint8_t{0});

    // 5. Cycle safety test: cyclic sibling chain MUST terminate cleanly without hanging or duplicating!
    g_ext_glasses.attach_sibling = reinterpret_cast<uint64_t>(&g_glasses); // self-cycle!
    uint64_t out[16] = {};
    const uint32_t n = world_collect_attached_props(
        reinterpret_cast<uint64_t>(&g_real_player), out, 16, &mock_get_attach, &mock_get_subents);
    T_EQ(n, 3u); // glasses + sub_a + sub_b (no infinite loop, no duplicates)
}

// ---------------------------------------------------------------------------
// Test 12: P1 Data-only 0xe959098 -> 0x721a90 Ped anim/LOD callback hook
//          re-asserts comp6+0x213 bit 0x04 right before orig runs (after
//          0x5cfd269 clears it via mask 0xeb07ffffffffffff) and leaves
//          non-matching peds & comp6+0x218 untouched.
// ---------------------------------------------------------------------------
void test_anim_lod_hook_reasserts_comp6_before_orig() {
    reset_mock_world();
    reset_patch_sites();

    // 1. Verify atomic .bss callback slot swap & restore safety
    constexpr uint64_t kFakeOrig = 0x0000000000721a90ull;
    constexpr uint64_t kFakeRep  = 0x0000000001234560ull;
    constexpr uint64_t kWrongExp = 0x0000000000721a98ull;
    uint64_t fake_slot = kFakeOrig;

    T_CHECK(!world_swap_fn_slot(reinterpret_cast<uint64_t>(&fake_slot), kWrongExp, kFakeRep));
    T_EQ(fake_slot, kFakeOrig);
    T_CHECK(world_swap_fn_slot(reinterpret_cast<uint64_t>(&fake_slot), kFakeOrig, kFakeRep));
    T_EQ(fake_slot, kFakeRep);
    T_CHECK(world_swap_fn_slot(reinterpret_cast<uint64_t>(&fake_slot), kFakeRep, kFakeOrig));
    T_EQ(fake_slot, kFakeOrig);

    // 2. Build fake PedLODNode (+0x40 -> holder -> CEntity*) for player & NPC
    struct alignas(16) FakeLodNode {
        uint8_t pad[kPedLodNodeHolderOff];
        uint64_t holder;
    };
    uint64_t player_holder = reinterpret_cast<uint64_t>(&g_real_player);
    uint64_t npc_holder    = reinterpret_cast<uint64_t>(&g_real_npc_ped);
    FakeLodNode player_node{};
    FakeLodNode npc_node{};
    player_node.holder = reinterpret_cast<uint64_t>(&player_holder);
    npc_node.holder    = reinterpret_cast<uint64_t>(&npc_holder);

    alignas(16) uint8_t npc_comp6[0x240];
    std::memset(npc_comp6, 0, sizeof(npc_comp6));

    auto get_comp6 = [&](uint32_t eid) -> uint64_t {
        if (eid == kPlayerEnt) return reinterpret_cast<uint64_t>(g_mock_comp6);
        if (eid == kNpcPedEnt) return reinterpret_cast<uint64_t>(npc_comp6);
        return 0;
    };

    WorldAnimLodHookState state{};
    state.target_entity = reinterpret_cast<uint64_t>(&g_real_player);

    // Simulate GTA VI 0x5cfd269 clearing comp6+0x20C..+0x213 with mask 0xeb07ffffffffffff
    // right BEFORE 0x721a90 runs!
    const uint64_t kEngineClearMask = 0xeb07ffffffffffffull;
    uint32_t seen_by_orig_210 = 0;
    int orig_calls = 0;
    bool orig_ret = true;
    auto mock_orig_721a90 = [&](uint64_t node) -> bool {
        orig_calls++;
        if (node == reinterpret_cast<uint64_t>(&player_node)) {
            std::memcpy(&seen_by_orig_210, g_mock_comp6 + 0x210, 4);
        }
        return orig_ret;
    };

    // Frame 1 (stationary / turning): script tick set bit 0x04, then 0x5cfd269 wiped it!
    g_mock_comp6[kPedComp6AnimFlagOff] = kPedComp6AnimKeepBit;
    uint64_t w20c = 0;
    std::memcpy(&w20c, g_mock_comp6 + 0x20C, 8);
    w20c &= kEngineClearMask;
    std::memcpy(g_mock_comp6 + 0x20C, &w20c, 8);
    T_EQ(g_mock_comp6[kPedComp6AnimFlagOff], uint8_t{0}); // proven wiped before 0x721a90!

    T_CHECK(world_ped_anim_lod_dispatch(&state, reinterpret_cast<uint64_t>(&player_node), get_comp6, mock_orig_721a90));
    // 0x721eb4 tests (comp6+0x210) & 0x06000000 -> MUST see bit 0x04000000 set!
    T_EQ(seen_by_orig_210 & 0x06000000u, 0x04000000u);
    T_EQ(state.hits, 1u);
    T_EQ(state.reasserted, 1u);
    T_EQ(state.last_prev, uint8_t{0});
    T_EQ(state.inflight, 0u);

    // Frame 2 (already set): hits increments, reasserted stays 1, last_prev has bit 0x04
    T_CHECK(world_ped_anim_lod_dispatch(&state, reinterpret_cast<uint64_t>(&player_node), get_comp6, mock_orig_721a90));
    T_EQ(state.hits, 2u);
    T_EQ(state.reasserted, 1u);
    T_EQ(state.last_prev, kPedComp6AnimKeepBit);

    // Non-matching NPC ped: orig still runs, return value propagated, NPC comp6 untouched!
    orig_ret = false;
    T_CHECK(!world_ped_anim_lod_dispatch(&state, reinterpret_cast<uint64_t>(&npc_node), get_comp6, mock_orig_721a90));
    T_EQ(npc_comp6[kPedComp6AnimFlagOff], uint8_t{0});
    T_EQ(state.hits, 2u);
    T_EQ(orig_calls, 3);

    // Invalid/null lod_node: safely bypassed to orig without crashing
    orig_ret = true;
    T_CHECK(world_ped_anim_lod_dispatch(&state, 0, get_comp6, mock_orig_721a90));
    T_EQ(state.hits, 2u);

    // Target cleared (suit unequipped): player comp6 NOT modified!
    state.target_entity = 0;
    g_mock_comp6[kPedComp6AnimFlagOff] = 0;
    T_CHECK(world_ped_anim_lod_dispatch(&state, reinterpret_cast<uint64_t>(&player_node), get_comp6, mock_orig_721a90));
    T_EQ(g_mock_comp6[kPedComp6AnimFlagOff], uint8_t{0});
    T_EQ(state.hits, 2u);

    // Canary pointer at comp6+0x218 MUST remain untouched!
    uint64_t ptr_after = 0;
    std::memcpy(&ptr_after, g_mock_comp6 + 0x218, 8);
    T_EQ(ptr_after, kCanaryComp6Ptr);

    // 3. Verify pc_ironman wires target on hide, clears on unhide, and uninstalls on forget
    const uint64_t img = reinterpret_cast<uint64_t>(g_fake_image);
    pc_world_install(img);
    pc_ironman_install(img);
    patch_site_to_fn(kPcIronController, reinterpret_cast<const void*>(&mock_ctrl_stub), kPcSpare + 0x100u);

    const auto vis_sync = reinterpret_cast<MsFn<void, uint64_t>>(pc_ironman_call(kPcIronRenderMask));
    const uint64_t ped_view = pc_world_player(nullptr);
    const uint16_t kShadowOnly = 0x000Cu;
    const uint16_t kVisible = 0x0FFFu;

    std::memcpy(reinterpret_cast<void*>(ped_view + 0x98), &kShadowOnly, 2);
    vis_sync(ped_view);
    T_EQ(g_keep_anim_target, reinterpret_cast<uint64_t>(&g_real_player));

    std::memcpy(reinterpret_cast<void*>(ped_view + 0x98), &kVisible, 2);
    vis_sync(ped_view);
    T_EQ(g_keep_anim_target, 0ull);

    std::memcpy(reinterpret_cast<void*>(ped_view + 0x98), &kShadowOnly, 2);
    vis_sync(ped_view);
    T_EQ(g_keep_anim_target, reinterpret_cast<uint64_t>(&g_real_player));

    const Gone gone_all{reinterpret_cast<uint64_t>(&mock_ctrl_stub), 64};
    pc_ironman_forget(gone_all);
    T_EQ(g_keep_anim_target, 0ull);
    T_GE(g_keep_anim_uninstall_calls, 1);
}

// ---------------------------------------------------------------------------
// Test 13: P1 Post-cull visibility bitset (0xdacea70 / 0xeab5c20) atomic mark
//          preserves neighboring nibbles & shadow bits and rejects bad bounds
// ---------------------------------------------------------------------------
void test_vis_bitset_mark_drawn_and_bounds() {
    struct alignas(16) FakeEntityPool {
        uint64_t base;
        uint32_t stride;
        uint32_t pad;
    };
    struct alignas(16) FakeVisEntry {
        uint64_t words;
        uint32_t dwords;
        uint32_t bits;
    };
    static_assert(sizeof(FakeVisEntry) == kVisTableEntrySize, "FakeVisEntry size");

    constexpr uint32_t kStride = 0x100u;
    constexpr uint32_t kPedPoolCap = 600u; // matches live PS5 CPed: 75 dwords = 2400 bits = 600 nibbles
    std::vector<uint8_t> ped_pool_mem(static_cast<size_t>(kPedPoolCap) * kStride, 0);
    std::vector<uint8_t> type1_pool_mem(16u * kStride, 0);
    std::vector<uint8_t> type14_pool_mem(16u * kStride, 0);

    FakeEntityPool pools[16]{};
    pools[1]  = {reinterpret_cast<uint64_t>(type1_pool_mem.data()), kStride, 0};
    pools[3]  = {reinterpret_cast<uint64_t>(ped_pool_mem.data()), kStride, 0};
    pools[14] = {reinterpret_cast<uint64_t>(type14_pool_mem.data()), kStride, 0};

    uint64_t pool_table[16]{};
    pool_table[1]  = reinterpret_cast<uint64_t>(&pools[1]);
    pool_table[3]  = reinterpret_cast<uint64_t>(&pools[3]);
    pool_table[14] = reinterpret_cast<uint64_t>(&pools[14]);

    uint32_t ped_words[75]{};
    uint32_t type1_words[2]{};
    uint32_t type14_words[2]{};

    FakeVisEntry vis_table[16]{};
    vis_table[1]  = {reinterpret_cast<uint64_t>(type1_words), 2u, 64u};
    vis_table[3]  = {reinterpret_cast<uint64_t>(ped_words), 75u, 2400u};
    vis_table[14] = {reinterpret_cast<uint64_t>(type14_words), 2u, 64u};
    // Live PS5 type 15 @ 0xdaceb60 is a DIFFERENT global (ptr=0x1) -> MUST be rejected!
    vis_table[15] = {1ull, 999u, 999u};

    const uint64_t pool_va = reinterpret_cast<uint64_t>(pool_table);
    const uint64_t vis_va  = reinterpret_cast<uint64_t>(vis_table);

    auto ent_at = [](std::vector<uint8_t>& mem, uint32_t idx, uint8_t etype) -> uint64_t {
        uint8_t* p = mem.data() + static_cast<size_t>(idx) * kStride;
        p[kEntityTypeOff] = etype;
        return reinterpret_cast<uint64_t>(p);
    };

    // Seed neighbor nibbles in word 0 & word 1 & word 74 to prove zero collateral damage
    ped_words[0]  = 0xFEDCBA20u; // idx 0 = 0x0, idx 1 = 0x2 (shadow-only), idx 7 = 0xF
    ped_words[1]  = 0x12345674u; // idx 8 = 0x4, idx 15 = 0x1
    ped_words[74] = 0x06543210u; // idx 599 = 0x0 (top nibble of last dword)

    uint8_t prev = 0xFF;
    // idx 0: 0x0 -> 0x9, neighbors untouched
    T_CHECK(world_entity_mark_vis_drawn(ent_at(ped_pool_mem, 0, 3), pool_va, vis_va, &prev));
    T_EQ(prev, uint8_t{0x0});
    T_EQ(ped_words[0], 0xFEDCBA29u);

    // idx 1: 0x2 (shadow pass bit 1) -> 0xB (0x2 | 0x9)
    T_CHECK(world_entity_mark_vis_drawn(ent_at(ped_pool_mem, 1, 3), pool_va, vis_va, &prev));
    T_EQ(prev, uint8_t{0x2});
    T_EQ(ped_words[0], 0xFEDCBAB9u);

    // idx 7: 0xF -> 0xF
    T_CHECK(world_entity_mark_vis_drawn(ent_at(ped_pool_mem, 7, 3), pool_va, vis_va, &prev));
    T_EQ(prev, uint8_t{0xF});
    T_EQ(ped_words[0], 0xFEDCBAB9u);

    // idx 8: 0x4 -> 0xD, idx 15: 0x1 -> 0x9
    T_CHECK(world_entity_mark_vis_drawn(ent_at(ped_pool_mem, 8, 3), pool_va, vis_va, &prev));
    T_EQ(prev, uint8_t{0x4});
    T_CHECK(world_entity_mark_vis_drawn(ent_at(ped_pool_mem, 15, 3), pool_va, vis_va, &prev));
    T_EQ(prev, uint8_t{0x1});
    T_EQ(ped_words[1], 0x9234567Du);

    // idx 599 (last valid CPed slot: bit_off = 2396, bit_off+3 = 2399 < 2400)
    T_CHECK(world_entity_mark_vis_drawn(ent_at(ped_pool_mem, 599, 3), pool_va, vis_va, &prev));
    T_EQ(prev, uint8_t{0x0});
    T_EQ(ped_words[74], 0x96543210u);

    // Min/max valid entity types (1 and 14)
    T_CHECK(world_entity_mark_vis_drawn(ent_at(type1_pool_mem, 3, 1), pool_va, vis_va, &prev));
    T_EQ(prev, uint8_t{0x0});
    T_EQ(type1_words[0], 0x00009000u);
    T_CHECK(world_entity_mark_vis_drawn(ent_at(type14_pool_mem, 9, 14), pool_va, vis_va, &prev));
    T_EQ(prev, uint8_t{0x0});
    T_EQ(type14_words[1], 0x00000090u);

    // Strict rejection cases: bad types (0, 15, 255), unaligned ptr, before base, OOB bits/dwords, small stride, null tables
    T_CHECK(!world_entity_mark_vis_drawn(ent_at(ped_pool_mem, 2, 0), pool_va, vis_va, &prev));
    T_CHECK(!world_entity_mark_vis_drawn(ent_at(ped_pool_mem, 2, 15), pool_va, vis_va, &prev));
    T_CHECK(!world_entity_mark_vis_drawn(ent_at(ped_pool_mem, 2, 255), pool_va, vis_va, &prev));
    // Unaligned entity inside pool (offset +0x10)
    uint8_t* unaligned = ped_pool_mem.data() + 2 * kStride + 0x10;
    unaligned[kEntityTypeOff] = 3;
    T_CHECK(!world_entity_mark_vis_drawn(reinterpret_cast<uint64_t>(unaligned), pool_va, vis_va, &prev));
    // Entity address below pool_base
    FakeRealEntity outside{};
    outside.entity_type = 3;
    pools[3].base = reinterpret_cast<uint64_t>(&outside) + kStride;
    T_CHECK(!world_entity_mark_vis_drawn(reinterpret_cast<uint64_t>(&outside), pool_va, vis_va, &prev));
    pools[3].base = reinterpret_cast<uint64_t>(ped_pool_mem.data());
    // OOB via bits limit (set bits = 4 -> idx 1 has bit_off+3 == 7 >= 4)
    vis_table[3].bits = 4u;
    T_CHECK(!world_entity_mark_vis_drawn(ent_at(ped_pool_mem, 1, 3), pool_va, vis_va, &prev));
    vis_table[3].bits = 2400u;
    // OOB via dwords limit
    vis_table[3].dwords = 1u;
    T_CHECK(!world_entity_mark_vis_drawn(ent_at(ped_pool_mem, 8, 3), pool_va, vis_va, &prev));
    vis_table[3].dwords = 75u;
    // Stride too small
    pools[3].stride = 0x40u;
    T_CHECK(!world_entity_mark_vis_drawn(ent_at(ped_pool_mem, 0, 3), pool_va, vis_va, &prev));
    pools[3].stride = kStride;
    // Null inputs
    T_CHECK(!world_entity_mark_vis_drawn(0, pool_va, vis_va, &prev));
    T_CHECK(!world_entity_mark_vis_drawn(ent_at(ped_pool_mem, 0, 3), 0, vis_va, &prev));
    T_CHECK(!world_entity_mark_vis_drawn(ent_at(ped_pool_mem, 0, 3), pool_va, 0, &prev));
}

// ---------------------------------------------------------------------------
// Test 14: P1 anim_lod_comp resolution (live slot 17, 0x1E/dead skipping) &
//          exact field forcing without clobbering adjacent bytes
// ---------------------------------------------------------------------------
void test_anim_lod_comp_resolve_and_force() {
    alignas(16) uint8_t container[0x60]{};
    alignas(16) uint8_t lod_table[0x1A0]{};
    alignas(16) uint8_t dead_comp[0x140]{};
    alignas(16) uint8_t live_comp[0x140]{};

    std::memset(lod_table + kAnimLodSlotMapOff, kAnimLodCompNone, (kAnimLodSlotMax + 1) * kAnimLodSlotStride);
    uint64_t lod_table_va = reinterpret_cast<uint64_t>(lod_table);
    std::memcpy(container + kAnimLodTableOff, &lod_table_va, 8);

    // Dead comp at idx 2 has +0x12 bit 0x04 set; live comp at idx 5 is active
    dead_comp[kAnimLodCompFlags12Off] = kAnimLodCompDeadBit;
    const uint64_t dead_va = reinterpret_cast<uint64_t>(dead_comp);
    const uint64_t live_va = reinterpret_cast<uint64_t>(live_comp);
    std::memcpy(lod_table + kAnimLodCompListOff + 2u * 8u, &dead_va, 8);
    std::memcpy(lod_table + kAnimLodCompListOff + 5u * 8u, &live_va, 8);

    // Live PS5 slot = 17: k=0 is 0x1E (empty), k=1 is idx 1 (null ptr), k=2 is idx 2 (dead), k=3 is idx 5 (live!)
    const uint64_t slot17_off = kAnimLodSlotMapOff + 17u * kAnimLodSlotStride;
    lod_table[slot17_off + 0] = kAnimLodCompNone;
    lod_table[slot17_off + 1] = 1;
    lod_table[slot17_off + 2] = 2;
    lod_table[slot17_off + 3] = 5;

    // Also populate boundary slot 21 (k=5 -> idx 5) and slot 0 (all 0x1E)
    const uint64_t slot21_off = kAnimLodSlotMapOff + 21u * kAnimLodSlotStride;
    lod_table[slot21_off + 5] = 5;

    auto get_anim_part = [&](uint32_t eid) -> uint64_t {
        return eid == kPlayerEnt ? reinterpret_cast<uint64_t>(container) : 0;
    };

    uint8_t slot_byte = 17;
    const uint64_t slot_va = reinterpret_cast<uint64_t>(&slot_byte);

    T_EQ(world_ped_resolve_anim_lod_comp(kPlayerEnt, get_anim_part, slot_va), live_va);

    slot_byte = 21;
    T_EQ(world_ped_resolve_anim_lod_comp(kPlayerEnt, get_anim_part, slot_va), live_va);

    slot_byte = 0; // all 0x1E -> 0
    T_EQ(world_ped_resolve_anim_lod_comp(kPlayerEnt, get_anim_part, slot_va), 0ull);

    slot_byte = 22; // out-of-range (> kAnimLodSlotMax = 21) -> rejected
    T_EQ(world_ped_resolve_anim_lod_comp(kPlayerEnt, get_anim_part, slot_va), 0ull);

    slot_byte = 255;
    T_EQ(world_ped_resolve_anim_lod_comp(kPlayerEnt, get_anim_part, slot_va), 0ull);

    slot_byte = 17;
    T_EQ(world_ped_resolve_anim_lod_comp(kNobody, get_anim_part, slot_va), 0ull);
    T_EQ(world_ped_resolve_anim_lod_comp(kNpcPedEnt, get_anim_part, slot_va), 0ull);

    // Fill live_comp with canary pattern 0xA5, then set specific fields to verify exact writes & preservation
    std::memset(live_comp, 0xA5, sizeof(live_comp));
    live_comp[kAnimLodTargetOff] = 0x07;
    const uint32_t nonzero_blend = 0x3F800000u;
    std::memcpy(live_comp + kAnimLodBlendOff, &nonzero_blend, 4);
    live_comp[kAnimLodStateOff] = 0x03;
    live_comp[kAnimLodPendingVisOff] = 0x10;
    live_comp[kAnimLodActiveVisOff] = 0x20;
    live_comp[kAnimLodSkipCountOff] = 0x04; // read-only telemetry, MUST NOT be overwritten
    live_comp[kAnimLodFlagsOff] = 0x05;

    uint8_t pe2 = 0, pe8 = 0, pf119 = 0, pcd116 = 0;
    T_CHECK(world_ped_force_anim_lod_comp(live_va, &pe2, &pe8, &pf119, &pcd116));
    T_EQ(pe2, uint8_t{0x10});
    T_EQ(pe8, uint8_t{0x20});
    T_EQ(pf119, uint8_t{0x05});
    T_EQ(pcd116, uint8_t{0x04});

    // Verified mutated fields
    T_EQ(live_comp[kAnimLodTargetOff], uint8_t{0});
    uint32_t blend_after = 1;
    std::memcpy(&blend_after, live_comp + kAnimLodBlendOff, 4);
    T_EQ(blend_after, 0u);
    T_EQ(live_comp[kAnimLodStateOff], uint8_t{0});
    T_EQ(live_comp[kAnimLodPendingVisOff], uint8_t{0x1B});
    T_EQ(live_comp[kAnimLodActiveVisOff], uint8_t{0x2B});
    T_EQ(live_comp[kAnimLodFlagsOff], uint8_t{0x45});
    // Read-only skip countdown and all adjacent canary bytes MUST remain untouched!
    T_EQ(live_comp[kAnimLodSkipCountOff], uint8_t{0x04});
    const uint64_t canary_offs[] = {
        0x99, 0x9B, 0x9F, 0xA4, 0xA5, 0xA7, 0xE1, 0xE3, 0xE7, 0xE9, 0x115, 0x117, 0x118, 0x11A
    };
    for (uint64_t off : canary_offs) T_EQ(live_comp[off], uint8_t{0xA5});

    T_CHECK(!world_ped_force_anim_lod_comp(0));
}

// ---------------------------------------------------------------------------
// Test 15: P1 Full cb[0] (0xe959088 -> 0x54c230) dispatch pipeline:
//          simulates 0x6a129c0 zeroing 0xdacea70 + 0x5cfd269 wiping comp6+0x213
//          every frame, verifying 0x54c230 copies 0xdacea70 into lod_node+0xc8,
//          0x721a90 sees comp6+0x213, and 0x714420 sees anim_lod_comp+0xe8.
// ---------------------------------------------------------------------------
void test_cb0_anim_lod_hook_full_vis_comp6_lod_pipeline() {
    reset_mock_world();

    struct alignas(16) FakeEntityPool {
        uint64_t base;
        uint32_t stride;
        uint32_t pad;
    };
    struct alignas(16) FakeVisEntry {
        uint64_t words;
        uint32_t dwords;
        uint32_t bits;
    };
    struct alignas(16) FakeLodNode {
        uint8_t pad0[kPedLodNodeHolderOff];
        uint64_t holder;
        uint8_t pad48[0x80];
        uint8_t vis_byte_c8; // written by 0x54c230 @ 0x54c709 from 0xdacea70 & 0x7
        uint8_t tail[0x17];
    };
    static_assert(offsetof(FakeLodNode, vis_byte_c8) == 0xC8, "FakeLodNode +0xC8");

    // Put player at pool_idx 2 and NPC at pool_idx 5 in a contiguous fake CPed pool
    FakeRealEntity ped_pool[8]{};
    ped_pool[2].entity_type = 3;
    ped_pool[2].entity_id   = kPlayerEnt;
    ped_pool[5].entity_type = 3;
    ped_pool[5].entity_id   = kNpcPedEnt;

    FakeEntityPool pools[16]{};
    pools[3] = {reinterpret_cast<uint64_t>(ped_pool), static_cast<uint32_t>(sizeof(FakeRealEntity)), 0};
    uint64_t pool_table[16]{};
    pool_table[3] = reinterpret_cast<uint64_t>(&pools[3]);

    uint32_t vis_words[4]{};
    FakeVisEntry vis_table[16]{};
    vis_table[3] = {reinterpret_cast<uint64_t>(vis_words), 4u, 128u};

    alignas(16) uint8_t npc_comp6[0x240]{};
    alignas(16) uint8_t player_container[0x40]{};
    alignas(16) uint8_t npc_container[0x40]{};
    alignas(16) uint8_t player_lod_table[0x1A0]{};
    alignas(16) uint8_t npc_lod_table[0x1A0]{};
    alignas(16) uint8_t player_lod_comp[0x140]{};
    alignas(16) uint8_t npc_lod_comp[0x140]{};

    std::memset(player_lod_table + kAnimLodSlotMapOff, kAnimLodCompNone, (kAnimLodSlotMax + 1) * kAnimLodSlotStride);
    std::memset(npc_lod_table + kAnimLodSlotMapOff, kAnimLodCompNone, (kAnimLodSlotMax + 1) * kAnimLodSlotStride);
    uint64_t p_tbl_va = reinterpret_cast<uint64_t>(player_lod_table);
    uint64_t n_tbl_va = reinterpret_cast<uint64_t>(npc_lod_table);
    std::memcpy(player_container + kAnimLodTableOff, &p_tbl_va, 8);
    std::memcpy(npc_container + kAnimLodTableOff, &n_tbl_va, 8);
    uint64_t p_comp_va = reinterpret_cast<uint64_t>(player_lod_comp);
    uint64_t n_comp_va = reinterpret_cast<uint64_t>(npc_lod_comp);
    std::memcpy(player_lod_table + kAnimLodCompListOff + 0, &p_comp_va, 8);
    std::memcpy(npc_lod_table + kAnimLodCompListOff + 0, &n_comp_va, 8);
    uint8_t slot_byte = 17;
    player_lod_table[kAnimLodSlotMapOff + 17u * kAnimLodSlotStride] = 0;
    npc_lod_table[kAnimLodSlotMapOff + 17u * kAnimLodSlotStride] = 0;

    uint64_t player_holder = reinterpret_cast<uint64_t>(&ped_pool[2]);
    uint64_t npc_holder    = reinterpret_cast<uint64_t>(&ped_pool[5]);
    FakeLodNode player_node{};
    FakeLodNode npc_node{};
    player_node.holder = reinterpret_cast<uint64_t>(&player_holder);
    npc_node.holder    = reinterpret_cast<uint64_t>(&npc_holder);

    auto get_comp6 = [&](uint32_t eid) -> uint64_t {
        if (eid == kPlayerEnt) return reinterpret_cast<uint64_t>(g_mock_comp6);
        if (eid == kNpcPedEnt) return reinterpret_cast<uint64_t>(npc_comp6);
        return 0;
    };
    auto get_anim_part = [&](uint32_t eid) -> uint64_t {
        if (eid == kPlayerEnt) return reinterpret_cast<uint64_t>(player_container);
        if (eid == kNpcPedEnt) return reinterpret_cast<uint64_t>(npc_container);
        return 0;
    };

    // Mock 0x54c230: copies entity's 0xdacea70 nibble & 0x7 into lod_node+0xC8 (exact 0x54c6d5..0x54c709 behavior!)
    auto mock_orig_54c230 = [&](uint64_t node_va) -> bool {
        auto* const n = reinterpret_cast<FakeLodNode*>(node_va);
        const uint64_t ent = *reinterpret_cast<const uint64_t*>(n->holder);
        const uint32_t idx = static_cast<uint32_t>((ent - reinterpret_cast<uint64_t>(ped_pool)) / sizeof(FakeRealEntity));
        const uint32_t nib = (vis_words[idx >> 3] >> ((idx & 7u) * 4u)) & 0xFu;
        n->vis_byte_c8 = static_cast<uint8_t>(nib & 0x7u);
        return true;
    };

    WorldAnimLodHookState state{};
    state.target_entity = reinterpret_cast<uint64_t>(&ped_pool[2]);

    const uint64_t pool_va = reinterpret_cast<uint64_t>(pool_table);
    const uint64_t vis_va  = reinterpret_cast<uint64_t>(vis_table);
    const uint64_t slot_va = reinterpret_cast<uint64_t>(&slot_byte);

    // Frame 1 (shade / indoors): 0x6a129c0 zeroed vis_words, 0x5cfd269 wiped comp6+0x213, anim_lod_comp cleared
    std::memset(vis_words, 0, sizeof(vis_words));
    g_mock_comp6[kPedComp6AnimFlagOff] = 0;
    player_lod_comp[kAnimLodTargetOff] = 2;
    player_lod_comp[kAnimLodPendingVisOff] = 0;
    player_lod_comp[kAnimLodActiveVisOff] = 0;
    player_lod_comp[kAnimLodSkipCountOff] = 3;
    player_lod_comp[kAnimLodFlagsOff] = 0;

    T_CHECK(world_ped_anim_lod_dispatch(&state, reinterpret_cast<uint64_t>(&player_node),
                                        get_comp6, get_anim_part, pool_va, vis_va, slot_va, mock_orig_54c230));
    // 0x54c230 MUST see bit 0 set in 0xdacea70 -> lod_node+0xC8 == 0x1!
    T_EQ(player_node.vis_byte_c8, uint8_t{0x1});
    T_EQ((vis_words[0] >> 8) & 0xFu, 0x9u);
    T_EQ(g_mock_comp6[kPedComp6AnimFlagOff], kPedComp6AnimKeepBit);
    T_EQ(player_lod_comp[kAnimLodTargetOff], uint8_t{0});
    T_EQ(player_lod_comp[kAnimLodPendingVisOff], kAnimLodVisBits);
    T_EQ(player_lod_comp[kAnimLodActiveVisOff], kAnimLodVisBits);
    T_EQ(player_lod_comp[kAnimLodFlagsOff], kAnimLodForceFullBit);
    T_EQ(state.hits, 1u);
    T_EQ(state.reasserted, 1u);
    T_EQ(state.vis_reasserted, 1u);
    T_EQ(state.vis_last_prev, uint8_t{0x0});
    T_EQ(state.lod_comp, p_comp_va);
    T_EQ(state.lod_cd116_prev, uint8_t{3});

    // Frame 2 (sunlight): 0x546140 set shadow pass bit 1 (0x2) on player; cb[0] ORs 0x9 -> 0xB, lod_node+0xC8 == 0x3!
    std::memset(vis_words, 0, sizeof(vis_words));
    vis_words[0] = (0x2u << 8);
    T_CHECK(world_ped_anim_lod_dispatch(&state, reinterpret_cast<uint64_t>(&player_node),
                                        get_comp6, get_anim_part, pool_va, vis_va, slot_va, mock_orig_54c230));
    T_EQ(player_node.vis_byte_c8, uint8_t{0x3});
    T_EQ((vis_words[0] >> 8) & 0xFu, 0xBu);
    T_EQ(state.hits, 2u);
    T_EQ(state.vis_reasserted, 2u);
    T_EQ(state.vis_last_prev, uint8_t{0x2});

    // Frame 3 (already marked drawn): vis_reasserted does NOT increment
    T_CHECK(world_ped_anim_lod_dispatch(&state, reinterpret_cast<uint64_t>(&player_node),
                                        get_comp6, get_anim_part, pool_va, vis_va, slot_va, mock_orig_54c230));
    T_EQ(state.hits, 3u);
    T_EQ(state.vis_reasserted, 2u);
    T_EQ(state.vis_last_prev, uint8_t{0xB});

    // NPC in the same pool: MUST remain completely untouched!
    T_CHECK(world_ped_anim_lod_dispatch(&state, reinterpret_cast<uint64_t>(&npc_node),
                                        get_comp6, get_anim_part, pool_va, vis_va, slot_va, mock_orig_54c230));
    T_EQ(npc_node.vis_byte_c8, uint8_t{0});
    T_EQ((vis_words[0] >> 20) & 0xFu, 0x0u);
    T_EQ(npc_comp6[kPedComp6AnimFlagOff], uint8_t{0});
    T_EQ(npc_lod_comp[kAnimLodActiveVisOff], uint8_t{0});
    T_EQ(state.hits, 3u);

    // Unequip (target = 0): player MUST NOT be mutated anymore
    state.target_entity = 0;
    std::memset(vis_words, 0, sizeof(vis_words));
    g_mock_comp6[kPedComp6AnimFlagOff] = 0;
    player_lod_comp[kAnimLodActiveVisOff] = 0;
    T_CHECK(world_ped_anim_lod_dispatch(&state, reinterpret_cast<uint64_t>(&player_node),
                                        get_comp6, get_anim_part, pool_va, vis_va, slot_va, mock_orig_54c230));
    T_EQ(player_node.vis_byte_c8, uint8_t{0});
    T_EQ(g_mock_comp6[kPedComp6AnimFlagOff], uint8_t{0});
    T_EQ(player_lod_comp[kAnimLodActiveVisOff], uint8_t{0});
    T_EQ(state.inflight, 0u);

    // Canary pointer at comp6+0x218 MUST remain untouched!
    uint64_t ptr_after = 0;
    std::memcpy(&ptr_after, g_mock_comp6 + 0x218, 8);
    T_EQ(ptr_after, kCanaryComp6Ptr);
}

// ---------------------------------------------------------------------------
// Test 16: P1 VIS[83] (0xcd1fde0 -> 0x6546f50) post-clear TaskNode hook
//          closes the zero-gap frame arc between 0x6a129c0 and MAIN[59] cb[0]
// ---------------------------------------------------------------------------
void test_vis_clear_task_hook_zero_gap_frame_circle() {
    reset_mock_world();

    struct alignas(16) FakeEntityPool {
        uint64_t base;
        uint32_t stride;
        uint32_t pad;
    };
    struct alignas(16) FakeVisEntry {
        uint64_t words;
        uint32_t dwords;
        uint32_t bits;
    };
    struct alignas(16) FakeTaskNode {
        uint8_t  pad0[kTaskNodeFnOff];
        uint64_t fn_ptr;
        uint8_t  pad58[kTaskNodeHashOff - (kTaskNodeFnOff + 8)];
        uint32_t task_hash;
        uint8_t  tail[0x20];
    };
    static_assert(offsetof(FakeTaskNode, fn_ptr) == kTaskNodeFnOff &&
                  offsetof(FakeTaskNode, task_hash) == kTaskNodeHashOff, "FakeTaskNode layout");

    struct alignas(16) FakeVisGraph {
        uint8_t  pad0[kTaskGraphCountOff];
        uint32_t count;
        uint64_t nodes;
        uint8_t  pad48[kVisGraphClearTaskIdxOff - (kTaskGraphNodesOff + 8)];
        uint32_t clear_idx;
        uint8_t  tail[0x14];
    };
    static_assert(offsetof(FakeVisGraph, count) == kTaskGraphCountOff &&
                  offsetof(FakeVisGraph, nodes) == kTaskGraphNodesOff &&
                  offsetof(FakeVisGraph, clear_idx) == kVisGraphClearTaskIdxOff, "FakeVisGraph layout");

    constexpr uint64_t kFakeOrig6546f50 = 0x0000000006546f50ull;
    constexpr uint64_t kFakeHookFn      = 0x0000000001234580ull;

    FakeTaskNode clear_node{};
    clear_node.fn_ptr    = kFakeOrig6546f50;
    clear_node.task_hash = kVisClearTaskHash;

    uint64_t node_ptrs[107]{};
    node_ptrs[83] = reinterpret_cast<uint64_t>(&clear_node);

    FakeVisGraph vis_graph{};
    vis_graph.count     = 107u;
    vis_graph.nodes     = reinterpret_cast<uint64_t>(node_ptrs);
    vis_graph.clear_idx = 83u;

    uint64_t vis_graph_global = reinterpret_cast<uint64_t>(&vis_graph);
    const uint64_t global_va  = reinterpret_cast<uint64_t>(&vis_graph_global);

    // 1. Verify strict resolution, CAS install, alt_fn recognition, and rejection of bad hashes/bounds
    const uint64_t slot = world_resolve_vis_clear_fn_slot(global_va, kFakeOrig6546f50, kFakeHookFn);
    T_EQ(slot, reinterpret_cast<uint64_t>(&clear_node.fn_ptr));
    T_CHECK(world_swap_fn_slot(slot, kFakeOrig6546f50, kFakeHookFn));
    T_EQ(clear_node.fn_ptr, kFakeHookFn);
    T_EQ(world_resolve_vis_clear_fn_slot(global_va, kFakeOrig6546f50, kFakeHookFn), slot);
    T_CHECK(world_swap_fn_slot(slot, kFakeHookFn, kFakeOrig6546f50));
    T_EQ(clear_node.fn_ptr, kFakeOrig6546f50);

    // Wrong hash rejected
    clear_node.task_hash = 0xDEADBEEFu;
    T_EQ(world_resolve_vis_clear_fn_slot(global_va, kFakeOrig6546f50, kFakeHookFn), 0ull);
    clear_node.task_hash = kVisClearTaskHash;

    // Wrong fn ptr rejected
    clear_node.fn_ptr = 0x0000000006540000ull;
    T_EQ(world_resolve_vis_clear_fn_slot(global_va, kFakeOrig6546f50, kFakeHookFn), 0ull);
    clear_node.fn_ptr = kFakeOrig6546f50;

    // OOB index & null graph global rejected
    vis_graph.clear_idx = 107u;
    T_EQ(world_resolve_vis_clear_fn_slot(global_va, kFakeOrig6546f50, kFakeHookFn), 0ull);
    vis_graph.clear_idx = 83u;
    vis_graph_global = 0;
    T_EQ(world_resolve_vis_clear_fn_slot(global_va, kFakeOrig6546f50, kFakeHookFn), 0ull);
    vis_graph_global = reinterpret_cast<uint64_t>(&vis_graph);

    // 2. Simulate full 360-degree frame circle:
    //    VIS[83] (0x6546f50 -> 0x6a129c0 zeros 0xdacea70) -> post-hook immediately ORs 0x9
    //    -> async 0x546140 ORs shadow bit 0x2 -> VIS[84.5] / MAIN[56..57] see bit 0 == 1!
    FakeRealEntity ped_pool[8]{};
    ped_pool[3].entity_type = 3;
    ped_pool[3].entity_id   = kPlayerEnt;

    FakeEntityPool pools[16]{};
    pools[3] = {reinterpret_cast<uint64_t>(ped_pool), static_cast<uint32_t>(sizeof(FakeRealEntity)), 0};
    uint64_t pool_table[16]{};
    pool_table[3] = reinterpret_cast<uint64_t>(&pools[3]);

    uint32_t vis_words[4]{};
    vis_words[0] = 0xFFFFFFFFu;
    FakeVisEntry vis_table[16]{};
    vis_table[3] = {reinterpret_cast<uint64_t>(vis_words), 4u, 128u};

    alignas(16) uint8_t container[0x40]{};
    alignas(16) uint8_t lod_table[0x1A0]{};
    alignas(16) uint8_t lod_comp[0x140]{};
    std::memset(lod_table + kAnimLodSlotMapOff, kAnimLodCompNone, (kAnimLodSlotMax + 1) * kAnimLodSlotStride);
    uint64_t tbl_va = reinterpret_cast<uint64_t>(lod_table);
    uint64_t cmp_va = reinterpret_cast<uint64_t>(lod_comp);
    std::memcpy(container + kAnimLodTableOff, &tbl_va, 8);
    std::memcpy(lod_table + kAnimLodCompListOff, &cmp_va, 8);
    uint8_t slot_byte = 17;
    lod_table[kAnimLodSlotMapOff + 17u * kAnimLodSlotStride] = 0;

    auto get_anim_part = [&](uint32_t eid) -> uint64_t {
        return eid == kPlayerEnt ? reinterpret_cast<uint64_t>(container) : 0;
    };

    uint64_t seen_ctx = 0;
    auto mock_orig_6546f50 = [&](uint64_t ctx) -> bool {
        seen_ctx = ctx;
        // Exact behavior of 0x6a129c0 inside 0x6546f50: zeroes entire 0xdacea70 table!
        std::memset(vis_words, 0, sizeof(vis_words));
        lod_comp[kAnimLodActiveVisOff] = 0;
        return true;
    };

    WorldAnimLodHookState state{};
    state.target_entity = reinterpret_cast<uint64_t>(&ped_pool[3]);
    const uint64_t pool_va = reinterpret_cast<uint64_t>(pool_table);
    const uint64_t vis_va  = reinterpret_cast<uint64_t>(vis_table);
    const uint64_t slot_va = reinterpret_cast<uint64_t>(&slot_byte);

    T_CHECK(world_vis_clear_post_dispatch(&state, 0x12345678ull, get_anim_part, pool_va, vis_va, slot_va, mock_orig_6546f50));
    T_EQ(seen_ctx, 0x12345678ull);
    // Immediately upon VIS[83] return (before VIS[84.5] / MAIN[00..58]): player nibble MUST be 0x9!
    T_EQ((vis_words[0] >> 12) & 0xFu, 0x9u);
    // Other slots in 0xdacea70 stay cleanly zeroed by 0x6a129c0!
    T_EQ(vis_words[0] & 0xFFFF0FFFu, 0u);
    T_EQ(lod_comp[kAnimLodActiveVisOff], kAnimLodVisBits);
    T_EQ(lod_comp[kAnimLodFlagsOff], kAnimLodForceFullBit);
    T_EQ(state.vis_clear_hits, 1u);
    T_EQ(state.vis_reasserted, 1u);
    T_EQ(state.vis_last_prev, uint8_t{0});
    T_EQ(state.vis_clear_inflight, 0u);

    // Async 0x546140 shadow culling ORs bit 1 (0x2) on top -> becomes 0xB, preserving bit 0 & bit 3!
    vis_words[0] |= (0x2u << 12);
    T_EQ((vis_words[0] >> 12) & 0xFu, 0xBu);

    // Unequip (target = 0): VIS[83] zeroes 0xdacea70 and post-hook leaves player nibble at 0!
    state.target_entity = 0;
    T_CHECK(world_vis_clear_post_dispatch(&state, 0xCAFEull, get_anim_part, pool_va, vis_va, slot_va, mock_orig_6546f50));
    T_EQ((vis_words[0] >> 12) & 0xFu, 0x0u);
    T_EQ(lod_comp[kAnimLodActiveVisOff], uint8_t{0});
    T_EQ(state.vis_clear_hits, 1u);
    T_EQ(state.vis_clear_inflight, 0u);
}

// ---------------------------------------------------------------------------
// Test 17: pc_ironman_call_integrator captures 3x3 matrix + orthonormal validation + YXZ round-trip
// ---------------------------------------------------------------------------
void test_integrator_captures_3x3_matrix_and_validates_basis() {
    reset_mock_world();
    reset_patch_sites();

    alignas(16) uint8_t fake_body[0x200]{};
    const float lin_in[4] = {10.0f, -20.0f, 5.0f, 0.0f};
    const float ang_in[4] = {0.1f, -0.2f, 0.3f, 0.0f};
    std::memcpy(fake_body + 0xD0, lin_in, 16);
    std::memcpy(fake_body + 0xE0, ang_in, 16);

    // 1. When [shared+0x68] == null (g_hook_integ_has_mat == 0), mat_out MUST remain all zeros & rejected
    IronIntegCall ic = {};
    ic.site = reinterpret_cast<uint64_t>(&mock_integ_stub);
    ic.body = reinterpret_cast<uint64_t>(fake_body);
    pc_ironman_call_integrator(&ic);
    T_EQ(g_hook_integ_calls, 1);
    T_NEAR(ic.linvel_out[0], 10.0f, 1e-5f);
    T_NEAR(ic.angvel_out[2], 0.3f, 1e-5f);
    float r[4] = {}, f[4] = {}, u[4] = {};
    T_CHECK(!pc_ironman_extract_basis(ic.mat_out, r, f, u));

    // 2. When VIronMan publishes a pitched+banked+yawed 3x3 basis, pc_ironman_call_integrator MUST capture all 3 rows!
    constexpr float kDeg = 3.14159265358979323846f / 180.0f;
    const float euler_in[3] = {72.0f * kDeg, -28.0f * kDeg, 99.0f * kDeg}; // steep climb, left bank, flying West-SW
    float er[3], ef[3], eu[3];
    ps5_euler_order2_to_basis(euler_in, er, ef, eu);

    g_hook_integ_has_mat = 1;
    std::memcpy(&g_hook_integ_mat_cmd[0], er, 12); g_hook_integ_mat_cmd[3] = 0.0f;
    std::memcpy(&g_hook_integ_mat_cmd[4], ef, 12); g_hook_integ_mat_cmd[7] = 0.0f;
    std::memcpy(&g_hook_integ_mat_cmd[8], eu, 12); g_hook_integ_mat_cmd[11] = 0.0f;

    ic = {};
    ic.site = reinterpret_cast<uint64_t>(&mock_integ_stub);
    ic.body = reinterpret_cast<uint64_t>(fake_body);
    pc_ironman_call_integrator(&ic);
    T_EQ(g_hook_integ_calls, 2);
    T_CHECK(pc_ironman_extract_basis(ic.mat_out, r, f, u));
    for (int k = 0; k < 3; k++) {
        T_NEAR(r[k], er[k], 1e-5f);
        T_NEAR(f[k], ef[k], 1e-5f);
        T_NEAR(u[k], eu[k], 1e-5f);
    }

    // 3. Verify Euler order=2 inverse round-trip across normal flight AND vertical gimbal lock (+90/-90 deg)
    const float cases[][3] = {
        { 0.0f,         0.0f,         0.0f},
        { 72.0f * kDeg, -28.0f * kDeg, 99.0f * kDeg},
        {-65.0f * kDeg,  42.0f * kDeg, -145.0f * kDeg},
        { 90.0f * kDeg,  0.0f,         123.0f * kDeg}, // vertical climb gimbal lock
        {-90.0f * kDeg,  0.0f,         -67.0f * kDeg}, // vertical dive gimbal lock
    };
    for (const auto& c : cases) {
        float cr[3], cf[3], cu[3];
        ps5_euler_order2_to_basis(c, cr, cf, cu);
        const float r4[4] = {cr[0], cr[1], cr[2], 0.0f};
        const float f4[4] = {cf[0], cf[1], cf[2], 0.0f};
        const float u4[4] = {cu[0], cu[1], cu[2], 0.0f};
        float eout[4] = {};
        pc_ironman_basis_to_euler_yxz(r4, f4, u4, eout);
        float rr[3], rf[3], ru[3];
        ps5_euler_order2_to_basis(eout, rr, rf, ru);
        for (int k = 0; k < 3; k++) {
            T_NEAR(rr[k], cr[k], 1e-4f);
            T_NEAR(rf[k], cf[k], 1e-4f);
            T_NEAR(ru[k], cu[k], 1e-4f);
        }
        // Gimbal-safe yaw matches c[2] even at +-90 deg pitch!
        const float yaw = pc_ironman_basis_yaw(r4, f4);
        T_NEAR(std::sin(yaw), std::sin(c[2]), 1e-4f);
        T_NEAR(std::cos(yaw), std::cos(c[2]), 1e-4f);
    }

    // 4. Reject degenerate / NaN / left-handed reflection matrices
    float bad_lh[12] = {
        -1.0f, 0.0f, 0.0f, 0.0f,
         0.0f, 1.0f, 0.0f, 0.0f,
         0.0f, 0.0f, 1.0f, 0.0f,
    };
    T_CHECK(!pc_ironman_extract_basis(bad_lh, r, f, u));
    float bad_nan[12] = {
        1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, std::nanf(""), 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f,
    };
    T_CHECK(!pc_ironman_extract_basis(bad_nan, r, f, u));
    float bad_non_ortho[12] = {
        1.0f, 0.0f, 0.0f, 0.0f,
        0.8f, 0.6f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f,
    };
    T_CHECK(!pc_ironman_extract_basis(bad_non_ortho, r, f, u));
}

// ---------------------------------------------------------------------------
// Test 18: world_entity_apply_orientation preserves W lanes & packed sector + vfn guard
// ---------------------------------------------------------------------------
void test_world_entity_apply_orientation_preserves_sector_and_w_lanes() {
    reset_mock_world();

    struct alignas(16) FakeVtableEntity {
        uint64_t vtable;
        uint8_t  pad08[0x38];
        float    place[16];
    };
    static_assert(offsetof(FakeVtableEntity, place) == 0x40, "FakeVtableEntity layout");

    constexpr uint64_t kExpectedSetMatrix = 0x0000000000559AE0ull;
    uint64_t fake_vtable[0x40]{};
    fake_vtable[kEntitySetMatrixVoff / 8] = kExpectedSetMatrix;

    FakeVtableEntity ent{};
    ent.vtable = reinterpret_cast<uint64_t>(fake_vtable);
    // Seed poisoned W lanes (+0x4C, +0x5C, +0x6C) and packed int16 sector in +0x7C
    const uint32_t kPackedSector = 0xFFFE0003u;
    ent.place[0] = 1.0f; ent.place[3] = 0.25f;
    ent.place[5] = 1.0f; ent.place[7] = 0.95f;
    ent.place[10] = 1.0f; ent.place[11] = -0.45f;
    ent.place[12] = 42.5f; ent.place[13] = -18.25f; ent.place[14] = 120.0f;
    std::memcpy(&ent.place[15], &kPackedSector, 4);

    // 90-degree pitch straight up (Right = East (0,1,0)? No: yaw=0 -> Right=(1,0,0), Fwd=(0,0,1), Up=(0,-1,0))
    const float right[4] = {1.0f, 0.0f,  0.0f, 99.0f};
    const float fwd[4]   = {0.0f, 0.0f,  1.0f, 99.0f};
    const float up[4]    = {0.0f, -1.0f, 0.0f, 99.0f};

    uint64_t called_vfn = 0;
    uint64_t called_ent = 0;
    float captured_mat[16]{};
    int calls = 0;

    auto mock_call = [&](uint64_t vfn, uint64_t e, const float mat[16]) {
        calls++;
        called_vfn = vfn;
        called_ent = e;
        std::memcpy(captured_mat, mat, sizeof(captured_mat));
    };

    const uint64_t ent_va = reinterpret_cast<uint64_t>(&ent);
    T_CHECK(world_entity_apply_orientation(ent_va, right, fwd, up, kExpectedSetMatrix, mock_call));
    T_EQ(calls, 1);
    T_EQ(called_vfn, kExpectedSetMatrix);
    T_EQ(called_ent, ent_va);
    // xyz replaced
    T_NEAR(captured_mat[0], 1.0f, 1e-6f); T_NEAR(captured_mat[1], 0.0f, 1e-6f); T_NEAR(captured_mat[2], 0.0f, 1e-6f);
    T_NEAR(captured_mat[4], 0.0f, 1e-6f); T_NEAR(captured_mat[5], 0.0f, 1e-6f); T_NEAR(captured_mat[6], 1.0f, 1e-6f);
    T_NEAR(captured_mat[8], 0.0f, 1e-6f); T_NEAR(captured_mat[9], -1.0f, 1e-6f); T_NEAR(captured_mat[10], 0.0f, 1e-6f);
    // W lanes and row 3 (pos + packed sector) strictly preserved!
    T_NEAR(captured_mat[3], 0.25f, 1e-6f);
    T_NEAR(captured_mat[7], 0.95f, 1e-6f);
    T_NEAR(captured_mat[11], -0.45f, 1e-6f);
    T_NEAR(captured_mat[12], 42.5f, 1e-6f);
    T_NEAR(captured_mat[13], -18.25f, 1e-6f);
    T_NEAR(captured_mat[14], 120.0f, 1e-6f);
    uint32_t out_sector = 0;
    std::memcpy(&out_sector, &captured_mat[15], 4);
    T_EQ(out_sector, kPackedSector);

    // Vtable mismatch rejected cleanly (version safety!)
    fake_vtable[kEntitySetMatrixVoff / 8] = 0x0000000000600000ull;
    T_CHECK(!world_entity_apply_orientation(ent_va, right, fwd, up, kExpectedSetMatrix, mock_call));
    T_EQ(calls, 1);
}

// ---------------------------------------------------------------------------
// Test 19: End-to-end flight orientation, kinematic IS_IN_AIR retention, and upright landing
// ---------------------------------------------------------------------------
void test_flight_orientation_kinematic_air_and_upright_landing() {
    reset_mock_world();
    reset_patch_sites();

    const uint64_t img = reinterpret_cast<uint64_t>(g_fake_image);
    pc_world_install(img);
    pc_ironman_install(img);
    patch_site_to_fn(kPcIronController, reinterpret_cast<const void*>(&mock_ctrl_stub), kPcSpare + 0x100u);
    patch_site_to_fn(kPcIronIntegrator, reinterpret_cast<const void*>(&mock_integ_stub), kPcSpare + 0x200u);

    // Simulate flying West (~261 deg = +1.414 rad) pitched forward 75 deg (body-up z ~ 0.26) & banked 20 deg!
    constexpr float kDeg = 3.14159265358979323846f / 180.0f;
    const float fly_euler[3] = {-75.0f * kDeg, 20.0f * kDeg, 81.0f * kDeg};
    float er[3], ef[3], eu[3];
    ps5_euler_order2_to_basis(fly_euler, er, ef, eu);

    g_hook_ctrl_set_fly = 1;
    g_hook_ctrl_vel_cmd[0] = -110.0f;
    g_hook_ctrl_vel_cmd[1] = 17.0f;
    g_hook_ctrl_vel_cmd[2] = 0.0f;
    g_hook_integ_has_mat = 1;
    std::memcpy(&g_hook_integ_mat_cmd[0], er, 12);
    std::memcpy(&g_hook_integ_mat_cmd[4], ef, 12);
    std::memcpy(&g_hook_integ_mat_cmd[8], eu, 12);

    // Do NOT integrate velocity automatically -> triggers kinematic_mode after 2 resisted ticks!
    // And simulate PS5 SET_ENTITY_COORDS_NO_OFFSET clearing IS_IN_AIR & resetting upright!
    g_sim_engine_integrates_vel = false;
    g_sim_coords_resets_upright_and_air = true;
    g_sim_hag = 60.0f;

    g_clock_steps_ms = {16, 16, 16, 16, 16, 16, 16};
    g_yield_remaining = 6; // 7 flight ticks -> enters kinematic_mode & executes kinematic flight ticks!

    pc_ironman_frame();
    T_CHECK(g_script_main != nullptr);
    g_script_main();

    // Must have entered kinematic_mode (called SET_ENTITY_COORDS_NO_OFFSET)
    T_GE(g_set_coords_calls, 2);
    // world_ped_flight_step MUST have run AFTER SET_ENTITY_COORDS_NO_OFFSET -> IS_IN_AIR retained!
    T_CHECK(g_sim_in_air);
    T_CHECK(g_last_flight_step_in_air);
    // SET_ENTITY_HEADING + world_entity_set_orientation MUST have run, NOT fallback SET_ENTITY_ROTATION
    T_GE(g_set_heading_calls, 5);
    T_GE(g_set_orientation_calls, 5);
    T_EQ(g_set_rot_calls, 0);
    // Angular velocity zeroed when full 3x3 orientation is applied
    T_NEAR(g_last_set_angvel[0], 0.0f, 1e-6f);
    T_NEAR(g_last_set_angvel[1], 0.0f, 1e-6f);
    T_NEAR(g_last_set_angvel[2], 0.0f, 1e-6f);

    // Real PS5 entity MUST hold exact pitched+banked 3D orientation (NOT flat upright 0,0,1!)
    for (int k = 0; k < 3; k++) {
        T_NEAR(g_real_player.place[0 + k], er[k], 1e-4f);
        T_NEAR(g_real_player.place[4 + k], ef[k], 1e-4f);
        T_NEAR(g_real_player.place[8 + k], eu[k], 1e-4f);
    }
    T_CHECK(g_real_player.place[10] < 0.35f); // pitched forward ~75 deg!
    // Real PS5 scale W lanes untouched
    T_NEAR(g_real_player.place[7], 0.95f, 1e-6f);
    T_NEAR(g_real_player.place[11], -0.45f, 1e-6f);

    // Mirror g_fake_body + 0x90 AND g_fake_ped + 0x40 MUST immediately match!
    const uint64_t ped_addr = pc_world_player(nullptr);
    float mirror_mat[16]{};
    std::memcpy(mirror_mat, reinterpret_cast<const void*>(ped_addr + 0x40), sizeof(mirror_mat));
    for (int k = 0; k < 3; k++) {
        T_NEAR(mirror_mat[0 + k], er[k], 1e-4f);
        T_NEAR(mirror_mat[4 + k], ef[k], 1e-4f);
        T_NEAR(mirror_mat[8 + k], eu[k], 1e-4f);
    }

    // Now end flight (landing / unequip): MUST cleanly re-level upright (up_z == 1.0) preserving yaw!
    g_hook_ctrl_set_fly = 0;
    g_hook_integ_has_mat = 0;
    g_clock_steps_ms = {16};
    g_clock_step_idx = 0;
    g_yield_remaining = 0;
    g_script_main();

    T_EQ(g_flight_end_calls, 1);
    T_NEAR(g_real_player.place[8], 0.0f, 1e-5f);
    T_NEAR(g_real_player.place[9], 0.0f, 1e-5f);
    T_NEAR(g_real_player.place[10], 1.0f, 1e-5f); // cleanly re-leveled upright!
    T_NEAR(std::sin(g_last_set_heading), std::sin(fly_euler[2]), 1e-3f);
    T_NEAR(std::cos(g_last_set_heading), std::cos(fly_euler[2]), 1e-3f);
    T_EQ(g_last_gravity, 1);
}

// ---------------------------------------------------------------------------
// Test 20: 01.002.001 fallback via native SET_ENTITY_ROTATION (order=2) when SetMatrix unavailable
// ---------------------------------------------------------------------------
void test_flight_orientation_01002001_set_rotation_fallback() {
    reset_mock_world();
    reset_patch_sites();

    const uint64_t img = reinterpret_cast<uint64_t>(g_fake_image);
    pc_world_install(img);
    pc_ironman_install(img);
    patch_site_to_fn(kPcIronController, reinterpret_cast<const void*>(&mock_ctrl_stub), kPcSpare + 0x100u);
    patch_site_to_fn(kPcIronIntegrator, reinterpret_cast<const void*>(&mock_integ_stub), kPcSpare + 0x200u);

    g_mock_set_orientation_available = false; // simulates 01.002.001 (VP_WORLD_ENTITY_SET_MATRIX == 0)

    constexpr float kDeg = 3.14159265358979323846f / 180.0f;
    const float fly_euler[3] = {55.0f * kDeg, -30.0f * kDeg, -110.0f * kDeg};
    float er[3], ef[3], eu[3];
    ps5_euler_order2_to_basis(fly_euler, er, ef, eu);

    g_hook_ctrl_set_fly = 1;
    g_hook_ctrl_vel_cmd[0] = 50.0f;
    g_hook_ctrl_vel_cmd[1] = -20.0f;
    g_hook_ctrl_vel_cmd[2] = 40.0f;
    g_hook_integ_has_mat = 1;
    std::memcpy(&g_hook_integ_mat_cmd[0], er, 12);
    std::memcpy(&g_hook_integ_mat_cmd[4], ef, 12);
    std::memcpy(&g_hook_integ_mat_cmd[8], eu, 12);
    g_sim_engine_integrates_vel = true;

    g_clock_steps_ms = {16, 16, 16};
    g_yield_remaining = 2;

    pc_ironman_frame();
    T_CHECK(g_script_main != nullptr);
    g_script_main();

    T_EQ(g_set_orientation_calls, 0);
    T_GE(g_set_rot_calls, 2);
    T_EQ(g_last_set_rot_order, 2);
    T_EQ(g_last_set_rot_p5, 0);
    for (int k = 0; k < 3; k++) {
        T_NEAR(g_real_player.place[0 + k], er[k], 1e-4f);
        T_NEAR(g_real_player.place[4 + k], ef[k], 1e-4f);
        T_NEAR(g_real_player.place[8 + k], eu[k], 1e-4f);
    }
}

} // namespace

int main() {
    g_fake_image = static_cast<uint8_t*>(
        mmap(nullptr, kFakeImageSize, PROT_READ | PROT_WRITE | PROT_EXEC,
             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    if (g_fake_image == MAP_FAILED) {
        std::perror("mmap fake PC image");
        return 1;
    }

    T_RUN(test_ped_mirror_scale_and_phys_survival);
    T_RUN(test_fake_body_survives_fiber_yields);
    T_RUN(test_camera_mirror_radians_and_aspect);
    T_RUN(test_flight_single_integration_and_zero_dt);
    T_RUN(test_multi_ray_ring_and_entity_types);
    T_RUN(test_find_reactor_text_only);
    T_RUN(test_forget_and_reload);
    T_RUN(test_keep_anim_comp6_offset_no_ptr_corruption);
    T_RUN(test_midair_unequip_flight_end_teardown);
    T_RUN(test_idle_stationary_anim_sync_and_frame_tick);
    T_RUN(test_attached_props_hide_and_restore);
    T_RUN(test_anim_lod_hook_reasserts_comp6_before_orig);
    T_RUN(test_vis_bitset_mark_drawn_and_bounds);
    T_RUN(test_anim_lod_comp_resolve_and_force);
    T_RUN(test_cb0_anim_lod_hook_full_vis_comp6_lod_pipeline);
    T_RUN(test_vis_clear_task_hook_zero_gap_frame_circle);
    T_RUN(test_integrator_captures_3x3_matrix_and_validates_basis);
    T_RUN(test_world_entity_apply_orientation_preserves_sector_and_w_lanes);
    T_RUN(test_flight_orientation_kinematic_air_and_upright_landing);
    T_RUN(test_flight_orientation_01002001_set_rotation_fallback);

    munmap(g_fake_image, kFakeImageSize);
    return vtest::summary("test_pc_ironman");
}
