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

static constexpr int64_t kMaxBodyReserve = 8 * 1024 * 1024;

// 首块数据时按 Content-Length 一次性预留: std::string 逐块 append 会扩容 realloc
// 多次 (1.76MB 的照片要翻 7 倍), 大块经 CONFIG_SPIRAM_USE_MALLOC 直接落 PSRAM。
// ⚠️ 外层条件曾写成 capacity() < kPsramBufThreshold —— 调用方已无条件
// reserve(20480), 恒假, 这段预留从未执行过 (2026-12-28 修: 直接与 len 比)。
static void _body_append(std::string& body, esp_http_client_handle_t client, const char* data, int len)
{
    int64_t cl = esp_http_client_get_content_length(client);
    if (cl > (int64_t)body.capacity() && cl <= kMaxBodyReserve) body.reserve((size_t)cl + 1);
    body.append(data, len);
}

static esp_err_t _http_event_handler(esp_http_client_event_t* evt)
{
    auto* ctx = static_cast<_http_ctx_t*>(evt->user_data);
    if (evt->event_id == HTTP_EVENT_ON_HEADER && ctx && ctx->resp_headers) {
        ctx->resp_headers->emplace_back(evt->header_key, evt->header_value ? evt->header_value : "");
        return ESP_OK;
    }
    if (evt->event_id == HTTP_EVENT_ON_DATA && ctx && ctx->body && evt->data_len > 0)
        _body_append(*ctx->body, evt->client, static_cast<const char*>(evt->data), evt->data_len);
    return ESP_OK;
}

// ─── GET 连接复用 (2026-12-28) ─────────────────────────────────────────────
// 此前每个请求都 init/cleanup 一次 esp_http_client: 每个 HTTPS 请求 = 一次完整
// TLS 握手 (P4 上是软件非对称运算, 数百毫秒级 CPU)。盯盘时 qt.gtimg.cn 5s 一发、
// 主页 oneapp 日程每分钟一发, 握手开销远大于请求本身。
//
// 按 origin 缓存 keep-alive 连接 (httpPostKeepAlive 的机制推广到 GET):
//   · 一把全局互斥锁, try_lock 拿不到就退回一次性连接 —— 复用从不阻塞别的
//     请求, 并行度与旧行为完全一致 (大下载不会被同 origin 的请求堵住);
//   · 固定 4 个槽, 同 origin 命中复用, 没空槽时轮转顶掉一个;
//   · 复用前清掉上一请求设过的自定义头 (否则换 token 后仍带旧凭证);
//   · 传输错误 (服务端已关空闲连接等) → 清掉该槽重建重试一次。
// 响应体/响应头经静态指针交给事件回调 (复用句柄改不了 user_data), 持锁期间有效。
static constexpr int kKaSlots = 4;
struct KaSlot {
    esp_http_client_handle_t client = nullptr;
    std::string             origin;
    std::vector<std::string> header_keys;   // 句柄上现存的请求头
    bool                    warm = false;   // 本句柄上有过一次成功: 之后失败才算连接过期
    uint32_t                served = 0;     // 串口验证用 (第 2 次成功打一条 reused 日志)
};
static KaSlot    s_ka[kKaSlots];
static int       s_ka_victim = 0;
static std::mutex s_ka_mtx;                 // 持有者独占 s_ka* 与下面两个指针
static std::string* s_ka_body                                             = nullptr;
static std::vector<std::pair<std::string, std::string>>* s_ka_hdrs        = nullptr;

static esp_err_t _ka_event_handler(esp_http_client_event_t* evt)
{
    if (evt->event_id == HTTP_EVENT_ON_HEADER && s_ka_hdrs)
        s_ka_hdrs->emplace_back(evt->header_key, evt->header_value ? evt->header_value : "");
    else if (evt->event_id == HTTP_EVENT_ON_DATA && s_ka_body && evt->data_len > 0)
        _body_append(*s_ka_body, evt->client, static_cast<const char*>(evt->data), evt->data_len);
    return ESP_OK;
}

