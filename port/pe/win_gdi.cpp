#include "win_gdi.h"

#include <math.h>
#include <new>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "../web/font.h"
#include "host_api.h"
#include "thread.h"
#include "win.h"

namespace vp {
namespace pe {
namespace {

enum : uint32_t { kDc = 0x56504443, kBitmap = 0x5650424d, kFont = 0x5650464e, kStock = 0x56505354 };
constexpr int kDcs = 64, kBitmaps = 64, kFonts = 256;

struct Bitmap { uint32_t magic; Bits bits; bool selected, dead; };
struct Font { uint32_t magic; web::Style style; uint32_t refs; bool dead; wchar_t face[64]; };
struct Stock { uint32_t magic; };
struct Dc { uint32_t magic; Bitmap* bitmap; Font* font; };

Dc g_dcs[kDcs];
Bitmap g_bitmaps[kBitmaps];
Font* g_fonts[kFonts];
Font* g_last_font;
Bitmap g_stock{kBitmap, {}, false, false};
Stock g_stock_other{kStock};
Font* g_stock_font;
uint32_t g_raster_count;

template <size_t N> void copy_wide_bounded(wchar_t (&dst)[N], const wchar_t* src, size_t max_src) {
    const wchar_t* const s = src && *src ? src : L"Segoe UI";
    const size_t lim = src && *src ? max_src : N - 1;
    size_t i = 0;
    for (; i < lim && i + 1 < N && s[i]; i++) dst[i] = s[i];
    dst[i] = 0;
}
template <size_t N> void copy_wide(wchar_t (&dst)[N], const wchar_t* src) {
    copy_wide_bounded(dst, src, N - 1);
}

Font* stock_font() {
    if (!g_stock_font) {
        g_stock_font = new Font;
        g_stock_font->magic = kFont, g_stock_font->refs = 0, g_stock_font->dead = false;
        copy_wide(g_stock_font->face, L"Segoe UI");
    }
    return g_stock_font;
}

Dc* as_dc(void* p) {
    const uintptr_t addr = reinterpret_cast<uintptr_t>(p);
    const uintptr_t base = reinterpret_cast<uintptr_t>(g_dcs);
    if (addr < base || addr >= base + sizeof g_dcs) return nullptr;
    if ((addr - base) % sizeof(Dc) != 0) return nullptr;
    Dc* const dc = static_cast<Dc*>(p);
    return dc->magic == kDc ? dc : nullptr;
}
Bitmap* as_bitmap(void* p) {
    if (p == &g_stock) return &g_stock;
    const uintptr_t addr = reinterpret_cast<uintptr_t>(p);
    const uintptr_t base = reinterpret_cast<uintptr_t>(g_bitmaps);
    if (addr < base || addr >= base + sizeof g_bitmaps) return nullptr;
    if ((addr - base) % sizeof(Bitmap) != 0) return nullptr;
    Bitmap* const b = static_cast<Bitmap*>(p);
    return b->magic == kBitmap ? b : nullptr;
}
Font* as_font(void* p) {
    if (!p) return nullptr;
    if (p == g_stock_font) return g_stock_font;
    if (g_last_font && p == g_last_font) return g_last_font->magic == kFont ? g_last_font : nullptr;
    for (Font* f : g_fonts) {
        if (f == p) {
            if (f->magic != kFont) return nullptr;
            g_last_font = f;
            return f;
        }
    }
    return nullptr;
}
Stock* as_stock(void* p) { return p == &g_stock_other ? &g_stock_other : nullptr; }

void free_font(Font* f) {
    if (g_last_font == f) g_last_font = nullptr;
    for (Font*& slot : g_fonts)
        if (slot == f) { slot = nullptr; break; }
    f->magic = 0;
    delete f;
}

void* CreateCompatibleDC(void*) {
    for (Dc& dc : g_dcs) {
        if (dc.magic) continue;
        dc = {kDc, &g_stock, stock_font()};
        return &dc;
    }
    return set_error(kErrNoMemory), nullptr;
}
bool release(Bitmap* b) {
    b->selected = false;
    if (!b->dead) return false;
    free(b->bits.px);
    *b = {};
    return true;
}
bool release(Font* f) {
    if (f->refs) f->refs--;
    if (!f->dead || f->refs != 0) return false;
    free_font(f);
    return true;
}
int DeleteDC(void* p) {
    Dc* const dc = as_dc(p);
    if (!dc) return 0;
    if (dc->bitmap && dc->bitmap != &g_stock) release(dc->bitmap);
    if (dc->font && dc->font != g_stock_font) release(dc->font);
    *dc = {};
    return 1;
}
void* SelectObject(void* p, void* object) {
    Dc* const dc = as_dc(p);
    if (!dc) return nullptr;
    if (Bitmap* const b = as_bitmap(object)) {
        if (b == dc->bitmap) return b;
        Bitmap* const before = dc->bitmap;
        const bool freed = before != &g_stock && release(before);
        dc->bitmap = b;
        b->selected = b != &g_stock;
        return freed ? &g_stock : before;
    }
    if (Font* const f = as_font(object)) {
        if (f == dc->font) return f;
        Font* const before = dc->font;
        const bool freed = before != g_stock_font && release(before);
        dc->font = f;
        if (f != g_stock_font) f->refs++;
        return freed ? stock_font() : before;
    }
    if (as_stock(object)) return &g_stock_other;
    return nullptr;
}
int DeleteObject(void* object) {
    if (Bitmap* const b = as_bitmap(object)) {
        if (b == &g_stock) return 1;
        b->dead = true;
        if (!b->selected) release(b);
        return 1;
    }
    if (Font* const f = as_font(object)) {
        if (f == g_stock_font) return 1;
        f->dead = true;
        if (f->refs == 0) free_font(f);
        return 1;
    }
    return as_stock(object) != nullptr;
}

void* GetStockObject(int i) {
    if (i >= 10 && i <= 17) return stock_font();
    if (i >= 0 && i <= 19) return &g_stock_other;
    return nullptr;
}

void* CreateFontW(int32_t height, int32_t, int32_t, int32_t, int32_t weight, uint32_t italic, uint32_t, uint32_t,
                  uint32_t, uint32_t, uint32_t, uint32_t, uint32_t pitch_and_family, const wchar_t* face) {
    gdi_letters_ready();
    Font** slot = nullptr;
    for (Font*& s : g_fonts) {
        if (!s) { slot = &s; break; }
    }
    if (!slot) return set_error(kErrNoMemory), nullptr;
    Font* const f = new (std::nothrow) Font;
    if (!f) return set_error(kErrNoMemory), nullptr;
    f->magic = kFont, f->refs = 0, f->dead = false;
    uint16_t face_weight = 400;
    bool face_mono = false;
    web::Cut face_cut = web::Cut::Plain;
    gdi_font_face(face, &face_weight, &face_mono, &face_cut);
    if (height < 0) {
        f->style.font = static_cast<float>(-int64_t{height});
    } else if (height > 0) {
        f->style.font = static_cast<float>(height) / (web::kFontUp + web::kFontDown);
    } else {
        f->style.font = 16.f;
    }
    f->style.weight = weight > 0 ? static_cast<uint16_t>(weight >= 650 ? 700 : weight >= 550 ? 600 : 400) : face_weight;
    f->style.italic = italic != 0;
    f->style.mono = (pitch_and_family & 3) == 1 || face_mono;
    f->style.cut = f->style.mono ? web::Cut::Plain : face_cut;
    copy_wide(f->face, face);
    *slot = f;
    g_last_font = f;
    return f;
}
void* CreateFontA(int32_t height, int32_t width, int32_t esc, int32_t orient, int32_t weight, uint32_t italic, uint32_t underline,
                  uint32_t strike, uint32_t charset, uint32_t out_prec, uint32_t clip_prec, uint32_t quality, uint32_t pitch_and_family, const char* face) {
    wchar_t w[64] = {};
    if (face) {
        size_t i = 0;
        for (; face[i] && i + 1 < 64; i++) w[i] = static_cast<wchar_t>(static_cast<uint8_t>(face[i]));
    }
    return CreateFontW(height, width, esc, orient, weight, italic, underline, strike, charset, out_prec, clip_prec, quality, pitch_and_family, face ? w : nullptr);
}

int GetTextFaceW(void* p, int c, wchar_t* out) {
    const Dc* const dc = as_dc(p);
    const wchar_t* const face = dc && dc->font ? dc->font->face : L"Segoe UI";
    int len = 0;
    while (face[len]) len++;
    const int need = len + 1;
    if (!out) return need;
    if (c <= 0) return 0;
    const int copy = need < c ? need : c;
    for (int i = 0; i < copy - 1; i++) out[i] = face[i];
    out[copy - 1] = 0;
    return copy;
}

uint32_t GetGlyphIndicesW(void* hdc, const wchar_t* str, int c, uint16_t* pgi, uint32_t fl) {
    if (!str || !pgi || c < 0) return 0xffffffffu;
    gdi_letters_ready();
    const uint16_t missing = (fl & 1u) ? 0xffffu : 0u;
    for (int i = 0; i < c; i++) {
        const uint32_t ch = static_cast<uint16_t>(str[i]);
        pgi[i] = gdi_has_glyph(hdc, ch) ? static_cast<uint16_t>(ch) : missing;
    }
    return static_cast<uint32_t>(c);
}

struct LogFontW {
    int32_t lfHeight, lfWidth, lfEscapement, lfOrientation, lfWeight;
    uint8_t lfItalic, lfUnderline, lfStrikeOut, lfCharSet, lfOutPrecision, lfClipPrecision, lfQuality, lfPitchAndFamily;
    wchar_t lfFaceName[32];
};
struct EnumLogFontExW {
    LogFontW elfLogFont;
    wchar_t elfFullName[64];
    wchar_t elfStyle[32];
    wchar_t elfScript[32];
};
struct NewTextMetricW {
    int32_t tmHeight, tmAscent, tmDescent, tmInternalLeading, tmExternalLeading, tmAveCharWidth, tmMaxCharWidth, tmWeight, tmOverhang, tmDigitizedAspectX, tmDigitizedAspectY;
    wchar_t tmFirstChar, tmLastChar, tmDefaultChar, tmBreakChar;
    uint8_t tmItalic, tmUnderlined, tmStruckOut, tmPitchAndFamily, tmCharSet;
    uint32_t ntmFlags, ntmSizeEM, ntmCellHeight, ntmAvgWidth;
};
struct NewTextMetricExW {
    NewTextMetricW ntmTm;
    uint32_t fsUsb[4];
    uint32_t fsCsb[2];
};
static_assert(sizeof(LogFontW) == 92 && sizeof(EnumLogFontExW) == 348 && sizeof(NewTextMetricExW) == 100, "ENUMLOGFONTEXW/NEWTEXTMETRICEXW");

int EnumFontFamiliesExW(void*, const void* logfont, MsFn<int, const void*, const void*, uint32_t, int64_t> proc, int64_t lparam, uint32_t) {
    if (!proc) return 1;
    const LogFontW* const lf = static_cast<const LogFontW*>(logfont);
    EnumLogFontExW elf{};
    NewTextMetricExW ntm{};
    copy_wide_bounded(elf.elfLogFont.lfFaceName, lf ? lf->lfFaceName : nullptr, 32);
    copy_wide(elf.elfFullName, elf.elfLogFont.lfFaceName);
    copy_wide(elf.elfStyle, L"Regular");
    copy_wide(elf.elfScript, L"Western");
    elf.elfLogFont.lfHeight = 16;
    elf.elfLogFont.lfWeight = 400;
    elf.elfLogFont.lfCharSet = 1;
    ntm.ntmTm.tmHeight = 16;
    ntm.ntmTm.tmAscent = 13;
    ntm.ntmTm.tmDescent = 3;
    ntm.ntmTm.tmAveCharWidth = 7;
    ntm.ntmTm.tmMaxCharWidth = 16;
    ntm.ntmTm.tmWeight = 400;
    ntm.ntmTm.tmDigitizedAspectX = 96;
    ntm.ntmTm.tmDigitizedAspectY = 96;
    ntm.ntmTm.tmFirstChar = 0x20;
    ntm.ntmTm.tmLastChar = 0xffff;
    ntm.ntmTm.tmDefaultChar = L'?';
    ntm.ntmTm.tmBreakChar = L' ';
    ntm.ntmTm.tmCharSet = 1;
    ntm.ntmTm.ntmSizeEM = 2048;
    ntm.ntmTm.ntmCellHeight = 2724;
    ntm.ntmTm.ntmAvgWidth = 1024;
    return proc(&elf, &ntm, 4u, lparam);
}

struct GlyphMetrics {
    uint32_t gmBlackBoxX, gmBlackBoxY;
    int32_t gmptGlyphOriginX, gmptGlyphOriginY;
    int16_t gmCellIncX, gmCellIncY;
};
static_assert(sizeof(GlyphMetrics) == 20, "GLYPHMETRICS");

uint32_t GetGlyphOutlineW(void* hdc, uint32_t uChar, uint32_t fuFormat, GlyphMetrics* lpgm, uint32_t cjBuffer, void* pvBuffer, const void*) {
    constexpr uint32_t kGdiError = 0xffffffffu;
    enum : uint32_t { kMetrics = 0, kBitmap = 1, kGray2 = 4, kGray4 = 5, kGray8 = 6 };
    const uint32_t fmt = fuFormat & 0x7fu;
    if (fmt != kMetrics && fmt != kBitmap && fmt != kGray2 && fmt != kGray4 && fmt != kGray8) return kGdiError;
    gdi_letters_ready();
    const web::Style& style = dc_font_style_ref(hdc);
    const int16_t adv = static_cast<int16_t>(lroundf(web::char_width(uChar, style)));
    web::fonts_trim();
    const web::Mask* const m = web::glyph(uChar, style, 1.f, 1.f, 0.f);
    if (!m || m->w <= 0 || m->h <= 0) {
        if (lpgm) *lpgm = {0, 0, 0, 0, adv, 0};
        return 0;
    }
    const uint32_t w = static_cast<uint32_t>(m->w), h = static_cast<uint32_t>(m->h);
    if (lpgm) *lpgm = {w, h, m->x, -m->y, adv, 0};
    if (fmt == kMetrics) return 0;
    const uint32_t stride = fmt == kBitmap ? ((w + 31u) / 32u) * 4u : (w + 3u) & ~3u;
    const uint32_t need = stride * h;
    if (cjBuffer == 0 || !pvBuffer) return need;
    if (cjBuffer < need) return kGdiError;
    uint8_t* const dst = static_cast<uint8_t*>(pvBuffer);
    memset(dst, 0, need);
    if (fmt == kBitmap) {
        for (uint32_t row = 0; row < h; row++)
            for (uint32_t col = 0; col < w; col++)
                if (m->cover[row * w + col] >= 128) dst[row * stride + (col >> 3)] |= static_cast<uint8_t>(0x80u >> (col & 7));
    } else {
        const uint32_t scale = fmt == kGray2 ? 4u : fmt == kGray4 ? 16u : 64u;
        for (uint32_t row = 0; row < h; row++)
            for (uint32_t col = 0; col < w; col++)
                dst[row * stride + col] = static_cast<uint8_t>((static_cast<uint32_t>(m->cover[row * w + col]) * scale + 127u) / 255u);
    }
    if ((++g_raster_count & 15u) == 0u) thread_breathe();
    return need;
}

struct InfoHeader { uint32_t size; int32_t w, h; uint16_t planes, bits; uint32_t compression; };
void* CreateDIBSection(void*, const InfoHeader* info, uint32_t, void** pixels, void*, uint32_t) {
    constexpr int kMost = 8192;
    const int h = info ? (info->h < 0 ? -info->h : info->h) : 0;
    if (pixels) *pixels = nullptr;
    if (!info || !pixels || info->bits != 32 || info->w <= 0 || h <= 0 || info->w > kMost || h > kMost) return set_error(kErrBadParameter), nullptr;
    if (info->h > 0) {
        static bool told;
        if (!told) told = true, logf("[pe] mapa de bits de abajo arriba: se vera del reves");
    }
    Bitmap* b = nullptr;
    for (Bitmap& slot : g_bitmaps) {
        if (!slot.magic) { b = &slot; break; }
    }
    if (!b) return set_error(kErrNoMemory), nullptr;
    uint32_t* const px = static_cast<uint32_t*>(calloc(static_cast<size_t>(info->w) * static_cast<size_t>(h), 4));
    if (!px) {
        logf("[pe] sin memoria para una ventana de %dx%d", info->w, h);
        return set_error(kErrNoMemory), nullptr;
    }
    *b = {kBitmap, {px, info->w, h, info->w}, false, false};
    *pixels = px;
    return b;
}
int GdiFlush() { return 1; }

const Row kRows[] = {
    VP_ROW(CreateCompatibleDC), VP_ROW(DeleteDC), VP_ROW(SelectObject), VP_ROW(DeleteObject), VP_ROW(CreateDIBSection), VP_ROW(GdiFlush),
    VP_ROW(GetStockObject), VP_ROW(CreateFontW), VP_ROW(CreateFontA), VP_ROW(GetTextFaceW), VP_ROW(GetGlyphIndicesW),
    VP_ROW(EnumFontFamiliesExW), VP_ROW(GetGlyphOutlineW),
};
const Table kTable = table_of(kRows);

}

const Table* gdi_table() { return &kTable; }

bool dc_bits(void* p, Bits* out) {
    const Dc* const dc = as_dc(p);
    if (!dc || !dc->bitmap || !dc->bitmap->bits.px) return false;
    *out = dc->bitmap->bits;
    return true;
}

const web::Style& dc_font_style_ref(void* p) {
    const Dc* const dc = as_dc(p);
    return dc && dc->font ? dc->font->style : stock_font()->style;
}

bool dc_font_style(void* p, web::Style* out) {
    if (!out) return false;
    const Dc* const dc = as_dc(p);
    if (!dc || !dc->font) return *out = stock_font()->style, false;
    *out = dc->font->style;
    return true;
}

bool gdi_has_glyph(void* p, uint32_t cp) {
    gdi_letters_ready();
    if (cp < 0x20u || cp == 0x7fu || cp >= VP_LETTER_CODES) return false;
    if (cp >= 0xd800u && cp <= 0xdfffu) return false;
    if (cp == 0x200bu || cp == 0x200du || cp == 0xfe0fu || cp == 0xfeffu) return false;
    const web::Style& style = dc_font_style_ref(p);
    if (cp >= 0x80u) {
        uint32_t want = 0;
        if (web::font_lacks(cp, style, &want)) return false;
    }
    return web::char_width(cp, style) > 0.f;
}

}
}
