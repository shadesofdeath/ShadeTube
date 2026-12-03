#include "app/AutoEq.h"

#include "core/Http.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/Utf.h"

#ifdef _WIN32
#include <windows.h>
#endif

#include <YoutubeExplode/Exceptions.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <fstream>
#include <mutex>
#include <sstream>
#include <stdexcept>

namespace st::app::autoeq {

using json = nlohmann::json;

namespace {

constexpr const char* kResults = "https://raw.githubusercontent.com/jaakkopasanen/AutoEq/master/results/";
constexpr size_t kIndexMaxBytes = 8u << 20;     // ~0.9 MB today
constexpr size_t kProfileMaxBytes = 64u << 10;  // a few hundred bytes
constexpr auto kIndexFresh = std::chrono::hours(24 * 7);
constexpr auto kTimeout = std::chrono::seconds(20);

std::string trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
    return std::string(s);
}

// Case / accent fold for matching: ASCII lowered in place (almost every model name), anything else through the app's
// search fold.
std::string fold(std::string_view s) {
    bool ascii = true;
    for (unsigned char c : s) ascii = ascii && c < 0x80;
    if (!ascii) return toUtf8(foldForSearch(toWide(s)));
    std::string out(s);
    for (char& c : out)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return out;
}

std::vector<std::string> words(std::string_view s) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : s) {
        if (c == ' ' || c == '\t' || c == '-' || c == '_' || c == '/' || c == '(' || c == ')' || c == ',') {
            if (!cur.empty()) out.push_back(std::move(cur));
            cur.clear();
        } else {
            cur += c;
        }
    }
    if (!cur.empty()) out.push_back(std::move(cur));
    return out;
}

uint64_t fnv1a(std::string_view s) {
    uint64_t h = 1469598103934665603ull;
    for (unsigned char c : s) h = (h ^ c) * 1099511628211ull;
    return h;
}

std::filesystem::path cacheDir() {
    auto dir = paths::cacheDir() / L"autoeq";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir;
}

bool readFile(const std::filesystem::path& file, std::string& out, size_t limit) {
    std::ifstream f(file, std::ios::binary);
    if (!f) return false;
    std::ostringstream ss;
    ss << f.rdbuf();
    out = ss.str();
    return out.size() <= limit;
}

