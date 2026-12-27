#include "nordend/fs/transfer_queue.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <iterator>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

#include "nordend/fs/archive_folder.hpp"
#include "nordend/fs/compress.hpp"
#include "nordend/fs/erase.hpp"
#include "nordend/fs/extract.hpp"
#include "nordend/fs/links.hpp"
#include "nordend/fs/trash.hpp"

namespace nordend::fs {
namespace {

struct QueuedJob {
    TransferId id{0};
    TransferRequest request;
};

}  // namespace

struct TransferQueue::Shared {
    std::mutex mutex;
    std::condition_variable wake;
    std::deque<QueuedJob> jobs;
    bool stopping{false};
    std::atomic<bool> paused{false};  // read lock-free on the hot path, written under mutex
    TransferId running_id{0};
    core::CancelToken current;  // the running transfer's
    // The question the transfer waits on: its number, and the answer once given.
    std::uint64_t question{0};
    bool asking{false};
    bool ask_posted{false};
    std::optional<Resolution> answer;
    TransferCallbacks::Upload upload;
};

TransferQueue::TransferQueue(core::EventLoop& loop, Progress progress, Ask ask, Done done)
    : loop_{loop},
      progress_{std::move(progress)},
      ask_{std::move(ask)},
      done_{std::move(done)},
      shared_{std::make_shared<Shared>()},
      thread_{[this] { work(); }} {}

TransferQueue::~TransferQueue() {
    *alive_ = false;  // posted callbacks still on their way find out here
    {
        const std::scoped_lock lock{shared_->mutex};
        shared_->stopping = true;
        shared_->paused.store(false, std::memory_order_release);
        shared_->jobs.clear();
        shared_->current.cancel();
    }
    shared_->wake.notify_all();
    thread_.join();
}

TransferId TransferQueue::submit(TransferRequest request) {
    if (pending_ == 0 && paused_) {
        set_paused(false);
    }
    const TransferId id = next_id_++;
    ++pending_;
    {
        const std::scoped_lock lock{shared_->mutex};
        shared_->jobs.push_back({.id = id, .request = std::move(request)});
    }
    shared_->wake.notify_all();
    return id;
}

void TransferQueue::set_upload_handler(TransferCallbacks::Upload upload) {
    const std::scoped_lock lock{shared_->mutex};
    shared_->upload = std::move(upload);
}

void TransferQueue::cancel() {
    {
        const std::scoped_lock lock{shared_->mutex};
        shared_->current.cancel();
        if (shared_->asking) {
            shared_->answer = Resolution::cancel;
            shared_->asking = false;
        }
    }
    shared_->wake.notify_all();
}

void TransferQueue::cancel_all() {
    std::vector<QueuedJob> dropped;
    paused_ = false;
    {
        const std::scoped_lock lock{shared_->mutex};
        shared_->paused.store(false, std::memory_order_release);
        shared_->current.cancel();
        if (shared_->asking) {
            shared_->answer = Resolution::cancel;
            shared_->asking = false;
        }
        dropped.assign(std::make_move_iterator(shared_->jobs.begin()),
                       std::make_move_iterator(shared_->jobs.end()));
        shared_->jobs.clear();
    }
    shared_->wake.notify_all();
    for (QueuedJob& job : dropped) {
        auto request = std::make_shared<const TransferRequest>(std::move(job.request));
        loop_.post([this, alive = alive_, id = job.id, request = std::move(request)] {
            if (!*alive) {
                return;
            }
            --pending_;
            if (done_) {
                TransferResult result;
                result.cancelled = true;
                done_(id, *request, result);
            }
        });
    }
}

bool TransferQueue::cancel(TransferId id) {
    std::shared_ptr<const TransferRequest> dropped;
    {
        const std::scoped_lock lock{shared_->mutex};
        if (shared_->running_id == id) {
            shared_->current.cancel();
            if (shared_->asking) {
                shared_->answer = Resolution::cancel;
                shared_->asking = false;
            }
            shared_->wake.notify_all();
            return true;
        }
        const auto it = std::ranges::find(shared_->jobs, id, &QueuedJob::id);
        if (it == shared_->jobs.end()) {
            return false;
        }
        dropped = std::make_shared<const TransferRequest>(std::move(it->request));
        shared_->jobs.erase(it);
    }
    loop_.post([this, alive = alive_, id, request = std::move(dropped)] {
        if (!*alive) {
            return;
        }
        --pending_;
        if (pending_ == 0 && paused_) {
            set_paused(false);
        }
        if (done_) {
            TransferResult result;
            result.cancelled = true;
            done_(id, *request, result);
        }
    });
    return true;
}

void TransferQueue::set_paused(bool paused) {
    if (paused_ == paused) {
        return;
    }
    paused_ = paused;
    {
        const std::scoped_lock lock{shared_->mutex};
        shared_->paused.store(paused, std::memory_order_release);
    }
    shared_->wake.notify_all();
}

void TransferQueue::pause() {
    if (pending_ > 0) {
        set_paused(true);
    }
}

void TransferQueue::resume() { set_paused(false); }

void TransferQueue::toggle_pause() {
    if (paused_) {
        resume();
    } else {
        pause();
    }
}

bool TransferQueue::awaiting_answer() const {
    const std::scoped_lock lock{shared_->mutex};
    return shared_->asking && shared_->ask_posted;
}

void TransferQueue::work() {
    const std::shared_ptr<Shared> shared = shared_;
    for (;;) {
        core::CancelToken token;
        TransferId id = 0;
        std::shared_ptr<const TransferRequest> request;
        TransferCallbacks::Upload upload;
        {
            std::unique_lock lock{shared->mutex};
            shared->wake.wait(lock, [&] {
                return shared->stopping ||
                       (!shared->jobs.empty() && !shared->paused.load(std::memory_order_relaxed));
            });
            if (shared->stopping) {
                return;
            }
            id = shared->jobs.front().id;
            request =
                std::make_shared<const TransferRequest>(std::move(shared->jobs.front().request));
            shared->jobs.pop_front();
            shared->running_id = id;
            shared->current = token;
            upload = shared->upload;
        }

        auto last = std::chrono::steady_clock::now() - kProgressInterval;
        bool last_uploading = false;
        TransferCallbacks callbacks;
        callbacks.upload = std::move(upload);
        callbacks.progress = [&](const TransferProgress& progress) {
            const auto now = std::chrono::steady_clock::now();
            if (progress.uploading == last_uploading && now - last < kProgressInterval) {
                return;  // the loop thread redraws at most this often
            }
            last = now;
            last_uploading = progress.uploading;
            loop_.post([this, alive = alive_, id, request, progress] {
                if (*alive && progress_) {
                    progress_(id, *request, progress);
                }
            });
        };
        callbacks.wait_if_paused = [shared, token] {
            if (!shared->paused.load(std::memory_order_acquire)) {
                return;
            }
            std::unique_lock lock{shared->mutex};
            shared->wake.wait(lock, [&] {
                return !shared->paused.load(std::memory_order_relaxed) || shared->stopping ||
                       token.cancelled();
            });
        };
        callbacks.resolve = [&](const Conflict& conflict) {
            std::uint64_t question = 0;
            {
                const std::scoped_lock lock{shared->mutex};
                question = ++shared->question;
                shared->asking = true;
                shared->ask_posted = false;
                shared->answer.reset();
            }
            loop_.post([this, alive = alive_, shared, conflict, question] {
                if (!*alive) {
                    return;
                }
                {
                    const std::scoped_lock lock{shared->mutex};
                    if (!shared->asking || shared->question != question) {
                        return;  // cancelled before the loop thread saw the question
                    }
                }
                ask_(conflict, [shared, question](Resolution resolution) {
                    {
                        const std::scoped_lock lock{shared->mutex};
                        if (!shared->asking || shared->question != question) {
                            return;  // answered already, or cancelled
                        }
                        shared->answer = resolution;
                        shared->asking = false;
                    }
                    shared->wake.notify_all();
                });
            });
            std::unique_lock lock{shared->mutex};
            shared->ask_posted = true;
            shared->wake.wait(lock, [&] { return shared->answer.has_value() || shared->stopping; });
            if (shared->stopping) {
                shared->asking = false;
                return Resolution::cancel;
            }
            const Resolution resolution = *shared->answer;
            shared->answer.reset();
            return resolution;
        };

        TransferResult result;
        switch (request->kind) {
            case TransferKind::trash:
                result = run_trash(*request, token, callbacks);
                break;
            case TransferKind::restore:
                result = run_restore(*request, token, callbacks);
                break;
            case TransferKind::erase:
            case TransferKind::empty_trash:
                result = run_erase(*request, token, callbacks);
                break;
            case TransferKind::copy:
                // Out of an archive: extracted (0.9.0).
                result = find_archive(request->source) ? run_extract(*request, token, callbacks)
                                                       : run_transfer(*request, token, callbacks);
                break;
            case TransferKind::move:
                result = run_transfer(*request, token, callbacks);
                break;
            case TransferKind::compress:
                result = run_compress(*request, token, callbacks);
                break;
            case TransferKind::link:
                result = run_link(*request, token, callbacks);
                break;
        }
        {
            const std::scoped_lock lock{shared->mutex};
            shared->running_id = 0;
            shared->current = {};
        }
        loop_.post([this, alive = alive_, id, request, result = std::move(result)] {
            if (!*alive) {
                return;
            }
            --pending_;
            if (pending_ == 0 && paused_) {
                set_paused(false);
            }
            if (done_) {
                done_(id, *request, result);
            }
        });
    }
}

}  // namespace nordend::fs
