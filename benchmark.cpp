/**
 * benchmark.cpp
 *
 * Main experiment: compare four migration strategies
 *
 *   A – no migration, all data on remote NUMA (lower bound)
 *   B – no migration, all data on local DRAM  (upper bound)
 *   C – page-granularity migration (4KB, move_pages)
 *   D – node-granularity migration (per-segment, RCU)
 *
 * Usage:
 *   ./benchmark [options]
 *
 * Options:
 *   --dataset      <path>    SOSD binary file (default: synthetic)
 *   --max-keys     <n>       Keys to load    (default: 5000000)
 *   --n-queries    <n>       Queries to run  (default: 5000000)
 *   --workload     <type>    ycsb_c | ycsb_a | mixed (default: ycsb_c)
 *   --theta        <f>       Zipfian skew    (default: 0.99)
 *   --dram-budget  <pct>     % of index size to keep in DRAM (default: 50)
 *   --scan-period  <n>       Migration scan period in queries (default: 1000)
 *   --hot-mult     <f>       Hot threshold multiplier (default: 2.0)
 *   --methods      <list>    Comma-separated: A,B,C,D (default: all)
 *   --repeats      <n>       Repetitions per configuration (default: 3)
 *   --output       <dir>     Output directory (default: results/)
 *   --verbose                Print per-query latency histogram
 */

#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "pgm_index.hpp"
#include "migration.hpp"
#include "workload.hpp"
#include "stats.hpp"
#include "numa_utils.hpp"

// ─────────────────────────────────────────────────────────────
// Index type alias
// ─────────────────────────────────────────────────────────────

using Index = pgm::PGMIndex<uint64_t, 64>;

// ─────────────────────────────────────────────────────────────
// Config parsed from CLI
// ─────────────────────────────────────────────────────────────

struct Config {
    std::string  dataset      = "";
    size_t       max_keys     = 5'000'000;
    size_t       n_queries    = 5'000'000;
    std::string  workload     = "ycsb_c";
    double       theta        = 0.99;
    double       dram_budget_pct = 50.0;
    size_t       scan_period  = 1000;
    double       hot_mult     = 2.0;
    std::set<char> methods    = {'A','B','C','D'};
    int          repeats      = 3;
    std::string  output       = "results/";
    bool         verbose      = false;
    int          local_node   = 0;
    int          remote_node  = 1;
};

static Config parse_args(int argc, char** argv) {
    Config cfg;
    for (int i = 1; i < argc; ++i) {
        std::string k = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc)
                throw std::runtime_error("Missing value for " + k);
            return argv[++i];
        };
        if (k == "--dataset")      cfg.dataset       = next();
        else if (k == "--max-keys")   cfg.max_keys    = std::stoull(next());
        else if (k == "--n-queries")  cfg.n_queries   = std::stoull(next());
        else if (k == "--workload")   cfg.workload    = next();
        else if (k == "--theta")      cfg.theta       = std::stod(next());
        else if (k == "--dram-budget")cfg.dram_budget_pct = std::stod(next());
        else if (k == "--scan-period")cfg.scan_period = std::stoull(next());
        else if (k == "--hot-mult")   cfg.hot_mult    = std::stod(next());
        else if (k == "--repeats")    cfg.repeats     = std::stoi(next());
        else if (k == "--output")     cfg.output      = next();
        else if (k == "--verbose")    cfg.verbose     = true;
        else if (k == "--methods") {
            cfg.methods.clear();
            std::string list = next();
            for (char c : list)
                if (c == 'A' || c == 'B' || c == 'C' || c == 'D')
                    cfg.methods.insert(c);
        }
    }
    return cfg;
}

// ─────────────────────────────────────────────────────────────
// Result record
// ─────────────────────────────────────────────────────────────

