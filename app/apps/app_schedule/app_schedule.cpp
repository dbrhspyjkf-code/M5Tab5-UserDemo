/*
 * 日程 (schedule) — 移植 ZERO oneapp 日程卡 (dash.py 日程页, 2026-11-25 版)。
 *
 * 数据面直连 noteserver /v1/sched 系列 (与想法云同 token 同账号, 数据与
 * ZERO / Mac / iPhone 多端互通):
 *   GET  /v1/sched        → {now, reminds[], trips[]} 一次拉取
 *   POST /v1/sched-item   {id,kind,text,due,tend,loc,done,fork_of} 写入
 *   POST /v1/sched-del    {id}      自建=终态删, 来源=隐藏
 *   POST /v1/sched-done   {id,done} 仅提醒
 * 本地优先: 改动先入 NVS 持久队列立即生效, 单 worker 按序上云
 * (先发后拉; 400/404/409 出队丢弃, 0/401/403/429/5xx 保留 15s 退避重试)。
 *
 * UI 触屏适配: 顶栏 (标题/状态/刷新/新建) + 滚动列表 (行=类型徽标+内容+
 * 时间行, 提醒行右侧「完成」快捷钮) + 全屏表单 (类型 chips / 内容 textarea
 * +语音输入 / 开始日期·时间步进 / 行程结束日期·时间+地点)。
 * 生命周期照 app_idea (stocks 模式): _requestClose 只发回调, onRunning 失焦
 * 自检拆屏, onClose 兜底。
 */
#include "app_schedule.h"
#include <mooncake_log.h>
#include <hal/hal.h>
#include <nlohmann/json.hpp>
#include "../utils/psram_json.h"
#include "../utils/notes_account/notes_account_panel.h"
#include "../app_voice_input/app_voice_input.h"
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <ctime>
#include <algorithm>
#include <set>

#ifndef PLATFORM_BUILD_DESKTOP
#include <cbin_font.h>
#include <esp_random.h>
#include "../utils/assets/assets_partition.h"
#endif

static const char* TAG = "schedule";
static const char* NA_BASE = NotesAccountPanel::BASE;

// ── 字体 (app_idea 同款三平台分支) ────────────────────────────────────────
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

// ── 主题快照 (app_timer 同款) ────────────────────────────────────────────
static uint32_t C_BG, C_CARD, C_CARD0, C_ON, C_ACCENT, C_TEXT, C_TEXT2,
                C_TRACK, C_DANGER, C_OK;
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
}

// 类型徽标配色 (app_idea CATS 同款固定色不随主题)
static constexpr uint32_t KIND_C_REMIND = 0x4FA3FF;   // 提醒·蓝
static constexpr uint32_t KIND_C_TRIP   = 0xFBBF24;   // 行程·琥珀

// ── toast 编号 (固定文案, onRunning 消费) ────────────────────────────────
enum SchedToast : int {
    T_NONE = -1,
    T_SYNCED = 1,        // 已上云 · 日程已同步
    T_SYNC_LEFT,         // 同步中 · 还剩 N 条
    T_N_ACCEPTED,        // 部分改动云端未接受
    T_AUTH_FAIL,         // 上云失败 · 请重新登录
    T_DONE,              // 已完成
    T_DELETED,           // 已删除
    T_SAVED_UP,          // 已保存 · 上云中
    T_SAVED_OFFLINE,     // 已保存 · 联网后自动上云
    T_SAVED_LOCAL,       // 已保存 · 仅本机 (登录后自动上云)
    T_REFRESH_FAIL,      // 刷新失败 · 请检查网络
    T_TRIP_NO_DONE,      // 行程没有完成态
    T_QUEUE_FULL,        // 待同步队列已满, 请联网后再试
};

// ── 小工具 ────────────────────────────────────────────────────────────────
static std::string sched_gen_id()
{
    // ⚠️ 必须用硬件随机: 裸 rand() 未播种, ESP32 每次开机同一序列 — 生成 id
    // 会撞上同序列历史 id 的 tombstone (noteserver 自建 id 一次性 → 409 出队
    // 丢弃, 2026-12-01 新建日程全部失败的真凶)。
    static const char* AL = "0123456789abcdef";
    std::string out;
    for (int i = 0; i < 12; i++) {
#ifndef PLATFORM_BUILD_DESKTOP
        out += AL[esp_random() % 16];
#else
        out += AL[rand() % 16];
#endif
    }
    return out;
}

// 下一个整点 (新建条目默认开始时刻, oneapp _sched_next_hour 同款)
static long long sched_next_hour()
{
    std::time_t now = std::time(nullptr);
    std::tm lt;
    localtime_r(&now, &lt);
    return (long long)now - lt.tm_min * 60 - lt.tm_sec + 3600;
}

static const char* WK[] = {"日", "一", "二", "三", "四", "五", "六"};

// "11-26 周四" (跨年补年号 "27-01-05 周二")
static std::string sched_date_base(long long t)
{
    std::time_t tt = (std::time_t)t;
    std::tm lt, ln;
    localtime_r(&tt, &lt);
    std::time_t now = std::time(nullptr);
    localtime_r(&now, &ln);
    char buf[40];
    if (lt.tm_year == ln.tm_year)
        snprintf(buf, sizeof buf, "%02d-%02d 周%s",
                 lt.tm_mon + 1, lt.tm_mday, WK[lt.tm_wday]);
    else
        snprintf(buf, sizeof buf, "%02d-%02d-%02d 周%s",
                 (lt.tm_year + 1900) % 100, lt.tm_mon + 1, lt.tm_mday,
                 WK[lt.tm_wday]);
    return buf;
}

// 相对日: 0/1/2 天 → 今天/明天/后天 (其余空串)
static std::string sched_date_rel(long long t)
{
    std::time_t tt = (std::time_t)t, now = std::time(nullptr);
    std::tm lt, ln;
    localtime_r(&tt, &lt);
    localtime_r(&now, &ln);
    long long day_now = (long long)now - (ln.tm_hour * 3600 + ln.tm_min * 60 + ln.tm_sec);
    long long day_it  = (long long)tt - (lt.tm_hour * 3600 + lt.tm_min * 60 + lt.tm_sec);
    long long dd = (day_it - day_now) / 86400;
    if (dd == 0) return "今天";
    if (dd == 1) return "明天";
    if (dd == 2) return "后天";
    return "";
}

static std::string sched_hhmm(long long t)
{
    std::time_t tt = (std::time_t)t;
    std::tm lt;
    localtime_r(&tt, &lt);
    char buf[16];
    snprintf(buf, sizeof buf, "%02d:%02d", lt.tm_hour, lt.tm_min);
    return buf;
}

// 按字符数截断 (UTF-8 感知; oneapp text[:40] 同语义)
static std::string sched_trim_chars(const std::string& s, int max_chars)
{
    int chars = 0;
    size_t i = 0;
    while (i < s.size() && chars < max_chars) {
        unsigned char c = (unsigned char)s[i];
        size_t len = (c < 0x80) ? 1 : ((c >> 5) == 0x6) ? 2
                   : ((c >> 4) == 0xE) ? 3 : 4;
        if (i + len > s.size()) break;
        i += len;
        chars++;
    }
    return s.substr(0, i);
}

// ═══════════════════════ 待同步队列 (file-static, NVS 持久) ═══════════════
std::mutex AppSchedule::g_ops_mu;
std::vector<AppSchedule::SchedOp> AppSchedule::g_ops;
long long AppSchedule::g_seq = 0;
bool AppSchedule::g_loaded = false;

// NVS key: sched_ops = JSON {"n":seq,"ops":[...]}; 上限 12 条防 NVS 条目超限
static constexpr int SCHED_OPS_CAP = 12;
static const char* SCHED_OPS_KEY = "sched_ops";

