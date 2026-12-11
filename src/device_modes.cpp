// 设备显示模式：按配置页保存的模式在本地渲染，联网模式从公开接口拉取数据。
// 见 device_modes.h。使用共享的 cal_gfx 绘图原语与内置字体（CAL_zh16 = GB2312 一级字库、
// CAL_big72 = 大号数字，以及日历字体），渲染到 2bpp 帧缓冲后交给显示路径
// （行序翻转与刷屏在 frame_show_local 完成）。
// 运行依赖全部落在本工程模块上：settings（持久化）/ netif_sta（联网）/
// http_fetch（HTTP 拉取）/ ESP_LOG（日志），不依赖第三方框架。
/* libstdc++ 的 c++config.h 会 #undef max/min 宏，宏版本不可靠，
   这里用模板函数实现（同样支持 int/double，不受宏撤销影响）。 */
template <typename T> static inline T max(T a, T b) { return a > b ? a : b; }
template <typename T> static inline T min(T a, T b) { return a < b ? a : b; }

#include "device_modes.h"
#include "almanac_local.h"
#include "cal_gfx.h"
#include "cal_lunar.h"
#include "calendar_render.h"
#include "calendar_data.h"
#include "mode_fonts.h"
#include "cpp_string.h"
#include "settings.h"
#include "netif_ap.h"
#include "http_fetch.h"
#include "frame.h"
#include "power.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "epd_drv.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_heap_caps.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static const char *TAG = "dmode";

/* HanInk 适配：本地渲染统一 768x552（A0/A1 通用窗口），
   色码 {黑,白,黄,红} 与 HanInk 屏硬件编码一致；全幅渲染不分带。 */
#ifndef W
#define W EPD_A0_W
#define H EPD_A0_H
#endif
#ifndef LOCAL_CALENDAR_CODES
#define LOCAL_CALENDAR_CODES { CAL_BLACK, CAL_WHITE, CAL_YELLOW, CAL_RED }
#endif
#ifndef LOCAL_CALENDAR_BPP
#define LOCAL_CALENDAR_BPP 2
#endif
#ifndef EPD_STREAMS_FRAMES
#define EPD_STREAMS_FRAMES 0
#endif
/* 看板显示方向：0 横向 / 1 纵向（逆时针 90°）/ 2 横向倒置 180° /
   3 纵向倒置（顺时针 90°）。cal_gfx 按 t.rot & 1 交换逻辑画布宽高
   （uprightW/H），四个方向完整绘制后旋转映射到 768x552 物理面板。 */
static int screenRotation() { return settings_get()->dm_rot & 3; }

// ── mode + configuration (settings/NVS) ───────────────────────

/* 在线 = 需要连 WiFi 拉数据：天气、行情、日期卡片（右侧含当天天气+三天预报）。 */
bool dmIsOnline(int mode) { return mode == DM_WEATHER || mode == DM_MARKET || mode == DM_DATE; }

int dmGetMode() {
    int m = settings_get()->dm_mode;
    return (m >= 0 && m < DM_MAX) ? m : SETT_DM_NONE;
}

void dmSetMode(int mode) {
    if (mode < 0 || mode >= DM_MAX) mode = SETT_DM_NONE;
    settings_set_dm_mode((uint8_t)mode);
}

String dmGetParams() { return String(settings_get()->dm_params); }

void dmSetParams(const String &kv) { settings_set_dm_params(kv.c_str()); }

// 从 "key=value\n" 串里取一条 "key=value" 行。配置页存储时把真实换行转义为 "\n"、
// 反斜杠翻倍；这里反转义，让调用方（多行行情代码、天气城市等）拿到原始文本。
String dmParam(const String &kv, const char *key) {
    String needle = String(key) + "=";
    int start = 0;
    for (;;) {
        int at = kv.indexOf(needle, start);
        if (at < 0) return "";
        if (at == 0 || kv[at - 1] == '\n') {
            int eol = kv.indexOf('\n', at);
            if (eol < 0) eol = kv.length();
            String v = kv.substring(at + needle.length(), eol);
            v.replace("\\n", "\n");
            v.replace("\\\\", "\\");
            return v;
        }
        start = at + needle.length();
    }
}

int dmGetRefreshMin() {
    uint32_t v = settings_get()->dm_refresh;
    if (v >= 15 && v <= 10080) return (int)v;
    return dmIsOnline(dmGetMode()) ? 60 : 1440;  // defaults: online hourly, local daily
}

void dmSetRefreshMin(int minutes) {
    if (minutes < 15 || minutes > 10080) minutes = dmIsOnline(dmGetMode()) ? 60 : 1440;
    settings_set_dm_refresh((uint32_t)minutes);
}

// ── helpers ─────────────────────────────────────────────────

static int32_t dmTodayYmd() {
    time_t now = time(nullptr);
    struct tm lt;
    localtime_r(&now, &lt);
    return (lt.tm_year + 1900) * 10000 + (lt.tm_mon + 1) * 100 + lt.tm_mday;
}

static int uprightW(const CalTarget &t) { return t.rot & 1 ? t.height : t.width; }
static int uprightH(const CalTarget &t) { return t.rot & 1 ? t.width : t.height; }

// 把配置的模式渲染成 2bpp 帧（HanInk 适配：整幅渲染，行序翻转交给 dm_render_commit）。
#include <functional>
typedef std::function<void(const CalTarget &t)> DrawFn;

static bool dmRenderFrame(DrawFn draw) {
    uint8_t *buf = dm_frame_ram2bpp();
    if (!buf) return false;
    memset(buf, 0x55, (size_t)(W / 4) * H);   // clear to white before drawing
    CalTarget t = {W, H, LOCAL_CALENDAR_CODES, buf, 0, 0, 2, screenRotation()};
    const int LW = t.rot & 1 ? t.height : t.width;
    const int LH = t.rot & 1 ? t.width : t.height;
    calGfxBegin(t, 0, H, LW, LH, 0, 0, LW, LH);  // full-frame clip
    draw(t);
    dm_render_commit(buf, W, H);
    return true;
}

// 把 `s` 按 maxW 折行打印，从基线 y 起、行距 lineH。
// center 时按 cx 居中，否则 x 为左边缘。返回下一行基线。
static int printWrap(const CalFont &f, const char *s, int x, int baseline, int maxW, int lineH, int ink, bool center) {
    int y = baseline;
    const char *p = s;
    while (*p) {
        const char *q = p, *last = p;
        int w = 0;
        bool over = false;
        while (*q && *q != '\n') {
            const char *r = q;
            uint32_t cp = nextCp(&r);
            const CalGlyph *g = glyph(f, cp);
            int adv = g ? g->adv : 16;
            if (q != p && w + adv > maxW) { over = true; break; }
            w += adv;
            last = q;
            q = r;
        }
        const char *end = q;
        bool ellipsis = over && *q != 0 && *q != '\n';
        char line[128];
        int n = (int)((over ? last : end) - p);
        if (n >= (int)sizeof line - 4) n = (int)sizeof line - 4;
        memcpy(line, p, n);
        line[n] = 0;
        if (ellipsis) strcat(line, "…");
        if (line[0]) {
            int lx = center ? centeredX(f, line, x + maxW / 2.0) : x;
            print(f, line, lx, y, ink);
        }
        y += lineH;
        if (over || *q == '\n') { q++; }
        p = q;
        if (y > 760) break;
    }
    return y;
}

// ── shared weather state (used by the weather mode and the date card column) ──
struct WxDay { char date[11]; int tmax, tmin; char text[16]; int pop; };
static struct {
    bool ok;
    const char *err;     // fetch failure reason, shown on the date card
    String city;
    int temp;
    int feels;
    String text;
    int hum;
    String wind;       // e.g. 东南风 2级
    int pop;           // max rain chance of the next 12 h
    int code;          // current WWO code (wttr.in)
    bool isDay;
    WxDay days[4];     // today + 3
    int dayCode[4];
    int dayCount;      // 可用预报天数（不含今天）：wttr.in 只给 2，旧 Open-Meteo 给 3
    int hTemp[24];     // 24 h temperature
    int hPop[24];      // 24 h precipitation probability
    int hHour[24];     // 24 h hour-of-day (local)
    int hCount;
} g_wx;

enum WxIconKind { WX_CLEAR = 0, WX_PARTLY = 1, WX_CLOUDY = 2, WX_FOG = 3, WX_RAIN = 4, WX_SNOW = 5, WX_THUNDER = 6 };
static int wwoKind(int code);
static void drawWeatherIcon(int kind, bool isDay, int x, int y, int size);
static int weatherWeekday(const char *date);   // "2026-10-09" -> 0..6 (Sunday)

// 分带渲染时整个布局每 24 行画一次，所以电池电压每个显示周期只读一次
// 而不是每条带读一次（减少 ADC 噪声和日志刷屏）。
static float g_batCache = -1.0f;
static void resetBatteryCache() { g_batCache = -1.0f; }
static float batVolts() { if (g_batCache < 0) g_batCache = power_battery_mv() / 1000.0f; return g_batCache; }

// ── date card (原版 dateCard.ts 布局) ────────────────────────

// 最近一个节气（当天是节气日则返回当天，否则往后扫 45 天）
static const char *nextTermOrToday(int y, int m, int d, const LunarDay &lunar, int *daysOut) {
    if (lunar.jieqi[0]) { *daysOut = 0; return lunar.jieqi; }
    for (int k = 1; k <= 45; k++) {
        int yy, mm, dd;
        calCivil(calDayNumber(y, m, d) + k, &yy, &mm, &dd);
        LunarDay l = calLunarOf(yy, mm, dd);
        if (l.jieqi[0]) { *daysOut = k; return l.jieqi; }
    }
    *daysOut = -1;
    return "";
}

// 未来 90 天内第一个节日（不含节气日）
static const char *nextFestivalName(int y, int m, int d, int *daysOut) {
    for (int k = 1; k <= 90; k++) {
        int yy, mm, dd;
        calCivil(calDayNumber(y, m, d) + k, &yy, &mm, &dd);
        LunarDay l = calLunarOf(yy, mm, dd);
        const char *f = calFestivalOf(yy, mm, dd, l);
        if (f[0]) { *daysOut = k; return f; }
    }
    *daysOut = -1;
    return "";
}

// 前置声明（与 drawWeatherMode 附近的七段数码管助手一同定义）
static int sevenSegCS(int avail, int maxW);
static void sevenSegInkBox(int n, int cS, int nD, int *ix0, int *inkW);
static int dateBigNumber(const CalTarget &t, int d, int cx, int bodyTop, int numBottom,
                         int noteH, int splitX, int padding, int ink);

