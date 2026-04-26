/**
 * exp_hotness_distribution.cpp
 *
 * PRE-EXPERIMENT (must run first)
 * ================================
 * Validates the core assumption of the paper:
 *   "Hot segments are scattered across many pages, so page-granularity
 *    migration drags in large amounts of cold data."
 *
 * What it measures:
 *   1. Per-segment access count after N Zipfian queries
 *   2. For each 4KB page, the fraction of bytes occupied by hot segs
 *   3. CDF of hot-byte-fraction across pages
 *   4. Comparison with a B+-tree-like node size (512B) as baseline
 *
 * Output:
 *   results/hotness_cdf.csv          – raw per-page hotness fractions
 *   results/hotness_summary.txt      – key statistics
 *
 * Interpretation:
 *   If median hot-fraction < 0.25 → page-granularity wastes > 75%
 *   → node-granularity migration is justified → proceed with paper.
 *   If median hot-fraction > 0.7  → pages are already hot-dense
 *   → revisit motivation.
 */

#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "pgm_index.hpp"
#include "workload.hpp"
#include "stats.hpp"

// ─────────────────────────────────────────────────────────────
// Config
// ─────────────────────────────────────────────────────────────

static const char* DATASET_PATH   = "data/books_200M_uint64";
static const size_t DEFAULT_KEYS   = 1'000'000;   // 1M default (overridable)
static const size_t N_WARMUP       = 10'000;
static const size_t N_QUERIES      = 200'000;
static const double ZIPF_THETA     = 0.99;
static const double HOT_MULTIPLIER = 2.0;
static const size_t PAGE_SIZE      = 4096;

// ─────────────────────────────────────────────────────────────
// Helpers
// ─────────────────────────────────────────────────────────────

static uintptr_t page_base(const void* ptr) {
    return reinterpret_cast<uintptr_t>(ptr) & ~(uintptr_t)(PAGE_SIZE - 1);
}

// ─────────────────────────────────────────────────────────────
// Main
// ─────────────────────────────────────────────────────────────

