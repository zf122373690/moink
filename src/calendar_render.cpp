// 离线月历渲染实现：逐日布局（网格/周起始/节气与节假日标记）。
// 绘图原语在 cal_gfx.cpp，日期/农历辅助在 cal_lunar.cpp
// （两者都被本地/联网显示模式共用）。
#include "calendar_render.h"
#include "calendar_data.h"
#include "cal_gfx.h"
#include "cal_lunar.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

// 日历自己对共享农历表（data/calendar.ts）使用的简称。
#define WEEKDAY CAL_WEEKDAY
#define LUNAR_MONTH CAL_LUNAR_MONTH
#define LUNAR_DATE CAL_LUNAR_DATE
#define GAN CAL_GAN
#define ZHI CAL_ZHI
#define ZODIAC CAL_ZODIAC

namespace {

// ── 日历数据（data/calendar.ts）───────────────────────────────────────

// （在 cal_lunar.cpp 中维护）

CalHolidayFn holidayFn = calBundledHoliday;

}  // namespace

int calBundledHoliday(int year, int month, int day) {
    if (year < CAL_FIRST_YEAR || year > CAL_LAST_YEAR || !(CAL_HOLIDAY_YEARS >> (year - CAL_FIRST_YEAR) & 1)) return -1;
    long k = calDayNumber(year, month, day) - CAL_EPOCH_DAY;
    for (int i = 0; i < CAL_HOLIDAY_COUNT; i++)
        if ((CAL_HOLIDAYS[i] & 0x7FFF) == k) return CAL_HOLIDAYS[i] & 0x8000 ? 2 : 1;
    return 0;
}

void calSetHolidayFn(CalHolidayFn fn) { holidayFn = fn ? fn : calBundledHoliday; }
int calFirstYear() { return CAL_FIRST_YEAR; }
int calLastYear() { return CAL_LAST_YEAR; }

// ── 日历（weekStart 0）───────────

