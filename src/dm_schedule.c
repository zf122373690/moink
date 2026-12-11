/*
 * dm_schedule.c —— 看板显示调度。
 *
 * 显示流程（唤醒/上电时由 main 调用）：
 *   - 模式 = 纯传图（DM_NONE）：不动，保持传图优先的原有行为。
 *   - 在线模式（天气/行情/日期卡片）：连 STA（失败 → 显示 AP 配网界面，
 *     等待连热点配置）→ NTP 校时 → 拉取渲染显示（拉取失败自动降级为月历）。
 *   - 本地模式（离线日历/月相黄历）：需要准确时间。已校时直接渲染；
 *     未校时则先尝试联网校时，仍失败 → 显示 AP 配网界面。
 *
 * 配网界面：简单文字（白底黑字，热点名 + 连接提示 + 网关地址），
 * 直接画进 2bpp 帧走 HanInk 显示路径，避免整屏图解压在堆紧张时 OOM。
 */
#include "dm_schedule.h"
#include "device_modes.h"
#include "settings.h"
#include "netif_ap.h"
#include "ntp.h"
#include "frame.h"
#include "epd_drv.h"
#include "setup_screen_data.h"
#include "setup_screen_draw.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_heap_caps.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

static const char *TAG = "dm_sched";

#define DM_W EPD_A0_W
#define DM_H EPD_A0_H

/* ── 渲染缓冲（device_modes.cpp 使用）── */

/* 按需分配整帧渲染缓冲（上游 R1.4 流式架构腾出了堆，一帧 ~106KB 可容）。
   调用方渲染完必须经 dm_render_commit 提交（内部走 blob 通道并释放缓冲）。 */
uint8_t *dm_frame_ram2bpp(void)
{
    return frame_acquire_sfb();
}

/* buf 为 dm_frame_ram2bpp 分配的渲染缓冲（cal_gfx 逻辑正向绘制）。
   原地 180° 旋转成 epd 契约（行自下而上 + 行内镜像）后经 blob 通道
   提交显示；frame_commit_show 成功后自动释放缓冲（失败时由调度降级，
   缓冲同样在 commit_show 内释放）。 */
void dm_render_commit(const uint8_t *buf, int w, int h)
{
    if (!buf) return;
    frame_rotate_180(buf, (uint16_t)w, (uint16_t)h);
    frame_commit_show((uint16_t)w, (uint16_t)h);
}

/* moink 没有阻塞 connect（netif_sta_connect 不存在），改用 reconnect + 轮询。 */
static bool sta_connect_blocking(void) {
    netif_sta_reconnect();                       /* moink 没有阻塞 connect，用 reconnect + 轮询 */
    for (int i = 0; i < 40; i++) {               /* ~12s */
        if (netif_sta_connected()) return true;
        vTaskDelay(pdMS_TO_TICKS(300));
    }
    return netif_sta_connected();
}

/* ── AP 配网界面（简单文字版，直接画进渲染缓冲）──
   借用 frame_acquire_sfb() 的按需缓冲直接绘制，走统一提交路径，
   不引入额外的 2bpp 解压缓冲（堆紧张时避免 OOM）。 */

void dm_show_setup_screen(void)
{
    const moink_settings_t *s = settings_get();
    char ap[SETT_SSID_MAX];
    strlcpy(ap, s->ap_ssid[0] ? s->ap_ssid : netif_ap_ssid(), sizeof ap);

    /* 堆诊断：配网界面 OOM 根因（实测 free_heap=55180、
       largest_block=51200 < 一帧 105984 → 堆总量不足而非碎片） */
    ESP_LOGI(TAG, "setup screen: free_heap=%u largest_block=%u",
             (unsigned)esp_get_free_heap_size(),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));

    uint8_t *fb = frame_acquire_sfb();                 /* 常驻缓冲，不新增分配 */
    if (!fb) {
        ESP_LOGE(TAG, "setup screen: frame buffer busy/unavailable");
        return;
    }
    memset(fb, 0x55, (size_t)DM_W / 4 * DM_H);         /* 白底（显示序，全屏白不受行序影响） */

    const int midX = DM_W / 2;
    /* 三行：热点名（大字居中）/ 提示 / 网关地址。字形集无空格/冒号，用 '-' 分隔。
       s_fb 为 180° 契约（行自下而上 + 驱动写入时整行翻转）→ flipY+flipX 同时
       预旋转，与传图/看板帧一致，否则 A1 屏上文字左右镜像 */
    setupDrawText2bpp(fb, DM_W, DM_H, ap, 0, 200, true, midX, 0, true, true);        /* 黑字 */
    setupDrawText2bpp(fb, DM_W, DM_H, "CONNECT-THIS-AP", 0, 320, true, midX, 0, true, true);
    setupDrawText2bpp(fb, DM_W, DM_H, "OPEN-192.168.4.1", 0, 420, true, midX, 0, true, true);

    ESP_LOGI(TAG, "show setup screen (AP '%s')", ap);
    frame_commit_show(DM_W, DM_H);
}

