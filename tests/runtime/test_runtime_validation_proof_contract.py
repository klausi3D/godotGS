#!/usr/bin/env python3
"""Unit tests for runtime renderer-proof and completion-marker report contracts.

The completion-marker classes below are the discrimination proof for T3
(#891): `passed` must be reachable only from a well-formed, correctly-bound
[RUNTIME_PASS] marker, a clean exit without one fails required runs and
remains visible in advisory runs, and a forged marker -- wrong
scenario name, malformed payload, duplicate lines, untracked zero-assertion
claims -- must classify as `failed`. Restoring the pre-#891 pass-as-fall-through
turns several of these RED; that is the point.

This file is executed by run_module_tests.py's guard lane
(_run_runtime_validation_contract_guard); its wiring is pinned by the derived
contract in tests/ci/test_run_module_tests_lane_ledger.py, which a different
runner entry executes.
"""

from __future__ import annotations

import contextlib
import copy
import hashlib
import importlib.util
import io
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock


ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "tests" / "runtime" / "run_runtime_validation.py"
BINDINGS = ROOT / "modules" / "gaussian_splatting" / "renderer" / "gaussian_splat_renderer_bindings.cpp"
RENDERER_HEADER = ROOT / "modules" / "gaussian_splatting" / "renderer" / "gaussian_splat_renderer.h"
RENDERER_DOC = ROOT / "modules" / "gaussian_splatting" / "doc_classes" / "GaussianSplatRenderer.xml"
CANONICAL_RENDER_PROOF = ROOT / "tests" / "runtime" / "test_canonical_node_asset_render.gd"
spec = importlib.util.spec_from_file_location("run_runtime_validation", SCRIPT)
assert spec and spec.loader
runtime_validation = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = runtime_validation
spec.loader.exec_module(runtime_validation)


def _write_fixture_header(path: Path, splats: int) -> bytes:
    """A COMPLETE splat PLY: the required Gaussian schema, and the body to match.

    Both halves are load-bearing. The body is written because staged output is
    checked structurally -- a header-only file is the truncation that check exists
    to catch. The schema is REQUIRED_PLY_PROPERTIES because staged output is also
    checked against what both producers write: an earlier version of this helper
    declared only `property float x`, so every positive case built on it was
    certifying a one-property file as producer output (#934 review).

    And the VALUES are loadable: an all-zero body is an all-zero rotation, which
    the loader normalizes into NaN and refuses. So each splat is the identity.
    """
    import importlib

    props = importlib.import_module("prepare_synthetic_assets").REQUIRED_PLY_PROPERTIES
    header = (
        "ply\n"
        "format binary_little_endian 1.0\n"
        f"element vertex {splats}\n"
        + "".join(f"property float {name}\n" for name in props)
        + "end_header\n"
    ).encode("ascii")
    record = [0.0] * len(props)
    record[props.index("rot_0")] = 1.0
    contents = header + struct.pack(f"<{len(props)}f", *record) * splats
    path.write_bytes(contents)
    return contents


def _producer_binary() -> "Path | None":
    """A Godot build carrying the C++ `[GeneratePLY]` case, or None.

    Resolved from `GODOT_BINARY` the way `run_module_tests.py` resolves it -- a
    path, or a name on PATH.
    """
    import shutil

    raw = os.environ.get("GODOT_BINARY", "").strip()
    if not raw:
        return None
    candidate = Path(raw)
    if candidate.is_file():
        return candidate
    resolved = shutil.which(raw)
    return Path(resolved) if resolved else None


class CapturedProducerOutputIsAcceptedTests(unittest.TestCase):
    """The acceptance path, on bytes the C++ producer actually wrote (#934 review).

    `test_a_producer_that_writes_every_fixture_is_accepted` fills staging with
    `_write_fixture_header()`: a stand-in that exercises the STAGING logic, and
    cannot say anything about the producer's real header -- its property order, its
    optional normal and SH blocks, its exact format line. This class runs the real
    `[GeneratePLY]` case through `_generate_via_godot()` and asserts the whole
    validation chain accepts what it writes and publishes those bytes.

    **Mode:** gated on `GODOT_BINARY`; SKIPPED without it, and a skipped test
    proves nothing. Committing a captured corpus instead was considered and not
    done: the fixtures are gitignored and regenerated (`.gitignore`), and
    generated artifacts stay out of commits (tests/AGENTS.md).
    """

    @classmethod
    def setUpClass(cls) -> None:
        """Skip only when nobody asked for the capture; fail when someone did.

        `run_module_tests.py` sets GS_REQUIRE_PRODUCER_CAPTURE when it forwards a
        selected binary. In that mode an unusable binary is an error: a lane that
        was given a producer must not report this class green by skipping it.
        """
        if _producer_binary() is not None:
            return
        if os.environ.get("GS_REQUIRE_PRODUCER_CAPTURE") == "1":
            raise AssertionError(
                "the real-producer capture is required (a Godot binary was selected: "
                f"GODOT_BINARY={os.environ.get('GODOT_BINARY')!r}) but that binary "
                "cannot be used; refusing to report the capture as skipped"
            )
        raise unittest.SkipTest(
            "GODOT_BINARY is not set to a build carrying the C++ [GeneratePLY] case"
        )

    def test_the_real_producer_run_is_staged_validated_and_published(self) -> None:
        import importlib

        prep = importlib.import_module("prepare_synthetic_assets")
        binary = _producer_binary()
        with tempfile.TemporaryDirectory() as tmp:
            output_dir = Path(tmp)
            for name in prep.CPP_GENERATED_FILENAMES:
                (output_dir / name).write_bytes(b"leftover from an unrelated run\n")

            self.assertTrue(
                prep._generate_via_godot(binary, output_dir, True),
                f"the real producer at {binary} was rejected by the staging validation",
            )
            for name in sorted(prep.CPP_GENERATED_FILENAMES):
                path = output_dir / name
                with self.subTest(fixture=name):
                    self.assertNotEqual(
                        path.read_bytes()[:32],
                        b"leftover from an unrelated run\n"[:32],
                        f"{name} still holds the leftover; nothing was published",
                    )
                    self.assertIsNone(prep.ply_payload_failure(path))
                    self.assertIsNone(prep.ply_schema_failure(path))
                    self.assertIsNone(
                        prep.fixture_floor_failure(
                            path, prep.FIXTURE_FLOORS_BY_FILENAME.get(name, 0)
                        )
                    )
            strays = sorted(entry.name for entry in output_dir.iterdir() if entry.is_dir())
            self.assertEqual(strays, [], "the staging directory was left behind")


class SelectedProducerFailureIsNotSuccess(unittest.TestCase):
    """#934 review: a leftover fixture must not launder a producer failure.

    With --require-asset-floors a producer was SELECTED, not merely available.
    When its [GeneratePLY] run failed, _generate() fell back to Python, the
    fallback declares fewer splats than the floor, the preservation branch kept
    an existing fixture from an unrelated earlier run, and the floor check then
    passed against that leftover -- so the failure of the thing under test was
    reported as success.
    """

    def _prep_module(self):
        import importlib.util

        spec = importlib.util.spec_from_file_location(
            "_prep_under_test", ROOT / "tests" / "runtime" / "prepare_synthetic_assets.py"
        )
        module = importlib.util.module_from_spec(spec)
        sys.modules.setdefault(spec.name, module)
        spec.loader.exec_module(module)
        return module

    def test_a_failed_selected_producer_fails_under_floors(self) -> None:
        prep = self._prep_module()
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            with mock.patch.object(prep, "_generate_via_godot", return_value=False):
                rc = prep._generate(
                    root, quiet=True, godot_binary=Path("godot"), preserve_floor_valid=True
                )
        self.assertNotEqual(
            rc, 0, "a failed selected producer was reported as success under --require-asset-floors"
        )

    def test_a_failed_selected_producer_fails_without_floors_too(self) -> None:
        """#934 review round 4: selection is the trigger, not the floor flag.

        Round 2 made this fatal only under --require-asset-floors, and neither
        documented benchmark-prep command passes that flag. So the normal route
        still fell back silently, the preservation branch kept whatever
        floor-valid fixture an unrelated run had left, and the command exited 0 --
        presenting another producer's output as current benchmark evidence.
        """
        prep = self._prep_module()
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            with mock.patch.object(prep, "_generate_via_godot", return_value=False):
                rc = prep._generate(
                    root, quiet=True, godot_binary=Path("godot"), preserve_floor_valid=False
                )
        self.assertEqual(
            rc, 1, "a selected producer failed and the command reported success anyway"
        )

    def test_the_no_binary_path_still_generates(self) -> None:
        """Discrimination: nothing was selected, so the fallback is the answer.

        Without this the rule above is satisfied by refusing to generate at all,
        which would break the documented clean-checkout route.
        """
        prep = self._prep_module()
        with tempfile.TemporaryDirectory() as tmp:
            rc = prep._generate(Path(tmp), quiet=True)
        self.assertEqual(rc, 0, "generation without a --godot-binary was refused")

    def test_allow_fallback_is_the_explicit_opt_in(self) -> None:
        """Discrimination: a low-fidelity tree stays reachable, but only on request."""
        prep = self._prep_module()
        with tempfile.TemporaryDirectory() as tmp:
            with mock.patch.object(prep, "_generate_via_godot", return_value=False):
                rc = prep._generate(
                    Path(tmp), quiet=True, godot_binary=Path("godot"), allow_fallback=True
                )
        self.assertEqual(rc, 0, "--allow-fallback did not permit the Python corpus")

    def test_allow_fallback_cannot_override_the_floor_rule(self) -> None:
        """The opt-in must not reopen what round 2 closed.

        Under --require-asset-floors a leftover fixture is precisely what absorbs
        the failure, so the two flags together must still fail.
        """
        prep = self._prep_module()
        with tempfile.TemporaryDirectory() as tmp:
            with mock.patch.object(prep, "_generate_via_godot", return_value=False):
                rc = prep._generate(
                    Path(tmp),
                    quiet=True,
                    godot_binary=Path("godot"),
                    preserve_floor_valid=True,
                    allow_fallback=True,
                )
        self.assertEqual(rc, 1, "--allow-fallback overrode --require-asset-floors")

    def test_the_cli_carries_the_opt_in_through(self) -> None:
        """A flag wired to nothing is a flag that lies about what it permits."""
        prep = self._prep_module()
        seen: dict = {}

        def fake_generate(repo_root, quiet, godot_binary=None, **kwargs):
            seen.update(kwargs)
            return 0

        with tempfile.TemporaryDirectory() as tmp:
            argv = ["prepare_synthetic_assets.py", "--repo-root", tmp, "--allow-fallback"]
            with mock.patch.object(prep, "_generate", side_effect=fake_generate):
                with mock.patch.object(prep.sys, "argv", argv):
                    prep.main()
        self.assertTrue(
            seen.get("allow_fallback"), "--allow-fallback did not reach _generate()"
        )

        seen.clear()
        with tempfile.TemporaryDirectory() as tmp:
            argv = ["prepare_synthetic_assets.py", "--repo-root", tmp]
            with mock.patch.object(prep, "_generate", side_effect=fake_generate):
                with mock.patch.object(prep.sys, "argv", argv):
                    prep.main()
        self.assertFalse(
            seen.get("allow_fallback"), "the opt-in was on without being asked for"
        )


    def test_a_zero_exit_producer_that_wrote_nothing_is_not_accepted(self) -> None:
        """#934 review round 3: exit 0 is not proof the generators ran.

        doctest returns EXIT_SUCCESS whenever no case *failed*, including when
        zero cases matched the filter (thirdparty/doctest/doctest.h).  An older
        module binary without the [GeneratePLY] case therefore exits 0 and
        writes nothing.  Accepting the fixtures because the expected names
        already exist in the output directory hands back an unrelated run's
        leftovers as this producer's output -- and because that reports success,
        the fatal branch added above is never reached.
        """
        prep = self._prep_module()
        with tempfile.TemporaryDirectory() as tmp:
            output_dir = Path(tmp)
            stale = {
                name: _write_fixture_header(
                    output_dir / name, prep.FIXTURE_FLOORS_BY_FILENAME.get(name, 1024)
                )
                for name in prep.CPP_GENERATED_FILENAMES
            }

            targets: list[Path] = []

            def fake_run(cmd, **kwargs):
                targets.append(Path(kwargs["env"]["SYNTHETIC_PLY_OUTPUT_DIR"]))
                return prep.subprocess.CompletedProcess(cmd, 0, "", "")

            with mock.patch.object(prep.subprocess, "run", side_effect=fake_run):
                accepted = prep._generate_via_godot(Path("godot"), output_dir, True)

            self.assertFalse(
                accepted,
                "a producer that exited 0 without writing anything was accepted on the "
                "strength of leftover files",
            )
            self.assertNotEqual(
                targets[0].resolve(),
                output_dir.resolve(),
                "the producer wrote straight into the output directory, so existence "
                "there can never distinguish fresh output from leftovers",
            )
            for name in prep.CPP_GENERATED_FILENAMES:
                self.assertEqual(
                    (output_dir / name).read_bytes(),
                    stale[name],
                    f"{name} was disturbed by a producer run that failed",
                )

    def test_undersized_producer_output_never_replaces_a_usable_corpus(self) -> None:
        """#934 review round 4: fail without damaging the workspace.

        A producer regression that writes every expected file but writes it small
        is exactly what the floors exist to catch. Publishing the staged files
        first and checking afterwards meant the command failed -- correctly -- in
        a workspace whose usable fixtures had already been overwritten with the
        bad ones, and every benchmark and runtime run stayed broken until the next
        successful generation.
        """
        prep = self._prep_module()
        with tempfile.TemporaryDirectory() as tmp:
            output_dir = Path(tmp)
            good = {
                name: _write_fixture_header(
                    output_dir / name, prep.FIXTURE_FLOORS_BY_FILENAME.get(name, 1024)
                )
                for name in prep.CPP_GENERATED_FILENAMES
            }
            starved = sorted(prep.CPP_GENERATED_FILENAMES)[0]
            floor = prep.FIXTURE_FLOORS_BY_FILENAME.get(starved, 0)
            self.assertGreater(floor, 1, f"{starved} has no floor; pick another fixture")

            def fake_run(cmd, **kwargs):
                staging = Path(kwargs["env"]["SYNTHETIC_PLY_OUTPUT_DIR"])
                for name in prep.CPP_GENERATED_FILENAMES:
                    _write_fixture_header(
                        staging / name,
                        floor - 1 if name == starved else
                        prep.FIXTURE_FLOORS_BY_FILENAME.get(name, 1024),
                    )
                return prep.subprocess.CompletedProcess(cmd, 0, "", "")

            with mock.patch.object(prep.subprocess, "run", side_effect=fake_run):
                accepted = prep._generate_via_godot(Path("godot"), output_dir, True)

            self.assertFalse(
                accepted, "a corpus that misses its floor was accepted as this producer's output"
            )
            for name in sorted(prep.CPP_GENERATED_FILENAMES):
                with self.subTest(fixture=name):
                    self.assertEqual(
                        (output_dir / name).read_bytes(),
                        good[name],
                        f"{name}: a usable fixture was replaced by output that fails the floor",
                    )

    def test_a_truncated_fixture_never_reaches_the_canonical_paths(self) -> None:
        """#934 review round 7: a declared count is a claim, and the floor believed it.

        `read_ply_vertex_count()` returns at the `element vertex` line: it never
        reads `end_header`, let alone a vertex. A producer that exits 0 after a
        short write therefore staged a file whose claim cleared every floor while
        its body was missing, and the publish loop replaced the usable corpus with
        it.
        """
        prep = self._prep_module()
        with tempfile.TemporaryDirectory() as tmp:
            output_dir = Path(tmp)
            good = {
                name: _write_fixture_header(
                    output_dir / name, prep.FIXTURE_FLOORS_BY_FILENAME.get(name, 1024)
                )
                for name in prep.CPP_GENERATED_FILENAMES
            }
            starved = sorted(prep.CPP_GENERATED_FILENAMES)[0]

            def fake_run(cmd, **kwargs):
                staging = Path(kwargs["env"]["SYNTHETIC_PLY_OUTPUT_DIR"])
                for name in prep.CPP_GENERATED_FILENAMES:
                    written = _write_fixture_header(
                        staging / name, prep.FIXTURE_FLOORS_BY_FILENAME.get(name, 1024)
                    )
                    if name == starved:
                        # The header still claims the full count; the body stops
                        # short, exactly as an interrupted write leaves it.
                        (staging / name).write_bytes(written[:-64])
                return prep.subprocess.CompletedProcess(cmd, 0, "", "")

            with mock.patch.object(prep.subprocess, "run", side_effect=fake_run):
                accepted = prep._generate_via_godot(Path("godot"), output_dir, True)

            self.assertFalse(
                accepted, "a truncated fixture was published because its header claimed enough"
            )
            for name in sorted(prep.CPP_GENERATED_FILENAMES):
                with self.subTest(fixture=name):
                    self.assertEqual(
                        (output_dir / name).read_bytes(),
                        good[name],
                        f"{name}: a usable fixture was replaced by truncated output",
                    )

    def test_the_structural_check_fails_closed_on_what_it_cannot_size(self) -> None:
        """Sizing a body wrongly and calling it complete is the failure to avoid."""
        prep = self._prep_module()
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)

            complete = root / "complete.ply"
            _write_fixture_header(complete, 32)
            self.assertIsNone(prep.ply_payload_failure(complete))

            header_only = root / "header_only.ply"
            header_only.write_bytes(_write_fixture_header(root / "seed.ply", 32)[: -32 * 4])
            self.assertIsNotNone(
                prep.ply_payload_failure(header_only), "a body-less header was accepted"
            )

            NL = chr(10)
            unsizeable = root / "double.ply"
            unsizeable.write_bytes(
                (
                    "ply" + NL
                    + "format binary_little_endian 1.0" + NL
                    + "element vertex 4" + NL
                    + "property double x" + NL
                    + "end_header" + NL
                ).encode("ascii")
                + b"\x00" * 32
            )
            self.assertIn("not a float", prep.ply_payload_failure(unsizeable) or "")

            truncated_header = root / "no_end.ply"
            truncated_header.write_bytes(b"ply\nformat binary_little_endian 1.0\n")
            self.assertIn(
                "header never ends", prep.ply_payload_failure(truncated_header) or ""
            )

            self.assertIsNotNone(
                prep.ply_payload_failure(root / "absent.ply"),
                "an absent file was reported complete",
            )

    def test_a_truncated_consumer_copy_is_repaired_not_preserved(self) -> None:
        """#934 review round 8: preservation believed the header too.

        The cpp-secondary branch keeps an existing consumer fixture instead of
        copying the freshly generated primary over it. That decision read the
        declared count alone, so a truncated copy -- header claiming enough
        splats, body short -- was preserved, and the copy that would have
        repaired it was skipped. Every later run made the same decision, so the
        corrupt file stayed corrupt.
        """
        prep = self._prep_module()
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            consumer = (
                root / "tests" / "examples" / "godot" / "test_project" / "tests" / "fixtures"
            )
            consumer.mkdir(parents=True, exist_ok=True)
            victim = consumer / "test_splats.ply"

            floor = prep.FIXTURE_FLOORS_BY_FILENAME["test_splats.ply"]
            truncated = _write_fixture_header(victim, floor)[:-8]
            victim.write_bytes(truncated)
            self.assertEqual(
                prep.read_ply_vertex_count(victim),
                floor,
                "the truncated copy no longer claims the floor; the case is moot",
            )

            def fake_producer(binary, output_dir, quiet):
                output_dir.mkdir(parents=True, exist_ok=True)
                for name in prep.CPP_GENERATED_FILENAMES:
                    _write_fixture_header(
                        output_dir / name, prep.FIXTURE_FLOORS_BY_FILENAME.get(name, 1024)
                    )
                return True

            with mock.patch.object(prep, "_generate_via_godot", side_effect=fake_producer):
                rc = prep._generate(
                    root, quiet=True, godot_binary=Path("godot"), preserve_floor_valid=True
                )

            self.assertEqual(rc, 0)
            self.assertNotEqual(
                victim.read_bytes(),
                truncated,
                "a truncated consumer fixture was preserved instead of being replaced "
                "by the freshly generated one",
            )
            self.assertIsNone(
                prep.ply_payload_failure(victim),
                "the consumer copy is still not a complete PLY after preparation",
            )

    def test_a_whole_consumer_copy_over_the_floor_is_still_preserved(self) -> None:
        """Discrimination: preservation exists to avoid churning good fixtures.

        Without this the rule above is satisfied by copying unconditionally,
        which would defeat the branch's purpose.
        """
        prep = self._prep_module()
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            consumer = (
                root / "tests" / "examples" / "godot" / "test_project" / "tests" / "fixtures"
            )
            consumer.mkdir(parents=True, exist_ok=True)
            floor = prep.FIXTURE_FLOORS_BY_FILENAME["test_splats.ply"]
            kept = _write_fixture_header(consumer / "test_splats.ply", floor + 5)

            def fake_producer(binary, output_dir, quiet):
                output_dir.mkdir(parents=True, exist_ok=True)
                for name in prep.CPP_GENERATED_FILENAMES:
                    _write_fixture_header(
                        output_dir / name, prep.FIXTURE_FLOORS_BY_FILENAME.get(name, 1024)
                    )
                return True

            with mock.patch.object(prep, "_generate_via_godot", side_effect=fake_producer):
                rc = prep._generate(
                    root, quiet=True, godot_binary=Path("godot"), preserve_floor_valid=True
                )
            self.assertEqual(rc, 0)
            self.assertEqual(
                (consumer / "test_splats.ply").read_bytes(),
                kept,
                "a whole, floor-satisfying consumer fixture was overwritten anyway",
            )

    def test_a_failed_publish_does_not_delete_the_existing_fixture(self) -> None:
        """#934 review round 8: unlink-then-move loses the corpus on failure.

        Publishing deleted the canonical fixture and then moved the staged one
        into its place. A move that failed in that window -- a sharing lock on the
        persistent Windows runner, a full disk -- destroyed the existing fixture,
        raised out of prep as an unhandled OSError, and took the staging directory
        (with the replacement still inside it) down with it.
        """
        prep = self._prep_module()
        with tempfile.TemporaryDirectory() as tmp:
            output_dir = Path(tmp)
            names = sorted(prep.CPP_GENERATED_FILENAMES)
            existing = {
                name: _write_fixture_header(
                    output_dir / name, prep.FIXTURE_FLOORS_BY_FILENAME.get(name, 1024)
                )
                for name in names
            }
            blocked = names[-1]
            real_replace = prep.os.replace
            real_move = prep.shutil.move

            # The lock is injected into BOTH publish primitives, so this measures
            # the property -- no window in which the destination is gone -- and
            # not which call the implementation happens to use. Injecting only
            # into os.replace would let an unlink-then-move revert fail this test
            # for the wrong reason.
            def flaky_replace(src, dst, *args, **kwargs):
                if Path(dst).name == blocked:
                    raise OSError(13, "the file is locked by another process")
                return real_replace(src, dst, *args, **kwargs)

            def flaky_move(src, dst, *args, **kwargs):
                if Path(dst).name == blocked:
                    raise OSError(13, "the file is locked by another process")
                return real_move(src, dst, *args, **kwargs)

            def fake_run(cmd, **kwargs):
                staging = Path(kwargs["env"]["SYNTHETIC_PLY_OUTPUT_DIR"])
                for name in names:
                    _write_fixture_header(
                        staging / name, prep.FIXTURE_FLOORS_BY_FILENAME.get(name, 1024)
                    )
                return prep.subprocess.CompletedProcess(cmd, 0, "", "")

            with mock.patch.object(prep.subprocess, "run", side_effect=fake_run):
                with mock.patch.object(prep.os, "replace", side_effect=flaky_replace):
                    with mock.patch.object(prep.shutil, "move", side_effect=flaky_move):
                        accepted = prep._generate_via_godot(Path("godot"), output_dir, True)

            self.assertFalse(accepted, "a failed publish was reported as a success")
            self.assertTrue(
                (output_dir / blocked).is_file(),
                f"{blocked} was deleted and never replaced; the corpus lost a fixture",
            )
            self.assertEqual(
                (output_dir / blocked).read_bytes(),
                existing[blocked],
                f"{blocked} was left in a state that is neither the old nor the new file",
            )

    def test_a_staged_corpus_the_loader_would_refuse_is_not_published(self) -> None:
        """#934 review: complete, schema-correct and above the floor is not loadable.

        `GaussianSplatAsset::load_from_file()` refuses an asset holding one
        non-finite render field, and two finite inputs decode into one: an
        all-zero rotation (normalize() divides by zero) and a log-scale whose
        exp() overflows. Each passed the staged checks and replaced a usable
        corpus with one every scenario then fails to load.
        """
        prep = self._prep_module()
        props = list(prep.REQUIRED_PLY_PROPERTIES)
        corruptions = {
            "nan position": ("x", float("nan"), "non-finite x"),
            "zero rotation": ("rot_0", 0.0, "float32 length is zero"),
            # #934 review: nonzero, but every component squares to a float32 zero.
            "underflowing rotation": ("rot_0", 1e-30, "float32 length is zero"),
            "overflowing scale": ("scale_1", 200.0, "overflows"),
        }
        for label, (prop, value, expected) in corruptions.items():
            with self.subTest(corruption=label), tempfile.TemporaryDirectory() as tmp:
                output_dir = Path(tmp)
                names = sorted(prep.CPP_GENERATED_FILENAMES)
                existing = {
                    name: _write_fixture_header(
                        output_dir / name, prep.FIXTURE_FLOORS_BY_FILENAME.get(name, 1024)
                    )
                    for name in names
                }
                victim = names[0]

                def fake_run(cmd, **kwargs):
                    staging = Path(kwargs["env"]["SYNTHETIC_PLY_OUTPUT_DIR"])
                    for name in names:
                        count = prep.FIXTURE_FLOORS_BY_FILENAME.get(name, 1024) + 7
                        contents = bytearray(_write_fixture_header(staging / name, count))
                        if name == victim:
                            body_start = contents.index(b"end_header\n") + len(b"end_header\n")
                            offset = body_start + (3 * len(props) + props.index(prop)) * 4
                            contents[offset:offset + 4] = struct.pack("<f", value)
                            (staging / name).write_bytes(bytes(contents))
                    return prep.subprocess.CompletedProcess(cmd, 0, "", "")

                out = io.StringIO()
                with mock.patch.object(prep.subprocess, "run", side_effect=fake_run):
                    with contextlib.redirect_stdout(out):
                        accepted = prep._generate_via_godot(Path("godot"), output_dir, True)

                self.assertFalse(accepted, f"a corpus with a {label} was published")
                changed = sorted(n for n in names if (output_dir / n).read_bytes() != existing[n])
                self.assertEqual(changed, [], "the usable corpus was replaced")
                self.assertIn(victim, out.getvalue())
                self.assertIn(expected, out.getvalue())

    def _publish_with_a_lock(self, output_dir, *, blocked_publish, blocked_restore=()):
        """Run the producer path with `os.replace` failing for chosen destinations.

        The staged corpus is written a few splats ABOVE each floor, so it is
        byte-different from a corpus written AT the floor: "the previous corpus is
        still there" is then a comparison that can fail.
        """
        prep = self._prep_module()
        names = sorted(prep.CPP_GENERATED_FILENAMES)
        real_replace = prep.os.replace

        def flaky_replace(src, dst, *args, **kwargs):
            source, destination = Path(src), Path(dst)
            restoring = source.parent.name == ".previous_corpus"
            if not restoring and destination.name == blocked_publish:
                raise OSError(13, "the file is locked by another process")
            if restoring and destination.name in blocked_restore:
                raise OSError(13, "the file is locked by another process")
            return real_replace(src, dst, *args, **kwargs)

        def fake_run(cmd, **kwargs):
            staging = Path(kwargs["env"]["SYNTHETIC_PLY_OUTPUT_DIR"])
            for name in names:
                _write_fixture_header(
                    staging / name, prep.FIXTURE_FLOORS_BY_FILENAME.get(name, 1024) + 7
                )
            return prep.subprocess.CompletedProcess(cmd, 0, "", "")

        out = io.StringIO()
        with mock.patch.object(prep.subprocess, "run", side_effect=fake_run):
            with mock.patch.object(prep.os, "replace", side_effect=flaky_replace):
                with contextlib.redirect_stdout(out):
                    accepted = prep._generate_via_godot(Path("godot"), output_dir, True)
        return prep, names, accepted, out.getvalue()

    def test_a_publish_that_fails_part_way_restores_the_previous_corpus(self) -> None:
        """#934 review: a partial publish left a mixture no later check can see.

        The LAST file is locked, so every earlier file had already been replaced.
        Each of those is whole and above its floor; only the rollback makes the
        workspace the previous corpus again rather than half of each.
        """
        prep = self._prep_module()
        with tempfile.TemporaryDirectory() as tmp:
            output_dir = Path(tmp)
            names = sorted(prep.CPP_GENERATED_FILENAMES)
            self.assertGreater(len(names), 1, "a one-file corpus cannot be partly published")
            existing = {
                name: _write_fixture_header(
                    output_dir / name, prep.FIXTURE_FLOORS_BY_FILENAME.get(name, 1024)
                )
                for name in names
            }
            _prep, _names, accepted, printed = self._publish_with_a_lock(
                output_dir, blocked_publish=names[-1]
            )

            self.assertFalse(accepted, "a failed publish was reported as a success")
            mixed = sorted(
                name for name in names if (output_dir / name).read_bytes() != existing[name]
            )
            self.assertEqual(mixed, [], "the workspace holds a mixture of two corpora")
            self.assertIn("rolled back", printed)

    def test_a_rolled_back_publish_removes_files_that_did_not_exist_before(self) -> None:
        """Absent is a state too: rolling back must not leave a new file behind."""
        prep = self._prep_module()
        with tempfile.TemporaryDirectory() as tmp:
            output_dir = Path(tmp)
            names = sorted(prep.CPP_GENERATED_FILENAMES)
            for name in names[1:]:
                _write_fixture_header(
                    output_dir / name, prep.FIXTURE_FLOORS_BY_FILENAME.get(name, 1024)
                )
            _prep, _names, accepted, _printed = self._publish_with_a_lock(
                output_dir, blocked_publish=names[-1]
            )

            self.assertFalse(accepted)
            self.assertFalse(
                (output_dir / names[0]).exists(),
                f"{names[0]} did not exist before the failed publish and still does",
            )

    def test_an_incomplete_rollback_names_the_files_it_left_mixed(self) -> None:
        """When the restore is locked too, say exactly which files are the new run's."""
        prep = self._prep_module()
        with tempfile.TemporaryDirectory() as tmp:
            output_dir = Path(tmp)
            names = sorted(prep.CPP_GENERATED_FILENAMES)
            for name in names:
                _write_fixture_header(
                    output_dir / name, prep.FIXTURE_FLOORS_BY_FILENAME.get(name, 1024)
                )
            _prep, _names, accepted, printed = self._publish_with_a_lock(
                output_dir, blocked_publish=names[-1], blocked_restore={names[0]}
            )

            self.assertFalse(accepted)
            self.assertIn("ROLLBACK INCOMPLETE", printed)
            self.assertIn(names[0], printed.split("ROLLBACK INCOMPLETE", 1)[1])
            self.assertNotIn("rolled back", printed)

    def test_a_killed_run_cannot_leave_committable_fixtures_behind(self) -> None:
        """#934: the staging directory is inside tests/fixtures, and git can see it.

        Publishing is a same-filesystem rename, so the staging directory has to
        live beside the corpus -- which means a killed run leaves it there with
        `.ply` files in it. `.gitignore`'s `tests/fixtures/*.ply` does not match a
        nested path, so those leftovers were untracked and committable, and
        committing generated fixtures is exactly what the contribution rules
        forbid.

        Asked of git itself rather than of the pattern text: `check-ignore` is the
        thing that decides, and a rule that looks right and does not match is the
        failure this pins.
        """
        prep = self._prep_module()
        staging = ROOT / "tests" / "fixtures" / f"{prep.STAGING_DIR_PREFIX}probe"
        leftover = staging / "test_splats.ply"
        staging.mkdir(parents=True, exist_ok=True)
        try:
            leftover.write_bytes(b"leftover from a killed run\n")
            result = subprocess.run(
                ["git", "check-ignore", "-q", str(leftover)],
                cwd=ROOT,
                capture_output=True,
            )
            self.assertEqual(
                result.returncode,
                0,
                f"{leftover.relative_to(ROOT)} is not ignored: a killed generation run "
                "leaves committable fixtures inside tests/fixtures",
            )
        finally:
            shutil.rmtree(staging, ignore_errors=True)

        # Discrimination: the rule must not swallow the tracked corpus around it.
        for tracked in ("tests/AGENTS.md", "tests/runtime/prepare_synthetic_assets.py"):
            with self.subTest(path=tracked):
                result = subprocess.run(
                    ["git", "check-ignore", "-q", tracked], cwd=ROOT, capture_output=True
                )
                self.assertNotEqual(
                    result.returncode, 0, f"{tracked} is ignored; the rule is too broad"
                )

    def test_a_one_property_file_never_reaches_the_canonical_paths(self) -> None:
        """#934 review: complete and floor-clearing, but not a splat fixture.

        A producer regression that still exits 0 can write a body sized from a
        single declared float: complete by the payload rule, over every floor, and
        published over the usable corpus. The loader would not refuse it -- missing
        properties default -- so the lanes would then measure 10,000 splats at the
        origin.
        """
        prep = self._prep_module()
        with tempfile.TemporaryDirectory() as tmp:
            output_dir = Path(tmp)
            good = {
                name: _write_fixture_header(
                    output_dir / name, prep.FIXTURE_FLOORS_BY_FILENAME.get(name, 1024)
                )
                for name in prep.CPP_GENERATED_FILENAMES
            }
            degenerate = sorted(prep.CPP_GENERATED_FILENAMES)[0]

            def fake_run(cmd, **kwargs):
                staging = Path(kwargs["env"]["SYNTHETIC_PLY_OUTPUT_DIR"])
                for name in prep.CPP_GENERATED_FILENAMES:
                    count = prep.FIXTURE_FLOORS_BY_FILENAME.get(name, 1024)
                    if name == degenerate:
                        header = (
                            "ply\n"
                            "format binary_little_endian 1.0\n"
                            f"element vertex {count}\n"
                            "property float x\n"
                            "end_header\n"
                        ).encode("ascii")
                        (staging / name).write_bytes(header + b"\x00" * (count * 4))
                    else:
                        _write_fixture_header(staging / name, count)
                return prep.subprocess.CompletedProcess(cmd, 0, "", "")

            with mock.patch.object(prep.subprocess, "run", side_effect=fake_run):
                accepted = prep._generate_via_godot(Path("godot"), output_dir, True)

            self.assertFalse(
                accepted, "a one-property file was published as this producer's output"
            )
            for name in sorted(prep.CPP_GENERATED_FILENAMES):
                with self.subTest(fixture=name):
                    self.assertEqual(
                        (output_dir / name).read_bytes(),
                        good[name],
                        f"{name}: a usable fixture was replaced by a schema-less file",
                    )

    def test_a_producer_that_writes_every_fixture_is_accepted(self) -> None:
        """Discrimination: an accepted staging run must still be published.

        Without this, the check above is satisfied by a function that rejects
        every producer, which would make --godot-binary unusable. The staged bytes
        here are a stand-in for the staging LOGIC, not a model of the producer's
        header; CapturedProducerOutputIsAcceptedTests runs the real one.
        """
        prep = self._prep_module()
        fresh: dict[str, bytes] = {}
        with tempfile.TemporaryDirectory() as tmp:
            output_dir = Path(tmp)
            for name in prep.CPP_GENERATED_FILENAMES:
                _write_fixture_header(output_dir / name, 1)

            def fake_run(cmd, **kwargs):
                staging = Path(kwargs["env"]["SYNTHETIC_PLY_OUTPUT_DIR"])
                for name in prep.CPP_GENERATED_FILENAMES:
                    fresh[name] = _write_fixture_header(
                        staging / name, prep.FIXTURE_FLOORS_BY_FILENAME.get(name, 1024)
                    )
                return prep.subprocess.CompletedProcess(cmd, 0, "", "")

            with mock.patch.object(prep.subprocess, "run", side_effect=fake_run):
                accepted = prep._generate_via_godot(Path("godot"), output_dir, True)

            self.assertTrue(accepted, "a producer that generated every fixture was rejected")
            for name in prep.CPP_GENERATED_FILENAMES:
                self.assertEqual(
                    (output_dir / name).read_bytes(),
                    fresh[name],
                    f"{name} still holds the leftover bytes; the fresh output was not published",
                )
            strays = sorted(entry.name for entry in output_dir.iterdir() if entry.is_dir())
            self.assertEqual(strays, [], "the staging directory was left behind in tests/fixtures")


