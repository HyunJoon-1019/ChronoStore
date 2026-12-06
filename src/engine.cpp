#include "chronostore/engine.hpp"
#include "chronostore/detail/memtable.hpp"
#include "chronostore/detail/segment.hpp"
#include "chronostore/detail/tag_index.hpp"
#include "chronostore/detail/wal.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <map>
#include <mutex>
#include <numeric>
#include <shared_mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace chronostore {

namespace {

int64_t FloorBucket(int64_t ts, int64_t interval) noexcept {
    if (interval <= 0) return ts;
    if (ts >= 0) {
        return (ts / interval) * interval;
    }
    return ((ts - interval + 1) / interval) * interval;
}

double ComputeAggregate(AggregationType agg, std::vector<double>& vals) {
    if (vals.empty()) return 0.0;
    switch (agg) {
        case AggregationType::Avg: {
            const double sum = std::accumulate(vals.begin(), vals.end(), 0.0);
            return sum / static_cast<double>(vals.size());
        }
        case AggregationType::Min:
            return *std::min_element(vals.begin(), vals.end());
        case AggregationType::Max:
            return *std::max_element(vals.begin(), vals.end());
        case AggregationType::Sum:
            return std::accumulate(vals.begin(), vals.end(), 0.0);
        case AggregationType::Count:
            return static_cast<double>(vals.size());
        case AggregationType::P99: {
            const size_t n = vals.size();
            const size_t rank = static_cast<size_t>(std::ceil(0.99 * static_cast<double>(n)));
            const size_t idx = (rank == 0) ? 0 : (rank - 1 < n ? rank - 1 : n - 1);
            std::nth_element(vals.begin(), vals.begin() + static_cast<ptrdiff_t>(idx), vals.end());
            return vals[idx];
        }
        case AggregationType::Raw:
        default:
            return vals.front();
    }
}

std::vector<DataPoint> AggregatePoints(const std::vector<DataPoint>& raw,
                                       AggregationType agg,
                                       int64_t interval_ns) {
    if (raw.empty() || agg == AggregationType::Raw) {
        return raw;
    }

    std::vector<DataPoint> out;
    if (interval_ns <= 0) {
        std::vector<double> vals;
        vals.reserve(raw.size());
        for (const auto& pt : raw) {
            vals.push_back(pt.value);
        }
        out.push_back(DataPoint{raw.front().timestamp_ns, ComputeAggregate(agg, vals)});
        return out;
    }

    int64_t cur_bucket = FloorBucket(raw.front().timestamp_ns, interval_ns);
    std::vector<double> bucket_vals;
    for (const auto& pt : raw) {
        const int64_t b = FloorBucket(pt.timestamp_ns, interval_ns);
        if (b != cur_bucket) {
            out.push_back(DataPoint{cur_bucket, ComputeAggregate(agg, bucket_vals)});
            bucket_vals.clear();
            cur_bucket = b;
        }
        bucket_vals.push_back(pt.value);
    }
    if (!bucket_vals.empty()) {
        out.push_back(DataPoint{cur_bucket, ComputeAggregate(agg, bucket_vals)});
    }
    return out;
}

bool ParseSegmentNumber(const std::filesystem::path& p, uint64_t& out_num) {
    const std::string name = p.filename().string();
    if (name.size() < 10 || name.rfind("seg_", 0) != 0 || p.extension() != ".tsseg") {
        return false;
    }
    const std::string stem = p.stem().string();
    const char* begin = stem.data() + 4;
    const char* end = stem.data() + stem.size();
    uint64_t val = 0;
    auto [ptr, ec] = std::from_chars(begin, end, val);
    if (ec != std::errc{} || ptr != end) {
        return false;
    }
    out_num = val;
    return true;
}

} // namespace

struct ChronoEngine::Impl {
    std::filesystem::path data_dir;
    std::filesystem::path wal_path;
    EngineConfig config;
    mutable std::shared_mutex mu;

    detail::WalWriter wal;
    detail::MemTable memtable;
    detail::TagIndex tag_index;
    std::vector<detail::SegmentReader> segments;
    uint64_t next_segment_id = 1;
    uint64_t total_points_written = 0;
    bool open = false;

