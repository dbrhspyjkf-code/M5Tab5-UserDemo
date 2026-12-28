#pragma once
/*
 * app_gallery — 图库 (2026-11-02; 2026-12-26 取消 96 张限制 + 全屏显示拍照时间与地点)。
 *
 * 浏览 OrangePi 共享相簿「壁纸」全部照片（与屏保同一照片源，hermes _gallery）:
 * GET :8766/gallery/list 拿全部清单（无条数上限，新加入的在前，每项含 id/w/h 与可选
 * 拍摄时间 t / 拍摄地点 loc）→ 4 列 296×166 缩略图虚拟化网格（固定 48 槽对象池 +
 * 48 槽 PSRAM 缓冲 ≈ 4.7MB 恒定，滚出窗口按距视口最远优先回收，worker 按当前可见
 * 窗口优先 + 上下 2 行预取按需下载，SDIO 友好且不限照片总数）→ 点卡片全屏查看
 * （/gallery/photo.rgb565，1280×720 contain 完整显示，5 槽缓存当前±2 + 翻页方向预取）。
 *
 * 取图格式 (2026-12-28): 设备端缩略图/全屏图都先走服务端同路径的 JPEG 端点
 * (/gallery/thumb.jpg、/gallery/photo.jpg, 体积约 RGB565 的 1/6、1/18) + TJpgD 软件解码,
 * 端点缺失/解码失败回落 .rgb565; 桌面/web 仍只用 RGB565。设备 WiFi 链路 (esp_hosted)
 * 时好时坏 (好的时候往返几毫秒, 傍晚坏时段 150~600ms 且可持续一小时以上), 一次请求光
 * 握手 + 应答就要等 2 个以上往返 → 缩略图由 THUMB_PARALLEL 个 worker 并发下载 (串行时
 * 坏时段一屏 16 张要一分钟)。
 *
 * 全屏页: 左上角半透明黑小牌显示拍摄时间 + 拍摄地点（对齐 oneapp，缺项不显）；
 * 右上角「返回」+「N / M」药丸；左右滑动 / 点左右边缘翻页（循环），点中间统一显隐
 * 左上小牌与右上按钮；关全屏自动把网格滚到当前查看的照片行。
 * 底缘上拨（indev 级，y>650 起手 + 前台守卫）: 全屏页 = 关全屏，网格页 = 回工具页。
 * 浏览期间前台独占不进屏保（setBlocker，播放器同款）。
 *
 * 线程模型同屏保: worker 只下载与发布（mutex + 会话代 _gen 丢弃过期结果），
 * 绝不碰 LVGL；UI 线程在 onRunning 消费。拆屏先删屏、再释放像素缓冲。
 */
#include <mooncake.h>
#include <lvgl.h>
#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

class AppGallery : public mooncake::AppAbility {
public:
    AppGallery();

    void setCloseCallback(std::function<void()> cb) { _close_cb = std::move(cb); }
    // 前台独占: 浏览期间不进屏保（installer 接 AppIdleScreen::setBlocked）
    void setBlocker(std::function<void(bool)> cb) { _block = std::move(cb); }

    void onCreate()  override {}
    void onOpen()    override;
    void onRunning() override;   // 失焦收尾 + 虚拟滚动同步 + 消费 worker 结果 + 调度下载 (UI 线程)
    void onClose()   override;

private:
    struct Item {
        std::string id;
        std::string t;     // 拍摄时间 "YYYY-MM-DD HH:MM" (可空)
        std::string loc;   // 拍摄地点 (可空)
        int w = 0, h = 0;
    };
    struct Slot {
        int idx = -1;
        void* buf = nullptr;
    };
    struct GridSlot {
        int idx = -1;            // 当前绑定的照片下标 (-1 = 空/隐藏)
        void* buf = nullptr;     // 已上屏的 296×166 RGB565 缓冲 (与 img 严格 1:1)
        lv_obj_t* card = nullptr;
        lv_obj_t* img   = nullptr;
    };

    void _buildUi();
    void _teardown();             // 删屏 + 释放全部像素缓冲 + 解除屏保阻断 (幂等)
    void _setStatus(const char* txt);
    std::string _base() const;

    // ── 数据与虚拟化网格 ──
    void _fetchList();            // worker: /gallery/list (防重入, 无条数上限)
    void _applyList();            // UI: 设滚动高度 + 绑定首屏窗口
    void _syncGridWindow();       // UI: 按当前 scroll_y 同步 48 槽卡片 + 更新可见窗口
    void _startThumbWorker();     // worker: 按当前可见窗口优先按需拉缩略图
    void _drainThumbs();          // UI: 就绪缩略图上屏 + 按需起 worker
    bool _hasPendingThumb(uint32_t now);   // 窗口内是否还有未拉且未在退避期的缩略图
    int  _slotOfGrid(int idx) const;
    void _fetchFull(int idx);     // worker: 拉一张全屏大图
    void _pumpFull();             // UI: 大图入槽 + 调度下一张 (当前→后→前)
    void _storeSlot(int idx, void* buf);
    int  _slotOf(int idx) const;

