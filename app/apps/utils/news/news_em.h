#pragma once
// 东方财富 7x24 快讯 (主页新闻卡第二页, 2027-01-01; 与 oneapp 主页卡同款)。
// 设备直连 np-weblist.eastmoney.com getFastNewsList (最新 50 条), 解析为与 RSS
// 条目同形的 {t 标题, d 摘要, ts 发稿时间 "YYYY-MM-DD HH:MM:SS"}。进程内缓存 90s
// TTL (oneapp 同款); 失败留旧缓存, 30s 后再试 (60s 仪表轮询不会打爆接口)。
// ⚠ 不带 Referer: 东财 WAF 见外站 Referer 直接回 567 挑战页 (oneapp 2027-01-01
//   无头/有头 Chrome 六组对照实锤: 默认 Referer 全败, no-referrer 全过);
//   esp_http_client 默认不发 Referer, 只给 UA 即可 (同日 curl 复核: 仅 Origin /
//   无 Referer 均 200 + ACAO:*; 带 apisz.top Referer = 567)。
// 调用方须在自己的 worker 线程 (阻塞 HTTP, 12s 超时)。
#include <hal/hal.h>
#include <string>
#include <vector>
#include <mutex>
#include <ctime>
#include <mooncake_log.h>
#include "../psram_json.h"
#include "news_rss.h"

namespace news_em {

struct EmItem { std::string t, d, ts; };

inline constexpr const char* URL =
    "https://np-weblist.eastmoney.com/comm/web/getFastNewsList?client=web&biz=web_724&fastColumn=102&sortEnd=&pageSize=50&req_trace=";
inline constexpr int64_t TTL_S   = 90;    // 成功缓存有效期
inline constexpr int64_t RETRY_S = 30;    // 失败后多久再试
inline constexpr const char* CAT  = "东财";   // 卡上前缀「【东财】」/ 详情弹窗标题 (2027-01-01 阿皮: 由「东方财富 7x24」改短)

// 按 UTF-8 字符数截前 n 字 (标题回退用; 不切半个多字节序列)
inline std::string utf8_head(const std::string& s, size_t n)
{
    size_t bytes = 0, chars = 0;
    while (bytes < s.size() && chars < n) {
        bytes++;
        if ((bytes >= s.size()) || ((unsigned char)s[bytes] & 0xC0) != 0x80) chars++;
    }
    return s.substr(0, bytes);
}

// 返回缓存快照 (可能为空 = 还没拉到 / 网络不通)。过期才真正请求。
inline std::vector<EmItem> items()
{
    static std::mutex          s_mx;
    static std::vector<EmItem> s_items;
    static int64_t             s_at = 0;   // 最近一次尝试 (成功或失败) 的 epoch
    std::lock_guard<std::mutex> lk(s_mx);
    const int64_t now = (int64_t)time(nullptr);
    if (s_at != 0 && now - s_at < TTL_S) return s_items;

    std::string url = std::string(URL) + std::to_string((long long)now * 1000);
    auto resp = GetHAL()->httpGet(url, {{"User-Agent", news_rss::UA},
                                        {"Accept", "application/json, text/plain, */*"}});
    auto keepOld = [&](const char* why, int status) {
        mclog::tagWarn("newsem", "fetch failed ({} status={}), keep {} cached items",
                       why, status, (int)s_items.size());
        s_at = now - TTL_S + RETRY_S;      // 30s 后再试; 旧缓存照用
        return s_items;
    };
    if (!resp.ok) return keepOld("http", resp.status);

    std::vector<EmItem> out;
    auto j = PsramJson::parse(resp.body, nullptr, false);   // 不抛异常, 坏 JSON → discarded
    if (!j.is_discarded() && j.contains("data") && j["data"].contains("fastNewsList")
        && j["data"]["fastNewsList"].is_array()) {
        out.reserve(50);
        for (const auto& x : j["data"]["fastNewsList"]) {
            EmItem it;
            it.d  = news_rss::clean_text(x.value("summary", std::string()), 600);
            it.t  = news_rss::clean_text(x.value("title", std::string()), 120);
            if (it.t.empty()) it.t = utf8_head(it.d, 60);   // 无标题快讯拿摘要前 60 字当标题 (oneapp 同款)
            if (it.t.empty()) continue;
            it.ts = news_rss::clean_text(x.value("showTime", std::string()), 19);
            out.push_back(std::move(it));
        }
    }
    if (out.empty()) return keepOld("empty", resp.status);
    s_at = now;
    s_items = std::move(out);
    mclog::tagInfo("newsem", "fetched {} items", (int)s_items.size());
    return s_items;
}

}  // namespace news_em
