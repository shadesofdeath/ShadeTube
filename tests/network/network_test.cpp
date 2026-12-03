// Developer test for the local-network guard of untrusted URLs (core/Http: getLimited's redirect following, publicUrl,
// resolveUrl; app/Podcasts: feeds, enclosures, downloads) and for http::cancelAll (the app quitting: reads stop, writes
// go on; checked last, it is one-way). A small HTTP server on 127.0.0.1 plays the internet and the
// user's network at once: the tests treat "127.0.0.1" as public and "localhost" as the local network, and a redirect
// from the one to the other must be refused before any request reaches the server's /secret.
//
//   network_test          offline (the local server only)
//   network_test live     also: a public name that resolves to 127.0.0.1, and a public redirect into the local network
#include "app/Podcasts.h"
#include "core/Http.h"

#include <YoutubeExplode/Exceptions.hpp>

#include "../TestSocket.h"
#include "../TestEnv.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <format>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
namespace http = st::http;
namespace podcast = st::app::podcast;

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                   \
    do {                                                                              \
        if (!(cond)) {                                                                \
            ++g_failures;                                                             \
            std::printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);             \
        }                                                                             \
    } while (0)

// Routes (every answer closes the connection):
//   /secret          200 text: what a request into the user's network would reach (counted)
//   /to-local        302 -> http://localhost:<port>/secret
//   /chain/<n>       302 -> /chain/<n-1>; /chain/0: 200 image/png
//   /rel/a/b         301 -> ../c?x=1 (relative); /rel/c: 200 image/png
//   /loop            302 -> /loop
//   /audio           206 audio/mpeg, 2 of 64 bytes (Range) or 200 with all 64
//   /audio-hop       302 -> /audio
//   /drip            200 text, 100 bytes: one every 100 ms (until the client goes away)
//   /post            200 text "posted" (any method)
class Server {
public:
    ~Server() { stop(); }

