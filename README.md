# ChronoStore

**High-performance embedded C++20 Time-Series & Log Storage Engine** — Gorilla compression, CRC32-protected Write-Ahead Log, memory-mapped `.tsseg` segments, inverted tag indexing, and a pure C11 ABI.

Built from scratch in modern C++20 with zero external runtime dependencies.

---

## Features

- **Gorilla Block Compression** (`include/chronostore/detail/gorilla_codec.hpp`)
  - Timestamp **Delta-of-Delta** encoding (`0`, `7`, `9`, `12`, `32`-bit buckets + lossless `64`-bit fallback)
  - Bit-exact IEEE-754 `double` **XOR** compression (handles constant series at ~0.25 bytes/point, NaN/Inf/subnormals preserved bit-for-bit)
- **WAL-First Durability & Crash Recovery** (`src/wal.cpp`)
  - CRC-32 framed append-only `wal.log` with batch framing and configurable `FlushFileBuffers`/`fsync`
  - Automatic tail truncation and recovery when replaying partially written or corrupted crash tails
- **Memory-Mapped Immutable Segments (`.tsseg`)** (`src/segment.cpp`, `src/mmap_file.cpp`)
  - Cross-platform RAII read-only `mmap` (`MapViewOfFile` on Windows, `mmap` on macOS/Linux)
  - O(1) footer & index CRC-32 validation on open, sparse block time-range pruning, and atomic temp-file rename on flush/compaction
- **Tag Inverted Index & Downsampling Query Engine** (`src/engine.cpp`)
  - Exact multi-tag intersection across active `MemTable` and on-disk `.tsseg` segments
  - Thread-safe concurrent readers (`std::shared_lock`) and exclusive writers (`std::unique_lock`)
  - Time-bucket downsampling & aggregations: `Raw`, `Avg`, `Min`, `Max`, `Sum`, `Count`, `P99`
- **Pure C11 ABI** (`include/chronostore/chrono_c.h`)
  - Opaque `chrono_engine_t*` handle and POD structs compiled and verified under strict C11

---

## Benchmarks (Windows x64, MSVC 2022 Release)

Measured via `chrono_bench` (`benchmarks/chrono_bench.cpp`):

| Workload | Metric | Result |
|---|---|---|
| **Gorilla Codec (100k pts, Constant)** | Compressed Size / Ratio | **25,018 B** (**63.95x**, 0.25 B/pt) |
| **Gorilla Codec (100k pts, Jittered Sensor)** | Compressed Size / Ratio | **797,607 B** (**2.01x**, 7.98 B/pt) |
| **Batch Ingest + 4x Auto-Flush (1M pts, 100 series)** | Throughput / Elapsed | **3,563,130 points/sec** (0.281 s) |
| **1M Points On-Disk `.tsseg` Total** | Size / Compression Ratio | **6.28 MB** vs 15.26 MiB raw (**2.43x**) |
| **Range Query (Single series, 3.6k pts Raw)** | Latency (100 runs) | **p50 = 0.190 ms**, p95 = 0.200 ms, p99 = 0.213 ms |
| **Range Query + Avg(60s) (50 series, 180k pts)** | Latency (100 runs) | **p50 = 9.479 ms**, p95 = 9.642 ms, p99 = 9.821 ms |
| **Cold Engine Reopen (`mmap` index load)** | Startup Latency | **0.858 ms** |

---

## Quick Start (C++20)

```cpp
#include "chronostore/engine.hpp"
#include <iostream>

int main() {
    chronostore::EngineConfig cfg;
    cfg.memtable_max_points = 65536;

    auto res = chronostore::ChronoEngine::Open("./ts_data", cfg);
    if (res.IsError()) return 1;
    auto engine = std::move(res).Value();

    engine->Write("cpu.usage", {{"host", "web-01"}, {"region", "ap-ne-2"}}, 1733460000000000000LL, 42.5);
    engine->Write("cpu.usage", {{"host", "web-01"}, {"region", "ap-ne-2"}}, 1733460001000000000LL, 44.0);
    engine->Flush();

    chronostore::QueryRequest q;
    q.metric = "cpu.usage";
    q.tag_filter = {{"region", "ap-ne-2"}};
    q.aggregation = chronostore::AggregationType::Avg;
    q.downsample_interval_ns = 60'000'000'000LL; // 1 minute

    auto qr = engine->Query(q);
    if (qr.IsOk() && !qr.Value().series.empty()) {
        std::cout << "Avg value: " << qr.Value().series[0].points[0].value << "\n";
    }
    return 0;
}
```

### CLI Usage (`chrono_cli`)

```bash
# Ingest 5,000 synthetic points
chrono_cli ingest ./my_db cpu.usage 5000 --tags host=web01,region=kr

# Inspect storage & compression statistics
chrono_cli stats ./my_db

# Query with tag filter and 60s average downsampling
chrono_cli query ./my_db cpu.usage --tags region=kr --agg avg --interval 60000000000

# Inspect a .tsseg segment header & ratio
chrono_cli inspect ./my_db/seg_000001.tsseg

# Compact multiple segments into one sorted segment
chrono_cli compact ./my_db
```

---

## Build & Test

Requires a C++20 compiler (MSVC 2022, GCC 11+, or Clang 14+) and CMake 3.20+. GoogleTest v1.15.2 is fetched automatically via CMake `FetchContent`.

```bash
cmake -S . -B build
cmake --build build --config Release -j
ctest --test-dir build -C Release --output-on-failure
./build/Release/chrono_bench
```

All **30 CTest cases** (29 GoogleTest unit/integration/concurrency/crash-recovery cases + 1 strict C11 ABI test) pass in both Debug and Release builds.

---

## Project Structure

```text
ChronoStore/
├── CMakeLists.txt
├── include/chronostore/
│   ├── types.hpp                   # Result<T>, ErrorCode, DataPoint, QueryRequest, EngineStats
│   ├── engine.hpp                  # ChronoEngine public C++20 API
│   ├── chrono_c.h                  # Pure C11 ABI header
│   └── detail/
│       ├── bitstream.hpp           # MSB-first BitWriter / BitReader + LEB128 varint
│       ├── crc32.hpp               # Compile-time table IEEE 802.3 CRC-32
│       ├── gorilla_codec.hpp       # Delta-of-Delta timestamp & XOR double codec
│       ├── memtable.hpp            # Active series buffer + zero-alloc hashing
│       ├── mmap_file.hpp           # Cross-platform read-only mmap wrapper
│       ├── segment.hpp             # .tsseg SegmentWriter & SegmentReader
│       ├── tag_index.hpp           # In-memory inverted tag index
│       └── wal.hpp                 # CRC-32 Write-Ahead Log & crash replay
├── src/                            # Engine, WAL, Segment, MmapFile, C-ABI implementations
├── tools/chrono_cli.cpp            # CLI tool (ingest/query/stats/compact/inspect)
├── benchmarks/chrono_bench.cpp     # Compression, throughput, query latency benchmark
├── tests/                          # GoogleTest suite + C11 ABI verification
├── docs/ARCHITECTURE.md            # On-disk format & internals specification
└── .github/workflows/ci.yml        # Windows / Linux / macOS CI matrix
```

## License

MIT
