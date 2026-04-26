#pragma once

/**
 * numa_utils.hpp
 *
 * Thin wrappers around libnuma / move_pages so the rest of the
 * code compiles (with stubs) even when libnuma is absent.
 */

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

#ifdef NUMA_AVAILABLE
#  include <numa.h>
#  include <numaif.h>
#  include <sched.h>
#  include <unistd.h>
#endif

namespace numa_utils {

// ─────────────────────────────────────────────────────────────
// System detection
// ─────────────────────────────────────────────────────────────

inline bool available() {
#ifdef NUMA_AVAILABLE
    return numa_available() >= 0;
#else
    return false;
#endif
}

inline int num_nodes() {
#ifdef NUMA_AVAILABLE
    if (available()) return numa_num_configured_nodes();
#endif
    return 1;
}

inline int node_of_ptr(const void* ptr) {
#ifdef NUMA_AVAILABLE
    if (!available()) return 0;
    int status[1];
    void* pages[1] = {const_cast<void*>(
        reinterpret_cast<const void*>(
            reinterpret_cast<uintptr_t>(ptr) & ~(4095ULL)))};
    if (move_pages(0, 1, pages, nullptr, status, 0) == 0)
        return status[0];
#endif
    return 0;
}

// ─────────────────────────────────────────────────────────────
// Allocation on a specific NUMA node
// ─────────────────────────────────────────────────────────────

inline void* alloc_on_node(size_t bytes, int node) {
#ifdef NUMA_AVAILABLE
    if (available()) {
        void* p = numa_alloc_onnode(bytes, node);
        if (p) { memset(p, 0, bytes); return p; }
    }
#endif
    return calloc(1, bytes);
}

inline void free_on_node(void* ptr, size_t bytes) {
#ifdef NUMA_AVAILABLE
    if (available()) { numa_free(ptr, bytes); return; }
#endif
    free(ptr);
}

// ─────────────────────────────────────────────────────────────
// Page-granularity migration (method C)
// ─────────────────────────────────────────────────────────────

// Move the page containing `ptr` to `target_node`.
// Returns true on success.
inline bool migrate_page(void* ptr, int target_node) {
#ifdef NUMA_AVAILABLE
    if (!available()) return false;
    void* page = reinterpret_cast<void*>(
        reinterpret_cast<uintptr_t>(ptr) & ~(4095ULL));
    void*  pages[1]  = {page};
    int    nodes[1]  = {target_node};
    int    status[1] = {-1};
    long rc = move_pages(0, 1, pages, nodes, status,
                         MPOL_MF_MOVE);
    return rc == 0 && status[0] == target_node;
#else
    (void)ptr; (void)target_node;
    return false;
#endif
}

// Batch page migration.  pages[] must be page-aligned.
// Returns number of successfully migrated pages.
inline size_t migrate_pages_batch(void** pages, size_t count,
                                   int target_node) {
#ifdef NUMA_AVAILABLE
    if (!available() || count == 0) return 0;
    std::vector<int>  nodes(count, target_node);
    std::vector<int>  status(count, -1);
    move_pages(0, count, pages, nodes.data(),
               status.data(), MPOL_MF_MOVE);
    size_t ok = 0;
    for (size_t i = 0; i < count; ++i)
        if (status[i] == target_node) ++ok;
    return ok;
#else
    (void)pages; (void)count; (void)target_node;
    return 0;
#endif
}

// ─────────────────────────────────────────────────────────────
// Bind current thread to a CPU node (for latency experiments)
// ─────────────────────────────────────────────────────────────

inline void bind_cpu_to_node(int node) {
#ifdef NUMA_AVAILABLE
    if (available()) numa_run_on_node(node);
#else
    (void)node;
#endif
}

} // namespace numa_utils
