#include "power.h"
#include "epd_drv.h"
#include "netif_ap.h"     /* netif_shutdown_before_sleep() */
#include "settings.h"

#include "driver/gpio.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_attr.h"
#include "esp_rom_sys.h"
#include "esp_rtc_time.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <stdio.h>   /* snprintf：冷启动判据的诊断行 */

static const char *TAG = "power";

/* ★ 2026-11-20 整合板 V2：电池 ADC 分压中点飞线接到 **GPIO1**（ESP32-C3 ADC1_CH1）。
   具体引脚由 PIN_PRESETS[GPIO_PRESET_BOARD].v[PIN_IDX_ADC] = 1 决定（见 settings.c），
   power_adc_init() 用该值当通道号。分压中点若还没焊上（IO1 悬空），
   power_battery_mv() 的极差判定会返回 -1，控制页显示「未连接」，属正常；
   焊线后即出数。启用前务必确认 IO1 未被 SPI/按键占用（当前 4/3/5/6/7/10 + 0/9）。 */
#define BAT_ADC_ENABLED    1

/* ★ 2026-11-20 整合板 V2：板上**无自锁电路**（11-19 版为 AMS1117 常供电），
   而 GPIO2 在新板上是 strapping 脚（板上有 R5 10k 上拉）。若固件继续把它当
   「自锁脚」驱动：运行期输出低会持续漏约 0.33 mA；深睡期 hold 低还可能干扰
   唤醒复位时的 strapping 采样。故整块禁用自锁逻辑 —— GPIO2 保持输入/外部上拉，
   固件不驱动它。若将来换回带自锁的板（11-15 版），置 1 并确认 PIN_SELF_LOCK 布线。 */
#define BOARD_SELF_LOCK    0

#define AUTO_WAKE_WINDOW_S 180   /* 定时唤醒后等人的窗口（秒） */

/* R1.4.3-17：下一次自动刷新的 RTC 时刻（µs，深睡期间 RTC 时钟不停，跨睡保留）。
   按键唤醒只是「看一眼」，不能把节奏重置 —— 回睡时按剩余档期补回去。
   否则每次手动唤醒都会把下一次刷新整体顺延一个唤醒窗口。 */
RTC_DATA_ATTR static uint64_t s_next_refresh_us;
static uint64_t s_keep_remaining_us;   /* 本次启动要补给下一次睡眠的剩余档期 */

/* 电池分压 R1:R6 = 100k:100k（2026-11-20 把上臂 470k 换成 100k）
   => Vbat = Vpin * (100k+100k)/100k = Vpin * 2.0。
   ⚠️ 分压比是板级硬件事实：换板 / 改电阻必须同步改这里，否则电量整体偏移。
   ⚠️ 100k:100k 源阻抗适中；若换回高阻（如 470k/1M），ADC 端建议并联 100nF 到地，
      并在换板后按实测复核 BAT_FULLSCALE_MV。 */
#define BAT_DIV_NUM        200
#define BAT_DIV_DEN        100
#define BAT_ADC_MAX        4095
#define BAT_FULLSCALE_MV   3100   /* 12dB 满量程，按板实测标定（换分压后建议复核） */
/* 未连接判定：单节锂电物理范围 + 采样极差（见 power_battery_mv）。
   R1.3.4：改为「一次调用内多次采样」，见函数注释。 */
#define BAT_MV_MIN         2400
#define BAT_MV_MAX         4600
#define BAT_SAMPLES        12     /* 每次调用的采样点数（中位数抗单个坏点） */
#define BAT_SPREAD_MAX     500    /* mV：max-min 超过即判悬空（真实电池毫秒级不会跳这么多） */

static adc_oneshot_unit_handle_t s_adc;
static adc_cali_handle_t s_cali;   /* curve-fitting 标定；创建失败为 NULL，回退线性映射 */
static TickType_t s_last_activity;
static bool s_auto_wake = false;

/* R1.4.1：长阻塞操作计数（整屏刷新 / 清残影）。>0 时一律不判空闲超时。
   起因：一次刷新 10~40 s，而 frame_task 要等刷完才 power_activity()；
   用户把超时设成 1 分钟时，刷屏中途就可能被判「空闲」直接关机断电，
   屏正好停在半帧。这类操作必须自己把自己「钉住」。 */
static volatile int s_busy = 0;

/* R1.3.6 供电来源判定。RTC 内存跨深睡与软件复位存活、只有真断电才丢 ——
   正好用来区分「冷启动」与「运行中重启」。 */
#define LOCK_MAGIC        0x4D4F494EUL   /* "MOIN" */
/* 阈值 4.5 V：单节锂电满电 4.2 V，留 0.3 V 余量（4.6~4.8 V 的劣质电源也判得出）。
   电池带载通常 3.9~4.1 V，正常顶不到。 */
#define USB_MV_THRESHOLD  4500
#define USB_POLL_US       200000
#define USB_HITS_NEED     3              /* 连续 3 次（600 ms）才认，防单点噪声 */

