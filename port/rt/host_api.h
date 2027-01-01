#pragma once
#include <stddef.h>
#include <stdint.h>

namespace vp {
uint32_t host_ms();
bool host_readable(uint64_t p, uint64_t n);
bool host_writable(uint64_t p, uint64_t n);
struct HostRegion { uint64_t begin, end; bool exists, readable, writable; };
HostRegion host_region(uint64_t at);
HostRegion host_region_now(uint64_t at);
uint32_t host_pad();
bool host_asset_size(const char* path, uint32_t* w, uint32_t* h);
bool host_has_asset(const char* path);
void host_hide_pad(uint32_t buttons);
bool host_sound();
void host_sound_frame();
int host_native_count();
void host_log(const char* line);
void host_set_menu(bool (*is_open)());
bool host_menu_open();
bool host_key_held(uint32_t vk);
int host_key(uint32_t vk);
int host_key_text(uint32_t vk, char* out, int cap);
void host_key_claim(uint32_t vk);
void host_pad_read();
struct HostMouse { float dx, dy; int wheel; bool left, right, touched, pad, off, shift; };
void host_set_mouse(bool (*wanted)(), void (*moved)(const HostMouse&));
void host_set_window(bool (*in_front)());
const char* host_button_names(const char* s, char* out, size_t room, bool symbols);
const char* host_key_name(const char* s, char* out, size_t room, bool symbols = false);
bool host_mod_has_pad();
void host_rect(float x, float y, float w, float h, uint32_t rgba);
void host_text(const char* s, float x, float y, float size, uint32_t rgba, int align);
float host_text_width(const char* s, float size);
void host_screen(float* w, float* h);
bool host_image(const char* path, float x, float y, float w, float h, uint32_t rgba);
int host_image_make(int id, const uint32_t* px, int w, int h);
bool host_start_script(void (*main)(), bool runs_paused = false);
void host_allow_pause();
void host_runs_paused();
bool host_in_pause();
void host_own_page(bool open);
uint32_t host_own_pad();
bool host_borrow_turn(uint32_t (*real_ms)(), uint32_t ms, void (*work)(void*), void* user);
void host_set_early(void (*each_frame)());
void host_early();
bool host_wait_turn();
bool host_wait(uint32_t ms);
int host_fetch(const char* name, void* dst, uint32_t room);
int host_fetched(int slot);
bool host_page_show(const uint8_t* blocks, uint8_t* kept);
void host_page_hide();
void host_page_changed(int bx, int by, int bw, int bh);
bool host_page_idle();
uint64_t host_app_icon(const uint32_t* px, void (*breathe)());
bool host_app_icon_there(uint64_t name);
bool host_app_icon_change(uint64_t name, const uint32_t* px, void (*breathe)());
bool host_app_icons_ready();
bool host_picture_swap(uint64_t name, uint64_t dict, uint32_t texture);
void host_picture_back(uint64_t name);
bool host_letters(uint64_t* dict, uint32_t* tex);
int host_surface_open();
void host_surface_close(int id);
void host_surface_raise(int id);
void host_surface_place(int id, float x, float y, float w, float h, float opacity);
bool host_surface_put(int id, const uint32_t* px, int w, int h, int stride, void (*breathe)());
bool host_surface_pending(int id);

// Real PS5 OS worker threads (scePthreadCreate / scePthreadSetprio / sceKernelUsleep).
// Worker entry MUST NOT call std::mutex, std::condition_variable, malloc/free, %gs/TEB,
// or GTA VI natives; synchronize with C++11 atomics + pre-allocated scratch + host_os_usleep().
bool host_os_thread(void (*fn)(void*), void* arg, const char* name, int prio = 700);
void host_os_usleep(uint32_t us);

// Dedicated triple-buffered full-resolution BC7 D3D12 overlay (64x64 SW_4KB_S tiles).
constexpr int kHostD3dOverlayTile = 64;
constexpr int kHostD3dOverlaySlots = 3;
constexpr uint32_t kHostD3dOverlayPremul = 0u;
constexpr uint32_t kHostD3dOverlayStraight = 1u;

struct HostD3dOverlayInfo {
    int width, height;
    int tiles_x, tiles_y;
    int ready;
};

bool host_d3d_overlay_configure(int width, int height);
HostD3dOverlayInfo host_d3d_overlay_info();
int host_d3d_overlay_acquire();
bool host_d3d_overlay_write_tile(int slot, int tx, int ty, const uint32_t* px, int stride_px,
                                 uint32_t flags = kHostD3dOverlayPremul);
void host_d3d_overlay_clear_tile(int slot, int tx, int ty);
void host_d3d_overlay_commit(int slot, bool visible, float opacity = 1.0f);
void host_d3d_overlay_cancel(int slot);
void host_d3d_overlay_hide();

// Real PS5 GTA VI scene depth buffer (Reverse-Z, parallel Onion snapshot + lazy per-tile untile).
bool host_scene_depth_begin_frame();
void host_scene_depth_snapshot_slice(uint32_t worker_id, uint32_t num_workers);
bool host_scene_depth_commit_snapshot();
bool host_scene_depth_available();
void host_scene_depth_fill_tile(uint32_t sw, uint32_t sh, uint32_t x0, uint32_t y0,
                                uint32_t tw, uint32_t th, float out[64 * 64], float z_bias = 0.0f);
void host_scene_depth_fill_tile_metres(uint32_t sw, uint32_t sh, uint32_t x0, uint32_t y0,
                                       uint32_t tw, uint32_t th, float out[64 * 64],
                                       float bias_metres, float lens_x = 0.0f, float lens_y = 0.0f);
float host_scene_depth_sample_uv(float u, float v);
float host_scene_depth_hud_vis(float u, float v, float depth_m, float self_m, float behind_keep);
void host_scene_depth_diag(char* buf, size_t cap);
void host_scene_depth_audit(char* buf, size_t cap);

// Real PS5 GTA VI live HDR scene color / environment IBL (for real round_him reflections & lighting).
bool host_scene_env_begin_frame();
bool host_scene_env_available();
bool host_scene_env_sample_grid(uint32_t gw, uint32_t gh, float* out_rgb,
                                float out_sky[3], float out_hor[3], float out_gnd[3],
                                float* out_mean_luma);
void host_scene_env_audit(char* buf, size_t cap);
}
