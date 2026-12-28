/*
 * AppHermes — Hermes Gadget 客户端实现 (hermes-gadget.v1)。
 *
 * 详见 app_hermes.h。严格遵守 Tab5 固件铁律:
 *   - 运行期线程一律走 GetHAL()->tryRunDetached(..., >=16KB PSRAM 栈), 检查返回值;
 *   - worker 只捕获 std::shared_ptr<Shared>, 绝不捕获裸 this;
 *   - 音频输入只走 xiaozhi_set_input_tap (16kHz mono PCM16, 自动暂停唤醒词);
 *   - 音频输出只走 xiaozhi_codec_write (24kHz mono PCM16, 独立扬声器单写线程);
 *   - JSON DOM 走 PsramJson::parse(..., nullptr, false) 不抛异常、不搅内部堆;
 *   - 所有中文字体走 zh_font_{lg,md,sm}(), 亮底按钮字走 theme::ink_on();
 *   - mclog 统一用 fmt {} 占位符; 弹窗关闭走 lv_obj_delete_async 防回调自删崩溃。
 */
#include "app_hermes.h"
#include "hermes_crypto.h"
#include "hermes_ws.h"
#include "../utils/psram_json.h"
#include "../utils/psram_static.h"
#include "../utils/rgb565_fetch.h"
#include <hal/hal.h>
#include <mooncake_log.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#ifndef PLATFORM_BUILD_DESKTOP
#include <cbin_font.h>
#include <esp_heap_caps.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <xiaozhi_ctl.h>
#include "../utils/assets/assets_partition.h"
#endif

static const char* TAG = "hermes";

// GADGET_ACCESS_TOKEN 编译期兜底 (secrets.h 本地 gitignored, 同 app_stocks 约定;
// NVS hermes_tok 优先)。2026-12-06 起 hub 门禁必查, 缺 token = hello 被拒 bad_token。
#if __has_include("secrets.h")
#include "secrets.h"
#endif
#ifndef HERMES_GADGET_TOKEN
#define HERMES_GADGET_TOKEN ""
#endif

// 2026-12-06 定版: 统一走 wss://www.apisz.top/gadget (ECS Caddy TLS → frp → Pi 8765),
// 家里也一样免随网络切换 (对齐 CardputerZero czconfig)。
static constexpr const char* kDefaultServer = "wss://www.apisz.top/gadget";
static constexpr const char* kDefaultName   = "Tab5";
static constexpr const char* kFirmwareVer   = "1.0.0";
static constexpr size_t      kMicRingSize   = 64 * 1024;    // 2s @ 16kHz mono PCM16
static constexpr size_t      kSpkRingSize   = 256 * 1024;   // 5.3s @ 24kHz mono PCM16
static constexpr int         kMaxChatBubbles = 24;
static constexpr uint32_t    kGuardMs       = 600;          // prompt/choice 0.6s 防误触

// ── 字体 (app_schedule 同款) ──────────────────────────────────────────────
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
    static lv_font_t* f = []() -> lv_font_t* {
        const uint8_t* p = assets_part::find("font_zh_20");
        return p ? cbin_font_create(const_cast<uint8_t*>(p)) : nullptr;
    }();
    return f ? f : zh_font_md();
}
#else
extern "C" const lv_font_t font_puhui_20_4;
static const lv_font_t* zh_font_lg() { return &font_puhui_20_4; }
static const lv_font_t* zh_font_md() { return &font_puhui_20_4; }
static const lv_font_t* zh_font_sm() { return &font_puhui_20_4; }
#endif

// ── 主题快照 ──────────────────────────────────────────────────────────────
static uint32_t C_BG, C_HERO, C_CARD0, C_CARD1, C_CARD2, C_PRESS, C_BORDER,
                C_ACCENT, C_TEXT, C_SOFT, C_DIM, C_OK, C_WARN, C_DANGER, C_TRACK;
static void snap_theme()
{
    const auto& T = theme::cur();
    C_BG     = T.page;
    C_HERO   = T.hero;
    C_CARD0  = T.card[0];
    C_CARD1  = T.card[1];
    C_CARD2  = T.card[2];
    C_PRESS  = T.press;
    C_BORDER = T.border;
    C_ACCENT = T.accent;
    C_TEXT   = T.text_hi;
    C_SOFT   = T.text_soft;
    C_DIM    = T.text_dim;
    C_OK     = T.ok;
    C_WARN   = T.warn;
    C_DANGER = T.danger;
    C_TRACK  = T.track;
}

static void* alloc_psram(size_t n)
{
#ifndef PLATFORM_BUILD_DESKTOP
    void* p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) p = malloc(n);
    return p;
#else
    return malloc(n);
#endif
}

static void free_psram(void* p)
{
    if (!p) return;
#ifndef PLATFORM_BUILD_DESKTOP
    heap_caps_free(p);
#else
    free(p);
#endif
}

static std::string j_str(const PsramJson& j, const char* key, const std::string& def = "")
{
    auto it = j.find(key);
    if (it == j.end() || !it->is_string()) return def;
    const auto& ps = it->get_ref<const PsramString&>();
    return std::string(ps.data(), ps.size());
}

static int j_int(const PsramJson& j, const char* key, int def = 0)
{
    auto it = j.find(key);
    if (it == j.end() || !it->is_number()) return def;
    return it->get<int>();
}

static bool j_bool(const PsramJson& j, const char* key, bool def = false)
{
    auto it = j.find(key);
    if (it == j.end() || !it->is_boolean()) return def;
    return it->get<bool>();
}

static std::string trim_copy(const std::string& s)
{
    size_t a = 0, b = s.size();
    while (a < b && (unsigned char)s[a] <= ' ') ++a;
    while (b > a && (unsigned char)s[b - 1] <= ' ') --b;
    return s.substr(a, b - a);
}

static void sleep_ms(int ms)
{
#ifndef PLATFORM_BUILD_DESKTOP
    vTaskDelay(pdMS_TO_TICKS(ms));
#else
    GetHAL()->delay((uint32_t)ms);
#endif
}

// ═══════════════════════ Shared 共享缓冲 ═════════════════════════════════

AppHermes::Shared::~Shared()
{
    free_psram(mic_ring);
    mic_ring = nullptr;
    free_psram(spk_ring);
    spk_ring = nullptr;
    // 清理尚未被 UI 消费的图片缓冲
    for (auto& ev : rx_events) {
        if (ev.rgb565_buf) {
            rgb565::release(ev.rgb565_buf);
            ev.rgb565_buf = nullptr;
        }
    }
}

void AppHermes::Shared::pushEvent(UiEvent&& ev)
{
    std::lock_guard<std::mutex> lk(rx_mu);
    // 队列防爆: 极端积压时丢弃旧 delta, 保证控制事件不丢
    if (rx_events.size() > 128 && ev.type == EvtType::ReplyDelta) return;
    rx_events.push_back(std::move(ev));
}

void AppHermes::Shared::enqueueJson(const std::string& json_str)
{
    std::lock_guard<std::mutex> lk(tx_mu);
    if (tx_text.size() >= 64) tx_text.pop_front();
    tx_text.push_back(json_str);
}

void AppHermes::Shared::micPush(const int16_t* pcm, size_t samples)
{
    if (!pcm || samples == 0) return;
    std::lock_guard<std::mutex> lk(mic_mu);
    if (!mic_ring || mic_cap == 0) return;
    const uint8_t* src = reinterpret_cast<const uint8_t*>(pcm);
    size_t bytes = samples * 2;
    size_t used = (mic_head >= mic_tail) ? (mic_head - mic_tail) : (mic_cap - mic_tail + mic_head);
    size_t free_sp = (mic_cap - 1) - used;
    if (bytes > free_sp) {
        // 环满丢最旧, 保持 2 字节对齐
        size_t drop = bytes - free_sp;
        if (drop & 1) ++drop;
        if (drop >= used) {
            mic_head = mic_tail = 0;
        } else {
            mic_tail = (mic_tail + drop) % mic_cap;
        }
    }
    if (bytes >= mic_cap) bytes = (mic_cap - 2) & ~size_t(1);
    size_t first = std::min(bytes, mic_cap - mic_head);
    std::memcpy(mic_ring + mic_head, src, first);
    if (bytes > first) {
        std::memcpy(mic_ring, src + first, bytes - first);
    }
    mic_head = (mic_head + bytes) % mic_cap;
}

size_t AppHermes::Shared::micPop(uint8_t* dst, size_t max_bytes)
{
    std::lock_guard<std::mutex> lk(mic_mu);
    if (!mic_ring || mic_cap == 0) return 0;
    size_t used = (mic_head >= mic_tail) ? (mic_head - mic_tail) : (mic_cap - mic_tail + mic_head);
    size_t n = std::min(used, max_bytes) & ~size_t(1);
    if (n == 0) return 0;
    size_t first = std::min(n, mic_cap - mic_tail);
    std::memcpy(dst, mic_ring + mic_tail, first);
    if (n > first) {
        std::memcpy(dst + first, mic_ring, n - first);
    }
    mic_tail = (mic_tail + n) % mic_cap;
    return n;
}

void AppHermes::Shared::micClear()
{
    std::lock_guard<std::mutex> lk(mic_mu);
    mic_head = mic_tail = 0;
}

void AppHermes::Shared::spkPush(const uint8_t* data, size_t len)
{
    if (!data || len == 0) return;
    {
        std::lock_guard<std::mutex> lk(spk_mu);
        if (!spk_ring || spk_cap == 0) return;
        size_t used = (spk_head >= spk_tail) ? (spk_head - spk_tail) : (spk_cap - spk_tail + spk_head);
        size_t free_sp = (spk_cap - 1) - used;
        if (len > free_sp) {
            size_t drop = len - free_sp;
            if (drop & 1) ++drop;
            if (drop >= used) {
                spk_head = spk_tail = 0;
            } else {
                spk_tail = (spk_tail + drop) % spk_cap;
            }
        }
        if (len >= spk_cap) len = (spk_cap - 2) & ~size_t(1);
        size_t first = std::min(len, spk_cap - spk_head);
        std::memcpy(spk_ring + spk_head, data, first);
        if (len > first) {
            std::memcpy(spk_ring, data + first, len - first);
        }
        spk_head = (spk_head + len) % spk_cap;
    }
    spk_cv.notify_one();
}

void AppHermes::Shared::spkAbort()
{
    spk_gen.fetch_add(1);
    {
        std::lock_guard<std::mutex> lk(spk_mu);
        spk_head = spk_tail = 0;
        spk_stream_active = false;
        spk_eof = true;
    }
    spk_playing.store(false);
    spk_cv.notify_all();
}

// ═══════════════════════ 构造与生命周期 ══════════════════════════════════

AppHermes::AppHermes()
{
    setAppInfo().name = "Hermes";
}

AppHermes::~AppHermes()
{
    _teardown();
}

void AppHermes::onOpen()
{
    mclog::tagInfo(TAG, "on open");
    if (_scr) _teardown();
    _alive = std::make_shared<bool>(true);
    snap_theme();
    _loadConfig();
    _conn_state = ConnState::Connecting;
    _paired = false;
    _status_text.clear();
    _pairing_code.clear();
    _pairing_cmd.clear();
    _unpaired_reason.clear();
    _interpret_on = false;
    _interpret_label.clear();
    _profiles.clear();
    _dash = DashData{};
    _expr = Expression::Neutral;
    _expr_expire_ms = 0;

    _buildUi();
    lv_screen_load(_scr);
    _installSwipeGesture();

    // 实体键盘接线 (app_lora_chat 同款)
    GetHAL()->onEnterPressed = [this]() {
        if (_modal_kind == ModalKind::None && _input_ta) {
            _sendTextMessage();
        }
    };
    if (GetHAL()->lvKbGroup && _input_ta) {
        lv_group_add_obj(GetHAL()->lvKbGroup, _input_ta);
    }

    _refreshHeader();
    _refreshLeftPanel();
    _refreshRightMode();
    _startSession();
}

void AppHermes::onRunning()
{
    // 失焦收尾: 工具页系 app 切换不触发 onClose, 自行拆屏释放网络与麦克风
    if (_scr && lv_screen_active() != _scr) {
        mclog::tagInfo(TAG, "lost foreground, tearing down");
        _teardown();
        return;
    }
    if (!_scr) return;

    _processEvents();

    // 下行播报上升沿 (含 gadget_play 无 turn.start 场景): 踢掉收音机/油管焦点
    bool spk_now = _sess && _sess->spk_playing.load();
    if (spk_now && !_was_spk_playing) {
        if (_stop_radio) _stop_radio();
        if (_stop_yt) _stop_yt();
    }
    _was_spk_playing = spk_now;

    const uint32_t now = GetHAL()->millis();

    // 录音时长上限 60s (协议 max_utterance_s) + 实时电平刷新
    if (_sess && _sess->mic_active.load()) {
        if (now - _rec_start_ms >= 59000) {
            _stopRecording(true);
        } else if (_mic_bar) {
            lv_bar_set_value(_mic_bar, _sess->mic_level.load(), LV_ANIM_OFF);
        }
    }

    // 150ms 周期动画: 呼吸环 / 录音计时 / 表情过期 / 倒计时 / 弹窗 TTL
    if ((int32_t)(now - _anim_tick_ms) >= 0) {
        _anim_tick_ms = now + 150;
        ++_anim_phase;

        // 表情过期
        if (_expr != Expression::Neutral && _expr_expire_ms &&
            (int32_t)(now - _expr_expire_ms) >= 0) {
            _expr = Expression::Neutral;
            _expr_expire_ms = 0;
        }

        _refreshOrb();
        _refreshLeftPanel();
        _refreshTimerUi();

        // 弹窗 TTL 倒计时与自动关闭
        if (_modal) {
            if (_modal_kind == ModalKind::Card && _cur_card.expire_ms &&
                (int32_t)(now - _cur_card.expire_ms) >= 0) {
                _closeModal();
            } else if (_modal_kind == ModalKind::Image && _img_expire_ms &&
                       (int32_t)(now - _img_expire_ms) >= 0) {
                _closeModal();
            } else if (_modal_kind == ModalKind::Prompt && _cur_prompt.ttl_s > 0) {
                int left = _cur_prompt.ttl_s - (int)((now - _cur_prompt.opened_ms) / 1000);
                if (left <= 0) {
                    _closeModal();
                } else if (_modal_ttl_lbl) {
                    char buf[32];
                    snprintf(buf, sizeof(buf), "剩余 %ds", left);
                    lv_label_set_text(_modal_ttl_lbl, buf);
                }
            } else if (_modal_kind == ModalKind::Choice && _cur_choice.ttl_s > 0) {
                int left = _cur_choice.ttl_s - (int)((now - _cur_choice.opened_ms) / 1000);
                if (left <= 0) {
                    _closeModal();
                } else if (_modal_ttl_lbl) {
                    char buf[32];
                    snprintf(buf, sizeof(buf), "剩余 %ds", left);
                    lv_label_set_text(_modal_ttl_lbl, buf);
                }
            }
        }
    }
}

void AppHermes::onClose()
{
    mclog::tagInfo(TAG, "on close");
    _teardown();
    if (_close_cb) _close_cb();
}

void AppHermes::_teardown()
{
    _alive = std::make_shared<bool>(false);
    _detachMicTap();
    _stopSession();
    _removeSwipeGesture();

    GetHAL()->onEnterPressed = nullptr;
    if (GetHAL()->lvKbGroup && _input_ta) {
        lv_group_remove_obj(_input_ta);
    }

    if (_cur_img_buf) {
        rgb565::release(_cur_img_buf);
        _cur_img_buf = nullptr;
    }
    _modal = nullptr;
    _modal_card = nullptr;
    _modal_ttl_lbl = nullptr;
    _modal_kind = ModalKind::None;
    _set_srv_ta = _set_name_ta = _set_tok_ta = _set_mode_lbl = nullptr;

    if (_scr) {
        lv_obj_delete(_scr);
        _scr = nullptr;
    }

    _hdr_dot = _hdr_status = _hdr_timer_pill = _hdr_timer_lbl = nullptr;
    _hdr_dash_btn = _hdr_dash_lbl = nullptr;
    _orb = _orb_ring = _orb_eye_l = _orb_eye_r = _orb_mouth = nullptr;
    _state_lbl = _sub_lbl = _mic_bar = _talk_btn = _talk_lbl = _sec_btn = _sec_lbl = nullptr;
    _interp_bar = _interp_lbl = nullptr;
    _pair_panel = _pair_title = _pair_code_lbl = _pair_cmd_lbl = _pair_info_lbl = nullptr;
    _chat_panel = _chat_scroll = _input_row = _input_ta = _send_btn = _kb = _kb_target = nullptr;
    _stream_lbl = nullptr;
    _stream_turn.clear();
    _chat_bubble_count = 0;
}

// ═══════════════════════ 配置与密钥管理 ══════════════════════════════════

std::string AppHermes::_normalizeServerUrl(const std::string& raw)
{
    std::string s = trim_copy(raw);
    if (s.empty()) return kDefaultServer;
    if (s.rfind("ws://", 0) != 0 && s.rfind("wss://", 0) != 0) {
        if (s.rfind("http://", 0) == 0) s = "ws://" + s.substr(7);
        else if (s.rfind("https://", 0) == 0) s = "wss://" + s.substr(8);
        else s = "ws://" + s;
    }
    size_t scheme_end = s.find("://") + 3;
    size_t slash = s.find('/', scheme_end);
    if (slash == std::string::npos) {
        // 无端口且无路径时补默认 :8765/gadget
        std::string host = s.substr(scheme_end);
        if (host.find(':') == std::string::npos) {
            s += ":8765";
        }
        s += "/gadget";
    }
    return s;
}

void AppHermes::_ensureDeviceKey(bool force_regen)
{
    if (!force_regen) {
        std::string b64 = GetHAL()->getConfig("hermes_key", "");
        std::vector<uint8_t> raw;
        if (!b64.empty() && hermes_crypto::base64_decode(b64, raw) && raw.size() == 32) {
            std::memcpy(_device_key, raw.data(), 32);
            _device_id = hermes_crypto::device_id_for_key(_device_key, 32);
            return;
        }
    }
#ifndef PLATFORM_BUILD_DESKTOP
    esp_fill_random(_device_key, 32);
#else
    for (int i = 0; i < 32; ++i) _device_key[i] = (uint8_t)(rand() & 0xFF);
#endif
    std::string b64 = hermes_crypto::base64_encode(_device_key, 32);
    GetHAL()->setConfig("hermes_key", b64);
    _device_id = hermes_crypto::device_id_for_key(_device_key, 32);
    mclog::tagInfo(TAG, "generated new device key -> {}", _device_id);
}

void AppHermes::_loadConfig()
{
    _ensureDeviceKey(false);
    // 12-06 前的旧默认 (LAN 直连) 不再跟随: 统一走定版公网链
    std::string saved_srv = GetHAL()->getConfig("hermes_srv", "");
    if (saved_srv == "ws://192.168.1.200:8765/gadget") saved_srv.clear();
    _server_url   = _normalizeServerUrl(saved_srv);
    _device_name  = GetHAL()->getConfig("hermes_name", kDefaultName);
    if (_device_name.empty()) _device_name = kDefaultName;
    _access_token = GetHAL()->getConfig("hermes_tok", "");
    // NVS 没有令牌时回填编译期默认 (secrets.h), 串口只报长度不报值
    if (_access_token.empty() && HERMES_GADGET_TOKEN[0] != '\0') {
        _access_token = HERMES_GADGET_TOKEN;
        GetHAL()->setConfig("hermes_tok", _access_token);
        mclog::tagInfo(TAG, "access token seeded from secrets.h ({}B)", _access_token.size());
    }
    _profile      = GetHAL()->getConfig("hermes_prof", "");
    _tap_mode     = (GetHAL()->getConfig("hermes_tmode", "hold") == "tap");
}

// ═══════════════════════ 后台网络与音频会话 ══════════════════════════════

void AppHermes::_startSession()
{
    _stopSession();

    auto sess = std::make_shared<Shared>();
    sess->server_url   = _server_url;
    sess->device_name  = _device_name;
    sess->access_token = _access_token;
    sess->device_id    = _device_id;
    sess->profile      = _profile;
    std::memcpy(sess->device_key, _device_key, 32);

    sess->mic_ring = static_cast<uint8_t*>(alloc_psram(kMicRingSize));
    sess->mic_cap  = sess->mic_ring ? kMicRingSize : 0;
    sess->spk_ring = static_cast<uint8_t*>(alloc_psram(kSpkRingSize));
    sess->spk_cap  = sess->spk_ring ? kSpkRingSize : 0;

    _sess = sess;

    bool net_ok = GetHAL()->tryRunDetached([sess]() { AppHermes::_netWorker(sess); }, 24 * 1024);
    if (!net_ok) {
        mclog::tagError(TAG, "failed to spawn net worker");
        _addBubble(2, "网络线程创建失败 (内存不足)");
        _conn_state = ConnState::Disconnected;
        return;
    }
    bool spk_ok = GetHAL()->tryRunDetached([sess]() { AppHermes::_spkWorker(sess); }, 16 * 1024);
    if (!spk_ok) {
        mclog::tagWarn(TAG, "failed to spawn speaker worker (text-only fallback)");
    }
}

