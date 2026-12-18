// Linux memory diagnostics from /proc/self (status, smaps_rollup, maps) and glibc's allocator (mallinfo2). The fields of
// Snapshot keep their Windows names; what they mean here:
//   privateCommit      anonymous memory, resident + swapped out (RssAnon + VmSwap): what the process really costs
//   workingSet         VmRSS (resident, private + shared)
//   privateWorkingSet  RssAnon (resident private): what a task manager's "Memory" column shows
//   committedPrivate   anonymous resident pages (smaps_rollup "Anonymous")
//   committedMapped    resident file-backed pages that are not the executable / libraries (RssFile + RssShmem - image)
//   committedImage     resident pages of the executable and shared libraries (r-x / r-- mappings of *.so and the exe)
//   heapCommitted      malloc's arenas and mmap'ed blocks; heapAllocated: the bytes in use
#include "core/MemoryStats.h"

#include <malloc.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <format>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace st::mem {

namespace {

double mb(uint64_t bytes) { return static_cast<double>(bytes) / (1024.0 * 1024.0); }

// "Key:   1234 kB" lines of a /proc file.
std::map<std::string, uint64_t> kbFields(const char* file) {
    std::map<std::string, uint64_t> out;
    std::ifstream in(file);
    std::string line;
    while (std::getline(in, line)) {
        const size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::istringstream v(line.substr(colon + 1));
        uint64_t n = 0;
        std::string unit;
        if (v >> n) {
            v >> unit;
            out[line.substr(0, colon)] = unit == "kB" ? n * 1024 : n;
        }
    }
    return out;
}

// Resident bytes of the executable's and the shared libraries' mappings (smaps: each mapping's Rss).
uint64_t imageResident() {
    std::ifstream in("/proc/self/smaps");
    std::string line;
    bool image = false;
    uint64_t total = 0;
    while (std::getline(in, line)) {
        if (!line.empty() && std::isxdigit(static_cast<unsigned char>(line[0])) && line.find('-') < 17) {
            // "start-end perms offset dev inode path"
            const size_t slash = line.find('/');
            const std::string path = slash == std::string::npos ? std::string() : line.substr(slash);
            image = !path.empty() && (path.find(".so") != std::string::npos || line.find(" r-xp ") != std::string::npos);
        } else if (image && line.starts_with("Rss:")) {
            std::istringstream v(line.substr(4));
            uint64_t kb = 0;
            v >> kb;
            total += kb * 1024;
        }
    }
    return total;
}

} // namespace

Snapshot take() {
    Snapshot s;
    auto status = kbFields("/proc/self/status");
    s.workingSet = status["VmRSS"];
    s.privateWorkingSet = status["RssAnon"];
    s.privateCommit = status["RssAnon"] + status["VmSwap"];
    auto rollup = kbFields("/proc/self/smaps_rollup");
    s.committedPrivate = rollup.count("Anonymous") ? rollup["Anonymous"] : status["RssAnon"];
    s.committedImage = imageResident();
    const uint64_t fileBacked = status["RssFile"] + status["RssShmem"];
    s.committedMapped = fileBacked > s.committedImage ? fileBacked - s.committedImage : 0;
#if defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 33))
    const struct mallinfo2 mi = mallinfo2();
    s.heapCommitted = mi.arena + mi.hblkhd;
    s.heapAllocated = mi.uordblks + mi.hblkhd;
#endif
    return s;
}

std::string describe(const Snapshot& s) {
    return std::format("commit {:.1f} MB, private ws {:.1f} MB, ws {:.1f} MB | private {:.1f} MB (heap {:.1f}/{:.1f} MB), "
                       "mapped {:.1f} MB, image {:.1f} MB",
                       mb(s.privateCommit), mb(s.privateWorkingSet), mb(s.workingSet), mb(s.committedPrivate),
                       mb(s.heapAllocated), mb(s.heapCommitted), mb(s.committedMapped), mb(s.committedImage));
}

std::string detailedReport() {
    const Snapshot s = take();
    std::string out = "memory: " + describe(s) + "\n";
    // The largest mappings by resident size (anonymous ones are the heaps, stacks and driver allocations).
    struct Region {
        std::string name;
        uint64_t rss = 0;
    };
    std::vector<Region> regions;
    std::ifstream in("/proc/self/smaps");
    std::string line, current;
    while (std::getline(in, line)) {
        if (!line.empty() && std::isxdigit(static_cast<unsigned char>(line[0])) && line.find('-') < 17) {
            const size_t slash = line.find_first_of("/[");
            current = slash == std::string::npos ? "[anonymous]" : line.substr(slash);
        } else if (line.starts_with("Rss:")) {
            std::istringstream v(line.substr(4));
            uint64_t kb = 0;
            v >> kb;
            if (kb) regions.push_back({current, kb * 1024});
        }
    }
    std::map<std::string, uint64_t> byName;
    for (const auto& r : regions) byName[r.name] += r.rss;
    std::vector<std::pair<uint64_t, std::string>> sorted;
    for (const auto& [name, rss] : byName) sorted.emplace_back(rss, name);
    std::sort(sorted.rbegin(), sorted.rend());
    out += "largest mappings (resident):\n";
    for (size_t i = 0; i < sorted.size() && i < 25; ++i) out += std::format("  {:8.1f} MB  {}\n", mb(sorted[i].first), sorted[i].second);
    if (std::FILE* f = std::fopen("/proc/self/status", "r")) {
        char buf[256];
        while (std::fgets(buf, sizeof buf, f))
            if (std::string_view(buf).starts_with("Threads:")) out += std::string("  ") + buf;
        std::fclose(f);
    }
    return out;
}

} // namespace st::mem
