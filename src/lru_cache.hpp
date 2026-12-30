#pragma once
#include <chrono>
#include <cstddef>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

// Thread-safe LRU cache limited by total bytes. get() and put() are O(1) on average:
// the hash map finds an entry, and the list keeps entries ordered by last use.
class LruCache {
public:
    using Clock = std::chrono::steady_clock;
    using Value = std::shared_ptr<const std::string>;

    LruCache(std::size_t max_bytes, std::size_t max_entry_bytes);

    // Returns nullptr on a miss. The shared_ptr keeps the data alive while a client is still
    // being sent it, even if another thread evicts the entry, so no lock is held during I/O.
    Value get(const std::string& key);
    bool put(const std::string& key, Value value, std::chrono::seconds ttl);

    std::size_t bytes() const;
    std::size_t size() const;
    std::size_t max_entry_bytes() const { return max_entry_bytes_; }

private:
    struct Entry {
        std::string key;
        Value value;
        Clock::time_point expires;
    };
    using List = std::list<Entry>;

    static std::size_t cost(const Entry& e) { return e.key.size() + e.value->size(); }
    void erase(List::iterator it);  // caller holds mutex_

    mutable std::mutex mutex_;
    List entries_;  // most recently used first
    std::unordered_map<std::string, List::iterator> index_;
    std::size_t bytes_ = 0;
    const std::size_t max_bytes_;
    const std::size_t max_entry_bytes_;
};
