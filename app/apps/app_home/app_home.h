#pragma once
#include <mooncake.h>
#include <lvgl.h>
#include <string>
#include <vector>
#include <functional>
#include <mutex>
#include <atomic>

class AppHome : public mooncake::AppAbility {
public:
    struct AppEntry {
        std::string key;    // dock 配置稳定键 (NVS home_dock; mooncake id 是运行期值)
        std::string name;
        int         app_id;
    };

    AppHome();

    // Called from app_installer after all apps are installed.
    // addApp = 缺省上 Dock 的候选 (install 顺序 = 缺省 Dock 序);
    // addCandidate = 备选池 (缺省不显示, 设置·App Tab 可加入)。
    void addApp(const std::string& key, const std::string& name, int app_id);
    void addCandidate(const std::string& key, const std::string& name, int app_id);

    // Called by child app's close callback — reloads home screen before the
    // child app destroys its own screen objects.
    void restoreScreen();

    // 就地重建主页屏幕（主题切换用）：删旧屏重跑 onOpen。
    void rebuild();

    // Inject the "open email page" callback. The status-bar mail icon needs
    // to (1) open the AppSettings app (if not yet open) and (2) jump straight
    // to its email sub-page — coupling that to AppSettings would create a
    // circular header dependency, so the installer wires the lambda here.
    using OpenEmailCb = std::function<void()>;
    void setOpenEmailHandler(OpenEmailCb cb) { _open_email = std::move(cb); }

    // 提醒/日程卡点击直达日程 app (installer 注入; 2026-12-01, web 未注入=无操作)
    void setOpenScheduleHandler(std::function<void()> cb) { _open_sched_cb = std::move(cb); }

    // 仪表盘轮询的前台门 (2026-12-28): 置位期间 onRunning 不发起仪表盘轮询
    // (OPi 三端点 + oneapp 日程 + 新股/新闻块, 后两者同一个 worker)。屏保盖着、
    // 熄屏、别的 app 在前台时都不拉; 计时不推进 → 恢复可见时若已过期立即补拉。
    // 天气 (15min) 不受影响: 屏保复用主页的天气缓存。
    enum PollHold : int { kHoldScreensaver = 1, kHoldDim = 2 };
    void setPollHold(int hold, bool on)
    {
        int v = _poll_hold.load();
        while (true) {
            int nv = on ? (v | hold) : (v & ~hold);
            if (nv == v || _poll_hold.compare_exchange_weak(v, nv)) break;
        }
    }
    // 油管后台播放 ♪ 图标 (2026-11-06): getter 返回 "YT·标题" 或 "" (同收音机) +
    // 点击直达油管播放页的回调 (installer 注入)
    void setOpenYtHandler(std::function<void()> cb) { _open_yt_cb = std::move(cb); }
    void setYtNowPlayingGetter(std::function<std::string()> g) { _yt_np_getter = std::move(g); }
    void setNowPlayingGetter(std::function<std::string()> g) { _np_getter = std::move(g); }

    // Cached weather (refreshed every 15 min by AppHome's own status bar) —
    // read by AppIdleScreen so it doesn't need its own fetch/cache/timer.
    void getWeather(std::string& temp, std::string& cond)
    {
        std::lock_guard<std::mutex> lk(_weather_mutex);
        temp = _weather_temp;
        cond = _weather_cond;
    }

    void onCreate()  override;
    void onOpen()    override;
    void onRunning() override;
    void onClose()   override;

private:
    // ── 主页 Dock (2026-12-15 oneapp cardputer 同款: 设置·App Tab 配置哪些
    // app 上 Dock + 顺序; NVS home_dock = JSON key 数组, tools 恒末位恒显示) ──
    std::vector<AppEntry> _cands;       // 全部可上 Dock 的候选 (installer 注册)
    std::vector<std::string> _dock_order;  // 当前 Dock 显示的 key 序 (tools 恒尾)
    static constexpr int DOCK_MAX = 8;  // 含 tools; 8 个时按钮 ~130px 四字名放得下
    std::vector<lv_obj_t*> _dock_btns;  // dock 按钮对象 (设置改动 → 局部重建)
    void _loadDockCfg();                // NVS home_dock → _dock_order (净化/缺省)
    void _saveDockCfg();                // _dock_order → NVS
    void _rebuildDock();                // 按 _dock_order 重建底部按钮 (不动弹窗)
    const AppEntry* _dockFind(const std::string& key) const;
    // 设置弹窗「App」Tab (oneapp cardputer 设置·APP 同款交互):
    // 行 = 可见序在前 (↑↓ 相邻对调, tools 锁末) + 隐藏候选在后 (加入/隐藏)
    lv_obj_t* _apps_list = nullptr;     // App Tab 行容器 (每次重排整建)
    void _buildAppsTab(lv_obj_t* page);
    void _appsTabRefresh();
    static void _appsRow_cb(lv_event_t* e);
    lv_obj_t*  _scr          = nullptr;
    int        _child_app_id = -1;

