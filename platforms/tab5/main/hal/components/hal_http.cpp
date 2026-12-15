/*
 * ESP-IDF HTTP implementation using esp_http_client.
 * Thread-safe: each call creates its own client handle.
 */
#include "../hal_esp32.h"
#include <mooncake_log.h>
#include <esp_http_client.h>
#include <esp_crt_bundle.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>
#include <utility>

static const std::string _tag = "hal-http";

// ─── 网络活性记账 ───
// esp_hosted SDIO 传输层在堆耗尽丢包后可能静默僵死：WiFi 名义在线、永远
// 不来 DISCONNECTED 事件，但所有 TCP 连接 select() 超时（2026-11-12 哑死
// 30+ 分钟直到手动复位）。perform 返回 ESP_OK 即通路健康——哪怕 4xx/5xx
// 也证明包能走通。hal_wifi 的活性看门狗：有请求、无成功、持续 5 分钟 →
// esp_restart 自愈（每次重启后 WiFi 均 ~14s 恢复，实测多轮）。
std::atomic<uint32_t> HalEsp32::net_last_attempt_tick{0};
std::atomic<uint32_t> HalEsp32::net_last_ok_tick{0};

static esp_err_t _net_perform(esp_http_client_handle_t client)
{
    HalEsp32::net_last_attempt_tick.store(xTaskGetTickCount());
    esp_err_t err = esp_http_client_perform(client);
    if (err == ESP_OK)
        HalEsp32::net_last_ok_tick.store(xTaskGetTickCount());
    return err;
}

static bool _is_claude_gateway_url(const std::string& url)
{
    return url.find(":8769/api/claude/message") != std::string::npos
        || url.find(":8770/api/") != std::string::npos;
}

// email-status-server.py 在 8768 端口, 读 /tmp/email-status.json 缓存.
// 比 hermes IMAP 快 (<10ms), 1s timeout 足够; 给点余量用 3s.
// /api/ssq/ticket: 服务端 OCR 4-8s, 反光废片多方向重试 + VLM 补全可到 ~16s,
// 默认 10s 会假超时 (2026-11-01 实测 photo3 15.7s)。
static bool _is_slow_hermes_url(const std::string& url)
{
    return url.find(":8768/api/email/status") != std::string::npos
        || url.find(":8766/api/ssq/") != std::string::npos
        // /api/mail/*: Tab5 邮件客户端直连 IMAP (mail_client.py 会话复用下
        // 列表/文件夹 1-6s, 冷连接+聚合更久), 30s 档
        || url.find(":8768/api/mail/") != std::string::npos
        // /yt/search: yt-dlp 冷搜 ~10-25s (服务端缓存 10min, 热搜毫秒级)
        || url.find(":8766/yt/search") != std::string::npos;
}

// /yt/prepare: 油管外放前预热管线, 冷启动 resolve+下载头+首段 15-60s (慢网更久),
// 30s 慢档也会假超时 → 单独 100s (服务端有限流/单飞护栏, 长等不会放大请求)
static int _http_get_timeout_ms(const std::string& url)
{
    if (url.find(":8766/yt/prepare/") != std::string::npos) return 100000;
    // /yt/subs: yt-dlp :ytsubs 多页续拉 (服务端 30s 上限+开销), 30s 慢档会假超时
    if (url.find(":8766/yt/subs") != std::string::npos) return 45000;
    return _is_slow_hermes_url(url) ? 30000 : 10000;
}

// 事件回调共享上下文: body 之外还要收响应头 (ETag 等协商头)
typedef struct {
    std::string* body;
    std::vector<std::pair<std::string, std::string>>* resp_headers;
} _http_ctx_t;

// HTTP 瞬态缓冲一律越过 CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL (16KB) 阈值分配,
// 全落 PSRAM: esp_http_client 每次请求都会 init/alloc RX buffer, body 字符串
// 也是一次性的; 落内部堆的 alloc/free 循环是内部堆碎片化的主要搅拌源
// (2026-11-12 SDIO 181B 分配失败断言重启的根因链)。PSRAM 32MB, 随便用。
static constexpr size_t kPsramBufThreshold = 20480;

