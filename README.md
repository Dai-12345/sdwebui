# tiered-index-migration

**Node-granularity vs. page-granularity migration for PGM-Index on NUMA tiered memory**

A research prototype accompanying the paper:
*"Hot Data Placement for Learned Indexes on Tiered Memory:
Node-Granularity vs. Page-Granularity Migration"*

---

## Overview

Modern servers increasingly use **tiered memory** — fast local DRAM paired with a
slower remote tier (NUMA remote node, NVM, or CXL-attached DIMM).
Placing hot data in fast DRAM while keeping cold data on the slow tier is crucial
for performance.

The standard OS mechanism migrates data at **4 KB page granularity**.
For a learned index like PGM-Index, whose segments are only **24–64 bytes**,
a single 4 KB page contains 64–170 segments; migrating one hot segment drags
along dozens of cold ones, wasting precious DRAM capacity.

This project compares four strategies:

| Method | Description |
|--------|-------------|
| **A** | No migration — all data on remote (slow) memory — lower bound |
| **B** | No migration — all data on local DRAM — upper bound (oracle) |
| **C** | Page-granularity migration via `move_pages(2)` |
| **D** | Node-granularity migration — one segment at a time via RCU swap |

---

## Repository Layout

```
tiered-index-migration/
├── include/
│   ├── pgm/pgm_index.hpp   # Modified PGM-Index with access counters
│   ├── migration.hpp        # PageMigrator (C) and NodeMigrator (D)
│   ├── workload.hpp         # SOSD loader, Zipfian/uniform generators
│   ├── numa_utils.hpp       # libnuma wrappers (falls back to stubs)
│   └── stats.hpp            # Timer, LatencyRecorder, CSVWriter
├── src/
│   ├── exp_hotness_distribution.cpp  # PRE-EXPERIMENT (run first)
│   ├── gen_workload.cpp              # Workload generation tool
│   ├── benchmark.cpp                 # Main 4-method benchmark
│   └── exp_sensitivity.cpp           # Sensitivity parameter sweeps
├── scripts/
│   ├── numa_setup.sh          # NUMA environment configuration
│   ├── run_all_experiments.sh # Master runner
│   ├── plot_results.py        # Figure generation (matplotlib)
│   └── download_datasets.sh   # SOSD dataset downloader
├── configs/                   # (empty placeholder, use CLI flags)
├── data/                      # Datasets go here
├── results/                   # CSV output goes here
├── figures/                   # PDF figures go here
└── CMakeLists.txt
```

---

## Prerequisites

### Required

| Dependency | Install |
|---|---|
| C++17 compiler (GCC ≥ 9 or Clang ≥ 10) | `apt install g++` |
| CMake ≥ 3.16 | `apt install cmake` |

### Strongly recommended (real NUMA migration)

```bash
# Ubuntu / Debian
sudo apt install libnuma-dev numactl

# RHEL / CentOS
sudo yum install numactl-devel numactl
```

Without `libnuma`, the code compiles and runs in **simulation mode**:
all logic executes but `move_pages()` is a no-op, so placement metadata
is updated without physically moving memory.  Throughput numbers will not
reflect real latency differences; use a NUMA machine for real experiments.

### Python (plotting only)

```bash
pip install numpy pandas matplotlib
```

---

## Quick Start

```bash
# 1. Clone and build
git clone <this-repo> tiered-index-migration
cd tiered-index-migration
mkdir -p build results data figures
cd build && cmake .. -DCMAKE_BUILD_TYPE=Release && make -j$(nproc)
cd ..

# 2. Run the pre-experiment (validates paper motivation, ~1 min)
./build/exp_hotness "" 500000 200000

# 3. Generate a workload
./build/gen_workload --n 2000000 --output data/queries.bin

# 4. Run all four methods
./build/benchmark --max-keys 500000 --n-queries 2000000 \
                  --methods A,B,C,D --repeats 3

# 5. Plot results
python3 scripts/plot_results.py
```

---

## Detailed Usage

### 0. NUMA Setup (first time, on real hardware)

```bash
sudo bash scripts/numa_setup.sh --check-only   # inspect topology
sudo bash scripts/numa_setup.sh                # print numactl commands
```

Disable automatic NUMA balancing to avoid interference with manual migration:

```bash
echo 0 | sudo tee /proc/sys/kernel/numa_balancing
```

### 1. Download SOSD Datasets (optional)

