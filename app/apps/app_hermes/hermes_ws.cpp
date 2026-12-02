/*
 * hermes_ws.cpp — 轻量 RFC6455 WebSocket 客户端实现。
 */
#include "hermes_ws.h"
#include "hermes_crypto.h"
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#ifndef PLATFORM_BUILD_DESKTOP
#include <arpa/inet.h>
#include <esp_crt_bundle.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <esp_tls.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

static constexpr size_t kMaxFrameSize = 1024 * 1024;  // 与服务端 MAX_FRAME_BYTES 对齐 (1 MiB)
static constexpr size_t kInitRxCap    = 32 * 1024;
static constexpr size_t kInitTxCap    = 8 * 1024;

#ifndef PLATFORM_BUILD_DESKTOP

static const char* TAG = "hermes_ws";

static void* psram_alloc(size_t n)
{
    void* p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) p = malloc(n);
    return p;
}

static void psram_free(void* p)
{
    if (p) heap_caps_free(p);
}

static bool parse_ws_url(const std::string& url,
                         bool& is_tls, std::string& host, int& port, std::string& path)
{
    size_t pos = url.find("://");
    if (pos == std::string::npos) return false;
    std::string scheme = url.substr(0, pos);
    for (auto& c : scheme) c = (char)std::tolower((unsigned char)c);
    if (scheme == "ws") {
        is_tls = false;
        port = 80;
    } else if (scheme == "wss") {
        is_tls = true;
        port = 443;
    } else {
        return false;
    }
    pos += 3;
    size_t slash = url.find('/', pos);
    std::string hostport = (slash == std::string::npos) ? url.substr(pos) : url.substr(pos, slash - pos);
    path = (slash == std::string::npos) ? "/" : url.substr(slash);
    if (hostport.empty()) return false;

    // 支持 IPv6 字面量 [::1]:8765 或普通 host:port
    if (hostport.front() == '[') {
        size_t rb = hostport.find(']');
        if (rb == std::string::npos) return false;
        host = hostport.substr(1, rb - 1);
        if (rb + 1 < hostport.size() && hostport[rb + 1] == ':') {
            port = atoi(hostport.substr(rb + 2).c_str());
        }
    } else {
        size_t colon = hostport.rfind(':');
        if (colon != std::string::npos) {
            host = hostport.substr(0, colon);
            port = atoi(hostport.substr(colon + 1).c_str());
        } else {
            host = hostport;
        }
    }
    return !host.empty() && port > 0 && port <= 65535;
}

HermesWs::HermesWs() = default;

HermesWs::~HermesWs()
{
    close();
    _freeBufs();
}

void HermesWs::_freeBufs()
{
    psram_free(_rx_buf);  _rx_buf = nullptr;  _rx_cap = 0;  _rx_len = 0;
    psram_free(_msg_buf); _msg_buf = nullptr; _msg_cap = 0; _msg_len = 0;
    psram_free(_tx_buf);  _tx_buf = nullptr;  _tx_cap = 0;
}

bool HermesWs::_ensureCap(uint8_t*& buf, size_t& cap, size_t need)
{
    if (need <= cap && buf) return true;
    if (need > kMaxFrameSize + 64) return false;
    size_t new_cap = cap ? cap : kInitRxCap;
    while (new_cap < need) new_cap *= 2;
    if (new_cap > kMaxFrameSize + 64) new_cap = kMaxFrameSize + 64;
    uint8_t* nb = static_cast<uint8_t*>(psram_alloc(new_cap));
    if (!nb) return false;
    if (buf) {
        size_t copy_n = (buf == _rx_buf) ? _rx_len : (buf == _msg_buf ? _msg_len : 0);
        if (copy_n > 0) std::memcpy(nb, buf, copy_n);
        psram_free(buf);
    }
    buf = nb;
    cap = new_cap;
    return true;
}

