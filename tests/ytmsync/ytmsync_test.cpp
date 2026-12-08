// ytmsync_test: checks for app/YtmSync (the YouTube Music sync of likes and playlists, issue #21). Offline throughout.
//
//   plan    : what a pass would do (likes, the user's own likes left alone, new lists in batches, removals only of the
//             ledger's rows and only from a complete listing, liked sources sharing a like, a wrong-match swap), the
//             ledger's and the queue's JSON, the answers (create, edit_playlist, playlist pages in both continuation
//             styles, the suggestions shelf not followed).
//   engine  : against a local fake music.youtube.com: nothing sent while off, signed out or in a private session; the
//             first pass reads the account's likes and waits for a confirmation (the preview's counts); the requests'
//             shapes and the session's headers; pacing (also the default 1 s); the ledger saved and read back; small
//             changes sent without asking, large ones asked first; a wrong-match correction swapping a like and a row;
//             removals limited to the ledger (the user's own likes and rows stay); a 429 stopping the queue and a
//             restart resuming it; a 401 waiting for a new sign-in; an unexpected answer stopping (no loop); network
//             errors tried again; another account starting a new ledger; turning a collection off stopping its writes.
//   old file: a Spotify playlist an older version picked ("spotify:playlist:") is no longer picked when the state loads,
//             and its queued list writes are dropped (likes stay queued).
//
// The profile is a temp folder (SHADETUBE_DATA_DIR). No real Google account or server is involved, and no session value
// is printed: the checks only look whether the headers are there and what shape they have.
#include "app/YtmSync.h"
#include "core/Dispatcher.h"
#include "core/Log.h"
#include "core/ThreadPool.h"
#include "../TestSocket.h"
#include "../TestEnv.h"

#include <nlohmann/json.hpp>

#ifndef _WIN32
#include "core/Secret.h"
#endif

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace st;
using namespace st::app;
using json = nlohmann::json;

static int g_failures = 0;
#define CHECK(cond)                                                                                                \
    do {                                                                                                           \
        if (!(cond)) {                                                                                             \
            std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);                                          \
            ++g_failures;                                                                                          \
        }                                                                                                          \
    } while (0)

template <class Pred>
static bool pumpUntil(Pred pred, int timeoutMs) {
    const auto end = testenv::tickMs() + static_cast<unsigned long long>(timeoutMs);
    while (!pred()) {
        if (testenv::tickMs() >= end) return false;
        testenv::pumpUi();
        if (pred()) break;
        testenv::sleepMs(5);
    }
    return true;
}

static void pumpFor(int ms) {
    const auto end = testenv::tickMs() + static_cast<unsigned long long>(ms);
    while (testenv::tickMs() < end) {
        testenv::pumpUi();
        testenv::sleepMs(5);
    }
}

