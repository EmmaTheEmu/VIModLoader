// VIModLoader. Copyright (C) 2026 flashierpeak. GPL-3.0: see LICENSE.
// https://github.com/flashierpeak/VIModLoader
#pragma once

#include <math.h>
#include <smmintrin.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "../abi.h"
#include "../gone.h"

namespace vp {
namespace pe {
namespace d3d12 {

// -----------------------------------------------------------------------------
// HRESULTs & D3D12 / DXGI constants
// -----------------------------------------------------------------------------

constexpr int32_t kOk           = 0;
constexpr int32_t kNoInterface  = static_cast<int32_t>(0x80004002u);
constexpr int32_t kBadArg       = static_cast<int32_t>(0x80070057u);
constexpr int32_t kNoMem        = static_cast<int32_t>(0x8007000Eu);
constexpr int32_t kNotImpl      = static_cast<int32_t>(0x80004001u);
constexpr int32_t kDxgiNotFound = static_cast<int32_t>(0x887A0002u);

constexpr uint32_t kDefaultW      = 1920;
constexpr uint32_t kDefaultH      = 1080;
constexpr uint32_t kConsoleCapW   = 1920;
constexpr uint32_t kConsoleCapH   = 1080;
constexpr uint32_t kMinOverlayW   = 320;
constexpr uint32_t kMinOverlayH   = 240;
constexpr uint32_t kMaxOverlayW   = 3840;
constexpr uint32_t kMaxOverlayH   = 2160;
constexpr uint32_t kBackBuffers   = 2;
constexpr uint32_t kMaxRootParams = 16;
constexpr uint32_t kMaxRootConsts = 64;

constexpr uint32_t kTileSize   = 64;
constexpr uint32_t kTileShift  = 6;
constexpr uint32_t kMaxTilesX  = (kMaxOverlayW + kTileSize - 1) / kTileSize; // 60
constexpr uint32_t kMaxTilesY  = (kMaxOverlayH + kTileSize - 1) / kTileSize; // 34
constexpr uint32_t kMaxTiles   = kMaxTilesX * kMaxTilesY;                    // 2040
constexpr uint32_t kShadowSize = 128;
constexpr uint32_t kMaxWorkers = 4;

constexpr uint32_t kFmtR32G32B32A32Float = 2;
constexpr uint32_t kFmtR16G16B16A16Float = 10;
constexpr uint32_t kFmtR10G10B10A2Unorm  = 24;
constexpr uint32_t kFmtR11G11B10Float    = 26;
constexpr uint32_t kFmtR8G8B8A8Unorm     = 28;
constexpr uint32_t kFmtR8G8B8A8UnormSrgb = 29;
constexpr uint32_t kFmtR16G16Float       = 34;
constexpr uint32_t kFmtR32Typeless       = 39;
constexpr uint32_t kFmtD32Float          = 40;
constexpr uint32_t kFmtR32Float          = 41;
constexpr uint32_t kFmtR32Uint           = 42;
constexpr uint32_t kFmtD24UnormS8Uint    = 45;
constexpr uint32_t kFmtR16Float          = 54;
constexpr uint32_t kFmtR16Uint           = 57;
constexpr uint32_t kFmtR8Unorm           = 61;
constexpr uint32_t kFmtB8G8R8A8Unorm     = 87;
constexpr uint32_t kFmtB8G8R8A8UnormSrgb = 91;

constexpr uint32_t kResDimBuffer   = 1;
constexpr uint32_t kResDimTex2D    = 3;
constexpr uint32_t kResFlagAllowRT = 0x1;
constexpr uint32_t kResFlagAllowDS = 0x2;
constexpr uint32_t kResFlagAllowUAV = 0x4;

constexpr uint32_t kCullNone  = 1;
constexpr uint32_t kCullFront = 2;
constexpr uint32_t kCullBack  = 3;

inline uint32_t format_bpp(uint32_t fmt) {
    switch (fmt) {
        case kFmtR8Unorm:
            return 1;
        case kFmtR16Float:
        case kFmtR16Uint:
            return 2;
        case kFmtR16G16B16A16Float:
            return 8;
        case kFmtR32G32B32A32Float:
            return 16;
        case kFmtR16G16Float:
        case kFmtR8G8B8A8Unorm:
        case kFmtR8G8B8A8UnormSrgb:
        case kFmtB8G8R8A8Unorm:
        case kFmtB8G8R8A8UnormSrgb:
        case kFmtR10G10B10A2Unorm:
        case kFmtR11G11B10Float:
        case kFmtR32Typeless:
        case kFmtD32Float:
        case kFmtR32Float:
        case kFmtR32Uint:
        case kFmtD24UnormS8Uint:
        default:
            return 4;
    }
}

inline bool is_depth_format(uint32_t fmt) {
    return fmt == kFmtD32Float || fmt == kFmtD24UnormS8Uint || fmt == kFmtR32Typeless;
}

// -----------------------------------------------------------------------------
// Win32 / D3D12 / DXGI ABI structs
// -----------------------------------------------------------------------------

struct ComGuid {
    uint32_t d1;
    uint16_t d2, d3;
    uint8_t d4[8];
};
static_assert(sizeof(ComGuid) == 16, "GUID");

struct D3dCpuHandle { uint64_t ptr; };
struct D3dGpuHandle { uint64_t ptr; };
struct D3dLuid { uint32_t low; int32_t high; };
struct D3dResAllocInfo { uint64_t size, alignment; };

struct DxgiModeDesc {
    uint32_t width, height, refresh_num, refresh_den, format, scanline, scaling;
};
struct DxgiSampleDesc { uint32_t count, quality; };
struct DxgiSwapChainDesc {
    DxgiModeDesc buffer_desc;
    DxgiSampleDesc sample_desc;
    uint32_t buffer_usage, buffer_count;
    void* output_window;
    int32_t windowed;
    uint32_t swap_effect, flags;
};
static_assert(sizeof(DxgiSwapChainDesc) == 72, "DXGI_SWAP_CHAIN_DESC");
static_assert(offsetof(DxgiSwapChainDesc, output_window) == 48, "DXGI_SWAP_CHAIN_DESC::OutputWindow");

struct DxgiSwapChainDesc1 {
    uint32_t width, height, format;
    int32_t stereo;
    DxgiSampleDesc sample_desc;
    uint32_t buffer_usage, buffer_count, scaling, swap_effect, alpha_mode, flags;
};
static_assert(sizeof(DxgiSwapChainDesc1) == 48, "DXGI_SWAP_CHAIN_DESC1");

struct D3dCmdQueueDesc {
    uint32_t type;
    int32_t priority;
    uint32_t flags, node_mask;
};
struct D3dHeapDesc {
    uint32_t type, num_descriptors, flags, node_mask;
};
struct D3dHeapProps {
    uint32_t type, cpu_page_prop, mem_pool_pref, creation_node_mask, visible_node_mask;
};
struct D3dResourceDesc {
    uint32_t dimension;
    uint32_t _pad0;
    uint64_t alignment;
    uint64_t width;
    uint32_t height;
    uint16_t depth_or_array;
    uint16_t mip_levels;
    uint32_t format;
    DxgiSampleDesc sample_desc;
    uint32_t layout;
    uint32_t flags;
    uint32_t _pad1;
};
static_assert(sizeof(D3dResourceDesc) == 56, "D3D12_RESOURCE_DESC");
static_assert(offsetof(D3dResourceDesc, format) == 0x20, "D3D12_RESOURCE_DESC::Format");

struct D3dShaderBytecode {
    const void* bytecode;
    size_t length;
};
struct D3dStreamOutputDesc {
    const void* so_decl;
    uint32_t num_entries;
    uint32_t _pad0;
    const uint32_t* strides;
    uint32_t num_strides;
    uint32_t rasterized_stream;
};
struct D3dRtBlendDesc {
    int32_t blend_enable, logic_op_enable;
    uint32_t src_blend, dst_blend, blend_op, src_blend_a, dst_blend_a, blend_op_a, logic_op;
    uint8_t write_mask;
    uint8_t _pad[3];
};
static_assert(sizeof(D3dRtBlendDesc) == 40, "D3D12_RENDER_TARGET_BLEND_DESC");
struct D3dBlendDesc {
    int32_t alpha_to_coverage, independent_blend;
    D3dRtBlendDesc rt[8];
};
static_assert(sizeof(D3dBlendDesc) == 328, "D3D12_BLEND_DESC");
struct D3dRasterizerDesc {
    uint32_t fill_mode, cull_mode;
    int32_t front_ccw, depth_bias;
    float depth_bias_clamp, slope_scaled_depth_bias;
    int32_t depth_clip, multisample, aa_line;
    uint32_t forced_sample_count, conservative_raster;
};
static_assert(sizeof(D3dRasterizerDesc) == 44, "D3D12_RASTERIZER_DESC");
struct D3dDepthStencilOpDesc { uint32_t fail, depth_fail, pass, func; };
struct D3dDepthStencilDesc {
    int32_t depth_enable;
    uint32_t depth_write_mask, depth_func;
    int32_t stencil_enable;
    uint8_t stencil_read_mask, stencil_write_mask, _pad[2];
    D3dDepthStencilOpDesc front, back;
};
static_assert(sizeof(D3dDepthStencilDesc) == 52, "D3D12_DEPTH_STENCIL_DESC");
struct D3dInputLayoutDesc {
    const void* elements;
    uint32_t num_elements;
    uint32_t _pad;
};
struct D3dGraphicsPsoDesc {
    void* root_sig;
    D3dShaderBytecode vs, ps, ds, hs, gs;
    D3dStreamOutputDesc stream_output;
    D3dBlendDesc blend_state;
    uint32_t sample_mask;
    D3dRasterizerDesc rasterizer;
    D3dDepthStencilDesc depth_stencil;
    D3dInputLayoutDesc input_layout;
    uint32_t ib_strip_cut, primitive_topology_type, num_render_targets;
    uint32_t rtv_formats[8];
    uint32_t dsv_format;
    DxgiSampleDesc sample_desc;
    uint32_t node_mask;
    uint32_t _pad_cached;
    D3dShaderBytecode cached_pso;
    uint32_t flags;
    uint32_t _pad_end;
};
static_assert(offsetof(D3dGraphicsPsoDesc, vs) == 0x008, "PSO::VS");
static_assert(offsetof(D3dGraphicsPsoDesc, ps) == 0x018, "PSO::PS");
static_assert(offsetof(D3dGraphicsPsoDesc, blend_state) == 0x078, "PSO::BlendState");
static_assert(offsetof(D3dGraphicsPsoDesc, rasterizer) == 0x1c4, "PSO::RasterizerState");
static_assert(offsetof(D3dGraphicsPsoDesc, input_layout) == 0x228, "PSO::InputLayout");
static_assert(offsetof(D3dGraphicsPsoDesc, num_render_targets) == 0x240, "PSO::NumRenderTargets");

struct D3dComputePsoDesc {
    void* root_sig;
    D3dShaderBytecode cs;
    uint32_t node_mask;
    uint32_t _pad_cached;
    D3dShaderBytecode cached_pso;
    uint32_t flags;
    uint32_t _pad_end;
};
static_assert(offsetof(D3dComputePsoDesc, cs) == 0x008, "ComputePSO::CS");

struct D3dViewport { float x, y, w, h, min_depth, max_depth; };
struct D3dRect { int32_t left, top, right, bottom; };
struct D3dVertexBufferView { uint64_t gpu_va; uint32_t size, stride; };
struct D3dIndexBufferView { uint64_t gpu_va; uint32_t size, format; };
struct D3dCbvDesc { uint64_t gpu_va; uint32_t size; };
struct D3dSrvDesc {
    uint32_t format, dimension, mapping, _pad;
    union {
        struct { uint64_t first_elem; uint32_t num_elems, stride, flags; } buf;
        struct { uint32_t most_detailed_mip, mip_levels, plane_slice; float min_lod; } tex2d;
    };
};
static_assert(offsetof(D3dSrvDesc, tex2d) == 0x10, "SRV_DESC::Texture2D");

struct D3dSubresourceFootprint {
    uint32_t format, width, height, depth, row_pitch;
};
struct D3dPlacedFootprint {
    uint64_t offset;
    D3dSubresourceFootprint footprint;
};
struct D3dTextureCopyLocation {
    struct Resource* resource;
    uint32_t type;
    uint32_t _pad;
    union {
        D3dPlacedFootprint placed;
        uint32_t subresource_index;
    };
};
static_assert(sizeof(D3dTextureCopyLocation) == 48, "D3D12_TEXTURE_COPY_LOCATION");
struct D3dBox { uint32_t left, top, front, right, bottom, back; };

// -----------------------------------------------------------------------------
// Upstream VIronMan vertex & cbuffer ground-truth layouts
// -----------------------------------------------------------------------------

struct SuitVertex {
    float pos[3];
    int16_t nor[4];    // .xyz unit normal, .w baked AO [0..32767]
    uint8_t bone[4];
    uint8_t weight[4];
    uint8_t kind[4];   // .x & 63 = mat_id, .x & 128 = form skip, .y = part_id, .zw = 16-bit progress
};
static_assert(sizeof(SuitVertex) == 32, "SuitVertex");

struct HudVertex {
    float pos[2];
    float uv[2];
    float p[4];
    uint32_t col;      // R8G8B8A8_UNORM (r=byte0, g=byte1, b=byte2, a=byte3)
    float q[2];
    float on[2];
};
static_assert(sizeof(HudVertex) == 52, "HudVertex");

struct SuitCB {
    float right[4];         //    0
    float up[4];            //   16
    float back[4];          //   32
    float right0[4];        //   48
    float up0[4];           //   64
    float back0[4];         //   80
    float lens[4];          //   96
    float shift[4];         //  112
    float size[2];          //  128
    float jitter[2];        //  136
    float per_dot[2];       //  144
    float bell[2];          //  152
    float sun[4];           //  160
    float lx[4];            //  176
    float ly[4];            //  192
    float lz[4];            //  208
    float jet[4][4];        //  224
    float jet_to[4][4];     //  288
    float jet0[4][4];       //  352
    float jet0_to[4][4];    //  416
    float form[4];          //  480
    float part[4];          //  496
    float own[4];           //  512
    float onto[4];          //  528
    float finer[4];         //  544
    float veil[4];          //  560
    float veil_to[4];       //  576
    float veil_side[4];     //  592
    float veil_up[4];       //  608
    float veil0[4];         //  624
    float sea[4];           //  640
    float sea_at[4];        //  656
    float sea_go[4];        //  672
    float sea_box[4];       //  688
    float way[32][4];       //  704
    float way_much[8][4];   // 1216
    float cone[4];          // 1344
    float cone_to[4];       // 1360
    float cone0[4];         // 1376
    float wave[4];          // 1392
    float sick[64][4];      // 1408
    float by[4];            // 2432
    float from[4];          // 2448
};
static_assert(sizeof(SuitCB) == 2464, "SuitCB");
static_assert(offsetof(SuitCB, size) == 128, "SuitCB::size");
static_assert(offsetof(SuitCB, sun) == 160, "SuitCB::sun");
static_assert(offsetof(SuitCB, jet) == 224, "SuitCB::jet");
static_assert(offsetof(SuitCB, form) == 480, "SuitCB::form");
static_assert(offsetof(SuitCB, own) == 512, "SuitCB::own");
static_assert(offsetof(SuitCB, onto) == 528, "SuitCB::onto");
static_assert(offsetof(SuitCB, veil) == 560, "SuitCB::veil");
static_assert(offsetof(SuitCB, sea) == 640, "SuitCB::sea");
static_assert(offsetof(SuitCB, way) == 704, "SuitCB::way");
static_assert(offsetof(SuitCB, cone) == 1344, "SuitCB::cone");
static_assert(offsetof(SuitCB, sick) == 1408, "SuitCB::sick");
static_assert(offsetof(SuitCB, by) == 2432, "SuitCB::by");
static_assert(offsetof(SuitCB, from) == 2448, "SuitCB::from");

struct HudCB {
    float size[2];          //   0
    float opacity;          //   8
    float hdr;              //  12
    float time;             //  16
    float known;            //  20
    float self;             //  24
    float with_him;         //  28
    float right[3];         //  32
    float half0;            //  44
    float up[3];            //  48
    float him_x;            //  60
    float back[3];          //  64
    float him_y;            //  76
    float at[3];            //  80
    float him_z;            //  92
    float to_part[4];       //  96
    uint32_t part[4][4];    // 112..176 (part0..part3, 16 RGBA8 palette entries)
};
static_assert(sizeof(HudCB) == 176, "HudCB");
static_assert(offsetof(HudCB, right) == 32, "HudCB::right");
static_assert(offsetof(HudCB, at) == 80, "HudCB::at");
static_assert(offsetof(HudCB, to_part) == 96, "HudCB::to_part");
static_assert(offsetof(HudCB, part) == 112, "HudCB::part");

// -----------------------------------------------------------------------------
// Exact DXBC shader classification (v0.3.1 + 0.3.2RC3)
// -----------------------------------------------------------------------------

enum class ShaderId : uint8_t {
    Unknown = 0,
    CsIblProject,       // shader_00
    VsFormingShell,     // shader_01
    PsForming,          // shader_02
    VsShadowForming,    // shader_03
    VsForming,          // shader_04
    PsFormingRr,        // shader_05
    PsSolidRr,          // shader_06
    PsDamagedRr,        // shader_07
    CsIblMipgen,        // shader_08
    CsComposite,        // shader_09 (both rc3 & v031)
    PsSolid,            // shader_10
    PsPresentComposite, // shader_11
    VsFullscreenTri,    // shader_12
    CsDownsample,       // shader_13
    PsSpark,            // shader_14
    VsImpactSpark,      // shader_15
    VsShadowSolid,      // shader_16
    CsRrComposite,      // shader_17
    VsSolid,            // shader_18
    VsRepairSpark,      // shader_19
    PsDamaged,          // shader_20
    VsDamaged,          // shader_21
    PsHudHdr10,         // shader_22
    VsHudHdr10,         // shader_23
    PsHud,              // shader_24
    VsHud,              // shader_25
    CsHudDepth,         // shader_26
    Count
};

enum class PsoKind : uint8_t {
    None = 0,
    SuitSolid,
    SuitForming,
    SuitDamaged,
    SuitFormingShell,
    SuitShadowSolid,
    SuitShadowForming,
    SuitImpactSpark,
    SuitRepairSpark,
    PresentComposite,
    HudMain,
    HudHdr10,
    CsVfxComposite,
    CsHudDepth,
    CsNoop,
};

// -----------------------------------------------------------------------------
// COM objects
// -----------------------------------------------------------------------------

struct Device;
struct Factory;
struct SwapChain;
struct CommandQueue;
struct CommandAllocator;
struct CommandList;
struct DescriptorHeap;
struct Resource;
struct Fence;
struct RootSignature;
struct PipelineState;

enum class DescKind : uint32_t { None = 0, Cbv, Srv, Uav, Rtv, Dsv, Sampler };

struct Descriptor {
    DescKind kind;
    uint32_t format;
    Resource* res;
    uint64_t gpu_va;
    uint32_t elem_stride;
    uint32_t elem_count;
    uint32_t remain;
};

struct Factory {
    void** vtable;
    uint32_t refs;
};

struct Device {
    void** vtable;
    uint32_t refs;
    bool persistent;
};

struct CommandQueue {
    void** vtable;
    uint32_t refs;
    Device* device;
    D3dCmdQueueDesc desc;
    bool persistent;
};

struct SwapChain {
    void** vtable;
    CommandQueue* queue; // MUST stay at offset +0x08 (scanned by VIronMan.asi)
    uint32_t refs;
    uint32_t width;
    uint32_t height;
    uint32_t back_idx;
    uint32_t buffer_count;
    void* hwnd;
    Device* device;
    bool is_main;
    Resource* own_buffers[kBackBuffers];
};
static_assert(offsetof(SwapChain, queue) == 0x08, "SwapChain::queue must be at +0x08");

struct CommandAllocator {
    void** vtable;
    uint32_t refs;
    Device* device;
    uint32_t type;
};

struct Resource {
    void** vtable;
    uint32_t refs;
    Device* device;
    D3dResourceDesc desc;
    uint8_t* data;
    size_t data_size;
    uint32_t width;
    uint32_t height;
    uint32_t row_pitch;
    uint32_t bpp;
    bool is_rt;
    bool is_ds;
    bool persistent;
    uint64_t upload_gen;
};

struct DescriptorHeap {
    void** vtable;
    uint32_t refs;
    Device* device;
    D3dHeapDesc desc;
    Descriptor* slots;
};

struct Fence {
    void** vtable;
    uint32_t refs;
    Device* device;
    uint64_t completed;
    uint64_t wait_value;
    void* wait_event;
};

struct RootSignature {
    void** vtable;
    uint32_t refs;
    Device* device;
};

struct PipelineState {
    void** vtable;
    uint32_t refs;
    Device* device;
    PsoKind kind;
    ShaderId vs_id;
    ShaderId ps_id;
    ShaderId cs_id;
    uint8_t num_render_targets;
    uint8_t cull_mode;
    bool front_ccw;
    bool blend_enable;
    bool additive_blend;
    bool depth_enable;
    uint8_t depth_func;
};

// -----------------------------------------------------------------------------
// Command list & execution state
// -----------------------------------------------------------------------------

enum class RootKind : uint8_t { None = 0, Cbv, Srv, Uav, Table, Constants };

struct RootParam {
    RootKind kind;
    uint64_t val;
    uint32_t const_count;
    uint32_t consts[kMaxRootConsts];
};

enum class CmdOp : uint8_t {
    SetPso,
    SetGfxRootSig,
    SetComputeRootSig,
    SetGfxRootTable,
    SetComputeRootTable,
    SetGfxRootCbv,
    SetComputeRootCbv,
    SetGfxRootSrv,
    SetComputeRootSrv,
    SetGfxRootUav,
    SetComputeRootUav,
    SetGfxRootConst,
    SetComputeRootConst,
    SetGfxRootConsts,
    SetComputeRootConsts,
    SetViewport,
    SetScissor,
    SetTopology,
    SetVB,
    SetIB,
    SetRenderTargets,
    ClearRTV,
    ClearDSV,
    CopyBuffer,
    CopyTexture,
    CopyResource,
    DrawInstanced,
    DrawIndexed,
    Dispatch,
};

struct Cmd {
    CmdOp op;
    union {
        struct { PipelineState* pso; } set_pso;
        struct { RootSignature* rs; } set_rs;
        struct { uint32_t slot; uint64_t val; } root_val;
        struct { uint32_t slot, offset, count; uint32_t data[kMaxRootConsts]; } root_consts;
        struct { D3dViewport vp; } vp;
        struct { D3dRect rect; } scissor;
        struct { uint32_t topo; } topo;
        struct { D3dVertexBufferView view; } vb;
        struct { D3dIndexBufferView view; } ib;
        struct { uint32_t num_rtvs; uint64_t rtv0; uint64_t dsv; } set_rt;
        struct { uint64_t rtv; float color[4]; } clear_rtv;
        struct { uint64_t dsv; float depth; } clear_dsv;
        struct { Resource* dst; uint64_t dst_off; Resource* src; uint64_t src_off; uint64_t bytes; } copy_buf;
        struct {
            D3dTextureCopyLocation dst;
            uint32_t dst_x, dst_y, dst_z;
            D3dTextureCopyLocation src;
            bool has_box;
            D3dBox box;
        } copy_tex;
        struct { Resource* dst; Resource* src; } copy_res;
        struct { uint32_t vert_count, inst_count, start_vert, start_inst; } draw;
        struct { uint32_t idx_count, inst_count, start_idx; int32_t base_vert; uint32_t start_inst; } draw_idx;
        struct { uint32_t x, y, z; } dispatch;
    };
};

struct CommandList {
    void** vtable;
    uint32_t refs;
    Device* device;
    uint32_t type;
    Cmd* cmds;
    uint32_t cmd_count;
    uint32_t cmd_cap;
    PipelineState* init_pso;
};

struct ExecState {
    PipelineState* pso;
    D3dViewport vp;
    bool has_vp;
    D3dRect scissor;
    bool has_scissor;
    uint32_t topology;
    D3dVertexBufferView vb0;
    D3dIndexBufferView ib;
    Resource* rtv0;
    Resource* dsv;
    RootParam gfx_root[kMaxRootParams];
    RootParam compute_root[kMaxRootParams];
};

// -----------------------------------------------------------------------------
// Deferred tile-binned FramePacket (snapshotted on game thread, read by workers)
// -----------------------------------------------------------------------------

constexpr uint32_t kMaxSuitCBs     = 16;
constexpr uint32_t kMaxBoneSets    = 4;
constexpr uint32_t kMaxShadowDraws = 16;
constexpr uint32_t kMaxSuitDraws   = 32;
constexpr uint32_t kMaxSparkDraws  = 16;
constexpr uint32_t kMaxHudDraws    = 16;
constexpr uint32_t kMaxImpacts     = 24;

struct SuitDrawRecord {
    PsoKind kind;
    uint8_t cull_mode;
    bool front_ccw;
    bool has_vp;
    bool has_scissor;
    D3dViewport vp;
    D3dRect scissor;
    uint64_t vb_va;
    uint32_t vb_size;
    uint32_t vb_stride;
    uint64_t ib_va;
    uint32_t ib_size;
    uint32_t ib_format;
    uint32_t idx_count;
    uint32_t inst_count;
    uint32_t start_idx;
    int32_t base_vert;
    uint32_t start_inst;
    uint32_t cb_idx;
    uint32_t bone_idx;
    Resource* target_rt;
};

struct SparkDrawRecord {
    PsoKind kind;
    bool has_vp;
    bool has_scissor;
    D3dViewport vp;
    D3dRect scissor;
    uint32_t cb_idx;
    uint32_t bone_idx;
    uint64_t vb_va;
    uint32_t vb_size;
    uint32_t vb_stride;
    uint32_t vert_count;
    uint32_t inst_count;
    uint32_t start_vert;
    uint32_t start_inst;
    uint32_t impact_count;
    float impacts[kMaxImpacts * 16]; // 4 float4s per impact (pos, prev_pos, norm/seed, vel/scale)
};

struct VfxDispatchRecord {
    bool active;
    uint32_t cb_idx;
    uint32_t width;
    uint32_t height;
};

struct CompositeRecord {
    bool active;
    uint32_t cb_idx;
    Resource* dst_rt;
};

struct HudDrawRecord {
    HudCB cb;
    bool has_vp;
    bool has_scissor;
    D3dViewport vp;
    D3dRect scissor;
    Resource* atlas_res;
    uint64_t atlas_upload_gen;
    uint32_t vb_off;
    uint32_t vb_count;
    uint32_t ib_off;
    uint32_t idx_count;
    int32_t base_vert;
    Resource* dst_rt;
};

struct FramePacket {
    Resource* output_rt;
    uint32_t width;
    uint32_t height;
    bool clear_output;
    float clear_color[4];
    bool has_dsv_clear;
    float dsv_clear_depth;
    bool is_main_overlay;

