// Developer test for audio/Downloader (offline, no network): the stream copied verbatim from a local source.
//   1. writes two sources of patterned bytes: ~3 MB (several 256 KB chunks, not a whole number of them) and 100 bytes;
//   2. downloads each (localPath source): Ok, the output identical byte for byte, progress rising and ending at exactly
//      1, no "<out>.part" left; a file already at the destination is replaced;
//   3. cancel, set before the start and from the progress callback mid-copy: Cancelled, no .part file, and the
//      destination either absent or (when a file was there) untouched;
//   4. errors: a missing source (NetworkError: the source fails), an empty request and a missing destination folder
//      (IoError), none of them leaving a file behind.
//   downloads_test            run everything
//   downloads_test --keep     keep the generated files (prints the folder)
#include "audio/Downloader.h"

#define ST_TEST_WMAIN
#include "../common/TestPlatform.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
namespace audio = st::audio;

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

constexpr size_t kLargeBytes = 3 * 1024 * 1024 + 12345;
constexpr size_t kSmallBytes = 100;

// Bytes that differ from offset to offset (a dropped, repeated or reordered chunk changes the output).
std::vector<uint8_t> pattern(size_t n) {
    std::vector<uint8_t> v(n);
    uint32_t x = 0x12345678u;
    for (size_t i = 0; i < n; ++i) {
        x = x * 1664525u + 1013904223u;
        v[i] = static_cast<uint8_t>(x >> 24);
    }
    return v;
}

bool writeFile(const fs::path& p, const std::vector<uint8_t>& data) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    return static_cast<bool>(f);
}

std::vector<uint8_t> readFile(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

fs::path partOf(const fs::path& out) {
    fs::path p = out;
    p += ".part";
    return p;
}

audio::DownloadRequest request(const fs::path& source, const fs::path& out) {
    audio::DownloadRequest req;
    req.localPath = source.wstring();
    req.mimeType = "audio/mp4";
    req.outPath = out.wstring();
    return req;
}

// Downloads `source` to `out` and checks the result is an exact copy with a sane progress sequence.
void checkCopy(const fs::path& source, const fs::path& out, const std::vector<uint8_t>& expected) {
    std::vector<float> reports;
    std::atomic<bool> cancel{false};
    CHECK(audio::downloadTrack(request(source, out), [&](float f) { reports.push_back(f); }, cancel) ==
          audio::DownloadStatus::Ok);
    CHECK(readFile(out) == expected);
    std::error_code ec;
    CHECK(!fs::exists(partOf(out), ec));
    bool rising = true;
    for (size_t i = 1; i < reports.size(); ++i) rising = rising && reports[i] > reports[i - 1];
    std::printf("    %zu progress report(s)\n", reports.size());
    CHECK(!reports.empty() && reports.back() == 1.0f);
    CHECK(!reports.empty() && rising && reports.front() > 0.0f);
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);
    const bool keep = argc > 1 && std::wstring(argv[1]) == L"--keep";

    const fs::path dir =
        fs::temp_directory_path() / (L"shadetube_downloads_test_" + std::to_wstring(GetCurrentProcessId()));
    std::error_code ec;
    fs::create_directories(dir, ec);
    const fs::path largeSrc = dir / L"large.src";
    const fs::path smallSrc = dir / L"small.src";
    const auto largeBytes = pattern(kLargeBytes);
    const auto smallBytes = pattern(kSmallBytes);

    std::printf("[sources]\n");
    CHECK(writeFile(largeSrc, largeBytes));
    CHECK(writeFile(smallSrc, smallBytes));

    std::printf("[copy: %zu bytes]\n", kLargeBytes);
    checkCopy(largeSrc, dir / L"large.m4a", largeBytes);
    {
        // Several reports: one per 256 KB chunk, then 1 once the file is in place.
        std::vector<float> reports;
        std::atomic<bool> cancel{false};
        const auto onProgress = [&](float f) { reports.push_back(f); };
        const auto status = audio::downloadTrack(request(largeSrc, dir / L"large2.m4a"), onProgress, cancel);
        CHECK(status == audio::DownloadStatus::Ok);
        CHECK(reports.size() == (kLargeBytes + 256 * 1024 - 1) / (256 * 1024));
    }

    std::printf("[copy: %zu bytes]\n", kSmallBytes);
    checkCopy(smallSrc, dir / L"small.m4a", smallBytes);

    std::printf("[copy over an existing file]\n");
    const fs::path existing = dir / L"existing.m4a";
    CHECK(writeFile(existing, pattern(5000)));
    checkCopy(smallSrc, existing, smallBytes);

    std::printf("[cancel before the start: Cancelled, no output and no .part file]\n");
    {
        const fs::path out = dir / L"cancelled.m4a";
        std::atomic<bool> cancel{true};
        CHECK(audio::downloadTrack(request(largeSrc, out), {}, cancel) == audio::DownloadStatus::Cancelled);
        CHECK(!fs::exists(out, ec));
        CHECK(!fs::exists(partOf(out), ec));
    }

    std::printf("[cancel mid-copy: Cancelled, no .part file, the earlier file at the destination untouched]\n");
    {
        const fs::path out = dir / L"kept.m4a";
        const auto before = pattern(777);
        CHECK(writeFile(out, before));
        std::atomic<bool> cancel{false};
        int reports = 0;
        const auto onProgress = [&](float) {
            ++reports;
            cancel = true;   // after the first chunk
        };
        CHECK(audio::downloadTrack(request(largeSrc, out), onProgress, cancel) == audio::DownloadStatus::Cancelled);
        CHECK(reports == 1);
        CHECK(readFile(out) == before);
        CHECK(!fs::exists(partOf(out), ec));
    }

    std::printf("[errors]\n");
    {
        std::atomic<bool> cancel{false};
        const fs::path out = dir / L"missing.m4a";
        CHECK(audio::downloadTrack(request(dir / L"no_such_source.src", out), {}, cancel) ==
              audio::DownloadStatus::NetworkError);
        CHECK(!fs::exists(out, ec) && !fs::exists(partOf(out), ec));

        CHECK(audio::downloadTrack(audio::DownloadRequest{}, {}, cancel) == audio::DownloadStatus::IoError);
        audio::DownloadRequest noOut = request(smallSrc, dir / L"unused.m4a");
        noOut.outPath.clear();
        CHECK(audio::downloadTrack(noOut, {}, cancel) == audio::DownloadStatus::IoError);

        const fs::path nowhere = dir / L"no_such_folder" / L"x.m4a";
        CHECK(audio::downloadTrack(request(smallSrc, nowhere), {}, cancel) == audio::DownloadStatus::IoError);
        CHECK(!fs::exists(nowhere.parent_path(), ec));
    }

    if (keep) {
        std::printf("files kept in %s\n", reinterpret_cast<const char*>(dir.u8string().c_str()));
    } else {
        fs::remove_all(dir, ec);
    }
    std::printf(g_failures ? "\n%d FAILURE(S)\n" : "\nALL PASSED\n", g_failures);
    return g_failures ? 1 : 0;
}
