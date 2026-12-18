#include "app/YtmHistory.h"

#include "core/Dispatcher.h"
#include "core/Env.h"
#include "core/Http.h"
#include "core/I18n.h"
#include "core/Log.h"
#include "core/Paths.h"
#include "core/SafeFile.h"
#include "core/Secret.h"
#include "core/Utf.h"

#include <YoutubeExplode/Music/MusicClient.hpp>

#ifdef _WIN32
#include <windows.h>
// <windows.h> first
#include <bcrypt.h>
#elif defined(__APPLE__) && defined(ST_NATIVE_MAC)
#include <CommonCrypto/CommonDigest.h>
#else
#include <glib.h>
#endif

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstring>
#include <fstream>
#include <iterator>
#include <random>
#include <stdexcept>

namespace st::app {

using json = nlohmann::json;

namespace {

constexpr const char* kTag = "ytmhistory";
constexpr size_t kMaxQueue = 50;
constexpr int kMaxTimedRetries = 3;
constexpr int kMaxAttempts = 5;   // per play
constexpr auto kRetryDelay = std::chrono::seconds(60);
// The sign-in music.youtube.com's own "Sign in" link starts: Google's sign-in, then youtube.com's handler that sets the
// youtube.com cookies, then music.youtube.com.
constexpr const char* kSignInUrl =
    "https://accounts.google.com/ServiceLogin?service=youtube&passive=true&continue="
    "https%3A%2F%2Fwww.youtube.com%2Fsignin%3Faction_handle_signin%3Dtrue%26app%3Ddesktop%26next%3D"
    "https%253A%252F%252Fmusic.youtube.com%252F";
// A desktop browser's: the session's requests look like the web player's (not ShadeTube's default agent).
constexpr const char* kUserAgent =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36";

void wipe(std::string& s) {
#ifdef _WIN32
    if (!s.empty()) SecureZeroMemory(s.data(), s.size());
#else
    if (!s.empty()) explicit_bzero(s.data(), s.size());
#endif
    s.clear();
}

std::string trim(std::string_view s) {
    const auto ws = [](unsigned char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    while (!s.empty() && ws(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
    while (!s.empty() && ws(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
    return std::string(s);
}

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

std::string jstr(const json& o, const char* key) {
    if (!o.is_object()) return {};
    const auto it = o.find(key);
    return it != o.end() && it->is_string() ? it->get<std::string>() : std::string{};
}

// "runs": [{"text": ...}, ...] joined, or "simpleText".
std::string textOf(const json& t) {
    if (!t.is_object()) return {};
    if (const auto s = t.find("simpleText"); s != t.end() && s->is_string()) return s->get<std::string>();
    std::string out;
    if (const auto runs = t.find("runs"); runs != t.end() && runs->is_array())
        for (const auto& r : *runs) out += jstr(r, "text");
    return out;
}

const json* findKey(const json& j, std::string_view key, int depth = 0) {
    if (depth > 24) return nullptr;
    if (j.is_object()) {
        for (auto it = j.begin(); it != j.end(); ++it) {
            if (it.key() == key) return &*it;
            if (const json* f = findKey(*it, key, depth + 1)) return f;
        }
    } else if (j.is_array()) {
        for (const auto& e : j)
            if (const json* f = findKey(e, key, depth + 1)) return f;
    }
    return nullptr;
}

// The cookie string after "cookie:" in a header line, a cURL -H argument or a cURL -b / --cookie argument.
std::string cookieTextIn(std::string_view text) {
    std::string t(text);
    // cmd's "Copy as cURL": ^" quotes and ^-escaped characters.
    if (t.find("^\"") != std::string::npos) std::erase(t, '^');
    const std::string low = lower(t);
    auto untilEnd = [&t](size_t from) {
        size_t end = from;
        while (end < t.size() && t[end] != '\n' && t[end] != '\r' && t[end] != '\'' && t[end] != '"') ++end;
        return trim(std::string_view(t).substr(from, end - from));
    };
    // A header: "cookie: ..." at a line start or inside a -H '...' argument.
    for (size_t at = low.find("cookie:"); at != std::string::npos; at = low.find("cookie:", at + 1)) {
        const bool lineStart = at == 0 || low[at - 1] == '\n' || low[at - 1] == '\r' || low[at - 1] == '\'' ||
                               low[at - 1] == '"' || low[at - 1] == ' ' || low[at - 1] == '\t';
        if (!lineStart) continue;   // "set-cookie:" and the like
        if (at >= 4 && low.compare(at - 4, 4, "set-") == 0) continue;
        std::string v = untilEnd(at + 7);
        if (!v.empty()) return v;
    }
    // cURL's -b '...' / --cookie '...'
    for (const char* flag : {" -b ", " --cookie "}) {
        const size_t at = low.find(flag);
        if (at == std::string::npos) continue;
        size_t from = at + std::strlen(flag);
        while (from < t.size() && t[from] == ' ') ++from;
        if (from < t.size() && (t[from] == '\'' || t[from] == '"')) {
            const char q = t[from];
            const size_t end = t.find(q, from + 1);
            if (end != std::string::npos) return trim(std::string_view(t).substr(from + 1, end - from - 1));
        }
    }
    return trim(t);   // the cookie string itself
}

#ifdef _WIN32
std::string hexOf(const unsigned char* d, size_t n) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(n * 2);
    for (size_t i = 0; i < n; ++i) {
        out += kHex[d[i] >> 4];
        out += kHex[d[i] & 15];
    }
    return out;
}
#endif

// The headers of a request made with the session.
YoutubeExplode::Http::Headers authHeaders(const ytmh::Cookies& jar, int64_t now) {
    YoutubeExplode::Http::Headers h;
    h.emplace_back("Cookie", ytmh::joinCookies(jar));
    h.emplace_back("Authorization", ytmh::sapisidHash(ytmh::sapisidOf(jar), ytmh::kOrigin, now));
    h.emplace_back("Origin", ytmh::kOrigin);
    h.emplace_back("X-Origin", ytmh::kOrigin);
    h.emplace_back("Referer", std::string(ytmh::kOrigin) + "/");
    h.emplace_back("X-Goog-AuthUser", "0");
    h.emplace_back("User-Agent", kUserAgent);
    return h;
}

json innertubeContext() {
    return {{"client",
             {{"clientName", "WEB_REMIX"},
              {"clientVersion", YoutubeExplode::Music::MusicClient::clientVersion()},
              {"hl", "en"},
              {"gl", "US"}}}};
}

void collectSetCookies(const YoutubeExplode::Http::HttpResponse& r, std::vector<std::string>& out) {
    for (auto& v : r.headerValues("Set-Cookie")) out.push_back(std::move(v));
}

// --- the worker jobs -------------------------------------------------------------------------------------------------

enum class Outcome { Sent, Skipped, Retry, SignedOut };

struct SendAnswer {
    Outcome outcome = Outcome::Retry;
    std::string detail;                    // for the log
    std::vector<std::string> setCookies;   // to refresh the session with
};

SendAnswer sendPlay(const std::string& base, const ytmh::Cookies& jar, const std::string& videoId, int64_t now) {
    SendAnswer a;
    try {
        const auto player = ytmh::post(base, "player",
                                      {{"videoId", videoId}, {"racyCheckOk", true}, {"contentCheckOk", true}}, jar, now);
        collectSetCookies(player, a.setCookies);
        if (player.statusCode == 401) return {Outcome::SignedOut, "player: 401", std::move(a.setCookies)};
        if (player.statusCode == 429 || player.statusCode >= 500)
            return {Outcome::Retry, "player: " + std::to_string(player.statusCode), std::move(a.setCookies)};
        if (!player.isSuccessStatusCode())
            return {Outcome::Skipped, "player: " + std::to_string(player.statusCode), std::move(a.setCookies)};
        const json j = json::parse(player.body, nullptr, false);
        if (j.is_discarded()) return {Outcome::Retry, "player: not JSON", std::move(a.setCookies)};
        if (ytmh::loggedOut(j)) return {Outcome::SignedOut, "player: logged out", std::move(a.setCookies)};
        const std::string url = ytmh::playbackUrlFrom(j);
        if (url.empty()) {
            std::string why = "no playback tracking";
            if (const auto ps = j.find("playabilityStatus"); ps != j.end() && ps->is_object())
                why += " (" + jstr(*ps, "status") + (jstr(*ps, "reason").empty() ? "" : ": " + jstr(*ps, "reason")) + ")";
            return {Outcome::Skipped, why, std::move(a.setCookies)};
        }
        YoutubeExplode::Http::HttpRequest ping;
        ping.method = "GET";
        ping.url = ytmh::pingUrl(url, ytmh::makeCpn());
        ping.headers = authHeaders(jar, now);
        const auto pr = http::send(std::move(ping));
        collectSetCookies(pr, a.setCookies);
        if (pr.isSuccessStatusCode()) return {Outcome::Sent, {}, std::move(a.setCookies)};
        if (pr.statusCode == 401) return {Outcome::SignedOut, "ping: 401", std::move(a.setCookies)};
        if (pr.statusCode == 429 || pr.statusCode >= 500)
            return {Outcome::Retry, "ping: " + std::to_string(pr.statusCode), std::move(a.setCookies)};
        return {Outcome::Skipped, "ping: " + std::to_string(pr.statusCode), std::move(a.setCookies)};
    } catch (const std::exception& e) {
        return {Outcome::Retry, e.what(), std::move(a.setCookies)};
    }
}

struct CheckAnswer {
    bool network = false;     // not reached (a message about the connection)
    bool refused = false;     // reached, and the session is not a signed-in one
    ytmh::Account account;
    std::vector<std::string> setCookies;
    std::string detail;
};

CheckAnswer checkSession(const std::string& base, const ytmh::Cookies& jar, int64_t now) {
    CheckAnswer a;
    try {
        const auto r = ytmh::post(base, "account/account_menu", json::object(), jar, now);
        collectSetCookies(r, a.setCookies);
        if (r.statusCode == 401 || r.statusCode == 403) {
            a.refused = true;
            a.detail = "account_menu: " + std::to_string(r.statusCode);
            return a;
        }
        if (!r.isSuccessStatusCode()) {
            a.network = true;
            a.detail = "account_menu: " + std::to_string(r.statusCode);
            return a;
        }
        const json j = json::parse(r.body, nullptr, false);
        if (j.is_discarded()) {
            a.network = true;
            a.detail = "account_menu: not JSON";
            return a;
        }
        const auto account = ytmh::loggedOut(j) ? std::nullopt : ytmh::accountFrom(j);
        if (!account) {
            a.refused = true;
            a.detail = "account_menu: no signed-in account";
            return a;
        }
        a.account = *account;
    } catch (const std::exception& e) {
        a.network = true;
        a.detail = e.what();
    }
    return a;
}

} // namespace

// ---- pure helpers ----------------------------------------------------------------------------------------------------

namespace ytmh {

Cookies parseCookies(std::string_view text) {
    Cookies jar;
    const std::string s = cookieTextIn(text);
    size_t at = 0;
    while (at <= s.size()) {
        size_t end = s.find(';', at);
        if (end == std::string::npos) end = s.size();
        const std::string part = trim(std::string_view(s).substr(at, end - at));
        at = end + 1;
        const size_t eq = part.find('=');
        if (eq == std::string::npos || eq == 0) continue;
        std::string name = trim(std::string_view(part).substr(0, eq));
        std::string value = trim(std::string_view(part).substr(eq + 1));
        // Cookie names are tokens: a space or a quote means this was not a cookie string.
        if (name.find_first_of(" \t\"',") != std::string::npos) continue;
        jar.emplace_back(std::move(name), std::move(value));
    }
    return jar;
}

std::string joinCookies(const Cookies& jar) {
    std::string out;
    for (const auto& [n, v] : jar) {
        if (!out.empty()) out += "; ";
        out += n;
        out += '=';
        out += v;
    }
    return out;
}

std::string cookieValue(const Cookies& jar, std::string_view name) {
    for (const auto& [n, v] : jar)
        if (n == name) return v;
    return {};
}

std::string sapisidOf(const Cookies& jar) {
    std::string v = cookieValue(jar, "SAPISID");
    return v.empty() ? cookieValue(jar, "__Secure-3PAPISID") : v;
}

bool looksSignedIn(const Cookies& jar) {
    if (sapisidOf(jar).empty()) return false;
    for (const char* sid : {"SID", "__Secure-3PSID", "__Secure-1PSID"})
        if (!cookieValue(jar, sid).empty()) return true;
    return false;
}

bool refreshCookies(Cookies& jar, const std::vector<std::string>& setCookieHeaders) {
    bool changed = false;
    for (const auto& header : setCookieHeaders) {
        const size_t semi = header.find(';');
        const std::string pair = trim(std::string_view(header).substr(0, semi));
        const size_t eq = pair.find('=');
        if (eq == std::string::npos || eq == 0) continue;
        const std::string name = trim(std::string_view(pair).substr(0, eq));
        const std::string value = trim(std::string_view(pair).substr(eq + 1));
        const std::string attrs = semi == std::string::npos ? std::string{} : lower(header.substr(semi));
        if (value.empty() || value == "EXPIRED" || value == "deleted") continue;
        if (attrs.find("max-age=0") != std::string::npos || attrs.find("max-age=-") != std::string::npos) continue;
        if (attrs.find("expires=thu, 01 jan 1970") != std::string::npos ||
            attrs.find("expires=thu, 01-jan-1970") != std::string::npos)
            continue;
        for (auto& [n, v] : jar)
            if (n == name && v != value) {
                v = value;
                changed = true;
            }
    }
    return changed;
}

std::string sha1Hex(std::string_view bytes) {
#if defined(__APPLE__) && defined(ST_NATIVE_MAC)
    unsigned char digest[CC_SHA1_DIGEST_LENGTH]{};
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    CC_SHA1(bytes.data(), static_cast<CC_LONG>(bytes.size()), digest);
#pragma clang diagnostic pop
    static constexpr char kHex[] = "0123456789abcdef";
    std::string hex;
    hex.reserve(sizeof(digest) * 2);
    for (unsigned char b : digest) {
        hex += kHex[b >> 4];
        hex += kHex[b & 0xF];
    }
    return hex;
#elif !defined(_WIN32)
    gchar* hexDigest = g_compute_checksum_for_data(G_CHECKSUM_SHA1, reinterpret_cast<const guchar*>(bytes.data()), bytes.size());
    if (!hexDigest) throw std::runtime_error("SHA-1 computation failed");
    std::string out(hexDigest);   // lower-case hex
    g_free(hexDigest);
    return out;
#else
    BCRYPT_ALG_HANDLE alg = nullptr;
    NTSTATUS st = BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA1_ALGORITHM, nullptr, 0);
    if (st < 0) throw std::runtime_error("BCryptOpenAlgorithmProvider(SHA1) failed");
    unsigned char digest[20]{};
    BCRYPT_HASH_HANDLE hash = nullptr;
    st = BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0);
    if (st >= 0) {
        st = BCryptHashData(hash, reinterpret_cast<PUCHAR>(const_cast<char*>(bytes.data())), static_cast<ULONG>(bytes.size()), 0);
        if (st >= 0) st = BCryptFinishHash(hash, digest, sizeof digest, 0);
        BCryptDestroyHash(hash);
    }
    BCryptCloseAlgorithmProvider(alg, 0);
    if (st < 0) throw std::runtime_error("SHA-1 computation failed");
    return hexOf(digest, sizeof digest);
#endif
}

std::string sapisidHash(std::string_view sapisid, std::string_view origin, int64_t unixSeconds) {
    const std::string ts = std::to_string(unixSeconds);
    std::string in = ts;
    in += ' ';
    in += sapisid;
    in += ' ';
    in += origin;
    return "SAPISIDHASH " + ts + "_" + sha1Hex(in);
}

std::string makeCpn() {
    static constexpr char kAlphabet[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_";
    std::random_device rd;
    std::string out(16, 'a');
    for (char& c : out) c = kAlphabet[rd() & 63];
    return out;
}

std::string playbackUrlFrom(const json& player) {
    if (!player.is_object()) return {};
    const auto t = player.find("playbackTracking");
    if (t == player.end() || !t->is_object()) return {};
    const auto u = t->find("videostatsPlaybackUrl");
    if (u == t->end() || !u->is_object()) return {};
    std::string url = jstr(*u, "baseUrl");
    return url.rfind("https://", 0) == 0 || url.rfind("http://", 0) == 0 ? url : std::string{};
}

std::string pingUrl(const std::string& baseUrl, const std::string& cpn) {
    return baseUrl + (baseUrl.find('?') == std::string::npos ? "?" : "&") + "ver=2&c=WEB_REMIX&cpn=" + cpn;
}

bool loggedOut(const json& response) {
    if (!response.is_object()) return false;
    const auto rc = response.find("responseContext");
    if (rc == response.end() || !rc->is_object()) return false;
    const auto main = rc->find("mainAppWebResponseContext");
    if (main == rc->end() || !main->is_object()) return false;
    const auto lo = main->find("loggedOut");
    return lo != main->end() && lo->is_boolean() && lo->get<bool>();
}

std::optional<Account> accountFrom(const json& menu) {
    const json* header = findKey(menu, "activeAccountHeaderRenderer");
    if (!header || !header->is_object()) return std::nullopt;
    Account a;
    if (const auto n = header->find("accountName"); n != header->end()) a.name = trim(textOf(*n));
    if (const auto h = header->find("channelHandle"); h != header->end()) a.handle = trim(textOf(*h));
    if (a.name.empty()) return std::nullopt;
    return a;
}

http::HttpResponse post(const std::string& base, const std::string& endpoint, json body, const Cookies& jar,
                        int64_t unixSeconds, const std::string& query, const http::CancellationToken& ct) {
    body["context"] = innertubeContext();
    YoutubeExplode::Http::HttpRequest r;
    r.method = "POST";
    r.url = base + "/youtubei/v1/" + endpoint + "?prettyPrint=false" + (query.empty() ? std::string{} : "&" + query);
    r.headers = authHeaders(jar, unixSeconds);
    r.headers.emplace_back("Content-Type", "application/json");
    r.headers.emplace_back("X-YouTube-Client-Name", "67");
    r.headers.emplace_back("X-YouTube-Client-Version", YoutubeExplode::Music::MusicClient::clientVersion());
    r.body = body.dump();
    return http::send(std::move(r), ct);
}

std::string defaultBase() {
    std::string b = envVar("SHADETUBE_YTM_BASE");
    if (b.empty()) return kOrigin;
    while (!b.empty() && b.back() == '/') b.pop_back();
    return b;
}

void wipe(Cookies& jar) {
    for (auto& [n, v] : jar) st::app::wipe(v);
    jar.clear();
}

} // namespace ytmh

// ---- the service -----------------------------------------------------------------------------------------------------

YtmHistory::YtmHistory(std::filesystem::path storeFile) : base(ytmh::defaultBase()), file_(std::move(storeFile)) {
    if (file_.empty()) file_ = paths::appData() / L"ytmusic.dat";
}

YtmHistory::~YtmHistory() { ytmh::wipe(jar_); }

LoginSpec YtmHistory::loginSpec() {
    LoginSpec s;
    s.title = tr(L"Google ile giriş yap");
    s.startUrl = kSignInUrl;
    s.cookieUrl = ytmh::kOrigin;
    // Set together by youtube.com's sign-in handler; SAPISID comes late in its answer, so the jar is complete by then.
    s.required = {"SAPISID", "SID"};
    s.wholeJar = true;
    s.logTag = kTag;
    s.startUrlEnv = "SHADETUBE_YTM_LOGIN_URL";
    s.cookieUrlEnv = "SHADETUBE_YTM_LOGIN_COOKIE_URL";
    return s;
}

std::filesystem::path YtmHistory::loginDir() { return paths::appData() / L"ytm-login"; }

void YtmHistory::removeLoginDir(int retries) {
    std::error_code ec;
    const auto dir = loginDir();
    if (!std::filesystem::exists(dir, ec)) return;
    std::filesystem::remove_all(dir, ec);
    if (!ec) return;
    // The browser (WebView2's processes) can hold its profile for a moment after the window closed.
    if (retries > 0)
        Dispatcher::postDelayed(std::chrono::seconds(3), [retries] { removeLoginDir(retries - 1); });
    else
        ST_LOG_WARN(kTag, "could not remove the sign-in folder yet: {} (removed at the next start)", ec.message());
}

int64_t YtmHistory::unixNow() const {
    if (clock) return clock();
    using namespace std::chrono;
    return duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
}

void YtmHistory::changed() {
    if (onChanged) onChanged();
}

void YtmHistory::load() {
    removeLoginDir(0);
    try {
        std::ifstream f(file_, std::ios::binary);
        if (!f) return;
        std::string enc((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        if (enc.empty()) return;
        std::optional<std::string> plain = secret::unprotect(enc);
        if (!plain || plain->empty()) {
            ST_LOG_WARN(kTag, "ytmusic.dat could not be decrypted; ignoring it");
            return;
        }
        const json j = json::parse(*plain, nullptr, false);
        wipe(*plain);
        if (!j.is_object()) {
            ST_LOG_WARN(kTag, "ytmusic.dat is unreadable; ignoring it");
            return;
        }
        jar_ = ytmh::parseCookies(jstr(j, "cookies"));
        account_.name = jstr(j, "name");
        account_.handle = jstr(j, "handle");
        refused_ = j.value("refused", false);
        if (connected()) ST_LOG_INFO(kTag, "session loaded{}", refused_ ? " (refused: waiting for a new sign-in)" : "");
    } catch (const std::exception& e) {
        ST_LOG_WARN(kTag, "load failed: {}", e.what());
    }
}

void YtmHistory::save() const {
    try {
        std::error_code ec;
        if (jar_.empty()) {
            std::filesystem::remove(file_, ec);
            return;
        }
        const json j = {{"v", 1}, {"cookies", ytmh::joinCookies(jar_)}, {"name", account_.name},
                        {"handle", account_.handle}, {"refused", refused_}};
        std::string plain = j.dump(-1, ' ', false, json::error_handler_t::replace);
        const std::optional<std::string> enc = secret::protect(plain, L"ShadeTube YouTube Music");
        wipe(plain);
        if (!enc) return ST_LOG_WARN(kTag, "could not encrypt the session; not saved");
        // Flushed + renamed (core/SafeFile); no .old copy of the session (a disconnect deletes the file).
        if (!safefile::write(file_, *enc, {.keepOld = false})) ST_LOG_WARN(kTag, "could not save ytmusic.dat");
    } catch (const std::exception& e) {
        ST_LOG_WARN(kTag, "save failed: {}", e.what());
    }
}

void YtmHistory::connect(std::string cookieText, std::function<void(bool, std::wstring)> done) {
    ytmh::Cookies jar = ytmh::parseCookies(cookieText);
    wipe(cookieText);
    if (!ytmh::looksSignedIn(jar)) {
        ytmh::wipe(jar);
        if (done)
            done(false, tr(L"Bunda bir YouTube Music oturumu bulunamadı. music.youtube.com'a giriş yapmış bir tarayıcıdan "
                           L"Cookie başlığını kopyala."));
        return;
    }
    const uint64_t gen = ++gen_;
    const std::string b = base;
    const int64_t now = unixNow();
    ytmh::Cookies asked = jar;   // the worker's copy (made here: the two lambdas below are built in no set order)
    async(
        Priority::Normal, life_.ref(), [b, asked = std::move(asked), now] { return checkSession(b, asked, now); },
        [this, gen, jar = std::move(jar), done = std::move(done)](Result<CheckAnswer> r) mutable {
            if (gen != gen_) return ytmh::wipe(jar);   // another connect / a disconnect came after
            if (!r || r->network) {
                ST_LOG_WARN(kTag, "session check failed: {}", r ? r->detail : r.errorMessage());
                ytmh::wipe(jar);
                if (done) done(false, tr(L"YouTube Music'e ulaşılamadı. Bağlantını kontrol edip yeniden dene."));
                return;
            }
            if (r->refused) {
                ST_LOG_INFO(kTag, "session refused: {}", r->detail);
                ytmh::wipe(jar);
                if (done) done(false, tr(L"Google bu oturumu kabul etmedi. Yeniden giriş yapıp tekrar dene."));
                return;
            }
            ytmh::refreshCookies(jar, r->setCookies);
            ytmh::wipe(jar_);
            jar_ = std::move(jar);
            account_ = r->account;
            refused_ = false;
            failures_ = 0;
            save();
            ST_LOG_INFO(kTag, "connected{}", account_.handle.empty() ? "" : " (" + account_.handle + ")");
            changed();
            if (done) done(true, toWide(account_.name));
            flush();   // plays that waited for a sign-in
        });
}

void YtmHistory::disconnect() {
    ++gen_;
    ytmh::wipe(jar_);
    account_ = {};
    refused_ = false;
    queue_.clear();
    failures_ = 0;
    save();
    ST_LOG_INFO(kTag, "disconnected");
    changed();
}

void YtmHistory::sessionAnswered(const std::vector<std::string>& setCookies, bool refused) {
    if (!connected()) return;
    bool dirty = ytmh::refreshCookies(jar_, setCookies);
    if (refused && !refused_) {
        ST_LOG_WARN(kTag, "the session was refused (another feature's request): waiting for a new sign-in");
        refused_ = true;
        dirty = true;
    }
    if (!dirty) return;
    save();
    if (refused) changed();
}

void YtmHistory::report(std::string videoId, std::string title) {
    if (!enabled || !connected() || videoId.empty()) return;
    if (queue_.size() >= kMaxQueue) queue_.pop_front();
    queue_.push_back({std::move(videoId), std::move(title)});
    failures_ = 0;   // a new play: worth trying again now
    flush();
}

void YtmHistory::flush() {
    if (busy_ || queue_.empty() || !connected() || refused_ || !enabled) return;
    busy_ = true;
    const Play play = queue_.front();
    const uint64_t gen = gen_;
    const std::string b = base;
    const int64_t now = unixNow();
    async(
        Priority::Low, life_.ref(), [b, jar = jar_, id = play.videoId, now] { return sendPlay(b, jar, id, now); },
        [this, gen, play](Result<SendAnswer> r) {
            busy_ = false;
            if (gen != gen_) return flush();   // the session changed meanwhile: the queue is the new one's
            const SendAnswer a = r ? *r : SendAnswer{Outcome::Retry, r.errorMessage(), {}};
            if (ytmh::refreshCookies(jar_, a.setCookies)) save();
            switch (a.outcome) {
            case Outcome::Sent:
                if (!queue_.empty() && queue_.front().videoId == play.videoId) queue_.pop_front();
                ++sent_;
                failures_ = 0;
                ST_LOG_INFO(kTag, "added to the history: {} ({})", play.title, play.videoId);
                changed();
                return flush();
            case Outcome::Skipped:
                if (!queue_.empty() && queue_.front().videoId == play.videoId) queue_.pop_front();
                ST_LOG_WARN(kTag, "not added: {} ({}): {}", play.title, play.videoId, a.detail);
                return flush();
            case Outcome::SignedOut:
                ST_LOG_WARN(kTag, "the session was refused ({}): waiting for a new sign-in", a.detail);
                refused_ = true;
                save();
                changed();
                return;
            case Outcome::Retry:
                ++failures_;
                if (!queue_.empty() && queue_.front().videoId == play.videoId && ++queue_.front().attempts >= kMaxAttempts) {
                    ST_LOG_WARN(kTag, "not added after {} tries: {} ({}): {}", kMaxAttempts, play.title, play.videoId, a.detail);
                    queue_.pop_front();
                    return flush();
                }
                ST_LOG_WARN(kTag, "sending failed ({}), {} waiting", a.detail, queue_.size());
                return scheduleRetry();
            }
        });
}

void YtmHistory::scheduleRetry() {
    if (retryQueued_ || failures_ > kMaxTimedRetries) return;   // then the next play tries again
    retryQueued_ = true;
    Dispatcher::postDelayed(std::chrono::duration_cast<std::chrono::milliseconds>(kRetryDelay), [this, ref = life_.ref()] {
        if (ref.expired()) return;
        retryQueued_ = false;
        flush();
    });
}

} // namespace st::app
