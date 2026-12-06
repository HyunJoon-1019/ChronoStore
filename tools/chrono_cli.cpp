#include "chronostore/detail/segment.hpp"
#include "chronostore/engine.hpp"

#include <cstdlib>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

using namespace chronostore;

namespace {

TagSet ParseTagList(const std::string& s) {
    TagSet out;
    std::stringstream ss(s);
    std::string item;
    while (std::getline(ss, item, ',')) {
        const size_t eq = item.find('=');
        if (eq != std::string::npos && eq > 0) {
            out.emplace(item.substr(0, eq), item.substr(eq + 1));
        }
    }
    return out;
}

AggregationType ParseAgg(const std::string& s) {
    if (s == "avg") return AggregationType::Avg;
    if (s == "min") return AggregationType::Min;
    if (s == "max") return AggregationType::Max;
    if (s == "sum") return AggregationType::Sum;
    if (s == "count") return AggregationType::Count;
    if (s == "p99") return AggregationType::P99;
    return AggregationType::Raw;
}

void PrintUsage() {
    std::cout
        << "ChronoStore CLI v" << kVersionMajor << "." << kVersionMinor << "." << kVersionPatch << "\n"
        << "Usage:\n"
        << "  chrono_cli ingest <data_dir> <metric> <count> [--tags k=v,k2=v2] [--step-ms 1000]\n"
        << "  chrono_cli query  <data_dir> <metric> [--tags k=v] [--start TS] [--end TS]\n"
        << "                    [--agg raw|avg|min|max|sum|count|p99] [--interval NS]\n"
        << "  chrono_cli stats  <data_dir>\n"
        << "  chrono_cli compact <data_dir>\n"
        << "  chrono_cli inspect <segment.tsseg>\n";
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        PrintUsage();
        return 1;
    }

    const std::string cmd = argv[1];

    if (cmd == "ingest" && argc >= 5) {
        const std::filesystem::path dir = argv[2];
        const std::string metric = argv[3];
        const size_t count = static_cast<size_t>(std::stoull(argv[4]));
        TagSet tags;
        int64_t step_ns = 1000000000LL; // 1s

        for (int i = 5; i < argc; ++i) {
            const std::string arg = argv[i];
            if (arg == "--tags" && i + 1 < argc) {
                tags = ParseTagList(argv[++i]);
            } else if (arg == "--step-ms" && i + 1 < argc) {
                step_ns = std::stoll(argv[++i]) * 1000000LL;
            }
        }

        auto eng_res = ChronoEngine::Open(dir);
        if (eng_res.IsError()) {
            std::cerr << "Error: " << eng_res.Error() << "\n";
            return 1;
        }
        auto engine = std::move(eng_res).Value();

        std::vector<WriteRecord> batch;
        batch.reserve(count);
        const int64_t base_ts = 1733460000000000000LL;
        for (size_t i = 0; i < count; ++i) {
            batch.push_back(WriteRecord{
                metric,
                tags,
                base_ts + static_cast<int64_t>(i) * step_ns,
                50.0 + static_cast<double>(i % 100) * 0.25
            });
        }

        auto wr = engine->WriteBatch(batch);
        if (wr.IsError()) {
            std::cerr << "Write error: " << wr.Error() << "\n";
            return 1;
        }
        auto fl = engine->Flush();
        if (fl.IsError()) {
            std::cerr << "Flush error: " << fl.Error() << "\n";
            return 1;
        }

        const auto st = engine->Stats();
        std::cout << "Ingested " << count << " points into " << dir.string()
                  << " | segments=" << st.segment_count
                  << " | ratio=" << std::fixed << std::setprecision(2) << st.CompressionRatio() << "x\n";
        return 0;
    }

