#pragma once

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <memory>
#include <string_view>
#include <vector>

namespace nordend::core {

// Zeroes memory before freeing it.
template <class T>
struct WipingAllocator {
    using value_type = T;  // NOLINT(readability-identifier-naming): the standard's name

    WipingAllocator() = default;

    template <class U>
    WipingAllocator(const WipingAllocator<U>& /*other*/) noexcept {}  // NOLINT(*-explicit-*)

    [[nodiscard]] T* allocate(std::size_t count) { return std::allocator<T>{}.allocate(count); }

    void deallocate(T* memory, std::size_t count) noexcept {
        ::explicit_bzero(memory, count * sizeof(T));
        std::allocator<T>{}.deallocate(memory, count);
    }

    template <class U>
    bool operator==(const WipingAllocator<U>& /*other*/) const noexcept {
        return true;
    }
};

template <class T>
using WipedVector = std::vector<T, WipingAllocator<T>>;

// A passphrase being typed, in one buffer that never moves; what is erased is zeroed.
class Secret {
public:
    static constexpr std::size_t kMaxBytes = 512;  // cryptsetup's limit for a typed passphrase

    Secret() { bytes_.reserve(kMaxBytes); }

    ~Secret() = default;
    Secret(const Secret&) = delete;
    Secret& operator=(const Secret&) = delete;
    Secret(Secret&&) = delete;
    Secret& operator=(Secret&&) = delete;

    // False, with nothing added, when it does not fit.
    bool append(std::string_view text) {
        if (text.size() > kMaxBytes - bytes_.size()) {
            return false;
        }
        bytes_.insert(bytes_.end(), text.begin(), text.end());
        return true;
    }

    void erase_last_character() {
        std::size_t kept = bytes_.size();
        while (kept > 0 && continues(bytes_.at(kept - 1))) {
            --kept;
        }
        shrink(kept > 0 ? kept - 1 : 0);
    }

    void clear() { shrink(0); }

    [[nodiscard]] bool empty() const noexcept { return bytes_.empty(); }

    [[nodiscard]] std::size_t characters() const {
        return static_cast<std::size_t>(
            std::ranges::count_if(bytes_, [](char byte) { return !continues(byte); }));
    }

    [[nodiscard]] std::string_view view() const noexcept { return {bytes_.data(), bytes_.size()}; }

private:
    // The second and later bytes of a UTF-8 character.
    static bool continues(char byte) { return (static_cast<unsigned char>(byte) & 0xC0U) == 0x80U; }

    void shrink(std::size_t size) {
        ::explicit_bzero(bytes_.data() + size, bytes_.size() - size);
        bytes_.resize(size);
    }

    WipedVector<char> bytes_;
};

}  // namespace nordend::core
