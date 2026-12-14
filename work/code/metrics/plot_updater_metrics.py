#!/usr/bin/env python3
"""Plot updater metrics CSV files produced by measure_updater_metrics.py."""

from __future__ import annotations

import argparse
import csv
import os
from pathlib import Path
from typing import Any

os.environ.setdefault("MPLCONFIGDIR", "/tmp/matplotlib-sat-updater")

import matplotlib.pyplot as plt


def as_float(row: dict[str, str], key: str) -> float:
    value = row.get(key, "")
    return float(value) if value not in ("", None) else 0.0


def label_for(row: dict[str, str]) -> str:
    strategy = row.get("strategy", "")
    compression = row.get("compression", "")
    return f"{strategy}+{compression}" if compression else strategy


def load_rows(path: Path) -> list[dict[str, str]]:
    with path.open(newline="", encoding="utf-8") as f:
        rows = list(csv.DictReader(f))
    successful = [row for row in rows if row.get("success") == "True"]
    if not successful:
        raise ValueError(f"no successful metric rows found in {path}")
    return successful


def autolabel(ax: Any, bars: Any, fmt: str = "{:.0f}") -> None:
    for bar in bars:
        height = bar.get_height()
        ax.annotate(
            fmt.format(height),
            xy=(bar.get_x() + bar.get_width() / 2, height),
            xytext=(0, 4),
            textcoords="offset points",
            ha="center",
            va="bottom",
            fontsize=8,
        )


def style_axis(ax: Any, title: str, ylabel: str = "") -> None:
    ax.set_title(title, fontsize=11, pad=10)
    ax.set_ylabel(ylabel)
    ax.grid(axis="y", color="#d9dde3", linewidth=0.8)
    ax.set_axisbelow(True)
    ax.spines["top"].set_visible(False)
    ax.spines["right"].set_visible(False)


def plot_transfer_bytes(rows: list[dict[str, str]], out: Path) -> None:
    labels = [label_for(row) for row in rows]
    wire = [as_float(row, "transfer_packet_bytes_sent") for row in rows]
    payload = [as_float(row, "transfer_payload_bytes") for row in rows]

    fig, ax = plt.subplots(figsize=(7, 4.2), constrained_layout=True)
    x = range(len(rows))
    width = 0.35
    bars_wire = ax.bar([i - width / 2 for i in x], wire, width, label="wire bytes", color="#2563eb")
    bars_payload = ax.bar([i + width / 2 for i in x], payload, width, label="payload/bundle bytes", color="#0f766e")
    ax.set_xticks(list(x), labels)
    style_axis(ax, "Transferred Bytes", "bytes")
    ax.legend(frameon=False)
    autolabel(ax, bars_wire)
    autolabel(ax, bars_payload)
    fig.savefig(out, dpi=160)
    plt.close(fig)


def plot_duration(rows: list[dict[str, str]], out: Path) -> None:
    labels = [label_for(row) for row in rows]
    transfer = [as_float(row, "transfer_duration_sec") for row in rows]
    validate = [as_float(row, "validate_duration_sec") for row in rows]
    activate = [as_float(row, "activation_duration_sec") for row in rows]

    fig, ax = plt.subplots(figsize=(7, 4.2), constrained_layout=True)
    x = range(len(rows))
    ax.bar(x, transfer, label="transfer", color="#2563eb")
    bottom_validate = transfer
    ax.bar(x, validate, bottom=bottom_validate, label="validate", color="#f59e0b")
    bottom_activate = [a + b for a, b in zip(transfer, validate)]
    ax.bar(x, activate, bottom=bottom_activate, label="activate", color="#0f766e")
    totals = [a + b + c for a, b, c in zip(transfer, validate, activate)]
    ax.set_xticks(list(x), labels)
    style_axis(ax, "Measured Duration Components", "seconds")
    ax.legend(frameon=False)
    for i, total in enumerate(totals):
        ax.annotate(f"{total:.1f}s", xy=(i, total), xytext=(0, 4), textcoords="offset points", ha="center", fontsize=8)
    fig.savefig(out, dpi=160)
    plt.close(fig)


