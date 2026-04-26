#pragma once

/**
 * workload.hpp
 *
 * Workload utilities:
 *   - SOSDLoader      : load binary SOSD datasets (books, osm, wiki, …)
 *   - ZipfianGen      : Zipfian key sampling (Zipf-Mandelbrot)
 *   - UniformGen      : uniform random key sampling
 *   - WorkloadBuilder : assemble a sequence of {op, key} pairs
 *                       mirroring YCSB workload A / C
 */

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

namespace workload {

// ─────────────────────────────────────────────────────────────
// SOSD binary dataset loader
// ─────────────────────────────────────────────────────────────

// SOSD files: 8-byte little-endian count, then N × 8-byte uint64 keys.
// Download: https://github.com/learnedsystems/SOSD
//   bash scripts/download.sh
//   datasets: books_200M_uint64, osm_cellids_200M_uint64, etc.

struct SOSDLoader {
    static std::vector<uint64_t> load(const std::string& path,
                                       size_t max_keys = 0) {
        FILE* f = fopen(path.c_str(), "rb");
        if (!f)
            throw std::runtime_error("Cannot open dataset: " + path);

        uint64_t n = 0;
        if (fread(&n, sizeof(n), 1, f) != 1) {
            fclose(f);
            throw std::runtime_error("Malformed SOSD file: " + path);
        }

        if (max_keys > 0 && n > max_keys) n = max_keys;
        std::vector<uint64_t> keys(n);

        size_t got = fread(keys.data(), sizeof(uint64_t), n, f);
        fclose(f);
        if (got != n)
            throw std::runtime_error("Short read from: " + path);

        // SOSD keys must be sorted
        if (!std::is_sorted(keys.begin(), keys.end()))
            std::sort(keys.begin(), keys.end());

        return keys;
    }

    // Generate a synthetic dataset (no file needed) for testing.
    // Distribution: "books"-like lognormal.
    static std::vector<uint64_t> synthetic_lognormal(
            size_t n, double mean = 18.0, double sigma = 2.0,
            uint64_t seed = 42) {
        std::mt19937_64 rng(seed);
        std::lognormal_distribution<double> dist(mean, sigma);
        std::vector<uint64_t> keys(n);
        for (auto& k : keys)
            k = static_cast<uint64_t>(dist(rng));
        std::sort(keys.begin(), keys.end());
        keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
        return keys;
    }

    // Dense integer dataset (trivial, good for unit tests)
    static std::vector<uint64_t> synthetic_dense(size_t n,
                                                   uint64_t start = 0) {
        std::vector<uint64_t> keys(n);
        for (size_t i = 0; i < n; ++i) keys[i] = start + i;
        return keys;
    }
};

// ─────────────────────────────────────────────────────────────
// Zipfian generator (Zipf-Mandelbrot, theta ∈ (0,1))
// ─────────────────────────────────────────────────────────────

class ZipfianGen {
    size_t   n;
    double   theta;
    double   zeta_n;
    double   eta;
    std::mt19937_64 rng;
    std::uniform_real_distribution<double> unif{0.0, 1.0};

    static double zeta(size_t n, double theta) {
        double sum = 0.0;
        // Approximation for large n (avoids O(n) loop)
        // Euler–Maclaurin approximation: sum ≈ n^(1-θ)/(1-θ) + 0.5 + …
        if (n > 1000000) {
            double t = 1.0 - theta;
            sum = std::pow((double)n, t) / t + 0.5 +
                  theta / (12.0 * std::pow((double)n, theta));
        } else {
            for (size_t i = 1; i <= n; ++i)
                sum += 1.0 / std::pow((double)i, theta);
        }
        return sum;
    }

public:
    ZipfianGen(size_t n, double theta, uint64_t seed = 42)
        : n(n), theta(theta), rng(seed) {
        if (theta <= 0.0 || theta >= 1.0)
            throw std::invalid_argument("theta must be in (0,1)");
        zeta_n = zeta(n, theta);
        double zeta2 = zeta(2, theta);
        eta = (1.0 - std::pow(2.0 / (double)n, 1.0 - theta)) /
              (1.0 - zeta2 / zeta_n);
    }

    size_t next() {
        double u  = unif(rng);
        double uz = u * zeta_n;
        if (uz < 1.0)  return 0;
        if (uz < 1.0 + std::pow(0.5, theta)) return 1;
        return static_cast<size_t>(
            (double)n * std::pow(eta * u - eta + 1.0,
                                  1.0 / (1.0 - theta)));
    }