RTC_DATA_ATTR static uint32_t s_lock_magic;
RTC_DATA_ATTR static uint8_t  s_lock_want;   /* 1 = 电池自锁，0 = USB 不自锁 */
static bool     s_usb_pwr = false;
static uint8_t  s_usb_hits;
static esp_timer_handle_t s_usb_timer;

/* R1.2.2：电池 ADC 通道与引脚在 ESP32-C3 上固定绑定：GPIO0..4 = ADC1_CH0..CH4。
   ★ 2026-11-20 整合板 V2：按键改为固定 GPIO0/GPIO9（见 power.h），
   不再从 settings 读唤醒脚，原 s_wake_pin 已废弃。
   电池 ADC 现为 GPIO1（= ADC1_CH1），实际通道号取自 settings 预设的 PIN_IDX_ADC，
   下面初值仅为「未初始化」占位（power_adc_init() 会覆盖）。 */
static adc_channel_t s_adc_ch = ADC_CHANNEL_1;

/* raw → 电池 mV。优先走 curve-fitting 标定（用本芯片 eFuse 里的实测数据，
   同时修掉 Vref 离散和 12 dB 档的非线性）；标定不可用才回退线性映射。
   ★ 2026-11-20：实测未标定时把 4.00 V 电池读成 4.60 V（约 +15 %），故引入标定。
   注意 BAT_FULLSCALE_MV 仅在回退分支使用，标定生效时它只是保底常数。 */
static int raw_to_bat_mv(int raw)
{
    int pin_mv = 0;
    if (s_cali && adc_cali_raw_to_voltage(s_cali, raw, &pin_mv) == ESP_OK)
        return pin_mv * BAT_DIV_NUM / BAT_DIV_DEN;
    return raw * BAT_FULLSCALE_MV / BAT_ADC_MAX * BAT_DIV_NUM / BAT_DIV_DEN;
}

/* R1.4.2-11（A）：冷启动按键「补锁」监听。
   冷启动只采样一次 20 ms 太薄：板上电容能让设备多活一两百毫秒，跑到判据时
   手指可能还在按下行程里 / 已经松开，一次没读到低就永久定性成「USB 供电」，
   松手即断电 —— 用户看到的就是「必须一直按住开关」。
   现在：初始窗口放宽到 100 ms，并且启动后继续每 20 ms 巡一次候选脚，
   任何时刻读到低就立刻补锁。首启（还没配置）窗口给到 30 s。 */
#define KEY_WATCH_US        20000
#define KEY_WATCH_USB_US    10000000LL      /* 非首启：10 s */
#define KEY_WATCH_SETUP_US  30000000LL      /* 首启：30 s，留给用户反复按 */
static uint8_t  s_key_cand[4];
static int      s_key_nc;
static esp_timer_handle_t s_key_timer;
static int64_t  s_key_deadline;

/* 电池 ADC：只用 ADC1（ADC2 与 WiFi 共用，不可用），通道随引脚。
   幂等 —— power_lock_boot() 可能在 power_init() 之前就要读电压。 */
static void power_adc_init(void)
{
    /* BAT_ADC_ENABLED=1：分压中点已飞线到 IO1（见文件头），初始化 ADC1_CH1。 */
    if (!BAT_ADC_ENABLED) return;
    if (s_adc != NULL) return;

    const pin_cfg_t *p = settings_pins();
    s_adc_ch = (adc_channel_t)p->v[PIN_IDX_ADC];

    adc_oneshot_unit_init_cfg_t u = {
        .unit_id = ADC_UNIT_1,
        .ulp_mode = ADC_ULP_MODE_DISABLE,
    };
    ESP_ERROR_CHECK(adc_oneshot_new_unit(&u, &s_adc));
    adc_oneshot_chan_cfg_t c = {
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_12,
    };
    ESP_ERROR_CHECK(adc_oneshot_config_channel(s_adc, s_adc_ch, &c));

    /* 标定：创建失败（eFuse 未烧录标定位）不影响功能，只是精度回退。 */
    adc_cali_curve_fitting_config_t cc = {
        .unit_id  = ADC_UNIT_1,
        .chan     = s_adc_ch,
        .atten    = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_12,
    };
    if (adc_cali_create_scheme_curve_fitting(&cc, &s_cali) != ESP_OK) {
        s_cali = NULL;
        ESP_LOGE(TAG, "[pwr] adc_cali unavailable -> linear fallback (FS=%d mV)", BAT_FULLSCALE_MV);
    }
}

void power_init(void)
{
    /* 双键输入（低有效，另一端接 GND）：SW2=GPIO0 上一张+唤醒，SW1=GPIO9 下一张。
       开内部上拉，未按时稳定为高。GPIO9 是 strapping 脚，但 strapping 只在上电复位
       瞬间被 ROM 采样，运行期当普通输入读它没有副作用。 */
    gpio_config_t btn = {
        .pin_bit_mask = (1ULL << BTN_PREV_GPIO) | (1ULL << BTN_NEXT_GPIO),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&btn));

    power_adc_init();

    /* 日志级别被压到 ERROR，这里用 LOGE 保证启动首屏能看见按键/ADC/自锁配置。 */
    ESP_LOGE(TAG, "[pwr] btns prev/wake=GPIO%d next=GPIO%d | ADC=%s | self_lock=%d",
             BTN_PREV_GPIO, BTN_NEXT_GPIO,
             BAT_ADC_ENABLED ? "on" : "off(pad floating)", BOARD_SELF_LOCK);

    power_activity();
}

