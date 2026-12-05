# Sesli kitaplar (app/Audiobooks, standalone): archive.org / LibriVox answers saved from the real services (fixtures/,
# readers anonymized), the language order and filter, books and their sections as podcast episodes, resume across a
# restart, downloads played from disk, and the client against a local fake librivox.org + archive.org. Offline.
add_executable(audiobooks_test audiobooks_test.cpp ${CMAKE_SOURCE_DIR}/src/app/Audiobooks.cpp ${CMAKE_SOURCE_DIR}/src/app/Podcasts.cpp)
target_compile_definitions(audiobooks_test PRIVATE ST_AUDIOBOOK_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
if(WIN32)
    target_link_libraries(audiobooks_test PRIVATE st_catalog st_core ws2_32)
else()
    target_link_libraries(audiobooks_test PRIVATE st_catalog st_core)
endif()