class FixtureReferencesAreSeenWhereverTheyAreWritten(unittest.TestCase):
    """#934 review round 5: a reference the matcher cannot see cannot be governed.

    `res://tests/fixtures/[A-Za-z0-9_-]+\\.ply` matched only a flat, dot-free
    basename. A legal path such as `res://tests/fixtures/cases/sample.v2.ply`
    therefore matched nothing: `_validate_scenario_fixture_contracts()` saw no
    direct reference, accepted an empty fixture contract, and the selected run
    skipped floor preparation for a fixture the scenario actually loads. The
    static benchmark guard read the same references through its own copy of the
    same pattern.
    """

    def _prep(self):
        import importlib.util

        spec = importlib.util.spec_from_file_location(
            "_prep_matcher", ROOT / "tests" / "runtime" / "prepare_synthetic_assets.py"
        )
        module = importlib.util.module_from_spec(spec)
        sys.modules.setdefault(spec.name, module)
        spec.loader.exec_module(module)
        return module

    def test_nested_and_dotted_paths_are_matched(self) -> None:
        pattern = self._prep().FIXTURE_REFERENCE_RE
        for source in (
            'load("res://tests/fixtures/cases/sample.v2.ply")',
            'preload("res://tests/fixtures/nested/deeper/name.with.dots.ply")',
        ):
            with self.subTest(source=source):
                self.assertTrue(
                    pattern.findall(source),
                    "a legal fixture path was invisible to the floor contract",
                )

    def test_the_matcher_still_discriminates(self) -> None:
        """It must not start matching things that are not governed fixtures.

        A matcher that matches everything would fail every scenario on the
        "no positive floor" branch, which is the same defect facing the other way.
        """
        pattern = self._prep().FIXTURE_REFERENCE_RE
        self.assertEqual(pattern.findall("res://other/place/x.ply"), [])
        self.assertEqual(pattern.findall("res://tests/fixtures/x.gsplatcache"), [])
        self.assertEqual(
            pattern.findall('"res://tests/fixtures/test_splats.ply"'),
            ["res://tests/fixtures/test_splats.ply"],
        )
        # A sidecar reference resolves to the fixture it belongs to, not past it.
        self.assertEqual(
            pattern.findall('"res://tests/fixtures/test_splats.ply.import"'),
            ["res://tests/fixtures/test_splats.ply"],
        )

    def test_one_definition_serves_both_guards(self) -> None:
        """Two copies of "what a reference looks like" is how the two drift apart."""
        import importlib.util

        prep = self._prep()
        spec = importlib.util.spec_from_file_location(
            "_bench_path_guard", ROOT / "tests" / "runtime" / "check_benchmark_asset_paths.py"
        )
        guard = importlib.util.module_from_spec(spec)
        sys.modules.setdefault(spec.name, guard)
        spec.loader.exec_module(guard)

        # Compared between the two CONSUMERS, not against a freshly loaded
        # module: `re.compile()` caches equal patterns, so an identity check
        # against a second instance of the same source passes even when each side
        # spells the pattern for itself.
        self.assertIs(
            guard.HARDCODED_PLY_RE,
            runtime_validation.RUNTIME_FIXTURE_REFERENCE_RE,
            "the two guards read references through different matchers",
        )
        self.assertEqual(guard.HARDCODED_PLY_RE.pattern, prep.FIXTURE_REFERENCE_RE.pattern)

    def test_an_ungoverned_nested_reference_now_fails_the_contract(self) -> None:
        """The consequence that matters: the scenario scan sees it and refuses it."""
        with tempfile.TemporaryDirectory() as tmp:
            scenario = Path(tmp) / "scenario.gd"
            scenario.write_text(
                'func _ready():\n\tload("res://tests/fixtures/cases/sample.v2.ply")\n',
                encoding="utf-8",
            )
            with self.assertRaises(RuntimeError) as caught:
                runtime_validation._direct_floor_governed_fixture_references(
                    "GDScript: nested", scenario
                )
        self.assertIn("without a positive ASSET_MIN_SPLAT_COUNTS floor", str(caught.exception))
        self.assertIn("sample.v2.ply", str(caught.exception))

    def test_a_governed_reference_is_still_accepted(self) -> None:
        """Discrimination: the declared corpus must keep passing."""
        governed = sorted(runtime_validation.ASSET_MIN_SPLAT_COUNTS)[0]
        with tempfile.TemporaryDirectory() as tmp:
            scenario = Path(tmp) / "scenario.gd"
            scenario.write_text(f'func _ready():\n\tload("{governed}")\n', encoding="utf-8")
            found = runtime_validation._direct_floor_governed_fixture_references(
                "GDScript: governed", scenario
            )
        self.assertEqual(found, {governed})


    def test_a_quoted_path_containing_spaces_is_seen(self) -> None:
        """#934 review round 6: a legal quoted path may contain spaces.

        The whitespace-terminated pattern stopped before `.ply`, so
        `res://tests/fixtures/cases/sample data.ply` matched nothing and the
        reference was invisible to the floor contract -- the same bypass the
        nested-path fix closed, one character further along.
        """
        prep = self._prep()
        source = 'const ASSET := "res://tests/fixtures/cases/sample data.ply"'
        self.assertEqual(
            prep.fixture_references_in(source),
            ["res://tests/fixtures/cases/sample data.ply"],
            "a quoted fixture path containing a space was invisible",
        )

        with tempfile.TemporaryDirectory() as tmp:
            scenario = Path(tmp) / "scenario.gd"
            scenario.write_text(f"func _ready():\n\tload({source})\n", encoding="utf-8")
            with self.assertRaises(RuntimeError) as caught:
                runtime_validation._direct_floor_governed_fixture_references(
                    "GDScript: spaced", scenario
                )
        self.assertIn("sample data.ply", str(caught.exception))

    def test_an_unquoted_reference_is_still_seen(self) -> None:
        """The fallback half of the reader had no test of its own.

        Quoted values cover GDScript and `.tscn`; the whitespace-terminated half
        is what sees a reference written without quotes -- in a comment, or in a
        value a scene file leaves bare. Removing that half entirely broke no test,
        so it could have been dropped as dead code while the guard quietly stopped
        governing those references.
        """
        prep = self._prep()
        governed = sorted(runtime_validation.ASSET_MIN_SPLAT_COUNTS)[0]
        self.assertEqual(
            prep.fixture_references_in(f"# regenerate {governed} before running"),
            [governed],
            "an unquoted fixture reference was invisible to the reader",
        )
        self.assertEqual(
            prep.fixture_references_in(f"path={governed} # bare tscn-style value"),
            [governed],
        )

    def test_the_reader_does_not_swallow_the_surrounding_line(self) -> None:
        """Discrimination: reading whole quoted values must not read whole lines.

        A reader that took everything up to `.ply` would turn prose into a
        reference, and every scenario would then fail on the no-positive-floor
        branch instead.
        """
        prep = self._prep()
        governed = sorted(runtime_validation.ASSET_MIN_SPLAT_COUNTS)[0]
        self.assertEqual(
            prep.fixture_references_in(f'\tvar path = "{governed}"  # trailing note'),
            [governed],
        )
        self.assertEqual(
            prep.fixture_references_in(
                f'load("{governed}")\n\tload("res://other/place/x.ply")'
            ),
            [governed],
        )
        self.assertEqual(
            prep.fixture_references_in("# the fixtures live under res://tests/fixtures/"),
            [],
        )

    def test_both_consumers_read_through_the_shared_reader(self) -> None:
        """A second way of reading references is a second answer to govern by."""
        import importlib.util

        prep = self._prep()
        spec = importlib.util.spec_from_file_location(
            "_bench_path_guard_reader",
            ROOT / "tests" / "runtime" / "check_benchmark_asset_paths.py",
        )
        guard = importlib.util.module_from_spec(spec)
        sys.modules.setdefault(spec.name, guard)
        spec.loader.exec_module(guard)
        self.assertIs(
            guard.fixture_references_in,
            runtime_validation.fixture_references_in,
            "the two guards read references through different readers",
        )
        self.assertEqual(
            guard.fixture_references_in.__code__.co_filename,
            prep.fixture_references_in.__code__.co_filename,
            "the shared reader is not the one prepare_synthetic_assets defines",
        )

        source = ROOT / "tests" / "runtime" / "run_runtime_validation.py"
        text = source.read_text(encoding="utf-8")
        self.assertIn(
            "fixture_references_in(text)",
            text,
            "the runtime contract stopped reading references through the shared reader",
        )


class PrepFailuresKeepTheirDiagnostics(unittest.TestCase):
    """#934 review: the useful half of a prep failure is not its first line.

    `ensure_synthetic_assets()` reduced everything the prep printed to one line.
    The fixture-floor report names the offending fixture and its actual/required
    counts on the lines AFTER its heading, and an uncaught exception puts
    `Traceback (most recent call last):` first and the exception itself last, so
    the single line that survived was the useless half of both.
    """

    def _fail_prep(self, stdout: str = "", stderr: str = "", code: int = 1):
        buffer = io.StringIO()
        completed = mock.Mock(returncode=code, stdout=stdout, stderr=stderr)
        with mock.patch.object(runtime_validation.subprocess, "run", return_value=completed):
            with contextlib.redirect_stdout(buffer):
                with self.assertRaises(RuntimeError) as caught:
                    runtime_validation.ensure_synthetic_assets("godot")
        return buffer.getvalue(), str(caught.exception)

    def test_the_floor_report_survives_in_full(self) -> None:
        stdout = "\n".join(
            [
                "[prepare_synthetic_assets] the producer ran but its output does not "
                "meet the fixture floors:",
                "  - synthetic_sphere.ply: 512 splats, floor is 2048",
                "  nothing was published; the fixtures already in the workspace are "
                "untouched and still usable",
            ]
        )
        printed, detail = self._fail_prep(stdout=stdout)
        self.assertIn("synthetic_sphere.ply", printed)
        self.assertIn("512 splats, floor is 2048", printed)
        self.assertIn("nothing was published", printed)
        self.assertIn("does not meet the fixture floors", detail)

    def test_a_traceback_reports_the_exception_not_the_banner(self) -> None:
        stderr = "\n".join(
            [
                "Traceback (most recent call last):",
                '  File "prepare_synthetic_assets.py", line 1, in <module>',
                "    main()",
                "PermissionError: [Errno 13] Permission denied: 'tests/fixtures'",
            ]
        )
        printed, detail = self._fail_prep(stderr=stderr)
        self.assertIn("PermissionError", detail)
        self.assertNotIn("Traceback (most recent call last):", detail)
        self.assertIn("main()", printed, "the traceback body was discarded")

    def test_the_low_fidelity_notice_still_does_not_become_the_cause(self) -> None:
        """#969 review: the reason stderr wins must survive.

        The prep can print its low-fidelity warning to stdout before it does any
        file work, so the first stdout line may be that warning even when prep died
        of something else entirely.
        """
        stdout = "[prepare_synthetic_assets] WARNING: LOW-FIDELITY FIXTURES\nlater line\n"
        stderr = "OSError: disk full\n"
        _printed, detail = self._fail_prep(stdout=stdout, stderr=stderr)
        self.assertIn("disk full", detail)
        self.assertNotIn("LOW-FIDELITY", detail)

    def test_an_empty_failure_still_names_the_exit_code(self) -> None:
        """Discrimination: with nothing said, the code is what there is to report."""
        _printed, detail = self._fail_prep(code=3)
        self.assertIn("exit code 3", detail)

    def test_a_successful_prep_prints_no_diagnostics(self) -> None:
        """Discrimination: the replay must not fire on success."""
        buffer = io.StringIO()
        completed = mock.Mock(returncode=0, stdout="all good\n", stderr="")
        with mock.patch.object(runtime_validation.subprocess, "run", return_value=completed):
            with contextlib.redirect_stdout(buffer):
                runtime_validation.ensure_synthetic_assets("godot")
        self.assertNotIn("synthetic asset prep stdout", buffer.getvalue())