struct RunResult {
    char   method;
    int    repeat;
    size_t n_queries;
    double elapsed_s;
    double throughput_mops;
    double p50_us, p99_us, p999_us, mean_us;
    double dram_usage_bytes;
    double effective_utilization;  // hot_bytes / local_bytes
    migration::MigrationStats mig;
};

// ─────────────────────────────────────────────────────────────
// Build index with explicit initial NUMA placement
// ─────────────────────────────────────────────────────────────

static std::unique_ptr<Index> build_index(
        const std::vector<uint64_t>& keys,
        int initial_node) {
    return std::make_unique<Index>(keys.begin(), keys.end(),
                                    keys.size(), initial_node);
}

struct PlacementSummary {
    size_t local = 0;
    size_t remote = 0;
    size_t other = 0;
};

static PlacementSummary summarize_placement(
        const Index& idx, int local_node, int remote_node) {
    PlacementSummary ps;
    for (const auto& lv : idx.levels) {
        for (const auto* s : lv.segs) {
            if (s->numa_node == local_node) ++ps.local;
            else if (s->numa_node == remote_node) ++ps.remote;
            else ++ps.other;
        }
    }
    return ps;
}

// ─────────────────────────────────────────────────────────────
// Measure effective DRAM utilization
// hot_bytes / total_local_bytes
// ─────────────────────────────────────────────────────────────

static double measure_utilization(
        const Index& idx, double hot_threshold_multiplier) {
    std::vector<uint32_t> counts;
    counts.reserve(idx.num_segments());
    for (auto& lv : idx.levels)
        for (auto* s : lv.segs)
            counts.push_back(
                s->access_count.load(std::memory_order_relaxed));

    double avg = 0;
    for (auto c : counts) avg += c;
    avg /= counts.empty() ? 1 : counts.size();
    double thr = avg * hot_threshold_multiplier;

    size_t local_bytes = 0, hot_bytes = 0;
    size_t i = 0;
    for (auto& lv : idx.levels) {
        for (auto* s : lv.segs) {
            if (s->numa_node == 0) {
                local_bytes += sizeof(pgm::Segment<uint64_t>);
                if (counts[i] > thr)
                    hot_bytes += sizeof(pgm::Segment<uint64_t>);
            }
            ++i;
        }
    }
    return local_bytes > 0 ? (double)hot_bytes / local_bytes : 0.0;
}

// ─────────────────────────────────────────────────────────────
// Execute one run of a chosen method
// ─────────────────────────────────────────────────────────────

