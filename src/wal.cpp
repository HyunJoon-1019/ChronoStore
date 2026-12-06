#include "chronostore/detail/wal.hpp"
#include "chronostore/detail/crc32.hpp"

#include <bit>
#include <cstring>
#include <fstream>
#include <limits>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <Windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace chronostore::detail {

namespace {

inline void AppendU16(std::vector<uint8_t>& buf, uint16_t v) {
    buf.push_back(static_cast<uint8_t>(v & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
}

inline void AppendU32(std::vector<uint8_t>& buf, uint32_t v) {
    buf.push_back(static_cast<uint8_t>(v & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
}

inline void AppendU64(std::vector<uint8_t>& buf, uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        buf.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
    }
}

inline uint16_t ReadU16(const uint8_t* p) noexcept {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

inline uint32_t ReadU32(const uint8_t* p) noexcept {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

inline uint64_t ReadU64(const uint8_t* p) noexcept {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) {
        v |= static_cast<uint64_t>(p[i]) << (i * 8);
    }
    return v;
}

inline size_t ComputeRecordPayloadSize(const WriteRecord& rec, std::string& err) {
    if (rec.metric.empty() || rec.metric.size() > (std::numeric_limits<uint16_t>::max)()) {
        err = "Invalid metric length";
        return 0;
    }
    if (rec.tags.size() > (std::numeric_limits<uint16_t>::max)()) {
        err = "Too many tags";
        return 0;
    }

    size_t payload_size = 8 + 8 + 2 + rec.metric.size() + 2;
    for (const auto& [k, v] : rec.tags) {
        if (k.size() > (std::numeric_limits<uint16_t>::max)() ||
            v.size() > (std::numeric_limits<uint16_t>::max)()) {
            err = "Tag key/value exceeds 65535 bytes";
            return 0;
        }
        payload_size += 4 + k.size() + v.size();
    }

    if (payload_size > 64u * 1024u * 1024u) {
        err = "WAL record exceeds max frame size";
        return 0;
    }
    return payload_size;
}

bool EncodeRecordFrame(const WriteRecord& rec, std::vector<uint8_t>& out, std::string& err) {
    const size_t payload_size = ComputeRecordPayloadSize(rec, err);
    if (payload_size == 0) {
        return false;
    }

    AppendU32(out, static_cast<uint32_t>(payload_size));
    const size_t crc_offset = out.size();
    AppendU32(out, 0u); // placeholder

    const size_t payload_start = out.size();
    AppendU64(out, static_cast<uint64_t>(rec.timestamp_ns));
    AppendU64(out, std::bit_cast<uint64_t>(rec.value));
    AppendU16(out, static_cast<uint16_t>(rec.metric.size()));
    out.insert(out.end(), rec.metric.begin(), rec.metric.end());
    AppendU16(out, static_cast<uint16_t>(rec.tags.size()));
    for (const auto& [k, v] : rec.tags) {
        AppendU16(out, static_cast<uint16_t>(k.size()));
        out.insert(out.end(), k.begin(), k.end());
        AppendU16(out, static_cast<uint16_t>(v.size()));
        out.insert(out.end(), v.begin(), v.end());
    }

    const uint32_t crc = Crc32::Compute(out.data() + payload_start, payload_size);
    out[crc_offset + 0] = static_cast<uint8_t>(crc & 0xFFu);
    out[crc_offset + 1] = static_cast<uint8_t>((crc >> 8) & 0xFFu);
    out[crc_offset + 2] = static_cast<uint8_t>((crc >> 16) & 0xFFu);
    out[crc_offset + 3] = static_cast<uint8_t>((crc >> 24) & 0xFFu);
    return true;
}

bool DecodePayload(const uint8_t* p, size_t len, WriteRecord& out) {
    if (len < 20) {
        return false;
    }
    size_t pos = 0;
    out.timestamp_ns = static_cast<int64_t>(ReadU64(p + pos));
    pos += 8;
    out.value = std::bit_cast<double>(ReadU64(p + pos));
    pos += 8;

    const uint16_t metric_len = ReadU16(p + pos);
    pos += 2;
    if (metric_len == 0 || pos + metric_len + 2 > len) {
        return false;
    }
    out.metric.assign(reinterpret_cast<const char*>(p + pos), metric_len);
    pos += metric_len;

    const uint16_t tag_count = ReadU16(p + pos);
    pos += 2;
    out.tags.clear();
    for (uint16_t i = 0; i < tag_count; ++i) {
        if (pos + 2 > len) return false;
        const uint16_t k_len = ReadU16(p + pos);
        pos += 2;
        if (pos + k_len + 2 > len) return false;
        std::string key(reinterpret_cast<const char*>(p + pos), k_len);
        pos += k_len;

        const uint16_t v_len = ReadU16(p + pos);
        pos += 2;
        if (pos + v_len > len) return false;
        std::string val(reinterpret_cast<const char*>(p + pos), v_len);
        pos += v_len;

        out.tags.emplace(std::move(key), std::move(val));
    }

    return pos == len;
}

} // namespace

WalWriter::~WalWriter() {
    Close();
}

WalWriter::WalWriter(WalWriter&& other) noexcept
    : path_(std::move(other.path_))
    , sync_on_write_(other.sync_on_write_)
    , bytes_written_(std::exchange(other.bytes_written_, 0))
#ifdef _WIN32
    , handle_(std::exchange(other.handle_, nullptr))
#else
    , fd_(std::exchange(other.fd_, -1))
#endif
{}

WalWriter& WalWriter::operator=(WalWriter&& other) noexcept {
    if (this != &other) {
        Close();
        path_ = std::move(other.path_);
        sync_on_write_ = other.sync_on_write_;
        bytes_written_ = std::exchange(other.bytes_written_, 0);
#ifdef _WIN32
        handle_ = std::exchange(other.handle_, nullptr);
#else
        fd_ = std::exchange(other.fd_, -1);
#endif
    }
    return *this;
}

void WalWriter::Close() noexcept {
#ifdef _WIN32
    if (handle_ != nullptr) {
        CloseHandle(static_cast<HANDLE>(handle_));
        handle_ = nullptr;
    }
#else
    if (fd_ >= 0) {
        close(fd_);
        fd_ = -1;
    }
#endif
}

Result<WalWriter> WalWriter::Open(const std::filesystem::path& path, bool sync_on_write) {
    std::error_code ec;
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path(), ec);
        if (ec) {
            return Result<WalWriter>::Err(ErrorCode::IoError, "Failed to create WAL directory: " + ec.message());
        }
    }

    WalWriter w;
    w.path_ = path;
    w.sync_on_write_ = sync_on_write;

#ifdef _WIN32
    HANDLE h = CreateFileW(
        path.c_str(),
        GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ,
        nullptr,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return Result<WalWriter>::Err(ErrorCode::IoError, "Failed to open WAL: " + path.string());
    }
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz)) {
        CloseHandle(h);
        return Result<WalWriter>::Err(ErrorCode::IoError, "GetFileSizeEx failed on WAL");
    }
    w.handle_ = h;
    w.bytes_written_ = static_cast<uint64_t>(sz.QuadPart);

