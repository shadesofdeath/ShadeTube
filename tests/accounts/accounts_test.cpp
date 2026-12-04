// accounts_test: offline checks of several Spotify accounts on one PC (spotify/Accounts, spotify/Session), in a
// per-process temp profile folder:
//   1. a 0.10 single-account profile migrates in place: spotify.dat, webview2\ and the per-account files move into the
//      first account's folder, shared files stay, a second load changes nothing;
//   2. a MusicBrainz-only profile: no account, data in the root; the first login adopts the root files, later ones don't;
//   3. leftovers: an interrupted login folder goes, a signed-out account keeps its folder but loses its login profile;
//   4. a damaged accounts.json is kept aside and the list is rebuilt from the folders (nothing deleted);
//   5. ids that would leave accounts\ are ignored, the per-account name matching, the read-only cookie lookup;
//   6. the Session with a fake connect (no network): add a second account without signing the first out, switch with
//      the leave / enter hooks around the data folder change, a re-login of a known user re-uses its account, a failed
//      switch keeps the current account, signing out the active account falls back to the other one, then to logged out;
//   7. connection trouble (fake connect, fake token fetch, a fake Spotify that answers 401): no network at startup keeps
//      the session Connecting and the cookie, tries back off and go at once when the network comes back; a refused
//      cookie marks the account expired once and sends nothing more until a new login; failing renewals back off; eight
//      requests that get 401 together share one renewal; a refused renewal expires the account; a connect / renewal
//      under way when the network comes back that then fails is tried again at once, not after a new wait.
#include "../TestEnv.h"

#include "core/Dispatcher.h"
#include "core/ThreadPool.h"
#include "spotify/Accounts.h"
#include "spotify/Session.h"

#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace st;
using namespace st::spotify;
namespace fs = std::filesystem;

static int g_failures = 0;
#define CHECK(cond)                                                                                                \
    do {                                                                                                           \
        if (!(cond)) {                                                                                             \
            std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);                                          \
            ++g_failures;                                                                                          \
        }                                                                                                          \
    } while (0)

static fs::path g_base;

static fs::path freshRoot(const char* name) {
    fs::path p = g_base / name;
    std::error_code ec;
    fs::remove_all(p, ec);
    fs::create_directories(p, ec);
    return p;
}

static void put(const fs::path& p, const std::string& text) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    std::ofstream(p, std::ios::binary) << text;
}