void power_activity(void)
{
    s_last_activity = xTaskGetTickCount();
}

void power_set_auto_wake(bool v) { s_auto_wake = v; }

/* R1.4.3-17：按键唤醒时调用 —— 把「原定下一次刷新的剩余档期」算出来，
   回睡时按它挂定时器，节奏就不会被手动唤醒推后。 */
void power_keep_auto_schedule(void)
{
    if (!s_next_refresh_us) return;
    const uint64_t now = esp_rtc_get_time_us();
    uint64_t rem = (s_next_refresh_us > now) ? (s_next_refresh_us - now)
                                             : 60ULL * 1000000ULL;   /* 档期已过：1 分钟后补一次 */
    if (rem < 60ULL * 1000000ULL) rem = 60ULL * 1000000ULL;
    if (rem > 24ULL * 3600ULL * 1000000ULL) rem = 24ULL * 3600ULL * 1000000ULL;
    s_keep_remaining_us = rem;
    ESP_LOGI(TAG, "button wake: keep rhythm, next refresh in %llus",
             (unsigned long long)(rem / 1000000ULL));
}

/* 节奏 / 唤醒间隔被重新设置时调用：旧档期作废，按新值重新计时。 */
void power_schedule_reset(void)
{
    s_keep_remaining_us = 0;
    s_next_refresh_us = 0;
}

void power_auto_work_done(void){
    if (!s_auto_wake) return;            /* 只对定时唤醒生效 */
    const moink_settings_t *s = settings_get();
    uint32_t limit = s->sleep_s;
    if (limit == 0 || limit > AUTO_WAKE_WINDOW_S) limit = AUTO_WAKE_WINDOW_S;
    if (limit == 0) return;              /* 不超时模式永不自动睡 */
    /* 空闲计时直接拨满：下一次 idle_monitor 轮询（1 s 内）就回睡 */
    s_last_activity = xTaskGetTickCount() - pdMS_TO_TICKS(limit * 1000);
    ESP_LOGI(TAG, "auto work done, sleep in ~1s (window %lus)", (unsigned long)limit);
}

uint32_t power_wakeup_causes(void)
{
    return esp_sleep_get_wakeup_causes();
}

void power_busy_begin(void) { s_busy++; }
void power_busy_end(void)   { if (s_busy > 0) s_busy--; }

bool power_should_sleep(void)
{
    if (s_busy) return false;            /* 刷屏/清残影进行中，不许睡 */
    const moink_settings_t *s = settings_get();
    uint32_t limit = s->sleep_s;

    if (s_auto_wake) {
        /* 定时醒来：用短窗口等人，除非用户设了更短的空闲超时。 */
        if (limit == 0 || limit > AUTO_WAKE_WINDOW_S) limit = AUTO_WAKE_WINDOW_S;
    }
    if (limit == 0) return false;

    TickType_t idle = xTaskGetTickCount() - s_last_activity;
    return idle >= pdMS_TO_TICKS(limit * 1000);
}

