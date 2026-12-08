#include "../../../bindgen/src/bindings/cpp/runtime/async.hpp"
#include "async_test_support.hpp"

#include <array>
#include <atomic>
#include <memory>
#include <string_view>

using namespace std::chrono_literals;

namespace executor_tests {

uniffi::runtime::AsyncExecutor &executor_from_peer();

namespace {

using uniffi::runtime::AsyncExecutor;
using uniffi::runtime::AsyncExecutorOptions;
using uniffi::runtime::async_executor;
using uniffi::runtime::async_executor_shutdown;

// A standalone executor runs tasks in FIFO order and continues after a task throws.
void test_executor_queue() {
    AsyncExecutor executor;
    const auto caller = std::this_thread::get_id();
    std::vector<int> visited;

    ASSERT_TRUE(executor.accepting());
    ASSERT_FALSE(executor.is_worker());

    ASSERT_TRUE(executor.enqueue([&] {
        ASSERT_TRUE(executor.is_worker());
        ASSERT_NE(std::this_thread::get_id(), caller);
        visited.push_back(1);
        EXPECT_EXCEPTION(executor.shutdown(), std::logic_error);
    }));
    ASSERT_TRUE(executor.enqueue([&] {
        ASSERT_TRUE(executor.is_worker());
        visited.push_back(2);
        throw std::runtime_error("test task failure");
    }));
    ASSERT_TRUE(executor.enqueue([&] {
        ASSERT_TRUE(executor.is_worker());
        visited.push_back(3);
    }));

    executor.shutdown();
    ASSERT_EQ(visited, (std::vector<int>{1, 2, 3}));
    ASSERT_FALSE(executor.accepting());
    ASSERT_FALSE(executor.enqueue([] {}));
    ASSERT_EQ(executor.track([] {}), 0u);
    executor.shutdown();

    // A new thread can reuse the ID of the joined worker.
    std::thread caller_after_join([&] {
        ASSERT_FALSE(executor.is_worker());
        executor.shutdown();
    });
    caller_after_join.join();
}

// Shutdown requests cancellation and waits for queued cleanup of tracked work.
void test_executor_shutdown_drains_active_work() {
    AsyncExecutor executor;
    auto cancelling = std::make_shared<std::promise<void>>();
    auto cancellation_started = cancelling->get_future();
    const auto finished = executor.track([] { assert(false && "completed operation was cancelled"); });
    ASSERT_NE(finished, 0u);
    executor.untrack(finished);
    const auto active = executor.track([&executor, cancelling] {
        ASSERT_FALSE(executor.accepting());
        cancelling->set_value();
    });
    ASSERT_NE(active, 0u);
    ASSERT_NE(active, finished);

    auto stopping = std::async(std::launch::async, [&] { executor.shutdown(); });
    wait_for_future(cancellation_started);
    ASSERT_EQ(executor.track([] {}), 0u);
    ASSERT_EQ(stopping.wait_for(0ms), std::future_status::timeout);

    bool cleaned_up = false;
    ASSERT_TRUE(executor.enqueue([&] {
        ASSERT_TRUE(executor.is_worker());
        executor.untrack(active);
        cleaned_up = true;
    }));
    wait_for_future(stopping);
    ASSERT_TRUE(cleaned_up);
    ASSERT_FALSE(executor.enqueue([] {}));
}

// A standalone executor restarts with a worker and continues assigning new operation IDs.
void test_executor_restart() {
    AsyncExecutor executor;
    executor.start();
    const auto previous = executor.track([] {});
    ASSERT_NE(previous, 0u);
    executor.untrack(previous);
    executor.shutdown();
    ASSERT_FALSE(executor.enqueue([] {}));

    executor.start();
    executor.start();
    ASSERT_TRUE(executor.accepting());
    const auto active = executor.track([] {});
    ASSERT_TRUE(active > previous);

    bool ran = false;
    ASSERT_TRUE(executor.enqueue([&] {
        ASSERT_TRUE(executor.is_worker());
        executor.start();
        ran = true;
        executor.untrack(active);
    }));
    executor.shutdown();
    ASSERT_TRUE(ran);
    ASSERT_FALSE(executor.enqueue([] {}));
}

// A worker pool must have at least one thread.
void test_executor_rejects_zero_worker_threads() {
    EXPECT_EXCEPTION((void)AsyncExecutor(AsyncExecutorOptions{0}), std::invalid_argument);
}

// A second worker can run while the first is occupied, including after restart.
void test_executor_two_workers() {
    AsyncExecutorOptions options;
    options.worker_threads = 2;

    AsyncExecutor executor(options);
    executor.start();

    std::promise<std::thread::id> first;
    auto first_started = first.get_future();
    std::promise<void> release;
    auto released = release.get_future();
    ASSERT_TRUE(executor.enqueue([&] {
        ASSERT_TRUE(executor.is_worker());
        first.set_value(std::this_thread::get_id());
        wait_for_future(released);
    }));
    const auto first_worker = wait_for_future(first_started);

    std::promise<std::thread::id> second;
    auto second_started = second.get_future();
    ASSERT_TRUE(executor.enqueue([&] {
        ASSERT_TRUE(executor.is_worker());
        second.set_value(std::this_thread::get_id());
    }));
    ASSERT_NE(first_worker, wait_for_future(second_started));
    release.set_value();
    executor.shutdown();
}

// The shared executor is lazy and its accessor resolves to one worker across translation units.
void test_shared_executor() {
    auto &executor = async_executor();
    ASSERT_EQ(&executor, &executor_from_peer());

    std::promise<void> ran;
    auto task = ran.get_future();
    ASSERT_TRUE(executor_from_peer().enqueue([&] {
        ASSERT_TRUE(executor.is_worker());
        ran.set_value();
    }));
    wait_for_future(task);
    executor.shutdown();
    ASSERT_FALSE(executor.accepting());
    executor.start();
    ASSERT_TRUE(executor.accepting());
    executor.shutdown();
}

// The accessor starts the singleton on first submission and shutdown drains the task.
void test_shared_executor_access() {
    // Ensure no other state from past tests
    using uniffi::runtime::async_executor_shutdown;
    async_executor_shutdown();

    // Lazy init
    bool ran = false;
    ASSERT_TRUE(async_executor().enqueue([&] {
        ASSERT_TRUE(async_executor().is_worker());
        ran = true;
    }));
    async_executor_shutdown();
    ASSERT_TRUE(ran);

    // Init with options then normal access call
    AsyncExecutorOptions options;
    options.worker_threads = 4;

    ran = false;
    ASSERT_TRUE(async_executor().enqueue([&] {
        ASSERT_TRUE(async_executor().is_worker());
        ran = true;
    }));
    async_executor_shutdown();
    ASSERT_TRUE(ran);
}

// Shutdown clears the shared owner so it can be called twice and followed by a fresh startup.
void test_shared_executor_shutdown() {
    using uniffi::runtime::async_executor_shutdown;

    for (const std::size_t threads : {1u, 2u}) {
        auto &shared = async_executor(AsyncExecutorOptions{threads});
        shared.start();
        ASSERT_TRUE(shared.accepting());
        async_executor_shutdown();

        // Check the owner before making another call that would use it.
        ASSERT_EQ(uniffi::runtime::detail::executor, nullptr);
        async_executor_shutdown();
    }
}

// Concurrent first callers must all receive the same lazily created executor.
void test_shared_executor_concurrent_first_access() {
    std::array<std::future<AsyncExecutor *>, 8> callers;
    std::atomic<std::size_t> remaining{callers.size()};
    std::promise<void> ready;
    auto all_ready = ready.get_future();
    std::promise<void> start;
    auto started = start.get_future().share();

    for (auto &caller : callers) {
        caller = std::async(std::launch::async, [&] {
            if (--remaining == 0) {
                ready.set_value();
            }
            wait_for_future(started);
            return &async_executor();
        });
    }

    wait_for_future(all_ready);
    start.set_value();
    const auto first = wait_for_future(callers.front());
    for (auto &caller : callers) {
        if (caller.valid()) {
            ASSERT_EQ(wait_for_future(caller), first);
        }
    }
    async_executor_shutdown();
}

// Manual diagnostic. Shutdown can finish while an external caller still holds a reference.
void test_shared_executor_shutdown_with_borrowed_reference() {
    std::promise<AsyncExecutor *> acquired;
    auto borrowed = acquired.get_future();
    std::promise<void> release;
    auto released = release.get_future();
    auto caller = std::async(std::launch::async, [&] {
        auto &executor = async_executor();
        acquired.set_value(&executor);
        wait_for_future(released);
        // Do not dereference executor after shutdown may have destroyed it.
    });
    ASSERT_NE(wait_for_future(borrowed), nullptr);

    std::promise<void> entered;
    auto shutdown_entered = entered.get_future();
    auto stopping = std::async(std::launch::async, [&] {
        entered.set_value();
        async_executor_shutdown();
    });
    wait_for_future(shutdown_entered);
    const auto while_borrowed = stopping.wait_for(100ms);

    release.set_value();
    wait_for_future(caller);
    wait_for_future(stopping);
    ASSERT_EQ(while_borrowed, std::future_status::timeout);
}

// Shutdown lets a worker resolve the shared executor again to finish tracked cleanup.
void test_shared_executor_lookup_during_shutdown() {
    auto &executor = async_executor();
    const std::uint64_t active = executor.track([&] {
        ASSERT_TRUE(executor.enqueue([&] {
            auto &shared = async_executor();
            ASSERT_EQ(&shared, &executor);
            ASSERT_FALSE(shared.accepting());
            shared.untrack(active);
        }));
    });
    ASSERT_NE(active, 0u);

    auto stopping = std::async(std::launch::async, [] { async_executor_shutdown(); });
    wait_for_future(stopping);
}

// Closing waits for caller work and keeps the queue available for cleanup and new first polls.
void test_shutdown_waits_for_inline_work() {
    AsyncExecutor executor;
    std::promise<void> entered;
    auto inline_entered = entered.get_future();
    std::promise<void> release;
    auto inline_released = release.get_future();

    auto caller = std::async(std::launch::async, [&] {
        bool poll_on_caller = false;
        const auto id = executor.track([] {}, &poll_on_caller);
        ASSERT_NE(id, 0u);
        ASSERT_TRUE(poll_on_caller);
        executor.run_inline([&] {
            EXPECT_EXCEPTION(executor.shutdown(), std::logic_error);
            executor.start();
            entered.set_value();
            wait_for_future(inline_released);
            executor.untrack(id);
        });
    });
    wait_for_future(inline_entered);

    auto stopping = std::async(std::launch::async, [&] { executor.shutdown(); });
    wait_for_deferred_first_poll(executor);
    ASSERT_TRUE(executor.accepting());
    ASSERT_EQ(stopping.wait_for(0ms), std::future_status::timeout);

    std::promise<void> ran;
    auto queued = ran.get_future();
    ASSERT_TRUE(executor.enqueue([&] {
        ASSERT_TRUE(executor.is_worker());
        ran.set_value();
    }));
    wait_for_future(queued);

    release.set_value();
    wait_for_future(caller);
    wait_for_future(stopping);
    ASSERT_FALSE(executor.accepting());
}

} // namespace
} // namespace executor_tests

int main(int argc, char **argv) {
    using namespace executor_tests;
    if (argc == 2) {
        const std::string_view test = argv[1];
        if (test == "concurrent-first-access") {
            test_shared_executor_concurrent_first_access();
            return 0;
        }
        if (test == "shutdown-with-borrowed-reference") {
            test_shared_executor_shutdown_with_borrowed_reference();
            return 0;
        }
        return 1;
    }
    test_executor_queue();
    test_executor_shutdown_drains_active_work();
    test_executor_restart();
    test_executor_rejects_zero_worker_threads();
    test_executor_two_workers();
    test_shared_executor();
    test_shutdown_waits_for_inline_work();
    test_shared_executor_access();
    test_shared_executor_shutdown();
    test_shared_executor_lookup_during_shutdown();
}
