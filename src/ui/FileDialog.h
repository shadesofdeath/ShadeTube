#pragma once
// The desktop's file dialogs (save, open, pick a folder), modal over a window like Windows' IFileDialog: the call
// returns when the user has chosen or cancelled.
//
// Linux only (FileDialog_gtk.cpp): GtkFileDialog (GTK 4.10+), which is the desktop's own dialog through the
// FileChooser portal (GNOME's, KDE's, also inside a Flatpak), waited for in a nested main loop. The Windows pages
// keep their IFileDialog code. UI thread; never throws.
#ifndef _WIN32
#include <filesystem>
#include <string>
#include <vector>

namespace st::ui {

class Window;

namespace filedialog {

struct Filter {
    std::wstring name;                   // "PNG görseli"
    std::vector<std::wstring> patterns;  // {L"*.png"}
};

struct Options {
    std::wstring title;
    std::wstring acceptLabel;            // "" = the dialog's own ("Kaydet" / "Aç")
    std::wstring fileName;               // save: the suggested name
    std::filesystem::path folder;        // the folder it starts in ("" = the dialog's choice)
    std::vector<Filter> filters;         // the first is selected
    std::wstring defaultExtension;       // save: added when the chosen name has none ("lrc")
};

// The chosen file, "" when cancelled (or the dialog could not be shown).
std::filesystem::path save(Window* owner, const Options& options);
// The chosen file(s), empty when cancelled.
std::vector<std::filesystem::path> open(Window* owner, const Options& options, bool multiple = false);
// The chosen folder, "" when cancelled.
std::filesystem::path folder(Window* owner, const Options& options);

} // namespace filedialog
} // namespace st::ui
#endif