static std::string read(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

static bool has(const fs::path& p) {
    std::error_code ec;
    return fs::exists(p, ec);
}

// The same list as app/Accounts.cpp's perAccountFiles() (that file needs the UI, so it is not compiled here).
static const std::vector<std::wstring> kPerAccount = {L"listening.json",        L"listening-imported.json",
                                                      L"listening-lastfm.json", L"listening-listenbrainz.json",
                                                      L"blacklist.json",        L"new-releases.json",
                                                      L"smart-lists.json",      L"library-recents.json",
                                                      L"rule-lists.json",       L"rule-sources.json"};

static void testMigration() {
    std::printf("migration of a single-account profile:\n");
    const fs::path root = freshRoot("legacy");
    CHECK(AccountStore::writeProtected(root / L"spotify.dat", "sp_dc-legacy"));
    put(root / L"webview2" / L"EBWebView" / L"Local State", "{}");
    put(root / L"listening.json", "{\"v\":1}");
    put(root / L"listening.json.old", "old");
    put(root / L"listening-imported.json", "imported");
    put(root / L"listening-lastfm.json", "lastfm");          // imported histories with their cursors (3.55)
    put(root / L"listening-lastfm.json.old", "lastfm old");
    put(root / L"listening-listenbrainz.json", "listenbrainz");
    put(root / L"blacklist.json", "{\"version\":1}");
    put(root / L"new-releases.json", "{}");
    put(root / L"library-recents.json", "{}");
    put(root / L"settings.json", "{\"theme\":\"dark\"}");
    put(root / L"library.json", "{}");
    put(root / L"downloads.json", "{}");
    put(root / L"listening.jsonx", "not ours");

    AccountStore s(root);
    s.setPerAccountFiles(kPerAccount);
    s.load();
    CHECK(s.accounts().size() == 1);
    CHECK(!s.activeId().empty());
    const std::string id = s.activeId();
    const fs::path d = s.dir(id);
    CHECK(s.dataDir() == d);
    CHECK(s.signedIn(id));
    CHECK(s.loadCookie(id) == "sp_dc-legacy");
    CHECK(!has(root / L"spotify.dat"));
    CHECK(has(d / L"webview2" / L"EBWebView" / L"Local State"));
    CHECK(!has(root / L"webview2"));
    for (const wchar_t* f : {L"listening.json", L"listening.json.old", L"listening-imported.json", L"listening-lastfm.json",
                             L"listening-lastfm.json.old", L"listening-listenbrainz.json", L"blacklist.json",
                             L"new-releases.json", L"library-recents.json"}) {
        CHECK(has(d / f));
        CHECK(!has(root / f));
    }
    CHECK(read(d / L"listening.json") == "{\"v\":1}");
    // Per PC: stays in the root.
    for (const wchar_t* f : {L"settings.json", L"library.json", L"downloads.json", L"listening.jsonx"}) {
        CHECK(has(root / f));
        CHECK(!has(d / f));
    }
    CHECK(has(root / L"accounts.json"));
    CHECK(AccountStore::activeCookie(root) == "sp_dc-legacy");

    // A second start: the same account, nothing moves again.
    AccountStore again(root);
    again.setPerAccountFiles(kPerAccount);
    again.load();
    CHECK(again.accounts().size() == 1);
    CHECK(again.activeId() == id);
    CHECK(again.loadCookie(id) == "sp_dc-legacy");
    CHECK(has(d / L"listening.json"));
}

static void testFreshProfile() {
    std::printf("MusicBrainz-only profile, first and second login:\n");
    const fs::path root = freshRoot("fresh");
    put(root / L"listening.json", "mine");
    put(root / L"blacklist.json", "blocks");
    AccountStore s(root);
    s.setPerAccountFiles(kPerAccount);
    s.load();
    CHECK(s.accounts().empty());
    CHECK(s.activeId().empty());
    CHECK(s.dataDir() == root);
    CHECK(has(root / L"listening.json"));   // no account: the root keeps them

    const std::string a = s.newLoginFolder();
    CHECK(a.size() == 8);
    CHECK(has(s.dir(a)));
    CHECK(!s.find(a));   // not an account until add()
    Account acc;
    acc.id = a;
    s.add(acc, 1000);
    s.updateProfile(a, "spotify:user:alice", "alice", "Alice", "https://i/a.jpg");
    s.setActive(a, 1000);
    CHECK(s.saveCookie(a, "c-alice"));
    CHECK(s.save());
    CHECK(has(s.dir(a) / L"listening.json"));   // the first account adopted the profile's files
    CHECK(read(s.dir(a) / L"blacklist.json") == "blocks");
    CHECK(!has(root / L"listening.json"));

    put(root / L"listening.json", "stray");   // written later by someone: the second account must not take it
    const std::string b = s.newLoginFolder();
    CHECK(b != a);
    Account bob;
    bob.id = b;
    s.add(bob, 2000);
    CHECK(!has(s.dir(b) / L"listening.json"));
    CHECK(has(root / L"listening.json"));
    s.updateProfile(b, "spotify:user:bob", "bob", "", "");
    CHECK(s.find(b)->label() == "bob");
    CHECK(s.find(a)->label() == "Alice");
    CHECK(s.findByUser("spotify:user:bob")->id == b);
    CHECK(!s.findByUser(""));
    CHECK(s.signedIn().size() == 1);   // bob has no cookie yet
    s.setActive(b, 2000);
    s.saveCookie(b, "c-bob");
    s.save();

    AccountStore r(root);
    r.setPerAccountFiles(kPerAccount);
    r.load();
    CHECK(r.accounts().size() == 2);
    CHECK(r.activeId() == b);
    CHECK(r.find(a) && r.find(a)->name == "Alice" && r.find(a)->image == "https://i/a.jpg" && r.find(a)->addedAt == 1000);
    CHECK(r.accounts().front().id == a);   // the order they were added
    CHECK(r.signedIn().size() == 2);
    CHECK(AccountStore::activeCookie(root) == "c-bob");
}

static void testLeftovers() {
    std::printf("leftovers and sign out:\n");
    const fs::path root = freshRoot("leftovers");
    AccountStore s(root);
    s.load();
    const std::string a = s.newLoginFolder();
    Account acc;
    acc.id = a;
    s.add(acc, 10);
    s.setActive(a, 10);
    s.saveCookie(a, "c-a");
    put(s.webViewDir(a) / L"Cookies", "x");
    put(s.dir(a) / L"listening.json", "plays");
    s.save();
    const std::string interrupted = s.newLoginFolder();   // a login that never finished (crash)
    put(s.webViewDir(interrupted) / L"Cookies", "y");

    s.signOut(a);
    CHECK(!s.signedIn(a));
    CHECK(s.loadCookie(a).empty());
    CHECK(!has(s.webViewDir(a)));
    CHECK(has(s.dir(a) / L"listening.json"));   // the data stays for a later sign in

    AccountStore r(root);
    r.load();
    CHECK(!has(r.dir(interrupted)));   // not in the list: removed
    CHECK(r.find(a));                  // signed out, still known
    CHECK(r.activeId() == a);          // its data stays in use (MusicBrainz mode)
    CHECK(r.dataDir() == r.dir(a));
    CHECK(r.signedIn().empty());

    // The active record points at a folder that is gone: dropped; the other account becomes active.
    const std::string b = r.newLoginFolder();
    Account bacc;
    bacc.id = b;
    r.add(bacc, 20);
    r.saveCookie(b, "c-b");
    r.setActive(a, 30);
    r.save();
    std::error_code ec;
    fs::remove_all(r.dir(a), ec);
    AccountStore t(root);
    t.load();
    CHECK(!t.find(a));
    CHECK(t.activeId() == b);
}

static void testDamaged() {
    std::printf("damaged accounts.json:\n");
    const fs::path root = freshRoot("damaged");
    AccountStore s(root);
    s.load();
    const std::string a = s.newLoginFolder();
    Account acc;
    acc.id = a;
    s.add(acc, 10);
    s.setActive(a, 10);
    s.saveCookie(a, "c-a");
    s.save();
    const std::string loginOnly = s.newLoginFolder();
    put(s.webViewDir(loginOnly) / L"Cookies", "y");
    put(root / L"accounts.json", "{ not json");
    AccountStore r(root);
    r.load();
    CHECK(has(root / L"accounts.json.corrupt"));   // set aside, never saved over
    CHECK(r.accounts().size() == 1);
    CHECK(r.activeId() == a);
    CHECK(r.loadCookie(a) == "c-a");
    CHECK(has(r.dir(loginOnly)));   // never deleted while the list was rebuilt
    // The rebuilt list was saved: the next start reads it and only then cleans up.
    AccountStore t(root);
    t.load();
    CHECK(t.activeId() == a);
    CHECK(!has(t.dir(loginOnly)));
    // The list deleted altogether: rebuilt from the folders and written again.
    std::error_code ec;
    fs::remove(root / L"accounts.json", ec);
    AccountStore u(root);
    u.load();
    CHECK(u.activeId() == a && u.loadCookie(a) == "c-a");
    CHECK(has(root / L"accounts.json"));
}

static void testIdsAndNames() {
    std::printf("ids and names:\n");
    const fs::path root = freshRoot("ids");
    put(root / L"accounts" / L"0000000a" / L"spotify.dat", "x");
    put(root / L"outside" / L"spotify.dat", "x");
    nlohmann::json j = {{"version", 1},
                        {"active", "../outside"},
                        {"accounts", {{{"id", "../outside"}}, {{"id", "0000000a"}, {"name", "A"}}, {{"id", "0000000A"}}}}};
    put(root / L"accounts.json", j.dump());
    AccountStore s(root);
    s.setPerAccountFiles(kPerAccount);
    s.load();
    CHECK(s.accounts().size() == 1);
    CHECK(s.activeId() == "0000000a");
    CHECK(has(root / L"outside" / L"spotify.dat"));
    CHECK(s.isPerAccountFile(L"listening.json"));
    CHECK(s.isPerAccountFile(L"LISTENING.JSON"));
    CHECK(s.isPerAccountFile(L"listening.json.old"));
    CHECK(s.isPerAccountFile(L"listening-imported.json.bak"));
    CHECK(!s.isPerAccountFile(L"listening.jsonx"));
    CHECK(!s.isPerAccountFile(L"listening.json."));
    CHECK(!s.isPerAccountFile(L"settings.json"));
    CHECK(AccountStore::activeCookie(freshRoot("none")).empty());
}

// ---- Session --------------------------------------------------------------------------------------------------------

static bool pumpUntil(const std::function<bool()>& done, int ms = 5000) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (!done()) {
        if (std::chrono::steady_clock::now() > until) return false;
        testenv::pumpUi();
        testenv::sleepMs(2);
    }
    return true;
}