void AppHermes::_stopSession()
{
    if (!_sess) return;
    _sess->stop.store(true);
    _sess->mic_active.store(false);
    _sess->spkAbort();
    _sess.reset();
}

// 构建 hello 报文 (完全对齐 docs/protocol.md)
std::string AppHermes::_buildHelloJson(const std::shared_ptr<Shared>& sess)
{
    PsramJson h = PsramJson::object();
    h["type"]      = "hello";
    h["proto"]     = 1;
    h["device_id"] = sess->device_id;
    h["name"]      = sess->device_name;
    h["board"]     = "m5stack-tab5";
    h["firmware"]  = kFirmwareVer;
    if (!sess->access_token.empty()) {
        h["token"] = sess->access_token;
    }
    if (!sess->profile.empty() && sess->profile != "default") {
        h["profile"] = sess->profile;
    }

    PsramJson caps = PsramJson::object();
    caps["display"] = {
        {"width", 1280}, {"height", 720}, {"color", true},
        {"charset", "cjk"}, {"text_cols", 44}, {"text_rows", 14},
        {"image", {{"width", 640}, {"height", 400}, {"format", "rgb565"}}}
    };
    caps["mic"]       = {{"rate", 16000}, {"format", "pcm16"}};
    caps["speaker"]   = {{"rate", 24000}, {"format", "pcm16"}, {"buffer_ms", 4000}};
    caps["inputs"]    = PsramJson::array({"talk", "cancel", "up", "down"});
    caps["talk_mode"] = "hold";
    caps["card"]      = {{"v", 1}, {"items", 12}, {"qr", 287}};
    caps["choice"]    = {{"v", 1}, {"options", 6}, {"title_cols", 36}, {"title_lines", 3}};
    caps["dashboard"] = {{"v", 2}, {"rows", 8}};
    caps["profiles"]  = true;
    caps["interpret"] = 1;
    h["caps"] = std::move(caps);

    // 声明设备动作 (对齐 Zero 版可用子集)
    PsramJson acts = PsramJson::array();
    acts.push_back({
        {"name", "speaker.volume"},
        {"description", "Set the Tab5 speaker volume (0-100)."},
        {"params", {
            {"type", "object"},
            {"properties", {{"percent", {{"type", "integer"}, {"minimum", 0}, {"maximum", 100}}}}},
            {"required", PsramJson::array({"percent"})}
        }}
    });
    acts.push_back({
        {"name", "screen.brightness"},
        {"description", "Set the Tab5 screen backlight brightness (5-100)."},
        {"params", {
            {"type", "object"},
            {"properties", {{"percent", {{"type", "integer"}, {"minimum", 5}, {"maximum", 100}}}}},
            {"required", PsramJson::array({"percent"})}
        }}
    });
    acts.push_back({
        {"name", "face.set"},
        {"description", "Set an expression on the Tab5 Hermes face: neutral, happy, confused, alert or sleepy."},
        {"params", {
            {"type", "object"},
            {"properties", {
                {"expression", {{"type", "string"}, {"enum", PsramJson::array({"neutral", "happy", "confused", "alert", "sleepy"})}}},
                {"seconds", {{"type", "integer"}, {"minimum", 1}, {"maximum", 3600}}}
            }},
            {"required", PsramJson::array({"expression"})}
        }}
    });
    acts.push_back({
        {"name", "timer.start"},
        {"description", "Start a countdown timer on Tab5."},
        {"params", {
            {"type", "object"},
            {"properties", {
                {"seconds", {{"type", "integer"}, {"minimum", 1}, {"maximum", 86400}}},
                {"label", {{"type", "string"}}}
            }},
            {"required", PsramJson::array({"seconds"})}
        }}
    });
    acts.push_back({
        {"name", "timer.cancel"},
        {"description", "Cancel the running countdown timer or stop its alarm."},
        {"params", {{"type", "object"}, {"properties", PsramJson::object()}}}
    });
    acts.push_back({
        {"name", "timer.status"},
        {"description", "Get the current countdown timer status and remaining seconds."},
        {"params", {{"type", "object"}, {"properties", PsramJson::object()}}}
    });
    h["actions"] = std::move(acts);

    auto dump = h.dump();
    return std::string(dump.data(), dump.size());
}

void AppHermes::_netWorker(std::shared_ptr<Shared> sess)
{
    mclog::tagInfo(TAG, "net worker started -> {}", sess->server_url);
    HermesWs ws;
    int backoff_ms = 2000;

    // 图片下行接收临时状态 (仅本线程访问)
    struct ImgRx {
        bool active = false;
        uint8_t stream = 0;
        int w = 0, h = 0, ttl_s = 30;
        size_t expect = 0, got = 0;
        uint16_t next_seq = 0;
        void* buf = nullptr;
        void reset() {
            if (buf) { rgb565::release(buf); buf = nullptr; }
            active = false; got = 0; expect = 0;
        }
    } img_rx;

    uint8_t mic_frame[4 + 1280];  // 4B 二进制头 + 40ms 16kHz PCM16

    while (!sess->stop.load()) {
        if (!GetHAL()->isWifiConnected()) {
            sess->conn_state.store((int)ConnState::Disconnected);
            UiEvent ev;
            ev.type = EvtType::ConnChanged;
            ev.i1 = (int)ConnState::Disconnected;
            ev.s1 = "等待 WiFi...";
            sess->pushEvent(std::move(ev));
            for (int i = 0; i < 10 && !sess->stop.load(); ++i) sleep_ms(100);
            continue;
        }

        sess->conn_state.store((int)ConnState::Connecting);
        {
            UiEvent ev;
            ev.type = EvtType::ConnChanged;
            ev.i1 = (int)ConnState::Connecting;
            ev.s1 = "连接中...";
            sess->pushEvent(std::move(ev));
        }

        if (!ws.connect(sess->server_url, "hermes-gadget.v1", 5000)) {
            mclog::tagWarn(TAG, "ws connect failed: {}", ws.lastError());
            sess->conn_state.store((int)ConnState::Disconnected);
            UiEvent ev;
            ev.type = EvtType::ConnChanged;
            ev.i1 = (int)ConnState::Disconnected;
            ev.s1 = ws.lastError().empty() ? "连接失败" : ws.lastError();
            sess->pushEvent(std::move(ev));
            int wait = backoff_ms;
            backoff_ms = std::min(backoff_ms * 2, 10000);
            for (int waited = 0; waited < wait && !sess->stop.load(); waited += 100) {
                if (sess->reconnect_now.exchange(false)) break;
                sleep_ms(100);
            }
            continue;
        }

        // ── 握手: 发 hello ──
        sess->conn_state.store((int)ConnState::Handshaking);
        {
            UiEvent ev;
            ev.type = EvtType::ConnChanged;
            ev.i1 = (int)ConnState::Handshaking;
            ev.s1 = "认证中...";
            sess->pushEvent(std::move(ev));
        }

        std::string hello_str = _buildHelloJson(sess);
        if (!ws.sendText(hello_str)) {
            ws.close();
            continue;
        }

        int heartbeat_s = 20;
        bool welcomed = false;
        uint32_t last_rx_ms = GetHAL()->millis();
        uint32_t last_sensor_ms = last_rx_ms;
        uint32_t hs_start_ms = last_rx_ms;
        backoff_ms = 2000;
        img_rx.reset();

        auto on_msg = [&](const uint8_t* data, size_t len, bool binary) {
            last_rx_ms = GetHAL()->millis();
            if (binary) {
                if (len < 4) return;
                uint8_t ch = data[0];
                uint8_t stream = data[1];
                uint16_t seq = (uint16_t)(data[2] | ((uint16_t)data[3] << 8));
                const uint8_t* payload = data + 4;
                size_t plen = len - 4;
                if (ch == 0x01) {
                    // 下行语音 PCM16
                    bool ok = false;
                    {
                        std::lock_guard<std::mutex> lk(sess->spk_mu);
                        ok = sess->spk_stream_active && sess->spk_stream_id == stream;
                    }
                    if (ok && plen > 0) {
                        sess->spkPush(payload, plen);
                    }
                } else if (ch == 0x02) {
                    // 下行 RGB565 图片分片
                    if (img_rx.active && img_rx.stream == stream && img_rx.buf) {
                        if (seq != img_rx.next_seq || img_rx.got + plen > img_rx.expect) {
                            mclog::tagWarn(TAG, "image chunk seq/size mismatch (seq={} expect={})",
                                           (int)seq, (int)img_rx.next_seq);
                            img_rx.reset();
                        } else {
                            auto* dsc = static_cast<lv_image_dsc_t*>(img_rx.buf);
                            std::memcpy(const_cast<uint8_t*>(dsc->data) + img_rx.got, payload, plen);
                            img_rx.got += plen;
                            img_rx.next_seq = (uint16_t)(seq + 1);
                        }
                    }
                }
                return;
            }

            // 文本 JSON 帧
            auto j = PsramJson::parse(data, data + len, nullptr, false);
            if (j.is_discarded() || !j.is_object()) return;
            std::string type = j_str(j, "type");

            if (type == "challenge") {
                std::string nonce = j_str(j, "nonce");
                bool enrolled = j_bool(j, "enrolled", false);
                PsramJson auth = PsramJson::object();
                auth["type"] = "auth";
                if (enrolled) {
                    auth["mac"] = hermes_crypto::auth_mac(
                        sess->device_key, 32, sess->device_id, nonce);
                } else {
                    auth["key"] = hermes_crypto::base64_encode(sess->device_key, 32);
                }
                auto s = auth.dump();
                ws.sendText(s.data(), s.size());
                mclog::tagInfo(TAG, "sent auth (enrolled={})", enrolled ? 1 : 0);
            } else if (type == "welcome") {
                welcomed = true;
                bool paired = j_bool(j, "paired", false);
                heartbeat_s = std::max(5, j_int(j, "heartbeat_s", 20));
                ConnState st = paired ? ConnState::Ready : ConnState::Unpaired;
                sess->conn_state.store((int)st);
                mclog::tagInfo(TAG, "welcome: paired={} hb={}s", paired ? 1 : 0, heartbeat_s);

                // profiles
                if (j.contains("profiles") && j["profiles"].is_array()) {
                    UiEvent pev;
                    pev.type = EvtType::Profiles;
                    pev.s1 = j_str(j, "profile", "default");
                    for (const auto& it : j["profiles"]) {
                        if (!it.is_object()) continue;
                        ProfileInfo pi;
                        pi.id = j_str(it, "id");
                        pi.name = j_str(it, "name", pi.id);
                        if (!pi.id.empty()) pev.profiles.push_back(std::move(pi));
                    }
                    sess->pushEvent(std::move(pev));
                }

                UiEvent ev;
                ev.type = EvtType::ConnChanged;
                ev.i1 = (int)st;
                ev.b1 = paired;
                ev.s1 = paired ? "已连接" : "等待配对";
                sess->pushEvent(std::move(ev));
            } else if (type == "ping") {
                PsramJson pong = PsramJson::object();
                pong["type"] = "pong";
                if (j.contains("ts")) pong["ts"] = j["ts"];
                auto s = pong.dump();
                ws.sendText(s.data(), s.size());
            } else if (type == "pong") {
                // last_rx_ms 已刷新
            } else if (type == "pairing") {
                sess->conn_state.store((int)ConnState::Unpaired);
                UiEvent ev;
                ev.type = EvtType::PairingCode;
                ev.s1 = j_str(j, "code");
                ev.s2 = j_str(j, "command");
                sess->pushEvent(std::move(ev));
                mclog::tagInfo(TAG, "pairing code={} cmd={}", ev.s1, ev.s2);
            } else if (type == "paired") {
                sess->conn_state.store((int)ConnState::Ready);
                UiEvent ev;
                ev.type = EvtType::Paired;
                sess->pushEvent(std::move(ev));
                mclog::tagInfo(TAG, "device paired!");
            } else if (type == "unpaired") {
                sess->conn_state.store((int)ConnState::Unpaired);
                UiEvent ev;
                ev.type = EvtType::Unpaired;
                ev.s1 = j_str(j, "reason");
                sess->pushEvent(std::move(ev));
            } else if (type == "profiles") {
                if (j.contains("profiles") && j["profiles"].is_array()) {
                    UiEvent ev;
                    ev.type = EvtType::Profiles;
                    for (const auto& it : j["profiles"]) {
                        if (!it.is_object()) continue;
                        ProfileInfo pi;
                        pi.id = j_str(it, "id");
                        pi.name = j_str(it, "name", pi.id);
                        if (!pi.id.empty()) ev.profiles.push_back(std::move(pi));
                    }
                    sess->pushEvent(std::move(ev));
                }
            } else if (type == "profile") {
                UiEvent ev;
                ev.type = EvtType::ProfileChanged;
                ev.s1 = j_str(j, "profile", "default");
                ev.s2 = j_str(j, "error");
                sess->pushEvent(std::move(ev));
            } else if (type == "turn.start") {
                sess->in_turn.store(true);
                UiEvent ev;
                ev.type = EvtType::TurnStart;
                ev.s1 = j_str(j, "turn");
                sess->pushEvent(std::move(ev));
            } else if (type == "transcript") {
                UiEvent ev;
                ev.type = EvtType::Transcript;
                ev.s1 = j_str(j, "text");
                sess->pushEvent(std::move(ev));
            } else if (type == "status") {
                UiEvent ev;
                ev.type = EvtType::StatusText;
                ev.s1 = j_str(j, "text");
                sess->pushEvent(std::move(ev));
            } else if (type == "reply.delta") {
                UiEvent ev;
                ev.type = EvtType::ReplyDelta;
                ev.s1 = j_str(j, "text");
                ev.s2 = j_str(j, "turn");
                sess->pushEvent(std::move(ev));
            } else if (type == "reply") {
                UiEvent ev;
                ev.type = EvtType::ReplyFinal;
                ev.s1 = j_str(j, "text");
                ev.s2 = j_str(j, "turn");
                ev.b1 = j_bool(j, "interim", false);
                sess->pushEvent(std::move(ev));
            } else if (type == "turn.end") {
                sess->in_turn.store(false);
                UiEvent ev;
                ev.type = EvtType::TurnEnd;
                ev.s1 = j_str(j, "turn");
                ev.s2 = j_str(j, "outcome", "success");
                sess->pushEvent(std::move(ev));
            } else if (type == "notice") {
                UiEvent ev;
                ev.type = EvtType::Notice;
                ev.s1 = j_str(j, "text");
                ev.i1 = j_int(j, "ttl_s", 8);
                sess->pushEvent(std::move(ev));
            } else if (type == "error") {
                UiEvent ev;
                ev.type = EvtType::ErrorMsg;
                ev.s1 = j_str(j, "code");
                ev.s2 = j_str(j, "message");
                mclog::tagWarn(TAG, "server error {}: {}", ev.s1, ev.s2);
                sess->pushEvent(std::move(ev));
            } else if (type == "audio.start") {
                std::string fmt = j_str(j, "format", "pcm16");
                int stream = j_int(j, "stream", 0);
                int rate = j_int(j, "rate", 24000);
                if (fmt == "pcm16" && (rate == 24000 || rate == 16000)) {
                    sess->spk_gen.fetch_add(1);
                    {
                        std::lock_guard<std::mutex> lk(sess->spk_mu);
                        sess->spk_head = sess->spk_tail = 0;
                        sess->spk_stream_id = (uint8_t)(stream & 0xFF);
                        sess->spk_rate = rate;
                        sess->spk_stream_active = true;
                        sess->spk_eof = false;
                    }
                    sess->spk_playing.store(true);
                    sess->spk_cv.notify_all();
                    mclog::tagInfo(TAG, "audio.start stream={} rate={}", stream, rate);
                } else {
                    mclog::tagWarn(TAG, "unsupported audio.start fmt={} rate={}", fmt, rate);
                }
            } else if (type == "audio.end") {
                int stream = j_int(j, "stream", 0);
                std::lock_guard<std::mutex> lk(sess->spk_mu);
                if (sess->spk_stream_active && sess->spk_stream_id == (uint8_t)(stream & 0xFF)) {
                    sess->spk_eof = true;
                    sess->spk_cv.notify_all();
                }
            } else if (type == "audio.abort") {
                int stream = j_int(j, "stream", 0);
                bool match = false;
                {
                    std::lock_guard<std::mutex> lk(sess->spk_mu);
                    match = sess->spk_stream_active && sess->spk_stream_id == (uint8_t)(stream & 0xFF);
                }
                if (match) sess->spkAbort();
            } else if (type == "prompt") {
                UiEvent ev;
                ev.type = EvtType::PromptOpen;
                ev.s1 = j_str(j, "id");
                ev.s2 = j_str(j, "title");
                ev.s3 = j_str(j, "text");
                ev.i1 = j_int(j, "ttl_s", 300);
                sess->pushEvent(std::move(ev));
            } else if (type == "prompt.close") {
                UiEvent ev;
                ev.type = EvtType::PromptClose;
                ev.s1 = j_str(j, "id");
                sess->pushEvent(std::move(ev));
            } else if (type == "choice") {
                UiEvent ev;
                ev.type = EvtType::ChoiceOpen;
                ev.s1 = j_str(j, "id");
                ev.s2 = j_str(j, "title");
                ev.i1 = j_int(j, "ttl_s", 60);
                if (j.contains("options") && j["options"].is_array()) {
                    for (const auto& o : j["options"]) {
                        if (o.is_string() && ev.list.size() < 6) {
                            const auto& ps = o.get_ref<const PsramString&>();
                            ev.list.emplace_back(ps.data(), ps.size());
                        }
                    }
                }
                if (ev.list.size() >= 2) sess->pushEvent(std::move(ev));
            } else if (type == "choice.close") {
                UiEvent ev;
                ev.type = EvtType::ChoiceClose;
                ev.s1 = j_str(j, "id");
                sess->pushEvent(std::move(ev));
            } else if (type == "display") {
                UiEvent ev;
                ev.type = EvtType::CardShow;
                ev.s1 = j_str(j, "title");
                ev.s2 = j_str(j, "body");
                ev.s3 = j_str(j, "id");
                ev.i1 = j_int(j, "ttl_s", 15);
                ev.i2 = j.contains("progress") && j["progress"].is_number()
                            ? std::clamp(j["progress"].get<int>(), 0, 100) : -1;
                if (j.contains("qr") && j["qr"].is_string()) {
                    const auto& ps = j["qr"].get_ref<const PsramString&>();
                    ev.list.push_back("__QR__:" + std::string(ps.data(), ps.size()));
                }
                if (j.contains("items") && j["items"].is_array()) {
                    for (const auto& it : j["items"]) {
                        if (it.is_string() && ev.list.size() < 14) {
                            const auto& ps = it.get_ref<const PsramString&>();
                            ev.list.emplace_back(ps.data(), ps.size());
                        }
                    }
                }
                sess->pushEvent(std::move(ev));
            } else if (type == "image.start") {
                img_rx.reset();
                int w = j_int(j, "width", 0);
                int h = j_int(j, "height", 0);
                std::string fmt = j_str(j, "format");
                if (fmt == "rgb565" && w > 0 && h > 0 && w <= 640 && h <= 400) {
                    img_rx.buf = rgb565::alloc(w, h);
                    if (img_rx.buf) {
                        img_rx.active = true;
                        img_rx.stream = (uint8_t)(j_int(j, "stream", 0) & 0xFF);
                        img_rx.w = w; img_rx.h = h;
                        img_rx.ttl_s = j_int(j, "ttl_s", 30);
                        img_rx.expect = (size_t)w * (size_t)h * 2;
                        img_rx.got = 0;
                        img_rx.next_seq = 0;
                    }
                }
            } else if (type == "image.end") {
                uint8_t st = (uint8_t)(j_int(j, "stream", 0) & 0xFF);
                if (img_rx.active && img_rx.stream == st && img_rx.got == img_rx.expect && img_rx.buf) {
                    UiEvent ev;
                    ev.type = EvtType::ImageShow;
                    ev.i1 = img_rx.ttl_s;
                    ev.rgb565_buf = img_rx.buf;
                    img_rx.buf = nullptr;
                    img_rx.active = false;
                    sess->pushEvent(std::move(ev));
                } else {
                    img_rx.reset();
                }
            } else if (type == "dashboard") {
                int v = j_int(j, "v", 1);
                if (v <= 2) {
                    UiEvent ev;
                    ev.type = EvtType::DashboardUpdate;
                    if (j.contains("sessions") && j["sessions"].is_array()) {
                        for (const auto& s : j["sessions"]) {
                            if (!s.is_object()) continue;
                            DashSession ds;
                            ds.id = j_str(s, "id");
                            ds.label = j_str(s, "label");
                            ds.state = j_str(s, "state", "idle");
                            ev.dash.sessions.push_back(std::move(ds));
                        }
                    }
                    if (j.contains("tiles") && j["tiles"].is_array()) {
                        for (const auto& t : j["tiles"]) {
                            if (!t.is_object()) continue;
                            DashTile dt;
                            dt.id = j_str(t, "id");
                            dt.label = j_str(t, "label");
                            dt.value = j_str(t, "value");
                            dt.state = j_str(t, "state");
                            ev.dash.tiles.push_back(std::move(dt));
                        }
                    }
                    if (j.contains("widgets") && j["widgets"].is_array()) {
                        for (const auto& w : j["widgets"]) {
                            if (!w.is_object()) continue;
                            DashWidget dw;
                            dw.id = j_str(w, "id");
                            dw.kind = j_str(w, "kind");
                            dw.label = j_str(w, "label");
                            dw.value = j_str(w, "value");
                            dw.unit = j_str(w, "unit");
                            dw.title = j_str(w, "title");
                            dw.text = j_str(w, "text");
                            dw.state = j_str(w, "state");
                            dw.percent = std::clamp(j_int(w, "percent", 0), 0, 100);
                            if (w.contains("items") && w["items"].is_array()) {
                                for (const auto& it : w["items"]) {
                                    if (it.is_string() && dw.items.size() < 4) {
                                        const auto& ps = it.get_ref<const PsramString&>();
                                        dw.items.emplace_back(ps.data(), ps.size());
                                    }
                                }
                            }
                            ev.dash.widgets.push_back(std::move(dw));
                        }
                    }
                    sess->pushEvent(std::move(ev));
                }
            } else if (type == "interpret") {
                UiEvent ev;
                ev.type = EvtType::InterpretChanged;
                ev.b1 = j_bool(j, "on", false);
                ev.s1 = j_str(j, "label");
                sess->pushEvent(std::move(ev));
            } else if (type == "action") {
                UiEvent ev;
                ev.type = EvtType::ActionReq;
                ev.s1 = j_str(j, "id");
                ev.s2 = j_str(j, "name");
                if (j.contains("args")) {
                    auto ad = j["args"].dump();
                    ev.s3.assign(ad.data(), ad.size());
                } else {
                    ev.s3 = "{}";
                }
                sess->pushEvent(std::move(ev));
            } else if (type == "diag") {
                std::string id = j_str(j, "id");
                PsramJson rep = PsramJson::object();
                rep["type"] = "diag";
                if (!id.empty()) rep["id"] = id;
                PsramJson info = {
                    {"board", "m5stack-tab5"},
                    {"firmware", kFirmwareVer},
                    {"device_id", sess->device_id}
                };
#ifndef PLATFORM_BUILD_DESKTOP
                info["free_internal"] = (int)heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
                info["free_psram"]    = (int)heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
#endif
                rep["report"] = std::move(info);
                rep["log"] = "";
                auto s = rep.dump();
                ws.sendText(s.data(), s.size());
            }
        };

        // ── 连接主循环 ──
        while (!sess->stop.load() && ws.isConnected()) {
            if (sess->reconnect_now.exchange(false)) break;

            // 1. 先发送控制/文本 JSON 帧 (保证 audio.start 在音频帧之前发出)
            for (;;) {
                std::string msg;
                {
                    std::lock_guard<std::mutex> lk(sess->tx_mu);
                    if (sess->tx_text.empty()) break;
                    msg = std::move(sess->tx_text.front());
                    sess->tx_text.pop_front();
                }
                if (!ws.sendText(msg)) break;
            }
            if (!ws.isConnected()) break;

            // 2. 排空麦克风 PCM 环, 每帧 1280 字节 (40ms @ 16kHz)
            for (int burst = 0; burst < 6 && ws.isConnected(); ++burst) {
                bool open = false, ending = false, cancelling = false;
                uint8_t sid = 0;
                uint16_t seq = 0;
                {
                    std::lock_guard<std::mutex> lk(sess->mic_mu);
                    open = sess->mic_stream_open;
                    ending = sess->mic_end_pending;
                    cancelling = sess->mic_cancel_pending;
                    sid = sess->mic_stream_id;
                    seq = sess->mic_seq;
                }
                if (!open) break;
                if (cancelling) {
                    std::string id, reason;
                    {
                        std::lock_guard<std::mutex> lk(sess->mic_mu);
                        id = sess->mic_utt_id;
                        reason = sess->mic_cancel_reason;
                        sess->mic_cancel_pending = false;
                        sess->mic_stream_open = false;
                        sess->mic_head = sess->mic_tail = 0;
                    }
                    PsramJson c = {{"type", "audio.cancel"}, {"id", id}, {"stream", (int)sid}};
                    if (!reason.empty()) c["reason"] = reason;
                    auto cs = c.dump();
                    ws.sendText(cs.data(), cs.size());
                    break;
                }

                // 正在录时攒满 1280B 发一帧; 准备结束时把尾块全发掉
                size_t avail = 0;
                {
                    std::lock_guard<std::mutex> lk(sess->mic_mu);
                    avail = (sess->mic_head >= sess->mic_tail)
                                ? (sess->mic_head - sess->mic_tail)
                                : (sess->mic_cap - sess->mic_tail + sess->mic_head);
                }
                if (avail >= 1280 || (ending && avail >= 2)) {
                    size_t got = sess->micPop(mic_frame + 4, 1280);
                    if (got > 0) {
                        mic_frame[0] = 0x01;  // CHANNEL_AUDIO
                        mic_frame[1] = sid;
                        mic_frame[2] = (uint8_t)(seq & 0xFF);
                        mic_frame[3] = (uint8_t)(seq >> 8);
                        {
                            std::lock_guard<std::mutex> lk(sess->mic_mu);
                            sess->mic_seq = (uint16_t)(seq + 1);
                        }
                        if (!ws.sendBinary(mic_frame, 4 + got)) break;
                    }
                } else if (ending) {
                    // 尾帧已全部送完 → 发送 audio.end
                    std::string id;
                    uint32_t dur = 0;
                    {
                        std::lock_guard<std::mutex> lk(sess->mic_mu);
                        id = sess->mic_utt_id;
                        dur = sess->mic_dur_ms;
                        sess->mic_end_pending = false;
                        sess->mic_stream_open = false;
                    }
                    PsramJson e = {
                        {"type", "audio.end"}, {"id", id},
                        {"stream", (int)sid}, {"duration_ms", (int)dur}
                    };
                    auto es = e.dump();
                    ws.sendText(es.data(), es.size());
                    mclog::tagInfo(TAG, "sent audio.end id={} dur={}ms", id, (int)dur);
                    break;
                } else {
                    break;
                }
            }
            if (!ws.isConnected()) break;

            // 3. 握手超时 (10s) 或心跳超时 (3 * heartbeat_s)
            uint32_t now = GetHAL()->millis();
            if (!welcomed && (now - hs_start_ms) > 10000) {
                mclog::tagWarn(TAG, "handshake timeout");
                break;
            }
            if (welcomed && (now - last_rx_ms) > (uint32_t)(heartbeat_s * 3000)) {
                mclog::tagWarn(TAG, "server silent > {}s, reconnecting", heartbeat_s * 3);
                break;
            }

            // 4. 每 60s 报一次状态遥测 (让 OrangePi status.json 看到在线刷新)
            if (welcomed && (now - last_sensor_ms) > 60000) {
                last_sensor_ms = now;
                PsramJson st = {
                    {"type", "state"},
                    {"sensors", {{"cpu_temp_c", GetHAL()->getCpuTemp()}}}
                };
                auto ss = st.dump();
                ws.sendText(ss.data(), ss.size());
            }

            // 5. 收帧 (阻塞最多 15ms, 保持发送响应延迟 <20ms)
            if (!ws.poll(15, on_msg)) break;
        }

        // 断连收尾
        img_rx.reset();
        ws.close();
        sess->spkAbort();
        sess->in_turn.store(false);
        sess->conn_state.store((int)ConnState::Disconnected);
        if (!sess->stop.load()) {
            UiEvent ev;
            ev.type = EvtType::ConnChanged;
            ev.i1 = (int)ConnState::Disconnected;
            ev.s1 = ws.lastError().empty() ? "连接已断开，重连中..." : ws.lastError();
            sess->pushEvent(std::move(ev));
            int wait = backoff_ms;
            backoff_ms = std::min(backoff_ms * 2, 10000);
            for (int waited = 0; waited < wait && !sess->stop.load(); waited += 100) {
                if (sess->reconnect_now.exchange(false)) break;
                sleep_ms(100);
            }
        }
    }

    img_rx.reset();
    ws.close();
    mclog::tagInfo(TAG, "net worker exited");
}

