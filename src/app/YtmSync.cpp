#include "app/YtmSync.h"

#include "core/Dispatcher.h"
#include "core/I18n.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/SafeFile.h"
#include "core/Utf.h"

#include <YoutubeExplode/Common/Cancellation.hpp>

#include <algorithm>
#include <chrono>
#include <thread>
#include <unordered_map>

namespace st::app {

using json = nlohmann::json;
using CT = YoutubeExplode::CancellationToken;
using CTS = YoutubeExplode::CancellationTokenSource;

namespace {

constexpr const char* kTag = "ytmsync";
constexpr int kMaxRetries = 2;          // network failures of one request before the queue stops
constexpr int kMaxReadBackPages = 20;   // a created playlist's rows (it holds at most kBatch of them then)

std::string jstr(const json& o, const char* key) {
    if (!o.is_object()) return {};
    const auto it = o.find(key);
    return it != o.end() && it->is_string() ? it->get<std::string>() : std::string{};
}

const json* findKey(const json& j, std::string_view key, int depth = 0) {
    if (depth > 32) return nullptr;
    if (j.is_object()) {
        for (auto it = j.begin(); it != j.end(); ++it) {
            if (it.key() == key) return &*it;
            if (const json* f = findKey(*it, key, depth + 1)) return f;
        }
    } else if (j.is_array()) {
        for (const auto& e : j)
            if (const json* f = findKey(e, key, depth + 1)) return f;
    }
    return nullptr;
}

// Every musicResponsiveListItemRenderer under `j` (the rows of a playlist page), in order.
void collectRows(const json& j, std::vector<ytms::Item>& out, int depth = 0) {
    if (depth > 32) return;
    if (j.is_object()) {
        for (auto it = j.begin(); it != j.end(); ++it) {
            if (it.key() == "musicResponsiveListItemRenderer" && it->is_object()) {
                if (const auto d = it->find("playlistItemData"); d != it->end() && d->is_object()) {
                    ytms::Item item{jstr(*d, "videoId"), jstr(*d, "playlistSetVideoId")};
                    if (!item.videoId.empty()) out.push_back(std::move(item));
                }
                continue;
            }
            collectRows(*it, out, depth + 1);
        }
    } else if (j.is_array()) {
        for (const auto& e : j) collectRows(e, out, depth + 1);
    }
}

bool contains(const std::vector<std::string>& v, const std::string& x) { return std::find(v.begin(), v.end(), x) != v.end(); }

std::vector<std::string> strings(const json& j, const char* key) {
    std::vector<std::string> out;
    if (!j.is_object()) return out;
    const auto it = j.find(key);
    if (it == j.end() || !it->is_array()) return out;
    for (const auto& s : *it)
        if (s.is_string() && !s.get<std::string>().empty()) out.push_back(s.get<std::string>());
    return out;
}

std::vector<ytms::Item> itemsOf(const json& j, const char* key) {
    std::vector<ytms::Item> out;
    if (!j.is_object()) return out;
    const auto it = j.find(key);
    if (it == j.end() || !it->is_array()) return out;
    for (const auto& pair : *it)
        if (pair.is_array() && pair.size() == 2 && pair[0].is_string() && pair[1].is_string() && !pair[0].get<std::string>().empty())
            out.push_back({pair[0].get<std::string>(), pair[1].get<std::string>()});
    return out;
}

int64_t int64Of(const json& j, const char* key) {
    if (!j.is_object()) return 0;
    const auto it = j.find(key);
    return it != j.end() && it->is_number_integer() ? it->get<int64_t>() : 0;
}

const char* opName(ytms::OpKind k) {
    switch (k) {
    case ytms::OpKind::Like: return "like";
    case ytms::OpKind::Unlike: return "unlike";
    case ytms::OpKind::Create: return "create";
    case ytms::OpKind::Add: return "add";
    case ytms::OpKind::Remove: return "remove";
    }
    return "?";
}

// Worker thread: a pause the sync's token ends early (the exit doesn't wait it out).
void pauseFor(int ms, const CT& ct) {
    for (int left = ms; left > 0 && !ct.isCancellationRequested(); left -= 50)
        std::this_thread::sleep_for(std::chrono::milliseconds(std::min(left, 50)));
    ct.throwIfCancellationRequested();
}

// ---- Requests (worker threads) ----------------------------------------------------------------------------------------

struct Answer {
    ytms::Stop stop = ytms::Stop::None;
    bool retry = false;          // no answer / a server error: may pass
    std::string detail;          // for the log ("like/like: HTTP 429"); never a header or a cookie
    json body;
    std::vector<std::string> setCookies;
    bool ok() const { return stop == ytms::Stop::None && !retry; }
};

Answer ask(const std::string& base, const std::string& endpoint, json body, const ytmh::Cookies& jar, int64_t now,
           const CT& ct, const std::string& query = {}) {
    Answer a;
    try {
        const auto r = ytmh::post(base, endpoint, std::move(body), jar, now, query, ct);
        for (auto& v : r.headerValues("Set-Cookie")) a.setCookies.push_back(std::move(v));
        const int status = r.statusCode;
        const std::string http = endpoint + ": HTTP " + std::to_string(status);
        if (status == 401) a.stop = ytms::Stop::SignedOut;
        else if (status == 403) a.stop = ytms::Stop::Forbidden;
        else if (status == 429) a.stop = ytms::Stop::RateLimited;
        else if (status == 0 || status >= 500) a.retry = true;
        else if (!r.isSuccessStatusCode()) a.stop = ytms::Stop::Unexpected;
        if (!a.ok()) {
            a.detail = http;
            return a;
        }
        a.body = json::parse(r.body, nullptr, false);
        if (a.body.is_discarded() || !a.body.is_object()) {
            a.stop = ytms::Stop::Unexpected;
            a.detail = endpoint + ": not JSON";
            a.body = json();
        } else if (ytmh::loggedOut(a.body)) {
            a.stop = ytms::Stop::SignedOut;
            a.detail = endpoint + ": logged out";
        }
    } catch (const std::exception& e) {
        if (ct.isCancellationRequested()) throw;
        a.retry = true;
        a.detail = endpoint + ": " + e.what();
    }
    return a;
}

struct Rows {
    std::vector<ytms::Item> items;
    bool complete = false;   // every page read
    Answer failed;           // what stopped the reading (ok() = nothing did)
    std::vector<std::string> setCookies;
};

// The rows of a playlist page and its continuations (browse "VL<id>"), paceMs apart, at most maxPages.
Rows readPlaylist(const std::string& base, const ytmh::Cookies& jar, const std::string& browseId, int64_t now, int paceMs,
                  int maxPages, const CT& ct) {
    Rows out;
    Answer a = ask(base, "browse", {{"browseId", browseId}}, jar, now, ct);
    for (int page = 0;; ++page) {
        for (auto& c : a.setCookies) out.setCookies.push_back(std::move(c));
        a.setCookies.clear();
        if (!a.ok()) {
            out.failed = std::move(a);
            return out;
        }
        ytms::Page p = ytms::playlistPageFrom(a.body);
        for (auto& it : p.items) out.items.push_back(std::move(it));
        if (p.continuation.empty()) {
            out.complete = true;
            return out;
        }
        if (page + 1 >= maxPages) return out;
        pauseFor(paceMs, ct);
        a = p.continuationInUrl ? ask(base, "browse", json::object(), jar, now, ct, ytms::continuationQuery(p.continuation))
                                : ask(base, "browse", {{"continuation", p.continuation}}, jar, now, ct);
    }
}

// The rows of `videos` among `rows`: each video takes the first row of it not taken yet; one with no row gets "" (in the
// list, but not ShadeTube's to remove).
std::vector<ytms::Item> rowsFor(const std::vector<std::string>& videos, const std::vector<ytms::Item>& rows) {
    std::vector<ytms::Item> out;
    std::vector<char> taken(rows.size(), 0);
    for (const auto& v : videos) {
        ytms::Item item{v, {}};
        for (size_t i = 0; i < rows.size(); ++i)
            if (!taken[i] && rows[i].videoId == v && !rows[i].setVideoId.empty()) {
                taken[i] = 1;
                item.setVideoId = rows[i].setVideoId;
                break;
            }
        out.push_back(std::move(item));
    }
    return out;
}

} // namespace

struct YtmSync::Outcome {
    ytms::Stop stop = ytms::Stop::None;
    bool retry = false;
    std::string detail;
    std::string playlistId;              // Create
    std::vector<ytms::Item> items;       // Create / Add: the rows made
    std::unordered_set<std::string> liked;   // reading the liked videos
    bool complete = false;
    std::vector<std::string> setCookies;
};

namespace {

using Outcome = YtmSync::Outcome;

void take(Outcome& o, Answer& a) {
    for (auto& c : a.setCookies) o.setCookies.push_back(std::move(c));
    a.setCookies.clear();
    if (a.ok()) return;
    o.stop = a.stop;
    o.retry = a.retry;
    o.detail = a.detail;
}

// One queued write. `playlistId`: the list's (Add / Remove).
Outcome execute(const std::string& base, const ytmh::Cookies& jar, const ytms::Op& op, const std::string& playlistId,
                const std::string& description, int64_t now, int paceMs, const CT& ct) {
    Outcome o;
    switch (op.kind) {
    case ytms::OpKind::Like:
    case ytms::OpKind::Unlike: {
        Answer a = ask(base, op.kind == ytms::OpKind::Like ? "like/like" : "like/removelike",
                       {{"target", {{"videoId", op.videos.at(0)}}}}, jar, now, ct);
        take(o, a);
        return o;
    }
    case ytms::OpKind::Create: {
        Answer a = ask(base, "playlist/create",
                       {{"title", op.name}, {"description", description}, {"privacyStatus", "PRIVATE"}, {"videoIds", op.videos}},
                       jar, now, ct);
        take(o, a);
        if (!a.ok()) return o;
        o.playlistId = ytms::playlistIdFrom(a.body);
        if (o.playlistId.empty()) {
            o.stop = ytms::Stop::Unexpected;
            o.detail = "playlist/create: no playlistId";
            return o;
        }
        // The answer names no rows: they are read back (all of them are ShadeTube's: the list is a second old). A read
        // that fails leaves them unknown (never removed); the playlist is recorded either way.
        pauseFor(paceMs, ct);
        Rows rows = readPlaylist(base, jar, "VL" + o.playlistId, now, paceMs, kMaxReadBackPages, ct);
        for (auto& c : rows.setCookies) o.setCookies.push_back(std::move(c));
        if (!rows.failed.ok()) ST_LOG_WARN(kTag, "created {}, its rows not read back: {}", o.playlistId, rows.failed.detail);
        o.items = rowsFor(op.videos, rows.items);
        return o;
    }
    case ytms::OpKind::Add:
    case ytms::OpKind::Remove: {
        json actions = json::array();
        if (op.kind == ytms::OpKind::Add)
            for (const auto& v : op.videos)
                actions.push_back({{"action", "ACTION_ADD_VIDEO"}, {"addedVideoId", v}, {"dedupeOption", "DEDUPE_OPTION_SKIP"}});
        else
            for (const auto& it : op.items)
                actions.push_back({{"action", "ACTION_REMOVE_VIDEO"}, {"removedVideoId", it.videoId}, {"setVideoId", it.setVideoId}});
        Answer a = ask(base, "browse/edit_playlist", {{"playlistId", playlistId}, {"actions", std::move(actions)}}, jar, now, ct);
        take(o, a);
        if (!a.ok()) return o;
        if (!ytms::editSucceeded(a.body)) {
            o.stop = ytms::Stop::Unexpected;
            o.detail = "edit_playlist: status " + (jstr(a.body, "status").empty() ? std::string("missing") : jstr(a.body, "status"));
            return o;
        }
        // A video the list held already (the dedupe skipped it) or one the answer doesn't name: in the list, not ours.
        if (op.kind == ytms::OpKind::Add) o.items = rowsFor(op.videos, ytms::addedItemsFrom(a.body));
        return o;
    }
    }
    return o;
}

Outcome readLiked(const std::string& base, const ytmh::Cookies& jar, int64_t now, int paceMs, const CT& ct) {
    Outcome o;
    Rows rows = readPlaylist(base, jar, "VLLM", now, paceMs, YtmSync::kMaxLikedPages, ct);
    o.setCookies = std::move(rows.setCookies);
    take(o, rows.failed);
    for (auto& it : rows.items) o.liked.insert(std::move(it.videoId));
    o.complete = rows.complete;
    return o;
}

} // namespace

// ---- Ledger, ops, plan -------------------------------------------------------------------------------------------------

namespace ytms {

Like* Ledger::like(const std::string& videoId) {
    for (auto& l : likes)
        if (l.videoId == videoId) return &l;
    return nullptr;
}
const Like* Ledger::like(const std::string& videoId) const { return const_cast<Ledger*>(this)->like(videoId); }
List* Ledger::list(const std::string& key) {
    for (auto& l : lists)
        if (l.key == key) return &l;
    return nullptr;
}
const List* Ledger::list(const std::string& key) const { return const_cast<Ledger*>(this)->list(key); }

int Op::songs() const {
    switch (kind) {
    case OpKind::Like:
    case OpKind::Unlike: return 1;
    case OpKind::Create:
    case OpKind::Add: return static_cast<int>(videos.size());
    case OpKind::Remove: return static_cast<int>(items.size());
    }
    return 0;
}

Plan plan(const Desired& d, const Ledger& l, const std::unordered_set<std::string>& likedOnYtm) {
    Plan p;
    p.unmatched = d.unmatched;
    p.unsettled = d.unsettled;
    std::vector<Op> likes, removes, unlikes;

    for (const auto& w : d.lists) {
        if (!w.listed || w.key.empty()) continue;
        const List* led = l.list(w.key);
        std::unordered_set<std::string> have, want;
        if (led)
            for (const auto& it : led->items) have.insert(it.videoId);
        std::vector<std::string> fresh;   // to add, in the list's order
        for (const auto& v : w.videos)
            if (!v.empty() && want.insert(v).second && !have.contains(v)) fresh.push_back(v);
        size_t at = 0;
        if (!led) {
            if (fresh.empty()) continue;   // an empty list is created once it has a song
            Op c{OpKind::Create, w.key, w.name.empty() ? std::string("ShadeTube") : w.name, {}, {}};
            for (; at < fresh.size() && c.videos.size() < kBatch; ++at) c.videos.push_back(fresh[at]);
            p.adds += static_cast<int>(c.videos.size());
            ++p.creates;
            p.ops.push_back(std::move(c));
        }
        while (at < fresh.size()) {
            Op a{OpKind::Add, w.key, {}, {}, {}};
            for (; at < fresh.size() && a.videos.size() < kBatch; ++at) a.videos.push_back(fresh[at]);
            p.adds += static_cast<int>(a.videos.size());
            p.ops.push_back(std::move(a));
        }
        // Removals only from a complete listing that still holds songs (an empty one never removes anything).
        if (!led || !w.complete || want.empty()) continue;
        Op r{OpKind::Remove, w.key, {}, {}, {}};
        for (const auto& it : led->items) {
            if (want.contains(it.videoId)) continue;
            if (it.setVideoId.empty()) {
                p.forgets.emplace_back(w.key, it.videoId);   // not ours to remove: only forgotten
                continue;
            }
            r.items.push_back(it);
            ++p.removes;
            if (r.items.size() == kBatch) {
                removes.push_back(std::move(r));
                r = Op{OpKind::Remove, w.key, {}, {}, {}};
            }
        }
        if (!r.items.empty()) removes.push_back(std::move(r));
    }

    if (d.liked && d.liked->listed && !d.liked->key.empty()) {
        const Wanted& w = *d.liked;
        const std::string& src = w.key;
        std::unordered_set<std::string> want;
        for (const auto& v : w.videos) {
            if (v.empty() || !want.insert(v).second) continue;
            if (const Like* e = l.like(v)) {
                if (!contains(e->sources, src)) p.claims.emplace_back(v, src);
                continue;
            }
            if (likedOnYtm.contains(v)) {   // the user's own like: left alone, never ShadeTube's
                ++p.alreadyLiked;
                continue;
            }
            likes.push_back(Op{OpKind::Like, src, {}, {v}, {}});
            ++p.likes;
        }
        if (w.complete && !want.empty())
            for (const auto& e : l.likes) {
                if (!contains(e.sources, src) || want.contains(e.videoId)) continue;
                if (e.sources.size() > 1) {
                    p.releases.emplace_back(e.videoId, src);   // another liked source still wants it
                } else {
                    unlikes.push_back(Op{OpKind::Unlike, src, {}, {e.videoId}, {}});
                    ++p.unlikes;
                }
            }
    }
    for (auto& o : likes) p.ops.push_back(std::move(o));
    for (auto& o : removes) p.ops.push_back(std::move(o));
    for (auto& o : unlikes) p.ops.push_back(std::move(o));
    return p;
}

void applyLocal(Ledger& l, const Plan& p) {
    for (const auto& [v, src] : p.claims)
        if (Like* e = l.like(v); e && !contains(e->sources, src)) e->sources.push_back(src);
    for (const auto& [v, src] : p.releases)
        if (Like* e = l.like(v)) std::erase(e->sources, src);
    std::erase_if(l.likes, [](const Like& e) { return e.sources.empty(); });
    for (const auto& [key, v] : p.forgets)
        if (List* list = l.list(key))
            std::erase_if(list->items, [&](const Item& it) { return it.videoId == v && it.setVideoId.empty(); });
}

json toJson(const Ledger& l) {
    json likes = json::array();
    for (const auto& e : l.likes) likes.push_back({{"v", e.videoId}, {"src", e.sources}, {"at", e.at}});
    json lists = json::array();
    for (const auto& list : l.lists) {
        json items = json::array();
        for (const auto& it : list.items) items.push_back(json::array({it.videoId, it.setVideoId}));
        lists.push_back({{"key", list.key}, {"pid", list.playlistId}, {"name", list.name}, {"at", list.createdAt}, {"items", std::move(items)}});
    }
    return {{"likes", std::move(likes)}, {"lists", std::move(lists)}};
}

Ledger ledgerFromJson(const json& j) {
    Ledger l;
    if (!j.is_object()) return l;
    if (const auto it = j.find("likes"); it != j.end() && it->is_array())
        for (const auto& e : *it) {
            Like like{jstr(e, "v"), strings(e, "src"), int64Of(e, "at")};
            if (!like.videoId.empty() && !like.sources.empty() && !l.like(like.videoId)) l.likes.push_back(std::move(like));
        }
    if (const auto it = j.find("lists"); it != j.end() && it->is_array())
        for (const auto& e : *it) {
            List list{jstr(e, "key"), jstr(e, "pid"), jstr(e, "name"), itemsOf(e, "items"), int64Of(e, "at")};
            if (!list.key.empty() && !list.playlistId.empty() && !l.list(list.key)) l.lists.push_back(std::move(list));
        }
    return l;
}

json toJson(const Op& op) {
    json items = json::array();
    for (const auto& it : op.items) items.push_back(json::array({it.videoId, it.setVideoId}));
    return {{"k", opName(op.kind)}, {"key", op.key}, {"name", op.name}, {"v", op.videos}, {"i", std::move(items)}};
}

std::optional<Op> opFromJson(const json& j) {
    Op op;
    const std::string k = jstr(j, "k");
    if (k == "like") op.kind = OpKind::Like;
    else if (k == "unlike") op.kind = OpKind::Unlike;
    else if (k == "create") op.kind = OpKind::Create;
    else if (k == "add") op.kind = OpKind::Add;
    else if (k == "remove") op.kind = OpKind::Remove;
    else return std::nullopt;
    op.key = jstr(j, "key");
    op.name = jstr(j, "name");
    op.videos = strings(j, "v");
    op.items = itemsOf(j, "i");
    if (op.key.empty() || op.songs() <= 0) return std::nullopt;
    if ((op.kind == OpKind::Like || op.kind == OpKind::Unlike) && op.videos.size() != 1) return std::nullopt;
    if (op.videos.size() > kBatch || op.items.size() > kBatch) return std::nullopt;
    if (op.kind == OpKind::Remove && std::any_of(op.items.begin(), op.items.end(), [](const Item& it) { return it.setVideoId.empty(); }))
        return std::nullopt;
    return op;
}

std::string playlistIdFrom(const json& createAnswer) { return jstr(createAnswer, "playlistId"); }

bool editSucceeded(const json& editAnswer) { return jstr(editAnswer, "status") == "STATUS_SUCCEEDED"; }

std::vector<Item> addedItemsFrom(const json& editAnswer) {
    std::vector<Item> out;
    if (!editAnswer.is_object()) return out;
    const auto results = editAnswer.find("playlistEditResults");
    if (results == editAnswer.end() || !results->is_array()) return out;
    for (const auto& r : *results) {
        if (!r.is_object()) continue;
        const auto d = r.find("playlistEditVideoAddedResultData");
        if (d == r.end() || !d->is_object()) continue;
        Item it{jstr(*d, "videoId"), jstr(*d, "setVideoId")};
        if (!it.videoId.empty() && !it.setVideoId.empty()) out.push_back(std::move(it));
    }
    return out;
}

Page playlistPageFrom(const json& answer) {
    Page p;
    if (!answer.is_object()) return p;
    // The playlist's own shelf (first page), its continuation (old style), or the appended rows (new style): only its
    // continuation is followed, never another shelf's (the suggestions under a playlist).
    const json* node = nullptr;
    for (const char* key : {"musicPlaylistShelfRenderer", "musicPlaylistShelfContinuation", "appendContinuationItemsAction"})
        if ((node = findKey(answer, key))) break;
    collectRows(node ? *node : answer, p.items);
    if (!node) return p;
    if (const json* c = findKey(*node, "continuationCommand")) {
        p.continuation = jstr(*c, "token");
        p.continuationInUrl = false;
    }
    if (p.continuation.empty())
        if (const json* c = findKey(*node, "nextContinuationData")) {
            p.continuation = jstr(*c, "continuation");
            p.continuationInUrl = true;
        }
    return p;
}

std::string continuationQuery(const std::string& token) {
    // The tokens come percent-encoded already ("...%3D%3D"): only what is not URL-safe is encoded (as ytmusic does).
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string t;
    for (const unsigned char c : token) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' ||
            c == '~' || c == '%') {
            t += static_cast<char>(c);
        } else {
            t += '%';
            t += kHex[c >> 4];
            t += kHex[c & 15];
        }
    }
    return "ctoken=" + t + "&continuation=" + t + "&type=next";
}