    // Parallel array to dock buttons — stable pointers needed for LVGL event user_data
    struct BtnData { AppHome* home; int app_id; };
    std::vector<BtnData> _btn_data;

    // Hero card on the home screen (orange, video-style, 2026-10-26). It
    // replaces the old top status bar: clock / date / lunar / weather lines
    // plus the wifi / mail / gear icon row at the card bottom.
    // (2026-11-11: 电池显示移除, 用户改用市电供电; 电源弹窗 _openPowerDialog
    // 保留但暂无入口, 定时开关机在齿轮设置里)
    lv_obj_t* _status_time    = nullptr;
    lv_obj_t* _status_date    = nullptr;
    lv_obj_t* _status_lunar   = nullptr;  // 农历 line under the date
    lv_obj_t* _status_wtemp   = nullptr;  // weather temperature (latin font, has °)
    lv_obj_t* _status_wcond   = nullptr;  // weather condition (zh font)
    lv_obj_t* _status_wicon   = nullptr;  // weather condition icon (A8 蒙版, 主题色)
    lv_obj_t* _hero_sent_en   = nullptr;  // 每日一句英文 (hero 天气下方, 2026-10-30)
    lv_obj_t* _hero_sent_cn   = nullptr;  // 每日一句中文
    lv_obj_t* _status_wifi    = nullptr;
    uint32_t  _last_status_ms = 0;
    uint32_t  _last_weather_ms = 0;

    lv_obj_t* _status_tools   = nullptr;  // gear/quick-settings icon
    lv_obj_t* _status_email   = nullptr;
    lv_obj_t* _np_lbl         = nullptr;  // 收音机后台播放中 ♪ 图标 (点按回收音机)
    lv_obj_t* _np_yt_lbl      = nullptr;  // 油管后台播放中 ♪YT 图标 (点按回油管播放页)
    uint32_t   _last_blink_ms = 0;    // 邮件图标闪烁相位
    bool       _mail_blink_on = true;  // mail icon (left of wifi), only visible when unread>0
    OpenEmailCb _open_email;              // tap handler: jump into settings email sub-page
    std::function<std::string()> _np_getter;  // 收音机播放状态 (installer 注入)
    std::function<std::string()> _yt_np_getter;   // 油管播放状态 (installer 注入)
    std::function<void()> _open_yt_cb;            // ♪YT 点击 → 油管播放页

    // Weather is fetched asynchronously (home has no HA client of its own), so a
    // worker thread only writes these strings; onRunning copies them to labels.
    std::string _weather_temp;
    std::string _weather_cond;
    int         _weather_icon = -1;   // wx_icon::Id; -1 = 尚无数据 (图标隐藏)
    std::mutex  _weather_mutex;
    void _fetch_weather();

    // Home dashboard, all fed by the hermes service on svc_host:8766. Right
    // column above the app buttons: 3 video-style list rows (GLM / DeepSeek /
    // Apple 提醒日程 via /agenda) + a wide OrangePi card (/system/status,
    // 3x2 module grid with threshold-colored bars, 参考 Mac 的
    // orange-pi.widget). Same pattern as the weather: a detached worker
    // writes strings/struct, onRunning copies them to widgets.
    lv_obj_t*  _dash_scroll = nullptr;  // 右列滚动容器 (5 卡)
    lv_obj_t*  _dash_sent_en = nullptr;  // AI 新闻轮播·标题行 (原每日一句卡;
                                         // 底部日期副行 2026-10-31 按用户要求移除)
    lv_obj_t*  _ipo_lbl = nullptr;     // 新股申购行 (hero, 无新股隐藏)
    lv_obj_t*  _hero_div = nullptr;    // hero 分隔线 (新股行对齐锚点)
    lv_obj_t*  _dash_glm = nullptr;
    lv_obj_t*  _dash_glm2 = nullptr;   // GLM 第二行: 重置时间 (5H/7D)
    lv_obj_t*  _dash_ds  = nullptr;
    lv_obj_t*  _dash_ag1 = nullptr;
    lv_obj_t*  _dash_ag2 = nullptr;
    std::function<void()> _open_sched_cb;     // 提醒/日程卡点击 → 打开日程 app (installer 注入)
    uint32_t   _last_dash_ms = 0;
    std::atomic<int>     _poll_hold{0};        // 见 setPollHold
    std::atomic<uint32_t> _last_sched_ms{0};   // 日程卡上次拉取 (worker 里 5min 节流)
    std::string _dash_glm_txt, _dash_glm2_txt, _dash_ds_txt, _dash_ag1_txt, _dash_ag2_txt;
    std::string _dash_sent_en_txt;
    std::string _hero_sent_en_txt, _hero_sent_cn_txt;  // hero 每日一句 (独立于轮播数据源)
    // 轮播: 新闻多源条目 (2026-11-05 起 /news/feeds 按设置选源轮转交错,
    // 默认 {"ai"} 与旧 /news/ai 纯 AI 行为一致; guarded by _dash_mutex)
    // cat/title/desc 三字段供轮播行与长按详情弹窗共用; ts = 单条发稿时间 (仅东财页有,
    // RSS 条目为空 → 弹窗 meta 行回落整源 fetched 时间)
    struct CarItem { std::string cat, title, desc, ts; };
    std::vector<CarItem> _carousel, _news_items;
    std::string _news_date;              // 数据源 fetched ("MM-DD HH:MM", 弹窗 meta 行)
    int      _car_idx = 0;
    uint32_t _car_ms  = 0;
    std::atomic<bool> _news_dirty{false};   // 新闻 app 改源 → 轮播立即重拉 (设置弹窗 chips 已撤)
    std::string _ipo_txt = "\x01";     // \x01=未拉取哨兵 (空串=确认无新股)
    int _sent_offset = 0;   // 每日一句偏移 (点击换句累计, 轮询沿用)