class ProjectPathContainmentIsEnforcedTests(unittest.TestCase):
    """#934 review round 8: the containment guard had no test at all.

    `--project-path` decides where Godot resolves `res://tests/fixtures/...`, and
    the floor check only validates the two roots in
    `ASSET_CONSUMER_PROJECT_ROOTS`. Pointed anywhere else, a selected fixture
    consumer runs against fixtures no floor was enforced on while the floor check
    reports green about two copies nobody loaded. The refusal that prevents this
    was already implemented -- and deleting it outright broke no test, which is
    the "guard wired to nothing" shape this repository treats as a defect.
    """

    def _run_main(self, project_path: "str | None"):
        prepared: list[str] = []
        with tempfile.TemporaryDirectory() as raw_td:
            argv = [
                "run_runtime_validation.py",
                "--godot-binary",
                "C:/godot/bin/godot.exe",
                "--profile",
                "headless-ci",
                "--skip-cpp",
                "--gd-test",
                "World Streaming Gate",
                "--report-path",
                str(Path(raw_td) / "report.json"),
            ]
            if project_path is not None:
                argv += ["--project-path", project_path]
            buffer = io.StringIO()
            with mock.patch.object(sys, "argv", argv), \
                    mock.patch.object(
                        runtime_validation,
                        "ensure_synthetic_assets",
                        side_effect=lambda binary: prepared.append(binary),
                    ), \
                    mock.patch.object(runtime_validation, "run_gd_tests", return_value=[_passed_result()]), \
                    contextlib.redirect_stdout(buffer):
                code = runtime_validation.main()
        return code, prepared, buffer.getvalue()

    def test_a_foreign_project_path_is_refused_before_any_preparation(self) -> None:
        with tempfile.TemporaryDirectory() as elsewhere:
            code, prepared, output = self._run_main(elsewhere)
        self.assertEqual(
            code,
            1,
            "a fixture consumer was allowed to run under a project root whose "
            "fixtures no floor was enforced on",
        )
        self.assertIn("is outside the project roots", output)
        self.assertEqual(
            prepared, [], "fixtures were prepared for a root the floor check ignores"
        )

    def test_a_validated_project_path_still_runs(self) -> None:
        """Discrimination: the canonical test project must remain usable.

        Without this, the refusal above is satisfied by rejecting every
        --project-path, which would break the documented runtime invocation.
        """
        validated = str(
            (ROOT / "tests" / "examples" / "godot" / "test_project").resolve()
        )
        code, prepared, _output = self._run_main(validated)
        self.assertEqual(code, 0, "the canonical test project was refused")
        self.assertEqual(
            prepared, ["C:/godot/bin/godot.exe"], "fixture preparation did not run"
        )


class SyntheticAssetFloorWiringTests(unittest.TestCase):
    def test_prep_command_requires_floors_and_forwards_the_binary(self) -> None:
        completed = mock.Mock(returncode=0, stdout="", stderr="")
        with mock.patch.object(runtime_validation.subprocess, "run", return_value=completed) as run:
            runtime_validation.ensure_synthetic_assets("C:/godot/bin/godot.exe")

        command = run.call_args.args[0]
        self.assertIn("--require-asset-floors", command)
        self.assertEqual(command[-2:], ["--godot-binary", "C:/godot/bin/godot.exe"])

    def test_selected_fixture_consumer_passes_binary_to_asset_prep(self) -> None:
        calls: list[str] = []
        with tempfile.TemporaryDirectory() as raw_td:
            argv = [
                "run_runtime_validation.py",
                "--godot-binary",
                "C:/godot/bin/godot.exe",
                "--profile",
                "headless-ci",
                "--skip-cpp",
                "--gd-test",
                "World Streaming Gate",
                "--report-path",
                str(Path(raw_td) / "report.json"),
            ]
            with mock.patch.object(sys, "argv", argv), \
                    mock.patch.object(
                        runtime_validation,
                        "ensure_synthetic_assets",
                        side_effect=lambda binary: calls.append(binary),
                    ), \
                    mock.patch.object(runtime_validation, "run_gd_tests", return_value=[_passed_result()]), \
                    contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(runtime_validation.main(), 0)

        self.assertEqual(calls, ["C:/godot/bin/godot.exe"])

    def test_cpp_only_skip_gd_reaches_harness_without_asset_prep(self) -> None:
        with tempfile.TemporaryDirectory() as raw_td:
            argv = [
                "run_runtime_validation.py",
                "--godot-binary",
                "C:/definitely/missing/godot.exe",
                "--profile",
                "headless-ci",
                "--cpp-test",
                "Runtime Modifications",
                "--skip-gd",
                "--report-path",
                str(Path(raw_td) / "report.json"),
            ]
            with mock.patch.object(sys, "argv", argv), \
                    mock.patch.object(runtime_validation, "ensure_synthetic_assets") as prep, \
                    mock.patch.object(runtime_validation, "run_cpp_harnesses", return_value=[_passed_result()]) as cpp, \
                    contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(runtime_validation.main(), 0)

        prep.assert_not_called()
        cpp.assert_called_once()

    def test_selected_non_fixture_gd_test_does_not_prepare_assets(self) -> None:
        with tempfile.TemporaryDirectory() as raw_td:
            argv = [
                "run_runtime_validation.py",
                "--godot-binary",
                "C:/definitely/missing/godot.exe",
                "--profile",
                "headless-ci",
                "--skip-cpp",
                "--gd-test",
                "Engine Capability Sanity",
                "--report-path",
                str(Path(raw_td) / "report.json"),
            ]
            with mock.patch.object(sys, "argv", argv), \
                    mock.patch.object(runtime_validation, "ensure_synthetic_assets") as prep, \
                    mock.patch.object(runtime_validation, "run_gd_tests", return_value=[_passed_result()]) as gd, \
                    contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(runtime_validation.main(), 0)

        prep.assert_not_called()
        gd.assert_called_once()

    def test_future_cpp_fixture_consumer_is_not_exempt(self) -> None:
        with tempfile.TemporaryDirectory() as raw_td:
            source = Path(raw_td) / "future_fixture_consumer.cpp"
            source.write_text(
                'constexpr auto asset = "res://tests/fixtures/test_splats.ply";\n',
                encoding="utf-8",
            )
            with mock.patch.dict(
                runtime_validation.CPP_TESTS,
                {"Future Fixture Consumer": source},
            ), self.assertRaisesRegex(RuntimeError, "incomplete or stale"):
                runtime_validation._floor_governed_fixture_consumers(
                    {"C++: Future Fixture Consumer": source}
                )

    def test_ad_hoc_gd_script_with_composed_path_preflights_conservatively(self) -> None:
        with tempfile.TemporaryDirectory(dir=runtime_validation.RUNTIME_DIR) as raw_script_dir, \
                tempfile.TemporaryDirectory() as raw_report_dir:
            script = Path(raw_script_dir) / "test_composed_fixture_path.gd"
            script.write_text(
                'const ASSET := "res://tests/fixtures/" + "test_splats.ply"\n',
                encoding="utf-8",
            )
            argv = [
                "run_runtime_validation.py",
                "--godot-binary",
                "C:/godot/bin/godot.exe",
                "--profile",
                "headless-ci",
                "--skip-cpp",
                "--gd-script",
                str(script.relative_to(runtime_validation.ROOT)),
                "--report-path",
                str(Path(raw_report_dir) / "report.json"),
            ]
            with mock.patch.object(sys, "argv", argv), \
                    mock.patch.object(runtime_validation, "ensure_synthetic_assets") as prep, \
                    mock.patch.object(runtime_validation, "run_gd_tests", return_value=[_passed_result()]), \
                    contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(runtime_validation.main(), 0)

        prep.assert_called_once_with("C:/godot/bin/godot.exe")

    def test_registered_contract_covers_indirect_fixture_dependency(self) -> None:
        name = "GDScript: Engine Capability Sanity"
        source = runtime_validation.GDS_TESTS["Engine Capability Sanity"]
        indirect_contract = runtime_validation.ScenarioFixtureContract(
            source=source,
            fixtures=("res://tests/fixtures/test_splats.ply",),
        )
        with mock.patch.dict(
            runtime_validation.SCENARIO_FIXTURE_CONTRACTS,
            {name: indirect_contract},
        ):
            consumers = runtime_validation._floor_governed_fixture_consumers(
                {name: source}
            )

        self.assertEqual(consumers[name], indirect_contract.fixtures)

    def test_unselected_registered_direct_reference_drift_fails_guard(self) -> None:
        with tempfile.TemporaryDirectory() as raw_td:
            source = Path(raw_td) / "unselected_contract_drift.gd"
            source.write_text(
                'const ASSET := "res://tests/fixtures/test_splats.ply"\n',
                encoding="utf-8",
            )
            name = "GDScript: Unselected Contract Drift"
            with mock.patch.dict(
                runtime_validation.GDS_TESTS,
                {"Unselected Contract Drift": source},
            ), mock.patch.dict(
                runtime_validation.SCENARIO_FIXTURE_CONTRACTS,
                {name: runtime_validation.ScenarioFixtureContract(source, ())},
            ), self.assertRaisesRegex(RuntimeError, "missing from"):
                runtime_validation._floor_governed_fixture_consumers({})

    def test_selected_unfloored_fixture_reference_fails_closed(self) -> None:
        with tempfile.TemporaryDirectory() as raw_td:
            source = Path(raw_td) / "unfloored_consumer.gd"
            source.write_text(
                'const ASSET := "res://tests/fixtures/unfloored.ply"\n',
                encoding="utf-8",
            )
            with self.assertRaisesRegex(RuntimeError, "without a positive"):
                runtime_validation._floor_governed_fixture_consumers(
                    {"GDScript: Unfloored Consumer": source}
                )

    def test_list_profiles_does_not_require_or_generate_fixtures(self) -> None:
        argv = ["run_runtime_validation.py", "--list-profiles"]
        with mock.patch.object(sys, "argv", argv), \
                mock.patch.object(runtime_validation, "ensure_synthetic_assets") as prep, \
                contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(runtime_validation.main(), 0)
        prep.assert_not_called()


def _without_cpp_comments(text: str) -> str:
    return re.sub(r"/\*.*?\*/|//[^\n]*", "", text, flags=re.DOTALL)


def _canonical_deadline_placement_errors(script: str) -> list[str]:
    """Return structural errors that could let an over-budget frame pass."""
    run_body = script.split("func _run() -> void:", 1)[1].split("\n\nfunc _read_renderer_stats", 1)[0]
    proof_loop = run_body.split(
        "\twhile Time.get_ticks_msec() < proof_deadline_msec:", 1
    )[1].split("\n\n\tif stage_failure_seen:", 1)[0]
    lines = proof_loop.splitlines()
    deadline_check = "if Time.get_ticks_msec() >= proof_deadline_msec:"
    errors: list[str] = []

    expected_await_guards = (
        ("\t\tawait process_frame", f"\t\t{deadline_check}"),
        ("\t\t\tawait RenderingServer.frame_post_draw", f"\t\t\t{deadline_check}"),
    )
    for await_line, expected_guard in expected_await_guards:
        await_indices = [index for index, line in enumerate(lines) if line == await_line]
        if len(await_indices) != 1:
            errors.append(f"expected exactly one proof-loop {await_line.strip()!r}")
            continue
        guard_index = await_indices[0] + 1
        if guard_index >= len(lines) or lines[guard_index] != expected_guard:
            errors.append(f"{await_line.strip()} must be followed immediately by the deadline check")
            continue
        guard_indent = len(expected_guard) - len(expected_guard.lstrip("\t"))
        guard_body = []
        for line in lines[guard_index + 1 :]:
            if line and len(line) - len(line.lstrip("\t")) <= guard_indent:
                break
            guard_body.append(line)
        direct_break = "\t" * (guard_indent + 1) + "break"
        if direct_break not in guard_body:
            errors.append(f"the deadline check after {await_line.strip()} must break the proof loop")

    pass_indices = [index for index, line in enumerate(lines) if line.startswith("\t\t\t_pass(")]
    if len(pass_indices) != 1:
        errors.append("expected exactly one passing terminal in the proof loop")
    else:
        pass_index = pass_indices[0]
        expected_terminal_guard = [f"\t\t\t{deadline_check}", "\t\t\t\tbreak"]
        if lines[max(0, pass_index - 2) : pass_index] != expected_terminal_guard:
            errors.append("the passing terminal must be immediately bound by a deadline check")

    if proof_loop.count(deadline_check) != 3:
        errors.append("the proof loop must contain exactly the two post-await and one pre-pass deadline checks")
    return errors


def _canonical_success_guard_errors(script: str) -> list[str]:
    """Return errors that could permit proof after a latched stage failure."""
    run_body = script.split("func _run() -> void:", 1)[1].split("\n\nfunc _read_renderer_stats", 1)[0]
    proof_loop = run_body.split(
        "\twhile Time.get_ticks_msec() < proof_deadline_msec:", 1
    )[1].split("\n\n\tif stage_failure_seen:", 1)[0]
    lines = proof_loop.splitlines()
    pass_indices = [index for index, line in enumerate(lines) if line.startswith("\t\t\t_pass(")]
    if len(pass_indices) != 1:
        return ["expected exactly one passing terminal in the proof loop"]

    success_guard = next(
        (line for line in reversed(lines[: pass_indices[0]]) if line.startswith("\t\tif ")),
        "",
    )
    expected_guard = (
        "\t\tif not stage_failure_seen and visible >= MIN_VISIBLE_SPLATS "
        "and visual_ok and _rendered_content_ok():"
    )
    if success_guard != expected_guard:
        return ["the passing branch must require the complete fail-closed success predicate"]

    if run_body.count("\tvar stage_failure_seen := false") != 1:
        return ["the stage-failure latch must be initialized exactly once"]
    expected_updates = [
        "\t\tstage_failure_seen = stage_failure_seen or _stage_failed(stats)",
        "\t\t\tstage_failure_seen = stage_failure_seen or _stage_failed(post_draw_stats)",
    ]
    actual_updates = [
        line
        for line in run_body.splitlines()
        if re.match(r"^\s*stage_failure_seen\s*[|&^+*/-]?=", line)
    ]
    if actual_updates != expected_updates:
        return ["the stage-failure latch must only be updated monotonically from renderer-stage failures"]
    return []


def _canonical_post_draw_stage_resample_errors(script: str) -> list[str]:
    """Return errors that could hide a failure in the just-drawn frame."""
    run_body = script.split("func _run() -> void:", 1)[1].split("\n\nfunc _read_renderer_stats", 1)[0]
    proof_loop = run_body.split(
        "\twhile Time.get_ticks_msec() < proof_deadline_msec:", 1
    )[1].split("\n\n\tif stage_failure_seen:", 1)[0]
    post_draw = proof_loop.split("\t\t\tawait RenderingServer.frame_post_draw", 1)[1]
    before_capture = post_draw.split("\t\t\tvar image := _capture_viewport()", 1)[0]
    required_block = (
        "\t\t\tvar post_draw_stats := _read_renderer_stats()\n"
        "\t\t\t_update_stage_metrics(post_draw_stats)\n"
        "\t\t\tstage_failure_seen = stage_failure_seen or _stage_failed(post_draw_stats)"
    )
    if required_block not in before_capture:
        return ["the drawn frame's stage status must be sampled and latched before visual proof"]
    return []


def _canonical_elapsed_accounting_errors(script: str) -> list[str]:
    """Return errors when viewport work is omitted from elapsed proof time."""
    run_body = script.split("func _run() -> void:", 1)[1].split("\n\nfunc _read_renderer_stats", 1)[0]
    proof_loop = run_body.split(
        "\twhile Time.get_ticks_msec() < proof_deadline_msec:", 1
    )[1].split("\n\n\tif stage_failure_seen:", 1)[0]
    success_guard = (
        "\t\tif not stage_failure_seen and visible >= MIN_VISIBLE_SPLATS "
        "and visual_ok and _rendered_content_ok():"
    )
    before_success = proof_loop.split(success_guard, 1)[0]
    required_refresh = '\t\tmetrics["proof_elapsed_msec"] = Time.get_ticks_msec() - proof_started_msec'
    if before_success.rstrip().splitlines()[-1] != required_refresh:
        return ["elapsed proof time must be refreshed after viewport analysis and immediately before success evaluation"]
    return []


class RenderedContentBindingContractTests(unittest.TestCase):
    """#941: the fail-closed renderer predicate must be script-reachable.

    The canonical runtime scenario already requires both probe availability and
    observed content. These source checks pin the public binding that lets the
    scenario call the production C++ predicate; deleting only that binding must
    make this suite fail before a costly runtime lane is attempted.
    """

    def test_existing_cpp_predicate_is_bound_once_for_gdscript(self) -> None:
        header = RENDERER_HEADER.read_text(encoding="utf-8")
        self.assertIn("bool has_rendered_content() const override;", header)

        bindings = _without_cpp_comments(BINDINGS.read_text(encoding="utf-8"))
        pattern = re.compile(
            r'ClassDB::bind_method\(\s*D_METHOD\(\s*"has_rendered_content"\s*\)\s*,\s*'
            r'&GaussianSplatRenderer::has_rendered_content\s*\)\s*;'
        )
        self.assertEqual(
            len(pattern.findall(bindings)),
            1,
            "has_rendered_content must have exactly one active ClassDB binding to the existing predicate",
        )

    def test_script_visible_predicate_is_documented(self) -> None:
        documentation = RENDERER_DOC.read_text(encoding="utf-8")
        self.assertEqual(
            len(re.findall(r'<method\s+name="has_rendered_content"\s*>', documentation)),
            1,
            "GaussianSplatRenderer must document the script-visible has_rendered_content method exactly once",
        )

    def test_canonical_proof_uses_a_monotonic_wall_clock_deadline(self) -> None:
        script = CANONICAL_RENDER_PROOF.read_text(encoding="utf-8")
        self.assertNotIn(
            "MAX_PROOF_FRAMES",
            script,
            "rendered-content proof must not expire according to runner-dependent frame throughput",
        )
        self.assertRegex(script, r"const PROOF_TIMEOUT_MSEC\s*:=\s*[1-9][0-9_]*")
        self.assertRegex(
            script,
            r"var proof_started_msec\s*:=\s*Time\.get_ticks_msec\(\)",
        )
        self.assertRegex(
            script,
            r"var proof_deadline_msec\s*:=\s*proof_started_msec\s*\+\s*PROOF_TIMEOUT_MSEC",
        )
        self.assertRegex(
            script,
            r"while Time\.get_ticks_msec\(\)\s*<\s*proof_deadline_msec:",
            "canonical proof must keep pumping frames until success or its monotonic deadline",
        )
        self.assertEqual(
            _canonical_deadline_placement_errors(script),
            [],
            "deadline checks must bind both proof-loop awaits and the sole passing terminal",
        )
        self.assertEqual(
            _canonical_success_guard_errors(script),
            [],
            "the passing terminal must be unreachable after any renderer-stage failure",
        )
        self.assertEqual(
            _canonical_post_draw_stage_resample_errors(script),
            [],
            "the just-drawn frame's stage status must be sampled before visual proof can pass",
        )
        self.assertEqual(
            _canonical_elapsed_accounting_errors(script),
            [],
            "elapsed proof time must include viewport capture and visual analysis",
        )
        run_body = script.split("func _run() -> void:", 1)[1].split("\n\nfunc _read_renderer_stats", 1)[0]
        self.assertEqual(
            len(re.findall(r"^\s*_pass\(", run_body, flags=re.MULTILINE)),
            1,
            "only the in-budget conjunctive branch may emit a passing terminal",
        )
        self.assertIn(
            '_fail("Canonical node asset proof exceeded its wall-clock deadline.")',
            run_body,
            "deadline exhaustion must end fail-closed instead of falling through to pass",
        )

    def test_deadline_placement_contract_rejects_misplaced_checks_even_when_count_is_unchanged(self) -> None:
        script = CANONICAL_RENDER_PROOF.read_text(encoding="utf-8")
        deadline_check = "if Time.get_ticks_msec() >= proof_deadline_msec:"
        process_guard = (
            f"\t\tawait process_frame\n\t\t{deadline_check}\n"
            '\t\t\tmetrics["proof_elapsed_msec"] = Time.get_ticks_msec() - proof_started_msec\n'
            "\t\t\tbreak"
        )
        frame_post_draw_guard = (
            f"\t\t\tawait RenderingServer.frame_post_draw\n\t\t\t{deadline_check}\n"
            '\t\t\t\tmetrics["proof_elapsed_msec"] = Time.get_ticks_msec() - proof_started_msec\n'
            "\t\t\t\tbreak"
        )
        terminal_guard = f"\t\t\t{deadline_check}\n\t\t\t\tbreak\n\t\t\t_pass("
        duplicated_terminal_guard = f"\t\t\t{deadline_check}\n\t\t\t\tbreak\n{terminal_guard}"

        process_mutated = script.replace(
            process_guard,
            "\t\tawait process_frame",
            1,
        ).replace(terminal_guard, duplicated_terminal_guard, 1)
        frame_post_draw_mutated = script.replace(
            frame_post_draw_guard,
            "\t\t\tawait RenderingServer.frame_post_draw",
            1,
        ).replace(terminal_guard, duplicated_terminal_guard, 1)
        terminal_mutated = script.replace(
            process_guard,
            f"{process_guard}\n\t\t{deadline_check}\n\t\t\tbreak",
            1,
        ).replace(terminal_guard, "\t\t\t_pass(", 1)
        nested_break_mutated = script.replace(
            "\t\t\tmetrics[\"proof_elapsed_msec\"] = Time.get_ticks_msec() - proof_started_msec\n"
            "\t\t\tbreak",
            "\t\t\tmetrics[\"proof_elapsed_msec\"] = Time.get_ticks_msec() - proof_started_msec\n"
            "\t\t\tif false:\n"
            "\t\t\t\tbreak",
            1,
        )

        mutations = (
            ("process_frame", process_mutated, "process_frame must be followed immediately"),
            ("frame_post_draw", frame_post_draw_mutated, "frame_post_draw must be followed immediately"),
            ("passing terminal", terminal_mutated, "passing terminal must be immediately bound"),
            ("nested deadline break", nested_break_mutated, "must break the proof loop"),
        )
        for label, mutated, expected_error in mutations:
            with self.subTest(label=label):
                self.assertEqual(
                    mutated.count(deadline_check),
                    3,
                    "negative control must retain the old count-based contract",
                )
                errors = _canonical_deadline_placement_errors(mutated)
                self.assertTrue(
                    any(expected_error in error for error in errors),
                    f"placement contract accepted a deadline check moved away from {label}: {errors}",
                )

    def test_success_guard_rejects_a_latched_stage_failure(self) -> None:
        script = CANONICAL_RENDER_PROOF.read_text(encoding="utf-8")
        mutated = script.replace(
            "if not stage_failure_seen and visible >= MIN_VISIBLE_SPLATS",
            "if visible >= MIN_VISIBLE_SPLATS",
            1,
        )

        self.assertNotEqual(mutated, script, "negative control must remove the stage-failure guard")
        self.assertTrue(
            _canonical_success_guard_errors(mutated),
            "success contract accepted proof after a latched renderer-stage failure",
        )

    def test_success_guard_rejects_a_bypassing_or_predicate(self) -> None:
        script = CANONICAL_RENDER_PROOF.read_text(encoding="utf-8")
        mutated = script.replace(
            "if not stage_failure_seen and visible >= MIN_VISIBLE_SPLATS",
            "if true or not stage_failure_seen and visible >= MIN_VISIBLE_SPLATS",
            1,
        )

        self.assertNotEqual(mutated, script, "negative control must inject a bypassing success route")
        self.assertTrue(
            _canonical_success_guard_errors(mutated),
            "success contract accepted a predicate that bypasses the latched stage failure",
        )

    def test_success_guard_rejects_a_failure_latch_reset(self) -> None:
        script = CANONICAL_RENDER_PROOF.read_text(encoding="utf-8")
        success_guard = (
            "\t\tif not stage_failure_seen and visible >= MIN_VISIBLE_SPLATS "
            "and visual_ok and _rendered_content_ok():"
        )
        mutated = script.replace(
            success_guard,
            "\t\tstage_failure_seen = false\n" + success_guard,
            1,
        )

        self.assertNotEqual(mutated, script, "negative control must reset the latched stage failure")
        self.assertTrue(
            _canonical_success_guard_errors(mutated),
            "success contract accepted proof after resetting the latched stage failure",
        )

    def test_post_draw_stage_failure_resample_cannot_be_removed(self) -> None:
        script = CANONICAL_RENDER_PROOF.read_text(encoding="utf-8")
        test_source = Path(__file__).read_text(encoding="utf-8")
        canonical_contract = test_source.split(
            "    def test_canonical_proof_uses_a_monotonic_wall_clock_deadline", 1
        )[1].split("\n    def ", 1)[0]
        self.assertIn(
            "_canonical_post_draw_stage_resample_errors(script)",
            canonical_contract,
            "post-draw stage guard must remain wired to the production proof script",
        )
        mutated = script.replace(
            "\t\t\tstage_failure_seen = stage_failure_seen or _stage_failed(post_draw_stats)\n",
            "",
            1,
        )

        self.assertNotEqual(mutated, script, "negative control must remove the post-draw failure latch")
        self.assertTrue(
            _canonical_post_draw_stage_resample_errors(mutated),
            "post-draw contract accepted visual proof without latching the completed frame's stage status",
        )

    def test_deadline_success_and_elapsed_guards_remain_wired_to_production_proof(self) -> None:
        test_source = Path(__file__).read_text(encoding="utf-8")
        canonical_contract = test_source.split(
            "    def test_canonical_proof_uses_a_monotonic_wall_clock_deadline", 1
        )[1].split("\n    def ", 1)[0]
        required_calls = (
            "_canonical_deadline_placement_errors(script)",
            "_canonical_success_guard_errors(script)",
            "_canonical_elapsed_accounting_errors(script)",
        )
        for required_call in required_calls:
            with self.subTest(required_call=required_call):
                self.assertIn(
                    required_call,
                    canonical_contract,
                    "structural proof guard must remain wired to the production proof script",
                )

    def test_elapsed_accounting_cannot_precede_viewport_analysis(self) -> None:
        script = CANONICAL_RENDER_PROOF.read_text(encoding="utf-8")
        refresh = '\t\tmetrics["proof_elapsed_msec"] = Time.get_ticks_msec() - proof_started_msec\n'
        success_guard = (
            "\t\tif not stage_failure_seen and visible >= MIN_VISIBLE_SPLATS "
            "and visual_ok and _rendered_content_ok():"
        )
        mutated = script.replace(refresh + success_guard, success_guard, 1)

        self.assertNotEqual(mutated, script, "negative control must remove the post-analysis elapsed refresh")
        self.assertTrue(
            _canonical_elapsed_accounting_errors(mutated),
            "elapsed accounting contract accepted a refresh that excludes viewport analysis",
        )


