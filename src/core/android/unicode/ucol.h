#pragma once
// Android (CMakeLists.txt puts this folder before the NDK's): the NDK's ICU collation API, loaded at run time.
// libicu.so has ucol_* from Android 13 (API 33); the app runs from Android 10, so the calls go through dlsym and,
// where they are missing, fail like an ICU without the locale: LibrarySort then uses its folded-text keys.
#include_next <unicode/ucol.h>

#include <dlfcn.h>

namespace st_icu {
template <class F>
F fn(const char* name) {
    static void* lib = dlopen("libicu.so", RTLD_NOW);
    return lib ? reinterpret_cast<F>(dlsym(lib, name)) : nullptr;
}
} // namespace st_icu

inline UCollator* st_ucol_open(const char* loc, UErrorCode* status) {
    static const auto f = st_icu::fn<UCollator* (*)(const char*, UErrorCode*)>("ucol_open");
    if (!f) {
        *status = U_UNSUPPORTED_ERROR;
        return nullptr;
    }
    return f(loc, status);
}
inline void st_ucol_close(UCollator* c) {
    static const auto f = st_icu::fn<void (*)(UCollator*)>("ucol_close");
    if (f) f(c);
}
inline void st_ucol_setStrength(UCollator* c, UCollationStrength s) {
    static const auto f = st_icu::fn<void (*)(UCollator*, UCollationStrength)>("ucol_setStrength");
    if (f) f(c, s);
}
inline void st_ucol_setAttribute(UCollator* c, UColAttribute a, UColAttributeValue v, UErrorCode* status) {
    static const auto f = st_icu::fn<void (*)(UCollator*, UColAttribute, UColAttributeValue, UErrorCode*)>("ucol_setAttribute");
    if (f) f(c, a, v, status);
    else *status = U_UNSUPPORTED_ERROR;
}
inline int32_t st_ucol_getSortKey(const UCollator* c, const UChar* s, int32_t n, uint8_t* out, int32_t cap) {
    static const auto f = st_icu::fn<int32_t (*)(const UCollator*, const UChar*, int32_t, uint8_t*, int32_t)>("ucol_getSortKey");
    return f ? f(c, s, n, out, cap) : 0;
}

#define ucol_open st_ucol_open
#define ucol_close st_ucol_close
#define ucol_setStrength st_ucol_setStrength
#define ucol_setAttribute st_ucol_setAttribute
#define ucol_getSortKey st_ucol_getSortKey
