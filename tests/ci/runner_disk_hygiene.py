#!/usr/bin/env python3
"""Keep the persistent self-hosted Linux runner's disk from filling up.

On 2026-12-07 the GPU runner VM (`gpu-linux-3080`) ran out of space and jobs
failed with ``No space left on device`` in ``ranlib`` and while writing ``_diag``.
What had accumulated:

* ``/tmp``: 63 GB in 10,473 ``godot*`` / ``gs*`` entries older than a day, growing
  by several GB a day. Godot's ``OS_Unix::get_temp_path()`` is hard-coded to
  ``/tmp`` (``drivers/unix/os_unix.cpp``), so every doctest temp file goes there
  whatever ``TMPDIR`` says, and any test that does not remove its file on every
  path leaves it behind for good. Python ``tempfile`` users that are killed by a
  job timeout leave theirs too.
* ``/opt/actions-runner/godotgs-world-cache``: 25 GB with no bound. Most world
  ids are delete-first (one key each), but the GS-GAME-1 raw T0 key
  (``tests/runtime/gs_game_1_lane.py``) is a new directory per source
  fingerprint and old ones are never deleted.
* ``~/.local/share/godot/app_userdata`` (``user://`` of every project): found on
  2026-12-27 with 67.7 GiB in ``~/.local``. Two scenes never removed the worlds
  they wrote, and a killed scene cannot remove anything.

The leaking tests are fixed at the source. This script is the safety net the
self-hosted jobs run around themselves, and the preflight that fails loudly
before a build starts on a disk that cannot hold it:

``start``
    1. Point ``TMPDIR`` (through ``$GITHUB_ENV``) at a job-owned directory under
       ``$RUNNER_TEMP``, which the runner empties between jobs anyway, so every
       process that honours ``TMPDIR`` (Python, SCons, the compiler) writes its
       temporaries where they cannot outlive the job. ``XDG_DATA_HOME`` points
       below it, so ``user://`` of every Godot project is new in each job. (The
       workflows in :data:`HOME_USER_DATA_WORKFLOWS` keep the one under ``HOME``.)
    2. Sweep stale ``/tmp`` leftovers (see :func:`sweep_stale`).
    3. Prune superseded world-cache keys (see :func:`prune_world_cache`).
    4. Cut the object cache of the developer builds back to its limit (see
       :func:`prune_object_cache`). SCons does that only when it ends, and this
       step runs before SCons: with too little room for the preflight, no job
       would ever get that far.
    5. **Preflight**: every filesystem the job writes to must have at least
       :data:`MIN_FREE_GIB` free, or the step fails red with the numbers. Below
       :data:`REPORT_BELOW_GIB` it also says which folders hold the space.
    6. Say what ``~/.local`` holds (see :func:`user_data_sizes`). Nothing there
       is deleted: it may hold files that are not from these jobs.
``finish``
    Remove the job-owned ``TMPDIR``, with the user data in it, and sweep stale ``/tmp`` leftovers again.
    The workflow runs it with ``if: always()`` on the step (never on the job).

Concurrency. Several runner instances may share the VM, so nothing here may
delete a file a live job still uses. The sweep only removes entries owned by
this user whose *newest* modification anywhere in the tree is older than
:data:`STALE_AFTER_MINUTES`, which is longer than any self-hosted job's
``timeout-minutes`` (a job is killed at its timeout, so no live job can own an
entry that old); ``test_runner_disk_hygiene.py`` derives every self-hosted job's
timeout from the workflows and fails if one reaches the bound. The world-cache
pruning takes the cache's own ``flock`` non-blocking and skips (saying so) while
any lane holds it, and deletes a superseded key only while it also holds that
key's lease exclusively: a lane that keeps using a key after leaving the cache
lock holds the lease shared until its last read, so the key is kept. SCons takes
no lock on its object cache, so that one is left alone while any process on the
machine names it on its command line.

Standard library only. Linux only: on any other platform ``start`` and
``finish`` refuse instead of pretending to have cleaned anything.
"""

from __future__ import annotations

import argparse
import errno
import os
import re
import shutil
import stat
import sys
import time
from dataclasses import dataclass, field
from pathlib import Path
from typing import Callable, Iterable, List, Optional, Sequence, Set, Tuple

try:  # Linux runner; absent on Windows, where start/finish refuse.
    import fcntl  # type: ignore[import-not-found]
except ImportError:  # pragma: no cover - platform dependent
    fcntl = None  # type: ignore[assignment]

GIB = 1024**3