const char* stopName(Stop s) {
    switch (s) {
    case Stop::None: return "";
    case Stop::User: return "user";
    case Stop::SignedOut: return "signedOut";
    case Stop::Forbidden: return "forbidden";
    case Stop::RateLimited: return "rateLimited";
    case Stop::Network: return "network";
    case Stop::Unexpected: return "unexpected";
    }
    return "";
}

Stop stopFromName(const std::string& s) {
    for (Stop x : {Stop::User, Stop::SignedOut, Stop::Forbidden, Stop::RateLimited, Stop::Network, Stop::Unexpected})
        if (s == stopName(x)) return x;
    return Stop::None;
}

} // namespace ytms

// ---- The engine ---------------------------------------------------------------------------------------------------------

YtmSync::YtmSync(std::filesystem::path stateFile)
    : base(ytmh::defaultBase()), file_(std::move(stateFile)), cts_(std::make_shared<CTS>()) {
    if (file_.empty()) file_ = paths::appData() / L"ytmsync.json";
}

YtmSync::~YtmSync() {
    cts_->cancel();
    if (timer_) Dispatcher::cancelDelayed(timer_);
}

int64_t YtmSync::now() const {
    if (clock) return clock();
    using namespace std::chrono;
    return duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
}

void YtmSync::subscribe(Lifetime::Ref owner, std::function<void()> fn) { listeners_.emplace_back(std::move(owner), std::move(fn)); }

