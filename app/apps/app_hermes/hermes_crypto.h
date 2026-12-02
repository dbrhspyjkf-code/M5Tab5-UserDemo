#pragma once
/*
 * hermes_crypto.h — Hermes Gadget Protocol v1 加密与编码原语 (header-only)。
 *
 * 与 hermes-gadget-sdk (MIT) / plugin/protocol.py 逐字节对齐:
 *   - SHA-256 (FIPS 180-4)
 *   - HMAC-SHA256 (RFC 2104)
 *   - Base64 编解码 (RFC 4648)
 *   - 小写十六进制
 *   - device_id = "hg-" + hex(sha256(key))[0..15]
 *   - auth_mac  = base64(HMAC-SHA256(key, "hermes-gadget/v1|" + device_id + "|" + nonce))
 *
 * 零外部依赖, 设备/桌面通用, 不占内部 RAM。
 */
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace hermes_crypto {

using Digest = std::array<uint8_t, 32>;

class Sha256 {
public:
    Sha256()
        : _h{0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
             0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u}
    {}

    void update(const uint8_t* data, size_t len)
    {
        _total += len;
        while (len > 0) {
            size_t take = 64 - _buf_len;
            if (take > len) take = len;
            std::memcpy(_buf + _buf_len, data, take);
            _buf_len += take;
            data += take;
            len -= take;
            if (_buf_len == 64) {
                _block(_buf);
                _buf_len = 0;
            }
        }
    }

    Digest finish()
    {
        uint64_t bits = _total * 8;
        uint8_t pad = 0x80;
        update(&pad, 1);
        uint8_t zero = 0;
        while (_buf_len != 56) update(&zero, 1);
        uint8_t len_be[8];
        for (int i = 0; i < 8; ++i) {
            len_be[i] = static_cast<uint8_t>(bits >> (56 - 8 * i));
        }
        update(len_be, 8);
        Digest out{};
        for (int i = 0; i < 8; ++i) {
            out[i * 4 + 0] = static_cast<uint8_t>(_h[i] >> 24);
            out[i * 4 + 1] = static_cast<uint8_t>(_h[i] >> 16);
            out[i * 4 + 2] = static_cast<uint8_t>(_h[i] >> 8);
            out[i * 4 + 3] = static_cast<uint8_t>(_h[i]);
        }
        return out;
    }

private:
    static inline uint32_t _rotr(uint32_t x, int n)
    {
        return (x >> n) | (x << (32 - n));
    }

    void _block(const uint8_t* p)
    {
        static constexpr uint32_t K[64] = {
            0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
            0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
            0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
            0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
            0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
            0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
            0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
            0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
            0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
            0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
            0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
            0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
            0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
            0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
            0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
            0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
        };
        uint32_t w[64];
        for (int i = 0; i < 16; ++i) {
            w[i] = (uint32_t(p[i * 4 + 0]) << 24) |
                   (uint32_t(p[i * 4 + 1]) << 16) |
                   (uint32_t(p[i * 4 + 2]) << 8) |
                   uint32_t(p[i * 4 + 3]);
        }
        for (int i = 16; i < 64; ++i) {
            uint32_t s0 = _rotr(w[i - 15], 7) ^ _rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = _rotr(w[i - 2], 17) ^ _rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = _h[0], b = _h[1], c = _h[2], d = _h[3];
        uint32_t e = _h[4], f = _h[5], g = _h[6], h = _h[7];
        for (int i = 0; i < 64; ++i) {
            uint32_t s1 = _rotr(e, 6) ^ _rotr(e, 11) ^ _rotr(e, 25);
            uint32_t ch = (e & f) ^ (~e & g);
            uint32_t t1 = h + s1 + ch + K[i] + w[i];
            uint32_t s0 = _rotr(a, 2) ^ _rotr(a, 13) ^ _rotr(a, 22);
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t t2 = s0 + maj;
            h = g; g = f; f = e; e = d + t1;
            d = c; c = b; b = a; a = t1 + t2;
        }
        _h[0] += a; _h[1] += b; _h[2] += c; _h[3] += d;
        _h[4] += e; _h[5] += f; _h[6] += g; _h[7] += h;
    }

    uint32_t _h[8];
    uint8_t  _buf[64]{};
    size_t   _buf_len = 0;
    uint64_t _total   = 0;
};

inline Digest sha256(const uint8_t* data, size_t len)
{
    Sha256 s;
    s.update(data, len);
    return s.finish();
}

inline Digest hmac_sha256(const uint8_t* key, size_t key_len,
                          const uint8_t* msg, size_t msg_len)
{
    uint8_t k[64]{};
    if (key_len > 64) {
        Digest kd = sha256(key, key_len);
        std::memcpy(k, kd.data(), kd.size());
    } else if (key_len > 0) {
        std::memcpy(k, key, key_len);
    }
    uint8_t ipad[64], opad[64];
    for (int i = 0; i < 64; ++i) {
        ipad[i] = k[i] ^ 0x36;
        opad[i] = k[i] ^ 0x5c;
    }
    Sha256 inner;
    inner.update(ipad, 64);
    inner.update(msg, msg_len);
    Digest ih = inner.finish();

    Sha256 outer;
    outer.update(opad, 64);
    outer.update(ih.data(), ih.size());
    return outer.finish();
}

inline std::string base64_encode(const uint8_t* data, size_t len)
{
    static constexpr char kB64[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((len + 2) / 3 * 4);
    size_t i = 0;
    for (; i + 2 < len; i += 3) {
        uint32_t v = (uint32_t(data[i]) << 16) |
                     (uint32_t(data[i + 1]) << 8) |
                     data[i + 2];
        out.push_back(kB64[(v >> 18) & 63]);
        out.push_back(kB64[(v >> 12) & 63]);
        out.push_back(kB64[(v >> 6) & 63]);
        out.push_back(kB64[v & 63]);
    }
    if (i < len) {
        uint32_t v = uint32_t(data[i]) << 16;
        if (i + 1 < len) v |= uint32_t(data[i + 1]) << 8;
        out.push_back(kB64[(v >> 18) & 63]);
        out.push_back(kB64[(v >> 12) & 63]);
        out.push_back(i + 1 < len ? kB64[(v >> 6) & 63] : '=');
        out.push_back('=');
    }
    return out;
}

inline bool base64_decode(const std::string& in, std::vector<uint8_t>& out)
{
    auto idx_of = [](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+' || c == '-') return 62;
        if (c == '/' || c == '_') return 63;
        return -1;
    };
    out.clear();
    out.reserve(in.size() * 3 / 4 + 1);
    uint32_t acc = 0;
    int bits = 0;
    size_t pad = 0;
    for (char c : in) {
        if (c == '=') { ++pad; continue; }
        if (pad) return false;
        if (c == '\r' || c == '\n' || c == ' ') continue;
        int v = idx_of(c);
        if (v < 0) return false;
        acc = (acc << 6) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<uint8_t>((acc >> bits) & 0xFF));
        }
    }
    return pad <= 2;
}

inline std::string hex_lower(const uint8_t* data, size_t len)
{
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(len * 2);
    for (size_t i = 0; i < len; ++i) {
        out.push_back(kHex[data[i] >> 4]);
        out.push_back(kHex[data[i] & 0x0F]);
    }
    return out;
}

inline std::string device_id_for_key(const uint8_t* key, size_t len)
{
    Digest d = sha256(key, len);
    return "hg-" + hex_lower(d.data(), 8);
}

inline std::string auth_mac(const uint8_t* key, size_t key_len,
                            const std::string& device_id,
                            const std::string& nonce)
{
    std::string msg = "hermes-gadget/v1|" + device_id + "|" + nonce;
    Digest mac = hmac_sha256(key, key_len,
                             reinterpret_cast<const uint8_t*>(msg.data()),
                             msg.size());
    return base64_encode(mac.data(), mac.size());
}

}  // namespace hermes_crypto
