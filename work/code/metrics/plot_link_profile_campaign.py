#!/usr/bin/env python3
"""Create aggregate plots for a link-profile metrics campaign."""

from __future__ import annotations

import argparse
import csv
import math
import os
import statistics
from pathlib import Path
from typing import Any

os.environ.setdefault("MPLCONFIGDIR", "/tmp/matplotlib-sat-updater")

import matplotlib.pyplot as plt


PROFILE_DIRS = [
    ("p0", "P0 laboratorio", "p0-baseline-lab"),
    ("p1", "P1 2% pérdida", "p1-nominal-9600bps-2pct-loss"),
    ("p2", "P2 8% pérdida", "p2-degraded-9600bps-8pct-loss"),
]

MODE_ORDER = [
    ("full", "", "Completa", "#4b5563"),
    ("delta", "gzip", "Delta gzip", "#2563eb"),
    ("delta", "xz", "Delta xz", "#0f766e"),
    ("delta", "none", "Delta sin compresión", "#f59e0b"),
]


def read_rows(campaign_root: Path) -> list[dict[str, Any]]:
    rows: list[dict[str, Any]] = []
    for profile_id, profile_label, dirname in PROFILE_DIRS:
        csv_path = campaign_root / dirname / "updater_metrics.csv"
        if not csv_path.exists():
            raise FileNotFoundError(f"missing campaign CSV: {csv_path}")
        with csv_path.open(newline="", encoding="utf-8") as f:
            for row in csv.DictReader(f):
                row["profile_id"] = profile_id
                row["profile_label"] = profile_label
                rows.append(row)
    return rows


def as_float(row: dict[str, Any], key: str) -> float:
    value = row.get(key, "")
    return float(value) if value not in ("", None) else 0.0


def percentile(values: list[float], pct: float) -> float:
    if not values:
        return 0.0
    ordered = sorted(values)
    index = math.ceil((pct / 100.0) * len(ordered)) - 1
    return ordered[max(0, min(index, len(ordered) - 1))]


def grouped_stats(rows: list[dict[str, Any]]) -> list[dict[str, Any]]:
    stats: list[dict[str, Any]] = []
    for profile_id, profile_label, _dirname in PROFILE_DIRS:
        profile_rows = [row for row in rows if row["profile_id"] == profile_id]
        for strategy, compression, mode_label, color in MODE_ORDER:
            group = [
                row
                for row in profile_rows
                if row["strategy"] == strategy and row.get("compression", "") == compression
            ]
            if not group:
                continue
            successes = sum(row.get("success") == "True" for row in group)
            transfer_durations = [as_float(row, "transfer_duration_sec") for row in group]
            scenario_durations = [as_float(row, "scenario_duration_sec") for row in group]
            stat = {
                "profile_id": profile_id,
                "profile_label": profile_label,
                "strategy": strategy,
                "compression": compression,
                "mode_label": mode_label,
                "color": color,
                "runs": len(group),
                "success_rate": successes / len(group) if group else 0.0,
                "wire_bytes_mean": statistics.mean(as_float(row, "transfer_packet_bytes_sent") for row in group),
                "wire_ratio_mean": statistics.mean(as_float(row, "wire_to_target_ratio") for row in group),
                "transfer_duration_mean": statistics.mean(transfer_durations),
                "transfer_duration_p95": percentile(transfer_durations, 95.0),
                "scenario_duration_mean": statistics.mean(scenario_durations),
                "scenario_duration_p95": percentile(scenario_durations, 95.0),
                "retries_mean": statistics.mean(as_float(row, "transfer_retries") for row in group),
                "ack_timeouts_mean": statistics.mean(as_float(row, "transfer_ack_timeouts") for row in group),
                "ignored_acks_mean": statistics.mean(as_float(row, "transfer_ignored_acks") for row in group),
                "rss_mean": statistics.mean(as_float(row, "target_max_process_rss_kb") for row in group),
                "cpu_jiffies_mean": statistics.mean(as_float(row, "target_process_cpu_jiffies") for row in group),
            }
            stats.append(stat)
    return stats


def style_axis(ax: Any, title: str, ylabel: str = "") -> None:
    ax.set_title(title, fontsize=11, pad=10)
    ax.set_ylabel(ylabel)
    ax.grid(axis="y", color="#d9dde3", linewidth=0.8)
    ax.set_axisbelow(True)
    ax.spines["top"].set_visible(False)
    ax.spines["right"].set_visible(False)


