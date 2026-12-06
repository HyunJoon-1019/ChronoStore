#include <gtest/gtest.h>
#include "chronostore/engine.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <thread>
#include <vector>

using chronostore::AggregationType;
using chronostore::ChronoEngine;
using chronostore::EngineConfig;
using chronostore::QueryRequest;
using chronostore::WriteRecord;

namespace {

class TempDir {
public:
    explicit TempDir(const char* name) {
        const auto ns = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = std::filesystem::temp_directory_path() /
                 (std::string("chronostore_eng_") + name + "_" + std::to_string(ns));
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

TEST(EngineTest, WriteAutoFlushQueryAcrossMemTableAndSegments) {
    TempDir dir("autoflush");
    EngineConfig cfg;
    cfg.memtable_max_points = 500;
    cfg.max_points_per_block = 100;
    cfg.auto_flush = true;

    auto res = ChronoEngine::Open(dir.Path(), cfg);
    ASSERT_TRUE(res.IsOk()) << res.Error();
    auto engine = std::move(res).Value();

    // Write 1250 points -> 2 auto-flushed segments (1000 pts) + 250 in MemTable
    for (int i = 0; i < 1250; ++i) {
        ASSERT_TRUE(engine->Write("cpu.load", {{"host", "web-1"}, {"az", "ap-ne-2a"}},
                                  1000000LL + i * 1000LL, static_cast<double>(i)).IsOk());
    }

    const auto stats = engine->Stats();
    EXPECT_EQ(stats.total_points_written, 1250u);
    EXPECT_EQ(stats.segment_count, 2u);
    EXPECT_EQ(stats.segment_points, 1000u);
    EXPECT_EQ(stats.memtable_points, 250u);

    QueryRequest req;
    req.metric = "cpu.load";
    req.tag_filter = {{"host", "web-1"}};
    req.start_ts = 1000000LL + 400 * 1000LL;
    req.end_ts = 1000000LL + 1199 * 1000LL;

    auto qres = engine->Query(req);
    ASSERT_TRUE(qres.IsOk()) << qres.Error();
    ASSERT_EQ(qres.Value().series.size(), 1u);
    const auto& pts = qres.Value().series[0].points;
    ASSERT_EQ(pts.size(), 800u);
    EXPECT_DOUBLE_EQ(pts.front().value, 400.0);
    EXPECT_DOUBLE_EQ(pts.back().value, 1199.0);
}

TEST(EngineTest, OutOfOrderWritesAndDownsampleAggregations) {
    TempDir dir("agg");
    auto res = ChronoEngine::Open(dir.Path());
    ASSERT_TRUE(res.IsOk());
    auto engine = std::move(res).Value();

    // Write 100 points in reverse order across 10 buckets of 10s (10000ms)
    for (int i = 99; i >= 0; --i) {
        ASSERT_TRUE(engine->Write("lat.ms", {{"svc", "api"}}, i * 1000LL, static_cast<double>(i + 1)).IsOk());
    }
    ASSERT_TRUE(engine->Flush().IsOk());

    auto runAgg = [&](AggregationType agg, int64_t interval) {
        QueryRequest req;
        req.metric = "lat.ms";
        req.aggregation = agg;
        req.downsample_interval_ns = interval;
        return engine->Query(req);
    };

    auto avg_res = runAgg(AggregationType::Avg, 10000);
    ASSERT_TRUE(avg_res.IsOk());
    ASSERT_EQ(avg_res.Value().series.size(), 1u);
    ASSERT_EQ(avg_res.Value().series[0].points.size(), 10u);
    // Bucket 0: values 1..10 -> avg 5.5
    EXPECT_DOUBLE_EQ(avg_res.Value().series[0].points[0].value, 5.5);
    // Bucket 9: values 91..100 -> avg 95.5
    EXPECT_DOUBLE_EQ(avg_res.Value().series[0].points[9].value, 95.5);

    auto p99_res = runAgg(AggregationType::P99, 0);
    ASSERT_TRUE(p99_res.IsOk());
    ASSERT_EQ(p99_res.Value().series[0].points.size(), 1u);
    EXPECT_DOUBLE_EQ(p99_res.Value().series[0].points[0].value, 99.0);

    auto cnt_res = runAgg(AggregationType::Count, 0);
    EXPECT_DOUBLE_EQ(cnt_res.Value().series[0].points[0].value, 100.0);

    auto min_res = runAgg(AggregationType::Min, 0);
    EXPECT_DOUBLE_EQ(min_res.Value().series[0].points[0].value, 1.0);

    auto max_res = runAgg(AggregationType::Max, 0);
    EXPECT_DOUBLE_EQ(max_res.Value().series[0].points[0].value, 100.0);
}

TEST(EngineTest, CompactionMergesMultipleSegments) {
    TempDir dir("compact");
    EngineConfig cfg;
    cfg.auto_flush = false;

    auto res = ChronoEngine::Open(dir.Path(), cfg);
    ASSERT_TRUE(res.IsOk());
    auto engine = std::move(res).Value();

    for (int s = 0; s < 3; ++s) {
        for (int i = 0; i < 100; ++i) {
            ASSERT_TRUE(engine->Write("m", {{"id", "1"}}, (s * 100 + i) * 10, static_cast<double>(s * 100 + i)).IsOk());
        }
        ASSERT_TRUE(engine->Flush().IsOk());
    }
    EXPECT_EQ(engine->Stats().segment_count, 3u);

    ASSERT_TRUE(engine->Compact().IsOk());
    EXPECT_EQ(engine->Stats().segment_count, 1u);
    EXPECT_EQ(engine->Stats().segment_points, 300u);

    QueryRequest req;
    req.metric = "m";
    auto qres = engine->Query(req);
    ASSERT_TRUE(qres.IsOk());
    ASSERT_EQ(qres.Value().series[0].points.size(), 300u);
    EXPECT_DOUBLE_EQ(qres.Value().series[0].points.front().value, 0.0);
    EXPECT_DOUBLE_EQ(qres.Value().series[0].points.back().value, 299.0);
}

TEST(EngineTest, ReopenRecoversFromWalAndSegments) {
    TempDir dir("reopen");
    EngineConfig cfg;
    cfg.auto_flush = false;

    {
        auto res = ChronoEngine::Open(dir.Path(), cfg);
        ASSERT_TRUE(res.IsOk());
        auto engine = std::move(res).Value();

        for (int i = 0; i < 50; ++i) {
            ASSERT_TRUE(engine->Write("temp", {{"room", "lab"}}, i * 100, 22.0 + i * 0.1).IsOk());
        }
        ASSERT_TRUE(engine->Flush().IsOk());

        // Write 25 more into WAL/MemTable without flushing
        for (int i = 50; i < 75; ++i) {
            ASSERT_TRUE(engine->Write("temp", {{"room", "lab"}}, i * 100, 22.0 + i * 0.1).IsOk());
        }
    }

    // Reopen and verify all 75 points are present
    auto res2 = ChronoEngine::Open(dir.Path(), cfg);
    ASSERT_TRUE(res2.IsOk()) << res2.Error();
    auto engine2 = std::move(res2).Value();
    EXPECT_EQ(engine2->Stats().total_points_written, 75u);
    EXPECT_EQ(engine2->Stats().segment_points, 50u);
    EXPECT_EQ(engine2->Stats().memtable_points, 25u);

    QueryRequest req;
    req.metric = "temp";
    auto qres = engine2->Query(req);
    ASSERT_TRUE(qres.IsOk());
    ASSERT_EQ(qres.Value().series.size(), 1u);
    EXPECT_EQ(qres.Value().series[0].points.size(), 75u);
}

TEST(EngineTest, ConcurrentWritersAndReaders) {
    TempDir dir("concurrent");
    EngineConfig cfg;
    cfg.memtable_max_points = 500;
    cfg.auto_flush = true;

    auto res = ChronoEngine::Open(dir.Path(), cfg);
    ASSERT_TRUE(res.IsOk());
    auto engine = std::move(res).Value();

    constexpr int kWriters = 4;
    constexpr int kPointsPerWriter = 400;
    std::vector<std::thread> threads;

    for (int w = 0; w < kWriters; ++w) {
        threads.emplace_back([&, w]() {
            const std::string host = "node-" + std::to_string(w);
            for (int i = 0; i < kPointsPerWriter; ++i) {
                EXPECT_TRUE(engine->Write("req.rps", {{"host", host}}, i * 1000LL, static_cast<double>(i)).IsOk());
            }
        });
    }
    for (int r = 0; r < 2; ++r) {
        threads.emplace_back([&]() {
            for (int iter = 0; iter < 50; ++iter) {
                QueryRequest req;
                req.metric = "req.rps";
                auto qr = engine->Query(req);
                EXPECT_TRUE(qr.IsOk());
            }
        });
    }

    for (auto& t : threads) {
        t.join();
    }

    EXPECT_EQ(engine->Stats().total_points_written, static_cast<uint64_t>(kWriters * kPointsPerWriter));
    QueryRequest req;
    req.metric = "req.rps";
    auto qres = engine->Query(req);
    ASSERT_TRUE(qres.IsOk());
    EXPECT_EQ(qres.Value().series.size(), static_cast<size_t>(kWriters));
}
