#include "test_harness.h"

#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "../host/core/sound.h"
#include "../port/pe/abi.h"
#include "../port/pe/gone.h"
#include "../port/pe/page_tell.h"
#include "../port/pe/thread.h"
#include "../port/pe/vicehook.h"
#include "../port/pe/win.h"
#include "../port/pe/win_files.h"
#include "../port/pe/win_gdi.h"
#include "../port/pe/win_sound.h"
#include "../port/rt/folders.h"
#include "../port/rt/host_api.h"
#include "../port/rt/vfs.h"
#include "../port/web/font.h"

using namespace vp;
using namespace vp::pe;

namespace {

// ---------------------------------------------------------------------------
// Host & Win32 glue stubs supporting real win_*.cpp + port/web/font.cpp
// ---------------------------------------------------------------------------

Thread g_thread{};
uint32_t g_clock_ms = 1000;
int g_breathe_calls = 0;

// Mock input state
bool g_mock_shift = false;
int g_mock_mouse_btn[8] = {};
int g_mock_keys[256] = {};
const void* g_mock_win_front = nullptr;
bool g_mock_win_focus = false;
int g_page_pressed_calls = 0;

struct MockPad { uint16_t buttons; uint8_t lt, rt; int16_t lx, ly, rx, ry; };
MockPad g_mock_pad{};

// Mock sound backend capturing voice gains & buffers
struct MockSoundVoice {
    bool open = false;
    bool running = false;
    SoundFormat fmt{};
    SoundGain gain{{1.f, 0.f}, {0.f, 1.f}};
    SoundFilter filter{};
    float speed = 1.f;
    std::vector<SoundPart> queued;
};
MockSoundVoice g_sound_voices[32];
bool g_host_sound_on = true;

// Mock module registry for win_resource.cpp
Module g_modules[4];
int g_module_count = 0;

// Mock VFS for win_path.cpp / win_absent.cpp
struct MockVfsEntry { std::string path; std::vector<uint8_t> data; bool dir; };
std::vector<MockVfsEntry> g_vfs;

// Keep loaded TTF buffers alive for stb_truetype
std::vector<uint8_t> g_ttf_400, g_ttf_600, g_ttf_700, g_ttf_narrow, g_ttf_poster;
bool g_fonts_loaded = false;

template <class Fn>
Fn lookup(const Table* t, const char* name) {
    for (size_t i = 0; i < t->count; i++) {
        if (std::strcmp(t->rows[i].name, name) == 0)
            return reinterpret_cast<Fn>(t->rows[i].fn);
    }
    return nullptr;
}

} // namespace

// ---------------------------------------------------------------------------
// External symbols required by real win_*.cpp and port/web/*.cpp
// ---------------------------------------------------------------------------

// web::host is defined in port/web/base.cpp; configured in main().

extern "C" {
int getPadState(void* out) {
    std::memcpy(out, &g_mock_pad, sizeof(g_mock_pad));
    return 1;
}
int MultiByteToWideChar(UINT, DWORD, LPCSTR in, int n, LPWSTR out, int cap) {
    if (!in) return 0;
    const size_t len = (n < 0) ? (std::strlen(in) + 1) : static_cast<size_t>(n);
    if (!out || cap == 0) return static_cast<int>(len);
    const size_t copy = len < static_cast<size_t>(cap) ? len : static_cast<size_t>(cap);
    for (size_t i = 0; i < copy; i++) out[i] = static_cast<wchar_t>(static_cast<uint8_t>(in[i]));
    return static_cast<int>(copy);
}
int WideCharToMultiByte(UINT, DWORD, LPCWSTR in, int n, char* out, int cap, LPCSTR, BOOL*) {
    if (!in) return 0;
    size_t len = 0;
    if (n < 0) {
        while (in[len]) len++;
        len++;
    } else {
        len = static_cast<size_t>(n);
    }
    if (!out || cap == 0) return static_cast<int>(len);
    const size_t copy = len < static_cast<size_t>(cap) ? len : static_cast<size_t>(cap);
    for (size_t i = 0; i < copy; i++) out[i] = static_cast<char>(in[i] < 0x80 ? in[i] : '?');
    return static_cast<int>(copy);
}
}

