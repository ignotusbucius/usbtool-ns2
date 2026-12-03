// usbcopy 5.0 UI renderer (ui.h): anti-aliased shapes (signed-distance coverage per pixel), vector icons, Noto Sans
// text through font.c, and the screens: two panes + footer, centred cards (confirm / error), the progress card, toasts.
// Pure: memory and math only. Colours are 0x00RRGGBB.
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "font.h"
#include "ui.h"

// ---------------------------------------------------------------- theme
// Logo palette: cream paper, petrol teal for interaction, vermilion for danger.
#define C_BG 0xfcf2e3
#define C_PANEL 0xf9f0e2
#define C_PANEL_HI 0xfffaf1
#define C_BORDER 0xd8cbbb
#define C_LINE 0xe2d7c7
#define C_TEXT 0x183631
#define C_TEXT2 0x405a52
#define C_TEXT3 0x526a61
#define C_ACCENT_FILL 0x04766c
#define C_ACCENT C_ACCENT_FILL
#define C_ACCENT_TXT 0x005e56
#define C_SEL 0xd9ede3
#define C_SEL_IDLE 0xeee4d5
#define C_FOLDER 0x168a7d
#define C_FOLDER_BACK 0x075e56
#define C_FILE 0x718d81
#define C_FILE_FOLD 0xc2d6c9
#define C_TRACK 0xe5dbcc
#define C_CARD 0xfffaf1
#define C_DANGER 0xf9363a
#define C_DANGER_FILL 0xba2633
#define C_DANGER_TXT 0x9b2030
#define C_DANGER_BG 0xfbe2db
#define C_WARN 0x85501f
#define C_WARN_BG 0xf6e7cb
#define C_GLYPH 0x12665d
#define C_GLYPH_TXT 0xfffaf1
#define C_GLYPH_DIM 0xded5c6
#define C_GLYPH_DIM_TXT 0x43594f
#define C_TOAST C_CARD
#define C_OUTLINE 0x859c8d
#define C_ON_ACCENT 0xfffaf1
#define C_VERIFY 0x22594f
#define C_MUTED_BAR 0x7c8d80

#define TOP_H 64
#define PANE_Y 76
#define PANE_H 528
#define PANE_W 604
#define ROW_H 40
#define LIST_DY 112
#define FOOT_Y 656

static UiCanvas* g_c;
static int g_font_ok;
static int g_cx0, g_cy0, g_cx1 = UI_W, g_cy1 = UI_H;    // clip rectangle

typedef struct {
    int x, y, w, h;
    uint64_t bit;
} Hit;
static Hit g_fhit[UI_MAX_FOOT + 2];
static int g_nfhit;
static Hit g_chit[4];
static int g_nchit, g_card_on;
static int g_card_x, g_card_y, g_card_w, g_card_h;

static void clip(int x0, int y0, int x1, int y1) {
    g_cx0 = x0 < 0 ? 0 : x0, g_cy0 = y0 < 0 ? 0 : y0;
    g_cx1 = x1 > UI_W ? UI_W : x1, g_cy1 = y1 > UI_H ? UI_H : y1;
}
static void noclip(void) { clip(0, 0, UI_W, UI_H); }

static inline void put(int x, int y, uint32_t col, int a) {
    if (a <= 0 || x < g_cx0 || y < g_cy0 || x >= g_cx1 || y >= g_cy1) return;
    uint32_t* p = &g_c->px[y * UI_W + x];
    if (a >= 255) {
        *p = col;
        return;
    }
    const uint32_t d = *p;
    const int dr = d >> 16 & 0xff, dg = d >> 8 & 0xff, db = d & 0xff;
    const int sr = col >> 16 & 0xff, sg = col >> 8 & 0xff, sb = col & 0xff;
    const int r = dr + ((sr - dr) * a + 127) / 255, g = dg + ((sg - dg) * a + 127) / 255, b = db + ((sb - db) * a + 127) / 255;
    *p = (uint32_t)r << 16 | (uint32_t)g << 8 | (uint32_t)b;
}

static inline float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

static void fill(int x, int y, int w, int h, uint32_t col, int a) {
    int x0 = x < g_cx0 ? g_cx0 : x, y0 = y < g_cy0 ? g_cy0 : y;
    int x1 = x + w > g_cx1 ? g_cx1 : x + w, y1 = y + h > g_cy1 ? g_cy1 : y + h;
    for (int j = y0; j < y1; j++) {
        if (a >= 255) {
            uint32_t* p = &g_c->px[j * UI_W];
            for (int i = x0; i < x1; i++) p[i] = col;
        } else {
            for (int i = x0; i < x1; i++) put(i, j, col, a);
        }
    }
}

// Coverage (0..1) of the pixel (px, py) by a rounded rectangle.
static float rr_cov(int px, int py, float x, float y, float w, float h, float r) {
    const float cx = px + 0.5f, cy = py + 0.5f, hx = w * 0.5f, hy = h * 0.5f;
    if (r > hx) r = hx;
    if (r > hy) r = hy;
    const float qx = fabsf(cx - (x + hx)) - (hx - r), qy = fabsf(cy - (y + hy)) - (hy - r);
    const float ox = qx > 0 ? qx : 0, oy = qy > 0 ? qy : 0;
    const float in = qx > qy ? qx : qy;
    const float d = sqrtf(ox * ox + oy * oy) + (in < 0 ? in : 0) - r;
    return clampf(0.5f - d, 0, 1);
}

static void rrect(float x, float y, float w, float h, float r, uint32_t col, int a) {
    if (w <= 0 || h <= 0) return;
    const int x0 = (int)floorf(x), y0 = (int)floorf(y), x1 = (int)ceilf(x + w), y1 = (int)ceilf(y + h);
    for (int j = y0; j < y1; j++) {
        if (j < g_cy0 || j >= g_cy1) continue;
        const int mid = j >= y + r && j + 1 <= y + h - r;
        for (int i = x0; i < x1; i++) {
            if (mid && i >= x + 1 && i + 2 <= x + w) {
                put(i, j, col, a);
                continue;
            }
            if (!mid && i >= x + r && i + 1 <= x + w - r && j >= y + 1 && j + 2 <= y + h) {
                put(i, j, col, a);
                continue;
            }
            const float c = rr_cov(i, j, x, y, w, h, r);
            if (c > 0) put(i, j, col, (int)(c * a + 0.5f));
        }
    }
}

// A rounded-rectangle outline of width t (inside the box).
static void rstroke(float x, float y, float w, float h, float r, float t, uint32_t col, int a) {
    const int x0 = (int)floorf(x), y0 = (int)floorf(y), x1 = (int)ceilf(x + w), y1 = (int)ceilf(y + h);
    const float ir = r - t > 0 ? r - t : 0;
    for (int j = y0; j < y1; j++) {
        if (j < g_cy0 || j >= g_cy1) continue;
        for (int i = x0; i < x1; i++) {
            if (i > x + r + 1 && i + 2 < x + w - r && j > y + t + 1 && j + 2 < y + h - t) {
                i = (int)(x + w - r) - 2;    // the inside of a long top/bottom-free span: skip to its right end
                continue;
            }
            const float c = rr_cov(i, j, x, y, w, h, r) - rr_cov(i, j, x + t, y + t, w - 2 * t, h - 2 * t, ir);
            if (c > 0) put(i, j, col, (int)(c * a + 0.5f));
        }
    }
}

static void disc(float cx, float cy, float r, uint32_t col, int a) { rrect(cx - r, cy - r, 2 * r, 2 * r, r, col, a); }
static void ring(float cx, float cy, float r, float t, uint32_t col, int a) {
    rstroke(cx - r, cy - r, 2 * r, 2 * r, r, t, col, a);
}

