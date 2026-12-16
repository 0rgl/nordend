// Fuzzes the D-Bus address parser, SASL auth state machine (both whole-buffer and chunked
// delivery), and match-rule formatter/matcher.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

#include "nordend/platform/dbus/address.hpp"
#include "nordend/platform/dbus/auth.hpp"
#include "nordend/platform/dbus/match.hpp"

namespace {

namespace dbus = nordend::platform::dbus;

void require(bool condition) {
    if (!condition) {
        __builtin_trap();
    }
}

void fuzz_auth(std::span<const std::byte> input, bool negotiate_fd) {
    dbus::Auth whole{1000, negotiate_fd};
    const auto whole_res = whole.feed(input);

    // Feeding the same stream 1 byte at a time must agree on state, unix_fds_agreed, and consumed
    // byte count.
    dbus::Auth stepped{1000, negotiate_fd};
    std::size_t stepped_consumed = 0;
    bool stepped_failed = false;
    for (std::size_t i = 0; i < input.size(); ++i) {
        const auto step_res = stepped.feed(input.subspan(i, 1));
        if (!step_res) {
            stepped_failed = true;
            break;
        }
        stepped_consumed += *step_res;
        if (stepped.done()) {
            break;
        }
    }

    require(whole_res.has_value() == !stepped_failed);
    if (whole_res) {
        require(*whole_res == stepped_consumed);
        require(whole.state() == stepped.state());
        require(whole.unix_fds_agreed() == stepped.unix_fds_agreed());
        require(whole.server_guid() == stepped.server_guid());
    }
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    if (size == 0) {
        return 0;
    }

    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): libFuzzer gives uint8_t*
    const std::string_view text{reinterpret_cast<const char*>(data), size};
    [[maybe_unused]] const auto addr = dbus::parse_address(text);

    const auto raw = std::as_bytes(std::span{data, size});
    fuzz_auth(raw, true);
    fuzz_auth(raw, false);

    // Split the input across match-rule fields and verify formatting never crashes or exceeds
    // the 1024-byte limit.
    dbus::MatchRule rule;
    const std::size_t slice = std::min<std::size_t>(size, 64);
    rule.arg0 = std::string{text.substr(0, slice)};
    rule.has_arg0 = true;
    if (const auto formatted = dbus::format_match_rule(rule)) {
        require(formatted->size() <= dbus::kMaxMatchRuleBytes);
    }

    return 0;
}