static void drawDateMode(const CalTarget &t) {
    const int Wd = uprightW(t), Hd = uprightH(t);
    const int padding = 46;   // 原版 dateCard.ts: large = 46
    int32_t v = dmTodayYmd();
    const int y = (int)(v / 10000), m = (int)(v / 100 % 100), d = (int)(v % 100);
    LunarDay lunar = calLunarOf(y, m, d);
    AlmanacLocal alm = almanacLocal(y, m, d);
    const int wd0 = calWeekdayOf(y, m, d);
    const int hol = calBundledHoliday(y, m, d);   // -1 无数据 / 0 普通 / 1 休 / 2 班
    char s[64];

    // ── header: 2026年10月09日（红数字）+ 星期 + 农历 + 电池 ──
    int tx = padding;
    snprintf(s, sizeof s, "%d", y);
    tx = print(CAL_helvB18, s, tx, 36, CAL_RED);
    tx = print(CAL_zh16, "年", tx, 36, CAL_BLACK);
    snprintf(s, sizeof s, "%d", m);
    tx = print(CAL_helvB18, s, tx, 36, CAL_RED);
    tx = print(CAL_zh16, "月", tx, 36, CAL_BLACK);
    snprintf(s, sizeof s, "%d", d);
    tx = print(CAL_helvB18, s, tx, 36, CAL_RED);
    tx = print(CAL_zh16, "日", tx, 36, CAL_BLACK);
    snprintf(s, sizeof s, "星期%s", CAL_WEEKDAY[wd0]);
    int wx = print(CAL_zh16, s, padding, 58, CAL_BLACK);
    snprintf(s, sizeof s, "%s%s%s", lunar.leap ? "闰" : "",
             CAL_LUNAR_MONTH[lunar.month], CAL_LUNAR_DATE[lunar.day]);
    print(CAL_zh16, s, wx + 8, 58, CAL_BLACK);   // after the weekday, not a fixed offset
    drawBattery(Wd - padding - 8, 25, batVolts());
    rect(padding - 10, 68, Wd - (padding - 10), 69, CAL_BLACK);

    // ── body: 大数字（红=周末/休，sevenseg 按墨迹居中），下方节日/休班行 ──
    // 原版 dateCard.ts:73-108：竖屏 = 数字在顶部 40% 区域、黄历全宽在下；横屏 = 左数字右黄历
    const int bodyTop = 69, bodyBottom = Hd - 68;
    const bool tall = Hd > Wd;
    const int splitX = tall ? Wd : (int)(Wd * 0.52);
    const int cx = tall ? Wd / 2 : (padding + splitX) / 2;
    const char *fest = calFestivalOf(y, m, d, lunar);
    char note[48] = "";
    if (fest[0]) snprintf(note, sizeof note, "%s", fest);
    if (hol == 1) strncat(note, " · 休", sizeof note - strlen(note) - 1);
    else if (hol == 2) strncat(note, " · 班", sizeof note - strlen(note) - 1);
    const int noteH = note[0] ? 32 : 0;
    const bool weekend = wd0 == 0 || wd0 == 6;
    const bool red = hol == 1 || (weekend && hol != 2);
    const int numBottom = tall ? bodyTop + (int)((bodyBottom - bodyTop) * 0.4) : bodyBottom;
    const int nyNum = dateBigNumber(t, d, cx, bodyTop, numBottom, noteH, splitX, padding,
                                    red ? CAL_RED : CAL_BLACK);
    if (note[0]) {
        const int cS2 = sevenSegCS(numBottom - bodyTop - noteH - 40, splitX - padding - 40);
        const int nb = nyNum + (20 * cS2 + 4) + 16 + CAL_zh16.ascent + 2;
        print(CAL_zh16, note, centeredX(CAL_zh16, note, cx), nb, CAL_RED);
    }
    if (tall)
        dottedLine(padding, numBottom, Wd - padding, numBottom, CAL_BLACK, 1, 3);
    else
        dottedLine(splitX, bodyTop + 22, splitX, bodyBottom - 21, CAL_BLACK, 1, 3);

    // ── 右列（横屏）/ 下方全宽（竖屏）：假日 / 农历 / 宜忌 / 天气 / 年度进度 ──
    const int x0 = tall ? padding : splitX + 24, x1 = Wd - padding;
    const int top = tall ? numBottom + 20 : bodyTop + 20, bottom = bodyBottom - 18;
    const int progressH = 34;
    int yy = top;

    // 1) 假日/节日
    const int b1 = yy + CAL_helvB18.ascent;
    if (hol == 1) {
        tx = print(CAL_zh16, "今日休", x0, b1, CAL_RED);
        if (fest[0]) print(CAL_zh16, fest, tx + 6, b1, CAL_BLACK);
    } else if (hol == 2) {
        tx = print(CAL_zh16, "今日班", x0, b1, CAL_BLACK);
        if (fest[0]) print(CAL_zh16, fest, tx + 6, b1, CAL_BLACK);
    } else {
        int nfDays;
        const char *nf = nextFestivalName(y, m, d, &nfDays);
        if (nf[0] && nfDays >= 0) {
            tx = print(CAL_zh16, "距", x0, b1, CAL_BLACK);
            tx = print(CAL_zh16, nf, tx + 4, b1, CAL_RED);
            tx = print(CAL_zh16, "还有", tx + 4, b1, CAL_BLACK);
            snprintf(s, sizeof s, "%d", nfDays);
            tx = print(CAL_helvB18, s, tx + 4, b1, CAL_RED);
            print(CAL_zh16, "天", tx + 2, b1, CAL_BLACK);
        } else {
            print(CAL_zh16, "无近期节日", x0, b1, CAL_BLACK);
        }
    }
    yy = b1 + 14;
    dottedLine(x0, yy, x1, yy, CAL_BLACK, 1, 3);
    yy += 12;

    // 2) 农历 + 干支（干支右对齐）
    const int lb = yy + CAL_zh16.ascent;
    print(CAL_zh16, alm.lunar, x0, lb, CAL_BLACK);
    snprintf(s, sizeof s, "%s年 %s月 %s日", alm.yearGanZhi, alm.monthGanZhi, alm.dayGanZhi);
    print(CAL_zh16, s, x1 - width(CAL_zh16, s), lb, CAL_BLACK);
    yy = lb + 12;

    // 3) 宜 / 忌 badge（红/黑圆 + 白字 + 内容）
    const int r = 11;
    const int textX = x0 + 2 * r + 10;
    const char *items[2] = {alm.yi, alm.ji};
    const int fills[2] = {CAL_RED, CAL_BLACK};
    const char *labels[2] = {"宜", "忌"};
    for (int k = 0; k < 2; k++) {
        const int by = yy + r;
        fillCircle(x0 + r, by, r, fills[k]);
        int px2, pb2;
        centeredAt(CAL_zh16, labels[k], x0 + r, by, &px2, &pb2);
        print(CAL_zh16, labels[k], px2, pb2, CAL_WHITE);
        int pb3;
        centeredAt(CAL_zh16, "宜", 0, by, &px2, &pb3);
        int yEnd = printWrap(CAL_zh16, items[k], textX, pb3, x1 - textX, 22, CAL_BLACK, false);
        yy = max(by + r, yEnd - 4) + 10;
    }
    dottedLine(x0, yy, x1, yy, CAL_BLACK, 1, 3);
    yy += 10;

    // 4) 今日天气（有数据时）
    if (g_wx.ok) {
        int icon = min(72, bottom - progressH - yy - 6);
        if (icon < 32) icon = 32;
        if (tall && icon > 56) icon = 56;   // 竖屏给三天预报留空间（原版 wqy9 小字占位小，固件 zh16 偏大）
        drawWeatherIcon(wwoKind(g_wx.code), g_wx.isDay, x0, yy, icon);
        const int l1 = yy + CAL_helvB18.ascent + 2;
        snprintf(s, sizeof s, "%d", g_wx.temp);
        tx = print(CAL_helvB18, s, x0 + icon + 14, l1, CAL_BLACK);
        tx = print(CAL_zh16, "℃", tx + 2, l1, CAL_BLACK);
        snprintf(s, sizeof s, "%s  %s", g_wx.text.c_str(), g_wx.city.c_str());
        print(CAL_zh16, s, tx + 10, l1, CAL_BLACK);
        const int l2gap = tall ? 20 : 22;
        const int l2 = l1 + l2gap;
        snprintf(s, sizeof s, "%d~%d℃%s", g_wx.days[0].tmin, g_wx.days[0].tmax,
                 g_wx.pop >= 10 ? "  降水" : "");
        tx = print(CAL_zh16, s, x0 + icon + 14, l2, CAL_BLACK);
        if (g_wx.pop >= 10) {
            snprintf(s, sizeof s, "%d%%", g_wx.pop);
            print(CAL_zh16, s, tx + 2, l2, CAL_BLACK);
        }
        const int l3gap = tall ? 16 : 18;
        const int l3 = l2 + l3gap;
        snprintf(s, sizeof s, "%s  湿度%d%%", g_wx.wind.c_str(), g_wx.hum);
        print(CAL_zh16, s, x0 + icon + 14, l3, CAL_BLACK);
        yy = max(yy + icon, l3 + 4) + 12;

        // 预报列数随数据自适应：wttr.in 只给「明天/后天」两列（旧 Open-Meteo 给三列）
        const int nfc = (g_wx.dayCount >= 1 && g_wx.dayCount <= 3) ? g_wx.dayCount : 0;
        const int rowIcon = tall ? 28 : 32;
        const int rowH = rowIcon + 16 + 14;
        if (nfc > 0 && bottom - progressH - yy >= rowH) {
            const int colW = (x1 - x0) / nfc;
            for (int i = 1; i <= nfc; i++) {
                const int ccx = (int)(x0 + (i - 0.5) * colW);
                char lab[8];
                if (i == 1) snprintf(lab, sizeof lab, "明天");
                else if (i == 2) snprintf(lab, sizeof lab, "后天");
                else {
                    int wd2 = weatherWeekday(g_wx.days[i].date);
                    snprintf(lab, sizeof lab, "周%s", wd2 >= 0 ? CAL_WEEKDAY[wd2] : "--");
                }
                const int lxx = ccx - (width(CAL_zh16, lab) + 4 + rowIcon) / 2;
                int px2, pb2;
                centeredAt(CAL_zh16, lab, 0, yy + rowIcon / 2, &px2, &pb2);
                print(CAL_zh16, lab, lxx, pb2, CAL_BLACK);
                drawWeatherIcon(wwoKind(g_wx.dayCode[i]), true, lxx + width(CAL_zh16, lab) + 4, yy, rowIcon);
                snprintf(s, sizeof s, "%d~%d℃", g_wx.days[i].tmin, g_wx.days[i].tmax);
                print(CAL_zh16, s, centeredX(CAL_zh16, s, ccx), yy + rowIcon + 14, CAL_BLACK);
                if (i > 1) dottedLine((int)(x0 + (i - 1) * colW), yy, (int)(x0 + (i - 1) * colW), yy + rowH - 6, CAL_BLACK, 1, 3);
            }
            yy += rowH;
        }
    } else {
        const char *why = g_wx.err && g_wx.err[0] ? g_wx.err : "天气未获取（配置页填城市名）";
        print(CAL_zh16, why, x0, yy + CAL_zh16.ascent + 4, CAL_BLACK);
        yy += 20;
    }

    // 5) 年度进度（列底）
    const int start = calDayNumber(y, 1, 1);
    const int days = calDayNumber(y + 1, 1, 1) - start;
    const int dayNo = calDayNumber(y, m, d) - start + 1;
    const int pct = (dayNo * 100) / days;
    const int barTop = bottom - 12, barBottom = bottom;
    const int pb5 = barTop - 6;
    snprintf(s, sizeof s, "%d年 第%d天", y, dayNo);
    print(CAL_zh16, s, x0, pb5, CAL_BLACK);
    snprintf(s, sizeof s, "已过 %d%%", pct);
    print(CAL_zh16, s, x1 - width(CAL_zh16, s), pb5, CAL_BLACK);
    const int fillX = x0 + ((x1 - x0) * dayNo) / days;
    for (int py = barTop; py < barBottom; py++)       // 原版 TONES.orange = 50% 红 + 50% 黄
        for (int px = x0; px < fillX; px++)
            set(px, py, ((px + py) & 1) ? CAL_RED : CAL_YELLOW);
    frameRect(x0, barTop, x1, barBottom, CAL_BLACK);

    // ── footer: 干支+生肖红+年（左）｜节气（右） ──
    rect(padding - 10, Hd - 68, Wd - (padding - 10), Hd - 67, CAL_BLACK);
    const int fy = Hd - 68 + 30;
    tx = print(CAL_zh16, alm.yearGanZhi, padding, fy, CAL_BLACK);
    tx = print(CAL_zh16, alm.zodiac, tx, fy, CAL_RED);      // 生肖红（原版 dateCard.ts:119）
    print(CAL_zh16, "年", tx, fy, CAL_BLACK);
    snprintf(s, sizeof s, "%d周", calIsoWeek(y, m, d));
    print(CAL_zh16, s, padding, fy + 20, CAL_BLACK);
    int termDays;
    const char *term = nextTermOrToday(y, m, d, lunar, &termDays);
    if (term[0]) {
        if (termDays == 0) {
            print(CAL_zh16, term, Wd - padding - width(CAL_zh16, term), fy, CAL_RED);
        } else {
            const int lx = Wd - padding - width(CAL_zh16, "离") - width(CAL_zh16, term);
            tx = print(CAL_zh16, "离", lx, fy, CAL_BLACK);
            tx = print(CAL_zh16, term, tx, fy, CAL_RED);
            snprintf(s, sizeof s, "还有%d天", termDays);
            print(CAL_zh16, s, Wd - padding - width(CAL_zh16, s), fy + 20, CAL_BLACK);
        }
    }
}

// ── online content ───────────────────────────────────────────

// 极简 JSON 读取（不依赖 ArduinoJson）。兼容 "key":"value" 和 "key" : "value"
// （冒号前有空格，如 jinrishici 接口）。
static int jsonKeyPos(const String &b, const char *key) {
    String n1 = String("\"") + key + "\":";
    int at = b.indexOf(n1);
    if (at >= 0) return at + n1.length();
    String n2 = String("\"") + key + "\" :";
    at = b.indexOf(n2);
    if (at >= 0) return at + n2.length();
    return -1;
}

static String urlEncode(const String &s) {
    String out;
    for (unsigned i = 0; i < s.length(); i++) {
        char c = s[i];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')
            || c == '-' || c == '_' || c == '.' || c == '~') out += c;
        else {
            char buf[4];
            snprintf(buf, sizeof buf, "%%%02X", (uint8_t)c);
            out += buf;
        }
    }
    return out;
}

// ── 天气（wttr.in：免费、无需 API key；一次请求拿到实时 + 3 天预报）──

// WWO 天气代码 -> 中文描述。说明：wttr.in 的 ?lang=zh 实测不生效
// （响应里的 lang_zh 仍是英文），所以中文一律由本表按码映射，确定可控。
static const char *wwoText(int c) {
    switch (c) {
    case 113: return "晴";
    case 116: return "晴间多云";
    case 119: return "多云";
    case 122: return "阴";
    case 143: return "薄雾";
    case 149: return "霾";
    case 248: return "雾";
    case 260: return "冻雾";
    case 176: case 263: case 266: case 293: case 296: case 353: return "小雨";
    case 299: case 302: case 356: return "中雨";
    case 305: case 308: case 359: return "大雨";
    case 185: return "冻毛毛雨";
    case 281: case 284: case 311: case 314: return "冻雨";
    case 182: case 317: case 320: case 362: case 365: case 374: case 377: return "雨夹雪";
    case 179: case 323: case 326: case 368: return "小雪";
    case 329: case 332: case 371: return "中雪";
    case 227: case 230: case 335: case 338: return "大雪";
    case 350: return "冰粒";
    case 200: case 386: case 389: return "雷阵雨";
    case 392: case 395: return "雷阵雪";
    default: return "未知";
    }
}

// WWO 代码 -> 图标类型（晴/多云/阴/雾/雨/雪/雷）
static int wwoKind(int c) {
    switch (c) {
    case 113: return WX_CLEAR;
    case 116: return WX_PARTLY;
    case 119: case 122: return WX_CLOUDY;
    case 143: case 149: case 248: case 260: return WX_FOG;
    case 200: case 386: case 389: case 392: case 395: return WX_THUNDER;
    case 227: case 230: case 179: case 323: case 326: case 329:
    case 332: case 335: case 338: case 368: case 371: return WX_SNOW;
    default: return (c >= 176) ? WX_RAIN : WX_CLOUDY;
    }
}

// km/h -> 蒲福风级
static int beaufort(int kmh) {
    if (kmh < 1) return 0;
    if (kmh < 6) return 1;
    if (kmh < 12) return 2;
    if (kmh < 20) return 3;
    if (kmh < 29) return 4;
    if (kmh < 39) return 5;
    if (kmh < 50) return 6;
    if (kmh < 62) return 7;
    return 8;
}

// ── wttr.in j1 就地解析（不拷 String）───────────────────────
// wttr.in 的 ?format=j1 响应约 39 KB，而本项目无 PSRAM、堆最大连续块仅 ~64 KB；
// 旧 Open-Meteo 路径（~15 KB）靠 String 承载，文件注释里记录过 40 KB 级响应
// 导致 String OOM 崩溃。所以这里直接在借用来的帧缓冲（保证 NUL 结尾）上按
// C 字符串解析，全程不额外分配与响应等大的堆。

// s 指向 '{' 或 '['，返回匹配括号之后的位置（跳过字符串内容与转义）。
static const char *jSkip(const char *s)
{
    if (!s || (*s != '{' && *s != '[')) return NULL;
    const char open = *s, close = (open == '{') ? '}' : ']';
    int depth = 0;
    bool inStr = false;
    for (; *s; s++) {
        const char c = *s;
        if (inStr) {
            if (c == '\\' && s[1]) { s++; continue; }
            if (c == '"') inStr = false;
            continue;
        }
        if (c == '"') { inStr = true; continue; }
        if (c == open) depth++;
        else if (c == close && --depth == 0) return s + 1;
    }
    return NULL;
}

