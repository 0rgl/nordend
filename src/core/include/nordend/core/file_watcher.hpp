#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "nordend/core/event_loop.hpp"

namespace nordend::core {

// Calls a handler on the loop thread when one file changes: written and closed, replaced by a
// rename, or removed. It watches the parent directory through inotify, so the file may not exist
// yet and atomic replacements are seen; the directory is created when missing (unless told not
// to: another program's folder, such as GTK's, is never made by Nordend). Events are
// coalesced: the handler runs once, settle after the last one, so a writer that saves in several
// steps is read only when it is done.
//
// Every FileWatcher of a loop shares one inotify instance (issue #57: the kernel allows 128 per
// user, and a window used to take one per file), and watchers of files in one directory share
// its watch. When the user has no instance left, watchers are made all the same and stay quiet
// (said once in the log), so that Nordend still starts.
//
// Made and destroyed on the loop thread. Must not outlive the loop. Not copyable or movable: the
// loop callbacks keep a pointer to it.
class FileWatcher {
public:
    using Handler = std::function<void()>;
    using Clock = std::chrono::steady_clock;

    static constexpr std::chrono::milliseconds kDefaultSettle{50};

    enum class Directory : std::uint8_t {
        create,    // made when missing
        existing,  // must exist: std::system_error otherwise
    };

    FileWatcher(EventLoop& loop, const std::filesystem::path& file, Handler handler,
                std::chrono::milliseconds settle = kDefaultSettle,
                Directory directory = Directory::create);
    FileWatcher(EventLoop& loop, const std::filesystem::path& folder,
                std::vector<std::string> names, Handler handler,
                std::chrono::milliseconds settle = kDefaultSettle,
                Directory directory = Directory::create);
    ~FileWatcher();

    FileWatcher(const FileWatcher&) = delete;
    FileWatcher& operator=(const FileWatcher&) = delete;
    FileWatcher(FileWatcher&&) = delete;
    FileWatcher& operator=(FileWatcher&&) = delete;

    // True while an inotify watch is active for this watcher's directory.
    [[nodiscard]] bool watching() const noexcept { return watch_ >= 0; }

private:
    class Shared;  // the loop's inotify instance

    // Something happened to names_, or events were lost: the handler runs settle_ after the last.
    void changed();
    void arm(std::chrono::milliseconds wait);
    void on_timer();

    EventLoop& loop_;
    std::vector<std::string> names_;  // file names inside the watched directory
    Handler handler_;
    std::chrono::milliseconds settle_;
    std::shared_ptr<Shared> shared_;
    int watch_{-1};                 // the directory's watch descriptor in shared_
    EventLoop::SourceId timer_{0};  // 0 = no change pending
    Clock::time_point last_event_;
};

// Follows config.toml and settings.toml beside it. When either file is a symbolic link pointing
// into another directory, watches that target directory too (recomputed after every reload), and
// coalesces events across all watched directories onto one settle timer.
class ConfigWatcher {
public:
    using Handler = FileWatcher::Handler;
    using Clock = FileWatcher::Clock;

    ConfigWatcher(EventLoop& loop, std::filesystem::path config_path, Handler handler,
                  std::chrono::milliseconds settle = FileWatcher::kDefaultSettle);
    ~ConfigWatcher();

    ConfigWatcher(const ConfigWatcher&) = delete;
    ConfigWatcher& operator=(const ConfigWatcher&) = delete;
    ConfigWatcher(ConfigWatcher&&) = delete;
    ConfigWatcher& operator=(ConfigWatcher&&) = delete;

private:
    void on_event();
    void arm(std::chrono::milliseconds wait);
    void on_timer();
    void sync_symlink_targets();

    EventLoop& loop_;
    std::filesystem::path config_path_;
    std::filesystem::path overlay_path_;
    std::filesystem::path main_dir_;
    Handler handler_;
    std::chrono::milliseconds settle_;
    std::unique_ptr<FileWatcher> main_watcher_;
    std::map<std::filesystem::path, std::vector<std::string>> target_specs_;
    std::vector<std::unique_ptr<FileWatcher>> target_watchers_;
    EventLoop::SourceId timer_{0};
    Clock::time_point last_event_;
};

}  // namespace nordend::core
