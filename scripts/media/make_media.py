#!/usr/bin/env python3
"""Make one public medium (docs image, clip, chart) from a plan item, with its provenance manifest.

Local tool, not a CI lane. It never publishes: it writes into ``--out`` (a fresh directory on a data
drive, never on C: and never inside the repository). Copying a finished file and its
``<file>.provenance.json`` into ``docs/assets/media/`` is a separate, manual step that
``tests/ci/check_docs_media_provenance.py`` then checks.

    python scripts/media/make_media.py --list
    python scripts/media/make_media.py --item M2a --godot-binary <optimized editor> \\
        --build-flavor "target=editor optimize=speed_trace dev_build=no" \\
        --world <auto-tree output .gsplatworld> --world-source <generate_world.py --out dir> \\
        --out Z:/media-work/M2a/2026-12-05 [--fontfile C:/Windows/Fonts/arial.ttf] [--dry-run]

``--fontfile`` is needed where ffmpeg has no fontconfig (the usual Windows builds); without a font
``drawtext`` fails and the run stops.

Steps, in order, each failing closed:

1. **Plan check.** The item exists, is ``ready`` (a ``planned`` item names what is missing and is
   refused), and its kind is one this tool runs.
2. **Provenance check** (``scripts/media/provenance.py``). The item's source class and approval are
   checked, and every source path given on the command line is checked against the real-scan roots.
   A ``synthetic`` world must prove it: either a ``generate_world.py`` output (``world.gsplatworld`` with
   its ``godotgs-world-manifest/1`` sidecar from the synthetic generator) or an auto-tree output whose
   ``godotgs-auto-tree-manifest/1`` sidecar names, by sha256, the generated world given as
   ``--world-source``. Anything else is refused as "origin not established".
3. **Environment check.** ``--out`` is new or empty, off C: and outside the repository (resolved
   through links). The binary exists, is not a dev (``-O0``) build, and ``--build-flavor`` names it.
4. **Capture** with an existing tool only (``tests/runtime/hlod_pop/run_pop_capture.py``, Godot's
   Movie Maker), into ``<out>/raw``.
5. **Compose and encode** (``compose_hlod_strip.py``, ffmpeg) into ``<out>/publish``.
6. **Manifest.** One ``<file>.provenance.json`` per published file: content sha256, item, source class,
   licence and approval, commit, binary sha256, declared build flavour, GPU, capture settings, world
   digests and the commands. Local paths in commands are replaced by tokens (``<out>``, ``<binary>``,
   ``<world>``, ``<repo>``) so the manifest can be committed.

Exit status: 0 done (or dry run printed); 1 a step failed; 2 refused (plan, provenance or environment).
"""
from __future__ import annotations

import argparse
import datetime as dt
import importlib.util
import json
import os
import subprocess
import sys
from pathlib import Path
from typing import Callable, Dict, List, Optional, Sequence

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
DEFAULT_PLAN = HERE / "media_plan.json"
PLAN_SCHEMA = "godotgs.media_plan.v1"
POP_CAPTURE = ROOT / "tests" / "runtime" / "hlod_pop" / "run_pop_capture.py"
COMPOSE = HERE / "compose_hlod_strip.py"
IMPLEMENTED_KINDS = ("pop_capture", "movie_maker")
WORLD_KINDS = ("pop_capture",)
STATUSES = ("ready", "planned")
GENERATOR_SCHEMA = "godotgs-world-manifest/1"
GENERATOR_ID = "godotgs.bv05.synthetic_world"
AUTO_TREE_SCHEMA = "godotgs-auto-tree-manifest/1"
ENCODE_FORMATS = ("gif", "webm", "mp4", "poster_webp")

Runner = Callable[..., subprocess.CompletedProcess]


def _load_provenance():
    spec = importlib.util.spec_from_file_location("gs_media_provenance", HERE / "provenance.py")
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


prov = _load_provenance()


class Refused(Exception):
    """A plan, provenance or environment check refused the run (exit 2)."""


