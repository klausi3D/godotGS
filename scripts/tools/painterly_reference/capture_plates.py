#!/usr/bin/env python3
"""Capture unstylised GodotGS plates for the painterly reference set (CLN-PT05-0; local tool, not a lane).

  python scripts/tools/painterly_reference/capture_plates.py --godot-binary B --build-flavor TEXT \\
      --set-plan scripts/tools/painterly_reference/set_v1.json [--scan-dir D] [--out DIR] \\
      [--scenes P3,P4] [--game-cache-root C] [--realscan-job J ...] [--dry-run]

Every shot of the set plan runs one existing tool and nothing else:
  combined_1  -> the GS-COMBINED-1 harness through tests/runtime/gs_combined_1_plate_variant.gd (L1)
  pop_capture -> tests/runtime/hlod_pop/run_pop_capture.py (a baked world; optional lights, L2). The world
                 is either scan.world under --scan-dir or, for real scans, `realscan: NAME`: the world an
                 earlier run of tests/runtime/realscan/realscan_world.py baked for the job named NAME (L5)
  game_1      -> tests/runtime/gs_game_1_lane.py --png-dir (subject arm readback images, L3)
  blocked     -> nothing; the manifest records the plan's reason (L4, missing tool inputs)

<out>/manifest.json records the binary (path, size, SHA256, mtime, --version, declared flavour), the
set plan's SHA256, seeds, render settings, every input's SHA256, every image's SHA256, camera matrix and
`settled` flag, the GPU adapter and driver, and the date. Each shot ends `ok`, `blocked` (with a
reason) or `failed` (with a reason). An `ok` shot has at least one image; anything else is `failed`.
`settled` is true or false as the tool observed it, or null with `settle_source` saying why it was not
observed. Only `settled: true` frames are signable.

Outputs never go to drive C: or into the repository, and the output directory must be new or empty.
Real scans are read through --scan-dir or a --realscan-job only; their paths and hashes appear in the local
manifest only, never in the set plan.

Real-scan worlds (L5). Each --realscan-job names a realscan_world.py job JSON; the shots that say
`realscan: NAME` use the job whose `name` is NAME. This tool never bakes: it only accepts a world that the
job's run left complete in the job's out_dir, and it checks that before the shot's tool starts:
  * summary.json says `complete`, and names this job (by SHA256 of the job file when the summary records
    one, else by path plus the composed sources) and the world <out_dir>/<name>.gsplatworld;
  * the world's SHA256 equals the producer sidecar's output_file_sha256, the sidecar's tree key recomputes
    to its tree_sha, and that tree_sha equals the one the bake reported.
Any miss fails the shot with a reason that names the check and the command that bakes the world. A
realscan shot with no --realscan-job of its name is `blocked` (not run), never ok. The manifest records the
job's SHA256, the world's SHA256 and tree_sha, and every scan's path and SHA256 (local manifest only).

Each tool runs in its own process group (Windows) or session (POSIX). On a timeout the whole tree it
started is killed by PID or process group, never by image name, and waited for; if the tree cannot be
confirmed dead, the shot fails and every later non-blocked shot is not run (manifest `aborted`). A group
member in state Z (/proc/<pid>/stat) has exited and only waits to be reaped by a parent that is not this
tool, so it counts as dead.

--out is checked after resolving symlinks and junctions, as is the repository root.

Exit 0: no shot failed (blocked shots are listed in the summary); 1: a shot failed or the run aborted;
2: the plan or the arguments were refused before anything ran.
"""
from __future__ import annotations

import argparse
import datetime as dt
import hashlib
import importlib.util
import json
import math
import os
from pathlib import Path, PureWindowsPath
import re
import shutil
import signal
import subprocess
import sys
import time
from typing import Callable, Dict, List, Optional, Sequence

ROOT = Path(__file__).resolve().parents[3]
RUNTIME = ROOT / "tests" / "runtime"
PLATE_VARIANT = RUNTIME / "gs_combined_1_plate_variant.gd"
COMBINED_1_PROJECT = RUNTIME / "gs_combined_1_project"
POP_CAPTURE = RUNTIME / "hlod_pop" / "run_pop_capture.py"
GAME_1_LANE = RUNTIME / "gs_game_1_lane.py"
REALSCAN_WORLD = RUNTIME / "realscan" / "realscan_world.py"
WORLD_MANIFEST_VERIFIER = RUNTIME / "flythrough" / "verify_world_manifest.py"
REALSCAN_JOB_SCHEMA = "godotgs-realscan-world-job/1"
REALSCAN_SUMMARY_SCHEMA = "godotgs-realscan-world-summary/1"
AUTO_TREE_SIDECAR_SCHEMA = "godotgs-auto-tree-manifest/1"
REALSCAN_NAME = re.compile(r"[A-Za-z0-9_.-]{1,64}")  # realscan_world.py's job name rule

PLAN_SCHEMA = "gs-painterly-reference/set-plan/v1"
MANIFEST_SCHEMA = "gs-painterly-reference/plates-manifest/v1"
SCENE_IDS = tuple(f"P{i}" for i in range(1, 9))
FASSUNGEN = ("repo", "local")
# gs_combined_1_harness.gd SCREENSHOT_FRAMES: the only frames the harness saves.
COMBINED_1_FRAMES = (0, 100, 199, 240, 300, 399, 450, 599)
COMBINED_1_RECORD_SCHEMA = "gs-combined-1/record/v1"
SHOT_KEYS = {
    "combined_1": ({"id", "fassung", "tool", "route", "frames"}, {"sun", "note", "timeout_s"}),
    # Exactly one of scan (a world under --scan-dir) and realscan (a realscan_world.py job name).
    "pop_capture": ({"id", "fassung", "tool", "dolly"},
                    {"scan", "realscan", "resolution", "camera", "static", "lights", "settings", "node",
                     "settle_deadline_s", "note", "timeout_s"}),
    "game_1": ({"id", "fassung", "tool"}, {"note", "timeout_s"}),
    "blocked": ({"id", "fassung", "tool", "reason"}, {"needs", "scan", "note"}),
}
DEFAULT_TIMEOUT_S = {"combined_1": 1800.0, "pop_capture": 5400.0, "game_1": 14400.0}
CONTENTION = "contended (process check not available)"
EXIT_OK, EXIT_FAILED, EXIT_REFUSED = 0, 1, 2

