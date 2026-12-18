#include "handler/ordered_worker_pool.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {

void require(bool condition, const char *message) {
    if (!condition) {
        std::cerr << "Test assertion failed: " << message << std::endl;
        std::abort();
    }
}

struct TestTaskError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

void testPreservesOrder() {
    handler::OrderedWorkerPool pool(3);

    auto emptyResults = pool.run(0, [](std::size_t index) { return static_cast<int>(index); });
    require(emptyResults.empty(), "empty batch should return empty results");

    auto singleResult = pool.run(1, [](std::size_t index) { return static_cast<int>(index + 42); });
    require(singleResult.size() == 1 && singleResult[0] == 42, "single-task batch should return expected value");

    const std::vector<int> delays = {120, 10, 80, 20, 60};
    auto results = pool.run(delays.size(), [&](std::size_t index) {
        std::this_thread::sleep_for(std::chrono::milliseconds(delays[index]));
        return static_cast<int>(index);
    });

    require(results.size() == delays.size(), "ordered batch result size mismatch");
    for (std::size_t index = 0; index < results.size(); ++index) {
        require(results[index] == static_cast<int>(index), "ordered batch result order mismatch");
    }
}

void testConcurrentStress() {
    handler::OrderedWorkerPool pool(4);
    constexpr std::size_t callerCount = 4;
    constexpr std::size_t batchesPerCaller = 1000;
    constexpr std::size_t tasksPerBatch = 8;

    std::vector<std::thread> callers;
    callers.reserve(callerCount);
    for (std::size_t caller = 0; caller < callerCount; ++caller) {
        callers.emplace_back([&pool, caller]() {
            for (std::size_t batch = 0; batch < batchesPerCaller; ++batch) {
                auto results = pool.run(tasksPerBatch, [caller, batch](std::size_t index) {
                    return caller * 100000 + batch * 10 + index;
                });

                require(results.size() == tasksPerBatch, "stress batch result size mismatch");
                for (std::size_t index = 0; index < tasksPerBatch; ++index) {
                    const std::size_t expected = caller * 100000 + batch * 10 + index;
                    require(results[index] == expected, "stress batch result value mismatch");
                }
            }
        });
    }

    for (auto &caller : callers) {
        caller.join();
    }
}

void testExceptionPropagation() {
    handler::OrderedWorkerPool pool(4);
    constexpr std::size_t taskCount = 6;
    std::atomic<std::size_t> finishedCount(0);
    bool caughtExpectedException = false;

    try {
        pool.run(taskCount, [&finishedCount](std::size_t index) -> int {
            if (index == 1 || index == 4) {
                finishedCount.fetch_add(1, std::memory_order_relaxed);
                throw TestTaskError("task failure");
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            finishedCount.fetch_add(1, std::memory_order_relaxed);
            return static_cast<int>(index);
        });
    } catch (const TestTaskError &) {
        caughtExpectedException = true;
    }

    require(caughtExpectedException, "expected TestTaskError to propagate from pool.run");
    require(finishedCount.load() == taskCount, "all tasks must finish before pool.run rethrows");

    auto followUp = pool.run(3, [](std::size_t index) { return static_cast<int>(index * 2); });
    require(followUp.size() == 3 && followUp[0] == 0 && followUp[1] == 2 && followUp[2] == 4,
            "pool should remain usable after task exception");
}

void testSubmit() {
    handler::OrderedWorkerPool pool(4);
    constexpr std::size_t taskCount = 16;
    const auto callerThreadId = std::this_thread::get_id();

    std::mutex mutex;
    std::condition_variable doneCondition;
    std::size_t completedCount = 0;
    std::atomic<std::size_t> sum(0);
    std::atomic<std::size_t> offloadedCount(0);

    for (std::size_t index = 1; index <= taskCount; ++index) {
        pool.submit([&, index]() {
            if (std::this_thread::get_id() != callerThreadId) {
                offloadedCount.fetch_add(1, std::memory_order_relaxed);
            }
            sum.fetch_add(index, std::memory_order_relaxed);

            std::lock_guard<std::mutex> lock(mutex);
            if (++completedCount == taskCount) {
                doneCondition.notify_one();
            }
        });
    }

    std::unique_lock<std::mutex> lock(mutex);
    const bool finished = doneCondition.wait_for(
        lock,
        std::chrono::seconds(5),
        [&]() { return completedCount == taskCount; });

    require(finished, "all submitted tasks should complete before timeout");
    require(sum.load() == (taskCount * (taskCount + 1)) / 2, "submitted task sum mismatch");
    require(offloadedCount.load() == taskCount, "submitted tasks should run on worker threads");
}

}  // namespace

int main() {
    testPreservesOrder();
    testConcurrentStress();
    testExceptionPropagation();
    testSubmit();
    return 0;
}
