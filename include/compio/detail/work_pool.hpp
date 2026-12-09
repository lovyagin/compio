#ifndef COMPIO_DETAIL_WORK_POOL_HPP_
#define COMPIO_DETAIL_WORK_POOL_HPP_

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace compio::detail {

// Runs the iterations of a loop on several threads; the calling thread takes part.
// Workers start at the first loop that has more than one iteration.
class work_pool {
public:
    explicit work_pool(unsigned threads) : threads_(threads == 0 ? 1 : threads) {}

    ~work_pool() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
        }
        start_.notify_all();
        for (auto &worker : workers_) worker.join();
    }

    work_pool(const work_pool &) = delete;
    work_pool &operator=(const work_pool &) = delete;

    unsigned threads() const { return threads_; }

    void run(size_t count, const std::function<void(size_t)> &body) {
        if (threads_ == 1 || count < 2) {
            for (size_t i = 0; i < count; ++i) body(i);
            return;
        }
        std::lock_guard<std::mutex> serial(run_mutex_);
        dispatch(count, body);
    }

    // As run, but a loop that finds the workers busy runs on the calling thread
    // instead of waiting for them.
    void try_run(size_t count, const std::function<void(size_t)> &body) {
        std::unique_lock<std::mutex> serial(run_mutex_, std::defer_lock);
        if (threads_ == 1 || count < 2 || !serial.try_lock()) {
            for (size_t i = 0; i < count; ++i) body(i);
            return;
        }
        dispatch(count, body);
    }

    // As run, but the workers start the loop while the calling thread does
    // meanwhile, and the calling thread joins the loop after that.
    void run_beside(size_t count, const std::function<void(size_t)> &body, const std::function<void()> &meanwhile) {
        if (threads_ == 1 || count == 0) {
            meanwhile();
            for (size_t i = 0; i < count; ++i) body(i);
            return;
        }
        std::lock_guard<std::mutex> serial(run_mutex_);
        dispatch(count, body, &meanwhile);
    }

private:
    // One loop. It ends when its iterations are done, not when every worker has
    // looked in: a worker that wakes later finds no iteration left, and the
    // shared pointer it holds keeps the loop alive until it leaves.
    // A throw counts its iteration as done: the caller rethrows the first one only
    // after every iteration has finished with the stack it refers to.
    struct loop {
        const std::function<void(size_t)> *body;
        size_t count;
        std::atomic<size_t> next{0};
        std::atomic<size_t> done{0};
        std::mutex error_mutex;
        std::exception_ptr error;

        void fail(std::exception_ptr e) {
            std::lock_guard<std::mutex> lock(error_mutex);
            if (!error) error = std::move(e);
        }
    };

    const unsigned threads_;
    std::vector<std::thread> workers_;
    std::mutex run_mutex_;
    std::mutex mutex_;
    std::condition_variable start_;
    std::condition_variable done_;
    std::shared_ptr<loop> current_;
    uint64_t generation_ = 0;
    bool stop_ = false;

    void dispatch(size_t count, const std::function<void(size_t)> &body,
                  const std::function<void()> *meanwhile = nullptr) {
        auto l = std::make_shared<loop>();
        l->body = &body;
        l->count = count;
        // The calling thread takes a share too, so a short loop wakes fewer workers.
        const size_t wake = std::min<size_t>(threads_ - 1, meanwhile ? count : count - 1);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (workers_.empty()) {
                for (unsigned i = 1; i < threads_; ++i) workers_.emplace_back([this] { work(); });
            }
            current_ = l;
            ++generation_;
        }
        if (wake == workers_.size()) {
            start_.notify_all();
        } else {
            for (size_t i = 0; i < wake; ++i) start_.notify_one();
        }
        if (meanwhile) {
            try {
                (*meanwhile)();
            } catch (...) {
                l->fail(std::current_exception());
            }
        }
        take(*l);
        if (l->done.load(std::memory_order_acquire) != count) {
            std::unique_lock<std::mutex> lock(mutex_);
            done_.wait(lock, [&] { return l->done.load(std::memory_order_acquire) == count; });
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (current_ == l) current_.reset();
        }
        std::lock_guard<std::mutex> lock(l->error_mutex);
        if (l->error) std::rethrow_exception(l->error);
    }

    void take(loop &l) {
        size_t finished = 0;
        for (size_t i = l.next.fetch_add(1); i < l.count; i = l.next.fetch_add(1)) {
            try {
                (*l.body)(i);
            } catch (...) {
                l.fail(std::current_exception());
            }
            ++finished;
        }
        if (finished && l.done.fetch_add(finished, std::memory_order_acq_rel) + finished == l.count) {
            std::lock_guard<std::mutex> lock(mutex_);
            done_.notify_all();
        }
    }

    void work() {
        uint64_t seen = 0;
        std::unique_lock<std::mutex> lock(mutex_);
        while (true) {
            start_.wait(lock, [&] { return stop_ || generation_ != seen; });
            if (stop_) return;
            seen = generation_;
            std::shared_ptr<loop> l = current_;
            lock.unlock();
            if (l) take(*l);
            l.reset();
            lock.lock();
        }
    }
};

} // namespace compio::detail

#endif // COMPIO_DETAIL_WORK_POOL_HPP_
