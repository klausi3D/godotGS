#!/usr/bin/env python3
"""Compose an HLOD pop-capture into frames with a side panel (medium M2a). Standard library + ffmpeg.

Input: the ``out_dir`` of ``tests/runtime/hlod_pop/run_pop_capture.py`` (``dolly.json`` and
``frames/NNNN.png``). Output: ``--out/NNNN.png``, each the capture frame with a panel on the right that
states what the frame shows, read from that step's ``dolly.json`` row:

- step, camera distance;
- HLOD nodes drawn, splats drawn, nodes still loading, cross-fade pairs;
- whether the step was settled. A step taken without waiting (``settle_each_step: false``) is labelled
  "not settled: streaming in progress"; a step whose settle deadline expired is labelled so. A caption
  must never present either as a finished cut;
- a bar for the drawn node count, relative to the largest count in the capture.

``dolly.json`` has no per-node level, so the panel shows no level histogram; the level tint debug view
(``debug/show_hlod_level_tint``) is the way to show levels.

Fails closed: no rows, a row whose screenshot failed or is missing, or an ffmpeg error stops the run.
Exit status: 0 composed; 1 a frame failed; 2 usage or input error.
"""
from __future__ import annotations

import argparse
import json
import shutil
import subprocess
import sys
from pathlib import Path
from typing import Callable, List, Optional, Sequence

PANEL_WIDTH = 360
PANEL_COLOR = "0x101418"
BAR_COLOR = "0x4fa3ff"

Runner = Callable[..., subprocess.CompletedProcess]


class InputError(Exception):
    pass


def _int(value) -> Optional[int]:
    return int(value) if isinstance(value, (int, float)) and not isinstance(value, bool) else None


def settle_label(row: dict) -> str:
    settle = row.get("settle")
    if not isinstance(settle, dict) or not settle:
        return "not settled: streaming in progress"
    if settle.get("settled") is True:
        return "settled"
    return "not settled: settle deadline expired"


def panel_rows(dolly: dict) -> List[dict]:
    rows = dolly.get("rows") if isinstance(dolly, dict) else None
    if not isinstance(rows, list) or not rows:
        raise InputError("dolly.json has no rows")
    drawn_counts = []
    for row in rows:
        ids = row.get("drawn_node_ids")
        drawn_counts.append(len(ids) if isinstance(ids, list) else None)
    largest = max((c for c in drawn_counts if c is not None), default=0)
    last_step = max(_int(r.get("step")) or 0 for r in rows)
    panels = []
    for row, drawn in zip(rows, drawn_counts):
        step = _int(row.get("step"))
        if step is None:
            raise InputError("a dolly row has no step")
        if row.get("shot_error"):
            raise InputError(f"step {step}: the screenshot failed ({row['shot_error']})")
        shot = row.get("shot")
        if not isinstance(shot, str) or not shot:
            raise InputError(f"step {step}: no screenshot recorded")
        distance = row.get("distance_m")
        splats = _int(row.get("rendered_splat_count"))
        loading = _int(row.get("hlod_stream_loading_nodes"))
        fades = _int(row.get("hlod_fade_pairs"))
        lines = [
            "HLOD cut",
            f"step {step} / {last_step}",
            f"distance {distance:.1f} m" if isinstance(distance, (int, float)) else "distance n/a",
            f"nodes drawn {drawn}" if drawn is not None else "nodes drawn n/a",
            f"splats drawn {splats:,}" if splats is not None else "splats drawn n/a",
            f"nodes loading {loading}" if loading is not None else "nodes loading n/a",
            f"cross-fade pairs {fades}" if fades is not None else "cross-fade pairs n/a",
            settle_label(row),
        ]
        fraction = (drawn / largest) if (drawn is not None and largest > 0) else 0.0
        panels.append({"step": step, "shot": shot, "lines": lines, "bar_fraction": round(fraction, 4),
                       "settled": settle_label(row) == "settled"})
    return panels