static std::string readAll(const std::filesystem::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

static ytms::Wanted wanted(std::string key, std::vector<std::string> videos, std::string name = {}, bool listed = true,
                           bool complete = true) {
    ytms::Wanted w;
    w.key = std::move(key);
    w.name = std::move(name);
    w.listed = listed;
    w.complete = complete;
    w.videos = std::move(videos);
    return w;
}

static std::vector<std::string> ids(const char* prefix, int from, int to) {
    std::vector<std::string> out;
    for (int i = from; i < to; ++i) out.push_back(std::format("{}{:03}", prefix, i));
    return out;
}

// ---- the plan ----------------------------------------------------------------------------------------------------------

static void testPlan() {
    std::printf("plan:\n");
    using ytms::OpKind;
    // A first pass: four likes (one of the five is the user's own like already), a new list of 120 songs in batches.
    ytms::Desired d;
    d.liked = wanted("local", {"v1", "v2", "v3", "v4", "v5", "v1"});
    d.lists.push_back(wanted("pl:a", ids("p", 0, 120), "Yol"));
    d.unmatched = 7;
    ytms::Plan p = ytms::plan(d, {}, {"v2", "zz"});
    CHECK(p.likes == 4 && p.alreadyLiked == 1 && p.unlikes == 0);
    CHECK(p.creates == 1 && p.adds == 120 && p.removes == 0 && p.unmatched == 7);
    CHECK(p.songs() == 124);
    CHECK(p.ops.size() == 7);   // create (50) + add (50) + add (20) + 4 likes
    if (p.ops.size() == 7) {
        CHECK(p.ops[0].kind == OpKind::Create && p.ops[0].videos.size() == 50 && p.ops[0].name == "Yol" && p.ops[0].videos[0] == "p000");
        CHECK(p.ops[1].kind == OpKind::Add && p.ops[1].videos.size() == 50 && p.ops[1].videos[0] == "p050");
        CHECK(p.ops[2].kind == OpKind::Add && p.ops[2].videos.size() == 20);
        CHECK(p.ops[3].kind == OpKind::Like && p.ops[3].videos == std::vector<std::string>{"v1"} && p.ops[3].key == "local");
    }

    // The ledger after it: removals only of its own entries, adds before removals, a wrong-match swap.
    ytms::Ledger l;
    l.likes.push_back({"v1", {"local"}, 1});
    l.likes.push_back({"v3", {"local"}, 1});
    l.likes.push_back({"v4", {"local", "spotify:user:x"}, 1});   // two liked sources want it
    l.likes.push_back({"v6", {"spotify:user:x"}, 1});            // another source's: not this pass's business
    l.lists.push_back({"pl:a", "PL1", "Yol", {{"a", "s1"}, {"b", ""}, {"c", "s3"}}, 1});
    ytms::Desired d2;
    d2.liked = wanted("local", {"v1", "v9", "v6"});   // v3 -> v9 (a corrected match), v4 no longer liked, v6 liked here too
    d2.lists.push_back(wanted("pl:a", {"a", "d"}));   // c -> d; b gone (a row that was never ShadeTube's)
    ytms::Plan p2 = ytms::plan(d2, l, {"v9-not"});
    CHECK(p2.likes == 1 && p2.unlikes == 1 && p2.adds == 1 && p2.removes == 1 && p2.creates == 0);
    CHECK(p2.claims.size() == 1 && p2.claims[0] == std::make_pair(std::string("v6"), std::string("local")));
    CHECK(p2.releases.size() == 1 && p2.releases[0] == std::make_pair(std::string("v4"), std::string("local")));
    CHECK(p2.forgets.size() == 1 && p2.forgets[0] == std::make_pair(std::string("pl:a"), std::string("b")));
    CHECK(p2.ops.size() == 4);
    if (p2.ops.size() == 4) {
        CHECK(p2.ops[0].kind == OpKind::Add && p2.ops[0].videos == std::vector<std::string>{"d"});
        CHECK(p2.ops[1].kind == OpKind::Like && p2.ops[1].videos[0] == "v9");
        CHECK(p2.ops[2].kind == OpKind::Remove && p2.ops[2].items.size() == 1 && p2.ops[2].items[0].setVideoId == "s3");
        CHECK(p2.ops[3].kind == OpKind::Unlike && p2.ops[3].videos[0] == "v3");
    }
    ytms::Ledger l2 = l;
    ytms::applyLocal(l2, p2);
    CHECK(l2.like("v6") && l2.like("v6")->sources.size() == 2);
    CHECK(l2.like("v4") && l2.like("v4")->sources == std::vector<std::string>{"spotify:user:x"});
    CHECK(l2.list("pl:a") && l2.list("pl:a")->items.size() == 2);

    // No removals from an incomplete listing, an empty one, or one that failed.
    ytms::Desired d3;
    d3.liked = wanted("local", {"v1"}, {}, true, false);
    d3.lists.push_back(wanted("pl:a", {"a"}, {}, true, false));
    ytms::Plan p3 = ytms::plan(d3, l, {});
    CHECK(p3.unlikes == 0 && p3.removes == 0 && p3.releases.empty() && p3.forgets.empty());
    d3.liked = wanted("local", {});
    d3.lists = {wanted("pl:a", {})};
    p3 = ytms::plan(d3, l, {});
    CHECK(p3.ops.empty() && p3.releases.empty() && p3.forgets.empty());
    d3.liked = wanted("local", {"zz"}, {}, false);
    d3.lists = {wanted("pl:a", {"zz"}, {}, false)};
    p3 = ytms::plan(d3, l, {});
    CHECK(p3.ops.empty());
    // Liked Songs off (no `liked`): nothing about likes at all.
    d3.liked.reset();
    d3.lists.clear();
    CHECK(ytms::plan(d3, l, {}).ops.empty());
    // An empty new list is not created.
    d3.lists = {wanted("pl:new", {})};
    CHECK(ytms::plan(d3, l, {}).ops.empty());
    // Another source's likes are never undone by this one.
    d3.lists.clear();
    d3.liked = wanted("spotify:user:y", {"q"});
    p3 = ytms::plan(d3, l, {});
    CHECK(p3.unlikes == 0 && p3.likes == 1);
}

static void testJson() {
    std::printf("ledger / queue JSON:\n");
    ytms::Ledger l;
    l.likes.push_back({"v1", {"local", "spotify:user:x"}, 17});
    l.lists.push_back({"pl:a", "PL1", "Yol", {{"a", "s1"}, {"b", ""}}, 18});
    const ytms::Ledger back = ytms::ledgerFromJson(json::parse(ytms::toJson(l).dump()));
    CHECK(back.likes.size() == 1 && back.likes[0].videoId == "v1" && back.likes[0].sources.size() == 2 && back.likes[0].at == 17);
    CHECK(back.lists.size() == 1 && back.lists[0].playlistId == "PL1" && back.lists[0].items.size() == 2 &&
          back.lists[0].items[1].setVideoId.empty() && back.lists[0].createdAt == 18);
    CHECK(ytms::ledgerFromJson(json::parse(R"({"likes":[{"v":"x"},{"src":["a"]},3],"lists":[{"key":"k"},"x"]})")).likes.empty());
    CHECK(ytms::ledgerFromJson(json::array()).lists.empty());

    ytms::Op op{ytms::OpKind::Remove, "pl:a", {}, {}, {{"a", "s1"}}};
    const auto rt = ytms::opFromJson(json::parse(ytms::toJson(op).dump()));
    CHECK(rt && rt->kind == ytms::OpKind::Remove && rt->items.size() == 1 && rt->items[0].setVideoId == "s1");
    CHECK(!ytms::opFromJson(json::parse(R"({"k":"remove","key":"pl:a","i":[["a",""]]})")));   // a row that is not ours
    CHECK(!ytms::opFromJson(json::parse(R"({"k":"like","key":"local","v":["a","b"]})")));
    CHECK(!ytms::opFromJson(json::parse(R"({"k":"like","key":"","v":["a"]})")));
    CHECK(!ytms::opFromJson(json::parse(R"({"k":"drop","key":"x","v":["a"]})")));
    CHECK(ytms::opFromJson(json::parse(R"({"k":"unlike","key":"local","v":["a"]})")));
    CHECK(ytms::stopFromName(ytms::stopName(ytms::Stop::RateLimited)) == ytms::Stop::RateLimited);
    CHECK(ytms::stopFromName("nonsense") == ytms::Stop::None);
}

static json row(const std::string& v, const std::string& s) {
    return {{"musicResponsiveListItemRenderer", {{"playlistItemData", {{"videoId", v}, {"playlistSetVideoId", s}}}, {"flexColumns", json::array()}}}};
}

static void testAnswers() {
    std::printf("answers:\n");
    CHECK(ytms::playlistIdFrom(json::parse(R"({"playlistId":"PLx","status":"STATUS_SUCCEEDED"})")) == "PLx");
    CHECK(ytms::playlistIdFrom(json::parse(R"({"playlistId":5})")).empty());
    CHECK(ytms::editSucceeded(json::parse(R"({"status":"STATUS_SUCCEEDED"})")));
    CHECK(!ytms::editSucceeded(json::parse(R"({"status":"STATUS_FAILED"})")));
    CHECK(!ytms::editSucceeded(json::parse("[]")));
    const auto added = ytms::addedItemsFrom(json::parse(R"({"status":"STATUS_SUCCEEDED","playlistEditResults":[
        {"playlistEditVideoAddedResultData":{"videoId":"a","setVideoId":"S1"}},{"other":{}},
        {"playlistEditVideoAddedResultData":{"videoId":"b"}},{"playlistEditVideoAddedResultData":{"videoId":"c","setVideoId":"S3"}}]})"));
    CHECK(added.size() == 2 && added[0].setVideoId == "S1" && added[1].videoId == "c");

    // A first page: the playlist's shelf with a new-style continuation, and a suggestions shelf whose own continuation
    // and rows must not be taken.
    json first = {{"contents",
                   {{"twoColumnBrowseResultsRenderer",
                     {{"secondaryContents",
                       {{"sectionListRenderer",
                         {{"contents",
                           json::array({{{"musicPlaylistShelfRenderer",
                                          {{"contents", json::array({row("a", "S1"), row("b", "S2"),
                                                                     {{"continuationItemRenderer",
                                                                       {{"continuationEndpoint",
                                                                         {{"continuationCommand", {{"token", "TOK2"}}}}}}}}})}}}},
                                        {{"musicShelfRenderer",
                                          {{"contents", json::array({row("sugg", "X")})},
                                           {"continuations", json::array({{{"nextContinuationData", {{"continuation", "SUGG"}}}}})}}}}})}}}}}}}}}};
    ytms::Page p = ytms::playlistPageFrom(first);
    CHECK(p.items.size() == 2 && p.items[1].videoId == "b" && p.items[1].setVideoId == "S2");
    CHECK(p.continuation == "TOK2" && !p.continuationInUrl);
    // An old-style continuation page.
    json old = {{"continuationContents",
                 {{"musicPlaylistShelfContinuation",
                   {{"contents", json::array({row("c", "S3")})},
                    {"continuations", json::array({{{"nextContinuationData", {{"continuation", "TOK3"}}}}})}}}}}};
    p = ytms::playlistPageFrom(old);
    CHECK(p.items.size() == 1 && p.continuation == "TOK3" && p.continuationInUrl);
    // An appended page (new style), the last.
    json last = {{"onResponseReceivedActions", json::array({{{"appendContinuationItemsAction", {{"continuationItems", json::array({row("d", "S4")})}}}}})}};
    p = ytms::playlistPageFrom(last);
    CHECK(p.items.size() == 1 && p.items[0].videoId == "d" && p.continuation.empty());
    CHECK(ytms::playlistPageFrom(json::parse(R"({"error":{"code":400}})")).items.empty());
    CHECK(ytms::continuationQuery("a b%3D") == "ctoken=a%20b%3D&continuation=a%20b%3D&type=next");
}