// 在 [from, end) 内找 key（key 自带引号）后跟 ':'，返回冒号后的首字符；无则 NULL。
static const char *jFind(const char *from, const char *end, const char *key)
{
    const size_t kl = strlen(key);
    const char *p = from;
    while (p && p < end && (p = strstr(p, key)) != NULL) {
        const char *q = p + kl;
        while (q < end && (*q == ' ' || *q == '\t')) q++;
        if (q < end && *q == ':') return q + 1;
        p = q;
    }
    return NULL;
}

// key 之后首个 open（'[' 或 '{'）的位置，用于进入数组/对象。
static const char *jBlock(const char *from, const char *end, const char *key, char open)
{
    const char *p = jFind(from, end, key);
    if (!p) return NULL;
    while (p < end && *p != open) p++;
    return (p < end) ? p : NULL;
}

static double jNum(const char *from, const char *end, const char *key, double dflt)
{
    const char *p = jFind(from, end, key);
    if (!p) return dflt;
    while (p < end && (*p == ' ' || *p == '\t' || *p == '"')) p++;
    return atof(p);
}

static bool jStr(const char *from, const char *end, const char *key, char *out, int cap)
{
    const char *p = jFind(from, end, key);
    if (!p) return false;
    while (p < end && (*p == ' ' || *p == '\t')) p++;
    if (p >= end || *p != '"') return false;
    const char *e = ++p;
    while (e < end && *e != '"') e++;
    if (e >= end) return false;
    int n = (int)(e - p);
    if (n > cap - 1) n = cap - 1;
    memcpy(out, p, n);
    out[n] = 0;
    return true;
}

