// WinShell's platform-neutral part on Linux (see WinShell.h): the `--command` names and the running exe. No taskbar
// toolbar, jump list or shell identity here: the desktop file and the GtkApplication id identify the app.
#include "app/WinShell.h"

#include <cstdlib>
#include <cwctype>
#include <system_error>

namespace st::app {

void initWinShell() {}

namespace winshell {

namespace {

struct Known {
    Command command;
    const wchar_t* name;
};
constexpr Known kCommands[] = {
    {Command::PlayPause, L"play-pause"}, {Command::Next, L"next"}, {Command::Previous, L"previous"}, {Command::Mini, L"mini"}};

bool iequals(std::wstring_view a, std::wstring_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (std::towlower(a[i]) != std::towlower(b[i])) return false;
    return true;
}

} // namespace

Command parseCommand(std::wstring_view name) {
    for (const auto& k : kCommands)
        if (iequals(name, k.name)) return k.command;
    return Command::None;
}

const wchar_t* commandName(Command c) {
    for (const auto& k : kCommands)
        if (k.command == c) return k.name;
    return L"";
}

bool registrationAllowed() { return false; }

// The file a user starts: an AppImage's own file ($APPIMAGE; /proc/self/exe is inside its temporary mount), else the
// running binary.
std::filesystem::path currentExe() {
    if (const char* appimage = std::getenv("APPIMAGE"); appimage && *appimage) return appimage;
    std::error_code ec;
    auto p = std::filesystem::read_symlink("/proc/self/exe", ec);
    return ec ? std::filesystem::path() : p;
}

} // namespace winshell
} // namespace st::app
