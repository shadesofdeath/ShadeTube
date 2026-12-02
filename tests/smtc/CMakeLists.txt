# SMTC module test. The ShadeTube exe cannot be linked, so app/Smtc.cpp is compiled in directly.
# Linux: smtc_test_linux.cpp checks app/Smtc_linux.cpp (the MPRIS player) on the session bus.
if(WIN32)
    add_executable(smtc_test smtc_test.cpp ${CMAKE_SOURCE_DIR}/src/app/Smtc.cpp)
    target_link_libraries(smtc_test PRIVATE st_catalog st_core windowsapp)
else()
    pkg_check_modules(ST_SMTC_GIO REQUIRED IMPORTED_TARGET gio-2.0)
    add_executable(smtc_test smtc_test_linux.cpp ${CMAKE_SOURCE_DIR}/src/app/Smtc_linux.cpp)
    target_link_libraries(smtc_test PRIVATE st_catalog st_core PkgConfig::ST_SMTC_GIO)
endif()