    if (w.bytes_written_ == 0) {
        auto hdr_res = w.WriteHeader();
        if (hdr_res.IsError()) {
            return Result<WalWriter>::Err(hdr_res.Code(), hdr_res.Error());
        }
    } else {
        LARGE_INTEGER zero{};
        SetFilePointerEx(h, zero, nullptr, FILE_END);
    }
#else
    const int fd = open(path.c_str(), O_RDWR | O_CREAT, 0644);
    if (fd < 0) {
        return Result<WalWriter>::Err(ErrorCode::IoError, "Failed to open WAL: " + path.string());
    }
    struct stat st{};
    if (fstat(fd, &st) != 0) {
        close(fd);
        return Result<WalWriter>::Err(ErrorCode::IoError, "fstat failed on WAL");
    }
    w.fd_ = fd;
    w.bytes_written_ = static_cast<uint64_t>(st.st_size);

    if (w.bytes_written_ == 0) {
        auto hdr_res = w.WriteHeader();
        if (hdr_res.IsError()) {
            return Result<WalWriter>::Err(hdr_res.Code(), hdr_res.Error());
        }
    } else {
        lseek(fd, 0, SEEK_END);
    }
#endif

    return Result<WalWriter>::Ok(std::move(w));
}

Result<void> WalWriter::WriteHeader() {
    std::vector<uint8_t> hdr;
    hdr.reserve(kHeaderSize);
    hdr.insert(hdr.end(), std::begin(kMagic), std::end(kMagic));
    AppendU32(hdr, kVersion);
    AppendU64(hdr, 0ULL);
    auto r = WriteRaw(hdr.data(), hdr.size());
    if (r.IsOk() && sync_on_write_) {
        return Sync();
    }
    return r;
}

