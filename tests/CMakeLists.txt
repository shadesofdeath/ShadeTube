# Developer test programs. Each module owns a sub-folder with its own CMakeLists.txt.
if(WIN32)
    set(_linux_only_tests localscan)   # Linux APIs throughout (mount points, exact-case paths): not built here
    file(GLOB _test_dirs LIST_DIRECTORIES true ${CMAKE_CURRENT_SOURCE_DIR}/*)
    foreach(_dir ${_test_dirs})
        get_filename_component(_name ${_dir} NAME)
        if(IS_DIRECTORY ${_dir} AND EXISTS ${_dir}/CMakeLists.txt AND NOT _name IN_LIST _linux_only_tests)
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
    altsource
    audio
    audiobooks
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
    crossfeed
    daylist
    desktop
    downloads
    edgelight
    history
    homecontrols
    jam
    jsengine
    key
    library
    links
    liveaudio
    localscan
    login
    lyrics
    matching
    musicbrainz
    network
    newreleases
    playback
    podcasts
    preview
    proxy
    queues
    queueundo
    radio
    recognize
    remote
    review
    rules
    scrobble
    services
    smartlists
    smartshuffle
    smtc
    sponsorblock
    spotifyexport
    stats
    streamquality
    tags
    taste
    tempo
    theme
    uiport
    userdata
    video
    visualizer
    worldmap
    ytmhistory
    ytmsync
    ytmusic
)
foreach(_dir ${_linux_tests})
    add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/${_dir})
endforeach()
