add_executable(downloads_test downloads_test.cpp)
target_link_libraries(downloads_test PRIVATE st_audio st_core)
if(WIN32)
    target_link_libraries(downloads_test PRIVATE mfplat mfreadwrite mfuuid ole32)
else()
    target_link_libraries(downloads_test PRIVATE PkgConfig::ST_FFMPEG)   # reads the result back
endif()