/* ── 调度 ── */

static void try_ntp_once(void)
{
    if (!ntp_synced()) {
        if (!ntp_sync(4000)) {
            /* NTP 失败不代表 WiFi 配错（可能 DNS/网络未就绪），
               标记降级让调度 5 分钟重试，不显示配网界面误导用户 */
            ESP_LOGE(TAG, "NTP 校时失败，5 分钟后自动重试");   /* E 级：生产日志(默认 ERROR)下可见 */
            dmMarkDegraded();
        }
    }
}

void dm_schedule_show(bool user_wake)
{
    const moink_settings_t *s = settings_get();

    /* 纯传图：保持原有行为，**必须最先返回**。
       moink 的 /api/dmode 保存后会无条件调本函数一次（show=1），若把配网提示
       放在前面，切回纯传图时会在未配网的情况下莫名跳到配置引导屏。 */
    if (s->dm_mode == SETT_DM_NONE) return;

    /* 未配置 WiFi 时（首次配置场景）也显示配网提示 —— 否则看板模式下屏幕
       永远空白，用户不知道要连 AP 去配置。自动唤醒不重复刷屏（配网提示是
       静态内容，一次即可；按键唤醒/首次开机 user_wake=true 或 last_show==0
       时显示）。 */
    if (settings_wifi_count() == 0 || !s->net_on) {
        if (user_wake || s->dm_last_show == 0)
            dm_show_setup_screen();
        return;
    }

    const bool online = dmIsOnline(s->dm_mode);
    const bool online_deg = online && dmDegradedRecently();

    /* 刷新间隔节流。定时自动唤醒且距上次成功渲染不足所选间隔 → 跳过
       （减少墨水屏刷新与耗电）。按键唤醒、页面保存、首次（last=0）、
       时间回退（未校时）都强制渲染。
       在线模式刚降级为日历（获取失败）时用 5 分钟短间隔重试，
       避免断连瞬间失败后要等 60 分钟才重试天气/行情。 */
    if (!user_wake && s->dm_last_show != 0) {
        const uint32_t now = (uint32_t)time(NULL);
        uint32_t span = (uint32_t)dmGetRefreshMin() * 60u;
        if (online_deg && span > 300u) span = 300u;
        if (now >= s->dm_last_show && (now - s->dm_last_show) < span) {
            ESP_LOGE(TAG, "skip refresh (within %lu min)",
                     (unsigned long)dmGetRefreshMin());
            return;
        }
    }

    if (online) {
        if (!netif_sta_connected() && !sta_connect_blocking()) {
            /* 开机/驱动未就绪时首次连接可能 NO_AP_FOUND（reason 201），
               自动重试一次再判失败，避免误显示配网界面 */
            ESP_LOGE(TAG, "STA 首次连接失败，1s 后重试");
            vTaskDelay(pdMS_TO_TICKS(1000));
            if (!netif_sta_connected() && !sta_connect_blocking()) {
                ESP_LOGE(TAG, "STA 连接失败，显示配网界面，等待连 AP 配置");
                dm_show_setup_screen();
                return;
            }
        }
        try_ntp_once();
    } else {
        /* 本地模式：日历/日期/黄历需要准确日期 */
        if (!ntp_synced()) {
            if (settings_wifi_count() > 0 && settings_get()->net_on && !netif_sta_connected())
                netif_sta_reconnect();
            if (!ntp_synced()) {
                try_ntp_once();
                /* WiFi 已配置时 NTP 未校时不显示配网界面
                   （避免「配好了还提示配网」误导），调度 5 分钟重试 */
                if (!ntp_synced()) {
                    ESP_LOGE(TAG, "时间未校时，跳过本次渲染（5 分钟后重试）");
                    return;
                }
            }
        }
    }

    if (!dmShowCurrent(false)) {
        /* 渲染失败（天气/行情获取失败、时间未校时等）不显示配网
           界面——WiFi 已配好时那会让用户误以为配置丢失。标记降级，
           5 分钟内自动重试；仅当 WiFi 根本未配置/连不上时才走配网界面。 */
        if (settings_wifi_count() == 0 || !settings_get()->net_on) {
            ESP_LOGE(TAG, "渲染失败（未配置 WiFi），显示配网界面");
            dm_show_setup_screen();
            return;
        }
        ESP_LOGE(TAG, "渲染失败，保持当前屏幕，5 分钟后自动重试");
        dmMarkDegraded();
        return;
    }
    settings_set_dm_last_show((uint32_t)time(NULL));
}
