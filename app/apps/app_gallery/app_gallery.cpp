#include "app_gallery.h"
#include "../utils/cbin_fonts.h"
#include "../utils/rgb565_fetch.h"
#include "../utils/theme/theme.h"   // 2026-11-09 屏底接全局主题
#include <mooncake_log.h>
#include <hal/hal.h>
#include <nlohmann/json.hpp>
#include "../utils/psram_json.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#ifndef PLATFORM_BUILD_DESKTOP
#include "../utils/assets/assets_partition.h"
#include <cbin_font.h>
// 30px 全字库 (标题 / 拍摄时间)
static const lv_font_t* zh30()
{
    static lv_font_t* f = cbin_fonts::zh30();
    return f;
}
// 24px (状态/按钮/序号/拍摄地点; res 分区缺失时退回 30px)
static const lv_font_t* zh24()
{
    static const lv_font_t* f = []() -> const lv_font_t* {
        const uint8_t* p = assets_part::find("font_zh_24");
        return p ? cbin_font_create(const_cast<uint8_t*>(p)) : zh30();
    }();
    return f;
}
#elif defined(PLATFORM_BUILD_WEB)
// web: 三档 cbin 与真机逐字节一致 (资产镜像)
#include "web_fonts.h"
static const lv_font_t* zh30() { return webui::font_30(); }
static const lv_font_t* zh24() { return webui::font_24(); }
#else
extern "C" const lv_font_t font_puhui_20_4;
static const lv_font_t* zh30() { return &font_puhui_20_4; }
static const lv_font_t* zh24() { return &font_puhui_20_4; }
#endif

static const std::string TAG = "gallery";

// 深色看图风 (app_health 同款: 黑底 + #1C1C1E 占位卡)
static constexpr uint32_t COL_BG     = 0x000000;
static constexpr uint32_t COL_WHITE  = 0xFFFFFF;
static constexpr uint32_t COL_LOC    = 0xD8D8DC;   // 拍摄地点柔白 (对齐 oneapp rgba(255,255,255,.84))
static constexpr uint32_t COL_GRAY   = 0x98989F;

// 布局: 顶栏 64 + 网格区 656; 4 列 296×166 (16:9, 与工具页同列宽), 左右边距 24
static constexpr int FULL_W = 1280, FULL_H = 720;
static constexpr int TOP_H = 64, VIEW_H = FULL_H - TOP_H;
static constexpr int THUMB_W = 296, THUMB_H = 166;
static constexpr int GRID_COLS = 4, GRID_X0 = 24, GRID_Y0 = 8, GRID_GAP = 16;
static constexpr int ROW_H = THUMB_H + GRID_GAP;
static constexpr int EDGE_TAP = 200;       // 全屏页左右边缘点按翻页区宽

// 2026-12-26: 取消 96 张条数限制 → 固定 48 槽虚拟化网格 (48 × 98KB ≈ 4.7MB PSRAM 恒定,
// LVGL 卡片对象数恒定 48, 无论相册 50 张还是 2000 张都不爆内存 / SDIO)。
static constexpr int THUMB_SLOTS = 48;     // 槽位数 (> 屏幕可见 16 + 上下预取 16 = 32, 留 16 富余热缓存)
static constexpr int THUMB_PARALLEL = 4;   // 并发下载的缩略图 worker 数 (链路坏时段往返 150~600ms, 靠并发摊掉每请求的等待)
static constexpr int PREFETCH_ROWS = 2;    // 可见区上下各多预取 2 行
static constexpr int LOC_MAX_W = 900;      // 右下角地点最大估算宽度 (超长按 UTF-8 截断)

static inline int cardX(int idx) { return GRID_X0 + (idx % GRID_COLS) * (THUMB_W + GRID_GAP); }
static inline int cardY(int idx) { return GRID_Y0 + (idx / GRID_COLS) * ROW_H; }

// 占位: 1×1 黑像素。无缓存或淘汰释放前先换上它, 保证 lv_image 从不引用将被释放的缓冲。
static const lv_image_dsc_t* empty_dsc()
{
    static uint16_t px = 0;
    static lv_image_dsc_t d = [] {
        lv_image_dsc_t x;
        memset(&x, 0, sizeof(x));
        x.header.magic = LV_IMAGE_HEADER_MAGIC;
        x.header.cf = LV_COLOR_FORMAT_RGB565;
        x.header.w = 1;
        x.header.h = 1;
        x.header.stride = 2;
        x.data_size = 2;
        x.data = reinterpret_cast<const uint8_t*>(&px);
        return x;
    }();
    return &d;
}

namespace {
// 底缘上拨手势上下文 (匿名命名空间: 防与其他 app 同名 ctx 跨编译单元错配)
struct GlSwipeCtx {
    AppGallery* app;
    std::weak_ptr<bool> alive;
    int press_x = -1, press_y = -1;
    bool viewer_at_press = false;
};
}  // namespace

// ── 生命周期 ────────────────────────────────────────────────────────────────
AppGallery::AppGallery()
{
    setAppInfo().name = "照片";
}

void AppGallery::onOpen()
{
#ifdef PLATFORM_BUILD_WEB
    GetHAL()->uartMonitorSend("gal-open");
#endif

    mclog::tagInfo(TAG, "on open");
    if (_scr) _teardown();                   // 残留屏 (失焦收尾未及执行) 先拆, 幂等重建
    _alive = std::make_shared<bool>(true);   // 成对铁律: 拆屏置 false 后此处必须重建
    _buildUi();
    lv_screen_load(_scr);                    // 必须: 不 load 则 onRunning 误判失焦
    _installSwipeGesture();
    if (_block) _block(true);
    _list_retry_ms = 0;                      // onRunning 下一帧拉清单
#ifdef PLATFORM_BUILD_DESKTOP
    // 桌面调试: TAB5_GALLERY_VIEW=<序号> 清单到达后直开全屏 (SDL 合成点击不可靠)
    if (const char* v = getenv("TAB5_GALLERY_VIEW")) _pending_view = atoi(v);
#endif
}

