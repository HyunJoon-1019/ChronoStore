#include "chronostore/chrono_c.h"
#include "chronostore/engine.hpp"

#include <cstddef>
#include <deque>
#include <memory>
#include <string>
#include <vector>

struct chrono_engine_t {
    std::unique_ptr<chronostore::ChronoEngine> engine;
    std::string last_error;
};

namespace {

chrono_status_t MapStatus(chronostore::ErrorCode code) noexcept {
    switch (code) {
        case chronostore::ErrorCode::Ok: return CHRONO_OK;
        case chronostore::ErrorCode::InvalidArgument: return CHRONO_ERR_INVALID_ARGUMENT;
        case chronostore::ErrorCode::IoError: return CHRONO_ERR_IO;
        case chronostore::ErrorCode::CorruptedData: return CHRONO_ERR_CORRUPTED;
        case chronostore::ErrorCode::NotFound: return CHRONO_ERR_NOT_FOUND;
        case chronostore::ErrorCode::Closed: return CHRONO_ERR_CLOSED;
        default: return CHRONO_ERR_INTERNAL;
    }
}

chronostore::TagSet ParseTags(const chrono_tag_t* tags, size_t count) {
    chronostore::TagSet out;
    if (!tags) return out;
    for (size_t i = 0; i < count; ++i) {
        if (tags[i].key && tags[i].value) {
            out.emplace(tags[i].key, tags[i].value);
        }
    }
    return out;
}

struct OwnedQueryResult {
    chrono_query_result_t pub{};
    std::vector<chrono_series_t> c_series;
    std::deque<std::string> owned_strings;
    std::vector<std::vector<chrono_tag_t>> owned_tags;
    std::vector<std::vector<chrono_point_t>> owned_points;
};
static_assert(offsetof(OwnedQueryResult, pub) == 0, "pub must be first member");

} // namespace