void power_enter_deep_sleep(void)
{
    netif_shutdown_before_sleep();   /* 先撤 NAPT，再停 WiFi */
    esp_wifi_stop();
    epd_panel_deep_sleep();

    /* 深睡唤醒：只有 SW2(GPIO0) 能唤醒 —— ESP32-C3 深睡 GPIO 唤醒只支持 RTC 域
       GPIO0~5（soc_caps.h: SOC_GPIO_DEEP_SLEEP_WAKE_VALID_GPIO_MASK = BIT0..BIT5）；
       SW1 的 GPIO9 在数字域、深睡掉电，硬件上无法唤醒，故不注册。
       内部上拉 + 按键接 GND ⇒ 低电平唤醒。
       ★★ 必须用 esp_deep_sleep_enable_gpio_wakeup()（IDF 5.5）：它才会为指定脚
          配置 RTC IO 的逐脚深睡唤醒（内部 rtc_hal_gpio_wakeup_enable）。而
          esp_sleep_enable_gpio_wakeup() 仅置 RTC_GPIO 触发位、**不配脚**，是
          light-sleep 专用（见 esp_sleep.h 注释「only ... from light sleep」），
          深睡下不会生效 —— 之前用它 ⇒ GPIO0 唤不醒。 */
    gpio_pullup_en((gpio_num_t)BTN_PREV_GPIO);
    gpio_pulldown_dis((gpio_num_t)BTN_PREV_GPIO);
    gpio_set_direction((gpio_num_t)BTN_PREV_GPIO, GPIO_MODE_INPUT);
    ESP_ERROR_CHECK(esp_deep_sleep_enable_gpio_wakeup(1ULL << BTN_PREV_GPIO,
                                                      ESP_GPIO_WAKEUP_GPIO_LOW));

    /* 自锁脚：按当前电源状态锁存电平（R1.3.6）。
       USB 供电（未自锁）时必须锁「低」—— 若照旧无条件锁高，深睡期间插着线就会
       一直 5 V 倒灌电池，而芯片睡着时没有能力发现（C3 的 ULP 访问不到 SAR ADC）。
       ★ 整合板 V2（无自锁电路）整段跳过：GPIO2 是 strapping 脚且有 10k 上拉，
         驱动它既漏电、又可能干扰唤醒复位时的 strapping 采样。 */
    if (BOARD_SELF_LOCK) {
        gpio_hold_dis((gpio_num_t)PIN_SELF_LOCK);
        gpio_set_direction((gpio_num_t)PIN_SELF_LOCK, GPIO_MODE_OUTPUT);
        gpio_set_level((gpio_num_t)PIN_SELF_LOCK, s_lock_want ? 1 : 0);
        gpio_hold_en((gpio_num_t)PIN_SELF_LOCK);
        gpio_deep_sleep_hold_en();
    }

    /* 超时动作 = 关机时不设定时唤醒：无自锁电路会退回深睡（见
       power_self_lock_off），若仍按 wake_s 挂定时器，「关机」会变成
       「定时开机」。只有「休眠」动作才需要定时唤醒。 */
    uint32_t wake_s = (settings_get()->timeout_action == SETT_ACTION_SLEEP)
                      ? settings_get()->wake_s : 0;
    uint32_t armed_s = wake_s;
    if (wake_s > 0) {
        uint64_t arm_us = (uint64_t)wake_s * 1000000ULL;
        /* R1.4.3-17：按键唤醒打岔过 → 按「原档期剩余」睡，节奏不重置。 */
        if (s_keep_remaining_us) {
            arm_us = s_keep_remaining_us;
            s_keep_remaining_us = 0;
        }
        armed_s = (uint32_t)(arm_us / 1000000ULL);
        s_next_refresh_us = esp_rtc_get_time_us() + arm_us;
        esp_sleep_enable_timer_wakeup(arm_us);
    } else {
        s_next_refresh_us = 0;           /* 没有定时链：档期一并作废 */
    }

    ESP_LOGI(TAG, "deep sleep (btn GPIO%d low, timer %lus, self-lock GPIO%d held=%d)",
             BTN_PREV_GPIO, (unsigned long)armed_s, PIN_SELF_LOCK, s_lock_want ? 1 : 0);
    vTaskDelay(pdMS_TO_TICKS(200));
    esp_deep_sleep_start();
}

void power_self_lock_off(void)
{
    /* 整合板 V2 无自锁电路：拉低 GPIO2 不会切断供电，直接按「深睡」处理
       （自锁逻辑见文件头 BOARD_SELF_LOCK）。 */
    if (!BOARD_SELF_LOCK) {
        ESP_LOGW(TAG, "no self-lock circuit (board V2): timeout=off -> deep sleep");
        power_enter_deep_sleep();
        return;
    }

    ESP_LOGW(TAG, "timeout action = off: release self-lock GPIO%d", PIN_SELF_LOCK);

    /* 自锁 = MOS 一键开机：GPIO2 输出高 → MOS 导通维持供电，拉低即断电。
       有自锁电路时约 100 ms 内失电，下面的代码不会执行到。
       深睡唤醒后 hold 可能仍生效，必须先解除，否则 set_level 静默无效。 */
    gpio_hold_dis((gpio_num_t)PIN_SELF_LOCK);
    gpio_set_direction((gpio_num_t)PIN_SELF_LOCK, GPIO_MODE_OUTPUT);
    gpio_set_level((gpio_num_t)PIN_SELF_LOCK, 0);
    s_lock_want = 0;
    s_usb_pwr   = true;

    /* 无自锁电路（USB 供电 / 未装 MOS）时拉低无效：1 s 后退回深睡，
       避免设备一直空转耗电（此时 hold 会锁住低电平，MOS 若存在仍保持关断）。 */
    vTaskDelay(pdMS_TO_TICKS(1000));
    ESP_LOGW(TAG, "self-lock low did not cut power (no self-lock circuit?), "
                  "fallback to deep sleep");
    power_enter_deep_sleep();
}

/* ★ 2026-11-17：软重启绝不能再用 esp_restart()。
   系统复位会把数字域整体复位，自锁脚 GPIO2 的输出寄存器清零 → MOS 断开 →
   电池供电的设备当场失电，"重启"变成"关机"，自锁自然也就没了（表现为
   「网页点应用并重启后设备关机」）。
   深睡时 pad 电平由 LP 域保持，因此用「锁存自锁电平 + 深睡 + 定时唤醒」模拟
   一次复位：唤醒后 reset reason = DEEPSLEEP、RTC 内存里的 s_lock_want 完好，
   power_lock_boot() 走深睡分支，自锁不丢，其余初始化与冷启动完全一致。 */