void AppGallery::onRunning()
{
    // 失焦收尾 (app_health 模式): openApp(工具页) 不关本 app, 自己发现被切走
    if (_scr && lv_screen_active() != _scr) {
        mclog::tagInfo(TAG, "lost foreground, tearing down");
        _teardown();
        return;
    }
    if (!_scr) return;
    if (_list_ready.exchange(false)) _applyList();
    if (!_list_loaded && !_list_in_flight.load() && GetHAL()->millis() >= _list_retry_ms) {
        _fetchList();
    }
    // 滚动位置变化时同步 48 槽虚拟化网格并更新 worker 可见窗口
    if (_list_loaded && _scroll && !_items.empty()) {
        const int sy = lv_obj_get_scroll_y(_scroll);
        if (sy != _last_scroll_y) _syncGridWindow();
    }
    _drainThumbs();
    _pumpFull();
}

void AppGallery::onClose()
{
    mclog::tagInfo(TAG, "on close");
    _teardown();
}

void AppGallery::_teardown()
{
    _gen.fetch_add(1);                       // 在途 worker 结果作废 (由 worker 自行释放)
    _alive = std::make_shared<bool>(false);  // 作废手势/延迟回调
    _removeSwipeGesture();
    if (_block) _block(false);

    // 收拢全部像素缓冲, 待删屏后再释放 (先删引用它们的 lv_image)
    auto* bufs = new std::vector<void*>();
    for (GridSlot& g : _grid) {
        if (g.buf) bufs->push_back(g.buf);
        g = GridSlot{};
    }
    _grid.clear();
    for (Slot& s : _slots) {
        if (s.buf) bufs->push_back(s.buf);
        s = Slot{};
    }
    {
        std::lock_guard<std::mutex> lk(_mu);
        for (auto& r : _thumb_q) bufs->push_back(r.second);
        for (auto& r : _full_q) bufs->push_back(r.second);
        _thumb_q.clear();
        _thumb_fail_q.clear();
        _thumb_ids.clear();
        _thumb_state.clear();
        _thumb_tries.clear();
        _thumb_retry_ms.clear();
        _full_q.clear();
        _full_failed = -1;
        _list_pending.clear();
        _list_ready = false;
    }
    _vis_lo.store(0);
    _vis_hi.store(-1);
    _win_lo.store(0);
    _win_hi.store(-1);
    _items.clear();
    _list_loaded = false;
    _last_scroll_y = -1;
    _pending_view = -1;
    _viewer = _viewer_img = _viewer_meta = _viewer_time = _viewer_loc = nullptr;
    _viewer_top_r = _viewer_back = _viewer_idx = _viewer_loading = nullptr;
    _view_idx = -1;
    _view_has_meta = false;
    _full_fail_idx = -1;

    struct Doomed {
        lv_obj_t* scr;
        std::vector<void*>* bufs;
    };
    auto* d = new Doomed{_scr, bufs};
    _scr = nullptr;
    _scroll = nullptr;
    _sizer = nullptr;
    _status_lbl = nullptr;
    // 异步: 可能在本屏事件派发中被调用, 且不能删活动屏
    lv_async_call([](void* p) {
        auto* d = static_cast<Doomed*>(p);
        if (d->scr) lv_obj_delete(d->scr);
        for (void* b : *d->bufs) rgb565::release(b);
        delete d->bufs;
        delete d;
    }, d);
}

