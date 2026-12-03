# Smart shuffle / "Geliştir" planning (compiles app/SmartMix.cpp directly), Spotify's smart shuffle answers
# (spotify/Enhance.cpp, offline) and the Player's recommendation handling. Linux: once st_audio builds there.
if(WIN32 OR TARGET st_audio)
    add_executable(smartshuffle_test smartshuffle_test.cpp ${CMAKE_SOURCE_DIR}/src/app/SmartMix.cpp)
    target_link_libraries(smartshuffle_test PRIVATE st_player st_spotify st_catalog st_core
                          "$<$<PLATFORM_ID:Windows>:mfplat;mfreadwrite;mfuuid;ole32>")
endif()