void power_restart(void)
{
    /* 整合板 V2 无自锁电路：没有需要跨重启保持的电平，直接系统复位
       （避免深睡重启路线里对 GPIO2 的驱动/hold —— 那是 strapping 脚）。 */
    if (!BOARD_SELF_LOCK) {
        ESP_LOGW(TAG, "soft restart via esp_restart (no self-lock circuit)");
        esp_restart();
        return;
    }

    ESP_LOGW(TAG, "soft restart via deep sleep (self_lock=%d)", s_lock_want);

    /* 其他唤醒源先清掉：按键 GPIO 唤醒若还挂着，理论上不会触发（键没按），
       但复位语义上应当干净。 */
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);

    /* 顺序同 power_enter_deep_sleep：先写电平，再 hold。 */
    gpio_hold_dis((gpio_num_t)PIN_SELF_LOCK);
    gpio_set_direction((gpio_num_t)PIN_SELF_LOCK, GPIO_MODE_OUTPUT);
    gpio_set_level((gpio_num_t)PIN_SELF_LOCK, s_lock_want ? 1 : 0);
    gpio_hold_en((gpio_num_t)PIN_SELF_LOCK);
    gpio_deep_sleep_hold_en();

    esp_sleep_enable_timer_wakeup(100ULL * 1000);   /* 100 ms 后醒来 = 重启 */
    vTaskDelay(pdMS_TO_TICKS(60));                  /* 等日志与 HTTP 应答发完 */
    esp_deep_sleep_start();
}

int power_battery_mv(void)
{
    /* R1.3.4（FB-019）：**一次调用内完成全部采样**。
       旧实现要求「跨请求连续 3 次有效」才返回数值，而 /api/info 每次只调本函数一次、
       控制页又只在打开时请求一次 ⇒ 计数器永远到不了 3，首次打开必显示「未连接」，
       必须手动刷新数次才偶发出值（实测复现）。
       新做法：
       1. 连采 BAT_SAMPLES 次，取**中位数**（单个坏点不影响结果）；
       2. 用**极差 max-min** 判悬空：ADC 悬空时读数靠杂散耦合乱漂
          （实测 3.2/3.3/17.6V 交替），极差远大于真实电池；
       3. 中位数越界或极差超限 → 返回 -1（页面显示「未连接」）。
       这样单次 /api/info 即可出稳定电压，页面无需轮询
       （轮询会让 power_activity() 不断续命、永不休眠）。 */
    if (s_adc == NULL) {
        ESP_LOGE(TAG, "[bat] adc not ready (s_adc=NULL) -> -1");
        return -1;
    }
    int v[BAT_SAMPLES];
    int n = 0, raw_min = 4096, raw_max = -1;

    for (int i = 0; i < BAT_SAMPLES; i++) {
        int raw = 0;
        if (adc_oneshot_read(s_adc, s_adc_ch, &raw) != ESP_OK) continue;
        if (raw < raw_min) raw_min = raw;
        if (raw > raw_max) raw_max = raw;
        v[n++] = raw_to_bat_mv(raw);   /* 标定优先，线性回退 —— 见 raw_to_bat_mv */
    }
    if (n < 3) {
        ESP_LOGE(TAG, "[bat] samples %d/%d -> -1", n, BAT_SAMPLES);
        return -1;
    }

    /* 插入排序（最多 12 个元素），取中位数与极差 */
    for (int i = 1; i < n; i++) {
        int t = v[i], j = i - 1;
        while (j >= 0 && v[j] > t) { v[j + 1] = v[j]; j--; }
        v[j + 1] = t;
    }
    int med = v[n / 2];
    int spread = v[n - 1] - v[0];
    bool rej = (med < BAT_MV_MIN || med > BAT_MV_MAX);

    /* 排障一行流（LOGE = 本工程唯一可见级别）：raw 极差看漂移、med 看偏移。 */
    ESP_LOGE(TAG, "[bat] ch%d raw@%d..%d(d%d) cali%d med=%d spread=%d %s",
             (int)s_adc_ch, raw_min, raw_max, raw_max - raw_min, (int)(s_cali != NULL),
             med, spread,
             rej ? "RANGE_REJ" : (spread > BAT_SPREAD_MAX ? "SPREAD_REJ" : "OK"));

    if (rej) return -1;
    if (spread > BAT_SPREAD_MAX) return -1;
    return med;
}


/* ---------------- R1.3.6 供电来源判定 ---------------- */

void power_lock_gpio_init(void)
{
    /* 整合板 V2 无自锁电路：完全不碰 GPIO2（strapping 脚，保持外部 10k 上拉）。 */
    if (!BOARD_SELF_LOCK) return;
    /* ★ 2026-11-17：运行中软重启（深睡 / OTA / 恢复出厂）时，自锁脚可能正被
       hold 锁在高电平维持供电。此刻绝不能拉低 —— 电池供电会当场掉电。
       原样保留，交给 power_lock_boot() 统一收尾；冷启动时 magic 无效，
       照旧先断开、等判据。 */
    if (s_lock_magic == LOCK_MAGIC) return;

    gpio_config_t c = {
        .pin_bit_mask = 1ULL << PIN_SELF_LOCK,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&c);
    gpio_set_level((gpio_num_t)PIN_SELF_LOCK, 0);   /* 先断开，等判据 */
}