static esp_err_t _http_event_handler(esp_http_client_event_t* evt)
{
    auto* ctx = static_cast<_http_ctx_t*>(evt->user_data);
    if (evt->event_id == HTTP_EVENT_ON_HEADER && ctx && ctx->resp_headers) {
        ctx->resp_headers->emplace_back(evt->header_key, evt->header_value ? evt->header_value : "");
        return ESP_OK;
    }
    if (evt->event_id == HTTP_EVENT_ON_DATA && ctx && ctx->body && evt->data_len > 0) {
        // 首块数据时按 Content-Length 一次性预留: std::string 逐块 append 会
        // 扩容 realloc 多次, 小容量落内部堆, 每次轮询都给内部堆留一串碎片
        // (2026-11-07 邮件 158KB×2/分钟把内部堆搅碎实锤)。一次性的大块
        // (>16KB) 经 CONFIG_SPIRAM_USE_MALLOC 直接落 PSRAM。
        if (ctx->body->capacity() < kPsramBufThreshold) {
            int64_t len = esp_http_client_get_content_length(evt->client);
            if (len > (int64_t)ctx->body->capacity() && len <= 8 * 1024 * 1024)
                ctx->body->reserve((size_t)len + 1);
        }
        ctx->body->append(static_cast<const char*>(evt->data), evt->data_len);
    }
    return ESP_OK;
}

hal::HalBase::HttpResponse_t HalEsp32::httpGet(
    const std::string& url,
    const std::vector<std::pair<std::string, std::string>>& headers)
{
    HttpResponse_t resp;
    std::string body;
    body.reserve(kPsramBufThreshold);   // PSRAM: 见 kPsramBufThreshold 注释
    _http_ctx_t ctx{&body, &resp.resp_headers};

    esp_http_client_config_t config = {};
    config.url            = url.c_str();
    config.event_handler  = _http_event_handler;
    config.user_data      = &ctx;
    config.timeout_ms     = _http_get_timeout_ms(url);
    config.buffer_size    = kPsramBufThreshold;
    config.buffer_size_tx = 512;
    // https 必须给服务器校验选项, 否则 esp-tls 拒绝建连
    // ("No server verification option set", 2026-10-27 指数页 qt.gtimg.cn 实锤).
    // 证书 bundle (sdkconfig CONFIG_MBEDTLS_CERTIFICATE_BUNDLE=y) 覆盖主流 CA.
    config.crt_bundle_attach = esp_crt_bundle_attach;

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) { mclog::tagWarn(_tag, "init failed"); return resp; }

    for (auto& [k, v] : headers)
        esp_http_client_set_header(client, k.c_str(), v.c_str());

    esp_err_t err = _net_perform(client);
    if (err == ESP_OK) {
        resp.status = esp_http_client_get_status_code(client);
        resp.ok     = (resp.status >= 200 && resp.status < 300);
        resp.body   = std::move(body);
    } else {
        mclog::tagWarn(_tag, "GET {} failed: {} (status={})", url,
                       esp_err_to_name(err), esp_http_client_get_status_code(client));
    }

    esp_http_client_cleanup(client);
    return resp;
}