// ---- a fake music.youtube.com ----------------------------------------------------------------------------------------

struct Seen {
    std::string method, path, endpoint;   // endpoint: "like/like", "browse"...
    std::string query;
    json body;
    std::map<std::string, std::string> headers;   // lower-case names
    unsigned long long at = 0;                     // testenv::tickMs()
};

static std::string header(const Seen& s, const std::string& key) {
    const auto it = s.headers.find(key);
    return it == s.headers.end() ? std::string{} : it->second;
}

static bool isWrite(const Seen& s) {
    return s.endpoint == "like/like" || s.endpoint == "like/removelike" || s.endpoint == "playlist/create" ||
           s.endpoint == "browse/edit_playlist";
}

static std::string percentDecode(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            out += static_cast<char>(std::stoi(s.substr(i + 1, 2), nullptr, 16));
            i += 2;
        } else {
            out += s[i];
        }
    }
    return out;
}

static std::string queryValue(const std::string& query, const std::string& key) {
    for (size_t at = 0; at < query.size();) {
        size_t end = query.find('&', at);
        if (end == std::string::npos) end = query.size();
        const std::string part = query.substr(at, end - at);
        if (part.rfind(key + "=", 0) == 0) return percentDecode(part.substr(key.size() + 1));
        at = end + 1;
    }
    return {};
}

class FakeYtm {
public:
    struct Row {
        std::string v, s;
    };
    ~FakeYtm() { stop(); }

