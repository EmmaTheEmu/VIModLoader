#include "pc_script.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "../../host/core/game_clock.h"
#include "../../host/core/native_bridge.h"
#include "../../host/core/script_types.h"
#include "../../host/core/spawn.h"
#include "../win32/pcimage.h"
#include "abi.h"
#include "host_api.h"
#include "host_script_map.h"
#include "pc_natives.h"
#include "pc_tick.h"
#include "thread.h"

namespace vp {
namespace pe {
void logf(const char* format, ...) __attribute__((format(printf, 1, 2)));
namespace {

struct Context { uint64_t table; uint64_t pad[3]; uint64_t root; uint8_t rest[0xD8]; };
static_assert(offsetof(Context, root) == 0x20 && sizeof(Context) == 0x100, "contexto");
struct Heap { uint8_t unknown[0x1610]; uint64_t slots; uint32_t pad, stride; uint8_t rest[0x100]; };
struct Block { uint8_t unknown[0x1470]; uint64_t heap, context; uint8_t rest[0x100]; };
static_assert(offsetof(Heap, slots) == 0x1610 && offsetof(Heap, stride) == 0x161C, "monton");
static_assert(offsetof(Block, heap) == 0x1470 && offsetof(Block, context) == 0x1478, "bloque");
constexpr int kMethodProgram = 4;
Context g_context;
Heap g_heap;
Block g_block;

constexpr uint32_t kMostRanges = 64;
constexpr uint64_t kFirst[] = {kObjectTask, kPedTask, kVehicleTask};
constexpr uint32_t kFirstCount = sizeof kFirst / sizeof kFirst[0];
struct Module { uint8_t unknown[kModuleTypes]; uint64_t types; };
struct Program { uint8_t unknown[0x144]; uint32_t count; uint64_t ranges; uint8_t rest[0x40]; };
static_assert(offsetof(Program, count) == 0x144 && offsetof(Program, ranges) == 0x148 && offsetof(Module, types) == 0x30, "programa");
struct View {
    uint64_t real;
    const TypeRange* from;
    uint32_t from_count;
    Program program;
    Module modules[kFirstCount];
    TypeRange ranges[kMostRanges];
    alignas(8) uint8_t types[kFirstCount][kTypeSize];
};
constexpr int kViews = 8;
View g_views[kViews];

void fill(View* v) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < kFirstCount; i++) {
        uint32_t token;
        const uint64_t type = script_type(v->real, kFirst[i], &token);
        if (!type) continue;
        memcpy(v->types[i], reinterpret_cast<const void*>(type), kTypeSize);
        v->modules[i].types = reinterpret_cast<uint64_t>(v->types[i]);
        v->ranges[n++] = {reinterpret_cast<uint64_t>(&v->modules[i]), 0, token, token + 1};
    }
    logf("[pe] programa de guion %#llx: %u tablas de tipos; de crear cosas, %u de %u", static_cast<unsigned long long>(v->real), v->from_count, n, kFirstCount);
    for (uint32_t i = 0; i < v->from_count && n < kMostRanges; i++) v->ranges[n++] = v->from[i];
    v->program.count = n;
    v->program.ranges = reinterpret_cast<uint64_t>(v->ranges);
}
uint64_t view_of(uint64_t real) {
    const TypeRange* from;
    const uint32_t count = script_ranges(real, &from);
    if (!count) return 0;
    for (View& v : g_views) {
        if (v.real && v.real != real) continue;
        if (!v.real || v.from != from || v.from_count != count) v.real = real, v.from = from, v.from_count = count, fill(&v);
        return reinterpret_cast<uint64_t>(&v.program);
    }
    return real;
}

// --- Generic PC 1.0.2.1 script bytecode VM shadow proxy ---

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

bool token_ps5_to_pc(const ScriptProgramMap& map, uint32_t ps5_tok, uint32_t* pc_tok) {
    for (uint32_t i = 0; i < map.token_count; i++)
        if (map.tokens[i].ps5_token == ps5_tok) return *pc_tok = map.tokens[i].pc_token, true;
    return false;
}
bool token_pc_to_ps5(const ScriptProgramMap& map, uint32_t pc_tok, uint32_t* ps5_tok) {
    for (uint32_t i = 0; i < map.token_count; i++)
        if (map.tokens[i].pc_token == pc_tok) return *ps5_tok = map.tokens[i].ps5_token, true;
    return false;
}

bool pc_to_ps5(const ScriptProgramMap& map, uint32_t pc_off, uint32_t* ps5_off) {
    for (uint32_t i = 0; i < map.call_count; i++)
        if (map.calls[i].pc_target == pc_off) return *ps5_off = map.calls[i].ps5_target, true;
    for (uint32_t i = 0; i < map.span_count; i++) {
        const ScriptSpan& s = map.spans[i];
        if (pc_off >= s.pc_start && pc_off < s.pc_end) {
            const int64_t r = static_cast<int64_t>(pc_off) + s.delta;
            if (r >= 0) return *ps5_off = static_cast<uint32_t>(r), true;
        }
    }
    return false;
}
bool ps5_to_pc(const ScriptProgramMap& map, uint32_t ps5_off, uint32_t* pc_off) {
    for (uint32_t i = 0; i < map.call_count; i++)
        if (map.calls[i].ps5_target == ps5_off) return *pc_off = map.calls[i].pc_target, true;
    for (uint32_t i = 0; i < map.span_count; i++) {
        const ScriptSpan& s = map.spans[i];
        const int64_t lo = static_cast<int64_t>(s.pc_start) + s.delta;
        const int64_t hi = static_cast<int64_t>(s.pc_end) + s.delta;
        if (static_cast<int64_t>(ps5_off) >= lo && static_cast<int64_t>(ps5_off) < hi)
            return *pc_off = static_cast<uint32_t>(static_cast<int64_t>(ps5_off) - s.delta), true;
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

// SysV->Win64 trampoline pool in pc_spare for mod-injected script NATIVE handlers (e.g. ring camera).
constexpr uint32_t kMaxTramps = 64, kTrampStride = 32;
struct NativeTramp { uint32_t pc_rva, ps5_rva; uint64_t target; };
NativeTramp g_tramps[kMaxTramps];
uint32_t g_tramp_count;
uint8_t* g_tramp_page;

void script_native_thunk(uint32_t slot, NativeCtx* ctx) {
    if (slot >= g_tramp_count) return;
    const uint64_t target = g_tramps[slot].target;
    if (!target) return;
    pc_script_sync_live();
    if (!thread_ensure_gs()) return;
    reinterpret_cast<MsFn<void, PcNativeContext*>>(target)(reinterpret_cast<PcNativeContext*>(ctx));
}

bool script_native_tramp(uint32_t pc_rva, uint32_t* ps5_rva) {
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
    // mov rsi, rdi; mov edi, slot; jmp qword ptr [rip+0]; <script_native_thunk>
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
    g_tramp_count = slot + 1;
    *ps5_rva = rva;
    return true;
}

constexpr uint32_t kPageReadOnly = 0x02, kPageWritable = 0x04 | 0x40;
constexpr uint32_t kMaxProxies = 4, kMaxSpans = 32;
constexpr uint32_t kProgHeader = 0x180;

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
ProxyRoot g_proxy_root;

constexpr uint32_t kMaxFrames = 96, kFrameSize = 0x38;
alignas(16) uint8_t g_shadow_frames[kMaxFrames * kFrameSize];

const ScriptProgramMap* find_map(uint32_t name) {
    for (uint32_t i = 0; i < vp_script_map_count; i++)
        if (vp_script_maps[i].name == name) return &vp_script_maps[i];
    return nullptr;
}

void populate_proxy(ScriptProxy& p) {
    const ScriptProgramMap& map = *p.map;
    const auto* const real = reinterpret_cast<const uint8_t*>(p.real_code);
    memset(p.shadow, 0, p.shadow_size);
    for (uint32_t si = 0; si < map.span_count && si < kMaxSpans; si++) {
        const ScriptSpan& s = map.spans[si];
        const int64_t ps5_s = static_cast<int64_t>(s.pc_start) + s.delta;
        const int64_t ps5_e = static_cast<int64_t>(s.pc_end) + s.delta;
        if (ps5_s < 0 || ps5_e > static_cast<int64_t>(p.real_size) || s.pc_end > p.shadow_size) continue;
        const uint32_t len = s.pc_end - s.pc_start;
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
            if (op == 139 && ilen == 8) {
                const uint32_t ps5_rva = dec_u32(p.shadow + pos + 2, 0);
                uint32_t pc_rva = 0;
                if (ps5_rva_to_pc_native(ps5_rva, &pc_rva)) enc_u32(p.shadow + pos + 2, 0, pc_rva);
            } else if ((op == 126 || op == 133) && ilen == 7) {
                if (dec_op_byte(p.shadow[pos + 2], 0) == 0) {
                    const uint32_t ps5_tgt = dec_u32(p.shadow + pos + 3, 1);
                    uint32_t pc_tgt = 0;
                    if (ps5_to_pc(map, ps5_tgt, &pc_tgt)) enc_u32(p.shadow + pos + 3, 1, pc_tgt);
                }
            } else if (is_token_op(op) && (ilen == 6 || (op == 151 && ilen == 7))) {
                const uint32_t ps5_tok = dec_u32(p.shadow + pos + 2, 0);
                uint32_t pc_tok = 0;
                if (token_ps5_to_pc(map, ps5_tok, &pc_tok)) enc_u32(p.shadow + pos + 2, 0, pc_tok);
            } else if (is_branch32(op) && ilen == 6) {
                const int32_t rel = static_cast<int32_t>(dec_u32(p.shadow + pos + 2, 0));
                const int64_t ps5_tgt = static_cast<int64_t>(pos) + s.delta + 2 + rel;
                uint32_t pc_tgt = 0;
                if (ps5_tgt >= 0 && ps5_to_pc(map, static_cast<uint32_t>(ps5_tgt), &pc_tgt)) {
                    const int32_t new_rel = static_cast<int32_t>(static_cast<int64_t>(pc_tgt) - static_cast<int64_t>(pos + 2));
                    if (new_rel != rel) enc_u32(p.shadow + pos + 2, 0, static_cast<uint32_t>(new_rel));
                }
            }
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
    const int64_t ps5_s = static_cast<int64_t>(s.pc_start) + s.delta;
    const int64_t ps5_e = static_cast<int64_t>(s.pc_end) + s.delta;
    if (ps5_s < 0 || ps5_e > static_cast<int64_t>(p.real_size) || s.pc_end > p.shadow_size) return;
    const uint32_t len = s.pc_end - s.pc_start;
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
    if (dirty_lo < pos) {
        for (uint32_t k = dirty_lo; k < pos; k++) {
            if (p.shadow[k] != base[k - s.pc_start]) {
                write_real(p.real_code + static_cast<uint32_t>(static_cast<int64_t>(k) + s.delta), &p.shadow[k], 1);
                base[k - s.pc_start] = p.shadow[k];
            }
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
        if (pos + ilen <= dirty_lo) { pos += ilen; continue; }
        if (memcmp(p.shadow + pos, base + (pos - s.pc_start), ilen) == 0) { pos += ilen; continue; }

        uint8_t out[18];
        memcpy(out, p.shadow + pos, ilen);
        const uint32_t ps5_pos = static_cast<uint32_t>(static_cast<int64_t>(pos) + s.delta);
        if (op == 139 && ilen == 8) {
            const uint32_t pc_rva = dec_u32(out + 2, 0);
            uint32_t ps5_rva = 0;
            if (pc_native_to_ps5_rva(pc_rva, &ps5_rva)) {
                enc_u32(out + 2, 0, ps5_rva);
            } else if (pc_rva >= kPcHeaderSize && pc_rva < kPcSpare + kPcSpareSize && script_native_tramp(pc_rva, &ps5_rva)) {
                enc_u32(out + 2, 0, ps5_rva);
            }
        } else if ((op == 126 || op == 133) && ilen == 7) {
            if (dec_op_byte(out[2], 0) == 0) {
                const uint32_t pc_tgt = dec_u32(out + 3, 1);
                uint32_t ps5_tgt = 0;
                if (pc_to_ps5(map, pc_tgt, &ps5_tgt)) enc_u32(out + 3, 1, ps5_tgt);
            }
        } else if (is_token_op(op) && (ilen == 6 || (op == 151 && ilen == 7))) {
            const uint32_t pc_tok = dec_u32(out + 2, 0);
            uint32_t ps5_tok = 0;
            if (token_pc_to_ps5(map, pc_tok, &ps5_tok)) enc_u32(out + 2, 0, ps5_tok);
        } else if (is_branch32(op) && ilen == 6) {
            const int32_t rel = static_cast<int32_t>(dec_u32(out + 2, 0));
            const int64_t pc_tgt = static_cast<int64_t>(pos + 2) + rel;
            uint32_t ps5_tgt = 0;
            if (pc_tgt >= 0 && pc_to_ps5(map, static_cast<uint32_t>(pc_tgt), &ps5_tgt)) {
                const int32_t new_rel = static_cast<int32_t>(static_cast<int64_t>(ps5_tgt) - static_cast<int64_t>(ps5_pos + 2));
                enc_u32(out + 2, 0, static_cast<uint32_t>(new_rel));
            }
        }
        write_real(p.real_code + ps5_pos, out, ilen);
        memcpy(base + (pos - s.pc_start), p.shadow + pos, ilen);
        pos += ilen;
    }
    p.commits++;
}

void commit_proxy(ScriptProxy& p, uint64_t off, uint64_t n) {
    const ScriptProgramMap& map = *p.map;
    for (uint32_t si = 0; si < map.span_count && si < kMaxSpans; si++) {
        const ScriptSpan& s = map.spans[si];
        if (n && (off + n <= s.pc_start || off >= s.pc_end)) continue;
        commit_span(p, si);
    }
}

ScriptProxy* proxy_for(uint64_t real_prog, uint32_t name) {
    const ScriptProgramMap* const map = find_map(name);
    if (!map || !real_prog || !host_readable(real_prog, kProgHeader)) return nullptr;
    uint64_t real_code = 0;
    uint32_t real_size = 0;
    memcpy(&real_code, reinterpret_cast<const void*>(real_prog + 0xE8), 8);
    memcpy(&real_size, reinterpret_cast<const void*>(real_prog + 0xF8), 4);
    if (!real_code || !real_size || !host_readable(real_code, real_size)) return nullptr;

    for (uint32_t i = 0; i < g_proxy_count; i++) {
        ScriptProxy& p = g_proxies[i];
        if (p.map->name != name) continue;
        if (p.real_prog == real_prog && p.real_code == real_code && p.real_size == real_size) return &p;
        p.real_prog = real_prog, p.real_code = real_code, p.real_size = real_size;
        memcpy(p.fake_prog, reinterpret_cast<const void*>(real_prog), kProgHeader);
        const uint64_t sh = reinterpret_cast<uint64_t>(p.shadow);
        memcpy(p.fake_prog + 0xE8, &sh, 8);
        memcpy(p.fake_prog + 0xF8, &map->pc_size, 4);
        populate_proxy(p);
        return &p;
    }
    if (g_proxy_count >= kMaxProxies) return nullptr;
    const uint32_t shadow_size = (map->pc_size + 0xFFFu) & ~0xFFFu;
    void* const raw = malloc(shadow_size + 0x1000u);
    if (!raw) return nullptr;
    uint32_t base_total = 0;
    for (uint32_t si = 0; si < map->span_count && si < kMaxSpans; si++)
        base_total += map->spans[si].pc_end - map->spans[si].pc_start;
    uint8_t* const baseline = static_cast<uint8_t*>(malloc(base_total ? base_total : 16));
    if (!baseline) { free(raw); return nullptr; }

    ScriptProxy& p = g_proxies[g_proxy_count++];
    memset(&p, 0, sizeof p);
    p.map = map;
    p.real_prog = real_prog;
    p.real_code = real_code;
    p.real_size = real_size;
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
    memcpy(p.fake_prog, reinterpret_cast<const void*>(real_prog), kProgHeader);
    const uint64_t sh = reinterpret_cast<uint64_t>(p.shadow);
    memcpy(p.fake_prog + 0xE8, &sh, 8);
    memcpy(p.fake_prog + 0xF8, &map->pc_size, 4);
    populate_proxy(p);
    logf("[pe] espejo de guion %08X listo (%u tramos, %u KB)", name, map->span_count, shadow_size >> 10);
    return &p;
}

struct RootCacheEntry { uint64_t real, wrapped; };
constexpr uint32_t kRootCacheSize = 64;
RootCacheEntry g_root_cache[kRootCacheSize];
uint32_t g_root_cache_n;
uint32_t g_root_lock;

uint64_t wrap_root(uint64_t real_root) {
    if (!real_root || !vp_script_map_count) return real_root;
    if (g_proxy_root.real_root == real_root && g_proxy_root.count)
        return reinterpret_cast<uint64_t>(g_proxy_root.fake_root);
    const uint32_t cached = __atomic_load_n(&g_root_cache_n, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < cached; i++)
        if (g_root_cache[i].real == real_root) return g_root_cache[i].wrapped;
    while (__atomic_exchange_n(&g_root_lock, 1u, __ATOMIC_ACQUIRE)) __builtin_ia32_pause();
    const uint32_t cached2 = __atomic_load_n(&g_root_cache_n, __ATOMIC_RELAXED);
    for (uint32_t i = 0; i < cached2; i++) {
        if (g_root_cache[i].real == real_root) {
            const uint64_t w = g_root_cache[i].wrapped;
            __atomic_store_n(&g_root_lock, 0u, __ATOMIC_RELEASE);
            return w;
        }
    }
    auto finish = [&](uint64_t wrapped) {
        const uint32_t n = __atomic_load_n(&g_root_cache_n, __ATOMIC_RELAXED);
        if (n < kRootCacheSize) {
            g_root_cache[n] = {real_root, wrapped};
            __atomic_store_n(&g_root_cache_n, n + 1, __ATOMIC_RELEASE);
        }
        __atomic_store_n(&g_root_lock, 0u, __ATOMIC_RELEASE);
        return wrapped;
    };
    if (!host_readable(real_root, kProgHeader)) return finish(real_root);
    uint32_t count = 0;
    uint64_t ranges = 0;
    memcpy(&count, reinterpret_cast<const void*>(real_root + 0x144), 4);
    memcpy(&ranges, reinterpret_cast<const void*>(real_root + 0x148), 8);
    if (!count || count > 64 || !ranges || !host_readable(ranges, uint64_t{count} * 24)) return finish(real_root);

    memcpy(g_proxy_root.fake_root, reinterpret_cast<const void*>(real_root), kProgHeader);
    memcpy(g_proxy_root.imports, reinterpret_cast<const void*>(ranges), uint64_t{count} * 24);
    bool any = false;
    uint32_t root_name = 0;
    memcpy(&root_name, g_proxy_root.fake_root + 0x10, 4);
    if (ScriptProxy* const self = proxy_for(real_root, root_name)) {
        const uint64_t sh = reinterpret_cast<uint64_t>(self->shadow);
        memcpy(g_proxy_root.fake_root + 0xE8, &sh, 8);
        memcpy(g_proxy_root.fake_root + 0xF8, &self->map->pc_size, 4);
        any = true;
    }
    for (uint32_t i = 0; i < count; i++) {
        const uint64_t prog = g_proxy_root.imports[i].prog;
        if (!prog || !host_readable(prog + 0x10, 4)) continue;
        uint32_t name = 0;
        memcpy(&name, reinterpret_cast<const void*>(prog + 0x10), 4);
        if (ScriptProxy* const p = proxy_for(prog, name)) {
            g_proxy_root.imports[i].prog = reinterpret_cast<uint64_t>(p->fake_prog);
            any = true;
        }
    }
    if (!any) return finish(real_root);
    const uint64_t imp_ptr = reinterpret_cast<uint64_t>(g_proxy_root.imports);
    memcpy(g_proxy_root.fake_root + 0x144, &count, 4);
    memcpy(g_proxy_root.fake_root + 0x148, &imp_ptr, 8);
    g_proxy_root.real_root = real_root;
    g_proxy_root.count = count;
    return finish(reinterpret_cast<uint64_t>(g_proxy_root.fake_root));
}

ScriptProxy* proxy_by_real(uint64_t real_prog) {
    for (uint32_t i = 0; i < g_proxy_count; i++)
        if (g_proxies[i].real_prog == real_prog) return &g_proxies[i];
    return nullptr;
}

// --- Held script tasks ---

constexpr int kHeld = 32;
struct Held {
    ScriptHold job;
    bool used, makes;
    bool let_go;
    uint32_t order;
    alignas(16) uint64_t words[8];
};
Held g_held[kHeld];
uint64_t g_slots[kHeld];
uint32_t g_order;
PcScriptStats g_stats;
const uint64_t g_error[8] = {};

constexpr uint32_t kStrong = 0x80000002u;
uint32_t handle_of(int i) { return kStrong | static_cast<uint32_t>(i) << 4; }
int index_of(uint32_t handle) {
    const uint32_t i = handle >> 4 & 0xffffff;
    return i < kHeld && handle == handle_of(static_cast<int>(i)) && g_held[i].used && !g_held[i].let_go ? static_cast<int>(i) : -1;
}
void clear(int i) { g_held[i].used = false, g_slots[i] = 0; }

void look(int i) {
    Held& h = g_held[i];
    const uint32_t status = script_task_look(&h.job, h.words);
    if (h.job.table) return;
    const bool good = status == kTaskDone && h.words[4] == 0;
    (good ? g_stats.done : g_stats.refused)++;
    if (h.makes && status != kTaskDone) {
        h.words[2] = (h.words[2] & ~(uint64_t{0xff} << 16)) | uint64_t{kTaskDone} << 16;
        h.words[4] = reinterpret_cast<uint64_t>(g_error), h.words[5] = h.words[6] = 0;
    }
    if (!good) logf("[pe] una tarea pedida por el mod acabo mal: estado %u", status);
    else if (g_stats.done == 1 || g_stats.done % 10 == 0) logf("[pe] tareas del mod acabadas: %u", g_stats.done);
    if (h.let_go) clear(i);
}
int place() {
    int best = -1;
    for (int i = 0; i < kHeld; i++) {
        if (!g_held[i].used) return i;
        if (!g_held[i].job.table && (best < 0 || static_cast<int32_t>(g_held[i].order - g_held[best].order) < 0)) best = i;
    }
    return best;
}

uint64_t program(uint64_t) {
    while (clock_stands_in())
        if (!thread_yield(0)) return 0;
    const uint64_t real = script_program();
    if (real) g_context.root = wrap_root(real);
    if (!real || place() < 0 || spawn_slots_free() == 0) return 0;
    return view_of(real);
}
void pin(uint64_t* holder, uint64_t task) {
    if (!holder) return;
    *holder = 0;
    const int i = place();
    ScriptHold job;
    if (i < 0 || !script_hold(task, &job)) return;
    const uint64_t by = bridge_stats().last_id;
    Held& h = g_held[i];
    h = {job, true, by == kCreateObject || by == kCreatePed || by == kCreateVehicle, false, g_order++, {}};
    g_slots[i] = reinterpret_cast<uint64_t>(h.words) | uint64_t{1} << 56;
    *holder = handle_of(i);
    look(i);
}
void unpin(uint64_t* holder, uint64_t) {
    const int i = holder ? index_of(static_cast<uint32_t>(*holder)) : -1;
    if (i < 0) return;
    *holder = 0;
    if (g_held[i].job.table) g_held[i].let_go = true, g_slots[i] = 0;
    else clear(i);
}

}

template <uint32_t N>
struct AddrCache {
    uint64_t items[N];
    uint32_t count;
    bool has(uint64_t v) const {
        const uint32_t n = __atomic_load_n(&count, __ATOMIC_ACQUIRE);
        for (uint32_t i = 0; i < n; i++)
            if (items[i] == v) return true;
        return false;
    }
    void add(uint64_t v) {
        if (has(v)) return;
        const uint32_t idx = __atomic_fetch_add(&count, 0u, __ATOMIC_RELAXED);
        if (idx >= N) return;
        const uint32_t slot = __atomic_fetch_add(&count, 1u, __ATOMIC_ACQ_REL);
        if (slot < N) items[slot] = v;
        else __atomic_store_n(&count, N, __ATOMIC_RELEASE);
    }
};
AddrCache<128> g_ok_tb, g_ok_ctx, g_ok_low, g_unmapped_prog;

void pc_script_sync_live() {
    const uint64_t tb = thread_base();
    if (tb < 0x10000 || (tb >> 47)) return;
    if (!g_ok_tb.has(tb)) {
        if (!host_readable(tb - 0x180, 8)) return;
        g_ok_tb.add(tb);
    }
    uint64_t real_ctx = 0;
    memcpy(&real_ctx, reinterpret_cast<const void*>(tb - 0x180), 8);
    if (real_ctx < 0x10000 || (real_ctx >> 47) || (real_ctx & 7)) return;
    if (!g_ok_ctx.has(real_ctx)) {
        if (!host_readable(real_ctx, sizeof g_context)) return;
        g_ok_ctx.add(real_ctx);
    }
    uint64_t real_root = 0;
    memcpy(&real_root, reinterpret_cast<const void*>(real_ctx + 0x20), 8);
    if (real_root) g_context.root = wrap_root(real_root);
    memcpy(g_context.rest, reinterpret_cast<const void*>(real_ctx + 0x28), sizeof g_context.rest);

    if (!g_proxy_count) return;
    uint64_t low = 0, top = 0;
    memcpy(&low, g_context.rest + 0x10, 8); // +0x38
    memcpy(&top, g_context.rest + 0x20, 8); // +0x48
    if (low < 0x10000 || (low & 7) || top < low || (top - low) % kFrameSize) return;
    const uint64_t n = (top - low) / kFrameSize + 1;
    if (n > kMaxFrames) return;
    if (!g_ok_low.has(low)) {
        if (!host_readable(low, kMaxFrames * kFrameSize)) return;
        g_ok_low.add(low);
    }
    memcpy(g_shadow_frames, reinterpret_cast<const void*>(low), n * kFrameSize);
    for (uint64_t i = 0; i < n; i++) {
        uint8_t* const f = g_shadow_frames + i * kFrameSize;
        uint64_t ip = 0, prog = 0;
        memcpy(&ip, f, 8);
        memcpy(&prog, f + 8, 8);
        ScriptProxy* p = proxy_by_real(prog);
        if (!p && prog >= 0x10000 && !(prog >> 47) && !g_unmapped_prog.has(prog)) {
            if (host_readable(prog + 0x10, 4)) {
                uint32_t pname = 0;
                memcpy(&pname, reinterpret_cast<const void*>(prog + 0x10), 4);
                p = proxy_for(prog, pname);
            }
            if (!p) g_unmapped_prog.add(prog);
        }
        if (p) {
            const uint64_t fake_p = reinterpret_cast<uint64_t>(p->fake_prog);
            memcpy(f + 8, &fake_p, 8);
            if (ip >= p->real_code && ip < p->real_code + p->real_size) {
                uint32_t pc_off = 0;
                if (ps5_to_pc(*p->map, static_cast<uint32_t>(ip - p->real_code), &pc_off)) {
                    const uint64_t sh_ip = reinterpret_cast<uint64_t>(p->shadow) + pc_off;
                    memcpy(f, &sh_ip, 8);
                }
            }
        }
    }
    const uint64_t sh_low = reinterpret_cast<uint64_t>(g_shadow_frames);
    const uint64_t sh_top = sh_low + (n - 1) * kFrameSize;
    memcpy(g_context.rest + 0x10, &sh_low, 8);
    memcpy(g_context.rest + 0x20, &sh_top, 8);
}

bool pc_script_query(uint64_t at, uint64_t* base, uint64_t* alloc_base, uint64_t* size, uint32_t* prot) {
    for (uint32_t i = 0; i < g_proxy_count; i++) {
        const ScriptProxy& p = g_proxies[i];
        const uint64_t sh = reinterpret_cast<uint64_t>(p.shadow);
        if (at >= sh && at - sh < p.shadow_size) {
            const uint64_t page = at & ~0xFFFull;
            *base = page;
            *alloc_base = sh;
            *size = sh + p.shadow_size - page;
            *prot = p.prot;
            return true;
        }
    }
    return false;
}

bool pc_script_protect(uint64_t at, uint64_t n, uint32_t prot, uint32_t* old) {
    for (uint32_t i = 0; i < g_proxy_count; i++) {
        ScriptProxy& p = g_proxies[i];
        const uint64_t sh = reinterpret_cast<uint64_t>(p.shadow);
        if (at >= sh && at - sh < p.shadow_size && n <= p.shadow_size - (at - sh)) {
            if (old) *old = p.prot;
            p.prot = prot;
            if (!(prot & kPageWritable)) commit_proxy(p, at - sh, n);
            return true;
        }
    }
    return false;
}

uint32_t g_last_sweep_ms;
void pc_script_frame() {
    pc_script_sync_live();
    if (const uint64_t real = script_program()) g_context.root = wrap_root(real);
    const uint32_t now = clock_ms();
    if (now - g_last_sweep_ms >= 100) {
        g_last_sweep_ms = now;
        for (uint32_t i = 0; i < g_proxy_count; i++) commit_proxy(g_proxies[i], 0, 0);
    }
    for (int i = 0; i < kHeld; i++)
        if (g_held[i].used && g_held[i].job.table) look(i);
}

PcScriptStats pc_script_stats() {
    PcScriptStats s = g_stats;
    s.held = 0;
    for (const Held& h : g_held) s.held += h.used;
    return s;
}

void* pc_script_install(uint64_t image) {
    uint64_t table[kPcScriptMethods];
    for (uint64_t& method : table) method = image + kPcNothing;
    table[kMethodProgram] = image + kPcScriptProgram;
    memcpy(reinterpret_cast<void*>(image + kPcScriptTable), table, sizeof table);
    pc_known(kPcScriptTable, sizeof table);
    g_context.table = image + kPcScriptTable;
    g_heap.slots = reinterpret_cast<uint64_t>(g_slots), g_heap.stride = sizeof g_slots[0];
    g_block.heap = reinterpret_cast<uint64_t>(&g_heap), g_block.context = reinterpret_cast<uint64_t>(&g_context);
    return &g_block;
}

uint64_t pc_script_call(PcCall which) {
    switch (which) {
    case PcCall::ScriptProgram: return reinterpret_cast<uint64_t>(&Ms<&program>::call);
    case PcCall::Pin: return reinterpret_cast<uint64_t>(&Ms<&pin>::call);
    case PcCall::Unpin: return reinterpret_cast<uint64_t>(&Ms<&unpin>::call);
    default: return 0;
    }
}

}
}
