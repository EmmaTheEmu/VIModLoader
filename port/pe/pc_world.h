#pragma once
#include <stdint.h>

#include "../../host/core/world.h"
#include "pc_money.h"

namespace vp {
namespace pe {

constexpr uint32_t kPcLowPage = 0x0B070000, kPcLowSize = 0x4000;

constexpr uint32_t kPcItemCatalog = 0xAB83EB8;
constexpr uint32_t kPcScriptHeap = 0xABCE178, kPcScriptHeapSize = 0xABCE1B0;
constexpr uint32_t kPcScriptListType = 0xABC4750;
constexpr uint32_t kPcWeather = 0xAB46140;
constexpr uint32_t kPcPersonNode = 0x7F0;
constexpr uint32_t kPcOutfitBuilt = 0x384FD20;
constexpr uint32_t kPcFillSite = 0x27727B0, kPcFillShoes = 0x27727B9;
constexpr uint32_t kPcVestOff = 0x2B84920, kPcVestOffTarget = 0x2F7BDC0;
constexpr uint32_t kPcSaveBranch = 0x28841E5;
constexpr uint32_t kPcVestAfterHit = 0x4BBD510, kPcVestAfterLook = 0x0FE0860;
constexpr uint32_t kPcStrip = 0x5B76850, kPcStripAskedCall = 0x3E8F25A, kPcStripThunk = 0x3E99E10;
constexpr uint32_t kPcMakeText = 0x3758AE0;
constexpr uint32_t kPcSetLabel = 0x4511250, kPcInStock = 0x3E9B220, kPcStock = 0xABB8E50;
constexpr uint32_t kPcEyeTake = 0x5524FD0, kPcEyeCount = 0xA9D7B60;
constexpr uint32_t kPcUiRegistry = 0x9E249A8;
constexpr uint32_t kPcRoom = 0x08F7C00, kPcSlotLimit = 0x08F7EC0, kPcFindItem = 0x0C16380, kPcSlotPending = 0x1FE50C0;
constexpr uint32_t kPcNoItem = 0x671A1D0, kPcInventories = 0xA922BD8, kPcUnlockMgr = 0xA922F90;
constexpr uint32_t kPcLimitTable = 0xABB6920, kPcAwardsRoot = 0xABB81F8;

void pc_world_install(uint64_t image);
uint64_t pc_world_ped(const uint64_t* who);
bool pc_world_who(uint64_t object, WorldRef* who);
uint64_t pc_world_player(uint32_t* number);
uint64_t pc_world_ped_pool();
uint64_t pc_world_call(PcCall which);
void pc_world_look(uint64_t from, uint64_t end);
void pc_world_read(uint64_t from, void* to, uint64_t n);
void pc_world_frame();

}
}
