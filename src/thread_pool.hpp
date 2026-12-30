#pragma once
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <mutex>
#include <queue>
#include <thread>
#include <vector>

// A fixed number of workers taking jobs from a bounded queue.
// When the queue is full, submit() refuses the job, so overload can't exhaust memory.
class ThreadPool {
public:
    ThreadPool(std::size_t workers, std::size_t max_queue);
    ~ThreadPool();
    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;

    bool submit(std::function<void()> job);
    void shutdown();  // finishes queued jobs, then joins the workers

private:
    void run();

    std::mutex mutex_;
    std::condition_variable ready_;
    std::queue<std::function<void()>> jobs_;
    std::vector<std::thread> workers_;
    std::size_t max_queue_;
    bool stopping_ = false;
};
