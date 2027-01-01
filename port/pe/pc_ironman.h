#pragma once
#include <stddef.h>
#include <stdint.h>

namespace vp {
struct WorldRef;
namespace pe {

struct Gone;

constexpr uint32_t kPcIronQuery      = 0x00350170;
constexpr uint32_t kPcIronFrame      = 0x00511A80;
constexpr uint32_t kPcIronFrameTail  = 0x00511A94;
constexpr uint32_t kPcIronFrameRet   = 0x00511AD0;
constexpr uint32_t kPcIronController = 0x00A10DBE;
constexpr uint32_t kPcIronRayResult  = 0x01ABA2A0;
constexpr uint32_t kPcIronRenderMask = 0x02751210;
constexpr uint32_t kPcIronAnim1      = 0x027A5B30;
constexpr uint32_t kPcIronPtfxStart  = 0x02985040;
constexpr uint32_t kPcIronPtfxStop   = 0x02985410;
constexpr uint32_t kPcIronAnim2      = 0x031B77B0;
constexpr uint32_t kPcIronIntegrator = 0x044470E0;
constexpr uint32_t kPcIronSkel2      = 0x048AB040;
constexpr uint32_t kPcIronSkel6      = 0x048B1350;
constexpr uint32_t kPcIronSkel5      = 0x048B3530;
constexpr uint32_t kPcIronSkelUpdate = 0x04DA4DB0;
constexpr uint32_t kPcIronCloth      = 0x04E333F0;
constexpr uint32_t kPcIronPart       = 0x04E3DCC0;
constexpr uint32_t kPcIronStub1      = 0x04FA1050;
constexpr uint32_t kPcIronStub2      = 0x050E1520;
constexpr uint32_t kPcIronSkel4      = 0x0534D620;
constexpr uint32_t kPcIronSkel3      = 0x0534DBA0;
constexpr uint32_t kPcIronPhysEntity = 0x0540D1F0;

constexpr uint32_t kPcIronHasRun     = 0x06E05000;
constexpr uint32_t kPcIronUiMgr      = 0x0999ABD8;
constexpr uint32_t kPcIronFrameDt    = 0x09CE1100;
constexpr uint32_t kPcIronCamSlot    = 0x0A210D10;
constexpr uint32_t kPcIronCamBasis   = 0x0A94BC70;
constexpr uint32_t kPcIronCamFrustum = 0x0A94C280;
constexpr uint32_t kPcIronPhysLevel  = 0x0ABBF348;

struct alignas(16) IronCtrlCall {
    uint64_t site, inst, ctrl, pad;
    float vel_in[4];
    float vel_out[4];
    float angvel_out[4];
};
static_assert(offsetof(IronCtrlCall, site) == 0x00 && offsetof(IronCtrlCall, inst) == 0x08 &&
              offsetof(IronCtrlCall, ctrl) == 0x10 && offsetof(IronCtrlCall, vel_in) == 0x20 &&
              offsetof(IronCtrlCall, vel_out) == 0x30 && offsetof(IronCtrlCall, angvel_out) == 0x40, "IronCtrlCall");

struct alignas(16) IronIntegCall {
    uint64_t site, body;
    float linvel_out[4];
    float angvel_out[4];
    float mat_out[12];
};
static_assert(offsetof(IronIntegCall, site) == 0x00 && offsetof(IronIntegCall, body) == 0x08 &&
              offsetof(IronIntegCall, linvel_out) == 0x10 && offsetof(IronIntegCall, angvel_out) == 0x20 &&
              offsetof(IronIntegCall, mat_out) == 0x30, "IronIntegCall");

inline void pc_ironman_call_controller(IronCtrlCall* c) {
    __asm__ volatile(
        "push %%rbx\n\t"
        "push %%rsi\n\t"
        "push %%rdi\n\t"
        "push %%r12\n\t"
        "mov %[c], %%rbx\n\t"
        "mov %%rsp, %%r12\n\t"
        "and $-16, %%rsp\n\t"
        "sub $0x80, %%rsp\n\t"
        "movaps 0x20(%%rbx), %%xmm0\n\t"
        "xorps %%xmm7, %%xmm7\n\t"
        "mov 0x08(%%rbx), %%rsi\n\t"
        "mov 0x10(%%rbx), %%rdi\n\t"
        "mov 0x00(%%rbx), %%rax\n\t"
        "call *%%rax\n\t"
        "movaps %%xmm0, 0x30(%%rbx)\n\t"
        "movaps %%xmm7, 0x40(%%rbx)\n\t"
        "mov %%r12, %%rsp\n\t"
        "pop %%r12\n\t"
        "pop %%rdi\n\t"
        "pop %%rsi\n\t"
        "pop %%rbx\n\t"
        :
        : [c] "r"(c)
        : "rax", "rcx", "rdx", "r8", "r9", "r10", "r11",
          "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7",
          "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15",
          "memory", "cc");
}

inline void pc_ironman_call_integrator(IronIntegCall* c) {
    __asm__ volatile(
        "push %%rbx\n\t"
        "push %%rsi\n\t"
        "push %%rdi\n\t"
        "push %%r12\n\t"
        "mov %[c], %%rbx\n\t"
        "mov %%rsp, %%r12\n\t"
        "and $-16, %%rsp\n\t"
        "sub $0x78, %%rsp\n\t"
        "xorps %%xmm0, %%xmm0\n\t"
        "movaps %%xmm0, 0x18(%%rsp)\n\t"
        "movaps %%xmm0, 0x28(%%rsp)\n\t"
        "movaps %%xmm0, 0x38(%%rsp)\n\t"
        "mov 0x08(%%rbx), %%rcx\n\t"
        "mov 0x00(%%rbx), %%rax\n\t"
        "call *%%rax\n\t"
        "movaps %%xmm7, 0x10(%%rbx)\n\t"
        "movaps %%xmm15, 0x20(%%rbx)\n\t"
        "movaps 0x18(%%rsp), %%xmm0\n\t"
        "movaps %%xmm0, 0x30(%%rbx)\n\t"
        "movaps 0x28(%%rsp), %%xmm0\n\t"
        "movaps %%xmm0, 0x40(%%rbx)\n\t"
        "movaps 0x38(%%rsp), %%xmm0\n\t"
        "movaps %%xmm0, 0x50(%%rbx)\n\t"
        "mov %%r12, %%rsp\n\t"
        "pop %%r12\n\t"
        "pop %%rdi\n\t"
        "pop %%rsi\n\t"
        "pop %%rbx\n\t"
        :
        : [c] "r"(c)
        : "rax", "rcx", "rdx", "r8", "r9", "r10", "r11",
          "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7",
          "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15",
          "memory", "cc");
}

void pc_ironman_install(uint64_t image);
uint64_t pc_ironman_call(uint32_t rva);
bool pc_ironman_opens(uint64_t at, uint64_t size);
bool pc_ironman_active();
uint64_t pc_ironman_player_phys();
void pc_ironman_forget(const Gone& g);
bool pc_ironman_find_reactor(uint8_t* base, uint64_t size, uint8_t** out_reactor, const uint64_t** out_item);
bool pc_ironman_extract_basis(const float mat_out[12], float right[4], float fwd[4], float up[4]);
float pc_ironman_basis_yaw(const float right[4], const float fwd[4]);
void pc_ironman_basis_to_euler_yxz(const float right[4], const float fwd[4], const float up[4], float out_rad[4]);
void pc_ironman_frame();
void pc_ironman_sync_frame();
uint64_t pc_world_entity_view(const vp::WorldRef& who);

}
}