    bool start() {
        WSADATA wsa;
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return false;
        listen_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = 0;
        inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
        if (listen_ == INVALID_SOCKET || bind(listen_, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || listen(listen_, 16) != 0)
            return false;
        socklen_type len = sizeof a;
        getsockname(listen_, reinterpret_cast<sockaddr*>(&a), &len);
        port_ = ntohs(a.sin_port);
        thread_ = std::thread([this] { loop(); });
        return true;
    }
    void stop() {
        if (listen_ != INVALID_SOCKET) {
            closesocket(listen_);
            listen_ = INVALID_SOCKET;
        }
        if (thread_.joinable()) thread_.join();
    }
    std::string base() const { return std::format("http://127.0.0.1:{}", port_); }

    std::vector<Seen> seen() {
        std::lock_guard lock(mu_);
        return seen_;
    }
    size_t mark() {
        std::lock_guard lock(mu_);
        return seen_.size();
    }
    std::vector<Seen> since(size_t from) {
        std::lock_guard lock(mu_);
        return std::vector<Seen>(seen_.begin() + static_cast<long>(std::min(from, seen_.size())), seen_.end());
    }
    static std::vector<Seen> writesOf(const std::vector<Seen>& all) {
        std::vector<Seen> out;
        for (const auto& s : all)
            if (isWrite(s)) out.push_back(s);
        return out;
    }
    static size_t countOf(const std::vector<Seen>& all, const std::string& endpoint) {
        return static_cast<size_t>(std::count_if(all.begin(), all.end(), [&](const Seen& s) { return s.endpoint == endpoint; }));
    }

    // The account's state.
    void setLiked(std::vector<std::string> v) {
        std::lock_guard lock(mu_);
        liked_ = std::move(v);
    }
    bool isLiked(const std::string& v) {
        std::lock_guard lock(mu_);
        return std::find(liked_.begin(), liked_.end(), v) != liked_.end();
    }
    std::vector<Row> playlist(const std::string& id) {
        std::lock_guard lock(mu_);
        return playlists_[id];
    }
    void addOwnRow(const std::string& id, const std::string& v, const std::string& s) {
        std::lock_guard lock(mu_);
        playlists_[id].push_back({v, s});
    }
    std::vector<std::string> playlistIds() {
        std::lock_guard lock(mu_);
        std::vector<std::string> out;
        for (const auto& [k, v] : playlists_) out.push_back(k);
        return out;
    }
    // The next `times` requests to `endpoint` after `skip` good ones answer `status`.
    void fail(const std::string& endpoint, int status, int times, int skip = 0) {
        std::lock_guard lock(mu_);
        fails_[endpoint] = {status, times, skip};
    }
    std::atomic<bool> noPlaylistId{false};

private:
    struct Fail {
        int status = 0, times = 0, skip = 0;
    };
    static std::string lower(std::string s) {
        for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return s;
    }

    void loop() {
        for (;;) {
            const SOCKET c = accept(listen_, nullptr, nullptr);
            if (c == INVALID_SOCKET) return;
            setRecvTimeout(c, 5000);
            serve(c);
            closesocket(c);
        }
    }

    void reply(SOCKET c, int status, const std::string& body) {
        const char* reason = status == 200 ? "OK" : status == 429 ? "Too Many Requests" : status == 401 ? "Unauthorized" : "Error";
        const std::string all = std::format("HTTP/1.1 {} {}\r\nContent-Type: application/json\r\nContent-Length: {}\r\n"
                                            "Connection: close\r\n\r\n{}",
                                            status, reason, body.size(), body);
        send(c, all.data(), static_cast<int>(all.size()), 0);
    }

    // A page of the account's liked videos (first: new-style token; second: old-style token; third: the last).
    json likedPage(int page) {
        std::vector<Row> rows;
        for (size_t i = static_cast<size_t>(page) * 100; i < liked_.size() && i < static_cast<size_t>(page + 1) * 100; ++i)
            rows.push_back({liked_[i], "LS" + liked_[i]});
        const bool more = liked_.size() > static_cast<size_t>(page + 1) * 100;
        json contents = json::array();
        for (const auto& r : rows) contents.push_back(row(r.v, r.s));
        if (page == 0) {
            if (more) contents.push_back({{"continuationItemRenderer", {{"continuationEndpoint", {{"continuationCommand", {{"token", "LM:1"}}}}}}}});
            return shelfPage(contents);
        }
        if (page == 1) {
            json shelf = {{"contents", contents}};
            if (more) shelf["continuations"] = json::array({{{"nextContinuationData", {{"continuation", "LM:2"}}}}});
            return {{"continuationContents", {{"musicPlaylistShelfContinuation", shelf}}}};
        }
        return {{"onResponseReceivedActions", json::array({{{"appendContinuationItemsAction", {{"continuationItems", contents}}}}})}};
    }
    static json shelfPage(const json& contents) {
        return {{"contents",
                 {{"twoColumnBrowseResultsRenderer",
                   {{"secondaryContents",
                     {{"sectionListRenderer",
                       {{"contents", json::array({{{"musicPlaylistShelfRenderer", {{"contents", contents}}}},
                                                  {{"musicShelfRenderer",
                                                    {{"contents", json::array({row("suggestion1", "SG1")})},
                                                     {"continuations", json::array({{{"nextContinuationData",
                                                                                      {{"continuation", "SUGGESTIONS"}}}}})}}}}})}}}}}}}}}};
    }

    void serve(SOCKET c) {
        std::string req;
        char buf[8192];
        size_t headEnd;
        while ((headEnd = req.find("\r\n\r\n")) == std::string::npos) {
            const int n = recv(c, buf, sizeof buf, 0);
            if (n <= 0 || req.size() > 262144) return;
            req.append(buf, static_cast<size_t>(n));
        }
        Seen s;
        s.at = testenv::tickMs();
        const size_t sp1 = req.find(' '), sp2 = req.find(' ', sp1 + 1);
        s.method = req.substr(0, sp1);
        s.path = req.substr(sp1 + 1, sp2 - sp1 - 1);
        for (size_t at = req.find("\r\n") + 2; at < headEnd;) {
            const size_t eol = req.find("\r\n", at);
            const std::string line = req.substr(at, eol - at);
            at = eol + 2;
            const size_t colon = line.find(':');
            if (colon == std::string::npos) continue;
            size_t v = colon + 1;
            while (v < line.size() && line[v] == ' ') ++v;
            s.headers[lower(line.substr(0, colon))] = line.substr(v);
        }
        const size_t length = s.headers.contains("content-length") ? std::stoul(header(s, "content-length")) : 0;
        std::string body = req.substr(headEnd + 4);
        while (body.size() < length) {
            const int n = recv(c, buf, sizeof buf, 0);
            if (n <= 0) return;
            body.append(buf, static_cast<size_t>(n));
        }
        s.body = json::parse(body, nullptr, false);
        const std::string prefix = "/youtubei/v1/";
        const size_t q = s.path.find('?');
        const std::string path = s.path.substr(0, q);
        s.query = q == std::string::npos ? std::string{} : s.path.substr(q + 1);
        s.endpoint = path.rfind(prefix, 0) == 0 ? path.substr(prefix.size()) : path;

        std::lock_guard lock(mu_);
        seen_.push_back(s);
        if (auto it = fails_.find(s.endpoint); it != fails_.end() && it->second.times > 0) {
            if (it->second.skip > 0) {
                --it->second.skip;
            } else {
                --it->second.times;
                return reply(c, it->second.status, "{}");
            }
        }
        // The session: a SAPISIDHASH and the SAPISID / SID cookies (their values are not looked at here).
        const std::string cookie = header(s, "cookie");
        if (header(s, "authorization").rfind("SAPISIDHASH ", 0) != 0 || cookie.find("SAPISID=") == std::string::npos ||
            cookie.find("SID=") == std::string::npos)
            return reply(c, 401, "{}");
        if (!s.body.is_object()) return reply(c, 400, "{}");
        const json ok = {{"responseContext", {{"mainAppWebResponseContext", {{"loggedOut", false}}}}}};

        if (s.endpoint == "like/like" || s.endpoint == "like/removelike") {
            const std::string v = s.body.value("target", json::object()).value("videoId", "");
            if (v.empty()) return reply(c, 400, "{}");
            std::erase(liked_, v);
            if (s.endpoint == "like/like") liked_.insert(liked_.begin(), v);
            return reply(c, 200, ok.dump());
        }
        if (s.endpoint == "playlist/create") {
            if (noPlaylistId) return reply(c, 200, ok.dump());
            const std::string id = std::format("PLsync{}", ++nextPid_);
            auto& rows = playlists_[id];
            for (const auto& v : s.body.value("videoIds", json::array()))
                if (v.is_string()) rows.push_back({v.get<std::string>(), std::format("SV{}", ++nextRow_)});
            json a = ok;
            a["playlistId"] = id;
            return reply(c, 200, a.dump());
        }
        if (s.endpoint == "browse/edit_playlist") {
            const std::string id = s.body.value("playlistId", "");
            if (!playlists_.contains(id)) return reply(c, 404, "{}");
            auto& rows = playlists_[id];
            json results = json::array();
            for (const auto& a : s.body.value("actions", json::array())) {
                const std::string kind = a.value("action", "");
                if (kind == "ACTION_ADD_VIDEO") {
                    const std::string v = a.value("addedVideoId", "");
                    if (a.value("dedupeOption", "") == "DEDUPE_OPTION_SKIP" &&
                        std::any_of(rows.begin(), rows.end(), [&](const Row& r) { return r.v == v; }))
                        continue;
                    rows.push_back({v, std::format("SV{}", ++nextRow_)});
                    results.push_back({{"playlistEditVideoAddedResultData", {{"videoId", v}, {"setVideoId", rows.back().s}}}});
                } else if (kind == "ACTION_REMOVE_VIDEO") {
                    const std::string v = a.value("removedVideoId", ""), sv = a.value("setVideoId", "");
                    std::erase_if(rows, [&](const Row& r) { return r.v == v && r.s == sv; });
                } else {
                    return reply(c, 400, "{}");
                }
            }
            json a = ok;
            a["status"] = "STATUS_SUCCEEDED";
            a["playlistEditResults"] = results;
            return reply(c, 200, a.dump());
        }
        if (s.endpoint == "browse") {
            const std::string browseId = s.body.value("browseId", "");
            const std::string token = s.body.contains("continuation") ? s.body.value("continuation", "") : queryValue(s.query, "ctoken");
            if (browseId == "VLLM") return reply(c, 200, likedPage(0).dump());
            if (token == "LM:1") return reply(c, 200, likedPage(1).dump());
            if (token == "LM:2") return reply(c, 200, likedPage(2).dump());
            if (browseId.rfind("VL", 0) == 0 && playlists_.contains(browseId.substr(2))) {
                json contents = json::array();
                for (const auto& r : playlists_[browseId.substr(2)]) contents.push_back(row(r.v, r.s));
                return reply(c, 200, shelfPage(contents).dump());
            }
            return reply(c, 404, "{}");
        }
        reply(c, 404, "{}");
    }

    SOCKET listen_ = INVALID_SOCKET;
    unsigned short port_ = 0;
    std::thread thread_;
    std::mutex mu_;
    std::vector<Seen> seen_;
    std::vector<std::string> liked_;
    std::map<std::string, std::vector<Row>> playlists_;
    std::map<std::string, Fail> fails_;
    int nextPid_ = 0, nextRow_ = 0;
};

// ---- the engine --------------------------------------------------------------------------------------------------------

constexpr int64_t kNow = 1700000000;

// An engine wired to the fake server and to a library the test sets.
struct Rig {
    YtmSync sync;
    ytms::Desired desired;
    bool collectFails = false;
    bool priv = false;
    bool signedIn = true;
    std::string account = "@testuser";
    int collects = 0, confirmAsks = 0, refusals = 0;
    bool lastAsked = false;
    std::vector<ytms::Stop> stops;

