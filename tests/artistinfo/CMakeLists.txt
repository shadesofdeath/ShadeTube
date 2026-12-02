# Concerts, upcoming releases and "Şarkı hakkında": the Spotify (overview goods / pre-release, ArtistConcerts, concert
# offers), Genius (song search + song) and MusicBrainz (recording / work relationships) parsers, and the app models
# app/ArtistEvents and app/SongInfo (standalone), compiled straight into the test.
add_executable(artistinfo_test artistinfo_test.cpp
    ${CMAKE_SOURCE_DIR}/src/app/ArtistEvents.cpp
    ${CMAKE_SOURCE_DIR}/src/app/NewReleases.cpp
    ${CMAKE_SOURCE_DIR}/src/app/SongInfo.cpp)
target_link_libraries(artistinfo_test PRIVATE st_spotify st_musicbrainz st_lyrics st_catalog st_core)
target_compile_definitions(artistinfo_test PRIVATE ARTISTINFO_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