Runner = Callable[..., subprocess.CompletedProcess]
# spawn(cmd, log, timeout, env) -> exit code; raises ToolTimeout after killing the process tree.
Spawner = Callable[[List[str], Path, float, Optional[dict]], int]


class PlanError(ValueError):
    """The plan or the arguments are refused; nothing runs."""


class ToolTimeout(Exception):
    """A tool outlived its timeout. `tree_dead` says whether its whole process tree was confirmed gone."""

    def __init__(self, timeout: float, tree_dead: bool, detail: str):
        super().__init__(f"timed out after {timeout} s; process tree "
                         + ("killed" if tree_dead else "NOT confirmed dead") + f" ({detail})")
        self.timeout = timeout
        self.tree_dead = tree_dead


def _kill_tree(proc: subprocess.Popen) -> tuple:
    """Kill the tree rooted at the process this tool started, by its PID or process group only."""
    if os.name == "nt":
        try:
            # /T follows the parent links from this one PID; never an image-name kill.
            kill = subprocess.run(["taskkill", "/T", "/F", "/PID", str(proc.pid)], capture_output=True,
                                  text=True, timeout=60)
            detail = f"taskkill exit {kill.returncode}"
            killed = kill.returncode == 0
        except (OSError, subprocess.SubprocessError) as exc:
            killed, detail = False, f"taskkill failed: {exc}"
    else:
        try:
            os.killpg(proc.pid, signal.SIGKILL)
            killed, detail = True, "SIGKILL to the process group"
        except ProcessLookupError:
            killed, detail = True, "process group already gone"
        except OSError as exc:
            killed, detail = False, f"killpg failed: {exc}"
    try:
        proc.wait(timeout=30)
    except subprocess.TimeoutExpired:
        return False, detail + "; the started process did not exit"
    if os.name != "nt" and killed:
        # The group is gone once no member can be signalled, or every member left is a zombie (bounded wait).
        deadline = time.monotonic() + 10
        while True:
            try:
                os.killpg(proc.pid, 0)
            except ProcessLookupError:
                break
            except OSError:
                break
            if _live_group_members(proc.pid) == 0:
                detail += "; only zombie members left (exited, not reaped by their parent)"
                break
            if time.monotonic() > deadline:
                return False, detail + "; group members still present after 10 s"
            time.sleep(0.1)
    return killed, detail


def _live_group_members(pgid: int, proc_root: Path = Path("/proc")) -> Optional[int]:
    """Members of process group `pgid` that are not zombies, from /proc/<pid>/stat; None without /proc.

    A zombie (state Z) or a dead task (X) has exited: it holds no GPU, file or memory, only a process-table
    entry until its parent reaps it. After killpg, the tool's own child is reaped by proc.wait(); a
    grandchild is re-parented to PID 1 or a subreaper, which may never reap it (a container whose PID 1
    does not reap), and kill(-pgid, 0) keeps succeeding on it (#1605).
    """
    if not proc_root.is_dir():
        return None
    live = 0
    for entry in proc_root.iterdir():
        if not entry.name.isdigit():
            continue
        try:
            stat = (entry / "stat").read_text(encoding="ascii", errors="replace")
        except OSError:
            continue  # exited while we looked
        # "pid (comm) state ppid pgrp ...": comm may hold spaces and parentheses, so split at the last ')'.
        fields = stat[stat.rfind(")") + 1:].split()
        if len(fields) < 3 or not fields[2].lstrip("-").isdigit():
            return None  # not the layout we know: do not guess, keep waiting on kill(-pgid, 0)
        if int(fields[2]) == pgid and fields[0] not in ("Z", "X"):
            live += 1
    return live


def run_tree(cmd: List[str], log: Path, timeout: float, env: Optional[dict] = None) -> int:
    """Run a tool in its own process group/session; on timeout kill that whole tree before returning."""
    group = {"creationflags": subprocess.CREATE_NEW_PROCESS_GROUP} if os.name == "nt" else {"start_new_session": True}
    log.parent.mkdir(parents=True, exist_ok=True)
    with log.open("w", encoding="utf-8", errors="replace") as handle:
        proc = subprocess.Popen(cmd, stdout=handle, stderr=subprocess.STDOUT, env=env, cwd=str(ROOT), **group)
        try:
            return proc.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            dead, detail = _kill_tree(proc)
            raise ToolTimeout(timeout, dead, detail) from None


# --------------------------------------------------------------------------
# Set plan
# --------------------------------------------------------------------------


def _is_vec3(value) -> bool:
    return (isinstance(value, list) and len(value) == 3
            and all(isinstance(x, (int, float)) and not isinstance(x, bool) and math.isfinite(x) for x in value))


def _relative_scan_name(value, where: str) -> str:
    if not isinstance(value, str) or not value:
        raise PlanError(f"{where}: a scan path must be a non-empty string")
    pure = Path(value)
    if pure.is_absolute() or PureWindowsPath(value).is_absolute() or PureWindowsPath(value).drive \
            or ".." in pure.parts or ".." in PureWindowsPath(value).parts:
        raise PlanError(f"{where}: scan paths are relative to --scan-dir and never leave it: {value!r}")
    return value


def _validate_scan(scan, where: str, require_world: bool) -> None:
    if not isinstance(scan, dict) or not scan or set(scan) - {"ply", "world"}:
        raise PlanError(f"{where}: scan needs 'world' and/or 'ply' and nothing else")
    if "ply" in scan:
        if not isinstance(scan["ply"], list) or not scan["ply"]:
            raise PlanError(f"{where}: scan.ply must be a non-empty list")
        for name in scan["ply"]:
            _relative_scan_name(name, where)
    if "world" in scan:
        _relative_scan_name(scan["world"], where)
    elif require_world:
        raise PlanError(f"{where}: scan needs scan.world (a baked .gsplatworld); a real-scan PLY reaches the "
                        "pop capture through realscan (a realscan_world.py job), not through scan.ply")