int main(int argc, char** argv) {
    // CLI: [dataset_path] [max_keys] [n_queries]
    const char* dataset = (argc > 1) ? argv[1] : DATASET_PATH;
    size_t max_keys  = (argc > 2) ? std::stoull(argv[2]) : DEFAULT_KEYS;
    size_t n_queries = (argc > 3) ? std::stoull(argv[3]) : N_QUERIES;

    printf("=== Pre-experiment: Hotness Spatial Distribution ===\n");
    printf("Dataset  : %s\n", dataset);
    printf("Max keys : %zu\n", max_keys);
    printf("Queries  : %zu  (Zipf θ=%.2f)\n", n_queries, ZIPF_THETA);
    printf("\n");

    // ── 1. Load dataset ──────────────────────────────────────
    printf("[1/5] Loading dataset...\n");
    std::vector<uint64_t> keys;
    try {
        keys = workload::SOSDLoader::load(dataset, max_keys);
    } catch (const std::exception& e) {
        printf("  WARNING: %s\n", e.what());
        printf("  Using synthetic lognormal dataset (%zu keys)\n", max_keys);
        keys = workload::SOSDLoader::synthetic_lognormal(max_keys);
    }
    printf("  Loaded %zu keys\n", keys.size());

    // ── 2. Build PGM-Index ───────────────────────────────────
    printf("[2/5] Building PGM-Index (ε=64)...\n");
    pgm::PGMIndex<uint64_t, 64> idx(keys.begin(), keys.end(),
                                     keys.size());
    size_t n_segs = idx.num_segments();
    size_t idx_bytes = idx.size_in_bytes();
    printf("  Segments: %zu  |  Index size: %.2f MiB\n",
           n_segs, idx_bytes / 1048576.0);

    // ── 3. Run warmup + queries ──────────────────────────────
    printf("[3/5] Running %zu warmup + %zu measurement queries...\n",
           N_WARMUP, n_queries);

    workload::ZipfianGen gen(keys.size(), ZIPF_THETA);

    // Warmup (not counted)
    for (size_t i = 0; i < N_WARMUP; ++i) {
        auto k = keys[gen.next()];
        auto [pos, lo, hi] = idx.find_approximate_position(k);
        (void)pos; (void)lo; (void)hi;
    }

    // Reset counters after warmup
    for (auto& lv : idx.levels)
        for (auto* s : lv.segs)
            s->access_count.store(0, std::memory_order_relaxed);

    // Measurement
    for (size_t i = 0; i < n_queries; ++i) {
        auto k = keys[gen.next()];
        auto [pos, lo, hi] = idx.find_approximate_position(k);
        (void)pos; (void)lo; (void)hi;
    }
    printf("  Done.\n");

    // ── 4. Analyze hotness distribution ─────────────────────
    printf("[4/5] Analyzing hotness distribution...\n");

    // Collect all segments across all levels
    struct SegInfo {
        const pgm::Segment<uint64_t>* ptr;
        uint32_t access_count;
        uintptr_t page;
    };
    std::vector<SegInfo> infos;
    infos.reserve(n_segs);

    uint64_t total_count = 0;
    for (auto& lv : idx.levels) {
        for (auto* s : lv.segs) {
            uint32_t cnt = s->access_count.load(
                               std::memory_order_relaxed);
            infos.push_back({s, cnt, page_base(s)});
            total_count += cnt;
        }
    }

    double avg_count = (double)total_count / infos.size();
    double threshold = avg_count * HOT_MULTIPLIER;

    size_t n_hot = 0;
    for (auto& info : infos)
        if (info.access_count > threshold) ++n_hot;

    printf("  Total access count  : %llu\n", (unsigned long long)total_count);
    printf("  Average per segment : %.2f\n", avg_count);
    printf("  Hot threshold       : %.2f\n", threshold);
    printf("  Hot segments        : %zu / %zu  (%.1f%%)\n",
           n_hot, infos.size(), 100.0 * n_hot / infos.size());

    // Group segments by page
    // page → {total_bytes, hot_bytes}
    std::map<uintptr_t, std::pair<size_t, size_t>> pages;
    for (auto& info : infos) {
        auto& [total, hot] = pages[info.page];
        total += sizeof(pgm::Segment<uint64_t>);
        if (info.access_count > threshold)
            hot += sizeof(pgm::Segment<uint64_t>);
    }

    // Candidate migration pages: pages that contain at least one hot segment.
    // Both hot_fraction and cold_drag use full 4KB page bytes in denominator,
    // which matches actual page migration cost.
    std::vector<double> hot_fractions;
    hot_fractions.reserve(pages.size());
    size_t pages_with_any_hot = 0;
    size_t candidate_total_bytes = 0;  // full migrated page bytes
    size_t candidate_hot_bytes = 0;
    for (auto& [pg, bw] : pages) {
        if (bw.second == 0) continue;
        double frac = std::min(1.0, (double)bw.second / PAGE_SIZE);
        hot_fractions.push_back(frac);
        ++pages_with_any_hot;
        candidate_total_bytes += PAGE_SIZE;
        candidate_hot_bytes += bw.second;
    }
    std::sort(hot_fractions.begin(), hot_fractions.end());

    auto pct = [&](double p) -> double {
        if (hot_fractions.empty()) return 0.0;
        size_t idx2 = (size_t)(p / 100.0 * hot_fractions.size());
        idx2 = std::min(idx2, hot_fractions.size() - 1);
        return hot_fractions[idx2];
    };

    printf("\n  === Page-level hot-fraction statistics ===\n");
    printf("  Total pages touched     : %zu\n", pages.size());
    printf("  Candidate migration pages (with hot seg): "
           "%zu (%.1f%%)\n",
           pages_with_any_hot,
           100.0 * pages_with_any_hot / pages.size());
    printf("  Median hot fraction     : %.3f\n", pct(50));
    printf("  P25  hot fraction       : %.3f\n", pct(25));
    printf("  P75  hot fraction       : %.3f\n", pct(75));
    printf("  P90  hot fraction       : %.3f\n", pct(90));
    printf("  Mean hot fraction       : %.3f\n",
           [&]() {
               double s = 0;
               for (double f : hot_fractions) s += f;
               return hot_fractions.empty() ? 0.0
                                            : s / hot_fractions.size();
           }());

    // Estimate cold-drag for page migration on candidate migration pages.
    double median_frac = pct(50);
    double cold_drag = 0.0;
    if (candidate_total_bytes > 0)
        cold_drag = 1.0 -
            (double)candidate_hot_bytes / candidate_total_bytes;
    printf("\n  Estimated cold-data drag (page migration): %.1f%%\n",
           cold_drag * 100.0);
    if (cold_drag > 0.70)
        printf("  → RESULT: Strong motivation for node-granularity "
               "migration (>70%% waste).\n");
    else if (cold_drag > 0.40)
        printf("  → RESULT: Moderate motivation. Node-granularity "
               "migration likely beneficial.\n");
    else
        printf("  → RESULT: Weak motivation. Hot segments tend to "
               "cluster; page-granularity may suffice.\n");

    // ── 5. Write CSV ─────────────────────────────────────────
    printf("\n[5/5] Writing results...\n");

    {
        // Per-candidate-page CSV (contains at least one hot segment)
        stats::CSVWriter csv("results/hotness_cdf.csv");
        csv.header({"page_rank", "hot_fraction"});
        for (size_t i = 0; i < hot_fractions.size(); ++i)
            csv.row((long long)i,
                    hot_fractions[i]);
    }

    {
        // Per-segment CSV (for per-level analysis)
        stats::CSVWriter csv("results/hotness_per_segment.csv");
        csv.header({"level", "seg_idx", "access_count",
                    "is_hot", "page_offset"});
        size_t lv_i = 0;
        for (auto& lv : idx.levels) {
            for (size_t si = 0; si < lv.segs.size(); ++si) {
                auto* s = lv.segs[si];
                uint32_t cnt = s->access_count.load(
                    std::memory_order_relaxed);
                csv.row((long long)lv_i, (long long)si,
                        (long long)cnt,
                        (long long)(cnt > threshold ? 1 : 0),
                        (long long)(reinterpret_cast<uintptr_t>(s) %
                                    PAGE_SIZE));
            }
            ++lv_i;
        }
    }

    {
        // Summary text
        FILE* f = fopen("results/hotness_summary.txt", "w");
        if (f) {
            fprintf(f, "dataset=%s\n", dataset);
            fprintf(f, "n_keys=%zu\n", keys.size());
            fprintf(f, "n_queries=%zu\n", n_queries);
            fprintf(f, "zipf_theta=%.2f\n", ZIPF_THETA);
            fprintf(f, "n_segments=%zu\n", n_segs);
            fprintf(f, "hot_threshold=%.2f\n", threshold);
            fprintf(f, "n_hot=%zu\n", n_hot);
            fprintf(f, "hot_pct=%.4f\n",
                    (double)n_hot / infos.size());
            fprintf(f, "median_hot_fraction=%.4f\n", pct(50));
            fprintf(f, "cold_drag=%.4f\n", cold_drag);
            fclose(f);
        }
    }

    printf("  results/hotness_cdf.csv\n");
    printf("  results/hotness_per_segment.csv\n");
    printf("  results/hotness_summary.txt\n");
    printf("\nPre-experiment complete.\n");
    return 0;
}