// A line of width wd with round caps.
static void line(float ax, float ay, float bx, float by, float wd, uint32_t col, int a) {
    const float hw = wd * 0.5f;
    const int x0 = (int)floorf((ax < bx ? ax : bx) - hw - 1), x1 = (int)ceilf((ax > bx ? ax : bx) + hw + 1);
    const int y0 = (int)floorf((ay < by ? ay : by) - hw - 1), y1 = (int)ceilf((ay > by ? ay : by) + hw + 1);
    const float dx = bx - ax, dy = by - ay, ll = dx * dx + dy * dy;
    for (int j = y0; j < y1; j++)
        for (int i = x0; i < x1; i++) {
            const float px = i + 0.5f - ax, py = j + 0.5f - ay;
            float t = ll > 0 ? (px * dx + py * dy) / ll : 0;
            t = clampf(t, 0, 1);
            const float ex = px - dx * t, ey = py - dy * t;
            const float c = clampf(hw - sqrtf(ex * ex + ey * ey) + 0.5f, 0, 1);
            if (c > 0) put(i, j, col, (int)(c * a + 0.5f));
        }
}

// A convex polygon (either winding).
static void poly(const float* p, int n, uint32_t col, int a) {
    float minx = p[0], maxx = p[0], miny = p[1], maxy = p[1], area = 0;
    for (int k = 0; k < n; k++) {
        const float x = p[2 * k], y = p[2 * k + 1], nx = p[2 * ((k + 1) % n)], ny = p[2 * ((k + 1) % n) + 1];
        if (x < minx) minx = x;
        if (x > maxx) maxx = x;
        if (y < miny) miny = y;
        if (y > maxy) maxy = y;
        area += x * ny - nx * y;
    }
    const float s = area > 0 ? 1.0f : -1.0f;
    for (int j = (int)floorf(miny) - 1; j <= (int)ceilf(maxy); j++)
        for (int i = (int)floorf(minx) - 1; i <= (int)ceilf(maxx); i++) {
            float m = 1e9f;
            for (int k = 0; k < n; k++) {
                const float x = p[2 * k], y = p[2 * k + 1], nx = p[2 * ((k + 1) % n)], ny = p[2 * ((k + 1) % n) + 1];
                const float ex = nx - x, ey = ny - y, len = sqrtf(ex * ex + ey * ey);
                if (len <= 0) continue;
                const float d = s * (ex * (j + 0.5f - y) - ey * (i + 0.5f - x)) / len;
                if (d < m) m = d;
            }
            const float c = clampf(m + 0.5f, 0, 1);
            if (c > 0) put(i, j, col, (int)(c * a + 0.5f));
        }
}

// A soft drop shadow under a rounded box: six growing rounded rectangles, each 14/255 black, blended once per pixel
// and only outside the box (the box is drawn over it).
static void shadow(float x, float y, float w, float h, float r) {
    const int x0 = (int)floorf(x - 13), y0 = (int)floorf(y - 7), x1 = (int)ceilf(x + w + 13), y1 = (int)ceilf(y + h + 19);
    for (int j = y0; j < y1; j++) {
        if (j < g_cy0 || j >= g_cy1) continue;
        for (int i = x0; i < x1; i++) {
            if (i > x + r && i + 1 < x + w - r && j > y + 1 && j + 1 < y + h) {    // under the box: hidden
                i = (int)(x + w - r) - 1;
                continue;
            }
            if (j > y + r && j + 1 < y + h - r && i > x + 1 && i + 1 < x + w) continue;
            float a = 0;
            for (int k = 1; k <= 6; k++) a += 14 * rr_cov(i, j, x - k * 2, y - k * 2 + 6, w + k * 4, h + k * 4, r + k * 2);
            if (a > 0) put(i, j, 0x000000, (int)(a + 0.5f));
        }
    }
}

// ---------------------------------------------------------------- text
static uint32_t utf8_next(const char** sp) {
    const unsigned char* s = (const unsigned char*)*sp;
    uint32_t c = s[0];
    int n = 0;
    if (c < 0x80) n = 0;
    else if ((c & 0xe0) == 0xc0) c &= 0x1f, n = 1;
    else if ((c & 0xf0) == 0xe0) c &= 0x0f, n = 2;
    else if ((c & 0xf8) == 0xf0) c &= 0x07, n = 3;
    else {
        *sp += 1;
        return 0xfffd;
    }
    for (int i = 1; i <= n; i++) {
        if ((s[i] & 0xc0) != 0x80) {
            *sp += i;
            return 0xfffd;
        }
        c = c << 6 | (s[i] & 0x3f);
    }
    *sp += n + 1;
    if (c < 0x20 || (c >= 0x7f && c < 0xa0)) return 0xfffd;    // control characters: never drawn as such
    return c;
}

static float text_w(int face, int px, const char* s) {
    if (!g_font_ok || !s) return 0;
    float w = 0;
    uint32_t prev = 0;
    while (*s) {
        const uint32_t cp = utf8_next(&s);
        if (prev) w += font_kern(face, px, prev, cp);
        w += font_glyph(face, px, cp)->adv;
        prev = cp;
    }
    return w;
}

// Draws s with its baseline at y; returns the pen position after it.
static float text(int face, int px, float x, float y, uint32_t col, const char* s) {
    if (!g_font_ok || !s) return x;
    uint32_t prev = 0;
    while (*s) {
        const uint32_t cp = utf8_next(&s);
        if (prev) x += font_kern(face, px, prev, cp);
        const FontGlyph* g = font_glyph(face, px, cp);
        if (g->bmp) {
            const int gx = (int)floorf(x + 0.5f) + g->xoff, gy = (int)floorf(y + 0.5f) + g->yoff;
            for (int j = 0; j < g->h; j++)
                for (int i = 0; i < g->w; i++) {
                    const int cov = g->bmp[j * g->w + i];
                    if (cov) put(gx + i, gy + j, col, cov);
                }
        }
        x += g->adv;
        prev = cp;
    }
    return x;
}

static float text_r(int face, int px, float right, float y, uint32_t col, const char* s) {
    const float w = text_w(face, px, s);
    text(face, px, right - w, y, col, s);
    return right - w;
}

static float text_c(int face, int px, float cx, float y, uint32_t col, const char* s) {
    const float w = text_w(face, px, s);
    text(face, px, cx - w / 2, y, col, s);
    return w;
}

#define ELL "\xe2\x80\xa6"    // U+2026

// s cut to maxw with an ellipsis at the end (mid = 0) or in the middle (mid = 1: keeps a file name's extension).
static void fit(int face, int px, const char* s, float maxw, int mid, char* out, size_t n) {
    snprintf(out, n, "%s", s);
    if (!s[0] || !g_font_ok || text_w(face, px, out) <= maxw) return;    // (an empty s has no codepoint to cut)
    const float budget = maxw - text_w(face, px, ELL);
    static size_t off[601];
    static float aw[600];
    int nc = 0;
    for (const char* p = s; *p && nc < 600;) {
        const char* q = p;
        const uint32_t cp = utf8_next(&q);
        off[nc] = (size_t)(p - s), aw[nc] = font_glyph(face, px, cp)->adv, nc++;
        p = q;
    }
    {    // the end of the last codepoint
        const char* q = s + off[nc - 1];
        utf8_next(&q);
        off[nc] = (size_t)(q - s);
    }
    int h = 0, t = nc;
    float hw = 0, tw = 0;
    if (budget > 0) {
        if (!mid) {
            while (h < nc && hw + aw[h] <= budget) hw += aw[h++];
            snprintf(out, n, "%.*s" ELL, (int)off[h], s);
            return;
        }
        for (;;) {    // grow the shorter side first; the tail first on a tie (it holds the extension)
            const int tail_ok = t > h && hw + tw + aw[t - 1] <= budget, head_ok = h < t && hw + tw + aw[h] <= budget;
            if (tail_ok && (tw <= hw || !head_ok)) tw += aw[--t];
            else if (head_ok) hw += aw[h++];
            else break;
        }
    }
    if (t >= nc) snprintf(out, n, "%.*s" ELL, (int)off[h], s);
    else snprintf(out, n, "%.*s" ELL "%s", (int)off[h], s, s + off[t]);
}

static void text_fit(int face, int px, float x, float y, float maxw, int mid, uint32_t col, const char* s) {
    char b[600];
    fit(face, px, s, maxw, mid, b, sizeof(b));
    text(face, px, x, y, col, b);
}

