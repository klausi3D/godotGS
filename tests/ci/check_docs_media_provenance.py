#!/usr/bin/env python3
"""Guard: every published docs medium is real, exists, and says where it came from.

## The failure this guards against

The docs site embedded ``docs/assets/videos/gaussian-demo.{mp4,webm}`` as "Example: Video" for eight
months. The clip was a 2 s, 640x360 test pattern of 16,912 bytes; nothing checked what it was. The
README hero video had no recorded scene, build or licence at all, and a docs page kept showing a
"Painterly on" screenshot after painterly was refused. Media go stale or arrive without provenance
silently, because nothing ties a picture to the record of how it was made.

## The rule

For every file under ``docs/assets/images/``, ``docs/assets/media/`` and ``docs/assets/videos/``:

1. a sidecar ``<file>.provenance.json`` exists and passes ``scripts/media/provenance.py``
   ``validate_manifest``: schema, file name, a ``sha256`` equal to the committed content, kind,
   status, subject, capture date and build, a known source class, and ``owner_approval`` for this item
   when the class is ``cc_by_public`` or ``private`` (``cc_by_public`` also needs its licence), and no
   local path or session link anywhere in it;
2. the file is larger than the placeholder floor for its type (``MEDIA_MIN_BYTES``);
3. every sidecar has its medium (an orphaned sidecar is a stale claim).

And every reference to ``assets/{images,media,videos}/...`` in the published docs pages
(``docs/**/*.md`` minus what ``scripts/stage_public_docs.py`` excludes from the site, read from that
module rather than copied; a page that cannot be read is a violation), the theme overrides (``overrides/**/*.html``) and
``README.md`` must name a file that exists. References inside fenced code blocks are examples, not
embeds, and are skipped.

The set of media is derived from the tree, never listed here. Git LFS pointers (a checkout without LFS
objects) are read through: their ``oid`` is the content's sha256 and their ``size`` its size.

## Exit status

0 every check passed; 1 at least one violation (all are printed); 2 nothing to check (no media root or
no medium at all). Finding nothing is not a pass.
"""
from __future__ import annotations

import argparse
import importlib.util
import re
import sys
from pathlib import Path
from typing import Dict, List, Tuple

ROOT = Path(__file__).resolve().parents[2]
PROVENANCE_MODULE = ROOT / "scripts" / "media" / "provenance.py"
STAGE_MODULE = ROOT / "scripts" / "stage_public_docs.py"

MEDIA_DIRS = ("images", "media", "videos")
REFERENCE_PATTERN = re.compile(
    r"assets/(?P<dir>images|media|videos)/(?P<rest>[^\s\"'()\[\]<>{}|\\]+\.[A-Za-z0-9]+)"
)
FENCE_PATTERN = re.compile(r"^\s{0,3}(`{3,}|~{3,})")


def _load_provenance(path: Path = PROVENANCE_MODULE):
    if not path.is_file():
        raise SystemExit(f"missing provenance rules module: {path}")
    spec = importlib.util.spec_from_file_location("gs_media_provenance", path)
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


def _publish_exclusions():
    """The site's own exclusion rule (scripts/stage_public_docs.py), never a copy of its list."""
    if not STAGE_MODULE.is_file():
        raise SystemExit(f"missing docs staging module: {STAGE_MODULE}")
    spec = importlib.util.spec_from_file_location("gs_stage_public_docs", STAGE_MODULE)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return lambda rel: module.should_exclude(rel, module.DEFAULT_EXCLUSIONS)


def _media_files(root: Path, prov) -> Tuple[List[Path], List[Path]]:
    media: List[Path] = []
    manifests: List[Path] = []
    for name in MEDIA_DIRS:
        base = root / "docs" / "assets" / name
        if not base.is_dir():
            continue
        for path in sorted(base.rglob("*")):
            if not path.is_file():
                continue
            if path.name.endswith(prov.MANIFEST_SUFFIX):
                manifests.append(path)
            else:
                media.append(path)
    return media, manifests


