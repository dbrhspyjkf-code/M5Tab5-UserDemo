#pragma once
/*
 * AppHermes — Hermes Gadget 客户端 (hermes-gadget.v1 协议, 参考 CardputerZero
 * 的 hermes-gadget 移植并适配 Tab5 1280×720 触屏)。
 *
 * 链路:
 *   Tab5 ──wss://www.apisz.top/gadget──▶ ECS Caddy → frp → OrangePi hermes gateway (gadget 插件)
 *   (2026-12-06 定版统一链, 家里也一样; LAN 直连 ws://Pi:8765/gadget 仍可在设置页手配)
 *   - 握手: hello → challenge → auth (首次传 32B key, 后续 HMAC-SHA256) → welcome
 *   - 语音上行: xiaozhi_set_input_tap 订阅 16kHz mono PCM16 (录音期暂停小智唤醒词)
 *              → 40ms 二进制帧 (channel 0x01) 直发 OrangePi STT
 *   - 语音下行: 声明 speaker 24kHz mono PCM16 → PSRAM 256KB 环 → 独立扬声器线程
 *              零重采样直写 xiaozhi_codec_write (兼容 16kHz 线性重采样回退)
 *   - 文字对话: 软键盘 + USB 实体键盘 (Enter 发送), 支持 reply.delta 流式刷新
 *   - 完整支持: 配对码界面、命令审批 prompt (0.6s 防误触)、多选 choice、
 *              结构化卡片 (进度条/列表/QR 码)、RGB565 图片、看板/Widgets v2、
 *              翻译模式、Profile 切换、以及音量/亮度/表情/倒计时设备动作。
 *
 * 入口: 工具页 (0,4) tile (仅设备固件, 不进 web 构建)。
 */
#include "../utils/theme/theme.h"
#include <mooncake.h>
#include <lvgl.h>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

class AppHermes : public mooncake::AppAbility {
public:
    AppHermes();
    ~AppHermes() override;

    void setCloseCallback(std::function<void()> cb) { _close_cb = std::move(cb); }
    void setRadioStopper(std::function<void()> cb)  { _stop_radio = std::move(cb); }
    void setYtStopper(std::function<void()> cb)     { _stop_yt = std::move(cb); }

    void onCreate() override {}
    void onOpen() override;
    void onRunning() override;
    void onClose() override;

private:
    static constexpr int SCREEN_W = 1280;
    static constexpr int SCREEN_H = 720;
    static constexpr int HEADER_H = 72;
    static constexpr int KB_H     = 280;
    static constexpr int LEFT_W   = 340;
    static constexpr int RIGHT_X  = 376;
    static constexpr int RIGHT_W  = 884;

    enum class ConnState : int {
        Disconnected = 0,
        Connecting,
        Handshaking,
        Unpaired,
        Ready,
    };

    enum class Expression : int {
        Neutral = 0,
        Happy,
        Confused,
        Alert,
        Sleepy,
    };

    // ── Dashboard / Widget 数据 ──
    struct DashSession {
        std::string id;
        std::string label;
        std::string state;  // "waiting" | "busy" | "idle"
    };
    struct DashTile {
        std::string id;
        std::string label;
        std::string value;
        std::string state;  // "ok" | "warn" | "bad" | ""
    };
    struct DashWidget {
        std::string id;
        std::string kind;   // "value" | "progress" | "list" | "headline"
        std::string label;
        std::string value;
        std::string unit;
        std::string title;
        std::string text;
        std::string state;
        int percent = 0;
        std::vector<std::string> items;
    };
    struct DashData {
        std::vector<DashSession> sessions;
        std::vector<DashTile>    tiles;
        std::vector<DashWidget>  widgets;
    };

    struct ProfileInfo {
        std::string id;
        std::string name;
    };

    struct PromptData {
        std::string id;
        std::string title;
        std::string text;
        int ttl_s = 300;
        uint32_t opened_ms = 0;
    };

