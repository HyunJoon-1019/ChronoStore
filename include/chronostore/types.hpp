#pragma once

#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace chronostore {

inline constexpr uint32_t kVersionMajor = 0;
inline constexpr uint32_t kVersionMinor = 1;
inline constexpr uint32_t kVersionPatch = 0;

enum class ErrorCode : int32_t {
    Ok = 0,
    InvalidArgument = 1,
    IoError = 2,
    CorruptedData = 3,
    NotFound = 4,
    AlreadyExists = 5,
    OutOfOrderTimestamp = 6,
    Closed = 7,
    InternalError = 8
};

template <typename T>
class Result {
public:
    static Result Ok(T value) { return Result(std::move(value)); }
    static Result Err(ErrorCode code, std::string message) {
        return Result(code, std::move(message));
    }

    [[nodiscard]] bool IsOk() const noexcept { return code_ == ErrorCode::Ok; }
    [[nodiscard]] bool IsError() const noexcept { return code_ != ErrorCode::Ok; }
    [[nodiscard]] ErrorCode Code() const noexcept { return code_; }
    [[nodiscard]] const std::string& Error() const noexcept { return error_; }

    [[nodiscard]] const T& Value() const& { return *value_; }
    [[nodiscard]] T& Value() & { return *value_; }
    [[nodiscard]] T&& Value() && { return std::move(*value_); }

    [[nodiscard]] T ValueOr(T fallback) const {
        return IsOk() ? *value_ : std::move(fallback);
    }

private:
    explicit Result(T value)
        : code_(ErrorCode::Ok), value_(std::move(value)) {}

    Result(ErrorCode code, std::string message)
        : code_(code), error_(std::move(message)) {}

    ErrorCode code_ = ErrorCode::InternalError;
    std::optional<T> value_;
    std::string error_;
};

template <>
class Result<void> {
public:
    static Result Ok() { return Result(); }
    static Result Err(ErrorCode code, std::string message) {
        return Result(code, std::move(message));
    }

    [[nodiscard]] bool IsOk() const noexcept { return code_ == ErrorCode::Ok; }
    [[nodiscard]] bool IsError() const noexcept { return code_ != ErrorCode::Ok; }
    [[nodiscard]] ErrorCode Code() const noexcept { return code_; }
    [[nodiscard]] const std::string& Error() const noexcept { return error_; }

private:
    Result() = default;
    Result(ErrorCode code, std::string message)
        : code_(code), error_(std::move(message)) {}

    ErrorCode code_ = ErrorCode::Ok;
    std::string error_;
};

using TagSet = std::map<std::string, std::string>;
using SeriesId = uint64_t;

struct DataPoint {
    int64_t timestamp_ns = 0;
    double value = 0.0;
};

struct WriteRecord {
    std::string metric;
    TagSet tags;
    int64_t timestamp_ns = 0;
    double value = 0.0;
};

enum class AggregationType : uint8_t {
    Raw = 0,
    Avg = 1,
    Min = 2,
    Max = 3,
    Sum = 4,
    Count = 5,
    P99 = 6
};

struct QueryRequest {
    std::string metric;
    TagSet tag_filter;
    int64_t start_ts = (std::numeric_limits<int64_t>::min)();
    int64_t end_ts = (std::numeric_limits<int64_t>::max)();
    AggregationType aggregation = AggregationType::Raw;
    int64_t downsample_interval_ns = 0;
};

struct SeriesData {
    std::string metric;
    TagSet tags;
    std::vector<DataPoint> points;
};

struct QueryResult {
    std::vector<SeriesData> series;
    uint64_t scanned_segments = 0;
    uint64_t scanned_blocks = 0;
    uint64_t scanned_points = 0;
};

struct EngineConfig {
    size_t memtable_max_points = 65536;
    size_t memtable_max_bytes = 4 * 1024 * 1024;
    size_t max_points_per_block = 4096;
    bool sync_wal_on_write = false;
    bool auto_flush = true;
};

struct EngineStats {
    uint64_t total_points_written = 0;
    uint64_t memtable_points = 0;
    uint64_t segment_count = 0;
    uint64_t segment_points = 0;
    uint64_t segment_compressed_bytes = 0;
    uint64_t segment_raw_bytes = 0;
    uint64_t wal_bytes = 0;
    uint64_t series_count = 0;

    [[nodiscard]] double CompressionRatio() const noexcept {
        if (segment_compressed_bytes == 0) {
            return 0.0;
        }
        return static_cast<double>(segment_raw_bytes) /
               static_cast<double>(segment_compressed_bytes);
    }
};

namespace detail {

inline void AppendEscaped(std::string& out, std::string_view sv) {
    for (char c : sv) {
        if (c == '\\' || c == '|' || c == ',' || c == '=') {
            out.push_back('\\');
        }
        out.push_back(c);
    }
}

/// Builds an unambiguous canonical key string for `(metric, tags)`.
[[nodiscard]] inline std::string CanonicalSeriesKey(std::string_view metric,
                                                      const TagSet& tags) {
    std::string out;
    out.reserve(metric.size() + tags.size() * 24 + 4);
    AppendEscaped(out, metric);
    out.push_back('|');
    bool first = true;
    for (const auto& [k, v] : tags) {
        if (!first) {
            out.push_back(',');
        }
        first = false;
        AppendEscaped(out, k);
        out.push_back('=');
        AppendEscaped(out, v);
    }
    return out;
}

/// 64-bit FNV-1a hash for deterministic SeriesId generation (combined with key equality check).
[[nodiscard]] inline uint64_t HashSeriesKey(std::string_view key) noexcept {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : key) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

/// Zero-allocation streaming FNV-1a hash matching `HashSeriesKey(CanonicalSeriesKey(metric, tags))`.
[[nodiscard]] inline uint64_t StreamHashSeriesKey(std::string_view metric,
                                                  const TagSet& tags) noexcept {
    uint64_t h = 14695981039346656037ULL;
    auto feed_byte = [&](unsigned char c) noexcept {
        h ^= c;
        h *= 1099511628211ULL;
    };
    auto feed_escaped = [&](std::string_view sv) noexcept {
        for (unsigned char c : sv) {
            if (c == '\\' || c == '|' || c == ',' || c == '=') {
                feed_byte('\\');
            }
            feed_byte(c);
        }
    };
    feed_escaped(metric);
    feed_byte('|');
    bool first = true;
    for (const auto& [k, v] : tags) {
        if (!first) feed_byte(',');
        first = false;
        feed_escaped(k);
        feed_byte('=');
        feed_escaped(v);
    }
    return h;
}

} // namespace detail

} // namespace chronostore
