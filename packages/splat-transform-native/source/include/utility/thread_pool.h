#pragma once
#include <chrono>
#include <concepts>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace splat_transform::utility::threading {
size_t effective_hardware_concurrency() noexcept;
size_t automatic_thread_count() noexcept;
size_t default_thread_count() noexcept;
// Called on the pipeline thread before any CPU work starts. Passing 0 resets to automatic_thread_count().
void configure_default_pool(size_t thread_count) noexcept;

class ThreadPool {
public:
    ThreadPool(size_t thread_count = default_thread_count());
    ThreadPool(ThreadPool&& other) noexcept;

    template<
        typename F, typename... Args,
        typename ReturnType = std::invoke_result_t<std::decay_t<F>, std::decay_t<Args>...>>
        requires std::invocable<std::decay_t<F>, std::decay_t<Args>...>
    std::future<ReturnType> submit_task(F&& f, Args&&... args);
    size_t thread_count() const noexcept;
    bool owns_current_thread() const noexcept;
    template<typename T>
    void wait(std::future<T>& future);
    template<typename T>
    T get(std::future<T>& future);
    ThreadPool& operator=(ThreadPool&& other) noexcept;
    void stop() noexcept;
    ~ThreadPool() noexcept;

    ThreadPool(const ThreadPool& other) = delete;
    ThreadPool& operator=(const ThreadPool& other) = delete;

private:
    using Task = std::function<void()>;

    struct State {
        std::mutex mutex;
        std::condition_variable cv;
        std::deque<Task> tasks;
        uint64_t completion_epoch = 0;
        size_t waiting_helpers = 0;
        bool stopped = false;
        std::vector<std::jthread> workers;

        void notify_task_completed() noexcept;
        void stop() noexcept;
        ~State() noexcept;
    };

    static void worker_loop(State* state);
    void enqueue_task(Task task);
    static thread_local State* current_state_;

    std::unique_ptr<State> state_;
};

// C++ initializes this process-wide pool on the first call, including concurrent calls.
ThreadPool& default_pool();

template<typename T>
void ThreadPool::wait(std::future<T>& future) {
    if (!this->owns_current_thread()) {
        future.wait();
        return;
    }
    auto* state = this->state_.get();
    // A worker waiting on child work pops LIFO from the same pool to avoid deadlocking
    // nested jobs, and waits on the shared CV until new work or a task completion arrives.
    for (;;) {
        const auto status = future.wait_for(std::chrono::seconds(0));
        if (status == std::future_status::ready) {
            return;
        }
        if (status == std::future_status::deferred) {
            future.wait();
            return;
        }
        Task task;
        {
            std::unique_lock lock(state->mutex);
            if (!state->stopped && !state->tasks.empty()) {
                task = std::move(state->tasks.back());
                state->tasks.pop_back();
            } else {
                if (future.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
                    return;
                }
                if (state->stopped) {
                    lock.unlock();
                    future.wait();
                    return;
                }
                const uint64_t seen_epoch = state->completion_epoch;
                ++state->waiting_helpers;
                struct HelperGuard {
                    size_t& count;
                    ~HelperGuard() noexcept { --this->count; }
                } guard { state->waiting_helpers };
                state->cv.wait(lock, [&] {
                    return state->stopped || !state->tasks.empty() || state->completion_epoch != seen_epoch ||
                           future.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
                });
                continue;
            }
        }
        task();
        state->notify_task_completed();
    }
}

template<typename T>
T ThreadPool::get(std::future<T>& future) {
    this->wait(future);
    return future.get();
}

// Waits for submitted tasks during exception unwinding as well as normal returns,
// so task captures cannot outlive their caller's input buffers and local state.
template<typename T>
class TaskGroup {
public:
    explicit TaskGroup(ThreadPool& pool, size_t capacity = 0) : pool_(pool) { this->futures_.reserve(capacity); }
    ~TaskGroup() {
        for (auto& future : this->futures_) {
            if (future.valid()) {
                this->pool_.wait(future);
            }
        }
    }
    TaskGroup(const TaskGroup&) = delete;
    TaskGroup& operator=(const TaskGroup&) = delete;
    template<typename F, typename... Args>
        requires std::invocable<std::decay_t<F>, std::decay_t<Args>...> &&
                 std::same_as<std::invoke_result_t<std::decay_t<F>, std::decay_t<Args>...>, T>
    void submit(F&& function, Args&&... args) {
        auto future = this->pool_.submit_task(std::forward<F>(function), std::forward<Args>(args)...);
        try {
            this->futures_.push_back(std::move(future));
        } catch (...) {
            if (future.valid()) {
                this->pool_.wait(future);
            }
            throw;
        }
    }
    size_t size() const noexcept { return this->futures_.size(); }
    T get(size_t index) { return this->pool_.get(this->futures_[index]); }

private:
    ThreadPool& pool_;
    std::vector<std::future<T>> futures_;
};

template<typename F, typename... Args, typename ReturnType>
    requires std::invocable<std::decay_t<F>, std::decay_t<Args>...>
std::future<ReturnType> ThreadPool::submit_task(F&& f, Args&&... args) {
    auto task = std::make_shared<std::packaged_task<ReturnType()>>(
        [function = std::forward<F>(f), ... arguments = std::forward<Args>(args)]() mutable -> ReturnType {
            return std::invoke(std::move(function), std::move(arguments)...);
        }
    );
    auto future = task->get_future();
    this->enqueue_task([task = std::move(task)] { (*task)(); });
    return future;
}
} // namespace splat_transform::utility::threading
