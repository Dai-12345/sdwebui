#!/usr/bin/env python3
"""
scripts/plot_results.py

Parse experiment CSVs and generate all paper figures.

Figures produced:
  fig1_hotness_cdf.pdf        – CDF of per-page hot-byte fraction
  fig2_throughput_bar.pdf     – Throughput of A/B/C/D across DRAM budgets
  fig3_latency_cdf.pdf        – P50/P99/P999 comparison
  fig4_migration_bytes.pdf    – Bytes migrated: page vs node granularity
  fig5_dram_utilization.pdf   – Effective DRAM utilization
  fig6_sensitivity_dram.pdf   – Throughput vs DRAM budget
  fig7_sensitivity_hotmult.pdf– Throughput vs hot multiplier
  fig8_sensitivity_scan.pdf   – Throughput vs scan period

Usage:
    python3 scripts/plot_results.py [--results-dir results/] \
                                    [--output-dir  figures/]
"""

import argparse
import os
import sys
import glob

import numpy as np
import pandas as pd
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
import matplotlib.ticker as ticker

# ── Style ─────────────────────────────────────────────────────
plt.rcParams.update({
    "font.family":     "serif",
    "font.size":       11,
    "axes.titlesize":  12,
    "axes.labelsize":  11,
    "xtick.labelsize": 10,
    "ytick.labelsize": 10,
    "legend.fontsize": 10,
    "figure.dpi":      150,
    "pdf.fonttype":    42,
})

METHOD_COLORS = {
    "A": "#d62728",   # red  – remote only
    "B": "#2ca02c",   # green – local only
    "C": "#ff7f0e",   # orange – page migration
    "D": "#1f77b4",   # blue  – node migration
}
METHOD_LABELS = {
    "A": "Remote-only (baseline)",
    "B": "Local-only (oracle)",
    "C": "Page-granularity",
    "D": "Node-granularity",
}

# ─────────────────────────────────────────────────────────────
# Helpers
# ─────────────────────────────────────────────────────────────

def savefig(fig, path):
    fig.tight_layout()
    fig.savefig(path, bbox_inches="tight")
    plt.close(fig)
    print(f"  Saved: {path}")


def load_bench_csvs(results_dir):
    """Load all bench_*.csv files and concatenate."""
    files = glob.glob(os.path.join(results_dir, "bench_*.csv"))
    if not files:
        # Fall back to single benchmark_results.csv
        single = os.path.join(results_dir, "benchmark_results.csv")
        if os.path.exists(single):
            files = [single]
    dfs = []
    for f in files:
        df = pd.read_csv(f)
        # Extract dram_pct and workload from filename if possible
        base = os.path.basename(f)
        parts = base.replace(".csv", "").split("_dram")
        if len(parts) == 2:
            df["dram_pct"] = float(parts[1])
            df["workload"] = parts[0].replace("bench_queries_", "")
        else:
            df["dram_pct"] = 50.0
            df["workload"] = "ycsb_c"
        dfs.append(df)
    if not dfs:
        return pd.DataFrame()
    return pd.concat(dfs, ignore_index=True)


# ─────────────────────────────────────────────────────────────
# Figure 1: Hotness CDF
# ─────────────────────────────────────────────────────────────

def plot_hotness_cdf(results_dir, out_dir):
    path = os.path.join(results_dir, "hotness_cdf.csv")
    if not os.path.exists(path):
        print(f"  SKIP fig1: {path} not found")
        return

    df = pd.read_csv(path)
    fracs = np.sort(df["hot_fraction"].values)
    cdf   = np.arange(1, len(fracs)+1) / len(fracs)

    fig, ax = plt.subplots(figsize=(5, 3.5))
    ax.plot(fracs, cdf * 100, color=METHOD_COLORS["D"], lw=2)
    ax.axvline(np.median(fracs), color="gray", ls="--",
               label=f"Median = {np.median(fracs):.2f}")
    ax.axvline(0.25, color="red", ls=":", lw=1.5,
               label="25% threshold")
    ax.set_xlabel("Hot-byte fraction per 4KB page")
    ax.set_ylabel("CDF (%)")
    ax.set_title("Per-page hot-data fraction\n"
                 "(fraction of page occupied by hot segments)")
    ax.legend()
    ax.grid(alpha=0.3)
    savefig(fig, os.path.join(out_dir, "fig1_hotness_cdf.pdf"))


# ─────────────────────────────────────────────────────────────
# Figure 2: Throughput bar chart
# ─────────────────────────────────────────────────────────────

