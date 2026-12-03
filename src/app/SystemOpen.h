#pragma once
// Hands things to the desktop: a web page or another URI to the default browser / handler, a file to its default app,
// a folder to the file manager, a file shown selected in its folder.
//   Windows (SystemOpen.cpp): ShellExecuteW / explorer.exe, as the pages always did.
//   Linux (SystemOpen_linux.cpp): GtkUriLauncher / GtkFileLauncher (GTK 4.10+; through the OpenURI portal in a
//   Flatpak), g_app_info_launch_default_for_uri when there is no display yet.
// UI thread. Never throws; failures are logged.
#include <string>
#include <string_view>

namespace st::app::sysopen {

void url(std::wstring_view uri);          // https://..., mailto:, ms-settings:... (Windows) / settings URIs (Linux)
void url(std::string_view uri);
void path(std::wstring_view file);        // a file with its default app, or a folder in the file manager (a URL: as url())
void folder(std::wstring_view dir);       // a folder in the file manager
void reveal(std::wstring_view file);      // the file's folder with the file selected

} // namespace st::app::sysopen