    // ── 全屏查看 ──
    void _openViewer(int idx);
    void _closeViewer();          // 幂等; 关闭后网格滚到当前查看的照片行
    void _showIndex(int idx);     // 有缓存立即显示, 否则「加载中」; 同步更新时间/地点
    void _updateViewerMeta(int idx);
    void _step(int delta);        // 翻页 (循环)
    void _toggleChrome();
    static void _viewer_cb(lv_event_t* e);

    // ── 手势 (底缘上拨, indev 级; ctx 类型在 cpp 匿名命名空间, 防跨编译单元同名错配) ──
    std::shared_ptr<bool> _alive = std::make_shared<bool>(true);
    lv_indev_t* _gesture_indev = nullptr;
    void*       _gesture_ctx   = nullptr;
    void _installSwipeGesture();
    void _removeSwipeGesture();
    // 工具页子 app: 只发回调不调 close() (close() 的 GoClose 会与 openApp(工具页) 同拍竞争)
    void _requestClose() { if (_close_cb) _close_cb(); }
    void _requestExitOnce();      // 500ms 去重
    uint32_t _last_exit_ms = 0;

    std::function<void()> _close_cb;
    std::function<void(bool)> _block;

    // ── UI 状态 (只在 UI 线程) ──
    lv_obj_t* _scr        = nullptr;
    lv_obj_t* _scroll     = nullptr;   // 缩略图网格滚动容器
    lv_obj_t* _sizer      = nullptr;   // 透明占位: 撑起全部照片行数高度 (不可点/不滚)
    lv_obj_t* _status_lbl = nullptr;   // 顶栏右侧「共 N 张」/ 加载状态
    std::vector<Item>     _items;
    std::vector<GridSlot> _grid;       // 固定 48 槽虚拟化网格 (PSRAM 恒定 ~4.7MB)
    int  _last_scroll_y = -1;          // 上次同步窗口时的 scroll_y (未变则跳过)
    bool _list_loaded   = false;
    uint32_t _list_retry_ms = 0;       // 0 = 下一帧就拉
    int _pending_view = -1;            // 清单到之前请求的全屏序号 (桌面调试钩子)

    lv_obj_t* _viewer         = nullptr;
    lv_obj_t* _viewer_img     = nullptr;
    lv_obj_t* _viewer_meta    = nullptr;   // 左上角拍摄时间 + 地点小牌 (对齐 oneapp)
    lv_obj_t* _viewer_time    = nullptr;   // 「2025-08-20 15:29」
    lv_obj_t* _viewer_loc     = nullptr;   // 「镇远古城 · 黔东南苗族侗族自治州 · 贵州省」
    lv_obj_t* _viewer_top_r   = nullptr;   // 右上角药丸行容器 ([返回] [N / M])
    lv_obj_t* _viewer_back    = nullptr;   // 「返回」
    lv_obj_t* _viewer_idx     = nullptr;   // 「3 / 102」
    lv_obj_t* _viewer_loading = nullptr;   // 「加载中...」/ 失败提示
    int  _view_idx = -1;
    bool _chrome   = true;
    bool _view_has_meta = false;
    uint32_t _last_flip_ms = 0;
    lv_point_t _press{0, 0};
    Slot _slots[5];                        // 全屏大图缓存 (当前±2)
    int  _last_dir = 1;                    // 上次翻页方向 (+1 前 / -1 后), 预取优先
    int  _full_fail_idx = -1;              // 上次失败序号 (退避后重试)
    uint32_t _full_retry_ms = 0;

    // ── worker → UI (_mu 保护; worker 绝不碰 LVGL) ──
    std::mutex _mu;
    std::atomic<uint32_t> _gen{0};         // 会话代: 拆屏时 ++, 在途结果据此丢弃
    std::atomic<int> _vis_lo{0}, _vis_hi{-1};   // 当前屏幕可见照片下标范围
    std::atomic<int> _win_lo{0}, _win_hi{-1};   // 含上下预取行的窗口范围
    std::vector<Item> _list_pending;
    bool _list_ok = false;
    std::atomic<bool> _list_ready{false};
    std::atomic<bool> _list_in_flight{false};
    // 缩略图加载状态 (_mu 保护): 0=未拉 / 1=已上屏 / 2=下载中或队列中
    std::vector<std::string> _thumb_ids;
    std::vector<uint8_t>  _thumb_state;
    std::vector<uint8_t>  _thumb_tries;
    std::vector<uint32_t> _thumb_retry_ms;
    std::deque<std::pair<int, void*>> _thumb_q;
    std::vector<int> _thumb_fail_q;
    std::atomic<int> _thumb_running{0};    // 在跑的缩略图 worker 数 (上限 THUMB_PARALLEL)
    std::deque<std::pair<int, void*>> _full_q;
    int _full_failed = -1;
    std::atomic<bool> _full_in_flight{false};
};
