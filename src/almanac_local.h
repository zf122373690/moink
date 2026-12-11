// 本地黄历表 + 月相：全部推算都是查表 + 简单运算，设备可完全离线工作。
#pragma once

struct AlmanacLocal {
    const char *yearGanZhi;   // 丙午 (lunar year)
    const char *monthGanZhi;  // 乙酉
    const char *dayGanZhi;    // 甲午
    const char *zodiac;       // 马
    const char *chong;        // 冲：马
    const char *sha;          // 煞：南
    const char *xi;           // 喜神：东北
    const char *fu;           // 福神：正北
    const char *cai;          // 财神：正北
    const char *tianShen;     // 值神：青龙
    bool        tianShenJi;   // 值神吉凶
    const char *jianChu;      // 建除：开
    const char *xiu;          // 星宿：心
    bool        xiuJi;        // 星宿吉凶
    const char *naYin;        // 纳音：沙中金
    const char *pengGan;      // 彭祖（天干）：甲不开仓
    const char *pengZhi;      // 彭祖（地支）：子不问卜
    const char *yi;           // 宜（顿号分隔）
    const char *ji;           // 忌（顿号分隔）
    const char *lunar;        // 农历 八月廿二
};

// 某公历日的黄历信息。所有指针指向静态存储。
AlmanacLocal almanacLocal(int y, int m, int d);

// ── 月相（与服务端 server/src/screens/almanac.ts 同公式）──────────
extern const double SYNODIC_DAYS;  // 29.530588853

// 某公历日的月龄天数（0 = 新月，约 14.8 = 满月）和亮面比例。
void moonPhaseOf(int y, int m, int d, double *ageOut, double *litOut);
const char *moonPhaseName(double age);

// 从 `now` 到下一次满月 / 新月的天数。
void moonNextEvents(int y, int m, int d, int *fullDays, int *newDays);
