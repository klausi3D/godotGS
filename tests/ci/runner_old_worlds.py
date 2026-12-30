#!/usr/bin/env python3
"""List, and on explicit request delete, the test worlds that two of our projects left on the GPU runner.

Until each job got its own user data folder (Refs #1969), two scenes wrote a new world in every run to ``user://``
under the runner's ``HOME`` and did not remove it. ``.github/workflows/runner_maintenance.yml`` runs this script.

``list`` changes nothing. ``delete`` works in exactly the two folders of :data:`FOLDERS`, and only on files that

* have a name that one of our scenes gives to a test world (:data:`WORLD_FILES`), and
* are older than the start of this run.

It deletes nothing at all if one of the folders holds a file that nobody here can explain, a symbolic link or
another file system, or if the resolved path is not the one that was approved after the list. Pictures, records, logs and
shader caches of the same scenes are known, but they are not worlds: they stay and do not stop it.

The log is public. A file or folder with an unexpected name is counted, with its extension and size; its name is not printed.
"""

from __future__ import annotations

import argparse
import os
import re
import stat
import sys
import time
from collections import defaultdict
from dataclasses import dataclass, field
from pathlib import Path
from typing import Dict, List, Optional, Sequence, Tuple

sys.path.insert(0, str(Path(__file__).resolve().parent))

import runner_disk_hygiene as hygiene  # noqa: E402

GIB = hygiene.GIB
APP_USERDATA = Path(".local/share/godot/app_userdata")
MAIN_VIEW = "GodotGS Resident HLOD Main View"
COMBINED = "GodotGS GS-COMBINED-1"
FOLDERS = (MAIN_VIEW, COMBINED)

# A world and what the engine puts beside it: the source file of an import (ply, spz), its cache, the manifest of the
# out-of-core builder, and the temporary file of a save that was killed (gs_atomic_file_writer.cpp, gs_world_writer.cpp).
_TMP = r"(?:\.tmp\.\d+\.\d+)?"
_WORLD = rf"\.(?:(?:gsplatworld|gsplatcache|ply|spz)(?:\.sh_scratch)?|manifest\.json){_TMP}"
_RUN = r"_\d+_\d+"  # process id, microseconds
# Working folder of the out-of-core builder: OwnedDirectory in gaussian_splat_hlod_auto_tree.cpp.
_BUILDER = rf"\.gs_auto_tree_\d+_\d+_\d+/(?:world|manifest|order\.raw|frontier_\d+\.raw|v4_\d+_\d+){_TMP}"

#: Names of test worlds, each with the script in tests/runtime that writes it, or wrote it in an earlier version.
WORLD_FILES: Dict[str, Tuple[Tuple[str, str], ...]] = {
    MAIN_VIEW: (
        ("test_hlod_resident_main_view.gd", rf"hlod_wind(?:_\d+){{1,2}}{_WORLD}"),
        ("test_hlod_resident_main_view.gd",
         rf"(?:hlod_world_instances|hlod_shadow_casters|hlod_light_view_world|plain_streamed_[a-z0-9_]+){_RUN}{_WORLD}"),
        ("test_splat_world_change.gd", rf"world_change{_RUN}{_WORLD}"),
        ("test_hlod_moving_nodes.gd", rf"moving_nodes{_RUN}{_WORLD}"),
        ("test_hlod_streamed_resize_views.gd", rf"hlod_page_store_resize{_RUN}{_WORLD}"),
        ("test_hlod_streaming_stress.gd", rf"hlod_streaming_stress_\d+/(?:(?:plain|world){_WORLD}|{_BUILDER})"),
        ("test_world_streaming_gate.gd", rf"world_streaming_gate(?:_file|_chunks)?{_RUN}{_WORLD}"),
        ("test_splat_omni_shadow_faces.gd", rf"omni_faces{_RUN}{_WORLD}"),
        ("test_splat_region_animation.gd", rf"region_animation_\d+{_WORLD}"),
        ("test_splat_shadow_light_energy.gd", rf"shadow_energy{_RUN}{_WORLD}"),
        ("test_splat_transparent_order.gd", rf"transparent_order_\d+{_WORLD}"),
        ("test_splat_normals_lighting.gd", rf"normals{_RUN}{_WORLD}"),
        ("test_splat_normals_lighting.gd", _BUILDER),
        ("test_world_upgrade.gd",
         r"world_upgrade_\d+(?:_v\d+)?/(?:\.godot/imported/)?(?:plain|islands|not_finite)\.gsplatworld"
         rf"(?:-[0-9a-f]{{32}}\.gsplatworld)?{_TMP}"),
    ),
    COMBINED: (
        ("gs_combined_1_harness.gd", rf"gs_combined_1/[AB]/(?:(?:world|plain){_RUN}{_WORLD}|{_BUILDER})"),
    ),
}

