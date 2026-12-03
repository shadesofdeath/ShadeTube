// userdata_test: the user's files and what the app does with them at exit (offline, a per-process temp folder).
//   safefile  : core/SafeFile - saves keep the previous file as .old; power cuts simulated by cutting a file short,
//               zero-filling it, leaving only the .tmp of a save; a damaged file is set aside as .corrupt (never saved
//               over) and reported once; a locked file is left alone; tickets keep an older save from landing last
//               (threads racing); keepOld=false
//   settings  : core/Settings through it (SHADETUBE_DATA_DIR = the temp folder)
//   names     : core/FileName - cut before the trim, never inside an emoji, reserved names, a trailing space at 80
//   records   : app/DownloadRecords - downloads.json keeps the user's queued songs (not the sync's), shared files,
//               a 0.12 record whose name ends in half an emoji (U+FFFD) is found again
//   exit      : core/ThreadPool::waitIdle - App's exit with a slow fake download holding a raw service pointer: cancel,
//               wait, then free (no use after free, prompt); a task that ignores the cancel times the wait out
#include "app/CatalogJson.h"
#include "app/DownloadRecords.h"
#include "core/FileName.h"
#include "core/SafeFile.h"
#include "core/Settings.h"
#include "core/ThreadPool.h"
#include "core/Utf.h"

#include <YoutubeExplode/Common/Cancellation.hpp>

#include "../TestEnv.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using namespace st;
using namespace st::app;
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

static std::string readFile(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

static void writeRaw(const fs::path& p, const std::string& s) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f << s;
}

static fs::path with(const fs::path& p, const wchar_t* suffix) { return fs::path(p).concat(suffix); }

// The file renamed over another (Windows: MoveFileExW; Linux: rename, which replaces too).
static bool moveOver(const fs::path& from, const fs::path& to) {
#ifdef _WIN32
    return MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING) != FALSE;
#else
    std::error_code ec;
    fs::rename(from, to, ec);
    return !ec;
#endif
}

static int versionIn(const std::optional<nlohmann::json>& j) { return j && j->contains("v") ? (*j)["v"].get<int>() : -1; }

static std::string doc(int v) { return nlohmann::json{{"v", v}, {"pad", std::string(200, 'x')}}.dump(); }

// ---- core/SafeFile -----------------------------------------------------------------------------------------------------

