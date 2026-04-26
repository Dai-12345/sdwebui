#!/usr/bin/env bash
# scripts/run_all_experiments.sh
#
# Master experiment runner.
# Runs all experiments in order and saves results.
#
# Usage:
#   bash scripts/run_all_experiments.sh [--quick] [--dataset <path>]
#
# --quick  : reduced query counts for smoke-testing (< 5 min total)
# --dataset: path to SOSD binary file
#            (default: auto-download or use synthetic)
#
# Experiment order:
#   0. Build
#   1. Pre-experiment: hotness spatial distribution
#   2. Workload generation
#   3. Main benchmark (methods A/B/C/D)
#   4. Sensitivity analysis
#
# All results go to results/

set -euo pipefail
cd "$(dirname "$0")/.."

RED='\033[0;31m'; GRN='\033[0;32m'; YLW='\033[1;33m'; NC='\033[0m'
info()  { printf "${GRN}[%s]${NC}  %s\n" "$(date +%H:%M:%S)" "$*"; }
warn()  { printf "${YLW}[WARN]${NC}  %s\n" "$*"; }
sep()   { printf "\n${GRN}%s${NC}\n\n" "$(printf '=%.0s' {1..60})"; }

# ── Parse args ────────────────────────────────────────────────
QUICK=0; DATASET=""
while [[ $# -gt 0 ]]; do
    case "$1" in
        --quick)   QUICK=1; shift ;;
        --dataset) DATASET="$2"; shift 2 ;;
        *) warn "Unknown argument: $1"; shift ;;
    esac
done

# ── Sizes ─────────────────────────────────────────────────────
if [[ "$QUICK" -eq 1 ]]; then
    MAX_KEYS=500000
    N_QUERIES_PRE=200000
    N_QUERIES_MAIN=500000
    N_QUERIES_SENS=200000
    REPEATS=1
    info "QUICK mode: reduced sizes for smoke test"
else
    MAX_KEYS=5000000
    N_QUERIES_PRE=1000000
    N_QUERIES_MAIN=5000000
    N_QUERIES_SENS=2000000
    REPEATS=3
fi

DATASET_ARG=""
[[ -n "$DATASET" ]] && DATASET_ARG="--dataset $DATASET"

# ── 0. Build ──────────────────────────────────────────────────
sep
info "Step 0: Building..."
mkdir -p build results data
cd build
cmake .. -DCMAKE_BUILD_TYPE=Release -DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
    > ../results/cmake.log 2>&1
make -j"$(nproc)" >> ../results/build.log 2>&1
cd ..
info "Build complete."

# ── 1. Pre-experiment: hotness distribution ───────────────────
sep
info "Step 1: Pre-experiment – hotness spatial distribution"
info "  (validates core paper assumption; must pass before proceeding)"

./build/exp_hotness \
    ${DATASET_ARG} \
    ${MAX_KEYS} \
    ${N_QUERIES_PRE} \
    | tee results/exp_hotness.log

# Check result
COLD_DRAG=$(grep "cold_drag" results/hotness_summary.txt \
            | cut -d= -f2 || echo "0")
if python3 -c "exit(0 if float('${COLD_DRAG}') > 0.4 else 1)" 2>/dev/null; then
    info "Pre-experiment PASSED: cold drag = ${COLD_DRAG} (> 0.4). Motivation holds."
else
    warn "Pre-experiment WARNING: cold drag = ${COLD_DRAG} (<= 0.4)."
    warn "Hot segments may be clustering naturally. Review motivation."
fi

# ── 2. Workload generation ────────────────────────────────────
sep
info "Step 2: Generating workloads..."

for type in ycsb_c ycsb_a mixed; do
    for theta in 0.99 0.8 0.6; do
        ./build/gen_workload \
            ${DATASET_ARG} \
            --type    "$type" \
            --theta   "$theta" \
            --n       "$N_QUERIES_MAIN" \
            --max-keys "$MAX_KEYS" \
            --output  "data/queries_${type}_theta${theta}.bin" \
            > "results/gen_${type}_${theta}.log" 2>&1
        info "  Generated: ${type}  θ=${theta}"
    done
done

# ── 3. Main benchmark ─────────────────────────────────────────
sep
info "Step 3: Main benchmark – all 4 methods"

# DRAM budget sweep: 30%, 50%, 70%
for dram_pct in 30 50 70; do
    for wl_file in data/queries_ycsb_c_theta0.99.bin \
                   data/queries_ycsb_a_theta0.99.bin \
                   data/queries_mixed_theta0.99.bin; do

        [[ -f "$wl_file" ]] || { warn "Skipping missing $wl_file"; continue; }
        wl_name=$(basename "$wl_file" .bin)

        info "  dram=${dram_pct}%  workload=${wl_name}"
        ./build/benchmark \
            ${DATASET_ARG} \
            --max-keys     "$MAX_KEYS" \
            --n-queries    "$N_QUERIES_MAIN" \
            --dram-budget  "$dram_pct" \
            --methods      A,B,C,D \
            --repeats      "$REPEATS" \
            --output       "results/" \
            >> "results/benchmark_${wl_name}_dram${dram_pct}.log" 2>&1

        # Rename output to include parameters
        if [[ -f "results/benchmark_results.csv" ]]; then
            mv "results/benchmark_results.csv" \
               "results/bench_${wl_name}_dram${dram_pct}.csv"
        fi
    done
done

# ── 4. Sensitivity analysis ───────────────────────────────────
sep
info "Step 4: Sensitivity analysis"
./build/exp_sensitivity \
    ${DATASET_ARG#--dataset } \
    "$MAX_KEYS" \
    "$N_QUERIES_SENS" \
    | tee results/exp_sensitivity.log

# ── 5. Summary ────────────────────────────────────────────────
sep
info "All experiments complete. Results in results/"
ls -lh results/*.csv results/*.txt 2>/dev/null || true

info "Next step: run  python3 scripts/plot_results.py  to generate figures."
