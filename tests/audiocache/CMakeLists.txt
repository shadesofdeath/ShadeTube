# Song cache (player/AudioCache): store, checks, eviction, the playback buffer's completion hook against an in-process
# HTTP server, the engine and a real Player with the network simulated away (SHADETUBE_OFFLINE).
# Linux: once st_audio builds there.
if(WIN32 OR TARGET st_audio)
    add_executable(audiocache_test audiocache_test.cpp)
    target_link_libraries(audiocache_test PRIVATE st_player st_audio st_core "$<$<PLATFORM_ID:Windows>:ws2_32>")
endif()
