#include "host_api.h"
#include "page_tell.h"
#include "vicehook.h"
#include "win.h"
#include "win_gdi.h"

extern "C" int getPadState(void* out);

namespace vp {
namespace pe {
namespace {

int16_t GetAsyncKeyState(int vk) {
    if (vk == 0x10 || vk == 0xA0 || vk == 0xA1)
        return static_cast<int16_t>((window_shift() ? 0x8000 : 0) | host_key(static_cast<uint32_t>(vk)));
    if (vk == 1 || vk == 2)
        return static_cast<int16_t>(window_mouse_button(vk) | host_key(static_cast<uint32_t>(vk)));
    return static_cast<int16_t>(host_key(static_cast<uint32_t>(vk)));
}
void* GetKeyboardLayout(uint32_t) { return reinterpret_cast<void*>(0x04090409ull); }
uint32_t MapVirtualKeyW(uint32_t code, uint32_t how) {
    constexpr uint32_t kToLetter = 2;
    const char c = how == kToLetter ? letter_of(code) : 0;
    return static_cast<uint8_t>(c >= 'a' && c <= 'z' ? c - 32 : c);
}
uint32_t MapVirtualKeyExW(uint32_t code, uint32_t how, void*) { return MapVirtualKeyW(code, how); }
int16_t VkKeyScanA(char ch) {
    const uint8_t c = static_cast<uint8_t>(ch);
    if (c >= 'a' && c <= 'z') return static_cast<int16_t>(c - 32);
    if (c >= 'A' && c <= 'Z') return static_cast<int16_t>(0x100 | c);
    if (c >= '0' && c <= '9') return static_cast<int16_t>(c);
    if (c == ' ' || c == '\t' || c == '\r' || c == '\b') return static_cast<int16_t>(c);
    switch (c) {
    case ')': return static_cast<int16_t>(0x130);
    case '!': return static_cast<int16_t>(0x131);
    case '@': return static_cast<int16_t>(0x132);
    case '#': return static_cast<int16_t>(0x133);
    case '$': return static_cast<int16_t>(0x134);
    case '%': return static_cast<int16_t>(0x135);
    case '^': return static_cast<int16_t>(0x136);
    case '&': return static_cast<int16_t>(0x137);
    case '*': return static_cast<int16_t>(0x138);
    case '(': return static_cast<int16_t>(0x139);
    case ';': return static_cast<int16_t>(0xBA);
    case ':': return static_cast<int16_t>(0x1BA);
    case '=': return static_cast<int16_t>(0xBB);
    case '+': return static_cast<int16_t>(0x1BB);
    case ',': return static_cast<int16_t>(0xBC);
    case '<': return static_cast<int16_t>(0x1BC);
    case '-': return static_cast<int16_t>(0xBD);
    case '_': return static_cast<int16_t>(0x1BD);
    case '.': return static_cast<int16_t>(0xBE);
    case '>': return static_cast<int16_t>(0x1BE);
    case '/': return static_cast<int16_t>(0xBF);
    case '?': return static_cast<int16_t>(0x1BF);
    case '`': return static_cast<int16_t>(0xC0);
    case '~': return static_cast<int16_t>(0x1C0);
    case '[': return static_cast<int16_t>(0xDB);
    case '{': return static_cast<int16_t>(0x1DB);
    case '\\': return static_cast<int16_t>(0xDC);
    case '|': return static_cast<int16_t>(0x1DC);
    case ']': return static_cast<int16_t>(0xDD);
    case '}': return static_cast<int16_t>(0x1DD);
    case '\'': return static_cast<int16_t>(0xDE);
    case '"': return static_cast<int16_t>(0x1DE);
    default: return -1;
    }
}
uint32_t SendInput(uint32_t, void*, int) { return set_error(kErrAccess), 0; }

constexpr uint32_t kNotConnected = 1167;
struct Pad { uint16_t buttons; uint8_t lt, rt; int16_t lx, ly, rx, ry; };
struct PadState { uint32_t packet; Pad pad; };
int triggers(const Pad& p) {
    constexpr uint8_t kPressed = 30;
    return (p.lt > kPressed) | (p.rt > kPressed) << 1;
}
uint32_t g_changed_at;
bool g_unanswered;
uint32_t XInputGetState(uint32_t player, PadState* out) {
    static PadState last;
    if (player != 0 || !out) return kNotConnected;
    Pad now{};
    getPadState(&now);
    if (memcmp(&now, &last.pad, sizeof now)) {
        if (window_has_focus()) {
            if (now.buttons & ~last.pad.buttons) input_note();
            else if (triggers(now) & ~triggers(last.pad)) page_pressed(window_front());
        }
        last.pad = now, last.packet++;
    }
    *out = last;
    if (window_has_focus()) input_hide_from_game();
    return 0;
}
uint32_t XInputSetState(uint32_t player, void*) { return player ? kNotConnected : 0; }
uint32_t XInputGetCapabilities(uint32_t player, uint32_t, uint8_t* out) {
    if (player != 0) return kNotConnected;
    memset(out, 0, 20);
    out[0] = 1, out[1] = 1;
    return 0;
}

int OpenClipboard(void*) { return answer(false, kErrAccess); }
int CloseClipboard() { return 1; }
int EmptyClipboard() { return 1; }
void* GetClipboardData(uint32_t) { return nullptr; }
void* SetClipboardData(uint32_t, void*) { return nullptr; }
uint32_t DragQueryFileW(void*, uint32_t, wchar_t*, uint32_t) { return 0; }

const Row kRows[] = {
    VP_ROW(GetAsyncKeyState), VP_ROW_AS("GetKeyState", GetAsyncKeyState), VP_ROW(SendInput), VP_ROW(GetKeyboardLayout), VP_ROW(MapVirtualKeyW), VP_ROW(MapVirtualKeyExW), VP_ROW(VkKeyScanA), VP_ROW(XInputGetState), VP_ROW(XInputSetState), VP_ROW(XInputGetCapabilities),
    VP_ROW(OpenClipboard), VP_ROW(CloseClipboard), VP_ROW(EmptyClipboard), VP_ROW(GetClipboardData), VP_ROW(SetClipboardData), VP_ROW(DragQueryFileW),
};
const Table kTable = table_of(kRows);

}

const Table* input_table() { return &kTable; }
void input_hide_from_game() { host_hide_pad(~0u); }
void input_note() { g_changed_at = clock_ms(), g_unanswered = true, page_pressed(window_front()); }
bool input_waiting() {
    constexpr uint32_t kMost = 1000;
    return g_unanswered && clock_ms() - g_changed_at < kMost;
}
void input_answered() { g_unanswered = false; }

}
}
