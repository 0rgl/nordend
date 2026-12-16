#pragma once

#include <cstddef>
#include <expected>
#include <string>

#include "nordend/platform/dbus/error.hpp"
#include "nordend/platform/dbus/message.hpp"

namespace nordend::platform::dbus {

// D-Bus specification maximum match rule length (DBUS_MAXIMUM_MATCH_RULE_LENGTH).
inline constexpr std::size_t kMaxMatchRuleBytes = 1024;

// Signal subscription filter for AddMatch/RemoveMatch and local verification of incoming signals.
struct MatchRule {
    std::string sender;
    std::string path;
    std::string path_namespace;
    std::string interface;
    std::string member;
    std::string arg0;
    bool has_arg0{false};
};

// Validates fields and builds a safely quoted D-Bus match rule string for type='signal'.
[[nodiscard]] std::expected<std::string, Error> format_match_rule(const MatchRule& rule);

// Checks whether an incoming signal matches `rule` locally (the bus may deliver broader traffic).
// For well-known sender names, the wire sender is the owner's unique name (starts with ':'), so
// unique senders and org.freedesktop.DBus are matched exactly while well-known senders require a
// unique-name (or matching) wire sender.
[[nodiscard]] bool matches_signal(const MatchRule& rule, const MessageView& view,
                                  const Limits& limits = {});

}  // namespace nordend::platform::dbus
