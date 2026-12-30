// Load test: a local origin that takes a fixed time to answer, and many clients asking the proxy for it.
// Usage: load_test <proxy port> <clients> <requests> <origin delay ms> <distinct pages> [body bytes]
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

#include "../src/thread_pool.hpp"

static sockaddr_in local(int port) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(static_cast<std::uint16_t>(port));
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return a;
}

static bool send_all(int fd, const std::string& s) {
    for (std::size_t sent = 0; sent < s.size();) {
        const ssize_t n = ::send(fd, s.data() + sent, s.size() - sent, MSG_NOSIGNAL);
        if (n <= 0) return false;
        sent += static_cast<std::size_t>(n);
    }
    return true;
}

int main(int argc, char** argv) {
    if (argc < 6) {
        std::fprintf(stderr, "Usage: load_test <proxy port> <clients> <requests> <delay ms> <pages> [body bytes]\n");
        return 2;
    }
    const int proxy_port = std::atoi(argv[1]), clients = std::atoi(argv[2]), total = std::atoi(argv[3]);
    const int delay = std::atoi(argv[4]), pages = std::atoi(argv[5]);
    const std::string body(argc > 6 ? std::atoi(argv[6]) : 10240, 'x');
    const std::string reply = "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(body.size()) +
                              "\r\nConnection: close\r\n\r\n" + body;

    const int listener = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in address = local(0);
    ::bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof address);
    ::listen(listener, SOMAXCONN);
    socklen_t length = sizeof address;
    getsockname(listener, reinterpret_cast<sockaddr*>(&address), &length);
    const int origin_port = ntohs(address.sin_port);

    ThreadPool origin(static_cast<std::size_t>(clients) + 16, 100000);
    std::thread acceptor([&] {
        for (;;) {
            const int fd = ::accept(listener, nullptr, nullptr);
            if (fd < 0) return;
            origin.submit([&, fd] {
                char buffer[4096];
                if (::recv(fd, buffer, sizeof buffer, 0) > 0) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(delay));
                    send_all(fd, reply);
                }
                ::close(fd);
            });
        }
    });

    using Clock = std::chrono::steady_clock;
    std::atomic<int> next{0}, failed{0};
    std::vector<std::vector<double>> times(static_cast<std::size_t>(clients));
    std::vector<std::thread> threads;
    const auto begin = Clock::now();
    for (int c = 0; c < clients; ++c)
        threads.emplace_back([&, c] {
            for (int i; (i = next++) < total;) {
                const auto start = Clock::now();
                const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
                const sockaddr_in to = local(proxy_port);
                std::size_t received = 0;
                if (::connect(fd, reinterpret_cast<const sockaddr*>(&to), sizeof to) == 0 &&
                    send_all(fd, "GET http://127.0.0.1:" + std::to_string(origin_port) + "/" +
                                     std::to_string(i % pages) + " HTTP/1.1\r\nHost: x\r\n\r\n")) {
                    char buffer[16384];
                    for (ssize_t n; (n = ::recv(fd, buffer, sizeof buffer, 0)) > 0;) received += static_cast<std::size_t>(n);
                }
                ::close(fd);
                if (received != reply.size()) ++failed;
                times[static_cast<std::size_t>(c)].push_back(std::chrono::duration<double, std::milli>(Clock::now() - start).count());
            }
        });
    for (auto& t : threads) t.join();
    const double seconds = std::chrono::duration<double>(Clock::now() - begin).count();
    ::shutdown(listener, SHUT_RDWR);
    acceptor.join();
    ::close(listener);

    std::vector<double> all;
    for (auto& t : times) all.insert(all.end(), t.begin(), t.end());
    std::sort(all.begin(), all.end());
    std::printf("%8.0f req/s   p50 %6.2f ms   p99 %6.2f ms   failed %d\n", total / seconds,
                all[all.size() / 2], all[all.size() * 99 / 100], failed.load());
    return failed != 0;
}
