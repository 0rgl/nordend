#include "nordend/platform/dbus/object_server.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <fstream>
#include <set>
#include <utility>

#include "nordend/platform/dbus/names.hpp"
#include "nordend/platform/dbus/reader.hpp"
#include "nordend/platform/dbus/run_until.hpp"
#include "nordend/platform/dbus/signature.hpp"

namespace nordend::platform::dbus {
namespace {

constexpr std::string_view kBusService = "org.freedesktop.DBus";
constexpr std::string_view kBusPath = "/org/freedesktop/DBus";
constexpr std::string_view kPeerInterface = "org.freedesktop.DBus.Peer";
constexpr std::string_view kIntrospectableInterface = "org.freedesktop.DBus.Introspectable";

constexpr std::string_view kErrorFailed = "org.freedesktop.DBus.Error.Failed";
constexpr std::string_view kErrorUnknownObject = "org.freedesktop.DBus.Error.UnknownObject";
constexpr std::string_view kErrorUnknownInterface = "org.freedesktop.DBus.Error.UnknownInterface";
constexpr std::string_view kErrorUnknownMethod = "org.freedesktop.DBus.Error.UnknownMethod";
constexpr std::string_view kErrorInvalidArgs = "org.freedesktop.DBus.Error.InvalidArgs";

std::expected<std::string, Error> read_machine_id_file(const char* path) {
    std::ifstream in{path};
    if (!in.is_open()) {
        return std::unexpected(Error{"cannot open machine-id"});
    }
    std::string line;
    std::getline(in, line);
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) {
        line.pop_back();
    }
    if (line.size() != 32) {
        return std::unexpected(Error{"invalid machine-id length"});
    }
    for (char& ch : line) {
        const auto uch = static_cast<unsigned char>(ch);
        if (std::isxdigit(uch) == 0) {
            return std::unexpected(Error{"invalid machine-id character"});
        }
        ch = static_cast<char>(std::tolower(uch));
    }
    return line;
}

void append_arg_xml(std::string& out, const ArgSpec& arg, std::string_view direction) {
    out += "      <arg";
    if (!arg.name.empty()) {
        out += " name=\"";
        out += ObjectServer::escape_xml(arg.name);
        out += '"';
    }
    out += " type=\"";
    out += ObjectServer::escape_xml(arg.signature);
    out += "\" direction=\"";
    out += direction;
    out += "\"/>\n";
}

bool is_valid_arg_name(std::string_view name) {
    if (name.empty()) {
        return true;
    }
    if (name.size() > kMaxNameBytes) {
        return false;
    }
    for (const char ch : name) {
        const auto uch = static_cast<unsigned char>(ch);
        if (uch < 0x20U || uch == 0x7FU) {
            return false;
        }
    }
    Writer check;
    return check.string(name).has_value();
}

}  // namespace

std::expected<RequestNameReply, Error> request_name(Connection& connection, std::string_view name,
                                                    std::uint32_t flags,
                                                    Connection::TimePoint deadline) {
    if (!is_bus_name(name) || name.starts_with(':')) {
        return std::unexpected(Error{"invalid well-known bus name"});
    }
    const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(
        std::max(Connection::Clock::duration{0}, deadline - Connection::Clock::now()));
    if (remaining.count() <= 0) {
        return std::unexpected(Error{"request name timed out"});
    }

    Writer body;
    if (const auto ok = body.string(name); !ok) {
        return std::unexpected(ok.error());
    }
    if (const auto ok = body.uint32(flags); !ok) {
        return std::unexpected(ok.error());
    }

    bool done = false;
    bool ok = false;
    RequestNameReply code = RequestNameReply::exists;
    Error call_error{"request name failed"};

    const CallParams params{
        .destination = kBusService,
        .path = kBusPath,
        .interface = kBusService,
        .member = "RequestName",
        .timeout = remaining,
    };
    const auto call_id =
        connection.call(params, body, [&](std::expected<ReceivedMessage, CallError> reply) {
            done = true;
            if (!reply) {
                switch (reply.error().kind) {
                    case CallErrorKind::timeout:
                        call_error = Error{"request name timed out"};
                        return;
                    case CallErrorKind::disconnected:
                        call_error = Error{"connection lost during RequestName"};
                        return;
                    case CallErrorKind::remote:
                        call_error = Error{"RequestName rejected by bus"};
                        return;
                    case CallErrorKind::protocol:
                        call_error = Error{"protocol error during RequestName"};
                        return;
                }
                return;
            }
            if (reply->header().signature != "u") {
                call_error = Error{"unexpected RequestName reply signature"};
                return;
            }
            Reader reader = reply->reader();
            const auto value = reader.uint32();
            if (!value || !reader.finish() || *value < 1U || *value > 4U) {
                call_error = Error{"invalid RequestName reply value"};
                return;
            }
            code = static_cast<RequestNameReply>(*value);
            ok = true;
        });
    if (!call_id) {
        return std::unexpected(call_id.error());
    }
    if (!run_until(connection, [&] { return done; }, deadline)) {
        connection.cancel_call(*call_id);
        if (connection.lost()) {
            return std::unexpected(Error{"connection lost during RequestName"});
        }
        return std::unexpected(Error{"request name timed out"});
    }
    if (!ok) {
        return std::unexpected(call_error);
    }
    return code;
}