void YtmSync::changed() {
    std::erase_if(listeners_, [](const auto& l) { return l.first.expired(); });
    auto ls = listeners_;   // a listener may subscribe others
    for (auto& [owner, fn] : ls)
        if (!owner.expired() && fn) fn();
}

void YtmSync::setPhase(Phase p) {
    phase_ = p;
    changed();
}

int YtmSync::queuedSongs() const {
    int n = 0;
    for (const auto& op : queue_) n += op.songs();
    return n;
}

void YtmSync::load() {
    const auto loaded = safefile::readJson(file_);
    if (!loaded) return;
    const json& j = *loaded;
    liked_ = j.value("liked", false);
    // A Spotify playlist a version before 0.18 picked ("spotify:playlist:"): no pass can list it any more, so it is no
    // longer picked and its queued list writes are dropped. Its playlist stays on YouTube Music, as when a list is
    // turned off.
    auto spotifyList = [](const std::string& key) { return key.rfind("spotify:", 0) == 0; };
    if (const auto it = j.find("lists"); it != j.end() && it->is_array())
        for (const auto& e : *it)
            if (const std::string key = jstr(e, "key"); !key.empty() && !spotifyList(key) && !listPicked(key))
                lists_.emplace_back(key, jstr(e, "name"));
    account_ = jstr(j, "account");
    confirmed_ = j.value("confirmed", false);
    if (const auto it = j.find("ledger"); it != j.end()) ledger_ = ytms::ledgerFromJson(*it);
    if (const auto it = j.find("likedOnYtm"); it != j.end() && it->is_object()) {
        likedReadAt_ = int64Of(*it, "at");
        for (auto& v : strings(*it, "v")) likedOnYtm_.insert(std::move(v));
    }
    if (const auto it = j.find("queue"); it != j.end() && it->is_array())
        for (const auto& e : *it)
            if (auto op = ytms::opFromJson(e))
                if (op->kind == ytms::OpKind::Like || op->kind == ytms::OpKind::Unlike || !spotifyList(op->key))
                    queue_.push_back(std::move(*op));
    stop_ = ytms::stopFromName(jstr(j, "stop"));
    stopDetail_ = jstr(j, "stopDetail");
    lastSync_ = int64Of(j, "lastSync");
    if (const auto it = j.find("progress"); it != j.end() && it->is_array() && it->size() == 2 && (*it)[0].is_number_integer() &&
                                            (*it)[1].is_number_integer()) {
        done_ = (*it)[0].get<int>();
        total_ = (*it)[1].get<int>();
    }
    // A rate limit or an outage has passed by the next start: the queue goes on by itself then. The others wait (a new
    // sign-in, the user's "Sürdür").
    if (stop_ == ytms::Stop::RateLimited || stop_ == ytms::Stop::Network) {
        stop_ = ytms::Stop::None;
        stopDetail_.clear();
    }
    if (queue_.empty()) done_ = total_ = 0;
    phase_ = !active() ? Phase::Off : stop_ != ytms::Stop::None ? Phase::Stopped : Phase::Idle;
    ST_LOG_INFO(kTag, "loaded: liked {}, {} list(s); ledger {} like(s), {} list(s); {} queued{}", liked_ ? "on" : "off", lists_.size(),
                ledger_.likes.size(), ledger_.lists.size(), queue_.size(),
                stop_ != ytms::Stop::None ? std::string(" (stopped: ") + ytms::stopName(stop_) + ")" : std::string{});
}

