// 离线界面共享的 2bpp 绘图原语：竖屏→屏像素映射（set）、GFX 形状、
// 位图文字和电池。本地/联网显示模式与日历共用同一套字体和画布。
#pragma once
#include <stdint.h>
#include "calendar_render.h"  // CalTarget, CalInk, CalHolidayFn
#include "calendar_data.h"    // CalFont, CalGlyph

struct InkBox { int x0, x1, y0, y1; bool ok; };

// 设置要绘制的帧和缓冲当前持有的带。每条带绘制前调用一次：
// t 是目标（width/height 为屏自身的），bandY0..bandY1 是缓冲持有的帧行，
// LW/LH 是布局所用的竖屏尺寸，cx0/cy0/cx1/cy1 是落在此带的竖屏方框。
void calGfxBegin(const CalTarget &t, int bandY0, int bandY1, int LW, int LH,
                 int cx0, int cy0, int cx1, int cy1);

int jsRound(double v);          // Math.round
extern const double JS_PI;      // Math.PI

// (x, y) 竖屏坐标 -> 屏自身像素（render/orient.ts）
void set(int x, int y, int ink);

// [x0, x1) x [y0, y1)
void rect(int x0, int y0, int x1, int y1, int ink);
void frameRect(int x0, int y0, int x1, int y1, int ink);
void vline(int x, int y, int h, int ink);
void fillCircle(int x0, int y0, int r, int ink);
void drawCircle(int x0, int y0, int r, int ink);
void fillRoundRect(int x, int y, int w, int h, int r, int ink);
void dottedLine(int x0, int y0, int x1, int y1, int ink, int dot, int space);

// ── 文字（render/reftext.ts）────────────────────────────────

// 取 UTF-8 字符串的下一个码点；推进 *s。
uint32_t nextCp(const char **s);
const CalGlyph *glyph(const CalFont &f, uint32_t cp);
bool glyphBit(const CalFont &f, const CalGlyph *g, int r, int c);
int height(const CalFont &f);
int width(const CalFont &f, const char *s);
InkBox inkBounds(const CalFont &f, const char *s, int x, int baseline);
// 以 `baseline` 为文字基线绘制；返回新的 x。
int print(const CalFont &f, const char *s, int x, int baseline, int ink);
int centeredX(const CalFont &f, const char *s, double cx);
void centeredAt(const CalFont &f, const char *s, double cx, double cy, int *x, int *baseline);

// ── 电池（reftext.ts drawBattery、data/calendar.ts batteryLevel）─────────
int batteryLevel(int mv);
void drawBattery(int x, int y, float volts);
