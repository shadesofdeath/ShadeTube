// coreport_test: the platform layer of core (offline, a per-process temp profile), on Windows and Linux alike.
//   dispatcher : post() from workers runs on the UI thread in order; postDelayed() / cancelDelayed(); pump()
//   utf        : UTF-8 <-> wide round trips (ASCII, Turkish, CJK, emoji), invalid UTF-8 -> U+FFFD, the casing rules
//                (Turkish dotted / dotless i, the data uppercase), the search fold
//   resources  : res::load of an embedded asset (Linux: st_embed_assets; Windows: an .rc)
//   paths      : SHADETUBE_DATA_DIR puts the profile, settings, logs and caches in one folder
//   safefile   : a save keeps .old, a damaged file goes aside as .corrupt and .old comes back
//   i18n       : month / weekday names and digit grouping of a few UI languages
//   secret     : protect / unprotect round trips; a changed or foreign blob is refused (Linux: the derived key only,
//                never the user's keyring; the salt file is 0600)
//   filename   : sanitizeFileName: Windows' characters on both (portable names); reserved names on Windows only,
//                a leading "." and the 200-byte cap on Linux only
//   http       : networkChanged() (Linux: a new libcurl share) is harmless at any time; local URLs are told apart;
//                parallel requests from many threads to a local keep-alive server while the network "changes"
//                (Linux: libcurl's connection cache can't be shared between threads); one thread reuses its connection
#include "core/Dispatcher.h"
#include "core/FileName.h"
#include "core/Http.h"
#include "core/I18n.h"
#include "core/Paths.h"
#include "core/Resources.h"
#include "core/SafeFile.h"
#include "core/Secret.h"
#include "core/ThreadPool.h"
#include "core/Utf.h"

#include "../TestSocket.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <process.h>
#include <windows.h>
#define getpid _getpid
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;
using namespace st;
using namespace std::chrono_literals;

static int g_failures = 0;
static int g_checks = 0;
#define CHECK(cond)                                                                                                \
    do {                                                                                                           \
        ++g_checks;                                                                                                \
        if (!(cond)) {                                                                                             \
            std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);                                          \
            ++g_failures;                                                                                          \
        }                                                                                                          \
    } while (0)

static void dispatcher() {
    std::printf("dispatcher\n");
    Dispatcher::init();
    CHECK(Dispatcher::isUiThread());
    std::vector<int> order;
    std::atomic<bool> offUi{false};
    std::thread worker([&] {
        offUi = !Dispatcher::isUiThread();
        for (int i = 0; i < 100; ++i) Dispatcher::post([&order, i] { order.push_back(i); });
    });
    worker.join();
    CHECK(offUi.load());
    CHECK(Dispatcher::pump(2s, [&] { return order.size() == 100; }));
    bool inOrder = order.size() == 100;
    for (size_t i = 0; inOrder && i < order.size(); ++i) inOrder = order[i] == static_cast<int>(i);
    CHECK(inOrder);

    // Timers: one fires, a cancelled one never does; a timer posted from a worker runs on the UI thread.
    bool fired = false, cancelledFired = false, workerTimerOnUi = false;
    const auto t0 = std::chrono::steady_clock::now();
    Dispatcher::postDelayed(50ms, [&] { fired = true; });
    const uint64_t id = Dispatcher::postDelayed(80ms, [&] { cancelledFired = true; });
    Dispatcher::cancelDelayed(id);
    std::thread([&] { Dispatcher::postDelayed(10ms, [&] { workerTimerOnUi = Dispatcher::isUiThread(); }); }).join();
    CHECK(Dispatcher::pump(2s, [&] { return fired && workerTimerOnUi; }));
    CHECK(std::chrono::steady_clock::now() - t0 >= 45ms);
    Dispatcher::pump(150ms);
    CHECK(!cancelledFired);

    // A closure that throws does not stop the ones after it.
    bool after = false;
    Dispatcher::post([] { throw std::runtime_error("expected"); });
    Dispatcher::post([&] { after = true; });
    CHECK(Dispatcher::pump(1s, [&] { return after; }));
}