def plot_ratios(rows: list[dict[str, str]], out: Path) -> None:
    labels = [label_for(row) for row in rows]
    wire_ratio = [as_float(row, "wire_to_target_ratio") for row in rows]
    patch_ratio = [as_float(row, "patch_to_target_ratio") for row in rows]

    fig, ax = plt.subplots(figsize=(7, 4.2), constrained_layout=True)
    x = range(len(rows))
    width = 0.35
    bars_wire = ax.bar([i - width / 2 for i in x], wire_ratio, width, label="wire / target", color="#7c3aed")
    bars_patch = ax.bar([i + width / 2 for i in x], patch_ratio, width, label="patch / target", color="#dc2626")
    ax.set_xticks(list(x), labels)
    style_axis(ax, "Size Ratios", "ratio")
    ax.legend(frameon=False)
    autolabel(ax, bars_wire, "{:.3f}")
    autolabel(ax, bars_patch, "{:.3f}")
    fig.savefig(out, dpi=160)
    plt.close(fig)


def plot_reliability(rows: list[dict[str, str]], out: Path) -> None:
    labels = [label_for(row) for row in rows]
    attempts = [as_float(row, "transfer_attempts") for row in rows]
    retries = [as_float(row, "transfer_retries") for row in rows]
    timeouts = [as_float(row, "transfer_ack_timeouts") for row in rows]
    ignored = [as_float(row, "transfer_ignored_acks") for row in rows]

    fig, ax = plt.subplots(figsize=(7, 4.2), constrained_layout=True)
    x = range(len(rows))
    width = 0.2
    offsets = [-1.5 * width, -0.5 * width, 0.5 * width, 1.5 * width]
    series = [
        ("attempts", attempts, "#2563eb"),
        ("retries", retries, "#f59e0b"),
        ("ACK timeouts", timeouts, "#dc2626"),
        ("ignored ACKs", ignored, "#0f766e"),
    ]
    for (name, values, color), offset in zip(series, offsets):
        bars = ax.bar([i + offset for i in x], values, width, label=name, color=color)
        autolabel(ax, bars)
    ax.set_xticks(list(x), labels)
    style_axis(ax, "Protocol Reliability Counters", "count")
    ax.legend(frameon=False)
    fig.savefig(out, dpi=160)
    plt.close(fig)


def plot_dashboard(rows: list[dict[str, str]], out: Path) -> None:
    labels = [label_for(row) for row in rows]
    x = range(len(rows))

    fig, axes = plt.subplots(2, 2, figsize=(11, 7.5), constrained_layout=True)
    fig.suptitle("Updater Metrics First Pass", fontsize=15)

    ax = axes[0][0]
    ax.bar(x, [as_float(row, "transfer_packet_bytes_sent") for row in rows], color="#2563eb")
    ax.set_xticks(list(x), labels)
    style_axis(ax, "Wire Bytes", "bytes")

    ax = axes[0][1]
    ax.bar(x, [as_float(row, "transfer_duration_sec") for row in rows], color="#0f766e")
    ax.set_xticks(list(x), labels)
    style_axis(ax, "Transfer Duration", "seconds")

    ax = axes[1][0]
    ax.bar(x, [as_float(row, "wire_to_target_ratio") for row in rows], color="#7c3aed")
    ax.set_xticks(list(x), labels)
    style_axis(ax, "Wire / Target Ratio", "ratio")

    ax = axes[1][1]
    width = 0.25
    ax.bar([i - width for i in x], [as_float(row, "transfer_retries") for row in rows], width, label="retries", color="#f59e0b")
    ax.bar(x, [as_float(row, "transfer_ack_timeouts") for row in rows], width, label="ACK timeouts", color="#dc2626")
    ax.bar([i + width for i in x], [as_float(row, "transfer_ignored_acks") for row in rows], width, label="ignored ACKs", color="#0f766e")
    ax.set_xticks(list(x), labels)
    style_axis(ax, "Reliability Counters", "count")
    ax.legend(frameon=False)

    fig.savefig(out, dpi=170)
    plt.close(fig)


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser()
    parser.add_argument("csv", type=Path, help="CSV from measure_updater_metrics.py")
    parser.add_argument("--out-dir", type=Path, help="Directory for PNG plots")
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    rows = load_rows(args.csv)
    out_dir = args.out_dir or args.csv.parent / "graphs"
    out_dir.mkdir(parents=True, exist_ok=True)

    plots = {
        "updater_metrics_dashboard.png": plot_dashboard,
        "transfer_bytes.png": plot_transfer_bytes,
        "duration_components.png": plot_duration,
        "size_ratios.png": plot_ratios,
        "reliability_counters.png": plot_reliability,
    }
    for name, plotter in plots.items():
        path = out_dir / name
        plotter(rows, path)
        print(path)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