    uint32_t suit_cb_count;
    uint64_t suit_cb_vas[kMaxSuitCBs];
    SuitCB suit_cbs[kMaxSuitCBs];

    uint32_t bone_set_count;
    uint64_t bone_set_vas[kMaxBoneSets];
    alignas(16) float bone_sets[kMaxBoneSets][256 * 12];

    uint32_t shadow_draw_count;
    SuitDrawRecord shadow_draws[kMaxShadowDraws];

    uint32_t suit_draw_count;
    SuitDrawRecord suit_draws[kMaxSuitDraws];

    uint32_t spark_draw_count;
    SparkDrawRecord spark_draws[kMaxSparkDraws];

    VfxDispatchRecord vfx;
    CompositeRecord composite;

    uint32_t hud_draw_count;
    HudDrawRecord hud_draws[kMaxHudDraws];

    HudVertex* hud_verts;
    uint32_t hud_vert_count;
    uint32_t hud_vert_cap;

    uint32_t* hud_indices;
    uint32_t hud_index_count;
    uint32_t hud_index_cap;

    bool has_draws() const {
        return suit_draw_count > 0 || spark_draw_count > 0 || vfx.active || hud_draw_count > 0;
    }

    bool has_nonzero_clear() const {
        return clear_output && (clear_color[0] > 0.001f || clear_color[1] > 0.001f ||
                                clear_color[2] > 0.001f || clear_color[3] > 0.001f);
    }

