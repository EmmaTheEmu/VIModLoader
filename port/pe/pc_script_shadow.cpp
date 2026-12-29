#include "pc_script_shadow.h"

#include <stdlib.h>
#include <string.h>

#include "../../host/core/native_bridge.h"
#include "../../host/core/spawn.h"
#include "../win32/pcimage.h"
#include "abi.h"
#include "host_api.h"
#include "host_script_map.h"
#include "pc_natives.h"
#include "pc_script.h"
#include "pc_tick.h"
#include "thread.h"

namespace vp {
namespace pe {
void logf(const char* format, ...) __attribute__((format(printf, 1, 2)));
namespace {

constexpr uint16_t kOpMul = 0x3315u;
constexpr uint8_t kKeys[16] = {
    0x85, 0x94, 0xA7, 0xB6, 0xC1, 0xD0, 0xE3, 0xF2,
    0x0D, 0x1C, 0x2F, 0x3E, 0x49, 0x58, 0x6B, 0x7A};
constexpr uint8_t kOpLen[530] = {
    2, 3, 2, 2, 2, 2, 2, 4, 4, 3, 4, 3, 3, 2, 2, 2, 2, 2, 2, 2, 4, 4, 3, 3, 2, 2,
    2, 2, 2, 2, 2, 4, 3, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 3, 6, 6, 10, 6, 18, 3,
    6, 2, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 4, 3, 3, 3, 3, 3, 3, 3, 4, 4, 4, 4, 4, 4,
    4, 5, 3, 3, 3, 3, 3, 3, 3, 3, 4, 3, 4, 4, 4, 4, 4, 4, 5, 4, 3, 3, 3, 3, 3, 3,
    4, 4, 4, 3, 0, 3, 3, 3, 4, 3, 3, 3, 3, 3, 4, 4, 4, 4, 4, 4, 4, 5, 7, 7, 2, 3,
    3, 3, 4, 7, 5, 6, 6, 5, 4, 8, 6, 7, 4, 3, 2, 2, 3, 3, 2, 3, 6, 7, 2, 6, 2, 2,
    6, 3, 10, 6, 3, 6, 6, 3, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6,
    6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2,
    2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2,
    4, 10, 18, 2, 2, 2, 2, 2, 2, 4, 2, 2, 2, 2, 2, 3, 2, 2, 2, 2, 2, 2, 2, 2, 2, 3,
    3, 3, 3, 3, 0, 2, 3, 3, 3, 3, 3, 3, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2,
    2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2,
    2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2,
    2, 2, 2, 2, 0, 2, 2, 2, 0, 2, 0, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2,
    2, 2, 2, 4, 4, 4, 3, 6, 2, 4, 7, 6, 3, 4, 4, 6, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2,
    2, 2, 3, 4, 6, 4, 4, 6, 6, 0, 0, 4, 0, 4, 4, 4, 4, 4, 4, 6, 4, 0, 0, 0, 0, 6,
    0, 8, 0, 4, 0, 0, 4, 4, 6, 4, 0, 7, 0, 0, 7, 7, 9, 7, 4, 4, 4, 4, 4, 6, 4, 4,
    4, 4, 4, 6, 7, 7, 7, 7, 9, 0, 7, 7, 0, 7, 7, 9, 7, 9, 2, 6, 6, 6, 6, 0, 0, 2,
    3, 2, 3, 3, 3, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 14, 3, 3, 3, 3,
    3, 3, 3, 3, 3, 3, 3, 7, 7, 4, 7, 0, 2, 7, 0, 8, 8, 4, 4, 0, 0, 2, 6, 0, 7, 7,
    6, 2, 6, 6, 2, 2, 2, 6, 6, 7,
};

enum class Dir { Ps5ToPc, PcToPs5 };

uint16_t dec_op(const uint8_t* p) {
    const uint16_t raw = static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
    return static_cast<uint16_t>(raw * kOpMul);
}
uint8_t dec_op_byte(uint8_t b, int k) { return static_cast<uint8_t>((b ^ kKeys[k]) * 0x6Du); }
static_assert(static_cast<uint8_t>(0x6Du * 0x65u) == 1u, "inverso de 0x6D mod 256");
uint8_t enc_op_byte(uint8_t v, int k) { return static_cast<uint8_t>((v * 0x65u) ^ kKeys[k]); }
uint32_t dec_u32(const uint8_t* p, int k0) {
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) v |= static_cast<uint32_t>(dec_op_byte(p[i], k0 + i)) << (8 * i);
    return v;
}
void enc_u32(uint8_t* p, int k0, uint32_t v) {
    for (int i = 0; i < 4; i++) p[i] = enc_op_byte(static_cast<uint8_t>(v >> (8 * i)), k0 + i);
}
bool is_branch32(uint16_t op) { return op == 156 || op == 159 || op == 161 || op == 162 || (op >= 164 && op <= 196); }
bool is_token_op(uint16_t op) { return op == 47 || op == 135 || op == 136 || op == 151 || op == 377; }

bool map_token(const ScriptProgramMap& map, uint32_t tok, Dir dir, uint32_t* out) {
    for (uint32_t i = 0; i < map.token_count; i++) {
        const uint32_t src = dir == Dir::Ps5ToPc ? map.tokens[i].ps5_token : map.tokens[i].pc_token;
        if (src == tok) return *out = (dir == Dir::Ps5ToPc ? map.tokens[i].pc_token : map.tokens[i].ps5_token), true;
    }
    return false;
}

bool map_offset(const ScriptProgramMap& map, uint32_t off, Dir dir, uint32_t* out) {
    for (uint32_t i = 0; i < map.call_count; i++) {
        const uint32_t src = dir == Dir::Ps5ToPc ? map.calls[i].ps5_target : map.calls[i].pc_target;
        if (src == off) return *out = (dir == Dir::Ps5ToPc ? map.calls[i].pc_target : map.calls[i].ps5_target), true;
    }
    for (uint32_t i = 0; i < map.span_count; i++) {
        const ScriptSpan& s = map.spans[i];
        const int64_t lo = dir == Dir::Ps5ToPc ? static_cast<int64_t>(s.pc_start) + s.delta : static_cast<int64_t>(s.pc_start);
        const int64_t hi = dir == Dir::Ps5ToPc ? static_cast<int64_t>(s.pc_end) + s.delta : static_cast<int64_t>(s.pc_end);
        if (static_cast<int64_t>(off) >= lo && static_cast<int64_t>(off) < hi) {
            const int64_t r = dir == Dir::Ps5ToPc ? static_cast<int64_t>(off) - s.delta : static_cast<int64_t>(off) + s.delta;
            if (r >= 0) return *out = static_cast<uint32_t>(r), true;
        }
    }
    return false;
}

uint32_t align_ins(const uint8_t* code, uint32_t start, uint32_t end) {
    uint32_t best = start;
    int best_score = -1;
    for (uint32_t k = 0; k < 16 && start + k + 2 <= end; k++) {
        uint32_t pos = start + k;
        int score = 0;
        while (pos + 2 <= end && score < 32) {
            const uint16_t op = dec_op(code + pos);
            if (op >= 530 || kOpLen[op] < 2 || pos + kOpLen[op] > end) break;
            pos += kOpLen[op];
            score++;
        }
        if (score > best_score) {
            best_score = score;
            best = start + k;
            if (pos == end || score >= 24) break;
        }
    }
    return best;
}

// SysV->Win64 trampoline pool in pc_spare for mod-injected script NATIVE handlers.
constexpr uint32_t kMaxTramps = 64, kTrampStride = 32;
struct NativeTramp { uint32_t pc_rva, ps5_rva; uint64_t target; };
NativeTramp g_tramps[kMaxTramps];
uint32_t g_tramp_count;
uint8_t* g_tramp_page;
uint32_t g_shadow_lock, g_commit_lock, g_tramp_lock;

void script_native_thunk(uint32_t slot, NativeCtx* ctx) {
    if (slot >= __atomic_load_n(&g_tramp_count, __ATOMIC_ACQUIRE)) return;
    const uint64_t target = g_tramps[slot].target;
    if (!target) return;
    pc_script_sync_live();
    if (!thread_ensure_gs()) return;
    reinterpret_cast<MsFn<void, PcNativeContext*>>(target)(reinterpret_cast<PcNativeContext*>(ctx));
}

bool script_native_tramp(uint32_t pc_rva, uint32_t* ps5_rva) {
    const SpinGuard guard(&g_tramp_lock);
    for (uint32_t i = 0; i < g_tramp_count; i++)
        if (g_tramps[i].pc_rva == pc_rva) return *ps5_rva = g_tramps[i].ps5_rva, true;
    if (g_tramp_count >= kMaxTramps || !pc_base()) return false;
    if (!g_tramp_page) {
        g_tramp_page = static_cast<uint8_t*>(pc_spare_take(0, 0x1000, 0x40));
        if (!g_tramp_page) return false;
    }
    const uint32_t slot = g_tramp_count;
    uint8_t* const stub = g_tramp_page + uint64_t{slot} * kTrampStride;
    const uint64_t stub_va = reinterpret_cast<uint64_t>(stub);
    const uint64_t home = pc_ps5_game_base();
    if (stub_va <= home || stub_va - home >= 0x7FFFFFFFull) return false;
    const uint8_t code[14] = {
        0x48, 0x89, 0xFE,
        0xBF, static_cast<uint8_t>(slot), static_cast<uint8_t>(slot >> 8),
        static_cast<uint8_t>(slot >> 16), static_cast<uint8_t>(slot >> 24),
        0xFF, 0x25, 0x00, 0x00, 0x00, 0x00};
    const uint64_t fn = reinterpret_cast<uint64_t>(&script_native_thunk);
    memcpy(stub, code, sizeof code);
    memcpy(stub + sizeof code, &fn, 8);
    const uint32_t rva = static_cast<uint32_t>(stub_va - home);
    g_tramps[slot] = {pc_rva, rva, pc_base() + pc_rva};
    __atomic_store_n(&g_tramp_count, slot + 1, __ATOMIC_RELEASE);
    *ps5_rva = rva;
    return true;
}

void translate_insn(const ScriptProgramMap& map, const ScriptSpan& s, uint32_t pc_pos, uint8_t* insn, uint8_t ilen, Dir dir) {
    const uint16_t op = dec_op(insn);
    if (op == 139 && ilen == 8) {
        const uint32_t rva = dec_u32(insn + 2, 0);
        uint32_t mapped = 0;
        if (dir == Dir::Ps5ToPc) {
            if (ps5_rva_to_pc_native(rva, &mapped)) enc_u32(insn + 2, 0, mapped);
        } else if (pc_native_to_ps5_rva(rva, &mapped) ||
                   (rva >= kPcHeaderSize && rva < kPcSpare + kPcSpareSize && script_native_tramp(rva, &mapped))) {
            enc_u32(insn + 2, 0, mapped);
        }
    } else if ((op == 126 || op == 133) && ilen == 7) {
        if (dec_op_byte(insn[2], 0) == 0) {
            const uint32_t tgt = dec_u32(insn + 3, 1);
            uint32_t mapped = 0;
            if (map_offset(map, tgt, dir, &mapped)) enc_u32(insn + 3, 1, mapped);
        }
    } else if (is_token_op(op) && (ilen == 6 || (op == 151 && ilen == 7))) {
        const uint32_t tok = dec_u32(insn + 2, 0);
        uint32_t mapped = 0;
        if (map_token(map, tok, dir, &mapped)) enc_u32(insn + 2, 0, mapped);
    } else if (is_branch32(op) && ilen == 6) {
        const int32_t rel = static_cast<int32_t>(dec_u32(insn + 2, 0));
        const int64_t ps5_pos = static_cast<int64_t>(pc_pos) + s.delta;
        const int64_t src_base = (dir == Dir::Ps5ToPc ? ps5_pos : static_cast<int64_t>(pc_pos)) + 2;
        const int64_t dst_base = (dir == Dir::Ps5ToPc ? static_cast<int64_t>(pc_pos) : ps5_pos) + 2;
        const int64_t src_tgt = src_base + rel;
        uint32_t dst_tgt = 0;
        if (src_tgt >= 0 && map_offset(map, static_cast<uint32_t>(src_tgt), dir, &dst_tgt)) {
            const int32_t new_rel = static_cast<int32_t>(static_cast<int64_t>(dst_tgt) - dst_base);
            if (new_rel != rel) enc_u32(insn + 2, 0, static_cast<uint32_t>(new_rel));
        }
    }
}

constexpr uint32_t kPageReadOnly = 0x02, kPageWritable = 0x04 | 0x40;
constexpr uint32_t kMaxProxies = 4, kMaxSpans = 32, kProgHeader = 0x180;
constexpr uint32_t kMaxFrames = 96, kFrameSize = 0x38;

struct ScriptProxy {
    const ScriptProgramMap* map;
    uint64_t real_prog, real_code;
    uint32_t real_size;
    alignas(16) uint8_t fake_prog[kProgHeader];
    void* shadow_raw;
    uint8_t* shadow;
    uint32_t shadow_size;
    uint8_t* baseline;
    uint32_t base_off[kMaxSpans];
    uint32_t span_aligned[kMaxSpans];
    uint32_t prot;
    uint32_t commits;
};
ScriptProxy g_proxies[kMaxProxies];
uint32_t g_proxy_count;

struct ProxyRoot {
    uint64_t real_root;
    uint32_t count;
    alignas(16) uint8_t fake_root[kProgHeader];
    struct { uint64_t prog; uint32_t name, pad; uint32_t t0, t1; } imports[64];
};
static_assert(sizeof(ProxyRoot::imports[0]) == 24, "entrada de importacion");
ProxyRoot g_proxy_roots[kMaxProxies];
uint32_t g_proxy_root_count;

struct RootCacheEntry { uint64_t real, wrapped; };
constexpr uint32_t kRootCacheSize = 64;
RootCacheEntry g_root_cache[kRootCacheSize];
uint32_t g_root_cache_n;

alignas(16) uint8_t g_main_frames[kMaxFrames * kFrameSize];
struct ThreadScriptView {
    ScriptBlock block;
    ScriptContext ctx;
    alignas(16) uint8_t frames[kMaxFrames * kFrameSize];
};

template <uint32_t N>
struct AddrCache {
    uint64_t items[N];
    bool has(uint64_t v) const {
        for (uint32_t i = 0; i < N; i++) {
            const uint64_t cur = __atomic_load_n(&items[i], __ATOMIC_ACQUIRE);
            if (cur == v) return true;
            if (cur == 0) return false;
        }
        return false;
    }
    void add(uint64_t v) {
        if (!v) return;
        for (uint32_t i = 0; i < N; i++) {
            uint64_t cur = __atomic_load_n(&items[i], __ATOMIC_ACQUIRE);
            if (cur == v) return;
            if (cur == 0 && __atomic_compare_exchange_n(&items[i], &cur, v, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                return;
            if (cur == v) return;
        }
    }
};
AddrCache<128> g_ok_tb, g_ok_ctx, g_ok_low, g_unmapped_prog;

const ScriptProgramMap* find_map(uint32_t name) {
    for (uint32_t i = 0; i < vp_script_map_count; i++)
        if (vp_script_maps[i].name == name) return &vp_script_maps[i];
    return nullptr;
}

bool span_bounds(const ScriptProxy& p, const ScriptSpan& s, int64_t* ps5_s, uint32_t* len) {
    const int64_t lo = static_cast<int64_t>(s.pc_start) + s.delta;
    const int64_t hi = static_cast<int64_t>(s.pc_end) + s.delta;
    if (lo < 0 || hi > static_cast<int64_t>(p.real_size) || s.pc_end > p.shadow_size) return false;
    *ps5_s = lo;
    *len = s.pc_end - s.pc_start;
    return true;
}

void populate_proxy(ScriptProxy& p) {
    const ScriptProgramMap& map = *p.map;
    const auto* const real = reinterpret_cast<const uint8_t*>(p.real_code);
    memset(p.shadow, 0, p.shadow_size);
    for (uint32_t si = 0; si < map.span_count && si < kMaxSpans; si++) {
        const ScriptSpan& s = map.spans[si];
        int64_t ps5_s = 0;
        uint32_t len = 0;
        if (!span_bounds(p, s, &ps5_s, &len)) continue;
        memcpy(p.shadow + s.pc_start, real + ps5_s, len);
        uint32_t pos = align_ins(p.shadow, s.pc_start, s.pc_end);
        p.span_aligned[si] = pos;
        while (pos + 2 <= s.pc_end) {
            const uint16_t op = dec_op(p.shadow + pos);
            const uint8_t ilen = op < 530 ? kOpLen[op] : 0;
            if (ilen < 2 || pos + ilen > s.pc_end) {
                pos = align_ins(p.shadow, pos + 1, s.pc_end);
                if (pos + 2 > s.pc_end) break;
                const uint16_t op2 = dec_op(p.shadow + pos);
                if (op2 >= 530 || kOpLen[op2] < 2 || pos + kOpLen[op2] > s.pc_end) { pos++; continue; }
                continue;
            }
            translate_insn(map, s, pos, p.shadow + pos, ilen, Dir::Ps5ToPc);
            pos += ilen;
        }
        memcpy(p.baseline + p.base_off[si], p.shadow + s.pc_start, len);
    }
}

void write_real(uint64_t dst, const uint8_t* src, uint32_t n) {
    if (!n || !host_writable(dst, n)) return;
    memcpy(reinterpret_cast<void*>(dst), src, n);
}

void commit_span(ScriptProxy& p, uint32_t si) {
    const ScriptProgramMap& map = *p.map;
    const ScriptSpan& s = map.spans[si];
    int64_t ps5_s = 0;
    uint32_t len = 0;
    if (!span_bounds(p, s, &ps5_s, &len)) return;
    uint8_t* const base = p.baseline + p.base_off[si];
    const uint8_t* const sh = p.shadow + s.pc_start;
    if (memcmp(sh, base, len) == 0) return;

    uint32_t dirty_lo = len, dirty_hi = 0;
    for (uint32_t i = 0; i < len; i++) {
        if (sh[i] != base[i]) {
            if (i < dirty_lo) dirty_lo = i;
            dirty_hi = i + 1;
        }
    }
    dirty_lo += s.pc_start;
    dirty_hi += s.pc_start;

    uint32_t pos = dirty_lo > s.pc_start + 24 ? align_ins(p.shadow, dirty_lo - 24, s.pc_end) : p.span_aligned[si];
    for (uint32_t k = dirty_lo; k < pos; k++) {
        if (p.shadow[k] != base[k - s.pc_start]) {
            write_real(p.real_code + static_cast<uint32_t>(static_cast<int64_t>(k) + s.delta), &p.shadow[k], 1);
            base[k - s.pc_start] = p.shadow[k];
        }
    }

    while (pos < dirty_hi && pos + 2 <= s.pc_end) {
        const uint16_t op = dec_op(p.shadow + pos);
        const uint8_t ilen = op < 530 ? kOpLen[op] : 0;
        if (ilen < 2 || pos + ilen > s.pc_end) {
            if (pos >= dirty_lo && p.shadow[pos] != base[pos - s.pc_start]) {
                write_real(p.real_code + static_cast<uint32_t>(static_cast<int64_t>(pos) + s.delta), &p.shadow[pos], 1);
                base[pos - s.pc_start] = p.shadow[pos];
            }
            pos++;
            continue;
        }
        if (pos + ilen <= dirty_lo || memcmp(p.shadow + pos, base + (pos - s.pc_start), ilen) == 0) {
            pos += ilen;
            continue;
        }
        uint8_t out[18];
        memcpy(out, p.shadow + pos, ilen);
        translate_insn(map, s, pos, out, ilen, Dir::PcToPs5);
        write_real(p.real_code + static_cast<uint32_t>(static_cast<int64_t>(pos) + s.delta), out, ilen);
        memcpy(base + (pos - s.pc_start), p.shadow + pos, ilen);
        pos += ilen;
    }
    p.commits++;
}

void commit_proxy(ScriptProxy& p, uint64_t off, uint64_t n) {
    const SpinGuard guard(&g_commit_lock);
    const ScriptProgramMap& map = *p.map;
    for (uint32_t si = 0; si < map.span_count && si < kMaxSpans; si++) {
        const ScriptSpan& s = map.spans[si];
        if (n && (off + n <= s.pc_start || off >= s.pc_end)) continue;
        commit_span(p, si);
    }
}

void bind_proxy(ScriptProxy& p, uint64_t real_prog, uint64_t real_code, uint32_t real_size) {
    p.real_prog = real_prog;
    p.real_code = real_code;
    p.real_size = real_size;
    memcpy(p.fake_prog, reinterpret_cast<const void*>(real_prog), kProgHeader);
    const uint64_t sh = reinterpret_cast<uint64_t>(p.shadow);
    memcpy(p.fake_prog + 0xE8, &sh, 8);
    memcpy(p.fake_prog + 0xF8, &p.map->pc_size, 4);
    populate_proxy(p);
}

ScriptProxy* proxy_for_locked(uint64_t real_prog, uint32_t name) {
    const ScriptProgramMap* const map = find_map(name);
    if (!map || !real_prog || !host_readable(real_prog, kProgHeader)) return nullptr;
    uint64_t real_code = 0;
    uint32_t real_size = 0;
    memcpy(&real_code, reinterpret_cast<const void*>(real_prog + 0xE8), 8);
    memcpy(&real_size, reinterpret_cast<const void*>(real_prog + 0xF8), 4);
    if (!real_code || !real_size || !host_readable(real_code, real_size)) return nullptr;

    const uint32_t cnt = __atomic_load_n(&g_proxy_count, __ATOMIC_RELAXED);
    for (uint32_t i = 0; i < cnt; i++) {
        ScriptProxy& p = g_proxies[i];
        if (p.map->name != name) continue;
        if (p.real_prog == real_prog && p.real_code == real_code && p.real_size == real_size) return &p;
        const SpinGuard commit_guard(&g_commit_lock);
        bind_proxy(p, real_prog, real_code, real_size);
        return &p;
    }
    if (cnt >= kMaxProxies) return nullptr;
    const uint32_t shadow_size = (map->pc_size + 0xFFFu) & ~0xFFFu;
    void* const raw = malloc(shadow_size + 0x1000u);
    if (!raw) return nullptr;
    uint32_t base_total = 0;
    for (uint32_t si = 0; si < map->span_count && si < kMaxSpans; si++)
        base_total += map->spans[si].pc_end - map->spans[si].pc_start;
    uint8_t* const baseline = static_cast<uint8_t*>(malloc(base_total ? base_total : 16));
    if (!baseline) { free(raw); return nullptr; }

    ScriptProxy& p = g_proxies[cnt];
    memset(&p, 0, sizeof p);
    p.map = map;
    p.shadow_raw = raw;
    p.shadow = reinterpret_cast<uint8_t*>((reinterpret_cast<uint64_t>(raw) + 0xFFFull) & ~0xFFFull);
    p.shadow_size = shadow_size;
    p.baseline = baseline;
    p.prot = kPageReadOnly;
    uint32_t cur = 0;
    for (uint32_t si = 0; si < map->span_count && si < kMaxSpans; si++) {
        p.base_off[si] = cur;
        cur += map->spans[si].pc_end - map->spans[si].pc_start;
    }
    bind_proxy(p, real_prog, real_code, real_size);
    __atomic_store_n(&g_proxy_count, cnt + 1, __ATOMIC_RELEASE);
    logf("[pe] espejo de guion %08X listo (%u tramos, %u KB)", name, map->span_count, shadow_size >> 10);
    return &p;
}

ScriptProxy* proxy_by_real(uint64_t real_prog) {
    const uint32_t cnt = __atomic_load_n(&g_proxy_count, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < cnt; i++)
        if (g_proxies[i].real_prog == real_prog) return &g_proxies[i];
    return nullptr;
}

uint32_t g_last_sweep_ms;

}

uint64_t pc_script_wrap_root(uint64_t real_root) {
    if (!real_root || !vp_script_map_count) return real_root;
    const uint32_t cached = __atomic_load_n(&g_root_cache_n, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < cached; i++)
        if (g_root_cache[i].real == real_root) return g_root_cache[i].wrapped;

    const SpinGuard guard(&g_shadow_lock);
    const uint32_t cached2 = __atomic_load_n(&g_root_cache_n, __ATOMIC_RELAXED);
    for (uint32_t i = 0; i < cached2; i++)
        if (g_root_cache[i].real == real_root) return g_root_cache[i].wrapped;

    auto cache_result = [&](uint64_t wrapped) {
        const uint32_t n = __atomic_load_n(&g_root_cache_n, __ATOMIC_RELAXED);
        if (n < kRootCacheSize) {
            g_root_cache[n] = {real_root, wrapped};
            __atomic_store_n(&g_root_cache_n, n + 1, __ATOMIC_RELEASE);
        }
        return wrapped;
    };
    if (g_proxy_root_count >= kMaxProxies || !host_readable(real_root, kProgHeader)) return cache_result(real_root);
    uint32_t count = 0;
    uint64_t ranges = 0;
    memcpy(&count, reinterpret_cast<const void*>(real_root + 0x144), 4);
    memcpy(&ranges, reinterpret_cast<const void*>(real_root + 0x148), 8);
    if (!count || count > 64 || !ranges || !host_readable(ranges, uint64_t{count} * 24)) return cache_result(real_root);

    ProxyRoot& pr = g_proxy_roots[g_proxy_root_count];
    memcpy(pr.fake_root, reinterpret_cast<const void*>(real_root), kProgHeader);
    memcpy(pr.imports, reinterpret_cast<const void*>(ranges), uint64_t{count} * 24);
    bool any = false;
    uint32_t root_name = 0;
    memcpy(&root_name, pr.fake_root + 0x10, 4);
    if (ScriptProxy* const self = proxy_for_locked(real_root, root_name)) {
        const uint64_t sh = reinterpret_cast<uint64_t>(self->shadow);
        memcpy(pr.fake_root + 0xE8, &sh, 8);
        memcpy(pr.fake_root + 0xF8, &self->map->pc_size, 4);
        any = true;
    }
    for (uint32_t i = 0; i < count; i++) {
        const uint64_t prog = pr.imports[i].prog;
        if (!prog || !host_readable(prog + 0x10, 4)) continue;
        uint32_t name = 0;
        memcpy(&name, reinterpret_cast<const void*>(prog + 0x10), 4);
        if (ScriptProxy* const p = proxy_for_locked(prog, name)) {
            pr.imports[i].prog = reinterpret_cast<uint64_t>(p->fake_prog);
            any = true;
        }
    }
    if (!any) return cache_result(real_root);
    const uint64_t imp_ptr = reinterpret_cast<uint64_t>(pr.imports);
    memcpy(pr.fake_root + 0x144, &count, 4);
    memcpy(pr.fake_root + 0x148, &imp_ptr, 8);
    pr.real_root = real_root;
    pr.count = count;
    g_proxy_root_count++;
    return cache_result(reinterpret_cast<uint64_t>(pr.fake_root));
}

void pc_script_shadow_sync(ScriptContext* main_ctx, uint64_t heap_addr, uint64_t table_addr) {
    const uint64_t tb = thread_base();
    if (!user_ptr(tb)) return;
    if (!g_ok_tb.has(tb)) {
        if (!host_readable(tb - 0x180, 8)) return;
        g_ok_tb.add(tb);
    }
    uint64_t real_ctx = 0;
    memcpy(&real_ctx, reinterpret_cast<const void*>(tb - 0x180), 8);
    if (!user_ptr(real_ctx) || (real_ctx & 7)) return;
    if (!g_ok_ctx.has(real_ctx)) {
        if (!host_readable(real_ctx, sizeof(ScriptContext))) return;
        g_ok_ctx.add(real_ctx);
    }

    ScriptContext* ctx = main_ctx;
    uint8_t* frames = g_main_frames;
    void** view_slot = nullptr;
    void** tls_slot = nullptr;
    if (thread_hook_script_tls(&view_slot, &tls_slot)) {
        auto* view = static_cast<ThreadScriptView*>(*view_slot);
        if (!view) {
            view = static_cast<ThreadScriptView*>(malloc(sizeof(ThreadScriptView)));
            if (!view) return;
            memset(view, 0, sizeof *view);
            view->block.heap = heap_addr;
            view->block.context = reinterpret_cast<uint64_t>(&view->ctx);
            view->ctx.table = table_addr;
            *view_slot = view;
            *tls_slot = &view->block;
        }
        ctx = &view->ctx;
        frames = view->frames;
    }

    uint64_t real_root = 0;
    memcpy(&real_root, reinterpret_cast<const void*>(real_ctx + 0x20), 8);
    if (real_root) ctx->root = pc_script_wrap_root(real_root);
    memcpy(ctx->rest, reinterpret_cast<const void*>(real_ctx + 0x28), sizeof ctx->rest);

    if (!__atomic_load_n(&g_proxy_count, __ATOMIC_ACQUIRE)) return;
    uint64_t low = 0, top = 0;
    memcpy(&low, ctx->rest + 0x10, 8);
    memcpy(&top, ctx->rest + 0x20, 8);
    if (low < 0x10000 || (low & 7) || top < low || (top - low) % kFrameSize) return;
    const uint64_t n = (top - low) / kFrameSize + 1;
    if (n > kMaxFrames) return;
    if (!g_ok_low.has(low)) {
        if (!host_readable(low, kMaxFrames * kFrameSize)) return;
        g_ok_low.add(low);
    }
    memcpy(frames, reinterpret_cast<const void*>(low), n * kFrameSize);
    for (uint64_t i = 0; i < n; i++) {
        uint8_t* const f = frames + i * kFrameSize;
        uint64_t ip = 0, prog = 0;
        memcpy(&ip, f, 8);
        memcpy(&prog, f + 8, 8);
        ScriptProxy* p = proxy_by_real(prog);
        if (!p && user_ptr(prog) && !g_unmapped_prog.has(prog)) {
            if (host_readable(prog + 0x10, 4)) {
                uint32_t pname = 0;
                memcpy(&pname, reinterpret_cast<const void*>(prog + 0x10), 4);
                const SpinGuard guard(&g_shadow_lock);
                p = proxy_for_locked(prog, pname);
            }
            if (!p) g_unmapped_prog.add(prog);
        }
        if (p) {
            const uint64_t fake_p = reinterpret_cast<uint64_t>(p->fake_prog);
            memcpy(f + 8, &fake_p, 8);
            if (ip >= p->real_code && ip < p->real_code + p->real_size) {
                uint32_t pc_off = 0;
                if (map_offset(*p->map, static_cast<uint32_t>(ip - p->real_code), Dir::Ps5ToPc, &pc_off)) {
                    const uint64_t sh_ip = reinterpret_cast<uint64_t>(p->shadow) + pc_off;
                    memcpy(f, &sh_ip, 8);
                }
            }
        }
    }
    const uint64_t sh_low = reinterpret_cast<uint64_t>(frames);
    const uint64_t sh_top = sh_low + (n - 1) * kFrameSize;
    memcpy(ctx->rest + 0x10, &sh_low, 8);
    memcpy(ctx->rest + 0x20, &sh_top, 8);
}

void pc_script_shadow_sweep() {
    const uint32_t now = clock_ms();
    if (now - g_last_sweep_ms < 100) return;
    g_last_sweep_ms = now;
    const uint32_t cnt = __atomic_load_n(&g_proxy_count, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < cnt; i++) commit_proxy(g_proxies[i], 0, 0);
}

bool pc_script_query(uint64_t at, VirtualRegion* out) {
    const uint32_t cnt = __atomic_load_n(&g_proxy_count, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < cnt; i++) {
        const ScriptProxy& p = g_proxies[i];
        const uint64_t sh = reinterpret_cast<uint64_t>(p.shadow);
        if (at >= sh && at - sh < p.shadow_size) {
            const uint64_t page = at & ~0xFFFull;
            *out = {page, sh, sh + p.shadow_size - page, true, __atomic_load_n(&p.prot, __ATOMIC_ACQUIRE)};
            return true;
        }
    }
    return false;
}

bool pc_script_protect(uint64_t at, uint64_t n, uint32_t prot, uint32_t* old) {
    const uint32_t cnt = __atomic_load_n(&g_proxy_count, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < cnt; i++) {
        ScriptProxy& p = g_proxies[i];
        const uint64_t sh = reinterpret_cast<uint64_t>(p.shadow);
        if (at >= sh && at - sh < p.shadow_size && n <= p.shadow_size - (at - sh)) {
            const uint32_t prev = __atomic_exchange_n(&p.prot, prot, __ATOMIC_ACQ_REL);
            if (old) *old = prev;
            if (!(prot & kPageWritable)) commit_proxy(p, at - sh, n);
            return true;
        }
    }
    return false;
}

}
}