void calendarRender(const CalTarget &t, int year, int month, int today, float batteryV) {
    int bandY0 = t.rows ? t.y0 : 0;
    int bandY1 = t.rows && t.y0 + t.rows < t.height ? t.y0 + t.rows : t.height;
    const uint8_t white = t.codes[CAL_WHITE];
    const size_t px = (size_t)t.width * (bandY1 - bandY0);
    if (t.bpp == 1) memset(t.buf, white ? 0xFF : 0x00, px / 8);
    else memset(t.buf, (white << 6) | (white << 4) | (white << 2) | white, px / 4);

    const int LW = t.rot & 1 ? t.height : t.width;
    const int LH = t.rot & 1 ? t.width : t.height;
    // 屏幕当前条带行区域，对应竖屏画面里的一个方框（见 set）
    int cx0 = 0, cy0 = 0, cx1 = LW, cy1 = LH;
    switch (t.rot) {
        case 0: cy0 = bandY0; cy1 = bandY1; break;
        case 1: cx0 = bandY0; cx1 = bandY1; break;                      // panel y = upright x
        case 2: cy0 = t.height - bandY1; cy1 = t.height - bandY0; break;  // panel y = H-1 - upright y
        case 3: cx0 = t.height - bandY1; cx1 = t.height - bandY0; break; // panel y = H-1 - upright x
    }
    calGfxBegin(t, bandY0, bandY1, LW, LH, cx0, cy0, cx1, cy1);
    const int W = LW, H = LH;
    const bool large = (W < H ? W : H) >= 400;  // the short side (isLarge), so upright too
    // 竖屏 4.2"：休 / 班在圆圈顶部，格子内容略靠下
    const bool tall = H > W && !large;
    const int weekStart = 0;
    const LunarDay todayLunar = calLunarOf(year, month, today);
    char s[64];

    // ── DrawDateHeader(gfx, 24, large ? 38 : 28) ──
    {
        const int x = 26, y = large ? 38 : 28;
        snprintf(s, sizeof s, "%d", year);
        int tx = print(CAL_helvB18, s, x, y - 2, CAL_RED);
        tx = print(CAL_wqy12, "年", tx, y - 2, CAL_BLACK);
        snprintf(s, sizeof s, "%d", month);
        tx = print(CAL_helvB18, s, tx, y - 2, CAL_RED);
        tx = print(CAL_wqy12, "月", tx, y - 2, CAL_BLACK);

        int lx = tx;
        if (todayLunar.leap) lx = print(CAL_wqy9, " ", lx, y, CAL_BLACK);
        snprintf(s, sizeof s, "%s%s%s", todayLunar.leap ? "闰" : " ", LUNAR_MONTH[todayLunar.month], LUNAR_DATE[todayLunar.day]);
        lx = print(CAL_wqy9, s, lx, y, CAL_BLACK);
        snprintf(s, sizeof s, " [%d周]", calIsoWeek(year, month, today));
        print(CAL_wqy9, s, lx, y, CAL_RED);

        int gi = ((todayLunar.year - 4) % 60 + 60) % 60;
        snprintf(s, sizeof s, " %s%s年", GAN[gi % 10], ZHI[gi % 12]);
        int gx = print(CAL_wqy9, s, tx, y - 14, CAL_BLACK);
        snprintf(s, sizeof s, " [%s]", ZODIAC[gi % 12]);
        print(CAL_wqy9, s, gx, y - 14, CAL_RED);

        if (batteryV > 0) drawBattery(W - 32, large ? 16 : 6, batteryV);   // clear of the rounded corner
    }

    // ── DrawWeekHeader(gfx, 10, large ? 44 : 32) ──
    {
        const int x = 10, y = large ? 44 : 32;
        const CalFont &font = large ? CAL_wqy12 : CAL_wqy9;
        const int w = (W - 2 * x) / 7, h = large ? 32 : 24, r = (W - 2 * x) % 7, radius = h / 2;
        for (int i = 0; i < 7; i++) {
            int day = (weekStart + i) % 7;
            int bg = day == 0 || day == 6 ? CAL_RED : CAL_BLACK;
            int cellX = x + i * w, cellW = i == 6 ? w + r : w;
            if (i == 0) {
                rect(cellX + radius, y, cellX + cellW, y + h, bg);
                fillCircle(cellX + radius, y + radius, radius - 1, bg);
            } else if (i == 6) {
                rect(cellX, y, cellX + cellW - radius, y + h, bg);
                fillRoundRect(cellX, y, cellW, h, radius, bg);
            } else {
                rect(cellX, y, cellX + cellW, y + h, bg);
            }
            double cx = x + i * w + w / 2.0, cy = y + h / 2.0;
            int px, pb;
            centeredAt(font, WEEKDAY[day], cx, cy, &px, &pb);
            print(font, WEEKDAY[day], px, pb, CAL_WHITE);
        }
        for (int i = 1; i < 7; i++) rect(x + i * w, y, x + i * w + 1, y + h, CAL_WHITE);
    }

    // ── DrawMonthDays(gfx, 10, large ? 84 : 64) ──
    {
        const int x = 10, y = large ? 84 : 64;
        const int firstDayWeek = calWeekdayOf(year, month, 1);
        const int adjustedFirstDay = (firstDayWeek - weekStart + 7) % 7;
        const int monthMaxDays = calDaysInMonth(year, month);
        const int rows = 1 + (monthMaxDays - (7 - adjustedFirstDay) + 6) / 7;
        const int bw = (W - x - 10) / 7, bh = (H - y - 10) / rows;
        if (large) {
            for (int i = 1; i < rows; i++) dottedLine(x, y + i * bh, x + 7 * bw - 1, y + i * bh, CAL_BLACK, 1, 5);
            for (int i = 1; i < 7; i++) dottedLine(x + i * bw, y, x + i * bw, y + rows * bh - 1, CAL_BLACK, 1, 5);
        }
        const CalFont &dayFont = large ? CAL_helvB18 : CAL_helvB14;
        const CalFont &lunarFont = large ? CAL_wqy12 : CAL_wqy9;
        for (int i = 0; i < monthMaxDays; i++) {
            const int day = i + 1;
            const int actualWeek = (firstDayWeek + i) % 7, displayWeek = (adjustedFirstDay + i) % 7;
            const bool weekend = actualWeek == 0 || actualWeek == 6, isToday = day == today;
            const LunarDay lunar = calLunarOf(year, month, day);
            int cr = large ? 15 : 11;
            if (rows > 5) cr -= 1;
            const int bx = x + (bw - 2 * cr) / 2 + displayWeek * bw;
            const int by = y + (bh - 2 * cr) / 2 + ((i + adjustedFirstDay) / 7) * bh + 3 + (tall ? 5 : 0);

            const int colCx = bx + cr;
            char dayStr[12];
            snprintf(dayStr, sizeof dayStr, "%d", day);
            const int dayBaseline = by - (cr - height(dayFont)) - 1;
            const int dayX = centeredX(dayFont, dayStr, colCx);
            const InkBox dayInk = inkBounds(dayFont, dayStr, dayX, dayBaseline);

            const char *festival = calFestivalOf(year, month, day, lunar);
            if (festival[0] == 0 && lunar.jieqi[0]) festival = lunar.jieqi;
            char label[32];
            if (festival) snprintf(label, sizeof label, "%s", festival);
            else if (lunar.day == 1) snprintf(label, sizeof label, "%s%s", lunar.leap ? "闰" : " ", LUNAR_MONTH[lunar.month]);
            else snprintf(label, sizeof label, "%s", LUNAR_DATE[lunar.day]);
            const int labelX = centeredX(lunarFont, label, colCx);
            const int labelBaseline = dayBaseline + height(lunarFont) + (large ? 5 : 3);

            int ink;
            if (isToday) {
                InkBox a = inkBounds(dayFont, dayStr, dayX, dayBaseline);
                InkBox b = inkBounds(lunarFont, label, labelX, labelBaseline);
                int x0 = b.ok && b.x0 < a.x0 ? b.x0 : a.x0, x1 = b.ok && b.x1 > a.x1 ? b.x1 : a.x1;
                int y0 = a.y0, y1 = b.ok ? b.y1 : a.y1;
                fillCircle(jsRound((x0 + x1) / 2.0), jsRound((y0 + y1) / 2.0), 2 * cr, CAL_RED);
                ink = CAL_WHITE;
            } else {
                ink = weekend ? CAL_RED : CAL_BLACK;
            }
            print(dayFont, dayStr, dayX, dayBaseline, ink);
            if (festival[0] != 0 && !isToday) ink = CAL_RED;
            print(lunarFont, label, labelX, labelBaseline, ink);

            // 日干支：日期右侧竖排的两个小字
            const int gzi = calDayGanZhiIndex(year, month, day);
            const char *gan = GAN[gzi % 10], *zhi = ZHI[gzi % 12];
            const int offset = large ? 31 : 22;
            int taxX = bx + offset;
            const int leftEdge = x + displayWeek * bw;
            if (taxX < leftEdge + 2) taxX = leftEdge + 2;
            if (isToday) {
                const int rr = large ? 9 : 7;
                int rx = taxX + (large ? 36 : 27) - offset - 1;
                if (dayInk.x1 + 2 + rr > rx) rx = dayInk.x1 + 2 + rr;
                InkBox lb = inkBounds(lunarFont, label, labelX, labelBaseline);
                int ry1 = by - 2 - 8 - 3;
                if (lb.ok && lb.y0 - 2 - rr - (2 * rr + 1) < ry1) ry1 = lb.y0 - 2 - rr - (2 * rr + 1);
                const int ry2 = ry1 + 2 * rr + 1;
                const char *chs[2] = {gan, zhi};
                const int rys[2] = {ry1, ry2};
                for (int k = 0; k < 2; k++) {
                    fillCircle(rx, rys[k], rr, CAL_WHITE);
                    drawCircle(rx, rys[k], rr, CAL_RED);
                    int px, pb;
                    centeredAt(CAL_wqy6, chs[k], rx, rys[k], &px, &pb);
                    print(CAL_wqy6, chs[k], px, pb, CAL_BLACK);
                }
            } else {
                int gx = taxX > dayInk.x1 + 2 ? taxX : dayInk.x1 + 2;
                print(CAL_wqy6, gan, gx, by - 9, CAL_BLACK);
                print(CAL_wqy6, zhi, gx, by + width(CAL_wqy6, "清") - 7, CAL_BLACK);
            }

            // 休 / 班
            const int hol = holidayFn(year, month, day);
            if (hol > 0) {
                const char *text = hol == 2 ? "班" : "休";
                const int holInk = hol == 2 ? CAL_BLACK : CAL_RED;
                // 4.2"：与干支字一样小
                const CalFont &hf = large ? CAL_wqy9 : CAL_wqy6;
                // 环绕日期 + 农历标签（今日红圈）经过顶部干支徽标：徽标镜像到左侧，
                // 沿圆上移到两位日期之上（竖屏 4.2"：圆的顶部）。今日显示徽标，
                // 其他日子只显示字符，位置相同。
                const InkBox &a = dayInk;
                const InkBox b = inkBounds(lunarFont, label, labelX, labelBaseline);
                const int dx0 = b.ok && b.x0 < a.x0 ? b.x0 : a.x0, dx1 = b.ok && b.x1 > a.x1 ? b.x1 : a.x1;
                const int dcx = jsRound((dx0 + dx1) / 2.0), dcy = jsRound((a.y0 + (b.ok ? b.y1 : a.y1)) / 2.0);
                const int rr = large ? 9 : 7;
                int gx = taxX + (large ? 36 : 27) - offset - 1;
                if (dayInk.x1 + 2 + rr > gx) gx = dayInk.x1 + 2 + rr;
                int gy = by - 2 - 8 - 3;
                if (b.ok && b.y0 - 2 - rr - (2 * rr + 1) < gy) gy = b.y0 - 2 - rr - (2 * rr + 1);
                const double R = hypot((double)(gx - dcx), (double)(gy - dcy));
                double th = tall ? -JS_PI / 2 : atan2((double)(gy - dcy), (double)(gx - dcx));
                int rx, ry;
                for (;;) {
                    rx = jsRound(dcx - R * cos(th));
                    ry = jsRound(dcy + R * sin(th));
                    bool clear = rx + rr + 1 < dayInk.x0 || ry + rr + 1 < dayInk.y0;
                    if (clear || !(th > -JS_PI / 2)) break;
                    th -= JS_PI / 90;
                }
                if (isToday) {
                    fillCircle(rx, ry, rr, CAL_WHITE);
                    drawCircle(rx, ry, rr, CAL_RED);
                }
                int px, pb;
                centeredAt(hf, text, rx, ry, &px, &pb);
                print(hf, text, px, pb, holInk);
            }
        }
    }
}
