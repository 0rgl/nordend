#include "nordend/platform/dbus/writer.hpp"

#include <array>
#include <bit>
#include <cstring>

#include "nordend/platform/dbus/names.hpp"
#include "nordend/platform/dbus/signature.hpp"
#include "wire.hpp"

namespace nordend::platform::dbus {

Writer::Writer(const Limits& limits)
    : max_message_{wire::max_message_bytes(limits)},
      max_array_{wire::max_array_bytes(limits)},
      max_fds_{limits.max_fds} {
    frames_[0] = {.kind = Kind::top, .typed = false};
}

template <class T>
std::expected<void, Error> Writer::write_fixed(char code, T value) {
    if (!begin_scalar(code) || !align(sizeof(T))) {
        return std::unexpected(error_);
    }
    std::array<std::byte, sizeof(T)> encoded{};
    wire::store_le<T>(encoded.data(), value);
    if (!append_raw(encoded)) {
        return std::unexpected(error_);
    }
    end_scalar(code);
    return {};
}

std::expected<void, Error> Writer::byte(std::uint8_t value) { return write_fixed('y', value); }

std::expected<void, Error> Writer::boolean(bool value) {
    return write_fixed<std::uint32_t>('b', value ? 1U : 0U);
}

std::expected<void, Error> Writer::int16(std::int16_t value) { return write_fixed('n', value); }

std::expected<void, Error> Writer::uint16(std::uint16_t value) { return write_fixed('q', value); }

std::expected<void, Error> Writer::int32(std::int32_t value) { return write_fixed('i', value); }

std::expected<void, Error> Writer::uint32(std::uint32_t value) { return write_fixed('u', value); }

std::expected<void, Error> Writer::int64(std::int64_t value) { return write_fixed('x', value); }

std::expected<void, Error> Writer::uint64(std::uint64_t value) { return write_fixed('t', value); }

std::expected<void, Error> Writer::float64(double value) {
    return write_fixed<std::uint64_t>('d', std::bit_cast<std::uint64_t>(value));
}

std::expected<void, Error> Writer::string(std::string_view value) {
    if (!begin_scalar('s')) {
        return std::unexpected(error_);
    }
    if (!wire::is_valid_string(value)) {
        return refuse("string is not UTF-8 or holds a NUL");
    }
    return write_text('s', value);
}

std::expected<void, Error> Writer::object_path(std::string_view path) {
    if (!begin_scalar('o')) {
        return std::unexpected(error_);
    }
    if (!is_object_path(path)) {
        return refuse("not an object path");
    }
    return write_text('o', path);
}

std::expected<void, Error> Writer::signature(std::string_view sig) {
    if (!begin_scalar('g')) {
        return std::unexpected(error_);
    }
    if (const std::expected<void, Error> valid = validate_signature(sig); !valid) {
        return refuse(valid.error().reason);
    }
    const auto len = static_cast<std::byte>(sig.size());
    if (!check_append(1 + sig.size() + 1) || !append_raw(std::span<const std::byte>{&len, 1}) ||
        !append_chars(sig) || !append_zeros(1)) {
        return std::unexpected(error_);
    }
    end_scalar('g');
    return {};
}

std::expected<void, Error> Writer::unix_fd(int fd) {
    if (!begin_scalar('h')) {
        return std::unexpected(error_);
    }
    if (fd < 0) {
        return refuse("negative file descriptor");
    }
    if (fds_.size() >= max_fds_) {
        return refuse("too many file descriptors");
    }
    if (!align(4)) {
        return std::unexpected(error_);
    }
    std::array<std::byte, 4> encoded{};
    wire::store_le<std::uint32_t>(encoded.data(), static_cast<std::uint32_t>(fds_.size()));
    if (!append_raw(encoded)) {
        return std::unexpected(error_);
    }
    fds_.push_back(fd);
    end_scalar('h');
    return {};
}

std::expected<void, Error> Writer::bytes(std::span<const std::byte> values) {
    if (failed()) {
        return std::unexpected(error_);
    }
    if (frame_count_ >= frames_.size()) {
        return refuse("values nested too deep");
    }
    if (values.size() > max_array_) {
        return refuse("array longer than the limit");
    }
    const Frame& parent = current();
    if (parent.typed) {
        const std::string_view types = current_types();
        if (parent.at >= parent.type_len) {
            return refuse("container is already full");
        }
        if (types.substr(parent.at, 2) != "ay") {
            return refuse("value of another type");
        }
    } else if (!check_signature_room(2)) {
        return std::unexpected(error_);
    }
    if (!align(4) || !check_append(4 + values.size())) {
        return std::unexpected(error_);
    }
    std::array<std::byte, 4> len{};
    wire::store_le<std::uint32_t>(len.data(), static_cast<std::uint32_t>(values.size()));
    if (!append_raw(len) || !append_raw(values)) {
        return std::unexpected(error_);
    }
    if (current().typed) {
        advance(2);
    } else {
        signature_.append("ay");
        ++current().count;
    }
    return {};
}

std::expected<void, Error> Writer::open_array(std::string_view element) {
    if (failed()) {
        return std::unexpected(error_);
    }
    if (element.empty()) {
        return refuse("array element type is empty");
    }
    if (frame_count_ >= frames_.size()) {
        return refuse("values nested too deep");
    }

    const Frame& parent = current();
    std::size_t slice_offset = 0;
    const std::size_t mark = type_stack_.size();
    std::uint16_t step = 0;
    std::array<char, kMaxSignatureBytes> full{};
    std::string_view stable_element = element;

    if (parent.typed) {
        if (parent.at >= parent.type_len) {
            return refuse("container is already full");
        }
        const std::string_view types = current_types();
        if (types[parent.at] != 'a') {
            return refuse("value of another type");
        }
        const std::string_view rest = types.substr(std::size_t{parent.at} + 1);
        const std::string_view expected = rest.substr(0, single_type_length(rest));
        if (element != expected) {
            return refuse("array element type does not match signature");
        }
        slice_offset = parent.type_offset + parent.at + 1;
        step = static_cast<std::uint16_t>(1 + element.size());
    } else {
        if (element.size() >= kMaxSignatureBytes || !check_signature_room(1 + element.size())) {
            return refuse("signature longer than 255 bytes");
        }
        full[0] = 'a';
        std::memcpy(full.data() + 1, element.data(), element.size());
        const std::string_view array_type{full.data(), 1 + element.size()};
        if (const std::expected<void, Error> valid =
                wire::validate_single_type_at(array_type, 0, untyped_struct_depth_);
            !valid) {
            return refuse(valid.error().reason);
        }
        stable_element = array_type.substr(1);
        slice_offset = mark;
    }

    if (!align(4)) {
        return std::unexpected(error_);
    }
    const std::size_t length_pos = data_.size();
    if (!append_zeros(4) || !align(alignment(stable_element.front()))) {
        return std::unexpected(error_);
    }
    const std::size_t start_pos = data_.size();

    if (!parent.typed) {
        signature_.push_back('a');
        signature_.append(stable_element);
        type_stack_.append(stable_element);
    }

    frames_.at(frame_count_) = {.length_pos = length_pos,
                                .start_pos = start_pos,
                                .type_offset = slice_offset,
                                .type_mark = mark,
                                .count = 0,
                                .type_len = static_cast<std::uint16_t>(stable_element.size()),
                                .at = 0,
                                .step = step,
                                .kind = Kind::array,
                                .typed = true};
    if (outer_array_frame_ == 0) {
        outer_array_frame_ = frame_count_;
    }
    ++frame_count_;
    return {};
}

std::expected<void, Error> Writer::open_struct() {
    if (failed()) {
        return std::unexpected(error_);
    }
    if (frame_count_ >= frames_.size()) {
        return refuse("values nested too deep");
    }
    const Frame& parent = current();
    const std::size_t mark = type_stack_.size();

    if (parent.typed) {
        if (parent.at >= parent.type_len) {
            return refuse("container is already full");
        }
        const std::string_view types = current_types();
        if (types[parent.at] != '(') {
            return refuse("value of another type");
        }
        const std::string_view rest = types.substr(parent.at);
        const std::size_t length = (parent.kind == Kind::array && parent.at == 0)
                                       ? types.size()
                                       : single_type_length(rest);
        if (!align(8)) {
            return std::unexpected(error_);
        }
        frames_.at(frame_count_) = {.length_pos = 0,
                                    .start_pos = 0,
                                    .type_offset = parent.type_offset + parent.at + 1,
                                    .type_mark = mark,
                                    .count = 0,
                                    .type_len = static_cast<std::uint16_t>(length - 2),
                                    .at = 0,
                                    .step = static_cast<std::uint16_t>(length),
                                    .kind = Kind::structure,
                                    .typed = true};
        ++frame_count_;
        return {};
    }

    if (untyped_struct_depth_ >= kMaxStructDepth) {
        return refuse("structs nested too deep in a signature");
    }
    // A non-empty struct needs at least '(', one field type code, and ')'.
    if (!check_signature_room(3)) {
        return std::unexpected(error_);
    }
    if (!align(8)) {
        return std::unexpected(error_);
    }
    signature_.push_back('(');
    ++untyped_struct_depth_;
    frames_.at(frame_count_) = {.length_pos = 0,
                                .start_pos = 0,
                                .type_offset = 0,
                                .type_mark = mark,
                                .count = 0,
                                .type_len = 0,
                                .at = 0,
                                .step = 0,
                                .kind = Kind::structure,
                                .typed = false};
    ++frame_count_;
    return {};
}

std::expected<void, Error> Writer::open_dict_entry() {
    if (failed()) {
        return std::unexpected(error_);
    }
    if (frame_count_ >= frames_.size()) {
        return refuse("values nested too deep");
    }
    const Frame& parent = current();
    if (parent.kind != Kind::array || parent.at != 0) {
        return refuse("dict entry outside a dict array");
    }
    const std::string_view types = current_types();
    if (types.empty() || types.front() != '{') {
        return refuse("dict entry outside a dict array");
    }
    if (!align(8)) {
        return std::unexpected(error_);
    }
    frames_.at(frame_count_) = {.length_pos = 0,
                                .start_pos = 0,
                                .type_offset = parent.type_offset + 1,
                                .type_mark = type_stack_.size(),
                                .count = 0,
                                .type_len = static_cast<std::uint16_t>(types.size() - 2),
                                .at = 0,
                                .step = static_cast<std::uint16_t>(types.size()),
                                .kind = Kind::dict_entry,
                                .typed = true};
    ++frame_count_;
    return {};
}

std::expected<void, Error> Writer::open_variant(std::string_view type) {
    if (failed()) {
        return std::unexpected(error_);
    }
    if (frame_count_ >= frames_.size()) {
        return refuse("values nested too deep");
    }
    if (const std::expected<void, Error> valid = validate_single_type(type); !valid) {
        return refuse(valid.error().reason);
    }
    if (!begin_scalar('v')) {
        return std::unexpected(error_);
    }
    // Copy before mutating signature_ in case `type` aliases it.
    std::array<char, kMaxSignatureBytes> stable_buf{};
    std::memcpy(stable_buf.data(), type.data(), type.size());
    const std::string_view stable_type{stable_buf.data(), type.size()};

    const auto len = static_cast<std::byte>(stable_type.size());
    if (!check_append(1 + stable_type.size() + 1) ||
        !append_raw(std::span<const std::byte>{&len, 1}) || !append_chars(stable_type) ||
        !append_zeros(1)) {
        return std::unexpected(error_);
    }
    const bool parent_typed = current().typed;
    if (!parent_typed) {
        signature_.push_back('v');
    }
    const std::size_t mark = type_stack_.size();
    type_stack_.append(stable_type);
    frames_.at(frame_count_) = {.length_pos = 0,
                                .start_pos = 0,
                                .type_offset = mark,
                                .type_mark = mark,
                                .count = 0,
                                .type_len = static_cast<std::uint16_t>(stable_type.size()),
                                .at = 0,
                                .step = static_cast<std::uint16_t>(parent_typed ? 1 : 0),
                                .kind = Kind::variant,
                                .typed = true};
    ++frame_count_;
    return {};
}

std::expected<void, Error> Writer::close() {
    if (failed()) {
        return std::unexpected(error_);
    }
    if (frame_count_ == 1) {
        return refuse("no container to close");
    }
    const Frame frame = current();
    switch (frame.kind) {
        case Kind::array: {
            if (frame.at != 0) {
                return refuse("array closed mid-element");
            }
            const std::size_t byte_len = data_.size() - frame.start_pos;
            if (byte_len > max_array_) {
                return refuse("array longer than the limit");
            }
            wire::store_le<std::uint32_t>(data_.data() + frame.length_pos,
                                          static_cast<std::uint32_t>(byte_len));
            break;
        }
        case Kind::structure:
            if (frame.typed) {
                if (frame.at != frame.type_len) {
                    return refuse("struct closed before all fields were written");
                }
            } else {
                if (frame.count == 0) {
                    return refuse("empty struct");
                }
                signature_.push_back(')');
                --untyped_struct_depth_;
            }
            break;
        case Kind::dict_entry:
            if (frame.at != frame.type_len) {
                return refuse("dict entry closed before key and value were written");
            }
            break;
        case Kind::variant:
            if (frame.at != frame.type_len) {
                return refuse("variant closed without a value");
            }
            break;
        case Kind::top:
            break;
    }
    type_stack_.resize(frame.type_mark);
    --frame_count_;
    if (outer_array_frame_ == frame_count_) {
        outer_array_frame_ = 0;
    }
    if (current().typed) {
        advance(frame.step);
    } else {
        ++current().count;
    }
    return {};
}

std::expected<void, Error> Writer::finish() const {
    if (failed()) {
        return std::unexpected(error_);
    }
    if (frame_count_ != 1) {
        return std::unexpected(Error{"container not closed"});
    }
    return {};
}

std::string_view Writer::current_types() const {
    const Frame& frame = current();
    return std::string_view{type_stack_}.substr(frame.type_offset, frame.type_len);
}

bool Writer::fail(std::string_view reason) {
    if (!failed()) {
        error_ = Error{reason};
    }
    return false;
}

std::unexpected<Error> Writer::refuse(std::string_view reason) {
    fail(reason);
    return std::unexpected(error_);
}

bool Writer::check_signature_room(std::size_t add) {
    const auto open_closes = static_cast<std::size_t>(untyped_struct_depth_);
    if (add > kMaxSignatureBytes || signature_.size() + open_closes > kMaxSignatureBytes - add) {
        return fail("signature longer than 255 bytes");
    }
    return true;
}

bool Writer::begin_scalar(char code) {
    if (failed()) {
        return false;
    }
    const Frame& frame = current();
    if (frame.typed) {
        if (frame.at >= frame.type_len) {
            return fail("container is already full");
        }
        if (current_types()[frame.at] != code) {
            return fail("value of another type");
        }
        return true;
    }
    return check_signature_room(1);
}

void Writer::end_scalar(char code) {
    if (current().typed) {
        advance(1);
    } else {
        signature_.push_back(code);
        ++current().count;
    }
}

void Writer::advance(std::size_t step) {
    Frame& frame = current();
    frame.at = static_cast<std::uint16_t>(frame.at + step);
    if (frame.kind == Kind::array && frame.at == frame.type_len) {
        frame.at = 0;
    }
}

bool Writer::check_append(std::size_t count) {
    if (failed()) {
        return false;
    }
    if (count > max_message_ - data_.size()) {
        return fail("message longer than the limit");
    }
    if (outer_array_frame_ != 0) {
        const std::size_t used = data_.size() - frames_.at(outer_array_frame_).start_pos;
        if (count > max_array_ - used) {
            return fail("array longer than the limit");
        }
    }
    return true;
}

bool Writer::align(std::size_t boundary) {
    const std::size_t pad = wire::padding(data_.size(), boundary);
    if (pad == 0) {
        return !failed();
    }
    return append_zeros(pad);
}

bool Writer::append_zeros(std::size_t count) {
    if (!check_append(count)) {
        return false;
    }
    data_.resize(data_.size() + count, std::byte{0});
    return true;
}

bool Writer::append_raw(std::span<const std::byte> raw) {
    if (!check_append(raw.size())) {
        return false;
    }
    if (raw.empty()) {
        return true;
    }
    const std::size_t old_size = data_.size();
    data_.resize(old_size + raw.size());
    std::memcpy(data_.data() + old_size, raw.data(), raw.size());
    return true;
}

bool Writer::append_chars(std::string_view text) {
    return append_raw(std::as_bytes(std::span<const char>{text.data(), text.size()}));
}

std::expected<void, Error> Writer::write_text(char code, std::string_view text) {
    if (text.size() > max_message_ || !align(4)) {
        if (!failed()) {
            fail("message longer than the limit");
        }
        return std::unexpected(error_);
    }
    if (!check_append(4 + text.size() + 1)) {
        return std::unexpected(error_);
    }
    std::array<std::byte, 4> len{};
    wire::store_le<std::uint32_t>(len.data(), static_cast<std::uint32_t>(text.size()));
    if (!append_raw(len) || !append_chars(text) || !append_zeros(1)) {
        return std::unexpected(error_);
    }
    end_scalar(code);
    return {};
}

}  // namespace nordend::platform::dbus
