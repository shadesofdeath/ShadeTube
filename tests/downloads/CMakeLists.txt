# audio/Downloader: a stream copied verbatim from a local source (no decoding: st_audio's own system libraries come
# with it).
add_executable(downloads_test downloads_test.cpp)
target_link_libraries(downloads_test PRIVATE st_audio st_core)
