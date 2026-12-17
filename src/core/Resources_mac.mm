// macOS bundle & dev-tree resource loader (zero-copy views kept alive for the process lifetime).
#include "core/Resources.h"

#include "core/Paths.h"
#include "core/Utf.h"

#import <Foundation/Foundation.h>

#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace st::res {

namespace fs = std::filesystem;

namespace {

struct Table {
    const detail::Embedded* entries;
    size_t count;
};

std::vector<Table>& tables() {
    static std::vector<Table> t;
    return t;
}

std::mutex& mutex() {
    static std::mutex m;
    return m;
}

// Keep heap-allocated std::string instances in unique_ptrs so string_views remain valid across rehashes.
std::unordered_map<std::string, std::unique_ptr<std::string>>& cache() {
    static std::unordered_map<std::string, std::unique_ptr<std::string>> c;
    return c;
}

std::string normalizeKey(std::wstring_view name) {
    std::string key = toUtf8(name);
    for (char& c : key)
        if (c == '\\') c = '/';
    while (!key.empty() && key.front() == '/') key.erase(key.begin());
    return key;
}

std::optional<fs::path> findAssetFile(const std::string& key) {
    @autoreleasepool {
        NSBundle* bundle = [NSBundle mainBundle];
        if (bundle.resourcePath) {
            fs::path p = fs::path(bundle.resourcePath.UTF8String) / "assets" / key;
            std::error_code ec;
            if (fs::is_regular_file(p, ec)) return p;
        }
    }
    const fs::path exe = paths::executable();
    if (!exe.empty()) {
        for (const fs::path& rel : {fs::path("../Resources/assets") / key, fs::path("assets") / key}) {
            std::error_code ec;
            fs::path p = exe.parent_path() / rel;
            if (fs::is_regular_file(p, ec)) return p;
        }
    }
    return std::nullopt;
}

} // namespace

bool detail::registerEmbedded(const Embedded* table, size_t count) {
    std::lock_guard lock(mutex());
    tables().push_back({table, count});
    return true;
}

std::string_view load(std::wstring_view name) {
    const std::string key = normalizeKey(name);
    if (key.empty()) return {};

    std::lock_guard lock(mutex());

    if (const auto it = cache().find(key); it != cache().end()) {
        return it->second ? std::string_view(*it->second) : std::string_view{};
    }

    for (const Table& t : tables()) {
        for (size_t i = 0; i < t.count; ++i) {
            if (key == t.entries[i].name) {
                return std::string_view(t.entries[i].begin,
                                        static_cast<size_t>(t.entries[i].end - t.entries[i].begin));
            }
        }
    }

    if (const auto path = findAssetFile(key)) {
        std::ifstream in(*path, std::ios::binary | std::ios::ate);
        if (in) {
            const auto sz = in.tellg();
            if (sz > 0) {
                auto data = std::make_unique<std::string>(static_cast<size_t>(sz), '\0');
                in.seekg(0);
                if (in.read(data->data(), sz)) {
                    const std::string_view view(*data);
                    cache().emplace(key, std::move(data));
                    return view;
                }
            } else if (sz == 0) {
                auto data = std::make_unique<std::string>();
                const std::string_view view(*data);
                cache().emplace(key, std::move(data));
                return view;
            }
        }
    }

    cache().emplace(key, nullptr);
    return {};
}

bool exists(std::wstring_view name) { return !load(name).empty(); }

} // namespace st::res
