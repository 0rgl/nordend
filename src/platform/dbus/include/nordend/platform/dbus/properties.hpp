#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "nordend/platform/dbus/error.hpp"
#include "nordend/platform/dbus/reader.hpp"

namespace nordend::platform::dbus {

// Handle for the value inside an already-entered D-Bus variant. Call at most one `read_*()` method:
// when the variant's signature matches the expected type, the value is read into `out` and true is
// returned; when it differs, `out` stays unchanged and false is returned, leaving `read_variant()`
// / `read_properties()` to validate and skip the value with `Reader::skip()`.
class VariantReader {
public:
    VariantReader(Reader& reader, std::string_view type) noexcept : reader_{&reader}, type_{type} {}

    [[nodiscard]] std::string_view type() const noexcept { return type_; }

    [[nodiscard]] bool consumed() const noexcept { return consumed_; }

    [[nodiscard]] std::expected<bool, Error> read_bool(bool& out);
    [[nodiscard]] std::expected<bool, Error> read_uint32(std::uint32_t& out);
    [[nodiscard]] std::expected<bool, Error> read_uint64(std::uint64_t& out);
    [[nodiscard]] std::expected<bool, Error> read_int32(std::int32_t& out);
    [[nodiscard]] std::expected<bool, Error> read_int64(std::int64_t& out);
    [[nodiscard]] std::expected<bool, Error> read_float64(double& out);
    [[nodiscard]] std::expected<bool, Error> read_string(std::string& out);
    [[nodiscard]] std::expected<bool, Error> read_object_path(std::string& out);
    [[nodiscard]] std::expected<bool, Error> read_bytes(std::span<const std::byte>& out);

    // Reads a compound value whose signature equals `expected_type` using `fn(Reader&)`.
    template <class Fn>
    [[nodiscard]] std::expected<bool, Error> read_as(std::string_view expected_type, Fn&& fn) {
        if (consumed_ || type_ != expected_type) {
            return false;
        }
        consumed_ = true;
        if (const std::expected<void, Error> ok = std::forward<Fn>(fn)(*reader_); !ok) {
            return std::unexpected(ok.error());
        }
        return true;
    }

    [[nodiscard]] std::expected<void, Error> skip_if_unconsumed() {
        if (consumed_) {
            return {};
        }
        consumed_ = true;
        return reader_->skip();
    }

private:
    Reader* reader_;
    std::string_view type_;
    bool consumed_{false};
};

// Enters a single `v`, invokes `fn(VariantReader&)`, skips any unconsumed value (type mismatch or
// ignored), and leaves the variant. Fails with Error on wire or structural errors.
template <class Fn>
[[nodiscard]] std::expected<void, Error> read_variant(Reader& reader, Fn&& fn) {
    const std::expected<std::string_view, Error> vtype = reader.enter_variant();
    if (!vtype) {
        return std::unexpected(vtype.error());
    }
    VariantReader variant{reader, *vtype};
    if (const std::expected<void, Error> ok = std::forward<Fn>(fn)(variant); !ok) {
        return std::unexpected(ok.error());
    }
    if (const std::expected<void, Error> skipped = variant.skip_if_unconsumed(); !skipped) {
        return std::unexpected(skipped.error());
    }
    return reader.leave();
}

// Walks an `a{sv}` property dictionary, invoking `fn(std::string_view key, VariantReader&)` for
// every entry. Unknown keys and wrong-typed variants are validated and skipped automatically.
template <class Fn>
[[nodiscard]] std::expected<void, Error> read_properties(Reader& reader, Fn fn) {
    if (!reader.at_end() && reader.next_type() != "a{sv}") {
        return std::unexpected(Error{"expected a{sv} property dictionary"});
    }
    if (const std::expected<void, Error> entered = reader.enter_array(); !entered) {
        return std::unexpected(entered.error());
    }
    while (!reader.at_end()) {
        if (const std::expected<void, Error> entry = reader.enter_dict_entry(); !entry) {
            return std::unexpected(entry.error());
        }
        const std::expected<std::string_view, Error> key = reader.string();
        if (!key) {
            return std::unexpected(key.error());
        }
        const std::expected<void, Error> val =
            read_variant(reader, [&](VariantReader& variant) -> std::expected<void, Error> {
                return fn(*key, variant);
            });
        if (!val) {
            return std::unexpected(val.error());
        }
        if (const std::expected<void, Error> left = reader.leave(); !left) {
            return std::unexpected(left.error());
        }
    }
    return reader.leave();
}

}  // namespace nordend::platform::dbus
