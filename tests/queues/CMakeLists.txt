# Several queues: player/Queues (the set, its session.json part) and the Player's switching on generated WAVs.
# Linux: once st_audio builds there.
if(WIN32 OR TARGET st_audio)
    add_executable(queues_test queues_test.cpp)
    target_link_libraries(queues_test PRIVATE st_player st_catalog st_core
                          "$<$<PLATFORM_ID:Windows>:mfplat;mfreadwrite;mfuuid;ole32>")
endif()
