// 设备显示模式：在配置页选择并设置参数：
//   本地模式 —— 仅凭配置本地渲染；
//   联网模式 —— WiFi 可用时从公开接口拉取，失败则显示日历。
// String 来自 cpp_string.h（仅 C++），配置存 settings（NVS）。
#pragma once
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
#include "cpp_string.h"
extern "C" {
#endif

enum DeviceMode {
    DM_CALENDAR = 0,   // month calendar (local)
    DM_DATE = 1,       // big date card (local)
    DM_WEATHER = 2,    // Open-Meteo: now + 3-day forecast (online, no key)
    DM_ALMANAC = 3,    // moon phase + Chinese almanac (local)
    DM_MARKET = 4,     // quotes: Tencent/Sina stocks, gold, FX (online)
    DM_NONE = 5,       // HanInk 专有：纯传图（默认，不渲染本地内容）
    DM_MAX = 6,
};

bool dmIsOnline(int mode);
/* 最近一次在线模式获取失败（降级日历）是否在 5 分钟内——
   调度层据此缩短刷新间隔，尽快重试天气/行情。 */
bool dmDegradedRecently(void);
/* 标记一次降级（NTP 失败 / 数据获取失败 / 渲染失败）——
   让调度层用 5 分钟短间隔重试，而不是等完整刷新周期。 */
void dmMarkDegraded(void);

// ── 持久化配置（settings/NVS，由配置页写入）────────────

// 显示模式，默认 DM_NONE（纯传图）。
int dmGetMode();
void dmSetMode(int mode);

// 刷新间隔（分钟）：联网模式默认 60，本地模式默认 1440（每天）。
int dmGetRefreshMin();
void dmSetRefreshMin(int minutes);

// ── 渲染 + 显示 ──────────────────────────────────────────────────

// 把配置的模式渲染到屏幕。在线模式先联网，失败回退到月历。刷新成功返回 true。
bool dmShowCurrent(bool force);

// ── HanInk 显示路径适配（由 dm_schedule 实现）──
// 申请一块 768x552 2bpp 渲染缓冲（行自上而下）。
uint8_t *dm_frame_ram2bpp(void);
// 把渲染缓冲提交显示：行序翻转为 HanInk 帧布局后走 epd 驱动。
void dm_render_commit(const uint8_t *buf, int w, int h);

#ifdef __cplusplus
// 模式参数，形如 "key=value\n" 行（"weather_city=…"、"market_codes=…"）。
String dmGetParams();
void dmSetParams(const String &kv);
// 从 "key=value\n" 串取一个参数（无则为 ""）。
String dmParam(const String &kv, const char *key);
}
#endif
