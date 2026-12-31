#pragma once
#include <stdint.h>

#include "pc_money.h"

namespace vp {
namespace pe {

constexpr uint32_t kPcBoneIndex = 0x4BEA240, kPcEvalPose = 0x4DA5740, kPcParentOf = 0x4DA5A50, kPcSkeletonOf = 0x4E258A0, kPcHandleOf = 0x1FBBAC0;
constexpr uint32_t kPcSkeletonBone = 0x000746E0, kPcMoveOf = 0x013D7DC0, kPcSeeBone = 0x019B86A0;
constexpr uint32_t kPcSkelUpdate = 0x04DA4DB0, kPcMoveSetParam = 0x04F95310, kPcBoneWorldPos = 0x04FB4F10, kPcBoneWorldRot = 0x05129280;
constexpr uint32_t kPcMoves = 0x0ABB6490;
constexpr uint32_t kPcEvalEntry = 24;

void pc_pose_install(uint64_t image);
uint64_t pc_pose_call(PcCall which);
bool pc_pose_opens(uint64_t at, uint64_t size);
void pc_pose_frame();

}
}
