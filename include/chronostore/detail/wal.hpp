#pragma once

#include "chronostore/types.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <span>

namespace chronostore::detail {

struct WalReplayStats {
    uint64_t records_recovered = 0;
    uint64_t valid_bytes = 0;
    bool truncated_corrupt_tail = false;
};

/// Append-only Write-Ahead Log with CRC-32 per-record integrity and crash-tail recovery.
class WalWriter {
public:
    static constexpr char kMagic[4] = {'C', 'W', 'A', 'L'};
    static constexpr uint32_t kVersion = 1;
    static constexpr size_t kHeaderSize = 16;

    WalWriter() = default;
    ~WalWriter();

    WalWriter(const WalWriter&) = delete;
    WalWriter& operator=(const WalWriter&) = delete;
    WalWriter(WalWriter&& other) noexcept;
    WalWriter& operator=(WalWriter&& other) noexcept;

    [[nodiscard]] static Result<WalWriter> Open(const std::filesystem::path& path,
                                                bool sync_on_write = false);

    [[nodiscard]] Result<void> Append(const WriteRecord& record);
    [[nodiscard]] Result<void> AppendBatch(std::span<const WriteRecord> records);
    [[nodiscard]] Result<void> Sync();
    [[nodiscard]] Result<void> Reset();
    void Close() noexcept;

    [[nodiscard]] uint64_t BytesWritten() const noexcept { return bytes_written_; }
    [[nodiscard]] const std::filesystem::path& Path() const noexcept { return path_; }

    /// Replays valid records from a WAL file. If a partial or CRC-corrupted tail
    /// record is found (simulating a crash mid-write), truncates the file cleanly
    /// at the last valid record boundary.
    [[nodiscard]] static Result<WalReplayStats> Replay(
        const std::filesystem::path& path,
        const std::function<void(WriteRecord&&)>& on_record);

private:
    std::filesystem::path path_;
    bool sync_on_write_ = false;
    uint64_t bytes_written_ = 0;

#ifdef _WIN32
    void* handle_ = nullptr; // HANDLE
#else
    int fd_ = -1;
#endif

    [[nodiscard]] Result<void> WriteRaw(const uint8_t* data, size_t size);
    [[nodiscard]] Result<void> WriteHeader();
};

} // namespace chronostore::detail