    bool has_work() const {
        return has_draws() || clear_output;
    }
};

// -----------------------------------------------------------------------------
// Per-worker L2-cache-resident 64x64 tile scratch (112 KB per worker)
// -----------------------------------------------------------------------------

struct alignas(64) WorkerTileBuf {
    alignas(64) float hdr_r[kTileSize * kTileSize];
    alignas(64) float hdr_g[kTileSize * kTileSize];
    alignas(64) float hdr_b[kTileSize * kTileSize];
    alignas(64) float hdr_a[kTileSize * kTileSize];
    alignas(64) float depth[kTileSize * kTileSize + 4];   // +4 guard for branchless 4-wide SSE blend at tile edge
    alignas(64) uint32_t vis_id[kTileSize * kTileSize + 4];
    alignas(64) uint32_t bary[kTileSize * kTileSize + 4]; // packed u16 b0 | (u16 b1 << 16)
    alignas(64) uint32_t rgba[kTileSize * kTileSize];
};

// -----------------------------------------------------------------------------
// Fast scalar & SIMD helpers
// -----------------------------------------------------------------------------

inline bool is_finite_f(float x) {
    uint32_t bits;
    memcpy(&bits, &x, 4);
    return (bits & 0x7f800000u) != 0x7f800000u;
}
inline uint32_t clamp_u8(int v) { return static_cast<uint32_t>(v < 0 ? 0 : v > 255 ? 255 : v); }
inline uint32_t clamp_f_u8(float v) {
    if (!(v > 0.0f)) return 0u;
    if (v >= 1.0f) return 255u;
    return static_cast<uint32_t>(v * 255.0f + 0.5f);
}
inline float clamp01(float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); }
inline float fast_abs(float v) { return v < 0.0f ? -v : v; }
inline float fast_min(float a, float b) { return a < b ? a : b; }
inline float fast_max(float a, float b) { return a > b ? a : b; }
inline int fast_floor_i(float x) {
    return _mm_cvtss_si32(_mm_floor_ss(_mm_setzero_ps(), _mm_set_ss(x)));
}
inline int fast_ceil_i(float x) {
    return _mm_cvtss_si32(_mm_ceil_ss(_mm_setzero_ps(), _mm_set_ss(x)));
}

// Clamps a float AABB strictly in float before converting to int32 (zero NaN/Inf/INT_MAX UB).
// Pixel-center coverage mode: [ceil(min - 0.5), floor(max - 0.5) + 1).
inline bool clip_bbox_centers(float min_x, float min_y, float max_x, float max_y,
                              int32_t clip_x0, int32_t clip_y0, int32_t clip_x1, int32_t clip_y1,
                              int32_t& out_x0, int32_t& out_y0, int32_t& out_x1, int32_t& out_y1) {
    if (clip_x0 >= clip_x1 || clip_y0 >= clip_y1) return false;
    if (!(min_x <= max_x && min_y <= max_y)) return false;
    const float fx0 = static_cast<float>(clip_x0);
    const float fy0 = static_cast<float>(clip_y0);
    const float fx1 = static_cast<float>(clip_x1);
    const float fy1 = static_cast<float>(clip_y1);
    if (max_x < fx0 + 0.5f || min_x > fx1 - 0.5f || max_y < fy0 + 0.5f || min_y > fy1 - 0.5f) return false;
    const float cx0 = min_x < fx0 ? fx0 : min_x;
    const float cy0 = min_y < fy0 ? fy0 : min_y;
    const float cx1 = max_x > fx1 ? fx1 : max_x;
    const float cy1 = max_y > fy1 ? fy1 : max_y;
    int32_t x0 = fast_ceil_i(cx0 - 0.5f);
    int32_t y0 = fast_ceil_i(cy0 - 0.5f);
    int32_t x1 = fast_floor_i(cx1 - 0.5f) + 1;
    int32_t y1 = fast_floor_i(cy1 - 0.5f) + 1;
    if (x0 < clip_x0) x0 = clip_x0;
    if (y0 < clip_y0) y0 = clip_y0;
    if (x1 > clip_x1) x1 = clip_x1;
    if (y1 > clip_y1) y1 = clip_y1;
    if (x0 >= x1 || y0 >= y1) return false;
    out_x0 = x0; out_y0 = y0; out_x1 = x1; out_y1 = y1;
    return true;
}

// Inclusive pixel bbox mode: [floor(min), ceil(max)), clamped strictly in float before int32 conversion.
inline bool clip_bbox_inclusive(float min_x, float min_y, float max_x, float max_y,
                                int32_t clip_x0, int32_t clip_y0, int32_t clip_x1, int32_t clip_y1,
                                int32_t& out_x0, int32_t& out_y0, int32_t& out_x1, int32_t& out_y1) {
    if (clip_x0 >= clip_x1 || clip_y0 >= clip_y1) return false;
    if (!(min_x <= max_x && min_y <= max_y)) return false;
    const float fx0 = static_cast<float>(clip_x0);
    const float fy0 = static_cast<float>(clip_y0);
    const float fx1 = static_cast<float>(clip_x1);
    const float fy1 = static_cast<float>(clip_y1);
    if (max_x <= fx0 || min_x >= fx1 || max_y <= fy0 || min_y >= fy1) return false;
    const float cx0 = min_x < fx0 ? fx0 : min_x;
    const float cy0 = min_y < fy0 ? fy0 : min_y;
    const float cx1 = max_x > fx1 ? fx1 : max_x;
    const float cy1 = max_y > fy1 ? fy1 : max_y;
    int32_t x0 = fast_floor_i(cx0);
    int32_t y0 = fast_floor_i(cy0);
    int32_t x1 = fast_ceil_i(cx1);
    int32_t y1 = fast_ceil_i(cy1);
    if (x0 < clip_x0) x0 = clip_x0;
    if (y0 < clip_y0) y0 = clip_y0;
    if (x1 > clip_x1) x1 = clip_x1;
    if (y1 > clip_y1) y1 = clip_y1;
    if (x0 >= x1 || y0 >= y1) return false;
    out_x0 = x0; out_y0 = y0; out_x1 = x1; out_y1 = y1;
    return true;
}
inline float fast_sqrt(float x) { return _mm_cvtss_f32(_mm_sqrt_ss(_mm_set_ss(x))); }
inline float fast_rsqrt(float x) {
    const __m128 vx = _mm_set_ss(x);
    const float r = _mm_cvtss_f32(_mm_rsqrt_ss(vx));
    return r * (1.5f - 0.5f * x * r * r);
}
inline float fast_rcp(float x) {
    const float r = _mm_cvtss_f32(_mm_rcp_ss(_mm_set_ss(x)));
    return r * (2.0f - x * r);
}

// Fast expf approximation (~1e-4 max relative error on [-80, 10])
inline float fast_expf(float x) {
    if (!(x >= -80.0f)) return 0.0f;
    if (x > 80.0f) x = 80.0f;
    const float t = x * 1.4426950408889634f;
    const int n = fast_floor_i(t);
    const float f = t - static_cast<float>(n);
    const float p = 1.0f + f * (0.69314718f + f * (0.24022650f + f * (0.05550411f + f * 0.00961813f)));
    uint32_t bits = static_cast<uint32_t>(n + 127) << 23;
    float pow2n;
    memcpy(&pow2n, &bits, 4);
    return p * pow2n;
}

// Fast exact-grade sRGB OETF matching shader_11:
// t <= 0.003084 ? t * 13.116751 : 1.055 * (t * 1.015228)^(1/2.4) - 0.055
inline float linear_to_srgb_shader11(float t) {
    if (t <= 0.0f) return 0.0f;
    if (t >= 1.0f) return 1.0f;
    if (t <= 0.003084f) return t * 13.116751f;
    const float x = t * 1.015228f;
    // x^(5/12) via sqrt & cbrt-free fast rational approximation or powf
    // Use fast sqrt + 2 Newton steps for x^(1/2.4) = x^(5/12): accurate to <0.5/255
    // sqrt(x) = x^(6/12), x^(5/12) = sqrt(x) * x^(-1/12). Use exp2(log2(x)*0.41666667f):
    uint32_t xi;
    memcpy(&xi, &x, 4);
    const float lg = (static_cast<float>(static_cast<int32_t>(xi >> 23) - 127));
    uint32_t mi = (xi & 0x007fffffu) | 0x3f800000u;
    float m;
    memcpy(&m, &mi, 4);
    // minimax log2(m) on [1, 2)
    const float y = (m - 1.0f) / (m + 1.0f);
    const float y2 = y * y;
    const float log2_m = y * (2.88539008f + y2 * (0.96179669f + y2 * 0.57707802f));
    const float p = (lg + log2_m) * 0.41666667f;
    const int pn = fast_floor_i(p);
    const float pf = p - static_cast<float>(pn);
    const float e = 1.0f + pf * (0.69314718f + pf * (0.24022650f + pf * (0.05550411f + pf * 0.00961813f)));
    uint32_t ebits = static_cast<uint32_t>(pn + 127) << 23;
    float pow2p;
    memcpy(&pow2p, &ebits, 4);
    return clamp01(1.055f * (e * pow2p) - 0.055f);
}

// Shader_11 exponential tonemap + sRGB OETF -> [0..255]
inline uint32_t tonemap_srgb_u8(float c) {
    if (c <= 0.0f) return 0u;
    const float clamped = c > 80.0f ? 80.0f : c;
    const float t = 1.0f - fast_expf(-clamped);
    return clamp_f_u8(linear_to_srgb_shader11(t));
}

inline uint32_t pack_pargb(uint32_t r, uint32_t g, uint32_t b, uint32_t a) {
    return (a << 24) | (r << 16) | (g << 8) | b;
}

__attribute__((always_inline)) inline uint32_t mul255(uint32_t a, uint32_t b) {
    const uint32_t t = a * b + 128u;
    return (t + (t >> 8)) >> 8;
}

// True premultiplied alpha blend (ONE, INV_SRC_ALPHA) with ZERO dark-halo clamp.
__attribute__((always_inline)) inline uint32_t blend_premul_over(
    uint32_t dst, uint32_t sr, uint32_t sg, uint32_t sb, uint32_t sa) {
    if ((sr | sg | sb | sa) == 0u) return dst;
    uint32_t out_r = sr, out_g = sg, out_b = sb, out_a = sa;
    if (dst != 0u && sa < 255u) {
        const uint32_t inv = 255u - sa;
        out_r += mul255((dst >> 16) & 255u, inv);
        out_g += mul255((dst >> 8) & 255u, inv);
        out_b += mul255(dst & 255u, inv);
        out_a += mul255(dst >> 24, inv);
        if (out_r > 255u) out_r = 255u;
        if (out_g > 255u) out_g = 255u;
        if (out_b > 255u) out_b = 255u;
        if (out_a > 255u) out_a = 255u;
    }
    return (out_a << 24) | (out_r << 16) | (out_g << 8) | out_b;
}

inline uint16_t f32_to_f16(float f) {
    uint32_t x;
    memcpy(&x, &f, 4);
    const uint32_t sign = (x >> 16) & 0x8000u;
    const int32_t exp = static_cast<int32_t>((x >> 23) & 0xffu) - 127;
    const uint32_t mant = x & 0x7fffffu;
    if (exp > 15) return static_cast<uint16_t>(sign | 0x7bffu);
    if (exp < -14) return static_cast<uint16_t>(sign);
    return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp + 15) << 10) | (mant >> 13));
}

