// macOS secrets at rest: Apple Keychain master key (Security.framework) + CommonCrypto AES-256-CTR + HMAC-SHA256.
#include "core/Secret.h"

#include "core/Log.h"
#include "core/Paths.h"
#include "core/SafeFile.h"

#import <Foundation/Foundation.h>
#import <Security/Security.h>
#include <CommonCrypto/CommonCrypto.h>
#include <CommonCrypto/CommonHMAC.h>
#include <CommonCrypto/CommonRandom.h>
#include <IOKit/IOKitLib.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mutex>

namespace st::secret {

namespace {

constexpr char kTag[] = "secret";
constexpr char kMagic[] = "STM1";
constexpr size_t kMagicLen = 4, kIvLen = 16, kMacLen = 32, kKeyLen = 32;
enum Kind : uint8_t { Keychain = 1, Derived = 2 };
using Key = std::array<uint8_t, kKeyLen>;

std::atomic<bool> g_derivedOnly{false};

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

std::string profileId() { return paths::appData().string(); }

std::string hardwareUuid() {
    io_registry_entry_t ioRegistryRoot = IORegistryEntryFromPath(kIOMainPortDefault, "IOService:/");
    if (!ioRegistryRoot) return {};
    CFStringRef uuidCf = static_cast<CFStringRef>(
        IORegistryEntryCreateCFProperty(ioRegistryRoot, CFSTR(kIOPlatformUUIDKey), kCFAllocatorDefault, 0));
    IOObjectRelease(ioRegistryRoot);
    if (!uuidCf) return {};
    char buf[128]{};
    const bool ok = CFStringGetCString(uuidCf, buf, sizeof buf, kCFStringEncodingUTF8);
    CFRelease(uuidCf);
    return ok ? std::string(buf) : std::string{};
}

std::optional<Key> keychainKey(bool create) {
    static std::mutex m;
    static std::optional<Key> cached;
    static bool unavailable = false;
    std::lock_guard lock(m);
    if (cached) return cached;
    if (unavailable) return std::nullopt;

    @autoreleasepool {
        NSString* service = @"io.github.shadesofdeath.ShadeTube.MasterKey";
        NSString* account = [NSString stringWithUTF8String:profileId().c_str()] ?: @"default";

        NSDictionary* query = @{
            (__bridge id)kSecClass : (__bridge id)kSecClassGenericPassword,
            (__bridge id)kSecAttrService : service,
            (__bridge id)kSecAttrAccount : account,
            (__bridge id)kSecReturnData : @YES,
            (__bridge id)kSecMatchLimit : (__bridge id)kSecMatchLimitOne,
        };
        CFTypeRef result = nullptr;
        OSStatus status = SecItemCopyMatching((__bridge CFDictionaryRef)query, &result);
        if (status == errSecSuccess && result && CFGetTypeID(result) == CFDataGetTypeID()) {
            NSData* data = CFBridgingRelease(result);
            if (data.length == kKeyLen) {
                Key key{};
                std::memcpy(key.data(), data.bytes, kKeyLen);
                return cached = key;
            }
            ST_LOG_WARN(kTag, "Keychain master key has unexpected length ({})", static_cast<size_t>(data.length));
        } else if (result) {
            CFRelease(result);
        }

        if (status != errSecItemNotFound && status != errSecSuccess) {
            ST_LOG_WARN(kTag, "Keychain lookup failed (OSStatus {}), falling back to derived key", static_cast<int>(status));
            unavailable = true;
            return std::nullopt;
        }
        if (!create) return std::nullopt;

        Key key{};
        if (CCRandomGenerateBytes(key.data(), key.size()) != kCCSuccess) return std::nullopt;
        NSData* keyData = [NSData dataWithBytes:key.data() length:key.size()];
        NSDictionary* addQuery = @{
            (__bridge id)kSecClass : (__bridge id)kSecClassGenericPassword,
            (__bridge id)kSecAttrService : service,
            (__bridge id)kSecAttrAccount : account,
            (__bridge id)kSecAttrLabel : @"ShadeTube secrets key",
            (__bridge id)kSecValueData : keyData,
            (__bridge id)kSecAttrAccessible : (__bridge id)kSecAttrAccessibleAfterFirstUnlock,
        };
        status = SecItemAdd((__bridge CFDictionaryRef)addQuery, nullptr);
        if (status != errSecSuccess) {
            ST_LOG_WARN(kTag, "Keychain store failed (OSStatus {}), falling back to derived key", static_cast<int>(status));
            unavailable = true;
            return std::nullopt;
        }
        ST_LOG_INFO(kTag, "Created secrets master key in Apple Keychain");
        return cached = key;
    }
}

void hkdfSha256(const uint8_t* salt, size_t saltLen, const uint8_t* ikm, size_t ikmLen,
                const char* info, size_t infoLen, uint8_t* out, size_t outLen) {
    uint8_t prk[CC_SHA256_DIGEST_LENGTH]{};
    CCHmac(kCCHmacAlgSHA256, salt, saltLen, ikm, ikmLen, prk);

    uint8_t t[CC_SHA256_DIGEST_LENGTH]{};
    size_t tLen = 0;
    size_t written = 0;
    uint8_t counter = 1;
    while (written < outLen) {
        CCHmacContext ctx;
        CCHmacInit(&ctx, kCCHmacAlgSHA256, prk, sizeof prk);
        if (tLen > 0) CCHmacUpdate(&ctx, t, tLen);
        if (infoLen > 0) CCHmacUpdate(&ctx, info, infoLen);
        CCHmacUpdate(&ctx, &counter, 1);
        CCHmacFinal(&ctx, t);
        tLen = sizeof t;
        const size_t take = std::min(outLen - written, sizeof t);
        std::memcpy(out + written, t, take);
        written += take;
        ++counter;
    }
}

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
        if (CCRandomGenerateBytes(salt.data(), salt.size()) != kCCSuccess) return std::nullopt;
        if (!safefile::write(saltFile, salt)) return std::nullopt;
    }

