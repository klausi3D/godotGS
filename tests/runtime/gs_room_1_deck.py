#!/usr/bin/env python3
"""Optional GS-ROOM-1 Vulkan probe for the Steam Deck preset. Requires NumPy and a display to capture.

  python tests/runtime/gs_room_1_deck.py --binary <editor> --out <new-folder>
  python tests/runtime/gs_room_1_deck.py --binary <editor> --out <other-folder> --free
  python tests/runtime/gs_room_1_deck.py --record <generated-flight.json>
  python tests/runtime/gs_room_1_deck.py --binary <editor> --out <control-folder> --stall-frame 4800
  python tests/runtime/gs_room_1_deck.py --record <control-folder>/flight.json --stall-frame 4800

Run the opt-in GPU integration test with a tests=yes editor and a fresh output directory:
  python tests/runtime/gs_room_1_deck_integration.py --binary <editor> --out <new-folder>

The generated flight advances 5,520 steps at 60 scene Hz. Its 92 scene seconds
take about 184 wall seconds at the 30 fps cap. The engine limiter contributes
to post-draw intervals. --free removes that cap without skipping any draws.
A strict budget exceedance includes pacing jitter. GS timestamps cover only
the splat passes. Neither clock measures Present or verifies Deck hardware.
--stall-frame requests an 80 ms delay at one zero-based draw. CONTROL results
include this delay and cannot be used for performance comparisons. Replay
requires the same frame number. A missing GS time at that draw stays null.

Exit 0 means data recorded or analyzed, irrespective of overruns. A previous
full synthetic flight can be analyzed at its own settings, without rerunning
Godot or rechecking images. Deck records need post-draw admission samples
from spawn onward. Peak-only Deck records are INCOMPLETE. No scan inputs,
engine logs or images are exported.
"""

from __future__ import annotations

import argparse
import json
import re
import shutil
import subprocess
import tempfile
from pathlib import Path

import gs_room_1_flight_report as flight

TARGET_HZ = 30
OUTDOOR_SPAWN = 480  # Contract with outdoor.gd. A record cannot shorten the required window.
PAIR_FIELDS = ("local_frame", "submission", "main_view", "camera_frame", "view_frame", "visible", "admitted", "refused")


def _outdoor_pairs(outdoor, rows, copies, errors):
    """Bind the camera and admission counters to each completed outdoor draw."""
    expected = {r["local_frame"]: r for r in rows
                if r["phase"] == "outdoor" and r["local_frame"] >= OUTDOOR_SPAWN}
    before = outdoor.get("main_before_spawn")
    samples = outdoor.get("admission_samples")
    if (not expected or copies is None or not flight._integer(outdoor.get("spawn_local_frame"))
            or outdoor["spawn_local_frame"] != OUTDOOR_SPAWN or not flight._integer(before) or not before
            or not isinstance(samples, list)):
        errors.append("missing outdoor admission series or spawn anchor")
        return 0, len(expected), None

    pairs = []
    partial = []
    previous_local = -1
    for sample in samples:
        if (not isinstance(sample, dict) or sample.get("active") is not True
                or not all(flight._integer(sample.get(key)) for key in PAIR_FIELDS)):
            continue
        local = sample["local_frame"]
        # This single-camera flight runs one pipeline pass per main view. Shadows
        # no longer run that pipeline (RenderFrameContextManager::FrameState).
        # Camera and HLOD IDs precede completion. Both uint32 counters advance
        # at completion. Submission has its own origin in the flight record.
        prior = before + local - OUTDOOR_SPAWN
        if (local <= previous_local or local not in expected or sample["submission"] != expected[local]["submission"]
                or sample["main_view"] != prior + 1 or sample["main_view"] >= 2**32
                or sample["view_frame"] != prior or sample["camera_frame"] != prior
                or sample["visible"] != sample["admitted"] + sample["refused"]):
            continue
        previous_local = local
        pairs.append((sample["admitted"], sample["refused"]))
        if sample["admitted"] < copies or sample["refused"]:
            partial.append({"frame": expected[local]["frame"], "visible": sample["visible"],
                            "admitted": sample["admitted"], "refused": sample["refused"]})
    if len(samples) != len(expected) or len(pairs) != len(expected):
        errors.append("missing, extra, inconsistent or stale outdoor admission samples")
    elif (max(a for a, _ in pairs), max(r for _, r in pairs)) != (outdoor.get("max_admitted"), outdoor.get("max_refused")):
        errors.append("outdoor admission peaks disagree with samples")
    return len(pairs), len(expected), partial if pairs else None


def _timing(rows, start, key, distribution):
    measured = [row for row in rows if row[key] is not None]
    if not measured:
        return {"samples": 0, "missing": len(rows), "over_budget": None}
    return {
        "samples": len(measured), "missing": len(rows) - len(measured),
        "over_budget": sum(row[key] > 1000 / TARGET_HZ for row in measured),
        **{k: distribution[k] for k in ("p50", "p95", "p99", "max")},
        "slowest": [{"frame": r["frame"], "phase": r["phase"], "ms": r[key],
                     "scene_s": r["frame"] / flight.HZ, "wall_s": (r["boundary_usec"] - start) / 1e6}
                    for r in sorted(measured, key=lambda row: row[key], reverse=True)[:3]],
    }