// 独立扬声器单写线程: 24kHz PCM16 零重采样直写 xiaozhi_codec_write
// (兼容 16kHz 线性 2:3 重采样回退 + 本地 timer 闹钟滴声)
void AppHermes::_spkWorker(std::shared_ptr<Shared> sess)
{
    mclog::tagInfo(TAG, "speaker worker started");
    constexpr size_t kChunkBytes = 1920;  // 40ms @ 24kHz mono s16le (960 samples)
    int16_t pcm_in[960];
    int16_t pcm_rs[1440];                 // 16k→24k 最多 960*1.5=1440 samples
    int32_t rs_prev = 0;
    int     rs_phase = 0;
    uint32_t last_gen = sess->spk_gen.load();

    while (!sess->stop.load()) {
        size_t got = 0;
        int rate = 24000;
        bool do_beep = false;
        uint32_t cur_gen = 0;

        {
            std::unique_lock<std::mutex> lk(sess->spk_mu);
            sess->spk_cv.wait_for(lk, std::chrono::milliseconds(50), [&]() {
                if (sess->stop.load()) return true;
                if (sess->spk_beep.load()) return true;
                size_t used = (sess->spk_head >= sess->spk_tail)
                                  ? (sess->spk_head - sess->spk_tail)
                                  : (sess->spk_cap - sess->spk_tail + sess->spk_head);
                return used >= 2 || (sess->spk_stream_active && sess->spk_eof);
            });
            if (sess->stop.load()) break;

            cur_gen = sess->spk_gen.load();
            if (cur_gen != last_gen) {
                last_gen = cur_gen;
                rs_prev = 0;
                rs_phase = 0;
            }

            size_t used = (sess->spk_head >= sess->spk_tail)
                              ? (sess->spk_head - sess->spk_tail)
                              : (sess->spk_cap - sess->spk_tail + sess->spk_head);
            if (used >= 2 && sess->spk_ring) {
                size_t take = std::min(used, kChunkBytes) & ~size_t(1);
                size_t first = std::min(take, sess->spk_cap - sess->spk_tail);
                uint8_t* dst = reinterpret_cast<uint8_t*>(pcm_in);
                std::memcpy(dst, sess->spk_ring + sess->spk_tail, first);
                if (take > first) {
                    std::memcpy(dst + first, sess->spk_ring, take - first);
                }
                sess->spk_tail = (sess->spk_tail + take) % sess->spk_cap;
                got = take;
                rate = sess->spk_rate;
            } else if (sess->spk_stream_active && sess->spk_eof) {
                sess->spk_stream_active = false;
                sess->spk_playing.store(false);
            } else if (sess->spk_beep.exchange(false)) {
                do_beep = true;
            }
        }

#ifndef PLATFORM_BUILD_DESKTOP
        if (got >= 2) {
            int n_samples = (int)(got / 2);
            if (rate == 24000) {
                xiaozhi_codec_write(pcm_in, n_samples);
            } else if (rate == 16000) {
                int oc = 0;
                for (int i = 0; i < n_samples; ++i) {
                    int32_t cur = pcm_in[i];
                    while (rs_phase < 3) {
                        pcm_rs[oc++] = (int16_t)(rs_prev + (cur - rs_prev) * rs_phase / 3);
                        if (oc == 1440) {
                            xiaozhi_codec_write(pcm_rs, oc);
                            oc = 0;
                        }
                        rs_phase += 2;
                    }
                    rs_phase -= 3;
                    rs_prev = cur;
                }
                if (oc > 0) xiaozhi_codec_write(pcm_rs, oc);
            }
        } else if (do_beep) {
            // 计时器到点双响 (880Hz 120ms × 2, 串行于 TTS 通道)
            constexpr int sr = 24000;
            constexpr int n = 2400;  // 100ms
            // 4.8KB 暂存搬 PSRAM (原函数静态 .bss 占内部 RAM, 2026-12-28)
            struct HermesBeepBuf { int16_t v[2400]; };
            auto& beep_buf = psram_static<HermesBeepBuf>().v;
            for (int b = 0; b < 2 && !sess->stop.load(); ++b) {
                for (int i = 0; i < n; ++i) {
                    float env = 1.0f;
                    if (i < 120) env = (float)i / 120.0f;
                    else if (n - i < 160) env = (float)(n - i) / 160.0f;
                    beep_buf[i] = (int16_t)(8000.0f * env * sinf(6.2831853f * 880.0f * i / sr));
                }
                xiaozhi_codec_write(beep_buf, n);
                if (b == 0) sleep_ms(80);
            }
        }
#else
        (void)pcm_in; (void)pcm_rs; (void)rs_prev; (void)rs_phase;
        (void)got; (void)rate; (void)do_beep;
#endif
    }
    mclog::tagInfo(TAG, "speaker worker exited");
}

// ═══════════════════════ 录音 / 发送 / 动作 ══════════════════════════════

void AppHermes::_startRecording()
{
    if (!_sess || !_paired || _conn_state != ConnState::Ready) return;
    if (_sess->mic_active.load()) return;

    // 停掉闹钟/收音机/油管/上一轮播报
    _timer_ringing = false;
    if (_stop_radio) _stop_radio();
    if (_stop_yt) _stop_yt();
    _sess->spkAbort();

    // 用户新一轮操作: 清除 face.set 表情 (协议约定)
    _expr = Expression::Neutral;
    _expr_expire_ms = 0;

    std::string uid = "a" + std::to_string(++_utt_counter);
    uint8_t sid = ++_stream_counter;
    if (sid == 0) sid = ++_stream_counter;

    {
        std::lock_guard<std::mutex> lk(_sess->mic_mu);
        _sess->mic_head = _sess->mic_tail = 0;
        _sess->mic_stream_id = sid;
        _sess->mic_seq = 0;
        _sess->mic_utt_id = uid;
        _sess->mic_dur_ms = 0;
        _sess->mic_end_pending = false;
        _sess->mic_cancel_pending = false;
        _sess->mic_stream_open = true;
    }

    PsramJson st = {
        {"type", "audio.start"},
        {"id", uid},
        {"stream", (int)sid},
        {"rate", 16000},
        {"format", "pcm16"},
        {"mode", _tap_mode ? "tap" : "hold"}
    };
    if (_interpret_on) st["interpret"] = true;
    auto js = st.dump();
    _sess->enqueueJson(std::string(js.data(), js.size()));

    _rec_start_ms = GetHAL()->millis();
    _sess->mic_level.store(0);
    _sess->mic_active.store(true);

#ifndef PLATFORM_BUILD_DESKTOP
    std::weak_ptr<Shared> wsess = _sess;
    bool ok = xiaozhi_set_input_tap([wsess](const int16_t* pcm, size_t count) {
        if (auto s = wsess.lock()) {
            if (s->mic_active.load(std::memory_order_relaxed) &&
                !s->stop.load(std::memory_order_relaxed)) {
                int64_t sum = 0;
                for (size_t i = 0; i < count; ++i) {
                    int32_t v = pcm[i];
                    sum += v * v;
                }
                int rms = count > 0 ? (int)std::sqrt((double)sum / (double)count) : 0;
                s->mic_level.store(std::min(100, rms / 22), std::memory_order_relaxed);
                s->micPush(pcm, count);
            }
        }
    });
    if (!ok) {
        _sess->mic_active.store(false);
        {
            std::lock_guard<std::mutex> lk(_sess->mic_mu);
            _sess->mic_cancel_pending = true;
            _sess->mic_cancel_reason = "mic unavailable";
        }
        _addBubble(2, "麦克风暂不可用");
        return;
    }
    _mic_armed = true;
#endif
    mclog::tagInfo(TAG, "recording started id={} stream={}", uid, (int)sid);
    _refreshLeftPanel();
}

void AppHermes::_stopRecording(bool send)
{
    if (!_sess) return;
    bool was = _sess->mic_active.exchange(false);
    _detachMicTap();
    if (!was) return;

    uint32_t dur = GetHAL()->millis() - _rec_start_ms;
    _sess->mic_level.store(0);
    if (_mic_bar) lv_bar_set_value(_mic_bar, 0, LV_ANIM_OFF);

    if (!send || dur < 250) {
        std::lock_guard<std::mutex> lk(_sess->mic_mu);
        _sess->mic_head = _sess->mic_tail = 0;
        _sess->mic_cancel_pending = true;
        _sess->mic_cancel_reason = send ? "too short" : "cancelled";
        if (send && dur < 250) {
            _status_text = _tap_mode ? "时间太短，请点击后说话" : "时间太短，请按住说话";
        }
        mclog::tagInfo(TAG, "recording cancelled (dur={}ms)", (int)dur);
    } else {
        std::lock_guard<std::mutex> lk(_sess->mic_mu);
        _sess->mic_dur_ms = dur;
        _sess->mic_end_pending = true;
        _status_text = "识别中...";
        mclog::tagInfo(TAG, "recording stopped -> sending (dur={}ms)", (int)dur);
    }
    _refreshLeftPanel();
}

void AppHermes::_detachMicTap()
{
#ifndef PLATFORM_BUILD_DESKTOP
    if (_mic_armed) {
        xiaozhi_set_input_tap(nullptr);
        _mic_armed = false;
    }
#endif
}

void AppHermes::_sendTextMessage()
{
    if (!_sess || !_input_ta || !_paired || _conn_state != ConnState::Ready) return;
    std::string txt = trim_copy(lv_textarea_get_text(_input_ta));
    if (txt.empty()) return;

    lv_textarea_set_text(_input_ta, "");
    _hideKeyboard();
    _timer_ringing = false;
    if (_stop_radio) _stop_radio();
    if (_stop_yt) _stop_yt();
    _sess->spkAbort();
    _expr = Expression::Neutral;
    _expr_expire_ms = 0;

    std::string id = "t" + std::to_string(++_utt_counter);
    PsramJson m = {{"type", "text"}, {"id", id}, {"text", txt}};
    if (_interpret_on) m["interpret"] = true;
    auto js = m.dump();
    _sess->enqueueJson(std::string(js.data(), js.size()));

    _addBubble(0, txt);
    _status_text = "思考中...";
    _refreshLeftPanel();
}

void AppHermes::_sendCancel()
{
    if (!_sess) return;
    _sess->spkAbort();
    if (_sess->mic_active.load()) {
        _stopRecording(false);
        return;
    }
    PsramJson c = {{"type", "cancel"}};
    auto js = c.dump();
    _sess->enqueueJson(std::string(js.data(), js.size()));
    _status_text = "已停止";
    _refreshLeftPanel();
}

void AppHermes::_sendNewSession()
{
    if (!_sess || !_paired) return;
    _sess->spkAbort();
    _expr = Expression::Neutral;
    _expr_expire_ms = 0;
    if (_interpret_on) {
        PsramJson m = {{"type", "interpret.stop"}};
        auto js = m.dump();
        _sess->enqueueJson(std::string(js.data(), js.size()));
    } else {
        PsramJson m = {{"type", "session.new"}};
        auto js = m.dump();
        _sess->enqueueJson(std::string(js.data(), js.size()));
    }
    _clearChat();
    _addBubble(2, "已发起新对话");
}

void AppHermes::_sendPromptReply(const std::string& id, bool yes)
{
    if (!_sess || id.empty()) return;
    PsramJson m = {{"type", "prompt.reply"}, {"id", id}, {"answer", yes ? "yes" : "no"}};
    auto js = m.dump();
    _sess->enqueueJson(std::string(js.data(), js.size()));
    _addBubble(2, yes ? "已允许请求" : "已拒绝请求");
}

void AppHermes::_sendChoiceReply(const std::string& id, int idx, bool cancelled)
{
    if (!_sess || id.empty()) return;
    PsramJson m = {{"type", "choice.reply"}, {"id", id}};
    if (cancelled) m["cancelled"] = true;
    else m["index"] = idx;
    auto js = m.dump();
    _sess->enqueueJson(std::string(js.data(), js.size()));
}

void AppHermes::_sendProfileSelect(const std::string& prof)
{
    if (!_sess || prof.empty()) return;
    PsramJson m = {{"type", "profile.select"}, {"profile", prof}};
    auto js = m.dump();
    _sess->enqueueJson(std::string(js.data(), js.size()));
}

void AppHermes::_sendActionResult(const std::string& id, bool ok,
                                  const std::string& result_json,
                                  const std::string& error)
{
    if (!_sess || id.empty()) return;
    PsramJson m = {{"type", "action.result"}, {"id", id}, {"ok", ok}};
    if (ok) {
        auto r = PsramJson::parse(result_json, nullptr, false);
        m["result"] = r.is_discarded() ? PsramJson::object() : r;
    } else {
        m["error"] = error;
    }
    auto js = m.dump();
    _sess->enqueueJson(std::string(js.data(), js.size()));
}

