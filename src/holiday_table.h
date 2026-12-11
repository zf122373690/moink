// 从服务器下载的官方节假日安排（GET /api/holidays/<year>），离线日历使用。
// 纯 C++ 实现，宿主机测试（tools/calendar_test）与设备跑同一份代码。
//
// 一年的安排覆盖当年及其前一年的 12 月：holiday-cn 数据可能从那里开始
// （元旦从 12 月 31 日起），服务器也会显示这些天。
#pragma once
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static const int HOLIDAY_MAX_DAYS = 96;  // 一年大约 30~45 条

struct HolidayYear {
    int year;
    int count;                         // -1：未下载
    uint16_t days[HOLIDAY_MAX_DAYS];   // 距 (year-1)-12-01 的天数 | 0x8000 = 上班（班）
};

// 距 1970-01-01 的天数（现行公历）。
static inline long holidayDayNumber(int y, int m, int d) {
    y -= m <= 2;
    long era = (y >= 0 ? y : y - 399) / 400;
    long yoe = y - era * 400;
    long doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    return era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
}

// 解析服务器回复（"YYYYMMDD 1" = 放假，"YYYYMMDD 2" = 上班，每行一条），
// 把 `year` 的日程写入 `out`；返回天数（范围外的行跳过）。
static inline int holidayParse(const char *text, int year, uint16_t *out, int max) {
    const long first = holidayDayNumber(year - 1, 12, 1), last = holidayDayNumber(year, 12, 31);
    int n = 0;
    while (*text && n < max) {
        long ymd;
        int kind;
        if (sscanf(text, "%ld %d", &ymd, &kind) == 2 && (kind == 1 || kind == 2)) {
            int y = (int)(ymd / 10000), m = (int)(ymd / 100 % 100), d = (int)(ymd % 100);
            long dn = m >= 1 && m <= 12 && d >= 1 && d <= 31 ? holidayDayNumber(y, m, d) : -1;
            if (dn >= first && dn <= last) out[n++] = (uint16_t)((dn - first) | (kind == 2 ? 0x8000 : 0));
        }
        const char *nl = strchr(text, '\n');
        if (!nl) break;
        text = nl + 1;
    }
    return n;
}

// 1 = 放假，2 = 上班，0 = 都不是，-1 = 该日期不在本安排内。
static inline int holidayFind(const HolidayYear *h, int y, int m, int d) {
    if (!h || h->count < 0) return -1;
    long k = holidayDayNumber(y, m, d) - holidayDayNumber(h->year - 1, 12, 1);
    if (k < 0 || k > holidayDayNumber(h->year, 12, 31) - holidayDayNumber(h->year - 1, 12, 1)) return -1;
    for (int i = 0; i < h->count; i++)
        if ((h->days[i] & 0x7FFF) == k) return (h->days[i] & 0x8000) ? 2 : 1;
    return 0;
}

// 取该天的状态：下载的日程（`downloaded(year)`：当年那份，或 nullptr）
// 与内置表（`bundled`，-1 = 该年不在表内）：优先下一年份的日程
// （它的 12 月天数），再当年自己的，最后内置表。
static inline int holidayCombined(int y, int m, int d, const HolidayYear *(*downloaded)(int year),
                                  int (*bundled)(int year, int month, int day)) {
    int r = holidayFind(downloaded(y + 1), y, m, d);
    if (r > 0) return r;
    r = holidayFind(downloaded(y), y, m, d);
    if (r >= 0) return r;
    return bundled ? bundled(y, m, d) : -1;
}
