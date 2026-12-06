#pragma once

#include "chronostore/detail/bitstream.hpp"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <span>
#include <vector>

namespace chronostore::detail {

struct GorillaEncodedBlock {
    uint32_t count = 0;
    int64_t min_ts = 0;
    int64_t max_ts = 0;
    std::vector<uint8_t> bytes;
};

/// Lossless time-series block codec combining Gorilla Delta-of-Delta timestamps
/// (with 64-bit fallback) and Gorilla IEEE-754 64-bit float XOR compression.
class GorillaCodec {
public:
    static GorillaEncodedBlock Encode(std::span<const int64_t> timestamps,
                                      std::span<const double> values) {
        GorillaEncodedBlock out;
        if (timestamps.empty() || timestamps.size() != values.size()) {
            return out;
        }

        const uint32_t n = static_cast<uint32_t>(timestamps.size());
        out.count = n;
        out.min_ts = timestamps.front();
        out.max_ts = timestamps.back();

        BitWriter writer(n * 3u);

        // Point 0: raw 64-bit timestamp + raw 64-bit double
        writer.WriteBits(static_cast<uint64_t>(timestamps[0]), 64);
        const uint64_t v0_bits = std::bit_cast<uint64_t>(values[0]);
        writer.WriteBits(v0_bits, 64);

        if (n == 1) {
            out.bytes = writer.TakeData();
            return out;
        }

        // Point 1: ZigZag varint for initial delta + XOR for value
        int64_t prev_ts = timestamps[0];
        int64_t prev_delta = SignedDiff(timestamps[1], prev_ts);
        writer.WriteVarUint64(ZigZagEncode(prev_delta));
        prev_ts = timestamps[1];

        uint64_t prev_val_bits = v0_bits;
        uint8_t prev_leading = 0xFF;
        uint8_t prev_trailing = 0;
        EncodeValue(writer, std::bit_cast<uint64_t>(values[1]), prev_val_bits, prev_leading, prev_trailing);

        // Points 2..N-1: Delta-of-Delta timestamps + XOR values
        for (uint32_t i = 2; i < n; ++i) {
            const int64_t cur_ts = timestamps[i];
            const int64_t delta = SignedDiff(cur_ts, prev_ts);
            const int64_t dod = SignedDiff(delta, prev_delta);

            EncodeDoD(writer, dod);

            prev_ts = cur_ts;
            prev_delta = delta;

            EncodeValue(writer, std::bit_cast<uint64_t>(values[i]), prev_val_bits, prev_leading, prev_trailing);
        }

        out.bytes = writer.TakeData();
        return out;
    }

    [[nodiscard]] static bool Decode(const uint8_t* data,
                                     size_t byte_size,
                                     uint32_t count,
                                     std::vector<int64_t>& out_timestamps,
                                     std::vector<double>& out_values) {
        out_timestamps.clear();
        out_values.clear();
        if (count == 0) {
            return true;
        }
        if (data == nullptr || byte_size == 0) {
            return false;
        }

        out_timestamps.reserve(count);
        out_values.reserve(count);

        BitReader reader(data, byte_size);

        // Point 0
        uint64_t t0_raw = 0;
        uint64_t v0_raw = 0;
        if (!reader.ReadBits(64, t0_raw) || !reader.ReadBits(64, v0_raw)) {
            return false;
        }
        int64_t prev_ts = static_cast<int64_t>(t0_raw);
        uint64_t prev_val_bits = v0_raw;
        out_timestamps.push_back(prev_ts);
        out_values.push_back(std::bit_cast<double>(v0_raw));

        if (count == 1) {
            return true;
        }

        // Point 1
        uint64_t zz_delta = 0;
        if (!reader.ReadVarUint64(zz_delta)) {
            return false;
        }
        int64_t prev_delta = ZigZagDecode(zz_delta);
        prev_ts = SignedAdd(prev_ts, prev_delta);

        uint8_t prev_leading = 0xFF;
        uint8_t prev_trailing = 0;
        if (!DecodeValue(reader, prev_val_bits, prev_leading, prev_trailing)) {
            return false;
        }
        out_timestamps.push_back(prev_ts);
        out_values.push_back(std::bit_cast<double>(prev_val_bits));

        // Points 2..N-1
        for (uint32_t i = 2; i < count; ++i) {
            int64_t dod = 0;
            if (!DecodeDoD(reader, dod)) {
                return false;
            }
            const int64_t delta = SignedAdd(prev_delta, dod);
            prev_ts = SignedAdd(prev_ts, delta);
            prev_delta = delta;

            if (!DecodeValue(reader, prev_val_bits, prev_leading, prev_trailing)) {
                return false;
            }
            out_timestamps.push_back(prev_ts);
            out_values.push_back(std::bit_cast<double>(prev_val_bits));
        }

        return true;
    }

private:
    static constexpr int64_t SignedDiff(int64_t a, int64_t b) noexcept {
        return static_cast<int64_t>(static_cast<uint64_t>(a) - static_cast<uint64_t>(b));
    }

    static constexpr int64_t SignedAdd(int64_t a, int64_t b) noexcept {
        return static_cast<int64_t>(static_cast<uint64_t>(a) + static_cast<uint64_t>(b));
    }

    static constexpr uint64_t ZigZagEncode(int64_t v) noexcept {
        const uint64_t uv = static_cast<uint64_t>(v);
        return (uv << 1) ^ static_cast<uint64_t>(v < 0 ? ~0ULL : 0ULL);
    }

