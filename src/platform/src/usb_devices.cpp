#include "nordend/platform/usb_devices.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <format>
#include <linux/netlink.h>
#include <linux/usbdevice_fs.h>
#include <memory>
#include <poll.h>
#include <string>
#include <string_view>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <unordered_set>
#include <utility>
#include <vector>

#include "nordend/core/i18n.hpp"
#include "nordend/core/utf8.hpp"

namespace nordend::platform {
namespace {

#ifdef __GLIBC__
using IoctlRequest = unsigned long;
#else
using IoctlRequest = int;  // musl
#endif

constexpr std::uint32_t kUdevNetlinkGroup = 2;
constexpr std::size_t kMaxUeventBytes = 16U * 1024U;
constexpr std::size_t kMaxUeventsPerDrain = 256;
constexpr std::size_t kMaxRawValueBytes = 1024;
constexpr std::uint32_t kMaxUsbBusNum = 999;
constexpr std::uint32_t kMaxUsbDevNum = 128;
constexpr std::uint8_t kUsbReqDirIn = 0x80U;
constexpr std::uint8_t kUsbReqGetStatus = 0x00U;
constexpr std::chrono::milliseconds kMinConfirmRetry{5};

bool parse_usb_uint(std::string_view text, std::uint32_t max_value, std::uint32_t& out) noexcept {
    if (text.empty() || text.size() > 6) {
        return false;
    }
    std::uint32_t val = 0;
    for (const char ch : text) {
        if (ch < '0' || ch > '9') {
            return false;
        }
        val = (val * 10U) + static_cast<std::uint32_t>(ch - '0');
        if (val > max_value) {
            return false;
        }
    }
    if (val == 0) {
        return false;
    }
    out = val;
    return true;
}

bool read_sysfs_usb_address(const std::filesystem::path& sys_dev_char_dir, std::uint64_t minor_num,
                            std::uint32_t& busnum, std::uint32_t& devnum) {
    const std::filesystem::path uevent =
        sys_dev_char_dir / std::format("{}:{}", kUsbDeviceMajor, minor_num) / "uevent";
    const int fd = ::open(uevent.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        return false;
    }
    struct stat info{};
    if (::fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) ||
        info.st_size > static_cast<off_t>(kMaxUdevFileBytes)) {
        ::close(fd);
        return false;
    }
    std::string text;
    std::array<char, 4096> buf{};
    for (;;) {
        const ssize_t got = ::read(fd, buf.data(), buf.size());
        if (got < 0 && errno == EINTR) {
            continue;
        }
        if (got < 0) {
            ::close(fd);
            return false;
        }
        if (got == 0) {
            break;
        }
        if (text.size() + static_cast<std::size_t>(got) > kMaxUdevFileBytes) {
            ::close(fd);
            return false;
        }
        text.append(buf.data(), static_cast<std::size_t>(got));
    }
    ::close(fd);

    std::string_view rest = text;
    std::string_view bus_raw;
    std::string_view dev_raw;
    while (!rest.empty()) {
        const std::size_t nl = rest.find('\n');
        std::string_view line = rest.substr(0, nl);
        rest = nl == std::string_view::npos ? std::string_view{} : rest.substr(nl + 1);
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }
        if (line.starts_with("BUSNUM=")) {
            bus_raw = line.substr(7);
        } else if (line.starts_with("DEVNUM=")) {
            dev_raw = line.substr(7);
        }
    }
    std::uint32_t b = 0;
    std::uint32_t d = 0;
    if (!parse_usb_uint(bus_raw, kMaxUsbBusNum, b) || !parse_usb_uint(dev_raw, kMaxUsbDevNum, d)) {
        return false;
    }
    if ((static_cast<std::uint64_t>(b - 1U) * kMaxUsbDevNum) + (d - 1U) != minor_num) {
        return false;
    }
    busnum = b;
    devnum = d;
    return true;
}

std::filesystem::path normalize_mount_path(const std::filesystem::path& path) {
    std::filesystem::path normal = path.lexically_normal();
    if (normal.has_relative_path() && normal.filename().empty()) {
        normal = normal.parent_path();
    }
    return normal;
}

bool path_inside_mount(const std::filesystem::path& path, const std::filesystem::path& mount) {
    if (path.empty() || mount.empty()) {
        return false;
    }
    const std::filesystem::path rel =
        normalize_mount_path(path).lexically_relative(normalize_mount_path(mount));
    return !rel.empty() && *rel.begin() != "..";
}

struct DirCloser {
    void operator()(DIR* dir) const noexcept { closedir(dir); }
};

bool is_control_byte(char ch) noexcept {
    const auto byte = static_cast<unsigned char>(ch);
    return byte < 0x20U || byte == 0x7FU;
}

bool has_control_bytes(std::string_view text) noexcept {
    return std::ranges::any_of(text, is_control_byte);
}