static std::string _origin_of(const std::string& url)
{
    auto scheme = url.find("://");
    auto slash  = (scheme == std::string::npos) ? std::string::npos : url.find('/', scheme + 3);
    return (slash == std::string::npos) ? url : url.substr(0, slash);
}

static esp_http_client_handle_t _ka_open(const std::string& origin)
{
    // ⚠️ url 指针必须活到 init 返回。曾写成 (origin + "/").c_str(): 临时量本行
    // 即析构, init 读到悬垂串 → 每个 GET 都报 "HTTP_CLIENT: invalid host" 后
    // 回落一次性连接, 复用从未生效 (2026-12-28 真机串口实锤)。
    const std::string init_url = origin + "/";   // init 只用 scheme/host/port
    esp_http_client_config_t config = {};
    config.url               = init_url.c_str();
    config.method            = HTTP_METHOD_GET;
    config.event_handler     = _ka_event_handler;
    config.timeout_ms        = 10000;                    // 每次请求按 URL 重设
    config.buffer_size       = kPsramBufThreshold;
    // 请求行 (method+path+query) 必须整个装进 TX buffer, 超长直接
    // "Out of buffer"→ESP_FAIL (esp_http_client.c http_client_prepare_first_line).
    // 东财 dataapi 长过滤器 URL ~630 字符, 512 必炸 (2027-01-02 实锤) → 2048 与 POST 同档.
    config.buffer_size_tx    = 2048;
    config.keep_alive_enable = true;
    // https 必须给服务器校验选项, 否则 esp-tls 拒绝建连 (见 httpGet 注释)
    config.crt_bundle_attach = esp_crt_bundle_attach;
    return esp_http_client_init(&config);
}

static void _ka_close(KaSlot& s)
{
    if (s.client) esp_http_client_cleanup(s.client);
    s.client = nullptr;
    s.origin.clear();
    s.header_keys.clear();
    s.warm   = false;
    s.served = 0;
}

// 取得 (或新建) origin 的复用槽。返回时已持有 s_ka_mtx, 调用方负责 unlock;
// 全局锁被占或建句柄失败 → nullptr (调用方走一次性连接)。
static KaSlot* _ka_acquire(const std::string& origin)
{
    if (!s_ka_mtx.try_lock()) return nullptr;
    for (auto& s : s_ka) {
        if (s.client && s.origin == origin) return &s;
    }
    KaSlot* slot = nullptr;
    for (auto& s : s_ka) {
        if (!s.client) {
            slot = &s;
            break;
        }
    }
    if (!slot) {   // 无空槽: 轮转顶掉一个
        slot = &s_ka[s_ka_victim];
        s_ka_victim = (s_ka_victim + 1) % kKaSlots;
        _ka_close(*slot);
    }
    slot->client = _ka_open(origin);
    if (!slot->client) {
        s_ka_mtx.unlock();
        return nullptr;
    }
    slot->origin = origin;
    mclog::tagInfo(_tag, "keep-alive GET slot -> {}", origin);
    return slot;
}

