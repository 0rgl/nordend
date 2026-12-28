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
#include "nordend/fs/undo_batch.hpp"

namespace nordend::fs {
namespace {

struct QueuedJob {
    TransferId id{0};
    TransferRequest request;
};

TransferResult run_one(const TransferRequest& request, const core::CancelToken& token,
                       const TransferCallbacks& callbacks) {
    switch (request.kind) {
        case TransferKind::trash:
            return run_trash(request, token, callbacks);
        case TransferKind::restore:
            return run_restore(request, token, callbacks);
        case TransferKind::erase:
        case TransferKind::empty_trash:
            return run_erase(request, token, callbacks);
        case TransferKind::copy:
            // Out of an archive: extracted (0.9.0).
            return find_archive(request.source) ? run_extract(request, token, callbacks)
                                                : run_transfer(request, token, callbacks);
        case TransferKind::move:
            break;
        case TransferKind::compress:
            return run_compress(request, token, callbacks);
        case TransferKind::swap:
            return run_swap(request, token, callbacks);
        case TransferKind::link:
            return run_link(request, token, callbacks);
    }
    return run_transfer(request, token, callbacks);
}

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
    std::atomic<bool> asked{false};  // the question is on screen
    std::atomic<int> at_work{0};     // threads of the running transfer that wait for nothing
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
    update_working();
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
    update_working();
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
        std::unique_lock lock{shared_->mutex};
        if (shared_->running_id == id) {
            shared_->current.cancel();
            if (shared_->asking) {
                shared_->answer = Resolution::cancel;
                shared_->asking = false;
            }
            lock.unlock();
            shared_->wake.notify_all();
            update_working();
            return true;
        }
        const auto it = std::ranges::find(shared_->jobs, id, &QueuedJob::id);
        if (it == shared_->jobs.end()) {
            return false;
        }
        dropped = std::make_shared<const TransferRequest>(std::move(it->request));
        shared_->jobs.erase(it);
    }
    if (dropped->batch) {
        dropped->batch->stop();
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
        shared_->paused.store(paused);
    }
    shared_->wake.notify_all();
    update_working();
}

void TransferQueue::update_working() {
    bool working = false;
    {
        const std::scoped_lock lock{shared_->mutex};
        if (shared_->running_id == 0) {
            working = !shared_->jobs.empty() && !shared_->paused.load();  // the next one starts
        } else if (!shared_->current.cancelled()) {
            working = shared_->at_work.load() > 0 || (!shared_->paused.load() && !shared_->asked);
        }
    }
    if (working_ == working) {
        return;
    }
    working_ = working;
    if (working_changed_) {
        working_changed_(working);
    }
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
    const auto post_working = [this] {
        loop_.post([this, alive = alive_] {
            if (*alive) {
                update_working();
            }
        });
    };
    const auto at_work = [shared, post_working](bool on) {
        const int before = shared->at_work.fetch_add(on ? 1 : -1);
        // Told only when it matters: threads also run out of files while the next are looked at.
        if (before == (on ? 0 : 1) && (shared->paused.load() || shared->asked.load())) {
            post_working();
        }
    };
    bool ran = false;
    for (;;) {
        core::CancelToken token;
        TransferId id = 0;
        std::shared_ptr<const TransferRequest> request;
        TransferCallbacks::Upload upload;
        {
            std::unique_lock lock{shared->mutex};
            const auto ready = [&] {
                return shared->stopping ||
                       (!shared->jobs.empty() && !shared->paused.load(std::memory_order_relaxed));
            };
            if (ran && !ready()) {
                post_working();
            }
            shared->wake.wait(lock, ready);
            if (shared->stopping) {
                return;
            }
            id = shared->jobs.front().id;
            request =
                std::make_shared<const TransferRequest>(std::move(shared->jobs.front().request));
            shared->jobs.pop_front();
            shared->running_id = id;
            shared->current = token;
            shared->at_work = 1;
            upload = shared->upload;
        }
        ran = true;
        post_working();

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
        callbacks.at_work = at_work;
        callbacks.wait_if_paused = [shared, token, at_work] {
            if (!shared->paused.load(std::memory_order_acquire) || token.cancelled()) {
                return;
            }
            at_work(false);
            {
                std::unique_lock lock{shared->mutex};
                shared->wake.wait(lock, [&] {
                    return !shared->paused.load(std::memory_order_relaxed) || shared->stopping ||
                           token.cancelled();
                });
            }
            at_work(true);
        };
        callbacks.resolve = [&](const Conflict& conflict) {
            at_work(false);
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
                {
                    // An answer given for the rest comes at once: nobody was asked.
                    const std::scoped_lock lock{shared->mutex};
                    shared->asked = shared->asking && shared->question == question;
                }
                update_working();
            });
            std::unique_lock lock{shared->mutex};
            shared->ask_posted = true;
            shared->wake.wait(lock, [&] { return shared->answer.has_value() || shared->stopping; });
            at_work(true);
            if (shared->stopping) {
                shared->asking = false;
                return Resolution::cancel;
            }
            const Resolution resolution = *shared->answer;
            shared->answer.reset();
            if (shared->asked.exchange(false)) {
                post_working();
            }
            return resolution;
        };

        const auto run = [&token, &callbacks](const TransferRequest& now) {
            return run_one(now, token, callbacks);
        };
        TransferResult result = request->batch ? request->batch->run(*request, run) : run(*request);
        if (request->batch && token.cancelled()) {
            request->batch->stop();  // also when it came too late for this one
        }
        {
            const std::scoped_lock lock{shared->mutex};
            shared->running_id = 0;
            shared->current = {};
            shared->asked = false;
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