static void utf() {
    std::printf("utf\n");
    for (const char* s : {"", "abc", "Çağrı Şükrü ıİöÖüÜ", "日本語のテキスト", "한국어", "Ёлка", "emoji 🎵🎶 mix", "\xF0\x9F\x98\x80"}) {
        const std::wstring w = toWide(s);
        CHECK(toUtf8(w) == s);
    }
    CHECK(toWide("\xF0\x9F\x8E\xB5").size() == (sizeof(wchar_t) == 2 ? 2u : 1u));   // one code point
    // Invalid UTF-8: one U+FFFD per bad sequence, the rest kept.
    CHECK(toWide("a\xFF" "b") == L"a�b");
    CHECK(toWide("a\xC3") == L"a�");                 // truncated
    CHECK(toWide("\xE2\x82" "x") == L"�x");          // truncated 3-byte sequence

    i18n::init("tr");
    CHECK(toUpperTr(L"istanbul ılık") == L"İSTANBUL ILIK");
    CHECK(toLowerTr(L"İSTANBUL ILIK") == L"istanbul ılık");
    CHECK(toUpperData(L"turkish rock") == L"TURKISH ROCK");
    CHECK(toUpperData(L"türkçe rock") == L"TÜRKÇE ROCK");
    i18n::init("en");
    CHECK(toUpperTr(L"istanbul") == L"ISTANBUL");
    CHECK(foldForSearch(L"Sürüş ŞARKI ıI") == L"surus sarki ii");
    CHECK(foldForSearch(L"Beyoncé") == L"beyonce");

    CHECK(isAlnum(L'ş') && isAlnum(L'5') && isAlnum(L'Ж') && !isAlnum(L'-') && !isAlnum(L' '));
    CHECK(toLowerSimple(L"ŞEN Müzik IŞIK") == L"şen müzik işik");
    CHECK(equalsIgnoreCase(L"Çay Saati", L"çAY sAATİ") == false);   // İ is not I in the simple mappings
    CHECK(equalsIgnoreCase(L"Çay Saati", L"çAY sAATI"));
    CHECK(!equalsIgnoreCase(L"Straße", L"STRASSE"));
    CHECK(!equalsIgnoreCase(L"ısık", L"isik") && !equalsIgnoreCase(L"ısık", L"ISIK"));   // ı is not i / I ordinally
    CHECK(equalsIgnoreCase(L"ısık", L"ıSıK"));
    CHECK(compareText(L"Mix 2", L"Mix 10", true) < 0);
    CHECK(compareText(L"Mix 2", L"Mix 10") > 0);
    CHECK(compareText(L"abc", L"ABD") < 0);
    CHECK(compareText(L"Abba", L"abba") == 0);
    CHECK(sortKey(L"Mix 2") < sortKey(L"Mix 10"));
    CHECK(sortKey(L"alpha") < sortKey(L"Beta"));
    CHECK(fromCodePage("\x80 caf\xE9", 1252) == "€ café");
    CHECK(fromCodePage("\xFE\xF0\xFD", 1254) == "şğı");
    CHECK(fromCodePage("caf\xE9", 28591) == "café");
    CHECK(toUtf8(fromUtf16(u"a\U0001F3B5b")) == "a\xF0\x9F\x8E\xB5" "b");
    CHECK(toUtf8(fromUtf16(std::u16string(1, char16_t(0xD800)) + u"x")) == "\xEF\xBF\xBDx");
    i18n::init("tr");
}

static void resources() {
    std::printf("resources\n");
    const std::string_view tokens = res::load(L"tokens/tokens.dark.json");
    CHECK(!tokens.empty());
    CHECK(tokens.find('{') != std::string_view::npos);
    CHECK(res::exists(L"tokens\\tokens.dark.json"));   // either separator
    CHECK(!res::exists(L"no/such/file.json"));
}