```bash
bash scripts/download_datasets.sh
# Files land in data/books_200M_uint64 and data/osm_cellids_200M_uint64
```

If download fails, all experiments auto-generate a synthetic lognormal
dataset of the requested size.

### 2. Pre-Experiment: Hotness Spatial Distribution

**Run this before anything else.**  It validates whether the paper's core
assumption holds for your dataset.

```bash
./build/exp_hotness [dataset_path] [max_keys] [n_queries]

# With SOSD books, 5 M keys, 1 M queries:
./build/exp_hotness data/books_200M_uint64 5000000 1000000

# Synthetic fallback (fastest):
./build/exp_hotness "" 1000000 200000
```

**Outputs** (in `results/`):

| File | Contents |
|---|---|
| `hotness_summary.txt` | Key statistics including `cold_drag` |
| `hotness_cdf.csv` | Per-page hot-byte fraction (ranked) |
| `hotness_per_segment.csv` | Per-segment access counts by level |

**Interpretation:**

- `cold_drag > 0.70` → strong motivation for node-granularity migration
- `cold_drag < 0.40` → hot segments cluster naturally; revisit motivation
- The pre-experiment above with 50K synthetic keys yielded `cold_drag = 1.0`
  (only 5 of 50005 segments are "hot" but each occupies its own 64-byte
  object, so every page with a hot segment is 100% cold waste)

### 3. Generate Workloads

```bash
./build/gen_workload [options]

Options:
  --dataset   <path>   SOSD binary file (empty = synthetic)
  --output    <path>   binary query file  [default: data/queries.bin]
  --type      ycsb_c | ycsb_a | mixed   [default: ycsb_c]
  --theta     <float>  Zipfian skew θ ∈ (0,1)   [default: 0.99]
  --n         <int>    number of queries   [default: 5000000]
  --max-keys  <int>    keys to load   [default: 5000000]
```

Also writes `results/access_frequency.csv` with per-key hit counts.

### 4. Main Benchmark

```bash
./build/benchmark [options]

Options:
  --dataset      <path>     SOSD binary file
  --max-keys     <n>        keys to load           [5 000 000]
  --n-queries    <n>        queries per run        [5 000 000]
  --workload     <type>     ycsb_c | ycsb_a | mixed  [ycsb_c]
  --theta        <f>        Zipfian θ              [0.99]
  --dram-budget  <pct>      % of index in DRAM     [50]
  --scan-period  <n>        migration check every N queries  [1000]
  --hot-mult     <f>        hot threshold × average  [2.0]
  --methods      <list>     A,B,C,D (comma-separated)  [all]
  --repeats      <n>        repetitions per config  [3]
  --output       <dir>      result directory        [results/]
  --verbose                 extra output
```

Output: `results/benchmark_results.csv`

### 5. Sensitivity Analysis

```bash
./build/exp_sensitivity [dataset_path] [max_keys] [n_queries]

# Example:
./build/exp_sensitivity "" 2000000 2000000
```

Sweeps DRAM budget (20–90%), hot multiplier (1.5–4×), and scan period
(250–5000) for methods C and D.

Output: `results/sensitivity.csv`

### 6. Run Everything

```bash
# Full run (takes ~1–2 hours on a real NUMA machine)
bash scripts/run_all_experiments.sh --dataset data/books_200M_uint64

# Quick smoke test (~5 minutes)
bash scripts/run_all_experiments.sh --quick
```

### 7. Plot Figures

```bash
python3 scripts/plot_results.py \
  --results-dir results/ \
  --output-dir  figures/
```

Produces 8 PDF figures:

| Figure | Content |
|---|---|
| `fig1_hotness_cdf.pdf` | CDF of per-page hot-byte fraction |
| `fig2_throughput_bar.pdf` | Throughput A/B/C/D across DRAM budgets |
| `fig3_latency_cdf.pdf` | P50/P99/P999 latency comparison |
| `fig4_migration_bytes.pdf` | Bytes migrated: page vs. node |
| `fig5_dram_utilization.pdf` | Effective DRAM utilization (hot/total) |
| `fig6_sensitivity_dram.pdf` | Throughput vs. DRAM budget |
| `fig7_sensitivity_hotmult.pdf` | Throughput vs. hot multiplier |
| `fig8_sensitivity_scan.pdf` | Throughput vs. scan period |

---

## Configuration Reference

### Migration parameters

