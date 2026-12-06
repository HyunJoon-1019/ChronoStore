#pragma once

#include "chronostore/detail/memtable.hpp"
#include "chronostore/detail/mmap_file.hpp"
#include "chronostore/types.hpp"

#include <cstdint>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <vector>

namespace chronostore::detail {

struct SegmentBlockMeta {
    int64_t min_ts = 0;
    int64_t max_ts = 0;
    uint64_t file_offset = 0;
    uint32_t compressed_size = 0;
    uint32_t point_count = 0;
    uint32_t crc32 = 0;
};

struct SegmentSeriesMeta {
    SeriesId id = 0;
    std::string metric;
    TagSet tags;
    int64_t min_ts = 0;
    int64_t max_ts = 0;
    std::vector<SegmentBlockMeta> blocks;
};

struct SegmentHeader {
    static constexpr char kMagic[4] = {'T', 'S', 'G', '1'};
    static constexpr char kFooterMagic[4] = {'1', 'G', 'S', 'T'};
    static constexpr uint32_t kVersion = 1;
    static constexpr size_t kHeaderSize = 48;
    static constexpr size_t kFooterSize = 32;

    uint32_t version = kVersion;
    uint32_t flags = 0;
    uint32_t series_count = 0;
    uint64_t total_points = 0;
    int64_t min_ts = 0;
    int64_t max_ts = 0;
};

struct SegmentWriteStats {
    uint64_t file_bytes = 0;
    uint64_t total_points = 0;
    uint32_t series_count = 0;
    uint32_t block_count = 0;
};

class SegmentWriter {
public:
    [[nodiscard]] static Result<SegmentWriteStats> Write(
        const std::filesystem::path& path,
        MemTable& memtable,
        size_t max_points_per_block = 4096);

    [[nodiscard]] static Result<SegmentWriteStats> WriteSeries(
        const std::filesystem::path& path,
        std::vector<SeriesBuffer>& series_list,
        size_t max_points_per_block = 4096);
};

/// Read-only memory-mapped `.tsseg` segment reader with O(1) footer validation,
/// tag inverted index lookup, and time-range block pruning.
class SegmentReader {
public:
    SegmentReader() = default;

    [[nodiscard]] static Result<SegmentReader> Open(const std::filesystem::path& path);

    [[nodiscard]] const SegmentHeader& Header() const noexcept { return header_; }
    [[nodiscard]] const std::filesystem::path& Path() const noexcept { return path_; }
    [[nodiscard]] uint64_t FileSize() const noexcept { return mmap_.Size(); }
    [[nodiscard]] const std::vector<SegmentSeriesMeta>& AllSeries() const noexcept { return series_; }

    /// Finds matching SeriesIds inside this segment using its Tag Inverted Index.
    [[nodiscard]] std::vector<SeriesId> MatchSeries(const std::string& metric,
                                                    const TagSet& tag_filter) const;

    /// Reads and decompresses points for `series_id` in `[start_ts, end_ts]`.
    [[nodiscard]] Result<void> QuerySeries(SeriesId sid,
                                           int64_t start_ts,
                                           int64_t end_ts,
                                           std::vector<DataPoint>& out_points,
                                           uint64_t* out_blocks_scanned = nullptr) const;

    /// Reads ALL points of a series (used during compaction).
    [[nodiscard]] Result<void> ReadAllSeriesPoints(SeriesId sid,
                                                   std::vector<int64_t>& out_ts,
                                                   std::vector<double>& out_vals) const;

private:
    std::filesystem::path path_;
    MmapFile mmap_;
    SegmentHeader header_;
    std::vector<SegmentSeriesMeta> series_;
    std::unordered_map<SeriesId, size_t> series_lookup_;
    std::unordered_map<std::string, std::vector<SeriesId>> metric_index_;
    std::unordered_map<std::string, std::vector<SeriesId>> tag_index_;
};

} // namespace chronostore::detail
