// VIModLoader. Copyright (C) 2026 flashierpeak. GPL-3.0: see LICENSE.
// https://github.com/flashierpeak/VIModLoader
#include "d3d12_internal.h"
#include "host_api.h"
#include "../win.h"

#include <stdio.h>
#include <stdlib.h>

namespace vp {
namespace pe {
namespace d3d12 {

namespace {

constexpr uint32_t kShaderCount = static_cast<uint32_t>(ShaderId::Count);
constexpr uint32_t kStubCount   = static_cast<uint32_t>(AuditStubId::Count);

struct ShaderMeta {
    const char* tag;
    AuditParity parity;
};

// Exact coverage & parity map for all known DXBC shaders (0 = Unknown + shader_00..26).
constexpr ShaderMeta kShaderMeta[kShaderCount] = {
    {"unk", AuditParity::Unknown}, // Unknown
    {"s00", AuditParity::Approx},  // CsIblProject (synthetic round_him until live scene color)
    {"s01", AuditParity::Exact},   // VsFormingShell (handled in SuitForming clip)
    {"s02", AuditParity::Exact},   // PsForming
    {"s03", AuditParity::Exact},   // VsShadowForming
    {"s04", AuditParity::Exact},   // VsForming
    {"s05", AuditParity::Partial}, // PsFormingRr (4-MRT RR routed to PBR)
    {"s06", AuditParity::Partial}, // PsSolidRr
    {"s07", AuditParity::Partial}, // PsDamagedRr
    {"s08", AuditParity::Approx},  // CsIblMipgen (synthetic round_him)
    {"s09", AuditParity::Exact},   // CsComposite (jets + veil + cone + sea + depth)
    {"s10", AuditParity::Exact},   // PsSolid (PBR + PCF + clearcoat + jets + emissive)
    {"s11", AuditParity::Exact},   // PsPresentComposite (tonemap + sRGB + FXAA + bloom)
    {"s12", AuditParity::Exact},   // VsFullscreenTri
    {"s13", AuditParity::Approx},  // CsDownsample (synthetic round_him)
    {"s14", AuditParity::Exact},   // PsSpark (4 analytic modes + soft depth fade)
    {"s15", AuditParity::Exact},   // VsImpactSpark (46 inst/burst ballistic arcs)
    {"s16", AuditParity::Exact},   // VsShadowSolid
    {"s17", AuditParity::Skipped}, // CsRrComposite (DLSS-RR only)
    {"s18", AuditParity::Exact},   // VsSolid
    {"s19", AuditParity::Exact},   // VsRepairSpark (skinned mesh nanotech motes)
    {"s20", AuditParity::Exact},   // PsDamaged
    {"s21", AuditParity::Exact},   // VsDamaged
    {"s22", AuditParity::Partial}, // PsHudHdr10 (SDR overlay target)
    {"s23", AuditParity::Partial}, // VsHudHdr10
    {"s24", AuditParity::Exact},   // PsHud (all 8 modes + depth vis)
    {"s25", AuditParity::Exact},   // VsHud
    {"s26", AuditParity::Exact},   // CsHudDepth (PS5 depth_pyramid directly)
};

constexpr const char* kStubNames[kStubCount] = {
    "ok", "void", "notimpl", "dxgi_nf",
    "barrier", "descheap", "clruav", "resolve",
    "indirect", "blendst", "qryevt", "clvoid", "clok"
};

uint32_t g_audit_verbose = 0u;
uint32_t g_audit_cfg_probed = 0u;
uint64_t g_com_impl_calls = 0ull;
uint64_t g_com_stub_calls[kStubCount]{};
uint32_t g_shader_created[kShaderCount]{};
uint64_t g_shader_used[kShaderCount]{};
uint32_t g_unknown_shader_count = 0u;
uint64_t g_last_unknown_hash = 0ull;
uint64_t g_copy_skipped_bb = 0ull;
uint32_t g_empty_present_cnt = 0u;
uint32_t g_acquire_fail_cnt = 0u;

// Freestanding mini string builder (zero <stdio.h>, guaranteed null-terminated, <= cap).
struct Fmt {
    char* p;
    size_t n;
    size_t cap;

