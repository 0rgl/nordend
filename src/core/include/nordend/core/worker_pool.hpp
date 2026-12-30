#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "nordend/core/event_loop.hpp"

namespace nordend::core {

// Order in which queued work is picked: what is on screen first.
enum class Priority : std::uint8_t { visible, nearby, prefetch };

// Shared cancellation flag. Cheap to copy; cancel() from any thread. Work should poll
// cancelled() between expensive steps; a cancelled job's result is never delivered.
class CancelToken {
public:
    CancelToken() : flag_{std::make_shared<std::atomic<bool>>(false)} {}

    void cancel() const noexcept { flag_->store(true, std::memory_order_relaxed); }

    [[nodiscard]] bool cancelled() const noexcept { return flag_->load(std::memory_order_relaxed); }

private:
    std::shared_ptr<std::atomic<bool>> flag_;
};

// Fixed pool of worker threads for blocking work (directory reads, decoding, thumbnails).
//
// submit() queues work with a priority; a worker runs it, and its result is handed to done() on
// the EventLoop thread. done() is not called if the job was cancelled, or if the pool was
// destroyed, before delivery. Queued jobs are dropped on destruction; running ones finish (they
// should check their token) and the destructor joins them.
//
// The value returned by work is moved to done(); it must be copyable (it travels inside a
// std::function), so wrap move-only results in a shared_ptr.
//
// Must not outlive the EventLoop. submit(), submit_streaming() and the destructor run on the loop
// thread.
class WorkerPool {
    struct State;

public:
    // threads == 0: half the hardware threads, at least 2.
    explicit WorkerPool(EventLoop& loop, unsigned threads = 0);
    ~WorkerPool();

    WorkerPool(const WorkerPool&) = delete;
    WorkerPool& operator=(const WorkerPool&) = delete;
    WorkerPool(WorkerPool&&) = delete;
    WorkerPool& operator=(WorkerPool&&) = delete;

    template <class Work, class Done>
    CancelToken submit(Priority priority, Work work, Done done) {
        CancelToken token;
        enqueue(priority, token,
                [state = state_, token, work = std::move(work), done = std::move(done)] mutable {
                    if (token.cancelled()) {
                        return;
                    }
                    deliver(state, token, std::move(done), work(token));
                });
        return token;
    }

    // Like submit(), for work that produces results in pieces: work(token, emit) may call
    // emit(value) any number of times, and each value reaches partial(value) on the loop thread,
    // in emission order and before done(). Same rules as done(): nothing is delivered after
    // cancellation or once the pool is gone.
    template <class Work, class Partial, class Done>
    CancelToken submit_streaming(Priority priority, Work work, Partial partial, Done done) {
        CancelToken token;
        enqueue_streaming(state_, priority, token, std::move(work), std::move(partial),
                          std::move(done));
        return token;
    }

    // Queues work without a result, from any thread, also from inside another job. It is dropped
    // when token is cancelled or the pool goes first, so nothing may wait for it to start.
    void assist(Priority priority, const CancelToken& token, std::function<void()> work) {
        enqueue(priority, token, [token, work = std::move(work)] {
            if (!token.cancelled()) {
                work();
            }
        });
    }

    // Safe weak handle for queueing work from threads outside the pool (such as ProbeLanes).
    // Calls become no-ops once the pool starts shutting down.
    class Handle {
    public:
        Handle() = default;

        template <class Work, class Partial, class Done>
        [[nodiscard]] bool post_streaming(Priority priority, CancelToken token, Work work,
                                          Partial partial, Done done) const {
            const std::shared_ptr<State> state = state_.lock();
            if (!state) {
                return false;
            }
            return enqueue_streaming(state, priority, std::move(token), std::move(work),
                                     std::move(partial), std::move(done));
        }

    private:
        friend class WorkerPool;

        explicit Handle(std::weak_ptr<State> state) : state_{std::move(state)} {}

        std::weak_ptr<State> state_;
    };

    [[nodiscard]] Handle handle() const noexcept { return Handle{state_}; }

    [[nodiscard]] std::size_t thread_count() const noexcept { return threads_.size(); }

private:
    struct Job {
        CancelToken token;
        std::function<void()> run;
    };

    struct State {
        State(EventLoop& ev_loop, WorkerPool* pool_owner) : loop{ev_loop}, owner{pool_owner} {}

        EventLoop& loop;
        WorkerPool* owner;
        std::atomic<bool> alive{true};
        std::mutex mutex;
        std::condition_variable wake;
        std::array<std::deque<Job>, 3> queues;  // indexed by Priority
        bool stopping{false};
    };

    // Hands value to fn on the loop thread unless the job is cancelled or the pool is gone by then.
    template <class Fn, class Value>
    static void deliver(const std::shared_ptr<State>& state, const CancelToken& token, Fn fn,
                        Value value) {
        state->loop.post([state, token, fn = std::move(fn), value = std::move(value)] mutable {
            if (state->alive.load() && !token.cancelled()) {
                fn(std::move(value));
            }
        });
    }

    template <class Work, class Partial, class Done>
    static bool enqueue_streaming(const std::shared_ptr<State>& state, Priority priority,
                                  CancelToken token, Work work, Partial partial, Done done) {
        return enqueue_in(
            state, priority, token,
            [state, token, work = std::move(work),
             partial = std::make_shared<Partial>(std::move(partial)),
             done = std::move(done)] mutable {
                if (token.cancelled()) {
                    return;
                }
                auto emit = [&state, &token, &partial](auto value) {
                    deliver(
                        state, token,
                        [partial](auto&& v) { (*partial)(std::forward<decltype(v)>(v)); },
                        std::move(value));
                };
                if constexpr (std::is_invocable_v<Work&, const CancelToken&, decltype(emit)&,
                                                  WorkerPool&>) {
                    deliver(state, token, std::move(done), work(token, emit, *state->owner));
                } else {
                    deliver(state, token, std::move(done), work(token, emit));
                }
            });
    }

    static bool enqueue_in(const std::shared_ptr<State>& state, Priority priority,
                           CancelToken token, std::function<void()> run);
    void enqueue(Priority priority, CancelToken token, std::function<void()> run);
    void worker_main();

    std::shared_ptr<State> state_;
    std::vector<std::thread> threads_;
};

}  // namespace nordend::core
