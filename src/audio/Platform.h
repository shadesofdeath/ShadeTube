#pragma once
// Platform primitives of st_audio (also used by st_video and st_recognize): the HRESULT status codes the decoders and
// the outputs speak, events a thread can wait on, a millisecond tick, sleeping and thread names.
//
// Windows: thin inline wrappers over the Win32 calls this code has always used (an event is a HANDLE, so it can still
// go to WinHTTP / WASAPI as one). Linux: HRESULT is an int32_t with the Windows values (only the codes st_audio uses);
// an event is an eventfd (auto- or manual-reset), so it can be waited on together with sockets (libcurl's multi
// interface and poll() take its eventFd()).
#include <cstddef>
#include <cstdint>

#ifdef _WIN32
#include <windows.h>
#include <mferror.h>
#else
#include <cstring>

typedef int32_t HRESULT;
#ifndef SUCCEEDED
#define SUCCEEDED(hr) (static_cast<HRESULT>(hr) >= 0)
#define FAILED(hr) (static_cast<HRESULT>(hr) < 0)
#endif
#ifndef S_OK
#define S_OK static_cast<HRESULT>(0)
#define S_FALSE static_cast<HRESULT>(1)
#endif
#ifndef E_FAIL
#define E_FAIL static_cast<HRESULT>(0x80004005u)
#define E_ABORT static_cast<HRESULT>(0x80004004u)
#define E_POINTER static_cast<HRESULT>(0x80004003u)
#define E_NOINTERFACE static_cast<HRESULT>(0x80004002u)
#define E_NOTIMPL static_cast<HRESULT>(0x80004001u)
#define E_UNEXPECTED static_cast<HRESULT>(0x8000FFFFu)
#define E_OUTOFMEMORY static_cast<HRESULT>(0x8007000Eu)
#define E_INVALIDARG static_cast<HRESULT>(0x80070057u)
#define E_ACCESSDENIED static_cast<HRESULT>(0x80070005u)
#define E_PENDING static_cast<HRESULT>(0x8000000Au)
#endif
#define E_NOTFOUND static_cast<HRESULT>(0x80070490u)   // HRESULT_FROM_WIN32(ERROR_NOT_FOUND)
// Media Foundation's codes, kept for the decoders' status (same meaning as on Windows).
#define MF_E_NET_READ static_cast<HRESULT>(0xC00D4280u)
#define MF_E_NOT_INITIALIZED static_cast<HRESULT>(0xC00D36B6u)
#define MF_E_INVALIDMEDIATYPE static_cast<HRESULT>(0xC00D36B4u)
#define MF_E_INVALIDSTREAMNUMBER static_cast<HRESULT>(0xC00D36B3u)
#define MF_E_UNSUPPORTED_FORMAT static_cast<HRESULT>(0xC00D5212u)
#define MF_E_TOPO_CODEC_NOT_FOUND static_cast<HRESULT>(0xC00D5214u)
#define MF_E_END_OF_STREAM static_cast<HRESULT>(0xC00D3E84u)
#define MF_E_TRANSFORM_NEED_MORE_INPUT static_cast<HRESULT>(0xC00D6D72u)
// WASAPI's, for the outputs (audio/MiniaudioOutput reports a lost / busy device the way WasapiOutput does).
#define AUDCLNT_E_DEVICE_INVALIDATED static_cast<HRESULT>(0x88890004u)
#define AUDCLNT_E_DEVICE_IN_USE static_cast<HRESULT>(0x8889000Au)
#define AUDCLNT_E_UNSUPPORTED_FORMAT static_cast<HRESULT>(0x88890008u)
#define AUDCLNT_E_SERVICE_NOT_RUNNING static_cast<HRESULT>(0x88890010u)
#endif

namespace st::audio::plat {

constexpr uint32_t kInfinite = 0xFFFFFFFFu;

#ifdef _WIN32

inline void* createEvent(bool manualReset, bool initialState = false) {
    return CreateEventW(nullptr, manualReset ? TRUE : FALSE, initialState ? TRUE : FALSE, nullptr);
}
inline void closeEvent(void* e) {
    if (e) CloseHandle(static_cast<HANDLE>(e));
}
inline void setEvent(void* e) { SetEvent(static_cast<HANDLE>(e)); }
inline void resetEvent(void* e) { ResetEvent(static_cast<HANDLE>(e)); }
// The index of the first signalled event (an auto-reset one is reset by it), or -1 on timeout / failure.
inline int waitAny(void* const* events, int count, uint32_t timeoutMs) {
    const DWORD r = WaitForMultipleObjects(static_cast<DWORD>(count), reinterpret_cast<const HANDLE*>(events), FALSE, timeoutMs);
    return r < WAIT_OBJECT_0 + static_cast<DWORD>(count) ? static_cast<int>(r - WAIT_OBJECT_0) : -1;
}
inline uint64_t tickMs() { return GetTickCount64(); }
inline void sleepMs(uint32_t ms) { Sleep(ms); }
inline void setThreadName(const char* name) {
    wchar_t w[64] = {};
    for (int i = 0; i < 63 && name[i]; ++i) w[i] = static_cast<wchar_t>(name[i]);
    SetThreadDescription(GetCurrentThread(), w);
}
inline void lowerThreadPriority() { SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL); }

#else

void* createEvent(bool manualReset, bool initialState = false);
void closeEvent(void* e);
void setEvent(void* e);
void resetEvent(void* e);
int waitAny(void* const* events, int count, uint32_t timeoutMs);
uint64_t tickMs();   // CLOCK_MONOTONIC
void sleepMs(uint32_t ms);
void setThreadName(const char* name);   // at most 15 characters are kept
void lowerThreadPriority();
// The event's file descriptor: readable while it is set (poll() / curl_waitfd).
int eventFd(void* e);
// After poll() said the fd of an auto-reset event is readable: resets it; false when another waiter took it first.
bool consumeEvent(void* e);

#endif

inline int wait(void* e, uint32_t timeoutMs) { return waitAny(&e, 1, timeoutMs); }
inline bool isSet(void* e) { return e && wait(e, 0) == 0; }   // careful: resets an auto-reset event it reports

#ifndef _WIN32
// Copies `n` bytes from a memory-mapped file; false (no crash) when the mapping can no longer be read (the file was
// truncated, a network share went away): SIGBUS is caught for the duration of the copy.
bool guardedCopy(void* dst, const void* src, size_t n);
#endif

} // namespace st::audio::plat
