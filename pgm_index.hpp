#pragma once

/**
 * pgm_index.hpp
 * 
 * Modified PGM-Index with per-segment access counting and
 * NUMA-aware node-granularity migration support.
 *
 * Changes from upstream (github.com/gvinciguerra/PGM-index):
 *   1. Segment stores atomic access_count + numa_node fields
 *   2. Segments stored as pointer array (not contiguous vector)
 *      to allow independent per-segment NUMA placement
 *   3. find_approximate_position() calls seg->record_access()
 *   4. NodeMigrator friend class can read/write internal state
 *
 * Original paper: Ferragina & Vinciguerra, PVLDB 2020.
 */

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <limits>
#include <memory>
#include <new>
#include <stdexcept>
#include <utility>
#include <vector>

#include "numa_utils.hpp"

namespace pgm {

// ─────────────────────────────────────────────────────────────
// Piecewise linear model (internal helper)
// ─────────────────────────────────────────────────────────────

template <typename X, typename Y>
class OptimalPiecewiseLinearModel {
    using SX = int64_t;
    using SY = int64_t;

    struct Point { SX x; SY y; };

    const Y epsilon;
    std::vector<Point> lower, upper;
    X first_x{};
    long long lower_y{}, upper_y{};
    size_t points_in_hull{};
    Point rectangle[4]{};

    auto cross(const Point& O, const Point& A, const Point& B) const {
        auto OA = A.x - O.x, OB = B.x - O.x;
        auto OAy = A.y - O.y, OBy = B.y - O.y;
        return ((__int128)OA * OBy) - ((__int128)OB * OAy);
    }

public:
    class CanonicalSegment {
        friend class OptimalPiecewiseLinearModel;
        Point rectangle[4];
        X first;
    public:
        CanonicalSegment() = default;
        CanonicalSegment(const Point r[4], X first)
            : first(first) { std::copy(r, r + 4, rectangle); }

        bool one_point() const {
            return rectangle[0].x == rectangle[2].x &&
                   rectangle[1].x == rectangle[3].x;
        }

        std::pair<long double, long double> get_intersection() const {
            auto& p0 = rectangle[0]; auto& p1 = rectangle[1];
            auto& p2 = rectangle[2]; auto& p3 = rectangle[3];
            if (one_point()) return {(long double)p0.x, (long double)p0.y};
            auto slope1 = (long double)(p2.y - p0.y) / (p2.x - p0.x);
            auto slope2 = (long double)(p3.y - p1.y) / (p3.x - p1.x);
            auto inter1 = p0.y - slope1 * p0.x;
            auto inter2 = p1.y - slope2 * p1.x;
            auto x = (inter2 - inter1) / (slope1 - slope2);
            return {x, slope1 * x + inter1};
        }

        std::pair<double, double> get_floating_point_segment(const X& origin) const {
            if (one_point()) return {0, (double)rectangle[0].y};
            auto [x, y] = get_intersection();
            auto slope = rectangle[1].x == rectangle[3].x
                ? 0.0L : (long double)(rectangle[3].y - rectangle[1].y) /
                         (rectangle[3].x - rectangle[1].x);
            auto intercept = y - slope * x;
            auto slope_f   = (double)slope;
            auto inter_f   = (double)(intercept + slope * (origin - x));
            return {slope_f, inter_f};
        }

        X get_first_x() const { return first; }
    };

    explicit OptimalPiecewiseLinearModel(Y epsilon) : epsilon(epsilon) {
        lower.reserve(1 << 16);
        upper.reserve(1 << 16);
    }

