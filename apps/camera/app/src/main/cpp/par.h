// Shared worker pool for the native processing (burst merge, frame interpolation): threads are created once
// instead of on every parallel loop (hundreds per picture). One loop runs at a time (a mutex): callers on other
// threads wait their turn. A loop body must not start another parallelFor.
#pragma once

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace xp {

class WorkerPool {
public:
    static WorkerPool& get() {
        static WorkerPool pool;
        return pool;
    }

    void run(int n, const std::function<void(int)>& fn) {
        if (n <= 0) return;
        std::lock_guard<std::mutex> one(runMutex_);
        if (n == 1 || workers_.empty()) {
            for (int i = 0; i < n; ++i) fn(i);
            return;
        }
        {
            std::lock_guard<std::mutex> lk(m_);
            fn_ = &fn;
            n_ = n;
            next_.store(0);
            active_ = int(workers_.size());
            ++gen_;
        }
        cv_.notify_all();
        work();
        std::unique_lock<std::mutex> lk(m_);
        done_.wait(lk, [&] { return active_ == 0; });
        fn_ = nullptr;
    }

private:
    WorkerPool() {
        const int k = std::min<int>(std::max(1u, std::thread::hardware_concurrency()), 8) - 1;
        for (int i = 0; i < k; ++i) workers_.emplace_back([this] { loop(); });
    }
    ~WorkerPool() {
        {
            std::lock_guard<std::mutex> lk(m_);
            stop_ = true;
        }
        cv_.notify_all();
        for (auto& t : workers_) t.join();
    }

    void work() {
        for (int i = next_++; i < n_; i = next_++) (*fn_)(i);
    }

    void loop() {
        uint64_t seen = 0;
        std::unique_lock<std::mutex> lk(m_);
        while (true) {
            cv_.wait(lk, [&] { return stop_ || gen_ != seen; });
            if (stop_) return;
            seen = gen_;
            lk.unlock();
            work();
            lk.lock();
            if (--active_ == 0) done_.notify_one();
        }
    }

    std::vector<std::thread> workers_;
    std::mutex runMutex_, m_;
    std::condition_variable cv_, done_;
    const std::function<void(int)>* fn_ = nullptr;
    std::atomic<int> next_{0};
    int n_ = 0, active_ = 0;
    uint64_t gen_ = 0;
    bool stop_ = false;
};

template <class F>
void parallelFor(int n, F&& fn) {
    const std::function<void(int)> f = std::forward<F>(fn);
    WorkerPool::get().run(n, f);
}

} // namespace xp