// ── UI ──────────────────────────────────────────────────────────────────────
void AppGallery::_buildUi()
{
    _scr = lv_obj_create(nullptr);
    lv_obj_set_style_bg_color(_scr, lv_color_hex(theme::cur().page), 0);
    lv_obj_set_style_bg_opa(_scr, LV_OPA_COVER, 0);
    lv_obj_clear_flag(_scr, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* title = lv_label_create(_scr);
    lv_label_set_text(title, "照片");
    lv_obj_set_style_text_font(title, zh30(), 0);
    lv_obj_set_style_text_color(title, lv_color_hex(theme::cur().text_hi), 0);
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, 24, 14);
    // 点标题退出回工具页 (2026-12-29 用户指定); 异步执行, 不在事件派发中切屏
    lv_obj_add_flag(title, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(title, [](lv_event_t* e) {
        auto* self = static_cast<AppGallery*>(lv_event_get_user_data(e));
        auto* defer = new GlSwipeCtx{self, self->_alive, 0, 0, false};
        lv_async_call([](void* u) {
            auto* c = static_cast<GlSwipeCtx*>(u);
            auto a = c->alive.lock();
            if (a && *a && c->app->_scr && lv_screen_active() == c->app->_scr)
                c->app->_requestExitOnce();
            delete c;
        }, defer);
    }, LV_EVENT_CLICKED, this);

    _status_lbl = lv_label_create(_scr);
    lv_label_set_text(_status_lbl, "加载中...");
    lv_obj_set_style_text_font(_status_lbl, zh24(), 0);
    lv_obj_set_style_text_color(_status_lbl, lv_color_hex(theme::cur().text_soft), 0);
    lv_obj_align(_status_lbl, LV_ALIGN_TOP_RIGHT, -24, 20);

    // 网格滚动容器 + 透明 _sizer (撑起全部照片行数高度; 卡片对象固定 48 个虚拟化复用)
    _scroll = lv_obj_create(_scr);
    lv_obj_set_size(_scroll, FULL_W, VIEW_H);
    lv_obj_set_pos(_scroll, 0, TOP_H);
    lv_obj_set_style_bg_opa(_scroll, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(_scroll, 0, 0);
    lv_obj_set_style_radius(_scroll, 0, 0);
    lv_obj_set_style_pad_all(_scroll, 0, 0);
    lv_obj_set_scroll_dir(_scroll, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(_scroll, LV_SCROLLBAR_MODE_ACTIVE);
    // 关橡皮筋 (app_lora_chat 同款): 照片少时内容比容器短, 关掉避免拖动出现弹性回弹
    lv_obj_clear_flag(_scroll, LV_OBJ_FLAG_SCROLL_ELASTIC);

    _sizer = lv_obj_create(_scroll);
    lv_obj_set_pos(_sizer, 0, 0);
    lv_obj_set_size(_sizer, FULL_W, VIEW_H);
    lv_obj_set_style_bg_opa(_sizer, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(_sizer, 0, 0);
    lv_obj_set_style_radius(_sizer, 0, 0);
    lv_obj_set_style_pad_all(_sizer, 0, 0);
    lv_obj_clear_flag(_sizer, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(_sizer, LV_OBJ_FLAG_SCROLLABLE);
}

void AppGallery::_setStatus(const char* txt)
{
    if (_status_lbl) lv_label_set_text(_status_lbl, txt);
}

std::string AppGallery::_base() const
{
    return "http://" + GetHAL()->getConfig("svc_host", "192.168.1.200") + ":8766";
}

// ── 清单 ────────────────────────────────────────────────────────────────────
void AppGallery::_fetchList()
{
    if (_list_in_flight.exchange(true)) return;
    _list_retry_ms = GetHAL()->millis() + 10000;   // 没成功则 10s 后重试
    const uint32_t gen = _gen.load();
    const std::string url = _base() + "/gallery/list";
    if (!GetHAL()->tryRunDetached([this, gen, url]() {
            std::vector<Item> items;
            bool ok = false;
            auto resp = GetHAL()->httpGet(url);
#ifdef PLATFORM_BUILD_WEB
            GetHAL()->uartMonitorSend("gal-list sc=" + std::to_string(resp.status) +
                " len=" + std::to_string(resp.body.size()));
#endif
            if (resp.ok && resp.status == 200) {
                try {
                    auto j = PsramJson::parse(resp.body);
                    if (j.value("ok", false) && j.contains("items") && j["items"].is_array()) {
                        items.reserve(j["items"].size());
                        for (const auto& it : j["items"]) {
                            if (!it.is_object()) continue;
                            Item x;
                            x.id = it.value("id", std::string());
                            x.w = it.value("w", 0);
                            x.h = it.value("h", 0);
                            // t = 拍摄时间 "YYYY-MM-DD HH:MM" (兼容旧版整型 mtime)
                            if (it.contains("t") && it["t"].is_string()) x.t = it["t"].get<std::string>();
                            if (it.contains("loc") && it["loc"].is_string()) x.loc = it["loc"].get<std::string>();
                            if (!x.id.empty()) items.push_back(std::move(x));
                        }
                        ok = true;
                    }
                } catch (...) {
                    mclog::tagWarn(TAG, "list json parse failed");
                }
            } else {
                mclog::tagWarn(TAG, "list fetch failed: HTTP {}", resp.status);
            }
            {
                std::lock_guard<std::mutex> lk(_mu);
                if (gen == _gen.load()) {
                    _list_pending = std::move(items);
                    _list_ok = ok;
                    _list_ready = true;
                }
            }
            _list_in_flight = false;
        })) {
        _list_in_flight = false;   // 起线程失败 (内存紧) 必须回滚, 否则永不再拉
    }
}

void AppGallery::_applyList()
{
    std::vector<Item> items;
    bool ok;
    {
        std::lock_guard<std::mutex> lk(_mu);
        items.swap(_list_pending);
        ok = _list_ok;
    }
    if (_list_loaded || !_scroll) return;
    if (!ok) {
        _setStatus("连接失败, 稍后自动重试");
        return;   // _list_retry_ms 已在发起时设为 +10s
    }
    _list_loaded = true;
    _items = std::move(items);
    const int n = (int)_items.size();
    {
        std::lock_guard<std::mutex> lk(_mu);
        _thumb_ids.clear();
        _thumb_ids.reserve(n);
        for (const Item& it : _items) _thumb_ids.push_back(it.id);
        _thumb_state.assign(n, 0);
        _thumb_tries.assign(n, 0);
        _thumb_retry_ms.assign(n, 0);
    }
    if (n == 0) {
        _setStatus("相簿里还没有照片");
        return;
    }
    char buf[48];
    snprintf(buf, sizeof(buf), "共 %d 张", n);
    _setStatus(buf);

    // 撑起全部照片行数高度; 固定创建 THUMB_SLOTS (48) 个复用卡片对象
    const int rows = (n + GRID_COLS - 1) / GRID_COLS;
    const int content_h = GRID_Y0 + rows * ROW_H + 24;
    if (_sizer) lv_obj_set_size(_sizer, FULL_W, content_h);
    lv_obj_scroll_to_y(_scroll, 0, LV_ANIM_OFF);
    _last_scroll_y = -1;

    _grid.resize(THUMB_SLOTS);
    for (int s = 0; s < THUMB_SLOTS; s++) {
        lv_obj_t* card = lv_obj_create(_scroll);
        lv_obj_set_size(card, THUMB_W, THUMB_H);
        lv_obj_set_style_bg_color(card, lv_color_hex(theme::cur().card[1]), 0);
        lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(card, 0, 0);
        lv_obj_set_style_border_width(card, 0, 0);
        lv_obj_set_style_shadow_width(card, 0, 0);
        lv_obj_set_style_pad_all(card, 0, 0);
        // 按下反馈: 强调色半透描边外扩 (工具页 tile 同观感)
        lv_obj_set_style_outline_width(card, 4, LV_STATE_PRESSED);
        lv_obj_set_style_outline_color(card, lv_color_hex(theme::cur().accent), LV_STATE_PRESSED);
        lv_obj_set_style_outline_opa(card, LV_OPA_60, LV_STATE_PRESSED);
        lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(card, LV_OBJ_FLAG_HIDDEN);
        // 动态读 user_data (槽换绑到新照片序号后会改写 user_data)
        lv_obj_add_event_cb(card, [](lv_event_t* e) {
            auto* self = static_cast<AppGallery*>(lv_event_get_user_data(e));
            lv_obj_t* c = lv_event_get_current_target_obj(e);
            const int idx = (int)(intptr_t)lv_obj_get_user_data(c);
            if (!self->_viewer && idx >= 0 && idx < (int)self->_items.size())
                self->_openViewer(idx);
        }, LV_EVENT_CLICKED, this);

        lv_obj_t* img = lv_image_create(card);
        lv_image_set_src(img, empty_dsc());
        lv_obj_set_pos(img, 0, 0);
        lv_obj_clear_flag(img, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_flag(img, LV_OBJ_FLAG_HIDDEN);

        _grid[s] = GridSlot{-1, nullptr, card, img};
    }

    _syncGridWindow();
    if (_pending_view >= 0) {
        const int v = _pending_view;
        _pending_view = -1;
        if (v < n) _openViewer(v);
    }
}

// ── 虚拟化 48 槽网格同步 ────────────────────────────────────────────────────
int AppGallery::_slotOfGrid(int idx) const
{
    for (int s = 0; s < (int)_grid.size(); s++)
        if (_grid[s].card && _grid[s].idx == idx) return s;
    return -1;
}

void AppGallery::_syncGridWindow()
{
    const int n = (int)_items.size();
    if (!_scroll || n <= 0 || (int)_grid.size() < THUMB_SLOTS) return;
    const int sy = lv_obj_get_scroll_y(_scroll);
    _last_scroll_y = sy;

    const int rows = (n + GRID_COLS - 1) / GRID_COLS;
    const int r0 = std::max(0, sy / ROW_H);
    const int r1 = std::min(rows - 1, (sy + VIEW_H - 1) / ROW_H);
    const int w_r0 = std::max(0, r0 - PREFETCH_ROWS);
    const int w_r1 = std::min(rows - 1, r1 + PREFETCH_ROWS);
    const int vis_lo = r0 * GRID_COLS;
    const int vis_hi = std::min(n - 1, (r1 + 1) * GRID_COLS - 1);
    const int w_lo = w_r0 * GRID_COLS;
    const int w_hi = std::min(n - 1, (w_r1 + 1) * GRID_COLS - 1);

    _vis_lo.store(vis_lo);
    _vis_hi.store(vis_hi);
    _win_lo.store(w_lo);
    _win_hi.store(w_hi);

    auto bindSlot = [&](GridSlot& sl, int idx) {
        if (sl.idx == idx) return;
        // 先把 img 指向静态占位再释放旧 buf (杜绝 LVGL 引用已释放缓冲)
        lv_image_set_src(sl.img, empty_dsc());
        lv_obj_add_flag(sl.img, LV_OBJ_FLAG_HIDDEN);
        if (sl.buf) {
            rgb565::release(sl.buf);
            sl.buf = nullptr;
            if (sl.idx >= 0 && sl.idx < n) {
                std::lock_guard<std::mutex> lk(_mu);
                if (sl.idx < (int)_thumb_state.size() && _thumb_state[sl.idx] == 1)
                    _thumb_state[sl.idx] = 0;   // 已淘汰: 滚回来时允许重拉
            }
        }
        sl.idx = idx;
        if (idx < 0) {
            lv_obj_add_flag(sl.card, LV_OBJ_FLAG_HIDDEN);
            return;
        }
        lv_obj_set_user_data(sl.card, (void*)(intptr_t)idx);
        lv_obj_set_pos(sl.card, cardX(idx), cardY(idx));
        lv_obj_clear_flag(sl.card, LV_OBJ_FLAG_HIDDEN);
    };

    if (n <= THUMB_SLOTS) {
        for (int s = 0; s < THUMB_SLOTS; s++) bindSlot(_grid[s], s < n ? s : -1);
        return;
    }

    // 1) 标出当前窗口 [w_lo..w_hi] 内已绑定的照片
    std::vector<uint8_t> bound(n, 0);
    for (const GridSlot& sl : _grid) {
        if (sl.idx >= w_lo && sl.idx <= w_hi) bound[sl.idx] = 1;
    }
    std::vector<int> missing;
    for (int i = w_lo; i <= w_hi; i++) {
        if (!bound[i]) missing.push_back(i);
    }
    if (missing.empty()) return;

    // 2) 收集不在窗口内的槽位, 按淘汰优先级排序: 未加载图优先 → 距当前视口最远优先
    const float mid_row = (sy + VIEW_H * 0.5f) / (float)ROW_H;
    std::vector<int> cands;
    cands.reserve(THUMB_SLOTS);
    for (int s = 0; s < THUMB_SLOTS; s++) {
        if (_grid[s].idx < w_lo || _grid[s].idx > w_hi) cands.push_back(s);
    }
    std::sort(cands.begin(), cands.end(), [&](int a, int b) {
        const bool ha = _grid[a].buf != nullptr, hb = _grid[b].buf != nullptr;
        if (ha != hb) return !ha;   // 没图的先回收 (保住热缓存)
        const float da = fabsf((float)(_grid[a].idx / GRID_COLS) - mid_row);
        const float db = fabsf((float)(_grid[b].idx / GRID_COLS) - mid_row);
        return da > db;
    });

    const int take = std::min((int)missing.size(), (int)cands.size());
    for (int k = 0; k < take; k++) bindSlot(_grid[cands[k]], missing[k]);
}

// ── 缩略图 (按当前可见窗口优先按需下载, 保护 SDIO) ─────────────────────────
bool AppGallery::_hasPendingThumb(uint32_t now)
{
    std::lock_guard<std::mutex> lk(_mu);
    const int n = (int)_thumb_state.size();
    if (n <= 0) return false;
    const int lo = std::max(0, _win_lo.load());
    const int hi = std::min(n - 1, _win_hi.load());
    for (int i = lo; i <= hi; i++) {
        if (_thumb_state[i] == 0 && _thumb_tries[i] < 3 && now >= _thumb_retry_ms[i])
            return true;
    }
    return false;
}

void AppGallery::_startThumbWorker()
{
    // 并发 (2026-12-28): 本机 WiFi 链路 (esp_hosted) 时好时坏, 傍晚坏时段往返 150~600ms 且能
    // 持续一小时以上 (好的时候只有几毫秒), 一次 HTTP 请求光握手 + 应答就要等 2 个以上往返
    // —— 串行下载时坏时段一屏 16 张缩略图要一分钟, 与传多少字节关系不大。
    // 开多个 worker 各走各的连接; 挑图在锁内完成 (置 2 = 下载中), 不会挑中同一张。
    int live = _thumb_running.load();
    while (live < THUMB_PARALLEL) {
        if (_thumb_running.compare_exchange_weak(live, live + 1)) break;
    }
    if (live >= THUMB_PARALLEL) return;
    const uint32_t gen = _gen.load();
    const std::string base = _base();
    if (!GetHAL()->tryRunDetached([this, gen, base]() {
#ifdef PLATFORM_BUILD_WEB
        GetHAL()->uartMonitorSend("gal-thumbs-start");
#endif
        // 逐张动态挑选当前可见窗口内离视口中心最近的未拉照片 (SDIO 友好: 全屏下载期暂停,
        // 每张间隔 40ms; 窗口内全齐即刻退出 worker, 滚动时再按需唤醒)
            while (gen == _gen.load()) {
                while (_full_in_flight.load() && gen == _gen.load())
                    GetHAL()->delay(100);
                if (gen != _gen.load()) break;

                int pick = -1;
                std::string pick_id;
                {
                    std::lock_guard<std::mutex> lk(_mu);
                    if (gen != _gen.load()) break;
                    const int n = (int)_thumb_state.size();
                    if (n <= 0 || (int)_thumb_ids.size() != n) break;
                    const uint32_t now = GetHAL()->millis();
                    auto ready = [&](int i) {
                        return i >= 0 && i < n && _thumb_state[i] == 0 &&
                               _thumb_tries[i] < 3 && now >= _thumb_retry_ms[i];
                    };
                    // 1) 当前屏幕可见范围 [vis_lo..vis_hi] 优先 (从中心向外挑)
                    const int vlo = std::max(0, _vis_lo.load());
                    const int vhi = std::min(n - 1, _vis_hi.load());
                    if (vlo <= vhi) {
                        const int mid = (vlo + vhi) / 2;
                        for (int d = 0; d <= (vhi - vlo); d++) {
                            if (ready(mid + d)) { pick = mid + d; break; }
                            if (d > 0 && ready(mid - d)) { pick = mid - d; break; }
                        }
                    }
                    // 2) 屏幕内全齐 → 预取窗口 [win_lo..win_hi] 顺序补齐
                    if (pick < 0) {
                        const int wlo = std::max(0, _win_lo.load());
                        const int whi = std::min(n - 1, _win_hi.load());
                        for (int i = wlo; i <= whi; i++) {
                            if (ready(i)) { pick = i; break; }
                        }
                    }
                    if (pick < 0) break;   // 窗口全齐: 收工, 零后台开销
                    _thumb_state[pick] = 2;
                    pick_id = _thumb_ids[pick];
                }

                char q[128];
                snprintf(q, sizeof(q), "/gallery/thumb.rgb565?id=%s&w=%d&h=%d",
                         pick_id.c_str(), THUMB_W, THUMB_H);
                void* buf = rgb565::alloc(THUMB_W, THUMB_H);
                bool ok = false;
                if (buf) {
#ifndef PLATFORM_BUILD_DESKTOP
                    // 设备: 先取 JPEG (体积约 RGB565 的 1/6), 端点缺失/解码失败再回落 RGB565
                    char j[120];
                    snprintf(j, sizeof(j), "/gallery/thumb.jpg?id=%s&w=%d&h=%d",
                             pick_id.c_str(), THUMB_W, THUMB_H);
                    ok = rgb565::download_jpeg(base + j, buf) || rgb565::download(base + q, buf);
#else
                    ok = rgb565::download(base + q, buf);
#endif
                }
                if (!ok) {
                    rgb565::release(buf);
                    std::lock_guard<std::mutex> lk(_mu);
                    if (gen == _gen.load()) _thumb_fail_q.push_back(pick);
                    continue;
                }
                {
                    std::lock_guard<std::mutex> lk(_mu);
                    if (gen == _gen.load()) _thumb_q.emplace_back(pick, buf);
                    else rgb565::release(buf);
                }
                GetHAL()->delay(40);
            }
            _thumb_running--;
        })) {
        _thumb_running--;   // 起线程失败: 下一帧 _drainThumbs 重试
    }
}

void AppGallery::_drainThumbs()
{
    std::deque<std::pair<int, void*>> ready;
    std::vector<int> failed;
    {
        std::lock_guard<std::mutex> lk(_mu);
        ready.swap(_thumb_q);
        failed.swap(_thumb_fail_q);
    }
    const uint32_t now = GetHAL()->millis();
    for (auto& r : ready) {
        const int i = r.first;
        const int s = _slotOfGrid(i);
        if (s >= 0 && _grid[s].img && !_grid[s].buf) {
            _grid[s].buf = r.second;
            {
                std::lock_guard<std::mutex> lk(_mu);
                if (i < (int)_thumb_state.size()) _thumb_state[i] = 1;
            }
            lv_image_set_src(_grid[s].img, r.second);
            lv_obj_clear_flag(_grid[s].img, LV_OBJ_FLAG_HIDDEN);
        } else {
            // 下载途中已滚出 48 槽: 释放缓冲并复位状态 (滚回时可再拉)
            rgb565::release(r.second);
            std::lock_guard<std::mutex> lk(_mu);
            if (i < (int)_thumb_state.size() && _thumb_state[i] == 2) _thumb_state[i] = 0;
        }
    }
    if (!failed.empty()) {
        std::lock_guard<std::mutex> lk(_mu);
        for (int i : failed) {
            if (i >= 0 && i < (int)_thumb_state.size() && _thumb_state[i] == 2) {
                _thumb_state[i] = 0;
                _thumb_tries[i]++;
                _thumb_retry_ms[i] = now + 5000;
            }
        }
    }
    if (_list_loaded && !_items.empty() && _thumb_running.load() < THUMB_PARALLEL &&
        !_full_in_flight.load() && _hasPendingThumb(now)) {
        _startThumbWorker();
    }
}

// ── 全屏大图 ────────────────────────────────────────────────────────────────
int AppGallery::_slotOf(int idx) const
{
    for (const Slot& s : _slots)
        if (s.buf && s.idx == idx) return &s - _slots;
    return -1;
}

void AppGallery::_storeSlot(int idx, void* buf)
{
    const int n = (int)_items.size();
    // 保留集 = 当前 ±2 (翻页行进方向上永远有 2 张热图)
    auto keep = [&](int i) {
        for (int d = -2; d <= 2; d++)
            if (i == ((_view_idx + d) % n + n) % n) return true;
        return false;
    };
    int victim = -1;
    for (int s = 0; s < 5 && victim < 0; s++)
        if (!_slots[s].buf) victim = s;
    for (int s = 0; s < 5 && victim < 0; s++)
        if (!keep(_slots[s].idx)) victim = s;
    if (victim < 0) {   // 理论不达: 想要的序号最多 5 个且 idx 尚无缓存
        rgb565::release(buf);
        return;
    }
    // 淘汰的必不在保留集 (当前显示的序号恒在其中; 未缓存时显示的是 empty_dsc)
    rgb565::release(_slots[victim].buf);
    _slots[victim] = Slot{idx, buf};
}

void AppGallery::_fetchFull(int idx)
{
    if (_full_in_flight.exchange(true)) return;
    const uint32_t gen = _gen.load();
    const std::string id = _items[idx].id;
    const std::string url = _base() + "/gallery/photo.rgb565?id=" + id;
#ifndef PLATFORM_BUILD_DESKTOP
    const std::string jpg_url = _base() + "/gallery/photo.jpg?id=" + id;
    if (!GetHAL()->tryRunDetached([this, gen, idx, url, jpg_url]() {
#else
    if (!GetHAL()->tryRunDetached([this, gen, idx, url]() {
#endif
            void* buf = rgb565::alloc(FULL_W, FULL_H);
            bool ok = false;
            if (buf) {
#ifndef PLATFORM_BUILD_DESKTOP
                // 设备: 先取 JPEG (体积约 RGB565 的 1/18), 端点缺失/解码失败再回落 RGB565
                ok = rgb565::download_jpeg(jpg_url, buf) || rgb565::download(url, buf);
#else
                ok = rgb565::download(url, buf);
#endif
            }
            if (buf && !ok) {
                rgb565::release(buf);
                buf = nullptr;
            }
            {
                std::lock_guard<std::mutex> lk(_mu);
                if (gen == _gen.load()) {
                    if (buf) _full_q.emplace_back(idx, buf);
                    else _full_failed = idx;
                    buf = nullptr;
                }
            }
            rgb565::release(buf);   // 会话已换代: 丢弃
            _full_in_flight = false;
        })) {
        _full_in_flight = false;   // 起线程失败 (内存紧): 退避后重试
        _full_fail_idx = idx;
        _full_retry_ms = GetHAL()->millis() + 3000;
    }
}

void AppGallery::_pumpFull()
{
    std::deque<std::pair<int, void*>> got;
    int failed;
    {
        std::lock_guard<std::mutex> lk(_mu);
        got.swap(_full_q);
        failed = _full_failed;
        _full_failed = -1;
    }
    const uint32_t now = GetHAL()->millis();
    if (failed >= 0) {
        _full_fail_idx = failed;
        _full_retry_ms = now + 3000;
        if (_viewer && failed == _view_idx)
            lv_label_set_text(_viewer_loading, "加载失败, 稍后自动重试");
    }
    for (auto& r : got) {
        if (_viewer && r.first >= 0 && r.first < (int)_items.size() && _slotOf(r.first) < 0) {
            _storeSlot(r.first, r.second);
            if (r.first == _view_idx) _showIndex(_view_idx);
        } else {
            rgb565::release(r.second);
        }
    }
    // 调度下一张: 按翻页方向优先 (行进方向 2 张 → 反方向 2 张), 一次一张 (SDIO 友好)
    if (!_viewer || _full_in_flight.load() || _items.empty()) return;
    const int n = (int)_items.size();
    const int dir = _last_dir >= 0 ? 1 : -1;
    const int want[5] = {
        _view_idx,
        ((_view_idx + dir) % n + n) % n,
        ((_view_idx + 2 * dir) % n + n) % n,
        ((_view_idx - dir) % n + n) % n,
        ((_view_idx - 2 * dir) % n + n) % n,
    };
    for (int idx : want) {
        if (_slotOf(idx) >= 0) continue;
        // 失败退避只挡它自己, 其他候选照常预取
        if (idx == _full_fail_idx && now < _full_retry_ms) continue;
        _fetchFull(idx);
        return;
    }
}

// ── 全屏查看 ────────────────────────────────────────────────────────────────
void AppGallery::_openViewer(int idx)
{
    if (!_scr || _viewer || idx < 0 || idx >= (int)_items.size()) return;
    _viewer = lv_obj_create(_scr);
    lv_obj_set_size(_viewer, FULL_W, FULL_H);
    lv_obj_set_pos(_viewer, 0, 0);
    lv_obj_set_style_bg_color(_viewer, lv_color_hex(COL_BG), 0);
    lv_obj_set_style_bg_opa(_viewer, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(_viewer, 0, 0);
    lv_obj_set_style_border_width(_viewer, 0, 0);
    lv_obj_set_style_pad_all(_viewer, 0, 0);
    lv_obj_clear_flag(_viewer, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(_viewer, LV_OBJ_FLAG_CLICKABLE);
    // 对象级 (SDL 模拟器 indev 级 PRESSED/RELEASED 不派发, 对象级可用)
    lv_obj_add_event_cb(_viewer, _viewer_cb, LV_EVENT_PRESSED, this);
    lv_obj_add_event_cb(_viewer, _viewer_cb, LV_EVENT_RELEASED, this);

    _viewer_img = lv_image_create(_viewer);
    lv_obj_set_pos(_viewer_img, 0, 0);
    lv_obj_clear_flag(_viewer_img, LV_OBJ_FLAG_CLICKABLE);

    _viewer_loading = lv_label_create(_viewer);
    lv_obj_set_style_text_font(_viewer_loading, zh24(), 0);
    lv_obj_set_style_text_color(_viewer_loading, lv_color_hex(COL_GRAY), 0);
    lv_obj_center(_viewer_loading);
    lv_obj_clear_flag(_viewer_loading, LV_OBJ_FLAG_CLICKABLE);

    // 右下角: 拍摄时间 + 地点 (2026-12-26 用户指定: 右下角显示, 无背景纯文字;
    // 哪样没有就不出那一行, 两样都没有整块隐藏; 不拦点击)
    _viewer_meta = lv_obj_create(_viewer);
    lv_obj_set_size(_viewer_meta, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_align(_viewer_meta, LV_ALIGN_BOTTOM_RIGHT, -24, -20);
    lv_obj_set_style_bg_opa(_viewer_meta, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(_viewer_meta, 0, 0);
    lv_obj_set_style_shadow_width(_viewer_meta, 0, 0);
    lv_obj_set_style_pad_all(_viewer_meta, 0, 0);
    lv_obj_set_style_pad_row(_viewer_meta, 2, 0);
    lv_obj_set_flex_flow(_viewer_meta, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(_viewer_meta, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END);
    lv_obj_clear_flag(_viewer_meta, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(_viewer_meta, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(_viewer_meta, LV_OBJ_FLAG_HIDDEN);

    _viewer_time = lv_label_create(_viewer_meta);
    lv_obj_set_style_text_font(_viewer_time, zh30(), 0);
    lv_obj_set_style_text_color(_viewer_time, lv_color_hex(COL_WHITE), 0);
    lv_obj_set_style_text_align(_viewer_time, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_clear_flag(_viewer_time, LV_OBJ_FLAG_CLICKABLE);

    _viewer_loc = lv_label_create(_viewer_meta);
    lv_obj_set_style_text_font(_viewer_loc, zh24(), 0);
    lv_obj_set_style_text_color(_viewer_loc, lv_color_hex(COL_LOC), 0);
    lv_obj_set_style_text_align(_viewer_loc, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_clear_flag(_viewer_loc, LV_OBJ_FLAG_CLICKABLE);

    // 右上角按钮行: [返回] [N / M] (让出左上角给时间/地点小牌)
    _viewer_top_r = lv_obj_create(_viewer);
    lv_obj_set_size(_viewer_top_r, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_align(_viewer_top_r, LV_ALIGN_TOP_RIGHT, -24, 20);
    lv_obj_set_style_bg_opa(_viewer_top_r, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(_viewer_top_r, 0, 0);
    lv_obj_set_style_shadow_width(_viewer_top_r, 0, 0);
    lv_obj_set_style_pad_all(_viewer_top_r, 0, 0);
    lv_obj_set_style_pad_column(_viewer_top_r, 12, 0);
    lv_obj_set_flex_flow(_viewer_top_r, LV_FLEX_FLOW_ROW);
    lv_obj_clear_flag(_viewer_top_r, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(_viewer_top_r, LV_OBJ_FLAG_SCROLLABLE);

    // 「返回」半透明药丸按钮
    _viewer_back = lv_obj_create(_viewer_top_r);
    lv_obj_set_size(_viewer_back, 120, 52);
    lv_obj_set_style_bg_color(_viewer_back, lv_color_hex(COL_BG), 0);
    lv_obj_set_style_bg_opa(_viewer_back, LV_OPA_50, 0);
    lv_obj_set_style_bg_opa(_viewer_back, LV_OPA_80, LV_STATE_PRESSED);
    lv_obj_set_style_radius(_viewer_back, 26, 0);
    lv_obj_set_style_border_width(_viewer_back, 0, 0);
    lv_obj_set_style_shadow_width(_viewer_back, 0, 0);
    lv_obj_set_style_pad_all(_viewer_back, 0, 0);
    lv_obj_clear_flag(_viewer_back, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(_viewer_back, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t* back_lbl = lv_label_create(_viewer_back);
    lv_label_set_text(back_lbl, "返回");
    lv_obj_set_style_text_font(back_lbl, zh24(), 0);
    lv_obj_set_style_text_color(back_lbl, lv_color_hex(COL_WHITE), 0);
    lv_obj_center(back_lbl);
    lv_obj_clear_flag(back_lbl, LV_OBJ_FLAG_CLICKABLE);
    // 回调里删祖先 (全屏页) 必须异步, 不能删正在派发事件的对象
    lv_obj_add_event_cb(_viewer_back, [](lv_event_t* e) {
        lv_async_call([](void* p) { static_cast<AppGallery*>(p)->_closeViewer(); },
                      lv_event_get_user_data(e));
    }, LV_EVENT_CLICKED, this);

    // 「3 / 102」半透明药丸
    _viewer_idx = lv_label_create(_viewer_top_r);
    lv_obj_set_style_text_font(_viewer_idx, zh24(), 0);
    lv_obj_set_style_text_color(_viewer_idx, lv_color_hex(COL_WHITE), 0);
    lv_obj_set_style_bg_color(_viewer_idx, lv_color_hex(COL_BG), 0);
    lv_obj_set_style_bg_opa(_viewer_idx, LV_OPA_50, 0);
    lv_obj_set_style_radius(_viewer_idx, 26, 0);
    lv_obj_set_style_pad_hor(_viewer_idx, 18, 0);
    lv_obj_set_style_pad_ver(_viewer_idx, 10, 0);
    lv_obj_clear_flag(_viewer_idx, LV_OBJ_FLAG_CLICKABLE);

    _chrome = true;
    _full_fail_idx = -1;
    _showIndex(idx);
}

void AppGallery::_closeViewer()
{
    if (!_viewer) return;
    const int jump = _view_idx;
    lv_obj_delete(_viewer);   // 大图槽保留, 再开秒显
    _viewer = _viewer_img = _viewer_meta = _viewer_time = _viewer_loc = nullptr;
    _viewer_top_r = _viewer_back = _viewer_idx = _viewer_loading = nullptr;
    _view_idx = -1;
    _view_has_meta = false;

    // 关全屏后把网格滚到当前查看的照片所在行, 翻多张后回去无缝衔接
    const int n = (int)_items.size();
    if (_scroll && jump >= 0 && jump < n) {
        const int rows = (n + GRID_COLS - 1) / GRID_COLS;
        const int content_h = GRID_Y0 + rows * ROW_H + 24;
        const int max_y = std::max(0, content_h - VIEW_H);
        const int target_y = std::clamp(GRID_Y0 + (jump / GRID_COLS) * ROW_H - (VIEW_H - THUMB_H) / 2,
                                        0, max_y);
        lv_obj_scroll_to_y(_scroll, target_y, LV_ANIM_OFF);
        _syncGridWindow();
    }
}

void AppGallery::_updateViewerMeta(int idx)
{
    if (!_viewer_meta) return;
    if (idx < 0 || idx >= (int)_items.size()) {
        _view_has_meta = false;
        lv_obj_add_flag(_viewer_meta, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    const Item& it = _items[idx];
    const bool has_t = !it.t.empty();
    const bool has_loc = !it.loc.empty();
    _view_has_meta = has_t || has_loc;
    if (!_view_has_meta) {
        lv_obj_add_flag(_viewer_meta, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    if (has_t) {
        lv_label_set_text(_viewer_time, it.t.c_str());
        lv_obj_clear_flag(_viewer_time, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(_viewer_time, LV_OBJ_FLAG_HIDDEN);
    }
    if (has_loc) {
        // 超长地名按 UTF-8 估算宽度安全截断 (避免无背景右对齐时向左溢出)
        std::string s = it.loc;
        int w = 0;
        size_t cut = s.size();
        for (size_t i = 0; i < s.size(); ) {
            const unsigned char c = static_cast<unsigned char>(s[i]);
            const size_t len = (c < 0x80) ? 1 : (c < 0xE0) ? 2 : (c < 0xF0) ? 3 : 4;
            const int cw = (len == 1) ? 14 : 25;
            if (w + cw > LOC_MAX_W - 42) { cut = i; break; }
            w += cw;
            i += len;
        }
        if (cut < s.size()) s = s.substr(0, cut) + "...";
        lv_label_set_text(_viewer_loc, s.c_str());
        lv_obj_clear_flag(_viewer_loc, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(_viewer_loc, LV_OBJ_FLAG_HIDDEN);
    }
    if (_chrome) lv_obj_clear_flag(_viewer_meta, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(_viewer_meta, LV_OBJ_FLAG_HIDDEN);
}

void AppGallery::_showIndex(int idx)
{
    if (!_viewer) return;
    _view_idx = idx;
    const int s = _slotOf(idx);
    if (s >= 0) {
        lv_image_set_src(_viewer_img, _slots[s].buf);
        lv_obj_add_flag(_viewer_loading, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_image_set_src(_viewer_img, empty_dsc());
        lv_label_set_text(_viewer_loading,
                          idx == _full_fail_idx ? "加载失败, 稍后自动重试" : "加载中...");
        lv_obj_clear_flag(_viewer_loading, LV_OBJ_FLAG_HIDDEN);
    }
    char buf[24];
    snprintf(buf, sizeof(buf), "%d / %d", idx + 1, (int)_items.size());
    lv_label_set_text(_viewer_idx, buf);
    _updateViewerMeta(idx);
}

void AppGallery::_step(int delta)
{
    const int n = (int)_items.size();
    if (!_viewer || n <= 1) return;
    const uint32_t now = GetHAL()->millis();
    if (now - _last_flip_ms < 250) return;   // 去重 (抖动/连点)
    _last_flip_ms = now;
    _last_dir = delta >= 0 ? 1 : -1;         // 记住行进方向, 预取优先
    _showIndex(((_view_idx + delta) % n + n) % n);
}

void AppGallery::_toggleChrome()
{
    if (!_viewer) return;
    _chrome = !_chrome;
    if (_viewer_top_r) {
        if (_chrome) lv_obj_clear_flag(_viewer_top_r, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(_viewer_top_r, LV_OBJ_FLAG_HIDDEN);
    }
    if (_viewer_meta) {
        if (_chrome && _view_has_meta) lv_obj_clear_flag(_viewer_meta, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(_viewer_meta, LV_OBJ_FLAG_HIDDEN);
    }
}

void AppGallery::_viewer_cb(lv_event_t* e)
{
    auto* self = static_cast<AppGallery*>(lv_event_get_user_data(e));
    lv_indev_t* indev = lv_indev_active();
    if (!self->_viewer || !indev) return;
    lv_point_t p;
    lv_indev_get_point(indev, &p);
    if (lv_event_get_code(e) == LV_EVENT_PRESSED) {
        self->_press = p;
        return;
    }
    const int dx = p.x - self->_press.x, dy = p.y - self->_press.y;
    if (self->_press.y > 650 && dy < -60) return;      // 底缘上拨: 交给 indev 级手势关全屏
    if (abs(dx) > 90 && abs(dx) > abs(dy) * 2) {        // 横滑翻页: 左滑 = 下一张
        self->_step(dx < 0 ? 1 : -1);
    } else if (abs(dx) < 24 && abs(dy) < 24) {          // 点按: 左右边缘翻页, 中间显隐
        if (p.x < EDGE_TAP) self->_step(-1);
        else if (p.x > FULL_W - EDGE_TAP) self->_step(1);
        else self->_toggleChrome();
    }
}

// ── 手势: 底缘上拨 (全屏页 = 关全屏, 网格页 = 回工具页) ─────────────────────
void AppGallery::_requestExitOnce()
{
    const uint32_t now = GetHAL()->millis();
    if (_last_exit_ms && now - _last_exit_ms < 500) return;   // GESTURE + RELEASED 双轨去重
    _last_exit_ms = now;
    _requestClose();
}

void AppGallery::_installSwipeGesture()
{
    _removeSwipeGesture();
    for (lv_indev_t* indev = lv_indev_get_next(nullptr); indev; indev = lv_indev_get_next(indev)) {
        if (lv_indev_get_type(indev) != LV_INDEV_TYPE_POINTER) continue;
        _gesture_ctx = new GlSwipeCtx{this, _alive};
        // 单回调收 PRESSED (记起点/全屏页是否开着/滚动位) + GESTURE (快滑) +
        // RELEASED (位移兜底慢滑; PRESSING 根本不达 indev 回调)
        lv_indev_add_event_cb(indev, [](lv_event_t* e) {
            auto* ctx = static_cast<GlSwipeCtx*>(lv_event_get_user_data(e));
            auto alive = ctx->alive.lock();
            if (!alive || !*alive) return;
            AppGallery* app = ctx->app;
            if (!app->_scr || lv_screen_active() != app->_scr) return;   // 前台守卫
            lv_indev_t* dev = static_cast<lv_indev_t*>(lv_event_get_target(e));
            const lv_event_code_t code = lv_event_get_code(e);
            lv_point_t p;
            if (code == LV_EVENT_PRESSED) {
                lv_indev_get_point(dev, &p);
                ctx->press_x = p.x;
                ctx->press_y = p.y;
                ctx->viewer_at_press = app->_viewer != nullptr;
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
            // 网格页滚动中也认上拨退出 (2026-12-29 用户指定: 照片多时列表滚动会吃掉
            // 上拨, 只能滚到列表末尾才退得出去; 对齐 app_news/app_calendar 无滚动守卫)
            auto* defer = new GlSwipeCtx{app, ctx->alive, 0, 0, ctx->viewer_at_press};
            lv_async_call([](void* u) {
                auto* c = static_cast<GlSwipeCtx*>(u);
                auto a = c->alive.lock();
                if (a && *a && c->app->_scr && lv_screen_active() == c->app->_scr) {
                    // 按下时全屏页开着 → 只关全屏页 (另一轨/对象级先关了也不会误退出 app)
                    if (c->viewer_at_press) c->app->_closeViewer();
                    else c->app->_requestExitOnce();
                }
                delete c;
            }, defer);
        }, LV_EVENT_ALL, _gesture_ctx);
        _gesture_indev = indev;
        break;
    }
}

void AppGallery::_removeSwipeGesture()
{
    if (_gesture_indev) {
        lv_indev_remove_event_cb_with_user_data(_gesture_indev, nullptr, _gesture_ctx);
        _gesture_indev = nullptr;
    }
    // ctx 不 free: 同 app_health/app_stocks 惯例 (几十字节/次)
}
