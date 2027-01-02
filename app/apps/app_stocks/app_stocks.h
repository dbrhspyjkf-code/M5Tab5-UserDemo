#pragma once
#include "../utils/theme/theme.h"
#include <mooncake.h>
#include <lvgl.h>
#include <functional>
#include <vector>
#include <string>
#include <atomic>
#include <mutex>
#include <functional>
#include <memory>
#include <unordered_map>

#ifndef PLATFORM_BUILD_DESKTOP
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#endif

class AppStocks : public mooncake::AppAbility {
public:
    AppStocks();
    void setCloseCallback(std::function<void()> cb) { _close_cb = std::move(cb); }
    // 前台独占屏保 (radio/player/gallery 同款): 行情页盯盘期间不进屏保
    void setBlocker(std::function<void(bool)> cb) { _block = std::move(cb); }

    void onCreate()  override;
    void onOpen()    override;
    void onRunning() override;
    void onClose()   override;

private:
    // 自选股卡片数据 (本地自选 + 腾讯实时行情合并后的视图模型)
    struct StockItem {
        std::string code;    // qt 代码 sh600519 / sz000001 / bj430047
        std::string name;
        float price   {0};
        float chg     {0};   // 涨跌幅 %
        float pchg    {0};   // 涨跌额
        bool  has_quote {false};   // false = 行情未到/停牌, 卡片显示 "--"
    };
    // 本地自选股 (NVS 持久化, oneapp 同款: 设备自己维护列表, 不依赖服务端)
    struct WatchItem {
        std::string code;    // qt 代码 (带 sh/sz/bj 前缀, 幂等)
        std::string name;    // 添加后异步补 (腾讯 ifzq UTF-8 名字), 未知时回退代码
    };
    struct Quote {
        bool  ok {false};
        float price {0}, chg {0}, pchg {0};
    };
    // 通用代码输入弹窗的两种用途 (添加自选股 / 东财 API-KEY)
    enum class InputMode { AddStock, EmKey };

    // ── Layout ─────────────────────────────────────────────────────────
    static constexpr int SCREEN_W    = 1280;
    static constexpr int SCREEN_H    = 720;
    // 顶栏 (三页签: 自选股/指数/商品, oneapp fin-tabs 同款), 页面内容从其下开始
    static constexpr int HEADER_H    = 56;
    // 底部信息跑马灯 (oneapp fin-ipo 同款: 指数+新股, 涨红跌绿, 恒速循环;
    // 2026-12-15 用户指定加高加大字: 60px + 30px 中文)
    static constexpr int TICKER_H    = 60;
    // ── 指数看板页: 17 指数 3 分组 (oneapp IDX_GROUPS 同款, 2026-12-15 对齐):
    //    A股 11 / 港股 3 / 美股 3. 卡片 3 行 = 名/价/涨跌, 点击开图.
    struct IndexDef { const char* name; const char* tencent; };  // tencent = qt.gtimg 代码
    static constexpr IndexDef kIndices[17] = {
        {"上证指数", "sh000001"}, {"深证成指", "sz399001"}, {"深证综指", "sz399106"},
        {"创业板指", "sz399006"}, {"科创综指", "sh000688"}, {"沪深300",  "sh000300"},
        {"中证A500", "sh000510"}, {"上证50",   "sh000016"}, {"中证500",  "sh000905"},
        {"中证1000", "sh000852"}, {"北证50",   "bj899050"},
        {"恒生指数", "r_hkHSI"},  {"恒生国企", "r_hkHSCEI"}, {"恒生科技", "r_hkHSTECH"},
        {"道琼斯",   "usDJI"},    {"纳斯达克", "usIXIC"},   {"标普500",  "usINX"},
    };
    struct IndexGroupDef { const char* name; int first; int count; };
    static constexpr IndexGroupDef kIndexGroups[3] = {
        {"A股", 0, 11}, {"港股", 11, 3}, {"美股", 14, 3},
    };
    struct IndexQuote {
        bool ok = false;
        float price{0}, chg_amt{0}, chg_pct{0};
        float amount{0};   // 成交额(万元, 仅A股)
    };
    IndexQuote _index_quotes[17] = {};     // guarded by _index_mu
    std::mutex _index_mu;
    std::atomic<bool> _index_ready{false};
    lv_obj_t* _index_cards[17]  {nullptr};
    lv_obj_t* _index_name[17]   {nullptr};
    lv_obj_t* _index_price[17]  {nullptr};
    lv_obj_t* _index_chg[17]    {nullptr};   // 「+x.xx  +y.yy%」合并一行 (oneapp fchg)
    lv_obj_t* _index_amt[17]    {nullptr};   // A股右上角「额 n亿」(港美为空)
    lv_obj_t* _index_page       {nullptr};  // 指数页容器
    lv_obj_t* _index_scroll     {nullptr};  // 指数页纵向滚动 (17 卡 3 分组超一屏)
    lv_obj_t* _stocks_page      {nullptr};  // 自选股页容器
    int        _page            = 0;        // 0=自选 1=指数 2=商品 3=情绪 4..6=涨幅/跌幅/成交额榜
    uint32_t   _last_index_ms   = 0;
    int64_t    _last_flip_ms    = 0;    // 上次切页时刻: 双轨判据去重 (GESTURE+RELEASED)
    int64_t    _last_exit_ms    = 0;    // 上次退出请求时刻: 同上 (上拨双轨去重)
    void _buildIndexPage();
    void _fetchIndicesAsync();
    void _applyIndices();
    void _indexFetchWorker();
    void _setPage(int page);
    // 总页数 7 (2027-01-02 对齐 oneapp: 自选/指数/商品/情绪/三榜单)
    static constexpr int PAGE_N = 7;
    // 顶栏七页签 (oneapp fin-tabs; 左右拨切页保留, 页签可点)
    lv_obj_t* _page_tab_btn[PAGE_N] {};

