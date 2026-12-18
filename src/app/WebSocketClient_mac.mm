#include "app/WebSocketClient_linux.h"

#include "app/NetStream_linux.h"
#include "core/Proxy.h"

#include <CommonCrypto/CommonDigest.h>
#include <Security/SecRandom.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstring>
#include <mutex>

namespace st::app::net {

namespace {

constexpr size_t kMaxFrame = 16u << 20;
constexpr char kGuid[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";

int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::string base64(const uint8_t* data, size_t n) {
    static constexpr char kTbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((n + 2) / 3) * 4);
    for (size_t i = 0; i < n; i += 3) {
        const uint32_t b0 = data[i];
        const bool has1 = i + 1 < n;
        const bool has2 = i + 2 < n;
        const uint32_t b1 = has1 ? data[i + 1] : 0;
        const uint32_t b2 = has2 ? data[i + 2] : 0;
        const uint32_t v = (b0 << 16) | (b1 << 8) | b2;
        out.push_back(kTbl[(v >> 18) & 63]);
        out.push_back(kTbl[(v >> 12) & 63]);
        out.push_back(has1 ? kTbl[(v >> 6) & 63] : '=');
        out.push_back(has2 ? kTbl[v & 63] : '=');
    }
    return out;
}

std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string trim(const std::string& s) {
    const size_t b = s.find_first_not_of(" \t");
    if (b == std::string::npos) return {};
    return s.substr(b, s.find_last_not_of(" \t") - b + 1);
}

std::array<uint8_t, 20> sha1Bytes(const std::string& in) {
    std::array<uint8_t, 20> digest{};
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    CC_SHA1(in.data(), static_cast<CC_LONG>(in.size()), digest.data());
#pragma clang diagnostic pop
    return digest;
}

} // namespace

struct WebSocketClient::Impl {
    std::mutex m;
    std::shared_ptr<Stream> stream;
    std::atomic<bool> cancel{false};
    std::vector<uint8_t> in;
    std::atomic<bool> closeSent{false};

    std::shared_ptr<Stream> current() {
        std::lock_guard lk(m);
        return stream;
    }