static Session::Connected fakeConnect(const std::string& spDc) {
    if (spDc.rfind("bad", 0) == 0) throw AuthError("sp_dc rejected (token endpoint HTTP 401)", true, 401);
    Session::Connected c;
    c.token.accessToken = "token-" + spDc;
    c.token.expiresAtMs = 0;   // never expires: no refresh in the test
    const std::string who = spDc.substr(spDc.find('-') + 1);   // "c-alice" / "c2-alice" -> alice
    c.profile.id = "spotify:user:" + who;
    c.profile.username = who;
    c.profile.name = who == "alice" ? "Alice" : who == "bob" ? "Bob" : "";
    return c;
}

// What the user pastes for "Ya da çerezle giriş yap": the value however it was copied, nothing that isn't one.
static void testParseSpDc() {
    std::printf("parseSpDc: the pasted sp_dc:\n");
    const std::string v = "AQB" + std::string(60, 'x') + "-_9Z";
    CHECK(parseSpDc(v) == v);
    CHECK(parseSpDc("  \"" + v + "\"\r\n") == v);
    CHECK(parseSpDc("sp_dc=" + v) == v);
    CHECK(parseSpDc("sp_dc=" + v + ";") == v);
    CHECK(parseSpDc("sp_t=abc; sp_dc=" + v + "; sp_key=def") == v);
    CHECK(parseSpDc(".spotify.com\tTRUE\t/\tTRUE\t1767225600\tsp_dc\t" + v + "\n") == v);
    CHECK(parseSpDc("").empty());
    CHECK(parseSpDc("sp_dc=").empty());
    CHECK(parseSpDc("hello").empty());                                  // too short
    CHECK(parseSpDc(v.substr(0, 20) + " " + v.substr(20)).empty());     // two pieces, not one value
    CHECK(parseSpDc(v + "\xc3\xa7").empty());                          // not ASCII
}

