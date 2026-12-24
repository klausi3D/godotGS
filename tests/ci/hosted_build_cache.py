#!/usr/bin/env python3
"""SCons object cache of the GitHub-hosted editor build.

`build_cache.yml` fills the cache from master; `baseline_qa.yml` cpu-tests only reads it.
A cache problem never fails a build: without an entry everything is compiled. What must not
happen again is that nobody notices, so `report` writes the hit rate to the job summary
(on 2026-12-23 four of ten pull-request runs compiled all 3047 files).

    hosted_build_cache.py key             # GITHUB_OUTPUT: prefix=...
    hosted_build_cache.py mark            # before the build: age every cached object
    hosted_build_cache.py report --log build.log [--matched-key KEY]
                                          # GITHUB_OUTPUT: save=true|false
    hosted_build_cache.py prune           # after the build: drop objects it did not use

SCons decides by content signature whether an object fits. The signature covers the sources,
the repository's own headers, the command line and the compiler binary. It does NOT cover
the headers under `thirdparty/`: SConstruct passes those directories as CPPEXTPATH, which
SCons neither scans nor signs. The workflows make up for that by passing the git tree of
`thirdparty/` as an unused define. The key names the tree as well, only to save a download:
after a change there an older entry can only miss. System headers are not covered either; the key
names the runner image and the g++ version, but a header patched within one image goes
unnoticed.

The key also names the SCons version and the build arguments, so that an entry that can only
miss is not downloaded. After an image or `thirdparty/` change there is no entry under the
new key until the next `build_cache.yml` run (every merge of code, and daily).
"""

from __future__ import annotations

import argparse
import hashlib
import os
import re
import subprocess
import sys
from pathlib import Path
from typing import List, Optional, Tuple

CACHE_DIR = Path(".scons_cache")
KEY_NAMESPACE = "gs-hosted-editor"
#: Below this share of reused objects the report warns.
LOW_HIT_RATE = 0.5
#: Saving is a 1.2 GB upload; a build that compiled fewer files adds nothing worth it.
SAVE_FROM_COMPILED = 25
_ANSI = re.compile(r"\x1b\[[0-9;]*m")
_AGED = 1  # seconds after the epoch; SCons sets the current time on every object it reuses


def _version(command: List[str], pattern: str) -> str:
    text = subprocess.run(command, capture_output=True, text=True, check=True).stdout
    match = re.search(pattern, text)
    if match is None:
        raise SystemExit(f"::error::{' '.join(command)}: no version in {text[:200]!r}")
    return match.group(1)


def key_prefix(image: str, gcc: str, scons: str, arguments: str, thirdparty_tree: str) -> str:
    flags = " ".join(arguments.split())
    digest = hashlib.sha256(f"{flags}\n{thirdparty_tree}".encode("utf-8")).hexdigest()[:10]
    return f"{KEY_NAMESPACE}-{image}-gcc{gcc}-scons{scons}-{digest}-"


def _output(name: str, value: str) -> None:
    print(f"{name}={value}")
    target = os.environ.get("GITHUB_OUTPUT")
    if target:
        with open(target, "a", encoding="utf-8") as handle:
            handle.write(f"{name}={value}\n")


def count_objects(log: str) -> Tuple[int, int]:
    """(objects taken from the cache, files compiled) of one SCons log."""
    reused = compiled = 0
    for line in log.splitlines():
        text = _ANSI.sub("", line)
        if text.startswith("Retrieved `"):
            reused += 1
        elif text.startswith("Compiling "):
            compiled += 1
    return reused, compiled


def report_lines(reused: int, compiled: int, matched_key: str) -> Tuple[List[str], Optional[str]]:
    """(summary lines, warning or None)."""
    entry = f"`{matched_key}`" if matched_key else "**none found**"
    lines = ["### Build cache", "", f"- Cache entry: {entry}"]
    total = reused + compiled
    if total == 0:
        lines.append("- Hit rate: **not measured** (no object line in the build log)")
        return lines, "Build cache: hit rate not measured, the build log names no object."
    rate = reused / total
    lines.append(f"- Hit rate: **{rate:.0%}** ({reused} of {total} objects reused, {compiled} compiled)")
    if not matched_key:
        return lines, f"Build cache: no entry found, {compiled} files compiled. See build_cache.yml."
    if rate < LOW_HIT_RATE:
        return lines, f"Build cache: only {rate:.0%} reused, {compiled} files compiled. See build_cache.yml."
    return lines, None


def _objects(root: Path) -> List[Path]:
    # <cache>/<two hex digits>/<signature>; `config` and CACHEDIR.TAG lie in the root.
    return [path for path in root.glob("??/*") if path.is_file()]


def mark(root: Path) -> int:
    objects = _objects(root)
    for path in objects:
        os.utime(path, (_AGED, _AGED))
    return len(objects)


def prune(root: Path) -> Tuple[int, int]:
    """Delete objects the build neither reused nor wrote. Returns (kept, removed)."""
    objects = _objects(root)
    unused = [path for path in objects if path.stat().st_mtime <= _AGED]
    if len(unused) * 2 > len(objects):
        # Then the marks say more about SCons than about the objects. Keep everything.
        print(f"::warning::Build cache: {len(unused)} of {len(objects)} objects look unused; nothing removed.")
        return len(objects), 0
    for path in unused:
        path.unlink()
    return len(objects) - len(unused), len(unused)


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="command", required=True)
    sub.add_parser("key")
    sub.add_parser("mark")
    sub.add_parser("prune")
    report = sub.add_parser("report")
    report.add_argument("--log", required=True)
    report.add_argument("--matched-key", default="")
    args = parser.parse_args(argv)

    if args.command == "key":
        arguments = os.environ.get("HOSTED_SCONS_ARGS", "")
        if not arguments:
            raise SystemExit("::error::HOSTED_SCONS_ARGS is not set")
        print(f"runner image {os.environ.get('ImageOS', '?')} {os.environ.get('ImageVersion', '?')}")
        _output("prefix", key_prefix(
            os.environ.get("ImageOS", "unknown"),
            _version(["g++", "-dumpfullversion"], r"([\d.]+)"),
            _version(["scons", "--version"], r"SCons: v(\d+\.\d+\.\d+)"),
            arguments,
            _version(["git", "rev-parse", "HEAD:thirdparty"], r"^([0-9a-f]{40,64})$"),
        ))
    elif args.command == "mark":
        print(f"{mark(CACHE_DIR)} cached objects marked")
    elif args.command == "prune":
        kept, removed = prune(CACHE_DIR)
        print(f"{kept} cached objects kept, {removed} removed")
    else:
        try:
            log = Path(args.log).read_text(encoding="utf-8", errors="replace")
        except OSError:
            log = ""
        reused, compiled = count_objects(log)
        lines, warning = report_lines(reused, compiled, args.matched_key)
        print("\n".join(lines))
        if warning:
            print(f"::warning title=Build cache::{warning}")
        summary = os.environ.get("GITHUB_STEP_SUMMARY")
        if summary:
            with open(summary, "a", encoding="utf-8") as handle:
                handle.write("\n".join(lines) + "\n")
        _output("save", "true" if compiled >= SAVE_FROM_COMPILED or (compiled and not args.matched_key) else "false")
    return 0


if __name__ == "__main__":
    sys.exit(main())
