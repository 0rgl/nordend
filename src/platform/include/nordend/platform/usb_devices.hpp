#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <vector>

#include "nordend/core/event_loop.hpp"
#include "nordend/core/worker_pool.hpp"
#include "nordend/fs/places.hpp"

namespace nordend::platform {

inline constexpr std::size_t kMaxUdevFiles = 1024;
inline constexpr std::size_t kMaxUdevFileBytes = 64U * 1024U;
inline constexpr std::size_t kMaxUsbDevices = 64;
inline constexpr std::size_t kMaxUsbSerialBytes = 512;
inline constexpr std::size_t kMaxUsbNameBytes = 128;

// A cable-connected phone (MTP) or camera (PTP) discovered from /run/udev/data/c189:*.
struct UsbDevice {
    enum class Kind : std::uint8_t {
        phone,           // ID_MTP_DEVICE=1 -> mtp://
        camera,          // ID_GPHOTO2=1 without ID_MTP_DEVICE=1 -> gphoto2://
        phone_no_rules,  // ID_USB_INTERFACES contains :060101:, missing libmtp rules
    };

    Kind kind{Kind::phone};
    std::string id;      // stable key for drives_order and drives_hidden
    std::string serial;  // raw ID_SERIAL (may be empty for phone_no_rules)
    std::string uri;     // mtp://<escaped> or gphoto2://<escaped>; empty for phone_no_rules
    std::string name;    // sanitized display name, or fallback "Phone" / "Camera"
    bool fallback_name{false};

    bool operator==(const UsbDevice&) const = default;
};

// Encodes serial for mtp:// or gphoto2:// host, matching g_uri_escape_string(serial, NULL, FALSE).
[[nodiscard]] std::string escape_usb_serial(std::string_view serial);

// Parses one /run/udev/data/c189:* file (E:KEY=VALUE lines) into a UsbDevice, or nullopt when it
// is not a phone/camera or carries untrusted fields.
[[nodiscard]] std::optional<UsbDevice> parse_udev_usb_device(std::string_view text,
                                                             std::string_view fallback_id = {});

// Scans udev_data_dir (default /run/udev/data) for c189:* regular files and returns sorted,
// deduplicated phone and camera entries. Blocking: call from a worker.
[[nodiscard]] std::vector<UsbDevice> scan_udev_usb_devices(
    const std::filesystem::path& udev_data_dir = "/run/udev/data");

// Cheap check whether a raw uevent payload carries a NUL-delimited DEVTYPE=usb_device field.
[[nodiscard]] bool is_usb_device_uevent(std::span<const char> payload) noexcept;

// Appends detected phones and cameras to Section::drives in places.
[[nodiscard]] std::vector<fs::Place> with_usb_devices(std::vector<fs::Place> places,
                                                      std::span<const UsbDevice> devices);

// Watches USB phones and cameras via NETLINK_KOBJECT_UEVENT (udev group 2) and scans
// /run/udev/data/c189:* off the loop thread. Silently inactive when netlink or udev is absent.
//
// Loop thread only. Must not outlive the loop or pool.
class UsbDevices {
public:
    static constexpr std::chrono::milliseconds kDefaultCoalesce{std::chrono::milliseconds{50}};

    UsbDevices(core::EventLoop& loop, core::WorkerPool& pool, std::function<void()> changed,
               std::filesystem::path udev_data_dir = "/run/udev/data",
               std::chrono::milliseconds coalesce = kDefaultCoalesce);

    // For tests: takes ownership of an already-opened non-blocking datagram socket (e.g.
    // socketpair) and accepts uevents only from trusted_uid.
    UsbDevices(core::EventLoop& loop, core::WorkerPool& pool, std::function<void()> changed,
               std::filesystem::path udev_data_dir, int socket_fd, uid_t trusted_uid,
               std::chrono::milliseconds coalesce = kDefaultCoalesce);

    ~UsbDevices();

    UsbDevices(const UsbDevices&) = delete;
    UsbDevices& operator=(const UsbDevices&) = delete;
    UsbDevices(UsbDevices&&) = delete;
    UsbDevices& operator=(UsbDevices&&) = delete;

    [[nodiscard]] bool available() const noexcept { return fd_ >= 0; }

    [[nodiscard]] const std::vector<UsbDevice>& devices() const noexcept { return devices_; }

    // Count of completed directory scans (for coalescing and uid-filter tests).
    [[nodiscard]] std::uint64_t scan_count() const noexcept { return scan_count_; }

private:
    void init_socket(int fd, uid_t trusted_uid);
    void on_readable(short revents);
    void schedule_scan();
    void start_scan();
    void close_socket();

    core::EventLoop& loop_;
    core::WorkerPool& pool_;
    std::function<void()> changed_;
    std::filesystem::path udev_data_dir_;
    std::chrono::milliseconds coalesce_{kDefaultCoalesce};
    uid_t trusted_uid_{0};
    int fd_{-1};
    core::EventLoop::SourceId fd_source_{0};
    core::EventLoop::SourceId coalesce_timer_{0};
    std::vector<UsbDevice> devices_;
    std::uint64_t scan_count_{0};
    bool scanning_{false};
    bool scan_again_{false};
    std::shared_ptr<bool> alive_{std::make_shared<bool>(true)};
};

}  // namespace nordend::platform