    Rig(FakeYtm& server, const std::filesystem::path& file, int pace) : sync(file) {
        sync.base = server.base();
        sync.paceMs = pace;
        sync.clock = [] { return kNow; };
        sync.session = [this]() -> std::optional<YtmSync::Session> {
            if (!signedIn) return std::nullopt;
            return YtmSync::Session{ytmh::parseCookies("SAPISID=sapisid-TEST_value; SID=good; HSID=h"), account};
        };
        sync.answered = [this](const std::vector<std::string>&, bool refused) {
            if (refused) ++refusals;
        };
        sync.privateSession = [this] { return priv; };
        // As the app's: Liked Songs while they are on, the picked lists.
        sync.collect = [this](YtmSync::CollectDone done, YtmSync::Progress progress) {
            ++collects;
            progress(1, 2);
            if (collectFails) return done(std::nullopt);
            ytms::Desired d = desired;
            if (!sync.likedOn()) d.liked.reset();
            std::erase_if(d.lists, [this](const ytms::Wanted& w) { return !sync.listPicked(w.key); });
            done(std::move(d));
        };
        sync.onConfirmNeeded = [this](bool asked) {
            ++confirmAsks;
            lastAsked = asked;
        };
        sync.onStopped = [this](ytms::Stop s) { stops.push_back(s); };
    }

