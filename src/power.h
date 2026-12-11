#ifndef MOINK_POWER_H
#define MOINK_POWER_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#include <stdbool.h>

/*
 * 电源管理：电池 ADC 粗测、深睡 / 唤醒源、空闲休眠判定。
 *
 * 休眠策略：
 *   - sleep_s = 空闲无活动后深睡的超时（0 = 不休眠）。
 *   - wake_s  = 定时自动唤醒间隔（0 = 关闭）。
 *   - 定时唤醒后进入「等人的窗口」：默认 AUTO_WAKE_WINDOW_S 秒内若无活动则回睡，
 *     有上传活动则按正常 sleep_s 续命。
 */

/* ★ 2026-11-20 整合板 V2（SCH_Schematic1_2026-11-19）双按键，均低电平有效：
     SW2 -> GPIO0：运行态「上一张」；同时是**唯一**的深睡唤醒源
                   （ESP32-C3 深睡 GPIO 唤醒只有 RTC 域 GPIO0~5）。
     SW1 -> GPIO9：运行态「下一张」；数字电源域 + BOOT strapping 脚，
                   深睡时掉电，硬件上无法作唤醒源，深睡期间不参与。
   两脚在 power_init() 里统一配成内部上拉的输入；按键另一端接 GND。 */
#define BTN_PREV_GPIO   0
#define BTN_NEXT_GPIO   9

/* 配置双按键输入 + 电池 ADC。 */
void power_init(void);

/* 重置空闲计时（任何上传 / 请求都调用）。 */
void power_activity(void);

/* 本次是否为定时器唤醒（决定是否套用短窗口）。 */
void power_set_auto_wake(bool v);

/* R1.4.3-15：定时唤醒的自动任务（看板重绘 / 轮播切图）完成后调用——
   把空闲计时直接拨到超时，idle_monitor 下一秒就回睡，不再干等 3 分钟窗口。
   内部自检 s_auto_wake：按键/上电唤醒下是空操作。期间任何 HTTP/按键活动
   调 power_activity() 会重置计时，用户在线时不会被踢去睡觉。 */
void power_auto_work_done(void);

/* R1.4.3-17：按键唤醒不刷新也不重置节奏 —— 记下「原定下次刷新的剩余档期」，
   回睡时按它挂定时器（跨深睡用 RTC 时刻记，见 power.c）。 */
void power_keep_auto_schedule(void);

/* 节奏 / 唤醒间隔被重新设置：旧档期作废。 */
void power_schedule_reset(void);

/* 当前唤醒原因位图（esp_sleep_get_wakeup_causes()）。 */
uint32_t power_wakeup_causes(void);

/* 空闲是否已超时，应进入深睡。 */
bool power_should_sleep(void);

/* 长阻塞操作（整屏刷新 / 清残影）期间把自己钉住：计数 >0 时空闲超时一律不触发。
   必须成对调用，且每条返回路径都要 end()。 */
void power_busy_begin(void);
void power_busy_end(void);

/* 设唤醒源并进入深睡（不返回）。 */
void power_enter_deep_sleep(void);

/* R1.3.3：超时动作 = 关机 —— 释放自锁脚（GPIO2 拉低）让 MOS 断电，正常不返回。
   无自锁电路时拉低无效，1 s 后退回深睡，避免设备空转。 */
void power_self_lock_off(void);

/* 电池电压 mV 粗测（分压 1M:1M，×2.0；满量程需按板实测标定）。 */
int power_battery_mv(void);

/* ---------------- R1.3.6 供电来源判定（USB 5V 防倒灌电池） ----------------
 *
 * 背景：排线板上电池经背靠背 AO3401 接 VSYS，栅极由 GPIO2 驱动（高 = 导通）。
 *       插 USB 时若自锁导通，5 V 会直接压在电芯上（3~4 A，无 CC/CV）。
 *       详见 docs/方案-USB供电防倒灌-自锁门控.md
 *
 * 判据：
 *   冷启动 —— 只认按键：电池到 VSYS 的唯一路径是「按住按键」，USB 上电没人按键
 *             ⇒ 按键已松即判 USB，不自锁。不读电压（不猜板型，未配置时也安全）。
 *   运行中 —— ★ 2026-11-17：只有 FPC 老排线（gpio_preset=排线 且 line_ver=OLD）
 *             才在自锁态每 200 ms 采一次，连续 3 次 > 4500 mV 即释放自锁；
 *             其余硬件连定时器都不建（默认档无自锁电路、整合板硬件侧已处理、
 *             新排线 CH213K 已反向阻断且 ADC 接 VSYS，轮询反而会误断电池）。
 *   复位   —— RTC_DATA_ATTR 记自锁意图，区分冷启动 / 深睡唤醒 / 软复位-WDT-OTA。
 */

/* app_main 最前面：把自锁脚定成输出低（不导通），等判据决定。 */
void power_lock_gpio_init(void);

/* ★ 整合板专用：上电复位（ESP_RST_POWERON）第一时间判定并锁存自锁。
   在 app_main 开头调用，把「按键必须按住」的窗口从 NVS+settings 的 ~1s
   压缩到 bootloader 的 ~300ms —— 轻按即可开机。
   唤醒脚硬编码 GPIO1（WEAK，整合板固定布线；此刻 settings 尚未加载）。
   非上电复位（深睡唤醒/软复位/OTA/WDT）一律不动作，走 power_lock_boot 原流程。 */
void power_lock_early(void);

/* 读出上电来源并决定是否导通自锁；返回 true = 已自锁（电池供电）。
   必须在 nvs_flash_init() + settings_init() 之后调用（要读运行时唤醒脚）。 */
bool power_lock_boot(void);

/* 释放自锁（切断电池通路，改由 USB 供电）。可重入。 */
void power_lock_release(void);

/* ★ 2026-11-17：软重启（替代 esp_restart）。
   系统复位会把自锁脚输出清零 → 电池供电当场失电。改用「hold 自锁 + 深睡 +
   定时唤醒」复位，自锁电平由 LP 域跨复位保持。所有主动重启都必须走这里。 */
void power_restart(void);

/* 当前是否处于自锁（电池供电）状态。 */
bool power_self_locked(void);

/* 当前是否判定为 USB 供电。 */
bool power_usb_powered(void);

/* 原始读数（不做 4600 mV 上限过滤，USB 时能读到 ~5000）。仅供运行期轮询使用。 */
int power_vsys_mv(void);

/* 启动 200 ms 轮询（内部按板型/排线版本决定是否真的采样）。 */
void power_usb_monitor_start(void);

#ifdef __cplusplus
}
#endif

#endif /* MOINK_POWER_H */
