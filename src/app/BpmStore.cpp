#include "app/BpmStore.h"

#include "audio/KeyNotation.h"
#include "core/Utf.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <sstream>

namespace st::app::bpm {

using json = nlohmann::json;

namespace {
bool sameValues(const Entry& a, const Entry& b) {
    return std::abs(a.bpm - b.bpm) < 0.05f && a.source == b.source && a.stamp == b.stamp && a.musicalKey == b.musicalKey &&
           a.keyFrom == b.keyFrom && std::abs(a.energy - b.energy) < 0.005f;
}

// The key (and energy) of `from` onto `to`, unless `to` holds a tag's key against an analysis'. True when it changed.
bool takeKey(Entry& to, const Entry& from) {
    if (from.keyFrom == KeyFrom::None) return false;
    if (to.keyFrom == KeyFrom::Tag && from.keyFrom == KeyFrom::Analysis) {
        if (from.energy >= 0 && std::abs(to.energy - from.energy) >= 0.005f) {
            to.energy = from.energy;
            return true;
        }
        return false;
    }
    bool changed = to.musicalKey != from.musicalKey || to.keyFrom != from.keyFrom;
    to.musicalKey = from.musicalKey;
    to.keyFrom = from.keyFrom;
    to.keyConfidence = from.keyConfidence;
    if (from.energy >= 0) {
        changed |= std::abs(to.energy - from.energy) >= 0.005f;
        to.energy = from.energy;
    }
    return changed;
}
} // namespace

bool Store::put(Entry e) {
    e.bpm = std::isfinite(e.bpm) ? std::clamp(e.bpm, 0.f, 999.f) : 0.f;
    if (!audio::key::valid(e.musicalKey)) e.musicalKey = -1;
    if (e.keyFrom == KeyFrom::None) e.musicalKey = -1;
    e.energy = std::isfinite(e.energy) && e.energy >= 0 ? std::min(e.energy, 1.f) : -1.f;
    std::sort(e.ids.begin(), e.ids.end());
    e.ids.erase(std::unique(e.ids.begin(), e.ids.end()), e.ids.end());
    std::erase_if(e.ids, [](const std::string& s) { return s.empty(); });
    // Without a key of its own, an entry keeps the one its ids had for the same file.
    if (e.keyFrom == KeyFrom::None && !e.ids.empty())
        if (const auto it = byId_.find(e.ids.front()); it != byId_.end()) {
            const Entry& old = entries_[it->second];
            if (old.keyFrom != KeyFrom::None && (e.stamp == 0 || old.stamp == 0 || e.stamp == old.stamp)) {
                e.musicalKey = old.musicalKey;
                e.keyFrom = old.keyFrom;
                e.keyConfidence = old.keyConfidence;
                if (e.energy < 0) e.energy = old.energy;
            }
        }
    // A tag holds its ids against an analysis (the analysis' key and energy still land on the tag's entry).
    bool keyLanded = false;
    if (e.source == Source::Analysis) {
        std::erase_if(e.ids, [&](const std::string& id) {
            const auto it = byId_.find(id);
            if (it == byId_.end() || entries_[it->second].source != Source::Tag) return false;
            keyLanded |= takeKey(entries_[it->second], e);
            return true;
        });
        if (!e.key.empty())
            if (const auto it = byKey_.find(e.key); it != byKey_.end() && entries_[it->second].source == Source::Tag) {
                keyLanded |= takeKey(entries_[it->second], e);
                e.key.clear();
            }
    }
    if (e.ids.empty() && e.key.empty()) {
        if (keyLanded) ++rev_;
        return keyLanded;
    }
    // Nothing new: every id (and the key) already points at an entry with these values.
    const bool unchanged = std::all_of(e.ids.begin(), e.ids.end(), [&](const std::string& id) {
        const auto it = byId_.find(id);
        return it != byId_.end() && sameValues(entries_[it->second], e);
    }) && (e.key.empty() || [&] {
        const auto it = byKey_.find(e.key);
        return it != byKey_.end() && sameValues(entries_[it->second], e);
    }());
    if (unchanged) {
        if (keyLanded) ++rev_;
        return keyLanded;
    }
    // The ids and the key leave the entries that had them.
    for (const auto& id : e.ids)
        if (const auto it = byId_.find(id); it != byId_.end()) std::erase(entries_[it->second].ids, id);
    if (!e.key.empty())
        if (const auto it = byKey_.find(e.key); it != byKey_.end()) entries_[it->second].key.clear();
    const auto idx = static_cast<uint32_t>(entries_.size());
    for (const auto& id : e.ids) byId_[id] = idx;
    if (!e.key.empty()) byKey_[e.key] = idx;
    entries_.push_back(std::move(e));
    // Entries left with nothing are dropped once they are a good part of the store.
    const size_t orphans = std::count_if(entries_.begin(), entries_.end(), [](const Entry& x) { return x.ids.empty() && x.key.empty(); });
    if (orphans > 64 && orphans * 4 > entries_.size()) {
        std::erase_if(entries_, [](const Entry& x) { return x.ids.empty() && x.key.empty(); });
        reindex();
    }
    ++rev_;
    return true;
}

void Store::reindex() {
    byId_.clear();
    byKey_.clear();
    for (uint32_t i = 0; i < entries_.size(); ++i) {
        for (const auto& id : entries_[i].ids) byId_[id] = i;
        if (!entries_[i].key.empty()) byKey_[entries_[i].key] = i;
    }
}

const Entry* Store::byId(const std::string& id) const {
    const auto it = byId_.find(id);
    return it == byId_.end() ? nullptr : &entries_[it->second];
}

const Entry* Store::byKey(const std::wstring& key) const {
    const auto it = byKey_.find(key);
    return it == byKey_.end() ? nullptr : &entries_[it->second];
}

float Store::of(const std::string& id, const std::string& videoId, const std::wstring& key) const {
    if (!id.empty())
        if (const Entry* e = byId(id); e && e->bpm > 0) return e->bpm;
    if (!videoId.empty())
        if (const Entry* e = byId("yt:" + videoId); e && e->bpm > 0) return e->bpm;
    if (!key.empty())
        if (const Entry* e = byKey(key); e && e->bpm > 0) return e->bpm;
    return 0;
}

Music Store::music(const std::string& id, const std::string& videoId, const std::wstring& key) const {
    Music m;
    const Entry* found[3] = {id.empty() ? nullptr : byId(id), videoId.empty() ? nullptr : byId("yt:" + videoId),
                             key.empty() ? nullptr : byKey(key)};
    for (const Entry* e : found) {
        if (!e) continue;
        if (m.bpm <= 0 && e->bpm > 0) m.bpm = e->bpm;
        if (e->keyFrom != KeyFrom::None) m.keyLooked = true;
        if (m.key < 0 && e->musicalKey >= 0) {
            m.key = e->musicalKey;
            m.keyConfidence = e->keyFrom == KeyFrom::Tag ? 1.f : e->keyConfidence;
        }
        if (m.energy < 0 && e->energy >= 0) m.energy = e->energy;
    }
    return m;
}

bool Store::current(const std::string& id, uint64_t stamp) const {
    const Entry* e = byId(id);
    return e && (stamp == 0 || e->stamp == 0 || e->stamp == stamp);
}

bool Store::keyCurrent(const std::string& id, uint64_t stamp) const {
    const Entry* e = byId(id);
    return e && (stamp == 0 || e->stamp == 0 || e->stamp == stamp) && e->keyFrom != KeyFrom::None;
}

bool Store::putKey(const std::vector<std::string>& ids, int musicalKey, KeyFrom from, float confidence, float energy) {
    if (from == KeyFrom::None) return false;
    Entry k;
    k.musicalKey = audio::key::valid(musicalKey) ? musicalKey : -1;
    k.keyFrom = from;
    k.keyConfidence = from == KeyFrom::Tag ? 1.f : std::clamp(confidence, 0.f, 1.f);
    k.energy = std::isfinite(energy) && energy >= 0 ? std::min(energy, 1.f) : -1.f;
    bool changed = false;
    for (const auto& id : ids)
        if (const auto it = byId_.find(id); it != byId_.end()) changed |= takeKey(entries_[it->second], k);
    if (changed) ++rev_;
    return changed;
}

void Store::clearAnalysis() {
    const size_t before = entries_.size();
    std::erase_if(entries_, [](const Entry& e) { return e.source == Source::Analysis; });
    bool keys = false;
    for (auto& e : entries_)
        if (e.keyFrom == KeyFrom::Analysis || e.energy >= 0) {
            if (e.keyFrom == KeyFrom::Analysis) {
                e.keyFrom = KeyFrom::None;
                e.musicalKey = -1;
                e.keyConfidence = 0;
            }
            e.energy = -1;
            keys = true;
        }
    if (entries_.size() == before && !keys) return;
    reindex();
    ++rev_;
}

bool Store::forgetKey(const std::vector<std::string>& ids) {
    bool changed = false;
    for (const auto& id : ids)
        if (const auto it = byId_.find(id); it != byId_.end() && entries_[it->second].keyFrom != KeyFrom::None) {
            Entry& e = entries_[it->second];
            e.keyFrom = KeyFrom::None;
            e.musicalKey = -1;
            e.keyConfidence = 0;
            changed = true;
        }
    if (changed) ++rev_;
    return changed;
}

bool Store::restamp(const std::vector<std::string>& ids, uint64_t stamp) {
    bool changed = false;
    for (const auto& id : ids)
        if (const auto it = byId_.find(id); it != byId_.end() && entries_[it->second].stamp != 0 && entries_[it->second].stamp != stamp) {
            entries_[it->second].stamp = stamp;
            changed = true;
        }
    if (changed) ++rev_;
    return changed;
}

bool Store::forget(const std::vector<std::string>& ids) {
    bool changed = false;
    for (const auto& id : ids)
        if (const auto it = byId_.find(id); it != byId_.end()) {
            std::erase(entries_[it->second].ids, id);
            byId_.erase(it);
            changed = true;
        }
    if (changed) ++rev_;
    return changed;
}

size_t Store::known() const {
    size_t n = 0;
    for (const auto& [id, i] : byId_)
        if (entries_[i].bpm > 0) ++n;
    return n;
}

size_t Store::known(Source from) const {
    size_t n = 0;
    for (const auto& [id, i] : byId_)
        if (entries_[i].bpm > 0 && entries_[i].source == from) ++n;
    return n;
}

size_t Store::knownKeys() const {
    size_t n = 0;
    for (const auto& [id, i] : byId_)
        if (entries_[i].musicalKey >= 0) ++n;
    return n;
}

json Store::toJson() const {
    json list = json::array();
    for (const auto& e : entries_) {
        if (e.ids.empty() && e.key.empty()) continue;
        char stamp[24];
        std::snprintf(stamp, sizeof stamp, "%llx", static_cast<unsigned long long>(e.stamp));
        json j = {{"b", std::round(e.bpm * 10) / 10}, {"s", e.source == Source::Tag ? "t" : "a"}, {"t", e.at}, {"i", e.ids}};
        if (e.source == Source::Analysis) j["c"] = std::round(e.confidence * 100) / 100;
        if (e.stamp) j["f"] = stamp;
        if (!e.key.empty()) j["k"] = toUtf8(e.key);
        if (e.keyFrom != KeyFrom::None) {
            j["y"] = audio::key::name(e.musicalKey);
            j["ys"] = e.keyFrom == KeyFrom::Tag ? "t" : "a";
            if (e.keyFrom == KeyFrom::Analysis) j["yc"] = std::round(e.keyConfidence * 100) / 100;
        }
        if (e.energy >= 0) j["n"] = std::round(e.energy * 100) / 100;
        list.push_back(std::move(j));
    }
    return {{"v", 1}, {"e", std::move(list)}};
}

Store Store::fromJson(const json& j) {
    Store s;
    if (!j.is_object() || !j.contains("v") || !j["v"].is_number_integer() || j["v"].get<int>() != 1) return s;
    const auto list = j.find("e");
    if (list == j.end() || !list->is_array()) return s;
    for (const auto& x : *list) {
        if (!x.is_object()) continue;
        Entry e;
        if (const auto b = x.find("b"); b != x.end() && b->is_number()) e.bpm = b->get<float>();
        e.source = x.contains("s") && x["s"].is_string() && x["s"].get<std::string>() == "t" ? Source::Tag : Source::Analysis;
        if (const auto c = x.find("c"); c != x.end() && c->is_number()) e.confidence = c->get<float>();
        else if (e.source == Source::Tag) e.confidence = 1;
        if (const auto t = x.find("t"); t != x.end() && t->is_number_integer()) e.at = t->get<int64_t>();
        if (const auto f = x.find("f"); f != x.end() && f->is_string()) e.stamp = std::strtoull(f->get<std::string>().c_str(), nullptr, 16);
        if (const auto ids = x.find("i"); ids != x.end() && ids->is_array())
            for (const auto& id : *ids)
                if (id.is_string()) e.ids.push_back(id.get<std::string>());
        if (const auto k = x.find("k"); k != x.end() && k->is_string()) e.key = toWide(k->get<std::string>());
        if (const auto y = x.find("y"); y != x.end() && y->is_string()) {
            e.musicalKey = audio::key::parse(y->get<std::string>());
            e.keyFrom = x.contains("ys") && x["ys"].is_string() && x["ys"].get<std::string>() == "t" ? KeyFrom::Tag : KeyFrom::Analysis;
            if (const auto c = x.find("yc"); c != x.end() && c->is_number()) e.keyConfidence = c->get<float>();
            else if (e.keyFrom == KeyFrom::Tag) e.keyConfidence = 1;
        }
        if (const auto n = x.find("n"); n != x.end() && n->is_number()) e.energy = n->get<float>();
        s.put(std::move(e));
    }
    s.rev_ = 1;
    return s;
}

Store Store::load(const std::filesystem::path& file) {
    std::ifstream f(file, std::ios::binary);
    if (!f) return {};
    std::ostringstream ss;
    ss << f.rdbuf();
    return fromJson(json::parse(ss.str(), nullptr, false));
}

bool Store::save(const json& j, const std::filesystem::path& file) {
    auto tmp = file;
    tmp += L".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        f << j.dump(-1, ' ', false, json::error_handler_t::replace);
        f.flush();
        if (!f) return false;
    }
    return MoveFileExW(tmp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
}

uint64_t stampOf(int64_t size, uint64_t mtime) {
    uint64_t h = 1469598103934665603ull;
    for (uint64_t v : {static_cast<uint64_t>(size), mtime})
        for (int i = 0; i < 8; ++i) {
            h ^= (v >> (i * 8)) & 0xFF;
            h *= 1099511628211ull;
        }
    return h ? h : 1;
}

std::wstring label(float bpm) {
    if (!(bpm > 0)) return {};
    return std::to_wstring(static_cast<int>(std::lround(bpm)));
}

std::wstring keyLabel(int musicalKey, bool camelot) {
    if (!audio::key::valid(musicalKey)) return {};
    return toWide(camelot ? audio::key::camelot(musicalKey) : audio::key::musical(musicalKey));
}

} // namespace st::app::bpm
