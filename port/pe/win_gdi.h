#pragma once
#include <stdint.h>

#include "abi.h"

namespace web {
enum class Cut : uint8_t;
struct Style;
}

namespace vp {
namespace pe {

struct Bits { uint32_t* px; int w, h, stride; };

bool dc_bits(void* dc, Bits* out);
bool dc_font_style(void* dc, web::Style* out);
const web::Style& dc_font_style_ref(void* dc);
bool gdi_has_glyph(void* dc, uint32_t codepoint);
void gdi_letters_ready();
void gdi_font_face(const wchar_t* name, uint16_t* weight, bool* mono, web::Cut* cut);
void input_note();
bool window_shift();
int window_mouse_button(int vk);
void input_hide_from_game();
bool input_waiting();
void input_answered();
bool window_fills(int w, int h);
const void* window_front();
bool window_has_focus();
bool window_in_charge();

const Table* window_table();
const Table* input_table();
const Table* gdi_table();
const Table* gdiplus_table();
const Table* gdiplus_text_table();

}
}