#: Free space every filesystem a self-hosted job writes to must have before the
#: job starts. Sum of what one job can write, from the 2026-12-07 measurements:
#:
#: * 11 GiB  object tree of one full ``tests=yes`` build (``_work/.../bin/obj``
#:   measured at 11 GB; a full rebuild rewrites all of it),
#: * 11 GiB  the same objects pushed into the SCons cache before its
#:   ``cache_limit`` pruning runs (``methods.py`` prunes in an ``atexit``
#:   handler, so the cache overshoots its limit by up to one build while
#:   compiling),
#: * 4 GiB   the editor binary, its staged copy and the downloaded artifact,
#: * 4 GiB   test outputs, ``_diag`` logs, screenshots and report artifacts,
#: * 10 GiB  reserve, so a job that passes the preflight cannot be the one that
#:   fills the disk for the job after it.
#:
#: Lanes that write large worlds keep their own, larger ``df`` refusals on top
#: (``dispatch_lane.py``: world budget + 25 GiB).
MIN_FREE_GIB = 40

#: With less than this free, ``start`` lists the sizes of the runner's folders.
REPORT_BELOW_GIB = 60
#: The list stops here; folders that are not finished are "not measured".
REPORT_BUDGET_S = 60.0
#: The same for the sizes in ``~/.local``, which every job lists.
USER_DATA_BUDGET_S = 30.0

#: ``cache_limit`` of the developer builds' object cache in every workflow;
#: test_runner_disk_hygiene.py asserts that they agree.
OBJECT_CACHE_LIMIT_GIB = 35

#: A stale entry is one whose newest modification is older than this. Must stay
#: above every self-hosted job's ``timeout-minutes`` (the longest is 350 today);
#: the guard derives them from the workflows.
STALE_AFTER_MINUTES = 8 * 60

#: Top-level names the sweep may delete. ``godot*`` and ``gs_*``/``gs-*`` are the
#: prefixes of every temp path the doctests and the runtime/CI scripts create
#: (``godotgs_*``, ``gs_page_store_*``, ``gs_lane_output_*``,
#: ``gs-export-smoke-*`` ...). Anything else in ``/tmp`` is not ours to judge.
TMP_SWEEP_PATTERN = re.compile(r"^(?:godot|gs[_-])")

#: Scratch directories ``shared_layers_t0.py`` creates beside the world cache
#: (``tempfile.TemporaryDirectory(dir=cache_root.parent)``); a killed job leaves them.
RUNNER_ROOT_SWEEP_PATTERN = re.compile(r"^bvw-shared-layers-t0-")

DEFAULT_TMP = Path("/tmp")
DEFAULT_RUNNER_ROOT = Path("/opt/actions-runner")
DEFAULT_WORLD_CACHE = DEFAULT_RUNNER_ROOT / "godotgs-world-cache"
OBJECT_CACHE_NAME = "godotgs-scons-cache"
JOB_TMP_NAME = "gs-job-tmp"
#: ``XDG_DATA_HOME`` of the job, in its TMPDIR.
USER_DATA_NAME = "xdg-data"
#: These keep ``user://`` under ``HOME``, and with it warm shader caches: the weekly
#: flight measures frame times. To be emptied after the flight of 2027-01-02, 22:00 UTC.
HOME_USER_DATA_WORKFLOWS = ("beyond_vram_flythrough.yml",)
#: Folders of ``app_userdata`` whose name is in no project.godot of this repository:
#: Godot's name for a project without one, and the flight's (run_probe.py).
OTHER_PROJECT_NAMES = ("[unnamed project]", "bv07probe")

#: A complete world-cache key that is not the newest of its world id and has not
#: been (re)written for this long is superseded and deleted. The newest key of
#: every world id is never touched, so no lane loses the world it reads.
WORLD_KEY_RETENTION_DAYS = 14

#: Layout constants of tests/runtime/flythrough/world_cache.py. Restated rather
#: than imported so this script stays independent of the cache module's source
#: fingerprint; test_runner_disk_hygiene.py asserts they agree.
CACHE_LOCK_FILE = ".lock"
CACHE_COMPLETE_FILE = ".complete"
CACHE_QUARANTINE_DIR = "quarantine"
CACHE_LEASE_PREFIX = ".lease-"

EXIT_OK = 0
EXIT_FAIL = 1
EXIT_USAGE = 2


# --------------------------------------------------------------------------
# Measuring
# --------------------------------------------------------------------------