void YtmSync::save(bool now) {
    json lists = json::array();
    for (const auto& [key, name] : lists_) lists.push_back({{"key", key}, {"name", name}});
    json queue = json::array();
    for (const auto& op : queue_) queue.push_back(ytms::toJson(op));
    std::vector<std::string> liked(likedOnYtm_.begin(), likedOnYtm_.end());
    std::sort(liked.begin(), liked.end());
    const json j = {{"v", 1},
                    {"liked", liked_},
                    {"lists", std::move(lists)},
                    {"account", account_},
                    {"confirmed", confirmed_},
                    {"ledger", ytms::toJson(ledger_)},
                    {"likedOnYtm", {{"at", likedReadAt_}, {"v", std::move(liked)}}},
                    {"queue", std::move(queue)},
                    {"progress", json::array({done_, total_})},
                    {"stop", ytms::stopName(stop_)},
                    {"stopDetail", stopDetail_},
                    {"lastSync", lastSync_}};
    auto text = std::make_shared<std::string>(j.dump(-1, ' ', false, json::error_handler_t::replace));
    const uint64_t ticket = safefile::ticket();
    auto write = [file = file_, text, ticket] {
        if (!safefile::write(file, *text, {.ticket = ticket})) ST_LOG_WARN(kTag, "could not save ytmsync.json");
    };
    if (now) write();
    else background(Priority::Low, std::move(write));
}