/* ★ 整合板（2026-11-15）：上电复位第一时间判定自锁。
   原流程要跑完 NVS + settings 才锁存（power_lock_boot），电池开机需按住
   按键 1 秒+；本函数把判定提前到 app_main 开头，轻按（约 300ms，bootloader
   时间）即可开机。判定依据与原冷启动逻辑一致：只认按键，不读电压 ——
   按住 = 电池自锁开机；松 = 另有电源（USB），不自锁防倒灌。
   注意：必须只在上电复位时动作。深睡唤醒时 LOCK 电平由 RTC hold 锁存着
   （定时唤醒时按键是松的，若在这里改写电平会把自锁掐断、设备失电）。 */
void power_lock_early(void)
{
    /* 整合板 V2 无自锁电路：没有需要锁存的供电，直接返回（也不碰 GPIO2）。 */
    if (!BOARD_SELF_LOCK) return;

    esp_reset_reason_t rr = esp_reset_reason();
    if (rr != ESP_RST_POWERON) return;   /* 深睡唤醒 / 软复位 / OTA / WDT：不动 */

#define EARLY_WAKE_PIN 0   /* WEAK：整合板固定接 GPIO0（settings 未加载，硬编码） */

    gpio_config_t btn = {
        .pin_bit_mask = 1ULL << EARLY_WAKE_PIN,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,    /* 板上 R16 10k 也有上拉，双保险 */
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&btn);
    esp_rom_delay_us(2000);   /* 等上拉把脚位拉稳 */

    bool pressed = (gpio_get_level((gpio_num_t)EARLY_WAKE_PIN) == 0);
    s_lock_want  = pressed ? 1 : 0;
    s_usb_pwr    = !pressed;
    s_lock_magic = LOCK_MAGIC;   /* 让后续 power_lock_boot 走「非冷启动」分支沿用本判定 */

    gpio_set_direction((gpio_num_t)PIN_SELF_LOCK, GPIO_MODE_OUTPUT);
    gpio_set_level((gpio_num_t)PIN_SELF_LOCK, pressed ? 1 : 0);

    /* 日志级别被压到 ERROR，这里用 LOGE 保证上电第一屏能看见判据。 */
    ESP_LOGE(TAG, "[pwr] early lock: btn=%d -> lock=%d (reset reason %d)",
             (int)pressed, (int)(pressed ? 1 : 0), (int)rr);
}

/* 拉高自锁脚并同步状态。pin >= 0 时把触发脚写进日志。 */
static void power_key_latch(const char *why, int pin)
{
    s_lock_want = 1;
    s_usb_pwr   = false;
    gpio_hold_dis((gpio_num_t)PIN_SELF_LOCK);
    gpio_set_direction((gpio_num_t)PIN_SELF_LOCK, GPIO_MODE_OUTPUT);
    gpio_set_level((gpio_num_t)PIN_SELF_LOCK, 1);
    if (pin >= 0)
        ESP_LOGE(TAG, "[pwr] self-lock ON (%s, G%d low)", why, pin);
    else
        ESP_LOGE(TAG, "[pwr] self-lock ON (%s)", why);
}

/* A：推迟补锁 —— 20 ms 一次巡候选脚，读到低立即自锁；超时则维持 USB 判定。 */
static void key_watch_cb(void *arg)
{
    (void)arg;
    if (s_key_timer == NULL) return;
    if (s_lock_want) { esp_timer_stop(s_key_timer); return; }

    for (int i = 0; i < s_key_nc; i++) {
        if (gpio_get_level((gpio_num_t)s_key_cand[i]) == 0) {
            power_key_latch("late key", s_key_cand[i]);
            esp_timer_stop(s_key_timer);
            return;
        }
    }
    if (esp_timer_get_time() > s_key_deadline) {
        ESP_LOGE(TAG, "[pwr] key watch expired -> stay usb-powered");
        esp_timer_stop(s_key_timer);
    }
}

