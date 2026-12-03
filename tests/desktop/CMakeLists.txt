# Desktop integration test (Linux): tray (StatusNotifierItem + dbusmenu), notifications, URI / file opening and XDG
# autostart against mock desktop services on the session bus. Windows has its own (tests/winshell, tests/smtc).
if(WIN32)
    return()
endif()
pkg_check_modules(ST_DESKTOP_DEPS REQUIRED IMPORTED_TARGET gtk4 librsvg-2.0 gio-unix-2.0)   # gio-unix: the portal mock's fd list
add_executable(desktop_test desktop_test_linux.cpp
    ${CMAKE_SOURCE_DIR}/src/app/Tray_linux.cpp
    ${CMAKE_SOURCE_DIR}/src/app/StatusNotifier_linux.cpp
    ${CMAKE_SOURCE_DIR}/src/app/SystemOpen_linux.cpp
    ${CMAKE_SOURCE_DIR}/src/app/Autostart_linux.cpp)
target_link_libraries(desktop_test PRIVATE st_core PkgConfig::ST_DESKTOP_DEPS)
st_embed_assets(desktop_test FILES logo/app-icon.svg)
