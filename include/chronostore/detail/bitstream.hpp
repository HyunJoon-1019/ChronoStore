#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace chronostore::detail {

/// MSB-first bit-level writer backed by a contiguous byte buffer.
class BitWriter {
public:
    BitWriter() = default;

    explicit BitWriter(size_t reserve_bytes) {
        buffer_.reserve(reserve_bytes);
    }

    void WriteBit(bool bit) {
        if (bit_pos_ == 0) {
            buffer_.push_back(0);
        }
        if (bit) {
            buffer_.back() |= static_cast<uint8_t>(1u << (7u - bit_pos_));
        }
        bit_pos_ = (bit_pos_ + 1u) & 7u;
        ++total_bits_;
    }

    /// Writes the lowest `num_bits` (1..64) of `value`, MSB first.
    void WriteBits(uint64_t value, uint8_t num_bits) {
        if (num_bits == 0) {
            return;
        }
        uint8_t remaining = num_bits;
        while (remaining > 0) {
            if (bit_pos_ == 0) {
                buffer_.push_back(0);
            }
            const uint8_t space = static_cast<uint8_t>(8u - bit_pos_);
            const uint8_t take = (remaining < space) ? remaining : space;
            const uint8_t shift = static_cast<uint8_t>(remaining - take);
            const uint64_t mask = (take == 8u) ? 0xFFULL : ((1ULL << take) - 1ULL);
            const uint8_t chunk = static_cast<uint8_t>((value >> shift) & mask);

            buffer_.back() |= static_cast<uint8_t>(chunk << (space - take));
            bit_pos_ = (bit_pos_ + take) & 7u;
            total_bits_ += take;
            remaining = static_cast<uint8_t>(remaining - take);
        }
    }

    /// Writes unsigned integer using LEB128 varint (byte-aligned convenience).
    void WriteVarUint64(uint64_t v) {
        while (v >= 0x80ULL) {
            WriteBits((v & 0x7FULL) | 0x80ULL, 8);
            v >>= 7;
        }
        WriteBits(v & 0x7FULL, 8);
    }

    [[nodiscard]] size_t TotalBits() const noexcept { return total_bits_; }
    [[nodiscard]] size_t ByteSize() const noexcept { return buffer_.size(); }
    [[nodiscard]] const std::vector<uint8_t>& Data() const noexcept { return buffer_; }
    [[nodiscard]] std::vector<uint8_t> TakeData() noexcept { return std::move(buffer_); }

    void Reset() noexcept {
        buffer_.clear();
        bit_pos_ = 0;
        total_bits_ = 0;
    }

private:
    std::vector<uint8_t> buffer_;
    uint8_t bit_pos_ = 0;
    size_t total_bits_ = 0;
};

/// Non-owning MSB-first bit-level reader over a memory buffer.
class BitReader {
public:
    BitReader(const uint8_t* data, size_t byte_size) noexcept
        : data_(data), total_bits_(byte_size * 8u), bit_offset_(0) {}

    BitReader(const uint8_t* data, size_t byte_size, size_t total_bits) noexcept
        : data_(data)
        , total_bits_(total_bits < byte_size * 8u ? total_bits : byte_size * 8u)
        , bit_offset_(0) {}

    [[nodiscard]] size_t BitsRemaining() const noexcept {
        return total_bits_ - bit_offset_;
    }

    [[nodiscard]] bool ReadBit(bool& out) noexcept {
        if (bit_offset_ >= total_bits_) {
            return false;
        }
        const size_t byte_idx = bit_offset_ >> 3u;
        const uint8_t bit_in_byte = static_cast<uint8_t>(7u - (bit_offset_ & 7u));
        out = ((data_[byte_idx] >> bit_in_byte) & 1u) != 0;
        ++bit_offset_;
        return true;
    }

    /// Reads `num_bits` (0..64) MSB-first into the lowest bits of `out`.
    [[nodiscard]] bool ReadBits(uint8_t num_bits, uint64_t& out) noexcept {
        if (num_bits == 0) {
            out = 0;
            return true;
        }
        if (num_bits > 64 || BitsRemaining() < num_bits) {
            return false;
        }

        uint64_t result = 0;
        uint8_t remaining = num_bits;
        while (remaining > 0) {
            const size_t byte_idx = bit_offset_ >> 3u;
            const uint8_t bit_in_byte = static_cast<uint8_t>(bit_offset_ & 7u);
            const uint8_t avail = static_cast<uint8_t>(8u - bit_in_byte);
            const uint8_t take = (remaining < avail) ? remaining : avail;
            const uint8_t shift = static_cast<uint8_t>(avail - take);
            const uint8_t mask = static_cast<uint8_t>((take == 8u) ? 0xFFu : ((1u << take) - 1u));
            const uint8_t chunk = static_cast<uint8_t>((data_[byte_idx] >> shift) & mask);

            result = (result << take) | chunk;
            bit_offset_ += take;
            remaining = static_cast<uint8_t>(remaining - take);
        }
        out = result;
        return true;
    }

    [[nodiscard]] bool ReadVarUint64(uint64_t& out) noexcept {
        uint64_t result = 0;
        uint8_t shift = 0;
        for (int i = 0; i < 10; ++i) {
            uint64_t byte = 0;
            if (!ReadBits(8, byte)) {
                return false;
            }
            if (i == 9 && (byte & 0xFEULL) != 0) {
                return false; // Overflow 64-bit varint
            }
            result |= (byte & 0x7FULL) << shift;
            if ((byte & 0x80ULL) == 0) {
                out = result;
                return true;
            }
            shift = static_cast<uint8_t>(shift + 7u);
        }
        return false;
    }

private:
    const uint8_t* data_;
    size_t total_bits_;
    size_t bit_offset_;
};

} // namespace chronostore::detail
