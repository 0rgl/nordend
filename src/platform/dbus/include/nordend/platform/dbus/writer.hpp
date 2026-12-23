#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "nordend/core/secret.hpp"
#include "nordend/platform/dbus/error.hpp"
#include "nordend/platform/dbus/limits.hpp"

namespace nordend::platform::dbus {

// Marshals D-Bus values in little-endian byte order with alignment, zero padding, and descriptor
// tracking. Tracks the body signature as top-level values are written, and checks that elements
// inside arrays, structs, dict entries and variants match their declared types. After an error
// every call fails with the same error.
class Writer {
public:
    explicit Writer(const Limits& limits = {});

    std::expected<void, Error> byte(std::uint8_t value);
    std::expected<void, Error> boolean(bool value);
    std::expected<void, Error> int16(std::int16_t value);
    std::expected<void, Error> uint16(std::uint16_t value);
    std::expected<void, Error> int32(std::int32_t value);
    std::expected<void, Error> uint32(std::uint32_t value);
    std::expected<void, Error> int64(std::int64_t value);
    std::expected<void, Error> uint64(std::uint64_t value);
    std::expected<void, Error> float64(double value);
    std::expected<void, Error> string(std::string_view value);
    std::expected<void, Error> object_path(std::string_view path);
    std::expected<void, Error> signature(std::string_view sig);
    // Appends `fd` to the descriptor list and writes its index as `h`. Does not take ownership.
    std::expected<void, Error> unix_fd(int fd);
    // Writes a whole `ay` at once.
    std::expected<void, Error> bytes(std::span<const std::byte> values);

    // Containers: open, write elements or fields, then close().
    // `element` is the array's element type (e.g. "u", "{sv}", "(is)").
    std::expected<void, Error> open_array(std::string_view element);
    std::expected<void, Error> open_struct();
    std::expected<void, Error> open_dict_entry();
    // `type` is the single complete type of the value inside the variant.
    std::expected<void, Error> open_variant(std::string_view type);
    std::expected<void, Error> close();

    // Fails if an error occurred or a container is still open.
    [[nodiscard]] std::expected<void, Error> finish() const;

    [[nodiscard]] std::span<const std::byte> data() const { return data_; }

    [[nodiscard]] std::string_view body_signature() const { return signature_; }

    [[nodiscard]] std::span<const int> fds() const { return fds_; }

private:
    enum class Kind : std::uint8_t { top, array, structure, dict_entry, variant };

    struct Frame {
        std::size_t length_pos{0};   // array's 4-byte length field in data_
        std::size_t start_pos{0};    // byte after the array's element alignment padding
        std::size_t type_offset{0};  // slice start in type_stack_ (when typed)
        std::size_t type_mark{0};    // type_stack_.size() to restore on close
        std::size_t count{0};        // values written into an untyped struct
        std::uint16_t type_len{0};   // slice length in type_stack_ (when typed)
        std::uint16_t at{0};         // next type code in the slice (when typed)
        std::uint16_t step{0};       // type codes parent advances on close (when parent typed)
        Kind kind{Kind::top};
        bool typed{false};
    };

    [[nodiscard]] bool failed() const { return !error_.reason.empty(); }

    [[nodiscard]] Frame& current() { return frames_.at(frame_count_ - 1); }

    [[nodiscard]] const Frame& current() const { return frames_.at(frame_count_ - 1); }

    [[nodiscard]] std::string_view current_types() const;
    bool fail(std::string_view reason);
    std::unexpected<Error> refuse(std::string_view reason);
    bool check_signature_room(std::size_t add);
    bool begin_scalar(char code);
    void end_scalar(char code);
    void advance(std::size_t step);
    bool check_append(std::size_t count);
    bool align(std::size_t boundary);
    bool append_zeros(std::size_t count);
    bool append_raw(std::span<const std::byte> raw);
    bool append_chars(std::string_view text);
    std::expected<void, Error> write_text(char code, std::string_view text);

    template <class T>
    std::expected<void, Error> write_fixed(char code, T value);

    std::size_t max_message_;
    std::size_t max_array_;
    std::size_t max_fds_;
    core::WipedVector<std::byte> data_;  // may carry a passphrase
    std::string signature_;
    std::string type_stack_;
    std::vector<int> fds_;
    int untyped_struct_depth_{0};
    std::size_t outer_array_frame_{0};  // 0 when outside any array; bounds writes to max_array_
    std::size_t frame_count_{1};
    std::array<Frame, static_cast<std::size_t>(kMaxDepth) + 1> frames_{};
    Error error_;
};

}  // namespace nordend::platform::dbus