    // 新闻卡第二页 (2027-01-01, oneapp 主页卡同款): _news_page 0=RSS 轮播 (原行为,
    // 默认页) / 1=东方财富 7x24 快讯 (news_em 直连, 90s 缓存)。卡上左右拨动切页
    // (PRESSED/RELEASED 位移判定 |dx|≥60 且 ≥2|dy| — 不用 LV_EVENT_GESTURE, 竖滚容器
    // claim 后 GESTURE 不发; 收尾 click 由 _news_swiped 吞掉); 短按推进当前页下一条;
    // 长按详情弹窗显示当前页条目; 10s 轮换按页各走各下标。右上角两枚圆点 = 页码。
    int                 _news_page    = 0;
    int                 _em_idx       = 0;
    bool                _em_tried     = false;   // 首次抓取已尝试 (区分「加载中」/「暂不可用」)
    std::atomic<bool>   _em_dirty{false};        // worker 写入 _em_items 后置位 → onRunning 重应用
    std::vector<CarItem> _em_items;              // guarded by _dash_mutex
    std::string         _em_date;                // 东财最近成功抓取时间 ("MM-dd HH:MM")
    lv_obj_t*           _news_card = nullptr;
    lv_obj_t*           _news_dots[2] = {nullptr, nullptr};
    bool                _news_swiped = false;
    int                 _news_press_x = 0, _news_press_y = 0;   // 卡上按压起点 (RELEASED 算横拨位移)

    struct OpiModule { lv_obj_t* val = nullptr; lv_obj_t* bar = nullptr; };
    OpiModule  _opi_mod[3] = {};    // CPU / 内存 / 交换 (2026-12-15 负载/磁盘移除)
    lv_obj_t*  _opi_uptime = nullptr;
    lv_obj_t*  _opi_ip     = nullptr;
    lv_obj_t*  _opi_temp   = nullptr;  // "48℃"
    lv_obj_t*  _opi_dot    = nullptr;  // header 状态点

    struct OpiData {
        bool ok = false;
        std::string ip, uptime;
        double cpu = 0;
        double mem_pct = 0, swap_pct = 0, temp = 0;
        int mem_used_a = 0, mem_tot_a = 0;  // GB×10, 保留 1 位小数
        int fan_rpm = -1;                   // -1 = 无风扇数据(被动)
    };
    OpiData    _opi;                  // guarded by _dash_mutex
    std::mutex  _dash_mutex;
    void _fetch_dashboard();
    void _carouselNext(lv_obj_t* card);   // 轮播: 闪环 + 推进下一条 (短按/定时; 按当前页)
    void _applyCarousel();                // 当前轮播条目 → 卡片标签 (LVGL 线程)
    void _openNewsDialog();               // 新闻卡长按: 当前条目详情弹窗 (car-dash 同款)
    void _newsPageSet(int page);          // 新闻卡切页: 圆点 + 重应用文字 (拨动/入口)
    void _newsApplyDots();                // 圆点配色随 _news_page (LVGL 线程)
    void _fetchEm();                      // 东财 7x24 worker (60s 轮询/首切页触发; 在途去重)
    void _sentenceNext();                 // hero 每日一句: offset+1 轻量重拉 (长按)
    void _layoutHeroSentence();           // hero 每日一句落位: 长句下移避让天气图标 (放得下才移)
    void _updateOpiWidgets();  // 把 _opi 刷进右缘 OPi 卡; 调用方需已持有 _dash_mutex

