#!/usr/bin/env python3
"""Create figures from one or more Raspberry Pi HIL metrics CSVs."""

from __future__ import annotations

import argparse
import csv
import math
import os
import re
import statistics
from pathlib import Path
from typing import Any

os.environ.setdefault("MPLCONFIGDIR", "/tmp/matplotlib-sat-updater")

import matplotlib.pyplot as plt


MODES = [
    ("full", "", "Completa", "#4b5563"),
    ("delta", "gzip", "Delta gzip", "#2563eb"),
]


def as_float(row: dict[str, str], key: str) -> float:
    value = row.get(key, "")
    return float(value) if value not in ("", None) else 0.0


def percentile(values: list[float], pct: float) -> float:
    ordered = sorted(values)
    index = math.ceil((pct / 100.0) * len(ordered)) - 1
    return ordered[max(0, min(index, len(ordered) - 1))]


def infer_profile_label(path: Path) -> str:
    match = re.search(r"(?:^|[-_])p([0-9]+)(?:[-_]|$)", path.parent.name.lower())
    if match:
        return f"P{match.group(1)}"
    return path.parent.name


def load_stats(path: Path) -> dict[str, Any]:
    with path.open(newline="", encoding="utf-8") as csv_file:
        rows = list(csv.DictReader(csv_file))
    if not rows:
        raise ValueError(f"no metric rows found in {path}")

    stats: list[dict[str, Any]] = []
    for strategy, compression, label, color in MODES:
        group = [
            row
            for row in rows
            if row.get("strategy") == strategy
            and row.get("compression", "") == compression
        ]
        if not group:
            raise ValueError(f"missing HIL mode {strategy}/{compression or 'none'} in {path}")

        durations = [as_float(row, "transfer_duration_sec") for row in group]
        stats.append(
            {
                "label": label,
                "color": color,
                "runs": len(group),
                "success_rate": sum(row.get("success") == "True" for row in group) / len(group),
                "wire_kib_mean": statistics.mean(
                    as_float(row, "transfer_packet_bytes_sent") for row in group
                )
                / 1024.0,
                "duration_mean": statistics.mean(durations),
                "duration_p95": percentile(durations, 95.0),
                "retries_mean": statistics.mean(
                    as_float(row, "transfer_retries") for row in group
                ),
                "timeouts_mean": statistics.mean(
                    as_float(row, "transfer_ack_timeouts") for row in group
                ),
                "rss_mib_mean": statistics.mean(
                    as_float(row, "target_max_process_rss_kb") for row in group
                )
                / 1024.0,
            }
        )
    return {"label": infer_profile_label(path), "modes": stats}


def style_axis(ax: Any, title: str, ylabel: str) -> None:
    ax.set_title(title, fontsize=11, pad=8)
    ax.set_ylabel(ylabel)
    ax.grid(axis="y", color="#d9dde3", linewidth=0.8)
    ax.set_axisbelow(True)
    ax.spines["top"].set_visible(False)
    ax.spines["right"].set_visible(False)


def label_bars(ax: Any, bars: Any, fmt: str) -> None:
    for bar in bars:
        height = bar.get_height()
        ax.annotate(
            fmt.format(height),
            xy=(bar.get_x() + bar.get_width() / 2.0, height),
            xytext=(0, 3),
            textcoords="offset points",
            ha="center",
            va="bottom",
            fontsize=9,
        )


def grouped_bars(
    ax: Any,
    profiles: list[dict[str, Any]],
    key: str,
    *,
    fmt: str,
) -> list[list[Any]]:
    x = list(range(len(profiles)))
    width = 0.34
    bar_groups: list[list[Any]] = []
    for mode_index, (_, _, mode_label, color) in enumerate(MODES):
        positions = [
            value + (mode_index - (len(MODES) - 1) / 2.0) * width for value in x
        ]
        bars = ax.bar(
            positions,
            [profile["modes"][mode_index][key] for profile in profiles],
            color=color,
            label=mode_label,
            width=width,
        )
        label_bars(ax, bars, fmt)
        bar_groups.append(list(bars))
    ax.set_xticks(x, [profile["label"] for profile in profiles])
    return bar_groups


