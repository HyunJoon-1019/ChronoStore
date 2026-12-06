#include <gtest/gtest.h>
#include "chronostore/detail/tag_index.hpp"
#include "chronostore/engine.hpp"

#include <chrono>
#include <filesystem>

using namespace chronostore;

namespace {

class TempDir {
public:
    explicit TempDir(const char* name) {
        const auto ns = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = std::filesystem::temp_directory_path() /
                 (std::string("chronostore_edge_") + name + "_" + std::to_string(ns));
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

TEST(TagIndexTest, MultiTagIntersectionAndNoCollisionWithSpecialChars) {
    detail::TagIndex idx;
    const TagSet t1 = {{"k=1", "a,b"}, {"region", "kr|1"}};
    const TagSet t2 = {{"k", "1=a,b"}, {"region", "kr|1"}};

    const auto sid1 = detail::HashSeriesKey(detail::CanonicalSeriesKey("m|1", t1));
    const auto sid2 = detail::HashSeriesKey(detail::CanonicalSeriesKey("m|1", t2));
    EXPECT_NE(sid1, sid2);

    idx.IndexSeries(sid1, "m|1", t1);
    idx.IndexSeries(sid2, "m|1", t2);

    EXPECT_EQ(idx.SeriesCount(), 2u);
    EXPECT_EQ(idx.Match("m|1", {{"region", "kr|1"}}).size(), 2u);
    EXPECT_EQ(idx.Match("m|1", {{"k=1", "a,b"}}), std::vector<SeriesId>({sid1}));
    EXPECT_TRUE(idx.Match("m|1", {{"nonexistent", "x"}}).empty());
    EXPECT_TRUE(idx.Match("other.metric", {}).empty());
}

TEST(EngineEdgeTest, ValidationAndErrorPaths) {
    auto empty_dir = ChronoEngine::Open("");
    EXPECT_TRUE(empty_dir.IsError());
    EXPECT_EQ(empty_dir.Code(), ErrorCode::InvalidArgument);

    TempDir dir("validation");
    auto res = ChronoEngine::Open(dir.Path());
    ASSERT_TRUE(res.IsOk());
    auto engine = std::move(res).Value();

    auto bad_write = engine->Write("", {}, 100, 1.0);
    EXPECT_TRUE(bad_write.IsError());
    EXPECT_EQ(bad_write.Code(), ErrorCode::InvalidArgument);

    QueryRequest bad_q;
    bad_q.metric = "";
    EXPECT_EQ(engine->Query(bad_q).Code(), ErrorCode::InvalidArgument);

    // Inverted range returns empty result cleanly
    ASSERT_TRUE(engine->Write("m", {}, 100, 5.0).IsOk());
    QueryRequest inv_q;
    inv_q.metric = "m";
    inv_q.start_ts = 200;
    inv_q.end_ts = 50;
    auto qr = engine->Query(inv_q);
    ASSERT_TRUE(qr.IsOk());
    EXPECT_TRUE(qr.Value().series.empty());

    // Operations after Close fail with ErrorCode::Closed
    engine->Close();
    EXPECT_FALSE(engine->IsOpen());
    EXPECT_EQ(engine->Write("m", {}, 200, 1.0).Code(), ErrorCode::Closed);
    EXPECT_EQ(engine->Flush().Code(), ErrorCode::Closed);
    EXPECT_EQ(engine->Compact().Code(), ErrorCode::Closed);
    EXPECT_EQ(engine->Query(inv_q).Code(), ErrorCode::Closed);
}

TEST(EngineEdgeTest, SyncWalOnWritePersistsAndQueries) {
    TempDir dir("sync_wal");
    EngineConfig cfg;
    cfg.sync_wal_on_write = true;
    cfg.auto_flush = false;

    auto res = ChronoEngine::Open(dir.Path(), cfg);
    ASSERT_TRUE(res.IsOk());
    auto engine = std::move(res).Value();

    for (int i = 0; i < 10; ++i) {
        ASSERT_TRUE(engine->Write("disk.sync", {{"host", "h1"}}, 1000 + i, static_cast<double>(i)).IsOk());
    }
    engine->Close();

    auto res2 = ChronoEngine::Open(dir.Path(), cfg);
    ASSERT_TRUE(res2.IsOk());
    QueryRequest q;
    q.metric = "disk.sync";
    auto qr = res2.Value()->Query(q);
    ASSERT_TRUE(qr.IsOk());
    ASSERT_EQ(qr.Value().series.size(), 1u);
    EXPECT_EQ(qr.Value().series[0].points.size(), 10u);
}
