# Caching Proxy Server

A multithreaded HTTP/HTTPS forward proxy in C++17, written with POSIX sockets and no external libraries.

- **Thread pool** with a bounded queue. When it is full, new clients get `503` instead of using up memory.
- **LRU cache** with O(1) average lookups, a byte limit and expiry times.
- **HTTPS** through `CONNECT` tunnels, which are passed on without being read.
- **Cache rules** that follow `Cache-Control`, and never store private, partial or cut-off responses.

## Build and run

Needs Linux, CMake 3.14 or later, a C++17 compiler and Python 3 (for the tests).

```bash
cmake -S . -B build
cmake --build build
./build/proxy --port 8080
```

In another terminal, run the first command twice. The second answer comes from the cache.

```bash
curl -x http://127.0.0.1:8080 http://example.com/
curl -x http://127.0.0.1:8080 https://example.com/
```

Press Ctrl+C to stop the proxy and print its totals.

| Option | Default | Meaning |
| --- | --- | --- |
| `--port` | 8080 | Port to listen on. 0 picks a free one |
| `--threads` | 16 | Requests handled at the same time |
| `--queue` | 256 | Clients that may wait for a thread |
| `--cache-mb` | 64 | Cache size. 0 turns the cache off |
| `--timeout` | 15 | Seconds to wait for a slow client or server |
| `--address` | 127.0.0.1 | Address to listen on. There is no login, so don't expose it to the internet |

## How it works

```mermaid
flowchart LR
    Client --> Accept["Accept loop"]
    Accept -->|queue full| Busy["503"]
    Accept --> Queue["Bounded queue"] --> Worker["Worker thread"]
    Worker -->|CONNECT| Tunnel["Copy bytes both ways"]
    Worker -->|HTTP| Cache{"In the cache?"}
    Cache -->|yes| Client
    Cache -->|no| Origin["Origin server"] --> Client
```

| File | Purpose |
| --- | --- |
| `src/thread_pool` | Workers, queue, mutex and condition variable |
| `src/lru_cache` | Hash map plus linked list, behind one mutex |
| `src/http` | Parsing requests, rewriting headers, and deciding what may be cached |
| `src/proxy` | Sockets, forwarding, tunnels and shutdown |

## Design choices

- **A pool instead of a thread per client.** Threads are created once, and a burst of clients can't create thousands of them.
- **Map plus list.** The map finds an entry. The list keeps entries in order of use, so the oldest is always at the end.
- **No lock while sending.** The cache returns a `shared_ptr`. A slow client can't block others, and an entry removed by another thread stays valid until it has been sent.
- **Streaming.** Each piece goes to the client as it arrives, so large files don't have to fit in memory.
- **Refusing cleanly.** Closing a socket with unread data sends a reset, and the client can lose the `503`. The proxy stops sending, then waits up to a second for the client to close.

## Results

`bench/run.sh`, with 64 clients asking for 100 pages of 10 KB, and an origin that takes 20 ms to answer. Everything ran on one 2-core Linux machine. These are the medians of three runs.

| Setup | Requests per second | Median time | 99th percentile |
| --- | --- | --- | --- |
| 1 thread, no cache | 49 | 1,314.94 ms | 1,319.31 ms |
| 16 threads, no cache | 770 | 82.73 ms | 85.74 ms |
| 64 threads, no cache | 3,059 | 20.62 ms | 23.38 ms |
| 64 threads, 64 MB cache | 33,371 | 1.75 ms | 3.63 ms |

More threads help here because each one mostly waits for the origin. The cache result is a best case, since nearly every request is a hit.

## Tests

```bash
cd build && ctest --output-on-failure
```

The unit tests cover the cache, the pool and the parser. The integration tests run the real program against a local server, with parallel clients, overload, cut-off responses and large bodies. Both also pass with ThreadSanitizer (`-DTSAN=ON`) and AddressSanitizer (`-DASAN=ON`).

## Limits

- Each connection carries one request. There is no keep-alive.
- A tunnel uses a thread until it closes, so `--threads` also limits open HTTPS connections. An event loop with `epoll` would remove this limit.
- Chunked uploads are refused with `501`.
- Responses with `Vary` or `Expires` are not cached, and stored ones are not revalidated.
- If many clients miss on the same page at once, each one goes to the origin.

## Credits

Written with the help of Claude (Anthropic).