bool power_lock_boot(void)
{
    /* 整合板 V2 无自锁电路：恒为「常供电/USB」，不锁存、不碰 GPIO2。 */
    if (!BOARD_SELF_LOCK) {
        s_lock_magic = LOCK_MAGIC;
        s_lock_want  = 0;
        s_usb_pwr    = true;
        return false;
    }

    esp_reset_reason_t rr = esp_reset_reason();
    bool fresh = (s_lock_magic != LOCK_MAGIC);
    s_lock_magic = LOCK_MAGIC;

    /* 深睡唤醒：hold 仍锁存着上次的电平，动它会直接改供电状态。 */
    if (!fresh && rr == ESP_RST_DEEPSLEEP) {
        s_usb_pwr = (s_lock_want == 0);
        /* ★ 2026-11-17 顺序修正：hold 生效期间写输出寄存器对外无效，因此必须
           「设方向 → 写电平 → 最后解除 hold」。反过来会有一瞬由已复位为 0 的
           输出寄存器驱动 pad，电池供电当场掉电。 */
        gpio_set_direction((gpio_num_t)PIN_SELF_LOCK, GPIO_MODE_OUTPUT);
        gpio_set_level((gpio_num_t)PIN_SELF_LOCK, s_lock_want ? 1 : 0);
        gpio_hold_dis((gpio_num_t)PIN_SELF_LOCK);
        gpio_deep_sleep_hold_dis();
        return s_lock_want != 0;
    }
    /* 软件复位 / WDT / OTA：设备本来就在跑，按键是松的，不能用按键判据。 */
    if (!fresh) {
        s_usb_pwr = (s_lock_want == 0);
        /* ★ 2026-11-17：先写电平再解除 hold（理由同深睡分支）。 */
        gpio_set_direction((gpio_num_t)PIN_SELF_LOCK, GPIO_MODE_OUTPUT);
        gpio_set_level((gpio_num_t)PIN_SELF_LOCK, s_lock_want ? 1 : 0);
        gpio_hold_dis((gpio_num_t)PIN_SELF_LOCK);
        return s_lock_want != 0;
    }

    /* ---- B（R1.4.2-11）：只有「FPC 老排线」需要靠按键判据，其余档直接自锁 ----
       判据集合与 power_usb_monitor_start() 完全对称 —— 那里也只给「排线 + 老排线」
       建 200 ms USB 轮询，因为只有它没有硬件反向阻断：
         · 默认档（现役接法）：硬件侧已处理 / 无倒灌路径
         · 整合板：电源通路在硬件侧处理
         · 自定义：按现役硬件对待
         · FPC 新排线：CH213K 反向阻断
       这些板子套「只认按键」的判据只会误判成 USB 供电 —— 症状正是
       「刚刷完机必须一直按住开关，直到设置完成」。 */
    {
        const moink_settings_t *st0 = settings_get();
        bool need_key_judge =
            (st0->gpio_preset == GPIO_PRESET_LINE && st0->line_ver == LINE_VER_OLD);
        if (!need_key_judge) {
            power_key_latch("hw immune", -1);
            return true;
        }
    }

    /* ---- 真冷启动：只认按键，不看电压 ----
       电池能到达 VSYS 的唯一路径是「按键按住」，USB 上电则没人按键
       ⇒ 按键已松，必然意味着有另一路电源 ⇒ 不自锁。
       只可能漏判成「开机失败」（按太短 / 接法选错），不会误判成「意外掉电」。
       冷启动刻意不读 ADC：刷机后用户还没选接法，固件既不知道用哪个唤醒脚、
       也不知道分压接在哪一侧，拿电压猜就等于主动自锁倒灌。 */
    /* ★★ 2026-11-17：按键脚不能只认设置里那一个。
       刚刷完机 / 恢复出厂时 GPIO 预设是「默认」（唤醒 = GPIO5），而排线与
       整合板的电源键接在 GPIO1 —— 只读设置值必然读到悬空高电平，于是判成
       「USB 上电」→ 不自锁 → 松开按键即断电（表现为「必须一直按住」）。
       既然硬件只有三种固定接法，这里就把「设置值 + 两种硬件固定值」都当候选，
       任一为低即认定按键按住。误判的代价是「USB 带电池时多导通 200 ms」，
       由 idle_monitor 的 ADC 轮询发现 5 V 后立即释放，远小于开不了机的代价。 */
    static const uint8_t EXTRA_KEY[] = { 5, 1 };   /* 默认档 / 排线·整合板 */

    int nc = 0;
    s_key_cand[nc++] = settings_pins()->v[PIN_IDX_WAKE];
    for (size_t i = 0; i < sizeof(EXTRA_KEY); i++) {
        bool dup = false;
        for (int k = 0; k < nc; k++)
            if (s_key_cand[k] == EXTRA_KEY[i]) dup = true;
        if (!dup && nc < (int)sizeof(s_key_cand)) s_key_cand[nc++] = EXTRA_KEY[i];
    }
    s_key_nc = nc;

    for (int i = 0; i < nc; i++) {
        gpio_config_t btn = {
            .pin_bit_mask = 1ULL << s_key_cand[i],
            .mode = GPIO_MODE_INPUT,
            .pull_up_en = GPIO_PULLUP_ENABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_DISABLE,
        };
        gpio_config(&btn);
    }
    esp_rom_delay_us(2000);   /* 等内部上拉把脚位拉稳 */

    /* 上电瞬间 VSYS 与引脚都在爬升，单次采样容易读到假高：
       窗口内连采（1 ms 间隔），任一脚任一次为低即认按下。
       R1.4.2-11：20 ms -> 100 ms，覆盖手指按下行程；再没读到就交给下面的
       20 ms 补锁监听，不再「一次定生死」。 */
    bool pressed = false;
    int lv[4] = { 1, 1, 1, 1 };
    for (int t = 0; t < 100 && !pressed; t++) {
        for (int i = 0; i < nc; i++) {
            if (gpio_get_level((gpio_num_t)s_key_cand[i]) == 0) {
                lv[i] = 0;
                pressed = true;
            }
        }
        if (!pressed) esp_rom_delay_us(1000);
    }

    /* 用 LOGE 打：生产日志级别是 ERROR，LOGI 会被裁掉 */
    char list[48];
    int off = 0;
    list[0] = '\0';
    for (int i = 0; i < nc && off < (int)sizeof(list) - 12; i++)
        off += snprintf(list + off, sizeof(list) - (size_t)off,
                        " G%u=%d", (unsigned)s_key_cand[i], lv[i]);
    ESP_LOGE(TAG, "[pwr] cold key:%s pressed=%d", list, (int)pressed);
    s_lock_want = pressed ? 1 : 0;
    s_usb_pwr   = !pressed;
    gpio_set_level((gpio_num_t)PIN_SELF_LOCK, pressed ? 1 : 0);

    /* A：没读到按下不立刻下结论 —— 启动后继续巡，读到低就补锁。 */
    if (!pressed) {
        const esp_timer_create_args_t ta = {
            .callback = &key_watch_cb,
            .arg = NULL,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "key_watch",
        };
        if (s_key_timer == NULL && esp_timer_create(&ta, &s_key_timer) != ESP_OK)
            s_key_timer = NULL;
        if (s_key_timer != NULL) {
            s_key_deadline = esp_timer_get_time() +
                             (settings_get()->setup_done ? KEY_WATCH_USB_US
                                                         : KEY_WATCH_SETUP_US);
            esp_timer_stop(s_key_timer);
            esp_timer_start_periodic(s_key_timer, KEY_WATCH_US);
            ESP_LOGE(TAG, "[pwr] key watch %llds (setup_done=%u)",
                     (long long)((s_key_deadline - esp_timer_get_time()) / 1000000),
                     (unsigned)settings_get()->setup_done);
        }
    }
    return pressed;
}

