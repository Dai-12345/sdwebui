#pragma once

/**
 * migration.hpp
 *
 * Two migration strategies:
 *
 *   PageMigrator   – Method C: 4 KB page granularity via move_pages()
 *   NodeMigrator   – Method D: per-Segment granularity via RCU-style
 *                              pointer swap + numa_alloc_onnode()
 *
 * Both implement the same interface:
 *
 *   void maybe_migrate(PGMIndex&, size_t query_count)
 *   MigrationStats get_stats() const
 *   void reset_stats()
 */

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <set>
#include <thread>
#include <unordered_map>
#include <vector>

#include "pgm_index.hpp"
#include "numa_utils.hpp"

namespace migration {

// ─────────────────────────────────────────────────────────────
// Statistics collected by every migrator
// ─────────────────────────────────────────────────────────────

struct MigrationStats {
    uint64_t migrations_to_local   = 0;  // segments/pages → local DRAM
    uint64_t migrations_to_remote  = 0;  // evictions → remote
    uint64_t bytes_migrated_in     = 0;
    uint64_t bytes_migrated_out    = 0;
    uint64_t migration_calls       = 0;  // how many times maybe_migrate ran
    uint64_t segments_scanned      = 0;
    double   total_migration_us    = 0;  // wall-time spent migrating

    void merge(const MigrationStats& o) {
        migrations_to_local  += o.migrations_to_local;
        migrations_to_remote += o.migrations_to_remote;
        bytes_migrated_in    += o.bytes_migrated_in;
        bytes_migrated_out   += o.bytes_migrated_out;
        migration_calls      += o.migration_calls;
        segments_scanned     += o.segments_scanned;
        total_migration_us   += o.total_migration_us;
    }
};

// ─────────────────────────────────────────────────────────────
// Configuration shared by both migrators
// ─────────────────────────────────────────────────────────────

struct MigrationConfig {
    // NUMA node IDs
    int local_node  = 0;
    int remote_node = 1;

    // DRAM capacity budget (bytes).  0 = unlimited (no eviction).
    size_t dram_budget = 0;

    // Hot threshold: a segment is "hot" when its access_count
    // exceeds (average * hot_multiplier).
    double hot_multiplier = 2.0;

    // High-watermark: evict coldest segments when local usage
    // exceeds (dram_budget * high_watermark).
    double high_watermark = 0.85;

    // Scan period: run maybe_migrate() every N queries.
    size_t scan_period = 1000;

    // After scanning, reset counters to implement a sliding window.
    bool reset_counters = true;
};

// ─────────────────────────────────────────────────────────────
// Method C – Page-granularity migrator
// ─────────────────────────────────────────────────────────────

template <typename K, size_t Eps, size_t EpsRec>
class PageMigrator {
    using Index    = pgm::PGMIndex<K, Eps, EpsRec>;
    using SegType  = pgm::Segment<K>;

    MigrationConfig cfg;
    MigrationStats  stats;
    size_t          local_usage = 0;  // bytes currently in local DRAM
    std::mutex      mtx;

    // Page-aligned address of a pointer
    static void* page_of(const void* ptr) {
        return reinterpret_cast<void*>(
            reinterpret_cast<uintptr_t>(ptr) & ~(uintptr_t)(4095));
    }

public:
    explicit PageMigrator(const MigrationConfig& c) : cfg(c) {}

    const MigrationStats& get_stats()  const { return stats; }
    void                  reset_stats()      { stats = {}; }

    // Called every cfg.scan_period queries.
    void maybe_migrate(Index& idx, size_t /*query_count*/) {
        std::lock_guard<std::mutex> lock(mtx);
        auto t0 = std::chrono::high_resolution_clock::now();
        ++stats.migration_calls;

        // 1. Collect all segments and compute average access count
        std::vector<SegType*> all_segs;
        for (auto& lv : idx.levels)
            for (auto* s : lv.segs)
                all_segs.push_back(s);

        stats.segments_scanned += all_segs.size();
        if (all_segs.empty()) return;

        double avg = 0;
        for (auto* s : all_segs)
            avg += s->access_count.load(std::memory_order_relaxed);
        avg /= all_segs.size();

        // 2. Collect unique pages that contain hot segments
        std::set<void*> hot_pages, cold_local_pages;

        for (auto* s : all_segs) {
            void* pg = page_of(s);
            uint32_t cnt = s->access_count.load(
                               std::memory_order_relaxed);
            if (cnt > avg * cfg.hot_multiplier)
                hot_pages.insert(pg);
            else if (s->numa_node == 0)
                cold_local_pages.insert(pg);
        }

        // 3. Migrate hot pages → local DRAM (if budget allows)
        for (void* pg : hot_pages) {
            bool budget_ok = cfg.dram_budget == 0 ||
                local_usage + 4096 <=
                    (size_t)(cfg.dram_budget * cfg.high_watermark);
            if (!budget_ok) break;
            if (numa_utils::migrate_page(pg, cfg.local_node)) {
                // Mark all segments on this page as local
                for (auto* s : all_segs)
                    if (page_of(s) == pg) s->numa_node = 0;
                local_usage += 4096;
                ++stats.migrations_to_local;
                stats.bytes_migrated_in += 4096;
            }
        }

        // 4. Evict cold local pages if over high-watermark
        if (cfg.dram_budget > 0) {
            for (void* pg : cold_local_pages) {
                if (local_usage <=
                    (size_t)(cfg.dram_budget * cfg.high_watermark))
                    break;
                if (numa_utils::migrate_page(pg, cfg.remote_node)) {
                    for (auto* s : all_segs)
                        if (page_of(s) == pg) s->numa_node = 1;
                    local_usage = local_usage > 4096
                                      ? local_usage - 4096 : 0;
                    ++stats.migrations_to_remote;
                    stats.bytes_migrated_out += 4096;
                }
            }
        }

        // 5. Sliding window: reset counters
        if (cfg.reset_counters)
            for (auto* s : all_segs)
                s->access_count.store(0, std::memory_order_relaxed);

        auto t1 = std::chrono::high_resolution_clock::now();
        stats.total_migration_us +=
            std::chrono::duration<double, std::micro>(t1 - t0).count();
    }
};

// ─────────────────────────────────────────────────────────────
// Method D – Node-granularity migrator (RCU-style)
// ─────────────────────────────────────────────────────────────

template <typename K, size_t Eps, size_t EpsRec>
class NodeMigrator {
    using Index   = pgm::PGMIndex<K, Eps, EpsRec>;
    using SegType = pgm::Segment<K>;

