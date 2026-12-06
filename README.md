# ChronoStore

[![CI](https://github.com/HyunJoon-1019/ChronoStore/actions/workflows/ci.yml/badge.svg)](https://github.com/HyunJoon-1019/ChronoStore/actions/workflows/ci.yml)
[![Docs](https://github.com/HyunJoon-1019/ChronoStore/actions/workflows/docs.yml/badge.svg)](https://github.com/HyunJoon-1019/ChronoStore/actions/workflows/docs.yml)

**C++20 임베디드 시계열·로그 스토리지 엔진** — Gorilla 압축, CRC-32 WAL 크래시 복구, `mmap` 기반 `.tsseg` 불변 세그먼트, 태그 역인덱스, 순수 C11 ABI를 외부 런타임 의존성 없이 바닥부터 구현했습니다.

> **100% 오픈소스 저장소** — 전체 구현부, GoogleTest·C11 ABI 검증 스위트(30건), CLI 도구, 벤치마크를 모두 포함해 클론 후 바로 빌드·실행할 수 있습니다.

---

## 아키텍처

```mermaid
flowchart LR
    W["Write / WriteBatch"] --> WAL["WalWriter<br/>(CRC-32 wal.log)"]
    W --> MT["MemTable + TagIndex<br/>(Zero-alloc FNV-1a)"]
    MT -->|Flush / Auto-flush| SEG["SegmentWriter<br/>(Gorilla DoD + XOR)"]
    SEG --> TSSEG[".tsseg Segment<br/>(Sparse Index + Tag Postings + Footer CRC)"]
    TSSEG -->|Read-only mmap| Q["QueryEngine<br/>(Time Pruning + Avg/Min/Max/P99)"]
    MT --> Q
```

### 설계 핵심
- **예외 없는 `Result<T>` API** — 모든 공개 메서드가 `ErrorCode`와 메시지를 값으로 반환하며, C11 ABI([`chrono_c.h`](include/chronostore/chrono_c.h))를 통해 타 언어에서도 안전하게 호출할 수 있습니다.
- **Gorilla 블록 압축** — 타임스탬프 Delta-of-Delta(`0`/`7`/`9`/`12`/`32`-bit 버킷 + 무손실 `64`-bit 폴백)와 IEEE-754 `double` XOR 압축을 결합해 `NaN`/`Inf`/subnormal까지 비트 단위로 보존합니다.
- **WAL 우선 내구성과 테일 복구** — `wal.log`에 레코드 단위 CRC-32를 먼저 기록하고, 비정상 종료로 끝부분이 잘리거나 손상되면 재시작(`Open`) 시 유효 경계까지만 복구·절단합니다.
- **Zero-Copy `mmap` 세그먼트 조회** — 세그먼트 Footer/Index CRC를 O(1)로 검증한 뒤, 시간 범위 프루닝과 태그 역인덱스 교집합으로 필요한 블록만 `MapViewOfFile`/`mmap` 포인터에서 직접 디코딩합니다.

세부 바이너리 포맷 명세는 [`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md) 에 있습니다.

---

## 벤치마크 (Windows x64, MSVC 2022 Release)

[`benchmarks/chrono_bench.cpp`](benchmarks/chrono_bench.cpp) 실측 결과:

| 워크로드 | 측정 항목 | 결과 |
|---|---|---|
| **Gorilla 코덱 (100k pts, 고정값)** | 압축 크기 / 압축률 | **25,018 B** (**63.95x**, 0.25 B/pt) |
| **Gorilla 코덱 (100k pts, 지터 센서)** | 압축 크기 / 압축률 | **797,607 B** (**2.01x**, 7.98 B/pt) |
| **배치 적재 + 4회 Auto-Flush (100만 pts, 100 시리즈)** | 처리량 / 소요 시간 | **3,563,130 points/sec** (0.281 s) |
| **100만 pts `.tsseg` 디스크 총량** | 크기 / 압축률 | **6.28 MB** vs 원본 15.26 MiB (**2.43x**) |
| **범위 조회 (단일 시리즈 3.6k pts Raw, 100회)** | 지연시간 | **p50 = 0.190 ms**, p95 = 0.200 ms, p99 = 0.213 ms |
| **범위 조회 + `Avg(60s)` (50 시리즈 180k pts, 100회)** | 지연시간 | **p50 = 9.479 ms**, p95 = 9.642 ms, p99 = 9.821 ms |
| **Cold Reopen (`mmap` 인덱스 로드)** | 시작 지연시간 | **0.858 ms** |

---

## 빠른 시작

### C++20 라이브러리

```cpp
#include "chronostore/engine.hpp"
#include <iostream>

int main() {
    auto res = chronostore::ChronoEngine::Open("./ts_data");
    if (res.IsError()) return 1;
    auto engine = std::move(res).Value();

    engine->Write("cpu.usage", {{"host", "web-01"}, {"region", "ap-ne-2"}}, 1733460000000000000LL, 42.5);
    engine->Write("cpu.usage", {{"host", "web-01"}, {"region", "ap-ne-2"}}, 1733460001000000000LL, 44.0);
    engine->Flush();

    chronostore::QueryRequest q;
    q.metric = "cpu.usage";
    q.tag_filter = {{"region", "ap-ne-2"}};
    q.aggregation = chronostore::AggregationType::Avg;
    q.downsample_interval_ns = 60'000'000'000LL;

    auto qr = engine->Query(q);
    if (qr.IsOk() && !qr.Value().series.empty()) {
        std::cout << "Avg: " << qr.Value().series[0].points[0].value << "\n";
    }
    return 0;
}
```

### CLI 도구 (`chrono_cli`)

```bash
chrono_cli ingest  ./my_db cpu.usage 5000 --tags host=web01,region=kr
chrono_cli stats   ./my_db
chrono_cli query   ./my_db cpu.usage --tags region=kr --agg avg --interval 60000000000
chrono_cli inspect ./my_db/seg_000001.tsseg
chrono_cli compact ./my_db
```

---

## 빌드 및 검증

GoogleTest v1.15.2 는 CMake `FetchContent` 로 자동 다운로드됩니다.

```bash
cmake -S . -B build
cmake --build build --config Release -j
ctest --test-dir build -C Release --output-on-failure
./build/Release/chrono_bench
```

GoogleTest 29건 + 순수 C11 ABI 테스트([`tests/test_c_api.c`](tests/test_c_api.c)) 1건, 총 **30건**이 Debug · Release 모두에서 통과합니다.

---

## 구조

```text
ChronoStore/
├── CMakeLists.txt
├── include/chronostore/
│   ├── types.hpp                   # Result<T>, ErrorCode, DataPoint, QueryRequest
│   ├── engine.hpp                  # ChronoEngine 공개 C++20 API
│   ├── chrono_c.h                  # 순수 C11 ABI 헤더
│   └── detail/                     # BitStream, CRC-32, Gorilla, WAL, MemTable, Mmap, Segment, TagIndex
├── src/                            # 엔진 · WAL · 세그먼트 · mmap · C-ABI 구현
├── tools/chrono_cli.cpp            # CLI (ingest/query/stats/compact/inspect)
├── benchmarks/chrono_bench.cpp     # 압축률 · 쓰기 처리량 · 조회 지연시간 벤치마크
├── tests/                          # GoogleTest 스위트 + C11 ABI 테스트
└── docs/ARCHITECTURE.md            # 온디스크 바이너리 포맷 명세
```

## 라이선스

MIT