class StepFailed(Exception):
    """A capture, compose or encode step failed (exit 1)."""


# --------------------------------------------------------------------------
# Plan
# --------------------------------------------------------------------------


def validate_plan(plan) -> None:
    if not isinstance(plan, dict) or plan.get("schema") != PLAN_SCHEMA:
        raise Refused(f"plan schema must be {PLAN_SCHEMA!r}")
    items = plan.get("items")
    if not isinstance(items, list) or not items:
        raise Refused("plan has no items")
    seen = set()
    for item in items:
        if not isinstance(item, dict) or not isinstance(item.get("id"), str):
            raise Refused("every plan item needs a string id")
        iid = item["id"]
        if iid in seen:
            raise Refused(f"duplicate item id {iid!r}")
        seen.add(iid)
        if item.get("status") not in STATUSES:
            raise Refused(f"{iid}: status must be one of {', '.join(STATUSES)}")
        if not isinstance(item.get("title"), str) or not item["title"].strip():
            raise Refused(f"{iid}: title is missing")
        source = item.get("source")
        if not isinstance(source, dict) or source.get("class") not in prov.SOURCE_CLASSES:
            raise Refused(f"{iid}: source.class must be one of {', '.join(prov.SOURCE_CLASSES)}")
        if item["status"] == "planned":
            if not isinstance(item.get("planned_reason"), str) or not item["planned_reason"].strip():
                raise Refused(f"{iid}: a planned item must say what is missing (planned_reason)")
            continue
        if item.get("kind") not in IMPLEMENTED_KINDS:
            raise Refused(f"{iid}: kind {item.get('kind')!r} is not one this tool runs ({', '.join(IMPLEMENTED_KINDS)})")
        outputs = item.get("outputs")
        if not isinstance(outputs, list) or not outputs:
            raise Refused(f"{iid}: a ready item needs outputs")
        for output in outputs:
            if not isinstance(output, dict) or not isinstance(output.get("name"), str):
                raise Refused(f"{iid}: every output needs a name")
            formats = output.get("formats")
            if not isinstance(formats, list) or not formats or any(f not in ENCODE_FORMATS for f in formats):
                raise Refused(f"{iid}: output {output.get('name')!r} formats must be a non-empty subset of {', '.join(ENCODE_FORMATS)}")
        if not isinstance(item.get("capture"), dict):
            raise Refused(f"{iid}: a ready item needs a capture block")
        if not isinstance(item.get("caption"), str) or not item["caption"].strip():
            raise Refused(f"{iid}: a ready item needs a caption template")


def load_plan(path: Path) -> dict:
    try:
        plan = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        raise Refused(f"cannot read plan {path}: {exc}") from exc
    validate_plan(plan)
    return plan


def find_item(plan: dict, item_id: str) -> dict:
    for item in plan["items"]:
        if item["id"] == item_id:
            return item
    raise Refused(f"no plan item {item_id!r}")


# --------------------------------------------------------------------------
# Provenance and environment
# --------------------------------------------------------------------------


def _read_json(path: Path, what: str) -> dict:
    try:
        value = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        raise Refused(f"{what} {path.name} is unreadable: {exc}") from exc
    if not isinstance(value, dict):
        raise Refused(f"{what} {path.name} is not a JSON object")
    return value


