#include "nordend/core/worker_pool.hpp"

#include <algorithm>

#include "nordend/core/log.hpp"

namespace nordend::core {

WorkerPool::WorkerPool(EventLoop& loop, unsigned threads)
    : state_{std::make_shared<State>(loop, this)} {
    if (threads == 0) {
        threads = std::max(2U, std::thread::hardware_concurrency() / 2);
    }
    threads_.reserve(threads);
    for (unsigned i = 0; i < threads; ++i) {
        threads_.emplace_back([this] { worker_main(); });
    }
    log::debug("worker pool: {} threads", threads);
}

WorkerPool::~WorkerPool() {
    state_->alive.store(false);
    {
        const std::scoped_lock lock{state_->mutex};
        state_->stopping = true;
        for (auto& queue : state_->queues) {
            for (const Job& job : queue) {
                job.token.cancel();
            }
            queue.clear();
        }
    }
    state_->wake.notify_all();
    for (std::thread& thread : threads_) {
        thread.join();
    }
}

bool WorkerPool::enqueue_in(const std::shared_ptr<State>& state, Priority priority,
                            CancelToken token, std::function<void()> run) {
    {
        const std::scoped_lock lock{state->mutex};
        if (state->stopping) {
            return false;
        }
        state->queues.at(static_cast<std::size_t>(priority))
            .push_back({.token = std::move(token), .run = std::move(run)});
    }
    state->wake.notify_one();
    return true;
}

void WorkerPool::enqueue(Priority priority, CancelToken token, std::function<void()> run) {
    static_cast<void>(enqueue_in(state_, priority, std::move(token), std::move(run)));
}

void WorkerPool::worker_main() {
    while (true) {
        Job job;
        {
            std::unique_lock lock{state_->mutex};
            state_->wake.wait(lock, [this] {
                return state_->stopping ||
                       std::ranges::any_of(state_->queues,
                                           [](const auto& queue) { return !queue.empty(); });
            });
            if (state_->stopping) {
                return;
            }
            for (auto& queue : state_->queues) {  // highest priority first
                if (!queue.empty()) {
                    job = std::move(queue.front());
                    queue.pop_front();
                    break;
                }
            }
        }
        job.run();
    }
}

}  // namespace nordend::core
