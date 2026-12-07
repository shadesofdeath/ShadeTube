# Platform split: Foo.cpp is shared, Foo_win.cpp / Foo_linux.cpp hold what differs (docs/DEVELOPMENT.md 3.83).
add_library(st_core STATIC
    Async.h
    Backoff.h
    CrashHandler.h
    Dispatcher.h
    Env.cpp Env.h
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
    Secret.h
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
        Secret_win.cpp
        Utf_win.cpp
    )
    # dbghelp: MiniDumpWriteDump (crash reports); ws2_32 / iphlpapi / winhttp: Http and the proxy bridge; crypt32: DPAPI.
    target_link_libraries(st_core PUBLIC st_options YoutubeExplode::YoutubeExplode
                          PRIVATE dbghelp psapi ws2_32 iphlpapi winhttp crypt32)
else()
    target_sources(st_core PRIVATE
        CrashHandler_linux.cpp
        Dispatcher_linux.cpp
        Http_linux.cpp
        MemoryStats_linux.cpp
        Paths_linux.cpp
        Proxy_linux.cpp
        Resources_linux.cpp
        Secret_linux.cpp
        Utf_linux.cpp
    )
    # GLib: the UI thread's main loop (Dispatcher), XDG paths, Unicode casing / normalization, GSettings (the GNOME
    # proxy); libcurl: Http and the proxies; libsecret + OpenSSL: secrets at rest (Secret).
    target_link_libraries(st_core PUBLIC st_options YoutubeExplode::YoutubeExplode PkgConfig::ST_GLIB CURL::libcurl
                          PRIVATE OpenSSL::Crypto)
    if(ST_ANDROID)
        target_sources(st_core PRIVATE Android.cpp Android.h)   # the JNI bridge to the activity
        target_link_libraries(st_core PUBLIC log android)   # logcat; the NDK's ANativeWindow / AAsset APIs
    else()
        target_link_libraries(st_core PRIVATE PkgConfig::ST_SECRET)
    endif()
endif()
