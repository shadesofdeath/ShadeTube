#pragma once
// Linux: what DPAPI (CryptProtectData for the current Windows user) does for the app's small secrets at rest: the
// phone remote's device tokens (app/RemoteAuth), listen together's saved room and the blends' keys (app/JamCrypto).
//
// AES-256-GCM under a per-user data key: "STP1" || nonce (12) || ciphertext || tag (16). The key is 32 random bytes
// kept in the desktop's Secret Service (GNOME Keyring / KWallet through libsecret; schema
// io.github.shadesofdeath.ShadeTube.DataKey), unlocked with the user's session like DPAPI's. A sandbox profile
// (SHADETUBE_DATA_DIR) keeps its own key in <data>/data-key (0600) instead: tests and dev runs never touch the user's
// keyring. Without a Secret Service nothing is sealed (nullopt), as when DPAPI refuses; callers already handle that.
//
// Standalone: OpenSSL libcrypto + libsecret. Any thread.
#include <optional>
#include <string>
#include <string_view>

namespace st::app::protect {

std::optional<std::string> seal(std::string_view plain);
// nullopt for anything that is not ours, was changed, or when the key is not available.
std::optional<std::string> open(std::string_view sealed);

} // namespace st::app::protect
