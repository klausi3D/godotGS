#!/usr/bin/env python3
"""Plot series from a JSON trace as a small SVG line chart (media M3, M5). Standard library only.

    python scripts/media/plot_trace.py --input dolly.json --rows rows --x distance_m \\
        --y rendered_splat_count --title "Splats drawn along the dolly" --out splats.svg

``--rows`` is a dotted path to a list of objects in the input; ``--x`` and each ``--y`` are dotted keys
inside one object (``settle.frames``). A row without a finite number for a series is skipped for that
series and counted. A series with no point at all is an error: an empty chart is never written.

The SVG carries its source: the input file name and the keys plotted, in a caption line.
Exit status: 0 written; 2 input error.
"""
from __future__ import annotations

import argparse
import json
import math
import sys
from pathlib import Path
from typing import List, Optional, Sequence, Tuple
from xml.sax.saxutils import escape

PALETTE = ("#4fa3ff", "#f28e2b", "#59a14f", "#e15759", "#b07aa1")


class InputError(Exception):
    pass


def _get(value, dotted: str):
    for part in dotted.split("."):
        if isinstance(value, dict) and part in value:
            value = value[part]
        elif isinstance(value, list) and part.isdigit() and int(part) < len(value):
            value = value[int(part)]
        else:
            return None
    return value


def _number(value) -> Optional[float]:
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return None
    return float(value) if math.isfinite(value) else None


def series(data, rows_path: str, x_key: str, y_keys: Sequence[str]) -> Tuple[List[List[Tuple[float, float]]], List[int]]:
    rows = _get(data, rows_path) if rows_path else data
    if not isinstance(rows, list) or not rows:
        raise InputError(f"{rows_path or '<root>'} is not a non-empty list")
    out, skipped = [], []
    for key in y_keys:
        points, missing = [], 0
        for row in rows:
            x, y = _number(_get(row, x_key)), _number(_get(row, key))
            if x is None or y is None:
                missing += 1
                continue
            points.append((x, y))
        if not points:
            raise InputError(f"series {key!r} has no point with a numeric {x_key!r} and {key!r}")
        out.append(points)
        skipped.append(missing)
    return out, skipped


def _ticks(lo: float, hi: float, count: int = 5) -> List[float]:
    if hi == lo:
        return [lo]
    return [lo + (hi - lo) * i / (count - 1) for i in range(count)]


def _fmt(value: float) -> str:
    if abs(value) >= 1e6:
        return f"{value / 1e6:.1f}M"
    if abs(value) >= 1e4:
        return f"{value / 1e3:.0f}k"
    if abs(value) >= 100 or value == int(value):
        return f"{value:.0f}"
    return f"{value:.2f}"


def render_svg(all_points, y_keys, x_key, title, source_name, width=720, height=360, skipped=None) -> str:
    left, right, top, bottom = 64, 16, 40, 56
    xs = [p[0] for pts in all_points for p in pts]
    ys = [p[1] for pts in all_points for p in pts]
    x_lo, x_hi = min(xs), max(xs)
    y_lo, y_hi = min(0.0, min(ys)), max(ys)
    if x_hi == x_lo:
        x_hi = x_lo + 1.0
    if y_hi == y_lo:
        y_hi = y_lo + 1.0
    plot_w, plot_h = width - left - right, height - top - bottom

    def sx(x):
        return left + (x - x_lo) / (x_hi - x_lo) * plot_w

    def sy(y):
        return top + plot_h - (y - y_lo) / (y_hi - y_lo) * plot_h

    parts = [f'<svg xmlns="http://www.w3.org/2000/svg" width="{width}" height="{height}" viewBox="0 0 {width} {height}" '
             f'font-family="sans-serif" font-size="12">',
             f'<rect width="{width}" height="{height}" fill="#ffffff"/>',
             f'<text x="{left}" y="22" font-size="14" font-weight="bold">{escape(title)}</text>']
    for tick in _ticks(y_lo, y_hi):
        y = sy(tick)
        parts.append(f'<line x1="{left}" y1="{y:.1f}" x2="{width - right}" y2="{y:.1f}" stroke="#e0e0e0"/>')
        parts.append(f'<text x="{left - 6}" y="{y + 4:.1f}" text-anchor="end">{_fmt(tick)}</text>')
    for tick in _ticks(x_lo, x_hi):
        x = sx(tick)
        parts.append(f'<text x="{x:.1f}" y="{top + plot_h + 16}" text-anchor="middle">{_fmt(tick)}</text>')
    parts.append(f'<line x1="{left}" y1="{top + plot_h}" x2="{width - right}" y2="{top + plot_h}" stroke="#333"/>')
    parts.append(f'<line x1="{left}" y1="{top}" x2="{left}" y2="{top + plot_h}" stroke="#333"/>')
    for index, (points, key) in enumerate(zip(all_points, y_keys)):
        color = PALETTE[index % len(PALETTE)]
        coords = " ".join(f"{sx(x):.1f},{sy(y):.1f}" for x, y in points)
        parts.append(f'<polyline fill="none" stroke="{color}" stroke-width="2" points="{coords}" data-series="{escape(key)}"/>')
        parts.append(f'<rect x="{left + 8 + index * 180}" y="{top - 14}" width="10" height="10" fill="{color}"/>')
        parts.append(f'<text x="{left + 22 + index * 180}" y="{top - 5}">{escape(key)}</text>')
    note = f"x: {x_key}. Source: {source_name}."
    if skipped and any(skipped):
        note += " Rows without a value skipped: " + ", ".join(f"{k} {n}" for k, n in zip(y_keys, skipped) if n) + "."
    parts.append(f'<text x="{left}" y="{height - 12}" fill="#555">{escape(note)}</text>')
    parts.append("</svg>")
    return "\n".join(parts) + "\n"


def main(argv: Optional[Sequence[str]] = None) -> int:
    ap = argparse.ArgumentParser(description="Plot JSON trace series as an SVG line chart.")
    ap.add_argument("--input", type=Path, required=True)
    ap.add_argument("--rows", default="rows", help="dotted path to the list of rows ('' for a top-level list)")
    ap.add_argument("--x", required=True)
    ap.add_argument("--y", action="append", required=True)
    ap.add_argument("--title", default="")
    ap.add_argument("--out", type=Path, required=True)
    ap.add_argument("--width", type=int, default=720)
    ap.add_argument("--height", type=int, default=360)
    args = ap.parse_args(argv)
    try:
        data = json.loads(args.input.read_text(encoding="utf-8"))
        points, skipped = series(data, args.rows, args.x, args.y)
    except (OSError, json.JSONDecodeError, InputError) as exc:
        print(f"plot_trace: {exc}", file=sys.stderr)
        return 2
    svg = render_svg(points, args.y, args.x, args.title or ", ".join(args.y), args.input.name,
                     args.width, args.height, skipped)
    args.out.write_text(svg, encoding="utf-8")
    print(f"plot_trace: wrote {args.out.name} ({sum(len(p) for p in points)} points)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
