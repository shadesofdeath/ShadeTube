# The app-wide proxy (core/Proxy, core/ProxyProtocol): SOCKS5 / HTTP CONNECT wire formats byte for byte, and the
# in-process bridge against fake SOCKS5 / HTTP proxies and an origin server on 127.0.0.1 (WinHTTP, YoutubeExplode's
# transport and raw sockets through it; credentials, a dead proxy, bypass, live changes). Offline.
add_executable(proxy_test proxy_test.cpp)
target_link_libraries(proxy_test PRIVATE st_core "$<$<PLATFORM_ID:Windows>:ws2_32;winhttp>")
