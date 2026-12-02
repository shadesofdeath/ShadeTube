# "Birlikte dinle" (listen together): the standalone core (MQTT codec + client, crypto, invite links, protocol / state,
# reconciliation, clock). `jam_test live [wss://broker...]` talks to the real public brokers.
add_executable(jam_test jam_test.cpp
    ${CMAKE_SOURCE_DIR}/src/app/JamCrypto.cpp
    ${CMAKE_SOURCE_DIR}/src/app/JamInvite.cpp
    ${CMAKE_SOURCE_DIR}/src/app/JamMqtt.cpp
    ${CMAKE_SOURCE_DIR}/src/app/JamProtocol.cpp
    ${CMAKE_SOURCE_DIR}/src/app/JamSync.cpp)
if(WIN32)
    target_link_libraries(jam_test PRIVATE st_core bcrypt winhttp)
else()
    # OpenSSL (crypto, TLS), libsecret (protect), the WebSocket client over core/Proxy.
    pkg_check_modules(ST_JAM_SECRET REQUIRED IMPORTED_TARGET libsecret-1)
    target_sources(jam_test PRIVATE
        ${CMAKE_SOURCE_DIR}/src/app/JamCrypto_linux.cpp
        ${CMAKE_SOURCE_DIR}/src/app/Protect_linux.cpp
        ${CMAKE_SOURCE_DIR}/src/app/NetStream_linux.cpp
        ${CMAKE_SOURCE_DIR}/src/app/WebSocketClient_linux.cpp)
    find_package(OpenSSL 3 REQUIRED COMPONENTS Crypto SSL)
    target_link_libraries(jam_test PRIVATE st_core OpenSSL::SSL OpenSSL::Crypto PkgConfig::ST_JAM_SECRET)
endif()
