#pragma once
#include "../utils/theme/theme.h"
#include <mooncake.h>
#include <lvgl.h>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

/**
 * ZCode 看板 — 一眼看 Mac 上 ZCode 正在执行的任务 (2026-12-26)。
 *
 * ZCode 桌面端没有对外开放的任务状态 API (本地 HTTP 口是 Electron 内部通信),
 * 数据来自 Mac 常驻的只读导出服务 zcode_board_exporter.py
 * (platforms/tab5/tools, launchd com.leenzhou.zcode-board, :8797) — 它聚合
 * ZCode 本地会话库后给出:
 *   running[]  正在执行 (有在跑的模型请求 / 工具调用)
 *   waiting[]  本轮未收尾但没有在跑的调用 (等待确认 / 输入)
 *   idle[]     开着但空闲的会话
 *   recent[]   最近 7 天结束过的任务
 * Tab5 直连 Mac (不经 OrangePi): Mac 不醒就没有任务, 不需要常在线中转。
 * 地址/令牌: NVS zcode_url / zcode_tok 优先, 回退 secrets.h 编译期默认。
 *
 * 页面: 顶栏 (标题/连接状态/刷新/返回) + 纵向列表 = 执行中卡片 (标题/项目·模型·
 * 模式/本轮用时/当前动作·已持续/清单进度) + 等待确认卡片 + 最近结束 + 空闲会话;
 * 点卡片弹完整清单。前台期间抑制屏保 (盯任务时不被时钟盖住)。
 * 轮询: 有任务在跑 3s, 否则 10s; 失败 15s 退避。用时靠本地 tick 续秒, 不依赖
 * 设备与 Mac 对钟。生命周期照 app_schedule (stocks 模式): _requestClose 只发
 * 回调, onRunning 失焦自检拆屏, onClose 兜底。
 */
class AppZcode : public mooncake::AppAbility {
public:
    AppZcode();
    ~AppZcode() override;
    void setCloseCallback(std::function<void()> cb) { _close_cb = std::move(cb); }
    // 前台独占 (抑制屏保): onOpen 真, 拆屏假 (app_gallery/app_stocks 同款)
    void setBlocker(std::function<void(bool)> cb) { _block = std::move(cb); }

    void onCreate() override {}
    void onOpen() override;
    void onRunning() override;
    void onClose() override;

private:
    static constexpr int SCREEN_W = 1280;
    static constexpr int SCREEN_H = 720;
    static constexpr int HEADER_H = 80;

    // 导出服务 JSON 的一条任务 (时间戳 = Mac 时钟 epoch 毫秒)
    struct Entry {
        std::string id, title, project, model, mode;
        std::string act;            // "" | "model" | "tool"
        std::string act_name;       // 工具名 (多个并行用 + 连接)
        int act_n = 0;              // 并行工具调用数
        int kids = 0;               // 在跑的子代理数
        int64_t turn_start = 0;     // 本轮起点
        int64_t act_since = 0;      // 当前动作 / 最近活动时刻
        int todo_done = 0, todo_total = 0;
        std::string todo_now;       // 首条 in_progress 清单项
        std::vector<std::pair<std::string, std::string>> todos;   // {status, text}
    };
    struct Recent {
        std::string title, project, outcome, ended_hm, model;
        int turns = 0, busy_s = 0;
    };
    struct Board {
        int64_t now = 0;
        std::vector<Entry> running, waiting, idle;
        std::vector<Recent> recent;
    };

    // 手势 ctx (app_schedule/app_gallery 同款: PRESSED 记起点+滚动位, 底缘上拨退出)
    struct SwipeCtx {
        AppZcode* app;
        std::weak_ptr<bool> alive;
        int press_x = 0, press_y = 0;
        int scroll_at_press = 0;
        bool modal_at_press = false;
    };

    // 续秒 label (随 _list 重建而清): t0 = Mac 时钟 epoch 毫秒
    //   kind 0 = 本轮用时 (t0=turn_start)   1 = 工具动作 (name/n, t0=act_since)
    //        2 = 思考中 (t0=act_since)      3 = 等待确认·已静默 (t0=最近活动)
    struct TickLbl {
        lv_obj_t* lbl = nullptr;
        int kind = 0;
        int64_t t0 = 0;
        std::string name;
        int n = 0;
    };

    // 卡片点击回调 payload (LV_EVENT_DELETE 自释放, app_schedule RowReq 同款)
    struct CardReq {
        AppZcode* app;
        Entry e;
    };

    std::function<void()> _close_cb;
    std::function<void(bool)> _block;
    std::shared_ptr<bool> _alive = std::make_shared<bool>(true);

    lv_obj_t* _scr        = nullptr;
    lv_obj_t* _status_lbl = nullptr;
    lv_obj_t* _list       = nullptr;   // 纵向滚动容器
    lv_obj_t* _modal      = nullptr;   // 清单弹窗 (挂 _scr)
    lv_timer_t* _tick     = nullptr;   // 1s 续秒
    std::vector<TickLbl> _ticks;

    std::string _url, _token, _host;
    std::mutex _mu;
    Board _board;                      // 最近一份 (worker 写, _mu 保护)
    std::atomic<bool> _data_ready{false};
    std::atomic<bool> _got_data{false};
    std::atomic<bool> _in_flight{false};
    std::atomic<int> _http_status{0};  // 最近一次 HTTP 状态 (0 = 连不上)
    bool _loaded = false;              // 拿到过一份数据 (UI 线程)
    int64_t _board_now = 0;            // _board.now (Mac 时钟)
    uint32_t _board_tick = 0;          // _board 到达时的 millis
    uint32_t _next_poll_ms = 0;
    uint32_t _last_exit_ms = 0;        // 手势双轨 500ms 去重
    std::string _sig;                  // 上次渲染签名 (不变不重建)
    std::string _status_cache;
    static constexpr int POLL_RUN_MS = 3000, POLL_IDLE_MS = 10000, POLL_FAIL_MS = 15000;

    lv_indev_t* _gesture_indev = nullptr;
    lv_event_cb_t _gesture_cb = nullptr;   // 摘钩要用真实回调 (传 nullptr 摘不掉)
    SwipeCtx* _gesture_ctx = nullptr;

    void _buildUi();
    void _teardown();
    void _poll();
    void _applyData();
    void _render();
    int _mkRunCard(const Entry& e, bool waiting, int y, int w);
    void _mkRecentRow(const Recent& r, int y, int w);
    void _openDetail(const Entry& e);
    void _closeModal();
    void _refreshStatus();
    void _tickNow();
    void _installSwipeGesture();
    void _removeSwipeGesture();
    static void _swipe_cb(lv_event_t* e);   // indev 级手势回调 (具名才能摘钩)
    void _requestClose() { if (_close_cb) _close_cb(); }
};
