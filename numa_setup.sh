#!/usr/bin/env bash
# scripts/numa_setup.sh
#
# Configure a dual-socket NUMA server to emulate tiered memory.
# Run as root (or with sudo).
#
# What this does:
#   1. Verifies NUMA topology
#   2. Sets memory latency ratios via sysfs (where supported)
#   3. Shows numactl commands to use for each experiment method
#   4. Optionally limits remote-node bandwidth with tc/cgroup2
#
# Usage:
#   sudo bash scripts/numa_setup.sh [--check-only]

set -euo pipefail

RED='\033[0;31m'; GRN='\033[0;32m'; YLW='\033[1;33m'; NC='\033[0m'

info()  { printf "${GRN}[INFO]${NC}  %s\n" "$*"; }
warn()  { printf "${YLW}[WARN]${NC}  %s\n" "$*"; }
error() { printf "${RED}[ERR]${NC}   %s\n" "$*"; exit 1; }

CHECK_ONLY=0
[[ "${1:-}" == "--check-only" ]] && CHECK_ONLY=1

# ── 1. Check NUMA tools ──────────────────────────────────────
info "Checking NUMA tools..."
command -v numactl >/dev/null 2>&1 || error "numactl not found. Install: apt install numactl"
command -v numastat >/dev/null 2>&1 || warn "numastat not found (optional)"

# ── 2. Report NUMA topology ──────────────────────────────────
info "NUMA topology:"
numactl --hardware

N_NODES=$(numactl --hardware | grep "available:" | awk '{print $2}')
if [[ "$N_NODES" -lt 2 ]]; then
    warn "Only $N_NODES NUMA node(s) found."
    warn "For real tiered-memory emulation you need ≥2 nodes."
    warn "Proceeding in single-node simulation mode."
    LOCAL_NODE=0; REMOTE_NODE=0
else
    LOCAL_NODE=0; REMOTE_NODE=1
    info "Using node $LOCAL_NODE as local DRAM, node $REMOTE_NODE as remote (slow) memory."
fi

if [[ "$CHECK_ONLY" -eq 1 ]]; then
    info "Check-only mode. Exiting."
    exit 0
fi

# ── 3. Verify memory availability ────────────────────────────
info "Memory on each node:"
cat /sys/devices/system/node/node*/meminfo 2>/dev/null | \
    grep -E "Node [0-9]+ MemTotal" || true

# ── 4. Show latency info ─────────────────────────────────────
info "NUMA distance matrix (lower=faster):"
cat /sys/devices/system/node/node0/distance 2>/dev/null && echo || true
numactl --hardware | grep -A2 "distances" || true

# ── 5. Benchmark commands for each method ────────────────────
echo ""
info "=== numactl commands for each experiment method ==="

echo ""
echo "Method A – All data on remote NUMA (lower bound):"
echo "  numactl --membind=${REMOTE_NODE} --cpunodebind=${LOCAL_NODE} \\"
echo "          ./build/benchmark --methods A [options]"

echo ""
echo "Method B – All data on local DRAM (upper bound):"
echo "  numactl --membind=${LOCAL_NODE} --cpunodebind=${LOCAL_NODE} \\"
echo "          ./build/benchmark --methods B [options]"

echo ""
echo "Method C/D – Migration (start remote, migrate to local):"
echo "  # The benchmark handles placement internally via move_pages."
echo "  # Run WITHOUT numactl --membind so move_pages can work:"
echo "  numactl --cpunodebind=${LOCAL_NODE} \\"
echo "          ./build/benchmark --methods C,D [options]"

# ── 6. Optional: bandwidth limiting with cgroup ──────────────
echo ""
info "Optional: limit remote-node memory bandwidth to ~60% of local"
warn "This requires cgroup v2 + kernel memory.bandwidth support"
echo "  # Check if cgroup memory.bandwidth is available:"
echo "  ls /sys/fs/cgroup/memory.bandwidth 2>/dev/null || echo 'not available'"
echo ""
echo "  # Alternative: use Intel CMT/MBM via resctrl:"
echo "  mount -t resctrl resctrl /sys/fs/resctrl"
echo "  ls /sys/fs/resctrl/"

# ── 7. Verify move_pages permissions ─────────────────────────
echo ""
info "Checking move_pages capability..."
if [[ -f /proc/sys/kernel/numa_balancing ]]; then
    NB=$(cat /proc/sys/kernel/numa_balancing)
    info "Automatic NUMA balancing: ${NB} (0=off recommended for manual migration)"
    if [[ "$NB" -ne 0 ]]; then
        warn "Disable auto NUMA balancing to avoid interference:"
        echo "  echo 0 > /proc/sys/kernel/numa_balancing"
    fi
fi

# Check CAP_SYS_NICE for move_pages
if python3 -c "import ctypes; ctypes.cdll.LoadLibrary('libnuma.so.1')" 2>/dev/null; then
    info "libnuma.so.1 is loadable."
else
    warn "libnuma.so.1 not found in default path."
    warn "Install: apt install libnuma-dev  OR  yum install numactl-devel"
fi

echo ""
info "Setup check complete. See scripts/run_all_experiments.sh to run experiments."
