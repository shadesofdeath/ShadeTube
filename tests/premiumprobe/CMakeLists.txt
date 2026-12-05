# Live probe (developer tool, not part of the offline suite): which InnerTube clients hand a signed-in YouTube Music
# session the Premium audio formats (itag 141 AAC 256, 774 Opus 256), and whether their URLs play past the first MB.
# Reads the session the app keeps (<profile>/ytmusic.dat); prints no cookie, token or stream URL.
add_executable(premiumprobe_test premiumprobe_test.cpp ${CMAKE_SOURCE_DIR}/src/app/YtmHistory.cpp ${CMAKE_SOURCE_DIR}/src/youtube/JsEngine.cpp)
target_link_libraries(premiumprobe_test PRIVATE quickjs_ng)
if(WIN32)
    target_link_libraries(premiumprobe_test PRIVATE st_core bcrypt crypt32 ws2_32)
else()
    target_link_libraries(premiumprobe_test PRIVATE st_core PkgConfig::ST_GLIB)
endif()
