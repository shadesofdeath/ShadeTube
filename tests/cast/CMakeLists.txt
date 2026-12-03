# Cast to device (app/Cast*: all standalone; audio/MediaFeed): XML / SSDP / mDNS / UPnP description / SOAP / DIDL-Lite /
# CASTV2 framing (pure), the media server and the media feeds on 127.0.0.1, and the UPnP renderer driven against an
# in-process mock renderer, and the real Player with a fake cast output (AutoMix off, queue switches, the device lost).
# `cast_test castv2 <ip:port>` drives the CASTV2 renderer against an external mock. Offline.
# Linux: once st_audio builds there (the player part plays through the real Player).
if(NOT WIN32 AND NOT TARGET st_audio)
    return()
endif()
add_executable(cast_test cast_test.cpp
    ${CMAKE_SOURCE_DIR}/src/app/CastProtocol.cpp
    ${CMAKE_SOURCE_DIR}/src/app/CastNet.cpp
    ${CMAKE_SOURCE_DIR}/src/app/CastMedia.cpp
    ${CMAKE_SOURCE_DIR}/src/app/CastDiscovery.cpp
    ${CMAKE_SOURCE_DIR}/src/app/CastRenderer.cpp)
if(WIN32)
    target_link_libraries(cast_test PRIVATE st_player st_catalog st_audio st_core ws2_32 iphlpapi bcrypt secur32 crypt32 winhttp mfplat mfreadwrite
        mfuuid ole32)
else()
    # The sockets are POSIX (app/SocketCompat_linux.h), CASTV2's TLS is OpenSSL (app/NetStream_linux).
    find_package(OpenSSL 3 REQUIRED COMPONENTS SSL Crypto)
    target_sources(cast_test PRIVATE ${CMAKE_SOURCE_DIR}/src/app/NetStream_linux.cpp)
    target_link_libraries(cast_test PRIVATE st_player st_catalog st_audio st_core OpenSSL::SSL OpenSSL::Crypto)
endif()