// Word wrap: calls out(line) for each line of s that fits maxw (breaks after a space or a '/'; a longer word is cut).
// Returns the number of lines (at most maxl; the last one gets an ellipsis when s does not fit).
static int wrap(int face, int px, const char* s, float maxw, char (*out)[256], int maxl) {
    int nl = 0;
    while (*s && nl < maxl) {
        while (*s == ' ') s++;
        if (!*s) break;
        const char* p = s;
        const char* brk = NULL;
        float w = 0;
        uint32_t prev = 0;
        while (*p && *p != '\n') {
            const char* q = p;
            const uint32_t cp = utf8_next(&q);
            float a = font_glyph(face, px, cp)->adv + (prev ? font_kern(face, px, prev, cp) : 0);
            if (w + a > maxw && p > s) break;
            w += a;
            prev = cp;
            p = q;
            if (cp == ' ' || cp == '/') brk = p;
        }
        const char* end = p;
        if (*p && *p != '\n' && brk && brk > s) end = brk;
        size_t len = (size_t)(end - s);
        if (len > 255) len = 255;
        if (nl == maxl - 1 && *end && *end != '\n') {
            char tmp[600];
            snprintf(tmp, sizeof(tmp), "%s", s);
            char* nlp = strchr(tmp, '\n');
            if (nlp) *nlp = 0;
            fit(face, px, tmp, maxw, 0, out[nl], 256);
            return nl + 1;
        }
        snprintf(out[nl], 256, "%.*s", (int)len, s);
        size_t l2 = strlen(out[nl]);
        while (l2 && out[nl][l2 - 1] == ' ') out[nl][--l2] = 0;
        nl++;
        s = end;
        if (*s == '\n') s++;
    }
    return nl;
}

// ---------------------------------------------------------------- icons
static void icon_folder(float x, float y, float s, uint32_t front, uint32_t back, int a) {
    rrect(x + s * 0.02f, y + s * 0.12f, s * 0.44f, s * 0.24f, s * 0.08f, back, a);
    rrect(x, y + s * 0.22f, s, s * 0.66f, s * 0.1f, back, a);
    rrect(x, y + s * 0.34f, s, s * 0.54f, s * 0.1f, front, a);
}

static void icon_file(float x, float y, float s, uint32_t col, uint32_t fold, int a) {
    const float w = s * 0.74f, h = s * 0.94f, x0 = x + (s - w) / 2, y0 = y + (s - h) / 2, c = w * 0.34f;
    const float p[] = {x0, y0, x0 + w - c, y0, x0 + w, y0 + c, x0 + w, y0 + h, x0, y0 + h};
    poly(p, 5, col, a);
    const float f[] = {x0 + w - c, y0, x0 + w - c, y0 + c, x0 + w, y0 + c};
    poly(f, 3, fold, a);
}

static void icon_sd(float x, float y, float s, uint32_t col, uint32_t dark) {
    const float w = s * 0.74f, h = s * 0.94f, x0 = x + (s - w) / 2, y0 = y + (s - h) / 2, c = w * 0.3f;
    const float p[] = {x0 + c, y0, x0 + w, y0, x0 + w, y0 + h, x0, y0 + h, x0, y0 + c};
    poly(p, 5, col, 255);
    for (int i = 0; i < 4; i++) rrect(x0 + w * (0.3f + 0.16f * i), y0 + h * 0.08f, w * 0.09f, h * 0.2f, 1, dark, 255);
}

static void icon_usb(float x, float y, float s, uint32_t col, uint32_t dark) {
    rrect(x, y + s * 0.28f, s * 0.66f, s * 0.44f, s * 0.1f, col, 255);
    rrect(x + s * 0.62f, y + s * 0.35f, s * 0.36f, s * 0.3f, s * 0.04f, col, 200);
    rrect(x + s * 0.72f, y + s * 0.42f, s * 0.08f, s * 0.07f, 1, dark, 255);
    rrect(x + s * 0.72f, y + s * 0.52f, s * 0.08f, s * 0.07f, 1, dark, 255);
}

static void icon_volume(float x, float y, float s, uint32_t col) {
    rrect(x, y + s * 0.22f, s, s * 0.56f, s * 0.12f, col, 255);
    disc(x + s * 0.78f, y + s * 0.5f, s * 0.07f, C_ACCENT, 255);
    rrect(x + s * 0.14f, y + s * 0.46f, s * 0.4f, s * 0.08f, s * 0.04f, C_PANEL, 255);
}

static void check_mark(float cx, float cy, float r, uint32_t col) {
    line(cx - r * 0.45f, cy + r * 0.02f, cx - r * 0.12f, cy + r * 0.36f, r * 0.24f, col, 255);
    line(cx - r * 0.12f, cy + r * 0.36f, cx + r * 0.48f, cy - r * 0.34f, r * 0.24f, col, 255);
}

static void icon_check(float cx, float cy, float r, int on) {
    if (on) {
        disc(cx, cy, r, C_ACCENT, 255);
        check_mark(cx, cy, r, C_ON_ACCENT);
    } else {
        ring(cx, cy, r, 2, C_TEXT3, 255);
    }
}

static void chevron(float x, float cy, float s, uint32_t col) {
    line(x, cy - s, x + s * 0.8f, cy, 2.2f, col, 255);
    line(x + s * 0.8f, cy, x, cy + s, 2.2f, col, 255);
}

static void arrow_right(float x, float cy, float len, float wd, uint32_t col) {
    line(x, cy, x + len, cy, wd, col, 255);
    line(x + len - len * 0.4f, cy - len * 0.4f, x + len, cy, wd, col, 255);
    line(x + len - len * 0.4f, cy + len * 0.4f, x + len, cy, wd, col, 255);
}

// 32x32 RGBA artwork, the same design as the hbmenu icon.
__asm__(".pushsection .rodata.usbtool_icon,\"a\"\n"
        "usbtool_header:\n"
        ".incbin \"assets/usbtool-header.rgba\"\n"
        ".if (. - usbtool_header) != 4096\n.error \"expected a 32x32 RGBA icon\"\n.endif\n"
        ".popsection\n");
extern const unsigned char usbtool_header[32 * 32 * 4] __asm__("usbtool_header");

static void icon_logo(int x, int y) {
    for (int row = 0; row < 32; row++) {
        for (int col = 0; col < 32; col++) {
            const unsigned char* p = usbtool_header + 4 * (row * 32 + col);
            put(x + col, y + row, (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2], p[3]);
        }
    }
}

static void icon_warn(float cx, float cy, float s, uint32_t col, uint32_t mark) {
    const float p[] = {cx, cy - s * 0.5f, cx + s * 0.56f, cy + s * 0.46f, cx - s * 0.56f, cy + s * 0.46f};
    poly(p, 3, col, 255);
    line(cx, cy - s * 0.14f, cx, cy + s * 0.16f, s * 0.11f, mark, 255);
    disc(cx, cy + s * 0.32f, s * 0.065f, mark, 255);
}

static void icon_trash(float cx, float cy, float s, uint32_t col) {
    line(cx - s * 0.42f, cy - s * 0.3f, cx + s * 0.42f, cy - s * 0.3f, s * 0.1f, col, 255);
    rrect(cx - s * 0.14f, cy - s * 0.46f, s * 0.28f, s * 0.12f, s * 0.04f, col, 255);
    const float p[] = {cx - s * 0.32f, cy - s * 0.2f, cx + s * 0.32f, cy - s * 0.2f, cx + s * 0.26f, cy + s * 0.46f,
                       cx - s * 0.26f, cy + s * 0.46f};
    poly(p, 4, col, 255);
}

static void icon_copy(float cx, float cy, float s, uint32_t col, uint32_t bg) {
    rstroke(cx - s * 0.42f, cy - s * 0.42f, s * 0.56f, s * 0.6f, s * 0.1f, s * 0.09f, col, 255);
    rrect(cx - s * 0.14f, cy - s * 0.18f, s * 0.56f, s * 0.6f, s * 0.1f, bg, 255);
    rstroke(cx - s * 0.14f, cy - s * 0.18f, s * 0.56f, s * 0.6f, s * 0.1f, s * 0.09f, col, 255);
}