def _result(name: str, metrics: dict[str, object], status: str = "passed"):
    return runtime_validation.TestResult(
        name=name,
        command=["godot", "--script", "test.gd"],
        duration=0.1,
        exit_code=0,
        stdout="",
        stderr="",
        status=status,
        reasons=[],
        metrics=metrics,
    )


class RuntimeRendererProofContractTests(unittest.TestCase):
    def test_required_renderer_proof_passes_with_canonical_pass(self) -> None:
        summary = runtime_validation._build_renderer_proof_summary(
            [
                _result(
                    "Canonical Node Asset Render",
                    {
                        "renderer_proof_kind": "canonical_node_asset",
                        "renderer_proof_status": "passed",
                        "asset_path": "res://tests/fixtures/test_splats.ply",
                        "visible_splats_max": 1024,
                        "visual_luma_variance_max": 0.01,
                    },
                )
            ],
            required=True,
        )

        self.assertEqual(summary["status"], "passed")
        self.assertEqual(summary["passed"], 1)
        self.assertEqual(summary["failure_reasons"], [])

    def test_proof_metrics_without_completion_cannot_claim_success(self) -> None:
        metrics = {"renderer_proof_kind": "canonical_node_asset", "renderer_proof_status": "passed"}
        for status in ("failed", "skipped", runtime_validation.NO_COMPLETION_MARKER_STATUS):
            with self.subTest(status=status):
                result = _result("Canonical Node Asset Render", metrics, status=status)
                summary = runtime_validation._build_renderer_proof_summary([result], required=True)
                self.assertEqual(summary["status"], "failed")
                self.assertEqual(summary["passed"], 0)

    def test_required_renderer_proof_fails_when_unavailable(self) -> None:
        summary = runtime_validation._build_renderer_proof_summary(
            [
                _result(
                    "Canonical Node Asset Render",
                    {
                        "renderer_proof_kind": "canonical_node_asset",
                        "renderer_proof_status": "skipped_unavailable",
                        "reason": "local RenderingDevice required",
                    },
                    status="skipped",
                )
            ],
            required=True,
        )

        self.assertEqual(summary["status"], "failed")
        self.assertEqual(summary["passed"], 0)
        self.assertEqual(summary["unavailable"], 1)
        self.assertTrue(summary["failure_reasons"])

    def test_required_renderer_proof_fails_without_proof_metrics(self) -> None:
        summary = runtime_validation._build_renderer_proof_summary(
            [_result("Unrelated Runtime Test", {"status": "passed"})],
            required=True,
        )

        self.assertEqual(summary["status"], "failed")
        self.assertEqual(summary["total"], 0)
        self.assertTrue(any("No renderer proof metrics" in reason for reason in summary["failure_reasons"]))

    def test_summary_schema_accepts_renderer_proof_object(self) -> None:
        summary = {
            "total": 1,
            "passed": 1,
            "failed": 0,
            "skipped": 0,
            "no_completion_marker": 0,
            "duration": 0.1,
            "tests": [
                {
                    "name": "Canonical Node Asset Render",
                    "status": "passed",
                    "reasons": [],
                    "command": ["godot"],
                    "duration": 0.1,
                    "exit_code": 0,
                    "metrics": {},
                    "completion": {"marker_present": True, "assertions": 3},
                    "output_tail": [],
                }
            ],
            "renderer_proof": runtime_validation._build_renderer_proof_summary([], required=False),
        }

        self.assertEqual(runtime_validation._validate_summary_schema(summary), [])


class RuntimeCrashDiagnosticRetentionTests(unittest.TestCase):
    """#787: a crashed scenario must keep the output that names why it died.

    The nightly GPU streaming lane died on a fatal out-of-bounds trap. Godot prints the
    identifying diagnostic immediately before aborting, the harness captured it, and the
    summary then dropped it -- reporting instead the FIRST stderr line, a benign startup
    warning. These cases pin the tail so that cannot recur.
    """

    # The real shape of the #787 crash: benign warning first, fatal diagnostic last.
    CRASH_STDERR = "\n".join(
        [
            "ERROR: Can't create an accessibility driver, accessibility support disabled!",
            "WARNING: [Streaming] Clamping effective max chunks from 128 to 48.",
            "FATAL: Index p_index = 4096 is out of bounds (size() = 0).",
            "   at: VectorWriteProxy<PackedGaussian>::operator[] (core/templates/vector.h:54)",
        ]
    )

    def _crashed(self):
        return runtime_validation.TestResult(
            name="GPU Streaming Stress",
            command=["godot", "--script", "test_gpu_streaming_stress.gd"],
            duration=134.4,
            exit_code=3221226505,  # 0xC0000409, the __fastfail(7) exit
            stdout="",
            stderr=self.CRASH_STDERR,
            status="failed",
            reasons=["ERROR: Can't create an accessibility driver, accessibility support disabled!"],
            metrics={},
        )

    def test_crash_summary_retains_the_fatal_line_not_just_the_first(self) -> None:
        summary = runtime_validation.summarise([self._crashed()])
        tail = summary["tests"][0]["output_tail"]

        joined = "\n".join(tail)
        self.assertIn("FATAL: Index p_index = 4096 is out of bounds (size() = 0).", joined)
        self.assertIn("vector.h:54", joined)
        # The laundered first line must not be the only thing preserved.
        self.assertNotEqual(tail, summary["tests"][0]["reasons"])

    def test_passing_scenario_carries_an_empty_tail(self) -> None:
        summary = runtime_validation.summarise([_result("Interactive State", {})])
        self.assertEqual(summary["tests"][0]["output_tail"], [])

    def test_tail_is_bounded(self) -> None:
        noisy = runtime_validation.TestResult(
            name="Noisy",
            command=["godot"],
            duration=1.0,
            exit_code=1,
            stdout="\n".join(f"line {i}" for i in range(500)),
            stderr="FATAL: the last line",
            status="failed",
            reasons=["boom"],
            metrics={},
        )
        tail = noisy.output_tail()
        self.assertLessEqual(len(tail), runtime_validation.OUTPUT_TAIL_LINES)
        self.assertEqual(tail[-1], "FATAL: the last line")

    def test_schema_rejects_a_failed_scenario_with_no_output_tail(self) -> None:
        summary = runtime_validation.summarise([self._crashed()])
        summary["tests"][0]["output_tail"] = []
        errors = runtime_validation._validate_summary_schema(summary)
        self.assertTrue(
            any("output_tail" in error for error in errors),
            f"schema accepted a failed scenario with no retained output: {errors}",
        )

    def test_a_timeout_keeps_and_prints_the_last_output(self) -> None:
        """A scene that hangs must say where: in the result and in the log (#1793)."""
        script = "import sys, time; print('reached part seven', flush=True); print('and an error', file=sys.stderr, flush=True); time.sleep(60)"
        log = io.StringIO()
        with contextlib.redirect_stdout(log):
            result = runtime_validation.run_command("Hanging Scene", [sys.executable, "-c", script], cwd=None, timeout=3)
        self.assertEqual(result.exit_code, 124)
        self.assertEqual(result.reasons, ["Timed out after 3s"])
        for text in ("reached part seven", "and an error"):
            self.assertTrue(any(text in line for line in result.output_tail()), result.output_tail())
            self.assertIn(f"[runtime]   {text}", log.getvalue())

    def test_schema_accepts_a_silent_timeout_with_no_output(self) -> None:
        """A timeout that produced no output is a valid failure, not a schema violation.

        run_command() synthesizes `Timed out after Ns` with exit code 124 and possibly empty
        streams, so requiring a nonempty tail purely because a reason exists would flag every
        silent timeout.
        """
        timed_out = runtime_validation.TestResult(
            name="GPU Streaming Stress",
            command=["godot"],
            duration=300.0,
            exit_code=124,
            stdout="",
            stderr="",
            status="failed",
            reasons=["Timed out after 300s"],
            metrics={},
        )
        summary = runtime_validation.summarise([timed_out])
        self.assertEqual(summary["tests"][0]["output_tail"], [])
        errors = runtime_validation._validate_summary_schema(summary)
        self.assertEqual(
            [e for e in errors if "output_tail" in e],
            [],
            f"silent timeout wrongly rejected: {errors}",
        )

    def test_schema_still_rejects_an_empty_tail_for_a_real_process_exit(self) -> None:
        """The exemption must not swallow the case it was written for."""
        summary = runtime_validation.summarise([self._crashed()])
        summary["tests"][0]["output_tail"] = []
        errors = runtime_validation._validate_summary_schema(summary)
        self.assertTrue(
            any("output_tail" in e for e in errors),
            f"crash exit {summary['tests'][0]['exit_code']} should still require a tail: {errors}",
        )

    def test_schema_rejects_a_missing_output_tail(self) -> None:
        summary = runtime_validation.summarise([self._crashed()])
        del summary["tests"][0]["output_tail"]
        errors = runtime_validation._validate_summary_schema(summary)
        self.assertTrue(
            any("output_tail" in error for error in errors),
            f"schema accepted a summary with no output_tail key: {errors}",
        )


def _raw_result(name: str, *, exit_code: int = 0, stdout: str = "", stderr: str = ""):
    """A result as run_command() returns it: unclassified, status defaults to failed."""
    return runtime_validation.TestResult(
        name=name,
        command=["godot", "--script", "test.gd"],
        duration=0.1,
        exit_code=exit_code,
        stdout=stdout,
        stderr=stderr,
    )


def _passed_result(name: str = "Stubbed Scenario"):
    result = _raw_result(name)
    result.status = "passed"
    return result


def _classify(result, allowlist=None, *, fail_on_skip=True):
    return runtime_validation._classify_result(
        result,
        fail_on_skip=fail_on_skip,
        allow_skip_tests=set(),
        zero_assertion_allowlist=allowlist or {},
    )


MINIMUMS = json.loads(runtime_validation.DEFAULT_SCENARIO_CONFIG.read_text(encoding="utf-8"))["minimum_assertions"]


def _marker(scenario: str, assertions, extra: dict | None = None) -> str:
    payload = {"scenario": scenario, "assertions": assertions}
    payload.update(extra or {})
    return f"{runtime_validation.PASS_MARKER} {json.dumps(payload)}"


def _allow_entry(scenario: str, expires_utc: str = "2999-01-01T00:00:00Z") -> dict:
    return {
        scenario: {
            "scenario": scenario,
            "reason": "test entry",
            "issue_url": "https://github.com/klausi3D/godotGS/issues/891",
            "owner": "test",
            "expires_utc": expires_utc,
        }
    }


class CompletionMarkerClassificationTests(unittest.TestCase):
    """#891: `passed` is reachable only from a valid, correctly-bound marker."""

    def test_clean_exit_without_marker_is_not_passed(self) -> None:
        """The TEST-007 defect shape: prints nothing, exits 0. Must not read as pass.

        Restoring the pre-#891 fall-through (`result.status = "passed"`) turns
        this RED -- mutation direction (a) of the acceptance evidence.
        """
        result = _classify(_raw_result("Interactive State", stdout="ran fine\n"), fail_on_skip=False)
        self.assertEqual(result.status, runtime_validation.NO_COMPLETION_MARKER_STATUS)
        self.assertNotEqual(result.status, "passed")
        self.assertTrue(result.reasons, "advisory result must carry a printed reason")
        self.assertEqual(result.completion.get("marker_present"), False)

    def test_silence_fails_required_checks_even_when_a_skip_would_be_allowed(self) -> None:
        for output in ("", "ran fine\n", "   \n"):
            with self.subTest(output=output):
                result = runtime_validation._classify_result(
                    _raw_result("Interactive State", stdout=output), fail_on_skip=True,
                    allow_skip_tests={"Interactive State"}, zero_assertion_allowlist=_allow_entry("Interactive State"))
                self.assertEqual(result.status, "failed")
                self.assertIs(result.completion["marker_present"], False)
                self.assertIn("completion marker", result.reasons[0])
                summary = runtime_validation.summarise([result])
                self.assertEqual(runtime_validation._validate_summary_schema(summary), [])
                if output.strip():
                    summary["tests"][0]["output_tail"] = []
                    self.assertTrue(runtime_validation._validate_summary_schema(summary))

    def test_valid_marker_is_passed_and_records_assertions(self) -> None:
        result = _classify(
            _raw_result("Interactive State", stdout=_marker("Interactive State", 12) + "\n")
        )
        self.assertEqual(result.status, "passed")
        self.assertEqual(result.completion.get("assertions"), 12)
        self.assertEqual(result.completion.get("marker_present"), True)

    def test_marker_bound_to_another_scenario_fails(self) -> None:
        """A copy-pasted emitter must be loud: the marker is non-transferable."""
        result = _classify(
            _raw_result("Interactive State", stdout=_marker("Engine Capability Sanity", 12))
        )
        self.assertEqual(result.status, "failed")
        self.assertTrue(any("mismatch" in reason for reason in result.reasons))

    def test_malformed_payload_fails(self) -> None:
        result = _classify(
            _raw_result("Interactive State", stdout=f"{runtime_validation.PASS_MARKER} not-json")
        )
        self.assertEqual(result.status, "failed")

    def test_empty_payload_fails(self) -> None:
        result = _classify(_raw_result("Interactive State", stdout=runtime_validation.PASS_MARKER))
        self.assertEqual(result.status, "failed")

    def test_missing_assertions_field_fails(self) -> None:
        payload = json.dumps({"scenario": "Interactive State"})
        result = _classify(
            _raw_result("Interactive State", stdout=f"{runtime_validation.PASS_MARKER} {payload}")
        )
        self.assertEqual(result.status, "failed")

    def test_non_integer_assertions_fails(self) -> None:
        for bad in ("12", 1.5, True, -1, None):
            with self.subTest(assertions=bad):
                result = _classify(
                    _raw_result("Interactive State", stdout=_marker("Interactive State", bad))
                )
                self.assertEqual(result.status, "failed")

    def test_duplicate_markers_fail(self) -> None:
        line = _marker("Interactive State", 12)
        result = _classify(_raw_result("Interactive State", stdout=f"{line}\n{line}\n"))
        self.assertEqual(result.status, "failed")

    def test_mid_line_marker_token_is_not_a_completion_proof(self) -> None:
        """Codex round 1 (PR #915): a line merely CONTAINING the token -- an
        engine log echo, a scenario quoting its own docs -- must not mint a
        pass. Only a line beginning with the marker (the shape both real
        emitters produce, verified against captured producer output) counts."""
        echoed = f"engine log: {_marker('Interactive State', 12)}"
        self.assertEqual(_classify(_raw_result("Interactive State", stdout=echoed)).status, "failed")
        result = _classify(_raw_result("Interactive State", stdout=echoed), fail_on_skip=False)
        self.assertEqual(result.status, runtime_validation.NO_COMPLETION_MARKER_STATUS)
        self.assertNotEqual(result.status, "passed")

    def test_leading_whitespace_marker_still_counts(self) -> None:
        result = _classify(
            _raw_result("Interactive State", stdout="  " + _marker("Interactive State", 12))
        )
        self.assertEqual(result.status, "passed")

    def test_marker_does_not_override_nonzero_exit(self) -> None:
        result = _classify(
            _raw_result("Interactive State", exit_code=3, stdout=_marker("Interactive State", 12))
        )
        self.assertEqual(result.status, "failed")

    def test_marker_does_not_override_fail_marker(self) -> None:
        stdout = f"{runtime_validation.FAIL_MARKER} boom\n{_marker('Interactive State', 12)}"
        result = _classify(_raw_result("Interactive State", stdout=stdout))
        self.assertEqual(result.status, "failed")

    def test_marker_does_not_override_skip_marker(self) -> None:
        stdout = f"{runtime_validation.SKIP_MARKER} headless\n{_marker('Interactive State', 12)}"
        result = _classify(_raw_result("Interactive State", stdout=stdout))
        self.assertEqual(result.status, "failed")  # fail_on_skip=True in _classify


class ZeroAssertionAllowlistTests(unittest.TestCase):
    """#891 / ADR section 4.3: tracked, expiring, both-directions-loud."""

    def test_zero_assertions_without_entry_fails(self) -> None:
        result = _classify(
            _raw_result(
                "Interactive State",
                stdout=_marker("Interactive State", 0, {"no_assertions_reason": "why"}),
            )
        )
        self.assertEqual(result.status, "failed")

    def test_zero_assertions_without_reason_fails_even_with_entry(self) -> None:
        result = _classify(
            _raw_result("Interactive State", stdout=_marker("Interactive State", 0)),
            allowlist=_allow_entry("Interactive State"),
        )
        self.assertEqual(result.status, "failed")

    def test_zero_assertions_with_entry_and_reason_passes(self) -> None:
        result = _classify(
            _raw_result(
                "Interactive State",
                stdout=_marker("Interactive State", 0, {"no_assertions_reason": "why"}),
            ),
            allowlist=_allow_entry("Interactive State"),
        )
        self.assertEqual(result.status, "passed")
        self.assertEqual(result.completion.get("allowlisted_zero_assertions"), True)

    def test_expired_entry_no_longer_exempts(self) -> None:
        result = _classify(
            _raw_result(
                "Interactive State",
                stdout=_marker("Interactive State", 0, {"no_assertions_reason": "why"}),
            ),
            allowlist=_allow_entry("Interactive State", expires_utc="2020-01-01T00:00:00Z"),
        )
        self.assertEqual(result.status, "failed")
        self.assertTrue(any("expired" in reason for reason in result.reasons))

    def test_entry_for_an_asserting_scenario_fails_as_stale(self) -> None:
        result = _classify(
            _raw_result("Interactive State", stdout=_marker("Interactive State", 5)),
            allowlist=_allow_entry("Interactive State"),
        )
        self.assertEqual(result.status, "failed")
        self.assertTrue(any("Stale" in reason for reason in result.reasons))

    def test_config_validation_rejects_unknown_scenario(self) -> None:
        with self.assertRaises(ValueError):
            runtime_validation._validate_zero_assertion_allowlist(
                [
                    {
                        "scenario": "No Such Scenario",
                        "reason": "r",
                        "issue_url": "u",
                        "owner": "o",
                        "expires_utc": "2999-01-01T00:00:00Z",
                    }
                ]
            )

    def test_config_validation_rejects_missing_fields_and_duplicates(self) -> None:
        entry = {
            "scenario": "Interactive State",
            "reason": "r",
            "issue_url": "u",
            "owner": "o",
            "expires_utc": "2999-01-01T00:00:00Z",
        }
        for missing in ("reason", "issue_url", "owner", "expires_utc"):
            with self.subTest(missing=missing):
                broken = {k: v for k, v in entry.items() if k != missing}
                with self.assertRaises(ValueError):
                    runtime_validation._validate_zero_assertion_allowlist([broken])
        with self.assertRaises(ValueError):
            runtime_validation._validate_zero_assertion_allowlist([entry, dict(entry)])
        with self.assertRaises(ValueError):
            runtime_validation._validate_zero_assertion_allowlist([{**entry, "extra": "x"}])
        with self.assertRaises(ValueError):
            runtime_validation._validate_zero_assertion_allowlist(
                [{**entry, "expires_utc": "not-a-date"}]
            )

    def test_config_validation_rejects_an_expired_entry_on_every_run(self) -> None:
        """Codex round 1 (PR #915): expiry must be loud at config load, not only
        when a profile happens to select the exempted scenario."""
        with self.assertRaises(ValueError):
            runtime_validation._validate_zero_assertion_allowlist(
                [
                    {
                        "scenario": "Interactive State",
                        "reason": "r",
                        "issue_url": "u",
                        "owner": "o",
                        "expires_utc": "2020-01-01T00:00:00Z",
                    }
                ]
            )

    def test_load_scenario_config_itself_rejects_an_expired_entry(self) -> None:
        """Codex round 2 (PR #915): the direct-validator test above cannot see
        `_load_scenario_config` dropping its call to the validator (the shipped
        allowlist is empty, so the load path would stay green). This drives the
        LOAD PATH with a config whose only profile does not select the exempted
        scenario -- deleting the validator call in _load_scenario_config turns
        this RED."""
        config = {
            "version": 1,
            "default_profile": "p",
            "profiles": {
                "p": {"cpp_tests": [], "gd_tests": ["Engine Capability Sanity"], "godot_args": []}
            },
            "zero_assertion_allowlist": [
                {
                    "scenario": "Interactive State",
                    "reason": "r",
                    "issue_url": "u",
                    "owner": "o",
                    "expires_utc": "2020-01-01T00:00:00Z",
                }
            ],
        }
        with tempfile.TemporaryDirectory() as tmp:
            config_path = Path(tmp) / "scenarios.json"
            config_path.write_text(json.dumps(config), encoding="utf-8")
            with self.assertRaises(ValueError):
                runtime_validation._load_scenario_config(config_path)

    def test_shipped_scenario_config_validates(self) -> None:
        """The committed runtime_scenarios.json must satisfy its own contract."""
        config = runtime_validation._load_scenario_config(
            runtime_validation.DEFAULT_SCENARIO_CONFIG
        )
        self.assertIn("zero_assertion_allowlist", config)

    def test_all_six_profiles_pin_fail_on_skip_explicitly(self) -> None:
        """ADR section 4.4: the mode-coupled implicit default is retired."""
        config = runtime_validation._load_scenario_config(
            runtime_validation.DEFAULT_SCENARIO_CONFIG
        )
        profiles = config["profiles"]
        self.assertGreaterEqual(len(profiles), 6)
        for name, profile in profiles.items():
            with self.subTest(profile=name):
                self.assertIn(
                    "fail_on_skip",
                    profile,
                    f"profile '{name}' relies on the mode-coupled implicit default",
                )