    std::filesystem::path MakeSegmentPath(uint64_t seq) const {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "seg_%06llu.tsseg", static_cast<unsigned long long>(seq));
        return data_dir / buf;
    }

    Result<void> FlushLocked() {
        if (memtable.Empty()) {
            return Result<void>::Ok();
        }
        const std::filesystem::path seg_path = MakeSegmentPath(next_segment_id);
        auto write_res = detail::SegmentWriter::Write(seg_path, memtable, config.max_points_per_block);
        if (write_res.IsError()) {
            return Result<void>::Err(write_res.Code(), write_res.Error());
        }
        auto reader_res = detail::SegmentReader::Open(seg_path);
        if (reader_res.IsError()) {
            return Result<void>::Err(reader_res.Code(), reader_res.Error());
        }
        segments.push_back(std::move(reader_res).Value());
        ++next_segment_id;

        memtable.Clear();
        tag_index.Clear();

        auto reset_res = wal.Reset();
        if (reset_res.IsError()) {
            return reset_res;
        }
        return Result<void>::Ok();
    }
};

ChronoEngine::ChronoEngine() : impl_(std::make_unique<Impl>()) {}
ChronoEngine::~ChronoEngine() { Close(); }
ChronoEngine::ChronoEngine(ChronoEngine&&) noexcept = default;
ChronoEngine& ChronoEngine::operator=(ChronoEngine&&) noexcept = default;

Result<std::unique_ptr<ChronoEngine>> ChronoEngine::Open(
    const std::filesystem::path& data_dir,
    const EngineConfig& config) {
    if (data_dir.empty()) {
        return Result<std::unique_ptr<ChronoEngine>>::Err(
            ErrorCode::InvalidArgument, "data_dir must not be empty");
    }

    std::error_code ec;
    std::filesystem::create_directories(data_dir, ec);
    if (ec) {
        return Result<std::unique_ptr<ChronoEngine>>::Err(
            ErrorCode::IoError, "Failed to create data_dir: " + ec.message());
    }

    auto engine = std::make_unique<ChronoEngine>();
    engine->impl_->data_dir = data_dir;
    engine->impl_->wal_path = data_dir / "wal.log";
    engine->impl_->config = config;

    // 1. Discover and open existing segments
    std::vector<std::pair<uint64_t, std::filesystem::path>> found;
    for (const auto& entry : std::filesystem::directory_iterator(data_dir, ec)) {
        if (!entry.is_regular_file()) continue;
        uint64_t seq = 0;
        if (ParseSegmentNumber(entry.path(), seq)) {
            found.emplace_back(seq, entry.path());
        }
    }
    std::sort(found.begin(), found.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });

    uint64_t segment_points = 0;
    for (const auto& [seq, path] : found) {
        auto r = detail::SegmentReader::Open(path);
        if (r.IsError()) {
            return Result<std::unique_ptr<ChronoEngine>>::Err(r.Code(), r.Error());
        }
        segment_points += r.Value().Header().total_points;
        engine->impl_->segments.push_back(std::move(r).Value());
        engine->impl_->next_segment_id = (std::max)(engine->impl_->next_segment_id, seq + 1);
    }

    // 2. Replay WAL into MemTable
    uint64_t wal_points = 0;
    auto replay_res = detail::WalWriter::Replay(
        engine->impl_->wal_path,
        [&](WriteRecord&& rec) {
            const SeriesId sid = engine->impl_->memtable.Append(rec);
            engine->impl_->tag_index.IndexSeries(sid, rec.metric, rec.tags);
            ++wal_points;
        });
    if (replay_res.IsError()) {
        return Result<std::unique_ptr<ChronoEngine>>::Err(
            replay_res.Code(), replay_res.Error());
    }

    engine->impl_->total_points_written = segment_points + wal_points;

    // 3. Open WAL writer for subsequent appends
    auto wal_res = detail::WalWriter::Open(engine->impl_->wal_path, config.sync_wal_on_write);
    if (wal_res.IsError()) {
        return Result<std::unique_ptr<ChronoEngine>>::Err(wal_res.Code(), wal_res.Error());
    }
    engine->impl_->wal = std::move(wal_res).Value();
    engine->impl_->open = true;

    return Result<std::unique_ptr<ChronoEngine>>::Ok(std::move(engine));
}

Result<void> ChronoEngine::Write(const std::string& metric,
                                 const TagSet& tags,
                                 int64_t timestamp_ns,
                                 double value) {
    WriteRecord rec{metric, tags, timestamp_ns, value};
    return WriteBatch(std::span<const WriteRecord>(&rec, 1));
}