def newest_mtime(path: Path) -> float:
    """Newest ``lstat`` mtime of `path` and everything below it; symlinks are not followed."""
    newest = os.lstat(path).st_mtime
    if stat.S_ISDIR(os.lstat(path).st_mode):
        for dirpath, dirnames, filenames in os.walk(path, followlinks=False):
            for name in dirnames + filenames:
                try:
                    newest = max(newest, os.lstat(os.path.join(dirpath, name)).st_mtime)
                except FileNotFoundError:
                    continue
    return newest


def tree_bytes(path: Path) -> int:
    """Allocated-or-apparent size of `path` and everything below it, symlinks not followed."""
    total = 0
    info = os.lstat(path)
    if not stat.S_ISDIR(info.st_mode):
        return info.st_size
    for dirpath, dirnames, filenames in os.walk(path, followlinks=False):
        for name in filenames + dirnames:
            try:
                entry = os.lstat(os.path.join(dirpath, name))
            except FileNotFoundError:
                continue
            if not stat.S_ISDIR(entry.st_mode):
                total += entry.st_size
    return total


def remove_entry(path: Path) -> None:
    """Delete a file, symlink or directory tree without following symlinks."""
    info = os.lstat(path)
    if stat.S_ISDIR(info.st_mode):
        shutil.rmtree(path)
    else:
        os.unlink(path)


@dataclass
class SweepResult:
    directory: str
    removed: List[Tuple[str, int]] = field(default_factory=list)
    kept_fresh: int = 0
    kept_foreign: int = 0
    errors: List[str] = field(default_factory=list)
    absent: bool = False

    @property
    def removed_bytes(self) -> int:
        return sum(size for _, size in self.removed)


def sweep_stale(
    directory: Path,
    pattern: re.Pattern[str],
    stale_after_s: float,
    now: Optional[float] = None,
    uid: Optional[int] = None,
) -> SweepResult:
    """Delete top-level entries of `directory` matching `pattern` that are stale and ours.

    Stale: the newest mtime anywhere in the entry is older than `stale_after_s`.
    Ours: the entry is owned by `uid` (default: this process's). Everything else
    is counted and left alone.
    """
    result = SweepResult(str(directory))
    if not directory.is_dir():
        result.absent = True
        return result
    now = time.time() if now is None else now
    uid = os.getuid() if uid is None else uid  # type: ignore[attr-defined]
    for entry in sorted(directory.iterdir()):
        if not pattern.match(entry.name):
            continue
        try:
            info = os.lstat(entry)
            if info.st_uid != uid:
                result.kept_foreign += 1
                continue
            if now - newest_mtime(entry) < stale_after_s:
                result.kept_fresh += 1
                continue
            size = tree_bytes(entry)
            remove_entry(entry)
            result.removed.append((entry.name, size))
        except FileNotFoundError:
            continue
        except OSError as exc:
            result.errors.append(f"{entry}: {exc}")
    return result


# --------------------------------------------------------------------------
# World cache
# --------------------------------------------------------------------------


@dataclass
class PruneResult:
    root: str
    state: str = "pruned"  # pruned | absent | busy
    removed: List[Tuple[str, int]] = field(default_factory=list)
    kept: List[Tuple[str, int]] = field(default_factory=list)
    #: Superseded keys past retention that a reader holds a lease on (kept as well).
    leased: List[str] = field(default_factory=list)
    errors: List[str] = field(default_factory=list)

    @property
    def removed_bytes(self) -> int:
        return sum(size for _, size in self.removed)

    @property
    def kept_bytes(self) -> int:
        return sum(size for _, size in self.kept)


def _complete_mtime(key: Path) -> Optional[float]:
    marker = key / CACHE_COMPLETE_FILE
    try:
        return os.lstat(marker).st_mtime if marker.is_file() else None
    except FileNotFoundError:
        return None


