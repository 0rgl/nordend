// Fuzzes the D-Bus object server dispatch and the portal call parsers (0.17.0 PR 6):
// ObjectServer (FileChooser, Request, FileManager1, Introspectable, Peer), parse_chooser_call,
// write_chooser_reply, picker_arguments, parse_show_call, and show_arguments.
#include <bit>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "nordend/platform/dbus/error.hpp"
#include "nordend/platform/dbus/limits.hpp"
#include "nordend/platform/dbus/message.hpp"
#include "nordend/platform/dbus/object_server.hpp"
#include "nordend/platform/dbus/writer.hpp"
#include "nordend/portal/file_chooser.hpp"
#include "nordend/portal/file_manager.hpp"

namespace {

namespace dbus = nordend::platform::dbus;
namespace portal = nordend::portal;

void populate_server(dbus::ObjectServer& server, const dbus::Limits& limits) {
    // Avoid filesystem I/O inside the fuzz loop when Peer.GetMachineId is exercised.
    server.set_machine_id("0123456789abcdef0123456789abcdef");

    const auto chooser_method = [limits](const char* name, portal::ChooserMethod kind) {
        return dbus::MethodSpec{
            .name = name,
            .in_args =
                {
                    {.name = "handle", .signature = "o"},
                    {.name = "app_id", .signature = "s"},
                    {.name = "parent_window", .signature = "s"},
                    {.name = "title", .signature = "s"},
                    {.name = "options", .signature = "a{sv}"},
                },
            .out_args =
                {
                    {.name = "response", .signature = "u"},
                    {.name = "results", .signature = "a{sv}"},
                },
            .handler =
                [kind, limits](const dbus::ReceivedMessage& msg, dbus::MethodReply reply) {
                    const auto parsed = portal::parse_chooser_call(kind, msg.view, limits);
                    if (!parsed) {
                        [[maybe_unused]] const auto err = reply.error(
                            "org.freedesktop.DBus.Error.InvalidArgs", parsed.error().reason);
                        return;
                    }
                    const auto args = portal::picker_arguments(parsed->request);
                    static_cast<void>(args);

                    portal::PickResult fake;
                    fake.response = portal::kResponseOk;
                    fake.uris.emplace_back("file:///tmp/example");
                    if (!parsed->request.filters.empty()) {
                        fake.filter = 0;
                    }
                    std::vector<std::string> allowed;
                    allowed.reserve(parsed->request.choices.size());
                    for (const portal::Choice& choice : parsed->request.choices) {
                        allowed.push_back(choice.id);
                    }
                    dbus::Writer body{limits};
                    if (portal::write_chooser_reply(body, fake, parsed->request.filters, allowed)) {
                        [[maybe_unused]] const auto ok = reply.reply(body);
                    }
                },
        };
    };

    [[maybe_unused]] const auto added_chooser = server.add_interface(
        portal::kObjectPath,
        dbus::InterfaceSpec{
            .name = std::string{portal::kFileChooser},
            .methods =
                {
                    chooser_method("OpenFile", portal::ChooserMethod::open_file),
                    chooser_method("SaveFile", portal::ChooserMethod::save_file),
                    chooser_method("SaveFiles", portal::ChooserMethod::save_files),
                },
        });

    [[maybe_unused]] const auto added_request = server.add_interface(
        "/org/freedesktop/portal/desktop/request/1_1/t1",
        dbus::InterfaceSpec{
            .name = std::string{portal::kRequest},
            .methods =
                {
                    dbus::MethodSpec{
                        .name = "Close",
                        .in_args = {},
                        .out_args = {},
                        .handler =
                            [](const dbus::ReceivedMessage& /*msg*/, dbus::MethodReply reply) {
                                [[maybe_unused]] const auto ok = reply.reply();
                            },
                    },
                },
        });

    const auto show_method = [limits](const char* name, portal::Show kind) {
        return dbus::MethodSpec{
            .name = name,
            .in_args =
                {
                    {.name = "uris", .signature = "as"},
                    {.name = "startup_id", .signature = "s"},
                },
            .out_args = {},
            .handler =
                [kind, limits](const dbus::ReceivedMessage& msg, dbus::MethodReply reply) {
                    const auto parsed = portal::parse_show_call(msg.view, limits);
                    if (!parsed) {
                        [[maybe_unused]] const auto err = reply.error(
                            "org.freedesktop.DBus.Error.InvalidArgs", parsed.error().reason);
                        return;
                    }
                    const auto args = portal::show_arguments(kind, parsed->uris);
                    static_cast<void>(args);
                    [[maybe_unused]] const auto ok = reply.reply();
                },
        };
    };

    [[maybe_unused]] const auto added_fm = server.add_interface(
        portal::kFileManagerPath,
        dbus::InterfaceSpec{
            .name = std::string{portal::kFileManagerInterface},
            .methods =
                {
                    show_method("ShowFolders", portal::Show::folders),
                    show_method("ShowItems", portal::Show::items),
                    show_method("ShowItemProperties", portal::Show::properties),
                },
        });
}

void exercise_message(const dbus::MessageView& view, const dbus::Limits& limits) {
    dbus::ObjectServer::SendFn sink =
        [limits](const dbus::Header& header,
                 const dbus::Writer* body) -> std::expected<std::uint32_t, dbus::Error> {
        dbus::Header out = header;
        if (out.serial == 0) {
            out.serial = 1;
        }
        const auto built = body != nullptr ? dbus::build_message(out, *body, limits)
                                           : dbus::build_message(out, limits);
        if (!built) {
            return std::unexpected(built.error());
        }
        return out.serial;
    };
    dbus::ObjectServer server{std::move(sink), limits};
    populate_server(server, limits);
    dbus::ReceivedMessage msg;
    msg.view = view;
    server.dispatch(msg);

    for (const portal::ChooserMethod method :
         {portal::ChooserMethod::open_file, portal::ChooserMethod::save_file,
          portal::ChooserMethod::save_files}) {
        if (const auto parsed = portal::parse_chooser_call(method, view, limits)) {
            const auto args = portal::picker_arguments(parsed->request);
            static_cast<void>(args);
        }
    }
    if (const auto parsed = portal::parse_show_call(view, limits)) {
        const auto args = portal::show_arguments(portal::Show::items, parsed->uris);
        static_cast<void>(args);
    }
}

void fuzz_body(std::span<const std::byte> body, std::string_view signature, std::endian order,
               const dbus::Limits& limits, std::uint8_t variant) {
    dbus::MessageView view;
    view.order = order;
    view.header.type = dbus::MessageType::method_call;
    view.header.serial = 1;
    view.header.signature = signature;
    view.body = body;
    if (variant < 3U) {
        portal::ChooserMethod method = portal::ChooserMethod::open_file;
        switch (variant) {
            case 0U:
                method = portal::ChooserMethod::open_file;
                break;
            case 1U:
                method = portal::ChooserMethod::save_file;
                break;
            default:
                method = portal::ChooserMethod::save_files;
                break;
        }
        if (const auto parsed = portal::parse_chooser_call(method, view, limits)) {
            const auto args = portal::picker_arguments(parsed->request);
            static_cast<void>(args);
        }
        return;
    }
    if (const auto parsed = portal::parse_show_call(view, limits)) {
        const auto args = portal::show_arguments(portal::Show::items, parsed->uris);
        static_cast<void>(args);
    }
}

}  // namespace

// NOLINTNEXTLINE(readability-identifier-naming): libFuzzer entry point
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const std::span<const std::byte> raw = std::as_bytes(std::span<const std::uint8_t>{data, size});
    const dbus::Limits defaults{};
    const dbus::Limits tight{.max_message_bytes = 512, .max_array_bytes = 128, .max_fds = 2};

    if (const auto view = dbus::parse_message(raw, 0, defaults)) {
        exercise_message(*view, defaults);
    }
    if (const auto view = dbus::parse_message(raw, 0, tight)) {
        exercise_message(*view, tight);
    }

    if (!raw.empty()) {
        const auto selector = static_cast<std::uint8_t>(raw.front());
        const std::span<const std::byte> body = raw.subspan(1);
        const std::endian order = (selector & 0x01U) != 0U ? std::endian::big : std::endian::little;
        const dbus::Limits& limits = (selector & 0x02U) != 0U ? tight : defaults;
        const auto variant = static_cast<std::uint8_t>((selector >> 2U) % 4U);
        const std::string_view sig = variant < 3U ? "osssa{sv}" : "ass";
        fuzz_body(body, sig, order, limits, variant);
    }
    return 0;
}
