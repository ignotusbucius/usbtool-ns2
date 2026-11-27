// usbcopy 5.0 UI font (font.h): the two TTF files of fonts/ are linked in with .incbin (byte for byte, licence:
// fonts/OFL.txt) and rasterised by stb_truetype into a glyph cache. Pure computation: malloc / free and math only.
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "font.h"

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wimplicit-fallthrough"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#pragma GCC diagnostic ignored "-Wtype-limits"
#pragma GCC diagnostic ignored "-Wshadow"
#pragma GCC diagnostic ignored "-Wcast-qual"
#pragma GCC diagnostic ignored "-Wunused-but-set-variable"
#define STBTT_STATIC
#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_assert(x) ((void)0)
#include "../third_party/stb/stb_truetype.h"
#pragma GCC diagnostic pop

// The TTF files, verbatim (fonts/README.md). ".incbin" resolves against the compiler's include path (-I.).
__asm__(".section .rodata.usbcopy_font,\"a\"\n"
        ".balign 16\n"
        "usbcopy_font_regular:\n"
        ".incbin \"fonts/NotoSans-Regular.ttf\"\n"
        ".balign 16\n"
        "usbcopy_font_semibold:\n"
        ".incbin \"fonts/NotoSans-SemiBold.ttf\"\n"
        ".previous\n");
extern const unsigned char usbcopy_font_regular[] __asm__("usbcopy_font_regular");
extern const unsigned char usbcopy_font_semibold[] __asm__("usbcopy_font_semibold");

static stbtt_fontinfo g_face[2];
static int g_ok;

// coverage -> alpha: a mild contrast curve, so light text on the dark theme does not look thin
static uint8_t g_lut[256];

#define CACHE_SLOTS 4096    // open addressing; flushed when 3/4 full
typedef struct {
    uint32_t key;           // 0 = empty
    FontGlyph g;
} Slot;
static Slot* g_cache;
static int g_used;

int font_init(void) {
    if (g_ok) return 0;
    const unsigned char* d[2] = {usbcopy_font_regular, usbcopy_font_semibold};
    for (int i = 0; i < 2; i++)
        if (!stbtt_InitFont(&g_face[i], d[i], stbtt_GetFontOffsetForIndex(d[i], 0))) return -1;
    g_cache = calloc(CACHE_SLOTS, sizeof(Slot));
    if (!g_cache) return -1;
    for (int i = 0; i < 256; i++) {
        // y = x^(1/1.35): lifts the mid coverages (0.5 -> 0.6), keeps 0 and 255
        const float y = powf(i / 255.0f, 1.0f / 1.35f);
        int v = (int)(y * 255.0f + 0.5f);
        g_lut[i] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
    }
    g_ok = 1;
    return 0;
}

static float scale(int face, int px) { return stbtt_ScaleForMappingEmToPixels(&g_face[face], (float)px); }

static void flush(void) {
    for (int i = 0; i < CACHE_SLOTS; i++)
        if (g_cache[i].key) free((void*)g_cache[i].g.bmp);
    memset(g_cache, 0, CACHE_SLOTS * sizeof(Slot));
    g_used = 0;
}

static void render(FontGlyph* o, int face, int px, uint32_t cp) {
    const stbtt_fontinfo* f = &g_face[face];
    int gi = stbtt_FindGlyphIndex(f, (int)cp);
    if (!gi && cp != 0xfffd) gi = stbtt_FindGlyphIndex(f, 0xfffd);
    const float s = scale(face, px);
    int adv = 0, lsb = 0, x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    stbtt_GetGlyphHMetrics(f, gi, &adv, &lsb);
    stbtt_GetGlyphBitmapBox(f, gi, s, s, &x0, &y0, &x1, &y1);
    memset(o, 0, sizeof(*o));
    o->adv = adv * s;
    o->xoff = x0, o->yoff = y0;
    const int w = x1 - x0, h = y1 - y0;
    if (w <= 0 || h <= 0 || w > 512 || h > 512) return;
    uint8_t* b = malloc((size_t)w * (size_t)h);
    if (!b) return;
    stbtt_MakeGlyphBitmap(f, b, w, h, w, s, s, gi);
    for (int i = 0; i < w * h; i++) b[i] = g_lut[b[i]];
    o->w = w, o->h = h, o->bmp = b;
}

const FontGlyph* font_glyph(int face, int px, uint32_t cp) {
    static FontGlyph none;
    if (!g_ok) return &none;
    if (px < 4) px = 4;
    if (px > 127) px = 127;
    if (cp > 0x1fffff) cp = 0xfffd;
    const uint32_t key = 1u << 31 | (uint32_t)(face & 1) << 30 | (uint32_t)px << 22 | cp;    // cp < 2^21 -> bits 0..20
    uint32_t h = (key * 2654435761u) >> 20;    // 12 bits
    for (;;) {
        Slot* s = &g_cache[h & (CACHE_SLOTS - 1)];
        if (s->key == key) return &s->g;
        if (!s->key) break;
        h++;
    }
    if (g_used >= CACHE_SLOTS * 3 / 4) {
        flush();
        return font_glyph(face, px, cp);
    }
    Slot* s = &g_cache[h & (CACHE_SLOTS - 1)];
    s->key = key;
    g_used++;
    render(&s->g, face, px, cp);
    return &s->g;
}

float font_kern(int face, int px, uint32_t a, uint32_t b) {
    if (!g_ok) return 0;
    return stbtt_GetCodepointKernAdvance(&g_face[face], (int)a, (int)b) * scale(face, px);
}

float font_ascent(int face, int px) {
    int a = 0, d = 0, g = 0;
    if (!g_ok) return (float)px;
    stbtt_GetFontVMetrics(&g_face[face], &a, &d, &g);
    return a * scale(face, px);
}

float font_descent(int face, int px) {
    int a = 0, d = 0, g = 0;
    if (!g_ok) return 0;
    stbtt_GetFontVMetrics(&g_face[face], &a, &d, &g);
    return d * scale(face, px);
}