static nlohmann::json op_to_json(const AppSchedule::SchedOp& o)
{
    nlohmann::json j;
    j["op"] = o.op;          j["id"] = o.id;
    j["kind"] = o.kind;      j["text"] = o.text;
    j["loc"] = o.loc;        j["fork_of"] = o.fork_of;
    j["ow"] = o.ow;
    j["due"] = (double)o.due;
    j["tend"] = (double)o.tend;
    j["done"] = o.done;
    j["s"] = (double)o.s;
    return j;
}

static AppSchedule::SchedOp op_from_json(const nlohmann::json& j)
{
    AppSchedule::SchedOp o;
    auto gs = [&](const char* k) -> std::string {
        auto it = j.find(k);
        return (it != j.end() && it->is_string()) ? it->get<std::string>() : "";
    };
    auto gn = [&](const char* k) -> long long {
        auto it = j.find(k);
        return (it != j.end() && it->is_number()) ? (long long)it->get<double>() : 0;
    };
    o.op = gs("op");         o.id = gs("id");
    o.kind = gs("kind");     o.text = gs("text");
    o.loc = gs("loc");       o.fork_of = gs("fork_of");
    o.ow = gs("ow");
    o.due = gn("due");       o.tend = gn("tend");
    o.done = (int)gn("done");
    o.s = gn("s");
    return o;
}

void AppSchedule::opsLoad()
{
    if (g_loaded) return;
    g_loaded = true;
    std::string raw = GetHAL()->getConfig(SCHED_OPS_KEY, "");
    if (raw.empty()) return;
    auto j = nlohmann::json::parse(raw, nullptr, false);
    if (j.is_discarded() || !j.is_object()) return;
    auto sn = j.find("n");
    if (sn != j.end() && sn->is_number()) g_seq = (long long)sn->get<double>();
    auto oa = j.find("ops");
    if (oa != j.end() && oa->is_array()) {
        for (auto& e : *oa)
            if (e.is_object()) g_ops.push_back(op_from_json(e));
    }
    mclog::tagInfo(TAG, "ops loaded: {} (seq {})", g_ops.size(), g_seq);
}

void AppSchedule::opsSave()
{
    nlohmann::json j;
    j["n"] = (double)g_seq;
    j["ops"] = nlohmann::json::array();
    for (auto& o : g_ops) j["ops"].push_back(op_to_json(o));
    GetHAL()->setConfig(SCHED_OPS_KEY, j.dump());
}

// 待同步操作 (按入队顺序), 只取归属当前账号的: 未登录时建的 ow="";
// 别的号建的留在队列里, 等那个号登录再传 (oneapp _sched_ops 同款)
std::vector<AppSchedule::SchedOp> AppSchedule::opsOwned()
{
    opsLoad();
    std::string ow = NotesAccountPanel::user();
    std::lock_guard<std::mutex> lk(g_ops_mu);
    std::vector<SchedOp> out;
    for (auto& o : g_ops)
        if (o.ow.empty() || o.ow == ow) out.push_back(o);
    return out;
}

bool AppSchedule::opsFull()
{
    opsLoad();
    std::string ow = NotesAccountPanel::user();
    std::lock_guard<std::mutex> lk(g_ops_mu);
    int n = 0;
    for (auto& o : g_ops)
        if (o.ow.empty() || o.ow == ow) n++;
    return n >= SCHED_OPS_CAP;
}

// 改动入队 (本地立即生效) 并落 NVS. 同一条目只留最新一条操作 —
// id 不复用, 新操作之前那条待传 put 已无意义 (oneapp _sched_enqueue 同款)
bool AppSchedule::opsEnqueue(SchedOp op)
{
    opsLoad();
    std::lock_guard<std::mutex> lk(g_ops_mu);
    std::string ow = NotesAccountPanel::user();
    int n = 0;
    std::vector<SchedOp> kept;
    kept.reserve(g_ops.size() + 1);
    for (auto& o : g_ops) {
        if (o.id == op.id) continue;                 // 同 id 旧操作淘汰
        if (o.ow.empty() || o.ow == ow) n++;
        kept.push_back(std::move(o));
    }
    if (n >= SCHED_OPS_CAP) return false;            // 队满: 拒绝 (调用方提示)
    op.s = ++g_seq;
    op.ow = ow;
    kept.push_back(std::move(op));
    g_ops = std::move(kept);
    opsSave();
    return true;
}

// ═══════════════════════ 生命周期 ════════════════════════════════════════
AppSchedule::AppSchedule()
{
    setAppInfo().name = "日程";
}

AppSchedule::~AppSchedule() = default;

void AppSchedule::onOpen()
{
    mclog::tagInfo(TAG, "on open");
    if (_scr) _teardown();                    // 残留屏先拆, 幂等重建 (app_idea 同款)
    _alive = std::make_shared<bool>(true);    // 成对铁律: 拆屏置 false 后此处重建
    snap_theme();
    _buildUi();
    lv_screen_load(_scr);                     // 必须: 不 load 则 onRunning 误判失焦
    _installSwipeGesture();
    _renderList();
    _refreshStatus();
    _status_poll_ms = GetHAL()->millis() + 1000;
    if (NotesAccountPanel::token().empty()) {
        // 未登录: 无云端可拉, 列表只显本地待传条目
        std::lock_guard<std::mutex> lk(_mu);
        _cloud.clear();
    } else {
        _syncRound(true);
    }
}

void AppSchedule::onRunning()
{
    // 失焦收尾 (openApp 其他 app 不触发 onClose, 自己发现被切走)
    if (_scr && lv_screen_active() != _scr) {
        mclog::tagInfo(TAG, "lost foreground, tearing down");
        _teardown();
        return;
    }
    if (!_scr) return;

    if (_sync_done.exchange(false)) _applySyncResult();
    if (_list_ready.exchange(false)) _renderList();
    int t = _toast.exchange(T_NONE);
    if (t != T_NONE) _showToast(t);

    // 临时提示超时 → 恢复状态行
    if (_status_reset_ms && (int32_t)(GetHAL()->millis() - _status_reset_ms) >= 0) {
        _status_reset_ms = 0;
        _status_cache.clear();               // 强制重算
    }

    // 待传操作轮询: 在途/退避中不发, 3s 节流
    if (!_sync_busy.load() && (int32_t)(GetHAL()->millis() - _backoff_ms) >= 0 &&
        (int32_t)(GetHAL()->millis() - _sync_poll_ms) >= 0) {
        _sync_poll_ms = GetHAL()->millis() + 3000;
        if (!opsOwned().empty() && !NotesAccountPanel::token().empty())
            _syncRound(false);
    }

    // 状态行 1s 节流刷新
    if ((int32_t)(GetHAL()->millis() - _status_poll_ms) >= 0) {
        _status_poll_ms = GetHAL()->millis() + 1000;
        _refreshStatus();
    }
}

void AppSchedule::onClose()
{
    mclog::tagInfo(TAG, "on close");
    _teardown();
    if (_close_cb) _close_cb();
}

void AppSchedule::_teardown()
{
    _alive = std::make_shared<bool>(false);   // 作废手势/在途 worker 的 UI 回调
    _removeSwipeGesture();
    _modal = nullptr;                         // modal/键盘均挂 _scr, 随屏一并删除
    if (_scr) {
        lv_obj_delete(_scr);
        _scr = nullptr;
    }
    _modal_card = _status_lbl = _list_scroll = _kb = _hint_lbl = nullptr;
    _fm_ta_text = _fm_ta_loc = _fm_kind_r = _fm_kind_t = nullptr;
    _fm_sd_lbl = _fm_st_lbl = _fm_ed_lbl = _fm_et_lbl = nullptr;
    _fm_row_end = _fm_row_loc = _fm_row_btns = nullptr;
    _fm_del_btn = _fm_title = nullptr;
    _status_cache.clear();
    _status_reset_ms = 0;
    {
        std::lock_guard<std::mutex> lk(_mu);
        _cloud.clear();
        _sync_res.clear();
    }
}

