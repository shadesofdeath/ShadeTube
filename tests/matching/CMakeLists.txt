# Matching (offline): YoutubeExplode's TrackMatcher tests (the vendored library's own MusicTests.cpp and test harness,
# whose yte-tests program the main build doesn't make) plus MatchService's fallback rules and SoundCloud's pick.
set(_yte_tests ${CMAKE_SOURCE_DIR}/external/YoutubeExplode/tests)
add_executable(matching_test matching_test.cpp ${_yte_tests}/TestMain.cpp ${_yte_tests}/MusicTests.cpp)
target_include_directories(matching_test PRIVATE ${_yte_tests})
target_link_libraries(matching_test PRIVATE st_youtube)
