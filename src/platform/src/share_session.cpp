#include "nordend/platform/share_session.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <functional>
#include <set>
#include <string>
#include <string_view>
#include <sys/file.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#include "nordend/core/event_loop.hpp"
#include "nordend/fs/measure.hpp"
#include "nordend/fs/places.hpp"
#include "nordend/platform/dbus/connection.hpp"
#include "nordend/platform/dbus/message.hpp"
#include "nordend/platform/dbus/names.hpp"
#include "nordend/platform/dbus/writer.hpp"
#include "nordend/platform/dbus_loop.hpp"

namespace nordend::platform {
namespace {

constexpr const char* kStateDirName = "nordend";
constexpr const char* kWindowLockName = "windows.lock";
constexpr const char* kLedgerFileName = "session-shares";
constexpr std::size_t kMaxLedgerBytes = 64U * 1024U;
constexpr std::size_t kMaxLedgerEntries = 256U;
constexpr std::size_t kMaxMountPointBytes = 4096U;
constexpr int kWindowLockRetryMs = 300;
constexpr int kLedgerLockRetryMs = 200;
constexpr std::chrono::milliseconds kBusyRetry{300};

constexpr std::string_view kGvfsDaemon = "org.gtk.vfs.Daemon";
constexpr std::string_view kMountTrackerPath = "/org/gtk/vfs/mounttracker";
constexpr std::string_view kMountTracker = "org.gtk.vfs.MountTracker";
constexpr std::string_view kMountIface = "org.gtk.vfs.Mount";

std::filesystem::path default_runtime_dir() {
    const char* const dir = std::getenv("XDG_RUNTIME_DIR");  // NOLINT(concurrency-mt-unsafe)
    return (dir != nullptr && dir[0] == '/') ? std::filesystem::path{dir} : std::filesystem::path{};
}

bool valid_mount_point_text(std::string_view text) {
    if (text.empty()) {
        return true;
    }
    const bool has_ctrl = std::ranges::any_of(text, [](char c) {
        const auto byte = static_cast<unsigned char>(c);
        return byte < 0x20U || byte == 0x7FU;
    });
    if (text.front() != '/' || text.size() > kMaxMountPointBytes || has_ctrl) {
        return false;
    }
    const std::filesystem::path path{text};
    return std::ranges::none_of(path, [](const std::filesystem::path& p) { return p == ".."; });
}

// Component-wise prefix test on normalized absolute paths.
bool path_within(const std::filesystem::path& path, const std::filesystem::path& root) {
    if (path.empty() || root.empty() || !path.is_absolute() || !root.is_absolute()) {
        return false;
    }
    const std::filesystem::path norm_path = path.lexically_normal();
    const std::filesystem::path norm_root = root.lexically_normal();
    auto p = norm_path.begin();
    for (auto r = norm_root.begin(); r != norm_root.end(); ++r, ++p) {
        if (r->empty()) {
            continue;
        }
        if (p == norm_path.end() || *p != *r) {
            return false;
        }
    }
    return true;
}

bool flock_retry(int fd, int op, int max_ms) {
    for (int waited = 0;; ++waited) {
        if (::flock(fd, op | LOCK_NB) == 0) {
            return true;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno != EWOULDBLOCK || waited >= max_ms) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
}

bool read_fd_bounded(int fd, std::string& out) {
    out.clear();
    if (::lseek(fd, 0, SEEK_SET) != 0) {
        return false;
    }
    std::array<char, 4096> buf{};
    while (out.size() < kMaxLedgerBytes) {
        const std::size_t want = std::min(buf.size(), kMaxLedgerBytes - out.size());
        const ssize_t n = ::read(fd, buf.data(), want);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (n == 0) {
            break;
        }
        out.append(buf.data(), static_cast<std::size_t>(n));
    }
    return true;
}

bool write_fd_replace(int fd, std::string_view text) {
    if (::lseek(fd, 0, SEEK_SET) != 0) {
        return false;
    }
    std::size_t written = 0;
    while (written < text.size()) {
        const ssize_t n = ::write(fd, text.data() + written, text.size() - written);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        written += static_cast<std::size_t>(n);
    }
    return ::ftruncate(fd, static_cast<off_t>(written)) == 0;
}

}  // namespace

bool is_disconnectable_share_type(std::string_view type) noexcept {
    return type == "smb-share" || type == "smb-server" || type == "sftp" || type == "ssh" ||
           type == "ftp" || type == "ftps" || type == "ftpis" || type == "dav" || type == "davs";
}

ShareSession::ShareSession(bool hold_window_lock)
    : ShareSession(default_runtime_dir(), hold_window_lock) {}

ShareSession::ShareSession(std::filesystem::path runtime_dir, bool hold_window_lock,
                           std::filesystem::path mountinfo_path)
    : runtime_dir_{std::move(runtime_dir)},
      mountinfo_path_{std::move(mountinfo_path)},
      window_lock_wanted_{hold_window_lock} {
    if (window_lock_wanted_) {
        // Non-blocking at startup so a closing last window never delays opening a new one.
        static_cast<void>(ensure_window_lock(0));
    }
}

dbus::UniqueFd ShareSession::open_state_dir(bool create_dir, bool* missing) const {
    if (missing != nullptr) {
        *missing = false;
    }
    if (runtime_dir_.empty() || !runtime_dir_.is_absolute()) {
        return {};
    }
    const dbus::UniqueFd base_fd{
        ::open(runtime_dir_.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)};
    if (!base_fd) {
        if (missing != nullptr && !create_dir && errno == ENOENT) {
            *missing = true;
        }
        return {};
    }
    struct stat base_st{};
    if (::fstat(base_fd.get(), &base_st) != 0 || !S_ISDIR(base_st.st_mode) ||
        base_st.st_uid != ::geteuid()) {
        return {};
    }
    if (create_dir && ::mkdirat(base_fd.get(), kStateDirName, 0700) != 0 && errno != EEXIST) {
        return {};
    }
    dbus::UniqueFd dir_fd{
        ::openat(base_fd.get(), kStateDirName, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)};
    if (!dir_fd) {
        if (missing != nullptr && !create_dir && errno == ENOENT) {
            *missing = true;
        }
        return {};
    }
    struct stat dir_st{};
    if (::fstat(dir_fd.get(), &dir_st) != 0 || !S_ISDIR(dir_st.st_mode) ||
        dir_st.st_uid != ::geteuid()) {
        return {};
    }
    if ((dir_st.st_mode & 0777U) != 0700U && ::fchmod(dir_fd.get(), 0700) != 0) {
        return {};
    }
    return dir_fd;
}

dbus::UniqueFd ShareSession::open_secure_file(int dir_fd, const char* name, bool create,
                                              bool* missing) {
    if (missing != nullptr) {
        *missing = false;
    }
    const int flags = O_RDWR | O_NOFOLLOW | O_CLOEXEC | (create ? O_CREAT : 0);
    dbus::UniqueFd fd{::openat(dir_fd, name, flags, 0600)};
    if (!fd) {
        if (missing != nullptr && errno == ENOENT) {
            *missing = true;
        }
        return {};
    }
    struct stat st{};
    if (::fstat(fd.get(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != ::geteuid()) {
        return {};
    }
    if ((st.st_mode & 0777U) != 0600U && ::fchmod(fd.get(), 0600) != 0) {
        return {};
    }
    return fd;
}

bool ShareSession::ensure_window_lock(int max_ms) {
    if (window_fd_.valid()) {
        return true;
    }
    if (!window_lock_wanted_) {
        return false;
    }
    const dbus::UniqueFd dir_fd = open_state_dir(/*create_dir=*/true);
    if (!dir_fd) {
        return false;
    }
    dbus::UniqueFd fd = open_secure_file(dir_fd.get(), kWindowLockName, /*create=*/true);
    if (!fd || !flock_retry(fd.get(), LOCK_SH, max_ms)) {
        return false;
    }
    window_fd_ = std::move(fd);
    return true;
}

bool ShareSession::edit_ledger(bool create,
                               const std::function<bool(std::vector<LedgerEntry>&)>& edit,
                               bool* missing) {
    if (missing != nullptr) {
        *missing = false;
    }
    const dbus::UniqueFd dir_fd = open_state_dir(create, missing);
    if (!dir_fd) {
        return false;
    }
    const dbus::UniqueFd ledger_fd =
        open_secure_file(dir_fd.get(), kLedgerFileName, create, missing);
    if (!ledger_fd || !flock_retry(ledger_fd.get(), LOCK_EX, kLedgerLockRetryMs)) {
        return false;
    }

    std::string raw;
    if (!read_fd_bounded(ledger_fd.get(), raw)) {
        return false;
    }

    std::vector<LedgerEntry> entries;
    std::string_view rest = raw;
    while (!rest.empty() && entries.size() < kMaxLedgerEntries) {
        const std::size_t nl = rest.find('\n');
        const std::string_view line = nl == std::string_view::npos ? rest : rest.substr(0, nl);
        rest.remove_prefix(nl == std::string_view::npos ? rest.size() : nl + 1);
        if (line.empty()) {
            continue;
        }
        std::array<std::string_view, 5> fields{};
        std::size_t pos = 0;
        bool ok = true;
        for (std::size_t i = 0; i < 5; ++i) {
            const std::size_t tab = line.find('\t', pos);
            if ((i < 4) != (tab != std::string_view::npos)) {
                ok = false;
                break;
            }
            fields[i] =
                tab == std::string_view::npos ? line.substr(pos) : line.substr(pos, tab - pos);
            pos = tab + 1;
        }
        if (!ok || fields[0] != "v1") {
            continue;
        }
        const bool keep = fields[1] == "keep";
        if ((!keep && fields[1] != "own") || !dbus::is_bus_name(fields[2]) ||
            !dbus::is_object_path(fields[3]) || !valid_mount_point_text(fields[4])) {
            continue;
        }
        const auto existing = std::ranges::find_if(entries, [&](const LedgerEntry& e) {
            return e.share.dbus_id == fields[2] && e.share.object_path == fields[3];
        });
        if (existing != entries.end()) {
            existing->keep = existing->keep || keep;
            if (existing->share.mount_point.empty() && !fields[4].empty()) {
                existing->share.mount_point = std::filesystem::path{fields[4]}.lexically_normal();
            }
            continue;
        }
        entries.push_back(LedgerEntry{
            .share =
                SessionShare{
                    .dbus_id = std::string{fields[2]},
                    .object_path = std::string{fields[3]},
                    .mount_point = fields[4].empty()
                                       ? std::filesystem::path{}
                                       : std::filesystem::path{fields[4]}.lexically_normal(),
                },
            .keep = keep,
        });
    }

    if (!edit(entries)) {
        return true;
    }

    std::string serialized;
    const std::size_t count = std::min(entries.size(), kMaxLedgerEntries);
    for (std::size_t i = 0; i < count; ++i) {
        const LedgerEntry& e = entries[i];
        serialized += std::format("v1\t{}\t{}\t{}\t{}\n", e.keep ? "keep" : "own", e.share.dbus_id,
                                  e.share.object_path, e.share.mount_point.string());
    }
    return write_fd_replace(ledger_fd.get(), serialized);
}

void ShareSession::record_mount(const GvfsMount& mount) {
    if (!is_disconnectable_share_type(mount.spec.type()) || !dbus::is_bus_name(mount.dbus_id) ||
        !dbus::is_object_path(mount.object_path)) {
        return;
    }
    const std::filesystem::path norm_mp = mount.fuse_mountpoint.empty()
                                              ? std::filesystem::path{}
                                              : mount.fuse_mountpoint.lexically_normal();
    if (!valid_mount_point_text(norm_mp.string())) {
        return;
    }
    static_cast<void>(ensure_window_lock(kWindowLockRetryMs));
    static_cast<void>(edit_ledger(/*create=*/true, [&](std::vector<LedgerEntry>& entries) {
        const auto it = std::ranges::find_if(entries, [&](const LedgerEntry& e) {
            return e.share.dbus_id == mount.dbus_id && e.share.object_path == mount.object_path;
        });
        if (it != entries.end()) {
            if (it->share.mount_point.empty() && !norm_mp.empty()) {
                it->share.mount_point = norm_mp;
                return true;
            }
            return false;
        }
        if (entries.size() >= kMaxLedgerEntries) {
            return false;
        }
        entries.push_back(LedgerEntry{
            .share = {.dbus_id = mount.dbus_id,
                      .object_path = mount.object_path,
                      .mount_point = norm_mp},
            .keep = false,
        });
        return true;
    }));
}

void ShareSession::forget_mount(std::string_view dbus_id, std::string_view object_path) {
    if (!dbus::is_bus_name(dbus_id) || !dbus::is_object_path(object_path)) {
        return;
    }
    static_cast<void>(edit_ledger(/*create=*/false, [&](std::vector<LedgerEntry>& entries) {
        return std::erase_if(entries, [&](const LedgerEntry& e) {
                   return e.share.dbus_id == dbus_id && e.share.object_path == object_path;
               }) > 0;
    }));
}

void ShareSession::keep_mount(std::string_view dbus_id, std::string_view object_path) {
    if (!dbus::is_bus_name(dbus_id) || !dbus::is_object_path(object_path)) {
        return;
    }
    static_cast<void>(ensure_window_lock(kWindowLockRetryMs));
    bool missing = false;
    const bool ok = edit_ledger(
        /*create=*/false,
        [&](std::vector<LedgerEntry>& entries) {
            bool changed = false;
            for (LedgerEntry& e : entries) {
                if (e.share.dbus_id == dbus_id && e.share.object_path == object_path && !e.keep) {
                    e.keep = true;
                    changed = true;
                }
            }
            return changed;
        },
        &missing);
    if (!ok && !missing) {
        keep_failed_ = true;
    }
}

void ShareSession::keep_for_paths(std::span<const std::filesystem::path> paths) {
    if (paths.empty()) {
        return;
    }
    static_cast<void>(ensure_window_lock(kWindowLockRetryMs));
    bool missing = false;
    const bool ok = edit_ledger(
        /*create=*/false,
        [&](std::vector<LedgerEntry>& entries) {
            const bool any_unmarked = std::ranges::any_of(entries, [](const LedgerEntry& e) {
                return !e.keep && !e.share.mount_point.empty();
            });
            if (!any_unmarked) {
                return false;
            }
            std::string mountinfo;
            bool mountinfo_loaded = false;
            std::vector<std::filesystem::path> resolved;
            resolved.reserve(paths.size());
            const auto resolved_paths = [&]() -> const std::vector<std::filesystem::path>& {
                if (!mountinfo_loaded) {
                    mountinfo_loaded = true;
                    mountinfo = fs::read_proc_file(mountinfo_path_);
                    for (const std::filesystem::path& p : paths) {
                        std::filesystem::path r = fs::resolve_local_path(mountinfo, p, true);
                        if (!r.empty()) {
                            resolved.push_back(std::move(r));
                        }
                    }
                }
                return resolved;
            };
            bool changed = false;
            for (LedgerEntry& e : entries) {
                if (e.keep || e.share.mount_point.empty()) {
                    continue;
                }
                const bool direct = std::ranges::any_of(paths, [&](const std::filesystem::path& p) {
                    return path_within(p, e.share.mount_point);
                });
                const bool via_link =
                    !direct &&
                    std::ranges::any_of(resolved_paths(), [&](const std::filesystem::path& p) {
                        return path_within(p, e.share.mount_point);
                    });
                if (direct || via_link) {
                    e.keep = true;
                    changed = true;
                }
            }
            return changed;
        },
        &missing);
    if (!ok && !missing) {
        keep_failed_ = true;
    }
}

std::vector<SessionShare> ShareSession::take_for_quit() {
    if (!ensure_window_lock(kWindowLockRetryMs)) {
        return {};
    }
    // Non-blocking upgrade succeeds only when no other normal window holds a shared lock.
    const bool is_last = flock_retry(window_fd_.get(), LOCK_EX, 0);
    if (!is_last) {
        window_fd_.reset();
        return {};
    }

    std::vector<SessionShare> result;
    static_cast<void>(edit_ledger(/*create=*/false, [&](std::vector<LedgerEntry>& entries) {
        if (!keep_failed_) {
            for (const LedgerEntry& e : entries) {
                if (!e.keep) {
                    result.push_back(e.share);
                }
            }
        }
        const bool had = !entries.empty();
        entries.clear();
        return had;
    }));
    window_fd_.reset();
    return keep_failed_ ? std::vector<SessionShare>{} : result;
}

std::size_t disconnect_session_shares(std::span<const SessionShare> shares,
                                      std::chrono::milliseconds timeout,
                                      const dbus::Address* bus_address,
                                      const std::filesystem::path& gvfs_root) {
    if (shares.empty() || timeout <= std::chrono::milliseconds{0}) {
        return 0;
    }

    dbus::Address addr;
    if (bus_address != nullptr) {
        addr = *bus_address;
    } else {
        const auto resolved = dbus::session_bus_address();
        if (!resolved) {
            return 0;
        }
        addr = *resolved;
    }

    std::size_t unmounted = 0;
    std::size_t pending = 0;
    bool list_sent = false;

    auto connected = dbus::Connection::connect(addr);
    if (!connected) {
        return 0;
    }
    dbus::Connection& conn = **connected;

    const std::filesystem::path effective_root =
        gvfs_root.empty() ? default_gvfs_root() : gvfs_root;
    core::EventLoop loop;
    DbusLoop bus{loop, conn, "gvfs-quit", /*log_loss=*/false};
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    const auto remaining_ms = [&] {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now());
        return std::max(left, std::chrono::milliseconds{1});
    };

    const core::EventLoop::SourceId timer =
        loop.add_timer(timeout, std::chrono::milliseconds{0}, [&loop] { loop.quit(0); });
    bus.set_lost_handler([&loop] { loop.quit(0); });

    const auto settled = [&] {
        if (pending > 0) {
            --pending;
        }
        if (pending == 0) {
            loop.quit(0);
        }
    };
    // A read cancelled with the window may hold its file a moment longer: a busy share is asked
    // once more.
    std::function<bool(const std::string&, const std::string&, bool)> unmount;
    unmount = [&](const std::string& dbus_id, const std::string& object_path, bool again) {
        dbus::Writer body;
        if (!body.string("") || !body.object_path("/") || !body.uint32(0U)) {
            return false;
        }
        const dbus::CallParams params{
            .destination = dbus_id,
            .path = object_path,
            .interface = kMountIface,
            .member = "Unmount",
            .flags = dbus::kNoAutoStart,
            .timeout = remaining_ms(),
        };
        const auto sent = conn.call(
            params, body,
            [&, dbus_id, object_path,
             again](std::expected<dbus::ReceivedMessage, dbus::CallError> reply) {
                if (reply) {
                    ++unmounted;
                } else if (again && is_busy_error(reply.error())) {
                    loop.add_timer(kBusyRetry, std::chrono::milliseconds{0},
                                   [&, dbus_id, object_path] {
                                       if (!unmount(dbus_id, object_path, /*again=*/false)) {
                                           settled();
                                           return;
                                       }
                                       bus.sync();
                                   });
                    return;
                }
                settled();
            });
        return sent.has_value();
    };

    const auto start_list = [&] {
        if (list_sent) {
            return;
        }
        list_sent = true;
        dbus::Writer body;
        if (!body.boolean(true)) {
            loop.quit(0);
            return;
        }
        const dbus::CallParams params{
            .destination = kGvfsDaemon,
            .path = kMountTrackerPath,
            .interface = kMountTracker,
            .member = "ListMounts2",
            .flags = dbus::kNoAutoStart,
            .timeout = remaining_ms(),
        };
        const auto sent = conn.call(
            params, body, [&](std::expected<dbus::ReceivedMessage, dbus::CallError> reply) {
                if (!reply) {
                    loop.quit(0);
                    return;
                }
                const auto parsed = parse_gvfs_mounts(reply->view, effective_root);
                if (!parsed) {
                    loop.quit(0);
                    return;
                }
                std::set<std::pair<std::string, std::string>> queued;
                for (const SessionShare& target : shares) {
                    const auto live = std::ranges::find_if(*parsed, [&](const GvfsMount& m) {
                        return m.dbus_id == target.dbus_id && m.object_path == target.object_path &&
                               is_disconnectable_share_type(m.spec.type());
                    });
                    if (live == parsed->end() ||
                        !queued.emplace(live->dbus_id, live->object_path).second) {
                        continue;
                    }
                    if (unmount(live->dbus_id, live->object_path, /*again=*/true)) {
                        ++pending;
                    }
                }
                if (pending == 0) {
                    loop.quit(0);
                    return;
                }
                bus.sync();
            });
        if (!sent) {
            loop.quit(0);
            return;
        }
        bus.sync();
    };

    conn.set_ready_handler([&] { start_list(); });
    if (conn.ready()) {
        start_list();
    }
    loop.run();
    loop.remove(timer);
    conn.set_ready_handler({});
    conn.close();
    return unmounted;
}

}  // namespace nordend::platform
