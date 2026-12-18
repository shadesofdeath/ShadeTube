#include "app/Instance.h"
#include "app/MacHelpers.h"

#include "core/Dispatcher.h"
#include "core/Log.h"
#include "core/Utf.h"

#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace st::app::instance {

namespace {

std::mutex g_mutex;
Handlers g_handlers;
bool g_haveHandlers = false;
struct Queued {
    enum class Kind { Activate, OpenLink, Command } kind;
    std::wstring text;
};
std::vector<Queued> g_queued;
std::atomic<bool> g_exiting{false};

bool validIdSegment(std::string_view s) {
    if (s.empty() || std::isdigit(static_cast<unsigned char>(s.front()))) return false;
    for (unsigned char c : s) {
        if (!std::isalnum(c) && c != '_' && c != '-') return false;
    }
    return true;
}

bool validAppId(std::string_view id) {
    if (id.size() > 255) return false;
    size_t pos = 0;
    int segments = 0;
    while (pos <= id.size()) {
        const size_t dot = id.find('.', pos);
        const auto seg = id.substr(pos, dot == std::string_view::npos ? dot : dot - pos);
        if (!validIdSegment(seg)) return false;
        ++segments;
        if (dot == std::string_view::npos) break;
        pos = dot + 1;
    }
    return segments >= 2;
}

uint64_t fnv1a(std::string_view s) {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

std::string socketPath() {
    char buf[128];
    std::snprintf(buf, sizeof buf, "/tmp/shadetube-%u-%016llx.sock",
                  static_cast<unsigned>(getuid()),
                  static_cast<unsigned long long>(fnv1a(appId())));
    return buf;
}

void runOnUi(std::function<void()> fn) {
    try {
        fn();
    } catch (const std::exception& e) {
        ST_LOG_ERROR("instance", "handler threw: {}", e.what());
    }
}

void dispatchOne(const Handlers& h, Queued q) {
    switch (q.kind) {
    case Queued::Kind::Activate:
        if (h.activate) h.activate();
        break;
    case Queued::Kind::OpenLink:
        if (h.openLink) h.openLink(q.text);
        break;
    case Queued::Kind::Command:
        if (h.command) h.command(q.text);
        break;
    }
}

void enqueueOrPost(Queued q) {
    Dispatcher::post([q = std::move(q)]() mutable {
        Handlers copy;
        {
            std::lock_guard lock(g_mutex);
            if (!g_haveHandlers) {
                g_queued.push_back(std::move(q));
                return;
            }
            copy = g_handlers;
        }
        runOnUi([&] { dispatchOne(copy, std::move(q)); });
    });
}

std::atomic<bool> g_serverStop{false};
std::mutex g_serverMutex;
int g_listenFd = -1;
int g_wakeFds[2] = {-1, -1};
std::thread g_serverThread;
std::string g_boundPath;

void handleClientLine(std::string line) {
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
    if (line == "ACTIVATE") {
        deliverActivate();
    } else if (line.rfind("OPEN ", 0) == 0) {
        deliverOpenLink(toWide(line.substr(5)));
    } else if (line.rfind("CMD ", 0) == 0) {
        deliverCommand(toWide(line.substr(4)));
    } else if (line == "PING") {
        // Silent heartbeat/autostart no-op
    }
}

} // namespace

std::string appId() {
    if (const char* env = std::getenv("SHADETUBE_APP_ID"); env && validAppId(env)) return env;
    return kDefaultAppId;
}

void setHandlers(Handlers h) {
    std::vector<Queued> pending;
    Handlers copy;
    {
        std::lock_guard lock(g_mutex);
        g_handlers = std::move(h);
        g_haveHandlers = true;
        pending.swap(g_queued);
        copy = g_handlers;
    }
    if (!pending.empty()) {
        Dispatcher::post([pending = std::move(pending), copy = std::move(copy)]() mutable {
            for (auto& q : pending) runOnUi([&] { dispatchOne(copy, std::move(q)); });
        });
    }
}

void clearHandlers() {
    std::lock_guard lock(g_mutex);
    g_handlers = {};
    g_haveHandlers = false;
}

void deliverActivate() {
    if (!g_exiting) enqueueOrPost({Queued::Kind::Activate, {}});
}

void deliverOpenLink(std::wstring link) {
    if (!g_exiting) enqueueOrPost({Queued::Kind::OpenLink, std::move(link)});
}

void deliverCommand(std::wstring command) {
    if (!g_exiting) enqueueOrPost({Queued::Kind::Command, std::move(command)});
}

void beginExit() {
    g_exiting = true;
    stopServer();
}

bool exiting() { return g_exiting; }

bool tryForward(const std::wstring& openLink, const std::wstring& commandName, bool autostart) {
    const std::string path = socketPath();
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) & ~O_NONBLOCK);

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof(addr.sun_path)) {
        ::close(fd);
        return false;
    }
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return false;
    }

    std::string msg;
    if (!commandName.empty()) {
        msg = "CMD " + toUtf8(commandName) + "\n";
    } else if (!openLink.empty()) {
        msg = "OPEN " + toUtf8(openLink) + "\n";
    } else if (autostart) {
        msg = "PING\n";
    } else {
        msg = "ACTIVATE\n";
    }
    size_t sent = 0;
    while (sent < msg.size()) {
        const ssize_t w = ::send(fd, msg.data() + sent, msg.size() - sent, 0);
        if (w <= 0) {
            ::close(fd);
            return false;
        }
        sent += static_cast<size_t>(w);
    }
    pollfd pfd{fd, POLLIN, 0};
    char ack[16] = {};
    bool ok = false;
    if (poll(&pfd, 1, 1500) > 0) {
        const ssize_t r = ::recv(fd, ack, sizeof(ack) - 1, 0);
        if (r > 0) ok = true;
    }
    ::close(fd);
    return ok;
}