Result<void> WalWriter::WriteRaw(const uint8_t* data, size_t size) {
    if (size == 0) {
        return Result<void>::Ok();
    }
#ifdef _WIN32
    if (handle_ == nullptr) {
        return Result<void>::Err(ErrorCode::Closed, "WAL is closed");
    }
    size_t written_total = 0;
    while (written_total < size) {
        const DWORD chunk = static_cast<DWORD>(
            (size - written_total) > 0x7FFFFFFFu ? 0x7FFFFFFFu : (size - written_total));
        DWORD written = 0;
        if (!WriteFile(static_cast<HANDLE>(handle_), data + written_total, chunk, &written, nullptr)) {
            return Result<void>::Err(ErrorCode::IoError, "WriteFile failed on WAL");
        }
        written_total += written;
    }
#else
    if (fd_ < 0) {
        return Result<void>::Err(ErrorCode::Closed, "WAL is closed");
    }
    size_t written_total = 0;
    while (written_total < size) {
        const ssize_t n = write(fd_, data + written_total, size - written_total);
        if (n <= 0) {
            return Result<void>::Err(ErrorCode::IoError, "write failed on WAL");
        }
        written_total += static_cast<size_t>(n);
    }
#endif
    bytes_written_ += size;
    return Result<void>::Ok();
}

Result<void> WalWriter::Append(const WriteRecord& record) {
    std::string err;
    const size_t payload_size = ComputeRecordPayloadSize(record, err);
    if (payload_size == 0) {
        return Result<void>::Err(ErrorCode::InvalidArgument, std::move(err));
    }
    std::vector<uint8_t> buf;
    buf.reserve(8 + payload_size);
    if (!EncodeRecordFrame(record, buf, err)) {
        return Result<void>::Err(ErrorCode::InvalidArgument, std::move(err));
    }
    auto r = WriteRaw(buf.data(), buf.size());
    if (r.IsOk() && sync_on_write_) {
        return Sync();
    }
    return r;
}

Result<void> WalWriter::AppendBatch(std::span<const WriteRecord> records) {
    if (records.empty()) {
        return Result<void>::Ok();
    }
    std::string err;
    size_t total_bytes = 0;
    for (const auto& rec : records) {
        const size_t payload_size = ComputeRecordPayloadSize(rec, err);
        if (payload_size == 0) {
            return Result<void>::Err(ErrorCode::InvalidArgument, std::move(err));
        }
        total_bytes += 8 + payload_size;
    }

    std::vector<uint8_t> buf;
    buf.reserve(total_bytes);
    for (const auto& rec : records) {
        if (!EncodeRecordFrame(rec, buf, err)) {
            return Result<void>::Err(ErrorCode::InvalidArgument, std::move(err));
        }
    }
    auto r = WriteRaw(buf.data(), buf.size());
    if (r.IsOk() && sync_on_write_) {
        return Sync();
    }
    return r;
}

Result<void> WalWriter::Sync() {
#ifdef _WIN32
    if (handle_ == nullptr) {
        return Result<void>::Err(ErrorCode::Closed, "WAL is closed");
    }
    if (!FlushFileBuffers(static_cast<HANDLE>(handle_))) {
        return Result<void>::Err(ErrorCode::IoError, "FlushFileBuffers failed on WAL");
    }
#else
    if (fd_ < 0) {
        return Result<void>::Err(ErrorCode::Closed, "WAL is closed");
    }
    if (fsync(fd_) != 0) {
        return Result<void>::Err(ErrorCode::IoError, "fsync failed on WAL");
    }
#endif
    return Result<void>::Ok();
}

