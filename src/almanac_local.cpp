// 本地黄历 + 月相：服务端 almanac/dateCard 界面的离线移植。
// 传统历法查表（五虎遁月干、建除十二神、黄黑道值神、二十八宿、
// 六十甲子纳音、彭祖百忌、喜神/福神/财神方位、冲煞）；
// 月相与服务端 server/src/screens/almanac.ts 用同一解析模型。
#include "almanac_local.h"
#include "cal_lunar.h"
#include <math.h>
#include <string.h>
#include <stdio.h>
#include <time.h>

const double SYNODIC_DAYS = 29.530588853;
static const double NEW_MOON_REF = 946836360.0;  // Date.UTC(2000,0,6,18,14) in seconds

// 建除十二神 (index = (day-branch - month-branch + 12) % 12)
static const char *JIAN_CHU[12] = {"建", "除", "满", "平", "定", "执", "破", "危", "成", "收", "开", "闭"};
static const char *JIAN_CHU_YI[12] = {
    "出行、上任、会友", "除旧、祭祀、治病", "祭祀、祈福、求嗣", "修屋、求医、涂泥",
    "订婚、交易、纳财", "祭祀、祈福、捕捉", "破屋、坏垣、求医", "祭祀、安床、拆卸",
    "开市、入学、上任", "纳财、收账、纳畜", "开市、动土、开业", "祭祀、修墓、筑堤",
};
static const char *JIAN_CHU_JI[12] = {
    "动土、开仓", "嫁娶、搬家", "栽种、动土", "嫁娶、开市",
    "诉讼、远行", "开市、安葬", "嫁娶、出行", "登山、乘船",
    "诉讼、争执", "开市、安葬", "安葬、祭祀", "开市、出行",
};

// 黄黑道值神 by day branch (子丑寅卯辰巳午未申酉戌亥)
static const char *TIAN_SHEN[12] = {"玄武", "司命", "勾陈", "青龙", "明堂", "天刑",
                                    "朱雀", "金匮", "天德", "白虎", "玉堂", "天牢"};
static const bool TIAN_SHEN_JI[12] = {false, true, false, true, true, false,
                                      false, true, true, false, true, false};

// 二十八宿 (index = dayNumber % 28) with the traditional auspiciousness
static const char *XIU[28] = {"角", "亢", "氐", "房", "心", "尾", "箕", "斗", "牛", "女", "虚", "危", "室", "壁",
                              "奎", "娄", "胃", "昴", "毕", "觜", "参", "井", "鬼", "柳", "星", "张", "翼", "轸"};
static const bool XIU_JI[28] = {true, false, false, true, false, true, true, true, false, false, false, false, true, true,
                                false, false, true, false, true, false, true, true, false, false, true, true, false, true};

// 六十甲子纳音 (index = dayGanZhi / 2)
static const char *NA_YIN[30] = {
    "海中金", "炉中火", "大林木", "路旁土", "剑锋金", "山头火", "涧下水", "城头土", "白蜡金", "杨柳木",
    "泉中水", "屋上土", "霹雳火", "松柏木", "长流水", "沙中金", "山下火", "平地木", "壁上土", "金箔金",
    "覆灯火", "天河水", "大驿土", "钗钏金", "桑柘木", "大溪水", "沙中土", "天上火", "石榴木", "大海水",
};

// 彭祖百忌 by day stem / day branch (short forms)
static const char *PENG_GAN[10] = {"甲不开仓", "乙不栽植", "丙不修灶", "丁不剃头", "戊不受田",
                                   "己不破券", "庚不经络", "辛不合酱", "壬不泱水", "癸不词讼"};
static const char *PENG_ZHI[12] = {"子不问卜", "丑不冠带", "寅不祭祀", "卯不穿井", "辰不哭泣", "巳不远行",
                                   "午不苫盖", "未不服药", "申不安床", "酉不会客", "戌不吃犬", "亥不嫁娶"};

// 喜神 / 福神 / 财神 by day stem (甲己 乙庚 丙辛 丁壬 戊癸)
static const char *XI_POS[5] = {"东北", "西北", "西南", "正南", "东南"};
static const char *FU_POS[5] = {"正北", "东南", "正西", "正东", "正南"};
static const char *CAI_POS[5] = {"正北", "正东", "正南", "西南", "正西"};

// 煞方 by day branch (子丑寅卯辰巳午未申酉戌亥)
static const char *SHA_DIR[12] = {"南", "东", "北", "西", "南", "东", "北", "西", "南", "东", "北", "西"};

static const char *ganOf(int idx) { return CAL_GAN[idx % 10]; }
static const char *zhiOf(int idx) { return CAL_ZHI[idx % 12]; }

