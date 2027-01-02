#include "app_stocks.h"
#include "../utils/cbin_fonts.h"
#include "../utils/theme/theme.h"
#include <cstdlib>              // malloc/free (两平台统一; 设备
                                // SPIRAM_USE_MALLOC=y, >16KB 自动落 PSRAM)
#include "stock_market_hours.h"
#include "../app_home/ipo_direct.h"   // 新股申购直连东财 (跑马灯段; 与主页共享 30 分钟缓存)
#include "../utils/news/news_rss.h"   // UA 常量 (东财直连带浏览器 UA 不带 Referer)
#include <mooncake_log.h>
#include <hal/hal.h>
#include <nlohmann/json.hpp>
#include "../utils/psram_json.h"
#include <cstdio>
#include <cstring>
#include <cctype>
#include <cmath>
#include <algorithm>
#include <thread>
#include <chrono>
#include <ctime>

#ifndef PLATFORM_BUILD_DESKTOP
#include <esp_log.h>
#include <esp_timer.h>
#endif

// 东财妙想 API-KEY 编译期兜底 (secrets.h 本地 gitignored; NVS em_apikey 优先)
#if __has_include("secrets.h") && !defined(PLATFORM_BUILD_DESKTOP)
#include "secrets.h"
#else
inline const char* LOCAL_EM_APIKEY = "";
#endif

static const char* TAG = "stocks";

// ── 全覆盖中文字体 (与 app_ha/view, app_settings 一致) ────────────────────────
//   stock_row_font() 36px (标题/表头/数据行), zh_font_sm() 20px (状态/按钮).
//   股票字体只包含表格常用字符，未知股票名自动回退到 30px 全字库。
//   30px 是固件内嵌 cbin blob; 20px 从 assets 分区 mmap 原址加载
//   (pack_assets.py 打包); 桌面回退到链接进来的 20px C 数组字体.
#ifndef PLATFORM_BUILD_DESKTOP
#include <cbin_font.h>
#include "../utils/assets/assets_partition.h"
static const lv_font_t* zh_font_lg()
{
    static lv_font_t* f = cbin_fonts::zh30();
    return f;
}
static const lv_font_t* zh_font_sm()
{
    static lv_font_t* f = []() -> lv_font_t* {
        const uint8_t* p = assets_part::find("font_zh_20");
        return p ? cbin_font_create(const_cast<uint8_t*>(p)) : nullptr;
    }();
    return f;
}
static const lv_font_t* zh_font_md()
{
    static lv_font_t* f = []() -> lv_font_t* {
        const uint8_t* p = assets_part::find("font_zh_24");
        return p ? cbin_font_create(const_cast<uint8_t*>(p)) : nullptr;
    }();
    return f;
}
#elif defined(PLATFORM_BUILD_WEB)
// web: 三档 cbin 与真机逐字节一致 (资产镜像)
#include "web_fonts.h"
static const lv_font_t* zh_font_lg() { return webui::font_30(); }
static const lv_font_t* zh_font_sm() { return webui::font_20(); }
static const lv_font_t* zh_font_md() { return webui::font_24(); }
#else
extern "C" const lv_font_t font_puhui_20_4;
static const lv_font_t* zh_font_lg() { return &font_puhui_20_4; }
static const lv_font_t* zh_font_sm() { return &font_puhui_20_4; }
static const lv_font_t* zh_font_md() { return &font_puhui_20_4; }
#endif

extern "C" const lv_font_t font_stocks_36;
// 颜色线性插值: t=0 → a, t=1 → b (指数卡/自选股卡渐变共用)
static uint32_t lerp_color(uint32_t a, uint32_t b, float t)
{
    if (t < 0) t = 0;
    if (t > 1) t = 1;
    const int ar = (a >> 16) & 0xFF, ag = (a >> 8) & 0xFF, ab = a & 0xFF;
    const int br = (b >> 16) & 0xFF, bg_ = (b >> 8) & 0xFF, bb = b & 0xFF;
    return ((uint32_t)(ar + (br - ar) * t) << 16) |
           ((uint32_t)(ag + (bg_ - ag) * t) << 8) |
           (uint32_t)(ab + (bb - ab) * t);
}

static const lv_font_t* stock_row_font()
{
    static lv_font_t font = []() {
        lv_font_t copy = font_stocks_36;
        copy.fallback = zh_font_lg();
        return copy;
    }();
    return &font;
}

// 走势图画布: 全屏弹窗 (1280x720), 顶部两行 = 8 周期页签行 (y8) + 标题/指标行
// (y62), 画布从 y=104 铺满其余 (oneapp chart-modal 8 页签同款布局)
static constexpr int CHART_W   = 1280;
static constexpr int CHART_TOP = 104;
static constexpr int CHART_H   = 720 - CHART_TOP;

// 价格位数 (oneapp finFmt 同款): ≥1万 取整, ≥千 1 位小数, 其余 2 位
static std::string fin_fmt(double v)
{
    if (!(v > 0)) return "--";
    char b[32];
    if (v >= 10000)      snprintf(b, sizeof b, "%.0f", v);
    else if (v >= 1000)  snprintf(b, sizeof b, "%.1f", v);
    else                 snprintf(b, sizeof b, "%.2f", v);
    return b;
}

// K线时间标签 (oneapp kDt 同款): 分钟 '202612151430'→'12/15 14:30';
// 日/周 '2026-12-15'→'26-12-15'; 月 '2026-12'→'26-12'
static std::string kdt_label(const std::string& d)
{
    if (d.size() == 12)
        return d.substr(4, 2) + "/" + d.substr(6, 2) + " " +
               d.substr(8, 2) + ":" + d.substr(10, 2);
    if (d.size() >= 7) return d.substr(2);
    return d;
}

// 量标签 (oneapp crossVol 同款): ≥1亿 亿, ≥1万 万, 其余取整;
// 不缀单位 —— A股手·港美股股, 各市场口径不一
static std::string fin_vol(double v)
{
    if (!(v > 0)) return "--";
    char b[32];
    if (v >= 1e8)      snprintf(b, sizeof b, "%.2f亿", v / 1e8);
    else if (v >= 1e4) snprintf(b, sizeof b, "%.2f万", v / 1e4);
    else               snprintf(b, sizeof b, "%.0f", v);
    return b;
}

// 单调毫秒时钟 (两平台通用)
static int64_t mono_ms()
{
#ifdef PLATFORM_BUILD_DESKTOP
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
#else
    return (int64_t)(esp_timer_get_time() / 1000);
#endif
}

