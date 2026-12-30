#include "thread_pool.hpp"

#include <exception>
#include <iostream>

ThreadPool::ThreadPool(std::size_t workers, std::size_t max_queue) : max_queue_(max_queue) {
    for (std::size_t i = 0; i < workers; ++i) workers_.emplace_back([this] { run(); });
}

ThreadPool::~ThreadPool() { shutdown(); }

bool ThreadPool::submit(std::function<void()> job) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_ || jobs_.size() >= max_queue_) return false;
        jobs_.push(std::move(job));
    }
    ready_.notify_one();
    return true;
}

void ThreadPool::shutdown() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
    }
    ready_.notify_all();
    for (auto& worker : workers_)
        if (worker.joinable()) worker.join();
}

void ThreadPool::run() {
    for (;;) {
        std::function<void()> job;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            ready_.wait(lock, [this] { return stopping_ || !jobs_.empty(); });
            if (jobs_.empty()) return;  // stopping, and nothing left to do
            job = std::move(jobs_.front());
            jobs_.pop();
        }
        try {
            job();
        } catch (const std::exception& e) {
            std::cerr << "worker error: " << e.what() << '\n';
        }
    }
}