def _unrecorded_lower_minimums(base: dict, head: dict) -> list[str]:
    """Minimums that `head` lowers against `base` without a new record that names the new value."""
    records = [record for record in head["minimum_assertions_lowered"]
               if record not in base.get("minimum_assertions_lowered", [])]
    problems = []
    for name, old in base.get("minimum_assertions", {}).items():
        new = head["minimum_assertions"].get(name)
        # A scenario that is gone has no minimum; the loader refuses one that is only missing here.
        if new is None or new >= old:
            continue
        if not any(record.get("scenario") == name and record.get("minimum") == new
                   and str(record.get("reason", "")).strip() for record in records):
            problems.append(f"{name}: {old} -> {new}")
    return problems


class MinimumAssertionsTests(unittest.TestCase):
    """#891, #914 A1: a scenario cannot lose most of its assertions unnoticed."""

    def test_the_shipped_config_needs_a_positive_minimum_for_every_scenario(self) -> None:
        shipped = json.loads(runtime_validation.DEFAULT_SCENARIO_CONFIG.read_text(encoding="utf-8"))
        name = "Interactive State"

        def broken(change) -> dict:
            config = copy.deepcopy(shipped)
            change(config["minimum_assertions"])
            return config

        no_field = {key: value for key, value in shipped.items() if key != "minimum_assertions"}
        for label, config in (
            ("no field", no_field),
            ("missing entry", broken(lambda m: m.pop(name))),
            ("unknown entry", broken(lambda m: m.update({"No Such Scenario": 1}))),
            ("zero", broken(lambda m: m.update({name: 0}))),
            ("bool", broken(lambda m: m.update({name: True}))),
            ("text", broken(lambda m: m.update({name: "5"}))),
        ):
            with self.subTest(label), tempfile.TemporaryDirectory() as tmp:
                path = Path(tmp) / "scenarios.json"
                path.write_text(json.dumps(config), encoding="utf-8")
                with mock.patch.object(runtime_validation, "DEFAULT_SCENARIO_CONFIG", path), \
                        self.assertRaisesRegex(ValueError, "minimum_assertions"):
                    runtime_validation._load_scenario_config(path)

    def test_a_lower_minimum_needs_a_new_record(self) -> None:
        base = {"minimum_assertions": {"A": 10, "B": 5}, "minimum_assertions_lowered": []}
        record = {"scenario": "A", "minimum": 7, "reason": "half of the scene moved to B"}

        def problems(minimums, records=(), base=base) -> list[str]:
            return _unrecorded_lower_minimums(
                base, {"minimum_assertions": minimums, "minimum_assertions_lowered": list(records)})

        self.assertEqual(problems({"A": 10, "B": 6, "C": 1}), [])
        self.assertEqual(problems({"A": 10}), [])
        self.assertEqual(problems({"A": 7, "B": 5}), ["A: 10 -> 7"])
        self.assertEqual(problems({"A": 7, "B": 5}, [record]), [])
        for wrong in ({"scenario": "B"}, {"minimum": 8}, {"reason": " "}):
            self.assertEqual(problems({"A": 7, "B": 5}, [{**record, **wrong}]), ["A: 10 -> 7"])
        used = {**base, "minimum_assertions_lowered": [record]}
        self.assertEqual(problems({"A": 7, "B": 5}, [record], used), ["A: 10 -> 7"], "an old record counts once")

    def test_no_minimum_is_lower_than_at_the_review_base(self) -> None:
        # The runner passes the PR base. Outside a PR this is origin/master, where nothing can differ.
        ref = os.environ.get("GS_RUNTIME_MINIMUMS_BASE_REF", "").strip() or "origin/master"
        if ref == "not-compared-here":
            self.skipTest("a --skip-guards run may have no history; agentic-pr-gate compares")
        path = runtime_validation.DEFAULT_SCENARIO_CONFIG
        shown = subprocess.run(["git", "show", f"{ref}:{path.relative_to(ROOT).as_posix()}"],
                               cwd=ROOT, capture_output=True, encoding="utf-8", check=False)
        self.assertEqual(shown.returncode, 0, f"cannot read the minimums at the review base {ref}: {shown.stderr}")
        head = json.loads(path.read_text(encoding="utf-8"))
        self.assertEqual(_unrecorded_lower_minimums(json.loads(shown.stdout), head), [])


class CompletionSummarySchemaTests(unittest.TestCase):
    def test_advisory_status_is_schema_legal_and_counted(self) -> None:
        result = _classify(_raw_result("Interactive State", stdout="ran\n"), fail_on_skip=False)
        summary = runtime_validation.summarise([result])
        self.assertEqual(summary["no_completion_marker"], 1)
        self.assertEqual(summary["failed"], 0)
        self.assertEqual(runtime_validation._validate_summary_schema(summary), [])

    def test_summary_missing_no_completion_marker_field_is_a_schema_error(self) -> None:
        result = _classify(
            _raw_result("Interactive State", stdout=_marker("Interactive State", 1))
        )
        summary = runtime_validation.summarise([result])
        del summary["no_completion_marker"]
        errors = runtime_validation._validate_summary_schema(summary)
        self.assertTrue(any("no_completion_marker" in error for error in errors))

    def test_missing_completion_key_is_a_schema_error(self) -> None:
        result = _classify(
            _raw_result("Interactive State", stdout=_marker("Interactive State", 1))
        )
        summary = runtime_validation.summarise([result])
        del summary["tests"][0]["completion"]
        errors = runtime_validation._validate_summary_schema(summary)
        self.assertTrue(any("completion" in error for error in errors))

    def test_buckets_must_partition_the_total(self) -> None:
        result = _classify(_raw_result("Interactive State", stdout="ran\n"), fail_on_skip=False)
        summary = runtime_validation.summarise([result])
        summary["no_completion_marker"] = 0  # scenario now counted nowhere
        errors = runtime_validation._validate_summary_schema(summary)
        self.assertTrue(any("buckets" in error.lower() for error in errors))

    def test_registered_script_keeps_its_registry_name(self) -> None:
        """--gd-script runs of registered scenarios must classify under the
        registry name the emitted marker is bound to."""
        script = runtime_validation.GDS_TESTS["Interactive State"]
        resolved = runtime_validation._resolve_gd_test_map([str(script)])
        self.assertIn("Interactive State", resolved)


class AdvisoryLadderEndToEndTests(unittest.TestCase):
    """Run the actual CLI and report path with only the external producers stubbed."""

    def _run_main(self, stdout_for_scenario, *, profile="headless-ci", flags=("--fail-on-skip",),
                  cpp=False) -> tuple[int, dict, str]:
        with tempfile.TemporaryDirectory() as tmp:
            report_path = Path(tmp) / "report.json"
            config_path = Path(tmp) / "scenarios.json"
            config = json.loads(runtime_validation.DEFAULT_SCENARIO_CONFIG.read_text(encoding="utf-8"))
            profiles = config["profiles"]
            profiles["implicit"] = dict(profiles["headless-ci"])
            del profiles["implicit"]["fail_on_skip"]
            profiles["diagnostic"] = dict(profiles["headless-ci"], fail_on_skip=False)
            profiles["proof-required"] = dict(profiles["diagnostic"], requires_renderer_proof=True)
            config_path.write_text(json.dumps(config), encoding="utf-8")

            def fake_run_command(name, command, *, cwd, timeout):
                return runtime_validation.TestResult(
                    name=name,
                    command=list(command),
                    duration=0.01,
                    exit_code=0,
                    stdout=stdout_for_scenario(name),
                    stderr="",
                )

            argv = [
                "run_runtime_validation.py",
                "--scenario-config", str(config_path),
                "--profile", profile,
                "--skip-gd" if cpp else "--skip-cpp",
                *flags,
                "--godot-binary",
                "fake-godot",
                "--report-path",
                str(report_path),
            ]
            printed = io.StringIO()
            with mock.patch.object(runtime_validation, "_source_commit", return_value=None), \
                    mock.patch.object(runtime_validation, "_godot_version", return_value=None), \
                    mock.patch.object(runtime_validation, "compile_cpp_test", return_value=Path(tmp) / "stub"), \
                    mock.patch.object(runtime_validation, "ensure_build_dir"), \
                    mock.patch.object(runtime_validation, "ensure_synthetic_assets", lambda *_args: None), \
                    mock.patch.object(runtime_validation, "_godot_binary_is_available", lambda binary: None), \
                    mock.patch.object(runtime_validation, "run_command", fake_run_command), \
                    mock.patch.object(sys, "argv", argv), \
                    contextlib.redirect_stdout(printed):
                exit_code = runtime_validation.main()
            report = json.loads(report_path.read_text(encoding="utf-8"))
            return exit_code, report, printed.getvalue()

    def test_missing_marker_is_advisory_recorded_and_does_not_fail_the_run(self) -> None:
        exit_code, report, output = self._run_main(lambda name: "", profile="diagnostic", flags=())
        self.assertEqual(exit_code, 0, "an explicitly advisory profile must stay advisory")
        self.assertEqual(report["failed"], 0)
        self.assertTrue(report["schema_valid"], report.get("schema_errors"))
        self.assertGreater(report["no_completion_marker"], 0)
        statuses = {entry["status"] for entry in report["tests"]}
        self.assertEqual(statuses, {runtime_validation.NO_COMPLETION_MARKER_STATUS})
        self.assertNotIn("passed", statuses)
        self.assertIn("[ADVISORY]", output, "an advisory result must be visibly printed")

    def test_missing_marker_fails_required_runs_with_and_without_cli_switch(self) -> None:
        for profile, flags in (("headless-ci", ("--fail-on-skip",)), ("headless-ci", ()),
                               ("headless-ci", ("--allow-skips",)), ("diagnostic", ("--fail-on-skip",)),
                               ("proof-required", ()), ("implicit", ())):
            for cpp in (False, True):
                with self.subTest(profile=profile, flags=flags, cpp=cpp):
                    code, report, output = self._run_main(lambda name: "", profile=profile, flags=flags, cpp=cpp)
                    self.assertEqual(code, 1)
                    self.assertTrue(report["schema_valid"], report["schema_errors"])
                    self.assertGreater(report["total"], 0)
                    self.assertEqual(report["failed"], report["total"])
                    self.assertEqual(report["no_completion_marker"], 0)
                    self.assertNotIn("[ADVISORY]", output)
                    for row in report["tests"]:
                        self.assertEqual(row["status"], "failed")
                        self.assertEqual(row["exit_code"], 0)
                        self.assertIs(row["completion"]["marker_present"], False)
                        self.assertEqual(row["output_tail"], [])

    def test_explicit_skip_remains_distinct_from_silence(self) -> None:
        code, report, _ = self._run_main(lambda name: "[RUNTIME_SKIP] unavailable", flags=("--allow-skips",))
        self.assertEqual(code, 0)
        self.assertGreater(report["skipped"], 0)
        self.assertEqual(report["skipped"], report["total"])

    def test_bound_markers_pass_end_to_end(self) -> None:
        exit_code, report, _output = self._run_main(lambda name: _marker(name, MINIMUMS[name]) + "\n")
        self.assertEqual(exit_code, 0)
        self.assertEqual(report["no_completion_marker"], 0)
        self.assertEqual(report["failed"], 0)
        self.assertEqual(report["passed"], report["total"])
        self.assertTrue(report["schema_valid"], report.get("schema_errors"))
        for entry in report["tests"]:
            self.assertEqual(entry["completion"].get("assertions"), MINIMUMS[entry["name"]])

    def test_too_few_assertions_fail_end_to_end(self) -> None:
        for cpp in (False, True):
            with self.subTest(cpp=cpp):
                code, report, _ = self._run_main(lambda name: _marker(name, MINIMUMS[name] - 1), cpp=cpp)
                self.assertEqual(code, 1)
                self.assertGreater(report["total"], 0)
                self.assertEqual(report["failed"], report["total"])
                self.assertTrue(report["schema_valid"], report["schema_errors"])
                for row in report["tests"]:
                    self.assertIn(f"at least {MINIMUMS[row['name']]} are required", row["reasons"][0])

    def test_forged_marker_fails_end_to_end(self) -> None:
        exit_code, report, _output = self._run_main(
            lambda name: _marker("Some Other Scenario", 3) + "\n"
        )
        self.assertEqual(exit_code, 1, "a forged marker must fail the run even in step 1")
        self.assertGreater(report["failed"], 0)


def _hlod_page_store_native_contract_errors(script: str) -> list[str]:
    """Source wiring evidence only; the registered GPU scenario proves rendering."""
    errors = []
    if "func _run_paged_page_store_proof(world: GaussianSplatWorld) -> bool:" not in script:
        return ["native paged page-store arm missing"]
    arm = script.split("func _run_paged_page_store_proof(", 1)[1].split("\n\nfunc ", 1)[0]
    run = script.split("func _run() -> void:", 1)[1]
    if "if not await _run_paged_page_store_proof(world):\n\t\treturn" not in run:
        errors.append("native paged page-store arm must bind scenario completion")
    for required in (
        "world.save_hlod_paged(_paged_path) == OK",
        'ResourceLoader.load(_paged_path, "GaussianSplatWorld", ResourceLoader.CACHE_MODE_IGNORE)',
        "_paged_world.has_hlod_paged_source() and not _paged_world.has_resident_gaussian_data()",
        "_node.world = _paged_world",
    ):
        if required not in arm:
            errors.append("native arm must export, reload and submit a genuinely paged V4 world")
            break
    for condition in ('bool(row["has_paged_fields"])', 'bool(row["paged"])',
                      'bool(row["page_store_active"])', 'int(row["nonresident_drawn"]) == 0'):
        if f"if not _check({condition}," not in arm:
            errors.append("every paged sample must check " + condition)
    if ('while Time.get_ticks_msec() < _deadline:' not in arm
            or 'var row: Dictionary = await _frame()' not in arm
            or not re.search(r'await _frame\(\)\s*\n(?:\s*#[^\n]*\n)*\s*if Time.get_ticks_msec\(\) >= _deadline:\s*\n\s*break', arm)):
        errors.append("paged readiness must pump frames and reject late samples under the existing deadline")
    if ('bool(row["active"]) and int(row["lit"]) > 0 and reads > 0' not in arm
            or 'observed_source and sampled > 0 and reads > 0 and stable >= 3' not in arm):
        errors.append("paged proof must read payloads and finish with active lit frames")
    cleanup = script.split("func _cleanup() -> bool:", 1)[1].split("\n\nfunc ", 1)[0]
    if ('_node.clear_world()' not in cleanup or '_paged_world = null' not in cleanup
            or 'await RenderingServer.frame_post_draw' not in cleanup
            or 'DirAccess.remove_absolute(ProjectSettings.globalize_path(_paged_path))' not in cleanup
            or 'if not await _cleanup():\n\t\t_fail(' not in run):
        errors.append("scenario must release its paged source and remove the temporary package")
    return errors


class HlodPageStoreNativeScenarioTests(unittest.TestCase):
    def setUp(self) -> None:
        self.script = (ROOT / "tests/runtime/test_hlod_streamed_resize_views.gd").read_text(encoding="utf-8")

    def test_shipped_arm_reaches_native_paged_publication_with_frame_checks(self) -> None:
        self.assertEqual(_hlod_page_store_native_contract_errors(self.script), [])

    def test_deleting_the_paged_arm_invocation_is_detected(self) -> None:
        changed = self.script.replace("if not await _run_paged_page_store_proof(world):", "if false:", 1)
        self.assertNotEqual(changed, self.script)
        self.assertIn("native paged page-store arm must bind scenario completion",
                      _hlod_page_store_native_contract_errors(changed))

    def test_real_export_reload_and_submission_cannot_be_replaced_by_resident_data(self) -> None:
        for old in ("world.save_hlod_paged(_paged_path) == OK", "_node.world = _paged_world",
                    "_paged_world.has_hlod_paged_source() and not _paged_world.has_resident_gaussian_data()"):
            with self.subTest(removed=old):
                changed = self.script.replace(old, "true", 1)
                self.assertNotEqual(changed, self.script)
                self.assertTrue(_hlod_page_store_native_contract_errors(changed))

    def test_deleting_any_per_frame_invariant_is_detected(self) -> None:
        for condition in ('bool(row["has_paged_fields"])', 'bool(row["paged"])',
                          'bool(row["page_store_active"])', 'int(row["nonresident_drawn"]) == 0'):
            with self.subTest(condition=condition):
                changed = self.script.replace(f"if not _check({condition},", "if not _check(true,", 1)
                self.assertNotEqual(changed, self.script)
                self.assertTrue(_hlod_page_store_native_contract_errors(changed))

    def test_late_readiness_and_no_payload_progress_are_rejected_by_source_contract(self) -> None:
        for old in ('if Time.get_ticks_msec() >= _deadline:\n\t\t\tbreak',
                    'bool(row["active"]) and int(row["lit"]) > 0 and reads > 0',
                    'observed_source and sampled > 0 and reads > 0 and stable >= 3'):
            with self.subTest(removed=old):
                # Mutate the arm, not the independent teardown deadline.
                before, arm = self.script.split("func _run_paged_page_store_proof(", 1)
                changed = before + "func _run_paged_page_store_proof(" + arm.replace(old, "true", 1)
                self.assertNotEqual(changed, self.script)
                self.assertTrue(_hlod_page_store_native_contract_errors(changed))

    def test_paged_fixture_lifetime_cleanup_is_wired(self) -> None:
        changed = self.script.replace("_node.clear_world()", "pass", 1)
        self.assertNotEqual(changed, self.script)
        self.assertIn("scenario must release its paged source and remove the temporary package",
                      _hlod_page_store_native_contract_errors(changed))


# Both lines emitted by test_hlod_resize_live_output.gd on 374fdc7e785
# (Windows/Vulkan, --audio-driver Dummy, exit 0). Preserve the original order,
# JSON spelling and trailing LF of each line when joining these fragments.
_LIVE_OUTPUT_CAPTURE = (
    '[RUNTIME_METRICS] {"samples":{"small_off":{"cut":{"pages":209,"reserve":16,"closure":119,"targets":[],'
    '"capacity":1048576,"records":1048576,"splats":88081,"digest":"3ef046dbb55b740d","cascades":[]},'
    '"atlas":{"resident":119,"free":90},"frames":18,"native_idle":10,"scaled":0,"shadow_transfers":0,'
    '"peak":125213436},"grow_off":{"cut":{"pages":144,"reserve":16,"closure":21,"targets":[],'
    '"capacity":1048576,"records":1048576,"splats":12479,"digest":"810faff844fd6bad","cascades":[]},'
    '"atlas":{"resident":21,"free":123},"frames":34,"native_idle":10,"scaled":3,"shadow_transfers":0,'
    '"peak":130314972},"return_off":{"cut":{"pages":209,"reserve":16,"closure":119,"targets":[],'
    '"capacity":1048576,"records":1048576,"splats":88081,"digest":"3ef046dbb55b740d","cascades":[]},'
    '"atlas":{"resident":119,"free":90},"frames":37,"native_idle":10,"scaled":0,"shadow_transfers":0,'
    '"peak":131746196},"large_off":{"cut":{"pages":144,"reserve":16,"closure":21,"targets":[],'
    '"capacity":1048576,"records":1048576,"splats":12479,"digest":"810faff844fd6bad","cascades":[]},'
    '"atlas":{"resident":21,"free":123},"frames":18,"native_idle":10,"scaled":0,"shadow_transfers":0,'
    '"peak":123867096},"shrink_off":{"cut":{"pages":209,"reserve":16,"closure":119,"targets":[],'
    '"capacity":1048576,"records":1048576,"splats":88081,"digest":"3ef046dbb55b740d","cascades":[]},'
    '"atlas":{"resident":119,"free":90},"frames":34,"native_idle":10,"scaled":3,"shadow_transfers":0,'
    '"peak":126019512},"small_on":{"cut":{"pages":209,"reserve":16,"closure":119,"targets":[193,193,193,'
    '193],"capacity":1048576,"records":1048576,"splats":88081,"digest":"3ef046dbb55b740d",'
    '"cascades":["ab459ee243c11269","ab459ee243c11269","85e3aa4404c4de49","b3b5cbac1168ee9e"]},'
    '"atlas":{"resident":193,"free":16},"frames":17,"native_idle":10,"scaled":0,"shadow_transfers":0,'
    '"peak":125218272},"grow_on":{"cut":{"pages":144,"reserve":16,"closure":21,"targets":[119,119,119,119],'
    '"capacity":1048576,"records":1048576,"splats":12479,"digest":"810faff844fd6bad",'
    '"cascades":["c42454d923f377b2","c42454d923f377b2","85e3aa4404c4de49","b3b5cbac1168ee9e"]},'
    '"atlas":{"resident":119,"free":25},"frames":35,"native_idle":10,"scaled":4,"shadow_transfers":2,'
    '"peak":130317024},"return_on":{"cut":{"pages":209,"reserve":16,"closure":119,"targets":[193,193,193,'
    '193],"capacity":1048576,"records":1048576,"splats":88081,"digest":"3ef046dbb55b740d",'
    '"cascades":["ab459ee243c11269","ab459ee243c11269","85e3aa4404c4de49","b3b5cbac1168ee9e"]},'
    '"atlas":{"resident":193,"free":16},"frames":38,"native_idle":10,"scaled":0,"shadow_transfers":2,'
    '"peak":131748248},"large_on":{"cut":{"pages":144,"reserve":16,"closure":21,"targets":[119,119,119,'
    '119],"capacity":1048576,"records":1048576,"splats":12479,"digest":"810faff844fd6bad",'
    '"cascades":["c42454d923f377b2","c42454d923f377b2","85e3aa4404c4de49","b3b5cbac1168ee9e"]},'
    '"atlas":{"resident":119,"free":25},"frames":17,"native_idle":10,"scaled":0,"shadow_transfers":0,'
    '"peak":123872188},"shrink_on":{"cut":{"pages":209,"reserve":16,"closure":119,"targets":[193,193,193,'
    '193],"capacity":1048576,"records":1048576,"splats":88081,"digest":"3ef046dbb55b740d",'
    '"cascades":["ab459ee243c11269","ab459ee243c11269","85e3aa4404c4de49","b3b5cbac1168ee9e"]},'
    '"atlas":{"resident":193,"free":16},"frames":35,"native_idle":10,"scaled":4,"shadow_transfers":2,'
    '"peak":126021468}},"object":{"uncovered":25,"initial_price":{"reserve":92405760,"object":189696,'
    '"records":1150530.0,"capacity":1153433,"demand":1934.98088928698871},"initial_cut":{"pages":209,'
    '"reserve":16,"closure":143,"targets":[193,193,193,193],"capacity":1153433,"records":1150530,'
    '"splats":109383,"digest":"677f2901e2837ef0","cascades":["ab459ee243c11269","ab459ee243c11269",'
    '"85e3aa4404c4de49","b3b5cbac1168ee9e"]},"samples":{"grow":{"frames":35,"peak":133434308,"scaled":4,'
    '"transfers":2,"moving_transfers":2,"marker_pixels_min":25,"caster_splats_min":4096,"pages":144,'
    '"price":{"reserve":105562112,"object":189696,"records":1148822.0,"capacity":1153433,'
    '"demand":3073.70700089572438},"cut":{"pages":144,"reserve":16,"closure":21,"targets":[119,119,119,'
    '119],"capacity":1153433,"records":1148822,"splats":12479,"digest":"810faff844fd6bad",'
    '"cascades":["c42454d923f377b2","c42454d923f377b2","85e3aa4404c4de49","b3b5cbac1168ee9e"]}},'
    '"return":{"frames":35,"peak":133434308,"scaled":4,"transfers":2,"moving_transfers":2,'
    '"marker_pixels_min":25,"caster_splats_min":4096,"pages":209,"price":{"reserve":92405760,'
    '"object":189696,"records":1150530.0,"capacity":1153433,"demand":1934.98088928698871},'
    '"cut":{"pages":209,"reserve":16,"closure":143,"targets":[193,193,193,193],"capacity":1153433,'
    '"records":1150530,"splats":109383,"digest":"677f2901e2837ef0","cascades":["ab459ee243c11269",'
    '"ab459ee243c11269","85e3aa4404c4de49","b3b5cbac1168ee9e"]}}}},"object_reverse":{"uncovered":25,'
    '"initial_price":{"reserve":105562112,"object":189696,"records":1148822.0,"capacity":1153433,'
    '"demand":3073.70700089572438},"initial_cut":{"pages":144,"reserve":16,"closure":21,"targets":[119,119,'
    '119,119],"capacity":1153433,"records":1148822,"splats":12479,"digest":"810faff844fd6bad",'
    '"cascades":["c42454d923f377b2","c42454d923f377b2","85e3aa4404c4de49","b3b5cbac1168ee9e"]},'
    '"samples":{"shrink":{"frames":35,"peak":129138752,"scaled":4,"transfers":2,"moving_transfers":2,'
    '"marker_pixels_min":25,"caster_splats_min":4096,"pages":209,"price":{"reserve":92405760,'
    '"object":189696,"records":1150530.0,"capacity":1153433,"demand":1934.98088928698871},'
    '"cut":{"pages":209,"reserve":16,"closure":143,"targets":[193,193,193,193],"capacity":1153433,'
    '"records":1150530,"splats":109383,"digest":"677f2901e2837ef0","cascades":["ab459ee243c11269",'
    '"ab459ee243c11269","85e3aa4404c4de49","b3b5cbac1168ee9e"]}},"regrow":{"frames":35,"peak":133434308,'
    '"scaled":4,"transfers":2,"moving_transfers":2,"marker_pixels_min":25,"caster_splats_min":4096,'
    '"pages":144,"price":{"reserve":105562112,"object":189696,"records":1148822.0,"capacity":1153433,'
    '"demand":3073.70700089572438},"cut":{"pages":144,"reserve":16,"closure":21,"targets":[119,119,119,'
    '119],"capacity":1153433,"records":1148822,"splats":12479,"digest":"810faff844fd6bad",'
    '"cascades":["c42454d923f377b2","c42454d923f377b2","85e3aa4404c4de49","b3b5cbac1168ee9e"]}}}},'
    '"live_output":"passed"}\n'
    '[RUNTIME_PASS] {"assertions":3848,"scenario":"Streamed HLOD Live Output"}\n'
)