def validate_shot(shot, scene_id: str) -> None:
    where = f"{scene_id}/{shot.get('id', '?') if isinstance(shot, dict) else '?'}"
    if not isinstance(shot, dict):
        raise PlanError(f"{where}: a shot must be an object")
    tool = shot.get("tool")
    if tool not in SHOT_KEYS:
        raise PlanError(f"{where}: unknown tool {tool!r}; known: {sorted(SHOT_KEYS)}")
    required, optional = SHOT_KEYS[tool]
    missing = required - set(shot)
    unknown = set(shot) - required - optional
    if missing:
        raise PlanError(f"{where}: missing keys {sorted(missing)}")
    if unknown:
        raise PlanError(f"{where}: unknown keys {sorted(unknown)}")
    if not isinstance(shot["id"], str) or not shot["id"].startswith(scene_id + "-"):
        raise PlanError(f"{where}: a shot id starts with its scene id and '-'")
    if shot["fassung"] not in FASSUNGEN:
        raise PlanError(f"{where}: fassung must be one of {FASSUNGEN}")
    if "timeout_s" in shot and not (isinstance(shot["timeout_s"], (int, float)) and shot["timeout_s"] > 0):
        raise PlanError(f"{where}: timeout_s must be a positive number")
    if tool == "blocked":
        if not isinstance(shot["reason"], str) or not shot["reason"].strip():
            raise PlanError(f"{where}: a blocked shot needs a non-empty reason")
        if "scan" in shot:
            _validate_scan(shot["scan"], where, require_world=False)
    elif tool == "combined_1":
        if shot["fassung"] != "repo":
            raise PlanError(f"{where}: combined_1 renders repo content only")
        if shot["route"] not in ("A", "B"):
            raise PlanError(f"{where}: route must be A or B")
        frames = shot["frames"]
        if not isinstance(frames, list) or not frames or len(set(frames)) != len(frames) \
                or any(f not in COMBINED_1_FRAMES or isinstance(f, bool) for f in frames):
            raise PlanError(f"{where}: frames must be distinct harness screenshot frames {COMBINED_1_FRAMES}")
        if "sun" in shot:
            sun = shot["sun"]
            if not _is_vec3(sun):
                raise PlanError(f"{where}: sun must be [x, y, z]")
            length = math.sqrt(sum(x * x for x in sun))
            if length < 1e-6 or sun[1] / length > -0.05:
                raise PlanError(f"{where}: sun must travel downwards (normalised y <= -0.05)")
    elif tool == "pop_capture":
        if shot["fassung"] != "local":
            raise PlanError(f"{where}: pop_capture reads a local world (fassung local)")
        if ("scan" in shot) == ("realscan" in shot):
            raise PlanError(f"{where}: a pop_capture shot needs exactly one of scan (a world under --scan-dir) "
                            "and realscan (the name of a realscan_world.py job)")
        if "scan" in shot:
            _validate_scan(shot["scan"], where, require_world=True)
        elif not isinstance(shot["realscan"], str) or not REALSCAN_NAME.fullmatch(shot["realscan"]):
            raise PlanError(f"{where}: realscan is a realscan_world.py job name (1-64 of [A-Za-z0-9_.-]), "
                            "never a path")
        dolly = shot["dolly"]
        if not isinstance(dolly, dict) or not all(_is_vec3(dolly.get(k)) for k in ("from", "to", "look_at")):
            raise PlanError(f"{where}: dolly needs from, to and look_at as [x, y, z]")
        if not isinstance(dolly.get("steps"), int) or dolly["steps"] < 1:
            raise PlanError(f"{where}: dolly.steps must be an integer >= 1")
        if "lights" in shot and not isinstance(shot["lights"], list):
            raise PlanError(f"{where}: lights must be a list (hlod_pop_capture.gd validates each entry)")
        if "static" in shot and not isinstance(shot["static"], dict):
            raise PlanError(f"{where}: static must be an object")


def validate_plan(plan) -> None:
    if not isinstance(plan, dict):
        raise PlanError("the set plan must be a JSON object")
    if plan.get("schema") != PLAN_SCHEMA:
        raise PlanError(f"set plan schema must be {PLAN_SCHEMA!r}")
    if not isinstance(plan.get("set_version"), int) or isinstance(plan.get("set_version"), bool) \
            or plan["set_version"] < 1:
        raise PlanError("set_version must be an integer >= 1")
    unknown = set(plan) - {"schema", "set_version", "source", "fixed", "scenes"}
    if unknown:
        raise PlanError(f"unknown set plan keys {sorted(unknown)}")
    scenes = plan.get("scenes")
    if not isinstance(scenes, list) or not scenes:
        raise PlanError("scenes must be a non-empty list")
    seen_scenes, seen_shots = set(), set()
    for scene in scenes:
        if not isinstance(scene, dict) or set(scene) != {"id", "purpose", "shots"}:
            raise PlanError("a scene has exactly the keys id, purpose and shots")
        if scene["id"] not in SCENE_IDS or scene["id"] in seen_scenes:
            raise PlanError(f"scene id {scene['id']!r} is unknown or repeated")
        seen_scenes.add(scene["id"])
        if not isinstance(scene["shots"], list) or not scene["shots"]:
            raise PlanError(f"{scene['id']}: shots must be a non-empty list")
        for shot in scene["shots"]:
            validate_shot(shot, scene["id"])
            if shot["id"] in seen_shots:
                raise PlanError(f"shot id {shot['id']!r} is repeated")
            seen_shots.add(shot["id"])


def load_plan(path: Path) -> dict:
    try:
        plan = json.loads(Path(path).read_text(encoding="utf-8"))
    except (OSError, ValueError) as exc:
        raise PlanError(f"cannot read the set plan {path}: {exc}") from exc
    validate_plan(plan)
    return plan


# --------------------------------------------------------------------------
# Arguments and environment
# --------------------------------------------------------------------------


def _on_drive_c(path: Path) -> bool:
    return PureWindowsPath(str(path)).drive.upper() == "C:"


def check_out_dir(out: Path, repo: Path = ROOT) -> Path:
    out = Path(os.path.abspath(out))
    # The spelling of a path says nothing about where it lands: a symlink or a junction in it (or in the
    # repository root) can point into the checkout or onto C:. Check the resolved target too (#1605).
    target = out.resolve(strict=False)
    if _on_drive_c(out) or _on_drive_c(target):
        raise PlanError(f"--out {out} is on drive C: (resolves to {target}); plates go to Z:/painterly-reference/")
    repo_target = Path(repo).resolve(strict=False)
    for path, root in ((out, Path(os.path.abspath(repo))), (target, repo_target)):
        try:
            path.relative_to(root)
        except ValueError:
            continue
        raise PlanError(f"--out {out} is inside the repository (resolves to {target}); plates never enter the repo")
    if out.exists() and (not out.is_dir() or any(out.iterdir())):
        raise PlanError(f"--out {out} exists and is not an empty directory; every capture gets a fresh one")
    return out


