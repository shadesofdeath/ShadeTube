// "Oturum açınca başlat" on Linux (Autostart.h's API): an XDG autostart entry,
// $XDG_CONFIG_HOME/autostart/io.github.shadesofdeath.ShadeTube.desktop with Exec="<exe>" --autostart. The desktop's own
// switch for it (GNOME Tweaks › Startup Applications, KDE's Autostart) sets Hidden=true / X-GNOME-Autostart-enabled=false
// in that file: disabledByWindows() reads it, and turning the option on in Ayarlar writes the entry fresh (enabled).
//
// In a Flatpak the entry belongs to the host: the Background portal writes (autostart = true) or removes it for us
// (org.freedesktop.portal.Background.RequestBackground); its state can't be read back, so the last request is kept in
// <data>/autostart-portal and only a change is sent.
//
// macOS: the same with a launchd agent instead of the desktop entry: ~/Library/LaunchAgents/
// io.github.shadesofdeath.ShadeTube.plist with ProgramArguments ["<exe>", "--autostart"] and RunAtLoad, loaded at the
// next login. Its switch is System Settings › General › Login Items › Allow in the Background, which leaves the file as
// it is: disabledByWindows() asks Service Management for it (Autostart_mac.mm), and only the user can turn it back on
// there.
//
// Sandbox: a profile under SHADETUBE_DATA_DIR never touches the real entry unless SHADETUBE_AUTOSTART_DIR names a test
// folder for it. The exe: an AppImage's own file ($APPIMAGE), else /proc/self/exe (Commands' autostartExe()).
#include "app/Autostart.h"

#include "core/Log.h"
#include "core/Paths.h"
#include "core/Utf.h"

#if !(defined(__APPLE__) && defined(ST_NATIVE_MAC))
#include <gio/gio.h>
#endif

#include <cstdlib>
#include <cwctype>
#include <fstream>
#include <iterator>
#include <sstream>
#include <utility>