static void testSession() {
    std::printf("session: add, switch, re-login, sign out:\n");
    const fs::path root = freshRoot("session");
    put(root / L"listening.json", "alice's plays");
    Session s(root);
    s.connector = fakeConnect;
    std::vector<std::string> events;
    s.onAccountLeaving = [&] { events.push_back("leave:" + s.dataDir().filename().string()); };
    s.onAccountEntered = [&] { events.push_back("enter:" + s.dataDir().filename().string()); };
    s.loadAccounts(kPerAccount);
    s.restore();
    CHECK(s.state() == SessionState::LoggedOut);
    CHECK(s.dataDir() == root);

    // First login: a new account that takes over the profile's files; the hooks frame the folder change.
    auto slot = s.beginLogin();
    CHECK(!slot.id.empty());
    CHECK(slot.webViewDir == root / L"accounts" / std::wstring(slot.id.begin(), slot.id.end()) / L"webview2");
    int ok = -1;
    s.finishLogin(slot, "c-alice", [&](bool r) { ok = r; });
    CHECK(s.state() == SessionState::Connecting);
    CHECK(pumpUntil([&] { return ok >= 0; }));
    CHECK(ok == 1);
    CHECK(s.loggedIn());
    const std::string alice = s.activeAccountId();
    CHECK(alice == slot.id);
    CHECK(s.profile().name == "Alice");
    CHECK(s.api().hasCredentials());
    CHECK(s.api().username() == "alice");
    CHECK(events.size() == 2 && events[0] == "leave:session" && events[1] == "enter:" + alice);
    CHECK(read(s.dataDir() / L"listening.json") == "alice's plays");

    // Add Bob: Alice stays signed in, Bob becomes active, a data folder of his own.
    events.clear();
    slot = s.beginLogin();
    ok = -1;
    s.finishLogin(slot, "c-bob", [&](bool r) { ok = r; });
    CHECK(s.loggedIn());   // Alice keeps the session while Bob connects
    CHECK(s.activeAccountId() == alice);
    CHECK(pumpUntil([&] { return ok >= 0; }));
    const std::string bob = s.activeAccountId();
    CHECK(ok == 1 && bob != alice);
    CHECK(s.profile().name == "Bob");
    CHECK(s.signedInAccounts().size() == 2);
    CHECK(s.accounts().loadCookie(alice) == "c-alice");
    CHECK(events.size() == 2 && events[0] == "leave:" + alice && events[1] == "enter:" + bob);
    CHECK(!has(s.dataDir() / L"listening.json"));

    // Quick switch back to Alice: no login, the hooks around it, her folder again.
    events.clear();
    ok = -1;
    s.switchTo(alice, [&](bool r) { ok = r; });
    CHECK(s.switchingTo() == alice);
    CHECK(s.activeAccountId() == bob);   // until her token is in
    CHECK(pumpUntil([&] { return ok >= 0; }));
    CHECK(ok == 1);
    CHECK(s.switchingTo().empty());
    CHECK(s.activeAccountId() == alice && s.profile().name == "Alice");
    CHECK(events.size() == 2 && events[0] == "leave:" + bob && events[1] == "enter:" + alice);
    // Switching to the active account is a no-op.
    events.clear();
    ok = -1;
    s.switchTo(alice, [&](bool r) { ok = r; });
    CHECK(ok == 1 && events.empty());

    // Alice signs in again (a fresh login of the same Spotify user): her account, not a third one.
    slot = s.beginLogin();
    ok = -1;
    s.finishLogin(slot, "c2-alice", [&](bool r) { ok = r; });
    CHECK(pumpUntil([&] { return ok >= 0; }));
    CHECK(ok == 1);
    CHECK(s.accounts().accounts().size() == 2);
    CHECK(s.activeAccountId() == alice);
    CHECK(s.accounts().loadCookie(alice) == "c2-alice");
    CHECK(!has(s.accounts().dir(slot.id)));   // that login's folder went
    CHECK(events.empty());                      // same account: no data swap

    // A closed login window: nothing changes, its folder goes.
    slot = s.beginLogin();
    ok = -1;
    s.finishLogin(slot, "", [&](bool r) { ok = r; });
    CHECK(ok == 0 && !has(s.accounts().dir(slot.id)) && s.activeAccountId() == alice);
    CHECK(!s.lastLoginRefused());

    // A refused cookie (a pasted sp_dc that has expired): no account, its folder goes, the session says why.
    slot = s.beginLogin();
    ok = -1;
    s.finishLogin(slot, "bad-carol", [&](bool r) { ok = r; });
    CHECK(pumpUntil([&] { return ok >= 0; }));
    CHECK(ok == 0 && s.lastLoginRefused());
    CHECK(!has(s.accounts().dir(slot.id)) && s.activeAccountId() == alice && s.loggedIn());
    CHECK(s.accounts().accounts().size() == 2);

    // A switch that fails (Bob's cookie was revoked): Alice stays.
    s.accounts().saveCookie(bob, "bad-bob");
    events.clear();
    ok = -1;
    s.switchTo(bob, [&](bool r) { ok = r; });
    CHECK(pumpUntil([&] { return ok >= 0; }));
    CHECK(ok == 0 && s.loggedIn() && s.activeAccountId() == alice && events.empty());
    s.accounts().saveCookie(bob, "c-bob");

    // Alice signs out: Bob takes over (playback would go on), Alice's data stays on disk.
    events.clear();
    s.logout();
    CHECK(!s.accounts().signedIn(alice));
    CHECK(pumpUntil([&] { return s.loggedIn(); }));
    CHECK(s.activeAccountId() == bob);
    CHECK(events.size() == 2 && events[0] == "leave:" + alice && events[1] == "enter:" + bob);
    CHECK(has(s.accounts().dir(alice) / L"listening.json"));

    // Bob signs out too: logged out, his data stays active (MusicBrainz mode keeps his history on screen).
    events.clear();
    s.logout();
    CHECK(s.state() == SessionState::LoggedOut);
    CHECK(s.activeAccountId() == bob);
    CHECK(s.signedInAccounts().empty());
    CHECK(events.empty());
    CHECK(!s.api().hasCredentials());

    // Alice signs in again later: her old folder (and history) comes back.
    slot = s.beginLogin();
    ok = -1;
    s.finishLogin(slot, "c3-alice", [&](bool r) { ok = r; });
    CHECK(pumpUntil([&] { return ok >= 0; }));
    CHECK(s.activeAccountId() == alice);
    CHECK(read(s.dataDir() / L"listening.json") == "alice's plays");

    // The next start restores the active account.
    Session next(root);
    next.connector = fakeConnect;
    next.loadAccounts(kPerAccount);
    CHECK(next.activeAccountId() == alice);
    next.restore();
    CHECK(next.state() == SessionState::Connecting);
    CHECK(pumpUntil([&] { return next.loggedIn(); }));
    CHECK(next.profile().name == "Alice");

    // The active account has no cookie any more but another one is signed in: the next start takes that one.
    {
        AccountStore st(root);
        st.load();
        st.signOut(alice);
        st.saveCookie(bob, "c-bob");
        st.save();
    }
    Session third(root);
    third.connector = fakeConnect;
    int entered = 0;
    third.onAccountEntered = [&] { ++entered; };
    third.loadAccounts(kPerAccount);
    CHECK(third.activeAccountId() == alice);
    third.restore();
    CHECK(third.state() == SessionState::Connecting);
    CHECK(pumpUntil([&] { return third.loggedIn(); }));
    CHECK(third.activeAccountId() == bob && third.profile().name == "Bob" && entered == 1);
}

