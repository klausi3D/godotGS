#!/usr/bin/env python3
"""Discrimination cases for tests/ci/check_docs_media_provenance.py. No GPU, no engine, stdlib only.

Each case builds a small repository tree in a temp dir: one valid medium with a valid manifest, then one
defect. The guard must turn red for every defect and stay green for the valid tree and for the cases it
must ignore (a reference inside a fenced code block). The last cases run the guard on this checkout.

The media are constructed bytes: the guard only hashes and sizes them. The manifests are constructed
too, which is correct here: the manifest format is defined by scripts/media/provenance.py itself, not by
an outside producer.

GS_MEDIA_PROVENANCE_GUARD_UNDER_TEST (test-only) points the suite at another copy of the guard, so a
mutated copy can be shown to turn it red without editing the guard in place.
"""
from __future__ import annotations

import hashlib
import importlib.util
import json
import os
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
GUARD = Path(os.environ.get("GS_MEDIA_PROVENANCE_GUARD_UNDER_TEST") or ROOT / "tests" / "ci" / "check_docs_media_provenance.py")
RUNNER = ROOT / "tests" / "ci" / "run_module_tests.py"


def _load(path: Path, name: str):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


guard = _load(GUARD, "gs_docs_media_provenance_guard_under_test")
prov = guard._load_provenance()

IMAGE = b"RIFF" + bytes(range(256)) * 8  # 2,052 bytes: above the 1 KiB still-image floor
VIDEO = b"\x00\x00\x00\x18ftypisom" + bytes(70 * 1024)  # 71,692 bytes: above the 64 KiB video floor
PLACEHOLDER_VIDEO = b"\x00\x00\x00\x18ftypisom" + bytes(16900)  # the 16,912-byte test clip of A5


def manifest_for(name: str, data: bytes, **overrides) -> dict:
    manifest = {
        "schema": prov.MANIFEST_SCHEMA,
        "file": name,
        "sha256": hashlib.sha256(data).hexdigest(),
        "kind": "video" if name.endswith((".mp4", ".webm")) else "image",
        "status": "current",
        "subject": "a synthetic test medium",
        "source_class": "synthetic",
        "capture": {"date": "2026-12-05", "build": "test build"},
    }
    manifest.update(overrides)
    return manifest


