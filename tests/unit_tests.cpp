#include <atomic>
#include <future>
#include <iostream>
#include <thread>

#include "../src/http.hpp"
#include "../src/lru_cache.hpp"
#include "../src/thread_pool.hpp"

static int failures = 0, checks = 0;
#define CHECK(x) do { ++checks; if (!(x)) { ++failures; std::cerr << __LINE__ << ": " << #x << '\n'; } } while (0)

using namespace std::chrono_literals;
static LruCache::Value text(const std::string& s) { return std::make_shared<const std::string>(s); }

static void cache_tests() {
    LruCache c(30, 20);
    CHECK(c.put("a", text("123456789"), 60s));  // 10 bytes each, with the key
    CHECK(c.put("b", text("123456789"), 60s));
    CHECK(c.put("c", text("123456789"), 60s));
    CHECK(c.get("a"));                          // a is now the most recent, so b goes first
    CHECK(c.put("d", text("123456789"), 60s));
    CHECK(!c.get("b") && c.get("a") && c.get("c") && c.get("d"));
    CHECK(c.bytes() == 30 && c.size() == 3);
    CHECK(!c.put("big", text(std::string(50, 'x')), 60s));
    CHECK(c.put("a", text("1"), 60s) && *c.get("a") == "1" && c.bytes() == 22);
    CHECK(!c.put("z", text("1"), 0s));

    LruCache t(100, 100);
    t.put("k", text("v"), 1s);
    CHECK(t.get("k"));
    std::this_thread::sleep_for(1100ms);
    CHECK(!t.get("k") && t.bytes() == 0);

    LruCache e(10, 10);
    e.put("k", text("old"), 60s);
    auto held = e.get("k");
    e.put("m", text("123456789"), 60s);
    CHECK(!e.get("k") && *held == "old");  // evicted, but still safe to use

    LruCache s(2000, 100);
    std::vector<std::thread> threads;
    for (int i = 0; i < 8; ++i)
        threads.emplace_back([&s, i] {
            for (int j = 0; j < 20000; ++j) {
                const std::string key = std::to_string((i * 31 + j) % 200);
                if (auto v = s.get(key)) { if (*v != "v" + key) std::abort(); }
                else s.put(key, text("v" + key), 60s);
            }
        });
    for (auto& th : threads) th.join();
    CHECK(s.bytes() <= 2000);
}

static void pool_tests() {
    std::atomic<int> done{0};
    {
        ThreadPool p(4, 1000);
        for (int i = 0; i < 1000; ++i) while (!p.submit([&] { ++done; })) std::this_thread::yield();
        p.submit([] { throw std::runtime_error("expected in this test"); });
    }
    CHECK(done == 1000);

    ThreadPool p(1, 1);
    std::promise<void> gate, begun;
    auto opened = gate.get_future().share();
    CHECK(p.submit([&, opened] { begun.set_value(); opened.wait(); }));
    begun.get_future().wait();
    CHECK(p.submit([] {}));
    CHECK(!p.submit([] {}));  // queue full
    gate.set_value();
    p.shutdown();
    CHECK(!p.submit([] {}));
}

static int error_of(const std::string& s) { return http::parse_request(s).error; }

static void http_tests() {
    auto r = http::parse_request("GET http://Example.com:8080/a?b=1 HTTP/1.1\r\nAccept: x\r\nConnection: X-Hop\r\nX-Hop: 1\r\nProxy-Authorization: s\r\n\r\n").request;
    CHECK(r && r->host == "Example.com" && r->port == "8080" && r->path == "/a?b=1");
    const std::string out = http::to_origin(*r);
    CHECK(out.rfind("GET /a?b=1 HTTP/1.1\r\nHost: Example.com:8080\r\n", 0) == 0);
    CHECK(out.find("X-Hop") == std::string::npos && out.find("Proxy-Auth") == std::string::npos && out.find("Accept: x") != std::string::npos);
    CHECK(http::cache_key(*r) == "example.com:8080/a?b=1");
    CHECK(http::parse_request("GET http://h HTTP/1.1\r\n\r\n").request->path == "/");
    CHECK(http::parse_request("GET http://h?q HTTP/1.1\r\n\r\n").request->path == "/?q");
    CHECK(http::parse_request("CONNECT h:443 HTTP/1.1\r\n\r\n").request->port == "443");
    CHECK(http::parse_request("GET http://[::1]:81/ HTTP/1.1\r\n\r\n").request->host == "::1");
    CHECK(error_of("GET\r\n\r\n") == 400);
    CHECK(error_of("GET / HTTP/1.1\r\n\r\n") == 400);
    CHECK(error_of("GET http://h/ HTTP/2\r\n\r\n") == 505);
    CHECK(error_of("GET http://h:99999/ HTTP/1.1\r\n\r\n") == 400);
    CHECK(error_of("GET http://h/ HTTP/1.1\r\nBad : 1\r\n\r\n") == 400);
    CHECK(error_of("POST http://h/ HTTP/1.1\r\nContent-Length: 1\r\nContent-Length: 2\r\n\r\n") == 400);
    CHECK(error_of("POST http://h/ HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n") == 501);

    auto cacheable = [](const std::string& h) { return http::request_allows_cache(*http::parse_request("GET http://h/ HTTP/1.1\r\n" + h + "\r\n").request); };
    CHECK(cacheable("") && !cacheable("Cookie: a\r\n") && !cacheable("Authorization: a\r\n") && !cacheable("Range: bytes=0-1\r\n") && !cacheable("If-None-Match: x\r\n"));

    auto ttl = [](const std::string& h) { return http::cache_ttl("HTTP/1.1 200 OK\r\n" + h + "\r\n").count(); };
    CHECK(ttl("") == 60 && ttl("Cache-Control: public, max-age=5\r\n") == 5 && ttl("Cache-Control: max-age=5, s-maxage=9\r\n") == 9);
    CHECK(ttl("Cache-Control: no-store\r\n") == 0 && ttl("Cache-Control: private\r\n") == 0 && ttl("Set-Cookie: a\r\n") == 0 && ttl("Vary: Accept\r\n") == 0);
    CHECK(http::cache_ttl("HTTP/1.1 404 Not Found\r\n\r\n").count() == 0 && http::cache_ttl("").count() == 0);
    CHECK(http::is_complete("HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nhi") && !http::is_complete("HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\nhi"));
}

int main() {
    cache_tests();
    pool_tests();
    http_tests();
    std::cout << checks - failures << " of " << checks << " checks passed\n";
    return failures != 0;
}
