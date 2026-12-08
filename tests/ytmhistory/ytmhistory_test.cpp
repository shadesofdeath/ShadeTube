// ytmhistory_test: checks for app/YtmHistory (the YouTube Music listening history, issue #3). Offline throughout.
//
//   helpers : pasted sessions (a Cookie header, a header block, "Copy as cURL" in bash and cmd quoting), the signed-in
//             check, Set-Cookie refreshes, SHA-1 / SAPISIDHASH known answers (computed independently with Python's
//             hashlib), the cpn, the player answer's history URL, logged-out answers, the account menu, LoginSpec's
//             whole-jar capture.
//   service : against a local fake music.youtube.com (SHADETUBE_YTM_BASE's stand-in, YtmHistory::base): a session that
//             is not signed in, one Google refuses, one it accepts (the account's name, refreshed cookies, kept
//             encrypted), plays sent with the session's headers (player as WEB_REMIX, then the ping with ver=2,
//             c=WEB_REMIX and a cpn), repeats, an unplayable video skipped, an outage retried with the next play, a
//             play that keeps failing dropped, a refused session holding plays until the next sign-in, the stored
//             session read back, and disconnecting.
//
// The profile is a temp folder (SHADETUBE_DATA_DIR); Linux seals with the derived key, never the user's keyring. No
// real Google account or server is involved, and no session value is printed.
#include "app/LoginWindow.h"
#include "app/YtmHistory.h"
#include "core/Dispatcher.h"
#include "core/ThreadPool.h"
#include "../TestSocket.h"
#include "../TestEnv.h"

#include <nlohmann/json.hpp>

#ifndef _WIN32
#include "core/Secret.h"
#endif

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

// Runs the UI-thread queue (st::async continuations) until pred() or the timeout.
template <class Pred>
static bool pumpUntil(Pred pred, int timeoutMs) {
    const auto end = testenv::tickMs() + static_cast<unsigned long long>(timeoutMs);
    while (!pred()) {
        if (testenv::tickMs() >= end) return false;
        testenv::pumpUi();
        if (pred()) break;
        testenv::sleepMs(10);
    }
    return true;
}

static void pumpFor(int ms) {
    const auto end = testenv::tickMs() + static_cast<unsigned long long>(ms);
    while (testenv::tickMs() < end) {
        testenv::pumpUi();
        testenv::sleepMs(10);
    }
}

// ---- helpers ---------------------------------------------------------------------------------------------------------