def _strip_fences(text: str) -> str:
    kept: List[str] = []
    fence = None
    for line in text.splitlines():
        match = FENCE_PATTERN.match(line)
        if fence is None and match:
            fence = match.group(1)[0] * 3
            continue
        if fence is not None:
            if line.strip().startswith(fence):
                fence = None
            continue
        kept.append(line)
    return "\n".join(kept)


def _reference_sources(root: Path, excluded) -> List[Path]:
    sources: List[Path] = []
    docs = root / "docs"
    if docs.is_dir():
        for path in sorted(docs.rglob("*.md")):
            if excluded(path.relative_to(docs)):
                continue
            sources.append(path)
    overrides = root / "overrides"
    if overrides.is_dir():
        sources.extend(sorted(overrides.rglob("*.html")))
    readme = root / "README.md"
    if readme.is_file():
        sources.append(readme)
    return sources


def _references(root: Path, excluded, problems: List[str]) -> Dict[str, List[str]]:
    found: Dict[str, List[str]] = {}
    for source in _reference_sources(root, excluded):
        try:
            text = source.read_text(encoding="utf-8")
        except (OSError, UnicodeDecodeError) as exc:
            # An unread page is an incomplete scan, never a clean one.
            problems.append(f"{source.relative_to(root).as_posix()}: cannot be read as UTF-8, so its media references were not checked ({exc})")
            continue
        if source.suffix == ".md":
            text = _strip_fences(text)
        for match in REFERENCE_PATTERN.finditer(text):
            target = f"docs/assets/{match.group('dir')}/{match.group('rest')}"
            found.setdefault(target, []).append(source.relative_to(root).as_posix())
    return found


def check(root: Path, prov=None, excluded=None) -> Tuple[int, List[str]]:
    prov = prov or _load_provenance()
    excluded = excluded or _publish_exclusions()
    media, manifests = _media_files(root, prov)
    if not media:
        return 2, ["docs media provenance: no medium found under docs/assets/{images,media,videos}; nothing was checked"]
    problems: List[str] = []
    media_set = {path.resolve() for path in media}
    for path in media:
        rel = path.relative_to(root).as_posix()
        identity = prov.content_identity(path)
        reason = prov.placeholder_reason(path, identity["size"])
        if reason:
            problems.append(f"{rel}: {reason}")
        sidecar = path.with_name(path.name + prov.MANIFEST_SUFFIX)
        if not sidecar.is_file():
            problems.append(f"{rel}: no provenance manifest ({sidecar.name})")
            continue
        try:
            manifest = prov.load_manifest(sidecar)
        except prov.ProvenanceError as exc:
            problems.append(f"{rel}: {exc}")
            continue
        problems.extend(prov.validate_manifest(manifest, path.name, identity, sidecar.relative_to(root).as_posix()))
    for sidecar in manifests:
        medium = sidecar.with_name(sidecar.name[: -len(prov.MANIFEST_SUFFIX)])
        if medium.resolve() not in media_set:
            problems.append(f"{sidecar.relative_to(root).as_posix()}: orphaned manifest; {medium.name} does not exist")
    references = _references(root, excluded, problems)
    for target, pages in sorted(references.items()):
        if not (root / target).is_file():
            problems.append(f"{target}: embedded by {', '.join(sorted(set(pages)))} but does not exist")
    summary = (f"docs media provenance: {len(media)} media, {len(manifests)} manifests, "
               f"{len(references)} embedded paths checked")
    if problems:
        return 1, problems + [summary + f", {len(problems)} violation(s)"]
    return 0, [summary + ", all valid"]


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--root", type=Path, default=ROOT, help="repository root to check (default: this checkout)")
    args = parser.parse_args(argv)
    code, lines = check(args.root.resolve())
    stream = sys.stdout if code == 0 else sys.stderr
    for line in lines:
        print(line, file=stream)
    return code


if __name__ == "__main__":
    sys.exit(main())