// ---- Connection trouble: backoff, refused cookies, HTTP 401 ---------------------------------------------------------

using Ms = std::chrono::milliseconds;
using Clock = std::chrono::steady_clock;

// Pumps the UI thread like the app: messages, plus the housekeeping tick (here every 10 ms instead of 2 s, so a
// session that sent a request on every tick would send ~100 a second).
static bool tickUntil(Session& s, const std::function<bool()>& done, int ms) {
    const auto until = Clock::now() + Ms(ms);
    while (!done()) {
        if (Clock::now() > until) return false;
        testenv::pumpUi();
        s.maybeRefresh();
        testenv::sleepMs(10);
    }
    return true;
}
static void tickFor(Session& s, int ms) { tickUntil(s, [] { return false; }, ms); }

// A profile whose active account "alice" has the cookie `cookie` saved.
static fs::path profileWith(const char* name, const std::string& cookie, std::string* id) {
    const fs::path root = freshRoot(name);
    AccountStore st(root);
    st.load();
    Account a;
    a.id = st.newLoginFolder();
    st.add(a, 1);
    st.updateProfile(a.id, "spotify:user:alice", "alice", "Alice", "");
    st.setActive(a.id, 1);
    st.saveCookie(a.id, cookie);
    st.save();
    *id = a.id;
    return root;
}