static void testParse() {
    std::printf("pasted sessions:\n");
    auto names = [](const ytmh::Cookies& jar) {
        std::string out;
        for (const auto& [n, v] : jar) out += n + "=" + v + "|";
        return out;
    };
    CHECK(names(ytmh::parseCookies("a=1; SAPISID=x/y; SID=s")) == "a=1|SAPISID=x/y|SID=s|");
    CHECK(names(ytmh::parseCookies("Cookie: a=1; b=2")) == "a=1|b=2|");
    CHECK(names(ytmh::parseCookies("  cookie:   a=1;b=2;  \r\n")) == "a=1|b=2|");
    CHECK(names(ytmh::parseCookies("a=b=c; d=")) == "a=b=c|d=|");   // '=' inside a value; an empty value
    // A block of request headers (DevTools' "Copy request headers"); Set-Cookie lines are not the session.
    CHECK(names(ytmh::parseCookies("accept: */*\r\nset-cookie: z=9\r\ncookie: a=1; b=2\r\nuser-agent: Mozilla/5.0 (X)\r\n")) ==
          "a=1|b=2|");
    // "Copy as cURL" (bash): -H 'cookie: ...'.
    CHECK(names(ytmh::parseCookies("curl 'https://music.youtube.com/youtubei/v1/browse?prettyPrint=false' \\\n"
                                   "  -H 'accept: */*' \\\n  -H 'cookie: a=1; SAPISID=q' \\\n  -H 'origin: x'")) ==
          "a=1|SAPISID=q|");
    // cURL with -b.
    CHECK(names(ytmh::parseCookies("curl 'https://music.youtube.com/' -b 'a=1; b=2' -H 'x: y'")) == "a=1|b=2|");
    // "Copy as cURL (cmd)": ^" quotes, ^-escaped characters.
    CHECK(names(ytmh::parseCookies("curl ^\"https://music.youtube.com/^\" ^\n  -H ^\"cookie: a=1; b=x^%^3D^\" ^\n  -H ^\"x: y^\"")) ==
          "a=1|b=x%3D|");
    CHECK(ytmh::parseCookies("").empty());
    CHECK(ytmh::parseCookies("hello world").empty());
    CHECK(ytmh::parseCookies("not a cookie=1").empty());   // a space in the name

    std::printf("signed-in check, SAPISID:\n");
    CHECK(ytmh::looksSignedIn(ytmh::parseCookies("SAPISID=a; SID=b")));
    CHECK(ytmh::looksSignedIn(ytmh::parseCookies("__Secure-3PAPISID=a; __Secure-3PSID=b")));
    CHECK(!ytmh::looksSignedIn(ytmh::parseCookies("SID=b; HSID=c")));
    CHECK(!ytmh::looksSignedIn(ytmh::parseCookies("SAPISID=a; PREF=x")));
    CHECK(!ytmh::looksSignedIn(ytmh::parseCookies("SAPISID=; SID=b")));
    CHECK(ytmh::sapisidOf(ytmh::parseCookies("__Secure-3PAPISID=c; SAPISID=a")) == "a");
    CHECK(ytmh::sapisidOf(ytmh::parseCookies("__Secure-3PAPISID=c")) == "c");
    CHECK(ytmh::cookieValue(ytmh::parseCookies("a=1; a=2"), "a") == "1");
    CHECK(ytmh::joinCookies(ytmh::parseCookies("a=1;b=2")) == "a=1; b=2");

    std::printf("Set-Cookie refresh:\n");
    ytmh::Cookies jar = ytmh::parseCookies("SID=s; __Secure-3PSIDTS=old; PREF=p");
    CHECK(!ytmh::refreshCookies(jar, {}));
    CHECK(!ytmh::refreshCookies(jar, {"NEW=1; Path=/", "SID=s; Path=/"}));   // a cookie it lacks; the same value
    CHECK(!ytmh::refreshCookies(jar, {"SID=EXPIRED; Max-Age=0", "PREF=x; Max-Age=0", "PREF=y; max-age=-1",
                                      "PREF=z; Expires=Thu, 01 Jan 1970 00:00:01 GMT", "PREF=; Path=/"}));
    CHECK(ytmh::refreshCookies(jar, {"__Secure-3PSIDTS=new; Domain=.youtube.com; Path=/; Secure; HttpOnly"}));
    CHECK(ytmh::joinCookies(jar) == "SID=s; __Secure-3PSIDTS=new; PREF=p");
}