hal::HalBase::HttpResponse_t HalEsp32::httpPost(
    const std::string& url,
    const std::string& post_data,
    const std::vector<std::pair<std::string, std::string>>& headers)
{
    HttpResponse_t resp;
    std::string body;
    body.reserve(kPsramBufThreshold);   // PSRAM: 见 kPsramBufThreshold 注释
    _http_ctx_t ctx{&body, &resp.resp_headers};

    esp_http_client_config_t config = {};
    config.url            = url.c_str();
    config.method         = HTTP_METHOD_POST;
    config.event_handler  = _http_event_handler;
    config.user_data      = &ctx;
    // ssq/ticket: 服务端多方向×逐行×3变换 OCR 全管线 >10s, 60s 上限
    // /api/mail/send: SMTP_SSL 登录+发信 15s 超时 + 发后 IMAP APPEND 已发送,
    // 再加 TLS/网络余量 → 40s
    config.timeout_ms     = _is_claude_gateway_url(url) ? 240000
                          : (url.find("/api/ssq/ticket") != std::string::npos ? 60000
                          : (url.find(":8768/api/mail/") != std::string::npos ? 40000 : 10000));
    config.buffer_size    = kPsramBufThreshold;
    config.buffer_size_tx = 2048;
    config.crt_bundle_attach = esp_crt_bundle_attach;

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) { mclog::tagWarn(_tag, "init failed"); return resp; }

    for (auto& [k, v] : headers)
        esp_http_client_set_header(client, k.c_str(), v.c_str());

    esp_http_client_set_post_field(client, post_data.c_str(), (int)post_data.size());

    esp_err_t err = _net_perform(client);
    if (err == ESP_OK) {
        resp.status = esp_http_client_get_status_code(client);
        resp.ok     = (resp.status >= 200 && resp.status < 300);
        resp.body   = std::move(body);
    } else {
        mclog::tagWarn(_tag, "POST {} failed: {}", url, esp_err_to_name(err));
    }

    esp_http_client_cleanup(client);
    return resp;
}

hal::HalBase::HttpResponse_t HalEsp32::httpPut(
    const std::string& url,
    const std::string& put_data,
    const std::vector<std::pair<std::string, std::string>>& headers)
{
    HttpResponse_t resp;
    std::string body;
    body.reserve(kPsramBufThreshold);   // PSRAM: 见 kPsramBufThreshold 注释

    _http_ctx_t ctx{&body, &resp.resp_headers};

    esp_http_client_config_t config = {};
    config.url            = url.c_str();
    config.method         = HTTP_METHOD_PUT;
    config.event_handler  = _http_event_handler;
    config.user_data      = &ctx;
    config.timeout_ms     = 10000;
    config.buffer_size    = kPsramBufThreshold;
    config.buffer_size_tx = 2048;
    config.crt_bundle_attach = esp_crt_bundle_attach;

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) { mclog::tagWarn(_tag, "init failed"); return resp; }

    for (auto& [k, v] : headers)
        esp_http_client_set_header(client, k.c_str(), v.c_str());

    esp_http_client_set_post_field(client, put_data.c_str(), (int)put_data.size());

    esp_err_t err = _net_perform(client);
    if (err == ESP_OK) {
        resp.status = esp_http_client_get_status_code(client);
        resp.ok     = (resp.status >= 200 && resp.status < 300);
        resp.body   = std::move(body);
    } else {
        mclog::tagWarn(_tag, "PUT {} failed: {}", url, esp_err_to_name(err));
    }

    esp_http_client_cleanup(client);
    return resp;
}

hal::HalBase::HttpResponse_t HalEsp32::httpDelete(
    const std::string& url,
    const std::vector<std::pair<std::string, std::string>>& headers)
{
    HttpResponse_t resp;
    std::string body;
    body.reserve(kPsramBufThreshold);

    _http_ctx_t ctx{&body, &resp.resp_headers};

    esp_http_client_config_t config = {};
    config.url            = url.c_str();
    config.method         = HTTP_METHOD_DELETE;
    config.event_handler  = _http_event_handler;
    config.user_data      = &ctx;
    config.timeout_ms     = 10000;
    config.buffer_size    = kPsramBufThreshold;
    config.buffer_size_tx = 2048;
    config.crt_bundle_attach = esp_crt_bundle_attach;

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) { mclog::tagWarn(_tag, "init failed"); return resp; }

    for (auto& [k, v] : headers)
        esp_http_client_set_header(client, k.c_str(), v.c_str());

    esp_err_t err = _net_perform(client);
    if (err == ESP_OK) {
        resp.status = esp_http_client_get_status_code(client);
        resp.ok     = (resp.status >= 200 && resp.status < 300);
        resp.body   = std::move(body);
    } else {
        mclog::tagWarn(_tag, "DELETE {} failed: {}", url, esp_err_to_name(err));
    }

    esp_http_client_cleanup(client);
    return resp;
}

