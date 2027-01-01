// VIModLoader. Copyright (C) 2026 flashierpeak. GPL-3.0: see LICENSE.
// https://github.com/flashierpeak/VIModLoader
#include "win_d3d12.h"

#include "d3d12/d3d12_internal.h"

namespace vp {
namespace pe {
namespace {

int32_t CreateDXGIFactory(const d3d12::ComGuid* riid, void** ppFactory) {
    return d3d12::api_CreateDXGIFactory(riid, ppFactory);
}
int32_t CreateDXGIFactory1(const d3d12::ComGuid* riid, void** ppFactory) {
    return d3d12::api_CreateDXGIFactory1(riid, ppFactory);
}
int32_t CreateDXGIFactory2(uint32_t flags, const d3d12::ComGuid* riid, void** ppFactory) {
    return d3d12::api_CreateDXGIFactory2(flags, riid, ppFactory);
}
int32_t D3D12CreateDevice(void* adapter, uint32_t min_level, const d3d12::ComGuid* riid, void** ppDevice) {
    return d3d12::api_D3D12CreateDevice(adapter, min_level, riid, ppDevice);
}
int32_t D3D12GetDebugInterface(const d3d12::ComGuid* riid, void** ppv) {
    return d3d12::api_D3D12GetDebugInterface(riid, ppv);
}

const Row kRows[] = {
    VP_ROW(CreateDXGIFactory),
    VP_ROW(CreateDXGIFactory1),
    VP_ROW(CreateDXGIFactory2),
    VP_ROW(D3D12CreateDevice),
    VP_ROW(D3D12GetDebugInterface),
};
const Table kTable = table_of(kRows);

} // namespace

const Table* d3d12_table() { return &kTable; }
void d3d12_present_once() { d3d12::present_once_entry(); }
void d3d12_frame() { d3d12::present_frame_entry(); }
void d3d12_forget(const Gone& g) { d3d12::present_forget_entry(g); }

} // namespace pe
} // namespace vp