// HanInk 适配：URL/输出为 String，底层走 http_fetch（esp_http_client）。
static bool fetchHttpText(const String &url, String &out, int timeout) {
    /* ESP32 无 PSRAM，堆剩余 ~55KB 给不出 96KB 响应缓冲。借用常驻 s_fb
       （≥105984B）作 HTTP 响应缓冲：fetch 与渲染在同一任务串行执行，借出期间
       传图 httpd 等待锁（5s 超时返回 busy，可接受）；结果拷贝进 out
       （天气/行情字段 <50KB）后归还。 */
    uint8_t *buf = frame_acquire_sfb();
    if (!buf) {
        ESP_LOGE(TAG, "fetch: frame buffer busy, skip online fetch");
        return false;
    }
    const size_t CAP = (size_t)(W / 4) * H;   /* 105984，安全 ≤ s_fb 实际分配 */
    bool ok = http_fetch_text(url.c_str(), (char *)buf, CAP, (uint32_t)timeout);
    /* 刚拿到 IP 时 DNS/路由可能尚未就绪，失败重试 2 次（间隔 2s）
       再判失败，避免首次联网请求必挂。 */
    for (int attempt = 0; !ok && attempt < 2; attempt++) {
        ESP_LOGW(TAG, "fetch retry %d/2 (free_heap=%u)", attempt + 1,
                 (unsigned)esp_get_free_heap_size());
        vTaskDelay(pdMS_TO_TICKS(2000));
        ok = http_fetch_text(url.c_str(), (char *)buf, CAP, (uint32_t)timeout);
    }
    if (ok) {
        out = (const char *)buf;              /* 拷贝小结果（String 自分配） */
        if (out.length() == 0) {
            /* 拷贝失败（堆不足）：记录诊断，让上层走降级而非崩溃 */
            ESP_LOGE(TAG, "fetch: out copy failed, free_heap=%u largest=%u",
                     (unsigned)esp_get_free_heap_size(),
                     (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
            ok = false;
        }
    }
    frame_release_sfb();
    return ok;
}

// 四舍五入（与旧实现 atof(...)+0.5 等价，但对负温度也正确）
static int wxRnd(double v) { return (int)(v < 0 ? v - 0.5 : v + 0.5); }

// "06:50 AM" -> 距零点分钟数；解析失败返回 -1。
static int wcClockMin(const char *s)
{
    int h = 0, m = 0;
    if (!s || sscanf(s, "%d:%d", &h, &m) != 2) return -1;
    if (strstr(s, "PM")) { if (h != 12) h += 12; }
    else if (h == 12) h = 0;
    return h * 60 + m;
}

// 解析 wttr.in j1（在借用缓冲上就地解析，见上方说明）。成功填空 g_wx 并返回 true。
static bool parseWttrJ1(const char *js)
{
    const char *end = js + strlen(js);

    // 1) current_condition[0]：实时天气
    const char *ccArr = jBlock(js, end, "\"current_condition\"", '[');
    if (!ccArr) return false;
    const char *cc0 = ccArr + 1;
    while (cc0 < end && *cc0 != '{') cc0++;
    const char *ccEnd = jSkip(cc0);
    if (!ccEnd || ccEnd > end) return false;

    g_wx.temp  = wxRnd(jNum(cc0, ccEnd, "\"temp_C\"", 0));
    g_wx.feels = wxRnd(jNum(cc0, ccEnd, "\"FeelsLikeC\"", 0));
    g_wx.hum   = wxRnd(jNum(cc0, ccEnd, "\"humidity\"", 0));
    g_wx.code  = wxRnd(jNum(cc0, ccEnd, "\"weatherCode\"", 0));
    g_wx.text  = wwoText(g_wx.code);
    const int wspd = wxRnd(jNum(cc0, ccEnd, "\"windspeedKmph\"", 0));
    const int wdir = wxRnd(jNum(cc0, ccEnd, "\"winddirDegree\"", 0));
    static const char *dirs[8] = {"北风", "东北风", "东风", "东南风",
                                  "南风", "西南风", "西风", "西北风"};
    char wbuf[16];
    snprintf(wbuf, sizeof wbuf, "%s%d级", dirs[((wdir + 22) / 45) % 8], beaufort(wspd));
    g_wx.wind = wbuf;

    // 2) weather[]：wttr.in 固定 3 天（今天/明天/后天），每天 8 个 3 h 采样点。
    //    先把 3 h 采样摊平到 s3t/s3p/s3c（共 24 点 = 72 h），再插值出逐小时。
    const char *wArr = jBlock(js, end, "\"weather\"", '[');
    if (!wArr) return false;

    static int s3t[24], s3p[24], s3c[24];
    memset(s3t, 0, sizeof s3t);
    memset(s3p, 0, sizeof s3p);
    memset(s3c, 0, sizeof s3c);

    int dayN = 0, sunrise = -1, sunset = -1;
    const char *dp = wArr + 1;
    for (int i = 0; i < 3; i++) {
        while (dp < end && *dp != '{') dp++;
        if (dp >= end) break;
        const char *dEnd = jSkip(dp);
        if (!dEnd || dEnd > end) break;

        char ds[16] = {0};
        g_wx.days[i].date[0] = 0;
        if (jStr(dp, dEnd, "\"date\"", ds, sizeof ds) && strlen(ds) == 10) {
            memcpy(g_wx.days[i].date, ds, 10);
            g_wx.days[i].date[10] = 0;
        }
        g_wx.days[i].tmax = wxRnd(jNum(dp, dEnd, "\"maxtempC\"", 0));
        g_wx.days[i].tmin = wxRnd(jNum(dp, dEnd, "\"mintempC\"", 0));

        // 今天的日出日落 → 判定昼夜图标
        if (i == 0) {
            const char *aArr = jBlock(dp, dEnd, "\"astronomy\"", '[');
            if (aArr) {
                const char *a0 = aArr + 1;
                while (a0 < dEnd && *a0 != '{') a0++;
                const char *aEnd = jSkip(a0);
                char sr[16] = {0}, ss[16] = {0};
                if (aEnd && jStr(a0, aEnd, "\"sunrise\"", sr, sizeof sr)) sunrise = wcClockMin(sr);
                if (aEnd && jStr(a0, aEnd, "\"sunset\"",  ss, sizeof ss)) sunset  = wcClockMin(ss);
            }
        }

        // hourly[8]：time = 0/300/.../2100（分钟数），取 tempC / chanceofrain / weatherCode
        const char *hArr = jBlock(dp, dEnd, "\"hourly\"", '[');
        if (hArr) {
            const char *hp2 = hArr + 1;
            for (int k = 0; k < 8; k++) {
                while (hp2 < dEnd && *hp2 != '{') hp2++;
                if (hp2 >= dEnd) break;
                const char *hEnd = jSkip(hp2);
                if (!hEnd || hEnd > dEnd) break;
                const int kk = wxRnd(jNum(hp2, hEnd, "\"time\"", 0)) / 300;   // 0..7
                if (kk >= 0 && kk < 8) {
                    s3t[i * 8 + kk] = wxRnd(jNum(hp2, hEnd, "\"tempC\"", 0));
                    s3p[i * 8 + kk] = wxRnd(jNum(hp2, hEnd, "\"chanceofrain\"", 0));
                    s3c[i * 8 + kk] = wxRnd(jNum(hp2, hEnd, "\"weatherCode\"", 0));
                }
                hp2 = hEnd;
            }
        }
        // 当日代表天气取 12:00 那格（wttr.in j1 没有单独的“当日天气码”）
        g_wx.dayCode[i] = s3c[i * 8 + 4];
        const char *td = wwoText(g_wx.dayCode[i]);
        strncpy(g_wx.days[i].text, td, sizeof(g_wx.days[i].text) - 1);
        g_wx.days[i].text[sizeof(g_wx.days[i].text) - 1] = 0;
        g_wx.days[i].pop = 0;
        for (int k = 0; k < 8; k++)
            if (s3p[i * 8 + k] > g_wx.days[i].pop) g_wx.days[i].pop = s3p[i * 8 + k];

        dp = dEnd;
        dayN++;
    }
    if (dayN < 2) return false;
    g_wx.dayCount = dayN - 1;         // 不含今天 ⇒ wttr.in 为 2

    // 3) 从“现在”起的 24 小时序列：3 h 采样线性插值成逐小时（图表外观同旧逐小时版）
    time_t nowT = time(nullptr);
    struct tm lt;
    int nowH = 0, nowMin = 0;
    if (localtime_r(&nowT, &lt)) { nowH = lt.tm_hour; nowMin = lt.tm_min; }
    g_wx.hCount = 0;
    for (int i = 0; i < 24; i++) {
        const int t = nowH + i;              // 0..47
        const int k = t / 3, fr = t % 3;
        if (k + 1 >= 24) break;
        g_wx.hTemp[i] = s3t[k] + wxRnd((double)(s3t[k + 1] - s3t[k]) * fr / 3.0);
        g_wx.hPop[i]  = s3p[k];
        g_wx.hHour[i] = t % 24;
        g_wx.hCount   = i + 1;
    }
    g_wx.pop = 0;
    for (int i = 0; i < 12 && i < g_wx.hCount; i++)
        if (g_wx.hPop[i] > g_wx.pop) g_wx.pop = g_wx.hPop[i];

    // 4) 昼夜：优先用日出日落，取不到则按 6:00~18:00 估
    const int nowAbs = nowH * 60 + nowMin;
    g_wx.isDay = (sunrise < 0 || sunset < 0)
               ? (nowH >= 6 && nowH < 18)
               : (nowAbs >= sunrise && nowAbs < sunset);
    return true;
}

static bool fetchWeather() {
    if (!netif_sta_connected()) {
        g_wx.ok = false;
        g_wx.err = "天气未获取：WiFi 未连接";
        return false;
    }
    String kv = dmGetParams();
    String city = dmParam(kv, "weather_city");
    g_wx.ok = false;
    g_wx.err = "";
    if (city.length() == 0) {
        g_wx.err = "天气未获取：配置页未填城市名";
        ESP_LOGW(TAG, "[WEATHER] 未配置城市名，请在配置页填写（如 淄博 或 Zibo）");
        return false;
    }
    g_wx.city = city;

    /* wttr.in：一次请求同时拿到实时天气 + 3 天预报（响应内含经纬度，不再需要
       地理编码那一步）。响应约 39 KB，直接借用常驻帧缓冲接收并就地解析，
       不拷贝成 String —— 见 parseWttrJ1 上方的内存说明。 */
    String url = "https://wttr.in/" + urlEncode(city) + "?format=j1";

    uint8_t *buf = frame_acquire_sfb();
    if (!buf) {
        g_wx.err = "天气未获取：帧缓冲忙";
        ESP_LOGW(TAG, "[WEATHER] frame buffer busy, skip online fetch");
        return false;
    }
    const size_t CAP = (size_t)(W / 4) * H;
    bool ok = http_fetch_text(url.c_str(), (char *)buf, CAP, 15000);
    /* 刚拿到 IP 时 DNS/路由可能尚未就绪，失败重试 2 次（间隔 2s）。 */
    for (int attempt = 0; !ok && attempt < 2; attempt++) {
        ESP_LOGW(TAG, "[WEATHER] retry %d/2 (free_heap=%u)", attempt + 1,
                 (unsigned)esp_get_free_heap_size());
        vTaskDelay(pdMS_TO_TICKS(2000));
        ok = http_fetch_text(url.c_str(), (char *)buf, CAP, 15000);
    }
    const bool parsed = ok && parseWttrJ1((const char *)buf);
    frame_release_sfb();

    if (!ok) {
        g_wx.err = "天气未获取：网络失败";
        return false;
    }
    if (!parsed) {
        g_wx.err = "天气未获取：接口返回异常";
        ESP_LOGW(TAG, "[WEATHER] wttr.in 解析失败（城市 \"%s\"），请检查配置页城市名",
                 city.c_str());
        g_wx.dayCount = 0;
        return false;
    }
    g_wx.ok = true;
    return true;
}

// ── 天气图标：服务端 weatherIcons.ts 的几何移植（2bpp）──
// 太阳 = 红色光芒 + 黑圈 + 黄色核心；月亮 = 黄色月牙；云 = 白底黑描边；
// 雨/雪/雾/雷在云下方加标记。
static void wdisk(int cx, int cy, int r, int ink) {
    const int rr = r * r;
    for (int y = cy - r; y <= cy + r; y++)
        for (int x = cx - r; x <= cx + r; x++)
            if ((x - cx) * (x - cx) + (y - cy) * (y - cy) <= rr) set(x, y, ink);
}
static void wline(int x0, int y0, int x1, int y1, int t, int ink) {
    int dx = x1 - x0, dy = y1 - y0;
    int n = dx * dx + dy * dy;
    int nn = 1; while (nn * nn < n) nn++;
    for (int i = 0; i <= nn; i++)
        wdisk(x0 + (int)jsRound((double)dx * i / nn), y0 + (int)jsRound((double)dy * i / nn), (t + 1) / 2, ink);
}
// 三个圆 + 可选矩形，用 grow 方式填充（轮廓）
static void wcloudShape(int x, int y, int w, int grow, int ink) {
    const int c[3][3] = {
        { x + (int)(w * 0.52), y + (int)(w * 0.30), (int)(w * 0.24) },
        { x + (int)(w * 0.27), y + (int)(w * 0.42), (int)(w * 0.17) },
        { x + (int)(w * 0.76), y + (int)(w * 0.43), (int)(w * 0.16) },
    };
    for (int k = 0; k < 3; k++) wdisk(c[k][0], c[k][1], c[k][2] + grow, ink);
    const int rx0 = x + (int)(w * 0.27) - grow, rx1 = x + (int)(w * 0.76) + grow;
    const int ry0 = y + (int)(w * 0.42) - grow, ry1 = y + (int)(w * 0.59) + grow;
    for (int yy = ry0; yy <= ry1; yy++)
        for (int xx = rx0; xx <= rx1; xx++) set(xx, yy, ink);
}
static void wcloud(int x, int y, int w, int t, int shade) {   // shade: 0 none, 1 light, 2 dark
    wcloudShape(x, y, w, t, CAL_BLACK);        // outline
    wcloudShape(x, y, w, 0, CAL_WHITE);        // body (white base)
    if (!shade) return;
    // 原版 cloud()：黑色占比从高度 25% 处的 0 渐变到底部的 `shade`，
    // 逐像素密度抖动（浅 = 0.25，深 = 0.5）
    const int c[3][3] = {
        { x + (int)(w * 0.52), y + (int)(w * 0.30), (int)(w * 0.24) },
        { x + (int)(w * 0.27), y + (int)(w * 0.42), (int)(w * 0.17) },
        { x + (int)(w * 0.76), y + (int)(w * 0.43), (int)(w * 0.16) },
    };
    const int rx0 = x + (int)(w * 0.27), rx1 = x + (int)(w * 0.76);
    const int ry0 = y + (int)(w * 0.42), ry1 = y + (int)(w * 0.59);
    const int top = y + (int)(w * 0.06), bottom = y + (int)(w * 0.59);
    const double den = shade == 2 ? 0.5 : 0.25;
    for (int yy = top; yy <= bottom; yy++) {
        double u = (double)(yy - top) / (double)(bottom - top);
        if (u <= 0.25) continue;
        double black = den * (u - 0.25) / 0.75;
        for (int xx = x + (int)(w * 0.06); xx <= x + (int)(w * 0.94); xx++) {
            bool in = false;
            for (int k = 0; k < 3 && !in; k++) {
                int dx = xx - c[k][0], dy = yy - c[k][1];
                in = dx * dx + dy * dy <= c[k][2] * c[k][2];
            }
            if (!in && !(xx >= rx0 && xx <= rx1 && yy >= ry0 && yy <= ry1)) continue;
            uint32_t h = (uint32_t)(xx * 374761393u + yy * 668265263u);
            if (((h >> 16) & 0xFFFF) < (uint32_t)(black * 65535.0)) set(xx, yy, CAL_BLACK);
        }
    }
}
// 奇偶扫描线多边形填充（闪电符号）
static void wpoly(int pts[][2], int n, int dx, int dy, int ink) {
    int ymin = pts[0][1], ymax = pts[0][1];
    for (int i = 1; i < n; i++) { if (pts[i][1] < ymin) ymin = pts[i][1]; if (pts[i][1] > ymax) ymax = pts[i][1]; }
    for (int y = ymin; y <= ymax; y++) {
        int xs[8], nc = 0;
        for (int i = 0; i < n; i++) {
            int ax = pts[i][0], ay = pts[i][1], bx = pts[(i + 1) % n][0], by = pts[(i + 1) % n][1];
            if ((ay <= y + 0.5 && by > y + 0.5) || (by <= y + 0.5 && ay > y + 0.5)) {
                double xx = ax + ((y + 0.5 - ay) * (bx - ax)) / (by - ay);
                if (nc < 8) xs[nc++] = (int)jsRound(xx);
            }
        }
        // 冒泡排序交点
        for (int i = 0; i < nc; i++) for (int j = i + 1; j < nc; j++) if (xs[j] < xs[i]) { int t2 = xs[i]; xs[i] = xs[j]; xs[j] = t2; }
        for (int i = 0; i + 1 < nc; i += 2)
            for (int xx = xs[i] + dx; xx < xs[i + 1] + dx; xx++) set(xx, y + dy, ink);
    }
}
// 与 wpoly 类似，但填充在扫描线 y0..y1 之间从 inkA 渐变到 inkB（密度抖动）
static void wpolyGrad(int pts[][2], int n, int y0, int y1, int inkA, int inkB) {
    int ymin = pts[0][1], ymax = pts[0][1];
    for (int i = 1; i < n; i++) { if (pts[i][1] < ymin) ymin = pts[i][1]; if (pts[i][1] > ymax) ymax = pts[i][1]; }
    for (int y = ymin; y <= ymax; y++) {
        int xs[8], nc = 0;
        for (int i = 0; i < n; i++) {
            int ax = pts[i][0], ay = pts[i][1], bx = pts[(i + 1) % n][0], by = pts[(i + 1) % n][1];
            if ((ay <= y + 0.5 && by > y + 0.5) || (by <= y + 0.5 && ay > y + 0.5)) {
                double xx = ax + ((y + 0.5 - ay) * (bx - ax)) / (by - ay);
                if (nc < 8) xs[nc++] = (int)jsRound(xx);
            }
        }
        for (int i = 0; i < nc; i++) for (int j = i + 1; j < nc; j++) if (xs[j] < xs[i]) { int t2 = xs[i]; xs[i] = xs[j]; xs[j] = t2; }
        for (int i = 0; i + 1 < nc; i += 2) {
            double red = y <= y0 ? 0 : (y >= y1 ? 0.5 : 0.5 * (double)(y - y0) / (double)(y1 - y0));
            for (int xx = xs[i]; xx < xs[i + 1]; xx++) {
                uint32_t h = (uint32_t)(xx * 374761393u + y * 668265263u);
                set(xx, y, ((h >> 16) & 0xFFFF) < (uint32_t)(red * 65535.0) ? inkB : inkA);
            }
        }
    }
}
static void wsun(int cx, int cy, int r, int t, bool color) {
    for (int k = 0; k < 8; k++) {
        double a = k * 3.141592653589793 / 4;
        wline(cx + (int)jsRound(cos(a) * r * 1.4), cy + (int)jsRound(sin(a) * r * 1.4),
              cx + (int)jsRound(cos(a) * r * 1.85), cy + (int)jsRound(sin(a) * r * 1.85), t, color ? CAL_RED : CAL_BLACK);
    }
    wdisk(cx, cy, r + t, CAL_BLACK);
    // 黄色核心向边缘渐变为橙色（原版 sun()：红色占比从 0.45r 处的 0
    // 渐变到边缘的 0.55，逐像素密度抖动）
    const int rr = r * r;
    for (int y = cy - r; y <= cy + r; y++)
        for (int x = cx - r; x <= cx + r; x++) {
            int dx = x - cx, dy = y - cy;
            if (dx * dx + dy * dy > rr) continue;
            if (!color) { set(x, y, CAL_YELLOW); continue; }
            double dist = sqrt((double)(dx * dx + dy * dy)) / r;
            if (dist < 0.45) { set(x, y, CAL_YELLOW); continue; }
            double red = dist - 0.45;                     // 0..0.55
            uint32_t h = (uint32_t)(x * 374761393u + y * 668265263u);
            set(x, y, ((h >> 16) & 0xFFFF) < (uint32_t)(red * 65535.0) ? CAL_RED : CAL_YELLOW);
        }
}
static void wmoon(int cx, int cy, int r, int t) {
    wdisk(cx, cy, r + t, CAL_BLACK);
    wdisk(cx, cy, r, CAL_YELLOW);
    const int bx = cx + (int)(r * 0.55), by = cy - (int)(r * 0.45);
    wdisk(bx, by, (int)(r * 0.85) + t, CAL_BLACK);
    wdisk(bx, by, (int)(r * 0.85), CAL_WHITE);
    for (int y = cy - 2 * r; y <= cy + 2 * r; y++)
        for (int x = cx - 2 * r; x <= cx + 2 * r; x++) {
            bool inMoon = (x - cx) * (x - cx) + (y - cy) * (y - cy) <= (r + t) * (r + t);
            bool inBite = (x - bx) * (x - bx) + (y - by) * (y - by) <= ((int)(r * 0.85) + t) * ((int)(r * 0.85) + t);
            if (inBite && !inMoon) set(x, y, CAL_WHITE);
        }
}
static void drawWeatherIcon(int kind, bool isDay, int x, int y, int size) {
    const int s = size;
    const int t = s >= 72 ? 3 : s >= 32 ? 2 : 1;
    switch (kind) {
        case WX_CLEAR:
            if (isDay) wsun(x + s / 2, y + s / 2, (int)(s * 0.22), t, true);
            else wmoon(x + s / 2, y + s / 2, (int)(s * 0.30), t);
            return;
        case WX_PARTLY:
            if (isDay) wsun(x + (int)(s * 0.36), y + (int)(s * 0.36), (int)(s * 0.16), t, true);
            else wmoon(x + (int)(s * 0.38), y + (int)(s * 0.34), (int)(s * 0.20), t);
            wcloud(x + (int)(s * 0.22), y + (int)(s * 0.36), (int)(s * 0.76), t, 1);
            return;
        case WX_CLOUDY:
            wcloud(x + (int)(s * 0.06), y + (int)(s * 0.18), (int)(s * 0.88), t, 1);
            return;
        case WX_FOG:
            wcloud(x + (int)(s * 0.12), y + (int)(s * 0.06), (int)(s * 0.76), t, 1);
            for (int k = 0; k < 3; k++) {
                int yy = y + (int)(s * (0.62 + k * 0.13));
                wline(x + (int)(s * (0.14 + (k % 2) * 0.08)), yy, x + (int)(s * (0.86 - (k % 2) * 0.08)), yy, t, CAL_BLACK);
            }
            return;
        case WX_RAIN:
            wcloud(x + (int)(s * 0.10), y + (int)(s * 0.04), (int)(s * 0.80), t, 2);
            for (int k = 0; k < 4; k++) {
                int xx = x + (int)(s * (0.24 + k * 0.17));
                wline(xx, y + (int)(s * 0.66), xx - (int)(s * 0.07), y + (int)(s * 0.90), t, CAL_BLACK);
            }
            return;
        case WX_SNOW:
            wcloud(x + (int)(s * 0.10), y + (int)(s * 0.04), (int)(s * 0.80), t, 2);
            for (int k = 0; k < 3; k++) {
                int cx2 = x + (int)(s * (0.28 + k * 0.22)), cy2 = y + (int)(s * (k % 2 ? 0.86 : 0.76)), r2 = (int)(s * 0.07);
                for (int a = 0; a < 3; a++) {
                    double ang = a * 3.141592653589793 / 3;
                    int x0 = cx2 - (int)jsRound(cos(ang) * r2), y0 = cy2 - (int)jsRound(sin(ang) * r2);
                    int x1 = cx2 + (int)jsRound(cos(ang) * r2), y1 = cy2 + (int)jsRound(sin(ang) * r2);
                    wline(x0, y0, x1, y1, t > 1 ? t - 1 : 1, CAL_BLACK);
                }
            }
            return;
        case WX_THUNDER: {
            wcloud(x + (int)(s * 0.10), y + (int)(s * 0.02), (int)(s * 0.80), t, 2);
            int bolt[7][2] = {
                { x + (int)(s * 0.52), y + (int)(s * 0.52) }, { x + (int)(s * 0.36), y + (int)(s * 0.76) },
                { x + (int)(s * 0.50), y + (int)(s * 0.76) }, { x + (int)(s * 0.42), y + (int)(s * 0.98) },
                { x + (int)(s * 0.66), y + (int)(s * 0.68) }, { x + (int)(s * 0.53), y + (int)(s * 0.68) },
                { x + (int)(s * 0.62), y + (int)(s * 0.52) },
            };
            for (int d = 0; d < 4; d++) {
                int dx = d == 0 ? -t : d == 1 ? t : 0, dy = d == 2 ? -t : d == 3 ? t : 0;
                wpoly(bolt, 7, dx, dy, CAL_BLACK);
            }
            wpolyGrad(bolt, 7, y + (int)(s * 0.70), y + (int)(s * 0.98), CAL_YELLOW, CAL_RED);
            return;
        }
    }
}

static int weatherWeekday(const char *date) {  // "2026-10-09" -> 0..6 (Sunday)
    if (strlen(date) < 10) return -1;
    int y = atoi(date), m = atoi(date + 5), d = atoi(date + 8);
    return calWeekdayOf(y, m, d);
}

// ── 七段大数字（BDF 字形）──
// cS = 段尺寸；一个数字宽 (11*cS+2)、高 20*cS+4。
static const uint8_t SEVENSEG_DIGITS[12] = {0x3f, 0x06, 0x5b, 0x4f, 0x66, 0x6d, 0x7d, 0x07, 0x7f, 0x6f, 0x00, 0x40};
static void segH(int x, int y, int w, int ink) { if (w > 0) rect(x, y, x + w, y + 1, ink); }
static void segV(int x, int y, int h, int ink) { if (h > 0) rect(x, y, x + 1, y + h, ink); }
static void draw7Number(int n, int xLoc, int yLoc, int cS, int fg, int bg, int nD) {
    int num = n < 0 ? -n : n;
    const int S2 = 5 * cS, S3 = 2 * cS, S4 = 7 * cS;
    const int x1 = cS + 1, x2 = S3 + S2 + 1;
    const int y1 = yLoc + x1, y3 = yLoc + S3 + S4 + 1;
    struct { int ox, oy; bool horiz; } seg[7] = {
        { x1, yLoc, true }, { x2, y1, false }, { x2, y3 + x1, false }, { x1, 2 * y3 - yLoc, true },
        { 0, y3 + x1, false }, { 0, y1, false }, { x1, y3, true },
    };
    int cnt = min(10, max(1, abs(nD)));
    const int d = S2 + 3 * S3 + 2;
    xLoc += cnt * d;
    for (; cnt > 0; cnt--) {
        int i = num > 9 ? num % 10 : (nD < 0 && num == 0 ? 10 : num);
        xLoc -= d;
        num /= 10;
        for (int j = 0; j < 7; j++) {
            int ink = (SEVENSEG_DIGITS[i] & (1 << j)) ? fg : bg;
            int ox = seg[j].ox, oy = seg[j].oy;
            int w, t, h, a, b;
            if (seg[j].horiz) {
                w = S2; t = oy + S3; h = oy + cS; a = xLoc + ox + cS; b = oy;
                for (; b < h; b++, a--, w += 2) segH(a, b, w, ink);
            } else {
                w = S4; t = xLoc + ox + S3; h = xLoc + ox + cS; b = xLoc + ox; a = oy + cS;
                for (; b < h; b++, a--, w += 2) segV(b, a, w, ink);
            }
            for (; b < t; b++, a++, w -= 2) {
                if (seg[j].horiz) segH(a, b, w, ink); else segV(b, a, w, ink);
            }
        }
    }
}
// server dateCard.ts：数字尺寸适配主体，两位数字的宽度须能放进该列
static int sevenSegCS(int avail, int maxW) {
    int cS = max(2, (avail - 4) / 20);
    while (cS > 2 && 2 * (11 * cS + 2) - 2 * cS > maxW) cS--;
    return cS;
}

// 数字的墨迹包围盒（服务端按墨迹居中而非按数字格，所以只点亮右侧段的
// “1”不会显得偏右）。
// 几何来源：draw7Number 的斜角梯形段（segH/segV 的 bevel 两段循环）——
//   左竖 e/f   列 [xLoc, xLoc+2cS)            -> 左缘 xLoc
//   横段 a/d/g 最宽行 [xLoc+cS+1, xLoc+8cS+1) -> 左缘 xLoc+cS+1、右缘 xLoc+8cS
//   右竖 b/c   列 [xLoc+7cS+1, xLoc+9cS+1)    -> 右缘 xLoc+9cS
//   纯 "1"     仅右竖 b/c                     -> [xLoc+7cS+1, xLoc+9cS+1)
static void sevenSegInkBox(int n, int cS, int nD, int *ix0, int *inkW) {
    int num = n < 0 ? -n : n;
    const int d = 11 * cS + 2;
    int left = 1000000, right = -1;
    for (int k = 0; k < nD; k++) {
        int digit = num % 10; num /= 10;
        const int xLoc = (nD - 1 - k) * d;
        const uint8_t m = SEVENSEG_DIGITS[digit];
        int dl, dr;
        if (m & (1 << 4) || m & (1 << 5)) dl = xLoc;                       // left vertical e/f
        else if (m & ((1 << 0) | (1 << 3) | (1 << 6))) dl = xLoc + cS + 1; // a/d/g horizontal bevel
        else dl = xLoc + 7 * cS + 1;                                       // pure "1"
        if (m & (1 << 1) || m & (1 << 2)) dr = xLoc + 9 * cS;              // right vertical b/c
        else if (m & ((1 << 0) | (1 << 3) | (1 << 6))) dr = xLoc + 8 * cS; // a/d/g horizontal bevel
        else dr = xLoc + 9 * cS;                                           // pure "1"
        if (dl < left) left = dl;
        if (dr > right) right = dr;
    }
    *ix0 = left;
    *inkW = right - left + 1;
}

// 画大号“日”，按墨迹盒居中；返回数字顶部的 y。
static int dateBigNumber(const CalTarget &t, int d, int cx, int bodyTop, int numBottom,
                         int noteH, int splitX, int padding, int ink) {
    const int avail = numBottom - bodyTop - noteH - 40;
    const int cS = sevenSegCS(avail, splitX - padding - 40);
    const int nD = d > 9 ? 2 : 1;
    const int szH = 20 * cS + 4;
    int ix0, inkW;
    sevenSegInkBox(d, cS, nD, &ix0, &inkW);
    const int blockH = szH + noteH;
    const int nx = cx - inkW / 2 - ix0;
    const int ny = bodyTop + (numBottom - bodyTop - blockH) / 2;
    draw7Number(d, nx, ny, cS, ink, CAL_WHITE, nD);
    return ny;
}

// 大号圆润数字（CAL_big72）按整数倍缩放——用户偏爱的“旧式”观感，只是更大。
// 基线与 print() 相同。
static int printScaled(const CalFont &f, const char *s, int x, int baseline, int ink, int sc) {
    const char *p = s;
    int cx = x;
    while (*p) {
        uint32_t cp = nextCp(&p);
        const CalGlyph *g = glyph(f, cp);
        if (!g) { cx += 4 * sc; continue; }
        int top = baseline - (g->yo + g->h) * sc;   // glyph box scaled like the pixels
        for (int r = 0; r < g->h; r++)
            for (int c = 0; c < g->w; c++)
                if (glyphBit(f, g, r, c))
                    rect(cx + (g->xo + c) * sc, top + r * sc,
                         cx + (g->xo + c + 1) * sc, top + (r + 1) * sc, ink);
        cx += g->adv * sc;
    }
    return cx;
}

// 同一字形支持小数倍缩放（如 1.25x / 1.5x），让大价格数字可以介于原字号
// 与 2 倍之间，并适配分钟图旁边的空间。
static int printScaledF(const CalFont &f, const char *s, int x, int baseline, int ink, float sc) {
    const char *p = s;
    int cx = x;
    while (*p) {
        uint32_t cp = nextCp(&p);
        const CalGlyph *g = glyph(f, cp);
        if (!g) { cx += (int)(4 * sc); continue; }
        int top = baseline - (int)((g->yo + g->h) * sc);
        for (int r = 0; r < g->h; r++)
            for (int c = 0; c < g->w; c++)
                if (glyphBit(f, g, r, c)) {
                    int x0 = cx + (int)((g->xo + c) * sc);
                    int x1 = cx + (int)((g->xo + c + 1) * sc);
                    int y0 = top + (int)(r * sc);
                    int y1 = top + (int)((r + 1) * sc);
                    if (x1 > x0 && y1 > y0) rect(x0, y0, x1, y1, ink);
                }
        cx += (int)(g->adv * sc);
    }
    return cx;
}

static void drawWeatherMode(const CalTarget &t) {
    // 注意：所有文字都用 CAL_zh16 —— wqy9/wqy12 子集缺少大多数字符。
    const int Wd = uprightW(t), Hd = uprightH(t);
    const bool tall = Hd > Wd;   // 原版 weather.ts:105 竖屏分支
    const int m = 20;
    char s[64];

    // ── Header (原版 weather.ts:53-67): city + update time left, date + battery right ──
    int tx = print(CAL_zh16, g_wx.city.c_str(), m + 4, 36, CAL_BLACK);
    time_t nowT = time(nullptr);
    struct tm *lt = localtime(&nowT);
    int nowH = 0, nowM = 0;
    if (lt) { nowH = lt->tm_hour; nowM = lt->tm_min; }
    snprintf(s, sizeof s, "更新于 %02d:%02d", nowH, nowM);
    tx = print(CAL_zh16, s, tx + 14, 36, CAL_BLACK);
    int32_t v = dmTodayYmd();
    int y = (int)(v / 10000), mo = (int)(v / 100 % 100), d = (int)(v % 100);
    snprintf(s, sizeof s, "%d月%d日 星期%s", mo, d, CAL_WEEKDAY[calWeekdayOf(y, mo, d)]);
    const int batteryW = 60;
    print(CAL_zh16, s, Wd - m - batteryW - 6 - width(CAL_zh16, s), 36, CAL_BLACK);
    drawBattery(Wd - m - 10, 26, batVolts());
    const int ruleY = 48;
    rect(m, ruleY, Wd - m, ruleY + 1, CAL_BLACK);

    // ── 当前天气（左侧）：图标 + 大号圆润温度 + 3x2 明细行 ──
    const int curTop = 62;
    drawWeatherIcon(wwoKind(g_wx.code), g_wx.isDay, m, curTop, 120);
    const int bx = m + 120 + 16;
    char tempS[8];
    snprintf(tempS, sizeof tempS, "%d", g_wx.temp);
    const int nTemp = (int)strlen(tempS);
    const int availW = 410 - bx - 40;                 // room before the 3-day column
    int sc = nTemp <= 1 ? 3 : 2;                      // one digit can be bigger
    while (sc > 1 && nTemp * 51 * sc > availW) sc--;  // CAL_big72 adv = 51
    const CalGlyph *g0 = glyph(CAL_big72, (uint32_t)(uint8_t)tempS[0]);
    const int tempH = (g0 ? g0->h : 28) * sc;         // ~28 px glyph, scaled
    const int tempTop = curTop + 4;
    const int tEnd = printScaled(CAL_big72, tempS, bx, tempTop + tempH, CAL_BLACK, sc);
    print(CAL_zh16, "℃", tEnd + 4, tempTop + CAL_zh16.ascent + 2, CAL_BLACK);
    const int textTop = tempTop + tempH + 18;         // detail lines below the digits
    char a1[24], a2[24], a3[24], b1[24], b2[24], b3[24];
    snprintf(a1, sizeof a1, "%s", g_wx.text.c_str());
    snprintf(a2, sizeof a2, "体感 %d℃", g_wx.feels);
    snprintf(a3, sizeof a3, "%s", g_wx.wind.c_str());
    snprintf(b1, sizeof b1, "%d~%d℃", g_wx.days[0].tmin, g_wx.days[0].tmax);
    snprintf(b2, sizeof b2, "湿度 %d%%", g_wx.hum);
    snprintf(b3, sizeof b3, "降水 %d%%", g_wx.pop);
    int col1w = width(CAL_zh16, a1);
    { int w = width(CAL_zh16, a2); if (w > col1w) col1w = w; }
    { int w = width(CAL_zh16, a3); if (w > col1w) col1w = w; }
    const int col2 = bx + col1w + 16, lineStep = 22;
    print(CAL_zh16, a1, bx, textTop, CAL_BLACK);
    print(CAL_zh16, b1, col2, textTop, CAL_BLACK);
    print(CAL_zh16, a2, bx, textTop + lineStep, CAL_BLACK);
    print(CAL_zh16, b2, col2, textTop + lineStep, CAL_BLACK);
    print(CAL_zh16, a3, bx, textTop + 2 * lineStep, CAL_BLACK);
    print(CAL_zh16, b3, col2, textTop + 2 * lineStep, CAL_BLACK);
    const int currentBottom = max(curTop + 120, textTop + 2 * lineStep + 4);  // 182

    // ── 未来 3 天：竖屏 = 当前天气下方横排三列
    //    conditions (原版 weather.ts:108-127); landscape = right-hand columns ──
    int forecastBottom = 0;
    // 预报列数随数据自适应（wttr.in 给 2 列：明天/后天）
    const int nfcP = (g_wx.dayCount >= 1 && g_wx.dayCount <= 3) ? g_wx.dayCount : 0;
    if (tall) {
        const int top = currentBottom + 18;
        dottedLine(m, top - 8, Wd - m, top - 8, CAL_BLACK, 1, 3);
        const int nf = nfcP > 0 ? nfcP : 1;
        const int colW = (Wd - 2 * m) / nf, dIcon = 56, step = 20;
        for (int i = 1; i <= nfcP; i++) {
            const int cx = m + (i - 1) * colW + colW / 2;
            char lab[8];
            if (i == 1) snprintf(lab, sizeof lab, "明天");
            else if (i == 2) snprintf(lab, sizeof lab, "后天");
            else {
                int wd = weatherWeekday(g_wx.days[i].date);
                snprintf(lab, sizeof lab, "周%s", wd >= 0 ? CAL_WEEKDAY[wd] : "--");
            }
            print(CAL_zh16, lab, centeredX(CAL_zh16, lab, cx), top + CAL_zh16.ascent + 2, CAL_BLACK);
            const int iy = top + CAL_zh16.ascent + 12;
            drawWeatherIcon(wwoKind(g_wx.dayCode[i]), true, cx - dIcon / 2, iy, dIcon);
            snprintf(s, sizeof s, "%d~%d℃", g_wx.days[i].tmin, g_wx.days[i].tmax);
            const int ry = iy + dIcon + 20;
            print(CAL_zh16, s, centeredX(CAL_zh16, s, cx), ry, CAL_BLACK);
            if (g_wx.days[i].pop >= 10)
                snprintf(s, sizeof s, "%s %d%%", g_wx.days[i].text, g_wx.days[i].pop);
            else
                snprintf(s, sizeof s, "%s", g_wx.days[i].text);
            print(CAL_zh16, s, centeredX(CAL_zh16, s, cx), ry + step - 4, CAL_BLACK);
            if (i > 1)
                for (int yy = top; yy <= ry + step; yy += 4) vline(m + (i - 1) * colW, yy, 1, CAL_BLACK);
            forecastBottom = ry + step;
        }
    } else {
        const int fx0 = 410;
        const int nf = nfcP > 0 ? nfcP : 1;
        const int colW = (Wd - m - fx0) / nf;
        for (int i = 1; i <= nfcP; i++) {
            const int cx = fx0 + (i - 1) * colW + colW / 2;
            char lab[8];
            if (i == 1) snprintf(lab, sizeof lab, "明天");
            else if (i == 2) snprintf(lab, sizeof lab, "后天");
            else {
                int wd = weatherWeekday(g_wx.days[i].date);
                snprintf(lab, sizeof lab, "周%s", wd >= 0 ? CAL_WEEKDAY[wd] : "--");
            }
            print(CAL_zh16, lab, centeredX(CAL_zh16, lab, cx), curTop + CAL_zh16.ascent + 2, CAL_BLACK);
            drawWeatherIcon(wwoKind(g_wx.dayCode[i]), true, cx - 32, curTop + 24, 64);
            snprintf(s, sizeof s, "%d~%d℃", g_wx.days[i].tmin, g_wx.days[i].tmax);
            const int ry = curTop + 24 + 64 + 22;
            print(CAL_zh16, s, centeredX(CAL_zh16, s, cx), ry, CAL_BLACK);
            if (g_wx.days[i].pop >= 10)
                snprintf(s, sizeof s, "%s %d%%", g_wx.days[i].text, g_wx.days[i].pop);
            else
                snprintf(s, sizeof s, "%s", g_wx.days[i].text);
            print(CAL_zh16, s, centeredX(CAL_zh16, s, cx), ry + 16, CAL_BLACK);
            if (i > 1)   // dotted vertical separator
                for (int yy = curTop; yy <= curTop + 170; yy += 4) vline(fx0 + (i - 1) * colW, yy, 1, CAL_BLACK);
        }
    }

    // ── 24 小时图表（底部）：降水柱 + 气温曲线 ──
    const int chartTop = (tall ? forecastBottom + 10 : max(currentBottom, curTop + 176)) + 16;
    const int y1 = Hd - 10;
    rect(m, chartTop - 8, Wd - m, chartTop - 7, CAL_BLACK);
    const int labelH = 14, valueH = 16, barsH = 40, gap = 6, thick = 2;
    const int barsBottom = y1 - labelH - 2;
    const int popTop = barsBottom - barsH - 3 - CAL_zh16.ascent;
    const int lineBottom = popTop - 3 - (gap + CAL_zh16.ascent + thick);
    const int lineTop = chartTop + 18 + valueH;

    // 图例（右上）："降水概率(%)" + 3 个色块（100/66/33）+ "气温(℃)" + 线点
    {
        const int lb = chartTop + CAL_zh16.ascent + 2;
        const char *ltx = "降水概率(%)";
        int lx = Wd - m - width(CAL_zh16, ltx);
        print(CAL_zh16, ltx, lx, lb, CAL_BLACK);
        const int sw = 8, sh = 12;
        for (int k = 3; k >= 1; k--) {   // k=3 -> 100%, k=2 -> 66%, k=1 -> 33%
            lx -= sw + (k == 3 ? 4 : 0);
            if (k == 3) {
                rect(lx, lb - sh + 1, lx + sw, lb + 1, CAL_RED);
            } else if (k == 2) {         // orange = yellow base + red checker
                rect(lx, lb - sh + 1, lx + sw, lb + 1, CAL_YELLOW);
                for (int yy = lb - sh + 2; yy <= lb; yy += 2)
                    for (int xx = lx + ((yy & 1) ? 1 : 0); xx < lx + sw; xx += 2) set(xx, yy, CAL_RED);
            } else {
                rect(lx, lb - sh + 1, lx + sw, lb + 1, CAL_YELLOW);
            }
        }
        frameRect(lx, lb - sh + 1, lx + 3 * sw, lb + 1, CAL_BLACK);   // outline only
        const char *tl = "气温(℃)";
        lx -= 16 + width(CAL_zh16, tl);
        print(CAL_zh16, tl, lx, lb, CAL_BLACK);
        rect(lx - 24, lb - 4, lx - 4, lb - 2, CAL_BLACK);
        fillCircle(lx - 14, lb - 3, 3, CAL_BLACK);
    }

    if (g_wx.hCount >= 2) {
        const int x0 = m, x1 = Wd - m, padX = 20;
        const int n = g_wx.hCount;
        int tMin = g_wx.hTemp[0], tMax = g_wx.hTemp[0];
        for (int i = 1; i < n; i++) {
            if (g_wx.hTemp[i] < tMin) tMin = g_wx.hTemp[i];
            if (g_wx.hTemp[i] > tMax) tMax = g_wx.hTemp[i];
        }
        const int span = (tMax - tMin) < 4 ? 4 : (tMax - tMin);
        const float stepf = (float)(x1 - x0 - 2 * padX) / (n - 1);
        auto px = [&](int i) { return x0 + padX + jsRound(i * stepf); };
        auto py = [&](int v) {
            return lineBottom - jsRound(((float)(v - tMin) / span) * (lineBottom - lineTop));
        };
        // 曲线在像素 x 处的 y（线性插值），-9999 = 超出范围
        auto curveY = [&](int xx) {
            float f = (float)(xx - x0 - padX) / stepf;
            if (f < 0 || f > n - 1) return -9999;
            int k = f >= n - 1 ? n - 2 : (int)f;
            return jsRound(py(g_wx.hTemp[k]) + (py(g_wx.hTemp[k + 1]) - py(g_wx.hTemp[k])) * (f - k));
        };

        // 降水柱：popTone 颜色 + 黑色边框 + 每根柱上方数字
        const int barW = (int)stepf - 2 > 2 ? (int)stepf - 2 : 2;
        int lastRight = -1000000;
        for (int i = 0; i < n; i++) {
            int p = g_wx.hPop[i];
            int h = p > 0 ? max(1, jsRound((p * barsH) / 100)) : 0;
            int bxp = px(i) - barW / 2;
            if (h > 0) {
                if (p >= 100) rect(bxp, barsBottom - h, bxp + barW, barsBottom, CAL_RED);
                else if (p >= 50) {         // orange = yellow + red checker
                    rect(bxp, barsBottom - h, bxp + barW, barsBottom, CAL_YELLOW);
                    for (int yy = barsBottom - h; yy < barsBottom; yy += 2)
                        for (int xx = bxp + ((yy & 1) ? 1 : 0); xx < bxp + barW; xx += 2) set(xx, yy, CAL_RED);
                } else rect(bxp, barsBottom - h, bxp + barW, barsBottom, CAL_YELLOW);
                frameRect(bxp, barsBottom - h, bxp + barW, barsBottom, CAL_BLACK);   // outline
            }
            snprintf(s, sizeof s, "%d", p);
            int nx = centeredX(CAL_zh16, s, px(i));
            if (nx <= lastRight + 1) continue;
            lastRight = print(CAL_zh16, s, nx, barsBottom - h - 3, CAL_BLACK);
        }
        rect(x0, barsBottom, x1, barsBottom + 1, CAL_BLACK);

        // 气温曲线
        for (int i = 0; i + 1 < n; i++) {
            int ax = px(i), ay = py(g_wx.hTemp[i]), bx = px(i + 1), by = py(g_wx.hTemp[i + 1]);
            int ddx = bx > ax ? bx - ax : ax - bx, ddy = by > ay ? by - ay : ay - by;
            int nn = ddx > ddy ? ddx : ddy;
            for (int k = 0; k <= nn; k++) {
                int xx = ax + jsRound((float)((bx - ax) * k) / nn);
                int yy = ay + jsRound((float)((by - ay) * k) / nn);
                rect(xx, yy, xx + thick, yy + thick, CAL_BLACK);
            }
        }
        // 每 3 小时一个点 + 标签（第一个 = 现在），标签避开曲线
        const int every = 3;
        for (int i = 0; i < n; i += every) {
            int x = px(i), y = py(g_wx.hTemp[i]);
            fillCircle(x, y, 3, i == 0 ? CAL_RED : CAL_BLACK);
            snprintf(s, sizeof s, "%d°", g_wx.hTemp[i]);
            int half = width(CAL_zh16, s) / 2 + 1;
            int top = y, bottom = y;
            for (int xx = x - half; xx <= x + half; xx++) {
                int yy = curveY(xx);
                if (yy >= 0) { if (yy < top) top = yy; if (yy > bottom) bottom = yy; }
            }
            bool below = y - top > 10;
            int vy = below ? bottom + gap + CAL_zh16.ascent + thick : top - gap;
            print(CAL_zh16, s, centeredX(CAL_zh16, s, x), vy, i == 0 ? CAL_RED : CAL_BLACK);
            if (i == 0)
                print(CAL_zh16, "现在", centeredX(CAL_zh16, "现在", x), y1 - 2, CAL_RED);
            else {
                snprintf(s, sizeof s, "%d时", g_wx.hHour[i]);
                print(CAL_zh16, s, centeredX(CAL_zh16, s, x), y1 - 2, CAL_BLACK);
            }
        }
    }
}

// ── moon phase + almanac (原版 almanac.ts 布局) ──────────────

// 在 (cx, cy) 画半径 r 的亮月：亮部黄色、暗部黑色、陨石坑用更深的点、
// 黑色描边。服务端抖动循环的 2bpp 移植。
static void drawMoon2bpp(int cx, int cy, int r, double age) {
    const double phase = 2 * M_PI * age / SYNODIC_DAYS;
    const double k = cos(phase);
    const bool waxing = age < SYNODIC_DAYS / 2;
    const float cr[5][3] = {{-0.35f, -0.30f, 0.18f}, {0.25f, 0.10f, 0.22f}, {-0.10f, 0.45f, 0.14f},
                            {0.45f, -0.40f, 0.10f}, {-0.50f, 0.20f, 0.09f}};
    for (int yy = -r; yy <= r; yy++) {
        double w = sqrt((double)max(0, r * r - yy * yy));
        for (int xx = (int)-ceil(w); xx <= (int)w; xx++) {
            if (xx * xx + yy * yy > r * r) continue;
            const bool lit = waxing ? xx > w * k : xx < -w * k;
            uint32_t h = (uint32_t)((cx + xx) * 374761393u + (cy + yy) * 668265263u);
            if (!lit) {
                // 暗面：72% 黑色抖动（原版 [[Black, 0.72]]）
                if (((h >> 16) & 0xFFFF) < (uint32_t)(0.72 * 65535.0)) set(cx + xx, cy + yy, CAL_BLACK);
                continue;
            }
            bool crater = false;
            for (int i = 0; i < 5; i++) {
                double dx = (double)xx / r - cr[i][0], dy = (double)yy / r - cr[i][1];
                if (dx * dx + dy * dy < cr[i][2] * cr[i][2]) { crater = true; break; }
            }
            // 亮面：黄色 0.9，陨石坑用更浅的黄色 0.55（原版 almanac.ts:63）
            double share = crater ? 0.55 : 0.90;
            if (((h >> 16) & 0xFFFF) < (uint32_t)(share * 65535.0)) set(cx + xx, cy + yy, CAL_YELLOW);
        }
    }
    for (int a = 0; a < 720; a++) {
        double t = (a / 720.0) * 2 * M_PI;
        set((int)jsRound(cx + cos(t) * r), (int)jsRound(cy + sin(t) * r), CAL_BLACK);
    }
}

static void drawAlmanacMode(const CalTarget &t) {
    const int Wd = uprightW(t), Hd = uprightH(t);
    const int m = 20, split = 330;
    int32_t v = dmTodayYmd();
    const int y = (int)(v / 10000), mo = (int)(v / 100 % 100), d = (int)(v % 100);
    LunarDay lunar = calLunarOf(y, mo, d);
    AlmanacLocal alm = almanacLocal(y, mo, d);
    double age, lit;
    moonPhaseOf(y, mo, d, &age, &lit);
    int fullDays, newDays;
    moonNextEvents(y, mo, d, &fullDays, &newDays);
    (void)lunar;   /* 农历数据已并入 almanacLocal；保留取值以便日界调试 */
    char s[64];
    int px, pb;
    const bool tall = Hd > Wd;   // used by the header offset below

    // header: 月相·黄历 + 日期 + 电池
    print(CAL_zh16, "月相·黄历", m + (tall ? 4 : 2), 36, CAL_BLACK);
    snprintf(s, sizeof s, "%d月%d日 周%s", mo, d, CAL_WEEKDAY[calWeekdayOf(y, mo, d)]);
    print(CAL_zh16, s, Wd - m - 64 - width(CAL_zh16, s), 36, CAL_BLACK);
    drawBattery(Wd - m - 10, 26, batVolts());
    rect(m, 48, Wd - m, 49, CAL_BLACK);

    // ── 月亮 + 文字：竖屏 = 顶部横带（月亮在左、文字在右），
    //    almanac full width below (原版 almanac.ts:98-121) ──
    const int textH = 40 + 26 * 3;
    const int availH = Hd - 48 - 24;
    const int bandH = tall ? (int)jsRound((Hd - 48) * 0.34) : 0;
    int r, top, mcx;
    if (tall) {
        r = min((Wd / 2 - m) / 2 - 12, (bandH - 24) / 2);
        if (r < 40) r = 40;
        top = 48 + bandH / 2 - r;
        mcx = m + (Wd / 2 - m) / 2;
    } else {
        r = min((split - m) / 2 - 16, (availH - textH - 20) / 2);
        if (r < 40) r = 40;
        top = 48 + (availH - (2 * r + textH)) / 2 + 12;
        mcx = (m + split) / 2;
    }
    const int mcy = top + r;
    drawMoon2bpp(mcx, mcy, r, age);
    const char *name = moonPhaseName(age);
    if (tall) {
        const int tcx = (int)(Wd * 3 / 4);   // text column right of the moon
        const int linesN = 4;                // 月名 + 月龄/照亮 + 新月/满月
        int ty = 48 + (bandH - (CAL_zh16.ascent + linesN * 26)) / 2 + CAL_zh16.ascent;
        print(CAL_zh16, name, centeredX(CAL_zh16, name, tcx), ty, CAL_RED);
        ty += 26;
        snprintf(s, sizeof s, "月龄 %.1f 天", age);
        print(CAL_zh16, s, centeredX(CAL_zh16, s, tcx), ty, CAL_BLACK);
        ty += 26;
        snprintf(s, sizeof s, "照亮 %d%%", (int)(lit * 100 + 0.5));
        print(CAL_zh16, s, centeredX(CAL_zh16, s, tcx), ty, CAL_BLACK);
        ty += 26;
        int fy, fm, fd2;
        if (newDays <= fullDays) {
            calCivil(calDayNumber(y, mo, d) + newDays, &fy, &fm, &fd2);
            snprintf(s, sizeof s, "新月 %d月%d日（%d天后）", fm, fd2, newDays);
            print(CAL_zh16, s, centeredX(CAL_zh16, s, tcx), ty, CAL_BLACK);
            ty += 26;
            calCivil(calDayNumber(y, mo, d) + fullDays, &fy, &fm, &fd2);
            snprintf(s, sizeof s, "满月 %d月%d日（%d天后）", fm, fd2, fullDays);
            print(CAL_zh16, s, centeredX(CAL_zh16, s, tcx), ty, CAL_BLACK);
        } else {
            calCivil(calDayNumber(y, mo, d) + fullDays, &fy, &fm, &fd2);
            snprintf(s, sizeof s, "满月 %d月%d日（%d天后）", fm, fd2, fullDays);
            print(CAL_zh16, s, centeredX(CAL_zh16, s, tcx), ty, CAL_BLACK);
            ty += 26;
            calCivil(calDayNumber(y, mo, d) + newDays, &fy, &fm, &fd2);
            snprintf(s, sizeof s, "新月 %d月%d日（%d天后）", fm, fd2, newDays);
            print(CAL_zh16, s, centeredX(CAL_zh16, s, tcx), ty, CAL_BLACK);
        }
        dottedLine(m, 48 + bandH, Wd - m, 48 + bandH, CAL_BLACK, 1, 3);
    } else {
        print(CAL_zh16, name, centeredX(CAL_zh16, name, mcx), mcy + r + 30, CAL_RED);
        int ty = mcy + r + 30 + 26;
        snprintf(s, sizeof s, "月龄 %.1f 天 · 照亮 %d%%", age, (int)(lit * 100 + 0.5));
        print(CAL_zh16, s, centeredX(CAL_zh16, s, mcx), ty, CAL_BLACK);
        ty += 26;
        int fy, fm, fd2;
        if (newDays <= fullDays) {
            calCivil(calDayNumber(y, mo, d) + newDays, &fy, &fm, &fd2);
            snprintf(s, sizeof s, "新月 %d月%d日（%d天后）", fm, fd2, newDays);
            print(CAL_zh16, s, centeredX(CAL_zh16, s, mcx), ty, CAL_BLACK);
            ty += 26;
            calCivil(calDayNumber(y, mo, d) + fullDays, &fy, &fm, &fd2);
            snprintf(s, sizeof s, "满月 %d月%d日（%d天后）", fm, fd2, fullDays);
            print(CAL_zh16, s, centeredX(CAL_zh16, s, mcx), ty, CAL_BLACK);
        } else {
            calCivil(calDayNumber(y, mo, d) + fullDays, &fy, &fm, &fd2);
            snprintf(s, sizeof s, "满月 %d月%d日（%d天后）", fm, fd2, fullDays);
            print(CAL_zh16, s, centeredX(CAL_zh16, s, mcx), ty, CAL_BLACK);
            ty += 26;
            calCivil(calDayNumber(y, mo, d) + newDays, &fy, &fm, &fd2);
            snprintf(s, sizeof s, "新月 %d月%d日（%d天后）", fm, fd2, newDays);
            print(CAL_zh16, s, centeredX(CAL_zh16, s, mcx), ty, CAL_BLACK);
        }
    }

    // ── 黄历：竖屏 = 横带下方全宽、垂直居中；横屏 = 右列，与月亮块对齐 ──
    if (tall)
        dottedLine(m, 48 + bandH, Wd - m, 48 + bandH, CAL_BLACK, 1, 3);
    else
        dottedLine(split + 10, 48 + 14, split + 10, Hd - 14, CAL_BLACK, 1, 3);
    const int x0 = tall ? m : split + 30, x1 = Wd - m, cw = x1 - x0;
    char gzS[96];
    snprintf(gzS, sizeof gzS, "%s年 %s月 %s日 · 属%s", alm.yearGanZhi, alm.monthGanZhi,
             alm.dayGanZhi, alm.zodiac);
    int gzLines = max(1, (width(CAL_zh16, gzS) + cw - 1) / cw);
    int yiLines = max(1, (width(CAL_zh16, alm.yi) + (cw - 32) - 1) / (cw - 32));
    int jiLines = max(1, (width(CAL_zh16, alm.ji) + (cw - 32) - 1) / (cw - 32));
    const int yiH = max(2 * 11, yiLines * 20 + 16), jiH = max(2 * 11, jiLines * 20 + 16);
    const int usedH = 22 + gzLines * 15 + yiH + 10 + jiH + 10 + 5 * 15 + 4 * 4 + 10;
    int yy;
    if (tall)
        yy = 48 + bandH + 10 + max(0, (Hd - 10 - (48 + bandH + 10) - usedH) / 2);
    else
        yy = top;   // landscape: the detail rows start level with the moon's top edge
    // 农历 + 星期
    const int b1 = yy + CAL_zh16.ascent + 2;
    int tx = print(CAL_zh16, "农历", x0, b1, CAL_BLACK);
    tx = print(CAL_zh16, alm.lunar + 6, tx + 8, b1, CAL_RED);   // skip the 6-byte "农历" prefix
    snprintf(s, sizeof s, "星期%s", CAL_WEEKDAY[calWeekdayOf(y, mo, d)]);
    print(CAL_zh16, s, tx + 10, b1, CAL_BLACK);
    yy = b1 + 12;
    // 干支
    snprintf(s, sizeof s, "%s年 %s月 %s日 · 属%s", alm.yearGanZhi, alm.monthGanZhi,
             alm.dayGanZhi, alm.zodiac);
    yy = printWrap(CAL_zh16, s, x0, yy + CAL_zh16.ascent + 2, cw, 15, CAL_BLACK, false);
    // 宜 / 忌
    const int r2 = 11;
    const int textX = x0 + 2 * r2 + 10;
    const char *items[2] = {alm.yi, alm.ji};
    const int fills[2] = {CAL_RED, CAL_BLACK};
    const char *labels[2] = {"宜", "忌"};
    for (int k = 0; k < 2; k++) {
        const int by = yy + r2;
        fillCircle(x0 + r2, by, r2, fills[k]);
        centeredAt(CAL_zh16, labels[k], x0 + r2, by, &px, &pb);
        print(CAL_zh16, labels[k], px, pb, CAL_WHITE);
        int pb2;
        centeredAt(CAL_zh16, "宜", 0, by, &px, &pb2);
        int yEnd = printWrap(CAL_zh16, items[k], textX, pb2, cw - 32, 20, CAL_BLACK, false);
        yy = max(by + r2, yEnd - 4) + 10;
    }
    dottedLine(x0, yy, x1, yy, CAL_BLACK, 1, 3);
    yy += 10;
    // 冲煞 / 吉神 / 值神 / 纳音 / 彭祖
    struct { const char *lab; char val[72]; } rows[5];
    snprintf(rows[0].val, sizeof rows[0].val, "冲%s 煞%s", alm.chong, alm.sha);
    snprintf(rows[1].val, sizeof rows[1].val, "喜神%s 福神%s 财神%s", alm.xi, alm.fu, alm.cai);
    snprintf(rows[2].val, sizeof rows[2].val, "%s（%s） 建除 %s 星宿 %s（%s）",
             alm.tianShen, alm.tianShenJi ? "吉" : "凶", alm.jianChu, alm.xiu, alm.xiuJi ? "吉" : "凶");
    snprintf(rows[3].val, sizeof rows[3].val, "%s", alm.naYin);
    snprintf(rows[4].val, sizeof rows[4].val, "%s %s", alm.pengGan, alm.pengZhi);
    rows[0].lab = "冲煞"; rows[1].lab = "吉神"; rows[2].lab = "值神"; rows[3].lab = "纳音"; rows[4].lab = "彭祖";
    const int labW = width(CAL_zh16, "冲煞") + 8;
    for (int i = 0; i < 5; i++) {
        print(CAL_zh16, rows[i].lab, x0, yy + CAL_zh16.ascent + 2, CAL_RED);
        yy = printWrap(CAL_zh16, rows[i].val, x0 + labW, yy + CAL_zh16.ascent + 2, cw - labW, 15, CAL_BLACK, false);
        yy += 4;
    }
}

// ── market quotes (原版 market.ts: 腾讯行情 + 分钟图) ────────

struct MkQuote { String code, name; double price, prev, change, pct; String time; int decimals; };
static MkQuote g_mk[8];
static int g_mkCount = 0;
static double g_mkMin[241];
static int g_mkMinCount = 0;
static const char *g_mkErr = "";   // why the market mode is empty, shown on screen

static int mkDecimals(const String &priceS) {
    int p = priceS.indexOf('.');
    if (p < 0) return 2;
    int n = priceS.length() - p - 1;
    while (n > 0 && priceS[p + n] == '0') n--;
    if (n < 2) n = 2;
    if (n > 4) n = 4;
    return n;
}

static bool fetchMarket() {
    g_mkCount = 0;
    g_mkMinCount = 0;
    g_mkErr = "";
    String kv = dmGetParams();
    String txt = dmParam(kv, "market_codes");
    if (txt.length() == 0) {
        // 未配置代码：用配置页的示例列表，让该模式开箱即用（配置页保存后会覆盖）。
        // 注意：这里的 "\n" 是 C 语言换行转义（每个代码之间一个换行）——
        // 它不是要输入的文本；配置页用户按每行一个“代码 名称”填写。
        txt = "sh000001 上证指数\nsz399001 深证成指\nsh600519 贵州茅台\nhk00700 腾讯控股";
    }
    struct { char code[24]; char name[32]; } cfg[8];
    /* 行情代码只允许 [A-Za-z0-9]。配置文本里出现任何其它字节
       （名称污染进 code、GBK/UTF-8 乱码、全角符号等）都会让
       esp_http_client 解析 URL 失败（日志：Error parse url ...q=���?���?）。
       非法代码直接跳过，绝不让无效字节进入 URL。 */
    auto validCode = [](const String &c) -> bool {
        for (int i = 0; i < c.length(); i++) {
            char ch = c[i];
            if (!((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9')))
                return false;
        }
        return c.length() > 0;
    };
    /* 解析“代码 名称”列表。从每行行首提取连续 [A-Za-z0-9] 作为
       代码，其余部分（半角/全角空格、Tab 分隔符 + 名称）作为显示名。
       只认半角空格的 indexOf 会把“sh000001 上证指数”（中文输入法的
       全角空格分隔）整行当代码，被白名单拒绝 -> “未配置行情代码”退日历。 */
    auto parseList = [&](const String &t) -> int {
        int n = 0, at2 = 0;
        while (n < 8) {
            if (at2 >= (int)t.length()) break;   // parsed every line; don't loop on the empty tail
            int nl = t.indexOf('\n', at2);
            String line = nl < 0 ? t.substring(at2) : t.substring(at2, nl);
            line.trim();
            at2 = nl < 0 ? (int)t.length() : nl + 1;
            if (line.length() == 0 || line[0] == '#') continue;
            String code;
            int i = 0;
            for (; i < (int)line.length(); i++) {
                char ch = line[i];
                if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9'))
                    code += ch;
                else
                    break;
            }
            if (code.length() == 0 || !validCode(code)) {
                ESP_LOGW(TAG, "[MARKET] 跳过非法行情代码行: \"%s\"", line.c_str());
                continue;
            }
            strncpy(cfg[n].code, code.c_str(), sizeof cfg[n].code - 1);
            cfg[n].code[sizeof cfg[n].code - 1] = 0;
            cfg[n].name[0] = 0;
            if (i < (int)line.length()) {
                String nm = line.substring(i);
                /* 剥掉名称前导空白（半角空格/Tab；全角空格留给显示，无害） */
                while (nm.length() > 0 && (nm[0] == ' ' || nm[0] == '\t'))
                    nm = nm.substring(1);
                strncpy(cfg[n].name, nm.c_str(), sizeof cfg[n].name - 1);
                cfg[n].name[sizeof cfg[n].name - 1] = 0;
            }
            n++;
        }
        return n;
    };
    int nCfg = parseList(txt);
    if (nCfg == 0) {
        /* 配置的代码全部非法（配置里可能有非法字符/编码残留）。
           回退内置示例列表，保证行情模式可用；用户在配置页重新保存后覆盖。 */
        ESP_LOGW(TAG, "[MARKET] 行情代码全部非法，回退内置示例列表");
        nCfg = parseList("sh000001 上证指数\nsz399001 深证成指\nsh600519 贵州茅台\nhk00700 腾讯控股");
    }
    if (nCfg == 0) { g_mkErr = "行情未获取：配置页未填行情代码"; ESP_LOGW(TAG, "[MARKET] 未配置行情代码"); return false; }
    // 腾讯查询：sh/sz/bj/hk 小写，us/wh/fx 保留符号大写。
    // 解析返回数据时须用相同的规范化键（查询用的小写）。
    auto normCode = [](const String &c) -> String {
        String low = c;
        low.toLowerCase();   // case-insensitive prefix check
        if (c.length() > 2 && (low.startsWith("us") || low.startsWith("wh") || low.startsWith("fx"))) {
            String pre = c.substring(0, 2); pre.toLowerCase();
            String rest = c.substring(2); rest.toUpperCase();
            return pre + rest;
        }
        return low;   // A-shares / HK: all lower-case
    };
    String q;
    for (int i = 0; i < nCfg; i++) {
        String codeQ = normCode(cfg[i].code);
        if (i) q += ",";
        q += codeQ;
    }
    String body;
    // 刻意用明文 http：ESP32 与 qt.gtimg.cn 的 TLS 握手可能卡几分钟
    // （且无 [HTTP] 日志），而腾讯通过 http 提供同样的数据
    ESP_LOGI(TAG, "[MARKET] GET http://qt.gtimg.cn/q=%s", q.c_str());
    if (!fetchHttpText("http://qt.gtimg.cn/q=" + q, body, 12000)) { g_mkErr = "行情未获取：网络失败（行情接口）"; return false; }

    for (int i = 0; i < nCfg && g_mkCount < 8; i++) {
        String c = cfg[i].code;
        String pat = "v_" + normCode(c) + "=\"";
        int p = body.indexOf(pat);
        if (p < 0) { ESP_LOGW(TAG, "[MARKET] %s 无数据", c.c_str()); continue; }
        int start = p + pat.length();
        int end = body.indexOf('"', start);
        if (end < 0) continue;
        String seg = body.substring(start, end);
        String f[40];
        int nf = 0, a2 = 0;
        for (;;) {
            int t2 = seg.indexOf('~', a2);
            if (t2 < 0) { f[nf++] = seg.substring(a2); break; }
            f[nf++] = seg.substring(a2, t2);
            a2 = t2 + 1;
            if (nf >= 40) break;
        }
        if (nf < 5) continue;
        double price = atof(f[3].c_str());
        if (price <= 0) continue;
        bool fx = c.startsWith("wh") || c.startsWith("fx");
        MkQuote qq;
        qq.code = c;
        qq.name = cfg[i].name[0] ? cfg[i].name : c;   // Tencent names are GBK, so use the config name or the code
        qq.price = price;
        if (fx) {
            qq.prev = price - atof(f[12].c_str());
            qq.change = atof(f[12].c_str());
            qq.pct = atof(f[13].c_str());
            qq.time = f[5];
            qq.decimals = 4;
        } else {
            qq.prev = atof(f[4].c_str());
            qq.change = atof(f[31].c_str());
            qq.pct = atof(f[32].c_str());
            qq.time = f[30];
            qq.decimals = mkDecimals(f[3]);
        }
        g_mk[g_mkCount++] = qq;
    }
    if (g_mkCount == 0) { g_mkErr = "行情未获取：行情接口无数据"; return false; }

    // 主显示代码的分钟序列（仅 sh/sz/bj/hk）
    String c0 = g_mk[0].code;
    if (c0.startsWith("sh") || c0.startsWith("sz") || c0.startsWith("bj") || c0.startsWith("hk")) {
        String murl = "https://web.ifzq.gtimg.cn/appstock/app/minute/query?code=" + c0;
        String mbody;
        if (fetchHttpText(murl, mbody, 12000)) {
            int cp = mbody.indexOf(c0);
            if (cp >= 0) {
                int ap = mbody.indexOf("\"data\":[", cp);
                if (ap >= 0) {
                    int pos = ap + 8;
                    while (g_mkMinCount < 241) {
                        int q1 = mbody.indexOf('"', pos);
                        if (q1 < 0) break;
                        int q2 = mbody.indexOf('"', q1 + 1);
                        if (q2 < 0) break;
                        String row = mbody.substring(q1 + 1, q2);
                        int sp = row.indexOf(' ');
                        if (sp >= 0) {
                            double val = atof(row.substring(sp + 1).c_str());
                            if (val > 0) g_mkMin[g_mkMinCount++] = val;
                        }
                        pos = q2 + 1;
                    }
                }
            }
        }
    }
    return true;
}

// 画一个小实心三角形：向上（up=true，顶点在上）或向下，底边 y = `base`。
static void drawTriangle(int x, int base, int size, bool up, int ink) {
    for (int r = 0; r < size; r++) {
        int half = (int)(((up ? r : size - 1 - r) * size) / (2.0 * size) + 0.5);
        int yy = base - size + r;
        rect(x + size / 2 - half, yy, x + size / 2 + half + 1, yy + 1, ink);
    }
}

// 分钟走势图：昨收上方区域红色、下方黑色，昨收虚线，黑色折线。
// 服务端 sparkline() 的 2bpp 移植。
static void drawSparkline(double *pts, int n, double prev, int x0, int y0, int x1, int y1, int thick) {
    if (n < 2) return;
    double lo = prev, hi = prev;
    for (int i = 0; i < n; i++) { if (pts[i] < lo) lo = pts[i]; if (pts[i] > hi) hi = pts[i]; }
    double span = hi - lo;
    if (span < prev * 0.002) span = prev * 0.002;
    const int N = 241;
    const int denom = N - 1 > n - 1 ? N - 1 : n - 1;
    for (int i = 0; i + 1 < n; i++) {
        int pa = x0 + (int)(((x1 - x0) * i) / (double)denom + 0.5);
        int pb = x0 + (int)(((x1 - x0) * (i + 1)) / (double)denom + 0.5);
        double ya = y1 - ((pts[i] - lo) / span) * (y1 - y0);
        double yb = y1 - ((pts[i + 1] - lo) / span) * (y1 - y0);
        for (int x = pa; x < pb; x++) {
            double tt = (x - pa) / (double)(pb - pa > 1 ? pb - pa : 1);
            int yy = (int)(ya + (yb - ya) * tt + 0.5);
            int base = y1 - (int)(((prev - lo) / span) * (y1 - y0) + 0.5);
            int a = yy < base ? yy : base, b = yy < base ? base : yy;
            for (int y2 = a; y2 < b; y2++) set(x, y2, yy < base ? CAL_YELLOW : CAL_BLACK);  // 原版 fourColor: 黄=低于昨收
        }
    }
    const int baseY = y1 - (int)(((prev - lo) / span) * (y1 - y0) + 0.5);
    dottedLine(x0, baseY, x1, baseY, CAL_BLACK, 2, 3);
    for (int i = 0; i + 1 < n; i++) {
        int ax = x0 + (int)(((x1 - x0) * i) / (double)denom + 0.5);
        int ay = y1 - (int)(((pts[i] - lo) / span) * (y1 - y0) + 0.5);
        int bx = x0 + (int)(((x1 - x0) * (i + 1)) / (double)denom + 0.5);
        int by = y1 - (int)(((pts[i + 1] - lo) / span) * (y1 - y0) + 0.5);
        int k = abs(bx - ax) > abs(by - ay) ? abs(bx - ax) : abs(by - ay);
        if (k < 1) k = 1;
        for (int s2 = 0; s2 <= k; s2++) {
            int xx = ax + (int)(((bx - ax) * s2) / (double)k + 0.5);
            int yy2 = ay + (int)(((by - ay) * s2) / (double)k + 0.5);
            rect(xx, yy2, xx + thick, yy2 + thick, CAL_BLACK);
        }
    }
}

static void printNameFitted(const String &name, int x, int baseline, int maxW, int ink) {
    if (width(CAL_zh16, name.c_str()) <= maxW) { print(CAL_zh16, name.c_str(), x, baseline, ink); return; }
    String fit;
    const char *p = name.c_str();
    while (*p) {
        const char *q = p;
        nextCp(&q);
        String tmp = name.substring(0, (unsigned)(q - name.c_str()));
        if (width(CAL_zh16, tmp.c_str()) + width(CAL_zh16, "…") > maxW) break;
        fit = tmp;
        p = q;
    }
    print(CAL_zh16, fit.c_str(), x, baseline, ink);
    print(CAL_zh16, "…", x + width(CAL_zh16, fit.c_str()), baseline, ink);
}

static void drawMarketMode(const CalTarget &t) {
    const int Wd = uprightW(t), Hd = uprightH(t);
    const int m = 20;
    char s[64];

    // header: 行情 + 更新于（腾讯时间 YYYYMMDDHHMM）+ 日期 + 电池
    print(CAL_zh16, "行情", m + 6, 36, CAL_BLACK);
    if (g_mkCount > 0 && g_mk[0].time.length() >= 12) {
        String tm = g_mk[0].time;
        snprintf(s, sizeof s, "更新于 %s-%s %s:%s", tm.substring(4, 6).c_str(), tm.substring(6, 8).c_str(),
                 tm.substring(8, 10).c_str(), tm.substring(10, 12).c_str());
        print(CAL_zh16, s, m + width(CAL_zh16, "行情") + 12, 36, CAL_BLACK);
    }
    int32_t v = dmTodayYmd();
    int y = (int)(v / 10000), mo = (int)(v / 100 % 100), d = (int)(v % 100);
    snprintf(s, sizeof s, "%d月%d日 周%s", mo, d, CAL_WEEKDAY[calWeekdayOf(y, mo, d)]);
    print(CAL_zh16, s, Wd - m - 58 - width(CAL_zh16, s), 36, CAL_BLACK);
    drawBattery(Wd - m - 10, 26, batVolts());
    rect(m, 48, Wd - m, 49, CAL_BLACK);

    if (g_mkCount == 0) {
        const char *why = g_mkErr && g_mkErr[0] ? g_mkErr : "暂无行情（配置页填行情代码）";
        print(CAL_zh16, why, centeredX(CAL_zh16, why, Wd / 2.0), 150, CAL_BLACK);
        return;
    }

    // ── featured: name, big price, change triangle, change + %, prev close ──
    const bool tall = Hd > Wd;   // (原版 market.ts:89-94 图表位置分支)
    int yy = 48 + 40;
    print(CAL_zh16, g_mk[0].name.c_str(), m, yy - 17, CAL_BLACK);
    const int priceBase = yy + 79;   // 圆润大数字 1.5x≈76px 高，贴近名字下方
    const int ink0 = g_mk[0].change > 0 ? CAL_RED : CAL_BLACK;
    char priceS[24];
    snprintf(priceS, sizeof priceS, "%.*f", g_mk[0].decimals, g_mk[0].price);
    // 大价格：CAL_big72 圆润数字按小数倍缩放，".xx" 用 helvB18。
    // 横屏时涨跌幅行必须保持在分钟图（x≥420）左侧，
    // 所以缩小数字（1.5x→1.25x→1.0x）直到价格+小数放得下。
    char intS[16], decS[8];
    const char *dot = strchr(priceS, '.');
    int pe;
    if (dot) {
        int iLen = (int)(dot - priceS);
        memcpy(intS, priceS, iLen); intS[iLen] = 0;
        snprintf(decS, sizeof decS, ".%s", dot + 1);
        const int decW = width(CAL_helvB18, decS);
        float sc = 1.5f;
        if (!tall) {
            int totalW = (int)(iLen * 33 * sc) + decW + 6;
            while (sc > 1.0f && totalW > 233) { sc -= 0.25f; totalW = (int)(iLen * 33 * sc) + decW + 6; }
        }
        const int pe0 = printScaledF(CAL_big72, intS, m - 2, priceBase, ink0, sc);
        pe = print(CAL_helvB18, decS, pe0 + 6, priceBase, ink0);
    } else {
        const int pLen = (int)strlen(priceS);
        float sc = 1.5f;
        if (!tall) {
            int totalW = (int)(pLen * 33 * sc);
            while (sc > 1.0f && totalW > 233) { sc -= 0.25f; totalW = (int)(pLen * 33 * sc); }
        }
        pe = printScaledF(CAL_big72, priceS, m - 2, priceBase, ink0, sc);
    }
    const int tri = 14;
    drawTriangle(pe + 12, priceBase - 18, tri, g_mk[0].change >= 0, ink0);
    char chg[24];
    snprintf(chg, sizeof chg, "%+.2f  %+.2f%%", g_mk[0].change, g_mk[0].pct);
    print(CAL_zh16, chg, pe + 12 + tri + 8, priceBase - 16, ink0);
    snprintf(s, sizeof s, "昨收 %.*f", g_mk[0].decimals, g_mk[0].prev);
    print(CAL_zh16, s, pe + 12, priceBase + 4, CAL_BLACK);

    // 分钟图：横屏在价格右侧，竖屏在价格下方全宽
    // (原版 market.ts:89-94)
    const int chartY0 = tall ? priceBase + 18 : 48 + 22;
    const int chartY1 = tall ? priceBase + 110 : priceBase + 6;
    const int chartX0 = tall ? m : 420;
    if (g_mkMinCount > 1)
        drawSparkline(g_mkMin, g_mkMinCount, g_mk[0].prev, chartX0, chartY0, Wd - m, chartY1, 2);

    // ── 其余代码以表格形式列出 ──
    if (g_mkCount > 1) {
        const int tTop = (tall ? chartY1 : priceBase) + 30;
        rect(m, tTop, Wd - m, tTop + 1, CAL_BLACK);
        const int avail = Hd - tTop - 6;
        const int minRow = 36;
        int rest = g_mkCount - 1;
        int cols = rest > avail / minRow ? 2 : 1;
        int perCol = max(1, (rest + cols - 1) / cols);
        int rowH = max(minRow, min(64, avail / perCol));
        int colW = (Wd - 2 * m - (cols - 1) * 30) / cols;
        int rows = max(1, avail / rowH);
        for (int i = 0; i < rest && i < rows * cols; i++) {
            const int col = i / rows, row = i % rows;
            const int x0 = m + col * (colW + 30), x1 = x0 + colW;
            const int base = tTop + row * rowH + rowH / 2 + 8;
            const MkQuote &q = g_mk[i + 1];
            const int ink = q.change > 0 ? CAL_RED : CAL_BLACK;
            char pctS[16];
            snprintf(pctS, sizeof pctS, "%+.2f", q.pct);
            const int pctR = x1 - width(CAL_zh16, "%") - 1;
            const int pctW = width(CAL_zh16, "+10.00") + width(CAL_zh16, "%") + 1;
            print(CAL_zh16, pctS, pctR - width(CAL_zh16, pctS), base, ink);
            print(CAL_zh16, "%", pctR + 1, base, ink);
            const int tri2 = 10;
            drawTriangle(x1 - pctW - tri2 - 6, base - 2, tri2, q.change >= 0, ink);
            snprintf(priceS, sizeof priceS, "%.*f", q.decimals, q.price);
            const int priceR = x1 - pctW - tri2 - 22;
            print(CAL_helvB14, priceS, priceR - width(CAL_helvB14, priceS), base, CAL_BLACK);
            const int nameMaxW = priceR - width(CAL_helvB14, "00000.00") - x0 - 8;
            printNameFitted(q.name, x0, base, nameMaxW, CAL_BLACK);
            if (row < rows - 1 && i < rest - 1) {
                int ly = tTop + (row + 1) * rowH;
                dottedLine(x0, ly, x1, ly, CAL_BLACK, 1, 3);
            }
        }
    }
}

// ── show the configured mode ─────────────────────────────────

// HanInk 适配：月历模式。时间未校时
// 无法画日历，返回 false 让上层显示配网界面。
static bool showLocalCalendar(bool force) {
    (void)force;
    time_t now = time(nullptr);
    /* 时间未校时不返回 false（避免连锁触发「渲染失败→配网界面」——
       WiFi 已配好时 NTP 稍慢，显示配网界面会让用户误以为 WiFi 没配对）。
       改为打日志、跳过本次渲染，调度层会在 5 分钟内自动重试。 */
    if (now < 946684800L) {
        ESP_LOGW(TAG, "时间未校时，跳过月历渲染（稍后自动重试）");
        return true;
    }
    struct tm lt;
    localtime_r(&now, &lt);
    const int y = lt.tm_year + 1900, m = lt.tm_mon + 1, d = lt.tm_mday;
    return dmRenderFrame([=](const CalTarget &t) {
        calendarRender(t, y, m, d, batVolts());
    });
}

/* 最近一次「在线模式获取失败、降级为日历」的时间戳（秒）。
   调度层用它缩短重试间隔（5 分钟），避免断网瞬间失败后 60 分钟才重试。 */
static uint32_t s_degraded_at = 0;
void dmMarkDegraded(void)
{
    s_degraded_at = (uint32_t)time(NULL);
}
bool dmDegradedRecently(void)
{
    uint32_t now = (uint32_t)time(NULL);
    return now >= s_degraded_at && (now - s_degraded_at) < 300u;
}

bool dmShowCurrent(bool force) {
    resetBatteryCache();
    int mode = dmGetMode();
    if (mode == DM_WEATHER) {
        if (!fetchWeather()) {
            ESP_LOGW(TAG, "[设备模式] 天气获取失败，显示日历");
            s_degraded_at = (uint32_t)time(NULL);
            mode = DM_CALENDAR;
        }
    } else if (mode == DM_MARKET) {
        if (!fetchMarket()) { ESP_LOGW(TAG, "[设备模式] 行情获取失败，显示日历"); s_degraded_at = (uint32_t)time(NULL); mode = DM_CALENDAR; }
    } else if (mode == DM_DATE) {
        fetchWeather();   // best-effort: the date card's right column shows today's weather
    }

    if (mode == DM_CALENDAR) return showLocalCalendar(force);

    DrawFn fn = nullptr;
    switch (mode) {
        case DM_DATE: fn = drawDateMode; break;
        case DM_WEATHER: fn = drawWeatherMode; break;
        case DM_ALMANAC: fn = drawAlmanacMode; break;
        case DM_MARKET: fn = drawMarketMode; break;
        default: return showLocalCalendar(force);
    }
    if (!dmRenderFrame(fn)) return false;
    ESP_LOGI(TAG, "[设备模式] 模式 %d 已渲染", mode);
    return true;
}