// ═══════════════════════ UI 构建 ═════════════════════════════════════════
void AppSchedule::_buildUi()
{
    _scr = lv_obj_create(nullptr);
    lv_obj_set_size(_scr, SCREEN_W, SCREEN_H);
    lv_obj_set_style_bg_color(_scr, lv_color_hex(C_BG), 0);
    lv_obj_set_style_bg_opa(_scr, LV_OPA_COVER, 0);
    lv_obj_clear_flag(_scr, LV_OBJ_FLAG_SCROLLABLE);

    // ── 顶栏 ──
    lv_obj_t* header = lv_obj_create(_scr);
    lv_obj_set_size(header, SCREEN_W, HEADER_H);
    lv_obj_align(header, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_set_style_bg_color(header, lv_color_hex(C_CARD0), 0);
    lv_obj_set_style_border_width(header, 0, 0);
    lv_obj_set_style_pad_all(header, 0, 0);
    lv_obj_clear_flag(header, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* title = lv_label_create(header);
    lv_label_set_text(title, "日程");
    lv_obj_set_style_text_font(title, zh_font_lg(), 0);
    lv_obj_set_style_text_color(title, lv_color_hex(C_ACCENT), 0);
    lv_obj_align(title, LV_ALIGN_LEFT_MID, 24, 0);

    _status_lbl = lv_label_create(header);
    lv_label_set_text(_status_lbl, "");
    lv_obj_set_style_text_font(_status_lbl, zh_font_md(), 0);
    lv_obj_set_style_text_color(_status_lbl, lv_color_hex(C_TEXT2), 0);
    lv_obj_align(_status_lbl, LV_ALIGN_LEFT_MID, 110, 0);
    lv_label_set_long_mode(_status_lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_width(_status_lbl, 620);

    auto mk_hdr_btn = [&](const char* txt, int right_ofs, int w, uint32_t bg,
                          uint32_t fg, lv_event_cb_t cb) {
        lv_obj_t* b = lv_button_create(header);
        lv_obj_set_size(b, w, 56);
        lv_obj_align(b, LV_ALIGN_RIGHT_MID, right_ofs, 0);
        lv_obj_set_style_bg_color(b, lv_color_hex(bg), 0);
        lv_obj_set_style_radius(b, 14, 0);
        lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, this);
        lv_obj_t* l = lv_label_create(b);
        lv_label_set_text(l, txt);
        lv_obj_set_style_text_font(l, zh_font_md(), 0);
        lv_obj_set_style_text_color(l, lv_color_hex(fg), 0);
        lv_obj_center(l);
        return b;
    };
    mk_hdr_btn("新建", -24, 140, C_ACCENT, theme::ink_on(C_ACCENT),
               [](lv_event_t* e) {
                   static_cast<AppSchedule*>(lv_event_get_user_data(e))->_formOpen(nullptr);
               });
    mk_hdr_btn("刷新", -180, 120, C_ON, C_TEXT,
               [](lv_event_t* e) {
                   auto* self = static_cast<AppSchedule*>(lv_event_get_user_data(e));
                   if (NotesAccountPanel::token().empty()) {
                       self->_setStatus("未登录 · 仅本机", C_TEXT2);
                       return;
                   }
                   self->_syncRound(true);
               });

    // ── 列表 (纵向滚动; 底部留 24px 防滚动吞上拨) ──
    _list_scroll = lv_obj_create(_scr);
    lv_obj_set_pos(_list_scroll, 24, HEADER_H + 12);
    lv_obj_set_size(_list_scroll, SCREEN_W - 48, SCREEN_H - HEADER_H - 24);
    lv_obj_set_style_bg_opa(_list_scroll, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(_list_scroll, 0, 0);
    lv_obj_set_style_pad_all(_list_scroll, 0, 0);
    lv_obj_set_style_pad_bottom(_list_scroll, 24, 0);
    lv_obj_set_scroll_dir(_list_scroll, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(_list_scroll, LV_SCROLLBAR_MODE_ACTIVE);
    lv_obj_clear_flag(_list_scroll, LV_OBJ_FLAG_SCROLL_ELASTIC);  // 底缘上拨误判 (gallery 实锤)

    // ── 软键盘 (表单 textarea 用; 挂 _scr, 弹出时盖下半屏) ──
    _kb = lv_keyboard_create(_scr);
    lv_obj_set_size(_kb, SCREEN_W, KB_H);
    lv_obj_align(_kb, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_add_flag(_kb, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(_kb, [](lv_event_t* e) {
        static_cast<AppSchedule*>(lv_event_get_user_data(e))->_hideKeyboard();
    }, LV_EVENT_READY, this);
    lv_obj_add_event_cb(_kb, [](lv_event_t* e) {
        static_cast<AppSchedule*>(lv_event_get_user_data(e))->_hideKeyboard();
    }, LV_EVENT_CANCEL, this);
}

// ── 列表渲染: 云端缓存 + 待传操作叠加 (oneapp _sched_items 同构) ──────────
std::vector<AppSchedule::SchedItem> AppSchedule::_mergedItems()
{
    std::vector<SchedItem> out;
    {
        std::lock_guard<std::mutex> lk(_mu);
        out = _cloud;
    }
    for (const auto& o : opsOwned()) {
        if (o.op == "put") {
            // fork: 原件一并隐藏 (改来源条目 = 另存新条目)
            out.erase(std::remove_if(out.begin(), out.end(),
                                     [&](const SchedItem& x) {
                                         return x.id == o.id ||
                                                (!o.fork_of.empty() &&
                                                 x.id == o.fork_of);
                                     }),
                      out.end());
            SchedItem it;
            it.kind = o.kind.empty() ? "remind" : o.kind;
            it.id = o.id;
            it.text = o.text;
            it.loc = o.loc;
            it.src = "app";
            it.due = o.due;
            it.tend = o.tend;
            out.push_back(std::move(it));
        } else {                                     // del / done: 立即消失
            out.erase(std::remove_if(out.begin(), out.end(),
                                     [&](const SchedItem& x) { return x.id == o.id; }),
                      out.end());
        }
    }
    std::sort(out.begin(), out.end(),
              [](const SchedItem& a, const SchedItem& b) { return a.due < b.due; });
    return out;
}

void AppSchedule::_renderList()
{
    if (!_list_scroll) return;
    lv_obj_clean(_list_scroll);

    std::vector<SchedItem> items = _mergedItems();
    const long long now = (long long)std::time(nullptr);
    const int ROW_H = 92, ROW_GAP = 10;
    const int ROW_W = SCREEN_W - 48;
    auto owned = opsOwned();

    if (items.empty()) {
        lv_obj_t* l = lv_label_create(_list_scroll);
        lv_label_set_text(l, NotesAccountPanel::token().empty()
                                 ? "暂无日程 · 未登录仅本机保存\n点右上「新建」添加; 主页设置「账户」Tab 登录后同步"
                                 : "暂无日程 — 点右上「新建」添加");
        lv_obj_set_style_text_font(l, zh_font_md(), 0);
        lv_obj_set_style_text_color(l, lv_color_hex(C_TEXT2), 0);
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_line_space(l, 10, 0);
        lv_obj_align(l, LV_ALIGN_TOP_MID, 0, 160);
        return;
    }

    int y = 0;
    for (const auto& it : items) {
        lv_obj_t* row = lv_obj_create(_list_scroll);
        lv_obj_set_size(row, ROW_W, ROW_H);
        lv_obj_set_pos(row, 0, y);
        y += ROW_H + ROW_GAP;
        lv_obj_set_style_bg_color(row, lv_color_hex(C_CARD), 0);
        lv_obj_set_style_radius(row, 16, 0);
        lv_obj_set_style_border_width(row, 0, 0);
        lv_obj_set_style_pad_all(row, 0, 0);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);

        // 类型徽标 (提醒·蓝 / 行程·琥珀, 固定色)
        bool trip = (it.kind == "trip");
        lv_obj_t* chip = lv_obj_create(row);
        lv_obj_set_size(chip, 86, 40);
        lv_obj_set_pos(chip, 14, 26);
        lv_obj_set_style_bg_color(chip, lv_color_hex(trip ? KIND_C_TRIP
                                                          : KIND_C_REMIND), 0);
        lv_obj_set_style_radius(chip, 20, 0);
        lv_obj_set_style_border_width(chip, 0, 0);
        lv_obj_set_style_pad_all(chip, 0, 0);
        lv_obj_clear_flag(chip, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_clear_flag(chip, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_t* cl = lv_label_create(chip);
        lv_label_set_text(cl, trip ? "行程" : "提醒");
        lv_obj_set_style_text_font(cl, zh_font_sm(), 0);
        lv_obj_set_style_text_color(cl, lv_color_hex(0x10151A), 0);
        lv_obj_center(cl);

        // 内容 (单行截断); 自建条目还在待传队列 → 「 ·」尾标示意未上云
        bool pending = false;
        if (it.src == "app")
            for (auto& o : owned)
                if (o.op == "put" && o.id == it.id) { pending = true; break; }
        std::string tx = it.text;
        if (pending) tx += " ·";
        lv_obj_t* tl = lv_label_create(row);
        lv_label_set_text(tl, tx.c_str());
        lv_obj_set_style_text_font(tl, zh_font_md(), 0);
        lv_obj_set_style_text_color(tl, lv_color_hex(C_TEXT), 0);
        lv_label_set_long_mode(tl, LV_LABEL_LONG_DOT);
        lv_obj_set_pos(tl, 116, 8);
        lv_obj_set_width(tl, ROW_W - 116 - (trip ? 30 : 150));

        // 时间行: 过去时取强调色 (oneapp 同款); 行程带结束时刻与地点
        bool over = it.due && it.due < now &&
                    (!trip || (it.tend ? it.tend : it.due) < now);
        std::string tlab = sched_date_base(it.due) + " " + sched_hhmm(it.due);
        std::string rel = sched_date_rel(it.due);
        if (!rel.empty()) tlab += " " + rel;
        if (trip) {
            long long te = it.tend ? it.tend : it.due;
            tlab += " - " + sched_hhmm(te);
            if (sched_date_base(te) != sched_date_base(it.due))
                tlab += " (" + sched_date_base(te) + ")";
            if (!it.loc.empty()) tlab += " · " + it.loc;
        }
        lv_obj_t* tm = lv_label_create(row);
        lv_label_set_text(tm, tlab.c_str());
        lv_obj_set_style_text_font(tm, zh_font_sm(), 0);
        lv_obj_set_style_text_color(tm, lv_color_hex(over ? C_ACCENT : C_TEXT2), 0);
        lv_label_set_long_mode(tm, LV_LABEL_LONG_DOT);
        lv_obj_set_pos(tm, 116, 48);
        lv_obj_set_width(tm, ROW_W - 116 - (trip ? 30 : 150));

        // 提醒行「完成」快捷钮 (行程没有完成态, 只点行编辑)
        if (!trip) {
            lv_obj_t* ok = lv_button_create(row);
            lv_obj_set_size(ok, 110, 64);
            lv_obj_align(ok, LV_ALIGN_RIGHT_MID, -14, 0);
            lv_obj_set_style_bg_color(ok, lv_color_hex(C_ACCENT), 0);
            lv_obj_set_style_radius(ok, 14, 0);
            {
                auto* req = new RowReq{this, it};
                lv_obj_add_event_cb(ok, [](lv_event_t* e) {
                    auto* req = static_cast<RowReq*>(lv_event_get_user_data(e));
                    if (lv_event_get_code(e) == LV_EVENT_DELETE) { delete req; return; }
                    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
                    req->app->_completeItem(req->item);
                }, LV_EVENT_ALL, req);
            }
            lv_obj_t* okl = lv_label_create(ok);
            lv_label_set_text(okl, "完成");
            lv_obj_set_style_text_font(okl, zh_font_md(), 0);
            lv_obj_set_style_text_color(okl, lv_color_hex(theme::ink_on(C_ACCENT)), 0);
            lv_obj_center(okl);
        }

        // 点行 = 编辑 (RowReq 持条目副本; LV_EVENT_DELETE 自释放)
        auto* req = new RowReq{this, it};
        lv_obj_add_event_cb(row, [](lv_event_t* e) {
            auto* req = static_cast<RowReq*>(lv_event_get_user_data(e));
            if (lv_event_get_code(e) == LV_EVENT_DELETE) { delete req; return; }
            if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
            req->app->_formOpen(&req->item);
        }, LV_EVENT_ALL, req);
    }
}

// ═══════════════════════ 同步 (一轮=先发后拉) ════════════════════════════
void AppSchedule::_syncRound(bool pull)
{
    auto ops = opsOwned();
    bool has_tok = !NotesAccountPanel::token().empty();
    if (!has_tok) {
        if (pull) {                              // 未登录: 无云端, 只显本地
            std::lock_guard<std::mutex> lk(_mu);
            _cloud.clear();
            _list_ready = true;
        }
        return;
    }
    if (ops.empty() && !pull) return;            // 无待传: 不空转
    if (_sync_busy.exchange(true)) return;       // 同一时刻只跑一轮

    auto alive = _alive;
    auto hdr_post = NotesAccountPanel::auth_header();
    hdr_post.push_back({"Content-Type", "application/json"});
    auto hdr_get = NotesAccountPanel::auth_header();

    bool started = GetHAL()->tryRunDetached([this, alive, ops, hdr_post, hdr_get]() {
        // ① 按序发送待同步操作 (oneapp _sched_sync_fn 同款语义)
        std::vector<std::pair<long long, SyncResItem>> res;
        bool down = false, auth = false;
        for (const auto& o : ops) {
            const char* path = (o.op == "put")  ? "/v1/sched-item"
                             : (o.op == "del")  ? "/v1/sched-del"
                                                : "/v1/sched-done";
            nlohmann::json b;
            b["id"] = o.id;
            if (o.op == "put") {
                b["kind"] = o.kind;
                b["text"] = o.text;
                b["due"] = (double)o.due;
                b["tend"] = (double)o.tend;
                b["loc"] = o.loc;
                b["done"] = o.done;
                if (!o.fork_of.empty()) b["fork_of"] = o.fork_of;
            } else if (o.op == "done") {
                b["done"] = o.done ? 1 : 0;
            }
            auto resp = GetHAL()->httpPost(std::string(NA_BASE) + path,
                                           b.dump(), hdr_post);
            int st = resp.status;
            // 2xx=成功; 400/404/409=云端不可能再接受 → 出队丢弃;
            // 其余 (0=断网, 401, 403, 429, 5xx) 保留重试
            bool keep = (st == 0 || st == 401 || st == 403 || st == 429 || st >= 500);
            if (st == 401) auth = true;
            res.push_back({o.s, SyncResItem{o.s, st, keep}});
            mclog::tagInfo(TAG, "sync {} id={} st={}", o.op, o.id, st);
            if (st == 0) { down = true; break; }     // 断网即停
        }

        // ② 发完顺手拉最新列表 (断网跳过)
        bool pull_ran = !down, pull_ok = false;
        std::vector<SchedItem> cloud;
        if (pull_ran) {
            auto r2 = GetHAL()->httpGet(std::string(NA_BASE) + "/v1/sched", hdr_get);
            if (r2.status == 200 && !r2.body.empty()) {
                auto j = PsramJson::parse(r2.body, nullptr, false);
                if (!j.is_discarded() && j.is_object()) {
                    auto parse_list = [&](const char* key, bool is_trip) {
                        auto arr = j.find(key);
                        if (arr == j.end() || !arr->is_array()) return;
                        for (auto& n : *arr) {
                            if (!n.is_object()) continue;
                            SchedItem it;
                            it.kind = is_trip ? "trip" : "remind";
                            it.id = NotesAccountPanel::jstr(n, "id");
                            it.text = NotesAccountPanel::jstr(n, "text");
                            it.loc = is_trip ? NotesAccountPanel::jstr(n, "loc") : "";
                            it.src = NotesAccountPanel::jstr(n, "src");
                            it.due = (long long)NotesAccountPanel::jnum(n, "due");
                            it.tend = is_trip
                                          ? (long long)NotesAccountPanel::jnum(n, "tend")
                                          : 0;
                            if (!it.id.empty()) cloud.push_back(std::move(it));
                        }
                    };
                    parse_list("reminds", false);
                    parse_list("trips", true);
                    pull_ok = true;
                    mclog::tagInfo(TAG, "pull ok: {} items", cloud.size());
                }
            }
            if (!pull_ok)
                mclog::tagWarn(TAG, "pull failed status={}", r2.status);
        }

        {
            std::lock_guard<std::mutex> lk(_mu);
            _sync_res.clear();
            for (auto& r : res) _sync_res.push_back(r.second);
            _sync_auth = auth;
            _sync_pull_ran = pull_ran;
            _sync_pull_ok = pull_ok;
            if (pull_ok) _cloud = std::move(cloud);
        }
        if (*alive) _sync_done = true;
        _sync_busy = false;
    }, 16 * 1024);
    if (!started) {
        _sync_busy = false;                      // 线程起不来: 不卡死, 留队重试
        _toast = T_REFRESH_FAIL;
    }
}

void AppSchedule::_applySyncResult()
{
    std::vector<SyncResItem> res;
    bool auth = false, pull_ran = false, pull_ok = false;
    {
        std::lock_guard<std::mutex> lk(_mu);
        res = _sync_res;
        _sync_res.clear();
        auth = _sync_auth;
        pull_ran = _sync_pull_ran;
        pull_ok = _sync_pull_ok;
    }

    bool any_keep = false;
    int n_bad = 0;
    std::set<long long> gone;                    // 成功/永久失败 → 出队
    for (auto& r : res) {
        if (r.keep) any_keep = true;
        else {
            gone.insert(r.s);
            if (r.st != 200) n_bad++;
        }
    }
    if (!gone.empty()) {
        std::lock_guard<std::mutex> lk(g_ops_mu);
        g_ops.erase(std::remove_if(g_ops.begin(), g_ops.end(),
                                   [&](const SchedOp& o) {
                                       return gone.count(o.s) > 0;
                                   }),
                    g_ops.end());
        opsSave();
    }
    _backoff_ms = any_keep ? GetHAL()->millis() + 15000 : 0;   // 没发成 → 退避

    if (!res.empty()) {
        if (auth)          _toast = T_AUTH_FAIL;
        else if (n_bad)    _toast = T_N_ACCEPTED;
        else {
            size_t left = opsOwned().size();
            if (left) { _toast = T_SYNC_LEFT; _toast_n = (int)left; }
            else        _toast = T_SYNCED;
        }
    } else if (pull_ran && !pull_ok) {
        _toast = T_REFRESH_FAIL;
    }
    _list_ready = true;
}

// ═══════════════════════ 状态行 / toast ══════════════════════════════════
void AppSchedule::_refreshStatus()
{
    if (!_status_lbl || !_scr) return;
    size_t n = _mergedItems().size();
    size_t pend = opsOwned().size();
    auto tok = NotesAccountPanel::token();
    auto usr = NotesAccountPanel::user();
    char head[24];
    snprintf(head, sizeof head, "共 %d 条 · ", (int)n);
    std::string s = head;
    uint32_t color = C_TEXT2;
    if (tok.empty())              s += "未登录 · 仅本机";
    else if (pend)              { s += "待同步 " + std::to_string(pend); color = C_ACCENT; }
    else if (_sync_busy.load())   s += "同步中…";
    else                          s += "@" + (usr.empty() ? "?" : usr);
    if (s == _status_cache) return;              // 去重: 内容没变不重设
    _status_cache = s;
    lv_label_set_text(_status_lbl, s.c_str());
    lv_obj_set_style_text_color(_status_lbl, lv_color_hex(color), 0);
}

void AppSchedule::_setStatus(const char* txt, uint32_t color)
{
    if (!_status_lbl) return;
    _status_cache = txt;
    lv_label_set_text(_status_lbl, txt);
    lv_obj_set_style_text_color(_status_lbl, lv_color_hex(color), 0);
}

void AppSchedule::_showToast(int code)
{
    if (!_status_lbl) return;
    int n = _toast_n.exchange(-1);
    char buf[48];
    const char* txt = "";
    uint32_t color = C_TEXT2;
    switch (code) {
    case T_SYNCED:        txt = "已上云 · 日程已同步"; color = C_OK; break;
    case T_SYNC_LEFT:     snprintf(buf, sizeof buf, "同步中 · 还剩 %d 条", n);
                          txt = buf; color = C_ACCENT; break;
    case T_N_ACCEPTED:    txt = "部分改动云端未接受"; color = C_DANGER; break;
    case T_AUTH_FAIL:     txt = "上云失败 · 请重新登录"; color = C_DANGER; break;
    case T_DONE:          txt = "已完成"; color = C_OK; break;
    case T_DELETED:       txt = "已删除"; color = C_OK; break;
    case T_SAVED_UP:      txt = "已保存 · 上云中"; color = C_OK; break;
    case T_SAVED_OFFLINE: txt = "已保存 · 联网后自动上云"; color = C_TEXT2; break;
    case T_SAVED_LOCAL:   txt = "已保存 · 仅本机 (登录后自动上云)"; color = C_TEXT2; break;
    case T_REFRESH_FAIL:  txt = "刷新失败 · 请检查网络"; color = C_DANGER; break;
    case T_TRIP_NO_DONE:  txt = "行程没有完成态"; color = C_DANGER; break;
    case T_QUEUE_FULL:    txt = "待同步队列已满, 请联网后再试"; color = C_DANGER; break;
    default: return;
    }
    _setStatus(txt, color);
    _status_reset_ms = GetHAL()->millis() + 2500;
}

// ═══════════════════════ 操作: 完成 ══════════════════════════════════════
void AppSchedule::_completeItem(const SchedItem& it)
{
    if (it.kind != "remind") { _toast = T_TRIP_NO_DONE; return; }
    // 自建提醒云端翻 done; 来源提醒 = 云端隐藏 (来源端仍显示未完成)
    SchedOp o;
    o.op = (it.src == "app") ? "done" : "del";
    o.id = it.id;
    o.done = 1;
    if (!opsEnqueue(std::move(o))) { _toast = T_QUEUE_FULL; return; }
    _toast = T_DONE;
    _renderList();
    _syncRound(false);
}

// ═══════════════════════ 表单 (新建/编辑/fork) ═══════════════════════════
void AppSchedule::_formOpen(const SchedItem* it)
{
    if (!_scr) return;
    _formClose();                                // 幂等: 已开先收
    long long base = sched_next_hour();
    _fm = FormState{};
    if (it == nullptr) {
        _fm.mode = 0;
        _fm.trip = false;
        _fm.id = sched_gen_id();
        _fm.due = base;
        _fm.tend = base + 3600;
    } else {
        bool app = (it->src == "app");
        _fm.mode = app ? 1 : 2;
        _fm.trip = (it->kind == "trip");
        _fm.id = app ? it->id : sched_gen_id();
        _fm.fork_of = app ? "" : it->id;
        _fm.text = it->text;
        _fm.loc = it->loc;
        _fm.due = it->due ? it->due : base;
        _fm.tend = it->tend ? it->tend : _fm.due;
    }

    // ── 遮罩 + 卡片 ──
    auto* modal = lv_obj_create(_scr);
    _modal = modal;
    lv_obj_set_size(modal, SCREEN_W, SCREEN_H);
    lv_obj_set_style_bg_color(modal, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(modal, LV_OPA_60, 0);
    lv_obj_set_style_border_width(modal, 0, 0);
    lv_obj_clear_flag(modal, LV_OBJ_FLAG_SCROLLABLE);

    auto* card = lv_obj_create(modal);
    _modal_card = card;
    lv_obj_set_size(card, 940, 470);
    lv_obj_center(card);
    lv_obj_set_style_bg_color(card, lv_color_hex(C_CARD0), 0);
    lv_obj_set_style_radius(card, 24, 0);
    lv_obj_set_style_border_width(card, 0, 0);
    lv_obj_set_style_pad_all(card, 0, 0);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    auto mk_lbl = [&](lv_obj_t* parent, const char* txt, int x, int y,
                      uint32_t color, const lv_font_t* font) {
        lv_obj_t* l = lv_label_create(parent);
        lv_label_set_text(l, txt);
        lv_obj_set_pos(l, x, y);
        lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
        lv_obj_set_style_text_font(l, font, 0);
        return l;
    };
    auto mk_ta = [&](lv_obj_t* parent, int x, int y, int w, const char* ph) {
        lv_obj_t* ta = lv_textarea_create(parent);
        lv_obj_set_size(ta, w, 56);
        lv_obj_set_pos(ta, x, y);
        lv_obj_set_style_text_color(ta, lv_color_hex(C_TEXT), 0);
        lv_textarea_set_one_line(ta, true);
        lv_textarea_set_placeholder_text(ta, ph);
        lv_obj_set_style_text_font(ta, zh_font_md(), 0);
        lv_obj_set_style_bg_color(ta, lv_color_hex(C_CARD), 0);
        lv_obj_set_style_border_width(ta, 0, 0);
        lv_obj_set_style_radius(ta, 12, 0);
        lv_obj_add_event_cb(ta, [](lv_event_t* e) {
            auto* self = static_cast<AppSchedule*>(lv_event_get_user_data(e));
            self->_showKeyboard(static_cast<lv_obj_t*>(lv_event_get_target(e)));
        }, LV_EVENT_CLICKED, this);
        return ta;
    };
    auto mk_btn = [&](lv_obj_t* parent, const char* txt, int x, int y, int w, int h,
                      uint32_t bg, uint32_t fg, lv_event_cb_t cb,
                      void* ud = nullptr) {
        lv_obj_t* b = lv_button_create(parent);
        lv_obj_set_size(b, w, h);
        lv_obj_set_pos(b, x, y);
        lv_obj_set_style_bg_color(b, lv_color_hex(bg), 0);
        lv_obj_set_style_radius(b, 14, 0);
        lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, this);
        if (ud) lv_obj_set_user_data(b, ud);
        lv_obj_t* l = lv_label_create(b);
        lv_label_set_text(l, txt);
        lv_obj_set_style_text_font(l, zh_font_md(), 0);
        lv_obj_set_style_text_color(l, lv_color_hex(fg), 0);
        lv_obj_center(l);
        return b;
    };
    // 步进组: [<] 值 [>] (日期 ±1 天 / 时间 ±5 分; user_data bit0=日期
    // bit1=结束, 回调还原 date/start)
    auto mk_steper = [&](lv_obj_t* parent, int x, int y, lv_obj_t** val_out,
                         int code) {
        mk_btn(parent, "<", x, y, 60, 56, C_TRACK, C_TEXT,
               [](lv_event_t* e) {
                   auto* self = static_cast<AppSchedule*>(lv_event_get_user_data(e));
                   intptr_t c = (intptr_t)lv_obj_get_user_data(lv_event_get_current_target_obj(e));
                   self->_formStep((c & 1) != 0, (c & 2) == 0, -1);
               }, (void*)(intptr_t)code);
        mk_btn(parent, ">", x + 320, y, 60, 56, C_TRACK, C_TEXT,
               [](lv_event_t* e) {
                   auto* self = static_cast<AppSchedule*>(lv_event_get_user_data(e));
                   intptr_t c = (intptr_t)lv_obj_get_user_data(lv_event_get_current_target_obj(e));
                   self->_formStep((c & 1) != 0, (c & 2) == 0, 1);
               }, (void*)(intptr_t)code);
        lv_obj_t* val = lv_label_create(parent);
        lv_obj_set_pos(val, x + 70, y + 12);
        lv_obj_set_width(val, 240);
        lv_obj_set_style_text_align(val, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_font(val, zh_font_md(), 0);
        lv_obj_set_style_text_color(val, lv_color_hex(C_TEXT), 0);
        *val_out = val;
    };

    _fm_title = mk_lbl(card,
                       _fm.mode == 0 ? "新建日程"
                                     : (_fm.mode == 2 ? "编辑来源日程 · 另存"
                                                      : "编辑日程"),
                       0, 14, C_ACCENT, zh_font_lg());
    lv_obj_align(_fm_title, LV_ALIGN_TOP_MID, 0, 14);
    if (_fm.mode == 2)
        mk_lbl(card, "来源条目 (Mac/iPhone): 保存将另存为新日程并隐藏原件",
               0, 56, C_TEXT2, zh_font_sm());

    // ── 类型行 (y84): 提醒 / 行程 chips (编辑/fork 固定类型, 点击无效) ──
    mk_lbl(card, "类型", 30, 100, C_TEXT2, zh_font_md());
    _fm_kind_r = mk_btn(card, "提醒", 130, 84, 150, 56, KIND_C_REMIND, 0x10151A,
                        [](lv_event_t* e) {
                            auto* self = static_cast<AppSchedule*>(lv_event_get_user_data(e));
                            if (self->_fm.mode == 0 && self->_fm.trip) {
                                self->_fm.trip = false;
                                self->_fm.tend = 0;
                                self->_formApplyKind();
                                self->_formRefreshVals();
                            }
                        });
    _fm_kind_t = mk_btn(card, "行程", 296, 84, 150, 56, C_TRACK, C_TEXT,
                        [](lv_event_t* e) {
                            auto* self = static_cast<AppSchedule*>(lv_event_get_user_data(e));
                            if (self->_fm.mode == 0 && !self->_fm.trip) {
                                self->_fm.trip = true;
                                if (self->_fm.tend < self->_fm.due)
                                    self->_fm.tend = self->_fm.due + 3600;
                                self->_formApplyKind();
                                self->_formRefreshVals();
                            }
                        });

    // ── 内容行 (y156): label + ta + 语音输入 ──
    mk_lbl(card, "内容", 30, 172, C_TEXT2, zh_font_md());
    _fm_ta_text = mk_ta(card, 130, 156, 600, "日程内容…");
    mk_btn(card, "语音", 750, 156, 110, 56, C_ON, C_TEXT,
           [](lv_event_t* e) {
               auto* self = static_cast<AppSchedule*>(lv_event_get_user_data(e));
               if (self->_fm_ta_text)
                   AppVoiceInput::requestMicInput(self->_fm_ta_text);
           });

    // ── 开始日期·时间 (y228, 两组并排) ──
    mk_lbl(card, "开始", 30, 244, C_TEXT2, zh_font_md());
    mk_steper(card, 130, 228, &_fm_sd_lbl, 1);   // 日期·开始 (bit0=1)
    mk_steper(card, 540, 228, &_fm_st_lbl, 0);   // 时间·开始

    // ── 结束日期·时间行 (行程 y300) ──
    _fm_row_end = lv_obj_create(card);
    lv_obj_set_size(_fm_row_end, 940, 70);
    lv_obj_set_pos(_fm_row_end, 0, 300);
    lv_obj_set_style_bg_opa(_fm_row_end, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(_fm_row_end, 0, 0);
    lv_obj_set_style_pad_all(_fm_row_end, 0, 0);
    lv_obj_clear_flag(_fm_row_end, LV_OBJ_FLAG_SCROLLABLE);
    mk_lbl(_fm_row_end, "结束", 30, 16, C_TEXT2, zh_font_md());
    mk_steper(_fm_row_end, 130, 0, &_fm_ed_lbl, 3);   // 日期·结束
    mk_steper(_fm_row_end, 540, 0, &_fm_et_lbl, 2);   // 时间·结束

    // ── 地点行 (行程 y372 / 提醒 y300, applyKind 落位) ──
    _fm_row_loc = lv_obj_create(card);
    lv_obj_set_size(_fm_row_loc, 940, 70);
    lv_obj_set_pos(_fm_row_loc, 0, 372);
    lv_obj_set_style_bg_opa(_fm_row_loc, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(_fm_row_loc, 0, 0);
    lv_obj_set_style_pad_all(_fm_row_loc, 0, 0);
    lv_obj_clear_flag(_fm_row_loc, LV_OBJ_FLAG_SCROLLABLE);
    mk_lbl(_fm_row_loc, "地点", 30, 16, C_TEXT2, zh_font_md());
    _fm_ta_loc = mk_ta(_fm_row_loc, 130, 0, 620, "(可空)");

    // ── 提示行 + 按钮行 ──
    _hint_lbl = mk_lbl(card, "", 30, 436, C_DANGER, zh_font_sm());
    lv_obj_set_width(_hint_lbl, 880);
    lv_label_set_long_mode(_hint_lbl, LV_LABEL_LONG_DOT);
    _fm_row_btns = lv_obj_create(card);
    lv_obj_set_size(_fm_row_btns, 940, 64);
    lv_obj_set_pos(_fm_row_btns, 0, 470);
    lv_obj_set_style_bg_opa(_fm_row_btns, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(_fm_row_btns, 0, 0);
    lv_obj_set_style_pad_all(_fm_row_btns, 0, 0);
    lv_obj_clear_flag(_fm_row_btns, LV_OBJ_FLAG_SCROLLABLE);

    _fm_del_btn = mk_btn(_fm_row_btns, "删除", 30, 0, 170, 64, C_DANGER, 0xFFFFFF,
                         [](lv_event_t* e) {
                             static_cast<AppSchedule*>(lv_event_get_user_data(e))->_formDelete();
                         });
    mk_btn(_fm_row_btns, "取消", 560, 0, 170, 64, C_TRACK, C_TEXT,
           [](lv_event_t* e) {
               static_cast<AppSchedule*>(lv_event_get_user_data(e))->_formClose();
           });
    mk_btn(_fm_row_btns, "保存", 740, 0, 170, 64, C_ACCENT, theme::ink_on(C_ACCENT),
           [](lv_event_t* e) {
               static_cast<AppSchedule*>(lv_event_get_user_data(e))->_formSave();
           });
    if (_fm.mode != 0) lv_obj_clear_flag(_fm_del_btn, LV_OBJ_FLAG_HIDDEN);
    else               lv_obj_add_flag(_fm_del_btn, LV_OBJ_FLAG_HIDDEN);

    // 类型联动: 行数不同 → 地点/按钮行落位 + 行程行显隐
    _formApplyKind();
    lv_textarea_set_text(_fm_ta_text, _fm.text.c_str());
    lv_textarea_set_text(_fm_ta_loc, _fm.loc.c_str());
    _formRefreshVals();
}

// 类型切换后的行落位: 行程=结束行 y300+地点 y372+按钮 y470 (卡 550 高);
// 提醒=地点 y300+按钮 y400 (卡 480 高, 结束行隐藏)
void AppSchedule::_formApplyKind()
{
    if (!_modal_card || !_fm_row_end || !_fm_row_loc || !_fm_row_btns || !_hint_lbl)
        return;
    bool trip = _fm.trip;
    if (trip) {
        lv_obj_set_size(_modal_card, 940, 550);
        lv_obj_clear_flag(_fm_row_end, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_pos(_fm_row_loc, 0, 372);
        lv_obj_set_pos(_fm_row_btns, 0, 470);
        lv_obj_set_pos(_hint_lbl, 30, 436);
    } else {
        lv_obj_set_size(_modal_card, 940, 480);
        lv_obj_add_flag(_fm_row_end, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_pos(_fm_row_loc, 0, 300);
        lv_obj_set_pos(_fm_row_btns, 0, 400);
        lv_obj_set_pos(_hint_lbl, 30, 366);
    }
    // chips 选中态: 选中=类型色底+墨字, 未选=track 底 (文字色挂按钮层)
    lv_obj_set_style_bg_color(_fm_kind_r,
        lv_color_hex(trip ? C_TRACK : KIND_C_REMIND), 0);
    lv_obj_set_style_bg_color(_fm_kind_t,
        lv_color_hex(trip ? KIND_C_TRIP : C_TRACK), 0);
    lv_obj_t* rl = lv_obj_get_child(_fm_kind_r, 0);
    lv_obj_t* tl = lv_obj_get_child(_fm_kind_t, 0);
    if (rl) lv_obj_set_style_text_color(rl,
        lv_color_hex(trip ? C_TEXT : 0x10151A), 0);
    if (tl) lv_obj_set_style_text_color(tl,
        lv_color_hex(trip ? 0x10151A : C_TEXT), 0);
    // 编辑/fork: 类型只读 (视觉降透明示意)
    bool kind_locked = (_fm.mode != 0);
    lv_obj_set_style_bg_opa(_fm_kind_r, kind_locked ? LV_OPA_50 : LV_OPA_COVER, 0);
    lv_obj_set_style_bg_opa(_fm_kind_t, kind_locked ? LV_OPA_50 : LV_OPA_COVER, 0);
}

void AppSchedule::_formRefreshVals()
{
    if (!_fm_sd_lbl) return;
    auto setv = [&](lv_obj_t* l, bool date, bool end) {
        long long t = (end ? _fm.tend : _fm.due);
        if (!t) t = (long long)std::time(nullptr);
        std::string s = date ? (sched_date_base(t) + " " + sched_date_rel(t))
                             : sched_hhmm(t);
        lv_label_set_text(l, s.c_str());
    };
    setv(_fm_sd_lbl, true, false);
    setv(_fm_st_lbl, false, false);
    if (_fm_ed_lbl) setv(_fm_ed_lbl, true, true);
    if (_fm_et_lbl) setv(_fm_et_lbl, false, true);
}

// 步进: date ±1 天 / time ±5 分; 开始挪过结束 → 结束跟走留 1h (oneapp 同款)
void AppSchedule::_formStep(bool date, bool start, int dir)
{
    long long step = date ? 86400 : 300;
    if (start) {
        _fm.due += step * dir;
        if (_fm.trip && _fm.tend < _fm.due) _fm.tend = _fm.due + 3600;
    } else {
        _fm.tend += step * dir;
        if (_fm.trip && _fm.tend < _fm.due) _fm.tend = _fm.due;
    }
    _formRefreshVals();
}

void AppSchedule::_formSave()
{
    if (!_modal) return;
    const char* tx = _fm_ta_text ? lv_textarea_get_text(_fm_ta_text) : "";
    std::string text = tx ? tx : "";
    // 去首尾空白
    size_t b = text.find_first_not_of(" \t\r\n");
    size_t e2 = text.find_last_not_of(" \t\r\n");
    text = (b == std::string::npos) ? "" : text.substr(b, e2 - b + 1);
    if (text.empty()) {
        lv_label_set_text(_hint_lbl, "内容不能为空");
        return;
    }
    if (!_fm.trip) _fm.tend = 0;                 // 提醒无结束

    SchedOp o;
    o.op = "put";
    o.id = _fm.id;
    o.kind = _fm.trip ? "trip" : "remind";
    o.text = sched_trim_chars(text, 40);
    o.loc = (_fm.trip && _fm_ta_loc)
                ? sched_trim_chars(lv_textarea_get_text(_fm_ta_loc), 16)
                : "";
    o.due = _fm.due;
    o.tend = _fm.trip ? _fm.tend : 0;
    if (_fm.mode == 2) o.fork_of = _fm.fork_of;
    if (!opsEnqueue(std::move(o))) {
        lv_label_set_text(_hint_lbl, "待同步队列已满, 请联网后再试");
        return;
    }
    _formClose();
    _renderList();
    // 上云预期提示 (oneapp 同款三态)
    if (NotesAccountPanel::token().empty())
        _toast = T_SAVED_LOCAL;
    else if (GetHAL()->isWifiConnected())
        _toast = T_SAVED_UP;
    else
        _toast = T_SAVED_OFFLINE;
    _syncRound(false);
}

void AppSchedule::_formDelete()
{
    if (!_modal) return;
    SchedOp o;
    o.op = "del";
    // fork 态删除的是来源原件 (fork_of); 自建/新建删自身 id
    o.id = (_fm.mode == 2) ? _fm.fork_of : _fm.id;
    if (o.id.empty()) o.id = _fm.id;
    if (!opsEnqueue(std::move(o))) { _toast = T_QUEUE_FULL; return; }
    _formClose();
    _renderList();
    _toast = T_DELETED;
    _syncRound(false);
}

void AppSchedule::_formClose()
{
    _hideKeyboard();
    if (_modal) {
        lv_obj_delete_async(_modal);             // 回调链上删祖先必须 async
        _modal = nullptr;
        _modal_card = nullptr;
        _fm_ta_text = _fm_ta_loc = nullptr;
        _fm_kind_r = _fm_kind_t = nullptr;
        _fm_sd_lbl = _fm_st_lbl = _fm_ed_lbl = _fm_et_lbl = nullptr;
        _fm_row_end = _fm_row_loc = _fm_row_btns = nullptr;
        _hint_lbl = _fm_del_btn = _fm_title = nullptr;
    }
}

void AppSchedule::_showKeyboard(lv_obj_t* ta)
{
    if (!_kb || !ta) return;
    if (GetHAL()->usbKeyboardDetect()) return;   // 实体键盘直打, 不弹屏
    lv_keyboard_set_textarea(_kb, ta);
    lv_obj_clear_flag(_kb, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(_kb);
    // 表单卡顶到屏幕上缘: 焦点输入框 (尤其行程「地点」) 露出键盘上缘
    if (_modal_card) lv_obj_align(_modal_card, LV_ALIGN_TOP_MID, 0, 8);
}

void AppSchedule::_hideKeyboard()
{
    if (_kb) lv_obj_add_flag(_kb, LV_OBJ_FLAG_HIDDEN);
    if (_modal_card) lv_obj_center(_modal_card);   // 收键盘恢复居中
}

// ── 底缘上拨退出 (app_idea 同款: 滚动共存 + 键盘→表单→退出逐层收) ─────────
void AppSchedule::_installSwipeGesture()
{
    _removeSwipeGesture();
    for (lv_indev_t* indev = lv_indev_get_next(nullptr); indev;
         indev = lv_indev_get_next(indev)) {
        if (lv_indev_get_type(indev) != LV_INDEV_TYPE_POINTER) continue;
        _gesture_ctx = new SwipeCtx{this, _alive, 0, 0, 0};
        lv_indev_add_event_cb(indev, [](lv_event_t* e) {
            auto* ctx = static_cast<SwipeCtx*>(lv_event_get_user_data(e));
            auto alive = ctx->alive.lock();
            if (!alive || !*alive) return;
            AppSchedule* app = ctx->app;
            if (!app->_scr || lv_screen_active() != app->_scr) return;  // 前台守卫
            lv_indev_t* dev = static_cast<lv_indev_t*>(lv_event_get_target(e));
            const lv_event_code_t code = lv_event_get_code(e);
            lv_point_t p;
            if (code == LV_EVENT_PRESSED) {
                lv_indev_get_point(dev, &p);
                ctx->press_x = p.x;
                ctx->press_y = p.y;
                ctx->scroll_at_press = app->_list_scroll
                                           ? lv_obj_get_scroll_y(app->_list_scroll) : 0;
                return;
            }
            bool hit = false;
            if (code == LV_EVENT_GESTURE) {
                hit = lv_indev_get_gesture_dir(dev) == LV_DIR_TOP &&
                      ctx->press_y > 650;
            } else if (code == LV_EVENT_RELEASED) {
                lv_indev_get_point(dev, &p);
                const int dx = p.x - ctx->press_x, dy = p.y - ctx->press_y;
                hit = ctx->press_y > 650 && dy < -120 && abs(dy) > abs(dx) * 2;
            }
            if (!hit) return;
            // 键盘开着 → 只收键盘; 表单开着 → 只收表单 (radio 同款)
            bool kb_vis = app->_kb &&
                          !lv_obj_has_flag(app->_kb, LV_OBJ_FLAG_HIDDEN);
            if (kb_vis) {
                app->_hideKeyboard();
                return;
            }
            if (app->_modal) {
                auto* defer = new SwipeCtx{*ctx};
                lv_async_call([](void* u) {
                    auto* c = static_cast<SwipeCtx*>(u);
                    auto a = c->alive.lock();
                    if (a && *a && c->app->_modal) c->app->_formClose();
                    delete c;
                }, defer);
                return;
            }
            // 列表滚动中的上拨不算退出 (滚动位移 >10px)
            if (app->_list_scroll &&
                abs((int)lv_obj_get_scroll_y(app->_list_scroll) -
                    ctx->scroll_at_press) > 10) return;
            auto* defer = new SwipeCtx{*ctx};
            lv_async_call([](void* u) {
                auto* c = static_cast<SwipeCtx*>(u);
                auto a = c->alive.lock();
                if (a && *a) c->app->_requestClose();
                delete c;
            }, defer);
        }, LV_EVENT_ALL, _gesture_ctx);
        _gesture_indev = indev;
        break;
    }
}

void AppSchedule::_removeSwipeGesture()
{
    if (_gesture_indev) {
        lv_indev_remove_event_cb_with_user_data(_gesture_indev, nullptr,
                                                _gesture_ctx);
        _gesture_indev = nullptr;
        _gesture_ctx = nullptr;
    }
}