static void testHashes() {
    std::printf("SHA-1, SAPISIDHASH, cpn:\n");
    CHECK(ytmh::sha1Hex("") == "da39a3ee5e6b4b0d3255bfef95601890afd80709");
    CHECK(ytmh::sha1Hex("abc") == "a9993e364706816aba3e25717850c26c9cd0d89d");
    // hashlib.sha1(b'1700000000 sapisid-TEST_value https://music.youtube.com').hexdigest()
    CHECK(ytmh::sapisidHash("sapisid-TEST_value", "https://music.youtube.com", 1700000000) ==
          "SAPISIDHASH 1700000000_1392822e1c954a76607607b733052eeaba7f20fc");
    const std::string a = ytmh::makeCpn(), b = ytmh::makeCpn();
    CHECK(a.size() == 16 && b.size() == 16 && a != b);
    CHECK(a.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") == std::string::npos);
}

static void testAnswers() {
    std::printf("player / account answers:\n");
    const json player = json::parse(R"({"playbackTracking":{"videostatsPlaybackUrl":{"baseUrl":
        "https://s.youtube.com/api/stats/playback?cl=1&docid=abc&ei=x"},"videostatsWatchtimeUrl":{"baseUrl":"https://w"}}})");
    CHECK(ytmh::playbackUrlFrom(player) == "https://s.youtube.com/api/stats/playback?cl=1&docid=abc&ei=x");
    CHECK(ytmh::playbackUrlFrom(json::parse(R"({"playabilityStatus":{"status":"ERROR"}})")).empty());
    CHECK(ytmh::playbackUrlFrom(json::parse(R"({"playbackTracking":{"videostatsPlaybackUrl":{"baseUrl":"file:///x"}}})")).empty());
    CHECK(ytmh::playbackUrlFrom(json::array()).empty());
    CHECK(ytmh::pingUrl("https://s/api?a=1", "CPN") == "https://s/api?a=1&ver=2&c=WEB_REMIX&cpn=CPN");
    CHECK(ytmh::pingUrl("https://s/api", "CPN") == "https://s/api?ver=2&c=WEB_REMIX&cpn=CPN");

    CHECK(ytmh::loggedOut(json::parse(R"({"responseContext":{"mainAppWebResponseContext":{"loggedOut":true}}})")));
    CHECK(!ytmh::loggedOut(json::parse(R"({"responseContext":{"mainAppWebResponseContext":{"loggedOut":false}}})")));
    CHECK(!ytmh::loggedOut(json::parse(R"({"responseContext":{}})")));
    CHECK(!ytmh::loggedOut(json::parse("[1]")));

    const auto acc = ytmh::accountFrom(json::parse(R"({"actions":[{"openPopupAction":{"popup":{"multiPageMenuRenderer":
        {"header":{"activeAccountHeaderRenderer":{"accountName":{"runs":[{"text":"Ada "},{"text":"Lovelace"}]},
        "channelHandle":{"simpleText":"@ada"}}}}}}}]})"));
    CHECK(acc && acc->name == "Ada Lovelace" && acc->handle == "@ada");
    const auto noHandle = ytmh::accountFrom(json::parse(R"({"activeAccountHeaderRenderer":{"accountName":{"simpleText":"X"}}})"));
    CHECK(noHandle && noHandle->name == "X" && noHandle->handle.empty());
    CHECK(!ytmh::accountFrom(json::parse(R"({"activeAccountHeaderRenderer":{"accountName":{"runs":[]}}})")));
    CHECK(!ytmh::accountFrom(json::parse(R"({"responseContext":{}})")));
}

static void testLoginSpec() {
    std::printf("sign-in window spec:\n");
    const LoginSpec s = YtmHistory::loginSpec();
    CHECK(s.startUrl.rfind("https://accounts.google.com/", 0) == 0);
    CHECK(s.cookieUrl == "https://music.youtube.com");
    CHECK(s.wholeJar && s.logTag == "ytmhistory");
    CHECK(s.startUrlEnv == "SHADETUBE_YTM_LOGIN_URL" && s.cookieUrlEnv == "SHADETUBE_YTM_LOGIN_COOKIE_URL");
    CHECK(loginCookies(s, {{"PREF", "p"}, {"SID", "s"}}).empty());   // not all required yet
    CHECK(loginCookies(s, {{"PREF", "p"}, {"SAPISID", ""}, {"SID", "s"}}).empty());
    CHECK(loginCookies(s, {{"PREF", "p"}, {"SAPISID", "a"}, {"SID", "s"}}) == "PREF=p; SAPISID=a; SID=s");
    // The pasted-session parser reads what the window hands over.
    CHECK(ytmh::looksSignedIn(ytmh::parseCookies(loginCookies(s, {{"SAPISID", "a"}, {"SID", "s"}}))));
    // Without wholeJar: the first required cookie's value only, once every required one is set.
    LoginSpec one;
    one.required = {"token", "SID"};
    CHECK(loginCookies(one, {{"x", "1"}, {"token", "v"}}).empty());
    CHECK(loginCookies(one, {{"x", "1"}, {"SID", "s"}, {"token", "v"}}) == "v");
    CHECK(loginCookies(LoginSpec{}, {{"x", "1"}}).empty());   // nothing required: never done
}

// ---- a fake music.youtube.com ----------------------------------------------------------------------------------------

struct Seen {
    std::string method, path, body;
    std::map<std::string, std::string> headers;   // lower-case names
    std::map<std::string, std::string> cookies;
};

static std::string at(const std::map<std::string, std::string>& m, const std::string& key) {
    const auto it = m.find(key);
    return it == m.end() ? std::string{} : it->second;
}

