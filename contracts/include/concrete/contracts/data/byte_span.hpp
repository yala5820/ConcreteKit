#pragma once

#include <cstddef>
#include <type_traits>

namespace concrete::data {

// Short-lived, same-process CPU view. The caller supplies a valid contiguous
// range and keeps its owner alive. Across async boundaries transfer a lease.
template <class Byte>
class BasicByteSpan {
    static_assert(std::is_same_v<Byte, std::byte> || std::is_same_v<Byte, const std::byte>);
public:
    constexpr BasicByteSpan() = default;
    constexpr BasicByteSpan(Byte* data, std::size_t size) noexcept : data_(data), size_(data ? size : 0) {}

    template <class Other, std::enable_if_t<std::is_convertible_v<Other*, Byte*>, int> = 0>
    constexpr BasicByteSpan(BasicByteSpan<Other> other) noexcept : data_(other.data()), size_(other.size()) {}

    constexpr Byte* data() const noexcept { return data_; }
    constexpr std::size_t size() const noexcept { return size_; }
    constexpr bool empty() const noexcept { return size_ == 0; }
    constexpr BasicByteSpan subspan(std::size_t offset, std::size_t count) const noexcept {
        if (offset > size_) offset = size_;
        const auto remaining = size_ - offset;
        return {data_ ? data_ + offset : nullptr, count < remaining ? count : remaining};
    }

private:
    Byte* data_ = nullptr;
    std::size_t size_ = 0;
};

using ConstByteSpan = BasicByteSpan<const std::byte>;
using ByteSpan = BasicByteSpan<std::byte>;

}  // namespace concrete::data
