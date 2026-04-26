#pragma once

/**
 * stats.hpp
 *
 * Lightweight timing and percentile utilities.
 *
 *   Timer          – RAII + manual lap timer (nanosecond precision)
 *   LatencyRecorder– records per-operation latency for P50/P99/P999
 *   ThroughputCalc – computes ops/sec over a time window
 */

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <numeric>
#include <string>
#include <vector>

namespace stats {

using Clock     = std::chrono::high_resolution_clock;
using TimePoint = Clock::time_point;
using ns        = std::chrono::nanoseconds;
using us        = std::chrono::microseconds;

// ─────────────────────────────────────────────────────────────
// Timer
// ─────────────────────────────────────────────────────────────

struct Timer {
    TimePoint t_start;

    void start() { t_start = Clock::now(); }

    double elapsed_us() const {
        return std::chrono::duration<double, std::micro>(
                   Clock::now() - t_start).count();
    }

    double elapsed_ms() const {
        return std::chrono::duration<double, std::milli>(
                   Clock::now() - t_start).count();
    }

    double elapsed_s() const {
        return std::chrono::duration<double>(
                   Clock::now() - t_start).count();
    }
};

// ─────────────────────────────────────────────────────────────
// Latency recorder (stores every sample – use for < 50 M ops)
// ─────────────────────────────────────────────────────────────

class LatencyRecorder {
    std::vector<double> samples;  // microseconds
    bool sorted = false;

public:
    explicit LatencyRecorder(size_t reserve = 0) {
        if (reserve) samples.reserve(reserve);
    }

    inline void record(double latency_us) {
        samples.push_back(latency_us);
        sorted = false;
    }

    void ensure_sorted() {
        if (!sorted) {
            std::sort(samples.begin(), samples.end());
            sorted = true;
        }
    }

    double percentile(double p) {  // p ∈ [0,100]
        if (samples.empty()) return 0.0;
        ensure_sorted();
        size_t idx = static_cast<size_t>(
            std::ceil(p / 100.0 * samples.size())) - 1;
        idx = std::min(idx, samples.size() - 1);
        return samples[idx];
    }

    double p50()  { return percentile(50.0);   }
    double p99()  { return percentile(99.0);   }
    double p999() { return percentile(99.9);   }

    double mean() const {
        if (samples.empty()) return 0;
        return std::accumulate(samples.begin(), samples.end(), 0.0)
               / samples.size();
    }

    size_t count()    const { return samples.size(); }
    void   clear()          { samples.clear(); sorted = false; }

    // Print summary to stdout
    void print(const std::string& label) {
        printf("%-30s  n=%zu  mean=%.2f  P50=%.2f  P99=%.2f  "
               "P999=%.2f  [µs]\n",
               label.c_str(), count(), mean(), p50(), p99(), p999());
    }
};

// ─────────────────────────────────────────────────────────────
// Throughput calculator
// ─────────────────────────────────────────────────────────────

struct ThroughputResult {
    double ops_per_sec;
    double elapsed_s;
    size_t n_ops;

    void print(const std::string& label) const {
        printf("%-30s  %.2f Mops/s  (%zu ops in %.3f s)\n",
               label.c_str(),
               ops_per_sec / 1e6,
               n_ops,
               elapsed_s);
    }
};

inline ThroughputResult calc_throughput(size_t n_ops, double elapsed_s) {
    return {
        elapsed_s > 0 ? (double)n_ops / elapsed_s : 0.0,
        elapsed_s,
        n_ops
    };
}

// ─────────────────────────────────────────────────────────────
// CSV result writer
// ─────────────────────────────────────────────────────────────

class CSVWriter {
    FILE* f;
public:
    explicit CSVWriter(const std::string& path) {
        f = fopen(path.c_str(), "w");
        if (!f) throw std::runtime_error("Cannot open: " + path);
    }
    ~CSVWriter() { if (f) fclose(f); }

    void header(const std::vector<std::string>& cols) {
        for (size_t i = 0; i < cols.size(); ++i) {
            fputs(cols[i].c_str(), f);
            fputc(i + 1 < cols.size() ? ',' : '\n', f);
        }
    }

    template<typename... Args>
    void row(Args&&... args) {
        bool first = true;
        auto write_one = [&](auto&& v) {
            if (!first) fputc(',', f);
            first = false;
            // Dispatch by type
            if constexpr (std::is_floating_point_v<std::decay_t<decltype(v)>>)
                fprintf(f, "%.6f", (double)v);
            else if constexpr (std::is_integral_v<std::decay_t<decltype(v)>>)
                fprintf(f, "%lld", (long long)v);
            else
                fputs(v, f);
        };
        (write_one(std::forward<Args>(args)), ...);
        fputc('\n', f);
    }
};

} // namespace stats