Result<void> ChronoEngine::WriteBatch(std::span<const WriteRecord> records) {
    if (records.empty()) {
        return Result<void>::Ok();
    }
    for (const auto& r : records) {
        if (r.metric.empty()) {
            return Result<void>::Err(ErrorCode::InvalidArgument, "Metric name must not be empty");
        }
    }

    std::unique_lock lock(impl_->mu);
    if (!impl_->open) {
        return Result<void>::Err(ErrorCode::Closed, "ChronoEngine is closed");
    }

    auto wal_res = impl_->wal.AppendBatch(records);
    if (wal_res.IsError()) {
        return wal_res;
    }

    for (const auto& r : records) {
        bool is_new = false;
        const SeriesId sid = impl_->memtable.Append(r, &is_new);
        if (is_new) {
            impl_->tag_index.IndexSeries(sid, r.metric, r.tags);
        }
        ++impl_->total_points_written;
    }

    if (impl_->config.auto_flush &&
        (impl_->memtable.TotalPoints() >= impl_->config.memtable_max_points ||
         impl_->memtable.ApproxBytes() >= impl_->config.memtable_max_bytes)) {
        return impl_->FlushLocked();
    }

    return Result<void>::Ok();
}

Result<void> ChronoEngine::Flush() {
    std::unique_lock lock(impl_->mu);
    if (!impl_->open) {
        return Result<void>::Err(ErrorCode::Closed, "ChronoEngine is closed");
    }
    return impl_->FlushLocked();
}

Result<void> ChronoEngine::Compact() {
    std::unique_lock lock(impl_->mu);
    if (!impl_->open) {
        return Result<void>::Err(ErrorCode::Closed, "ChronoEngine is closed");
    }
    if (impl_->segments.size() <= 1) {
        return Result<void>::Ok();
    }

    std::unordered_map<SeriesId, detail::SeriesBuffer> merged;
    std::vector<std::filesystem::path> old_paths;
    old_paths.reserve(impl_->segments.size());

    for (const auto& seg : impl_->segments) {
        old_paths.push_back(seg.Path());
        for (const auto& meta : seg.AllSeries()) {
            std::vector<int64_t> ts;
            std::vector<double> vals;
            auto r = seg.ReadAllSeriesPoints(meta.id, ts, vals);
            if (r.IsError()) {
                return r;
            }
            auto it = merged.find(meta.id);
            if (it == merged.end()) {
                detail::SeriesBuffer buf;
                buf.id = meta.id;
                buf.metric = meta.metric;
                buf.tags = meta.tags;
                buf.timestamps = std::move(ts);
                buf.values = std::move(vals);
                buf.sorted = false;
                merged.emplace(meta.id, std::move(buf));
            } else {
                for (size_t i = 0; i < ts.size(); ++i) {
                    it->second.Append(ts[i], vals[i]);
                }
            }
        }
    }

    if (merged.empty()) {
        return Result<void>::Ok();
    }

    std::vector<detail::SeriesBuffer> series_list;
    series_list.reserve(merged.size());
    for (auto& [sid, buf] : merged) {
        buf.EnsureSorted();
        series_list.push_back(std::move(buf));
    }

    const std::filesystem::path compacted_path = impl_->MakeSegmentPath(impl_->next_segment_id);
    auto write_res = detail::SegmentWriter::WriteSeries(
        compacted_path, series_list, impl_->config.max_points_per_block);
    if (write_res.IsError()) {
        return Result<void>::Err(write_res.Code(), write_res.Error());
    }
    auto reader_res = detail::SegmentReader::Open(compacted_path);
    if (reader_res.IsError()) {
        return Result<void>::Err(reader_res.Code(), reader_res.Error());
    }

    // Close old mmap handles before removing old files (required on Windows)
    impl_->segments.clear();
    std::error_code ec;
    for (const auto& p : old_paths) {
        std::filesystem::remove(p, ec);
    }

    impl_->segments.push_back(std::move(reader_res).Value());
    ++impl_->next_segment_id;
    return Result<void>::Ok();
}

Result<void> ChronoEngine::SyncWal() {
    std::unique_lock lock(impl_->mu);
    if (!impl_->open) {
        return Result<void>::Err(ErrorCode::Closed, "ChronoEngine is closed");
    }
    return impl_->wal.Sync();
}

