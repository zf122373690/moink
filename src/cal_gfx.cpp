// 共享 2bpp 绘图原语——画布（render/canvas.ts 的 2bpp 版本）、
// Adafruit-GFX 原语、文字和电池。见 cal_gfx.h。
#include "cal_gfx.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace {

// ── 画布状态（render/canvas.ts 的 2bpp 版本）─────────────────────────
const CalTarget *T;
int bandY0, bandY1;  // the frame rows the target buffer holds (the panel's own rows)
int LW, LH;          // the upright size the layout is drawn at
int cx0, cy0, cx1, cy1;  // the part of the upright picture that lands in the band

}  // namespace

void calGfxBegin(const CalTarget &t, int bandY0_, int bandY1_, int LW_, int LH_,
                 int cx0_, int cy0_, int cx1_, int cy1_) {
    T = &t;
    bandY0 = bandY0_;
    bandY1 = bandY1_;
    LW = LW_;
    LH = LH_;
    cx0 = cx0_;
    cy0 = cy0_;
    cx1 = cx1_;
    cy1 = cy1_;
}

int jsRound(double v) { return (int)floor(v + 0.5); }  // Math.round
const double JS_PI = 3.141592653589793;                // Math.PI

// (x, y) 竖屏坐标 -> 屏幕自身像素（对应 server/src/render/orient.ts 的 toNative）
void set(int x, int y, int ink) {
    if (x < cx0 || y < cy0 || x >= cx1 || y >= cy1) return;
    switch (T->rot) {
        case 1: { int t = x; x = T->width - 1 - y; y = t; break; }
        case 2: x = T->width - 1 - x; y = T->height - 1 - y; break;
        case 3: { int t = x; x = y; y = T->height - 1 - t; break; }
        default: break;
    }
    if (y < bandY0 || y >= bandY1) return;
    int i = (y - bandY0) * T->width + x;
    if (T->bpp == 1) {
        uint8_t &b = T->buf[i >> 3], m = (uint8_t)(0x80 >> (i & 7));
        b = T->codes[ink] ? (uint8_t)(b | m) : (uint8_t)(b & ~m);
        return;
    }
    int shift = 6 - 2 * (i & 3);
    uint8_t &b = T->buf[i >> 2];
    b = (uint8_t)((b & ~(3 << shift)) | (T->codes[ink] << shift));
}

// [x0, x1) x [y0, y1)
void rect(int x0, int y0, int x1, int y1, int ink) {
    if (x0 < cx0) x0 = cx0;
    if (y0 < cy0) y0 = cy0;
    if (x1 > cx1) x1 = cx1;
    if (y1 > cy1) y1 = cy1;
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++) set(x, y, ink);
}

void frameRect(int x0, int y0, int x1, int y1, int ink) {
    rect(x0, y0, x1, y0 + 1, ink);
    rect(x0, y1 - 1, x1, y1, ink);
    rect(x0, y0, x0 + 1, y1, ink);
    rect(x1 - 1, y0, x1, y1, ink);
}

// ── Adafruit-GFX 原语（render/gfx.ts）────────────────────────────────

void vline(int x, int y, int h, int ink) {
    if (h <= 0) return;
    rect(x, y, x + 1, y + h, ink);
}

void fillCircleHelper(int x0, int y0, int r, int corners, int delta, int ink) {
    int f = 1 - r, ddFx = 1, ddFy = -2 * r, x = 0, y = r, px = x, py = y;
    delta++;
    while (x < y) {
        if (f >= 0) { y--; ddFy += 2; f += ddFy; }
        x++;
        ddFx += 2;
        f += ddFx;
        if (x < y + 1) {
            if (corners & 1) vline(x0 + x, y0 - y, 2 * y + delta, ink);
            if (corners & 2) vline(x0 - x, y0 - y, 2 * y + delta, ink);
        }
        if (y != py) {
            if (corners & 1) vline(x0 + py, y0 - px, 2 * px + delta, ink);
            if (corners & 2) vline(x0 - py, y0 - px, 2 * px + delta, ink);
            py = y;
        }
        px = x;
    }
}