def _generator_evidence(world_file: Path) -> dict:
    manifest_path = world_file.parent / "world.manifest.json"
    if world_file.name != "world.gsplatworld" or not manifest_path.is_file():
        raise Refused(f"{world_file.name}: no generate_world.py sidecar (world.manifest.json) next to it")
    manifest = _read_json(manifest_path, "generator manifest")
    if manifest.get("schema") != GENERATOR_SCHEMA:
        raise Refused(f"{manifest_path.name}: schema is {manifest.get('schema')!r}, not {GENERATOR_SCHEMA!r}")
    generator = manifest.get("generator") or {}
    if generator.get("id") != GENERATOR_ID:
        raise Refused(f"{manifest_path.name}: generator is {generator.get('id')!r}, not the synthetic generator {GENERATOR_ID!r}")
    world_sha = prov.sha256_file(world_file)
    if (manifest.get("world") or {}).get("file_sha256") != world_sha:
        raise Refused(f"{world_file.name}: its sha256 does not match the generator manifest")
    return {"generator": GENERATOR_ID, "generator_params_sha": manifest.get("generator_params_sha"),
            "gen_sha": manifest.get("gen_sha"), "tier": (manifest.get("generator_params") or {}).get("tier"),
            "generated_world_sha256": world_sha}


def synthetic_world_evidence(world: Path, world_source: Optional[Path]) -> dict:
    """Prove a world is synthetic, or refuse. See the module docstring, step 2."""
    if not world.is_file():
        raise Refused(f"--world {world} is not a file")
    if world.name == "world.gsplatworld" and (world.parent / "world.manifest.json").is_file():
        evidence = _generator_evidence(world)
        evidence["world_sha256"] = evidence["generated_world_sha256"]
        return evidence
    sidecar_path = world.with_suffix(".manifest.json")
    if not sidecar_path.is_file():
        raise Refused(f"{world.name}: origin not established (no generator or auto-tree sidecar)")
    sidecar = _read_json(sidecar_path, "auto-tree sidecar")
    if sidecar.get("schema") != AUTO_TREE_SCHEMA:
        raise Refused(f"{sidecar_path.name}: schema is {sidecar.get('schema')!r}, not {AUTO_TREE_SCHEMA!r}")
    world_sha = prov.sha256_file(world)
    if sidecar.get("output_file_sha256") != world_sha:
        raise Refused(f"{world.name}: its sha256 does not match its auto-tree sidecar")
    if world_source is None:
        raise Refused(f"{world.name}: an auto-tree world needs --world-source (the generate_world.py output dir)")
    source_world = world_source / "world.gsplatworld"
    evidence = _generator_evidence(source_world)
    if sidecar.get("input_file_sha256") != evidence["generated_world_sha256"]:
        raise Refused(f"{world.name}: its auto-tree input is not the generated world in --world-source")
    evidence.update(world_sha256=world_sha, tree_sha=sidecar.get("tree_sha"), auto_tree_schema=AUTO_TREE_SCHEMA)
    return evidence


def check_provenance(item: dict, source_paths: Sequence[Path], world: Optional[Path],
                     world_source: Optional[Path]) -> dict:
    source = item["source"]
    try:
        prov.check_source(source["class"], item["id"], item.get("owner_approval"), source.get("license"),
                          [str(p) for p in source_paths], f"item {item['id']}")
    except prov.ProvenanceError as exc:
        raise Refused(str(exc)) from exc
    if item.get("kind") in WORLD_KINDS and world is None:
        raise Refused(f"{item['id']}: kind {item['kind']} needs --world")
    if world is not None and source["class"] == "synthetic":
        return synthetic_world_evidence(world, world_source)
    if world is not None:
        return {"world_sha256": prov.sha256_file(world)}
    return {}


def check_out_dir(out: Path, repo: Path = ROOT) -> Path:
    given = str(out)
    out = Path(os.path.abspath(out))
    target = out.resolve(strict=False)
    if any(prov.windows_drive(p) == "C:" for p in (given, str(out), str(target))):
        raise Refused(f"--out {out} is on drive C: (resolves to {target}); media work goes to a data drive")
    for path, root in ((out, Path(os.path.abspath(repo))), (target, Path(repo).resolve(strict=False))):
        try:
            path.relative_to(root)
        except ValueError:
            continue
        raise Refused(f"--out {out} is inside the repository; raw media never enter the repo")
    if out.exists() and (not out.is_dir() or any(out.iterdir())):
        raise Refused(f"--out {out} exists and is not empty; every run gets a fresh directory")
    return out