class HlodLiveOutputContractTests(unittest.TestCase):
    scenario = "Streamed HLOD Live Output"

    def test_streaming_profile_must_select_real_native_script_once(self) -> None:
        config = runtime_validation._load_scenario_config(runtime_validation.DEFAULT_SCENARIO_CONFIG)
        script = ROOT / "tests/runtime/test_hlod_resize_live_output.gd"
        self.assertEqual(runtime_validation.GDS_TESTS[self.scenario], script)
        run = runtime_validation.GodotRunConfig("never-launched", "windows-vulkan", 30, (), True, (), None)
        command = runtime_validation._build_godot_command(run, script)
        self.assertEqual(Path(command[command.index("--path") + 1]), ROOT / "tests/runtime/hlod_main_view_project")
        self.assertEqual(Path(command[command.index("--script") + 1]), script)
        selected = config["profiles"]["streaming-gpu-ci"]["gd_tests"]
        self.assertEqual(selected.count(self.scenario), 1)
        selected.remove(self.scenario)
        with self.assertRaisesRegex(ValueError, "must select " + self.scenario):
            runtime_validation._validate_hlod_profile_wiring(config)

    def test_live_output_defaults_to_dummy_audio_only_when_unspecified(self) -> None:
        for args, audio, reader in (
                ((), "Dummy", "disabled"),
                (("--accessibility", "auto"), "Dummy", "auto"),
                (("--audio-driver", "ALSA"), "ALSA", "disabled"),
                (("--audio-driver", "Dummy", "--accessibility", "always"), "Dummy", "always")):
            config = runtime_validation.GodotRunConfig("never-launched", "gpu-vulkan", 30, args, True, (), None)
            with self.subTest(args=args), mock.patch("platform.system", return_value="Linux"), \
                    mock.patch.object(runtime_validation, "_godot_binary_is_available", return_value=None), \
                    mock.patch.object(runtime_validation, "run_command", return_value=_raw_result(self.scenario)) as launch:
                runtime_validation.run_gd_tests(config, [], [self.scenario])
                launch.assert_called_once()
                command = launch.call_args.args[1]
                self.assertEqual(Path(command[command.index("--script") + 1]), runtime_validation.GDS_TESTS[self.scenario])
                for flag, value in (("--audio-driver", audio), ("--accessibility", reader)):
                    self.assertEqual(command.count(flag), 1)
                    self.assertEqual(command[command.index(flag) + 1], value)
                    self.assertLess(command.index(flag), command.index("--script"))

    def test_other_scenarios_do_not_default_to_dummy_audio(self) -> None:
        config = runtime_validation.GodotRunConfig("never-launched", "windows-vulkan", 30, (), True, (), None)
        for name, script in runtime_validation.GDS_TESTS.items():
            if name != self.scenario:
                with self.subTest(scenario=name):
                    self.assertNotIn("--audio-driver", runtime_validation._build_godot_command(config, script))

    def test_missing_or_unproven_live_output_cannot_pass(self) -> None:
        metrics, marker = _LIVE_OUTPUT_CAPTURE.splitlines()
        empty = '[RUNTIME_METRICS] {"live_output":"passed","samples":{}}'
        for output in ("", marker, metrics, marker + "\n" + empty, marker + "\n" + empty + "\n" + empty,
                       _LIVE_OUTPUT_CAPTURE + metrics, "[RUNTIME_SKIP] GPU unavailable"):
            with self.subTest(output=output):
                result = runtime_validation._classify_result(
                    _raw_result(self.scenario, stdout=output), fail_on_skip=False, allow_skip_tests={self.scenario})
                self.assertEqual(result.status, "failed")
                self.assertIn("live output", " ".join(result.reasons))

    def test_live_output_rejects_native_alsa_error_even_after_dummy_fallback(self) -> None:
        # Linux run 50749398352, artifact 17478475694, streaming GPU report output_tail.
        stderr = """ALSA lib pcm.c:2721:(snd_pcm_open_noupdate) Unknown PCM default
ERROR: Condition "status < 0" is true. Returning: ERR_CANT_OPEN
   at: init_output_device (drivers/alsa/audio_driver_alsa.cpp:90)
WARNING: All audio drivers failed, falling back to the dummy driver.
     at: initialize (servers/audio_server.cpp:244)"""
        self.assertEqual(hashlib.sha256(_LIVE_OUTPUT_CAPTURE.encode("ascii")).hexdigest(),
                         "afed00c111469480d64154a706c1c4edb14a537931fb7e2a7ec4ba1f52004b43")
        self.assertEqual(_classify(_raw_result(self.scenario, stdout=_LIVE_OUTPUT_CAPTURE)).status, "passed")
        result = _classify(_raw_result(self.scenario, stdout=_LIVE_OUTPUT_CAPTURE, stderr=stderr))
        self.assertEqual(result.status, "failed")
        self.assertIn("ERR_CANT_OPEN", " ".join(result.reasons))

    def test_live_output_charges_placement_space_against_ordered_required_union(self) -> None:
        result = _classify(_raw_result(self.scenario, stdout=_LIVE_OUTPUT_CAPTURE))
        self.assertEqual(result.status, "passed")
        metrics = result.metrics
        moving = metrics["object"]
        grow = moving["samples"]["grow"]
        check = runtime_validation._hlod_live_output_failures
        self.assertEqual(check(metrics), [])
        self.assertIn("moving-object", check(dict(metrics, object_reverse=None))[0])
        for key in ("initial_price", "initial_cut"):
            bad = copy.deepcopy(metrics)
            bad["object_reverse"][key]["capacity"] += 1
            self.assertIn("moving-object", check(bad)[0])
        for step in ("shrink", "regrow"):
            bad = copy.deepcopy(metrics)
            bad["object_reverse"]["samples"][step]["price"]["reserve"] += 1
            self.assertIn("moving-object", check(bad)[0])
        for invalid in (None, {}, dict(moving, uncovered=0), dict(moving, initial_price=grow["price"])):
            self.assertIn("moving-object", check(dict(metrics, object=invalid))[0])
        for key, value in (("transfers", 0), ("moving_transfers", 0), ("scaled", 0), ("pages", 209), ("marker_pixels_min", 0),
                           ("caster_splats_min", 0), ("caster_splats_min", 1023), ("frames", 10), ("peak", 128 * 1024**2 + 1)):
            with self.subTest(key=key, value=value):
                bad = copy.deepcopy(metrics)
                bad["object"]["samples"]["grow"][key] = value
                self.assertIn("moving-object", check(bad)[0])
        # Construct a boundary case from the capture. Twelve extra cached pages
        # are evictable. The ordered union still fits exactly with the reserve.
        # Keep identical cuts at each visit to the small view. A closure of
        # 121 would now exceed the first cascade target of 120.
        metrics = copy.deepcopy(metrics)
        for step in ("small_on", "return_on", "shrink_on"):
            metrics["samples"][step]["cut"]["targets"] = [120, 150, 193, 193]
        for arm in ("return_on", "return_off"):
            metrics["samples"][arm]["atlas"] = {"resident": 205, "free": 4}
        self.assertEqual(check(metrics), [])
        for group, key, value in (
                ("atlas", "free", None), ("atlas", "free", 5), ("atlas", "resident", 204),
                ("cut", "closure", None), ("cut", "closure", 0), ("cut", "closure", 121),
                ("cut", "targets", []), ("cut", "targets", [120, 119, 193, 193]),
                ("cut", "targets", [120, 150, 193, 194]), ("cut", "targets", [120, 150, 193, True])):
            with self.subTest(group=group, key=key, value=value):
                bad = copy.deepcopy(metrics)
                bad["samples"]["return_on"][group][key] = value
                self.assertRegex(check(bad)[0], r"(atlas|required union) for return_on")
        for arm, page in (("return_on", 192), ("return_off", 118)):
            bad = copy.deepcopy(metrics)
            bad["samples"][arm]["atlas"] = {"resident": page, "free": 209 - page}
            self.assertIn("required union", check(bad)[0])
        bad = copy.deepcopy(metrics)
        bad["samples"]["return_off"]["cut"]["closure"] = 194
        self.assertIn("required union", check(bad)[0])

    def test_native_error_overrides_even_a_positive_proof_verdict(self) -> None:
        self.assertEqual(_classify(_raw_result(self.scenario, stdout=_LIVE_OUTPUT_CAPTURE)).status, "passed")
        for error in ("SCRIPT ERROR: broken observation", "ERROR: draw failed"):
            with self.subTest(error=error):
                result = _classify(_raw_result(self.scenario, stdout=_LIVE_OUTPUT_CAPTURE, stderr=error))
                self.assertEqual(result.status, "failed")
                self.assertIn(error, " ".join(result.reasons))

    def test_live_output_proof_is_called_and_its_failure_binds(self) -> None:
        with mock.patch.object(runtime_validation, "_hlod_live_output_failures", return_value=["broken sample"]) as check:
            result = _classify(_raw_result(self.scenario, stdout=_LIVE_OUTPUT_CAPTURE))
        check.assert_called_once()
        self.assertEqual(result.status, "failed")
        self.assertIn("broken sample", result.reasons)