// ---------------------------------------------------------------------------------------------
// MethodReply

MethodReply::MethodReply(std::weak_ptr<detail::ReplyTarget> target, std::uint32_t serial,
                         std::string destination, bool no_reply_expected) noexcept
    : target_{std::move(target)},
      serial_{serial},
      destination_{std::move(destination)},
      no_reply_expected_{no_reply_expected},
      answered_{false} {}

MethodReply::~MethodReply() { abandon(); }

MethodReply::MethodReply(MethodReply&& other) noexcept
    : target_{std::move(other.target_)},
      serial_{other.serial_},
      destination_{std::move(other.destination_)},
      no_reply_expected_{other.no_reply_expected_},
      answered_{other.answered_} {
    other.answered_ = true;
    other.serial_ = 0;
}

MethodReply& MethodReply::operator=(MethodReply&& other) noexcept {
    if (this == &other) {
        return *this;
    }
    abandon();
    target_ = std::move(other.target_);
    serial_ = other.serial_;
    destination_ = std::move(other.destination_);
    no_reply_expected_ = other.no_reply_expected_;
    answered_ = other.answered_;
    other.answered_ = true;
    other.serial_ = 0;
    return *this;
}

void MethodReply::abandon() noexcept {
    if (answered_ || no_reply_expected_) {
        answered_ = true;
        return;
    }
    // Send a standard Failed error if the server is still alive; ignore transport errors.
    [[maybe_unused]] const auto sent = error(kErrorFailed, "method handler ended without replying");
}

std::expected<void, Error> MethodReply::reply() {
    if (answered_) {
        return std::unexpected(Error{"reply already sent"});
    }
    answered_ = true;
    if (no_reply_expected_ || serial_ == 0) {
        return {};
    }
    const std::shared_ptr<detail::ReplyTarget> locked = target_.lock();
    if (!locked || !locked->alive || !locked->send) {
        return std::unexpected(Error{"connection unavailable"});
    }
    Header header{};
    header.type = MessageType::method_return;
    header.reply_serial = serial_;
    header.destination = destination_;
    const auto send_fn = locked->send;
    const auto sent = send_fn(header, nullptr);
    if (!sent) {
        return std::unexpected(sent.error());
    }
    return {};
}

std::expected<void, Error> MethodReply::reply(const Writer& body) {
    if (answered_) {
        return std::unexpected(Error{"reply already sent"});
    }
    answered_ = true;
    if (no_reply_expected_ || serial_ == 0) {
        return {};
    }
    const std::shared_ptr<detail::ReplyTarget> locked = target_.lock();
    if (!locked || !locked->alive || !locked->send) {
        return std::unexpected(Error{"connection unavailable"});
    }
    Header header{};
    header.type = MessageType::method_return;
    header.reply_serial = serial_;
    header.destination = destination_;
    const auto send_fn = locked->send;
    const auto sent = send_fn(header, &body);
    if (!sent) {
        return std::unexpected(sent.error());
    }
    return {};
}