    bool sendFrame(uint8_t opcode, const uint8_t* data, size_t n) {
        auto s = current();
        if (!s) return false;
        std::vector<uint8_t> f;
        f.reserve(n + 14);
        f.push_back(static_cast<uint8_t>(0x80 | opcode));
        if (n < 126) {
            f.push_back(static_cast<uint8_t>(0x80 | n));
        } else if (n <= 0xFFFF) {
            f.push_back(0x80 | 126);
            f.push_back(static_cast<uint8_t>(n >> 8));
            f.push_back(static_cast<uint8_t>(n));
        } else {
            f.push_back(0x80 | 127);
            for (int i = 7; i >= 0; --i) f.push_back(static_cast<uint8_t>(static_cast<uint64_t>(n) >> (8 * i)));
        }
        uint8_t mask[4];
        if (SecRandomCopyBytes(kSecRandomDefault, sizeof mask, mask) != errSecSuccess) return false;
        f.insert(f.end(), mask, mask + 4);
        const size_t start = f.size();
        f.insert(f.end(), data, data + n);
        for (size_t i = 0; i < n; ++i) f[start + i] ^= mask[i & 3];
        return s->writeAll(f.data(), f.size());
    }
};

WebSocketClient::WebSocketClient() : impl_(std::make_unique<Impl>()) {}
WebSocketClient::~WebSocketClient() { abort(); }

bool WebSocketClient::connect(const std::string& host, uint16_t port, bool secure, const std::string& path,
                              const std::string& protocol, int timeoutMs, std::string& error) {
    auto& im = *impl_;
    const int64_t deadline = nowMs() + timeoutMs;
    const int fd = proxy::openConnection(host, port, timeoutMs, &im.cancel, error);
    if (fd < 0) return false;
    auto s = std::make_shared<Stream>(fd);
    {
        std::lock_guard lk(im.m);
        if (im.cancel) {
            error = "cancelled";
            return false;
        }
        im.stream = s;
    }
    auto remaining = [&] { return static_cast<int>(std::max<int64_t>(1, deadline - nowMs())); };
    if (secure && !s->startTls(host, true, remaining(), error)) return false;

    uint8_t nonce[16];
    if (SecRandomCopyBytes(kSecRandomDefault, sizeof nonce, nonce) != errSecSuccess) {
        error = "no randomness";
        return false;
    }
    const std::string key = base64(nonce, sizeof nonce);
    const bool defaultPort = (secure && port == 443) || (!secure && port == 80);
    const std::string hostHeader = (host.find(':') != std::string::npos ? "[" + host + "]" : host) +
                                   (defaultPort ? "" : ":" + std::to_string(port));
    std::string req = "GET " + (path.empty() ? std::string("/") : path) + " HTTP/1.1\r\nHost: " + hostHeader +
                      "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: " + key +
                      "\r\nSec-WebSocket-Version: 13\r\n";
    if (!protocol.empty()) req += "Sec-WebSocket-Protocol: " + protocol + "\r\n";
    req += "User-Agent: ShadeTube\r\n\r\n";
    if (!s->writeAll(req.data(), req.size(), remaining())) {
        error = "upgrade request not sent";
        return false;
    }
    std::string head;
    size_t end = std::string::npos;
    char buf[4096];
    while ((end = head.find("\r\n\r\n")) == std::string::npos) {
        if (head.size() > 16 * 1024) {
            error = "oversized upgrade answer";
            return false;
        }
        const int n = s->read(buf, sizeof buf, remaining());
        if (n <= 0) {
            error = n == 0 ? "timed out" : "closed during the upgrade";
            return false;
        }
        head.append(buf, static_cast<size_t>(n));
        if (nowMs() >= deadline) {
            error = "timed out";
            return false;
        }
    }
    im.in.assign(head.begin() + static_cast<std::ptrdiff_t>(end + 4), head.end());
    head.resize(end);
    const size_t eol = head.find("\r\n");
    const std::string status = head.substr(0, eol);
    const size_t sp = status.find(' ');
    const int code = sp == std::string::npos ? 0 : std::atoi(status.c_str() + sp + 1);
    if (code != 101) {
        error = "HTTP " + std::to_string(code) + " instead of a WebSocket upgrade";
        return false;
    }
    std::string accept, upgrade;
    for (size_t pos = eol; pos != std::string::npos && pos < head.size();) {
        const size_t startLine = pos + 2;
        const size_t e = head.find("\r\n", startLine);
        const std::string line = head.substr(startLine, e == std::string::npos ? std::string::npos : e - startLine);
        pos = e;
        const size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        const std::string name = lower(trim(line.substr(0, colon)));
        if (name == "sec-websocket-accept") accept = trim(line.substr(colon + 1));
        else if (name == "upgrade") upgrade = lower(trim(line.substr(colon + 1)));
    }
    const auto digest = sha1Bytes(key + kGuid);
    if (upgrade != "websocket" || accept != base64(digest.data(), digest.size())) {
        error = "not a WebSocket upgrade (accept key)";
        return false;
    }
    return true;
}

bool WebSocketClient::sendBinary(std::span<const uint8_t> data) { return impl_->sendFrame(0x2, data.data(), data.size()); }

WebSocketClient::Result WebSocketClient::receive(std::vector<uint8_t>& out, int timeoutMs, std::string& why) {
    auto& im = *impl_;
    auto s = im.current();
    if (!s) {
        why = "not connected";
        return Result::Error;
    }
    const int64_t deadline = nowMs() + timeoutMs;
    bool got = false;
    for (;;) {
        while (im.in.size() >= 2) {
            const uint8_t b0 = im.in[0], b1 = im.in[1];
            const uint8_t opcode = b0 & 0x0F;
            const bool masked = (b1 & 0x80) != 0;
            uint64_t len = b1 & 0x7F;
            size_t pos = 2;
            if (len == 126) {
                if (im.in.size() < 4) break;
                len = (static_cast<uint64_t>(im.in[2]) << 8) | im.in[3];
                pos = 4;
            } else if (len == 127) {
                if (im.in.size() < 10) break;
                len = 0;
                for (int i = 0; i < 8; ++i) len = (len << 8) | im.in[2 + i];
                pos = 10;
            }
            if (b0 & 0x70) {
                why = "reserved bits set";
                return Result::Error;
            }
            if (len > kMaxFrame) {
                why = "oversized frame";
                return Result::Error;
            }
            uint8_t mask[4] = {};
            if (masked) {
                if (im.in.size() < pos + 4) break;
                std::memcpy(mask, im.in.data() + pos, 4);
                pos += 4;
            }
            if (im.in.size() < pos + len) break;
            std::vector<uint8_t> payload(im.in.begin() + static_cast<std::ptrdiff_t>(pos),
                                         im.in.begin() + static_cast<std::ptrdiff_t>(pos + len));
            im.in.erase(im.in.begin(), im.in.begin() + static_cast<std::ptrdiff_t>(pos + len));
            if (masked) {
                for (size_t i = 0; i < payload.size(); ++i) payload[i] ^= mask[i & 3];
            }
            switch (opcode) {
            case 0x0:
            case 0x1:
            case 0x2:
                out.insert(out.end(), payload.begin(), payload.end());
                got = true;
                break;
            case 0x8:
                if (!im.closeSent.exchange(true)) {
                    im.sendFrame(0x8, payload.data(), std::min<size_t>(payload.size(), 2));
                }
                why = "closed by the server";
                return got ? Result::Data : Result::Closed;
            case 0x9:
                im.sendFrame(0xA, payload.data(), std::min<size_t>(payload.size(), 125));
                break;
            case 0xA:
                break;
            default:
                why = "unknown opcode";
                return Result::Error;
            }
        }
        if (got) return Result::Data;
        const int64_t l = deadline - nowMs();
        if (l <= 0) return Result::Timeout;
        uint8_t buf[16384];
        const int n = s->read(buf, sizeof buf, static_cast<int>(l));
        if (n == 0) return Result::Timeout;
        if (n < 0) {
            why = s->closed() ? "connection closed" : "receive failed";
            return Result::Closed;
        }
        im.in.insert(im.in.end(), buf, buf + n);
    }
}

void WebSocketClient::close() {
    auto& im = *impl_;
    if (im.closeSent.exchange(true)) return;
    const uint8_t code[2] = {0x03, 0xE8};
    im.sendFrame(0x8, code, sizeof code);
}

void WebSocketClient::abort() {
    auto& im = *impl_;
    im.cancel = true;
    if (auto s = im.current()) s->shutdown();
}

} // namespace st::app::net