def prune_world_cache(
    root: Path,
    retention_s: float,
    stale_after_s: float,
    now: Optional[float] = None,
    lock: Optional[Callable[[Path], object]] = None,
    lease: Optional[Callable[[Path], Optional[object]]] = None,
) -> PruneResult:
    """Delete superseded keys and interrupted writes of the world cache.

    Under the cache's own exclusive ``flock``, taken without waiting (a lane
    holding it means the cache is in use: skip, report ``busy``):

    * per world id, every complete key except the newest whose ``.complete`` is
      older than `retention_s` (the newest is never touched, so a delete-first
      world id with its single key is never pruned), and only while this
      process holds an exclusive non-blocking ``flock`` on the key's lease file
      (``<world_id>/.lease-<key>``, world_cache.key_lease). A lane that reads
      the key after leaving ``.lock`` (gs_game_1_lane.execute's runtime arms)
      holds that lease shared, taken under ``.lock``, until its last read; a
      leased key is kept and reported. The lease file goes with the key;
      readers create it only under ``.lock``, which is held here;
    * per world id, every incomplete entry (no ``.complete``: an interrupted
      prime's ``.incoming-*`` or a killed producer's staging directory) whose
      newest mtime is older than `stale_after_s`. With the exclusive lock held no
      writer is live, and the age bound keeps this safe even if one were.

    ``quarantine/`` is left alone: section 9.2 of the beyond-VRAM ADR lets only a
    prime delete quarantined keys.
    """
    result = PruneResult(str(root))
    if not root.is_dir():
        result.state = "absent"
        return result
    now = time.time() if now is None else now
    take = lock or _try_exclusive_lock
    take_lease = lease or _try_exclusive_lease
    handle = take(root)
    if handle is None:
        result.state = "busy"
        return result
    try:
        for world_dir in sorted(p for p in root.iterdir() if p.is_dir() and not p.is_symlink()):
            if world_dir.name == CACHE_QUARANTINE_DIR or world_dir.name.startswith("."):
                continue
            complete: List[Tuple[float, Path]] = []
            for key in sorted(world_dir.iterdir()):
                if key.is_symlink() or not key.is_dir():
                    continue
                stamp = _complete_mtime(key)
                if stamp is not None and not key.name.startswith("."):
                    complete.append((stamp, key))
                    continue
                try:
                    if now - newest_mtime(key) >= stale_after_s:
                        size = tree_bytes(key)
                        remove_entry(key)
                        result.removed.append((str(key.relative_to(root)), size))
                except OSError as exc:
                    result.errors.append(f"{key}: {exc}")
            complete.sort(key=lambda item: (item[0], item[1].name))
            for index, (stamp, key) in enumerate(complete):
                newest = index == len(complete) - 1
                try:
                    size = tree_bytes(key)
                    name = str(key.relative_to(root))
                    if newest or now - stamp < retention_s:
                        result.kept.append((name, size))
                        continue
                    held = take_lease(key)
                    if held is None:
                        result.leased.append(name)
                        result.kept.append((name, size))
                        continue
                    try:
                        remove_entry(key)
                        result.removed.append((name, size))
                        try:
                            os.unlink(_lease_path(key))
                        except FileNotFoundError:
                            pass
                    finally:
                        _release(held)
                except OSError as exc:
                    result.errors.append(f"{key}: {exc}")
    finally:
        _release(handle)
    return result


