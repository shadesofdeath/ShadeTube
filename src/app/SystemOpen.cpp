// Windows side of app/SystemOpen.h (the ShellExecuteW calls the pages made themselves before).
#include "app/SystemOpen.h"

#include "core/Utf.h"

#include <windows.h>
#include <shellapi.h>

namespace st::app::sysopen {

void url(std::wstring_view uri) {
    const std::wstring u(uri);
    ShellExecuteW(nullptr, L"open", u.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void url(std::string_view uri) { url(std::wstring_view(toWide(uri))); }

void path(std::wstring_view file) {
    const std::wstring p(file);
    ShellExecuteW(nullptr, L"open", p.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void folder(std::wstring_view dir) {
    const std::wstring arg = L"\"" + std::wstring(dir) + L"\"";
    ShellExecuteW(nullptr, L"open", L"explorer.exe", arg.c_str(), nullptr, SW_SHOWNORMAL);
}

void reveal(std::wstring_view file) {
    const std::wstring arg = L"/select,\"" + std::wstring(file) + L"\"";
    ShellExecuteW(nullptr, L"open", L"explorer.exe", arg.c_str(), nullptr, SW_SHOWNORMAL);
}

} // namespace st::app::sysopen