static bool _ka_get(KaSlot& s, const std::string& url,
                    const std::vector<std::pair<std::string, std::string>>& headers, int timeout_ms)
{
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (!s.client) {   // 上次失败后重建
            s.origin      = _origin_of(url);
            s.client      = _ka_open(s.origin);
            if (!s.client) return false;
            mclog::tagInfo(_tag, "keep-alive GET slot -> {}", s.origin);
        }
        // 复用句柄: 先清上一请求的自定义头, 再设本次的
        for (auto& k : s.header_keys) esp_http_client_delete_header(s.client, k.c_str());
        s.header_keys.clear();
        for (auto& [k, v] : headers) {
            esp_http_client_set_header(s.client, k.c_str(), v.c_str());
            s.header_keys.push_back(k);
        }
        esp_http_client_set_method(s.client, HTTP_METHOD_GET);
        esp_http_client_set_url(s.client, url.c_str());
        esp_http_client_set_timeout_ms(s.client, timeout_ms);

        esp_err_t err = _net_perform(s.client);
        if (err == ESP_OK) {
            s.warm = true;
            if (++s.served == 2) mclog::tagInfo(_tag, "keep-alive GET reused: {}", s.origin);
            return true;
        }
        // 只「热连接」失败才重建重试一次 (空闲连接已被服务端关掉等)。新句柄首发
        // 就败 = 通路问题, 不重试: 失败语义与一次性连接一致, 离线时不多等一个超时。
        if (!s.warm) {
            mclog::tagWarn(_tag, "GET {} failed: {}", url, esp_err_to_name(err));
            _ka_close(s);
            return false;
        }
        mclog::tagWarn(_tag, "keep-alive GET {} failed: {} (stale connection, retrying)", url, esp_err_to_name(err));
        _ka_close(s);
    }
    return false;
}

hal::HalBase::HttpResponse_t HalEsp32::httpGet(
    const std::string& url,
    const std::vector<std::pair<std::string, std::string>>& headers)
{
    HttpResponse_t resp;
    std::string body;
    body.reserve(kPsramBufThreshold);   // PSRAM: 见 kPsramBufThreshold 注释

    // 先走 keep-alive 复用槽 (同 origin 免 TLS 握手); 锁被占/建句柄失败则回落一次性连接
    if (KaSlot* ka = _ka_acquire(_origin_of(url))) {
        s_ka_body = &body;
        s_ka_hdrs = &resp.resp_headers;
        bool ok   = _ka_get(*ka, url, headers, _http_get_timeout_ms(url));
        if (ok) {
            resp.status = esp_http_client_get_status_code(ka->client);
            resp.ok     = (resp.status >= 200 && resp.status < 300);
        }
        s_ka_body = nullptr;
        s_ka_hdrs = nullptr;
        s_ka_mtx.unlock();
        if (ok) {
            resp.body = std::move(body);
        } else {
            mclog::tagWarn(_tag, "GET {} failed (keep-alive, gave up)", url);
        }
        return resp;   // 两次尝试 (含重建) 都败 = 通路问题, 与一次性连接的失败语义一致
    }

    _http_ctx_t ctx{&body, &resp.resp_headers};

    esp_http_client_config_t config = {};
    config.url            = url.c_str();
    config.event_handler  = _http_event_handler;
    config.user_data      = &ctx;
    config.timeout_ms     = _http_get_timeout_ms(url);
    config.buffer_size    = kPsramBufThreshold;
    config.buffer_size_tx = 2048;   // 请求行含完整 query; 长过滤器 URL 512 必炸 (同 _ka_open 注)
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
static std::vector<std::string> s_keepalive_header_keys;   // 句柄上现存的请求头

static esp_err_t _keepalive_event_handler(esp_http_client_event_t* evt)
{
    if (evt->event_id == HTTP_EVENT_ON_DATA && s_keepalive_body && evt->data_len > 0)
        _body_append(*s_keepalive_body, evt->client, static_cast<const char*>(evt->data), evt->data_len);
    return ESP_OK;
}

static void _keepalive_cleanup()
{
    if (s_keepalive_client) {
        esp_http_client_cleanup(s_keepalive_client);
        s_keepalive_client = nullptr;
    }
    s_keepalive_origin.clear();
    s_keepalive_header_keys.clear();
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
        }

        // 每次请求都重设请求头 (2026-12-28 修): 此前只在建连首帧设置, 同 origin
        // 复用时后续调用传入的 headers 被静默忽略 —— 换 token 后仍带旧凭证。
        for (auto& k : s_keepalive_header_keys) esp_http_client_delete_header(s_keepalive_client, k.c_str());
        s_keepalive_header_keys.clear();
        for (auto& [k, v] : headers) {
            esp_http_client_set_header(s_keepalive_client, k.c_str(), v.c_str());
            s_keepalive_header_keys.push_back(k);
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
