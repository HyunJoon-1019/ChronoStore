#include <gtest/gtest.h>
#include "chronostore/detail/bitstream.hpp"

#include <cstdint>
#include <vector>

using chronostore::detail::BitReader;
using chronostore::detail::BitWriter;

TEST(BitStreamTest, SingleBitsRoundTrip) {
    BitWriter writer;
    const std::vector<bool> pattern = {
        true, false, true, true, false, false, false, true,
        false, true, false, true, true, false, true
    };
    for (bool b : pattern) {
        writer.WriteBit(b);
    }
    EXPECT_EQ(writer.TotalBits(), pattern.size());
    EXPECT_EQ(writer.ByteSize(), 2u);

    BitReader reader(writer.Data().data(), writer.ByteSize(), writer.TotalBits());
    for (size_t i = 0; i < pattern.size(); ++i) {
        bool bit = false;
        ASSERT_TRUE(reader.ReadBit(bit));
        EXPECT_EQ(bit, pattern[i]) << "Mismatch at bit " << i;
    }
    bool extra = false;
    EXPECT_FALSE(reader.ReadBit(extra));
}

TEST(BitStreamTest, ArbitraryWidthBitsIncluding64) {
    struct Item { uint64_t val; uint8_t bits; };
    const std::vector<Item> items = {
        {0x1ULL, 1},
        {0x5ULL, 3},
        {0x7FULL, 7},
        {0x123ULL, 9},
        {0xABCDEULL, 20},
        {0xFFFFFFFFULL, 32},
        {0xDEADBEEFCAFEBABEULL, 64},
        {0x3ULL, 2},
        {0x123456789ABCDULL, 49},
    };

    BitWriter writer;
    for (const auto& item : items) {
        writer.WriteBits(item.val, item.bits);
    }

    BitReader reader(writer.Data().data(), writer.ByteSize(), writer.TotalBits());
    for (size_t i = 0; i < items.size(); ++i) {
        uint64_t out = 0;
        ASSERT_TRUE(reader.ReadBits(items[i].bits, out)) << "Failed at item " << i;
        EXPECT_EQ(out, items[i].val) << "Mismatch at item " << i;
    }
    EXPECT_EQ(reader.BitsRemaining(), 0u);
}

TEST(BitStreamTest, VarUint64RoundTrip) {
    const std::vector<uint64_t> values = {
        0ULL, 1ULL, 127ULL, 128ULL, 16383ULL, 16384ULL,
        1000000000ULL, (1ULL << 53), ~0ULL
    };
    BitWriter writer;
    for (uint64_t v : values) {
        writer.WriteVarUint64(v);
    }

    BitReader reader(writer.Data().data(), writer.ByteSize(), writer.TotalBits());
    for (uint64_t expected : values) {
        uint64_t actual = 0;
        ASSERT_TRUE(reader.ReadVarUint64(actual));
        EXPECT_EQ(actual, expected);
    }
}

TEST(BitStreamTest, TruncatedReadFailsGracefully) {
    BitWriter writer;
    writer.WriteBits(0xABCDULL, 16);

    BitReader reader(writer.Data().data(), 1); // Only 8 bits available
    uint64_t out = 0;
    EXPECT_FALSE(reader.ReadBits(16, out));
}
