#include "ntp.h"
#include "esp_sntp.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <time.h>

static const char *TAG = "ntp";

/* 多服务器轮询：pool.ntp.org 在国内网络经常 DNS 慢/丢包超时，单服务器
   会让本地模式（离线日历/黄历）静默跳过渲染——「看板有时无法更新」
   的根因之一。优先国内源（阿里/腾讯），海外源兜底。
   逐台显式尝试并各给独立预算，避免卡死在最慢的一台上。 */
static const char *NTP_SERVERS[] = {
    "ntp.aliyun.com",
    "ntp.tencent.com",
    "pool.ntp.org",
    "time.google.com",
};
#define NTP_SERVER_N   (sizeof(NTP_SERVERS) / sizeof(NTP_SERVERS[0]))
#define NTP_PER_TRY_MS 3000

bool ntp_synced(void) {
    time_t now = time(NULL);
    return (now >= (time_t)946684800); /* 2000-01-01 起算，说明已校时 */
}

static bool try_server(const char *host, uint32_t budget_ms)
{
    esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, host);
    esp_sntp_init();
    uint32_t waited = 0;
    const uint32_t step = 200;
    while (waited < budget_ms) {
        if (ntp_synced()) {
            esp_sntp_stop();
            ESP_LOGE(TAG, "ntp synced via %s", host);   /* E 级：生产日志可见 */
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(step));
        waited += step;
    }
    esp_sntp_stop();
    return false;
}

bool ntp_sync(uint32_t timeout_ms)
{
    if (ntp_synced()) return true;

    /* 按台轮询；timeout_ms 只是总预算参考（至少保证两台的尝试时间） */
    uint32_t per = NTP_PER_TRY_MS;
    if (timeout_ms && timeout_ms < per * 2) per = timeout_ms / 2;
    if (per < 1000) per = 1000;

    for (uint32_t i = 0; i < NTP_SERVER_N; i++) {
        if (try_server(NTP_SERVERS[i], per)) return true;
        ESP_LOGE(TAG, "ntp fail via %s (%u/%u)", NTP_SERVERS[i],
                 (unsigned)(i + 1), (unsigned)NTP_SERVER_N);
    }
    return false;
}