namespace vp {

bool host_readable(uint64_t p, uint64_t n) { return p != 0 && n > 0; }
bool host_sound() { return g_host_sound_on; }
void host_hide_pad(uint32_t) {}
int host_key(uint32_t vk) { return vk < 256 ? g_mock_keys[vk] : 0; }
bool host_has_asset(const char*) { return false; }

bool sound_format_ok(const SoundFormat& f) {
    return f.rate >= 8000 && f.rate <= 192000 && (f.channels == 1 || f.channels == 2) &&
           (f.bits == 16 || f.bits == 32);
}
int sound_open(const SoundFormat& f) {
    for (int i = 1; i < 32; i++) {
        if (!g_sound_voices[i].open) {
            g_sound_voices[i] = {};
            g_sound_voices[i].open = true;
            g_sound_voices[i].fmt = f;
            return i;
        }
    }
    return 0;
}
void sound_close(int v) { if (v > 0 && v < 32) g_sound_voices[v].open = false; }
bool sound_queue(int v, const SoundPart& p) {
    if (v <= 0 || v >= 32 || !g_sound_voices[v].open) return false;
    g_sound_voices[v].queued.push_back(p);
    return true;
}
void sound_run(int v, bool on) { if (v > 0 && v < 32) g_sound_voices[v].running = on; }
void sound_gain(int v, const SoundGain& g) { if (v > 0 && v < 32) g_sound_voices[v].gain = g; }
void sound_filter(int v, const SoundFilter& f) { if (v > 0 && v < 32) g_sound_voices[v].filter = f; }
void sound_speed(int v, float s) { if (v > 0 && v < 32) g_sound_voices[v].speed = s; }
bool sound_now(int v, SoundNow* out) {
    if (v <= 0 || v >= 32 || !out) return false;
    *out = {static_cast<int>(g_sound_voices[v].queued.size()), 0, 0};
    return true;
}
bool sound_done(int, uint64_t*) { return false; }
bool sound_waiting(int) { return false; }
void sound_flush(int v) { if (v > 0 && v < 32) g_sound_voices[v].queued.clear(); }
void sound_exit_loop(int) {}

bool vfs_stat(const char* path, VfsStat* out) {
    for (const auto& e : g_vfs) {
        if (!e.dir && e.path == path) {
            if (out) *out = {e.data.size(), 123456789ull, 0};
            return true;
        }
    }
    return false;
}
char* vfs_load(const char* path, size_t* size) {
    for (const auto& e : g_vfs) {
        if (!e.dir && e.path == path) {
            char* p = static_cast<char*>(std::malloc(e.data.size() + 1));
            if (!p) return nullptr;
            if (!e.data.empty()) std::memcpy(p, e.data.data(), e.data.size());
            p[e.data.size()] = 0;
            if (size) *size = e.data.size();
            return p;
        }
    }
    return nullptr;
}
bool vfs_write(const char* path, const void* data, size_t size) {
    for (auto& e : g_vfs) {
        if (!e.dir && e.path == path) {
            e.data.assign(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + size);
            return true;
        }
    }
    g_vfs.push_back({path, std::vector<uint8_t>(static_cast<const uint8_t*>(data),
                                                static_cast<const uint8_t*>(data) + size), false});
    return true;
}
bool vfs_remove(const char* path) {
    for (auto it = g_vfs.begin(); it != g_vfs.end(); ++it) {
        if (!it->dir && it->path == path) { g_vfs.erase(it); return true; }
    }
    return false;
}
bool vfs_rename(const char* from, const char* to) {
    for (auto& e : g_vfs) {
        if (e.path == from) { e.path = to; return true; }
    }
    return false;
}
uint64_t vfs_now() { return 134100000000000000ull; }
bool folder_exists(const char* path) {
    if (!path || !*path) return true;
    for (const auto& e : g_vfs) if (e.dir && e.path == path) return true;
    return false;
}
bool folder_add(const char* path) { g_vfs.push_back({path, {}, true}); return true; }
bool folder_remove(const char* path) {
    for (auto it = g_vfs.begin(); it != g_vfs.end(); ++it) {
        if (it->dir && it->path == path) { g_vfs.erase(it); return true; }
    }
    return false;
}
bool folder_item(const char*, int*, FolderItem*) { return false; }
bool name_matches(const char*, const char*) { return true; }

namespace pe {

Thread* thread_now() { return &g_thread; }
uint32_t clock_ms() { return g_clock_ms; }
void thread_breathe() { g_breathe_calls++; }
void logf(const char*, ...) {}

bool handle_add(Object*) { return true; }
Object* handle_get(void* h) { return static_cast<Object*>(h); }
void* handle_of(const Object* o) { return const_cast<Object*>(o); }
bool handle_drop(void* h) { std::free(h); return true; }

const Module* module_main() {
    return g_module_count > 0 ? &g_modules[0] : nullptr;
}
const Module* module_at(const void* address) {
    if (!address) return g_module_count > 0 ? &g_modules[0] : nullptr;
    for (int i = 0; i < g_module_count; i++) {
        if (g_modules[i].base == address) return &g_modules[i];
    }
    return nullptr;
}
const Module* module_plugin(int index) {
    return (index >= 0 && index < g_module_count) ? &g_modules[index] : nullptr;
}
int module_plugins() { return g_module_count; }

void* find_windows(const char* name) {
    const Table* tables[] = {path_table(), text_table(), resource_table(), absent_table()};
    for (const Table* t : tables) {
        for (size_t i = 0; i < t->count; i++) {
            if (std::strcmp(t->rows[i].name, name) == 0) return t->rows[i].fn;
        }
    }
    return nullptr;
}

bool wave_format(const WaveFormat* f, SoundFormat* out) {
    constexpr uint16_t kPcm = 1, kReal = 3, kExtensible = 0xFFFE;
    if (!f) return false;
    const uint16_t tag = f->tag == kExtensible && f->extra >= 22 ? f->sub_tag : f->tag;
    *out = {f->rate, f->channels, f->bits, tag == kReal};
    return (tag == kPcm || tag == kReal) && sound_format_ok(*out);
}
void sound_pump(const SoundPump*) {}

void page_pressed(const void*) { g_page_pressed_calls++; }
bool window_shift() { return g_mock_shift; }
int window_mouse_button(int vk) { return (vk >= 0 && vk < 8) ? g_mock_mouse_btn[vk] : 0; }
const void* window_front() { return g_mock_win_front; }
bool window_has_focus() { return g_mock_win_focus; }
char letter_of(uint32_t vk) { return (vk >= 'A' && vk <= 'Z') ? static_cast<char>(vk) : 0; }

void gdi_font_face(const wchar_t*, uint16_t* weight, bool* mono, web::Cut* cut) {
    if (weight) *weight = 400;
    if (mono) *mono = false;
    if (cut) *cut = web::Cut::Plain;
}

void gdi_letters_ready() {
    if (g_fonts_loaded) return;
    g_fonts_loaded = true;
    const std::string r = vtest::repo_dir() + "/ref/";
    if (vtest::read_file_bytes(r + "selawik/selawk.ttf", &g_ttf_400))
        web::font_add(400, g_ttf_400.data(), web::Cut::Plain);
    if (vtest::read_file_bytes(r + "selawik/selawksb.ttf", &g_ttf_600))
        web::font_add(600, g_ttf_600.data(), web::Cut::Plain);
    if (vtest::read_file_bytes(r + "selawik/selawkb.ttf", &g_ttf_700))
        web::font_add(700, g_ttf_700.data(), web::Cut::Plain);
    if (vtest::read_file_bytes(r + "barlowcondensed/BarlowCondensed-SemiBold.ttf", &g_ttf_narrow))
        web::font_add(600, g_ttf_narrow.data(), web::Cut::Narrow);
    if (vtest::read_file_bytes(r + "anton/Anton-Regular.ttf", &g_ttf_poster))
        web::font_add(400, g_ttf_poster.data(), web::Cut::Poster);
}

} // namespace pe
} // namespace vp

