// VIModLoader. Copyright (C) 2026 flashierpeak. GPL-3.0: see LICENSE.
// https://github.com/flashierpeak/VIModLoader
#include "d3d12_internal.h"

#include "host_api.h"
#include "../win.h"
#include "../win_gdi.h"

namespace vp {
namespace pe {
namespace d3d12 {

Device g_main_device{};
CommandQueue g_main_queue{};
SwapChain g_main_swapchain{};
Resource g_backbuffers[kBackBuffers]{};
bool g_main_inited = false;
bool g_hook_ready = false;

void* g_swapchain_vtable[40]{};
void* g_orig_present = nullptr;
void* g_orig_present1 = nullptr;
void* g_orig_resize1 = nullptr;

namespace {

VP_MS int32_t stub_ok() { audit_com_stub(AuditStubId::GenericOk); return kOk; }
VP_MS int32_t stub_notimpl() { audit_com_stub(AuditStubId::GenericNotImpl); return kNotImpl; }
VP_MS int32_t stub_dxgi_not_found() { audit_com_stub(AuditStubId::DxgiNotFound); return kDxgiNotFound; }
VP_MS uint32_t stub_zero_u32() { audit_com_stub(AuditStubId::GenericOk); return 0; }
VP_MS uint32_t stub_one_u32() { audit_com_stub(AuditStubId::GenericOk); return 1; }
VP_MS void stub_void() { audit_com_stub(AuditStubId::GenericVoid); }

template <class T>
VP_MS int32_t generic_qi(T* self, const ComGuid*, void** ppv) {
    if (!ppv) return kBadArg;
    __atomic_add_fetch(&self->refs, 1u, __ATOMIC_RELAXED);
    *ppv = self;
    return kOk;
}

template <class T>
VP_MS uint32_t generic_addref(T* self) {
    return __atomic_add_fetch(&self->refs, 1u, __ATOMIC_RELAXED);
}

template <class T>
VP_MS uint32_t generic_release(T* self) {
    const uint32_t r = __atomic_sub_fetch(&self->refs, 1u, __ATOMIC_ACQ_REL);
    if (r == 0) free(self);
    return r;
}

template <class T>
VP_MS int32_t child_get_device(T* self, const ComGuid*, void** ppv) {
    if (!ppv) return kBadArg;
    Device* const d = self->device ? self->device : &g_main_device;
    __atomic_add_fetch(&d->refs, 1u, __ATOMIC_RELAXED);
    *ppv = d;
    return kOk;
}

// -----------------------------------------------------------------------------
// DXBC chunk inspection (fallback when shader hash is unknown)
// -----------------------------------------------------------------------------

bool dxbc_chunk(const void* blob, size_t len, const char tag[4], const uint8_t** out, uint32_t* out_size) {
    if (!blob || len < 36) return false;
    const uint8_t* const p = static_cast<const uint8_t*>(blob);
    if (memcmp(p, "DXBC", 4) != 0) return false;
    uint32_t total = 0, count = 0;
    memcpy(&total, p + 24, 4);
    memcpy(&count, p + 28, 4);
    if (total > len || count > 64 || 32 + count * 4 > len) return false;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t off = 0;
        memcpy(&off, p + 32 + i * 4, 4);
        if (off + 8 > total) continue;
        if (memcmp(p + off, tag, 4) == 0) {
            uint32_t sz = 0;
            memcpy(&sz, p + off + 4, 4);
            if (off + 8 + sz <= total) {
                *out = p + off + 8;
                *out_size = sz;
                return true;
            }
        }
    }
    return false;
}

bool dxbc_isgn_has(const void* blob, size_t len, const char* semantic) {
    const uint8_t* c = nullptr;
    uint32_t csz = 0;
    if (!dxbc_chunk(blob, len, "ISGN", &c, &csz) || csz < 8) return false;
    uint32_t count = 0;
    memcpy(&count, c, 4);
    if (count > 64 || 8 + count * 24 > csz) return false;
    const size_t want = strlen(semantic);
    for (uint32_t i = 0; i < count; i++) {
        uint32_t name_off = 0;
        memcpy(&name_off, c + 8 + i * 24, 4);
        if (name_off < csz && name_off + want < csz) {
            if (memcmp(c + name_off, semantic, want) == 0 && c[name_off + want] == '\0') return true;
        }
    }
    return false;
}

uint32_t dxbc_isgn_count(const void* blob, size_t len) {
    const uint8_t* c = nullptr;
    uint32_t csz = 0;
    if (!dxbc_chunk(blob, len, "ISGN", &c, &csz) || csz < 8) return 0;
    uint32_t count = 0;
    memcpy(&count, c, 4);
    return count;
}

bool dxbc_rdef_has_binding(const void* blob, size_t len, const char* name) {
    const uint8_t* c = nullptr;
    uint32_t csz = 0;
    if (!dxbc_chunk(blob, len, "RDEF", &c, &csz) || csz < 28) return false;
    uint32_t rb_cnt = 0, rb_off = 0;
    uint16_t ver = 0;
    memcpy(&rb_cnt, c + 8, 4);
    memcpy(&rb_off, c + 12, 4);
    memcpy(&ver, c + 16, 2);
    const uint32_t stride = (ver >= 0x0501u) ? 40u : 32u;
    if (rb_cnt > 128 || rb_off + rb_cnt * stride > csz) return false;
    const size_t want = strlen(name);
    for (uint32_t i = 0; i < rb_cnt; i++) {
        uint32_t nm_off = 0;
        memcpy(&nm_off, c + rb_off + i * stride, 4);
        if (nm_off < csz && nm_off + want < csz) {
            if (memcmp(c + nm_off, name, want) == 0 && c[nm_off + want] == '\0') return true;
        }
    }
    return false;
}

uint32_t g_last_screen_w = 0;
uint32_t g_last_screen_h = 0;
uint32_t g_oom_cap_h = kConsoleCapH;
bool g_explicit_main_resize = false;

void query_console_resolution(uint32_t& out_w, uint32_t& out_h) {
    float sw = 0.0f, sh = 0.0f;
    host_screen(&sw, &sh);
    if (sw >= static_cast<float>(kMinOverlayW) && sh >= static_cast<float>(kMinOverlayH)) {
        const uint32_t cap_h = g_oom_cap_h ? g_oom_cap_h : kConsoleCapH;
        uint32_t w, h;
        if (sh > static_cast<float>(cap_h)) {
            // Preserve exact TV/monitor aspect ratio while capping vertical resolution cleanly at 1080p
            // (4x fewer pixels & tiles than 4K, 12 MB own_tex instead of 36 MB, GPU-scaled full-screen!)
            h = cap_h;
            w = static_cast<uint32_t>((sw * static_cast<float>(cap_h) / sh) + 0.5f);
        } else {
            w = static_cast<uint32_t>(sw + 0.5f);
            h = static_cast<uint32_t>(sh + 0.5f);
        }
        if (w > kMaxOverlayW) {
            h = static_cast<uint32_t>((static_cast<float>(h) * static_cast<float>(kMaxOverlayW) / static_cast<float>(w)) + 0.5f);
            w = kMaxOverlayW;
        }
        if (h > kMaxOverlayH) h = kMaxOverlayH;
        if (w < kMinOverlayW) w = kMinOverlayW;
        if (h < kMinOverlayH) h = kMinOverlayH;
        out_w = w & ~1u;
        out_h = h & ~1u;
        return;
    }
    const uint32_t cap_h = g_oom_cap_h ? g_oom_cap_h : kConsoleCapH;
    out_h = (cap_h < kDefaultH ? cap_h : kDefaultH) & ~1u;
    out_w = static_cast<uint32_t>((static_cast<float>(out_h) * (16.0f / 9.0f)) + 0.5f) & ~1u;
}

void init_backbuffer_resource(Resource& bb, Device* dev, uint32_t w, uint32_t h, bool persistent) {
    bb.vtable = g_resource_vtable;
    bb.refs = 1;
    bb.device = dev;
    bb.desc = {};
    bb.desc.dimension = kResDimTex2D;
    bb.desc.width = w;
    bb.desc.height = h;
    bb.desc.depth_or_array = 1;
    bb.desc.mip_levels = 1;
    bb.desc.format = kFmtR8G8B8A8Unorm;
    bb.desc.sample_desc = {1, 0};
    bb.desc.flags = kResFlagAllowRT;
    bb.width = w;
    bb.height = h;
    bb.bpp = 4;
    bb.row_pitch = w * 4;
    bb.is_rt = true;
    bb.is_ds = false;
    bb.persistent = persistent;
}

// -----------------------------------------------------------------------------
// SwapChain methods
// -----------------------------------------------------------------------------

VP_MS uint32_t sc_release(SwapChain* self) {
    const uint32_t r = __atomic_sub_fetch(&self->refs, 1u, __ATOMIC_ACQ_REL);
    if (r == 0 && !self->is_main) {
        for (uint32_t i = 0; i < kBackBuffers; i++) {
            if (self->own_buffers[i]) {
                resource_release(self->own_buffers[i]);
                self->own_buffers[i] = nullptr;
            }
        }
        free(self);
    }
    return r;
}

VP_MS int32_t sc_get_device(SwapChain* self, const ComGuid*, void** ppv) {
    if (!ppv) return kBadArg;
    Device* const d = (self && self->device) ? self->device : &g_main_device;
    __atomic_add_fetch(&d->refs, 1u, __ATOMIC_RELAXED);
    *ppv = d;
    return kOk;
}

VP_MS int32_t sc_get_buffer(SwapChain* self, uint32_t idx, const ComGuid*, void** ppv) {
    if (!ppv || !self) return kBadArg;
    init_main_overlay();
    const uint32_t slot = idx % kBackBuffers;
    Resource* bb = nullptr;
    if (self->is_main) {
        sync_main_overlay_resolution();
        bb = &g_backbuffers[slot];
    } else {
        if (!self->own_buffers[slot]) {
            Resource* const r = static_cast<Resource*>(calloc(1, sizeof(Resource)));
            if (!r) return kNoMem;
            const uint32_t w = self->width ? self->width : kDefaultW;
            const uint32_t h = self->height ? self->height : kDefaultH;
            init_backbuffer_resource(*r, self->device ? self->device : &g_main_device, w, h, false);
            self->own_buffers[slot] = r;
        }
        bb = self->own_buffers[slot];
        if (!ensure_resource_data(bb)) return kNoMem;
    }
    // Main overlay backbuffers allocate CPU backing memory lazily (only on Map/GetGPUVA/sync CPU writes),
    // saving 16 MB of PS5 game heap RAM during async overlay rendering!
    resource_addref(bb);
    *ppv = bb;
    return kOk;
}

VP_MS int32_t sc_get_desc(SwapChain* self, DxgiSwapChainDesc* out) {
    if (!out) return kBadArg;
    if (self && self->is_main) sync_main_overlay_resolution();
    memset(out, 0, sizeof(*out));
    out->buffer_desc.width = (self && self->width) ? self->width : kDefaultW;
    out->buffer_desc.height = (self && self->height) ? self->height : kDefaultH;
    out->buffer_desc.refresh_num = 60;
    out->buffer_desc.refresh_den = 1;
    out->buffer_desc.format = kFmtR8G8B8A8Unorm;
    out->sample_desc = {1, 0};
    out->buffer_usage = 0x20u;
    out->buffer_count = (self && self->buffer_count) ? self->buffer_count : kBackBuffers;
    out->output_window = (self && self->hwnd) ? self->hwnd : game_hwnd();
    out->windowed = 1;
    out->swap_effect = 4u;
    return kOk;
}

VP_MS int32_t sc_get_desc1(SwapChain* self, DxgiSwapChainDesc1* out) {
    if (!out) return kBadArg;
    if (self && self->is_main) sync_main_overlay_resolution();
    memset(out, 0, sizeof(*out));
    out->width = (self && self->width) ? self->width : kDefaultW;
    out->height = (self && self->height) ? self->height : kDefaultH;
    out->format = kFmtR8G8B8A8Unorm;
    out->sample_desc = {1, 0};
    out->buffer_usage = 0x20u;
    out->buffer_count = (self && self->buffer_count) ? self->buffer_count : kBackBuffers;
    out->swap_effect = 4u;
    return kOk;
}

VP_MS uint32_t sc_get_current_back_buffer_index(SwapChain* self) {
    return self ? (self->back_idx % kBackBuffers) : 0u;
}

VP_MS int32_t sc_resize_buffers(SwapChain* self, uint32_t count, uint32_t w, uint32_t h, uint32_t, uint32_t) {
    if (!self) return kBadArg;
    present_wait_idle();
    if (count) self->buffer_count = count;
    if (w && h) {
        if (w > kMaxOverlayW) w = kMaxOverlayW;
        if (h > kMaxOverlayH) h = kMaxOverlayH;
        self->width = w;
        self->height = h;
        if (self->is_main) g_explicit_main_resize = true;
        for (uint32_t i = 0; i < kBackBuffers; i++) {
            Resource* bb = self->is_main ? &g_backbuffers[i] : self->own_buffers[i];
            if (!bb) continue;
            if (bb->width != w || bb->height != h) {
                free(bb->data);
                bb->data = nullptr;
                bb->data_size = 0;
                bb->desc.width = w;
                bb->desc.height = h;
                bb->width = w;
                bb->height = h;
                bb->row_pitch = w * 4;
            }
        }
    }
    return kOk;
}

VP_MS int32_t sc_resize_buffers1(SwapChain* self, uint32_t count, uint32_t w, uint32_t h,
                                 uint32_t fmt, uint32_t flags, const uint32_t*, void* const*) {
    return sc_resize_buffers(self, count, w, h, fmt, flags);
}

// -----------------------------------------------------------------------------
// Factory methods
// -----------------------------------------------------------------------------

VP_MS int32_t factory_create_sc_for_hwnd(Factory*, void* pDeviceOrQueue, void* hwnd,
                                         const DxgiSwapChainDesc1* desc, const void*, void*, void** ppSc) {
    if (!ppSc) return kBadArg;
    init_swapchain_vtable();
    init_main_overlay();
    if (!g_main_swapchain.hwnd) g_main_swapchain.hwnd = game_hwnd();
    g_hook_ready = true;

    SwapChain* const sc = static_cast<SwapChain*>(calloc(1, sizeof(SwapChain)));
    if (!sc) return kNoMem;
    sc->vtable = g_swapchain_vtable;
    sc->queue = static_cast<CommandQueue*>(pDeviceOrQueue);
    sc->refs = 1;
    sc->width = (desc && desc->width) ? desc->width : g_main_swapchain.width;
    sc->height = (desc && desc->height) ? desc->height : g_main_swapchain.height;
    sc->buffer_count = (desc && desc->buffer_count) ? desc->buffer_count : kBackBuffers;
    sc->hwnd = hwnd;
    sc->device = (sc->queue && sc->queue->device) ? sc->queue->device : &g_main_device;
    sc->is_main = false;
    *ppSc = sc;
    return kOk;
}

// -----------------------------------------------------------------------------
// Resource methods
// -----------------------------------------------------------------------------

VP_MS uint32_t res_release(Resource* self) {
    const uint32_t r = __atomic_sub_fetch(&self->refs, 1u, __ATOMIC_ACQ_REL);
    if (r == 0 && !self->persistent) {
        // Drain async worker threads before freeing buffer memory (e.g. Jason <-> Lucia VB/IB swap)
        if (self->data && present_is_busy()) present_wait_idle();
        free(self->data);
        free(self);
    }
    return r;
}

VP_MS int32_t res_map(Resource* self, uint32_t, const void*, void** ppData) {
    if (!self) return kBadArg;
    if (self->is_rt || self->is_ds) flush_pending_for_resource(self);
    if (!ensure_resource_data(self)) return kNoMem;
    if (ppData) *ppData = self->data;
    return kOk;
}

VP_MS void res_unmap(Resource*, uint32_t, const void*) {}

VP_MS D3dResourceDesc* res_get_desc(Resource* self, D3dResourceDesc* out) {
    *out = self->desc;
    return out;
}

VP_MS uint64_t res_get_gpu_va(Resource* self) {
    if (!ensure_resource_data(self)) return 0;
    return reinterpret_cast<uint64_t>(self->data);
}

// -----------------------------------------------------------------------------
// DescriptorHeap methods
// -----------------------------------------------------------------------------

VP_MS uint32_t heap_release(DescriptorHeap* self) {
    const uint32_t r = __atomic_sub_fetch(&self->refs, 1u, __ATOMIC_ACQ_REL);
    if (r == 0) {
        free(self->slots);
        free(self);
    }
    return r;
}

VP_MS D3dHeapDesc* heap_get_desc(DescriptorHeap* self, D3dHeapDesc* out) {
    *out = self->desc;
    return out;
}

VP_MS D3dCpuHandle* heap_get_cpu_start(DescriptorHeap* self, D3dCpuHandle* out) {
    out->ptr = reinterpret_cast<uint64_t>(self->slots);
    return out;
}

VP_MS D3dGpuHandle* heap_get_gpu_start(DescriptorHeap* self, D3dGpuHandle* out) {
    out->ptr = reinterpret_cast<uint64_t>(self->slots);
    return out;
}

// -----------------------------------------------------------------------------
// Fence methods
// -----------------------------------------------------------------------------

VP_MS uint64_t fence_get_completed(Fence* self) { return self->completed; }

VP_MS int32_t fence_set_event(Fence* self, uint64_t value, void* hEvent) {
    if (self->completed >= value) {
        signal_event(hEvent);
    } else {
        self->wait_value = value;
        self->wait_event = hEvent;
    }
    return kOk;
}

VP_MS int32_t fence_signal(Fence* self, uint64_t value) {
    if (value > self->completed) self->completed = value;
    if (self->wait_event && self->completed >= self->wait_value) {
        void* const ev = self->wait_event;
        self->wait_event = nullptr;
        signal_event(ev);
    }
    return kOk;
}

// -----------------------------------------------------------------------------
// CommandQueue methods
// -----------------------------------------------------------------------------

VP_MS uint32_t queue_release(CommandQueue* self) {
    const uint32_t r = __atomic_sub_fetch(&self->refs, 1u, __ATOMIC_ACQ_REL);
    if (r == 0 && !self->persistent) free(self);
    return r;
}

VP_MS void queue_execute(CommandQueue*, uint32_t num, CommandList* const* lists) {
    if (!lists) return;
    for (uint32_t i = 0; i < num; i++) replay_cmdlist(lists[i]);
}

VP_MS int32_t queue_signal(CommandQueue*, Fence* fence, uint64_t value) {
    return fence ? fence_signal(fence, value) : kOk;
}

VP_MS int32_t queue_get_ts_freq(CommandQueue*, uint64_t* out) {
    if (out) *out = 1000000000ull;
    return kOk;
}

VP_MS D3dCmdQueueDesc* queue_get_desc(CommandQueue* self, D3dCmdQueueDesc* out) {
    *out = self->desc;
    return out;
}

// -----------------------------------------------------------------------------
// Device methods
// -----------------------------------------------------------------------------

VP_MS uint32_t dev_release(Device* self) {
    const uint32_t r = __atomic_sub_fetch(&self->refs, 1u, __ATOMIC_ACQ_REL);
    if (r == 0 && !self->persistent) free(self);
    return r;
}

VP_MS int32_t dev_create_queue(Device* self, const D3dCmdQueueDesc* desc, const ComGuid*, void** ppv) {
    if (!ppv) return kBadArg;
    CommandQueue* const q = static_cast<CommandQueue*>(calloc(1, sizeof(CommandQueue)));
    if (!q) return kNoMem;
    q->vtable = g_queue_vtable;
    q->refs = 1;
    q->device = self;
    if (desc) q->desc = *desc;
    *ppv = q;
    return kOk;
}

VP_MS int32_t dev_create_alloc(Device* self, uint32_t type, const ComGuid*, void** ppv) {
    if (!ppv) return kBadArg;
    CommandAllocator* const a = static_cast<CommandAllocator*>(calloc(1, sizeof(CommandAllocator)));
    if (!a) return kNoMem;
    a->vtable = g_alloc_vtable;
    a->refs = 1;
    a->device = self;
    a->type = type;
    *ppv = a;
    return kOk;
}

VP_MS int32_t dev_create_gfx_pso(Device* self, const D3dGraphicsPsoDesc* desc, const ComGuid*, void** ppv) {
    audit_com_impl();
    if (!ppv) return kBadArg;
    PipelineState* const p = static_cast<PipelineState*>(calloc(1, sizeof(PipelineState)));
    if (!p) return kNoMem;
    p->vtable = g_pso_vtable;
    p->refs = 1;
    p->device = self;
    p->kind = classify_gfx_pso(desc, p->vs_id, p->ps_id);
    if (desc && desc->vs.bytecode && desc->vs.length >= 36) {
        audit_shader_created(p->vs_id, fnv1a64(desc->vs.bytecode, desc->vs.length));
    }
    if (desc && desc->ps.bytecode && desc->ps.length >= 36) {
        audit_shader_created(p->ps_id, fnv1a64(desc->ps.bytecode, desc->ps.length));
    }
    p->num_render_targets = desc ? static_cast<uint8_t>(desc->num_render_targets) : 0;
    p->cull_mode = (desc && desc->rasterizer.cull_mode) ? static_cast<uint8_t>(desc->rasterizer.cull_mode) : kCullBack;
    p->front_ccw = desc ? (desc->rasterizer.front_ccw != 0) : false;
    p->blend_enable = desc ? (desc->blend_state.rt[0].blend_enable != 0) : false;
    p->additive_blend = desc && p->blend_enable &&
                        desc->blend_state.rt[0].dst_blend == 2 &&
                        desc->blend_state.rt[0].blend_op == 1;
    p->depth_enable = desc ? (desc->depth_stencil.depth_enable != 0) : false;
    p->depth_func = desc ? static_cast<uint8_t>(desc->depth_stencil.depth_func) : 0;
    *ppv = p;
    return kOk;
}

VP_MS int32_t dev_create_compute_pso(Device* self, const D3dComputePsoDesc* desc, const ComGuid*, void** ppv) {
    audit_com_impl();
    if (!ppv) return kBadArg;
    PipelineState* const p = static_cast<PipelineState*>(calloc(1, sizeof(PipelineState)));
    if (!p) return kNoMem;
    p->vtable = g_pso_vtable;
    p->refs = 1;
    p->device = self;
    p->kind = classify_compute_pso(desc, p->cs_id);
    if (desc && desc->cs.bytecode && desc->cs.length >= 36) {
        audit_shader_created(p->cs_id, fnv1a64(desc->cs.bytecode, desc->cs.length));
    }
    *ppv = p;
    return kOk;
}

VP_MS int32_t dev_create_cmdlist(Device* self, uint32_t, uint32_t type, CommandAllocator*, PipelineState* pso,
                                 const ComGuid*, void** ppv) {
    if (!ppv) return kBadArg;
    CommandList* const cl = static_cast<CommandList*>(calloc(1, sizeof(CommandList)));
    if (!cl) return kNoMem;
    cl->vtable = g_cmdlist_vtable;
    cl->refs = 1;
    cl->device = self;
    cl->type = type;
    cl->init_pso = pso;
    *ppv = cl;
    return kOk;
}

VP_MS int32_t dev_check_feature(Device*, uint32_t, void*, uint32_t) { return kOk; }

VP_MS int32_t dev_create_heap(Device* self, const D3dHeapDesc* desc, const ComGuid*, void** ppv) {
    if (!ppv || !desc) return kBadArg;
    DescriptorHeap* const h = static_cast<DescriptorHeap*>(calloc(1, sizeof(DescriptorHeap)));
    if (!h) return kNoMem;
    const uint32_t n = desc->num_descriptors ? desc->num_descriptors : 1;
    h->slots = static_cast<Descriptor*>(calloc(n, sizeof(Descriptor)));
    if (!h->slots) {
        free(h);
        return kNoMem;
    }
    for (uint32_t i = 0; i < n; i++) h->slots[i].remain = n - i;
    h->vtable = g_heap_vtable;
    h->refs = 1;
    h->device = self;
    h->desc = *desc;
    *ppv = h;
    return kOk;
}

VP_MS uint32_t dev_desc_inc_size(Device*, uint32_t) { return static_cast<uint32_t>(sizeof(Descriptor)); }

VP_MS int32_t dev_create_rootsig(Device* self, uint32_t, const void*, size_t, const ComGuid*, void** ppv) {
    if (!ppv) return kBadArg;
    RootSignature* const rs = static_cast<RootSignature*>(calloc(1, sizeof(RootSignature)));
    if (!rs) return kNoMem;
    rs->vtable = g_rootsig_vtable;
    rs->refs = 1;
    rs->device = self;
    *ppv = rs;
    return kOk;
}

VP_MS void dev_create_cbv(Device*, const D3dCbvDesc* desc, D3dCpuHandle dst) {
    if (!dst.ptr) return;
    Descriptor* const d = reinterpret_cast<Descriptor*>(dst.ptr);
    const uint32_t rem = d->remain;
    *d = {};
    d->remain = rem;
    d->kind = DescKind::Cbv;
    if (desc) {
        d->gpu_va = desc->gpu_va;
        d->elem_count = desc->size;
    }
}

VP_MS void dev_create_srv(Device*, Resource* res, const D3dSrvDesc* desc, D3dCpuHandle dst) {
    if (!dst.ptr) return;
    Descriptor* const d = reinterpret_cast<Descriptor*>(dst.ptr);
    const uint32_t rem = d->remain;
    *d = {};
    d->remain = rem;
    d->kind = DescKind::Srv;
    d->res = res;
    if (desc) {
        d->format = desc->format;
        if (desc->dimension == 1) {
            d->elem_stride = desc->buf.stride;
            d->elem_count = desc->buf.num_elems;
        }
    }
    if (res && res->data) d->gpu_va = reinterpret_cast<uint64_t>(res->data);
}

VP_MS void dev_create_uav(Device*, Resource* res, Resource*, const void*, D3dCpuHandle dst) {
    if (!dst.ptr) return;
    Descriptor* const d = reinterpret_cast<Descriptor*>(dst.ptr);
    const uint32_t rem = d->remain;
    *d = {};
    d->remain = rem;
    d->kind = DescKind::Uav;
    d->res = res;
}

VP_MS void dev_create_rtv(Device*, Resource* res, const void*, D3dCpuHandle dst) {
    if (!dst.ptr) return;
    Descriptor* const d = reinterpret_cast<Descriptor*>(dst.ptr);
    const uint32_t rem = d->remain;
    *d = {};
    d->remain = rem;
    d->kind = DescKind::Rtv;
    d->res = res;
}

VP_MS void dev_create_dsv(Device*, Resource* res, const void*, D3dCpuHandle dst) {
    if (!dst.ptr) return;
    Descriptor* const d = reinterpret_cast<Descriptor*>(dst.ptr);
    const uint32_t rem = d->remain;
    *d = {};
    d->remain = rem;
    d->kind = DescKind::Dsv;
    d->res = res;
}

VP_MS void dev_create_sampler(Device*, const void*, D3dCpuHandle dst) {
    if (!dst.ptr) return;
    Descriptor* const d = reinterpret_cast<Descriptor*>(dst.ptr);
    const uint32_t rem = d->remain;
    *d = {};
    d->remain = rem;
    d->kind = DescKind::Sampler;
}

inline void copy_descriptor_slots(Descriptor* dst, const Descriptor* src, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t rem = dst[i].remain;
        dst[i] = src[i];
        dst[i].remain = rem;
    }
}

VP_MS void dev_copy_descs_simple(Device*, uint32_t num, D3dCpuHandle dst, D3dCpuHandle src, uint32_t) {
    if (num && dst.ptr && src.ptr) {
        copy_descriptor_slots(reinterpret_cast<Descriptor*>(dst.ptr),
                              reinterpret_cast<const Descriptor*>(src.ptr), num);
    }
}

VP_MS void dev_copy_descs(Device*, uint32_t ndst, const D3dCpuHandle* dst_starts, const uint32_t* dst_sizes,
                          uint32_t nsrc, const D3dCpuHandle* src_starts, const uint32_t* src_sizes, uint32_t) {
    if (!dst_starts || !src_starts) return;
    uint32_t di = 0, doff = 0, si = 0, soff = 0;
    while (di < ndst && si < nsrc) {
        const uint32_t dlen = dst_sizes ? dst_sizes[di] : 1;
        const uint32_t slen = src_sizes ? src_sizes[si] : 1;
        const uint32_t n = (dlen - doff) < (slen - soff) ? (dlen - doff) : (slen - soff);
        if (n) {
            copy_descriptor_slots(reinterpret_cast<Descriptor*>(dst_starts[di].ptr) + doff,
                                  reinterpret_cast<const Descriptor*>(src_starts[si].ptr) + soff, n);
        }
        doff += n;
        soff += n;
        if (doff >= dlen) { di++; doff = 0; }
        if (soff >= slen) { si++; soff = 0; }
    }
}

VP_MS D3dResAllocInfo* dev_get_alloc_info(Device*, D3dResAllocInfo* out, uint32_t, uint32_t num,
                                          const D3dResourceDesc* descs) {
    uint64_t total = 0;
    for (uint32_t i = 0; i < num && descs; i++) {
        if (descs[i].dimension == kResDimBuffer) {
            total += descs[i].width;
        } else {
            total += descs[i].width * (descs[i].height ? descs[i].height : 1) * format_bpp(descs[i].format);
        }
    }
    out->size = (total + 65535ull) & ~65535ull;
    out->alignment = 65536ull;
    return out;
}

VP_MS D3dHeapProps* dev_get_custom_heap(Device*, D3dHeapProps* out, uint32_t, uint32_t type) {
    *out = {type, 0, 0, 1, 1};
    return out;
}

VP_MS int32_t dev_create_committed(Device* self, const D3dHeapProps*, uint32_t, const D3dResourceDesc* desc,
                                   uint32_t, const void*, const ComGuid*, void** ppv) {
    if (!ppv || !desc) return kBadArg;
    Resource* const r = static_cast<Resource*>(calloc(1, sizeof(Resource)));
    if (!r) return kNoMem;
    r->vtable = g_resource_vtable;
    r->refs = 1;
    r->device = self;
    r->desc = *desc;
    if (desc->dimension == kResDimTex2D) {
        r->width = static_cast<uint32_t>(desc->width);
        r->height = desc->height ? desc->height : 1;
        r->is_ds = (desc->flags & kResFlagAllowDS) != 0 || is_depth_format(desc->format);
        r->is_rt = !r->is_ds && ((desc->flags & (kResFlagAllowRT | kResFlagAllowUAV)) != 0);
        // Exact format BPP everywhere (R16G16B16A16_FLOAT = 8 B/px, R8_UNORM = 1 B/px, etc.)
        r->bpp = format_bpp(desc->format);
        r->row_pitch = r->width * r->bpp;
    } else {
        r->width = static_cast<uint32_t>(desc->width);
        r->height = 1;
        r->bpp = 1;
        r->row_pitch = r->width;
    }
    *ppv = r;
    return kOk;
}

VP_MS int32_t dev_create_fence(Device* self, uint64_t init_val, uint32_t, const ComGuid*, void** ppv) {
    if (!ppv) return kBadArg;
    Fence* const f = static_cast<Fence*>(calloc(1, sizeof(Fence)));
    if (!f) return kNoMem;
    f->vtable = g_fence_vtable;
    f->refs = 1;
    f->device = self;
    f->completed = init_val;
    *ppv = f;
    return kOk;
}

VP_MS void dev_get_footprints(Device*, const D3dResourceDesc* desc, uint32_t, uint32_t num, uint64_t base_off,
                              D3dPlacedFootprint* layouts, uint32_t* num_rows, uint64_t* row_bytes,
                              uint64_t* total_bytes) {
    if (!desc) return;
    const uint32_t bpp = format_bpp(desc->format);
    const uint32_t w = static_cast<uint32_t>(desc->width ? desc->width : 1);
    const uint32_t h = desc->height ? desc->height : 1;
    const uint64_t rb = static_cast<uint64_t>(w) * bpp;
    const uint32_t pitch = static_cast<uint32_t>((rb + 255ull) & ~255ull);
    uint64_t off = base_off;
    for (uint32_t i = 0; i < num; i++) {
        if (layouts) {
            layouts[i].offset = off;
            layouts[i].footprint = {desc->format, w, h, 1, pitch};
        }
        if (num_rows) num_rows[i] = h;
        if (row_bytes) row_bytes[i] = rb;
        off += static_cast<uint64_t>(pitch) * h;
    }
    if (total_bytes) *total_bytes = off - base_off;
}

VP_MS D3dLuid* dev_get_luid(Device*, D3dLuid* out) {
    out->low = 1;
    out->high = 0;
    return out;
}

} // namespace

// -----------------------------------------------------------------------------
// Shader identification (exact FNV-1a-64 hashes for v0.3.1 & 0.3.2RC3 + fallback)
// -----------------------------------------------------------------------------

ShaderId identify_shader(const void* bytecode, size_t len) {
    if (!bytecode || len < 36) return ShaderId::Unknown;
    switch (fnv1a64(bytecode, len)) {
        case 0x1772a3f9aadc09e5ull: return ShaderId::CsIblProject;       // shader_00
        case 0x5f1b2170d59a28ceull: return ShaderId::VsFormingShell;     // shader_01
        case 0xc5a63c80fe092f1dull: return ShaderId::PsForming;          // shader_02
        case 0xc80ce1f38ed98c9full: return ShaderId::VsShadowForming;    // shader_03
        case 0xe0c722c7ad214cb8ull: return ShaderId::VsForming;          // shader_04
        case 0x8081335f4ce83a3cull: return ShaderId::PsFormingRr;        // shader_05
        case 0x9e59f8562dac17f2ull: return ShaderId::PsSolidRr;          // shader_06
        case 0x17941e4bb6b4819aull: return ShaderId::PsDamagedRr;        // shader_07
        case 0x2268cb75fb3aed6bull: return ShaderId::CsIblMipgen;        // shader_08
        case 0x15d075bfceb2b3a3ull:                                      // shader_09 (0.3.2RC3)
        case 0xef0c2265119c6652ull: return ShaderId::CsComposite;        // shader_09 (v0.3.1)
        case 0x226c8fadd4271cafull: return ShaderId::PsSolid;            // shader_10
        case 0x56c0b7dc93d2bb04ull: return ShaderId::PsPresentComposite; // shader_11
        case 0xd6bbaae5197da960ull: return ShaderId::VsFullscreenTri;    // shader_12
        case 0xb4dc1459d739a019ull: return ShaderId::CsDownsample;       // shader_13
        case 0x81c096c83d0c90d1ull: return ShaderId::PsSpark;            // shader_14
        case 0x88e12cd9ad0244feull: return ShaderId::VsImpactSpark;      // shader_15
        case 0x6764fdf31d2bc9f0ull: return ShaderId::VsShadowSolid;      // shader_16
        case 0xec6b6ce4154728d6ull: return ShaderId::CsRrComposite;      // shader_17
        case 0x864212c0572dc6a8ull: return ShaderId::VsSolid;            // shader_18
        case 0xe17509bbc437333bull: return ShaderId::VsRepairSpark;      // shader_19
        case 0xb66eee917d1579d9ull: return ShaderId::PsDamaged;          // shader_20
        case 0x6d9b41ea7ce695c4ull: return ShaderId::VsDamaged;          // shader_21
        case 0xe55b83b5839a0974ull: return ShaderId::PsHudHdr10;         // shader_22
        case 0x536bdf69e93fcfcdull: return ShaderId::VsHudHdr10;         // shader_23
        case 0xb5c566e3d969f05full: return ShaderId::PsHud;              // shader_24
        case 0xbfa9cc48705460c3ull: return ShaderId::VsHud;              // shader_25
        case 0xe65bd73cd289e066ull: return ShaderId::CsHudDepth;         // shader_26
        default: return ShaderId::Unknown;
    }
}

PsoKind classify_gfx_pso(const D3dGraphicsPsoDesc* d, ShaderId& out_vs, ShaderId& out_ps) {
    out_vs = ShaderId::Unknown;
    out_ps = ShaderId::Unknown;
    if (!d) return PsoKind::None;
    out_vs = identify_shader(d->vs.bytecode, d->vs.length);
    out_ps = identify_shader(d->ps.bytecode, d->ps.length);

    // Exact hash classification
    if (out_vs == ShaderId::VsShadowSolid) return PsoKind::SuitShadowSolid;
    if (out_vs == ShaderId::VsShadowForming) return PsoKind::SuitShadowForming;
    if (out_vs == ShaderId::VsFormingShell) return PsoKind::SuitFormingShell;
    if (out_vs == ShaderId::VsSolid || out_ps == ShaderId::PsSolid || out_ps == ShaderId::PsSolidRr)
        return PsoKind::SuitSolid;
    if (out_vs == ShaderId::VsForming || out_ps == ShaderId::PsForming || out_ps == ShaderId::PsFormingRr)
        return PsoKind::SuitForming;
    if (out_vs == ShaderId::VsDamaged || out_ps == ShaderId::PsDamaged || out_ps == ShaderId::PsDamagedRr)
        return PsoKind::SuitDamaged;
    if (out_vs == ShaderId::VsImpactSpark) return PsoKind::SuitImpactSpark;
    if (out_vs == ShaderId::VsRepairSpark) return PsoKind::SuitRepairSpark;
    if (out_ps == ShaderId::PsPresentComposite || out_vs == ShaderId::VsFullscreenTri)
        return PsoKind::PresentComposite;
    if (out_vs == ShaderId::VsHud || out_ps == ShaderId::PsHud) return PsoKind::HudMain;
    if (out_vs == ShaderId::VsHudHdr10 || out_ps == ShaderId::PsHudHdr10) return PsoKind::HudHdr10;

    // Clean ISGN / RDEF fallback for future or synthetic shader variants
    const void* vs = d->vs.bytecode;
    const size_t vslen = d->vs.length;
    const void* ps = d->ps.bytecode;
    const size_t pslen = d->ps.length;

    if (dxbc_isgn_has(vs, vslen, "BONE") && dxbc_isgn_has(vs, vslen, "WEIGHT")) {
        if (d->num_render_targets == 0) {
            return dxbc_isgn_has(vs, vslen, "KIND") ? PsoKind::SuitShadowForming : PsoKind::SuitShadowSolid;
        }
        return PsoKind::SuitSolid;
    }
    if (dxbc_isgn_has(vs, vslen, "UV") && dxbc_isgn_has(vs, vslen, "COL") && dxbc_isgn_has(vs, vslen, "ON")) {
        return PsoKind::HudMain;
    }
    if (dxbc_isgn_has(vs, vslen, "SV_VertexID") && dxbc_isgn_has(vs, vslen, "SV_InstanceID")) {
        return dxbc_rdef_has_binding(vs, vslen, "before") ? PsoKind::SuitRepairSpark : PsoKind::SuitImpactSpark;
    }
    if (dxbc_isgn_count(vs, vslen) == 1 && dxbc_isgn_has(vs, vslen, "SV_VertexID")) {
        if (dxbc_rdef_has_binding(ps, pslen, "round_him")) return PsoKind::PresentComposite;
        if (dxbc_rdef_has_binding(ps, pslen, "ours")) return PsoKind::HudHdr10;
    }
    return PsoKind::None;
}

PsoKind classify_compute_pso(const D3dComputePsoDesc* d, ShaderId& out_cs) {
    out_cs = ShaderId::Unknown;
    if (!d) return PsoKind::CsNoop;
    out_cs = identify_shader(d->cs.bytecode, d->cs.length);
    if (out_cs == ShaderId::CsComposite) return PsoKind::CsVfxComposite;
    if (out_cs == ShaderId::CsHudDepth) return PsoKind::CsHudDepth;
    if (out_cs != ShaderId::Unknown) return PsoKind::CsNoop;

    if (dxbc_rdef_has_binding(d->cs.bytecode, d->cs.length, "u0") &&
        dxbc_rdef_has_binding(d->cs.bytecode, d->cs.length, "t5")) {
        return PsoKind::CsVfxComposite;
    }
    if (dxbc_rdef_has_binding(d->cs.bytecode, d->cs.length, "seen")) {
        return PsoKind::CsHudDepth;
    }
    return PsoKind::CsNoop;
}

// -----------------------------------------------------------------------------
// Helpers & vtables
// -----------------------------------------------------------------------------

void resource_addref(Resource* r) {
    if (r) __atomic_add_fetch(&r->refs, 1u, __ATOMIC_RELAXED);
}

void resource_release(Resource* r) {
    if (r) res_release(r);
}

bool ensure_resource_data(Resource* r) {
    if (!r) return false;
    if (r->data) return true;
    const size_t sz = (r->desc.dimension == kResDimBuffer)
        ? static_cast<size_t>(r->desc.width)
        : static_cast<size_t>(r->row_pitch) * static_cast<size_t>(r->height);
    if (sz == 0) return false;
    r->data = static_cast<uint8_t*>(calloc(1, sz));
    if (!r->data) return false;
    r->data_size = sz;
    return true;
}

void signal_event(void* h) {
    if (!h) return;
    static MsFn<int, void*> set_event = nullptr;
    if (!set_event) {
        if (const Table* t = sync_table())
            set_event = reinterpret_cast<MsFn<int, void*>>(find_row(*t, "SetEvent"));
    }
    if (set_event) set_event(h);
}

void* game_hwnd() {
    static MsFn<void*> get_fg = nullptr;
    if (!get_fg) {
        if (const Table* t = window_table())
            get_fg = reinterpret_cast<MsFn<void*>>(find_row(*t, "GetForegroundWindow"));
    }
    return get_fg ? get_fg() : nullptr;
}

void init_swapchain_vtable() {
    if (g_orig_present) return;
    for (int i = 0; i < 40; i++) g_swapchain_vtable[i] = reinterpret_cast<void*>(&stub_ok);
    g_swapchain_vtable[0]  = reinterpret_cast<void*>(&generic_qi<SwapChain>);
    g_swapchain_vtable[1]  = reinterpret_cast<void*>(&generic_addref<SwapChain>);
    g_swapchain_vtable[2]  = reinterpret_cast<void*>(&sc_release);
    g_swapchain_vtable[7]  = reinterpret_cast<void*>(&sc_get_device);
    g_swapchain_vtable[8]  = reinterpret_cast<void*>(&sc_present);
    g_swapchain_vtable[9]  = reinterpret_cast<void*>(&sc_get_buffer);
    g_swapchain_vtable[12] = reinterpret_cast<void*>(&sc_get_desc);
    g_swapchain_vtable[13] = reinterpret_cast<void*>(&sc_resize_buffers);
    g_swapchain_vtable[18] = reinterpret_cast<void*>(&sc_get_desc1);
    g_swapchain_vtable[22] = reinterpret_cast<void*>(&sc_present1);
    g_swapchain_vtable[36] = reinterpret_cast<void*>(&sc_get_current_back_buffer_index);
    g_swapchain_vtable[38] = reinterpret_cast<void*>(&sc_resize_buffers1);
    g_orig_present  = g_swapchain_vtable[8];
    g_orig_present1 = g_swapchain_vtable[22];
    g_orig_resize1  = g_swapchain_vtable[38];
}

void apply_main_overlay_resolution(uint32_t w, uint32_t h) {
    if (g_main_swapchain.width == w && g_main_swapchain.height == h) return;
    present_wait_idle();
    g_main_swapchain.width = w;
    g_main_swapchain.height = h;
    for (uint32_t i = 0; i < kBackBuffers; i++) {
        Resource& bb = g_backbuffers[i];
        free(bb.data);
        bb.data = nullptr;
        bb.data_size = 0;
        bb.desc.width = w;
        bb.desc.height = h;
        bb.width = w;
        bb.height = h;
        bb.row_pitch = w * 4;
    }
}

void sync_main_overlay_resolution() {
    if (!g_main_inited) return;
    float sw = 0.0f, sh = 0.0f;
    host_screen(&sw, &sh);
    const uint32_t raw_w = sw > 0.0f ? static_cast<uint32_t>(sw + 0.5f) : 0u;
    const uint32_t raw_h = sh > 0.0f ? static_cast<uint32_t>(sh + 0.5f) : 0u;
    if (g_explicit_main_resize && raw_w == g_last_screen_w && raw_h == g_last_screen_h) return;
    if (raw_w != g_last_screen_w || raw_h != g_last_screen_h) {
        g_last_screen_w = raw_w;
        g_last_screen_h = raw_h;
        g_explicit_main_resize = false;
    }
    uint32_t w = kDefaultW, h = kDefaultH;
    query_console_resolution(w, h);
    apply_main_overlay_resolution(w, h);
}

bool fallback_main_overlay_resolution() {
    if (!g_main_inited) return false;
    uint32_t next_h = 0;
    if (g_main_swapchain.height > 720u) next_h = 720u;
    else if (g_main_swapchain.height > 540u) next_h = 540u;
    else return false;

    g_oom_cap_h = next_h;
    g_explicit_main_resize = false;
    uint32_t w = kDefaultW, h = kDefaultH;
    query_console_resolution(w, h);
    if (w == g_main_swapchain.width && h == g_main_swapchain.height) return false;
    apply_main_overlay_resolution(w, h);
    logf("[pe] d3d12: overlay OOM fallback -> %ux%u", w, h);
    return true;
}

void reset_main_overlay_resolution_state() {
    g_oom_cap_h = kConsoleCapH;
    g_explicit_main_resize = false;
    g_last_screen_w = 0;
    g_last_screen_h = 0;
}

void init_main_overlay() {
    if (g_main_inited) return;
    g_main_inited = true;

    reset_main_overlay_resolution_state();
    float sw = 0.0f, sh = 0.0f;
    host_screen(&sw, &sh);
    g_last_screen_w = sw > 0.0f ? static_cast<uint32_t>(sw + 0.5f) : 0u;
    g_last_screen_h = sh > 0.0f ? static_cast<uint32_t>(sh + 0.5f) : 0u;
    uint32_t w = kDefaultW, h = kDefaultH;
    query_console_resolution(w, h);

    g_main_device = {};
    g_main_device.vtable = g_device_vtable;
    g_main_device.refs = 1;
    g_main_device.persistent = true;

    g_main_queue = {};
    g_main_queue.vtable = g_queue_vtable;
    g_main_queue.refs = 1;
    g_main_queue.device = &g_main_device;
    g_main_queue.persistent = true;

    for (uint32_t i = 0; i < kBackBuffers; i++) {
        g_backbuffers[i] = {};
        init_backbuffer_resource(g_backbuffers[i], &g_main_device, w, h, true);
    }

    g_main_swapchain = {};
    g_main_swapchain.vtable = g_swapchain_vtable;
    g_main_swapchain.queue = &g_main_queue;
    g_main_swapchain.refs = 1;
    g_main_swapchain.width = w;
    g_main_swapchain.height = h;
    g_main_swapchain.back_idx = 0;
    g_main_swapchain.buffer_count = kBackBuffers;
    g_main_swapchain.hwnd = game_hwnd();
    g_main_swapchain.device = &g_main_device;
    g_main_swapchain.is_main = true;
}

void* g_factory_vtable[28] = {
    reinterpret_cast<void*>(&generic_qi<Factory>),
    reinterpret_cast<void*>(&generic_addref<Factory>),
    reinterpret_cast<void*>(&generic_release<Factory>),
    reinterpret_cast<void*>(&stub_ok),
    reinterpret_cast<void*>(&stub_ok),
    reinterpret_cast<void*>(&stub_notimpl),
    reinterpret_cast<void*>(&stub_notimpl),
    reinterpret_cast<void*>(&stub_dxgi_not_found),
    reinterpret_cast<void*>(&stub_ok),
    reinterpret_cast<void*>(&stub_ok),
    reinterpret_cast<void*>(&stub_notimpl),
    reinterpret_cast<void*>(&stub_notimpl),
    reinterpret_cast<void*>(&stub_dxgi_not_found),
    reinterpret_cast<void*>(&stub_one_u32),
    reinterpret_cast<void*>(&stub_zero_u32),
    reinterpret_cast<void*>(&factory_create_sc_for_hwnd),
    reinterpret_cast<void*>(&stub_notimpl),
    reinterpret_cast<void*>(&stub_notimpl),
    reinterpret_cast<void*>(&stub_notimpl),
    reinterpret_cast<void*>(&stub_notimpl),
    reinterpret_cast<void*>(&stub_void),
    reinterpret_cast<void*>(&stub_notimpl),
    reinterpret_cast<void*>(&stub_notimpl),
    reinterpret_cast<void*>(&stub_void),
    reinterpret_cast<void*>(&stub_notimpl),
    reinterpret_cast<void*>(&stub_zero_u32),
    reinterpret_cast<void*>(&stub_notimpl),
    reinterpret_cast<void*>(&stub_notimpl),
};

void* g_resource_vtable[15] = {
    reinterpret_cast<void*>(&generic_qi<Resource>),
    reinterpret_cast<void*>(&generic_addref<Resource>),
    reinterpret_cast<void*>(&res_release),
    reinterpret_cast<void*>(&stub_ok),
    reinterpret_cast<void*>(&stub_ok),
    reinterpret_cast<void*>(&stub_ok),
    reinterpret_cast<void*>(&stub_ok),
    reinterpret_cast<void*>(&child_get_device<Resource>),
    reinterpret_cast<void*>(&res_map),
    reinterpret_cast<void*>(&res_unmap),
    reinterpret_cast<void*>(&res_get_desc),
    reinterpret_cast<void*>(&res_get_gpu_va),
    reinterpret_cast<void*>(&stub_ok),
    reinterpret_cast<void*>(&stub_ok),
    reinterpret_cast<void*>(&stub_ok),
};

void* g_heap_vtable[11] = {
    reinterpret_cast<void*>(&generic_qi<DescriptorHeap>),
    reinterpret_cast<void*>(&generic_addref<DescriptorHeap>),
    reinterpret_cast<void*>(&heap_release),
    reinterpret_cast<void*>(&stub_ok),
    reinterpret_cast<void*>(&stub_ok),
    reinterpret_cast<void*>(&stub_ok),
    reinterpret_cast<void*>(&stub_ok),
    reinterpret_cast<void*>(&child_get_device<DescriptorHeap>),
    reinterpret_cast<void*>(&heap_get_desc),
    reinterpret_cast<void*>(&heap_get_cpu_start),
    reinterpret_cast<void*>(&heap_get_gpu_start),
};

void* g_fence_vtable[11] = {
    reinterpret_cast<void*>(&generic_qi<Fence>),
    reinterpret_cast<void*>(&generic_addref<Fence>),
    reinterpret_cast<void*>(&generic_release<Fence>),
    reinterpret_cast<void*>(&stub_ok),
    reinterpret_cast<void*>(&stub_ok),
    reinterpret_cast<void*>(&stub_ok),
    reinterpret_cast<void*>(&stub_ok),
    reinterpret_cast<void*>(&child_get_device<Fence>),
    reinterpret_cast<void*>(&fence_get_completed),
    reinterpret_cast<void*>(&fence_set_event),
    reinterpret_cast<void*>(&fence_signal),
};

void* g_queue_vtable[19] = {
    reinterpret_cast<void*>(&generic_qi<CommandQueue>),
    reinterpret_cast<void*>(&generic_addref<CommandQueue>),
    reinterpret_cast<void*>(&queue_release),
    reinterpret_cast<void*>(&stub_ok),
    reinterpret_cast<void*>(&stub_ok),
    reinterpret_cast<void*>(&stub_ok),
    reinterpret_cast<void*>(&stub_ok),
    reinterpret_cast<void*>(&child_get_device<CommandQueue>),
    reinterpret_cast<void*>(&stub_void),
    reinterpret_cast<void*>(&stub_void),
    reinterpret_cast<void*>(&queue_execute),
    reinterpret_cast<void*>(&stub_void),
    reinterpret_cast<void*>(&stub_void),
    reinterpret_cast<void*>(&stub_void),
    reinterpret_cast<void*>(&queue_signal),
    reinterpret_cast<void*>(&stub_ok),
    reinterpret_cast<void*>(&queue_get_ts_freq),
    reinterpret_cast<void*>(&stub_ok),
    reinterpret_cast<void*>(&queue_get_desc),
};

void* g_alloc_vtable[9] = {
    reinterpret_cast<void*>(&generic_qi<CommandAllocator>),
    reinterpret_cast<void*>(&generic_addref<CommandAllocator>),
    reinterpret_cast<void*>(&generic_release<CommandAllocator>),
    reinterpret_cast<void*>(&stub_ok),
    reinterpret_cast<void*>(&stub_ok),
    reinterpret_cast<void*>(&stub_ok),
    reinterpret_cast<void*>(&stub_ok),
    reinterpret_cast<void*>(&child_get_device<CommandAllocator>),
    reinterpret_cast<void*>(&stub_ok),
};

void* g_rootsig_vtable[8] = {
    reinterpret_cast<void*>(&generic_qi<RootSignature>),
    reinterpret_cast<void*>(&generic_addref<RootSignature>),
    reinterpret_cast<void*>(&generic_release<RootSignature>),
    reinterpret_cast<void*>(&stub_ok),
    reinterpret_cast<void*>(&stub_ok),
    reinterpret_cast<void*>(&stub_ok),
    reinterpret_cast<void*>(&stub_ok),
    reinterpret_cast<void*>(&child_get_device<RootSignature>),
};

void* g_pso_vtable[8] = {
    reinterpret_cast<void*>(&generic_qi<PipelineState>),
    reinterpret_cast<void*>(&generic_addref<PipelineState>),
    reinterpret_cast<void*>(&generic_release<PipelineState>),
    reinterpret_cast<void*>(&stub_ok),
    reinterpret_cast<void*>(&stub_ok),
    reinterpret_cast<void*>(&stub_ok),
    reinterpret_cast<void*>(&stub_ok),
    reinterpret_cast<void*>(&child_get_device<PipelineState>),
};

void* g_device_vtable[44] = {
    reinterpret_cast<void*>(&generic_qi<Device>),
    reinterpret_cast<void*>(&generic_addref<Device>),
    reinterpret_cast<void*>(&dev_release),
    reinterpret_cast<void*>(&stub_ok),
    reinterpret_cast<void*>(&stub_ok),
    reinterpret_cast<void*>(&stub_ok),
    reinterpret_cast<void*>(&stub_ok),
    reinterpret_cast<void*>(&stub_one_u32),
    reinterpret_cast<void*>(&dev_create_queue),
    reinterpret_cast<void*>(&dev_create_alloc),
    reinterpret_cast<void*>(&dev_create_gfx_pso),
    reinterpret_cast<void*>(&dev_create_compute_pso),
    reinterpret_cast<void*>(&dev_create_cmdlist),
    reinterpret_cast<void*>(&dev_check_feature),
    reinterpret_cast<void*>(&dev_create_heap),
    reinterpret_cast<void*>(&dev_desc_inc_size),
    reinterpret_cast<void*>(&dev_create_rootsig),
    reinterpret_cast<void*>(&dev_create_cbv),
    reinterpret_cast<void*>(&dev_create_srv),
    reinterpret_cast<void*>(&dev_create_uav),
    reinterpret_cast<void*>(&dev_create_rtv),
    reinterpret_cast<void*>(&dev_create_dsv),
    reinterpret_cast<void*>(&dev_create_sampler),
    reinterpret_cast<void*>(&dev_copy_descs),
    reinterpret_cast<void*>(&dev_copy_descs_simple),
    reinterpret_cast<void*>(&dev_get_alloc_info),
    reinterpret_cast<void*>(&dev_get_custom_heap),
    reinterpret_cast<void*>(&dev_create_committed),
    reinterpret_cast<void*>(&stub_notimpl),
    reinterpret_cast<void*>(&stub_notimpl),
    reinterpret_cast<void*>(&stub_notimpl),
    reinterpret_cast<void*>(&stub_notimpl),
    reinterpret_cast<void*>(&stub_notimpl),
    reinterpret_cast<void*>(&stub_notimpl),
    reinterpret_cast<void*>(&stub_ok),
    reinterpret_cast<void*>(&stub_ok),
    reinterpret_cast<void*>(&dev_create_fence),
    reinterpret_cast<void*>(&stub_ok),
    reinterpret_cast<void*>(&dev_get_footprints),
    reinterpret_cast<void*>(&stub_notimpl),
    reinterpret_cast<void*>(&stub_ok),
    reinterpret_cast<void*>(&stub_notimpl),
    reinterpret_cast<void*>(&stub_void),
    reinterpret_cast<void*>(&dev_get_luid),
};

// -----------------------------------------------------------------------------
// Top-level D3D12 / DXGI factories
// -----------------------------------------------------------------------------

int32_t api_CreateDXGIFactory2(uint32_t, const ComGuid*, void** ppFactory) {
    if (!ppFactory) return kBadArg;
    init_swapchain_vtable();
    init_main_overlay();
    Factory* const f = static_cast<Factory*>(calloc(1, sizeof(Factory)));
    if (!f) return kNoMem;
    f->vtable = g_factory_vtable;
    f->refs = 1;
    *ppFactory = f;
    return kOk;
}

int32_t api_CreateDXGIFactory1(const ComGuid* riid, void** ppFactory) {
    return api_CreateDXGIFactory2(0, riid, ppFactory);
}

int32_t api_CreateDXGIFactory(const ComGuid* riid, void** ppFactory) {
    return api_CreateDXGIFactory2(0, riid, ppFactory);
}

int32_t api_D3D12CreateDevice(void*, uint32_t, const ComGuid*, void** ppDevice) {
    init_swapchain_vtable();
    init_main_overlay();
    if (!ppDevice) return kOk;
    Device* const d = static_cast<Device*>(calloc(1, sizeof(Device)));
    if (!d) return kNoMem;
    d->vtable = g_device_vtable;
    d->refs = 1;
    *ppDevice = d;
    return kOk;
}

int32_t api_D3D12GetDebugInterface(const ComGuid*, void** ppv) {
    if (ppv) *ppv = nullptr;
    return kNoInterface;
}

} // namespace d3d12
} // namespace pe
} // namespace vp