Result<void> WalWriter::Reset() {
#ifdef _WIN32
    if (handle_ == nullptr) {
        return Result<void>::Err(ErrorCode::Closed, "WAL is closed");
    }
    LARGE_INTEGER zero{};
    if (!SetFilePointerEx(static_cast<HANDLE>(handle_), zero, nullptr, FILE_BEGIN) ||
        !SetEndOfFile(static_cast<HANDLE>(handle_))) {
        return Result<void>::Err(ErrorCode::IoError, "Failed to truncate WAL");
    }
#else
    if (fd_ < 0) {
        return Result<void>::Err(ErrorCode::Closed, "WAL is closed");
    }
    if (ftruncate(fd_, 0) != 0 || lseek(fd_, 0, SEEK_SET) < 0) {
        return Result<void>::Err(ErrorCode::IoError, "Failed to truncate WAL");
    }
#endif
    bytes_written_ = 0;
    return WriteHeader();
}

Result<WalReplayStats> WalWriter::Replay(
    const std::filesystem::path& path,
    const std::function<void(WriteRecord&&)>& on_record) {
    WalReplayStats stats;
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        return Result<WalReplayStats>::Ok(stats);
    }

    const uint64_t file_size = std::filesystem::file_size(path, ec);
    if (ec) {
        return Result<WalReplayStats>::Err(ErrorCode::IoError, "Failed to stat WAL: " + ec.message());
    }
    if (file_size == 0) {
        return Result<WalReplayStats>::Ok(stats);
    }
    if (file_size < kHeaderSize) {
        return Result<WalReplayStats>::Err(ErrorCode::CorruptedData, "WAL header truncated");
    }

    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return Result<WalReplayStats>::Err(ErrorCode::IoError, "Failed to open WAL for replay");
    }

    uint8_t hdr[kHeaderSize]{};
    in.read(reinterpret_cast<char*>(hdr), kHeaderSize);
    if (!in || std::memcmp(hdr, kMagic, 4) != 0) {
        return Result<WalReplayStats>::Err(ErrorCode::CorruptedData, "Invalid WAL magic");
    }
    const uint32_t ver = ReadU32(hdr + 4);
    if (ver != kVersion) {
        return Result<WalReplayStats>::Err(ErrorCode::CorruptedData, "Unsupported WAL version");
    }

    stats.valid_bytes = kHeaderSize;
    std::vector<uint8_t> payload;

    while (stats.valid_bytes < file_size) {
        uint8_t frame_hdr[8]{};
        in.read(reinterpret_cast<char*>(frame_hdr), 8);
        const std::streamsize got_hdr = in.gcount();
        if (got_hdr == 0) {
            break;
        }
        if (got_hdr < 8) {
            stats.truncated_corrupt_tail = true;
            break;
        }

        const uint32_t payload_len = ReadU32(frame_hdr);
        const uint32_t expected_crc = ReadU32(frame_hdr + 4);
        if (payload_len == 0 || payload_len > 64u * 1024u * 1024u) {
            stats.truncated_corrupt_tail = true;
            break;
        }

        payload.resize(payload_len);
        in.read(reinterpret_cast<char*>(payload.data()), static_cast<std::streamsize>(payload_len));
        if (in.gcount() < static_cast<std::streamsize>(payload_len)) {
            stats.truncated_corrupt_tail = true;
            break;
        }

        const uint32_t actual_crc = Crc32::Compute(payload.data(), payload_len);
        if (actual_crc != expected_crc) {
            stats.truncated_corrupt_tail = true;
            break;
        }

        WriteRecord rec;
        if (!DecodePayload(payload.data(), payload_len, rec)) {
            stats.truncated_corrupt_tail = true;
            break;
        }

        if (on_record) {
            on_record(std::move(rec));
        }
        stats.records_recovered += 1;
        stats.valid_bytes += 8u + payload_len;
    }

    in.close();

    if (stats.truncated_corrupt_tail) {
        std::filesystem::resize_file(path, stats.valid_bytes, ec);
        if (ec) {
            return Result<WalReplayStats>::Err(ErrorCode::IoError, "Failed to truncate corrupt WAL tail: " + ec.message());
        }
    }

    return Result<WalReplayStats>::Ok(stats);
}

} // namespace chronostore::detail