    // ── 市场情绪页 (oneapp emo 同款, 2027-01-02): 口径照搬 Vernier
    //    emotion_snapshot —— 情绪分 = 35% 热度 + 40% 赚钱效应 + 25% 结构 −
    //    25% 跌停压力 (0-100). 输入 = 东财四池 (涨停/炸板/跌停/昨日涨停,
    //    push2ex.eastmoney.com 直连; 节假日自动回落最近交易日 qdate) +
    //    沪深涨跌家数 (data.eastmoney.com 选股列表全市场 6 页×1000 自数 —
    //    push2 ulist 本网络被 TCP 级封禁, oneapp 同款回落路).
    struct EmoSnapshot {
        bool  ok = false;
        int   lu = 0, broken = 0, limit_down = 0;   // 涨停/炸板/跌停家数
        int   max_streak = 0, first_board = 0;      // 最高连板 / 首板数
        int   up = 0, down = 0, flat = -1;          // 涨跌家数; flat=-1 = 未取到 (不画涨跌条)
        float promotion_rate = 0;                   // 晋级率 %
        float yesterday_premium = 0;                // 昨日涨停溢价 %
        float broken_rate = 0;                      // 炸板率 %
        float score = 0;                            // 情绪分 0-100
        int   qdate = 0;                            // 数据交易日 yyyymmdd
        bool  partial = false;                      // 炸板/跌停/昨日涨停池缺
        int64_t wall_at = 0;                        // 拉到时刻 (epoch 秒, 「更新 HH:MM」用)
    };
    EmoSnapshot _emo {};                     // guarded by _emo_mu
    std::mutex  _emo_mu;
    std::atomic<bool> _emo_ready{false};     // worker 完成 → onRunning 消费
    std::atomic<bool> _emo_in_flight{false};
    std::atomic<bool> _emo_fail{false};      // 最近一次失败 (盘外也允许重试)
    uint32_t   _last_emo_ms = 0;
    static constexpr int EMO_INTERVAL_MS  = 60 * 1000;  // oneapp emoTick 同款, 仅情绪页可见时拉
    // 情绪页 UI handles (_buildEmoPage 建一次, _applyEmo 刷新; 2027-01-02 参考
    // oneapp 宽屏版改版: 左半圆仪表盘(三等分色带+指针+大分数) + 左下档位/阶段/
    // 元信息, 右列涨跌家数条 + 四指标行, 口径注收底)
    lv_obj_t* _emo_page        {nullptr};
    lv_obj_t* _emo_gauge_arc[3] {};        // 三段色带 lv_arc (绿/黄/红, 静态)
    lv_obj_t* _emo_needle      {nullptr};  // 指针 (lv_line, 端点随分数重算)
    lv_point_precise_t _emo_needle_pts[2] {};   // lv_line 持有裸指针, 必须是成员
    lv_obj_t* _emo_pivot       {nullptr};  // 轴心圆
    lv_obj_t* _emo_score_lbl   {nullptr};  // 大分数 (旁缀静态「/100」)
    lv_obj_t* _emo_verb_lbl    {nullptr};  // 强烈看多/看多/观望/谨慎/看空
    lv_obj_t* _emo_phase_chip  {nullptr};  // 阶段胶囊 (发酵/主升 等)
    lv_obj_t* _emo_phase_lbl   {nullptr};  // 胶囊内文字
    lv_obj_t* _emo_meta_lbl    {nullptr};  // 最高N连板 · 首板M只 · 数据日 · 更新时间
    lv_obj_t* _emo_status_lbl  {nullptr};  // 拉取中/失败/池缺提示
    lv_obj_t* _emo_br_bar      {nullptr};  // 涨跌家数三段条 (容器)
    lv_obj_t* _emo_br_up       {nullptr};  // 红/灰/绿三段
    lv_obj_t* _emo_br_mid      {nullptr};
    lv_obj_t* _emo_br_down     {nullptr};
    lv_obj_t* _emo_leg_up      {nullptr};  // 「上涨 x」/「平盘 y」/「下跌 z」
    lv_obj_t* _emo_leg_mid     {nullptr};
    lv_obj_t* _emo_leg_down    {nullptr};
    lv_obj_t* _emo_row_title[4] {};        // 四指标行标题 (涨停跌停/昨日溢价/晋级率/炸板率)
    lv_obj_t* _emo_row_val[4]  {};          // 四指标值
    lv_obj_t* _emo_row_bar[4]  {};          // 四指标条 (lv_bar 细轨)
    void _buildEmoPage();
    void _fetchEmoAsync();
    void _emoFetchWorker();
    void _applyEmo();