void AppHermes::_handleAction(const std::string& id, const std::string& name,
                              const std::string& args_json)
{
    auto args = PsramJson::parse(args_json, nullptr, false);
    if (args.is_discarded() || !args.is_object()) args = PsramJson::object();
    mclog::tagInfo(TAG, "action {} id={}", name, id);

    if (name == "speaker.volume") {
        auto it = args.find("percent");
        if (it == args.end() || !it->is_number_integer()) {
            _sendActionResult(id, false, "{}", "percent must be an integer 0..100");
            return;
        }
        int p = std::clamp(it->get<int>(), 0, 100);
        GetHAL()->setSpeakerVolume((uint8_t)p);
#ifndef PLATFORM_BUILD_DESKTOP
        xiaozhi_set_speaker_volume(p);
#endif
        _sendActionResult(id, true, "{\"percent\":" + std::to_string(p) + "}");
    } else if (name == "screen.brightness") {
        auto it = args.find("percent");
        if (it == args.end() || !it->is_number_integer()) {
            _sendActionResult(id, false, "{}", "percent must be an integer 5..100");
            return;
        }
        int p = std::clamp(it->get<int>(), 5, 100);
        GetHAL()->setDisplayBrightness((uint8_t)p);
        GetHAL()->setConfig("backlight", std::to_string(p));
        _sendActionResult(id, true, "{\"percent\":" + std::to_string(p) + "}");
    } else if (name == "face.set") {
        std::string expr = j_str(args, "expression");
        Expression e = Expression::Neutral;
        if (expr == "neutral") e = Expression::Neutral;
        else if (expr == "happy") e = Expression::Happy;
        else if (expr == "confused") e = Expression::Confused;
        else if (expr == "alert") e = Expression::Alert;
        else if (expr == "sleepy") e = Expression::Sleepy;
        else {
            _sendActionResult(id, false, "{}", "unknown expression");
            return;
        }
        int sec = 0;
        if (args.contains("seconds")) {
            const auto& sv = args["seconds"];
            if (!sv.is_number_integer()) {
                _sendActionResult(id, false, "{}", "seconds must be an integer 1..3600");
                return;
            }
            sec = sv.get<int>();
            if (sec < 1 || sec > 3600) {
                _sendActionResult(id, false, "{}", "seconds out of range 1..3600");
                return;
            }
        }
        _setExpression(e, sec);
        PsramJson res = {{"expression", expr}};
        if (sec > 0) res["seconds"] = sec;
        auto rs = res.dump();
        _sendActionResult(id, true, std::string(rs.data(), rs.size()));
    } else if (name == "timer.start") {
        auto it = args.find("seconds");
        if (it == args.end() || !it->is_number_integer()) {
            _sendActionResult(id, false, "{}", "seconds is required");
            return;
        }
        int sec = it->get<int>();
        if (sec < 1 || sec > 86400) {
            _sendActionResult(id, false, "{}", "seconds out of range");
            return;
        }
        _timer_label = j_str(args, "label");
        _timer_running = true;
        _timer_ringing = false;
        _timer_end_ms = GetHAL()->millis() + (uint32_t)sec * 1000u;
        _refreshTimerUi();
        PsramJson res = {{"seconds", sec}, {"label", _timer_label}};
        auto rs = res.dump();
        _sendActionResult(id, true, std::string(rs.data(), rs.size()));
    } else if (name == "timer.cancel") {
        bool had = _timer_running || _timer_ringing;
        _timer_running = false;
        _timer_ringing = false;
        _refreshTimerUi();
        _sendActionResult(id, true, std::string("{\"cancelled\":") + (had ? "true}" : "false}"));
    } else if (name == "timer.status") {
        int rem = 0;
        if (_timer_running) {
            int32_t diff = (int32_t)(_timer_end_ms - GetHAL()->millis());
            rem = diff > 0 ? (diff + 999) / 1000 : 0;
        }
        PsramJson res = {
            {"running", _timer_running},
            {"ringing", _timer_ringing},
            {"remaining_s", rem},
            {"label", _timer_label}
        };
        auto rs = res.dump();
        _sendActionResult(id, true, std::string(rs.data(), rs.size()));
    } else {
        _sendActionResult(id, false, "{}", "unsupported action");
    }
}

void AppHermes::_setExpression(Expression e, int seconds)
{
    _expr = e;
    _expr_expire_ms = (seconds > 0) ? (GetHAL()->millis() + (uint32_t)seconds * 1000u) : 0;
    _refreshOrb();
}

// ═══════════════════════ 事件消费 (UI 线程) ══════════════════════════════

void AppHermes::_processEvents()
{
    if (!_sess) return;
    std::deque<UiEvent> batch;
    {
        std::lock_guard<std::mutex> lk(_sess->rx_mu);
        batch.swap(_sess->rx_events);
    }
    for (auto& ev : batch) {
        _handleEvent(ev);
    }
}

void AppHermes::_handleEvent(UiEvent& ev)
{
    switch (ev.type) {
    case EvtType::ConnChanged: {
        bool became_ready = ((ConnState)ev.i1 == ConnState::Ready && _conn_state != ConnState::Ready);
        _conn_state = (ConnState)ev.i1;
        if (_conn_state == ConnState::Ready) {
            _paired = true;
            _pairing_code.clear();
            _unpaired_reason.clear();
            _status_text.clear();
            if (became_ready) _addBubble(2, "已连接 Hermes，按住左侧按钮说话或直接输入文字");
        } else if (_conn_state == ConnState::Unpaired) {
            _paired = false;
        } else {
            _status_text = ev.s1;
        }
        _refreshHeader();
        _refreshLeftPanel();
        _refreshRightMode();
        break;
    }

    case EvtType::PairingCode:
        _conn_state = ConnState::Unpaired;
        _paired = false;
        _pairing_code = ev.s1;
        _pairing_cmd = ev.s2;
        _unpaired_reason.clear();
        _refreshHeader();
        _refreshLeftPanel();
        _refreshRightMode();
        break;

    case EvtType::Paired:
        _conn_state = ConnState::Ready;
        _paired = true;
        _pairing_code.clear();
        _pairing_cmd.clear();
        _unpaired_reason.clear();
        _status_text.clear();
        _refreshHeader();
        _refreshLeftPanel();
        _refreshRightMode();
        _addBubble(2, "配对成功，可以开始和 Hermes 对话");
        break;

    case EvtType::Unpaired:
        _conn_state = ConnState::Unpaired;
        _paired = false;
        _unpaired_reason = ev.s1;
        _pairing_code.clear();
        _interpret_on = false;
        _refreshHeader();
        _refreshLeftPanel();
        _refreshRightMode();
        break;

    case EvtType::Profiles:
        _profiles = std::move(ev.profiles);
        if (!ev.s1.empty()) {
            _profile = ev.s1;
            GetHAL()->setConfig("hermes_prof", _profile);
        }
        _refreshHeader();
        if (_modal_kind == ModalKind::Profiles) _openProfilesModal();
        break;

    case EvtType::ProfileChanged:
        if (!ev.s2.empty()) {
            _addBubble(2, "切换 Profile 失败: " + ev.s2);
        } else {
            _profile = ev.s1;
            GetHAL()->setConfig("hermes_prof", _profile);
            _refreshHeader();
            _addBubble(2, "已切换 Profile: " + _profile);
        }
        break;

    case EvtType::TurnStart:
        _stream_lbl = nullptr;
        _stream_turn = ev.s1;
        _status_text = "思考中...";
        if (_stop_radio) _stop_radio();
        if (_stop_yt) _stop_yt();
        _refreshLeftPanel();
        break;

    case EvtType::Transcript:
        if (!ev.s1.empty()) {
            _addBubble(0, ev.s1);
        }
        break;

    case EvtType::StatusText:
        _status_text = ev.s1;
        _refreshLeftPanel();
        break;

    case EvtType::ReplyDelta:
        if (!ev.s1.empty()) {
            if (_stream_lbl && (_stream_turn.empty() || _stream_turn == ev.s2)) {
                lv_label_set_text(_stream_lbl, ev.s1.c_str());
                if (_chat_scroll) lv_obj_scroll_to_y(_chat_scroll, LV_COORD_MAX, LV_ANIM_OFF);
            } else {
                _stream_turn = ev.s2;
                _addBubble(1, ev.s1, true);
            }
        }
        break;

    case EvtType::ReplyFinal:
        if (!ev.s1.empty()) {
            if (ev.b1) {
                // interim 进度说明
                _addBubble(2, ev.s1);
            } else if (_stream_lbl && (_stream_turn.empty() || _stream_turn == ev.s2)) {
                lv_label_set_text(_stream_lbl, ev.s1.c_str());
                _stream_lbl = nullptr;
                if (_chat_scroll) lv_obj_scroll_to_y(_chat_scroll, LV_COORD_MAX, LV_ANIM_OFF);
            } else {
                _addBubble(1, ev.s1, false);
            }
        }
        break;

    case EvtType::TurnEnd:
        _stream_lbl = nullptr;
        _stream_turn.clear();
        _status_text.clear();
        _refreshLeftPanel();
        break;

    case EvtType::Notice:
        if (!ev.s1.empty()) {
            _status_text = ev.s1;
            _addBubble(2, ev.s1);
            _refreshLeftPanel();
        }
        break;

    case EvtType::ErrorMsg: {
        std::string msg = ev.s2.empty() ? ev.s1 : (ev.s1 + ": " + ev.s2);
        if (ev.s1 == "auth_failed") {
            msg += "（可在右上角「设置」重置密钥或在 OrangePi 执行 hermes gadget forget）";
        }
        _status_text = ev.s1;
        _addBubble(2, "错误 · " + msg);
        _refreshLeftPanel();
        break;
    }

    case EvtType::PromptOpen:
        if (!_interpret_on) {
            PromptData p;
            p.id = ev.s1; p.title = ev.s2; p.text = ev.s3;
            p.ttl_s = ev.i1; p.opened_ms = GetHAL()->millis();
            _openPromptModal(p);
        }
        break;

    case EvtType::PromptClose:
        if (_modal_kind == ModalKind::Prompt &&
            (ev.s1.empty() || ev.s1 == _cur_prompt.id)) {
            _closeModal();
        }
        break;

    case EvtType::ChoiceOpen:
        if (!_interpret_on) {
            ChoiceData c;
            c.id = ev.s1; c.title = ev.s2; c.options = std::move(ev.list);
            c.ttl_s = ev.i1; c.opened_ms = GetHAL()->millis();
            _openChoiceModal(c);
        }
        break;

    case EvtType::ChoiceClose:
        if (_modal_kind == ModalKind::Choice &&
            (ev.s1.empty() || ev.s1 == _cur_choice.id)) {
            _closeModal();
        }
        break;

    case EvtType::CardShow: {
        CardData c;
        c.title = ev.s1; c.body = ev.s2; c.id = ev.s3;
        c.ttl_s = ev.i1; c.progress = ev.i2;
        for (const auto& s : ev.list) {
            if (s.rfind("__QR__:", 0) == 0) c.qr = s.substr(7);
            else c.items.push_back(s);
        }
        c.expire_ms = (c.ttl_s > 0) ? (GetHAL()->millis() + (uint32_t)c.ttl_s * 1000u) : 0;
        _openCardModal(c);
        break;
    }

    case EvtType::ImageShow:
        if (ev.rgb565_buf) {
            _openImageModal(ev.rgb565_buf, ev.i1);
            ev.rgb565_buf = nullptr;
        }
        break;

    case EvtType::DashboardUpdate:
        _dash = std::move(ev.dash);
        _refreshHeader();
        if (_modal_kind == ModalKind::Dashboard) _openDashboardModal();
        break;

    case EvtType::InterpretChanged: {
        bool was_on = _interpret_on;
        _interpret_on = ev.b1;
        _interpret_label = ev.s1;
        if (_interpret_on && !was_on) {
            _closeModal();
            _clearChat();
            _addBubble(2, "已进入翻译模式: " + _interpret_label);
        } else if (!_interpret_on && was_on) {
            _addBubble(2, "已退出翻译模式");
        }
        _refreshRightMode();
        break;
    }

    case EvtType::ActionReq:
        _handleAction(ev.s1, ev.s2, ev.s3);
        break;
    }
}

// ═══════════════════════ 主界面构建 ══════════════════════════════════════