| Parameter | Default | Effect |
|---|---|---|
| `--dram-budget` | 50% | Maximum fraction of index size kept in fast DRAM |
| `--hot-mult` | 2.0× | Segment is "hot" if count > average × multiplier |
| `--scan-period` | 1000 | Scan and possibly migrate every N queries |
| `high_watermark` | 0.85 | Evict cold segments when DRAM usage > budget × 0.85 |

### Tuning recommendations

- **Read-heavy, high skew (θ ≥ 0.99):** `hot-mult = 2.0`, `scan-period = 500`
- **Mixed workload:** `hot-mult = 1.5`, `scan-period = 1000`
- **Tight DRAM budget (< 30%):** `hot-mult = 1.5`, `high_watermark = 0.80`

---

## Implementation Notes

### PGM-Index modifications (`include/pgm/pgm_index.hpp`)

1. `Segment<K>` gains two fields: `std::atomic<uint32_t> access_count` and
   `int8_t numa_node`.
2. `alloc_segment(node)` places new segments on `node` (remote = 1 by default).
3. Segments are stored as `vector<Segment*>` (pointer array) instead of
   `vector<Segment>` (contiguous), enabling independent per-segment placement.
4. `find_approximate_position()` calls `seg->record_access()` on the hit
   segment at every level; sampling at 1/16 rate keeps overhead < 2%.

### Node migrator RCU protocol (`include/migration.hpp`)

```
For each hot remote segment:
  1. Allocate new Segment on local DRAM (numa_alloc_onnode)
  2. Copy-construct into new allocation
  3. __atomic_store_n(&slot, newSeg, __ATOMIC_SEQ_CST)
  4. Push old pointer onto pending_free list
  5. On next scan cycle: free all entries from previous cycle
     (acts as a one-cycle RCU grace period)
```

This is safe for single-threaded benchmarks.  For multi-threaded use,
replace the deferred-free list with a proper RCU implementation
(e.g., `call_rcu` from userspace-rcu).

---

## Known Limitations

1. **Single NUMA node simulation:** On machines with only one NUMA node
   (e.g., laptops), `NUMA_AVAILABLE` is set but `node 1` does not exist.
   `mbind` errors are silently ignored; all segments stay on node 0.
   Results in this mode measure overhead only, not latency benefit.

2. **Single-threaded:** The RCU grace period (one scan cycle) is only
   safe with a single benchmark thread.  For concurrent experiments,
   integrate userspace-rcu or replace with hazard pointers.

3. **Static PGM-Index:** The benchmark uses the static (non-dynamic) version.
   Extending to `DynamicPGMIndex` requires coordinating segment retraining
   with migration — an interesting open problem.

4. **No TLB shootdown measurement:** Page migration via `move_pages` triggers
   TLB shootdowns; the benchmark records total elapsed time but does not
   separately attribute TLB overhead.  Use `perf stat -e dTLB-load-misses`
   alongside the benchmark for this.

---

## Reproducing Paper Results

Recommended hardware:

- Dual-socket server, ≥ 64 GB DRAM per socket
- Linux 5.15+ with NUMA support (`numactl --hardware` shows ≥ 2 nodes)
- NUMA distance ≥ 20 between nodes (check `/sys/devices/system/node/node0/distance`)

Recommended run:

```bash
# Disable auto-balancing
echo 0 | sudo tee /proc/sys/kernel/numa_balancing

# Run experiments
bash scripts/run_all_experiments.sh \
  --dataset data/books_200M_uint64

# Generate figures
python3 scripts/plot_results.py
```

Expected results at DRAM budget = 50%, YCSB-C (θ = 0.99):

| Method | Throughput | vs. Remote-only |
|---|---|---|
| A (remote-only) | baseline | — |
| B (local-only) | ~2–3× | +100–200% |
| C (page migration) | ~1.15–1.25× | +15–25% |
| D (node migration) | ~1.30–1.45× | +30–45% |

---

## Citation

If you use this code, please cite:

```bibtex
@misc{tiered-index-migration,
  title  = {Node-granularity vs. Page-granularity Migration for
            Learned Indexes on Tiered Memory},
  author = {[Authors]},
  year   = {2025},
  note   = {https://github.com/[repo]}
}
```

---

## License

MIT.  The PGM-Index design is based on:
> Ferragina, P., & Vinciguerra, G. (2020). The PGM-index: a fully-dynamic
> compressed learned index with provable worst-case bounds. *PVLDB*, 13(8).
