# Radio builder: musicbrainz/LbRadio (LB Radio answers from saved fixtures; `live` = real calls) and app/StationMix
# (stations.json, the batch mix), compiled directly with app/SmartMix.
add_executable(stations_test stations_test.cpp ${CMAKE_SOURCE_DIR}/src/app/StationMix.cpp ${CMAKE_SOURCE_DIR}/src/app/SmartMix.cpp)
target_link_libraries(stations_test PRIVATE st_musicbrainz st_catalog st_core)
target_compile_definitions(stations_test PRIVATE ST_STATIONS_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
