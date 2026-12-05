#!/usr/bin/env python3
"""Provenance rules for published media (docs images, clips, diagrams). Standard library only.

One module, two users: ``scripts/media/make_media.py`` checks an item's sources before it records
anything, and ``tests/ci/check_docs_media_provenance.py`` checks every committed medium and its
``<file>.provenance.json`` sidecar. Both read the rules from here, so a capture the tool accepts is a
capture the guard accepts.

Source classes (fail closed):

- ``synthetic``: procedural or hand-authored content. No approval needed.
- ``cc_by_public``: a published third-party work under an open licence. Needs ``license`` (name, url,
  credit) **and** ``owner_approval`` for this item.
- ``private``: anything else, including every real scan. Needs ``owner_approval`` for this item.

A source path under a real-scan root (``Z:/GS-Aufnahmen``, ``Z:/realdata``, ``/srv/gs-testdaten``) is
refused unless the item carries ``owner_approval``. An unknown class, a missing field or an approval
for a different item is a refusal, never a default.
"""
from __future__ import annotations

import datetime as _dt
import hashlib
import json
import re
from pathlib import Path, PureWindowsPath
from typing import Iterable, List, Optional

MANIFEST_SCHEMA = "godotgs.media_provenance.v1"
MANIFEST_SUFFIX = ".provenance.json"
SOURCE_CLASSES = ("synthetic", "cc_by_public", "private")
APPROVAL_REQUIRED = ("cc_by_public", "private")
STATUSES = ("current", "historical")
KINDS = ("image", "video", "diagram")

# Roots whose content is a real scan. Compared case-insensitively on normalised forward-slash paths.
REAL_SCAN_ROOTS = ("z:/gs-aufnahmen", "z:/realdata", "/srv/gs-testdaten")

# Text that must never appear in a committed manifest: local absolute paths and session links.
_FORBIDDEN_TEXT = (
    (re.compile(r"(?<![A-Za-z])[A-Za-z]:[\\/]"), "a local Windows path"),
    (re.compile(r"(?:^|[\s\"'(])/(?:srv|home|tmp|mnt|Users|var)/"), "a local POSIX path"),
    (re.compile(r"claude\.ai", re.IGNORECASE), "a claude.ai link"),
    (re.compile(r"\bsession_[0-9A-Za-z]{8,}"), "a session id"),
)

# Media extensions and the smallest size that is not a placeholder. The 2 s, 640x360 test clip the docs
# once embedded as "Example: Video" was 16,912 bytes (MP4) and 42,077 bytes (WebM); a real clip of the
# kind the docs publish is far larger. Raster stills below 1 KiB and SVGs below 200 bytes carry no image.
MEDIA_MIN_BYTES = {
    ".mp4": 64 * 1024,
    ".webm": 64 * 1024,
    ".gif": 4 * 1024,
    ".webp": 1024,
    ".png": 1024,
    ".jpg": 1024,
    ".jpeg": 1024,
    ".avif": 1024,
    ".svg": 200,
}
VIDEO_EXTENSIONS = (".mp4", ".webm")

_LFS_POINTER = re.compile(
    r"\Aversion https://git-lfs\.github\.com/spec/v1\r?\noid sha256:(?P<oid>[0-9a-f]{64})\r?\nsize (?P<size>[0-9]+)\r?\n?\Z"
)
_DATE = re.compile(r"\A[0-9]{4}-[0-9]{2}-[0-9]{2}\Z")
_SHA256 = re.compile(r"\A[0-9a-f]{64}\Z")


class ProvenanceError(ValueError):
    """A source or manifest that may not be published."""


def normalise_path(path: str) -> str:
    text = str(path).replace("\\", "/")
    return re.sub(r"/+", "/", text).rstrip("/").lower()


def is_real_scan_path(path: str) -> bool:
    norm = normalise_path(path)
    return any(norm == root or norm.startswith(root + "/") for root in REAL_SCAN_ROOTS)


def _check_date(value, where: str) -> None:
    if not isinstance(value, str) or not _DATE.match(value):
        raise ProvenanceError(f"{where} must be a date YYYY-MM-DD, got {value!r}")
    try:
        _dt.date.fromisoformat(value)
    except ValueError as exc:
        raise ProvenanceError(f"{where} is not a calendar date: {value!r}") from exc


def check_approval(approval, item, where: str) -> None:
    """``owner_approval`` must be {date, item, by} and name this item (``item`` may be a set of names:
    a published file carries the approval of the plan item that made it)."""
    if not isinstance(approval, dict):
        raise ProvenanceError(f"{where}: owner_approval is missing; this source class needs the owner's approval per item")
    for key in ("date", "item", "by"):
        if not isinstance(approval.get(key), str) or not approval[key].strip():
            raise ProvenanceError(f"{where}: owner_approval.{key} is missing or empty")
    _check_date(approval["date"], f"{where}: owner_approval.date")
    names = {item} if isinstance(item, str) else set(item)
    if approval["item"] not in names:
        shown = " or ".join(sorted(repr(n) for n in names))
        raise ProvenanceError(f"{where}: owner_approval is for {approval['item']!r}, not for {shown}")


def check_license(license_info, where: str) -> None:
    if not isinstance(license_info, dict):
        raise ProvenanceError(f"{where}: cc_by_public needs a license block (name, url, credit)")
    for key in ("name", "url", "credit"):
        if not isinstance(license_info.get(key), str) or not license_info[key].strip():
            raise ProvenanceError(f"{where}: license.{key} is missing or empty")
    if not license_info["url"].startswith("https://"):
        raise ProvenanceError(f"{where}: license.url must be an https URL")