def check_binary(binary: Path, flavor: str) -> Path:
    if not binary.is_file():
        raise PlanError(f"--godot-binary {binary} is not a file")
    if ".dev." in binary.name or "dev_build=yes" in flavor.replace(" ", ""):
        raise PlanError("plates need an optimized build; a dev (-O0) binary is refused")
    if not flavor.strip():
        raise PlanError("--build-flavor must name the build (e.g. 'target=editor optimize=speed_trace dev_build=no tests=yes')")
    return binary


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for block in iter(lambda: handle.read(1 << 20), b""):
            digest.update(block)
    return digest.hexdigest()


def _utc(timestamp: float) -> str:
    return dt.datetime.fromtimestamp(timestamp, dt.timezone.utc).isoformat()


def describe_binary(binary: Path, flavor: str, runner: Runner) -> dict:
    stat = binary.stat()
    info = {"path": str(binary), "size_bytes": stat.st_size, "sha256": sha256_file(binary),
            "mtime_utc": _utc(stat.st_mtime), "build_flavor_declared": flavor,
            "name_tokens": binary.name.split(".")}
    try:
        proc = runner([str(binary), "--version"], capture_output=True, text=True, timeout=120)
        version = (proc.stdout or "").strip().splitlines()
        info["version"] = version[-1] if version else None
        match = re.search(r"\.([0-9a-f]{7,40})$", info["version"] or "")
        info["commit"] = match.group(1) if match else None
        if not match:
            info["commit_unavailable_reason"] = "--version carries no commit hash"
    except (OSError, subprocess.SubprocessError) as exc:
        info.update(version=None, commit=None, commit_unavailable_reason=f"--version failed: {exc}")
    return info


def describe_gpu(runner: Runner) -> dict:
    gpu = {"contention": CONTENTION}
    try:
        proc = runner(["nvidia-smi", "--query-gpu=name,driver_version", "--format=csv,noheader"],
                      capture_output=True, text=True, timeout=30)
        rows = [r.strip() for r in (proc.stdout or "").splitlines() if r.strip()]
        if proc.returncode == 0 and rows:
            gpu["devices"] = [dict(zip(("name", "driver_version"), (p.strip() for p in r.split(",", 1)))) for r in rows]
        else:
            gpu["driver_unavailable_reason"] = f"nvidia-smi exit {proc.returncode}"
    except (OSError, subprocess.SubprocessError) as exc:
        gpu["driver_unavailable_reason"] = f"nvidia-smi unavailable: {exc}"
    return gpu


def describe_repo(runner: Runner) -> dict:
    repo = {"capture_plates_sha256": sha256_file(Path(__file__))}
    try:
        head = runner(["git", "rev-parse", "HEAD"], cwd=str(ROOT), capture_output=True, text=True, timeout=60)
        status = runner(["git", "status", "--porcelain", "--untracked-files=no"], cwd=str(ROOT),
                        capture_output=True, text=True, timeout=60)
        repo["commit"] = head.stdout.strip() if head.returncode == 0 else None
        repo["tracked_changes"] = bool(status.stdout.strip()) if status.returncode == 0 else None
    except (OSError, subprocess.SubprocessError) as exc:
        repo.update(commit=None, tracked_changes=None, git_error=str(exc))
    return repo


# --------------------------------------------------------------------------
# Shots
# --------------------------------------------------------------------------


def looking_at(pos: Sequence[float], target: Sequence[float]) -> List[float]:
    """Godot Transform3D().looking_at(target, UP) at pos, as basis columns x, y, z then origin."""
    z = [p - t for p, t in zip(pos, target)]
    zn = math.sqrt(sum(c * c for c in z))
    z = [c / zn for c in z]
    up = (0.0, 1.0, 0.0)
    x = [up[1] * z[2] - up[2] * z[1], up[2] * z[0] - up[0] * z[2], up[0] * z[1] - up[1] * z[0]]
    xn = math.sqrt(sum(c * c for c in x))
    x = [c / xn for c in x]
    y = [z[1] * x[2] - z[2] * x[1], z[2] * x[0] - z[0] * x[2], z[0] * x[1] - z[1] * x[0]]
    return x + y + z + [float(c) for c in pos]


class Context:
    def __init__(self, args, out: Path, runner: Runner, spawn: Spawner = run_tree):
        self.args = args
        self.out = out
        self.runner = runner
        self.spawn = spawn
        self.abort_reason = ""
        self.adapters: set = set()
        self.game_1_run: Optional[dict] = None
        self.realscan_jobs: Dict[str, dict] = getattr(args, "realscan_jobs", None) or {}
        self.realscan_worlds: Dict[str, object] = {}  # name -> verified record or the RealscanError


def _shot_result(shot: dict, status: str, reason: str = "", **extra) -> dict:
    result = {"id": shot["id"], "fassung": shot["fassung"], "tool": shot["tool"], "status": status,
              "reason": reason, "frames": [], "inputs": []}
    for key in ("note", "needs"):
        if key in shot:
            result[key] = shot[key]
    result.update(extra)
    return result


def _run_logged(ctx: Context, cmd: List[str], log: Path, timeout: float, env: Optional[dict] = None):
    return ctx.spawn(cmd, log, timeout, env)


def _frame_entry(ctx: Context, path: Path, **fields) -> dict:
    entry = {"file": path.relative_to(ctx.out).as_posix(), "sha256": sha256_file(path)}
    entry.update(fields)
    return entry


def _scan_path(ctx: Context, name: str) -> Path:
    base = Path(ctx.args.scan_dir).resolve()
    path = (base / name).resolve()
    if base != path and base not in path.parents:
        raise PlanError(f"scan path {name!r} leaves --scan-dir")
    return path


class RealscanError(Exception):
    """A real-scan world is absent, incomplete or does not match its job or its producer's digests."""


