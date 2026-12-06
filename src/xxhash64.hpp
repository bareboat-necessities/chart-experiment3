#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace chart {

// Streaming XXH64. It reads eight bytes per step, several times faster than
// zlib's CRC-32 on the Raspberry Pi, which has no CRC-32 path in Debian's zlib.
class Xxh64 {
public:
    void add(const void* data, std::size_t size) {
        auto bytes = std::span(static_cast<const std::byte*>(data), size);
        total_ += bytes.size();
        if (buffered_ > 0) {
            const auto take = std::min(bytes.size(), buffer_.size() - buffered_);
            std::ranges::copy(bytes.first(take), buffer_.begin() + static_cast<std::ptrdiff_t>(buffered_));
            buffered_ += take;
            bytes = bytes.subspan(take);
            if (buffered_ < buffer_.size()) return;
            consume(buffer_.data());
            buffered_ = 0;
        }
        while (bytes.size() >= stripeSize) {
            consume(bytes.data());
            bytes = bytes.subspan(stripeSize);
        }
        std::ranges::copy(bytes, buffer_.begin());
        buffered_ = bytes.size();
    }

    [[nodiscard]] std::uint64_t value() const {
        std::uint64_t hash = total_ >= stripeSize
            ? std::rotl(lanes_[0], 1) + std::rotl(lanes_[1], 7) + std::rotl(lanes_[2], 12) + std::rotl(lanes_[3], 18)
            : prime5;
        if (total_ >= stripeSize) {
            for (const auto lane : lanes_) hash = (hash ^ round(0, lane)) * prime1 + prime4;
        }
        hash += total_;
        const auto* tail = buffer_.data();
        auto remaining = buffered_;
        for (; remaining >= 8; tail += 8, remaining -= 8) {
            hash = std::rotl(hash ^ round(0, load<std::uint64_t>(tail)), 27) * prime1 + prime4;
        }
        if (remaining >= 4) {
            hash = std::rotl(hash ^ load<std::uint32_t>(tail) * prime1, 23) * prime2 + prime3;
            tail += 4;
            remaining -= 4;
        }
        for (; remaining > 0; ++tail, --remaining) {
            hash = std::rotl(hash ^ std::to_integer<std::uint64_t>(*tail) * prime5, 11) * prime1;
        }
        hash ^= hash >> 33;
        hash *= prime2;
        hash ^= hash >> 29;
        hash *= prime3;
        return hash ^ (hash >> 32);
    }

private:
    static_assert(std::endian::native == std::endian::little);
    static constexpr std::uint64_t prime1 = 0x9E3779B185EBCA87ULL;
    static constexpr std::uint64_t prime2 = 0xC2B2AE3D27D4EB4FULL;
    static constexpr std::uint64_t prime3 = 0x165667B19E3779F9ULL;
    static constexpr std::uint64_t prime4 = 0x85EBCA77C2B2AE63ULL;
    static constexpr std::uint64_t prime5 = 0x27D4EB2F165667C5ULL;
    static constexpr std::size_t stripeSize = 32;

    template <class UInt>
    static UInt load(const std::byte* bytes) {
        UInt value;
        std::memcpy(&value, bytes, sizeof(value));
        return value;
    }

    static std::uint64_t round(std::uint64_t accumulator, std::uint64_t input) {
        return std::rotl(accumulator + input * prime2, 31) * prime1;
    }

    void consume(const std::byte* stripe) {
        for (std::size_t lane = 0; lane < lanes_.size(); ++lane) {
            lanes_[lane] = round(lanes_[lane], load<std::uint64_t>(stripe + lane * 8));
        }
    }

    std::array<std::uint64_t, 4> lanes_{prime1 + prime2, prime2, 0, 0 - prime1};
    std::array<std::byte, stripeSize> buffer_{};
    std::size_t buffered_{};
    std::uint64_t total_{};
};

} // namespace chart
