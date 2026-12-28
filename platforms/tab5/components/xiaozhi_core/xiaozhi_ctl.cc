#include "xiaozhi_ctl.h"

#include "application.h"
#include "boards/common/board.h"
#include "protocol.h"
#include "tab5_bridge_lcd.h"

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <esp_heap_caps.h>
#include <atomic>
#include <vector>
#include <algorithm>
#include <cstring>

static const char* TAG = "xiaozhi_ctl";
static TaskHandle_t s_task = nullptr;
static StackType_t* s_task_stack = nullptr;
static StaticTask_t s_task_tcb;

// Set true once app.Initialize() has returned, i.e. the event group + audio
// service exist. Scheduling work (suspend/resume) before this would crash.
static volatile bool s_initialized = false;
// True while the audio pipeline is running; false after a suspend.
static volatile bool s_running = false;

// Shared battery state updated by the main app via xiaozhi_set_battery_percent().
static int s_battery_percent = -1;

// Synchronisation between the calling (recording) task and xiaozhi's main
// task, used by xiaozhi_open_audio_channel() to wait for the MQTT hello /
// UDP bind to complete. Lazily created the first time it's needed.
static SemaphoreHandle_t s_open_sem  = nullptr;
static std::atomic<bool> s_open_done{false};
static std::atomic<bool> s_open_ok{false};

// Wake callback: registered externally (app_installer), fired on every
// wake-word event in addition to the normal protocol flow.
static std::function<void(const std::string&)> s_wake_callback;

static void xiaozhi_task_fn(void*)
{
    auto& app = Application::GetInstance();
    app.Initialize();
    s_initialized = true;
    s_running = true;

    // Always-on: keep the audio pipeline running for the life of the device.
    // 输出+opus 任务必须在开机内存最干净时就建好：懒创建（第一次对话才
    // Start(kAll)）撞上激活后的内部 RAM 低位，24KB 栈的 opus_codec 任务
    // xTaskCreate 会静默失败 → 编码死（语音传不出去、服务器 60s goodbye）
    // + 开机提示音滞留解码队列（2026-11-07 实锤 decode=18 排不空）。
    app.GetAudioService().Start(StartMode::kAll);

    // Ensure the wake word is enabled even if no models were downloaded yet.
    if (!app.GetAudioService().IsAfeWakeWord()) {
        app.GetAudioService().SetLocalWakeWord();
    }
    app.GetAudioService().EnableWakeWordDetection(true);

    app.Run();
    vTaskDelete(nullptr);
}

extern "C" void xiaozhi_start_task(void)
{
    if (s_task != nullptr) return;
    ESP_LOGI(TAG, "starting xiaozhi task");
    // 32 KB stack: TLS/websocket + LVGL UI setup + esp_srmodel_init (SPIFFS mount).
    // 栈放 PSRAM (xTaskCreateStatic): xTaskCreate 的栈恒走 MALLOC_CAP_INTERNAL,
    // 这 32KB 常驻块是 app 自有代码里最大的内部 RAM 单笔占用 (2026-12-28 内部
    // RAM 优化; opus_codec 任务同款先例)。PSRAM 分配失败再回落内部栈。
    constexpr uint32_t kStack = 32768;
    s_task_stack = (StackType_t*)heap_caps_malloc(kStack, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_task_stack) {
        s_task = xTaskCreateStatic(xiaozhi_task_fn, "xiaozhi", kStack, nullptr, 5, s_task_stack, &s_task_tcb);
        if (!s_task) {
            heap_caps_free(s_task_stack);
            s_task_stack = nullptr;
        }
    }
    if (!s_task && xTaskCreate(xiaozhi_task_fn, "xiaozhi", kStack, nullptr, 5, &s_task) != pdPASS) {
        // 静默失败 = 唤醒/语音全死且无日志, 必须留痕
        s_task = nullptr;
        ESP_LOGE(TAG, "FAILED to create xiaozhi task");
    }
    ESP_LOGI(TAG, "xiaozhi task stack in %s", s_task_stack ? "PSRAM" : "internal RAM");
}

extern "C" void xiaozhi_suspend(void)
{
    if (!s_initialized || !s_running) return;
    s_running = false;
    ESP_LOGI(TAG, "suspend: stopping audio service + closing protocol");
    auto& app = Application::GetInstance();
    app.Schedule([&app]() {
        app.AbortSpeaking(kAbortReasonNone);
        app.GetAudioService().Stop(StopMode::kAll);   // stop everything
    });
}

