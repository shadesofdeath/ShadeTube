#pragma once
// Android: the Java side of the app (android/app/src/main/java/.../MainActivity.java) as the native code sees it. The
// activity loads libshadetube.so, hands over itself and its folders (app/main_android.cpp) and forwards the surface,
// touches, keys and typed text; native code calls back into it for what only Java can do (the soft keyboard, the
// clipboard, opening links, the Spotify login's WebView, haptics). Every call into Java is made from the calling native
// thread (attached on first use); the activity's methods hop to Android's main thread themselves when they must.
#ifdef __ANDROID__
#include <jni.h>

#include <string>
#include <string_view>

namespace st::android {

void init(JavaVM* vm);                         // JNI_OnLoad
void setActivity(JNIEnv* env, jobject activity);   // a global reference to the (latest) activity
JavaVM* vm();
JNIEnv* env();                                 // the calling thread's, attached on first use (detached at its end)
jobject activity();                            // null before setActivity

// Calls a method of the activity; nothing when there is none. Exceptions are logged and cleared.
void callVoid(const char* name, const char* sig, ...);
bool callBool(const char* name, const char* sig, ...);
std::string callString(const char* name, const char* sig, ...);

std::string toUtf8(JNIEnv* env, jstring s);
jstring newString(JNIEnv* env, std::string_view utf8);   // a local reference

// DisplayMetrics.density: pixels per Android dp (160 dpi = 1). The UI's DIP is one dp.
float density();
void setDensity(float d);

} // namespace st::android
#endif