def plot_grouped_bars(
    stats: list[dict[str, Any]],
    out: Path,
    *,
    metric: str,
    title: str,
    ylabel: str,
    scale: float = 1.0,
) -> None:
    fig, ax = plt.subplots(figsize=(8.5, 5.0), constrained_layout=False)
    profiles = [label for _pid, label, _dirname in PROFILE_DIRS]
    x_base = list(range(len(profiles)))
    width = 0.18
    offsets = [-1.5 * width, -0.5 * width, 0.5 * width, 1.5 * width]
    legend_handles = []
    legend_labels = []

    for offset, (_strategy, _compression, mode_label, color) in zip(offsets, MODE_ORDER):
        values = []
        for profile_id, _profile_label, _dirname in PROFILE_DIRS:
            stat = next(s for s in stats if s["profile_id"] == profile_id and s["mode_label"] == mode_label)
            values.append(stat[metric] / scale)
        bars = ax.bar([x + offset for x in x_base], values, width, label=mode_label, color=color)
        legend_handles.append(bars[0])
        legend_labels.append(mode_label)

    ax.set_xticks(x_base, profiles)
    style_axis(ax, title, ylabel)
    fig.subplots_adjust(left=0.11, right=0.99, top=0.9, bottom=0.18)
    fig.legend(
        legend_handles,
        legend_labels,
        loc="lower center",
        ncols=4,
        frameon=False,
        fontsize=9,
        bbox_to_anchor=(0.5, 0.03),
    )
    fig.savefig(out, dpi=180)
    plt.close(fig)


def plot_transfer_duration(stats: list[dict[str, Any]], out: Path) -> None:
    fig, ax = plt.subplots(figsize=(8.5, 4.6), constrained_layout=True)
    profiles = [label for _pid, label, _dirname in PROFILE_DIRS]
    x_base = list(range(len(profiles)))
    width = 0.18
    offsets = [-1.5 * width, -0.5 * width, 0.5 * width, 1.5 * width]

    for offset, (_strategy, _compression, mode_label, color) in zip(offsets, MODE_ORDER):
        means = []
        p95s = []
        for profile_id, _profile_label, _dirname in PROFILE_DIRS:
            stat = next(s for s in stats if s["profile_id"] == profile_id and s["mode_label"] == mode_label)
            means.append(stat["transfer_duration_mean"])
            p95s.append(stat["transfer_duration_p95"])
        xs = [x + offset for x in x_base]
        ax.bar(xs, means, width, label=mode_label, color=color)
        ax.scatter(xs, p95s, color="#111827", marker="_", s=120, zorder=4)

    ax.set_xticks(x_base, profiles)
    style_axis(ax, "Duración de transferencia por perfil", "segundos")
    ax.legend(frameon=False, ncols=2)
    ax.text(0.99, 0.98, "marca negra: p95", transform=ax.transAxes, ha="right", va="top", fontsize=8)
    fig.savefig(out, dpi=180)
    plt.close(fig)


def plot_transfer_duration_slides(stats: list[dict[str, Any]], out: Path) -> None:
    """Create a projection-friendly comparison of the two principal modes."""
    fig, ax = plt.subplots(figsize=(9.0, 4.8), constrained_layout=True)
    profiles = ["P0\nlaboratorio", "P1\n2% pérdida", "P2\n8% pérdida"]
    x_base = list(range(len(profiles)))
    slide_modes = [MODE_ORDER[0], MODE_ORDER[1]]
    width = 0.30
    offsets = [-width / 2.0, width / 2.0]

    maximum = 0.0
    for offset, (_strategy, _compression, mode_label, color) in zip(offsets, slide_modes):
        values = []
        for profile_id, _profile_label, _dirname in PROFILE_DIRS:
            stat = next(
                s
                for s in stats
                if s["profile_id"] == profile_id and s["mode_label"] == mode_label
            )
            values.append(stat["transfer_duration_mean"])
        maximum = max(maximum, *values)
        bars = ax.bar(
            [x + offset for x in x_base],
            values,
            width,
            label=mode_label,
            color=color,
        )
        ax.bar_label(bars, labels=[f"{value:.1f} s" for value in values], padding=4, fontsize=12)

    ax.set_xticks(x_base, profiles, fontsize=13)
    ax.set_ylabel("Duración media (s)", fontsize=13)
    ax.tick_params(axis="y", labelsize=11)
    ax.set_ylim(0, maximum * 1.22)
    ax.grid(axis="y", color="#d9dde3", linewidth=0.9)
    ax.set_axisbelow(True)
    ax.spines["top"].set_visible(False)
    ax.spines["right"].set_visible(False)
    ax.legend(frameon=False, ncols=2, loc="upper left", fontsize=12)
    fig.savefig(out, dpi=180)
    plt.close(fig)