    void ch(char c) {
        if (n + 1u < cap) p[n++] = c;
    }
    void str(const char* s) {
        while (s && *s) ch(*s++);
    }
    void u64(uint64_t v) {
        char tmp[24];
        size_t len = 0u;
        do {
            tmp[len++] = static_cast<char>('0' + (v % 10u));
            v /= 10u;
        } while (v != 0u);
        while (len > 0u) ch(tmp[--len]);
    }
    void hex64(uint64_t v) {
        static constexpr char kHex[] = "0123456789abcdef";
        char tmp[16];
        size_t len = 0u;
        do {
            tmp[len++] = kHex[v & 0xfu];
            v >>= 4;
        } while (v != 0u);
        str("0x");
        while (len > 0u) ch(tmp[--len]);
    }
    void fixed2(float v) {
        if (!is_finite_f(v)) { str("nan"); return; }
        if (v < 0.0f) { ch('-'); v = -v; }
        const uint64_t sc = static_cast<uint64_t>(v * 100.0f + 0.5f);
        u64(sc / 100u);
        ch('.');
        const uint64_t fr = sc % 100u;
        ch(static_cast<char>('0' + (fr / 10u)));
        ch(static_cast<char>('0' + (fr % 10u)));
    }
    void fixed3(float v) {
        if (!is_finite_f(v)) { str("nan"); return; }
        if (v < 0.0f) { ch('-'); v = -v; }
        const uint64_t sc = static_cast<uint64_t>(v * 1000.0f + 0.5f);
        u64(sc / 1000u);
        ch('.');
        const uint64_t fr = sc % 1000u;
        ch(static_cast<char>('0' + ((fr / 100u) % 10u)));
        ch(static_cast<char>('0' + ((fr / 10u) % 10u)));
        ch(static_cast<char>('0' + (fr % 10u)));
    }
    void finish() {
        if (cap > 0u) p[n < cap ? n : cap - 1u] = '\0';
    }
};

} // namespace

void d3d12_set_audit_verbose(bool enabled) {
    __atomic_store_n(&g_audit_verbose, enabled ? 1u : 0u, __ATOMIC_RELEASE);
}

bool d3d12_get_audit_verbose() {
    return __atomic_load_n(&g_audit_verbose, __ATOMIC_ACQUIRE) != 0u;
}

void d3d12_audit_probe_config() {
    if (__atomic_exchange_n(&g_audit_cfg_probed, 1u, __ATOMIC_ACQ_REL)) return;
    // Optional runtime config file on PS5 (/data/GTAVI-MODS/d3d12_audit.cfg) or env D3D12_AUDIT=1
    // enables verbose per-call/per-draw audit trace; default is OFF for zero overhead.
    const char* const env = getenv("D3D12_AUDIT");
    if (env && env[0] != '\0' && env[0] != '0') {
        __atomic_store_n(&g_audit_verbose, 1u, __ATOMIC_RELEASE);
        logf("[pe] d3d12-audit: verbose mode enabled via D3D12_AUDIT");
        return;
    }
    FILE* const fp = fopen("/data/GTAVI-MODS/d3d12_audit.cfg", "rb");
    if (fp) {
        char buf[16]{};
        const size_t r = fread(buf, 1u, sizeof(buf) - 1u, fp);
        fclose(fp);
        if (r == 0u || buf[0] != '0') {
            __atomic_store_n(&g_audit_verbose, 1u, __ATOMIC_RELEASE);
            logf("[pe] d3d12-audit: verbose mode enabled via d3d12_audit.cfg");
        }
    }
}

void d3d12_audit_reset() {
    __atomic_store_n(&g_com_impl_calls, 0ull, __ATOMIC_RELAXED);
    for (uint32_t i = 0; i < kStubCount; i++) __atomic_store_n(&g_com_stub_calls[i], 0ull, __ATOMIC_RELAXED);
    for (uint32_t i = 0; i < kShaderCount; i++) {
        __atomic_store_n(&g_shader_created[i], 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&g_shader_used[i], 0ull, __ATOMIC_RELAXED);
    }
    __atomic_store_n(&g_unknown_shader_count, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&g_last_unknown_hash, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&g_copy_skipped_bb, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&g_empty_present_cnt, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&g_acquire_fail_cnt, 0u, __ATOMIC_RELAXED);
}

void audit_com_impl() {
    __atomic_fetch_add(&g_com_impl_calls, 1ull, __ATOMIC_RELAXED);
}

void audit_com_stub(AuditStubId id) {
    const uint32_t idx = static_cast<uint32_t>(id);
    if (idx < kStubCount) {
        const uint64_t n = __atomic_add_fetch(&g_com_stub_calls[idx], 1ull, __ATOMIC_RELAXED);
        if (__builtin_expect(__atomic_load_n(&g_audit_verbose, __ATOMIC_RELAXED) != 0u, 0)) {
            if (n == 1ull || (n & 4095ull) == 0ull) {
                logf("[pe] d3d12-audit: stub=%s count=%llu", kStubNames[idx], static_cast<unsigned long long>(n));
            }
        }
    }
}

void audit_shader_created(ShaderId id, uint64_t hash) {
    const uint32_t idx = static_cast<uint32_t>(id);
    if (idx < kShaderCount) {
        __atomic_fetch_add(&g_shader_created[idx], 1u, __ATOMIC_RELAXED);
    }
    if (id == ShaderId::Unknown && hash != 0ull) {
        __atomic_fetch_add(&g_unknown_shader_count, 1u, __ATOMIC_RELAXED);
        __atomic_store_n(&g_last_unknown_hash, hash, __ATOMIC_RELAXED);
        if (__builtin_expect(__atomic_load_n(&g_audit_verbose, __ATOMIC_RELAXED) != 0u, 0)) {
            logf("[pe] d3d12-audit: unknown DXBC shader created hash=0x%llx", static_cast<unsigned long long>(hash));
        }
    }
}

void audit_shader_used(const PipelineState* pso) {
    if (!pso) return;
    auto bump = [](ShaderId id) {
        if (id != ShaderId::Unknown) {
            const uint32_t idx = static_cast<uint32_t>(id);
            if (idx < kShaderCount) __atomic_fetch_add(&g_shader_used[idx], 1ull, __ATOMIC_RELAXED);
        }
    };
    bump(pso->vs_id);
    bump(pso->ps_id);
    bump(pso->cs_id);
}

void audit_copy_skipped_bb() {
    __atomic_fetch_add(&g_copy_skipped_bb, 1ull, __ATOMIC_RELAXED);
}

void audit_empty_present() {
    __atomic_fetch_add(&g_empty_present_cnt, 1u, __ATOMIC_RELAXED);
}

void audit_acquire_fail() {
    __atomic_fetch_add(&g_acquire_fail_cnt, 1u, __ATOMIC_RELAXED);
}

void audit_get_com_counts(uint64_t& out_impl, uint64_t& out_stub, uint32_t& out_notimpl) {
    out_impl = __atomic_load_n(&g_com_impl_calls, __ATOMIC_RELAXED);
    uint64_t sum = 0ull;
    for (uint32_t i = 0; i < kStubCount; i++) {
        sum += __atomic_load_n(&g_com_stub_calls[i], __ATOMIC_RELAXED);
    }
    out_stub = sum;
    out_notimpl = static_cast<uint32_t>(__atomic_load_n(&g_com_stub_calls[static_cast<uint32_t>(AuditStubId::GenericNotImpl)], __ATOMIC_RELAXED));
}

uint64_t audit_get_shader_draws(ShaderId id) {
    const uint32_t idx = static_cast<uint32_t>(id);
    return idx < kShaderCount ? __atomic_load_n(&g_shader_used[idx], __ATOMIC_RELAXED) : 0ull;
}

uint32_t audit_get_unknown_shaders() {
    return __atomic_load_n(&g_unknown_shader_count, __ATOMIC_RELAXED);
}

void audit_format_depth_line(const SuitAuditSnap& s, const char* zdiag,
                             uint32_t empty_p, uint32_t acq_fail,
                             char* out, size_t cap) {
    Fmt f{out, 0u, cap};
    if (zdiag && zdiag[0]) {
        f.str("[pe] d3d12-z: ");
        f.str(zdiag);
        f.str(" tol=");
    } else {
        f.str("[pe] d3d12-ztol: tol=");
    }
    f.fixed3(s.tol_m);
    f.str("(f=");
    f.fixed3(s.form_z);
    f.str(" p=");
    f.fixed3(s.part_z);
    if (s.standalone_reactor) f.str(" react");
    f.str(") zcull=");
    if (s.z_tested_px > 0u) {
        const uint32_t pct = static_cast<uint32_t>((static_cast<uint64_t>(s.z_culled_px) * 100ull) / s.z_tested_px);
        f.u64(pct);
        f.ch('%');
    } else {
        f.str("0%");
    }
    f.str(" emp=");
    f.u64(empty_p);
    f.str(" acq0=");
    f.u64(acq_fail);
    f.str(s.live_ibl ? " ibl=live(" : " ibl=synth(");
    f.fixed2(s.live_env_luma);
    f.ch(')');
    f.finish();
}

void audit_format_coverage_line(const SuitAuditSnap& s, const HudAuditSnap& h,
                                char* out, size_t cap) {
    uint64_t impl_c = 0, stub_c = 0;
    uint32_t notimpl_c = 0;
    audit_get_com_counts(impl_c, stub_c, notimpl_c);

    uint32_t n_exact = 0, n_approx = 0, n_part = 0, n_skip = 0;
    for (uint32_t i = 1; i < kShaderCount; i++) {
        if (__atomic_load_n(&g_shader_created[i], __ATOMIC_RELAXED) == 0u &&
            __atomic_load_n(&g_shader_used[i], __ATOMIC_RELAXED) == 0ull) continue;
        switch (kShaderMeta[i].parity) {
            case AuditParity::Exact:   n_exact++;  break;
            case AuditParity::Approx:  n_approx++; break;
            case AuditParity::Partial: n_part++;   break;
            case AuditParity::Skipped: n_skip++;   break;
            default: break;
        }
    }

    Fmt f{out, 0u, cap};
    f.str("[pe] d3d12-audit: com(impl=");
    f.u64(impl_c);
    f.str(" stub=");
    f.u64(stub_c);
    f.str(" ni=");
    f.u64(notimpl_c);
    f.str(") sh(ex=");
    f.u64(n_exact);
    f.str(" ap=");
    f.u64(n_approx);
    f.str(" pt=");
    f.u64(n_part);
    f.str(" sk=");
    f.u64(n_skip);
    f.str(" unk=");
    f.u64(__atomic_load_n(&g_unknown_shader_count, __ATOMIC_RELAXED));
    f.str(s.live_ibl ? ") ibl=live fxaa=1 bloom=" : ") ibl=synth fxaa=1 bloom=");
    f.u64(s.bloom_tiles);
    f.str(" bb_skip=");
    f.u64(__atomic_load_n(&g_copy_skipped_bb, __ATOMIC_RELAXED));
    f.str(" hqpos=");
    f.u64(h.q_pos_prims);
    f.finish();
}

void audit_format_shader_line(char* out, size_t cap) {
    Fmt f{out, 0u, cap};
    f.str("[pe] d3d12-sh:");
    for (uint32_t i = 1; i < kShaderCount; i++) {
        const uint64_t u = __atomic_load_n(&g_shader_used[i], __ATOMIC_RELAXED);
        if (u == 0ull) continue;
        f.ch(' ');
        f.str(kShaderMeta[i].tag);
        f.ch('=');
        f.u64(u);
    }
    const uint32_t unk = __atomic_load_n(&g_unknown_shader_count, __ATOMIC_RELAXED);
    if (unk > 0u) {
        f.str(" unk=");
        f.u64(unk);
        f.ch('@');
        f.hex64(__atomic_load_n(&g_last_unknown_hash, __ATOMIC_RELAXED));
    }
    f.finish();
}

void audit_format_vfx_hud_line(const SuitAuditSnap& s, const HudAuditSnap& h,
                               char* out, size_t cap) {
    Fmt f{out, 0u, cap};
    f.str("[pe] d3d12-fx: jets=");
    f.u64(s.active_jets);
    f.str(" len=(");
    for (int i = 0; i < 4; i++) {
        if (i) f.ch(',');
        f.fixed2(s.jet_len[i]);
    }
    f.str(") r=(");
    for (int i = 0; i < 4; i++) {
        if (i) f.ch(',');
        f.fixed2(s.jet_r[i]);
    }
    f.str(") veil=");
    f.u64(s.veil_active);
    f.str(" cone=");
    f.u64(s.cone_active);
    f.str(" spk=");
    f.u64(s.spark_quads);
    f.str(" hfb=");
    for (int m = 0; m < 9; m++) {
        if (m) f.ch(',');
        f.u64(h.mode_fallback_px[m]);
    }
    f.finish();
}

} // namespace d3d12
} // namespace pe
} // namespace vp
