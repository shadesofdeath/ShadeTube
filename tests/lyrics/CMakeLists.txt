# lyrics/ is standalone; the download lyrics frames come from st_audio (Media Foundation libs for its encoder), the
# live mode's Spotify lyrics from st_spotify.
# Linux: once st_audio builds there.
if(WIN32 OR TARGET st_audio)
    add_executable(lyrics_test lyrics_test.cpp)
    target_link_libraries(lyrics_test PRIVATE st_lyrics st_audio st_spotify st_core
                          "$<$<PLATFORM_ID:Windows>:mfplat;mfreadwrite;mfuuid;ole32>")
endif()

# The lyrics translation (lyrics/Translate): offline with a stub translator; "live" asks Google once.
add_executable(translate_test translate_test.cpp)
target_link_libraries(translate_test PRIVATE st_lyrics st_core)

# The lyrics synchronizer's draft, LRCLIB's publish challenge and request, Genius' lyrics search (recorded answers in
# fixtures/); "live" asks Genius and solves a real challenge (never publishes).
add_executable(lyrictools_test lyrictools_test.cpp)
target_link_libraries(lyrictools_test PRIVATE st_lyrics st_core)
target_compile_definitions(lyrictools_test PRIVATE LYRICTOOLS_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
# The lyrics romanization (lyrics/Romanize): Korean / kana / Cyrillic rules, a fixture Japanese reader, the cache.
add_executable(romanize_test romanize_test.cpp)
target_link_libraries(romanize_test PRIVATE st_lyrics st_core)
# Word-by-word lyrics (lyrics/WordSources): the TTML / KRC / YRC / enhanced-LRC parsers, core/Inflate, the matching, the
# sources' order and the chain through a fake transport (fixtures/words: made-up lyrics in the sources' formats);
# "live" asks every source for popular songs and prints the hit rates.
add_executable(wordlyrics_test wordlyrics_test.cpp)
target_link_libraries(wordlyrics_test PRIVATE st_lyrics st_core)
target_compile_definitions(wordlyrics_test PRIVATE WORDLYRICS_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