static void pathsTest(const fs::path& dir) {
    std::printf("paths\n");
    std::error_code ec;
    CHECK(fs::equivalent(paths::appData(), dir, ec));
    CHECK(paths::settingsFile().parent_path() == paths::appData());
    CHECK(paths::logDir().parent_path() == paths::appData());
    CHECK(paths::cacheDir().parent_path() == paths::appData());
    CHECK(fs::is_directory(paths::runtimeDir()));
}

static void safefileTest(const fs::path& dir) {
    std::printf("safefile\n");
    const fs::path f = dir / L"store.json";
    CHECK(safefile::write(f, R"({"v":1})"));
    CHECK(safefile::write(f, R"({"v":2})"));
    auto j = safefile::readJson(f);
    CHECK(j && (*j)["v"] == 2);
    CHECK(fs::exists(fs::path(f).concat(L".old")));
    { std::ofstream(f, std::ios::binary | std::ios::trunc) << "{\"v\":"; }   // cut short
    j = safefile::readJson(f);
    CHECK(j && (*j)["v"] == 1);   // .old came back
    CHECK(fs::exists(fs::path(f).concat(L".corrupt")));
    const auto incidents = safefile::takeIncidents();
    CHECK(incidents.size() == 1 && incidents[0].restored);
    CHECK(!fs::exists(fs::path(f).concat(L".tmp")));
    // replace(): over an existing file; move(): never over one
    const fs::path a = dir / L"a.txt", b = dir / L"b.txt", c = dir / L"c.txt";
    { std::ofstream(a, std::ios::binary) << "A"; }
    { std::ofstream(b, std::ios::binary) << "B"; }
    CHECK(safefile::replace(a, b));
    CHECK(!fs::exists(a) && fs::file_size(b) == 1);
    { std::ofstream(a, std::ios::binary) << "AA"; }
    CHECK(!safefile::move(a, b));
    CHECK(safefile::lastError() != 0);
    CHECK(fs::exists(a) && fs::file_size(b) == 1);
    CHECK(safefile::move(a, c));
    CHECK(!fs::exists(a) && fs::file_size(c) == 2);
}

static void i18nData() {
    std::printf("i18n\n");
    i18n::init("tr");
    CHECK(i18n::monthAbbrev(8) == L"Ağu");
    CHECK(i18n::weekdayName(1) == L"Pazartesi");
    CHECK(i18n::number(1234567) == L"1.234.567");
    CHECK(i18n::decimalSeparator() == L',');
    i18n::init("en");
    CHECK(i18n::monthName(9) == L"September");
    CHECK(i18n::number(-1234) == L"-1,234");
    CHECK(i18n::weekdayName(0) == L"Sunday");
    CHECK(i18n::dayAbbrev(4) == L"Thu");
    CHECK(i18n::longDate(2026, 9, 3) == L"Thursday, September 3, 2026");
    CHECK(i18n::formatDate(i18n::monthDayPattern(), 2026, 9, 3) == L"September 3");
    CHECK(i18n::formatDate(L"dd.MM.yy ddd 'o''clock'", 2024, 2, 29) == L"29.02.24 Thu o'clock");
    CHECK(i18n::formatDate(L"d MMMM", 2026, 2, 30).empty());
    i18n::init("de");
    CHECK(i18n::monthAbbrev(3) == L"Mrz");
    CHECK(i18n::longDate(2026, 9, 3) == L"Donnerstag, 3. September 2026");
    i18n::init("ru");
    CHECK(i18n::formatDate(L"d MMMM", 2026, 9, 3) == L"3 сентября");   // a day: the genitive
    CHECK(i18n::formatDate(L"MMMM yyyy", 2026, 9, 3) == L"Сентябрь 2026");
    i18n::init("es");
    CHECK(i18n::longDate(2026, 9, 3) == L"jueves, 3 de septiembre de 2026");
    i18n::init("tr");
    CHECK(i18n::longDate(2026, 9, 3) == L"3 Eylül 2026 Perşembe");
    CHECK(i18n::dayAbbrev(0) == L"Paz");
}