extern "C" void xiaozhi_resume(void)
{
    if (!s_initialized || s_running) return;
    s_running = true;
    ESP_LOGI(TAG, "resume: restarting audio service");
    auto& app = Application::GetInstance();
    app.Schedule([&app]() {
        auto& as = app.GetAudioService();
        as.Start(StartMode::kAll);        // full input+output+opus
        as.EnableWakeWordDetection(true);
        app.SetDeviceState(kDeviceStateIdle);
    });
}

extern "C" void xiaozhi_activate_screen(void)
{
    auto* display = static_cast<Tab5BridgeLcdDisplay*>(
        Board::GetInstance().GetDisplay()
    );
    if (display) {
        display->ActivateScreen();
    }
}

extern "C" bool xiaozhi_screen_is_active(void)
{
    // 2026-11-11 悬浮层架构: 小智 UI 不再是活动屏, 改判透明 overlay 是否可见。
    auto* display = static_cast<Tab5BridgeLcdDisplay*>(
        Board::GetInstance().GetDisplay()
    );
    return display && display->IsOverlayShown();
}

extern "C" void xiaozhi_set_battery_percent(int percent)
{
    s_battery_percent = percent;
}

extern "C" int xiaozhi_get_battery_percent(void)
{
    return s_battery_percent;
}

extern "C" void xiaozhi_set_speaker_volume(int volume)
{
    if (!s_initialized) return;
    auto* codec = Board::GetInstance().GetAudioCodec();
    if (codec) codec->SetOutputVolume(volume);
}

extern "C" bool xiaozhi_codec_write(const int16_t* data, int samples)
{
    if (!s_initialized) return false;
    auto* codec = Board::GetInstance().GetAudioCodec();
    if (!codec || data == nullptr || samples <= 0) return false;
    codec->EnableOutput(true);
    // OutputData 吃 vector: 复用一块静态缓冲, 避免每块堆分配(单写入线程)
    static std::vector<int16_t> buf;
    buf.assign(data, data + samples);
    codec->OutputData(buf);
    return true;
}

extern "C" int xiaozhi_get_speaker_volume(void)
{
    if (!s_initialized) return 70;
    auto* codec = Board::GetInstance().GetAudioCodec();
    return codec ? codec->output_volume() : 70;
}

extern "C" bool xiaozhi_is_active(void)
{
    if (!s_initialized) return false;
    auto st = Application::GetInstance().GetDeviceState();
    return st == kDeviceStateConnecting
        || st == kDeviceStateListening
        || st == kDeviceStateSpeaking;
}

extern "C" bool xiaozhi_is_voice_detected(void)
{
    if (!s_initialized) return false;
    // AFE WebRTC VAD 实时值 (AudioService::IsVoiceDetected)。
    // 仅在 Listening(音频处理器运行)期间有实时值; 其余状态恒 false。
    return Application::GetInstance().GetAudioService().IsVoiceDetected();
}

// 最近一次服务端 STT 回传用户文本的时间戳 (桥层 SetChatMessage("user") 盖章)。
// 小智页用它区分 "本轮已听到用户说话(等回复, 不退出)" vs "唤醒后没说话(3s 退出)"。
static int64_t s_last_user_stt_ms = 0;

extern "C" void xiaozhi_note_user_stt(void)
{
    s_last_user_stt_ms = esp_timer_get_time() / 1000;
}

extern "C" int64_t xiaozhi_last_user_stt_ms(void)
{
    return s_last_user_stt_ms;
}

extern "C" void xiaozhi_end_conversation(void)
{
    if (!s_initialized) return;
    auto& app = Application::GetInstance();
    app.Schedule([&app]() {
        if (app.GetDeviceState() == kDeviceStateSpeaking) {
            app.AbortSpeaking(kAbortReasonNone);
        }
        auto* p = app.GetProtocol();
        if (p != nullptr && p->IsAudioChannelOpened()) {
            p->CloseAudioChannel();   // → OnAudioChannelClosed → Idle + 唤醒词重开
        }
    });
}

extern "C" bool xiaozhi_is_initialized(void)
{
    return s_initialized;
}

extern "C" void xiaozhi_codec_enable_input(bool enable)
{
    auto* codec = Board::GetInstance().GetAudioCodec();
    if (codec) codec->EnableInput(enable);
}

extern "C" int xiaozhi_codec_read(int16_t* buf, int samples)
{
    auto* codec = Board::GetInstance().GetAudioCodec();
    if (!codec) return 0;
    std::vector<int16_t> tmp(samples);
    if (!codec->InputData(tmp)) return 0;
    int n = std::min((int)tmp.size(), samples);
    memcpy(buf, tmp.data(), n * sizeof(int16_t));
    return n;
}

