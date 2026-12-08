# Pasted links (app/Links, standalone: the standard library only), compiled straight into the test.
add_executable(links_test links_test.cpp ${CMAKE_SOURCE_DIR}/src/app/Links.cpp)
target_link_libraries(links_test PRIVATE st_core)
