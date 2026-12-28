#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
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
inline constexpr std::uint32_t kUsbDeviceMajor = 189;
inline constexpr std::uint32_t kUsbProbeTimeoutMs = 500;

enum class UsbPresence : std::uint8_t {
    present,  // answered, or indeterminate (timeout, permission, other error)
    absent,   // EPROTO, EILSEQ, ENODEV, ESHUTDOWN, or missing device node
};

// Classifies errno from opening or USBDEVFS_CONTROL GET_STATUS on a USB device node.
[[nodiscard]] UsbPresence classify_usb_probe_errno(int err) noexcept;

// Expected major:minor for a Linux /dev/bus/usb/<busnum>/<devnum> char device.
[[nodiscard]] dev_t usb_device_rdev(std::uint32_t busnum, std::uint32_t devnum) noexcept;

// Probes usb_dev_dir/BBB/DDD with USB GET_STATUS (500 ms limit) without following symlinks,
// verifying S_ISCHR and the expected device number. Blocking: call off the loop thread.
[[nodiscard]] UsbPresence probe_usb_device(
    std::uint32_t busnum, std::uint32_t devnum,
    const std::filesystem::path& usb_dev_dir = "/dev/bus/usb") noexcept;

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
    std::uint32_t busnum{0};  // 1..999 from udev/sysfs BUSNUM, 0 if unknown
    std::uint32_t devnum{0};  // 1..128 from udev/sysfs DEVNUM, 0 if unknown

    [[nodiscard]] bool has_bus_address() const noexcept { return busnum != 0 && devnum != 0; }

    bool operator==(const UsbDevice&) const = default;
};

// Encodes serial for mtp:// or gphoto2:// host, matching g_uri_escape_string(serial, NULL, FALSE).
[[nodiscard]] std::string escape_usb_serial(std::string_view serial);

// Parses one /run/udev/data/c189:* file (E:KEY=VALUE lines) into a UsbDevice, or nullopt when it
// is not a phone/camera or carries untrusted fields.
[[nodiscard]] std::optional<UsbDevice> parse_udev_usb_device(std::string_view text,
                                                             std::string_view fallback_id = {});

// Scans udev_data_dir (default /run/udev/data) for c189:* regular files and returns sorted,
// deduplicated phone and camera entries. Reads BUSNUM/DEVNUM from
// sys_dev_char_dir/189:<minor>/uevent when absent from udev data (defaults to /sys/dev/char only
// for /run/udev/data). Blocking.
[[nodiscard]] std::vector<UsbDevice> scan_udev_usb_devices(
    const std::filesystem::path& udev_data_dir = "/run/udev/data",
    const std::filesystem::path& sys_dev_char_dir = {});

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
    using Clock = std::chrono::steady_clock;
    using ProbeFn = std::function<UsbPresence(std::uint32_t busnum, std::uint32_t devnum)>;
    using NowFn = std::function<Clock::time_point()>;

    static constexpr std::chrono::milliseconds kDefaultCoalesce{std::chrono::milliseconds{50}};
    static constexpr std::chrono::milliseconds kDefaultPollInterval{std::chrono::seconds{3}};
    static constexpr std::chrono::milliseconds kDefaultConfirmInterval{std::chrono::seconds{1}};

    struct MountedDevice {
        std::string uri;
        std::filesystem::path mount_point;

        bool operator==(const MountedDevice&) const = default;
    };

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

    // Updates phones and cameras currently mounted via gvfs; arms the 3 s poll timer only while at
    // least one probeable device is mounted.
    void set_mounted_devices(std::vector<MountedDevice> mounted);

    // Probes the mounted USB device covering path immediately; returns true when a probe runs or
    // joins an in-flight probe (done runs on the loop thread), false otherwise.
    bool probe_path(const std::filesystem::path& path, std::function<void(bool present)> done = {});

    // Re-probes any hidden (gone) devices still listed by udev at the same bus/device number.
    void recheck_gone();

    // For tests: overrides the USB presence probe, clock, and poll/confirm intervals.
    void set_presence_probe(ProbeFn probe, NowFn now = {},
                            std::chrono::milliseconds poll_interval = kDefaultPollInterval,
                            std::chrono::milliseconds confirm_interval = kDefaultConfirmInterval);

    [[nodiscard]] bool has_presence_timer() const noexcept {
        return poll_timer_ != 0 || confirm_timer_ != 0;
    }

    [[nodiscard]] std::uint64_t probe_count() const noexcept { return probe_count_; }

private:
    struct BusAddr {
        std::uint32_t busnum{0};
        std::uint32_t devnum{0};

        auto operator<=>(const BusAddr&) const = default;
    };

    struct ProbeEntry {
        bool in_flight{false};
        bool absent_once{false};
        Clock::time_point first_absent_at{};
        bool gone{false};
        std::vector<std::function<void(bool present)>> waiters;
    };

    void init_socket(int fd, uid_t trusted_uid);
    void on_readable(short revents);
    void schedule_scan();
    void start_scan();
    void close_socket();
    void rebuild_visible_devices();
    void prune_probe_state();
    void sync_presence_timers();
    void stop_presence_timers();
    void poll_mounted();
    void on_confirm_timer();
    void start_probe(BusAddr addr, std::function<void(bool present)> waiter = {});
    void on_probe_done(BusAddr addr, UsbPresence result);
    [[nodiscard]] bool has_raw_addr(BusAddr addr) const noexcept;
    [[nodiscard]] bool is_mounted_addr(BusAddr addr) const noexcept;
    [[nodiscard]] std::vector<BusAddr> mounted_visible_addrs() const;

    core::EventLoop& loop_;
    core::WorkerPool& pool_;
    std::function<void()> changed_;
    std::filesystem::path udev_data_dir_;
    std::chrono::milliseconds coalesce_{kDefaultCoalesce};
    uid_t trusted_uid_{0};
    int fd_{-1};
    core::EventLoop::SourceId fd_source_{0};
    core::EventLoop::SourceId coalesce_timer_{0};
    core::EventLoop::SourceId poll_timer_{0};
    core::EventLoop::SourceId confirm_timer_{0};
    std::vector<UsbDevice> raw_devices_;
    std::vector<UsbDevice> devices_;
    std::vector<MountedDevice> mounted_;
    std::map<BusAddr, ProbeEntry> probe_state_;
    ProbeFn probe_;
    NowFn now_;
    std::chrono::milliseconds poll_interval_{kDefaultPollInterval};
    std::chrono::milliseconds confirm_interval_{kDefaultConfirmInterval};
    std::uint64_t scan_count_{0};
    std::uint64_t probe_count_{0};
    bool scanning_{false};
    bool scan_again_{false};
    bool recheck_gone_on_scan_{false};
    std::shared_ptr<bool> alive_{std::make_shared<bool>(true)};
};

// Extracts mounted gvfs phone and camera entries from places for UsbDevices::set_mounted_devices.
[[nodiscard]] std::vector<UsbDevices::MountedDevice> mounted_usb_devices(
    std::span<const fs::Place> places);

}  // namespace nordend::platform