    std::string ikm = hardwareUuid();
    ikm += ":" + std::to_string(::getuid());
    static constexpr char kInfo[] = "ShadeTube secrets v1";
    Key key{};
    hkdfSha256(reinterpret_cast<const uint8_t*>(salt.data()), salt.size(),
               reinterpret_cast<const uint8_t*>(ikm.data()), ikm.size(),
               kInfo, sizeof(kInfo) - 1, key.data(), key.size());
    return cached = key;
}

void splitKeys(const Key& master, Key& encKey, Key& macKey) {
    static constexpr char kEncInfo[] = "enc";
    static constexpr char kMacInfo[] = "mac";
    hkdfSha256(nullptr, 0, master.data(), master.size(), kEncInfo, sizeof(kEncInfo) - 1, encKey.data(), encKey.size());
    hkdfSha256(nullptr, 0, master.data(), master.size(), kMacInfo, sizeof(kMacInfo) - 1, macKey.data(), macKey.size());
}

bool aesCtr(const Key& encKey, const uint8_t iv[kIvLen], const void* in, void* out, size_t len) {
    CCCryptorRef ref = nullptr;
    CCCryptorStatus st = CCCryptorCreateWithMode(kCCEncrypt, kCCModeCTR, kCCAlgorithmAES, ccNoPadding, iv,
                                                 encKey.data(), encKey.size(), nullptr, 0, 0,
                                                 kCCModeOptionCTR_BE, &ref);
    if (st != kCCSuccess || !ref) return false;
    size_t moved = 0;
    st = CCCryptorUpdate(ref, in, len, out, len, &moved);
    CCCryptorRelease(ref);
    return st == kCCSuccess && moved == len;
}

std::optional<std::string> seal(const Key& master, Kind kind, std::string_view plain) {
    std::string out(kMagic, kMagicLen);
    out += static_cast<char>(kind);
    uint8_t iv[kIvLen]{};
    if (CCRandomGenerateBytes(iv, sizeof iv) != kCCSuccess) return std::nullopt;
    out.append(reinterpret_cast<const char*>(iv), kIvLen);

    Key encKey{}, macKey{};
    splitKeys(master, encKey, macKey);

    std::string cipher(plain.size(), '\0');
    if (!plain.empty() && !aesCtr(encKey, iv, plain.data(), cipher.data(), plain.size())) return std::nullopt;
    out.append(cipher);

    uint8_t mac[kMacLen]{};
    CCHmac(kCCHmacAlgSHA256, macKey.data(), macKey.size(), out.data(), out.size(), mac);
    out.append(reinterpret_cast<const char*>(mac), kMacLen);
    return out;
}

std::optional<std::string> unseal(const Key& master, std::string_view blob) {
    if (blob.size() < kMagicLen + 1 + kIvLen + kMacLen) return std::nullopt;
    const size_t bodyLen = blob.size() - kMacLen;
    Key encKey{}, macKey{};
    splitKeys(master, encKey, macKey);

    uint8_t expected[kMacLen]{};
    CCHmac(kCCHmacAlgSHA256, macKey.data(), macKey.size(), blob.data(), bodyLen, expected);
    const auto* got = reinterpret_cast<const uint8_t*>(blob.data() + bodyLen);
    uint8_t diff = 0;
    for (size_t i = 0; i < kMacLen; ++i) diff |= static_cast<uint8_t>(expected[i] ^ got[i]);
    if (diff != 0) return std::nullopt;

    const auto* iv = reinterpret_cast<const uint8_t*>(blob.data() + kMagicLen + 1);
    const size_t cipherLen = bodyLen - (kMagicLen + 1 + kIvLen);
    std::string plain(cipherLen, '\0');
    if (cipherLen > 0 && !aesCtr(encKey, iv, blob.data() + kMagicLen + 1 + kIvLen, plain.data(), cipherLen))
        return std::nullopt;
    return plain;
}

} // namespace

void useDerivedKeyOnly(bool on) { g_derivedOnly = on; }

std::optional<std::string> protect(std::string_view plain, std::wstring_view /*description*/) {
    if (plain.empty()) return std::nullopt;
    if (!derivedOnly()) {
        if (const auto key = keychainKey(true)) return seal(*key, Kind::Keychain, plain);
    }
    if (const auto key = derivedKey()) return seal(*key, Kind::Derived, plain);
    return std::nullopt;
}

std::optional<std::string> unprotect(std::string_view blob) {
    if (blob.size() < kMagicLen + 1 + kIvLen + kMacLen) return std::nullopt;
    if (blob.compare(0, kMagicLen, kMagic) != 0) return std::nullopt;
    const auto kind = static_cast<uint8_t>(blob[kMagicLen]);
    if (kind == Kind::Keychain && !derivedOnly()) {
        if (const auto key = keychainKey(false)) return unseal(*key, blob);
    } else if (kind == Kind::Derived) {
        if (const auto key = derivedKey()) return unseal(*key, blob);
    }
    return std::nullopt;
}

} // namespace st::secret
