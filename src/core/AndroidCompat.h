#pragma once
// Force-included into every C++ file on Android (CMakeLists.txt): glibc functions bionic lacks.
#ifdef __cplusplus
#include <malloc.h>
#include <cstring>

// Returns freed memory to the system (glibc's malloc_trim; bionic: M_PURGE, API 28+).
inline int malloc_trim(size_t) { return mallopt(M_PURGE, 0); }

// A memset the compiler may not drop (secrets wiped before free).
inline void explicit_bzero(void* p, size_t n) {
    std::memset(p, 0, n);
    __asm__ __volatile__("" : : "r"(p) : "memory");
}

// The NDK's libc++ (18) has no floating-point from_chars (libc++ 20 does): strtod / strtof, which bionic keeps in the C
// locale. ponytail: strtod also takes hex floats and "inf"/"nan" words from_chars wouldn't; fine for the app's inputs.
#include <cctype>
#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <string>
#if defined(_LIBCPP_VERSION) && _LIBCPP_VERSION < 200000
namespace std {
template <class T, T (*Parse)(const char*, char**)>
inline from_chars_result stAndroidFromChars(const char* first, const char* last, T& value) noexcept {
    if (first == last || std::isspace(static_cast<unsigned char>(*first)) || *first == '+') return {first, errc::invalid_argument};
    const std::string copy(first, last);
    char* end = nullptr;
    errno = 0;
    const T v = Parse(copy.c_str(), &end);
    if (end == copy.c_str()) return {first, errc::invalid_argument};
    const char* ptr = first + (end - copy.c_str());
    if (errno == ERANGE) return {ptr, errc::result_out_of_range};
    value = v;
    return {ptr, errc{}};
}
inline from_chars_result from_chars(const char* f, const char* l, double& v, chars_format = chars_format::general) noexcept {
    return stAndroidFromChars<double, std::strtod>(f, l, v);
}
inline from_chars_result from_chars(const char* f, const char* l, float& v, chars_format = chars_format::general) noexcept {
    return stAndroidFromChars<float, std::strtof>(f, l, v);
}
} // namespace std
#endif
#endif