static void secretTest(const fs::path& dir) {
    std::printf("secret\n");
    secret::useDerivedKeyOnly(true);   // Linux: never the user's keyring (Windows: DPAPI, nothing to ask)
    static constexpr char kRaw[] = "sp_dc=AQ\x01\xFF\x00 cookie value \xC5\x9F";   // a NUL and invalid UTF-8 inside
    const std::string plain(kRaw, sizeof kRaw - 1);
    const auto blob = secret::protect(plain, L"coreport");
    CHECK(blob.has_value());
    if (!blob) return;
    CHECK(blob->find("cookie value") == std::string::npos);
    CHECK(secret::unprotect(*blob) == plain);
    const auto again = secret::protect(plain, L"coreport");
    CHECK(again && *again != *blob);   // a fresh nonce / salt each time
    std::string bad = *blob;
    bad[bad.size() / 2] ^= 0x01;
    CHECK(!secret::unprotect(bad).has_value());
    CHECK(!secret::unprotect("not a blob").has_value());
    CHECK(!secret::unprotect({}).has_value());
    CHECK(!secret::protect({}, L"coreport").has_value());   // DPAPI takes no empty data: neither platform does
    const auto one = secret::protect("x", L"coreport");
    CHECK(one && secret::unprotect(*one) == "x");
#ifndef _WIN32
    struct stat st {};
    CHECK(::stat((dir / "secret.salt").c_str(), &st) == 0 && (st.st_mode & 0777) == 0600);
#else
    (void)dir;
#endif
}

static void fileNameTest() {
    std::printf("filename\n");
    CHECK(sanitizeFileName(std::string("Artist - Song"), 120) == L"Artist - Song");
    CHECK(sanitizeFileName(std::string("a/b"), 120) == L"a_b");
    CHECK(sanitizeFileName(std::string("tab\there  two"), 120) == L"tab here two");
    CHECK(sanitizeFileName(std::string(""), 120) == L"_");
    CHECK(sanitizeFileName(std::string("\xF0\x9F\x8E\xB5 \xC5\x9E" "arki"), 120) == toWide("\xF0\x9F\x8E\xB5 \xC5\x9E" "arki"));
    // Portable names: Linux refuses Windows' characters too and drops trailing dots / spaces.
    CHECK(sanitizeFileName(std::string("a:b?c*\\d"), 120) == L"a_b_c__d");
    CHECK(sanitizeFileName(std::string("name. "), 120) == L"name");
#ifdef _WIN32
    CHECK(sanitizeFileName(std::string("CON.mp3"), 120) == L"_CON.mp3");
#else
    CHECK(sanitizeFileName(std::string("CON.mp3"), 120) == L"CON.mp3");
    CHECK(sanitizeFileName(std::string(".hidden"), 120) == L"_hidden");
    CHECK(sanitizeFileName(std::string(".."), 120) == L"_");
    // 101 x "ş" (2 bytes each) is cut to 200 UTF-8 bytes; emoji count two UTF-16 units each, as on Windows: 30 units
    // keep 15 of them, and 500 units stop at the 200-byte cap (50 emoji).
    std::string longName;
    for (int i = 0; i < 101; ++i) longName += "\xC5\x9F";
    CHECK(toUtf8(sanitizeFileName(longName, 500)).size() == 200);
    std::string emoji;
    for (int i = 0; i < 80; ++i) emoji += "\xF0\x9F\x8E\xB5";
    CHECK(sanitizeFileName(emoji, 30).size() == 15);
    CHECK(toUtf8(sanitizeFileName(emoji, 500)).size() == 200);
#endif
}

