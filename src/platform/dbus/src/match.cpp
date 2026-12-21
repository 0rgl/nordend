#include "nordend/platform/dbus/match.hpp"

#include <string_view>

#include "nordend/platform/dbus/names.hpp"
#include "nordend/platform/dbus/reader.hpp"
#include "wire.hpp"

namespace nordend::platform::dbus {
namespace {

constexpr std::string_view kBusService = "org.freedesktop.DBus";

// Per the D-Bus specification's Match Rules quoting: inside single quotes, backslash is literal
// and only '\'' ends the quote; outside single quotes, \' is a literal apostrophe.
void append_quoted_pair(std::string& out, std::string_view key, std::string_view value) {
    out.push_back(',');
    out.append(key);
    out.append("='");
    for (const char c : value) {
        if (c == '\'') {
            out.append("'\\''");
        } else {
            out.push_back(c);
        }
    }
    out.push_back('\'');
}

bool matches_path_namespace(std::string_view path, std::string_view ns) noexcept {
    if (ns == "/") {
        return !path.empty() && path.front() == '/';
    }
    if (path == ns) {
        return true;
    }
    return path.size() > ns.size() && path.starts_with(ns) && path[ns.size()] == '/';
}

}  // namespace

std::expected<std::string, Error> format_match_rule(const MatchRule& rule) {
    if (!rule.sender.empty() && !is_bus_name(rule.sender)) {
        return std::unexpected(Error{"invalid sender in match rule"});
    }
    if (!rule.path.empty() && !rule.path_namespace.empty()) {
        return std::unexpected(Error{"match rule cannot set both path and path_namespace"});
    }
    if (!rule.path.empty() && !is_object_path(rule.path)) {
        return std::unexpected(Error{"invalid path in match rule"});
    }
    if (!rule.path_namespace.empty() && !is_object_path(rule.path_namespace)) {
        return std::unexpected(Error{"invalid path_namespace in match rule"});
    }
    if (!rule.interface.empty() && !is_interface_name(rule.interface)) {
        return std::unexpected(Error{"invalid interface in match rule"});
    }
    if (!rule.member.empty() && !is_member_name(rule.member)) {
        return std::unexpected(Error{"invalid member in match rule"});
    }
    if (rule.has_arg0 && !wire::is_valid_string(rule.arg0)) {
        return std::unexpected(Error{"invalid arg0 in match rule"});
    }

    std::string out;
    out.reserve(128);
    out.append("type='signal'");
    if (!rule.sender.empty()) {
        append_quoted_pair(out, "sender", rule.sender);
    }
    if (!rule.path.empty()) {
        append_quoted_pair(out, "path", rule.path);
    }
    if (!rule.path_namespace.empty()) {
        append_quoted_pair(out, "path_namespace", rule.path_namespace);
    }
    if (!rule.interface.empty()) {
        append_quoted_pair(out, "interface", rule.interface);
    }
    if (!rule.member.empty()) {
        append_quoted_pair(out, "member", rule.member);
    }
    if (rule.has_arg0) {
        append_quoted_pair(out, "arg0", rule.arg0);
    }
    if (out.size() > kMaxMatchRuleBytes) {
        return std::unexpected(Error{"match rule exceeds 1024 bytes"});
    }
    return out;
}

bool matches_signal(const MatchRule& rule, const MessageView& view, const Limits& limits) {
    if (view.header.type != MessageType::signal) {
        return false;
    }
    if (!rule.sender.empty()) {
        const bool exact_sender = rule.sender == kBusService || rule.sender.starts_with(':');
        if (exact_sender) {
            if (view.header.sender != rule.sender) {
                return false;
            }
        } else if (view.header.sender != rule.sender && !view.header.sender.starts_with(':')) {
            return false;
        }
    }
    if (!rule.path.empty() && view.header.path != rule.path) {
        return false;
    }
    if (!rule.path_namespace.empty() &&
        !matches_path_namespace(view.header.path, rule.path_namespace)) {
        return false;
    }
    if (!rule.interface.empty() && view.header.interface != rule.interface) {
        return false;
    }
    if (!rule.member.empty() && view.header.member != rule.member) {
        return false;
    }
    if (rule.has_arg0) {
        if (view.header.signature.empty() || view.header.signature.front() != 's') {
            return false;
        }
        Reader reader = view.reader(limits);
        const std::expected<std::string_view, Error> first = reader.string();
        if (!first || *first != rule.arg0) {
            return false;
        }
    }
    return true;
}

}  // namespace nordend::platform::dbus
