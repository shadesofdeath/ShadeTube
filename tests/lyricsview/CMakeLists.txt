# How the lyrics views draw and move their lines (app/LyricsRender, gfx/TextShape): the motion model, shapes on the real
# graphics device (rows, refusals, the idle release) and their pixels against DirectWrite's; the word-by-word fill. LyricsRender is compiled
# straight in; it needs gfx / ui only.
add_executable(lyricsview_test lyricsview_test.cpp ${CMAKE_SOURCE_DIR}/src/app/LyricsRender.cpp)
target_include_directories(lyricsview_test PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(lyricsview_test PRIVATE st_ui st_lyrics st_core)
# The word-by-word fill is checked on a fixture song of the lyrics tests.
target_compile_definitions(lyricsview_test PRIVATE LYRICSVIEW_FIXTURE="${CMAKE_SOURCE_DIR}/tests/lyrics/fixtures/words/duet.ttml")