    // ── 榜单三页 (oneapp RANK_DEFS 同款, 2027-01-02): 东财选股列表按
    //    CHANGE_RATE/DEAL_AMOUNT 排序直取前 20, 全 A 口径 (含风险警示板/北交所).
    //    设备原生 HTTP 无 CORS 限制 → data.eastmoney.com 直连 (oneapp 浏览器
    //    跨域才需网关臂). 切到页签才拉, 可见 15s 一拉 (oneapp rankTick 同款).
    struct RankItem {
        std::string qt_code;    // sh600519 (SECUCODE 映射, 点卡开走势图)
        std::string name;
        float price{0}, pct{0}, pchg{0}, amt{0};   // 价/涨跌幅%/涨跌额/成交额(元)
        bool ok {false};
    };
    struct RankList {
        bool ok = false;
        int64_t ts = 0;                         // 拉到时刻 (epoch 秒, 「更新 HH:MM」用)
        std::vector<RankItem> items;
    };
    static constexpr int RANK_PAGE_N   = 3;    // 涨幅/跌幅/成交额
    static constexpr int RANK_CNT      = 20;   // 每榜前 20 (oneapp RANK_N 同款)
    static constexpr int RANK_INTERVAL_MS = 15 * 1000;
    RankList _rank[RANK_PAGE_N];               // guarded by _rank_mu
    std::mutex _rank_mu;
    std::atomic<int>  _rank_ready_mask{0};     // bit0..2 = 榜 worker 完成 → onRunning 消费
    std::atomic<int>  _rank_fail_mask{0};      // 最近失败位 (盘外也允许重试)
    std::atomic<bool> _rank_in_flight[RANK_PAGE_N] {};
    uint32_t _last_rank_ms[RANK_PAGE_N] {};
    lv_obj_t* _rank_page[RANK_PAGE_N]  {};     // 页容器
    lv_obj_t* _rank_sub[RANK_PAGE_N]   {};     // 「全 A · 前 20 · 更新 …」副标题行
    lv_obj_t* _rank_scroll[RANK_PAGE_N]{};
    lv_obj_t* _rank_cards[RANK_PAGE_N][RANK_CNT] {};
    lv_obj_t* _rank_name[RANK_PAGE_N][RANK_CNT]  {};
    lv_obj_t* _rank_price[RANK_PAGE_N][RANK_CNT] {};
    lv_obj_t* _rank_chg[RANK_PAGE_N][RANK_CNT]   {};
    lv_obj_t* _rank_amt[RANK_PAGE_N][RANK_CNT]   {};
    void _buildRankPage(int k);
    void _fetchRankAsync(int k);
    void _rankFetchWorker(int k);
    void _applyRank(int k);
    void _openRankChart(int k, int i);

    // ── 底部信息跑马灯 (oneapp finTickerRender 同款: 17 指数 + 新股申购 合幕,
    //    涨红跌绿分段着色, 双份内容 translate 无缝循环恒速). LVGL9 label 无
    //    文本 recolor → 逐段独立彩色 label 排进轨道, lv_anim 平移轨道.
    lv_obj_t*  _ticker_cont  {nullptr};   // 底部条 (1280xTICKER_H, 裁剪+背景)
    lv_obj_t*  _ticker_track {nullptr};   // 平移轨道 (两份内容首尾相接)
    std::string _ticker_ipo;              // 「新股申购 …」段 (ipo_direct, 打开时拉)
    std::string _ticker_sig;              // 上次构建的内容签名 (不变不重排, 防跳变)
    std::atomic<bool> _ipo_ready{false};
    void _buildTicker();                  // _buildUi 末尾建底部条 (空, 有数据才显)
    void _rebuildTicker();                // UI 线程: 按 _index_quotes+_ticker_ipo 重排
    void _fetchIpoAsync();

