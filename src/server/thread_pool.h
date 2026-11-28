#pragma once

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace tarn {

// Fixed-size pool of worker threads with a bounded FIFO queue.
class ThreadPool {
public:
    ThreadPool(std::size_t threads, std::size_t max_queue);
    ~ThreadPool();
    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;

    // Returns false when the queue is full or the pool is stopping.
    bool submit(std::function<void()> task);
    // Finishes queued tasks, then joins all workers.
    void shutdown();
    std::size_t size() const { return workers_.size(); }

private:
    void run();
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<std::function<void()>> queue_;
    std::vector<std::thread> workers_;
    std::size_t max_queue_;
    bool stop_ = false;
};

}  // namespace tarn