def load_realscan_jobs(paths: Optional[Sequence[Path]]) -> Dict[str, dict]:
    """--realscan-job files keyed by the job's name; a file that is not a realscan_world.py job is refused."""
    jobs: Dict[str, dict] = {}
    for path in paths or []:
        path = Path(os.path.abspath(path))
        try:
            raw = path.read_bytes()
            job = json.loads(raw.decode("utf-8"))
        except (OSError, ValueError) as exc:
            raise PlanError(f"--realscan-job {path}: cannot read the job: {exc}") from exc
        if not isinstance(job, dict) or job.get("schema") != REALSCAN_JOB_SCHEMA:
            raise PlanError(f"--realscan-job {path}: not a realscan_world.py job (schema {REALSCAN_JOB_SCHEMA})")
        name = job.get("name", "world")
        if not isinstance(name, str) or not REALSCAN_NAME.fullmatch(name):
            raise PlanError(f"--realscan-job {path}: name must be 1-64 of [A-Za-z0-9_.-]")
        if not isinstance(job.get("out_dir"), str) or not Path(job["out_dir"]).is_absolute() \
                or not isinstance(job.get("sources"), list):
            raise PlanError(f"--realscan-job {path}: needs an absolute out_dir and a sources list")
        if name in jobs:
            raise PlanError(f"--realscan-job: two jobs are named {name!r} ({jobs[name]['path']}, {path})")
        jobs[name] = {"path": path, "sha256": hashlib.sha256(raw).hexdigest(), "job": job}
    return jobs


def _manifest_verifier():
    spec = importlib.util.spec_from_file_location("gs_verify_world_manifest", WORLD_MANIFEST_VERIFIER)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def _same_file(recorded, path: Path) -> bool:
    return isinstance(recorded, str) and bool(recorded) and Path(recorded).resolve() == path.resolve()


def verify_realscan_world(entry: dict) -> dict:
    """Accept the world a realscan_world.py run baked for this job, or raise RealscanError naming the miss."""
    job_path, job = entry["path"], entry["job"]
    name = job.get("name", "world")
    out_dir = Path(job["out_dir"])
    bake = (f"python {REALSCAN_WORLD.relative_to(ROOT).as_posix()} --godot-binary <tests=yes binary> "
            f"--job {job_path}")

    def miss(what: str):
        raise RealscanError(f"real-scan world {name!r}: {what}; bake it with: {bake}")

    def read(path: Path, what: str) -> dict:
        if not path.is_file():
            miss(f"{what} {path} is absent")
        try:
            value = json.loads(path.read_text(encoding="utf-8"))
        except (OSError, ValueError) as exc:
            miss(f"{what} {path} is unreadable: {exc}")
        if not isinstance(value, dict):
            miss(f"{what} {path} is not a JSON object")
        return value

    world = out_dir / f"{name}.gsplatworld"
    summary = read(out_dir / "summary.json", "the run summary")
    if summary.get("schema") != REALSCAN_SUMMARY_SCHEMA:
        miss(f"summary.json is not a {REALSCAN_SUMMARY_SCHEMA} summary")
    if summary.get("status") != "complete":
        miss(f"the run did not complete (status {summary.get('status')!r}, failed step {summary.get('failed_step')!r})")
    if not _same_file(summary.get("baked_world"), world):
        miss(f"summary.json names the world {summary.get('baked_world')!r}, not {world}")
    if "job_sha256" in summary:
        if summary["job_sha256"] != entry["sha256"]:
            miss(f"the job file changed after the bake (SHA256 {entry['sha256']}, baked from {summary['job_sha256']})")
        binding = "job_sha256 recorded by the bake"
    else:
        if not _same_file(summary.get("job"), job_path):
            miss(f"summary.json was written for the job {summary.get('job')!r}, not {job_path}")
        compose = read(out_dir / "compose_job.json", "the composed job")
        if compose.get("sources") != job["sources"]:
            miss("the job's sources changed after the bake (compose_job.json differs)")
        binding = "job path and composed sources (the summary predates job_sha256)"
    sidecar = read(out_dir / f"{name}.manifest.json", "the baked world's sidecar")
    if sidecar.get("schema") != AUTO_TREE_SIDECAR_SCHEMA:
        miss(f"the sidecar is not a {AUTO_TREE_SIDECAR_SCHEMA} manifest")
    if not world.is_file():
        miss(f"the baked world {world} is absent")
    world_sha = sha256_file(world)
    if world_sha != sidecar.get("output_file_sha256"):
        miss(f"world digest mismatch: the file hashes to {world_sha}, the bake wrote {sidecar.get('output_file_sha256')}")
    try:
        tree_sha = _manifest_verifier().compute_tree_sha(sidecar)
    except (KeyError, TypeError, ValueError) as exc:
        miss(f"the sidecar's tree key cannot be recomputed: {type(exc).__name__}: {exc}")
    reported = (summary.get("bake") or {}).get("tree_sha")
    if not tree_sha == sidecar.get("tree_sha") == reported:
        miss(f"tree_sha mismatch: recomputed {tree_sha}, sidecar {sidecar.get('tree_sha')}, bake {reported}")
    scans = []
    for source in job["sources"]:
        ply = Path(source["ply"]) if isinstance(source, dict) and isinstance(source.get("ply"), str) else None
        if ply is None or not ply.is_file():
            miss(f"scan {ply} of the job is not readable, so its SHA256 cannot be recorded")
        scans.append({"scan": str(ply), "sha256": sha256_file(ply), "size_bytes": ply.stat().st_size})
    return {"name": name, "job": str(job_path), "job_sha256": entry["sha256"], "job_binding": binding,
            "world": str(world), "world_sha256": world_sha, "world_bytes": world.stat().st_size,
            "tree_sha": tree_sha, "source_fingerprint": sidecar.get("source_fingerprint"),
            "node_count": (summary.get("load") or {}).get("node_count"), "scans": scans}


def run_blocked(shot: dict, ctx: Context) -> dict:
    result = _shot_result(shot, "blocked", shot["reason"])
    for name in shot.get("scan", {}).get("ply", []):
        entry = {"scan": name, "used": False}
        if ctx.args.scan_dir:
            entry["present"] = _scan_path(ctx, name).is_file()
        result["inputs"].append(entry)
    return result