inline uint64_t fnv1a64(const void* data, size_t len) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < len; i++) {
        h ^= p[i];
        h *= 0x100000001b3ull;
    }
    return h;
}

// -----------------------------------------------------------------------------
// Cross-module globals & entry points
// -----------------------------------------------------------------------------

extern Device g_main_device;
extern CommandQueue g_main_queue;
extern SwapChain g_main_swapchain;
extern Resource g_backbuffers[kBackBuffers];
extern bool g_main_inited;
extern bool g_hook_ready;
extern void* g_swapchain_vtable[40];
extern void* g_orig_present;
extern void* g_orig_present1;
extern void* g_orig_resize1;

extern void* g_factory_vtable[28];
extern void* g_device_vtable[44];
extern void* g_queue_vtable[19];
extern void* g_alloc_vtable[9];
extern void* g_cmdlist_vtable[60];
extern void* g_heap_vtable[11];
extern void* g_resource_vtable[15];
extern void* g_fence_vtable[11];
extern void* g_rootsig_vtable[8];
extern void* g_pso_vtable[8];

// d3d12_com.cpp
void init_swapchain_vtable();
void init_main_overlay();
void sync_main_overlay_resolution();
bool fallback_main_overlay_resolution();
void reset_main_overlay_resolution_state();
bool ensure_resource_data(Resource* r);
void resource_addref(Resource* r);
void resource_release(Resource* r);
ShaderId identify_shader(const void* bytecode, size_t len);
PsoKind classify_gfx_pso(const D3dGraphicsPsoDesc* d, ShaderId& out_vs, ShaderId& out_ps);
PsoKind classify_compute_pso(const D3dComputePsoDesc* d, ShaderId& out_cs);
void signal_event(void* h);
void* game_hwnd();