// Socket face above, drive in profile below: only the outside of the plug is visible.
static void illus_usb(float cx, float cy, int ok) {
    const uint32_t body = ok ? C_ACCENT_FILL : C_DANGER_FILL, edge = ok ? 0x24534a : C_DANGER_TXT;
    rrect(cx - 40, cy - 76, 80, 28, 14, 0x587e72, 255);
    rstroke(cx - 40, cy - 76, 80, 28, 14, 2, edge, 255);
    rrect(cx - 34, cy - 71, 68, 18, 9, 0x233e36, 255);
    rrect(cx - 25, cy - 64, 50, 4, 2, 0xa1b7aa, 255);
    for (int i = 0; i < 3; i++) disc(cx, cy - 36 + i * 10, 2.6f, C_TEXT3, 200 - i * 50);
    rrect(cx - 27, cy - 7, 54, 39, 7, 0x9bb4aa, 255);
    rstroke(cx - 27, cy - 7, 54, 39, 7, 1.5f, 0x597c70, 255);
    rrect(cx - 23, cy + 19, 46, 13, 2, 0x7f9f91, 255);  // shadow where the shell meets the drive
    rrect(cx - 40, cy + 28, 80, 108, 18, body, 255);                   // the body
    rstroke(cx - 40, cy + 28, 80, 108, 18, 2, edge, 255);
    disc(cx, cy + 108, 6, ok ? C_ON_ACCENT : C_DANGER_BG, 255);
}

// ---------------------------------------------------------------- button glyphs
static float glyph_w(int g) {
    switch (g) {
    case UI_G_L: case UI_G_R: return 30;
    case UI_G_ZL: case UI_G_ZR: return 40;
    default: return 28;
    }
}

static float glyph(float x, float cy, int g, int dim) {
    const uint32_t bg = dim ? C_GLYPH_DIM : C_GLYPH, fg = dim ? C_GLYPH_DIM_TXT : C_GLYPH_TXT;
    const float w = glyph_w(g);
    const char* t = NULL;
    switch (g) {
    case UI_G_A: t = "A"; break;
    case UI_G_B: t = "B"; break;
    case UI_G_X: t = "X"; break;
    case UI_G_Y: t = "Y"; break;
    case UI_G_L: t = "L"; break;
    case UI_G_R: t = "R"; break;
    case UI_G_ZL: t = "ZL"; break;
    case UI_G_ZR: t = "ZR"; break;
    default: break;
    }
    if (g == UI_G_L || g == UI_G_R || g == UI_G_ZL || g == UI_G_ZR) {
        rrect(x, cy - 12, w, 24, 8, bg, 255);
        text_c(FONT_SEMIBOLD, 14, x + w / 2, cy + 5, fg, t);
    } else if (g == UI_G_PLUS || g == UI_G_MINUS) {
        disc(x + 14, cy, 14, bg, 255);
        line(x + 8, cy, x + 20, cy, 2.6f, fg, 255);
        if (g == UI_G_PLUS) line(x + 14, cy - 6, x + 14, cy + 6, 2.6f, fg, 255);
    } else if (g == UI_G_DPAD_LR) {
        ring(x + 14, cy, 14, 2, bg, 255);
        const float l[] = {x + 5, cy, x + 11, cy - 5, x + 11, cy + 5};
        const float r[] = {x + 23, cy, x + 17, cy - 5, x + 17, cy + 5};
        poly(l, 3, bg, 255);
        poly(r, 3, bg, 255);
    } else {
        disc(x + 14, cy, 14, bg, 255);
        text_c(FONT_SEMIBOLD, 16, x + 14, cy + 6, fg, t);
    }
    return w;
}

// ---------------------------------------------------------------- formatting
void ui_fmt_size(char* out, size_t n, uint64_t b) {
    static const char* const u[] = {"KB", "MB", "GB", "TB"};
    if (b < 1024) {
        snprintf(out, n, "%llu bytes", (unsigned long long)b);
        return;
    }
    double v = b / 1024.0;
    int k = 0;
    while (v >= 1000 && k < 3) v /= 1024.0, k++;
    if (k == 0) snprintf(out, n, "%.0f KB", v < 1 ? 1 : v);
    else if (v < 100) snprintf(out, n, "%.1f %s", v, u[k]);
    else snprintf(out, n, "%.0f %s", v, u[k]);
}

// ---------------------------------------------------------------- the main view
static int g_pane_x[2] = {24, 652};

static void crumbs(const UiPane* p, float x, float y, float maxw) {
    // root, then every component of rel; when too wide, the leading components become "…"
    const char* sep = "  \xe2\x80\xba  ";    // U+203A
    const char* comp[64];
    int len[64], nc = 0;
    comp[nc] = p->root_label, len[nc] = (int)strlen(p->root_label), nc++;
    if (p->vlist) comp[nc] = "Pick a volume", len[nc] = 13, nc++;
    for (const char* s = p->rel; s && *s && nc < 64;) {
        const char* e = strchr(s, '/');
        const int l = e ? (int)(e - s) : (int)strlen(s);
        if (l) comp[nc] = s, len[nc] = l, nc++;
        s = e ? e + 1 : s + l;
    }
    const float sw = text_w(FONT_REGULAR, 18, sep);
    int first = 1;    // the first component shown after the root (or "…")
    for (;;) {
        float w = text_w(FONT_REGULAR, 18, p->root_label);
        if (first > 1) w += sw + text_w(FONT_REGULAR, 18, ELL);
        for (int i = first; i < nc; i++) {
            char b[260];
            snprintf(b, sizeof(b), "%.*s", len[i], comp[i]);
            w += sw + text_w(i == nc - 1 ? FONT_SEMIBOLD : FONT_REGULAR, 18, b);
        }
        if (w <= maxw || first >= nc - 1) break;
        first++;
    }
    float px = x;
    if (nc == 1) {
        text_fit(FONT_SEMIBOLD, 18, px, y, maxw, 0, C_TEXT, p->root_label);
        return;
    }
    px = text(FONT_REGULAR, 18, px, y, C_TEXT2, p->root_label);
    if (first > 1) {
        px = text(FONT_REGULAR, 18, px, y, C_TEXT3, sep);
        px = text(FONT_REGULAR, 18, px, y, C_TEXT2, ELL);
    }
    for (int i = first; i < nc; i++) {
        char b[260];
        snprintf(b, sizeof(b), "%.*s", len[i], comp[i]);
        px = text(FONT_REGULAR, 18, px, y, C_TEXT3, sep);
        const int last = i == nc - 1;
        if (last) text_fit(FONT_SEMIBOLD, 18, px, y, x + maxw - px, 1, C_TEXT, b);
        else px = text(FONT_REGULAR, 18, px, y, C_TEXT2, b);
    }
}

static void empty_state(const UiPane* p, float x, float y, float w, float h) {
    const float cx = x + w / 2, cy = y + h / 2;
    const char *t = NULL, *s = NULL, *s2 = NULL;
    switch (p->empty) {
    case UI_EMPTY_FOLDER:
        icon_folder(cx - 36, cy - 70, 72, 0x9fb9aa, 0x6c8b7e, 255);
        t = "Empty folder";
        break;
    case UI_EMPTY_NODRIVE:
        illus_usb(cx, cy - 64, 1);
        t = "Plug in a USB drive";
        s = "FAT32 or exFAT. It shows up on its own.";
        break;
    case UI_EMPTY_FAILED:
        illus_usb(cx, cy - 64, 0);
        t = "The drive stopped responding";
        s = "Unplug it and plug it back in.";
        break;
    case UI_EMPTY_NOFS:
        illus_usb(cx, cy - 64, 0);
        t = "No FAT32 or exFAT on this drive";
        s = "NTFS and ext4 aren't supported.";
        break;
    case UI_EMPTY_ERROR:
    default:
        icon_warn(cx, cy - 40, 56, C_WARN, C_PANEL);
        t = "Can't open this folder";
        s = p->state;
        break;
    }
    const float ty = p->empty == UI_EMPTY_NODRIVE || p->empty == UI_EMPTY_FAILED || p->empty == UI_EMPTY_NOFS ? cy + 116 : cy + 26;
    char b[300];
    fit(FONT_SEMIBOLD, 22, t, w - 40, 0, b, sizeof(b));
    text_c(FONT_SEMIBOLD, 22, cx, ty, C_TEXT, b);
    if (s) {
        fit(FONT_REGULAR, 17, s, w - 40, 0, b, sizeof(b));
        text_c(FONT_REGULAR, 17, cx, ty + 30, C_TEXT2, b);
    }
    if (s2) {
        fit(FONT_REGULAR, 17, s2, w - 40, 0, b, sizeof(b));
        text_c(FONT_REGULAR, 17, cx, ty + 54, C_TEXT2, b);
    }
}