static std::string savedCookie(const fs::path& root, const std::string& id) {
    AccountStore st(root);
    st.load();
    return st.loadCookie(id);
}

static void testOfflineStart() {
    std::printf("connection trouble: no network at startup, then back:\n");
    std::string alice;
    const fs::path root = profileWith("offline-start", "c-alice", &alice);
    Session s(root);
    s.setRetryTiming(Ms(60), Ms(240), 0);
    std::mutex triesMutex;   // the connector runs on workers
    std::vector<Clock::time_point> tries;
    const auto count = [&] {
        std::lock_guard lock(triesMutex);
        return tries.size();
    };
    std::atomic<bool> networkUp{false};
    s.connector = [&](const std::string& spDc) {
        {
            std::lock_guard lock(triesMutex);
            tries.push_back(Clock::now());
        }
        if (!networkUp) throw AuthError("token request failed: WinHTTP 12007 (name not resolved)", false, 0);
        return fakeConnect(spDc);
    };
    int expiredCalls = 0;
    s.onExpired = [&](const std::string&) { ++expiredCalls; };
    s.loadAccounts(kPerAccount);
    s.restore();
    CHECK(pumpUntil([&] { return s.offline(); }));
    // Not logged out (the app keeps its pages, no connect screen) and the cookie stays.
    CHECK(s.state() == SessionState::Connecting);
    CHECK(savedCookie(root, alice) == "c-alice");
    // Tries back off: 60, 120, 240, 240... ms apart, not one per tick.
    tickFor(s, 900);
    {
        std::lock_guard lock(triesMutex);
        std::printf("  %zu connect tries in 900 ms\n", tries.size());
        CHECK(tries.size() >= 4 && tries.size() <= 7);
        for (size_t i = 1; i < tries.size(); ++i) {
            const auto gap = std::chrono::duration_cast<Ms>(tries[i] - tries[i - 1]).count();
            const long long want = std::min<long long>(240, 60LL << std::min<size_t>(i - 1, 4));
            CHECK(gap >= want - 5);
        }
    }
    CHECK(s.state() == SessionState::Connecting && s.offline() && !s.expired() && expiredCalls == 0);
    // The network comes back while nothing is under way: tried at once (not after the next wait), and it connects.
    // (Coming back while a try is under way: testNetworkBackMidAttempt.) From the next failure on the wait is 60 s:
    // only networkChanged() can make a try soon. The try the old timing still has due (at most 240 ms away) is let
    // happen and fail first, so none is under way when the network comes back.
    s.setRetryTiming(Ms(60000), Ms(60000), 0);
    const size_t due = count();
    tickUntil(s, [&] { return count() > due; }, 1000);
    tickFor(s, 100);
    const size_t before = count();
    networkUp = true;
    s.networkChanged();
    CHECK(pumpUntil([&] { return s.loggedIn(); }, 2000));
    CHECK(count() == before + 1);
    CHECK(!s.offline() && s.profile().name == "Alice" && s.activeAccountId() == alice);
}