void startServer() {
    stopServer();
    std::lock_guard lock(g_serverMutex);
    const std::string path = socketPath();
    ::unlink(path.c_str());

    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        ST_LOG_WARN("instance", "Unix IPC socket failed: {}", std::strerror(errno));
        return;
    }
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof(addr.sun_path)) {
        ::close(fd);
        return;
    }
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        ST_LOG_WARN("instance", "Unix IPC bind failed: {}", std::strerror(errno));
        ::close(fd);
        return;
    }
    ::chmod(path.c_str(), 0600);
    if (::listen(fd, 8) != 0) {
        ST_LOG_WARN("instance", "Unix IPC listen failed: {}", std::strerror(errno));
        ::close(fd);
        ::unlink(path.c_str());
        return;
    }
    if (pipe2(g_wakeFds, O_NONBLOCK | O_CLOEXEC) != 0) {
        ::close(fd);
        ::unlink(path.c_str());
        return;
    }
    g_listenFd = fd;
    g_boundPath = path;
    g_serverStop = false;

    g_serverThread = std::thread([] {
        const int listenFd = g_listenFd;
        const int wakeRd = g_wakeFds[0];
        while (!g_serverStop.load()) {
            pollfd pfds[2] = {{listenFd, POLLIN, 0}, {wakeRd, POLLIN, 0}};
            const int rc = poll(pfds, 2, -1);
            if (rc < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (pfds[1].revents & POLLIN) break;
            if (!(pfds[0].revents & POLLIN)) continue;
            for (;;) {
                const int client = ::accept(listenFd, nullptr, nullptr);
                if (client < 0) break;
                fcntl(client, F_SETFL, fcntl(client, F_GETFL, 0) & ~O_NONBLOCK);
                std::string line;
                char buf[1024];
                pollfd cpfd{client, POLLIN, 0};
                if (poll(&cpfd, 1, 1000) > 0) {
                    const ssize_t n = ::recv(client, buf, sizeof(buf), 0);
                    if (n > 0) line.assign(buf, static_cast<size_t>(n));
                }
                const char okMsg[] = "OK\n";
                ::send(client, okMsg, sizeof(okMsg) - 1, 0);
                ::close(client);
                if (!line.empty()) handleClientLine(std::move(line));
            }
        }
    });
}

void stopServer() {
    std::lock_guard lock(g_serverMutex);
    g_serverStop = true;
    if (g_wakeFds[1] >= 0) {
        const char b = 1;
        (void)::write(g_wakeFds[1], &b, 1);
    }
    if (g_serverThread.joinable()) g_serverThread.join();
    if (g_listenFd >= 0) {
        ::close(g_listenFd);
        g_listenFd = -1;
    }
    if (!g_boundPath.empty()) {
        ::unlink(g_boundPath.c_str());
        g_boundPath.clear();
    }
    for (int& w : g_wakeFds) {
        if (w >= 0) {
            ::close(w);
            w = -1;
        }
    }
}

} // namespace st::app::instance
