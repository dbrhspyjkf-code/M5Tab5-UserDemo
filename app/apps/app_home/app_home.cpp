#include "app_home.h"
#include "../utils/cbin_fonts.h"
#include <mooncake.h>
#include <mooncake_log.h>
#include <smooth_lvgl.h>
#include <hal/hal.h>
#include <ctime>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <nlohmann/json.hpp>
#include "../utils/psram_json.h"
#include <xiaozhi_ctl.h>
#include "../app_voice_input/app_voice_input.h"
#include "../app_ha/ha_weather.h"          // 网络弹窗 hostOnly 解析 (天气已不依赖)
#include "../utils/weather/open_meteo.h"
#include "../utils/weather/weather_icons.h"   // 天气状况图标 (oneapp 同款和风线稿)
#include "../app_settings/app_settings.h"
#include "../utils/datetime/lunar_calendar.h"
#include "../utils/theme/theme.h"
#include "../utils/news/news_feeds.h"
#include "../utils/news/news_rss.h"
#include "../utils/news/news_em.h"       // 东方财富 7x24 快讯直连 (新闻卡页 1, 2026-01-01)
#include "../utils/power_scheduler.h"
#include "../utils/notes_account/notes_account_panel.h"
#include "ipo_direct.h"          // 新股申购直连东财 (去 OrangePi)
#include "daily_sentence.h"       // 每日一句本地 DB (去 OrangePi)
#ifndef PLATFORM_BUILD_DESKTOP
#include "../utils/assets/assets_partition.h"
#endif

static const std::string _tag = "app-home";
// 设置弹窗「账户」Tab 的想法云账户面板 (file-static: 面板自带 worker/键盘/扫码层,
// 生命周期随弹窗 open/close, 实例常驻避免重建)
static NotesAccountPanel g_notes_acct;

// 中文字体: 设备从 res 分区 mmap 20px cbin (与 calendar/stocks/rfid/ha/
// radio/reachy 同一模式)。此前直接链接 C 数组版 font_puhui_20_4, 与 res 的
// font_zh_20 是同一字体的两份拷贝, 白占 app 镜像 1.19MB (2026-10-30 移除)。
// res 异常时回退 xiaozhi 内嵌 30px 聊天字体 (已在镜像, 不额外占 flash)。
// 桌面: 无 res 分区, 用 xiaozhi-fonts 编译进的 puhui_20 子集——缺股票生僻
// 字 (钶锶等), 仅影响模拟器观感, 设备端 res 20px 正常 (2026-10-28 实锤)。
#if defined(PLATFORM_BUILD_DESKTOP) && !defined(PLATFORM_BUILD_WEB)
#include "../../../platforms/tab5/managed_components/78__xiaozhi-fonts/include/cbin_font.h"
extern "C" const lv_font_t font_puhui_20_4;
static const lv_font_t* zh_font_lg() { return &font_puhui_20_4; }
static const lv_font_t* zh_font_md() { return &font_puhui_20_4; }
static const lv_font_t* zh_font_sm() { return &font_puhui_20_4; }
#elif defined(PLATFORM_BUILD_WEB)
// web: 三档 cbin 与真机逐字节一致 (资产镜像 assets.img)
#include "web_fonts.h"
static const lv_font_t* zh_font_lg() { return webui::font_30(); }
static const lv_font_t* zh_font_md() { return webui::font_24(); }
static const lv_font_t* zh_font_sm() { return webui::font_20(); }
#else
#include <cbin_font.h>
// 2026-10-31 分层终版 (用户确认): 主页基准视觉 = 小智对话 30px——
//   lg = 30px (2026-12-28 起由内嵌改 res 分区 font_zh_30, 见 utils/cbin_fonts.h),
//        无缩放标签直用 (状态栏/每日一句/弹窗);
//   md = res font_zh_24 (24px), 专供带 1.25x transform 的标签 (hero 日期/
//        农历/天气/主页按钮): 24×1.25 = 30px 视觉, 缩放架构不动;
//   sm = res font_zh_20 (20px), 右列密集卡 + IPO + 天气弹窗正文:
//        20×1.25 = 25px 视觉 (历史观感, 密排不溢出)。
// res 异常一律回退 30px。此前 97bf27d 曾把三档全指 res font_zh_20,
// 首刷后全主页缩成 20px (用户实锤"没变大"), 勿再合并档位。
static const lv_font_t* zh_font_lg()
{
    static lv_font_t* f = cbin_fonts::zh30();
    return f;
}
static const lv_font_t* zh_font_md()
{
    static lv_font_t* f = []() -> lv_font_t* {
        const uint8_t* p = assets_part::find("font_zh_24");
        return p ? cbin_font_create(const_cast<uint8_t*>(p)) : nullptr;
    }();
    return f ? f : zh_font_lg();
}
static const lv_font_t* zh_font_sm()
{
    static lv_font_t* f = []() -> lv_font_t* {
        const uint8_t* p = assets_part::find("font_zh_20");
        return p ? cbin_font_create(const_cast<uint8_t*>(p)) : nullptr;
    }();
    return f ? f : zh_font_lg();
}
#endif

AppHome::AppHome()
{
    setAppInfo().name = "AppHome";
}

void AppHome::addApp(const std::string& key, const std::string& name, int app_id)
{
    _cands.push_back({key, name, app_id});
}

void AppHome::addCandidate(const std::string& key, const std::string& name, int app_id)
{
    _cands.push_back({key, name, app_id});
}

// ── 主页 Dock 配置 (NVS home_dock = JSON key 数组; oneapp cardputer
// settings.json cfg["apps"] 的 dock 槽位模型同款语义) ────────────────────────
namespace {
// 缺省 Dock 序 (= installer addApp 缺省注册序; NVS 损坏/为空时回它)
const char* const kDockDefault[] = {"ha", "news", "stocks", "radio",
                                    "player", "idea", "tools"};
constexpr const char* kDockNvsKey = "home_dock";   // NVS key ≤15 字符
}  // namespace

const AppHome::AppEntry* AppHome::_dockFind(const std::string& key) const
{
    for (const auto& c : _cands)
        if (c.key == key) return &c;
    return nullptr;
}

void AppHome::_loadDockCfg()
{
    const std::string raw = GetHAL()->getConfig(kDockNvsKey, "");
    std::vector<std::string> out;
    if (!raw.empty()) {
        try {
            auto j = PsramJson::parse(raw, nullptr, false);
            if (!j.is_discarded() && j.is_array())
                for (const auto& it : j)
                    if (it.is_string()) out.push_back(it.get<std::string>());
        } catch (...) {}
    }
    if (out.empty()) {   // 首次/损坏 → 缺省序
        for (const char* k : kDockDefault) out.push_back(k);
    }
    // 净化: 只留已知候选, 去重; tools 恒末位恒显示 (oneapp 末槽锁死同款)
    std::vector<std::string> clean;
    for (const auto& k : out) {
        if (!_dockFind(k) || k == "tools") continue;
        bool dup = false;
        for (const auto& x : clean)
            if (x == k) { dup = true; break; }
        if (!dup) clean.push_back(k);
    }
    if ((int)clean.size() > DOCK_MAX - 1) clean.resize(DOCK_MAX - 1);
    clean.push_back("tools");
    _dock_order = std::move(clean);
}

void AppHome::_saveDockCfg()
{
    std::string raw = "[";
    for (size_t i = 0; i < _dock_order.size(); i++) {
        if (i) raw += ',';
        raw += '"' + _dock_order[i] + '"';
    }
    raw += ']';
    GetHAL()->setConfig(kDockNvsKey, raw);
}

