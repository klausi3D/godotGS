#!/usr/bin/env python3
"""GS-ROOM-1: a small room to walk through, and 14 checks of its pictures. See README.md, section GS-ROOM-1.

  play     opens the room for a person
  capture  takes the fixed pictures
  compare  puts two capture folders side by side, with a difference picture and numbers
  check    takes the pictures and their references and judges them
  flight   records all nine sections of the scripted flight or just one of them
  shadow-poses  checks the moving character's shadow in the generated room

The splats are generated unless --scan or GS_ROOM_SCAN names a real scan (a .ply, only ever read). Needs numpy.
They need a display; tests/runtime/README.md says how to run them without one.
Exit code of `check`: 0 no new failure, 1 a failure that is not known or a known one that is gone, 2 wrong use, 3 not run.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path

import numpy as np

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import gs_combined_1_gpu_state as gpu_state  # noqa: E402
import gs_room_1_content as content  # noqa: E402

KNOWN_FAILURES = HERE / "gs_room_1_known_failures.json"
PASS, FAIL, KNOWN, GONE, NOT_RUN = "PASS", "FAIL", "KNOWN FAILURE", "LISTED BUT PASSES", "NOT RUN"
NO_NEW_FAILURE = "NO NEW FAILURE"
GENERATED = "generated room (not a scan)"
BLOCK = 16
SCHEMA = "gs-room-1/record/v1"
PLAY_PICTURES = HERE.parent / "output" / "gs_room_1_play"  # Git ignores it: a picture of a scan must not be committed.


class NotRun(Exception):
    """The room could not be shown. Never a pass. `public` says why without the name of the scan, its path or tool output."""

    def __init__(self, text: str, public: str = ""):
        super().__init__(text)
        self.public = public


class ForeignFolder(Exception):
    """--out names a folder that is not ours to clear."""


# ---- Pictures ----


def read_png(path: Path) -> np.ndarray:
    """An 8-bit RGB or RGBA PNG as (height, width, 3). The runner has numpy and no image library."""
    data = path.read_bytes()
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError(f"{path} is not a PNG file")
    at, packed = 8, b""
    while at < len(data):
        length, kind = struct.unpack(">I4s", data[at:at + 8])
        body = data[at + 8:at + 8 + length]
        if kind == b"IHDR":
            width, height, depth, color, _, _, interlaced = struct.unpack(">IIBBBBB", body)
        elif kind == b"IDAT":
            packed += body
        at += 12 + length
    if depth != 8 or color not in (2, 6) or interlaced:
        raise ValueError(f"{path}: only 8-bit RGB and RGBA pictures are read")
    n = 3 if color == 2 else 4
    raw = np.frombuffer(zlib.decompress(packed), np.uint8).reshape(height, 1 + width * n)
    out = np.zeros((height, width * n), np.uint8)
    above = np.zeros(width * n, np.uint8)
    for y in range(height):
        kind, line = raw[y, 0], raw[y, 1:]
        if kind == 0:
            row = line
        elif kind == 1:
            row = np.cumsum(line.reshape(width, n), axis=0, dtype=np.uint32).astype(np.uint8).reshape(-1)
        elif kind == 2:
            row = line + above
        elif kind in (3, 4):
            row = _unfilter(kind, line.tolist(), above.tolist(), n)
        else:
            raise ValueError(f"{path}: unknown PNG filter {kind}")
        out[y] = above = row
    return out.reshape(height, width, n)[:, :, :3]


def _unfilter(kind: int, line: list, up: list, n: int) -> np.ndarray:
    row = line
    for i in range(len(row)):
        left, above, corner = (row[i - n], up[i], up[i - n]) if i >= n else (0, up[i], 0)
        if kind == 3:
            guess = (left + above) // 2
        else:
            p, q, r = abs(above - corner), abs(left - corner), abs(left + above - 2 * corner)
            guess = left if p <= q and p <= r else above if q <= r else corner
        row[i] = (row[i] + guess) & 255
    return np.array(row, np.uint8)


def write_png(path: Path, image: np.ndarray) -> None:
    height, width, _ = image.shape
    rows = np.zeros((height, 1 + width * 3), np.uint8)
    rows[:, 1:] = image.reshape(height, -1)

    def chunk(kind: bytes, body: bytes) -> bytes:
        return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body))

    path.write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
                     + chunk(b"IDAT", zlib.compress(rows.tobytes(), 6)) + chunk(b"IEND", b""))


def apart(a: np.ndarray, b: np.ndarray) -> np.ndarray:
    """How far apart two pictures are, pixel by pixel: the largest channel difference, 0 to 1."""
    if a.shape != b.shape:
        raise ValueError(f"pictures of different size: {a.shape[1]}x{a.shape[0]} and {b.shape[1]}x{b.shape[0]}")
    return np.abs(a.astype(np.int16) - b.astype(np.int16)).max(axis=2) / 255.0


def worst_block(difference: np.ndarray) -> float:
    """The mean difference of the worst 16 by 16 pixels: a small spot counts, a single pixel does not."""
    height, width = (v // BLOCK * BLOCK for v in difference.shape)
    if not height or not width:
        return float(difference.mean())
    return float(difference[:height, :width].reshape(height // BLOCK, BLOCK, -1, BLOCK).mean(axis=(1, 3)).max())


def grown(mask: np.ndarray, steps: int) -> np.ndarray:
    out = mask.copy()
    for _ in range(steps):
        padded = np.pad(out, 1)
        out = padded[1:-1, 1:-1] | padded[:-2, 1:-1] | padded[2:, 1:-1] | padded[1:-1, :-2] | padded[1:-1, 2:]
    return out


# ---- The checks ----
#
# Each gives (value, text). The value must not be above the limit in gs_room_1_known_failures.json. README.md says how the
# limits were found.
# `Blind` means that the picture cannot show the thing under test, so the check proves nothing.


class Blind(Exception):
    pass


class Shots:
    def __init__(self, folder: Path, record: dict):
        self.folder, self.record = folder, record

    def picture(self, name: str) -> np.ndarray:
        return read_png(self.folder / "pictures" / f"{name}.png")

    def reference(self, name: str) -> np.ndarray:
        return read_png(self.folder / "references" / f"{name}.png")

    def region(self, name: str):
        x0, y0, x1, y1 = self.record["regions"][name]
        if x1 - x0 < BLOCK or y1 - y0 < BLOCK:
            raise Blind(f"the place to look at is only {x1 - x0} by {y1 - y0} pixels")
        return slice(y0, y1), slice(x0, x1)


def _see(difference: np.ndarray, at_least: float, what: str) -> None:
    if float(difference.mean()) < at_least:
        raise Blind(f"{what} is not in the picture (mean difference {difference.mean():.3f}, at least {at_least} expected)")


def exhibit(s: Shots):
    # Every other view looks at the generated shell. Without this check a scan that is never drawn would not be noticed.
    at = s.region("glass_in_front")
    seen = apart(s.reference("glass_in_front_without")[at], s.reference("exhibit_without")[at]) > 0.1
    return 1.0 - float(seen.mean()), "share of the view through the window that looks like the room without the scan or the plant"


def glass_in_front(s: Shots):
    at = s.region("glass_in_front")
    reference = s.reference("glass_in_front")[at]
    _see(apart(reference, s.reference("glass_in_front_without")[at]), 0.05, "the glass over the mesh")
    return worst_block(apart(s.picture("glass_in_front")[at], reference)), "glass over splats against the same glass over a mesh with the same colours"


def particles_in_front(s: Shots):
    reference = s.reference("particles_in_front")
    there = apart(reference, s.reference("particles_in_front_without")) > 0.08
    if there.sum() < 300:
        raise Blind(f"the particles over the mesh cover only {there.sum()} pixels")
    return float(apart(s.picture("particles_in_front"), reference)[there].mean()), f"particles over splats against the same particles over a mesh, {there.sum()} pixels"


def glass_behind(s: Shots):
    at = s.region("glass_behind_curtain")
    _see(apart(s.reference("glass_behind_nothing")[at], s.reference("glass_behind_nothing_without")[at]), 0.05, "the glass without the curtain")
    return worst_block(apart(s.picture("glass_behind_curtain")[at], s.reference("glass_behind_curtain_without")[at])), "a pane behind the closed curtain against no pane"


def lamp_off(s: Shots):
    gone = s.reference("lamps_gone")
    _see(apart(s.picture("room"), gone), 0.02, "the light of the lamps")
    off, almost = (worst_block(apart(image, gone)) for image in (s.picture("lamps_off"), s.reference("lamps_almost_off")))
    return max(off, almost), f"lamps at energy 0 ({off:.3f}) and at 0.01 ({almost:.3f}) against no lamps"


def _patch(image: np.ndarray) -> np.ndarray:
    y, x = image.shape[0] // 2, image.shape[1] // 2
    return image[y - 40:y + 40, x - 40:x + 40].reshape(-1, 3).mean(axis=0) / 255.0


def lamp_like_mesh(s: Shots):
    unlit, lit, mesh_unlit, mesh = (_patch(s.reference(n)) for n in ("wall_unlit", "wall_lit", "wall_mesh_unlit", "wall_mesh_lit"))
    if np.abs(unlit - mesh_unlit).max() > 0.02:
        raise Blind(f"the mesh wall does not have the colour of the splat wall: {mesh_unlit.round(3)} and {unlit.round(3)}")
    if (mesh - mesh_unlit).max() < 0.05:
        raise Blind("the lamp does not light the mesh wall")
    return float(np.abs(lit - mesh).max()), f"a splat wall under a lamp {lit.round(2).tolist()} against a mesh wall {mesh.round(2).tolist()}"


def wall_close(s: Shots):
    close, far = (float(apart(s.reference(f"wall_{d}_black"), s.reference(f"wall_{d}_white")).mean()) for d in ("close", "far"))
    if far > 0.02:
        raise Blind(f"the wall is not closed from 2 m either ({far:.3f})")
    return close, f"share of what is behind the wall that shines through from 0.3 m (from 2 m: {far:.3f})"


def mesh_in_front(s: Shots):
    shares = {}
    for name in ("door", "rug", "rug_orthographic"):
        alone, both = s.reference(f"{name}_alone"), s.reference(f"{name}_with_splats")
        _see(apart(both, alone), 0.05, "the splats around the mesh")
        if name == "door":
            there = np.zeros(alone.shape[:2], bool)
            there[s.region("door")] = True
        else:
            there = ~grown(apart(alone, s.reference(f"{name}_none")) <= 0.1, 2)  # Without its smoothed edge.
        if there.sum() < 500:
            raise Blind(f"the {name} covers only {there.sum()} pixels")
        shares[name] = float((apart(both, alone)[there] > 0.02).mean())
    for name in ("rug", "rug_orthographic"):
        there = apart(s.reference(f"{name}_under_alone"), s.reference(f"{name}_none")) > 0.1
        if there.sum() < 500:
            raise Blind(f"the {name} under the floor covers only {there.sum()} pixels without the splats")
        shares[f"{name}_under_the_splats"] = float((apart(s.reference(f"{name}_under_with_splats"), s.reference(f"{name}_under_none"))[there] > 0.02).mean())
    return max(shares.values()), "share of a mesh just in front of splats that changes when they are drawn, and of splats just in front of a mesh that change when it is drawn: " + ", ".join(
        f"{name.replace('_', ' ')} {share:.3f}" for name, share in shares.items())


def _character(pose: str):
    def check(s: Shots):
        there = apart(s.picture(f"character_{pose}"), s.reference("character_without")) > 0.12
        expected = apart(s.reference(f"character_mesh_{pose}"), s.reference("character_mesh_without")) > 0.12
        whole = (apart(s.reference("character_mesh_front"), s.reference("character_mesh_without")) > 0.12).sum()
        if whole < 2000:
            raise Blind(f"the character covers only {whole} pixels")
        wrong = (there & ~grown(expected, 3)) | (expected & ~grown(there, 3))
        return float(wrong.sum() / whole), f"share of the character that is shown or hidden wrongly, against a board in place of the curtain ({expected.sum()} pixels of him should show)"
    return check


def shadow(with_him, without):
    return without.astype(np.int16).sum(axis=2) - with_him.astype(np.int16).sum(axis=2) > 0.03 * 3 * 255


def character_shadow(s: Shots):
    expected = shadow(s.reference("shadow_mesh"), s.reference("shadow_mesh_without"))
    there = shadow(s.picture("character_shadow"), s.reference("shadow_without"))
    if expected.sum() < 2000:
        raise Blind(f"his shadow on meshes covers only {expected.sum()} pixels")
    return 1.0 - float((there & expected).sum() / (there | expected).sum()), "how much his shadow on splats differs from the one on meshes in the same place (0: the same, 1: elsewhere)"


def stands_still(s: Shots):
    return worst_block(apart(s.picture("room"), s.reference("room_again"))), "the picture when the player comes back to the same place against the first one"


def level_picture(s: Shots):
    return worst_block(apart(s.picture("room"), s.reference("room_after_changes"))), "the picture after the level changes against the first one"


def level_memory(s: Shots):
    memory = s.record["level_changes"]["memory_mib"]
    if len(memory) < 6:
        raise Blind(f"only {2 * (len(memory) - 1)} level changes were made")
    # The first round trip fills Godot's own caches. From then on nothing may stay behind.
    return max(memory[2:]) - memory[1], "MiB more video memory after ten level changes than after two: " + ", ".join(f"{m:.1f}" for m in memory)


CHECKS = {
    "exhibit": ("The scan or the plant is there", exhibit),
    "glass_in_front": ("Glass in front of splats", glass_in_front),
    "particles_in_front": ("Particles in front of splats", particles_in_front),
    "glass_behind": ("Glass behind splats", glass_behind),
    "lamp_off": ("A lamp dimmed to nothing", lamp_off),
    "lamp_like_mesh": ("Lamp light on a wall", lamp_like_mesh),
    "wall_close": ("A wall from 0.3 m", wall_close),
    "mesh_in_front": ("A mesh just in front of splats, and just behind them", mesh_in_front),
    "character_front": ("Character in front of the curtain", _character("front")),
    "character_inside": ("Character half through the curtain", _character("inside")),
    "character_behind": ("Character behind the curtain", _character("behind")),
    "character_shadow": ("Shadow of the character", character_shadow),
    "stands_still": ("Same place, same picture", stands_still),
    "level_picture": ("Same picture after ten level changes", level_picture),
    "level_memory": ("Memory after ten level changes", level_memory),
}


def judge(folder: Path, record: dict, limits: dict) -> list:
    shots, rows = Shots(folder, record), []
    for name, (title, check) in CHECKS.items():
        row = {"check": name, "title": title, "value": None, "limit": limits[name]}
        try:
            row["value"], row["text"] = check(shots)
            row["state"] = PASS if row["value"] <= row["limit"] else FAIL
        except (Blind, KeyError, OSError, ValueError) as error:
            row["state"], row["text"] = NOT_RUN, f"{type(error).__name__}: {error}"
        rows.append(row)
    return rows


# ---- Known failures and the verdict ----


def read_known(path: Path = KNOWN_FAILURES):
    """(check -> its entry in the list of known failures, check -> limit)"""
    document = json.loads(path.read_text(encoding="utf-8"))
    known, limits = {}, document["limits"]
    if limits.keys() != CHECKS.keys():
        raise ValueError(f"{path.name}: every check needs one limit; this differs: {sorted(limits.keys() ^ CHECKS.keys())}")
    for entry in document["known_failures"]:
        if entry["check"] not in CHECKS or entry["check"] in known or not re.fullmatch(r"#[1-9]\d*", entry["issue"]):
            raise ValueError(f"{path.name}: every entry needs a check of this lane, once, and an issue such as #123: {entry}")
        known[entry["check"]] = entry
    return known, limits


def apply_known(rows: list, known: dict) -> None:
    for row in rows:
        entry = known.get(row["check"])
        if entry and row["state"] == FAIL:
            row["state"], row["issue"] = KNOWN, entry["issue"]
        elif entry and row["state"] == PASS:
            row["state"], row["issue"] = GONE, entry["issue"]
            row["text"] = f"this check passes now: remove its entry ({entry['issue']}) from {KNOWN_FAILURES.name}. " + row["text"]


def overall(rows: list, complete: bool) -> str:
    states = {row["state"] for row in rows}
    if states & {FAIL, GONE}:
        return FAIL
    return NOT_RUN if not rows or not complete or NOT_RUN in states else NO_NEW_FAILURE


def exit_code(verdict: str) -> int:
    return {NO_NEW_FAILURE: 0, FAIL: 1}.get(verdict, 3)


def report(out: Path, verdict: str, splats: str, reason: str, record: dict, rows: list, machine: str) -> None:
    (out / "verdict.json").write_text(json.dumps({"schema": "gs-room-1/verdict/v1", "verdict": verdict, "splats": splats, "reason": reason,
                                                  "adapter": record.get("adapter"), "commit": record.get("commit"),
                                                  "binary_sha256": record.get("binary_sha256"), "checks": rows}, indent=1), encoding="utf-8")
    lines = [f"## GS-ROOM-1: {verdict}", "", f"Splats: {splats}. Graphics card: {record.get('adapter', 'none')}. Build: {build(record)}."]
    known = [row for row in rows if row["state"] == KNOWN]
    if known:
        lines[2] += f" {len(known)} known failures are still there; they did not pass."
    lines += [reason] if reason else []
    if rows:
        lines += ["", "| Check | State | Value | Limit | What was compared |", "| --- | --- | --- | --- | --- |"]
        for row in rows:
            value, limit = ("-" if row[k] is None else f"{row[k]:.3f}" for k in ("value", "limit"))
            state = row["state"] if row["state"] == PASS else f"**{row['state']}**" + (f" ({row['issue']})" if "issue" in row else "")
            lines.append(f"| {row['title']} (`{row['check']}`) | {state} | {value} | {limit} | {row['text']} |")
    lines += ["", *numbers(record), "", machine]
    (out / "verdict.md").write_text("\n".join(lines) + "\n", encoding="utf-8")
    print("\n".join(lines))


def build(record: dict) -> str:
    if not record.get("commit") or not record.get("binary_sha256"):
        return "not recorded"
    return f"commit {record['commit'][:10]}, binary {record['binary_sha256'][:10]}"


def numbers(record: dict) -> list:
    """Times. They are reported and not judged: no limit exists until some nights on the real GPU have been seen."""
    lines, slow = [], "llvmpipe" in str(record.get("adapter")).lower()
    note = " **A software renderer: this says nothing about a graphics card.**" if slow else ""
    walk = record.get("walk", {})
    if walk.get("frame_msec"):
        times = np.array(walk["frame_msec"])
        lines.append(f"Walk through the room at {walk['size'][0]}x{walk['size'][1]}, {len(times)} frames (reported, not judged): "
                     f"half of them within {np.median(times):.1f} ms, 99 % within {np.percentile(times, 99):.1f} ms, longest frame {times.max():.1f} ms.{note}")
    longest = record.get("level_changes", {}).get("longest_frame_msec")
    if longest:
        lines.append(f"Longest frame of a level change (reported, not judged): {max(longest):.1f} ms, in the middle {np.median(longest):.1f} ms.{note}")
    return lines or ["No times were measured."]


# ---- Running the room ----


def may_name_the_scan() -> bool:
    """The reports go to a public repository. The owner's switch for pictures of the scan also covers its name and path."""
    return os.environ.get("GS_ROOM_UPLOAD_SCAN_PICTURES") == "true"


