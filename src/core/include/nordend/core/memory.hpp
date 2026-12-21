#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "nordend/core/event_loop.hpp"

// Where the process's memory is, as the kernel, glibc and the GPU driver see it: a development
// report (ROADMAP 6.3b), not a feature.
namespace nordend::core {

struct MemoryReport {
    // /proc/self/smaps_rollup, bytes.
    std::uint64_t rss{0};
    std::uint64_t peak_rss{0};   // the most it has ever been (VmHWM, /proc/self/status)
    std::uint64_t anonymous{0};  // heap, thread stacks, anonymous mappings: Nordend's own
    std::uint64_t private_clean{0};
    std::uint64_t private_dirty{0};
    std::uint64_t shared{0};  // clean and dirty

    // Resident bytes by mapping (/proc/self/smaps), largest first: "[heap]", "[anon]",
    // "/dev/dri/renderD128", "libraries", "fonts", or a file's path.
    struct Mapping {
        std::string name;
        std::uint64_t rss{0};
        std::uint64_t anonymous{0};
    };

    std::vector<Mapping> mappings;

    // glibc's malloc (mallinfo2), bytes: what the program holds, and what malloc keeps although
    // freed (not given back to the system). All 0 under ASan or TSan: their malloc replaces it.
    std::uint64_t heap_arena{0};    // obtained with brk and in arenas
    std::uint64_t heap_mmapped{0};  // large blocks with their own mmap
    std::uint64_t heap_in_use{0};
    std::uint64_t heap_free{0};  // freed, kept by malloc

    // The GPU driver's view of this process (fdinfo of its DRM file, amdgpu and others),
    // bytes; nullopt when the driver does not say.
    std::optional<std::uint64_t> gpu_vram;
    std::optional<std::uint64_t> gpu_gtt;  // system memory the GPU maps
    std::optional<std::uint64_t> gpu_cpu;
};

// Makes malloc give large blocks back to the system as soon as they are freed: blocks of 16 MB or
// more get mappings of their own. glibc's default threshold grows with the blocks freed (up to
// 32 MB), so the 15-30 MB buffers of decoding photos end up in the worker threads' arenas, which
// it keeps: 430 MB after browsing a folder of ORF files, 21 MB of it in use (ROADMAP 6.3b). Call
// it first thing in main(), before any thread starts.
void give_back_large_blocks();

// Hands the free memory at the top of every malloc arena back to the system (malloc_trim): after
// letting go of many small blocks at once, such as the paths of finding files.
void give_back_free_memory();

// Coalesces memory-freeing events into a single deferred malloc_trim(0) once the loop has been
// quiet (no frames or input) for delay. On non-glibc (musl) the default constructor is a no-op
// and never arms a timer.
class IdleTrim {
public:
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;
    using NowFn = std::function<TimePoint()>;
    using ArmFn =
        std::function<EventLoop::SourceId(std::chrono::milliseconds, std::function<void()>)>;

    static constexpr std::chrono::milliseconds kDefaultDelay{2000};

    explicit IdleTrim(EventLoop& loop, std::chrono::milliseconds delay = kDefaultDelay);
    IdleTrim(
        EventLoop& loop, std::chrono::milliseconds delay, std::function<void()> action,
        NowFn now = [] { return Clock::now(); });
    ~IdleTrim();

    IdleTrim(const IdleTrim&) = delete;
    IdleTrim& operator=(const IdleTrim&) = delete;
    IdleTrim(IdleTrim&&) = delete;
    IdleTrim& operator=(IdleTrim&&) = delete;

    // Schedules a trim after delay of quiet; repeated calls coalesce into the single timer.
    void request();
    void request(TimePoint now);

    // Postpones a pending trim while frames or input arrive; cheap no-op when none is pending.
    void note_activity(TimePoint now);
    void note_activity();

    [[nodiscard]] bool pending() const noexcept { return pending_; }

    // Overrides EventLoop::add_timer() for tests (e.g. simulating timerfd_create failure).
    void set_arm_override(ArmFn arm) { arm_ = std::move(arm); }

private:
    void arm(std::chrono::milliseconds wait);
    void on_timer();

    EventLoop& loop_;
    std::chrono::milliseconds delay_;
    std::function<void()> action_;
    NowFn now_;
    ArmFn arm_;
    EventLoop::SourceId timer_{0};
    TimePoint last_activity_;
    bool pending_{false};
};

// Reads it now (a few files of /proc; a few milliseconds).
[[nodiscard]] MemoryReport read_memory_report();

// The report as lines for the log, sizes in MB.
[[nodiscard]] std::vector<std::string> describe(const MemoryReport& report);

}  // namespace nordend::core