void fillCircle(int x0, int y0, int r, int ink) {
    vline(x0, y0 - r, 2 * r + 1, ink);
    fillCircleHelper(x0, y0, r, 3, 0, ink);
}

void drawCircle(int x0, int y0, int r, int ink) {
    int f = 1 - r, ddFx = 1, ddFy = -2 * r, x = 0, y = r;
    set(x0, y0 + r, ink); set(x0, y0 - r, ink); set(x0 + r, y0, ink); set(x0 - r, y0, ink);
    while (x < y) {
        if (f >= 0) { y--; ddFy += 2; f += ddFy; }
        x++;
        ddFx += 2;
        f += ddFx;
        set(x0 + x, y0 + y, ink); set(x0 - x, y0 + y, ink); set(x0 + x, y0 - y, ink); set(x0 - x, y0 - y, ink);
        set(x0 + y, y0 + x, ink); set(x0 - y, y0 + x, ink); set(x0 + y, y0 - x, ink); set(x0 - y, y0 - x, ink);
    }
}

void fillRoundRect(int x, int y, int w, int h, int r, int ink) {
    int maxRadius = (w < h ? w : h) / 2;
    if (r > maxRadius) r = maxRadius;
    rect(x + r, y, x + w - r, y + h, ink);
    fillCircleHelper(x + w - r - 1, y + r, r, 1, h - 2 * r - 1, ink);
    fillCircleHelper(x + r, y + r, r, 2, h - 2 * r - 1, ink);
}

void dottedLine(int x0, int y0, int x1, int y1, int ink, int dot, int space) {
    bool steep = abs(y1 - y0) > abs(x1 - x0);
    int t;
    if (steep) { t = x0; x0 = y0; y0 = t; t = x1; x1 = y1; y1 = t; }
    if (x0 > x1) { t = x0; x0 = x1; x1 = t; t = y0; y0 = y1; y1 = t; }
    int dx = x1 - x0, dy = abs(y1 - y0), err = dx / 2, ystep = y0 < y1 ? 1 : -1, len = 0;
    bool draw = true;
    for (; x0 <= x1; x0++) {
        if (draw) {
            if (steep) set(y0, x0, ink); else set(x0, y0, ink);
            if (++len >= dot) { len = 0; draw = false; }
        } else if (++len >= space) {
            len = 0;
            draw = true;
        }
        err -= dy;
        if (err < 0) { y0 += ystep; err += dx; }
    }
}

// ── 文字（render/reftext.ts）──────────────────────────────────────────────

// 取 UTF-8 字符串的下一个码点；推进 *s。
uint32_t nextCp(const char **s) {
    const uint8_t *p = (const uint8_t *)*s;
    uint32_t c = *p++;
    if (c >= 0xF0) { c = ((c & 7) << 18) | ((p[0] & 63) << 12) | ((p[1] & 63) << 6) | (p[2] & 63); p += 3; }
    else if (c >= 0xE0) { c = ((c & 15) << 12) | ((p[0] & 63) << 6) | (p[1] & 63); p += 2; }
    else if (c >= 0xC0) { c = ((c & 31) << 6) | (p[0] & 63); p += 1; }
    *s = (const char *)p;
    return c;
}

const CalGlyph *glyph(const CalFont &f, uint32_t cp) {
    int lo = 0, hi = f.count - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (f.glyphs[mid].cp == cp) return &f.glyphs[mid];
        if (f.glyphs[mid].cp < cp) lo = mid + 1; else hi = mid - 1;
    }
    return nullptr;
}

bool glyphBit(const CalFont &f, const CalGlyph *g, int r, int c) {
    return f.bits[g->off + r * ((g->w + 7) / 8) + c / 8] & (0x80 >> (c % 8));
}

int height(const CalFont &f) { return f.ascent - f.descent; }

// GFX_getUTF8Width：会推进，但最后一个字形按真实墨迹宽 + x 偏移计算
int width(const CalFont &f, const char *s) {
    int w = 0;
    const CalGlyph *last = nullptr;
    while (*s) {
        last = glyph(f, nextCp(&s));
        w += last ? last->adv : 0;
    }
    if (last && last->w != 0) w = w - last->adv + last->w + last->xo;
    return w;
}