static RunResult run_method(
        char method,
        int  repeat,
        const std::vector<uint64_t>& keys,
        const std::vector<workload::Query>& queries,
        const Config& cfg) {

    // Keep benchmark thread fixed on local CPU node to avoid
    // cross-node scheduler noise in A/B comparisons.
    numa_utils::bind_cpu_to_node(cfg.local_node);

    // Build fresh index for each run with method-specific initial
    // placement so A/B have the same allocation path.
    int initial_node =
        (method == 'B') ? cfg.local_node : cfg.remote_node;
    auto idx_ptr = build_index(keys, initial_node);
    Index& idx   = *idx_ptr;

    size_t dram_budget = (size_t)(
        idx.size_in_bytes() * cfg.dram_budget_pct / 100.0);

    migration::MigrationConfig mcfg;
    mcfg.local_node      = cfg.local_node;
    mcfg.remote_node     = cfg.remote_node;
    mcfg.dram_budget     = dram_budget;
    mcfg.hot_multiplier  = cfg.hot_mult;
    mcfg.scan_period     = cfg.scan_period;

    // Prepare migrators (only one used at a time)
    migration::PageMigrator<uint64_t, 64, 4> page_mig(mcfg);
    migration::NodeMigrator<uint64_t, 64, 4> node_mig(mcfg);

    auto placement = summarize_placement(
        idx, cfg.local_node, cfg.remote_node);
    printf("    Placement check: local=%zu remote=%zu other=%zu\n",
           placement.local, placement.remote, placement.other);

    // ── Warmup (10% of queries, not measured) ───────────────
    size_t warmup_count = queries.size() / 10;
    for (size_t i = 0; i < warmup_count; ++i) {
        auto k = queries[i].key;
        auto [pos, lo, hi] = idx.find_approximate_position(k);
        // Binary search in keys[] to simulate real lookup
        auto it = std::lower_bound(keys.begin() + lo,
                                   keys.begin() + hi, k);
        (void)it;
    }
    // Reset counters after warmup
    for (auto& lv : idx.levels)
        for (auto* s : lv.segs)
            s->access_count.store(0, std::memory_order_relaxed);
    page_mig.reset_stats();
    node_mig.reset_stats();

    // ── Measurement ─────────────────────────────────────────
    stats::LatencyRecorder lat(queries.size());
    stats::Timer wall;
    wall.start();

    for (size_t i = 0; i < queries.size(); ++i) {
        auto t0 = stats::Clock::now();

        auto k = queries[i].key;
        auto [pos, lo, hi] = idx.find_approximate_position(k);
        auto it = std::lower_bound(keys.begin() + lo,
                                   keys.begin() + hi, k);
        (void)it;

        double lat_us = std::chrono::duration<double, std::micro>(
            stats::Clock::now() - t0).count();
        lat.record(lat_us);

        // Trigger migration check
        if ((method == 'C' || method == 'D') &&
            (i + 1) % cfg.scan_period == 0) {
            if (method == 'C')
                page_mig.maybe_migrate(idx, i + 1);
            else
                node_mig.maybe_migrate(idx, i + 1);
        }
    }

    double elapsed = wall.elapsed_s();

    // ── Collect results ──────────────────────────────────────
    RunResult r;
    r.method           = method;
    r.repeat           = repeat;
    r.n_queries        = queries.size();
    r.elapsed_s        = elapsed;
    r.throughput_mops  = (double)queries.size() / elapsed / 1e6;
    r.p50_us           = lat.p50();
    r.p99_us           = lat.p99();
    r.p999_us          = lat.p999();
    r.mean_us          = lat.mean();
    r.mig              = (method == 'C')
                             ? page_mig.get_stats()
                             : node_mig.get_stats();

    // Local DRAM usage
    size_t local_bytes = 0;
    for (auto& lv : idx.levels)
        for (auto* s : lv.segs)
            if (s->numa_node == cfg.local_node)
                local_bytes += sizeof(pgm::Segment<uint64_t>);
    r.dram_usage_bytes       = (double)local_bytes;
    r.effective_utilization  =
        measure_utilization(idx, cfg.hot_mult);

    return r;
}

// ─────────────────────────────────────────────────────────────
// Print & save results
// ─────────────────────────────────────────────────────────────

static void print_result(const RunResult& r) {
    printf("  Method=%c  Rep=%d  Tput=%.3f Mops/s  "
           "P50=%.2f P99=%.2f P999=%.2f [µs]  "
           "DRAM=%.2f MiB  Util=%.1f%%  "
           "MigIn=%llu MigOut=%llu\n",
           r.method, r.repeat, r.throughput_mops,
           r.p50_us, r.p99_us, r.p999_us,
           r.dram_usage_bytes / 1048576.0,
           r.effective_utilization * 100.0,
           (unsigned long long)r.mig.migrations_to_local,
           (unsigned long long)r.mig.migrations_to_remote);
}

// ─────────────────────────────────────────────────────────────
// Main
// ─────────────────────────────────────────────────────────────

