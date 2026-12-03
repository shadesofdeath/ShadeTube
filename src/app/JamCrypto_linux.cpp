// Listen together: the primitives on Linux (see JamCrypto.h): OpenSSL libcrypto for the RNG, SHA-256, AES-256-GCM and
// ECDH P-256; core/Secret (the user's key in the Secret Service) for what DPAPI does on Windows. The wire formats are the same as Windows' (a
// Windows host and a Linux guest share a session): nonce || ciphertext || tag, X || Y public keys, SHA-256(Z || label)
// with Z the big-endian x coordinate of the shared point (CNG's BCRYPT_KDF_HASH with KDF_SECRET_APPEND hashes the same
// bytes).
#include "app/JamCrypto.h"

#include "core/Secret.h"

#include <openssl/core_names.h>
#include <openssl/evp.h>
#include <openssl/params.h>
#include <openssl/rand.h>

#include <cstring>
#include <stdexcept>

namespace st::app::jam {

namespace {

struct CipherCtx {
    EVP_CIPHER_CTX* c = EVP_CIPHER_CTX_new();
    ~CipherCtx() { EVP_CIPHER_CTX_free(c); }
};

struct PkeyCtx {
    EVP_PKEY_CTX* c = nullptr;
    ~PkeyCtx() { EVP_PKEY_CTX_free(c); }
};

} // namespace

Bytes randomBytes(size_t n) {
    Bytes out(n);
    if (n > 0 && RAND_bytes(out.data(), static_cast<int>(n)) != 1) throw std::runtime_error("OpenSSL RAND_bytes failed");
    return out;
}

std::array<uint8_t, 32> sha256(std::span<const uint8_t> data) {
    std::array<uint8_t, 32> out{};
    unsigned int n = 0;
    if (EVP_Digest(data.data(), data.size(), out.data(), &n, EVP_sha256(), nullptr) != 1 || n != out.size())
        throw std::runtime_error("OpenSSL SHA-256 failed");
    return out;
}

Bytes seal(std::span<const uint8_t> key, std::span<const uint8_t> plaintext, std::span<const uint8_t> aad) {
    if (key.size() != kKeyBytes) throw std::invalid_argument("AES-256 key must be 32 bytes");
    Bytes out = randomBytes(kNonceBytes);
    out.resize(kNonceBytes + plaintext.size() + kTagBytes);
    CipherCtx ctx;
    int len = 0;
    bool ok = ctx.c && EVP_EncryptInit_ex(ctx.c, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) == 1 &&
              EVP_CIPHER_CTX_ctrl(ctx.c, EVP_CTRL_GCM_SET_IVLEN, static_cast<int>(kNonceBytes), nullptr) == 1 &&
              EVP_EncryptInit_ex(ctx.c, nullptr, nullptr, key.data(), out.data()) == 1;
    if (ok && !aad.empty()) ok = EVP_EncryptUpdate(ctx.c, nullptr, &len, aad.data(), static_cast<int>(aad.size())) == 1;
    if (ok && !plaintext.empty())
        ok = EVP_EncryptUpdate(ctx.c, out.data() + kNonceBytes, &len, plaintext.data(), static_cast<int>(plaintext.size())) == 1;
    if (ok) ok = EVP_EncryptFinal_ex(ctx.c, out.data() + kNonceBytes + plaintext.size(), &len) == 1;
    if (ok)
        ok = EVP_CIPHER_CTX_ctrl(ctx.c, EVP_CTRL_GCM_GET_TAG, static_cast<int>(kTagBytes),
                                 out.data() + kNonceBytes + plaintext.size()) == 1;
    if (!ok) throw std::runtime_error("OpenSSL AES-GCM encryption failed");
    return out;
}

std::optional<Bytes> open(std::span<const uint8_t> key, std::span<const uint8_t> sealed, std::span<const uint8_t> aad) {
    if (key.size() != kKeyBytes || sealed.size() < kNonceBytes + kTagBytes) return std::nullopt;
    const size_t n = sealed.size() - kNonceBytes - kTagBytes;
    Bytes out(n);
    CipherCtx ctx;
    int len = 0;
    uint8_t tag[kTagBytes];
    std::memcpy(tag, sealed.data() + kNonceBytes + n, kTagBytes);
    bool ok = ctx.c && EVP_DecryptInit_ex(ctx.c, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) == 1 &&
              EVP_CIPHER_CTX_ctrl(ctx.c, EVP_CTRL_GCM_SET_IVLEN, static_cast<int>(kNonceBytes), nullptr) == 1 &&
              EVP_DecryptInit_ex(ctx.c, nullptr, nullptr, key.data(), sealed.data()) == 1;
    if (ok && !aad.empty()) ok = EVP_DecryptUpdate(ctx.c, nullptr, &len, aad.data(), static_cast<int>(aad.size())) == 1;
    if (ok && n) ok = EVP_DecryptUpdate(ctx.c, out.data(), &len, sealed.data() + kNonceBytes, static_cast<int>(n)) == 1;
    if (ok) ok = EVP_CIPHER_CTX_ctrl(ctx.c, EVP_CTRL_GCM_SET_TAG, static_cast<int>(kTagBytes), tag) == 1;
    uint8_t tail[16];
    if (ok) ok = EVP_DecryptFinal_ex(ctx.c, tail, &len) == 1;   // the tag check
    if (!ok) return std::nullopt;
    return out;
}

std::optional<Bytes> protect(std::span<const uint8_t> plain, const wchar_t* description) {
    auto sealed = st::secret::protect(std::string_view(reinterpret_cast<const char*>(plain.data()), plain.size()),
                                      description ? std::wstring_view(description) : std::wstring_view{});
    if (!sealed) return std::nullopt;
    return Bytes(sealed->begin(), sealed->end());
}

std::optional<Bytes> unprotect(std::span<const uint8_t> sealed) {
    auto plain = st::secret::unprotect(std::string_view(reinterpret_cast<const char*>(sealed.data()), sealed.size()));
    if (!plain) return std::nullopt;
    Bytes out(plain->begin(), plain->end());
    OPENSSL_cleanse(plain->data(), plain->size());
    return out;
}

// ---- ECDH P-256 ---------------------------------------------------------------------------------------------------

EcdhKey EcdhKey::generate() {
    EVP_PKEY* pkey = EVP_PKEY_Q_keygen(nullptr, nullptr, "EC", "P-256");
    if (!pkey) throw std::runtime_error("OpenSSL P-256 key generation failed");
    EcdhKey k;
    k.key_ = pkey;
    return k;
}

EcdhKey::EcdhKey(EcdhKey&& o) noexcept : key_(o.key_) { o.key_ = nullptr; }

EcdhKey& EcdhKey::operator=(EcdhKey&& o) noexcept {
    if (this != &o) {
        if (key_) EVP_PKEY_free(static_cast<EVP_PKEY*>(key_));
        key_ = o.key_;
        o.key_ = nullptr;
    }
    return *this;
}

EcdhKey::~EcdhKey() {
    if (key_) EVP_PKEY_free(static_cast<EVP_PKEY*>(key_));
}

Bytes EcdhKey::publicKey() const {
    if (!key_) return {};
    uint8_t buf[65];
    size_t n = 0;
    if (EVP_PKEY_get_octet_string_param(static_cast<EVP_PKEY*>(key_), OSSL_PKEY_PARAM_PUB_KEY, buf, sizeof buf, &n) != 1 ||
        n != 65 || buf[0] != 0x04)
        throw std::runtime_error("unexpected P-256 public key encoding");
    return Bytes(buf + 1, buf + 65);
}

std::optional<Bytes> EcdhKey::derive(std::span<const uint8_t> peerPublic, std::string_view label) const {
    if (!key_ || peerPublic.size() != 64) return std::nullopt;
    uint8_t point[65];
    point[0] = 0x04;
    std::memcpy(point + 1, peerPublic.data(), 64);
    char group[] = "prime256v1";
    const OSSL_PARAM params[] = {OSSL_PARAM_construct_utf8_string(OSSL_PKEY_PARAM_GROUP_NAME, group, 0),
                                 OSSL_PARAM_construct_octet_string(OSSL_PKEY_PARAM_PUB_KEY, point, sizeof point),
                                 OSSL_PARAM_construct_end()};
    PkeyCtx fromCtx;
    fromCtx.c = EVP_PKEY_CTX_new_from_name(nullptr, "EC", nullptr);
    EVP_PKEY* peer = nullptr;
    if (!fromCtx.c || EVP_PKEY_fromdata_init(fromCtx.c) != 1 ||
        EVP_PKEY_fromdata(fromCtx.c, &peer, EVP_PKEY_PUBLIC_KEY, const_cast<OSSL_PARAM*>(params)) != 1 || !peer)
        return std::nullopt;
    std::optional<Bytes> out;
    {
        // The point must be on the curve (CNG's import checks the same).
        PkeyCtx check;
        check.c = EVP_PKEY_CTX_new_from_pkey(nullptr, peer, nullptr);
        PkeyCtx derive;
        derive.c = EVP_PKEY_CTX_new_from_pkey(nullptr, static_cast<EVP_PKEY*>(key_), nullptr);
        Bytes z(32);
        size_t zn = z.size();
        if (check.c && EVP_PKEY_public_check(check.c) == 1 && derive.c && EVP_PKEY_derive_init(derive.c) == 1 &&
            EVP_PKEY_derive_set_peer(derive.c, peer) == 1 && EVP_PKEY_derive(derive.c, z.data(), &zn) == 1 && zn == 32) {
            z.insert(z.end(), label.begin(), label.end());
            const auto h = sha256(z);
            out = Bytes(h.begin(), h.end());
        }
        OPENSSL_cleanse(z.data(), z.size());
    }
    EVP_PKEY_free(peer);
    return out;
}

} // namespace st::app::jam