void AppHermes::_buildUi()
{
    _scr = lv_obj_create(nullptr);
    lv_obj_set_size(_scr, SCREEN_W, SCREEN_H);
    lv_obj_set_style_bg_color(_scr, lv_color_hex(C_BG), 0);
    lv_obj_set_style_bg_opa(_scr, LV_OPA_COVER, 0);
    lv_obj_clear_flag(_scr, LV_OBJ_FLAG_SCROLLABLE);

    // ── 顶栏 (y=0..72) ──
    lv_obj_t* hdr = lv_obj_create(_scr);
    lv_obj_set_size(hdr, SCREEN_W, HEADER_H);
    lv_obj_set_pos(hdr, 0, 0);
    lv_obj_set_style_bg_color(hdr, lv_color_hex(C_CARD0), 0);
    lv_obj_set_style_bg_opa(hdr, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(hdr, 0, 0);
    lv_obj_set_style_pad_all(hdr, 0, 0);
    lv_obj_clear_flag(hdr, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* title = lv_label_create(hdr);
    lv_label_set_text(title, "Hermes");
    lv_obj_set_style_text_font(title, zh_font_lg(), 0);
    lv_obj_set_style_text_color(title, lv_color_hex(C_ACCENT), 0);
    lv_obj_align(title, LV_ALIGN_LEFT_MID, 24, 0);

    // 状态胶囊 (点击可切 profile, 若服务端提供多 profile)
    lv_obj_t* st_pill = lv_obj_create(hdr);
    lv_obj_set_size(st_pill, 360, 44);
    lv_obj_align(st_pill, LV_ALIGN_LEFT_MID, 152, 0);
    lv_obj_set_style_bg_opa(st_pill, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(st_pill, 0, 0);
    lv_obj_set_style_pad_all(st_pill, 0, 0);
    lv_obj_clear_flag(st_pill, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(st_pill, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(st_pill, [](lv_event_t* e) {
        auto* self = static_cast<AppHermes*>(lv_event_get_user_data(e));
        if (self->_profiles.size() > 1) self->_openProfilesModal();
        else self->_openSettingsModal();
    }, LV_EVENT_CLICKED, this);

    _hdr_dot = lv_obj_create(st_pill);
    lv_obj_set_size(_hdr_dot, 14, 14);
    lv_obj_align(_hdr_dot, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_style_radius(_hdr_dot, 7, 0);
    lv_obj_set_style_border_width(_hdr_dot, 0, 0);
    lv_obj_set_style_bg_color(_hdr_dot, lv_color_hex(C_WARN), 0);
    lv_obj_clear_flag(_hdr_dot, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(_hdr_dot, LV_OBJ_FLAG_EVENT_BUBBLE);

    _hdr_status = lv_label_create(st_pill);
    lv_label_set_text(_hdr_status, "连接中...");
    lv_obj_set_style_text_font(_hdr_status, zh_font_md(), 0);
    lv_obj_set_style_text_color(_hdr_status, lv_color_hex(C_SOFT), 0);
    lv_obj_set_width(_hdr_status, 336);
    lv_label_set_long_mode(_hdr_status, LV_LABEL_LONG_DOT);
    lv_obj_align(_hdr_status, LV_ALIGN_LEFT_MID, 22, 0);
    lv_obj_clear_flag(_hdr_status, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(_hdr_status, LV_OBJ_FLAG_EVENT_BUBBLE);

    // 倒计时胶囊 (timer.start 激活时显示, 点击可消闹钟/取消)
    _hdr_timer_pill = lv_button_create(hdr);
    lv_obj_set_size(_hdr_timer_pill, 190, 46);
    lv_obj_align(_hdr_timer_pill, LV_ALIGN_RIGHT_MID, -430, 0);
    lv_obj_set_style_bg_color(_hdr_timer_pill, lv_color_hex(C_WARN), 0);
    lv_obj_set_style_radius(_hdr_timer_pill, 14, 0);
    lv_obj_add_flag(_hdr_timer_pill, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(_hdr_timer_pill, [](lv_event_t* e) {
        auto* self = static_cast<AppHermes*>(lv_event_get_user_data(e));
        self->_timer_running = false;
        self->_timer_ringing = false;
        self->_refreshTimerUi();
    }, LV_EVENT_CLICKED, this);
    _hdr_timer_lbl = lv_label_create(_hdr_timer_pill);
    lv_obj_set_style_text_font(_hdr_timer_lbl, zh_font_md(), 0);
    lv_obj_set_style_text_color(_hdr_timer_lbl, lv_color_hex(theme::ink_on(C_WARN)), 0);
    lv_obj_center(_hdr_timer_lbl);

    auto mk_hdr_btn = [&](const char* txt, int right_ofs, int w, uint32_t bg,
                          uint32_t fg, lv_event_cb_t cb, lv_obj_t** out_lbl = nullptr) {
        lv_obj_t* b = lv_button_create(hdr);
        lv_obj_set_size(b, w, 50);
        lv_obj_align(b, LV_ALIGN_RIGHT_MID, right_ofs, 0);
        lv_obj_set_style_bg_color(b, lv_color_hex(bg), 0);
        lv_obj_set_style_radius(b, 14, 0);
        lv_obj_set_style_shadow_width(b, 0, 0);
        lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, this);
        lv_obj_t* l = lv_label_create(b);
        lv_label_set_text(l, txt);
        lv_obj_set_style_text_font(l, zh_font_md(), 0);
        lv_obj_set_style_text_color(l, lv_color_hex(fg), 0);
        lv_obj_center(l);
        if (out_lbl) *out_lbl = l;
        return b;
    };

    mk_hdr_btn("设置", -20, 110, C_CARD2, C_TEXT, [](lv_event_t* e) {
        static_cast<AppHermes*>(lv_event_get_user_data(e))->_openSettingsModal();
    });
    mk_hdr_btn("新对话", -142, 126, C_CARD2, C_TEXT, [](lv_event_t* e) {
        static_cast<AppHermes*>(lv_event_get_user_data(e))->_sendNewSession();
    });
    _hdr_dash_btn = mk_hdr_btn("看板", -280, 126, C_CARD2, C_TEXT, [](lv_event_t* e) {
        static_cast<AppHermes*>(lv_event_get_user_data(e))->_openDashboardModal();
    }, &_hdr_dash_lbl);

    // ── 左侧状态 + 语音按钮卡 (x=20, y=84, w=340, h=616) ──
    lv_obj_t* left = lv_obj_create(_scr);
    lv_obj_set_pos(left, 20, HEADER_H + 12);
    lv_obj_set_size(left, LEFT_W, SCREEN_H - HEADER_H - 24);
    lv_obj_set_style_bg_color(left, lv_color_hex(C_CARD0), 0);
    lv_obj_set_style_bg_opa(left, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(left, 20, 0);
    lv_obj_set_style_border_width(left, 1, 0);
    lv_obj_set_style_border_color(left, lv_color_hex(C_BORDER), 0);
    lv_obj_set_style_pad_all(left, 0, 0);
    lv_obj_clear_flag(left, LV_OBJ_FLAG_SCROLLABLE);

    // 外呼吸环
    _orb_ring = lv_obj_create(left);
    lv_obj_set_size(_orb_ring, 176, 176);
    lv_obj_align(_orb_ring, LV_ALIGN_TOP_MID, 0, 26);
    lv_obj_set_style_radius(_orb_ring, 88, 0);
    lv_obj_set_style_bg_opa(_orb_ring, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(_orb_ring, 4, 0);
    lv_obj_set_style_border_color(_orb_ring, lv_color_hex(C_ACCENT), 0);
    lv_obj_set_style_border_opa(_orb_ring, LV_OPA_40, 0);
    lv_obj_clear_flag(_orb_ring, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(_orb_ring, LV_OBJ_FLAG_CLICKABLE);

    // 内表情圆脸
    _orb = lv_obj_create(left);
    lv_obj_set_size(_orb, 144, 144);
    lv_obj_align(_orb, LV_ALIGN_TOP_MID, 0, 42);
    lv_obj_set_style_radius(_orb, 72, 0);
    lv_obj_set_style_bg_color(_orb, lv_color_hex(C_HERO), 0);
    lv_obj_set_style_bg_opa(_orb, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(_orb, 4, 0);
    lv_obj_set_style_border_color(_orb, lv_color_hex(C_ACCENT), 0);
    lv_obj_set_style_pad_all(_orb, 0, 0);
    lv_obj_clear_flag(_orb, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(_orb, LV_OBJ_FLAG_CLICKABLE);

    // 双眼 + 嘴 (随状态与 face.set 动效)
    _orb_eye_l = lv_obj_create(_orb);
    lv_obj_set_size(_orb_eye_l, 16, 22);
    lv_obj_set_pos(_orb_eye_l, 42, 46);
    lv_obj_set_style_radius(_orb_eye_l, 8, 0);
    lv_obj_set_style_bg_color(_orb_eye_l, lv_color_hex(C_ACCENT), 0);
    lv_obj_set_style_border_width(_orb_eye_l, 0, 0);
    lv_obj_clear_flag(_orb_eye_l, LV_OBJ_FLAG_CLICKABLE);

    _orb_eye_r = lv_obj_create(_orb);
    lv_obj_set_size(_orb_eye_r, 16, 22);
    lv_obj_set_pos(_orb_eye_r, 78, 46);
    lv_obj_set_style_radius(_orb_eye_r, 8, 0);
    lv_obj_set_style_bg_color(_orb_eye_r, lv_color_hex(C_ACCENT), 0);
    lv_obj_set_style_border_width(_orb_eye_r, 0, 0);
    lv_obj_clear_flag(_orb_eye_r, LV_OBJ_FLAG_CLICKABLE);

    _orb_mouth = lv_obj_create(_orb);
    lv_obj_set_size(_orb_mouth, 36, 8);
    lv_obj_set_pos(_orb_mouth, 50, 90);
    lv_obj_set_style_radius(_orb_mouth, 4, 0);
    lv_obj_set_style_bg_color(_orb_mouth, lv_color_hex(C_ACCENT), 0);
    lv_obj_set_style_border_width(_orb_mouth, 0, 0);
    lv_obj_clear_flag(_orb_mouth, LV_OBJ_FLAG_CLICKABLE);

    _state_lbl = lv_label_create(left);
    lv_label_set_text(_state_lbl, "连接中...");
    lv_obj_set_style_text_font(_state_lbl, zh_font_lg(), 0);
    lv_obj_set_style_text_color(_state_lbl, lv_color_hex(C_TEXT), 0);
    lv_obj_set_width(_state_lbl, LEFT_W - 32);
    lv_obj_set_style_text_align(_state_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(_state_lbl, LV_ALIGN_TOP_MID, 0, 214);

    _sub_lbl = lv_label_create(left);
    lv_label_set_text(_sub_lbl, "");
    lv_obj_set_style_text_font(_sub_lbl, zh_font_sm(), 0);
    lv_obj_set_style_text_color(_sub_lbl, lv_color_hex(C_DIM), 0);
    lv_obj_set_width(_sub_lbl, LEFT_W - 32);
    lv_obj_set_height(_sub_lbl, 56);
    lv_label_set_long_mode(_sub_lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(_sub_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(_sub_lbl, LV_ALIGN_TOP_MID, 0, 256);

    // 实时麦克风电平条
    _mic_bar = lv_bar_create(left);
    lv_obj_set_size(_mic_bar, LEFT_W - 56, 10);
    lv_obj_align(_mic_bar, LV_ALIGN_TOP_MID, 0, 322);
    lv_bar_set_range(_mic_bar, 0, 100);
    lv_bar_set_value(_mic_bar, 0, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(_mic_bar, lv_color_hex(C_TRACK), LV_PART_MAIN);
    lv_obj_set_style_bg_color(_mic_bar, lv_color_hex(C_DANGER), LV_PART_INDICATOR);
    lv_obj_set_style_radius(_mic_bar, 5, LV_PART_MAIN);
    lv_obj_set_style_radius(_mic_bar, 5, LV_PART_INDICATOR);

    // 主语音按钮 (位于 y=84+352=436..576, 远离底缘上拨区 y>650)
    _talk_btn = lv_button_create(left);
    lv_obj_set_size(_talk_btn, LEFT_W - 44, 140);
    lv_obj_align(_talk_btn, LV_ALIGN_TOP_MID, 0, 352);
    lv_obj_set_style_radius(_talk_btn, 24, 0);
    lv_obj_set_style_bg_color(_talk_btn, lv_color_hex(C_ACCENT), 0);
    lv_obj_set_style_shadow_width(_talk_btn, 16, 0);
    lv_obj_set_style_shadow_opa(_talk_btn, LV_OPA_30, 0);
    lv_obj_add_event_cb(_talk_btn, [](lv_event_t* e) {
        auto* self = static_cast<AppHermes*>(lv_event_get_user_data(e));
        auto code = lv_event_get_code(e);
        if (!self->_tap_mode) {
            if (code == LV_EVENT_PRESSED) {
                self->_startRecording();
            } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
                if (self->_sess && self->_sess->mic_active.load()) {
                    self->_stopRecording(true);
                }
            }
        } else {
            if (code == LV_EVENT_CLICKED) {
                if (self->_sess && self->_sess->mic_active.load()) {
                    self->_stopRecording(true);
                } else {
                    self->_startRecording();
                }
            }
        }
    }, LV_EVENT_ALL, this);

    _talk_lbl = lv_label_create(_talk_btn);
    lv_label_set_text(_talk_lbl, "按住 说话");
    lv_obj_set_style_text_font(_talk_lbl, zh_font_lg(), 0);
    lv_obj_set_style_text_color(_talk_lbl, lv_color_hex(theme::ink_on(C_ACCENT)), 0);
    lv_obj_center(_talk_lbl);

    // 次按钮 (取消录音 / 停止回答 / 立即重连 / 切按住·点击模式)
    _sec_btn = lv_button_create(left);
    lv_obj_set_size(_sec_btn, LEFT_W - 44, 58);
    lv_obj_align(_sec_btn, LV_ALIGN_TOP_MID, 0, 512);
    lv_obj_set_style_radius(_sec_btn, 16, 0);
    lv_obj_set_style_bg_color(_sec_btn, lv_color_hex(C_CARD2), 0);
    lv_obj_set_style_shadow_width(_sec_btn, 0, 0);
    lv_obj_add_event_cb(_sec_btn, [](lv_event_t* e) {
        auto* self = static_cast<AppHermes*>(lv_event_get_user_data(e));
        if (self->_sess && self->_sess->mic_active.load()) {
            self->_stopRecording(false);
        } else if (self->_sess && (self->_sess->in_turn.load() || self->_sess->spk_playing.load())) {
            self->_sendCancel();
        } else if (self->_conn_state == ConnState::Disconnected) {
            if (self->_sess) self->_sess->reconnect_now.store(true);
        } else if (self->_conn_state == ConnState::Unpaired) {
            self->_openSettingsModal();
        } else {
            self->_tap_mode = !self->_tap_mode;
            GetHAL()->setConfig("hermes_tmode", self->_tap_mode ? "tap" : "hold");
            self->_refreshLeftPanel();
        }
    }, LV_EVENT_CLICKED, this);

    _sec_lbl = lv_label_create(_sec_btn);
    lv_label_set_text(_sec_lbl, "模式: 按住说话");
    lv_obj_set_style_text_font(_sec_lbl, zh_font_md(), 0);
    lv_obj_set_style_text_color(_sec_lbl, lv_color_hex(C_SOFT), 0);
    lv_obj_center(_sec_lbl);

    // ── 右侧区域容器 (x=376, y=84, w=884, h=616) ──
    lv_obj_t* right = lv_obj_create(_scr);
    lv_obj_set_pos(right, RIGHT_X, HEADER_H + 12);
    lv_obj_set_size(right, RIGHT_W, SCREEN_H - HEADER_H - 24);
    lv_obj_set_style_bg_opa(right, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(right, 0, 0);
    lv_obj_set_style_pad_all(right, 0, 0);
    lv_obj_clear_flag(right, LV_OBJ_FLAG_SCROLLABLE);

    // 翻译模式顶部横幅 (默认隐藏)
    _interp_bar = lv_obj_create(right);
    lv_obj_set_pos(_interp_bar, 0, 0);
    lv_obj_set_size(_interp_bar, RIGHT_W, 56);
    lv_obj_set_style_bg_color(_interp_bar, lv_color_hex(C_HERO), 0);
    lv_obj_set_style_radius(_interp_bar, 14, 0);
    lv_obj_set_style_border_width(_interp_bar, 1, 0);
    lv_obj_set_style_border_color(_interp_bar, lv_color_hex(C_ACCENT), 0);
    lv_obj_set_style_pad_all(_interp_bar, 0, 0);
    lv_obj_clear_flag(_interp_bar, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(_interp_bar, LV_OBJ_FLAG_HIDDEN);

    _interp_lbl = lv_label_create(_interp_bar);
    lv_label_set_text(_interp_lbl, "翻译模式");
    lv_obj_set_style_text_font(_interp_lbl, zh_font_md(), 0);
    lv_obj_set_style_text_color(_interp_lbl, lv_color_hex(C_ACCENT), 0);
    lv_obj_align(_interp_lbl, LV_ALIGN_LEFT_MID, 18, 0);

    lv_obj_t* flip_btn = lv_button_create(_interp_bar);
    lv_obj_set_size(flip_btn, 128, 42);
    lv_obj_align(flip_btn, LV_ALIGN_RIGHT_MID, -150, 0);
    lv_obj_set_style_bg_color(flip_btn, lv_color_hex(C_ACCENT), 0);
    lv_obj_set_style_radius(flip_btn, 10, 0);
    lv_obj_add_event_cb(flip_btn, [](lv_event_t* e) {
        auto* self = static_cast<AppHermes*>(lv_event_get_user_data(e));
        if (self->_sess) self->_sess->enqueueJson("{\"type\":\"interpret.flip\"}");
    }, LV_EVENT_CLICKED, this);
    lv_obj_t* fl = lv_label_create(flip_btn);
    lv_label_set_text(fl, "切换方向");
    lv_obj_set_style_text_font(fl, zh_font_sm(), 0);
    lv_obj_set_style_text_color(fl, lv_color_hex(theme::ink_on(C_ACCENT)), 0);
    lv_obj_center(fl);

    lv_obj_t* istop_btn = lv_button_create(_interp_bar);
    lv_obj_set_size(istop_btn, 128, 42);
    lv_obj_align(istop_btn, LV_ALIGN_RIGHT_MID, -12, 0);
    lv_obj_set_style_bg_color(istop_btn, lv_color_hex(C_DANGER), 0);
    lv_obj_set_style_radius(istop_btn, 10, 0);
    lv_obj_add_event_cb(istop_btn, [](lv_event_t* e) {
        auto* self = static_cast<AppHermes*>(lv_event_get_user_data(e));
        if (self->_sess) self->_sess->enqueueJson("{\"type\":\"interpret.stop\"}");
    }, LV_EVENT_CLICKED, this);
    lv_obj_t* isl = lv_label_create(istop_btn);
    lv_label_set_text(isl, "退出翻译");
    lv_obj_set_style_text_font(isl, zh_font_sm(), 0);
    lv_obj_set_style_text_color(isl, lv_color_hex(0xFFFFFF), 0);
    lv_obj_center(isl);

    // ── 配对卡片 (未配对时覆盖右侧区) ──
    _pair_panel = lv_obj_create(right);
    lv_obj_set_pos(_pair_panel, 0, 0);
    lv_obj_set_size(_pair_panel, RIGHT_W, SCREEN_H - HEADER_H - 24);
    lv_obj_set_style_bg_color(_pair_panel, lv_color_hex(C_CARD0), 0);
    lv_obj_set_style_radius(_pair_panel, 20, 0);
    lv_obj_set_style_border_width(_pair_panel, 1, 0);
    lv_obj_set_style_border_color(_pair_panel, lv_color_hex(C_BORDER), 0);
    lv_obj_set_style_pad_all(_pair_panel, 32, 0);
    lv_obj_clear_flag(_pair_panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(_pair_panel, LV_OBJ_FLAG_HIDDEN);

    _pair_title = lv_label_create(_pair_panel);
    lv_label_set_text(_pair_title, "请在 OrangePi 上批准设备配对");
    lv_obj_set_style_text_font(_pair_title, zh_font_lg(), 0);
    lv_obj_set_style_text_color(_pair_title, lv_color_hex(C_TEXT), 0);
    lv_obj_align(_pair_title, LV_ALIGN_TOP_MID, 0, 24);

    lv_obj_t* code_box = lv_obj_create(_pair_panel);
    lv_obj_set_size(code_box, 520, 120);
    lv_obj_align(code_box, LV_ALIGN_TOP_MID, 0, 100);
    lv_obj_set_style_bg_color(code_box, lv_color_hex(C_TRACK), 0);
    lv_obj_set_style_radius(code_box, 18, 0);
    lv_obj_set_style_border_width(code_box, 2, 0);
    lv_obj_set_style_border_color(code_box, lv_color_hex(C_ACCENT), 0);
    lv_obj_clear_flag(code_box, LV_OBJ_FLAG_SCROLLABLE);

    _pair_code_lbl = lv_label_create(code_box);
    lv_label_set_text(_pair_code_lbl, "--------");
    lv_obj_set_style_text_font(_pair_code_lbl, &lv_font_montserrat_42, 0);
    lv_obj_set_style_text_color(_pair_code_lbl, lv_color_hex(C_ACCENT), 0);
    lv_obj_center(_pair_code_lbl);

    lv_obj_t* cmd_box = lv_obj_create(_pair_panel);
    lv_obj_set_size(cmd_box, RIGHT_W - 100, 96);
    lv_obj_align(cmd_box, LV_ALIGN_TOP_MID, 0, 250);
    lv_obj_set_style_bg_color(cmd_box, lv_color_hex(C_CARD1), 0);
    lv_obj_set_style_radius(cmd_box, 14, 0);
    lv_obj_set_style_border_width(cmd_box, 0, 0);
    lv_obj_clear_flag(cmd_box, LV_OBJ_FLAG_SCROLLABLE);

    _pair_cmd_lbl = lv_label_create(cmd_box);
    lv_label_set_text(_pair_cmd_lbl, "正在等待服务端下发配对码...");
    lv_obj_set_style_text_font(_pair_cmd_lbl, zh_font_md(), 0);
    lv_obj_set_style_text_color(_pair_cmd_lbl, lv_color_hex(C_TEXT), 0);
    lv_obj_set_width(_pair_cmd_lbl, RIGHT_W - 140);
    lv_label_set_long_mode(_pair_cmd_lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(_pair_cmd_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(_pair_cmd_lbl);

    _pair_info_lbl = lv_label_create(_pair_panel);
    lv_label_set_text(_pair_info_lbl, "");
    lv_obj_set_style_text_font(_pair_info_lbl, zh_font_sm(), 0);
    lv_obj_set_style_text_color(_pair_info_lbl, lv_color_hex(C_DIM), 0);
    lv_obj_set_width(_pair_info_lbl, RIGHT_W - 100);
    lv_obj_set_style_text_align(_pair_info_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(_pair_info_lbl, LV_ALIGN_TOP_MID, 0, 380);

    // ── 对话面板 (已配对时显示) ──
    _chat_panel = lv_obj_create(right);
    lv_obj_set_pos(_chat_panel, 0, 0);
    lv_obj_set_size(_chat_panel, RIGHT_W, SCREEN_H - HEADER_H - 24);
    lv_obj_set_style_bg_opa(_chat_panel, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(_chat_panel, 0, 0);
    lv_obj_set_style_pad_all(_chat_panel, 0, 0);
    lv_obj_clear_flag(_chat_panel, LV_OBJ_FLAG_SCROLLABLE);

    _chat_scroll = lv_obj_create(_chat_panel);
    lv_obj_set_pos(_chat_scroll, 0, 0);
    lv_obj_set_size(_chat_scroll, RIGHT_W, 528);
    lv_obj_set_style_bg_color(_chat_scroll, lv_color_hex(C_CARD0), 0);
    lv_obj_set_style_radius(_chat_scroll, 20, 0);
    lv_obj_set_style_border_width(_chat_scroll, 1, 0);
    lv_obj_set_style_border_color(_chat_scroll, lv_color_hex(C_BORDER), 0);
    lv_obj_set_style_pad_all(_chat_scroll, 18, 0);
    lv_obj_set_style_pad_row(_chat_scroll, 14, 0);
    lv_obj_set_flex_flow(_chat_scroll, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(_chat_scroll, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(_chat_scroll, LV_SCROLLBAR_MODE_ACTIVE);
    lv_obj_clear_flag(_chat_scroll, LV_OBJ_FLAG_SCROLL_ELASTIC);

    // 输入行 (y=540..616)
    _input_row = lv_obj_create(_chat_panel);
    lv_obj_set_pos(_input_row, 0, 540);
    lv_obj_set_size(_input_row, RIGHT_W, 76);
    lv_obj_set_style_bg_opa(_input_row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(_input_row, 0, 0);
    lv_obj_set_style_pad_all(_input_row, 0, 0);
    lv_obj_clear_flag(_input_row, LV_OBJ_FLAG_SCROLLABLE);

    _input_ta = lv_textarea_create(_input_row);
    lv_obj_set_pos(_input_ta, 0, 4);
    lv_obj_set_size(_input_ta, RIGHT_W - 134, 68);
    lv_textarea_set_one_line(_input_ta, true);
    lv_textarea_set_placeholder_text(_input_ta, "输入消息给 Hermes，或左侧按住说话...");
    lv_obj_set_style_text_font(_input_ta, zh_font_md(), 0);
    lv_obj_set_style_bg_color(_input_ta, lv_color_hex(C_CARD1), 0);
    lv_obj_set_style_text_color(_input_ta, lv_color_hex(C_TEXT), 0);
    lv_obj_set_style_border_width(_input_ta, 1, 0);
    lv_obj_set_style_border_color(_input_ta, lv_color_hex(C_BORDER), 0);
    lv_obj_set_style_radius(_input_ta, 16, 0);
    lv_obj_set_style_pad_left(_input_ta, 18, 0);
    lv_obj_set_style_pad_top(_input_ta, 18, 0);
    lv_obj_add_event_cb(_input_ta, [](lv_event_t* e) {
        auto* self = static_cast<AppHermes*>(lv_event_get_user_data(e));
        auto code = lv_event_get_code(e);
        if (code == LV_EVENT_CLICKED) {
            self->_showKeyboard(self->_input_ta, false);
        } else if (code == LV_EVENT_READY) {
            self->_sendTextMessage();
        }
    }, LV_EVENT_ALL, this);

    _send_btn = lv_button_create(_input_row);
    lv_obj_set_pos(_send_btn, RIGHT_W - 120, 4);
    lv_obj_set_size(_send_btn, 120, 68);
    lv_obj_set_style_bg_color(_send_btn, lv_color_hex(C_ACCENT), 0);
    lv_obj_set_style_radius(_send_btn, 16, 0);
    lv_obj_add_event_cb(_send_btn, [](lv_event_t* e) {
        static_cast<AppHermes*>(lv_event_get_user_data(e))->_sendTextMessage();
    }, LV_EVENT_CLICKED, this);
    lv_obj_t* sl = lv_label_create(_send_btn);
    lv_label_set_text(sl, "发送");
    lv_obj_set_style_text_font(sl, zh_font_md(), 0);
    lv_obj_set_style_text_color(sl, lv_color_hex(theme::ink_on(C_ACCENT)), 0);
    lv_obj_center(sl);

    // 初始欢迎提示气泡
    _addBubble(2, "正在连接 " + _server_url + " ...");

    // ── 软键盘 (挂 _scr 顶层) ──
    _kb = lv_keyboard_create(_scr);
    lv_obj_set_size(_kb, SCREEN_W, KB_H);
    lv_obj_align(_kb, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_add_flag(_kb, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(_kb, [](lv_event_t* e) {
        auto* self = static_cast<AppHermes*>(lv_event_get_user_data(e));
        bool was_chat = (self->_kb_target == self->_input_ta && self->_modal_kind == ModalKind::None);
        self->_hideKeyboard();
        if (was_chat) self->_sendTextMessage();
    }, LV_EVENT_READY, this);
    lv_obj_add_event_cb(_kb, [](lv_event_t* e) {
        static_cast<AppHermes*>(lv_event_get_user_data(e))->_hideKeyboard();
    }, LV_EVENT_CANCEL, this);
}

// ═══════════════════════ UI 状态刷新 ═════════════════════════════════════

void AppHermes::_refreshHeader()
{
    if (!_hdr_dot || !_hdr_status) return;
    uint32_t dot_col = C_DANGER;
    std::string txt;
    switch (_conn_state) {
    case ConnState::Ready:
        dot_col = C_OK;
        txt = "已连接";
        if (!_profile.empty()) txt += " · " + _profile;
        if (_profiles.size() > 1) txt += " ▾";
        break;
    case ConnState::Unpaired:
        dot_col = C_WARN;
        txt = "等待配对 · " + _device_id;
        break;
    case ConnState::Connecting:
        dot_col = C_WARN;
        txt = "连接中...";
        break;
    case ConnState::Handshaking:
        dot_col = C_WARN;
        txt = "认证中...";
        break;
    case ConnState::Disconnected:
        dot_col = C_DANGER;
        txt = "未连接";
        break;
    }
    lv_obj_set_style_bg_color(_hdr_dot, lv_color_hex(dot_col), 0);
    lv_label_set_text(_hdr_status, txt.c_str());

    // 看板按钮显示活跃会话徽章
    if (_hdr_dash_lbl && _hdr_dash_btn) {
        int waiting = 0, busy = 0;
        for (const auto& s : _dash.sessions) {
            if (s.state == "waiting") ++waiting;
            else if (s.state == "busy") ++busy;
        }
        char buf[32];
        if (waiting > 0) {
            snprintf(buf, sizeof(buf), "看板(%d!)", waiting);
            lv_obj_set_style_bg_color(_hdr_dash_btn, lv_color_hex(C_WARN), 0);
            lv_obj_set_style_text_color(_hdr_dash_lbl, lv_color_hex(theme::ink_on(C_WARN)), 0);
        } else if (busy > 0) {
            snprintf(buf, sizeof(buf), "看板(%d)", busy);
            lv_obj_set_style_bg_color(_hdr_dash_btn, lv_color_hex(C_PRESS), 0);
            lv_obj_set_style_text_color(_hdr_dash_lbl, lv_color_hex(C_TEXT), 0);
        } else {
            snprintf(buf, sizeof(buf), "看板");
            lv_obj_set_style_bg_color(_hdr_dash_btn, lv_color_hex(C_CARD2), 0);
            lv_obj_set_style_text_color(_hdr_dash_lbl, lv_color_hex(C_TEXT), 0);
        }
        lv_label_set_text(_hdr_dash_lbl, buf);
    }
}

void AppHermes::_refreshLeftPanel()
{
    if (!_state_lbl || !_talk_btn || !_talk_lbl || !_sec_lbl || !_sec_btn) return;
    bool rec = _sess && _sess->mic_active.load();
    bool spk = _sess && _sess->spk_playing.load();
    bool thinking = _sess && _sess->in_turn.load();

    if (rec) {
        int ds = (int)((GetHAL()->millis() - _rec_start_ms) / 100);
        char buf[32];
        snprintf(buf, sizeof(buf), "聆听中 %d.%ds", ds / 10, ds % 10);
        lv_label_set_text(_state_lbl, buf);
        lv_obj_set_style_text_color(_state_lbl, lv_color_hex(C_DANGER), 0);

        lv_obj_set_style_bg_color(_talk_btn, lv_color_hex(C_DANGER), 0);
        lv_label_set_text(_talk_lbl, _tap_mode ? "点击 发送" : "松开 发送");
        lv_obj_set_style_text_color(_talk_lbl, lv_color_hex(0xFFFFFF), 0);

        lv_obj_set_style_bg_color(_sec_btn, lv_color_hex(C_CARD2), 0);
        lv_label_set_text(_sec_lbl, "取消录音");
    } else if (spk) {
        lv_label_set_text(_state_lbl, "播报中");
        lv_obj_set_style_text_color(_state_lbl, lv_color_hex(C_ACCENT), 0);

        lv_obj_set_style_bg_color(_talk_btn, lv_color_hex(C_ACCENT), 0);
        lv_label_set_text(_talk_lbl, _tap_mode ? "点击 打断" : "按住 打断");
        lv_obj_set_style_text_color(_talk_lbl, lv_color_hex(theme::ink_on(C_ACCENT)), 0);

        lv_obj_set_style_bg_color(_sec_btn, lv_color_hex(C_DANGER), 0);
        lv_label_set_text(_sec_lbl, "停止播报");
    } else if (thinking) {
        lv_label_set_text(_state_lbl, "思考中...");
        lv_obj_set_style_text_color(_state_lbl, lv_color_hex(C_ACCENT), 0);

        lv_obj_set_style_bg_color(_talk_btn, lv_color_hex(C_PRESS), 0);
        lv_label_set_text(_talk_lbl, _tap_mode ? "点击 说话" : "按住 说话");
        lv_obj_set_style_text_color(_talk_lbl, lv_color_hex(C_TEXT), 0);

        lv_obj_set_style_bg_color(_sec_btn, lv_color_hex(C_DANGER), 0);
        lv_label_set_text(_sec_lbl, "停止回答");
    } else if (_conn_state == ConnState::Ready) {
        lv_label_set_text(_state_lbl, "已就绪");
        lv_obj_set_style_text_color(_state_lbl, lv_color_hex(C_OK), 0);

        lv_obj_set_style_bg_color(_talk_btn, lv_color_hex(C_ACCENT), 0);
        lv_label_set_text(_talk_lbl, _tap_mode ? "点击 说话" : "按住 说话");
        lv_obj_set_style_text_color(_talk_lbl, lv_color_hex(theme::ink_on(C_ACCENT)), 0);

        lv_obj_set_style_bg_color(_sec_btn, lv_color_hex(C_CARD2), 0);
        lv_label_set_text(_sec_lbl, _tap_mode ? "模式: 点击说话" : "模式: 按住说话");
    } else if (_conn_state == ConnState::Unpaired) {
        lv_label_set_text(_state_lbl, "等待配对");
        lv_obj_set_style_text_color(_state_lbl, lv_color_hex(C_WARN), 0);

        lv_obj_set_style_bg_color(_talk_btn, lv_color_hex(C_TRACK), 0);
        lv_label_set_text(_talk_lbl, "配对后可用");
        lv_obj_set_style_text_color(_talk_lbl, lv_color_hex(C_DIM), 0);

        lv_obj_set_style_bg_color(_sec_btn, lv_color_hex(C_CARD2), 0);
        lv_label_set_text(_sec_lbl, "打开设置");
    } else {
        lv_label_set_text(_state_lbl, _conn_state == ConnState::Disconnected ? "未连接" : "连接中...");
        lv_obj_set_style_text_color(_state_lbl, lv_color_hex(C_WARN), 0);

        lv_obj_set_style_bg_color(_talk_btn, lv_color_hex(C_TRACK), 0);
        lv_label_set_text(_talk_lbl, "等待连接");
        lv_obj_set_style_text_color(_talk_lbl, lv_color_hex(C_DIM), 0);

        lv_obj_set_style_bg_color(_sec_btn, lv_color_hex(C_CARD2), 0);
        lv_label_set_text(_sec_lbl, "立即重连");
    }

    if (_sub_lbl) {
        lv_label_set_text(_sub_lbl, _status_text.c_str());
    }
}

void AppHermes::_refreshOrb()
{
    if (!_orb || !_orb_ring || !_orb_eye_l || !_orb_eye_r || !_orb_mouth) return;
    bool rec = _sess && _sess->mic_active.load();
    bool spk = _sess && _sess->spk_playing.load();
    bool thinking = _sess && _sess->in_turn.load();

    uint32_t col = C_ACCENT;
    if (rec) col = C_DANGER;
    else if (_conn_state == ConnState::Disconnected) col = C_DIM;
    else if (_conn_state == ConnState::Unpaired) col = C_WARN;
    else if (_expr == Expression::Alert) col = C_DANGER;
    else if (_expr == Expression::Happy) col = C_OK;

    lv_obj_set_style_border_color(_orb, lv_color_hex(col), 0);
    lv_obj_set_style_border_color(_orb_ring, lv_color_hex(col), 0);
    lv_obj_set_style_bg_color(_orb_eye_l, lv_color_hex(col), 0);
    lv_obj_set_style_bg_color(_orb_eye_r, lv_color_hex(col), 0);
    lv_obj_set_style_bg_color(_orb_mouth, lv_color_hex(col), 0);

    // 外环脉冲透明度
    lv_opa_t ring_opa = LV_OPA_30;
    if (rec || spk || thinking) {
        int s = (_anim_phase % 8);
        ring_opa = (s < 4) ? (lv_opa_t)(LV_OPA_20 + s * 45) : (lv_opa_t)(LV_OPA_20 + (7 - s) * 45);
    }
    lv_obj_set_style_border_opa(_orb_ring, ring_opa, 0);

    // 眨眼与表情形态
    bool blink = (!rec && !spk && (_anim_phase % 32 == 0));
    int eye_h = blink ? 4 : 22;
    int eye_y = blink ? 55 : 46;
    if (_expr == Expression::Sleepy) { eye_h = 6; eye_y = 56; }
    else if (_expr == Expression::Alert) { eye_h = 28; eye_y = 42; }

    int eye_dx = 0;
    if (thinking) {
        int p = _anim_phase % 12;
        eye_dx = (p < 4) ? -6 : (p < 8 ? 6 : 0);
    }
    lv_obj_set_size(_orb_eye_l, 16, eye_h);
    lv_obj_set_pos(_orb_eye_l, 42 + eye_dx, eye_y);
    lv_obj_set_size(_orb_eye_r, 16, eye_h);
    lv_obj_set_pos(_orb_eye_r, 78 + eye_dx, eye_y);

    // 嘴型: 说话/录音动态开合, 或跟随表情
    int mw = 36, mh = 8, my = 90;
    if (spk) {
        mh = (_anim_phase & 1) ? 20 : 10;
        mw = (_anim_phase & 1) ? 32 : 24;
        my = 86;
    } else if (rec) {
        int lv = _sess ? _sess->mic_level.load() : 0;
        mh = 8 + lv / 6;
        mw = 24 + lv / 5;
        my = 88 - mh / 4;
    } else if (_expr == Expression::Happy) {
        mw = 44; mh = 12; my = 88;
    } else if (_expr == Expression::Confused) {
        mw = 20; mh = 6; my = 92;
    } else if (_expr == Expression::Alert) {
        mw = 18; mh = 18; my = 86;
    }
    lv_obj_set_size(_orb_mouth, mw, mh);
    lv_obj_set_pos(_orb_mouth, (136 - mw) / 2, my);
}

void AppHermes::_refreshRightMode()
{
    if (!_pair_panel || !_chat_panel || !_interp_bar || !_chat_scroll) return;

    bool show_pair = (_conn_state == ConnState::Unpaired);
    if (show_pair) {
        lv_obj_clear_flag(_pair_panel, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(_chat_panel, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(_interp_bar, LV_OBJ_FLAG_HIDDEN);

        if (_unpaired_reason == "routed") {
            lv_label_set_text(_pair_title, "设备路由被拒绝");
            lv_label_set_text(_pair_code_lbl, "ROUTED");
            lv_label_set_text(_pair_cmd_lbl, "网关路由配置阻止此设备连接，请检查 OrangePi Hermes 路由设置");
        } else if (!_pairing_code.empty()) {
            lv_label_set_text(_pair_title, "请在 OrangePi 上执行配对批准命令");
            lv_label_set_text(_pair_code_lbl, _pairing_code.c_str());
            std::string cmd = _pairing_cmd.empty()
                                  ? ("hermes pairing approve gadget " + _pairing_code)
                                  : _pairing_cmd;
            lv_label_set_text(_pair_cmd_lbl, cmd.c_str());
        } else {
            lv_label_set_text(_pair_title, "等待服务端下发配对码...");
            lv_label_set_text(_pair_code_lbl, "--------");
            lv_label_set_text(_pair_cmd_lbl, "若未收到配对码，请在 OrangePi 运行 hermes gadget pair");
        }
        std::string info = "设备 ID: " + _device_id + "    服务器: " + _server_url;
        lv_label_set_text(_pair_info_lbl, info.c_str());
        return;
    }

    lv_obj_add_flag(_pair_panel, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(_chat_panel, LV_OBJ_FLAG_HIDDEN);

    if (_interpret_on) {
        lv_obj_clear_flag(_interp_bar, LV_OBJ_FLAG_HIDDEN);
        std::string itxt = "翻译模式: " + _interpret_label;
        lv_label_set_text(_interp_lbl, itxt.c_str());
        lv_obj_set_pos(_chat_scroll, 0, 66);
        lv_obj_set_size(_chat_scroll, RIGHT_W, 462);
    } else {
        lv_obj_add_flag(_interp_bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_pos(_chat_scroll, 0, 0);
        lv_obj_set_size(_chat_scroll, RIGHT_W, 528);
    }
}

void AppHermes::_refreshTimerUi()
{
    if (!_hdr_timer_pill || !_hdr_timer_lbl) return;
    const uint32_t now = GetHAL()->millis();

    if (_timer_running) {
        int32_t diff = (int32_t)(_timer_end_ms - now);
        if (diff <= 0) {
            _timer_running = false;
            _timer_ringing = true;
            _timer_alarm_end_ms = now + 60000;
            _timer_next_beep_ms = now;
            // 上报 timer.done 事件 (notify: false, 协议约定)
            if (_sess) {
                PsramJson ev = {
                    {"type", "event"}, {"name", "timer.done"},
                    {"data", {{"label", _timer_label}}}, {"notify", false}
                };
                auto s = ev.dump();
                _sess->enqueueJson(std::string(s.data(), s.size()));
            }
            _addBubble(2, _timer_label.empty() ? "计时结束！" : ("计时结束: " + _timer_label));
        } else {
            int rem = (diff + 999) / 1000;
            char buf[48];
            if (rem >= 3600) snprintf(buf, sizeof(buf), "%d:%02d:%02d", rem / 3600, (rem % 3600) / 60, rem % 60);
            else snprintf(buf, sizeof(buf), "%02d:%02d", rem / 60, rem % 60);
            lv_label_set_text(_hdr_timer_lbl, buf);
            lv_obj_set_style_bg_color(_hdr_timer_pill, lv_color_hex(C_WARN), 0);
            lv_obj_clear_flag(_hdr_timer_pill, LV_OBJ_FLAG_HIDDEN);
            return;
        }
    }

    if (_timer_ringing) {
        if ((int32_t)(now - _timer_alarm_end_ms) < 0 && (int32_t)(now - _timer_next_beep_ms) >= 0) {
            _timer_next_beep_ms = now + 1500;
            if (_sess && !_sess->spk_playing.load() && !_sess->mic_active.load()) {
                _sess->spk_beep.store(true);
                _sess->spk_cv.notify_one();
            }
        }
        bool flash = ((_anim_phase / 2) & 1) != 0;
        lv_obj_set_style_bg_color(_hdr_timer_pill, lv_color_hex(flash ? C_OK : C_DANGER), 0);
        std::string t = _timer_label.empty() ? "时间到!" : (_timer_label + " 到!");
        lv_label_set_text(_hdr_timer_lbl, t.c_str());
        lv_obj_clear_flag(_hdr_timer_pill, LV_OBJ_FLAG_HIDDEN);
        return;
    }

    lv_obj_add_flag(_hdr_timer_pill, LV_OBJ_FLAG_HIDDEN);
}

// ── 聊天气泡 (role: 0=用户右对齐, 1=Hermes左对齐, 2=居中系统提示) ──────────
void AppHermes::_addBubble(int role, const std::string& text, bool is_stream)
{
    if (!_chat_scroll) return;

    while (_chat_bubble_count >= kMaxChatBubbles && lv_obj_get_child_count(_chat_scroll) > 0) {
        lv_obj_t* old = lv_obj_get_child(_chat_scroll, 0);
        if (_stream_lbl && lv_obj_get_parent(_stream_lbl) == old) _stream_lbl = nullptr;
        lv_obj_delete(old);
        --_chat_bubble_count;
    }

    lv_obj_t* row = lv_obj_create(_chat_scroll);
    lv_obj_set_width(row, LV_PCT(100));
    lv_obj_set_height(row, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);

    if (role == 2) {
        lv_obj_t* l = lv_label_create(row);
        lv_label_set_text(l, text.c_str());
        // 提示气泡 20→24px (2026-12-20 用户: 显示内容字体调大; 三档同出
        // puhui_common 字符集家族, 升档不丢字)
        lv_obj_set_style_text_font(l, zh_font_md(), 0);
        lv_obj_set_style_text_color(l, lv_color_hex(C_DIM), 0);
        lv_obj_set_width(l, RIGHT_W - 80);
        lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_align(l, LV_ALIGN_CENTER, 0, 0);
    } else {
        lv_obj_t* bub = lv_obj_create(row);
        lv_obj_set_width(bub, LV_SIZE_CONTENT);
        lv_obj_set_style_max_width(bub, 740, 0);
        lv_obj_set_height(bub, LV_SIZE_CONTENT);
        lv_obj_set_style_radius(bub, 16, 0);
        lv_obj_set_style_pad_ver(bub, 12, 0);
        lv_obj_set_style_pad_hor(bub, 16, 0);
        lv_obj_clear_flag(bub, LV_OBJ_FLAG_SCROLLABLE);

        if (role == 0) {
            lv_obj_set_style_bg_color(bub, lv_color_hex(C_PRESS), 0);
            lv_obj_set_style_border_width(bub, 0, 0);
            lv_obj_align(bub, LV_ALIGN_RIGHT_MID, 0, 0);
        } else {
            lv_obj_set_style_bg_color(bub, lv_color_hex(C_CARD1), 0);
            lv_obj_set_style_border_width(bub, 1, 0);
            lv_obj_set_style_border_color(bub, lv_color_hex(C_BORDER), 0);
            lv_obj_align(bub, LV_ALIGN_LEFT_MID, 0, 0);
        }

        lv_obj_t* l = lv_label_create(bub);
        lv_label_set_text(l, text.c_str());
        lv_obj_set_style_text_font(l, zh_font_lg(), 0);   // 消息气泡 24→30px
        lv_obj_set_style_text_color(l, lv_color_hex(C_TEXT), 0);
        lv_obj_set_style_max_width(l, 700, 0);
        lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
        if (is_stream) _stream_lbl = l;
    }

    ++_chat_bubble_count;
    lv_obj_scroll_to_y(_chat_scroll, LV_COORD_MAX, LV_ANIM_OFF);
}

void AppHermes::_clearChat()
{
    if (_chat_scroll) lv_obj_clean(_chat_scroll);
    _stream_lbl = nullptr;
    _stream_turn.clear();
    _chat_bubble_count = 0;
}

// ═══════════════════════ 弹窗层 (单所有者 async 销毁) ═════════════════════

void AppHermes::_closeModal()
{
    _hideKeyboard();
    if (_modal) {
        lv_obj_delete_async(_modal);
        _modal = nullptr;
    }
    _modal_card = nullptr;
    _modal_ttl_lbl = nullptr;
    _set_srv_ta = _set_name_ta = _set_tok_ta = _set_mode_lbl = nullptr;
    _modal_kind = ModalKind::None;
    if (_cur_img_buf) {
        // 图片对象异步删完前不释放缓冲: 把释放挂 lv_async_call 保证晚于 lv_obj_delete_async
        void* old = _cur_img_buf;
        _cur_img_buf = nullptr;
        lv_async_call([](void* u) { rgb565::release(u); }, old);
    }
}

static lv_obj_t* create_backdrop(lv_obj_t* parent, bool click_dismiss, AppHermes* app,
                                 lv_event_cb_t dismiss_cb)
{
    lv_obj_t* bg = lv_obj_create(parent);
    lv_obj_set_size(bg, 1280, 720);
    lv_obj_set_pos(bg, 0, 0);
    lv_obj_set_style_bg_color(bg, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(bg, LV_OPA_70, 0);
    lv_obj_set_style_border_width(bg, 0, 0);
    lv_obj_set_style_radius(bg, 0, 0);
    lv_obj_set_style_pad_all(bg, 0, 0);
    lv_obj_clear_flag(bg, LV_OBJ_FLAG_SCROLLABLE);
    if (click_dismiss && dismiss_cb) {
        lv_obj_add_flag(bg, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(bg, dismiss_cb, LV_EVENT_CLICKED, app);
    }
    return bg;
}

void AppHermes::_openPromptModal(const PromptData& p)
{
    _closeModal();
    _cur_prompt = p;
    _modal_kind = ModalKind::Prompt;
    _modal = create_backdrop(_scr, false, this, nullptr);

    _modal_card = lv_obj_create(_modal);
    lv_obj_set_size(_modal_card, 860, 440);
    lv_obj_center(_modal_card);
    lv_obj_set_style_bg_color(_modal_card, lv_color_hex(C_CARD0), 0);
    lv_obj_set_style_radius(_modal_card, 22, 0);
    lv_obj_set_style_border_width(_modal_card, 2, 0);
    lv_obj_set_style_border_color(_modal_card, lv_color_hex(C_WARN), 0);
    lv_obj_set_style_pad_all(_modal_card, 28, 0);
    lv_obj_clear_flag(_modal_card, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* tl = lv_label_create(_modal_card);
    lv_label_set_text(tl, p.title.empty() ? "确认操作" : p.title.c_str());
    lv_obj_set_style_text_font(tl, zh_font_lg(), 0);
    lv_obj_set_style_text_color(tl, lv_color_hex(C_WARN), 0);
    lv_obj_align(tl, LV_ALIGN_TOP_LEFT, 0, 0);

    _modal_ttl_lbl = lv_label_create(_modal_card);
    lv_label_set_text(_modal_ttl_lbl, "");
    lv_obj_set_style_text_font(_modal_ttl_lbl, zh_font_sm(), 0);
    lv_obj_set_style_text_color(_modal_ttl_lbl, lv_color_hex(C_DIM), 0);
    lv_obj_align(_modal_ttl_lbl, LV_ALIGN_TOP_RIGHT, 0, 6);

    lv_obj_t* body_box = lv_obj_create(_modal_card);
    lv_obj_set_size(body_box, 800, 220);
    lv_obj_align(body_box, LV_ALIGN_TOP_MID, 0, 56);
    lv_obj_set_style_bg_color(body_box, lv_color_hex(C_TRACK), 0);
    lv_obj_set_style_radius(body_box, 14, 0);
    lv_obj_set_style_border_width(body_box, 0, 0);
    lv_obj_set_style_pad_all(body_box, 16, 0);
    lv_obj_set_scroll_dir(body_box, LV_DIR_VER);

    lv_obj_t* bl = lv_label_create(body_box);
    lv_label_set_text(bl, p.text.c_str());
    lv_obj_set_style_text_font(bl, zh_font_md(), 0);
    lv_obj_set_style_text_color(bl, lv_color_hex(C_TEXT), 0);
    lv_obj_set_width(bl, 760);
    lv_label_set_long_mode(bl, LV_LABEL_LONG_WRAP);

    lv_obj_t* no_btn = lv_button_create(_modal_card);
    lv_obj_set_size(no_btn, 360, 74);
    lv_obj_align(no_btn, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    lv_obj_set_style_bg_color(no_btn, lv_color_hex(C_DANGER), 0);
    lv_obj_set_style_radius(no_btn, 16, 0);
    lv_obj_add_event_cb(no_btn, [](lv_event_t* e) {
        auto* self = static_cast<AppHermes*>(lv_event_get_user_data(e));
        if (GetHAL()->millis() - self->_cur_prompt.opened_ms < kGuardMs) return;
        std::string id = self->_cur_prompt.id;
        self->_closeModal();
        self->_sendPromptReply(id, false);
    }, LV_EVENT_CLICKED, this);
    lv_obj_t* nl = lv_label_create(no_btn);
    lv_label_set_text(nl, "拒绝 (No)");
    lv_obj_set_style_text_font(nl, zh_font_lg(), 0);
    lv_obj_set_style_text_color(nl, lv_color_hex(0xFFFFFF), 0);
    lv_obj_center(nl);

    lv_obj_t* yes_btn = lv_button_create(_modal_card);
    lv_obj_set_size(yes_btn, 360, 74);
    lv_obj_align(yes_btn, LV_ALIGN_BOTTOM_RIGHT, 0, 0);
    lv_obj_set_style_bg_color(yes_btn, lv_color_hex(C_OK), 0);
    lv_obj_set_style_radius(yes_btn, 16, 0);
    lv_obj_add_event_cb(yes_btn, [](lv_event_t* e) {
        auto* self = static_cast<AppHermes*>(lv_event_get_user_data(e));
        if (GetHAL()->millis() - self->_cur_prompt.opened_ms < kGuardMs) return;
        std::string id = self->_cur_prompt.id;
        self->_closeModal();
        self->_sendPromptReply(id, true);
    }, LV_EVENT_CLICKED, this);
    lv_obj_t* yl = lv_label_create(yes_btn);
    lv_label_set_text(yl, "允许一次 (Yes)");
    lv_obj_set_style_text_font(yl, zh_font_lg(), 0);
    lv_obj_set_style_text_color(yl, lv_color_hex(theme::ink_on(C_OK)), 0);
    lv_obj_center(yl);
}

void AppHermes::_openChoiceModal(const ChoiceData& c)
{
    _closeModal();
    _cur_choice = c;
    _modal_kind = ModalKind::Choice;
    _modal = create_backdrop(_scr, false, this, nullptr);

    int n = (int)c.options.size();
    int card_h = std::min(620, 180 + n * 74);
    _modal_card = lv_obj_create(_modal);
    lv_obj_set_size(_modal_card, 840, card_h);
    lv_obj_center(_modal_card);
    lv_obj_set_style_bg_color(_modal_card, lv_color_hex(C_CARD0), 0);
    lv_obj_set_style_radius(_modal_card, 22, 0);
    lv_obj_set_style_border_width(_modal_card, 2, 0);
    lv_obj_set_style_border_color(_modal_card, lv_color_hex(C_ACCENT), 0);
    lv_obj_set_style_pad_all(_modal_card, 24, 0);
    lv_obj_clear_flag(_modal_card, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* tl = lv_label_create(_modal_card);
    lv_label_set_text(tl, c.title.c_str());
    lv_obj_set_style_text_font(tl, zh_font_lg(), 0);
    lv_obj_set_style_text_color(tl, lv_color_hex(C_TEXT), 0);
    lv_obj_set_width(tl, 680);
    lv_label_set_long_mode(tl, LV_LABEL_LONG_WRAP);
    lv_obj_align(tl, LV_ALIGN_TOP_LEFT, 0, 0);

    _modal_ttl_lbl = lv_label_create(_modal_card);
    lv_label_set_text(_modal_ttl_lbl, "");
    lv_obj_set_style_text_font(_modal_ttl_lbl, zh_font_sm(), 0);
    lv_obj_set_style_text_color(_modal_ttl_lbl, lv_color_hex(C_DIM), 0);
    lv_obj_align(_modal_ttl_lbl, LV_ALIGN_TOP_RIGHT, 0, 6);

    lv_obj_t* list = lv_obj_create(_modal_card);
    lv_obj_set_size(list, 790, card_h - 156);
    lv_obj_align(list, LV_ALIGN_TOP_MID, 0, 62);
    lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(list, 0, 0);
    lv_obj_set_style_pad_all(list, 0, 0);
    lv_obj_set_style_pad_row(list, 10, 0);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);

    struct OptReq { AppHermes* app; int idx; };
    for (int i = 0; i < n; ++i) {
        lv_obj_t* b = lv_button_create(list);
        lv_obj_set_size(b, 780, 62);
        lv_obj_set_style_bg_color(b, lv_color_hex(C_CARD1), 0);
        lv_obj_set_style_radius(b, 14, 0);
        lv_obj_set_style_border_width(b, 1, 0);
        lv_obj_set_style_border_color(b, lv_color_hex(C_BORDER), 0);
        auto* req = new OptReq{this, i};
        lv_obj_add_event_cb(b, [](lv_event_t* e) {
            auto* r = static_cast<OptReq*>(lv_event_get_user_data(e));
            if (GetHAL()->millis() - r->app->_cur_choice.opened_ms < kGuardMs) return;
            std::string id = r->app->_cur_choice.id;
            int idx = r->idx;
            r->app->_closeModal();
            r->app->_sendChoiceReply(id, idx, false);
        }, LV_EVENT_CLICKED, req);
        lv_obj_add_event_cb(b, [](lv_event_t* e) {
            delete static_cast<OptReq*>(lv_event_get_user_data(e));
        }, LV_EVENT_DELETE, req);

        lv_obj_t* l = lv_label_create(b);
        lv_label_set_text(l, c.options[i].c_str());
        lv_obj_set_style_text_font(l, zh_font_md(), 0);
        lv_obj_set_style_text_color(l, lv_color_hex(C_TEXT), 0);
        lv_obj_align(l, LV_ALIGN_LEFT_MID, 16, 0);
    }

    lv_obj_t* cbtn = lv_button_create(_modal_card);
    lv_obj_set_size(cbtn, 200, 54);
    lv_obj_align(cbtn, LV_ALIGN_BOTTOM_RIGHT, 0, 0);
    lv_obj_set_style_bg_color(cbtn, lv_color_hex(C_CARD2), 0);
    lv_obj_set_style_radius(cbtn, 14, 0);
    lv_obj_add_event_cb(cbtn, [](lv_event_t* e) {
        auto* self = static_cast<AppHermes*>(lv_event_get_user_data(e));
        if (GetHAL()->millis() - self->_cur_choice.opened_ms < kGuardMs) return;
        std::string id = self->_cur_choice.id;
        self->_closeModal();
        self->_sendChoiceReply(id, -1, true);
    }, LV_EVENT_CLICKED, this);
    lv_obj_t* cl = lv_label_create(cbtn);
    lv_label_set_text(cl, "取消");
    lv_obj_set_style_text_font(cl, zh_font_md(), 0);
    lv_obj_set_style_text_color(cl, lv_color_hex(C_SOFT), 0);
    lv_obj_center(cl);
}

void AppHermes::_openCardModal(const CardData& c)
{
    _closeModal();
    _cur_card = c;
    _modal_kind = ModalKind::Card;
    _modal = create_backdrop(_scr, true, this, [](lv_event_t* e) {
        if (lv_event_get_target(e) == lv_event_get_current_target(e)) {
            static_cast<AppHermes*>(lv_event_get_user_data(e))->_closeModal();
        }
    });

    _modal_card = lv_obj_create(_modal);
    lv_obj_set_size(_modal_card, 880, 560);
    lv_obj_center(_modal_card);
    lv_obj_set_style_bg_color(_modal_card, lv_color_hex(C_CARD0), 0);
    lv_obj_set_style_radius(_modal_card, 22, 0);
    lv_obj_set_style_border_width(_modal_card, 2, 0);
    lv_obj_set_style_border_color(_modal_card, lv_color_hex(C_ACCENT), 0);
    lv_obj_set_style_pad_all(_modal_card, 26, 0);
    lv_obj_clear_flag(_modal_card, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* tl = lv_label_create(_modal_card);
    lv_label_set_text(tl, c.title.empty() ? "Hermes 卡片" : c.title.c_str());
    lv_obj_set_style_text_font(tl, zh_font_lg(), 0);
    lv_obj_set_style_text_color(tl, lv_color_hex(C_ACCENT), 0);
    lv_obj_align(tl, LV_ALIGN_TOP_LEFT, 0, 0);

    lv_obj_t* close_b = lv_button_create(_modal_card);
    lv_obj_set_size(close_b, 108, 46);
    lv_obj_align(close_b, LV_ALIGN_TOP_RIGHT, 0, -4);
    lv_obj_set_style_bg_color(close_b, lv_color_hex(C_CARD2), 0);
    lv_obj_set_style_radius(close_b, 12, 0);
    lv_obj_add_event_cb(close_b, [](lv_event_t* e) {
        static_cast<AppHermes*>(lv_event_get_user_data(e))->_closeModal();
    }, LV_EVENT_CLICKED, this);
    lv_obj_t* xlb = lv_label_create(close_b);
    lv_label_set_text(xlb, "关闭");
    lv_obj_set_style_text_font(xlb, zh_font_md(), 0);
    lv_obj_set_style_text_color(xlb, lv_color_hex(C_TEXT), 0);
    lv_obj_center(xlb);

    int y = 56;
    if (c.progress >= 0) {
        lv_obj_t* bar = lv_bar_create(_modal_card);
        lv_obj_set_size(bar, 720, 22);
        lv_obj_set_pos(bar, 0, y);
        lv_bar_set_range(bar, 0, 100);
        lv_bar_set_value(bar, c.progress, LV_ANIM_OFF);
        lv_obj_set_style_bg_color(bar, lv_color_hex(C_TRACK), LV_PART_MAIN);
        lv_obj_set_style_bg_color(bar, lv_color_hex(C_ACCENT), LV_PART_INDICATOR);
        lv_obj_set_style_radius(bar, 11, LV_PART_MAIN);
        lv_obj_set_style_radius(bar, 11, LV_PART_INDICATOR);

        lv_obj_t* pl = lv_label_create(_modal_card);
        char pb[16];
        snprintf(pb, sizeof(pb), "%d%%", c.progress);
        lv_label_set_text(pl, pb);
        lv_obj_set_style_text_font(pl, zh_font_md(), 0);
        lv_obj_set_style_text_color(pl, lv_color_hex(C_ACCENT), 0);
        lv_obj_set_pos(pl, 736, y - 3);
        y += 38;
    }

    if (!c.qr.empty()) {
#ifndef PLATFORM_BUILD_DESKTOP
        lv_obj_t* qr = lv_qrcode_create(_modal_card);
        lv_qrcode_set_size(qr, 280);
        lv_qrcode_set_dark_color(qr, lv_color_hex(0x000000));
        lv_qrcode_set_light_color(qr, lv_color_hex(0xFFFFFF));
        lv_qrcode_update(qr, c.qr.data(), (uint32_t)c.qr.size());
        lv_obj_set_style_border_width(qr, 10, 0);
        lv_obj_set_style_border_color(qr, lv_color_hex(0xFFFFFF), 0);
        lv_obj_align(qr, LV_ALIGN_TOP_MID, 0, y + 12);
        y += 316;
#endif
        if (!c.body.empty()) {
            lv_obj_t* bl = lv_label_create(_modal_card);
            lv_label_set_text(bl, c.body.c_str());
            lv_obj_set_style_text_font(bl, zh_font_md(), 0);
            lv_obj_set_style_text_color(bl, lv_color_hex(C_SOFT), 0);
            lv_obj_set_width(bl, 820);
            lv_obj_set_style_text_align(bl, LV_TEXT_ALIGN_CENTER, 0);
            lv_obj_align(bl, LV_ALIGN_TOP_MID, 0, y);
        }
        return;
    }

    lv_obj_t* sc = lv_obj_create(_modal_card);
    lv_obj_set_pos(sc, 0, y);
    lv_obj_set_size(sc, 828, 508 - y);
    lv_obj_set_style_bg_opa(sc, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(sc, 0, 0);
    lv_obj_set_style_pad_all(sc, 0, 0);
    lv_obj_set_style_pad_row(sc, 10, 0);
    lv_obj_set_flex_flow(sc, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(sc, LV_DIR_VER);

    if (!c.body.empty()) {
        lv_obj_t* bl = lv_label_create(sc);
        lv_label_set_text(bl, c.body.c_str());
        lv_obj_set_style_text_font(bl, zh_font_md(), 0);
        lv_obj_set_style_text_color(bl, lv_color_hex(C_TEXT), 0);
        lv_obj_set_width(bl, 810);
        lv_label_set_long_mode(bl, LV_LABEL_LONG_WRAP);
    }
    for (const auto& item : c.items) {
        lv_obj_t* il = lv_label_create(sc);
        std::string line = "• " + item;
        lv_label_set_text(il, line.c_str());
        lv_obj_set_style_text_font(il, zh_font_md(), 0);
        lv_obj_set_style_text_color(il, lv_color_hex(C_SOFT), 0);
        lv_obj_set_width(il, 810);
        lv_label_set_long_mode(il, LV_LABEL_LONG_WRAP);
    }
}

void AppHermes::_openImageModal(void* rgb565_buf, int ttl_s)
{
    _closeModal();
    _cur_img_buf = rgb565_buf;
    _img_expire_ms = (ttl_s > 0) ? (GetHAL()->millis() + (uint32_t)ttl_s * 1000u) : 0;
    _modal_kind = ModalKind::Image;
    _modal = create_backdrop(_scr, true, this, [](lv_event_t* e) {
        static_cast<AppHermes*>(lv_event_get_user_data(e))->_closeModal();
    });

    _modal_card = lv_obj_create(_modal);
    lv_obj_set_size(_modal_card, 720, 500);
    lv_obj_center(_modal_card);
    lv_obj_set_style_bg_color(_modal_card, lv_color_hex(C_CARD0), 0);
    lv_obj_set_style_radius(_modal_card, 20, 0);
    lv_obj_set_style_border_width(_modal_card, 2, 0);
    lv_obj_set_style_border_color(_modal_card, lv_color_hex(C_BORDER), 0);
    lv_obj_clear_flag(_modal_card, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* img = lv_image_create(_modal_card);
    lv_image_set_src(img, static_cast<lv_image_dsc_t*>(_cur_img_buf));
    lv_obj_center(img);
}

void AppHermes::_openDashboardModal()
{
    _closeModal();
    _modal_kind = ModalKind::Dashboard;
    _modal = create_backdrop(_scr, true, this, [](lv_event_t* e) {
        if (lv_event_get_target(e) == lv_event_get_current_target(e)) {
            static_cast<AppHermes*>(lv_event_get_user_data(e))->_closeModal();
        }
    });

    _modal_card = lv_obj_create(_modal);
    lv_obj_set_size(_modal_card, 960, 590);
    lv_obj_center(_modal_card);
    lv_obj_set_style_bg_color(_modal_card, lv_color_hex(C_CARD0), 0);
    lv_obj_set_style_radius(_modal_card, 22, 0);
    lv_obj_set_style_border_width(_modal_card, 1, 0);
    lv_obj_set_style_border_color(_modal_card, lv_color_hex(C_BORDER), 0);
    lv_obj_set_style_pad_all(_modal_card, 24, 0);
    lv_obj_clear_flag(_modal_card, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* tl = lv_label_create(_modal_card);
    lv_label_set_text(tl, "Hermes 看板");
    lv_obj_set_style_text_font(tl, zh_font_lg(), 0);
    lv_obj_set_style_text_color(tl, lv_color_hex(C_ACCENT), 0);
    lv_obj_align(tl, LV_ALIGN_TOP_LEFT, 0, 0);

    lv_obj_t* cb = lv_button_create(_modal_card);
    lv_obj_set_size(cb, 108, 46);
    lv_obj_align(cb, LV_ALIGN_TOP_RIGHT, 0, -4);
    lv_obj_set_style_bg_color(cb, lv_color_hex(C_CARD2), 0);
    lv_obj_set_style_radius(cb, 12, 0);
    lv_obj_add_event_cb(cb, [](lv_event_t* e) {
        static_cast<AppHermes*>(lv_event_get_user_data(e))->_closeModal();
    }, LV_EVENT_CLICKED, this);
    lv_obj_t* cl = lv_label_create(cb);
    lv_label_set_text(cl, "关闭");
    lv_obj_set_style_text_font(cl, zh_font_md(), 0);
    lv_obj_set_style_text_color(cl, lv_color_hex(C_TEXT), 0);
    lv_obj_center(cl);

    lv_obj_t* sc = lv_obj_create(_modal_card);
    lv_obj_set_pos(sc, 0, 56);
    lv_obj_set_size(sc, 912, 486);
    lv_obj_set_style_bg_opa(sc, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(sc, 0, 0);
    lv_obj_set_style_pad_all(sc, 0, 0);
    lv_obj_set_style_pad_row(sc, 12, 0);
    lv_obj_set_flex_flow(sc, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(sc, LV_DIR_VER);

    auto state_color = [](const std::string& st) -> uint32_t {
        if (st == "ok") return C_OK;
        if (st == "warn" || st == "waiting") return C_WARN;
        if (st == "bad") return C_DANGER;
        if (st == "busy") return C_ACCENT;
        return C_DIM;
    };

    if (_dash.sessions.empty() && _dash.tiles.empty() && _dash.widgets.empty()) {
        lv_obj_t* empty = lv_label_create(sc);
        lv_label_set_text(empty, "暂无活跃会话或状态卡片");
        lv_obj_set_style_text_font(empty, zh_font_md(), 0);
        lv_obj_set_style_text_color(empty, lv_color_hex(C_DIM), 0);
        return;
    }

    if (!_dash.sessions.empty()) {
        lv_obj_t* sh = lv_label_create(sc);
        lv_label_set_text(sh, "Agent 会话");
        lv_obj_set_style_text_font(sh, zh_font_md(), 0);
        lv_obj_set_style_text_color(sh, lv_color_hex(C_SOFT), 0);
        for (const auto& s : _dash.sessions) {
            lv_obj_t* r = lv_obj_create(sc);
            lv_obj_set_size(r, 890, 54);
            lv_obj_set_style_bg_color(r, lv_color_hex(C_CARD1), 0);
            lv_obj_set_style_radius(r, 12, 0);
            lv_obj_set_style_border_width(r, 0, 0);
            lv_obj_clear_flag(r, LV_OBJ_FLAG_SCROLLABLE);

            lv_obj_t* dot = lv_obj_create(r);
            lv_obj_set_size(dot, 14, 14);
            lv_obj_align(dot, LV_ALIGN_LEFT_MID, 14, 0);
            lv_obj_set_style_radius(dot, 7, 0);
            lv_obj_set_style_border_width(dot, 0, 0);
            lv_obj_set_style_bg_color(dot, lv_color_hex(state_color(s.state)), 0);

            lv_obj_t* lb = lv_label_create(r);
            lv_label_set_text(lb, s.label.c_str());
            lv_obj_set_style_text_font(lb, zh_font_md(), 0);
            lv_obj_set_style_text_color(lb, lv_color_hex(C_TEXT), 0);
            lv_obj_align(lb, LV_ALIGN_LEFT_MID, 40, 0);

            lv_obj_t* sb = lv_label_create(r);
            const char* st_cn = (s.state == "waiting") ? "待审批" :
                                (s.state == "busy" ? "运行中" : "空闲");
            lv_label_set_text(sb, st_cn);
            lv_obj_set_style_text_font(sb, zh_font_sm(), 0);
            lv_obj_set_style_text_color(sb, lv_color_hex(state_color(s.state)), 0);
            lv_obj_align(sb, LV_ALIGN_RIGHT_MID, -16, 0);
        }
    }

    if (!_dash.tiles.empty()) {
        lv_obj_t* th = lv_label_create(sc);
        lv_label_set_text(th, "状态条");
        lv_obj_set_style_text_font(th, zh_font_md(), 0);
        lv_obj_set_style_text_color(th, lv_color_hex(C_SOFT), 0);
        for (const auto& t : _dash.tiles) {
            lv_obj_t* r = lv_obj_create(sc);
            lv_obj_set_size(r, 890, 52);
            lv_obj_set_style_bg_color(r, lv_color_hex(C_CARD1), 0);
            lv_obj_set_style_radius(r, 12, 0);
            lv_obj_set_style_border_width(r, 0, 0);
            lv_obj_clear_flag(r, LV_OBJ_FLAG_SCROLLABLE);

            lv_obj_t* lb = lv_label_create(r);
            lv_label_set_text(lb, t.label.c_str());
            lv_obj_set_style_text_font(lb, zh_font_md(), 0);
            lv_obj_set_style_text_color(lb, lv_color_hex(C_TEXT), 0);
            lv_obj_align(lb, LV_ALIGN_LEFT_MID, 16, 0);

            lv_obj_t* vl = lv_label_create(r);
            lv_label_set_text(vl, t.value.c_str());
            lv_obj_set_style_text_font(vl, zh_font_md(), 0);
            lv_obj_set_style_text_color(vl, lv_color_hex(state_color(t.state)), 0);
            lv_obj_align(vl, LV_ALIGN_RIGHT_MID, -16, 0);
        }
    }

    if (!_dash.widgets.empty()) {
        lv_obj_t* wh = lv_label_create(sc);
        lv_label_set_text(wh, "组件");
        lv_obj_set_style_text_font(wh, zh_font_md(), 0);
        lv_obj_set_style_text_color(wh, lv_color_hex(C_SOFT), 0);
        for (const auto& w : _dash.widgets) {
            lv_obj_t* r = lv_obj_create(sc);
            lv_obj_set_width(r, 890);
            lv_obj_set_height(r, LV_SIZE_CONTENT);
            lv_obj_set_style_bg_color(r, lv_color_hex(C_CARD1), 0);
            lv_obj_set_style_radius(r, 14, 0);
            lv_obj_set_style_border_width(r, 0, 0);
            lv_obj_set_style_pad_all(r, 14, 0);
            lv_obj_set_flex_flow(r, LV_FLEX_FLOW_COLUMN);
            lv_obj_set_style_pad_row(r, 6, 0);
            lv_obj_clear_flag(r, LV_OBJ_FLAG_SCROLLABLE);

            lv_obj_t* lb = lv_label_create(r);
            lv_label_set_text(lb, w.label.c_str());
            lv_obj_set_style_text_font(lb, zh_font_sm(), 0);
            lv_obj_set_style_text_color(lb, lv_color_hex(C_DIM), 0);

            uint32_t vc = w.state.empty() ? C_TEXT : state_color(w.state);
            if (w.kind == "value") {
                lv_obj_t* vl = lv_label_create(r);
                std::string s = w.unit.empty() ? w.value : (w.value + " " + w.unit);
                lv_label_set_text(vl, s.c_str());
                lv_obj_set_style_text_font(vl, zh_font_lg(), 0);
                lv_obj_set_style_text_color(vl, lv_color_hex(vc), 0);
            } else if (w.kind == "progress") {
                lv_obj_t* bar = lv_bar_create(r);
                lv_obj_set_size(bar, 850, 18);
                lv_bar_set_range(bar, 0, 100);
                lv_bar_set_value(bar, w.percent, LV_ANIM_OFF);
                lv_obj_set_style_bg_color(bar, lv_color_hex(C_TRACK), LV_PART_MAIN);
                lv_obj_set_style_bg_color(bar, lv_color_hex(vc), LV_PART_INDICATOR);
            } else if (w.kind == "headline") {
                lv_obj_t* hl = lv_label_create(r);
                lv_label_set_text(hl, w.title.c_str());
                lv_obj_set_style_text_font(hl, zh_font_lg(), 0);
                lv_obj_set_style_text_color(hl, lv_color_hex(vc), 0);
                if (!w.text.empty()) {
                    lv_obj_t* sub = lv_label_create(r);
                    lv_label_set_text(sub, w.text.c_str());
                    lv_obj_set_style_text_font(sub, zh_font_md(), 0);
                    lv_obj_set_style_text_color(sub, lv_color_hex(C_SOFT), 0);
                }
            } else if (w.kind == "list") {
                for (const auto& it : w.items) {
                    lv_obj_t* il = lv_label_create(r);
                    lv_label_set_text(il, ("• " + it).c_str());
                    lv_obj_set_style_text_font(il, zh_font_md(), 0);
                    lv_obj_set_style_text_color(il, lv_color_hex(C_TEXT), 0);
                }
            }
        }
    }
}

void AppHermes::_openProfilesModal()
{
    _closeModal();
    _modal_kind = ModalKind::Profiles;
    _modal = create_backdrop(_scr, true, this, [](lv_event_t* e) {
        if (lv_event_get_target(e) == lv_event_get_current_target(e)) {
            static_cast<AppHermes*>(lv_event_get_user_data(e))->_closeModal();
        }
    });

    _modal_card = lv_obj_create(_modal);
    lv_obj_set_size(_modal_card, 640, 480);
    lv_obj_center(_modal_card);
    lv_obj_set_style_bg_color(_modal_card, lv_color_hex(C_CARD0), 0);
    lv_obj_set_style_radius(_modal_card, 22, 0);
    lv_obj_set_style_border_width(_modal_card, 1, 0);
    lv_obj_set_style_border_color(_modal_card, lv_color_hex(C_BORDER), 0);
    lv_obj_set_style_pad_all(_modal_card, 24, 0);
    lv_obj_clear_flag(_modal_card, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* tl = lv_label_create(_modal_card);
    lv_label_set_text(tl, "切换 Hermes Profile");
    lv_obj_set_style_text_font(tl, zh_font_lg(), 0);
    lv_obj_set_style_text_color(tl, lv_color_hex(C_ACCENT), 0);
    lv_obj_align(tl, LV_ALIGN_TOP_LEFT, 0, 0);

    lv_obj_t* list = lv_obj_create(_modal_card);
    lv_obj_set_pos(list, 0, 56);
    lv_obj_set_size(list, 592, 376);
    lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(list, 0, 0);
    lv_obj_set_style_pad_all(list, 0, 0);
    lv_obj_set_style_pad_row(list, 10, 0);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(list, LV_DIR_VER);

    struct ProfReq { AppHermes* app; std::string id; };
    for (const auto& p : _profiles) {
        bool cur = (p.id == _profile || (_profile.empty() && p.id == "default"));
        lv_obj_t* b = lv_button_create(list);
        lv_obj_set_size(b, 580, 62);
        lv_obj_set_style_bg_color(b, lv_color_hex(cur ? C_ACCENT : C_CARD1), 0);
        lv_obj_set_style_radius(b, 14, 0);
        auto* req = new ProfReq{this, p.id};
        lv_obj_add_event_cb(b, [](lv_event_t* e) {
            auto* r = static_cast<ProfReq*>(lv_event_get_user_data(e));
            std::string pid = r->id;
            r->app->_closeModal();
            r->app->_sendProfileSelect(pid);
        }, LV_EVENT_CLICKED, req);
        lv_obj_add_event_cb(b, [](lv_event_t* e) {
            delete static_cast<ProfReq*>(lv_event_get_user_data(e));
        }, LV_EVENT_DELETE, req);

        lv_obj_t* l = lv_label_create(b);
        lv_label_set_text(l, p.name.c_str());
        lv_obj_set_style_text_font(l, zh_font_md(), 0);
        lv_obj_set_style_text_color(l, lv_color_hex(cur ? theme::ink_on(C_ACCENT) : C_TEXT), 0);
        lv_obj_align(l, LV_ALIGN_LEFT_MID, 16, 0);
    }
}

void AppHermes::_openSettingsModal()
{
    _closeModal();
    _modal_kind = ModalKind::Settings;
    _modal = create_backdrop(_scr, true, this, [](lv_event_t* e) {
        if (lv_event_get_target(e) == lv_event_get_current_target(e)) {
            static_cast<AppHermes*>(lv_event_get_user_data(e))->_closeModal();
        }
    });

    _modal_card = lv_obj_create(_modal);
    lv_obj_set_size(_modal_card, 880, 520);
    lv_obj_center(_modal_card);
    lv_obj_set_style_bg_color(_modal_card, lv_color_hex(C_CARD0), 0);
    lv_obj_set_style_radius(_modal_card, 22, 0);
    lv_obj_set_style_border_width(_modal_card, 1, 0);
    lv_obj_set_style_border_color(_modal_card, lv_color_hex(C_BORDER), 0);
    lv_obj_set_style_pad_all(_modal_card, 28, 0);
    lv_obj_clear_flag(_modal_card, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t* tl = lv_label_create(_modal_card);
    lv_label_set_text(tl, "Hermes 连接设置");
    lv_obj_set_style_text_font(tl, zh_font_lg(), 0);
    lv_obj_set_style_text_color(tl, lv_color_hex(C_ACCENT), 0);
    lv_obj_align(tl, LV_ALIGN_TOP_LEFT, 0, 0);

    lv_obj_t* id_lbl = lv_label_create(_modal_card);
    std::string id_s = "ID: " + _device_id;
    lv_label_set_text(id_lbl, id_s.c_str());
    lv_obj_set_style_text_font(id_lbl, zh_font_sm(), 0);
    lv_obj_set_style_text_color(id_lbl, lv_color_hex(C_DIM), 0);
    lv_obj_align(id_lbl, LV_ALIGN_TOP_RIGHT, 0, 8);

    auto mk_row = [&](int y, const char* label, const std::string& val,
                      const char* ph, bool pwd) -> lv_obj_t* {
        lv_obj_t* lb = lv_label_create(_modal_card);
        lv_label_set_text(lb, label);
        lv_obj_set_style_text_font(lb, zh_font_md(), 0);
        lv_obj_set_style_text_color(lb, lv_color_hex(C_SOFT), 0);
        lv_obj_set_pos(lb, 0, y + 16);

        lv_obj_t* ta = lv_textarea_create(_modal_card);
        lv_obj_set_pos(ta, 170, y);
        lv_obj_set_size(ta, 650, 58);
        lv_textarea_set_one_line(ta, true);
        lv_textarea_set_password_mode(ta, pwd);
        lv_textarea_set_placeholder_text(ta, ph);
        lv_textarea_set_text(ta, val.c_str());
        lv_obj_set_style_text_font(ta, zh_font_md(), 0);
        lv_obj_set_style_bg_color(ta, lv_color_hex(C_CARD1), 0);
        lv_obj_set_style_text_color(ta, lv_color_hex(C_TEXT), 0);
        lv_obj_set_style_border_width(ta, 1, 0);
        lv_obj_set_style_border_color(ta, lv_color_hex(C_BORDER), 0);
        lv_obj_set_style_radius(ta, 12, 0);
        lv_obj_add_event_cb(ta, [](lv_event_t* e) {
            auto* self = static_cast<AppHermes*>(lv_event_get_user_data(e));
            lv_obj_t* t = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
            self->_showKeyboard(t, true);
        }, LV_EVENT_CLICKED, this);
        return ta;
    };

    _set_srv_ta  = mk_row(64,  "服务器地址", _server_url, "wss://www.apisz.top/gadget", false);
    _set_name_ta = mk_row(140, "设备名称",   _device_name, "Tab5", false);
    _set_tok_ta  = mk_row(216, "访问令牌",   _access_token, "已内置 (secrets.h), 清空保存会自动回填", true);

    // 说话模式切换行
    lv_obj_t* ml = lv_label_create(_modal_card);
    lv_label_set_text(ml, "说话方式");
    lv_obj_set_style_text_font(ml, zh_font_md(), 0);
    lv_obj_set_style_text_color(ml, lv_color_hex(C_SOFT), 0);
    lv_obj_set_pos(ml, 0, 306);

    lv_obj_t* mbtn = lv_button_create(_modal_card);
    lv_obj_set_pos(mbtn, 170, 294);
    lv_obj_set_size(mbtn, 260, 52);
    lv_obj_set_style_bg_color(mbtn, lv_color_hex(C_CARD2), 0);
    lv_obj_set_style_radius(mbtn, 12, 0);
    lv_obj_add_event_cb(mbtn, [](lv_event_t* e) {
        auto* self = static_cast<AppHermes*>(lv_event_get_user_data(e));
        self->_tap_mode = !self->_tap_mode;
        GetHAL()->setConfig("hermes_tmode", self->_tap_mode ? "tap" : "hold");
        if (self->_set_mode_lbl) {
            lv_label_set_text(self->_set_mode_lbl, self->_tap_mode ? "点击开始/结束" : "按住说话/松开发送");
        }
        self->_refreshLeftPanel();
    }, LV_EVENT_CLICKED, this);
    _set_mode_lbl = lv_label_create(mbtn);
    lv_label_set_text(_set_mode_lbl, _tap_mode ? "点击开始/结束" : "按住说话/松开发送");
    lv_obj_set_style_text_font(_set_mode_lbl, zh_font_md(), 0);
    lv_obj_set_style_text_color(_set_mode_lbl, lv_color_hex(C_TEXT), 0);
    lv_obj_center(_set_mode_lbl);

    // 底部按钮行
    lv_obj_t* rk = lv_button_create(_modal_card);
    lv_obj_set_size(rk, 190, 62);
    lv_obj_align(rk, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    lv_obj_set_style_bg_color(rk, lv_color_hex(C_DANGER), 0);
    lv_obj_set_style_radius(rk, 14, 0);
    lv_obj_add_event_cb(rk, [](lv_event_t* e) {
        auto* self = static_cast<AppHermes*>(lv_event_get_user_data(e));
        self->_ensureDeviceKey(true);
        self->_closeModal();
        self->_clearChat();
        self->_addBubble(2, "已重置设备密钥，新 ID: " + self->_device_id + "，正在重新连接...");
        self->_startSession();
    }, LV_EVENT_CLICKED, this);
    lv_obj_t* rkl = lv_label_create(rk);
    lv_label_set_text(rkl, "重置密钥");
    lv_obj_set_style_text_font(rkl, zh_font_md(), 0);
    lv_obj_set_style_text_color(rkl, lv_color_hex(0xFFFFFF), 0);
    lv_obj_center(rkl);

    lv_obj_t* cancel = lv_button_create(_modal_card);
    lv_obj_set_size(cancel, 150, 62);
    lv_obj_align(cancel, LV_ALIGN_BOTTOM_RIGHT, -240, 0);
    lv_obj_set_style_bg_color(cancel, lv_color_hex(C_CARD2), 0);
    lv_obj_set_style_radius(cancel, 14, 0);
    lv_obj_add_event_cb(cancel, [](lv_event_t* e) {
        static_cast<AppHermes*>(lv_event_get_user_data(e))->_closeModal();
    }, LV_EVENT_CLICKED, this);
    lv_obj_t* cl = lv_label_create(cancel);
    lv_label_set_text(cl, "取消");
    lv_obj_set_style_text_font(cl, zh_font_md(), 0);
    lv_obj_set_style_text_color(cl, lv_color_hex(C_SOFT), 0);
    lv_obj_center(cl);

    lv_obj_t* save = lv_button_create(_modal_card);
    lv_obj_set_size(save, 220, 62);
    lv_obj_align(save, LV_ALIGN_BOTTOM_RIGHT, 0, 0);
    lv_obj_set_style_bg_color(save, lv_color_hex(C_ACCENT), 0);
    lv_obj_set_style_radius(save, 14, 0);
    lv_obj_add_event_cb(save, [](lv_event_t* e) {
        auto* self = static_cast<AppHermes*>(lv_event_get_user_data(e));
        if (!self->_set_srv_ta || !self->_set_name_ta || !self->_set_tok_ta) return;
        self->_server_url   = _normalizeServerUrl(lv_textarea_get_text(self->_set_srv_ta));
        self->_device_name  = trim_copy(lv_textarea_get_text(self->_set_name_ta));
        if (self->_device_name.empty()) self->_device_name = kDefaultName;
        self->_access_token = trim_copy(lv_textarea_get_text(self->_set_tok_ta));
        GetHAL()->setConfig("hermes_srv",  self->_server_url);
        GetHAL()->setConfig("hermes_name", self->_device_name);
        GetHAL()->setConfig("hermes_tok",  self->_access_token);
        self->_closeModal();
        self->_addBubble(2, "已保存设置，重新连接 " + self->_server_url);
        self->_startSession();
    }, LV_EVENT_CLICKED, this);
    lv_obj_t* svl = lv_label_create(save);
    lv_label_set_text(svl, "保存并重连");
    lv_obj_set_style_text_font(svl, zh_font_md(), 0);
    lv_obj_set_style_text_color(svl, lv_color_hex(theme::ink_on(C_ACCENT)), 0);
    lv_obj_center(svl);
}

void AppHermes::_showKeyboard(lv_obj_t* ta, bool for_modal)
{
    if (!_kb || !ta) return;
    if (GetHAL()->usbKeyboardDetect()) return;
    _kb_target = ta;
    lv_keyboard_set_textarea(_kb, ta);
    lv_obj_clear_flag(_kb, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(_kb);
    if (for_modal) {
        if (_modal_card) lv_obj_align(_modal_card, LV_ALIGN_TOP_MID, 0, 8);
    } else {
        // 对话输入框上移避让软键盘
        if (_input_row) lv_obj_set_pos(_input_row, 0, SCREEN_H - HEADER_H - 24 - KB_H - 76);
        if (_chat_scroll) lv_obj_set_height(_chat_scroll, SCREEN_H - HEADER_H - 24 - KB_H - 88);
    }
}

void AppHermes::_hideKeyboard()
{
    if (_kb) lv_obj_add_flag(_kb, LV_OBJ_FLAG_HIDDEN);
    _kb_target = nullptr;
    if (_modal_card) lv_obj_center(_modal_card);
    if (_input_row) lv_obj_set_pos(_input_row, 0, 540);
    if (_chat_scroll) {
        lv_obj_set_pos(_chat_scroll, 0, _interpret_on ? 66 : 0);
        lv_obj_set_height(_chat_scroll, _interpret_on ? 462 : 528);
    }
}

// ═══════════════════════ 底缘上拨退出手势 ════════════════════════════════

// indev 手势回调 (必须可寻址函数指针: lv_indev_remove_event_cb_with_user_data
// 按 (cb, user_data) 精确匹配, nullptr 是静默 no-op —— 2026-12-02 panic 实锤)
void AppHermes::_swipeEvtCb(lv_event_t* e)
{
    auto* ctx = static_cast<SwipeCtx*>(lv_event_get_user_data(e));
    auto alive = ctx->alive.lock();
    if (!alive || !*alive) return;
    AppHermes* app = ctx->app;
    if (!app->_scr || lv_screen_active() != app->_scr) return;  // 前台守卫

    lv_indev_t* dev = static_cast<lv_indev_t*>(lv_event_get_target(e));
    const lv_event_code_t code = lv_event_get_code(e);
    lv_point_t p;
    if (code == LV_EVENT_PRESSED) {
        lv_indev_get_point(dev, &p);
        ctx->press_x = p.x;
        ctx->press_y = p.y;
        ctx->scroll_at_press = app->_chat_scroll
                                   ? lv_obj_get_scroll_y(app->_chat_scroll) : 0;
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

    // 双轨 500ms 去重 (LVGL9 GESTURE + RELEASED 铁律)
    uint32_t now = GetHAL()->millis();
    if (now - ctx->last_fire_ms < 500) return;
    ctx->last_fire_ms = now;

    bool kb_vis = app->_kb && !lv_obj_has_flag(app->_kb, LV_OBJ_FLAG_HIDDEN);
    if (kb_vis) {
        app->_hideKeyboard();
        return;
    }
    if (app->_modal) {
        if (app->_modal_kind == ModalKind::Prompt || app->_modal_kind == ModalKind::Choice) {
            return;  // 确认/选择框用按钮明确作答
        }
        auto* defer = new SwipeCtx{*ctx};
        lv_async_call([](void* u) {
            auto* c = static_cast<SwipeCtx*>(u);
            auto a = c->alive.lock();
            if (a && *a && c->app->_modal) c->app->_closeModal();
            delete c;
        }, defer);
        return;
    }
    // 聊天区正在滚动时不误退
    if (app->_chat_scroll &&
        abs((int)lv_obj_get_scroll_y(app->_chat_scroll) - ctx->scroll_at_press) > 10) {
        return;
    }
    auto* defer = new SwipeCtx{*ctx};
    lv_async_call([](void* u) {
        auto* c = static_cast<SwipeCtx*>(u);
        auto a = c->alive.lock();
        if (a && *a) c->app->_requestClose();
        delete c;
    }, defer);
}

void AppHermes::_installSwipeGesture()
{
    _removeSwipeGesture();
    for (lv_indev_t* indev = lv_indev_get_next(nullptr); indev;
         indev = lv_indev_get_next(indev)) {
        if (lv_indev_get_type(indev) != LV_INDEV_TYPE_POINTER) continue;
        _gesture_ctx = new SwipeCtx{this, _alive, 0, 0, 0, 0};
        lv_indev_add_event_cb(indev, &AppHermes::_swipeEvtCb, LV_EVENT_ALL, _gesture_ctx);
        _gesture_indev = indev;
        break;
    }
}

void AppHermes::_removeSwipeGesture()
{
    if (_gesture_indev) {
        // 必须传精确函数指针 (传 nullptr 永不匹配 = 回调残留 + ctx 悬挂 UAF)
        uint32_t removed = lv_indev_remove_event_cb_with_user_data(
            _gesture_indev, &AppHermes::_swipeEvtCb, _gesture_ctx);
        if (removed == 0) {
            mclog::tagWarn(TAG, "swipe cb not removed (indev mismatch?) — leaking ctx");
            // 没移除成功就绝不 delete, 退化成 app_schedule 的安全泄漏模式
        } else {
            delete _gesture_ctx;
        }
        _gesture_indev = nullptr;
        _gesture_ctx = nullptr;
    }
}
