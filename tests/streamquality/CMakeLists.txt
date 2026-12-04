# The player bar's quality badge (app/StreamQuality, standalone): labels, the shortfall rule, the tooltip; the lists'
# MAX store (app/MaxTracks). One embedded
# asset (the German translation): Linux through st_embed_assets (cmake/Assets.cmake), Windows through an .rc.
add_executable(streamquality_test streamquality_test.cpp ${CMAKE_SOURCE_DIR}/src/app/StreamQuality.cpp
               ${CMAKE_SOURCE_DIR}/src/app/MaxTracks.cpp)
target_link_libraries(streamquality_test PRIVATE st_core)
if(WIN32)
    file(GENERATE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/streamquality_test.rc CONTENT
         "\"i18n/de.json\" RCDATA \"${CMAKE_SOURCE_DIR}/assets/i18n/de.json\"\n")
    target_sources(streamquality_test PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/streamquality_test.rc)
    set_source_files_properties(${CMAKE_CURRENT_BINARY_DIR}/streamquality_test.rc PROPERTIES
                                OBJECT_DEPENDS ${CMAKE_SOURCE_DIR}/assets/i18n/de.json)   # rebuilt with the translation
else()
    st_embed_assets(streamquality_test FILES i18n/de.json)
endif()