bool is_unreserved_uri_byte(unsigned char byte) noexcept {
    return (byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z') ||
           (byte >= '0' && byte <= '9') || byte == '-' || byte == '.' || byte == '_' || byte == '~';
}

int hex_digit(char ch) noexcept {
    if (ch >= '0' && ch <= '9') {
        return ch - '0';
    }
    if (ch >= 'a' && ch <= 'f') {
        return 10 + (ch - 'a');
    }
    if (ch >= 'A' && ch <= 'F') {
        return 10 + (ch - 'A');
    }
    return -1;
}

bool is_forbidden_name_codepoint(char32_t cp) noexcept {
    return cp < 0x20U || (cp >= 0x7FU && cp <= 0x9FU) || cp == 0x061CU || cp == 0x200EU ||
           cp == 0x200FU || (cp >= 0x202AU && cp <= 0x202EU) || (cp >= 0x2066U && cp <= 0x2069U);
}

// Decodes udev \xHH escapes and turns underscores into spaces (matching g_vfs_get_volume_name).
std::string decode_udev_text(std::string_view raw) {
    const std::size_t limit = std::min(raw.size(), kMaxRawValueBytes);
    std::string decoded;
    decoded.reserve(limit);
    for (std::size_t i = 0; i < limit; ++i) {
        if (raw[i] == '\\' && i + 3 < limit && raw[i + 1] == 'x') {
            const int hi = hex_digit(raw[i + 2]);
            const int lo = hex_digit(raw[i + 3]);
            if (hi >= 0 && lo >= 0) {
                decoded.push_back(static_cast<char>((hi << 4) | lo));
                i += 3;
                continue;
            }
        }
        decoded.push_back(raw[i] == '_' ? ' ' : raw[i]);
    }
    return decoded;
}

// Strips control bytes, bidi overrides, and invalid UTF-8; collapses whitespace and bounds length.
std::string sanitize_device_name(std::string_view text) {
    std::string out;
    out.reserve(std::min(text.size(), kMaxUsbNameBytes));
    bool last_space = true;
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t start = at;
        const char32_t cp = core::next_utf8_codepoint(text, at);
        if (cp > 0x10FFFFU) {
            continue;
        }
        if (cp == ' ' || cp == '\t' || cp == '\r' || cp == '\n') {
            if (!last_space && out.size() + 1 <= kMaxUsbNameBytes) {
                out.push_back(' ');
                last_space = true;
            }
            continue;
        }
        if (is_forbidden_name_codepoint(cp)) {
            continue;
        }
        const std::size_t len = at - start;
        if (out.size() + len > kMaxUsbNameBytes) {
            break;
        }
        out.append(text.data() + start, len);
        last_space = false;
    }
    while (!out.empty() && out.back() == ' ') {
        out.pop_back();
    }
    return out;
}

bool starts_with_ci_word(std::string_view text, std::string_view prefix) noexcept {
    if (prefix.empty() || text.size() < prefix.size()) {
        return false;
    }
    for (std::size_t i = 0; i < prefix.size(); ++i) {
        auto lower = [](char c) {
            return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
        };
        if (lower(text[i]) != lower(prefix[i])) {
            return false;
        }
    }
    return text.size() == prefix.size() || text[prefix.size()] == ' ';
}

// Parses a minor number from a "c189:<digits>" filename, or nullopt for other names.
std::optional<std::uint64_t> parse_usb_udev_filename(std::string_view name) noexcept {
    constexpr std::string_view kPrefix = "c189:";
    if (!name.starts_with(kPrefix) || name.size() == kPrefix.size() ||
        name.size() > kPrefix.size() + 12) {
        return std::nullopt;
    }
    std::uint64_t minor_num = 0;
    for (const char ch : name.substr(kPrefix.size())) {
        if (ch < '0' || ch > '9') {
            return std::nullopt;
        }
        minor_num = (minor_num * 10U) + static_cast<std::uint64_t>(ch - '0');
    }
    return minor_num;
}

bool read_bounded_regular_file(int dir_fd, const char* name, std::string& out) {
    out.clear();
    const int fd = ::openat(dir_fd, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        return false;
    }
    struct stat info{};
    if (::fstat(fd, &info) != 0 || !S_ISREG(info.st_mode)) {
        ::close(fd);
        return false;
    }
    if (info.st_size > static_cast<off_t>(kMaxUdevFileBytes)) {
        ::close(fd);
        return false;
    }
    std::array<char, 4096> buf{};
    for (;;) {
        const ssize_t got = ::read(fd, buf.data(), buf.size());
        if (got < 0 && errno == EINTR) {
            continue;
        }
        if (got < 0) {
            ::close(fd);
            return false;
        }
        if (got == 0) {
            break;
        }
        if (out.size() + static_cast<std::size_t>(got) > kMaxUdevFileBytes) {
            ::close(fd);
            return false;
        }
        out.append(buf.data(), static_cast<std::size_t>(got));
    }
    ::close(fd);
    return true;
}