def check_source(source_class, item, approval, license_info, paths: Iterable[str], where: str) -> None:
    """The admission rule for one item's sources. Raises ProvenanceError; returns None when admitted."""
    if source_class not in SOURCE_CLASSES:
        raise ProvenanceError(f"{where}: unknown source class {source_class!r}; expected one of {', '.join(SOURCE_CLASSES)}")
    real = [p for p in paths if is_real_scan_path(p)]
    if real and approval is None:
        raise ProvenanceError(f"{where}: {real[0]} is under a real-scan root; refused without owner_approval for {item!r}")
    if real and source_class == "synthetic":
        raise ProvenanceError(f"{where}: {real[0]} is a real scan but the item claims class 'synthetic'")
    if source_class in APPROVAL_REQUIRED:
        check_approval(approval, item, where)
    elif approval is not None:
        check_approval(approval, item, where)
    if source_class == "cc_by_public":
        check_license(license_info, where)


def scan_forbidden_text(value, where: str) -> None:
    """Refuse local paths and session links anywhere in a manifest (keys and values)."""
    stack = [(value, where)]
    while stack:
        current, at = stack.pop()
        if isinstance(current, dict):
            for key, child in current.items():
                stack.append((key, f"{at}.<key>"))
                stack.append((child, f"{at}.{key}"))
        elif isinstance(current, list):
            stack.extend((child, f"{at}[{i}]") for i, child in enumerate(current))
        elif isinstance(current, str):
            for pattern, what in _FORBIDDEN_TEXT:
                if pattern.search(current):
                    raise ProvenanceError(f"{at} contains {what}: {current!r}")


def lfs_pointer(path: Path) -> Optional[dict]:
    """The pointer's oid and size when ``path`` is an unsmudged Git LFS pointer, else None."""
    try:
        if path.stat().st_size > 1024:
            return None
        text = path.read_bytes().decode("ascii")
    except (OSError, UnicodeDecodeError):
        return None
    match = _LFS_POINTER.match(text)
    if not match:
        return None
    return {"oid": match.group("oid"), "size": int(match.group("size"))}


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for block in iter(lambda: handle.read(1 << 20), b""):
            digest.update(block)
    return digest.hexdigest()


def content_identity(path: Path) -> dict:
    """sha256 and size of the content, read through an LFS pointer when the checkout has no LFS objects."""
    pointer = lfs_pointer(path)
    if pointer is not None:
        return {"sha256": pointer["oid"], "size": pointer["size"], "lfs_pointer": True}
    return {"sha256": sha256_file(path), "size": path.stat().st_size, "lfs_pointer": False}


def placeholder_reason(path: Path, size: int) -> Optional[str]:
    ext = path.suffix.lower()
    floor = MEDIA_MIN_BYTES.get(ext)
    if floor is None:
        return f"{ext or 'no extension'} is not a known media type"
    if size < floor:
        return f"{size} bytes is below the {floor}-byte floor for {ext}: a placeholder, not a medium"
    return None


def validate_manifest(manifest, media_name: str, identity: dict, where: str) -> List[str]:
    """Every problem with one sidecar manifest, as messages (empty when it is valid)."""
    problems: List[str] = []

    def bad(message: str) -> None:
        problems.append(f"{where}: {message}")

    if not isinstance(manifest, dict):
        return [f"{where}: the manifest is not a JSON object"]
    if manifest.get("schema") != MANIFEST_SCHEMA:
        bad(f"schema must be {MANIFEST_SCHEMA!r}, got {manifest.get('schema')!r}")
    if manifest.get("file") != media_name:
        bad(f"file must name the medium {media_name!r}, got {manifest.get('file')!r}")
    sha = manifest.get("sha256")
    if not isinstance(sha, str) or not _SHA256.match(sha):
        bad("sha256 must be 64 lowercase hex digits")
    elif sha != identity["sha256"]:
        bad(f"sha256 {sha} does not match the committed medium ({identity['sha256']})")
    if manifest.get("kind") not in KINDS:
        bad(f"kind must be one of {', '.join(KINDS)}, got {manifest.get('kind')!r}")
    if manifest.get("status") not in STATUSES:
        bad(f"status must be one of {', '.join(STATUSES)}, got {manifest.get('status')!r}")
    if not isinstance(manifest.get("subject"), str) or not manifest["subject"].strip():
        bad("subject (what the medium shows) is missing")
    capture = manifest.get("capture")
    if not isinstance(capture, dict):
        bad("capture block is missing")
    else:
        try:
            _check_date(capture.get("date"), "capture.date")
        except ProvenanceError as exc:
            bad(str(exc))
        if not isinstance(capture.get("build"), str) or not capture["build"].strip():
            bad("capture.build (the build or tool that made it) is missing")
    try:
        # The approval names the file, or the plan item recorded in "item" that produced it (make_media.py).
        names = {media_name} | ({manifest["item"]} if isinstance(manifest.get("item"), str) else set())
        check_source(manifest.get("source_class"), names, manifest.get("owner_approval"),
                     manifest.get("license"), _declared_paths(manifest), where)
    except ProvenanceError as exc:
        problems.append(str(exc))
    try:
        scan_forbidden_text(manifest, where)
    except ProvenanceError as exc:
        problems.append(str(exc))
    return problems


def _declared_paths(manifest: dict) -> List[str]:
    sources = manifest.get("sources")
    if sources is None:
        return []
    if not isinstance(sources, list):
        return ["<sources is not a list>"]
    return [str(s) for s in sources]


def load_manifest(path: Path):
    try:
        return json.loads(path.read_text(encoding="utf-8"))
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise ProvenanceError(f"{path.name}: unreadable manifest ({exc})") from exc


def windows_drive(path: str) -> str:
    return PureWindowsPath(str(path)).drive.upper()
