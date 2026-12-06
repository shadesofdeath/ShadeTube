# Taste model ("Öğrenen öneriler", app/TasteModel) on synthetic histories: feedback rules, embeddings, profile, ranking,
# online learning, JSON and an offline replay. Pure: compiled directly, nothing to link but the options.
add_executable(taste_test taste_test.cpp ${CMAKE_SOURCE_DIR}/src/app/TasteModel.cpp)
target_link_libraries(taste_test PRIVATE st_options)
if(NOT WIN32)
    target_link_libraries(taste_test PRIVATE PkgConfig::ST_GLIB)   # tests/TestEnv.h
endif()