static void testSafeFile(const fs::path& dir) {
    std::printf("safefile\n");
    (void)safefile::takeIncidents();
    const fs::path file = dir / L"sub" / L"data.json";   // the folder does not exist yet

    // Saves: the previous file is kept as .old, no .tmp stays.
    CHECK(safefile::write(file, doc(1)));
    CHECK(!fs::exists(with(file, L".old")));
    CHECK(safefile::write(file, doc(2)));
    CHECK(versionIn(safefile::readJson(file)) == 2);
    CHECK(readFile(with(file, L".old")) == doc(1));
    CHECK(!fs::exists(with(file, L".tmp")));
    CHECK(safefile::takeIncidents().empty());

    // Power cut 1: the newest file cut short. The previous save loads, the damaged one is kept as .corrupt.
    fs::resize_file(file, fs::file_size(file) / 2);
    const std::string cut = readFile(file);
    CHECK(versionIn(safefile::readJson(file)) == 1);
    CHECK(fs::exists(with(file, L".corrupt")) && readFile(with(file, L".corrupt")) == cut);
    CHECK(readFile(file) == doc(1) && readFile(with(file, L".old")) == doc(1));   // put back; .old stays
    auto incidents = safefile::takeIncidents();
    CHECK(incidents.size() == 1 && incidents[0].restored && incidents[0].keptAs == with(file, L".corrupt"));
    CHECK(safefile::takeIncidents().empty());   // reported once

    // Power cut 2: a file of zeros (the data never reached the disk). Kept as .corrupt-2, .old loads.
    CHECK(safefile::write(file, doc(3)));
    writeRaw(file, std::string(static_cast<size_t>(fs::file_size(file)), '\0'));
    CHECK(versionIn(safefile::readJson(file)) == 1);
    CHECK(fs::exists(with(file, L".corrupt-2")));
    CHECK(safefile::takeIncidents().size() == 1);

    // Power cut 3: between the two renames of a save (the old file already .old, the new one still .tmp): the
    // complete .tmp is the newest copy.
    CHECK(safefile::write(file, doc(4)));
    CHECK(safefile::write(file, doc(5)));
    CHECK(moveOver(file, with(file, L".tmp")));
    CHECK(versionIn(safefile::readJson(file)) == 5);
    CHECK(readFile(file) == doc(5) && !fs::exists(with(file, L".tmp")) && readFile(with(file, L".old")) == doc(4));
    // ... and while the .tmp was being written (cut short): the .old copy.
    CHECK(moveOver(file, with(file, L".tmp")));
    fs::resize_file(with(file, L".tmp"), 10);
    CHECK(versionIn(safefile::readJson(file)) == 4);
    CHECK(readFile(file) == doc(4) && !fs::exists(with(file, L".tmp")));
    CHECK(safefile::takeIncidents().empty());   // a missing file restored is not a damaged one
    fs::remove(with(file, L".tmp"));

    // Damaged with no earlier copy: nothing loads, the damaged file is set aside and the next save never touches it.
    const fs::path lone = dir / L"lone.json";
    writeRaw(lone, "{\"v\": 7, \"items\": [");
    CHECK(!safefile::readJson(lone).has_value());
    CHECK(!fs::exists(lone) && fs::exists(with(lone, L".corrupt")));
    incidents = safefile::takeIncidents();
    CHECK(incidents.size() == 1 && !incidents[0].restored);
    CHECK(safefile::write(lone, doc(8)));
    CHECK(readFile(with(lone, L".corrupt")) == "{\"v\": 7, \"items\": [");
    CHECK(versionIn(safefile::readJson(lone)) == 8);

    // A valid JSON of the wrong shape counts as damaged for a caller that says so.
    const fs::path shape = dir / L"shape.json";
    CHECK(safefile::write(shape, "[1,2,3]"));
    CHECK(!safefile::readJson(shape).has_value());   // default: an object
    CHECK(fs::exists(with(shape, L".corrupt")));
    (void)safefile::takeIncidents();

    // A file another program holds open (no sharing): left alone for this session, never saved over.
    const fs::path locked = dir / L"locked.json";
    writeRaw(locked, doc(9));
#ifdef _WIN32
    const HANDLE h = CreateFileW(locked.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    CHECK(h != INVALID_HANDLE_VALUE);
#else
    // Linux has no share modes: a file the user may not read is the one that cannot be opened.
    fs::permissions(locked, fs::perms::none);
#endif
    const auto r = safefile::read(locked);
    CHECK(r.locked && !r.data && !r.damaged);
    CHECK(safefile::isProtected(locked));
#ifdef _WIN32
    CloseHandle(h);
#else
    fs::permissions(locked, fs::perms::owner_read | fs::perms::owner_write);
#endif
    CHECK(!safefile::write(locked, doc(10)));
    CHECK(readFile(locked) == doc(9));

    // keepOld = false: no .old copy (caches, credentials).
    const fs::path cache = dir / L"cache.json";
    CHECK(safefile::write(cache, doc(1), {.keepOld = false}));
    CHECK(safefile::write(cache, doc(2), {.keepOld = false}));
    CHECK(!fs::exists(with(cache, L".old")) && versionIn(safefile::readJson(cache)) == 2);

    // Tickets: a save taken earlier never lands over a newer one (a worker's save finishing after the exit's).
    const fs::path order = dir / L"order.json";
    const uint64_t older = safefile::ticket(), newer = safefile::ticket();
    CHECK(newer > older);
    CHECK(safefile::write(order, doc(2), {.ticket = newer}));
    CHECK(safefile::write(order, doc(1), {.ticket = older}));   // skipped, not a failure
    CHECK(versionIn(safefile::readJson(order)) == 2);
    // Threads racing with tickets taken in order: the newest always wins, the file is always whole.
    std::vector<uint64_t> tickets;
    for (int i = 0; i < 16; ++i) tickets.push_back(safefile::ticket());
    std::vector<std::jthread> threads;
    for (int i = 15; i >= 0; --i)
        threads.emplace_back([&, i] { safefile::write(order, doc(100 + i), {.ticket = tickets[static_cast<size_t>(i)]}); });
    threads.clear();
    CHECK(versionIn(safefile::readJson(order)) == 115);
    CHECK(!fs::exists(with(order, L".tmp")));
    CHECK(safefile::takeIncidents().empty());
}

// ---- core/Settings -----------------------------------------------------------------------------------------------------

static void testSettings(const fs::path& dir) {
    std::printf("settings\n");
    const fs::path file = dir / L"settings.json";
    Settings s;
    s.volume = 0.25f;
    s.save();
    s.volume = 0.5f;
    s.save();
    CHECK(fs::exists(file) && fs::exists(with(file, L".old")));
    // A power cut zero-filled the newest file: the previous one loads, the zeros are kept aside, not saved over.
    writeRaw(file, std::string(static_cast<size_t>(fs::file_size(file)), '\0'));
    Settings r;
    r.load();
    CHECK(r.volume == 0.25f);
    CHECK(fs::exists(with(file, L".corrupt")));
    CHECK(safefile::takeIncidents().size() == 1);
    r.save();
    CHECK(readFile(with(file, L".corrupt")).find_first_not_of('\0') == std::string::npos);
}

// ---- core/FileName -----------------------------------------------------------------------------------------------------

static bool unpaired(const std::wstring& s) {
    for (size_t i = 0; i < s.size(); ++i) {
        const wchar_t c = s[i];
        if (c >= 0xD800 && c <= 0xDBFF) {
            if (i + 1 >= s.size() || s[i + 1] < 0xDC00 || s[i + 1] > 0xDFFF) return true;
            ++i;
        } else if (c >= 0xDC00 && c <= 0xDFFF) {
            return true;
        }
    }
    return false;
}

static void testNames() {
    std::printf("names\n");
#ifdef _WIN32
    const std::wstring a79(79, L'a');
    // An emoji across the limit: cut before it, not inside it (0.12 kept its first half: U+FFFD in the record).
    std::wstring n = sanitizeFileName(a79 + L"\U0001F600" + L"tail", 80);
    CHECK(n == a79 && !unpaired(n));
    n = sanitizeFileName(toUtf8(std::wstring(78, L'b') + L"\U0001F600\U0001F600"), 80);
    CHECK(n == std::wstring(78, L'b') + L"\U0001F600");
    CHECK(sanitizeFileName(std::wstring(L"x\xD83D") + L"y") == L"x_y");   // a half pair in the text itself
    // Cut first, then trim: a space or dot at the limit does not stay (Windows drops it from a folder name).
    CHECK(sanitizeFileName(a79 + L" next", 80) == a79);
    CHECK(sanitizeFileName(a79 + L". next", 80) == a79);
    CHECK(sanitizeFileName(std::wstring(78, L'c') + L" .x", 80) == std::wstring(78, L'c'));
    CHECK(sanitizeFileName(L"  Album name . . ") == L"Album name");
    // Reserved device names, with an extension too; look-alikes stay.
    CHECK(sanitizeFileName(L"CON") == L"_CON");
    CHECK(sanitizeFileName(L"con.mp3") == L"_con.mp3");
    CHECK(sanitizeFileName(L"Nul") == L"_Nul");
    CHECK(sanitizeFileName(L"COM1") == L"_COM1");
    CHECK(sanitizeFileName(L"lpt9.flac") == L"_lpt9.flac");
    CHECK(sanitizeFileName(L"COM\u00B9") == L"_COM\u00B9");
    CHECK(sanitizeFileName(L"CONIN$") == L"_CONIN$");
    CHECK(sanitizeFileName(L"AUX .txt") == L"_AUX .txt");
    CHECK(sanitizeFileName(L"CONSOLE") == L"CONSOLE");
    CHECK(sanitizeFileName(L"COM10") == L"COM10");
    CHECK(sanitizeFileName(L"Con Te Partirò") == L"Con Te Partirò");
    n = sanitizeFileName(L"CON." + std::wstring(200, L'x'), 80);
    CHECK(n.size() <= 80 && n.starts_with(L"_CON."));
    // Characters Windows refuses, control characters, line breaks.
    CHECK(sanitizeFileName(L"AC/DC: Back?") == L"AC_DC_ Back_");
    CHECK(sanitizeFileName(L"a\tb\r\nc") == L"a b c");
    CHECK(sanitizeFileName(std::wstring(L"a\x01") + L"b") == L"a_b");
    CHECK(sanitizeFileName(L"") == L"_" && sanitizeFileName(L"...") == L"_" && sanitizeFileName(L"   ") == L"_");
    CHECK(sanitizeFileName("Beyonc\xC3\xA9", 80) == L"Beyonc\u00E9");
#else
    // Linux (core/FileName.cpp): only "/" and control characters are refused, no reserved names, dots stay; wchar_t is
    // UTF-32 there, so an emoji is one unit and a cut never splits it.
    const std::wstring a79(79, L'a');
    std::wstring n = sanitizeFileName(a79 + L"\U0001F600" + L"tail", 80);
    CHECK(n == a79 + L"\U0001F600" && !unpaired(n));
    n = sanitizeFileName(toUtf8(std::wstring(78, L'b') + L"\U0001F600\U0001F600"), 80);
    CHECK(n == std::wstring(78, L'b') + L"\U0001F600\U0001F600");
    CHECK(sanitizeFileName(std::wstring(L"x\xD83D") + L"y") == L"x_y");   // a surrogate code point is no character
    // Cut first, then trim: a space at the limit does not stay; a dot does (Linux keeps it).
    CHECK(sanitizeFileName(a79 + L" next", 80) == a79);
    CHECK(sanitizeFileName(a79 + L". next", 80) == a79 + L".");
    CHECK(sanitizeFileName(L"  Album name . . ") == L"Album name . .");
    // Device names are ordinary names; a leading dot would hide the file.
    CHECK(sanitizeFileName(L"CON") == L"CON");
    CHECK(sanitizeFileName(L"con.mp3") == L"con.mp3");
    CHECK(sanitizeFileName(L".hidden") == L"_hidden");
    CHECK(sanitizeFileName(L"..") == L"_.");
    CHECK(sanitizeFileName(L"AC/DC: Back?") == L"AC_DC: Back?");
    CHECK(sanitizeFileName(L"a\tb\r\nc") == L"a b c");
    CHECK(sanitizeFileName(std::wstring(L"a\x01") + L"b") == L"a_b");
    CHECK(sanitizeFileName(L"") == L"_" && sanitizeFileName(L"   ") == L"_");
    // At most 200 UTF-8 bytes (NAME_MAX is 255 bytes): 150 two-byte letters keep 100.
    CHECK(sanitizeFileName(std::wstring(150, L'\u011F'), 200) == std::wstring(100, L'\u011F'));
    CHECK(sanitizeFileName("Beyonc\xC3\xA9", 80) == L"Beyonc\u00E9");
#endif
}

// ---- app/DownloadRecords -----------------------------------------------------------------------------------------------

static DownloadItem item(std::string id, DlState state, bool synced = false, std::string file = {}) {
    DownloadItem d;
    d.track.id = std::move(id);
    d.track.name = "Song " + d.track.id;
    d.state = state;
    d.synced = synced;
    d.filePath = std::move(file);
    d.addedAt = 1700000000;
    return d;
}

static void testRecords(const fs::path& dir) {
    std::printf("records\n");
    std::vector<DownloadItem> items = {
        item("spotify:track:done", DlState::Done, false, "C:\\Music\\A\\B\\Song.mp3"),
        item("spotify:track:fail", DlState::Failed),
        item("spotify:track:mine", DlState::Queued),            // the user's: kept across a quit / crash
        item("spotify:track:busy", DlState::Downloading),       // the user's, half done: queued again
        item("spotify:track:sync", DlState::Queued, true),      // the sync's: it queues the song again itself
        item("spotify:track:syncdone", DlState::Done, true, "C:\\Music\\X.mp3"),
    };
    items[0].cutSegments = 2;
    items[0].cutMs = 31000;
    items[1].error = "no match";
    items[3].progress = 0.4f;
    items[3].filePath = "C:\\Music\\partial.mp3";
    const Collection col{"col:1", "Yol", {"spotify:track:done"}, 1700000001};
    const auto j = dlrec::toJson(items, {col});
    auto back = dlrec::fromJson(nlohmann::json::parse(j.dump()));
    CHECK(back.items.size() == 5);
    const auto find = [&](const std::string& id) -> const DownloadItem* {
        for (const auto& d : back.items)
            if (d.track.id == id) return &d;
        return nullptr;
    };
    CHECK(find("spotify:track:done") && find("spotify:track:done")->state == DlState::Done &&
          find("spotify:track:done")->cutSegments == 2 && find("spotify:track:done")->progress == 1.f);
    CHECK(find("spotify:track:fail") && find("spotify:track:fail")->error == "no match");
    CHECK(find("spotify:track:mine") && find("spotify:track:mine")->state == DlState::Queued && !find("spotify:track:mine")->synced);
    CHECK(find("spotify:track:busy") && find("spotify:track:busy")->state == DlState::Queued &&
          find("spotify:track:busy")->filePath.empty());
    CHECK(!find("spotify:track:sync"));
    CHECK(find("spotify:track:syncdone") && find("spotify:track:syncdone")->synced);
    CHECK(back.collections.size() == 1 && back.collections[0].trackIds.size() == 1);
    // Older files: no "s" = done; unknown states, records without an id and duplicates are dropped.
    const auto old = dlrec::fromJson(nlohmann::json::parse(
        R"({"version":1,"items":[{"t":{"id":"a","n":"A"},"f":"C:\\a.mp3"},{"t":{"id":"a","n":"A2"}},)"
        R"({"t":{"id":"b"},"s":"weird"},{"t":{}},7,{"t":{"id":"q"},"s":"queued","sy":true}]})"));
    CHECK(old.items.size() == 1 && old.items[0].state == DlState::Done && old.items[0].filePath == "C:\\a.mp3");

#ifdef _WIN32
    // Two catalogs' copies of one song share a file (compared as Windows does: case-insensitive).
    const std::vector<DownloadItem> shared = {item("spotify:track:1", DlState::Done, false, "C:\\Music\\Song.mp3"),
                                              item("mb:1", DlState::Done, false, "c:\\music\\SONG.mp3"),
                                              item("spotify:track:2", DlState::Done, false, "C:\\Music\\Other.mp3")};
    CHECK(dlrec::fileShared(shared, "C:\\Music\\Song.mp3", "spotify:track:1"));
    CHECK(!dlrec::fileShared(shared, "C:\\Music\\Other.mp3", "spotify:track:2"));
    CHECK(!dlrec::fileShared(shared, "", "x"));
    const DownloadItem* other = dlrec::doneWithFile(shared, L"C:\\MUSIC\\song.mp3", "spotify:track:1");
    CHECK(other && other->track.id == "mb:1");
    CHECK(!dlrec::doneWithFile(shared, L"C:\\Music\\Other.mp3", "spotify:track:2"));
#else
    // Two catalogs' copies of one song share a file; Linux tells names apart by case, so SONG.mp3 is another file.
    const std::vector<DownloadItem> shared = {item("spotify:track:1", DlState::Done, false, "/home/u/Music/Song.mp3"),
                                              item("mb:1", DlState::Done, false, "/home/u/Music/Song.mp3"),
                                              item("spotify:track:2", DlState::Done, false, "/home/u/Music/SONG.mp3")};
    CHECK(dlrec::fileShared(shared, "/home/u/Music/Song.mp3", "spotify:track:1"));
    CHECK(!dlrec::fileShared(shared, "/home/u/Music/SONG.mp3", "spotify:track:2"));
    CHECK(!dlrec::fileShared(shared, "", "x"));
    const DownloadItem* other = dlrec::doneWithFile(shared, L"/home/u/Music/Song.mp3", "spotify:track:1");
    CHECK(other && other->track.id == "mb:1");
    CHECK(!dlrec::doneWithFile(shared, L"/home/u/Music/song.mp3", "spotify:track:1"));
    CHECK(!dlrec::doneWithFile(shared, L"/home/u/Music/SONG.mp3", "spotify:track:2"));
#endif

#ifdef _WIN32
    // A 0.12 download whose folder and file names were cut inside an emoji: the record holds U+FFFD and names no file.
    const fs::path album = dir / (std::wstring(L"Album ") + L'\xD83D');
    const fs::path song = album / (std::wstring(L"Title ") + L'\xD83D' + L".mp3");
    fs::create_directories(album);
    writeRaw(song, "ID3");
    CHECK(fs::exists(song));
    const std::string stored = toUtf8(song.wstring());
    CHECK(stored.find("\xEF\xBF\xBD") != std::string::npos);
    CHECK(!fs::exists(fs::path(toWide(stored))));   // what 0.12 looked for
    const auto found = dlrec::findLossyPath(stored);
    CHECK(found && *found == song);
    const fs::path clean = dlrec::cleanedPath(song);
    CHECK(clean == dir / L"Album" / L"Title.mp3");   // the name the sanitizer gives the title now
    CHECK(dlrec::cleanedPath(dir / (std::wstring(L"\xDE00 . ") + L".m4a")) == dir / L"_.m4a");
    CHECK(!dlrec::findLossyPath(toUtf8((dir / L"nothing\uFFFD.mp3").wstring())).has_value());
    CHECK(!dlrec::findLossyPath(toUtf8(song.wstring() + L"x")).has_value());
    CHECK(!dlrec::findLossyPath("C:\\Music\\fine.mp3").has_value());   // no U+FFFD: not looked for
#else
    // Linux: names whose bytes aren't valid UTF-8 (another tool's, or a Windows name cut inside an emoji on a shared
    // drive) read back with U+FFFD for each bad sequence, so a record holding that reading names no file.
    const fs::path album = dir / "Album \xF0\x9F";            // an emoji's first two bytes
    const fs::path song = album / "Title \xF0\x9F\x98.mp3";   // its first three
    fs::create_directories(album);
    writeRaw(song, "ID3");
    CHECK(fs::exists(song));
    const std::string stored = toUtf8(toWide(song.string()));
    CHECK(stored.find("\xEF\xBF\xBD") != std::string::npos);
    CHECK(!fs::exists(fs::path(stored)));
    const auto found = dlrec::findLossyPath(stored);
    CHECK(found && *found == song);
    CHECK(dlrec::cleanedPath(song) == dir / "Album" / "Title.mp3");   // the bad bytes go, the extension stays
    CHECK(dlrec::cleanedPath(dir / "\xFF . .m4a") == dir / "_.m4a");
    CHECK(dlrec::cleanedPath(dir / "Caf\xC3\xA9" / "\xC3\x87.mp3") == dir / "Caf\xC3\xA9" / "\xC3\x87.mp3");   // valid: kept
    // A lone surrogate written as three bytes (WTF-8), as a Windows name may come through a Linux NTFS driver.
    const fs::path half = dir / "Half \xED\xA0\xBD.mp3";
    writeRaw(half, "ID3");
    const auto foundHalf = dlrec::findLossyPath(toUtf8(toWide(half.string())));
    CHECK(foundHalf && *foundHalf == half);
    CHECK(dlrec::cleanedPath(half) == dir / "Half.mp3");
    // A valid name holding a real U+FFFD is found as stored: nothing to look for.
    const fs::path real = dir / "Real \xEF\xBF\xBD.mp3";
    writeRaw(real, "ID3");
    CHECK(!dlrec::findLossyPath(real.string()).has_value());
    CHECK(!dlrec::findLossyPath((dir / "nothing\xEF\xBF\xBD.mp3").string()).has_value());
    CHECK(!dlrec::findLossyPath(stored + "x").has_value());
    CHECK(!dlrec::findLossyPath("/home/u/Music/fine.mp3").has_value());   // no U+FFFD: not looked for
    CHECK(!dlrec::findLossyPath("Music/\xEF\xBF\xBD.mp3").has_value());  // not absolute
#endif
}

// ---- exit: core/ThreadPool::waitIdle -----------------------------------------------------------------------------------

// What App frees at exit (MatchService, AudioCache, the Spotify session); the download worker holds a raw pointer.
struct FakeService {
    std::atomic<bool>* alive;
    explicit FakeService(std::atomic<bool>* a) : alive(a) { *alive = true; }
    ~FakeService() { *alive = false; }
};

static void testExit() {
    std::printf("exit\n");
    ThreadPool pool(3);
    std::atomic<bool> alive{false}, usedAfterFree{false}, finished{false};
    auto* service = new FakeService(&alive);
    YoutubeExplode::CancellationTokenSource cts;
    // A slow download: 20 ms chunks for up to 20 s, each using the service, stopping between chunks when cancelled.
    pool.post([service, ct = cts.token(), &alive, &usedAfterFree, &finished] {
        for (int chunk = 0; chunk < 1000 && !ct.isCancellationRequested(); ++chunk) {
            if (!alive) usedAfterFree = true;
            (void)service->alive;
            std::this_thread::sleep_for(20ms);
        }
        finished = true;
    }, Priority::Low);
    pool.post([] { std::this_thread::sleep_for(30ms); });   // queued work is waited for too
    std::this_thread::sleep_for(60ms);
    CHECK(pool.running() >= 1);
    CHECK(!pool.waitIdle(50ms));   // still downloading
    // The exit: cancel, wait for the pool, only then free the service.
    const auto t0 = std::chrono::steady_clock::now();
    cts.cancel();
    CHECK(pool.waitIdle(4000ms));
    const auto waited = std::chrono::steady_clock::now() - t0;
    CHECK(waited < 500ms);
    CHECK(finished && pool.running() == 0 && pool.pending() == 0);
    delete service;
    CHECK(!usedAfterFree);

    // A task that ignores the cancel: the wait times out (App then keeps the services and main ends the process).
    std::atomic<bool> release{false};
    pool.post([&release] {
        while (!release) std::this_thread::sleep_for(5ms);
    });
    std::this_thread::sleep_for(20ms);
    const auto t1 = std::chrono::steady_clock::now();
    CHECK(!pool.waitIdle(150ms));
    CHECK(std::chrono::steady_clock::now() - t1 < 1000ms);
    CHECK(pool.running() == 1);
    release = true;
    CHECK(pool.waitIdle(2000ms));
}

// ---- timing: what library.json's save costs where (printed, not checked) -------------------------------------------------

// Library::saveIfDirty copies the model on the UI thread; a worker serializes it and writes it (flushed). 0.12 did all of
// it on the UI thread without the flush. Measured with a large library: 10 000 liked songs + 300 history entries.
static void testTiming(const fs::path& dir) {
    std::printf("timing\n");
    std::vector<catalog::Track> liked(10'000);
    for (size_t i = 0; i < liked.size(); ++i) {
        auto& t = liked[i];
        t.id = "spotify:track:" + std::to_string(1'000'000 + i);
        t.name = "Song number " + std::to_string(i);
        t.artists = {{"spotify:artist:" + std::to_string(i % 700), "Artist " + std::to_string(i % 700)}};
        t.album.id = "spotify:album:" + std::to_string(i / 12);
        t.album.name = "Album " + std::to_string(i / 12);
        t.album.images = {{"https://i.scdn.co/image/ab67616d0000b273" + std::to_string(i), 640, 640},
                          {"https://i.scdn.co/image/ab67616d00001e02" + std::to_string(i), 300, 300}};
        t.durationMs = 200'000 + static_cast<int>(i);
    }
    const std::vector<catalog::Track> history(liked.begin(), liked.begin() + 300);
    using clock = std::chrono::steady_clock;
    const auto ms = [](clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); };
    const auto t0 = clock::now();
    const auto copyLiked = liked;
    const auto copyHistory = history;
    const auto t1 = clock::now();
    nlohmann::json j;
    j["liked"] = nlohmann::json::array();
    for (const auto& t : copyLiked) j["liked"].push_back(app::toJson(t));
    j["history"] = nlohmann::json::array();
    for (const auto& t : copyHistory) j["history"].push_back({{"t", app::toJson(t)}, {"at", 1}});
    const std::string text = j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    const auto t2 = clock::now();
    CHECK(safefile::write(dir / L"library.json", text));
    const auto t3 = clock::now();
    std::printf("  %zu KB: copy (UI thread) %.1f ms; serialize %.1f ms + flushed write %.1f ms (worker)\n", text.size() / 1024,
                ms(t1 - t0), ms(t2 - t1), ms(t3 - t2));
    CHECK(copyLiked.size() == liked.size());
}

int main() {
    st::testenv::utf8Console();
    // Per process: parallel runs (several checkouts) must not delete each other's files.
    const fs::path dir = st::testenv::tempDir() / (L"shadetube_userdata_test_" + std::to_wstring(st::testenv::pid()));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir / L"profile", ec);
    // The settings file of this run (core/Paths reads it once, before anything else asks).
    st::testenv::setEnv("SHADETUBE_DATA_DIR", dir / L"profile");

    testSafeFile(dir);
    testSettings(dir / L"profile");
    testNames();
    testRecords(dir);
    testExit();
    testTiming(dir);

    fs::remove_all(dir, ec);
    if (g_failures) {
        std::printf("\n%d of %d check(s) FAILED\n", g_failures, g_checks);
        return 1;
    }
    std::printf("\nall %d userdata checks passed\n", g_checks);
    return 0;
}