int open_udev_netlink_socket() noexcept {
    const int fd =
        ::socket(AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC, NETLINK_KOBJECT_UEVENT);
    if (fd < 0) {
        return -1;
    }
    const int on = 1;
    if (::setsockopt(fd, SOL_SOCKET, SO_PASSCRED, &on, sizeof(on)) != 0) {
        ::close(fd);
        return -1;
    }
    sockaddr_nl addr{};
    addr.nl_family = AF_NETLINK;
    addr.nl_pid = 0;
    addr.nl_groups = kUdevNetlinkGroup;
    if (::bind(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

bool extract_sender_uid(const msghdr& msg, uid_t& uid_out) noexcept {
    const cmsghdr* const cmsg = CMSG_FIRSTHDR(&msg);
    if (cmsg == nullptr || cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_CREDENTIALS ||
        cmsg->cmsg_len < CMSG_LEN(sizeof(ucred))) {
        return false;
    }
    ucred cred{};
    std::memcpy(&cred, CMSG_DATA(cmsg), sizeof(cred));
    uid_out = cred.uid;
    return true;
}

std::vector<UsbDevice> scan_udev_usb_devices_raw(const std::filesystem::path& udev_data_dir,
                                                 const std::filesystem::path& sys_dev_char_dir) {
    std::vector<UsbDevice> devices;
    const std::unique_ptr<DIR, DirCloser> dir{::opendir(udev_data_dir.c_str())};
    if (!dir) {
        return devices;
    }
    const std::filesystem::path effective_sysfs =
        !sys_dev_char_dir.empty()
            ? sys_dev_char_dir
            : (udev_data_dir == "/run/udev/data" ? std::filesystem::path{"/sys/dev/char"}
                                                 : std::filesystem::path{});
    const int dir_fd = ::dirfd(dir.get());
    std::vector<std::pair<std::uint64_t, std::string>> entries;
    for (;;) {
        errno = 0;
        const dirent* item = ::readdir(dir.get());
        if (item == nullptr) {
            break;
        }
        const std::string_view name{static_cast<const char*>(item->d_name)};
        if (const std::optional<std::uint64_t> minor_num = parse_usb_udev_filename(name)) {
            entries.emplace_back(*minor_num, std::string{name});
            if (entries.size() >= kMaxUdevFiles) {
                break;
            }
        }
    }
    std::ranges::sort(entries);

    std::string raw;
    for (const auto& [minor_num, filename] : entries) {
        if (devices.size() >= kMaxUsbDevices) {
            break;
        }
        if (!read_bounded_regular_file(dir_fd, filename.c_str(), raw)) {
            continue;
        }
        std::optional<UsbDevice> parsed = parse_udev_usb_device(raw, filename);
        if (!parsed) {
            continue;
        }
        if (!parsed->has_bus_address() && !effective_sysfs.empty()) {
            std::uint32_t b = 0;
            std::uint32_t d = 0;
            if (read_sysfs_usb_address(effective_sysfs, minor_num, b, d)) {
                parsed->busnum = b;
                parsed->devnum = d;
            }
        }
        devices.push_back(std::move(*parsed));
    }
    return devices;
}

}  // namespace

UsbPresence classify_usb_probe_errno(int err) noexcept {
    switch (err) {
        case EPROTO:
        case EILSEQ:
        case ENODEV:
        case ESHUTDOWN:
        case ENOENT:
            return UsbPresence::absent;
        default:
            return UsbPresence::present;
    }
}

dev_t usb_device_rdev(std::uint32_t busnum, std::uint32_t devnum) noexcept {
    if (busnum == 0 || busnum > kMaxUsbBusNum || devnum == 0 || devnum > kMaxUsbDevNum) {
        return 0;
    }
    const unsigned int minor_num = ((busnum - 1U) * kMaxUsbDevNum) + (devnum - 1U);
    return makedev(kUsbDeviceMajor, minor_num);
}

UsbPresence probe_usb_device(std::uint32_t busnum, std::uint32_t devnum,
                             const std::filesystem::path& usb_dev_dir) noexcept {
    if (busnum == 0 || busnum > kMaxUsbBusNum || devnum == 0 || devnum > kMaxUsbDevNum) {
        return UsbPresence::present;
    }
    const int root_fd =
        ::open(usb_dev_dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (root_fd < 0) {
        return UsbPresence::present;
    }
    const std::string bus_name = std::format("{:03}", busnum);
    const int bus_fd =
        ::openat(root_fd, bus_name.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    ::close(root_fd);
    if (bus_fd < 0) {
        return errno == ENOENT ? UsbPresence::absent : UsbPresence::present;
    }
    const std::string dev_name = std::format("{:03}", devnum);
    const int dev_fd =
        ::openat(bus_fd, dev_name.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    ::close(bus_fd);
    if (dev_fd < 0) {
        return classify_usb_probe_errno(errno);
    }
    struct stat info{};
    if (::fstat(dev_fd, &info) != 0 || !S_ISCHR(info.st_mode) ||
        info.st_rdev != usb_device_rdev(busnum, devnum)) {
        ::close(dev_fd);
        return UsbPresence::present;
    }

    std::array<std::uint8_t, 2> status{};
    usbdevfs_ctrltransfer ctrl{};
    ctrl.bRequestType = kUsbReqDirIn;
    ctrl.bRequest = kUsbReqGetStatus;
    ctrl.wValue = 0U;
    ctrl.wIndex = 0U;
    ctrl.wLength = static_cast<std::uint16_t>(status.size());
    ctrl.timeout = kUsbProbeTimeoutMs;
    ctrl.data = status.data();
    int rc = -1;
    do {
        rc = ::ioctl(dev_fd, static_cast<IoctlRequest>(USBDEVFS_CONTROL), &ctrl);
    } while (rc < 0 && errno == EINTR);
    const int err = rc < 0 ? errno : 0;
    ::close(dev_fd);
    return rc >= 0 ? UsbPresence::present : classify_usb_probe_errno(err);
}

std::string escape_usb_serial(std::string_view serial) {
    constexpr std::string_view kHex = "0123456789ABCDEF";
    std::string out;
    out.reserve(serial.size());
    for (const char ch : serial) {
        const auto byte = static_cast<unsigned char>(ch);
        if (is_unreserved_uri_byte(byte)) {
            out.push_back(ch);
        } else {
            out.push_back('%');
            out.push_back(kHex[(byte >> 4U) & 0x0FU]);
            out.push_back(kHex[byte & 0x0FU]);
        }
    }
    return out;
}

std::optional<UsbDevice> parse_udev_usb_device(std::string_view text,
                                               std::string_view fallback_id) {
    if (text.empty() || text.size() > kMaxUdevFileBytes) {
        return std::nullopt;
    }
    std::string_view id_mtp_device;
    std::string_view id_gphoto2;
    std::string_view id_mtp;
    std::string_view id_usb_interfaces;
    std::string_view id_serial;
    std::string_view busnum_raw;
    std::string_view devnum_raw;
    std::string_view mp_vendor;
    std::string_view db_vendor;
    std::string_view enc_vendor;
    std::string_view plain_vendor;
    std::string_view mp_model;
    std::string_view db_model;
    std::string_view enc_model;
    std::string_view plain_model;

    while (!text.empty()) {
        const std::size_t nl = text.find('\n');
        std::string_view line = text.substr(0, nl);
        text = nl == std::string_view::npos ? std::string_view{} : text.substr(nl + 1);
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }
        if (!line.starts_with("E:")) {
            continue;
        }
        line.remove_prefix(2);
        const std::size_t eq = line.find('=');
        if (eq == std::string_view::npos || eq == 0) {
            continue;
        }
        const std::string_view key = line.substr(0, eq);
        const std::string_view value = line.substr(eq + 1);
        if (value.size() > kMaxRawValueBytes) {
            continue;
        }
        if (key == "ID_MTP_DEVICE") {
            id_mtp_device = value;
        } else if (key == "ID_GPHOTO2") {
            id_gphoto2 = value;
        } else if (key == "ID_MTP") {
            id_mtp = value;
        } else if (key == "ID_USB_INTERFACES") {
            id_usb_interfaces = value;
        } else if (key == "ID_SERIAL") {
            id_serial = value;
        } else if (key == "BUSNUM") {
            busnum_raw = value;
        } else if (key == "DEVNUM") {
            devnum_raw = value;
        } else if (key == "ID_MEDIA_PLAYER_VENDOR") {
            mp_vendor = value;
        } else if (key == "ID_VENDOR_FROM_DATABASE") {
            db_vendor = value;
        } else if (key == "ID_VENDOR_ENC") {
            enc_vendor = value;
        } else if (key == "ID_VENDOR") {
            plain_vendor = value;
        } else if (key == "ID_MEDIA_PLAYER_MODEL") {
            mp_model = value;
        } else if (key == "ID_MODEL_FROM_DATABASE") {
            db_model = value;
        } else if (key == "ID_MODEL_ENC") {
            enc_model = value;
        } else if (key == "ID_MODEL") {
            plain_model = value;
        }
    }

    const bool is_mtp = id_mtp_device == "1";
    const bool is_camera = !is_mtp && id_gphoto2 == "1";
    const bool is_no_rules = !is_mtp && !is_camera && id_usb_interfaces.contains(":060101:");
    if (!is_mtp && !is_camera && !is_no_rules) {
        return std::nullopt;
    }

    const bool serial_ok = !id_serial.empty() && id_serial.size() <= kMaxUsbSerialBytes &&
                           !has_control_bytes(id_serial);
    if ((is_mtp || is_camera) && !serial_ok) {
        return std::nullopt;
    }

    UsbDevice dev;
    dev.kind = is_mtp ? UsbDevice::Kind::phone
                      : (is_camera ? UsbDevice::Kind::camera : UsbDevice::Kind::phone_no_rules);
    if (serial_ok) {
        dev.serial.assign(id_serial);
    }
    if (is_mtp) {
        dev.uri = "mtp://" + escape_usb_serial(id_serial);
        dev.id = dev.uri;
    } else if (is_camera) {
        dev.uri = "gphoto2://" + escape_usb_serial(id_serial);
        dev.id = dev.uri;
    } else {
        dev.id = serial_ok ? ("usb-mtp:" + escape_usb_serial(id_serial))
                           : ("usb-mtp:" + std::string{fallback_id});
    }

    // Build display name following g_vfs_get_volume_name(): explicit ID_MTP/ID_GPHOTO2 name, then
    // vendor/model from udev properties with '_' decoded as space, then "Phone" / "Camera".
    auto first_clean = [](std::initializer_list<std::string_view> candidates) -> std::string {
        for (const std::string_view raw : candidates) {
            if (raw.empty()) {
                continue;
            }
            std::string cleaned = sanitize_device_name(decode_udev_text(raw));
            if (!cleaned.empty()) {
                return cleaned;
            }
        }
        return {};
    };

    const std::string_view explicit_tag =
        is_mtp ? id_mtp : (is_camera ? id_gphoto2 : std::string_view{});
    if (!explicit_tag.empty() && explicit_tag != "1") {
        dev.name = sanitize_device_name(decode_udev_text(explicit_tag));
    }
    if (dev.name.empty()) {
        const std::string vendor = first_clean({mp_vendor, db_vendor, enc_vendor, plain_vendor});
        const std::string model = first_clean({mp_model, db_model, enc_model, plain_model});
        if (!vendor.empty() && !model.empty()) {
            dev.name = starts_with_ci_word(model, vendor)
                           ? model
                           : sanitize_device_name(vendor + " " + model);
        } else if (!model.empty()) {
            dev.name = model;
        } else if (!vendor.empty()) {
            dev.name = vendor;
        }
    }
    if (dev.name.empty()) {
        dev.fallback_name = true;
        dev.name = is_camera ? core::translatable("Camera") : core::translatable("Phone");
    }
    std::uint32_t parsed_bus = 0;
    std::uint32_t parsed_dev = 0;
    if (parse_usb_uint(busnum_raw, kMaxUsbBusNum, parsed_bus) &&
        parse_usb_uint(devnum_raw, kMaxUsbDevNum, parsed_dev)) {
        dev.busnum = parsed_bus;
        dev.devnum = parsed_dev;
    }
    return dev;
}

std::vector<UsbDevice> scan_udev_usb_devices(const std::filesystem::path& udev_data_dir,
                                             const std::filesystem::path& sys_dev_char_dir) {
    std::vector<UsbDevice> raw = scan_udev_usb_devices_raw(udev_data_dir, sys_dev_char_dir);
    std::vector<UsbDevice> devices;
    std::unordered_set<std::string> seen_serials;
    for (UsbDevice& dev : raw) {
        if (!dev.serial.empty() && !seen_serials.insert(dev.serial).second) {
            continue;  // Two devices with identical ID_SERIAL collapse to one row.
        }
        devices.push_back(std::move(dev));
    }
    return devices;
}

bool is_usb_device_uevent(std::span<const char> payload) noexcept {
    constexpr std::string_view kNeedle = "DEVTYPE=usb_device";
    const std::string_view view{payload.data(), payload.size()};
    for (std::size_t pos = view.find(kNeedle); pos != std::string_view::npos;
         pos = view.find(kNeedle, pos + 1)) {
        const bool start_ok = pos == 0 || view[pos - 1] == '\0';
        const std::size_t end = pos + kNeedle.size();
        const bool end_ok = end == view.size() || view[end] == '\0';
        if (start_ok && end_ok) {
            return true;
        }
    }
    return false;
}

std::vector<fs::Place> with_usb_devices(std::vector<fs::Place> places,
                                        std::span<const UsbDevice> devices) {
    for (const UsbDevice& dev : devices) {
        const bool is_camera = dev.kind == UsbDevice::Kind::camera;
        fs::Place place{
            .section = fs::Place::Section::drives,
            .label = dev.fallback_name ? std::string{core::tr(dev.name.c_str())} : dev.name,
            .path = {},
            .icon = is_camera ? "aperture" : "usb",
            .disk = {.volume = {}, .mounted = false, .uuid = dev.id},
        };
        place.network = {
            .uri = dev.uri,
            .scheme = is_camera ? "gphoto2" : "mtp",
            .host = dev.serial,
            .default_label = place.label,
            .mounted = false,
            .connecting = false,
            .bookmarked = false,
            .needs_rules = dev.kind == UsbDevice::Kind::phone_no_rules,
        };
        places.push_back(std::move(place));
    }
    return places;
}

UsbDevices::UsbDevices(core::EventLoop& loop, core::WorkerPool& pool, std::function<void()> changed,
                       std::filesystem::path udev_data_dir, std::chrono::milliseconds coalesce)
    : loop_{loop},
      pool_{pool},
      changed_{std::move(changed)},
      udev_data_dir_{std::move(udev_data_dir)},
      coalesce_{coalesce} {
    const int fd = open_udev_netlink_socket();
    if (fd >= 0) {
        init_socket(fd, 0);
        start_scan();
    }
}

UsbDevices::UsbDevices(core::EventLoop& loop, core::WorkerPool& pool, std::function<void()> changed,
                       std::filesystem::path udev_data_dir, int socket_fd, uid_t trusted_uid,
                       std::chrono::milliseconds coalesce)
    : loop_{loop},
      pool_{pool},
      changed_{std::move(changed)},
      udev_data_dir_{std::move(udev_data_dir)},
      coalesce_{coalesce} {
    if (socket_fd >= 0) {
        const int on = 1;
        if (::setsockopt(socket_fd, SOL_SOCKET, SO_PASSCRED, &on, sizeof(on)) != 0) {
            ::close(socket_fd);
            return;
        }
        init_socket(socket_fd, trusted_uid);
        start_scan();
    }
}

UsbDevices::~UsbDevices() {
    *alive_ = false;
    if (coalesce_timer_ != 0) {
        loop_.remove(coalesce_timer_);
    }
    stop_presence_timers();
    close_socket();
}

void UsbDevices::set_mounted_devices(std::vector<MountedDevice> mounted) {
    mounted_ = std::move(mounted);
    for (auto& [addr, entry] : probe_state_) {
        if (!entry.gone && !is_mounted_addr(addr)) {
            entry.absent_once = false;
        }
    }
    sync_presence_timers();
}

bool UsbDevices::probe_path(const std::filesystem::path& path,
                            std::function<void(bool present)> done) {
    for (const MountedDevice& mount : mounted_) {
        if (!path_inside_mount(path, mount.mount_point)) {
            continue;
        }
        const auto it = std::ranges::find(devices_, mount.uri, &UsbDevice::uri);
        if (it == devices_.end() || !it->has_bus_address()) {
            return false;
        }
        start_probe({it->busnum, it->devnum}, std::move(done));
        return true;
    }
    return false;
}

void UsbDevices::recheck_gone() {
    std::vector<BusAddr> to_probe;
    for (const auto& [addr, entry] : probe_state_) {
        if (entry.gone && has_raw_addr(addr)) {
            to_probe.push_back(addr);
        }
    }
    for (const BusAddr addr : to_probe) {
        start_probe(addr);
    }
}

void UsbDevices::set_presence_probe(ProbeFn probe, NowFn now,
                                    std::chrono::milliseconds poll_interval,
                                    std::chrono::milliseconds confirm_interval) {
    probe_ = std::move(probe);
    now_ = std::move(now);
    poll_interval_ = poll_interval;
    confirm_interval_ = confirm_interval;
    stop_presence_timers();
    sync_presence_timers();
}

void UsbDevices::init_socket(int fd, uid_t trusted_uid) {
    fd_ = fd;
    trusted_uid_ = trusted_uid;
    fd_source_ = loop_.add_fd(fd_, POLLIN, [this](short revents) { on_readable(revents); });
}

void UsbDevices::close_socket() {
    if (fd_source_ != 0) {
        loop_.remove(fd_source_);
        fd_source_ = 0;
    }
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

void UsbDevices::on_readable(short /*revents*/) {
    bool needs_reload = false;
    bool fatal = false;
    std::array<char, kMaxUeventBytes> payload{};
    alignas(cmsghdr) std::array<std::byte, CMSG_SPACE(sizeof(ucred))> control{};

    for (std::size_t i = 0; i < kMaxUeventsPerDrain; ++i) {
        iovec iov{.iov_base = payload.data(), .iov_len = payload.size()};
        msghdr msg{};
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = control.data();
        msg.msg_controllen = control.size();

        const ssize_t got = ::recvmsg(fd_, &msg, MSG_DONTWAIT);
        if (got < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            }
            if (errno == ENOBUFS) {
                // Dropped uevents: rescan /run/udev/data to stay in sync.
                needs_reload = true;
                break;
            }
            fatal = true;
            break;
        }
        if (got == 0) {
            fatal = true;
            break;
        }
        uid_t sender_uid = 0;
        if (!extract_sender_uid(msg, sender_uid) || sender_uid != trusted_uid_) {
            continue;
        }
        if ((msg.msg_flags & MSG_TRUNC) != 0 ||
            is_usb_device_uevent(
                std::span<const char>{payload.data(), static_cast<std::size_t>(got)})) {
            needs_reload = true;
        }
    }
    if (fatal) {
        close_socket();
    }
    if (needs_reload) {
        recheck_gone_on_scan_ = true;
        schedule_scan();
    }
}

void UsbDevices::schedule_scan() {
    if (coalesce_timer_ != 0) {
        return;  // Burst coalesced into one scan.
    }
    if (coalesce_.count() <= 0) {
        start_scan();
        return;
    }
    coalesce_timer_ = loop_.add_timer(coalesce_, std::chrono::milliseconds{0}, [this] {
        coalesce_timer_ = 0;
        start_scan();
    });
}

void UsbDevices::start_scan() {
    if (scanning_) {
        scan_again_ = true;
        return;
    }
    scanning_ = true;
    scan_again_ = false;
    pool_.submit(
        core::Priority::visible,
        [dir = udev_data_dir_](const core::CancelToken& /*token*/) {
            return scan_udev_usb_devices_raw(dir, {});
        },
        [this, alive = alive_](std::vector<UsbDevice> fresh) {
            if (!*alive) {
                return;
            }
            scanning_ = false;
            ++scan_count_;
            raw_devices_ = std::move(fresh);
            prune_probe_state();
            const std::vector<UsbDevice> previous = devices_;
            rebuild_visible_devices();
            if (devices_ != previous && changed_) {
                changed_();
                if (!*alive) {
                    return;
                }
            }
            if (recheck_gone_on_scan_) {
                recheck_gone_on_scan_ = false;
                recheck_gone();
            }
            sync_presence_timers();
            if (scan_again_) {
                scan_again_ = false;
                start_scan();
            }
        });
}

void UsbDevices::rebuild_visible_devices() {
    devices_.clear();
    std::unordered_set<std::string> seen_serials;
    for (const UsbDevice& dev : raw_devices_) {
        if (dev.has_bus_address()) {
            const auto it = probe_state_.find({dev.busnum, dev.devnum});
            if (it != probe_state_.end() && it->second.gone) {
                continue;
            }
        }
        if (!dev.serial.empty() && !seen_serials.insert(dev.serial).second) {
            continue;
        }
        devices_.push_back(dev);
    }
}

void UsbDevices::prune_probe_state() {
    for (auto it = probe_state_.begin(); it != probe_state_.end();) {
        if (!has_raw_addr(it->first) && !it->second.in_flight) {
            it = probe_state_.erase(it);
        } else {
            ++it;
        }
    }
}

bool UsbDevices::has_raw_addr(BusAddr addr) const noexcept {
    return std::ranges::any_of(raw_devices_, [addr](const UsbDevice& dev) {
        return dev.busnum == addr.busnum && dev.devnum == addr.devnum;
    });
}

bool UsbDevices::is_mounted_addr(BusAddr addr) const noexcept {
    for (const MountedDevice& m : mounted_) {
        const auto it = std::ranges::find(devices_, m.uri, &UsbDevice::uri);
        if (it != devices_.end() && it->busnum == addr.busnum && it->devnum == addr.devnum) {
            return true;
        }
    }
    return false;
}

std::vector<UsbDevices::BusAddr> UsbDevices::mounted_visible_addrs() const {
    std::vector<BusAddr> out;
    for (const MountedDevice& m : mounted_) {
        const auto it = std::ranges::find(devices_, m.uri, &UsbDevice::uri);
        if (it != devices_.end() && it->has_bus_address()) {
            const BusAddr addr{it->busnum, it->devnum};
            if (std::ranges::find(out, addr) == out.end()) {
                out.push_back(addr);
            }
        }
    }
    return out;
}

void UsbDevices::stop_presence_timers() {
    if (poll_timer_ != 0) {
        loop_.remove(poll_timer_);
        poll_timer_ = 0;
    }
    if (confirm_timer_ != 0) {
        loop_.remove(confirm_timer_);
        confirm_timer_ = 0;
    }
}

void UsbDevices::sync_presence_timers() {
    const std::vector<BusAddr> active = mounted_visible_addrs();
    if (active.empty()) {
        stop_presence_timers();
        return;
    }
    if (poll_timer_ == 0 && poll_interval_.count() > 0) {
        poll_timer_ = loop_.add_timer(poll_interval_, poll_interval_, [this] { poll_mounted(); });
    }
    bool need_confirm = false;
    std::chrono::milliseconds min_delay = confirm_interval_;
    const Clock::time_point now = now_ ? now_() : Clock::now();
    for (const BusAddr addr : active) {
        const auto it = probe_state_.find(addr);
        if (it == probe_state_.end() || !it->second.absent_once || it->second.gone ||
            it->second.in_flight) {
            continue;
        }
        const auto elapsed =
            std::chrono::duration_cast<std::chrono::milliseconds>(now - it->second.first_absent_at);
        const auto remaining =
            elapsed >= confirm_interval_ ? kMinConfirmRetry : (confirm_interval_ - elapsed);
        if (!need_confirm || remaining < min_delay) {
            need_confirm = true;
            min_delay = std::max(remaining, kMinConfirmRetry);
        }
    }
    if (!need_confirm) {
        if (confirm_timer_ != 0) {
            loop_.remove(confirm_timer_);
            confirm_timer_ = 0;
        }
        return;
    }
    if (confirm_timer_ == 0) {
        confirm_timer_ = loop_.add_timer(min_delay, std::chrono::milliseconds{0}, [this] {
            confirm_timer_ = 0;
            on_confirm_timer();
        });
    }
}

void UsbDevices::poll_mounted() {
    for (const BusAddr addr : mounted_visible_addrs()) {
        start_probe(addr);
    }
}

void UsbDevices::on_confirm_timer() {
    const Clock::time_point now = now_ ? now_() : Clock::now();
    std::vector<BusAddr> ready;
    for (const BusAddr addr : mounted_visible_addrs()) {
        const auto it = probe_state_.find(addr);
        if (it == probe_state_.end() || !it->second.absent_once || it->second.gone ||
            it->second.in_flight) {
            continue;
        }
        if (now - it->second.first_absent_at >= confirm_interval_) {
            ready.push_back(addr);
        }
    }
    for (const BusAddr addr : ready) {
        start_probe(addr);
    }
    sync_presence_timers();
}

void UsbDevices::start_probe(BusAddr addr, std::function<void(bool present)> waiter) {
    if (addr.busnum == 0 || addr.devnum == 0) {
        if (waiter) {
            waiter(true);
        }
        return;
    }
    ProbeEntry& entry = probe_state_[addr];
    if (waiter) {
        entry.waiters.push_back(std::move(waiter));
    }
    if (entry.in_flight) {
        return;
    }
    entry.in_flight = true;
    ProbeFn probe = probe_;
    pool_.submit(
        core::Priority::visible,
        [probe = std::move(probe), addr](const core::CancelToken& /*token*/) {
            return probe ? probe(addr.busnum, addr.devnum)
                         : probe_usb_device(addr.busnum, addr.devnum);
        },
        [this, alive = alive_, addr](UsbPresence result) {
            if (!*alive) {
                return;
            }
            on_probe_done(addr, result);
        });
}

void UsbDevices::on_probe_done(BusAddr addr, UsbPresence result) {
    ++probe_count_;
    const std::shared_ptr<bool> alive = alive_;
    const auto it = probe_state_.find(addr);
    if (it == probe_state_.end()) {
        return;
    }
    std::vector<std::function<void(bool present)>> waiters = std::move(it->second.waiters);
    it->second.waiters.clear();
    it->second.in_flight = false;

    const auto notify_waiters = [&](bool present) {
        for (const auto& cb : waiters) {
            if (!*alive) {
                return;
            }
            if (cb) {
                cb(present);
            }
        }
    };

    if (!has_raw_addr(addr)) {
        probe_state_.erase(it);
        notify_waiters(false);
        if (*alive) {
            sync_presence_timers();
        }
        return;
    }

    bool list_changed = false;
    const bool present = result == UsbPresence::present;
    if (present) {
        const bool was_gone = it->second.gone;
        it->second.absent_once = false;
        it->second.gone = false;
        if (was_gone) {
            const std::vector<UsbDevice> previous = devices_;
            rebuild_visible_devices();
            list_changed = devices_ != previous;
        }
    } else if (!it->second.gone) {
        const Clock::time_point now = now_ ? now_() : Clock::now();
        if (!it->second.absent_once) {
            it->second.absent_once = true;
            it->second.first_absent_at = now;
        } else if (now - it->second.first_absent_at >= confirm_interval_) {
            it->second.absent_once = false;
            it->second.gone = true;
            const std::vector<UsbDevice> previous = devices_;
            rebuild_visible_devices();
            list_changed = devices_ != previous;
        }
    }

    notify_waiters(present);
    if (!*alive) {
        return;
    }
    sync_presence_timers();
    if (list_changed && changed_) {
        changed_();
    }
}

std::vector<UsbDevices::MountedDevice> mounted_usb_devices(std::span<const fs::Place> places) {
    std::vector<UsbDevices::MountedDevice> mounted;
    for (const fs::Place& place : places) {
        if (place.is_gvfs_device() && place.network.mounted && !place.network.mount_point.empty()) {
            mounted.push_back({.uri = place.network.uri, .mount_point = place.network.mount_point});
        }
    }
    return mounted;
}

}  // namespace nordend::platform
