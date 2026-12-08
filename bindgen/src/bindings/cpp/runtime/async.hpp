#ifndef UNIFFI_CPP_RUNTIME_ASYNC_HPP
#define UNIFFI_CPP_RUNTIME_ASYNC_HPP

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace uniffi {
namespace runtime {

// Used for queued tasks and registered cancellation actions.
using AsyncTask = std::function<void()>;

// Control options for the executor.
struct AsyncExecutorOptions {
    // Number of worker threads. Must be greater than zero.
    std::size_t worker_threads = 1;
};

// The AsyncExecutor class implements a runtime for async function calls to be implemented by,
// as C++ has no native async runtime. This class is not intended to be used directly, but
// instead via a singleton that bindgen generated code can access easily and manages global
// state of the runtime.
class AsyncExecutor {
  public:
    explicit AsyncExecutor(AsyncExecutorOptions options = {}) : options_(options) {
        if (options_.worker_threads == 0) {
            throw std::invalid_argument("UniFFI executor needs at least one worker");
        }
        start();
    }
    AsyncExecutor(const AsyncExecutor &) = delete;
    AsyncExecutor &operator=(const AsyncExecutor &) = delete;

    // Destroy a directly owned executor on an application thread so it can join its workers.
    ~AsyncExecutor() { shutdown(); }

    // Queue a task, including cleanup after admission closes. Returns false once stopped.
    bool enqueue(AsyncTask task) {
        {
            std::lock_guard<std::mutex> guard(mutex_);
            if (stopped_) {
                return false;
            }
            tasks_.push_back(std::move(task));
        }
        ready_.notify_one();
        return true;
    }

    // Register a cancel action and return its ID, or zero if admission is closed.
    // When the poll_on_caller output is true, finish that first poll through run_inline().
    std::uint64_t track(AsyncTask cancel, bool *poll_on_caller = nullptr) {
        std::lock_guard<std::mutex> guard(mutex_);
        if (!accepting_.load(std::memory_order_relaxed)) {
            return 0;
        }
        const auto id = ++next_id_;
        active_.emplace(id, std::move(cancel));
        if (poll_on_caller) {
            *poll_on_caller = !closing_.load();
            if (*poll_on_caller) {
                ++inline_polls_;
            }
        }
        return id;
    }

    // Remove a registration so a waiting shutdown can recheck whether work has drained.
    void untrack(std::uint64_t id) noexcept {
        std::lock_guard<std::mutex> guard(mutex_);
        active_.erase(id);
        if (!accepting()) {
            drained_.notify_all();
        }
    }

    // Admission stays open while shutdown waits for caller-thread first polls.
    bool accepting() const noexcept { return accepting_.load(std::memory_order_acquire); }

    // Identifies this executor's workers for blocking wait and lifecycle checks.
    bool is_worker() const noexcept { return current_worker_ == this; }

    // Run the first poll counted by track() and release its count so shutdown can proceed.
    template <typename Call> void run_inline(Call call) noexcept {
        const auto previous = current_inline_;
        current_inline_ = this;
        call();
        current_inline_ = previous;
        // Sequentially consistent with shutdown(): it sees zero polls, or this sees closing_.
        if (--inline_polls_ == 0 && closing_.load()) {
            std::lock_guard<std::mutex> guard(mutex_);
            drained_.notify_all();
        }
    }

    // Start the workers and open admission. Repeated calls while running are no-ops.
    void start() {
        if (is_worker() || current_inline_ == this) {
            // Shutdown may be waiting for this call to finish.
            return;
        }
        std::lock_guard<std::mutex> shutdown_guard(shutdown_mutex_);
        std::unique_lock<std::mutex> lock(mutex_);
        if (stopped_) {
            workers_.reserve(options_.worker_threads);
            try {
                for (std::size_t i = 0; i < options_.worker_threads; ++i) {
                    workers_.emplace_back([this] { run(); });
                }
            } catch (...) {
                // Workers started so far see stopped_ and exit once they acquire mutex_.
                lock.unlock();
                join_workers();
                throw;
            }
            stopped_ = false;
            accepting_.store(true, std::memory_order_release);
        }
    }

    // Wait for caller-thread first polls, then close admission, cancel and drain work, and join.
    // New calls queue their first poll during the initial wait.
    void shutdown() {
        if (is_worker() || current_inline_ == this) {
            throw std::logic_error("UniFFI executor cannot shut down from its own callback");
        }
        std::lock_guard<std::mutex> shutdown_guard(shutdown_mutex_);
        std::vector<AsyncTask> cancellations;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            if (stopped_) {
                return;
            }
            // Let caller-thread polls finish while callbacks can still start, so none of them
            // consumes a callback result that shutdown rejected.
            closing_.store(true);
            drained_.wait(lock, [this] { return inline_polls_.load() == 0; });
            closing_.store(false);
            accepting_.store(false, std::memory_order_release);
            for (const auto &entry : active_) {
                cancellations.push_back(entry.second);
            }
        }
        for (auto &cancel : cancellations) {
            cancel();
        }
        {
            std::unique_lock<std::mutex> lock(mutex_);
            drained_.wait(lock, [this] {
                return active_.empty() && tasks_.empty() && running_task_count_ == 0;
            });
            stopped_ = true;
        }
        ready_.notify_all();
        join_workers();
    }

  private:
    // Join all worker threads and clear the vector.
    void join_workers() {
        for (auto &worker : workers_) {
            worker.join();
        }
        workers_.clear();
    }

    // Entry point for each worker created by start(). Waits for queued tasks, runs them outside
    // the queue lock, and exits once shutdown stops the executor and the queue is empty.
    void run() noexcept {
        current_worker_ = this;
        std::unique_lock<std::mutex> lock(mutex_);
        for (;;) {
            ready_.wait(lock, [this] { return !tasks_.empty() || stopped_; });

            // An empty queue after the wait means stopped_ is set.
            if (tasks_.empty()) {
                current_worker_ = nullptr;
                return;
            }

            auto task = std::move(tasks_.front());
            tasks_.pop_front();
            ++running_task_count_;
            lock.unlock();

            try {
                task();
            } catch (...) {
                // Keep the worker running if a queued task throws.
            }
            // Release captured objects before announcing that the executor has drained.
            task = {};
            lock.lock();
            --running_task_count_;
            if (!accepting()) {
                drained_.notify_all();
            }
        }
    }

    // Protects the queue, active operations, and worker flags.
    mutable std::mutex mutex_;
    // Serializes start and shutdown until all workers being stopped have joined.
    std::mutex shutdown_mutex_;
    // Wakes one worker for a queued task and all workers when the queue closes.
    std::condition_variable ready_;
    // Wakes shutdown to recheck its first-poll and drain conditions.
    std::condition_variable drained_;
    // Holds tasks in FIFO dequeue order. Tasks can overlap when multiple workers run.
    std::deque<AsyncTask> tasks_;
    // Maps active operation IDs to shutdown cancellation actions in registration order.
    std::map<std::uint64_t, AsyncTask> active_;
    // Supplies increasing operation IDs across restarts.
    std::uint64_t next_id_ = 0;
    // Lets callers check admission with an atomic read.
    std::atomic<bool> accepting_{false};
    // Closes the task queue and tells the workers to exit.
    bool stopped_ = true;
    // Counts tasks still running or releasing captures.
    std::size_t running_task_count_ = 0;
    // Defers new first polls to the queue while shutdown waits for caller-thread polls.
    std::atomic<bool> closing_{false};
    // Counts first polls assigned to callers by track() until run_inline() finishes them.
    std::atomic<unsigned> inline_polls_{0};
    // Points to the calling thread's executor when running on one of its workers.
    inline static thread_local const AsyncExecutor *current_worker_ = nullptr;
    // Points to the executor whose inline first poll is running on the calling thread.
    inline static thread_local const AsyncExecutor *current_inline_ = nullptr;
    // Keeps the configured worker count across restarts.
    const AsyncExecutorOptions options_;
    // Holds worker threads until shutdown or partial startup failure joins them.
    std::vector<std::thread> workers_;
};

namespace detail {
// Protects access to the shared executor pointer.
inline std::mutex executor_mutex;
// Manage the shared executor through async_executor() and async_executor_shutdown().
inline AsyncExecutor *executor = nullptr;
}

// Get the shared executor. The first successful caller sets its options.
inline AsyncExecutor &async_executor(AsyncExecutorOptions options = {}) {
    std::lock_guard<std::mutex> lock(detail::executor_mutex);
    // Explicit shutdown avoids running callbacks or joining during static destruction.
    if (!detail::executor) {
        detail::executor = new AsyncExecutor(options);
    }
    return *detail::executor;
}

// Shuts down and cleans up the executor singleton instance.
// Serialize shutdown calls and wait for external callers to finish using the executor first.
// Subsequent shutdown calls do nothing until the next access creates a fresh executor.
inline void async_executor_shutdown() {
    std::unique_lock<std::mutex> lock(detail::executor_mutex);
    auto *executor = detail::executor;
    if (executor) {
        // Tracked cleanup can call async_executor() while shutdown drains it.
        lock.unlock();
        executor->shutdown();
        lock.lock();
        delete std::exchange(detail::executor, nullptr);
    }
}

} // namespace runtime
} // namespace uniffi

#endif // UNIFFI_CPP_RUNTIME_ASYNC_HPP
