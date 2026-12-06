// Linux behaviour of the local library (app/LocalLibrary, app/DroppedFiles) where it differs from Windows:
//   - paths are told apart exactly: "Song.wav" and "song.wav" in one folder are two files, two tracks, two ids, and a
//     drop of both keeps both (Windows folds case, so there they are one file);
//   - folder art is still found without case (Cover.JPG), and "." files never count;
//   - an fstab mount point that isn't mounted (a drive unplugged, its empty mount folder left behind) is unreachable,
//     not empty: local::FstabMounts over fstab / mounts files of the test's own.
//   localscan_test                    the checks above, in a folder of its own under /tmp (removed at the end)
//   localscan_test --offline <dir>    also: <dir> is on an fstab mount point that isn't mounted on this system; a scan
//                                     of it keeps a previous entry under it (run in a mount namespace with an fstab
//                                     bound over /etc/fstab: see tests/localscan/CMakeLists.txt)
#include "app/DroppedFiles.h"
#include "app/LocalLibrary.h"
#include "core/Utf.h"

#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace st;
using namespace st::app;

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(cond)                                                                \
    do {                                                                           \
        ++g_checks;                                                                \
        if (!(cond)) {                                                             \
            ++g_failures;                                                          \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);            \
        }                                                                          \
    } while (0)

void put32(std::string& b, uint32_t v) {
    for (int i = 0; i < 4; ++i) b += static_cast<char>((v >> (8 * i)) & 0xFF);
}

// A short silent 16-bit stereo WAV (no tags: the title comes from the file name).
void writeWav(const fs::path& p) {
    constexpr uint32_t kRate = 44100, kFrames = 4410;
    const uint32_t dataBytes = kFrames * 4;
    std::string b = "RIFF";
    put32(b, 36 + dataBytes);
    b += "WAVEfmt ";
    put32(b, 16);
    b += std::string("\x01\x00\x02\x00", 4);
    put32(b, kRate);
    put32(b, kRate * 4);
    b += std::string("\x04\x00\x10\x00", 4);
    b += "data";
    put32(b, dataBytes);
    b.append(dataBytes, '\0');
    std::ofstream(p, std::ios::binary).write(b.data(), static_cast<std::streamsize>(b.size()));
}

void writeText(const fs::path& p, const std::string& s) { std::ofstream(p, std::ios::binary) << s; }

void testExactPaths(const fs::path& work) {
    const fs::path dir = work / "Music";
    fs::create_directories(dir);
    const fs::path upper = dir / "Song.wav", lower = dir / "song.wav";
    writeWav(upper);
    writeWav(lower);
    const std::wstring wu = toWide(upper.string()), wl = toWide(lower.string());

    CHECK(local::trackIdFor(wu) != local::trackIdFor(wl));
    CHECK(local::trackIdFor(wu) == local::trackIdFor(wu));
    CHECK(local::isUnder(wu, toWide(dir.string())));
    CHECK(!local::isUnder(toWide((work / "music" / "Song.wav").string()), toWide(dir.string())));
    CHECK(local::isAudioFile(L"/x/A.WAV") && local::isAudioFile(L"/x/a.Flac"));   // extensions still without case

    local::ScanOptions o;
    o.folders = {toWide(dir.string())};
    local::ScanStats stats;
    const auto first = local::scan(o, {}, &stats);
    CHECK(first.size() == 2);
    CHECK(stats.files == 2 && stats.read == 2 && !stats.incomplete);
    bool sawUpper = false, sawLower = false;
    for (const auto& e : first) {
        sawUpper = sawUpper || e.path == wu;
        sawLower = sawLower || e.path == wl;
    }
    CHECK(sawUpper && sawLower);

    // A rescan keeps both from the index, each matched to its own file.
    local::ScanStats again;
    const auto second = local::scan(o, first, &again);
    CHECK(second.size() == 2 && again.reused == 2 && again.read == 0);

    // One file gone: only it drops.
    fs::remove(lower);
    local::ScanStats third;
    const auto after = local::scan(o, second, &third);
    CHECK(after.size() == 1 && third.removed == 1 && !after.empty() && after[0].path == wu);
    writeWav(lower);

    // A folder named with another case is another folder: listing both reads each once.
    const fs::path other = work / "music";
    fs::create_directories(other);
    writeWav(other / "Song.wav");
    o.folders = {toWide(dir.string()), toWide(other.string())};
    const auto both = local::scan(o, {}, nullptr);
    CHECK(both.size() == 3);

    // Dropped files: both spellings stay, and remembering them keeps both.
    const auto got = dropped::collect({wu, wl}, {});
    CHECK(got.entries.size() == 2 && got.skipped == 0);
    std::vector<local::Entry> remembered;
    dropped::mergeRemembered(remembered, got.entries);
    CHECK(remembered.size() == 2);
    dropped::mergeRemembered(remembered, {got.entries[0]});   // the same file again: moves, no duplicate
    CHECK(remembered.size() == 2 && remembered.back().path == got.entries[0].path);
}

