# Linux only: the local library's exact-case paths and fstab mount points that aren't mounted (compiles
# app/LocalLibrary.cpp and app/DroppedFiles.cpp directly, like tests/localfiles on Windows).
# The offline scan needs an fstab of its own, in a mount namespace so the system's is untouched, e.g.:
#   printf 'UUID=0 /st-offline ext4 nofail 0 2\n' > /tmp/fstab
#   sudo unshare -m sh -c 'mount --bind /tmp/fstab /etc/fstab &&
#       setpriv --reuid=$SUDO_UID --regid=$SUDO_GID --init-groups ./localscan_test --offline /st-offline/Music'
add_executable(localscan_test localscan_test.cpp ${CMAKE_SOURCE_DIR}/src/app/LocalLibrary.cpp
    ${CMAKE_SOURCE_DIR}/src/app/DroppedFiles.cpp ${CMAKE_SOURCE_DIR}/src/app/Genres.cpp)
target_link_libraries(localscan_test PRIVATE st_catalog st_audio st_core PkgConfig::ST_FFMPEG PkgConfig::ST_GLIB)