def check_binary(binary: Optional[Path], flavor: str) -> Path:
    if binary is None or not binary.is_file():
        raise Refused(f"--godot-binary {binary} is not a file")
    if ".dev." in binary.name or "dev_build=yes" in flavor.replace(" ", ""):
        raise Refused("media need an optimized build; a dev (-O0) binary is refused")
    if not flavor.strip():
        raise Refused("--build-flavor must name the build (e.g. 'target=editor optimize=speed_trace dev_build=no')")
    return binary


# --------------------------------------------------------------------------
# Commands
# --------------------------------------------------------------------------


def pop_capture_plan(item: dict, world: Path, raw: Path) -> dict:
    capture = item["capture"]
    plan = {key: value for key, value in capture.items() if key != "tool"}
    plan["world"] = str(world)
    plan["out_dir"] = str(raw)
    return plan


def capture_commands(item: dict, binary: Path, out: Path, world: Optional[Path]) -> List[List[str]]:
    raw = out / "raw"
    if item["kind"] == "pop_capture":
        return [[sys.executable, str(POP_CAPTURE), "--godot-binary", str(binary), "--plan", str(out / "pop_plan.json")]]
    if item["kind"] == "movie_maker":
        capture = item["capture"]
        width, height = capture.get("resolution", [1920, 1080])
        return [[str(binary), "--path", str(ROOT / capture["project"]), "--write-movie", str(raw / "frame.png"),
                 "--fixed-fps", str(int(capture.get("fps", 60))), "--quit-after", str(int(capture["frames"])),
                 "--resolution", f"{int(width)}x{int(height)}", capture["scene"]]]
    raise Refused(f"kind {item['kind']!r} has no capture command")


def frames_dir(item: dict, out: Path) -> Path:
    return out / "composed" if item["kind"] == "pop_capture" else out / "raw"


def frame_pattern(item: dict, out: Path) -> str:
    if item["kind"] == "pop_capture":
        return str(frames_dir(item, out) / "%04d.png")
    return str(out / "raw" / "frame%08d.png")


def compose_commands(item: dict, out: Path, ffmpeg: str, fontfile: Optional[str] = None) -> List[List[str]]:
    if item["kind"] != "pop_capture":
        return []
    command = [sys.executable, str(COMPOSE), "--capture", str(out / "raw"), "--out", str(out / "composed"),
               "--ffmpeg", ffmpeg]
    return [command + (["--fontfile", fontfile] if fontfile else [])]


def encode_commands(item: dict, out: Path, ffmpeg: str) -> List[List[str]]:
    publish = out / "publish"
    fps = str(int(item.get("encode", {}).get("fps", 30)))
    pattern = frame_pattern(item, out)
    commands: List[List[str]] = []
    for output in item["outputs"]:
        name = output["name"]
        width = int(output.get("width", 960))
        scale = f"scale={width}:-2:flags=lanczos"
        for fmt in output["formats"]:
            base = [ffmpeg, "-v", "error", "-y", "-framerate", fps, "-i", pattern]
            if fmt == "gif":
                commands.append(base + ["-vf", f"{scale},split[a][b];[a]palettegen=stats_mode=diff[p];[b][p]paletteuse=dither=sierra2_4a",
                                        str(publish / f"{name}.gif")])
            elif fmt == "webm":
                commands.append(base + ["-vf", scale, "-c:v", "libvpx-vp9", "-crf", "34", "-b:v", "0", "-pix_fmt", "yuv420p",
                                        str(publish / f"{name}.webm")])
            elif fmt == "mp4":
                commands.append(base + ["-vf", scale, "-c:v", "libx264", "-crf", "23", "-preset", "slow",
                                        "-movflags", "+faststart", "-pix_fmt", "yuv420p", str(publish / f"{name}.mp4")])
            elif fmt == "poster_webp":
                commands.append(base + ["-vf", scale, "-frames:v", "1", "-c:v", "libwebp", "-quality", "85",
                                        str(publish / f"{name}-poster.webp")])
    return commands


