#!/usr/bin/env python3
"""Real-scan PLY(s) -> plain GSQ world -> baked HLOD world (local tool, not a lane).

Usage: python tests/runtime/realscan/realscan_world.py --godot-binary B --job J [--repo ROOT]

Three steps, each through production code, see README.md next to this file:
  1. compose: the skip-decorated doctest tool case "[RealScanTool] Compose ..." levels,
     places and crops each PLY and writes one plain GSQ .gsplatworld;
  2. bake:    realscan_bake.gd calls GaussianSplatHlodAutoTree.build();
  3. load:    the tool case "[RealScanTool] Export baked world node table" loads the baked
     world through ResourceLoader and exports its node table.

Exit 0: all three steps completed and their reports were read back; 1: a step failed
(summary.json names it); 2: usage or job error. Standard library only.
Every output stays in the job's out_dir, which must lie outside the repository and
must not overlap any scan's directory in either direction (after resolving links).
The only directory the tool deletes is the fresh bake work directory it created.
The scans are only read.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import math
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "flythrough"))
import world_cache  # noqa: E402

SCHEMA = "godotgs-realscan-world-job/1"
JOB_KEYS = {"schema", "out_dir", "name", "sources", "bake"}
SOURCE_KEYS = {"ply", "up", "ground", "offset", "yaw_deg", "half_extent", "y_min", "y_max"}
BAKE_DEFAULTS = {"workers": 4, "codec": "gsq", "max_ram_gb": 12, "max_scratch_gb": 16,
                 "max_output_gb": 8, "deadline_s": 7200}
COMPOSE_CASE = "*[RealScanTool] Compose plain GSQ world from real PLY job*"
NODES_CASE = "*[RealScanTool] Export baked world node table*"
DOCTEST_SUMMARY = re.compile(r"test cases:\s*(\d+)\s*\|\s*(\d+) passed\s*\|\s*(\d+) failed")


class JobError(ValueError):
    pass


def _finite(value):
    return type(value) in (int, float) and math.isfinite(value)


def _vec3(value):
    return type(value) is list and len(value) == 3 and all(_finite(v) for v in value)


def _inside(path, root):
    # resolve() follows symlinks and junctions, so an alias cannot hide an overlap.
    try:
        path.resolve().relative_to(root.resolve())
        return True
    except ValueError:
        return False


def _overlap(a, b):
    return _inside(a, b) or _inside(b, a)


def validate_job(job, repo):
    if type(job) is not dict:
        raise JobError("job must be a JSON object")
    if job.keys() - JOB_KEYS or {"schema", "out_dir", "sources"} - job.keys():
        raise JobError(f"job keys must be {sorted(JOB_KEYS)} (name and bake optional)")
    if job["schema"] != SCHEMA:
        raise JobError(f"schema must be {SCHEMA}")
    name = job.get("name", "world")
    if type(name) is not str or not re.fullmatch(r"[A-Za-z0-9_.-]{1,64}", name):
        raise JobError("name must be 1-64 characters of [A-Za-z0-9_.-]")
    if type(job["out_dir"]) is not str or not Path(job["out_dir"]).is_absolute():
        raise JobError("out_dir must be an absolute path")
    out_dir = Path(job["out_dir"])
    if _inside(out_dir, repo):
        raise JobError("out_dir must lie outside the repository (outputs never enter the repo)")
    sources = job["sources"]
    if type(sources) is not list or not sources:
        raise JobError("sources must be a non-empty list")
    for index, source in enumerate(sources):
        if type(source) is not dict or source.keys() - SOURCE_KEYS or "ply" not in source:
            raise JobError(f"source {index}: keys must be {sorted(SOURCE_KEYS)} with ply required")
        ply = source["ply"]
        if type(ply) is not str or not Path(ply).is_absolute() or not Path(ply).is_file():
            raise JobError(f"source {index}: ply must be an absolute path of an existing file")
        # Either direction: out_dir inside a scan's directory, or a scan inside out_dir.
        # The tool writes and deletes under out_dir, and scans are read-only.
        if _overlap(out_dir, Path(ply).parent):
            raise JobError(f"source {index}: out_dir and the scan's directory must not overlap (scans are read-only)")
        for key in ("up", "ground", "offset"):
            if key in source and not _vec3(source[key]):
                raise JobError(f"source {index}: {key} must be [x, y, z]")
        if "up" in source and math.fsum(v * v for v in source["up"]) < 1e-12:
            raise JobError(f"source {index}: up must not be zero")
        for key in ("yaw_deg", "half_extent", "y_min", "y_max"):
            if key in source and not _finite(source[key]):
                raise JobError(f"source {index}: {key} must be a finite number")
        if source.get("half_extent", 12.5) <= 0 or source.get("y_max", 30.0) <= source.get("y_min", -5.0):
            raise JobError(f"source {index}: half_extent must be > 0 and y_max > y_min")
    bake = dict(BAKE_DEFAULTS)
    given = job.get("bake", {})
    if type(given) is not dict or given.keys() - BAKE_DEFAULTS.keys():
        raise JobError(f"bake keys must be a subset of {sorted(BAKE_DEFAULTS)}")
    bake.update(given)
    if bake["codec"] not in ("gsq", "none"):
        raise JobError("bake.codec must be gsq or none")
    for key in BAKE_DEFAULTS.keys() - {"codec"}:
        if type(bake[key]) is not int or not 0 < bake[key] <= 1 << 20:
            raise JobError(f"bake.{key} must be a positive integer")
    return out_dir.resolve(), name, sources, bake


def run_doctest(binary, case, env_extra, log):
    env = dict(os.environ)
    env.update(env_extra)
    command = [binary, "--headless", "--test", "--no-skip", f"--test-case={case}"]
    started = time.monotonic()
    with log.open("w", encoding="utf-8", errors="replace") as stream:
        child = subprocess.run(command, env=env, stdout=stream, stderr=subprocess.STDOUT, check=False)
    wall = time.monotonic() - started
    text = log.read_text(encoding="utf-8", errors="replace")
    match = None
    for match in DOCTEST_SUMMARY.finditer(text):
        pass
    # Exactly one selected case must have run and passed; anything else (no summary,
    # zero cases, a skip) is a failure, never a pass.
    ok = child.returncode == 0 and match is not None and match.groups() == ("1", "1", "0")
    return ok, wall, child.returncode, match.group(0) if match else "no doctest summary"


def read_json(path):
    with path.open("r", encoding="utf-8") as stream:
        return json.load(stream)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--godot-binary", required=True, help="tests=yes Godot binary")
    parser.add_argument("--job", required=True, type=Path)
    parser.add_argument("--repo", type=Path, default=HERE.parents[2])
    args = parser.parse_args(argv)
    binary = shutil.which(args.godot_binary)
    if not binary:
        print(f"realscan_world: binary not found: {args.godot_binary}", file=sys.stderr)
        return 2
    try:
        # The bytes that were validated are the bytes whose digest the summary records.
        job_bytes = args.job.read_bytes()
        out_dir, name, sources, bake = validate_job(json.loads(job_bytes.decode("utf-8")), args.repo.resolve())
    except (OSError, ValueError) as exc:
        print(f"realscan_world: job error: {exc}", file=sys.stderr)
        return 2
    out_dir.mkdir(parents=True, exist_ok=True)
    plain = out_dir / f"{name}.plain.gsplatworld"
    baked = out_dir / f"{name}.gsplatworld"
    summary_path = out_dir / "summary.json"
    summary = {"schema": "godotgs-realscan-world-summary/1", "status": "failed", "failed_step": None,
               "binary": str(Path(binary).resolve()), "job": str(args.job.resolve()),
               "job_sha256": hashlib.sha256(job_bytes).hexdigest(),
               "plain_world": str(plain), "baked_world": str(baked)}

    def finish(step=None):
        if step:
            summary["failed_step"] = step
        else:
            summary["status"] = "complete"
        summary_path.write_text(json.dumps(summary, indent=2), encoding="utf-8")
        print(json.dumps({k: v for k, v in summary.items() if k not in ("binary", "job")}, indent=2))
        print(f"realscan_world: {summary['status']}" + (f" (failed step: {step})" if step else ""))
        return 1 if step else 0

    # 1. Compose.
    compose_job = out_dir / "compose_job.json"
    compose_report = plain.parent / (plain.stem + ".tool_report.json")  # C++: out.get_basename()
    for stale in (plain, compose_report, baked):
        stale.unlink(missing_ok=True)
    compose_job.write_text(json.dumps({"out": plain.as_posix(), "sources": sources}, indent=2), encoding="utf-8")
    ok, wall, code, line = run_doctest(binary, COMPOSE_CASE, {"GS_REALSCAN_JOB": str(compose_job)}, out_dir / "compose.log")
    summary["compose"] = {"wall_s": round(wall, 1), "exit_code": code, "doctest": line}
    if not ok or not plain.is_file() or not compose_report.is_file():
        return finish("compose")
    report = read_json(compose_report)
    summary["compose"].update(input_splats=report.get("input_splats"), kept_splats=report.get("splat_count"),
                              sources=report.get("sources"), sh_degree=report.get("sh_degree"),
                              plain_bytes=plain.stat().st_size)

    # 2. Bake. The fingerprint names the auto-tree builder sources of this checkout,
    # as build_auto_tree.py does; it is provenance, not a cache key.
    try:
        fingerprint = world_cache.source_fingerprint(args.repo, world_cache.TREE_SOURCES)
    except (world_cache.CacheError, OSError) as exc:
        summary["bake"] = {"reason": f"tree source fingerprint unavailable: {exc}"}
        return finish("bake")
    # A fresh directory this run created is the only thing the tool ever deletes.
    work = Path(tempfile.mkdtemp(prefix="realscan_bake_", dir=out_dir))
    project = work / "project"
    scratch = work / "scratch"
    project.mkdir()
    scratch.mkdir()
    (project / "project.godot").write_text('[application]\nconfig/name="realscan-bake"\n', encoding="utf-8")
    bake_report = out_dir / "bake_report.json"
    bake_report.unlink(missing_ok=True)
    command = [binary, "--headless", "--path", str(project), "--script", str(HERE / "realscan_bake.gd"), "--",
               "--input", plain.as_posix(), "--output", baked.as_posix(), "--scratch", scratch.as_posix(),
               "--fingerprint", fingerprint, "--report", bake_report.as_posix(),
               "--workers", str(bake["workers"]), "--codec", bake["codec"],
               "--max-ram-gb", str(bake["max_ram_gb"]), "--max-scratch-gb", str(bake["max_scratch_gb"]),
               "--max-output-gb", str(bake["max_output_gb"]), "--deadline-s", str(bake["deadline_s"])]
    started = time.monotonic()
    with (out_dir / "bake.log").open("w", encoding="utf-8", errors="replace") as stream:
        try:
            child = subprocess.run(command, stdout=stream, stderr=subprocess.STDOUT, check=False,
                                   timeout=bake["deadline_s"] + 120)
            code = child.returncode
        except subprocess.TimeoutExpired:
            code = None
    summary["bake"] = {"process_wall_s": round(time.monotonic() - started, 1), "exit_code": code,
                       "source_fingerprint": fingerprint}
    if code != 0 or not bake_report.is_file() or not baked.is_file():
        return finish("bake")
    builder = read_json(bake_report)
    if builder.get("error") != 0:
        summary["bake"]["reason"] = builder.get("reason")
        return finish("bake")
    summary["bake"].update(builder_wall_s=builder.get("wall_s"), node_count=builder.get("node_count"),
                           tree_sha=builder.get("tree_sha"), tiles_baked=builder.get("tiles_baked"),
                           baked_bytes=baked.stat().st_size)
    shutil.rmtree(work, ignore_errors=True)

    # 3. Load and export the node table.
    nodes_path = out_dir / f"{name}.nodes.json"
    nodes_path.unlink(missing_ok=True)
    ok, wall, code, line = run_doctest(binary, NODES_CASE, {"GS_REALSCAN_NODES_WORLD": baked.as_posix(),
                                       "GS_REALSCAN_NODES_OUT": nodes_path.as_posix()}, out_dir / "nodes.log")
    summary["load"] = {"wall_s": round(wall, 1), "exit_code": code, "doctest": line}
    if not ok or not nodes_path.is_file():
        return finish("load")
    table = read_json(nodes_path)
    summary["load"].update(node_count=table.get("node_count"), leaf_count=table.get("leaf_count"),
                           max_depth=table.get("max_depth"), node_table=str(nodes_path))
    if table.get("node_count") != builder.get("node_count"):
        summary["load"]["reason"] = "loaded node count differs from the builder's"
        return finish("load")
    return finish()


if __name__ == "__main__":
    sys.exit(main())
