# YouTube Music sync (app/YtmSync, issue #21): the plan, the ledger, the answers and the engine against a local fake
# music.youtube.com. Offline.
add_executable(ytmsync_test ytmsync_test.cpp ${CMAKE_SOURCE_DIR}/src/app/YtmSync.cpp ${CMAKE_SOURCE_DIR}/src/app/YtmHistory.cpp)
if(WIN32)
    target_link_libraries(ytmsync_test PRIVATE st_core bcrypt crypt32 ws2_32)
else()
    # SHA-1 from GLib, the session store through core/Secret.
    target_link_libraries(ytmsync_test PRIVATE st_core PkgConfig::ST_GLIB)
endif()