static void draw_pane(const UiPane* p, int x) {
    const int y = PANE_Y, w = PANE_W, h = PANE_H;
    rrect(x, y, w, h, 18, p->active ? C_PANEL_HI : C_PANEL, 255);
    if (p->active) rstroke(x, y, w, h, 18, 2, C_ACCENT, 255);
    else rstroke(x, y, w, h, 18, 1, C_BORDER, 255);
    // header: icon, name, drive name, free space
    const uint32_t ic = p->active ? C_ACCENT : C_TEXT3;
    if (p->usb) icon_usb(x + 20, y + 14, 32, ic, p->active ? C_PANEL_HI : C_PANEL);
    else icon_sd(x + 22, y + 14, 30, ic, p->active ? C_PANEL_HI : C_PANEL);
    char sp[96] = "", a[24], b[24];
    if (p->space_known) {
        ui_fmt_size(a, sizeof(a), p->free_bytes);
        if (p->total_bytes) {
            ui_fmt_size(b, sizeof(b), p->total_bytes);
            snprintf(sp, sizeof(sp), "%s free of %s", a, b);
        } else {
            snprintf(sp, sizeof(sp), "%s free", a);
        }
    }
    const float spw = text_w(FONT_REGULAR, 17, sp);
    if (sp[0]) text_r(FONT_REGULAR, 17, x + w - 22, y + 38, C_TEXT2, sp);
    float tx = text(FONT_SEMIBOLD, 22, x + 64, y + 38, p->active ? C_TEXT : C_TEXT2, p->title);
    if (p->subtitle && p->subtitle[0]) {
        const float room = x + w - 22 - spw - 16 - tx;
        char sub[96];
        snprintf(sub, sizeof(sub), "  \xc2\xb7  %s", p->subtitle);    // U+00B7
        if (room > 40) text_fit(FONT_REGULAR, 18, tx, y + 38, room, 0, C_TEXT2, sub);
    }
    // the free-space bar
    rrect(x + 22, y + 54, w - 44, 6, 3, C_TRACK, 255);
    if (p->space_known && p->total_bytes) {
        const double used = p->free_bytes >= p->total_bytes ? 0 : (double)(p->total_bytes - p->free_bytes) / (double)p->total_bytes;
        const float uw = (float)((w - 44) * used);
        if (uw > 0) rrect(x + 22, y + 54, uw < 6 ? 6 : uw, 6, 3, used > 0.92 ? C_WARN : p->active ? C_ACCENT : C_TEXT3, 255);
    }
    // breadcrumb + selection summary: the crumb's width is fixed (the right 200 px belong to the summary), so a
    // selection never moves it (5.3.0)
    const float cw = w - 44 - 200;
    if (p->marked) {
        char m[64];
        ui_fmt_size(a, sizeof(a), p->marked_bytes);
        if (p->marked_bytes) snprintf(m, sizeof(m), "%d selected \xc2\xb7 %s", p->marked, a);
        else snprintf(m, sizeof(m), "%d selected", p->marked);
        text_r(FONT_SEMIBOLD, 17, x + w - 22, y + 89, C_ACCENT_TXT, m);
    } else if (p->state && p->state[0] && p->n > 0) {
        char m[96];
        fit(FONT_REGULAR, 16, p->state, 190, 0, m, sizeof(m));
        text_r(FONT_REGULAR, 16, x + w - 22, y + 89, C_WARN, m);
    }
    if (!(p->empty == UI_EMPTY_NODRIVE || p->empty == UI_EMPTY_FAILED || p->empty == UI_EMPTY_NOFS)) crumbs(p, x + 22, y + 89, cw);
    fill(x + 16, y + 104, w - 32, 1, C_LINE, 255);
    // the list
    const int ly = y + LIST_DY;
    if (p->n == 0 || p->empty == UI_EMPTY_NODRIVE || p->empty == UI_EMPTY_FAILED || p->empty == UI_EMPTY_NOFS) {
        empty_state(p, x, ly, w, h - LIST_DY - 16);
        return;
    }
    clip(x + 4, ly, x + w - 4, y + h - 8);
    const int scroll = p->n > UI_LIST_ROWS;
    const float right = x + w - (scroll ? 30 : 22);
    for (int r = 0; r < UI_LIST_ROWS; r++) {
        const int i = p->top + r;
        if (i >= p->n) break;
        const UiEntry* e = &p->e[i];
        const float ry = ly + r * ROW_H;
        if (i == p->sel) {
            rrect(x + 10, ry + 2, w - 20 - (scroll ? 10 : 0), ROW_H - 4, 10, p->active ? C_SEL : C_SEL_IDLE, 255);
            if (p->active) rrect(x + 10, ry + 10, 4, ROW_H - 20, 2, C_ACCENT, 255);
        }
        float cx = x + 24;
        if (p->marked && !p->vlist) {
            icon_check(cx + 10, ry + ROW_H / 2, 10, e->marked);
            cx += 32;
        }
        if (p->vlist) icon_volume(cx, ry + 8, 26, C_FILE);
        else if (e->is_dir) icon_folder(cx, ry + 8, 26, C_FOLDER, C_FOLDER_BACK, 255);
        else icon_file(cx, ry + 7, 26, C_FILE, C_FILE_FOLD, 255);
        const float nx = cx + 38;
        char sz[32] = "";
        if (p->vlist || !e->is_dir) ui_fmt_size(sz, sizeof(sz), e->size);
        float szw = 0;
        if (sz[0]) szw = text_w(FONT_REGULAR, 17, sz), text_r(FONT_REGULAR, 17, right, ry + 27, C_TEXT2, sz);
        else chevron(right - 8, ry + ROW_H / 2, 6, C_TEXT3);
        const float maxw = right - (sz[0] ? szw + 18 : 24) - nx;
        const char* nm = p->vlist && p->vol_label ? p->vol_label[i] : e->name;
        text_fit(e->marked ? FONT_SEMIBOLD : FONT_REGULAR, 20, nx, ry + 27, maxw, 1, C_TEXT, nm);
    }
    noclip();
    if (scroll) {
        const float th = h - LIST_DY - 24, tx2 = x + w - 14;
        rrect(tx2, ly + 4, 4, th, 2, C_TRACK, 255);
        float kh = th * UI_LIST_ROWS / p->n;
        if (kh < 24) kh = 24;
        const float ky = ly + 4 + (th - kh) * p->top / (float)(p->n - UI_LIST_ROWS);
        rrect(tx2, ky, 4, kh, 2, p->active ? C_ACCENT : C_TEXT3, 255);
    }
    if (p->truncated) {
        rrect(x + w / 2 - 150, y + h - 40, 300, 28, 14, C_WARN_BG, 255);
        text_c(FONT_REGULAR, 15, x + w / 2, y + h - 21, C_WARN, "First 4096 items shown");
    }
}