// Folder art (#44): names without case although the file system keeps it, "." files (hidden, macOS "._" forks)
// never count, a link to a picture does and a folder named like one doesn't.
void testFolderArt(const fs::path& work) {
    const fs::path covers = work / "covers";
    fs::create_directories(covers);
    // A song in a folder of its own with these pictures: refreshEntry's cover, the file name only ("" = none).
    const auto coverOf = [&](const char* folder, std::initializer_list<const char*> pictures) {
        const fs::path dir = work / "art" / folder;
        fs::create_directories(dir);
        for (const char* p : pictures) writeText(dir / p, "picture");
        writeWav(dir / "Song.wav");
        local::Entry e;
        e.path = toWide((dir / "Song.wav").string());
        if (!local::refreshEntry(e, covers)) return std::string("?");
        return e.cover.empty() ? std::string() : fs::path(toUtf8(e.cover)).filename().string();
    };
    CHECK(coverOf("upper", {"Cover.JPG"}) == "Cover.JPG");   // missed before: only cover.jpg in lower case
    CHECK(coverOf("both", {"cover.jpg", "Cover.jpg"}) == "Cover.jpg");
    CHECK(coverOf("wmp", {"AlbumArt_{7A1C}_Small.jpg", "AlbumArt_{7A1C}_Large.jpg", "AlbumArtSmall.jpg"}) ==
          "AlbumArt_{7A1C}_Large.jpg");
    CHECK(coverOf("forks", {"._cover.jpg", ".folder.jpg", "Front.webp"}) == "Front.webp");
    CHECK(coverOf("only", {"scan.bmp"}) == "scan.bmp");
    CHECK(coverOf("several", {"scan1.jpg", "scan2.jpg"}).empty());
    const fs::path linked = work / "art" / "linked";
    fs::create_directories(linked / "cover.jpg");   // a folder
    fs::create_symlink(work / "art" / "upper" / "Cover.JPG", linked / "Folder.png");
    CHECK(coverOf("linked", {}) == "Folder.png");
}

void testFstab(const fs::path& work) {
    const fs::path fstab = work / "fstab", mounts = work / "mounts";
    writeText(fstab,
              "# <file system> <mount point> <type> <options> <dump> <pass>\n"
              "UUID=1111 /               ext4 errors=remount-ro 0 1\n"
              "UUID=2222 none            swap sw 0 0\n"
              "UUID=3333 /data/          ext4 defaults,nofail 0 2\n"
              "UUID=4444 /data/inner     ext4 defaults,nofail 0 2\n"
              "//nas/music /srv/nas\\040music cifs noauto,_netdev 0 0\n"
              "UUID=5555 /mnt/backup     ext4 defaults 0 2\n");
    writeText(mounts,
              "/dev/sda1 / ext4 rw,relatime 0 0\n"
              "proc /proc proc rw 0 0\n"
              "/dev/sdc1 /data/inner ext4 rw 0 0\n"
              "/dev/sdd1 /mnt/backup ext4 rw 0 0\n");
    const local::FstabMounts m(fstab.c_str(), mounts.c_str());
    CHECK(m.offline(L"/data"));                     // the mount point itself (its empty folder lists fine)
    CHECK(m.offline(L"/data/Music/Rock"));
    CHECK(!m.offline(L"/data/inner"));              // the deeper point decides: mounted
    CHECK(!m.offline(L"/data/inner/Music"));
    CHECK(!m.offline(L"/database/Music"));          // not inside /data
    CHECK(m.offline(L"/srv/nas music/Albums"));     // "\040" in fstab is a space
    CHECK(!m.offline(L"/mnt/backup/Music"));
    CHECK(!m.offline(L"/home/u/Music"));            // only "/" holds it: always there
    CHECK(!m.offline(L"/"));

    const local::FstabMounts none((work / "no-fstab").c_str(), mounts.c_str());
    CHECK(!none.offline(L"/data/Music"));

    // The system's own: whatever it holds, a folder on "/" is never offline.
    const local::FstabMounts system;
    CHECK(!system.offline(toWide(work.string())));
}

// <dir> lies on an fstab mount point that isn't mounted: a scan keeps a previous entry under it.
void testOffline(const std::wstring& dir) {
    CHECK(local::FstabMounts().offline(dir));
    local::Entry e;
    e.path = dir + L"/Artist/Song.mp3";
    e.size = 1234;
    e.mtime = 1;
    e.title = "Song";
    local::ScanOptions o;
    o.folders = {dir};
    local::ScanStats stats;
    const auto out = local::scan(o, {e}, &stats);
    CHECK(out.size() == 1 && !out.empty() && out[0].path == e.path);
    CHECK(stats.carried == 1 && stats.removed == 0 && stats.incomplete);
    CHECK(stats.missingRoots.size() == 1 && !stats.missingRoots.empty() && stats.missingRoots[0] == dir);
}

} // namespace

int main(int argc, char** argv) {
    std::string offline;
    for (int i = 1; i < argc; ++i)
        if (std::strcmp(argv[i], "--offline") == 0 && i + 1 < argc) offline = argv[++i];

    const fs::path work = fs::temp_directory_path() / ("ShadeTube-localscan-test-" + std::to_string(::getpid()));
    fs::remove_all(work);
    fs::create_directories(work);
    testExactPaths(work);
    testFolderArt(work);
    testFstab(work);
    if (!offline.empty()) testOffline(toWide(offline));
    fs::remove_all(work);

    std::printf("localscan_test: %d checks, %d failures%s\n", g_checks, g_failures, offline.empty() ? "" : " (offline scan included)");
    return g_failures == 0 ? 0 : 1;
}
