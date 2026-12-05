// Live probe (developer tool): which InnerTube clients give a signed-in YouTube Music session the Premium audio
// formats, and whether those URLs play past the first MB without a PO token or a solved n-parameter.
//
//   SHADETUBE_DATA_DIR=<sandbox> premiumprobe_test [videoId...]      (default: one music video)
//
// Reads <profile>/ytmusic.dat (the session of Ayarlar › Bağlantılar › YouTube Music; DPAPI / the keyring key), asks
// youtubei/v1/player as each client with that session, lists the audio formats (itag, codec, kbps, plain URL or
// signatureCipher, n-parameter) and, for itag 141 / 774 / 251 / 140, requests two byte ranges (the first KB, and 1 KB
// at 3 MB: some clients' URLs serve only the first MB). Prints no cookie, token or stream URL.
#include "app/YtmHistory.h"

#include "core/Http.h"
#include "core/Paths.h"
#include "core/Secret.h"
#include "youtube/JsEngine.h"

#include "../TestEnv.h"

#include <YoutubeExplode/Music/MusicClient.hpp>
#include <YoutubeExplode/YoutubeClient.hpp>
#include "../../external/YoutubeExplode/example/NodeJsEngine.hpp"   // --node: the library example engine
#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

using namespace st;
using json = nlohmann::json;

