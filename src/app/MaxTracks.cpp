#include "app/MaxTracks.h"

#include "core/Log.h"
#include "core/Paths.h"
#include "core/SafeFile.h"

#include <nlohmann/json.hpp>

#include <deque>
#include <unordered_map>

namespace st::app::maxtracks {

namespace {

using json = nlohmann::json;

struct Store {
    std::filesystem::path file;
    std::deque<std::string> order;                      // songs with one, oldest first (the newest kMax are kept)
    std::unordered_map<std::string, std::string> ids;   // id -> the video that has it ("" = from before v3)
    std::deque<std::string> noneOrder;                  // songs a check found without one, oldest first
    std::unordered_map<std::string, int64_t> none;      // id -> unix time of that check
    uint64_t revision = 1;
    bool dirty = false;
};

Store& store() {
    static Store s;
    return s;
}

void trimNone(Store& s) {
    while (s.noneOrder.size() > kMax) {
        s.none.erase(s.noneOrder.front());
        s.noneOrder.pop_front();
    }
}

} // namespace

void load(std::filesystem::path file) {
    auto& s = store();
    s.file = file.empty() ? paths::appData() / L"max-tracks.json" : std::move(file);
    s.order.clear();
    s.ids.clear();
    s.noneOrder.clear();
    s.none.clear();
    const auto j = safefile::readJson(s.file, [](const json& v) { return v.is_object() && v.contains("ids"); });
    if (j && (*j)["ids"].is_array())
        for (const auto& v : (*j)["ids"]) {
            std::string id, video;
            if (v.is_string()) {   // v2: the song only
                id = v.get<std::string>();
            } else if (v.is_array() && v.size() == 2 && v[0].is_string() && v[1].is_string()) {
                id = v[0].get<std::string>();
                video = v[1].get<std::string>();
            }
            if (!id.empty() && s.ids.emplace(id, video).second) s.order.push_back(id);
        }
    if (j && j->contains("none") && (*j)["none"].is_array())
        for (const auto& v : (*j)["none"])
            if (v.is_array() && v.size() == 2 && v[0].is_string() && v[1].is_number_integer()) {
                const auto id = v[0].get<std::string>();
                if (s.ids.count(id) || !s.none.emplace(id, v[1].get<int64_t>()).second) continue;
                s.noneOrder.push_back(id);
            }
    ++s.revision;
    s.dirty = false;
}

void note(const std::string& trackId, const std::string& videoId) {
    auto& s = store();
    if (trackId.empty()) return;
    if (auto it = s.ids.find(trackId); it != s.ids.end()) {
        if (it->second == videoId) return;
        it->second = videoId;   // another video has it now
    } else {
        s.ids.emplace(trackId, videoId);
        s.order.push_back(trackId);
        while (s.order.size() > kMax) {
            s.ids.erase(s.order.front());
            s.order.pop_front();
        }
    }
    if (s.none.erase(trackId)) std::erase(s.noneOrder, trackId);
    ++s.revision;
    s.dirty = true;
}

void noteNone(const std::string& trackId, int64_t now) {
    auto& s = store();
    if (trackId.empty()) return;
    if (s.ids.erase(trackId)) {   // it had one on another video: the badge goes
        std::erase(s.order, trackId);
        ++s.revision;
    }
    if (auto it = s.none.find(trackId); it != s.none.end()) {
        it->second = now;   // checked again: the period starts anew (its place in the order stays)
    } else {
        s.none.emplace(trackId, now);
        s.noneOrder.push_back(trackId);
        trimNone(s);
    }
    s.dirty = true;
}

bool has(const std::string& trackId, const std::string& videoId) {
    if (trackId.empty()) return false;
    const auto& s = store();
    const auto it = s.ids.find(trackId);
    return it != s.ids.end() && (it->second.empty() || videoId.empty() || it->second == videoId);
}

std::optional<bool> known(const std::string& trackId, int64_t now) {
    auto& s = store();
    if (trackId.empty()) return std::nullopt;
    if (auto it = s.ids.find(trackId); it != s.ids.end()) return it->second.empty() ? std::nullopt : std::optional<bool>(true);
    if (auto it = s.none.find(trackId); it != s.none.end() && now - it->second < kNoneDays * 86400) return false;
    return std::nullopt;
}

size_t count() { return store().ids.size(); }
uint64_t revision() { return store().revision; }

void save() {
    auto& s = store();
    if (!s.dirty || s.file.empty()) return;
    json j = {{"v", 3}, {"ids", json::array()}, {"none", json::array()}};
    for (const auto& id : s.order) j["ids"].push_back(json::array({id, s.ids[id]}));
    for (const auto& id : s.noneOrder) j["none"].push_back(json::array({id, s.none[id]}));
    if (safefile::write(s.file, j.dump()))
        s.dirty = false;
    else
        ST_LOG_WARN("maxtracks", "could not save {}", s.file.filename().string());
}

} // namespace st::app::maxtracks