    // ── 大宗商品·加密货币页: 23 项 5 分组 (oneapp CMD_GROUPS 同款, 2026-12-15 对齐):
    //    贵金属 6 / 基本金属 7 / 能源 3 / 农产品 5 / 加密货币 2 (gate.io 直连).
    //    hf_ 字段布局 (探针实锤): [0]价 [1]涨跌% [4]高 [5]低 [7]昨结 [8]开;
    //    涨跌额用昨结精确算. 旧版美元/人民币 (whUSDCNY) 不在 oneapp 表内, 随之移除.
    struct CommodDef { const char* name; const char* unit; const char* tencent; int dec; };
    static constexpr CommodDef kCommods[23] = {
        // 贵金属 [0..5]
        {"伦敦金",     "美元/盎司",     "hf_XAU", 2},
        {"伦敦银",     "美元/盎司",     "hf_XAG", 2},
        {"纽约黄金",   "美元/盎司",     "hf_GC",  2},
        {"纽约白银",   "美元/盎司",     "hf_SI",  2},
        {"纽约铂金",   "美元/盎司",     "hf_XPT", 2},
        {"纽约钯金",   "美元/盎司",     "hf_XPD", 2},
        // 基本金属 [6..12]
        {"伦铜",       "美元/吨",       "hf_CAD", 2},
        {"伦铝",       "美元/吨",       "hf_AHD", 2},
        {"伦锌",       "美元/吨",       "hf_ZSD", 2},
        {"伦铅",       "美元/吨",       "hf_PBD", 2},
        {"伦镍",       "美元/吨",       "hf_NID", 2},
        {"伦锡",       "美元/吨",       "hf_SND", 2},
        {"美铜",       "美分/磅",       "hf_HG",  2},
        // 能源 [13..15]
        {"纽约原油",   "美元/桶",       "hf_CL",  2},
        {"布伦特原油", "美元/桶",       "hf_OIL", 2},
        {"美国天然气", "美元/英热",     "hf_NG",  2},
        // 农产品 [16..20]
        {"美国玉米",   "美分/蒲式耳",   "hf_C",   2},
        {"美国小麦",   "美分/蒲式耳",   "hf_W",   2},
        {"美国大豆",   "美分/蒲式耳",   "hf_S",   2},
        {"美黄豆油",   "美分/磅",       "hf_BO",  2},
        {"美黄豆粉",   "美元/短吨",     "hf_SM",  2},
        // 加密货币 [21..22] → gate.io 直连 (tencent=nullptr)
        {"比特币",     "USDT",          nullptr,  1},
        {"以太坊",     "USDT",          nullptr,  2},
    };
    static constexpr int CMD_N = 23;   // 21 外盘/农产品 + 比特币 + 以太坊
    struct CommodQuote {
        bool ok = false;
        std::string value;      // 已按 dec 精度格式化的价格串
        float chg{0}, chg_pct{0};   // 涨跌额 (昨结精确算) / 涨跌幅 %
    };
    CommodQuote _commod_quotes[23] = {};   // guarded by _commod_mu
    std::mutex _commod_mu;
    std::atomic<bool> _commod_ready{false};
    std::atomic<bool> _commod_in_flight{false};
    uint32_t   _last_commod_ms = 0;
    lv_obj_t*  _commod_page   {nullptr};   // 商品页容器
    lv_obj_t*  _commod_scroll {nullptr};   // 纵向滚动 (23 卡 5 分组)
    lv_obj_t*  _commod_cards[23] {nullptr};
    lv_obj_t*  _commod_name[23]  {nullptr};
    lv_obj_t*  _commod_unit[23]  {nullptr};
    lv_obj_t*  _commod_price[23] {nullptr};
    lv_obj_t*  _commod_chg[23]   {nullptr};
    void _buildCommodPage();
    void _fetchCommodAsync();
    void _commodFetchWorker();
    void _applyCommods();

    // 卡片网格 (2027-01-02 起全 app 统一): 自选/指数/商品/榜单全用 3 行 4 列
    // (2026-12-15 用户指定 3 行紧凑卡; 2027-01-02 指定指数/商品/榜单对齐自选).
    // 视口 = 720-56(顶栏)-60(跑马灯) = 604, 首行 y28 + 3×(168+24) = 604
    // → 一屏恰好 3 整行, 第 4 行完整藏在视口外 (不出现截半行, 下拉查看更多).
    static constexpr int GRID_COLS   = 4;
    static constexpr int MAX_CARDS   = 40;
    static constexpr int CARD_W      = 294;
    static constexpr int CARD_H      = 168;
    static constexpr int GRID_X0     = 28;   // (1280-4*294-3*24)/2
    static constexpr int GRID_GAP    = 24;