def ffmpeg_command(ffmpeg: str, frame: Path, text_rel: str, out_rel: str, bar_fraction: float,
                   fontfile: Optional[str]) -> List[str]:
    """One ffmpeg call per frame. Paths inside the filter are relative to the output dir (cwd), so no
    drive colon ever needs filter escaping."""
    bar_width = int(round((PANEL_WIDTH - 32) * bar_fraction))
    font = f":fontfile={fontfile}" if fontfile else ""
    filters = [
        f"pad=iw+{PANEL_WIDTH}:ih:0:0:color={PANEL_COLOR}",
        f"drawtext=textfile={text_rel}{font}:fontcolor=white:fontsize=20:line_spacing=8:x=main_w-{PANEL_WIDTH}+16:y=16",
    ]
    if bar_width > 0:
        filters.append(f"drawbox=x=iw-{PANEL_WIDTH}+16:y=ih-40:w={bar_width}:h=14:color={BAR_COLOR}:t=fill")
    return [ffmpeg, "-v", "error", "-y", "-i", str(frame), "-vf", ",".join(filters), out_rel]


def compose(capture: Path, out: Path, ffmpeg: str = "ffmpeg", fontfile: Optional[str] = None,
            runner: Runner = subprocess.run) -> List[dict]:
    dolly_path = capture / "dolly.json"
    try:
        dolly = json.loads(dolly_path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        raise InputError(f"cannot read {dolly_path.name}: {exc}") from exc
    panels = panel_rows(dolly)
    for panel in panels:
        if not (capture / panel["shot"]).is_file():
            raise InputError(f"step {panel['step']}: {panel['shot']} is missing")
    out.mkdir(parents=True, exist_ok=True)
    (out / "text").mkdir(exist_ok=True)
    if fontfile:
        # Copied next to the output so the filter names it relatively (a drive colon would need escaping).
        font_path = Path(fontfile)
        if not font_path.is_file():
            raise InputError(f"--fontfile {fontfile} is not a file")
        local_font = f"font{font_path.suffix.lower()}"
        shutil.copyfile(font_path, out / local_font)
        fontfile = local_font
    for index, panel in enumerate(panels):
        text_rel = f"text/{index:04d}.txt"
        # Bytes, not text mode: a CR from Windows newline translation is drawn as a glyph by drawtext.
        (out / text_rel).write_bytes(("\n".join(panel["lines"]) + "\n").encode("utf-8"))
        command = ffmpeg_command(ffmpeg, (capture / panel["shot"]).resolve(), text_rel, f"{index:04d}.png",
                                 panel["bar_fraction"], fontfile)
        proc = runner(command, cwd=str(out))
        if proc.returncode != 0:
            raise RuntimeError(f"ffmpeg failed on step {panel['step']} (exit {proc.returncode})")
    (out / "strip.json").write_text(json.dumps({"panels": panels}, indent=2) + "\n", encoding="utf-8")
    return panels


def main(argv: Optional[Sequence[str]] = None, runner: Runner = subprocess.run) -> int:
    ap = argparse.ArgumentParser(description="Compose an HLOD pop capture with a side panel.")
    ap.add_argument("--capture", type=Path, required=True, help="run_pop_capture.py out_dir")
    ap.add_argument("--out", type=Path, required=True)
    ap.add_argument("--ffmpeg", default="ffmpeg")
    ap.add_argument("--fontfile", default=None, help="font file for drawtext; needed where ffmpeg has no fontconfig (Windows builds)")
    args = ap.parse_args(argv)
    try:
        panels = compose(args.capture, args.out, args.ffmpeg, args.fontfile, runner)
    except InputError as exc:
        print(f"compose_hlod_strip: {exc}", file=sys.stderr)
        return 2
    except (RuntimeError, OSError) as exc:
        print(f"compose_hlod_strip: {exc}", file=sys.stderr)
        return 1
    unsettled = sum(1 for p in panels if not p["settled"])
    print(f"compose_hlod_strip: {len(panels)} frame(s), {unsettled} not settled")
    return 0


if __name__ == "__main__":
    sys.exit(main())
