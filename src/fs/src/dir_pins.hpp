#pragma once

#include <fcntl.h>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_set>
#include <vector>

namespace nordend::fs {

// Keeps open O_PATH descriptors on directories touched by an operation so an external umount fails
// with EBUSY until the operation ends.
class DirPins {
public:
    DirPins() = default;

    explicit DirPins(const std::filesystem::path& path) { pin(path); }

    ~DirPins() {
        for (const int fd : fds_) {
            ::close(fd);
        }
    }

    DirPins(const DirPins&) = delete;
    DirPins& operator=(const DirPins&) = delete;
    DirPins(DirPins&&) = delete;
    DirPins& operator=(DirPins&&) = delete;

    void pin(const std::filesystem::path& path) {
        if (path.empty()) {
            return;
        }
        pin_fd(::open(path.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC));
    }

    void pin_entry(const std::filesystem::path& path) {
        if (path.empty()) {
            return;
        }
        struct stat info{};
        if (::lstat(path.c_str(), &info) != 0 || devices_.contains(info.st_dev)) {
            return;
        }
        const std::filesystem::path target = S_ISDIR(info.st_mode) ? path : path.parent_path();
        if (!target.empty()) {
            pin_fd(::open(target.c_str(), O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        }
    }

    void pin_entries(const std::filesystem::path& source, std::span<const std::string> names) {
        if (source.empty() || names.empty()) {
            return;
        }
        const int source_fd = ::open(source.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC);
        if (source_fd < 0) {
            return;
        }
        struct stat source_info{};
        if (::fstat(source_fd, &source_info) == 0 && !devices_.contains(source_info.st_dev)) {
            pin_fd(::fcntl(source_fd, F_DUPFD_CLOEXEC, 0));
        }
        std::string last_parent;
        bool has_parent = false;
        int last_fd = -1;
        for (const std::string& name : names) {
            if (name.empty()) {
                continue;
            }
            if (name.front() == '/') {
                pin_entry(std::filesystem::path{name});
                continue;
            }
            const std::size_t slash = name.rfind('/');
            if (slash == std::string::npos) {
                if (name == "." || name == "..") {
                    continue;
                }
                pin_dir_at(source_fd, name.c_str());
                continue;
            }
            const std::string_view parent{name.data(), slash};
            const std::string_view leaf{name.data() + slash + 1, name.size() - slash - 1};
            if (!has_parent || parent != last_parent) {
                if (last_fd >= 0) {
                    ::close(last_fd);
                }
                last_parent.assign(parent);
                has_parent = true;
                last_fd = open_below_nofollow(source_fd, parent);
                struct stat parent_info{};
                if (last_fd >= 0 && ::fstat(last_fd, &parent_info) == 0 &&
                    !devices_.contains(parent_info.st_dev)) {
                    pin_fd(::fcntl(last_fd, F_DUPFD_CLOEXEC, 0));
                }
            }
            if (last_fd >= 0 && !leaf.empty() && leaf != "." && leaf != "..") {
                pin_dir_at(last_fd, name.c_str() + slash + 1);
            }
        }
        if (last_fd >= 0) {
            ::close(last_fd);
        }
        ::close(source_fd);
    }

private:
    static int open_below_nofollow(int base, std::string_view rel) {
        int current = ::fcntl(base, F_DUPFD_CLOEXEC, 0);
        while (current >= 0 && !rel.empty()) {
            const std::size_t slash = rel.find('/');
            const std::string_view part = rel.substr(0, slash);
            rel = slash == std::string_view::npos ? std::string_view{} : rel.substr(slash + 1);
            if (part.empty() || part == ".") {
                continue;
            }
            if (part == "..") {
                ::close(current);
                return -1;
            }
            const std::string step{part};
            const int next =
                ::openat(current, step.c_str(), O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            ::close(current);
            current = next;
        }
        return current;
    }

    void pin_dir_at(int dir_fd, const char* name) {
        struct stat info{};
        if (::fstatat(dir_fd, name, &info, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISDIR(info.st_mode) ||
            devices_.contains(info.st_dev)) {
            return;
        }
        pin_fd(::openat(dir_fd, name, O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    }

    void pin_fd(int fd) {
        if (fd < 0) {
            return;
        }
        struct stat info{};
        if (::fstat(fd, &info) == 0 && !devices_.insert(info.st_dev).second) {
            ::close(fd);
            return;
        }
        fds_.push_back(fd);
    }

    std::vector<int> fds_;
    std::unordered_set<dev_t> devices_;
};

}  // namespace nordend::fs
