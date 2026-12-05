# Kenar ışığı, the window edge light (app/EdgeLight, offline): the edge as a path (points, tangents, seams, the bands),
# the pieces and repaint areas of a beam, its brightness along the tail, the colour cross-fade (gfx::Theme's accent,
# compiled in), when it runs, its fades and travel. Standalone: no device, no window.
add_executable(edgelight_test edgelight_test.cpp
    ${CMAKE_SOURCE_DIR}/src/app/EdgeLight.cpp
    ${CMAKE_SOURCE_DIR}/src/gfx/Theme.cpp
    ${CMAKE_SOURCE_DIR}/src/gfx/ThemeSpec.cpp
    ${CMAKE_SOURCE_DIR}/src/gfx/Types.cpp)
target_include_directories(edgelight_test PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(edgelight_test PRIVATE st_core)
