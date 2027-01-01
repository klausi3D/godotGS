"""Optional synthetic #1554 probe. Compare the response to a background change at fixed camera angles.

python tests/runtime/gs_room_1_wall.py --binary <editor> --out <new folder> [--size-800p] [--sparse FULL_RUN_DIR]
Exit 0 expected behavior, 1 leak or missing sparse-wall response, 2 usage error, 3 incomplete evidence.
The metric is the mean of the largest absolute RGB8 channel difference per pixel,
divided by 255. The sparse control checks whether this response increases when
removing alternate rows. It cannot certify the shape of the openings.
This diagnostic does not change GS-ROOM-1 expectations.
"""

import argparse
import hashlib
import json
import math
from pathlib import Path
import struct
import subprocess
import tempfile
import zlib

import gs_room_1 as room


def sparse_room():
    content = room.content
    walls = content.room()

    def plaster(row):
        x, _, z = row[0]
        return x == -content.HALF_X or z == content.HALF_Z

    levels = sorted({row[0][1] for row in walls if plaster(row)})
    if len(levels) < 3:
        raise room.Blind("not enough rows on the generated walls")
    gaps = set(levels[1::2])
    return [row for row in walls if not plaster(row) or row[0][1] not in gaps] + content.plant()


def poses(sparse=False):
    # The outer edge of the projected sheet moves across the frustum here.
    # Check both sides, including the neighbours of the original 45 degree pose.
    angles = (-50, -46, -45, -40, -30, 0, 7, 12, 15, 25, 30, 35, 40, 44, 45, 46, 50)
    for yaw in angles:
        if sparse and abs(yaw) not in (0, 30, 45, 46, 50):
            continue
        yield dict(name=f"near_{yaw}", yaw=yaw, distance=0.3, wall=True)
    if not sparse:
        yield dict(name="far", yaw=0, distance=2.0, wall=True)
    yield dict(name="open", yaw=0, distance=0.3, wall=False)


def measure(shots, size, msaa, sparse=False):
    record = shots.record
    plan = list(poses(sparse))
    pairs = record.get("samples") if isinstance(record, dict) else None
    if (not isinstance(record, dict) or record.get("complete") is not True or record.get("problem") != "" or not record.get("adapter")
            or record.get("size") != size or record.get("msaa") != msaa or not isinstance(pairs, list)
            or len(pairs) != len(plan)):
        raise room.Blind("incomplete or unexpected capture")
    result = {}
    last = -1
    for pose, pair in zip(plan, pairs):
        images = []
        if not isinstance(pair, list) or len(pair) != 2:
            raise room.Blind("missing background pair")
        for value, (row, suffix) in enumerate(zip(pair, ("black", "white"))):
            key = pose["name"] + "_" + suffix
            if (not isinstance(row, dict) or row.get("key") != key or row.get("background") != value
                    or type(row.get("draw")) is not int or row["draw"] <= last
                    or not math.isclose(row.get("yaw", math.inf), pose["yaw"], abs_tol=0.001)
                    or not math.isclose(row.get("distance", math.inf), pose["distance"], abs_tol=0.001)
                    or (pose["wall"] and (type(row.get("splats")) is not int or row["splats"] <= 0))):
                raise room.Blind(f"unverified draw for {key}")
            last = row["draw"]
            image = shots.reference(key)
            if image.shape != (size[1], size[0], 3):
                raise room.Blind(f"wrong image size for {key}")
            images.append(image)
        # Both endpoints of the open view must respond to the background.
        # The wall itself must be visible against both extremes.
        black, white = images
        if not pose["wall"]:
            if black.mean() > 0.1 * 255 or white.mean() < 0.9 * 255:
                raise room.Blind("open background control failed")
        elif black.mean() < 0.05 * 255 or white.mean() > 0.95 * 255:
            raise room.Blind(f"no visible wall at {pose['name']}")
        delta = room.apart(black, white)
        result[pose["name"]] = {"mean": float(delta.mean()), "worst_block": room.worst_block(delta)}
    limit = room.read_known()[1]["wall_close"]
    if sparse:
        return {"status": "UNPAIRED", "limit": limit, "response": result}
    if result["far"]["mean"] > limit:
        raise room.Blind("the wall is not closed at 2 m")
    leaks = [k for k, v in result.items() if k.startswith("near_") and v["mean"] > limit]
    return {"status": "LEAK" if leaks else "WITHIN_LIMIT", "limit": limit, "leaks": leaks, "response": result}