    struct ChoiceData {
        std::string id;
        std::string title;
        std::vector<std::string> options;
        int ttl_s = 60;
        uint32_t opened_ms = 0;
    };

    struct CardData {
        std::string id;
        std::string title;
        std::string body;
        std::vector<std::string> items;
        int progress = -1;   // -1 = 无进度条, 0..100
        std::string qr;
        int ttl_s = 15;
        uint32_t expire_ms = 0;
    };

    // ── 网络线程 → UI 线程事件队列 ──
    enum class EvtType {
        ConnChanged,
        PairingCode,
        Paired,
        Unpaired,
        Profiles,
        ProfileChanged,
        TurnStart,
        Transcript,
        StatusText,
        ReplyDelta,
        ReplyFinal,
        TurnEnd,
        Notice,
        ErrorMsg,
        PromptOpen,
        PromptClose,
        ChoiceOpen,
        ChoiceClose,
        CardShow,
        ImageShow,
        DashboardUpdate,
        InterpretChanged,
        ActionReq,
    };

    struct UiEvent {
        EvtType type = EvtType::Notice;
        int i1 = 0, i2 = 0, i3 = 0;
        bool b1 = false;
        std::string s1, s2, s3;
        std::vector<std::string> list;
        std::vector<ProfileInfo> profiles;
        DashData dash;
        void* rgb565_buf = nullptr;  // rgb565::alloc 所有权移交 UI
    };

    // ── 共享会话状态 (worker 捕获 shared_ptr, 退出拆屏零悬挂) ──
    struct Shared {
        ~Shared();

        // 配置快照 (连接前在 UI 线程填好)
        std::string server_url;
        std::string device_name;
        std::string access_token;
        std::string device_id;
        std::string profile;
        uint8_t     device_key[32]{};

        std::atomic<bool> stop{false};
        std::atomic<bool> reconnect_now{false};
        std::atomic<int>  conn_state{(int)ConnState::Disconnected};
        std::atomic<bool> in_turn{false};
        std::atomic<bool> mic_active{false};
        std::atomic<int>  mic_level{0};      // 0..100 实时音量条
        std::atomic<bool> spk_playing{false};
        std::atomic<bool> spk_beep{false};
        std::atomic<uint32_t> spk_gen{0};

        // 出站文本 JSON 队列 (控制消息/聊天/心跳响应)
        std::mutex tx_mu;
        std::deque<std::string> tx_text;

        // 麦克风上行状态与 PSRAM 环形缓冲 (64KB ≈ 2s @ 16kHz PCM16)
        std::mutex mic_mu;
        uint8_t* mic_ring = nullptr;
        size_t   mic_cap  = 0;
        size_t   mic_head = 0;
        size_t   mic_tail = 0;
        bool     mic_stream_open = false;
        bool     mic_end_pending = false;
        bool     mic_cancel_pending = false;
        uint8_t  mic_stream_id = 0;
        uint16_t mic_seq = 0;
        std::string mic_utt_id;
        uint32_t mic_dur_ms = 0;
        std::string mic_cancel_reason;

        // 扬声器下行 PSRAM 环形缓冲 (256KB ≈ 5.3s @ 24kHz PCM16)
        std::mutex spk_mu;
        std::condition_variable spk_cv;
        uint8_t* spk_ring = nullptr;
        size_t   spk_cap  = 0;
        size_t   spk_head = 0;
        size_t   spk_tail = 0;
        uint8_t  spk_stream_id = 0;
        int      spk_rate = 24000;
        bool     spk_stream_active = false;
        bool     spk_eof = false;

        // 入站 UI 事件队列
        std::mutex rx_mu;
        std::deque<UiEvent> rx_events;

        void pushEvent(UiEvent&& ev);
        void enqueueJson(const std::string& json_str);
        void micPush(const int16_t* pcm, size_t samples);
        size_t micPop(uint8_t* dst, size_t max_bytes);
        void micClear();
        void spkPush(const uint8_t* data, size_t len);
        void spkAbort();
    };