bool YtmSync::listPicked(const std::string& key) const {
    return std::any_of(lists_.begin(), lists_.end(), [&](const auto& l) { return l.first == key; });
}

void YtmSync::dropQueued(const std::function<bool(const ytms::Op&)>& which) {
    if (queue_.empty()) return;
    // The op on its way stays: its answer is still recorded in the ledger.
    const auto from = busy_ && phase_ == Phase::Sending ? queue_.begin() + 1 : queue_.begin();
    queue_.erase(std::remove_if(from, queue_.end(), which), queue_.end());
}

void YtmSync::setLikedOn(bool on) {
    if (liked_ == on) return;
    liked_ = on;
    // Off: nothing more is liked (what was sent stays; turning it off never unlikes).
    if (!on) dropQueued([](const ytms::Op& op) { return op.kind == ytms::OpKind::Like || op.kind == ytms::OpKind::Unlike; });
    pending_.reset();
    ST_LOG_INFO(kTag, "Liked Songs sync {}", on ? "on" : "off");
    save();
    if (!active() && queue_.empty() && phase_ != Phase::Sending) setPhase(Phase::Off);
    else changed();
    syncSoon(1500, true);
}

void YtmSync::setListPicked(const std::string& key, const std::string& name, bool on) {
    if (key.empty() || listPicked(key) == on) return;
    if (on) {
        lists_.emplace_back(key, name);
    } else {
        std::erase_if(lists_, [&](const auto& l) { return l.first == key; });
        // Its playlist and what is in it stay on YouTube Music (and in the ledger, for a later pick).
        dropQueued([&](const ytms::Op& op) { return op.kind != ytms::OpKind::Like && op.kind != ytms::OpKind::Unlike && op.key == key; });
    }
    pending_.reset();
    ST_LOG_INFO(kTag, "list {} {}", key, on ? "picked" : "no longer synced");
    save();
    if (!active() && queue_.empty() && phase_ != Phase::Sending) setPhase(Phase::Off);
    else changed();
    syncSoon(1500, true);
}

