#include <math.h>
#include <stdint.h>

#include "../web/font.h"
#include "win.h"
#include "win_gdi.h"

namespace vp {
namespace pe {
namespace {

constexpr int32_t kSOk = 0;
constexpr int32_t kEInvalidArg = static_cast<int32_t>(0x80070057u);
constexpr int32_t kEOutOfMemory = static_cast<int32_t>(0x8007000eu);

struct ScriptItem {
    int32_t iCharPos;
    uint16_t a_bits;
    uint16_t s_bits;
};
static_assert(sizeof(ScriptItem) == 8, "SCRIPT_ITEM");

struct ScriptFontProperties {
    int32_t cBytes;
    uint16_t wgBlank;
    uint16_t wgDefault;
    uint16_t wgInvalid;
    uint16_t wgKashida;
    int32_t iKashidaWidth;
};
static_assert(sizeof(ScriptFontProperties) == 16, "SCRIPT_FONTPROPERTIES");

int32_t ScriptFreeCache(void** psc) {
    if (psc) *psc = nullptr;
    return kSOk;
}

int32_t ScriptItemize(const wchar_t* pwcInChars, int cInChars, int cMaxItems, const void*, const void*, ScriptItem* pItems, int* pcItems) {
    if (!pwcInChars || cInChars <= 0 || !pItems || !pcItems) return kEInvalidArg;
    if (cMaxItems < 2) return kEOutOfMemory;
    pItems[0] = {0, 0, 0};
    pItems[1] = {cInChars, 0, 0};
    *pcItems = 1;
    return kSOk;
}

int32_t ScriptLayout(int cRuns, const uint8_t*, int* piVisualToLogical, int* piLogicalToVisual) {
    if (cRuns < 0) return kEInvalidArg;
    for (int i = 0; i < cRuns; i++) {
        if (piVisualToLogical) piVisualToLogical[i] = i;
        if (piLogicalToVisual) piLogicalToVisual[i] = i;
    }
    return kSOk;
}

int32_t ScriptShape(void* hdc, void**, const wchar_t* pwcChars, int cChars, int cMaxGlyphs, void*, uint16_t* pwOutGlyphs, uint16_t* pwLogClust, uint16_t* psva, int* pcGlyphs) {
    if (cChars < 0 || !pcGlyphs || (cChars > 0 && (!pwcChars || !pwOutGlyphs || !pwLogClust || !psva))) return kEInvalidArg;
    gdi_letters_ready();
    int g = 0;
    for (int i = 0; i < cChars;) {
        if (g >= cMaxGlyphs) return kEOutOfMemory;
        const uint32_t w0 = static_cast<uint16_t>(pwcChars[i]);
        uint32_t cp = w0;
        int step = 1;
        if (w0 >= 0xd800u && w0 <= 0xdbffu && i + 1 < cChars) {
            const uint32_t w1 = static_cast<uint16_t>(pwcChars[i + 1]);
            if (w1 >= 0xdc00u && w1 <= 0xdfffu) {
                cp = 0x10000u + ((w0 - 0xd800u) << 10) + (w1 - 0xdc00u);
                step = 2;
            }
        }
        pwOutGlyphs[g] = cp < 0x10000u && gdi_has_glyph(hdc, cp) ? static_cast<uint16_t>(cp) : 0u;
        psva[g] = 0x0010u; // fClusterStart = 1
        pwLogClust[i] = static_cast<uint16_t>(g);
        if (step == 2) pwLogClust[i + 1] = static_cast<uint16_t>(g);
        g++;
        i += step;
    }
    *pcGlyphs = g;
    return kSOk;
}

int32_t ScriptPlace(void* hdc, void**, const uint16_t* pwGlyphs, int cGlyphs, const uint16_t*, void*, int* piAdvance, int32_t* pGoffset, int32_t* pABC) {
    if (cGlyphs < 0 || (cGlyphs > 0 && (!pwGlyphs || !piAdvance))) return kEInvalidArg;
    gdi_letters_ready();
    const web::Style& style = dc_font_style_ref(hdc);
    int32_t total = 0;
    for (int i = 0; i < cGlyphs; i++) {
        const int32_t adv = static_cast<int32_t>(lroundf(web::char_width(pwGlyphs[i], style)));
        piAdvance[i] = adv;
        if (pGoffset) pGoffset[2 * i] = 0, pGoffset[2 * i + 1] = 0;
        total += adv;
    }
    if (pABC) pABC[0] = 0, pABC[1] = total, pABC[2] = 0;
    return kSOk;
}

int32_t ScriptGetFontProperties(void*, void**, ScriptFontProperties* sfp) {
    if (!sfp) return kEInvalidArg;
    sfp->wgBlank = ' ';
    sfp->wgDefault = 0u;
    sfp->wgInvalid = 0xffffu;
    sfp->wgKashida = 0xffffu;
    sfp->iKashidaWidth = 0;
    return kSOk;
}

const Row kRows[] = {
    VP_ROW(ScriptFreeCache), VP_ROW(ScriptItemize), VP_ROW(ScriptLayout),
    VP_ROW(ScriptShape), VP_ROW(ScriptPlace), VP_ROW(ScriptGetFontProperties),
};
const Table kTable = table_of(kRows);

}

const Table* usp10_table() { return &kTable; }

}
}