// d3d12_cmd.cpp
void replay_cmdlist(CommandList* cl);
FramePacket& staging_packet();
void reset_packet(FramePacket& pkt);
void free_packet_buffers(FramePacket& pkt);
void flush_pending_for_resource(Resource* r);

// d3d12_audit.cpp — Mod-agnostic D3D12 COM / DXBC Shader / Render Parity Auditor
// Compact summary counters are always cheap (~1 relaxed inc on cold/draw boundaries);
// verbose per-call/per-draw trace logging is gated OFF by default (zero overhead).
enum class AuditParity : uint8_t {
    Exact = 0,
    Approx,
    Partial,
    Skipped,
    Unknown
};

enum class AuditStubId : uint8_t {
    GenericOk = 0,
    GenericVoid,
    GenericNotImpl,
    DxgiNotFound,
    ClResourceBarrier,
    ClSetDescHeaps,
    ClClearUav,
    ClResolveSubres,
    ClExecIndirect,
    ClBlendStencil,
    ClQueryOrEvent,
    ClOtherVoid,
    ClOtherOk,
    Count
};

struct SuitAuditSnap {
    float sun_w;
    float form_z;
    float part_z;
    float tol_m;
    float live_env_luma;
    uint8_t standalone_reactor;
    uint8_t live_ibl;
    uint8_t active_jets;
    uint8_t veil_active;
    uint8_t cone_active;
    uint8_t sea_active;
    uint8_t bloom_tiles;
    uint8_t _pad;
    uint16_t spark_quads;
    float jet_r[4];
    float jet_len[4];
    uint32_t z_tested_px;
    uint32_t z_culled_px;
};