    bool add_point(const X& x, const Y& y) {
        if (points_in_hull > 0 && x <= first_x)
            throw std::invalid_argument("Points not in order");

        SX xx = x; SY yy = y;
        auto max_y = std::numeric_limits<SY>::max();
        auto min_y = std::numeric_limits<SY>::lowest();
        const SY epsilon_sy = static_cast<SY>(epsilon);
        Point p1{xx, yy >= max_y - epsilon_sy ? max_y : yy + epsilon_sy};
        Point p2{xx, yy <= min_y + epsilon_sy ? min_y : yy - epsilon_sy};

        if (points_in_hull == 0) {
            first_x = x;
            rectangle[0] = p1; rectangle[1] = p2;
            rectangle[2] = p1; rectangle[3] = p2;
            upper.clear(); lower.clear();
            upper.push_back(p1); lower.push_back(p2);
            upper_y = lower_y = yy;
            ++points_in_hull;
            return true;
        }
        if (points_in_hull == 1) {
            rectangle[2] = p2; rectangle[3] = p1;
            upper.push_back(p1); lower.push_back(p2);
            ++points_in_hull;
            return true;
        }

        bool outside_line1 = cross(rectangle[0], rectangle[2], p1) < 0;
        bool outside_line2 = cross(rectangle[1], rectangle[3], p2) > 0;

        if (!outside_line1 && !outside_line2) {
            if (p1.y > rectangle[1].y) rectangle[1] = p1;
            if (p2.y < rectangle[0].y) rectangle[0] = p2;
            if (cross(rectangle[0], rectangle[2], p2) < 0) rectangle[2] = p2;
            if (cross(rectangle[1], rectangle[3], p1) > 0) rectangle[3] = p1;
            upper.push_back(p1); lower.push_back(p2);
            ++points_in_hull;
            return true;
        }
        return false;
    }

    CanonicalSegment get_segment() {
        if (points_in_hull == 1) return {rectangle, first_x};
        return {rectangle, first_x};
    }

    void reset() { points_in_hull = 0; }
};

// ─────────────────────────────────────────────────────────────
// Segment with NUMA metadata
// ─────────────────────────────────────────────────────────────

template <typename K>
struct alignas(64) Segment {
    K     key;            // first key covered
    float slope;          // linear model slope
    int32_t intercept;    // linear model intercept

    // ── migration metadata ──────────────────────────────────
    mutable std::atomic<uint32_t> access_count{0};
    mutable int8_t  numa_node{1};  // 0=local DRAM, 1=remote
    mutable uint8_t _pad[3]{};

    Segment() = default;
    Segment(K key, float slope, int32_t intercept)
        : key(key), slope(slope), intercept(intercept) {}

    // Copy constructor (needed when cloning for migration)
    Segment(const Segment& o)
        : key(o.key), slope(o.slope), intercept(o.intercept),
          numa_node(o.numa_node) {
        access_count.store(o.access_count.load(std::memory_order_relaxed),
                           std::memory_order_relaxed);
    }

    // Probabilistic access recording (1/16 sampling → ×16)
    inline void record_access() const {
        // Use lower bits of a thread-local counter for sampling
        static thread_local uint32_t tl_counter = 0;
        if ((++tl_counter & 15u) == 0)
            access_count.fetch_add(16u, std::memory_order_relaxed);
    }

    // Approximate position given a key
    inline size_t predict(const K& k, size_t n) const {
        auto pos = (int64_t)(slope * (k - key)) + intercept;
        return static_cast<size_t>(
            std::max(int64_t(0), std::min(pos, (int64_t)(n - 1))));
    }

    bool operator<(const K& k) const { return key < k; }
    bool operator<(const Segment& s) const { return key < s.key; }
};

// ─────────────────────────────────────────────────────────────
// PGM-Index
// ─────────────────────────────────────────────────────────────

template <typename K, size_t Epsilon = 64, size_t EpsilonRecursive = 4>
class PGMIndex {
public:
    static constexpr size_t epsilon             = Epsilon;
    static constexpr size_t epsilon_recursive   = EpsilonRecursive;

    using SegmentType = Segment<K>;

    // Each level stores heap-allocated segments so they can be
    // placed on different NUMA nodes independently.
    struct Level {
        std::vector<SegmentType*> segs;
        size_t n_elements{0};   // # keys covered by this level

        // Non-copyable
        Level() = default;
        Level(const Level&) = delete;
        Level& operator=(const Level&) = delete;
        Level(Level&&) = default;
        Level& operator=(Level&&) = default;
    };

    std::vector<Level> levels;
    size_t n{0};
    K first_key{}, last_key{};

