#pragma once
// The clean-up after Spotify sign-in. Versions before 0.18 signed in to Spotify: accounts.json listed the accounts and
// each had a folder, accounts\<id>\, with its cookie (spotify.dat), its login's WebView2 profile (webview2\) and the
// account's files (listening history, blocklist, new releases...; app/Accounts perAccountFiles). There is no Spotify
// sign-in any more. migrate() brings the last active account's files back to the profile root, deletes every stored
// cookie and login profile (and the cached Spotify query hashes) and sets accounts.json aside as accounts.json.spotify,
// so it runs once. A Spotify library comes over with Spotify's own data export instead (app/SpotifyExport).
//
// Standalone (core + nlohmann::json): the tests drive it with a temp folder.

#include <filesystem>
#include <string>
#include <vector>

namespace st::app::legacy_spotify {

struct Result {
    bool found = false;      // there were Spotify accounts (or an old single sign-in) in this profile
    int filesMoved = 0;      // per-account files brought back to the root
    int signInsRemoved = 0;  // stored sign-ins (spotify.dat) deleted
};

// `root`: the profile folder. `perAccount`: the file names that lived in an account's folder (a name also covers its
// ".old" / ".bak" / ".tmp" siblings). A file the root already has is never overwritten (the account's copy stays).
Result migrate(const std::filesystem::path& root, const std::vector<std::wstring>& perAccount);

} // namespace st::app::legacy_spotify
