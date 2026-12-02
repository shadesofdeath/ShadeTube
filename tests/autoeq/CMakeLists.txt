# Kulaklık düzeltmesi (app/AutoEq, standalone): the AutoEq index parser and search, the profile URLs, the per-device
# store (autoeq.json) and, in `live` mode, the real index and one profile from GitHub.
add_executable(autoeq_test autoeq_test.cpp ${CMAKE_SOURCE_DIR}/src/app/AutoEq.cpp)
target_link_libraries(autoeq_test PRIVATE st_audio st_core)
