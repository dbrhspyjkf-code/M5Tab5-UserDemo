#pragma once
#include "../utils/theme/theme.h"
#include <mooncake.h>
#include <lvgl.h>
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

/**
 * 日程 — 移植 ZERO oneapp 日程卡 (提醒/行程, noteserver /v1/sched 系列),
 * 与 ZERO / Mac / iPhone 共用同一账号空间 (想法云 notes_token 鉴权)。
 *
 * 数据语义与 oneapp 逐条对齐 (dash.py 2026-11-25 版):
 *   - 条目: remind {id,text,due,src} / trip {id,text,due,tend,loc,src};
 *     src=="app" = 本端自建, 其余为来源条目 (Mac/iPhone 快照)。
 *   - 完成: 仅提醒 (行程没有完成态); 自建=云端翻 done, 来源=云端隐藏。
 *   - 删除: 自建=终态删除; 来源=云端隐藏。
 *   - 编辑: 自建就地改; 来源条目 fork (新 id 另存, 云端隐藏原件)。
 *   - 本地优先: 改动先入待同步队列 (NVS sched_ops 持久, 断电不丢) 立即生效,
 *     在线后单 worker 按序上云 (一轮=先发后拉, 失败 15s 退避,
 *     400/404/409 出队丢弃, 0/401/403/429/5xx 保留重试)。
 *
 * 入口: 工具页 (3,3) tile。UI 为触屏适配: 列表点行=编辑, 行内「完成」快捷钮,
 * 新建/编辑 = 全屏表单 (类型/内容(语音输入)/开始日期·时间/行程结束·地点)。
 */
class AppSchedule : public mooncake::AppAbility {
public:
    AppSchedule();
    ~AppSchedule() override;
    void setCloseCallback(std::function<void()> cb) { _close_cb = std::move(cb); }

    void onCreate() override {}
    void onOpen() override;
    void onRunning() override;
    void onClose() override;

    // ── 数据模型 (与 oneapp dash.py / noteserver 字段一一对应; public 供
    //    cpp 文件域 NVS 序列化 helpers 使用) ────────────────────────────────
    struct SchedItem {
        std::string kind;      // "remind" | "trip"
        std::string id;
        std::string text;
        std::string loc;
        std::string src;       // "app" = 本端自建, 其余=来源 (Mac/iPhone)
        long long due = 0;     // epoch 秒
        long long tend = 0;    // 行程结束 (提醒恒 0)
    };

    // 待同步操作 (oneapp sched_out.json 同构; s=入队序号, ow=归属账号)
    struct SchedOp {
        std::string op;        // "put" | "del" | "done"
        std::string id;
        std::string kind;
        std::string text;
        std::string loc;
        std::string fork_of;
        std::string ow;
        long long due = 0;
        long long tend = 0;
        int done = 0;
        long long s = 0;
    };

private:
    // ── Layout ────────────────────────────────────────────────────────────
    static constexpr int SCREEN_W = 1280;
    static constexpr int SCREEN_H = 720;
    static constexpr int HEADER_H = 80;
    static constexpr int KB_H     = 280;   // 软键盘高度 (压低让表单「地点」框露出)

    // ── 同步回执单项 (worker→UI, _mu 保护) ──
    struct SyncResItem {
        long long s = 0;       // 入队序号
        int st = 0;            // HTTP 状态 (0=断网)
        bool keep = false;     // true=没发成, 留队列重试
    };

    // 表单状态 (oneapp sched_form 同构)
    struct FormState {
        int mode = 0;          // 0=新建 1=编辑(自建) 2=fork(来源条目另存)
        bool trip = false;
        std::string id, fork_of, text, loc;
        long long due = 0, tend = 0;
    };

    // 手势 ctx (app_idea 同款: PRESSED 记起点+滚动位, 底缘上拨退出)
    struct SwipeCtx {
        AppSchedule* app;
        std::weak_ptr<bool> alive;
        int press_x = 0, press_y = 0;
        int scroll_at_press = 0;
    };

    // 行点击回调 payload (LV_EVENT_DELETE 自释放, app_idea DelReq 同款)
    struct RowReq {
        AppSchedule* app;
        SchedItem item;
    };

