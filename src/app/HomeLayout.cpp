// Customize Home's layout (see HomeLayout.h): the arrangement rules, home-layout.json and the store.
#include "app/HomeLayout.h"

#include "core/Log.h"
#include "core/Paths.h"

#include <windows.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <fstream>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace st::app::homelayout {

namespace {

using json = nlohmann::json;

bool contains(const std::vector<std::string>& v, const std::string& s) { return std::find(v.begin(), v.end(), s) != v.end(); }

// `ids` (the new order of the ids on screen) with the saved ids that are not on screen put back after the id that
// preceded them in `saved` (at the front when none did), so they keep their neighbourhood.
std::vector<std::string> mergeAbsent(std::vector<std::string> ids, const std::vector<std::string>& saved) {
    std::unordered_set<std::string> have(ids.begin(), ids.end());
    for (size_t i = 0; i < saved.size(); ++i) {
        const std::string& s = saved[i];
        if (have.contains(s)) continue;
        size_t at = 0;   // after the closest earlier saved id that is in the list
        for (size_t j = i; j-- > 0;)
            if (const auto it = std::find(ids.begin(), ids.end(), saved[j]); it != ids.end()) {
                at = static_cast<size_t>(it - ids.begin()) + 1;
                break;
            }
        ids.insert(ids.begin() + static_cast<std::ptrdiff_t>(at), s);
        have.insert(s);
    }
    return ids;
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

bool knownKind(const std::string& k) { return k == "playlist" || k == "album" || k == "artist" || k == "liked" || k == "smart"; }

} // namespace

bool Layout::isHidden(const std::string& id) const { return contains(hidden, id); }

bool Layout::isPinned(const std::string& kind, const std::string& id) const {
    return std::any_of(pins.begin(), pins.end(), [&](const Pin& p) { return p.same(kind, id); });
}

std::vector<std::string> arrange(const std::vector<std::string>& natural, const Layout& l) {
    std::unordered_set<std::string> onPage(natural.begin(), natural.end());
    std::unordered_set<std::string> placed;
    std::vector<std::string> out;
    for (const auto& id : l.order)
        if (onPage.contains(id) && placed.insert(id).second) out.push_back(id);
    // Shelves the user never placed: right after the nearest natural predecessor that is already in the list.
    for (size_t i = 0; i < natural.size(); ++i) {
        const std::string& id = natural[i];
        if (placed.contains(id)) continue;
        size_t at = 0;
        for (size_t j = i; j-- > 0;)
            if (const auto it = std::find(out.begin(), out.end(), natural[j]); it != out.end()) {
                at = static_cast<size_t>(it - out.begin()) + 1;
                break;
            }
        out.insert(out.begin() + static_cast<std::ptrdiff_t>(at), id);
        placed.insert(id);
    }
    return out;
}

bool move(Layout& l, const std::vector<std::string>& shown, const std::string& id, int to) {
    const auto from = std::find(shown.begin(), shown.end(), id);
    if (from == shown.end() || shown.empty()) return false;
    std::vector<std::string> next = shown;
    const int f = static_cast<int>(from - shown.begin());
    to = std::clamp(to, 0, static_cast<int>(shown.size()) - 1);
    if (f == to) return false;   // lands where it started
    std::string moving = next[static_cast<size_t>(f)];
    next.erase(next.begin() + f);
    next.insert(next.begin() + to, std::move(moving));
    std::vector<std::string> merged = mergeAbsent(std::move(next), l.order);
    // Cap: ids that are not on screen go first (the oldest knowledge), the arranged ones always stay.
    std::unordered_set<std::string> onScreen(shown.begin(), shown.end());
    for (size_t i = 0; merged.size() > kMaxOrder && i < merged.size();) {
        if (!onScreen.contains(merged[i])) merged.erase(merged.begin() + static_cast<std::ptrdiff_t>(i));
        else ++i;
    }
    const bool changed = merged != l.order;
    l.order = std::move(merged);
    return changed;
}

bool setHidden(Layout& l, const std::string& id, bool hide) {
    if (id.empty() || l.isHidden(id) == hide) return false;
    if (hide) {
        l.hidden.push_back(id);
        if (l.hidden.size() > kMaxHidden) l.hidden.erase(l.hidden.begin());
    } else {
        std::erase(l.hidden, id);
    }
    return true;
}

bool pin(Layout& l, Pin p) {
    if (!knownKind(p.kind) || (p.id.empty() && p.kind != "liked") || l.isPinned(p.kind, p.id)) return false;
    if (l.pins.size() >= kMaxPins) return false;
    l.pins.insert(l.pins.begin(), std::move(p));
    return true;
}

bool unpin(Layout& l, const std::string& kind, const std::string& id) {
    const size_t before = l.pins.size();
    std::erase_if(l.pins, [&](const Pin& p) { return p.same(kind, id); });
    return l.pins.size() != before;
}

void reset(Layout& l) {
    l.order.clear();
    l.hidden.clear();
}

std::string toJson(const Layout& l) {
    json pins = json::array();
    for (const auto& p : l.pins)
        pins.push_back({{"k", p.kind}, {"id", p.id}, {"n", p.name}, {"s", p.subtitle}, {"img", p.image}, {"t", p.at}});
    const json j = {{"version", 1}, {"order", l.order}, {"hidden", l.hidden}, {"pins", std::move(pins)}};
    return j.dump(-1, ' ', false, json::error_handler_t::replace);
}

Layout fromJson(const std::string& text, bool* damaged) {
    Layout l;
    bool bad = false;
    const json j = json::parse(text, nullptr, false);
    if (!j.is_object()) {
        bad = true;
    } else {
        auto readIds = [&](const char* key, std::vector<std::string>& out, size_t cap) {
            const auto it = j.find(key);
            if (it == j.end()) return;
            if (!it->is_array()) {
                bad = true;
                return;
            }
            std::unordered_set<std::string> seen;
            for (const auto& v : *it) {
                if (!v.is_string() || v.get_ref<const std::string&>().empty()) {
                    bad = true;
                    continue;
                }
                if (seen.insert(v.get<std::string>()).second && out.size() < cap) out.push_back(v.get<std::string>());
            }
        };
        readIds("order", l.order, kMaxOrder);
        readIds("hidden", l.hidden, kMaxHidden);
        if (const auto it = j.find("pins"); it != j.end()) {
            if (!it->is_array()) {
                bad = true;
            } else {
                for (const auto& o : *it) {
                    if (!o.is_object()) {
                        bad = true;
                        continue;
                    }
                    Pin p{str(o, "k"), str(o, "id"), str(o, "n"), str(o, "s"), str(o, "img"), num(o, "t")};
                    if (!knownKind(p.kind) || (p.id.empty() && p.kind != "liked")) {
                        bad = true;   // a kind of a newer version: left out (and the file kept as .bad)
                        continue;
                    }
                    if (!l.isPinned(p.kind, p.id) && l.pins.size() < kMaxPins) l.pins.push_back(std::move(p));
                }
            }
        }
    }
    if (damaged) *damaged = bad;
    return l;
}

Layout load(const std::filesystem::path& file) {
    std::ifstream f(file, std::ios::binary);
    if (!f) return {};
    std::stringstream ss;
    ss << f.rdbuf();
    bool damaged = false;
    Layout l = fromJson(ss.str(), &damaged);
    if (damaged) {   // kept for the user (and a newer version's data) before the next save replaces it
        std::error_code ec;
        auto bad = file;
        bad += L".bad";
        std::filesystem::copy_file(file, bad, std::filesystem::copy_options::overwrite_existing, ec);
        ST_LOG_WARN("home", "home-layout.json is damaged: kept as home-layout.json.bad");
    }
    return l;
}

bool save(const Layout& l, const std::filesystem::path& file) {
    const std::string data = toJson(l);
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
    if (!MoveFileExW(tmp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        std::filesystem::remove(tmp, ec);
        return false;
    }
    return true;
}

// ---- Store ----------------------------------------------------------------------------------------------------------

namespace {

struct Store {
    std::filesystem::path file;
    Layout layout;
    bool loaded = false;
    uint64_t revision = 1;
    std::vector<std::pair<std::weak_ptr<const void>, std::function<void()>>> listeners;
};

Store& store() {
    static Store s;
    return s;
}

void ensureLoaded() {
    auto& s = store();
    if (s.loaded) return;
    if (s.file.empty()) s.file = paths::appData() / L"home-layout.json";
    s.layout = load(s.file);
    s.loaded = true;
}

void notify() {
    auto& l = store().listeners;
    std::erase_if(l, [](const auto& e) { return e.first.expired(); });
    auto ls = l;   // a listener may subscribe another one
    for (auto& [owner, fn] : ls)
        if (!owner.expired() && fn) fn();
}

} // namespace

const Layout& current() {
    ensureLoaded();
    return store().layout;
}

void update(const std::function<void(Layout&)>& change) {
    ensureLoaded();
    auto& s = store();
    change(s.layout);
    ++s.revision;
    if (!save(s.layout, s.file)) ST_LOG_WARN("home", "could not write home-layout.json");
    notify();
}

void setStoreFile(const std::filesystem::path& file) {
    auto& s = store();
    if (s.loaded && s.file == file) return;
    s.file = file;
    s.layout = load(file);
    s.loaded = true;
    ++s.revision;
    notify();
}

uint64_t revision() { return store().revision; }

void subscribe(std::weak_ptr<const void> owner, std::function<void()> fn) {
    if (fn) store().listeners.emplace_back(std::move(owner), std::move(fn));
}

} // namespace st::app::homelayout
