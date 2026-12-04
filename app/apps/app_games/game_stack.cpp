// game_stack — 堆塔 (car-dash games/stack 移植, 2026-12-03)
//
// 原版 Three.js 正交 3D + Cannon.js 物理 + Tween 特效; 移植=等距 2D canvas 直绘:
// 相机 (3,3,3) 真等轴投影 px=(x−z)·KX, py=(x+z)·KY+(cam_h−y)·KZ, 每块画顶/右
// (+x)/左(+z) 三个面 (凸四边形扫描线填充), 明暗 1.0/0.76/0.54 (原版 Lambert
// ambient 0.6+平行光近似); Cannon 碎块 → 世界对象 (重力下落 + 落面检测,
// oneapp stack.py 同款: 落到塔层/已停碎块顶面就地停驻叠在上面; 画家算法
// 遮挡 — sg<0 背面碎块先画被塔盖住, sg>0 前面碎块塔后按 y 升序画)。
//
// 玩法 (原版忠实): 方块沿 x/z 交替从 -10 扫到 +10 (8 格/秒, 扫出界=miss),
// 点屏幕落块; overlap 切块, 悬空部分生成碎块掉落; |Δ|<0.12 吸附=perfect
// (扩散圈+高音, 原版 ring 特效)。相机锚 cam_h=max(n−1,4) = 原版 camera-rise
// 同款 (开局塔在画面中部, 5 层后随塔上升)。
//
// 渲染分工 (设备性能): 塔身大 canvas 1280×656 RGB565 (1.68MB, malloc 自动落
// PSRAM — stocks 图表同款勿用 heap_caps SPIRAM cap) 只在落块/开局/进 tab 重绘;
// 移动块 320×240 ARGB 小 canvas 内容只在生成时画一次, 每 tick (30ms) 只
// set_pos (LVGL 自行合成, 勿整幅 invalidate 1.68MB/帧); 碎块画进塔身画布
// 动画完自删 (上限 6 个)。缓冲首次进 tab 才分配 (stocks 惰性同款)。
// 最佳层数存 NVS gm_stack_best。桌面调试 TAB5_GAMES_TAB=2 直落本页。
#include "app_games.h"

#include <mooncake_log.h>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cmath>
#include <algorithm>

#include "gmu.h"
#include "gm_audio.h"

static const char* TAG = "stack";

// ── 等轴投影 (S=64px/格 真等轴: KX=cos30·S KY=sin30·S KZ=S·sin35≈0.82S) ──
static constexpr float STK_KX     = 45.0f;
static constexpr float STK_KY     = 26.0f;
static constexpr float STK_KZ     = 52.0f;
static constexpr int   STK_CX     = 640;   // 塔基屏幕锚 x (画布坐标)
static constexpr int   STK_CY     = 230;   // 塔顶锚 y (含扫动 (x+z)·KY ±78 的余量)
static constexpr float STK_BOX    = 3.0f;  // 初始块尺寸 (格)
// 扫动 ±7 (原版 ±10 是它相机视野窄; 本投影下 ±7 保证出生点整块在页面内,
// z 对齐 ±3 时 x 向出生 px≈190/1090 仍可见)
static constexpr float STK_SWEEP0 = -7.0f;
static constexpr float STK_SWEEP1 = 7.0f;
static constexpr float STK_SPEED  = 8.0f;  // 格/秒 (原版 0.008/ms)
static constexpr float STK_PERFECT = 0.12f;
static constexpr float STK_GRAV    = 26.0f;  // 碎块重力 格/s² (oneapp 同款, 原版 cannon)
static constexpr float STK_LAND_MIN = 0.12f; // 碎块落上塔层的最小两轴重叠, 再小=没搭着

// 投影 (cam_h=相机锚定层高; ox/oy=canvas 原点的屏幕偏移, 大画布传 0)
static inline float stk_px(float x, float z, int ox)
{
    return STK_CX + (x - z) * STK_KX - ox;
}
static inline float stk_py(float x, float z, float y, float cam_h, int oy)
{
    return STK_CY + (x + z) * STK_KY + (cam_h - y) * STK_KZ - oy;
}

// ── 颜色: 原版 hsl(30+层×4, 100%, 50%) 色相阶梯 + 双面明暗 ──
static uint32_t stk_hsl(float h, float s, float l)
{
    const float c = (1 - fabsf(2 * l - 1)) * s;
    const float hp = h / 60.0f;
    const float x = c * (1 - fabsf(fmodf(hp, 2) - 1));
    float r = 0, g = 0, b = 0;
    if (hp < 1)       { r = c; g = x; }
    else if (hp < 2)  { r = x; g = c; }
    else if (hp < 3)  { g = c; b = x; }
    else if (hp < 4)  { g = x; b = c; }
    else if (hp < 5)  { r = x; b = c; }
    else              { r = c; b = x; }
    const float m = l - c / 2;
    auto ch = [&](float v) {
        int i = (int)((v + m) * 255 + 0.5f);
        return i < 0 ? 0 : (i > 255 ? 255 : i);
    };
    return ((uint32_t)ch(r) << 16) | ((uint32_t)ch(g) << 8) | (uint32_t)ch(b);
}

