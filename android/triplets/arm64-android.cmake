# arm64-v8a, Android 10 (API 29) and newer; static libraries, linked into libshadetube.so.
set(VCPKG_TARGET_ARCHITECTURE arm64)
set(VCPKG_CRT_LINKAGE dynamic)
set(VCPKG_LIBRARY_LINKAGE static)
set(VCPKG_CMAKE_SYSTEM_NAME Android)
set(VCPKG_CMAKE_SYSTEM_VERSION 29)
set(VCPKG_MAKE_BUILD_TRIPLET "--host=aarch64-linux-android")
set(VCPKG_CMAKE_CONFIGURE_OPTIONS -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-29)
# curl: no CA bundle of its own (cross builds detect none); OpenSSL's default paths instead, which honour SSL_CERT_FILE
# (the bundle app/main_android.cpp writes from Android's certificate store).
if(PORT STREQUAL "curl")
    list(APPEND VCPKG_CMAKE_CONFIGURE_OPTIONS -DCURL_CA_FALLBACK=ON -DCURL_CA_BUNDLE=none -DCURL_CA_PATH=none)
endif()