void YtmSync::syncSoon(int delayMs, bool userAsked) {
    if (quitting_) return;
    if (timer_) Dispatcher::cancelDelayed(timer_);
    timerAsked_ = timerAsked_ || userAsked;
    timer_ = Dispatcher::postDelayed(std::chrono::milliseconds(std::max(0, delayMs)), [this, ref = life_.ref()] {
        if (ref.expired()) return;
        timer_ = 0;
        const bool asked = timerAsked_;
        timerAsked_ = false;
        runPass(asked);
    });
}

void YtmSync::syncNow() {
    if (phase_ == Phase::Stopped) return resume();
    runPass(true);
}

bool YtmSync::checkAccount(const Session& s) {
    if (account_ == s.account) return true;
    const bool reset = !account_.empty();
    if (reset) {
        // Another YouTube Music account: the ledger was about the old one and must never act on this one.
        ST_LOG_WARN(kTag, "another YouTube Music account is signed in: a new ledger ({} like(s), {} list(s) left with the old one)",
                    ledger_.likes.size(), ledger_.lists.size());
        ledger_ = {};
        likedOnYtm_.clear();
        likedReadAt_ = 0;
        queue_.clear();
        pending_.reset();
        confirmed_ = false;
        stop_ = ytms::Stop::None;
        stopDetail_.clear();
        done_ = total_ = 0;
        ++gen_;
    }
    account_ = s.account;
    save();
    return !reset;
}

void YtmSync::runPass(bool userAsked) {
    if (quitting_) return;
    if (busy_ || phase_ == Phase::Preparing || phase_ == Phase::Reading || phase_ == Phase::Sending) {
        again_ = true;   // after this one
        againAsked_ = againAsked_ || userAsked;
        return;
    }
    if (!active() && queue_.empty()) {
        pending_.reset();
        if (phase_ != Phase::Off) setPhase(Phase::Off);
        return;
    }
    if (phase_ == Phase::Stopped) return;   // waits for "Sürdür" (resume(); tick() after a new sign-in)
    lastPassAt_ = now();
    if (privateSession && privateSession()) return setPhase(Phase::Waiting);
    auto s = session ? session() : std::nullopt;
    if (!s || s->jar.empty()) return setPhase(Phase::Waiting);
    const bool sameAccount = checkAccount(*s);
    ytmh::wipe(s->jar);
    retries_ = 0;
    if (sameAccount && !queue_.empty()) {   // a confirmed queue first; a new pass after it
        again_ = true;
        againAsked_ = againAsked_ || userAsked;
        setPhase(Phase::Sending);
        return sendNext();
    }
    if (!active() || !collect) return setPhase(active() ? Phase::Idle : Phase::Off);
    done_ = total_ = 0;
    busy_ = true;
    setPhase(Phase::Preparing);
    const uint64_t gen = gen_;
    collect(
        [this, ref = life_.ref(), userAsked, gen](std::optional<ytms::Desired> d) {
            if (!ref.expired()) onCollected(std::move(d), userAsked, gen);
        },
        [this, ref = life_.ref(), gen](int done, int total) {
            if (ref.expired() || gen != gen_ || phase_ != Phase::Preparing) return;
            done_ = done;
            total_ = total;
            changed();
        });
}

void YtmSync::onCollected(std::optional<ytms::Desired> d, bool userAsked, uint64_t gen) {
    busy_ = false;
    if (quitting_) return;
    if (gen != gen_ || phase_ != Phase::Preparing) {   // the account changed meanwhile: plan again
        if (phase_ == Phase::Preparing) setPhase(Phase::Idle);
        return syncSoon(0, userAsked);
    }
    done_ = total_ = 0;
    if (!d) {
        ST_LOG_WARN(kTag, "the library could not be listed; trying again later");
        setPhase(Phase::Idle);
        return;
    }
    lastUnmatched_ = d->unmatched;
    // Liking needs the account's own likes first (never claim one of the user's): read when unknown or a day old.
    const bool readLikes = d->liked && d->liked->listed && (likedReadAt_ == 0 || now() - likedReadAt_ > kLikedTtl) &&
                           ytms::plan(*d, ledger_, likedOnYtm_).likes > 0;
    if (!readLikes) return makePlan(*d, userAsked);
    auto s = session ? session() : std::nullopt;
    if (!s || s->jar.empty()) return setPhase(Phase::Waiting);
    busy_ = true;
    setPhase(Phase::Reading);
    async(
        Priority::Low, life_.ref(),
        [b = base, jar = std::move(s->jar), t = now(), pace = paceMs, ct = cts_->token()]() mutable {
            Outcome o = readLiked(b, jar, t, pace, ct);
            ytmh::wipe(jar);
            return o;
        },
        [this, d = std::move(*d), userAsked, gen](Result<Outcome> r) {
            busy_ = false;
            if (r && answered && (!r->setCookies.empty() || r->stop == ytms::Stop::SignedOut))
                answered(r->setCookies, r->stop == ytms::Stop::SignedOut);
            if (quitting_ || gen != gen_) return;
            if (!r) return halt(ytms::Stop::Network, r.errorMessage());
            if (r->retry) return halt(ytms::Stop::Network, r->detail);
            if (r->stop != ytms::Stop::None) return halt(r->stop, r->detail);
            if (!r->complete) ST_LOG_WARN(kTag, "the account's liked videos were read only in part ({})", r->liked.size());
            likedOnYtm_ = std::move(r->liked);
            likedReadAt_ = now();
            ST_LOG_INFO(kTag, "the account has {} liked video(s)", likedOnYtm_.size());
            save();
            makePlan(d, userAsked);
        });
}

