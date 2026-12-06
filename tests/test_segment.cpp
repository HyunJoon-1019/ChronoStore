#include <gtest/gtest.h>
#include "chronostore/detail/segment.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <vector>

using chronostore::DataPoint;
using chronostore::ErrorCode;
using chronostore::SeriesId;
using chronostore::TagSet;
using chronostore::WriteRecord;
using chronostore::detail::MemTable;
using chronostore::detail::SegmentReader;
using chronostore::detail::SegmentWriter;

namespace {

class TempDir {
public:
    explicit TempDir(const char* name) {
        const auto ns = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = std::filesystem::temp_directory_path() /
                 (std::string("chronostore_seg_") + name + "_" + std::to_string(ns));
        std::filesystem::create_directories(path_);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }
    const std::filesystem::path& Path() const { return path_; }

private:
    std::filesystem::path path_;
};

} // namespace

TEST(SegmentTest, WriteMmapReadAndBlockPruning) {
    TempDir dir("pruning");
    const auto seg_path = dir.Path() / "seg_000001.tsseg";

    MemTable mt;
    for (int i = 0; i < 1000; ++i) {
        mt.Append(WriteRecord{"cpu.usage", {{"host", "h1"}, {"env", "prod"}}, 1000 + i * 10, static_cast<double>(i) * 0.1});
        mt.Append(WriteRecord{"cpu.usage", {{"host", "h2"}, {"env", "stage"}}, 1000 + i * 10, static_cast<double>(i) * 0.2});
    }

    // Small max_points_per_block (100) -> 10 blocks per series
    auto wres = SegmentWriter::Write(seg_path, mt, 100);
    ASSERT_TRUE(wres.IsOk()) << wres.Error();
    EXPECT_EQ(wres.Value().total_points, 2000u);
    EXPECT_EQ(wres.Value().series_count, 2u);
    EXPECT_EQ(wres.Value().block_count, 20u);

    auto rres = SegmentReader::Open(seg_path);
    ASSERT_TRUE(rres.IsOk()) << rres.Error();
    auto reader = std::move(rres).Value();

    EXPECT_EQ(reader.Header().total_points, 2000u);
    EXPECT_EQ(reader.Header().min_ts, 1000);
    EXPECT_EQ(reader.Header().max_ts, 10990);

    // Match by metric + tag filter
    auto matched = reader.MatchSeries("cpu.usage", {{"env", "prod"}});
    ASSERT_EQ(matched.size(), 1u);

    // Query narrow time range hitting only 1-2 blocks out of 10
    std::vector<DataPoint> pts;
    uint64_t blocks_scanned = 0;
    auto qres = reader.QuerySeries(matched[0], 5000, 5490, pts, &blocks_scanned);
    ASSERT_TRUE(qres.IsOk()) << qres.Error();
    EXPECT_LE(blocks_scanned, 2u);
    ASSERT_EQ(pts.size(), 50u);
    EXPECT_EQ(pts.front().timestamp_ns, 5000);
    EXPECT_EQ(pts.back().timestamp_ns, 5490);
}

TEST(SegmentTest, DetectsCorruptedDataBlockCrc) {
    TempDir dir("corrupt_block");
    const auto seg_path = dir.Path() / "seg_corrupt.tsseg";

    MemTable mt;
    for (int i = 0; i < 100; ++i) {
        mt.Append(WriteRecord{"net.rx", {{"nic", "eth0"}}, 1000 + i, static_cast<double>(i)});
    }
    ASSERT_TRUE(SegmentWriter::Write(seg_path, mt, 100).IsOk());

    // Flip a byte right inside the first data block (just after 48-byte header)
    {
        std::fstream f(seg_path, std::ios::in | std::ios::out | std::ios::binary);
        ASSERT_TRUE(f.is_open());
        f.seekg(52);
        char b = 0;
        f.read(&b, 1);
        b ^= 0x55;
        f.seekp(52);
        f.write(&b, 1);
    }

    auto rres = SegmentReader::Open(seg_path);
    ASSERT_TRUE(rres.IsOk()); // Header + Footer + Index CRCs are still intact
    auto reader = std::move(rres).Value();
    auto matched = reader.MatchSeries("net.rx", {});
    ASSERT_EQ(matched.size(), 1u);

    std::vector<DataPoint> pts;
    auto qres = reader.QuerySeries(matched[0], 0, 10000, pts);
    ASSERT_TRUE(qres.IsError());
    EXPECT_EQ(qres.Code(), ErrorCode::CorruptedData);
}

TEST(SegmentTest, DetectsCorruptedFooter) {
    TempDir dir("corrupt_footer");
    const auto seg_path = dir.Path() / "seg_bad_ftr.tsseg";

    MemTable mt;
    mt.Append(WriteRecord{"m", {}, 1, 1.0});
    ASSERT_TRUE(SegmentWriter::Write(seg_path, mt, 100).IsOk());

    const uint64_t sz = std::filesystem::file_size(seg_path);
    {
        std::fstream f(seg_path, std::ios::in | std::ios::out | std::ios::binary);
        f.seekg(static_cast<std::streamoff>(sz - 10));
        char b = 0;
        f.read(&b, 1);
        b ^= 0xFF;
        f.seekp(static_cast<std::streamoff>(sz - 10));
        f.write(&b, 1);
    }

    auto rres = SegmentReader::Open(seg_path);
    ASSERT_TRUE(rres.IsError());
    EXPECT_EQ(rres.Code(), ErrorCode::CorruptedData);
}