def run_combined_1(shot: dict, ctx: Context) -> dict:
    shot_dir = ctx.out / shot["id"]
    raw = shot_dir / "raw"
    raw.mkdir(parents=True, exist_ok=True)
    # The gate profile's engine arguments (runtime_scenarios.json gs-combined-1, gd_mode gpu-vulkan).
    cmd = [str(ctx.args.godot_binary), "--render-thread", "safe", "--rendering-driver", "vulkan", "--fixed-fps", "60",
           "--path", str(COMBINED_1_PROJECT), "--script", str(PLATE_VARIANT), "--",
           "--route", shot["route"], "--out-dir", str(raw)]
    if "sun" in shot:
        cmd += ["--sun", ",".join(repr(float(x)) for x in shot["sun"])]
    env = dict(os.environ, GS_COMBINED_1_BUILD_OPTIMIZED="1")
    result = _shot_result(shot, "failed", command=cmd, log=(shot_dir / "godot.log").relative_to(ctx.out).as_posix(),
                          inputs=[{"repo_fixture": "tests/runtime/gs_combined_1_content.gd", "seed": 1306}])
    rc = _run_logged(ctx, cmd, shot_dir / "godot.log", float(shot.get("timeout_s", DEFAULT_TIMEOUT_S["combined_1"])), env)
    result["exit_code"] = rc
    record_path = raw / "record.json"
    if rc != 0 or not record_path.is_file():
        result["reason"] = f"GS-COMBINED-1 plate run exited {rc}; record.json {'present' if record_path.is_file() else 'absent'}"
        return result
    record = json.loads(record_path.read_text(encoding="utf-8"))
    plate = record.get("plate")
    if record.get("schema") != COMBINED_1_RECORD_SCHEMA or not isinstance(plate, dict) \
            or plate.get("route") != shot["route"]:
        result["reason"] = "record.json is not a plate record of the requested route"
        return result
    warm = record.get("warmup", {})
    settled = warm.get("ready") is True and isinstance(warm.get("msec"), (int, float)) \
        and warm["msec"] <= warm.get("timeout_msec", -1)
    ctx.adapters.add(record.get("gpu_adapter"))
    result["render_settings"] = {"pinned_settings": record.get("pinned_settings"), "taa_enabled": record.get("taa_enabled"),
                                 "view_size": plate.get("view_size"), "sun_direction": plate.get("sun_direction"),
                                 "sun_is_gate_default": plate.get("sun_is_gate_default"),
                                 "build_optimized": record.get("build_optimized")}
    missing = []
    for f in shot["frames"]:
        info = plate.get("frames", {}).get(str(f))
        shot_png = raw / f"frame_{f:03d}.png"
        if not isinstance(info, dict) or not shot_png.is_file():
            missing.append(f)
            continue
        result["frames"].append(_frame_entry(
            ctx, shot_png, frame=f, camera={"transform": info.get("camera_transform"), "fov_deg": info.get("fov_deg"),
                                           "near_m": info.get("near_m"), "far_m": info.get("far_m")},
            sun={"transform": info.get("sun_transform"), "energy": info.get("sun_energy")},
            settled=settled, settle_source="harness warm-up: 30 consecutive ready frames inside its wall-clock bound"))
    if missing:
        result["reason"] = f"requested frames without a saved image or camera: {missing}"
        return result
    result["status"], result["reason"] = "ok", ""
    return result


def run_pop_capture(shot: dict, ctx: Context) -> dict:
    realscan = None
    if "realscan" in shot:
        name = shot["realscan"]
        if name not in ctx.realscan_jobs:
            return _shot_result(shot, "blocked", f"not run: no --realscan-job named {name!r}; real-scan shots use "
                                "only a world baked by tests/runtime/realscan/realscan_world.py for that job")
        if name not in ctx.realscan_worlds:
            try:
                ctx.realscan_worlds[name] = verify_realscan_world(ctx.realscan_jobs[name])
            except RealscanError as exc:
                ctx.realscan_worlds[name] = exc
        realscan = ctx.realscan_worlds[name]
        if isinstance(realscan, RealscanError):
            return _shot_result(shot, "failed", str(realscan))
        world = Path(realscan["world"])
        inputs = [{"realscan": name, "used": True, "world": realscan["world"], "sha256": realscan["world_sha256"],
                   "size_bytes": realscan["world_bytes"], "tree_sha": realscan["tree_sha"]}]
        inputs += [dict(scan, used=False) for scan in realscan["scans"]]  # read by the bake, not by this shot
    else:
        if not ctx.args.scan_dir:
            return _shot_result(shot, "blocked", "no --scan-dir given; local shots read real scans only through it")
        world = _scan_path(ctx, shot["scan"]["world"])
        inputs = []
        for name in [shot["scan"]["world"]] + shot["scan"].get("ply", []):
            path = _scan_path(ctx, name)
            if not path.is_file():
                return _shot_result(shot, "blocked", f"scan input {name!r} is not under --scan-dir")
            inputs.append({"scan": name, "used": True, "sha256": sha256_file(path), "size_bytes": path.stat().st_size})
    shot_dir = ctx.out / shot["id"]
    raw = shot_dir / "raw"
    raw.mkdir(parents=True, exist_ok=True)
    plan = {k: shot[k] for k in ("resolution", "camera", "static", "lights", "settings", "node", "settle_deadline_s")
            if k in shot}
    plan.update(world=str(world), out_dir=str(raw), dolly=shot["dolly"])
    plan_path = shot_dir / "plan.json"
    plan_path.write_text(json.dumps(plan, indent=1), encoding="utf-8")
    timeout = float(shot.get("timeout_s", DEFAULT_TIMEOUT_S["pop_capture"]))
    cmd = [sys.executable, str(POP_CAPTURE), "--godot-binary", str(ctx.args.godot_binary), "--plan", str(plan_path),
           "--timeout", str(timeout)]
    result = _shot_result(shot, "failed", command=cmd, inputs=inputs,
                          log=(shot_dir / "run_pop_capture.log").relative_to(ctx.out).as_posix())
    if realscan is not None:
        result["realscan"] = {k: v for k, v in realscan.items() if k != "scans"}
    rc = _run_logged(ctx, cmd, shot_dir / "run_pop_capture.log", timeout + 60)
    result["exit_code"] = rc
    if rc != 0 or not (raw / "dolly.json").is_file() or not (raw / "meta.json").is_file():
        error = raw / "error.json"
        detail = json.loads(error.read_text(encoding="utf-8")).get("error") if error.is_file() else ""
        result["reason"] = f"run_pop_capture.py exited {rc}" + (f": {detail}" if detail else "")
        return result
    meta = json.loads((raw / "meta.json").read_text(encoding="utf-8"))
    dolly = json.loads((raw / "dolly.json").read_text(encoding="utf-8"))
    ctx.adapters.add(meta.get("adapter"))
    result["render_settings"] = {"settings_readback": meta.get("settings_readback"), "resolution": meta.get("resolution"),
                                 "shot_scale": meta.get("shot_scale"), "lights": meta.get("lights"),
                                 "is_debug_build": meta.get("is_debug_build")}
    cam = meta.get("camera", {})
    camera_extra = {"fov_deg": cam.get("fov_deg", 75.0), "near_m": cam.get("near_m", 0.05), "far_m": cam.get("far_m", 400.0)}
    problems = []
    poses = {}
    for row in dolly.get("rows", []):
        poses[row.get("step")] = (row.get("cam_pos"), row.get("look_at"))
        png = raw / str(row.get("shot", ""))
        if row.get("shot_error") or not png.is_file():
            problems.append(f"dolly step {row.get('step')}: {row.get('shot_error') or 'image absent'}")
            continue
        settle = row.get("settle") or {}
        result["frames"].append(_frame_entry(
            ctx, png, kind="dolly", step=row.get("step"), engine_frame=row.get("frame"),
            camera=dict(camera_extra, transform=looking_at(row["cam_pos"], row["look_at"])),
            settled=settle.get("settled") if "settled" in settle else None,
            settle_source="per-step settle" if "settled" in settle else "settle_each_step is off: not observed"))
    static_path = raw / "static.json"
    if "static" in shot:
        if not static_path.is_file():
            problems.append("static.json absent")
        else:
            static = json.loads(static_path.read_text(encoding="utf-8"))
            pos, look = poses.get(static.get("step"), (None, None))
            settled = (static.get("settle") or {}).get("settled")
            for row in static.get("rows", []):
                png = raw / str(row.get("shot", ""))
                if row.get("shot_error") or not png.is_file() or pos is None:
                    problems.append(f"static frame {row.get('shot')}: {row.get('shot_error') or 'image or pose absent'}")
                    continue
                result["frames"].append(_frame_entry(
                    ctx, png, kind="static", step=static.get("step"), engine_frame=row.get("frame"),
                    camera=dict(camera_extra, transform=looking_at(pos, look)), settled=settled,
                    settle_source="one settle before the static frames"))
    if problems:
        result["reason"] = "; ".join(problems[:5]) + (f" (+{len(problems) - 5} more)" if len(problems) > 5 else "")
        return result
    result["status"], result["reason"] = "ok", ""
    return result


