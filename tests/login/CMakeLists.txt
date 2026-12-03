# Login window tests against a fake local page (they never sign in anywhere):
#   Windows: app/LoginWindow.cpp (WebView2); needs the WebView2 Runtime and a desktop session.
#   Linux: app/LoginWindow_linux.cpp (WebKitGTK); needs a display.
if(WIN32)
    add_executable(login_test login_test_win.cpp ${CMAKE_SOURCE_DIR}/src/app/LoginWindow.cpp)
    target_link_libraries(login_test PRIVATE st_core webview2 ole32 ws2_32)
    if(MSVC)
        # The WebView2 static loader is built with the release static CRT (as for the app).
        target_link_options(login_test PRIVATE $<$<CONFIG:Debug>:/NODEFAULTLIB:libcmt>)
    endif()
    return()
endif()
pkg_check_modules(ST_LOGIN_WEB REQUIRED IMPORTED_TARGET gtk4 webkitgtk-6.0)
add_executable(login_test login_test_linux.cpp ${CMAKE_SOURCE_DIR}/src/app/LoginWindow_linux.cpp)
target_link_libraries(login_test PRIVATE st_core PkgConfig::ST_LOGIN_WEB)