// Write-then-rename, so a crash never leaves a truncated file.
bool writeFile(const std::filesystem::path& file, std::string_view data) {
    auto tmp = file;
    tmp += L".tmp";
    std::error_code ec;
    {
        std::ofstream f(tmp, std::ios::trunc | std::ios::binary);
        f.write(data.data(), static_cast<std::streamsize>(data.size()));
        f.close();
        if (f.fail()) {
            std::filesystem::remove(tmp, ec);
            return false;
        }
    }
#ifdef _WIN32
    if (!MoveFileExW(tmp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        std::filesystem::remove(tmp, ec);
        return false;
    }
#else
    std::filesystem::rename(tmp, file, ec);   // rename(2): replaces the old file atomically
    if (ec) {
        std::filesystem::remove(tmp, ec);
        return false;
    }
#endif
    return true;
}

std::string download(const std::string& url, size_t maxBytes, const YoutubeExplode::CancellationToken& ct) {
    http::HttpResponse r;
    try {
        r = http::getLimited(url, {maxBytes, std::chrono::duration_cast<std::chrono::milliseconds>(kTimeout), {}}, ct);
    } catch (const YoutubeExplode::Exceptions::OperationCanceledException&) {
        throw;
    } catch (const std::exception& e) {
        throw std::runtime_error(e.what());
    }
    if (!r.isSuccessStatusCode()) throw std::runtime_error(std::format("HTTP {}", r.statusCode));
    return std::move(r.body);
}

// The last path segment, i.e. the model as AutoEq names its folder (percent-encoded).
std::string_view lastSegment(std::string_view path) {
    const size_t slash = path.rfind('/');
    return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

} // namespace

// ---- the index --------------------------------------------------------------------------------------------------------

std::vector<Entry> parseIndex(std::string_view md) {
    std::vector<Entry> out;
    out.reserve(9000);
    size_t pos = 0;
    while (pos < md.size()) {
        size_t end = md.find('\n', pos);
        if (end == std::string_view::npos) end = md.size();
        std::string_view line = md.substr(pos, end - pos);
        pos = end + 1;
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (!line.starts_with("- [")) continue;
        // The model may contain brackets / parentheses: the link starts at the first "](./", the source after the last ") by ".
        const size_t link = line.find("](./");
        const size_t by = line.rfind(") by ");
        if (link == std::string_view::npos || by == std::string_view::npos || by < link) continue;
        Entry e;
        e.model = trim(line.substr(3, link - 3));
        e.path = std::string(line.substr(link + 4, by - (link + 4)));
        std::string_view src = line.substr(by + 5);
        if (const size_t on = src.find(" on "); on != std::string_view::npos) {
            e.rig = trim(src.substr(on + 4));
            src = src.substr(0, on);
        }
        e.source = trim(src);
        // "source/rig form/Model": the form is the last word of the middle segment.
        const size_t s1 = e.path.find('/');
        const size_t s2 = s1 == std::string::npos ? std::string::npos : e.path.find('/', s1 + 1);
        if (s2 != std::string::npos) {
            const std::string mid = e.path.substr(s1 + 1, s2 - s1 - 1);
            const size_t sp = mid.rfind("%20");
            e.form = sp == std::string::npos ? mid : mid.substr(sp + 3);
        }
        if (e.model.empty() || e.path.empty() || e.source.empty() || e.path.find("..") != std::string::npos) continue;
        out.push_back(std::move(e));
    }
    return out;
}

std::vector<size_t> search(const std::vector<Entry>& index, std::string_view query, size_t limit) {
    const std::string q = fold(trim(query));
    const auto qw = words(q);
    std::vector<size_t> out;
    if (qw.empty()) return out;
    std::vector<std::pair<int, size_t>> hits;
    for (size_t i = 0; i < index.size(); ++i) {
        const std::string name = fold(index[i].model);
        bool all = true;
        for (const auto& w : qw) all = all && name.find(w) != std::string::npos;
        if (!all) continue;
        int rank = 2;
        if (name.starts_with(q)) rank = 0;
        else {
            const auto nw = words(name);
            if (std::any_of(nw.begin(), nw.end(), [&](const std::string& w) { return w.starts_with(qw.front()); })) rank = 1;
        }
        hits.emplace_back(rank, i);
    }
    std::stable_sort(hits.begin(), hits.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    for (size_t i = 0; i < hits.size() && out.size() < limit; ++i) out.push_back(hits[i].second);
    return out;
}

std::string indexUrl() { return std::string(kResults) + "INDEX.md"; }

std::string profileUrl(const Entry& e) { return std::string(kResults) + e.path + "/" + std::string(lastSegment(e.path)) + "%20ParametricEQ.txt"; }

std::string pageUrl(const Entry& e) { return "https://github.com/jaakkopasanen/AutoEq/tree/master/results/" + e.path; }

std::string describeSource(const Entry& e) { return e.rig.empty() ? e.source : e.source + " \xC2\xB7 " + e.rig; }

std::shared_ptr<const std::vector<Entry>> loadIndex(const YoutubeExplode::CancellationToken& ct) {
    const auto file = cacheDir() / L"INDEX.md";
    std::string text;
    std::error_code ec;
    const auto written = std::filesystem::last_write_time(file, ec);
    const bool have = !ec && readFile(file, text, kIndexMaxBytes);
    const bool fresh = have && std::filesystem::file_time_type::clock::now() - written < kIndexFresh;
    if (!fresh) {
        try {
            std::string body = download(indexUrl(), kIndexMaxBytes, ct);
            if (parseIndex(body).size() < 100) throw std::runtime_error("not the AutoEq index");
            writeFile(file, body);
            text = std::move(body);
        } catch (const YoutubeExplode::Exceptions::OperationCanceledException&) {
            throw;
        } catch (const std::exception& e) {
            if (!have) throw;
            ST_LOG_WARN("autoeq", "index refresh failed ({}): the cached copy is used", e.what());
        }
    }
    auto index = std::make_shared<std::vector<Entry>>(parseIndex(text));
    if (index->empty()) throw std::runtime_error("empty index");
    ST_LOG_INFO("autoeq", "index: {} profiles{}", index->size(), fresh ? " (cached)" : "");
    return index;
}

audio::PeqProfile fetchProfile(const Entry& e, const YoutubeExplode::CancellationToken& ct) {
    const auto file = cacheDir() / std::format(L"{:016x}.txt", fnv1a(e.path));
    std::string text;
    std::optional<audio::PeqProfile> p;
    if (readFile(file, text, kProfileMaxBytes)) p = audio::parsePeqText(text);
    if (!p) {
        text = download(profileUrl(e), kProfileMaxBytes, ct);
        p = audio::parsePeqText(text);
        if (!p) throw std::runtime_error("no filters in the profile");
        writeFile(file, text);
    }
    return *p;
}

// ---- profiles per device ----------------------------------------------------------------------------------------------

namespace {

struct State {
    std::filesystem::path file;
    std::vector<DeviceProfile> profiles;
    std::vector<std::function<void()>> listeners;
    uint64_t revision = 0;
    bool loaded = false;
};
State& state() {
    static State s;
    return s;
}

std::filesystem::path storeFile() {
    auto& s = state();
    if (s.file.empty()) s.file = paths::appData() / L"autoeq.json";
    return s.file;
}

std::string str(const json& o, const char* key) {
    const auto it = o.find(key);
    return it != o.end() && it->is_string() ? it->get<std::string>() : std::string{};
}
double num(const json& o, const char* key, double def = 0) {
    const auto it = o.find(key);
    return it != o.end() && it->is_number() ? it->get<double>() : def;
}

void readStore() {
    auto& s = state();
    s.profiles.clear();
    bool damaged = false;
    try {
        std::ifstream f(storeFile(), std::ios::binary);
        if (f) {
            const json j = json::parse(f, nullptr, false);
            f.close();
            const auto list = j.is_object() ? j.find("devices") : j.end();
            if (!j.is_object() || (list != j.end() && !list->is_array())) {
                damaged = true;
            } else if (list != j.end()) {
                for (const auto& o : *list) {
                    if (!o.is_object() || str(o, "id").empty()) {
                        damaged = true;
                        continue;
                    }
                    DeviceProfile p;
                    p.deviceId = toWide(str(o, "id"));
                    p.deviceName = str(o, "device");
                    p.name = str(o, "name");
                    p.source = str(o, "source");
                    p.path = str(o, "path");
                    p.profile.enabled = o.value("on", true);
                    p.profile.preampDb = static_cast<float>(std::clamp(num(o, "preamp"), -60.0, 30.0));
                    if (const auto fl = o.find("filters"); fl != o.end() && fl->is_array()) {
                        for (const auto& a : *fl) {
                            if (!a.is_array() || a.size() < 4 || !a[0].is_string() || !a[1].is_number() || !a[2].is_number() || !a[3].is_number()) {
                                damaged = true;
                                continue;
                            }
                            const auto type = audio::peqTypeFromCode(a[0].get<std::string>());
                            if (!type || p.profile.filters.size() >= audio::kPeqMaxFilters) continue;
                            audio::PeqFilter flt;
                            flt.type = *type;
                            flt.freqHz = static_cast<float>(std::clamp(a[1].get<double>(), 10.0, 40000.0));
                            flt.gainDb = static_cast<float>(std::clamp(a[2].get<double>(), -double(audio::kPeqMaxGainDb), double(audio::kPeqMaxGainDb)));
                            flt.q = static_cast<float>(std::clamp(a[3].get<double>(), 0.05, 30.0));
                            p.profile.filters.push_back(flt);
                        }
                    }
                    if (p.profile.filters.empty()) {
                        damaged = true;
                        continue;
                    }
                    std::erase_if(s.profiles, [&](const DeviceProfile& x) { return x.deviceId == p.deviceId; });
                    s.profiles.push_back(std::move(p));
                }
            }
        }
    } catch (const std::exception& e) {   // never let this file stop the app from starting
        ST_LOG_WARN("autoeq", "autoeq.json unreadable: {}", e.what());
        damaged = true;
    }
    if (damaged) {
        std::error_code ec;
        auto bad = storeFile();
        bad += L".bad";
        std::filesystem::copy_file(storeFile(), bad, std::filesystem::copy_options::overwrite_existing, ec);
        ST_LOG_WARN("autoeq", "autoeq.json is damaged: kept as autoeq.json.bad");
    }
    s.loaded = true;
    if (!s.profiles.empty()) ST_LOG_INFO("autoeq", "{} headphone profiles", s.profiles.size());
}

void saveStore() {
    json list = json::array();
    for (const auto& p : state().profiles) {
        json filters = json::array();
        // Rounded in double: a float's 6.3 would be written as 6.300000190734863.
        auto r = [](float v, double scale) { return std::round(static_cast<double>(v) * scale) / scale; };
        for (const auto& f : p.profile.filters)
            filters.push_back({audio::peqTypeCode(f.type), r(f.freqHz, 100), r(f.gainDb, 100), r(f.q, 1000)});
        list.push_back({{"id", toUtf8(p.deviceId)},
                        {"device", p.deviceName},
                        {"name", p.name},
                        {"source", p.source},
                        {"path", p.path},
                        {"on", p.profile.enabled},
                        {"preamp", r(p.profile.preampDb, 100)},
                        {"filters", std::move(filters)}});
    }
    const json j = {{"version", 1}, {"devices", std::move(list)}};
    if (!writeFile(storeFile(), j.dump(1, ' ', false, json::error_handler_t::replace)))
        ST_LOG_ERROR("autoeq", "failed to write autoeq.json");
}

void changed() {
    ++state().revision;
    saveStore();
    auto ls = state().listeners;
    for (auto& fn : ls)
        if (fn) fn();
}

DeviceProfile* find(std::wstring_view id) {
    for (auto& p : state().profiles)
        if (p.deviceId == id) return &p;
    return nullptr;
}

} // namespace

void load() {
    if (!state().loaded) readStore();
}

void setStoreFile(const std::filesystem::path& file) {
    state().file = file;
    readStore();
}

const std::vector<DeviceProfile>& profiles() {
    load();
    return state().profiles;
}

const DeviceProfile* profileFor(std::wstring_view deviceId) {
    load();
    return deviceId.empty() ? nullptr : find(deviceId);
}

void setProfile(DeviceProfile p) {
    load();
    if (p.deviceId.empty() || p.profile.filters.empty()) return;
    if (auto* old = find(p.deviceId)) *old = std::move(p);
    else state().profiles.push_back(std::move(p));
    changed();
}

void setEnabled(std::wstring_view deviceId, bool on) {
    load();
    auto* p = find(deviceId);
    if (!p || p->profile.enabled == on) return;
    p->profile.enabled = on;
    changed();
}

void removeProfile(std::wstring_view deviceId) {
    load();
    if (std::erase_if(state().profiles, [&](const DeviceProfile& p) { return p.deviceId == deviceId; }) > 0) changed();
}

std::map<std::wstring, audio::PeqProfile> engineProfiles() {
    load();
    std::map<std::wstring, audio::PeqProfile> out;
    for (const auto& p : state().profiles)
        if (p.profile.active()) out[p.deviceId] = p.profile;
    return out;
}

uint64_t revision() { return state().revision; }

void onChanged(std::function<void()> fn) { state().listeners.push_back(std::move(fn)); }

} // namespace st::app::autoeq