    // ── Color palette (must match app_home / app_ha) ──────────────────
    // 配色: 实时读全局主题 (utils/theme/theme.h), 函数形式便于调用点零快照
    static uint32_t C_BG()       { return theme::cur().page; }
    static uint32_t C_HEADER()   { return theme::cur().card[1]; }
    static uint32_t C_TEXT()     { return theme::cur().text_hi; }
    static uint32_t C_DIM()      { return theme::cur().text_dim; }
    // 中国 A 股惯例: 涨=红, 跌=绿 (与西方相反). LCD 表格用.
    static uint32_t C_UP()       { return theme::cur().danger; }  // 涨 → 红
    static uint32_t C_DOWN()     { return theme::cur().ok; }      // 跌 → 绿
    static uint32_t C_FLAT()     { return theme::cur().text_dim; }  // 平 → 灰

    // ── State ──────────────────────────────────────────────────────────
    std::function<void()> _close_cb;
    std::function<void(bool)> _block;   // 屏保前台独占 (installer 注入 → AppIdleScreen)
    std::vector<StockItem> _items;      // 自选股视图 (watch × quotes 合并)
    std::mutex             _items_mu;
    // 本地自选股 (NVS) + 腾讯行情缓存. 2026-11-15 去 OrangePi:
    // 列表由设备自己维护 (oneapp 同款), 行情腾讯直连, 比特币 gate.io 直连.
    std::vector<WatchItem> _watch;      // guarded by _watch_mu
    std::mutex             _watch_mu;
    std::unordered_map<std::string, Quote> _quotes;   // key = qt 代码
    std::mutex             _quotes_mu;
    std::atomic<bool>      _quotes_ready {false};     // worker 完成 → onRunning 消费
    std::atomic<bool>      _name_ready   {false};     // 异步补名字完成 → onRunning 消费
    // 东财妙想自选股同步 (oneapp fetchers.em_watchlist_fetch 移植; oneapp 已退役
    // 妙想云同步, Tab5 保留 —— 东财 App 侧镜像用户自选是设备独有的用户需求)
    std::atomic<bool>      _em_in_flight {false};
    std::atomic<bool>      _em_ready     {false};     // 全量同步完成 → onRunning
    std::atomic<bool>      _em_add_ready {false};     // 单只追加同步完成 → onRunning
    std::mutex             _em_mu;
    bool                   _em_ok        {false};
    int                    _em_count     {0};
    std::string            _em_msg;
    bool                   _em_add_ok    {false};
    std::string            _em_add_code;
    std::string            _em_add_msg;
    int64_t                _last_fetch_ms {0};
    // app 是否在前台. 退出时先置 false, 防止在途的 fetch worker 完成后碰已拆 UI.
    std::atomic<bool>      _app_open {false};
    // 同一时间只允许一个 HTTP 请求，避免刷新边界上重复创建 worker。
    std::atomic<bool>      _fetch_in_flight {false};
    std::atomic<bool>      _fetch_pending   {false};  // 在飞期间的新请求 → 完成后补一轮
    static constexpr int   FETCH_INTERVAL_MS = 5 * 1000;    // 自选 5s (2026-10-27 用户指定, 仅交易时段)
    static constexpr int   INDEX_INTERVAL_MS = 15 * 1000;   // 指数 15s (oneapp idxTimer 同款)
    static constexpr int   CMD_INTERVAL_MS   = 30 * 1000;   // 商品/加密 30s (oneapp cmdTimer 同款)
    static constexpr int   FETCH_TIMEOUT_MS  = 5 * 1000;

    // 自选卡删除确认态 (oneapp finDelTimer 同款): 长按 600ms 进入, 卡片红描边,
    // 再点同一张卡确认删除, 点其它卡/刷新取消. _del_suppress 吃掉长按抬起时的 CLICKED.
    lv_obj_t* _del_pending_card {nullptr};
    int       _del_pending_idx  {-1};    // _items 原始下标
    bool      _del_suppress     {false};

