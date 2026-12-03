# Developer test programs. Each module owns a sub-folder with its own CMakeLists.txt.
if(WIN32)
    file(GLOB _test_dirs LIST_DIRECTORIES true ${CMAKE_CURRENT_SOURCE_DIR}/*)
    foreach(_dir ${_test_dirs})
        if(IS_DIRECTORY ${_dir} AND EXISTS ${_dir}/CMakeLists.txt)
            add_subdirectory(${_dir})
        endif()
    endforeach()
    return()
endif()

# Linux: only the folders whose programs build there (their modules are ON in the top-level CMakeLists.txt and their
# sources are ported). Add yours when it builds and passes on Linux, one line each, in alphabetical order.
# tests/TestEnv.h (console, temp folder, environment, the UI queue) and tests/TestSocket.h (Winsock names over BSD
# sockets) help a test program build on both.
set(_linux_tests
    accounts
    altsource
    audio
    audiocache
    audiodsp
    autoeq
    automix
    browse
    cast
    codecs
    collections
    contentfilter
    coreport
    credits
    desktop
    downloads
    jam
    key
    library
    links
    liveaudio
    login
    lyrics
    matching
    musicbrainz
    newreleases
    playback
    preview
    proxy
    queues
    queueundo
    recognize
    remote
    review
    rules
    scrobble
    smartlists
    smtc
    tags
    tempo
    uiport
    video
    visualizer
    ytmusic
)
foreach(_dir ${_linux_tests})
    add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/${_dir})
endforeach()