    MigrationConfig cfg;
    MigrationStats  stats;
    size_t          local_usage = 0;
    std::mutex      mtx;

    // Allocate a fresh copy of seg on target_node, then atomically
    // replace the pointer in the index's level vector.
    // RCU grace period: we do not free the old segment immediately;
    // instead we push it onto a pending-free list and free it after
    // a configurable grace period (default: next scan cycle).
    std::vector<std::pair<SegType*, size_t>> pending_free;
    size_t scan_count = 0;

    void rcu_replace(SegType*& slot, int target_node) {
        // Allocate new segment on target_node
        SegType* newSeg = static_cast<SegType*>(
            numa_utils::alloc_on_node(sizeof(SegType), target_node));
        new (newSeg) SegType(*slot);  // copy-construct
        newSeg->numa_node = static_cast<int8_t>(target_node);
        newSeg->access_count.store(
            slot->access_count.load(std::memory_order_relaxed),
            std::memory_order_relaxed);

        SegType* old = slot;
        // Atomic pointer swap (single-word, naturally atomic on x86-64)
        // Full barrier ensures readers see the new segment before we
        // record the old one for deferred freeing.
        __atomic_store_n(&slot, newSeg, __ATOMIC_SEQ_CST);

        // Defer free until next scan (acts as RCU grace period)
        pending_free.push_back({old, scan_count});
    }

    void drain_pending(Index& idx) {
        // Free segments queued from the previous scan cycle
        auto it = pending_free.begin();
        while (it != pending_free.end()) {
            if (scan_count > it->second) {
                idx.destroy_segment(it->first);
                it = pending_free.erase(it);
            } else {
                ++it;
            }
        }
    }

public:
    explicit NodeMigrator(const MigrationConfig& c) : cfg(c) {}

    const MigrationStats& get_stats()  const { return stats; }
    void                  reset_stats()      { stats = {}; }

    void maybe_migrate(Index& idx, size_t /*query_count*/) {
        std::lock_guard<std::mutex> lock(mtx);
        auto t0 = std::chrono::high_resolution_clock::now();
        ++stats.migration_calls;
        ++scan_count;
        drain_pending(idx);

        // 1. Collect segments and compute global average
        struct SegRef { SegType** ptr; };
        std::vector<SegRef> all;
        for (auto& lv : idx.levels)
            for (auto*& s : lv.segs)
                all.push_back({&s});

        stats.segments_scanned += all.size();
        if (all.empty()) return;

        double avg = 0;
        for (auto& r : all)
            avg += (*r.ptr)->access_count.load(
                       std::memory_order_relaxed);
        avg /= all.size();

        double threshold = avg * cfg.hot_multiplier;

        // 2. Sort by access_count descending (for eviction ordering)
        std::sort(all.begin(), all.end(),
                  [](const SegRef& a, const SegRef& b) {
                      return (*a.ptr)->access_count.load(
                                 std::memory_order_relaxed) >
                             (*b.ptr)->access_count.load(
                                 std::memory_order_relaxed);
                  });

        // 3. Promote hot remote segments → local DRAM
        for (auto& r : all) {
            SegType* s = *r.ptr;
            if (s->numa_node == cfg.remote_node) {
                uint32_t cnt = s->access_count.load(
                    std::memory_order_relaxed);
                if (cnt > threshold) {
                    bool budget_ok =
                        cfg.dram_budget == 0 ||
                        local_usage + sizeof(SegType) <=
                            (size_t)(cfg.dram_budget *
                                     cfg.high_watermark);
                    if (!budget_ok) break;
                    rcu_replace(*r.ptr, cfg.local_node);
                    local_usage += sizeof(SegType);
                    ++stats.migrations_to_local;
                    stats.bytes_migrated_in += sizeof(SegType);
                }
            }
        }

        // 4. Evict coldest local segments when over high-watermark
        if (cfg.dram_budget > 0) {
            for (auto it = all.rbegin(); it != all.rend(); ++it) {
                if (local_usage <=
                    (size_t)(cfg.dram_budget * cfg.high_watermark))
                    break;
                SegType* s = *(it->ptr);
                if (s->numa_node == cfg.local_node) {
                    rcu_replace(*(it->ptr), cfg.remote_node);
                    local_usage = local_usage > sizeof(SegType)
                                      ? local_usage - sizeof(SegType) : 0;
                    ++stats.migrations_to_remote;
                    stats.bytes_migrated_out += sizeof(SegType);
                }
            }
        }

        // 5. Sliding window: reset counters
        if (cfg.reset_counters)
            for (auto& r : all)
                (*r.ptr)->access_count.store(
                    0, std::memory_order_relaxed);

        auto t1 = std::chrono::high_resolution_clock::now();
        stats.total_migration_us +=
            std::chrono::duration<double, std::micro>(t1 - t0).count();
    }
};

} // namespace migration