AlmanacLocal almanacLocal(int y, int m, int d) {
    static AlmanacLocal out;
    static char yearGz[8], monthGz[8], dayGz[8], chongS[8], lunarS[24], yiS[40], jiS[40];

    LunarDay lunar = calLunarOf(y, m, d);
    const int yg = ((lunar.year - 4) % 60 + 60) % 60;        // lunar year gan-zhi
    const int dayGzIdx = calDayGanZhiIndex(y, m, d);         // 0..59
    const int dg = dayGzIdx % 10, dz = dayGzIdx % 12;
    const int monthZhi = m % 12;                             // 月建支：公历 2月=寅 …
    const int monthGan = ((yg % 5) * 2 + monthZhi) % 10;     // 五虎遁

    snprintf(yearGz, sizeof yearGz, "%s%s", ganOf(yg), zhiOf(yg));
    snprintf(monthGz, sizeof monthGz, "%s%s", ganOf(monthGan), zhiOf(monthZhi));
    snprintf(dayGz, sizeof dayGz, "%s%s", ganOf(dg), zhiOf(dz));

    int jc = (dz - monthZhi + 12) % 12;                      // 建除十二神
    const int chongIdx = (dz + 6) % 12;
    snprintf(chongS, sizeof chongS, "%s", CAL_ZODIAC[chongIdx]);

    int gz5 = dg % 5;                                        // 甲己=0 乙庚=1 …
    snprintf(lunarS, sizeof lunarS, "农历%s%s%s", lunar.leap ? "闰" : "",
             CAL_LUNAR_MONTH[lunar.month], CAL_LUNAR_DATE[lunar.day]);
    snprintf(yiS, sizeof yiS, "%s", JIAN_CHU_YI[jc]);
    snprintf(jiS, sizeof jiS, "%s", JIAN_CHU_JI[jc]);

    out.yearGanZhi = yearGz;
    out.monthGanZhi = monthGz;
    out.dayGanZhi = dayGz;
    out.zodiac = CAL_ZODIAC[yg % 12];
    out.chong = chongS;
    out.sha = SHA_DIR[dz];
    out.xi = XI_POS[gz5];
    out.fu = FU_POS[gz5];
    out.cai = CAI_POS[gz5];
    out.tianShen = TIAN_SHEN[dz];
    out.tianShenJi = TIAN_SHEN_JI[dz];
    out.jianChu = JIAN_CHU[jc];
    out.xiu = XIU[((calDayNumber(y, m, d) % 28) + 28) % 28];
    out.xiuJi = XIU_JI[((calDayNumber(y, m, d) % 28) + 28) % 28];
    out.naYin = NA_YIN[dayGzIdx / 2];
    out.pengGan = PENG_GAN[dg];
    out.pengZhi = PENG_ZHI[dz];
    out.yi = yiS;
    out.ji = jiS;
    out.lunar = lunarS;
    return out;
}

// ── 月相（解析模型来自 server/src/screens/almanac.ts）────────

void moonPhaseOf(int y, int m, int d, double *ageOut, double *litOut) {
    struct tm t0;
    memset(&t0, 0, sizeof t0);
    t0.tm_year = y - 1900; t0.tm_mon = m - 1; t0.tm_mday = d; t0.tm_hour = 12;
    time_t t = mktime(&t0);                       // local noon as the day's phase
    double age = (fmod((double)t - NEW_MOON_REF, SYNODIC_DAYS * 86400.0) + SYNODIC_DAYS * 86400.0)
                 / 86400.0;
    if (age >= SYNODIC_DAYS) age -= SYNODIC_DAYS;
    if (ageOut) *ageOut = age;
    if (litOut) *litOut = (1.0 - cos(2.0 * M_PI * age / SYNODIC_DAYS)) / 2.0;
}

const char *moonPhaseName(double age) {
    const double p = age / SYNODIC_DAYS;
    if (p < 0.03 || p > 0.97) return "新月";
    if (p < 0.22) return "蛾眉月";
    if (p < 0.28) return "上弦月";
    if (p < 0.47) return "盈凸月";
    if (p < 0.53) return "满月";
    if (p < 0.72) return "亏凸月";
    if (p < 0.78) return "下弦月";
    return "残月";
}

void moonNextEvents(int y, int m, int d, int *fullDays, int *newDays) {
    struct tm t0;
    memset(&t0, 0, sizeof t0);
    t0.tm_year = y - 1900; t0.tm_mon = m - 1; t0.tm_mday = d; t0.tm_hour = 12;
    time_t t = mktime(&t0);
    double age;
    moonPhaseOf(y, m, d, &age, nullptr);
    long dn = calDayNumber(y, m, d);
    auto ev = [&](double target) -> int {
        double diff = target - age;
        if (diff <= 0.3) diff += SYNODIC_DAYS;
        time_t et = t + (time_t)(diff * 86400.0);
        struct tm *lt = localtime(&et);
        if (!lt) return 0;
        long end = calDayNumber(lt->tm_year + 1900, lt->tm_mon + 1, lt->tm_mday);
        return (int)(end - dn);
    };
    if (fullDays) *fullDays = ev(SYNODIC_DAYS / 2.0);
    if (newDays) *newDays = ev(0.0);
    (void)age;
}