    // ── 待同步队列 (file-static: 设备级状态, NVS 持久跨会话) ────────────────
    static std::mutex g_ops_mu;
    static std::vector<SchedOp> g_ops;
    static long long g_seq;
    static bool g_loaded;
    static void opsLoad();
    static void opsSave();
    static std::vector<SchedOp> opsOwned();     // 归属当前账号 (+未登录建的)
    static bool opsFull();
    static bool opsEnqueue(SchedOp op);         // 同 id 只留最新; false=队满

    // ── 状态 ──
    std::function<void()> _close_cb;
    std::shared_ptr<bool> _alive = std::make_shared<bool>(true);

    lv_obj_t* _scr          = nullptr;
    lv_obj_t* _status_lbl   = nullptr;   // 顶栏: 未登录/待同步 N/同步中/@user
    lv_obj_t* _list_scroll  = nullptr;
    lv_obj_t* _modal        = nullptr;
    lv_obj_t* _modal_card   = nullptr;
    lv_obj_t* _kb           = nullptr;
    lv_obj_t* _hint_lbl     = nullptr;   // 表单提示行 (校验/fork 说明)

    // 表单控件 (modal 内; trip 专属行按类型显隐)
    lv_obj_t* _fm_row_end   = nullptr;   // 结束日期+时间行 (trip 才显示)
    lv_obj_t* _fm_row_loc   = nullptr;   // 地点行 (trip 才显示)
    lv_obj_t* _fm_row_btns  = nullptr;   // 底部按钮行 (位置随类型行数调)
    lv_obj_t* _fm_ta_text   = nullptr;
    lv_obj_t* _fm_ta_loc    = nullptr;
    lv_obj_t* _fm_kind_r    = nullptr;   // 提醒 chip
    lv_obj_t* _fm_kind_t    = nullptr;   // 行程 chip
    lv_obj_t* _fm_sd_lbl    = nullptr;   // 开始日期/时间值
    lv_obj_t* _fm_st_lbl    = nullptr;
    lv_obj_t* _fm_ed_lbl    = nullptr;   // 结束日期/时间值
    lv_obj_t* _fm_et_lbl    = nullptr;
    lv_obj_t* _fm_del_btn   = nullptr;
    lv_obj_t* _fm_title     = nullptr;

    FormState _fm;

    std::vector<SchedItem> _cloud;             // 云端缓存 (worker 写, _mu 保护)
    std::vector<SyncResItem> _sync_res;        // 同步回执 (worker 写, _mu 保护)
    bool _sync_auth = false;                   // 回执里有 401 (worker 写)
    bool _sync_pull_ran = false;               // 本轮发完了没断网 (才会拉列表)
    bool _sync_pull_ok = false;                // 列表拉取成功
    std::mutex _mu;
    std::atomic<bool> _list_ready{false};
    std::atomic<bool> _sync_busy{false};
    std::atomic<bool> _sync_done{false};
    uint32_t _backoff_ms = 0;                  // 上轮没发成 → 15s 退避 (UI 线程)
    uint32_t _sync_poll_ms = 0;                // 待传轮询节流
    uint32_t _status_poll_ms = 0;              // 状态行刷新节流 (1s)
    uint32_t _status_reset_ms = 0;             // 临时提示自动消失
    std::atomic<int> _toast{-1};               // 固定文案编号, onRunning 消费
    std::atomic<int> _toast_n{-1};             // toast 附带计数值 (N 条)
    std::string _status_cache;                 // 顶栏状态去重

    // 手势
    lv_indev_t* _gesture_indev = nullptr;
    void* _gesture_ctx = nullptr;

    // ── UI / 数据 ──
    void _buildUi();
    void _teardown();
    std::vector<SchedItem> _mergedItems();     // 云端缓存 + 待传操作叠加
    void _renderList();
    void _syncRound(bool pull);                // 发起一轮 (UI 线程); pull=结尾拉列表
    void _applySyncResult();                   // onRunning: 消费回执
    void _refreshStatus();
    void _setStatus(const char* txt, uint32_t color);
    void _showToast(int code);
    void _completeItem(const SchedItem& it);
    void _formOpen(const SchedItem* it);       // nullptr=新建
    void _formApplyKind();
    void _formRefreshVals();
    void _formStep(bool date, bool start, int dir);
    void _formSave();
    void _formDelete();
    void _formClose();
    void _showKeyboard(lv_obj_t* ta);
    void _hideKeyboard();
    void _installSwipeGesture();
    void _removeSwipeGesture();
    void _requestClose() { if (_close_cb) _close_cb(); }
};