def run_game_1(shot: dict, ctx: Context) -> dict:
    if not ctx.args.game_cache_root:
        return _shot_result(shot, "blocked", "no --game-cache-root: GS-GAME-1 needs its primed synthetic T0 world "
                            "(gs_game_1_lane.py --prime-world-cache) and a tests=yes binary")
    if ctx.game_1_run is None:
        run_dir = ctx.out / "game_1"
        png_dir = run_dir / "png"
        timeout = float(shot.get("timeout_s", DEFAULT_TIMEOUT_S["game_1"]))
        cmd = [sys.executable, str(GAME_1_LANE), "--godot-binary", str(ctx.args.godot_binary),
               "--cache-root", str(ctx.args.game_cache_root), "--out", str(run_dir / "lane"),
               "--job-id", "painterly-plates", "--png-dir", str(png_dir)]
        rc = _run_logged(ctx, cmd, run_dir / "lane.log", timeout)
        raw = run_dir / "lane" / "raw.json"
        lane = json.loads(raw.read_text(encoding="utf-8")) if raw.is_file() else {}
        index_path = png_dir / "png_index.json"
        index = json.loads(index_path.read_text(encoding="utf-8")) if index_path.is_file() else []
        ctx.game_1_run = {"shot": shot["id"], "cmd": cmd, "rc": rc, "lane_reason": lane.get("reason"),
                          "adapter": (lane.get("subject") or {}).get("adapter"), "index": index, "png_dir": png_dir}
    run = ctx.game_1_run
    extra = {"command": run["cmd"], "exit_code": run["rc"], "lane_reason": run["lane_reason"],
             "inputs": [{"repo_fixture": "synthetic T0 (tests/runtime/gs_game_1_lane.py semantic_job)"}]}
    if run["shot"] != shot["id"]:
        extra["reused_run_of"] = run["shot"]
    if run["rc"] == 3:
        return _shot_result(shot, "blocked", f"GS-GAME-1 lane NOT_RUN: {run['lane_reason']}", **extra)
    result = _shot_result(shot, "failed", **extra)
    if run["rc"] not in (0, 1):
        result["reason"] = f"GS-GAME-1 lane exited {run['rc']}: {run['lane_reason']}"
        return result
    ctx.adapters.add(run["adapter"])
    for item in run["index"]:
        png = run["png_dir"] / str(item.get("file", ""))
        if item.get("saved") is not True or not png.is_file():
            continue
        result["frames"].append(_frame_entry(
            ctx, png, frame=item.get("frame"), raw_sha256=item.get("raw_sha256"), control=item.get("control"),
            dynamics=item.get("dynamics"), source_image_format=item.get("source_image_format"),
            camera={"transform": item.get("camera_transform"), "fov_deg": item.get("fov_deg"),
                    "near_m": item.get("near_m"), "far_m": item.get("far_m")},
            settled=None, settle_source="GS-GAME-1 rows settle before their readbacks; per-image settle is not exported"))
    if not result["frames"]:
        result["reason"] = "the GS-GAME-1 subject arm saved no readback image"
        return result
    result["status"], result["reason"] = "ok", ""
    return result


RUNNERS = {"combined_1": run_combined_1, "pop_capture": run_pop_capture, "game_1": run_game_1, "blocked": run_blocked}