# What Godot and our renderer write for every project: shader_rd.cpp, rendering_device.cpp, spirv_disk_cache.cpp, the log.
_ENGINE = (
    ("shader cache", r"shader_cache/\w+/[0-9a-f]+/[0-9a-f]+\.\w+\.cache"),
    ("shader cache", r"gsplat_spirv_cache/[0-9a-f]+/[0-9a-f]+\.(?:spv|tmp)"),
    ("shader cache", r"vulkan/pipelines\.[\w.-]+\.cache"),
    ("log", r"logs/godot[0-9T._-]*\.log"),
)
#: Known files that are not worlds: they stay.
OTHER_FILES: Dict[str, Tuple[Tuple[str, str], ...]] = {
    MAIN_VIEW: _ENGINE + (
        ("picture", r"(?:resident_hlod_main_view|hlod_world_instances|hlod_shadow_casters|hlod_world_transform"
                    r"|painterly_refusal)(?:_\w+)?\.png"),
        ("picture", r"flat_splat_projection/flat_-?\d+\.png"),
    ),
    COMBINED: _ENGINE + (
        ("picture", r"gs_combined_1/[AB]/(?:frame|character_reference)_\d+\.png"),
        ("record", r"gs_combined_1/[AB]/record\.json"),
    ),
}
#: Folder names that may be in the public log.
KNOWN_FOLDERS = re.compile(
    r"gs_combined_1(?:/[AB])?|shader_cache(?:/\w+ShaderRD)?|gsplat_spirv_cache(?:/[0-9a-f]+)?|vulkan|logs|flat_splat_projection"
    r"|hlod_streaming_stress_\d+|world_upgrade_\d+(?:_v\d+)?(?:/\.godot)?|(?:hlod_streaming_stress_\d+/)?\.gs_auto_tree_\d+_\d+_\d+"
)
#: Extensions that may be in the public log.
_EXTENSION = re.compile(r"\.[a-z0-9]{1,12}")
WORLD = "world"
UNKNOWN = "UNKNOWN"


class Refused(Exception):
    """The folder is not what this script may touch. The text is safe for the public log."""


@dataclass
class File:
    name: str  # below the folder, with "/"
    size: int
    mtime: float
    kind: str
    inode: Tuple[int, int]


@dataclass
class Listing:
    folder: str
    path: Path
    files: List[File] = field(default_factory=list)
    links: int = 0  # symbolic links, sockets and the like
    mounts: int = 0  # folders on another file system; not entered

    def of(self, kind: str) -> List[File]:
        return [file for file in self.files if file.kind == kind]

    def objections(self) -> List[str]:
        """Why nothing may be deleted here."""
        found = [(len(self.of(UNKNOWN)), "files with an unexpected name"), (self.links, "links or special files"),
                 (self.mounts, "folders on another file system")]
        return [f"{count} {what}" for count, what in found if count]


def classify(folder: str, name: str) -> str:
    """WORLD, the kind of another known file, or UNKNOWN for `name`, a path below `folder` with "/"."""
    if any(re.fullmatch(pattern, name, re.ASCII) for _script, pattern in WORLD_FILES[folder]):
        return WORLD
    for kind, pattern in OTHER_FILES[folder]:
        if re.fullmatch(pattern, name, re.ASCII):
            return kind
    return UNKNOWN


def resolve_app_userdata(runner_root: Path) -> Path:
    """The real path of app_userdata. `.local` itself may be a link, because it was moved to another disk."""
    resolved = (runner_root / APP_USERDATA).resolve(strict=True)
    if resolved.parts[-3:] != APP_USERDATA.parts[-3:]:
        raise Refused(f"app_userdata resolves to {resolved}, which does not end in {'/'.join(APP_USERDATA.parts[-3:])}")
    return resolved