void YtmSync::makePlan(const ytms::Desired& d, bool userAsked) {
    ytms::Plan p = ytms::plan(d, ledger_, likedOnYtm_);
    if (!p.claims.empty() || !p.releases.empty() || !p.forgets.empty()) {
        ytms::applyLocal(ledger_, p);
        save();
    }
    ST_LOG_INFO(kTag, "plan: {} like(s), {} unlike(s), {} new list(s), {} added, {} removed; {} liked already, {} without a match, "
                "{} not looked up",
                p.likes, p.unlikes, p.creates, p.adds, p.removes, p.alreadyLiked, p.unmatched, p.unsettled);
    if (p.ops.empty()) {
        pending_.reset();
        lastSync_ = now();
        save();
        setPhase(Phase::Idle);
        if (again_) {
            again_ = false;
            const bool asked = againAsked_;
            againAsked_ = false;
            syncSoon(paceMs, asked);
        }
        return;
    }
    if (!confirmed_ || p.songs() > ytms::kConfirmAbove) {
        pending_ = std::move(p);
        setPhase(Phase::Confirm);
        if (onConfirmNeeded) onConfirmNeeded(userAsked);
        return;
    }
    enqueue(p);
}

void YtmSync::confirm() {
    if (!pending_ || phase_ != Phase::Confirm) return;
    confirmed_ = true;
    const ytms::Plan p = std::move(*pending_);
    pending_.reset();
    ST_LOG_INFO(kTag, "confirmed: {} song change(s)", p.songs());
    enqueue(p);
}

void YtmSync::decline() {
    if (phase_ == Phase::Confirm) ST_LOG_INFO(kTag, "the plan waits: not confirmed");
}

void YtmSync::enqueue(const ytms::Plan& p) {
    queue_ = p.ops;
    done_ = 0;
    total_ = queuedSongs();
    stop_ = ytms::Stop::None;
    stopDetail_.clear();
    retries_ = 0;
    save();
    setPhase(Phase::Sending);
    sendNext();
}

bool YtmSync::trim(ytms::Op& op) {
    using ytms::OpKind;
    switch (op.kind) {
    case OpKind::Like:
        if (ytms::Like* e = ledger_.like(op.videos.at(0))) {   // liked by ShadeTube meanwhile: only the source joins
            if (!contains(e->sources, op.key)) e->sources.push_back(op.key);
            return false;
        }
        return true;
    case OpKind::Unlike: {
        ytms::Like* e = ledger_.like(op.videos.at(0));
        if (!e || !contains(e->sources, op.key)) return false;   // not ShadeTube's (any more): never unliked
        if (e->sources.size() > 1) {                             // another liked source still wants it
            std::erase(e->sources, op.key);
            return false;
        }
        return true;
    }
    case OpKind::Create:
        if (!ledger_.list(op.key)) return true;
        op.kind = OpKind::Add;   // created meanwhile: the songs go into it
        [[fallthrough]];
    case OpKind::Add: {
        const ytms::List* l = ledger_.list(op.key);
        if (!l) return false;    // its playlist was never created (should not happen: creates come first)
        std::erase_if(op.videos, [l](const std::string& v) {
            return std::any_of(l->items.begin(), l->items.end(), [&](const ytms::Item& it) { return it.videoId == v; });
        });
        return !op.videos.empty();
    }
    case OpKind::Remove: {
        const ytms::List* l = ledger_.list(op.key);
        if (!l) return false;
        // Only rows the ledger has: ShadeTube's own.
        std::erase_if(op.items, [l](const ytms::Item& x) {
            return x.setVideoId.empty() || std::none_of(l->items.begin(), l->items.end(), [&](const ytms::Item& it) {
                       return it.setVideoId == x.setVideoId && it.videoId == x.videoId;
                   });
        });
        return !op.items.empty();
    }
    }
    return false;
}

void YtmSync::sendNext() {
    if (busy_ || quitting_ || phase_ != Phase::Sending) return;
    while (!queue_.empty() && !trim(queue_.front())) {
        done_ += queue_.front().songs();
        queue_.erase(queue_.begin());
    }
    if (queue_.empty()) return finish();
    if (privateSession && privateSession()) {   // waits; tick() goes on when the private session ends
        save();
        return setPhase(Phase::Waiting);
    }
    auto s = session ? session() : std::nullopt;
    if (!s || s->jar.empty()) return halt(ytms::Stop::SignedOut, "no session");
    if (!checkAccount(*s)) {   // another account: its ledger starts empty, the queue was the old one's
        ytmh::wipe(s->jar);
        setPhase(Phase::Idle);
        return syncSoon(0, true);
    }
    const ytms::Op op = queue_.front();
    std::string playlistId;
    if (op.kind == ytms::OpKind::Add || op.kind == ytms::OpKind::Remove)
        if (const ytms::List* l = ledger_.list(op.key)) playlistId = l->playlistId;
    busy_ = true;
    const uint64_t gen = gen_;
    async(
        Priority::Low, life_.ref(),
        [b = base, jar = std::move(s->jar), op, playlistId, desc = std::string(toUtf8(tr(L"ShadeTube'daki listeyle senkronize edilir."))),
         t = now(), pace = paceMs, ct = cts_->token()]() mutable {
            Outcome o = execute(b, jar, op, playlistId, desc, t, pace, ct);
            ytmh::wipe(jar);
            return o;
        },
        [this, op, gen](Result<Outcome> r) {
            busy_ = false;
            Outcome o;
            if (r) {
                o = std::move(*r);
            } else {
                o.retry = true;
                o.detail = r.errorMessage();
            }
            onSent(op, std::move(o), gen);
        });
}

