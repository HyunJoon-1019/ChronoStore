#include <gtest/gtest.h>
#include "chronostore/detail/gorilla_codec.hpp"

#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>
#include <random>
#include <vector>

using chronostore::detail::GorillaCodec;

namespace {

void VerifyRoundTrip(const std::vector<int64_t>& ts,
                     const std::vector<double>& vals) {
    const auto encoded = GorillaCodec::Encode(ts, vals);
    ASSERT_EQ(encoded.count, ts.size());
    if (!ts.empty()) {
        EXPECT_EQ(encoded.min_ts, ts.front());
        EXPECT_EQ(encoded.max_ts, ts.back());
    }

    std::vector<int64_t> dec_ts;
    std::vector<double> dec_vals;
    ASSERT_TRUE(GorillaCodec::Decode(encoded.bytes.data(), encoded.bytes.size(),
                                     encoded.count, dec_ts, dec_vals));
    ASSERT_EQ(dec_ts.size(), ts.size());
    ASSERT_EQ(dec_vals.size(), vals.size());

    for (size_t i = 0; i < ts.size(); ++i) {
        EXPECT_EQ(dec_ts[i], ts[i]) << "Timestamp mismatch at " << i;
        EXPECT_EQ(std::bit_cast<uint64_t>(dec_vals[i]),
                  std::bit_cast<uint64_t>(vals[i]))
            << "Bit-exact value mismatch at " << i;
    }
}

} // namespace

TEST(GorillaCodecTest, SinglePointRoundTrip) {
    VerifyRoundTrip({1733460000000000000LL}, {42.125});
}

TEST(GorillaCodecTest, TwoPointsRoundTrip) {
    VerifyRoundTrip({1000, 2000}, {10.5, 10.75});
}

TEST(GorillaCodecTest, ConstantSeriesHighCompressionRatio) {
    constexpr size_t N = 10000;
    std::vector<int64_t> ts(N);
    std::vector<double> vals(N, 98.6);
    for (size_t i = 0; i < N; ++i) {
        ts[i] = 1700000000000LL + static_cast<int64_t>(i) * 1000LL;
    }

    VerifyRoundTrip(ts, vals);

    const auto encoded = GorillaCodec::Encode(ts, vals);
    const size_t raw_bytes = N * (sizeof(int64_t) + sizeof(double));
    const double ratio = static_cast<double>(raw_bytes) / static_cast<double>(encoded.bytes.size());
    // Constant interval + constant value = 2 bits per point -> ~64x compression
    EXPECT_GT(ratio, 40.0) << "Compressed bytes: " << encoded.bytes.size();
}

TEST(GorillaCodecTest, RealisticJitteredSensorMetricsCompression) {
    constexpr size_t N = 5000;
    std::vector<int64_t> ts(N);
    std::vector<double> vals(N);

    std::mt19937_64 rng(20261206);
    std::uniform_int_distribution<int64_t> ts_jitter(-25, 25);
    std::normal_distribution<double> val_noise(0.0, 0.25);

    int64_t cur = 1700000000000LL;
    double v = 55.0;
    for (size_t i = 0; i < N; ++i) {
        ts[i] = cur;
        cur += 1000 + ts_jitter(rng);
        v = std::clamp(v + val_noise(rng), 0.0, 100.0);
        vals[i] = std::round(v * 100.0) / 100.0;
    }

    VerifyRoundTrip(ts, vals);

    const auto encoded = GorillaCodec::Encode(ts, vals);
    const size_t raw_bytes = N * 16;
    const double ratio = static_cast<double>(raw_bytes) / static_cast<double>(encoded.bytes.size());
    EXPECT_GT(ratio, 2.0) << "Compressed bytes: " << encoded.bytes.size();
}

TEST(GorillaCodecTest, ExtremeTimestampsAndSpecialDoublesBitExact) {
    const std::vector<int64_t> ts = {
        -5000000000000LL,
        -4999999999000LL,
        0LL,
        100LL,
        5000LL,
        1000000000000LL,
        9000000000000000000LL
    };
    const std::vector<double> vals = {
        0.0,
        -0.0,
        std::numeric_limits<double>::min(),
        std::numeric_limits<double>::denorm_min(),
        std::numeric_limits<double>::max(),
        std::numeric_limits<double>::infinity(),
        -std::numeric_limits<double>::infinity()
    };
    VerifyRoundTrip(ts, vals);
}

TEST(GorillaCodecTest, NaNBitExactPreservation) {
    const std::vector<int64_t> ts = {10, 20, 30, 40};
    const std::vector<double> vals = {
        1.0,
        std::numeric_limits<double>::quiet_NaN(),
        2.5,
        std::numeric_limits<double>::quiet_NaN()
    };
    VerifyRoundTrip(ts, vals);
}

TEST(GorillaCodecTest, TruncatedBufferFailsCleanly) {
    std::vector<int64_t> ts = {100, 200, 300, 400, 500};
    std::vector<double> vals = {1.1, 2.2, 3.3, 4.4, 5.5};
    const auto encoded = GorillaCodec::Encode(ts, vals);

    std::vector<int64_t> dec_ts;
    std::vector<double> dec_vals;
    EXPECT_FALSE(GorillaCodec::Decode(encoded.bytes.data(), encoded.bytes.size() - 1,
                                      encoded.count, dec_ts, dec_vals));
}
