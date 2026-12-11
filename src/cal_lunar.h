// 离线界面共用的日历日期辅助：公历日数计算（现行公历）、星期 / ISO 周、
// 农历日期（内置表）、节气、节日和日干支。从 calendar_render.cpp 抽出
// （data/calendar.ts）。
#pragma once
#include <stdbool.h>
#include <stdint.h>

struct LunarDay { int month, day; bool leap; int year; const char *jieqi; };

extern const char *const CAL_WEEKDAY[7];   // "日".."六"
extern const char *const CAL_LUNAR_MONTH[13];  // "" 正月..腊月
extern const char *const CAL_LUNAR_DATE[31];   // "" 初一..三十
extern const char *const CAL_GAN[10];
extern const char *const CAL_ZHI[12];
extern const char *const CAL_ZODIAC[12];

// 距 1970-01-01 的天数（现行公历）
long calDayNumber(int y, int m, int d);
void calCivil(long z, int *y, int *m, int *d);
int calWeekdayOf(int y, int m, int d);   // 0 = Sunday
int calDaysInMonth(int y, int m);
int calIsoWeek(int y, int m, int d);

// 某天的农历日期；是节气日时 jieqi 有值（仅内置年份）。
LunarDay calLunarOf(int y, int m, int d);
// 0..59，作为 GAN / ZHI 的下标。
int calDayGanZhiIndex(int year, int month, int day);
// 当天的节日 / 节气名（没有则为 ""）。
const char *calFestivalOf(int year, int month, int day, const LunarDay &l);