def resolve_folder(app_userdata: Path, folder: str) -> Path:
    """The folder of one project directly below the resolved app_userdata, and not a link to another place."""
    if folder not in FOLDERS:
        raise Refused("this folder is not one of the two that this script may touch")
    path = app_userdata / folder
    if not stat.S_ISDIR(os.lstat(path).st_mode) or path.resolve(strict=True) != path:
        raise Refused(f"{folder}: is a link or not a folder")
    return path


def describe_way(runner_root: Path) -> List[str]:
    """Which part of the path is a link or a mount."""
    lines = []
    path = runner_root
    for part in ("", *APP_USERDATA.parts):
        path = path / part if part else path
        if path.is_symlink():
            lines.append(f"- `{path}` is a symbolic link to `{path.resolve()}`")
        elif os.path.ismount(path):
            lines.append(f"- `{path}` is a mount point")
    return lines or [f"- no link and no mount point from `{runner_root}` down"]


def _raise(error: OSError) -> None:
    raise error


def scan(folder: str, path: Path) -> Listing:
    """Every file below `path`; no link is followed. An unreadable folder is an error, not an empty one."""
    listing = Listing(folder, path)
    device = os.lstat(path).st_dev
    for current, folders, names in os.walk(path, followlinks=False, onerror=_raise):
        inside = Path(current)
        for name in list(folders):
            info = os.lstat(inside / name)
            if not stat.S_ISDIR(info.st_mode):
                folders.remove(name)
                listing.links += 1
            elif info.st_dev != device:
                folders.remove(name)
                listing.mounts += 1
        for name in names:
            info = os.lstat(inside / name)
            if not stat.S_ISREG(info.st_mode):
                listing.links += 1
                continue
            relative = (inside / name).relative_to(path).as_posix()
            listing.files.append(File(relative, info.st_size, info.st_mtime, classify(folder, relative),
                                      (info.st_dev, info.st_ino)))
    return listing


def _amount(files: Sequence[File]) -> str:
    return f"{len(files)} files, {sum(file.size for file in files) / GIB:.3f} GiB"


def _extension(name: str) -> str:
    suffix = Path(name).suffix
    return suffix if _EXTENSION.fullmatch(suffix) else "(none or unusual)"


def _groups(files: Sequence[File], key) -> List[str]:
    groups: Dict[str, List[File]] = defaultdict(list)
    for file in files:
        groups[key(file)].append(file)
    ordered = sorted(groups.items(), key=lambda item: -sum(file.size for file in item[1]))
    return [f"  - {name}: {_amount(group)}" for name, group in ordered]


def _day(mtime: float) -> str:
    return time.strftime("%Y-%m-%d %H:%M UTC", time.gmtime(mtime))


def _world_script(folder: str, name: str) -> str:
    return next(script for script, pattern in WORLD_FILES[folder] if re.fullmatch(pattern, name, re.ASCII))


def _level(files: Sequence[File], depth: int) -> List[str]:
    def key(file: File) -> str:
        parent = "/".join(file.name.split("/")[:depth])
        return f"`{parent}`" if KNOWN_FOLDERS.fullmatch(parent) else "(folders with other names)"
    return _groups([file for file in files if file.name.count("/") >= depth], key)


def report(listing: Listing, started: float) -> List[str]:
    files = listing.files
    lines = ["", f"#### {listing.folder}", "", f"- resolved path: `{listing.path}`", f"- all: {_amount(files)}"]
    if files:
        lines.append(f"- oldest {_day(min(f.mtime for f in files))}, newest {_day(max(f.mtime for f in files))}")
    lines += ["- subfolders, first level:", *_level(files, 1), "- subfolders, second level:", *_level(files, 2)]
    lines += ["- by extension:", *_groups(files, lambda file: _extension(file.name))]
    worlds = listing.of(WORLD)
    lines += [f"- **test worlds: {_amount(worlds)}**, by the script that writes them:",
              *_groups(worlds, lambda file: _world_script(listing.folder, file.name))]
    lines.append(f"- of these, older than this run: {_amount([file for file in worlds if file.mtime < started])}")
    lines += ["- known, but not worlds (they stay):",
              *_groups([file for file in files if file.kind not in (WORLD, UNKNOWN)], lambda file: file.kind)]
    lines += [f"- **unexpected names: {_amount(listing.of(UNKNOWN))}**, by extension:",
              *_groups(listing.of(UNKNOWN), lambda file: _extension(file.name))]
    lines.append(f"- links or special files: {listing.links}; folders on another file system: {listing.mounts}")
    return lines


