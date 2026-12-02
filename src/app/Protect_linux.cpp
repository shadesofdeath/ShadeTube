// Secrets at rest on Linux (see Protect.h).
#include "app/Protect.h"

#include <libsecret/secret.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <mutex>
#include <unistd.h>
#include <vector>

namespace st::app::protect {

namespace {

constexpr size_t kKeyBytes = 32, kNonceBytes = 12, kTagBytes = 16;
constexpr char kMagic[4] = {'S', 'T', 'P', '1'};
constexpr std::string_view kAad = "ShadeTube protect v1";
using Key = std::vector<uint8_t>;

const SecretSchema* keySchema() {
    static const SecretSchema schema = {"io.github.shadesofdeath.ShadeTube.DataKey",
                                        SECRET_SCHEMA_NONE,
                                        {{"purpose", SECRET_SCHEMA_ATTRIBUTE_STRING}, {nullptr, SECRET_SCHEMA_ATTRIBUTE_STRING}},
                                        0, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
    return &schema;
}

std::string toHex(const Key& k) {
    static constexpr char d[] = "0123456789abcdef";
    std::string s;
    for (uint8_t b : k) {
        s += d[b >> 4];
        s += d[b & 15];
    }
    return s;
}

std::optional<Key> fromHex(std::string_view s) {
    if (s.size() != kKeyBytes * 2) return std::nullopt;
    Key k(kKeyBytes);
    for (size_t i = 0; i < kKeyBytes; ++i) {
        auto v = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; };
        const int hi = v(s[2 * i]), lo = v(s[2 * i + 1]);
        if (hi < 0 || lo < 0) return std::nullopt;
        k[i] = static_cast<uint8_t>(hi << 4 | lo);
    }
    return k;
}

std::optional<Key> randomKey() {
    Key k(kKeyBytes);
    if (RAND_bytes(k.data(), static_cast<int>(k.size())) != 1) return std::nullopt;
    return k;
}

std::optional<Key> keyFromKeyring() {
    GError* err = nullptr;
    gchar* stored = secret_password_lookup_sync(keySchema(), nullptr, &err, "purpose", "data-key", nullptr);
    if (err) {   // no Secret Service in this session
        g_error_free(err);
        return std::nullopt;
    }
    if (stored) {
        auto key = fromHex(stored);
        secret_password_free(stored);
        return key;   // something else under our name: never overwritten
    }
    auto key = randomKey();
    if (!key) return std::nullopt;
    const std::string text = toHex(*key);
    const bool ok = secret_password_store_sync(keySchema(), SECRET_COLLECTION_DEFAULT, "ShadeTube data key", text.c_str(), nullptr,
                                               &err, "purpose", "data-key", nullptr);
    if (err) g_error_free(err);
    if (!ok) return std::nullopt;
    return key;
}

std::optional<Key> keyFromFile(const std::filesystem::path& file) {
    if (const int fd = ::open(file.c_str(), O_RDONLY | O_CLOEXEC); fd >= 0) {
        uint8_t buf[kKeyBytes + 1];
        const ssize_t n = ::read(fd, buf, sizeof buf);
        ::close(fd);
        if (n == static_cast<ssize_t>(kKeyBytes)) return Key(buf, buf + kKeyBytes);
        return std::nullopt;
    }
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    auto key = randomKey();
    if (!key) return std::nullopt;
    const int fd = ::open(file.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) return keyFromFile(file);   // another thread / process made it first
    const bool ok = ::write(fd, key->data(), key->size()) == static_cast<ssize_t>(key->size()) && fsync(fd) == 0;
    ::close(fd);
    if (!ok) return std::nullopt;
    return key;
}

std::optional<Key> dataKey() {
    static std::mutex m;
    static std::optional<Key> cached;
    std::lock_guard lk(m);
    if (!cached) {
        const char* sandbox = std::getenv("SHADETUBE_DATA_DIR");
        cached = sandbox && *sandbox ? keyFromFile(std::filesystem::path(sandbox) / "data-key") : keyFromKeyring();
    }
    return cached;
}

struct Ctx {
    EVP_CIPHER_CTX* c = EVP_CIPHER_CTX_new();
    ~Ctx() { EVP_CIPHER_CTX_free(c); }
};

} // namespace

std::optional<std::string> seal(std::string_view plain) {
    const auto key = dataKey();
    if (!key) return std::nullopt;
    std::string out(sizeof kMagic + kNonceBytes + plain.size() + kTagBytes, '\0');
    std::memcpy(out.data(), kMagic, sizeof kMagic);
    auto* nonce = reinterpret_cast<uint8_t*>(out.data() + sizeof kMagic);
    auto* body = nonce + kNonceBytes;
    if (RAND_bytes(nonce, static_cast<int>(kNonceBytes)) != 1) return std::nullopt;
    Ctx ctx;
    int len = 0;
    bool ok = ctx.c && EVP_EncryptInit_ex(ctx.c, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) == 1 &&
              EVP_CIPHER_CTX_ctrl(ctx.c, EVP_CTRL_GCM_SET_IVLEN, static_cast<int>(kNonceBytes), nullptr) == 1 &&
              EVP_EncryptInit_ex(ctx.c, nullptr, nullptr, key->data(), nonce) == 1 &&
              EVP_EncryptUpdate(ctx.c, nullptr, &len, reinterpret_cast<const uint8_t*>(kAad.data()), static_cast<int>(kAad.size())) == 1;
    if (ok && !plain.empty())
        ok = EVP_EncryptUpdate(ctx.c, body, &len, reinterpret_cast<const uint8_t*>(plain.data()), static_cast<int>(plain.size())) == 1;
    if (ok) ok = EVP_EncryptFinal_ex(ctx.c, body + plain.size(), &len) == 1;
    if (ok) ok = EVP_CIPHER_CTX_ctrl(ctx.c, EVP_CTRL_GCM_GET_TAG, static_cast<int>(kTagBytes), body + plain.size()) == 1;
    if (!ok) return std::nullopt;
    return out;
}

std::optional<std::string> open(std::string_view sealed) {
    if (sealed.size() < sizeof kMagic + kNonceBytes + kTagBytes || std::memcmp(sealed.data(), kMagic, sizeof kMagic) != 0)
        return std::nullopt;
    const auto key = dataKey();
    if (!key) return std::nullopt;
    const auto* nonce = reinterpret_cast<const uint8_t*>(sealed.data() + sizeof kMagic);
    const auto* body = nonce + kNonceBytes;
    const size_t n = sealed.size() - sizeof kMagic - kNonceBytes - kTagBytes;
    std::string out(n, '\0');
    uint8_t tag[kTagBytes];
    std::memcpy(tag, body + n, kTagBytes);
    Ctx ctx;
    int len = 0;
    bool ok = ctx.c && EVP_DecryptInit_ex(ctx.c, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) == 1 &&
              EVP_CIPHER_CTX_ctrl(ctx.c, EVP_CTRL_GCM_SET_IVLEN, static_cast<int>(kNonceBytes), nullptr) == 1 &&
              EVP_DecryptInit_ex(ctx.c, nullptr, nullptr, key->data(), nonce) == 1 &&
              EVP_DecryptUpdate(ctx.c, nullptr, &len, reinterpret_cast<const uint8_t*>(kAad.data()), static_cast<int>(kAad.size())) == 1;
    if (ok && n) ok = EVP_DecryptUpdate(ctx.c, reinterpret_cast<uint8_t*>(out.data()), &len, body, static_cast<int>(n)) == 1;
    if (ok) ok = EVP_CIPHER_CTX_ctrl(ctx.c, EVP_CTRL_GCM_SET_TAG, static_cast<int>(kTagBytes), tag) == 1;
    uint8_t tail[16];
    if (ok) ok = EVP_DecryptFinal_ex(ctx.c, tail, &len) == 1;
    if (!ok) {
        OPENSSL_cleanse(out.data(), out.size());
        return std::nullopt;
    }
    return out;
}

} // namespace st::app::protect
