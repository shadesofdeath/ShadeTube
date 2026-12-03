add_executable(scrobble_test scrobble_test.cpp ${CMAKE_SOURCE_DIR}/src/app/Scrobbler.cpp ${CMAKE_SOURCE_DIR}/src/app/DiscordRpc.cpp)
if(WIN32)
    target_link_libraries(scrobble_test PRIVATE st_catalog st_core bcrypt crypt32)
else()
    # MD5 from GLib, the store through core/Secret, Discord's IPC over a unix socket.
    target_link_libraries(scrobble_test PRIVATE st_catalog st_core PkgConfig::ST_GLIB)
endif()