namespace st::app::autostart {

#ifdef __APPLE__
bool loginItemDisabled(const std::filesystem::path& plist);   // Autostart_mac.mm: Login Items turned the agent off
#endif

namespace {

constexpr const char* kTag = "autostart";
#ifdef __APPLE__
constexpr const char* kFileName = "io.github.shadesofdeath.ShadeTube.plist";
#else
constexpr const char* kFileName = "io.github.shadesofdeath.ShadeTube.desktop";
#endif

std::string env(const char* name) {
    const char* v = std::getenv(name);
    return v ? std::string(v) : std::string();
}

bool flatpak() {
    std::error_code ec;
    return std::filesystem::exists("/.flatpak-info", ec);
}

std::filesystem::path autostartDir() {
    if (const std::string t = env("SHADETUBE_AUTOSTART_DIR"); !t.empty()) return t;
#ifdef __APPLE__
    return std::filesystem::path(env("HOME")) / "Library" / "LaunchAgents";
#endif
    if (const std::string x = env("XDG_CONFIG_HOME"); !x.empty() && x.front() == '/') return std::filesystem::path(x) / "autostart";
    return std::filesystem::path(env("HOME")) / ".config" / "autostart";
}

std::filesystem::path entryFile() { return autostartDir() / kFileName; }

// Exec= of a desktop entry: the reserved characters of the spec escaped inside double quotes.
std::string quoteExec(const std::string& s) {
    std::string out = "\"";
    for (char c : s) {
        if (c == '"' || c == '`' || c == '$' || c == '\\') out += '\\';
        out += c;
    }
    return out + "\"";
}

struct Entry {
    std::string exec;
    bool hidden = false;   // Hidden=true or X-GNOME-Autostart-enabled=false
};

#ifdef __APPLE__
// A plist string: the XML entities written by xmlText() undone.
std::string xmlUnescape(std::string s) {
    for (const auto& [from, to] : {std::pair<std::string, std::string>{"&lt;", "<"}, {"&gt;", ">"}, {"&quot;", "\""},
                                   {"&apos;", "'"}, {"&amp;", "&"}})
        for (size_t at = 0; (at = s.find(from, at)) != std::string::npos; at += to.size()) s.replace(at, from.size(), to);
    return s;
}

std::string xmlText(const std::string& s) {
    std::string out;
    for (char c : s) {
        if (c == '&') out += "&amp;";
        else if (c == '<') out += "&lt;";
        else if (c == '>') out += "&gt;";
        else out += c;
    }
    return out;
}

// The launchd agent: its ProgramArguments as an Exec-style command; hidden when Login Items turned it off.
std::optional<Entry> readEntry() {
    std::ifstream in(entryFile());
    if (!in) return std::nullopt;
    const std::string xml((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const size_t key = xml.find("<key>ProgramArguments</key>");
    const size_t end = key == std::string::npos ? key : xml.find("</array>", key);
    if (end == std::string::npos) return Entry{};
    Entry e;
    for (size_t at = xml.find("<string>", key); at != std::string::npos && at < end; at = xml.find("<string>", at)) {
        at += 8;
        const size_t close = xml.find("</string>", at);
        if (close == std::string::npos) break;
        const std::string arg = xmlUnescape(xml.substr(at, close - at));
        e.exec += e.exec.empty() ? quoteExec(arg) : " " + arg;
        at = close;
    }
    e.hidden = loginItemDisabled(entryFile());
    return e;
}
#else
std::optional<Entry> readEntry() {
    std::ifstream in(entryFile());
    if (!in) return std::nullopt;
    Entry e;
    std::string line;
    bool inMain = false;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty() && line.front() == '[') {
            inMain = line == "[Desktop Entry]";
            continue;
        }
        if (!inMain) continue;
        const auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = line.substr(0, eq), value = line.substr(eq + 1);
        while (!key.empty() && key.back() == ' ') key.pop_back();
        while (!value.empty() && value.front() == ' ') value.erase(0, 1);
        if (key == "Exec") e.exec = value;
        else if (key == "Hidden" && value == "true") e.hidden = true;
        else if (key == "X-GNOME-Autostart-enabled" && value == "false") e.hidden = true;
    }
    return e;
}
#endif

// Exec= back to the command (the quoting above undone).
std::string unquoteExec(const std::string& exec) {
    std::string out;
    bool quoted = false;
    for (size_t i = 0; i < exec.size(); ++i) {
        const char c = exec[i];
        if (c == '"') {
            quoted = !quoted;
            out += c;
        } else if (c == '\\' && quoted && i + 1 < exec.size()) {
            out += exec[++i];
        } else {
            out += c;
        }
    }
    return out;
}

std::filesystem::path portalMarker() { return paths::appData() / "autostart-portal"; }

void requestBackground(bool enable, const std::filesystem::path& exe) {
#if defined(__APPLE__) && defined(ST_NATIVE_MAC)
    (void)enable;
    (void)exe;
#else
    GDBusConnection* bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr);
    if (!bus) return;
    GVariantBuilder opts;
    g_variant_builder_init(&opts, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&opts, "{sv}", "reason", g_variant_new_string("ShadeTube starts when you sign in"));
    g_variant_builder_add(&opts, "{sv}", "autostart", g_variant_new_boolean(enable));
    const std::string cmd = exe.string();
    const char* argv[] = {cmd.c_str(), "--autostart", nullptr};
    g_variant_builder_add(&opts, "{sv}", "commandline", g_variant_new_strv(argv, -1));
    g_variant_builder_add(&opts, "{sv}", "dbus-activatable", g_variant_new_boolean(FALSE));
    g_dbus_connection_call(bus, "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
                           "org.freedesktop.portal.Background", "RequestBackground", g_variant_new("(sa{sv})", "", &opts),
                           G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE, -1, nullptr,
                           [](GObject* src, GAsyncResult* res, gpointer) {
                               GError* err = nullptr;
                               GVariant* r = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
                               if (r) g_variant_unref(r);
                               if (err) {
                                   ST_LOG_WARN(kTag, "Background portal: {}", err->message);
                                   g_error_free(err);
                               }
                           },
                           nullptr);
    g_object_unref(bus);
    ST_LOG_INFO(kTag, "Background portal: autostart {}", enable ? "on" : "off");
#endif
}

} // namespace

bool allowed() {
    if (!env("SHADETUBE_AUTOSTART_DIR").empty()) return true;
    return env("SHADETUBE_DATA_DIR").empty();
}

std::wstring runKey() { return entryFile().wstring(); }
std::wstring approvedKey() { return {}; }

std::wstring commandFor(const std::filesystem::path& exe) { return L"\"" + exe.wstring() + L"\" " + kFlag; }

