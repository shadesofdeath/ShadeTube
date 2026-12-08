// newreleases_test: offline checks of app/NewReleases, the release dates as day numbers that app/ArtistEvents compares
// with today (full, month-only and year-only dates, malformed ones) and today's day number.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "../TestEnv.h"

#include "app/NewReleases.h"

#include <cstdio>

using namespace st;
using namespace st::app;

static int g_failures = 0;
#define CHECK(cond)                                                                                                \
    do {                                                                                                           \
        if (!(cond)) {                                                                                             \
            std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);                                          \
            ++g_failures;                                                                                          \
        }                                                                                                          \
    } while (0)

static void testDays() {
    std::printf("day numbers:\n");
    using releases::dayNumber;
    CHECK(dayNumber("1970-01-01") == 0);
    CHECK(dayNumber("1970-01-02") == 1);
    CHECK(dayNumber("2026-10-06") == 20732);
    CHECK(dayNumber("2026-10") == dayNumber("2026-10-01"));
    CHECK(dayNumber("2026") == dayNumber("2026-01-01"));
    CHECK(dayNumber("2028-02-29") == dayNumber("2028-03-01") - 1);   // a leap day
    CHECK(dayNumber("") == -1);
    CHECK(dayNumber("2026-13-01") == -1);
    CHECK(dayNumber("2026-02-30") == -1);
    CHECK(dayNumber("20x6-10-06") == -1);
    CHECK(dayNumber("2026/10/06") == -1);
    CHECK(releases::localToday() > dayNumber("2026-01-01"));
}

int main() {
    st::testenv::utf8Console();
    testDays();
    if (g_failures == 0) std::printf("\nAll new releases checks passed.\n");
    else std::printf("\n%d check(s) FAILED.\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}
