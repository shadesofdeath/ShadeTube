add_library(st_spotify STATIC
    Totp.cpp Totp.h
    Auth.cpp Auth.h
    HashRegistry.cpp HashRegistry.h
    PlaylistTree.cpp PlaylistTree.h
    SpotifyApi.cpp SpotifyApi.h
    Social.cpp
    Concerts.cpp
    Enhance.cpp
    Session.cpp Session.h
    TokenRefresh.cpp TokenRefresh.h
    Accounts.cpp Accounts.h
)
# HMAC-SHA1 for TOTP: bcrypt on Windows, OpenSSL on Linux. The sp_dc cookies at rest go through core/Secret.
target_link_libraries(st_spotify PUBLIC st_catalog st_core)
if(WIN32)
    target_link_libraries(st_spotify PRIVATE bcrypt crypt32)
else()
    target_link_libraries(st_spotify PRIVATE OpenSSL::Crypto)
endif()
