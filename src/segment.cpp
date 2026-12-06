#include "chronostore/detail/segment.hpp"
#include "chronostore/detail/crc32.hpp"
#include "chronostore/detail/gorilla_codec.hpp"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <limits>
#include <span>

namespace chronostore::detail {

namespace {

inline void PutU16(std::vector<uint8_t>& buf, uint16_t v) {
    buf.push_back(static_cast<uint8_t>(v & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
}

inline void PutU32(std::vector<uint8_t>& buf, uint32_t v) {
    buf.push_back(static_cast<uint8_t>(v & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
}

inline void PutU64(std::vector<uint8_t>& buf, uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        buf.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
    }
}

inline uint16_t GetU16(const uint8_t* p) noexcept {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

inline uint32_t GetU32(const uint8_t* p) noexcept {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

inline uint64_t GetU64(const uint8_t* p) noexcept {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) {
        v |= static_cast<uint64_t>(p[i]) << (i * 8);
    }
    return v;
}

inline std::string TagPairKey(std::string_view k, std::string_view v) {
    std::string out;
    out.reserve(k.size() + v.size() + 2);
    AppendEscaped(out, k);
    out.push_back('=');
    AppendEscaped(out, v);
    return out;
}

void IntersectSortedIds(std::vector<SeriesId>& base, const std::vector<SeriesId>& other) {
    std::vector<SeriesId> out;
    out.reserve((std::min)(base.size(), other.size()));
    std::set_intersection(base.begin(), base.end(), other.begin(), other.end(),
                          std::back_inserter(out));
    base = std::move(out);
}

} // namespace

Result<SegmentWriteStats> SegmentWriter::Write(
    const std::filesystem::path& path,
    MemTable& memtable,
    size_t max_points_per_block) {
    std::vector<SeriesBuffer> list;
    list.reserve(memtable.SeriesCount());
    for (auto& [sid, buf] : memtable.MutableSeries()) {
        if (!buf.timestamps.empty()) {
            list.push_back(std::move(buf));
        }
    }
    return WriteSeries(path, list, max_points_per_block);
}

Result<SegmentWriteStats> SegmentWriter::WriteSeries(
    const std::filesystem::path& path,
    std::vector<SeriesBuffer>& series_list,
    size_t max_points_per_block) {
    if (max_points_per_block == 0) {
        return Result<SegmentWriteStats>::Err(ErrorCode::InvalidArgument, "max_points_per_block must be > 0");
    }

    // Remove empty buffers and sort deterministically by SeriesId
    series_list.erase(
        std::remove_if(series_list.begin(), series_list.end(),
                       [](const SeriesBuffer& s) { return s.timestamps.empty(); }),
        series_list.end());

    if (series_list.empty()) {
        return Result<SegmentWriteStats>::Err(ErrorCode::InvalidArgument, "Cannot write empty segment");
    }

    std::sort(series_list.begin(), series_list.end(),
              [](const SeriesBuffer& a, const SeriesBuffer& b) { return a.id < b.id; });

    std::error_code ec;
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path(), ec);
        if (ec) {
            return Result<SegmentWriteStats>::Err(ErrorCode::IoError, "Failed to create segment dir: " + ec.message());
        }
    }

    std::filesystem::path tmp_path = path;
    tmp_path += ".tmp";
    std::ofstream out(tmp_path, std::ios::binary | std::ios::trunc);
    if (!out) {
        return Result<SegmentWriteStats>::Err(ErrorCode::IoError, "Failed to create segment file: " + tmp_path.string());
    }

    // Reserve header (48 bytes)
    std::vector<uint8_t> header_buf(SegmentHeader::kHeaderSize, 0);
    out.write(reinterpret_cast<const char*>(header_buf.data()), static_cast<std::streamsize>(header_buf.size()));

    uint64_t current_offset = SegmentHeader::kHeaderSize;
    int64_t global_min_ts = (std::numeric_limits<int64_t>::max)();
    int64_t global_max_ts = (std::numeric_limits<int64_t>::min)();
    uint64_t total_points = 0;
    uint32_t total_blocks = 0;

    std::vector<SegmentSeriesMeta> series_meta;
    series_meta.reserve(series_list.size());

    std::unordered_map<std::string, std::vector<SeriesId>> metric_postings;
    std::unordered_map<std::string, std::pair<std::string, std::string>> tag_kv_store;
    std::unordered_map<std::string, std::vector<SeriesId>> tag_postings;

    for (auto& s : series_list) {
        s.EnsureSorted();
        SegmentSeriesMeta meta;
        meta.id = s.id;
        meta.metric = s.metric;
        meta.tags = s.tags;
        meta.min_ts = s.timestamps.front();
        meta.max_ts = s.timestamps.back();

        global_min_ts = (std::min)(global_min_ts, meta.min_ts);
        global_max_ts = (std::max)(global_max_ts, meta.max_ts);
        total_points += s.timestamps.size();

        metric_postings[s.metric].push_back(s.id);
        for (const auto& [k, v] : s.tags) {
            const std::string tk = TagPairKey(k, v);
            tag_kv_store.try_emplace(tk, k, v);
            tag_postings[tk].push_back(s.id);
        }

        const size_t n = s.timestamps.size();
        for (size_t offset = 0; offset < n; offset += max_points_per_block) {
            const size_t chunk_len = (std::min)(max_points_per_block, n - offset);
            const auto encoded = GorillaCodec::Encode(
                std::span<const int64_t>(s.timestamps.data() + offset, chunk_len),
                std::span<const double>(s.values.data() + offset, chunk_len));

            const uint32_t block_crc = Crc32::Compute(encoded.bytes.data(), encoded.bytes.size());
            out.write(reinterpret_cast<const char*>(encoded.bytes.data()),
                      static_cast<std::streamsize>(encoded.bytes.size()));
            if (!out) {
                return Result<SegmentWriteStats>::Err(ErrorCode::IoError, "Failed writing segment block");
            }

            SegmentBlockMeta bm;
            bm.min_ts = encoded.min_ts;
            bm.max_ts = encoded.max_ts;
            bm.file_offset = current_offset;
            bm.compressed_size = static_cast<uint32_t>(encoded.bytes.size());
            bm.point_count = encoded.count;
            bm.crc32 = block_crc;
            meta.blocks.push_back(bm);

            current_offset += encoded.bytes.size();
            ++total_blocks;
        }

        series_meta.push_back(std::move(meta));
    }

    // Serialize Series + Block Sparse Index
    const uint64_t series_index_offset = current_offset;
    std::vector<uint8_t> idx_buf;
    idx_buf.reserve(series_meta.size() * 128);
    PutU32(idx_buf, static_cast<uint32_t>(series_meta.size()));

    for (const auto& sm : series_meta) {
        PutU64(idx_buf, sm.id);
        PutU16(idx_buf, static_cast<uint16_t>(sm.metric.size()));
        idx_buf.insert(idx_buf.end(), sm.metric.begin(), sm.metric.end());
        PutU16(idx_buf, static_cast<uint16_t>(sm.tags.size()));
        for (const auto& [k, v] : sm.tags) {
            PutU16(idx_buf, static_cast<uint16_t>(k.size()));
            idx_buf.insert(idx_buf.end(), k.begin(), k.end());
            PutU16(idx_buf, static_cast<uint16_t>(v.size()));
            idx_buf.insert(idx_buf.end(), v.begin(), v.end());
        }
        PutU64(idx_buf, static_cast<uint64_t>(sm.min_ts));
        PutU64(idx_buf, static_cast<uint64_t>(sm.max_ts));
        PutU32(idx_buf, static_cast<uint32_t>(sm.blocks.size()));
        for (const auto& bm : sm.blocks) {
            PutU64(idx_buf, static_cast<uint64_t>(bm.min_ts));
            PutU64(idx_buf, static_cast<uint64_t>(bm.max_ts));
            PutU64(idx_buf, bm.file_offset);
            PutU32(idx_buf, bm.compressed_size);
            PutU32(idx_buf, bm.point_count);
            PutU32(idx_buf, bm.crc32);
        }
    }

    const uint32_t series_index_crc = Crc32::Compute(idx_buf.data(), idx_buf.size());
    out.write(reinterpret_cast<const char*>(idx_buf.data()), static_cast<std::streamsize>(idx_buf.size()));
    current_offset += idx_buf.size();

    // Serialize Tag Inverted Index
    const uint64_t tag_index_offset = current_offset;
    std::vector<uint8_t> tag_buf;
    tag_buf.reserve(4096);

    PutU32(tag_buf, static_cast<uint32_t>(metric_postings.size()));
    for (auto& [m, ids] : metric_postings) {
        std::sort(ids.begin(), ids.end());
        ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
        PutU16(tag_buf, static_cast<uint16_t>(m.size()));
        tag_buf.insert(tag_buf.end(), m.begin(), m.end());
        PutU32(tag_buf, static_cast<uint32_t>(ids.size()));
        for (SeriesId id : ids) {
            PutU64(tag_buf, id);
        }
    }

    PutU32(tag_buf, static_cast<uint32_t>(tag_postings.size()));
    for (auto& [tk, ids] : tag_postings) {
        std::sort(ids.begin(), ids.end());
        ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
        const auto& [k, v] = tag_kv_store.at(tk);
        PutU16(tag_buf, static_cast<uint16_t>(k.size()));
        tag_buf.insert(tag_buf.end(), k.begin(), k.end());
        PutU16(tag_buf, static_cast<uint16_t>(v.size()));
        tag_buf.insert(tag_buf.end(), v.begin(), v.end());
        PutU32(tag_buf, static_cast<uint32_t>(ids.size()));
        for (SeriesId id : ids) {
            PutU64(tag_buf, id);
        }
    }

    const uint32_t tag_index_crc = Crc32::Compute(tag_buf.data(), tag_buf.size());
    out.write(reinterpret_cast<const char*>(tag_buf.data()), static_cast<std::streamsize>(tag_buf.size()));
    current_offset += tag_buf.size();

    // Serialize Footer (32 bytes)
    std::vector<uint8_t> footer;
    footer.reserve(SegmentHeader::kFooterSize);
    PutU64(footer, series_index_offset);
    PutU64(footer, tag_index_offset);
    PutU32(footer, series_index_crc);
    PutU32(footer, tag_index_crc);
    const uint32_t footer_crc = Crc32::Compute(footer.data(), footer.size());
    PutU32(footer, footer_crc);
    footer.insert(footer.end(), std::begin(SegmentHeader::kFooterMagic), std::end(SegmentHeader::kFooterMagic));

    out.write(reinterpret_cast<const char*>(footer.data()), static_cast<std::streamsize>(footer.size()));
    current_offset += footer.size();

    // Seek back and write final 48-byte Header
    header_buf.clear();
    header_buf.insert(header_buf.end(), std::begin(SegmentHeader::kMagic), std::end(SegmentHeader::kMagic));
    PutU32(header_buf, SegmentHeader::kVersion);
    PutU32(header_buf, 0u); // flags
    PutU32(header_buf, static_cast<uint32_t>(series_meta.size()));
    PutU64(header_buf, total_points);
    PutU64(header_buf, static_cast<uint64_t>(global_min_ts));
    PutU64(header_buf, static_cast<uint64_t>(global_max_ts));
    PutU64(header_buf, 0ULL); // reserved (8 bytes -> total 48 bytes)

    out.seekp(0, std::ios::beg);
    out.write(reinterpret_cast<const char*>(header_buf.data()), static_cast<std::streamsize>(header_buf.size()));
    out.flush();
    if (!out) {
        return Result<SegmentWriteStats>::Err(ErrorCode::IoError, "Failed finalizing segment header");
    }
    out.close();

    std::filesystem::rename(tmp_path, path, ec);
    if (ec) {
        std::filesystem::remove(path, ec);
        ec.clear();
        std::filesystem::rename(tmp_path, path, ec);
        if (ec) {
            return Result<SegmentWriteStats>::Err(ErrorCode::IoError, "Failed renaming segment: " + ec.message());
        }
    }

    SegmentWriteStats stats;
    stats.file_bytes = current_offset;
    stats.total_points = total_points;
    stats.series_count = static_cast<uint32_t>(series_meta.size());
    stats.block_count = total_blocks;
    return Result<SegmentWriteStats>::Ok(stats);
}

Result<SegmentReader> SegmentReader::Open(const std::filesystem::path& path) {
    auto mmap_res = MmapFile::Open(path);
    if (mmap_res.IsError()) {
        return Result<SegmentReader>::Err(mmap_res.Code(), mmap_res.Error());
    }

    SegmentReader reader;
    reader.path_ = path;
    reader.mmap_ = std::move(mmap_res).Value();

    const size_t sz = reader.mmap_.Size();
    const uint8_t* base = reader.mmap_.Data();
    if (sz < SegmentHeader::kHeaderSize + SegmentHeader::kFooterSize) {
        return Result<SegmentReader>::Err(ErrorCode::CorruptedData, "Segment file too small");
    }

    // Validate Header
    if (std::memcmp(base, SegmentHeader::kMagic, 4) != 0) {
        return Result<SegmentReader>::Err(ErrorCode::CorruptedData, "Invalid segment magic");
    }
    reader.header_.version = GetU32(base + 4);
    if (reader.header_.version != SegmentHeader::kVersion) {
        return Result<SegmentReader>::Err(ErrorCode::CorruptedData, "Unsupported segment version");
    }
    reader.header_.flags = GetU32(base + 8);
    reader.header_.series_count = GetU32(base + 12);
    reader.header_.total_points = GetU64(base + 16);
    reader.header_.min_ts = static_cast<int64_t>(GetU64(base + 24));
    reader.header_.max_ts = static_cast<int64_t>(GetU64(base + 32));

    // Validate Footer
    const uint8_t* ftr = base + (sz - SegmentHeader::kFooterSize);
    if (std::memcmp(ftr + 28, SegmentHeader::kFooterMagic, 4) != 0) {
        return Result<SegmentReader>::Err(ErrorCode::CorruptedData, "Invalid segment footer magic");
    }
    const uint32_t expected_ftr_crc = GetU32(ftr + 24);
    const uint32_t actual_ftr_crc = Crc32::Compute(ftr, 24);
    if (actual_ftr_crc != expected_ftr_crc) {
        return Result<SegmentReader>::Err(ErrorCode::CorruptedData, "Segment footer CRC mismatch");
    }

    const uint64_t series_idx_off = GetU64(ftr);
    const uint64_t tag_idx_off = GetU64(ftr + 8);
    const uint32_t expected_series_crc = GetU32(ftr + 16);
    const uint32_t expected_tag_crc = GetU32(ftr + 20);
    const uint64_t footer_off = sz - SegmentHeader::kFooterSize;

    if (series_idx_off < SegmentHeader::kHeaderSize ||
        series_idx_off >= tag_idx_off ||
        tag_idx_off > footer_off) {
        return Result<SegmentReader>::Err(ErrorCode::CorruptedData, "Invalid segment index offsets");
    }

    const size_t series_idx_len = static_cast<size_t>(tag_idx_off - series_idx_off);
    const size_t tag_idx_len = static_cast<size_t>(footer_off - tag_idx_off);

    if (Crc32::Compute(base + series_idx_off, series_idx_len) != expected_series_crc) {
        return Result<SegmentReader>::Err(ErrorCode::CorruptedData, "Segment series index CRC mismatch");
    }
    if (Crc32::Compute(base + tag_idx_off, tag_idx_len) != expected_tag_crc) {
        return Result<SegmentReader>::Err(ErrorCode::CorruptedData, "Segment tag index CRC mismatch");
    }

    // Parse Series + Block Index
    {
        const uint8_t* p = base + series_idx_off;
        size_t pos = 0;
        if (pos + 4 > series_idx_len) {
            return Result<SegmentReader>::Err(ErrorCode::CorruptedData, "Truncated series index");
        }
        const uint32_t count = GetU32(p + pos);
        pos += 4;
        reader.series_.reserve(count);

        for (uint32_t i = 0; i < count; ++i) {
            if (pos + 10 > series_idx_len) {
                return Result<SegmentReader>::Err(ErrorCode::CorruptedData, "Truncated series entry");
            }
            SegmentSeriesMeta sm;
            sm.id = GetU64(p + pos);
            pos += 8;
            const uint16_t m_len = GetU16(p + pos);
            pos += 2;
            if (pos + m_len + 2 > series_idx_len) {
                return Result<SegmentReader>::Err(ErrorCode::CorruptedData, "Truncated metric name");
            }
            sm.metric.assign(reinterpret_cast<const char*>(p + pos), m_len);
            pos += m_len;

            const uint16_t t_cnt = GetU16(p + pos);
            pos += 2;
            for (uint16_t t = 0; t < t_cnt; ++t) {
                if (pos + 2 > series_idx_len) return Result<SegmentReader>::Err(ErrorCode::CorruptedData, "Truncated tag key");
                const uint16_t k_len = GetU16(p + pos);
                pos += 2;
                if (pos + k_len + 2 > series_idx_len) return Result<SegmentReader>::Err(ErrorCode::CorruptedData, "Truncated tag val");
                std::string k(reinterpret_cast<const char*>(p + pos), k_len);
                pos += k_len;
                const uint16_t v_len = GetU16(p + pos);
                pos += 2;
                if (pos + v_len > series_idx_len) return Result<SegmentReader>::Err(ErrorCode::CorruptedData, "Truncated tag val bytes");
                std::string v(reinterpret_cast<const char*>(p + pos), v_len);
                pos += v_len;
                sm.tags.emplace(std::move(k), std::move(v));
            }

            if (pos + 20 > series_idx_len) {
                return Result<SegmentReader>::Err(ErrorCode::CorruptedData, "Truncated series timestamps");
            }
            sm.min_ts = static_cast<int64_t>(GetU64(p + pos));
            pos += 8;
            sm.max_ts = static_cast<int64_t>(GetU64(p + pos));
            pos += 8;
            const uint32_t b_cnt = GetU32(p + pos);
            pos += 4;
            if (pos + static_cast<size_t>(b_cnt) * 36 > series_idx_len) {
                return Result<SegmentReader>::Err(ErrorCode::CorruptedData, "Truncated block entries");
            }

            sm.blocks.reserve(b_cnt);
            for (uint32_t b = 0; b < b_cnt; ++b) {
                SegmentBlockMeta bm;
                bm.min_ts = static_cast<int64_t>(GetU64(p + pos));
                pos += 8;
                bm.max_ts = static_cast<int64_t>(GetU64(p + pos));
                pos += 8;
                bm.file_offset = GetU64(p + pos);
                pos += 8;
                bm.compressed_size = GetU32(p + pos);
                pos += 4;
                bm.point_count = GetU32(p + pos);
                pos += 4;
                bm.crc32 = GetU32(p + pos);
                pos += 4;

                if (bm.file_offset < SegmentHeader::kHeaderSize ||
                    bm.file_offset + bm.compressed_size > series_idx_off) {
                    return Result<SegmentReader>::Err(ErrorCode::CorruptedData, "Block offset out of bounds");
                }
                sm.blocks.push_back(bm);
            }

            reader.series_lookup_.emplace(sm.id, reader.series_.size());
            reader.series_.push_back(std::move(sm));
        }
    }

    // Parse Tag Inverted Index
    {
        const uint8_t* p = base + tag_idx_off;
        size_t pos = 0;
        if (pos + 4 > tag_idx_len) {
            return Result<SegmentReader>::Err(ErrorCode::CorruptedData, "Truncated tag index");
        }
        const uint32_t m_cnt = GetU32(p + pos);
        pos += 4;
        for (uint32_t i = 0; i < m_cnt; ++i) {
            if (pos + 2 > tag_idx_len) return Result<SegmentReader>::Err(ErrorCode::CorruptedData, "Truncated metric entry");
            const uint16_t m_len = GetU16(p + pos);
            pos += 2;
            if (pos + m_len + 4 > tag_idx_len) return Result<SegmentReader>::Err(ErrorCode::CorruptedData, "Truncated metric postings");
            std::string m(reinterpret_cast<const char*>(p + pos), m_len);
            pos += m_len;
            const uint32_t id_cnt = GetU32(p + pos);
            pos += 4;
            if (pos + static_cast<size_t>(id_cnt) * 8 > tag_idx_len) return Result<SegmentReader>::Err(ErrorCode::CorruptedData, "Truncated metric ids");
            std::vector<SeriesId> ids(id_cnt);
            for (uint32_t j = 0; j < id_cnt; ++j) {
                ids[j] = GetU64(p + pos);
                pos += 8;
            }
            reader.metric_index_.emplace(std::move(m), std::move(ids));
        }

        if (pos + 4 > tag_idx_len) {
            return Result<SegmentReader>::Err(ErrorCode::CorruptedData, "Truncated tag pair count");
        }
        const uint32_t tp_cnt = GetU32(p + pos);
        pos += 4;
        for (uint32_t i = 0; i < tp_cnt; ++i) {
            if (pos + 2 > tag_idx_len) return Result<SegmentReader>::Err(ErrorCode::CorruptedData, "Truncated tag pair key");
            const uint16_t k_len = GetU16(p + pos);
            pos += 2;
            if (pos + k_len + 2 > tag_idx_len) return Result<SegmentReader>::Err(ErrorCode::CorruptedData, "Truncated tag pair val");
            std::string k(reinterpret_cast<const char*>(p + pos), k_len);
            pos += k_len;
            const uint16_t v_len = GetU16(p + pos);
            pos += 2;
            if (pos + v_len + 4 > tag_idx_len) return Result<SegmentReader>::Err(ErrorCode::CorruptedData, "Truncated tag pair ids");
            std::string v(reinterpret_cast<const char*>(p + pos), v_len);
            pos += v_len;
            const uint32_t id_cnt = GetU32(p + pos);
            pos += 4;
            if (pos + static_cast<size_t>(id_cnt) * 8 > tag_idx_len) return Result<SegmentReader>::Err(ErrorCode::CorruptedData, "Truncated tag pair postings");
            std::vector<SeriesId> ids(id_cnt);
            for (uint32_t j = 0; j < id_cnt; ++j) {
                ids[j] = GetU64(p + pos);
                pos += 8;
            }
            reader.tag_index_.emplace(TagPairKey(k, v), std::move(ids));
        }
    }

    return Result<SegmentReader>::Ok(std::move(reader));
}

std::vector<SeriesId> SegmentReader::MatchSeries(const std::string& metric,
                                                 const TagSet& tag_filter) const {
    auto m_it = metric_index_.find(metric);
    if (m_it == metric_index_.end()) {
        return {};
    }
    std::vector<SeriesId> result = m_it->second;
    for (const auto& [k, v] : tag_filter) {
        auto t_it = tag_index_.find(TagPairKey(k, v));
        if (t_it == tag_index_.end()) {
            return {};
        }
        IntersectSortedIds(result, t_it->second);
        if (result.empty()) {
            return {};
        }
    }
    return result;
}

Result<void> SegmentReader::QuerySeries(SeriesId sid,
                                        int64_t start_ts,
                                        int64_t end_ts,
                                        std::vector<DataPoint>& out_points,
                                        uint64_t* out_blocks_scanned) const {
    auto it = series_lookup_.find(sid);
    if (it == series_lookup_.end()) {
        return Result<void>::Ok();
    }
    const auto& meta = series_[it->second];
    if (meta.max_ts < start_ts || meta.min_ts > end_ts) {
        return Result<void>::Ok();
    }

    const uint8_t* base = mmap_.Data();
    std::vector<int64_t> dec_ts;
    std::vector<double> dec_vals;

    for (const auto& blk : meta.blocks) {
        if (blk.max_ts < start_ts) {
            continue;
        }
        if (blk.min_ts > end_ts) {
            break; // Blocks within a series are sorted chronologically
        }

        if (out_blocks_scanned) {
            *out_blocks_scanned += 1;
        }

        const uint8_t* ptr = base + blk.file_offset;
        if (Crc32::Compute(ptr, blk.compressed_size) != blk.crc32) {
            return Result<void>::Err(ErrorCode::CorruptedData, "Segment data block CRC mismatch");
        }
        if (!GorillaCodec::Decode(ptr, blk.compressed_size, blk.point_count, dec_ts, dec_vals)) {
            return Result<void>::Err(ErrorCode::CorruptedData, "Failed decoding Gorilla block");
        }

        if (blk.min_ts >= start_ts && blk.max_ts <= end_ts) {
            out_points.reserve(out_points.size() + dec_ts.size());
            for (size_t i = 0; i < dec_ts.size(); ++i) {
                out_points.push_back(DataPoint{dec_ts[i], dec_vals[i]});
            }
        } else {
            auto lo = std::lower_bound(dec_ts.begin(), dec_ts.end(), start_ts);
            auto hi = std::upper_bound(dec_ts.begin(), dec_ts.end(), end_ts);
            const size_t s_idx = static_cast<size_t>(lo - dec_ts.begin());
            const size_t e_idx = static_cast<size_t>(hi - dec_ts.begin());
            out_points.reserve(out_points.size() + (e_idx - s_idx));
            for (size_t i = s_idx; i < e_idx; ++i) {
                out_points.push_back(DataPoint{dec_ts[i], dec_vals[i]});
            }
        }
    }
    return Result<void>::Ok();
}

Result<void> SegmentReader::ReadAllSeriesPoints(SeriesId sid,
                                                std::vector<int64_t>& out_ts,
                                                std::vector<double>& out_vals) const {
    out_ts.clear();
    out_vals.clear();
    auto it = series_lookup_.find(sid);
    if (it == series_lookup_.end()) {
        return Result<void>::Ok();
    }
    const auto& meta = series_[it->second];
    const uint8_t* base = mmap_.Data();
    std::vector<int64_t> dec_ts;
    std::vector<double> dec_vals;

    for (const auto& blk : meta.blocks) {
        const uint8_t* ptr = base + blk.file_offset;
        if (Crc32::Compute(ptr, blk.compressed_size) != blk.crc32) {
            return Result<void>::Err(ErrorCode::CorruptedData, "Segment data block CRC mismatch");
        }
        if (!GorillaCodec::Decode(ptr, blk.compressed_size, blk.point_count, dec_ts, dec_vals)) {
            return Result<void>::Err(ErrorCode::CorruptedData, "Failed decoding Gorilla block");
        }
        out_ts.insert(out_ts.end(), dec_ts.begin(), dec_ts.end());
        out_vals.insert(out_vals.end(), dec_vals.begin(), dec_vals.end());
    }
    return Result<void>::Ok();
}

} // namespace chronostore::detail
