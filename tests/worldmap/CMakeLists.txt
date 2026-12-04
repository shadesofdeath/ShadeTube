# The statistics' world map (app/WorldMap + app/ListenStats, standalone, compiled straight into the test; the
# MusicBrainz area parsers and YouTube Music's charts parser from their modules). Offline: captured answers in
# fixtures/. The map and the names are embedded as in the app: Linux through st_embed_assets (cmake/Assets.cmake),
# Windows through an .rc.
add_executable(worldmap_test worldmap_test.cpp ${CMAKE_SOURCE_DIR}/src/app/WorldMap.cpp ${CMAKE_SOURCE_DIR}/src/app/ListenStats.cpp)
target_link_libraries(worldmap_test PRIVATE st_musicbrainz st_ytmusic st_catalog st_core)
target_compile_definitions(worldmap_test PRIVATE WORLDMAP_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
if(WIN32)
    set(_assets ${CMAKE_SOURCE_DIR}/assets)
    file(GENERATE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/worldmap_test.rc CONTENT
         "\"maps/world.bin\" RCDATA \"${_assets}/maps/world.bin\"\n\"maps/countries.tsv\" RCDATA \"${_assets}/maps/countries.tsv\"\n")
    target_sources(worldmap_test PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/worldmap_test.rc)
    set_source_files_properties(${CMAKE_CURRENT_BINARY_DIR}/worldmap_test.rc PROPERTIES
                                OBJECT_DEPENDS "${_assets}/maps/world.bin;${_assets}/maps/countries.tsv")
else()
    st_embed_assets(worldmap_test FILES maps/world.bin maps/countries.tsv)
endif()