static inline uint32_t stk_shade(uint32_t rgb, float f)
{
    auto ch = [&](uint32_t v) {
        int i = (int)((v & 0xFF) * f + 0.5f);
        return i > 255 ? 255 : i;
    };
    return (ch(rgb >> 16) << 16) | (ch(rgb >> 8) << 8) | ch(rgb);
}

static inline uint16_t stk_rgb565(uint32_t rgb)
{
    return (uint16_t)(((rgb >> 8) & 0xF800) | ((rgb >> 5) & 0x07E0) | ((rgb >> 3) & 0x001F));
}

static uint32_t stk_layer_rgb(int li)
{
    return stk_hsl(fmodf(30.0f + li * 4.0f, 360.0f), 1.0f, 0.5f);
}

// ── 凸四边形扫描线填充 (RGB565 直写 / ARGB8888 直写; 出界裁剪) ──
static void stk_fill_quad(uint8_t* buf, int bw, int bh, int bpp,
                          const float px[4], const float py[4], uint32_t argb)
{
    float fy0 = py[0], fy1 = py[0];
    for (int i = 1; i < 4; i++) {
        if (py[i] < fy0) fy0 = py[i];
        if (py[i] > fy1) fy1 = py[i];
    }
    int y0 = (int)ceilf(fy0), y1 = (int)floorf(fy1);
    if (y0 < 0) y0 = 0;
    if (y1 > bh - 1) y1 = bh - 1;
    if (y0 > y1) return;
    const uint16_t c16 = stk_rgb565(argb);
    for (int y = y0; y <= y1; y++) {
        float xa = 0, xb = 0;
        bool hit = false;
        for (int e = 0; e < 4; e++) {
            const int e2 = (e + 1) & 3;
            const float ey0 = py[e], ey1 = py[e2];
            if ((ey0 <= y && ey1 > y) || (ey1 <= y && ey0 > y)) {
                const float t = (y - ey0) / (ey1 - ey0);
                const float x = px[e] + t * (px[e2] - px[e]);
                if (!hit) { xa = xb = x; hit = true; }
                else if (x < xa) xa = x;
                else if (x > xb) xb = x;
            }
        }
        if (!hit) continue;
        int ix0 = (int)ceilf(xa), ix1 = (int)floorf(xb);
        if (ix0 < 0) ix0 = 0;
        if (ix1 > bw - 1) ix1 = bw - 1;
        if (bpp == 2) {
            uint16_t* row = (uint16_t*)buf + (size_t)y * bw;
            for (int x = ix0; x <= ix1; x++) row[x] = c16;
        } else {
            // ARGB8888 必须补满 alpha 字节: stk_layer_rgb 是 0x00RRGGBB, alpha=0
            // = 全透明 (真机严格按 alpha 混合, 移动块/碎块会整个隐形; 模拟器
            // 渲染宽松看不出来)。面外像素 memset 0 保持透明。
            uint32_t* row = (uint32_t*)buf + (size_t)y * bw;
            const uint32_t px_argb = argb | 0xFF000000u;
            for (int x = ix0; x <= ix1; x++) row[x] = px_argb;
        }
    }
}

// ── 画一个箱体三面 (自下而上的塔身绘制顺序由调用方保证遮挡正确) ──
static void stk_draw_box(uint8_t* buf, int bw, int bh, int bpp,
                         float cam_h, int ox, int oy,
                         float cx, float cz, float w, float d,
                         float y0, float y1, uint32_t rgb)
{
    const float x0 = cx - w / 2, x1 = cx + w / 2;
    const float z0 = cz - d / 2, z1 = cz + d / 2;
    // 右面 (+x 平面, 中亮) / 左面 (+z 平面, 最暗) / 顶面 (最亮)
    {
        const float pxa[4] = {stk_px(x1, z0, ox), stk_px(x1, z0, ox),
                              stk_px(x1, z1, ox), stk_px(x1, z1, ox)};
        const float pya[4] = {stk_py(x1, z0, y0, cam_h, oy), stk_py(x1, z0, y1, cam_h, oy),
                              stk_py(x1, z1, y1, cam_h, oy), stk_py(x1, z1, y0, cam_h, oy)};
        stk_fill_quad(buf, bw, bh, bpp, pxa, pya, stk_shade(rgb, 0.76f));
    }
    {
        const float pxa[4] = {stk_px(x0, z1, ox), stk_px(x1, z1, ox),
                              stk_px(x1, z1, ox), stk_px(x0, z1, ox)};
        const float pya[4] = {stk_py(x0, z1, y0, cam_h, oy), stk_py(x1, z1, y0, cam_h, oy),
                              stk_py(x1, z1, y1, cam_h, oy), stk_py(x0, z1, y1, cam_h, oy)};
        stk_fill_quad(buf, bw, bh, bpp, pxa, pya, stk_shade(rgb, 0.54f));
    }
    {
        const float pxa[4] = {stk_px(x0, z0, ox), stk_px(x1, z0, ox),
                              stk_px(x1, z1, ox), stk_px(x0, z1, ox)};
        const float pya[4] = {stk_py(x0, z0, y1, cam_h, oy), stk_py(x1, z0, y1, cam_h, oy),
                              stk_py(x1, z1, y1, cam_h, oy), stk_py(x0, z1, y1, cam_h, oy)};
        stk_fill_quad(buf, bw, bh, bpp, pxa, pya, rgb);
    }
}

