#pragma once
#include <stdint.h>

namespace vp {
namespace ui {

constexpr uint32_t kBc7Premul = 0u;
constexpr uint32_t kBc7Straight = 1u;

void bc7_encode(const uint32_t px[16], uint8_t out[16]);
void bc7_encode_straight(const uint32_t px[16], uint8_t out[16]);
void bc7_decode(const uint8_t in[16], uint32_t px[16]);

void bc7_fill_transparent_tile_4kb(uint8_t dst_sw4kb[4096]);
bool bc7_tile_is_empty(const uint32_t* px, int stride_px, int valid_w, int valid_h,
                       uint32_t flags = kBc7Premul);
bool bc7_encode_tile_64x64_sw4kb(const uint32_t* px, int stride_px, int valid_w, int valid_h,
                                 uint8_t dst_sw4kb[4096], uint32_t flags = kBc7Premul);
void bc7_decode_tile_64x64_sw4kb(const uint8_t src_sw4kb[4096], uint32_t* dst_argb, int stride_px,
                                 int valid_w, int valid_h);

}
}
