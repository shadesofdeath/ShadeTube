# Login window test (Linux): app/LoginWindow_linux.cpp against a fake local page; needs a display.
# Windows' WebView2 login window has no automated test (it is checked by hand).
if(WIN32)
    return()
endif()
pkg_check_modules(ST_LOGIN_WEB REQUIRED IMPORTED_TARGET gtk4 webkitgtk-6.0)
add_executable(login_test login_test_linux.cpp ${CMAKE_SOURCE_DIR}/src/app/LoginWindow_linux.cpp)
target_link_libraries(login_test PRIVATE st_core PkgConfig::ST_LOGIN_WEB)
