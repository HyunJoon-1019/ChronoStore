#include <gtest/gtest.h>
#include "chronostore/detail/crc32.hpp"

#include <cstring>
#include <string>
#include <vector>

using chronostore::detail::Crc32;

TEST(Crc32Test, StandardTestVector) {
    const char* msg = "123456789";
    EXPECT_EQ(Crc32::Compute(msg, std::strlen(msg)), 0xCBF43926u);
}

TEST(Crc32Test, EmptyInputIsZero) {
    EXPECT_EQ(Crc32::Compute(nullptr, 0), 0u);
}

TEST(Crc32Test, IncrementalUpdateMatchesSinglePass) {
    const std::string part1 = "ChronoStore-";
    const std::string part2 = "TimeSeriesEngine-2026";
    const std::string combined = part1 + part2;

    uint32_t inc = Crc32::Compute(part1.data(), part1.size());
    inc = Crc32::Update(inc, part2.data(), part2.size());

    EXPECT_EQ(inc, Crc32::Compute(combined.data(), combined.size()));
}

TEST(Crc32Test, SingleBitFlipChangesChecksum) {
    std::vector<uint8_t> buf = {0x10, 0x20, 0x30, 0x40, 0x50, 0x60};
    const uint32_t orig = Crc32::Compute(buf.data(), buf.size());
    buf[3] ^= 0x01u;
    const uint32_t flipped = Crc32::Compute(buf.data(), buf.size());
    EXPECT_NE(orig, flipped);
}
