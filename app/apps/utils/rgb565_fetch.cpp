#include "rgb565_fetch.h"
#include <hal/hal.h>
#include <cstdlib>
#include <cstring>

#ifndef PLATFORM_BUILD_DESKTOP
#include <esp_heap_caps.h>
#include <esp_http_client.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include "wifi_ps_hold.h"
#endif

extern "C" int web_jpeg_to_rgb565(const uint8_t* jpg, int jpg_len, uint16_t* out, int out_bytes);

extern "C" int web_fetch_bin(const char* url, uint8_t* out, int cap);

namespace rgb565 {

void* alloc(int w, int h)
{
    const size_t bytes = (size_t)w * h * 2;
#ifndef PLATFORM_BUILD_DESKTOP
    void* b = heap_caps_malloc(sizeof(lv_image_dsc_t) + bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#else
    void* b = malloc(sizeof(lv_image_dsc_t) + bytes);
#endif
    if (!b) return nullptr;
    auto* dsc = static_cast<lv_image_dsc_t*>(b);
    memset(dsc, 0, sizeof(*dsc));
    dsc->header.magic = LV_IMAGE_HEADER_MAGIC;
    dsc->header.cf = LV_COLOR_FORMAT_RGB565;
    dsc->header.w = w;
    dsc->header.h = h;
    dsc->header.stride = w * 2;
    dsc->data_size = bytes;
    dsc->data = static_cast<const uint8_t*>(b) + sizeof(lv_image_dsc_t);
    return b;
}

void release(void* buf)
{
    if (!buf) return;
#ifndef PLATFORM_BUILD_DESKTOP
    heap_caps_free(buf);
#else
    ::free(buf);
#endif
}

bool download(const std::string& url, void* buf)
{
    auto* dsc = static_cast<lv_image_dsc_t*>(buf);
    const int bytes = (int)dsc->data_size;
    char* dst = const_cast<char*>(reinterpret_cast<const char*>(dsc->data));

#if defined(PLATFORM_BUILD_WEB)
    // web: 直接拉原始 RGB565 (无解码), 经 web_fetch.cpp S4 通道 ——
    // 命令区(wasm 线性内存) → proxy-main lv_timer 转发 → 页面原生 fetch
    int n = web_fetch_bin(url.c_str(), (uint8_t*)dst, bytes);
    GetHAL()->uartMonitorSend("rgb n=" + std::to_string(n) + " want=" + std::to_string(bytes));
    return n == (int)bytes;
#elif defined(PLATFORM_BUILD_DESKTOP)
    auto resp = GetHAL()->httpGet(url);
    if (!resp.ok || resp.status != 200 || (int)resp.body.size() != bytes) return false;
    memcpy(dst, resp.body.data(), bytes);
    return true;
#else
    // 取图期间关 WiFi 省电 (省电下入站被信标节拍卡住, 慢 2~3 倍); 停下来 3s 自动恢复
    wifi_ps::touch();
    esp_http_client_config_t cfg = {};
    cfg.url = url.c_str();
    cfg.timeout_ms = 15000;
    esp_http_client_handle_t http = esp_http_client_init(&cfg);
    if (!http) return false;
    bool ok = false;
    if (esp_http_client_open(http, 0) == ESP_OK) {
        esp_http_client_fetch_headers(http);
        if (esp_http_client_get_status_code(http) == 200) {
            int len = 0, n;
            while ((n = esp_http_client_read(http, dst + len, bytes - len)) > 0) {
                len += n;
                if (len >= bytes) break;
                if ((len & 0x7FFF) < n) vTaskDelay(pdMS_TO_TICKS(2));   // 每跨 32KB 边界让 2ms
            }
            ok = (len == bytes);
        }
    }
    esp_http_client_close(http);
    esp_http_client_cleanup(http);
    return ok;
#endif
}

// ── JPEG 版取图 (2026-12-28, 仅设备) ──────────────────────────────────────────
// 服务端对同一张图提供 JPEG 端点 (/gallery/thumb.jpg、/gallery/photo.jpg, 质量约 78) 时
// 用它: 体积只有 RGB565 裸像素的 1/6 (缩略图) ~ 1/18 (全屏)。本机 WiFi 链路 (esp_hosted)
// 好的时候往返几毫秒、傍晚坏时段 150~600ms 且吞吐只剩几十 KB/s, 传的字节越少越快
// (真机实测: 全屏图 RGB565 4.6s → JPEG 0.58s, 其中解码约 0.3s)。
//
// 解码用 LVGL 自带的 TJpgD (CONFIG_LV_USE_TJPGD, 已链接进固件): 状态全在本次调用的
// 栈与工作区里, 可在多个 worker 线程并发调用; 输出回调里就地转成 RGB565。
// 不用 P4 硬件 JPEG 解码器: 它的 DMA 描述符要内部 RAM 的对齐分配, 而本机内部 RAM
// 常年是满的 (只剩 RETENT_RAM, 且它不支持对齐分配), jpeg_new_decoder_engine 恒
// ESP_ERR_NO_MEM (2026-12-28 真机实锤; 硬件编码器走同一段申请代码, 同样不可用)。
#ifndef PLATFORM_BUILD_DESKTOP
#include <esp_log.h>
#include "tjpgd.h"

namespace {

struct JpgCtx {
    const uint8_t* src;
    size_t len;
    size_t pos;
    uint16_t* dst;    // RGB565 输出, 行跨度 stride_px 像素
    int stride_px;
};

// TJpgD 输入回调: 读 ndata 字节到 buff; buff 为空 = 跳过 ndata 字节。返回实际字节数,
// 末尾不足 ndata 时做短读 (返回剩余量) —— 解码器消费到 EOI 为止, 文件尾不满一块是常态;
// 只有真的没数据了才返回 0 (→ JDR_INP)。
size_t jpg_in(JDEC* jd, uint8_t* buff, size_t ndata)
{
    auto* c = static_cast<JpgCtx*>(jd->device);
    size_t n = c->len - c->pos;
    if (ndata < n) n = ndata;
    if (buff && n) memcpy(buff, c->src + c->pos, n);
    c->pos += n;
    return n;
}

// TJpgD 输出回调: 每个 MCU 一次, 位图按行紧密排列、每像素 3 字节; 本构建 JD_FORMAT=0
// 且字节序是 B,G,R (见 tjpgd.c jd_mcu_output)。返回 1 = 继续解码, 0 = 中止。
int jpg_out(JDEC* jd, void* bitmap, JRECT* rect)
{
    auto* c = static_cast<JpgCtx*>(jd->device);
    const auto* src = static_cast<const uint8_t*>(bitmap);
    const int w = rect->right - rect->left + 1;
    const int h = rect->bottom - rect->top + 1;
    for (int y = 0; y < h; y++) {
        uint16_t* row = c->dst + (size_t)(rect->top + y) * c->stride_px + rect->left;
        const uint8_t* p = src + (size_t)y * w * 3;
        for (int x = 0; x < w; x++, p += 3)
            row[x] = (uint16_t)(((p[2] & 0xF8) << 8) | ((p[1] & 0xFC) << 3) | (p[0] >> 3));
    }
    return 1;   // ⚠️ 必须返回 1 才会继续: 返回 0 = 中止 (jd_decomp 回 JDR_INTR)
}

// GET url → PSRAM 缓冲 (须带 Content-Length 且不超过 cap); 失败返回 nullptr
uint8_t* http_fetch_all(const std::string& url, int cap, int& len)
{
    len = 0;
    wifi_ps::touch();   // 取图期间关 WiFi 省电, 同 download()
    esp_http_client_config_t cfg = {};
    cfg.url = url.c_str();
    cfg.timeout_ms = 15000;
    esp_http_client_handle_t http = esp_http_client_init(&cfg);
    if (!http) return nullptr;
    uint8_t* buf = nullptr;
    if (esp_http_client_open(http, 0) == ESP_OK) {
        const int64_t cl = esp_http_client_fetch_headers(http);
        if (esp_http_client_get_status_code(http) == 200 && cl > 0 && cl <= cap) {
            buf = (uint8_t*)heap_caps_malloc((size_t)cl, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            int n = 0;
            while (buf && len < (int)cl && (n = esp_http_client_read(http, (char*)buf + len, (int)cl - len)) > 0)
                len += n;
            if (len != (int)cl) {
                heap_caps_free(buf);
                buf = nullptr;
            }
        }
    }
    esp_http_client_close(http);
    esp_http_client_cleanup(http);
    return buf;
}

}  // namespace

bool download_jpeg(const std::string& url, void* buf)
{
    auto* dsc = static_cast<lv_image_dsc_t*>(buf);
    const uint32_t t0 = GetHAL()->millis();
    int jlen = 0;
    uint8_t* jpg = http_fetch_all(url, 2 * 1024 * 1024, jlen);
    if (!jpg) return false;
    const uint32_t t_dl = GetHAL()->millis();

    // 工作区 = 512B 流缓冲 + 4 张哈夫曼码表 (各最多约 784B) + 量化表 + IDCT/MCU 缓冲,
    // 典型图片刚好在 4KB 上下浮动 (LVGL 自用 4KB 属临界), 给足 16KB; 放 PSRAM, 不占内部 RAM。
    constexpr size_t kWork = 16384;
    void* work = heap_caps_malloc(kWork, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    JDEC jd;
    bool ok = false;
    if (work) {
        JpgCtx ctx{jpg, (size_t)jlen, 0,
                   reinterpret_cast<uint16_t*>(const_cast<uint8_t*>(dsc->data)), (int)dsc->header.w};
        JRESULT rc = jd_prepare(&jd, jpg_in, work, kWork, &ctx);
        if (rc != JDR_OK) {
            ESP_LOGW("rgb565", "jpeg %dx%d: jd_prepare failed (%d)", (int)dsc->header.w, (int)dsc->header.h, (int)rc);
        } else if (jd.width != dsc->header.w || jd.height != dsc->header.h) {
            ESP_LOGW("rgb565", "jpeg is %ux%u, expected %dx%d", jd.width, jd.height, (int)dsc->header.w, (int)dsc->header.h);
        } else {
            rc = jd_decomp(&jd, jpg_out, 0);
            if (rc != JDR_OK) ESP_LOGW("rgb565", "jpeg %dx%d: jd_decomp failed (%d)", (int)dsc->header.w, (int)dsc->header.h, (int)rc);
            ok = rc == JDR_OK;
        }
    }
    heap_caps_free(work);
    heap_caps_free(jpg);
    // 大图打一行耗时 (下载 / 解码分开): 以后再慢能直接看出卡在哪一段
    if (dsc->header.w >= 640)
        ESP_LOGI("rgb565", "jpeg %dx%d %d B: dl %lu ms + decode %lu ms", (int)dsc->header.w,
                 (int)dsc->header.h, jlen, (unsigned long)(t_dl - t0),
                 (unsigned long)(GetHAL()->millis() - t_dl));
    return ok;
}
#endif  // !PLATFORM_BUILD_DESKTOP

}  // namespace rgb565