std::expected<void, Error> MethodReply::error(std::string_view error_name,
                                              std::string_view message) {
    if (answered_) {
        return std::unexpected(Error{"reply already sent"});
    }
    answered_ = true;
    if (no_reply_expected_ || serial_ == 0) {
        return {};
    }
    if (!is_error_name(error_name)) {
        return std::unexpected(Error{"invalid error name"});
    }
    const std::shared_ptr<detail::ReplyTarget> locked = target_.lock();
    if (!locked || !locked->alive || !locked->send) {
        return std::unexpected(Error{"connection unavailable"});
    }
    Header header{};
    header.type = MessageType::error;
    header.reply_serial = serial_;
    header.destination = destination_;
    header.error_name = error_name;
    const auto send_fn = locked->send;
    if (message.empty()) {
        const auto sent = send_fn(header, nullptr);
        if (!sent) {
            return std::unexpected(sent.error());
        }
        return {};
    }
    Writer body{locked->limits};
    if (const auto ok = body.string(message); !ok) {
        return std::unexpected(ok.error());
    }
    const auto sent = send_fn(header, &body);
    if (!sent) {
        return std::unexpected(sent.error());
    }
    return {};
}

// ---------------------------------------------------------------------------------------------
// ObjectServer

ObjectServer::ObjectServer(Connection& connection, std::function<void()> on_send,
                           const Limits& limits)
    : connection_{&connection}, limits_{limits}, target_{std::make_shared<detail::ReplyTarget>()} {
    target_->limits = limits_;
    target_->send = [&connection, on_send = std::move(on_send)](
                        const Header& header,
                        const Writer* body) -> std::expected<std::uint32_t, Error> {
        if (connection.lost()) {
            return std::unexpected(Error{"connection lost"});
        }
        const std::expected<std::uint32_t, Error> sent =
            body != nullptr ? connection.send(header, *body) : connection.send(header);
        if (sent && on_send) {
            const std::function<void()> notify = on_send;
            notify();
        }
        return sent;
    };
    connection_->set_method_call_handler([this](ReceivedMessage message) { dispatch(message); });
}

ObjectServer::ObjectServer(SendFn send_fn, const Limits& limits)
    : limits_{limits}, target_{std::make_shared<detail::ReplyTarget>()} {
    target_->limits = limits_;
    target_->send = std::move(send_fn);
}

ObjectServer::~ObjectServer() {
    if (target_) {
        target_->alive = false;
        target_->send = {};
    }
    if (connection_ != nullptr) {
        connection_->set_method_call_handler({});
    }
}