def plot_throughput_bar(df, out_dir):
    if df.empty:
        print("  SKIP fig2: no benchmark data"); return

    dram_vals = sorted(df["dram_pct"].unique())
    methods   = ["A", "B", "C", "D"]
    wl        = "ycsb_c_theta0.99" if "ycsb_c_theta0.99" in \
                df["workload"].unique() else df["workload"].iloc[0]
    sub = df[df["workload"] == wl]

    fig, axes = plt.subplots(1, len(dram_vals),
                             figsize=(4*len(dram_vals), 4),
                             sharey=True)
    if len(dram_vals) == 1: axes = [axes]

    for ax, dp in zip(axes, dram_vals):
        sub2 = sub[sub["dram_pct"] == dp]
        means = []
        errs  = []
        cols  = []
        for m in methods:
            vals = sub2[sub2["method"] == m]["throughput_mops"].values
            means.append(vals.mean() if len(vals) else 0)
            errs.append(vals.std()   if len(vals) > 1 else 0)
            cols.append(METHOD_COLORS[m])
        bars = ax.bar(methods, means, color=cols, yerr=errs,
                      capsize=4, width=0.6)
        ax.set_title(f"DRAM={dp:.0f}%")
        ax.set_xlabel("Method")
        ax.grid(axis="y", alpha=0.3)
        # Annotate bars
        for bar, mean in zip(bars, means):
            ax.text(bar.get_x() + bar.get_width()/2, mean + 0.01,
                    f"{mean:.2f}", ha="center", va="bottom",
                    fontsize=9)

    axes[0].set_ylabel("Throughput (Mops/s)")
    handles = [plt.Rectangle((0,0),1,1,color=METHOD_COLORS[m])
               for m in methods]
    fig.legend(handles, [METHOD_LABELS[m] for m in methods],
               loc="upper right", ncol=2)
    fig.suptitle(f"Throughput – {wl}", y=1.02)
    savefig(fig, os.path.join(out_dir, "fig2_throughput_bar.pdf"))


# ─────────────────────────────────────────────────────────────
# Figure 3: P99 latency comparison
# ─────────────────────────────────────────────────────────────

def plot_latency(df, out_dir):
    if df.empty:
        print("  SKIP fig3"); return

    wl  = df["workload"].iloc[0]
    sub = df[(df["workload"] == wl) & (df["dram_pct"] == 50)]
    if sub.empty:
        sub = df[df["dram_pct"] == df["dram_pct"].unique()[0]]

    metrics = ["p50_us", "p99_us", "p999_us"]
    labels  = ["P50", "P99", "P999"]
    methods = ["A", "B", "C", "D"]

    x = np.arange(len(metrics))
    width = 0.2
    fig, ax = plt.subplots(figsize=(6, 4))
    for i, m in enumerate(methods):
        vals = [sub[sub["method"]==m][col].mean()
                for col in metrics]
        ax.bar(x + i*width, vals, width, label=METHOD_LABELS[m],
               color=METHOD_COLORS[m])

    ax.set_xticks(x + width*1.5)
    ax.set_xticklabels(labels)
    ax.set_ylabel("Latency (µs)")
    ax.set_title("Latency percentiles (DRAM=50%)")
    ax.legend(fontsize=9)
    ax.grid(axis="y", alpha=0.3)
    savefig(fig, os.path.join(out_dir, "fig3_latency_cdf.pdf"))


# ─────────────────────────────────────────────────────────────
# Figure 4: Migration bytes
# ─────────────────────────────────────────────────────────────

def plot_migration_bytes(df, out_dir):
    if df.empty:
        print("  SKIP fig4"); return

    sub = df[df["method"].isin(["C","D"])]
    if sub.empty: return

    fig, ax = plt.subplots(figsize=(5, 3.5))
    for m in ["C","D"]:
        s2 = sub[sub["method"] == m].groupby("dram_pct")[
            "bytes_migrated_in"].mean() / 1048576
        ax.plot(s2.index, s2.values, "o-",
                color=METHOD_COLORS[m], label=METHOD_LABELS[m])

    ax.set_xlabel("DRAM budget (%)")
    ax.set_ylabel("Bytes migrated in (MiB)")
    ax.set_title("Migration volume: page vs node granularity")
    ax.legend()
    ax.grid(alpha=0.3)
    savefig(fig, os.path.join(out_dir, "fig4_migration_bytes.pdf"))


