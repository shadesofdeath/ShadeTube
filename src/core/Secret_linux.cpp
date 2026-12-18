// Linux secrets at rest: AES-256-GCM, the master key in the Secret Service (libsecret) or derived (see Secret.h).
#include "core/Secret.h"

#include "core/Log.h"
#include "core/Paths.h"
#include "core/SafeFile.h"

#include <libsecret/secret.h>
#include <openssl/core_names.h>
#include <openssl/evp.h>
#include <openssl/kdf.h>
#include <openssl/rand.h>

#include <unistd.h>

#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>

namespace st::secret {

namespace {

constexpr char kTag[] = "secret";
constexpr char kMagic[] = "STS1";
constexpr size_t kMagicLen = 4, kNonce = 12, kTagLen = 16, kKey = 32;
enum Kind : uint8_t { Keyring = 1, Derived = 2 };
using Key = std::array<unsigned char, kKey>;

std::atomic<bool> g_derivedOnly{false};

// The derived key only: tests, SHADETUBE_SECRET_BACKEND=file, and sandbox profiles (SHADETUBE_DATA_DIR: dev runs and
// test programs never touch the user's keyring) unless SHADETUBE_SECRET_BACKEND=keyring asks for it.
bool derivedOnly() {
    if (g_derivedOnly) return true;
    static const bool env = [] {
        const char* backend = std::getenv("SHADETUBE_SECRET_BACKEND");
        const std::string_view b = backend ? backend : "";
        if (b == "file") return true;
        if (b == "keyring") return false;
        const char* dir = std::getenv("SHADETUBE_DATA_DIR");
        return dir && *dir;
    }();
    return env;
}

const SecretSchema* schema() {
    static const SecretSchema s = [] {
        SecretSchema v{};   // the rest (the attribute list's terminator, the reserved fields) zero
        v.name = "io.github.shadesofdeath.ShadeTube.MasterKey";   // the application id's namespace
        v.flags = SECRET_SCHEMA_NONE;
        v.attributes[0] = {"profile", SECRET_SCHEMA_ATTRIBUTE_STRING};
        return v;
    }();
    return &s;
}

std::string hex(const unsigned char* p, size_t n) {
    static constexpr char d[] = "0123456789abcdef";
    std::string out;
    for (size_t i = 0; i < n; ++i) (out += d[p[i] >> 4]) += d[p[i] & 15];
    return out;
}

bool unhex(std::string_view s, Key& out) {
    if (s.size() != kKey * 2) return false;
    auto v = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; };
    for (size_t i = 0; i < kKey; ++i) {
        const int hi = v(s[2 * i]), lo = v(s[2 * i + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = static_cast<unsigned char>(hi << 4 | lo);
    }
    return true;
}

// The keyring entry is per profile folder (SHADETUBE_DATA_DIR profiles get their own key).
std::string profileId() { return paths::appData().string(); }

// The keyring's key: looked up, or made and stored on first use. nullopt when no Secret Service answers.
std::optional<Key> keyringKey(bool create) {
    static std::mutex m;
    static std::optional<Key> cached;
    static bool unavailable = false;
    std::lock_guard lock(m);
    if (cached) return cached;
    if (unavailable) return std::nullopt;
    const std::string profile = profileId();
    GError* error = nullptr;
    gchar* stored = secret_password_lookup_sync(schema(), nullptr, &error, "profile", profile.c_str(), nullptr);
    if (error) {
        ST_LOG_WARN(kTag, "no Secret Service ({}): secrets use the derived key", error->message);
        g_error_free(error);
        unavailable = true;
        return std::nullopt;
    }
    Key key{};
    if (stored) {
        const bool ok = unhex(stored, key);
        secret_password_free(stored);
        if (ok) return cached = key;
        ST_LOG_WARN(kTag, "the keyring's ShadeTube key is malformed");
        return std::nullopt;
    }
    if (!create) return std::nullopt;
    if (RAND_bytes(key.data(), static_cast<int>(key.size())) != 1) return std::nullopt;
    const std::string value = hex(key.data(), key.size());
    const gboolean ok = secret_password_store_sync(schema(), SECRET_COLLECTION_DEFAULT, "ShadeTube secrets key", value.c_str(),
                                                   nullptr, &error, "profile", profile.c_str(), nullptr);
    if (!ok || error) {
        ST_LOG_WARN(kTag, "could not store a key in the keyring ({}): secrets use the derived key",
                    error ? error->message : "unknown error");
        if (error) g_error_free(error);
        unavailable = true;
        return std::nullopt;
    }
    ST_LOG_INFO(kTag, "created the secrets key in the keyring");
    return cached = key;
}

// HKDF-SHA256(machine-id | uid, salt = the profile's random salt file).
std::optional<Key> derivedKey() {
    static std::mutex m;
    static std::optional<Key> cached;
    std::lock_guard lock(m);
    if (cached) return cached;
    const auto saltFile = paths::appData() / "secret.salt";
    std::string salt;
    if (auto r = safefile::read(saltFile, [](const std::string& s) { return s.size() == 32; }); r.data) {
        salt = *r.data;
    } else {
        salt.resize(32);
        if (RAND_bytes(reinterpret_cast<unsigned char*>(salt.data()), 32) != 1) return std::nullopt;
        if (!safefile::write(saltFile, salt)) return std::nullopt;   // 0600 (SafeFile)
    }
    std::string ikm;
    for (const char* f : {"/etc/machine-id", "/var/lib/dbus/machine-id"}) {
        std::ifstream in(f);
        if (std::getline(in, ikm) && !ikm.empty()) break;
    }
    ikm += ":" + std::to_string(::getuid());
    Key key{};
    EVP_KDF* kdf = EVP_KDF_fetch(nullptr, "HKDF", nullptr);
    EVP_KDF_CTX* ctx = kdf ? EVP_KDF_CTX_new(kdf) : nullptr;
    bool ok = false;
    if (ctx) {
        char digest[] = "SHA256";
        char info[] = "ShadeTube secrets v1";
        OSSL_PARAM params[] = {
            OSSL_PARAM_construct_utf8_string(OSSL_KDF_PARAM_DIGEST, digest, 0),
            OSSL_PARAM_construct_octet_string(OSSL_KDF_PARAM_KEY, ikm.data(), ikm.size()),
            OSSL_PARAM_construct_octet_string(OSSL_KDF_PARAM_SALT, salt.data(), salt.size()),
            OSSL_PARAM_construct_octet_string(OSSL_KDF_PARAM_INFO, info, std::strlen(info)),
            OSSL_PARAM_construct_end()};
        ok = EVP_KDF_derive(ctx, key.data(), key.size(), params) == 1;
    }
    EVP_KDF_CTX_free(ctx);
    EVP_KDF_free(kdf);
    if (!ok) return std::nullopt;
    return cached = key;
}

std::optional<std::string> seal(const Key& key, Kind kind, std::string_view plain) {
    std::string out(kMagic, kMagicLen);
    out += static_cast<char>(kind);
    unsigned char nonce[kNonce];
    if (RAND_bytes(nonce, kNonce) != 1) return std::nullopt;
    out.append(reinterpret_cast<const char*>(nonce), kNonce);
    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (!ctx) return std::nullopt;
    std::string cipher(plain.size() + 16, '\0');
    int len = 0, total = 0;
    bool ok = EVP_EncryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, key.data(), nonce) == 1 &&
              EVP_EncryptUpdate(ctx, nullptr, &len, reinterpret_cast<const unsigned char*>(out.data()), static_cast<int>(kMagicLen + 1)) == 1 &&
              EVP_EncryptUpdate(ctx, reinterpret_cast<unsigned char*>(cipher.data()), &len,
                                reinterpret_cast<const unsigned char*>(plain.data()), static_cast<int>(plain.size())) == 1;
    total = len;
    ok = ok && EVP_EncryptFinal_ex(ctx, reinterpret_cast<unsigned char*>(cipher.data()) + total, &len) == 1;
    total += len;
    unsigned char tag[kTagLen];
    ok = ok && EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, kTagLen, tag) == 1;
    EVP_CIPHER_CTX_free(ctx);
    if (!ok) return std::nullopt;
    out.append(cipher.data(), static_cast<size_t>(total));
    out.append(reinterpret_cast<const char*>(tag), kTagLen);
    return out;
}

std::optional<std::string> unseal(const Key& key, std::string_view blob) {
    const auto* p = reinterpret_cast<const unsigned char*>(blob.data());
    const unsigned char* nonce = p + kMagicLen + 1;
    const unsigned char* data = nonce + kNonce;
    const size_t n = blob.size() - kMagicLen - 1 - kNonce - kTagLen;
    EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
    if (!ctx) return std::nullopt;
    std::string plain(n + 16, '\0');
    int len = 0, total = 0;
    bool ok = EVP_DecryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, key.data(), nonce) == 1 &&
              EVP_DecryptUpdate(ctx, nullptr, &len, p, static_cast<int>(kMagicLen + 1)) == 1 &&
              EVP_DecryptUpdate(ctx, reinterpret_cast<unsigned char*>(plain.data()), &len, data, static_cast<int>(n)) == 1;
    total = len;
    ok = ok && EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, kTagLen, const_cast<unsigned char*>(data + n)) == 1;
    ok = ok && EVP_DecryptFinal_ex(ctx, reinterpret_cast<unsigned char*>(plain.data()) + total, &len) == 1;
    total += len;
    EVP_CIPHER_CTX_free(ctx);
    if (!ok) return std::nullopt;
    plain.resize(static_cast<size_t>(total));
    return plain;
}

} // namespace