struct HudAuditSnap {
    uint32_t mode_fallback_px[9]; // 0=other, 1=beam, 2=sil, 3=crisp, 4=sdf_box, 5=sdf_glyph, 6=solid, 7=rad, 8=qglow
    uint32_t q_pos_prims;
    uint32_t q_pos_px;
};

void d3d12_set_audit_verbose(bool enabled);
bool d3d12_get_audit_verbose();
void d3d12_audit_probe_config();
void d3d12_audit_reset();
void audit_com_impl();
void audit_com_stub(AuditStubId id);
void audit_shader_created(ShaderId id, uint64_t hash);
void audit_shader_used(const PipelineState* pso);
void audit_copy_skipped_bb();
void audit_empty_present();
void audit_acquire_fail();
void audit_get_com_counts(uint64_t& out_impl, uint64_t& out_stub, uint32_t& out_notimpl);
uint64_t audit_get_shader_draws(ShaderId id);
uint32_t audit_get_unknown_shaders();
void audit_format_depth_line(const SuitAuditSnap& s, const char* zdiag,
                             uint32_t empty_p, uint32_t acq_fail,
                             char* out, size_t cap);
void audit_format_coverage_line(const SuitAuditSnap& s, const HudAuditSnap& h,
                                char* out, size_t cap);
