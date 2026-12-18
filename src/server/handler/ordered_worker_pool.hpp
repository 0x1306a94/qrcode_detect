#ifndef ordered_worker_pool_hpp
#define ordered_worker_pool_hpp

#include <condition_variable>
#include <cstddef>
#include <exception>
#include <functional>
#include <mutex>
#include <optional>
#include <queue>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace handler {

class OrderedWorkerPool {
  public:
    explicit OrderedWorkerPool(std::size_t threadCount)
        : m_stopped(false) {
        if (threadCount == 0) {
            threadCount = 1;
        }
        m_workers.reserve(threadCount);
        for (std::size_t index = 0; index < threadCount; ++index) {
            m_workers.emplace_back([this]() { workerLoop(); });
        }
    }

    ~OrderedWorkerPool() {
        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            m_stopped = true;
        }
        m_queueCondition.notify_all();
        for (auto &worker : m_workers) {
            if (worker.joinable()) {
                worker.join();
            }
        }
    }

    void submit(std::function<void()> task) {
        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            if (m_stopped) {
                throw std::runtime_error("ordered worker pool stopped");
            }
            m_tasks.push(std::move(task));
        }
        m_queueCondition.notify_one();
    }

    template <typename Task>
    auto run(std::size_t taskCount, Task task)
        -> std::vector<std::invoke_result_t<Task, std::size_t>> {
        using ResultType = std::invoke_result_t<Task, std::size_t>;

        if (taskCount == 0) {
            return {};
        }

        struct BatchState {
            std::vector<std::optional<ResultType>> orderedResults;
            std::size_t remaining;
            std::mutex completionMutex;
            std::condition_variable completionCondition;
            std::exception_ptr firstException;
            Task &task;

            BatchState(std::size_t count, Task &taskRef)
                : orderedResults(count), remaining(count), task(taskRef) {}
        };

        BatchState state(taskCount, task);

        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            if (m_stopped) {
                throw std::runtime_error("ordered worker pool stopped");
            }
            for (std::size_t index = 0; index < taskCount; ++index) {
                m_tasks.emplace([&state, index]() {
                    std::exception_ptr caughtException;
                    try {
                        state.orderedResults[index] = state.task(index);
                    } catch (...) {
                        caughtException = std::current_exception();
                    }

                    {
                        std::lock_guard<std::mutex> completionLock(state.completionMutex);
                        if (caughtException && !state.firstException) {
                            state.firstException = caughtException;
                        }
                        if (--state.remaining == 0) {
                            state.completionCondition.notify_one();
                        }
                    }
                });
            }
        }
        if (taskCount == 1) {
            m_queueCondition.notify_one();
        } else {
            m_queueCondition.notify_all();
        }

        {
            std::unique_lock<std::mutex> lock(state.completionMutex);
            state.completionCondition.wait(lock, [&state]() { return state.remaining == 0; });
        }

        if (state.firstException) {
            std::rethrow_exception(state.firstException);
        }

        std::vector<ResultType> results;
        results.reserve(taskCount);
        for (auto &result : state.orderedResults) {
            results.push_back(std::move(result.value()));
        }
        return results;
    }

  private:
    void workerLoop() {
        while (true) {
            std::function<void()> task;
            {
                std::unique_lock<std::mutex> lock(m_queueMutex);
                m_queueCondition.wait(lock, [this]() { return m_stopped || !m_tasks.empty(); });
                if (m_stopped && m_tasks.empty()) {
                    return;
                }
                task = std::move(m_tasks.front());
                m_tasks.pop();
            }
            task();
        }
    }

    std::vector<std::thread> m_workers;
    std::queue<std::function<void()>> m_tasks;
    std::mutex m_queueMutex;
    std::condition_variable m_queueCondition;
    bool m_stopped;
};

};  // namespace handler

#endif /* ordered_worker_pool_hpp */