// The network comes back while a try is under way that was sent before (it fails a moment later): the next try must
// go at once, not after a fresh backoff wait (up to 5 minutes in the app). The connect at startup, then a renewal.
static void testNetworkBackMidAttempt() {
    std::printf("connection trouble: the network comes back while a try is under way:\n");
    // Held tries: the connector / token fetch sees the network down, then waits until released.
    std::atomic<bool> networkUp{false}, hold{false}, held{false};
    const auto attempt = [&]() -> bool {
        const bool up = networkUp;
        if (hold) {
            held = true;
            while (hold) testenv::sleepMs(1);
            held = false;
        }
        return up;
    };
    {
        std::string alice;
        const fs::path root = profileWith("mid-attempt-connect", "c-alice", &alice);
        Session s(root);
        s.setRetryTiming(Ms(60000), Ms(60000), 0);   // only networkChanged() / retryNow() make a try soon
        std::atomic<int> tries{0};
        s.connector = [&](const std::string& spDc) {
            ++tries;
            if (!attempt()) throw AuthError("token request failed: WinHTTP 12007 (name not resolved)", false, 0);
            return fakeConnect(spDc);
        };
        s.loadAccounts(kPerAccount);
        s.restore();
        CHECK(pumpUntil([&] { return s.offline(); }));   // try 1 failed: the next in 60 s
        hold = true;
        s.retryNow();                                     // try 2 goes out (the network still down) and is held
        CHECK(pumpUntil([&] { return held.load(); }));
        networkUp = true;
        s.networkChanged();   // while try 2 is under way
        hold = false;         // try 2 fails
        CHECK(tickUntil(s, [&] { return s.loggedIn(); }, 2000));   // try 3 at once
        CHECK(tries == 3);
        CHECK(!s.offline() && s.activeAccountId() == alice);
    }
    networkUp = false;
    {
        std::string alice;
        const fs::path root = profileWith("mid-attempt-renewal", "c-alice", &alice);
        Session s(root);
        s.setRetryTiming(Ms(60000), Ms(60000), 0);
        s.connector = [](const std::string& spDc) {
            auto c = fakeConnect(spDc);
            c.token.accessToken = "first";
            c.token.expiresAtMs = 1;   // long expired: the first tick renews it
            return c;
        };
        std::atomic<int> fetches{0};
        s.setTokenFetch([&](const std::string&) -> TokenBundle {
            const int n = ++fetches;
            if (!attempt()) throw AuthError("token request failed: no network", false, 0);
            TokenBundle t;
            t.accessToken = "fresh-" + std::to_string(n);
            t.expiresAtMs = 0;
            return t;
        });
        s.loadAccounts(kPerAccount);
        s.restore();
        CHECK(pumpUntil([&] { return s.loggedIn(); }));
        CHECK(tickUntil(s, [&] { return s.offline(); }, 2000));   // renewal 1 failed: the next in 60 s
        hold = true;
        s.retryNow();                                              // renewal 2 goes out and is held
        CHECK(pumpUntil([&] { return held.load(); }));
        networkUp = true;
        s.networkChanged();   // while renewal 2 is under way
        hold = false;         // renewal 2 fails
        CHECK(tickUntil(s, [&] { return !s.offline(); }, 2000));  // renewal 3 at the next tick
        CHECK(fetches == 3);
        CHECK(s.tokens().status().token.accessToken == "fresh-3");
    }
}

static void testRefusedStart() {
    std::printf("connection trouble: Spotify refuses the saved cookie:\n");
    std::string alice;
    const fs::path root = profileWith("refused-start", "bad-alice", &alice);
    Session s(root);
    s.setRetryTiming(Ms(30), Ms(60), 0);
    int connects = 0;
    s.connector = [&](const std::string& spDc) {
        ++connects;
        return fakeConnect(spDc);
    };
    std::vector<std::string> expired;
    s.onExpired = [&](const std::string& id) { expired.push_back(id); };
    s.loadAccounts(kPerAccount);
    s.restore();
    CHECK(pumpUntil([&] { return s.state() == SessionState::LoggedOut; }));
    CHECK(s.expired() && s.expired(alice) && !s.offline());
    CHECK(expired.size() == 1 && expired[0] == alice);
    tickFor(s, 300);
    CHECK(connects == 1);   // nothing more is sent for a refused cookie
    CHECK(savedCookie(root, alice) == "bad-alice");   // kept until a sign out / a new login
    // Signing in again as the same Spotify user brings the account back.
    const auto slot = s.beginLogin();
    int ok = -1;
    s.finishLogin(slot, "c2-alice", [&](bool r) { ok = r; });
    CHECK(pumpUntil([&] { return ok >= 0; }));
    CHECK(ok == 1 && s.loggedIn() && s.activeAccountId() == alice && !s.expired());
}

// An Api transport that takes only the token "fresh-<n>" Spotify minted last; everything else gets HTTP 401.
struct FakeSpotify : YoutubeExplode::Http::IHttpClient {
    std::mutex mu;
    std::string valid;
    int unauthorized = 0, ok = 0;
    YoutubeExplode::Http::HttpResponse send(const YoutubeExplode::Http::HttpRequest& r, const YoutubeExplode::CancellationToken&) override {
        std::string auth;
        for (const auto& [k, v] : r.headers)
            if (k == "Authorization") auth = v;
        YoutubeExplode::Http::HttpResponse resp;
        std::lock_guard lock(mu);
        if (valid.empty() || auth != "Bearer " + valid) {
            ++unauthorized;
            resp.statusCode = 401;
            resp.body = R"({"error":{"status":401,"message":"The access token expired"}})";
            return resp;
        }
        ++ok;
        resp.statusCode = 200;
        resp.body = R"({"data":{"me":{"profile":{"uri":"spotify:user:alice","name":"Alice","username":"alice"}}}})";
        return resp;
    }
};