    // 手势上下文 (唯一定义, 绝不跨编译单元重造)
    struct SwipeCtx {
        AppHermes* app;
        std::weak_ptr<bool> alive;
        int press_x = 0, press_y = 0;
        int scroll_at_press = 0;
        uint32_t last_fire_ms = 0;
    };

    // ── 成员 ──
    std::function<void()> _close_cb;
    std::function<void()> _stop_radio;
    std::function<void()> _stop_yt;
    std::shared_ptr<bool> _alive = std::make_shared<bool>(true);
    std::shared_ptr<Shared> _sess;

    // 设备配置 (NVS 持久)
    std::string _server_url;
    std::string _device_name;
    std::string _access_token;
    std::string _device_id;
    std::string _profile;
    uint8_t     _device_key[32]{};
    bool        _tap_mode = false;      // false=按住说话, true=点击说话

    // 交互/协议状态
    ConnState _conn_state = ConnState::Disconnected;
    bool _paired = false;
    bool _mic_armed = false;            // 是否持有 xiaozhi_set_input_tap
    bool _was_spk_playing = false;      // 播报上升沿踢收音机/油管焦点
    uint32_t _rec_start_ms = 0;
    uint32_t _utt_counter = 0;
    uint8_t  _stream_counter = 0;
    bool _interpret_on = false;
    std::string _interpret_label;
    std::string _status_text;
    std::string _pairing_code;
    std::string _pairing_cmd;
    std::string _unpaired_reason;
    std::vector<ProfileInfo> _profiles;
    DashData _dash;

    // 表情状态 (face.set)
    Expression _expr = Expression::Neutral;
    uint32_t _expr_expire_ms = 0;
    uint32_t _anim_tick_ms = 0;
    int      _anim_phase = 0;

    // 设备本地计时器 (timer.start / timer.cancel / timer.status)
    bool _timer_running = false;
    bool _timer_ringing = false;
    uint32_t _timer_end_ms = 0;
    uint32_t _timer_alarm_end_ms = 0;
    uint32_t _timer_next_beep_ms = 0;
    std::string _timer_label;

    // 主屏 UI 句柄
    lv_obj_t* _scr            = nullptr;
    lv_obj_t* _hdr_dot        = nullptr;
    lv_obj_t* _hdr_status     = nullptr;
    lv_obj_t* _hdr_timer_pill = nullptr;
    lv_obj_t* _hdr_timer_lbl  = nullptr;
    lv_obj_t* _hdr_dash_btn   = nullptr;
    lv_obj_t* _hdr_dash_lbl   = nullptr;

    // 左侧状态卡
    lv_obj_t* _orb            = nullptr;
    lv_obj_t* _orb_ring       = nullptr;
    lv_obj_t* _orb_eye_l      = nullptr;
    lv_obj_t* _orb_eye_r      = nullptr;
    lv_obj_t* _orb_mouth      = nullptr;
    lv_obj_t* _state_lbl      = nullptr;
    lv_obj_t* _sub_lbl        = nullptr;
    lv_obj_t* _mic_bar        = nullptr;
    lv_obj_t* _talk_btn       = nullptr;
    lv_obj_t* _talk_lbl       = nullptr;
    lv_obj_t* _sec_btn        = nullptr;
    lv_obj_t* _sec_lbl        = nullptr;

    // 右侧对话/配对/翻译区
    lv_obj_t* _interp_bar     = nullptr;
    lv_obj_t* _interp_lbl     = nullptr;
    lv_obj_t* _pair_panel     = nullptr;
    lv_obj_t* _pair_title     = nullptr;
    lv_obj_t* _pair_code_lbl  = nullptr;
    lv_obj_t* _pair_cmd_lbl   = nullptr;
    lv_obj_t* _pair_info_lbl  = nullptr;

