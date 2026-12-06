#include <gtest/gtest.h>
#include "chronostore/detail/wal.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <vector>

using chronostore::WriteRecord;
using chronostore::detail::WalWriter;

namespace {

class TempDir {
public:
    explicit TempDir(const char* name) {
        const auto ns = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = std::filesystem::temp_directory_path() /
                 (std::string("chronostore_wal_") + name + "_" + std::to_string(ns));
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

TEST(WalTest, AppendAndReplayRoundTrip) {
    TempDir dir("roundtrip");
    const auto wal_path = dir.Path() / "wal.log";

    {
        auto res = WalWriter::Open(wal_path);
        ASSERT_TRUE(res.IsOk()) << res.Error();
        auto wal = std::move(res).Value();

        ASSERT_TRUE(wal.Append(WriteRecord{"cpu.usage", {{"host", "s1"}}, 1000, 12.5}).IsOk());
        ASSERT_TRUE(wal.Append(WriteRecord{"mem.free", {{"host", "s1"}, {"dc", "kr"}}, 2000, 8192.0}).IsOk());

        std::vector<WriteRecord> batch = {
            {"cpu.usage", {{"host", "s1"}}, 3000, 15.25},
            {"cpu.usage", {{"host", "s2"}}, 4000, 99.0}
        };
        ASSERT_TRUE(wal.AppendBatch(batch).IsOk());
        ASSERT_TRUE(wal.Sync().IsOk());
    }

    std::vector<WriteRecord> recovered;
    auto rep = WalWriter::Replay(wal_path, [&](WriteRecord&& r) {
        recovered.push_back(std::move(r));
    });
    ASSERT_TRUE(rep.IsOk()) << rep.Error();
    EXPECT_EQ(rep.Value().records_recovered, 4u);
    EXPECT_FALSE(rep.Value().truncated_corrupt_tail);

    ASSERT_EQ(recovered.size(), 4u);
    EXPECT_EQ(recovered[0].metric, "cpu.usage");
    EXPECT_EQ(recovered[0].timestamp_ns, 1000);
    EXPECT_DOUBLE_EQ(recovered[0].value, 12.5);
    EXPECT_EQ(recovered[1].tags.at("dc"), "kr");
    EXPECT_EQ(recovered[3].tags.at("host"), "s2");
}

TEST(WalTest, CrashTailTruncationAndCorruptionRecovery) {
    TempDir dir("crash_tail");
    const auto wal_path = dir.Path() / "wal.log";

    {
        auto res = WalWriter::Open(wal_path);
        ASSERT_TRUE(res.IsOk());
        auto wal = std::move(res).Value();
        ASSERT_TRUE(wal.Append(WriteRecord{"disk.io", {{"dev", "nvme0"}}, 100, 1.0}).IsOk());
        ASSERT_TRUE(wal.Append(WriteRecord{"disk.io", {{"dev", "nvme0"}}, 200, 2.0}).IsOk());
        ASSERT_TRUE(wal.Append(WriteRecord{"disk.io", {{"dev", "nvme0"}}, 300, 3.0}).IsOk());
    }

    // Simulate crash mid-write by truncating the last 5 bytes of record #3
    const uint64_t full_size = std::filesystem::file_size(wal_path);
    ASSERT_GT(full_size, 30u);
    std::filesystem::resize_file(wal_path, full_size - 5);

    std::vector<WriteRecord> recovered;
    auto rep = WalWriter::Replay(wal_path, [&](WriteRecord&& r) {
        recovered.push_back(std::move(r));
    });
    ASSERT_TRUE(rep.IsOk()) << rep.Error();
    EXPECT_EQ(rep.Value().records_recovered, 2u);
    EXPECT_TRUE(rep.Value().truncated_corrupt_tail);
    EXPECT_EQ(std::filesystem::file_size(wal_path), rep.Value().valid_bytes);

    // Ensure WAL can still accept new appends cleanly after recovery truncation
    {
        auto res = WalWriter::Open(wal_path);
        ASSERT_TRUE(res.IsOk());
        auto wal = std::move(res).Value();
        ASSERT_TRUE(wal.Append(WriteRecord{"disk.io", {{"dev", "nvme0"}}, 400, 4.0}).IsOk());
    }

    recovered.clear();
    auto rep2 = WalWriter::Replay(wal_path, [&](WriteRecord&& r) {
        recovered.push_back(std::move(r));
    });
    ASSERT_TRUE(rep2.IsOk());
    EXPECT_EQ(rep2.Value().records_recovered, 3u);
    EXPECT_FALSE(rep2.Value().truncated_corrupt_tail);
    EXPECT_EQ(recovered.back().timestamp_ns, 400);
}

TEST(WalTest, ResetClearsPreviousRecords) {
    TempDir dir("reset");
    const auto wal_path = dir.Path() / "wal.log";

    auto res = WalWriter::Open(wal_path);
    ASSERT_TRUE(res.IsOk());
    auto wal = std::move(res).Value();
    ASSERT_TRUE(wal.Append(WriteRecord{"m", {}, 10, 1.0}).IsOk());
    ASSERT_TRUE(wal.Reset().IsOk());
    EXPECT_EQ(wal.BytesWritten(), WalWriter::kHeaderSize);
    ASSERT_TRUE(wal.Append(WriteRecord{"m", {}, 20, 2.0}).IsOk());
    wal.Close();

    std::vector<WriteRecord> recovered;
    auto rep = WalWriter::Replay(wal_path, [&](WriteRecord&& r) {
        recovered.push_back(std::move(r));
    });
    ASSERT_TRUE(rep.IsOk());
    ASSERT_EQ(recovered.size(), 1u);
    EXPECT_EQ(recovered[0].timestamp_ns, 20);
}