std::expected<void, Error> ObjectServer::add_interface(std::string_view path,
                                                       InterfaceSpec interface) {
    if (!is_object_path(path)) {
        return std::unexpected(Error{"invalid object path"});
    }
    if (!is_interface_name(interface.name)) {
        return std::unexpected(Error{"invalid interface name"});
    }
    if (interface.name == kPeerInterface || interface.name == kIntrospectableInterface) {
        return std::unexpected(Error{"standard interface is handled automatically"});
    }

    RegisteredInterface reg;
    reg.name = std::move(interface.name);
    reg.methods.reserve(interface.methods.size());

    for (MethodSpec& method : interface.methods) {
        if (!is_member_name(method.name)) {
            return std::unexpected(Error{"invalid method name"});
        }
        if (!method.handler) {
            return std::unexpected(Error{"method handler is empty"});
        }
        const bool duplicate = std::ranges::any_of(
            reg.methods,
            [&](const RegisteredMethod& existing) { return existing.name == method.name; });
        if (duplicate) {
            return std::unexpected(Error{"duplicate method name"});
        }

        std::string in_sig;
        for (const ArgSpec& arg : method.in_args) {
            if (!is_valid_arg_name(arg.name)) {
                return std::unexpected(Error{"invalid argument name"});
            }
            if (const auto ok = validate_single_type(arg.signature); !ok) {
                return std::unexpected(ok.error());
            }
            if (in_sig.size() + arg.signature.size() > kMaxSignatureBytes) {
                return std::unexpected(Error{"input signature too long"});
            }
            in_sig += arg.signature;
        }
        if (const auto ok = validate_signature(in_sig); !ok) {
            return std::unexpected(ok.error());
        }

        std::size_t out_len = 0;
        for (const ArgSpec& arg : method.out_args) {
            if (!is_valid_arg_name(arg.name)) {
                return std::unexpected(Error{"invalid argument name"});
            }
            if (const auto ok = validate_single_type(arg.signature); !ok) {
                return std::unexpected(ok.error());
            }
            if (out_len + arg.signature.size() > kMaxSignatureBytes) {
                return std::unexpected(Error{"output signature too long"});
            }
            out_len += arg.signature.size();
        }

        reg.methods.push_back(RegisteredMethod{
            .name = std::move(method.name),
            .in_args = std::move(method.in_args),
            .out_args = std::move(method.out_args),
            .in_signature = std::move(in_sig),
            .handler = std::move(method.handler),
        });
    }

    auto it = objects_.find(path);
    if (it != objects_.end()) {
        const bool exists = std::ranges::any_of(
            it->second.interfaces,
            [&](const RegisteredInterface& iface) { return iface.name == reg.name; });
        if (exists) {
            return std::unexpected(Error{"interface already registered on path"});
        }
        it->second.interfaces.push_back(std::move(reg));
        return {};
    }

    Object object;
    object.interfaces.push_back(std::move(reg));
    objects_.emplace(std::string{path}, std::move(object));
    return {};
}

bool ObjectServer::remove_interface(std::string_view path, std::string_view interface) {
    const auto it = objects_.find(path);
    if (it == objects_.end()) {
        return false;
    }
    auto& ifaces = it->second.interfaces;
    const auto iface_it = std::ranges::find(ifaces, interface, &RegisteredInterface::name);
    if (iface_it == ifaces.end()) {
        return false;
    }
    ifaces.erase(iface_it);
    if (ifaces.empty()) {
        objects_.erase(it);
    }
    return true;
}

bool ObjectServer::remove_object(std::string_view path) {
    const auto it = objects_.find(path);
    if (it == objects_.end()) {
        return false;
    }
    objects_.erase(it);
    return true;
}

void ObjectServer::dispatch(const ReceivedMessage& message) {
    const Header& header = message.header();
    if (header.type != MessageType::method_call) {
        return;
    }
    const bool no_reply = (header.flags & kNoReplyExpected) != 0U || header.serial == 0;
    MethodReply reply{target_, header.serial, std::string{header.sender}, no_reply};

    if (header.interface == kPeerInterface) {
        handle_peer(message, std::move(reply));
        return;
    }
    if (header.interface == kIntrospectableInterface) {
        handle_introspectable(message, std::move(reply));
        return;
    }

    const auto obj_it = objects_.find(header.path);
    if (obj_it == objects_.end()) {
        if (header.interface.empty()) {
            if (header.member == "Ping" || header.member == "GetMachineId") {
                handle_peer(message, std::move(reply));
                return;
            }
            if (header.member == "Introspect") {
                handle_introspectable(message, std::move(reply));
                return;
            }
        }
        [[maybe_unused]] const auto sent = reply.error(kErrorUnknownObject, "unknown object path");
        return;
    }

    const RegisteredMethod* found = nullptr;
    if (header.interface.empty()) {
        // Prefer an interface whose method matches both name and input signature.
        for (const RegisteredInterface& iface : obj_it->second.interfaces) {
            const auto method_it =
                std::ranges::find(iface.methods, header.member, &RegisteredMethod::name);
            if (method_it != iface.methods.end()) {
                if (found == nullptr) {
                    found = &(*method_it);
                }
                if (method_it->in_signature == header.signature) {
                    found = &(*method_it);
                    break;
                }
            }
        }
        if (found == nullptr) {
            if (header.member == "Ping" || header.member == "GetMachineId") {
                handle_peer(message, std::move(reply));
                return;
            }
            if (header.member == "Introspect") {
                handle_introspectable(message, std::move(reply));
                return;
            }
            [[maybe_unused]] const auto sent = reply.error(kErrorUnknownMethod, "unknown method");
            return;
        }
    } else {
        const auto iface_it = std::ranges::find(obj_it->second.interfaces, header.interface,
                                                &RegisteredInterface::name);
        if (iface_it == obj_it->second.interfaces.end()) {
            [[maybe_unused]] const auto sent =
                reply.error(kErrorUnknownInterface, "unknown interface");
            return;
        }
        const auto method_it =
            std::ranges::find(iface_it->methods, header.member, &RegisteredMethod::name);
        if (method_it == iface_it->methods.end()) {
            [[maybe_unused]] const auto sent = reply.error(kErrorUnknownMethod, "unknown method");
            return;
        }
        found = &(*method_it);
    }

    if (header.signature != found->in_signature) {
        [[maybe_unused]] const auto sent =
            reply.error(kErrorInvalidArgs, "method signature mismatch");
        return;
    }
    if (const auto valid = validate_body(message.view, limits_); !valid) {
        [[maybe_unused]] const auto sent = reply.error(kErrorInvalidArgs, valid.error().reason);
        return;
    }

    // Copy the handler onto the stack before invoking: it may unregister or destroy this object.
    const MethodHandler handler = found->handler;
    handler(message, std::move(reply));
}

