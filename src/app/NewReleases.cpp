#include "app/NewReleases.h"

#ifndef _WIN32
#include "app/WinCompat_linux.h"   // localtime_s
#endif

#include <chrono>
#include <ctime>

namespace st::app::releases {

namespace {

int64_t civilDays(int y, unsigned m, unsigned d) {
    using namespace std::chrono;
    const year_month_day ymd{year(y), month(m), day(d)};
    if (!ymd.ok()) return -1;
    return sys_days(ymd).time_since_epoch().count();
}

} // namespace

int64_t dayNumber(std::string_view date) {
    auto num = [&](size_t pos, size_t len) -> int {
        if (date.size() < pos + len) return -1;
        int n = 0;
        for (size_t i = pos; i < pos + len; ++i) {
            if (date[i] < '0' || date[i] > '9') return -1;
            n = n * 10 + (date[i] - '0');
        }
        return n;
    };
    const int y = num(0, 4);
    if (y < 1900) return -1;
    if (date.size() == 4) return civilDays(y, 1, 1);
    if (date.size() < 7 || date[4] != '-') return -1;
    const int m = num(5, 2);
    if (m < 1) return -1;
    if (date.size() == 7) return civilDays(y, static_cast<unsigned>(m), 1);
    if (date.size() < 10 || date[7] != '-') return -1;
    const int d = num(8, 2);
    if (d < 1) return -1;
    return civilDays(y, static_cast<unsigned>(m), static_cast<unsigned>(d));
}

int64_t localToday() {
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
    localtime_s(&tm, &t);
    return civilDays(tm.tm_year + 1900, static_cast<unsigned>(tm.tm_mon + 1), static_cast<unsigned>(tm.tm_mday));
}

} // namespace st::app::releases