def published_files(item: dict, out: Path) -> List[Path]:
    publish = out / "publish"
    files: List[Path] = []
    for output in item["outputs"]:
        for fmt in output["formats"]:
            files.append(publish / (f"{output['name']}-poster.webp" if fmt == "poster_webp" else f"{output['name']}.{fmt}"))
    return files


def tokenize(command: Sequence[str], tokens: Dict[str, str]) -> List[str]:
    """Replace local paths with tokens, longest first, so a manifest carries no local path."""
    ordered = sorted(((value, token) for token, value in tokens.items() if value), key=lambda kv: -len(kv[0]))
    result = []
    for arg in command:
        text = str(arg).replace("\\", "/")
        for value, token in ordered:
            text = text.replace(value.replace("\\", "/"), token)
        result.append(text)
    return result


# --------------------------------------------------------------------------
# Run
# --------------------------------------------------------------------------


def _git_commit(runner: Runner) -> dict:
    try:
        head = runner(["git", "rev-parse", "HEAD"], cwd=str(ROOT), capture_output=True, text=True, timeout=60)
        status = runner(["git", "status", "--porcelain", "--untracked-files=no"], cwd=str(ROOT),
                        capture_output=True, text=True, timeout=60)
    except (OSError, subprocess.SubprocessError) as exc:
        return {"commit": None, "commit_unavailable_reason": str(exc)}
    return {"commit": head.stdout.strip() if head.returncode == 0 else None,
            "tracked_changes": bool(status.stdout.strip()) if status.returncode == 0 else None}


def _gpu(runner: Runner) -> dict:
    try:
        proc = runner(["nvidia-smi", "--query-gpu=name,driver_version", "--format=csv,noheader"],
                      capture_output=True, text=True, timeout=30)
    except (OSError, subprocess.SubprocessError) as exc:
        return {"gpu_unavailable_reason": f"nvidia-smi unavailable: {exc}"}
    rows = [r.strip() for r in (proc.stdout or "").splitlines() if r.strip()]
    if proc.returncode != 0 or not rows:
        return {"gpu_unavailable_reason": f"nvidia-smi exit {proc.returncode}"}
    return {"devices": [dict(zip(("name", "driver_version"), (p.strip() for p in r.split(",", 1)))) for r in rows]}


def build_manifest(item: dict, path: Path, kind: str, context: dict) -> dict:
    source = item["source"]
    manifest = {
        "schema": prov.MANIFEST_SCHEMA,
        "file": path.name,
        "sha256": prov.sha256_file(path),
        "kind": kind,
        "status": "current",
        "item": item["id"],
        "subject": item["title"],
        "caption": item["caption"],
        "source_class": source["class"],
        "capture": {
            "date": context["date"],
            "build": context["build_flavor"],
            "binary_sha256": context["binary_sha256"],
            "repository": context["repository"],
            "gpu": context["gpu"],
            "tool": item["kind"],
            "settings": item["capture"],
            "world": context.get("world_evidence", {}),
            "commands": context["commands"],
        },
    }
    if source.get("license") is not None:
        manifest["license"] = source["license"]
    if item.get("owner_approval") is not None:
        manifest["owner_approval"] = item["owner_approval"]
    if item.get("notes"):
        manifest["notes"] = item["notes"]
    return manifest


def _kind_of(path: Path) -> str:
    return "video" if path.suffix.lower() in prov.VIDEO_EXTENSIONS else "image"


