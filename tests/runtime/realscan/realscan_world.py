#!/usr/bin/env python3
"""Real-scan PLY(s) -> plain GSQ world -> baked HLOD world (local tool, not a lane).

Usage: python tests/runtime/realscan/realscan_world.py --godot-binary B --job J [--repo ROOT]

Three steps, each through production code, see README.md next to this file:
  1. compose: the skip-decorated doctest tool case "[RealScanTool] Compose ..." levels,
     places and crops each PLY and writes one plain GSQ .gsplatworld;
  2. bake:    realscan_bake.gd calls GaussianSplatHlodAutoTree.build();
  3. load:    the tool case "[RealScanTool] Export baked world node table" loads the baked
     world through ResourceLoader and exports its node table.
With "tiled": true (large worlds: one scan in memory at a time) step 1 composes each source
into its own tile world, then the tool case "[RealScanTool] Streaming merge ..." merges the
tiles (optionally several copies of each) into the plain world chunk by chunk and verifies
every splat against the GSQ quantization tolerance.

Exit 0: all steps completed and their reports were read back; 1: a step failed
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
JOB_KEYS = {"schema", "out_dir", "name", "sources", "bake", "tiled"}
SOURCE_KEYS = {"ply", "up", "ground", "offset", "yaw_deg", "half_extent", "y_min", "y_max"}
TILED_SOURCE_KEYS = SOURCE_KEYS | {"copies"}
WORLD_SOURCE_KEYS = {"world", "copies"}
COPY_KEYS = {"yaw_deg", "offset"}
BAKE_DEFAULTS = {"workers": 4, "codec": "gsq", "max_ram_gb": 12, "max_scratch_gb": 16,
                 "max_output_gb": 8, "deadline_s": 7200}
COMPOSE_CASE = "*[RealScanTool] Compose plain GSQ world from real PLY job*"
NODES_CASE = "*[RealScanTool] Export baked world node table*"
MERGE_CASE = "*[RealScanTool] Streaming merge of plain GSQ worlds*"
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
        raise JobError(f"job keys must be {sorted(JOB_KEYS)} (name, bake and tiled optional)")
    if job["schema"] != SCHEMA:
        raise JobError(f"schema must be {SCHEMA}")
    tiled = job.get("tiled", False)
    if type(tiled) is not bool:
        raise JobError("tiled must be true or false")
    source_keys = TILED_SOURCE_KEYS if tiled else SOURCE_KEYS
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
        # Tiled mode also takes a ready tile: {"world": <plain GSQ world>, "copies": [...]}, e.g. a
        # tile an earlier run composed (its scan may be gone). It is merged as it is.
        is_world = tiled and type(source) is dict and "world" in source
        keys = WORLD_SOURCE_KEYS if is_world else source_keys
        scan_key = "world" if is_world else "ply"
        if type(source) is not dict or source.keys() - keys or scan_key not in source:
            raise JobError(f"source {index}: keys must be {sorted(keys)} with {scan_key} required"
                           + ("" if tiled else " (copies and world need \"tiled\": true)"))
        scan = source[scan_key]
        if type(scan) is not str or not Path(scan).is_absolute() or not Path(scan).is_file():
            raise JobError(f"source {index}: {scan_key} must be an absolute path of an existing file")
        # Either direction: out_dir inside a scan's directory, or a scan inside out_dir.
        # The tool writes and deletes under out_dir, and scans (and given tiles) are read-only.
        if _overlap(out_dir, Path(scan).parent):
            raise JobError(f"source {index}: out_dir and the {scan_key}'s directory must not overlap (inputs are read-only)")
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
        if "copies" in source:
            copies = source["copies"]
            if type(copies) is not list or not copies:
                raise JobError(f"source {index}: copies must be a non-empty list")
            for c, copy in enumerate(copies):
                if (type(copy) is not dict or copy.keys() - COPY_KEYS or ("yaw_deg" in copy and not _finite(copy["yaw_deg"]))
                        or ("offset" in copy and not _vec3(copy["offset"]))):
                    raise JobError(f"source {index} copy {c}: keys {sorted(COPY_KEYS)}, yaw_deg a finite number, offset [x, y, z]")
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
    return out_dir.resolve(), name, sources, bake, tiled


def compose_tiled(binary, out_dir, name, sources, plain, summary):
    """Tiled step 1: one compose run per source, then the streaming merge. Returns the failed step or None."""
    tiles_dir = out_dir / f"{name}.tiles"
    tiles_dir.mkdir(exist_ok=True)
    merge_report = plain.parent / (plain.stem + ".merge_report.json")  # C++: out.get_basename()
    merge_report.unlink(missing_ok=True)
    tiles, inputs = [], []
    expected = 0
    started = time.monotonic()
    for index, source in enumerate(sources):
        copies = source.get("copies", [{}])
        if "world" in source:  # a ready tile: no compose; its count is the merge's to check
            tiles.append({"tile": index, "world": source["world"], "copies": len(copies)})
            inputs.append({"world": source["world"], "copies": copies})
            expected = None
            continue
        tile = tiles_dir / f"tile_{index:03d}.gsplatworld"
        tile_report = tiles_dir / f"tile_{index:03d}.tool_report.json"
        tile_job = tiles_dir / f"tile_{index:03d}.compose_job.json"
        for stale in (tile, tile_report):
            stale.unlink(missing_ok=True)
        placement = {k: v for k, v in source.items() if k != "copies"}
        tile_job.write_text(json.dumps({"out": tile.as_posix(), "sources": [placement]}, indent=2), encoding="utf-8")
        ok, wall, code, line = run_doctest(binary, COMPOSE_CASE, {"GS_REALSCAN_JOB": str(tile_job)},
                                           tiles_dir / f"tile_{index:03d}.compose.log")
        row = {"tile": index, "wall_s": round(wall, 1), "exit_code": code, "doctest": line}
        tiles.append(row)
        if not ok or not tile.is_file() or not tile_report.is_file():
            summary["compose"] = {"tiles": tiles, "failed_tile": index}
            return "compose"
        report = read_json(tile_report)
        row.update(input_splats=report.get("input_splats"), kept_splats=report.get("splat_count"),
                   sh_degree=report.get("sh_degree"), tile_bytes=tile.stat().st_size, copies=len(copies))
        if expected is not None:
            expected += int(report.get("splat_count") or 0) * len(copies)
        inputs.append({"world": tile.as_posix(), "copies": copies})
    summary["compose"] = {"tiled": True, "wall_s": round(time.monotonic() - started, 1), "tiles": tiles,
                          "input_splats": sum(int(t.get("input_splats") or 0) for t in tiles),
                          "kept_splats": sum(int(t.get("kept_splats") or 0) for t in tiles)}
    merge_job = out_dir / "merge_job.json"
    merge_job.write_text(json.dumps({"out": plain.as_posix(), "inputs": inputs}, indent=2), encoding="utf-8")
    ok, wall, code, line = run_doctest(binary, MERGE_CASE, {"GS_REALSCAN_MERGE_JOB": str(merge_job)}, out_dir / "merge.log")
    summary["merge"] = {"wall_s": round(wall, 1), "exit_code": code, "doctest": line, "expected_splats": expected}
    if not merge_report.is_file():
        return "merge"
    report = read_json(merge_report)
    summary["merge"].update({k: report.get(k) for k in (
        "splat_count", "chunk_count", "output_bytes", "merge_wall_s", "verify_wall_s", "verify_status",
        "verify_paired", "verify_unpaired", "verify_outside_tolerance", "verify_bit_identical", "verify_error",
        "writer_ram_peak_bytes")})
    # The doctest verdict alone is not enough: the report must say the splats were checked and agree.
    # With a ready tile the count comes from the tiles' headers, read by the merge, not from a compose report.
    count = expected if expected is not None else report.get("splat_count")
    if (not ok or not plain.is_file() or report.get("verify_status") != "within_tolerance" or type(count) is not int
            or count <= 0 or report.get("splat_count") != count or report.get("verify_paired") != count
            or report.get("verify_expected_splats", count) != count):
        return "merge"
    summary["compose"].update(sh_degree=report.get("sh_degree"), plain_bytes=plain.stat().st_size)
    return None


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
        out_dir, name, sources, bake, tiled = validate_job(json.loads(job_bytes.decode("utf-8")), args.repo.resolve())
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

    # 1. Compose (tiled: compose per source, then merge).
    compose_job = out_dir / "compose_job.json"
    compose_report = plain.parent / (plain.stem + ".tool_report.json")  # C++: out.get_basename()
    for stale in (plain, compose_report, baked):
        stale.unlink(missing_ok=True)
    if tiled:
        failed = compose_tiled(binary, out_dir, name, sources, plain, summary)
        if failed:
            return finish(failed)
    else:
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
