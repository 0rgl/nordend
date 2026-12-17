#include "nordend/platform/dbus/properties.hpp"

namespace nordend::platform::dbus {

std::expected<bool, Error> VariantReader::read_bool(bool& out) {
    if (consumed_ || type_ != "b") {
        return false;
    }
    consumed_ = true;
    const std::expected<bool, Error> value = reader_->boolean();
    if (!value) {
        return std::unexpected(value.error());
    }
    out = *value;
    return true;
}

std::expected<bool, Error> VariantReader::read_uint32(std::uint32_t& out) {
    if (consumed_ || type_ != "u") {
        return false;
    }
    consumed_ = true;
    const std::expected<std::uint32_t, Error> value = reader_->uint32();
    if (!value) {
        return std::unexpected(value.error());
    }
    out = *value;
    return true;
}

std::expected<bool, Error> VariantReader::read_uint64(std::uint64_t& out) {
    if (consumed_ || type_ != "t") {
        return false;
    }
    consumed_ = true;
    const std::expected<std::uint64_t, Error> value = reader_->uint64();
    if (!value) {
        return std::unexpected(value.error());
    }
    out = *value;
    return true;
}

std::expected<bool, Error> VariantReader::read_int32(std::int32_t& out) {
    if (consumed_ || type_ != "i") {
        return false;
    }
    consumed_ = true;
    const std::expected<std::int32_t, Error> value = reader_->int32();
    if (!value) {
        return std::unexpected(value.error());
    }
    out = *value;
    return true;
}

std::expected<bool, Error> VariantReader::read_int64(std::int64_t& out) {
    if (consumed_ || type_ != "x") {
        return false;
    }
    consumed_ = true;
    const std::expected<std::int64_t, Error> value = reader_->int64();
    if (!value) {
        return std::unexpected(value.error());
    }
    out = *value;
    return true;
}

std::expected<bool, Error> VariantReader::read_float64(double& out) {
    if (consumed_ || type_ != "d") {
        return false;
    }
    consumed_ = true;
    const std::expected<double, Error> value = reader_->float64();
    if (!value) {
        return std::unexpected(value.error());
    }
    out = *value;
    return true;
}

std::expected<bool, Error> VariantReader::read_string(std::string& out) {
    if (consumed_ || type_ != "s") {
        return false;
    }
    consumed_ = true;
    const std::expected<std::string_view, Error> value = reader_->string();
    if (!value) {
        return std::unexpected(value.error());
    }
    out.assign(*value);
    return true;
}

std::expected<bool, Error> VariantReader::read_object_path(std::string& out) {
    if (consumed_ || type_ != "o") {
        return false;
    }
    consumed_ = true;
    const std::expected<std::string_view, Error> value = reader_->object_path();
    if (!value) {
        return std::unexpected(value.error());
    }
    out.assign(*value);
    return true;
}

std::expected<bool, Error> VariantReader::read_bytes(std::span<const std::byte>& out) {
    if (consumed_ || type_ != "ay") {
        return false;
    }
    consumed_ = true;
    const std::expected<std::span<const std::byte>, Error> value = reader_->bytes();
    if (!value) {
        return std::unexpected(value.error());
    }
    out = *value;
    return true;
}

}  // namespace nordend::platform::dbus
