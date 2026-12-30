#include "proxy.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <utility>
#include <vector>

namespace {

constexpr std::size_t kMaxHead = 64 * 1024;
constexpr std::size_t kMaxCachedResponse = 8 * 1024 * 1024;
constexpr std::size_t kMaxRefused = 256;

// Closes the socket on every path out of a function.
class Socket {
public:
    explicit Socket(int fd = -1) : fd_(fd) {}
    ~Socket() { if (fd_ >= 0) ::close(fd_); }
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    int get() const { return fd_; }
    int release() { return std::exchange(fd_, -1); }

private:
    int fd_;
};

void set_timeouts(int fd, int seconds) {
    timeval tv{seconds, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
}

bool send_all(int fd, const char* data, std::size_t size) {
    while (size > 0) {
        const ssize_t n = ::send(fd, data, size, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        data += n;
        size -= static_cast<std::size_t>(n);
    }
    return true;
}

bool send_all(int fd, const std::string& s) { return send_all(fd, s.data(), s.size()); }

ssize_t receive(int fd, char* buffer, std::size_t size) {
    ssize_t n;
    do n = ::recv(fd, buffer, size, 0);
    while (n < 0 && errno == EINTR);
    return n;
}

// Sends an error and closes cleanly. Closing a socket that still has unread data makes the kernel
// send a reset, and the client could lose the reply. So say "done sending" and read what is left.
void refuse(int fd, int status) {
    if (!send_all(fd, http::error_response(status))) return;
    ::shutdown(fd, SHUT_WR);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    char buffer[8192];
    while (std::chrono::steady_clock::now() < deadline) {
        pollfd p{fd, POLLIN, 0};
        if (poll(&p, 1, 200) <= 0 || receive(fd, buffer, sizeof buffer) <= 0) return;
    }
}

// Tries each address of the host, with a time limit on each connection attempt.
int connect_to(const std::string& host, const std::string& port, int timeout_seconds) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* list = nullptr;
    if (getaddrinfo(host.c_str(), port.c_str(), &hints, &list) != 0) return -1;
    std::unique_ptr<addrinfo, decltype(&freeaddrinfo)> guard(list, freeaddrinfo);

    for (auto* a = list; a; a = a->ai_next) {
        Socket s(::socket(a->ai_family, a->ai_socktype | SOCK_CLOEXEC, a->ai_protocol));
        if (s.get() < 0) continue;
        const int flags = fcntl(s.get(), F_GETFL, 0);
        fcntl(s.get(), F_SETFL, flags | O_NONBLOCK);
        if (::connect(s.get(), a->ai_addr, a->ai_addrlen) != 0) {
            if (errno != EINPROGRESS) continue;
            pollfd p{s.get(), POLLOUT, 0};
            int error = 0;
            socklen_t len = sizeof error;
            if (poll(&p, 1, timeout_seconds * 1000) <= 0) continue;
            if (getsockopt(s.get(), SOL_SOCKET, SO_ERROR, &error, &len) != 0 || error != 0) continue;
        }
        fcntl(s.get(), F_SETFL, flags);
        set_timeouts(s.get(), timeout_seconds);
        const int one = 1;
        setsockopt(s.get(), IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        return s.release();
    }
    return -1;
}

}  // namespace

Proxy::Proxy(const Config& config)
    : config_(config),
      cache_(config.cache_mb * 1024 * 1024, kMaxCachedResponse),
      pool_(config.threads, config.queue) {
    Socket s(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
    if (s.get() < 0) throw std::runtime_error("cannot create a socket");
    const int one = 1;
    setsockopt(s.get(), SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(config.port);
    if (inet_pton(AF_INET, config.address.c_str(), &addr.sin_addr) != 1)
        throw std::runtime_error("invalid address: " + config.address);
    if (::bind(s.get(), reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0 || ::listen(s.get(), SOMAXCONN) != 0)
        throw std::runtime_error("cannot listen on port " + std::to_string(config.port) + ": " + std::strerror(errno));
    socklen_t len = sizeof addr;
    getsockname(s.get(), reinterpret_cast<sockaddr*>(&addr), &len);
    port_ = ntohs(addr.sin_port);
    listener_ = s.release();
}

Proxy::~Proxy() {
    pool_.shutdown();
    if (listener_ >= 0) ::close(listener_);
}

void Proxy::run(const std::atomic<bool>& stop) {
    using Clock = std::chrono::steady_clock;
    std::vector<std::pair<int, Clock::time_point>> refused;  // told 503, waiting for them to close
    auto finished = [](const std::pair<int, Clock::time_point>& r) {
        char buffer[8192];
        const ssize_t n = ::recv(r.first, buffer, sizeof buffer, MSG_DONTWAIT);
        const bool waiting = n > 0 || (n < 0 && (errno == EAGAIN || errno == EINTR));
        if (waiting && Clock::now() < r.second) return false;
        ::close(r.first);
        return true;
    };

    while (!stop) {
        refused.erase(std::remove_if(refused.begin(), refused.end(), finished), refused.end());
        pollfd p{listener_, POLLIN, 0};
        if (poll(&p, 1, refused.empty() ? 200 : 20) <= 0) continue;
        const int client = ::accept4(listener_, nullptr, nullptr, SOCK_CLOEXEC);
        if (client < 0) {
            if (errno == EMFILE || errno == ENFILE) usleep(10000);  // out of descriptors: let some close
            continue;
        }
        set_timeouts(client, config_.timeout_seconds);
        if (!pool_.submit([this, client] { handle(client); })) {
            ++rejected_;
            // The accept loop must never wait for one client, so these are closed later.
            const std::string reply = http::error_response(503);
            ::send(client, reply.data(), reply.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
            ::shutdown(client, SHUT_WR);
            if (refused.size() < kMaxRefused) refused.push_back({client, Clock::now() + std::chrono::seconds(1)});
            else ::close(client);
        }
    }
    for (const auto& r : refused) ::close(r.first);
    pool_.shutdown();
}

void Proxy::handle(int fd) {
    Socket client(fd);
    ++requests_;

    std::string data;
    char buffer[8192];
    std::size_t end;
    while ((end = data.find("\r\n\r\n")) == std::string::npos) {
        if (data.size() > kMaxHead) {
            refuse(fd, 431);
            return;
        }
        const ssize_t n = receive(fd, buffer, sizeof buffer);
        if (n == 0) return;
        if (n < 0) {
            refuse(fd, 408);
            return;
        }
        data.append(buffer, static_cast<std::size_t>(n));
    }

    const auto parsed = http::parse_request(data.substr(0, end + 4));
    if (!parsed.request) {
        refuse(fd, parsed.error);
        return;
    }
    const std::string rest = data.substr(end + 4);
    if (parsed.request->method == "CONNECT")
        tunnel(fd, *parsed.request, rest);
    else
        forward(fd, *parsed.request, rest);
}

void Proxy::forward(int client, const http::Request& request, const std::string& body_start) {
    const bool may_cache = config_.cache_mb > 0 && http::request_allows_cache(request);
    const std::string key = http::cache_key(request);
    if (may_cache) {
        if (const auto cached = cache_.get(key)) {
            ++hits_;
            send_all(client, *cached);
            return;
        }
        ++misses_;
    }

    Socket origin(connect_to(request.host, request.port, config_.timeout_seconds));
    if (origin.get() < 0) {
        refuse(client, 502);
        return;
    }

    char buffer[16384];
    std::size_t sent = std::min(body_start.size(), request.content_length);
    bool ok = send_all(origin.get(), http::to_origin(request)) && send_all(origin.get(), body_start.data(), sent);
    while (ok && sent < request.content_length) {
        const ssize_t n = receive(client, buffer, std::min(sizeof buffer, request.content_length - sent));
        if (n <= 0) return;
        ok = send_all(origin.get(), buffer, static_cast<std::size_t>(n));
        sent += static_cast<std::size_t>(n);
    }
    if (!ok) {
        refuse(client, 502);
        return;
    }

    // Send each piece on as it arrives, and keep a copy while it could still be cached.
    std::string copy;
    bool keep = may_cache;
    bool started = false;
    ssize_t n;
    while ((n = receive(origin.get(), buffer, sizeof buffer)) > 0) {
        started = true;
        if (!send_all(client, buffer, static_cast<std::size_t>(n))) return;
        if (keep && copy.size() + static_cast<std::size_t>(n) > cache_.max_entry_bytes()) {
            keep = false;
            std::string().swap(copy);
        }
        if (keep) copy.append(buffer, static_cast<std::size_t>(n));
    }
    if (!started) {
        refuse(client, n < 0 ? 504 : 502);
        return;
    }
    if (keep && n == 0 && http::is_complete(copy)) {
        const auto ttl = http::cache_ttl(copy);
        if (ttl.count() > 0) cache_.put(key, std::make_shared<const std::string>(std::move(copy)), ttl);
    }
}

void Proxy::tunnel(int client, const http::Request& request, const std::string& early) {
    if (request.port != "443") {  // stops the proxy being used to reach mail servers and the like
        refuse(client, 403);
        return;
    }
    Socket origin(connect_to(request.host, request.port, config_.timeout_seconds));
    if (origin.get() < 0) {
        refuse(client, 502);
        return;
    }
    if (!send_all(client, "HTTP/1.1 200 Connection Established\r\n\r\n") || !send_all(origin.get(), early)) return;

    // The bytes are encrypted, so they are copied both ways without being read or cached.
    pollfd fds[2] = {{client, POLLIN, 0}, {origin.get(), POLLIN, 0}};
    char buffer[16384];
    int open = 2;
    while (open > 0) {
        if (poll(fds, 2, config_.timeout_seconds * 1000) <= 0) return;
        for (int i = 0; i < 2; ++i) {
            if (fds[i].fd < 0 || !(fds[i].revents & (POLLIN | POLLHUP | POLLERR))) continue;
            const int from = i == 0 ? client : origin.get();
            const int to = i == 0 ? origin.get() : client;
            const ssize_t n = receive(from, buffer, sizeof buffer);
            if (n < 0) return;
            if (n == 0) {  // this side is done sending, but the other may still have data
                ::shutdown(to, SHUT_WR);
                fds[i].fd = -1;
                --open;
            } else if (!send_all(to, buffer, static_cast<std::size_t>(n))) {
                return;
            }
        }
    }
}

std::string Proxy::stats() const {
    return "requests=" + std::to_string(requests_) + " hits=" + std::to_string(hits_) + " misses=" +
           std::to_string(misses_) + " rejected=" + std::to_string(rejected_) + " cached_items=" +
           std::to_string(cache_.size()) + " cached_bytes=" + std::to_string(cache_.bytes());
}