int main(int argc, char** argv) {
    Config cfg = parse_args(argc, argv);

    printf("=== Tiered-Memory Index Migration Benchmark ===\n");
    printf("NUMA available: %s  (%d nodes)\n",
           numa_utils::available() ? "YES" : "NO (simulated)",
           numa_utils::num_nodes());
    printf("Dataset       : %s\n",
           cfg.dataset.empty() ? "(synthetic)" : cfg.dataset.c_str());
    printf("Max keys      : %zu\n", cfg.max_keys);
    printf("Queries       : %zu × %d repeats\n",
           cfg.n_queries, cfg.repeats);
    printf("Workload      : %s (θ=%.2f)\n",
           cfg.workload.c_str(), cfg.theta);
    printf("DRAM budget   : %.0f%% of index size\n",
           cfg.dram_budget_pct);
    printf("Scan period   : %zu queries\n", cfg.scan_period);
    printf("Hot mult      : %.1f×\n", cfg.hot_mult);
    printf("Methods       : ");
    for (char m : cfg.methods) printf("%c ", m);
    printf("\n\n");

    // ── Load keys ────────────────────────────────────────────
    printf("[1/3] Loading dataset...\n");
    std::vector<uint64_t> keys;
    if (!cfg.dataset.empty()) {
        try { keys = workload::SOSDLoader::load(
                         cfg.dataset, cfg.max_keys); }
        catch (const std::exception& e) {
            printf("  WARN: %s – using synthetic\n", e.what());
            keys = workload::SOSDLoader::synthetic_lognormal(
                       cfg.max_keys);
        }
    } else {
        keys = workload::SOSDLoader::synthetic_lognormal(
                   cfg.max_keys);
    }
    printf("  Loaded %zu keys\n", keys.size());

    // ── Build queries ────────────────────────────────────────
    printf("[2/3] Generating workload...\n");
    workload::WorkloadParams wp;
    if      (cfg.workload == "ycsb_c") wp = workload::presets::ycsb_c(cfg.n_queries, cfg.theta);
    else if (cfg.workload == "ycsb_a") wp = workload::presets::ycsb_a(cfg.n_queries);
    else if (cfg.workload == "mixed")  wp = workload::presets::mixed(cfg.n_queries, cfg.theta);
    else {
        printf("  Unknown workload '%s', defaulting to ycsb_c\n",
               cfg.workload.c_str());
        wp = workload::presets::ycsb_c(cfg.n_queries, cfg.theta);
    }
    auto queries = workload::WorkloadBuilder::build(keys, wp);
    printf("  Generated %zu queries\n", queries.size());

    // ── Run experiments ──────────────────────────────────────
    printf("[3/3] Running experiments...\n\n");

    std::vector<RunResult> all_results;

    for (char method : cfg.methods) {
        printf("--- Method %c ---\n", method);
        for (int rep = 1; rep <= cfg.repeats; ++rep) {
            auto r = run_method(method, rep, keys, queries, cfg);
            print_result(r);
            all_results.push_back(r);
        }
        printf("\n");
    }

    // ── Write CSV ────────────────────────────────────────────
    std::string csv_path = cfg.output + "benchmark_results.csv";
    {
        stats::CSVWriter csv(csv_path);
        csv.header({"method", "repeat", "n_queries",
                    "elapsed_s", "throughput_mops",
                    "p50_us", "p99_us", "p999_us", "mean_us",
                    "dram_usage_bytes", "effective_utilization",
                    "migrations_to_local", "migrations_to_remote",
                    "bytes_migrated_in", "bytes_migrated_out",
                    "total_migration_us"});
        for (auto& r : all_results)
            csv.row(std::string(1, r.method).c_str(),
                    (long long)r.repeat,
                    (long long)r.n_queries,
                    r.elapsed_s, r.throughput_mops,
                    r.p50_us, r.p99_us, r.p999_us, r.mean_us,
                    r.dram_usage_bytes, r.effective_utilization,
                    (long long)r.mig.migrations_to_local,
                    (long long)r.mig.migrations_to_remote,
                    (long long)r.mig.bytes_migrated_in,
                    (long long)r.mig.bytes_migrated_out,
                    r.mig.total_migration_us);
    }

    printf("Results written to %s\n", csv_path.c_str());
    return 0;
}