def plot_reliability_resources(stats: list[dict[str, Any]], out: Path) -> None:
    fig, axes = plt.subplots(2, 2, figsize=(9.0, 6.8), constrained_layout=False)
    profiles = [label for _pid, label, _dirname in PROFILE_DIRS]
    x_base = list(range(len(profiles)))
    width = 0.18
    offsets = [-1.5 * width, -0.5 * width, 0.5 * width, 1.5 * width]
    legend_handles = []
    legend_labels = []

    panels = [
        (axes[0][0], "success_rate", "Éxito", "tasa", 1.0),
        (axes[0][1], "retries_mean", "Reintentos medios", "paquetes", 1.0),
        (axes[1][0], "rss_mean", "Memoria residente máxima media", "MiB", 1024.0),
        (axes[1][1], "cpu_jiffies_mean", "CPU medio", "jiffies", 1.0),
    ]
    for ax, metric, title, ylabel, scale in panels:
        for offset, (_strategy, _compression, mode_label, color) in zip(offsets, MODE_ORDER):
            values = []
            for profile_id, _profile_label, _dirname in PROFILE_DIRS:
                stat = next(s for s in stats if s["profile_id"] == profile_id and s["mode_label"] == mode_label)
                values.append(stat[metric] / scale)
            bars = ax.bar([x + offset for x in x_base], values, width, label=mode_label, color=color)
            if ax is axes[0][0]:
                legend_handles.append(bars[0])
                legend_labels.append(mode_label)
        ax.set_xticks(x_base, profiles)
        style_axis(ax, title, ylabel)

    axes[0][0].set_ylim(0, 1.08)
    fig.subplots_adjust(left=0.08, right=0.99, top=0.92, bottom=0.13, hspace=0.48, wspace=0.17)
    fig.legend(
        legend_handles,
        legend_labels,
        loc="lower center",
        ncols=4,
        frameon=False,
        fontsize=9,
        bbox_to_anchor=(0.5, 0.02),
    )
    fig.savefig(out, dpi=180)
    plt.close(fig)


def write_summary_csv(stats: list[dict[str, Any]], out: Path) -> None:
    fields = [
        "profile_id",
        "profile_label",
        "mode_label",
        "runs",
        "success_rate",
        "wire_bytes_mean",
        "wire_ratio_mean",
        "transfer_duration_mean",
        "transfer_duration_p95",
        "scenario_duration_mean",
        "scenario_duration_p95",
        "retries_mean",
        "ack_timeouts_mean",
        "ignored_acks_mean",
        "rss_mean",
        "cpu_jiffies_mean",
    ]
    with out.open("w", newline="", encoding="utf-8") as f:
        writer = csv.DictWriter(f, fieldnames=fields)
        writer.writeheader()
        for stat in stats:
            writer.writerow({field: stat[field] for field in fields})


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser()
    parser.add_argument("campaign_root", type=Path)
    parser.add_argument("--out-dir", type=Path, required=True)
    parser.add_argument("--summary-csv", type=Path)
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    args.out_dir.mkdir(parents=True, exist_ok=True)

    stats = grouped_stats(read_rows(args.campaign_root))
    outputs = {
        "metrics_link_wire_bytes.png": lambda path: plot_grouped_bars(
            stats,
            path,
            metric="wire_bytes_mean",
            title="Kilobytes transmitidos por perfil",
            ylabel="kB",
            scale=1000.0,
        ),
        "metrics_link_transfer_duration.png": lambda path: plot_transfer_duration(stats, path),
        "metrics_link_transfer_duration_slides.png": lambda path: plot_transfer_duration_slides(
            stats, path
        ),
        "metrics_link_reliability_resources.png": lambda path: plot_reliability_resources(stats, path),
    }
    for name, plotter in outputs.items():
        out = args.out_dir / name
        plotter(out)
        print(out)

    if args.summary_csv:
        args.summary_csv.parent.mkdir(parents=True, exist_ok=True)
        write_summary_csv(stats, args.summary_csv)
        print(args.summary_csv)

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
