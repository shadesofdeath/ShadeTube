# Several queues: player/Queues (the set, its session.json part) and the Player's switching on generated WAVs.
add_executable(queues_test queues_test.cpp)
target_link_libraries(queues_test PRIVATE st_player st_catalog st_core mfplat mfreadwrite mfuuid ole32)