InkBox inkBounds(const CalFont &f, const char *s, int x, int baseline) {
    InkBox b = {0, 0, 0, 0, false};
    while (*s) {
        const CalGlyph *g = glyph(f, nextCp(&s));
        if (!g) continue;
        int top = baseline - g->yo - g->h, first = -1, lastCol = -1;
        for (int r = 0; r < g->h; r++) {
            bool any = false;
            for (int c = 0; c < g->w; c++)
                if (glyphBit(f, g, r, c)) {
                    any = true;
                    if (first < 0 || c < first) first = c;
                    if (c > lastCol) lastCol = c;
                }
            if (!any) continue;
            int y = top + r;
            if (!b.ok) { b.ok = true; b.x0 = 1 << 30; b.x1 = -(1 << 30); b.y0 = b.y1 = y; }
            else { if (y < b.y0) b.y0 = y; if (y > b.y1) b.y1 = y; }
        }
        if (first >= 0) {
            if (x + g->xo + first < b.x0) b.x0 = x + g->xo + first;
            if (x + g->xo + lastCol > b.x1) b.x1 = x + g->xo + lastCol;
        }
        x += g->adv;
    }
    return b;
}

int print(const CalFont &f, const char *s, int x, int baseline, int ink) {
    while (*s) {
        const CalGlyph *g = glyph(f, nextCp(&s));
        if (!g) continue;
        int top = baseline - g->yo - g->h;
        if (top + g->h <= cy0 || top >= cy1 || x + g->xo + g->w <= cx0 || x + g->xo >= cx1) { x += g->adv; continue; }  // (outside this band)
        for (int r = 0; r < g->h; r++)
            for (int c = 0; c < g->w; c++)
                if (glyphBit(f, g, r, c)) set(x + g->xo + c, top + r, ink);
        x += g->adv;
    }
    return x;
}

int centeredX(const CalFont &f, const char *s, double cx) {
    InkBox b = inkBounds(f, s, 0, 0);
    return b.ok ? jsRound(cx - (b.x0 + b.x1) / 2.0) : jsRound(cx);
}

void centeredAt(const CalFont &f, const char *s, double cx, double cy, int *x, int *baseline) {
    InkBox b = inkBounds(f, s, 0, 0);
    if (!b.ok) { *x = (int)cx; *baseline = (int)cy; return; }
    *x = jsRound(cx - (b.x0 + b.x1) / 2.0);
    *baseline = jsRound(cy - (b.y0 + b.y1) / 2.0);
}

// ── 电池（reftext.ts drawBattery、data/calendar.ts batteryLevel）─────────

int batteryLevel(int mv) {
    static const int C[][2] = {{3300, 0}, {3610, 5}, {3690, 10}, {3730, 20}, {3770, 30}, {3800, 40},
                               {3840, 50}, {3870, 60}, {3950, 70}, {4020, 80}, {4110, 90}, {4200, 100}};
    if (mv <= C[0][0]) return 0;
    for (int i = 1; i < 12; i++)
        if (mv <= C[i][0])
            return jsRound(C[i - 1][1] + (double)(mv - C[i - 1][0]) * (C[i][1] - C[i - 1][1]) / (C[i][0] - C[i - 1][0]));
    return 100;
}

void drawBattery(int x, int y, float volts) {
    int mv = jsRound(volts * 1000.0);
    int iw = 20, bx = x - iw, level = batteryLevel(mv);
    char s[16];
    snprintf(s, sizeof s, "%d.%dV", mv / 1000, (mv % 1000) / 100);
    print(CAL_wqy9, s, bx - width(CAL_wqy9, "3.2V") - 2, y + 9, CAL_BLACK);
    rect(bx, y, bx + iw, y + 10, CAL_WHITE);
    frameRect(bx, y, bx + iw, y + 10, CAL_BLACK);
    rect(bx + iw, y + 4, bx + iw + 2, y + 6, CAL_BLACK);
    rect(bx + 2, y + 2, bx + 2 + (16 * level) / 100, y + 8, CAL_BLACK);
}