    void reseed(uint64_t seed) { rng.seed(seed); }
};

// ─────────────────────────────────────────────────────────────
// Uniform generator
// ─────────────────────────────────────────────────────────────

class UniformGen {
    size_t n;
    std::mt19937_64 rng;
    std::uniform_int_distribution<size_t> dist;
public:
    UniformGen(size_t n, uint64_t seed = 42)
        : n(n), rng(seed), dist(0, n - 1) {}
    size_t next() { return dist(rng); }
    void reseed(uint64_t seed) { rng.seed(seed); dist.reset(); }
};

// ─────────────────────────────────────────────────────────────
// Operation type
// ─────────────────────────────────────────────────────────────

enum class Op : uint8_t { LOOKUP = 0, INSERT = 1, RANGE = 2 };

struct Query {
    Op       op;
    uint64_t key;
    uint32_t range_len;  // only for RANGE
};

// ─────────────────────────────────────────────────────────────
// Workload builder
// ─────────────────────────────────────────────────────────────

struct WorkloadParams {
    // Fractions (must sum to 1.0)
    double read_frac   = 1.0;   // YCSB C: 100% read
    double insert_frac = 0.0;
    double range_frac  = 0.0;

    // Access distribution for reads
    enum class Dist { ZIPFIAN, UNIFORM } dist = Dist::ZIPFIAN;
    double zipf_theta = 0.99;

    size_t n_queries = 10'000'000;
    uint64_t seed    = 42;
};

class WorkloadBuilder {
public:
    // Build a query sequence over keys[].
    // Queries reference indices into keys[], not raw key values,
    // so the caller decides the actual key via keys[query.key].
    static std::vector<Query> build(
            const std::vector<uint64_t>& keys,
            const WorkloadParams& p) {

        if (keys.empty())
            throw std::invalid_argument("keys must not be empty");

        std::vector<Query> qs;
        qs.reserve(p.n_queries);

        std::mt19937_64 rng(p.seed);
        std::uniform_real_distribution<double> op_rng(0.0, 1.0);

        // Key index generators
        ZipfianGen zipf(keys.size(), p.zipf_theta, p.seed ^ 0xDEAD);
        UniformGen unif(keys.size(), p.seed ^ 0xBEEF);

        for (size_t i = 0; i < p.n_queries; ++i) {
            double r = op_rng(rng);
            Op op;
            if (r < p.read_frac)
                op = Op::LOOKUP;
            else if (r < p.read_frac + p.insert_frac)
                op = Op::INSERT;
            else
                op = Op::RANGE;

            size_t idx = (p.dist == WorkloadParams::Dist::ZIPFIAN)
                             ? zipf.next()
                             : unif.next();

            Query q;
            q.op        = op;
            q.key       = keys[idx];
            q.range_len = (op == Op::RANGE) ? 100 : 0;
            qs.push_back(q);
        }
        return qs;
    }

    // Save queries to a binary file for reproducibility.
    // Format: 8-byte count, then N × (1-byte op + 8-byte key + 4-byte range)
    static void save(const std::vector<Query>& qs,
                     const std::string& path) {
        FILE* f = fopen(path.c_str(), "wb");
        if (!f) throw std::runtime_error("Cannot write: " + path);
        uint64_t n = qs.size();
        fwrite(&n, 8, 1, f);
        fwrite(qs.data(), sizeof(Query), n, f);
        fclose(f);
    }

    static std::vector<Query> load(const std::string& path) {
        FILE* f = fopen(path.c_str(), "rb");
        if (!f) throw std::runtime_error("Cannot open: " + path);
        uint64_t n = 0;
        fread(&n, 8, 1, f);
        std::vector<Query> qs(n);
        fread(qs.data(), sizeof(Query), n, f);
        fclose(f);
        return qs;
    }
};

// ─────────────────────────────────────────────────────────────
// Pre-defined YCSB-like workload presets
// ─────────────────────────────────────────────────────────────

namespace presets {

// YCSB C: 100% read, Zipfian θ=0.99 (read-heavy benchmark)
inline WorkloadParams ycsb_c(size_t n_queries = 10'000'000,
                               double theta = 0.99) {
    WorkloadParams p;
    p.read_frac   = 1.0;
    p.insert_frac = 0.0;
    p.dist        = WorkloadParams::Dist::ZIPFIAN;
    p.zipf_theta  = theta;
    p.n_queries   = n_queries;
    return p;
}

// YCSB A: 50% read, 50% insert, uniform
inline WorkloadParams ycsb_a(size_t n_queries = 10'000'000) {
    WorkloadParams p;
    p.read_frac   = 0.5;
    p.insert_frac = 0.5;
    p.dist        = WorkloadParams::Dist::UNIFORM;
    p.n_queries   = n_queries;
    return p;
}

// Mixed: 90% point lookup, 10% range, Zipfian
inline WorkloadParams mixed(size_t n_queries = 10'000'000,
                              double theta = 0.99) {
    WorkloadParams p;
    p.read_frac   = 0.9;
    p.range_frac  = 0.1;
    p.dist        = WorkloadParams::Dist::ZIPFIAN;
    p.zipf_theta  = theta;
    p.n_queries   = n_queries;
    return p;
}

} // namespace presets
} // namespace workload