def plot_transfer_summary(profiles: list[dict[str, Any]], out: Path) -> None:
    fig, axes = plt.subplots(1, 2, figsize=(9.0, 4.3), constrained_layout=True)
    fig.suptitle("Raspberry Pi Zero W HIL: costo de transferencia firmado", fontsize=14)

    ax = axes[0]
    grouped_bars(ax, profiles, "wire_kib_mean", fmt="{:.1f}")
    style_axis(ax, "Bytes transmitidos", "KiB")
    ax.legend(frameon=False, loc="upper right")

    ax = axes[1]
    bar_groups = grouped_bars(ax, profiles, "duration_mean", fmt="{:.1f}")
    for mode_index, bars in enumerate(bar_groups):
        ax.scatter(
            [bar.get_x() + bar.get_width() / 2.0 for bar in bars],
            [profile["modes"][mode_index]["duration_p95"] for profile in profiles],
            color="#111827",
            marker="_",
            s=120,
            zorder=4,
            label="p95" if mode_index == 0 else None,
        )
    style_axis(ax, "Duración de transferencia", "s")
    ax.legend(frameon=False, loc="upper right")

    fig.savefig(out, dpi=180)
    plt.close(fig)


def plot_transfer_summary_slides(profiles: list[dict[str, Any]], out: Path) -> None:
    """Create a projection-friendly direct comparison for the degraded profile."""
    profile = next((item for item in profiles if item["label"] == "P2"), profiles[-1])
    full, delta = profile["modes"]
    fig, axes = plt.subplots(1, 2, figsize=(9.0, 4.2), constrained_layout=True)
    fig.suptitle("Perfil P2 · 9600 bit/s · 8% pérdida", fontsize=17)

    panels = [
        (axes[0], "wire_kib_mean", "Bytes transmitidos", "KiB", 1),
        (axes[1], "duration_mean", "Duración de transferencia", "s", 2),
    ]
    for ax, key, title, unit, decimals in panels:
        values = [full[key], delta[key]]
        labels = [full["label"], delta["label"]]
        colors = [full["color"], delta["color"]]
        bars = ax.barh(labels, values, color=colors, height=0.55)
        ax.invert_yaxis()
        ax.set_title(title, fontsize=15, pad=10)
        ax.set_xlim(0, max(values) * 1.32)
        ax.tick_params(axis="y", labelsize=13)
        ax.tick_params(axis="x", labelsize=11)
        ax.grid(axis="x", color="#d9dde3", linewidth=0.9)
        ax.set_axisbelow(True)
        ax.spines["top"].set_visible(False)
        ax.spines["right"].set_visible(False)
        ax.spines["left"].set_visible(False)
        fmt = f"{{:.{decimals}f}} {unit}"
        ax.bar_label(
            bars,
            labels=[fmt.format(value) for value in values],
            padding=5,
            fontsize=13,
            fontweight="bold",
        )

    fig.savefig(out, dpi=180)
    plt.close(fig)


def plot_reliability_resources(profiles: list[dict[str, Any]], out: Path) -> None:
    fig, axes = plt.subplots(2, 2, figsize=(9.0, 6.8))
    fig.suptitle("Raspberry Pi Zero W HIL: confiabilidad y recursos", fontsize=14)

    panels = [
        (axes[0][0], "success_rate", "Tasa de éxito", "fracción", "{:.2f}"),
        (axes[0][1], "retries_mean", "Reintentos medios", "paquetes", "{:.1f}"),
        (axes[1][0], "timeouts_mean", "Vencimientos ACK medios", "paquetes", "{:.1f}"),
        (axes[1][1], "rss_mib_mean", "RSS máximo medio", "MiB", "{:.1f}"),
    ]
    legend_handles: list[Any] = []
    for panel_index, (ax, key, title, ylabel, fmt) in enumerate(panels):
        bar_groups = grouped_bars(ax, profiles, key, fmt=fmt)
        if panel_index == 0:
            legend_handles = [bars[0] for bars in bar_groups]
        style_axis(ax, title, ylabel)
    axes[0][0].set_ylim(0.0, 1.08)
    fig.legend(
        legend_handles,
        [mode[2] for mode in MODES],
        frameon=False,
        loc="lower center",
        ncol=len(MODES),
        bbox_to_anchor=(0.5, 0.005),
    )
    fig.tight_layout(rect=(0.0, 0.06, 1.0, 0.94))

    fig.savefig(out, dpi=180)
    plt.close(fig)


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser()
    parser.add_argument(
        "csv",
        type=Path,
        nargs="+",
        help="one or more profile CSVs from measure_updater_metrics.py",
    )
    parser.add_argument("--out-dir", type=Path, required=True)
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    args.out_dir.mkdir(parents=True, exist_ok=True)
    profiles = [load_stats(path) for path in args.csv]

    outputs = {
        "pi_zero_hil_transfer_summary.png": plot_transfer_summary,
        "pi_zero_hil_transfer_summary_slides.png": plot_transfer_summary_slides,
        "pi_zero_hil_reliability_resources.png": plot_reliability_resources,
    }
    for name, plotter in outputs.items():
        out = args.out_dir / name
        plotter(profiles, out)
        print(out)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