static void draw_toast(const char* t, int kind) {
    char b[200];
    fit(FONT_SEMIBOLD, 18, t, 520, 0, b, sizeof(b));
    const float tw = text_w(FONT_SEMIBOLD, 18, b), w = tw + 76, h = 48, x = (UI_W - w) / 2, y = 8;
    shadow(x, y, w, h, 24);
    rrect(x, y, w, h, 24, C_TOAST, 255);
    rstroke(x, y, w, h, 24, 1, C_BORDER, 255);
    const float ix = x + 22, cy = y + h / 2;
    switch (kind) {
    case UI_TOAST_USB_IN: icon_usb(ix - 6, cy - 14, 28, C_ACCENT, C_TOAST); break;
    case UI_TOAST_USB_OUT: icon_usb(ix - 6, cy - 14, 28, C_TEXT3, C_TOAST); break;
    case UI_TOAST_OK: disc(ix + 8, cy, 11, C_ACCENT, 255), check_mark(ix + 8, cy, 11, C_ON_ACCENT); break;
    case UI_TOAST_WARN: icon_warn(ix + 8, cy, 22, C_WARN, C_TOAST); break;
    default: disc(ix + 8, cy, 11, C_TEXT3, 255), line(ix + 8, cy - 1, ix + 8, cy + 5, 2.4f, C_TOAST, 255), disc(ix + 8, cy - 5, 1.6f, C_TOAST, 255); break;
    }
    text(FONT_SEMIBOLD, 18, x + 54, y + 31, C_TEXT, b);
}

// The footer (5.3.0): fixed slots. A slot's width comes from the widest label it can show (UiButton.widest), never
// from the label shown; the font size is fixed; a hint that does not apply is dimmed in place. Nothing reflows.
#define FOOT_PX 17
#define FOOT_MARGIN 28
static int g_slot_x[UI_MAX_FOOT + 2], g_slot_w[UI_MAX_FOOT + 2], g_nslot;

static float slot_w(const UiButton* b) {
    return glyph_w(b->glyph) + 9 + text_w(FONT_REGULAR, FOOT_PX, b->widest ? b->widest : b->label);
}

static void foot_item(float x, float cy, const UiButton* b) {
    glyph(x, cy, b->glyph, b->dim);
    text(FONT_REGULAR, FOOT_PX, x + glyph_w(b->glyph) + 9, cy + FOOT_PX * 0.36f, b->dim ? C_TEXT3 : C_TEXT, b->label);
}

static void slot(float x, float w, float cy, const UiButton* b) {
    foot_item(x, cy, b);
    const int left = (int)(x + 0.5f), right = (int)(x + w + 0.5f);
    if (g_nslot < UI_MAX_FOOT + 2) g_slot_x[g_nslot] = left, g_slot_w[g_nslot] = right - left, g_nslot++;
    if (b->bit && !b->dim && g_nfhit < UI_MAX_FOOT + 2) g_fhit[g_nfhit++] = (Hit){(int)x - 10, FOOT_Y + 4, (int)w + 20, 60, b->bit};
}

static void footer(const UiMain* m) {
    fill(0, FOOT_Y, UI_W, 1, C_LINE, 255);
    const float cy = FOOT_Y + 32;
    float total = 0;
    for (int i = 0; i < m->nfoot; i++) total += slot_w(&m->foot[i]);
    for (int i = 0; i < m->nleft; i++) total += slot_w(&m->left[i]);
    const int n = m->nfoot + m->nleft;
    const float gap = n > 1 ? fmaxf(0, (UI_W - 2 * FOOT_MARGIN - total) / (n - 1)) : 0;
    g_nfhit = 0, g_nslot = 0;
    float x = FOOT_MARGIN;
    for (int i = 0; i < n; i++) {
        const UiButton* b = i < m->nleft ? &m->left[i] : &m->foot[n - 1 - i];
        const float w = slot_w(b);
        slot(x, w, cy, b);
        x += w + gap;
    }
}

int ui_footer_layout(int* x, int* w, int* px, int max) {
    for (int i = 0; i < g_nslot && i < max; i++) x[i] = g_slot_x[i], w[i] = g_slot_w[i];
    *px = FOOT_PX;
    return g_nslot;
}

void ui_draw_main(UiCanvas* c, const UiMain* m) {
    g_c = c;
    noclip();
    g_card_on = 0;
    g_nchit = 0;
    fill(0, 0, UI_W, UI_H, C_BG, 255);
    // top bar
    icon_logo(28, 16);
    float x = text(FONT_SEMIBOLD, 24, 74, 41, C_TEXT, "USB Tool");
    text(FONT_REGULAR, 16, x + 10, 41, C_TEXT3, m->version);
    if (m->usb_error || m->sha_bad) {    // (5.3.0: no badge otherwise)
        const char* t = m->usb_error ? "The drive failed. Unplug it and plug it back in."
                                     : "Hash self-test failed. Copy and move are off.";
        const float w = text_w(FONT_SEMIBOLD, 16, t) + 56;
        rrect(UI_W - 24 - w, 14, w, 36, 18, C_DANGER_BG, 255);
        icon_warn(UI_W - 24 - w + 24, 32, 20, C_DANGER, C_DANGER_BG);
        text(FONT_SEMIBOLD, 16, UI_W - 24 - w + 42, 38, C_DANGER_TXT, t);
    } else {
    }
    for (int i = 0; i < 2; i++) draw_pane(&m->pane[i], g_pane_x[i]);
    // status line
    if (m->status && m->status[0]) {
        disc(36, 630, 3, C_TEXT3, 255);
        text_fit(FONT_REGULAR, 16, 48, 636, UI_W - 80, 0, C_TEXT3, m->status);
    }
    footer(m);
    if (m->toast) draw_toast(m->toast, m->toast_kind);
}

void ui_clear(UiCanvas* c) {
    g_c = c;
    noclip();
    g_card_on = 0;
    fill(0, 0, UI_W, UI_H, C_BG, 255);
}

void ui_dim(UiCanvas* c) {
    for (int i = 0; i < UI_W * UI_H; i++) {
        const uint32_t p = c->px[i];
        c->px[i] = ((p & 0xff00ffu) * 135 >> 8 & 0xff00ffu) | ((p & 0xff00u) * 135 >> 8 & 0xff00u);
    }
}

// ---------------------------------------------------------------- cards
// A clockwise arc from 12 o'clock over frac (0..1) of the circle, width wd, round caps.
static void arc(float cx, float cy, float r, float wd, float frac, uint32_t col) {
    if (frac <= 0) return;
    if (frac > 1) frac = 1;
    const float hw = wd * 0.5f, end = frac * 6.2831853f;
    for (int j = (int)floorf(cy - r - hw - 1); j <= (int)ceilf(cy + r + hw + 1); j++)
        for (int i = (int)floorf(cx - r - hw - 1); i <= (int)ceilf(cx + r + hw + 1); i++) {
            const float dx = i + 0.5f - cx, dy = j + 0.5f - cy, d = sqrtf(dx * dx + dy * dy);
            float c = clampf(hw - fabsf(d - r) + 0.5f, 0, 1);
            if (c <= 0) continue;
            if (frac < 1) {
                float th = atan2f(dx, -dy);
                if (th < 0) th += 6.2831853f;
                c *= clampf((end - th) * r + 0.5f, 0, 1) * clampf(th * r + 0.5f, 0, 1);
            }
            if (c > 0) put(i, j, col, (int)(c * 255 + 0.5f));
        }
    if (frac < 1) {    // round caps
        disc(cx, cy - r, hw, col, 255);
        disc(cx + r * sinf(end), cy - r * cosf(end), hw, col, 255);
    }
}

static float g_last_ring = -1;

