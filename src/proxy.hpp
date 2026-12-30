#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>

#include "http.hpp"
#include "lru_cache.hpp"
#include "thread_pool.hpp"

struct Config {
    std::string address = "127.0.0.1";  // local only, so it isn't an open proxy by accident
    std::uint16_t port = 8080;
    std::size_t threads = 16;
    std::size_t queue = 256;
    std::size_t cache_mb = 64;  // 0 turns the cache off
    int timeout_seconds = 15;
};

class Proxy {
public:
    explicit Proxy(const Config& config);
    ~Proxy();

    void run(const std::atomic<bool>& stop);  // blocks until stop becomes true
    std::uint16_t port() const { return port_; }
    std::string stats() const;

private:
    void handle(int client);
    void forward(int client, const http::Request& request, const std::string& body_start);
    void tunnel(int client, const http::Request& request, const std::string& early);

    Config config_;
    LruCache cache_;
    ThreadPool pool_;
    int listener_ = -1;
    std::uint16_t port_ = 0;
    std::atomic<std::uint64_t> requests_{0}, hits_{0}, misses_{0}, rejected_{0};
};
