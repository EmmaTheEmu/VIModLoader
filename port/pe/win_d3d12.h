#pragma once
#include "abi.h"
#include "gone.h"

namespace vp {
namespace pe {

const Table* d3d12_table();
void d3d12_present_once();
void d3d12_frame();
void d3d12_forget(const Gone& g);

}
}