extern "C" void* xiaozhi_opus_encoder_create(int* frame_size_out, int* outbuf_size_out)
{
    esp_opus_enc_config_t cfg = {
        .sample_rate      = ESP_AUDIO_SAMPLE_RATE_16K,
        .channel          = ESP_AUDIO_MONO,
        .bits_per_sample  = ESP_AUDIO_BIT16,
        .bitrate          = ESP_OPUS_BITRATE_AUTO,
        .frame_duration   = ESP_OPUS_ENC_FRAME_DURATION_60_MS,
        .application_mode = ESP_OPUS_ENC_APPLICATION_AUDIO,
        .complexity       = 0,
        .enable_fec       = false,
        .enable_dtx       = true,
        .enable_vbr       = true,
    };
    void* enc = nullptr;
    auto ret = esp_opus_enc_open(&cfg, sizeof(cfg), &enc);
    if (ret != 0 || !enc) {
        ESP_LOGE(TAG, "opus encoder create failed: %d", ret);
        return nullptr;
    }
    esp_opus_enc_get_frame_size(enc, frame_size_out, outbuf_size_out);
    ESP_LOGI(TAG, "opus encoder created: frame_size=%d outbuf=%d", *frame_size_out, *outbuf_size_out);
    return enc;
}

extern "C" void xiaozhi_opus_encoder_destroy(void* enc)
{
    if (enc) esp_opus_enc_close(enc);
}

extern "C" int xiaozhi_opus_encode(void* enc, int16_t* pcm, uint8_t* outbuf, int outbuf_size)
{
    if (!enc || !pcm || !outbuf) return 0;
    esp_audio_enc_in_frame_t in = {
        .buffer = (uint8_t*)pcm,
        .len = (uint32_t)(960 * sizeof(int16_t)),  // 60ms @ 16kHz mono
    };
    esp_audio_enc_out_frame_t out = {
        .buffer = outbuf,
        .len = (uint32_t)outbuf_size,
        .encoded_bytes = 0,
    };
    auto ret = esp_opus_enc_process(enc, &in, &out);
    if (ret != 0) return 0;
    return (int)out.encoded_bytes;
}

/* ── STT-only listen session helpers ────────────────────────────────────── */

extern "C" bool xiaozhi_protocol_is_open(void)
{
    if (!s_initialized) return false;
    auto* p = Application::GetInstance().GetProtocol();
    return p != nullptr && p->IsAudioChannelOpened();
}

extern "C" bool xiaozhi_send_listen_start(int mode)
{
    if (!s_initialized) return false;
    auto& app = Application::GetInstance();
    auto* p = app.GetProtocol();
    if (!p || !p->IsAudioChannelOpened()) {
        ESP_LOGW(TAG, "send_listen_start: protocol not open");
        return false;
    }
    ListeningMode m;
    switch (mode) {
        case 0:  m = kListeningModeManualStop; break;
        case 1:  m = kListeningModeAutoStop;    break;
        default: m = kListeningModeRealtime;   break;
    }
    // Schedule on xiaozhi's main task to serialize with the event loop.
    app.Schedule([p, m]() {
        p->SendStartListening(m);
    });
    ESP_LOGI(TAG, "listen start scheduled (mode=%d)", mode);
    return true;
}

extern "C" bool xiaozhi_send_audio(const uint8_t* data, size_t len)
{
    if (!s_initialized || !data || len == 0) return false;
    auto& app = Application::GetInstance();
    auto* p = app.GetProtocol();
    if (!p || !p->IsAudioChannelOpened()) return false;

    // Copy the packet payload before scheduling (caller may free after return).
    auto payload = std::vector<uint8_t>(data, data + len);
    app.Schedule([p, payload = std::move(payload)]() mutable {
        auto pkt = std::make_unique<AudioStreamPacket>();
        pkt->sample_rate    = 16000;
        pkt->frame_duration = 60;
        pkt->timestamp      = 0;
        pkt->payload        = std::move(payload);
        p->SendAudio(std::move(pkt));
    });
    return true;
}

extern "C" bool xiaozhi_send_listen_stop(void)
{
    if (!s_initialized) return false;
    auto& app = Application::GetInstance();
    auto* p = app.GetProtocol();
    if (!p || !p->IsAudioChannelOpened()) return false;
    app.Schedule([p]() {
        p->SendStopListening();
    });
    ESP_LOGI(TAG, "listen stop scheduled");
    return true;
}