def delete_worlds(listing: Listing, started: float) -> Tuple[int, int]:
    """Delete the worlds of `listing` that are older than `started`, then the empty subfolders. (files, bytes)

    Works through folder handles that were opened without following a link, so a folder that is swapped for a link
    after the scan cannot lead anywhere else. A file that changed since the scan stays.
    """
    if listing.objections():
        raise Refused(f"{listing.folder}: " + ", ".join(listing.objections()))
    wanted = {file.name: file for file in listing.of(WORLD) if file.mtime < started}
    device = os.lstat(listing.path).st_dev
    count = size = 0
    for current, folders, names, handle in os.fwalk(listing.path, topdown=False, onerror=_raise, follow_symlinks=False):
        inside = Path(current).relative_to(listing.path)
        for name in names:
            file = wanted.get((inside / name).as_posix())
            if file is None:
                continue
            info = os.lstat(name, dir_fd=handle)
            if not stat.S_ISREG(info.st_mode) or info.st_mtime >= started or (info.st_dev, info.st_ino) != file.inode:
                continue
            os.unlink(name, dir_fd=handle)
            count += 1
            size += info.st_size
        for name in folders:
            info = os.lstat(name, dir_fd=handle)
            if stat.S_ISDIR(info.st_mode) and info.st_dev == device:
                with os.scandir(os.path.join(current, name)) as entries:
                    empty = next(entries, None) is None
                if empty:
                    os.rmdir(name, dir_fd=handle)
    return count, size


def run(mode: str, runner_root: Path, approved: str, started: float) -> int:
    lines = [f"### Old test worlds of two projects ({mode})", "", f"Start of this run: {_day(started)}"]
    try:
        lines += describe_way(runner_root)
        app_userdata = resolve_app_userdata(runner_root)
        lines.append(f"- resolved path of app_userdata: `{app_userdata}`")
        if mode == "delete" and approved != str(app_userdata):
            raise Refused("the approved path is empty or not the resolved path of app_userdata; run `list` first")
        listings = [scan(folder, resolve_folder(app_userdata, folder)) for folder in FOLDERS]
        for listing in listings:
            lines += report(listing, started)
        objections = [f"{listing.folder}: {text}" for listing in listings for text in listing.objections()]
        lines += ["", "`delete` would refuse: " + "; ".join(objections) if objections else "`delete` would find no obstacle."]
        if mode == "delete":
            if objections:  # In any of the folders: then nothing is deleted in the other one either.
                raise Refused("; ".join(objections))
            for listing in listings:
                count, size = delete_worlds(listing, started)
                after = scan(listing.folder, listing.path)
                lines += ["", f"**{listing.folder}: deleted {count} files, {size / GIB:.3f} GiB.** "
                              f"Before: {_amount(listing.files)}. After: {_amount(after.files)}."]
                left = [file for file in after.of(WORLD) if file.mtime < started]
                if left:
                    raise Refused(f"{listing.folder}: {len(left)} old test worlds are still there")
        else:
            lines.append("Nothing was changed.")
    except Refused as refusal:
        hygiene._summary(lines)
        print(f"::error::{refusal}")
        return 1
    except OSError as error:  # Without the path: it can hold a name that is not ours.
        hygiene._summary(lines)
        print(f"::error::{type(error).__name__}: {os.strerror(error.errno) if error.errno else 'no error number'}")
        return 1
    hygiene._summary(lines)
    return 0


def main(argv: Optional[Sequence[str]] = None) -> int:
    started = time.time()
    parser = argparse.ArgumentParser(description=(__doc__ or "").splitlines()[0])
    parser.add_argument("mode", choices=("list", "delete"))
    parser.add_argument("--approved-path", default="", help="delete only: the resolved path of app_userdata from the list")
    args = parser.parse_args(argv)
    if not sys.platform.startswith("linux"):
        print("::error::this script runs on the Linux runner only")
        return 1
    if args.mode == "delete" and os.environ.get("GITHUB_REF") != "refs/heads/master":
        print("::error::delete runs only from master")
        return 1
    return run(args.mode, hygiene.DEFAULT_RUNNER_ROOT, args.approved_path, started)


if __name__ == "__main__":
    raise SystemExit(main())