static void testTokenRenewal() {
    std::printf("connection trouble: token renewal backs off, 401s share one renewal, a refused renewal:\n");
    std::string alice;
    const fs::path root = profileWith("renewal", "c-alice", &alice);
    Session s(root);
    s.setRetryTiming(Ms(80), Ms(320), 0);
    s.connector = [](const std::string& spDc) {
        auto c = fakeConnect(spDc);
        c.token.accessToken = "first";
        c.token.expiresAtMs = 1;   // long expired: the first tick renews it
        return c;
    };
    auto spotify = std::make_shared<FakeSpotify>();
    s.api().setTransport(spotify);
    std::atomic<int> fetches{0};
    std::atomic<int> mode{0};   // 0: fails (no network), 1: works (slowly), 2: refused
    s.setTokenFetch([&](const std::string&) -> TokenBundle {
        const int n = ++fetches;
        if (mode == 0) throw AuthError("token request failed: no network", false, 0);
        if (mode == 2) throw AuthError("sp_dc rejected (token endpoint HTTP 401)", true, 401);
        testenv::sleepMs(150);   // the other requests' 401s arrive meanwhile
        TokenBundle t;
        t.accessToken = "fresh-" + std::to_string(n);
        t.expiresAtMs = 0;
        std::lock_guard lock(spotify->mu);
        spotify->valid = t.accessToken;
        return t;
    });
    int expiredCalls = 0;
    s.onExpired = [&](const std::string&) { ++expiredCalls; };
    s.loadAccounts(kPerAccount);
    s.restore();
    CHECK(pumpUntil([&] { return s.loggedIn(); }));

    // Renewals that fail back off (80, 160, 320, 320 ms...), they don't run every tick; offline meanwhile.
    tickFor(s, 1000);
    std::printf("  %d renewals in 1000 ms\n", fetches.load());
    CHECK(fetches >= 3 && fetches <= 6);
    CHECK(s.offline() && s.loggedIn() && !s.expired());
    // The network comes back while nothing is under way: at once. (The renewal the old timing still has due, at most
    // 320 ms away, is let happen and fail first; from then on the wait is 60 s.)
    s.setRetryTiming(Ms(60000), Ms(60000), 0);
    const int due = fetches;
    tickUntil(s, [&] { return fetches > due; }, 1000);
    tickFor(s, 100);
    const int before = fetches;
    mode = 1;
    s.networkChanged();
    CHECK(tickUntil(s, [&] { return !s.offline(); }, 2000));
    std::printf("  %d renewal(s) after the network came back\n", fetches.load() - before);
    CHECK(fetches == before + 1);
    CHECK(s.tokens().status().token.accessToken == "fresh-" + std::to_string(before + 1));

    // Spotify stops taking that token (HTTP 401) while 8 requests are under way: one renewal for all of them.
    {
        std::lock_guard lock(spotify->mu);
        spotify->valid.clear();
        spotify->unauthorized = spotify->ok = 0;
    }
    const int start = fetches;
    // The renewal itself makes the token valid again; the 8 requests all carry the old one.
    std::vector<std::thread> threads;
    std::atomic<int> succeeded{0};
    for (int i = 0; i < 8; ++i)
        threads.emplace_back([&] {
            try {
                if (s.api().me().name == "Alice") ++succeeded;
            } catch (const std::exception& e) {
                std::printf("  request failed: %s\n", e.what());
            }
        });
    for (auto& t : threads) t.join();
    CHECK(succeeded == 8);
    CHECK(fetches == start + 1);
    CHECK(spotify->unauthorized == 8 && spotify->ok == 8);

    // A renewal Spotify refuses: the account is expired (once), it stays logged in with what it has, nothing more is sent.
    mode = 2;
    {
        std::lock_guard lock(spotify->mu);
        spotify->valid.clear();
    }
    bool threw = false;
    try {
        s.api().me();
    } catch (const spotify::ApiError& e) {
        threw = e.status == 401;
    }
    CHECK(threw);
    CHECK(tickUntil(s, [&] { return s.expired(); }, 2000));
    CHECK(expiredCalls == 1 && s.loggedIn() && !s.offline());
    const int afterRefusal = fetches;
    threw = false;
    try {
        s.api().me();
    } catch (const spotify::ApiError&) {
        threw = true;
    }
    tickFor(s, 200);
    CHECK(threw && fetches == afterRefusal && expiredCalls == 1);
}

int main() {
    g_base = testenv::tempDir() / (L"shadetube-accounts-test-" + std::to_wstring(testenv::pid()));
    std::error_code ec;
    fs::remove_all(g_base, ec);
    ThreadPool pool(4);
    ThreadPool::setShared(&pool);
    Dispatcher::init();

    testMigration();
    testFreshProfile();
    testLeftovers();
    testDamaged();
    testIdsAndNames();
    testParseSpDc();
    testSession();
    testOfflineStart();
    testNetworkBackMidAttempt();
    testRefusedStart();
    testTokenRenewal();

    Dispatcher::shutdown();
    ThreadPool::setShared(nullptr);
    fs::remove_all(g_base, ec);
    if (g_failures) {
        std::printf("%d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("all accounts checks passed\n");
    return 0;
}