// 按 _dock_order 重建底部 Dock 按钮 (只删按钮不动屏/弹窗 — 设置·App Tab
// 改完即时生效). 布局参数与首版一致: 单行贴底, 均宽 + 30 间距.
void AppHome::_rebuildDock()
{
    for (lv_obj_t* b : _dock_btns)
        if (b) lv_obj_delete(b);
    _dock_btns.clear();
    _btn_data.clear();

    const int n = (int)_dock_order.size();
    if (n <= 0) return;
    _btn_data.reserve(n);
    static constexpr int BTN_H      = 76;
    static constexpr int BTN_GAP    = 14;   // 30→14 (2026-12-15 用户: 按钮加宽,
    static constexpr int SIDE_PAD   = 8;    // 12→8; 满 8 个时 145px 四字名不裁「居」)
    static constexpr int BOTTOM_PAD = 12;

    const int avail_w = 1280 - 2 * SIDE_PAD - (n - 1) * BTN_GAP;
    const int btn_w   = avail_w / n;
    const int total_w = n * btn_w + (n - 1) * BTN_GAP;
    const int start_x = (1280 - total_w) / 2;
    const int y       = 720 - BTN_H - BOTTOM_PAD;

    for (int i = 0; i < n; i++) {
        const AppEntry* e = _dockFind(_dock_order[i]);
        if (!e) continue;
        _btn_data.push_back({this, e->app_id});
        BtnData& bd = _btn_data.back();

        lv_obj_t* btn = lv_obj_create(_scr);
        lv_obj_set_size(btn, btn_w, BTN_H);
        lv_obj_set_pos(btn, start_x + i * (btn_w + BTN_GAP), y);
        lv_obj_set_style_bg_color(btn, lv_color_hex(theme::cur().card[3]), 0);
        lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(btn, lv_color_hex(theme::cur().press), LV_STATE_PRESSED);
        lv_obj_set_style_radius(btn, 20, 0);
        lv_obj_set_style_border_width(btn, 1, 0);
        lv_obj_set_style_border_color(btn, lv_color_hex(theme::cur().border), 0);
        lv_obj_set_style_border_opa(btn, LV_OPA_70, 0);
        lv_obj_set_style_shadow_width(btn, 0, 0);
        lv_obj_clear_flag(btn, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(btn, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t* lbl = lv_label_create(btn);
        lv_label_set_text(lbl, e->name.c_str());
        lv_obj_set_align(lbl, LV_ALIGN_CENTER);
        lv_obj_set_style_text_color(lbl, lv_color_hex(theme::cur().text_hi), 0);  // 随主题(浅色主题深字)
        lv_obj_set_style_text_font(lbl, zh_font_md(), 0);  // 24px×1.25=30px 视觉
        lv_obj_set_style_transform_scale(lbl, 320, 0);   // ≈1.25x: 按钮文字再大一点 (用户指定)
        // transform 默认 pivot=左上角 → 放大后视觉偏右下不居中 (hero 日期同款坑);
        // 锁中心 pivot 后 CENTER 对齐即真居中 (2026-12-15 用户指出按钮文字不居中)
        lv_obj_set_style_transform_pivot_x(lbl, LV_PCT(50), 0);
        lv_obj_set_style_transform_pivot_y(lbl, LV_PCT(50), 0);
        lv_obj_set_style_text_opa(lbl, LV_OPA_COVER, 0);

        lv_obj_add_event_cb(btn, _btn_event_cb, LV_EVENT_CLICKED, &bd);
        _dock_btns.push_back(btn);
    }
}

void AppHome::restoreScreen()
{
    if (_scr) {
        lv_screen_load(_scr);
    }
    _child_app_id = -1;
}

void AppHome::onCreate()
{
    open();  // home auto-opens immediately after install
}

void AppHome::onOpen()
{
    mclog::tagInfo(_tag, "on open");

    // 防重入守卫 (同其他 app): 若 mooncake 在未 onClose 的情况下再次 open,
    // 直接复用现有屏, 防整屏泄漏.
    if (_scr) {
        lv_screen_load(_scr);
        return;
    }

    // 亮度持久化 (设置·系统 Tab 滑条写 NVS backlight): 开机/rebuild 恢复。
    // 异常值回 100; 屏保降亮/恢复逻辑 (AppIdleScreen) 语义不变。
    {
        int b = atoi(GetHAL()->getConfig("backlight", "100").c_str());
        if (b < 1 || b > 100) b = 100;
        GetHAL()->setDisplayBrightness((uint8_t)b);
    }

    // Create a dedicated screen so other apps can own their own screens
    _scr = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(_scr, lv_color_hex(theme::cur().page), 0);   // 屏底随主题(2026-10-26 弃背景图; 深色主题仍纯黑)
    lv_obj_clear_flag(_scr, LV_OBJ_FLAG_SCROLLABLE);

    // Stable storage for button user_data pointers — must not reallocate after reserve
    // 长按阈值 500ms (每日一句卡长按换句, 与股票卡片一致; 全局 indev 设置)
    for (lv_indev_t* inv = lv_indev_get_next(nullptr); inv;
         inv = lv_indev_get_next(inv))
        if (lv_indev_get_type(inv) == LV_INDEV_TYPE_POINTER)
            lv_indev_set_long_press_time(inv, 500);

    _btn_data.clear();

    // 主页 Dock (设置·App Tab 可配显隐/顺序): NVS 配置 → 底部按钮行
    _loadDockCfg();
    _rebuildDock();

    // ── Hero card (deep pine green, video-style) — replaces the old top status bar ──
    // Clock / date / lunar / weather lines in light ink on flat deep green
    // (#204234, 2026-10-26 用户多轮收敛: 比右侧列表卡略亮、整体更暗), tiny
    // caption on top, wifi/mail/gear/battery icons in a row at the bottom.
    // This card is the single accent block of the whole home screen.
    lv_obj_t* hero = lv_obj_create(_scr);
    lv_obj_set_pos(hero, 12, 12);
    lv_obj_set_size(hero, 400, 608);  // 12+608+12(到按钮)+76(按钮)+12(底)=720
    lv_obj_set_style_bg_color(hero, lv_color_hex(theme::cur().hero), 0);
    lv_obj_set_style_bg_opa(hero, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(hero, 26, 0);
    lv_obj_set_style_border_width(hero, 0, 0);
    lv_obj_set_style_shadow_width(hero, 0, 0);
    lv_obj_set_style_pad_all(hero, 0, 0);
    lv_obj_clear_flag(hero, (lv_obj_flag_t)(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));



    _status_time = lv_label_create(hero);
    lv_obj_set_style_text_font(_status_time, &lv_font_montserrat_44, 0);
    lv_obj_set_style_text_color(_status_time, lv_color_hex(theme::cur().text_hi), 0);
    lv_label_set_text(_status_time, "--:--");
    // 2026-10-30 二次上移: time 104→24 (顶部大空白), 各行保持原间距 52/54,
    // 天气下句子区扩到 150px (en 3 行 + cn 2 行视觉高度)
    lv_obj_align(_status_time, LV_ALIGN_TOP_MID, 0, 24);

    _status_date = lv_label_create(hero);
    lv_obj_set_style_text_font(_status_date, zh_font_md(), 0);
    lv_obj_set_style_text_color(_status_date, lv_color_hex(theme::cur().text_hi), 0);
    lv_label_set_text(_status_date, "");
    lv_obj_align(_status_date, LV_ALIGN_TOP_MID, 0, 96);
    lv_obj_set_style_transform_scale(_status_date, 320, 0);   // 1.25x 与右列卡片一致 (时钟不动, 2026-10-28 用户指定)
    // transform 默认 pivot=左上角: 放大后整体右移 ~25% 自宽, 视觉不居中
    // (2026-10-30 用户实锤); 锁中心 pivot 后 TOP_MID 对齐即真水平居中
    lv_obj_set_style_transform_pivot_x(_status_date, LV_PCT(50), 0);
    lv_obj_set_style_transform_pivot_y(_status_date, LV_PCT(50), 0);

    _status_lunar = lv_label_create(hero);
    lv_obj_set_style_text_font(_status_lunar, zh_font_md(), 0);
    lv_obj_set_style_text_color(_status_lunar, lv_color_hex(theme::cur().text_soft), 0);
    lv_label_set_text(_status_lunar, "");
    lv_obj_align(_status_lunar, LV_ALIGN_TOP_MID, 0, 148);
    lv_obj_set_style_transform_scale(_status_lunar, 320, 0);
    lv_obj_set_style_transform_pivot_x(_status_lunar, LV_PCT(50), 0);
    lv_obj_set_style_transform_pivot_y(_status_lunar, LV_PCT(50), 0);

    // Weather row (tap → detailed weather dialog): condition icon + temperature
    // (latin font, has °) + condition (zh font), centered in dark ink.
    // 天气状况图标 (2026-12-27, 参考 oneapp 主页天气图标): 和风线稿 A8 蒙版挂在
    // 温度左侧同行 (hero 卡纵向排满, 放不下 oneapp 那种图标独占一行)。行高随之
    // 40 → 图标边长, 中心锁 y=222 不动: 上下各多占 8px (上距农历行 ~12px, 下距
    // 每日一句典型 3 行内容 ~8px; 更长的句子原本就上溢贴天气块)。
    lv_obj_t* wbox = lv_obj_create(hero);
    // 宽度给足 (392≈卡宽): SIZE_CONTENT 会按未缩放文字算宽, 容器默认裁剪会截掉
    // 子标签 1.25x 溢出部分 (「多云」的云被截半); OVERFLOW_VISIBLE 在 9.2 只放宽
    // 到容器自身 ext draw size (无变换=0) 不管用, 直接给宽到卡缘
    lv_obj_set_size(wbox, 400 - 8, wx_icon::kSize);
    lv_obj_set_style_bg_opa(wbox, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(wbox, 0, 0);
    lv_obj_set_style_pad_all(wbox, 0, 0);
    lv_obj_set_style_pad_column(wbox, 10, 0);
    lv_obj_set_flex_flow(wbox, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(wbox, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(wbox, (lv_obj_flag_t)(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));
    lv_obj_align(wbox, LV_ALIGN_TOP_MID, 0, 222 - wx_icon::kSize / 2);

    // 图标随主题色 (与同行温度/条件文字同 text_hi); 无数据先隐藏 (flex 跳过
    // 隐藏项, 不占位), onRunning 拿到缓存后 set_src + 显示。不可点 (lv_image
    // 默认) → 点击落到 wbox 的天气详情路由。
    _status_wicon = lv_image_create(wbox);
    lv_obj_set_style_image_recolor(_status_wicon, lv_color_hex(theme::cur().text_hi), 0);
    lv_obj_add_flag(_status_wicon, LV_OBJ_FLAG_HIDDEN);

    _status_wtemp = lv_label_create(wbox);
    // 数字用 zh 字体 (与 44.11 元同款): montserrat 同尺寸下笔画粗、视觉偏大 (用户反馈)
    lv_obj_set_style_text_font(_status_wtemp, zh_font_md(), 0);
    lv_obj_set_style_text_color(_status_wtemp, lv_color_hex(theme::cur().text_hi), 0);
    lv_label_set_text(_status_wtemp, "");
    lv_obj_set_style_transform_scale(_status_wtemp, 320, 0);
    lv_obj_set_style_transform_pivot_x(_status_wtemp, LV_PCT(50), 0);
    lv_obj_set_style_transform_pivot_y(_status_wtemp, LV_PCT(50), 0);

    _status_wcond = lv_label_create(wbox);
    lv_obj_set_style_text_font(_status_wcond, zh_font_md(), 0);
    lv_obj_set_style_text_color(_status_wcond, lv_color_hex(theme::cur().text_hi), 0);
    lv_label_set_text(_status_wcond, "");
    lv_obj_set_style_transform_scale(_status_wcond, 320, 0);
    lv_obj_set_style_transform_pivot_x(_status_wcond, LV_PCT(50), 0);
    lv_obj_set_style_transform_pivot_y(_status_wcond, LV_PCT(50), 0);

    // Helper: make a hero-card item tappable. tag routes the click:
    // 2 = wifi → network dialog, 3 = gear → quick settings,
    // 4 = weather → weather detail, 5 = mail → settings email sub-page.
    // (tag 1 = power dialog 曾挂电池图标, 2026-11-11 电池显示移除后暂无入口)
    auto make_tappable = [&](lv_obj_t* item, int tag) {
        lv_obj_add_flag(item, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_ext_click_area(item, 18);  // enlarge touch target
        lv_obj_set_user_data(item, (void*)(intptr_t)tag);
        lv_obj_add_event_cb(item, _statusClick_cb, LV_EVENT_CLICKED, this);
    };
    make_tappable(wbox, 4);

    // 每日一句 (2026-10-30 从右列轮播卡移来): 天气下方, 英文 + 中文均
    // **不加 1.25x 缩放**——变换后视觉宽会溢出布局盒, 右端"底"字被容器
    // 裁切 (用户实锤); 直接用卡内全宽 352 排版, sbox 横向居中=卡片居中。
    // 长按换下一句 (offset+1, 轻量重拉)。
    // (2026-10-30 晚: en/cn 升 30px zh_font_lg, 与状态栏农历同大小 (用户两次
    // 反馈 20px/24px 均嫌小); 原生字号无变换, 换行按 352 真宽计算。最长句
    // (en 4 行 + cn 2 行 ≈ 218px) 超出 sbox 150 的部分向上下对称溢出, 下距
    // 分隔线 (512) 仍有 ~80px 余量, 上方极端时贴天气块但不裁切)
    lv_obj_t* sbox = lv_obj_create(hero);
    lv_obj_set_pos(sbox, 24, 246);
    lv_obj_set_size(sbox, 352, 150);
    lv_obj_set_style_bg_opa(sbox, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(sbox, 0, 0);
    lv_obj_set_style_pad_all(sbox, 0, 0);
    lv_obj_set_flex_flow(sbox, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(sbox, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(sbox, 6, 0);
    // 不裁切: LVGL9 默认裁掉超出 sbox 的子内容 —— 长句底部被 150px 盒硬切
    // (2026-11-03 用户实锤)。放开后极端长句向上/下溢出到天气与 IPO 的
    // 空余区 (IPO/天气常为空), 而不是丢内容。
    lv_obj_add_flag(sbox, LV_OBJ_FLAG_OVERFLOW_VISIBLE);
    lv_obj_clear_flag(sbox, (lv_obj_flag_t)(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));

    _hero_sent_en = lv_label_create(sbox);
    lv_obj_set_style_text_font(_hero_sent_en, zh_font_lg(), 0);
    lv_obj_set_style_text_color(_hero_sent_en, lv_color_hex(theme::cur().text_dim), 0);
    lv_obj_set_style_text_line_space(_hero_sent_en, 2, 0);
    lv_obj_set_style_text_align(_hero_sent_en, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(_hero_sent_en, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(_hero_sent_en, 352);
    lv_label_set_text(_hero_sent_en, "");

    _hero_sent_cn = lv_label_create(sbox);
    lv_obj_set_style_text_font(_hero_sent_cn, zh_font_lg(), 0);
    lv_obj_set_style_text_color(_hero_sent_cn, lv_color_hex(theme::cur().text_soft), 0);
    lv_obj_set_style_text_line_space(_hero_sent_cn, 2, 0);
    lv_obj_set_style_text_align(_hero_sent_cn, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(_hero_sent_cn, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(_hero_sent_cn, 352);
    lv_label_set_text(_hero_sent_cn, "");

    lv_obj_add_flag(sbox, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(sbox, [](lv_event_t* e) {
        static_cast<AppHome*>(lv_event_get_user_data(e))->_sentenceNext();
    }, LV_EVENT_LONG_PRESSED, this);

    // Thin divider + icon row along the card bottom (light ink on deep green).
    lv_obj_t* div = lv_obj_create(hero);
    // 新股申购 (2026-11-15 起设备直连东财; 2026-10-28 用户要求: 首行"新股申购",
    // 之后每股一行, 最多 3 条; 无申购隐藏)
    _ipo_lbl = lv_label_create(hero);
    lv_obj_set_style_text_font(_ipo_lbl, zh_font_sm(), 0);
    lv_obj_set_style_text_color(_ipo_lbl, lv_color_hex(theme::cur().accent), 0);
    lv_obj_set_style_text_line_space(_ipo_lbl, 4, 0);   // 1.25x 后收紧, 防满额 4 行顶到天气行
    lv_obj_set_style_text_align(_ipo_lbl, LV_TEXT_ALIGN_CENTER, 0);   // 居中 (用户指定)
    lv_label_set_long_mode(_ipo_lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(_ipo_lbl, 312);   // 312*1.25=390: 放大后视觉宽恰好回到卡内 (400-2*5)
    lv_obj_set_style_transform_scale(_ipo_lbl, 320, 0);   // 1.25x 与全主页平齐
    // 基准锁底边中心: 横向保持卡片居中 (默认中心 pivot 放大后横向超宽跑偏, 用户实锤),
    // 纵向向上生长、视觉底边贴回分隔线上方
    lv_obj_set_style_transform_pivot_x(_ipo_lbl, LV_PCT(50), 0);
    lv_obj_set_style_transform_pivot_y(_ipo_lbl, LV_PCT(100), 0);
    // 相对分隔线定位: 最后一条股票行贴在横线上方, 行数变化向上生长 (用户指定).
    // 建屏时屏未加载, 需 update_layout 先算出真实坐标, align_to 才不跑偏.
    lv_obj_update_layout(_ipo_lbl);
    lv_obj_align_to(_ipo_lbl, div, LV_ALIGN_OUT_TOP_MID, 0, -6);
    _hero_div = div;
    lv_label_set_text(_ipo_lbl, "");
    lv_obj_add_flag(_ipo_lbl, LV_OBJ_FLAG_HIDDEN);

    lv_obj_set_pos(div, 32, 512);   // 距底 94 (随卡加高同步)
    lv_obj_set_size(div, 336, 2);
    lv_obj_set_style_bg_color(div, lv_color_hex(theme::cur().press), 0);
    lv_obj_set_style_bg_opa(div, LV_OPA_60, 0);
    lv_obj_set_style_border_width(div, 0, 0);
    lv_obj_set_style_radius(div, 0, 0);
    lv_obj_clear_flag(div, (lv_obj_flag_t)(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));

    lv_obj_t* irow = lv_obj_create(hero);
    lv_obj_set_pos(irow, 24, 536);
    lv_obj_set_size(irow, 352, 44);
    lv_obj_set_style_bg_opa(irow, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(irow, 0, 0);
    lv_obj_set_style_pad_all(irow, 0, 0);
    lv_obj_set_flex_flow(irow, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(irow, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(irow, (lv_obj_flag_t)(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));
    const uint32_t INK = theme::cur().text_hi;  // icon ink (near-white mint) on deep green

    _status_wifi = lv_label_create(irow);
    lv_obj_set_style_text_font(_status_wifi, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(_status_wifi, lv_color_hex(INK), 0);
    lv_label_set_text(_status_wifi, LV_SYMBOL_WIFI);
    make_tappable(_status_wifi, 2);

    // Mail icon — hidden by default. Only shown when
    // AppSettings::email_unread_total > 0 (synced when the mail page is
    // opened; no background polling since 2026-11-23).
    _status_email = lv_label_create(irow);
    lv_obj_set_style_text_font(_status_email, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(_status_email, lv_color_hex(INK), 0);
    lv_label_set_text(_status_email, LV_SYMBOL_ENVELOPE);
    lv_obj_add_flag(_status_email, LV_OBJ_FLAG_HIDDEN);
    make_tappable(_status_email, 5);

    // 收音机后台播放指示 (2026-10-28): 流任务在播时显示, 点按回收音机页。
    // 上拨退出收音机不再停流 —— 主页这个音符图标就是回到它的入口。
    _np_lbl = lv_label_create(irow);
    lv_obj_set_style_text_font(_np_lbl, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(_np_lbl, lv_color_hex(theme::cur().ok), 0);
    lv_label_set_text(_np_lbl, LV_SYMBOL_AUDIO);
    lv_obj_add_flag(_np_lbl, LV_OBJ_FLAG_HIDDEN);
    make_tappable(_np_lbl, 6);

    // 油管后台播放指示 (2026-11-06): ♪YT (音符+YT 两段文本), 闪动, 点按回油管
    _np_yt_lbl = lv_label_create(irow);
    lv_obj_set_style_text_font(_np_yt_lbl, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(_np_yt_lbl, lv_color_hex(theme::cur().ok), 0);
    lv_label_set_text(_np_yt_lbl, LV_SYMBOL_AUDIO);
    lv_obj_add_flag(_np_yt_lbl, LV_OBJ_FLAG_HIDDEN);
    make_tappable(_np_yt_lbl, 7);

    // Quick-settings gear (volume + brightness).
    _status_tools = lv_label_create(irow);
    lv_obj_set_style_text_font(_status_tools, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(_status_tools, lv_color_hex(INK), 0);
    lv_label_set_text(_status_tools, LV_SYMBOL_SETTINGS);
    make_tappable(_status_tools, 3);

    // 电池显示已移除 (2026-11-11, 用户改用市电; 原电池图标点开的电源弹窗
    // 暂无入口, 定时开关机仍走齿轮设置)

#ifdef PLATFORM_BUILD_WEB
    // web 版: WiFi 配置为 Tab5 硬件专属, 隐藏入口 (隐藏对象不占 flex 位)
    lv_obj_add_flag(_status_wifi, LV_OBJ_FLAG_HIDDEN);
#endif

    // ── Right column: video-style info rows + OPi wide card ───────────────
    // All data comes from the hermes service on svc_host:8766 (see
    // _fetch_dashboard). Rows are flat cards with a dim index number; the
    // four card backgrounds step darker from top to bottom (渐变), the OPi
    // card is a 3x2 module grid with threshold-colored bars.
    // 右列滚动容器 (2026-10-27 用户要求: 5 张卡可上下拉动, OPi 沉底靠滚动查看)
    _dash_scroll = lv_obj_create(_scr);
    lv_obj_set_pos(_dash_scroll, 424, 12);
    // 高度恰好容纳 01-04 四卡 (96*3+240+gap36=564), 底部止于 y=604,
    // 不压底部按钮区 (y=616 起); OPi 第 5 卡下拉查看 (2026-10-27 用户指定)
    lv_obj_set_size(_dash_scroll, 844, 608);   // 宽 = 1280-424-12
    lv_obj_set_style_bg_opa(_dash_scroll, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(_dash_scroll, 0, 0);
    lv_obj_set_style_pad_all(_dash_scroll, 0, 0);
    lv_obj_set_style_pad_row(_dash_scroll, 0, 0);
    lv_obj_set_style_pad_column(_dash_scroll, 0, 0);
    lv_obj_set_scroll_dir(_dash_scroll, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(_dash_scroll, LV_SCROLLBAR_MODE_OFF);   // 滚动条不显示
    auto row_card = [&](int y, int h, uint32_t bg, uint32_t border) {
        lv_obj_t* card = lv_obj_create(_dash_scroll);
        lv_obj_set_pos(card, 0, y);
        lv_obj_set_size(card, 844, h);
        lv_obj_set_style_bg_color(card, lv_color_hex(bg), 0);
        lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(card, 1, 0);
        lv_obj_set_style_border_color(card, lv_color_hex(border), 0);
        lv_obj_set_style_border_opa(card, LV_OPA_70, 0);
        lv_obj_set_style_radius(card, 18, 0);
        lv_obj_set_style_shadow_width(card, 0, 0);
        lv_obj_set_style_pad_all(card, 0, 0);
        lv_obj_clear_flag(card, (lv_obj_flag_t)(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));
        return card;
    };
    auto mk_lbl = [&](lv_obj_t* parent, const lv_font_t* f, uint32_t color,
                      const char* txt, lv_align_t a, int x, int y) {
        lv_obj_t* l = lv_label_create(parent);
        lv_obj_set_style_text_font(l, f, 0);
        lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
        lv_label_set_text(l, txt);
        lv_obj_align(l, a, x, y);
        return l;
    };
    // 卡片文字统一放大 1.25x (2026-10-28 用户指定: 与 DeepSeek 数值同尺寸)。
    // LVGL 默认 pivot=对象中心; 左上角锚定的标签必须锁 pivot, 否则放大后跑位。
    auto big = [](lv_obj_t* l) { lv_obj_set_style_transform_scale(l, 320, 0); };
    auto big_tl = [](lv_obj_t* l) {   // 顶格标签: 基准左上角, 向右下长
        lv_obj_set_style_transform_scale(l, 320, 0);
        lv_obj_set_style_transform_pivot_x(l, 0, 0);
        lv_obj_set_style_transform_pivot_y(l, 0, 0);
    };
    auto big_left = [](lv_obj_t* l) {   // LEFT_MID 名称: 只锁左缘, 垂直居中不变
        lv_obj_set_style_transform_scale(l, 320, 0);
        lv_obj_set_style_transform_pivot_x(l, 0, 0);
    };
    auto big_right = [](lv_obj_t* l) {   // 右对齐标签: 锁右缘向左长 (右缘永不越界)
        lv_obj_set_style_transform_scale(l, 320, 0);
        lv_obj_set_style_transform_pivot_x(l, LV_PCT(100), 0);
    };
    {   // 01 GLM 用量 / 02 DeepSeek 余额 / 03 提醒 / 日程
        // 卡底从上到下逐级加深（渐变），边框同步走
        const uint32_t IDX  = theme::cur().text_dim;   // dim green index
        const uint32_t NAME = theme::cur().text_soft;   // soft text
        const uint32_t VAL  = theme::cur().text_hi;   // bright value
        lv_obj_t* c = row_card(0, 143, theme::cur().card[0], theme::cur().border);
        mk_lbl(c, zh_font_lg(), NAME, "GLM 用量", LV_ALIGN_LEFT_MID, 26, 0);
        // 左右分区: 左=GLM (5H/7D 剩余% + 重置时间), 右=DeepSeek 余额 (小标+数值)。
        // 全卡 1.25x 后数据列 x280 会顶到右栏, 左移 x200 腾位 (名称放大后到 ~178)。
        _dash_glm  = mk_lbl(c, zh_font_lg(), VAL, "--", LV_ALIGN_TOP_LEFT, 200, 28);
        _dash_glm2 = mk_lbl(c, zh_font_lg(), theme::cur().text_dim, "", LV_ALIGN_TOP_LEFT, 200, 72);
        mk_lbl(c, zh_font_lg(), NAME, "DeepSeek 余额",
               LV_ALIGN_TOP_RIGHT, -28, 28);
        _dash_ds = mk_lbl(c, zh_font_lg(), VAL, "--", LV_ALIGN_TOP_RIGHT, -28, 70);

        c = row_card(155, 143, theme::cur().card[2], theme::cur().border);
        mk_lbl(c, zh_font_lg(), NAME, "提醒 / 日程", LV_ALIGN_LEFT_MID, 26, 0);
        // 内容居中 (2026-10-28 用户: 太靠右); 放大后中心 pivot 保持居中不跑位
        _dash_ag1 = mk_lbl(c, zh_font_lg(), VAL, "--", LV_ALIGN_TOP_MID, 0, 26);
        lv_obj_set_width(_dash_ag1, 844 - 200);
        lv_label_set_long_mode(_dash_ag1, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_align(_dash_ag1, LV_TEXT_ALIGN_CENTER, 0);
        _dash_ag2 = mk_lbl(c, zh_font_lg(), theme::cur().text_dim, "", LV_ALIGN_TOP_MID, 0, 74);
        lv_obj_set_width(_dash_ag2, 844 - 200);
        lv_label_set_long_mode(_dash_ag2, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_align(_dash_ag2, LV_TEXT_ALIGN_CENTER, 0);
        // 点卡直达日程 app (installer 注入; web 未注入则无操作, 2026-12-01)
        lv_obj_add_flag(c, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(c, [](lv_event_t* e) {
            auto* self = static_cast<AppHome*>(lv_event_get_user_data(e));
            if (self->_open_sched_cb) self->_open_sched_cb();
        }, LV_EVENT_CLICKED, this);
    }
    {   // 04 AI 新闻轮播宽卡 (hermes /news/ai; 每日一句已移 hero 主卡, 2026-10-30)
        // 短按/每 10s 自动推进下一条; 长按 500ms 开当前条目详情弹窗 (car-dash
        // 同款, 2026-11-04); 30 分钟节流拉取
        // 加高 110→140 容纳 1.25x 文字; OPi 卡相应 240→212, 右列仍填满 608
        // 2026-10-30 内容改水平居中: cross=CENTER + 中心 pivot + text CENTER
        // (换行宽 636→560: 视觉 700 恰在卡内容区 708 内, 放大不越界)
        lv_obj_t* card = row_card(310, 143, theme::cur().card[3], theme::cur().border);
        // 垂直均匀分布: 标题/副行随行数变化间距恒定
        lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(card, LV_FLEX_ALIGN_SPACE_EVENLY,
                              LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_left(card, 24, 0);
        lv_obj_set_style_pad_right(card, 24, 0);
        lv_obj_set_style_pad_top(card, 8, 0);
        lv_obj_set_style_pad_bottom(card, 8, 0);
        _dash_sent_en = lv_label_create(card);
        lv_label_set_text(_dash_sent_en, "--");
        // 2026-10-31: 字号 sm→md (24×1.25=30px 视觉, 与 hero 每日一句同大);
        // 底部「AI 新闻 · 日期」副行按用户要求移除, 单标签 SPACE_EVENLY 居中
        lv_obj_set_style_text_font(_dash_sent_en, zh_font_lg(), 0);
        lv_obj_set_style_transform_pivot_x(_dash_sent_en, LV_PCT(50), 0);
        lv_obj_set_style_transform_pivot_y(_dash_sent_en, LV_PCT(50), 0);
        lv_obj_set_style_text_align(_dash_sent_en, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_color(_dash_sent_en, lv_color_hex(theme::cur().text_hi), 0);
        lv_obj_set_style_text_line_space(_dash_sent_en, 10, 0);
        lv_label_set_long_mode(_dash_sent_en, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(_dash_sent_en, 560);
        // 短按: outline 闪一下推进下一条 (原长按行为); 长按 500ms (与股票卡片
        // 同款全局 indev 设置): 开当前条目详情弹窗。SHORT_CLICKED 只在未长按的
        // 抬起时发送 (lv_indev.c: long_pr_sent==0 才发), 与长按天然互斥
        lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
        _news_card = card;
        // 右上角两枚页码圆点 (2027-01-01 新闻卡两页: 0=RSS 1=东财 7x24, oneapp 同款):
        // IGNORE_LAYOUT 让 flex 列布局不排它们, 位置自定; 不可点击 → 触摸落到卡上
        for (auto& dot : _news_dots) {
            dot = lv_obj_create(card);
            lv_obj_remove_style_all(dot);
            lv_obj_set_size(dot, 8, 8);
            lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
            lv_obj_add_flag(dot, LV_OBJ_FLAG_IGNORE_LAYOUT);
            lv_obj_clear_flag(dot, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_clear_flag(dot, LV_OBJ_FLAG_SCROLLABLE);
        }
        lv_obj_align(_news_dots[0], LV_ALIGN_TOP_RIGHT, -22, 8);
        lv_obj_align(_news_dots[1], LV_ALIGN_TOP_RIGHT, -10, 8);
        _newsApplyDots();
        // 左右拨动切页 —— 位移判定 (PRESSED 记起点 / RELEASED 算位移), 不用 LV_EVENT_GESTURE:
        // ① indev_gesture 遇 scroll_obj 直接返回: 卡在竖滚容器里, 手指稍带竖向分量 (>scroll_limit 10px)
        //   容器就 claim 了按压, GESTURE 永远不发 (2027-01-01 首版实锤「左右拨动无效」);
        // ② gesture_sum 在速度低于 gesture_min_velocity 时清零, 慢拨也累积不到 50px 阈值。
        // RELEASED 在滚动 claim 后仍会发给 act_obj (lv_indev_proc_release), 稳。横向为主
        // (|dx|≥60 且 ≥2|dy|) 才切, 斜拨/竖滚不误切; SHORT_CLICKED 只在未被 claim 时发,
        // 发了就被 _news_swiped 吞掉 (RELEASED 先于 SHORT_CLICKED)。
        lv_obj_add_event_cb(card, [](lv_event_t* e) {
            auto* self = static_cast<AppHome*>(lv_event_get_user_data(e));
            lv_point_t p;
            lv_indev_t* indev = lv_indev_active();
            if (indev) { lv_indev_get_point(indev, &p); self->_news_press_x = p.x; self->_news_press_y = p.y; }
            self->_news_swiped = false;   // 新手势重置
        }, LV_EVENT_PRESSED, this);
        lv_obj_add_event_cb(card, [](lv_event_t* e) {
            auto* self = static_cast<AppHome*>(lv_event_get_user_data(e));
            lv_point_t p;
            lv_indev_t* indev = lv_indev_active();
            if (!indev || self->_modal) return;   // 长按已开弹窗 → 不切
            lv_indev_get_point(indev, &p);
            const int dx = p.x - self->_news_press_x, dy = p.y - self->_news_press_y;
            if (LV_ABS(dx) < 60 || LV_ABS(dx) < LV_ABS(dy) * 2) return;
            self->_news_swiped = true;
            self->_newsPageSet(1 - self->_news_page);
        }, LV_EVENT_RELEASED, this);
        lv_obj_add_event_cb(card, [](lv_event_t* e) {
            auto* self = static_cast<AppHome*>(lv_event_get_user_data(e));
            if (self->_news_swiped) { self->_news_swiped = false; return; }   // 拨动的收尾 click
            self->_carouselNext(lv_event_get_current_target_obj(e));
        }, LV_EVENT_SHORT_CLICKED, this);
        lv_obj_add_event_cb(card, [](lv_event_t* e) {
            static_cast<AppHome*>(lv_event_get_user_data(e))->_openNewsDialog();
        }, LV_EVENT_LONG_PRESSED, this);
    }
    {   // 05 OrangePi 宽卡 (2026-12-15 用户指定: 与新闻卡同高 143, 负载/磁盘
        // 不再显示): header 行 = OPi · IP · 温度(阈值变色) · 运行时长, 模块行
        // 3 格 = CPU/内存/交换 (阈值变色条, 原版三列宽格几何防值压标签);
        // 健康卡移除后自 y=620 补位到 465
        lv_obj_t* card = row_card(465, 143, theme::cur().card[3], theme::cur().border);

        _opi_dot = lv_obj_create(card);
        lv_obj_set_size(_opi_dot, 12, 12);
        lv_obj_set_pos(_opi_dot, 24, 22);
        lv_obj_set_style_radius(_opi_dot, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(_opi_dot, lv_color_hex(theme::cur().ok), 0);
        lv_obj_set_style_bg_opa(_opi_dot, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(_opi_dot, 0, 0);
        lv_obj_set_style_shadow_color(_opi_dot, lv_color_hex(theme::cur().ok), 0);
        lv_obj_set_style_shadow_width(_opi_dot, 8, 0);
        lv_obj_clear_flag(_opi_dot, (lv_obj_flag_t)(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));

        mk_lbl(card, zh_font_md(), theme::cur().text_hi, "OPi", LV_ALIGN_TOP_LEFT, 46, 14);
        _opi_ip     = mk_lbl(card, zh_font_md(), theme::cur().text_dim, "--", LV_ALIGN_TOP_LEFT, 128, 14);
        _opi_uptime = mk_lbl(card, zh_font_md(), theme::cur().text_dim, "--", LV_ALIGN_TOP_RIGHT, -24, 14);
        // 温度挂 header 行 IP 右侧 (2026-12-15 用户指定; 风扇已去).
        // 颜色与 IP 一致用 text_dim (2026-12-15 用户指定, 不再按温度阈值变色)
        // IP 预留 128..380 (LAN 地址 ≤15 字符), 温度固定 x=400 不与 IP 相接
        _opi_temp = lv_label_create(card);
        lv_obj_set_style_text_font(_opi_temp, zh_font_md(), 0);
        lv_obj_set_style_text_color(_opi_temp, lv_color_hex(theme::cur().text_dim), 0);
        lv_label_set_text(_opi_temp, "--℃");
        lv_obj_set_pos(_opi_temp, 400, 14);

        static const char* const MOD_LABELS[3] = {"CPU", "内存", "交换"};
        static const int CELL_X[3] = {24, 312, 600};   // 844 卡内三列 (68 间隙)
        static const int CELL_W    = 220;              // 值右对齐, 内存长值不压标签
        auto mod_at = [&](int i) -> OpiModule& {
            OpiModule& m = _opi_mod[i];
            const int x = CELL_X[i], y = 66;
            lv_obj_t* lbl = lv_label_create(card);
            lv_obj_set_style_text_font(lbl, zh_font_md(), 0);
            lv_obj_set_style_text_color(lbl, lv_color_hex(theme::cur().text_dim), 0);
            lv_label_set_text(lbl, MOD_LABELS[i]);
            lv_obj_set_pos(lbl, x, y + 2);
            m.val = lv_label_create(card);
            lv_obj_set_style_text_font(m.val, zh_font_md(), 0);
            lv_obj_set_style_text_color(m.val, lv_color_hex(theme::cur().text_hi), 0);
            lv_label_set_text(m.val, "--");
            lv_obj_set_pos(m.val, x, y + 2);
            lv_obj_set_width(m.val, CELL_W);
            lv_obj_set_style_text_align(m.val, LV_TEXT_ALIGN_RIGHT, 0);
            m.bar = lv_bar_create(card);
            lv_obj_set_size(m.bar, CELL_W, 10);
            lv_obj_set_pos(m.bar, x, y + 44);
            lv_bar_set_range(m.bar, 0, 100);
            lv_obj_set_style_bg_color(m.bar, lv_color_hex(theme::cur().track), 0);
            lv_obj_set_style_bg_opa(m.bar, LV_OPA_COVER, 0);
            lv_obj_set_style_radius(m.bar, 5, 0);
            lv_obj_set_style_radius(m.bar, 5, LV_PART_INDICATOR);
            lv_obj_set_style_bg_color(m.bar, lv_color_hex(theme::cur().ok), LV_PART_INDICATOR);
            lv_obj_set_style_bg_opa(m.bar, LV_OPA_COVER, LV_PART_INDICATOR);
            return m;
        };
        for (int i = 0; i < 3; i++) mod_at(i);
    }
    _last_dash_ms = 0;  // force first fetch on next onRunning tick
    _last_status_ms = 0;

    lv_screen_load(_scr);

    // 调试钩子: TAB5_QS=1 启动直开设置弹窗, TAB5_QS_TAB 选起始 Tab (桌面 UI 冒烟)
    if (atoi(getenv("TAB5_QS") ? getenv("TAB5_QS") : "0") == 1) {
        _qs_tab = atoi(getenv("TAB5_QS_TAB") ? getenv("TAB5_QS_TAB") : "0");
        _openQuickSettings();
    }
}

void AppHome::onRunning()
{
    // restoreScreen() is called via callback before a child app closes.
    // Here we just refresh the hero card (clock / weather) + icon row.
    if (!_status_time) return;

    uint32_t now = GetHAL()->millis();
    if (_last_status_ms != 0 && now - _last_status_ms < 1000) return;
    _last_status_ms = now;

    // 轮播: AI 新闻每 10s 推进 (长按卡=手动下一条); 首次立即应用;
    // 新闻数据常晚于首帧到达 (worker 串行拉 6 个端点) → 卡还挂着 "--" 时
    // 数据一到就上屏, 不空等第一个 10s
    int cur_n = 0;   // 当前页条目数 (页 0=RSS 轮播 / 页 1=东财 7x24)
    {
        std::lock_guard<std::mutex> lk(_dash_mutex);
        cur_n = _news_page ? (int)_em_items.size() : (int)_carousel.size();
    }
    if (_car_ms == 0) {
        _car_ms = now;
        _applyCarousel();
    } else if (now - _car_ms >= 10000 && cur_n > 1) {
        _carouselNext(nullptr);
    } else if (cur_n && _dash_sent_en
               && lv_label_get_text(_dash_sent_en)[0] == '-') {
        _applyCarousel();
    }
    if (_news_page && _em_dirty.exchange(false)) _applyCarousel();   // 东财数据到达 → 立即上屏

    // Clock
    time_t t = time(nullptr);
    struct tm lt = {};
    localtime_r(&t, &lt);
    char buf[8];
    snprintf(buf, sizeof(buf), "%02d:%02d", lt.tm_hour, lt.tm_min);
    lv_label_set_text(_status_time, buf);

    // Date + lunar, e.g. "10月25日 周日" / "农历九月十六" — two lines on the
    // hero card now that the top status bar is gone.
    static const char* const wd[] = {"日", "一", "二", "三", "四", "五", "六"};
    char dbuf[48];
    snprintf(dbuf, sizeof(dbuf), "%d月%d日 周%s", lt.tm_mon + 1, lt.tm_mday, wd[lt.tm_wday]);
    lv_label_set_text(_status_date, dbuf);
    char lbuf[24];
    if (lunar::format_lunar_date(lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday, lbuf, sizeof(lbuf))) {
        char l2[32];
        snprintf(l2, sizeof(l2), "农历%s", lbuf);
        lv_label_set_text(_status_lunar, l2);
    }

    // WiFi (light ink on the deep-green hero card; warm red when offline)
    bool wifi = GetHAL()->isWifiConnected();
    lv_obj_set_style_text_color(_status_wifi, lv_color_hex(wifi ? theme::cur().text_hi : theme::cur().danger), 0);

    // Weather — refetch every 15 min; copy the latest cached text each tick.
    if (_last_weather_ms == 0 || now - _last_weather_ms > 15 * 60 * 1000) {
        _last_weather_ms = now;
        _fetch_weather();
    }
    {
        std::lock_guard<std::mutex> lk(_weather_mutex);
        if (!_weather_temp.empty()) lv_label_set_text(_status_wtemp, _weather_temp.c_str());
        if (!_weather_cond.empty()) lv_label_set_text(_status_wcond, _weather_cond.c_str());
        // 状况图标: 缓存键变了才换图 (同图每秒 tick 零开销)。已显示的键记在对象
        // user_data (id+1, 0 = 未挂): rebuild 重建对象后自动重挂, 不用另清状态
        if (_status_wicon && _weather_icon >= 0) {
            int shown = (int)(intptr_t)lv_obj_get_user_data(_status_wicon) - 1;
            if (shown != _weather_icon) {
                auto id = (wx_icon::Id)_weather_icon;
                lv_image_set_src(_status_wicon, wx_icon::image(id));
                lv_obj_set_user_data(_status_wicon, (void*)(intptr_t)(_weather_icon + 1));
                lv_obj_clear_flag(_status_wicon, LV_OBJ_FLAG_HIDDEN);
                mclog::tagInfo(_tag, "weather {} {} icon={}", _weather_temp, _weather_cond,
                               wx_icon::name(id));
            }
        }
    }

    // Weather-detail popup: worker finished → 原地换文字 (卡片固定 840x580,
    // 2026-10-29 用户要求不再自适应缩放)。
    if (_wx_body && _wx_ready.exchange(false)) {
        std::lock_guard<std::mutex> lk(_weather_mutex);
        if (_wx_text != _wx_shown) {
            lv_label_set_text(_wx_body, _wx_text.c_str());
            _wx_shown = _wx_text;
        }
    }

    // Email — no polling since 2026-11-23 (原 120s fetchEmail 定时拉取已按
    // 用户指示整体删除): 角标只在打开邮件页时按需刷新, 这里只读静态缓存值
    // 决定信封图标显隐/闪烁, 不发起任何网络请求。
    // Reflect current unread count in the status-bar mail icon: hidden when 0,
    // visible (and turns red for high count) when there's mail to read.
    // 邮件图标闪烁相位: 每 500ms 翻转 (1 秒一次完整闪动)
    if (now - _last_blink_ms >= 500) {
        _last_blink_ms = now;
        _mail_blink_on = !_mail_blink_on;
    }
    if (_status_email) {
        int unread = AppSettings::email_unread_total.load();
        bool should_show = (unread > 0);
        bool is_shown = !lv_obj_has_flag(_status_email, LV_OBJ_FLAG_HIDDEN);
        if (should_show != is_shown) {
            if (should_show) lv_obj_clear_flag(_status_email, LV_OBJ_FLAG_HIDDEN);
            else             lv_obj_add_flag(_status_email, LV_OBJ_FLAG_HIDDEN);
        }
        if (should_show) {
            // Light ink on deep green: amber when there's a lot to read.
            uint32_t c = unread >= 10 ? theme::cur().warn : theme::cur().text_hi;
            lv_obj_set_style_text_color(_status_email, lv_color_hex(c), 0);
            // 1 秒闪动一次 (onRunning 每 500ms 翻转透明度; 2026-10-28 用户要求)
            lv_obj_set_style_opa(_status_email,
                                 _mail_blink_on ? LV_OPA_COVER : LV_OPA_30, 0);
        } else {
            lv_obj_set_style_opa(_status_email, LV_OPA_COVER, 0);
        }
    }

    // 收音机后台播放指示: 流任务在播 → 显示音符图标(点按回收音机页)
    if (_np_lbl) {
        bool playing = _np_getter && !_np_getter().empty();
        bool is_shown = !lv_obj_has_flag(_np_lbl, LV_OBJ_FLAG_HIDDEN);
        if (playing != is_shown) {
            if (playing) lv_obj_clear_flag(_np_lbl, LV_OBJ_FLAG_HIDDEN);
            else         lv_obj_add_flag(_np_lbl, LV_OBJ_FLAG_HIDDEN);
        }
    }

    // 油管后台播放指示 (2026-11-06): 在播 → ♪YT 显示并 1s 闪动 (邮件图标同相位),
    // 点按直达油管播放页 (onOpen 的后台恢复逻辑负责重建页面)
    if (_np_yt_lbl) {
        bool playing = _yt_np_getter && !_yt_np_getter().empty();
        bool is_shown = !lv_obj_has_flag(_np_yt_lbl, LV_OBJ_FLAG_HIDDEN);
        if (playing != is_shown) {
            if (playing) lv_obj_clear_flag(_np_yt_lbl, LV_OBJ_FLAG_HIDDEN);
            else         lv_obj_add_flag(_np_yt_lbl, LV_OBJ_FLAG_HIDDEN);
        }
        if (playing)
            lv_obj_set_style_opa(_np_yt_lbl,
                                 _mail_blink_on ? LV_OPA_COVER : LV_OPA_30, 0);
        else
            lv_obj_set_style_opa(_np_yt_lbl, LV_OPA_COVER, 0);
    }

    // Dashboard cards — poll hermes every 60s. All four endpoints are
    // server-side caches (ms-fast), the worker does the HTTP off the UI loop.
    // 前台门 (2026-12-28): 主页不可见 (屏保/熄屏/别的 app 在前台) 时不拉。
    // 此前 Mooncake 对所有 app 每轮都调 onRunning, 这组轮询熄屏期间也每 60s
    // 照跑 (其中日程是 oneapp HTTPS, 每次一个完整 TLS 握手)。
    bool home_visible = _poll_hold.load() == 0 && _scr && lv_screen_active() == _scr;
    if (home_visible && (_last_dash_ms == 0 || now - _last_dash_ms > 60 * 1000)) {
        _last_dash_ms = now;
        _fetch_dashboard();
        _fetchEm();   // 东财 7x24 (新闻卡页 1) 随 60s 仪表轮询续缓存 (内部 90s TTL)
    }
    {
        std::lock_guard<std::mutex> lk(_dash_mutex);
        if (_dash_glm) lv_label_set_text(_dash_glm, _dash_glm_txt.c_str());
        if (_dash_glm2) lv_label_set_text(_dash_glm2, _dash_glm2_txt.c_str());
        if (_ipo_lbl && _ipo_txt.compare(lv_label_get_text(_ipo_lbl)) != 0) {
            lv_label_set_text(_ipo_lbl, _ipo_txt.c_str());
            if (_ipo_txt.empty()) lv_obj_add_flag(_ipo_lbl, LV_OBJ_FLAG_HIDDEN);
            else lv_obj_clear_flag(_ipo_lbl, LV_OBJ_FLAG_HIDDEN);
            // 行数变化后重新贴回分隔线上方 (UI 线程; worker 里做会栈溢出崩溃)
            lv_obj_update_layout(_ipo_lbl);
            lv_obj_align_to(_ipo_lbl, _hero_div, LV_ALIGN_OUT_TOP_MID, 0, -6);
            _layoutHeroSentence();   // 新股块占了下方空间 → 每日一句重新落位
        }
        if (_dash_sent_en && !_dash_sent_en_txt.empty()
            && _dash_sent_en_txt.compare(lv_label_get_text(_dash_sent_en)) != 0)
            lv_label_set_text(_dash_sent_en, _dash_sent_en_txt.c_str());
        // 长句自动降档 lg(30px)→md(24px): 按 352 宽估算行数 (en ~21 字符/
        // 行, cn ~12 字/行), 估算 ≥5 行 (150px 盒只装得下 4 行) 即降档;
        // 极端句由 OVERFLOW_VISIBLE 溢出到空余区兜底, 不截内容 (2026-11-03)
        {
            const int en_lines = ((int)_hero_sent_en_txt.size() + 20) / 21;
            const int cn_lines = ((int)(_hero_sent_cn_txt.size() / 3) + 11) / 12;
            const bool long_sent = en_lines + cn_lines > 4;
            const lv_font_t* want = long_sent ? zh_font_md() : zh_font_lg();
            if (_hero_sent_en && lv_obj_get_style_text_font(_hero_sent_en, 0) != want)
                lv_obj_set_style_text_font(_hero_sent_en, want, 0);
            if (_hero_sent_cn && lv_obj_get_style_text_font(_hero_sent_cn, 0) != want)
                lv_obj_set_style_text_font(_hero_sent_cn, want, 0);
        }
        bool sent_changed = false;
        if (_hero_sent_en && _hero_sent_en_txt.compare(lv_label_get_text(_hero_sent_en)) != 0) {
            lv_label_set_text(_hero_sent_en, _hero_sent_en_txt.c_str());
            sent_changed = true;
        }
        if (_hero_sent_cn && _hero_sent_cn_txt.compare(lv_label_get_text(_hero_sent_cn)) != 0) {
            lv_label_set_text(_hero_sent_cn, _hero_sent_cn_txt.c_str());
            sent_changed = true;
        }
        if (sent_changed) _layoutHeroSentence();
        if (_dash_ds)  lv_label_set_text(_dash_ds,  _dash_ds_txt.c_str());
        if (_dash_ag1) lv_label_set_text(_dash_ag1, _dash_ag1_txt.c_str());
        if (_dash_ag2) lv_label_set_text(_dash_ag2, _dash_ag2_txt.c_str());

        if (_opi_mod[0].val) _updateOpiWidgets();
    }
}

// ── 天气直连 (2026-11-15 去 OrangePi 化, oneapp 同款方案) ────────────────────
// 原: Pi 上 HA 的 weather.he_feng_tian_qi_heweather 实体 (REST + token, 主页
// 卡 + 详情弹窗各一次请求)。现: 设备直连 Open-Meteo 免 key API, IP 归属地
// 定位 (ip-api → ip.sb → 深圳/上次定位兜底), 单请求覆盖卡片+弹窗全部字段。
namespace {

struct WxLoc {
    double lat = 0, lon = 0;
    std::string city;
    bool ok = false;
};

WxLoc s_wx_loc{open_meteo::HOME_LAT, open_meteo::HOME_LON, open_meteo::HOME_CITY, false};
uint32_t s_wx_loc_tick = 0;   // 定位缓存 (30min TTL; lv_tick, worker 只读改)

// IP 归属地定位: NVS 上次成功值 (跨重启持久) → ip-api → ip.sb → 深圳/上次值。
// 只在 worker 线程调用 (_fetch_weather 15min 一轮, 不会并发)。
WxLoc wxLocate()
{
    if (s_wx_loc_tick != 0 && lv_tick_elaps(s_wx_loc_tick) < 30 * 60 * 1000)
        return s_wx_loc;
    // NVS 上次成功定位 (比默认深圳准; 断网时的兜底)
    WxLoc fallback{open_meteo::HOME_LAT, open_meteo::HOME_LON, open_meteo::HOME_CITY, false};
    {
        std::string lat = GetHAL()->getConfig("wx_lat", "");
        std::string lon = GetHAL()->getConfig("wx_lon", "");
        std::string city = GetHAL()->getConfig("wx_city", "");
        if (!lat.empty() && !lon.empty() && !city.empty())
            fallback = WxLoc{std::atof(lat.c_str()), std::atof(lon.c_str()), city, true};
    }
    auto try_parse = [](const std::string& body, bool sb) -> WxLoc {
        try {
            auto j = PsramJson::parse(body);
            if (!sb && j.value("status", std::string()) != "success")
                return WxLoc{};
            WxLoc l;
            l.lat = sb ? j.value("latitude", 0.0) : j.value("lat", 0.0);
            l.lon = sb ? j.value("longitude", 0.0) : j.value("lon", 0.0);
            l.city = j.value("city", std::string());
            l.ok = (l.lat != 0 || l.lon != 0);
            if (l.city.empty()) l.city = "定位";
            return l;
        } catch (...) {
            return WxLoc{};
        }
    };
    WxLoc loc;
    auto r1 = GetHAL()->httpGet(open_meteo::LOCATE_URL_1);   // ① ip-api (http 中文)
    if (r1.ok) loc = try_parse(r1.body, false);
    if (!loc.ok) {                                           // ② ip.sb (https)
        auto r2 = GetHAL()->httpGet(open_meteo::LOCATE_URL_2);
        if (r2.ok) loc = try_parse(r2.body, true);
    }
    if (loc.ok) {
        s_wx_loc = loc;
        s_wx_loc_tick = lv_tick_get();
        // 持久化上次成功定位 (值不变不写 — 防 NVS 磨损; hal_camera setConfig
        // 自 worker 线程调用是既有先例)
        auto setnx = [](const char* k, const std::string& v) {
            if (GetHAL()->getConfig(k, "") != v) GetHAL()->setConfig(k, v);
        };
        setnx("wx_lat", open_meteo::coordStr(loc.lat));
        setnx("wx_lon", open_meteo::coordStr(loc.lon));
        setnx("wx_city", loc.city);
        return loc;
    }
    return fallback;   // 两个源都挂: NVS 上次值 / 深圳 (下次 15min 轮询重试)
}

}  // namespace

void AppHome::_fetch_weather()
{
    // 直连 Open-Meteo (oneapp 同款): 定位 → 单请求 当前实况+6 天预报。
    // worker 只写字符串缓存 — 不碰 LVGL; onRunning 拷给卡片标签, 弹窗走
    // _wx_ready 原地换文字。失败保留旧数据 (15min 后自动重试)。
    GetHAL()->tryRunDetached([this]() {
        WxLoc loc = wxLocate();
        if (!loc.ok) return;
        auto resp = GetHAL()->httpGet(open_meteo::forecastUrl(loc.lat, loc.lon));
        if (!resp.ok) return;
        try {
            auto j = PsramJson::parse(resp.body);
            auto cur = j["current"];
            double t   = cur.value("temperature_2m", 0.0);
            int code   = cur.value("weather_code", -1);
            double rh  = cur.value("relative_humidity_2m", 0.0);
            double dp  = cur.value("dew_point_2m", 0.0);
            double cc  = cur.value("cloud_cover", 0.0);
            double pr  = cur.value("pressure_msl", 0.0);
            double ws  = cur.value("wind_speed_10m", 0.0);
            int wd     = cur.value("wind_direction_10m", 0);
            std::string cond = open_meteo::codeZh(code);
            if (cond.empty()) cond = "—";
            std::string temp =
                std::to_string((int)(t + (t >= 0 ? 0.5 : -0.5))) + "°C";

            // 紫外线在 daily.uv_index_max (今日值) — 先取, 详情实况行要用
            auto daily = j["daily"];
            double uv = -1;
            if (daily.contains("uv_index_max") && daily["uv_index_max"].is_array() &&
                daily["uv_index_max"].size() > 0 &&
                daily["uv_index_max"][0].is_number())
                uv = daily["uv_index_max"][0].get<double>();

            // 详情文本 (版式与旧 HA 版一致; 首行带 IP 归属城市)
            char line[160];
            char uvb[16];
            snprintf(uvb, sizeof(uvb), "%.1f", uv);   // 旧版 %.1f 形态 ("3.2")
            std::string out = (loc.city.empty() ? "" : loc.city + "  ") +
                              cond + "   " + temp + "\n";
            snprintf(line, sizeof(line), "湿度 %d%%   露点 %d°C   紫外线 %s\n",
                     (int)(rh + 0.5), (int)(dp + 0.5), uv >= 0 ? uvb : "--");
            out += line;
            snprintf(line, sizeof(line), "云量 %d%%   风 %s%dkm/h   气压 %dhPa\n",
                     (int)(cc + 0.5), open_meteo::dirZh(wd).c_str(),
                     (int)(ws + 0.5), (int)(pr + 0.5));
            out += line;

            // 未来几天 (两天一行, 同旧版版式)
            if (daily.contains("time") && daily["time"].is_array() &&
                daily.contains("temperature_2m_max")) {
                out += "未来几天\n";
                auto& times = daily["time"];
                auto& codes = daily["weather_code"];
                auto& his   = daily["temperature_2m_max"];
                auto& los   = daily["temperature_2m_min"];
                int n = 0;
                for (size_t i = 0; i < times.size() && n < 6; i++, n++) {
                    std::string dt = times[i].is_string()
                                         ? times[i].get<std::string>() : "";
                    std::string md = dt.size() >= 10
                                         ? dt.substr(5, 2) + "/" + dt.substr(8, 2) : dt;
                    std::string c = codes.size() > i
                                         ? open_meteo::codeZh(codes[i].get<int>()) : "";
                    if (c.empty()) c = "—";
                    double hi = his.size() > i ? his[i].get<double>() : 0;
                    double lo = los.size() > i ? los[i].get<double>() : 0;
                    snprintf(line, sizeof(line), "%s %s %d~%d°", md.c_str(),
                             c.c_str(), (int)(lo + 0.5), (int)(hi + 0.5));
                    out += line;
                    out += (n % 2 == 1) ? "\n" : "    ";
                }
                if (n % 2 == 1) out += "\n";
            }

            std::lock_guard<std::mutex> lk(_weather_mutex);
            _weather_temp = temp;
            _weather_cond = cond;
            _weather_icon = (int)wx_icon::fromWmo(code, cur.value("is_day", 1) != 0);
            _wx_text = out;
        } catch (...) {}
        _wx_ready.store(true);
    });
}

// 每日一句卡点击: outline 闪 160ms + offset+1 异步拉下一句 (worker 只写
// 文本缓存, onRunning 应用 — 与 _fetch_dashboard 同模式)
void AppHome::_applyCarousel()
{
    // 写数据源(_dash_sent_*_txt)而非直接写 label —— onRunning 每秒的
    // 同步块会把 label 拉回数据源, 只写 label 会在 1s 内被打回原条目
    // (2026-10-29 "轮播不切/长按松手弹回"真因)
    std::lock_guard<std::mutex> lk(_dash_mutex);
    if (_news_page) {   // 页 1: 东财 7x24 (前缀即页名, 与页 0「【分类】标题」同款读法)
        if (_em_items.empty()) {
            _dash_sent_en_txt = _em_tried ? "【东方财富 7x24】快讯暂不可用" : "【东方财富 7x24】快讯加载中…";
            return;
        }
        if (_em_idx >= (int)_em_items.size()) _em_idx = 0;
        _dash_sent_en_txt = std::string("【") + news_em::CAT + "】" + _em_items[_em_idx].title;
        return;
    }
    if (_carousel.empty()) return;
    if (_car_idx >= (int)_carousel.size()) _car_idx = 0;
    const CarItem& it = _carousel[_car_idx];
    _dash_sent_en_txt = "【" + it.cat + "】" + it.title;   // 日期副行已移除 (2026-10-31)
}

void AppHome::_newsApplyDots()
{
    const theme::Palette& th = theme::cur();
    for (int i = 0; i < 2; i++) {
        if (!_news_dots[i]) continue;
        lv_obj_set_style_bg_color(_news_dots[i], lv_color_hex(i == _news_page ? th.accent : th.border), 0);
    }
}

void AppHome::_newsPageSet(int page)
{
    if (page == _news_page) return;
    _news_page = page;
    _car_ms = GetHAL()->millis();   // 新页从满 10s 起算
    _newsApplyDots();
    _applyCarousel();
    if (page && _em_items.empty()) _fetchEm();   // 首次拨到东财页还没数据 → 立即拉 (内部有 TTL 去重)
}

// 东财 7x24 拉取 (worker 只写 _em_items/_em_date + 置 _em_dirty, onRunning 应用 —
// 与 _fetch_dashboard 同模式)。在途去重; news_em::items() 自带 90s TTL 与失败退避。
void AppHome::_fetchEm()
{
    static std::atomic<bool> s_busy{false};
    if (s_busy.exchange(true)) return;
    GetHAL()->tryRunDetached([this]() {
        auto v = news_em::items();
        {
            std::lock_guard<std::mutex> lk(_dash_mutex);
            if (!v.empty()) {
                _em_items.clear();
                _em_items.reserve(v.size());
                for (auto& x : v) _em_items.push_back({news_em::CAT, x.t, x.d, x.ts});
                _em_date = news_rss::now_bj();
                if (_em_idx >= (int)_em_items.size()) _em_idx = 0;
            }
            _em_tried = true;
        }
        _em_dirty = true;
        s_busy = false;
    });
}
void AppHome::_sentenceNext()
{
    // hero 每日一句长按: offset+1, 从本地 DB 取下一句 (2026-11-15 去 OrangePi).
    // 首次调用会建行偏移表 (~212KB 扫描, 毫秒级), 之后 O(1).
    ++_sent_offset;
    auto s = daily_sentence::get(_sent_offset);
    if (s.en.empty()) return;
    std::lock_guard<std::mutex> lk(_dash_mutex);
    _hero_sent_en_txt = std::move(s.en);
    _hero_sent_cn_txt = std::move(s.cn);
}

// hero 每日一句落位 (2026-12-27, 天气状况图标上线时加): 默认在 sbox (y=246,
// 高 150) 内垂直居中, 长句居中后上溢会压到天气行 (按 onRunning 的行数估算,
// 约 1/6 的句子顶边到 222; 天气图标行底 250 → 盖住图标下沿)。规则: 下移到
// 图标下方后整体放得下 (不撞新股块 / 分隔线) 才下移, 否则维持原居中溢出
// (与此前一致, 不更差); 短句 (居中后顶边已低于图标) 位置不变。
// 调用点 = 句子文字 / 新股行变化时 (onRunning 同步块), 均在 LVGL 线程。
void AppHome::_layoutHeroSentence()
{
    if (!_hero_sent_en || !_hero_sent_cn) return;
    lv_obj_t* sbox = lv_obj_get_parent(_hero_sent_en);
    lv_obj_update_layout(_hero_sent_en);   // 新文字/字号的行高先算出来
    int h  = lv_obj_get_height(_hero_sent_en);
    int cn = lv_obj_get_height(_hero_sent_cn);
    if (cn > 0) h += 6 + cn;               // sbox pad_row
    constexpr int kBoxH = 150;
    const int pad = (kBoxH - h) / 2;       // 居中偏移 (内容高于盒时为负)
    const int top = 246 + pad;             // 居中后的内容顶边 (hero 坐标)
    const int minTop = 222 + wx_icon::kSize / 2 + 8;   // 图标行底 + 8 (= 常见短句居中顶边 258)
    int maxBottom = 506;                   // 分隔线 (512) 上留 6
    if (_ipo_lbl && !lv_obj_has_flag(_ipo_lbl, LV_OBJ_FLAG_HIDDEN)) {
        lv_obj_update_layout(_ipo_lbl);
        lv_area_t ipo, hero;
        lv_obj_get_coords(_ipo_lbl, &ipo);
        lv_obj_get_coords(lv_obj_get_parent(sbox), &hero);
        // 新股块 1.25x、底边 pivot: 视觉顶 = 底边 - 1.25 × 名义高 (转 hero 坐标)
        maxBottom = ipo.y2 + 1 - lv_obj_get_height(_ipo_lbl) * 5 / 4 - hero.y1 - 6;
    }
    const bool moved = top < minTop && minTop + h <= maxBottom;
    lv_obj_set_pos(sbox, 24, (moved ? minTop : top) - pad);
    mclog::tagInfo(_tag, "[dbg] sent h={} top={} (centered {} limit {})", h,
                   moved ? minTop : top, top, maxBottom);
}

void AppHome::_carouselNext(lv_obj_t* card)
{
    // 闪烁环(仅长按有 card; 定时推进无环): 画在 lv_layer_top (句卡是滚动
    // 容器最后一张, 左右/底部贴容器缘, 直接 outline 会被容器裁剪只剩顶边
    // —— 顶层层不受裁剪, 四边完整可见), 同卡片底色的 6px 描边环外扩 6px,
    // 160ms 后消失 (同万年历日期格观感).
    if (card) {
        lv_area_t a;
        lv_obj_get_coords(card, &a);
        lv_obj_t* ring = lv_obj_create(lv_layer_top());
        lv_obj_remove_style_all(ring);
        lv_obj_set_pos(ring, a.x1 - 6, a.y1 - 6);
        lv_obj_set_size(ring, lv_area_get_width(&a) + 12, lv_area_get_height(&a) + 12);
        lv_obj_set_style_radius(ring, 24, 0);
        lv_obj_set_style_border_width(ring, 6, 0);
        lv_obj_set_style_border_color(ring, lv_obj_get_style_bg_color(card, 0), 0);
        lv_obj_set_style_bg_opa(ring, LV_OPA_TRANSP, 0);
        lv_obj_clear_flag(ring, LV_OBJ_FLAG_CLICKABLE);
        lv_timer_create([](lv_timer_t* tm) {
            lv_obj_del(static_cast<lv_obj_t*>(lv_timer_get_user_data(tm)));
            lv_timer_del(tm);
        }, 160, ring);
    }

    // 推进轮播下一条 + 重置 10s 定时 (按当前页: 页 0 RSS / 页 1 东财, 下标各走各的)
    _car_ms = GetHAL()->millis();
    {
        std::lock_guard<std::mutex> lk(_dash_mutex);
        if (_news_page) {
            if (_em_items.empty()) return;
            _em_idx = (_em_idx + 1) % (int)_em_items.size();
        } else {
            if (_carousel.empty()) return;
            _car_idx = (_car_idx + 1) % (int)_carousel.size();
        }
    }
    _applyCarousel();
}

void AppHome::_openNewsDialog()
{
    // 新闻详情弹窗 (car-dash 同款, 2026-11-04): 分区 · 日期 / 标题 / 简介。
    // 固定卡 620x500 (与天气详情弹窗同家族); meta+标题+简介装在一个竖向
    // 滚动容器里 — 长简介不丢内容。内容开窗即定格 (数据早已在 _carousel),
    // 无异步填充, 标签全部局部变量。配色对齐 car-dash: meta=dim/标题=hi/简介=soft
    std::string cat, title, desc, date;
    {
        std::lock_guard<std::mutex> lk(_dash_mutex);
        if (_news_page) {   // 页 1: 东财 7x24 条目, meta 行优先单条发稿时间
            if (_em_items.empty()) return;
            if (_em_idx >= (int)_em_items.size()) _em_idx = 0;
            const CarItem& it = _em_items[_em_idx];
            cat = it.cat; title = it.title; desc = it.desc;
            date = it.ts.empty() ? _em_date : it.ts;
        } else {
            if (_carousel.empty()) return;
            if (_car_idx >= (int)_carousel.size()) _car_idx = 0;
            const CarItem& it = _carousel[_car_idx];
            cat = it.cat; title = it.title; desc = it.desc;
            date = _news_date;
        }
    }

    lv_obj_t* card = _openModal(620, 500, cat.c_str());

    lv_obj_t* body = lv_obj_create(card);
    lv_obj_set_pos(body, 24, 64);
    lv_obj_set_size(body, 620 - 48, 500 - 64 - 18);
    lv_obj_set_style_bg_opa(body, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(body, 0, 0);
    lv_obj_set_style_pad_all(body, 10, 0);
    lv_obj_set_style_pad_row(body, 14, 0);
    lv_obj_set_flex_flow(body, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(body, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_scrollbar_mode(body, LV_SCROLLBAR_MODE_AUTO);

    lv_obj_t* meta = lv_label_create(body);
    lv_label_set_text(meta, date.c_str());
    lv_obj_set_width(meta, LV_PCT(100));
    lv_obj_set_style_text_font(meta, zh_font_sm(), 0);
    lv_obj_set_style_text_color(meta, lv_color_hex(theme::cur().text_dim), 0);

    lv_obj_t* tl = lv_label_create(body);
    lv_label_set_text(tl, title.c_str());
    lv_obj_set_width(tl, LV_PCT(100));
    lv_label_set_long_mode(tl, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(tl, zh_font_lg(), 0);
    lv_obj_set_style_text_color(tl, lv_color_hex(theme::cur().text_hi), 0);
    lv_obj_set_style_text_line_space(tl, 8, 0);

    lv_obj_t* dl = lv_label_create(body);
    lv_label_set_text(dl, desc.empty() ? "（这条新闻没有简介）" : desc.c_str());
    lv_obj_set_width(dl, LV_PCT(100));
    lv_label_set_long_mode(dl, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(dl, zh_font_md(), 0);
    lv_obj_set_style_text_color(dl, lv_color_hex(theme::cur().text_soft), 0);
    lv_obj_set_style_text_line_space(dl, 8, 0);
}

void AppHome::_fetch_dashboard()
{
    // Four cached endpoints on the OrangePi hermes service (port 8766, the
    // same machine as email-status-server via svc_host):
    //   /glm/quota            → {ok, remaining_pct, level, reset_ms}
    //   /api/deepseek/balance → {ok, total_balance, currency}
    //   /agenda               → {ok, next:{text}, second:{text}|null}  (Apple
    //                          提醒/日程, Mac 桥接: CalDAV + remindctl)
    //   /system/status        → {host, load, memory, disk[], thermal} (OPi 详情卡)
    // Worker only writes strings/_opi; any failure leaves that card at "--".
    std::string base = "http://" + GetHAL()->getConfig("svc_host", "192.168.1.200") + ":8766";
    GetHAL()->tryRunDetached([this, base]() {
        // → parsed json on {"ok": true, ...}, null json on any failure
        auto pick = [](const std::string& body) -> PsramJson {
            try {
                auto j = PsramJson::parse(body);
                if (j.value("ok", false)) return j;
            } catch (...) {}
            return PsramJson();
        };
        auto sub = [](const PsramJson& j, const char* key) -> PsramJson {
            return j.is_object() && j.contains(key) && j[key].is_object() ? j[key] : PsramJson::object();
        };

        // Row values — the row name ("GLM 用量"…) lives on the left of the
        // card, so these carry data only.
        std::string glm_txt = "--", glm_sub = "", ds_txt = "--", ipo_txt = "\x01";  // \x01=保持不变哨兵
        std::string sent_en, sent_cn;
        std::string ag1, ag2;

        if (auto j = pick(GetHAL()->httpGet(base + "/glm/quota").body); !j.is_null()) {
            std::string lvl = j.value("level", std::string());
            if (!lvl.empty() && lvl[0] >= 'a' && lvl[0] <= 'z') lvl[0] -= 32;
            // 新版服务端: 5H/7D 双窗口剩余百分比 + 各自重置时间
            if (j.contains("pct_5h") || j.contains("pct_7d")) {
                glm_txt = lvl + "  5H " + std::to_string(j.value("pct_5h", 0)) + "%"
                        + "  7D " + std::to_string(j.value("pct_7d", 0)) + "%";
                // 重置时间: 5H 窗口只显时分, 7D 窗口带日期
                auto fmt_reset = [](int64_t ms, bool with_date) -> std::string {
                    if (ms <= 0) return "--";
                    time_t t = (time_t)(ms / 1000);
                    struct tm tv;
                    localtime_r(&t, &tv);
                    char b[24];
                    if (with_date)
                        std::snprintf(b, sizeof b, "%02d-%02d %02d:%02d",
                                      tv.tm_mon + 1, tv.tm_mday, tv.tm_hour, tv.tm_min);
                    else
                        std::snprintf(b, sizeof b, "%02d:%02d", tv.tm_hour, tv.tm_min);
                    return b;
                };
                glm_sub = "重置 " +
                    fmt_reset(j.value("reset_5h_ms", (int64_t)0), false) + "  /  " +
                    fmt_reset(j.value("reset_7d_ms", (int64_t)0), true);
            } else {
                // 旧版服务端兜底 (只有 5h 窗口的 remaining_pct)
                glm_txt = lvl + "级 剩" + std::to_string(j.value("remaining_pct", 0)) + "%";
            }
        }
        if (auto j = pick(GetHAL()->httpGet(base + "/api/deepseek/balance").body); !j.is_null()) {
            ds_txt = j.value("total_balance", std::string("?")) + " 元";
        }
        {
            // 新股申购: 设备直连东财 datacenter (2026-11-15 去 OrangePi,
            // oneapp/hermes 同源); false=请求失败保持上次文本 (哨兵语义)
            std::string t;
            if (ipo_direct::fetchText(t)) ipo_txt = t;
        }
        {
            // 每日一句: 本地数据库 (2026-11-15 去 OrangePi; hermes 同款
            // daily_sentences.csv 已拷入项目, 日期 ordinal + offset 同算法)
            auto s = daily_sentence::get(_sent_offset);
            if (!s.en.empty()) { sent_en = std::move(s.en); sent_cn = std::move(s.cn); }
        }
        // 新闻多源轮播 (2026-11-15 起设备直连 RSS; 2026-11-21 对齐 oneapp:
        // 源表 NVS news_feeds [{id,name,url,on}] 单一可见性 — 页签/轮播/抓取
        // 同表, 隐藏源不抓; 与 Zero oneapp 经想法云 kv 双向同步):
        // 按可见源轮转交错合并。30 分钟节流; _news_dirty=设置弹窗改源后置位,
        // 下一次 60s 仪表轮询立即重拉。
        // 节流只在拿到非空数据时生效 (2026-10-30 修): 请求前先标记会把
        // 一次瞬时失败放大成 30 分钟无新闻
        static std::atomic<uint32_t> s_news_ms{0};
        std::vector<CarItem> news;
        std::string news_date;
        uint32_t wnow = GetHAL()->millis();
        if (s_news_ms.load() == 0 || wnow - s_news_ms.load() >= 30u * 60 * 1000u
            || _news_dirty.exchange(false)) {
            newsfeed::ensureActive();
            newsfeed::kvPullMaybe();   // 云对齐 (60s 节流; 表被云端换则下轮生效)
            auto vis_srcs = newsfeed::visible();
            if (auto j = pick(news_rss::fetchAllJson()); !j.is_null()
                && j.contains("feeds") && j["feeds"].is_object()) {
                for (auto& it : newsfeed::interleave(j["feeds"], vis_srcs, 48))
                    news.push_back({it.cat, it.title, it.desc, ""});   // ts 留空: RSS 条目无单条时间, 弹窗回落整源 fetched
                news_date = j.value("fetched", std::string());
                if (!news.empty()) s_news_ms.store(wnow);
            }
        }
        OpiData od;
        if (auto j = pick(GetHAL()->httpGet(base + "/system/status").body); !j.is_null()) {
            od.ok     = true;
            od.ip     = sub(j, "host").value("ip", std::string());
            od.uptime = sub(j, "host").value("uptime_human", std::string());
            od.cpu    = sub(j, "load").value("cpu_percent", 0.0);
            auto mm = sub(j, "memory");
            od.mem_pct   = mm.value("percent", 0.0);
            od.swap_pct  = mm.value("swap_percent", 0.0);
            od.mem_used_a = (int)(mm.value("used_mb", 0.0) / 102.4 + 0.5);  // GB×10
            od.mem_tot_a  = (int)(mm.value("total_mb", 0.0) / 102.4 + 0.5);
            auto th = sub(j, "thermal");
            od.temp = th.value("cpu_temp_c", 0.0);
            if (th.contains("fan_rpm") && th["fan_rpm"].is_number())
                od.fan_rpm = th["fan_rpm"].get<int>();
        }
        // 日程卡数据源 (2026-12-01): ZERO 想法云 noteserver /v1/sched —
        // 与日程 app 同账号同数据 (原 hermes /agenda 的 Mac 桥提醒链路无
        // 数据源, 弃用)。取今天 0 点起的最近两条 (提醒+行程按开始时间升序),
        // 未登录/失败保持占位。
        {
            // 5min 节流 (2026-12-28, 与屏保 agenda 同周期): 此前跟随仪表盘每 60s
            // 拉一次, 而 hal_http 每请求新建连接 = 每分钟一个完整 TLS 握手。
            // 按墙上时钟判到期: 主页离开再回来若已过 5min, 这一轮就补拉。
            uint32_t snow = GetHAL()->millis();
            uint32_t slast = _last_sched_ms.load();
            bool sched_due = slast == 0 || snow - slast >= 5 * 60 * 1000;
            if (sched_due) _last_sched_ms.store(snow);
            auto tok = sched_due ? NotesAccountPanel::token() : std::string();
            if (!tok.empty()) {
                std::vector<std::pair<std::string, std::string>> shdr
                    = {{"Authorization", "Bearer " + tok}};
                auto resp = GetHAL()->httpGet(
                    std::string(NotesAccountPanel::BASE) + "/v1/sched", shdr);
                auto sj = PsramJson::parse(resp.body, nullptr, false);
                if (!sj.is_discarded() && sj.is_object()) {
                    struct AgItem {
                        std::string text, kind, loc;
                        long long due = 0;
                    };
                    std::vector<AgItem> items;
                    auto scan = [&](const char* key) {
                        auto arr = sj.find(key);
                        if (arr == sj.end() || !arr->is_array()) return;
                        for (auto& n : *arr) {
                            if (!n.is_object()) continue;
                            AgItem it;
                            it.text = NotesAccountPanel::jstr(n, "text");
                            it.kind = NotesAccountPanel::jstr(n, "kind", "remind");
                            it.loc  = NotesAccountPanel::jstr(n, "loc");
                            it.due  = (long long)NotesAccountPanel::jnum(n, "due");
                            if (!it.text.empty()) items.push_back(std::move(it));
                        }
                    };
                    scan("reminds");
                    scan("trips");
                    std::sort(items.begin(), items.end(),
                              [](const AgItem& a, const AgItem& b) {
                                  return a.due < b.due;
                              });
                    time_t nowt = time(nullptr);
                    struct tm ltn;
                    localtime_r(&nowt, &ltn);
                    long long day0 = (long long)nowt
                                   - (ltn.tm_hour * 3600 + ltn.tm_min * 60
                                      + ltn.tm_sec);
                    auto fmt = [&day0](const AgItem& it) {
                        time_t tt = (time_t)it.due;
                        struct tm tv;
                        localtime_r(&tt, &tv);
                        long long dd = (it.due - day0) / 86400;
                        static const char* const wd[] = {"日", "一", "二", "三",
                                                         "四", "五", "六"};
                        char day[16], hhmm[8];
                        if (dd == 0)       snprintf(day, sizeof day, "今天");
                        else if (dd == 1)  snprintf(day, sizeof day, "明天");
                        else if (dd >= 2 && dd < 7)
                            snprintf(day, sizeof day, "周%s", wd[tv.tm_wday]);
                        else
                            snprintf(day, sizeof day, "%02d-%02d",
                                     tv.tm_mon + 1, tv.tm_mday);
                        snprintf(hhmm, sizeof hhmm, "%02d:%02d",
                                 tv.tm_hour, tv.tm_min);
                        std::string s = std::string(day) + " " + hhmm + " · " + it.text;
                        if (it.kind == "trip" && !it.loc.empty())
                            s += " · " + it.loc;
                        return s;
                    };
                    int taken = 0;
                    for (auto& it : items) {
                        if (it.due && it.due < day0) continue;   // 过去的跳过
                        if (taken == 0) ag1 = fmt(it);
                        else if (taken == 1) { ag2 = fmt(it); break; }
                        taken++;
                    }
                }
            }
        }
        std::lock_guard<std::mutex> lk(_dash_mutex);
        _dash_glm_txt = glm_txt;
        _dash_glm2_txt = glm_sub;
        if (!sent_en.empty()) { _hero_sent_en_txt = sent_en; _hero_sent_cn_txt = sent_cn; }
        if (!news.empty()) { _news_items = news; _news_date = news_date; }
        // 轮播 = 纯 AI 新闻 (每日一句移 hero 主卡, 2026-10-30); 越界索引归零
        _carousel = _news_items;
        if (_car_idx >= (int)_carousel.size()) _car_idx = 0;
        if (ipo_txt != "\x01") _ipo_txt = ipo_txt;   // \x01=拉取失败保持旧值; 空串=无新股隐藏
        mclog::tagInfo(_tag, "[dbg] ipo='{}'", ipo_txt.c_str());
        _dash_ds_txt  = ds_txt;
        _dash_ag1_txt = ag1.empty() ? "今日无提醒/行程" : ag1;
        _dash_ag2_txt = ag2;
        _opi          = od;
    });
}

void AppHome::_updateOpiWidgets()
{
    char v[48];
    auto tier = [](double pct, double warn, double danger) -> uint32_t {
        if (pct >= danger) return theme::cur().danger;   // red
        if (pct >= warn)   return theme::cur().warn;   // amber
        return theme::cur().ok;                      // green
    };
    auto set_bar = [&](lv_obj_t* bar, double pct, double warn, double danger) {
        if (pct < 0) pct = 0;
        if (pct > 100) pct = 100;
        lv_bar_set_value(bar, (int)(pct + 0.5), LV_ANIM_OFF);
        lv_obj_set_style_bg_color(bar, lv_color_hex(tier(pct, warn, danger)), LV_PART_INDICATOR);
    };

    if (!_opi.ok) {
        for (auto& m : _opi_mod) {
            lv_label_set_text(m.val, "--");
            lv_bar_set_value(m.bar, 0, LV_ANIM_OFF);
        }
        lv_label_set_text(_opi_uptime, "--");
        lv_label_set_text(_opi_ip, "--");
        lv_label_set_text(_opi_temp, "--");
        lv_obj_set_style_bg_color(_opi_dot, lv_color_hex(theme::cur().danger), 0);
        lv_obj_set_style_shadow_color(_opi_dot, lv_color_hex(theme::cur().danger), 0);
        return;
    }
    lv_obj_set_style_bg_color(_opi_dot, lv_color_hex(theme::cur().ok), 0);
    lv_obj_set_style_shadow_color(_opi_dot, lv_color_hex(theme::cur().ok), 0);
    lv_label_set_text(_opi_uptime, _opi.uptime.c_str());
    lv_label_set_text(_opi_ip, _opi.ip.c_str());

    snprintf(v, sizeof(v), "%.1f%%", _opi.cpu);
    lv_label_set_text(_opi_mod[0].val, v);
    set_bar(_opi_mod[0].bar, _opi.cpu, 60, 80);

    snprintf(v, sizeof(v), "%d.%d/%dG %.0f%%", _opi.mem_used_a / 10, _opi.mem_used_a % 10,
             (_opi.mem_tot_a + 5) / 10, _opi.mem_pct);
    lv_label_set_text(_opi_mod[1].val, v);
    set_bar(_opi_mod[1].bar, _opi.mem_pct, 70, 85);

    snprintf(v, sizeof(v), "%.0f%%", _opi.swap_pct);
    lv_label_set_text(_opi_mod[2].val, v);
    set_bar(_opi_mod[2].bar, _opi.swap_pct, 70, 85);

    // 温度: header 行 text_dim (与 IP 同色, 2026-12-15 用户指定; 不再阈值变色)
    snprintf(v, sizeof(v), "%.0f℃", _opi.temp);
    lv_label_set_text(_opi_temp, v);
}

void AppHome::onClose()
{
    mclog::tagInfo(_tag, "on close");
    // The modal lives on lv_layer_top(), not on _scr, so delete it explicitly.
    if (_modal) {
        lv_obj_delete(_modal);
        _modal = nullptr;
    }
    if (_scr) {
        lv_obj_delete(_scr);
        _scr = nullptr;
    }
    _dock_btns.clear();  // Dock 按钮随 _scr 销毁 (悬垂指针同 rebuild(), 12-16)
    _status_time  = nullptr;
    _status_date  = nullptr;
    _status_lunar = nullptr;
    _status_wtemp = nullptr;
    _status_wcond = nullptr;
    _status_wicon = nullptr;
    _status_wifi  = nullptr;
    _status_tools = nullptr;
    _status_email = nullptr;
    _np_lbl       = nullptr;
    _np_yt_lbl    = nullptr;
    _qs_vol_lbl = _qs_brt_lbl = nullptr;
    _net_ssid = _net_pass = _net_host = _net_ssid_dd = _net_kb = _net_status = nullptr;
    _btn_data.clear();
}

void AppHome::_btn_event_cb(lv_event_t* e)
{
    auto* bd = static_cast<BtnData*>(lv_event_get_user_data(e));
    bd->home->_child_app_id = bd->app_id;
    mooncake::GetMooncake().openApp(bd->app_id);
}

// ════════════════════════════════════════════════════════════════════════════
//  Status-bar quick-access popups (power / quick settings / network)
// ════════════════════════════════════════════════════════════════════════════

namespace {
// 弹窗配色 — 全部跟随全局主题（utils/theme/theme.h）
inline uint32_t T_BG()     { return theme::cur().card[1]; }
inline uint32_t T_ACCENT() { return theme::cur().accent; }
inline uint32_t T_LBL()    { return theme::cur().text_soft; }
inline uint32_t T_BTN()    { return theme::cur().press; }
inline uint32_t T_SAVE()   { return theme::cur().ok; }

inline uint32_t T_DANGER() { return theme::cur().danger; }
inline uint32_t T_WARN()   { return theme::cur().warn; }

// Styled pill button. cb is a captureless lambda; `self` is passed as user_data.
// txt_color: 按钮文字色, 默认按底色亮度自动选墨 (亮 accent/warn 底→深字, 暗底→白;
// 松绿/暖橙 accent 上固定白字看不清, 2026-11-20); T_BTN() 浅色底按钮
// (取消/主题/扫描) 传 theme::cur().text_hi, 否则浅色主题下白字看不见。
lv_obj_t* mk_btn(lv_obj_t* parent, const char* text, uint32_t color, int w, int h,
                 lv_event_cb_t cb, void* self, uint32_t txt_color = 0)
{
    if (txt_color == 0) txt_color = theme::ink_on(color);   // 0=按底色亮度自动选墨
    lv_obj_t* b = lv_obj_create(parent);
    lv_obj_set_size(b, w, h);
    lv_obj_set_style_bg_color(b, lv_color_hex(color), 0);
    lv_obj_set_style_radius(b, 14, 0);
    lv_obj_set_style_border_width(b, 0, 0);
    lv_obj_clear_flag(b, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, self);
    lv_obj_t* l = lv_label_create(b);
    lv_label_set_text(l, text);
    lv_obj_center(l);
    lv_obj_set_style_text_color(l, lv_color_hex(txt_color), 0);
    lv_obj_set_style_text_font(l, zh_font_lg(), 0);
    return b;
}
}  // namespace

void AppHome::_closeModal()
{
    if (!_modal) return;
    g_notes_acct.close();         // 账户面板的键盘/扫码层挂 layer_top, 必须先拆 (幂等)
    lv_obj_delete_async(_modal);  // safe to call from within the modal's own event
    _modal      = nullptr;
    _qs_vol_lbl = _qs_brt_lbl = nullptr;
    _qs_theme_lbl = nullptr;
    _qs_ss_chk = _qs_ss_dd = nullptr;
    _net_ssid = _net_pass = _net_host = _net_ssid_dd = _net_kb = _net_status = nullptr;
    _wx_body  = nullptr;
    _apps_list = nullptr;   // App Tab 行容器随 modal 删除 (防悬垂)
}

lv_obj_t* AppHome::_openModal(int card_w, int card_h, const char* title)
{
    // Full-screen dimming backdrop on the top layer (covers status bar + buttons).
    _modal = lv_obj_create(lv_layer_top());
    lv_obj_set_size(_modal, 1280, 720);
    lv_obj_set_pos(_modal, 0, 0);
    lv_obj_set_style_bg_color(_modal, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(_modal, LV_OPA_60, 0);
    lv_obj_set_style_border_width(_modal, 0, 0);
    lv_obj_set_style_radius(_modal, 0, 0);
    lv_obj_set_style_pad_all(_modal, 0, 0);
    lv_obj_clear_flag(_modal, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(_modal, LV_OBJ_FLAG_CLICKABLE);
    // Tap outside the card → dismiss.
    lv_obj_add_event_cb(_modal, _modalBg_cb, LV_EVENT_CLICKED, this);

    // Centered card. CLICKABLE so taps on it are absorbed (don't reach backdrop).
    // 卡皮与主页 GLM 卡一致 (2026-10-28 用户要求): card[0] 底 / radius 18 / 1px 边框 70%
    lv_obj_t* card = lv_obj_create(_modal);
    lv_obj_set_size(card, card_w, card_h);
    lv_obj_center(card);
    lv_obj_set_style_bg_color(card, lv_color_hex(theme::cur().card[0]), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, 18, 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(theme::cur().border), 0);
    lv_obj_set_style_border_opa(card, LV_OPA_70, 0);
    lv_obj_set_style_pad_all(card, 0, 0);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t* t = lv_label_create(card);
    lv_label_set_text(t, title);
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 22);
    lv_obj_set_style_text_color(t, lv_color_hex(T_ACCENT()), 0);
    lv_obj_set_style_text_font(t, zh_font_lg(), 0);
    lv_obj_set_style_transform_scale(t, 320, 0);   // 1.25x 与主页卡片平齐
    // 基准点须设中心: LVGL9 默认 pivot=左上角, 1.25x 放大后文字向右下扩张,
    // TOP_MID 对齐看着偏右不居中 (状态栏同款写法 L196)
    lv_obj_set_style_transform_pivot_x(t, LV_PCT(50), 0);
    lv_obj_set_style_transform_pivot_y(t, LV_PCT(50), 0);
    return card;
}

// ─── Weather detail popup (weather tap) ─────────────────────────────────────
void AppHome::_openWeatherDialog()
{
    // 固定尺寸 (2026-10-29 用户要求, 不再随内容自适应): 按最坏内容
    // (当前天气 3 行 + 未来几天 4 行) 预留。有上次内容直接显示, 首次
    // 「加载中…」, 数据到手后原地换文字, 卡片永不缩放/展开。
    // 固定尺寸 (2026-10-29 用户三轮调参: 840x580 → 宽-35% → 高再-5%)。
    lv_obj_t* card = _openModal(546, 440, "天气详情");

    _wx_body = lv_label_create(card);
    lv_obj_set_pos(_wx_body, 32, 74);
    lv_obj_set_width(_wx_body, 392);   // (546-32-24)/1.25 换算回名义宽
    lv_obj_set_style_text_color(_wx_body, lv_color_hex(theme::cur().text_hi), 0);
    lv_obj_set_style_text_font(_wx_body, zh_font_sm(), 0);
    lv_obj_set_style_text_line_space(_wx_body, 12, 0);
    lv_obj_set_style_transform_scale(_wx_body, 320, 0);   // 1.25x 与主页卡片平齐
    lv_obj_set_style_transform_pivot_x(_wx_body, 0, 0);
    lv_obj_set_style_transform_pivot_y(_wx_body, 0, 0);
    lv_label_set_text(_wx_body, _wx_shown.empty() ? "加载中…" : _wx_shown.c_str());

    _wx_ready = false;
    _fetch_weather();   // 直连 Open-Meteo: 同一请求覆盖卡片+弹窗, 有缓存秒显
}

// ─── Power dialog (battery tap) ─────────────────────────────────────────────
void AppHome::_openPowerDialog()
{
    lv_obj_t* card = _openModal(560, 300, "电源选项");

    lv_obj_t* q = lv_label_create(card);
    lv_label_set_text(q, "是否关机？");
    lv_obj_align(q, LV_ALIGN_TOP_MID, 0, 96);
    lv_obj_set_style_text_color(q, lv_color_hex(T_LBL()), 0);
    lv_obj_set_style_text_font(q, zh_font_lg(), 0);

    const int BW = 150, BH = 64, GAP = 24;
    int total = BW * 3 + GAP * 2;
    int x0 = (560 - total) / 2;

    lv_obj_t* b_off = mk_btn(card, "关机", T_DANGER(), BW, BH,
        [](lv_event_t* e) {
            auto* s = static_cast<AppHome*>(lv_event_get_user_data(e));
            s->_closeModal();
            GetHAL()->powerOff();
        }, this);
    lv_obj_align(b_off, LV_ALIGN_BOTTOM_LEFT, x0, -32);

    lv_obj_t* b_reb = mk_btn(card, "重启", T_WARN(), BW, BH,
        [](lv_event_t* e) {
            auto* s = static_cast<AppHome*>(lv_event_get_user_data(e));
            s->_closeModal();
            GetHAL()->reboot();
        }, this);
    lv_obj_align(b_reb, LV_ALIGN_BOTTOM_LEFT, x0 + BW + GAP, -32);

    lv_obj_t* b_cancel = mk_btn(card, "取消", T_BTN(), BW, BH,
        [](lv_event_t* e) {
            static_cast<AppHome*>(lv_event_get_user_data(e))->_closeModal();
        }, this, theme::cur().text_hi);   // 浅色主题下深字
    lv_obj_align(b_cancel, LV_ALIGN_BOTTOM_LEFT, x0 + 2 * (BW + GAP), -32);
}

// ─── Quick-settings dialog (gear tap): 系统 Tab = 音量/亮度/屏保/定时,
//     App Tab = 主页 Dock 显隐/排序 (oneapp cardputer 设置·APP 同款),
//     账户 Tab = 想法云账户 (NotesAccountPanel)。新闻源设置已撤 (2026-12-15
//     用户指定: 新闻 app 内已有「源设置」, 弹窗里那份冗余) ──
void AppHome::_openQuickSettings()
{
    lv_obj_t* card = _openModal(900, 640, "设置");

    // ── Tab header (lottery 同款: CHECKABLE 按钮 + 容器 HIDDEN 切换) ──
    static const char* const kTabs[] = {"系统", "App", "账户"};
    for (int i = 0; i < 3; i++) {
        lv_obj_t* b = lv_button_create(card);
        lv_obj_set_size(b, 260, 48);
        lv_obj_set_pos(b, 36 + i * 284, 78);   // y78: 避开 1.25x 放大的「设置」标题 (原 56 重叠)
        lv_obj_add_flag(b, LV_OBJ_FLAG_CHECKABLE);
        lv_obj_set_style_bg_color(b, lv_color_hex(theme::cur().track), 0);
        lv_obj_set_style_bg_color(b, lv_color_hex(T_ACCENT()), LV_STATE_CHECKED);
        lv_obj_set_style_bg_color(b, lv_color_hex(theme::cur().press), LV_STATE_PRESSED);
        lv_obj_set_style_radius(b, 24, 0);
        lv_obj_set_style_shadow_width(b, 0, 0);
        lv_obj_set_user_data(b, (void*)(intptr_t)i);
        lv_obj_add_event_cb(b, _qsTab_cb, LV_EVENT_VALUE_CHANGED, this);
        // 文字色挂按钮层按状态切换 (label 不设本地色才能继承): 未选=track 底配
        // text_soft, 选中=accent 底配 ink_on(accent) (亮 accent 上白字看不清)
        lv_obj_set_style_text_color(b, lv_color_hex(T_LBL()), 0);
        lv_obj_set_style_text_color(b, lv_color_hex(theme::ink_on(theme::cur().accent)),
                                    LV_STATE_CHECKED);
        lv_obj_t* l = lv_label_create(b);
        lv_label_set_text(l, kTabs[i]);
        lv_obj_set_style_text_font(l, zh_font_lg(), 0);
        lv_obj_center(l);
        _qs_tab_btns[i] = b;
    }

    // ── 内容容器 (y=112..554, 底部主题/完成公共区之上; 全宽透明) ──
    auto mk_page = [&]() {
        lv_obj_t* p = lv_obj_create(card);
        lv_obj_set_pos(p, 0, 132);
        lv_obj_set_size(p, 900, 422);
        lv_obj_set_style_bg_opa(p, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(p, 0, 0);
        lv_obj_set_style_pad_all(p, 0, 0);
        lv_obj_clear_flag(p, LV_OBJ_FLAG_SCROLLABLE);
        return p;
    };
    _qs_tab_sys  = mk_page();
    _qs_tab_apps = mk_page();
    _qs_tab_acct = mk_page();

    // ── 系统 Tab (web 版为空: 音量/亮度/屏保/定时全是 Tab5 硬件专属) ──
    lv_obj_t* sys = _qs_tab_sys;
#ifndef PLATFORM_BUILD_WEB
    const int LBL_X = 40, SLD_X = 180, SLD_W = 520, SLD_H = 31;   // 44→31 (-30%, 用户嫌粗 2026-11-22)
    const int VAL_X = SLD_X + SLD_W + 18;

    auto mk_row = [&](const char* name, int yy, int min_v, int max_v, int cur_v,
                      lv_event_cb_t cb, lv_obj_t** out_val) -> lv_obj_t* {
        lv_obj_t* l = lv_label_create(sys);
        lv_label_set_text(l, name);
        lv_obj_set_pos(l, LBL_X, yy + 6);
        lv_obj_set_style_text_color(l, lv_color_hex(T_LBL()), 0);
        lv_obj_set_style_text_font(l, zh_font_lg(), 0);

        lv_obj_t* sl = lv_slider_create(sys);
        lv_obj_set_pos(sl, SLD_X, yy + 6);
        lv_obj_set_size(sl, SLD_W, SLD_H);
        lv_slider_set_range(sl, min_v, max_v);
        lv_slider_set_value(sl, cur_v, LV_ANIM_OFF);
        lv_obj_set_style_bg_color(sl, lv_color_hex(theme::cur().track), LV_PART_MAIN);
        lv_obj_set_style_radius(sl, SLD_H / 2, LV_PART_MAIN);
        lv_obj_set_style_bg_color(sl, lv_color_hex(T_ACCENT()), LV_PART_INDICATOR);
        lv_obj_set_style_radius(sl, SLD_H / 2, LV_PART_INDICATOR);
        lv_obj_set_style_bg_color(sl, lv_color_hex(0xFFFFFF), LV_PART_KNOB);
        lv_obj_set_style_radius(sl, SLD_H / 2, LV_PART_KNOB);
        lv_obj_set_style_pad_all(sl, 4, LV_PART_KNOB);
        lv_obj_add_event_cb(sl, cb, LV_EVENT_VALUE_CHANGED, this);

        lv_obj_t* v = lv_label_create(sys);
        char buf[8]; snprintf(buf, sizeof(buf), "%d%%", cur_v);
        lv_label_set_text(v, buf);
        lv_obj_set_pos(v, VAL_X, yy + 8);
        lv_obj_set_style_text_color(v, lv_color_hex(T_ACCENT()), 0);
        lv_obj_set_style_text_font(v, &lv_font_montserrat_28, 0);
        *out_val = v;
        return sl;
    };

    int vol = xiaozhi_get_speaker_volume();
    int brt = GetHAL()->getDisplayBrightness();
    mk_row("音量", 10, 0, 100, vol, _qsVol_cb, &_qs_vol_lbl);
    mk_row("亮度", 82, 10, 100, brt, _qsBrt_cb, &_qs_brt_lbl);

    // 屏保行 (2026-10-28 用户需求): 勾选=闲置后进屏保; 不勾=不弹屏保、改为把
    // 亮度降到 5%。下拉选闲置时间 (2/5/10 分钟), 两种模式共用。NVS 持久化,
    // AppIdleScreen 每 3s 刷新配置, 改完即生效。
    lv_obj_t* ss_l = lv_label_create(sys);
    lv_label_set_text(ss_l, "屏保");
    lv_obj_set_pos(ss_l, LBL_X, 166);
    lv_obj_set_style_text_color(ss_l, lv_color_hex(T_LBL()), 0);
    lv_obj_set_style_text_font(ss_l, zh_font_lg(), 0);

    _qs_ss_chk = lv_checkbox_create(sys);
    lv_checkbox_set_text(_qs_ss_chk, "");
    lv_obj_set_pos(_qs_ss_chk, SLD_X, 162);
    lv_obj_set_style_text_font(_qs_ss_chk, zh_font_lg(), 0);
    lv_obj_set_style_bg_color(_qs_ss_chk, lv_color_hex(theme::cur().track), LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(_qs_ss_chk, lv_color_hex(T_ACCENT()),
                              LV_PART_INDICATOR | LV_STATE_CHECKED);
    if (GetHAL()->getConfig("screensaver_en", "1") != "0")
        lv_obj_add_state(_qs_ss_chk, LV_STATE_CHECKED);
    lv_obj_add_event_cb(_qs_ss_chk, _qsSs_chk_cb, LV_EVENT_VALUE_CHANGED, this);

    _qs_ss_dd = lv_dropdown_create(sys);
    lv_dropdown_set_options(_qs_ss_dd, "2 分钟\n5 分钟\n10 分钟");  // set_options 内部复制, 勿用 _static
    int mins = atoi(GetHAL()->getConfig("screensaver_min", "5").c_str());
    lv_dropdown_set_selected(_qs_ss_dd, mins <= 2 ? 0 : (mins <= 5 ? 1 : 2));
    lv_obj_set_pos(_qs_ss_dd, SLD_X + 72, 158);
    lv_obj_set_size(_qs_ss_dd, 220, 44);
    lv_obj_set_style_text_font(_qs_ss_dd, zh_font_lg(), 0);
    lv_obj_set_style_text_color(_qs_ss_dd, lv_color_hex(T_LBL()), 0);
    lv_obj_set_style_bg_color(_qs_ss_dd, lv_color_hex(theme::cur().track), 0);
    lv_dropdown_set_symbol(_qs_ss_dd, nullptr);   // 默认 FA 箭头 zh 字体无字形
    // 列表对象构造时就已存在 (parent=所在 screen), 当场设字体否则中文变 tofu
    lv_obj_t* ss_list = lv_dropdown_get_list(_qs_ss_dd);
    if (ss_list) {
        lv_obj_set_style_text_font(ss_list, zh_font_lg(), 0);
        lv_obj_set_style_text_color(ss_list, lv_color_hex(theme::cur().text_hi), 0);
        lv_obj_set_style_bg_color(ss_list, lv_color_hex(theme::cur().card[1]), 0);
        lv_obj_set_style_bg_opa(ss_list, LV_OPA_COVER, 0);
    }
    lv_obj_add_event_cb(_qs_ss_dd, _qsSs_dd_cb, LV_EVENT_VALUE_CHANGED, this);

    lv_obj_t* hint = lv_label_create(sys);
    lv_label_set_text(hint, "勾选：闲置后显示屏保；不勾：闲置后熄屏");
    lv_obj_set_pos(hint, LBL_X, 228);
    lv_obj_set_style_text_color(hint, lv_color_hex(theme::cur().text_dim), 0);
    lv_obj_set_style_text_font(hint, zh_font_sm(), 0);

    // 定时开关机行 (2026-11-01 用户需求): 勾选后每天到「关」时刻断电,
    // 断电前武装 RX8130 每日闹钟, 「开」时刻自动开机(冷启动)。半小时
    // 粒度可选, 默认关 00:00 / 开 06:30。NVS psched_en/psched_off/psched_on。
    lv_obj_t* ps_l = lv_label_create(sys);
    lv_label_set_text(ps_l, "定时开关机");
    lv_obj_set_pos(ps_l, LBL_X, 284);
    lv_obj_set_style_text_color(ps_l, lv_color_hex(T_LBL()), 0);
    lv_obj_set_style_text_font(ps_l, zh_font_lg(), 0);

    _qs_ps_chk = lv_checkbox_create(sys);
    lv_checkbox_set_text(_qs_ps_chk, "");
    lv_obj_set_pos(_qs_ps_chk, 230, 280);   // x230: 「定时开关机」五字 30px 到 x190, 别压勾选框
    lv_obj_set_style_text_font(_qs_ps_chk, zh_font_lg(), 0);
    lv_obj_set_style_bg_color(_qs_ps_chk, lv_color_hex(theme::cur().track), LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(_qs_ps_chk, lv_color_hex(T_ACCENT()),
                              LV_PART_INDICATOR | LV_STATE_CHECKED);
    if (GetHAL()->getConfig(power_scheduler::kKeyEn, "1") == "1")
        lv_obj_add_state(_qs_ps_chk, LV_STATE_CHECKED);
    lv_obj_add_event_cb(_qs_ps_chk, _qsPs_chk_cb, LV_EVENT_VALUE_CHANGED, this);

    // 关机/开机时间下拉: 48 项半小时粒度「HH:MM 关 / HH:MM 开」
    auto mk_time_dd = [&](const char* cur, const char* suffix, int x) -> lv_obj_t* {
        std::string opts;
        int sel = 0;
        int ch = 0, cm = 0;
        bool ok = power_scheduler::parseHHMM(cur, &ch, &cm);
        for (int i = 0; i < 48; i++) {
            char b[20];
            snprintf(b, sizeof(b), "%02d:%02d %s", i / 2, (i % 2) * 30, suffix);
            opts += b;
            if (i < 47) opts += '\n';
            if (ok && ch * 60 + cm == i * 30) sel = i;
        }
        // 配置不是半小时粒度时, 就近向下取整落到选项上
        if (ok && (ch * 60 + cm) % 30 != 0) sel = (ch * 60 + cm) / 30;
        lv_obj_t* dd = lv_dropdown_create(sys);
        lv_dropdown_set_options(dd, opts.c_str());  // set_options 内部复制
        lv_dropdown_set_selected(dd, sel);
        lv_obj_set_pos(dd, x, 276);
        lv_obj_set_size(dd, 190, 44);
        lv_obj_set_style_text_font(dd, zh_font_lg(), 0);
        lv_obj_set_style_text_color(dd, lv_color_hex(T_LBL()), 0);
        lv_obj_set_style_bg_color(dd, lv_color_hex(theme::cur().track), 0);
        lv_dropdown_set_symbol(dd, nullptr);   // FA 箭头 zh 字体无字形
        // 列表对象构造时就已存在, 当场设字体否则中文变 tofu
        lv_obj_t* list = lv_dropdown_get_list(dd);
        if (list) {
            lv_obj_set_style_text_font(list, zh_font_lg(), 0);
            lv_obj_set_style_text_color(list, lv_color_hex(theme::cur().text_hi), 0);
            lv_obj_set_style_bg_color(list, lv_color_hex(theme::cur().card[1]), 0);
            lv_obj_set_style_bg_opa(list, LV_OPA_COVER, 0);
        }
        lv_obj_add_event_cb(dd, _qsPs_dd_cb, LV_EVENT_VALUE_CHANGED, this);
        return dd;
    };
    _qs_ps_off_dd = mk_time_dd(GetHAL()->getConfig(power_scheduler::kKeyOff, "00:00").c_str(), "关", 310);
    _qs_ps_on_dd  = mk_time_dd(GetHAL()->getConfig(power_scheduler::kKeyOn, "06:30").c_str(), "开", 570);

    // 电源按钮 (2026-11-22 用户需求): 电池显示移除后电源弹窗丢了入口,
    // 现从设置·系统 Tab 进 — 关机/重启/取消 弹窗 (_openPowerDialog)。
    // 先收设置弹窗再开电源弹窗 (_openModal 不清旧 modal, 叠开会孤儿化)。
    lv_obj_t* pwr = mk_btn(sys, "电 源", T_WARN(), 170, 52,
        [](lv_event_t* e) {
            auto* s = static_cast<AppHome*>(lv_event_get_user_data(e));
            s->_closeModal();
            s->_openPowerDialog();
        }, this);
    lv_obj_set_pos(pwr, 40, 340);   // 定时开关机下拉 (y276+44) 下方

    // 新闻源多选已拆到「新闻」Tab (2026-11-20)。2026-12-15 随新闻 Tab 一并
    // 撤出设置弹窗 —— 新闻 app 右上「源设置」是唯一入口 (用户指定)。

#endif  // !PLATFORM_BUILD_WEB

    // ── App Tab (主页 Dock 显隐/排序, oneapp cardputer 设置·APP 同款交互) ──
    _buildAppsTab(_qs_tab_apps);

    // ── 账户 Tab (想法云账户: 扫码/注册/退出, 原 AppIdea ☁ 弹层迁入) ──
    g_notes_acct.open(_qs_tab_acct);

    // 主题循环切换（松绿→暖橙→海蓝→岩紫…）：立即重建主页，其他 app 下次
    // 打开生效。按钮文字显示当前主题名。
    _qs_theme_lbl = mk_btn(card, "", T_BTN(), 300, 60, _qsTheme_cb, this,
                           theme::cur().text_hi);   // 浅色主题下深字
    _refreshThemeBtn();
    lv_obj_align(_qs_theme_lbl, LV_ALIGN_BOTTOM_LEFT, 40, -28);

    lv_obj_t* done = mk_btn(card, "完成", T_ACCENT(), 200, 60,
        [](lv_event_t* e) {
            static_cast<AppHome*>(lv_event_get_user_data(e))->_closeModal();
        }, this);
    lv_obj_align(done, LV_ALIGN_BOTTOM_RIGHT, -40, -28);

    _setQsTab(_qs_tab);   // 初始落位: 隐藏非当前 Tab 容器 (漏了这步两 Tab 全部元素重叠)
}

void AppHome::_setQsTab(int i)
{
    if (i < 0 || i > 2) i = 0;
    _qs_tab = i;                                   // 记忆当前 Tab (theme rebuild 重开恢复)
    for (int k = 0; k < 3; k++) {
        if (!_qs_tab_btns[k]) continue;
        if (k == i) lv_obj_add_state(_qs_tab_btns[k], LV_STATE_CHECKED);
        else lv_obj_clear_state(_qs_tab_btns[k], LV_STATE_CHECKED);
    }
    lv_obj_t* pages[3] = {_qs_tab_sys, _qs_tab_apps, _qs_tab_acct};
    for (int k = 0; k < 3; k++) {
        if (!pages[k]) continue;
        if (k == i) lv_obj_clear_flag(pages[k], LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(pages[k], LV_OBJ_FLAG_HIDDEN);
    }
    mclog::tagInfo(_tag, "qs tab={} sys/apps/acct hidden={}/{}/{}", i,
        _qs_tab_sys ? lv_obj_has_flag(_qs_tab_sys, LV_OBJ_FLAG_HIDDEN) : -1,
        _qs_tab_apps ? lv_obj_has_flag(_qs_tab_apps, LV_OBJ_FLAG_HIDDEN) : -1,
        _qs_tab_acct ? lv_obj_has_flag(_qs_tab_acct, LV_OBJ_FLAG_HIDDEN) : -1);
    fflush(stdout);
    fflush(stderr);
}

void AppHome::_qsTab_cb(lv_event_t* e)
{
    auto* self = static_cast<AppHome*>(lv_event_get_user_data(e));
    auto* btn = lv_event_get_current_target_obj(e);
    self->_setQsTab((int)(intptr_t)lv_obj_get_user_data(btn));
}

void AppHome::_refreshThemeBtn()
{
    if (!_qs_theme_lbl) return;
    char buf[32];
    snprintf(buf, sizeof(buf), "主题：%s", theme::cur().name);
    lv_label_set_text(lv_obj_get_child(_qs_theme_lbl, 0), buf);
}

void AppHome::_qsTheme_cb(lv_event_t* e)
{
    auto* self = static_cast<AppHome*>(lv_event_get_user_data(e));
    theme::cycle();                 // 切换并持久化到 NVS
    // 弹窗常驻（2026-11-09 用户要求切主题不关窗）：弹窗挂在 layer_top
    // 不随屏幕销毁，先关旧的再重建主页，新屏上原位重开（自带新主题名）。
    self->_closeModal();
    self->rebuild();                // 主页立即换装
    self->_openQuickSettings();
}

void AppHome::rebuild()
{
    // 就地重建主页屏幕（主题切换用）。不能同步删除当前活动屏（LVGL9 会
    // 黑屏, app_radio onClose 同款坑）：先切到临时屏 → 删旧屏 → onOpen
    // 建新屏并接管 → 临时屏异步回收。
    if (_scr) {
        lv_obj_t* tmp = lv_obj_create(NULL);
        lv_screen_load(tmp);
        lv_obj_delete(_scr);
        _scr = nullptr;
        _dock_btns.clear();  // Dock 按钮随旧屏销毁, 留着=悬垂 (12-16 切主题重启真凶:
                             // onOpen→_rebuildDock 对旧屏按钮 lv_obj_delete → UAF)
        onOpen();
        lv_obj_delete_async(tmp);
    } else {
        onOpen();
    }
}

void AppHome::_qsVol_cb(lv_event_t* e)
{
    auto* self = static_cast<AppHome*>(lv_event_get_user_data(e));
    int v = lv_slider_get_value((lv_obj_t*)lv_event_get_target(e));
    xiaozhi_set_speaker_volume(v);
    char buf[8]; snprintf(buf, sizeof(buf), "%d%%", v);
    if (self->_qs_vol_lbl) lv_label_set_text(self->_qs_vol_lbl, buf);
}

void AppHome::_qsBrt_cb(lv_event_t* e)
{
    auto* self = static_cast<AppHome*>(lv_event_get_user_data(e));
    int v = lv_slider_get_value((lv_obj_t*)lv_event_get_target(e));
    GetHAL()->setDisplayBrightness((uint8_t)v);
    GetHAL()->setConfig("backlight", std::to_string(v));   // 亮度持久化, 开机 onOpen 恢复
    char buf[8]; snprintf(buf, sizeof(buf), "%d%%", v);
    if (self->_qs_brt_lbl) lv_label_set_text(self->_qs_brt_lbl, buf);
}

void AppHome::_qsSs_chk_cb(lv_event_t* e)
{
    auto* self = static_cast<AppHome*>(lv_event_get_user_data(e));
    bool on = lv_obj_has_state(self->_qs_ss_chk, LV_STATE_CHECKED);
    GetHAL()->setConfig("screensaver_en", on ? "1" : "0");
}

void AppHome::_qsSs_dd_cb(lv_event_t* e)
{
    auto* self = static_cast<AppHome*>(lv_event_get_user_data(e));
    if (!self->_qs_ss_dd) return;
    static const char* const kMins[] = {"2", "5", "10"};
    int idx = lv_dropdown_get_selected(self->_qs_ss_dd);
    if (idx < 0 || idx > 2) idx = 1;
    GetHAL()->setConfig("screensaver_min", kMins[idx]);
}

void AppHome::_qsPs_chk_cb(lv_event_t* e)
{
    auto* self = static_cast<AppHome*>(lv_event_get_user_data(e));
    bool on = lv_obj_has_state(self->_qs_ps_chk, LV_STATE_CHECKED);
    GetHAL()->setConfig(power_scheduler::kKeyEn, on ? "1" : "0");
}

void AppHome::_qsPs_dd_cb(lv_event_t* e)
{
    auto* self = static_cast<AppHome*>(lv_event_get_user_data(e));
    auto* dd = (lv_obj_t*)lv_event_get_target(e);
    int idx = lv_dropdown_get_selected(dd);
    if (idx < 0 || idx > 47) return;
    int total_min = idx * 30;
    auto* hal = GetHAL();
    if (dd == self->_qs_ps_off_dd) {
        hal->setConfig(power_scheduler::kKeyOff, power_scheduler::fmtHHMM(total_min / 60, total_min % 60));
    } else if (dd == self->_qs_ps_on_dd) {
        hal->setConfig(power_scheduler::kKeyOn, power_scheduler::fmtHHMM(total_min / 60, total_min % 60));
    }
}

// ─── 设置·App Tab (主页 Dock 配置; oneapp cardputer 设置·APP 同款交互):
//     可见行在前 = Dock 序 (↑↓ 相邻对调, 「工 具」锁末位), 隐藏候选在后 =
//     「加入」上 Dock (满 8 个拒绝)。改动即存 NVS + 局部重建 Dock (弹窗在
//     layer_top, 不受影响) ────────────────────────────────────────────────
namespace {
struct AppsRowCtx {
    AppHome*    home;
    std::string key;
    int         tag;   // 0=↑ 1=↓ 2=显隐切换
};
}

void AppHome::_buildAppsTab(lv_obj_t* page)
{
    lv_obj_t* hint = lv_label_create(page);
    lv_label_set_text(hint, "「上屏/移出」控制主页底部 Dock · ↑↓ 调顺序 · "
                            "「工 具」固定末位 · 最多 8 个");
    lv_obj_set_pos(hint, 40, 6);
    lv_obj_set_style_text_font(hint, zh_font_sm(), 0);
    lv_obj_set_style_text_color(hint, lv_color_hex(theme::cur().text_dim), 0);

    // 行容器: 15 候选 × 62 行距超一屏 → 竖向滚动 (清除弹性防底缘误判)
    _apps_list = lv_obj_create(page);
    lv_obj_set_pos(_apps_list, 0, 44);
    lv_obj_set_size(_apps_list, 900, 422 - 44);
    lv_obj_set_style_bg_opa(_apps_list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(_apps_list, 0, 0);
    lv_obj_set_style_pad_all(_apps_list, 0, 0);
    lv_obj_set_scroll_dir(_apps_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(_apps_list, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_clear_flag(_apps_list, LV_OBJ_FLAG_SCROLL_ELASTIC);
    _appsTabRefresh();
}

void AppHome::_appsTabRefresh()
{
    if (!_apps_list) return;
    lv_obj_clean(_apps_list);   // 行对象全删重建 (ctx 挂 LV_EVENT_DELETE 自释放)

    auto mk_row_btn = [&](const char* txt, int x, int y, int w, uint32_t bg,
                          const std::string& key, int tag) {
        lv_obj_t* b = lv_button_create(_apps_list);
        lv_obj_set_size(b, w, 46);
        lv_obj_set_pos(b, x, y);
        lv_obj_set_style_bg_color(b, lv_color_hex(bg), 0);
        lv_obj_set_style_radius(b, 10, 0);
        lv_obj_set_style_shadow_width(b, 0, 0);
        auto* ctx = new AppsRowCtx{this, key, tag};
        lv_obj_add_event_cb(b, _appsRow_cb, LV_EVENT_CLICKED, ctx);
        lv_obj_add_event_cb(b, [](lv_event_t* ev) {
            delete static_cast<AppsRowCtx*>(lv_event_get_user_data(ev));
        }, LV_EVENT_DELETE, ctx);
        lv_obj_t* l = lv_label_create(b);
        lv_label_set_text(l, txt);
        lv_obj_set_style_text_font(l, zh_font_lg(), 0);
        lv_obj_set_style_text_color(l, lv_color_hex(theme::ink_on(bg)), 0);   // 亮底墨字 (浅色主题 track)
        lv_obj_center(l);
    };

    // 行序: Dock 可见序 (序号徽标) 在前, 隐藏候选在后 (oneapp _apps_grouped 同款)
    int y = 4;
    for (size_t i = 0; i < _dock_order.size(); i++) {
        const AppEntry* e = _dockFind(_dock_order[i]);
        if (!e) continue;
        const bool is_tools = (e->key == "tools");
        // 行底条 (可见行 card 底, 隐藏行透明)
        lv_obj_t* row = lv_obj_create(_apps_list);
        lv_obj_set_pos(row, 12, y);
        lv_obj_set_size(row, 876, 54);
        lv_obj_set_style_bg_color(row, lv_color_hex(theme::cur().card[3]), 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(row, 0, 0);
        lv_obj_set_style_radius(row, 12, 0);
        lv_obj_set_style_pad_all(row, 0, 0);
        lv_obj_clear_flag(row, (lv_obj_flag_t)(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));

        char rank_b[16];
        snprintf(rank_b, sizeof(rank_b), "%zu", i + 1);
        lv_obj_t* rk = lv_label_create(row);
        lv_label_set_text(rk, rank_b);
        lv_obj_set_style_text_font(rk, &lv_font_montserrat_24, 0);
        lv_obj_set_style_text_color(rk, lv_color_hex(T_ACCENT()), 0);
        lv_obj_align(rk, LV_ALIGN_LEFT_MID, 18, 0);

        lv_obj_t* nm = lv_label_create(row);
        lv_label_set_text(nm, e->name.c_str());
        lv_obj_set_style_text_font(nm, zh_font_lg(), 0);
        lv_obj_set_style_text_color(nm, lv_color_hex(theme::cur().text_hi), 0);
        lv_obj_align(nm, LV_ALIGN_LEFT_MID, 56, 0);

        if (is_tools) {
            lv_obj_t* lk = lv_label_create(row);
            lv_label_set_text(lk, "固定");
            lv_obj_set_style_text_font(lk, zh_font_sm(), 0);
            lv_obj_set_style_text_color(lk, lv_color_hex(theme::cur().text_dim), 0);
            lv_obj_align(lk, LV_ALIGN_RIGHT_MID, -24, 0);
        } else {
            mk_row_btn("↑", 560, y, 64, T_BTN(), e->key, 0);
            mk_row_btn("↓", 632, y, 64, T_BTN(), e->key, 1);
            mk_row_btn("移出", 720, y, 120, T_WARN(), e->key, 2);
        }
        y += 62;
    }
    for (const auto& c : _cands) {
        bool in = false;
        for (const auto& k : _dock_order)
            if (k == c.key) { in = true; break; }
        if (in) continue;
        mk_row_btn(c.name.c_str(), 12, y, 876 - 248, theme::cur().track, c.key, 2);
        // 隐藏行: 整行宽按钮, 点 = 上 Dock (文案即动作)
        // (名即按钮文字; 满员时回调里 toast 拒绝)
        y += 62;
    }
}

void AppHome::_appsRow_cb(lv_event_t* e)
{
    auto* ctx = static_cast<AppsRowCtx*>(lv_event_get_user_data(e));
    AppHome* self = ctx->home;
    const std::string& key = ctx->key;

    auto in_dock = [&]() {
        for (size_t i = 0; i < self->_dock_order.size(); i++)
            if (self->_dock_order[i] == key) return (int)i;
        return -1;
    };

    if (ctx->tag == 2) {   // 显隐切换
        const int idx = in_dock();
        if (idx >= 0) {
            if (key == "tools") return;   // 恒显示 (UI 上无此按钮, 兜底)
            self->_dock_order.erase(self->_dock_order.begin() + idx);
        } else {
            if ((int)self->_dock_order.size() >= self->DOCK_MAX) return;   // 满员
            // 插到 tools (恒末位) 之前
            if (!self->_dock_order.empty() && self->_dock_order.back() == "tools")
                self->_dock_order.insert(self->_dock_order.end() - 1, key);
            else
                self->_dock_order.push_back(key);
        }
    } else {               // 0=↑ 1=↓: 可见序内相邻对调 (tools 锁末)
        const int idx = in_dock();
        if (idx < 0) return;
        const int j = idx + (ctx->tag == 0 ? -1 : 1);
        if (j < 0 || j >= (int)self->_dock_order.size()) return;
        if (key == "tools" || self->_dock_order[j] == "tools") return;
        std::swap(self->_dock_order[idx], self->_dock_order[j]);
    }
    self->_saveDockCfg();
    self->_rebuildDock();      // 主页 Dock 即时生效 (弹窗在 layer_top 不受影响)
    self->_appsTabRefresh();   // 行序/按钮重排
}

// ─── Network dialog (WiFi tap): WiFi + HA server ────────────────────────────
void AppHome::_openNetworkDialog()
{
    auto* hal = GetHAL();
    lv_obj_t* card = _openModal(820, 540, "网络设置");

    const int LBL_X = 36, FLD_X = 250, FLD_W = 520, ROW_H = 66;
    int y = 86;

    auto mk_label = [&](const char* text, int yy) {
        lv_obj_t* l = lv_label_create(card);
        lv_label_set_text(l, text);
        lv_obj_set_pos(l, LBL_X, yy + 12);
        lv_obj_set_style_text_color(l, lv_color_hex(T_LBL()), 0);
        lv_obj_set_style_text_font(l, zh_font_lg(), 0);
    };
    auto mk_ta = [&](int yy, int w, bool password) -> lv_obj_t* {
        lv_obj_t* ta = lv_textarea_create(card);
        lv_obj_set_pos(ta, FLD_X, yy);
        lv_obj_set_size(ta, w, ROW_H - 10);
        lv_textarea_set_one_line(ta, true);
        lv_textarea_set_password_mode(ta, password);
        lv_obj_set_style_text_font(ta, zh_font_lg(), 0);
        lv_obj_add_event_cb(ta, _netTa_cb, LV_EVENT_ALL, this);
        return ta;
    };

    // WiFi SSID + 扫描
    mk_label("WiFi 名称", y);
    _net_ssid = mk_ta(y, FLD_W - 140, false);
    lv_textarea_set_text(_net_ssid, hal->getConfig("wifi_ssid", "").c_str());
    lv_obj_t* scan = mk_btn(card, "扫描", T_BTN(), 124, ROW_H - 10,
        [](lv_event_t* e) {
            static_cast<AppHome*>(lv_event_get_user_data(e))->_doNetworkScan();
        }, this, theme::cur().text_hi);   // 浅色主题下深字
    lv_obj_set_pos(scan, FLD_X + FLD_W - 124, y);
    y += ROW_H;

    // Scan results dropdown
    mk_label("搜索结果", y);
    _net_ssid_dd = lv_dropdown_create(card);
    lv_obj_set_pos(_net_ssid_dd, FLD_X, y);
    lv_obj_set_size(_net_ssid_dd, FLD_W, ROW_H - 10);
    lv_dropdown_set_options(_net_ssid_dd, "(点扫描)");
    lv_obj_set_style_text_font(_net_ssid_dd, zh_font_lg(), 0);
    lv_obj_add_event_cb(_net_ssid_dd, [](lv_event_t* e) {
        auto* s = static_cast<AppHome*>(lv_event_get_user_data(e));
        char buf[64] = {0};
        lv_dropdown_get_selected_str(s->_net_ssid_dd, buf, sizeof(buf));
        if (buf[0] && buf[0] != '(') lv_textarea_set_text(s->_net_ssid, buf);
    }, LV_EVENT_VALUE_CHANGED, this);
    y += ROW_H;

    // WiFi password
    mk_label("WiFi 密码", y);
    _net_pass = mk_ta(y, FLD_W, true);
    lv_textarea_set_text(_net_pass, hal->getConfig("wifi_pass", "").c_str());
    y += ROW_H;

    // Server host — HA (:8123) + hermes/weather/Claude bridge (:8766/:8770) now
    // all run on the same box, so one field drives both NVS keys.
    // HA token is not entered here — too long for the on-screen keyboard. It
    // falls back to a local, gitignored secrets.h at compile time (or can
    // still be set via NVS "ha_token" some other way); see ha_weather.h.
    mk_label("服务器", y);
    _net_host = mk_ta(y, FLD_W, false);
    lv_textarea_set_text(_net_host, hal->getConfig("ha_host", "").c_str());
    y += ROW_H;

    // Reachy 主机 — Reachy Mini 跑 YRobot FastAPI 服务 (默认 :8042).
    // 独立字段, 因为 Reachy 装在 192.168.1.14, 而 HA/SVC 装在 192.168.1.200/133.
    mk_label("Reachy 主机", y);
    _net_reachy = mk_ta(y, FLD_W, false);
    lv_textarea_set_text(_net_reachy, hal->getConfig("reachy_host", "192.168.1.14").c_str());
    y += ROW_H + 6;

    // Save + status
    lv_obj_t* save = mk_btn(card, "保存并重启", T_ACCENT(), 260, 60,
        [](lv_event_t* e) {
            static_cast<AppHome*>(lv_event_get_user_data(e))->_doNetworkSave();
        }, this);
    lv_obj_set_pos(save, FLD_X, y);

    _net_status = lv_label_create(card);
    lv_label_set_text(_net_status, "");
    lv_obj_set_pos(_net_status, FLD_X + 280, y + 16);
    lv_obj_set_style_text_color(_net_status, lv_color_hex(T_WARN()), 0);
    lv_obj_set_style_text_font(_net_status, zh_font_lg(), 0);

    // On-screen keyboard — child of the backdrop so it floats above the card.
    _net_kb = lv_keyboard_create(_modal);
    lv_obj_set_size(_net_kb, 1280, 300);
    lv_obj_align(_net_kb, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_add_flag(_net_kb, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(_net_kb, _netKb_cb, LV_EVENT_ALL, this);
}

void AppHome::_doNetworkScan()
{
    if (!_net_status) return;
    lv_label_set_text(_net_status, "扫描中…");
    auto aps = GetHAL()->wifiScan();
    if (aps.empty()) {
        lv_dropdown_set_options(_net_ssid_dd, "(未发现网络)");
        lv_label_set_text(_net_status, "未发现网络");
        return;
    }
    std::string opts;
    for (size_t i = 0; i < aps.size(); i++) {
        if (i) opts += "\n";
        opts += aps[i].ssid;
    }
    lv_dropdown_set_options(_net_ssid_dd, opts.c_str());
    lv_dropdown_set_selected(_net_ssid_dd, 0);
    lv_textarea_set_text(_net_ssid, aps[0].ssid.c_str());
    lv_label_set_text(_net_status, "");
}

void AppHome::_doNetworkSave()
{
    auto* hal = GetHAL();
    std::string ssid  = lv_textarea_get_text(_net_ssid);
    std::string pass  = lv_textarea_get_text(_net_pass);
    std::string host  = ha_weather::hostOnly(lv_textarea_get_text(_net_host));
    std::string reachy_host = ha_weather::hostOnly(lv_textarea_get_text(_net_reachy));
    if (ssid.empty()) {
        lv_label_set_text(_net_status, "请填写 WiFi 名称");
        return;
    }
    hal->setConfig("wifi_ssid", ssid);
    hal->setConfig("wifi_pass", pass);
    if (!host.empty()) {
        hal->setConfig("ha_host", host);
        hal->setConfig("svc_host", host);
    }
    if (!reachy_host.empty()) {
        hal->setConfig("reachy_host", reachy_host);
    }
    lv_label_set_text(_net_status, "已保存，正在重启…");
    mclog::tagInfo(_tag, "network saved ssid={} host={} reachy={}, rebooting", ssid, host, reachy_host);
    hal->delay(800);
    hal->reboot();
}

void AppHome::_netTa_cb(lv_event_t* e)
{
    auto* self = static_cast<AppHome*>(lv_event_get_user_data(e));
    lv_obj_t* ta = (lv_obj_t*)lv_event_get_target(e);
    lv_event_code_t code = lv_event_get_code(e);
    if (!self->_net_kb) return;
    if (code == LV_EVENT_FOCUSED) {
        lv_keyboard_set_textarea(self->_net_kb, ta);
        lv_obj_clear_flag(self->_net_kb, LV_OBJ_FLAG_HIDDEN);
        AppVoiceInput::requestVoiceInput(ta, 300);
    } else if (code == LV_EVENT_DEFOCUSED) {
        lv_obj_add_flag(self->_net_kb, LV_OBJ_FLAG_HIDDEN);
        AppVoiceInput::dismissMicButton();
    }
}

void AppHome::_netKb_cb(lv_event_t* e)
{
    auto* self = static_cast<AppHome*>(lv_event_get_user_data(e));
    lv_event_code_t code = lv_event_get_code(e);
    if ((code == LV_EVENT_READY || code == LV_EVENT_CANCEL) && self->_net_kb) {
        lv_obj_add_flag(self->_net_kb, LV_OBJ_FLAG_HIDDEN);
    }
}

// ─── Status-bar click routing + backdrop dismiss ────────────────────────────
void AppHome::_statusClick_cb(lv_event_t* e)
{
    auto* self = static_cast<AppHome*>(lv_event_get_user_data(e));
    if (self->_modal) return;  // one popup at a time
    lv_obj_t* item = (lv_obj_t*)lv_event_get_target(e);
    intptr_t tag = (intptr_t)lv_obj_get_user_data(item);
    if      (tag == 1) self->_openPowerDialog();
    else if (tag == 2) self->_openNetworkDialog();
    else if (tag == 3) self->_openQuickSettings();
    else if (tag == 4) self->_openWeatherDialog();
    else if (tag == 5 && self->_open_email) self->_open_email();
    else if (tag == 6) {   // 收音机后台播放中 → 回收音机页 (Dock 配置无关, 恒按 key 找)
        if (const AppEntry* e = self->_dockFind("radio"))
            mooncake::GetMooncake().openApp(e->app_id);
    }
    else if (tag == 7 && self->_open_yt_cb) {   // 油管后台播放中 → 回油管播放页
        self->_open_yt_cb();
    }
}

void AppHome::_modalBg_cb(lv_event_t* e)
{
    auto* self = static_cast<AppHome*>(lv_event_get_user_data(e));
    // Only a tap on the backdrop itself (not bubbled from a child) dismisses.
    if ((lv_obj_t*)lv_event_get_target(e) == self->_modal) {
        self->_closeModal();
    }
}
