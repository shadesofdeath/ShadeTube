# Network guard (core/Http getLimited's redirect hops, publicUrl, resolveUrl; app/Podcasts' feeds, enclosures and
# downloads) against a local HTTP server; `live` adds a public name and a public redirect into 127.0.0.1.
add_executable(network_test network_test.cpp ${CMAKE_SOURCE_DIR}/src/app/Podcasts.cpp)
target_link_libraries(network_test PRIVATE st_catalog st_core "$<$<PLATFORM_ID:Windows>:ws2_32>")
