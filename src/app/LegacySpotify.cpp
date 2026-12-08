#include "app/LegacySpotify.h"

#include "core/Log.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cwctype>
#include <fstream>
#include <iterator>
#include <system_error>

namespace st::app::legacy_spotify {

namespace fs = std::filesystem;

namespace {

constexpr const char* kTag = "legacy-spotify";

bool present(const fs::path& p) {
    std::error_code ec;
    return fs::exists(p, ec);
}

std::wstring lower(std::wstring s) {
    for (auto& c : s) c = static_cast<wchar_t>(std::towlower(c));
    return s;
}

// The base name `name` belongs to ("listening.json" for "listening.json.old"), "" when it is none of them.
std::wstring baseOf(const std::wstring& name, const std::vector<std::wstring>& perAccount) {
    const std::wstring n = lower(name);
    for (const auto& p : perAccount) {
        const std::wstring b = lower(p);
        if (n == b || (n.size() > b.size() + 1 && n.compare(0, b.size(), b) == 0 && n[b.size()] == L'.')) return p;
    }
    return {};
}

// The root has this file (or one of its siblings): the account's copy must not replace it.
bool rootHas(const fs::path& root, const std::wstring& base, const std::vector<std::wstring>& perAccount) {
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(root, ec))
        if (e.is_regular_file(ec) && lower(baseOf(e.path().filename().wstring(), perAccount)) == lower(base)) return true;
    return false;
}

std::string activeAccount(const fs::path& index) {
    for (const fs::path& p : {index, fs::path(index.wstring() + L".old")}) {
        std::ifstream in(p, std::ios::binary);
        if (!in) continue;
        const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        const auto j = nlohmann::json::parse(text, nullptr, false);
        if (j.is_object() && j.contains("active") && j["active"].is_string()) return j["active"].get<std::string>();
    }
    return {};
}

bool removeFile(const fs::path& p) {
    std::error_code ec;
    return fs::remove(p, ec) && !ec;
}

void removeTree(const fs::path& p) {
    std::error_code ec;
    if (present(p)) fs::remove_all(p, ec);
    if (ec) ST_LOG_WARN(kTag, "could not remove {}: {}", p.filename().string(), ec.message());
}

} // namespace

Result migrate(const fs::path& root, const std::vector<std::wstring>& perAccount) {
    Result r;
    const fs::path index = root / L"accounts.json";
    const fs::path accountsDir = root / L"accounts";
    const bool single = present(root / L"spotify.dat");   // before several accounts: the sign-in in the root
    const bool listed = present(index) || present(fs::path(index.wstring() + L".old"));
    if (!single && !listed && !present(accountsDir)) return r;

    // The last active account's files come back to the root (where every version from 0.18 on reads them).
    if (const std::string active = activeAccount(index); !active.empty() && active.find_first_of("/\\.") == std::string::npos) {
        const fs::path from = accountsDir / active;
        std::error_code ec;
        std::vector<fs::path> files;
        for (const auto& e : fs::directory_iterator(from, ec))
            if (e.is_regular_file(ec) && !baseOf(e.path().filename().wstring(), perAccount).empty()) files.push_back(e.path());
        std::vector<std::wstring> taken;   // bases the root already had before this ran
        for (const auto& p : perAccount)
            if (rootHas(root, p, perAccount)) taken.push_back(lower(p));
        for (const auto& p : files) {
            const std::wstring base = lower(baseOf(p.filename().wstring(), perAccount));
            if (std::find(taken.begin(), taken.end(), base) != taken.end()) continue;
            std::error_code mv;
            fs::rename(p, root / p.filename(), mv);
            if (mv) ST_LOG_WARN(kTag, "{} stays in the account folder: {}", p.filename().string(), mv.message());
            else ++r.filesMoved;
        }
    }

    // Every stored sign-in and login profile goes.
    if (single && removeFile(root / L"spotify.dat")) ++r.signInsRemoved;
    if (single) removeTree(root / L"webview2");
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(accountsDir, ec)) {
        if (!e.is_directory(ec)) continue;
        if (present(e.path() / L"spotify.dat") && removeFile(e.path() / L"spotify.dat")) ++r.signInsRemoved;
        removeTree(e.path() / L"webview2");
    }
    removeFile(root / L"spotify-hashes.json");
    r.found = single || listed || r.signInsRemoved > 0;
    if (!r.found) return r;   // only the folders of signed-out accounts are left (their files stay)

    // Set aside, so this runs once (and the old account list stays readable for whoever looks).
    for (const wchar_t* ext : {L"", L".old", L".tmp"}) {
        const fs::path p = fs::path(index.wstring() + ext);
        if (!present(p)) continue;
        std::error_code mv;
        const fs::path to = root / (std::wstring(L"accounts") + ext + L".json.spotify");
        fs::remove(to, mv);
        fs::rename(p, to, mv);
        if (mv) removeFile(p);
    }
    ST_LOG_INFO(kTag, "Spotify sign-in removed: {} file(s) back in the profile root, {} stored sign-in(s) deleted",
                r.filesMoved, r.signInsRemoved);
    return r;
}

} // namespace st::app::legacy_spotify
