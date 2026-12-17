#include "app/JamCrypto.h"

#include "core/Secret.h"

#include <CommonCrypto/CommonCryptor.h>
#include <CommonCrypto/CommonDigest.h>
#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <stdexcept>
#include <strings.h>

namespace st::app::jam {

namespace {

void encodeU64Be(uint64_t v, uint8_t* out) {
    for (int i = 7; i >= 0; --i) {
        out[i] = static_cast<uint8_t>(v & 0xFF);
        v >>= 8;
    }
}

void inc32(uint8_t block[16]) {
    for (int i = 15; i >= 12; --i) {
        if (++block[i] != 0) break;
    }
}

bool aes256EcbBlock(const uint8_t key[32], const uint8_t in[16], uint8_t out[16]) {
    size_t moved = 0;
    return CCCrypt(kCCEncrypt, kCCAlgorithmAES, kCCOptionECBMode,
                   key, 32, nullptr, in, 16, out, 16, &moved) == kCCSuccess && moved == 16;
}

// GF(2^128) multiplication X * Y per NIST SP 800-38D Algorithm 1.
void gf128Mul(const uint8_t X[16], const uint8_t Y[16], uint8_t Z[16]) {
    uint8_t V[16];
    std::memcpy(V, Y, 16);
    std::memset(Z, 0, 16);
    for (int i = 0; i < 16; ++i) {
        for (int bit = 7; bit >= 0; --bit) {
            if ((X[i] >> bit) & 1) {
                for (int k = 0; k < 16; ++k) Z[k] ^= V[k];
            }
            const bool lsb = (V[15] & 1) != 0;
            for (int k = 15; k > 0; --k) {
                V[k] = static_cast<uint8_t>((V[k] >> 1) | ((V[k - 1] & 1) << 7));
            }
            V[0] >>= 1;
            if (lsb) V[0] ^= 0xE1;
        }
    }
}

void ghashUpdate(const uint8_t H[16], uint8_t state[16], const uint8_t* data, size_t len) {
    size_t off = 0;
    while (off < len) {
        uint8_t block[16] = {};
        const size_t chunk = std::min<size_t>(16, len - off);
        std::memcpy(block, data + off, chunk);
        for (int i = 0; i < 16; ++i) state[i] ^= block[i];
        uint8_t next[16];
        gf128Mul(state, H, next);
        std::memcpy(state, next, 16);
        off += chunk;
    }
}

void computeGhash(const uint8_t H[16],
                  std::span<const uint8_t> aad,
                  std::span<const uint8_t> cipher,
                  uint8_t out[16]) {
    std::memset(out, 0, 16);
    ghashUpdate(H, out, aad.data(), aad.size());
    ghashUpdate(H, out, cipher.data(), cipher.size());
    uint8_t lenBlock[16];
    encodeU64Be(static_cast<uint64_t>(aad.size()) * 8ULL, lenBlock);
    encodeU64Be(static_cast<uint64_t>(cipher.size()) * 8ULL, lenBlock + 8);
    ghashUpdate(H, out, lenBlock, 16);
}

void gctrXor(const uint8_t key[32], uint8_t icb[16], const uint8_t* in, uint8_t* out, size_t len) {
    uint8_t cb[16];
    std::memcpy(cb, icb, 16);
    size_t off = 0;
    while (off < len) {
        uint8_t ks[16];
        if (!aes256EcbBlock(key, cb, ks)) throw std::runtime_error("AES block encrypt failed");
        const size_t chunk = std::min<size_t>(16, len - off);
        for (size_t i = 0; i < chunk; ++i) out[off + i] = in[off + i] ^ ks[i];
        inc32(cb);
        off += chunk;
    }
}

bool constantTimeEquals(const uint8_t* a, const uint8_t* b, size_t n) {
    uint8_t diff = 0;
    for (size_t i = 0; i < n; ++i) diff |= (a[i] ^ b[i]);
    return diff == 0;
}

} // namespace

Bytes randomBytes(size_t n) {
    Bytes out(n);
    if (n && SecRandomCopyBytes(kSecRandomDefault, n, out.data()) != errSecSuccess) {
        throw std::runtime_error("SecRandomCopyBytes failed");
    }
    return out;
}

std::array<uint8_t, 32> sha256(std::span<const uint8_t> data) {
    std::array<uint8_t, 32> out{};
    CC_SHA256(data.data(), static_cast<CC_LONG>(data.size()), out.data());
    return out;
}

Bytes seal(std::span<const uint8_t> key, std::span<const uint8_t> plaintext, std::span<const uint8_t> aad) {
    if (key.size() != kKeyBytes) throw std::invalid_argument("AES-256-GCM key must be 32 bytes");
    const Bytes nonce = randomBytes(kNonceBytes);

    uint8_t zero[16] = {};
    uint8_t H[16] = {};
    if (!aes256EcbBlock(key.data(), zero, H)) throw std::runtime_error("AES init failed");

    uint8_t j0[16] = {};
    std::memcpy(j0, nonce.data(), kNonceBytes);
    j0[15] = 1;

    uint8_t icb[16];
    std::memcpy(icb, j0, 16);
    inc32(icb);

    Bytes out;
    out.resize(kNonceBytes + plaintext.size() + kTagBytes);
    std::memcpy(out.data(), nonce.data(), kNonceBytes);
    gctrXor(key.data(), icb, plaintext.data(), out.data() + kNonceBytes, plaintext.size());

    uint8_t s[16] = {};
    computeGhash(H, aad, std::span<const uint8_t>(out.data() + kNonceBytes, plaintext.size()), s);
    uint8_t ek0[16] = {};
    if (!aes256EcbBlock(key.data(), j0, ek0)) throw std::runtime_error("AES tag mask failed");
    for (size_t i = 0; i < kTagBytes; ++i) {
        out[kNonceBytes + plaintext.size() + i] = s[i] ^ ek0[i];
    }
    return out;
}

std::optional<Bytes> open(std::span<const uint8_t> key, std::span<const uint8_t> sealed, std::span<const uint8_t> aad) {
    if (key.size() != kKeyBytes) throw std::invalid_argument("AES-256-GCM key must be 32 bytes");
    if (sealed.size() < kNonceBytes + kTagBytes) return std::nullopt;
    const size_t cipherLen = sealed.size() - kNonceBytes - kTagBytes;
    const uint8_t* nonce = sealed.data();
    const uint8_t* cipher = sealed.data() + kNonceBytes;
    const uint8_t* tag = cipher + cipherLen;

    uint8_t zero[16] = {};
    uint8_t H[16] = {};
    if (!aes256EcbBlock(key.data(), zero, H)) return std::nullopt;

    uint8_t j0[16] = {};
    std::memcpy(j0, nonce, kNonceBytes);
    j0[15] = 1;

    uint8_t s[16] = {};
    computeGhash(H, aad, std::span<const uint8_t>(cipher, cipherLen), s);
    uint8_t ek0[16] = {};
    if (!aes256EcbBlock(key.data(), j0, ek0)) return std::nullopt;
    uint8_t expected[16];
    for (size_t i = 0; i < kTagBytes; ++i) expected[i] = s[i] ^ ek0[i];
    if (!constantTimeEquals(expected, tag, kTagBytes)) return std::nullopt;

    uint8_t icb[16];
    std::memcpy(icb, j0, 16);
    inc32(icb);
    Bytes plain(cipherLen);
    gctrXor(key.data(), icb, cipher, plain.data(), cipherLen);
    return plain;
}

std::optional<Bytes> protect(std::span<const uint8_t> plain, const wchar_t* description) {
    if (plain.empty()) return std::nullopt;
    const std::string_view sv(reinterpret_cast<const char*>(plain.data()), plain.size());
    const auto sealed = secret::protect(sv, description ? description : L"ShadeTube");
    if (!sealed) return std::nullopt;
    return Bytes(sealed->begin(), sealed->end());
}

std::optional<Bytes> unprotect(std::span<const uint8_t> sealed) {
    if (sealed.empty()) return std::nullopt;
    const std::string_view sv(reinterpret_cast<const char*>(sealed.data()), sealed.size());
    auto plain = secret::unprotect(sv);
    if (!plain) return std::nullopt;
    Bytes out(plain->begin(), plain->end());
    explicit_bzero(plain->data(), plain->size());
    return out;
}

EcdhKey EcdhKey::generate() {
    const void* keys[] = {kSecAttrKeyType, kSecAttrKeySizeInBits};
    const int bits = 256;
    CFNumberRef bitsRef = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &bits);
    const void* vals[] = {kSecAttrKeyTypeECSECPrimeRandom, bitsRef};
    CFDictionaryRef attrs = CFDictionaryCreate(kCFAllocatorDefault, keys, vals, 2,
                                               &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFRelease(bitsRef);
    CFErrorRef err = nullptr;
    SecKeyRef priv = SecKeyCreateRandomKey(attrs, &err);
    CFRelease(attrs);
    if (err) CFRelease(err);
    if (!priv) throw std::runtime_error("SecKeyCreateRandomKey P-256 failed");
    EcdhKey k;
    k.key_ = priv;
    return k;
}

EcdhKey::EcdhKey(EcdhKey&& o) noexcept : key_(o.key_) { o.key_ = nullptr; }

EcdhKey& EcdhKey::operator=(EcdhKey&& o) noexcept {
    if (this != &o) {
        if (key_) CFRelease(static_cast<SecKeyRef>(key_));
        key_ = o.key_;
        o.key_ = nullptr;
    }
    return *this;
}

EcdhKey::~EcdhKey() {
    if (key_) CFRelease(static_cast<SecKeyRef>(key_));
}

Bytes EcdhKey::publicKey() const {
    if (!key_) return {};
    SecKeyRef pub = SecKeyCopyPublicKey(static_cast<SecKeyRef>(key_));
    if (!pub) return {};
    CFErrorRef err = nullptr;
    CFDataRef raw = SecKeyCopyExternalRepresentation(pub, &err);
    CFRelease(pub);
    if (err) CFRelease(err);
    if (!raw) return {};
    const size_t n = static_cast<size_t>(CFDataGetLength(raw));
    const uint8_t* p = CFDataGetBytePtr(raw);
    Bytes out;
    // Uncompressed P-256 X9.63 public point: 0x04 || X(32) || Y(32)
    if (n == 65 && p[0] == 0x04) {
        out.assign(p + 1, p + 65);
    }
    CFRelease(raw);
    return out;
}

std::optional<Bytes> EcdhKey::derive(std::span<const uint8_t> peerPublic, std::string_view label) const {
    if (!key_ || peerPublic.size() != 64) return std::nullopt;
    uint8_t x963[65];
    x963[0] = 0x04;
    std::memcpy(x963 + 1, peerPublic.data(), 64);

    CFDataRef peerData = CFDataCreate(kCFAllocatorDefault, x963, sizeof x963);
    const void* keys[] = {kSecAttrKeyType, kSecAttrKeyClass, kSecAttrKeySizeInBits};
    const int bits = 256;
    CFNumberRef bitsRef = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &bits);
    const void* vals[] = {kSecAttrKeyTypeECSECPrimeRandom, kSecAttrKeyClassPublic, bitsRef};
    CFDictionaryRef attrs = CFDictionaryCreate(kCFAllocatorDefault, keys, vals, 3,
                                               &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFRelease(bitsRef);
    CFErrorRef err = nullptr;
    SecKeyRef peerKey = SecKeyCreateWithData(peerData, attrs, &err);
    CFRelease(attrs);
    CFRelease(peerData);
    if (err) {
        CFRelease(err);
        err = nullptr;
    }
    if (!peerKey) return std::nullopt;

    const void* exKeys[] = {kSecKeyKeyExchangeParameterRequestedSize};
    const int reqSize = 32;
    CFNumberRef reqRef = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &reqSize);
    const void* exVals[] = {reqRef};
    CFDictionaryRef exParams = CFDictionaryCreate(kCFAllocatorDefault, exKeys, exVals, 1,
                                                  &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFRelease(reqRef);

    CFDataRef secretRef = SecKeyCopyKeyExchangeResult(static_cast<SecKeyRef>(key_),
                                                      kSecKeyAlgorithmECDHKeyExchangeStandard,
                                                      peerKey, exParams, &err);
    CFRelease(exParams);
    CFRelease(peerKey);
    if (err) {
        CFRelease(err);
    }
    if (!secretRef) return std::nullopt;
    if (CFDataGetLength(secretRef) != 32) {
        CFRelease(secretRef);
        return std::nullopt;
    }

    Bytes z(32 + label.size());
    std::memcpy(z.data(), CFDataGetBytePtr(secretRef), 32);
    if (!label.empty()) std::memcpy(z.data() + 32, label.data(), label.size());
    CFRelease(secretRef);

    const auto digest = sha256(z);
    explicit_bzero(z.data(), z.size());
    return Bytes(digest.begin(), digest.end());
}

} // namespace st::app::jam
