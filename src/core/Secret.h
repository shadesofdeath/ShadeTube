#pragma once
// Secrets at rest (the Spotify sp_dc cookies, the proxy password, scrobbler / listen-together keys...): bytes only this
// user can turn back into the secret.
//
// Windows: DPAPI (CryptProtectData, user scope, no UI) - the blob is DPAPI's, exactly as the app always wrote it.
//
// Linux: AES-256-GCM with a per-user master key. The key lives in the Secret Service (libsecret: GNOME Keyring,
// KWallet; inside Flatpak the secret portal), unlocked with the user's login like DPAPI's key, so a copy of the profile
// folder or of the disk is useless without the user's password. When no Secret Service answers (a bare window manager,
// a headless session), the key is derived instead (HKDF-SHA256) from /etc/machine-id, the user id and a random 32-byte
// salt kept 0600 in the profile ("secret.salt"): that only keeps the files from working on another machine or for
// another user; anything running as the user (or anyone reading both the salt and machine-id) can decrypt them. Which
// key sealed a blob is in its header; a blob sealed with the derived key is read back with it even after a Secret
// Service appears (and is re-sealed with the keyring key the next time the app writes it).
//   blob = "STS1" | kind (1 keyring, 2 derived) | 12-byte nonce | ciphertext | 16-byte tag   (AAD = "STS1" + kind)
//
// Any thread (the first call may block briefly on the Secret Service or on the keyring's unlock prompt).
#include <optional>
#include <string>
#include <string_view>

namespace st::secret {

// `description` is DPAPI's data description on Windows (shown by tools that inspect DPAPI blobs); unused on Linux.
// An empty `plain` is refused (nullopt) on both: DPAPI takes no empty data.
std::optional<std::string> protect(std::string_view plain, std::wstring_view description);
std::optional<std::string> unprotect(std::string_view blob);

// Linux, tests: never touch the user's keyring (the derived key only). SHADETUBE_SECRET_BACKEND=file does the same, and
// so does a sandbox profile (SHADETUBE_DATA_DIR) unless SHADETUBE_SECRET_BACKEND=keyring.
void useDerivedKeyOnly(bool on);

} // namespace st::secret
