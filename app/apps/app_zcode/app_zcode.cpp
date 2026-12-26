/*
 * ZCode 看板 (app_zcode) — 一眼看 Mac 上 ZCode 正在执行的任务 (2026-12-26)。
 *
 * ZCode 桌面端没有对外开放的任务状态 API (本地 HTTP 口是 Electron 内部通信),
 * 数据来自 Mac 常驻的只读导出服务 zcode_board_exporter.py (platforms/tab5/tools,
 * launchd com.leenzhou.zcode-board, :8797), 它聚合 ZCode 本地会话库后给出:
 *   GET /board  {ok, now, running[], waiting[], idle[], recent[]}  (X-Board-Token)
 * Tab5 直连 Mac, 不经 OrangePi (Mac 不醒就没有任务, 不需要常在线中转)。
 *
 * UI: 顶栏 (标题/连接状态/刷新/返回) + 纵向列表 = 执行中卡片 + 等待确认卡片 +
 * 最近结束 + 空闲会话; 点卡片弹完整清单。前台期间抑制屏保。
 * 轮询: 有任务在跑 3s, 否则 10s; 失败 15s 退避。用时靠本地 tick 给 Mac 时钟
 * 续秒 (设备与 Mac 不需要对钟); 列表只在内容签名变化时重建, 防闪防丢滚动位。
 * 生命周期照 app_schedule (stocks 模式): _requestClose 只发回调, onRunning 失焦
 * 自检拆屏, onClose 兜底。
 */
#include "app_zcode.h"
#include <mooncake_log.h>
#include <hal/hal.h>
#include <nlohmann/json.hpp>
#include "../utils/psram_json.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>

#if __has_include("secrets.h")
#include "secrets.h"
#endif
#ifndef ZCODE_BOARD_URL
#define ZCODE_BOARD_URL "http://192.168.1.161:8797/board"
#endif
#ifndef ZCODE_BOARD_TOKEN
#define ZCODE_BOARD_TOKEN ""
#endif

#ifndef PLATFORM_BUILD_DESKTOP
#include <cbin_font.h>
#include "../utils/assets/assets_partition.h"
#endif

static const char* TAG = "zcode";

// ── 字体 (app_schedule 同款三平台分支) ────────────────────────────────────────
#ifndef PLATFORM_BUILD_DESKTOP
static const lv_font_t* zh_font_lg()
{
    extern const uint8_t font_puhui_common_30_4_bin_start[]
    asm("_binary_font_puhui_common_30_4_bin_start");
    static lv_font_t* f = cbin_font_create((uint8_t*)font_puhui_common_30_4_bin_start);
    return f;
}
static const lv_font_t* zh_font_md()
{
    extern const uint8_t font_puhui_common_30_4_bin_start[]
    asm("_binary_font_puhui_common_30_4_bin_start");
    static lv_font_t* f = []() -> lv_font_t* {
        const uint8_t* p = assets_part::find("font_zh_24");
        return p ? cbin_font_create(const_cast<uint8_t*>(p))
                 : cbin_font_create((uint8_t*)font_puhui_common_30_4_bin_start);
    }();
    return f;
}
static const lv_font_t* zh_font_sm()
{
    // res font_zh_20, 异常回退 md
    static lv_font_t* f = []() -> lv_font_t* {
        const uint8_t* p = assets_part::find("font_zh_20");
        return p ? cbin_font_create(const_cast<uint8_t*>(p)) : nullptr;
    }();
    return f ? f : zh_font_md();
}
#elif defined(PLATFORM_BUILD_WEB)
#include "web_fonts.h"
static const lv_font_t* zh_font_lg() { return webui::font_30(); }
static const lv_font_t* zh_font_md() { return webui::font_24(); }
static const lv_font_t* zh_font_sm() { return webui::font_20(); }
#else
extern "C" const lv_font_t font_puhui_20_4;
static const lv_font_t* zh_font_lg() { return &font_puhui_20_4; }
static const lv_font_t* zh_font_md() { return &font_puhui_20_4; }
static const lv_font_t* zh_font_sm() { return &font_puhui_20_4; }
#endif

// ── 主题快照 (app_schedule 同款) ────────────────────────────────────────────
static uint32_t C_BG, C_CARD, C_CARD0, C_ON, C_ACCENT, C_TEXT, C_TEXT2,
                C_TRACK, C_DANGER, C_OK, C_WARN;
static void snap_theme()
{
    const auto& T = theme::cur();
    C_BG     = T.page;
    C_CARD   = T.card[1];
    C_CARD0  = T.card[0];
    C_ON     = T.press;
    C_ACCENT = T.accent;
    C_TEXT   = T.text_hi;
    C_TEXT2  = T.text_dim;
    C_TRACK  = T.track;
    C_DANGER = T.danger;
    C_OK     = T.ok;
    C_WARN   = T.warn;
}