// xiaozhi_register_stt_callback uses std::function (C++ only) so it cannot
// have C linkage — declared without extern "C" here to match the header.
void xiaozhi_register_stt_callback(std::function<void(const std::string&)> cb)
{
    auto& app = Application::GetInstance();
    app.RegisterSttCallback(std::move(cb));
}

bool xiaozhi_open_audio_channel(void)
{
    if (!s_initialized) return false;
    auto* p = Application::GetInstance().GetProtocol();
    if (p == nullptr) {
        ESP_LOGW(TAG, "open_audio_channel: protocol not initialised");
        return false;
    }
    if (p->IsAudioChannelOpened()) {
        ESP_LOGI(TAG, "open_audio_channel: already open");
        return true;
    }

    if (s_open_sem == nullptr) {
        s_open_sem = xSemaphoreCreateBinary();
        if (s_open_sem == nullptr) {
            ESP_LOGE(TAG, "open_audio_channel: failed to create semaphore");
            return false;
        }
    }

    s_open_done.store(false);
    s_open_ok.store(false);
    auto& app = Application::GetInstance();
    app.Schedule([&app]() {
        auto* proto = app.GetProtocol();
        bool ok = false;
        if (proto != nullptr) {
            if (proto->IsAudioChannelOpened()) {
                ok = true;
            } else {
                ok = proto->OpenAudioChannel();
            }
        }
        s_open_ok.store(ok);
        s_open_done.store(true);
        xSemaphoreGive(s_open_sem);
    });

    if (xSemaphoreTake(s_open_sem, pdMS_TO_TICKS(5000)) != pdTRUE) {
        ESP_LOGE(TAG, "open_audio_channel: timed out waiting for handshake");
        return false;
    }
    bool ok = s_open_ok.load();
    ESP_LOGI(TAG, "open_audio_channel: %s", ok ? "ok" : "failed");
    return ok;
}

void xiaozhi_close_audio_channel(void)
{
    if (!s_initialized) return;
    auto& app = Application::GetInstance();
    app.Schedule([&app]() {
        auto* p = app.GetProtocol();
        if (p != nullptr && p->IsAudioChannelOpened()) {
            p->CloseAudioChannel();
        }
    });
}

extern "C" void xiaozhi_deactivate_screen(void)
{
    auto* display = static_cast<Tab5BridgeLcdDisplay*>(
        Board::GetInstance().GetDisplay()
    );
    if (display) {
        display->DeactivateScreen();
    }
}

extern "C" int xiaozhi_get_device_state(void)
{
    if (!s_initialized) return 0;  // kDeviceStateUnknown
    return (int)Application::GetInstance().GetDeviceState();
}

// C++-only wake callback — fires in addition to the internal protocol flow.
void xiaozhi_register_wake_callback(std::function<void(const std::string&)> cb)
{
    s_wake_callback = std::move(cb);
}

bool xiaozhi_set_input_tap(std::function<void(const int16_t*, size_t)> tap)
{
    if (!s_initialized) return false;
    auto& as = Application::GetInstance().GetAudioService();
    if (tap) {
        // Make sure the input task is alive (a previous suspend may have
        // stopped it), then pause wake word so the tap owns the full read
        // cadence — otherwise both branches would alternate at half rate.
        as.Start(StartMode::kInputOnly);
        as.EnableWakeWordDetection(false);
        as.SetInputTap(std::move(tap));
        ESP_LOGI(TAG, "input tap armed (wake word paused)");
    } else {
        as.SetInputTap(nullptr);
        as.EnableWakeWordDetection(true);
        ESP_LOGI(TAG, "input tap released (wake word resumed)");
    }
    return true;
}

// Internal helper: fired from Application::HandleWakeWordDetectedEvent.
void xiaozhi_ctl_fire_wake_callback(const std::string& word)
{
    if (s_wake_callback) {
        s_wake_callback(word);
    }
}

extern "C" void xiaozhi_ensure_output(void)
{
    if (!s_initialized) return;
    auto& app = Application::GetInstance();
    app.GetAudioService().Start(StartMode::kAll);
}

extern "C" void xiaozhi_stop_output(void)
{
    // Tasks stay alive — onClose only needs to deactivate the screen.
    // Abort any in-flight conversation so the server-side cancels TTS/VAD.
    if (!s_initialized) return;
    auto& app = Application::GetInstance();
    app.Schedule([&app]() {
        app.AbortSpeaking(kAbortReasonNone);
    });
}