void useDerivedKeyOnly(bool on) { g_derivedOnly = on; }

std::optional<std::string> protect(std::string_view plain, std::wstring_view) {
    if (plain.empty()) return std::nullopt;   // as DPAPI (Secret.h)
    if (!derivedOnly())
        if (const auto key = keyringKey(true)) return seal(*key, Keyring, plain);
    if (const auto key = derivedKey()) return seal(*key, Derived, plain);
    ST_LOG_WARN(kTag, "no key: the secret is not saved");
    return std::nullopt;
}

std::optional<std::string> unprotect(std::string_view blob) {
    if (blob.size() < kMagicLen + 1 + kNonce + kTagLen || blob.substr(0, kMagicLen) != std::string_view(kMagic, kMagicLen)) {
        ST_LOG_WARN(kTag, "not a ShadeTube secret ({} bytes)", blob.size());
        return std::nullopt;
    }
    const auto kind = static_cast<uint8_t>(blob[kMagicLen]);
    std::optional<Key> key;
    if (kind == Keyring && !derivedOnly()) key = keyringKey(false);
    else if (kind == Derived) key = derivedKey();
    if (!key) {
        ST_LOG_WARN(kTag, "the key of this secret is not available");
        return std::nullopt;
    }
    auto plain = unseal(*key, blob);
    if (!plain) ST_LOG_WARN(kTag, "a secret did not decrypt (another user's, or damaged)");
    return plain;
}

} // namespace st::secret