class HlodMainViewRequiredWiringTests(unittest.TestCase):
    """Required migration policy, including removal of invocation/registration.

    No Godot process is launched here. Positive output-format acceptance is
    covered by HlodMainViewCapturedProducerTests on an actual native capture.
    """

    def test_shipped_profiles_and_registry_require_the_real_scenario(self) -> None:
        config = runtime_validation._load_scenario_config(runtime_validation.DEFAULT_SCENARIO_CONFIG)
        runtime_validation._validate_hlod_profile_wiring(config)
        runtime_validation._validate_scenario_fixture_contracts()
        self.assertEqual(runtime_validation.HLOD_REQUIRED_PROFILES, ("streaming-gpu-ci", "release-ci"))
        for profile in ("streaming-gpu-ci", "release-ci"):
            self.assertEqual(config["profiles"][profile]["gd_tests"].count("Resident HLOD Main View"), 1)
            self.assertEqual(config["profiles"][profile]["gd_tests"].count("Streamed HLOD Resize Views"), 1)
            self.assertEqual(config["profiles"][profile]["gd_tests"].count("Moving Nodes On HLOD Route"), 1)
            self.assertEqual(config["profiles"][profile]["gd_tests"].count("Animated Splat Regions"), 1)
            self.assertEqual(config["profiles"][profile]["gd_tests"].count("Splats Follow Physics Interpolation"), 1)
            self.assertEqual(config["profiles"][profile]["gd_tests"].count("Splat World Change"), 1)
            self.assertEqual(config["profiles"][profile]["gd_tests"].count("Splat Worlds And Effectors Follow Physics Interpolation"), 1)
            self.assertEqual(config["profiles"][profile]["gd_tests"].count("Wind Pushes Splats Into View"), 1)
            self.assertEqual(config["profiles"][profile]["gd_tests"].count("Splat Objects At Rest"), 1)
            self.assertEqual(config["profiles"][profile]["gd_tests"].count("Splat Shadows In An Omni Lamp"), 1)
            self.assertEqual(config["profiles"][profile]["gd_tests"].count("Splat Shadows Follow Light Energy"), 1)
            self.assertEqual(config["profiles"][profile]["gd_tests"].count("Splat Normals In Sunlight"), 1)
            self.assertEqual(config["profiles"][profile]["gd_tests"].count("Splat Light Matches Meshes"), 1)
            self.assertEqual(config["profiles"][profile]["gd_tests"].count("Flat Splat Projection"), 1)
            self.assertEqual(config["profiles"][profile]["gd_tests"].count("Transparent Objects And Splats"), 1)
            self.assertEqual(config["profiles"][profile]["gd_tests"].count("Standalone Object Replacement"), 1)
            self.assertEqual(config["profiles"][profile]["gd_tests"].count("Early Standalone Object Replacement"), 1)
            self.assertEqual(config["profiles"][profile]["gd_tests"].count("Standalone Atlas Replacement"), 1)
            self.assertEqual(config["profiles"][profile]["gd_tests"].count("Standalone Atlas Regrow"), 1)
            self.assertEqual(config["profiles"][profile]["gd_tests"].count("Standalone Atlas Same Size"), 1)
            self.assertEqual(config["profiles"][profile]["gd_tests"].count("Shared Asset Packed Projection"), 1)
            self.assertEqual(config["profiles"][profile]["gd_tests"].count("Object Screen Coverage Unthinned"), 1)
            self.assertEqual(config["profiles"][profile]["gd_tests"].count("Object Screen Return"), 1)
            self.assertEqual(config["profiles"][profile]["gd_tests"].count("Old World Imports Survive An Upgrade"), 1)

    def test_profile_wiring_deletions_fail_through_config_loader(self) -> None:
        original = json.loads(runtime_validation.DEFAULT_SCENARIO_CONFIG.read_text(encoding="utf-8"))
        for scenario in ("Resident HLOD Main View", "Streamed HLOD Resize Views", "Moving Nodes On HLOD Route",
                "Animated Splat Regions", "Splats Follow Physics Interpolation", "Splat World Change", "Splat Worlds And Effectors Follow Physics Interpolation",
                "Wind Pushes Splats Into View", "Steady Effector Push On Splats", "Splat Objects At Rest",
                "Splat Shadows In An Omni Lamp", "Splat Shadows Follow Light Energy", "Splat Normals In Sunlight", "Splat Light Matches Meshes", "Flat Splat Projection", "Transparent Objects And Splats",
                "Standalone Object Replacement", "Early Standalone Object Replacement", "Standalone Atlas Replacement", "Standalone Atlas Regrow", "Standalone Atlas Same Size", "Shared Asset Packed Projection",
                "Object Screen Coverage Unthinned", "Object Screen Return", "Old World Imports Survive An Upgrade"):
            for profile in ("streaming-gpu-ci", "release-ci"):
                with self.subTest(profile=profile, scenario=scenario), tempfile.TemporaryDirectory() as tmp:
                    mutated = copy.deepcopy(original)
                    mutated["profiles"][profile]["gd_tests"].remove(scenario)
                    path = Path(tmp) / "runtime_scenarios.json"
                    path.write_text(json.dumps(mutated), encoding="utf-8")
                    with mock.patch.object(runtime_validation, "DEFAULT_SCENARIO_CONFIG", path):
                        with self.assertRaisesRegex(ValueError, "must select " + scenario):
                            runtime_validation._load_scenario_config(path)

    def test_registry_deletion_fails_through_config_loader(self) -> None:
        registry = dict(runtime_validation.GDS_TESTS)
        del registry["Resident HLOD Main View"]
        with mock.patch.object(runtime_validation, "GDS_TESTS", registry):
            with self.assertRaisesRegex(ValueError, "registry/source"):
                runtime_validation._load_scenario_config(runtime_validation.DEFAULT_SCENARIO_CONFIG)

    def test_empty_native_output_is_required_failure_in_the_actual_gd_runner(self) -> None:
        config = runtime_validation.GodotRunConfig("never-launched", "windows-vulkan", 30, (), True, (), None)
        raw = _raw_result("Resident HLOD Main View", stdout="exited without evidence\n")
        with mock.patch.object(runtime_validation, "_godot_binary_is_available", return_value=None), \
                mock.patch.object(runtime_validation, "run_command", return_value=raw):
            results = runtime_validation.run_gd_tests(config, [], ["Resident HLOD Main View"])
        self.assertEqual(len(results), 1)
        self.assertEqual(results[0].status, "failed")
        self.assertIn("Required native HLOD", " ".join(results[0].reasons))

    def test_no_skip_override_can_replace_hlod_positive_evidence(self) -> None:
        result = runtime_validation._classify_result(
            _raw_result("Resident HLOD Main View", stdout="[RUNTIME_SKIP] missing GPU\n"),
            fail_on_skip=False, allow_skip_tests={"Resident HLOD Main View"})
        self.assertEqual(result.status, "failed")

    def test_every_registered_scenario_runs_in_a_ci_profile(self) -> None:
        shipped = json.loads(runtime_validation.DEFAULT_SCENARIO_CONFIG.read_text(encoding="utf-8"))
        runtime_validation._validate_every_scenario_has_a_ci_profile(shipped)
        for scenario in runtime_validation.GDS_TESTS:
            config = json.loads(json.dumps(shipped))
            for profile in config["profiles"].values():
                profile["gd_tests"] = [name for name in profile.get("gd_tests", []) if name != scenario]
            with self.subTest(scenario=scenario), self.assertRaises(ValueError) as raised:
                runtime_validation._validate_every_scenario_has_a_ci_profile(config)
            if all(config["profiles"][name]["gd_tests"] for name in runtime_validation.CI_PROFILES):
                self.assertIn(scenario, str(raised.exception))
        for name in runtime_validation.CI_PROFILES:
            config = json.loads(json.dumps(shipped))
            config["profiles"][name]["gd_tests"] = []
            with self.subTest(empty=name), self.assertRaisesRegex(ValueError, name):
                runtime_validation._validate_every_scenario_has_a_ci_profile(config)

    def test_loading_the_shipped_config_checks_ci_coverage(self) -> None:
        with mock.patch.dict(runtime_validation.GDS_TESTS, {"Orphaned Scenario": SCRIPT}), \
                self.assertRaisesRegex(ValueError, "No CI profile runs: Orphaned Scenario"):
            runtime_validation._load_scenario_config(runtime_validation.DEFAULT_SCENARIO_CONFIG)

    def test_a_run_without_any_scenario_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            report = Path(tmp) / "report.json"
            argv = [str(SCRIPT), "--profile", "headless-ci", "--skip-cpp", "--skip-gd", "--report-path", str(report)]
            with mock.patch.object(sys, "argv", argv), \
                    mock.patch.object(runtime_validation, "_source_commit", return_value=None), \
                    contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(runtime_validation.main(), 1)
            result = json.loads(report.read_text(encoding="utf-8"))
            self.assertEqual([row["name"] for row in result["tests"]], ["Required Scenario Execution"])
            self.assertEqual(result["failed"], 1)

    def test_full_required_profile_cannot_omit_execution(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            report = Path(tmp) / "report.json"
            argv = [str(SCRIPT), "--profile", "streaming-gpu-ci", "--skip-cpp", "--skip-gd", "--report-path", str(report)]
            with mock.patch.object(sys, "argv", argv), \
                    mock.patch.object(runtime_validation, "run_command", side_effect=AssertionError("must not launch")), \
                    mock.patch.object(runtime_validation.subprocess, "run", side_effect=AssertionError("must not launch")), \
                    mock.patch.object(runtime_validation, "_source_commit", return_value=None), \
                    contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(runtime_validation.main(), 1)
            result = json.loads(report.read_text(encoding="utf-8"))
            self.assertIsNone(result["godot_version"], "no scenario used the binary")
            self.assertTrue(any(row["name"] == "Required HLOD Main View Execution" and row["status"] == "failed" for row in result["tests"]))
            self.assertTrue(any(row["name"] == "Required HLOD Live Output Execution" and row["status"] == "failed" for row in result["tests"]))


class HlodMainViewProjectWiringTests(unittest.TestCase):
    """Observe the actual runner command without launching a native process."""

    def _run(self, project_path=None, scenario="Resident HLOD Main View"):
        config = runtime_validation.GodotRunConfig("never-launched", "windows-vulkan", 30, (), True, (), project_path)
        with mock.patch.object(runtime_validation, "_godot_binary_is_available", return_value=None), \
                mock.patch.object(runtime_validation, "run_command", return_value=_raw_result(scenario)) as launch:
            results = runtime_validation.run_gd_tests(config, [], [scenario])
        return results, launch

    def test_default_project_reaches_the_actual_launch_command(self) -> None:
        _, launch = self._run()
        launch.assert_called_once()
        command = launch.call_args.args[1]
        self.assertEqual(command.count("--path"), 1)
        project = Path(command[command.index("--path") + 1])
        self.assertEqual(project, ROOT / "tests/runtime/hlod_main_view_project")
        self.assertTrue((project / "project.godot").is_file())
        self.assertEqual(Path(command[command.index("--script") + 1]), runtime_validation.GDS_TESTS["Resident HLOD Main View"])

    def test_explicit_real_project_keeps_precedence_and_script_resolution(self) -> None:
        project = ROOT / "tests/examples/godot/test_project"
        _, launch = self._run(project)
        command = launch.call_args.args[1]
        self.assertEqual(command[command.index("--path") + 1], str(project))
        self.assertEqual(Path(command[command.index("--script") + 1]), runtime_validation.GDS_TESTS["Resident HLOD Main View"])

    def test_explicit_missing_project_fails_before_launch(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            results, launch = self._run(Path(tmp))
        launch.assert_not_called()
        self.assertEqual(results[0].status, "failed")
        self.assertIn("project.godot missing", results[0].stderr)

    def test_missing_default_project_fails_config_and_launch_wiring(self) -> None:
        with tempfile.TemporaryDirectory() as tmp, \
                mock.patch.object(runtime_validation, "HLOD_MAIN_VIEW_PROJECT", Path(tmp)):
            with self.assertRaisesRegex(ValueError, "native project is missing"):
                runtime_validation._load_scenario_config(runtime_validation.DEFAULT_SCENARIO_CONFIG)
            results, launch = self._run()
        launch.assert_not_called()
        self.assertEqual(results[0].status, "failed")

    def test_animation_scenarios_run_one_animation_step_per_frame(self) -> None:
        # The late controls are as strong as the change per frame, so the step is fixed by the runner.
        for scenario in ("Moving Nodes On HLOD Route", "Animated Splat Regions", "Splats Follow Physics Interpolation", "Splat World Change", "Splat Worlds And Effectors Follow Physics Interpolation",
                "Wind Pushes Splats Into View", "Splat Objects At Rest"):
            with self.subTest(scenario=scenario):
                _, launch = self._run(scenario=scenario)
                command = launch.call_args.args[1]
                self.assertEqual(Path(command[command.index("--path") + 1]), ROOT / "tests/runtime/hlod_main_view_project")
                self.assertEqual(command[command.index("--fixed-fps") + 1], "60")
                self.assertLess(command.index("--fixed-fps"), command.index("--script"))
        _, launch = self._run()
        self.assertNotIn("--fixed-fps", launch.call_args.args[1])

    def test_physics_scenarios_bring_their_own_project(self) -> None:
        # Without a project Godot runs the script inside the project manager, which turns physics off (#1784). A
        # project.godot left in the repository root hides that on a developer machine, so the command is pinned here.
        for scenario, project in runtime_validation.PHYSICS_SCENARIO_PROJECTS.items():
            with self.subTest(scenario=scenario):
                self.assertTrue((project / "project.godot").is_file())
                script = runtime_validation.GDS_TESTS[scenario]
                for caller_project in (None, ROOT / "tests/runtime/hlod_main_view_project"):
                    config = runtime_validation.GodotRunConfig(
                        binary="godot", mode="headless", timeout=1, extra_args=(), fail_on_skip=True,
                        allow_skip_tests=(), project_path=caller_project)
                    command = runtime_validation._build_godot_command(config, script)
                    self.assertEqual(Path(command[command.index("--path") + 1]), project)
                    self.assertEqual(Path(command[command.index("--script") + 1]), script)

    def test_the_streaming_cases_never_run_in_the_project_manager(self) -> None:
        # Both read the window, and the stress case times its frames. The project manager lit all of the window and slowed the
        # frames on every run whose GPU harness step had not left a project.godot in the repository root, so the commands are
        # pinned here.
        for scenario in ("World Streaming Gate", "HLOD Streaming Stress"):
            with self.subTest(scenario=scenario):
                _, launch = self._run(scenario=scenario)
                command = launch.call_args.args[1]
                self.assertEqual(Path(command[command.index("--path") + 1]), ROOT / "tests/runtime/hlod_main_view_project")
                self.assertEqual(Path(command[command.index("--script") + 1]), runtime_validation.GDS_TESTS[scenario])

    def test_other_scenarios_keep_their_existing_no_project_command(self) -> None:
        _, launch = self._run(scenario="Engine Capability Sanity")
        command = launch.call_args.args[1]
        self.assertNotIn("--path", command)
        self.assertEqual(Path(command[command.index("--script") + 1]),
                         runtime_validation.GDS_TESTS["Engine Capability Sanity"].relative_to(ROOT))


class PresetUndoWiringTests(unittest.TestCase):
    def test_headless_ci_runs_the_editor_probe_with_all_steps(self) -> None:
        runner = runtime_validation
        config = runner._load_scenario_config(runner.DEFAULT_SCENARIO_CONFIG)
        profile = config["profiles"]["headless-ci"]
        name = "Quality Preset Undo"
        self.assertEqual(profile["gd_tests"].count(name), 1)
        self.assertEqual(profile["gd_mode"], "headless")
        self.assertIs(profile["fail_on_skip"], True)
        self.assertGreaterEqual(config["minimum_assertions"][name], 26)
        script = runner.RUNTIME_DIR / "test_quality_preset_undo.gd"
        self.assertTrue(script.is_file())
        selected = runner._resolve_selected_gd_test_map([], profile["gd_tests"])
        self.assertEqual(selected[name], script)
        command = runner._build_godot_command(
            runner.GodotRunConfig("godot", profile["gd_mode"], 60, (), True, (), None), selected[name])
        self.assertIn("--headless", command)
        self.assertEqual(command[command.index("--path") + 1], str(runner.HLOD_MAIN_VIEW_PROJECT))
        self.assertEqual(command[command.index("--script") + 1], str(script))


class MovingNodesScenarioTests(unittest.TestCase):
    """Source guard for the owner condition N7; only a GPU run proves the image."""

    CONTROLS = {
        "pose_one_frame_late": "body_off:0", "shadow_one_frame_late": "shadow_off:0", "node_missing": "body_missing:0",
        "no_shadow": "shadow_missing:0", "world_missing": "world_black", "recolour_missing": "body_missing:%d"}

    def setUp(self) -> None:
        self.script = (ROOT / "tests/runtime/test_hlod_moving_nodes.gd").read_text(encoding="utf-8")

    def test_every_control_runs_and_must_be_red_in_every_frame(self) -> None:
        run = self.script.split("func _run() -> void:", 1)[1]
        for name, code in self.CONTROLS.items():
            with self.subTest(control=name):
                self.assertRegex(run, r'if not await _run_control\("%s", \["%s"' % (name, re.escape(code)))
        self.assertIn("if not await _run_wind_control():", run)
        self.assertIn("_check(missed.is_empty(),", self.script)

    def test_an_animation_player_moves_the_nodes(self) -> None:
        # Only the late-pose control may drive the player by hand; nothing else writes a node's transform.
        self.assertNotRegex(self.script, r"_nodes\[[^\]]+\]\.(transform|position|rotation|scale|global_\w+)\s*=[^=]")
        self.assertEqual(self.script.count("_player.play("), 2)
        for track in ("TYPE_POSITION_3D", "TYPE_ROTATION_3D", "TYPE_SCALE_3D"):
            self.assertIn(track, self.script)

    def test_limits(self) -> None:
        self.assertIn("const BODY_LIMIT_PX := 0.5\n", self.script)  # ADR dynamics-on-hlod section 7, row O2
        self.assertIn("const SHADOW_LIMIT_PX := 5.0\n", self.script)
        self.assertIn("_check(_shadow_off_frames == 0,", self.script)
        self.assertNotRegex(self.script, r"shadow_(normal_)?bias\s*=")  # The proof runs with the light's default bias.

    def test_the_coarse_ground_is_reported_and_never_judged(self) -> None:
        run = self.script.split("func _run() -> void:", 1)[1]
        self.assertIn("_build_paged_world(GROUND_SIGMA)", run)
        self.assertNotIn("COARSE_GROUND_SIGMA", run)
        self.assertLess(run.index("_measure_coarse_ground()"), run.index("_check(_shadow_off_frames == 0,"))
        measure = self.script.split("func _measure_coarse_ground() -> bool:", 1)[1].split("\nfunc ", 1)[0]
        self.assertIn('_metrics["coarse_ground"]', measure)
        self.assertNotIn("_shadow_off_frames", measure)

    def test_late_is_judged_apart_from_a_constant_offset(self) -> None:
        self.assertIn('_check(found["lag"] == 0, "the %s is not from the same frame', self.script)
        self.assertIn('_check(found["lag"] == 1, "control %s: the %s was not found one frame late', self.script)
        self.assertIn('nothing, nothing, true, "body")', self.script)
        self.assertIn('_shadow_rows_late.bind(false), false, "shadow")', self.script)


def _hlod_async_observation_contract_errors(script: str, native: str) -> list[str]:
    """Narrow source guard only; actual GPU completion still needs a native run."""
    errors = []
    if "func _observe_publication(deadline: int," not in script:
        return ["observation must consume the caller's existing deadline"]
    observe = script.split("func _observe_publication(deadline: int,", 1)[1].split("\n\nfunc ", 1)[0]
    dispatch = script.split("func _read_publication_on_render_thread(", 1)[1].split("\n\nfunc ", 1)[0]
    if "const TIMEOUT_MSEC := 10_000" not in script or "while Time.get_ticks_msec() < deadline:" not in observe:
        errors.append("the caller's deadline must bound polling")
    if "TIMEOUT_MSEC" in observe or re.search(r"deadline\s*=", observe):
        errors.append("polling must not reset its deadline")
    if not re.search(r"await publication_observed\s*\n\s*if Time.get_ticks_msec\(\) >= deadline:\s*\n\s*return", observe):
        errors.append("the delivered observation must be deadline-checked before success")
    if "await RenderingServer.frame_post_draw" not in observe:
        errors.append("pending readbacks must keep real frames moving")
    if "await _observe_publication(deadline)" not in script or "await _observe_publication(deadline, true)" not in script:
        errors.append("both callers must supply the same existing deadline")
    if re.search(r'\["engine_frame"\]\s*=', dispatch):
        errors.append("delivery must not relabel the frozen copy frame")
    if ('observation["engine_frame"] = copy_engine_frame' not in observe
            or "Engine.get_frames_drawn()" in observe
            or not re.search(r'if request_id == 0:\s*\n\s*copy_engine_frame = int\(observation.get\("copy_engine_frame", -1\)\)', observe)
            or len(re.findall(r"^\s*copy_engine_frame\s*=", observe, re.MULTILINE)) != 1):
        errors.append("completion must retain only the initial submission engine frame")
    bracket = ('if Engine.get_frames_drawn() != copy_engine_frame:\n'
               '\t\t\tobservation = {"error": "engine_frame_changed_during_publication_copy", "fatal": true}\n'
               '\t\telse:\n\t\t\tobservation["copy_engine_frame"] = copy_engine_frame')
    if (bracket not in dispatch
            or 'if not foreign_device and request_id == 0 and bool(observation.get("pending", false)):' not in dispatch
            or 'var copy_engine_frame := Engine.get_frames_drawn() if not foreign_device and request_id == 0 else -1' not in dispatch):
        errors.append("initial copy interval must reject changing engine frame identity")
    check = script.split("func _check_current_publication(", 1)[1].split("\n\nfunc ", 1)[0]
    if ('int(observation.get("copy_renderer_frame", -1)) == int(observation["stats"]["frame_count"])' not in check
            or 'int(observation.get("readback_poll_renderer_frame", -1)) >= int(observation.get("copy_renderer_frame", 0))' not in check):
        errors.append("copy renderer frame must match frozen stats and precede its poll")
    wait = script.split("func _wait_publication(", 1)[1].split("\n\nfunc ", 1)[0]
    # Each publication step takes one deadline before its request (_step_deadline); the wait for it never refreshes
    # it, or a transition that never completes would retry forever.
    if "TIMEOUT_MSEC" in wait or "_step_deadline" in wait or re.search(r"deadline\s*=", wait):
        errors.append("a step's wait must not reset its deadline")
    if not re.search(r'if observation.has\("error"\):\s*\n\s*if bool\(observation.get\("fatal", false\)\):\s*\n\s*_fail\([^\n]+\)\s*\n\s*return \{\}', wait):
        errors.append("admitted readback failures must end the test before warmup retry")
    observer = native.split("Dictionary GaussianSplatRenderer::test_observe_hlod_publication(", 1)[1].split(
        "Dictionary GaussianSplatRenderer::test_hlod_foreign_device_publication", 1)[0]
    code = _without_cpp_comments(observer)
    if re.search(r"\b(?:safe_)?buffer_get_data\s*\(", code):
        errors.append("publication observation must not synchronously read GPU buffers")
    if not re.search(r"\bbuffer_get_data_async\s*\(", code):
        errors.append("actual asynchronous GPU readback submission is missing")
    if ('const uint64_t copy_renderer_frame = get_frame_state().frame_counter;' not in code
            or 'result["copy_renderer_frame"] = int64_t(copy_renderer_frame);' not in code
            or 'result["readback_poll_renderer_frame"] = int64_t(get_frame_state().frame_counter);' not in code
            or 'if (get_frame_state().frame_counter != copy_renderer_frame)' not in code):
        errors.append("native observation must freeze and check its actual renderer copy frame")
    return errors


class HlodAsyncObservationSourceContractTests(unittest.TestCase):
    """Prevent the known blocking/poll-deadline regressions, not GPU certification."""

    def setUp(self) -> None:
        self.script = (ROOT / "tests/runtime/test_hlod_resident_main_view.gd").read_text(encoding="utf-8")
        self.native = (ROOT / "modules/gaussian_splatting/renderer/resident_instance_contract_publisher.cpp").read_text(encoding="utf-8")

    def test_current_source_keeps_async_submission_and_original_deadline(self) -> None:
        self.assertEqual(_hlod_async_observation_contract_errors(self.script, self.native), [])

    def test_synchronous_regression_and_deleted_gpu_submission_are_rejected(self) -> None:
        for replacement in ("buffer_get_data", "removed_readback_submission"):
            with self.subTest(replacement=replacement):
                changed = self.native.replace("buffer_get_data_async", replacement)
                self.assertNotEqual(changed, self.native)
                self.assertTrue(_hlod_async_observation_contract_errors(self.script, changed))

    def test_late_observation_or_fresh_deadline_cannot_pass_the_guard(self) -> None:
        mutations = (
            self.script.replace("if Time.get_ticks_msec() >= deadline:\n\t\t\treturn", "if false:\n\t\t\treturn", 1),
            self.script.replace("var request_id := 0", "var request_id := 0\n\tdeadline = Time.get_ticks_msec() + TIMEOUT_MSEC", 1),
            self.script.replace("await _observe_publication(deadline)", "await _observe_publication(Time.get_ticks_msec() + TIMEOUT_MSEC)", 1),
            self.script.replace("\t\tawait RenderingServer.frame_post_draw\n\t\tvar observation := await _observe_publication(deadline)",
                                "\t\tdeadline = _step_deadline()\n\t\tawait RenderingServer.frame_post_draw\n\t\tvar observation := await _observe_publication(deadline)", 1),
        )
        for changed in mutations:
            with self.subTest(changed=changed != self.script):
                self.assertNotEqual(changed, self.script)
                self.assertTrue(_hlod_async_observation_contract_errors(changed, self.native))

    def test_fatal_transport_failure_cannot_be_retried_as_warmup(self) -> None:
        fatal_branch = ('\t\t\tif bool(observation.get("fatal", false)):\n'
                        '\t\t\t\t_fail("Admitted publication readback failed: %s" % observation["error"])\n'
                        '\t\t\t\treturn {}\n')
        self.assertIn(fatal_branch, self.script)
        for replacement in ("", fatal_branch.replace("return {}", "continue")):
            changed = self.script.replace(fatal_branch, replacement, 1)
            self.assertIn("admitted readback failures must end the test before warmup retry",
                          _hlod_async_observation_contract_errors(changed, self.native))

    def test_copy_frame_cannot_be_replaced_by_poll_or_changed_during_submission(self) -> None:
        script_mutations = (
            self.script.replace('observation["engine_frame"] = copy_engine_frame',
                                'observation["engine_frame"] = Engine.get_frames_drawn()', 1),
            self.script.replace('if request_id == 0:\n\t\t\tcopy_engine_frame =',
                                'if request_id >= 0:\n\t\t\tcopy_engine_frame =', 1),
            self.script.replace('if Engine.get_frames_drawn() != copy_engine_frame:', 'if false:', 1),
            self.script.replace('int(observation.get("copy_renderer_frame", -1)) ==',
                                'int(observation.get("copy_renderer_frame", -1)) >=', 1),
        )
        for changed in script_mutations:
            with self.subTest(kind="script"):
                self.assertNotEqual(changed, self.script)
                self.assertTrue(_hlod_async_observation_contract_errors(changed, self.native))
        for changed in (
            self.native.replace('result["copy_renderer_frame"] = int64_t(copy_renderer_frame);',
                                'result["copy_renderer_frame"] = 0;', 1),
            self.native.replace('if (get_frame_state().frame_counter != copy_renderer_frame)', 'if (false)', 1),
        ):
            with self.subTest(kind="native"):
                self.assertNotEqual(changed, self.native)
                self.assertIn("native observation must freeze and check its actual renderer copy frame",
                              _hlod_async_observation_contract_errors(self.script, changed))

    def test_poll_delivery_cannot_replace_the_original_engine_frame(self) -> None:
        changed = self.script.replace("\t_deliver_publication_observation.call_deferred(observation)",
            '\tobservation["engine_frame"] = Engine.get_frames_drawn()\n\t_deliver_publication_observation.call_deferred(observation)', 1)
        self.assertNotEqual(changed, self.script)
        self.assertIn("delivery must not relabel the frozen copy frame",
                      _hlod_async_observation_contract_errors(changed, self.native))


class HlodMainViewProjectManagerCaptureTests(unittest.TestCase):
    def test_actual_project_manager_capture_is_rejected(self) -> None:
        """The independently inspected a74 PM image is negative evidence only."""
        path = os.environ.get("GS_HLOD_PROJECT_MANAGER_CAPTURE", "").strip()
        if not path:
            self.skipTest("Actual project-manager capture not requested (GS_HLOD_PROJECT_MANAGER_CAPTURE)")
        try:
            capture = json.loads(Path(path).read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError) as exc:
            self.fail(f"Requested project-manager capture unavailable: {exc}")
        self.assertIsInstance(capture, dict)
        self.assertEqual(capture.get("exit_code"), 0)
        self.assertIsInstance(capture.get("stdout"), str)
        self.assertIsInstance(capture.get("stderr"), str)
        raw = _raw_result("Resident HLOD Main View", exit_code=capture["exit_code"],
                          stdout=capture["stdout"], stderr=capture["stderr"])
        config = runtime_validation.GodotRunConfig("capture-replay", "windows-vulkan", 30, (), True, (), None)
        with mock.patch.object(runtime_validation, "_godot_binary_is_available", return_value=None), \
                mock.patch.object(runtime_validation, "run_command", return_value=raw):
            results = runtime_validation.run_gd_tests(config, [], ["Resident HLOD Main View"])
        self.assertEqual(len(results), 1)
        result = results[0]
        self.assertEqual(result.completion.get("marker_present"), True)
        self.assertEqual(result.metrics.get("hlod_main_view_proof_status"), "passed")
        self.assertEqual(result.status, "failed")
        self.assertTrue(any("native project context" in reason for reason in result.reasons), result.reasons)
        self.assertTrue(any("target capture requires" in reason for reason in result.reasons), result.reasons)


class HlodMainViewPerspectiveOnlyCaptureTests(unittest.TestCase):
    def test_actual_perspective_only_capture_cannot_replace_late_view_proof(self) -> None:
        """Preserve the actual 64b success as evidence of the earlier scope only."""
        path = os.environ.get("GS_HLOD_PERSPECTIVE_ONLY_CAPTURE", "").strip()
        if not path:
            self.skipTest("Actual perspective-only capture not requested (GS_HLOD_PERSPECTIVE_ONLY_CAPTURE)")
        try:
            capture = json.loads(Path(path).read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError) as exc:
            self.fail(f"Requested perspective-only capture unavailable: {exc}")
        self.assertIsInstance(capture, dict)
        self.assertIs(type(capture.get("exit_code")), int)
        self.assertEqual(capture["exit_code"], 0)
        self.assertIsInstance(capture.get("stdout"), str)
        self.assertIsInstance(capture.get("stderr"), str)
        raw = _raw_result("Resident HLOD Main View", exit_code=capture["exit_code"],
                          stdout=capture["stdout"], stderr=capture["stderr"])
        config = runtime_validation.GodotRunConfig("capture-replay", "windows-vulkan", 30, (), True, (), None)
        with mock.patch.object(runtime_validation, "_godot_binary_is_available", return_value=None), \
                mock.patch.object(runtime_validation, "run_command", return_value=raw):
            results = runtime_validation.run_gd_tests(config, [], ["Resident HLOD Main View"])
        self.assertEqual(len(results), 1)
        result = results[0]
        self.assertEqual(result.completion.get("marker_present"), True)
        self.assertEqual(result.metrics.get("hlod_main_view_proof_status"), "passed")
        self.assertNotIn("orthographic_samples", result.metrics)
        self.assertEqual(result.status, "failed")
        self.assertIn("Required HLOD orthographic proof needs exactly two consecutive actual samples.", result.reasons)
        self.assertTrue(any("all five actual A-to-B" in reason for reason in result.reasons), result.reasons)


class HlodMainViewPreTransitionCaptureTests(unittest.TestCase):
    def test_actual_older_native_proof_cannot_replace_transition_evidence(self) -> None:
        path = os.environ.get("GS_HLOD_PRE_TRANSITION_CAPTURE", "").strip()
        if not path:
            self.skipTest("Actual pre-transition capture not requested (GS_HLOD_PRE_TRANSITION_CAPTURE)")
        try:
            capture = json.loads(Path(path).read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError) as exc:
            self.fail(f"Requested pre-transition capture unavailable: {exc}")
        self.assertEqual(capture["exit_code"], 0)
        raw = _raw_result("Resident HLOD Main View", exit_code=capture["exit_code"],
                          stdout=capture["stdout"], stderr=capture["stderr"])
        config = runtime_validation.GodotRunConfig("capture-replay", "windows-vulkan", 30, (), True, (), None)
        with mock.patch.object(runtime_validation, "_godot_binary_is_available", return_value=None), \
                mock.patch.object(runtime_validation, "run_command", return_value=raw):
            result = runtime_validation.run_gd_tests(config, [], ["Resident HLOD Main View"])[0]
        self.assertEqual(result.completion.get("marker_present"), True)
        self.assertEqual(result.metrics.get("hlod_main_view_proof_status"), "passed")
        self.assertEqual(result.status, "failed")
        self.assertEqual(len(result.reasons), 4, result.reasons)
        self.assertTrue(all(reason.startswith("HLOD transition ") for reason in result.reasons), result.reasons)


class HlodRefusedSplatLimitTests(unittest.TestCase):
    def test_missing_generation_and_its_reference_are_a_failure(self) -> None:
        errors = runtime_validation._hlod_transition_proof_failures({"lod_policy_transition": {"off": {"stats": {}}}})
        self.assertIn("HLOD transition LOD.off: prepared_source_generation", "\n".join(errors))

    def test_refused_limit_must_still_cover_the_complete_cut(self) -> None:
        # Refusal fields and adjacent frame counts captured on Windows/Vulkan with the 374fdc7e785
        # binary and 1eeef660fa6 tests (SHA-256 807e3d2c36c23c134a5cfa15704d7cda30fdafdf521c2e12bc782c666a9f1e4e).
        # Exercise both real call sites. The omitted phases must still fail independently.
        refusal = {"last_refusal": "max_splats_below_coarsest_cut", "refusals_before": 0, "refusals_after": 1}
        over = {"frame_count": 201, "hlod_active": True, "hlod_reason": "active", "hlod_selected_splats": 8,
                "hlod_selected_parents": 0, "hlod_world_draw_records": 5, "max_splats_refusals": 2,
                "refusals_before": 1, "refusal_key": "max_splats_below_coarsest_cut"}
        metrics = {"max_splats_refusal": refusal, "lod_policy_transition": {
            "off": {"stats": {"frame_count": 198}}, "off_over_cap": over,
            "reenabled": {"stats": {"frame_count": 202}}}}
        for label, row, count in (("max_splats_refusal", refusal, 2), ("LOD.off_over_cap", over, 8)):
            def rejects(**limits):
                row.pop("max_splats_before", None)
                row.pop("max_splats_after", None)
                row.update(limits)
                errors = runtime_validation._hlod_transition_proof_failures(metrics)
                self.assertTrue(errors)
                return any(error.startswith(f"HLOD transition {label}:") for error in errors)

            with self.subTest(label=label):
                self.assertFalse(rejects(max_splats_before=count, max_splats_after=count))
                self.assertFalse(rejects(max_splats_before=count + 1, max_splats_after=count + 1))
                self.assertTrue(rejects())
                self.assertTrue(rejects(max_splats_before=count))
                self.assertTrue(rejects(max_splats_after=count))
                self.assertTrue(rejects(max_splats_before=count + 1, max_splats_after=count))
                self.assertTrue(rejects(max_splats_before=float(count), max_splats_after=count))
                self.assertTrue(rejects(max_splats_before=count, max_splats_after=float(count)))
            for value in (None, True, 0, -1, count - 1, str(count), float(count), 2**31):
                with self.subTest(label=label, value=value):
                    self.assertTrue(rejects(max_splats_before=value, max_splats_after=value))


class HlodMainViewCapturedProducerTests(unittest.TestCase):
    """Replay original producer bytes, then corrupt those bytes for controls.

    Set GS_HLOD_RUNTIME_CAPTURE to a JSON capture containing native exit_code,
    stdout and stderr. Absent env means explicitly SKIPPED. An explicitly
    requested missing/broken/nonpassing capture FAILS. This class never launches
    Godot, and never manufactures a passing producer record.
    """

    def setUp(self) -> None:
        capture_path = os.environ.get("GS_HLOD_RUNTIME_CAPTURE", "").strip()
        if not capture_path:
            self.skipTest("Native HLOD producer capture not requested (GS_HLOD_RUNTIME_CAPTURE)")
        try:
            capture = json.loads(Path(capture_path).read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError) as exc:
            self.fail(f"Requested native HLOD capture unavailable: {exc}")
        self.assertIsInstance(capture, dict)
        self.assertIs(type(capture.get("exit_code")), int)
        self.assertIsInstance(capture.get("stdout"), str)
        self.assertIsInstance(capture.get("stderr"), str)
        self.capture = capture
        self.assertEqual(capture["exit_code"], 0, "Native producer failed; cannot use it as positive evidence")
        classified = self._replay(capture["stdout"])
        self.assertEqual(classified.status, "passed", classified.reasons)

    def _replay(self, stdout: str):
        config = runtime_validation.GodotRunConfig("capture-replay", "windows-vulkan", 30, (), True, (), None)
        raw = _raw_result("Resident HLOD Main View", exit_code=self.capture["exit_code"], stdout=stdout, stderr=self.capture["stderr"])
        with mock.patch.object(runtime_validation, "_godot_binary_is_available", return_value=None), \
                mock.patch.object(runtime_validation, "run_command", return_value=raw):
            results = runtime_validation.run_gd_tests(config, [], ["Resident HLOD Main View"])
        self.assertEqual(len(results), 1)
        return results[0]

    def _mutate_metrics(self, mutate):
        lines = self.capture["stdout"].splitlines()
        records = [i for i, line in enumerate(lines) if line.lstrip().startswith(runtime_validation.METRICS_MARKER)]
        self.assertEqual(len(records), 1, "Capture must retain its one original metrics record")
        index = records[0]
        metrics = json.loads(lines[index].lstrip()[len(runtime_validation.METRICS_MARKER):])
        mutate(metrics)
        lines[index] = runtime_validation.METRICS_MARKER + " " + json.dumps(metrics)
        return "\n".join(lines) + "\n"

    def test_original_native_producer_passes_through_actual_runner(self) -> None:
        self.assertEqual(self._replay(self.capture["stdout"]).status, "passed")

    def test_missing_and_duplicate_completion_are_rejected(self) -> None:
        lines = self.capture["stdout"].splitlines()
        markers = [line for line in lines if line.lstrip().startswith(runtime_validation.PASS_MARKER)]
        self.assertEqual(len(markers), 1)
        missing = "\n".join(line for line in lines if line not in markers)
        self.assertEqual(self._replay(missing).status, "failed")
        self.assertEqual(self._replay(self.capture["stdout"] + "\n" + markers[0]).status, "failed")

    def test_actual_binding_route_and_payload_corruptions_fail(self) -> None:
        corruptions = {
            "hlod_active": False, "hlod_selected_nodes": 0, "hlod_selected_splats": 1,
            "hlod_selected_parents": 1, "stage_sort_sorted_count": 0, "sorted_splats": 0,
            "hlod_bound_relative": False, "hlod_bound_atlas_valid": False,
            "hlod_relative_atlas_valid": False, "hlod_bound_atlas_rid": 0,
            "hlod_relative_world_submission_active": True,
            "renderer_device_object_id": 0, "hlod_bound_source_generation": 0,
            "stage_metrics_valid": False, "stage_cull_route_uid": "INSTANCE.CULL.GPU",
            "cull_route_uid": "INSTANCE.CULL.GPU", "cull_route_reason": "stale_gpu_path",
            "rendered_content": False, "stage_cull_time_ms": -1.0,
            "hlod_cpu_prepare_timing_scope": "gpu", "culling_time_ms": -1.0,
        }
        for key, value in corruptions.items():
            with self.subTest(key=key):
                changed = self._mutate_metrics(lambda m, k=key, v=value: m["samples"][1].__setitem__(k, v))
                self.assertEqual(self._replay(changed).status, "failed")
        for key in ("engine_frame", "frame_count", "hlod_content_generation"):
            with self.subTest(stale=key):
                changed = self._mutate_metrics(lambda m, k=key: m["samples"][1].__setitem__(k, m["samples"][0][k]))
                self.assertEqual(self._replay(changed).status, "failed")

    def test_missing_sample_and_missing_observations_fail(self) -> None:
        changed = self._mutate_metrics(lambda m: m["samples"].pop())
        self.assertEqual(self._replay(changed).status, "failed")
        for key in ("hlod_bound_atlas_valid", "hlod_relative_atlas_rid", "renderer_device_object_id", "stage_cull_time_ms"):
            changed = self._mutate_metrics(lambda m, k=key: m["samples"][1].pop(k))
            self.assertEqual(self._replay(changed).status, "failed")

    def test_actual_project_and_image_corruptions_fail(self) -> None:
        for key, value in (("project_file_present", False), ("editor_hint", True),
                           ("initial_root_children", 1), ("capture_root_children", 2),
                           ("capture_scene_is_only_root_child", False), ("project_path", ""),
                           ("image_width", 540), ("image_height", 337),
                           ("image_nonblack_rgb_pixels", 0), ("image_nonblack_rgb_pixels", 4096)):
            with self.subTest(key=key, value=value):
                changed = self._mutate_metrics(lambda m, k=key, v=value: m.__setitem__(k, v))
                self.assertEqual(self._replay(changed).status, "failed")
        for key in ("project_file_present", "editor_hint", "initial_root_children",
                    "capture_scene_is_only_root_child", "image_nonblack_rgb_pixels"):
            changed = self._mutate_metrics(lambda m, k=key: m.pop(k))
            self.assertEqual(self._replay(changed).status, "failed")

    def test_missing_or_replaced_orthographic_phase_fails(self) -> None:
        for mutate in (
            lambda m: m.pop("orthographic_samples"),
            lambda m: m.__setitem__("orthographic_samples", []),
            lambda m: m["orthographic_samples"].pop(),
            lambda m: m.__setitem__("orthographic_samples", m["samples"]),
            lambda m: m["orthographic_samples"].__setitem__(0, None),
        ):
            self.assertEqual(self._replay(self._mutate_metrics(mutate)).status, "failed")

    def test_orthographic_binding_route_and_payload_corruptions_fail(self) -> None:
        corruptions = {
            # One-route PR-9: the old refused-view values (path c) are now corruptions of an orthographic sample.
            "camera_projection": 0, "hlod_active": False, "hlod_reason": "unsupported_view_or_material",
            "hlod_selected_nodes": 0, "hlod_selected_splats": 1, "hlod_selected_parents": 1,
            "hlod_bound_relative": False, "hlod_bound_atlas_valid": False, "hlod_relative_atlas_valid": False,
            "hlod_relative_world_submission_active": True,
            "stage_metrics_valid": False, "stage_cull_route_uid": "INSTANCE.CULL.GPU",
            "cull_route_uid": "INSTANCE.CULL.GPU", "cull_route_reason": "stale_gpu_path", "sort_route_uid": "INSTANCE.SORT.CPU",
            "stage_sort_sorted_count": 0, "sorted_splats": 0, "rendered_content": False,
            "stage_cull_status": "failed", "stage_sort_status": "failed",
            "stage_raster_status": "failed", "stage_composite_status": "failed",
        }
        identity_keys = (
            "hlod_source_generation", "hlod_bound_source_generation", "hlod_bound_atlas_rid",
            "hlod_relative_atlas_rid", "renderer_device_object_id", "server_device_object_id",
        )
        for index in (0, 1):
            for key, value in corruptions.items():
                with self.subTest(sample=index, key=key):
                    changed = self._mutate_metrics(lambda m, i=index, k=key, v=value: m["orthographic_samples"][i].__setitem__(k, v))
                    self.assertEqual(self._replay(changed).status, "failed")
            for key in identity_keys:
                with self.subTest(sample=index, identity=key):
                    changed = self._mutate_metrics(lambda m, i=index, k=key: m["orthographic_samples"][i].__setitem__(k, 0))
                    self.assertEqual(self._replay(changed).status, "failed")
                    changed = self._mutate_metrics(lambda m, i=index, k=key: m["orthographic_samples"][i].__setitem__(k, m["samples"][-1][k] + 1))
                    self.assertEqual(self._replay(changed).status, "failed")
            for key in (*corruptions, *identity_keys, "engine_frame", "frame_count"):
                with self.subTest(sample=index, missing=key):
                    changed = self._mutate_metrics(lambda m, i=index, k=key: m["orthographic_samples"][i].pop(k))
                    self.assertEqual(self._replay(changed).status, "failed")

    def test_orthographic_frames_must_follow_perspective_and_be_consecutive(self) -> None:
        for key in ("engine_frame", "frame_count"):
            with self.subTest(frame=key):
                changed = self._mutate_metrics(lambda m, k=key: m["orthographic_samples"][0].__setitem__(k, m["samples"][-1][k]))
                self.assertEqual(self._replay(changed).status, "failed")
                changed = self._mutate_metrics(lambda m, k=key: m["orthographic_samples"][1].__setitem__(k, m["orthographic_samples"][0][k]))
                self.assertEqual(self._replay(changed).status, "failed")
                changed = self._mutate_metrics(lambda m, k=key: m["orthographic_samples"][1].__setitem__(k, m["orthographic_samples"][0][k] + 2))
                self.assertEqual(self._replay(changed).status, "failed")


    def test_missing_transition_phases_are_rejected(self) -> None:
        for key in ("publication_transitions", "identity_transitions", "device_transition", "lod_policy_transition"):
            with self.subTest(missing=key):
                changed = self._mutate_metrics(lambda m, k=key: m.pop(k))
                self.assertEqual(self._replay(changed).status, "failed")
        for key in ("publication_transitions", "identity_transitions"):
            changed = self._mutate_metrics(lambda m, k=key: m[k].pop())
            self.assertEqual(self._replay(changed).status, "failed")

    def test_stale_source_and_unexercised_faults_are_rejected(self) -> None:
        # PR-11a-3b-2: a refused publication brakes and binds nothing; its sample is the frame's stats.
        for index in range(5):
            for key, value in (("failure_hits", 0), ("source_data_id", 0), ("max_splats", 0), ("engine_frame", 0)):
                with self.subTest(failure=index + 1, key=key):
                    changed = self._mutate_metrics(lambda m, i=index, k=key, v=value:
                        m["publication_transitions"][i]["refused"].__setitem__(k, v))
                    self.assertEqual(self._replay(changed).status, "failed")
            for key, value in (("hlod_active", True), ("hlod_reason", "active"),
                               ("hlod_emergency_brake_reason", "hlod_emergency_brake:publication_failed"),
                               ("hlod_emergency_brake_action", "held"), ("hlod_emergency_brake_action", "objects_only"),
                               ("hlod_bound_relative", True), ("hlod_bound_atlas_valid", True), ("hlod_selected_splats", 2)):
                with self.subTest(failure=index + 1, stat=key, value=value):
                    changed = self._mutate_metrics(lambda m, i=index, k=key, v=value:
                        m["publication_transitions"][i]["refused"]["stats"].__setitem__(k, v))
                    self.assertEqual(self._replay(changed).status, "failed")
            # Path (b) entered, or the brake did not count the frame.
            changed = self._mutate_metrics(lambda m, i=index:
                m["publication_transitions"][i]["refused"]["stats"].__setitem__("resident_direct_entries",
                    m["publication_transitions"][i]["before"]["stats"]["resident_direct_entries"] + 1))
            self.assertEqual(self._replay(changed).status, "failed")
            changed = self._mutate_metrics(lambda m, i=index:
                m["publication_transitions"][i]["refused"]["stats"].__setitem__("hlod_emergency_brake_frames",
                    m["publication_transitions"][i]["before"]["stats"]["hlod_emergency_brake_frames"]))
            self.assertEqual(self._replay(changed).status, "failed")
            def all_stages_success(metrics, i=index):
                stats = metrics["publication_transitions"][i]["refused"]["stats"]
                stats["stage_metrics_valid"] = True
                for stage in ("cull", "sort", "raster", "composite"):
                    stats[f"stage_{stage}_status"] = "success"
            self.assertEqual(self._replay(self._mutate_metrics(all_stages_success)).status, "failed")
            for key in ("source_data_id", "engine_frame"):
                changed = self._mutate_metrics(lambda m, i=index, k=key:
                    m["publication_transitions"][i]["refused"].__setitem__(k, m["publication_transitions"][i]["before"][k]))
                self.assertEqual(self._replay(changed).status, "failed")
            # An old but internally self-consistent A cannot stand in for B.
            changed = self._mutate_metrics(lambda m, i=index:
                m["publication_transitions"][i].__setitem__("refused", m["publication_transitions"][i]["before"]))
            self.assertEqual(self._replay(changed).status, "failed")
            changed = self._mutate_metrics(lambda m, i=index:
                m["publication_transitions"][i]["recovered"]["stats"].__setitem__("frame_count", m["publication_transitions"][i]["before"]["stats"]["frame_count"]))
            self.assertEqual(self._replay(changed).status, "failed")
            changed = self._mutate_metrics(lambda m, i=index:
                m["publication_transitions"][i]["recovered"].__setitem__("engine_frame", m["publication_transitions"][i]["refused"]["engine_frame"]))
            self.assertEqual(self._replay(changed).status, "failed")

    def test_identity_device_and_lod_controls_are_discriminating(self) -> None:
        def set_recovered(metrics, i, key, value):
            # The recovery is also the next phase's "before": change both, so only the identity check can see it.
            recovered = metrics["identity_transitions"][i]["recovered"]
            recovered[key] = value
            if i + 1 < len(metrics["identity_transitions"]):
                metrics["identity_transitions"][i + 1]["before"] = recovered
            else:
                metrics["device_transition"]["before"] = recovered

        def replace_snapshot_during_instance_change(metrics):
            row = metrics["identity_transitions"][0]
            original = row["before"]["input_source_generation"]
            changed = original + 1 if original != -1 else original - 1
            recovered = row["recovered"]
            recovered["gpu_sort_count"]["input_source_generation"] = changed
            recovered["prepared_source_generation"] = changed
            recovered["stats"]["hlod_source_generation"] = changed
            recovered["stats"]["hlod_bound_source_generation"] = changed
            set_recovered(metrics, 0, "input_source_generation", changed)
        # This changes the recovery coherently, so the failure specifically requires retaining the pre-change snapshot.
        changed = self._mutate_metrics(replace_snapshot_during_instance_change)
        self.assertEqual(self._replay(changed).status, "failed")
        for index, key in ((0, "current_instance_generation"), (1, "grading_hex"), (1, "current_grading_generation")):
            with self.subTest(change=index, key=key):
                changed = self._mutate_metrics(lambda m, i=index, k=key: set_recovered(m, i, k, m["identity_transitions"][i]["before"][k]))
                self.assertEqual(self._replay(changed).status, "failed")

        for invalid in (None, 0, 1, 2**31):
            with self.subTest(capacity_limit=invalid):
                def change_capacity_limit(metrics):
                    refused = metrics["identity_transitions"][2]["refused"]
                    self.assertEqual(refused["max_splats"], refused["max_splats_before"])
                    if invalid is None:
                        refused["max_splats"] += 1
                    else:
                        self.assertNotEqual(refused["max_splats"], invalid)
                        refused["max_splats_before"] = refused["max_splats"] = invalid
                result = self._replay(self._mutate_metrics(change_capacity_limit))
                self.assertEqual(result.status, "failed")
                self.assertIn("identity.capacity:", " ".join(result.reasons))

        # A retained contract that survived the identity change would be held by the brake.
        for index in range(3):
            changed = self._mutate_metrics(lambda m, i=index:
                m["identity_transitions"][i]["refused"]["stats"].__setitem__("hlod_emergency_brake_action", "held"))
            result = self._replay(changed)
            self.assertEqual(result.status, "failed")
            if index == 2:
                self.assertIn("identity.capacity.refused:", " ".join(result.reasons))
        for key, value in (("publication_succeeded", True), ("prepared_retained", True), ("foreign_device", 0)):
            changed = self._mutate_metrics(lambda m, k=key, v=value: m["device_transition"]["foreign"].__setitem__(k, v))
            self.assertEqual(self._replay(changed).status, "failed")
        changed = self._mutate_metrics(lambda m: m["device_transition"]["foreign"].__setitem__("foreign_device", m["device_transition"]["foreign"]["original_device"]))
        self.assertEqual(self._replay(changed).status, "failed")
        for phase in ("on", "reenabled"):
            for key, value in (("hlod_selected_parents", 0), ("hlod_selected_splats", 8)):
                changed = self._mutate_metrics(lambda m, p=phase, k=key, v=value: m["lod_policy_transition"][p]["stats"].__setitem__(k, v))
                self.assertEqual(self._replay(changed).status, "failed")
        # One-route PR-7 (OD-3): LOD off is the leaves cut on the HLOD route; a parent, a thinner cut, a canonical
        # route or the old canonical-leaves reason is rejected.
        for key, value in (("hlod_active", False), ("hlod_selected_parents", 1), ("hlod_selected_splats", 7),
                           ("hlod_reason", "lod_disabled_canonical_leaves")):
            changed = self._mutate_metrics(lambda m, k=key, v=value: m["lod_policy_transition"]["off"]["stats"].__setitem__(k, v))
            self.assertEqual(self._replay(changed).status, "failed")
        # The setter refuses the lower limit once. The existing limit and full leaves cut stay active.
        for key, value in (("hlod_reason", "inactive"), ("refusal_key", ""), ("hlod_active", False),
                           ("hlod_world_draw_records", 0), ("hlod_selected_splats", 4), ("hlod_selected_parents", 1),
                           ("max_splats_after", 4), ("max_splats_refusals", 0)):
            with self.subTest(control=key):
                def corrupt_over_cap(metrics):
                    over = metrics["lod_policy_transition"]["off_over_cap"]
                    self.assertNotEqual(over[key], value)
                    over[key] = value
                changed = self._mutate_metrics(corrupt_over_cap)
                result = self._replay(changed)
                self.assertEqual(result.status, "failed")
                self.assertIn("LOD.off_over_cap:", " ".join(result.reasons))

        def remove_limits(metrics):
            over = metrics["lod_policy_transition"]["off_over_cap"]
            over.pop("max_splats_before")
            over.pop("max_splats_after")

        result = self._replay(self._mutate_metrics(remove_limits))
        self.assertEqual(result.status, "failed")
        self.assertIn("LOD.off_over_cap:", " ".join(result.reasons))
        changed = self._mutate_metrics(lambda m: m["lod_policy_transition"].pop("off_over_cap"))
        self.assertEqual(self._replay(changed).status, "failed")

    def test_current_gpu_count_and_full_header_are_required(self) -> None:
        for phase in ("on", "off", "reenabled"):
            def replace_count(metrics, phase=phase):
                gpu = metrics["lod_policy_transition"][phase]["gpu_sort_count"]
                count = gpu["element_count"] + 1
                # Corrupt the complete original readback coherently: rejection
                # must compare actual GPU coverage to selected/current leaves,
                # not merely compare parsed fields to the same corrupted bytes.
                values = [(count + 255) // 256, 1, 1, count, 0, count]
                gpu["header_hex"] = b"".join(v.to_bytes(4, "little") for v in values).hex()
                for key, value in zip(("dispatch_x", "dispatch_y", "dispatch_z", "element_count", "overflow_flag", "unclamped_total"), values):
                    gpu[key] = value
            with self.subTest(phase=phase, mutation="wrong_count"):
                self.assertEqual(self._replay(self._mutate_metrics(replace_count)).status, "failed")
            for key, value in (("header_bytes", 16), ("header_hex", ""), ("overflow_flag", 1),
                               ("count_buffer_rid", 0), ("relative", False)):
                with self.subTest(phase=phase, key=key):
                    changed = self._mutate_metrics(lambda m, p=phase, k=key, v=value:
                        m["lod_policy_transition"][p]["gpu_sort_count"].__setitem__(k, v))
                    self.assertEqual(self._replay(changed).status, "failed")
            for key in ("gpu_sort_count", "async_sort_count"):
                changed = self._mutate_metrics(lambda m, p=phase, k=key: m["lod_policy_transition"][p].pop(k))
                self.assertEqual(self._replay(changed).status, "failed")

    def test_gpu_count_requires_current_frame_source_and_device(self) -> None:
        for key in ("renderer_frame", "pass_frame", "source_data_id", "input_source_generation", "device_instance_id"):
            with self.subTest(key=key):
                changed = self._mutate_metrics(lambda m, k=key:
                    m["lod_policy_transition"]["off"]["gpu_sort_count"].__setitem__(k,
                        m["lod_policy_transition"]["off"]["gpu_sort_count"][k] - 1))
                self.assertEqual(self._replay(changed).status, "failed")
        def stale_frame(metrics):
            gpu = metrics["lod_policy_transition"]["off"]["gpu_sort_count"]
            gpu["renderer_frame"] -= 1
            gpu["pass_frame"] -= 1
        # Both frame fields remain internally consistent but refer to an older
        # pass, so comparison to the actual completed renderer frame is required.
        self.assertEqual(self._replay(self._mutate_metrics(stale_frame)).status, "failed")

    def test_transition_consumer_wiring_mutation_is_detected(self) -> None:
        # Mutate actual captured bytes, then delete this check's call effect.
        # This positive return is a consumer mutation, never a producer fixture.
        changed = self._mutate_metrics(lambda m: m.pop("publication_transitions"))
        self.assertEqual(self._replay(changed).status, "failed")
        with mock.patch.object(runtime_validation, "_hlod_transition_proof_failures", return_value=[]):
            self.assertEqual(self._replay(changed).status, "passed")
        self.assertEqual(self._replay(changed).status, "failed")


if __name__ == "__main__":
    unittest.main()
