#pragma once

#include "chronostore/types.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>

namespace chronostore::detail {

/// Cross-platform read-only memory-mapped file (Win32 MapViewOfFile / POSIX mmap).
class MmapFile {
public:
    MmapFile() = default;
    ~MmapFile();

    MmapFile(const MmapFile&) = delete;
    MmapFile& operator=(const MmapFile&) = delete;

    MmapFile(MmapFile&& other) noexcept;
    MmapFile& operator=(MmapFile&& other) noexcept;

    [[nodiscard]] static Result<MmapFile> Open(const std::filesystem::path& path);

    void Close() noexcept;

    [[nodiscard]] const uint8_t* Data() const noexcept { return data_; }
    [[nodiscard]] size_t Size() const noexcept { return size_; }
    [[nodiscard]] bool IsOpen() const noexcept { return is_open_; }

private:
    const uint8_t* data_ = nullptr;
    size_t size_ = 0;
    bool is_open_ = false;

#ifdef _WIN32
    void* file_handle_ = nullptr;    // HANDLE
    void* mapping_handle_ = nullptr; // HANDLE
#else
    int fd_ = -1;
#endif
};

} // namespace chronostore::detail
