#ifndef CHRONOSTORE_CHRONO_C_H
#define CHRONOSTORE_CHRONO_C_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct chrono_engine_t chrono_engine_t;

typedef enum chrono_status_t {
    CHRONO_OK = 0,
    CHRONO_ERR_INVALID_ARGUMENT = 1,
    CHRONO_ERR_IO = 2,
    CHRONO_ERR_CORRUPTED = 3,
    CHRONO_ERR_NOT_FOUND = 4,
    CHRONO_ERR_CLOSED = 7,
    CHRONO_ERR_INTERNAL = 8
} chrono_status_t;

typedef enum chrono_agg_t {
    CHRONO_AGG_RAW = 0,
    CHRONO_AGG_AVG = 1,
    CHRONO_AGG_MIN = 2,
    CHRONO_AGG_MAX = 3,
    CHRONO_AGG_SUM = 4,
    CHRONO_AGG_COUNT = 5,
    CHRONO_AGG_P99 = 6
} chrono_agg_t;

typedef struct chrono_tag_t {
    const char* key;
    const char* value;
} chrono_tag_t;

typedef struct chrono_point_t {
    int64_t timestamp_ns;
    double value;
} chrono_point_t;

typedef struct chrono_series_t {
    const char* metric;
    const chrono_tag_t* tags;
    size_t tag_count;
    const chrono_point_t* points;
    size_t point_count;
} chrono_series_t;

typedef struct chrono_query_result_t {
    const chrono_series_t* series;
    size_t series_count;
    uint64_t scanned_segments;
    uint64_t scanned_blocks;
    uint64_t scanned_points;
} chrono_query_result_t;

typedef struct chrono_stats_t {
    uint64_t total_points_written;
    uint64_t memtable_points;
    uint64_t segment_count;
    uint64_t segment_points;
    uint64_t segment_compressed_bytes;
    uint64_t segment_raw_bytes;
    uint64_t wal_bytes;
    uint64_t series_count;
    double compression_ratio;
} chrono_stats_t;

chrono_engine_t* chrono_open(const char* data_dir,
                             size_t memtable_max_points,
                             int sync_wal_on_write);

void chrono_close(chrono_engine_t* engine);

chrono_status_t chrono_write(chrono_engine_t* engine,
                             const char* metric,
                             const chrono_tag_t* tags,
                             size_t tag_count,
                             int64_t timestamp_ns,
                             double value);

chrono_status_t chrono_flush(chrono_engine_t* engine);
chrono_status_t chrono_compact(chrono_engine_t* engine);

chrono_status_t chrono_query(chrono_engine_t* engine,
                             const char* metric,
                             const chrono_tag_t* tags,
                             size_t tag_count,
                             int64_t start_ts,
                             int64_t end_ts,
                             chrono_agg_t aggregation,
                             int64_t downsample_interval_ns,
                             chrono_query_result_t** out_result);

void chrono_free_query_result(chrono_query_result_t* result);

chrono_status_t chrono_get_stats(chrono_engine_t* engine,
                                 chrono_stats_t* out_stats);

const char* chrono_last_error(chrono_engine_t* engine);

#ifdef __cplusplus
}
#endif

#endif /* CHRONOSTORE_CHRONO_C_H */
