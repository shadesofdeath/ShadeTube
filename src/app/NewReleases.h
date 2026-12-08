#pragma once
// Release dates as day numbers, for comparing them with today (app/ArtistEvents: what is still ahead).
//
// Standalone (tests/newreleases and tests/artistinfo compile it): the standard library only.
#include <cstdint>
#include <string_view>

namespace st::app::releases {

// Days since 1970-01-01 of a release date: "2026-10-03" -> that day, "2026-10" -> the 1st, "2026" -> Jan 1st.
// -1 for an empty or malformed date.
int64_t dayNumber(std::string_view date);
// Today in the user's local time zone, as a day number.
int64_t localToday();

} // namespace st::app::releases
