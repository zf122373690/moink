// 日历日期辅助函数（见 cal_lunar.h）。
#include "cal_lunar.h"
#include "calendar_data.h"
#include <string.h>

const char *const CAL_WEEKDAY[] = {"日", "一", "二", "三", "四", "五", "六"};
const char *const CAL_LUNAR_MONTH[] = {"", "正月", "二月", "三月", "四月", "五月", "六月", "七月", "八月", "九月", "十月", "冬月", "腊月"};
const char *const CAL_LUNAR_DATE[] = {"", "初一", "初二", "初三", "初四", "初五", "初六", "初七", "初八", "初九", "初十",
    "十一", "十二", "十三", "十四", "十五", "十六", "十七", "十八", "十九", "二十",
    "廿一", "廿二", "廿三", "廿四", "廿五", "廿六", "廿七", "廿八", "廿九", "三十"};
const char *const CAL_GAN[] = {"甲", "乙", "丙", "丁", "戊", "己", "庚", "辛", "壬", "癸"};
const char *const CAL_ZHI[] = {"子", "丑", "寅", "卯", "辰", "巳", "午", "未", "申", "酉", "戌", "亥"};
const char *const CAL_ZODIAC[] = {"鼠", "牛", "虎", "兔", "龙", "蛇", "马", "羊", "猴", "鸡", "狗", "猪"};

// 距 1970-01-01 的天数（现行公历）
long calDayNumber(int y, int m, int d) {
    y -= m <= 2;
    long era = (y >= 0 ? y : y - 399) / 400;
    long yoe = y - era * 400;
    long doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    long doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

void calCivil(long z, int *y, int *m, int *d) {
    z += 719468;
    long era = (z >= 0 ? z : z - 146096) / 146097;
    long doe = z - era * 146097;
    long yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    long doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    long mp = (5 * doy + 2) / 153;
    *d = (int)(doy - (153 * mp + 2) / 5 + 1);
    *m = (int)(mp < 10 ? mp + 3 : mp - 9);
    *y = (int)(yoe + era * 400 + (*m <= 2));
}

int calWeekdayOf(int y, int m, int d) { return (int)(((calDayNumber(y, m, d) % 7) + 11) % 7); }  // 0 = Sunday

int calDaysInMonth(int y, int m) {
    static const int D[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    bool leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
    return m == 2 && leap ? 29 : D[m - 1];
}

int calIsoWeek(int y, int m, int d) {
    long dn = calDayNumber(y, m, d);
    int dow = calWeekdayOf(y, m, d);
    if (dow == 0) dow = 7;
    long th = dn + 4 - dow;
    int ty, tm, td;
    calCivil(th, &ty, &tm, &td);
    return (int)((th - calDayNumber(ty, 1, 1)) / 7 + 1);
}

LunarDay calLunarOf(int y, int m, int d) {
    LunarDay l = {0, 0, false, 0, ""};
    long k = calDayNumber(y, m, d) - CAL_EPOCH_DAY;
    int lo = 0, hi = CAL_LUNAR_MONTH_COUNT - 1, at = -1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (CAL_LUNAR_MONTHS[mid].start <= k) { at = mid; lo = mid + 1; } else hi = mid - 1;
    }
    if (at < 0 || y > CAL_LAST_YEAR) return l;  // outside the bundled years
    const CalLunarMonth &e = CAL_LUNAR_MONTHS[at];
    l.month = e.month & 0x7F;
    l.leap = (e.month & 0x80) != 0;
    l.day = (int)(k - e.start + 1);
    l.year = 2000 + e.year;
    if (y >= CAL_FIRST_YEAR && y <= CAL_LAST_YEAR) {
        const uint8_t *row = CAL_TERM_DAYS[y - CAL_FIRST_YEAR];
        if (row[(m - 1) * 2] == d) l.jieqi = CAL_TERM_NAMES[(m - 1) * 2];
        else if (row[(m - 1) * 2 + 1] == d) l.jieqi = CAL_TERM_NAMES[(m - 1) * 2 + 1];
    }
    return l;
}

int calDayGanZhiIndex(int year, int month, int day) {
    int a = (14 - month) / 12, y = year + 4800 - a, m = month + 12 * a - 3;
    long jd = day + (153 * m + 2) / 5 + 365L * y + y / 4 - y / 100 + y / 400 - 32045;
    return (int)((jd - 11 + 60000000) % 60);
}

const char *calFestivalOf(int year, int month, int day, const LunarDay &l) {
    static const struct { int m, d; const char *name; } LUNAR_F[] = {
        {1, 1, "春节"}, {1, 15, "元宵节"}, {2, 2, "龙抬头"}, {5, 5, "端午节"}, {7, 7, "七夕节"}, {7, 15, "中元节"},
        {8, 15, "中秋节"}, {9, 9, "重阳节"}, {10, 1, "寒衣节"}, {12, 8, "腊八节"}, {12, 30, "除夕"}};
    static const struct { int m, d; const char *name; } SOLAR_F[] = {
        {1, 1, "元旦节"}, {2, 14, "情人节"}, {3, 8, "妇女节"}, {3, 12, "植树节"}, {4, 1, "愚人节"},
        {5, 1, "劳动节"}, {5, 4, "青年节"}, {6, 1, "儿童节"}, {7, 1, "建党节"}, {8, 1, "建军节"},
        {9, 10, "教师节"}, {10, 1, "国庆节"}, {11, 1, "万圣节"}, {12, 24, "平安夜"}, {12, 25, "圣诞节"}};
    if (!l.leap) {
        for (auto &f : LUNAR_F) if (f.m == l.month && f.d == l.day) return f.name;
        if (l.month == 12 && l.day == 29) {  // 除夕 when the 12th month has 29 days
            int ny, nm, nd;
            calCivil(calDayNumber(year, month, day) + 1, &ny, &nm, &nd);
            LunarDay n = calLunarOf(ny, nm, nd);
            if (n.month == 1 && n.day == 1 && !n.leap) return "除夕";
        }
    }
    int wd = calWeekdayOf(year, month, day);
    if (month == 5 && wd == 0 && day >= 8 && day <= 14) return "母亲节";
    if (month == 6 && wd == 0 && day >= 15 && day <= 21) return "父亲节";
    if (month == 11 && wd == 4 && day >= 22 && day <= 28) return "感恩节";
    for (auto &f : SOLAR_F) if (f.m == month && f.d == day) return f.name;
    if (strcmp(l.jieqi, "清明") == 0) return "清明节";
    return "";
}
