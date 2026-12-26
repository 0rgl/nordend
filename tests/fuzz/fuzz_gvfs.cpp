// Fuzzes the gvfs client parsers (0.20.0): URI parser, mount list/signal decoders, FUSE path
// validator, and MountOperation prompt parsers.
#include <bit>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string_view>

#include "nordend/platform/dbus/limits.hpp"
#include "nordend/platform/dbus/message.hpp"
#include "nordend/platform/gvfs.hpp"

namespace {

namespace dbus = nordend::platform::dbus;

void verify_mount(const nordend::platform::GvfsMount& mount,
                  const std::filesystem::path& gvfs_root) {
    if (!mount.fuse_mountpoint.empty()) {
        std::filesystem::path checked;
        const bool ok = nordend::platform::validate_gvfs_fuse_path(mount.fuse_mountpoint.string(),
                                                                   gvfs_root, checked);
        if (!ok || checked != mount.fuse_mountpoint) {
            __builtin_trap();
        }
    }
}

void exercise_parsers(const dbus::MessageView& view, const std::filesystem::path& gvfs_root,
                      const dbus::Limits& limits) {
    if (const auto mounts = nordend::platform::parse_gvfs_mounts(view, gvfs_root, limits)) {
        for (const auto& mount : *mounts) {
            verify_mount(mount, gvfs_root);
        }
    }
    if (const auto sig = nordend::platform::parse_gvfs_mount_signal(view, gvfs_root, limits)) {
        if (sig->accepted) {
            verify_mount(sig->mount, gvfs_root);
        }
    }
    if (const auto pw = nordend::platform::parse_gvfs_ask_password(view, limits)) {
        static_cast<void>(pw->flags);
    }
    if (const auto q = nordend::platform::parse_gvfs_ask_question(view, limits)) {
        static_cast<void>(q->choices.size());
    }
    if (const auto proc = nordend::platform::parse_gvfs_show_processes(view, limits)) {
        static_cast<void>(proc->pids.size());
    }
}

void fuzz_body(std::span<const std::byte> body, std::string_view signature, std::endian order,
               const std::filesystem::path& gvfs_root, const dbus::Limits& limits) {
    dbus::MessageView view;
    view.order = order;
    view.header.type = dbus::MessageType::method_return;
    view.header.serial = 1;
    view.header.reply_serial = 1;
    view.header.signature = signature;
    view.body = body;
    exercise_parsers(view, gvfs_root, limits);
}

}  // namespace

// NOLINTNEXTLINE(readability-identifier-naming): libFuzzer entry point
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const std::span<const std::byte> raw = std::as_bytes(std::span<const std::uint8_t>{data, size});
    const std::string_view text{reinterpret_cast<const char*>(data), size};
    const std::filesystem::path gvfs_root{"/run/user/1000/gvfs"};

    if (const auto parsed = nordend::platform::parse_gvfs_uri(text)) {
        dbus::Writer w;
        const auto written = nordend::platform::write_gvfs_mount_spec(w, parsed->spec);
        static_cast<void>(written);
    }
    std::filesystem::path fuse_out;
    static_cast<void>(nordend::platform::validate_gvfs_fuse_path(text, gvfs_root, fuse_out));

    const dbus::Limits defaults{};
    const dbus::Limits tight{.max_message_bytes = 512, .max_array_bytes = 128, .max_fds = 2};

    if (const auto view = dbus::parse_message(raw, 0, defaults)) {
        exercise_parsers(*view, gvfs_root, defaults);
    }
    if (const auto view = dbus::parse_message(raw, 0, tight)) {
        exercise_parsers(*view, gvfs_root, tight);
    }

    if (!raw.empty()) {
        const auto selector = static_cast<std::uint8_t>(raw.front());
        const std::span<const std::byte> body = raw.subspan(1);
        const std::endian order = (selector & 0x01U) != 0U ? std::endian::big : std::endian::little;
        const dbus::Limits& limits = (selector & 0x02U) != 0U ? tight : defaults;
        switch ((selector >> 2U) % 5U) {
            case 0:
                fuzz_body(body, "a(sossssssbay(aya{sv})ay)", order, gvfs_root, limits);
                break;
            case 1:
                fuzz_body(body, "(sossssssbay(aya{sv})ay)", order, gvfs_root, limits);
                break;
            case 2:
                fuzz_body(body, "sssu", order, gvfs_root, limits);
                break;
            case 3:
                fuzz_body(body, "sas", order, gvfs_root, limits);
                break;
            default:
                fuzz_body(body, "sasai", order, gvfs_root, limits);
                break;
        }
    }
    return 0;
}