// Routes (every answer closes the connection):
//   POST /youtubei/v1/account/account_menu  the account (SID=good), else a logged-out answer; refreshes
//                                           __Secure-3PSIDTS, tries to add / expire others (ignored)
//   POST /youtubei/v1/player                503 while failPlayer, logged out while logoutAll or not SID=good,
//                                           "unplayable*" -> playabilityStatus ERROR, "broken*" -> 503 always,
//                                           else the history URL /api/stats/playback?docid=<id>
//   GET  /api/stats/playback                204
class FakeYtm {
public:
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
    size_t count(const std::string& pathPrefix) {
        std::lock_guard lock(mu_);
        size_t n = 0;
        for (const auto& s : seen_)
            if (s.path.rfind(pathPrefix, 0) == 0) ++n;
        return n;
    }
    std::vector<Seen> pings() {
        std::vector<Seen> out;
        for (auto& s : seen())
            if (s.path.rfind("/api/stats/playback", 0) == 0) out.push_back(std::move(s));
        return out;
    }

    std::atomic<bool> failPlayer{false};
    std::atomic<bool> logoutAll{false};

private:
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

    void reply(SOCKET c, int status, const std::string& body, const std::vector<std::string>& setCookies = {}) {
        const char* reason = status == 200 ? "OK" : status == 204 ? "No Content" : status == 503 ? "Service Unavailable" : "Not Found";
        std::string head = std::format("HTTP/1.1 {} {}\r\n", status, reason);
        if (status != 204) head += std::format("Content-Type: application/json\r\nContent-Length: {}\r\n", body.size());
        for (const auto& sc : setCookies) head += "Set-Cookie: " + sc + "\r\n";
        head += "Connection: close\r\n\r\n";
        const std::string all = head + (status == 204 ? std::string{} : body);
        send(c, all.data(), static_cast<int>(all.size()), 0);
    }

    void serve(SOCKET c) {
        std::string req;
        char buf[4096];
        size_t headEnd;
        while ((headEnd = req.find("\r\n\r\n")) == std::string::npos) {
            const int n = recv(c, buf, sizeof buf, 0);
            if (n <= 0 || req.size() > 65536) return;
            req.append(buf, static_cast<size_t>(n));
        }
        Seen s;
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
        const size_t length = s.headers.contains("content-length") ? std::stoul(at(s.headers, "content-length")) : 0;
        s.body = req.substr(headEnd + 4);
        while (s.body.size() < length) {
            const int n = recv(c, buf, sizeof buf, 0);
            if (n <= 0) return;
            s.body.append(buf, static_cast<size_t>(n));
        }
        for (const auto& [n, v] : ytmh::parseCookies(at(s.headers, "cookie"))) s.cookies.emplace(n, v);
        {
            std::lock_guard lock(mu_);
            seen_.push_back(s);
        }
        const bool good = at(s.cookies, "SID") == "good" && !logoutAll;
        const std::string loggedOut = R"({"responseContext":{"mainAppWebResponseContext":{"loggedOut":true}}})";
        if (s.path.rfind("/youtubei/v1/account/account_menu", 0) == 0) {
            if (!good) return reply(c, 200, loggedOut);
            reply(c, 200,
                  R"({"responseContext":{"mainAppWebResponseContext":{"loggedOut":false}},"actions":[{"openPopupAction":)"
                  R"({"popup":{"multiPageMenuRenderer":{"header":{"activeAccountHeaderRenderer":{"accountName":)"
                  R"({"runs":[{"text":"Test User"}]},"channelHandle":{"runs":[{"text":"@testuser"}]}}}}}}}]})",
                  {"__Secure-3PSIDTS=new; Domain=.youtube.com; Path=/; Secure; HttpOnly", "BRANDNEW=1; Path=/",
                   "SID=EXPIRED; Max-Age=0"});
        } else if (s.path.rfind("/youtubei/v1/player", 0) == 0) {
            const json body = json::parse(s.body, nullptr, false);
            const std::string id = body.is_object() ? body.value("videoId", "") : "";
            if (failPlayer || id.rfind("broken", 0) == 0) return reply(c, 503, "{}");
            if (!good) return reply(c, 200, loggedOut);
            if (id.rfind("unplayable", 0) == 0)
                return reply(c, 200, R"({"playabilityStatus":{"status":"ERROR","reason":"Video unavailable"}})");
            reply(c, 200, json{{"playabilityStatus", {{"status", "OK"}}},
                               {"playbackTracking",
                                {{"videostatsPlaybackUrl", {{"baseUrl", base() + "/api/stats/playback?ns=yt&docid=" + id}}}}}}
                              .dump());
        } else if (s.path.rfind("/api/stats/playback", 0) == 0) {
            reply(c, 204, {});
        } else {
            reply(c, 404, "{}");
        }
    }

