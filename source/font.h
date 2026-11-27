// usbcopy 5.0 UI font: Noto Sans Regular + SemiBold (fonts/, SIL OFL 1.1) linked into the NRO and rasterised on demand
// by stb_truetype (third_party/stb, v1.22), glyphs cached per (face, pixel size, codepoint). Pure: no file, no libnx.
#pragma once
#include <stdint.h>

enum { FONT_REGULAR = 0, FONT_SEMIBOLD = 1 };

typedef struct {
    int w, h, xoff, yoff;      // bitmap size and its offset from the pen position (y: from the baseline, down = +)
    float adv;                 // advance in pixels
    const uint8_t* bmp;        // w * h coverage bytes (NULL when w or h is 0)
} FontGlyph;

// 0, or -1 when an embedded font does not parse.
int font_init(void);
// The glyph of codepoint cp (U+FFFD / .notdef when the font has none). Never NULL after font_init() returned 0.
const FontGlyph* font_glyph(int face, int px, uint32_t cp);
// Kerning between a and b in pixels.
float font_kern(int face, int px, uint32_t a, uint32_t b);
// Ascent / descent (descent < 0) in pixels.
float font_ascent(int face, int px);
float font_descent(int face, int px);