def run_shot(shot: dict, ctx: Context) -> dict:
    if ctx.abort_reason and shot["tool"] != "blocked":
        return _shot_result(shot, "failed", "not run: " + ctx.abort_reason)
    try:
        result = RUNNERS[shot["tool"]](shot, ctx)
    except ToolTimeout as exc:
        result = _shot_result(shot, "failed", str(exc), process_tree="killed" if exc.tree_dead else "survival_unconfirmed")
        if not exc.tree_dead:
            # A tool that may still hold the GPU voids every later shot of this run.
            ctx.abort_reason = f"the process tree of {shot['id']} could not be confirmed dead"
    except (OSError, ValueError, KeyError, TypeError) as exc:
        result = _shot_result(shot, "failed", f"{type(exc).__name__}: {exc}")
    # Never an empty or silent ok: an ok shot has images, a blocked or failed one a reason.
    if result["status"] == "ok" and not result["frames"]:
        result.update(status="failed", reason="the tool reported success but produced no image")
    if result["status"] in ("blocked", "failed") and not str(result.get("reason", "")).strip():
        result["reason"] = "no reason recorded"
        result["status"] = "failed"
    return result


def scene_status(shots: List[dict]) -> str:
    states = {s["status"] for s in shots}
    for state in ("failed", "blocked"):
        if state in states:
            return state
    return "ok" if states == {"ok"} else "failed"


# --------------------------------------------------------------------------
# Entry
# --------------------------------------------------------------------------


def build_manifest(plan: dict, plan_path: Path, args, out: Path, runner: Runner, spawn: Spawner = run_tree) -> dict:
    ctx = Context(args, out, runner, spawn)
    wanted = set(args.scenes.split(",")) if args.scenes else None
    scenes = []
    for scene in plan["scenes"]:
        if wanted is not None and scene["id"] not in wanted:
            continue
        shots = [run_shot(shot, ctx) for shot in scene["shots"]]
        scenes.append({"id": scene["id"], "purpose": scene["purpose"], "status": scene_status(shots), "shots": shots})
    counts = {state: sum(1 for sc in scenes for s in sc["shots"] if s["status"] == state)
              for state in ("ok", "blocked", "failed")}
    gpu = describe_gpu(runner)
    gpu["adapters_reported_by_tools"] = sorted(a for a in ctx.adapters if a)
    return {
        "schema": MANIFEST_SCHEMA,
        "created_utc": dt.datetime.now(dt.timezone.utc).isoformat(),
        "set_plan": {"path": str(plan_path), "sha256": sha256_file(plan_path), "set_version": plan["set_version"]},
        "fixed": plan.get("fixed"),
        "binary": describe_binary(Path(args.godot_binary), args.build_flavor, runner),
        "repo": describe_repo(runner),
        "environment": {"gpu": gpu, "platform": sys.platform, "python": sys.version.split()[0],
                        "scan_dir": str(args.scan_dir) if args.scan_dir else None,
                        "realscan_jobs": {name: str(job["path"]) for name, job in ctx.realscan_jobs.items()}},
        "signable_rule": "only frames with settled: true from shots with status ok",
        "summary": counts,
        "aborted": ctx.abort_reason or None,
        "scenes": scenes,
    }


def parse_args(argv: Optional[Sequence[str]] = None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--godot-binary", required=True, type=Path)
    ap.add_argument("--build-flavor", required=True,
                    help="how the binary was built, recorded as declared (e.g. 'target=editor optimize=speed_trace dev_build=no tests=yes')")
    ap.add_argument("--set-plan", required=True, type=Path)
    ap.add_argument("--scan-dir", type=Path, default=os.environ.get("GS_REAL_SCAN_DIR") or None)
    ap.add_argument("--out", type=Path, help="default Z:/painterly-reference/v<set_version>/plates")
    ap.add_argument("--scenes", help="comma-separated scene ids, default all")
    ap.add_argument("--game-cache-root", type=Path, help="GS-GAME-1 world cache root (game_1 shots)")
    ap.add_argument("--realscan-job", type=Path, action="append", default=[],
                    help="a tests/runtime/realscan/realscan_world.py job JSON whose world is already baked; "
                         "shots with realscan: <job name> use it (repeatable)")
    ap.add_argument("--dry-run", action="store_true", help="validate and print the shots; run and write nothing")
    return ap.parse_args(argv)


def main(argv: Optional[Sequence[str]] = None, runner: Runner = subprocess.run, spawn: Spawner = run_tree) -> int:
    args = parse_args(argv)
    try:
        plan = load_plan(args.set_plan)
        args.realscan_jobs = load_realscan_jobs(args.realscan_job)
        if args.scenes:
            unknown = set(args.scenes.split(",")) - {s["id"] for s in plan["scenes"]}
            if unknown:
                raise PlanError(f"--scenes names scenes the plan does not have: {sorted(unknown)}")
        out = check_out_dir(args.out or Path(f"Z:/painterly-reference/v{plan['set_version']}/plates"))
        if args.dry_run:
            for scene in plan["scenes"]:
                for shot in scene["shots"]:
                    detail = f" (blocked: {shot['reason']})" if shot["tool"] == "blocked" else ""
                    if "realscan" in shot:
                        detail = f" (realscan {shot['realscan']!r}: " + (
                            "job given)" if shot["realscan"] in args.realscan_jobs else "no --realscan-job, will be blocked)")
                    print(f"{shot['id']}: {shot['tool']}{detail}")
            print(f"out: {out}")
            return EXIT_OK
        check_binary(args.godot_binary, args.build_flavor)
    except PlanError as exc:
        print(f"capture_plates: refused: {exc}", file=sys.stderr)
        return EXIT_REFUSED
    out.mkdir(parents=True, exist_ok=True)
    manifest = build_manifest(plan, args.set_plan.resolve(), args, out, runner, spawn)
    (out / "manifest.json").write_text(json.dumps(manifest, indent=1, ensure_ascii=False), encoding="utf-8")
    summary = manifest["summary"]
    print(f"capture_plates: ok={summary['ok']} blocked={summary['blocked']} failed={summary['failed']} "
          f"manifest={out / 'manifest.json'}")
    for scene in manifest["scenes"]:
        for shot in scene["shots"]:
            if shot["status"] != "ok":
                print(f"  {shot['id']}: {shot['status']}: {shot['reason']}")
    return EXIT_FAILED if summary["failed"] or manifest["aborted"] else EXIT_OK


if __name__ == "__main__":
    raise SystemExit(main())
