// Snoozed songs (see Snooze.h). The list is small: every change rebuilds the lookup index and rewrites snoozed.json
// (write, flush, atomic replace), so a failed write never replaces a good file; a damaged file is kept as .bad.
#include "app/Snooze.h"

#include "core/Log.h"
#include "core/Paths.h"
#include "core/Utf.h"

#include <windows.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <unordered_map>

namespace st::app::snooze {

namespace {

using json = nlohmann::json;
using catalog::Track;

constexpr int kSameRecordingMs = 3000;   // another release of the same recording (the kara liste's rule)

struct KeyEntry {
    int durationMs = 0;
    std::string catalog;
    int64_t until = 0;
};

struct State {
    std::filesystem::path file;
    bool loaded = false;
    std::vector<Entry> entries;
    std::unordered_map<std::string, int64_t> ids;                     // id -> until
    std::unordered_map<std::string, std::vector<KeyEntry>> keys;      // title + first artist -> entries
    std::vector<std::function<void()>> listeners;
    std::function<int64_t()> clock;
    uint64_t revision = 1;
};

State& state() {
    static State s;
    return s;
}

std::string fold(const std::string& s) {
    std::wstring w = foldForSearch(toWide(s));
    const auto ws = [](wchar_t c) { return c == L' ' || c == L'\t'; };
    while (!w.empty() && ws(w.back())) w.pop_back();
    size_t i = 0;
    while (i < w.size() && ws(w[i])) ++i;
    return toUtf8(std::wstring_view(w).substr(i));
}

std::string catalogOf(const std::string& id) {
    if (id.empty()) return {};
    if (id.rfind("spotify:", 0) == 0) return "spotify";
    const size_t colon = id.find(':');
    return colon == std::string::npos ? std::string("mb") : id.substr(0, colon);
}

std::string keyOf(const std::string& name, const std::string& artist0) {
    if (name.empty() || artist0.empty()) return {};
    const std::string n = fold(name), a = fold(artist0);
    return n.empty() || a.empty() ? std::string{} : n + '\x1f' + a;
}

std::string keyOf(const Track& t) { return keyOf(t.name, t.artists.empty() ? std::string{} : t.artists[0].name); }

bool sameRecording(int durationA, const std::string& catalogA, int durationB, const std::string& catalogB) {
    if (durationA > 0 && durationB > 0) return std::abs(durationA - durationB) <= kSameRecordingMs;
    return catalogA != catalogB;
}

bool entryMatches(const Entry& e, const Track& t) {
    if (!t.id.empty() && e.id == t.id) return true;
    const std::string k = keyOf(t);
    return !k.empty() && k == keyOf(e.name, e.artist0) && sameRecording(e.durationMs, catalogOf(e.id), t.durationMs, catalogOf(t.id));
}

void reindex() {
    auto& s = state();
    s.ids.clear();
    s.keys.clear();
    for (const auto& e : s.entries) {
        if (!e.id.empty()) s.ids[e.id] = std::max(s.ids[e.id], e.until);
        if (auto k = keyOf(e.name, e.artist0); !k.empty()) s.keys[std::move(k)].push_back({e.durationMs, catalogOf(e.id), e.until});
    }
}

std::filesystem::path storeFile() {
    auto& s = state();
    if (s.file.empty()) s.file = paths::appData() / L"snoozed.json";
    return s.file;
}

std::string str(const json& o, const char* key) {
    const auto it = o.find(key);
    return it != o.end() && it->is_string() ? it->get<std::string>() : std::string{};
}

int64_t num(const json& o, const char* key) {
    const auto it = o.find(key);
    if (it == o.end()) return 0;
    if (it->is_number_integer()) return it->get<int64_t>();
    if (it->is_number_unsigned()) return static_cast<int64_t>(it->get<uint64_t>());
    if (it->is_number_float()) return static_cast<int64_t>(it->get<double>());
    return 0;
}

void keepAside() {
    std::error_code ec;
    auto bad = storeFile();
    bad += L".bad";
    std::filesystem::copy_file(storeFile(), bad, std::filesystem::copy_options::overwrite_existing, ec);
    ST_LOG_WARN("snooze", "snoozed.json is damaged: kept as snoozed.json.bad{}", ec ? " (copy failed)" : "");
}

void readFile() {
    auto& s = state();
    s.entries.clear();
    bool damaged = false;
    try {
        std::ifstream f(storeFile(), std::ios::binary);
        if (f) {
            const json j = json::parse(f, nullptr, false);
            f.close();
            const auto list = j.is_object() ? j.find("songs") : j.end();
            if (!j.is_object() || (list != j.end() && !list->is_array())) {
                damaged = true;
            } else if (list != j.end()) {
                const int64_t t = now();
                for (const auto& o : *list) {
                    if (!o.is_object()) {
                        damaged = true;
                        continue;
                    }
                    Entry e{str(o, "id"), str(o, "n"), str(o, "a"), str(o, "a0"), static_cast<int>(num(o, "d")), num(o, "t"), num(o, "u")};
                    if ((e.id.empty() && e.name.empty()) || e.until <= 0) {
                        damaged = true;
                        continue;
                    }
                    if (e.until > t && s.entries.size() < kMaxEntries) s.entries.push_back(std::move(e));   // expired: gone
                }
            }
        }
    } catch (const std::exception& e) {   // never let this file stop the app from starting
        ST_LOG_WARN("snooze", "snoozed.json unreadable: {}", e.what());
        damaged = true;
    }
    if (damaged) keepAside();
    std::stable_sort(s.entries.begin(), s.entries.end(), [](const Entry& a, const Entry& b) { return a.at > b.at; });
    reindex();
    s.loaded = true;
    if (!s.entries.empty()) ST_LOG_INFO("snooze", "loaded: {} snoozed songs", s.entries.size());
}

void save() {
    const auto& s = state();
    json songs = json::array();
    for (const auto& e : s.entries)
        songs.push_back({{"id", e.id}, {"n", e.name}, {"a", e.artists}, {"a0", e.artist0}, {"d", e.durationMs}, {"t", e.at}, {"u", e.until}});
    const json j = {{"version", 1}, {"songs", std::move(songs)}};
    const std::string data = j.dump(-1, ' ', false, json::error_handler_t::replace);
    auto tmp = storeFile();
    tmp += L".tmp";
    std::error_code ec;
    {
        std::ofstream f(tmp, std::ios::trunc | std::ios::binary);
        f.write(data.data(), static_cast<std::streamsize>(data.size()));
        f.close();
        if (f.fail()) {
            ST_LOG_ERROR("snooze", "failed to write snoozed.json");
            std::filesystem::remove(tmp, ec);
            return;
        }
    }
    if (!MoveFileExW(tmp.c_str(), storeFile().c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        ST_LOG_ERROR("snooze", "failed to replace snoozed.json (error {})", GetLastError());
        std::filesystem::remove(tmp, ec);
    }
}

void notify() {
    auto ls = state().listeners;   // a listener may register another one
    for (auto& fn : ls)
        if (fn) fn();
}

void changed() {
    ++state().revision;
    reindex();
    save();
    notify();
}

void ensureLoaded() {
    if (!state().loaded) readFile();
}

} // namespace

void setClock(std::function<int64_t()> clock) { state().clock = std::move(clock); }

int64_t now() {
    if (const auto& c = state().clock) return c();
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

int daysLeft(int64_t until, int64_t nowUnix) {
    if (until <= nowUnix) return 0;
    return static_cast<int>((until - nowUnix + 86'399) / 86'400);
}

int64_t snoozedUntil(const Track& t) {
    ensureLoaded();
    const auto& s = state();
    if (s.entries.empty()) return 0;
    const int64_t n = now();
    int64_t best = 0;
    if (!t.id.empty())
        if (const auto it = s.ids.find(t.id); it != s.ids.end() && it->second > n) best = it->second;
    if (const std::string k = keyOf(t); !k.empty())
        if (const auto it = s.keys.find(k); it != s.keys.end()) {
            const std::string mine = catalogOf(t.id);
            for (const auto& e : it->second)
                if (e.until > n && sameRecording(e.durationMs, e.catalog, t.durationMs, mine)) best = std::max(best, e.until);
        }
    return best;
}

bool isSnoozed(const Track& t) { return snoozedUntil(t) > 0; }

void snooze(const Track& t, int days) {
    ensureLoaded();
    if (t.id.empty() && t.name.empty()) return;
    auto& s = state();
    const int64_t n = now();
    std::erase_if(s.entries, [&](const Entry& e) { return entryMatches(e, t); });   // again: a fresh period
    Entry e{t.id, t.name, t.artistLine(), t.artists.empty() ? std::string{} : t.artists[0].name, t.durationMs, n,
            n + static_cast<int64_t>(std::max(1, days)) * 86'400};
    s.entries.insert(s.entries.begin(), std::move(e));
    if (s.entries.size() > kMaxEntries) s.entries.resize(kMaxEntries);
    ST_LOG_INFO("snooze", "snoozed for {} days: {}", days, t.name);
    changed();
}

void unsnooze(const Track& t) {
    ensureLoaded();
    auto& s = state();
    const size_t before = s.entries.size();
    std::erase_if(s.entries, [&](const Entry& e) { return entryMatches(e, t); });
    if (s.entries.size() == before) return;
    ST_LOG_INFO("snooze", "snooze lifted: {}", t.name);
    changed();
}

void remove(const Entry& entry) {
    ensureLoaded();
    auto& s = state();
    const size_t before = s.entries.size();
    std::erase_if(s.entries, [&](const Entry& e) { return e.id == entry.id && e.name == entry.name && e.at == entry.at; });
    if (s.entries.size() != before) changed();
}

const std::vector<Entry>& entries() {
    ensureLoaded();
    prune();
    return state().entries;
}

bool empty() {
    ensureLoaded();
    const int64_t n = now();
    return std::none_of(state().entries.begin(), state().entries.end(), [n](const Entry& e) { return e.until > n; });
}

bool prune() {
    ensureLoaded();
    auto& s = state();
    const int64_t n = now();
    const size_t before = s.entries.size();
    std::erase_if(s.entries, [n](const Entry& e) { return e.until <= n; });
    if (s.entries.size() == before) return false;
    ST_LOG_INFO("snooze", "{} snoozes ended", before - s.entries.size());
    changed();
    return true;
}

uint64_t revision() { return state().revision; }

void load() { ensureLoaded(); }

void setStoreFile(const std::filesystem::path& file) {
    state().file = file;
    ++state().revision;
    readFile();
}

void switchStoreFile(const std::filesystem::path& file) {
    if (state().loaded && file == state().file) return;
    setStoreFile(file);
    notify();
}

void onChanged(std::function<void()> fn) {
    if (fn) state().listeners.push_back(std::move(fn));
}

} // namespace st::app::snooze
