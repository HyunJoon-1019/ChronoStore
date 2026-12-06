#include "chronostore/detail/gorilla_codec.hpp"
#include "chronostore/engine.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <random>
#include <vector>

using namespace chronostore;

namespace {

using Clock = std::chrono::steady_clock;

double ElapsedSec(Clock::time_point start, Clock::time_point end) {
    return std::chrono::duration<double>(end - start).count();
}

double ElapsedMs(Clock::time_point start, Clock::time_point end) {
    return std::chrono::duration<double, std::milli>(end - start).count();
}

double Percentile(std::vector<double> v, double p) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    const size_t idx = static_cast<size_t>(std::ceil(p * static_cast<double>(v.size()))) - 1;
    return v[idx < v.size() ? idx : v.size() - 1];
}

} // namespace

int main() {
    const std::filesystem::path bench_dir =
        std::filesystem::temp_directory_path() / "chronostore_bench_run";
    std::error_code ec;
    std::filesystem::remove_all(bench_dir, ec);

    std::cout << "================================================================\n";
    std::cout << " ChronoStore Benchmark Suite\n";
    std::cout << "================================================================\n\n";

    // 1. Gorilla Codec Compression Benchmark (100,000 pts per pattern)
    {
        constexpr size_t N = 100000;
        std::vector<int64_t> ts(N);
        std::vector<double> const_vals(N, 73.5);
        std::vector<double> sensor_vals(N);

        std::mt19937_64 rng(42);
        std::uniform_int_distribution<int64_t> jitter(-20, 20);
        std::normal_distribution<double> noise(0.0, 0.15);

        int64_t cur = 1733460000000LL;
        double val = 55.0;
        for (size_t i = 0; i < N; ++i) {
            ts[i] = cur;
            cur += 1000 + jitter(rng);
            val = std::clamp(val + noise(rng), 0.0, 100.0);
            sensor_vals[i] = std::round(val * 100.0) / 100.0;
        }

        // Constant interval + constant value
        std::vector<int64_t> const_ts(N);
        for (size_t i = 0; i < N; ++i) const_ts[i] = 1733460000000LL + static_cast<int64_t>(i) * 1000LL;

        const auto enc_const = detail::GorillaCodec::Encode(const_ts, const_vals);
        const auto enc_sensor = detail::GorillaCodec::Encode(ts, sensor_vals);

        const size_t raw_bytes = N * 16;
        std::cout << "[1] Gorilla Compression (100,000 pts, Raw = " << (raw_bytes / 1024.0) << " KB)\n";
        std::cout << "  - Constant metric : " << std::setw(8) << enc_const.bytes.size()
                  << " B  (" << std::fixed << std::setprecision(2)
                  << (static_cast<double>(raw_bytes) / enc_const.bytes.size()) << "x, "
                  << (static_cast<double>(enc_const.bytes.size()) / N) << " B/pt)\n";
        std::cout << "  - Jittered sensor : " << std::setw(8) << enc_sensor.bytes.size()
                  << " B  (" << std::fixed << std::setprecision(2)
                  << (static_cast<double>(raw_bytes) / enc_sensor.bytes.size()) << "x, "
                  << (static_cast<double>(enc_sensor.bytes.size()) / N) << " B/pt)\n\n";
    }

    // 2. Engine Batch Ingestion + Flush (1,000,000 points across 100 series)
    constexpr size_t kSeries = 100;
    constexpr size_t kPointsPerSeries = 10000;
    constexpr size_t kTotalPoints = kSeries * kPointsPerSeries;

    std::vector<WriteRecord> batch;
    batch.reserve(kTotalPoints);
    std::mt19937_64 rng(12345);
    std::normal_distribution<double> step(0.0, 0.1);
    std::vector<double> cur_val(kSeries, 40.0);

    const int64_t base_ts = 1733460000000LL;
    for (size_t p = 0; p < kPointsPerSeries; ++p) {
        const int64_t ts = base_ts + static_cast<int64_t>(p) * 1000LL;
        for (size_t s = 0; s < kSeries; ++s) {
            cur_val[s] = std::clamp(cur_val[s] + step(rng), 0.0, 100.0);
            batch.push_back(WriteRecord{
                "cpu.usage",
                {{"host", "srv-" + std::to_string(s)}, {"region", (s % 2 == 0) ? "ap-ne-2" : "us-west-2"}},
                ts,
                std::round(cur_val[s] * 100.0) / 100.0
            });
        }
    }

    EngineConfig cfg;
    cfg.memtable_max_points = 250000;
    cfg.max_points_per_block = 4096;
    cfg.sync_wal_on_write = false;
    cfg.auto_flush = true;

    {
        auto eng_res = ChronoEngine::Open(bench_dir, cfg);
        if (eng_res.IsError()) {
            std::cerr << "Open failed: " << eng_res.Error() << "\n";
            return 1;
        }
        auto engine = std::move(eng_res).Value();

        const auto t0 = Clock::now();
        constexpr size_t kChunk = 50000;
        for (size_t off = 0; off < batch.size(); off += kChunk) {
            const size_t len = (std::min)(kChunk, batch.size() - off);
            auto wr = engine->WriteBatch(std::span<const WriteRecord>(batch.data() + off, len));
            if (wr.IsError()) {
                std::cerr << "WriteBatch failed: " << wr.Error() << "\n";
                return 1;
            }
        }
        auto fl = engine->Flush();
        if (fl.IsError()) {
            std::cerr << "Flush failed: " << fl.Error() << "\n";
            return 1;
        }
        const auto t1 = Clock::now();

        const double sec = ElapsedSec(t0, t1);
        const auto stats = engine->Stats();

        std::cout << "[2] Engine Write + Auto-Flush (1,000,000 pts, 100 series)\n";
        std::cout << "  - Elapsed           : " << std::fixed << std::setprecision(3) << sec << " s\n";
        std::cout << "  - Write throughput  : " << std::fixed << std::setprecision(0)
                  << (static_cast<double>(kTotalPoints) / sec) << " points/sec\n";
        std::cout << "  - Segments created  : " << stats.segment_count << "\n";
        std::cout << "  - Raw size          : " << (stats.segment_raw_bytes / (1024.0 * 1024.0)) << " MB\n";
        std::cout << "  - Compressed .tsseg : " << std::fixed << std::setprecision(2)
                  << (stats.segment_compressed_bytes / (1024.0 * 1024.0)) << " MB ("
                  << stats.CompressionRatio() << "x)\n\n";

        // 3. Query Latency Benchmark (100 iterations, single-series 1-hour window + Avg downsample)
        std::vector<double> lat_raw_ms;
        std::vector<double> lat_agg_ms;
        lat_raw_ms.reserve(100);
        lat_agg_ms.reserve(100);

        for (int iter = 0; iter < 100; ++iter) {
            QueryRequest q1;
            q1.metric = "cpu.usage";
            q1.tag_filter = {{"host", "srv-" + std::to_string(iter % kSeries)}};
            q1.start_ts = base_ts + 2000 * 1000LL;
            q1.end_ts = base_ts + 5600 * 1000LL; // 3600 points

            const auto q_start = Clock::now();
            auto r1 = engine->Query(q1);
            const auto q_end = Clock::now();
            if (r1.IsError()) return 1;
            lat_raw_ms.push_back(ElapsedMs(q_start, q_end));

            QueryRequest q2 = q1;
            q2.tag_filter = {{"region", "ap-ne-2"}}; // 50 series -> 180,000 points
            q2.aggregation = AggregationType::Avg;
            q2.downsample_interval_ns = 60000LL; // 1-minute buckets

            const auto a_start = Clock::now();
            auto r2 = engine->Query(q2);
            const auto a_end = Clock::now();
            if (r2.IsError()) return 1;
            lat_agg_ms.push_back(ElapsedMs(a_start, a_end));
        }

        std::cout << "[3] Memory-Mapped Range Query Latency (100 runs)\n";
        std::cout << "  - Single-series 3.6k pts Raw : p50=" << std::setprecision(3) << Percentile(lat_raw_ms, 0.50)
                  << " ms | p95=" << Percentile(lat_raw_ms, 0.95)
                  << " ms | p99=" << Percentile(lat_raw_ms, 0.99) << " ms\n";
        std::cout << "  - 50-series 180k pts Avg(60s): p50=" << Percentile(lat_agg_ms, 0.50)
                  << " ms | p95=" << Percentile(lat_agg_ms, 0.95)
                  << " ms | p99=" << Percentile(lat_agg_ms, 0.99) << " ms\n\n";
    }

    // 4. Reopen Benchmark (mmap open of all segments)
    {
        const auto r0 = Clock::now();
        auto eng_res = ChronoEngine::Open(bench_dir, cfg);
        const auto r1 = Clock::now();
        if (eng_res.IsError()) return 1;
        std::cout << "[4] Engine Cold Reopen (mmap index load): "
                  << std::setprecision(3) << ElapsedMs(r0, r1) << " ms\n";
    }

    std::filesystem::remove_all(bench_dir, ec);
    return 0;
}