void audit_format_shader_line(char* out, size_t cap);
void audit_format_vfx_hud_line(const SuitAuditSnap& s, const HudAuditSnap& h,
                               char* out, size_t cap);

// d3d12_suit.cpp
struct SuitFrameState;
bool suit_ensure_storage(uint32_t max_verts, uint32_t max_tris, uint32_t num_workers);
void suit_free_storage();
void suit_prepare_frame(const FramePacket& pkt, uint32_t num_workers);
void suit_run_skin_worker(const FramePacket& pkt, uint32_t worker_id, uint32_t num_workers);
void suit_run_bin_worker(const FramePacket& pkt, uint32_t worker_id, uint32_t num_workers);
void suit_merge_shadows(uint32_t num_workers);
bool suit_tile_has_work(uint32_t tile_idx, uint32_t num_workers);
void suit_raster_tile(const FramePacket& pkt, uint32_t tx, uint32_t ty,
                      uint32_t num_workers, WorkerTileBuf& buf, bool write_rgba);
float suit_get_sun_w();
void suit_get_audit_snap(SuitAuditSnap& out);

// d3d12_hud.cpp
bool hud_ensure_storage(uint32_t max_quads, uint32_t num_workers);
void hud_free_storage();
void hud_prepare_frame(const FramePacket& pkt, uint32_t num_workers);
void hud_run_bin_worker(const FramePacket& pkt, uint32_t worker_id, uint32_t num_workers);
bool hud_tile_has_work(uint32_t tile_idx, uint32_t num_workers);
void hud_raster_tile(const FramePacket& pkt, uint32_t tx, uint32_t ty,
                     uint32_t num_workers, WorkerTileBuf& buf);