namespace {

// ---------------------------------------------------------------------------
// Test 1: Uniscribe (win_usp10.cpp) — '?' preserved, fClusterStart, missing glyphs, surrogates
// ---------------------------------------------------------------------------
void test_usp10_shaping_and_properties() {
    const Table* ut = usp10_table();
    const Table* gt = gdi_table();

    struct ScriptItem { int32_t iCharPos; uint16_t a_bits, s_bits; };
    struct ScriptFontProperties {
        int32_t cBytes;
        uint16_t wgBlank, wgDefault, wgInvalid, wgKashida;
        int32_t iKashidaWidth;
    };

    auto CreateCompatibleDC = lookup<MsFn<void*, void*>>(gt, "CreateCompatibleDC");
    auto CreateFontW = lookup<MsFn<void*, int32_t, int32_t, int32_t, int32_t, int32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, const wchar_t*>>(gt, "CreateFontW");
    auto SelectObject = lookup<MsFn<void*, void*, void*>>(gt, "SelectObject");
    auto DeleteObject = lookup<MsFn<int, void*>>(gt, "DeleteObject");
    auto DeleteDC = lookup<MsFn<int, void*>>(gt, "DeleteDC");

    auto ScriptGetFontProperties = lookup<MsFn<int32_t, void*, void**, ScriptFontProperties*>>(ut, "ScriptGetFontProperties");
    auto ScriptItemize = lookup<MsFn<int32_t, const wchar_t*, int, int, const void*, const void*, ScriptItem*, int*>>(ut, "ScriptItemize");
    auto ScriptShape = lookup<MsFn<int32_t, void*, void**, const wchar_t*, int, int, void*, uint16_t*, uint16_t*, uint16_t*, int*>>(ut, "ScriptShape");
    auto ScriptPlace = lookup<MsFn<int32_t, void*, void**, const uint16_t*, int, const uint16_t*, void*, int*, int32_t*, int32_t*>>(ut, "ScriptPlace");
    auto ScriptFreeCache = lookup<MsFn<int32_t, void**>>(ut, "ScriptFreeCache");

    void* dc = CreateCompatibleDC(nullptr);
    void* font = CreateFontW(-24, 0, 0, 0, 600, 0, 0, 0, 0, 0, 0, 0, 0, L"Segoe UI");
    T_CHECK(dc && font);
    void* old_font = SelectObject(dc, font);
    void* sc = nullptr;

    // 1. ScriptGetFontProperties: wgDefault MUST NOT be '?' (otherwise VIronMan drops every '?'!)
    ScriptFontProperties sfp{};
    sfp.cBytes = sizeof(sfp);
    T_EQ(ScriptGetFontProperties(dc, &sc, &sfp), 0);
    T_NE(sfp.wgDefault, static_cast<uint16_t>('?'));
    T_EQ(sfp.wgDefault, static_cast<uint16_t>(0));
    T_EQ(sfp.wgInvalid, static_cast<uint16_t>(0xFFFFu));
    T_EQ(sfp.wgBlank, static_cast<uint16_t>(' '));

    // 2. Shape string containing '?' -> '?' must NOT be dropped or equal wgDefault, fClusterStart (0x10) set!
    const wchar_t text[] = L"STATUS? MK-85?!";
    const int n_chars = 15;
    ScriptItem items[8] = {};
    int n_items = 0;
    T_EQ(ScriptItemize(text, n_chars, 8, nullptr, nullptr, items, &n_items), 0);
    T_GE(n_items, 1);

    uint16_t glyphs[32] = {};
    uint16_t logclust[32] = {};
    uint16_t sva[32] = {};
    int n_glyphs = 0;
    T_EQ(ScriptShape(dc, &sc, text, n_chars, 32, &items[0].a_bits, glyphs, logclust, sva, &n_glyphs), 0);
    T_EQ(n_glyphs, n_chars);

    // Check '?' at index 6 and 13
    T_NE(glyphs[6], sfp.wgDefault);
    T_NE(glyphs[6], sfp.wgInvalid);
    T_NE(glyphs[13], sfp.wgDefault);
    for (int i = 0; i < n_glyphs; i++) {
        T_CHECK_MSG((sva[i] & 0x10u) != 0, "fClusterStart missing at glyph %d (sva=0x%x)", i, sva[i]);
        T_EQ(logclust[i], static_cast<uint16_t>(i));
    }

    // 3. ScriptPlace produces valid positive advances & total ABC
    int adv[32] = {};
    int32_t goff[64] = {};
    int32_t abc[3] = {};
    T_EQ(ScriptPlace(dc, &sc, glyphs, n_glyphs, sva, &items[0].a_bits, adv, goff, abc), 0);
    int sum_adv = 0;
    for (int i = 0; i < n_glyphs; i++) {
        T_GT(adv[i], 0);
        sum_adv += adv[i];
    }
    T_EQ(abc[1], sum_adv);

    // 4. Missing glyph (PUA U+E888) maps to wgDefault!
    const wchar_t missing_str[3] = {L'A', static_cast<wchar_t>(0xE888), L'B'};
    n_glyphs = 0;
    T_EQ(ScriptShape(dc, &sc, missing_str, 3, 32, &items[0].a_bits, glyphs, logclust, sva, &n_glyphs), 0);
    T_EQ(n_glyphs, 3);
    T_NE(glyphs[0], sfp.wgDefault);
    T_EQ(glyphs[1], sfp.wgDefault);
    T_NE(glyphs[2], sfp.wgDefault);

    // 5. UTF-16 surrogate pair (U+1F680 = 0xD83D 0xDE80) handled cleanly as 1 cluster without splitting!
    const wchar_t surr_str[4] = {L'X', static_cast<wchar_t>(0xD83D), static_cast<wchar_t>(0xDE80), L'Y'};
    n_glyphs = 0;
    T_EQ(ScriptShape(dc, &sc, surr_str, 4, 32, &items[0].a_bits, glyphs, logclust, sva, &n_glyphs), 0);
    T_EQ(n_glyphs, 3); // 'X', single cluster for surrogate pair, 'Y'
    T_EQ(logclust[0], 0u);
    T_EQ(logclust[1], 1u);
    T_EQ(logclust[2], 1u); // low surrogate maps to same glyph cluster as high surrogate
    T_EQ(logclust[3], 2u);
    T_CHECK((sva[0] & 0x10u) != 0);
    T_CHECK((sva[1] & 0x10u) != 0);
    T_CHECK((sva[2] & 0x10u) != 0);

    T_EQ(ScriptFreeCache(&sc), 0);
    SelectObject(dc, old_font);
    DeleteObject(font);
    DeleteDC(dc);
}

// ---------------------------------------------------------------------------
// Test 2: GDI (win_gdi.cpp + port/web/font.cpp) — GetGlyphIndicesW, GetGlyphOutlineW, perf
// ---------------------------------------------------------------------------
void test_gdi_glyphs_metrics_and_perf() {
    const Table* gt = gdi_table();

    struct GlyphMetrics {
        uint32_t gmBlackBoxX, gmBlackBoxY;
        int32_t gmptGlyphOriginX, gmptGlyphOriginY;
        int16_t gmCellIncX, gmCellIncY;
    };
    struct LogFontW {
        int32_t lfHeight, lfWidth, lfEscapement, lfOrientation, lfWeight;
        uint8_t lfItalic, lfUnderline, lfStrikeOut, lfCharSet, lfOutPrecision, lfClipPrecision, lfQuality, lfPitchAndFamily;
        wchar_t lfFaceName[32];
    };
    struct NewTextMetricW {
        int32_t tmHeight, tmAscent, tmDescent, tmInternalLeading, tmExternalLeading, tmAveCharWidth, tmMaxCharWidth, tmWeight, tmOverhang, tmDigitizedAspectX, tmDigitizedAspectY;
        wchar_t tmFirstChar, tmLastChar, tmDefaultChar, tmBreakChar;
        uint8_t tmItalic, tmUnderlined, tmStruckOut, tmPitchAndFamily, tmCharSet;
        uint32_t ntmFlags, ntmSizeEM, ntmCellHeight, ntmAvgWidth;
    };
    struct NewTextMetricExW { NewTextMetricW ntmTm; uint32_t fsUsb[4], fsCsb[2]; };

    auto CreateCompatibleDC = lookup<MsFn<void*, void*>>(gt, "CreateCompatibleDC");
    auto CreateFontW = lookup<MsFn<void*, int32_t, int32_t, int32_t, int32_t, int32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, const wchar_t*>>(gt, "CreateFontW");
    auto SelectObject = lookup<MsFn<void*, void*, void*>>(gt, "SelectObject");
    auto DeleteObject = lookup<MsFn<int, void*>>(gt, "DeleteObject");
    auto DeleteDC = lookup<MsFn<int, void*>>(gt, "DeleteDC");
    auto GetGlyphIndicesW = lookup<MsFn<uint32_t, void*, const wchar_t*, int, uint16_t*, uint32_t>>(gt, "GetGlyphIndicesW");
    auto GetGlyphOutlineW = lookup<MsFn<uint32_t, void*, uint32_t, uint32_t, GlyphMetrics*, uint32_t, void*, const void*>>(gt, "GetGlyphOutlineW");
    auto EnumFontFamiliesExW = lookup<MsFn<int, void*, const void*, MsFn<int, const void*, const void*, uint32_t, int64_t>, int64_t, uint32_t>>(gt, "EnumFontFamiliesExW");

    void* dc = CreateCompatibleDC(nullptr);
    void* font = CreateFontW(-32, 0, 0, 0, 400, 0, 0, 0, 0, 0, 0, 0, 0, L"Segoe UI");
    T_CHECK(dc && font);
    void* stock_font = SelectObject(dc, font);
    T_CHECK(stock_font != nullptr);

    // 1. GetGlyphIndicesW with GGI_MARK_NONEXISTING_GLYPHS (0x1)
    const wchar_t probe[5] = {L'A', L'?', L'0', static_cast<wchar_t>(0xE888), static_cast<wchar_t>(0x9F99)};
    uint16_t gi[5] = {};
    T_EQ(GetGlyphIndicesW(dc, probe, 5, gi, 1u), 5u);
    T_NE(gi[0], 0xFFFFu);
    T_NE(gi[1], 0xFFFFu);
    T_NE(gi[2], 0xFFFFu);
    T_EQ(gi[3], 0xFFFFu); // PUA missing -> 0xFFFF!
    T_EQ(gi[4], 0xFFFFu); // CJK missing from Selawik -> 0xFFFF!

    // 2. GetGlyphOutlineW GRAY8 bitmap + pitch alignment + coverage + metrics
    constexpr uint32_t kGgoGray8 = 6;
    for (uint32_t ch : {'A', '?', '8', 'M'}) {
        GlyphMetrics gm{};
        const uint32_t need = GetGlyphOutlineW(dc, ch, kGgoGray8, &gm, 0, nullptr, nullptr);
        T_GT(need, 0u);
        T_NE(need, 0xFFFFFFFFu);
        T_GT(gm.gmBlackBoxX, 0u);
        T_GT(gm.gmBlackBoxY, 0u);
        T_GT(gm.gmCellIncX, 0);
        const uint32_t expected_stride = (gm.gmBlackBoxX + 3u) & ~3u;
        T_EQ(need, expected_stride * gm.gmBlackBoxY);

        std::vector<uint8_t> buf(need, 0xFF);
        const uint32_t wrote = GetGlyphOutlineW(dc, ch, kGgoGray8, &gm, need, buf.data(), nullptr);
        T_EQ(wrote, need);
        int nonzero = 0;
        for (uint8_t v : buf) {
            T_LE(v, 64);
            if (v > 0) nonzero++;
        }
        T_GT(nonzero, 10);

        // Buffer too small -> GDI_ERROR
        T_EQ(GetGlyphOutlineW(dc, ch, kGgoGray8, &gm, need - 1, buf.data(), nullptr), 0xFFFFFFFFu);
    }

    // 3. EnumFontFamiliesExW: non-NUL-terminated 32-char lfFaceName (ASan checks OOB!) + non-zero metrics
    LogFontW lf{};
    for (int i = 0; i < 32; i++) lf.lfFaceName[i] = L'A'; // intentionally no NUL terminator!
    struct EnumCapture { bool called = false; int32_t height = 0; int32_t ascent = 0; };
    static EnumCapture cap;
    cap = {};
    auto enum_cb = [](const void*, const void* ntm_p, uint32_t, int64_t) VP_MS -> int {
        const auto* ntm = static_cast<const NewTextMetricExW*>(ntm_p);
        cap.called = true;
        cap.height = ntm->ntmTm.tmHeight;
        cap.ascent = ntm->ntmTm.tmAscent;
        return 1;
    };
    EnumFontFamiliesExW(dc, &lf, enum_cb, 0, 0);
    T_CHECK(cap.called);
    T_GT(cap.height, 0);
    T_GT(cap.ascent, 0);

    // 4. SelectObject dangling-return safety: deleting a selected font, then selecting another must NOT return freed ptr
    void* font2 = CreateFontW(-20, 0, 0, 0, 400, 0, 0, 0, 0, 0, 0, 0, 0, L"Segoe UI");
    T_CHECK(font2 != nullptr);
    SelectObject(dc, font2);
    DeleteObject(font2); // deferred free while still selected
    void* prev_after_del = SelectObject(dc, font); // releases font2; must NOT return dangling font2!
    T_CHECK(prev_after_del != font2);

    // 5. Throughput benchmark: 5,000 cached GetGlyphOutlineW(GRAY8) calls (ensures no 600B web::Style copy regression)
    std::vector<uint8_t> scratch(4096);
    GlyphMetrics gm{};
    // Warm ASCII cache
    for (uint32_t c = '!'; c <= '~'; c++) {
        GetGlyphOutlineW(dc, c, kGgoGray8, &gm, static_cast<uint32_t>(scratch.size()), scratch.data(), nullptr);
    }
    const auto t0 = std::chrono::steady_clock::now();
    for (int iter = 0; iter < 5000; iter++) {
        const uint32_t c = '!' + static_cast<uint32_t>(iter % 94);
        const uint32_t r = GetGlyphOutlineW(dc, c, kGgoGray8, &gm, static_cast<uint32_t>(scratch.size()), scratch.data(), nullptr);
        T_NE(r, 0xFFFFFFFFu);
    }
    const auto t1 = std::chrono::steady_clock::now();
    const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    std::printf("    [perf] 5000x GetGlyphOutlineW(GRAY8) = %.2f ms (%.2f us/call)\n", ms, (ms * 1000.0) / 5000.0);
    // Even under ASan+UBSan, fast cached lookup without 600B web::Style copies runs well under 250 ms
    T_LT(ms, 250.0);

    SelectObject(dc, stock_font);
    DeleteObject(font);
    DeleteDC(dc);
}

// ---------------------------------------------------------------------------
// Test 3: XAudio2 (win_xaudio.cpp) — echo send does NOT double dry volume, IXAPO chain works
// ---------------------------------------------------------------------------
struct MockXapo;
int g_xapo_lock_calls = 0;
int g_xapo_process_calls = 0;
int g_xapo_setparams_calls = 0;
uint32_t g_xapo_last_param = 0;

struct MockXapo {
    void* const* vtbl;
    uint32_t refs;
};
static VP_MS int32_t xapo_qi(MockXapo* self, const uint32_t*, void** out) { if (out) *out = self; self->refs++; return 0; }
static VP_MS uint32_t xapo_addref(MockXapo* self) { return ++self->refs; }
static VP_MS uint32_t xapo_release(MockXapo* self) { return --self->refs; }
static VP_MS int32_t xapo_getreg(MockXapo*, void**) { return 0; }
static VP_MS int32_t xapo_issupp(MockXapo*, const void*, const void*, void**) { return 0; }
static VP_MS int32_t xapo_init(MockXapo*, const void*, uint32_t) { return 0; }
static VP_MS void xapo_reset(MockXapo*) {}
static VP_MS int32_t xapo_lock(MockXapo*, uint32_t, const void*, uint32_t, const void*) { g_xapo_lock_calls++; return 0; }
static VP_MS void xapo_unlock(MockXapo*) {}
static VP_MS void xapo_process(MockXapo*, uint32_t, const void*, uint32_t, void*, int) { g_xapo_process_calls++; }
static VP_MS uint32_t xapo_calc_in(MockXapo*, uint32_t n) { return n; }
static VP_MS uint32_t xapo_calc_out(MockXapo*, uint32_t n) { return n; }
static VP_MS void xapo_setparams(MockXapo*, const void* p, uint32_t sz) {
    g_xapo_setparams_calls++;
    if (p && sz >= 4) std::memcpy(&g_xapo_last_param, p, 4);
}
static VP_MS void xapo_getparams(MockXapo*, void* p, uint32_t sz) {
    if (p && sz >= 4) std::memcpy(p, &g_xapo_last_param, 4);
}

static void* const kMockXapoVtbl[] = {
    reinterpret_cast<void*>(&xapo_qi),
    reinterpret_cast<void*>(&xapo_addref),
    reinterpret_cast<void*>(&xapo_release),
    reinterpret_cast<void*>(&xapo_getreg),
    reinterpret_cast<void*>(&xapo_issupp),
    reinterpret_cast<void*>(&xapo_init),
    reinterpret_cast<void*>(&xapo_reset),
    reinterpret_cast<void*>(&xapo_lock),
    reinterpret_cast<void*>(&xapo_unlock),
    reinterpret_cast<void*>(&xapo_process),
    reinterpret_cast<void*>(&xapo_calc_in),
    reinterpret_cast<void*>(&xapo_calc_out),
    reinterpret_cast<void*>(&xapo_setparams),
    reinterpret_cast<void*>(&xapo_getparams),
};

void test_xaudio_echo_gain_and_xapo() {
    for (auto& v : g_sound_voices) v = {};
    g_xapo_lock_calls = g_xapo_process_calls = g_xapo_setparams_calls = 0;
    g_xapo_last_param = 0;

    const Table* xt = xaudio_table();
    auto XAudio2Create = lookup<MsFn<int32_t, void**, uint32_t, uint32_t>>(xt, "XAudio2Create");
    T_CHECK(XAudio2Create != nullptr);

    struct Com { void** vtbl; };
    Com* engine = nullptr;
    T_EQ(XAudio2Create(reinterpret_cast<void**>(&engine), 0, 1), 0);
    T_CHECK(engine != nullptr);

    // IXAudio2 vtable: [2] Release, [5] CreateSourceVoice, [6] CreateSubmixVoice, [7] CreateMasteringVoice
    auto CreateMaster = reinterpret_cast<MsFn<int32_t, Com*, Com**, uint32_t, uint32_t, uint32_t, const wchar_t*, const void*, uint32_t>>(engine->vtbl[7]);
    auto CreateSubmix = reinterpret_cast<MsFn<int32_t, Com*, Com**, uint32_t, uint32_t, uint32_t, uint32_t, const void*, const void*>>(engine->vtbl[6]);
    auto CreateSource = reinterpret_cast<MsFn<int32_t, Com*, Com**, const WaveFormat*, uint32_t, float, const void*, const void*, const void*>>(engine->vtbl[5]);
    auto ReleaseEngine = reinterpret_cast<MsFn<uint32_t, Com*>>(engine->vtbl[2]);

    Com* master = nullptr;
    T_EQ(CreateMaster(engine, &master, 2, 48000, 0, nullptr, nullptr, 0), 0);
    T_CHECK(master != nullptr);

    // Build XAUDIO2_EFFECT_DESCRIPTOR + XAUDIO2_EFFECT_CHAIN matching VIronMan's echo submix
    #pragma pack(push, 1)
    struct EffectDesc { void* pEffect; int32_t InitialState; uint32_t OutputChannels; };
    struct EffectChain { uint32_t EffectCount; const EffectDesc* pEffectDescriptors; };
    struct SendDesc { uint32_t flags; Com* to; };
    struct SendList { uint32_t count; const SendDesc* list; };
    #pragma pack(pop)

    MockXapo xapo{kMockXapoVtbl, 1};
    EffectDesc ed{&xapo, 1, 1};
    EffectChain ec{1, &ed};

    Com* echo_submix = nullptr;
    T_EQ(CreateSubmix(engine, &echo_submix, 1, 48000, 0, 0, nullptr, &ec), 0);
    T_CHECK(echo_submix != nullptr);

    // Voice vtable: [2] SetEffectChain, [5] GetEffectState, [6] SetEffectParameters, [12] SetVolume, [16] SetOutputMatrix, [18] DestroyVoice
    auto GetEffectState = reinterpret_cast<MsFn<void, Com*, uint32_t, int*>>(echo_submix->vtbl[5]);
    auto SetEffectParameters = reinterpret_cast<MsFn<int32_t, Com*, uint32_t, const void*, uint32_t, uint32_t>>(echo_submix->vtbl[6]);

    uint32_t param = 0x12345678u;
    T_EQ(SetEffectParameters(echo_submix, 0, &param, sizeof(param), 0), 0);
    int enabled = 0;
    GetEffectState(echo_submix, 0, &enabled);
    T_EQ(enabled, 1);

    // Route source voice to BOTH [master, echo_submix] just like VIronMan!
    SendDesc sends[2] = {{0, master}, {0, echo_submix}};
    SendList sl{2, sends};
    WaveFormat wf{};
    wf.tag = 1; wf.channels = 1; wf.rate = 48000; wf.bits = 16;
    wf.block = 2; wf.bytes_per_second = 96000;

    Com* src = nullptr;
    T_EQ(CreateSource(engine, &src, &wf, 0, 2.0f, nullptr, &sl, nullptr), 0);
    T_CHECK(src != nullptr);

    // Find backend sound voice and verify dry gain is <= 1.0 (NOT doubled to 2.0 by the echo send!)
    int active_slot = -1;
    for (int i = 1; i < 32; i++) if (g_sound_voices[i].open) { active_slot = i; break; }
    T_GT(active_slot, 0);
    const SoundGain g = g_sound_voices[active_slot].gain;
    const float max_gain = std::fmax(std::fmax(g.to_left[0], g.to_left[1]),
                                     std::fmax(g.to_right[0], g.to_right[1]));
    T_LE(max_gain, 1.05f); // MUST NOT double to 2.0 and clip!
    T_GT(max_gain, 0.5f);  // Must still actually be audible!

    ReleaseEngine(engine);
}

// ---------------------------------------------------------------------------
// Test 4: win_input.cpp — VK_RSHIFT, VK_MBUTTON, VkKeyScanA OEM, no spurious input_waiting
// ---------------------------------------------------------------------------
void test_win_input() {
    const Table* it = input_table();
    auto GetAsyncKeyState = lookup<MsFn<int16_t, int>>(it, "GetAsyncKeyState");
    auto VkKeyScanA = lookup<MsFn<int16_t, char>>(it, "VkKeyScanA");
    struct PadState { uint32_t packet; MockPad pad; };
    auto XInputGetState = lookup<MsFn<uint32_t, uint32_t, PadState*>>(it, "XInputGetState");

    // 1. VK_RSHIFT (0xA1) & VK_LSHIFT (0xA0) & VK_SHIFT (0x10)
    g_mock_shift = true;
    T_CHECK((GetAsyncKeyState(0x10) & 0x8000) != 0);
    T_CHECK((GetAsyncKeyState(0xA0) & 0x8000) != 0);
    T_CHECK((GetAsyncKeyState(0xA1) & 0x8000) != 0);
    g_mock_shift = false;
    T_EQ(GetAsyncKeyState(0xA1), 0);

    // 2. VK_LBUTTON (0x01), VK_RBUTTON (0x02), VK_MBUTTON (0x04 — default PC scanner key)
    g_mock_mouse_btn[1] = 0x8000;
    T_CHECK((GetAsyncKeyState(0x01) & 0x8000) != 0);
    g_mock_mouse_btn[1] = 0;
    g_mock_keys[0x04] = 0x8000;
    T_CHECK((GetAsyncKeyState(0x04) & 0x8000) != 0);
    g_mock_keys[0x04] = 0;

    // 3. VkKeyScanA OEM punctuation keys (all must return valid VK != -1)
    const char* oem_chars = "-=[]\\;',./`";
    for (const char* p = oem_chars; *p; p++) {
        const int16_t v = VkKeyScanA(*p);
        T_CHECK_MSG(v != -1, "VkKeyScanA('%c') returned -1", *p);
        T_GT(v & 0xFF, 0);
    }
    T_EQ(VkKeyScanA('a'), static_cast<int16_t>('A'));
    T_EQ(VkKeyScanA('A'), static_cast<int16_t>(0x100 | 'A'));

    // 4. Gamepad press with NO Win32 window MUST NOT trigger spurious input_waiting()
    input_answered();
    g_mock_win_front = nullptr;
    g_mock_win_focus = false;
    g_mock_pad = {};
    PadState ps{};
    T_EQ(XInputGetState(0, &ps), 0u);
    g_mock_pad.buttons = 0x1000; // A button pressed
    T_EQ(XInputGetState(0, &ps), 0u);
    T_CHECK(!input_waiting());
}

// ---------------------------------------------------------------------------
// Test 5: win_path, win_resource, win_text, win_absent edge & safety tests
// ---------------------------------------------------------------------------
void test_path_resource_text_absent() {
    // --- win_path.cpp: null-safety on GetFileAttributesExW / A ---
    const Table* pt = path_table();
    auto GetFileAttributesExW = lookup<MsFn<int, const wchar_t*, int, void*>>(pt, "GetFileAttributesExW");
    auto GetFileAttributesExA = lookup<MsFn<int, const char*, int, void*>>(pt, "GetFileAttributesExA");
    g_vfs.clear();
    vfs_write("plugins/vironman.ini", "abc", 3);
    // Passing out == nullptr must NOT dereference null!
    T_EQ(GetFileAttributesExW(L"C:\\VicePort\\plugins\\VIronMan.ini", 0, nullptr), 0);
    T_EQ(GetFileAttributesExA("C:\\VicePort\\plugins\\VIronMan.ini", 0, nullptr), 0);
    uint8_t fad[36] = {};
    T_EQ(GetFileAttributesExW(L"C:\\VicePort\\plugins\\VIronMan.ini", 0, fad), 1);

    // --- win_resource.cpp: real PE64 .rsrc FindResourceW/A, EnumResourceNamesA, nullptr module ---
    vtest::PeImageBuilder pe;
    pe.init(0x40000, 0x10000, 0x10000);
    const std::vector<uint8_t> suit_bytes = {'V', 'S', 'U', '5', 1, 2, 3, 4};
    const std::vector<uint8_t> snd_bytes = {'R', 'I', 'F', 'F', 9, 8, 7, 6};
    pe.build_rsrc({
        {"SUIT", 0, "IT", 0, suit_bytes},
        {"SOUND", 0, "BLAST", 0, snd_bytes},
    });
    Image img_obj{};
    img_obj.base = pe.buf.data();
    img_obj.size = pe.buf.size();
    g_modules[0] = {};
    g_modules[0].name = "VIronMan.asi";
    g_modules[0].base = pe.buf.data();
    g_modules[0].size = pe.buf.size();
    g_modules[0].image = &img_obj;
    g_module_count = 1;

    const Table* rt = resource_table();
    auto FindResourceA = lookup<MsFn<const void*, void*, const char*, const char*>>(rt, "FindResourceA");
    auto LoadResource = lookup<MsFn<void*, void*, const void*>>(rt, "LoadResource");
    auto SizeofResource = lookup<MsFn<uint32_t, void*, const void*>>(rt, "SizeofResource");
    auto EnumResourceNamesA = lookup<MsFn<int, void*, const char*, MsFn<int, void*, const char*, char*, int64_t>, int64_t>>(rt, "EnumResourceNamesA");

    const void* r_suit = FindResourceA(pe.buf.data(), "IT", "SUIT");
    T_CHECK(r_suit != nullptr);
    T_EQ(SizeofResource(pe.buf.data(), r_suit), 8u);
    void* p_suit = LoadResource(pe.buf.data(), r_suit);
    T_CHECK(p_suit && std::memcmp(p_suit, suit_bytes.data(), 8) == 0);

    // nullptr module defaults to primary module
    T_CHECK(FindResourceA(nullptr, "BLAST", "SOUND") != nullptr);

    // EnumResourceNamesA clears last_error on success
    set_error(kErrFileNotFound);
    static std::vector<std::string> enum_names;
    enum_names.clear();
    auto res_cb = [](void*, const char*, char* name, int64_t) VP_MS -> int {
        enum_names.push_back(name);
        return 1;
    };
    T_EQ(EnumResourceNamesA(pe.buf.data(), "SUIT", res_cb, 0), 1);
    T_EQ(enum_names.size(), 1u);
    T_CHECK(enum_names[0] == "IT");
    T_EQ(thread_now()->last_error, 0u);

    // --- win_text.cpp: NormalizeString empty string ---
    const Table* tt = text_table();
    auto NormalizeString = lookup<MsFn<int, int, const wchar_t*, int, wchar_t*, int>>(tt, "NormalizeString");
    wchar_t norm_out[16] = {};
    set_error(kErrBadParameter);
    T_EQ(NormalizeString(1, L"", 0, norm_out, 16), 0);
    T_EQ(thread_now()->last_error, 0u);
    T_EQ(NormalizeString(1, L"ABC", 3, norm_out, 16), 3);
    T_EQ(norm_out[0], L'A');

    // --- win_absent.cpp: GetRawInputBuffer size query ---
    const Table* at = absent_table();
    auto GetRawInputBuffer = lookup<MsFn<uint32_t, void*, uint32_t*, uint32_t>>(at, "GetRawInputBuffer");
    uint32_t cb_size = 999u;
    const uint32_t rib = GetRawInputBuffer(nullptr, &cb_size, 24u);
    T_EQ(rib, 0u);
    T_EQ(cb_size, 0u);
}

} // namespace

int main() {
    web::host = {
        []() { g_breathe_calls++; },
        [](const char*) {},
        []() -> uint32_t { return g_clock_ms; },
        nullptr, nullptr, nullptr, nullptr
    };
    T_RUN(test_usp10_shaping_and_properties);
    T_RUN(test_gdi_glyphs_metrics_and_perf);
    T_RUN(test_xaudio_echo_gain_and_xapo);
    T_RUN(test_win_input);
    T_RUN(test_path_resource_text_absent);
    return vtest::summary("test_win32_compat");
}
