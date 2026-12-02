#pragma once
/*
 * hermes_ws.h — 轻量 RFC6455 WebSocket 客户端 (设备专用, ws:// + wss://)。
 *
 * 设计要点:
 *   - 单线程驱动 (connect / poll / sendText / sendBinary / close 均在网络
 *     worker 线程调用), 彻底规避 esp_tls 并发读写竞态。
 *   - 所有收发缓冲显式落 PSRAM (heap_caps_malloc MALLOC_CAP_SPIRAM),
 *     不挤压 Tab5 ~24KB 内部 RAM 稳态余量。
 *   - 完整支持 RFC6455: subprotocol 协商、分片重组、控制帧交错 (Ping/Pong/Close)、
 *     64-bit 帧长、客户端掩码、TCP_NODELAY、connect 超时。
 */
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

#ifndef PLATFORM_BUILD_DESKTOP
struct esp_tls;
#endif

class HermesWs {
public:
    using MsgCallback = std::function<void(const uint8_t* data, size_t len, bool binary)>;

    HermesWs();
    ~HermesWs();

    HermesWs(const HermesWs&) = delete;
    HermesWs& operator=(const HermesWs&) = delete;

    // 连接到 ws:// 或 wss:// URL。subprotocol 可为空 (协议默认 "hermes-gadget.v1")。
    bool connect(const std::string& url,
                 const std::string& subprotocol = "hermes-gadget.v1",
                 int timeout_ms = 5000);

    // 主动关闭并释放 socket / TLS。幂等。
    void close();

    bool isConnected() const { return _connected; }
    const std::string& lastError() const { return _last_err; }

    bool sendText(const char* data, size_t len);
    bool sendText(const std::string& s) { return sendText(s.data(), s.size()); }
    bool sendBinary(const uint8_t* data, size_t len);

    // 等待可读最多 timeout_ms 毫秒并分发所有完整帧。
    // 返回 true=连接仍活跃, false=已断开或错误。
    bool poll(int timeout_ms, const MsgCallback& cb);

private:
    bool _sendFrame(uint8_t opcode, const uint8_t* data, size_t len);
    bool _writeAll(const uint8_t* data, size_t len);
    int  _readSome(uint8_t* dst, size_t cap, int timeout_ms);
    bool _waitReadable(int timeout_ms);
    bool _processFrames(const MsgCallback& cb);
    bool _ensureCap(uint8_t*& buf, size_t& cap, size_t need);
    void _freeBufs();

    bool        _connected = false;
    bool        _is_tls    = false;
    int         _fd        = -1;
#ifndef PLATFORM_BUILD_DESKTOP
    esp_tls*    _tls       = nullptr;
#endif
    std::string _last_err;

    // PSRAM 缓冲
    uint8_t* _rx_buf  = nullptr;
    size_t   _rx_cap  = 0;
    size_t   _rx_len  = 0;

    uint8_t* _msg_buf = nullptr;
    size_t   _msg_cap = 0;
    size_t   _msg_len = 0;
    bool     _frag_active = false;
    bool     _frag_binary = false;

    uint8_t* _tx_buf  = nullptr;
    size_t   _tx_cap  = 0;
};
