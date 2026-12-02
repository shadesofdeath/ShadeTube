# İçerik filtreleri (app/ContentFilter: the AI-artist list, matching, corrections, the policy the pickers ask; app/Genres:
# genre keys, tag values, counts, the artist-genre store), with the kara liste (app/Blacklist) and the smart shuffle
# planner (app/SmartMix) they work with: all standalone, compiled straight into the test. `live`: one real list fetch.
add_executable(contentfilter_test contentfilter_test.cpp
    ${CMAKE_SOURCE_DIR}/src/app/ContentFilter.cpp
    ${CMAKE_SOURCE_DIR}/src/app/Genres.cpp
    ${CMAKE_SOURCE_DIR}/src/app/Blacklist.cpp
    ${CMAKE_SOURCE_DIR}/src/app/SmartMix.cpp)
target_link_libraries(contentfilter_test PRIVATE st_catalog st_core)