// ── 小工具 ──────────────────────────────────────────────────────────────────
// 用时: <1 分给秒, <1 时给分秒, 再往上给时分
static std::string fmt_dur(int64_t s)
{
    char buf[48];
    if (s < 60)
        snprintf(buf, sizeof buf, "%lld秒", (long long)s);
    else if (s < 3600)
        snprintf(buf, sizeof buf, "%lld分%02lld秒", (long long)(s / 60),
                 (long long)(s % 60));
    else
        snprintf(buf, sizeof buf, "%lld时%02lld分", (long long)(s / 3600),
                 (long long)((s % 3600) / 60));
    return buf;
}

static const char* outcome_cn(const std::string& o)
{
    if (o == "completed") return "完成";
    if (o == "interrupted") return "中断";
    if (o == "error") return "出错";
    return o.empty() ? "结束" : o.c_str();
}

static uint32_t outcome_color(const std::string& o)
{
    if (o == "completed") return C_OK;
    if (o == "interrupted") return C_WARN;
    if (o == "error") return C_DANGER;
    return C_TEXT2;
}

// 圆角卡片底: 不可滚、不可点 (要点的卡片自己再加 CLICKABLE)
static lv_obj_t* mk_card(lv_obj_t* parent, int w, int h, uint32_t bg)
{
    lv_obj_t* c = lv_obj_create(parent);
    lv_obj_set_size(c, w, h);
    lv_obj_set_style_bg_color(c, lv_color_hex(bg), 0);
    lv_obj_set_style_radius(c, 18, 0);
    lv_obj_set_style_border_width(c, 0, 0);
    lv_obj_set_style_pad_all(c, 0, 0);
    lv_obj_set_style_shadow_width(c, 0, 0);
    lv_obj_clear_flag(c, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(c, LV_OBJ_FLAG_CLICKABLE);   // 基础 lv_obj 默认可点
    return c;
}

// w>0: 定宽单行省略号; w==0: 自适应
static lv_obj_t* mk_label(lv_obj_t* parent, const char* txt, const lv_font_t* f,
                          uint32_t color, int x, int y, int w = 0)
{
    lv_obj_t* l = lv_label_create(parent);
    lv_label_set_text(l, txt);
    lv_obj_set_style_text_font(l, f, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_obj_set_pos(l, x, y);
    if (w > 0) {
        lv_obj_set_width(l, w);
        lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    }
    return l;
}

// 贴右边 (right = 距右缘像素), 文字右对齐
static lv_obj_t* mk_label_r(lv_obj_t* parent, const char* txt, const lv_font_t* f,
                            uint32_t color, int right, int y, int w)
{
    lv_obj_t* l = mk_label(parent, txt, f, color, 0, y, w);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_align(l, LV_ALIGN_TOP_RIGHT, -right, y);
    return l;
}

static lv_obj_t* mk_chip(lv_obj_t* parent, const char* txt, uint32_t bg, int x, int y)
{
    lv_obj_t* chip = mk_card(parent, 116, 36, bg);
    lv_obj_set_pos(chip, x, y);
    lv_obj_set_style_radius(chip, 18, 0);
    lv_obj_t* l = mk_label(chip, txt, zh_font_sm(), theme::ink_on(bg), 0, 0);
    lv_obj_center(l);
    return chip;
}

// "http://host:port/path" → "host:port" (顶栏显示用)
static std::string host_of(const std::string& url)
{
    size_t p = url.find("://");
    std::string s = p == std::string::npos ? url : url.substr(p + 3);
    size_t q = s.find('/');
    if (q != std::string::npos) s = s.substr(0, q);
    return s;
}

// 按估算宽度截断 (不拆 UTF-8 字符): ASCII 约 15px, 中文 30px/字 (3 字节各计 10)
static std::string clip_px(const std::string& s, int max_px)
{
    int w = 0;
    size_t i = 0;
    while (i < s.size()) {
        const unsigned char c = (unsigned char)s[i];
        const size_t n = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
        const int cw = c < 0x80 ? 15 : (int)n * 10;
        if (w + cw > max_px) break;
        w += cw;
        i += n;
    }
    return i >= s.size() ? s : s.substr(0, i) + "…";
}

// ═══════════════════════════ 生命周期 ═══════════════════════════════════════
AppZcode::AppZcode()
{
    setAppInfo().name = "AppZcode";
}

AppZcode::~AppZcode() = default;

void AppZcode::onOpen()
{
    mclog::tagInfo(TAG, "on open");
    if (_scr) _teardown();                    // 残留屏先拆, 幂等重建
    _alive = std::make_shared<bool>(true);    // 成对铁律: 拆屏置 false 后此处重建
    snap_theme();
    _url = GetHAL()->getConfig("zcode_url", ZCODE_BOARD_URL);
    if (_url.empty()) _url = ZCODE_BOARD_URL;
    _token = GetHAL()->getConfig("zcode_tok", "");
    if (_token.empty()) _token = ZCODE_BOARD_TOKEN;
    _host = host_of(_url);
    _buildUi();
    lv_screen_load(_scr);                     // 必须: 不 load 则 onRunning 误判失焦
    _installSwipeGesture();
    if (_block) _block(true);
    _next_poll_ms = 0;                        // onRunning 下一帧拉数据
}

void AppZcode::onRunning()
{
    // 失焦收尾 (openApp 其他 app 不触发 onClose, 自己发现被切走)
    if (_scr && lv_screen_active() != _scr) {
        mclog::tagInfo(TAG, "lost foreground, tearing down");
        _teardown();
        return;
    }
    if (!_scr) return;

    if (_data_ready.exchange(false)) _applyData();
    if (!_in_flight.load() && (int32_t)(GetHAL()->millis() - _next_poll_ms) >= 0)
        _poll();
}

void AppZcode::onClose()
{
    mclog::tagInfo(TAG, "on close");
    _teardown();
    if (_close_cb) _close_cb();
}

void AppZcode::_teardown()
{
    _alive = std::make_shared<bool>(false);   // 作废手势/在途 worker 的 UI 回调
    _removeSwipeGesture();
    if (_block) _block(false);                 // onOpen 配对
    if (_tick) {
        lv_timer_delete(_tick);
        _tick = nullptr;
    }
    _ticks.clear();
    _modal = nullptr;                         // 弹窗挂 _scr, 随屏一并删除
    if (_scr) {
        lv_obj_delete(_scr);
        _scr = nullptr;
    }
    _status_lbl = _list = nullptr;
    _loaded = false;
    _sig.clear();
    _status_cache.clear();
    {
        std::lock_guard<std::mutex> lk(_mu);
        _board = Board{};
    }
}

// ═══════════════════════════ UI 构建 ═══════════════════════════════════════
void AppZcode::_buildUi()
{
    _scr = lv_obj_create(nullptr);
    lv_obj_set_size(_scr, SCREEN_W, SCREEN_H);
    lv_obj_set_style_bg_color(_scr, lv_color_hex(C_BG), 0);
    lv_obj_set_style_bg_opa(_scr, LV_OPA_COVER, 0);
    lv_obj_clear_flag(_scr, LV_OBJ_FLAG_SCROLLABLE);

    // ── 顶栏 ──
    lv_obj_t* header = mk_card(_scr, SCREEN_W, HEADER_H, C_CARD0);
    lv_obj_set_pos(header, 0, 0);
    lv_obj_set_style_radius(header, 0, 0);

    lv_obj_t* title = mk_label(header, "ZCode", zh_font_lg(), C_ACCENT, 24, 0);
    lv_obj_align(title, LV_ALIGN_LEFT_MID, 24, 0);

    _status_lbl = mk_label(header, "", zh_font_md(), C_TEXT2, 150, 0, 640);
    lv_obj_align(_status_lbl, LV_ALIGN_LEFT_MID, 150, 0);

    auto mk_btn = [&](const char* txt, int right, uint32_t bg, void (*cb)(lv_event_t*)) {
        lv_obj_t* b = lv_button_create(header);
        lv_obj_set_size(b, 120, 56);
        lv_obj_align(b, LV_ALIGN_RIGHT_MID, -right, 0);
        lv_obj_set_style_bg_color(b, lv_color_hex(bg), 0);
        lv_obj_set_style_radius(b, 14, 0);
        lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, this);
        lv_obj_t* l = mk_label(b, txt, zh_font_md(), C_TEXT, 0, 0);
        lv_obj_center(l);
        return b;
    };
    // 返回走异步: 不在控件事件回调里直接 openApp (同 gallery 返回钮惯例)
    mk_btn("返回", 24, C_ON, [](lv_event_t* e) {
        lv_async_call([](void* p) { static_cast<AppZcode*>(p)->_requestClose(); },
                      lv_event_get_user_data(e));
    });
    mk_btn("刷新", 164, C_ACCENT, [](lv_event_t* e) {
        auto* self = static_cast<AppZcode*>(lv_event_get_user_data(e));
        self->_next_poll_ms = 0;
        if (!self->_in_flight.load()) self->_poll();   // 立即拉一轮
    });

    // ── 列表 (纵向滚动; 底部留 24px 防滚动吞上拨) ──
    _list = mk_card(_scr, SCREEN_W - 48, SCREEN_H - HEADER_H - 36, C_BG);
    lv_obj_set_pos(_list, 24, HEADER_H + 12);
    lv_obj_set_style_bg_opa(_list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_bottom(_list, 24, 0);
    lv_obj_add_flag(_list, LV_OBJ_FLAG_SCROLLABLE);
    // 必须可点: indev 只从按下的可点对象往上找滚动容器, 不可点则拖空白处滚不动
    lv_obj_add_flag(_list, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_scroll_dir(_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(_list, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_clear_flag(_list, LV_OBJ_FLAG_SCROLL_ELASTIC);   // 底缘上拨误判 (gallery 实锤)

    _render();

    // ── 1s 续秒: 本轮用时 / 当前动作已持续 (只改文字, 不重建) ──
    _tick = lv_timer_create([](lv_timer_t* t) {
        static_cast<AppZcode*>(lv_timer_get_user_data(t))->_tickNow();
    }, 1000, this);
}

// ═══════════════════════════ 数据 ═════════════════════════════════════════
void AppZcode::_poll()
{
    if (_in_flight.exchange(true)) return;    // 同一时刻只跑一轮
    const std::string url = _url;
    std::vector<std::pair<std::string, std::string>> hdr;
    if (!_token.empty()) hdr.push_back({"X-Board-Token", _token});

    bool started = GetHAL()->tryRunDetached([this, url, hdr]() {
        auto resp = GetHAL()->httpGet(url, hdr);
        Board b;
        int n_run = 0, n_wait = 0, n_idle = 0, n_recent = 0;
        bool ok = false;
        if (resp.status == 200 && !resp.body.empty()) {
            auto j = PsramJson::parse(resp.body, nullptr, false);
            if (!j.is_discarded() && j.is_object()) {
                auto jstr = [](const auto& n, const char* k) -> std::string {
                    auto it = n.find(k);
                    if (it == n.end() || !it->is_string()) return "";
                    return it->template get<std::string>();
                };
                auto jint = [](const auto& n, const char* k) -> int64_t {
                    auto it = n.find(k);
                    if (it == n.end() || !it->is_number()) return 0;
                    return (int64_t)it->template get<double>();
                };
                b.now = jint(j, "now");
                auto take = [&](const char* key, std::vector<Entry>& out, int* cnt) {
                    auto arr = j.find(key);
                    if (arr == j.end() || !arr->is_array()) return;
                    for (const auto& n : *arr) {
                        if (!n.is_object()) continue;
                        Entry e;
                        e.id       = jstr(n, "id");
                        e.title    = jstr(n, "title");
                        e.project  = jstr(n, "project");
                        e.model    = jstr(n, "model");
                        e.mode     = jstr(n, "mode");
                        e.act      = jstr(n, "act");
                        e.act_name = jstr(n, "act_name");
                        e.act_n    = (int)jint(n, "act_n");
                        e.kids     = (int)jint(n, "kids");
                        e.turn_start = jint(n, "turn_start");
                        e.act_since  = jint(n, "act_since");   // waiting 条目没有 → 用 last
                        if (!e.act_since) e.act_since = jint(n, "last");
                        e.todo_done  = (int)jint(n, "todo_done");
                        e.todo_total = (int)jint(n, "todo_total");
                        auto td = n.find("todos");
                        if (td != n.end() && td->is_array()) {
                            for (const auto& t : *td) {
                                if (!t.is_array() || t.size() < 2 ||
                                    !t[0].is_string() || !t[1].is_string())
                                    continue;
                                std::string st = t[0].get<std::string>();
                                std::string tx = t[1].get<std::string>();
                                if (st == "in_progress" && e.todo_now.empty())
                                    e.todo_now = tx;
                                e.todos.emplace_back(st, tx);
                            }
                        }
                        if (!e.id.empty()) {
                            out.push_back(std::move(e));
                            (*cnt)++;
                        }
                    }
                };
                take("running", b.running, &n_run);
                take("waiting", b.waiting, &n_wait);
                take("idle", b.idle, &n_idle);
                auto ra = j.find("recent");
                if (ra != j.end() && ra->is_array()) {
                    for (const auto& n : *ra) {
                        if (!n.is_object()) continue;
                        Recent r;
                        r.title    = jstr(n, "title");
                        r.project  = jstr(n, "project");
                        r.outcome  = jstr(n, "outcome");
                        r.ended_hm = jstr(n, "ended_hm");
                        r.model    = jstr(n, "model");
                        r.turns    = (int)jint(n, "turns");
                        r.busy_s   = (int)jint(n, "busy_s");
                        if (!r.title.empty()) {
                            b.recent.push_back(std::move(r));
                            n_recent++;
                        }
                    }
                }
                ok = true;
            }
        }
        {
            std::lock_guard<std::mutex> lk(_mu);
            _http_status = resp.status;
            if (ok) _board = std::move(b);
        }
        if (ok) mclog::tagInfo(TAG, "poll ok run={} wait={} idle={} recent={}",
                               n_run, n_wait, n_idle, n_recent);
        else    mclog::tagWarn(TAG, "poll failed status={}", resp.status);
        _got_data = ok;
        _data_ready = true;
        _in_flight = false;
    }, 16 * 1024);
    if (!started) {
        _in_flight = false;                   // 线程起不来: 不卡死, 稍后重试
        _next_poll_ms = GetHAL()->millis() + POLL_FAIL_MS;
    }
}

void AppZcode::_applyData()
{
    Board b;
    int st;
    {
        std::lock_guard<std::mutex> lk(_mu);
        b = _board;
        st = _http_status;
    }
    const uint32_t now = GetHAL()->millis();
    if (_got_data.load()) {
        _loaded = true;
        _board_now = b.now;
        _board_tick = now;
        // 内容签名: 不含随秒变化的用时 → 没变化就不重建列表
        std::string sig;
        auto push = [&](const Entry& e) {
            sig += e.id;
            sig += '|';
            sig += e.title;
            sig += '|';
            sig += e.project;
            sig += '|';
            sig += e.model;
            sig += '|';
            sig += e.mode;
            sig += '|';
            sig += e.act;
            sig += '|';
            sig += e.act_name;
            sig += '|';
            sig += std::to_string(e.act_n) + "/" + std::to_string(e.kids) + "/" +
                   std::to_string(e.todo_done) + "/" + std::to_string(e.todo_total);
            sig += '|';
            sig += e.todo_now;
            sig += '|';
            sig += std::to_string(e.turn_start);
            sig += '|';
            sig += std::to_string(e.todos.size());
            sig += ';';
        };
        for (const auto& e : b.running) push(e);
        sig += '#';
        for (const auto& e : b.waiting) push(e);
        sig += '#';
        for (const auto& e : b.idle) {
            sig += e.id;
            sig += ';';
        }
        sig += '#';
        for (const auto& r : b.recent) {
            sig += r.title;
            sig += r.outcome;
            sig += r.ended_hm;
            sig += std::to_string(r.turns);
            sig += ';';
        }
        if (sig != _sig) {
            _sig = sig;
            _render();
        }
        _tickNow();
    }
    const int gap = (st == 200)
                        ? ((b.running.empty() && b.waiting.empty()) ? POLL_IDLE_MS
                                                                   : POLL_RUN_MS)
                        : POLL_FAIL_MS;
    _next_poll_ms = now + gap;
    _refreshStatus();
}

// ═══════════════════════════ 渲染 ═════════════════════════════════════════
int AppZcode::_mkRunCard(const Entry& e, bool waiting, int y, int w)
{
    const bool has_extra = !e.todo_now.empty() || e.kids > 0;
    const int h = 150 + (has_extra ? 38 : 0);
    lv_obj_t* card = mk_card(_list, w, h, C_CARD);
    lv_obj_set_pos(card, 0, y);
    lv_obj_set_style_bg_color(card, lv_color_hex(C_ON), LV_STATE_PRESSED);

    // 徽标 + 标题 (单行省略)
    const uint32_t chip_bg = waiting ? C_WARN : C_OK;
    mk_chip(card, waiting ? "等确认" : "执行中", chip_bg, 20, 20);
    mk_label(card, e.title.c_str(), zh_font_lg(), C_TEXT, 152, 16, w - 152 - 280);

    // 本轮用时 (续秒, 贴右)
    {
        lv_obj_t* l = mk_label_r(card, "", zh_font_md(), C_ACCENT, 24, 22, 240);
        _ticks.push_back({l, 0, e.turn_start, "", 0});
    }

    // 项目 · 模型 · 模式
    std::string meta = e.project;
    if (!e.model.empty()) meta += " · " + e.model;
    if (!e.mode.empty()) meta += " · " + e.mode;
    mk_label(card, meta.c_str(), zh_font_md(), C_TEXT2, 152, 66, w - 152 - 300);

    // 当前动作 (续秒): 工具 / 思考中 / 等待确认
    {
        TickLbl t;
        t.lbl = mk_label(card, "", zh_font_md(), waiting ? C_WARN : C_ACCENT, 20, 106,
                         w - 40 - (e.todo_total > 0 ? 280 : 0));
        t.t0 = e.act_since;
        if (waiting)      t.kind = 3;
        else if (e.act == "tool") { t.kind = 1; t.name = e.act_name; t.n = e.act_n; }
        else              t.kind = 2;
        _ticks.push_back(t);
    }

    // 清单进度条 (贴右)
    if (e.todo_total > 0) {
        constexpr int BAR_W = 240;
        const int bx = w - 24 - BAR_W, by = 112;
        lv_obj_t* track = mk_card(card, BAR_W, 12, C_TRACK);
        lv_obj_set_pos(track, bx, by);
        lv_obj_set_style_radius(track, 6, 0);
        const int fw = (int)((int64_t)BAR_W * e.todo_done / e.todo_total);
        if (fw > 0) {
            lv_obj_t* fill = mk_card(card, fw, 12, C_ACCENT);
            lv_obj_set_pos(fill, bx, by);
            lv_obj_set_style_radius(fill, 6, 0);
        }
    }

    // 当前进度项 / 子代理数
    if (has_extra) {
        std::string extra;
        if (!e.todo_now.empty()) extra += "→ " + e.todo_now;
        if (e.kids > 0) {
            if (!extra.empty()) extra += "    ";
            extra += "子代理 ×" + std::to_string(e.kids);
        }
        mk_label(card, extra.c_str(), zh_font_sm(), C_TEXT2, 20, 152, w - 40);
    }

    // 点卡片看完整清单
    if (!e.todos.empty()) {
        lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
        auto* req = new CardReq{this, e};
        lv_obj_add_event_cb(card, [](lv_event_t* ev) {
            auto* r = static_cast<CardReq*>(lv_event_get_user_data(ev));
            r->app->_openDetail(r->e);
        }, LV_EVENT_CLICKED, req);
        lv_obj_add_event_cb(card, [](lv_event_t* ev) {
            delete static_cast<CardReq*>(lv_event_get_user_data(ev));
        }, LV_EVENT_DELETE, req);
    }
    return h;
}

void AppZcode::_mkRecentRow(const Recent& r, int y, int w)
{
    lv_obj_t* row = mk_card(_list, w, 52, C_BG);
    lv_obj_set_pos(row, 0, y);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_side(row, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(row, 1, 0);
    lv_obj_set_style_border_color(row, lv_color_hex(theme::cur().border), 0);
    lv_obj_set_style_border_opa(row, LV_OPA_40, 0);

    // 结果 · 标题 · 项目 · 轮数+累计用时 · 结束时刻 (贴右)
    mk_label(row, outcome_cn(r.outcome), zh_font_sm(), outcome_color(r.outcome), 12, 15, 64);
    mk_label(row, r.title.c_str(), zh_font_md(), C_TEXT, 88, 12, 600);
    mk_label(row, r.project.c_str(), zh_font_sm(), C_TEXT2, 700, 15, 180);
    const std::string info = std::to_string(r.turns) + " 轮 · " + fmt_dur(r.busy_s);
    mk_label(row, info.c_str(), zh_font_sm(), C_TEXT2, 890, 15, 170);
    mk_label_r(row, r.ended_hm.c_str(), zh_font_sm(), C_TEXT2, 12, 15, 150);
}

void AppZcode::_render()
{
    if (!_list) return;
    const int sy = (int)lv_obj_get_scroll_y(_list);
    _ticks.clear();                          // 续秒 label 随 clean 一并销毁
    lv_obj_clean(_list);

    Board b;
    {
        std::lock_guard<std::mutex> lk(_mu);
        b = _board;
    }
    const int w = SCREEN_W - 48;
    int y = 0;

    if (!_loaded) {
        lv_obj_t* l = mk_label(_list, "正在连接 Mac …", zh_font_md(), C_TEXT2, 0, 160, w);
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_scroll_to_y(_list, 0, LV_ANIM_OFF);
        return;
    }

    auto section = [&](const char* txt) {
        mk_label(_list, txt, zh_font_md(), C_TEXT2, 12, y, w - 24);
        y += 40;
    };

    // ── 执行中 ──
    section("执行中");
    if (b.running.empty()) {
        lv_obj_t* c = mk_card(_list, w, 84, C_CARD);
        lv_obj_set_pos(c, 0, y);
        lv_obj_t* l = mk_label(c, "当前没有执行中的任务", zh_font_md(), C_TEXT2, 0, 0, w - 48);
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_align(l, LV_ALIGN_CENTER, 0, 0);
        y += 84 + 12;
    } else {
        for (const auto& e : b.running) y += _mkRunCard(e, false, y, w) + 14;
    }

    // ── 等待确认 ──
    if (!b.waiting.empty()) {
        y += 8;
        section("等待确认 (本轮没收尾, 但没有在跑的调用)");
        for (const auto& e : b.waiting) y += _mkRunCard(e, true, y, w) + 14;
    }

    // ── 最近结束 ──
    if (!b.recent.empty()) {
        y += 8;
        section("最近结束");
        for (const auto& r : b.recent) {
            _mkRecentRow(r, y, w);
            y += 52 + 6;
        }
    }

    // ── 空闲会话 (开着但没在跑, 最多列 4 条) ──
    if (!b.idle.empty()) {
        y += 12;
        const std::string head =
            "空闲会话 " + std::to_string(b.idle.size()) + " 个 (开着, 没在跑)";
        mk_label(_list, head.c_str(), zh_font_sm(), C_TEXT2, 12, y, w - 24);
        y += 32;
        int n = 0;
        for (const auto& e : b.idle) {
            if (n++ >= 4) break;
            mk_label(_list, ("· " + e.title).c_str(), zh_font_sm(), C_TEXT2, 24, y,
                     w - 48);
            y += 28;
        }
    }
    lv_obj_update_layout(_list);                   // 先定稿内容高度, 再恢复滚动位
    lv_obj_scroll_to_y(_list, sy, LV_ANIM_OFF);    // 重建不丢滚动位
    _tickNow();
}

// ── 清单弹窗: 遮罩点击 / 返回键 / 底缘上拨 关闭 ────────────────────────────
void AppZcode::_openDetail(const Entry& e)
{
    if (_modal || !_scr) return;
    _modal = mk_card(_scr, SCREEN_W, SCREEN_H, 0x000000);
    lv_obj_set_pos(_modal, 0, 0);
    lv_obj_set_style_bg_opa(_modal, LV_OPA_60, 0);
    lv_obj_add_flag(_modal, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(_modal, [](lv_event_t* ev) {
        static_cast<AppZcode*>(lv_event_get_user_data(ev))->_closeModal();
    }, LV_EVENT_CLICKED, this);

    constexpr int CW = 1040, CH = 600;
    lv_obj_t* card = mk_card(_modal, CW, CH, C_CARD);
    lv_obj_center(card);
    lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);    // 吞点击, 不透到遮罩

    // 标题最多约占 3 行 (这版 LVGL 没有 lv_label_set_max_lines, 按估算宽度截)
    lv_obj_t* title = mk_label(card, clip_px(e.title, (CW - 72) * 3 - 60).c_str(),
                               zh_font_lg(), C_TEXT, 36, 28, CW - 72);
    lv_label_set_long_mode(title, LV_LABEL_LONG_WRAP);
    lv_obj_update_layout(title);
    const int th = (int)lv_obj_get_height(title);

    std::string meta = e.project;
    if (!e.model.empty()) meta += " · " + e.model;
    if (!e.mode.empty()) meta += " · " + e.mode;
    mk_label(card, meta.c_str(), zh_font_sm(), C_TEXT2, 36, 28 + th + 8, CW - 72);

    // 清单滚动区
    const int list_y = 28 + th + 8 + 30;
    lv_obj_t* sc = mk_card(card, CW - 72, CH - list_y - 96, C_CARD);
    lv_obj_set_pos(sc, 36, list_y);
    lv_obj_set_style_bg_opa(sc, LV_OPA_TRANSP, 0);
    lv_obj_add_flag(sc, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(sc, LV_OBJ_FLAG_CLICKABLE);     // 同 _list: 可点才拖得动, 也挡住遮罩点击
    lv_obj_set_scroll_dir(sc, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(sc, LV_SCROLLBAR_MODE_AUTO);

    if (e.todos.empty()) {
        mk_label(sc, "这个任务还没有清单", zh_font_md(), C_TEXT2, 0, 0, CW - 96);
    } else {
        int y = 0;
        for (const auto& t : e.todos) {
            const bool done = t.first == "completed", cur = t.first == "in_progress";
            // √ ● ○ 都是 GB2312 字形 (✓ ▶ 不在字体内, 会出方框)
            const std::string txt =
                std::string(done ? "√  " : cur ? "●  " : "○  ") + t.second;
            lv_obj_t* l = mk_label(sc, txt.c_str(), zh_font_md(),
                                   done ? C_TEXT2 : cur ? C_ACCENT : C_TEXT, 0, y,
                                   CW - 72 - 36);
            lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
            lv_obj_update_layout(l);
            y += (int)lv_obj_get_height(l) + 10;
        }
    }

    lv_obj_t* btn = lv_button_create(card);
    lv_obj_set_size(btn, 160, 56);
    lv_obj_align(btn, LV_ALIGN_BOTTOM_MID, 0, -20);
    lv_obj_set_style_bg_color(btn, lv_color_hex(C_ACCENT), 0);
    lv_obj_set_style_radius(btn, 14, 0);
    lv_obj_add_event_cb(btn, [](lv_event_t* ev) {
        static_cast<AppZcode*>(lv_event_get_user_data(ev))->_closeModal();
    }, LV_EVENT_CLICKED, this);
    lv_obj_t* bl = mk_label(btn, "关闭", zh_font_md(), theme::ink_on(C_ACCENT), 0, 0);
    lv_obj_center(bl);
}

void AppZcode::_closeModal()
{
    if (!_modal) return;
    lv_obj_t* m = _modal;
    _modal = nullptr;
    lv_obj_delete_async(m);                  // 回调链上删自己/祖先必须 async
}

void AppZcode::_refreshStatus()
{
    if (!_status_lbl) return;
    const int st = _http_status;
    std::string txt;
    uint32_t color = C_TEXT2;
    if (!_loaded) {
        txt = "正在连接 " + _host + " …";
    } else if (st == 200) {
        Board b;
        {
            std::lock_guard<std::mutex> lk(_mu);
            b = _board;
        }
        txt = _host + " · 执行中 " + std::to_string(b.running.size());
        if (!b.waiting.empty()) txt += " · 等待 " + std::to_string(b.waiting.size());
        char tb[16];
        time_t t = std::time(nullptr);
        strftime(tb, sizeof tb, "%H:%M:%S", std::localtime(&t));
        txt += " · " + std::string(tb);
    } else if (st == 401) {
        txt = _host + " · 令牌无效 (secrets.h / NVS zcode_tok)";
        color = C_DANGER;
    } else {
        txt = _host + (st ? " · 请求失败 HTTP " + std::to_string(st) : " · 未连接");
        txt += " · 显示的是 " +
               fmt_dur((GetHAL()->millis() - _board_tick) / 1000) + "前的数据";
        color = C_DANGER;
    }
    if (txt == _status_cache) return;        // 状态行去重
    _status_cache = txt;
    lv_label_set_text(_status_lbl, txt.c_str());
    lv_obj_set_style_text_color(_status_lbl, lv_color_hex(color), 0);
}

void AppZcode::_tickNow()
{
    if (!_loaded || _ticks.empty()) return;
    // Mac 时钟 = 上份数据的 now + 本地经过的毫秒 (设备与 Mac 不需要对钟)
    const int64_t now_ms =
        _board_now + (int64_t)(GetHAL()->millis() - _board_tick);
    for (const auto& t : _ticks) {
        if (!t.lbl) continue;
        const int64_t s = std::max<int64_t>(0, (now_ms - t.t0) / 1000);
        std::string txt;
        switch (t.kind) {
            case 0: txt = "本轮 " + fmt_dur(s); break;
            case 1:
                txt = "● " + t.name + (t.n > 1 ? " ×" + std::to_string(t.n) : "") +
                      " · " + fmt_dur(s);
                break;
            case 2: txt = "思考中 · " + fmt_dur(s); break;
            default: txt = "等待确认 · 已静默 " + fmt_dur(s); break;
        }
        lv_label_set_text(t.lbl, txt.c_str());
    }
}

// ── 底缘上拨退出 (app_gallery 同款: PRESSED 记起点, GESTURE + RELEASED 双轨) ──
// 单回调收 PRESSED (记起点/弹窗是否开着/滚动位) + GESTURE (快滑) + RELEASED
// (位移兜底慢滑; PRESSING 根本不达 indev 回调)。
void AppZcode::_swipe_cb(lv_event_t* e)
{
    auto* ctx = static_cast<SwipeCtx*>(lv_event_get_user_data(e));
    auto alive = ctx->alive.lock();
    if (!alive || !*alive) return;
    AppZcode* app = ctx->app;
    if (!app->_scr || lv_screen_active() != app->_scr) return;   // 前台守卫
    lv_indev_t* dev = static_cast<lv_indev_t*>(lv_event_get_target(e));
    const lv_event_code_t code = lv_event_get_code(e);
    lv_point_t p;
    if (code == LV_EVENT_PRESSED) {
        lv_indev_get_point(dev, &p);
        ctx->press_x = p.x;
        ctx->press_y = p.y;
        ctx->modal_at_press = app->_modal != nullptr;
        ctx->scroll_at_press = (int)lv_obj_get_scroll_y(app->_list);
        return;
    }
    bool hit = false;
    if (code == LV_EVENT_GESTURE) {
        hit = lv_indev_get_gesture_dir(dev) == LV_DIR_TOP && ctx->press_y > 650;
    } else if (code == LV_EVENT_RELEASED) {
        lv_indev_get_point(dev, &p);
        const int dx = p.x - ctx->press_x, dy = p.y - ctx->press_y;
        hit = ctx->press_y > 650 && dy < -120 && abs(dy) > abs(dx) * 2;
    }
    if (!hit) return;
    const uint32_t now = GetHAL()->millis();
    if ((int32_t)(now - app->_last_exit_ms) < 500) return;   // 双轨去重
    app->_last_exit_ms = now;
    auto* defer = new SwipeCtx{*ctx};
    lv_async_call([](void* u) {
        auto* c = static_cast<SwipeCtx*>(u);
        auto a = c->alive.lock();
        if (a && *a && c->app->_scr && lv_screen_active() == c->app->_scr) {
            // 弹窗开着 → 只关弹窗; 列表滚动中的上拨不算退出 (滚动位移 >10px)
            if (c->modal_at_press) {
                c->app->_closeModal();
            } else if (c->app->_list &&
                       abs((int)lv_obj_get_scroll_y(c->app->_list) -
                           c->scroll_at_press) <= 10) {
                c->app->_requestClose();
            }
        }
        delete c;
    }, defer);
}

void AppZcode::_installSwipeGesture()
{
    _removeSwipeGesture();
    for (lv_indev_t* indev = lv_indev_get_next(nullptr); indev;
         indev = lv_indev_get_next(indev)) {
        if (lv_indev_get_type(indev) != LV_INDEV_TYPE_POINTER) continue;
        _gesture_ctx = new SwipeCtx{this, _alive, 0, 0, 0, false};
        _gesture_cb = &_swipe_cb;
        lv_indev_add_event_cb(indev, _gesture_cb, LV_EVENT_ALL, _gesture_ctx);
        _gesture_indev = indev;
        break;
    }
}

void AppZcode::_removeSwipeGesture()
{
    lv_indev_t* dev = _gesture_indev;
    _gesture_indev = nullptr;
    if (dev) {
        // ⚠️ 必须传真实回调指针: 这个 API 要求 cb 与 user_data 都精确匹配,
        //   传 nullptr 永远摘不掉钩子 (其他 app 因此一律不释放 ctx, 靠 alive
        //   标志让残留钩子空转)。2026-12-26 实锤: 摘不掉 + delete ctx = 残留
        //   钩子读已释放内存 → taskLVGL Load access fault。
        const uint32_t before = lv_indev_get_event_count(dev);
        lv_indev_remove_event_cb_with_user_data(dev, _gesture_cb, _gesture_ctx);
        if (lv_indev_get_event_count(dev) >= before) {
            // 理论上不该发生: 没摘掉就别释放 ctx (同其他 app 惯例, 靠 alive 空转)
            _gesture_ctx = nullptr;
            return;
        }
    }
    delete _gesture_ctx;     // 钩子已确实摘掉, 释放才安全
    _gesture_ctx = nullptr;
}