// ── 动画回调 (静态, var=对象) ──
static void _stk_ring_cb(void* var, int32_t v)
{
    lv_obj_t* r = (lv_obj_t*)var;
    if (!r) return;
    const int s = 120 + v * 16 / 10;   // 120→280
    lv_obj_set_size(r, s, s);
    lv_obj_set_style_opa(r, (lv_opa_t)(255 - v * 255 / 100), 0);
}

// ════════════════════════════════════════════════════════════════════════════
//  页面骨架
// ════════════════════════════════════════════════════════════════════════════
void AppGames::_buildStackPage()
{
    lv_obj_t* pg = _pages[2];
    if (!pg) return;

    _stk_new_btn = gmu::action_btn(pg, "重开", SCREEN_W - 24 - 120, 6, 120, 44, _stkNewCb, this);
    _stk_score_lbl = gmu::soft_label(pg, "", 24, 16, C_TEXT());
    if (_stk_score_lbl) lv_obj_set_style_text_font(_stk_score_lbl, gmu::zh30(), 0);

    _stk_hint_lbl = lv_label_create(pg);
    if (_stk_hint_lbl) {
        lv_label_set_text(_stk_hint_lbl, "点屏幕开始 · 方块对齐塔顶落下, 露出的会掉");
        lv_obj_set_style_text_font(_stk_hint_lbl, gmu::zh20(), 0);
        lv_obj_set_style_text_color(_stk_hint_lbl, lv_color_hex(C_SOFT()), 0);
        lv_obj_align(_stk_hint_lbl, LV_ALIGN_TOP_MID, 0, 340);
    }

    // 整页按下=开始/落块 (PRESSED 比 CLICKED 时序准); 底缘 y>645 留给上拨退出。
    // 画布上也挂同一 cb (canvas 建得比页晚且不透明, 挂页挂画布双保险, 命中其一)
    lv_obj_add_flag(pg, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(pg, _stkTapCb, LV_EVENT_PRESSED, this);

    _stk_best = _nvsInt("gm_stack_best");
    _stk_state = 0;
    _stk_n = 0;
    _stkRefreshScore();
}

// 首次进 tab 分配画布缓冲 + 待机预览 (stocks 图表惰性同款)
void AppGames::_stkEnsure()
{
    if (_stk_canvas || !_pages[2]) return;

    // 大块: 设备端 SPIRAM_USE_MALLOC=y, malloc 自动落 PSRAM; 勿用
    // heap_caps_malloc(MALLOC_CAP_SPIRAM) (SPIRAM_USE_CAPS_ALLOC 不进
    // malloc 会被 LVGL 拒, stocks 图表结论)
    _stk_canvas_buf = (uint16_t*)malloc((size_t)SCREEN_W * (SCREEN_H - TAB_H) * 2);
    if (_stk_canvas_buf) {
        _stk_canvas = lv_canvas_create(_pages[2]);
        if (_stk_canvas) {
            lv_canvas_set_buffer(_stk_canvas, _stk_canvas_buf, SCREEN_W, SCREEN_H - TAB_H,
                                 LV_COLOR_FORMAT_RGB565);
            lv_obj_set_pos(_stk_canvas, 0, 0);
        } else {
            free(_stk_canvas_buf);
            _stk_canvas_buf = nullptr;
        }
    } else {
        mclog::tagWarn(TAG, "tower canvas alloc failed (1.7MB)");
    }

    _stk_mv_buf = (uint32_t*)malloc((size_t)STK_MV_W * STK_MV_H * 4);
    if (_stk_mv_buf) {
        _stk_mv_canvas = lv_canvas_create(_pages[2]);
        if (_stk_mv_canvas) {
            lv_canvas_set_buffer(_stk_mv_canvas, _stk_mv_buf, STK_MV_W, STK_MV_H,
                                 LV_COLOR_FORMAT_ARGB8888);
            // 移动块也要能接点按 (canvas 建在页之后, 命中测试轮不到页)
            lv_obj_add_flag(_stk_mv_canvas, LV_OBJ_FLAG_CLICKABLE);
            lv_obj_add_event_cb(_stk_mv_canvas, _stkTapCb, LV_EVENT_PRESSED, this);
            lv_obj_add_flag(_stk_mv_canvas, LV_OBJ_FLAG_HIDDEN);
        } else {
            free(_stk_mv_buf);
            _stk_mv_buf = nullptr;
        }
    }

    // 塔身画布也可点 (同上; 画布不透明整页大, 是主要命中对象)
    if (_stk_canvas) {
        lv_obj_add_flag(_stk_canvas, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(_stk_canvas, _stkTapCb, LV_EVENT_PRESSED, this);
    }

    // 头件 (分数/提示/重开) 建得比 canvas 早 = 被 z 序压在不透明画布底下
    // (stocks 图表同款坑: 标签必须建在 canvas 之后 → 这里 move_foreground 拉回顶层)
    if (_stk_score_lbl) lv_obj_move_foreground(_stk_score_lbl);
    if (_stk_hint_lbl) lv_obj_move_foreground(_stk_hint_lbl);
    if (_stk_new_btn) lv_obj_move_foreground(_stk_new_btn);

    _stkResetIdle();
}

void AppGames::_stkResetIdle()
{
    _stk_n = 1;
    _stk_x[0] = 0;
    _stk_z[0] = 0;
    _stk_w[0] = STK_BOX;
    _stk_d[0] = STK_BOX;
    _stk_dir[0] = 1;   // 哨兵: 首个移动块 = 1−1 = 0 (x 轴, 原版 init 同款)
    _stk_score = 0;
    _stk_cam = 4.0f;
    _stk_mv_li = -1;
    _stk_pieces.clear();   // 清上一局碎块 (停驻的画回场景=残留旧塔)
    if (_stk_hint_lbl) lv_obj_clear_flag(_stk_hint_lbl, LV_OBJ_FLAG_HIDDEN);
    if (_stk_mv_canvas) lv_obj_add_flag(_stk_mv_canvas, LV_OBJ_FLAG_HIDDEN);
    _stkRefreshScore();
    _stkRedrawTower();
}

void AppGames::_stkRefreshScore()
{
    if (!_stk_score_lbl) return;
    const int best = std::max(_stk_best, _stk_score);
    char buf[48];
    snprintf(buf, sizeof(buf), "分数 %d · 最佳 %d", _stk_score, best);
    lv_label_set_text(_stk_score_lbl, buf);
}

// ════════════════════════════════════════════════════════════════════════════
//  输入
// ════════════════════════════════════════════════════════════════════════════
void AppGames::_stkTapCb(lv_event_t* e)
{
    auto* self = static_cast<AppGames*>(lv_event_get_user_data(e));
    if (!self || !self->_scr) return;
    if (self->_modalOpen()) return;
    lv_indev_t* indev = lv_indev_get_act();
    if (indev) {
        lv_point_t p;
        lv_indev_get_point(indev, &p);
        if (p.y > 645) return;   // 底缘留给上拨退出手势 (lottery 同款)
    }
    self->_stkTap();
}

void AppGames::_stkTap()
{
    if (_stk_state == 1) {
        _stkPlace();
        return;
    }
    _stkStart();   // 0 待开始 / 2 已结束 → (重)开局
}

void AppGames::_stkNewCb(lv_event_t* e)
{
    auto* self = static_cast<AppGames*>(lv_event_get_user_data(e));
    if (!self || !self->_scr) return;
    if (self->_stk_state == 1 && self->_stk_score > 0) {
        char body[64];
        snprintf(body, sizeof(body), "当前 %d 层, 重开将清零", self->_stk_score);
        self->_showModal("重开?", body, "重开", "继续玩",
                         [self]() { self->_stkStart(); });
    } else {
        self->_stkStart();
    }
}

// ════════════════════════════════════════════════════════════════════════════
//  开局 / 落块 / miss
// ════════════════════════════════════════════════════════════════════════════
void AppGames::_stkStart()
{
    _stkEnsure();
    _stkKillAnims();
    _stkResetIdle();
    _stk_state = 1;
    if (_stk_hint_lbl) lv_obj_add_flag(_stk_hint_lbl, LV_OBJ_FLAG_HIDDEN);
    _stkSpawnMoving();
    _stk_last_ms = gmu::mono_ms();
    mclog::tagInfo(TAG, "game start (best {})", _stk_best);
}

void AppGames::_stkSpawnMoving()
{
    if (_stk_n + 1 > STK_MAX_LAYERS) return;   // 层数封顶兜底 (实际到不了)
    const int top = _stk_n - 1;
    const int li = _stk_n;
    _stk_w[li] = _stk_w[top];
    _stk_d[li] = _stk_d[top];
    _stk_dir[li] = (uint8_t)(1 - _stk_dir[top]);
    if (_stk_dir[li] == 0) {   // 沿 x 扫: z 对齐已放块, x 从左界出发 (原版同款)
        _stk_x[li] = STK_SWEEP0;
        _stk_z[li] = _stk_z[top];
    } else {                   // 沿 z 扫: x 对齐, z 从左界出发
        _stk_z[li] = STK_SWEEP0;
        _stk_x[li] = _stk_x[top];
    }
    _stk_n++;
    _stk_mv_li = li;
    _stkMvDraw(li);
    if (_stk_mv_canvas) {
        lv_obj_clear_flag(_stk_mv_canvas, LV_OBJ_FLAG_HIDDEN);
        _stkMvPlace(li);
        int ox = 0, oy = 0;
        _stkMvLayout(li, ox, oy);
        mclog::tagInfo(TAG, "mv spawn li={} axis={} ox={} oy={}", li, _stk_dir[li], ox, oy);
    }
}

void AppGames::_stkPlace()
{
    if (_stk_n < 2) return;
    const int top = _stk_n - 1, prev = top - 1;
    const int axis = _stk_dir[top];   // 0=x 1=z
    const float size = axis ? _stk_d[top] : _stk_w[top];
    const float cur  = axis ? _stk_z[top] : _stk_x[top];
    const float ref  = axis ? _stk_z[prev] : _stk_x[prev];
    float delta = cur - ref;
    const float overlap = size - fabsf(delta);
    if (overlap <= 0) {
        _stkMiss();
        return;
    }

    const bool perfect = fabsf(delta) < STK_PERFECT;
    if (perfect) delta = 0;

    // 切块 (原版 cutBox: 宽/深收到 overlap, 中心回移 Δ/2); 顶层转为已放置,
    // 塔身重绘可包含它 (移动块身份解除)
    _stk_mv_li = -1;
    if (axis == 0) {
        _stk_w[top] = overlap;
        _stk_x[top] -= delta / 2;
    } else {
        _stk_d[top] = overlap;
        _stk_z[top] -= delta / 2;
    }

    // 悬空部分 → 碎块 (世界对象, 重力下落; 下方有塔层/已停碎块托着就地停住
    // 叠在上面, 见 _stkLand)。sg: 按晚了 +1 在塔前, 按早了 -1 在塔背 (渲染让塔盖住)
    const float osz = fabsf(delta);
    if (osz > 0.02f) {
        const float shift = (overlap / 2 + osz / 2) * (delta > 0 ? 1.0f : -1.0f);
        float pcx = _stk_x[top], pcz = _stk_z[top], pw = _stk_w[top], pd = _stk_d[top];
        if (axis == 0) { pcx += shift; pw = osz; }
        else           { pcz += shift; pd = osz; }
        if (_stk_pieces.size() < 40)
            _stk_pieces.push_back({pcx, (float)top + 0.5f, pcz, pw, pd, top,
                                   delta > 0 ? 1.0f : -1.0f, false, 0.0f});
    }

    _stk_score++;
    if (perfect) {
        gm_audio::tone(1318.5f, 0.09);
        _stkRingAt(top);
    } else {
        gm_audio::tone(260.0f + (_stk_n % 12) * 34.0f, 0.10);   // 原版音阶, 每 12 层回卷
    }

    mclog::tagInfo(TAG, "place #{} delta={:.2f} overlap={:.2f}{}", _stk_score, delta,
                   overlap, perfect ? " (perfect)" : "");

    _stkRedrawTower();   // 含刚切的顶层
    _stkSpawnMoving();
    _stkRefreshScore();
}

void AppGames::_stkMiss()
{
    if (_stk_state != 1) return;
    _stk_state = 2;
    gm_audio::tone(180.0f, 0.3);
    const int top = _stk_n - 1;
    if (top >= 1) {
        // 整块变碎块坠落 (sg 按滑过方向: 滑过塔顶=塔前, 放太早=塔背)
        const int axis = _stk_dir[top];
        const float cur = axis ? _stk_z[top] : _stk_x[top];
        const float ref = axis ? _stk_z[top - 1] : _stk_x[top - 1];
        if (_stk_pieces.size() < 40)
            _stk_pieces.push_back({_stk_x[top], (float)top + 0.5f, _stk_z[top],
                                   _stk_w[top], _stk_d[top], top,
                                   cur >= ref ? 1.0f : -1.0f, false, 0.0f});
    }
    _stk_mv_li = -1;
    _stk_n--;   // 失败块整体坠落, 从堆栈摘除 (原版 scene.remove 同款)
    if (_stk_mv_canvas) lv_obj_add_flag(_stk_mv_canvas, LV_OBJ_FLAG_HIDDEN);

    const bool is_best = _stk_score > _stk_best;
    if (is_best) _nvsSet("gm_stack_best", _stk_score);
    _stk_best = std::max(_stk_best, _stk_score);
    _stkRefreshScore();

    char body[96];
    snprintf(body, sizeof(body), "叠了 %d 层 · 最佳 %d%s", _stk_score, _stk_best,
             is_best ? " · 新纪录!" : "");
    mclog::tagInfo(TAG, "miss: score={} best={}", _stk_score, _stk_best);
    _showModal(is_best ? "新纪录!" : "塌了", body, "再来一局", "继续看看",
               [this]() { this->_stkStart(); });
}

// ════════════════════════════════════════════════════════════════════════════
//  渲染
// ════════════════════════════════════════════════════════════════════════════
float AppGames::_stkCamH()
{
    return _stk_cam;
}

float AppGames::_stkCamTarget()
{
    return (float)std::max(_stk_n - 1, 4);   // 开局锚 4 层高, 5 层起随塔升 (原版 camera-rise)
}

void AppGames::_stkMvLayout(int li, int& ox, int& oy)
{
    const float cam_h = _stkCamH();
    const float px = STK_CX + (_stk_x[li] - _stk_z[li]) * STK_KX;
    const float py = STK_CY + (_stk_x[li] + _stk_z[li]) * STK_KY +
                     (cam_h - (li + 0.5f)) * STK_KZ;
    ox = (int)lroundf(px) - STK_MV_W / 2;
    oy = (int)lroundf(py) - STK_MV_H / 2;
}

void AppGames::_stkMvDraw(int li)
{
    if (!_stk_mv_buf) return;
    int ox = 0, oy = 0;
    _stkMvLayout(li, ox, oy);
    memset(_stk_mv_buf, 0, (size_t)STK_MV_W * STK_MV_H * 4);
    stk_draw_box((uint8_t*)_stk_mv_buf, STK_MV_W, STK_MV_H, 4, _stkCamH(), ox, oy,
                 _stk_x[li], _stk_z[li], _stk_w[li], _stk_d[li],
                 (float)li, (float)li + 1, stk_layer_rgb(li));
    if (_stk_mv_canvas) lv_obj_invalidate(_stk_mv_canvas);
}

void AppGames::_stkMvPlace(int li)
{
    if (!_stk_mv_canvas) return;
    int ox = 0, oy = 0;
    _stkMvLayout(li, ox, oy);
    lv_obj_set_pos(_stk_mv_canvas, ox, oy);
}

void AppGames::_stkRedrawTower()
{
    if (!_stk_canvas_buf) return;
    const int bw = SCREEN_W, bh = SCREEN_H - TAB_H;
    const float cam_h = _stkCamH();
    const uint32_t bg = C_BG();

    const uint16_t bg16 = stk_rgb565(bg);
    for (int y = 0; y < bh; y++) {
        uint16_t* row = _stk_canvas_buf + (size_t)y * bw;
        for (int x = 0; x < bw; x++) row[x] = bg16;
    }

    // 碎块绘制 (等距画家算法, oneapp _stack_scene 同款):
    //   还在掉的背面碎块 (sg<0) 先画 → 塔盖住它们; 停在塔层上的背面碎块跟着
    //   踩着的那层后面画 (被上层遮挡); 前面碎块 (sg>0) 塔后按 y 升序画 (碎块叠碎块)
    auto draw_piece = [&](const StkPiece& p) {
        const float pyc = STK_CY + (p.x + p.z) * STK_KY + (cam_h - p.y) * STK_KZ;
        if (pyc > bh + 220 || pyc < -220) return;   // 粗剪枝
        stk_draw_box((uint8_t*)_stk_canvas_buf, bw, bh, 2, cam_h, 0, 0,
                     p.x, p.z, p.w, p.d, p.y - 0.5f, p.y + 0.5f, stk_layer_rgb(p.li));
    };

    if (_stk_n > 0 || !_stk_pieces.empty()) {
        // 地面投影: 底块足迹外扩 0.45 格, 底色暗化 (原版无, 视觉落地用)
        if (_stk_n > 0) {
            const float e = 0.45f;
            const float x0 = _stk_x[0] - _stk_w[0] / 2 - e, x1 = _stk_x[0] + _stk_w[0] / 2 + e;
            const float z0 = _stk_z[0] - _stk_d[0] / 2 - e, z1 = _stk_z[0] + _stk_d[0] / 2 + e;
            const float pxq[4] = {stk_px(x0, z0, 0), stk_px(x1, z0, 0),
                                  stk_px(x1, z1, 0), stk_px(x0, z1, 0)};
            const float pyq[4] = {stk_py(x0, z0, 0, cam_h, 0), stk_py(x1, z0, 0, cam_h, 0),
                                  stk_py(x1, z1, 0, cam_h, 0), stk_py(x0, z1, 0, cam_h, 0)};
            stk_fill_quad((uint8_t*)_stk_canvas_buf, bw, bh, 2, pxq, pyq, stk_shade(bg, 0.72f));
        }

        for (const auto& p : _stk_pieces)
            if (p.sg < 0 && !p.rest) draw_piece(p);

        // 塔身自下而上 (上层后画=正确遮挡); 粗剪枝出画布的层。
        // 移动块 (mv_li) 不烘进塔身: 它由 mv 小画布负责渲染, 烘进来会随相机
        // 滑动逐帧改位置并冻结出「幽灵方块」
        const int n_draw = (_stk_mv_li >= 0 && _stk_mv_li < _stk_n) ? _stk_mv_li : _stk_n;
        for (int li = 0; li < n_draw; li++) {
            const float pyc = STK_CY + (_stk_x[li] + _stk_z[li]) * STK_KY +
                              (cam_h - (li + 0.5f)) * STK_KZ;
            if (pyc > bh + 220 || pyc < -220) continue;
            stk_draw_box((uint8_t*)_stk_canvas_buf, bw, bh, 2, cam_h, 0, 0,
                         _stk_x[li], _stk_z[li], _stk_w[li], _stk_d[li],
                         (float)li, (float)li + 1, stk_layer_rgb(li));
            // 停在第 li 层顶面上的背面碎块 (底面=li+1 → key=round(y−1.5)=li):
            // 画完踩着的那层再画, 仍会被更上面的塔层遮挡
            for (const auto& p : _stk_pieces) {
                if (p.rest && p.sg < 0 && (int)lroundf(p.y - 1.5f) == li) draw_piece(p);
            }
        }
        for (const auto& p : _stk_pieces) {   // 支撑层已滚出视野的背面停驻碎块
            if (p.rest && p.sg < 0) {
                const int k = (int)lroundf(p.y - 1.5f);
                if (k < 0 || k >= n_draw) draw_piece(p);
            }
        }
        // 前面碎块: 低的先画 (碎块叠碎块)
        StkPiece* front[48];
        int nf = 0;
        for (auto& p : _stk_pieces)
            if (p.sg >= 0 && nf < 48) front[nf++] = &p;
        std::stable_sort(front, front + nf,
                         [](const StkPiece* a, const StkPiece* b) { return a->y < b->y; });
        for (int k = 0; k < nf; k++) draw_piece(*front[k]);
    }
    lv_obj_invalidate(_stk_canvas);
}

// ════════════════════════════════════════════════════════════════════════════
//  碎块坠落 / perfect 圈
// ════════════════════════════════════════════════════════════════════════════
// ── 碎块落面检测 (oneapp stack.py _land 同款 + 重心支撑规则): 这一步
// (底面 y0−0.5 → y−0.5) 跨过下方塔层顶面 / 已停碎块顶面, 且两轴重叠 ≥
// LAND_MIN、碎块重心落在支撑面范围内 = 搭着 → 就地停住叠在上面; 取跨过
// 的最高那个面。只擦个边 / 悬空超出支撑太多 = 翻倒, 继续掉。
bool AppGames::_stkLand(StkPiece& p, float y0)
{
    const float b0 = y0 - 0.5f, b1 = p.y - 0.5f;   // 步前/步后底面高度
    const float x0 = p.x - p.w / 2, x1 = p.x + p.w / 2;
    const float z0 = p.z - p.d / 2, z1 = p.z + p.d / 2;
    auto hit = [&](float cx, float cw, float cz, float cd, float top) {
        if (top > b0 + 1e-9f || top <= b1 + 1e-9f) return false;   // 这步没跨过该面
        if (std::min(x1, cx + cw / 2) - std::max(x0, cx - cw / 2) < STK_LAND_MIN) return false;
        if (std::min(z1, cz + cd / 2) - std::max(z0, cz - cd / 2) < STK_LAND_MIN) return false;
        // 重心必须落在支撑面范围内: 悬空超出支撑太多会翻倒 → 不算搭着, 继续掉
        // (用户规则 2026-12-04; 刚体在支撑面上的翻倒判据=重心投影出界)
        if (p.x < cx - cw / 2 || p.x > cx + cw / 2) return false;
        return p.z >= cz - cd / 2 && p.z <= cz + cd / 2;
    };
    float best = 0;
    bool found = false;
    const int i0 = std::max(0, (int)b1 - 2), i1 = std::min(_stk_n, (int)b0 + 2);
    for (int i = i0; i < i1; i++) {   // 升序扫: 后命中=更高的面
        if (hit(_stk_x[i], _stk_w[i], _stk_z[i], _stk_d[i], (float)i + 1)) {
            best = (float)i + 1;
            found = true;
        }
    }
    for (auto& q : _stk_pieces) {
        if (&q != &p && q.rest && hit(q.x, q.w, q.z, q.d, q.y + 0.5f)) {
            best = std::max(best, q.y + 0.5f);
            found = true;
        }
    }
    if (!found) return false;
    p.y = best + 0.5f;
    p.vy = 0;
    p.rest = true;
    return true;
}

void AppGames::_stkRingAt(int li)
{
    if (_stk_ring) {
        lv_anim_delete(_stk_ring, nullptr);
        lv_obj_delete(_stk_ring);
        _stk_ring = nullptr;
    }
    if (!_pages[2] || li < 0 || li >= _stk_n) return;
    lv_obj_t* r = lv_obj_create(_pages[2]);
    if (!r) return;
    const float cam_h = _stkCamH();
    const float px = STK_CX + (_stk_x[li] - _stk_z[li]) * STK_KX;
    const float py = STK_CY + (_stk_x[li] + _stk_z[li]) * STK_KY +
                     (cam_h - (li + 0.5f)) * STK_KZ;
    const int w0 = 120;
    lv_obj_set_size(r, w0, w0);
    lv_obj_set_pos(r, (int)px - w0 / 2, (int)py - w0 / 2);
    lv_obj_set_style_radius(r, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(r, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(r, 5, 0);
    lv_obj_set_style_border_color(r, lv_color_hex(C_ACC()), 0);
    lv_obj_clear_flag(r, LV_OBJ_FLAG_CLICKABLE);
    _stk_ring = r;

    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, r);
    lv_anim_set_exec_cb(&a, _stk_ring_cb);
    lv_anim_set_values(&a, 0, 100);
    lv_anim_set_time(&a, 500);
    lv_anim_set_user_data(&a, this);
    lv_anim_set_ready_cb(&a, _stkRingDoneCb);
    lv_anim_start(&a);
}

void AppGames::_stkRingDoneCb(lv_anim_t* a)
{
    auto* self = static_cast<AppGames*>(lv_anim_get_user_data(a));
    lv_obj_t* r = (lv_obj_t*)a->var;
    if (self && r) self->_stkRingDone(r);
}

void AppGames::_stkRingDone(lv_obj_t* r)
{
    if (_stk_ring == r) _stk_ring = nullptr;
    lv_obj_delete(r);
}

// ════════════════════════════════════════════════════════════════════════════
//  tick (30ms: 只推进扫动 + set_pos; 塔身/碎块动画各走各的)
// ════════════════════════════════════════════════════════════════════════════
void AppGames::_stkTickCb(lv_timer_t* t)
{
    auto* self = static_cast<AppGames*>(lv_timer_get_user_data(t));
    if (!self || !self->_scr) return;
    if (self->_tab != 2) {
        self->_stk_last_ms = gmu::mono_ms();   // 离台挂起, 回台无大跳
        return;
    }
    const int64_t now = gmu::mono_ms();
    float dt = (now - self->_stk_last_ms) / 1000.0f;
    self->_stk_last_ms = now;
    if (dt <= 0) return;
    if (dt > 0.12f) dt = 0.12f;   // 防卡顿大跳穿帮

    // 碎块物理 (进行中/结束态都跑 — oneapp 结束后先看方块掉下去; 落到塔层/
    // 已停碎块顶面就地停驻叠在上面, 出视野才丢)。有碎块在动 → 每帧重绘塔身
    bool falling = false;
    const int bh = SCREEN_H - TAB_H;
    for (size_t k = 0; k < self->_stk_pieces.size();) {
        StkPiece& p = self->_stk_pieces[k];
        const float pyc = STK_CY + (p.x + p.z) * STK_KY + (self->_stk_cam - p.y) * STK_KZ;
        if (pyc > bh + 320) {   // 掉出/滚出画布下方 → 丢弃
            self->_stk_pieces.erase(self->_stk_pieces.begin() + k);
            falling = true;     // 场景少了一块, 重绘
            continue;
        }
        if (p.rest) {
            ++k;
            continue;
        }
        falling = true;
        const float y0 = p.y;
        p.vy -= STK_GRAV * dt;
        p.y += p.vy * dt;
        self->_stkLand(p, y0);
        ++k;
    }

    const int top = self->_stk_n - 1;
    if (self->_stk_state == 1 && !self->_modalOpen() && top >= 1) {
        if (self->_stk_dir[top] == 0) {
            self->_stk_x[top] += STK_SPEED * dt;
            if (self->_stk_x[top] > STK_SWEEP1) {
                self->_stkMiss();       // 整块变碎块 (n 已摘除, state=2)
                self->_stkRedrawTower();
                return;                 // top 已过期, 不再挪 mv
            }
        } else {
            self->_stk_z[top] += STK_SPEED * dt;
            if (self->_stk_z[top] > STK_SWEEP1) {
                self->_stkMiss();
                self->_stkRedrawTower();
                return;
            }
        }
        // 相机平滑上升 (原版 camera.position.y += speed 同款线性滑; 旧硬跳版整塔
        // 瞬移 52px)。滑动期逐帧重绘塔身+移动块跟移; ε 收敛防浮点永动重绘
        const float tgt = self->_stkCamTarget();
        if (fabsf(tgt - self->_stk_cam) > 0.01f) {
            const float step = STK_SPEED * dt;
            const float d = tgt - self->_stk_cam;
            self->_stk_cam = (fabsf(d) <= step) ? tgt : self->_stk_cam + (d > 0 ? step : -step);
            falling = true;
        }
        if (top >= 1) self->_stkMvPlace(top);
    }
    if (falling) self->_stkRedrawTower();
}

// ════════════════════════════════════════════════════════════════════════════
//  拆卸 (失焦 teardown / onClose 共用; 动画对象与堆缓冲必须显式回收)
// ════════════════════════════════════════════════════════════════════════════
void AppGames::_stkKillAnims()
{
    if (_stk_ring) {
        lv_anim_delete(_stk_ring, nullptr);
        lv_obj_delete(_stk_ring);
        _stk_ring = nullptr;
    }
}

void AppGames::_stkTeardown()
{
    _stkKillAnims();
    if (_stk_mv_canvas) {
        lv_obj_delete(_stk_mv_canvas);
        _stk_mv_canvas = nullptr;
    }
    if (_stk_canvas) {
        lv_obj_delete(_stk_canvas);
        _stk_canvas = nullptr;
    }
    if (_stk_mv_buf) {
        free(_stk_mv_buf);
        _stk_mv_buf = nullptr;
    }
    if (_stk_canvas_buf) {
        free(_stk_canvas_buf);
        _stk_canvas_buf = nullptr;
    }
    _stk_score_lbl = _stk_hint_lbl = _stk_new_btn = nullptr;
    _stk_state = 0;
    _stk_n = 0;
    _stk_mv_li = -1;
    _stk_pieces.clear();
}