Result<QueryResult> ChronoEngine::Query(const QueryRequest& request) const {
    if (request.metric.empty()) {
        return Result<QueryResult>::Err(ErrorCode::InvalidArgument, "Query metric must not be empty");
    }

    std::shared_lock lock(impl_->mu);
    if (!impl_->open) {
        return Result<QueryResult>::Err(ErrorCode::Closed, "ChronoEngine is closed");
    }

    QueryResult result;
    if (request.start_ts > request.end_ts) {
        return Result<QueryResult>::Ok(std::move(result));
    }

    struct CollectedSeries {
        std::string metric;
        TagSet tags;
        std::vector<DataPoint> points;
    };
    std::map<SeriesId, CollectedSeries> collected;

    // 1. Query MemTable via TagIndex
    const auto mem_sids = impl_->tag_index.Match(request.metric, request.tag_filter);
    for (SeriesId sid : mem_sids) {
        const auto* buf = impl_->memtable.FindSeries(sid);
        if (!buf) continue;
        auto& entry = collected[sid];
        if (entry.metric.empty()) {
            entry.metric = buf->metric;
            entry.tags = buf->tags;
        }
        impl_->memtable.QuerySeries(sid, request.start_ts, request.end_ts, entry.points);
    }

    // 2. Query matching Segments with time-range pruning + Tag Inverted Index
    for (const auto& seg : impl_->segments) {
        const auto& hdr = seg.Header();
        if (hdr.max_ts < request.start_ts || hdr.min_ts > request.end_ts) {
            continue;
        }

        const auto seg_sids = seg.MatchSeries(request.metric, request.tag_filter);
        if (seg_sids.empty()) {
            continue;
        }
        ++result.scanned_segments;

        for (SeriesId sid : seg_sids) {
            auto& entry = collected[sid];
            if (entry.metric.empty()) {
                for (const auto& meta : seg.AllSeries()) {
                    if (meta.id == sid) {
                        entry.metric = meta.metric;
                        entry.tags = meta.tags;
                        break;
                    }
                }
            }
            auto q_res = seg.QuerySeries(
                sid, request.start_ts, request.end_ts, entry.points, &result.scanned_blocks);
            if (q_res.IsError()) {
                return Result<QueryResult>::Err(q_res.Code(), q_res.Error());
            }
        }
    }

    // 3. Sort points per series and apply aggregation/downsampling
    for (auto& [sid, cs] : collected) {
        if (cs.points.empty()) {
            continue;
        }
        result.scanned_points += cs.points.size();
        std::sort(cs.points.begin(), cs.points.end(),
                  [](const DataPoint& a, const DataPoint& b) {
                      return a.timestamp_ns < b.timestamp_ns;
                  });

        SeriesData sd;
        sd.metric = std::move(cs.metric);
        sd.tags = std::move(cs.tags);
        sd.points = AggregatePoints(cs.points, request.aggregation, request.downsample_interval_ns);
        if (!sd.points.empty()) {
            result.series.push_back(std::move(sd));
        }
    }

    return Result<QueryResult>::Ok(std::move(result));
}

EngineStats ChronoEngine::Stats() const {
    std::shared_lock lock(impl_->mu);
    EngineStats s;
    s.total_points_written = impl_->total_points_written;
    s.memtable_points = impl_->memtable.TotalPoints();
    s.segment_count = impl_->segments.size();
    s.wal_bytes = impl_->wal.BytesWritten();

    std::unordered_set<SeriesId> unique_series;
    for (const auto& [sid, buf] : impl_->memtable.Series()) {
        unique_series.insert(sid);
    }
    for (const auto& seg : impl_->segments) {
        s.segment_points += seg.Header().total_points;
        s.segment_compressed_bytes += seg.FileSize();
        for (const auto& meta : seg.AllSeries()) {
            unique_series.insert(meta.id);
        }
    }
    s.segment_raw_bytes = s.segment_points * 16ULL;
    s.series_count = unique_series.size();
    return s;
}

bool ChronoEngine::IsOpen() const noexcept {
    std::shared_lock lock(impl_->mu);
    return impl_->open;
}

void ChronoEngine::Close() {
    if (!impl_) return;
    std::unique_lock lock(impl_->mu);
    if (!impl_->open) return;
    impl_->wal.Close();
    impl_->segments.clear();
    impl_->memtable.Clear();
    impl_->tag_index.Clear();
    impl_->open = false;
}

} // namespace chronostore
