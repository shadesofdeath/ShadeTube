# Günün listesi (app/Daylist) on synthetic histories: the parts of the day, the picks, stability, the exclusions and the
# titles. Everything it needs is standalone and compiled in: the smart lists, the history, genres, and the kara liste /
# content filters / snooze the shown list leaves out. Four embedded translations (the titles): Linux through
# st_embed_assets (cmake/Assets.cmake), Windows through an .rc.
add_executable(daylist_test daylist_test.cpp
    ${CMAKE_SOURCE_DIR}/src/app/Daylist.cpp
    ${CMAKE_SOURCE_DIR}/src/app/SmartLists.cpp
    ${CMAKE_SOURCE_DIR}/src/app/ListenStats.cpp
    ${CMAKE_SOURCE_DIR}/src/app/Genres.cpp
    ${CMAKE_SOURCE_DIR}/src/app/ContentFilter.cpp
    ${CMAKE_SOURCE_DIR}/src/app/Blacklist.cpp
    ${CMAKE_SOURCE_DIR}/src/app/Snooze.cpp)
target_link_libraries(daylist_test PRIVATE st_catalog st_core)
set(_daylist_i18n en de ja ru)
if(WIN32)
    set(_rc "")
    set(_deps "")
    foreach(_lang ${_daylist_i18n})
        string(APPEND _rc "\"i18n/${_lang}.json\" RCDATA \"${CMAKE_SOURCE_DIR}/assets/i18n/${_lang}.json\"\n")
        list(APPEND _deps ${CMAKE_SOURCE_DIR}/assets/i18n/${_lang}.json)
    endforeach()
    file(GENERATE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/daylist_test.rc CONTENT "${_rc}")
    target_sources(daylist_test PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/daylist_test.rc)
    set_source_files_properties(${CMAKE_CURRENT_BINARY_DIR}/daylist_test.rc PROPERTIES OBJECT_DEPENDS "${_deps}")   # rebuilt with the translations
else()
    target_link_libraries(daylist_test PRIVATE PkgConfig::ST_GLIB)   # app/ListenStats: local time through GTimeZone
    st_embed_assets(daylist_test FILES i18n/en.json i18n/de.json i18n/ja.json i18n/ru.json)
endif()