def _stall_control(record, index, errors):
    """A naturally slow draw does not prove that the injection ran inside it."""
    row = record["frames"][index]
    previous = record["frames"][index - 1]["boundary_usec"] if index else record["start_usec"]
    start, end = record.get("stall_start_usec"), record.get("stall_end_usec")
    delay = None
    if flight._integer(start) and flight._integer(end) and previous <= start <= end <= row["boundary_usec"]:
        delay = (end - start) / 1000
    if delay is None or delay < 80:
        errors.append("80 ms delay missing, too short or outside the requested draw")
    return {"frame": index, "phase": row["phase"], "submission": row["submission"],
            "delay_ms": delay, "process_post_draw_ms": row["frame_ms"], "gs_gpu_ms": row["gpu_ms"]}


def analyze(record, *, capture=None, free=False, stall_frame=-1):
    """Reuse the full serial, cooldown, switch, coverage and loss checks before counting."""
    if (not isinstance(record, dict) or record.get("content") != "generated"
            or record.get("inspection") is not False or record.get("keep_world_node") is not True):
        raise ValueError("expected an unmodified full generated flight")
    if stall_frame == -1 and ("stall_start_usec" in record or "stall_end_usec" in record):
        raise ValueError("unexpected control timestamps")
    summary = flight.summarize(record, stall_frame=stall_frame)
    if not summary["overall"]:
        raise ValueError("incomplete or inconsistent measurements")
    size, cap = record.get("size"), record.get("fps_cap")
    outdoor = record["phases"]["outdoor"]
    # A missing read starts at -1 in outdoor.gd. Never report that as a count.
    copies, admitted, refused = (outdoor[key] if flight._integer(outdoor.get(key)) else None
                                 for key in ("copies", "max_admitted", "max_refused"))
    if (not isinstance(size, list) or len(size) != 2 or not all(type(v) is int and v > 0 for v in size)
            or not flight._integer(cap) or type(record.get("deck_preset")) is not bool):
        raise ValueError("invalid run settings")
    active = (record["deck_preset"] and size == [1280, 800] and copies == 100 and cap in (0, TARGET_HZ)
              and record.get("preset_before") is True and record.get("preset_after") is True)
    errors = summary["errors"].copy()
    control = _stall_control(record, stall_frame, errors) if stall_frame != -1 else None
    pairs = expected = partial = None
    if copies is None:
        errors.append("missing outdoor copy count")
    if capture is not None or record["deck_preset"]:
        pairs, expected, partial = _outdoor_pairs(outdoor, record["frames"], copies, errors)
        if admitted is None or refused is None:
            errors.append("missing outdoor admission or refusal peak")
        if admitted == 0:
            errors.append("no outdoor admission observed")
        if refused:
            errors.append("outdoor object refusal observed")
    if (capture is not None or control is not None) and not active:
        errors.append("preset readback mismatch")
    elif capture is not None and cap != (0 if free else TARGET_HZ):
        errors.append("frame rate cap mismatch")
    if capture is not None and not capture["complete"]:
        errors.append("flight including engine and picture checks incomplete")

    rows = record["frames"]
    mode = "ANALYZED" if capture is None else "RECORDED"
    if control is not None:
        mode = "CONTROL " + mode
    checks = "NOT RECHECKED" if capture is None else ("RECORDED" if capture["complete"] else "INCOMPLETE")
    result = {
        "schema": "gs-room-1/deck-probe/v1", "status": "INCOMPLETE" if errors else mode,
        "errors": errors, "content": "generated", "size": size, "fps_cap": cap, "outdoor_copies": copies,
        "outdoor_max_admitted": admitted, "outdoor_max_refused": refused,
        "outdoor_pairs": pairs, "outdoor_expected_pairs": expected,
        "outdoor_partial_frames": partial,
        "outdoor_fewer_candidate_frames": sum(p["visible"] < copies for p in partial) if partial is not None else None,
        "outdoor_refusal_frames": sum(p["refused"] > 0 for p in partial) if partial is not None else None,
        "outdoor_scope": "Copies count spawned nodes. Peaks can come from different frames. Partial frames list "
                         "valid readings below the copy count or with refusals. Visible counts view candidates, "
                         "not pixels. Per-copy identity and visibility are unmeasured.",
        "preset_readback": "1280x800 Vulkan Forward+ MSAA off" if active else "UNVERIFIED",
        "steam_deck_hardware": "UNVERIFIED", "present": "NOT MEASURED",
        "engine_and_picture_checks": checks,
        "frames": len(rows), "scene_hz": flight.HZ, "scene_s": len(rows) / flight.HZ,
        "wall_s": (record["end_usec"] - record["start_usec"]) / 1e6,
        "target_hz": TARGET_HZ, "budget_ms": 1000 / TARGET_HZ,
        "stall_control": control,
        "scope": "Post-draw intervals include pacing and scene updates. GS GPU times cover splat passes only.",
        "gpu_coverage": summary["overall"]["gpu_coverage"],
    }
    for key, length in (("commit", 40), ("binary_sha256", 64)):
        value = record.get(key)
        if isinstance(value, str) and len(value) == length and re.fullmatch("[0-9a-fA-F]+", value):
            result[key] = value
    for field, key in (("process_post_draw_ms", "frame_ms"), ("gs_gpu_ms", "gpu_ms")):
        clock = result[field] = _timing(rows, record["start_usec"], key, summary["overall"][key])
        phases = {name: data[key]["p95"] if data[key] else None for name, data in summary["phases"].items()}
        clock["phase_p95"] = phases
        measured = [name for name, value in phases.items() if value is not None]
        clock["worst_phase_by_p95"] = max(measured, key=phases.get) if measured else None
    return result