class TreeCase(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory(prefix="gs_media_guard_")
        self.root = Path(self._tmp.name)
        (self.root / "docs" / "assets" / "images").mkdir(parents=True)
        (self.root / "docs" / "assets" / "videos").mkdir(parents=True)
        self.page = self.root / "docs" / "page.md"
        self.add("images/shot.webp", IMAGE)
        self.page.write_text("![shot](assets/images/shot.webp)\n", encoding="utf-8")

    def tearDown(self):
        self._tmp.cleanup()

    def add(self, rel: str, data: bytes, manifest: dict | None = None, write_manifest: bool = True) -> Path:
        path = self.root / "docs" / "assets" / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
        if write_manifest:
            value = manifest if manifest is not None else manifest_for(path.name, data)
            path.with_name(path.name + prov.MANIFEST_SUFFIX).write_text(json.dumps(value), encoding="utf-8")
        return path

    def run_guard(self):
        return guard.check(self.root, prov)

    def assertRed(self, needle: str):
        code, lines = self.run_guard()
        self.assertEqual(code, 1, "\n".join(lines))
        self.assertTrue(any(needle in line for line in lines), f"expected {needle!r} in:\n" + "\n".join(lines))

    def assertGreen(self):
        code, lines = self.run_guard()
        self.assertEqual(code, 0, "\n".join(lines))


class ValidTree(TreeCase):
    def test_valid_tree_passes(self):
        self.assertGreen()

    def test_valid_video_passes(self):
        self.add("videos/clip.mp4", VIDEO)
        self.assertGreen()

    def test_reference_in_code_fence_is_not_an_embed(self):
        self.page.write_text("```html\n<source src=\"../assets/videos/missing.webm\">\n```\n", encoding="utf-8")
        self.assertGreen()

    def test_pages_the_site_does_not_publish_are_skipped(self):
        # The exclusions come from scripts/stage_public_docs.py (Codex, PR #1625), e.g. "**/archive".
        for rel in ("nested/archive/old.md", "reports/audit.md", "agent_memory/note.md"):
            path = self.root / "docs" / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text("![gone](assets/images/gone.webp)\n", encoding="utf-8")
        self.assertGreen()

    def test_approved_cc_by_passes(self):
        manifest = manifest_for("shot.webp", IMAGE, source_class="cc_by_public",
                                license={"name": "CC BY 4.0", "url": "https://creativecommons.org/licenses/by/4.0/", "credit": "someone"},
                                owner_approval={"date": "2026-12-05", "item": "shot.webp", "by": "owner"})
        self.add("images/shot.webp", IMAGE, manifest)
        self.assertGreen()


class Defects(TreeCase):
    def test_missing_manifest_is_red(self):
        self.add("images/other.webp", IMAGE, write_manifest=False)
        self.assertRed("no provenance manifest")

    def test_orphaned_manifest_is_red(self):
        path = self.add("images/gone.webp", IMAGE)
        path.unlink()
        self.assertRed("orphaned manifest")

    def test_placeholder_video_is_red(self):
        self.add("videos/gaussian-demo.mp4", PLACEHOLDER_VIDEO)
        self.assertRed("a placeholder, not a medium")

    def test_placeholder_behind_lfs_pointer_is_red(self):
        oid = hashlib.sha256(PLACEHOLDER_VIDEO).hexdigest()
        pointer = f"version https://git-lfs.github.com/spec/v1\noid sha256:{oid}\nsize {len(PLACEHOLDER_VIDEO)}\n".encode()
        self.add("videos/demo.webm", pointer, manifest_for("demo.webm", PLACEHOLDER_VIDEO))
        self.assertRed("a placeholder, not a medium")

    def test_lfs_pointer_of_real_clip_is_read_through(self):
        oid = hashlib.sha256(VIDEO).hexdigest()
        pointer = f"version https://git-lfs.github.com/spec/v1\noid sha256:{oid}\nsize {len(VIDEO)}\n".encode()
        self.add("videos/clip.webm", pointer, manifest_for("clip.webm", VIDEO))
        self.assertGreen()

    def test_sha_mismatch_is_red(self):
        self.add("images/shot.webp", IMAGE, manifest_for("shot.webp", IMAGE + b"x"))
        self.assertRed("does not match the committed medium")

    def test_private_without_approval_is_red(self):
        self.add("images/shot.webp", IMAGE, manifest_for("shot.webp", IMAGE, source_class="private"))
        self.assertRed("owner_approval is missing")

    def test_cc_by_without_approval_is_red(self):
        manifest = manifest_for("shot.webp", IMAGE, source_class="cc_by_public",
                                license={"name": "CC BY 4.0", "url": "https://creativecommons.org/licenses/by/4.0/", "credit": "x"})
        self.add("images/shot.webp", IMAGE, manifest)
        self.assertRed("owner_approval is missing")

    def test_cc_by_without_license_is_red(self):
        manifest = manifest_for("shot.webp", IMAGE, source_class="cc_by_public",
                                owner_approval={"date": "2026-12-05", "item": "shot.webp", "by": "owner"})
        self.add("images/shot.webp", IMAGE, manifest)
        self.assertRed("cc_by_public needs a license block")

    def test_approval_for_another_item_is_red(self):
        manifest = manifest_for("shot.webp", IMAGE, source_class="private",
                                owner_approval={"date": "2026-12-05", "item": "other.webp", "by": "owner"})
        self.add("images/shot.webp", IMAGE, manifest)
        self.assertRed("not for 'shot.webp'")

    def test_unknown_source_class_is_red(self):
        self.add("images/shot.webp", IMAGE, manifest_for("shot.webp", IMAGE, source_class="public"))
        self.assertRed("unknown source class")

    def test_real_scan_source_without_approval_is_red(self):
        self.add("images/shot.webp", IMAGE, manifest_for("shot.webp", IMAGE, sources=["Z:/GS-Aufnahmen/scan.ply"]))
        self.assertRed("under a real-scan root")

    def test_local_path_in_manifest_is_red(self):
        manifest = manifest_for("shot.webp", IMAGE)
        manifest["capture"]["command"] = "godot --path D:\\work\\project"
        self.add("images/shot.webp", IMAGE, manifest)
        self.assertRed("a local Windows path")

    def test_session_link_in_manifest_is_red(self):
        self.add("images/shot.webp", IMAGE, manifest_for("shot.webp", IMAGE, notes="see https://claude.ai/code/x"))
        self.assertRed("a claude.ai link")

    def test_missing_required_field_is_red(self):
        manifest = manifest_for("shot.webp", IMAGE)
        del manifest["capture"]
        self.add("images/shot.webp", IMAGE, manifest)
        self.assertRed("capture block is missing")

    def test_bad_capture_date_is_red(self):
        manifest = manifest_for("shot.webp", IMAGE)
        manifest["capture"]["date"] = "2026-13-40"
        self.add("images/shot.webp", IMAGE, manifest)
        self.assertRed("not a calendar date")

    def test_embedded_missing_file_is_red(self):
        self.page.write_text("<video><source src=\"../assets/videos/gaussian-demo.webm\"></video>\n", encoding="utf-8")
        self.assertRed("does not exist")

    def test_override_reference_is_checked(self):
        (self.root / "overrides").mkdir()
        (self.root / "overrides" / "home.html").write_text("<img src=\"{{ 'assets/images/hero.webp' | url }}\">", encoding="utf-8")
        self.assertRed("assets/images/hero.webp: embedded by overrides/home.html")

    def test_unreadable_manifest_is_red(self):
        path = self.add("images/shot.webp", IMAGE)
        path.with_name(path.name + prov.MANIFEST_SUFFIX).write_text("{not json", encoding="utf-8")
        self.assertRed("unreadable manifest")

    def test_unreadable_page_is_red(self):
        # An unread page is an incomplete scan (Codex, PR #1625): its references must not vanish.
        self.page.write_bytes(b"![missing](assets/images/missing.webp)\n\xff\xfe broken\n")
        self.assertRed("cannot be read as UTF-8")

    def test_approval_naming_the_plan_item_passes(self):
        # make_media.py copies the plan item's approval (item "M2a") into every output manifest.
        manifest = manifest_for("shot.webp", IMAGE, source_class="private", item="M2a",
                                owner_approval={"date": "2026-12-05", "item": "M2a", "by": "owner"})
        self.add("images/shot.webp", IMAGE, manifest)
        self.assertGreen()

    def test_nothing_to_check_is_not_a_pass(self):
        for path in (self.root / "docs" / "assets").rglob("*"):
            if path.is_file():
                path.unlink()
        code, lines = self.run_guard()
        self.assertEqual(code, 2, "\n".join(lines))


class ThisCheckout(unittest.TestCase):
    def test_guard_passes_on_this_checkout(self):
        proc = subprocess.run([sys.executable, "-B", str(GUARD)], capture_output=True, text=True)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        match = re.search(r"docs media provenance: ([0-9]+) media, ([0-9]+) manifests", proc.stdout)
        self.assertIsNotNone(match, proc.stdout)
        self.assertGreater(int(match.group(1)), 0)
        self.assertEqual(match.group(1), match.group(2))

    def test_guard_is_wired_into_the_guard_lane(self):
        # A guard no lane invokes is decorative (tests/AGENTS.md): the runner must name both scripts and
        # list the guard function among the guard-only checks.
        source = RUNNER.read_text(encoding="utf-8")
        for name in ('"check_docs_media_provenance.py"', '"test_check_docs_media_provenance.py"', '"test_media_pipeline.py"'):
            self.assertTrue(name in source, f"{RUNNER.name} does not name {name}")
        self.assertTrue(re.search(r"\(\s*True,\s*_run_docs_media_provenance_guard,", source),
                        f"{RUNNER.name} does not list _run_docs_media_provenance_guard among the guard-only checks")


if __name__ == "__main__":
    unittest.main()