    // ── internal build helpers ──────────────────────────────

    static constexpr size_t kPageSize = 4096;
    static constexpr size_t kSlabBytes = kPageSize * 64;  // 256 KiB

    struct SlabBlock {
        void*  base{nullptr};
        size_t used{0};
        size_t bytes{0};
        int    node{0};
    };

    std::vector<SlabBlock> slabs;

    static size_t align_up(size_t x, size_t align) {
        return (x + align - 1) & ~(align - 1);
    }

    SegmentType* alloc_segment(int numa_node = 1) {
        const size_t need = sizeof(SegmentType);
        const size_t align = alignof(SegmentType);

        for (auto& slab : slabs) {
            if (slab.node != numa_node) continue;
            size_t off = align_up(slab.used, align);
            if (off + need > slab.bytes) continue;
            slab.used = off + need;
            auto* ptr = reinterpret_cast<SegmentType*>(
                static_cast<char*>(slab.base) + off);
            return new(ptr) SegmentType();
        }

        void* mem = numa_utils::alloc_on_node(kSlabBytes, numa_node);
        if (!mem)
            throw std::bad_alloc();

        slabs.push_back({mem, 0, kSlabBytes, numa_node});
        auto& slab = slabs.back();
        size_t off = align_up(slab.used, align);
        slab.used = off + need;
        auto* ptr = reinterpret_cast<SegmentType*>(
            static_cast<char*>(slab.base) + off);
        return new(ptr) SegmentType();
    }

    bool is_slab_segment(const SegmentType* s) const {
        auto addr = reinterpret_cast<uintptr_t>(s);
        for (const auto& slab : slabs) {
            auto begin = reinterpret_cast<uintptr_t>(slab.base);
            auto end = begin + slab.bytes;
            if (addr >= begin && addr < end)
                return true;
        }
        return false;
    }

    template <typename RandomIt>
    void build(RandomIt first, RandomIt last, size_t data_size,
               int initial_node) {
        n = data_size;
        if (n == 0) return;

        first_key = *first;
        last_key  = *std::prev(last);

        // Build bottom level
        {
            OptimalPiecewiseLinearModel<K, size_t> model(Epsilon);
            Level lv;
            lv.n_elements = n;

            size_t i = 0;
            auto it = first;
            while (it != last) {
                auto& seg_model = model;
                bool added = seg_model.add_point(*it, i);
                if (!added) {
                    auto cs = seg_model.get_segment();
                    auto [sl, inter] = cs.get_floating_point_segment(cs.get_first_x());
                    auto* s = alloc_segment(initial_node);
                    s->key       = cs.get_first_x();
                    s->slope     = static_cast<float>(sl);
                    s->intercept = static_cast<int32_t>(inter);
                    s->numa_node = static_cast<int8_t>(initial_node);
                    lv.segs.push_back(s);
                    seg_model.reset();
                    seg_model.add_point(*it, i);
                }
                ++it; ++i;
            }
            // Last segment
            {
                auto cs = model.get_segment();
                auto [sl, inter] = cs.get_floating_point_segment(cs.get_first_x());
                auto* s = alloc_segment(initial_node);
                s->key       = cs.get_first_x();
                s->slope     = static_cast<float>(sl);
                s->intercept = static_cast<int32_t>(inter);
                s->numa_node = static_cast<int8_t>(initial_node);
                lv.segs.push_back(s);
            }
            levels.push_back(std::move(lv));
        }

        // Build upper levels recursively
        while (levels.back().segs.size() > 1) {
            auto& prev = levels.back();
            OptimalPiecewiseLinearModel<K, size_t> model(EpsilonRecursive);
            Level lv;
            lv.n_elements = prev.segs.size();

            size_t i = 0;
            for (auto* seg : prev.segs) {
                bool added = model.add_point(seg->key, i);
                if (!added) {
                    auto cs = model.get_segment();
                    auto [sl, inter] = cs.get_floating_point_segment(cs.get_first_x());
                    auto* s = alloc_segment(initial_node);
                    s->key       = cs.get_first_x();
                    s->slope     = static_cast<float>(sl);
                    s->intercept = static_cast<int32_t>(inter);
                    s->numa_node = static_cast<int8_t>(initial_node);
                    lv.segs.push_back(s);
                    model.reset();
                    model.add_point(seg->key, i);
                }
                ++i;
            }
            {
                auto cs = model.get_segment();
                auto [sl, inter] = cs.get_floating_point_segment(cs.get_first_x());
                auto* s = alloc_segment(initial_node);
                s->key       = cs.get_first_x();
                s->slope     = static_cast<float>(sl);
                s->intercept = static_cast<int32_t>(inter);
                s->numa_node = static_cast<int8_t>(initial_node);
                lv.segs.push_back(s);
            }
            levels.push_back(std::move(lv));
        }

        std::reverse(levels.begin(), levels.end()); // top→bottom
    }

public:
    PGMIndex() = default;
    ~PGMIndex() {
        for (auto& lv : levels)
            for (auto* s : lv.segs)
                destroy_segment(s);

        for (auto& slab : slabs)
            numa_utils::free_on_node(slab.base, slab.bytes);
    }

