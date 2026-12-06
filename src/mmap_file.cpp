#include "chronostore/detail/mmap_file.hpp"

#include <utility>

#ifdef _WIN32
#include <Windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace chronostore::detail {

MmapFile::~MmapFile() {
    Close();
}

MmapFile::MmapFile(MmapFile&& other) noexcept
    : data_(std::exchange(other.data_, nullptr))
    , size_(std::exchange(other.size_, 0))
    , is_open_(std::exchange(other.is_open_, false))
#ifdef _WIN32
    , file_handle_(std::exchange(other.file_handle_, nullptr))
    , mapping_handle_(std::exchange(other.mapping_handle_, nullptr))
#else
    , fd_(std::exchange(other.fd_, -1))
#endif
{}

MmapFile& MmapFile::operator=(MmapFile&& other) noexcept {
    if (this != &other) {
        Close();
        data_ = std::exchange(other.data_, nullptr);
        size_ = std::exchange(other.size_, 0);
        is_open_ = std::exchange(other.is_open_, false);
#ifdef _WIN32
        file_handle_ = std::exchange(other.file_handle_, nullptr);
        mapping_handle_ = std::exchange(other.mapping_handle_, nullptr);
#else
        fd_ = std::exchange(other.fd_, -1);
#endif
    }
    return *this;
}

void MmapFile::Close() noexcept {
#ifdef _WIN32
    if (data_ != nullptr) {
        UnmapViewOfFile(data_);
        data_ = nullptr;
    }
    if (mapping_handle_ != nullptr) {
        CloseHandle(static_cast<HANDLE>(mapping_handle_));
        mapping_handle_ = nullptr;
    }
    if (file_handle_ != nullptr) {
        CloseHandle(static_cast<HANDLE>(file_handle_));
        file_handle_ = nullptr;
    }
#else
    if (data_ != nullptr && size_ > 0) {
        munmap(const_cast<uint8_t*>(data_), size_);
        data_ = nullptr;
    }
    if (fd_ >= 0) {
        close(fd_);
        fd_ = -1;
    }
#endif
    size_ = 0;
    is_open_ = false;
}

Result<MmapFile> MmapFile::Open(const std::filesystem::path& path) {
    MmapFile mf;
#ifdef _WIN32
    HANDLE hFile = CreateFileW(
        path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        return Result<MmapFile>::Err(ErrorCode::IoError, "Failed to open file for mmap: " + path.string());
    }

    LARGE_INTEGER file_size{};
    if (!GetFileSizeEx(hFile, &file_size)) {
        CloseHandle(hFile);
        return Result<MmapFile>::Err(ErrorCode::IoError, "GetFileSizeEx failed: " + path.string());
    }

    if (file_size.QuadPart == 0) {
        mf.file_handle_ = hFile;
        mf.size_ = 0;
        mf.is_open_ = true;
        return Result<MmapFile>::Ok(std::move(mf));
    }

    HANDLE hMap = CreateFileMappingW(hFile, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (hMap == nullptr) {
        CloseHandle(hFile);
        return Result<MmapFile>::Err(ErrorCode::IoError, "CreateFileMappingW failed: " + path.string());
    }

    void* view = MapViewOfFile(hMap, FILE_MAP_READ, 0, 0, 0);
    if (view == nullptr) {
        CloseHandle(hMap);
        CloseHandle(hFile);
        return Result<MmapFile>::Err(ErrorCode::IoError, "MapViewOfFile failed: " + path.string());
    }

    mf.file_handle_ = hFile;
    mf.mapping_handle_ = hMap;
    mf.data_ = static_cast<const uint8_t*>(view);
    mf.size_ = static_cast<size_t>(file_size.QuadPart);
    mf.is_open_ = true;
    return Result<MmapFile>::Ok(std::move(mf));
#else
    const int fd = open(path.c_str(), O_RDONLY);
    if (fd < 0) {
        return Result<MmapFile>::Err(ErrorCode::IoError, "Failed to open file for mmap: " + path.string());
    }

    struct stat st{};
    if (fstat(fd, &st) != 0) {
        close(fd);
        return Result<MmapFile>::Err(ErrorCode::IoError, "fstat failed: " + path.string());
    }

    if (st.st_size == 0) {
        mf.fd_ = fd;
        mf.size_ = 0;
        mf.is_open_ = true;
        return Result<MmapFile>::Ok(std::move(mf));
    }

    void* view = mmap(nullptr, static_cast<size_t>(st.st_size), PROT_READ, MAP_PRIVATE, fd, 0);
    if (view == MAP_FAILED) {
        close(fd);
        return Result<MmapFile>::Err(ErrorCode::IoError, "mmap failed: " + path.string());
    }

    mf.fd_ = fd;
    mf.data_ = static_cast<const uint8_t*>(view);
    mf.size_ = static_cast<size_t>(st.st_size);
    mf.is_open_ = true;
    return Result<MmapFile>::Ok(std::move(mf));
#endif
}

} // namespace chronostore::detail