    static constexpr int64_t ZigZagDecode(uint64_t z) noexcept {
        return static_cast<int64_t>((z >> 1) ^ (~(z & 1ULL) + 1ULL));
    }

    static void EncodeDoD(BitWriter& w, int64_t dod) {
        if (dod == 0) {
            w.WriteBit(false); // '0'
        } else if (dod >= -63 && dod <= 64) {
            w.WriteBits(0b10ULL, 2);
            w.WriteBits(static_cast<uint64_t>(dod + 63), 7);
        } else if (dod >= -255 && dod <= 256) {
            w.WriteBits(0b110ULL, 3);
            w.WriteBits(static_cast<uint64_t>(dod + 255), 9);
        } else if (dod >= -2047 && dod <= 2048) {
            w.WriteBits(0b1110ULL, 4);
            w.WriteBits(static_cast<uint64_t>(dod + 2047), 12);
        } else if (dod >= -2147483647LL && dod <= 2147483648LL) {
            w.WriteBits(0b11110ULL, 5);
            w.WriteBits(static_cast<uint64_t>(dod + 2147483647LL), 32);
        } else {
            w.WriteBits(0b11111ULL, 5);
            w.WriteBits(static_cast<uint64_t>(dod), 64);
        }
    }

    [[nodiscard]] static bool DecodeDoD(BitReader& r, int64_t& dod) noexcept {
        bool bit = false;
        if (!r.ReadBit(bit)) return false;
        if (!bit) {
            dod = 0;
            return true;
        }
        if (!r.ReadBit(bit)) return false;
        if (!bit) {
            uint64_t v = 0;
            if (!r.ReadBits(7, v)) return false;
            dod = static_cast<int64_t>(v) - 63;
            return true;
        }
        if (!r.ReadBit(bit)) return false;
        if (!bit) {
            uint64_t v = 0;
            if (!r.ReadBits(9, v)) return false;
            dod = static_cast<int64_t>(v) - 255;
            return true;
        }
        if (!r.ReadBit(bit)) return false;
        if (!bit) {
            uint64_t v = 0;
            if (!r.ReadBits(12, v)) return false;
            dod = static_cast<int64_t>(v) - 2047;
            return true;
        }
        if (!r.ReadBit(bit)) return false;
        if (!bit) {
            uint64_t v = 0;
            if (!r.ReadBits(32, v)) return false;
            dod = static_cast<int64_t>(v) - 2147483647LL;
            return true;
        }
        uint64_t v = 0;
        if (!r.ReadBits(64, v)) return false;
        dod = static_cast<int64_t>(v);
        return true;
    }

    static void EncodeValue(BitWriter& w,
                            uint64_t cur_bits,
                            uint64_t& prev_bits,
                            uint8_t& prev_leading,
                            uint8_t& prev_trailing) {
        const uint64_t xor_val = cur_bits ^ prev_bits;
        prev_bits = cur_bits;

        if (xor_val == 0) {
            w.WriteBit(false); // '0'
            return;
        }

        uint8_t leading = static_cast<uint8_t>(std::countl_zero(xor_val));
        const uint8_t trailing = static_cast<uint8_t>(std::countr_zero(xor_val));

        if (prev_leading != 0xFF && leading >= prev_leading && trailing >= prev_trailing) {
            w.WriteBits(0b10ULL, 2);
            const uint8_t meaningful = static_cast<uint8_t>(64u - prev_leading - prev_trailing);
            w.WriteBits(xor_val >> prev_trailing, meaningful);
            return;
        }

        leading = std::min<uint8_t>(leading, 31u);
        const uint8_t meaningful = static_cast<uint8_t>(64u - leading - trailing);

        w.WriteBits(0b11ULL, 2);
        w.WriteBits(leading, 5);
        w.WriteBits(static_cast<uint64_t>(meaningful - 1u), 6);
        w.WriteBits(xor_val >> trailing, meaningful);

        prev_leading = leading;
        prev_trailing = trailing;
    }

    [[nodiscard]] static bool DecodeValue(BitReader& r,
                                          uint64_t& prev_bits,
                                          uint8_t& prev_leading,
                                          uint8_t& prev_trailing) noexcept {
        bool bit = false;
        if (!r.ReadBit(bit)) return false;
        if (!bit) {
            return true; // xor == 0, prev_bits unchanged
        }

        if (!r.ReadBit(bit)) return false;
        if (!bit) {
            // Control '10': reuse previous window
            if (prev_leading == 0xFF || static_cast<uint32_t>(prev_leading) + prev_trailing >= 64u) {
                return false;
            }
            const uint8_t meaningful = static_cast<uint8_t>(64u - prev_leading - prev_trailing);
            uint64_t bits = 0;
            if (!r.ReadBits(meaningful, bits)) return false;
            prev_bits ^= (bits << prev_trailing);
            return true;
        }

        // Control '11': new leading + meaningful window
        uint64_t lead = 0;
        uint64_t len_minus_1 = 0;
        if (!r.ReadBits(5, lead) || !r.ReadBits(6, len_minus_1)) return false;

        const uint8_t leading = static_cast<uint8_t>(lead);
        const uint8_t meaningful = static_cast<uint8_t>(len_minus_1 + 1u);
        if (static_cast<uint32_t>(leading) + meaningful > 64u) {
            return false;
        }
        const uint8_t trailing = static_cast<uint8_t>(64u - leading - meaningful);

        uint64_t bits = 0;
        if (!r.ReadBits(meaningful, bits)) return false;

        prev_leading = leading;
        prev_trailing = trailing;
        prev_bits ^= (bits << trailing);
        return true;
    }
};

} // namespace chronostore::detail