namespace {

struct Client {
    const char* label;
    const char* name;      // clientName
    std::string version;   // clientVersion
    const char* id;        // X-YouTube-Client-Name
    const char* userAgent;
    const char* origin;    // the host asked and the SAPISIDHASH origin
    json extra;            // more client fields
};

constexpr const char* kDesktopUa =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36";
constexpr const char* kMobileUa =
    "Mozilla/5.0 (iPad; CPU OS 16_7_10 like Mac OS X) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/16.6 Mobile/15E148 Safari/604.1,gzip(gfe)";
constexpr const char* kTvUa = "Mozilla/5.0 (ChromiumStylePlatform) Cobalt/Version";
constexpr const char* kVisionUa =
    "Mozilla/5.0 (Macintosh; Intel Mac OS X 15_7_3) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/26.0 Safari/605.1.15";

// "<major>.<yyyymmdd>.<minor>" three days back, the way MusicClient::clientVersion() dates WEB_REMIX.
std::string dated(const char* major, const char* minor) {
    const std::string music = YoutubeExplode::Music::MusicClient::clientVersion();   // "1.yyyymmdd.01.00"
    const auto a = music.find('.'), b = music.find('.', a + 1);
    return std::string(major) + "." + music.substr(a + 1, b - a - 1) + "." + minor;
}

std::vector<Client> clients() {
    return {
        {"web_music", "WEB_REMIX", YoutubeExplode::Music::MusicClient::clientVersion(), "67", kDesktopUa,
         "https://music.youtube.com", json::object()},
        {"web", "WEB", dated("2", "00.00"), "1", kDesktopUa, "https://www.youtube.com", json::object()},
        {"mweb", "MWEB", dated("2", "01.00"), "2", kMobileUa, "https://m.youtube.com", json::object()},
        {"tv", "TVHTML5", dated("7", "13.00"), "7", kTvUa, "https://www.youtube.com", json::object()},
        {"tv_simply", "TVHTML5_SIMPLY", "1.0", "75", kTvUa, "https://www.youtube.com", json::object()},
        {"visionos", "VISIONOS", "1.02", "101", kVisionUa, "https://www.youtube.com",
         json{{"deviceMake", "Apple"}, {"deviceModel", "RealityDevice17,1"}, {"osName", "visionOS"}, {"osVersion", "26.5.23O471"}}},
    };
}

http::Headers authHeaders(const app::ytmh::Cookies& jar, const Client& c) {
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    http::Headers h;
    h.emplace_back("Cookie", app::ytmh::joinCookies(jar));
    h.emplace_back("Authorization", app::ytmh::sapisidHash(app::ytmh::sapisidOf(jar), c.origin, now));
    h.emplace_back("Origin", c.origin);
    h.emplace_back("X-Origin", c.origin);
    h.emplace_back("X-Goog-AuthUser", "0");
    h.emplace_back("User-Agent", c.userAgent);
    h.emplace_back("Content-Type", "application/json");
    h.emplace_back("X-YouTube-Client-Name", c.id);
    h.emplace_back("X-YouTube-Client-Version", c.version);
    return h;
}

std::optional<app::ytmh::Cookies> loadSession() {
    const auto file = paths::appData() / L"ytmusic.dat";
    std::ifstream f(file, std::ios::binary);
    if (!f) return std::nullopt;
    const std::string enc((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    const auto plain = secret::unprotect(enc);
    if (!plain) return std::nullopt;
    const json j = json::parse(*plain, nullptr, false);
    if (!j.is_object() || !j.contains("cookies")) return std::nullopt;
    auto jar = app::ytmh::parseCookies(j.value("cookies", std::string()));
    if (!app::ytmh::looksSignedIn(jar)) return std::nullopt;
    return jar;
}

int rangeStatus(const std::string& url, long long from, long long to, const char* ua) {
    http::HttpRequest r;
    r.method = "GET";
    r.url = url;
    r.headers = {{"Range", "bytes=" + std::to_string(from) + "-" + std::to_string(to)}, {"User-Agent", ua}};
    try {
        return http::send(std::move(r)).statusCode;
    } catch (const std::exception&) {
        return -1;
    }
}

void probe(const app::ytmh::Cookies& jar, const Client& c, const std::string& videoId) {
    json client = {{"clientName", c.name}, {"clientVersion", c.version}, {"hl", "en"}, {"gl", "DE"}};
    client.update(c.extra);
    const json body = {{"videoId", videoId}, {"contentCheckOk", true}, {"racyCheckOk", true}, {"context", {{"client", client}}}};
    http::HttpRequest r;
    r.method = "POST";
    r.url = std::string(c.origin) + "/youtubei/v1/player?prettyPrint=false";
    r.headers = authHeaders(jar, c);
    r.body = body.dump();
    http::HttpResponse res;
    try {
        res = http::send(std::move(r));
    } catch (const std::exception& e) {
        std::printf("  %-10s request failed: %s\n", c.label, e.what());
        return;
    }
    const json j = json::parse(res.body, nullptr, false);
    if (!j.is_object()) {
        std::printf("  %-10s HTTP %d, no JSON\n", c.label, res.statusCode);
        return;
    }
    const bool loggedOut = app::ytmh::loggedOut(j);
    const std::string status = j.value("/playabilityStatus/status"_json_pointer, std::string("?"));
    const std::string reason = j.value("/playabilityStatus/reason"_json_pointer, std::string());
    std::printf("  %-10s HTTP %d, %s%s%s%s\n", c.label, res.statusCode, status.c_str(), reason.empty() ? "" : " (",
                reason.c_str(), reason.empty() ? "" : ")");
    if (loggedOut) std::printf("             the session was NOT accepted (loggedOut)\n");
    const json* formats = nullptr;
    if (j.contains("streamingData") && j["streamingData"].contains("adaptiveFormats")) formats = &j["streamingData"]["adaptiveFormats"];
    if (!formats) {
        std::printf("             no adaptiveFormats%s\n",
                    j.contains("streamingData") && j["streamingData"].contains("serverAbrStreamingUrl") ? " (SABR only)" : "");
        return;
    }
    for (const auto& f : *formats) {
        const std::string mime = f.value("mimeType", std::string());
        if (mime.rfind("audio/", 0) != 0) continue;
        const int itag = f.value("itag", 0);
        const int kbps = f.value("bitrate", 0) / 1000;
        const bool plain = f.contains("url");
        const std::string url = plain ? f.value("url", std::string()) : std::string();
        const bool nParam = url.find("&n=") != std::string::npos;
        const bool drc = f.value("isDrc", false);
        std::printf("             itag %-4d %-34s %4d kbps  %s%s%s\n", itag, mime.substr(0, 34).c_str(), kbps,
                    plain ? "plain URL" : "signatureCipher", nParam ? ", n-param" : "", drc ? ", DRC" : "");
        if (plain && (itag == 141 || itag == 774 || itag == 251 || itag == 140)) {
            const int first = rangeStatus(url, 0, 1023, c.userAgent);
            const int later = rangeStatus(url, 3'000'000, 3'001'023, c.userAgent);
            std::printf("                  ranges: first KB -> %d, at 3 MB -> %d\n", first, later);
        }
    }
}

// The library's own path (YoutubeClientOptions::signedInHeaders): the manifest the app would get, URLs deciphered.
// --node-debug: like NodeJsEngine, but keeps each script and Node's error output in SHADETUBE_PROBE_JS_DIR.
class DebugNodeEngine final : public YoutubeExplode::JavaScript::IJsEngine {
public:
    std::string evaluate(const std::string& script) override {
        const char* dir = std::getenv("SHADETUBE_PROBE_JS_DIR");
        const std::string base = std::string(dir ? dir : ".") + "/script" + std::to_string(++count_);
        { std::ofstream(base + ".js", std::ios::binary) << script; }
        const std::string runner = "const fs=require('fs'),vm=require('vm');"
                                   "const v=vm.runInContext(fs.readFileSync(process.argv[1],'utf8'),vm.createContext({}));"
                                   "process.stdout.write(String(v));";
        const std::string cmd = "\"node -e \"" + runner + "\" \"" + base + ".js\" 2>\"" + base + ".err\"\"";
        std::string out;
        if (FILE* p = _popen(cmd.c_str(), "r")) {
            char b[4096];
            size_t n;
            while ((n = fread(b, 1, sizeof b, p)) > 0) out.append(b, n);
            const int st = _pclose(p);
            std::printf("             [node] script %d: %zu bytes in, %zu bytes out, status %d\n", count_, script.size(), out.size(), st);
            if (st != 0) throw std::runtime_error("node failed");
        }
        return out;
    }
private:
    int count_ = 0;
};

bool g_nodeDebug = false;
bool g_quickjs = false;   // --quickjs: the app's engine (youtube/JsEngine)
std::shared_ptr<st::youtube::QuickJsEngine> g_qjs;
bool g_node = false;   // --node: solve the cipher with Node.js (the library example engine)

void probeLibrary(const app::ytmh::Cookies& jar, const std::string& videoId) {
    YoutubeExplode::YoutubeClientOptions o;
    o.httpClient = http::client();
    if (g_node) o.jsEngine = std::make_shared<NodeJsEngine>();
    if (g_nodeDebug) o.jsEngine = std::make_shared<DebugNodeEngine>();
    if (g_quickjs) {
        if (!g_qjs) g_qjs = std::make_shared<st::youtube::QuickJsEngine>();
        o.jsEngine = g_qjs;
    }
    o.signedInHeaders = [jar](const std::string& origin) -> std::optional<http::Headers> {
        const auto now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        return http::Headers{{"Cookie", app::ytmh::joinCookies(jar)},
                             {"Authorization", app::ytmh::sapisidHash(app::ytmh::sapisidOf(jar), origin, now)}};
    };
    o.onSignedInFallback = [](const std::string& id, const std::string& why) {
        std::printf("  library    signed-in manifest of %s fell back: %s\n", id.c_str(), why.c_str());
    };
    YoutubeExplode::YoutubeClient client(o);
    try {
        const auto t0 = std::chrono::steady_clock::now();
        const auto manifest = client.videos().streams().getManifest(videoId);
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        std::printf("  library    manifest in %lld ms\n", static_cast<long long>(ms));
        for (const auto& s : manifest.getAudioOnlyStreams()) {
            const int itag = s->itag();
            const std::string url = s->url();
            std::printf("             itag %-4d %-6s %4lld kbps  %lld bytes\n", itag, s->audioCodec().c_str(),
                        static_cast<long long>(s->bitrate().kiloBitsPerSecond()), static_cast<long long>(s->size().bytes()));
            if (itag == 141 || itag == 774 || itag == 251) {
                const long long size = s->size().bytes();
                const int first = rangeStatus(url, 0, 1023, kDesktopUa);
                const int later = rangeStatus(url, 3'000'000, 3'001'023, kDesktopUa);
                const int last = size > 2048 ? rangeStatus(url, size - 1024, size - 1, kDesktopUa) : 0;
                std::printf("                  ranges: first KB -> %d, at 3 MB -> %d, last KB -> %d\n", first, later, last);
            }
        }
    } catch (const std::exception& e) {
        std::printf("  library    failed: %s\n", e.what());
    }
}

} // namespace

int main(int argc, char** argv) {
    st::testenv::utf8Console();
    const auto jar = loadSession();
    if (!jar) {
        std::printf("no signed-in YouTube Music session in %ls (Ayarlar › Bağlantılar › YouTube Music)\n",
                    (paths::appData() / L"ytmusic.dat").c_str());
        return 2;
    }
    std::printf("session loaded (%zu cookies; values not shown)\n", jar->size());
    std::vector<std::string> ids;
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--node") g_node = true;
        else if (std::string(argv[i]) == "--node-debug") g_nodeDebug = true;
        else if (std::string(argv[i]) == "--quickjs") g_quickjs = true;
        else ids.emplace_back(argv[i]);
    }
    if (ids.empty()) ids = {"5NV6Rdv1a3I"};
    for (const auto& id : ids) {
        std::printf("\nvideo %s\n", id.c_str());
        for (const auto& c : clients()) probe(*jar, c, id);
        probeLibrary(*jar, id);
    }
    return 0;
}
