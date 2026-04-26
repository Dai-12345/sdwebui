/**
 * exp_sensitivity.cpp
 *
 * Sensitivity analysis experiment.
 *
 * Sweeps three parameters independently:
 *   1. DRAM budget     : 20%, 30%, 50%, 70%, 90% of index size
 *   2. Hot multiplier  : 1.5×, 2.0×, 3.0×, 4.0×
 *   3. Scan period     : 250, 500, 1000, 2000, 5000 queries
 *
 * For each combination, runs methods C and D and records
 * throughput + P99 + migration overhead.
 *
 * Output: results/sensitivity.csv
 */

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "pgm_index.hpp"
#include "migration.hpp"
#include "workload.hpp"
#include "stats.hpp"
#include "numa_utils.hpp"

using Index = pgm::PGMIndex<uint64_t, 64>;

// ─── Minimal single-run helper (no warmup for speed) ─────────

struct SensResult {
    char   method;
    double dram_pct;
    double hot_mult;
    size_t scan_period;
    double throughput_mops;
    double p99_us;
    double migration_overhead_us;  // avg migration time per 1k queries
    double dram_utilization;
};

static void place_all_remote(Index& idx) {
    for (auto& lv : idx.levels)
        for (auto* s : lv.segs)
            s->numa_node = 1;
}

static SensResult run_sens(
        char method,
        const std::vector<uint64_t>& keys,
        const std::vector<workload::Query>& queries,
        double dram_pct, double hot_mult, size_t scan_period) {

    Index idx(keys.begin(), keys.end(), keys.size());
    place_all_remote(idx);

    size_t dram_budget = (size_t)(
        idx.size_in_bytes() * dram_pct / 100.0);

    migration::MigrationConfig mcfg;
    mcfg.dram_budget    = dram_budget;
    mcfg.hot_multiplier = hot_mult;
    mcfg.scan_period    = scan_period;

    migration::PageMigrator<uint64_t, 64, 4> pmig(mcfg);
    migration::NodeMigrator<uint64_t, 64, 4> nmig(mcfg);

    stats::LatencyRecorder lat(queries.size());
    stats::Timer wall; wall.start();

    for (size_t i = 0; i < queries.size(); ++i) {
        auto t0 = stats::Clock::now();
        auto [pos, lo, hi] = idx.find_approximate_position(
            queries[i].key);
        auto it = std::lower_bound(
            keys.begin() + lo, keys.begin() + hi, queries[i].key);
        (void)it;
        lat.record(std::chrono::duration<double, std::micro>(
            stats::Clock::now() - t0).count());

        if ((i + 1) % scan_period == 0) {
            if (method == 'C') pmig.maybe_migrate(idx, i);
            else               nmig.maybe_migrate(idx, i);
        }
    }

    auto& ms = (method == 'C') ? pmig.get_stats()
                                : nmig.get_stats();

    // Measure DRAM utilization
    size_t local_bytes = 0, total_hot = 0;
    double avg = 0;
    size_t total_segs = 0;
    for (auto& lv : idx.levels) {
        for (auto* s : lv.segs) {
            avg += s->access_count.load(std::memory_order_relaxed);
            ++total_segs;
        }
    }
    avg /= total_segs ? total_segs : 1;
    for (auto& lv : idx.levels) {
        for (auto* s : lv.segs) {
            if (s->numa_node == 0) {
                local_bytes += sizeof(pgm::Segment<uint64_t>);
                if (s->access_count.load(std::memory_order_relaxed) >
                    avg * hot_mult)
                    total_hot += sizeof(pgm::Segment<uint64_t>);
            }
        }
    }

    SensResult r;
    r.method            = method;
    r.dram_pct          = dram_pct;
    r.hot_mult          = hot_mult;
    r.scan_period       = scan_period;
    r.throughput_mops   = (double)queries.size() /
                          wall.elapsed_s() / 1e6;
    r.p99_us            = lat.p99();
    r.migration_overhead_us =
        ms.migration_calls > 0
            ? ms.total_migration_us / ms.migration_calls : 0.0;
    r.dram_utilization  = local_bytes > 0
                            ? (double)total_hot / local_bytes : 0.0;
    return r;
}

// ─────────────────────────────────────────────────────────────

int main(int argc, char** argv) {
    const char* dataset   = argc > 1 ? argv[1] : "";
    size_t      max_keys  = argc > 2 ? std::stoull(argv[2]) : 2'000'000;
    size_t      n_queries = argc > 3 ? std::stoull(argv[3]) : 2'000'000;

    printf("=== Sensitivity Analysis ===\n");

    // Load keys
    std::vector<uint64_t> keys;
    try {
        keys = workload::SOSDLoader::load(
                   std::string(dataset), max_keys);
    } catch (...) {
        printf("  Using synthetic dataset (%zu keys)\n", max_keys);
        keys = workload::SOSDLoader::synthetic_lognormal(max_keys);
    }

    // Build queries (YCSB-C, θ=0.99)
    auto wp = workload::presets::ycsb_c(n_queries, 0.99);
    auto queries = workload::WorkloadBuilder::build(keys, wp);

    // Parameter grids
    std::vector<double> dram_pcts   = {20.0, 30.0, 50.0, 70.0, 90.0};
    std::vector<double> hot_mults   = {1.5, 2.0, 3.0, 4.0};
    std::vector<size_t> scan_periods= {250, 500, 1000, 2000, 5000};

    std::vector<SensResult> results;

    // ── Sweep DRAM budget (fix hot_mult=2.0, scan=1000) ──────
    printf("\n[1/3] Sweeping DRAM budget...\n");
    for (double dp : dram_pcts) {
        for (char m : {'C', 'D'}) {
            auto r = run_sens(m, keys, queries, dp, 2.0, 1000);
            printf("  M=%c  dram=%.0f%%  tput=%.3f Mops/s  "
                   "P99=%.2f µs\n",
                   m, dp, r.throughput_mops, r.p99_us);
            results.push_back(r);
        }
    }

    // ── Sweep hot multiplier (fix dram=50%, scan=1000) ───────
    printf("\n[2/3] Sweeping hot multiplier...\n");
    for (double hm : hot_mults) {
        for (char m : {'C', 'D'}) {
            auto r = run_sens(m, keys, queries, 50.0, hm, 1000);
            printf("  M=%c  hot_mult=%.1f  tput=%.3f Mops/s  "
                   "P99=%.2f µs\n",
                   m, hm, r.throughput_mops, r.p99_us);
            results.push_back(r);
        }
    }

    // ── Sweep scan period (fix dram=50%, hot_mult=2.0) ───────
    printf("\n[3/3] Sweeping scan period...\n");
    for (size_t sp : scan_periods) {
        for (char m : {'C', 'D'}) {
            auto r = run_sens(m, keys, queries, 50.0, 2.0, sp);
            printf("  M=%c  scan=%zu  tput=%.3f Mops/s  "
                   "P99=%.2f µs\n",
                   m, sp, r.throughput_mops, r.p99_us);
            results.push_back(r);
        }
    }

    // ── Write CSV ─────────────────────────────────────────────
    stats::CSVWriter csv("results/sensitivity.csv");
    csv.header({"method", "dram_pct", "hot_mult", "scan_period",
                "throughput_mops", "p99_us",
                "migration_overhead_us", "dram_utilization"});
    for (auto& r : results)
        csv.row(std::string(1, r.method).c_str(),
                r.dram_pct, r.hot_mult,
                (long long)r.scan_period,
                r.throughput_mops, r.p99_us,
                r.migration_overhead_us, r.dram_utilization);

    printf("\nResults written to results/sensitivity.csv\n");
    return 0;
}