void YtmSync::apply(const ytms::Op& op, const Outcome& r) {
    using ytms::OpKind;
    switch (op.kind) {
    case OpKind::Like:
        if (ytms::Like* e = ledger_.like(op.videos.at(0))) {
            if (!contains(e->sources, op.key)) e->sources.push_back(op.key);
        } else {
            ledger_.likes.push_back({op.videos.at(0), {op.key}, now()});
        }
        break;
    case OpKind::Unlike: std::erase_if(ledger_.likes, [&](const ytms::Like& e) { return e.videoId == op.videos.at(0); }); break;
    case OpKind::Create:
        ledger_.lists.push_back({op.key, r.playlistId, op.name, r.items, now()});
        break;
    case OpKind::Add:
        if (ytms::List* l = ledger_.list(op.key))
            for (const auto& it : r.items)
                if (std::none_of(l->items.begin(), l->items.end(), [&](const ytms::Item& x) { return x.videoId == it.videoId; }))
                    l->items.push_back(it);
        break;
    case OpKind::Remove:
        if (ytms::List* l = ledger_.list(op.key))
            std::erase_if(l->items, [&](const ytms::Item& x) {
                return std::any_of(op.items.begin(), op.items.end(), [&](const ytms::Item& y) { return y.setVideoId == x.setVideoId; });
            });
        break;
    }
}

void YtmSync::onSent(const ytms::Op& op, Outcome r, uint64_t gen) {
    if (answered && (!r.setCookies.empty() || r.stop == ytms::Stop::SignedOut)) answered(r.setCookies, r.stop == ytms::Stop::SignedOut);
    if (quitting_ || gen != gen_) return;   // the account changed meanwhile: its answer is not this ledger's
    if (r.stop == ytms::Stop::None && !r.retry) {
        apply(op, r);
        if (!queue_.empty()) queue_.erase(queue_.begin());
        done_ += op.songs();
        retries_ = 0;
        const int songs = op.songs();
        ST_LOG_INFO(kTag, "{} {}{}: {} song(s)", opName(op.kind), op.kind == ytms::OpKind::Like || op.kind == ytms::OpKind::Unlike ? op.videos.at(0) : op.key,
                    op.kind == ytms::OpKind::Create ? " -> " + r.playlistId : std::string{}, songs);
        save();
        changed();
        if (phase_ != Phase::Sending) return;   // stopped by the user meanwhile ("Durdur"): the rest waits
        Dispatcher::postDelayed(std::chrono::milliseconds(paceMs), [this, ref = life_.ref()] {
            if (!ref.expired()) sendNext();
        });
        return;
    }
    if (r.retry && phase_ == Phase::Sending && ++retries_ <= kMaxRetries) {
        ST_LOG_WARN(kTag, "{} failed ({}): trying again ({}/{})", opName(op.kind), r.detail, retries_, kMaxRetries);
        Dispatcher::postDelayed(std::chrono::milliseconds(static_cast<int64_t>(paceMs) * 5 * retries_), [this, ref = life_.ref()] {
            if (!ref.expired()) sendNext();
        });
        return;
    }
    if (phase_ != Phase::Sending) return;   // the user stopped it already
    halt(r.retry ? ytms::Stop::Network : r.stop, r.detail);
}

void YtmSync::finish() {
    lastSync_ = now();
    done_ = total_ = 0;
    retries_ = 0;
    ST_LOG_INFO(kTag, "up to date: {} like(s), {} list(s) of ShadeTube's", ledger_.likes.size(), ledger_.lists.size());
    save();
    setPhase(active() ? Phase::Idle : Phase::Off);
    if (again_) {
        again_ = false;
        const bool asked = againAsked_;
        againAsked_ = false;
        syncSoon(paceMs, asked);
    }
}

void YtmSync::halt(ytms::Stop why, std::string detail) {
    stop_ = why;
    stopDetail_ = std::move(detail);
    retries_ = 0;
    again_ = againAsked_ = false;
    ST_LOG_WARN(kTag, "stopped ({}{}{}), {} song change(s) waiting", ytms::stopName(why), stopDetail_.empty() ? "" : ": ", stopDetail_,
                queuedSongs());
    save();
    setPhase(Phase::Stopped);
    if (why != ytms::Stop::User && onStopped) onStopped(why);
}

void YtmSync::stop() {
    if (phase_ != Phase::Sending && phase_ != Phase::Waiting) return;
    if (queue_.empty()) return;
    halt(ytms::Stop::User, {});
}

void YtmSync::resume() {
    if (phase_ != Phase::Stopped) return runPass(true);
    stop_ = ytms::Stop::None;
    stopDetail_.clear();
    retries_ = 0;
    save();
    setPhase(active() || !queue_.empty() ? Phase::Idle : Phase::Off);
    runPass(true);
}

void YtmSync::tick() {
    if (quitting_ || busy_) return;
    const bool priv = privateSession && privateSession();
    auto signedIn = [this] {
        auto s = session ? session() : std::nullopt;
        const bool ok = s && !s->jar.empty();
        if (s) ytmh::wipe(s->jar);
        return ok;
    };
    if (phase_ == Phase::Waiting) {
        if (!priv && signedIn()) runPass(false);
    } else if (phase_ == Phase::Stopped && stop_ == ytms::Stop::SignedOut) {
        if (!priv && signedIn()) {   // signed in again: the queue goes on where it stopped
            stop_ = ytms::Stop::None;
            stopDetail_.clear();
            setPhase(Phase::Idle);
            runPass(false);
        }
    } else if (phase_ == Phase::Idle && active() && !timer_ && (lastPassAt_ == 0 || now() - lastPassAt_ > kPeriodic)) {
        if (lastPassAt_ != 0) runPass(false);   // the first pass comes from the app's start (syncSoon)
    }
}

void YtmSync::shutdown() {
    quitting_ = true;
    cts_->cancel();
    ++gen_;
    if (timer_) {
        Dispatcher::cancelDelayed(timer_);
        timer_ = 0;
    }
    save(true);
}

} // namespace st::app
