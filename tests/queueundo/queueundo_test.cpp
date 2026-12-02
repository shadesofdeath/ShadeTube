// Developer test for undoing "Sırayı temizle" (player::Player::restoreOrder, the toast's "Geri al"), offline: a real
// Player on generated silent WAVs at volume 0.
//   restore     the order from before the clear comes back with the same slot playing; songs added after the clear
//               go after it
//   refused     a new queue (other items / another song playing), a bad order or a command filter that takes the
//               command (a listen-together guest) leave the queue alone
//   queueundo_test
// Runs in a temporary profile (SHADETUBE_DATA_DIR).
#include "core/Dispatcher.h"
#include "player/Player.h"
#include "youtube/MatchService.h"

#include <windows.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using st::catalog::Track;
using st::player::Player;

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                       \
    do {                                                                                  \
        if (cond) {                                                                       \
            std::printf("  ok    %s\n", #cond);                                           \
        } else {                                                                          \
            std::printf("  FAIL  %s  (line %d)\n", #cond, __LINE__);                      \
            ++g_failures;                                                                 \
        }                                                                                 \
    } while (0)

Track T(const std::string& id) {
    Track t;
    t.id = id;
    t.name = "Song " + id;
    t.artists = {{"", "Tester"}};
    t.durationMs = 20000;
    return t;
}

// 20 s of silence, 44.1 kHz stereo.
void writeSilentWav(const fs::path& path) {
    constexpr uint32_t rate = 44100, channels = 2, frames = rate * 20;
    const uint32_t data = frames * channels * 2;
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    auto u32 = [&](uint32_t v) { f.write(reinterpret_cast<const char*>(&v), 4); };
    auto u16 = [&](uint16_t v) { f.write(reinterpret_cast<const char*>(&v), 2); };
    f.write("RIFF", 4);
    u32(36 + data);
    f.write("WAVEfmt ", 8);
    u32(16);
    u16(1);
    u16(channels);
    u32(rate);
    u32(rate * channels * 2);
    u16(channels * 2);
    u16(16);
    f.write("data", 4);
    u32(data);
    const std::vector<char> zeros(data, 0);
    f.write(zeros.data(), static_cast<std::streamsize>(zeros.size()));
}

void pumpFor(DWORD ms) {
    const DWORD start = GetTickCount();
    while (GetTickCount() - start < ms) {
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 10, QS_ALLINPUT);
        MSG m;
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
    }
}

std::vector<std::string> ids(const Player& p) {
    std::vector<std::string> out;
    for (int i : p.order()) out.push_back(p.items()[i].id);
    return out;
}

using S = std::vector<std::string>;

} // namespace

int wmain() {
    const fs::path tmp = fs::temp_directory_path() / (L"shadetube_queueundo_test_" + std::to_wstring(GetCurrentProcessId()));
    std::error_code ec;
    fs::remove_all(tmp, ec);
    fs::create_directories(tmp);
    SetEnvironmentVariableW(L"SHADETUBE_DATA_DIR", (tmp / L"profile").c_str());   // never the user's profile
    st::Dispatcher::init();
    std::map<std::string, fs::path> files;
    for (const char* id : {"a", "b", "c", "d", "e", "f", "x", "y"}) {
        files[id] = tmp / (std::string(id) + ".wav");
        writeSilentWav(files[id]);
    }
    st::youtube::MatchService matcher{YoutubeExplode::YoutubeClient()};
    {
        Player player(matcher);
        player.setVolume(0.f);
        player.localFileFor = [&](const std::string& id) {
            const auto it = files.find(id);
            return it == files.end() ? std::wstring{} : it->second.wstring();
        };

        std::printf("restore\n");
        player.playContext({T("a"), T("b"), T("c"), T("d"), T("e")}, 1, {"test", L"Test"});
        pumpFor(300);
        CHECK(player.currentOrderIndex() == 1 && player.current() && player.current()->id == "b");
        const std::vector<int> before = player.order();
        const int pos = player.currentOrderIndex();
        player.clearQueue();
        CHECK(ids(player) == (S{"b"}));
        player.enqueue({T("f")});   // added after the clear
        CHECK(ids(player) == (S{"b", "f"}));
        CHECK(player.restoreOrder(before, pos));
        CHECK(ids(player) == (S{"a", "b", "c", "d", "e", "f"}));
        CHECK(player.currentOrderIndex() == 1 && player.current() && player.current()->id == "b");
        CHECK(!player.restoreOrder({0, 0, 1}, 1));   // an item twice: refused
        CHECK(ids(player) == (S{"a", "b", "c", "d", "e", "f"}));

        std::printf("refused\n");
        const std::vector<int> full = player.order();
        player.clearQueue();
        // A filter that takes the command (a listen-together guest): nothing changes.
        player.commandFilter = [](Player::Command c, const Player::CommandArgs&) { return c == Player::Command::Move; };
        CHECK(!player.restoreOrder(full, 1));
        CHECK(ids(player) == (S{"b"}));
        player.commandFilter = nullptr;
        // Another queue meanwhile: refused.
        player.playContext({T("x"), T("y")}, 0, {"test2", L"Test 2"});
        pumpFor(300);
        CHECK(!player.restoreOrder(full, 1));
        CHECK(ids(player) == (S{"x", "y"}));
    }
    st::Dispatcher::shutdown();
    fs::remove_all(tmp, ec);
    std::printf(g_failures ? "\n%d FAILED\n" : "\nall passed\n", g_failures);
    return g_failures ? 1 : 0;
}