def _try_exclusive_lock(root: Path) -> Optional[object]:
    if fcntl is None:
        raise RuntimeError("flock is unavailable on this platform; the cache is not touched unlocked")
    handle = (root / CACHE_LOCK_FILE).open("a+")
    try:
        fcntl.flock(handle.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError as exc:
        handle.close()
        if exc.errno in (errno.EWOULDBLOCK, errno.EAGAIN, errno.EACCES):
            return None
        raise
    return handle


def _lease_path(key: Path) -> Path:
    return key.parent / f"{CACHE_LEASE_PREFIX}{key.name}"


class _NoLease:
    """No lease file: no reader has ever leased the key (readers create it under ``.lock``)."""

    def close(self) -> None:
        pass


def _try_exclusive_lease(key: Path) -> Optional[object]:
    """Exclusive non-blocking flock on the key's lease file; ``None`` while a reader holds it."""
    if fcntl is None:
        raise RuntimeError("flock is unavailable on this platform; the cache is not touched unlocked")
    try:
        handle = _lease_path(key).open("r+")
    except FileNotFoundError:
        return _NoLease()
    try:
        fcntl.flock(handle.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError as exc:
        handle.close()
        if exc.errno in (errno.EWOULDBLOCK, errno.EAGAIN, errno.EACCES):
            return None
        raise
    return handle


def _release(handle: object) -> None:
    close = getattr(handle, "close", None)
    if close is None:
        return
    if fcntl is not None and hasattr(handle, "fileno"):
        try:
            fcntl.flock(handle.fileno(), fcntl.LOCK_UN)  # type: ignore[attr-defined]
        except OSError:
            pass
    close()


# --------------------------------------------------------------------------
# Object cache of the developer builds
# --------------------------------------------------------------------------


@dataclass
class ObjectCacheResult:
    root: str
    state: str = "measured"  # measured | absent | busy | unknown
    before_bytes: int = 0
    removed: int = 0
    removed_bytes: int = 0
    errors: List[str] = field(default_factory=list)


def processes_naming(path: Path, proc: Path = Path("/proc")) -> Optional[List[int]]:
    """Processes with `path` as (the value of) an argument; ``None`` if that cannot be told."""
    found: List[int] = []
    read = 0
    try:
        entries = [entry for entry in proc.iterdir() if entry.name.isdigit()]
    except OSError:
        return None
    for entry in entries:
        try:
            arguments = (entry / "cmdline").read_bytes().split(b"\0")
        except (FileNotFoundError, ProcessLookupError):
            continue  # It has ended.
        except OSError:
            return None
        read += 1
        # One argument can be a whole script (`bash -c "... cache_path=<path> ..."`).
        words = [word for argument in arguments for word in re.split(r"[\s=\"']+", os.fsdecode(argument))]
        if any(word.rstrip("/") == path.as_posix() for word in words):
            found.append(int(entry.name))
    return found if read else None


def prune_object_cache(
    root: Path,
    limit_bytes: int,
    users: Callable[[Path], Optional[List[int]]] = processes_naming,
) -> ObjectCacheResult:
    """Delete the least recently used objects of a SCons cache until it is within its limit.

    The same rule as ``clean_cache`` in ``methods.py``: files of ``<root>/<XX>/``,
    ordered by access time, which SCons sets on every hit. Nothing is deleted while
    a build uses the cache. If one starts just then and an object vanishes under it,
    that is a cache miss and not a failed build: ``FunctionAction.execute`` turns the
    exception of ``CacheRetrieveFunc`` into a result, and ``CacheDir.retrieve`` then
    says "not retrieved" (SCons 4.10.1). An error here never stops the job; the
    preflight decides.
    """
    result = ObjectCacheResult(str(root))
    try:
        absent = root.is_symlink() or not root.is_dir()
    except OSError:
        absent = False  # It is there but cannot be read: reported below.
    if absent:
        result.state = "absent"
        return result
    pids = users(root)
    if pids is None or pids:
        result.state = "busy" if pids else "unknown"
        return result
    objects: List[Tuple[float, int, str]] = []
    try:
        for folder in root.iterdir():
            if not re.fullmatch(r"[0-9A-Fa-f]{2}", folder.name) or folder.is_symlink() or not folder.is_dir():
                continue
            with os.scandir(folder) as entries:
                for entry in entries:
                    if entry.is_file(follow_symlinks=False):
                        info = entry.stat(follow_symlinks=False)
                        objects.append((info.st_atime, info.st_size, entry.path))
    except OSError as exc:
        result.errors.append(f"{root}: {exc}")
        return result
    left = result.before_bytes = sum(size for _, size, _ in objects)
    for _, size, path in sorted(objects):
        if left <= limit_bytes:
            break
        try:
            os.unlink(path)
        except OSError as exc:
            result.errors.append(f"{path}: {exc}")
            continue
        left -= size
        result.removed += 1
        result.removed_bytes += size
    return result


# --------------------------------------------------------------------------
# What holds the space
# --------------------------------------------------------------------------


def _disk_bytes(info: os.stat_result) -> int:
    blocks = getattr(info, "st_blocks", None)
    return info.st_size if blocks is None else blocks * 512


def _folders(path: Path) -> List[Path]:
    return sorted(p for p in path.iterdir() if p.is_dir() and not p.is_symlink())


def _used_bytes(path: Path, over: Callable[[], bool]) -> Optional[int]:
    """Space on disk of everything below `path`, on its own filesystem; ``None`` if time ran out."""
    device = os.lstat(path).st_dev
    total = 0
    todo = [str(path)]
    while todo:
        if over():
            return None
        try:
            with os.scandir(todo.pop()) as entries:
                for entry in entries:
                    try:
                        info = entry.stat(follow_symlinks=False)
                    except FileNotFoundError:
                        continue
                    if not stat.S_ISDIR(info.st_mode):
                        total += _disk_bytes(info)
                    elif os.lstat(entry.path).st_dev == device:
                        todo.append(entry.path)
        except FileNotFoundError:
            continue
    return total


def folder_sizes(root: Path, budget_s: float, clock: Callable[[], float] = time.monotonic) -> List[str]:
    """One line for each folder in `root`, and for two levels of ``_work``. Names of folders only."""
    end = clock() + budget_s

    def over() -> bool:
        return clock() >= end

    def line(path: Path, indent: str) -> str:
        try:
            size = _used_bytes(path, over)
        except OSError as exc:
            return f"{indent}- `{path.name}`: not measured ({exc.strerror})"
        if size is None:
            return f"{indent}- `{path.name}`: not measured (stopped after {budget_s:.0f} s)"
        return f"{indent}- `{path.name}`: {size / GIB:.1f} GiB"

    lines: List[str] = []
    try:
        folders = _folders(root)
        lines += [line(path, "") for path in folders if path.name != "_work"]
        for work in (path for path in folders if path.name == "_work"):
            lines.append("- `_work`, without files that lie directly in its first two levels:")
            for first in _folders(work):
                lines.append(f"  - `{first.name}`")
                lines += [line(second, "    ") for second in _folders(first)]
    except OSError as exc:
        lines.append(f"- not measured any further ({exc.strerror})")
    return lines or ["- no folders"]


def repository_project_names(repo: Path) -> Set[str]:
    names = set(OTHER_PROJECT_NAMES)
    for folder in ("tests", "templates"):
        for project in (repo / folder).rglob("project.godot"):
            match = re.search(r'^config/name="([^"]+)"', project.read_text(encoding="utf-8", errors="replace"), re.M)
            if match:
                names.add(match.group(1))
    return names


def user_data_sizes(
    local: Path, known: Set[str], budget_s: float, clock: Callable[[], float] = time.monotonic
) -> List[str]:
    """What `local` (``~/.local``) holds, one line per project of this repository.

    The job log is public, so folders with any other name are counted, not named.
    """
    end = clock() + budget_s

    def line(name: str, paths: Sequence[Path]) -> str:
        total = 0
        for path in paths:
            try:
                size = _used_bytes(path, lambda: clock() >= end)
            except OSError as exc:
                return f"- {name}: not measured ({exc.strerror})"
            if size is None:
                return f"- {name}: not measured (stopped after {budget_s:.0f} s)"
            total += size
        return f"- {name}: {total / GIB:.2f} GiB"

    projects = local / "share" / "godot" / "app_userdata"
    if not projects.is_dir():
        return [f"- `{projects}`: absent"]
    try:
        folders = _folders(projects)
        beside = [path for parent in (projects.parent, projects.parent.parent, local) for path in _folders(parent)
                  if path not in (projects, projects.parent, projects.parent.parent)]
    except OSError as exc:
        return [f"- not measured ({exc.strerror})"]
    lines = [line(f"`{path.name}`", [path]) for path in folders if path.name in known]
    others = [path for path in folders if path.name not in known]
    lines.append(line(f"{len(others)} folders with other names", others))
    lines.append(line("other folders of `~/.local`", beside))
    return lines


# --------------------------------------------------------------------------
# Preflight
# --------------------------------------------------------------------------


DiskUsage = Callable[[str], Tuple[int, int, int]]


def preflight(
    paths: Sequence[Path], min_free_bytes: int, disk_usage: Optional[DiskUsage] = None
) -> Tuple[bool, List[str]]:
    """`(ok, lines)`: every existing path's filesystem has `min_free_bytes` free.

    A path that does not exist is reported and skipped (the job does not write
    there); a path whose free space cannot be measured fails, because an
    unmeasured disk is not a disk known to have room.
    """
    measure = disk_usage or shutil.disk_usage
    ok = True
    lines: List[str] = []
    measured = 0
    for path in paths:
        if not path.exists():
            lines.append(f"{path}: absent, not measured (nothing is written there)")
            continue
        try:
            total, _used, free = measure(str(path))
        except OSError as exc:
            ok = False
            lines.append(f"{path}: free space could not be measured ({exc}); refusing to start")
            continue
        measured += 1
        verdict = "ok" if free >= min_free_bytes else "TOO LOW"
        if free < min_free_bytes:
            ok = False
        lines.append(
            f"{path}: {free / GIB:.1f} GiB free of {total / GIB:.1f} GiB "
            f"(need {min_free_bytes / GIB:.0f} GiB) {verdict}"
        )
    if measured == 0:
        ok = False
        lines.append("no filesystem was measured; the preflight has no signal and fails")
    return ok, lines


# --------------------------------------------------------------------------
# Reporting
# --------------------------------------------------------------------------


def _summary(lines: Iterable[str]) -> None:
    target = os.environ.get("GITHUB_STEP_SUMMARY")
    text = "\n".join(lines) + "\n"
    print(text, end="")
    if target:
        with open(target, "a", encoding="utf-8") as handle:
            handle.write(text)


def _sweep_lines(result: SweepResult) -> List[str]:
    if result.absent:
        return [f"- `{result.directory}`: absent, nothing swept"]
    lines = [
        f"- `{result.directory}`: removed {len(result.removed)} stale entries "
        f"({result.removed_bytes / GIB:.2f} GiB); kept {result.kept_fresh} recent, "
        f"{result.kept_foreign} owned by another user"
    ]
    for name, size in sorted(result.removed, key=lambda item: -item[1])[:10]:
        lines.append(f"  - removed `{name}` ({size / (1024 ** 2):.1f} MiB)")
    for error in result.errors:
        lines.append(f"  - could not remove: {error}")
        print(f"::warning::runner disk hygiene could not remove {error}")
    return lines


def _prune_lines(result: PruneResult) -> List[str]:
    if result.state == "absent":
        return [f"- world cache `{result.root}`: absent, nothing pruned"]
    if result.state == "busy":
        print(f"::notice::world cache {result.root} is locked by a running lane; not pruned this job")
        return [f"- world cache `{result.root}`: NOT PRUNED, its lock is held by a running lane"]
    lines = [
        f"- world cache `{result.root}`: removed {len(result.removed)} superseded/interrupted "
        f"entries ({result.removed_bytes / GIB:.2f} GiB); kept {len(result.kept)} keys "
        f"({result.kept_bytes / GIB:.2f} GiB)"
    ]
    for name, size in result.removed:
        lines.append(f"  - removed `{name}` ({size / GIB:.2f} GiB)")
    for name in result.leased:
        lines.append(f"  - kept `{name}`: superseded, but a running lane holds its lease")
    for error in result.errors:
        lines.append(f"  - could not remove: {error}")
        print(f"::warning::world cache pruning could not remove {error}")
    return lines


def _object_cache_lines(result: ObjectCacheResult, limit_gib: int) -> List[str]:
    name = f"- object cache `{result.root}`:"
    if result.state == "absent":
        return [f"{name} absent, nothing pruned"]
    if result.state != "measured":
        why = "a running process uses it" if result.state == "busy" else "it cannot be told whether a build uses it"
        print(f"::notice::object cache {result.root} not pruned: {why}")
        return [f"{name} NOT PRUNED, {why}"]
    lines = [
        f"{name} {result.before_bytes / GIB:.2f} GiB, limit {limit_gib} GiB; removed {result.removed} "
        f"least recently used objects ({result.removed_bytes / GIB:.2f} GiB)"
    ]
    if result.errors:
        lines.append(f"  - {len(result.errors)} errors, the first: {result.errors[0]}")
        print(f"::warning::object cache pruning: {len(result.errors)} errors, the first: {result.errors[0]}")
    return lines


# --------------------------------------------------------------------------
# Commands
# --------------------------------------------------------------------------


def _require_linux() -> Optional[str]:
    if not sys.platform.startswith("linux"):
        return f"runner disk hygiene runs on the Linux self-hosted runner only (platform {sys.platform})"
    return None


def _job_tmp() -> Path:
    runner_temp = os.environ.get("RUNNER_TEMP", "").strip()
    if not runner_temp:
        raise RuntimeError("RUNNER_TEMP is not set; there is no job-owned place for TMPDIR")
    job_tmp = Path(runner_temp) / JOB_TMP_NAME
    # `finish` deletes this folder: it must be the job's own, and not a link to another place.
    if not job_tmp.is_absolute() or ".." in job_tmp.parts or job_tmp.is_symlink():
        raise RuntimeError(f"{job_tmp} is not a plain folder in an absolute RUNNER_TEMP; it is neither used nor removed")
    return job_tmp


def _keeps_home_user_data() -> bool:
    # "owner/repository/.github/workflows/name.yml@ref"
    workflow = os.environ.get("GITHUB_WORKFLOW_REF", "").split("@", 1)[0]
    return workflow.rsplit("/", 1)[-1] in HOME_USER_DATA_WORKFLOWS


def cmd_start(args: argparse.Namespace) -> int:
    refusal = _require_linux()
    if refusal:
        print(f"::error::{refusal}")
        return EXIT_FAIL
    job_tmp = _job_tmp()
    github_env = os.environ.get("GITHUB_ENV", "").strip()
    if not github_env:
        print("::error::GITHUB_ENV is not set; TMPDIR cannot be handed to the later steps")
        return EXIT_FAIL
    job_tmp.mkdir(parents=True, exist_ok=True)
    with open(github_env, "a", encoding="utf-8") as handle:
        handle.write(f"TMPDIR={job_tmp}\n")
        user_data = "the one under `HOME`, as before"
        if not _keeps_home_user_data():
            (job_tmp / USER_DATA_NAME).mkdir(exist_ok=True)
            handle.write(f"XDG_DATA_HOME={job_tmp / USER_DATA_NAME}\n")
            user_data = f"`{job_tmp / USER_DATA_NAME}`"

    stale_s = STALE_AFTER_MINUTES * 60
    lines = ["### Runner disk hygiene (start)", "", f"- `TMPDIR` for the later steps: `{job_tmp}`",
             f"- user data folder of Godot (`XDG_DATA_HOME`): {user_data}"]
    lines += _sweep_lines(sweep_stale(args.tmp, TMP_SWEEP_PATTERN, stale_s))
    lines += _sweep_lines(sweep_stale(args.runner_root, RUNNER_ROOT_SWEEP_PATTERN, stale_s))
    lines += _prune_lines(
        prune_world_cache(args.world_cache, WORLD_KEY_RETENTION_DAYS * 86400, stale_s)
    )
    lines += _object_cache_lines(
        prune_object_cache(args.runner_root / OBJECT_CACHE_NAME, OBJECT_CACHE_LIMIT_GIB * GIB), OBJECT_CACHE_LIMIT_GIB
    )

    paths = [Path(os.environ.get("GITHUB_WORKSPACE", ".")), job_tmp, args.tmp, args.runner_root]
    ok, measured = preflight(paths, MIN_FREE_GIB * GIB)
    lines.append("")
    lines.append(f"Disk preflight (at least {MIN_FREE_GIB} GiB free on every filesystem the job writes to):")
    lines += [f"- {line}" for line in measured]
    if args.runner_root.is_dir() and not preflight([args.runner_root], REPORT_BELOW_GIB * GIB)[0]:
        lines += ["", f"Not {REPORT_BELOW_GIB} GiB free. Folders in `{args.runner_root}`:"]
        lines += folder_sizes(args.runner_root, REPORT_BUDGET_S)
    home = os.environ.get("HOME", "").strip()
    lines += ["", "User data of Godot projects under `HOME` (nothing here is deleted):"]
    lines += user_data_sizes(
        Path(home) / ".local", repository_project_names(Path(__file__).resolve().parents[2]), USER_DATA_BUDGET_S
    ) if home else ["- not measured (HOME is not set)"]
    _summary(lines)
    if not ok:
        print(
            f"::error::DISK PREFLIGHT FAILED: less than {MIN_FREE_GIB} GiB free on a filesystem this "
            "job writes to (see the lines above). The job stops before building; free space on the "
            "runner (stale /tmp entries, the world cache, the SCons caches) and re-run."
        )
        return EXIT_FAIL
    return EXIT_OK


def cmd_finish(args: argparse.Namespace) -> int:
    refusal = _require_linux()
    if refusal:
        print(f"::error::{refusal}")
        return EXIT_FAIL
    job_tmp = _job_tmp()
    lines = ["### Runner disk hygiene (finish)", ""]
    code = EXIT_OK
    if job_tmp.exists():
        size = tree_bytes(job_tmp)
        user_data = job_tmp / USER_DATA_NAME
        if user_data.is_dir() and not user_data.is_symlink():
            lines.append(f"- user data of this job: {tree_bytes(user_data) / GIB:.2f} GiB")
        try:
            remove_entry(job_tmp)
            lines.append(f"- removed job TMPDIR `{job_tmp}` ({size / GIB:.2f} GiB)")
        except OSError as exc:
            lines.append(f"- could NOT remove job TMPDIR `{job_tmp}`: {exc}")
            print(f"::error::could not remove the job TMPDIR {job_tmp}: {exc}")
            code = EXIT_FAIL
    else:
        lines.append(f"- job TMPDIR `{job_tmp}` absent (the start step did not run or it was removed)")
    lines += _sweep_lines(sweep_stale(args.tmp, TMP_SWEEP_PATTERN, STALE_AFTER_MINUTES * 60))
    _summary(lines)
    return code


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n", 1)[0])
    sub = parser.add_subparsers(dest="command", required=True)
    for name in ("start", "finish"):
        command = sub.add_parser(name)
        command.add_argument("--tmp", type=Path, default=DEFAULT_TMP, help=argparse.SUPPRESS)
        command.add_argument("--runner-root", type=Path, default=DEFAULT_RUNNER_ROOT, help=argparse.SUPPRESS)
        command.add_argument("--world-cache", type=Path, default=DEFAULT_WORLD_CACHE, help=argparse.SUPPRESS)
    args = parser.parse_args(argv)
    try:
        return cmd_start(args) if args.command == "start" else cmd_finish(args)
    except RuntimeError as exc:
        print(f"::error::{exc}")
        return EXIT_FAIL


if __name__ == "__main__":
    sys.exit(main())
