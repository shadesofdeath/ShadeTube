# YouTube Music history (app/YtmHistory): the pasted-session parser, the hashes, the answers and the service against a
# local fake music.youtube.com. Offline.
add_executable(ytmhistory_test ytmhistory_test.cpp ${CMAKE_SOURCE_DIR}/src/app/YtmHistory.cpp)
if(WIN32)
    target_link_libraries(ytmhistory_test PRIVATE st_core bcrypt crypt32 ws2_32)
else()
    # SHA-1 from GLib, the store through core/Secret.
    target_link_libraries(ytmhistory_test PRIVATE st_core PkgConfig::ST_GLIB)
endif()