// HTTP/1.1 on 127.0.0.1 with keep-alive, a thread per connection: "/n/<k>" answers "body <k>".
class KeepAliveServer {
public:
    ~KeepAliveServer() { stop(); }
    bool start() {
        WSADATA wsa;
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return false;
        listen_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
        if (listen_ == INVALID_SOCKET || bind(listen_, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || listen(listen_, 64) != 0)
            return false;
        socklen_type len = sizeof a;
        getsockname(listen_, reinterpret_cast<sockaddr*>(&a), &len);
        port_ = ntohs(a.sin_port);
        acceptor_ = std::thread([this] {
            for (;;) {
                const SOCKET c = accept(listen_, nullptr, nullptr);
                if (c == INVALID_SOCKET) return;
                ++connections_;
                std::lock_guard lock(mutex_);
                clients_.push_back(c);
                workers_.emplace_back([this, c] { serve(c); });
            }
        });
        return true;
    }
    void stop() {
        if (listen_ != INVALID_SOCKET) {
            closesocket(listen_);
            listen_ = INVALID_SOCKET;
        }
        if (acceptor_.joinable()) acceptor_.join();
        std::lock_guard lock(mutex_);
        for (SOCKET c : clients_) closesocket(c);
        for (auto& w : workers_) w.join();
        clients_.clear();
        workers_.clear();
    }
    std::string base() const { return "http://127.0.0.1:" + std::to_string(port_); }
    int connections() const { return connections_.load(); }

private:
    void serve(SOCKET c) {
        std::string in;
        char buf[4096];
        for (;;) {
            size_t end;
            while ((end = in.find("\r\n\r\n")) == std::string::npos) {
                const int n = recv(c, buf, sizeof buf, 0);
                if (n <= 0) return;
                in.append(buf, static_cast<size_t>(n));
            }
            const std::string head = in.substr(0, end);
            in.erase(0, end + 4);
            const size_t sp1 = head.find(' '), sp2 = head.find(' ', sp1 + 1);
            const std::string path = head.substr(sp1 + 1, sp2 - sp1 - 1);
            const std::string body = path.starts_with("/n/") ? "body " + path.substr(3) : "no";
            const std::string out = std::string(path.starts_with("/n/") ? "HTTP/1.1 200 OK" : "HTTP/1.1 404 Not Found") +
                                    "\r\nContent-Type: text/plain\r\nContent-Length: " + std::to_string(body.size()) +
                                    "\r\n\r\n" + body;
            if (send(c, out.data(), static_cast<int>(out.size()), 0) <= 0) return;
        }
    }
    SOCKET listen_ = INVALID_SOCKET;
    uint16_t port_ = 0;
    std::thread acceptor_;
    std::mutex mutex_;
    std::vector<SOCKET> clients_;
    std::vector<std::thread> workers_;
    std::atomic<int> connections_{0};
};

static void httpTest() {
    std::printf("http\n");
    http::networkChanged();
    http::networkChanged();
    CHECK(http::isLocalUrl("http://127.0.0.1:9/x", false));
    CHECK(!http::isLocalUrl("https://music.youtube.com/", false));

    const http::Limits limits{1 << 20, std::chrono::milliseconds(10000), {}, {}};
    KeepAliveServer server;
    CHECK(server.start());
    if (server.connections() != 0) return;
    // One thread, one host: its requests share a connection.
    int sequentialOk = 0;
    for (int i = 0; i < 20; ++i) {
        try {
            const auto r = http::getLimited(server.base() + "/n/" + std::to_string(i), limits);
            sequentialOk += r.statusCode == 200 && r.body == "body " + std::to_string(i);
        } catch (const std::exception&) {
        }
    }
    CHECK(sequentialOk == 20);
    CHECK(server.connections() <= 2);
    // Many threads at once while the network "changes" (the Home page's cover fetches after a Wi-Fi switch).
    constexpr int kThreads = 8, kEach = 40;
    std::atomic<int> ok{0};
    std::atomic<bool> done{false};
    std::thread changer([&] {
        while (!done.load()) {
            http::networkChanged();
            std::this_thread::sleep_for(std::chrono::milliseconds(3));
        }
    });
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t)
        threads.emplace_back([&, t] {
            for (int i = 0; i < kEach; ++i) {
                const std::string k = std::to_string(t * 1000 + i);
                try {
                    const auto r = http::getLimited(server.base() + "/n/" + k, limits);
                    if (r.statusCode == 200 && r.body == "body " + k) ++ok;
                } catch (const std::exception&) {
                }
            }
        });
    for (auto& th : threads) th.join();
    done = true;
    changer.join();
    std::printf("  %d of %d parallel requests, %d connections in all\n", ok.load(), kThreads * kEach, server.connections());
    CHECK(ok.load() == kThreads * kEach);
    server.stop();
}

