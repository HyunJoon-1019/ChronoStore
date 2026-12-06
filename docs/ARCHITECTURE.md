# ChronoStore Architecture & On-Disk Format Specification

## 1. Design Principles

- **Zero-Exception Public Boundary**: Every operation returns `chronostore::Result<T>` with explicit `ErrorCode` + diagnostic string.
- **WAL-First Durability**: Mutations append CRC32-framed records to `wal.log` before mutating the active `MemTable`. Unclean shutdowns truncate only the incomplete/corrupted tail frame on replay.
- **Time-Partitioned Immutable Segments (`.tsseg`)**: Flushed series are written as Gorilla-compressed blocks with sparse time bounds and an inverted tag index, then queried directly via OS memory mapping (`MapViewOfFile` / `mmap`).
- **Thread-Safe Readers/Writers**: `ChronoEngine` coordinates concurrent `Query()` callers (`std::shared_lock`) and exclusive writers/flushers/compactors (`std::unique_lock`).
- **Stable C11 ABI**: `chronostore/chrono_c.h` exposes opaque handles and POD structs so Python (`ctypes`), C# (`P/Invoke`), Go (`cgo`), or Rust (`bindgen`) can embed ChronoStore without C++ ABI coupling.

---

## 2. Write & Read Data Path

```
  Write / WriteBatch
         │
         ▼
  ┌─────────────┐   CRC32-framed append   ┌──────────────────┐
  │  WalWriter  │ ──────────────────────► │     wal.log      │
  └─────────────┘                         └──────────────────┘
         │
         ▼
  ┌─────────────┐   Update inverted map   ┌──────────────────┐
  │  MemTable   │ ◄─────────────────────► │     TagIndex     │
  └─────────────┘                         └──────────────────┘
         │  (Flush / Auto-flush threshold)
         ▼
  ┌──────────────────────────────────────────────────────────┐
  │                 SegmentWriter (.tsseg)                   │
  │  Sort series -> Split blocks (<=4096 pts) -> Gorilla     │
  └──────────────────────────────────────────────────────────┘
         │
         ▼
  ┌──────────────────────────────────────────────────────────┐
  │             SegmentReader (MmapFile, read-only)          │
  │  O(1) Footer/Index CRC -> Segment & Block Time Pruning   │
  └──────────────────────────────────────────────────────────┘
```

---

## 3. Gorilla Block Compression (`detail/gorilla_codec.hpp`)

Each block encodes `(timestamp_ns[i], value[i])` losslessly (bit-exact IEEE-754 `double`):

1. **Timestamps (`int64_t`)**:
   - Point 0: raw 64-bit value
   - Point 1: ZigZag LEB128 varint of `t[1] - t[0]`
   - Point `i >= 2`: `dod = (t[i] - t[i-1]) - (t[i-1] - t[i-2])`
     - `dod == 0`: `0` (1 bit)
     - `-63 <= dod <= 64`: `10` + 7 bits
     - `-255 <= dod <= 256`: `110` + 9 bits
     - `-2047 <= dod <= 2048`: `1110` + 12 bits
     - `-2147483647 <= dod <= 2147483648`: `11110` + 32 bits
     - Fallback (64-bit jump): `11111` + 64 bits

2. **Values (`double`)**:
   - Point 0: raw 64-bit IEEE-754 representation
   - Point `i >= 1`: `xor = bits(v[i]) ^ bits(v[i-1])`
     - `xor == 0`: `0` (1 bit)
     - Fits inside previous `[leading, trailing]` window: `10` + meaningful bits
     - New window: `11` + 5-bit `leading` (clamped 0..31) + 6-bit `(meaningful - 1)` + meaningful bits

---

## 4. `.tsseg` Binary Format

```text
+-------------------------------------------------------+
| Header (48 bytes)                                     |
|   magic="TSG1" | version=1 | flags | series_count     |
|   total_points | min_ts    | max_ts | reserved        |
+-------------------------------------------------------+
| Data Blocks                                           |
|   [Gorilla-compressed block bytes] ...                |
+-------------------------------------------------------+
| Series & Block Sparse Index (series_index_offset)     |
|   series_count                                        |
|   for each series:                                    |
|     series_id, metric, tags, min_ts, max_ts           |
|     blocks[]: min_ts, max_ts, offset, size, count,    |
|               block_crc32                             |
+-------------------------------------------------------+
| Tag Inverted Index (tag_index_offset)                 |
|   metric -> sorted SeriesId[]                         |
|   (key, value) -> sorted SeriesId[]                   |
+-------------------------------------------------------+
| Footer (32 bytes)                                     |
|   series_index_offset | tag_index_offset              |
|   series_index_crc32  | tag_index_crc32               |
|   footer_crc32        | magic="1GST"                  |
+-------------------------------------------------------+
```

Every write creates `<name>.tsseg.tmp`, flushes all sections, and atomically renames to `<name>.tsseg`.

---

## 5. `wal.log` Binary Format

```text
+-------------------------------------------------------+
| Header (16 bytes): magic="CWAL" | version=1 | rsv=0   |
+-------------------------------------------------------+
| Record Frame:                                         |
|   uint32 payload_len | uint32 crc32 | payload[len]    |
|   payload = ts_ns(8) + value(8) + metric + tags       |
+-------------------------------------------------------+
```
