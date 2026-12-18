// Linux: assets compiled into the executable by st_embed_assets() (cmake/Assets.cmake), registered before main().
#include "core/Resources.h"

#include "core/Utf.h"

#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace st::res {

namespace {

struct Table {
    const detail::Embedded* entries;
    size_t count;
};

// Function-local statics: registration runs from other files' static initializers, in any order.
std::vector<Table>& tables() {
    static std::vector<Table> t;
    return t;
}
std::mutex& tablesMutex() {
    static std::mutex m;
    return m;
}

const std::unordered_map<std::string, std::string_view>& index() {
    static const std::unordered_map<std::string, std::string_view> map = [] {
        std::unordered_map<std::string, std::string_view> m;
        std::lock_guard lock(tablesMutex());
        for (const Table& t : tables())
            for (size_t i = 0; i < t.count; ++i)
                m.emplace(t.entries[i].name, std::string_view(t.entries[i].begin,
                                                              static_cast<size_t>(t.entries[i].end - t.entries[i].begin)));
        return m;
    }();
    return map;
}

} // namespace

bool detail::registerEmbedded(const Embedded* table, size_t count) {
    std::lock_guard lock(tablesMutex());
    tables().push_back({table, count});
    return true;
}

std::string_view load(std::wstring_view name) {
    std::string key = toUtf8(name);
    for (char& c : key)
        if (c == '\\') c = '/';
    const auto& m = index();
    const auto it = m.find(key);
    return it == m.end() ? std::string_view{} : it->second;
}

bool exists(std::wstring_view name) { return !load(name).empty(); }

} // namespace st::res
