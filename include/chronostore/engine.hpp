#pragma once

#include "chronostore/types.hpp"

#include <filesystem>
#include <memory>
#include <span>

namespace chronostore {

/// Thread-safe embedded time-series & log storage engine backed by WAL, MemTable,
/// Gorilla-compressed `.tsseg` segments, mmap reads, and inverted tag indexing.
class ChronoEngine {
public:
    ChronoEngine();
    ~ChronoEngine();

    ChronoEngine(const ChronoEngine&) = delete;
    ChronoEngine& operator=(const ChronoEngine&) = delete;
    ChronoEngine(ChronoEngine&&) noexcept;
    ChronoEngine& operator=(ChronoEngine&&) noexcept;

    [[nodiscard]] static Result<std::unique_ptr<ChronoEngine>> Open(
        const std::filesystem::path& data_dir,
        const EngineConfig& config = {});

    [[nodiscard]] Result<void> Write(const std::string& metric,
                                     const TagSet& tags,
                                     int64_t timestamp_ns,
                                     double value);

    [[nodiscard]] Result<void> WriteBatch(std::span<const WriteRecord> records);

    [[nodiscard]] Result<void> Flush();
    [[nodiscard]] Result<void> Compact();
    [[nodiscard]] Result<void> SyncWal();

    [[nodiscard]] Result<QueryResult> Query(const QueryRequest& request) const;

    [[nodiscard]] EngineStats Stats() const;
    [[nodiscard]] bool IsOpen() const noexcept;
    void Close();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace chronostore
