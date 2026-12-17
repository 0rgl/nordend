#include "nordend/platform/dbus/reader.hpp"

#include <algorithm>

#include "nordend/platform/dbus/names.hpp"
#include "nordend/platform/dbus/signature.hpp"
#include "wire.hpp"

namespace nordend::platform::dbus {

Reader::Reader(std::span<const std::byte> data, std::string_view signature, std::endian order,
               std::size_t fds, const Limits& limits)
    : data_{data}, order_{order}, fds_{fds}, max_array_{wire::max_array_bytes(limits)} {
    frames_[0] = {.types = signature, .end = data.size(), .at = 0, .step = 0, .kind = Kind::top};
    if (data.size() > wire::max_message_bytes(limits)) {
        fail("message longer than the limit");
        return;
    }
    if (fds > limits.max_fds) {
        fail("too many file descriptors");
        return;
    }
    if (const std::expected<void, Error> valid = validate_signature(signature); !valid) {
        fail(valid.error().reason);
    }
}

template <class T>
std::expected<T, Error> Reader::fixed(char code) {
    if (!expect(code) || !align(sizeof(T))) {
        return std::unexpected(error_);
    }
    const std::span<const std::byte> raw = take(sizeof(T));
    if (failed()) {
        return std::unexpected(error_);
    }
    advance(1);
    return wire::load<T>(raw.data(), order_);
}

char Reader::peek() const {
    if (at_end()) {
        return '\0';
    }
    const Frame& frame = current();
    return frame.types[frame.at];
}

std::string_view Reader::next_type() const {
    if (at_end()) {
        return {};
    }
    const Frame& frame = current();
    const std::string_view rest = frame.types.substr(frame.at);
    return rest.substr(0, single_type_length(rest));
}

bool Reader::at_end() const {
    if (failed()) {
        return true;
    }
    const Frame& frame = current();
    if (frame.kind == Kind::array) {
        return frame.at == 0 && offset_ == frame.end;
    }
    return frame.at == frame.types.size();
}

std::expected<std::uint8_t, Error> Reader::byte() { return fixed<std::uint8_t>('y'); }

std::expected<bool, Error> Reader::boolean() {
    const std::expected<std::uint32_t, Error> value = fixed<std::uint32_t>('b');
    if (!value) {
        return std::unexpected(value.error());
    }
    if (*value > 1) {
        return refuse("boolean is neither 0 nor 1");
    }
    return *value == 1;
}

std::expected<std::int16_t, Error> Reader::int16() { return fixed<std::int16_t>('n'); }

std::expected<std::uint16_t, Error> Reader::uint16() { return fixed<std::uint16_t>('q'); }

std::expected<std::int32_t, Error> Reader::int32() { return fixed<std::int32_t>('i'); }

std::expected<std::uint32_t, Error> Reader::uint32() { return fixed<std::uint32_t>('u'); }

std::expected<std::int64_t, Error> Reader::int64() { return fixed<std::int64_t>('x'); }

std::expected<std::uint64_t, Error> Reader::uint64() { return fixed<std::uint64_t>('t'); }

std::expected<double, Error> Reader::float64() {
    return fixed<std::uint64_t>('d').transform(
        [](std::uint64_t bits) { return std::bit_cast<double>(bits); });
}

std::expected<std::string_view, Error> Reader::string() { return text('s'); }

std::expected<std::string_view, Error> Reader::object_path() { return text('o'); }

std::expected<std::string_view, Error> Reader::signature() {
    if (!expect('g')) {
        return std::unexpected(error_);
    }
    const std::expected<std::string_view, Error> value = raw_signature();
    if (!value) {
        return value;
    }
    if (const std::expected<void, Error> valid = validate_signature(*value); !valid) {
        return refuse(valid.error().reason);
    }
    advance(1);
    return value;
}

std::expected<std::uint32_t, Error> Reader::unix_fd() {
    const std::expected<std::uint32_t, Error> index = fixed<std::uint32_t>('h');
    if (index && *index >= fds_) {
        return refuse("descriptor index past the message's descriptors");
    }
    return index;
}

std::expected<std::span<const std::byte>, Error> Reader::bytes() {
    if (!expect('a')) {
        return std::unexpected(error_);
    }
    const Frame& frame = current();
    if (frame.types.substr(std::size_t{frame.at} + 1, 1) != "y") {
        return refuse("not an array of bytes");
    }
    if (frame_count_ >= frames_.size()) {
        return refuse("values nested too deep");
    }
    if (!align(4)) {
        return std::unexpected(error_);
    }
    const std::span<const std::byte> head = take(4);
    if (failed()) {
        return std::unexpected(error_);
    }
    const auto length = wire::load<std::uint32_t>(head.data(), order_);
    if (length > max_array_) {
        return refuse("array longer than the limit");
    }
    const std::span<const std::byte> values = take(length);
    if (failed()) {
        return std::unexpected(error_);
    }
    advance(2);
    return values;
}

std::expected<void, Error> Reader::enter_array() {
    if (!expect('a') || !align(4)) {
        return std::unexpected(error_);
    }
    const std::span<const std::byte> head = take(4);
    if (failed()) {
        return std::unexpected(error_);
    }
    const auto length = wire::load<std::uint32_t>(head.data(), order_);
    if (length > max_array_) {
        return refuse("array longer than the limit");
    }
    const Frame& parent = current();
    const std::string_view rest = parent.types.substr(std::size_t{parent.at} + 1);
    const std::string_view element = rest.substr(0, single_type_length(rest));
    // The padding before the first element is not counted in the length, and is there when the
    // array is empty too.
    if (!align(alignment(element.front()))) {
        return std::unexpected(error_);
    }
    if (length > current().end - offset_) {
        return refuse("array past the end of its container");
    }
    const std::size_t size = fixed_size(element.front());
    if (element.size() == 1 && size != 0 && length % size != 0) {
        return refuse("array length is not a multiple of its element's size");
    }
    if (!open(Kind::array, element, offset_ + length, 1 + element.size())) {
        return std::unexpected(error_);
    }
    return {};
}

std::expected<void, Error> Reader::enter_struct() {
    if (!enter_struct_like('(', Kind::structure)) {
        return std::unexpected(error_);
    }
    return {};
}

std::expected<void, Error> Reader::enter_dict_entry() {
    if (!enter_struct_like('{', Kind::dict_entry)) {
        return std::unexpected(error_);
    }
    return {};
}

std::expected<std::string_view, Error> Reader::enter_variant() {
    if (!expect('v')) {
        return std::unexpected(error_);
    }
    const std::expected<std::string_view, Error> type = raw_signature();
    if (!type) {
        return type;
    }
    if (const std::expected<void, Error> valid = validate_single_type(*type); !valid) {
        return refuse(valid.error().reason);
    }
    if (!open(Kind::variant, *type, current().end, 1)) {
        return std::unexpected(error_);
    }
    return type;
}

std::expected<void, Error> Reader::leave() {
    if (failed()) {
        return std::unexpected(error_);
    }
    if (frame_count_ == 1) {
        return refuse("no container to leave");
    }
    if (!at_end()) {
        return refuse("container left before its end");
    }
    const std::size_t step = current().step;
    --frame_count_;
    advance(step);
    return {};
}

std::expected<void, Error> Reader::skip() {
    const auto passed = [](const auto& value) -> std::expected<void, Error> {
        if (!value) {
            return std::unexpected(value.error());
        }
        return {};
    };
    const std::size_t target_depth = frame_count_;
    bool first = true;
    while (first || frame_count_ > target_depth) {
        first = false;
        if (frame_count_ > target_depth && at_end()) {
            if (const std::expected<void, Error> left = leave(); !left) {
                return left;
            }
            continue;
        }
        std::expected<void, Error> step;
        switch (peek()) {
            case 'y':
                step = passed(byte());
                break;
            case 'b':
                step = passed(boolean());
                break;
            case 'n':
                step = passed(int16());
                break;
            case 'q':
                step = passed(uint16());
                break;
            case 'i':
                step = passed(int32());
                break;
            case 'u':
                step = passed(uint32());
                break;
            case 'x':
                step = passed(int64());
                break;
            case 't':
                step = passed(uint64());
                break;
            case 'd':
                step = passed(float64());
                break;
            case 's':
                step = passed(string());
                break;
            case 'o':
                step = passed(object_path());
                break;
            case 'g':
                step = passed(signature());
                break;
            case 'h':
                step = passed(unix_fd());
                break;
            case 'a': {
                step = enter_array();
                if (step) {
                    const Frame& frame = current();
                    const char element = frame.types.front();
                    // Values of these types need no per-element check: every bit pattern is valid.
                    if (frame.types.size() == 1 && fixed_size(element) != 0 && element != 'b' &&
                        element != 'h') {
                        offset_ = frame.end;
                    }
                }
                break;
            }
            case '(':
                step = enter_struct();
                break;
            case '{':
                step = enter_dict_entry();
                break;
            case 'v':
                step = passed(enter_variant());
                break;
            default:
                if (failed()) {
                    return std::unexpected(error_);
                }
                return refuse("no value left to read");
        }
        if (!step) {
            return step;
        }
    }
    return {};
}

std::expected<void, Error> Reader::finish() {
    if (failed()) {
        return std::unexpected(error_);
    }
    if (frame_count_ != 1) {
        return refuse("container not left");
    }
    if (!at_end()) {
        return refuse("values left unread");
    }
    if (offset_ != data_.size()) {
        return refuse("bytes after the last value");
    }
    return {};
}

bool Reader::fail(std::string_view reason) {
    if (!failed()) {
        error_ = Error{reason};
    }
    return false;
}

std::unexpected<Error> Reader::refuse(std::string_view reason) {
    fail(reason);
    return std::unexpected(error_);
}

bool Reader::expect(char code) {
    if (failed()) {
        return false;
    }
    if (at_end()) {
        return fail("no value left to read");
    }
    if (peek() != code) {
        return fail("value of another type");
    }
    return true;
}

bool Reader::align(std::size_t boundary) {
    const std::size_t pad = wire::padding(offset_, boundary);
    if (pad == 0) {
        return !failed();
    }
    const std::span<const std::byte> padding = take(pad);
    if (failed()) {
        return false;
    }
    if (std::ranges::any_of(padding, [](std::byte b) { return b != std::byte{0}; })) {
        return fail("padding is not zero");
    }
    return true;
}

std::span<const std::byte> Reader::take(std::size_t count) {
    if (failed()) {
        return {};
    }
    if (current().end - offset_ < count) {
        fail("value past the end of its container");
        return {};
    }
    const std::span<const std::byte> taken = data_.subspan(offset_, count);
    offset_ += count;
    return taken;
}

void Reader::advance(std::size_t step) {
    Frame& frame = current();
    frame.at = static_cast<std::uint16_t>(frame.at + step);
    if (frame.kind == Kind::array && frame.at == frame.types.size()) {
        frame.at = 0;
    }
}

bool Reader::open(Kind kind, std::string_view types, std::size_t end, std::size_t step) {
    if (frame_count_ >= frames_.size()) {
        return fail("values nested too deep");
    }
    frames_.at(frame_count_) = {.types = types,
                                .end = end,
                                .at = 0,
                                .step = static_cast<std::uint16_t>(step),
                                .kind = kind};
    ++frame_count_;
    return true;
}

bool Reader::enter_struct_like(char code, Kind kind) {
    if (!expect(code) || !align(8)) {
        return false;
    }
    const Frame& parent = current();
    const std::string_view rest = parent.types.substr(parent.at);
    const std::size_t length = (parent.kind == Kind::array && parent.at == 0)
                                   ? parent.types.size()
                                   : single_type_length(rest);
    return open(kind, rest.substr(1, length - 2), parent.end, length);
}

std::expected<std::string_view, Error> Reader::text(char code) {
    if (!expect(code) || !align(4)) {
        return std::unexpected(error_);
    }
    const std::span<const std::byte> head = take(4);
    if (failed()) {
        return std::unexpected(error_);
    }
    const auto length = wire::load<std::uint32_t>(head.data(), order_);
    if (length >= current().end - offset_) {
        return refuse("string past the end of its container");
    }
    const std::span<const std::byte> chars = take(std::size_t{length} + 1);
    if (chars.back() != std::byte{0}) {
        return refuse("string without its ending NUL");
    }
    const std::string_view value{reinterpret_cast<const char*>(chars.data()), length};  // NOLINT
    if (!wire::is_valid_string(value)) {
        return refuse("string is not UTF-8 or holds a NUL");
    }
    if (code == 'o' && !is_object_path(value)) {
        return refuse("not an object path");
    }
    advance(1);
    return value;
}

std::expected<std::string_view, Error> Reader::raw_signature() {
    const std::span<const std::byte> head = take(1);
    if (failed()) {
        return std::unexpected(error_);
    }
    const auto length = std::to_integer<std::size_t>(head.front());
    if (length >= current().end - offset_) {
        return refuse("signature past the end of its container");
    }
    const std::span<const std::byte> chars = take(length + 1);
    if (chars.back() != std::byte{0}) {
        return refuse("signature without its ending NUL");
    }
    return std::string_view{reinterpret_cast<const char*>(chars.data()), length};  // NOLINT
}

}  // namespace nordend::platform::dbus
