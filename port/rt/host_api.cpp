#include "host_api.h"

#include <stdio.h>
#include <string.h>

#include "all_natives.h"
#include "asked.h"
#include "app_icons.h"
#include "assets.h"
#include "bc7.h"
#include "controls.h"
#include "d3d_overlay.h"
#include "game_clock.h"
#include "host_slots.h"
#include "images.h"
#include "made_images.h"
#include "keyask.h"
#include "keys.h"
#include "overlay.h"
#include "pad.h"
#include "padgate.h"
#include "pckeys.h"
#include "page_sheet.h"
#include "scene_depth.h"
#include "spaced.h"
#include "surface.h"
#include "screen.h"
#include "soundout.h"
#include "tick.h"
#include "turn_meter.h"
#include "typing.h"
#include "ui.h"
#include "vfs.h"

extern "C" {
int sceKernelVirtualQuery(const void* address, int flags, void* info, size_t size);
void logLine(const char* s);
void* malloc(size_t);
void free(void*);
}

extern "C" {
void nativeInit(uint64_t id);
uint64_t* nativeCall();
}

namespace vp {
namespace {
struct Region {
    uint64_t begin, end;
    int64_t offset;
    int32_t protection;
    int32_t type;
    uint8_t rest[40];
};
static_assert(sizeof(Region) == 72, "SceKernelVirtualQueryInfo");
constexpr int kCanRead = 1, kCanWrite = 2;
constexpr int kThisOrNext = 1;
}

uint32_t host_ms() { return clock_ms(); }

const Region* region_of(uint64_t at) {
    constexpr int kKept = 8;
    static Region kept[kKept];
    static uint32_t when;
    static int next;
    const uint32_t now = clock_ms();
    if (now != when) {
        memset(kept, 0, sizeof kept);
        when = now;
    }
    for (const Region& r : kept)
        if (at >= r.begin && at < r.end) return &r;
    Region r{};
    int failed;
    {
        const Timed timed(kCostQuery);
        failed = sceKernelVirtualQuery(reinterpret_cast<const void*>(at), 0, &r, sizeof r);
    }
    if (failed || at < r.begin || at >= r.end) return nullptr;
    kept[next] = r;
    const Region* const found = &kept[next];
    next = (next + 1) % kKept;
    return found;
}

static bool allowed(uint64_t p, uint64_t n, int what) {
    if (n == 0 || p + n < p) return false;
    for (uint64_t at = p; at < p + n;) {
        const Region* const r = region_of(at);
        if (!r || (r->protection & what) != what) return false;
        at = r->end;
    }
    return true;
}
bool host_readable(uint64_t p, uint64_t n) { return allowed(p, n, kCanRead); }
bool host_writable(uint64_t p, uint64_t n) { return allowed(p, n, kCanWrite); }
HostRegion host_region_now(uint64_t at) {
    Region r{};
    if (sceKernelVirtualQuery(reinterpret_cast<const void*>(at), 0, &r, sizeof r) || at < r.begin || at >= r.end) return {};
    return {r.begin, r.end, true, (r.protection & kCanRead) != 0, (r.protection & kCanWrite) != 0};
}
HostRegion host_region(uint64_t at) {
    if (const Region* const r = region_of(at)) return {r->begin, r->end, true, (r->protection & kCanRead) != 0, (r->protection & kCanWrite) != 0};
    Region next{};
    const Timed timed(kCostQuery);
    const bool more = sceKernelVirtualQuery(reinterpret_cast<const void*>(at), kThisOrNext, &next, sizeof next) == 0 && next.begin > at;
    return {at, more ? next.begin : ~0ull, false, false, false};
}

bool g_own_page;
bool (*g_menu_is_open)();
void host_set_menu(bool (*is_open)()) { g_menu_is_open = is_open, keys_set_muted(&host_menu_open); }
bool host_menu_open() { return g_own_page || (g_menu_is_open && g_menu_is_open()); }
int host_key(uint32_t vk) { return keys_state(vk); }
bool host_key_held(uint32_t vk) { return keys_held(vk); }
int host_key_text(uint32_t vk, char* out, int cap) { return typing_text(vk, out, cap); }
void host_key_claim(uint32_t vk) { keys_claim(vk); }
void host_pad_read() { keyask_pad_read(); }
void host_set_mouse(bool (*wanted)(), void (*moved)(const HostMouse&)) { keys_set_mouse(wanted, moved); }
void host_set_window(bool (*in_front)()) { controls_set_window(in_front); }
const char* host_button_names(const char* s, char* out, size_t room, bool symbols) { return pckeys_text(s, out, room, symbols); }
const char* host_key_name(const char* s, char* out, size_t room, bool symbols) { return pckeys_key(s, out, room, symbols); }
bool host_mod_has_pad() { return keys_mod_has_pad(); }
uint32_t host_pad() { return g_own_page ? 0 : pad_physical(); }
uint32_t host_own_pad() { return pad_physical(); }
bool host_asset_size(const char* path, uint32_t* w, uint32_t* h) {
    const int entry = asset_find(path);
    if (entry < 0) return false;
    *w = asset_at(entry)->w, *h = asset_at(entry)->h;
    return *w && *h;
}
bool host_has_asset(const char* path) { return asset_find(path) >= 0; }
void host_hide_pad(uint32_t buttons) { padgate_hide(buttons); }
bool host_sound() {
    static int state = -1;
    if (state >= 0) return state;
    const VfsFile* const f = vfs_find("mods/viceport.ini");
    const auto says = [&](const char* what) {
        const size_t n = strlen(what);
        for (uint32_t i = 0; f && f->data && i + n <= f->size; i++)
            if ((!i || f->data[i - 1] == '\n') && !memcmp(f->data + i, what, n)) return true;
        return false;
    };
    return state = soundout_start(says("sonido=apunta") ? SoundWay::Note : says("sonido=no") ? SoundWay::Off : SoundWay::Play);
}
void host_sound_frame() { soundout_frame(); }
int host_native_count() { return any_native_count(); }
void host_log(const char* line) { logLine(line); }
void host_rect(float x, float y, float w, float h, uint32_t rgba) {
    ui::asked(ui::Ask::Rect, 0, 0, rgba, x, y, w, h);
    ui::overlay_rect(x, y, w, h, rgba);
}
void host_text(const char* s, float x, float y, float size, uint32_t rgba, int align) {
    ui::asked(ui::Ask::Text, 0, align, rgba, x, y, 0.f, size, s, s ? static_cast<uint32_t>(strlen(s)) : 0);
    ui::overlay_text(s, x, y, size, rgba, align);
}
float host_text_width(const char* s, float size) {
    char shown[256];
    return ui::overlay_text_width(spaced_one(s) && spaced_measured(s) ? s : pckeys_text(s, shown, sizeof shown), size);
}
void host_screen(float* w, float* h) {
    const ui::ScreenSize px = ui::screen_size();
    *w = static_cast<float>(px.w), *h = static_cast<float>(px.h);
}
bool host_image(const char* path, float x, float y, float w, float h, uint32_t rgba) {
    const int id = ui::image_open(path);
    ui::asked(ui::Ask::Image, id, 1, rgba, x, y, w, h, path, path ? static_cast<uint32_t>(strlen(path)) : 0);
    if (id < 0) return false;
    if ((rgba & 0xff) == 0) return ui::image_prepare(id), true;
    ui::overlay_image_tint(id, x, y, w, h, rgba);
    return ui::image_ready(id);
}
bool host_start_script(void (*main)(), bool runs_paused) { return script_start(main, runs_paused); }
static bool paused_turn() {
    constexpr uint64_t kPauseMenuActive = 0x720E1FEEB8C2F549ull;
    nativeInit(kPauseMenuActive);
    const uint64_t* const paused = nativeCall();
    if (!paused || !*reinterpret_cast<const uint8_t*>(paused)) return false;
    keys_frame();
    return true;
}
static bool g_mods_paused;
void host_allow_pause() { g_mods_paused = true, tick_allow_pause(&paused_turn); }
void host_own_page(bool open) {
    g_own_page = open, keys_set_muted(&host_menu_open);
    if (!g_mods_paused) tick_allow_pause(open ? &paused_turn : nullptr);
}
void host_runs_paused() { script_runs_paused(); }
bool host_in_pause() { return tick_in_pause(); }
bool host_borrow_turn(uint32_t (*real_ms)(), uint32_t ms, void (*work)(void*), void* user) { return tick_borrow(real_ms, ms, work, user); }
void (*g_early)();
void host_set_early(void (*each_frame)()) { g_early = each_frame; }
void host_early() { if (g_early) g_early(); }
bool host_wait(uint32_t ms) { return vpWait(ms); }
bool host_wait_turn() { return vpWaitTurn(); }

int host_fetch(const char* name, void* dst, uint32_t room) {
    const int id = asset_find(name);
    const AssetEntry* const e = asset_at(id);
    return !e || e->size > room ? -2 : fetch_begin(id, dst);
}
int host_fetched(int slot) {
    const FetchState s = fetch_take(slot);
    return s == kFetchDone ? 1 : s == kFetchFailed ? -1 : 0;
}
bool host_page_show(const uint8_t* blocks, uint8_t* kept) { return ui::page_sheet_show(blocks, kept); }
void host_page_hide() { ui::page_sheet_hide(); }
void host_page_changed(int bx, int by, int bw, int bh) { ui::page_sheet_changed(bx, by, bw, bh); }
bool host_page_idle() { return ui::page_sheet_idle(); }

int host_image_make(int id, const uint32_t* px, int w, int h) { return ui::made_memory(&malloc), ui::made_put(id, px, w, h); }

static const uint8_t* icon_blocks(const uint32_t* px, void (*breathe)()) {
    constexpr int kSide = ui::kAppIconSide;
    static uint8_t blocks[ui::kAppIconBytes];
    for (int y = 0; y < kSide; y += 4, breathe())
        for (int x = 0; x < kSide; x += 4) {
            uint32_t p[16];
            for (int i = 0; i < 16; i++) p[i] = px[(y + i / 4) * kSide + x + i % 4];
            ui::bc7_encode(p, blocks + (y / 4 * (kSide / 4) + x / 4) * 16);
        }
    return blocks;
}
uint64_t host_app_icon(const uint32_t* px, void (*breathe)()) { return ui::app_icons_memory(&malloc, &free), ui::app_icon_add(icon_blocks(px, breathe)); }
bool host_app_icon_change(uint64_t name, const uint32_t* px, void (*breathe)()) { return ui::app_icon_there(name) && ui::app_icon_change(name, icon_blocks(px, breathe)); }
bool host_app_icon_there(uint64_t name) { return ui::app_icon_there(name); }
bool host_app_icons_ready() { return ui::app_icons_ready(); }
bool host_picture_swap(uint64_t name, uint64_t dict, uint32_t texture) {
    const ui::TexLookup lookup = ui::ui_texture_lookup();
    return lookup && lookup(dict, texture) && ui::picture_swap(name, {dict, texture});
}
void host_picture_back(uint64_t name) { ui::picture_back(name); }
bool host_letters(uint64_t* dict, uint32_t* tex) {
    const ui::SpriteTex font = ui::ui_font_texture();
    *dict = font.dict, *tex = font.tex;
    return ui::ui_texture_lookup() && ui::font_sync(ui::ui_texture_lookup(), font.dict, font.tex);
}

int host_surface_open() { return ui::surface_memory(&malloc, &free), ui::surface_open(); }
void host_surface_close(int id) { ui::surface_close(id); }
void host_surface_raise(int id) { ui::surface_raise(id); }
void host_surface_place(int id, float x, float y, float w, float h, float opacity) { ui::surface_place(id, x, y, w, h, opacity); }
bool host_surface_put(int id, const uint32_t* px, int w, int h, int stride, void (*breathe)()) {
    constexpr int kMostLines = 20;
    static int lines;
    static uint64_t shrunk;
    const bool ok = ui::surface_put(id, px, w, h, stride, breathe);
    const ui::SurfaceStats s = ui::surface_stats();
    if (ok && (s.halved || s.shrunk != shrunk) && lines < kMostLines) {
        char line[96];
        snprintf(line, sizeof line, "ventana borrosa: %dx%d, %d trozos a la mitad%s", w, h, static_cast<int>(s.halved), s.shrunk != shrunk ? ", y toda reducida" : "");
        lines++, logLine(line);
    }
    shrunk = s.shrunk;
    return ok;
}
bool host_surface_pending(int id) { return ui::surface_pending(id); }

namespace {
template <class F> F* slot_fn(uint64_t slot) { return *reinterpret_cast<F* const*>(slot); }
bool slot_valid(uint64_t slot) {
    const uint64_t fn = *reinterpret_cast<const uint64_t*>(slot);
    return fn > 0xffffull && !(fn >> 47);
}

struct OsThreadStart {
    void (*fn)(void*);
    void* arg;
    uint32_t claimed;
};
constexpr int kMaxOsThreadStarts = 16;
OsThreadStart g_os_starts[kMaxOsThreadStarts];

void* os_thread_entry(void* p) {
    OsThreadStart* const s = static_cast<OsThreadStart*>(p);
    void (*const fn)(void*) = s->fn;
    void* const arg = s->arg;
    __atomic_store_n(&s->claimed, 0u, __ATOMIC_RELEASE);
    if (fn) fn(arg);
    return nullptr;
}
}

bool host_os_thread(void (*fn)(void*), void* arg, const char* name, int prio) {
    if (!fn) return false;
    if (!slot_valid(VP_SLOT_scePthreadCreate) || !slot_valid(VP_SLOT_scePthreadSetprio)) return false;
    OsThreadStart* start = nullptr;
    for (OsThreadStart& s : g_os_starts) {
        uint32_t expected = 0;
        if (__atomic_compare_exchange_n(&s.claimed, &expected, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            start = &s;
            break;
        }
    }
    if (!start) return false;
    start->fn = fn;
    start->arg = arg;
    void* thread = nullptr;
    const int rc = slot_fn<int(void**, const void*, void* (*)(void*), void*, const char*)>(VP_SLOT_scePthreadCreate)(
        &thread, nullptr, &os_thread_entry, start, name ? name : "vp_worker");
    if (rc != 0) {
        __atomic_store_n(&start->claimed, 0u, __ATOMIC_RELEASE);
        return false;
    }
    slot_fn<int(void*, int)>(VP_SLOT_scePthreadSetprio)(thread, prio > 0 ? prio : 700);
    return true;
}

void host_os_usleep(uint32_t us) {
    if (!slot_valid(VP_SLOT_sceKernelUsleep)) return;
    slot_fn<int(uint32_t)>(VP_SLOT_sceKernelUsleep)(us);
}

bool host_d3d_overlay_configure(int width, int height) { return ui::d3d_overlay_configure(width, height); }
HostD3dOverlayInfo host_d3d_overlay_info() {
    const ui::D3dOverlayInfo i = ui::d3d_overlay_info();
    return {i.width, i.height, i.tiles_x, i.tiles_y, i.ready};
}
int host_d3d_overlay_acquire() { return ui::d3d_overlay_acquire(); }
bool host_d3d_overlay_write_tile(int slot, int tx, int ty, const uint32_t* px, int stride_px, uint32_t flags) {
    return ui::d3d_overlay_write_tile(slot, tx, ty, px, stride_px, flags);
}
void host_d3d_overlay_clear_tile(int slot, int tx, int ty) { ui::d3d_overlay_clear_tile(slot, tx, ty); }
void host_d3d_overlay_commit(int slot, bool visible, float opacity) { ui::d3d_overlay_commit(slot, visible, opacity); }
void host_d3d_overlay_cancel(int slot) { ui::d3d_overlay_cancel(slot); }
void host_d3d_overlay_hide() { ui::d3d_overlay_hide(); }

namespace {
ui::SceneDepthDesc g_scene_depth{};
ui::SceneEnvDesc g_scene_env{};
void* g_depth_snap_raw = nullptr;
uint8_t* g_depth_snap_buf = nullptr;
size_t g_depth_snap_cap = 0u;
}

bool host_scene_depth_begin_frame() {
    if (!ui::scene_depth_acquire(&g_scene_depth, &host_readable)) return false;
    const size_t need = ui::scene_depth_snapshot_bytes(g_scene_depth);
    if (need > g_depth_snap_cap) {
        void* const raw = malloc(need + 64u);
        if (raw) {
            free(g_depth_snap_raw);
            g_depth_snap_raw = raw;
            const uintptr_t aligned = (reinterpret_cast<uintptr_t>(raw) + 63u) & ~static_cast<uintptr_t>(63u);
            g_depth_snap_buf = reinterpret_cast<uint8_t*>(aligned);
            g_depth_snap_cap = need;
        }
    }
    return true;
}
void host_scene_depth_snapshot_slice(uint32_t worker_id, uint32_t num_workers) {
    if (!g_scene_depth.valid || !g_depth_snap_buf || g_depth_snap_cap == 0u) return;
    ui::scene_depth_snapshot_slice(g_scene_depth, g_depth_snap_buf, g_depth_snap_cap, worker_id, num_workers);
}
bool host_scene_depth_commit_snapshot() {
    if (!g_scene_depth.valid || !g_depth_snap_buf || g_depth_snap_cap == 0u) return false;
    return ui::scene_depth_commit_snapshot(&g_scene_depth, g_depth_snap_buf, g_depth_snap_cap);
}
bool host_scene_depth_available() {
    return g_scene_depth.valid != 0u;
}
void host_scene_depth_fill_tile(uint32_t sw, uint32_t sh, uint32_t x0, uint32_t y0,
                                uint32_t tw, uint32_t th, float out[64 * 64], float z_bias) {
    ui::scene_depth_fill_tile(g_scene_depth, sw, sh, x0, y0, tw, th, out, z_bias);
}
void host_scene_depth_fill_tile_metres(uint32_t sw, uint32_t sh, uint32_t x0, uint32_t y0,
                                       uint32_t tw, uint32_t th, float out[64 * 64],
                                       float bias_metres, float lens_x, float lens_y) {
    ui::scene_depth_fill_tile_metres_bias(g_scene_depth, sw, sh, x0, y0, tw, th, out, bias_metres, lens_x, lens_y);
}
float host_scene_depth_sample_uv(float u, float v) {
    return ui::scene_depth_sample_uv(g_scene_depth, u, v);
}
float host_scene_depth_hud_vis(float u, float v, float depth_m, float self_m, float behind_keep) {
    return ui::scene_depth_hud_visibility(g_scene_depth, u, v, depth_m, self_m, behind_keep);
}
void host_scene_depth_diag(char* buf, size_t cap) {
    ui::scene_depth_format_diag(g_scene_depth, buf, cap);
}
void host_scene_depth_audit(char* buf, size_t cap) {
    ui::scene_depth_format_audit(g_scene_depth, buf, cap, &host_readable);
}

bool host_scene_env_begin_frame() {
    return ui::scene_env_acquire(&g_scene_env, &host_readable);
}
bool host_scene_env_available() {
    return g_scene_env.valid != 0u;
}
bool host_scene_env_sample_grid(uint32_t gw, uint32_t gh, float* out_rgb,
                                float out_sky[3], float out_hor[3], float out_gnd[3],
                                float* out_mean_luma) {
    return ui::scene_env_sample_grid(g_scene_env, gw, gh, out_rgb, out_sky, out_hor, out_gnd, out_mean_luma);
}
void host_scene_env_audit(char* buf, size_t cap) {
    ui::scene_env_format_audit(g_scene_env, buf, cap, &host_readable);
}
}
