#include "nordend/platform/dbus/auth.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>

namespace nordend::platform::dbus {
namespace {

constexpr std::string_view kHex = "0123456789abcdef";

bool is_hex_digit(char c) noexcept {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

bool is_valid_guid(std::string_view guid) noexcept {
    if (guid.empty() || (guid.size() % 2U) != 0U) {
        return false;
    }
    return std::ranges::all_of(guid, is_hex_digit);
}

bool ascii_hex_equal(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    const auto lower = [](char c) noexcept {
        return (c >= 'A' && c <= 'F') ? static_cast<char>(c - 'A' + 'a') : c;
    };
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (lower(a[i]) != lower(b[i])) {
            return false;
        }
    }
    return true;
}

bool is_word_or_prefix(std::string_view line, std::string_view word) noexcept {
    if (line == word) {
        return true;
    }
    return line.size() > word.size() && line.starts_with(word) && line[word.size()] == ' ';
}

std::string hex_encode_uid(std::uint32_t uid) {
    std::array<char, 16> decimal{};
    const auto [end, ec] = std::to_chars(decimal.data(), decimal.data() + decimal.size(), uid);
    const std::size_t len = ec == std::errc{} ? static_cast<std::size_t>(end - decimal.data()) : 0U;
    std::string encoded;
    encoded.reserve(len * 2U);
    for (const char ch : std::string_view{decimal.data(), len}) {
        const unsigned byte = static_cast<unsigned char>(ch);
        encoded.push_back(kHex[(byte >> 4U) & 0x0FU]);
        encoded.push_back(kHex[byte & 0x0FU]);
    }
    return encoded;
}

}  // namespace

Auth::Auth(std::uint32_t uid, bool negotiate_unix_fd, std::string_view expected_guid)
    : negotiate_unix_fd_{negotiate_unix_fd}, expected_guid_{expected_guid} {
    const std::string hex_uid = hex_encode_uid(uid);
    // D-Bus authentication starts with a single NUL byte followed by ASCII CRLF commands.
    out_.reserve(1U + 14U + hex_uid.size() + 2U);
    out_.push_back(std::byte{0});
    queue_text("AUTH EXTERNAL ");
    queue_text(hex_uid);
    queue_text("\r\n");
}

std::span<const std::byte> Auth::outgoing() const noexcept {
    return std::span<const std::byte>{out_}.subspan(out_offset_);
}

void Auth::consume_outgoing(std::size_t count) {
    const std::size_t remaining = out_.size() - out_offset_;
    if (count >= remaining) {
        out_.clear();
        out_offset_ = 0;
        return;
    }
    out_offset_ += count;
}

std::expected<std::size_t, Error> Auth::feed(std::span<const std::byte> data) {
    if (state_ == State::failed) {
        return std::unexpected(error_);
    }
    if (state_ == State::done) {
        return std::size_t{0};
    }

    std::size_t consumed = 0;
    while (consumed < data.size() &&
           (state_ == State::awaiting_ok || state_ == State::awaiting_unix_fd)) {
        const auto byte = std::to_integer<unsigned char>(data[consumed]);
        ++consumed;

        if (byte == '\n') {
            if (line_.empty() || line_.back() != '\r') {
                return std::unexpected(fail("auth line missing CR before LF").error());
            }
            line_.pop_back();
            ++lines_received_;
            if (lines_received_ > kMaxLines) {
                return std::unexpected(fail("too many auth lines").error());
            }
            const std::expected<void, Error> step = handle_line(line_);
            line_.clear();
            if (!step) {
                return std::unexpected(step.error());
            }
            continue;
        }

        if (byte == '\0' || byte >= 0x7FU) {
            return std::unexpected(fail("non-ASCII byte in auth line").error());
        }
        if (byte < 0x20U && byte != '\r') {
            return std::unexpected(fail("control byte in auth line").error());
        }
        if (!line_.empty() && line_.back() == '\r') {
            return std::unexpected(fail("bare CR in auth line").error());
        }
        // Account for the trailing "\r\n" within kMaxLineBytes.
        if (line_.size() + 1U >= kMaxLineBytes) {
            return std::unexpected(fail("auth line too long").error());
        }
        line_.push_back(static_cast<char>(byte));
    }
    return consumed;
}

std::expected<void, Error> Auth::fail(std::string_view reason) {
    state_ = State::failed;
    error_ = Error{reason};
    return std::unexpected(error_);
}

std::expected<void, Error> Auth::handle_line(std::string_view line) {
    if (state_ == State::awaiting_ok) {
        if (line.starts_with("OK ")) {
            const std::string_view guid = line.substr(3);
            if (!is_valid_guid(guid)) {
                return fail("invalid GUID in auth OK");
            }
            if (!expected_guid_.empty() && !ascii_hex_equal(guid, expected_guid_)) {
                return fail("server GUID mismatch");
            }
            server_guid_.assign(guid);
            if (negotiate_unix_fd_) {
                queue_text("NEGOTIATE_UNIX_FD\r\n");
                state_ = State::awaiting_unix_fd;
            } else {
                queue_text("BEGIN\r\n");
                state_ = State::done;
            }
            return {};
        }
        if (is_word_or_prefix(line, "REJECTED")) {
            return fail("authentication rejected");
        }
        if (is_word_or_prefix(line, "ERROR")) {
            return fail("authentication error");
        }
        return fail("unexpected authentication response");
    }

    if (state_ == State::awaiting_unix_fd) {
        if (line == "AGREE_UNIX_FD") {
            unix_fds_agreed_ = true;
            queue_text("BEGIN\r\n");
            state_ = State::done;
            return {};
        }
        // Per the D-Bus spec, a server without Unix fd passing replies ERROR to NEGOTIATE_UNIX_FD.
        if (is_word_or_prefix(line, "ERROR")) {
            unix_fds_agreed_ = false;
            queue_text("BEGIN\r\n");
            state_ = State::done;
            return {};
        }
        if (is_word_or_prefix(line, "REJECTED")) {
            return fail("authentication rejected");
        }
        return fail("unexpected response to NEGOTIATE_UNIX_FD");
    }

    return fail("unexpected authentication state");
}

void Auth::queue_text(std::string_view text) {
    const std::size_t old_size = out_.size();
    out_.resize(old_size + text.size());
    std::memcpy(out_.data() + old_size, text.data(), text.size());
}

}  // namespace nordend::platform::dbus