    // Weather detail popup (tap the status-bar weather). _fetch_weather()
    // fills _wx_text (Open-Meteo 直连, 2026-11-15 起; 旧 HA 实体链路已删);
    // onRunning copies it into the _wx_body label once _wx_ready flips.
    lv_obj_t*         _wx_body  = nullptr;
    std::string       _wx_text;
    std::string       _wx_shown;   // 弹窗当前显示的内容 (丝滑: 重开直接上次的, 后台刷新)
    std::atomic<bool> _wx_ready{false};
    void _openWeatherDialog();

    static void _btn_event_cb(lv_event_t* e);

    // ── Status-bar quick-access popups ──────────────────────────────────────────
    // A modal popup lives on lv_layer_top() so it covers the whole screen. Only
    // one is open at a time; _modal is its backdrop (nullptr when none).
    lv_obj_t* _modal      = nullptr;
    lv_obj_t* _qs_vol_lbl = nullptr;  // quick-settings volume %
    lv_obj_t* _qs_brt_lbl = nullptr;  // quick-settings brightness %
    lv_obj_t* _qs_theme_lbl = nullptr; // quick-settings theme-cycle button
    lv_obj_t* _qs_ss_chk  = nullptr;  // quick-settings 屏保 checkbox (NVS screensaver_en)
    lv_obj_t* _qs_ss_dd   = nullptr;  // quick-settings 闲置超时下拉 (NVS screensaver_min)
    lv_obj_t* _qs_ps_chk  = nullptr;  // quick-settings 定时开关机 checkbox (NVS psched_en)
    lv_obj_t* _qs_ps_off_dd = nullptr; // quick-settings 关机时间下拉 (NVS psched_off)
    lv_obj_t* _qs_ps_on_dd  = nullptr; // quick-settings 开机时间下拉 (NVS psched_on)
    lv_obj_t* _qs_tab_btns[3] = {nullptr, nullptr, nullptr}; // quick-settings Tab 按钮 (系统/App/账户)
    lv_obj_t* _qs_tab_sys  = nullptr; // quick-settings 系统 Tab 内容容器
    lv_obj_t* _qs_tab_apps = nullptr; // quick-settings App Tab 内容容器 (主页 Dock 配置)
    lv_obj_t* _qs_tab_acct = nullptr; // quick-settings 账户 Tab 内容容器 (NotesAccountPanel)
    int       _qs_tab      = 0;       // 当前 Tab (theme 切换 rebuild 重开后恢复)
    lv_obj_t* _net_ssid   = nullptr;  // network dialog: SSID textarea
    lv_obj_t* _net_pass   = nullptr;  // network dialog: password textarea
    lv_obj_t* _net_host   = nullptr;  // network dialog: server host textarea (writes both ha_host + svc_host)
    lv_obj_t* _net_reachy = nullptr;  // network dialog: Reachy 主机 textarea (NVS reachy_host)
    lv_obj_t* _net_ssid_dd = nullptr; // network dialog: scan-result dropdown
    lv_obj_t* _net_kb     = nullptr;  // network dialog: on-screen keyboard
    lv_obj_t* _net_status = nullptr;  // network dialog: status line

    void _closeModal();
    lv_obj_t* _openModal(int card_w, int card_h, const char* title);
    void _openPowerDialog();
    void _openQuickSettings();
    void _setQsTab(int i);                                      // 系统/App/账户 Tab 切换
    void _openNetworkDialog();

    void _doNetworkScan();
    void _doNetworkSave();

    static void _statusClick_cb(lv_event_t* e);  // routes by user_data tag
    static void _modalBg_cb(lv_event_t* e);
    static void _qsVol_cb(lv_event_t* e);
    static void _qsBrt_cb(lv_event_t* e);
    static void _qsTab_cb(lv_event_t* e);     // 系统/账户 Tab 按钮
    static void _qsTheme_cb(lv_event_t* e);   // theme::cycle() + rebuild
    static void _qsSs_chk_cb(lv_event_t* e);  // 屏保开关 → NVS screensaver_en
    static void _qsSs_dd_cb(lv_event_t* e);   // 闲置超时下拉 → NVS screensaver_min
    static void _qsPs_chk_cb(lv_event_t* e);  // 定时开关机 → NVS psched_en
    static void _qsPs_dd_cb(lv_event_t* e);   // 关机/开机时间下拉 → NVS psched_off / psched_on
    void _refreshThemeBtn();                   // 按钮文字 ← 当前主题名
    static void _netTa_cb(lv_event_t* e);
    static void _netKb_cb(lv_event_t* e);
};
