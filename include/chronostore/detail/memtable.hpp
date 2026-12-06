#pragma once

#include "chronostore/types.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <numeric>
#include <string>
#include <unordered_map>
#include <vector>

namespace chronostore::detail {

struct SeriesBuffer {
    SeriesId id = 0;
    std::string canonical_key;
    std::string metric;
    TagSet tags;
    std::vector<int64_t> timestamps;
    std::vector<double> values;
    bool sorted = true;

    void Append(int64_t ts, double val) {
        if (!timestamps.empty() && ts < timestamps.back()) {
            sorted = false;
        }
        timestamps.push_back(ts);
        values.push_back(val);
    }

    void EnsureSorted() {
        if (sorted || timestamps.size() <= 1) {
            sorted = true;
            return;
        }
        std::vector<size_t> idx(timestamps.size());
        std::iota(idx.begin(), idx.end(), 0);
        std::stable_sort(idx.begin(), idx.end(), [&](size_t a, size_t b) {
            return timestamps[a] < timestamps[b];
        });

        std::vector<int64_t> sorted_ts;
        std::vector<double> sorted_vals;
        sorted_ts.reserve(timestamps.size());
        sorted_vals.reserve(values.size());
        for (size_t i : idx) {
            sorted_ts.push_back(timestamps[i]);
            sorted_vals.push_back(values[i]);
        }
        timestamps = std::move(sorted_ts);
        values = std::move(sorted_vals);
        sorted = true;
    }

    [[nodiscard]] int64_t MinTs() const noexcept {
        if (timestamps.empty()) return (std::numeric_limits<int64_t>::max)();
        if (sorted) return timestamps.front();
        return *std::min_element(timestamps.begin(), timestamps.end());
    }

    [[nodiscard]] int64_t MaxTs() const noexcept {
        if (timestamps.empty()) return (std::numeric_limits<int64_t>::min)();
        if (sorted) return timestamps.back();
        return *std::max_element(timestamps.begin(), timestamps.end());
    }
};

/// Active in-memory buffer of recent time-series writes prior to segment flush.
class MemTable {
public:
    MemTable() = default;

    SeriesId Append(const WriteRecord& rec, bool* is_new_series = nullptr) {
        const SeriesId sid = StreamHashSeriesKey(rec.metric, rec.tags);

        auto it = series_.find(sid);
        if (it == series_.end()) {
            std::string canonical = CanonicalSeriesKey(rec.metric, rec.tags);
            SeriesBuffer buf;
            buf.id = sid;
            buf.canonical_key = std::move(canonical);
            buf.metric = rec.metric;
            buf.tags = rec.tags;
            buf.Append(rec.timestamp_ns, rec.value);
            approx_bytes_ += buf.canonical_key.size() + sizeof(SeriesBuffer) + 16;
            series_.emplace(sid, std::move(buf));
            if (is_new_series) *is_new_series = true;
        } else {
            it->second.Append(rec.timestamp_ns, rec.value);
            approx_bytes_ += 16;
            if (is_new_series) *is_new_series = false;
        }
        ++total_points_;
        return sid;
    }

    [[nodiscard]] const SeriesBuffer* FindSeries(SeriesId sid) const noexcept {
        auto it = series_.find(sid);
        return (it != series_.end()) ? &it->second : nullptr;
    }

    void QuerySeries(SeriesId sid,
                     int64_t start_ts,
                     int64_t end_ts,
                     std::vector<DataPoint>& out_points) const {
        const auto* buf = FindSeries(sid);
        if (!buf || buf->timestamps.empty()) {
            return;
        }
        if (buf->sorted) {
            auto lo = std::lower_bound(buf->timestamps.begin(), buf->timestamps.end(), start_ts);
            auto hi = std::upper_bound(buf->timestamps.begin(), buf->timestamps.end(), end_ts);
            const size_t start_idx = static_cast<size_t>(lo - buf->timestamps.begin());
            const size_t end_idx = static_cast<size_t>(hi - buf->timestamps.begin());
            for (size_t i = start_idx; i < end_idx; ++i) {
                out_points.push_back(DataPoint{buf->timestamps[i], buf->values[i]});
            }
        } else {
            for (size_t i = 0; i < buf->timestamps.size(); ++i) {
                const int64_t ts = buf->timestamps[i];
                if (ts >= start_ts && ts <= end_ts) {
                    out_points.push_back(DataPoint{ts, buf->values[i]});
                }
            }
        }
    }

    [[nodiscard]] size_t TotalPoints() const noexcept { return total_points_; }
    [[nodiscard]] size_t ApproxBytes() const noexcept { return approx_bytes_; }
    [[nodiscard]] size_t SeriesCount() const noexcept { return series_.size(); }
    [[nodiscard]] bool Empty() const noexcept { return total_points_ == 0; }

    std::unordered_map<SeriesId, SeriesBuffer>& MutableSeries() noexcept { return series_; }
    const std::unordered_map<SeriesId, SeriesBuffer>& Series() const noexcept { return series_; }

    void Clear() noexcept {
        series_.clear();
        total_points_ = 0;
        approx_bytes_ = 0;
    }

private:
    std::unordered_map<SeriesId, SeriesBuffer> series_;
    size_t total_points_ = 0;
    size_t approx_bytes_ = 0;
};

} // namespace chronostore::detail