// `coreport_test locale`: every UI language's locale data as one UTF-8 text (Windows prints what Windows says; the
// Linux table in core/I18n.cpp must print the same).
static void dumpLocale() {
    std::string out;
    for (const auto& lang : i18n::languages()) {
        i18n::init(lang.code);
        out += std::string(lang.code) + ":";
        for (int m = 1; m <= 12; ++m) out += " " + toUtf8(i18n::monthAbbrev(m));
        out += " |";
        for (int m = 1; m <= 12; ++m) out += " " + toUtf8(i18n::monthName(m));
        out += " |";
        for (int d = 0; d < 7; ++d) out += " " + toUtf8(i18n::weekdayName(d));
        out += " | " + toUtf8(i18n::number(1234567)) + " | " + toUtf8(std::wstring(1, i18n::decimalSeparator())) + "\n";
        // dates: day abbreviations (Sunday first) | MMMM next to a day | LOCALE_SMONTHDAY | LOCALE_SLONGDATE as a
        // formatted sample (Thursday 3 September 2026), from which core/I18nDates.inc's picture is checked
        out += std::string(lang.code) + " dates:";
        for (int d = 0; d < 7; ++d) out += " " + toUtf8(i18n::dayAbbrev(d));
        out += " |";
        for (int m = 1; m <= 12; ++m) {
            const std::wstring g = i18n::formatDate(L"d MMMM", 2026, m, 1);
            const size_t sp = g.find(L' ');
            out += " " + toUtf8(sp == std::wstring::npos ? g : g.substr(sp + 1));
        }
        out += " | " + toUtf8(i18n::monthDayPattern()) + " | " + toUtf8(i18n::longDate(2026, 9, 3));
#ifdef _WIN32
        wchar_t longPicture[80] = L"";
        GetLocaleInfoEx(i18n::localeName(), LOCALE_SLONGDATE, longPicture, 80);
        out += " | " + toUtf8(longPicture);
#endif
        out += "\n";
    }
    std::fwrite(out.data(), 1, out.size(), stdout);
}

int main(int argc, char** argv) {
    if (argc > 1 && std::string_view(argv[1]) == "locale") {
        dumpLocale();
        return 0;
    }
    // `coreport_test secret-default`: the default backend (Linux: the Secret Service if one answers, else the derived
    // key) round trip; prints the key kind and the time. Run it under `dbus-run-session` (a private, empty bus) with a
    // scratch SHADETUBE_DATA_DIR and SHADETUBE_SECRET_BACKEND=keyring (a sandbox profile alone keeps to the derived
    // key): never against the user's own keyring.
    if (argc > 1 && std::string_view(argv[1]) == "secret-default") {
        const auto t0 = std::chrono::steady_clock::now();
        const auto blob = secret::protect("value", L"coreport");
        const bool ok = blob && secret::unprotect(*blob) == "value";
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        std::printf("round trip %s, kind %d, %lld ms\n", ok ? "ok" : "FAILED", blob && blob->size() > 4 ? (*blob)[4] : -1,
                    static_cast<long long>(ms));
        return ok ? 0 : 1;
    }
    const fs::path dir = fs::temp_directory_path() / ("st-coreport-" + std::to_string(getpid()));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
#ifdef _WIN32
    _wputenv_s(L"SHADETUBE_DATA_DIR", dir.c_str());
#else
    setenv("SHADETUBE_DATA_DIR", dir.c_str(), 1);
#endif
    dispatcher();
    utf();
    resources();
    pathsTest(dir);
    safefileTest(dir);
    i18nData();
    secretTest(dir);
    fileNameTest();
    httpTest();
    Dispatcher::shutdown();
    fs::remove_all(dir, ec);
    std::printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
