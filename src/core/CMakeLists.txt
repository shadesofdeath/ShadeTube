# Platform split: Foo.cpp is shared, Foo_win.cpp / Foo_linux.cpp hold what differs (docs/DEVELOPMENT.md 3.83).
add_library(st_core STATIC
    Async.h
    Backoff.h
    CrashHandler.h
    Dispatcher.h
    FileName.cpp FileName.h
    Http.cpp Http.h HttpInternal.h
    Inflate.cpp Inflate.h
    I18n.cpp I18n.h
    Log.cpp Log.h
    MemoryStats.h
    Paths.h
    Proxy.cpp Proxy.h ProxyInternal.h
    ProxyProtocol.cpp ProxyProtocol.h
    Resources.h
    SafeFile.cpp SafeFile.h
    Settings.cpp Settings.h
    ThreadPool.cpp ThreadPool.h
    Utf.h
)
if(WIN32)
    target_sources(st_core PRIVATE
        CrashHandler_win.cpp
        Dispatcher_win.cpp
        Http_win.cpp
        MemoryStats_win.cpp
        Paths_win.cpp
        Proxy_win.cpp
        Resources_win.cpp
        Utf_win.cpp
    )
    # dbghelp: MiniDumpWriteDump (crash reports); ws2_32 / iphlpapi / winhttp: Http and the proxy bridge.
    target_link_libraries(st_core PUBLIC st_options YoutubeExplode::YoutubeExplode PRIVATE dbghelp psapi ws2_32 iphlpapi winhttp)
else()
    target_sources(st_core PRIVATE
        CrashHandler_linux.cpp
        Dispatcher_linux.cpp
        Http_linux.cpp
        MemoryStats_linux.cpp
        Paths_linux.cpp
        Proxy_linux.cpp
        Resources_linux.cpp
        Utf_linux.cpp
    )
    # GLib: the UI thread's main loop (Dispatcher), XDG paths, Unicode casing / normalization, GSettings (the GNOME
    # proxy); libcurl: Http and the proxies.
    target_link_libraries(st_core PUBLIC st_options YoutubeExplode::YoutubeExplode PkgConfig::ST_GLIB CURL::libcurl)
endif()