    if (cmd == "query" && argc >= 4) {
        const std::filesystem::path dir = argv[2];
        QueryRequest req;
        req.metric = argv[3];

        for (int i = 4; i < argc; ++i) {
            const std::string arg = argv[i];
            if (arg == "--tags" && i + 1 < argc) {
                req.tag_filter = ParseTagList(argv[++i]);
            } else if (arg == "--start" && i + 1 < argc) {
                req.start_ts = std::stoll(argv[++i]);
            } else if (arg == "--end" && i + 1 < argc) {
                req.end_ts = std::stoll(argv[++i]);
            } else if (arg == "--agg" && i + 1 < argc) {
                req.aggregation = ParseAgg(argv[++i]);
            } else if (arg == "--interval" && i + 1 < argc) {
                req.downsample_interval_ns = std::stoll(argv[++i]);
            }
        }

        auto eng_res = ChronoEngine::Open(dir);
        if (eng_res.IsError()) {
            std::cerr << "Error: " << eng_res.Error() << "\n";
            return 1;
        }
        auto qres = eng_res.Value()->Query(req);
        if (qres.IsError()) {
            std::cerr << "Query error: " << qres.Error() << "\n";
            return 1;
        }

        const auto& qr = qres.Value();
        std::cout << "Series matched: " << qr.series.size()
                  << " (scanned_segments=" << qr.scanned_segments
                  << ", scanned_blocks=" << qr.scanned_blocks
                  << ", scanned_points=" << qr.scanned_points << ")\n";
        for (const auto& s : qr.series) {
            std::cout << "  " << s.metric << " {";
            bool first = true;
            for (const auto& [k, v] : s.tags) {
                if (!first) std::cout << ",";
                first = false;
                std::cout << k << "=" << v;
            }
            std::cout << "} -> " << s.points.size() << " points\n";
            const size_t preview = (s.points.size() < 10) ? s.points.size() : 10;
            for (size_t i = 0; i < preview; ++i) {
                std::cout << "    [" << s.points[i].timestamp_ns << "] = " << s.points[i].value << "\n";
            }
            if (s.points.size() > preview) {
                std::cout << "    ... (" << (s.points.size() - preview) << " more)\n";
            }
        }
        return 0;
    }

    if (cmd == "stats" && argc >= 3) {
        auto eng_res = ChronoEngine::Open(argv[2]);
        if (eng_res.IsError()) {
            std::cerr << "Error: " << eng_res.Error() << "\n";
            return 1;
        }
        const auto s = eng_res.Value()->Stats();
        std::cout << "Total points written : " << s.total_points_written << "\n"
                  << "Active series        : " << s.series_count << "\n"
                  << "MemTable points      : " << s.memtable_points << "\n"
                  << "Segments             : " << s.segment_count << "\n"
                  << "Segment points       : " << s.segment_points << "\n"
                  << "Segment disk bytes   : " << s.segment_compressed_bytes << "\n"
                  << "Segment raw bytes    : " << s.segment_raw_bytes << "\n"
                  << "Compression ratio    : " << std::fixed << std::setprecision(2) << s.CompressionRatio() << "x\n"
                  << "WAL bytes            : " << s.wal_bytes << "\n";
        return 0;
    }

    if (cmd == "compact" && argc >= 3) {
        auto eng_res = ChronoEngine::Open(argv[2]);
        if (eng_res.IsError()) {
            std::cerr << "Error: " << eng_res.Error() << "\n";
            return 1;
        }
        auto cres = eng_res.Value()->Compact();
        if (cres.IsError()) {
            std::cerr << "Compact error: " << cres.Error() << "\n";
            return 1;
        }
        std::cout << "Compaction complete. Segments=" << eng_res.Value()->Stats().segment_count << "\n";
        return 0;
    }

    if (cmd == "inspect" && argc >= 3) {
        auto rres = detail::SegmentReader::Open(argv[2]);
        if (rres.IsError()) {
            std::cerr << "Error: " << rres.Error() << "\n";
            return 1;
        }
        const auto& r = rres.Value();
        const auto& h = r.Header();
        const double raw = static_cast<double>(h.total_points * 16ULL);
        const double ratio = r.FileSize() > 0 ? raw / static_cast<double>(r.FileSize()) : 0.0;
        std::cout << "Segment      : " << r.Path().string() << "\n"
                  << "File size    : " << r.FileSize() << " bytes\n"
                  << "Series count : " << h.series_count << "\n"
                  << "Total points : " << h.total_points << "\n"
                  << "Time range   : [" << h.min_ts << ", " << h.max_ts << "]\n"
                  << "Ratio        : " << std::fixed << std::setprecision(2) << ratio << "x\n";
        return 0;
    }

    PrintUsage();
    return 1;
}