def compare_density(full, sparse):
    if (full.get("status") not in ("WITHIN_LIMIT", "LEAK") or full.get("sparse") is not False
            or sparse["status"] != "UNPAIRED" or not all(full[key] == sparse[key]
                for key in ("binary_sha256", "size", "adapter", "commit", "msaa", "limit"))):
        raise room.Blind("expected a full-density reference from the same binary and configuration")
    increases = {}
    for pose in poses(sparse=True):
        if pose["wall"]:
            k = pose["name"]
            before = full["response"][k]["mean"]
            if not 0 <= before <= 1:
                raise room.Blind("invalid full-density response")
            increases[k] = sparse["response"][k]["mean"] - before
    # Require additional response above the wall_close margin in each view.
    stronger = all(value > sparse["limit"] for value in increases.values())
    return dict(sparse, increase=increases, status="HIGHER_RESPONSE" if stronger else "WEAK_RESPONSE")


def capture(binary, out, size_800p, sparse):
    size, msaa = ([1280, 800], 0) if size_800p else ([960, 540], 2)
    with tempfile.TemporaryDirectory(prefix="gs-wall-") as folder:
        work = Path(folder)
        worlds, _ = room.make_worlds(binary, work, "")
        if sparse:
            worlds[0] = work / "sparse.ply"
            room.content.write_ply(worlds[0], sparse_room())
        plan = {"out": str(out), "worlds": list(map(str, worlds[:2])), "poses": list(poses(sparse)), "check": False, "changes": 0}
        (work / "plan.json").write_text(json.dumps(plan), encoding="utf-8")
        cmd = room.godot(binary, work, "--audio-driver", "Dummy", "--accessibility", "disabled",
                         "--resolution", f"{size[0]}x{size[1]}", "--script", str(Path(__file__).resolve().with_suffix(".gd")),
                         "--", "--plan", str(work / "plan.json"))
        if size_800p:
            project = work / "project" / "project.godot"
            project.write_text(project.read_text(encoding="utf-8").replace("msaa_3d=2", "msaa_3d=0"), encoding="utf-8")
        log = out / "godot.log"
        with log.open("wb") as stream:
            code = subprocess.run(cmd, stdout=stream, stderr=subprocess.STDOUT, timeout=240).returncode
        if code or b"ERROR:" in log.read_bytes():
            raise room.Blind("Godot failed, see godot.log")
    record = json.loads((out / "record.json").read_text(encoding="utf-8"))
    report = measure(room.Shots(out, record), size, msaa, sparse)
    executable = Path(binary)
    if executable.name.endswith(".console.exe"):
        executable = executable.with_name(executable.name.removesuffix(".console.exe") + ".exe")
    report.update(binary_sha256=hashlib.sha256(executable.read_bytes()).hexdigest(),
                  adapter=record["adapter"], commit=record["commit"], size=size, msaa=msaa, sparse=sparse)
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", required=True, type=Path)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--sparse", type=Path, help="remove alternate rows and compare with this full-density run folder")
    parser.add_argument("--size-800p", action="store_true", help="1280x800 without MSAA")
    args = parser.parse_args()
    out = args.out.resolve()
    if out.exists():
        parser.error("--out must be a new directory")
    out.mkdir(parents=True)
    try:
        report = capture(str(args.binary.resolve()), out, args.size_800p, args.sparse is not None)
        if args.sparse:
            full = json.loads((args.sparse / "wall.json").read_bytes())
            if not isinstance(full, dict):
                raise room.Blind("missing full-density reference")
            report = compare_density(full, report)
    except (OSError, ValueError, TypeError, KeyError, struct.error, zlib.error, subprocess.TimeoutExpired, room.Blind) as error:
        report = {"status": "INCOMPLETE", "problem": str(error)}
    (out / "wall.json").write_text(json.dumps(report, indent=2, allow_nan=False), encoding="utf-8")
    print(report["status"], report.get("problem", report.get("leaks", report.get("increase"))))
    return {"WITHIN_LIMIT": 0, "LEAK": 1, "HIGHER_RESPONSE": 0, "WEAK_RESPONSE": 1, "INCOMPLETE": 3}[report["status"]]


if __name__ == "__main__":
    raise SystemExit(main())