// A card button. The primary button of a hold card (5.3.0) is an outlined pill; a ring around its key glyph shows how
// far the hold has got (ring 0..1), cue = the hold completed (filled pill, check on the glyph).
static float card_button(float right, float y, const UiButton* b, int primary, uint32_t pcol, int measure, const UiCard* k) {
    const float gw = glyph_w(b->glyph), lw = text_w(FONT_SEMIBOLD, 19, b->label), w = 18 + gw + 10 + lw + 22, x = right - w;
    const int bare = b->glyph == UI_G_NONE;    // 5.4.0: a dialog button that is not highlighted and is not B: no glyph
    if (!measure) {
        const int hold = primary && k && k->hold;
        const uint32_t solid = pcol == C_DANGER ? C_DANGER_FILL : C_ACCENT_FILL;
        if (hold && !k->cue) {
            rrect(x, y, w, 48, 24, pcol == C_DANGER ? C_DANGER_BG : C_SEL, 255);
            rstroke(x, y, w, 48, 24, 2, pcol, 255);
            ring(x + 30, y + 24, 19.5f, 1.5f, C_OUTLINE, 255);
            glyph(x + 16, y + 24, b->glyph, 0);
            arc(x + 30, y + 24, 18.5f, 3.2f, k->ring, pcol);
        } else if (hold) {
            rrect(x, y, w, 48, 24, solid, 255);
            disc(x + 30, y + 24, 16, C_ON_ACCENT, 255);
            check_mark(x + 30, y + 24, 12, solid);
            ring(x + 30, y + 24, 19.5f, 3.2f, C_ON_ACCENT, 255);
        } else {
            if (primary) rrect(x, y, w, 48, 24, solid, 255);
            else rstroke(x, y, w, 48, 24, 2, C_OUTLINE, 255);
            if (!bare) glyph(x + 16, y + 24, b->glyph, 0);
        }
        text(FONT_SEMIBOLD, 19, bare ? x + (w - lw) / 2 : x + 18 + gw + 10, y + 31,
             primary && !(hold && !k->cue) ? C_ON_ACCENT : C_TEXT, b->label);
        if (g_nchit < 4) g_chit[g_nchit++] = (Hit){(int)x, (int)y, (int)w, 48, b->bit};
    }
    return w;
}

float ui_last_card_ring(void) { return g_last_ring; }

static int g_last_prog = -1;
int ui_last_progress_state(void) { return g_last_prog; }

static void card_icon(float cx, float cy, int kind) {
    const uint32_t col = kind == UI_CARD_DELETE || kind == UI_CARD_ERROR ? C_DANGER_FILL : kind == UI_CARD_INFO || kind == UI_CARD_BUSY ? C_TRACK : C_ACCENT_FILL;
    disc(cx, cy, 24, col, 255);
    switch (kind) {
    case UI_CARD_COPY: icon_copy(cx + 1, cy + 1, 26, C_ON_ACCENT, col); break;
    case UI_CARD_MOVE: arrow_right(cx - 11, cy, 22, 3.4f, C_ON_ACCENT); break;
    case UI_CARD_DELETE: icon_trash(cx, cy + 1, 26, C_ON_ACCENT); break;
    case UI_CARD_ERROR:
        line(cx, cy - 10, cx, cy + 3, 4, C_ON_ACCENT, 255);
        disc(cx, cy + 10, 2.6f, C_ON_ACCENT, 255);
        break;
    case UI_CARD_BUSY: ring(cx, cy, 11, 3, C_ACCENT, 255); break;
    default:
        line(cx, cy - 2, cx, cy + 10, 4, C_ACCENT_TXT, 255);
        disc(cx, cy - 10, 2.6f, C_ACCENT_TXT, 255);
        break;
    }
}

static void card_box(float x, float y, float w, float h) {
    shadow(x, y, w, h, 22);
    rrect(x, y, w, h, 22, C_CARD, 255);
    rstroke(x, y, w, h, 22, 1, C_BORDER, 255);
    g_card_on = 1;
    g_card_x = (int)x, g_card_y = (int)y, g_card_w = (int)w, g_card_h = (int)h;
    g_nchit = 0;
}

void ui_draw_card(UiCanvas* c, const UiCard* k) {
    g_c = c;
    noclip();
    const float w = 780, pad = 32, x = (UI_W - w) / 2, tw = w - 2 * pad - 64, bw = w - 2 * pad;
    static char tl[2][256], bl[16][256], cl[4][256];
    const int nt = wrap(FONT_SEMIBOLD, 25, k->title, tw, tl, 2);
    int nb = 0, nbl[UI_CARD_LINES];
    for (int i = 0; i < k->nline && i < UI_CARD_LINES; i++) {
        nbl[i] = wrap(FONT_REGULAR, 19, k->line[i] ? k->line[i] : "", bw, bl + nb, 16 - nb > 3 ? 3 : 16 - nb);
        nb += nbl[i];
    }
    const int nc = k->callout ? wrap(FONT_REGULAR, 18, k->callout, bw - 64, cl, 4) : 0;
    const float th = nt * 34 > 48 ? nt * 34 : 48;
    float h = pad + th + 18 + nb * 29 + (k->nline > 1 ? (k->nline - 1) * 6 : 0) + (nc ? 16 + nc * 26 + 28 : 0) + 30 + 48 + pad;
    const float y = (UI_H - h) / 2;
    card_box(x, y, w, h);
    card_icon(x + pad + 24, y + pad + 24, k->kind);
    float ty = y + pad + (nt == 1 ? 33 : 22);
    for (int i = 0; i < nt; i++) text(FONT_SEMIBOLD, 25, x + pad + 64, ty + i * 34, C_TEXT, tl[i]);
    float by = y + pad + th + 18 + 20;
    int li = 0;
    for (int i = 0; i < k->nline && i < UI_CARD_LINES; i++) {
        for (int j = 0; j < nbl[i]; j++, li++) text(FONT_REGULAR, 19, x + pad, by + (j)*29, i == 0 ? C_TEXT : C_TEXT2, bl[li]);
        by += nbl[i] * 29 + 6;
    }
    if (nc) {
        const float cy0 = by + 4, chh = nc * 26 + 28;
        rrect(x + pad, cy0, bw, chh, 14, C_WARN_BG, 255);
        icon_warn(x + pad + 26, cy0 + chh / 2, 24, C_WARN, C_WARN_BG);
        for (int i = 0; i < nc; i++) text(FONT_REGULAR, 18, x + pad + 52, cy0 + 33 + i * 26, C_WARN, cl[i]);
        by = cy0 + chh + 12;
    }
    const float bty = y + h - pad - 48;
    float right = x + w - pad;
    const uint32_t pcol = k->kind == UI_CARD_DELETE ? C_DANGER : C_ACCENT;
    // 5.4.0: the highlighted button is filled and shows A (A presses it); B's button shows B (B always backs out); the
    // others show no glyph. The ring of a hold card is on btn[0], only while it is highlighted.
    const int fo = k->focus >= 0 && k->focus < k->nbtn ? k->focus : 0;
    for (int i = 0; i < k->nbtn; i++) {
        UiButton b = k->btn[i];
        b.glyph = i == fo ? UI_G_A : b.glyph == UI_G_B ? UI_G_B : UI_G_NONE;
        UiCard kk = *k;
        kk.hold = k->hold && i == 0;
        right -= card_button(right, bty, &b, i == fo, i == 0 ? pcol : C_ACCENT, 0, &kk) + 12;
    }
    g_last_ring = k->hold && fo == 0 ? (k->cue ? 1.0f : k->ring) : -1;
    if (k->hint && !(k->hold && fo != 0)) text_fit(FONT_REGULAR, 16, x + pad, bty + 30, right - x - pad - 8, 0, C_TEXT3, k->hint);
}

static void bar(float x, float y, float w, float h, double f, uint32_t col) {
    rrect(x, y, w, h, h / 2, C_TRACK, 255);
    if (f > 1) f = 1;
    if (f > 0) {
        float fw = (float)(w * f);
        if (fw < h) fw = h;
        rrect(x, y, fw, h, h / 2, col, 255);
    }
}

void ui_fmt_dur(char* out, size_t n, double s) {
    if (s < 0) s = 0;
    if (s < 10) snprintf(out, n, "%.1f s", s);
    else if (s < 60) snprintf(out, n, "%d s", (int)(s + 0.5));
    else if (s < 3600) snprintf(out, n, "%d min %d s", (int)(s + 0.5) / 60, (int)(s + 0.5) % 60);
    else snprintf(out, n, "%d h %d min", (int)(s / 3600), (int)(s / 60) % 60);
}