    bool start() {
        WSADATA wsa;
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return false;
        listen_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = 0;
        inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
        if (listen_ == INVALID_SOCKET || bind(listen_, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || listen(listen_, 32) != 0)
            return false;
        socklen_type len = sizeof a;
        getsockname(listen_, reinterpret_cast<sockaddr*>(&a), &len);
        port_ = ntohs(a.sin_port);
        thread_ = std::thread([this] { loop(); });
        return true;
    }
    void stop() {
        if (listen_ != INVALID_SOCKET) {
            closesocket(listen_);
            listen_ = INVALID_SOCKET;
        }
        if (thread_.joinable()) thread_.join();
    }

    std::string base() const { return std::format("http://127.0.0.1:{}", port_); }
    std::string localBase() const { return std::format("http://localhost:{}", port_); }
    int secretHits() const { return secret_.load(); }
    int requests() const { return requests_.load(); }

private:
    void loop() {
        for (;;) {
            const SOCKET c = accept(listen_, nullptr, nullptr);
            if (c == INVALID_SOCKET) return;
            serve(c);
            closesocket(c);
        }
    }

    void reply(SOCKET c, int status, const std::string& type, const std::string& body, const std::string& extra = {}) {
        const char* reason = status == 200 ? "OK" : status == 206 ? "Partial Content" : status == 301 ? "Moved Permanently"
                           : status == 302 ? "Found" : "Not Found";
        const std::string head = std::format("HTTP/1.1 {} {}\r\nContent-Type: {}\r\nContent-Length: {}\r\n{}Connection: close\r\n\r\n",
                                             status, reason, type, body.size(), extra);
        const std::string all = head + body;
        send(c, all.data(), static_cast<int>(all.size()), 0);
    }
    void redirect(SOCKET c, int status, const std::string& location) {
        reply(c, status, "text/plain", "moved", "Location: " + location + "\r\n");
    }

    void serve(SOCKET c) {
        std::string req;
        char buf[4096];
        while (req.find("\r\n\r\n") == std::string::npos) {
            const int n = recv(c, buf, sizeof buf, 0);
            if (n <= 0 || req.size() > 65536) return;
            req.append(buf, static_cast<size_t>(n));
        }
        ++requests_;
        const size_t sp1 = req.find(' '), sp2 = req.find(' ', sp1 + 1);
        const std::string path = req.substr(sp1 + 1, sp2 - sp1 - 1);
        const bool ranged = req.find("\r\nRange: bytes=0-1") != std::string::npos;
        if (path == "/secret") {
            ++secret_;
            reply(c, 200, "text/plain", "secret");
        } else if (path == "/to-local") {
            redirect(c, 302, localBase() + "/secret");
        } else if (path.starts_with("/chain/")) {
            const int n = std::atoi(path.c_str() + 7);
            if (n > 0) redirect(c, 302, std::format("/chain/{}", n - 1));
            else reply(c, 200, "image/png", "PNGDATA");
        } else if (path == "/rel/a/b") {
            redirect(c, 301, "../c?x=1");
        } else if (path == "/rel/c?x=1") {
            reply(c, 200, "image/png", "rel");
        } else if (path == "/loop") {
            redirect(c, 302, "/loop");
        } else if (path == "/audio") {
            const std::string body(64, 'a');
            if (ranged) reply(c, 206, "audio/mpeg", body.substr(0, 2), "Content-Range: bytes 0-1/64\r\n");
            else reply(c, 200, "audio/mpeg", body);
        } else if (path == "/audio-hop") {
            redirect(c, 302, "/audio");
        } else if (path == "/drip") {
            const std::string head = "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 100\r\nConnection: close\r\n\r\n";
            if (send(c, head.data(), static_cast<int>(head.size()), 0) <= 0) return;
            for (int i = 0; i < 100; ++i) {
                if (send(c, "d", 1, 0) <= 0) return;
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
        } else if (path == "/post") {
            reply(c, 200, "text/plain", "posted");
        } else {
            reply(c, 404, "text/plain", "no");
        }
    }

    SOCKET listen_ = INVALID_SOCKET;
    uint16_t port_ = 0;
    std::thread thread_;
    std::atomic<int> secret_{0}, requests_{0};
};

// "Public" in these tests: the server's 127.0.0.1 address; its "localhost" name stands for the user's network.
bool testPublic(const std::string& url) { return url.starts_with("http://127.0.0.1:"); }

template <class E, class F>
std::string throws(F&& f) {
    try {
        f();
    } catch (const E& e) {
        return e.what()[0] ? e.what() : "(thrown)";
    } catch (const std::exception& e) {
        return std::string("WRONG TYPE: ") + e.what();
    }
    return {};
}

void testResolveUrl() {
    std::printf("[resolveUrl]\n");
    CHECK(http::resolveUrl("https://a.example/x/y?q=1", "https://b.example/z") == "https://b.example/z");
    CHECK(http::resolveUrl("https://a.example/x/y?q=1", "//c.example/p") == "https://c.example/p");
    CHECK(http::resolveUrl("https://a.example/x/y?q=1", "/root") == "https://a.example/root");
    CHECK(http::resolveUrl("https://a.example/x/y?q=1", "z?k=2") == "https://a.example/x/z?k=2");
    CHECK(http::resolveUrl("https://a.example/x/y/z", "../w") == "https://a.example/x/w");
    CHECK(http::resolveUrl("https://a.example/x/y", "?k=3") == "https://a.example/x/y?k=3");
    CHECK(http::resolveUrl("https://a.example", "p") == "https://a.example/p");
    CHECK(http::resolveUrl("https://a.example/x", "  ").empty());
}

void testPublicUrl() {
    std::printf("[publicUrl]\n");
    CHECK(!http::publicUrl("http://127.0.0.1/"));
    CHECK(!http::publicUrl("http://localhost:8080/x"));
    CHECK(!http::publicUrl("https://192.168.1.10/cgi-bin/"));
    CHECK(!http::publicUrl("http://[::1]/"));
    CHECK(!http::publicUrl("http://10.0.0.2/"));
    CHECK(!http::publicUrl("ftp://8.8.8.8/"));
    CHECK(!http::publicUrl("file:///C:/Windows/win.ini"));
    CHECK(http::publicUrl("http://8.8.8.8/"));
    CHECK(http::publicUrl("HTTPS://1.1.1.1/x"));
}

void testGetLimited(Server& server) {
    std::printf("[getLimited: redirects followed here, every hop checked]\n");
    const http::Limits open{1 << 20, std::chrono::milliseconds(10000), {}, {}};
    std::vector<std::string> seen;
    std::mutex seenMu;
    const http::Limits guarded{1 << 20, std::chrono::milliseconds(10000), {}, [&](const std::string& url) {
                                   std::lock_guard lock(seenMu);
                                   seen.push_back(url);
                                   return testPublic(url);
                               }};

    // Control: without a check, a redirect into the "local network" is followed.
    auto r = http::getLimited(server.base() + "/to-local", open);
    CHECK(r.statusCode == 200 && r.body == "secret");
    CHECK(server.secretHits() == 1);

    // With the check, the hop is refused before anything is sent to it.
    std::string what = throws<http::RefusedUrl>([&] { http::getLimited(server.base() + "/to-local", guarded); });
    CHECK(what.find("redirect to localhost") != std::string::npos);
    CHECK(server.secretHits() == 1);
    CHECK(seen.size() == 2 && seen.back() == server.localBase() + "/secret");

    // The first URL is checked too: no request at all.
    const int before = server.requests();
    what = throws<http::RefusedUrl>([&] { http::getLimited(server.localBase() + "/secret", guarded); });
    CHECK(!what.empty() && what.find("redirect") == std::string::npos);
    CHECK(server.requests() == before && server.secretHits() == 1);

    // A chain of allowed hops arrives, each hop checked once.
    seen.clear();
    r = http::getLimited(server.base() + "/chain/3", guarded);
    CHECK(r.statusCode == 200 && r.body == "PNGDATA");
    CHECK(seen.size() == 4 && seen.back() == server.base() + "/chain/0");
    // A relative Location resolves against the URL that answered it.
    seen.clear();
    r = http::getLimited(server.base() + "/rel/a/b", guarded);
    CHECK(r.statusCode == 200 && r.body == "rel");
    CHECK(seen.size() == 2 && seen.back() == server.base() + "/rel/c?x=1");
    // At most kMaxRedirects.
    r = http::getLimited(server.base() + std::format("/chain/{}", http::kMaxRedirects), guarded);
    CHECK(r.statusCode == 200);
    what = throws<std::runtime_error>([&] { http::getLimited(server.base() + std::format("/chain/{}", http::kMaxRedirects + 1), guarded); });
    CHECK(what.find("too many redirects") != std::string::npos);
    what = throws<std::runtime_error>([&] { http::getLimited(server.base() + "/loop", open); });
    CHECK(what.find("too many redirects") != std::string::npos);
    // The content-type gate still applies after the hops.
    const http::Limits textOnly{1 << 20, std::chrono::milliseconds(10000), [](std::string_view t) { return t.starts_with("text/"); },
                                testPublic};
    what = throws<std::runtime_error>([&] { http::getLimited(server.base() + "/chain/2", textOnly); });
    CHECK(!what.empty() && what.find("WRONG TYPE") == std::string::npos);
}

void testPodcasts(Server& server, const fs::path& dir) {
    std::printf("[podcasts: feeds, enclosures and downloads without allowLocal]\n");
    podcast::Client client;
    client.setUserAgent("ShadeTube-test");
    client.setPublicUrlCheck(testPublic);
    const int hits = server.secretHits();

    // A feed URL that redirects into the local network.
    std::string what = throws<podcast::PodcastError>([&] { client.feed(server.base() + "/to-local", true, false); });
    CHECK(what.find("local network") != std::string::npos);
    // An enclosure that does (resolveMedia used to follow it and look at where it landed afterwards).
    what = throws<podcast::PodcastError>([&] { client.resolveMedia(server.base() + "/to-local", false); });
    CHECK(what.find("redirected to the local network") != std::string::npos);
    what = throws<podcast::PodcastError>([&] { client.resolveMedia(server.localBase() + "/secret", false); });
    CHECK(what.find("local network") != std::string::npos);
    const std::atomic<bool> cancel{false};
    what = throws<podcast::PodcastError>([&] { client.download(server.base() + "/to-local", dir / "ep.mp3", false, {}, cancel); });
    CHECK(what.find("local network") != std::string::npos);
    CHECK(server.secretHits() == hits);
    CHECK(!fs::exists(dir / "ep.mp3"));

    // Allowed hops are followed as before.
    const auto media = client.resolveMedia(server.base() + "/audio-hop", false);
    CHECK(media.url == server.base() + "/audio" && media.length == 64 && media.mimeType == "audio/mpeg");
    const int64_t size = client.download(server.base() + "/audio-hop", dir / "ep.mp3", false, {}, cancel);
    CHECK(size == 64 && fs::exists(dir / "ep.mp3") && fs::file_size(dir / "ep.mp3") == 64);

    // allowLocal (a feed the user added from this machine / network) may go there.
    const auto local = client.resolveMedia(server.localBase() + "/audio", true);
    CHECK(local.length == 64);
}

void testLive() {
    std::printf("[live: names that resolve into the local network, a public redirect into it]\n");
    // A public DNS name that points at 127.0.0.1: the name check alone (isLocalUrl(url, false)) let it through.
    CHECK(!http::isLocalUrl("http://127.0.0.1.nip.io/x", false));
    CHECK(!http::publicUrl("http://127.0.0.1.nip.io/x"));
    // A public redirector sending to a loopback address: refused at the hop (needs the service to be up).
    try {
        http::getLimited("https://httpbin.org/redirect-to?url=http%3A%2F%2F127.0.0.1%2Fsecret",
                         {65536, std::chrono::milliseconds(15000), {}, http::publicUrl});
        CHECK(!"followed into 127.0.0.1");
    } catch (const http::RefusedUrl& e) {
        std::printf("  refused: %s\n", e.what());
    } catch (const std::exception& e) {
        std::printf("  (httpbin.org not reachable: %s)\n", e.what());
    }
}

// One-way for the process: the last test.
void testCancelAll(Server& server) {
    std::printf("[cancelAll: reads stop, writes go on]\n");
    using Clock = std::chrono::steady_clock;
    using YoutubeExplode::Exceptions::OperationCanceledException;
    const http::Limits open{1 << 20, std::chrono::milliseconds(30000), {}, {}};

    // A read under way (10 s of drip) ends soon after cancelAll.
    std::string what;
    Clock::duration took{};
    std::thread reader([&] {
        const auto start = Clock::now();
        what = throws<OperationCanceledException>([&] { http::getLimited(server.base() + "/drip", open); });
        took = Clock::now() - start;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    http::cancelAll();
    reader.join();
    CHECK(!what.empty() && what.find("WRONG TYPE") == std::string::npos);
    CHECK(took < std::chrono::seconds(3));
    std::printf("  the read under way ended after %lld ms\n",
                static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(took).count()));

    // New reads fail at once, before anything is sent.
    std::this_thread::sleep_for(std::chrono::milliseconds(300));   // the drip connection is gone
    const int before = server.requests();
    what = throws<OperationCanceledException>([&] { http::getLimited(server.base() + "/chain/0", open); });
    CHECK(!what.empty() && what.find("WRONG TYPE") == std::string::npos);
    what = throws<OperationCanceledException>([&] { http::get(server.base() + "/chain/0"); });
    CHECK(!what.empty() && what.find("WRONG TYPE") == std::string::npos);
    CHECK(server.requests() == before);

    // A name is no longer looked up (as local: nothing is sent); literals are still read.
    const auto start = Clock::now();
    CHECK(http::isLocalHost("cancelled-lookup.example.com"));
    CHECK(!http::publicUrl("https://cancelled-lookup.example.com/x.png"));
    CHECK(Clock::now() - start < std::chrono::milliseconds(500));
    CHECK(http::isLocalHost("127.0.0.1"));
    CHECK(!http::isLocalHost("8.8.8.8"));

    // A request that sends something still goes.
    http::HttpRequest post;
    post.method = "POST";
    post.url = server.base() + "/post";
    post.body = "x";
    try {
        const auto r = http::send(post);
        CHECK(r.statusCode == 200 && r.body == "posted");
    } catch (const std::exception& e) {
        std::printf("  POST failed: %s\n", e.what());
        CHECK(false);
    }
}

} // namespace

int main(int argc, char** argv) {
    st::testenv::utf8Console();
    const bool live = argc > 1 && std::string(argv[1]) == "live";
    const fs::path dir = fs::temp_directory_path() / std::format("network_test-{}", st::testenv::pid());
    fs::create_directories(dir);
    Server server;
    if (!server.start()) {
        std::printf("could not start the local server\n");
        return 1;
    }
    testResolveUrl();
    testPublicUrl();
    testGetLimited(server);
    testPodcasts(server, dir);
    if (live) testLive();
    testCancelAll(server);
    server.stop();
    std::error_code ec;
    fs::remove_all(dir, ec);
    std::printf(g_failures ? "%d FAILED\n" : "all passed\n", g_failures);
    return g_failures ? 1 : 0;
}
