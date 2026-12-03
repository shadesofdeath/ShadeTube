# The platform layer of core (Dispatcher, Utf, Resources, Paths, SafeFile, I18n's locale data), offline, on Windows and
# Linux alike. One embedded asset: Linux through st_embed_assets (cmake/Assets.cmake), Windows through an .rc.
add_executable(coreport_test coreport_test.cpp)
target_link_libraries(coreport_test PRIVATE st_core "$<$<PLATFORM_ID:Windows>:ws2_32>")   # the local HTTP server
if(WIN32)
    file(GENERATE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/coreport_test.rc CONTENT
         "\"tokens/tokens.dark.json\" RCDATA \"${CMAKE_SOURCE_DIR}/assets/tokens/tokens.dark.json\"\n")
    target_sources(coreport_test PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/coreport_test.rc)
else()
    st_embed_assets(coreport_test FILES tokens/tokens.dark.json)
endif()
