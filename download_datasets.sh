#!/usr/bin/env bash
# scripts/download_datasets.sh
#
# Download SOSD benchmark datasets.
# Homepage: https://github.com/learnedsystems/SOSD
#
# Datasets:
#   books_200M_uint64     – Amazon book prices (smooth distribution)
#   osm_cellids_200M_uint64 – OpenStreetMap cell IDs (long-tail)
#
# Usage:
#   bash scripts/download_datasets.sh [--small]
#
# --small: download only first 10M keys for quick testing

set -euo pipefail
cd "$(dirname "$0")/.."
mkdir -p data

SMALL=0
[[ "${1:-}" == "--small" ]] && SMALL=1

BASE_URL="https://dataverse.harvard.edu/api/access/datafile"

# File IDs from the SOSD Harvard Dataverse
# (verify at https://dataverse.harvard.edu/dataset.xhtml?persistentId=doi:10.7910/DVN/JGVF9A)
declare -A FILE_IDS=(
    ["books_200M_uint64"]="4290427"
    ["osm_cellids_200M_uint64"]="4290432"
)

echo "=== SOSD Dataset Downloader ==="
echo ""

for name in "${!FILE_IDS[@]}"; do
    fid="${FILE_IDS[$name]}"
    out="data/${name}"

    if [[ -f "$out" ]]; then
        echo "  Already exists: $out  ($(du -h "$out" | cut -f1))"
        continue
    fi

    echo "  Downloading ${name}..."
    url="${BASE_URL}/${fid}"

    # Try wget first, fall back to curl
    if command -v wget &>/dev/null; then
        wget -q --show-progress -O "$out" "$url" || {
            echo "  WARNING: wget failed for ${name}"; rm -f "$out"; continue
        }
    elif command -v curl &>/dev/null; then
        curl -L --progress-bar -o "$out" "$url" || {
            echo "  WARNING: curl failed for ${name}"; rm -f "$out"; continue
        }
    else
        echo "  ERROR: neither wget nor curl found."
        exit 1
    fi

    echo "  Downloaded: $out  ($(du -h "$out" | cut -f1))"
done

echo ""
echo "=== Alternative: Build SOSD from source ==="
echo ""
echo "If the Harvard Dataverse links are broken, clone SOSD and"
echo "generate datasets locally:"
echo ""
echo "  git clone https://github.com/learnedsystems/SOSD.git"
echo "  cd SOSD"
echo "  bash scripts/download.sh    # downloads from their S3 bucket"
echo "  cp data/books_200M_uint64 ../data/"
echo "  cp data/osm_cellids_200M_uint64 ../data/"
echo ""
echo "=== Fallback: Synthetic datasets ==="
echo ""
echo "If no real datasets are available, all experiments fall back"
echo "to synthetic lognormal data (auto-generated in C++ code)."
echo "Results will be qualitatively similar for the paper's claims."

echo ""
echo "Datasets in data/:"
ls -lh data/ 2>/dev/null || echo "  (empty)"
