#include <atomic>
#include <csignal>
#include <iostream>
#include <stdexcept>
#include <string>

#include "proxy.hpp"

namespace {
std::atomic<bool> stop{false};
static_assert(std::atomic<bool>::is_always_lock_free, "needed inside a signal handler");
void on_signal(int) { stop = true; }

long number(const std::string& text, long low, long high) {
    std::size_t used = 0;
    const long value = std::stol(text, &used);
    if (used != text.size() || value < low || value > high) throw std::out_of_range(text);
    return value;
}

int usage() {
    std::cerr << "Usage: proxy [--port N] [--threads N] [--queue N] [--cache-mb N] [--timeout N] [--address IP]\n";
    return 2;
}
}  // namespace

int main(int argc, char** argv) {
    Config config;
    try {
        for (int i = 1; i < argc; i += 2) {
            const std::string flag = argv[i];
            if (i + 1 >= argc) return usage();
            const std::string value = argv[i + 1];
            if (flag == "--port") config.port = static_cast<std::uint16_t>(number(value, 0, 65535));
            else if (flag == "--threads") config.threads = number(value, 1, 1024);
            else if (flag == "--queue") config.queue = number(value, 1, 100000);
            else if (flag == "--cache-mb") config.cache_mb = number(value, 0, 65536);
            else if (flag == "--timeout") config.timeout_seconds = static_cast<int>(number(value, 1, 3600));
            else if (flag == "--address") config.address = value;
            else return usage();
        }
    } catch (const std::logic_error&) {
        return usage();
    }

    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    try {
        Proxy proxy(config);
        std::cout << "Listening on " << config.address << ":" << proxy.port() << " with " << config.threads
                  << " threads and a " << config.cache_mb << " MB cache" << std::endl;
        proxy.run(stop);
        std::cout << proxy.stats() << std::endl;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