    SOCKET listen_ = INVALID_SOCKET;
    unsigned short port_ = 0;
    std::thread thread_;
    std::mutex mu_;
    std::vector<Seen> seen_;
};

static std::string queryValue(const std::string& path, const std::string& key) {
    const size_t q = path.find('?');
    if (q == std::string::npos) return {};
    for (size_t at = q + 1; at < path.size();) {
        size_t end = path.find('&', at);
        if (end == std::string::npos) end = path.size();
        const std::string part = path.substr(at, end - at);
        if (part.rfind(key + "=", 0) == 0) return part.substr(key.size() + 1);
        at = end + 1;
    }
    return {};
}

static std::string readAll(const std::filesystem::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

// ---- the service -----------------------------------------------------------------------------------------------------

static void testService(const std::filesystem::path& dir) {
    std::printf("service (fake music.youtube.com):\n");
    FakeYtm server;
    CHECK(server.start());
    const auto store = dir / "ytmusic.dat";
    constexpr int64_t kNow = 1700000000;

    // A sign-in window's folder left behind by a crash is removed at load().
    std::filesystem::create_directories(YtmHistory::loginDir());
    { std::ofstream(YtmHistory::loginDir() / "Cookies") << "x"; }

    YtmHistory h(store);
    h.base = server.base();
    h.clock = [] { return kNow; };
    int changes = 0;
    h.onChanged = [&changes] { ++changes; };
    h.load();
    CHECK(!std::filesystem::exists(YtmHistory::loginDir()));
    CHECK(!h.connected() && !h.needsSignIn());

    // Not a signed-in session: refused at once, nothing asked.
    bool called = false, ok = true;
    std::wstring msg;
    h.connect("PREF=x; HSID=y", [&](bool o, std::wstring m) { called = true, ok = o, msg = std::move(m); });
    CHECK(called && !ok && !msg.empty());
    CHECK(server.seen().empty());

    // Google refuses it (logged out).
    called = false;
    h.connect("Cookie: SAPISID=sap; SID=stale", [&](bool o, std::wstring m) { called = true, ok = o, msg = std::move(m); });
    CHECK(pumpUntil([&] { return called; }, 10'000));
    CHECK(!ok && !h.connected());
    CHECK(!std::filesystem::exists(store));

    // Accepted: the account's name, kept encrypted.
    called = false;
    h.connect("curl 'https://music.youtube.com/' -H 'cookie: SAPISID=sapisid-TEST_value; SID=good; __Secure-3PSIDTS=old'",
              [&](bool o, std::wstring m) { called = true, ok = o, msg = std::move(m); });
    CHECK(pumpUntil([&] { return called; }, 10'000));
    CHECK(ok && msg == L"Test User");
    CHECK(h.connected() && !h.needsSignIn());
    CHECK(h.accountName() == "Test User" && h.accountHandle() == "@testuser");
    CHECK(changes >= 1);
    CHECK(std::filesystem::exists(store));
    {
        const std::string raw = readAll(store);
        CHECK(!raw.empty() && raw.find("sapisid-TEST_value") == std::string::npos && raw.find("Test User") == std::string::npos);
    }
    {
        const auto all = server.seen();
        CHECK(!all.empty());
        if (!all.empty()) {
            const Seen& m = all.back();
            CHECK(m.method == "POST" && m.path == "/youtubei/v1/account/account_menu?prettyPrint=false");
            CHECK(at(m.headers, "authorization") == "SAPISIDHASH 1700000000_1392822e1c954a76607607b733052eeaba7f20fc");
            CHECK(at(m.headers, "origin") == "https://music.youtube.com" && at(m.headers, "x-goog-authuser") == "0");
            CHECK(at(m.headers, "x-youtube-client-name") == "67");
            const json b = json::parse(m.body, nullptr, false);
            CHECK(b.is_object() && b["context"]["client"]["clientName"] == "WEB_REMIX");
        }
    }

    // Off: nothing is queued or sent.
    h.enabled = false;
    h.report("vidOK00001", "A - Off");
    CHECK(h.pending() == 0);
    h.enabled = true;

    // A play: player (with the refreshed cookie), then the ping.
    const size_t before = server.seen().size();
    h.report("vidOK00001", "A - One");
    CHECK(pumpUntil([&] { return h.sentThisRun() == 1; }, 10'000));
    CHECK(h.pending() == 0);
    {
        const auto all = server.seen();
        CHECK(all.size() == before + 2);
        if (all.size() == before + 2) {
            const Seen& p = all[before];
            CHECK(p.method == "POST" && p.path == "/youtubei/v1/player?prettyPrint=false");
            const json b = json::parse(p.body, nullptr, false);
            CHECK(b.is_object() && b.value("videoId", "") == "vidOK00001" && b.value("racyCheckOk", false) &&
                  b.value("contentCheckOk", false));
            CHECK(at(p.cookies, "__Secure-3PSIDTS") == "new");   // refreshed by the account menu's answer
            CHECK(at(p.cookies, "SID") == "good");               // "SID=EXPIRED; Max-Age=0" ignored
            CHECK(!p.cookies.contains("BRANDNEW"));         // only cookies the session had
            const Seen& g = all[before + 1];
            CHECK(g.method == "GET" && queryValue(g.path, "docid") == "vidOK00001" && queryValue(g.path, "ns") == "yt");
            CHECK(queryValue(g.path, "ver") == "2" && queryValue(g.path, "c") == "WEB_REMIX");
            CHECK(queryValue(g.path, "cpn").size() == 16);
            CHECK(at(g.headers, "authorization").rfind("SAPISIDHASH 1700000000_", 0) == 0 && at(g.cookies, "SID") == "good");
        }
    }

    // A repeat is a new play; each ping its own cpn.
    h.report("vidOK00001", "A - One");
    h.report("vidOK00001", "A - One");
    CHECK(pumpUntil([&] { return h.sentThisRun() == 3; }, 10'000));
    {
        const auto p = server.pings();
        CHECK(p.size() == 3);
        if (p.size() == 3) CHECK(queryValue(p[1].path, "cpn") != queryValue(p[2].path, "cpn"));
    }

    // Unplayable: skipped, no ping.
    h.report("unplayable1", "B - Gone");
    CHECK(pumpUntil([&] { return h.pending() == 0 && server.count("/youtubei/v1/player") == 4; }, 10'000));
    pumpFor(200);
    CHECK(h.sentThisRun() == 3 && server.pings().size() == 3);

    // An outage: the play waits, the next play sends both.
    server.failPlayer = true;
    h.report("vidOK00002", "C - Two");
    CHECK(pumpUntil([&] { return server.count("/youtubei/v1/player") == 5 && !h.sending(); }, 10'000));
    CHECK(h.pending() == 1 && h.sentThisRun() == 3);
    server.failPlayer = false;
    h.report("vidOK00003", "C - Three");
    CHECK(pumpUntil([&] { return h.sentThisRun() == 5; }, 10'000));
    CHECK(h.pending() == 0);
    {
        const auto p = server.pings();
        CHECK(p.size() == 5);
        if (p.size() == 5) CHECK(queryValue(p[3].path, "docid") == "vidOK00002" && queryValue(p[4].path, "docid") == "vidOK00003");
    }

    // A play that keeps failing is dropped after 5 tries instead of blocking the ones after it.
    size_t tries = server.count("/youtubei/v1/player");
    h.report("broken0001", "D - Broken");   // try 1
    for (int i = 0; i < 4; ++i) {           // tries 2..5: each new play tries the queue's first again
        CHECK(pumpUntil([&] { return server.count("/youtubei/v1/player") > tries && !h.sending(); }, 10'000));
        CHECK(h.pending() == static_cast<size_t>(i + 1));
        tries = server.count("/youtubei/v1/player");
        h.report(std::format("vidOK0001{}", i), "D - Next");
    }
    CHECK(pumpUntil([&] { return h.sentThisRun() == 9; }, 15'000));
    CHECK(h.pending() == 0 && server.pings().size() == 9);

    // Google stops accepting the session: plays wait for the next sign-in.
    server.logoutAll = true;
    changes = 0;
    h.report("vidOK00004", "E - Four");
    CHECK(pumpUntil([&] { return h.needsSignIn(); }, 10'000));
    CHECK(changes >= 1 && h.connected() && h.pending() == 1);
    const size_t asked = server.seen().size();
    h.report("vidOK00005", "E - Five");
    pumpFor(300);
    CHECK(h.pending() == 2 && server.seen().size() == asked);   // nothing asked while refused
    {
        YtmHistory again(store);   // the refused state is kept
        again.load();
        CHECK(again.connected() && again.needsSignIn());
    }
    server.logoutAll = false;
    called = false;
    h.connect("SAPISID=sapisid-TEST_value; SID=good; __Secure-3PSIDTS=old", [&](bool o, std::wstring) { called = true, ok = o; });
    CHECK(pumpUntil([&] { return called; }, 10'000));
    CHECK(ok && !h.needsSignIn());
    CHECK(pumpUntil([&] { return h.sentThisRun() == 11; }, 10'000));
    CHECK(h.pending() == 0);

    // The kept session, read back: same account, the refreshed cookie, sends.
    {
        YtmHistory h2(store);
        h2.base = server.base();
        h2.clock = [] { return kNow; };
        h2.load();
        CHECK(h2.connected() && !h2.needsSignIn());
        CHECK(h2.accountName() == "Test User" && h2.accountHandle() == "@testuser");
        h2.report("vidOK00006", "F - Six");   // not enabled
        CHECK(h2.pending() == 0);
        h2.enabled = true;
        h2.report("vidOK00006", "F - Six");
        CHECK(pumpUntil([&] { return h2.sentThisRun() == 1; }, 10'000));
        const auto p = server.pings();
        if (!p.empty()) CHECK(at(p.back().cookies, "__Secure-3PSIDTS") == "new" && queryValue(p.back().path, "docid") == "vidOK00006");
    }

    // Disconnect: forgotten here, the file removed, plays ignored.
    h.disconnect();
    CHECK(!h.connected() && !std::filesystem::exists(store));
    h.report("vidOK00007", "G - Seven");
    CHECK(h.pending() == 0);
    {
        YtmHistory h3(store);
        h3.load();
        CHECK(!h3.connected());
    }

    // A disconnect while a play is being sent: its answer is ignored (no crash, nothing kept).
    called = false;
    h.connect("SAPISID=sapisid-TEST_value; SID=good", [&](bool, std::wstring) { called = true; });
    CHECK(pumpUntil([&] { return called; }, 10'000));
    CHECK(h.connected());
    h.report("vidOK00008", "H - Eight");
    h.disconnect();
    pumpFor(500);
    CHECK(!h.connected() && h.pending() == 0 && !std::filesystem::exists(store));

    // A connect answered after the object is gone: the continuation is dropped (Lifetime).
    {
        YtmHistory h4(dir / "ytmusic4.dat");
        h4.base = server.base();
        h4.connect("SAPISID=a; SID=good", [](bool, std::wstring) { std::printf("  FAIL: answered after destruction\n"); });
    }
    pumpFor(500);
    std::error_code ec;
    CHECK(!std::filesystem::exists(dir / "ytmusic4.dat", ec));
    server.stop();
}

int main() {
    testenv::utf8Console();
#ifndef _WIN32
    setvbuf(stdout, nullptr, _IOLBF, 0);
    secret::useDerivedKeyOnly(true);   // never the user's keyring
#endif
    // A profile of its own: YtmHistory::loginDir() and the default store live there.
    const auto dir = testenv::tempDir() / std::format("shadetube_ytmhistory_test_{}", testenv::pid());
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir);
    testenv::setEnv("SHADETUBE_DATA_DIR", dir);

    ThreadPool pool(4);
    ThreadPool::setShared(&pool);
    Dispatcher::init();

    testParse();
    testHashes();
    testAnswers();
    testLoginSpec();
    testService(dir);

    Dispatcher::shutdown();
    ThreadPool::setShared(nullptr);
    std::filesystem::remove_all(dir, ec);
    std::printf(g_failures ? "\n%d FAILURE(S)\n" : "\nALL PASSED\n", g_failures);
    return g_failures ? 1 : 0;
}