bool HermesWs::connect(const std::string& url,
                       const std::string& subprotocol,
                       int timeout_ms)
{
    close();
    _last_err.clear();
    _rx_len = 0;
    _msg_len = 0;
    _frag_active = false;

    std::string host, path;
    int port = 0;
    if (!parse_ws_url(url, _is_tls, host, port, path)) {
        _last_err = "无效的服务器地址";
        return false;
    }

    if (!_ensureCap(_rx_buf, _rx_cap, kInitRxCap) ||
        !_ensureCap(_tx_buf, _tx_cap, kInitTxCap)) {
        _last_err = "内存不足";
        return false;
    }

    if (_is_tls) {
        _tls = esp_tls_init();
        if (!_tls) {
            _last_err = "TLS 初始化失败";
            return false;
        }
        esp_tls_cfg_t cfg{};
        cfg.timeout_ms = timeout_ms;
        cfg.crt_bundle_attach = esp_crt_bundle_attach;
        int ret = esp_tls_conn_new_sync(host.c_str(), (int)host.size(), port, &cfg, _tls);
        if (ret != 1) {
            _last_err = "TLS 连接失败";
            ESP_LOGW(TAG, "TLS connect %s:%d failed (%d)", host.c_str(), port, ret);
            esp_tls_conn_destroy(_tls);
            _tls = nullptr;
            return false;
        }
        int sockfd = -1;
        if (esp_tls_get_conn_sockfd(_tls, &sockfd) == ESP_OK && sockfd >= 0) {
            _fd = sockfd;
            int one = 1;
            setsockopt(_fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
            struct timeval tv{};
            tv.tv_sec = 10;
            setsockopt(_fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
            tv.tv_sec = 0;
            tv.tv_usec = 200 * 1000;
            setsockopt(_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        }
    } else {
        struct addrinfo hints{};
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        char port_str[16];
        snprintf(port_str, sizeof(port_str), "%d", port);
        struct addrinfo* res = nullptr;
        int gai = getaddrinfo(host.c_str(), port_str, &hints, &res);
        if (gai != 0 || !res) {
            _last_err = "域名解析失败";
            ESP_LOGW(TAG, "getaddrinfo(%s:%d) failed: %d", host.c_str(), port, gai);
            return false;
        }
        _fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
        if (_fd < 0) {
            freeaddrinfo(res);
            _last_err = "创建 socket 失败";
            return false;
        }
        // 非阻塞 connect + select 限时, 避免断网时卡死 75s
        int flags = fcntl(_fd, F_GETFL, 0);
        fcntl(_fd, F_SETFL, flags | O_NONBLOCK);
        int rc = ::connect(_fd, res->ai_addr, res->ai_addrlen);
        freeaddrinfo(res);
        if (rc < 0 && errno != EINPROGRESS) {
            _last_err = "TCP 连接被拒";
            ESP_LOGW(TAG, "connect %s:%d errno=%d", host.c_str(), port, errno);
            ::close(_fd);
            _fd = -1;
            return false;
        }
        if (rc < 0) {
            fd_set wfds;
            FD_ZERO(&wfds);
            FD_SET(_fd, &wfds);
            struct timeval tv{};
            tv.tv_sec = timeout_ms / 1000;
            tv.tv_usec = (timeout_ms % 1000) * 1000;
            int sel = select(_fd + 1, nullptr, &wfds, nullptr, &tv);
            int so_err = 0;
            socklen_t slen = sizeof(so_err);
            getsockopt(_fd, SOL_SOCKET, SO_ERROR, &so_err, &slen);
            if (sel <= 0 || so_err != 0) {
                _last_err = (sel == 0) ? "连接超时" : "无法连接服务器";
                ESP_LOGW(TAG, "connect %s:%d sel=%d so_err=%d", host.c_str(), port, sel, so_err);
                ::close(_fd);
                _fd = -1;
                return false;
            }
        }
        // 恢复阻塞态 + 设收发超时和 TCP_NODELAY
        fcntl(_fd, F_SETFL, flags);
        int one = 1;
        setsockopt(_fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        struct timeval stv{};
        stv.tv_sec = 10;
        setsockopt(_fd, SOL_SOCKET, SO_SNDTIMEO, &stv, sizeof(stv));
        stv.tv_sec = 0;
        stv.tv_usec = 200 * 1000;
        setsockopt(_fd, SOL_SOCKET, SO_RCVTIMEO, &stv, sizeof(stv));
    }

    // 发送 RFC6455 Upgrade 握手
    uint8_t key_raw[16];
    esp_fill_random(key_raw, sizeof(key_raw));
    std::string ws_key = hermes_crypto::base64_encode(key_raw, sizeof(key_raw));

    std::string host_hdr = host;
    if ((!_is_tls && port != 80) || (_is_tls && port != 443)) {
        host_hdr += ":" + std::to_string(port);
    }
    std::string req = "GET " + path + " HTTP/1.1\r\n"
                      "Host: " + host_hdr + "\r\n"
                      "Upgrade: websocket\r\n"
                      "Connection: Upgrade\r\n"
                      "Sec-WebSocket-Key: " + ws_key + "\r\n"
                      "Sec-WebSocket-Version: 13\r\n";
    if (!subprotocol.empty()) {
        req += "Sec-WebSocket-Protocol: " + subprotocol + "\r\n";
    }
    req += "\r\n";

    if (!_writeAll(reinterpret_cast<const uint8_t*>(req.data()), req.size())) {
        _last_err = "握手发送失败";
        close();
        return false;
    }

    // 读响应头直到 \r\n\r\n (上限 timeout_ms)
    const int64_t deadline_us = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    size_t hdr_end = std::string::npos;
    while (esp_timer_get_time() < deadline_us) {
        if (_rx_len >= 4) {
            for (size_t i = 0; i + 3 < _rx_len; ++i) {
                if (_rx_buf[i] == '\r' && _rx_buf[i + 1] == '\n' &&
                    _rx_buf[i + 2] == '\r' && _rx_buf[i + 3] == '\n') {
                    hdr_end = i + 4;
                    break;
                }
            }
            if (hdr_end != std::string::npos) break;
        }
        if (_rx_len >= 8192) {
            _last_err = "握手响应过大";
            close();
            return false;
        }
        int left_ms = (int)((deadline_us - esp_timer_get_time()) / 1000);
        if (left_ms <= 0) break;
        int got = _readSome(_rx_buf + _rx_len, _rx_cap - _rx_len, std::min(left_ms, 200));
        if (got < 0) {
            _last_err = "握手期间断开";
            close();
            return false;
        }
        _rx_len += (size_t)got;
    }

    if (hdr_end == std::string::npos) {
        _last_err = "握手超时";
        close();
        return false;
    }

    std::string resp(reinterpret_cast<const char*>(_rx_buf), hdr_end);
    // 校验首行是否 HTTP/1.1 101
    size_t eol = resp.find("\r\n");
    std::string status_line = (eol == std::string::npos) ? resp : resp.substr(0, eol);
    if (status_line.find(" 101") == std::string::npos) {
        ESP_LOGW(TAG, "WS upgrade rejected: %s", status_line.c_str());
        _last_err = "WS 升级被拒: " + status_line.substr(0, 40);
        close();
        return false;
    }

    // 保留握手头之后紧跟着到达的帧字节
    size_t rem = _rx_len - hdr_end;
    if (rem > 0) std::memmove(_rx_buf, _rx_buf + hdr_end, rem);
    _rx_len = rem;
    _connected = true;
    ESP_LOGI(TAG, "connected to %s", url.c_str());
    return true;
}

void HermesWs::close()
{
    if (_connected) {
        // 尽力发一个 Close 控制帧 (1000 normal)
        uint8_t code[2] = {0x03, 0xE8};
        _sendFrame(0x08, code, 2);
    }
    _connected = false;
    if (_is_tls) {
        if (_tls) {
            esp_tls_conn_destroy(_tls);
            _tls = nullptr;
        }
        _fd = -1;
    } else {
        if (_fd >= 0) {
            shutdown(_fd, SHUT_RDWR);
            ::close(_fd);
            _fd = -1;
        }
    }
    _rx_len = 0;
    _msg_len = 0;
    _frag_active = false;
}

bool HermesWs::_writeAll(const uint8_t* data, size_t len)
{
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = 0;
        if (_is_tls) {
            if (!_tls) return false;
            n = esp_tls_conn_write(_tls, data + sent, len - sent);
            if (n == ESP_TLS_ERR_SSL_WANT_WRITE || n == ESP_TLS_ERR_SSL_WANT_READ) {
                vTaskDelay(pdMS_TO_TICKS(5));
                continue;
            }
        } else {
            if (_fd < 0) return false;
            n = ::send(_fd, data + sent, len - sent, 0);
            if (n < 0 && (errno == EINTR)) continue;
        }
        if (n <= 0) {
            ESP_LOGW(TAG, "write failed: n=%d errno=%d", (int)n, errno);
            return false;
        }
        sent += (size_t)n;
    }
    return true;
}

bool HermesWs::_waitReadable(int timeout_ms)
{
    if (_is_tls && _tls && esp_tls_get_bytes_avail(_tls) > 0) return true;
    if (_fd < 0) return false;
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(_fd, &rfds);
    struct timeval tv{};
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    int r = select(_fd + 1, &rfds, nullptr, nullptr, &tv);
    return r > 0;
}

int HermesWs::_readSome(uint8_t* dst, size_t cap, int timeout_ms)
{
    if (cap == 0) return 0;
    if (!_waitReadable(timeout_ms)) return 0;

    if (_is_tls) {
        if (!_tls) return -1;
        ssize_t n = esp_tls_conn_read(_tls, dst, cap);
        if (n == ESP_TLS_ERR_SSL_WANT_READ || n == ESP_TLS_ERR_SSL_WANT_WRITE) return 0;
        if (n <= 0) return -1;
        return (int)n;
    } else {
        if (_fd < 0) return -1;
        ssize_t n = ::recv(_fd, dst, cap, MSG_DONTWAIT);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return 0;
            return -1;
        }
        if (n == 0) return -1;  // 对端关闭
        return (int)n;
    }
}

bool HermesWs::_sendFrame(uint8_t opcode, const uint8_t* data, size_t len)
{
    if (len > kMaxFrameSize) return false;
    size_t hdr_len = 2 + 4;  // FIN+opcode, MASK+len, 4B mask
    if (len >= 126 && len <= 65535) hdr_len += 2;
    else if (len > 65535) hdr_len += 8;

    if (!_ensureCap(_tx_buf, _tx_cap, hdr_len + len)) return false;

    size_t off = 0;
    _tx_buf[off++] = static_cast<uint8_t>(0x80 | (opcode & 0x0F));
    if (len < 126) {
        _tx_buf[off++] = static_cast<uint8_t>(0x80 | len);
    } else if (len <= 65535) {
        _tx_buf[off++] = 0x80 | 126;
        _tx_buf[off++] = static_cast<uint8_t>((len >> 8) & 0xFF);
        _tx_buf[off++] = static_cast<uint8_t>(len & 0xFF);
    } else {
        _tx_buf[off++] = 0x80 | 127;
        uint64_t l64 = len;
        for (int i = 7; i >= 0; --i) {
            _tx_buf[off++] = static_cast<uint8_t>((l64 >> (i * 8)) & 0xFF);
        }
    }

    uint8_t mask[4];
    esp_fill_random(mask, 4);
    std::memcpy(_tx_buf + off, mask, 4);
    off += 4;

    for (size_t i = 0; i < len; ++i) {
        _tx_buf[off + i] = data[i] ^ mask[i & 3];
    }

    if (!_writeAll(_tx_buf, off + len)) {
        _connected = false;
        return false;
    }
    return true;
}

bool HermesWs::sendText(const char* data, size_t len)
{
    if (!_connected) return false;
    return _sendFrame(0x01, reinterpret_cast<const uint8_t*>(data), len);
}

bool HermesWs::sendBinary(const uint8_t* data, size_t len)
{
    if (!_connected) return false;
    return _sendFrame(0x02, data, len);
}

bool HermesWs::poll(int timeout_ms, const MsgCallback& cb)
{
    if (!_connected) return false;

    // 若上次接收留下完整帧, 先处理
    if (_rx_len > 0) {
        if (!_processFrames(cb)) return false;
    }

    // 读一轮数据 (最多连续非阻塞读几次, 吃光内核/TLS 已到数据, 不饿死主循环)
    int wait = timeout_ms;
    for (int round = 0; round < 8 && _connected; ++round) {
        if (_rx_cap - _rx_len < 4096) {
            if (!_ensureCap(_rx_buf, _rx_cap, _rx_len + 16384)) {
                _last_err = "接收缓冲不足";
                close();
                return false;
            }
        }
        int got = _readSome(_rx_buf + _rx_len, _rx_cap - _rx_len, wait);
        wait = 0;  // 后续轮次零等待
        if (got < 0) {
            _last_err = "连接已断开";
            close();
            return false;
        }
        if (got == 0) break;
        _rx_len += (size_t)got;
        if (!_processFrames(cb)) return false;
    }
    return _connected;
}

bool HermesWs::_processFrames(const MsgCallback& cb)
{
    size_t off = 0;
    while (_connected && off < _rx_len) {
        size_t avail = _rx_len - off;
        if (avail < 2) break;

        uint8_t b0 = _rx_buf[off];
        uint8_t b1 = _rx_buf[off + 1];
        bool fin = (b0 & 0x80) != 0;
        uint8_t opcode = b0 & 0x0F;
        bool masked = (b1 & 0x80) != 0;
        uint64_t plen = b1 & 0x7F;
        size_t hlen = 2;

        if (plen == 126) {
            if (avail < 4) break;
            plen = ((uint64_t)_rx_buf[off + 2] << 8) | _rx_buf[off + 3];
            hlen += 2;
        } else if (plen == 127) {
            if (avail < 10) break;
            plen = 0;
            for (int i = 0; i < 8; ++i) plen = (plen << 8) | _rx_buf[off + 2 + i];
            hlen += 8;
        }
        uint8_t mkey[4]{};
        if (masked) {
            if (avail < hlen + 4) break;
            std::memcpy(mkey, _rx_buf + off + hlen, 4);
            hlen += 4;
        }
        if (plen > kMaxFrameSize) {
            ESP_LOGW(TAG, "oversized frame: %llu", (unsigned long long)plen);
            _last_err = "帧过大";
            close();
            return false;
        }
        if (avail < hlen + (size_t)plen) break;

        uint8_t* payload = _rx_buf + off + hlen;
        size_t n = (size_t)plen;
        if (masked) {
            for (size_t i = 0; i < n; ++i) payload[i] ^= mkey[i & 3];
        }

        off += hlen + n;

        // 控制帧 (0x08..0x0A): 可交错在数据分片中间
        if (opcode == 0x08) {  // Close
            ESP_LOGI(TAG, "received WS Close frame");
            _connected = false;
            // 回复 Close 帧后清理 socket
            _sendFrame(0x08, nullptr, 0);
            close();
            return false;
        } else if (opcode == 0x09) {  // Ping
            if (n <= 125) _sendFrame(0x0A, payload, n);
            continue;
        } else if (opcode == 0x0A) {  // Pong
            continue;
        }

        // 数据帧 (Text / Binary / Continuation)
        if (opcode == 0x01 || opcode == 0x02) {
            bool is_bin = (opcode == 0x02);
            if (fin && !_frag_active) {
                // 零拷贝快速路径: 单帧完整消息直传回调
                if (cb) cb(payload, n, is_bin);
            } else {
                _frag_active = true;
                _frag_binary = is_bin;
                _msg_len = 0;
                if (n > 0) {
                    if (!_ensureCap(_msg_buf, _msg_cap, n)) {
                        _last_err = "重组缓冲不足";
                        close();
                        return false;
                    }
                    std::memcpy(_msg_buf, payload, n);
                    _msg_len = n;
                }
                if (fin) {
                    _frag_active = false;
                    if (cb) cb(_msg_buf, _msg_len, _frag_binary);
                    _msg_len = 0;
                }
            }
        } else if (opcode == 0x00) {  // Continuation
            if (!_frag_active) continue;
            if (_msg_len + n > kMaxFrameSize || !_ensureCap(_msg_buf, _msg_cap, _msg_len + n)) {
                _last_err = "分片消息过大";
                close();
                return false;
            }
            if (n > 0) {
                std::memcpy(_msg_buf + _msg_len, payload, n);
                _msg_len += n;
            }
            if (fin) {
                _frag_active = false;
                if (cb) cb(_msg_buf, _msg_len, _frag_binary);
                _msg_len = 0;
            }
        }
    }

    if (off > 0 && _rx_buf) {
        size_t rem = _rx_len - off;
        if (rem > 0) std::memmove(_rx_buf, _rx_buf + off, rem);
        _rx_len = rem;
    }
    return _connected;
}

#else  // PLATFORM_BUILD_DESKTOP stub (Tab5 仅设备固件链路)

HermesWs::HermesWs() = default;
HermesWs::~HermesWs() = default;
bool HermesWs::connect(const std::string&, const std::string&, int) { _last_err = "desktop stub"; return false; }
void HermesWs::close() { _connected = false; }
bool HermesWs::sendText(const char*, size_t) { return false; }
bool HermesWs::sendBinary(const uint8_t*, size_t) { return false; }
bool HermesWs::poll(int, const MsgCallback&) { return false; }

#endif
