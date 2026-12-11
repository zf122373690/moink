/*
 * http_fetch.c —— esp_http_client 文本 GET 封装。
 * 直接流式写入调用方缓冲（无中间 resp_t）：内存紧张场景
 * （ESP32 无 PSRAM，借用常驻 s_fb 作缓冲）下不额外分配响应大小的堆。
 */
#include "http_fetch.h"

#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"

#include <stdlib.h>
#include <string.h>

static const char *TAG = "http_fetch";

typedef struct {
    char *out;
    size_t cap;
    size_t len;
} sink_t;

static esp_err_t on_data(esp_http_client_event_t *e)
{
    if (e->event_id == HTTP_EVENT_ON_DATA && e->data_len > 0 && e->user_data) {
        sink_t *s = (sink_t *)e->user_data;
        size_t n = e->data_len;
        if (s->len + n >= s->cap) n = s->cap - 1 - s->len;   /* 截断保护 */
        if (n > 0) {
            memcpy(s->out + s->len, e->data, n);
            s->len += n;
            s->out[s->len] = 0;
        }
    }
    return ESP_OK;
}

bool http_fetch_text(const char *url, char *out, size_t out_len, uint32_t timeout_ms)
{
    if (!url || !out || out_len < 2) return false;
    out[0] = 0;

    sink_t s = { out, out_len, 0 };
    esp_http_client_config_t cfg = { 0 };
    cfg.url = url;
    cfg.timeout_ms = timeout_ms ? timeout_ms : 8000;
    cfg.event_handler = on_data;
    cfg.user_data = &s;
    cfg.buffer_size = 16384;  /* RX：4096 偏小，天气接口(wttr.in/open-meteo)响应体
                                 较大时读取失败报 ESP_ERR_HTTP_FETCH_HEADER，增大到 16KB */
    /* TX：只需放得下 GET 请求行 + 请求头（<1KB）。必须显式设小——
       esp_http_client_init() 内会一次性 malloc(buffer_size_rx) + malloc(buffer_size_tx)，
       若 TX 也取 16384，则开机瞬间要 32KB 连续堆，直接 "Allocation failed" 导致
       init 失败（此前"天气一直出不来"的真凶）。设 2048 后峰值降到 ~18KB。 */
    cfg.buffer_size_tx = 2048;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;  /* https 走系统证书包 */
    /* 腾讯行情接口 web.ifzq.gtimg.cn 的证书链不在 ESP-IDF 内置
       bundle 里（日志：Failed to verify certificate，mbedtls -0x3000）。
       注意：仅打开 sdkconfig 的 CONFIG_ESP_TLS_SKIP_SERVER_CERT_VERIFY 不够——
       esp_tls_mbedtls.c 里只要设了 crt_bundle_attach 就强制
       MBEDTLS_SSL_VERIFY_REQUIRED 并挂 bundle，VERIFY_NONE 分支（1029 行）
       根本不会执行。所以对腾讯域名不挂 bundle，让 esp-tls 落入
       CONFIG_ESP_TLS_SKIP_SERVER_CERT_VERIFY 的 VERIFY_NONE 分支；
       SNI 仍保留（skip_cert_common_name_check=false）。
       注意：不要设置 skip_cert_common_name_check=true —— 那会连带禁用 SNI
       （mbedtls_ssl_set_hostname(NULL)），open-meteo 在 Cloudflare 后面，
       无 SNI 时服务器不返回正常响应头，表现为 ESP_ERR_HTTP_FETCH_HEADER
       （TLS 握手成功但读头失败）。证书验证已由全局 CONFIG 跳过，SNI 保留。 */
    if (strstr(url, "web.ifzq.gtimg.cn") != NULL)
        cfg.crt_bundle_attach = NULL;
    cfg.skip_cert_common_name_check = false;

    /* —— RX 缓冲自适应 ——
       esp_http_client_init() 内部会一次性 malloc(buffer_size_rx) + malloc(buffer_size_tx)
       （见 IDF esp_http_client.c:919-927），失败即打印 "Allocation failed" 并返回 NULL。
       本机无 PSRAM：开机 WiFi 起来后堆只剩几十 KB，且"最大连续块"常常不到 16KB
       （实测 post-net: free=74KB / largest=64KB，连上 AP 后进一步缩水），
       所以固定 16KB 必然时好时坏。这里从大到小逐档试，
       哪一档能拿到就用哪一档 —— RX 大小只影响每次 socket read 的粒度，
       不影响能接收的总长度（on_data 流式写入调用方缓冲、无长度上限）。 */
    static const int kRx[] = { 16384, 8192, 4096, 2048 };
    const size_t kRxN = sizeof(kRx) / sizeof(kRx[0]);
    esp_http_client_handle_t cl = NULL;
    int used_rx = 0;
    for (size_t i = 0; i < kRxN; i++) {
        cfg.buffer_size = kRx[i];
        cl = esp_http_client_init(&cfg);
        if (cl) { used_rx = kRx[i]; break; }
        ESP_LOGW(TAG, "init 失败(rx=%d) 降档重试", kRx[i]);
    }
    if (!cl) {
        ESP_LOGE(TAG, "client init failed: rx 降档至 %d 仍失败 free=%u largest=%u",
                 kRx[kRxN - 1],
                 (unsigned)esp_get_free_heap_size(),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
        return false;
    }
    ESP_LOGE(TAG, "[h] rx=%d free=%u largest=%u", used_rx,
             (unsigned)esp_get_free_heap_size(),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));

    esp_err_t err = esp_http_client_perform(cl);
    esp_http_client_cleanup(cl);
    ESP_LOGE(TAG, "[h] after perform err=%d n=%u free=%u largest=%u",
             (int)err, (unsigned)s.len,
             (unsigned)esp_get_free_heap_size(),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));

    if (err != ESP_OK) {
        if (err == ESP_ERR_HTTP_FETCH_HEADER)
            ESP_LOGW(TAG, "GET %s failed: 读取响应头失败(头过大或缓冲不足) %s", url, esp_err_to_name(err));
        else
            ESP_LOGW(TAG, "GET %s failed: %s", url, esp_err_to_name(err));
        return false;
    }
    ESP_LOGD(TAG, "GET %s: %u bytes", url, (unsigned)s.len);
    return s.len > 0;
}
