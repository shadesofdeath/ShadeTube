// coreport_test: the platform layer of core (offline, a per-process temp profile), on Windows and Linux alike.
//   dispatcher : post() from workers runs on the UI thread in order; postDelayed() / cancelDelayed(); pump()
//   utf        : UTF-8 <-> wide round trips (ASCII, Turkish, CJK, emoji), invalid UTF-8 -> U+FFFD, the casing rules
//                (Turkish dotted / dotless i, the data uppercase), the search fold
//   resources  : res::load of an embedded asset (Linux: st_embed_assets; Windows: an .rc)
//   paths      : SHADETUBE_DATA_DIR puts the profile, settings, logs and caches in one folder
//   safefile   : a save keeps .old, a damaged file goes aside as .corrupt and .old comes back
//   i18n       : month / weekday names and digit grouping of a few UI languages
#include "core/Dispatcher.h"
#include "core/I18n.h"
#include "core/Paths.h"
#include "core/Resources.h"
#include "core/SafeFile.h"
#include "core/ThreadPool.h"
#include "core/Utf.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <process.h>
#define getpid _getpid
#else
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
    i18n::init("de");
    CHECK(i18n::monthAbbrev(3) == L"Mrz");
    i18n::init("tr");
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
    }
    std::fwrite(out.data(), 1, out.size(), stdout);
}

int main(int argc, char** argv) {
    if (argc > 1 && std::string_view(argv[1]) == "locale") {
        dumpLocale();
        return 0;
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
    Dispatcher::shutdown();
    fs::remove_all(dir, ec);
    std::printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
