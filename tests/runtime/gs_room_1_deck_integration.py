#!/usr/bin/env python3
"""Opt-in Vulkan test for the Deck control. Requires a tests=yes editor, NumPy and a display.

  python tests/runtime/gs_room_1_deck_integration.py --binary <editor> --out <new-folder>

Runs one generated flight at the 30 fps cap, then checks the saved evidence
offline. The injected delay makes this a control, never a performance result.
"""

import argparse
import json
from pathlib import Path
import subprocess
import sys
import tempfile


PROBE = Path(__file__).with_name("gs_room_1_deck.py")
FRAME = 4800  # Outdoor spawn, 80 scene seconds into the flight.
CONTROL = ("--stall-frame", str(FRAME))


def require(condition, reason):
    if not condition:
        raise AssertionError(reason)


def invoke(label, args, status, code=0):
    print(f"[RUN] {label}", flush=True)
    result = subprocess.run([sys.executable, "-B", str(PROBE), *args], capture_output=True)
    require(result.returncode == code, f"{label} exited {result.returncode}, expected {code}")
    report = json.loads(result.stdout)
    require(report["status"] == status, f"{label} did not report {status}")
    return report


def check_capture(record, report):
    rows = record["frames"]
    require(len(rows) == report["frames"] == 5520 and report["scene_s"] == 92, "wrong flight duration")
    require(record["content"] == "generated" and record["fps_cap"] == 30 and record["size"] == [1280, 800]
            and record["preset_before"] is True and record["preset_after"] is True, "wrong preset")
    require(record["stall_frame"] == FRAME and report["engine_and_picture_checks"] == "RECORDED",
            "capture did not verify the control and images")
    previous = record["start_usec"]
    overruns = 0
    for i, row in enumerate(rows):
        elapsed = row["boundary_usec"] - previous
        require(row["frame"] == i and row["drawn_frames"] == 1
                and row["submission"] == record["submission_before"] + i + 1
                and elapsed > 0 and abs(row["frame_ms"] - elapsed / 1000) < 1e-6,
                f"broken draw sequence at frame {i}")
        overruns += elapsed * 30 > 1_000_000
        previous = row["boundary_usec"]
    require(report["process_post_draw_ms"]["over_budget"] == overruns > 0, "missing over-budget draw")
    require(report["gpu_coverage"] >= 0.99, "insufficient GPU timing coverage")

    start, end = record["stall_start_usec"], record["stall_end_usec"]
    row = rows[FRAME]
    require(type(start) is int and type(end) is int and rows[FRAME - 1]["boundary_usec"] <= start
            and end - start >= 80_000 and end <= row["boundary_usec"], "delay missing or outside its draw")
    control = report["stall_control"]
    require(control["frame"] == FRAME and control["phase"] == row["phase"] == "outdoor"
            and control["submission"] == row["submission"] and control["delay_ms"] == (end - start) / 1000
            and control["process_post_draw_ms"] == row["frame_ms"] and control["gs_gpu_ms"] == row["gpu_ms"],
            "reported control does not match the recorded draw")


def run(binary, out):
    out.mkdir(parents=True, exist_ok=False)
    capture, replay = out / "capture", out / "replay"
    captured = invoke("capture", ["--binary", binary, "--out", capture, *CONTROL], "CONTROL RECORDED")
    require(captured == json.loads((capture / "summary.json").read_bytes()), "capture summary mismatch")
    path = capture / "flight.json"
    original = path.read_bytes()
    record = json.loads(original)
    check_capture(record, captured)

    source = ["--record", path]
    analyzed = invoke("replay", [*source, "--out", replay, *CONTROL], "CONTROL ANALYZED")
    require(analyzed == json.loads((replay / "summary.json").read_bytes()), "replay summary mismatch")
    require(analyzed == dict(captured, status="CONTROL ANALYZED", engine_and_picture_checks="NOT RECHECKED"),
            "replay changed measurements or claimed fresh image checks")

    for label, args in (("missing control flag", source), ("wrong frame", [*source, "--stall-frame", str(FRAME + 1)])):
        rejected = invoke(label, args, "UNAVAILABLE", 1)
        require(rejected["reason"] == "ValueError", f"{label} failed for an unrelated reason")
    with tempfile.TemporaryDirectory() as tmp:
        copy = Path(tmp) / "changed.json"
        missing = dict(record)
        del missing["stall_start_usec"], missing["stall_end_usec"]
        for label, changed in (("missing timestamps", missing),
                               ("short delay", dict(record, stall_end_usec=record["stall_start_usec"] + 79_999))):
            copy.write_text(json.dumps(changed, allow_nan=False), encoding="utf-8")
            rejected = invoke(label, ["--record", copy, *CONTROL], "INCOMPLETE", 1)
            require(rejected["frames"] == 5520 and rejected["errors"] == [
                "80 ms delay missing, too short or outside the requested draw"
            ], f"{label} failed for an unrelated reason")
        truncated = dict(record, frames=record["frames"][:-1])
        copy.write_text(json.dumps(truncated, allow_nan=False), encoding="utf-8")
        rejected = invoke("missing final draw", ["--record", copy, *CONTROL], "UNAVAILABLE", 1)
        require(rejected["reason"] == "ValueError", "truncated replay failed for an unrelated reason")
    require(path.read_bytes() == original, "the recorded flight changed during replay")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", required=True)
    parser.add_argument("--out", type=Path, required=True, help="directory that does not yet exist")
    args = parser.parse_args()
    try:
        run(args.binary, args.out)
    except AssertionError as error:
        print(f"[FAIL] {error}")
        return 1
    except FileExistsError:
        print("[FAIL] --out must name a new directory")
        return 1
    except (OSError, ValueError, TypeError, KeyError) as error:
        print(f"[FAIL] {type(error).__name__}")
        return 1
    print(f"[PASS] Deck preset control at frame {FRAME}: 5520 draws, replay and negative controls")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
