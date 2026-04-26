/**
 * gen_workload.cpp
 *
 * Standalone workload generation tool.
 *
 * Usage:
 *   ./gen_workload --dataset <sosd_file>  \
 *                 --output  <query_file>  \
 *                 --type    ycsb_c|ycsb_a|mixed \
 *                 --theta   0.99          \
 *                 --n       10000000      \
 *                 --max-keys 5000000
 *
 * Output: binary query file readable by WorkloadBuilder::load().
 *
 * Also prints:
 *   - Key access frequency histogram (top-20 hot keys)
 *   - Distribution statistics (unique keys hit, Gini coefficient)
 */

#include <algorithm>
#include <cstdio>
#include <map>
#include <numeric>
#include <string>
#include <vector>

#include "workload.hpp"
#include "stats.hpp"

int main(int argc, char** argv) {
    // Parse CLI
    std::string dataset  = "";
    std::string out_file = "data/queries.bin";
    std::string type     = "ycsb_c";
    double      theta    = 0.99;
    size_t      n        = 5'000'000;
    size_t      max_keys = 5'000'000;

    for (int i = 1; i < argc; ++i) {
        std::string k = argv[i];
        if      (k == "--dataset"  && i+1<argc) dataset  = argv[++i];
        else if (k == "--output"   && i+1<argc) out_file = argv[++i];
        else if (k == "--type"     && i+1<argc) type     = argv[++i];
        else if (k == "--theta"    && i+1<argc) theta    = std::stod(argv[++i]);
        else if (k == "--n"        && i+1<argc) n        = std::stoull(argv[++i]);
        else if (k == "--max-keys" && i+1<argc) max_keys = std::stoull(argv[++i]);
    }

    printf("=== Workload Generator ===\n");
    printf("Type     : %s\n", type.c_str());
    printf("Theta    : %.2f\n", theta);
    printf("Queries  : %zu\n", n);
    printf("Output   : %s\n", out_file.c_str());

    // Load or synthesize keys
    std::vector<uint64_t> keys;
    if (!dataset.empty()) {
        try {
            keys = workload::SOSDLoader::load(dataset, max_keys);
            printf("Dataset  : %s (%zu keys)\n", dataset.c_str(),
                   keys.size());
        } catch (const std::exception& e) {
            printf("WARN: %s – using synthetic\n", e.what());
            keys = workload::SOSDLoader::synthetic_lognormal(max_keys);
        }
    } else {
        printf("Dataset  : synthetic lognormal (%zu keys)\n", max_keys);
        keys = workload::SOSDLoader::synthetic_lognormal(max_keys);
    }

    // Build workload params
    workload::WorkloadParams wp;
    if      (type == "ycsb_c") wp = workload::presets::ycsb_c(n, theta);
    else if (type == "ycsb_a") wp = workload::presets::ycsb_a(n);
    else if (type == "mixed")  wp = workload::presets::mixed(n, theta);
    else {
        printf("Unknown type '%s', using ycsb_c\n", type.c_str());
        wp = workload::presets::ycsb_c(n, theta);
    }

    auto queries = workload::WorkloadBuilder::build(keys, wp);

    // ── Statistics ───────────────────────────────────────────

    // Count how many times each key appears
    std::map<uint64_t, size_t> freq;
    for (auto& q : queries)
        if (q.op == workload::Op::LOOKUP)
            ++freq[q.key];

    // Sort by frequency
    std::vector<std::pair<uint64_t,size_t>> freq_v(freq.begin(), freq.end());
    std::sort(freq_v.begin(), freq_v.end(),
              [](auto& a, auto& b){ return a.second > b.second; });

    printf("\n--- Access distribution ---\n");
    printf("Unique keys accessed : %zu / %zu  (%.1f%%)\n",
           freq.size(), keys.size(),
           100.0 * freq.size() / keys.size());

    size_t total_reads = 0;
    for (auto& q : queries)
        if (q.op == workload::Op::LOOKUP) ++total_reads;
    printf("Total reads          : %zu\n", total_reads);

    // Gini coefficient of access frequency
    if (!freq_v.empty()) {
        std::vector<double> cnts;
        for (auto& p : freq_v) cnts.push_back((double)p.second);
        std::sort(cnts.begin(), cnts.end());
        double n_d = cnts.size(), sum_rank = 0;
        for (size_t i = 0; i < cnts.size(); ++i)
            sum_rank += (2*(i+1) - n_d - 1) * cnts[i];
        double gini = sum_rank /
            (n_d * std::accumulate(cnts.begin(), cnts.end(), 0.0));
        printf("Gini coefficient     : %.4f  "
               "(1.0=maximally skewed)\n", gini);
    }

    // Top-20 hot keys
    printf("\nTop-20 hot keys:\n");
    printf("  %-20s  %s\n", "key", "count");
    for (size_t i = 0; i < std::min((size_t)20, freq_v.size()); ++i)
        printf("  %-20llu  %zu\n",
               (unsigned long long)freq_v[i].first,
               freq_v[i].second);

    // Op mix
    size_t n_lookup=0, n_insert=0, n_range=0;
    for (auto& q : queries) {
        if (q.op == workload::Op::LOOKUP) ++n_lookup;
        else if (q.op == workload::Op::INSERT) ++n_insert;
        else ++n_range;
    }
    printf("\nOp mix: LOOKUP=%zu  INSERT=%zu  RANGE=%zu\n",
           n_lookup, n_insert, n_range);

    // ── Save ─────────────────────────────────────────────────
    workload::WorkloadBuilder::save(queries, out_file);
    printf("\nSaved %zu queries to %s\n", queries.size(),
           out_file.c_str());

    // ── Also save CSV version of access frequency for plotting ──
    {
        stats::CSVWriter csv("results/access_frequency.csv");
        csv.header({"rank", "key", "count", "cumulative_pct"});
        double cumsum = 0;
        for (size_t i = 0;
             i < std::min((size_t)10000, freq_v.size()); ++i) {
            cumsum += (double)freq_v[i].second / total_reads * 100.0;
            csv.row((long long)i,
                    (long long)freq_v[i].first,
                    (long long)freq_v[i].second,
                    cumsum);
        }
    }
    printf("Access frequency CSV: results/access_frequency.csv\n");
    return 0;
}