    PGMIndex(const PGMIndex&) = delete;
    PGMIndex& operator=(const PGMIndex&) = delete;
    PGMIndex(PGMIndex&&) = default;
    PGMIndex& operator=(PGMIndex&&) = default;

    template <typename RandomIt>
    PGMIndex(RandomIt first, RandomIt last)
        : PGMIndex(first, last, std::distance(first, last), 1) {}

    template <typename RandomIt>
    PGMIndex(RandomIt first, RandomIt last, size_t data_size,
             int initial_node = 1) {
        build(first, last, data_size, initial_node);
    }

    // ── query ────────────────────────────────────────────────

    struct ApproxPos {
        size_t pos;   // predicted position
        size_t lo;    // search window lo
        size_t hi;    // search window hi
    };

    ApproxPos find_approximate_position(const K& key) const {
        if (levels.empty()) return {0, 0, 0};

        // Top-level lookup
        auto& top = levels[0];
        const SegmentType* seg = nullptr;

        if (top.segs.size() == 1) {
            seg = top.segs[0];
        } else {
            // Binary search for the segment covering key
            auto it = std::upper_bound(top.segs.begin(), top.segs.end(),
                                       key,
                                       [](const K& k, const SegmentType* s) {
                                           return k < s->key;
                                       });
            if (it != top.segs.begin()) --it;
            seg = *it;
        }
        seg->record_access();

        size_t approx = seg->predict(key, top.n_elements);
        size_t lo = approx > Epsilon ? approx - Epsilon : 0;
        size_t hi = std::min(approx + Epsilon + 1, top.n_elements);

        // Descend through levels
        for (size_t lv = 1; lv < levels.size(); ++lv) {
            auto& level = levels[lv];
            lo = std::min(lo, level.segs.size() - 1);
            hi = std::min(hi, level.segs.size());

            auto it = std::upper_bound(
                level.segs.begin() + lo,
                level.segs.begin() + hi,
                key,
                [](const K& k, const SegmentType* s) { return k < s->key; });
            if (it != level.segs.begin() + lo) --it;
            seg = *it;
            seg->record_access();

            approx = seg->predict(key, level.n_elements);
            lo = approx > Epsilon ? approx - Epsilon : 0;
            hi = std::min(approx + Epsilon + 1, level.n_elements);
        }

        return {approx, lo, hi};
    }

    size_t size_in_bytes() const {
        size_t total = 0;
        for (auto& lv : levels)
            total += lv.segs.size() * sizeof(SegmentType);
        return total;
    }

    size_t num_segments() const {
        size_t total = 0;
        for (auto& lv : levels)
            total += lv.segs.size();
        return total;
    }

    void destroy_segment(SegmentType* s) {
        if (!s) return;
        s->~SegmentType();
        if (!is_slab_segment(s))
            numa_utils::free_on_node(s, sizeof(SegmentType));
    }

    size_t height() const { return levels.size(); }
};

} // namespace pgm
