#include "core/Android.h"

#include "core/Log.h"

#include <pthread.h>

#include <atomic>
#include <cstdarg>
#include <mutex>

namespace st::android {

namespace {

JavaVM* g_vm = nullptr;
std::mutex g_mutex;
jobject g_activity = nullptr;   // global reference
std::atomic<float> g_density{1.f};

pthread_key_t g_detachKey;

// A native thread attached here is detached when it ends (a thread must not exit attached).
void detachThread(void*) {
    if (g_vm) g_vm->DetachCurrentThread();
}

bool checkException(JNIEnv* e, const char* name) {
    if (!e->ExceptionCheck()) return false;
    e->ExceptionDescribe();
    e->ExceptionClear();
    ST_LOG_ERROR("android", "Java exception in {}", name);
    return true;
}

jmethodID method(JNIEnv* e, jobject obj, const char* name, const char* sig) {
    jclass cls = e->GetObjectClass(obj);
    jmethodID id = e->GetMethodID(cls, name, sig);
    e->DeleteLocalRef(cls);
    if (!id) {
        e->ExceptionClear();
        ST_LOG_ERROR("android", "no activity method {}{}", name, sig);
    }
    return id;
}

} // namespace

void init(JavaVM* vm) {
    g_vm = vm;
    pthread_key_create(&g_detachKey, detachThread);
}

void setActivity(JNIEnv* e, jobject activity) {
    std::lock_guard lock(g_mutex);
    if (g_activity) e->DeleteGlobalRef(g_activity);
    g_activity = activity ? e->NewGlobalRef(activity) : nullptr;
}

JavaVM* vm() { return g_vm; }

JNIEnv* env() {
    if (!g_vm) return nullptr;
    JNIEnv* e = nullptr;
    if (g_vm->GetEnv(reinterpret_cast<void**>(&e), JNI_VERSION_1_6) == JNI_OK) return e;
    if (g_vm->AttachCurrentThread(&e, nullptr) != JNI_OK) return nullptr;
    pthread_setspecific(g_detachKey, e);
    return e;
}

jobject activity() {
    std::lock_guard lock(g_mutex);
    return g_activity;
}

void callVoid(const char* name, const char* sig, ...) {
    JNIEnv* e = env();
    jobject a = activity();
    if (!e || !a) return;
    jmethodID id = method(e, a, name, sig);
    if (!id) return;
    va_list args;
    va_start(args, sig);
    e->CallVoidMethodV(a, id, args);
    va_end(args);
    checkException(e, name);
}

bool callBool(const char* name, const char* sig, ...) {
    JNIEnv* e = env();
    jobject a = activity();
    if (!e || !a) return false;
    jmethodID id = method(e, a, name, sig);
    if (!id) return false;
    va_list args;
    va_start(args, sig);
    const jboolean r = e->CallBooleanMethodV(a, id, args);
    va_end(args);
    return !checkException(e, name) && r;
}

std::string callString(const char* name, const char* sig, ...) {
    JNIEnv* e = env();
    jobject a = activity();
    if (!e || !a) return {};
    jmethodID id = method(e, a, name, sig);
    if (!id) return {};
    va_list args;
    va_start(args, sig);
    auto s = static_cast<jstring>(e->CallObjectMethodV(a, id, args));
    va_end(args);
    if (checkException(e, name) || !s) return {};
    std::string out = toUtf8(e, s);
    e->DeleteLocalRef(s);
    return out;
}

// Java's modified UTF-8 is not UTF-8 (surrogate pairs, NUL): through the UTF-16 chars instead.
std::string toUtf8(JNIEnv* e, jstring s) {
    if (!s) return {};
    const jsize n = e->GetStringLength(s);
    const jchar* chars = e->GetStringChars(s, nullptr);
    std::string out;
    out.reserve(static_cast<size_t>(n));
    for (jsize i = 0; i < n; ++i) {
        uint32_t c = chars[i];
        if (c >= 0xD800 && c <= 0xDBFF && i + 1 < n && chars[i + 1] >= 0xDC00 && chars[i + 1] <= 0xDFFF)
            c = 0x10000 + ((c - 0xD800) << 10) + (chars[++i] - 0xDC00);
        if (c < 0x80) {
            out += static_cast<char>(c);
        } else if (c < 0x800) {
            out += static_cast<char>(0xC0 | (c >> 6));
            out += static_cast<char>(0x80 | (c & 0x3F));
        } else if (c < 0x10000) {
            out += static_cast<char>(0xE0 | (c >> 12));
            out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (c & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (c >> 18));
            out += static_cast<char>(0x80 | ((c >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (c & 0x3F));
        }
    }
    e->ReleaseStringChars(s, chars);
    return out;
}

jstring newString(JNIEnv* e, std::string_view utf8) {
    std::u16string u;
    u.reserve(utf8.size());
    for (size_t i = 0; i < utf8.size();) {
        const auto b = static_cast<unsigned char>(utf8[i]);
        uint32_t c = 0xFFFD;
        size_t len = 1;
        if (b < 0x80) c = b;
        else if ((b >> 5) == 6 && i + 1 < utf8.size()) c = ((b & 0x1F) << 6) | (utf8[i + 1] & 0x3F), len = 2;
        else if ((b >> 4) == 14 && i + 2 < utf8.size())
            c = ((b & 0x0F) << 12) | ((utf8[i + 1] & 0x3F) << 6) | (utf8[i + 2] & 0x3F), len = 3;
        else if ((b >> 3) == 30 && i + 3 < utf8.size())
            c = ((b & 0x07) << 18) | ((utf8[i + 1] & 0x3F) << 12) | ((utf8[i + 2] & 0x3F) << 6) | (utf8[i + 3] & 0x3F),
            len = 4;
        i += len;
        if (c >= 0x10000) {
            c -= 0x10000;
            u += static_cast<char16_t>(0xD800 + (c >> 10));
            u += static_cast<char16_t>(0xDC00 + (c & 0x3FF));
        } else {
            u += static_cast<char16_t>(c);
        }
    }
    return e->NewString(reinterpret_cast<const jchar*>(u.data()), static_cast<jsize>(u.size()));
}

float density() { return g_density.load(); }
void setDensity(float d) { g_density = d > 0 ? d : 1.f; }

} // namespace st::android