static void fmt_time(char* out, size_t n, double s) {
    if (s < 0) snprintf(out, n, "estimating" ELL);
    else if (s < 10) snprintf(out, n, "a few seconds left");
    else if (s < 60) snprintf(out, n, "about %d s left", ((int)s + 4) / 5 * 5);
    else if (s < 3600) snprintf(out, n, "about %d min left", (int)(s / 60 + 0.5));
    else snprintf(out, n, "about %d h %d min left", (int)(s / 3600), (int)(s / 60) % 60);
}

// A spinner: eight dots, the brightest at step `phase` (0..7).
static void spinner(float cx, float cy, int phase, uint32_t col) {
    static const float d[8][2] = {{0, -1}, {0.7071f, -0.7071f}, {1, 0}, {0.7071f, 0.7071f},
                                  {0, 1}, {-0.7071f, 0.7071f}, {-1, 0}, {-0.7071f, -0.7071f}};
    for (int i = 0; i < 8; i++) disc(cx + 8 * d[i][0], cy + 8 * d[i][1], 2.2f, col, 255 - ((phase - i + 8) % 8) * 28);
}

void ui_draw_progress(UiCanvas* c, const UiProgress* p) {
    g_c = c;
    noclip();
    const float w = 780, pad = 32, h = 384, x = (UI_W - w) / 2, y = (UI_H - h) / 2, iw = w - 2 * pad;
    const int st = p->cancelling;    // 5.3.0: Stop registered: everything greys out at once, the button spins
    g_last_prog = st ? 1 : p->verifying ? 2 : 0;
    const uint32_t t1 = st ? C_TEXT2 : C_TEXT, t2 = st ? C_TEXT3 : C_TEXT2;
    card_box(x, y, w, h);
    card_icon(x + pad + 24, y + pad + 24, st ? UI_CARD_BUSY : p->move ? UI_CARD_MOVE : UI_CARD_COPY);
    char t[200], a[32], b[32], r[96];
    if (st) snprintf(t, sizeof(t), "Stopping" ELL);
    else snprintf(t, sizeof(t), "%s to %s", p->move ? "Moving" : "Copying", p->dest);
    snprintf(r, sizeof(r), "%llu of %llu", (unsigned long long)(p->files_done + 1 > p->files_total ? p->files_total : p->files_done + 1),
             (unsigned long long)p->files_total);
    const float rw = text_w(FONT_REGULAR, 18, r);
    text_r(FONT_REGULAR, 18, x + w - pad, y + pad + 31, t2, r);
    text_fit(FONT_SEMIBOLD, 25, x + pad + 64, y + pad + 33, iw - 64 - rw - 16, 0, C_TEXT, t);
    float yy = y + pad + 48 + 36;
    text_fit(FONT_SEMIBOLD, 20, x + pad, yy, iw, 1, t1, p->file && p->file[0] ? p->file : " ");
    yy += 34;
    ui_fmt_size(a, sizeof(a), p->file_done);
    ui_fmt_size(b, sizeof(b), p->file_size);
    snprintf(r, sizeof(r), "%s / %s", a, b);
    text(FONT_REGULAR, 17, x + pad, yy, t2, p->verifying ? "Verifying" : "Writing");
    text_r(FONT_REGULAR, 17, x + w - pad, yy, t2, r);
    bar(x + pad, yy + 10, iw, 10, p->file_size ? (double)p->file_done / (double)p->file_size : 1,
        st ? C_MUTED_BAR : p->verifying ? C_VERIFY : C_ACCENT);
    yy += 52;
    const int pct = p->total ? (int)(p->done * 100 / p->total) : 100;
    ui_fmt_size(a, sizeof(a), p->done);
    ui_fmt_size(b, sizeof(b), p->total);
    snprintf(r, sizeof(r), "%d%%  \xc2\xb7  %s / %s", pct, a, b);
    text(FONT_REGULAR, 17, x + pad, yy, t2, "Total");
    text_r(FONT_REGULAR, 17, x + w - pad, yy, t2, r);
    bar(x + pad, yy + 10, iw, 10, p->total ? (double)p->done / (double)p->total : 1, st ? C_MUTED_BAR : C_ACCENT);
    yy += 54;
    char cr[24] = "", vr[24] = "";
    if (p->copy_rate > 0) ui_fmt_size(cr, sizeof(cr), (uint64_t)p->copy_rate);
    if (p->verify_rate > 0) ui_fmt_size(vr, sizeof(vr), (uint64_t)p->verify_rate);
    if (cr[0] && vr[0]) snprintf(r, sizeof(r), "%s/s, verify %s/s", cr, vr);
    else if (cr[0]) snprintf(r, sizeof(r), "%s/s", cr);
    else r[0] = 0;
    text(FONT_REGULAR, 17, x + pad, yy, C_TEXT3, r);
    if (!st) {
        fmt_time(t, sizeof(t), p->eta_s);
        text_r(FONT_REGULAR, 17, x + w - pad, yy, C_TEXT2, t);
    }
    const float bty = y + h - pad - 48;
    if (st) {    // the Stop button, disabled: a spinner and "Stopping…"
        const float lw = text_w(FONT_SEMIBOLD, 19, "Stopping" ELL), bw = 18 + 28 + 10 + lw + 22, bx = x + w - pad - bw;
        rstroke(bx, bty, bw, 48, 24, 2, C_BORDER, 255);
        spinner(bx + 30, bty + 24, p->spin & 7, C_TEXT2);
        text(FONT_SEMIBOLD, 19, bx + 18 + 28 + 10, bty + 31, C_TEXT3, "Stopping" ELL);
    } else {
        const UiButton cb = {p->cancel_bit, "Stop", UI_G_B, NULL, 0};
        const float stop_width = card_button(x + w - pad, bty, &cb, 0, C_ACCENT, 0, NULL);
        if (p->skip_bit && p->skip_pending) {
            text(FONT_SEMIBOLD, 17, x + pad, bty + 31, C_WARN, "Skip requested for this file");
        } else if (p->skip_bit) {
            const UiButton skip = {p->skip_bit, "Hold to skip check", UI_G_Y, NULL, 0};
            const UiCard hold = {.hold = 1, .ring = p->skip_ring};
            card_button(x + w - pad - stop_width - 12, bty, &skip, 1, C_ACCENT, 0, &hold);
        }
    }
}

// ---------------------------------------------------------------- output + hit tests
void ui_to_rgb565(const UiCanvas* c, void* dst, size_t stride) {
    for (int y = 0; y < UI_H; y++) {
        uint16_t* d = (uint16_t*)((uint8_t*)dst + (size_t)y * stride);
        const uint32_t* s = &c->px[y * UI_W];
        for (int x = 0; x < UI_W; x++) {
            const uint32_t p = s[x];
            d[x] = (uint16_t)((p >> 8 & 0xf800) | (p >> 5 & 0x07e0) | (p >> 3 & 0x001f));
        }
    }
}

static int in(const Hit* h, int x, int y) { return x >= h->x && y >= h->y && x < h->x + h->w && y < h->y + h->h; }

uint64_t ui_hit_footer(int x, int y) {
    if (g_card_on) return 0;
    for (int i = 0; i < g_nfhit; i++)
        if (in(&g_fhit[i], x, y)) return g_fhit[i].bit;
    return 0;
}

uint64_t ui_hit_card(int x, int y) {
    if (!g_card_on) return UINT64_MAX;
    for (int i = 0; i < g_nchit; i++)
        if (in(&g_chit[i], x, y)) return g_chit[i].bit;
    if (x >= g_card_x && y >= g_card_y && x < g_card_x + g_card_w && y < g_card_y + g_card_h) return 0;
    return UINT64_MAX;
}

int ui_hit_pane(int x, int y, int* row) {
    *row = -1;
    if (g_card_on) return -1;
    for (int i = 0; i < 2; i++) {
        if (x < g_pane_x[i] || x >= g_pane_x[i] + PANE_W || y < PANE_Y || y >= PANE_Y + PANE_H) continue;
        const int ly = PANE_Y + LIST_DY;
        if (y >= ly && y < ly + UI_LIST_ROWS * ROW_H) *row = (y - ly) / ROW_H;
        return i;
    }
    return -1;
}

int ui_init(void) {
    g_font_ok = font_init() == 0;
    return g_font_ok ? 0 : -1;
}