    bool busy() const {
        const auto p = sync.phase();
        return p == YtmSync::Phase::Preparing || p == YtmSync::Phase::Reading || p == YtmSync::Phase::Sending;
    }
    // Until nothing is on its way any more (a follow-up pass included).
    bool settle(int timeoutMs = 30'000) {
        if (!pumpUntil([&] { return !busy(); }, timeoutMs)) return false;
        pumpFor(sync.paceMs * 3 + 100);
        return pumpUntil([&] { return !busy(); }, timeoutMs);
    }
};

static void testEngine(const std::filesystem::path& dir) {
    std::printf("engine (fake music.youtube.com):\n");
    FakeYtm server;
    CHECK(server.start());
    // The account's own likes: 230 (three pages of its Liked music), A2 among them.
    std::vector<std::string> own = ids("own", 0, 229);
    own.insert(own.begin() + 150, "vidA2");
    server.setLiked(own);
    const auto file = dir / "ytmsync.json";
    constexpr int kPace = 150;

    Rig r(server, file, kPace);
    r.sync.load();
    CHECK(r.sync.phase() == YtmSync::Phase::Off && !r.sync.active());

    // ---- Off: nothing is asked, nothing is listed.
    r.desired.liked = wanted("local", {"vidA1", "vidA2", "vidA3", "vidA4", "vidA5"});
    r.sync.syncNow();
    r.sync.tick();
    pumpFor(400);
    CHECK(r.sync.phase() == YtmSync::Phase::Off && r.collects == 0 && server.seen().empty());

    // ---- Signed out: waits, nothing sent.
    r.signedIn = false;
    r.sync.setLikedOn(true);
    r.sync.setListPicked("pl:one", "Yol", true);
    CHECK(r.sync.likedOn() && r.sync.listPicked("pl:one"));
    r.sync.syncNow();
    pumpFor(1700);   // and the pass the changes started (1.5 s later)
    CHECK(r.sync.phase() == YtmSync::Phase::Waiting && r.collects == 0 && server.seen().empty());

    // ---- A private session: waits too.
    r.signedIn = true;
    r.priv = true;
    r.sync.syncNow();
    r.sync.tick();
    pumpFor(300);
    CHECK(r.sync.phase() == YtmSync::Phase::Waiting && r.collects == 0 && server.seen().empty());

    // ---- The first pass: the account's likes are read, then the plan waits for the user.
    r.desired.lists = {wanted("pl:one", {"vidB1", "vidB2", "vidB3"}, "Yol")};
    r.desired.unmatched = 1;
    r.priv = false;
    r.sync.tick();   // the private session ended: goes on by itself
    CHECK(r.settle());
    CHECK(r.collects >= 1);
    CHECK(r.sync.phase() == YtmSync::Phase::Confirm && r.confirmAsks == 1 && !r.lastAsked);
    {
        const auto all = server.seen();
        CHECK(FakeYtm::writesOf(all).empty());   // nothing written before the confirmation
        CHECK(FakeYtm::countOf(all, "browse") == 3);
        if (all.size() == 3) {
            CHECK(all[0].body.value("browseId", "") == "VLLM");
            CHECK(all[1].body.value("continuation", "") == "LM:1");                 // a new-style token in the body
            CHECK(queryValue(all[2].query, "ctoken") == "LM:2" && queryValue(all[2].query, "type") == "next");   // old style
        }
        CHECK(r.sync.likedOnYtm().size() == 230 && r.sync.likedOnYtm().contains("vidA2") && !r.sync.likedOnYtm().contains("suggestion1"));
    }
    CHECK(r.sync.pending().has_value());
    if (r.sync.pending()) {
        const auto& p = *r.sync.pending();
        // "4 şarkı beğenilecek, 1 liste oluşturulacak, 1 şarkının eşleşmesi yok"
        CHECK(p.likes == 4 && p.alreadyLiked == 1 && p.creates == 1 && p.adds == 3 && p.unmatched == 1 && p.unlikes == 0 && p.removes == 0);
    }
    r.sync.decline();
    pumpFor(200);
    CHECK(r.sync.phase() == YtmSync::Phase::Confirm && FakeYtm::writesOf(server.seen()).empty());

    // ---- Confirmed: the playlist, its rows read back, the likes; paced; the ledger kept.
    size_t at = server.mark();
    r.sync.confirm();
    CHECK(r.sync.phase() == YtmSync::Phase::Sending && r.sync.total() == 7);
    CHECK(r.settle());
    CHECK(r.sync.phase() == YtmSync::Phase::Idle && r.sync.confirmed() && r.sync.lastSync() == kNow);
    {
        const auto all = server.since(at);
        const auto writes = FakeYtm::writesOf(all);
        CHECK(writes.size() == 5);
        CHECK(FakeYtm::countOf(all, "playlist/create") == 1 && FakeYtm::countOf(all, "like/like") == 4);
        CHECK(FakeYtm::countOf(all, "like/removelike") == 0 && FakeYtm::countOf(all, "browse/edit_playlist") == 0);
        for (const auto& w : all) {
            // The session's headers are there (their values are not printed), the client is the web player's.
            CHECK(w.method == "POST" && w.path.find("prettyPrint=false") != std::string::npos);
            CHECK(header(w, "authorization").rfind("SAPISIDHASH 1700000000_", 0) == 0 && header(w, "authorization").size() == 63);
            CHECK(header(w, "cookie").find("SAPISID=") != std::string::npos);
            CHECK(header(w, "origin") == "https://music.youtube.com" && header(w, "x-goog-authuser") == "0");
            CHECK(header(w, "content-type") == "application/json" && header(w, "x-youtube-client-name") == "67");
            CHECK(w.body.is_object() && w.body["context"]["client"]["clientName"] == "WEB_REMIX");
        }
        if (writes.size() == 5) {
            const auto& c = writes[0];
            CHECK(c.endpoint == "playlist/create" && c.body.value("title", "") == "Yol" && c.body.value("privacyStatus", "") == "PRIVATE");
            CHECK(c.body["videoIds"] == json::array({"vidB1", "vidB2", "vidB3"}) && !c.body.value("description", "").empty());
            std::vector<std::string> liked;
            for (size_t i = 1; i < 5; ++i) {
                CHECK(writes[i].endpoint == "like/like");
                liked.push_back(writes[i].body["target"].value("videoId", ""));
            }
            CHECK((liked == std::vector<std::string>{"vidA1", "vidA3", "vidA4", "vidA5"}));   // never A2: the user's own like
            // Paced: a write at most every paceMs (the create's read-back between them is paced too).
            for (size_t i = 1; i < writes.size(); ++i) CHECK(writes[i].at - writes[i - 1].at >= kPace - 20);
        }
        CHECK(FakeYtm::countOf(all, "browse") == 1);   // the created list's rows read back
    }
    {
        const auto& l = r.sync.ledger();
        CHECK(l.likes.size() == 4 && !l.like("vidA2") && l.like("vidA1") && l.like("vidA1")->sources == std::vector<std::string>{"local"});
        const ytms::List* list = l.list("pl:one");
        CHECK(list && list->playlistId == "PLsync1" && list->name == "Yol" && list->items.size() == 3);
        if (list && list->items.size() == 3)
            for (const auto& it : list->items) CHECK(!it.setVideoId.empty() && it.setVideoId.rfind("SV", 0) == 0);
    }
    r.sync.save(true);
    {
        const std::string raw = readAll(file);
        CHECK(!raw.empty() && raw.find("sapisid-TEST_value") == std::string::npos && raw.find("SAPISIDHASH") == std::string::npos);
        YtmSync again(file);
        again.load();
        CHECK(again.likedOn() && again.listPicked("pl:one") && again.confirmed() && again.queued() == 0);
        CHECK(again.ledger().likes.size() == 4 && again.ledger().list("pl:one") && again.ledger().list("pl:one")->items.size() == 3);
        CHECK(again.likedOnYtm().size() == 230);
    }

    // ---- A small change: sent at once, no question asked, no new read of the account's likes.
    r.desired.liked->videos.push_back("vidA6");
    r.desired.lists[0].videos.push_back("vidB4");
    at = server.mark();
    r.sync.syncNow();
    CHECK(r.settle());
    {
        const auto all = server.since(at);
        CHECK(r.confirmAsks == 1 && r.sync.phase() == YtmSync::Phase::Idle);
        CHECK(FakeYtm::countOf(all, "browse") == 0 && FakeYtm::countOf(all, "like/like") == 1);
        const auto writes = FakeYtm::writesOf(all);
        CHECK(writes.size() == 2);
        if (writes.size() == 2) {
            const auto& e = writes[0];
            CHECK(e.endpoint == "browse/edit_playlist" && e.body.value("playlistId", "") == "PLsync1");
            CHECK(e.body["actions"].size() == 1 && e.body["actions"][0].value("action", "") == "ACTION_ADD_VIDEO" &&
                  e.body["actions"][0].value("addedVideoId", "") == "vidB4" &&
                  e.body["actions"][0].value("dedupeOption", "") == "DEDUPE_OPTION_SKIP");
            CHECK(writes[1].body["target"].value("videoId", "") == "vidA6");
        }
        CHECK(r.sync.ledger().list("pl:one")->items.size() == 4 && r.sync.ledger().likes.size() == 5);
    }

    // ---- "Yanlış eşleşme mi?": A3 and B2 were the wrong videos. The new ones go in, the old ones (ShadeTube's) go.
    const std::string b2Row = [&] {
        for (const auto& it : r.sync.ledger().list("pl:one")->items)
            if (it.videoId == "vidB2") return it.setVideoId;
        return std::string{};
    }();
    std::replace(r.desired.liked->videos.begin(), r.desired.liked->videos.end(), std::string("vidA3"), std::string("vidA9"));
    std::replace(r.desired.lists[0].videos.begin(), r.desired.lists[0].videos.end(), std::string("vidB2"), std::string("vidB9"));
    at = server.mark();
    r.sync.syncSoon(0);
    CHECK(r.settle());
    {
        const auto writes = FakeYtm::writesOf(server.since(at));
        CHECK(writes.size() == 4);
        if (writes.size() == 4) {
            CHECK(writes[0].endpoint == "browse/edit_playlist" && writes[0].body["actions"][0].value("addedVideoId", "") == "vidB9");
            CHECK(writes[1].endpoint == "like/like" && writes[1].body["target"].value("videoId", "") == "vidA9");
            CHECK(writes[2].endpoint == "browse/edit_playlist" && writes[2].body["actions"][0].value("action", "") == "ACTION_REMOVE_VIDEO" &&
                  writes[2].body["actions"][0].value("removedVideoId", "") == "vidB2" &&
                  writes[2].body["actions"][0].value("setVideoId", "") == b2Row && !b2Row.empty());
            CHECK(writes[3].endpoint == "like/removelike" && writes[3].body["target"].value("videoId", "") == "vidA3");
        }
        CHECK(!server.isLiked("vidA3") && server.isLiked("vidA9"));
        const auto rows = server.playlist("PLsync1");
        CHECK(rows.size() == 4 && std::none_of(rows.begin(), rows.end(), [](const auto& x) { return x.v == "vidB2"; }));
        CHECK(!r.sync.ledger().like("vidA3") && r.sync.ledger().like("vidA9"));
    }

    // ---- The user's own: a corrected match of A2 (liked by the user) never unlikes A2; the user's own row in the list
    // and its own likes stay when ShadeTube's songs leave.
    server.addOwnRow("PLsync1", "vidU", "SVuser");
    std::replace(r.desired.liked->videos.begin(), r.desired.liked->videos.end(), std::string("vidA2"), std::string("vidA10"));
    std::erase(r.desired.lists[0].videos, std::string("vidB1"));
    at = server.mark();
    r.sync.syncNow();
    CHECK(r.settle());
    {
        const auto all = server.since(at);
        CHECK(FakeYtm::countOf(all, "like/removelike") == 0 && FakeYtm::countOf(all, "like/like") == 1);
        CHECK(server.isLiked("vidA2") && server.isLiked("vidA10"));
        const auto rows = server.playlist("PLsync1");
        CHECK(std::any_of(rows.begin(), rows.end(), [](const auto& x) { return x.v == "vidU"; }));
        CHECK(std::none_of(rows.begin(), rows.end(), [](const auto& x) { return x.v == "vidB1"; }));
        for (const auto& w : FakeYtm::writesOf(all))
            if (w.endpoint == "browse/edit_playlist")
                for (const auto& a : w.body["actions"]) CHECK(a.value("removedVideoId", "") != "vidU");
    }

    // ---- No removals from an incomplete or an empty listing, nor while it could not be listed.
    const auto keepLiked = r.desired.liked->videos;
    r.desired.liked->videos = {"vidA1"};
    r.desired.liked->complete = false;
    at = server.mark();
    r.sync.syncNow();
    CHECK(r.settle());
    r.desired.liked->videos.clear();
    r.desired.liked->complete = true;
    r.sync.syncNow();
    CHECK(r.settle());
    r.desired.liked->videos = {"vidA1"};
    r.desired.liked->listed = false;
    r.sync.syncNow();
    CHECK(r.settle());
    CHECK(FakeYtm::writesOf(server.since(at)).empty());
    r.desired.liked->listed = true;
    r.desired.liked->videos = keepLiked;

    // ---- A large change waits for a confirmation; a 429 stops it; a restart goes on where it stopped.
    for (const auto& v : ids("vidL", 0, 22)) r.desired.liked->videos.push_back(v);
    at = server.mark();
    r.sync.syncNow();
    CHECK(r.settle());
    CHECK(r.sync.phase() == YtmSync::Phase::Confirm && r.confirmAsks == 2 && r.lastAsked);
    CHECK(r.sync.pending() && r.sync.pending()->likes == 22);
    CHECK(FakeYtm::writesOf(server.since(at)).empty());
    server.fail("like/like", 429, 1, 3);   // the 4th like is refused
    r.sync.confirm();
    CHECK(pumpUntil([&] { return r.sync.phase() == YtmSync::Phase::Stopped; }, 20'000));
    CHECK(r.sync.stopReason() == ytms::Stop::RateLimited && r.stops.size() == 1 && r.stops[0] == ytms::Stop::RateLimited);
    CHECK(r.sync.queued() == 19 && r.sync.done() == 3);
    pumpFor(kPace * 4);
    CHECK(FakeYtm::countOf(server.since(at), "like/like") == 4);   // stopped: no loop
    r.sync.tick();
    pumpFor(kPace * 2);
    CHECK(FakeYtm::countOf(server.since(at), "like/like") == 4);   // a 429 waits for "Sürdür" or a restart
    r.sync.shutdown();
    {
        Rig r2(server, file, kPace);
        r2.desired = r.desired;
        r2.sync.load();
        CHECK(r2.sync.queued() == 19 && r2.sync.stopReason() == ytms::Stop::None);   // a 429 has passed by the next start
        r2.sync.syncSoon(0);   // the app's first pass after its start
        CHECK(r2.settle());
        CHECK(r2.confirmAsks == 0 && r2.sync.phase() == YtmSync::Phase::Idle && r2.sync.queued() == 0);
        const auto all = server.since(at);
        CHECK(FakeYtm::countOf(all, "like/like") == 23);   // 22 likes, one of them asked twice (the 429)
        for (const auto& v : ids("vidL", 0, 22)) CHECK(server.isLiked(v) && r2.sync.ledger().like(v));
        CHECK(FakeYtm::countOf(all, "browse") == 0);

        // ---- A 401: the session refused; it waits for a new sign-in, then goes on.
        r2.desired.liked->videos.push_back("vidS1");
        server.fail("like/like", 401, 1);
        at = server.mark();
        r2.sync.syncNow();
        CHECK(pumpUntil([&] { return r2.sync.phase() == YtmSync::Phase::Stopped; }, 10'000));
        CHECK(r2.sync.stopReason() == ytms::Stop::SignedOut && r2.refusals == 1);
        r2.signedIn = false;   // YtmHistory now hands out no session
        r2.sync.tick();
        pumpFor(kPace * 2);
        CHECK(r2.sync.phase() == YtmSync::Phase::Stopped && FakeYtm::countOf(server.since(at), "like/like") == 1);
        r2.signedIn = true;    // signed in again
        r2.sync.tick();
        CHECK(r2.settle());
        CHECK(r2.sync.phase() == YtmSync::Phase::Idle && server.isLiked("vidS1") && r2.sync.ledger().like("vidS1"));

        // ---- An answer that isn't what was expected stops the queue (once: no loop); "Sürdür" tries again.
        r2.sync.setListPicked("pl:two", "İkinci", true);
        r2.desired.lists.push_back(wanted("pl:two", {"vidC1", "vidC2"}, "İkinci"));
        server.noPlaylistId = true;
        at = server.mark();
        r2.sync.syncNow();
        CHECK(pumpUntil([&] { return r2.sync.phase() == YtmSync::Phase::Stopped; }, 10'000));
        CHECK(r2.sync.stopReason() == ytms::Stop::Unexpected && r2.stops.back() == ytms::Stop::Unexpected);
        pumpFor(kPace * 4);
        r2.sync.tick();
        pumpFor(kPace * 2);
        CHECK(FakeYtm::countOf(server.since(at), "playlist/create") == 1);
        server.noPlaylistId = false;
        r2.sync.resume();
        CHECK(r2.settle());
        CHECK(r2.sync.phase() == YtmSync::Phase::Idle && r2.sync.ledger().list("pl:two") &&
              r2.sync.ledger().list("pl:two")->items.size() == 2);

        // ---- Network errors (503) are tried again, then it goes through.
        r2.desired.liked->videos.push_back("vidN1");
        server.fail("like/like", 503, 2);
        at = server.mark();
        r2.sync.syncNow();
        CHECK(r2.settle());
        CHECK(r2.sync.phase() == YtmSync::Phase::Idle && server.isLiked("vidN1"));
        CHECK(FakeYtm::countOf(server.since(at), "like/like") == 3);
        // ... and after two retries it stops instead of looping.
        r2.desired.liked->videos.push_back("vidN2");
        server.fail("like/like", 503, 10);
        at = server.mark();
        r2.sync.syncNow();
        CHECK(pumpUntil([&] { return r2.sync.phase() == YtmSync::Phase::Stopped; }, 15'000));
        CHECK(r2.sync.stopReason() == ytms::Stop::Network && FakeYtm::countOf(server.since(at), "like/like") == 3);
        server.fail("like/like", 503, 0);
        r2.sync.resume();
        CHECK(r2.settle());
        CHECK(server.isLiked("vidN2"));

        // ---- Turning a collection off: its queued writes go, nothing it sent is undone.
        for (const auto& v : ids("vidM", 0, 25)) r2.desired.liked->videos.push_back(v);
        r2.sync.syncNow();
        CHECK(r2.settle());
        CHECK(r2.sync.phase() == YtmSync::Phase::Confirm);
        at = server.mark();
        r2.sync.confirm();
        CHECK(pumpUntil([&] { return FakeYtm::countOf(server.since(at), "like/like") >= 2; }, 10'000));
        r2.sync.setLikedOn(false);
        CHECK(r2.settle());
        const size_t likesSent = FakeYtm::countOf(server.since(at), "like/like");
        CHECK(likesSent >= 2 && likesSent <= 4);
        pumpFor(1700);   // the pass the change starts (1.5 s) does nothing for likes
        CHECK(FakeYtm::countOf(server.since(at), "like/like") == likesSent && FakeYtm::countOf(server.since(at), "like/removelike") == 0);
        r2.sync.setLikedOn(true);
        r2.sync.decline();

        // ---- Another YouTube Music account: a new ledger; the old one's entries are never touched there.
        r2.sync.setLikedOn(false);
        r2.sync.setListPicked("pl:two", "", false);
        pumpFor(1700);
        r2.account = "@other";
        r2.sync.setLikedOn(true);
        at = server.mark();
        CHECK(pumpUntil([&] { return r2.sync.phase() == YtmSync::Phase::Confirm; }, 10'000));
        CHECK(r2.sync.ledger().likes.empty() && r2.sync.ledger().lists.empty() && !r2.sync.confirmed());
        const auto all2 = server.since(at);
        CHECK(FakeYtm::writesOf(all2).empty() && FakeYtm::countOf(all2, "browse") == 3);   // its likes read anew
        r2.sync.shutdown();
    }
    server.stop();
}

// A state file from a version that still synced Spotify playlists.
static void testOldSpotifyLists(const std::filesystem::path& dir) {
    std::printf("old Spotify list picks:\n");
    const auto file = dir / "ytmsync-old.json";
    const json queue = json::array({
        ytms::toJson(ytms::Op{ytms::OpKind::Add, "spotify:playlist:abc", {}, {"s1", "s2"}, {}}),
        ytms::toJson(ytms::Op{ytms::OpKind::Remove, "spotify:playlist:abc", {}, {}, {{"s3", "SV3"}}}),
        ytms::toJson(ytms::Op{ytms::OpKind::Add, "pl:one", {}, {"p1"}, {}}),
        ytms::toJson(ytms::Op{ytms::OpKind::Like, "spotify:user:x", {}, {"v1"}, {}}),
        ytms::toJson(ytms::Op{ytms::OpKind::Unlike, "local", {}, {"v2"}, {}}),
    });
    const json state = {{"v", 1},
                        {"liked", true},
                        {"lists", json::array({{{"key", "spotify:playlist:abc"}, {"name", "Eski"}},
                                               {{"key", "pl:one"}, {"name", "Yol"}}})},
                        {"account", "@testuser"},
                        {"confirmed", true},
                        {"queue", queue}};
    {
        std::ofstream f(file, std::ios::binary);
        f << state.dump();
    }
    YtmSync s(file);
    s.load();
    CHECK(s.lists().size() == 1 && s.listPicked("pl:one") && !s.listPicked("spotify:playlist:abc"));
    CHECK(s.likedOn() && s.confirmed());
    CHECK(s.queued() == 3);   // the add to "pl:one" and both likes
}

// The default pace: about a second between writes.
static void testDefaultPace(const std::filesystem::path& dir) {
    std::printf("default pace:\n");
    FakeYtm server;
    CHECK(server.start());
    Rig r(server, dir / "ytmsync-pace.json", 1000);
    r.sync.paceMs = YtmSync(dir / "unused.json").paceMs;
    CHECK(r.sync.paceMs == 1000);
    r.sync.load();
    r.desired.liked = wanted("local", {"p1", "p2", "p3"});
    r.sync.setLikedOn(true);
    CHECK(pumpUntil([&] { return r.sync.phase() == YtmSync::Phase::Confirm; }, 10'000));
    r.sync.confirm();
    CHECK(r.settle());
    const auto writes = FakeYtm::writesOf(server.seen());
    CHECK(writes.size() == 3);
    for (size_t i = 1; i < writes.size(); ++i) CHECK(writes[i].at - writes[i - 1].at >= 950);
    r.sync.shutdown();
    server.stop();
}

int main() {
    testenv::utf8Console();
#ifndef _WIN32
    setvbuf(stdout, nullptr, _IOLBF, 0);
    secret::useDerivedKeyOnly(true);   // never the user's keyring
#endif
    const auto dir = testenv::tempDir() / std::format("shadetube_ytmsync_test_{}", testenv::pid());
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir);
    testenv::setEnv("SHADETUBE_DATA_DIR", dir);
    log::init();

    ThreadPool pool(4);
    ThreadPool::setShared(&pool);
    Dispatcher::init();

    testPlan();
    testJson();
    testAnswers();
    testEngine(dir);
    testOldSpotifyLists(dir);
    testDefaultPace(dir);

    Dispatcher::shutdown();
    ThreadPool::setShared(nullptr);
    log::shutdown();
    // The log names what happened, never the session.
    {
        std::string logs;
        for (const auto& e : std::filesystem::recursive_directory_iterator(dir, ec))
            if (e.path().filename().string().find("shadetube") != std::string::npos) logs += readAll(e.path());
        CHECK(logs.find("ytmsync") != std::string::npos);
        CHECK(logs.find("sapisid-TEST_value") == std::string::npos && logs.find("SAPISIDHASH") == std::string::npos);
    }
    std::filesystem::remove_all(dir, ec);
    std::printf(g_failures ? "\n%d FAILURE(S)\n" : "\nALL PASSED\n", g_failures);
    return g_failures ? 1 : 0;
}