std::optional<Parsed> parseCommand(std::wstring_view cmd) {
    while (!cmd.empty() && std::iswspace(cmd.front())) cmd.remove_prefix(1);
    if (cmd.empty()) return std::nullopt;
    Parsed p;
    std::wstring_view rest;
    if (cmd.front() == L'"') {
        const size_t close = cmd.find(L'"', 1);
        p.exe = std::wstring(cmd.substr(1, close == std::wstring_view::npos ? std::wstring_view::npos : close - 1));
        rest = close == std::wstring_view::npos ? std::wstring_view{} : cmd.substr(close + 1);
    } else {
        const size_t space = cmd.find(L' ');
        p.exe = std::wstring(cmd.substr(0, space));
        rest = space == std::wstring_view::npos ? std::wstring_view{} : cmd.substr(space);
    }
    const std::wstring_view flag = kFlag;
    size_t i = 0;
    while (i < rest.size()) {
        while (i < rest.size() && std::iswspace(rest[i])) ++i;
        const size_t start = i;
        while (i < rest.size() && !std::iswspace(rest[i])) ++i;
        if (i - start == flag.size()) {
            bool same = true;
            for (size_t k = 0; k < flag.size() && same; ++k) same = std::towlower(rest[start + k]) == std::towlower(flag[k]);
            if (same) p.autostartFlag = true;
        }
    }
    return p;
}

std::optional<std::wstring> read() {
    if (!allowed() || flatpak()) return std::nullopt;
    const auto e = readEntry();
    if (!e || e->exec.empty()) return std::nullopt;
    return toWide(unquoteExec(e->exec));
}

bool write(const std::filesystem::path& exe) {
    if (!allowed() || exe.empty()) return false;
    if (flatpak()) {
        requestBackground(true, exe);
        std::ofstream(portalMarker(), std::ios::trunc) << "1";
        return true;
    }
    std::error_code ec;
    std::filesystem::create_directories(autostartDir(), ec);
    std::ostringstream o;
#ifdef __APPLE__
    o << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
      << "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
      << "<plist version=\"1.0\">\n<dict>\n"
      << "    <key>Label</key><string>io.github.shadesofdeath.ShadeTube</string>\n"
      << "    <key>ProgramArguments</key>\n    <array>\n"
      << "        <string>" << xmlText(exe.string()) << "</string>\n"
      << "        <string>" << toUtf8(kFlag) << "</string>\n"
      << "    </array>\n"
      << "    <key>RunAtLoad</key><true/>\n"
      << "    <key>ProcessType</key><string>Interactive</string>\n"
      << "</dict>\n</plist>\n";
#else
    o << "[Desktop Entry]\n"
      << "Type=Application\n"
      << "Name=ShadeTube\n"
      << "Comment=Music player\n"
      << "Exec=" << quoteExec(exe.string()) << " " << toUtf8(kFlag) << "\n"
      << "Icon=io.github.shadesofdeath.ShadeTube\n"
      << "Terminal=false\n"
      << "X-GNOME-Autostart-enabled=true\n";
#endif
    const std::filesystem::path file = entryFile(), tmp = file.string() + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        out << o.str();
        if (!out) {
            ST_LOG_WARN(kTag, "autostart entry not written ({})", tmp.string());
            return false;
        }
    }
    std::filesystem::rename(tmp, file, ec);
    if (ec) {
        ST_LOG_WARN(kTag, "autostart entry not written: {}", ec.message());
        std::filesystem::remove(tmp, ec);
        return false;
    }
    ST_LOG_INFO(kTag, "autostart entry set for {}", exe.string());
    return true;
}

bool remove() {
    if (!allowed()) return false;
    std::error_code ec;
    if (flatpak()) {
        requestBackground(false, paths::executable());
        std::ofstream(portalMarker(), std::ios::trunc) << "0";
        return true;
    }
    const bool had = std::filesystem::remove(entryFile(), ec);
    if (had) ST_LOG_INFO(kTag, "autostart entry removed");
    return !ec;
}

bool disabledByWindows() {
    if (!allowed() || flatpak()) return false;
    const auto e = readEntry();
    return e && e->hidden;
}

void clearWindowsDisabled() {
    if (!allowed() || !disabledByWindows()) return;
    // The entry is written fresh (enabled) by sync(); drop the disabled one so sync() sees no match.
    std::error_code ec;
    std::filesystem::remove(entryFile(), ec);
    ST_LOG_INFO(kTag, "the desktop's startup switch cleared (turned on in Ayarlar)");
}

bool sync(bool enabled, const std::filesystem::path& exe) {
    if (!allowed()) return false;
    if (flatpak()) {
        std::string last;
        std::ifstream(portalMarker()) >> last;
        if (last == (enabled ? "1" : "0")) return enabled;
        return enabled ? write(exe) : (remove(), false);
    }
    const auto cur = read();
    if (!enabled) {
        if (cur) remove();
        return false;
    }
    if (cur && *cur == commandFor(exe)) return true;   // a Hidden= entry stays: the desktop's choice (disabledByWindows)
    return write(exe);
}

} // namespace st::app::autostart