// ════════════════════════════════════════════════════════════════════════════
//  自选股本地列表 (2026-11-15 去 OrangePi, oneapp 同款)
//  列表存 NVS (设备自己维护), 行情/名字都从腾讯直连取; 比特币 gate.io 直连.
// ════════════════════════════════════════════════════════════════════════════
namespace {
constexpr const char* kWatchNvsKey = "stocks_watch";   // NVS key ≤15 字符
constexpr const char* kEmKeyNvs    = "em_apikey";      // 东财妙想 API-KEY
constexpr const char* kEmGetUrl =
    "https://mkapi2.dfcfs.com/finskillshub/api/claw/self-select/get";
constexpr const char* kEmManageUrl =
    "https://mkapi2.dfcfs.com/finskillshub/api/claw/self-select/manage";
constexpr const char* kEmUa =
    "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36"
    " (KHTML, like Gecko) Chrome/120.0 Safari/537.36 ONEAPP/1.0";

// 首次启动种子 = 迁移前 Pi 上 /api/stocks/portfolio 的 14 只,
// 用户的列表原样保留; 之后增删都在设备上做 (NVS)。
struct WatchSeedDef { const char* qt; const char* name; };
constexpr WatchSeedDef kWatchSeed[] = {
    {"sz002027", "分众传媒"}, {"sz002714", "牧原股份"}, {"sh603992", "松霖科技"},
    {"sh600660", "福耀玻璃"}, {"sh603501", "豪威集团"}, {"sz300760", "迈瑞医疗"},
    {"sh600900", "长江电力"}, {"sz002050", "三花智控"}, {"sh601985", "中国核电"},
    {"sh688018", "乐鑫科技"}, {"sz002594", "比亚迪"},   {"sz300750", "宁德时代"},
    {"sh600309", "万华化学"}, {"sz300413", "芒果超媒"},
};

std::string trim_copy(std::string s)
{
    const size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return "";
    const size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

// 输入 → qt 代码 (幂等); 无效返回空. 规则与 oneapp norm_stock_code 一致:
// sh/sz/bj + 6 位原样; 裸 6 位按首位补 (5/6/9→sh, 4/8→bj, 其余→sz).
std::string norm_watch_code(const std::string& raw)
{
    std::string s = trim_copy(raw);
    for (auto& c : s) c = (char)tolower((unsigned char)c);
    auto is_digits = [](const std::string& d) {
        if (d.size() != 6) return false;
        for (char c : d)
            if (c < '0' || c > '9') return false;
        return true;
    };
    if (s.size() == 8 && (s.rfind("sh", 0) == 0 || s.rfind("sz", 0) == 0 ||
                          s.rfind("bj", 0) == 0) && is_digits(s.substr(2)))
        return s;
    if (!is_digits(s)) return "";
    const char c0 = s[0];
    const char* pre = (c0 == '5' || c0 == '6' || c0 == '9') ? "sh"
                    : (c0 == '4' || c0 == '8') ? "bj" : "sz";
    return std::string(pre) + s;
}

// qt 代码 → 裸 6 位 (卡片标题/占位名用)
std::string bare_code(const std::string& qt)
{
    return qt.size() > 2 ? qt.substr(2) : qt;
}

// lv_async_call 的删除自选上下文 (回调不能捕获, 只能带堆指针)
struct WatchDelCtx {
    AppStocks*  app;
    std::string code;
};
}  // namespace


// 7 列的水平像素布局 (1280 宽屏). 代码/名称/现价/涨跌幅/涨跌额/换手率/量比.

// ════════════════════════════════════════════════════════════════════════════
//  生命周期
// ════════════════════════════════════════════════════════════════════════════
AppStocks::AppStocks()
{
    setAppInfo().name = "行情";
}

void AppStocks::onCreate()
{
    mclog::tagInfo(TAG, "created");
    // 启动即把编译期 secrets.h 的东财 KEY 落到 NVS (用户要求"保存到设备"),
    // 不必等第一次打开 app; NVS 已有则不动 (界面里改过的优先).
    const std::string em_now = GetHAL()->getConfig(kEmKeyNvs, "");
    mclog::tagInfo(TAG, "em key: nvs={}B default={}B", em_now.size(),
                   strlen(LOCAL_EM_APIKEY));
    if (LOCAL_EM_APIKEY[0] != '\0' && em_now.empty()) {
        GetHAL()->setConfig(kEmKeyNvs, LOCAL_EM_APIKEY);
        mclog::tagInfo(TAG, "em apikey seeded from secrets.h");
    }
}

void AppStocks::onOpen()
{
    mclog::tagInfo(TAG, "opened");
    if (_scr) _destroyUi();  // 幂等: 清掉上次遗留的 UI (后台收尾后重开)
    _app_open.store(true);
    // 前台独占屏保 (radio/player/gallery 同款): 行情页盯盘期间完全不进屏保
    // (不弹照片/时钟遮盖, 也不熄屏)
    if (_block) _block(true);
    _loadWatch();                       // 本地自选股 (NVS)
    _kvPullWatchAsync();                // noteserver KV 拉 (云端优先; 未登录静默跳过)
    _rebuildItemsFromWatch();           // 先出名单, 行情到了再覆盖
    _buildUi();
    _refreshUiFromItems();              // 无行情时卡片也显示股票名 + "--"
    _fetchStocksAsync();                // 首次拉取 (直连腾讯)
    _fetchIndicesAsync();               // 跑马灯/指数页数据 (打开即拉, 15s 常驻)
    _fetchIpoAsync();                   // 新股段 (30 分钟缓存, 与主页共享)
}

void AppStocks::onRunning()
{
    if (_chart_ready.exchange(false)) {
        _applyCharts();
    }
    if (_index_ready.exchange(false)) {
        _applyIndices();
    }
    if (_commod_ready.exchange(false)) {
        _applyCommods();
    }
    if (_quotes_ready.exchange(false)) {
        _refreshUiFromItems();          // worker 已重建 _items
    }
    if (_name_ready.exchange(false)) {
        _refreshUiFromItems();          // 异步补的名字到位
    }
    if (_em_ready.exchange(false)) {
        _applyEmResult();               // 东财同步结果 (toast + 刷新)
    }
    if (_em_add_ready.exchange(false)) {
        _applyEmAddResult();            // 单只推送东财结果 (toast)
    }
    if (_ipo_ready.exchange(false)) {
        LvglLockGuard lock;
        _rebuildTicker();               // 新股段到位 → 跑马灯重排 (调用点须持锁)
    }
    if (_kv_watch_ready.exchange(false)) {
        _applyKvWatch();                // noteserver KV 云端列表 → 采纳 (云端优先)
    }
    // 指数 15s 常驻刷新 (oneapp idxTimer 同款; 底部跑马灯在自选页也要活,
    // 不再只在指数页前台拉)
    if (_scr && lv_screen_active() == _scr) {
        if (_last_index_ms == 0 || mono_ms() - _last_index_ms >= INDEX_INTERVAL_MS) {
            _last_index_ms = mono_ms();
            _fetchIndicesAsync();
        }
        // 商品页在前台时 30s 刷新 (oneapp cmdTimer 同款; 外盘全天交易, 无需交易时段判断)
        if (_page == 2) {
            if (_last_commod_ms == 0 || mono_ms() - _last_commod_ms >= CMD_INTERVAL_MS) {
                _last_commod_ms = mono_ms();
                _fetchCommodAsync();
            }
        }
        // 情绪页可见时 60s 一拉 (oneapp emoTick 同款). 收盘后数据不变, 周期拉取
        // 只在 A 股交易时段; 盘外仅「还没拿到过/上次失败」时重试 (首次进入在
        // _setPage 无条件拉). 榜单 15s 同规则.
        const bool ashare_open =
            stocks_refresh::isAshareTradingTime(std::time(nullptr));
        if (_page == 3) {
            if (_last_emo_ms == 0 || mono_ms() - _last_emo_ms >= EMO_INTERVAL_MS) {
                _last_emo_ms = mono_ms();
                if (ashare_open || _emo_fail) _fetchEmoAsync();
            }
        }
        if (_page >= 4) {
            const int k = _page - 4;
            if (_last_rank_ms[k] == 0 || mono_ms() - _last_rank_ms[k] >= RANK_INTERVAL_MS) {
                _last_rank_ms[k] = mono_ms();
                if (ashare_open || (_rank_fail_mask.load() & (1 << k))) _fetchRankAsync(k);
            }
        }
        // noteserver KV 自选 2min 周期拉 (oneapp kvPullAll 周期同款): 常驻行情页
        // 也能看到 ZERO/网页 oneapp 侧的新增/删除; 水位守卫在 pull worker
        if (_last_kv_pull_ms == 0 || mono_ms() - _last_kv_pull_ms >= KV_PULL_INTERVAL_MS) {
            _last_kv_pull_ms = mono_ms();
            _kvPullWatchAsync();
        }
    }
    // 情绪/榜单 worker 完成 → UI 线程消费 (worker 已写好模型, 这里只重绘)
    if (_emo_ready.exchange(false)) {
        _applyEmo();
    }
    int rmask = _rank_ready_mask.exchange(0);
    for (int k = 0; k < RANK_PAGE_N; k++)
        if (rmask & (1 << k)) _applyRank(k);
    // mooncake 给每个已装 app 每轮都调 onRunning, 且 openApp(其他) 不会把本 app
    // 切到 GoClose → onClose 永不触发. 所以这里自己判断是否还在前台 (LVGL 活动屏
    // 是不是本 app 的 _scr). 一旦被切到后台 (上拨返回 / 唤醒词 / 屏保 等任何方式)
    // 就收尾拆 UI. 重新打开时 onOpen 会重建.
    bool foreground = (_scr != nullptr && lv_screen_active() == _scr);
    if (!foreground) {
        if (_app_open.load()) {   // 刚从前台被切走 → 收尾一次
            mclog::tagInfo(TAG, "lost foreground, cleaning up");
            if (_block) _block(false);   // 失焦恢复常规屏保语义 (onOpen 配对)
            _teardownHardware();
            _destroyUi();
        }
        return;
    }

    // App 打开时已经无条件拉取一次；周期刷新只在 A 股交易时段执行。
    if (!stocks_refresh::isAshareTradingTime(std::time(nullptr))) return;

    int64_t last;
    {
        std::lock_guard<std::mutex> lk(_items_mu);
        last = _last_fetch_ms;
    }
    if (last != 0 && (mono_ms() - last) >= FETCH_INTERVAL_MS) {
        _fetchStocksAsync();
    }
}

void AppStocks::onClose()
{
    // 主页入口型关闭 (app_timer 同款顺序): 先 _close_cb 切回主页屏, 再拆
    // 钩子/删屏 —— 删的 _scr 已不是活动屏, 无 "active screen deleted" 悬垂。
    mclog::tagInfo(TAG, "closed");
    if (_block) _block(false);   // 前台独占解除 (onOpen 配对; AppIdleScreen 侧会重置闲置计时)
    _teardownHardware();
    if (_close_cb) _close_cb();
    _destroyUi();
}

// 退出唯一出口 (上拨). 2026-11-05 起金融是主页入口: 走 mooncake close() →
// onClose (收尾 + 回主页 + 拆 UI/手势钩子)。旧版这里只 _teardownHardware +
// openApp(工具页), 不拆 UI —— 而 _teardownHardware 先把 _app_open 置 false,
// onRunning 的失焦收尾分支因此也跳过 _destroyUi, 手势钩子永久残留, 在工具页
// 上拨时反复 openApp(工具页) 致工具页无法退出 (用户实锤)。
void AppStocks::_requestClose()
{
    _teardownHardware();
    close();
}

// 上拨退出去重: GESTURE (拨动中途) 与 RELEASED 位移 (抬起) 双轨都会对同一次
// 上拨命中, 500ms 内只认第一次 —— 连续两次 _requestClose 会在关闭过程中再调
// close()/openApp, 把 mooncake 状态机搞乱 (2026-10-27 实锤: 上拨退出失效).
void AppStocks::_requestExitOnce()
{
    const int64_t now = mono_ms();
    if (now - _last_exit_ms < 500) return;
    _last_exit_ms = now;
    _requestClose();
}

void AppStocks::_teardownHardware()
{
    // 2026-11-08 LED ticker/PORT A 仲裁随灯阵功能一并移除, 只剩关门:
    // 在途 fetch worker 完成后不会再碰已拆 UI.
    _app_open.store(false);
}

// 指数卡片点按 → 走势图 (oneapp ENTER 同款; 行情未到时标题只带名称+代码)
void AppStocks::_openIndexChart(int i)
{
    // 标题固定部分只放名称+代码; 现价/涨跌/指标由 worker 从 qt 节点取, 进跑马灯
    char title[160];
    std::snprintf(title, sizeof(title), "%s  %s",
                  kIndices[i].name, kIndices[i].tencent);
    // ifzq 代码映射: qt 的 r_hkHSI → hkHSI (去 r_ 前缀), 其余原样
    std::string tencent = kIndices[i].tencent;
    if (tencent.rfind("r_", 0) == 0) tencent.erase(0, 2);
    _openChart(title, tencent);
}

// 按需创建卡位到滚动容器 (n = 目标数量). 只增不减, 多余卡位在刷新时隐藏.
void AppStocks::_ensureCards(int n)
{
    LvglLockGuard lock;
    if (!_stocks_scroll) return;
    if (n > MAX_CARDS) n = MAX_CARDS;
    const int before = (int)_cards.size();
    for (int i = (int)_cards.size(); i < n; i++) {
        // 股票卡位从 0 起; 两个 action tile 排在所有股票之后
        const int slot = i;
        const int col = slot % GRID_COLS, row = slot / GRID_COLS;
        lv_obj_t* card = lv_obj_create(_stocks_scroll);
        lv_obj_set_size(card, CARD_W, CARD_H);
        lv_obj_set_pos(card, GRID_X0 + col * (CARD_W + GRID_GAP),
                       28 + row * (CARD_H + GRID_GAP));
        lv_obj_set_style_bg_color(card, lv_color_hex(C_HEADER()), 0);
        lv_obj_set_style_radius(card, 18, 0);
        lv_obj_set_style_border_width(card, 0, 0);
        lv_obj_set_style_pad_all(card, 0, 0);
        lv_obj_set_style_shadow_width(card, 0, 0);
        lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_user_data(card, (void*)(intptr_t)-1);   // 尚未绑定数据
        // 交互对齐 oneapp (2026-12-15): 点卡开走势图 (oneapp ENTER), 长按
        // 0.5s 进删除确认态 (oneapp finDelTimer 同款: 红描边, 再点同一张卡
        // 确认删, 点其它卡取消; _del_suppress 吃掉长按抬起时的 CLICKED).
        // indev 长按阈值在 _installSwipeGesture 设 500ms.
        lv_obj_add_event_cb(card, [](lv_event_t* e) {
            auto* self = static_cast<AppStocks*>(lv_event_get_user_data(e));
            lv_obj_t* card = lv_event_get_current_target_obj(e);
            if (self->_del_suppress) { self->_del_suppress = false; return; }
            const int idx = (int)(intptr_t)lv_obj_get_user_data(card);
            // 翻页拨动的抬起落卡会被当 CLICKED → 位移判据排除 (与 _showDetail 同款)
            if (lv_indev_t* indev = lv_indev_active()) {
                lv_point_t p;
                lv_indev_get_point(indev, &p);
                const int dx = p.x - self->_touch_start.x;
                const int dy = p.y - self->_touch_start.y;
                if (abs(dx) > 90 && abs(dx) > abs(dy) * 2) return;
            }
            if (self->_del_pending_card == card) {   // 再点同一张卡 → 确认删除
                std::string code;
                {
                    std::lock_guard<std::mutex> lk(self->_items_mu);
                    if (idx >= 0 && idx < (int)self->_items.size())
                        code = self->_items[idx].code;
                }
                self->_clearDelPending();
                if (!code.empty()) {
                    auto* ctx = new WatchDelCtx{self, code};
                    lv_async_call([](void* u) {
                        auto* c = static_cast<WatchDelCtx*>(u);
                        if (c->app->_scr) c->app->_deleteWatchItem(c->code);
                        delete c;
                    }, ctx);
                }
                return;
            }
            self->_clearDelPending();
            self->_showDetail(idx);
        }, LV_EVENT_CLICKED, this);
        lv_obj_add_event_cb(card, [](lv_event_t* e) {
            auto* self = static_cast<AppStocks*>(lv_event_get_user_data(e));
            lv_obj_t* card = lv_event_get_current_target_obj(e);
            const int idx = (int)(intptr_t)lv_obj_get_user_data(card);
            std::string name;
            {
                std::lock_guard<std::mutex> lk(self->_items_mu);
                if (idx < 0 || idx >= (int)self->_items.size()) return;
                name = self->_items[idx].name;
            }
            self->_clearDelPending();
            self->_del_pending_card = card;
            self->_del_pending_idx = idx;
            self->_del_suppress = true;
            lv_obj_set_style_outline_color(card, lv_color_hex(self->C_UP()), 0);
            lv_obj_set_style_outline_width(card, 6, 0);
            self->_toast("再点一次删除「" + name + "」", self->C_UP());
        }, LV_EVENT_LONG_PRESSED, this);

        lv_obj_t* name = lv_label_create(card);
        lv_label_set_text(name, "--");
        lv_obj_set_style_text_font(name, zh_font_lg(), 0);
        lv_obj_set_style_text_color(name, lv_color_hex(C_TEXT()), 0);
        lv_obj_align(name, LV_ALIGN_TOP_MID, 0, 14);

        lv_obj_t* price = lv_label_create(card);
        lv_label_set_text(price, "--");
        lv_obj_set_style_text_font(price, &lv_font_montserrat_38, 0);
        lv_obj_set_style_text_color(price, lv_color_hex(C_TEXT()), 0);
        lv_obj_align(price, LV_ALIGN_TOP_MID, 0, 58);

        // 涨跌额+涨跌幅合并一行 (oneapp fchg 同款: 「+x.xx  +y.yy%」)
        lv_obj_t* chg = lv_label_create(card);
        lv_label_set_text(chg, "");
        lv_obj_set_style_text_font(chg, &lv_font_montserrat_30, 0);
        lv_obj_set_style_text_color(chg, lv_color_hex(C_TEXT()), 0);
        lv_obj_align(chg, LV_ALIGN_TOP_MID, 0, 108);

        _cards.push_back(card);
        _card_name.push_back(name);
        _card_price.push_back(price);
        _card_chg.push_back(chg);
    }
    // 滚动内容高度: 行数 × 行高 + 上下边距; 卡片绝对定位在容器坐标系里,
    // 容器按内容设置滚动范围 (内容不足一屏时自然不滚).
    // 高度 = 视口整 3 行 (28 + 3×(168+24) = 604 = 屏高-顶栏-跑马灯),
    // 第 4 行起始于视口外缘 → 不出现截半行 (2026-12-15 用户指定).
    lv_obj_set_size(_stocks_scroll, SCREEN_W, SCREEN_H - HEADER_H - TICKER_H);
    // 只有卡位数量真的变过才回顶 (增删自选); 5s 行情刷新不再把用户
    // 滚到一半的列表弹回顶部.
    if (n != before) lv_obj_scroll_to_y(_stocks_scroll, 0, LV_ANIM_OFF);
}

// ════════════════════════════════════════════════════════════════════════════
//  涨跌配色 (UI 详情卡用)
// ════════════════════════════════════════════════════════════════════════════
uint32_t AppStocks::_chgColor(float chg)
{
    if (chg > 0.01f)  return C_UP();
    if (chg < -0.01f) return C_DOWN();
    return C_FLAT();
}

// 退出自选卡删除确认态 (oneapp finClearDel 同款): 清红描边 + 复位旗标.
// 只在 UI 线程调用, 卡位对象必活 (刷新/切卡路径); 屏销毁走 _destroyUi 直清指针.
void AppStocks::_clearDelPending()
{
    _del_suppress = false;
    if (_del_pending_card) {
        lv_obj_set_style_outline_width(_del_pending_card, 0, 0);
        _del_pending_card = nullptr;
    }
    _del_pending_idx = -1;
}

// ════════════════════════════════════════════════════════════════════════════
//  UI
// ════════════════════════════════════════════════════════════════════════════
void AppStocks::_buildUi()
{
    LvglLockGuard lock;

    _scr = lv_obj_create(nullptr);
    lv_obj_set_style_bg_color(_scr, lv_color_hex(C_BG()), 0);
    lv_obj_clear_flag(_scr, LV_OBJ_FLAG_SCROLLABLE);

    // ── 顶栏七页签 (oneapp fin-tabs 同款: 自选股/指数/商品/情绪/三榜单; 左右拨
    //    切页保留, 页签可点, 选中态 accent 底白字; 2027-01-02 三→七页) ──
    {
        const char* tab_names[PAGE_N] = {"自选股", "指数", "商品",
                                         "情绪", "涨幅榜", "跌幅榜", "成交额"};
        constexpr int TAB_W = 160, TAB_GAP = 14;
        const int tab_x0 = (SCREEN_W - (PAGE_N * TAB_W + (PAGE_N - 1) * TAB_GAP)) / 2;
        for (int i = 0; i < PAGE_N; i++) {
            lv_obj_t* btn = lv_button_create(_scr);
            lv_obj_set_size(btn, TAB_W, 44);
            lv_obj_set_pos(btn, tab_x0 + i * (TAB_W + TAB_GAP), 6);
            lv_obj_set_style_bg_color(btn, lv_color_hex(0x33363A), 0);
            lv_obj_set_style_bg_color(btn, lv_color_hex(theme::cur().accent),
                                      LV_STATE_CHECKED);
            lv_obj_set_style_text_color(btn, lv_color_hex(C_DIM()), 0);
            lv_obj_set_style_text_color(btn, lv_color_hex(0xFFFFFF), LV_STATE_CHECKED);
            lv_obj_set_style_radius(btn, 10, 0);
            lv_obj_add_flag(btn, LV_OBJ_FLAG_CHECKABLE);
            lv_obj_set_user_data(btn, (void*)(intptr_t)i);
            lv_obj_add_event_cb(btn, [](lv_event_t* e) {
                auto* self = static_cast<AppStocks*>(lv_event_get_user_data(e));
                self->_setPage((int)(intptr_t)lv_obj_get_user_data(
                    lv_event_get_current_target_obj(e)));
            }, LV_EVENT_CLICKED, this);
            lv_obj_t* lbl = lv_label_create(btn);
            lv_label_set_text(lbl, tab_names[i]);
            lv_obj_set_style_text_font(lbl, zh_font_lg(), 0);
            lv_obj_center(lbl);
            _page_tab_btn[i] = btn;
        }
    }

    // 三页容器: 0=自选股 1=指数看板 2=大宗商品·加密货币 3=市场情绪 4..6=三榜单
    // (左右拨切换, _setPage)
    _stocks_page = lv_obj_create(_scr);
    lv_obj_set_size(_stocks_page, SCREEN_W, SCREEN_H);
    lv_obj_set_pos(_stocks_page, 0, 0);
    lv_obj_set_style_bg_opa(_stocks_page, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(_stocks_page, 0, 0);
    lv_obj_set_style_pad_all(_stocks_page, 0, 0);
    lv_obj_clear_flag(_stocks_page, LV_OBJ_FLAG_SCROLLABLE);

    // ── 卡片网格 4 列 (参考工具页卡片风格) ──────────────────────────────
    // 纵向滚动容器承载: 行数随持仓数动态扩展, 超过一屏上下拨滚动查看;
    // 滚动发生在本容器, 切页/退出走全局 indev 手势 (方向不同, 互不冲突).
    // 底部让出跑马灯条高度 (oneapp fin-ipo 同款).
    _stocks_scroll = lv_obj_create(_stocks_page);
    lv_obj_set_size(_stocks_scroll, SCREEN_W, SCREEN_H - HEADER_H - TICKER_H);
    lv_obj_set_pos(_stocks_scroll, 0, HEADER_H);
    lv_obj_set_style_bg_opa(_stocks_scroll, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(_stocks_scroll, 0, 0);
    lv_obj_set_style_pad_all(_stocks_scroll, 0, 0);
    lv_obj_set_scroll_dir(_stocks_scroll, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(_stocks_scroll, LV_SCROLLBAR_MODE_OFF);

    // 空列表提示 (全部删光时显示; 平时隐藏)
    _empty_label = lv_label_create(_stocks_page);
    lv_label_set_text(_empty_label, "暂无自选股\n拉到列表底部点「添加自选股」");
    lv_obj_set_style_text_font(_empty_label, zh_font_lg(), 0);
    lv_obj_set_style_text_color(_empty_label, lv_color_hex(C_DIM()), 0);
    lv_obj_set_style_text_align(_empty_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(_empty_label, LV_ALIGN_TOP_MID, 0, 280);
    lv_obj_add_flag(_empty_label, LV_OBJ_FLAG_HIDDEN);

    // 「+ 添加自选股」卡位常驻首格 (oneapp 的 n 添加键 → 触摸卡位).
    _add_tile = lv_button_create(_stocks_scroll);
    lv_obj_set_size(_add_tile, CARD_W, CARD_H);
    lv_obj_set_style_bg_color(_add_tile, lv_color_hex(C_HEADER()), 0);
    lv_obj_set_style_radius(_add_tile, 18, 0);
    lv_obj_set_style_border_width(_add_tile, 2, 0);
    lv_obj_set_style_border_color(_add_tile, lv_color_hex(theme::cur().accent), 0);
    lv_obj_set_style_border_opa(_add_tile, LV_OPA_60, 0);
    lv_obj_set_style_shadow_width(_add_tile, 0, 0);
    lv_obj_clear_flag(_add_tile, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(_add_tile, [](lv_event_t* e) {
        static_cast<AppStocks*>(lv_event_get_user_data(e))
            ->_openInputModal(InputMode::AddStock);
    }, LV_EVENT_CLICKED, this);
    {
        lv_obj_t* plus = lv_label_create(_add_tile);
        lv_label_set_text(plus, "+");
        lv_obj_set_style_text_font(plus, &lv_font_montserrat_42, 0);
        lv_obj_set_style_text_color(plus, lv_color_hex(theme::cur().accent), 0);
        lv_obj_align(plus, LV_ALIGN_CENTER, 0, -28);
        lv_obj_t* add_txt = lv_label_create(_add_tile);
        lv_label_set_text(add_txt, "添加自选股");
        lv_obj_set_style_text_font(add_txt, zh_font_sm(), 0);
        lv_obj_set_style_text_color(add_txt, lv_color_hex(C_DIM()), 0);
        lv_obj_align(add_txt, LV_ALIGN_CENTER, 0, 44);
    }

    // 「同步东财自选股」卡位第二格 (oneapp 的 s 键 → 触摸卡位).
    // 首次点开输入妙想 API-KEY (存 NVS em_apikey), 之后直接同步替换本地列表.
    _em_tile = lv_button_create(_stocks_scroll);
    lv_obj_set_size(_em_tile, CARD_W, CARD_H);
    lv_obj_set_style_bg_color(_em_tile, lv_color_hex(C_HEADER()), 0);
    lv_obj_set_style_radius(_em_tile, 18, 0);
    lv_obj_set_style_border_width(_em_tile, 2, 0);
    lv_obj_set_style_border_color(_em_tile, lv_color_hex(theme::cur().accent), 0);
    lv_obj_set_style_border_opa(_em_tile, LV_OPA_60, 0);
    lv_obj_set_style_shadow_width(_em_tile, 0, 0);
    lv_obj_clear_flag(_em_tile, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(_em_tile, [](lv_event_t* e) {
        static_cast<AppStocks*>(lv_event_get_user_data(e))
            ->_openInputModal(InputMode::EmKey);
    }, LV_EVENT_CLICKED, this);
    {
        lv_obj_t* sync_txt = lv_label_create(_em_tile);
        lv_label_set_text(sync_txt, "同步");
        lv_obj_set_style_text_font(sync_txt, zh_font_lg(), 0);
        lv_obj_set_style_text_color(sync_txt, lv_color_hex(theme::cur().accent), 0);
        lv_obj_align(sync_txt, LV_ALIGN_CENTER, 0, -30);
        lv_obj_t* em_txt = lv_label_create(_em_tile);
        lv_label_set_text(em_txt, "东财自选");
        lv_obj_set_style_text_font(em_txt, zh_font_sm(), 0);
        lv_obj_set_style_text_color(em_txt, lv_color_hex(C_DIM()), 0);
        lv_obj_align(em_txt, LV_ALIGN_CENTER, 0, 40);
    }

    // 卡位在 _refreshUiFromItems 里按持仓数动态创建 (_ensureCards)

    _buildIndexPage();
    _buildCommodPage();
    _buildEmoPage();
    for (int k = 0; k < RANK_PAGE_N; k++) _buildRankPage(k);
    _buildTicker();   // 底部信息跑马灯 (有数据才显示)
    {
        // 桌面调试: TAB5_PAGE=1 直接落在指数页 (设备忽略, 恒 0)
        int page0 = 0;
#ifdef PLATFORM_BUILD_DESKTOP
        if (const char* e = getenv("TAB5_PAGE")) page0 = atoi(e);
#endif
        _setPage(page0);
    }

    lv_screen_load(_scr);
    _installSwipeGesture();
}

// ════════════════════════════════════════════════════════════════════════════
//  指数看板: 17 指数 (A股11/港股3/美股3 顺序保留), 2027-01-02 用户指定改自选股
//  同款 3 行 4 列网格 (去分组标题), 纵向滚动, qt.gtimg.cn 一次拉全
// ════════════════════════════════════════════════════════════════════════════
void AppStocks::_buildIndexPage()
{
    _index_page = lv_obj_create(_scr);
    lv_obj_set_size(_index_page, SCREEN_W, SCREEN_H);
    lv_obj_set_pos(_index_page, SCREEN_W, 0);   // 右侧待命 (左拨滑入)
    lv_obj_set_style_bg_opa(_index_page, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(_index_page, 0, 0);
    lv_obj_set_style_pad_all(_index_page, 0, 0);
    lv_obj_clear_flag(_index_page, LV_OBJ_FLAG_SCROLLABLE);

    // 17 卡超一屏 → 纵向滚动容器承载 (清 SCROLL_ELASTIC 防底缘上拨被误判为
    // 滚动 — commod 页同款铁律; 底部让出跑马灯条; 首行 y28 与自选页同基线:
    // 28+3×(168+24)=604 一屏恰好 3 整行)
    _index_scroll = lv_obj_create(_index_page);
    lv_obj_set_size(_index_scroll, SCREEN_W, SCREEN_H - HEADER_H - TICKER_H);
    lv_obj_set_pos(_index_scroll, 0, HEADER_H);
    lv_obj_set_style_bg_opa(_index_scroll, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(_index_scroll, 0, 0);
    lv_obj_set_style_pad_all(_index_scroll, 0, 0);
    lv_obj_set_scroll_dir(_index_scroll, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(_index_scroll, LV_SCROLLBAR_MODE_OFF);
    lv_obj_clear_flag(_index_scroll, LV_OBJ_FLAG_SCROLL_ELASTIC);

    for (int i = 0; i < 17; i++) {
        const int col = i % GRID_COLS, row = i / GRID_COLS;
        lv_obj_t* card = lv_obj_create(_index_scroll);
        lv_obj_set_size(card, CARD_W, CARD_H);
        lv_obj_set_pos(card, GRID_X0 + col * (CARD_W + GRID_GAP),
                       28 + row * (CARD_H + GRID_GAP));
        lv_obj_set_style_bg_color(card, lv_color_hex(C_HEADER()), 0);
        lv_obj_set_style_radius(card, 18, 0);
        lv_obj_set_style_border_width(card, 0, 0);
        lv_obj_set_style_pad_all(card, 0, 0);
        lv_obj_set_style_shadow_width(card, 0, 0);
        lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);
        // 点卡开指数走势图 (oneapp ENTER 同款; 拨页抬起落卡的误触由
        // 位移判据排除, 与自选卡同款)
        lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_user_data(card, (void*)(intptr_t)i);
        lv_obj_add_event_cb(card, [](lv_event_t* e) {
            auto* self = static_cast<AppStocks*>(lv_event_get_user_data(e));
            const int i = (int)(intptr_t)lv_obj_get_user_data(
                lv_event_get_current_target_obj(e));
            if (lv_indev_t* indev = lv_indev_active()) {
                lv_point_t p;
                lv_indev_get_point(indev, &p);
                const int dx = p.x - self->_touch_start.x;
                const int dy = p.y - self->_touch_start.y;
                if (abs(dx) > 90 && abs(dx) > abs(dy) * 2) return;
            }
            self->_openIndexChart(i);
        }, LV_EVENT_CLICKED, this);

        lv_obj_t* name = lv_label_create(card);
        lv_label_set_text(name, kIndices[i].name);
        lv_obj_set_style_text_font(name, zh_font_lg(), 0);
        lv_obj_set_style_text_color(name, lv_color_hex(theme::cur().text_soft), 0);
        lv_obj_align(name, LV_ALIGN_TOP_LEFT, 20, 14);

        // 右上角 A股成交额 (oneapp idxSub 的「额」挪到标题行)
        lv_obj_t* amt = lv_label_create(card);
        lv_label_set_text(amt, "");
        lv_obj_set_style_text_font(amt, zh_font_sm(), 0);
        lv_obj_set_style_text_color(amt, lv_color_hex(C_DIM()), 0);
        lv_obj_align(amt, LV_ALIGN_TOP_RIGHT, -16, 20);

        lv_obj_t* price = lv_label_create(card);
        lv_label_set_text(price, "--");
        lv_obj_set_style_text_font(price, &lv_font_montserrat_38, 0);
        lv_obj_set_style_text_color(price, lv_color_hex(C_TEXT()), 0);
        lv_obj_align(price, LV_ALIGN_TOP_MID, 0, 58);

        lv_obj_t* chg = lv_label_create(card);
        lv_label_set_text(chg, "");
        lv_obj_set_style_text_font(chg, &lv_font_montserrat_30, 0);
        lv_obj_set_style_text_color(chg, lv_color_hex(C_TEXT()), 0);
        lv_obj_align(chg, LV_ALIGN_TOP_MID, 0, 108);

        _index_cards[i] = card;
        _index_name[i]  = name;
        _index_price[i] = price;
        _index_chg[i]   = chg;
        _index_amt[i]   = amt;
    }
}

void AppStocks::_setPage(int page)
{
    // 横向拨动由 GESTURE (快速甩动, 拨动中途触发) 与 RELEASED 位移 (慢速拨动,
    // 抬起触发) 双轨判据承载: 同一次快速拨动两轨都会命中, 500ms 内只认第一次,
    // 否则翻过去又翻回来 (2026-10-27 实锤: 看得到对页、松手弹回).
    // 去重只拦「翻页」; 摆位始终执行 (构建首调 _page 未变也要把两页摆到位).
    if (page != _page) {
        const int64_t now = mono_ms();
        if (now - _last_flip_ms < 500) return;
        _last_flip_ms = now;
        _page = page;
    }
    // 顶栏页签选中态同步 (点页签与左右拨都走这里)
    for (int i = 0; i < PAGE_N; i++) {
        if (!_page_tab_btn[i]) continue;
        if (i == page) lv_obj_add_state(_page_tab_btn[i], LV_STATE_CHECKED);
        else           lv_obj_clear_state(_page_tab_btn[i], LV_STATE_CHECKED);
    }
    if (!_scr || !_stocks_page || !_index_page || !_commod_page || !_emo_page) return;
    // 七页通用摆位: 每页 x = (页序 - 当前页) * SCREEN_W
    lv_obj_set_pos(_stocks_page, (0 - page) * SCREEN_W, 0);
    lv_obj_set_pos(_index_page,  (1 - page) * SCREEN_W, 0);
    lv_obj_set_pos(_commod_page, (2 - page) * SCREEN_W, 0);
    lv_obj_set_pos(_emo_page,    (3 - page) * SCREEN_W, 0);
    for (int k = 0; k < RANK_PAGE_N; k++)
        lv_obj_set_pos(_rank_page[k], (4 + k - page) * SCREEN_W, 0);
    // 指数页第一次进入时拉一次
    if (page == 1 && _last_index_ms == 0) _fetchIndicesAsync();
    // 商品页第一次进入时拉一次
    if (page == 2 && _last_commod_ms == 0) _fetchCommodAsync();
    // 情绪页: 先秒显缓存, 过期才拉 (oneapp emoEnsure 同款)
    if (page == 3) {
        _applyEmo();
        if (_last_emo_ms == 0 || mono_ms() - _last_emo_ms >= EMO_INTERVAL_MS)
            _fetchEmoAsync();
    }
    // 榜单页: 先秒显缓存, 过期才拉 (oneapp rankEnsure 同款)
    if (page >= 4) {
        const int k = page - 4;
        _applyRank(k);
        if (_last_rank_ms[k] == 0 || mono_ms() - _last_rank_ms[k] >= RANK_INTERVAL_MS)
            _fetchRankAsync(k);
    }
}

// GBK → UTF-8 这里不需要: qt.gtimg 返回的字段只取数字, 名字用本地 kIndices 表
void AppStocks::_indexFetchWorker()
{
    std::string url = "https://qt.gtimg.cn/q=";
    for (int i = 0; i < 17; i++) {
        if (i) url += ',';
        url += kIndices[i].tencent;
    }
    auto resp = GetHAL()->httpGet(url);
    IndexQuote quotes[17];
    bool any = false;
    if (resp.ok) {
        // 返回体: v_sh000001="..."; …  GBK 编码但只解析 ASCII 字段
        // 字段: [3]现价 [4]昨收 [31]涨跌额 [32]涨跌幅 [37]成交额(万元, 仅 A 股指数可靠)
        size_t pos = 0;
        int idx = 0;
        while (idx < 17) {
            const std::string key = "v_" + std::string(kIndices[idx].tencent) + "=\"";
            const size_t p = resp.body.find(key, pos);
            if (p == std::string::npos) { idx++; continue; }
            const size_t v0 = p + key.size();
            const size_t v1 = resp.body.find('"', v0);
            if (v1 == std::string::npos) break;
            auto field = [&](int n) -> std::string {
                size_t f = v0;
                for (int k = 0; k < n; k++) {
                    f = resp.body.find('~', f);
                    if (f == std::string::npos || f >= v1) return "";
                    f++;
                }
                size_t e = resp.body.find('~', f);
                if (e == std::string::npos || e > v1) e = v1;
                return resp.body.substr(f, e - f);
            };
            try {
                auto num = [&](int n) {
                    const std::string s = field(n);
                    return s.empty() ? 0.f : std::stof(s);
                };
                quotes[idx].price   = num(3);
                const float prev    = num(4);
                quotes[idx].chg_amt = num(31);
                quotes[idx].chg_pct = num(32);
                quotes[idx].amount  = num(37);
                quotes[idx].ok      = quotes[idx].price > 0 && prev > 0;
                any = any || quotes[idx].ok;
            } catch (...) {}
            pos = v1;
            idx++;
        }
    }
    {
        std::lock_guard<std::mutex> lk(_index_mu);
        for (int i = 0; i < 17; i++) _index_quotes[i] = quotes[i];
    }
    _index_ready.store(any);
}

void AppStocks::_applyIndices()
{
    LvglLockGuard lock;
    IndexQuote q[17];
    {
        std::lock_guard<std::mutex> lk(_index_mu);
        for (int i = 0; i < 17; i++) q[i] = _index_quotes[i];
    }
    // 渐变端点: 本页可见指数中的最大涨幅/最大跌幅 (同自选股卡片设计)
    float max_chg = 0, min_chg = 0;
    for (int i = 0; i < 17; i++) {
        if (!q[i].ok) continue;
        max_chg = q[i].chg_pct > max_chg ? q[i].chg_pct : max_chg;
        min_chg = q[i].chg_pct < min_chg ? q[i].chg_pct : min_chg;
    }
    for (int i = 0; i < 17; i++) {
        if (!_index_cards[i]) continue;
        if (!q[i].ok) {
            lv_obj_set_style_text_color(_index_price[i], lv_color_hex(C_DIM()), 0);
            lv_label_set_text(_index_price[i], "--");
            lv_label_set_text(_index_chg[i], "");
            lv_label_set_text(_index_amt[i], "");
            continue;
        }
        const bool up = q[i].chg_pct > 0.005f, down = q[i].chg_pct < -0.005f;
        // 卡底随涨跌幅度渐变, 只在红/绿色系内部; 幅度方向与首版相反 (同自选股):
        // 涨幅王暗红, 涨幅最小的满红; 跌幅王暗绿, 跌幅最少的满绿. 彩底白字.
        constexpr uint32_t UP_DARK   = 0x8A2B20;
        constexpr uint32_t DOWN_DARK = 0x1F6B4E;
        uint32_t bg = C_HEADER();
        if (up || down) {
            const float max_up   = max_chg > 0 ? max_chg : 0;
            const float max_down = min_chg < 0 ? -min_chg : 0;
            const float t = up ? (max_up > 0 ? 1 - q[i].chg_pct / max_up : 1)
                               : (max_down > 0 ? 1 - (-q[i].chg_pct / max_down) : 1);
            bg = lerp_color(up ? UP_DARK : DOWN_DARK, up ? C_UP() : C_DOWN(), t);
        }
        const uint32_t fg  = (up || down) ? 0xFFFFFF : C_TEXT();
        const uint32_t fg2 = (up || down) ? 0xFFFFFF : C_DIM();
        lv_obj_set_style_bg_color(_index_cards[i], lv_color_hex(bg), 0);
        lv_obj_set_style_text_color(_index_name[i],  lv_color_hex(fg2), 0);
        lv_obj_set_style_text_color(_index_price[i], lv_color_hex(fg), 0);
        lv_label_set_text(_index_price[i], fin_fmt(q[i].price).c_str());
        // 「+x.xx  +y.yy%」合并一行 (oneapp fchg 同款); %+.2f 自带符号
        char buf[64];
        snprintf(buf, sizeof(buf), "%+.2f  %+.2f%%", q[i].chg_amt, q[i].chg_pct);
        lv_label_set_text(_index_chg[i], buf);
        lv_obj_set_style_text_color(_index_chg[i], lv_color_hex(fg), 0);
        // A股成交额: f[37] 万元 → 万亿/亿自适应 (港美不显示, 口径不一)
        if (q[i].amount > 0 && i < kIndexGroups[0].first + kIndexGroups[0].count) {
            const double a = q[i].amount;
            if (a >= 1e8) snprintf(buf, sizeof(buf), "额 %.2f万亿", a / 1e8);
            else          snprintf(buf, sizeof(buf), "额 %.0f亿", a / 1e4);
            lv_label_set_text(_index_amt[i], buf);
        } else {
            lv_label_set_text(_index_amt[i], "");
        }
        lv_obj_set_style_text_color(_index_amt[i], lv_color_hex(fg2), 0);
    }
    // 底部跑马灯数据已变 → 重排 (不变则内部签名去重跳过, 不打断滚动)
    _rebuildTicker();
}

void AppStocks::_fetchIndicesAsync()
{
    GetHAL()->tryRunDetached([this]() { _indexFetchWorker(); });
}

// ════════════════════════════════════════════════════════════════════════════
//  市场情绪页 + 榜单三页 (2027-01-02 对齐 oneapp 情绪/涨幅/跌幅/成交额榜)
//  ═ 情绪: 口径照搬 Vernier emotion_snapshot (oneapp emoCalc 逐行同源) ——
//    情绪分 = 35% 热度 + 40% 赚钱效应 + 25% 结构 − 25% 跌停压力 (0-100).
//    输入 = 东财四池 (涨停/炸板/跌停/昨日涨停, push2ex 直连; 节假日自动回落
//    最近交易日 qdate) + 沪深涨跌家数 (push2 ulist 本网络被 TCP 级封禁 →
//    data 选股列表全市场 1000/页自数, oneapp 同源回落路).
//  ═ 榜单: 东财选股列表按 CHANGE_RATE/DEAL_AMOUNT 排序直取前 20, 全 A 口径
//    (含风险警示板/北交所). 设备原生 HTTP 无 CORS → data.eastmoney.com 直连
//    (oneapp 浏览器跨域才需网关臂). 点卡开走势图 (qt 码, 与自选/指数同链路).
//  请求头同 news_em 实锤: 带浏览器 UA, 不带 Referer (东财 WAF 见外站 Referer
//  回 567 挑战页; esp_http_client 默认不发 Referer).
// ════════════════════════════════════════════════════════════════════════════
namespace {

// 东财四池公共查询串 (oneapp EMO_POOL_Q 同参; 缺 date 东财回 rc:102)
constexpr const char* kEmoPoolQ =
    "ut=7eea3edcaed734bea9cbfc24409ed989&dpt=wz.ztzt&Pageindex=0&pagesize=500&date=";
// 涨停 / 炸板 / 跌停 / 昨日涨停 (接口名与排序 oneapp EMO_POOLS 同款; : 编码 %3A)
constexpr const char* kEmoPoolFn[4] = {
    "getTopicZTPool", "getTopicZBPool", "getTopicDTPool", "getYesterdayZTPool",
};
constexpr const char* kEmoPoolSort[4] = {
    "fbt%3Aasc", "fbt%3Aasc", "fund%3Aasc", "zs%3Adesc",
};
// 全 A 板过滤 (含风险警示板/北交所; oneapp EMO_XG_FILTER 同口径, URL 编码字面量).
// ⚠️ 外层括号必须保留: 服务端 ANTLR 文法要求顶层括号表达式, 缺了回
// {"result":null,"success":false,"message":"NoViableAltException","code":9501}
// (2027-01-02 真机+Mac 复现)
constexpr const char* kXgFilter =
    "(MARKET%20in%20(%22%E4%B8%8A%E4%BA%A4%E6%89%80%E4%B8%BB%E6%9D%BF%22,"
    "%22%E6%B7%B1%E4%BA%A4%E6%89%80%E4%B8%BB%E6%9D%BF%22,"
    "%22%E6%B7%B1%E4%BA%A4%E6%89%80%E5%88%9B%E4%B8%9A%E6%9D%BF%22,"
    "%22%E4%B8%8A%E4%BA%A4%E6%89%80%E7%A7%91%E5%88%9B%E6%9D%BF%22,"
    "%22%E5%8C%97%E4%BA%AC%E8%AF%81%E5%88%B8%E4%BA%A4%E6%98%93%E6%89%80%22,"
    "%22%E4%B8%8A%E4%BA%A4%E6%89%80%E9%A3%8E%E9%99%A9%E8%AD%A6%E7%A4%BA%E6%9D%BF%22,"
    "%22%E6%B7%B1%E4%BA%A4%E6%89%80%E9%A3%8E%E9%99%A9%E8%AD%A6%E7%A4%BA%E6%9D%BF%22))";
constexpr const char* kXgListBase =
    "https://data.eastmoney.com/dataapi/xuangu/list?source=SELECT_SECURITIES"
    "&client=WEB&hyversion=v2";
// 东财 JSON 请求头 (news_em 同款: 浏览器 UA, 不带 Referer)
std::vector<std::pair<std::string, std::string>> em_headers()
{
    return {{"User-Agent", news_rss::UA},
            {"Accept", "application/json, text/plain, */*"}};
}
// PsramJson 安全取数: 字段缺/null/类型不符一律给默认 (value() 撞 null 字段
// 抛 type_error 302, app_home dashboard worker 实锤过)
double jnum(const PsramJson& o, const char* k)
{
    auto it = o.find(k);
    if (it == o.end() || !it->is_number()) return 0.0;
    return it->get<double>();
}
std::string jstr(const PsramJson& o, const char* k)
{
    auto it = o.find(k);
    if (it == o.end() || !it->is_string()) return {};
    return it->get<std::string>();
}

}  // namespace

// ── 情绪页 UI (固定一屏不滚动: 总分卡 212 + 四指标卡 190 + 状态行, 604 视口) ──
// 半圆仪表几何 (oneapp SVG 同规格换算: 三等分色带 绿/黄/红 + 指针 + 中央大分数)
namespace {
constexpr int EMO_GC_X     = 255;        // 仪表中心 x (左列中线)
constexpr int EMO_GC_Y     = 56 + 244;   // 仪表中心 y (色带底缘)
constexpr int EMO_ARC_W    = 25;         // 色带宽
constexpr int EMO_ARC_RO   = 164;        // 外半径 (色带中线 151 + 带宽/2)
constexpr int EMO_NEEDLE_R = 130;        // 指针长 (SVG 72/84 同比略短)
constexpr int EMO_BR_X0    = 520;        // 右列起 x
constexpr int EMO_BR_X1    = 1240;       // 右列终 x
constexpr int EMO_AMBER    = 0xE0A63A;   // 中段黄 (theme 无 warn 档)
constexpr double EMO_PI    = 3.14159265358979323846;
}  // namespace

void AppStocks::_buildEmoPage()
{
    _emo_page = lv_obj_create(_scr);
    lv_obj_set_size(_emo_page, SCREEN_W, SCREEN_H);
    lv_obj_set_pos(_emo_page, 3 * SCREEN_W, 0);
    lv_obj_set_style_bg_opa(_emo_page, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(_emo_page, 0, 0);
    lv_obj_set_style_pad_all(_emo_page, 0, 0);
    lv_obj_clear_flag(_emo_page, LV_OBJ_FLAG_SCROLLABLE);

    // ── 左列: 半圆仪表 (oneapp .emo-gauge 宽屏版同款) ──
    // LVGL 角度 0°=三点钟顺时针, 顶半圆 180..360 = 分数 0..100 (每分 1.8°);
    // 三段等分 (SVG e0/e1/e2): 绿 0-33.3 / 黄 33.3-66.7 / 红 66.7-100
    constexpr int SEG1 = 240, SEG2 = 300;
    const uint32_t seg_col[3] = {C_DOWN(), EMO_AMBER, C_UP()};
    const int seg_bg[3][2] = {{180, SEG1}, {SEG1, SEG2}, {SEG2, 360}};
    for (int i = 0; i < 3; i++) {
        lv_obj_t* arc = lv_arc_create(_emo_page);
        lv_obj_set_size(arc, EMO_ARC_RO * 2, EMO_ARC_RO * 2);
        lv_obj_set_pos(arc, EMO_GC_X - EMO_ARC_RO, EMO_GC_Y - EMO_ARC_RO);
        // value 顶满 range → 指示弧铺满各自 bg 角段; bg 弧透明防叠色;
        // 圆帽关掉 (段间接缝平头, oneapp SVG 同款); 去旋钮、不可点 (装饰铁律)
        lv_arc_set_bg_angles(arc, seg_bg[i][0], seg_bg[i][1]);
        lv_arc_set_value(arc, 100);
        lv_obj_set_style_arc_width(arc, EMO_ARC_W, LV_PART_INDICATOR);
        lv_obj_set_style_arc_color(arc, lv_color_hex(seg_col[i]), LV_PART_INDICATOR);
        lv_obj_set_style_arc_opa(arc, LV_OPA_TRANSP, LV_PART_MAIN);
        lv_obj_set_style_arc_rounded(arc, false, LV_PART_INDICATOR);
        lv_obj_set_style_arc_rounded(arc, false, LV_PART_MAIN);
        lv_obj_remove_style(arc, NULL, LV_PART_KNOB);
        lv_obj_clear_flag(arc, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_clear_flag(arc, LV_OBJ_FLAG_SCROLLABLE);
        _emo_gauge_arc[i] = arc;
    }

    // 指针 (lv_line 端点随分数重算; 数组是成员 —— lv_line 持有裸指针)
    _emo_needle = lv_line_create(_emo_page);
    lv_obj_set_style_line_width(_emo_needle, 3, 0);
    lv_obj_set_style_line_color(_emo_needle, lv_color_hex(C_TEXT()), 0);
    lv_obj_set_style_line_rounded(_emo_needle, true, 0);
    _emo_needle_pts[0] = {EMO_GC_X, EMO_GC_Y};   // 首帧指 0 分 (西)
    _emo_needle_pts[1] = {EMO_GC_X - EMO_NEEDLE_R, EMO_GC_Y};
    lv_line_set_points(_emo_needle, _emo_needle_pts, 2);
    lv_obj_set_pos(_emo_needle, 0, 0);

    // 轴心圆 (SVG circle r=4 同款)
    _emo_pivot = lv_obj_create(_emo_page);
    lv_obj_set_size(_emo_pivot, 16, 16);
    lv_obj_set_pos(_emo_pivot, EMO_GC_X - 8, EMO_GC_Y - 8);
    lv_obj_set_style_radius(_emo_pivot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(_emo_pivot, lv_color_hex(C_HEADER()), 0);
    lv_obj_set_style_border_width(_emo_pivot, 2, 0);
    lv_obj_set_style_border_color(_emo_pivot, lv_color_hex(C_TEXT()), 0);
    lv_obj_set_style_pad_all(_emo_pivot, 0, 0);
    lv_obj_clear_flag(_emo_pivot, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(_emo_pivot, LV_OBJ_FLAG_CLICKABLE);

    // 中央大分数 + 「/100」 (SVG bottom:14% 同位; flex 尾对齐让 /100 沉底)
    lv_obj_t* num_box = lv_obj_create(_emo_page);
    lv_obj_set_size(num_box, LV_SIZE_CONTENT, 56);
    lv_obj_align(num_box, LV_ALIGN_TOP_MID, EMO_GC_X - SCREEN_W / 2, EMO_GC_Y - 83);
    lv_obj_set_style_bg_opa(num_box, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(num_box, 0, 0);
    lv_obj_set_style_pad_all(num_box, 0, 0);
    lv_obj_clear_flag(num_box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(num_box, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_flex_flow(num_box, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(num_box, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_END,
                          LV_FLEX_ALIGN_START);
    _emo_score_lbl = lv_label_create(num_box);
    lv_label_set_text(_emo_score_lbl, "--");
    lv_obj_set_style_text_font(_emo_score_lbl, &lv_font_montserrat_42, 0);
    lv_obj_set_style_text_color(_emo_score_lbl, lv_color_hex(C_TEXT()), 0);
    {
        lv_obj_t* sm = lv_label_create(num_box);
        lv_label_set_text(sm, "/100");
        lv_obj_set_style_text_font(sm, &lv_font_montserrat_30, 0);
        lv_obj_set_style_text_color(sm, lv_color_hex(C_DIM()), 0);
    }

    // 端标 冰点 0 / 沸腾 100
    {
        lv_obj_t* tl = lv_label_create(_emo_page);
        lv_label_set_text(tl, "冰点 0");
        lv_obj_set_style_text_font(tl, zh_font_md(), 0);
        lv_obj_set_style_text_color(tl, lv_color_hex(C_DIM()), 0);
        lv_obj_set_pos(tl, EMO_GC_X - EMO_ARC_RO, EMO_GC_Y + 12);
        lv_obj_t* tr = lv_label_create(_emo_page);
        lv_label_set_text(tr, "沸腾 100");
        lv_obj_set_style_text_font(tr, zh_font_md(), 0);
        lv_obj_set_style_text_color(tr, lv_color_hex(C_DIM()), 0);
        lv_obj_align(tr, LV_ALIGN_TOP_RIGHT, EMO_GC_X + EMO_ARC_RO - SCREEN_W,
                     EMO_GC_Y + 12);
    }

    // 档位 (看多) / 阶段胶囊 / 元信息 (oneapp .emo-side 竖排居中同款)
    _emo_verb_lbl = lv_label_create(_emo_page);
    lv_label_set_text(_emo_verb_lbl, "");
    lv_obj_set_style_text_font(_emo_verb_lbl, zh_font_lg(), 0);
    lv_obj_set_style_text_color(_emo_verb_lbl, lv_color_hex(C_DIM()), 0);
    lv_obj_align(_emo_verb_lbl, LV_ALIGN_TOP_MID, EMO_GC_X - SCREEN_W / 2,
                 EMO_GC_Y + 44);

    _emo_phase_chip = lv_obj_create(_emo_page);
    lv_obj_set_size(_emo_phase_chip, 220, 40);
    lv_obj_align(_emo_phase_chip, LV_ALIGN_TOP_MID, EMO_GC_X - SCREEN_W / 2,
                 EMO_GC_Y + 88);
    lv_obj_set_style_radius(_emo_phase_chip, 20, 0);
    lv_obj_set_style_bg_color(_emo_phase_chip, lv_color_hex(C_HEADER()), 0);
    lv_obj_set_style_border_width(_emo_phase_chip, 2, 0);
    lv_obj_set_style_border_color(_emo_phase_chip,
                                  lv_color_hex(theme::cur().text_soft), 0);
    lv_obj_set_style_pad_all(_emo_phase_chip, 0, 0);
    lv_obj_clear_flag(_emo_phase_chip, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(_emo_phase_chip, LV_OBJ_FLAG_CLICKABLE);
    _emo_phase_lbl = lv_label_create(_emo_phase_chip);
    lv_label_set_text(_emo_phase_lbl, "");
    lv_obj_set_style_text_font(_emo_phase_lbl, zh_font_md(), 0);
    lv_obj_set_style_text_color(_emo_phase_lbl,
                                lv_color_hex(theme::cur().text_soft), 0);
    lv_obj_center(_emo_phase_lbl);

    _emo_meta_lbl = lv_label_create(_emo_page);
    lv_label_set_text(_emo_meta_lbl, "");
    lv_label_set_long_mode(_emo_meta_lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(_emo_meta_lbl, 460);
    lv_obj_set_style_text_font(_emo_meta_lbl, zh_font_md(), 0);
    lv_obj_set_style_text_color(_emo_meta_lbl, lv_color_hex(C_DIM()), 0);
    lv_obj_set_style_text_align(_emo_meta_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(_emo_meta_lbl, LV_ALIGN_TOP_MID, EMO_GC_X - SCREEN_W / 2,
                 EMO_GC_Y + 140);

    // ── 右列: 沪深涨跌家数三段条 + 图例 + 四指标行 (oneapp emo-breadth/rows) ──
    _emo_br_bar = lv_obj_create(_emo_page);
    lv_obj_set_size(_emo_br_bar, EMO_BR_X1 - EMO_BR_X0, 12);
    lv_obj_set_pos(_emo_br_bar, EMO_BR_X0, 56 + 114);
    lv_obj_set_style_bg_color(_emo_br_bar, lv_color_hex(theme::cur().card[0]), 0);
    lv_obj_set_style_radius(_emo_br_bar, 6, 0);
    lv_obj_set_style_border_width(_emo_br_bar, 0, 0);
    lv_obj_set_style_pad_all(_emo_br_bar, 0, 0);
    lv_obj_clear_flag(_emo_br_bar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(_emo_br_bar, LV_OBJ_FLAG_CLICKABLE);
    auto mk_seg = [&](uint32_t color) {
        lv_obj_t* seg = lv_obj_create(_emo_br_bar);
        lv_obj_set_size(seg, 0, 12);
        lv_obj_set_style_bg_color(seg, lv_color_hex(color), 0);
        lv_obj_set_style_radius(seg, 0, 0);
        lv_obj_set_style_border_width(seg, 0, 0);
        lv_obj_set_style_pad_all(seg, 0, 0);
        lv_obj_clear_flag(seg, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_clear_flag(seg, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_align(seg, LV_ALIGN_LEFT_MID, 0, 0);
        return seg;
    };
    _emo_br_up   = mk_seg(C_UP());
    _emo_br_mid  = mk_seg(C_FLAT());
    _emo_br_down = mk_seg(C_DOWN());

    auto mk_leg = [&](uint32_t col) {
        lv_obj_t* l = lv_label_create(_emo_page);
        lv_label_set_text(l, "");
        lv_obj_set_style_text_font(l, zh_font_lg(), 0);
        lv_obj_set_style_text_color(l, lv_color_hex(col), 0);
        return l;
    };
    _emo_leg_up = mk_leg(C_UP());
    lv_obj_set_pos(_emo_leg_up, EMO_BR_X0, 56 + 134);
    _emo_leg_mid = mk_leg(C_DIM());
    lv_obj_align(_emo_leg_mid, LV_ALIGN_TOP_MID,
                 (EMO_BR_X0 + EMO_BR_X1) / 2 - SCREEN_W / 2, 56 + 134);
    _emo_leg_down = mk_leg(C_DOWN());
    lv_obj_align(_emo_leg_down, LV_ALIGN_TOP_RIGHT, EMO_BR_X1 - SCREEN_W, 56 + 134);

    // 四指标行: 标题左 / 细轨中 / 值右 (oneapp emo-row 三列同款)
    static const char* kRowTitles[4] = {"涨停 / 跌停", "昨日涨停溢价", "晋级率", "炸板率"};
    for (int i = 0; i < 4; i++) {
        const int ry = 56 + 204 + i * 72;
        lv_obj_t* title = lv_label_create(_emo_page);
        lv_label_set_text(title, kRowTitles[i]);
        lv_obj_set_style_text_font(title, zh_font_lg(), 0);
        lv_obj_set_style_text_color(title, lv_color_hex(C_DIM()), 0);
        lv_obj_set_pos(title, EMO_BR_X0, ry + 8);
        _emo_row_title[i] = title;

        lv_obj_t* bar = lv_bar_create(_emo_page);
        lv_bar_set_range(bar, 0, 100);
        lv_bar_set_value(bar, 0, LV_ANIM_OFF);
        lv_obj_set_size(bar, 340, 10);
        lv_obj_set_pos(bar, EMO_BR_X0 + 210, ry + 14);
        lv_obj_set_style_bg_color(bar, lv_color_hex(theme::cur().card[0]), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_radius(bar, 5, LV_PART_MAIN);
        lv_obj_set_style_border_width(bar, 0, LV_PART_MAIN);
        lv_obj_set_style_bg_color(bar, lv_color_hex(theme::cur().accent),
                                  LV_PART_INDICATOR);
        lv_obj_set_style_radius(bar, 5, LV_PART_INDICATOR);
        _emo_row_bar[i] = bar;

        lv_obj_t* val = lv_label_create(_emo_page);
        lv_label_set_text(val, "--");
        lv_obj_set_style_text_font(val, &lv_font_montserrat_38, 0);
        lv_obj_set_style_text_color(val, lv_color_hex(C_TEXT()), 0);
        lv_obj_align(val, LV_ALIGN_TOP_RIGHT, EMO_BR_X1 - SCREEN_W, ry + 2);
        _emo_row_val[i] = val;
    }

    // 口径注 (oneapp emo-note 同款, 收底) + 状态/池缺提示 (行区下方)
    {
        lv_obj_t* note = lv_label_create(_emo_page);
        lv_label_set_text(note,
                          "口径：热度 35% + 赚钱效应 40% + 结构 25% − 跌停压力；0—100");
        lv_obj_set_style_text_font(note, zh_font_md(), 0);
        lv_obj_set_style_text_color(note, lv_color_hex(C_DIM()), 0);
        lv_obj_set_pos(note, 40, 56 + 560);
    }
    _emo_status_lbl = lv_label_create(_emo_page);
    lv_label_set_text(_emo_status_lbl, "");
    lv_obj_set_style_text_font(_emo_status_lbl, zh_font_md(), 0);
    lv_obj_set_style_text_color(_emo_status_lbl, lv_color_hex(C_DIM()), 0);
    lv_obj_set_pos(_emo_status_lbl, EMO_BR_X0, 56 + 468);
}

void AppStocks::_fetchEmoAsync()
{
    bool expected = false;
    if (!_emo_in_flight.compare_exchange_strong(expected, true)) return;
    auto alive = _alive;
    // 四池 + 全市场扫描 = 最多 10 个串行 JSON (涨停池峰值 ~180KB) + PsramJson
    // 解析 → 32KB PSRAM 栈 (commod worker 同档)
    if (!GetHAL()->tryRunDetached([this, alive]() {
        if (!*alive) { _emo_in_flight = false; return; }
        _emoFetchWorker();
        _emo_in_flight = false;
    }, 32 * 1024)) {
        _emo_in_flight = false;
    }
}

void AppStocks::_emoFetchWorker()
{
    _emo_fail = true;   // 成功才清 (盘外重试判定用)
    char date[16];
    {
        std::time_t now = std::time(nullptr);
        std::tm tmv;
        localtime_r(&now, &tmv);
        std::strftime(date, sizeof date, "%Y%m%d", &tmv);
    }
    const auto hdrs = em_headers();

    // 单池请求: push2ex 直连, 应答 {"rc":0,"data":{"pool":[...],"qdate":yyyymmdd}}
    auto fetch_pool = [&](int pi, PsramJson& jout) -> bool {
        const std::string url = std::string("https://push2ex.eastmoney.com/") +
                                kEmoPoolFn[pi] + "?" + kEmoPoolQ + date +
                                "&sort=" + kEmoPoolSort[pi];
        auto resp = GetHAL()->httpGet(url, hdrs);
        if (!resp.ok) {
            mclog::tagWarn(TAG, "emo pool {} http fail status={}", kEmoPoolFn[pi],
                           resp.status);
            return false;
        }
        jout = PsramJson::parse(resp.body, nullptr, false);
        if (jout.is_discarded() || !jout.is_object()) return false;
        auto rit = jout.find("rc");
        if (rit == jout.end() || !rit->is_number() || rit->get<double>() != 0) return false;
        auto dit = jout.find("data");
        return dit != jout.end() && dit->is_object();
    };
    // data.pool 数组指针 (缺失/非数组 → nullptr)
    auto rows_of = [](const PsramJson& j) -> const PsramJson* {
        auto dit = j.find("data");
        if (dit == j.end()) return nullptr;
        auto pit = dit->find("pool");
        if (pit == dit->end() || !pit->is_array()) return nullptr;
        return &(*pit);
    };

    // 0) 涨停池 = 硬依赖 (oneapp 同款), 失败保旧快照
    PsramJson jzt;
    if (!fetch_pool(0, jzt) || !rows_of(jzt)) {
        mclog::tagWarn(TAG, "emo fetch failed (zt pool)");
        return;
    }

    EmoSnapshot s;
    std::vector<std::string> zt_codes;
    int multi = 0, ms_zt = 0;
    if (const PsramJson* r = rows_of(jzt)) {
        for (const auto& x : *r) {
            s.lu++;
            const int lbc = (int)jnum(x, "lbc");
            if (lbc > s.max_streak) s.max_streak = lbc;
            if (lbc <= 1) s.first_board++;
            if (lbc >= 2) multi++;
            if (lbc > ms_zt) ms_zt = lbc;
            zt_codes.push_back(jstr(x, "c"));
        }
        auto dit = jzt.find("data");
        if (dit != jzt.end()) s.qdate = (int)jnum(*dit, "qdate");
    }

    // 1) 炸板/跌停/昨日涨停池 (缺 = partial, 按空池计算, oneapp 同语义)
    PsramJson jb, jd, jy;
    const bool has_zb  = fetch_pool(1, jb);
    const bool has_dt  = fetch_pool(2, jd);
    const bool has_yzt = fetch_pool(3, jy);
    s.partial = !(has_zb && has_dt && has_yzt);
    if (has_zb) {
        if (const PsramJson* r = rows_of(jb)) s.broken = (int)r->size();
    }
    if (has_dt) {
        if (const PsramJson* r = rows_of(jd)) s.limit_down = (int)r->size();
    }
    int ms_yzt = 0, n_yzt = 0, promoted = 0;
    double prem_sum = 0;
    if (has_yzt) {
        if (const PsramJson* r = rows_of(jy)) {
            for (const auto& x : *r) {
                n_yzt++;
                prem_sum += jnum(x, "zdp");   // 昨日涨停股今日涨跌幅 = 溢价
                int st = (int)jnum(x, "ylbc");
                const int lbc = (int)jnum(x, "lbc");
                if (lbc > st) st = lbc;
                if (st < 1) st = 1;           // streakOf: max(ylbc, lbc, 1)
                if (st > ms_yzt) ms_yzt = st;
                // 晋级 = 昨日涨停池成员今日仍在涨停池
                const std::string c = jstr(x, "c");
                for (const auto& z : zt_codes)
                    if (z == c) { promoted++; break; }
            }
        }
    }

    // 2) 沪深涨跌家数: push2 ulist 本网络被 TCP 级封禁 → data 选股列表全市场
    //    自数 (oneapp 同源回落路; 1000/页, 上限 10 页; 缺 CHANGE_RATE = 平盘)
    int up = 0, down = 0, flat_c = 0;
    bool br_ok = true;
    for (int p = 1; p <= 10 && br_ok; p++) {
        const std::string url = std::string(kXgListBase) +
                                "&st=CHANGE_RATE&sr=-1&ps=1000&p=" + std::to_string(p) +
                                "&sty=SECUCODE,CHANGE_RATE&filter=" + kXgFilter;
        auto resp = GetHAL()->httpGet(url, hdrs);
        if (!resp.ok) { br_ok = false; break; }
        auto j = PsramJson::parse(resp.body, nullptr, false);
        if (j.is_discarded() || !j.is_object()) { br_ok = false; break; }
        auto rit = j.find("result");
        if (rit == j.end() || !rit->is_object()) { br_ok = false; break; }
        auto dit = rit->find("data");
        if (dit == rit->end() || !dit->is_array() || dit->empty()) { br_ok = false; break; }
        int n = 0;
        for (const auto& x : *dit) {
            n++;
            const double v = jnum(x, "CHANGE_RATE");
            if (v > 0) up++; else if (v < 0) down++; else flat_c++;
        }
        if (n < 1000) break;   // 末页
    }
    if (br_ok && up + down + flat_c >= 1000) s.flat = flat_c;
    else { up = 0; down = 0; }   // flat 保持 -1 = 未取到 (不画涨跌条, 热度 width=50)

    // 3) 口径计算 (oneapp emoCalc 逐行照搬 Vernier emotion_snapshot)
    const auto clampf = [](double v, double a, double b) {
        return v < a ? a : v > b ? b : v;
    };
    const int ms_seen = ms_zt > ms_yzt ? ms_zt : ms_yzt;
    const double width = (up + down) > 0 ? (double)up / (up + down) * 100.0 : 50.0;
    const double promo_rate = n_yzt > 0 ? (double)promoted / n_yzt * 100.0
                            : (s.lu > 0 ? (double)multi / s.lu * 100.0 : 0.0);
    const double premium = n_yzt > 0 ? prem_sum / n_yzt : 0.0;
    const double heat = clampf(std::min(s.lu, 120) * 1.5 * 0.55 + width * 0.35 +
                               std::min(ms_seen, 10) * 3.0, 0, 100);
    const double profit = clampf(50.0 + premium * 12.0 + promo_rate * 0.35 -
                                 (double)s.broken / (std::max(s.lu, 1) + s.broken) * 20.0,
                                 0, 100);
    const double seal = (s.lu + s.broken) > 0 ? (double)s.lu / (s.lu + s.broken) : 0.5;
    const double broken_rate = (s.lu + s.broken) > 0
                             ? (double)s.broken / (s.lu + s.broken) * 100.0 : 0.0;
    const double structure = clampf(seal * 70.0 +
                                    (ms_seen >= 5 ? 25.0 : ms_seen >= 3 ? 20.0 : 12.0) +
                                    (1.0 - broken_rate / 100.0) * 8.0, 0, 100);
    const double ldp = clampf(s.limit_down * 12.0, 0, 100);
    s.score = (float)clampf(0.35 * heat + 0.40 * profit + 0.25 * structure - 0.25 * ldp,
                            0, 100);
    s.promotion_rate = (float)(std::round(promo_rate * 100.0) / 100.0);   // r2 (oneapp 同款)
    s.yesterday_premium = (float)(std::round(premium * 100.0) / 100.0);
    s.broken_rate = (float)(std::round(broken_rate * 100.0) / 100.0);
    s.up = up;
    s.down = down;
    s.wall_at = (int64_t)std::time(nullptr);

    s.ok = true;   // ⚠️ 落盘前置位 (漏设则 apply 永远判 !ok 显示占位, 2027-01-02 实锤)
    { std::lock_guard<std::mutex> lk(_emo_mu); _emo = s; }
    _emo_fail = false;
    _emo_ready = true;
    mclog::tagInfo(TAG, "emo: score={} lu={} zb={} dt={} yzt={} up/flat/down={}/{}/{} qdate={}",
                   (int)s.score, s.lu, s.broken, s.limit_down, n_yzt,
                   s.up, s.flat, s.down, s.qdate);
}

void AppStocks::_applyEmo()
{
    if (!_emo_page) return;
    LvglLockGuard lock;
    EmoSnapshot s;
    {
        std::lock_guard<std::mutex> lk(_emo_mu);
        s = _emo;
    }
    if (!s.ok) {
        // 还没有快照: 指针/分数保持占位, 阶段胶囊给状态 (oneapp emo-phase 同款)
        if (_emo_phase_lbl)
            lv_label_set_text(_emo_phase_lbl,
                              _emo_in_flight ? "情绪数据加载中…" : "暂不可用 · 稍后重试");
        if (_emo_status_lbl) lv_label_set_text(_emo_status_lbl, "");
        return;
    }
    char buf[128];
    if (_emo_phase_lbl)
        lv_label_set_text(_emo_phase_lbl,
                          s.score < 25 ? "冰点" : s.score < 40 ? "退潮"
                          : s.score < 52 ? "启动/修复"
                          : s.score < 68 ? (s.broken_rate > 35 ? "强分歧" : "发酵/主升")
                          : s.score < 82 ? "高潮" : "高潮·警惕分歧");
    if (_emo_status_lbl)
        lv_label_set_text(_emo_status_lbl,
                          s.partial ? "注: 炸板/跌停/昨日涨停池部分未取到, 按缺失池为空计算"
                                    : "");

    // 指针端点: LVGL 角 = 180 + 1.8·score (顺时针), 屏幕 y 向下 sin 直接用
    const double deg = 180.0 + s.score * 1.8;
    const double rad = deg * EMO_PI / 180.0;
    _emo_needle_pts[0] = {EMO_GC_X, EMO_GC_Y};
    _emo_needle_pts[1] = {EMO_GC_X + (int)(EMO_NEEDLE_R * std::cos(rad)),
                          EMO_GC_Y + (int)(EMO_NEEDLE_R * std::sin(rad))};
    lv_line_set_points(_emo_needle, _emo_needle_pts, 2);

    // 分数 + 档位 (oneapp emoLabel 同档: ≥60 红 / 40-60 黄 / <40 绿)
    const uint32_t vcol = s.score >= 60 ? C_UP() : s.score >= 40 ? EMO_AMBER : C_DOWN();
    snprintf(buf, sizeof buf, "%.0f", (double)s.score);
    lv_label_set_text(_emo_score_lbl, buf);
    lv_label_set_text(_emo_verb_lbl,
                      s.score >= 80 ? "强烈看多" : s.score >= 60 ? "看多"
                      : s.score >= 40 ? "观望" : s.score >= 20 ? "谨慎" : "看空");
    lv_obj_set_style_text_color(_emo_verb_lbl, lv_color_hex(vcol), 0);

    // 元信息: 最高连板 · 首板 · 数据日 (非当日才标) · 更新时间
    {
        std::string meta;
        snprintf(buf, sizeof buf, "最高 %d 连板 · 首板 %d 只", s.max_streak, s.first_board);
        meta = buf;
        if (s.qdate > 0) {
            std::time_t now = std::time(nullptr);
            std::tm tmv;
            localtime_r(&now, &tmv);
            const int today = (tmv.tm_year + 1900) * 10000 + (tmv.tm_mon + 1) * 100 +
                              tmv.tm_mday;
            if (s.qdate != today) {
                snprintf(buf, sizeof buf, " · 数据 %02d-%02d", (s.qdate / 100) % 100,
                         s.qdate % 100);
                meta += buf;
            }
        }
        if (s.wall_at > 0) {
            std::tm tmv2;
            std::time_t t = (std::time_t)s.wall_at;
            localtime_r(&t, &tmv2);
            snprintf(buf, sizeof buf, " · 更新 %02d:%02d", tmv2.tm_hour, tmv2.tm_min);
            meta += buf;
        }
        lv_label_set_text(_emo_meta_lbl, meta.c_str());
    }

    // 涨跌家数三段 + 图例 (flat=-1 = 没取到 → 整条隐藏)
    if (s.flat >= 0 && _emo_br_bar) {
        lv_obj_clear_flag(_emo_br_bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(_emo_leg_up, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(_emo_leg_mid, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(_emo_leg_down, LV_OBJ_FLAG_HIDDEN);
        constexpr int BR_W = EMO_BR_X1 - EMO_BR_X0;
        const int tot = std::max(1, s.up + s.flat + s.down);
        const int w_up = BR_W * s.up / tot;
        const int w_mid = BR_W * s.flat / tot;
        lv_obj_set_width(_emo_br_up, w_up);
        lv_obj_set_width(_emo_br_mid, w_mid);
        lv_obj_set_width(_emo_br_down, BR_W - w_up - w_mid);   // 余宽吃齐防缝
        lv_obj_set_x(_emo_br_mid, w_up);
        lv_obj_set_x(_emo_br_down, w_up + w_mid);
        snprintf(buf, sizeof buf, "上涨 %d", s.up);
        lv_label_set_text(_emo_leg_up, buf);
        snprintf(buf, sizeof buf, "平盘 %d", s.flat);
        lv_label_set_text(_emo_leg_mid, buf);
        snprintf(buf, sizeof buf, "下跌 %d", s.down);
        lv_label_set_text(_emo_leg_down, buf);
    } else {
        lv_obj_add_flag(_emo_br_bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(_emo_leg_up, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(_emo_leg_mid, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(_emo_leg_down, LV_OBJ_FLAG_HIDDEN);
    }

    // 四指标行 (oneapp emo-rows 同口径: 行1 涨停优势红/绿, 行2 溢价符号色,
    // 行3 晋级率黄, 行4 炸板率绿)
    if (!_emo_row_val[0]) return;
    // 0) 涨停/跌停
    snprintf(buf, sizeof buf, "%d / %d", s.lu, s.limit_down);
    lv_label_set_text(_emo_row_val[0], buf);
    lv_obj_set_style_text_color(_emo_row_val[0],
                                lv_color_hex(s.lu >= s.limit_down ? C_UP() : C_DOWN()), 0);
    lv_bar_set_value(_emo_row_bar[0],
                     (s.lu + s.limit_down) > 0 ? s.lu * 100 / (s.lu + s.limit_down) : 50,
                     LV_ANIM_OFF);
    lv_obj_set_style_bg_color(_emo_row_bar[0],
                              lv_color_hex(s.lu >= s.limit_down ? C_UP() : C_DOWN()),
                              LV_PART_INDICATOR);
    // 1) 昨日涨停溢价 (±8% 满格, oneapp 同款)
    snprintf(buf, sizeof buf, "%+.2f%%", (double)s.yesterday_premium);
    lv_label_set_text(_emo_row_val[1], buf);
    lv_obj_set_style_text_color(_emo_row_val[1],
                                lv_color_hex(s.yesterday_premium > 0.005f ? C_UP()
                                             : s.yesterday_premium < -0.005f ? C_DOWN()
                                                                             : C_TEXT()),
                                0);
    lv_bar_set_value(_emo_row_bar[1],
                     (int)std::min(100.f, std::max(8.f, std::abs(s.yesterday_premium) / 8.f * 100.f)),
                     LV_ANIM_OFF);
    lv_obj_set_style_bg_color(_emo_row_bar[1],
                              lv_color_hex(s.yesterday_premium >= 0 ? C_UP() : C_DOWN()),
                              LV_PART_INDICATOR);
    // 2) 晋级率 (黄)
    snprintf(buf, sizeof buf, "%.1f%%", (double)s.promotion_rate);
    lv_label_set_text(_emo_row_val[2], buf);
    lv_obj_set_style_text_color(_emo_row_val[2], lv_color_hex(EMO_AMBER), 0);
    lv_bar_set_value(_emo_row_bar[2],
                     (int)std::min(100.f, std::max(0.f, s.promotion_rate)), LV_ANIM_OFF);
    lv_obj_set_style_bg_color(_emo_row_bar[2], lv_color_hex(EMO_AMBER),
                              LV_PART_INDICATOR);
    // 3) 炸板率 (越低越好 → 绿)
    snprintf(buf, sizeof buf, "%.1f%%", (double)s.broken_rate);
    lv_label_set_text(_emo_row_val[3], buf);
    lv_obj_set_style_text_color(_emo_row_val[3], lv_color_hex(C_DOWN()), 0);
    lv_bar_set_value(_emo_row_bar[3],
                     (int)std::min(100.f, std::max(0.f, s.broken_rate)), LV_ANIM_OFF);
    lv_obj_set_style_bg_color(_emo_row_bar[3], lv_color_hex(C_DOWN()), LV_PART_INDICATOR);
}

// ── 榜单三页 (涨幅/跌幅/成交额): 2027-01-02 用户指定改自选股同款 3 行 4 列
//    网格 (20 卡 5 行滚动), 点卡开走势图 ──────────────────────────────────
void AppStocks::_buildRankPage(int k)
{
    static const char* kRankNames[RANK_PAGE_N] = {"涨幅榜", "跌幅榜", "成交额榜"};
    _rank_page[k] = lv_obj_create(_scr);
    lv_obj_set_size(_rank_page[k], SCREEN_W, SCREEN_H);
    lv_obj_set_pos(_rank_page[k], (4 + k) * SCREEN_W, 0);
    lv_obj_set_style_bg_opa(_rank_page[k], LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(_rank_page[k], 0, 0);
    lv_obj_set_style_pad_all(_rank_page[k], 0, 0);
    lv_obj_clear_flag(_rank_page[k], LV_OBJ_FLAG_SCROLLABLE);

    _rank_scroll[k] = lv_obj_create(_rank_page[k]);
    lv_obj_set_size(_rank_scroll[k], SCREEN_W, SCREEN_H - HEADER_H - TICKER_H);
    lv_obj_set_pos(_rank_scroll[k], 0, HEADER_H);
    lv_obj_set_style_bg_opa(_rank_scroll[k], LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(_rank_scroll[k], 0, 0);
    lv_obj_set_style_pad_all(_rank_scroll[k], 0, 0);
    lv_obj_set_scroll_dir(_rank_scroll[k], LV_DIR_VER);
    lv_obj_set_scrollbar_mode(_rank_scroll[k], LV_SCROLLBAR_MODE_OFF);
    lv_obj_clear_flag(_rank_scroll[k], LV_OBJ_FLAG_SCROLL_ELASTIC);

    // 副标题行 (榜名 · 全 A · 前 N · 更新; 随内容滚动; 卡片从 y40 起,
    // 一屏仍 3 整行, 第 4 行完整藏在视口外)
    _rank_sub[k] = lv_label_create(_rank_scroll[k]);
    lv_label_set_text(_rank_sub[k], kRankNames[k]);
    lv_obj_set_style_text_font(_rank_sub[k], zh_font_sm(), 0);
    lv_obj_set_style_text_color(_rank_sub[k], lv_color_hex(C_DIM()), 0);
    lv_obj_set_pos(_rank_sub[k], GRID_X0 + 4, 8);

    for (int i = 0; i < RANK_CNT; i++) {
        const int col = i % GRID_COLS, row = i / GRID_COLS;
        lv_obj_t* card = lv_obj_create(_rank_scroll[k]);
        lv_obj_set_size(card, CARD_W, CARD_H);
        lv_obj_set_pos(card, GRID_X0 + col * (CARD_W + GRID_GAP),
                       40 + row * (CARD_H + GRID_GAP));
        lv_obj_set_style_bg_color(card, lv_color_hex(C_HEADER()), 0);
        lv_obj_set_style_radius(card, 18, 0);
        lv_obj_set_style_border_width(card, 0, 0);
        lv_obj_set_style_pad_all(card, 0, 0);
        lv_obj_set_style_shadow_width(card, 0, 0);
        lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);
        // 点卡开走势图 (oneapp ENTER 同款; 拨页抬起落卡的误触由位移判据排除,
        // 与指数卡同款). k/i 编码进 user_data (事件回调不能捕获)
        lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_user_data(card, (void*)(intptr_t)(k * 100 + i));
        lv_obj_add_event_cb(card, [](lv_event_t* e) {
            auto* self = static_cast<AppStocks*>(lv_event_get_user_data(e));
            const int ki = (int)(intptr_t)lv_obj_get_user_data(
                lv_event_get_current_target_obj(e));
            if (lv_indev_t* indev = lv_indev_active()) {
                lv_point_t p;
                lv_indev_get_point(indev, &p);
                const int dx = p.x - self->_touch_start.x;
                const int dy = p.y - self->_touch_start.y;
                if (abs(dx) > 90 && abs(dx) > abs(dy) * 2) return;
            }
            self->_openRankChart(ki / 100, ki % 100);
        }, LV_EVENT_CLICKED, this);

        lv_obj_t* name = lv_label_create(card);
        lv_label_set_text(name, "--");
        lv_obj_set_style_text_font(name, zh_font_lg(), 0);
        lv_obj_set_style_text_color(name, lv_color_hex(theme::cur().text_soft), 0);
        lv_obj_align(name, LV_ALIGN_TOP_MID, 0, 12);   // 用户指定股票名居中

        // 成交额收底行右缘 (294 窄卡标题行放不下 名+额, 2027-01-02 改版)
        lv_obj_t* amt = lv_label_create(card);
        lv_label_set_text(amt, "");
        lv_obj_set_style_text_font(amt, zh_font_sm(), 0);
        lv_obj_set_style_text_color(amt, lv_color_hex(C_DIM()), 0);
        lv_obj_align(amt, LV_ALIGN_BOTTOM_RIGHT, -16, -10);

        lv_obj_t* price = lv_label_create(card);
        lv_label_set_text(price, "--");
        lv_obj_set_style_text_font(price, &lv_font_montserrat_38, 0);
        lv_obj_set_style_text_color(price, lv_color_hex(C_TEXT()), 0);
        lv_obj_align(price, LV_ALIGN_TOP_MID, 0, 52);

        lv_obj_t* chg = lv_label_create(card);
        lv_label_set_text(chg, "");
        lv_obj_set_style_text_font(chg, &lv_font_montserrat_30, 0);
        lv_obj_set_style_text_color(chg, lv_color_hex(C_TEXT()), 0);
        lv_obj_align(chg, LV_ALIGN_TOP_MID, 0, 100);

        _rank_cards[k][i] = card;
        _rank_name[k][i]  = name;
        _rank_price[k][i] = price;
        _rank_chg[k][i]   = chg;
        _rank_amt[k][i]   = amt;
    }
}

void AppStocks::_fetchRankAsync(int k)
{
    bool expected = false;
    if (!_rank_in_flight[k].compare_exchange_strong(expected, true)) return;
    auto alive = _alive;
    if (!GetHAL()->tryRunDetached([this, alive, k]() {
        if (!*alive) { _rank_in_flight[k] = false; return; }
        _rankFetchWorker(k);
        _rank_in_flight[k] = false;
    }, 16 * 1024)) {
        _rank_in_flight[k] = false;
    }
}

void AppStocks::_rankFetchWorker(int k)
{
    // 0=涨幅榜(降序) 1=跌幅榜(升序) 2=成交额榜(降序), oneapp RANK_DEFS 同款
    static constexpr struct { const char* st; int sr; } kRankDefs[RANK_PAGE_N] = {
        {"CHANGE_RATE", -1}, {"CHANGE_RATE", 1}, {"DEAL_AMOUNT", -1},
    };
    const std::string url =
        std::string(kXgListBase) + "&st=" + kRankDefs[k].st +
        "&sr=" + std::to_string(kRankDefs[k].sr) + "&ps=" + std::to_string(RANK_CNT) +
        "&p=1&sty=SECURITY_CODE,SECUCODE,SECURITY_NAME_ABBR,NEW_PRICE,CHANGE_RATE,"
        "PRE_CLOSE_PRICE,DEAL_AMOUNT&filter=" + kXgFilter;
    auto resp = GetHAL()->httpGet(url, em_headers());
    auto fail = [&](const char* why) {
        mclog::tagWarn(TAG, "rank {} fetch failed ({}) status={} body={:.120}", k, why,
                       resp.status, resp.body);
        _rank_fail_mask.fetch_or(1 << k);
    };
    if (!resp.ok) { fail("http"); return; }
    auto j = PsramJson::parse(resp.body, nullptr, false);
    if (j.is_discarded() || !j.is_object()) { fail("json"); return; }
    auto rit = j.find("result");
    if (rit == j.end() || !rit->is_object()) { fail("result"); return; }
    auto dit = rit->find("data");
    if (dit == rit->end() || !dit->is_array() || dit->empty()) { fail("rows"); return; }

    RankList L;
    for (const auto& x : *dit) {
        RankItem it;
        it.name = jstr(x, "SECURITY_NAME_ABBR");
        // SECUCODE "600519.SH" → qt 码 sh600519 (oneapp rankQtCode 同款;
        // 后缀缺失按首位兜底 6→sh 4/8→bj 其余→sz)
        std::string secu = jstr(x, "SECUCODE");
        if (secu.empty()) secu = jstr(x, "SECURITY_CODE");
        std::string suf, code;
        const size_t dot = secu.rfind('.');
        if (dot != std::string::npos && dot + 1 < secu.size()) {
            code = secu.substr(0, dot);
            suf = secu.substr(dot + 1);
            for (auto& c : suf) c = (char)tolower((unsigned char)c);
        } else {
            code = secu;
        }
        if (suf == "sh" || suf == "sz" || suf == "bj") {
            it.qt_code = suf + code;
        } else if (code.size() == 6) {
            it.qt_code = (code[0] == '6' ? "sh"
                          : (code[0] == '4' || code[0] == '8') ? "bj" : "sz") + code;
        } else {
            continue;
        }
        it.price = (float)jnum(x, "NEW_PRICE");
        it.pct   = (float)jnum(x, "CHANGE_RATE");
        const float pre = (float)jnum(x, "PRE_CLOSE_PRICE");
        it.amt   = (float)jnum(x, "DEAL_AMOUNT");
        // 涨跌额昨收精确算, 缺昨收回 价×pct/100 (oneapp rankRender 同款)
        it.pchg = pre > 0 ? it.price - pre : it.price * it.pct / 100.f;
        it.ok = it.price > 0 && !it.name.empty();
        if (it.ok) L.items.push_back(std::move(it));
    }
    L.ok = !L.items.empty();
    L.ts = (int64_t)std::time(nullptr);
    if (!L.ok) { fail("empty"); return; }
    const int n_rows = (int)L.items.size();
    {
        std::lock_guard<std::mutex> lk(_rank_mu);
        _rank[k] = std::move(L);
    }
    _rank_fail_mask.fetch_and(~(1 << k));
    _rank_ready_mask.fetch_or(1 << k);
    mclog::tagInfo(TAG, "rank {} fetched {} rows", k, n_rows);
}

void AppStocks::_applyRank(int k)
{
    if (k < 0 || k >= RANK_PAGE_N || !_rank_page[k]) return;
    LvglLockGuard lock;
    static const char* kRankNames[RANK_PAGE_N] = {"涨幅榜", "跌幅榜", "成交额榜"};
    RankList L;
    {
        std::lock_guard<std::mutex> lk(_rank_mu);
        L = _rank[k];
    }
    // 副标题: 榜名 · 全 A 股 · 前 N · 更新 HH:MM / 状态
    char buf[96];
    if (L.ok) {
        std::tm tmv;
        std::time_t t = (std::time_t)L.ts;
        localtime_r(&t, &tmv);
        snprintf(buf, sizeof buf, "%s · 全 A 股 · 前 %d · 更新 %02d:%02d",
                 kRankNames[k], (int)L.items.size(), tmv.tm_hour, tmv.tm_min);
    } else {
        snprintf(buf, sizeof buf, "%s · %s", kRankNames[k],
                 _rank_in_flight[k] ? "行情获取中…" : "榜单暂不可用 · 稍后自动重试");
    }
    lv_label_set_text(_rank_sub[k], buf);
    if (!L.ok) return;   // 无数据: 卡片保持 "--"
    for (int i = 0; i < RANK_CNT; i++) {
        if (!_rank_cards[k][i]) continue;
        if (i >= (int)L.items.size() || !L.items[i].ok) {
            lv_label_set_text(_rank_price[k][i], "--");
            lv_label_set_text(_rank_chg[k][i], "");
            lv_label_set_text(_rank_amt[k][i], "");
            continue;
        }
        const RankItem& it = L.items[i];
        lv_label_set_text(_rank_name[k][i], it.name.c_str());
        lv_label_set_text(_rank_price[k][i], fin_fmt(it.price).c_str());
        snprintf(buf, sizeof buf, "%+.2f  %+.2f%%", it.pchg, it.pct);
        lv_label_set_text(_rank_chg[k][i], buf);
        lv_obj_set_style_text_color(_rank_chg[k][i], lv_color_hex(_chgColor(it.pct)), 0);
        const double a = it.amt;
        if (a >= 1e8)      snprintf(buf, sizeof buf, "额 %.2f亿", a / 1e8);
        else if (a >= 1e4) snprintf(buf, sizeof buf, "额 %.0f万", a / 1e4);
        else               snprintf(buf, sizeof buf, "额 %.0f", a);
        lv_label_set_text(_rank_amt[k][i], buf);
    }
}

// 榜单卡点按 → 走势图 (qt 码 = ifzq 码, 与自选/指数同链路)
void AppStocks::_openRankChart(int k, int i)
{
    RankItem it;
    {
        std::lock_guard<std::mutex> lk(_rank_mu);
        if (k < 0 || k >= RANK_PAGE_N) return;
        const auto& items = _rank[k].items;
        if (i < 0 || i >= (int)items.size()) return;
        it = items[i];
    }
    char title[160];
    std::snprintf(title, sizeof(title), "%s  %s", it.name.c_str(),
                  bare_code(it.qt_code).c_str());
    _openChart(title, it.qt_code);
}

// ════════════════════════════════════════════════════════════════════════════
//  底部信息跑马灯 (oneapp fin-ipo / finTickerRender 同款): 17 指数 + 新股申购
//  合幕, 涨红跌绿分段着色, 双份内容平移无缝循环. LVGL9 label 无文本 recolor,
//  逐段独立彩色 label 排进轨道, lv_anim 平移轨道 (75px/s 恒速, oneapp 同速).
// ════════════════════════════════════════════════════════════════════════════
void AppStocks::_buildTicker()
{
    _ticker_cont = lv_obj_create(_scr);
    lv_obj_set_size(_ticker_cont, SCREEN_W, TICKER_H);
    lv_obj_set_pos(_ticker_cont, 0, SCREEN_H - TICKER_H);
    lv_obj_set_style_bg_color(_ticker_cont, lv_color_hex(C_HEADER()), 0);
    lv_obj_set_style_border_width(_ticker_cont, 0, 0);
    lv_obj_set_style_radius(_ticker_cont, 0, 0);
    lv_obj_set_style_pad_all(_ticker_cont, 0, 0);
    lv_obj_clear_flag(_ticker_cont, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(_ticker_cont, LV_OBJ_FLAG_HIDDEN);   // 指数拉到才显示
}

void AppStocks::_rebuildTicker()
{
    if (!_ticker_cont) return;
    // ── 1. 组段列表 (指数段 + 新股段); 内容签名不变则不打断当前滚动 ──
    IndexQuote q[17];
    std::string ipo_seg;
    {
        std::lock_guard<std::mutex> lk(_index_mu);
        for (int i = 0; i < 17; i++) q[i] = _index_quotes[i];
        ipo_seg = _ticker_ipo;
    }
    std::vector<std::pair<std::string, uint32_t>> segs;
    for (int i = 0; i < 17; i++) {
        if (!q[i].ok) continue;
        char b[80];
        snprintf(b, sizeof b, "%s %s %+.2f%%",
                 kIndices[i].name, fin_fmt(q[i].price).c_str(), q[i].chg_pct);
        const uint32_t col = q[i].chg_pct > 0.005f ? C_UP()
                           : q[i].chg_pct < -0.005f ? C_DOWN() : C_FLAT();
        segs.push_back({b, col});
    }
    if (!ipo_seg.empty()) segs.push_back({ipo_seg, theme::cur().accent});
    if (segs.size() < 8) {   // 数据没拉全 (刚打开/部分失败) 不滚, 免轨道太短露馅
        lv_obj_add_flag(_ticker_cont, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    std::string sig;
    for (auto& s : segs) { sig += s.first; sig += '|'; }
    if (sig == _ticker_sig) return;   // 15s 轮询但内容没变 → 不重排 (防跳变)
    _ticker_sig = sig;

    // ── 2. 重建轨道: 停旧 anim + 删旧 track (两份内容首尾相接) ──
    if (_ticker_track) {
        lv_anim_delete(_ticker_track, nullptr);   // 删对象前必须停 anim (悬垂)
        lv_obj_delete(_ticker_track);
    }
    _ticker_track = lv_obj_create(_ticker_cont);
    lv_obj_set_style_bg_opa(_ticker_track, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(_ticker_track, 0, 0);
    lv_obj_set_style_pad_all(_ticker_track, 0, 0);
    lv_obj_clear_flag(_ticker_track, LV_OBJ_FLAG_SCROLLABLE);
    int cx = 0;
    auto add_seg = [&](const std::pair<std::string, uint32_t>& s) {
        lv_obj_t* l = lv_label_create(_ticker_track);
        lv_label_set_text(l, s.first.c_str());
        lv_obj_set_style_text_font(l, zh_font_lg(), 0);   // 2026-12-15 用户指定大字
        lv_obj_set_style_text_color(l, lv_color_hex(s.second), 0);
        lv_obj_align(l, LV_ALIGN_LEFT_MID, cx, 0);
        lv_obj_update_layout(l);              // 立即量宽 (LV_SIZE_CONTENT)
        cx += lv_obj_get_width(l) + 64;       // 段间距
    };
    for (int copy = 0; copy < 2; copy++)
        for (auto& s : segs) add_seg(s);
    const int content_w = cx / 2;
    lv_obj_set_size(_ticker_track, cx, TICKER_H);
    if (content_w < SCREEN_W) {   // 单份不足一屏: 双份接不缝, 先藏着等数据齐
        lv_obj_add_flag(_ticker_cont, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    lv_obj_clear_flag(_ticker_cont, LV_OBJ_FLAG_HIDDEN);

    // ── 3. 恒速平移: 0 → -单份宽 循环 (一份滚出即一份滚入 = 无缝) ──
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, _ticker_track);
    lv_anim_set_exec_cb(&a, (lv_anim_exec_xcb_t)lv_obj_set_x);
    lv_anim_set_values(&a, 0, -content_w);
    const uint32_t dur_s = content_w / 75 < 30 ? 30 : content_w / 75;   // oneapp 同速 75px/s
    lv_anim_set_duration(&a, dur_s * 1000);
    lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
    lv_anim_start(&a);
}

// 新股申购段 worker (东财直连, ipo_direct 30 分钟缓存与主页共享; 打开时拉一次)
void AppStocks::_fetchIpoAsync()
{
    std::shared_ptr<bool> alive = _alive;
    GetHAL()->tryRunDetached([this, alive]() {
        std::string t, seg;
        if (*alive && ipo_direct::fetchText(t)) {
            seg = t;
            for (auto& c : seg)
                if (c == '\n') c = ' ';   // 首页格式「新股申购\nXX股 MM-DD」→ 单行
        }
        {
            std::lock_guard<std::mutex> lk(_index_mu);
            _ticker_ipo = std::move(seg);
        }
        _ipo_ready.store(true);   // onRunning → _rebuildTicker
    }, 16 * 1024);
}

// ════════════════════════════════════════════════════════════════════════════
//  大宗商品 · 加密货币页: 23 项 (贵金属/基本金属/能源/农产品/加密货币 顺序保留),
//  2027-01-02 用户指定改自选股同款 3 行 4 列网格 (去分组标题); 腾讯 hf_ 外盘
//  一次拉全 + gate.io 直连币价; 涨跌渐变上色与指数卡同款; 无二级页 (纯行情卡)
// ════════════════════════════════════════════════════════════════════════════
void AppStocks::_buildCommodPage()
{
    _commod_page = lv_obj_create(_scr);
    lv_obj_set_size(_commod_page, SCREEN_W, SCREEN_H);
    lv_obj_set_pos(_commod_page, 2 * SCREEN_W, 0);   // 更右侧待命
    lv_obj_set_style_bg_opa(_commod_page, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(_commod_page, 0, 0);
    lv_obj_set_style_pad_all(_commod_page, 0, 0);
    lv_obj_clear_flag(_commod_page, LV_OBJ_FLAG_SCROLLABLE);

    // 23 卡超一屏 → 纵向滚动容器承载 (切页/退出走全局 indev 手势, 互不冲突;
    // 清 SCROLL_ELASTIC 防底缘上拨被误判为滚动 — gallery/idea 同款铁律;
    // 底部让出跑马灯条; 首行 y28 与自选页同基线)
    _commod_scroll = lv_obj_create(_commod_page);
    lv_obj_set_size(_commod_scroll, SCREEN_W, SCREEN_H - HEADER_H - TICKER_H);
    lv_obj_set_pos(_commod_scroll, 0, HEADER_H);
    lv_obj_set_style_bg_opa(_commod_scroll, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(_commod_scroll, 0, 0);
    lv_obj_set_style_pad_all(_commod_scroll, 0, 0);
    lv_obj_set_scroll_dir(_commod_scroll, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(_commod_scroll, LV_SCROLLBAR_MODE_OFF);
    lv_obj_clear_flag(_commod_scroll, LV_OBJ_FLAG_SCROLL_ELASTIC);

    for (int i = 0; i < CMD_N; i++) {
        const int col = i % GRID_COLS, row = i / GRID_COLS;
        lv_obj_t* card = lv_obj_create(_commod_scroll);
        lv_obj_set_size(card, CARD_W, CARD_H);
        lv_obj_set_pos(card, GRID_X0 + col * (CARD_W + GRID_GAP),
                       28 + row * (CARD_H + GRID_GAP));
        lv_obj_set_style_bg_color(card, lv_color_hex(C_HEADER()), 0);
        lv_obj_set_style_radius(card, 18, 0);
        lv_obj_set_style_border_width(card, 0, 0);
        lv_obj_set_style_pad_all(card, 0, 0);
        lv_obj_set_style_shadow_width(card, 0, 0);
        lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_clear_flag(card, LV_OBJ_FLAG_CLICKABLE);   // 无二级页 (纯行情卡)

        // 名称 (左上) + 单位 (右上小字)
        lv_obj_t* name = lv_label_create(card);
        lv_label_set_text(name, kCommods[i].name);
        lv_obj_set_style_text_font(name, zh_font_lg(), 0);
        lv_obj_set_style_text_color(name, lv_color_hex(theme::cur().text_soft), 0);
        lv_obj_align(name, LV_ALIGN_TOP_LEFT, 20, 14);

        lv_obj_t* unit = lv_label_create(card);
        lv_label_set_text(unit, kCommods[i].unit);
        lv_obj_set_style_text_font(unit, zh_font_sm(), 0);   // 中文单位 (montserrat 无汉字)
        lv_obj_set_style_text_color(unit, lv_color_hex(C_DIM()), 0);
        lv_obj_align(unit, LV_ALIGN_TOP_RIGHT, -16, 20);

        lv_obj_t* price = lv_label_create(card);
        lv_label_set_text(price, "--");
        lv_obj_set_style_text_font(price, &lv_font_montserrat_38, 0);
        lv_obj_set_style_text_color(price, lv_color_hex(C_TEXT()), 0);
        lv_obj_align(price, LV_ALIGN_TOP_MID, 0, 58);

        // 「+x.xx  +y.yy%」合并一行 (oneapp fchg 同款)
        lv_obj_t* chg = lv_label_create(card);
        lv_label_set_text(chg, "");
        lv_obj_set_style_text_font(chg, &lv_font_montserrat_30, 0);
        lv_obj_set_style_text_color(chg, lv_color_hex(C_TEXT()), 0);
        lv_obj_align(chg, LV_ALIGN_TOP_MID, 0, 108);

        _commod_cards[i] = card;
        _commod_name[i]  = name;
        _commod_unit[i]  = unit;
        _commod_price[i] = price;
        _commod_chg[i]   = chg;
    }
}

void AppStocks::_fetchCommodAsync()
{
    bool expected = false;
    if (!_commod_in_flight.compare_exchange_strong(expected, true)) return;
    auto alive = _alive;
    // 腾讯 GBK 响应体较大 (9 代码) + nlohmann 解析 → 32KB 栈 (PSRAM)
    if (!GetHAL()->tryRunDetached([this, alive]() {
        if (!*alive) { _commod_in_flight = false; return; }
        _commodFetchWorker();
        _commod_in_flight = false;
    }, 32 * 1024)) {
        _commod_in_flight = false;
    }
}

void AppStocks::_commodFetchWorker()
{
    CommodQuote q[CMD_N];
    bool any = false;

    // 1) 腾讯外盘 21 代码 (hf_ 逗号分隔 — 只取数字字段, GBK 不解码).
    //    hf_ 字段布局 (探针实锤, oneapp 同款): [0]价 [1]涨跌% [4]高 [5]低
    //    [7]昨结 [8]开; 涨跌额用昨结精确算 (原 价×pct 近似).
    {
        std::string url = "https://qt.gtimg.cn/q=";
        bool first = true;
        for (int i = 0; i < CMD_N; i++) {
            if (!kCommods[i].tencent) continue;   // 加密货币走 gate.io 直连
            if (!first) url += ',';
            url += kCommods[i].tencent;
            first = false;
        }
        auto resp = GetHAL()->httpGet(url);
        if (resp.ok) {
            for (int i = 0; i < CMD_N; i++) {
                if (!kCommods[i].tencent) continue;
                const std::string code = kCommods[i].tencent;
                const std::string key = "v_" + code + "=\"";
                const size_t p = resp.body.find(key);
                if (p == std::string::npos) continue;
                const size_t v0 = p + key.size();
                const size_t v1 = resp.body.find('"', v0);
                if (v1 == std::string::npos) continue;
                auto field = [&](int n) -> std::string {
                    size_t f = v0;
                    for (int k = 0; k < n; k++) {
                        f = resp.body.find(',', f);
                        if (f == std::string::npos || f >= v1) return "";
                        f++;
                    }
                    size_t e = resp.body.find(',', f);
                    if (e == std::string::npos || e > v1) e = v1;
                    return resp.body.substr(f, e - f);
                };
                try {
                    auto num = [&](int n) {
                        const std::string s = field(n);
                        return s.empty() ? 0.f : std::stof(s);
                    };
                    const float price = num(0);
                    if (price <= 0) continue;
                    const float prev = num(7);   // 昨结
                    char buf[32];
                    snprintf(buf, sizeof buf, "%.*f", kCommods[i].dec, price);
                    q[i].value = buf;
                    q[i].chg_pct = num(1);
                    if (prev > 0) q[i].chg = price - prev;
                    q[i].ok = true;
                    any = true;
                } catch (...) {}
            }
        }
    }

    // 2) 加密货币 — 设备直连 gate.io spot tickers (2026-11-15 去 OrangePi,
    //    oneapp 同源). 响应是数组: last / change_percentage / high_24h / low_24h
    {
        const int gate_idx[2] = {21, 22};   // 比特币 / 以太坊
        const char* gate_pair[2] = {"BTC_USDT", "ETH_USDT"};
        for (int g = 0; g < 2; g++) {
            const int i = gate_idx[g];
            auto gresp = GetHAL()->httpGet(
                std::string("https://api.gateio.ws/api/v4/spot/tickers?currency_pair=") +
                gate_pair[g]);
            if (!gresp.ok) continue;
            try {
                auto j = PsramJson::parse(gresp.body, nullptr, false);
                if (j.is_discarded() || !j.is_array() || j.empty()) continue;
                const auto& it = j[0];
                const std::string last = it.value("last", std::string());
                const float pct = std::stof(it.value("change_percentage",
                                                     std::string("0")));
                const float price = std::stof(last);
                if (price <= 0) continue;
                char buf[32];
                std::snprintf(buf, sizeof buf, "%.*f", kCommods[i].dec, price);
                q[i].value = buf;
                q[i].chg_pct = pct;
                q[i].chg = price * pct / 100.f;   // gate 只给百分比, 按价近似 (oneapp 同款)
                q[i].ok = true;
                any = true;
            } catch (...) {}
        }
    }

    {
        std::lock_guard<std::mutex> lk(_commod_mu);
        for (int i = 0; i < CMD_N; i++) _commod_quotes[i] = q[i];
    }
    _commod_ready.store(any);
}

void AppStocks::_applyCommods()
{
    LvglLockGuard lock;
    CommodQuote c[CMD_N];
    {
        std::lock_guard<std::mutex> lk(_commod_mu);
        for (int i = 0; i < CMD_N; i++) c[i] = _commod_quotes[i];
    }
    // 渐变端点: 本页可见行情中的最大涨幅/最大跌幅 (指数卡/自选股卡同款)
    float max_chg = 0, min_chg = 0;
    for (int i = 0; i < CMD_N; i++) {
        if (!c[i].ok) continue;
        max_chg = c[i].chg_pct > max_chg ? c[i].chg_pct : max_chg;
        min_chg = c[i].chg_pct < min_chg ? c[i].chg_pct : min_chg;
    }
    for (int i = 0; i < CMD_N; i++) {
        if (!_commod_cards[i]) continue;
        if (!c[i].ok) {
            lv_obj_set_style_text_color(_commod_price[i], lv_color_hex(C_DIM()), 0);
            lv_label_set_text(_commod_price[i], "--");
            lv_label_set_text(_commod_chg[i], "");
            continue;
        }
        const bool up = c[i].chg_pct > 0.005f, down = c[i].chg_pct < -0.005f;
        constexpr uint32_t UP_DARK   = 0x8A2B20;
        constexpr uint32_t DOWN_DARK = 0x1F6B4E;
        uint32_t bg = C_HEADER();
        if (up || down) {
            const float max_up   = max_chg > 0 ? max_chg : 0;
            const float max_down = min_chg < 0 ? -min_chg : 0;
            const float t = up ? (max_up > 0 ? 1 - c[i].chg_pct / max_up : 1)
                               : (max_down > 0 ? 1 - (-c[i].chg_pct / max_down) : 1);
            bg = lerp_color(up ? UP_DARK : DOWN_DARK, up ? C_UP() : C_DOWN(), t);
        }
        const uint32_t fg  = (up || down) ? 0xFFFFFF : C_TEXT();
        const uint32_t fg2 = (up || down) ? 0xFFFFFF : C_DIM();
        lv_obj_set_style_bg_color(_commod_cards[i], lv_color_hex(bg), 0);
        lv_obj_set_style_text_color(_commod_name[i],  lv_color_hex(fg2), 0);
        lv_obj_set_style_text_color(_commod_unit[i],  lv_color_hex(fg2), 0);
        lv_obj_set_style_text_color(_commod_price[i], lv_color_hex(fg), 0);
        lv_label_set_text(_commod_price[i], c[i].value.c_str());
        char buf[96];
        snprintf(buf, sizeof buf, "%+.2f  %+.2f%%", c[i].chg, c[i].chg_pct);
        lv_label_set_text(_commod_chg[i], buf);
        lv_obj_set_style_text_color(_commod_chg[i], lv_color_hex(fg), 0);
    }
}

void AppStocks::_destroyUi()
{
    LvglLockGuard lock;
    *_alive = false;  // any stale/in-flight gesture callback must no-op from here on
    _removeSwipeGesture();
    _closeDetail();
    if (_scr) {
        lv_obj_delete(_scr);
        _scr = nullptr;
    }
    _cards.clear(); _card_name.clear(); _card_price.clear();
    _card_chg.clear();
    _n_cards = 0;
    _stocks_scroll = nullptr;
    _add_tile = nullptr;
    _em_tile = nullptr;
    _empty_label = nullptr;
    if (_toast_timer) { lv_timer_delete(_toast_timer); _toast_timer = nullptr; }
    _toast_lbl = nullptr;
    if (GetHAL()->lvKbGroup && _add_ta) lv_group_remove_obj(_add_ta);   // 防组内悬垂
    _add_modal = _add_ta = _add_kb = _add_hint = nullptr;   // _scr 删除即随之销毁
    _add_closing = false;                                  // 在飞的延迟关闭回调看到空指针跳过
    // 删除确认态随屏销毁 (只清指针, 不碰已删对象)
    _del_pending_card = nullptr;
    _del_pending_idx = -1;
    _del_suppress = false;
    for (int i = 0; i < PAGE_N; i++) _page_tab_btn[i] = nullptr;
    // 跑马灯: 先停 anim 再清指针 (轨道对象随 _scr 删除, anim 悬垂必崩)
    if (_ticker_track) {
        lv_anim_delete(_ticker_track, nullptr);
        _ticker_track = nullptr;
    }
    _ticker_cont = nullptr;
    _ticker_sig.clear();
    for (int i = 0; i < 17; i++)
        _index_cards[i] = _index_name[i] = _index_price[i] =
        _index_chg[i] = _index_amt[i] = nullptr;
    for (int i = 0; i < CMD_N; i++)
        _commod_cards[i] = _commod_name[i] = _commod_unit[i] = _commod_price[i] =
        _commod_chg[i] = nullptr;
    _stocks_page = _index_page = _commod_page = _commod_scroll = _index_scroll = nullptr;
    // 情绪页/榜单页 handles 随 _scr 删除 (子对象不单独清, apply 入口看页指针)
    _emo_page = _emo_score_lbl = _emo_verb_lbl = _emo_phase_lbl = nullptr;
    _emo_needle = _emo_pivot = _emo_phase_chip = _emo_meta_lbl = _emo_status_lbl = nullptr;
    for (int i = 0; i < 3; i++) _emo_gauge_arc[i] = nullptr;
    _emo_br_bar = _emo_br_up = _emo_br_mid = _emo_br_down = nullptr;
    _emo_leg_up = _emo_leg_mid = _emo_leg_down = nullptr;
    for (int i = 0; i < 4; i++) {
        _emo_row_title[i] = nullptr;
        _emo_row_val[i] = nullptr;
        _emo_row_bar[i] = nullptr;
    }
    // KV 自选同步 staged 数据清掉 (_kv_last_sig 保留 —— 跨会话防回声)
    {
        std::lock_guard<std::mutex> lk(_kv_mu);
        _kv_watch_cloud.clear();
        _kv_watch_ok = false;
    }
    for (int k = 0; k < RANK_PAGE_N; k++) {
        _rank_page[k] = _rank_sub[k] = _rank_scroll[k] = nullptr;
        for (int i = 0; i < RANK_CNT; i++)
            _rank_cards[k][i] = _rank_name[k][i] =
            _rank_price[k][i] = _rank_chg[k][i] = _rank_amt[k][i] = nullptr;
    }
    _page = 0;
    _last_index_ms = 0;
    _last_commod_ms = 0;
    _last_emo_ms = 0;
    for (int k = 0; k < RANK_PAGE_N; k++) _last_rank_ms[k] = 0;
    if (_poll_timer) { lv_timer_delete(_poll_timer); _poll_timer = nullptr; }
    _alive = std::make_shared<bool>(true);  // fresh flag for the next _buildUi/_installSwipeGesture
}

// Swipe-up-to-exit, registered on the persistent global pointer indev instead
// of a back button (see the comment where the old button used to be built).
// user_data is a heap SwipeCtx (app + weak_ptr<bool> alive), not a raw `this`:
// lv_indev_remove_event_cb_with_user_data isn't guaranteed to win the race
// against an event already in flight, and touching `app` from a stale
// callback after teardown is exactly the crash this whole change fixes.
// SwipeCtx is intentionally never freed — see app_ha/view/view.cpp's
// ExitCbCtx for the identical, already-proven pattern and rationale.
namespace {
struct SwipeCtx {
    AppStocks* app;
    std::weak_ptr<bool> alive;
    int press_x = -1, press_y = -1;   // 横向切页位移判定起点
    int target_page = -1;             // 切页目标 (lv_async_call 不能带捕获 lambda)
};
}  // namespace

void AppStocks::_installSwipeGesture()
{
    _removeSwipeGesture();
    lv_indev_t* indev = lv_indev_get_next(nullptr);
    while (indev) {
        if (lv_indev_get_type(indev) == LV_INDEV_TYPE_POINTER) {
            _gesture_ctx = new SwipeCtx{this, _alive};
            // 卡片长按开走势图阈值: 用户指定 0.5s (默认 400ms)
            lv_indev_set_long_press_time(indev, 500);
            // 横向切页: LVGL 的 GESTURE 依赖速度阈值, 合成/慢速滑动常常不触发.
            // 这里用 PRESSING 记录起点 + RELEASE 判定位移, 与 GESTURE 双轨并行.
            lv_indev_add_event_cb(indev, [](lv_event_t* e) {
                lv_indev_t* dev = static_cast<lv_indev_t*>(lv_event_get_target(e));
                auto* ctx = static_cast<SwipeCtx*>(lv_event_get_user_data(e));
                auto alive = ctx->alive.lock();
                if (!alive || !*alive) return;
                // 前台守卫 (全 app 双守卫铁律): indev 手势广播给所有钩子, 本 app
                // 不在前台时绝不切页/退出 (2026-11-05 残留钩子在工具页上拨反复
                // openApp(工具页) 实锤)
                if (!ctx->app->_scr || lv_screen_active() != ctx->app->_scr) return;
                if (lv_event_get_code(e) == LV_EVENT_PRESSED) {
                    // 起点只在按下瞬间记一次: PRESSING 每个 tick 都发, 若在
                    // PRESSING 里刷新起点, 到抬起时起点已被刷成释放前最后位置,
                    // 位移恒≈0 (2026-10-27 实锤: 翻页位移判别因此失效).
                    lv_point_t p;
                    lv_indev_get_point(dev, &p);
                    ctx->press_x = p.x; ctx->press_y = p.y;
                    ctx->app->_touch_start = p;   // 供 _showDetail/上拨退出判定用
                    // 新手势开始: 清掉上次长按残留的 CLICKED 抑制旗标 (oneapp
                    // finDelSuppress 同款), 否则长按后拖走松手, 旗标会吞掉
                    // 下一次正常点击
                    ctx->app->_del_suppress = false;
                    return;
                }
                if (lv_event_get_code(e) == LV_EVENT_RELEASED) {
                    // 走势图弹窗打开期间: 屏内拨动不再翻页/退出 (全屏弹窗下
                    // 误翻页在背后不可见, 上拨还会误退 app)
                    if (ctx->app->_detail_modal || ctx->app->_add_modal) return;
                    lv_point_t p;
                    lv_indev_get_point(dev, &p);
                    const int dx = p.x - ctx->press_x, dy = p.y - ctx->press_y;
                    // 横向位移 > 90px 且明显大于纵向 → 切页 (方向感知:
                    // 左拨 dx<0 = 看右边页, 右拨 dx>0 = 看左边页; 七页循环)
                    if (abs(dx) > 90 && abs(dx) > abs(dy) * 2) {
                        const int target = dx < 0 ? (ctx->app->_page + 1) % PAGE_N
                                                  : (ctx->app->_page + PAGE_N - 1) % PAGE_N;
                        auto* app_ctx = new SwipeCtx{ctx->app, ctx->alive, -1, -1, target};
                        lv_async_call([](void* u) {
                            auto* c = static_cast<SwipeCtx*>(u);
                            auto a = c->alive.lock();
                            if (a && *a) c->app->_setPage(c->target_page);
                            delete c;
                        }, app_ctx);
                        return;
                    }
                    // 上拨退出: 只认「从屏幕最下缘往上拨」(y>650, 下缘 10%,
                    // 在卡片网格之外的边缘带). 首版 540 (75%) 与第三行卡片
                    // (y≈464-670) 大面积重叠, 中下位置的滚动拖动起点落进
                    // 540-670 区间被误退 (2026-10-27 串口实锤 press_y=545/548
                    // 压线退出). 其余位置纵向拖动一律归列表滚动.
                    const bool from_bottom = ctx->press_y > 650;
                    if (from_bottom && dy < -120 && abs(dy) > abs(dx) * 2) {
                        auto* app_ctx = new SwipeCtx{ctx->app, ctx->alive};
                        lv_async_call([](void* u) {
                            auto* c = static_cast<SwipeCtx*>(u);
                            auto a = c->alive.lock();
                            if (a && *a) c->app->_requestExitOnce();
                            delete c;
                        }, app_ctx);
                    }
                    return;
                }
            }, LV_EVENT_ALL, _gesture_ctx);
            lv_indev_add_event_cb(indev, [](lv_event_t* e) {
                auto* ctx = static_cast<SwipeCtx*>(lv_event_get_user_data(e));
                auto alive = ctx->alive.lock();
                if (!alive || !*alive) return;
                if (!ctx->app->_scr || lv_screen_active() != ctx->app->_scr) return;   // 前台守卫
                if (ctx->app->_detail_modal || ctx->app->_add_modal) return;   // 弹窗期间手势全屏蔽
                lv_indev_t* dev = static_cast<lv_indev_t*>(lv_event_get_target(e));
                const lv_dir_t dir = lv_indev_get_gesture_dir(dev);
                if (dir == LV_DIR_TOP) {
                    // 只认「从屏幕最下缘往上拨」(y>650, 与 RELEASED 路径同判据);
                    // 其余位置的上拨全部归列表滚动, 不退出.
                    if (ctx->app->_touch_start.y <= 650) return;
                    // Defer: don't tear down _scr synchronously from inside indev dispatch.
                    auto* app_ctx = new SwipeCtx{ctx->app, ctx->alive};
                    lv_async_call([](void* u) {
                        auto* c = static_cast<SwipeCtx*>(u);
                        auto a = c->alive.lock();
                        if (a && *a) c->app->_requestExitOnce();
                        delete c;
                    }, app_ctx);
                } else if (dir == LV_DIR_LEFT || dir == LV_DIR_RIGHT) {
                    // 左拨 → 下一页, 右拨 → 上一页 (七页循环, 与 RELEASED 轨同语义)
                    const int target = dir == LV_DIR_LEFT ? (ctx->app->_page + 1) % PAGE_N
                                                          : (ctx->app->_page + PAGE_N - 1) % PAGE_N;
                    auto* app_ctx = new SwipeCtx{ctx->app, ctx->alive, -1, -1, target};
                    lv_async_call([](void* u) {
                        auto* c = static_cast<SwipeCtx*>(u);
                        auto a = c->alive.lock();
                        if (a && *a) c->app->_setPage(c->target_page);
                        delete c;
                    }, app_ctx);
                }
            }, LV_EVENT_GESTURE, _gesture_ctx);
            _gesture_indev = indev;
            break;
        }
        indev = lv_indev_get_next(indev);
    }
}

void AppStocks::_removeSwipeGesture()
{
    if (_gesture_indev) {
        lv_indev_remove_event_cb_with_user_data(_gesture_indev, nullptr, _gesture_ctx);
        _gesture_indev = nullptr;
    }
    // _gesture_ctx intentionally not freed — see its allocation site.
}


void AppStocks::_showDetail(int row_idx)
{
    // 两页切换是 obj_set_pos 而非滚动容器, 横向拨动时抬起会落在卡片上并被
    // LVGL 当 CLICKED (2026-10-27 实锤: 拨到指数页必弹分时图). 用位移量排除:
    // 与 _installSwipeGesture 同判据 — 横向 >90px 且远大于纵向 = 翻页, 不是点击.
    if (lv_indev_t* indev = lv_indev_active()) {
        lv_point_t p;
        lv_indev_get_point(indev, &p);
        const int dx = p.x - _touch_start.x, dy = p.y - _touch_start.y;
        if (abs(dx) > 90 && abs(dx) > abs(dy) * 2) return;
    }
    StockItem s;
    {
        std::lock_guard<std::mutex> lk(_items_mu);
        if (row_idx < 0 || row_idx >= (int)_items.size()) return;
        s = _items[row_idx];
    }
    // 标题固定部分只放名称+代码; 价格/涨跌/指标进跑马灯 (用户指定)
    char title[160];
    std::snprintf(title, sizeof(title), "%s  %s",
                  s.name.c_str(), bare_code(s.code).c_str());
    // code 已是 qt 代码 (sh/sz/bj+6位), 直接作 ifzq 代码; 带 watch 代码进弹窗,
    // 弹窗里多一个「删除自选」按钮 (oneapp 的 d 删除键).
    _openChart(title, s.code, s.code);
}

// 全屏走势图弹窗 (个股/指数共用): 顶部两行 = 8 周期页签行 (分时/5分/15分/
// 30分/60分/日K/周K/月K, oneapp chart-tabs 同款) + 标题/指标行, 画布从 y=104
// 铺满其余. ifzq_code 由调用方映射好 (个股 sh/sz/bj+6位; 指数原样或去 r_).
// watch_code 非空 = 从自选股打开, 左下角多一个「删除自选」按钮.
// 默认视图 = 日K (oneapp ENTER 语义); 分时+日K 首屏一起拉, 其余周期点页签懒加载.
void AppStocks::_openChart(const std::string& title, const std::string& ifzq_code,
                           const std::string& watch_code)
{
    LvglLockGuard lock;
    if (!_scr) return;
    _closeDetail();

    // 视图复位到日K (oneapp ENTER 语义), K线窗口复位全量 —— 必须在建页签前,
    // 页签初始选中态按它摆
    _chart_view = 5;
    _kline_win = 0;
    _chart_cross_i = -1;
    _chart_cross_pin = false;
    _cg = ChartGeom{};

    _detail_modal = lv_obj_create(_scr);
    lv_obj_set_size(_detail_modal, SCREEN_W, SCREEN_H);
    lv_obj_set_pos(_detail_modal, 0, 0);
    lv_obj_set_style_bg_color(_detail_modal, lv_color_hex(C_HEADER()), 0);
    lv_obj_set_style_border_width(_detail_modal, 0, 0);
    lv_obj_set_style_radius(_detail_modal, 0, 0);
    lv_obj_set_style_pad_all(_detail_modal, 0, 0);
    lv_obj_clear_flag(_detail_modal, LV_OBJ_FLAG_SCROLLABLE);

    // ── 第一行: 8 周期页签 (CHECKABLE: 选中态 accent 底白字) ──
    {
        const char* tab_names[CHART_V_N] = {"分时", "5分", "15分", "30分",
                                            "60分", "日K", "周K", "月K"};
        for (int i = 0; i < CHART_V_N; i++) {
            lv_obj_t* btn = lv_button_create(_detail_modal);
            lv_obj_set_size(btn, 118, 48);
            lv_obj_set_pos(btn, 16 + i * (118 + 8), 8);
            lv_obj_set_style_bg_color(btn, lv_color_hex(0x33363A), 0);
            lv_obj_set_style_bg_color(btn, lv_color_hex(theme::cur().accent),
                                      LV_STATE_CHECKED);
            lv_obj_set_style_text_color(btn, lv_color_hex(C_DIM()), 0);   // 继承给 label
            lv_obj_set_style_text_color(btn, lv_color_hex(0xFFFFFF), LV_STATE_CHECKED);
            lv_obj_set_style_radius(btn, 10, 0);
            lv_obj_add_flag(btn, LV_OBJ_FLAG_CHECKABLE);
            lv_obj_clear_flag(btn, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_set_user_data(btn, (void*)(intptr_t)i);
            lv_obj_add_event_cb(btn, [](lv_event_t* e) {
                auto* self = static_cast<AppStocks*>(lv_event_get_user_data(e));
                lv_obj_t* tab = lv_event_get_current_target_obj(e);
                self->_onChartTab((int)(intptr_t)lv_obj_get_user_data(tab), tab);
            }, LV_EVENT_CLICKED, this);
            lv_obj_t* lbl = lv_label_create(btn);
            lv_label_set_text(lbl, tab_names[i]);
            lv_obj_set_style_text_font(lbl, zh_font_sm(), 0);
            lv_obj_center(lbl);
            _chart_tab_btn[i] = btn;
            if (i == _chart_view) lv_obj_add_state(btn, LV_STATE_CHECKED);
        }
    }

    // 关闭钮 (页签行最右)
    lv_obj_t* close_btn = lv_button_create(_detail_modal);
    lv_obj_set_size(close_btn, 150, 48);
    lv_obj_align(close_btn, LV_ALIGN_TOP_RIGHT, -16, 8);
    lv_obj_set_style_bg_color(close_btn, lv_color_hex(theme::cur().accent), 0);
    lv_obj_set_style_radius(close_btn, 10, 0);
    lv_obj_t* cl = lv_label_create(close_btn);
    lv_label_set_text(cl, "关闭");
    lv_obj_set_style_text_font(cl, zh_font_sm(), 0);
    lv_obj_set_style_text_color(cl, lv_color_hex(0xFFFFFF), 0);
    lv_obj_center(cl);
    lv_obj_add_event_cb(close_btn, [](lv_event_t* e) {
        static_cast<AppStocks*>(lv_event_get_user_data(e))->_closeDetail();
    }, LV_EVENT_CLICKED, this);

    // ── 第二行: 标题 + 指标跑马灯 (成交额/换手/量比/PE, worker 从
    //    minute/query 内嵌 qt 节点解析) ──
    lv_obj_t* title_lbl = lv_label_create(_detail_modal);
    lv_label_set_text(title_lbl, title.c_str());
    lv_obj_set_style_text_font(title_lbl, zh_font_lg(), 0);
    lv_obj_set_style_text_color(title_lbl, lv_color_hex(C_TEXT()), 0);
    lv_obj_align(title_lbl, LV_ALIGN_TOP_LEFT, 16, 62);

    {
        const int title_w = (int)lv_txt_get_width(title.c_str(),
                                                  (uint32_t)title.size(),
                                                  zh_font_lg(), 0);
        const int mx = 16 + title_w + 24;
        const int mw = 1280 - 24 - mx;
        _chart_marquee = lv_label_create(_detail_modal);
        lv_label_set_long_mode(_chart_marquee, LV_LABEL_LONG_SCROLL_CIRCULAR);
        lv_obj_set_width(_chart_marquee, mw > 60 ? mw : 60);
        lv_label_set_text(_chart_marquee, "指标加载中…");
        lv_obj_set_style_text_font(_chart_marquee, zh_font_lg(), 0);   // 与股票名称同字号
        lv_obj_set_style_text_color(_chart_marquee, lv_color_hex(C_TEXT()), 0);
        lv_obj_align(_chart_marquee, LV_ALIGN_TOP_LEFT, mx, 62);
    }

    // canvas: 1280x616 = 全屏 - 顶部两行; RGB565 (堆缓冲, worker 绘制在 UI 线程做)
    // 1.6MB 大块: 设备端 SPIRAM_USE_MALLOC=y, malloc 自动落 PSRAM;
    // 勿用 heap_caps_malloc(MALLOC_CAP_SPIRAM) —— SPIRAM_USE_CAPS_ALLOC
    // 未开时该 cap 分配必返回 NULL (2026-10-27 实锤: 分时图不显示根因).
    // 2026-12-28 由 ARGB8888 (3.2MB) 改 RGB565: 图表全部是不透明实色 (px_* 只写
    // XRGB, 本来就没有 alpha 混合), 屏幕本身就是 RGB565 —— ARGB 画布每次重绘
    // (十字线拖动是全画布 invalidate) LVGL 都要逐像素转一次格式, 纯浪费。
    // 最终落屏颜色相同 (都是 565 量化), 省 1.6MB PSRAM + 去掉转换。
    _chart_pixels = malloc(CHART_W * CHART_H * 2);
    if (_chart_pixels) {
        memset(_chart_pixels, 0, CHART_W * CHART_H * 2);
    } else {
        mclog::tagWarn(TAG, "chart canvas alloc failed");
    }
    _chart_canvas = lv_canvas_create(_detail_modal);
    lv_canvas_set_buffer(_chart_canvas, _chart_pixels, CHART_W, CHART_H, LV_COLOR_FORMAT_RGB565);
    lv_obj_align(_chart_canvas, LV_ALIGN_TOP_LEFT, 0, CHART_TOP);
    // 十字线触摸: 点按钉住/再点取消, 按住拖动跟手 (oneapp 2026-12-20 同款).
    // 弹窗期间全局手势本就全屏蔽 (_installSwipeGesture 双轨都查 _detail_modal),
    // 画布吃掉点击不影响上拨退出语义.
    lv_obj_add_flag(_chart_canvas, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(_chart_canvas, [](lv_event_t* e) {
        static_cast<AppStocks*>(lv_event_get_user_data(e))->_onChartCanvasEvent(e);
    }, LV_EVENT_ALL, this);

    _chart_status = lv_label_create(_detail_modal);
    lv_label_set_text(_chart_status, "行情加载中…");
    lv_obj_set_style_text_font(_chart_status, zh_font_sm(), 0);
    lv_obj_set_style_text_color(_chart_status, lv_color_hex(C_DIM()), 0);
    lv_obj_align(_chart_status, LV_ALIGN_TOP_MID, 0, CHART_TOP + CHART_H / 2 - 10);

    // K线缩放: 实体 +/− 按钮已撤 (2026-12-20 用户指定) → 双指捏合
    // (_pinchPollTick, 30ms lv_timer 轮询 HAL 多点快照)。

    // 从自选股打开 → 左下角「删除自选」(oneapp d 键; 卡片长按也能删).
    // 删除走 lv_async_call: 回调里直接删弹窗祖先会被 LVGL 事件分发踩到
    // (app_lottery 实锤), 延迟到本轮事件之后再整块删。
    if (!watch_code.empty()) {
        _chart_watch_code = watch_code;
        lv_obj_t* del_btn = lv_button_create(_detail_modal);
        lv_obj_set_size(del_btn, 170, 64);
        lv_obj_set_pos(del_btn, 28, 720 - 64 - 24);
        lv_obj_set_style_bg_color(del_btn, lv_color_hex(C_UP()), 0);
        lv_obj_set_style_radius(del_btn, 14, 0);
        lv_obj_add_event_cb(del_btn, [](lv_event_t* e) {
            auto* self = static_cast<AppStocks*>(lv_event_get_user_data(e));
            if (self->_chart_watch_code.empty()) return;
            auto* ctx = new WatchDelCtx{self, self->_chart_watch_code};
            lv_async_call([](void* u) {
                auto* c = static_cast<WatchDelCtx*>(u);
                if (c->app->_scr) c->app->_deleteWatchItem(c->code);
                delete c;
            }, ctx);
        }, LV_EVENT_CLICKED, this);
        lv_obj_t* dl = lv_label_create(del_btn);
        lv_label_set_text(dl, "删除自选");
        lv_obj_set_style_text_font(dl, zh_font_sm(), 0);
        lv_obj_set_style_text_color(dl, lv_color_hex(0xFFFFFF), 0);
        lv_obj_center(dl);
    }

    // K线窗口内最高/最低价 (画布右上角, _drawChartCanvas 填内容; 须在 canvas 之后)
    _chart_hilo = lv_label_create(_detail_modal);
    lv_label_set_text(_chart_hilo, "");
    lv_obj_set_style_text_font(_chart_hilo, zh_font_sm(), 0);
    lv_obj_set_style_text_color(_chart_hilo, lv_color_hex(C_DIM()), 0);
    lv_obj_align(_chart_hilo, LV_ALIGN_TOP_RIGHT, -16, CHART_TOP + 6);

    // 右轴最新价色块 (oneapp _draw_candles 同款: K线视图最新收盘价, 画布右缘)
    _chart_lastprice = lv_label_create(_detail_modal);
    lv_label_set_text(_chart_lastprice, "");
    lv_obj_set_style_text_font(_chart_lastprice, &lv_font_montserrat_24, 0);
    lv_obj_set_style_pad_hor(_chart_lastprice, 10, 0);
    lv_obj_set_style_pad_ver(_chart_lastprice, 4, 0);
    lv_obj_set_style_radius(_chart_lastprice, 6, 0);
    lv_obj_set_style_bg_opa(_chart_lastprice, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(_chart_lastprice, lv_color_hex(0xFFFFFF), 0);
    lv_obj_add_flag(_chart_lastprice, LV_OBJ_FLAG_HIDDEN);

    // 底部时间轴刻度 (oneapp x 轴同款: 分时 3 档固定, K线按数据 4 档;
    // _drawChartCanvas 填内容/摆位)
    for (lv_obj_t*& xt : _chart_xticks) {
        xt = lv_label_create(_detail_modal);
        lv_label_set_text(xt, "");
        lv_obj_set_style_text_font(xt, zh_font_sm(), 0);
        lv_obj_set_style_text_color(xt, lv_color_hex(C_DIM()), 0);
        lv_obj_add_flag(xt, LV_OBJ_FLAG_HIDDEN);
    }

    // 均线图例 (颜色与 _drawChartCanvas 的 ma_col 对应, 仅 K线视图显示),
    // 位置在画布左上角横排 (用户指定). 必须建在 canvas 之后: 画布不透明且
    // LVGL 后建者在上, 先建会被整个盖住 (2026-10-27 实锤: 图例不可见根因).
    {
        const uint32_t leg_col[3] = {0xF1C40F, 0xE91E63, 0x3498DB};  // 黄/品红/蓝
        const char* leg_txt[3] = {"MA5", "MA10", "MA20"};
        const int leg_lx[3] = {16, 86, 158};      // 左上角横排
        for (int k = 0; k < 3; k++) {
            lv_obj_t* leg = lv_label_create(_detail_modal);
            lv_label_set_text(leg, leg_txt[k]);
            lv_obj_set_style_text_font(leg, zh_font_sm(), 0);
            lv_obj_set_style_text_color(leg, lv_color_hex(leg_col[k]), 0);
            lv_obj_align(leg, LV_ALIGN_TOP_LEFT, leg_lx[k], CHART_TOP + 8);
            // 默认视图 = 日K (K线视图) → 图例初始可见; 之后每帧由
            // _drawChartCanvas 按当前视图统一显隐
            _chart_ma_leg[k] = leg;
        }
    }

    // ── 十字线覆盖层 (oneapp drawCross 同款): 右缘价格签 / 底部日期签 /
    //    详情行 (替换指标跑马灯). 必须建在 canvas 之后: 后建者在上,
    //    先建会被不透明画布整个盖住 (同 MA 图例坑)
    _chart_cross_price = lv_label_create(_detail_modal);
    lv_label_set_text(_chart_cross_price, "");
    lv_obj_set_style_text_font(_chart_cross_price, &lv_font_montserrat_24, 0);
    lv_obj_set_style_pad_hor(_chart_cross_price, 10, 0);
    lv_obj_set_style_pad_ver(_chart_cross_price, 4, 0);
    lv_obj_set_style_radius(_chart_cross_price, 6, 0);
    lv_obj_set_style_bg_opa(_chart_cross_price, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(_chart_cross_price, lv_color_hex(0xFFFFFF), 0);
    lv_obj_add_flag(_chart_cross_price, LV_OBJ_FLAG_HIDDEN);

    // 详情行借用指标跑马灯的槽位 (标题右侧, 跑马灯在十字线激活时隐藏) ——
    // 首版放标题行最左 (16,64) 会跟股票名/代码重叠 (2026-12-20 用户实测);
    // 宽度钳到跑马灯位, 超长尾部点点点, 保证永不压标题.
    {
        const int title_w2 = (int)lv_txt_get_width(title.c_str(),
                                                   (uint32_t)title.size(),
                                                   zh_font_lg(), 0);
        const int info_x = 16 + title_w2 + 24;
        const int info_w = 1280 - 24 - info_x;
        _chart_cross_info = lv_label_create(_detail_modal);
        lv_label_set_text(_chart_cross_info, "");
        lv_obj_set_style_text_font(_chart_cross_info, zh_font_sm(), 0);
        lv_obj_set_style_text_color(_chart_cross_info, lv_color_hex(C_TEXT()), 0);
        lv_obj_set_pos(_chart_cross_info, info_x > 40 ? info_x : 40, 66);
        lv_obj_set_width(_chart_cross_info, info_w > 60 ? info_w : 60);
        lv_label_set_long_mode(_chart_cross_info, LV_LABEL_LONG_DOT);
        lv_obj_add_flag(_chart_cross_info, LV_OBJ_FLAG_HIDDEN);
    }

    // 双指捏合缩放轮询 (设备端; 桌面模拟器无多点触摸不建)
#ifndef PLATFORM_BUILD_DESKTOP
    _pinch_timer = lv_timer_create([](lv_timer_t* t) {
        static_cast<AppStocks*>(lv_timer_get_user_data(t))->_pinchPollTick();
    }, 30, this);
#endif

    // 异步拉取分时 + 日K (worker 不碰 LVGL)
    {
        std::lock_guard<std::mutex> lk(_chart_mu);
        _chart = ChartData{};
        _chart_code = ifzq_code;
    }
    _chart_ready.store(false);
    _trySpawnChartWorker(ifzq_code);
}

// 派生分时/K线 worker. 已有 worker 在飞则跳过 (worker 结束时会检查期间产生的新
// 请求并补拉); 派生失败必须还旗标, 否则 _chart_in_flight 永远 true, 之后所有
// 弹窗都卡「行情加载中」(2026-10-27 实锤: 旗标置位后从来没人复位).
void AppStocks::_trySpawnChartWorker(const std::string& code)
{
    if (_chart_in_flight.exchange(true)) return;
    std::shared_ptr<bool> alive = _alive;
    if (!GetHAL()->tryRunDetached([this, code, alive]() {
            _chartFetchWorker(code, alive);
        }, 32 * 1024)) {
        _chart_in_flight.store(false);
    }
}

// 派生单周期懒加载 worker (与首屏 worker 共用同一把 _chart_in_flight 闸,
// 避免两类请求并发; 在飞时点页签直接忽略, 用户再点即可)
void AppStocks::_trySpawnViewWorker(int view, const std::string& code)
{
    if (_chart_in_flight.exchange(true)) return;
    std::shared_ptr<bool> alive = _alive;
    if (!GetHAL()->tryRunDetached([this, view, code, alive]() {
            _chartViewWorker(view, code, alive);
        }, 32 * 1024)) {
        _chart_in_flight.store(false);
    }
}

void AppStocks::_closeDetail()
{
    if (_detail_modal) {
        lv_obj_delete(_detail_modal);
        _detail_modal = nullptr;
    }
    _chart_canvas = _chart_status = _chart_marquee = nullptr;
    _chart_hilo = _chart_lastprice = nullptr;
    _chart_cross_price = _chart_cross_info = nullptr;
    _chart_cross_i = -1;
    _chart_cross_pin = false;
    _cg = ChartGeom{};
    if (_pinch_timer) {
        lv_timer_delete(_pinch_timer);
        _pinch_timer = nullptr;
    }
    _pinch_active = false;
    _pinch_seen = false;
    _pinch_dist_ema = 0;
    for (lv_obj_t*& b : _chart_tab_btn) b = nullptr;
    for (lv_obj_t*& l : _chart_ma_leg) l = nullptr;
    for (lv_obj_t*& x : _chart_xticks) x = nullptr;
    if (_chart_pixels) {           // canvas 缓冲是堆分配, 弹窗关了就还
        free(_chart_pixels);
        _chart_pixels = nullptr;
    }
    _chart_ready.store(false);
    {   // 清当前请求: 在飞的 worker 结束时据此把结果作废、不再补拉
        std::lock_guard<std::mutex> lk(_chart_mu);
        _chart_code.clear();
    }
    _chart_watch_code.clear();
}

// ════════════════════════════════════════════════════════════════════════════
//  走势图数据 (腾讯行情接口, 免 key): 视图 = 分时 + 5/15/30/60分 + 日/周/月K
//  (oneapp 8 周期同款). 打开时 worker 拉分时+日K, 其余周期点页签懒加载
//  (_chartViewWorker). worker 只填 _chart + 置 _chart_ready, 绘制在 UI 线程.
// ════════════════════════════════════════════════════════════════════════════
std::vector<AppStocks::KBar> AppStocks::_parseKlineJson(const std::string& body,
                                                        const std::string& code,
                                                        const char* const* keys,
                                                        int n_keys)
{
    std::vector<KBar> out;
    try {
        auto j = PsramJson::parse(body, nullptr, false);
        if (j.is_discarded() || !j.is_object()) return out;
        const auto& node = j["data"][code.c_str()];
        if (!node.is_object()) return out;
        const PsramJson* arr = nullptr;
        for (int i = 0; i < n_keys && !arr; i++) {
            const auto& a = node[keys[i]];
            if (a.is_array() && !a.empty()) arr = &a;
        }
        if (!arr) return out;
        for (const auto& row : *arr) {
            try {
                if (!row.is_array() || row.size() < 5) continue;
                KBar b;
                b.d = row[0].get<std::string>();
                b.o = std::stof(row[1].get<std::string>());
                b.c = std::stof(row[2].get<std::string>());
                b.h = std::stof(row[3].get<std::string>());
                b.l = std::stof(row[4].get<std::string>());
                // [5] 成交量 (mkline 行该位后有 {} 对象, 只取字符串量)
                b.v = (row.size() > 5 && row[5].is_string())
                          ? std::stof(row[5].get<std::string>()) : 0.f;
                if (b.o == b.o && b.c == b.c && b.h == b.h && b.l == b.l)   // NaN 剔除
                    out.push_back(std::move(b));
            } catch (...) { continue; }
        }
    } catch (...) {}
    return out;
}

void AppStocks::_chartFetchWorker(std::string code, std::shared_ptr<bool> alive)
{
    // code 即 ifzq 代码, 调用方已映射: 个股 sh/sz+6位; 指数 A 股原样、
    // r_hkHSI→hkHSI (去 r_)、usDJI/usIXIC/usINX 原样
    const std::string& prefixed = code;

    ChartData local;

    // ── 分时: ifzq.gtimg.cn/appstock/app/minute/query ──
    //    (2026-12-20 web. 前缀整域被腾讯 WAF 拦 501, 全部改走裸域;
    //     裸域三接口 minute/fqkline/mkline 均活, JSON 结构一致)
    {
        auto resp = GetHAL()->httpGet(
            "https://ifzq.gtimg.cn/appstock/app/minute/query?code=" + prefixed);
        if (resp.ok) {
            try {
                auto j = PsramJson::parse(resp.body, nullptr, false);
                if (!j.is_discarded() && j.value("code", -1) == 0) {
                    const auto& arr = j["data"][prefixed.c_str()]["data"]["data"];
                    if (arr.is_array()) {
                        for (auto& row : arr) {
                            // 每行: "HHMM price cum_volume cum_amount"
                            const std::string line = row.get<std::string>();
                            const size_t sp1 = line.find(' ');
                            const size_t sp2 = line.find(' ', sp1 + 1);
                            if (sp1 == std::string::npos || sp2 == std::string::npos)
                                continue;
                            local.minute_prices.push_back(
                                std::stof(line.substr(sp1 + 1, sp2 - sp1 - 1)));
                        }
                    }
                    // 跑马灯全文: 现价 涨跌 涨跌% + 成交额/换手/量比/PE —— 全部来自
                    // 响应内嵌 qt 节点 (= qt.gtimg 实时数组, GBK 但只取数字字段;
                    // [3]现价 [4]昨收 [31]涨跌 [32]涨跌% [37]成交额(万) [38]换手
                    // [39]PE [49]量比)
                    const auto& qtn = j["data"][prefixed.c_str()]["qt"][prefixed.c_str()];
                    if (qtn.is_array() && qtn.size() > 49) {
                        auto qf = [&](int n) -> std::string {
                            return qtn[n].is_string() ? qtn[n].get<std::string>() : "";
                        };
                        auto num = [](const std::string& sv) -> double {
                            try { return std::stod(sv); } catch (...) { return 0; }
                        };
                        std::string m;
                        char b[48];
                        if (!qf(3).empty()) { std::snprintf(b, sizeof b, "%.2f", num(qf(3))); m += b; }
                        if (!qf(31).empty()) { std::snprintf(b, sizeof b, "  %+.2f", num(qf(31))); m += b; }
                        if (!qf(32).empty()) { std::snprintf(b, sizeof b, "  %+.2f%%", num(qf(32))); m += b; }
                        const std::string amt = qf(37);
                        if (!amt.empty()) {
                            const double v = num(amt);
                            if (v >= 10000) std::snprintf(b, sizeof b, "   成交额 %.2f亿", v / 10000);
                            else std::snprintf(b, sizeof b, "   成交额 %.0f万", v);
                            m += b;
                        }
                        if (!qf(38).empty()) { std::snprintf(b, sizeof b, "   换手 %.2f%%", num(qf(38))); m += b; }
                        if (!qf(49).empty()) { std::snprintf(b, sizeof b, "   量比 %.2f", num(qf(49))); m += b; }
                        if (!qf(39).empty()) { std::snprintf(b, sizeof b, "   PE %.2f", num(qf(39))); m += b; }
                        local.metrics = std::move(m);
                        // 昨收 (分时基准线/涨跌色; oneapp drawMinute 用 qt[4] 同款)
                        if (!qf(4).empty() && num(qf(4)) > 0) {
                            local.has_prev = true;
                            local.prev_close = (float)num(qf(4));
                        }
                    }
                }
            } catch (...) {}
        }
    }

    // ── 日K: fqkline/get, 最近 250 根前复权 (oneapp FIN_FQ.day 同款; 打开默认
    //    视图就是日K, 必须首屏就绪) ──
    {
        auto resp = GetHAL()->httpGet(
            "https://ifzq.gtimg.cn/appstock/app/fqkline/get?param=" +
            prefixed + ",day,,,250,qfq");
        if (resp.ok) {
            const char* keys[] = {"qfqday", "day"};   // 有 qfqday 用 qfqday, 否则 day
            local.kl[4] = _parseKlineJson(resp.body, prefixed, keys, 2);
        }
    }

    local.ok = !local.minute_prices.empty() || !local.kl[4].empty();
    mclog::tagInfo(TAG, "chart fetched: minute={} kline={} ok={}",
                   local.minute_prices.size(), local.kl[4].size(), local.ok);
    // 只把「仍被请求」的结果交给 UI: 在飞期间用户换了股票 (_chart_code 变了)
    // 或已关弹窗 (_chart_code 清空) 时, 本次结果作废; 若有新请求则补拉.
    bool current;
    std::string pending;
    {
        std::lock_guard<std::mutex> lk(_chart_mu);
        current = (_chart_code == code);
        pending = current ? std::string() : _chart_code;
        if (current) _chart = std::move(local);
    }
    _chart_in_flight.store(false);
    if (!pending.empty()) {
        _trySpawnChartWorker(pending);   // 在飞时点开的新股票, 现在补拉
    } else if (current) {
        _chart_ready.store(true);        // onRunning 在 UI 线程消费
    }
    (void)alive;                // 生命周期由 _chart_in_flight + UI 判空兜底
}

// ── 单周期懒加载 (oneapp ensureKline 同款: 该周期页签首次点按才拉)。
//    全部走裸域 ifzq.gtimg.cn —— web. 前缀 2026-12-20 起被腾讯 WAF 拦 501
//    (此前 mkline 就因 web. 301→空响应走裸域, 现整域统一); 根数对齐
//    oneapp FIN_FQ: 分钟K 320, 日/周/月 250/80/60, qfq 前复权。
void AppStocks::_chartViewWorker(int view, std::string code, std::shared_ptr<bool> alive)
{
    static const char* MKEY[4] = {"m5", "m15", "m30", "m60"};
    std::string url;
    std::string k0, k1;
    const char* keys[2];
    int n_keys = 0;
    if (view >= 1 && view <= 4) {
        k0 = MKEY[view - 1];
        keys[0] = k0.c_str();
        n_keys = 1;
        url = std::string("https://ifzq.gtimg.cn/appstock/app/kline/mkline?param=") +
              code + "," + k0 + ",,320";
    } else {
        const char* fq = view == 5 ? "day" : view == 6 ? "week" : "month";
        const int   n  = view == 5 ? 250 : view == 6 ? 80 : 60;
        k0 = std::string("qfq") + fq;   // 有 qfq 前缀用之, 否则裸 key
        k1 = fq;
        keys[0] = k0.c_str();
        keys[1] = k1.c_str();
        n_keys = 2;
        url = std::string("https://ifzq.gtimg.cn/appstock/app/fqkline/get?param=") +
              code + "," + fq + ",,," + std::to_string(n) + ",qfq";
    }

    std::vector<KBar> bars;
    auto resp = GetHAL()->httpGet(url);
    if (resp.ok) bars = _parseKlineJson(resp.body, code, keys, n_keys);
    mclog::tagInfo(TAG, "chart view {} fetched: {} bars", view, bars.size());

    bool current;
    std::string pending;
    {
        std::lock_guard<std::mutex> lk(_chart_mu);
        current = (_chart_code == code);
        pending = current ? std::string() : _chart_code;
        // 空结果不缓存 (指数类可能无该周期, 留下次点按重试) — oneapp 同款
        if (current && !bars.empty()) _chart.kl[view - 1] = std::move(bars);
    }
    _chart_in_flight.store(false);
    if (!pending.empty()) {
        _trySpawnChartWorker(pending);   // 期间换了股票 → 补拉新股的分时+日K
    } else if (current) {
        _chart_ready.store(true);        // onRunning 在 UI 线程重绘当前视图
    }
    (void)alive;
}

// ── 绘制辅助: 在 canvas 像素上画横线/矩形/折线 (RGB565 画布, 入参仍是 XRGB 值) ──
namespace {
// XRGB8888 → RGB565 (各通道截高位, 与 LVGL 自身的格式转换一致)
inline uint16_t px565(uint32_t color)
{
    return (uint16_t)(((color >> 8) & 0xF800) | ((color >> 5) & 0x07E0) | ((color >> 3) & 0x001F));
}
inline void px_fill(void* pix, int W, int H, uint32_t color)
{
    uint16_t* p = (uint16_t*)pix;
    const uint16_t v = px565(color);
    for (int i = 0; i < W * H; i++) p[i] = v;
}
inline void px_rect(void* pix, int W, int H, int x0, int y0, int x1, int y1, uint32_t color)
{
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 >= W) x1 = W - 1;
    if (y1 >= H) y1 = H - 1;
    const uint16_t v = px565(color);
    for (int y = y0; y <= y1; y++) {
        uint16_t* row = (uint16_t*)pix + y * W;
        for (int x = x0; x <= x1; x++) row[x] = v;
    }
}
inline void px_line(void* pix, int W, int H, int x0, int y0, int x1, int y1, uint32_t color)
{
    // Bresenham
    int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    const uint16_t v = px565(color);
    for (;;) {
        if (x0 >= 0 && x0 < W && y0 >= 0 && y0 < H)
            ((uint16_t*)pix)[y0 * W + x0] = v;
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}
}  // namespace

void AppStocks::_applyCharts()
{
    LvglLockGuard lock;
    if (!_chart_canvas || !_chart_pixels) return;   // 弹窗已关

    ChartData c;
    {
        std::lock_guard<std::mutex> lk(_chart_mu);
        c = _chart;
    }
    _drawChartCanvas(c);
}

// 无锁绘制 (调用方须已在 UI 线程持有 LVGL 锁; 页签点击回调直接调,
// LvglLockGuard 走 lvgl_port_lock 非递归, 重入必死锁). 按 _chart_view 选
// 分时/K线 (8 周期): 分时视图无分时数据回落日K (港美指), 其余视图缺数据
// 显示提示文案.
void AppStocks::_drawChartCanvas(const ChartData& c)
{
    if (!_chart_canvas || !_chart_pixels) return;

    constexpr int W = CHART_W, H = CHART_H;
    void* pix = _chart_pixels;
    const uint32_t COL_BG    = 0x0A1610;   // 图区底
    const uint32_t COL_GRID  = 0x24402F;
    const uint32_t COL_UP    = 0xE74C3C;   // A 股: 涨红
    const uint32_t COL_DOWN  = 0x2ECC71;   // 跌绿
    const uint32_t COL_AXIS  = 0x6E9486;

    // 覆盖层统一显隐 (图例/高低/最新价/时间刻度)
    auto hide_overlays = [&]() {
        for (lv_obj_t* l : _chart_ma_leg)
            if (l) lv_obj_add_flag(l, LV_OBJ_FLAG_HIDDEN);
        if (_chart_hilo) lv_obj_add_flag(_chart_hilo, LV_OBJ_FLAG_HIDDEN);
        if (_chart_lastprice) lv_obj_add_flag(_chart_lastprice, LV_OBJ_FLAG_HIDDEN);
        for (lv_obj_t* x : _chart_xticks)
            if (x) lv_obj_add_flag(x, LV_OBJ_FLAG_HIDDEN);
    };

    // 当前视图的 K 线序列下标 (分时视图回退日K: 港美指无分时)
    const int kl_idx = (_chart_view == 0) ? 4 : _chart_view - 1;
    const bool have_minute = !c.minute_prices.empty();
    const bool have_kl = !c.kl[kl_idx].empty();
    bool draw_min = (_chart_view == 0) && have_minute;
    const bool draw_candle = !draw_min && have_kl;

    if (!draw_min && !draw_candle) {
        px_fill(pix, W, H, COL_BG);
        hide_overlays();
        _chartCrossClear();          // 无图可锚: 收十字线, 几何作废 (触摸不响应)
        _cg.valid = false;
        if (_chart_status) {
            lv_label_set_text(_chart_status, c.ok ? "该周期暂无数据" : "行情获取失败");
            lv_obj_clear_flag(_chart_status, LV_OBJ_FLAG_HIDDEN);
        }
        lv_obj_invalidate(_chart_canvas);
        return;
    }
    if (_chart_status) lv_obj_add_flag(_chart_status, LV_OBJ_FLAG_HIDDEN);
    // 指标跑马灯 (数据来自 minute/query 内嵌 qt 节点, 随图表数据一并到位)
    if (_chart_marquee)
        lv_label_set_text(_chart_marquee,
                          c.metrics.empty() ? "暂无指标" : c.metrics.c_str());
    px_fill(pix, W, H, COL_BG);

    if (draw_min) {
        // ── 分时 (oneapp drawMinute 同款): 面积图 + 折线 + 昨收虚线 + 最新点 ──
        _chartCrossClear();          // 分时无十字线 (oneapp crossMove 同限制)
        _cg.valid = false;
        const auto& ps = c.minute_prices;
        const int n = (int)ps.size();
        const float base = c.has_prev ? c.prev_close : ps.front();
        float hi = base, lo = base;
        for (float v : ps) { hi = v > hi ? v : hi; lo = v < lo ? v : lo; }
        if (hi - lo < hi * 0.001f) { hi += hi * 0.001f; lo -= hi * 0.001f; }
        const float pad = (hi - lo) * 0.08f; hi += pad; lo -= pad;

        const int L = 8, R = W - 8, T = 8, B = H - 8;   // 铺满: 仅留呼吸边
        auto y_of = [&](float v) {
            return (int)((float)(B - T) * (hi - v) / (hi - lo)) + T;
        };
        // x 映射按 A 股标准时刻表: 全天 241 槽 (0930-1130 121 + 午后 120),
        // 下标 i → i/240 宽度位置 (oneapp drawMinute 同款) — 盘中数据只占
        // 已过时段, 右侧留空等收盘填满; 原按 n-1 均匀铺满全宽 = 早盘/盘中
        // 画成整天, 14:49 也顶到 15:00 (2026-12-21 用户报)
        auto x_of = [&](int i) {
            const float t = (float)i / 240.f;
            return L + (int)((float)(R - L) * (t > 1.f ? 1.f : t));
        };
        // 网格: 仅中轴 (2026-10-27 用户定稿)
        px_rect(pix, W, H, L, (T + B) / 2, R, (T + B) / 2, COL_GRID);
        // 昨收基准虚线 (oneapp 同款)
        {
            const int py = y_of(base);
            for (int x = L; x < R; x += 14) px_rect(pix, W, H, x, py, x + 7, py, COL_AXIS);
        }
        // 涨跌色: 最新价 vs 昨收 (无昨收回退开盘首值)
        const uint32_t line_col = ps.back() >= base ? COL_UP : COL_DOWN;
        // 面积 (画布无 alpha 混合 → 直接用与底色 16% 混合后的实色)
        {
            const uint32_t fill_col = lerp_color(COL_BG, line_col, 0.16f);
            int prev_x = x_of(0), prev_y = y_of(ps[0]);
            for (int i = 1; i < n; i++) {
                const int x = x_of(i), y = y_of(ps[i]);
                for (int cx = prev_x; cx <= x; cx++) {
                    const float t = (x == prev_x)
                                        ? 0.f : (float)(cx - prev_x) / (x - prev_x);
                    const int cy = prev_y + (int)(t * (y - prev_y));
                    px_rect(pix, W, H, cx, cy, cx, B, fill_col);
                }
                prev_x = x; prev_y = y;
            }
        }
        // 折线
        {
            int px_ = x_of(0), py_ = y_of(ps[0]);
            for (int i = 1; i < n; i++) {
                const int x = x_of(i), y = y_of(ps[i]);
                px_line(pix, W, H, px_, py_, x, y, line_col);
                px_ = x; py_ = y;
            }
        }
        // 最新点亮点 (十字, oneapp 同款)
        {
            const int lx = x_of(n - 1), ly = y_of(ps[n - 1]);
            px_rect(pix, W, H, lx - 3, ly - 3, lx + 3, ly + 3, line_col);
            px_rect(pix, W, H, lx - 6, ly - 1, lx + 6, ly + 1, line_col);
            px_rect(pix, W, H, lx - 1, ly - 6, lx + 1, ly + 6, line_col);
        }
        // 时间轴 3 档固定 (oneapp: 09:30 / 11:30/13:00 / 15:00)
        if (_chart_xticks[0] && _chart_xticks[1] && _chart_xticks[2]) {
            const char* t3[3] = {"09:30", "11:30/13:00", "15:00"};
            const int x3[3] = {L + 8, W / 2 - 70, W - 8 - 80};
            for (int k = 0; k < 3; k++) {
                lv_label_set_text(_chart_xticks[k], t3[k]);
                lv_obj_set_pos(_chart_xticks[k], x3[k], CHART_TOP + H - 30);
                lv_obj_clear_flag(_chart_xticks[k], LV_OBJ_FLAG_HIDDEN);
            }
            if (_chart_xticks[3])
                lv_obj_add_flag(_chart_xticks[3], LV_OBJ_FLAG_HIDDEN);
        }
    } else {
        // ── K线 (5/15/30/60分/日/周/月通用): 蜡烛+成交量+MA+右轴最新价
        //    (oneapp drawCandle 同款; 窗口缩放保留 Tab5 用户定稿交互) ──
        const auto& bars = c.kl[kl_idx];
        const int n = (int)bars.size();
        int win = _kline_win > 0 ? _kline_win : n;
        if (win > n) win = n;
        if (win < 10) win = 10;
        const int start = n - win;   // 显示 [start, n)
        float hi = -1e9f, lo = 1e9f;
        for (int i = start; i < n; i++) {
            hi = bars[i].h > hi ? bars[i].h : hi;
            lo = bars[i].l < lo ? bars[i].l : lo;
        }
        const float pad = (hi - lo) * 0.06f; hi += pad; lo -= pad;
        // 布局: 价格区在上, 成交量副图在下; 底部留 36px 给时间轴刻度;
        // 右缘留 118px 给最新价色块 (oneapp padR 同理)
        const int L = 8, R = W - 118, T = 8;
        const int VB = H - 36;                     // 副图底
        const int VH = (H - T - 36) * 22 / 100;    // 副图高 ~22%
        const int VT = VB - VH;                    // 副图顶
        const int PB = VT - 12;                    // 价格区底
        auto y_of = [&](float v) {
            return (int)((float)(PB - T) * (hi - v) / (hi - lo)) + T;
        };
        px_rect(pix, W, H, L, PB, R, PB, COL_GRID);   // 价格区/副图分界
        float vmax = 0;
        for (int i = start; i < n; i++)
            vmax = bars[i].v > vmax ? bars[i].v : vmax;
        const int step = (R - L) / win;
        const int body_w = step * 3 / 5 > 3 ? step * 3 / 5 : 3;
        auto x_of = [&](int i) { return L + step * (i - start) + step / 2; };
        for (int i = start; i < n; i++) {
            const int x = x_of(i);
            const bool up = bars[i].c >= bars[i].o;
            const uint32_t col = up ? COL_UP : COL_DOWN;
            const int yh = y_of(bars[i].h), yl = y_of(bars[i].l);
            int yo = y_of(bars[i].o), yc = y_of(bars[i].c);
            if (yo > yc) { int t = yo; yo = yc; yc = t; }
            px_line(pix, W, H, x, yh, x, yl, col);          // 影线
            px_rect(pix, W, H, x - body_w / 2, yo, x + body_w / 2,
                    yc > yo ? yc : yo + 1, col);
            // 成交量柱 (与蜡烛同色, 副图内归一化)
            if (vmax > 0 && bars[i].v > 0) {
                const int bh = (int)((float)(VH - 6) * bars[i].v / vmax);
                px_rect(pix, W, H, x - body_w / 2, VB - bh, x + body_w / 2, VB, col);
            }
        }
        // MA5/10/20 均线: 全量数据滑窗预计算 (窗口左缘也有值), 再画窗口段.
        {
            const uint32_t ma_col[3] = {0xF1C40F, 0xE91E63, 0x3498DB};  // 黄/品红/蓝
            const int ma_period[3] = {5, 10, 20};
            for (int k = 0; k < 3; k++) {
                const int p = ma_period[k];
                if (n < p) continue;
                float sum = 0;
                for (int i = 0; i < p; i++) sum += bars[i].c;
                int mx = -1, my = -1;
                for (int i = p - 1; i < n; i++) {
                    if (i > p - 1) sum += bars[i].c - bars[i - p].c;
                    if (i < start) continue;          // 窗口外只推进滑窗不画
                    const int x = x_of(i);
                    const int y = y_of(sum / (float)p);
                    if (mx >= 0) px_line(pix, W, H, mx, my, x, y, ma_col[k]);
                    mx = x; my = y;
                }
            }
        }
        // MA 图例 (仅 K线视图)
        for (lv_obj_t* leg : _chart_ma_leg)
            if (leg) lv_obj_clear_flag(leg, LV_OBJ_FLAG_HIDDEN);
        // 右轴最新价 (oneapp 同款): 虚线 + 色块标签
        {
            const bool up = bars[n - 1].c >= bars[n - 1].o;
            const uint32_t last_col = up ? COL_UP : COL_DOWN;
            const int last_y = y_of(bars[n - 1].c);
            for (int x = L; x < R; x += 14)
                px_rect(pix, W, H, x, last_y, x + 7, last_y, last_col);
            if (_chart_lastprice) {
                lv_obj_set_style_bg_color(_chart_lastprice, lv_color_hex(last_col), 0);
                lv_label_set_text(_chart_lastprice, fin_fmt(bars[n - 1].c).c_str());
                int ly = last_y - 14;
                if (ly < T) ly = T;
                if (ly > PB - 30) ly = PB - 30;
                lv_obj_set_pos(_chart_lastprice, W - 112, CHART_TOP + ly);
                lv_obj_clear_flag(_chart_lastprice, LV_OBJ_FLAG_HIDDEN);
            }
        }
        // 窗口内最高/最低价 (右上角; 浮点必须 snprintf — LVGL printf 无 %f)
        if (_chart_hilo) {
            float wh = -1e9f, wl = 1e9f;
            for (int i = start; i < n; i++) {
                wh = bars[i].h > wh ? bars[i].h : wh;
                wl = bars[i].l < wl ? bars[i].l : wl;
            }
            char b[96];
            std::snprintf(b, sizeof b, "最高 %s   最低 %s   (%d 根)",
                          fin_fmt(wh).c_str(), fin_fmt(wl).c_str(), win);
            lv_label_set_text(_chart_hilo, b);
            lv_obj_clear_flag(_chart_hilo, LV_OBJ_FLAG_HIDDEN);
        }
        // 时间轴刻度 4 档 (oneapp kDt 同款)
        if (_chart_xticks[0]) {
            for (int k = 0; k < 4; k++) {
                if (!_chart_xticks[k]) break;
                const int i = (int)((float)(n - 1) * k / 3);
                lv_label_set_text(_chart_xticks[k], kdt_label(bars[i].d).c_str());
                int tx = x_of(i) - 40;
                if (tx < 16) tx = 16;
                if (tx > W - 120) tx = W - 120;
                lv_obj_set_pos(_chart_xticks[k], tx, CHART_TOP + H - 30);
                lv_obj_clear_flag(_chart_xticks[k], LV_OBJ_FLAG_HIDDEN);
            }
        }
        // ── 十字线 (oneapp 2026-12-20 同款): 最后画, 轴签/时间刻度相撞让位;
        //    几何在此落盘给触摸命中换算 (与绘制同源, 不漂移)
        _chartCrossDraw(pix, bars, kl_idx, start, win, hi, lo,
                        L, R, T, PB, VT, VB, step);
    }

    lv_obj_invalidate(_chart_canvas);
}

// ── 十字线收起: 三个签/详情行隐掉, 时间刻度与指标跑马灯还原.
//    不重绘, 调用方自便 (oneapp crossClear 同款)
void AppStocks::_chartCrossClear()
{
    _chart_cross_i = -1;
    _chart_cross_pin = false;
    if (_chart_cross_price) lv_obj_add_flag(_chart_cross_price, LV_OBJ_FLAG_HIDDEN);
    if (_chart_cross_info)  lv_obj_add_flag(_chart_cross_info, LV_OBJ_FLAG_HIDDEN);
    if (_chart_marquee)     lv_obj_clear_flag(_chart_marquee, LV_OBJ_FLAG_HIDDEN);
}

// ── 十字线绘制 (oneapp drawCross 同款, 在 K 线全部画完后调用): 竖线吸附蜡烛
//    (贯穿价格区+成交量副图), 横线 = 选中价; 右缘价格签 (撞最新价签让位) +
//    详情行借指标跑马灯槽位. 几何参数为本次绘制实算值, 同时落盘 _cg 给触摸
//    命中换算 —— 绘制与命中共用一份口径, 不漂移.
void AppStocks::_chartCrossDraw(void* pix, const std::vector<KBar>& bars, int kl_idx,
                                int start, int win, float hi, float lo,
                                int L, int R, int T, int PB, int VT, int VB, int step)
{
    _cg.valid = true;
    _cg.start = start;  _cg.win = win;  _cg.kl_idx = kl_idx;
    _cg.hi = hi;        _cg.lo = lo;
    _cg.L = L; _cg.R = R; _cg.T = T; _cg.PB = PB; _cg.VT = VT; _cg.VB = VB;
    _cg.step = step;

    if (_chart_cross_i < start || _chart_cross_i >= start + win) {
        _chartCrossClear();   // 数据刷新/缩放后选中根滚出窗口 → 收线 (免得钉着看不见的)
        return;
    }
    const int   i = _chart_cross_i;
    const KBar& b = bars[i];
    auto x_of = [&](int k) { return L + step * (k - start) + step / 2; };
    auto y_of = [&](float v) {
        return (int)((float)(PB - T) * (hi - v) / (hi - lo)) + T;
    };
    const int x = x_of(i);
    const int y = y_of(_chart_cross_p);

    // 虚线十字 (白 65% 混底色实色, 画布无 alpha 混合): 竖线贯穿价格区+副图,
    // 横线贯穿图区
    {
        const uint32_t col = lerp_color(0x0A1610, 0xFFFFFF, 0.65f);
        for (int yy = T; yy <= VB; yy += 12) px_rect(pix, CHART_W, CHART_H, x, yy, x, yy + 6, col);
        for (int xx = L; xx <= R; xx += 14) px_rect(pix, CHART_W, CHART_H, xx, y, xx + 7, y, col);
    }

    // 右缘价格签 (accent 底, 与最新价签同款样式): 上下相撞时最新价签让位
    if (_chart_cross_price) {
        int ty = y - 14;
        if (ty < T) ty = T;
        if (ty > PB - 34) ty = PB - 34;
        if (_chart_lastprice &&
            abs(ty - lv_obj_get_y(_chart_lastprice)) < 40)
            lv_obj_add_flag(_chart_lastprice, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(_chart_cross_price, fin_fmt(_chart_cross_p).c_str());
        lv_obj_set_style_bg_color(_chart_cross_price, lv_color_hex(theme::cur().accent), 0);
        lv_obj_set_pos(_chart_cross_price, CHART_W - 112, CHART_TOP + ty);
        lv_obj_clear_flag(_chart_cross_price, LV_OBJ_FLAG_HIDDEN);
    }

    // 详情行替换指标跑马灯 (同一槽位, oneapp chart-cross ↔ chart-metrics 同款
    // 互换; 借跑马灯位故永不压股票名/代码): 短日期 / 开高低收 / 对前收涨跌
    // 额·幅 (首根无前收不显) / 量, 单空格紧凑排版防超宽
    if (_chart_cross_info) {
        char buf[160];
        if (i > 0) {
            const KBar& pv = bars[i - 1];
            const float chg = b.c - pv.c;
            const float pct = pv.c != 0 ? chg / pv.c * 100.f : 0.f;
            std::snprintf(buf, sizeof buf,
                          "%s 开 %s 高 %s 低 %s 收 %s %+.2f %+.2f%% 量 %s",
                          kdt_label(b.d).c_str(), fin_fmt(b.o).c_str(),
                          fin_fmt(b.h).c_str(), fin_fmt(b.l).c_str(),
                          fin_fmt(b.c).c_str(), chg, pct, fin_vol(b.v).c_str());
        } else {
            std::snprintf(buf, sizeof buf,
                          "%s 开 %s 高 %s 低 %s 收 %s 量 %s",
                          kdt_label(b.d).c_str(), fin_fmt(b.o).c_str(),
                          fin_fmt(b.h).c_str(), fin_fmt(b.l).c_str(),
                          fin_fmt(b.c).c_str(), fin_vol(b.v).c_str());
        }
        lv_label_set_text(_chart_cross_info, buf);
        lv_obj_set_style_text_color(_chart_cross_info,
                                    lv_color_hex(b.c >= b.o ? C_UP() : C_DOWN()), 0);
        lv_obj_clear_flag(_chart_cross_info, LV_OBJ_FLAG_HIDDEN);
        if (_chart_marquee) lv_obj_add_flag(_chart_marquee, LV_OBJ_FLAG_HIDDEN);
    }
}

// ── 画布触摸 → 十字线 (oneapp 2026-12-20 手势语义): 按下即现跟手; 点按 = 钉在
//    按下的那根 (已钉时点中同一根/竖线容差内 = 取消); 按住拖动跟手, 未钉松手
//    即隐, 已钉拖动挪线保持钉住. 仅 K 线视图 (_cg.valid=false 忽略 = 分时/无
//    数据). UI 线程 (LVGL 事件分发已持锁); 全幅重绘按 60ms 节流 (~16fps).
void AppStocks::_onChartCanvasEvent(lv_event_t* e)
{
    const lv_event_code_t code = lv_event_get_code(e);
    if (code != LV_EVENT_PRESSED && code != LV_EVENT_PRESSING &&
        code != LV_EVENT_RELEASED)
        return;
    if (!_cg.valid || !_chart_pixels) return;
    lv_indev_t* indev = lv_indev_get_act();
    if (!indev) return;
    lv_point_t p;
    lv_indev_get_point(indev, &p);

    if (code == LV_EVENT_PRESSED) {
        _pinch_seen = false;       // 新按压开始, 捏合压制作废
        _cross_press = p;          // 起点只在按下瞬间记一次 (翻页位移判别同款坑)
        _cross_moved = false;
        return;
    }
    if (_pinch_seen) return;   // 捏合期间及其后的本轮按压: 十字线不跟手/不钉

    if (code == LV_EVENT_PRESSING) {
        if (abs(p.x - _cross_press.x) + abs(p.y - _cross_press.y) > 12)
            _cross_moved = true;
        // 竖线吸附蜡烛 (拖出图区钳回窗口内), 横线价跟手指 y
        int k = (p.x - _cg.L) / _cg.step;
        if (k < 0) k = 0;
        if (k >= _cg.win) k = _cg.win - 1;
        const int idx = _cg.start + k;
        const int cy = p.y - CHART_TOP;
        float pr = _cg.hi - (float)(cy - _cg.T) / (float)(_cg.PB - _cg.T) * (_cg.hi - _cg.lo);
        if (pr > _cg.hi) pr = _cg.hi;
        if (pr < _cg.lo) pr = _cg.lo;
        const bool idx_changed = (idx != _chart_cross_i);
        _chart_cross_i = idx;
        _chart_cross_p = pr;
        if (idx_changed || mono_ms() - _cross_last_draw_ms > 60) {
            _cross_last_draw_ms = mono_ms();
            ChartData c;
            {
                std::lock_guard<std::mutex> lk(_chart_mu);
                c = _chart;
            }
            _drawChartCanvas(c);
        }
        return;
    }

    // ── RELEASED ──
    ChartData c;
    {
        std::lock_guard<std::mutex> lk(_chart_mu);
        c = _chart;
    }
    if (!_cross_moved) {
        // 点击 (以按下位置为准, 抬起抖动不改选中根): 钉住 / 取消
        const int cx = _cross_press.x, cy0 = _cross_press.y - CHART_TOP;
        if (_chart_cross_pin) {
            // 已钉住: 点中同一根 (蜡烛够宽=本根范围内, 太窄=竖线 ±10px) → 取消
            const int x_line =
                _cg.L + (_chart_cross_i - _cg.start) * _cg.step + _cg.step / 2;
            const int tol = _cg.step >= 12 ? _cg.step / 2 : 10;
            if (abs(cx - x_line) <= tol) {
                _chartCrossClear();
                _drawChartCanvas(c);
                return;
            }
        }
        int k = (cx - _cg.L) / _cg.step;
        if (k < 0) k = 0;
        if (k >= _cg.win) k = _cg.win - 1;
        _chart_cross_i = _cg.start + k;
        _chart_cross_pin = true;
        float pr = _cg.hi - (float)(cy0 - _cg.T) / (float)(_cg.PB - _cg.T) * (_cg.hi - _cg.lo);
        if (pr > _cg.hi) pr = _cg.hi;
        if (pr < _cg.lo) pr = _cg.lo;
        _chart_cross_p = pr;
        _drawChartCanvas(c);
    } else if (!_chart_cross_pin) {
        // 跟手拖完松手 → 即隐 (触屏语义); 已钉的拖动保持钉住
        _chartCrossClear();
        _drawChartCanvas(c);
    }
}

// ── 双指捏合 → K线窗口缩放 (2026-12-20 用户指定, 替代撤掉的 +/− 按钮)。
//    数据源 = HAL lvgl_read_cb 每轮刷的多点快照 g_touch_mt_* (LVGL 只见点 0,
//    点 1 落快照); 张开 dist↑ → win 变小 = 放大看细节, 合拢 = 缩小看全貌。
//    UI 线程 (lv_timer 30ms, 已持 LVGL 锁, 不得再取 LvglLockGuard — 非递归
//    锁重入死锁); 仅 K 线视图 (_cg.valid=false 即分时/无数据时不动)。
#ifndef PLATFORM_BUILD_DESKTOP
void AppStocks::_pinchPollTick()
{
    if (!_detail_modal || !_cg.valid) {
        _pinch_active = false;
        return;
    }
    extern volatile int      g_touch_mt_cnt;
    extern volatile uint16_t g_touch_mt_x[2];
    extern volatile uint16_t g_touch_mt_y[2];
    extern volatile int64_t  g_touch_mt_ms;
    if (g_touch_mt_cnt < 2) {
        _pinch_active = false;
        _pinch_dist_ema = 0;   // 抬指收轮, 下一轮捏合从零起算
        return;
    }
    if (mono_ms() - g_touch_mt_ms > 150) return;   // 快照陈旧 (读取停摆) 不动

    const float dx   = (float)g_touch_mt_x[0] - (float)g_touch_mt_x[1];
    const float dy   = (float)g_touch_mt_y[0] - (float)g_touch_mt_y[1];
    const float dist = sqrtf(dx * dx + dy * dy);
    if (dist < 40) return;   // 两指几乎重合 (落指瞬间/误触) 不判捏合
    _pinch_dist_ema = _pinch_dist_ema > 0 ? _pinch_dist_ema * 0.6f + dist * 0.4f : dist;

    if (!_pinch_active) {
        // 捏合起始: 记基准距离/基准窗口; 捏合期间十字线让位 (双指下单指命中无意义)
        _pinch_active     = true;
        _pinch_seen       = true;
        _pinch_start_dist = _pinch_dist_ema;
        _pinch_start_win  = _cg.win;
        mclog::tagInfo(TAG, "pinch start: dist={} start_win={}",
                       (int)_pinch_start_dist, _pinch_start_win);
        if (_chart_cross_i >= 0) {
            _chart_cross_i   = -1;
            _chart_cross_pin = false;
            ChartData c;
            {
                std::lock_guard<std::mutex> lk(_chart_mu);
                c = _chart;
            }
            _drawChartCanvas(c);
        }
        return;
    }

    // 距离比 → 窗口根数 (整数化后仅在变化时重绘 = 天然节流, 另加 50ms 下限)
    const float ratio = _pinch_start_dist / _pinch_dist_ema;
    const int   n     = _cg.start + _cg.win;
    int         win   = (int)(_pinch_start_win * ratio + 0.5f);
    if (win < 40) win = 40;
    if (win > n) win = n;
    if (win == _kline_win || mono_ms() - _pinch_last_draw_ms < 50) return;
    _pinch_last_draw_ms = mono_ms();
    _kline_win = win;
    ChartData c;
    {
        std::lock_guard<std::mutex> lk(_chart_mu);
        c = _chart;
    }
    _drawChartCanvas(c);
}
#endif

// 8 周期页签点击 (UI 线程, 已持 LVGL 锁): 换视图 + 同步选中态 + 重绘.
// 该周期还没拉过数据 → 懒加载 (oneapp ensureKline 同款); CHECKABLE 会把
// 点中的钮自动翻转, 点已选中的要把状态翻回选中.
void AppStocks::_onChartTab(int view, lv_obj_t* btn)
{
    if (!btn) return;
    if (view == _chart_view) {
        lv_obj_add_state(btn, LV_STATE_CHECKED);
        return;
    }
    _chart_view = view;
    _kline_win = 0;   // 切视图窗口复位全量
    _chart_cross_i = -1;   // 十字线属旧视图, 换视图即收 (oneapp cross.v 校验同款)
    _chart_cross_pin = false;
    for (int i = 0; i < CHART_V_N; i++)
        if (_chart_tab_btn[i]) {
            if (i == view) lv_obj_add_state(_chart_tab_btn[i], LV_STATE_CHECKED);
            else           lv_obj_clear_state(_chart_tab_btn[i], LV_STATE_CHECKED);
        }
    ChartData c;
    {
        std::lock_guard<std::mutex> lk(_chart_mu);
        c = _chart;
    }
    if (view >= 1 && view - 1 < CHART_KL_N && c.kl[view - 1].empty()) {
        // 该周期首次点按 → 拉数据 (worker 完成置 _chart_ready → onRunning 重绘)
        if (_chart_pixels) {
            px_fill(_chart_pixels, CHART_W, CHART_H, 0x0A1610);
            if (_chart_canvas) lv_obj_invalidate(_chart_canvas);
        }
        for (lv_obj_t* l : _chart_ma_leg)
            if (l) lv_obj_add_flag(l, LV_OBJ_FLAG_HIDDEN);
        if (_chart_hilo) lv_obj_add_flag(_chart_hilo, LV_OBJ_FLAG_HIDDEN);
        if (_chart_lastprice) lv_obj_add_flag(_chart_lastprice, LV_OBJ_FLAG_HIDDEN);
        for (lv_obj_t* x : _chart_xticks)
            if (x) lv_obj_add_flag(x, LV_OBJ_FLAG_HIDDEN);
        _chartCrossClear();   // 加载期十字线覆盖层一并收掉, 几何作废
        _cg.valid = false;
        if (_chart_status) {
            lv_label_set_text(_chart_status, "加载中…");
            lv_obj_clear_flag(_chart_status, LV_OBJ_FLAG_HIDDEN);
        }
        std::string code;
        {
            std::lock_guard<std::mutex> lk(_chart_mu);
            code = _chart_code;
        }
        if (!code.empty()) _trySpawnViewWorker(view, code);
        return;
    }
    _drawChartCanvas(c);
}



void AppStocks::_refreshUiFromItems()
{
    LvglLockGuard lock;
    if (!_scr) return;
    _clearDelPending();   // 列表重排会重绑卡位下标, 挂起的删除确认态作废
    std::vector<StockItem> snapshot;
    {
        std::lock_guard<std::mutex> lk(_items_mu);
        snapshot = _items;
    }

    // 卡位数 = min(自选数, MAX_CARDS), 按需创建 (滚动容器纵向扩展)
    const int n = std::min((int)snapshot.size(), MAX_CARDS);
    if (n > 0) _ensureCards(n);
    _n_cards = n;

    // 自选股为空 (全部删光) → 提示 + 添加卡位仍在
    if (_empty_label) {
        if (snapshot.empty()) lv_obj_clear_flag(_empty_label, LV_OBJ_FLAG_HIDDEN);
        else                  lv_obj_add_flag(_empty_label, LV_OBJ_FLAG_HIDDEN);
    }

    // 排序: 有行情的在前按涨跌幅降序 (oneapp 2026-11-19 同款); 无行情
    // (未拉到/停牌) 沉底保持列表序.
    std::vector<int> order(snapshot.size());
    for (int i = 0; i < (int)order.size(); i++) order[i] = i;
    std::stable_sort(order.begin(), order.end(), [&](int a, int b) {
        const auto& A = snapshot[a];
        const auto& B = snapshot[b];
        if (A.has_quote != B.has_quote) return A.has_quote;
        if (!A.has_quote) return a < b;
        return A.chg > B.chg;
    });

    // 渐变端点: 可见卡中的最大涨幅 / 最大跌幅
    float max_chg = 0, min_chg = 0;
    for (int i = 0; i < (int)order.size() && i < n; i++) {
        if (!snapshot[order[i]].has_quote) continue;
        max_chg = snapshot[order[i]].chg > max_chg ? snapshot[order[i]].chg : max_chg;
        min_chg = snapshot[order[i]].chg < min_chg ? snapshot[order[i]].chg : min_chg;
    }

    for (int i = 0; i < n; i++) {
        lv_obj_t* card = _cards[i];
        lv_obj_clear_flag(card, LV_OBJ_FLAG_HIDDEN);
        const auto& st = snapshot[order[i]];
        lv_obj_set_user_data(card, (void*)(intptr_t)order[i]);  // 点击 → 原始下标

        // 行情未到/停牌: 名字照显示, 价格 "--" (oneapp 同款占位)
        if (!st.has_quote) {
            lv_obj_set_style_bg_color(card, lv_color_hex(C_HEADER()), 0);
            lv_obj_set_style_text_color(_card_name[i],  lv_color_hex(C_TEXT()), 0);
            lv_obj_set_style_text_color(_card_price[i], lv_color_hex(C_DIM()), 0);
            lv_label_set_text(_card_name[i], st.name.c_str());
            lv_label_set_text(_card_price[i], "--");
            lv_label_set_text(_card_chg[i], "");
            continue;
        }

        // 中国 A 股惯例: 涨=红 跌=绿, 彩底白字.
        // 颜色随涨跌幅度渐变 (2026-10-27 用户指定, 幅度方向与首版相反):
        // 涨幅最大的卡用暗红, 涨幅最小的卡用满红; 跌方同理 (满绿给跌得最少的).
        // 渐变只在红/绿色系内部进行 (浅端 = 满红/满绿, 深端 = 暗红/暗绿).
        const bool up   = st.chg > 0.01f;
        const bool down = st.chg < -0.01f;
        constexpr uint32_t UP_DARK   = 0x8A2B20;  // 渐变深端: 暗红 (给涨得最多的)
        constexpr uint32_t DOWN_DARK = 0x1F6B4E;  // 渐变深端: 暗绿 (给跌得最多的)
        uint32_t bg = C_HEADER();
        if (up || down) {
            const float max_up   = max_chg > 0 ? max_chg : 0;
            const float max_down = min_chg < 0 ? -min_chg : 0;
            const float t = up ? (max_up > 0 ? 1 - st.chg / max_up : 1)
                               : (max_down > 0 ? 1 - (-st.chg / max_down) : 1);
            bg = lerp_color(up ? UP_DARK : DOWN_DARK, up ? C_UP() : C_DOWN(), t);
        }
        const uint32_t fg  = (up || down) ? 0xFFFFFF : C_TEXT();
        lv_obj_set_style_bg_color(card, lv_color_hex(bg), 0);
        lv_obj_set_style_text_color(_card_name[i],  lv_color_hex(fg), 0);
        lv_obj_set_style_text_color(_card_price[i], lv_color_hex(fg), 0);
        lv_obj_set_style_text_color(_card_chg[i],   lv_color_hex(fg), 0);

        lv_label_set_text(_card_name[i], st.name.c_str());
        char buf[48];
        snprintf(buf, sizeof(buf), "%.2f", st.price);
        lv_label_set_text(_card_price[i], buf);
        // 「+x.xx  +y.yy%」合并一行 (oneapp fchg 同款)
        snprintf(buf, sizeof(buf), "%+.2f  %+.2f%%", st.pchg, st.chg);
        lv_label_set_text(_card_chg[i], buf);
    }
    // 收缩: 删除自选后多余卡位隐藏 (卡位只增不减)
    for (int i = n; i < (int)_cards.size(); i++)
        lv_obj_add_flag(_cards[i], LV_OBJ_FLAG_HIDDEN);

    // 「+ 添加自选股」「同步东财」两个卡位排在全部股票之后 (用户指定):
    // 槽位 n / n+1, 股票少时挤在前排, 股票多时滑到底部.
    if (_add_tile) {
        const int slot = n;
        lv_obj_set_pos(_add_tile, GRID_X0 + (slot % GRID_COLS) * (CARD_W + GRID_GAP),
                       28 + (slot / GRID_COLS) * (CARD_H + GRID_GAP));
    }
    if (_em_tile) {
        const int slot = n + 1;
        lv_obj_set_pos(_em_tile, GRID_X0 + (slot % GRID_COLS) * (CARD_W + GRID_GAP),
                       28 + (slot / GRID_COLS) * (CARD_H + GRID_GAP));
    }
}

// ════════════════════════════════════════════════════════════════════════════
//  数据拉取 (2026-11-15 去 OrangePi: 本地 NVS 自选 + 腾讯直连, oneapp 同款)
//  · 自选列表: 设备 NVS 自己维护 (首次种入迁移前 Pi 列表), 增删都在设备上做
//  · 行情: https://qt.gtimg.cn 一次批量拉全部自选 (字段 3现价/4昨收/31涨跌额/32涨跌幅)
//  · 名字: 添加时用 ifzq minute/query 的 UTF-8 qt 节点补一次, 存进 NVS
//  · 比特币: https://api.gateio.ws 直连 (oneapp 同源)
// ════════════════════════════════════════════════════════════════════════════
void AppStocks::_loadWatch()
{
    const std::string raw = GetHAL()->getConfig(kWatchNvsKey, "");
    std::vector<WatchItem> list;
    if (!raw.empty()) {
        try {
            auto j = PsramJson::parse(raw, nullptr, false);
            if (!j.is_discarded() && j.is_array()) {
                for (const auto& it : j) {
                    if (!it.is_object()) continue;
                    WatchItem w;
                    w.code = it.value("code", std::string());
                    w.name = it.value("name", std::string());
                    if (!w.code.empty()) list.push_back(std::move(w));
                }
            }
        } catch (...) {}
    }
    if (raw.empty()) {   // 首次启动 (无 NVS): 种入迁移前 Pi 上的 14 只
        for (const auto& s : kWatchSeed) list.push_back({s.qt, s.name});
        mclog::tagInfo(TAG, "watch seeded: {} items", list.size());
    } else {
        mclog::tagInfo(TAG, "watch loaded: {} items", list.size());
    }
    {
        std::lock_guard<std::mutex> lk(_watch_mu);
        _watch = std::move(list);
    }
    if (raw.empty()) _saveWatch();
}

void AppStocks::_saveWatch()
{
    // 手写 JSON (代码/名字都是无引号的 ASCII+UTF-8, 不需要转义)
    std::string raw = "[";
    {
        std::lock_guard<std::mutex> lk(_watch_mu);
        for (size_t i = 0; i < _watch.size(); i++) {
            if (i) raw += ',';
            raw += "{\"code\":\"";
            raw += _watch[i].code;
            raw += "\",\"name\":\"";
            raw += _watch[i].name;
            raw += "\"}";
        }
    }
    raw += ']';
    GetHAL()->setConfig(kWatchNvsKey, raw);
    _kvPushWatchAsync();   // 本地变更 → noteserver KV (与 oneapp 四端互通; 签名去重防回声)
}

void AppStocks::_rebuildItemsFromWatch()
{
    std::vector<WatchItem> watch;
    {
        std::lock_guard<std::mutex> lk(_watch_mu);
        watch = _watch;
    }
    std::unordered_map<std::string, Quote> quotes;
    {
        std::lock_guard<std::mutex> lk(_quotes_mu);
        quotes = _quotes;
    }
    std::vector<StockItem> items;
    items.reserve(watch.size());
    for (const auto& w : watch) {
        StockItem s;
        s.code = w.code;
        s.name = w.name.empty() ? bare_code(w.code) : w.name;
        auto it = quotes.find(w.code);
        if (it != quotes.end() && it->second.ok) {
            s.price = it->second.price;
            s.chg   = it->second.chg;
            s.pchg  = it->second.pchg;
            s.has_quote = true;
        }
        items.push_back(std::move(s));
    }
    {
        std::lock_guard<std::mutex> lk(_items_mu);
        _items = std::move(items);
    }
}

void AppStocks::_fetchStocksAsync()
{
    bool expected = false;
    if (!_fetch_in_flight.compare_exchange_strong(expected, true)) {
        // 上一轮还在飞: 记一笔, worker 收尾时补拉 (刚添加的新代码也能立刻有行情)
        _fetch_pending.store(true);
        return;
    }
    std::vector<std::string> codes;
    {
        std::lock_guard<std::mutex> lk(_watch_mu);
        codes.reserve(_watch.size());
        for (const auto& w : _watch) codes.push_back(w.code);
    }
    if (codes.empty()) {
        std::lock_guard<std::mutex> lk(_items_mu);
        _last_fetch_ms = mono_ms();   // 空列表: 记时间, 不狂刷
        _fetch_in_flight.store(false);
        if (_fetch_pending.exchange(false)) _fetchStocksAsync();
        return;
    }

    // app 实例随 mooncake 常驻 (从不 uninstall), 捕获 this 安全。
    // 腾讯 GBK 响应体 (14 代码 ~12KB) + 字符串处理 → 32KB 栈 (PSRAM)。
    if (!GetHAL()->tryRunDetached([this, codes]() {
            try {
                _watchFetchWorker(codes);
            } catch (const std::exception& e) {
                mclog::tagWarn(TAG, "fetch exception: {}", e.what());
            } catch (...) {
                mclog::tagWarn(TAG, "unknown fetch exception");
            }
            _fetch_in_flight.store(false);
            if (_fetch_pending.exchange(false)) _fetchStocksAsync();
        }, 32 * 1024)) {
        _fetch_in_flight.store(false);
        mclog::tagWarn(TAG, "fetch worker spawn failed");
    }
}

void AppStocks::_watchFetchWorker(const std::vector<std::string>& codes)
{
    std::string url = "https://qt.gtimg.cn/q=";
    for (size_t i = 0; i < codes.size(); i++) {
        if (i) url += ',';
        url += codes[i];
    }
    auto resp = GetHAL()->httpGet(url);

    std::unordered_map<std::string, Quote> out;
    int ok_count = 0;
    if (resp.ok) {
        for (const auto& code : codes) {
            const std::string key = "v_" + code + "=\"";
            const size_t p = resp.body.find(key);
            if (p == std::string::npos) continue;
            const size_t v0 = p + key.size();
            const size_t v1 = resp.body.find('"', v0);
            if (v1 == std::string::npos) continue;
            // 字段: [3]现价 [4]昨收 [31]涨跌额 [32]涨跌幅 (GBK 响应只取数字)
            auto field = [&](int n) -> std::string {
                size_t f = v0;
                for (int k = 0; k < n; k++) {
                    f = resp.body.find('~', f);
                    if (f == std::string::npos || f >= v1) return "";
                    f++;
                }
                size_t e = resp.body.find('~', f);
                if (e == std::string::npos || e > v1) e = v1;
                return resp.body.substr(f, e - f);
            };
            try {
                Quote q;
                q.price = std::stof(field(3));
                const float prev = std::stof(field(4));
                q.pchg = std::stof(field(31));
                q.chg  = std::stof(field(32));
                q.ok   = q.price > 0 && prev > 0;   // 停牌/无报价 → 卡片 "--"
                if (q.ok) ok_count++;
                out[code] = q;
            } catch (...) {}
        }
        {
            std::lock_guard<std::mutex> lk(_quotes_mu);
            _quotes = std::move(out);
        }
    } else {
        mclog::tagWarn(TAG, "quotes fetch failed: HTTP {}", resp.status);
    }
    {
        std::lock_guard<std::mutex> lk(_items_mu);
        _last_fetch_ms = mono_ms();   // 失败也记时间, 避免每 tick 狂重试
    }
    _rebuildItemsFromWatch();
    _quotes_ready.store(true);
    mclog::tagInfo(TAG, "quotes: {}/{} ok", ok_count, codes.size());
}

// 添加后异步补名字: ifzq minute/query 的 JSON 里 qt 节点名字是 UTF-8
// (qt.gtimg.cn 是 GBK, 所以走这个), 拿到后落 NVS 再刷卡片.
void AppStocks::_fetchWatchNameAsync(const std::string& code)
{
    if (code.empty()) return;
    if (!GetHAL()->tryRunDetached([this, code]() {
            auto resp = GetHAL()->httpGet(
                "https://ifzq.gtimg.cn/appstock/app/minute/query?code=" + code);
            if (!resp.ok) return;
            std::string name;
            try {
                auto j = PsramJson::parse(resp.body, nullptr, false);
                if (!j.is_discarded()) {
                    const auto& node = j["data"][code.c_str()]["qt"][code.c_str()];
                    if (node.is_array() && node.size() > 1 && node[1].is_string())
                        name = node[1].get<std::string>();
                }
            } catch (...) {}
            if (name.empty()) return;
            {
                std::lock_guard<std::mutex> lk(_watch_mu);
                bool changed = false;
                for (auto& w : _watch)
                    if (w.code == code && w.name != name) { w.name = name; changed = true; }
                if (!changed) return;
            }
            _saveWatch();
            _rebuildItemsFromWatch();
            _name_ready.store(true);
            mclog::tagInfo(TAG, "name: {} = {}", code, name);
        }, 16 * 1024)) {
        mclog::tagWarn(TAG, "name worker spawn failed");
    }
}

// ── 通用代码输入弹窗: 添加自选股 (oneapp n 键) / 东财 API-KEY (oneapp s 键) ──
void AppStocks::_openInputModal(InputMode mode)
{
    LvglLockGuard lock;
    if (!_scr || _add_modal || _add_closing) return;
    _input_mode = mode;
    const bool em = (mode == InputMode::EmKey);

    _add_modal = lv_obj_create(_scr);
    lv_obj_set_size(_add_modal, SCREEN_W, SCREEN_H);
    lv_obj_set_pos(_add_modal, 0, 0);
    lv_obj_set_style_bg_color(_add_modal, lv_color_hex(C_BG()), 0);
    lv_obj_set_style_border_width(_add_modal, 0, 0);
    lv_obj_set_style_radius(_add_modal, 0, 0);
    lv_obj_set_style_pad_all(_add_modal, 0, 0);
    lv_obj_clear_flag(_add_modal, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(_add_modal, LV_OBJ_FLAG_CLICKABLE);   // 挡住底下的卡片

    lv_obj_t* title = lv_label_create(_add_modal);
    lv_label_set_text(title, em ? "同步东财自选股" : "添加自选股");
    lv_obj_set_style_text_font(title, zh_font_lg(), 0);
    lv_obj_set_style_text_color(title, lv_color_hex(C_TEXT()), 0);
    lv_obj_set_pos(title, 32, 24);

    lv_obj_t* tip = lv_label_create(_add_modal);
    lv_label_set_text(tip, em
        ? "东财妙想 API-KEY：同步后用东财自选替换本地列表"
        : "输入 6 位代码，或 sh/sz/bj + 6 位（如 600519）");
    lv_obj_set_style_text_font(tip, zh_font_sm(), 0);
    lv_obj_set_style_text_color(tip, lv_color_hex(C_DIM()), 0);
    lv_obj_set_pos(tip, 32, 82);

    _add_ta = lv_textarea_create(_add_modal);
    lv_obj_set_size(_add_ta, 620, 96);
    lv_obj_set_pos(_add_ta, 32, 132);
    lv_textarea_set_one_line(_add_ta, true);
    lv_textarea_set_max_length(_add_ta, em ? 128 : 8);
    lv_textarea_set_placeholder_text(_add_ta, em ? "API-KEY" : "600519");
    const lv_font_t* ta_font = em ? &lv_font_montserrat_24
                                  : &lv_font_montserrat_38;
    lv_obj_set_style_text_font(_add_ta, ta_font, 0);
    lv_obj_set_style_text_font(_add_ta, ta_font, LV_PART_TEXTAREA_PLACEHOLDER);
    lv_obj_set_style_bg_color(_add_ta, lv_color_hex(C_HEADER()), 0);
    lv_obj_set_style_border_color(_add_ta, lv_color_hex(theme::cur().accent), 0);
    lv_obj_set_style_border_width(_add_ta, 2, 0);
    lv_obj_set_style_radius(_add_ta, 12, 0);
    lv_obj_set_style_text_color(_add_ta, lv_color_hex(C_TEXT()), 0);
    lv_obj_set_style_pad_hor(_add_ta, 16, 0);
    if (em) {   // 回填已保存的 KEY, 便于核对/更换
        const std::string saved = GetHAL()->getConfig(kEmKeyNvs, "");
        if (!saved.empty()) lv_textarea_set_text(_add_ta, saved.c_str());
    }
    // 实体键盘输入走 lvKbGroup 的焦点对象 (与 SSH/LoRa/想法同款)
    if (GetHAL()->lvKbGroup) {
        lv_group_add_obj(GetHAL()->lvKbGroup, _add_ta);
        lv_group_focus_obj(_add_ta);
    }

    _add_hint = lv_label_create(_add_modal);
    lv_label_set_text(_add_hint, "");
    lv_obj_set_style_text_font(_add_hint, zh_font_sm(), 0);
    lv_obj_set_style_text_color(_add_hint, lv_color_hex(C_UP()), 0);
    lv_obj_set_pos(_add_hint, 32, 244);

    auto mk_btn = [&](const char* txt, int x, uint32_t bg, lv_event_cb_t cb) {
        lv_obj_t* b = lv_button_create(_add_modal);
        lv_obj_set_size(b, 170, 96);
        lv_obj_set_pos(b, x, 132);
        lv_obj_set_style_bg_color(b, lv_color_hex(bg), 0);
        lv_obj_set_style_radius(b, 12, 0);
        lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, this);
        lv_obj_t* l = lv_label_create(b);
        lv_label_set_text(l, txt);
        lv_obj_set_style_text_font(l, zh_font_lg(), 0);
        lv_obj_set_style_text_color(l, lv_color_hex(0xFFFFFF), 0);
        lv_obj_center(l);
    };
    mk_btn(em ? "同步" : "添加", 700, theme::cur().accent, [](lv_event_t* e) {
        static_cast<AppStocks*>(lv_event_get_user_data(e))->_submitInput();
    });
    mk_btn("取消", 900, 0x33363A, [](lv_event_t* e) {
        static_cast<AppStocks*>(lv_event_get_user_data(e))->_closeAddModal();
    });

    // 屏幕键盘 (有实体键盘就不弹, 与 LoRa Chat 同款)
    _add_kb = lv_keyboard_create(_add_modal);
    lv_obj_set_size(_add_kb, SCREEN_W, 340);
    lv_obj_align(_add_kb, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_keyboard_set_textarea(_add_kb, _add_ta);
    lv_obj_add_event_cb(_add_kb, [](lv_event_t* e) {
        static_cast<AppStocks*>(lv_event_get_user_data(e))->_submitInput();
    }, LV_EVENT_READY, this);
    lv_obj_add_event_cb(_add_kb, [](lv_event_t* e) {
        static_cast<AppStocks*>(lv_event_get_user_data(e))->_closeAddModal();
    }, LV_EVENT_CANCEL, this);
    if (GetHAL()->usbKeyboardDetect()) lv_obj_add_flag(_add_kb, LV_OBJ_FLAG_HIDDEN);
}

void AppStocks::_closeAddModal()
{
    if (!_add_modal || _add_closing) return;
    _add_closing = true;
    // 从键盘/按钮自身回调里删祖先 → 必须延迟到本轮事件之后 (app_lottery 实锤)。
    // 只把 this 交给 lv_async_call (app 常驻), 不拿弹窗指针: 期间若 app 被收尾,
    // _destroyUi 已把弹窗随 _scr 删除并置空, 回调看到 _add_modal==null 直接跳过,
    // 不存在悬垂对象。
    lv_async_call([](void* u) {
        static_cast<AppStocks*>(u)->_finishCloseAddModal();
    }, this);
}

void AppStocks::_finishCloseAddModal()
{
    _add_closing = false;
    if (!_add_modal) return;          // 已被 _destroyUi 连带删除
    if (GetHAL()->lvKbGroup && _add_ta) lv_group_remove_obj(_add_ta);
    lv_obj_delete(_add_modal);
    _add_modal = _add_ta = _add_kb = _add_hint = nullptr;
}

void AppStocks::_submitInput()
{
    if (!_add_ta || !_add_hint) return;
    const char* txt = lv_textarea_get_text(_add_ta);

    // ── 东财 API-KEY: 存 NVS → 关弹窗 → 异步同步自选股 ──
    if (_input_mode == InputMode::EmKey) {
        const std::string key = trim_copy(txt ? txt : "");
        if (key.empty()) {
            lv_label_set_text(_add_hint, "API-KEY 为空");
            lv_obj_set_style_text_color(_add_hint, lv_color_hex(C_UP()), 0);
            return;
        }
        GetHAL()->setConfig(kEmKeyNvs, key);
        _closeAddModal();
        _toast("同步中…", theme::cur().accent);
        _fetchEmWatchAsync(key);
        mclog::tagInfo(TAG, "em sync start");
        return;
    }

    // ── 添加自选股 ──
    const std::string code = norm_watch_code(txt ? txt : "");
    if (code.empty()) {
        lv_label_set_text(_add_hint, "代码无效：6 位数字，或 sh/sz/bj + 6 位");
        lv_obj_set_style_text_color(_add_hint, lv_color_hex(C_UP()), 0);
        return;
    }
    bool dup = false;
    {
        std::lock_guard<std::mutex> lk(_watch_mu);
        for (const auto& w : _watch)
            if (w.code == code) { dup = true; break; }
        if (!dup) _watch.push_back(WatchItem{code, bare_code(code)});
    }
    if (dup) {
        lv_label_set_text(_add_hint, "已在自选股");
        lv_obj_set_style_text_color(_add_hint, lv_color_hex(C_DIM()), 0);
        return;
    }
    _saveWatch();
    _rebuildItemsFromWatch();
    _closeAddModal();
    _refreshUiFromItems();
    _fetchStocksAsync();          // 立即拉一次 (新代码行情)
    _fetchWatchNameAsync(code);   // 名字异步补
    // 有东财 KEY 时同步把这只加到东财自选 (oneapp 的 add 语义, manage 接口)
    const bool em_sync = !GetHAL()->getConfig(kEmKeyNvs, "").empty();
    _toast("已添加 " + bare_code(code) +
           (em_sync ? " · 正在同步东财…" : ""), theme::cur().accent);
    if (em_sync) _pushEmAddAsync(code);
    mclog::tagInfo(TAG, "watch added: {}", code);
}

// ── 东财妙想自选股同步 (oneapp fetchers.em_watchlist_fetch 移植) ────────────
// POST https://mkapi2.dfcfs.com/finskillshub/api/claw/self-select/get
// header: apikey；body {}。接口异步: 首响可能只有查询容器 (无 allResults),
// 间隔 1.2s 重试至多 3 次。成功后整体替换本地自选 (名字用东财返回的 UTF-8)。
void AppStocks::_fetchEmWatchAsync(const std::string& key)
{
    if (_em_in_flight.exchange(true)) return;
    if (!GetHAL()->tryRunDetached([this, key]() {
            _emFetchWorker(key);
            _em_in_flight.store(false);
        }, 24 * 1024)) {
        _em_in_flight.store(false);
        {
            std::lock_guard<std::mutex> lk(_em_mu);
            _em_ok = false;
            _em_count = 0;
            _em_msg = "同步任务创建失败";
        }
        _em_ready.store(true);
    }
}

void AppStocks::_emFetchWorker(const std::string& key)
{
    bool ok = false;
    int count = 0;
    std::string msg;
    std::vector<WatchItem> items;

    for (int attempt = 0; attempt < 3; attempt++) {
        auto resp = GetHAL()->httpPost(kEmGetUrl, "{}", {
            {"apikey", key},
            {"Content-Type", "application/json"},
            {"User-Agent", kEmUa},
        });
        if (!resp.ok) {
            msg = "HTTP " + std::to_string(resp.status);
            break;
        }
        bool retry = false;
        try {
            auto j = PsramJson::parse(resp.body, nullptr, false);
            if (j.is_discarded() || !j.is_object()) {
                msg = "响应格式错误";
                break;
            }
            const auto& data = j["data"];
            if (!data.is_object() || !data.contains("allResults") ||
                data["allResults"].is_null()) {
                if (attempt < 2) {
                    retry = true;   // 东财异步: 首响可能只有 SELECT_STOCK 容器
                } else {
                    const std::string m = j.value("message", std::string());
                    msg = m.empty() ? "无结果（去东财 App 确认）" : m;
                }
            } else {
                auto add_block = [&](const auto& block) {
                    if (!block.is_object()) return;
                    const auto& res = block["result"];
                    if (!res.is_object()) return;
                    const auto& rows = res["dataList"];
                    if (!rows.is_array()) return;
                    for (const auto& row : rows) {
                        if (!row.is_object()) continue;
                        std::string raw = row.value("SECURITY_CODE", std::string());
                        std::string mkt = row.value("MARKET_SHORT_NAME", std::string());
                        const std::string name =
                            row.value("SECURITY_SHORT_NAME", std::string());
                        for (auto& c : raw) c = (char)tolower((unsigned char)c);
                        for (auto& c : mkt) c = (char)tolower((unsigned char)c);
                        const bool mkt_ok = (mkt == "sh" || mkt == "sz" || mkt == "bj");
                        const bool raw_prefixed =
                            raw.size() == 8 && (raw.rfind("sh", 0) == 0 ||
                                                raw.rfind("sz", 0) == 0 ||
                                                raw.rfind("bj", 0) == 0);
                        const std::string qt = norm_watch_code(
                            (mkt_ok && !raw_prefixed) ? mkt + raw : raw);
                        if (qt.empty()) continue;   // 港美股等跳过
                        bool dup = false;
                        for (const auto& w : items)
                            if (w.code == qt) { dup = true; break; }
                        if (!dup) items.push_back({qt, name});
                    }
                };
                const auto& allr = data["allResults"];
                if (allr.is_array()) {
                    for (const auto& b : allr) add_block(b);
                } else {
                    add_block(allr);   // dict 单块形态
                }
                if (items.empty()) {
                    msg = "东财自选为空（去东财 App 确认）";
                } else {
                    ok = true;
                    count = (int)items.size();
                }
            }
        } catch (...) {
            msg = "解析失败";
            break;
        }
        if (ok || !retry) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1200));
    }

    if (ok) {
        {
            std::lock_guard<std::mutex> lk(_watch_mu);
            _watch = std::move(items);
        }
        _saveWatch();
        _rebuildItemsFromWatch();   // 行情交给随后 _fetchStocksAsync
    }
    {
        std::lock_guard<std::mutex> lk(_em_mu);
        _em_ok = ok;
        _em_count = count;
        _em_msg = msg;
    }
    _em_ready.store(true);
    mclog::tagInfo(TAG, "em sync done ok={} count={} msg={}", ok, count, msg);
}

void AppStocks::_applyEmResult()
{
    bool ok;
    int count;
    std::string msg;
    {
        std::lock_guard<std::mutex> lk(_em_mu);
        ok = _em_ok;
        count = _em_count;
        msg = _em_msg;
    }
    if (ok) {
        _refreshUiFromItems();
        _toast("已同步 " + std::to_string(count) + " 只（替换本地自选）",
               theme::cur().ok);
        _fetchStocksAsync();
    } else {
        _toast("同步失败：" + msg, theme::cur().danger);
    }
    mclog::tagInfo(TAG, "em result ok={} count={}", ok, count);
}

// ── 单只追加: 本地添加后同步到东财自选 (有 API-KEY 时) ─────────────────────
// 妙想 manage 是自然语言接口: {"query":"把600519添加到我的自选股列表"}
// (hermes _stocks.py add_portfolio_stock 同款); 代码可直接被识别.
void AppStocks::_pushEmAddAsync(const std::string& code)
{
    const std::string key = GetHAL()->getConfig(kEmKeyNvs, "");
    if (key.empty()) return;
    // 与全量同步共用同一把「东财操作在飞」闸, 避免两个 manage/get 并发
    if (_em_in_flight.exchange(true)) {
        mclog::tagInfo(TAG, "em add skipped (busy)");
        return;
    }
    if (!GetHAL()->tryRunDetached([this, code, key]() {
            _emAddWorker(code);
            _em_in_flight.store(false);
        }, 16 * 1024)) {
        _em_in_flight.store(false);
        std::lock_guard<std::mutex> lk(_em_mu);
        _em_add_ok = false;
        _em_add_code = bare_code(code);
        _em_add_msg = "同步任务创建失败";
        _em_add_ready.store(true);
    }
}

void AppStocks::_emAddWorker(const std::string& code)
{
    const std::string body =
        "{\"query\":\"把" + bare_code(code) + "添加到我的自选股列表\"}";
    auto resp = GetHAL()->httpPost(kEmManageUrl, body, {
        {"apikey", GetHAL()->getConfig(kEmKeyNvs, "")},
        {"Content-Type", "application/json"},
        {"User-Agent", kEmUa},
    });
    bool ok = false;
    std::string msg;
    if (resp.ok) {
        try {
            auto j = PsramJson::parse(resp.body, nullptr, false);
            if (!j.is_discarded() && j.is_object()) {
                ok = (j.value("status", -1) == 0 || j.value("code", -1) == 0);
                if (!ok) msg = j.value("message", std::string("未知错误"));
            } else {
                msg = "响应格式错误";
            }
        } catch (...) {
            msg = "解析失败";
        }
    } else {
        msg = "HTTP " + std::to_string(resp.status);
    }
    {
        std::lock_guard<std::mutex> lk(_em_mu);
        _em_add_ok = ok;
        _em_add_code = bare_code(code);
        _em_add_msg = msg;
    }
    _em_add_ready.store(true);
    mclog::tagInfo(TAG, "em add {} ok={} msg={}", code, ok, msg);
}

void AppStocks::_applyEmAddResult()
{
    bool ok;
    std::string code, msg;
    {
        std::lock_guard<std::mutex> lk(_em_mu);
        ok = _em_add_ok;
        code = _em_add_code;
        msg = _em_add_msg;
    }
    if (ok) _toast("已同步到东财自选：" + code, theme::cur().ok);
    else    _toast("东财同步失败：" + msg, theme::cur().danger);
    mclog::tagInfo(TAG, "em add result {} ok={}", code, ok);
}

// 3.5s 自动消失的提示条 (同步中/同步结果)
void AppStocks::_toast(const std::string& text, uint32_t color)
{
    LvglLockGuard lock;
    if (!_scr) return;
    if (!_toast_lbl) {
        _toast_lbl = lv_label_create(_scr);
        lv_obj_set_style_bg_color(_toast_lbl, lv_color_hex(0x000000), 0);
        lv_obj_set_style_bg_opa(_toast_lbl, LV_OPA_70, 0);
        lv_obj_set_style_radius(_toast_lbl, 12, 0);
        lv_obj_set_style_pad_all(_toast_lbl, 16, 0);
        lv_obj_set_style_text_font(_toast_lbl, zh_font_lg(), 0);
        lv_obj_set_style_text_align(_toast_lbl, LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_long_mode(_toast_lbl, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(_toast_lbl, 1000);
        lv_obj_align(_toast_lbl, LV_ALIGN_BOTTOM_MID, 0, -28);
    }
    lv_label_set_text(_toast_lbl, text.c_str());
    lv_obj_set_style_text_color(_toast_lbl, lv_color_hex(color), 0);
    lv_obj_clear_flag(_toast_lbl, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(_toast_lbl);
    if (_toast_timer) {
        lv_timer_reset(_toast_timer);
    } else {
        _toast_timer = lv_timer_create([](lv_timer_t* t) {
            auto* self = static_cast<AppStocks*>(lv_timer_get_user_data(t));
            if (self->_toast_lbl)
                lv_obj_add_flag(self->_toast_lbl, LV_OBJ_FLAG_HIDDEN);
            self->_toast_timer = nullptr;
            lv_timer_del(t);
        }, 3500, this);
    }
}

void AppStocks::_deleteWatchItem(const std::string& code)
{
    bool removed = false;
    {
        std::lock_guard<std::mutex> lk(_watch_mu);
        for (auto it = _watch.begin(); it != _watch.end(); ++it) {
            if (it->code == code) { _watch.erase(it); removed = true; break; }
        }
    }
    if (!removed) return;
    _saveWatch();
    {
        std::lock_guard<std::mutex> lk(_quotes_mu);
        _quotes.erase(code);
    }
    _rebuildItemsFromWatch();
    _closeDetail();              // 从走势图弹窗里点的删除 → 关弹窗
    _refreshUiFromItems();
    mclog::tagInfo(TAG, "watch removed: {}", code);
}

// ════════════════════════════════════════════════════════════════════════════
//  自选股 noteserver KV 同步 (2027-01-02): oneapp 自选存云端 /v1/kv/watch
//  (ECS oneapp.apisz.top, 想法/日程同账号同 token, NVS notes_token),
//  Zero/网页 oneapp 与 Tab5 由此互通. 值格式与 oneapp finWatch 完全一致.
//  推 = _saveWatch 后 (内容签名去重防回声, oneapp kvLastPush 同款);
//  拉 = onOpen (云端优先覆盖本地 = oneapp kvPullAll 定版; 云端没存过且
//  本地非空 = 首推). 未登录想法云 → 静默跳过. 与东财妙想同步互相独立.
// ════════════════════════════════════════════════════════════════════════════
std::string AppStocks::_watchJsonOf(const std::vector<WatchItem>& v) const
{
    // 代码/名字是 ASCII+UTF-8, 名字来自云端/东财仍做最小 JSON 转义
    std::string out = "{\"items\":[";
    bool first = true;
    for (const auto& w : v) {
        if (!first) out += ',';
        first = false;
        out += "{\"code\":\"";
        for (char c : w.code) {
            if (c == '"' || c == '\\') out += '\\';
            out += c;
        }
        out += "\",\"name\":\"";
        for (char c : w.name) {
            if (c == '"' || c == '\\') out += '\\';
            out += c;
        }
        out += "\"}";
    }
    out += "]}";
    return out;
}

void AppStocks::_kvPushWatchAsync()
{
    bool expected = false;
    if (!_kv_push_in_flight.compare_exchange_strong(expected, true)) return;
    auto alive = _alive;
    if (!GetHAL()->tryRunDetached([this, alive]() {
        if (*alive) _kvWatchWorker(false);
        _kv_push_in_flight = false;
    }, 16 * 1024)) {
        _kv_push_in_flight = false;
    }
}

void AppStocks::_kvPullWatchAsync()
{
    bool expected = false;
    if (!_kv_pull_in_flight.compare_exchange_strong(expected, true)) return;
    auto alive = _alive;
    if (!GetHAL()->tryRunDetached([this, alive]() {
        if (*alive) _kvWatchWorker(true);
        _kv_pull_in_flight = false;
    }, 16 * 1024)) {
        _kv_pull_in_flight = false;
    }
}

void AppStocks::_kvWatchWorker(bool pull)
{
    const std::string tok = GetHAL()->getConfig("notes_token", "");
    if (tok.empty()) return;   // 未登录想法云 → KV 不通 (oneapp naTok() 空同款短路)

    // 云端优先采纳分支 (pull): GET {ok:1(数字!), k, v:{items}, updated}
    if (pull) {
        auto resp = GetHAL()->httpGet(std::string(kNaBase) + "/v1/kv/watch",
                                      {{"Authorization", "Bearer " + tok}});
        bool found = false;
        double updated = 0;
        std::vector<WatchItem> cloud;
        if (resp.ok) {
            auto j = PsramJson::parse(resp.body, nullptr, false);
            if (!j.is_discarded() && j.is_object()) {
                auto oit = j.find("ok");
                auto vit = j.find("v");
                // ⚠️ noteserver 回 "ok":1 是数字不是布尔 —— is_boolean() 恒假,
                // 首版因此每次打开都走「没存过→首推」把 oneapp 侧改动洗掉
                // (2027-01-02 真机实锤)
                const bool okv = oit != j.end() &&
                                 ((oit->is_boolean() && oit->get<bool>()) ||
                                  (oit->is_number() && oit->get<double>() != 0.0));
                if (okv && vit != j.end() && vit->is_object()) {
                    auto iit = vit->find("items");
                    if (iit != vit->end() && iit->is_array()) {
                        for (const auto& x : *iit) {
                            WatchItem w;
                            w.code = jstr(x, "code");
                            w.name = jstr(x, "name");
                            if (w.code.size() >= 6) cloud.push_back(std::move(w));
                        }
                        found = true;   // 云端存过 (空列表也算存过 = 不首推)
                        updated = jnum(j, "updated");
                    }
                }
            }
        } else if (resp.status != 404) {
            // 404 = 云端没存过 (走下面首推); 其余真失败告警返回
            mclog::tagWarn(TAG, "kv watch pull fail status={}", resp.status);
            return;
        }
        if (found) {
            // 水位守卫 (oneapp kvPullAll 同款): 云端 updated 没越过上次见过的
            // 水位 = 本地领先待推/无变化, 拿旧云端覆盖本地会把本地改动洗掉
            {
                std::lock_guard<std::mutex> lk(_kv_mu);
                if (_kv_seen_updated > 0 && updated <= _kv_seen_updated) return;
                _kv_watch_cloud = std::move(cloud);
                _kv_watch_updated = (int64_t)updated;
                _kv_watch_ok = true;
            }
            _kv_watch_ready = true;   // onRunning → _applyKvWatch
            return;
        }
        // 云端没存过 (含 404): 本地非空即首推 (oneapp kvPullAll 同款), 落到下面 PUT
    }

    // 推本地 (内容签名去重: 没变不推防回声, oneapp kvLastPush 同款)
    std::string body;
    {
        std::lock_guard<std::mutex> lk(_watch_mu);
        if (_watch.empty()) return;
        body = _watchJsonOf(_watch);
        if (body == _kv_last_sig) return;
        _kv_last_sig = body;
    }
    auto resp = GetHAL()->httpPut(std::string(kNaBase) + "/v1/kv/watch", body,
                                  {{"Authorization", "Bearer " + tok},
                                   {"Content-Type", "application/json"}});
    if (!resp.ok) {
        mclog::tagWarn(TAG, "kv watch push fail status={} body={:.80}", resp.status, body);
        std::lock_guard<std::mutex> lk(_watch_mu);
        _kv_last_sig.clear();   // 失败清签名, 下次变更/重开重推
        return;
    }
    mclog::tagInfo(TAG, "kv watch pushed {} items {}B", (int)_watch.size(), body.size());
    // 推完 GET 一次登记 updated 水位 (oneapp kvPush 同款): 否则下次周期拉会拿
    // 刚推的内容白走一遍采纳, 且并发写入的判定会错位
    auto g = GetHAL()->httpGet(std::string(kNaBase) + "/v1/kv/watch",
                               {{"Authorization", "Bearer " + tok}});
    if (g.ok) {
        auto j = PsramJson::parse(g.body, nullptr, false);
        if (!j.is_discarded() && j.is_object()) {
            std::lock_guard<std::mutex> lk(_kv_mu);
            _kv_seen_updated = (int64_t)jnum(j, "updated");
        }
    }
}

void AppStocks::_applyKvWatch()
{
    std::vector<WatchItem> cloud;
    int64_t updated = 0;
    {
        std::lock_guard<std::mutex> lk(_kv_mu);
        if (!_kv_watch_ok) return;
        cloud = std::move(_kv_watch_cloud);
        updated = _kv_watch_updated;
        _kv_watch_ok = false;
    }
    _kv_seen_updated = updated;   // 登记水位 (周期拉的守卫基线)
    std::string cj = _watchJsonOf(cloud);
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(_watch_mu);
        if (_watchJsonOf(_watch) == cj) {
            _kv_last_sig = cj;      // 与云端一致: 登记签名防后续回声推
        } else {
            _watch = cloud;         // 云端优先 (oneapp kvApplyLocal 定版)
            _kv_last_sig = cj;      // 采纳内容 = 云内容, _saveWatch 触发的推会被签名拦下
            changed = true;
        }
    }
    if (!changed) return;
    mclog::tagInfo(TAG, "kv watch adopted {} items", (int)cloud.size());
    _saveWatch();                   // NVS 落盘 (KV push 因签名相同跳过)
    _rebuildItemsFromWatch();
    _refreshUiFromItems();
    _fetchStocksAsync();            // 新股票补行情
}
