#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <thread>

#include "nordend/core/event_loop.hpp"
#include "nordend/fs/transfer.hpp"

namespace nordend::fs {

using TransferId = std::uint64_t;

// Runs transfers one at a time, in order, on a thread of its own (a long copy does not hold a
// worker that thumbnails need). What happens reaches the loop thread: progress at most every
// kProgressInterval, each conflict as a question (the transfer waits for the answer), and the
// result. The queue may be paused (the running transfer waits between pieces or files, queued
// transfers wait to start) and any running or queued transfer may be cancelled by its id.
//
// Callbacks run on the loop thread. Destroying the queue cancels the transfer running (a question
// waiting is answered "cancel"), drops the others and joins the thread.
class TransferQueue {
public:
    static constexpr std::chrono::milliseconds kProgressInterval{100};

    using Progress = std::function<void(TransferId id, const TransferRequest& request,
                                        const TransferProgress& progress)>;
    // answer(resolution) may be called later, once; until then the transfer waits.
    using Ask =
        std::function<void(const Conflict& conflict, std::function<void(Resolution)> answer)>;
    using Done = std::function<void(TransferId id, const TransferRequest& request,
                                    const TransferResult& result)>;

    TransferQueue(core::EventLoop& loop, Progress progress, Ask ask, Done done);
    ~TransferQueue();

    TransferQueue(const TransferQueue&) = delete;
    TransferQueue& operator=(const TransferQueue&) = delete;
    TransferQueue(TransferQueue&&) = delete;
    TransferQueue& operator=(TransferQueue&&) = delete;

    TransferId submit(TransferRequest request);

    // Optional upload handler forwarded to TransferCallbacks::upload for subsequent transfers.
    void set_upload_handler(TransferCallbacks::Upload upload);

    // working(true) when transfers start to run, working(false) once they are done or stopped, or
    // the last of their threads waits because of a pause or a question. Loop thread.
    void set_working_handler(std::function<void(bool working)> working) {
        working_changed_ = std::move(working);
    }

    // Stops the transfer running (what is done stays done); the queued ones go on.
    void cancel();

    // Stops the transfer running, drops every queued one (delivering cancelled results) and clears
    // pause so nothing starts after it.
    void cancel_all();

    // Stops the transfer with id: if running, cancels it (as cancel()); if waiting in the queue,
    // removes it and delivers a cancelled result to done(). Returns false if id is already done or
    // unknown.
    bool cancel(TransferId id);

    // Pauses or resumes the queue (0 CPU while paused). A finished or empty queue resets pause so
    // a later transfer starts right away.
    void pause();
    void resume();
    void toggle_pause();

    [[nodiscard]] bool paused() const noexcept { return paused_; }

    // Transfers submitted and not done yet, the one running included (loop thread).
    [[nodiscard]] std::size_t pending() const noexcept { return pending_; }

    // A conflict question has been posted to the loop and not yet answered or cancelled (tests).
    [[nodiscard]] bool awaiting_answer() const;

private:
    struct Shared;

    void work();
    void set_paused(bool paused);
    void update_working();

    core::EventLoop& loop_;
    Progress progress_;
    Ask ask_;
    Done done_;
    std::function<void(bool)> working_changed_;
    TransferId next_id_{1};
    std::size_t pending_{0};
    bool paused_{false};
    bool working_{false};
    std::shared_ptr<Shared> shared_;  // what the thread and the loop both touch
    std::shared_ptr<bool> alive_{std::make_shared<bool>(true)};
    std::thread thread_;  // last: started once everything else is ready
};

}  // namespace nordend::fs
