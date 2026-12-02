# Key and energy analysis (audio/Key), key notation (audio/KeyNotation) and the flow order (app/SmartOrder, compiled
# straight in): synthetic chord progressions in all 24 keys, relative major / minor, drums / noise / tuning, no-key
# signals, energy, a generated WAV through tempo::analyzeFile, the order (determinism, unknowns, the curve), timing.
add_executable(key_test key_test.cpp ${CMAKE_SOURCE_DIR}/src/app/SmartOrder.cpp)
target_include_directories(key_test PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(key_test PRIVATE st_audio st_core)
if(WIN32)
    target_link_libraries(key_test PRIVATE mfplat mfreadwrite mfuuid ole32)
endif()
