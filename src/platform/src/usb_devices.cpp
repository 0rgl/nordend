#include "nordend/platform/usb_devices.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <linux/netlink.h>
#include <memory>
#include <poll.h>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_set>
#include <utility>
#include <vector>

#include "nordend/core/i18n.hpp"
#include "nordend/core/utf8.hpp"

namespace nordend::platform {
namespace {

constexpr std::uint32_t kUdevNetlinkGroup = 2;
constexpr std::size_t kMaxUeventBytes = 16U * 1024U;
constexpr std::size_t kMaxUeventsPerDrain = 256;
constexpr std::size_t kMaxRawValueBytes = 1024;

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

}  // namespace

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
    return dev;
}

std::vector<UsbDevice> scan_udev_usb_devices(const std::filesystem::path& udev_data_dir) {
    std::vector<UsbDevice> devices;
    const std::unique_ptr<DIR, DirCloser> dir{::opendir(udev_data_dir.c_str())};
    if (!dir) {
        return devices;
    }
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

    std::unordered_set<std::string> seen_serials;
    std::string raw;
    for (const auto& [minor_num, filename] : entries) {
        (void)minor_num;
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
        if (!parsed->serial.empty() && !seen_serials.insert(parsed->serial).second) {
            continue;  // Two devices with identical ID_SERIAL collapse to one row.
        }
        devices.push_back(std::move(*parsed));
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
    close_socket();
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
            return scan_udev_usb_devices(dir);
        },
        [this, alive = alive_](std::vector<UsbDevice> fresh) {
            if (!*alive) {
                return;
            }
            scanning_ = false;
            ++scan_count_;
            if (fresh != devices_) {
                devices_ = std::move(fresh);
                if (changed_) {
                    changed_();
                }
                if (!*alive) {
                    return;
                }
            }
            if (scan_again_) {
                scan_again_ = false;
                start_scan();
            }
        });
}

}  // namespace nordend::platform
