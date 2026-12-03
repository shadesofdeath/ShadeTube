add_executable(video_test video_test.cpp ${CMAKE_SOURCE_DIR}/src/app/OfficialVideoCache.cpp)
if(WIN32)
    target_link_libraries(video_test PRIVATE st_video st_youtube st_audio st_gfx mfplat mfreadwrite mfuuid ole32)
else()   # the test clips are made with libavcodec / libavformat
    target_link_libraries(video_test PRIVATE st_video st_youtube st_audio PkgConfig::ST_FFMPEG)
endif()
target_include_directories(video_test PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(video_test PRIVATE ST_VIDEO_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
