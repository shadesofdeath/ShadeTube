// Several named queues: the set's bookkeeping and its part of session.json (see Queues.h).
#include "player/Queues.h"

#include "core/I18n.h"
#include "core/Utf.h"

#include <algorithm>
#include <cwctype>
#include <numeric>
#include <unordered_set>

namespace st::player {

using json = nlohmann::json;

namespace {

std::wstring trimmed(std::wstring s) {
    auto space = [](wchar_t c) { return std::iswspace(c) != 0; };
    while (!s.empty() && space(s.back())) s.pop_back();
    size_t b = 0;
    while (b < s.size() && space(s[b])) ++b;
    s.erase(0, b);
    for (auto& c : s)
        if (c == L'\r' || c == L'\n' || c == L'\t') c = L' ';
    if (s.size() > static_cast<size_t>(QueueSet::kMaxName)) s.resize(QueueSet::kMaxName);
    return s;
}

RepeatMode repeatOf(int v) { return static_cast<RepeatMode>(std::clamp(v, 0, 2)); }

// A queue id / counter in the file: a positive integer (0 = none).
uint64_t idOf(const json& o, const char* key) {
    const auto f = o.find(key);
    if (f == o.end() || !f->is_number_integer()) return 0;
    if (f->is_number_unsigned()) return f->get<uint64_t>();
    const int64_t v = f->get<int64_t>();
    return v > 0 ? static_cast<uint64_t>(v) : 0;
}

} // namespace

bool QueueState::normalize() {
    const int n = static_cast<int>(items.size());
    bool ok = static_cast<int>(order.size()) == n;
    if (ok) {
        std::vector<char> seen(static_cast<size_t>(n), 0);
        for (int v : order) {
            if (v < 0 || v >= n || seen[static_cast<size_t>(v)]) {
                ok = false;
                break;
            }
            seen[static_cast<size_t>(v)] = 1;
        }
    }
    if (!ok) {
        order.resize(static_cast<size_t>(n));
        std::iota(order.begin(), order.end(), 0);
    }
    // Nameless items can't play (Player::playContext drops them too): out, keeping the slot on the same song.
    const int curItem = pos >= 0 && pos < n ? order[static_cast<size_t>(pos)] : -1;
    if (std::any_of(items.begin(), items.end(), [](const Track& t) { return t.name.empty(); })) {
        std::vector<int> newIndex(static_cast<size_t>(n), -1);
        std::vector<Track> kept;
        for (int i = 0; i < n; ++i)
            if (!items[static_cast<size_t>(i)].name.empty()) {
                newIndex[static_cast<size_t>(i)] = static_cast<int>(kept.size());
                kept.push_back(std::move(items[static_cast<size_t>(i)]));
            }
        std::vector<int> newOrder;
        int newPos = -1;
        for (int slot = 0; slot < n; ++slot) {
            const int item = order[static_cast<size_t>(slot)];
            if (newIndex[static_cast<size_t>(item)] < 0) continue;
            if (item == curItem || (newPos < 0 && slot >= pos)) newPos = static_cast<int>(newOrder.size());
            newOrder.push_back(newIndex[static_cast<size_t>(item)]);
        }
        items = std::move(kept);
        order = std::move(newOrder);
        pos = newPos;
    }
    if (items.empty()) {
        order.clear();
        pos = -1;
        positionMs = 0;
        return false;
    }
    pos = std::clamp(pos, 0, static_cast<int>(order.size()) - 1);
    positionMs = std::max<int64_t>(0, positionMs);
    return true;
}

// ---- the set ----------------------------------------------------------------------------------------------------------

QueueSet::QueueSet() {
    Entry e;
    e.id = 1;
    e.number = 1;
    entries_.push_back(std::move(e));
}

int QueueSet::indexOf(uint64_t id) const {
    for (int i = 0; i < size(); ++i)
        if (entries_[static_cast<size_t>(i)].id == id) return i;
    return -1;
}

std::wstring QueueSet::displayName(int i) const {
    if (i < 0 || i >= size()) return {};
    const Entry& e = entries_[static_cast<size_t>(i)];
    if (!e.name.empty()) return e.name;
    return i18n::format(tr(L"Sıra {}"), {std::to_wstring(std::max(1, e.number))});
}

int QueueSet::nextNumber() const {
    std::unordered_set<int> used;
    for (const auto& e : entries_) used.insert(e.number);
    int n = 1;
    while (used.contains(n)) ++n;
    return n;
}

int QueueSet::add(std::wstring name, QueueState state) {
    if (full()) return -1;
    Entry e;
    e.id = nextId_++;
    e.number = nextNumber();
    e.name = trimmed(std::move(name));
    if (!state.normalize()) state = {};
    e.state = std::move(state);
    entries_.push_back(std::move(e));
    return size() - 1;
}

bool QueueSet::rename(int i, std::wstring name) {
    if (i < 0 || i >= size()) return false;
    entries_[static_cast<size_t>(i)].name = trimmed(std::move(name));
    return true;
}

std::optional<QueueState> QueueSet::activate(int i, QueueState current) {
    if (i < 0 || i >= size() || i == active_) return std::nullopt;
    if (!current.normalize()) current = {};
    entries_[static_cast<size_t>(active_)].state = std::move(current);
    active_ = i;
    QueueState out = std::move(entries_[static_cast<size_t>(i)].state);
    entries_[static_cast<size_t>(i)].state = {};
    return out;
}

bool QueueSet::remove(int i) {
    if (i < 0 || i >= size() || i == active_ || size() <= 1) return false;
    entries_.erase(entries_.begin() + i);
    if (i < active_) --active_;
    return true;
}

// ---- session.json -----------------------------------------------------------------------------------------------------

json QueueSet::trackToJson(const Track& t) {
    json a = json::array();
    for (const auto& ar : t.artists) a.push_back({{"id", ar.id}, {"n", ar.name}});
    json imgs = json::array();
    if (const auto* img = catalog::pickImage(t.album.images, 300)) imgs.push_back({{"u", img->url}, {"w", img->width}});
    json item{{"id", t.id}, {"n", t.name}, {"d", t.durationMs}, {"a", a}, {"al", t.album.name},
              {"ali", t.album.id}, {"img", imgs}, {"e", t.explicitContent}};
    if (t.recommended) item["rec"] = true;
    if (t.queued) item["q"] = true;
    return item;
}

Track QueueSet::trackFromJson(const json& it) {
    Track t;
    if (!it.is_object()) return t;
    auto str = [&](const char* k) {
        const auto f = it.find(k);
        return f != it.end() && f->is_string() ? f->get<std::string>() : std::string{};
    };
    t.id = str("id");
    t.name = str("n");
    if (const auto d = it.find("d"); d != it.end() && d->is_number()) t.durationMs = d->get<int>();
    t.album.name = str("al");
    t.album.id = str("ali");
    if (const auto e = it.find("e"); e != it.end() && e->is_boolean()) t.explicitContent = e->get<bool>();
    if (const auto r = it.find("rec"); r != it.end() && r->is_boolean()) t.recommended = r->get<bool>();
    if (const auto q = it.find("q"); q != it.end() && q->is_boolean()) t.queued = q->get<bool>();
    if (const auto a = it.find("a"); a != it.end() && a->is_array())
        for (const auto& ar : *a)
            if (ar.is_object()) t.artists.push_back({ar.value("id", ""), ar.value("n", "")});
    if (const auto im = it.find("img"); im != it.end() && im->is_array())
        for (const auto& i : *im)
            if (i.is_object()) {
                const int w = i.contains("w") && i["w"].is_number() ? i["w"].get<int>() : 0;
                t.album.images.push_back({i.value("u", ""), w, w});
            }
    return t;
}

json QueueSet::stateToJson(const std::vector<Track>& items, const std::vector<int>& order, int pos, const PlayContext& context,
                           int64_t positionMs, bool shuffle, RepeatMode repeat) {
    // A window of the play order around the slot (endless playback grows queues past kSavedItems).
    const int total = static_cast<int>(order.size());
    const int first = pos < 0 ? 0 : std::max(0, std::min(pos - kSavedBack, total - kSavedItems));
    const int last = std::min(total, first + kSavedItems);
    json j;
    j["pos"] = pos < 0 ? 0 : pos - first;
    if (pos >= 0 && pos < total) j["curId"] = items[static_cast<size_t>(order[static_cast<size_t>(pos)])].id;
    j["positionMs"] = positionMs;
    j["contextUri"] = context.uri;
    j["contextName"] = toUtf8(context.name);
    j["shuffle"] = shuffle;
    j["repeat"] = static_cast<int>(repeat);
    json list = json::array();
    for (int i = first; i < last; ++i) {
        const int item = order[static_cast<size_t>(i)];
        json t = trackToJson(items[static_cast<size_t>(item)]);
        t["o"] = item;   // its place in the item order (relative order is all that counts)
        list.push_back(std::move(t));
    }
    j["items"] = std::move(list);
    return j;
}

QueueState QueueSet::stateFromJson(const json& j) {
    QueueState s;
    if (!j.is_object()) return s;
    const auto itemsIt = j.find("items");
    if (itemsIt == j.end() || !itemsIt->is_array()) return s;
    // Play order as saved; items without a name are dropped (the slot is found again by the current song's id).
    std::vector<Track> played;
    std::vector<int64_t> ranks;
    bool ranked = true;
    for (const auto& it : *itemsIt) {
        Track t = trackFromJson(it);
        if (t.name.empty()) continue;
        const auto o = it.find("o");
        if (o != it.end() && o->is_number_integer()) ranks.push_back(o->get<int64_t>());
        else ranked = false;
        played.push_back(std::move(t));
    }
    if (played.empty()) return s;
    const int n = static_cast<int>(played.size());
    int pos = std::clamp(j.contains("pos") && j["pos"].is_number_integer() ? j["pos"].get<int>() : 0, 0, n - 1);
    if (const std::string curId = j.contains("curId") && j["curId"].is_string() ? j["curId"].get<std::string>() : "";
        !curId.empty() && played[static_cast<size_t>(pos)].id != curId) {
        for (int d = 1; d < n; ++d) {
            if (pos - d >= 0 && played[static_cast<size_t>(pos - d)].id == curId) { pos -= d; break; }
            if (pos + d < n && played[static_cast<size_t>(pos + d)].id == curId) { pos += d; break; }
        }
    }
    // The item order: by the saved ranks when every item has a distinct one, else the play order itself.
    if (ranked) {
        std::unordered_set<int64_t> distinct(ranks.begin(), ranks.end());
        ranked = static_cast<int>(distinct.size()) == n;
    }
    std::vector<int> byRank(static_cast<size_t>(n));
    std::iota(byRank.begin(), byRank.end(), 0);   // byRank[k] = the play index of the k-th item
    if (ranked)
        std::sort(byRank.begin(), byRank.end(), [&](int a, int b) { return ranks[static_cast<size_t>(a)] < ranks[static_cast<size_t>(b)]; });
    s.items.resize(static_cast<size_t>(n));
    s.order.resize(static_cast<size_t>(n));
    for (int k = 0; k < n; ++k) {
        const int slot = byRank[static_cast<size_t>(k)];
        s.order[static_cast<size_t>(slot)] = k;
        s.items[static_cast<size_t>(k)] = std::move(played[static_cast<size_t>(slot)]);
    }
    s.pos = pos;
    s.context = {j.value("contextUri", ""), toWide(j.value("contextName", ""))};
    if (const auto p = j.find("positionMs"); p != j.end() && p->is_number()) s.positionMs = std::max<int64_t>(0, p->get<int64_t>());
    if (const auto sh = j.find("shuffle"); sh != j.end() && sh->is_boolean()) s.shuffle = sh->get<bool>();
    if (const auto r = j.find("repeat"); r != j.end() && r->is_number_integer()) s.repeat = repeatOf(r->get<int>());
    return s;
}

json QueueSet::toJson() const {
    json list = json::array();
    for (int i = 0; i < size(); ++i) {
        const Entry& e = entries_[static_cast<size_t>(i)];
        json o{{"id", e.id}, {"num", e.number}, {"name", toUtf8(e.name)}};
        if (i != active_ && !e.state.empty()) o["state"] = stateToJson(e.state);
        list.push_back(std::move(o));
    }
    return {{"active", entries_[static_cast<size_t>(active_)].id}, {"nextId", nextId_}, {"list", std::move(list)}};
}

bool QueueSet::fromJson(const json& j) {
    *this = QueueSet{};
    if (!j.is_object() || !j.contains("list") || !j["list"].is_array()) return false;
    const uint64_t activeId = idOf(j, "active");
    // Never more than kMax: the active one and the first others.
    bool activeListed = false;
    for (const auto& o : j["list"])
        if (o.is_object() && idOf(o, "id") == activeId) activeListed = true;
    if (!activeListed || activeId == 0) return false;
    std::vector<Entry> entries;
    std::unordered_set<uint64_t> ids;
    std::unordered_set<int> numbers;
    uint64_t maxId = 0;
    int activeIndex = -1;
    int others = 0;
    for (const auto& o : j["list"]) {
        if (!o.is_object()) continue;
        Entry e;
        e.id = idOf(o, "id");
        if (e.id == 0 || !ids.insert(e.id).second) continue;
        const bool isActive = e.id == activeId;
        if (!isActive && ++others > kMax - 1) continue;
        e.number = o.contains("num") && o["num"].is_number_integer() ? o["num"].get<int>() : 0;
        if (e.number < 1 || numbers.contains(e.number)) e.number = 0;   // given one below
        else numbers.insert(e.number);
        e.name = trimmed(toWide(o.contains("name") && o["name"].is_string() ? o["name"].get<std::string>() : std::string{}));
        if (!isActive && o.contains("state")) {
            e.state = stateFromJson(o["state"]);
            if (!e.state.normalize()) e.state = {};
        }
        if (isActive) activeIndex = static_cast<int>(entries.size());
        maxId = std::max(maxId, e.id);
        entries.push_back(std::move(e));
    }
    if (entries.empty() || activeIndex < 0) return false;
    for (auto& e : entries)
        if (e.number == 0) {
            int n = 1;
            while (numbers.contains(n)) ++n;
            numbers.insert(n);
            e.number = n;
        }
    entries_ = std::move(entries);
    active_ = activeIndex;
    const uint64_t next = idOf(j, "nextId");
    nextId_ = std::max(next, maxId + 1);
    return true;
}

} // namespace st::player
