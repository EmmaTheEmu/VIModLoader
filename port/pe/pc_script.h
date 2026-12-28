#pragma once
#include <stdint.h>

#include "pc_money.h"

namespace vp {
namespace pe {

constexpr int kTlsGame = 16;
constexpr uint32_t kPcNothing = 0x4380, kPcScriptProgram = 0x4400, kPcScriptTable = 0x4500, kPcScriptMethods = 8;

void* pc_script_install(uint64_t image);
uint64_t pc_script_call(PcCall which);
void pc_script_sync_live();
void pc_script_frame();
bool pc_script_query(uint64_t at, uint64_t* base, uint64_t* alloc_base, uint64_t* size, uint32_t* prot);
bool pc_script_protect(uint64_t at, uint64_t n, uint32_t prot, uint32_t* old);

struct PcScriptStats { uint32_t held, done, refused; };
PcScriptStats pc_script_stats();

}
}
