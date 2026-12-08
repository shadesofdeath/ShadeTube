# Spotify's data export as the library (app/SpotifyExport) and the clean-up of the old Spotify sign-ins
# (app/LegacySpotify): standalone, compiled straight into the test with the ZIP reader of app/HistoryImport.
add_executable(spotifyexport_test spotifyexport_test.cpp ${CMAKE_SOURCE_DIR}/src/app/SpotifyExport.cpp
                                  ${CMAKE_SOURCE_DIR}/src/app/LegacySpotify.cpp ${CMAKE_SOURCE_DIR}/src/app/HistoryImport.cpp
                                  ${CMAKE_SOURCE_DIR}/src/app/ListenStats.cpp ${CMAKE_SOURCE_DIR}/src/app/Updater.cpp)
target_link_libraries(spotifyexport_test PRIVATE st_catalog st_core)
target_compile_definitions(spotifyexport_test PRIVATE ST_SPOTIFYEXPORT_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
