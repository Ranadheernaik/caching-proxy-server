#include "lru_cache.hpp"

#include <iterator>

LruCache::LruCache(std::size_t max_bytes, std::size_t max_entry_bytes)
    : max_bytes_(max_bytes), max_entry_bytes_(max_entry_bytes) {}

LruCache::Value LruCache::get(const std::string& key) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto found = index_.find(key);
    if (found == index_.end()) return nullptr;
    auto it = found->second;
    if (it->expires <= Clock::now()) {
        erase(it);
        return nullptr;
    }
    entries_.splice(entries_.begin(), entries_, it);  // move to the front without copying
    return it->value;
}

bool LruCache::put(const std::string& key, Value value, std::chrono::seconds ttl) {
    Entry entry{key, std::move(value), Clock::now() + ttl};
    const std::size_t size = cost(entry);
    if (ttl.count() <= 0 || size > max_entry_bytes_ || size > max_bytes_) return false;

    std::lock_guard<std::mutex> lock(mutex_);
    if (auto found = index_.find(key); found != index_.end()) erase(found->second);
    while (bytes_ + size > max_bytes_) erase(std::prev(entries_.end()));
    entries_.push_front(std::move(entry));
    index_[key] = entries_.begin();
    bytes_ += size;
    return true;
}

void LruCache::erase(List::iterator it) {
    bytes_ -= cost(*it);
    index_.erase(it->key);
    entries_.erase(it);
}

std::size_t LruCache::bytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return bytes_;
}

std::size_t LruCache::size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return entries_.size();
}