bool ObjectServer::path_exists_or_is_ancestor(std::string_view path) const {
    if (path == "/" || objects_.contains(path)) {
        return true;
    }
    return std::ranges::any_of(objects_, [path](const auto& entry) {
        const std::string& obj_path = entry.first;
        return obj_path.size() > path.size() && obj_path.starts_with(path) &&
               obj_path[path.size()] == '/';
    });
}

std::vector<std::string> ObjectServer::child_nodes(std::string_view path) const {
    std::set<std::string> children;
    for (const auto& [obj_path, object] : objects_) {
        static_cast<void>(object);
        std::string_view tail;
        if (path == "/") {
            if (obj_path.size() <= 1 || !obj_path.starts_with('/')) {
                continue;
            }
            tail = std::string_view{obj_path}.substr(1);
        } else {
            if (obj_path.size() <= path.size() + 1 || !obj_path.starts_with(path) ||
                obj_path[path.size()] != '/') {
                continue;
            }
            tail = std::string_view{obj_path}.substr(path.size() + 1);
        }
        const std::size_t slash = tail.find('/');
        children.emplace(tail.substr(0, slash));
    }
    std::vector<std::string> out;
    out.reserve(children.size());
    for (const std::string& name : children) {
        out.push_back(name);
    }
    return out;
}

std::string ObjectServer::escape_xml(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (const char ch : text) {
        switch (ch) {
            case '&':
                out += "&amp;";
                break;
            case '<':
                out += "&lt;";
                break;
            case '>':
                out += "&gt;";
                break;
            case '"':
                out += "&quot;";
                break;
            case '\'':
                out += "&apos;";
                break;
            default:
                out.push_back(ch);
                break;
        }
    }
    return out;
}

std::expected<std::string, Error> ObjectServer::read_machine_id() {
    static constexpr std::array<const char*, 2> kPaths{
        "/etc/machine-id",
        "/var/lib/dbus/machine-id",
    };
    for (const char* path : kPaths) {
        if (auto id = read_machine_id_file(path)) {
            return id;
        }
    }
    return std::unexpected(Error{"machine-id unavailable"});
}