    // ── LVGL handles ───────────────────────────────────────────────────
    lv_obj_t* _scr         {nullptr};
    std::vector<lv_obj_t*> _cards;      // 卡位随持仓数动态创建
    std::vector<lv_obj_t*> _card_name;
    std::vector<lv_obj_t*> _card_price;
    std::vector<lv_obj_t*> _card_chg;   // 「+x.xx  +y.yy%」合并一行 (oneapp fchg)
    lv_obj_t* _stocks_scroll {nullptr};  // 纵向滚动容器 (承载卡片网格)
    lv_obj_t* _add_tile      {nullptr};  // 「+ 添加自选股」卡位 (排在所有股票之后)
    lv_obj_t* _em_tile       {nullptr};  // 「同步东财自选股」卡位 (第二格 action)
    lv_obj_t* _empty_label   {nullptr};  // 自选股为空时的提示
    lv_obj_t* _toast_lbl     {nullptr};  // 同步结果/提示 toast (自动消失)
    lv_timer_t* _toast_timer {nullptr};
    int         _n_cards     = 0;        // 当前实际卡位数
    lv_obj_t* _detail_modal{nullptr};

    // 通用代码输入弹窗 (添加自选股 / 东财 API-KEY 共用)
    InputMode _input_mode {InputMode::AddStock};
    lv_obj_t* _add_modal {nullptr};
    lv_obj_t* _add_ta    {nullptr};
    lv_obj_t* _add_kb    {nullptr};
    lv_obj_t* _add_hint  {nullptr};
    bool      _add_closing {false};   // 已排 lv_async_call 关闭, 防重入

    // ── 走势图 (oneapp 8 周期同款, 2026-12-15): 视图 0=分时, 1..7=5分/15分/
    //    30分/60分/日K/周K/月K. 打开默认日K (oneapp ENTER 语义), 分时+日K 首屏
    //    一起拉, 其余周期点页签才懒加载 (分钟K 走裸域 ifzq.gtimg.cn —— web. 前缀
    //    301→空响应, oneapp /gw/ext/mk 同坑).
    struct KBar {
        std::string d;             // 分钟 '202612151430' / 日周 '2026-12-15' / 月 '2026-12'
        float o{0}, c{0}, h{0}, l{0}, v{0};
    };
    static constexpr int CHART_V_N = 8;      // 视图总数 (含分时)
    static constexpr int CHART_KL_N = 7;     // K 线视图数 (kl[view-1])
    struct ChartData {
        bool ok = false;
        std::vector<float> minute_prices;    // 分时: 全天分钟价
        bool  has_prev{false};
        float prev_close{0};                 // qt[4] 昨收 (分时基准线/涨跌色)
        std::vector<KBar> kl[CHART_KL_N];    // [0..3]=m5/m15/m30/m60 [4]=day [5]=week [6]=month
        std::string metrics;                 // 指标跑马灯 (成交额/换手/量比/PE)
    };
    ChartData      _chart;                   // guarded by _chart_mu
    std::mutex     _chart_mu;
    std::atomic<bool> _chart_in_flight{false};
    // K线 JSON 统一解析 (oneapp parseKlineAny 同款): 行=[dt,open,close,high,low,vol,...]
    // (close 在高低前=腾讯惯例); keys 按 data[code] 下优先级取第一个非空数组
    // (qfqday/day、qfqweek/week、m5…)。worker 线程调用, 无 LVGL。
    static std::vector<KBar> _parseKlineJson(const std::string& body,
                                             const std::string& code,
                                             const char* const* keys, int n_keys);
    int            _chart_view   = 5;        // 当前视图 (默认日K, oneapp 同款)
    lv_obj_t*      _chart_canvas  {nullptr};  // 1280x616 ARGB8888
    lv_obj_t*      _chart_tab_btn[CHART_V_N]{};
    lv_obj_t*      _chart_ma_leg[3]{nullptr, nullptr, nullptr};  // MA5/10/20 图例 (K线视图)
    lv_obj_t*      _chart_xticks[4]{nullptr, nullptr, nullptr, nullptr};  // 底部时间轴
    lv_obj_t*      _chart_lastprice {nullptr};  // 右轴最新价色块 (K线视图, oneapp 同款)
    lv_obj_t*      _chart_status  {nullptr};
    lv_obj_t*      _chart_marquee {nullptr};  // 指标跑马灯 (标题栏循环滚动)
    lv_obj_t*      _chart_hilo    {nullptr};  // K线窗口内最高/最低价 (右上角)
    // ── 十字线 (oneapp 2026-12-20 同款): 点按钉住/再点取消, 按住拖动跟手,
    //    未钉松手即隐; 仅 K 线视图 (分时无, oneapp crossMove 同限制)
    lv_obj_t*      _chart_cross_price {nullptr};  // 右缘价格色块签 (撞最新价签时最新价让位)
    lv_obj_t*      _chart_cross_info  {nullptr};  // 选中蜡烛详情行 (借用指标跑马灯槽位, 超长点点点)
    int            _chart_cross_i   = -1;         // 选中根 (全量序); -1 = 无
    bool           _chart_cross_pin = false;      // true=已钉住 (点按), false=跟手中
    float          _chart_cross_p   = 0;          // 横线所在价
    // 最近一次 K 线绘制落盘的几何 (触摸命中换算直接用这份, 与绘制同源不漂移;
    // oneapp kGeom 注记: 绘制与指针命中各算一份迟早口径漂移)
    struct ChartGeom {
        bool  valid = false;
        int   start = 0, win = 0, kl_idx = 4;
        float hi = 0, lo = 0;
        int   L = 8, R = 0, T = 8, PB = 0, VT = 0, VB = 0, step = 10;
    };
    ChartGeom      _cg;
    lv_point_t     _cross_press{-1, -1};          // 本轮按压起点 (点击 vs 拖动判别)
    bool           _cross_moved = false;
    int64_t        _cross_last_draw_ms = 0;       // PRESSING 全幅重绘节流 (~16fps)
    // ── 双指捏合缩放 (2026-12-20 用户指定, 撤实体 +/− 按钮): HAL lvgl_read_cb
    //    每轮刷多点快照 g_touch_mt_*, 弹窗期间 30ms 定时器轮询, 两指距离比 →
    //    可视窗口根数 (张开=放大根少, 合拢=缩小根多, oneapp kz 同语义)
    bool           _pinch_active = false;         // 两指在屏中
    bool           _pinch_seen   = false;         // 本轮按压期间发生过捏合 (压十字线 RELEASED 误钉)
    float          _pinch_start_dist = 0;         // 捏合起始两指距离
    int            _pinch_start_win  = 0;         // 起始窗口根数
    float          _pinch_dist_ema   = 0;         // 距离 EMA 平滑 (GT911 抖动)
    int64_t        _pinch_last_draw_ms = 0;       // 全幅重绘节流
    lv_timer_t*    _pinch_timer{nullptr};
    int            _kline_win     = 0;        // K线可视窗口根数 (缩放; 0=全量)
    void*          _chart_pixels  {nullptr};  // canvas 像素堆缓冲 (chart 绘制专用)
    std::atomic<bool> _chart_ready{false}; // worker 完成 → onRunning 消费
    std::string    _chart_code;             // 当前弹窗的股票代码
    std::string    _chart_watch_code;       // 非空 = 从自选股打开, 弹窗内可删除