def scan_path(args) -> str:
    return args.scan or os.environ.get("GS_ROOM_SCAN", "")


def make_worlds(binary: str, work: Path, scan: str):
    """The room, the yard and the room without its scan or plant, and a name for what is in them. A scan is composed and baked
    by the tool for real scans."""
    room, yard, shell = (work / "generated" / f"{name}.ply" for name in ("room", "yard", "shell"))
    room.parent.mkdir()
    content.write_ply(yard, content.yard())
    if not scan:
        content.write_ply(room, content.room() + content.plant())
        content.write_ply(shell, content.room())
        return [room, yard, shell], GENERATED
    path = Path(scan).resolve()
    if not path.is_file():
        raise NotRun(f"NOT RUN: the scan {path} does not exist on this machine", "NOT RUN: the real scan does not exist on this machine")
    names, count, offset = content.read_header(path)
    with open(path, "rb") as stream:
        if content.NO_SCAN.encode("ascii") in stream.read(offset):
            made = f"was made by {content.__name__}.py and is not a scan"
            raise NotRun(f"NOT RUN: {path} {made}", f"NOT RUN: the file {made}")
    # How the scan stands is in <scan>.room.json, if there is one: up, ground, yaw_deg and half_extent as in realscan/README.md.
    beside = path.with_name(path.name + ".room.json")
    place = {"up": [0, -1, 0], "yaw_deg": 0, "half_extent": content.EXHIBIT_HALF}
    place.update(json.loads(beside.read_text(encoding="utf-8")) if beside.is_file() else {})
    place.setdefault("ground", content.middle_of(path, place["up"]))
    content.write_ply(shell, content.room(), sum(n.startswith("f_rest_") for n in names))
    job = {"schema": "godotgs-realscan-world-job/1", "out_dir": str(work / "scan"), "name": "room", "sources": [
        {"ply": str(shell)}, {"ply": str(path), "offset": list(content.EXHIBIT), "y_min": -0.1, "y_max": 2.4, **place}],
        "bake": {"workers": min(8, os.cpu_count() or 1)}}
    (work / "job.json").write_text(json.dumps(job), encoding="utf-8")
    done = subprocess.run([sys.executable, str(HERE / "realscan" / "realscan_world.py"), "--godot-binary", binary, "--job", str(work / "job.json")],
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace")
    if done.returncode != 0:
        reason = f"NOT RUN: the scan could not be made into a world (exit code {done.returncode})"
        raise NotRun(f"{reason}:\n{done.stdout[-3000:]}", reason)
    kept = json.loads((work / "scan" / "summary.json").read_text(encoding="utf-8"))["compose"]["kept_splats"]
    kept -= len(content.room())
    if kept <= 1000:
        reason = f"NOT RUN: only {kept} of {count} splats of the scan are in the room"
        raise NotRun(f"{reason}; see {beside.name} in README.md", f"{reason}; see <file.ply>.room.json in README.md")
    return [work / "scan" / "room.gsplatworld", yard, shell], f"real scan{' ' + path.name if may_name_the_scan() else ''}, {kept} of {count} splats, in the generated room"


def godot(binary: str, work: Path, *arguments: str) -> list:
    project = work / "project"
    if not project.is_dir():
        shutil.copytree(HERE / "gs_room_1_project", project, ignore=shutil.ignore_patterns(".godot", "*.uid"))
    return [binary, "--path", str(project), *arguments]


def clear(out: Path) -> None:
    """Takes the results of an earlier run out of the folder. A folder with anything else in it is refused, untouched."""
    if out.is_dir() and any(out.iterdir()):
        try:
            ours = json.loads((out / "record.json").read_text(encoding="utf-8"))["schema"] == SCHEMA
        except (OSError, ValueError, KeyError, TypeError):
            ours = False
        if not ours:
            raise ForeignFolder(f"{out} holds files that this tool did not write. Name a new or an empty folder.")
        for stale in [p for kind in ("pictures", "references") for p in (out / kind).glob("*.png")]:
            stale.unlink()
        for stale in ("verdict.json", "verdict.md", "gpu_state.json", "godot.log"):
            (out / stale).unlink(missing_ok=True)
    out.mkdir(parents=True, exist_ok=True)
    (out / "record.json").write_text(json.dumps({"schema": SCHEMA, "complete": False, "problem": "Godot wrote no record."}), encoding="utf-8")


def show(args, check: bool):
    """Runs the harness. Gives (record, what the splats are, problem)."""
    out, splats = args.out.resolve(), "none"
    with tempfile.TemporaryDirectory(prefix="gs-room-1-") as folder:
        work = Path(folder)
        try:
            worlds, splats = make_worlds(args.binary, work, scan_path(args))
        except (NotRun, OSError, ValueError, KeyError) as error:
            if not scan_path(args) or may_name_the_scan():
                return {}, splats, str(error)
            public = getattr(error, "public", "") or f"NOT RUN: the real scan cannot be used ({type(error).__name__})"
            return {}, splats, public + ". Set GS_ROOM_UPLOAD_SCAN_PICTURES to true to see the details; they can name the scan."
        plan = {"out": str(out), "worlds": [str(w) for w in worlds[:2]], "shell": str(worlds[2]), "check": check, "changes": 10 if check else 1,
                "frames": args.frames if check else 0, "walk_size": args.walk_size if check else [0, 0]}
        options = ()
        poses = getattr(args, "command", "") == "shadow-poses"
        if poses:
            plan["shadow_poses"] = True
            options = ("--resolution", f"{args.size[0]}x{args.size[1]}")
        (work / "plan.json").write_text(json.dumps(plan), encoding="utf-8")
        command = godot(args.binary, work, *options, "--audio-driver", "Dummy", "--script", str(HERE / "gs_room_1_harness.gd"), "--", "--plan", str(work / "plan.json"))
        problem = ""
        with open(out / "godot.log", "w", encoding="utf-8") as log, gpu_state.Recorder(out / "gpu_state.json"):
            try:
                code = subprocess.run(command, stdout=log, stderr=subprocess.STDOUT, timeout=args.timeout).returncode
                problem = f"Godot ended with exit code {code}." if code else ""
            except (OSError, subprocess.TimeoutExpired) as error:
                problem = f"Godot did not finish: {error}"
    try:
        record = json.loads((out / "record.json").read_text(encoding="utf-8"))
    except (OSError, ValueError) as error:
        record = {"problem": f"The record cannot be read: {error}"}
    if "adapter" not in record:  # Still the one of clear(): the room never started.
        problem = problem or record["problem"]
        if sys.platform.startswith("linux") and not (os.environ.get("DISPLAY") or os.environ.get("WAYLAND_DISPLAY")):
            problem += " There is no display; README.md, section GS-ROOM-1, says how to run without one."
        return {}, splats, f"{problem} See {out / 'godot.log'}."
    record["splats"] = splats
    binary = Path(args.binary)
    if poses and binary.name.endswith(".console.exe"):
        binary = binary.with_name(binary.name.removesuffix(".console.exe") + ".exe")
    record["binary_sha256"] = hashlib.sha256(binary.read_bytes()).hexdigest()
    (out / "record.json").write_text(json.dumps(record, indent=1), encoding="utf-8")
    return record, splats, " ".join(t for t in (record["problem"], problem) if t)


def command_play(args) -> int:
    with tempfile.TemporaryDirectory(prefix="gs-room-1-") as folder:
        print("GS-ROOM-1: making the splat worlds. A large scan takes a while.", flush=True)
        try:
            worlds, splats = make_worlds(args.binary, Path(folder), scan_path(args))
        except (NotRun, OSError, ValueError, KeyError) as error:
            print(f"GS-ROOM-1: the room cannot be opened. {error}", file=sys.stderr)
            return 3
        shots = (args.out or PLAY_PICTURES).resolve()
        shots.mkdir(parents=True, exist_ok=True)
        print(f"GS-ROOM-1: {splats}. The P key saves a picture to {shots}.", flush=True)
        return subprocess.run(godot(args.binary, Path(folder), "--", "--worlds", ",".join(map(str, worlds[:2])), "--shots", str(shots))).returncode


def command_capture(args) -> int:
    clear(args.out)
    record, splats, problem = show(args, check=False)
    print(f"GS-ROOM-1 capture: {splats}, {record.get('adapter', 'no graphics card')}. {problem or 'Pictures are in ' + str(args.out / 'pictures')}")
    return 0 if record.get("complete") and not problem else 3


def command_check(args) -> int:
    known, limits = read_known()
    clear(args.out)
    if args.require_scan and not scan_path(args):
        record, splats, problem = {}, "none", "NOT RUN: no real scan was named (GS_ROOM_SCAN), and this run needs one."
    else:
        record, splats, problem = show(args, check=True)
    rows = judge(args.out, record, limits) if record else []
    apply_known(rows, known)
    if record and not record["render_thread"]:
        problem += " The room did not run with a separate render thread."
    verdict = overall(rows, bool(record.get("complete")) and not problem)
    try:
        machine = gpu_state.describe(json.loads((args.out / "gpu_state.json").read_text(encoding="utf-8")))
    except (OSError, ValueError, KeyError):
        machine = "The state of the machine was not recorded."
    report(args.out, verdict, splats, problem, record, rows, machine)
    return exit_code(verdict)


SHADOW_POSES = (480, 540, 600, 660)


def shadow_measurements(folder: Path, size: list) -> list:
    """Keep the original shadow check. Also remove the figure's own pixels to measure the receivers alone."""
    def picture(kind, name):
        image = read_png(folder / kind / f"{name}.png")
        if image.shape != (size[1], size[0], 3):
            raise Blind(f"wrong size of {kind}/{name}")
        return image

    def center(mask):
        y, x = np.nonzero(mask)
        return [float(x.mean()), float(y.mean())] if x.size else None

    masks = folder / "masks"
    masks.mkdir(exist_ok=True)
    empty = {k: picture(k, "empty") for k in ("pictures", "references")}
    if np.array_equal(*empty.values()):
        raise Blind("identical mesh and splat receivers")
    rows = []
    previous = None
    for frame in SHADOW_POSES:
        row = {"frame": frame}
        raw, receivers = [], []
        visible = np.ones((size[1], size[0]), dtype=bool)
        for kind, label in (("pictures", "splat"), ("references", "mesh")):
            on = picture(kind, f"pose_{frame}_on")
            off = picture(kind, f"pose_{frame}_off")
            figure = apart(off, empty[kind]) > 0.03
            if not figure.any():
                raise Blind(f"no visible character on {label} at {frame}")
            visible &= ~figure
            raw.append(shadow(on, off))
            mask = raw[-1] & ~figure
            receivers.append(mask)
            row[label] = {"pixels": int(mask.sum()), "center": center(mask), "figure_pixels": int(figure.sum())}
            write_png(masks / f"{label}_{frame}.png", np.repeat(mask[:, :, None], 3, axis=2).astype(np.uint8) * 255)
        for name, (actual, expected) in (("all_distance", raw), ("receiver_distance", receivers)):
            union = int((actual | expected).sum())
            row[name] = 1 - int((actual & expected).sum()) / union if union else None
        ok = row["mesh"]["pixels"] >= 2000 and all(
            row[k] is not None and row[k] <= 0.5 for k in ("all_distance", "receiver_distance"))
        if previous is not None:
            # A moving figure can cover one edge of a stationary shadow. Use exactly
            # the same visible receiver pixels at both times and for both renderings.
            last_masks, last_visible = previous
            common = last_visible & visible
            before = [center(mask & common) for mask in last_masks]
            after = [center(mask & common) for mask in receivers]
            # The camera looks towards +x and -z. The projected shadow travels right,
            # right, then left. Its step must be closer to the mesh step than standing still.
            follows = False
            if None not in before + after:
                actual, expected = np.array(after) - np.array(before)
                direction = -1 if frame == 660 else 1
                follows = bool(min(actual[0] * direction, expected[0] * direction) > 0
                               and np.linalg.norm(actual - expected) < np.linalg.norm(expected))
                row["steps"] = {"splat": actual.tolist(), "mesh": expected.tolist()}
            row["follows"] = follows
            ok = ok and follows
        previous = receivers, visible
        row["state"] = PASS if ok else FAIL
        rows.append(row)
    return rows


def command_shadow_poses(args) -> int:
    if args.size not in ([960, 540], [1280, 800]) or scan_path(args):
        print("Use 960 540 or 1280 800, with GS_ROOM_SCAN unset.", file=sys.stderr)
        return 2
    if args.out.exists() and (not args.out.is_dir() or any(args.out.iterdir())):
        raise ForeignFolder("shadow-poses needs an empty output folder")
    clear(args.out)
    record, _, problem = show(args, check=False)
    rows, state = [], NOT_RUN
    try:
        if problem or record.get("complete") is not True or record.get("render_thread") is not True \
                or not record.get("commit") or not record.get("binary_sha256") or record.get("size") != args.size \
                or record.get("method") != "forward_plus" or record.get("exposure") != 1 or record.get("shadow_atlas", 0) <= 0:
            raise Blind(problem or "incomplete run or wrong renderer, lighting or size")
        if b"ERROR:" in (args.out / "godot.log").read_bytes():
            raise Blind("Godot reported errors, see godot.log")
        wanted = [(kind, f"pose_{frame}_{mode}", 2.35 - 0.6 * np.cos(2 * np.pi * (frame - 480) / 239))
                  for kind in ("pictures", "references") for mode in ("on", "off") for frame in SHADOW_POSES]
        for shot, (kind, name, z) in zip(record["shadow_poses"], wanted, strict=True):
            if shot["folder"] != kind or shot["name"] != name or shot["parts"] != 6 or shot["energy"] != 16 \
                    or not np.isclose(shot["z"], z):
                raise Blind(f"wrong character or lamp at {kind}/{name}")
        rows = shadow_measurements(args.out, args.size)
        if [r["frame"] for r in rows] != list(SHADOW_POSES):
            raise Blind("incomplete pose measurements")
        state = PASS if all(r["state"] == PASS for r in rows) else FAIL
    except (Blind, OSError, TypeError, KeyError, ValueError, struct.error, zlib.error) as error:
        problem = str(error)
    result = {"verdict": state, "reason": problem, "commit": record.get("commit"),
              "binary_sha256": record.get("binary_sha256"), "size": args.size, "poses": rows}
    (args.out / "verdict.json").write_text(json.dumps(result, indent=2), encoding="utf-8")
    print(f"GS-ROOM-1 shadow-poses: {state} {problem}")
    return {PASS: 0, FAIL: 1, NOT_RUN: 3}[state]


def command_compare(args) -> int:
    folders = [d / "pictures" if (d / "pictures").is_dir() else d for d in (args.before, args.after)]
    before, after = ({p.stem: p for p in d.glob("*.png")} for d in folders)
    if not before.keys() & after.keys():
        print("GS-ROOM-1 compare: NOT RUN, the two folders have no picture in common", file=sys.stderr)
        return 3
    args.out.mkdir(parents=True, exist_ok=True)
    lines = ["## GS-ROOM-1: before and after", "", "Each picture shows before, after, and the difference four times as strong.", ""]
    made_of, records = [], []
    for name, folder in (("Before", args.before), ("After", args.after)):
        record = json.loads((folder / "record.json").read_text(encoding="utf-8")) if (folder / "record.json").is_file() else {}
        records.append(record)
        made_of.append((record.get("splats"), record.get("adapter")))
        lines.append(f"{name}: {record.get('splats', 'splats not recorded')}, {record.get('adapter', 'graphics card not recorded')}, build: {build(record)}.")
    if made_of[0] != made_of[1]:
        lines.append("**The two were not made with the same splats and graphics card. A difference may come from that.**")
    if "not recorded" in map(build, records):
        lines.append("**The build is not recorded on both sides. The two may come from the same one.**")
    elif records[0]["binary_sha256"] == records[1]["binary_sha256"]:
        lines.append("**Both sides were made with the same binary. This does not show what a change of the code does.**")
    elif records[0]["commit"] == records[1]["commit"]:
        lines.append("**Both binaries were built from the same commit. They differ only in changes that were not committed, if at all.**")
    lines += ["", "| Picture | Changed pixels | Mean change | Worst spot (16x16) |", "| --- | --- | --- | --- |"]
    for name in sorted(before.keys() | after.keys()):
        if name not in before or name not in after:
            lines.append(f"| {name} | **only {'after' if name in after else 'before'}** | - | - |")
            continue
        a, b = read_png(before[name]), read_png(after[name])
        if a.shape != b.shape:
            lines.append(f"| {name} | **different size** | - | - |")
            continue
        difference = apart(a, b)
        strong = np.minimum(np.abs(a.astype(np.int16) - b.astype(np.int16)) * 4, 255).astype(np.uint8)
        gap = np.full((a.shape[0], 8, 3), 255, np.uint8)
        write_png(args.out / f"{name}.png", np.concatenate([a, gap, b, gap, strong], axis=1))
        lines.append(f"| {name} | {100 * (difference > 1.5 / 255).mean():.2f} % | {difference.mean():.4f} | {worst_block(difference):.4f} |")
    (args.out / "compare.md").write_text("\n".join(lines) + "\n", encoding="utf-8")
    print("\n".join(lines))
    return 0


def flight_object(path: Path) -> None:
    """A small sphere with a view-dependent colour. All copies use exactly the same asset."""
    splats = content.Splats()
    for i in range(1000):
        y = 1 - (i + 0.5) / 500
        a = i * np.pi * (3 - np.sqrt(5))
        r = np.sqrt(1 - y * y)
        p = (r * np.cos(a), y, r * np.sin(a))
        splats.add(tuple(0.18 * v for v in p), (0.014,) * 3, (0.7, 0.4 + 0.2 * y, 0.25))
    content.write_ply(path, splats, rest=9)
    names, count, offset = content.read_header(path)
    data = np.fromfile(path, dtype="<f4", offset=offset).reshape(count, len(names))
    for k, coefficient in enumerate((0.2, 0.05, 0.38, -0.15, 0.3, -0.12, -0.04, -0.1, -0.35)):
        data[:, names.index(f"f_rest_{k}")] = coefficient
    with path.open("r+b") as stream:
        stream.seek(offset)
        data.tofile(stream)


def flight_pictures(record: dict, pictures: Path, summary: dict) -> None:
    """Check both repeatability and visible contribution. An empty view can repeat perfectly."""
    images = {key: read_png(pictures / f"{key}.png") for key in ("start", "return", "exhibit", "shell")}
    w, h = record["size"]
    x, y, right, bottom = record["exhibit_rect"]
    if (not (0 <= x < right <= w and 0 <= y < bottom <= h) or min(right - x, bottom - y) < BLOCK
            or any(image.shape[:2] != (h, w) for image in images.values())):
        raise ValueError("invalid image or exhibit area")
    for key in ("start", "return"):
        if np.ptp(images[key][:, :, :3].reshape(-1, 3), axis=0).max() == 0:
            summary["errors"].append(f"{key} is a uniform image")
    changed = apart(images["exhibit"], images["shell"])[y:bottom, x:right] > 0.1
    _, limits = read_known()
    summary["pictures"] = {}
    for key, value in (("exhibit", 1.0 - float(changed.mean())),
                       ("stands_still", worst_block(apart(images["start"], images["return"])))):
        summary["pictures"][key] = {"value": value, "limit": limits[key]}
        if value > limits[key]:
            summary["errors"].append(f"{key} exceeds its GS-ROOM-1 limit")


def private_record(record: dict) -> dict:
    """Only fixed keys and numeric measurements leave the temporary project.

    Renderer diagnostics and phase-specific text are deliberately excluded.
    Validate the structure again using the reduced record.
    """
    from gs_room_1_flight_report import DROP_COUNTERS, PHASES

    def numbers(source, keys):
        return {key: source[key] for key in keys.split()
                if key in source and type(source[key]) in (int, float, bool, type(None))}

    if (record.get("schema") != "gs-room-1/flight/v1" or record.get("problem") != ""
            or record.get("frame_basis") != "post_draw_to_post_draw" or record.get("complete") is not True
            or not set(record["phases"]).issubset(PHASES) or record.get("section") not in ("", *PHASES)):
        raise ValueError("invalid private capture")
    timing = ("submission gpu_timing_frame_serial gpu_coherent_frame_serial gpu_timing_frames_behind "
              "gpu_frame_ms gpu_frame_valid")
    result = numbers(record, "submission_before complete keep_world_node inspection render_thread fps_cap scene_hz stall_frame "
                             "warmup_ms start_usec end_usec deck_preset")
    result.update(schema=record["schema"], problem="", frame_basis=record["frame_basis"], content="private",
                  section=record["section"], frames=[], phases={})
    drops = " ".join(DROP_COUNTERS)
    result["timing_cooldown"] = [numbers(row, timing) for row in record["timing_cooldown"]]
    result["drop_tail"] = numbers(record["drop_tail"], drops)
    for key in ("binary_sha256", "commit"):
        if re.fullmatch(r"[a-fA-F0-9]{40}|[a-fA-F0-9]{64}", record.get(key, "")):
            result[key] = record[key]
    for key in ("size", "exhibit_rect"):
        if isinstance(record.get(key), list) and all(type(i) is int for i in record[key]):
            result[key] = record[key]
    for name, phase in record["phases"].items():
        result["phases"][name] = numbers(phase, "complete request_local_frame observed_local_frame copies "
                                               "max_admitted max_refused spawn_local_frame")
    for row in record["frames"]:
        if row.get("phase") not in PHASES:
            raise ValueError("unexpected private phase")
        values = numbers(row, "frame local_frame level boundary_usec frame_ms drawn_frames submission gpu_frame "
                              "gpu_ms gpu_valid drawn_splats source_generation pending_level pages_resident pages_in_flight "
                              "dropped_sources memory_mib viewport_gpu_ms viewport_cpu_ms")
        values.update(numbers(row, timing))
        values.update(numbers(row, drops))
        result["frames"].append(dict(values, phase=row["phase"]))
    return result


def check_inspection(pictures: Path, section: str) -> bool:
    from gs_room_1_flight_report import PHASES, HZ

    markers = (0, 330, 615, 900, 1140, 1380, 1530, 1590, 1760, 1950, 2070, 2190, 2310, 2550, 2610, 2870,
               3170, 3400, 3520, 3650, 3790, 4000, 4139, 4140, 4141, 4150, 4290, 4520, 4799, 4800, 4810,
               5100, 5279, 5280, 5281, 5290, 5519)
    begin, end = PHASES[section] if section else (0, 92)
    expected = {f"scene_{frame:04d}.png" for frame in markers if begin * HZ <= frame < end * HZ}
    if not expected or {p.name for p in pictures.glob("scene_*.png")} != expected:
        return False
    return all((pictures / name).read_bytes().startswith(b"\x89PNG\r\n\x1a\n") for name in expected)


def _fly(args, work: Path, out: Path, scan: str, *, deck_probe: bool = False) -> dict:
    from gs_room_1_flight_report import summarize

    worlds, _ = make_worlds(args.binary, work, scan)
    pictures = work / "pictures"
    pictures.mkdir()
    obj = work / "ball.ply"
    flight_object(obj)
    width, height = args.size or ([1280, 800] if args.deck else [1280, 720])
    plan = {"out": str(work), "pictures": str(pictures), "worlds": [str(w) for w in worlds[:2]],
            "shell": str(worlds[2]), "object": str(obj), "private": bool(scan), "deck": args.deck, "reflection_probe": args.reflection_probe,
            "recreate_world": args.recreate_world, "inspect": args.inspect,
            "free": args.free, "section": args.section, "stall_frame": args.stall_frame,
            "warmup_timeout_ms": args.warmup_timeout_ms}
    driver = ()
    if deck_probe:
        plan["deck_probe"] = True
        driver = ("--rendering-driver", "vulkan")
    (work / "plan.json").write_text(json.dumps(plan), encoding="utf-8")
    command = godot(args.binary, work, *driver, "--audio-driver", "Dummy", "--render-thread", "safe",
                    "--log-file", str(work / "engine.log"), "--resolution", f"{width}x{height}",
                    "--script", str(HERE / "gs_room_1_flight.gd"), "--", "--plan", str(work / "plan.json"))
    if args.deck:
        config = work / "project" / "project.godot"
        config.write_text(config.read_text(encoding="utf-8").replace("msaa_3d=2", "msaa_3d=0"), encoding="utf-8")
    done = subprocess.run(command, timeout=args.timeout, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if not scan:
        (out / "godot.log").write_bytes(done.stdout)
    record = json.loads((work / "flight.json").read_text(encoding="utf-8"))
    binary = Path(args.binary)
    if binary.name.endswith(".console.exe"):
        binary = binary.with_name(binary.name.removesuffix(".console.exe") + ".exe")
    record.update(binary_sha256=hashlib.sha256(binary.read_bytes()).hexdigest(),
                  content="private" if scan else "generated", deck_preset=args.deck)
    if scan:
        record = private_record(record)
    summary = summarize(record, section=args.section, stall_frame=args.stall_frame)
    if done.returncode or b"ERROR:" in done.stdout:
        summary["errors"].append("Godot reported errors or exited unsuccessfully")
    if record.get("keep_world_node") is not (not args.recreate_world):
        summary["errors"].append("wrong world switch mode")
    if record.get("fps_cap") != (0 if args.free else 30 if args.deck else 60):
        summary["errors"].append("unexpected frame rate cap")
    if record.get("size") != [width, height]:
        summary["errors"].append("window size differs from the requested resolution")
    if not args.section and record.get("complete"):
        flight_pictures(record, pictures, summary)
    if not scan and (not args.section or args.inspect):
        shutil.copytree(pictures, out / "pictures")
    if args.inspect:
        summary["inspection"] = "Readbacks during capture invalidate timing comparisons."
        if not record.get("inspection") or not check_inspection(pictures, args.section):
            summary["errors"].append("missing inspection pictures")
    (out / "flight.json").write_text(json.dumps(record, allow_nan=False), encoding="utf-8")
    summary["complete"] = summary["complete"] and not summary["errors"]
    return summary


def command_flight(args) -> int:
    out, scan = args.out.resolve(), scan_path(args)
    if out.exists() and (not out.is_dir() or any(out.iterdir())):
        raise ForeignFolder("flight requires a new or empty output directory")
    out.mkdir(parents=True, exist_ok=True)
    if args.inspect and scan:
        summary = {"complete": False, "errors": ["inspection pictures require generated content"]}
    elif args.size and min(args.size) < BLOCK:
        summary = {"complete": False, "errors": ["image too small"]}
    elif args.require_scan and not scan:
        summary = {"complete": False, "errors": ["a real scan is required"]}
    else:
        try:
            with tempfile.TemporaryDirectory(prefix="gs-room-1-flight-") as folder:
                summary = _fly(args, Path(folder), out, scan)
        except (NotRun, OSError, ValueError, KeyError, TypeError, subprocess.TimeoutExpired) as exc:
            # Even an opt-in to publish pictures from a separate room check never applies here.
            # A timeout's text is the whole local command line.
            private = scan or isinstance(exc, subprocess.TimeoutExpired)
            summary = {"complete": False, "errors": [type(exc).__name__ if private else str(exc)]}
    summary["status"] = ("PARTIAL" if args.section else "RECORDED") if summary["complete"] else (
        "NOT RUN" if not summary.get("overall") else "INCOMPLETE")
    (out / "summary.json").write_text(json.dumps(summary, indent=2, allow_nan=False) + "\n", encoding="utf-8")
    print("GS-ROOM-1 flight", args.section or "full", summary["status"], " | ".join(summary["errors"][:5]))
    return 0 if summary["complete"] and not summary["errors"] else 1


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest="command", required=True)
    for name, run in (("flight", command_flight), ("play", command_play), ("capture", command_capture),
                      ("check", command_check), ("compare", command_compare), ("shadow-poses", command_shadow_poses)):
        sub = commands.add_parser(name)
        sub.set_defaults(run=run)
        if name == "compare":
            for option in ("--before", "--after", "--out"):
                sub.add_argument(option, type=Path, required=True)
            continue
        sub.add_argument("--binary", required=True, help="Godot editor binary of this repository")
        if name == "shadow-poses":
            sub.set_defaults(scan="")
            sub.add_argument("--out", type=Path, required=True, help="new or empty folder")
            sub.add_argument("--size", type=int, nargs=2, default=[960, 540], metavar=("WIDTH", "HEIGHT"))
            sub.add_argument("--timeout", type=float, default=1500)
            continue
        sub.add_argument("--out", type=Path, required=name != "play", help="folder for the pictures" + (f"; default {PLAY_PICTURES}" if name == "play" else "; new, empty, or from an earlier run"))
        sub.add_argument("--scan", default="", help="a real scan (.ply); needs a tests=yes binary. Default: $GS_ROOM_SCAN, else a generated plant")
        sub.add_argument("--timeout", type=float, default=1500, help="seconds for Godot")
        if name == "flight":
            sub.add_argument("--section", default="", choices="still_sh light_shadow glass_reflect color interact effects door outdoor return".split())
            sub.add_argument("--require-scan", action="store_true")
            sub.add_argument("--size", type=int, nargs=2, metavar=("WIDTH", "HEIGHT"))
            sub.add_argument("--deck", action="store_true", help="1280x800, MSAA off, 100 copies and 30 fps cap")
            sub.add_argument("--free", action="store_true", help="uncapped rendering, same scene steps")
            sub.add_argument("--inspect", action="store_true", help="generated scene pictures during motion, no valid performance comparison")
            sub.add_argument("--recreate-world", action="store_true", help="compare replacing the node with changing the world in place")
            sub.add_argument("--reflection-probe", action="store_true", help="diagnose unsupported reflection views (#1555)")
            sub.add_argument("--stall-frame", type=int, default=-1, help="inject 80 ms at the zero-based flight frame")
            sub.add_argument("--warmup-timeout-ms", type=int, default=60000)
        if name == "check":
            sub.add_argument("--require-scan", action="store_true", help="NOT RUN without a real scan (the nightly run)")
            sub.add_argument("--frames", type=int, default=600)
            sub.add_argument("--walk-size", type=int, nargs=2, default=[1920, 1080], metavar=("WIDTH", "HEIGHT"))
    args = parser.parse_args(argv)
    if args.command != "compare":
        found = shutil.which(args.binary)
        if not found:
            print(f"GS-ROOM-1: no such binary: {args.binary}", file=sys.stderr)
            return 2
        args.binary = str(Path(found).resolve())
    try:
        return args.run(args)
    except ForeignFolder as error:
        print(f"GS-ROOM-1: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