// ── Keep-alive POST for high-frequency callers ──────────────────────────────
// The mobile-base lease frames run at up to 20 Hz; a fresh TCP handshake per
// request dominated the round-trip time and dropped the short lease on Wi-Fi
// jitter. This path caches one esp_http_client per origin so the server's
// keep-alive connection is reused. Calls are serialized by mutex; the event
// handler reads a static body pointer that is valid only inside the lock.
static std::mutex s_keepalive_mutex;
static esp_http_client_handle_t s_keepalive_client = nullptr;
static std::string s_keepalive_origin;
static std::string* s_keepalive_body = nullptr;

static esp_err_t _keepalive_event_handler(esp_http_client_event_t* evt)
{
    if (evt->event_id == HTTP_EVENT_ON_DATA && s_keepalive_body && evt->data_len > 0)
        s_keepalive_body->append(static_cast<const char*>(evt->data), evt->data_len);
    return ESP_OK;
}

static void _keepalive_cleanup()
{
    if (s_keepalive_client) {
        esp_http_client_cleanup(s_keepalive_client);
        s_keepalive_client = nullptr;
    }
    s_keepalive_origin.clear();
}

hal::HalBase::HttpResponse_t HalEsp32::httpPostKeepAlive(
    const std::string& url,
    const std::string& post_data,
    const std::vector<std::pair<std::string, std::string>>& headers)
{
    auto scheme = url.find("://");
    auto slash = (scheme == std::string::npos) ? std::string::npos
                                               : url.find('/', scheme + 3);
    const std::string origin =
        (slash == std::string::npos) ? url : url.substr(0, slash);

    std::lock_guard<std::mutex> lock(s_keepalive_mutex);
    if (s_keepalive_client && s_keepalive_origin != origin)
        _keepalive_cleanup();

    for (int attempt = 0; attempt < 2; ++attempt) {
        if (!s_keepalive_client) {
    esp_http_client_config_t config = {};
            config.url               = url.c_str();
            config.method            = HTTP_METHOD_POST;
            config.event_handler     = _keepalive_event_handler;
            config.timeout_ms        = 3000;
            config.buffer_size       = kPsramBufThreshold;
            config.buffer_size_tx    = 2048;
            config.keep_alive_enable = true;
            config.crt_bundle_attach = esp_crt_bundle_attach;
            s_keepalive_client = esp_http_client_init(&config);
            if (!s_keepalive_client) {
                mclog::tagWarn(_tag, "keep-alive init failed");
                _keepalive_cleanup();
                return {};
            }
            s_keepalive_origin = origin;
            for (auto& [k, v] : headers)
                esp_http_client_set_header(s_keepalive_client, k.c_str(), v.c_str());
        }

        std::string body;
        body.reserve(kPsramBufThreshold);   // PSRAM: 见 kPsramBufThreshold 注释
        s_keepalive_body = &body;
        esp_http_client_set_url(s_keepalive_client, url.c_str());
        esp_http_client_set_post_field(s_keepalive_client, post_data.c_str(),
                                       static_cast<int>(post_data.size()));
        esp_err_t err = _net_perform(s_keepalive_client);
        s_keepalive_body = nullptr;
        if (err == ESP_OK) {
            HttpResponse_t resp;
            resp.status = esp_http_client_get_status_code(s_keepalive_client);
            resp.ok     = (resp.status >= 200 && resp.status < 300);
            resp.body   = std::move(body);
            return resp;
        }
        // Stale idle connection or transport error: rebuild once.
        mclog::tagWarn(_tag, "keep-alive POST {} failed: {} (attempt {})",
                       url, esp_err_to_name(err), attempt);
        _keepalive_cleanup();
    }
    return {};
}