def run(args, runner: Runner = subprocess.run) -> int:
    plan = load_plan(args.plan)
    item = find_item(plan, args.item)
    if item["status"] != "ready":
        raise Refused(f"{item['id']} is planned, not ready: {item['planned_reason']}")
    sources = [p for p in (args.world, args.world_source) if p is not None]
    world_evidence = check_provenance(item, sources, args.world, args.world_source)
    out = check_out_dir(args.out)
    binary = check_binary(args.godot_binary, args.build_flavor or "")
    tokens = {"<out>": str(out), "<binary>": str(binary), "<world>": str(args.world or ""), "<font>": str(args.fontfile or ""),
              "<world_source>": str(args.world_source or ""), "<repo>": str(ROOT), "<python>": sys.executable}
    steps = capture_commands(item, binary, out, args.world) + compose_commands(item, out, args.ffmpeg, args.fontfile) \
        + encode_commands(item, out, args.ffmpeg)
    print(f"[media] {item['id']}: provenance admitted ({item['source']['class']}); {len(steps)} step(s)")
    for command in steps:
        print("[media]   " + " ".join(tokenize(command, tokens)))
    if args.dry_run:
        return 0
    out.mkdir(parents=True, exist_ok=True)
    (out / "raw").mkdir(exist_ok=True)
    (out / "publish").mkdir(exist_ok=True)
    if item["kind"] == "pop_capture":
        (out / "pop_plan.json").write_text(json.dumps(pop_capture_plan(item, args.world, out / "raw"), indent=2),
                                           encoding="utf-8")
    for command in steps:
        proc = runner(command, cwd=str(ROOT))
        if proc.returncode != 0:
            raise StepFailed(f"step failed with exit {proc.returncode}: {' '.join(tokenize(command, tokens))}")
    files = published_files(item, out)
    missing = [p.name for p in files if not p.is_file()]
    if missing:
        raise StepFailed(f"expected outputs are missing: {', '.join(missing)}")
    context = {
        "date": dt.date.today().isoformat(),
        "build_flavor": args.build_flavor,
        "binary_sha256": prov.sha256_file(binary),
        "repository": _git_commit(runner),
        "gpu": _gpu(runner),
        "world_evidence": world_evidence,
        "commands": [tokenize(c, tokens) for c in steps],
    }
    for path in files:
        manifest = build_manifest(item, path, _kind_of(path), context)
        problems = prov.validate_manifest(manifest, path.name, prov.content_identity(path), path.name)
        if problems:
            raise StepFailed("; ".join(problems))
        path.with_name(path.name + prov.MANIFEST_SUFFIX).write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n",
                                                                    encoding="utf-8")
    print(f"[media] {item['id']}: wrote {len(files)} file(s) and their manifests to <out>/publish")
    return 0


def parse_args(argv: Optional[Sequence[str]] = None):
    ap = argparse.ArgumentParser(description="Make one public medium from scripts/media/media_plan.json.")
    ap.add_argument("--plan", type=Path, default=DEFAULT_PLAN)
    ap.add_argument("--list", action="store_true", help="list the plan's items and exit")
    ap.add_argument("--item")
    ap.add_argument("--out", type=Path)
    ap.add_argument("--godot-binary", type=Path)
    ap.add_argument("--build-flavor", default="")
    ap.add_argument("--world", type=Path)
    ap.add_argument("--world-source", type=Path)
    ap.add_argument("--ffmpeg", default="ffmpeg")
    ap.add_argument("--fontfile", default=None, help="font for the M2a side panel where ffmpeg has no fontconfig")
    ap.add_argument("--dry-run", action="store_true")
    return ap.parse_args(argv)


def main(argv: Optional[Sequence[str]] = None, runner: Runner = subprocess.run) -> int:
    args = parse_args(argv)
    try:
        if args.list:
            plan = load_plan(args.plan)
            for item in plan["items"]:
                extra = "" if item["status"] == "ready" else f"  ({item['planned_reason']})"
                print(f"{item['id']:5} {item['status']:8} {item['source']['class']:13} {item['title']}{extra}")
            return 0
        if not args.item or args.out is None:
            raise Refused("--item and --out are required (or --list)")
        return run(args, runner)
    except Refused as exc:
        print(f"[media] REFUSED: {exc}", file=sys.stderr)
        return 2
    except StepFailed as exc:
        print(f"[media] FAILED: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