    lv_obj_t* _chat_panel     = nullptr;
    lv_obj_t* _chat_scroll    = nullptr;
    lv_obj_t* _input_row      = nullptr;
    lv_obj_t* _input_ta       = nullptr;
    lv_obj_t* _send_btn       = nullptr;
    lv_obj_t* _kb             = nullptr;
    lv_obj_t* _kb_target      = nullptr;

    // 当前正在流式追加的助手气泡
    lv_obj_t* _stream_lbl     = nullptr;
    std::string _stream_turn;
    int _chat_bubble_count    = 0;

    // 弹窗 (同时至多一个全屏半透遮罩层)
    enum class ModalKind { None, Prompt, Choice, Card, Image, Dashboard, Settings, Profiles };
    ModalKind _modal_kind     = ModalKind::None;
    lv_obj_t* _modal          = nullptr;
    lv_obj_t* _modal_card     = nullptr;
    lv_obj_t* _modal_ttl_lbl  = nullptr;
    PromptData _cur_prompt;
    ChoiceData _cur_choice;
    CardData   _cur_card;
    void*      _cur_img_buf   = nullptr;
    uint32_t   _img_expire_ms = 0;

    // 设置表单控件 (仅 ModalKind::Settings 存活期有效)
    lv_obj_t* _set_srv_ta     = nullptr;
    lv_obj_t* _set_name_ta    = nullptr;
    lv_obj_t* _set_tok_ta     = nullptr;
    lv_obj_t* _set_mode_lbl   = nullptr;

    // 手势
    lv_indev_t* _gesture_indev = nullptr;
    SwipeCtx*   _gesture_ctx   = nullptr;

    // ── 配置与密钥 ──
    void _loadConfig();
    void _ensureDeviceKey(bool force_regen = false);
    static std::string _normalizeServerUrl(const std::string& raw);

    // ── 会话与线程 ──
    void _startSession();
    void _stopSession();
    static std::string _buildHelloJson(const std::shared_ptr<Shared>& sess);
    static void _netWorker(std::shared_ptr<Shared> sess);
    static void _spkWorker(std::shared_ptr<Shared> sess);

    // ── 麦克风/语音/文字操作 ──
    void _startRecording();
    void _stopRecording(bool send);
    void _detachMicTap();
    void _sendTextMessage();
    void _sendCancel();
    void _sendNewSession();
    void _sendPromptReply(const std::string& id, bool yes);
    void _sendChoiceReply(const std::string& id, int idx, bool cancelled);
    void _sendProfileSelect(const std::string& prof);
    void _sendActionResult(const std::string& id, bool ok,
                           const std::string& result_json,
                           const std::string& error = "");
    void _handleAction(const std::string& id, const std::string& name,
                       const std::string& args_json);

    // ── UI 构建与更新 ──
    void _buildUi();
    void _teardown();
    void _processEvents();
    void _handleEvent(UiEvent& ev);
    void _refreshHeader();
    void _refreshLeftPanel();
    void _refreshRightMode();
    void _refreshOrb();
    void _refreshTimerUi();
    void _addBubble(int role, const std::string& text, bool is_stream = false);
    void _clearChat();
    void _setExpression(Expression e, int seconds = 0);

    // ── 弹窗 ──
    void _closeModal();
    void _openPromptModal(const PromptData& p);
    void _openChoiceModal(const ChoiceData& c);
    void _openCardModal(const CardData& c);
    void _openImageModal(void* rgb565_buf, int ttl_s);
    void _openDashboardModal();
    void _openProfilesModal();
    void _openSettingsModal();
    void _showKeyboard(lv_obj_t* ta, bool for_modal);
    void _hideKeyboard();

    // ── 手势 ──
    void _installSwipeGesture();
    void _removeSwipeGesture();
    // 回调必须是可寻址函数指针: lv_indev_remove_event_cb_with_user_data 按
    // (cb, user_data) 双条件精确匹配, 传 nullptr 是静默 no-op (2026-12-02 panic)。
    static void _swipeEvtCb(lv_event_t* e);
    void _requestClose() { if (_close_cb) _close_cb(); }
};