    lv_timer_t* _poll_timer{nullptr};

    // Swipe-up-to-exit gesture, registered on the (persistent, global) pointer
    // indev instead of a back button. Guards against a stale callback firing
    // after teardown with an alive flag rather than relying on
    // lv_indev_remove_event_cb_with_user_data actually winning the race —
    // see app_ha/view/view.cpp for the crash this pattern was hardened against.
    std::shared_ptr<bool> _alive = std::make_shared<bool>(true);
    lv_indev_t* _gesture_indev{nullptr};
    void*       _gesture_ctx{nullptr};  // opaque SwipeCtx*, defined in app_stocks.cpp
    lv_point_t  _touch_start{0, 0};     // PRESSED 起点, 区分翻页/点击/上拨退出

    // ── Methods ─────────────────────────────────────────────────────────
    // 退出唯一出口 (← 返回按钮). 注意: 灯阵/LoRa 同款坑 —— 从工具页 openApp
    // 进来, 返回也走 openApp(工具页), mooncake 不会关闭当前 app, 所以 onClose
    // 不一定触发. 因此收尾必须在这里做.
    void _requestClose();
    void _requestExitOnce();   // 上拨退出去重 (GESTURE/RELEASED 双轨 500ms 窗口)
    void _teardownHardware();  // 关门置 _app_open=false (在途 worker 收尾闸, 幂等)
    void _buildUi();
    void _destroyUi();
    void _installSwipeGesture();
    void _removeSwipeGesture();
    void _showDetail(int row);
    void _closeDetail();
    void _applyCharts();   // worker 完成 → UI 线程绘制 (onRunning 检查 _chart_ready)
    void _drawChartCanvas(const ChartData& c);  // 无锁绘制 (UI 线程已持 LVGL 锁)
    void _onChartCanvasEvent(lv_event_t* e);    // 画布触摸 → 十字线跟手/钉住/取消
    void _chartCrossDraw(void* pix, const std::vector<KBar>& bars, int kl_idx,
                         int start, int win, float hi, float lo,
                         int L, int R, int T, int PB, int VT, int VB, int step);
    void _chartCrossClear();                    // 收十字线 + 还原跑马灯/时间刻度 (不重绘)
    void _pinchPollTick();                      // 双指捏合 → K线窗口根数 (lv_timer 30ms)
    void _onChartTab(int view, lv_obj_t* btn);  // 8 周期切换 (缺数据懒加载)
    void _chartFetchWorker(std::string ifzq_code, std::shared_ptr<bool> alive);
    void _chartViewWorker(int view, std::string ifzq_code, std::shared_ptr<bool> alive);
    void _trySpawnChartWorker(const std::string& ifzq_code);  // 已在飞则跳过; 派生失败还旗标
    void _trySpawnViewWorker(int view, const std::string& ifzq_code);
    void _openChart(const std::string& title, const std::string& ifzq_code,
                    const std::string& watch_code = "");  // 全屏走势图
    void _openIndexChart(int i);                // 指数卡片 → 走势图 (点按)
    // ── 自选股 (本地列表 + 腾讯直连, 2026-11-15 去 OrangePi) ──
    void _loadWatch();                 // NVS → _watch (缺省种入当前 14 只)
    void _saveWatch();                 // _watch → NVS (JSON) + noteserver KV 推送
    // ── 自选股 noteserver KV 同步 (2027-01-02): oneapp 自选存云端
    //    /v1/kv/watch (ECS oneapp.apisz.top, 想法/日程同账号同 token), 四端
    //    互通. 值格式与 oneapp finWatch 完全一致 {items:[{code,name}]};
    //    本地每次变更后 PUT (内容签名去重防回声); onOpen 拉 (云端优先覆盖
    //    本地 = oneapp 定版; 云端没存过且本地非空 = 首推). 未登录想法云
    //    (NVS notes_token 空) 静默跳过. 与东财妙想同步互相独立.
    static constexpr const char* kNaBase = "https://oneapp.apisz.top";
    static constexpr int KV_PULL_INTERVAL_MS = 2 * 60 * 1000;   // 前台周期拉 (oneapp 2min 同款)
    std::atomic<bool> _kv_push_in_flight{false};
    std::atomic<bool> _kv_pull_in_flight{false};
    std::atomic<bool> _kv_watch_ready{false};   // 拉到云端列表 → onRunning 采纳
    std::vector<WatchItem> _kv_watch_cloud;     // staged (guarded by _kv_mu)
    bool        _kv_watch_ok {false};           // staged 有效
    int64_t     _kv_watch_updated {0};          // staged 云端 updated (epoch 秒)
    int64_t     _kv_seen_updated {0};           // 水位: 云端 updated 没越过它就不采纳 (oneapp kvSeen 同款)
    uint32_t    _last_kv_pull_ms {0};
    std::string _kv_last_sig;                   // 上次 PUT 内容签名 (回声/重复推拦截)
    std::mutex  _kv_mu;
    std::string _watchJsonOf(const std::vector<WatchItem>& v) const;
    void _kvPushWatchAsync();                   // 本地变更后调 (UI 线程)
    void _kvPullWatchAsync();                   // onOpen 调
    void _kvWatchWorker(bool pull);             // pull=false = 推本地
    void _applyKvWatch();                       // onRunning: 云端优先采纳
    void _rebuildItemsFromWatch();     // _watch × _quotes → _items (无 LVGL, worker 可调)
    void _fetchStocksAsync();          // 腾讯 qt 批量拉自选股行情
    void _watchFetchWorker(const std::vector<std::string>& codes);
    void _fetchWatchNameAsync(const std::string& code);  // ifzq 拉 UTF-8 名字 (添加后)
    void _openInputModal(InputMode mode);  // 通用代码输入弹窗 (添加自选/东财KEY)
    void _closeAddModal();             // 延迟关闭 (事件回调里不能删祖先)
    void _finishCloseAddModal();       // lv_async_call 落地: 真正删除弹窗
    void _submitInput();               // 按 _input_mode 分派: 添加自选 / 存KEY并同步
    void _deleteWatchItem(const std::string& code);
    // 东财妙想自选股同步 (oneapp em_watchlist_fetch 移植)
    void _fetchEmWatchAsync(const std::string& key);
    void _emFetchWorker(const std::string& key);
    void _applyEmResult();             // worker 完成 → onRunning (toast + 拉行情)
    void _pushEmAddAsync(const std::string& code);   // 添加自选后推送到东财
    void _emAddWorker(const std::string& code);      // manage 接口 (NL query)
    void _applyEmAddResult();          // 单只追加结果 → onRunning
    void _toast(const std::string& text, uint32_t color);   // 3.5s 自动消失
    void _refreshUiFromItems();
    void _ensureCards(int n);   // 按需创建卡位到滚动容器
    void _clearDelPending();    // 退出删除确认态 (刷新/切卡时)
    // 涨绿 / 跌红 / 平灰 — UI 详情卡用, 两平台都要.
    uint32_t _chgColor(float chg);
};
