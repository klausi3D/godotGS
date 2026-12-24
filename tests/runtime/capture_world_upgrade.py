#!/usr/bin/env python3
"""Captures the project that test_world_upgrade.gd upgrades: tests/fixtures/world_upgrade_v7/project.tar.gz.

    python tests/runtime/capture_world_upgrade.py --godot <editor binary of world importer version 7>

The old editor writes and imports the worlds itself (world_upgrade_editor_project/, step "make") and opens the project once
more, so that its file cache is settled. The archive keeps the file times, which that cache refers to. Nothing in it is edited.
The add-on is left out: the scenario adds the present one.
"""

import argparse
import gzip
import hashlib
import json
import shutil
import subprocess
import tarfile
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TEMPLATE = Path(__file__).resolve().parent / "world_upgrade_editor_project"
OUTPUT = ROOT / "tests" / "fixtures" / "world_upgrade_v7" / "project.tar.gz"
MARK = "[WORLD_UPGRADE]"
# Everything else in .godot belongs to the machine (window layout, paths of binaries).
KEEP = ("*.gsplatworld", "*.gsplatworld.import", "*.tscn", ".godot/uid_cache.bin", ".godot/editor/filesystem_cache10", ".godot/imported/*")


def editor(godot: Path, project: Path, step: str) -> dict:
    run = subprocess.run([str(godot), "--headless", "--editor", "--path", str(project), "--", step], capture_output=True, text=True,
            encoding="utf-8", errors="replace", timeout=180, check=True)
    facts = [json.loads(line.split(MARK, 1)[1]) for line in run.stdout.splitlines() if MARK in line]
    if len(facts) != 1:
        raise SystemExit(f"step {step}: the editor reported {len(facts)} times\n{run.stdout[-2000:]}\n{run.stderr[-2000:]}")
    return facts[0]


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--godot", type=Path, required=True)
    godot = parser.parse_args().godot
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as temporary:
        project = Path(temporary) / "project"
        shutil.copytree(TEMPLATE, project)
        editor(godot, project, "make")
        for name, fact in editor(godot, project, "open").items():
            if not fact["in_scene"] or fact["paged"]:
                raise SystemExit(f"{name}: not a world in the old format: {fact}")
        for path in project.glob("*.gsplatworld.import"):
            if "importer_version=7" not in path.read_text(encoding="utf-8"):
                raise SystemExit(f"{path.name}: this editor is not of importer version 7")
        files = sorted({path for pattern in KEEP for path in project.glob(pattern) if path.is_file()})
        OUTPUT.parent.mkdir(parents=True, exist_ok=True)
        with open(OUTPUT, "wb") as raw, gzip.GzipFile(filename="", mode="wb", fileobj=raw, mtime=0) as packed, \
                tarfile.open(fileobj=packed, mode="w", format=tarfile.USTAR_FORMAT) as archive:
            for path in files:
                info = archive.gettarinfo(path, path.relative_to(project).as_posix())
                info.uid = info.gid = 0
                info.uname = info.gname = ""
                info.mtime = int(info.mtime)
                info.mode = 0o644
                with open(path, "rb") as content:
                    archive.addfile(info, content)
                print(f"{info.size:8d} {info.name}")
    version = subprocess.run([str(godot), "--version"], capture_output=True, text=True, check=True).stdout.strip()
    print(f"{OUTPUT.relative_to(ROOT).as_posix()}: {OUTPUT.stat().st_size} bytes, sha256 {hashlib.sha256(OUTPUT.read_bytes()).hexdigest()}")
    print(f"producer {version}, sha256 {hashlib.sha256(godot.read_bytes()).hexdigest()}")


if __name__ == "__main__":
    main()