extern "C" {

chrono_engine_t* chrono_open(const char* data_dir,
                             size_t memtable_max_points,
                             int sync_wal_on_write) {
    if (!data_dir || data_dir[0] == '\0') {
        return nullptr;
    }
    chronostore::EngineConfig cfg;
    if (memtable_max_points > 0) {
        cfg.memtable_max_points = memtable_max_points;
    }
    cfg.sync_wal_on_write = (sync_wal_on_write != 0);

    auto res = chronostore::ChronoEngine::Open(data_dir, cfg);
    if (res.IsError()) {
        return nullptr;
    }
    auto* handle = new (std::nothrow) chrono_engine_t();
    if (!handle) {
        return nullptr;
    }
    handle->engine = std::move(res).Value();
    return handle;
}

void chrono_close(chrono_engine_t* engine) {
    if (!engine) return;
    if (engine->engine) {
        engine->engine->Close();
    }
    delete engine;
}

chrono_status_t chrono_write(chrono_engine_t* engine,
                             const char* metric,
                             const chrono_tag_t* tags,
                             size_t tag_count,
                             int64_t timestamp_ns,
                             double value) {
    if (!engine || !engine->engine || !metric) {
        return CHRONO_ERR_INVALID_ARGUMENT;
    }
    auto res = engine->engine->Write(metric, ParseTags(tags, tag_count), timestamp_ns, value);
    if (res.IsError()) {
        engine->last_error = res.Error();
        return MapStatus(res.Code());
    }
    engine->last_error.clear();
    return CHRONO_OK;
}

chrono_status_t chrono_flush(chrono_engine_t* engine) {
    if (!engine || !engine->engine) {
        return CHRONO_ERR_INVALID_ARGUMENT;
    }
    auto res = engine->engine->Flush();
    if (res.IsError()) {
        engine->last_error = res.Error();
        return MapStatus(res.Code());
    }
    engine->last_error.clear();
    return CHRONO_OK;
}

chrono_status_t chrono_compact(chrono_engine_t* engine) {
    if (!engine || !engine->engine) {
        return CHRONO_ERR_INVALID_ARGUMENT;
    }
    auto res = engine->engine->Compact();
    if (res.IsError()) {
        engine->last_error = res.Error();
        return MapStatus(res.Code());
    }
    engine->last_error.clear();
    return CHRONO_OK;
}

chrono_status_t chrono_query(chrono_engine_t* engine,
                             const char* metric,
                             const chrono_tag_t* tags,
                             size_t tag_count,
                             int64_t start_ts,
                             int64_t end_ts,
                             chrono_agg_t aggregation,
                             int64_t downsample_interval_ns,
                             chrono_query_result_t** out_result) {
    if (!engine || !engine->engine || !metric || !out_result) {
        return CHRONO_ERR_INVALID_ARGUMENT;
    }
    *out_result = nullptr;

    chronostore::QueryRequest req;
    req.metric = metric;
    req.tag_filter = ParseTags(tags, tag_count);
    req.start_ts = start_ts;
    req.end_ts = end_ts;
    req.aggregation = static_cast<chronostore::AggregationType>(aggregation);
    req.downsample_interval_ns = downsample_interval_ns;

    auto res = engine->engine->Query(req);
    if (res.IsError()) {
        engine->last_error = res.Error();
        return MapStatus(res.Code());
    }

    auto* owned = new (std::nothrow) OwnedQueryResult();
    if (!owned) {
        return CHRONO_ERR_INTERNAL;
    }

    const auto& qr = res.Value();
    owned->c_series.resize(qr.series.size());
    owned->owned_tags.resize(qr.series.size());
    owned->owned_points.resize(qr.series.size());

    for (size_t i = 0; i < qr.series.size(); ++i) {
        const auto& s = qr.series[i];
        owned->owned_strings.push_back(s.metric);
        const char* metric_ptr = owned->owned_strings.back().c_str();

        owned->owned_tags[i].reserve(s.tags.size());
        for (const auto& [k, v] : s.tags) {
            owned->owned_strings.push_back(k);
            const char* k_ptr = owned->owned_strings.back().c_str();
            owned->owned_strings.push_back(v);
            const char* v_ptr = owned->owned_strings.back().c_str();
            owned->owned_tags[i].push_back(chrono_tag_t{k_ptr, v_ptr});
        }

        owned->owned_points[i].reserve(s.points.size());
        for (const auto& pt : s.points) {
            owned->owned_points[i].push_back(chrono_point_t{pt.timestamp_ns, pt.value});
        }

        owned->c_series[i].metric = metric_ptr;
        owned->c_series[i].tags = owned->owned_tags[i].empty() ? nullptr : owned->owned_tags[i].data();
        owned->c_series[i].tag_count = owned->owned_tags[i].size();
        owned->c_series[i].points = owned->owned_points[i].empty() ? nullptr : owned->owned_points[i].data();
        owned->c_series[i].point_count = owned->owned_points[i].size();
    }

    owned->pub.series = owned->c_series.empty() ? nullptr : owned->c_series.data();
    owned->pub.series_count = owned->c_series.size();
    owned->pub.scanned_segments = qr.scanned_segments;
    owned->pub.scanned_blocks = qr.scanned_blocks;
    owned->pub.scanned_points = qr.scanned_points;

    *out_result = &owned->pub;
    engine->last_error.clear();
    return CHRONO_OK;
}

void chrono_free_query_result(chrono_query_result_t* result) {
    if (!result) return;
    auto* owned = reinterpret_cast<OwnedQueryResult*>(result);
    delete owned;
}

chrono_status_t chrono_get_stats(chrono_engine_t* engine, chrono_stats_t* out_stats) {
    if (!engine || !engine->engine || !out_stats) {
        return CHRONO_ERR_INVALID_ARGUMENT;
    }
    const auto s = engine->engine->Stats();
    out_stats->total_points_written = s.total_points_written;
    out_stats->memtable_points = s.memtable_points;
    out_stats->segment_count = s.segment_count;
    out_stats->segment_points = s.segment_points;
    out_stats->segment_compressed_bytes = s.segment_compressed_bytes;
    out_stats->segment_raw_bytes = s.segment_raw_bytes;
    out_stats->wal_bytes = s.wal_bytes;
    out_stats->series_count = s.series_count;
    out_stats->compression_ratio = s.CompressionRatio();
    return CHRONO_OK;
}

const char* chrono_last_error(chrono_engine_t* engine) {
    if (!engine) return "";
    return engine->last_error.c_str();
}

} // extern "C"
