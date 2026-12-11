/*
 * http_fetch.h —— 公网 HTTP(S) GET 文本拉取（天气/行情用）。
 * https 使用 ESP-IDF 系统证书包（CONFIG_MBEDTLS_CERTIFICATE_BUNDLE）。
 */
#ifndef HANINK_HTTP_FETCH_H
#define HANINK_HTTP_FETCH_H


#ifdef __cplusplus
extern "C" {
#endif
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* GET 拉取文本。结果写入 out（截断到 out_len-1 并补 NUL），成功返回 true。 */
bool http_fetch_text(const char *url, char *out, size_t out_len, uint32_t timeout_ms);


#ifdef __cplusplus
}
#endif
#endif /* HANINK_HTTP_FETCH_H */