void hud_invalidate_tile_cache();
void hud_invalidate_tile(uint32_t tile_idx);
void hud_get_stats(uint32_t& out_quads, uint32_t& out_tris,
                   uint32_t& out_hits, uint32_t& out_misses,
                   uint32_t& out_qgen_px, uint32_t& out_tri_px);
void hud_get_audit_snap(HudAuditSnap& out);
bool hud_tile_unchanged(const FramePacket& pkt, uint32_t tile_idx, uint32_t num_workers, bool& out_nonempty);
void hud_tile_commit_cache(uint32_t tile_idx, bool nonempty);

// d3d12_present.cpp
struct LastFramePerf {
    uint64_t worker_ticks;
    uint64_t skin_ticks;
    uint64_t bin_ticks;
    uint64_t suit_ticks;
    uint64_t hud_ticks;
    uint64_t bc7_ticks;
    uint32_t hud_quads;
    uint32_t hud_tris;
    uint32_t hud_hits;
    uint32_t hud_misses;
    uint32_t hud_qgen_px;
    uint32_t hud_tri_px;
    uint32_t num_workers;
};
void present_get_last_perf(LastFramePerf& out);
VP_MS int32_t sc_present(SwapChain* self, uint32_t sync, uint32_t flags);
VP_MS int32_t sc_present1(SwapChain* self, uint32_t sync, uint32_t flags, const void* params);
void present_wait_idle();
bool present_is_busy();
void present_execute_sync(FramePacket& pkt);
void present_shutdown();
void present_once_entry();
void present_frame_entry();
void present_forget_entry(const Gone& g);

// Exported COM factories (wired in port/pe/win_d3d12.cpp)
int32_t api_CreateDXGIFactory(const ComGuid* riid, void** ppFactory);
int32_t api_CreateDXGIFactory1(const ComGuid* riid, void** ppFactory);
int32_t api_CreateDXGIFactory2(uint32_t flags, const ComGuid* riid, void** ppFactory);
int32_t api_D3D12CreateDevice(void* adapter, uint32_t min_level, const ComGuid* riid, void** ppDevice);
int32_t api_D3D12GetDebugInterface(const ComGuid* riid, void** ppv);

} // namespace d3d12
} // namespace pe
} // namespace vp