void power_lock_release(void)
{
    if (s_lock_want == 0) return;
    gpio_hold_dis((gpio_num_t)PIN_SELF_LOCK);
    gpio_set_direction((gpio_num_t)PIN_SELF_LOCK, GPIO_MODE_OUTPUT);
    gpio_set_level((gpio_num_t)PIN_SELF_LOCK, 0);
    s_lock_want = 0;
    s_usb_pwr   = true;
}

bool power_self_locked(void) { return s_lock_want != 0; }
bool power_usb_powered(void) { return s_usb_pwr; }

int power_vsys_mv(void)
{
    if (s_adc == NULL) return -1;
    int raw = 0;
    if (adc_oneshot_read(s_adc, s_adc_ch, &raw) != ESP_OK) return -1;
    return raw_to_bat_mv(raw);   /* 与 power_battery_mv 共用换算，避免两处标定漂移 */
}

/* 只在自锁态（电池供电）才需要查：不自锁时电池已隔离，读了也没意义。
   ★ 2026-11-17：只服务 FPC 老排线 —— 定时器也只在那一档才会创建（见
   power_usb_monitor_start）。老排线没有硬件反向阻断，插入 5 V 只能靠 ADC
   发现后主动释放自锁，否则会倒灌电池；整合板 / 新排线（CH213K）硬件已处理，
   默认档没有自锁电路，都不进这里。
   连续 USB_HITS_NEED 次超阈值才释放：阈值与满电只差 0.3 V，单点噪声需去抖。 */
static void usb_poll_cb(void *arg)
{
    (void)arg;

    if (s_lock_want == 0) {
        s_usb_hits = 0;
        return;
    }

    const moink_settings_t *st = settings_get();
    /* ★ 2026-11-17：只有 FPC 老排线才检测，其余硬件一律跳过。 */
    if (!(st->gpio_preset == GPIO_PRESET_LINE && st->line_ver == LINE_VER_OLD)) {
        s_usb_hits = 0;
        return;
    }

    int mv = power_vsys_mv();
    if (mv < 0) return;

    if (mv > USB_MV_THRESHOLD) {
        if (++s_usb_hits >= USB_HITS_NEED) {
            s_usb_hits = 0;
            power_lock_release();
            /* 日志级别被压到 ERROR，这里用 LOGE 才看得见。 */
            ESP_LOGE(TAG, "[pwr] USB %d mV, release self-lock", mv);
        }
    } else {
        s_usb_hits = 0;
    }
}

void power_usb_monitor_start(void)
{
    if (s_usb_timer != NULL) return;

    /* ★ 2026-11-17：只有 FPC 老排线需要运行时 200 ms 的 USB 检测。
       其余硬件连定时器都不建 —— 不轮询就没有 200 ms 周期唤醒：
         · 默认档：没有自锁电路，判了也没用
         · 整合板：电源通路在硬件侧处理
         · FPC 新排线（CH213K）：已反向阻断，且 ADC 接 VSYS，插线读到 5 V 后
           照旧轮询会在 600 ms 内把电池通路切掉（拔线即断电） */
    const moink_settings_t *st = settings_get();
    if (!(st->gpio_preset == GPIO_PRESET_LINE && st->line_ver == LINE_VER_OLD)) {
        ESP_LOGW(TAG, "[pwr] usb poll off (preset=%u line_ver=%u)",
                 (unsigned)st->gpio_preset, (unsigned)st->line_ver);
        return;
    }

    esp_timer_create_args_t a = {
        .callback = usb_poll_cb,
        .name     = "usb_poll",
    };
    if (esp_timer_create(&a, &s_usb_timer) != ESP_OK) {
        ESP_LOGE(TAG, "[pwr] usb timer create failed");
        return;
    }
    esp_timer_start_periodic(s_usb_timer, USB_POLL_US);
}