def _capture(binary, free, stall_frame=-1):
    import gs_room_1 as room

    # Bypass scan_path entirely, including the optional GS_ROOM_SCAN environment variable.
    options = argparse.Namespace(binary=binary, deck=True, size=None, free=free, section="", stall_frame=stall_frame,
                                 inspect=False, recreate_world=False, reflection_probe=False, timeout=1500,
                                 warmup_timeout_ms=60000)
    with tempfile.TemporaryDirectory(prefix="gs-room-1-preset-") as directory:
        work = Path(directory)
        raw = work / "results"
        raw.mkdir()
        summary = room._fly(options, work, raw, scan="", deck_probe=True)
        record = json.loads((raw / "flight.json").read_bytes())
        result = analyze(record, capture=summary, free=free, stall_frame=stall_frame)
        # Reuse the flight's numeric allowlist so diagnostics, log text and paths stay temporary.
        filtered = room.private_record(record)
        for key in ("stall_start_usec", "stall_end_usec"):
            if flight._integer(record.get(key)):
                filtered[key] = record[key]
        # Preserve numeric evidence for offline reanalysis without copying arbitrary diagnostics.
        source = record["phases"]["outdoor"]
        outdoor = filtered["phases"]["outdoor"]
        if flight._integer(source.get("main_before_spawn")):
            outdoor["main_before_spawn"] = source["main_before_spawn"]
        if isinstance(source.get("admission_samples"), list):
            outdoor["admission_samples"] = [
                {key: row[key] for key in (*PAIR_FIELDS, "active") if type(row.get(key)) in (int, bool)}
                if isinstance(row, dict) else {} for row in source["admission_samples"]
            ]
        filtered.update(content="generated", preset_before=record.get("preset_before") is True,
                        preset_after=record.get("preset_after") is True)
        return result, filtered


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--binary")
    source.add_argument("--record", type=Path)
    parser.add_argument("--out", type=Path, help="new or empty folder, required for capture")
    parser.add_argument("--free", action="store_true", help="capture without the 30 fps cap")
    parser.add_argument("--stall-frame", type=int,
                        help="inject or verify an 80 ms control delay at a zero-based draw")
    args = parser.parse_args(argv)
    if args.stall_frame is not None and not 0 <= args.stall_frame < max(stop for _, stop in flight.PHASES.values()) * flight.HZ:
        parser.error("--stall-frame outside flight")
    stall_frame = -1 if args.stall_frame is None else args.stall_frame
    if (args.record and args.free) or (args.binary is not None and not args.out):
        parser.error("--free applies only to capture, which requires --out")
    out = args.out
    try:
        if out:
            out.mkdir(parents=True, exist_ok=True)
            if any(out.iterdir()):
                parser.error("output folder must be empty")
        if args.record:
            result = analyze(json.loads(args.record.read_bytes()), stall_frame=stall_frame)
        else:
            binary = shutil.which(args.binary)
            if not binary:
                raise FileNotFoundError()
            result, record = _capture(str(Path(binary).resolve()), args.free, stall_frame)
            with (out / "flight.json").open("x", encoding="utf-8") as file:
                json.dump(record, file, allow_nan=False)
    except (OSError, ValueError, TypeError, KeyError, subprocess.TimeoutExpired) as error:
        # Never pass through file names, engine messages or malformed input.
        result = {"status": "UNAVAILABLE", "reason": type(error).__name__}
    text = json.dumps(result, indent=2, allow_nan=False)
    if out:
        try:
            with (out / "summary.json").open("x", encoding="utf-8") as file:
                file.write(text + "\n")
        except OSError:
            return 1
    print(text)
    return 0 if result["status"] in ("ANALYZED", "RECORDED", "CONTROL ANALYZED", "CONTROL RECORDED") else 1


if __name__ == "__main__":
    raise SystemExit(main())