std::string ObjectServer::introspect_xml(std::string_view path) const {
    std::string xml =
        "<!DOCTYPE node PUBLIC \"-//freedesktop//DTD D-Bus Object Introspection 1.0//EN\"\n"
        " \"http://www.freedesktop.org/standards/dbus/1.0/introspect.dtd\">\n"
        "<node>\n"
        "  <interface name=\"org.freedesktop.DBus.Peer\">\n"
        "    <method name=\"Ping\"/>\n"
        "    <method name=\"GetMachineId\">\n"
        "      <arg name=\"machine_uuid\" type=\"s\" direction=\"out\"/>\n"
        "    </method>\n"
        "  </interface>\n"
        "  <interface name=\"org.freedesktop.DBus.Introspectable\">\n"
        "    <method name=\"Introspect\">\n"
        "      <arg name=\"xml_data\" type=\"s\" direction=\"out\"/>\n"
        "    </method>\n"
        "  </interface>\n";

    if (const auto it = objects_.find(path); it != objects_.end()) {
        for (const RegisteredInterface& iface : it->second.interfaces) {
            xml += "  <interface name=\"";
            xml += escape_xml(iface.name);
            xml += "\">\n";
            for (const RegisteredMethod& method : iface.methods) {
                if (method.in_args.empty() && method.out_args.empty()) {
                    xml += "    <method name=\"";
                    xml += escape_xml(method.name);
                    xml += "\"/>\n";
                } else {
                    xml += "    <method name=\"";
                    xml += escape_xml(method.name);
                    xml += "\">\n";
                    for (const ArgSpec& arg : method.in_args) {
                        append_arg_xml(xml, arg, "in");
                    }
                    for (const ArgSpec& arg : method.out_args) {
                        append_arg_xml(xml, arg, "out");
                    }
                    xml += "    </method>\n";
                }
            }
            xml += "  </interface>\n";
        }
    }

    for (const std::string& child : child_nodes(path)) {
        xml += "  <node name=\"";
        xml += escape_xml(child);
        xml += "\"/>\n";
    }
    xml += "</node>\n";
    return xml;
}

void ObjectServer::handle_peer(const ReceivedMessage& message, MethodReply reply) {
    const Header& header = message.header();
    if (header.member == "Ping") {
        if (!header.signature.empty() || !validate_body(message.view, limits_)) {
            [[maybe_unused]] const auto sent =
                reply.error(kErrorInvalidArgs, "Ping takes no arguments");
            return;
        }
        [[maybe_unused]] const auto sent = reply.reply();
        return;
    }
    if (header.member == "GetMachineId") {
        if (!header.signature.empty() || !validate_body(message.view, limits_)) {
            [[maybe_unused]] const auto sent =
                reply.error(kErrorInvalidArgs, "GetMachineId takes no arguments");
            return;
        }
        if (!machine_id_loaded_) {
            machine_id_loaded_ = true;
            if (const auto read = read_machine_id()) {
                machine_id_ = *read;
            }
        }
        if (machine_id_.empty()) {
            [[maybe_unused]] const auto sent = reply.error(kErrorFailed, "machine-id unavailable");
            return;
        }
        Writer body{limits_};
        if (const auto ok = body.string(machine_id_); !ok) {
            [[maybe_unused]] const auto sent = reply.error(kErrorFailed, ok.error().reason);
            return;
        }
        [[maybe_unused]] const auto sent = reply.reply(body);
        return;
    }
    [[maybe_unused]] const auto sent = reply.error(kErrorUnknownMethod, "unknown Peer method");
}

void ObjectServer::handle_introspectable(const ReceivedMessage& message, MethodReply reply) const {
    const Header& header = message.header();
    if (header.member != "Introspect") {
        [[maybe_unused]] const auto sent =
            reply.error(kErrorUnknownMethod, "unknown Introspectable method");
        return;
    }
    if (!header.signature.empty() || !validate_body(message.view, limits_)) {
        [[maybe_unused]] const auto sent =
            reply.error(kErrorInvalidArgs, "Introspect takes no arguments");
        return;
    }
    if (!path_exists_or_is_ancestor(header.path)) {
        [[maybe_unused]] const auto sent = reply.error(kErrorUnknownObject, "unknown object path");
        return;
    }
    const std::string xml = introspect_xml(header.path);
    Writer body{limits_};
    if (const auto ok = body.string(xml); !ok) {
        [[maybe_unused]] const auto sent = reply.error(kErrorFailed, ok.error().reason);
        return;
    }
    [[maybe_unused]] const auto sent = reply.reply(body);
}

}  // namespace nordend::platform::dbus