# ─────────────────────────────────────────────────────────────
# Figure 5: DRAM utilization
# ─────────────────────────────────────────────────────────────

def plot_dram_utilization(df, out_dir):
    if df.empty:
        print("  SKIP fig5"); return

    sub = df[df["method"].isin(["C","D"])]
    if sub.empty: return

    fig, ax = plt.subplots(figsize=(5, 3.5))
    for m in ["C","D"]:
        s2 = sub[sub["method"] == m].groupby("dram_pct")[
            "effective_utilization"].mean() * 100
        ax.plot(s2.index, s2.values, "o-",
                color=METHOD_COLORS[m], label=METHOD_LABELS[m])

    ax.set_xlabel("DRAM budget (%)")
    ax.set_ylabel("Effective DRAM utilization (%)")
    ax.set_title("Fraction of local DRAM used by hot segments")
    ax.set_ylim(0, 105)
    ax.legend()
    ax.grid(alpha=0.3)
    savefig(fig, os.path.join(out_dir, "fig5_dram_utilization.pdf"))


# ─────────────────────────────────────────────────────────────
# Figures 6-8: Sensitivity
# ─────────────────────────────────────────────────────────────

def plot_sensitivity(results_dir, out_dir):
    path = os.path.join(results_dir, "sensitivity.csv")
    if not os.path.exists(path):
        print(f"  SKIP fig6-8: {path} not found"); return

    df = pd.read_csv(path)

    def sens_plot(col, xlabel, filename, title, fixed_vals, fixed_cols):
        """Plot throughput vs. `col`, fixing all other params."""
        fig, axes = plt.subplots(1, 2, figsize=(9, 3.5), sharey=True)
        for ax, m in zip(axes, ["C","D"]):
            sub = df.copy()
            for fc, fv in zip(fixed_cols, fixed_vals):
                sub = sub[sub[fc] == fv]
            sub = sub[sub["method"] == m]
            if sub.empty: continue
            grp = sub.groupby(col)["throughput_mops"]
            means = grp.mean(); errs = grp.std().fillna(0)
            ax.errorbar(means.index, means.values, yerr=errs.values,
                        fmt="o-", color=METHOD_COLORS[m], capsize=4)
            ax.set_xlabel(xlabel)
            ax.set_title(METHOD_LABELS[m])
            ax.grid(alpha=0.3)
        axes[0].set_ylabel("Throughput (Mops/s)")
        fig.suptitle(title)
        savefig(fig, os.path.join(out_dir, filename))

    # Fig 6: vary dram_pct (fix hot_mult=2.0, scan=1000)
    sens_plot("dram_pct", "DRAM budget (%)",
              "fig6_sensitivity_dram.pdf",
              "Sensitivity: DRAM budget",
              [2.0, 1000], ["hot_mult", "scan_period"])

    # Fig 7: vary hot_mult (fix dram=50, scan=1000)
    sens_plot("hot_mult", "Hot multiplier (×)",
              "fig7_sensitivity_hotmult.pdf",
              "Sensitivity: hot threshold multiplier",
              [50.0, 1000], ["dram_pct", "scan_period"])

    # Fig 8: vary scan_period (fix dram=50, hot_mult=2.0)
    sens_plot("scan_period", "Scan period (queries)",
              "fig8_sensitivity_scan.pdf",
              "Sensitivity: migration scan period",
              [50.0, 2.0], ["dram_pct", "hot_mult"])


# ─────────────────────────────────────────────────────────────
# Main
# ─────────────────────────────────────────────────────────────

def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--results-dir", default="results/")
    parser.add_argument("--output-dir",  default="figures/")
    args = parser.parse_args()

    os.makedirs(args.output_dir, exist_ok=True)
    print(f"Reading results from : {args.results_dir}")
    print(f"Writing figures to   : {args.output_dir}")
    print()

    df = load_bench_csvs(args.results_dir)
    if df.empty:
        print("No benchmark CSVs found. Run experiments first.")
    else:
        print(f"Loaded {len(df)} result rows.")

    plot_hotness_cdf(args.results_dir, args.output_dir)
    plot_throughput_bar(df, args.output_dir)
    plot_latency(df, args.output_dir)
    plot_migration_bytes(df, args.output_dir)
    plot_dram_utilization(df, args.output_dir)
    plot_sensitivity(args.results_dir, args.output_dir)

    print("\nDone. Figures written to:", args.output_dir)


if __name__ == "__main__":
    main()
