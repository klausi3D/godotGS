#!/usr/bin/env python3
"""Preset/backup state machine for run_export_smoke.py (#825).

`tests/examples/godot/test_project/export_presets.cfg` is gitignored, so a
developer's own copy would be destroyed *invisibly* -- `git status` never shows
it. The runner therefore refuses to take it over without `--overwrite-preset`,
and moves it to `export_presets.cfg.smoke-backup` for the duration of a run.

That backup is itself state, with three possible starting conditions, and an
earlier version of the fix handled only one of them:

  1. no backup                 -- normal
  2. backup + generated preset -- a previous run died mid-flight
  3. backup + no preset        -- a previous run died between the two moves

In (2) and (3) that version called `backup_path.unlink()` unconditionally,
deleting the developer's only surviving original in exactly the crash-recovery
case the backup existed to serve: the preservation fix had relocated its own
defect from the happy path to the recovery path. These tests pin all three
states, and assert that a refusal leaves every byte on disk untouched.
"""

from __future__ import annotations

import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(Path(__file__).resolve().parent))

import run_export_smoke as smoke  # noqa: E402

ORIGINAL_PRESET_BYTES = "[preset.0]\nname=\"My Own Preset\"\n"
GENERATED_MARKER = "custom_template/release="


PROBE_FILE = ROOT / "tests" / "examples" / "godot" / "test_project" / "tests" / "export_smoke_probe.gd"


class IncompleteTemplateSetIsNamedTests(unittest.TestCase):
    """A debug-only stock template set must be named, not filed under "unrelated".

    `EditorExportPlatformPC::has_valid_export_configuration()` accepts
    `dvalid || rvalid` (editor/export/editor_export_platform_pc.cpp:114), so a
    stock DEBUG template installed with the RELEASE template absent lets
    `--export-release` pass `can_export()`. No refusal prefix is emitted;
    `template_path` then resolves EMPTY, which also skips the
    `Template file not found: "<path>"` message because that branch is guarded by
    `!template_path.is_empty()`; and the copy of an empty source fails with
    `Prepare Template: Failed to copy export template.`

    The control classified that as `unrelated_failure`, whose message tells the
    operator a timeout or a crash looks identical -- true in general, and useless
    for the one state that actually produced it.

    It remains a FAILURE. The same sentence is printed by a copy that failed on
    I/O and carries no path to separate them, so passing on it would trade a
    bounded false failure for a bounded false pass (#873 review).
    """

    #: What the editor prints on that route: add_message() renders an error as
    #: "<category>: <text>" (editor/export/editor_export_platform.h:254).
    DEBUG_ONLY_OUTPUT = (
        "Godot Engine v4.5.rc.custom_build - https://godotengine.org\n"
        "ERROR: Prepare Template: Failed to copy export template.\n"
        "   at: add_message (editor/export/editor_export_platform.h:254)\n"
    )

    def _classify(self, output: str, *, returncode: int = 1):
        return smoke.negative_control_outcome(returncode, None, output)

    def test_the_debug_only_route_is_named(self) -> None:
        outcome, detail = self._classify(self.DEBUG_ONLY_OUTPUT)
        self.assertEqual(
            outcome,
            "incomplete_template_set",
            "the debug-only template set is still reported as an unrelated failure",
        )
        self.assertIn("release template", detail)

    def test_it_still_fails_the_control(self) -> None:
        """Fail-closed: naming the state must not have turned it into a pass.

        A copy that failed on I/O prints the same sentence, so this outcome is
        not evidence that the empty custom_template/release was detected.
        """
        outcome, _detail = self._classify(self.DEBUG_ONLY_OUTPUT)
        self.assertNotIn(
            outcome,
            smoke.NEGATIVE_CONTROL_PASSING_OUTCOMES,
            "an ambiguous template-copy failure became a passing outcome",
        )

    def test_a_genuine_refusal_is_still_export_rejected(self) -> None:
        """Discrimination: the real rejection path must be untouched."""
        refusal = (
            "ERROR: Cannot export project with preset \"Windows Desktop\" "
            "due to configuration errors:\n"
            "No export template found at the expected path:\n"
            "  .../export_templates/4.5.rc/windows_release_x86_64.exe\n"
        )
        outcome, _detail = self._classify(refusal)
        self.assertEqual(outcome, "export_rejected")
        self.assertIn(outcome, smoke.NEGATIVE_CONTROL_PASSING_OUTCOMES)

    def test_an_unrelated_failure_is_still_unrelated(self) -> None:
        """The other half: this must not have become a catch-all for red exports."""
        outcome, detail = self._classify(
            "ERROR: Save PCK: Can't open file to read from path \"res://foo\".\n"
        )
        self.assertEqual(outcome, "unrelated_failure")
        self.assertIn("carries no missing-template rejection", detail)

    def test_a_timeout_is_still_a_timeout(self) -> None:
        """A hang that happened to print the copy failure is still a hang."""
        outcome, _detail = smoke.negative_control_outcome(
            124, None, self.DEBUG_ONLY_OUTPUT, timed_out=True
        )
        self.assertEqual(outcome, "unrelated_failure")

    def test_a_produced_binary_still_outranks_the_message(self) -> None:
        """`undetected` is the worst case and must not be masked by this branch."""
        with tempfile.TemporaryDirectory() as tmp:
            binary = Path(tmp) / "gs_export_smoke.exe"
            binary.write_bytes(b"GaussianSplat gaussian_splatting")
            outcome, _detail = smoke.negative_control_outcome(
                1, binary, self.DEBUG_ONLY_OUTPUT
            )
        self.assertEqual(outcome, "undetected")


class DeadlineOverrunIsNotABlankWindowTests(unittest.TestCase):
    """A timeout must not be reported -- or tolerated -- as a blank viewport (#873).

    The post-await deadline break added for the previous review round created a
    state the earlier code could not reach: the proof loop ends holding COMPLETE
    evidence (splats, pipeline green, non-background samples) because the frame
    that produced it finished after the bound. The reporting ladder had no case
    for it, so it fell through to `_fail_visual()` -- which names a blank window
    and an interactive-desktop remedy that did not happen, and quits with
    EXIT_NO_VISUAL_EVIDENCE, the single code `--allow-blank-viewport` downgrades
    to a PASS. The deadline the probe had just enforced was handed back through
    the visual-evidence tolerance.

    These cases are executable: they exercise the runner's real classification
    function. The probe-side half is asserted by ProbeDeadlineOrderingTests, which
    can only read the source.
    """

    #: What the probe emits for a genuinely blank window: the GPU did the work and
    #: the read-back was empty. This is the one outcome the flag may downgrade.
    BLANK_WINDOW = {
        "status": "failed_visual_evidence",
        "pipeline_evidence_ok": True,
        "visual_evidence_ok": False,
        "deadline_exceeded": False,
        "visible_splats_max": 4096,
    }

    def test_a_genuinely_blank_window_is_still_downgradable(self) -> None:
        """Discrimination first: the tolerance must keep working, or this is a ban."""
        self.assertTrue(
            smoke.probe_outcome_is_downgradable_blank_viewport(
                smoke.PROBE_EXIT_NO_VISUAL_EVIDENCE, dict(self.BLANK_WINDOW)
            ),
            "the blank-window tolerance no longer recognises the case it exists for",
        )

    def test_a_deadline_overrun_is_not_downgradable(self) -> None:
        """The metrics say the clock ended the run; that is a timeout, not a window."""
        overrun = dict(self.BLANK_WINDOW, deadline_exceeded=True)
        self.assertFalse(
            smoke.probe_outcome_is_downgradable_blank_viewport(
                smoke.PROBE_EXIT_NO_VISUAL_EVIDENCE, overrun
            ),
            "a deadline overrun could be downgraded to a pass by --allow-blank-viewport",
        )

    def test_complete_visual_evidence_is_not_downgradable(self) -> None:
        """`visual_evidence_ok` true means the window did NOT read back blank."""
        complete = dict(self.BLANK_WINDOW, visual_evidence_ok=True)
        self.assertFalse(
            smoke.probe_outcome_is_downgradable_blank_viewport(
                smoke.PROBE_EXIT_NO_VISUAL_EVIDENCE, complete
            ),
            "an outcome whose own metrics report good visual evidence was accepted "
            "as a blank window",
        )

    def test_the_probes_own_deadline_exit_code_is_not_downgradable(self) -> None:
        """End to end with the code the probe now uses: exit 1, not exit 4."""
        self.assertFalse(
            smoke.probe_outcome_is_downgradable_blank_viewport(
                1, dict(self.BLANK_WINDOW, deadline_exceeded=True, visual_evidence_ok=True)
            )
        )

    def test_missing_or_partial_metrics_are_not_downgradable(self) -> None:
        """Fail closed: no metrics, or no pipeline evidence, is not this case."""
        self.assertFalse(
            smoke.probe_outcome_is_downgradable_blank_viewport(
                smoke.PROBE_EXIT_NO_VISUAL_EVIDENCE, None
            )
        )
        self.assertFalse(
            smoke.probe_outcome_is_downgradable_blank_viewport(
                smoke.PROBE_EXIT_NO_VISUAL_EVIDENCE,
                dict(self.BLANK_WINDOW, pipeline_evidence_ok=False),
            )
        )
        self.assertFalse(
            smoke.probe_outcome_is_downgradable_blank_viewport(
                smoke.PROBE_EXIT_NO_VISUAL_EVIDENCE,
                dict(self.BLANK_WINDOW, status="passed"),
            )
        )

    def test_the_probe_reports_the_overrun_as_its_own_cause(self) -> None:
        """Source side: the ladder has a deadline case, ahead of the blank-window one.

        Mode: an ordering read of the GDScript, which cannot be executed here.
        """
        lines = PROBE_FILE.read_text(encoding="utf-8").splitlines()
        source = "\n".join(lines)
        self.assertIn(
            'metrics["deadline_exceeded"] = _deadline_exceeded(proof_started_ms, PROOF_DEADLINE_SEC)',
            source,
            "the probe no longer records whether the loop ended on the clock",
        )

        def index_of(needle: str) -> int:
            for offset, line in enumerate(lines):
                if needle in line:
                    return offset
            self.fail(f"anchor not found in the probe: {needle!r}")

        deadline_case = index_of('if bool(metrics["deadline_exceeded"]) and bool(metrics["visual_evidence_ok"]):')
        blank_case = index_of("\t_fail_visual(")
        self.assertLess(
            deadline_case,
            blank_case,
            "the blank-window failure is reached before the deadline case, so a "
            "timeout is still reported as a blank window",
        )

        # ...and it must not borrow the downgradable exit code. Comments are
        # stripped first: this block explains in prose why it does NOT use
        # EXIT_NO_VISUAL_EVIDENCE, and an assertion that reads prose would fail on
        # the explanation while passing on the mistake.
        between = "\n".join(
            line for line in lines[deadline_case:blank_case]
            if not line.strip().startswith("#")
        )
        self.assertIn("EXIT_GENERIC_FAILURE", between)
        self.assertNotIn("EXIT_NO_VISUAL_EVIDENCE", between)
        self.assertNotIn("_fail_visual", between)


class ProbeDeadlineOrderingTests(unittest.TestCase):
    """The blocking probe may not pass on evidence observed after its bound (#873).

    Both loops used to test the clock only at the top, before their awaits. A
    frame that begins inside the bound can finish outside it, and the evidence it
    produced was accepted -- so a release-blocking probe with a 120-second
    deadline could pass at any time after it. The proof loop had the same shape of
    hole around `MIN_PROOF_FRAMES`: the floor was consulted only when deciding
    whether to STOP, never before accepting, so a first-frame coincidence passed
    the gate on transient output.

    **Mode:** this is a source-ORDERING guard, not an execution test. The probe
    runs inside an exported binary on a GPU runner and cannot be executed here, so
    what is asserted is that the guard sits between the await and the acceptance
    in the source -- the property the review asked for. A green result here says
    nothing about a real export run.
    """

    @classmethod
    def setUpClass(cls) -> None:
        cls.lines = PROBE_FILE.read_text(encoding="utf-8").splitlines()

    def _index(self, needle: str, start: int = 0, what: str = "") -> int:
        for offset, line in enumerate(self.lines[start:], start=start):
            if needle in line:
                return offset
        self.fail(f"anchor not found in the probe: {what or needle!r}")

    def test_the_anchors_this_guard_reads_still_exist(self) -> None:
        """Non-vacuity: every assertion below is an ordering over these lines."""
        for anchor in (
            "func _deadline_exceeded(",
            "while not _deadline_exceeded(wait_started_ms, RENDERER_WAIT_DEADLINE_SEC):",
            'metrics["renderer_available"] = true',
            "await RenderingServer.frame_post_draw",
            "_pass(",
        ):
            with self.subTest(anchor=anchor):
                self._index(anchor, what=anchor)

    def test_the_renderer_is_not_accepted_after_the_bound(self) -> None:
        loop = self._index("while not _deadline_exceeded(wait_started_ms")
        awaited = self._index("await process_frame", loop)
        accept = self._index('metrics["renderer_available"] = true', awaited)
        guard = self._index("_deadline_exceeded(wait_started_ms", awaited)
        self.assertLess(
            guard,
            accept,
            "the renderer-wait loop accepts a renderer without re-checking the "
            "deadline after its await",
        )

    def test_proof_evidence_is_not_accepted_after_the_bound(self) -> None:
        drawn = self._index("await RenderingServer.frame_post_draw")
        passed = self._index("_pass(", drawn)
        guard = self._index("_deadline_exceeded(proof_started_ms", drawn)
        self.assertLess(
            guard,
            passed,
            "the proof loop passes on evidence gathered after frame_post_draw "
            "without re-checking the deadline",
        )

    def test_the_success_path_enforces_the_settling_floor(self) -> None:
        drawn = self._index("await RenderingServer.frame_post_draw")
        passed = self._index("_pass(", drawn)
        conditions = [
            line for line in self.lines[drawn:passed]
            if line.strip().startswith("if ") and "MIN_PROOF_FRAMES" in line
        ]
        self.assertTrue(
            conditions,
            "nothing between frame_post_draw and the success call mentions "
            "MIN_PROOF_FRAMES; the floor still gates only the stop condition",
        )
        self.assertIn("_visual_evidence_ok()", conditions[-1])
        self.assertIn("_pipeline_evidence_ok()", conditions[-1])

    def test_the_frame_counter_means_frames_observed(self) -> None:
        """The floor is only a floor if the number it compares is the right one.

        `frame` was incremented before the await and read after it, so it was one
        behind at the accept and level at the stop -- the same constant meaning two
        different counts.
        """
        source = "\n".join(self.lines)
        self.assertIn("var proof_frames := 0", source)
        self.assertIn("proof_frames += 1", source)
        self.assertNotIn("var frame := -1", source)


class ProbeRadianceTests(unittest.TestCase):
    """The probe scene must be able to put a non-black pixel on screen (#992).

    `test_project/project.godot` sets `indirect_sh_scale=0.0`, and the renderer
    multiplies every splat's base colour by that value. The probe scene has no
    light and a black background, so unless the probe pins the setting, a fully
    working export draws black splats on black. The blocking CI job then fails on
    every run and says nothing about the template. That happened on every master
    run from #873 to #992.

    **Mode:** source-ordering read. The probe only runs on the Windows GPU job,
    which is skipped on pull requests, so without this read nothing in PR CI
    notices the pin being removed. The runtime proof that the pin is what makes
    the difference (blank without it, rendered with it, blank again with no splat
    node) is recorded in #992, not here.
    """

    PIN_CALL = "ProjectSettings.set_setting(INDIRECT_SH_SCALE_SETTING, PROOF_INDIRECT_SH_SCALE)"
    NODE_CREATION = 'ClassDB.instantiate("GaussianSplatNode3D")'

    @classmethod
    def setUpClass(cls) -> None:
        cls.lines = PROBE_FILE.read_text(encoding="utf-8").splitlines()

    def _function_body(self, name: str) -> list[str]:
        """Code lines (comments and blanks dropped) of the top-level `func name(`.

        The body ends at the next non-indented line. A lexical position anywhere
        in the file is NOT enough (#993 review): a pin moved into a helper that is
        declared earlier but never called would still sit above the node creation.
        """
        start = next(
            (offset for offset, line in enumerate(self.lines) if line.startswith(f"func {name}(")),
            None,
        )
        if start is None:
            self.fail(f"func {name}() not found in the probe")
        body: list[str] = []
        for line in self.lines[start + 1:]:
            if line and not line[0].isspace():
                break
            stripped = line.strip()
            if stripped and not stripped.startswith("#"):
                body.append(stripped)
        if not body:
            self.fail(f"func {name}() has no code lines")
        return body

    def _only_index(self, body: list[str], needle: str, where: str) -> int:
        hits = [offset for offset, line in enumerate(body) if needle in line]
        if len(hits) != 1:
            self.fail(f"expected exactly one {needle!r} in {where}, found {len(hits)}")
        return hits[0]

    def test_the_project_value_is_pinned_before_the_splat_node_exists(self) -> None:
        source = "\n".join(self.lines)
        self.assertIn(
            'const INDIRECT_SH_SCALE_SETTING := "rendering/gaussian_splatting/lighting/indirect_sh_scale"',
            source,
        )
        self.assertIn("const PROOF_INDIRECT_SH_SCALE := 1.0", source)
        # Both in the SAME function, the one that creates the node.
        setup = self._function_body("_setup_scene")
        pin = self._only_index(setup, self.PIN_CALL, "_setup_scene()")
        node = self._only_index(setup, self.NODE_CREATION, "_setup_scene()")
        self.assertLess(
            pin,
            node,
            "the splat node is created before indirect_sh_scale is pinned, so its first "
            "frames render with the project's 0.0",
        )

    def test_the_pin_is_on_the_executed_path(self) -> None:
        """_init defers _run, _run calls _setup_scene, and nothing else creates the node."""
        self._only_index(self._function_body("_init"), 'call_deferred("_run")', "_init()")
        self._only_index(self._function_body("_run"), "_setup_scene()", "_run()")
        creation_sites = [
            line for line in self.lines
            if self.NODE_CREATION in line and not line.strip().startswith("#")
        ]
        self.assertEqual(
            len(creation_sites),
            1,
            "the splat node is created somewhere other than _setup_scene(), so the pin "
            "there no longer covers every node the probe renders",
        )

    def test_the_blank_readback_is_not_blamed_on_the_desktop(self) -> None:
        source = "\n".join(line for line in self.lines if not line.strip().startswith("#"))
        self.assertNotIn("Needs an interactive desktop session", source)


class PresetStateTestCase(unittest.TestCase):
    """Repoints the module at a temp project dir so no real config is touched."""

    def setUp(self) -> None:
        self.stack = tempfile.TemporaryDirectory()
        self.addCleanup(self.stack.cleanup)
        self.project_dir = Path(self.stack.name) / "test_project"
        self.project_dir.mkdir(parents=True)

        self._saved_project_dir = smoke.PROJECT_DIR
        smoke.PROJECT_DIR = self.project_dir
        self.addCleanup(self._restore_project_dir)

        self.preset, self.backup = smoke.preset_paths()

    def _restore_project_dir(self) -> None:
        smoke.PROJECT_DIR = self._saved_project_dir

    def _write(self, path: Path, text: str) -> None:
        path.write_text(text, encoding="utf-8")

    def assertUnchanged(self, path: Path, expected: str) -> None:
        self.assertTrue(path.exists(), f"{path.name} was deleted")
        self.assertEqual(path.read_text(encoding="utf-8"), expected, f"{path.name} was rewritten")


class StateOneNoBackupTests(PresetStateTestCase):
    """State 1: no backup file present."""

    def test_clean_project_proceeds(self) -> None:
        self.assertIsNone(smoke.preset_state_error(overwrite_allowed=False))
        self.assertIsNone(smoke.preset_state_error(overwrite_allowed=True))

    def test_existing_preset_refuses_without_the_flag(self) -> None:
        self._write(self.preset, ORIGINAL_PRESET_BYTES)
        refusal = smoke.preset_state_error(overwrite_allowed=False)
        self.assertIsNotNone(refusal)
        self.assertIn("--overwrite-preset", refusal)
        self.assertUnchanged(self.preset, ORIGINAL_PRESET_BYTES)

    def test_existing_preset_proceeds_with_the_flag(self) -> None:
        self._write(self.preset, ORIGINAL_PRESET_BYTES)
        self.assertIsNone(smoke.preset_state_error(overwrite_allowed=True))


class StateTwoBackupAndPresetTests(PresetStateTestCase):
    """State 2: a previous run died between backing up and restoring."""

    def setUp(self) -> None:
        super().setUp()
        self._write(self.backup, ORIGINAL_PRESET_BYTES)
        self._write(self.preset, "generated-by-a-previous-run\n")

    def test_refuses_even_with_the_overwrite_flag(self) -> None:
        for allowed in (False, True):
            with self.subTest(overwrite_allowed=allowed):
                refusal = smoke.preset_state_error(overwrite_allowed=allowed)
                self.assertIsNotNone(refusal, "a leftover backup must never be silently consumed")
                self.assertIn("interrupted", refusal)
                self.assertIn(self.backup.name, refusal)

    def test_refusal_message_says_the_flag_does_not_override_it(self) -> None:
        refusal = smoke.preset_state_error(overwrite_allowed=True)
        self.assertIn("--overwrite-preset does not override this", refusal)

    def test_refusal_touches_neither_file(self) -> None:
        smoke.preset_state_error(overwrite_allowed=True)
        self.assertUnchanged(self.backup, ORIGINAL_PRESET_BYTES)
        self.assertUnchanged(self.preset, "generated-by-a-previous-run\n")

    def test_the_original_defect_would_have_destroyed_the_backup(self) -> None:
        """Names the regression: this is the file the old code unlinked.

        The pre-flight must refuse *before* anything reaches `_write_preset`,
        and `_write_preset` must refuse too if it is ever called anyway.
        """
        self.assertIsNotNone(smoke.preset_state_error(overwrite_allowed=True))
        with self.assertRaises(RuntimeError) as ctx:
            smoke._write_preset(ROOT / "tests" / "runtime" / "run_export_smoke.py", self.backup)
        self.assertIn("backup", str(ctx.exception))
        self.assertUnchanged(self.backup, ORIGINAL_PRESET_BYTES)


class StateThreeBackupOnlyTests(PresetStateTestCase):
    """State 3: a previous run died after moving the preset aside."""

    def setUp(self) -> None:
        super().setUp()
        self._write(self.backup, ORIGINAL_PRESET_BYTES)

    def test_refuses_with_and_without_the_flag(self) -> None:
        for allowed in (False, True):
            with self.subTest(overwrite_allowed=allowed):
                refusal = smoke.preset_state_error(overwrite_allowed=allowed)
                self.assertIsNotNone(refusal)
                self.assertIn(self.backup.name, refusal)

    def test_refusal_leaves_the_only_surviving_copy_alone(self) -> None:
        smoke.preset_state_error(overwrite_allowed=True)
        self.assertUnchanged(self.backup, ORIGINAL_PRESET_BYTES)
        self.assertFalse(self.preset.exists())


class HappyPathRoundTripTests(PresetStateTestCase):
    def test_write_then_restore_returns_the_original_bytes(self) -> None:
        self._write(self.preset, ORIGINAL_PRESET_BYTES)
        self.assertIsNone(smoke.preset_state_error(overwrite_allowed=True))

        generated = smoke._write_preset(ROOT / "bin", self.backup)
        self.assertTrue(self.backup.exists())
        self.assertEqual(self.backup.read_text(encoding="utf-8"), ORIGINAL_PRESET_BYTES)
        self.assertIn(GENERATED_MARKER, generated.read_text(encoding="utf-8"))

        smoke._restore_preset(generated, self.backup)
        self.assertUnchanged(self.preset, ORIGINAL_PRESET_BYTES)
        self.assertFalse(self.backup.exists(), "the backup must be consumed by a successful restore")

    def test_restore_with_no_backup_just_removes_the_generated_preset(self) -> None:
        self.assertIsNone(smoke.preset_state_error(overwrite_allowed=False))
        generated = smoke._write_preset(ROOT / "bin", self.backup)
        self.assertTrue(generated.exists())
        smoke._restore_preset(generated, self.backup)
        self.assertFalse(self.preset.exists())
        self.assertFalse(self.backup.exists())


class BinaryPathResolutionTests(unittest.TestCase):
    """A path validated in one working directory and used from another.

    `--editor-binary` / `--template` are checked with the caller's cwd but the
    subprocess runs with cwd=ROOT, so a relative path that passed the existence
    check would then not be found. Both must come back absolute.
    """

    def setUp(self) -> None:
        self.stack = tempfile.TemporaryDirectory()
        self.addCleanup(self.stack.cleanup)
        self.here = Path(self.stack.name).resolve()
        self.binary = self.here / "godot-stub.exe"
        self.binary.write_bytes(b"stub")

        saved_cwd = Path.cwd()
        os.chdir(self.here)
        self.addCleanup(os.chdir, saved_cwd)

    def test_relative_editor_binary_resolves_against_the_callers_cwd(self) -> None:
        resolved = smoke._resolve_editor("godot-stub.exe")
        self.assertIsNotNone(resolved)
        self.assertTrue(resolved.is_absolute(), f"{resolved} is relative and would break under cwd=ROOT")
        self.assertEqual(resolved, self.binary)

    def test_relative_template_resolves_against_the_callers_cwd(self) -> None:
        resolved = smoke._resolve_template("godot-stub.exe")
        self.assertIsNotNone(resolved)
        self.assertTrue(resolved.is_absolute())
        self.assertEqual(resolved, self.binary)

    def test_missing_relative_path_is_still_rejected(self) -> None:
        self.assertIsNone(smoke._resolve_editor("no-such-binary.exe"))
        self.assertIsNone(smoke._resolve_template("no-such-binary.exe"))


class NegativeControlPresetTests(PresetStateTestCase):
    """`--expect-stock-template-failure` must actually write an EMPTY template path.

    The whole control rests on this substitution. If it silently kept writing the
    template path the control would run the *positive* configuration and report
    the reassuring answer, which is worse than not having it.
    """

    def test_default_writes_the_template_path(self) -> None:
        generated = smoke._write_preset(ROOT / "bin", self.backup)
        text = generated.read_text(encoding="utf-8")
        self.assertIn(f'custom_template/release="{(ROOT / "bin").resolve().as_posix()}"', text)

    def test_empty_string_is_honoured_rather_than_treated_as_unset(self) -> None:
        # `""` is falsy, so a truth test here would fall back to the template
        # path and quietly turn the negative control into a second positive run.
        generated = smoke._write_preset(ROOT / "bin", self.backup, custom_template_release="")
        self.assertIn('custom_template/release=""', generated.read_text(encoding="utf-8"))


# What the editor actually prints when it refuses the export because no template
# can be resolved. Assembled from the engine sources this control keys off:
#   editor/editor_node.cpp                     -- the untranslated refusal prefix
#   editor/export/editor_export_platform.cpp   -- the translated reason + the path
#   editor/file_system/editor_paths.h          -- export_templates_folder
#   platform/windows/export/export_plugin.cpp  -- windows_release_x86_64.exe
GENUINE_REJECTION_OUTPUT = """\
Godot Engine v4.5.stable.custom_build - https://godotengine.org
Registering GaussianSplatting types
ERROR: Cannot export project with preset "Export Smoke" due to configuration errors:
No export template found at the expected path:
C:/Users/runner/AppData/Roaming/Godot/export_templates/4.5.stable/windows_debug_x86_64.exe
No export template found at the expected path:
C:/Users/runner/AppData/Roaming/Godot/export_templates/4.5.stable/windows_release_x86_64.exe

   at: _dispatch_export (editor/editor_node.cpp:1268)
ERROR: Project export for preset "Export Smoke" failed.
"""

# The same refusal on a runner whose editor language is not English: every TTR()
# string is translated, the vformat() prefix and the interpolated path are not.
# This is the case that rules out matching the English message text.
# Codex #873: the RELEASE template resolved; only the DEBUG one is missing, and
# an unrelated preset validation then failed. Godot appends the missing debug
# path first, so this output carries the refusal prefix, the reason marker and a
# path under `export_templates` -- none of which says anything about the release
# template. Modelled here because the pre-existing unrelated-error fixture omits
# the independently generated debug-template diagnostic.
MISSING_DEBUG_TEMPLATE_ONLY_OUTPUT = """ERROR: Cannot export project with preset "Export Smoke" due to configuration errors:
No export template found at the expected path:
C:/Users/runner/AppData/Roaming/Godot/export_templates/4.5.stable/windows_debug_x86_64.exe
Invalid export option value for "application/icon": file not found.
ERROR: Project export for preset "Export Smoke" failed.
"""

GENUINE_REJECTION_OUTPUT_TRANSLATED = """\
ERROR: Cannot export project with preset "Export Smoke" due to configuration errors:
Keine Exportvorlage unter dem erwarteten Pfad gefunden:
C:/Users/runner/AppData/Roaming/Godot/export_templates/4.5.stable/windows_release_x86_64.exe
ERROR: Project export for preset "Export Smoke" failed.
"""

# A configuration error that is NOT the one this control is about. It reaches the
# same refusal prefix, so the prefix alone cannot be the whole signal.
UNRELATED_CONFIG_ERROR_OUTPUT = """\
ERROR: Cannot export project with preset "Export Smoke" due to configuration errors:
A texture format must be selected to export the project. Please select at least one texture format.
ERROR: Project export for preset "Export Smoke" failed.
"""

UNRELATED_RESOURCE_ERROR_OUTPUT = """\
ERROR: Cannot open file 'res://tests/fixtures/synthetic_cube.ply'.
   at: _load (core/io/resource_loader.cpp:283)
ERROR: Failed to load resource. Export aborted.
"""

TIMEOUT_OUTPUT = "Godot Engine v4.5.stable.custom_build\nEditor started, importing...\n"


class NegativeControlOutcomeTests(unittest.TestCase):
    """The outcomes of `--expect-stock-template-failure`, and which of them pass.

    The rule this class pins: the control passes only on a *positive finding*
    (a proven missing-template rejection, or a produced stock binary). "The
    export did not succeed" is not a finding -- a timeout, a crash and an
    unrelated resource error all satisfy it. An earlier version classified every
    nonzero exit as `export_rejected` and reported green, so the discrimination
    test could itself pass vacuously: the one thing it exists to rule out.

    Both directions are asserted here on purpose. Making unrelated failures red
    is only worth something if the genuine rejection is still green -- otherwise
    the fix could "pass" by failing everything.
    """

    def setUp(self) -> None:
        self.stack = tempfile.TemporaryDirectory()
        self.addCleanup(self.stack.cleanup)
        self.here = Path(self.stack.name)

    def _binary(self, name: str, *, gs_symbols: bool) -> Path:
        path = self.here / name
        body = b"MZ" + b"\x00" * 64
        if gs_symbols:
            body += b"".join(smoke.REQUIRED_TEMPLATE_SYMBOLS)
        path.write_bytes(body)
        return path

    @property
    def _absent(self) -> Path:
        return self.here / "never-written.exe"

    # --- the one failure mode that is allowed to pass ------------------------

    def test_the_expected_missing_template_rejection_passes(self) -> None:
        outcome, detail = smoke.negative_control_outcome(1, self._absent, GENUINE_REJECTION_OUTPUT)
        self.assertEqual(outcome, "export_rejected")
        self.assertIn("could not resolve an export template", detail)
        self.assertEqual(
            smoke._negative_control_verdict(1, self._absent, GENUINE_REJECTION_OUTPUT), 0
        )

    def test_a_missing_debug_template_is_not_a_release_template_rejection(self) -> None:
        """The release template resolved; only the DEBUG one is missing.

        EditorExportPlatformPC::has_valid_export_configuration() appends the
        missing debug-template path BEFORE later configuration errors, so this
        output carries the refusal prefix, the reason marker, and a path under
        `export_templates` -- while the release template was resolved and the
        export failed for an unrelated reason.

        The classifier used to accept the bare `export_templates` substring
        anywhere in the combined diagnostic, so this passed as `export_rejected`
        and the negative control reported green without ever detecting the
        condition it exists to detect. It must be `unrelated_failure`.
        """
        outcome, detail = smoke.negative_control_outcome(
            1, self._absent, MISSING_DEBUG_TEMPLATE_ONLY_OUTPUT
        )
        self.assertEqual(
            outcome,
            "unrelated_failure",
            f"a missing DEBUG template was misread as a release-template refusal: {detail}",
        )
        self.assertNotEqual(
            smoke._negative_control_verdict(1, self._absent, MISSING_DEBUG_TEMPLATE_ONLY_OUTPUT),
            0,
            "the control passed on a failure that says nothing about the release template",
        )

    def test_the_release_template_rejection_still_passes_alongside_a_debug_path(self) -> None:
        """The discriminating half: the genuine case must still be recognised.

        Godot lists the debug path AND the release path when both are absent, so
        a fix that merely rejected any output mentioning a debug template would
        break the real signal. GENUINE_REJECTION_OUTPUT contains both.
        """
        outcome, _ = smoke.negative_control_outcome(1, self._absent, GENUINE_REJECTION_OUTPUT)
        self.assertEqual(outcome, "export_rejected")
        self.assertIn("windows_debug_x86_64.exe", GENUINE_REJECTION_OUTPUT)

    def test_the_rejection_is_recognised_on_a_non_english_runner(self) -> None:
        # The reason line is TTR()-translated; the refusal prefix and the
        # interpolated template path are not. Keying off the English message
        # text would make this control machine-dependent.
        outcome, _ = smoke.negative_control_outcome(
            1, self._absent, GENUINE_REJECTION_OUTPUT_TRANSLATED
        )
        self.assertEqual(outcome, "export_rejected")

    def test_a_stock_binary_is_detected_and_the_control_passes(self) -> None:
        exported = self._binary("stock.exe", gs_symbols=False)
        outcome, detail = smoke.negative_control_outcome(0, exported, "")
        self.assertEqual(outcome, "stock_template_detected")
        self.assertIn("#825", detail)
        self.assertEqual(smoke._negative_control_verdict(0, exported, ""), 0)

    # --- everything else must be red -----------------------------------------

    def test_a_timeout_is_not_a_rejection(self) -> None:
        outcome, detail = smoke.negative_control_outcome(
            smoke.TIMEOUT_RETURNCODE, self._absent, TIMEOUT_OUTPUT, timed_out=True
        )
        self.assertEqual(outcome, "unrelated_failure")
        self.assertIn("TIMED OUT", detail)
        self.assertEqual(
            smoke._negative_control_verdict(
                smoke.TIMEOUT_RETURNCODE, self._absent, TIMEOUT_OUTPUT, timed_out=True
            ),
            smoke.EXIT_FAIL,
        )

    def test_a_timeout_is_still_a_timeout_when_the_output_looks_like_a_rejection(self) -> None:
        # A run that printed the refusal and then hung was still killed, not
        # refused; the flag is authoritative over the text.
        outcome, _ = smoke.negative_control_outcome(
            smoke.TIMEOUT_RETURNCODE, self._absent, GENUINE_REJECTION_OUTPUT, timed_out=True
        )
        self.assertEqual(outcome, "unrelated_failure")

    def test_the_timeout_flag_is_not_inferred_from_the_exit_code(self) -> None:
        # 124 is a legal exit code for a real process. Without the explicit flag
        # a genuine rejection that happened to exit 124 would be misfiled.
        outcome, _ = smoke.negative_control_outcome(
            smoke.TIMEOUT_RETURNCODE, self._absent, GENUINE_REJECTION_OUTPUT
        )
        self.assertEqual(outcome, "export_rejected")

    def test_a_crash_is_not_a_rejection(self) -> None:
        # 0xC0000409 (STATUS_STACK_BUFFER_OVERRUN) as Windows reports it.
        outcome, detail = smoke.negative_control_outcome(3221225477, self._absent, "")
        self.assertEqual(outcome, "unrelated_failure")
        self.assertEqual(smoke._negative_control_verdict(3221225477, self._absent, ""), smoke.EXIT_FAIL)
        self.assertIn("no missing-template rejection", detail)

    def test_an_unrelated_resource_error_is_not_a_rejection(self) -> None:
        outcome, _ = smoke.negative_control_outcome(1, self._absent, UNRELATED_RESOURCE_ERROR_OUTPUT)
        self.assertEqual(outcome, "unrelated_failure")

    def test_an_unrelated_configuration_error_is_not_a_rejection(self) -> None:
        # Reaches the same untranslated refusal prefix, so the prefix on its own
        # is not sufficient evidence.
        outcome, _ = smoke.negative_control_outcome(1, self._absent, UNRELATED_CONFIG_ERROR_OUTPUT)
        self.assertEqual(outcome, "unrelated_failure")

    def test_a_template_path_without_a_refusal_is_not_a_rejection(self) -> None:
        # The other half: the path can appear in ordinary chatter, so it is not
        # sufficient either.
        chatter = "Loading templates from C:/Users/runner/AppData/Roaming/Godot/export_templates\n"
        outcome, _ = smoke.negative_control_outcome(1, self._absent, chatter)
        self.assertEqual(outcome, "unrelated_failure")

    def test_a_zero_exit_that_produced_no_binary_establishes_nothing(self) -> None:
        # Previously classified as `export_rejected`: an export that claims
        # success and produces nothing is not a detection of anything.
        outcome, detail = smoke.negative_control_outcome(0, self._absent, "")
        self.assertEqual(outcome, "unrelated_failure")
        self.assertIn("SUCCESS", detail)

    def test_a_gs_binary_from_an_empty_preset_fails_the_control(self) -> None:
        # Nothing in the chain noticed, so the positive run's green says nothing.
        exported = self._binary("gs.exe", gs_symbols=True)
        outcome, _ = smoke.negative_control_outcome(0, exported, "")
        self.assertEqual(outcome, "undetected")
        self.assertEqual(smoke._negative_control_verdict(0, exported, ""), smoke.EXIT_FAIL)

    def test_a_gs_binary_is_still_undetected_when_the_export_also_failed(self) -> None:
        exported = self._binary("gs.exe", gs_symbols=True)
        outcome, _ = smoke.negative_control_outcome(1, exported, GENUINE_REJECTION_OUTPUT)
        self.assertEqual(outcome, "undetected")

    # --- the "no binary was produced" claim must be verified, not inferred ----

    def test_a_failed_export_that_left_a_binary_is_not_reported_as_producing_none(self) -> None:
        exported = self._binary("partial.exe", gs_symbols=False)
        outcome, detail = smoke.negative_control_outcome(1, exported, GENUINE_REJECTION_OUTPUT)
        self.assertEqual(outcome, "unrelated_failure")
        self.assertIn("LEFT A BINARY", detail)
        self.assertNotIn("no binary exists", detail)
        self.assertEqual(
            smoke._negative_control_verdict(1, exported, GENUINE_REJECTION_OUTPUT), smoke.EXIT_FAIL
        )

    def test_the_absence_claim_is_read_off_the_filesystem(self) -> None:
        _, detail = smoke.negative_control_outcome(1, self._absent, GENUINE_REJECTION_OUTPUT)
        self.assertIn("no binary exists", detail)
        self.assertIn("checked on disk", detail)

    # --- structural -----------------------------------------------------------

    def test_every_outcome_is_declared(self) -> None:
        # A new outcome nobody listed must not slip through the verdict.
        exported = self._binary("stock.exe", gs_symbols=False)
        cases = (
            (1, None, GENUINE_REJECTION_OUTPUT),
            (0, exported, ""),
            (0, None, ""),
            (1, None, ""),
        )
        for returncode, path, output in cases:
            with self.subTest(returncode=returncode, output=bool(output)):
                outcome, _ = smoke.negative_control_outcome(returncode, path, output)
                self.assertIn(outcome, smoke.NEGATIVE_CONTROL_OUTCOMES)

    def test_the_verdict_uses_a_pass_list_not_a_fail_list(self) -> None:
        # Pins the inversion: an unrecognised outcome must be red. The previous
        # form (`if outcome == "undetected"`) passed everything else by default.
        self.assertTrue(
            set(smoke.NEGATIVE_CONTROL_PASSING_OUTCOMES).issubset(smoke.NEGATIVE_CONTROL_OUTCOMES)
        )
        self.assertEqual(
            sorted(set(smoke.NEGATIVE_CONTROL_OUTCOMES) - set(smoke.NEGATIVE_CONTROL_PASSING_OUTCOMES)),
            ["undetected", "unrelated_failure"],
        )

    def test_the_evidence_helper_requires_both_halves(self) -> None:
        self.assertEqual(smoke.missing_template_rejection_evidence(""), [])
        self.assertEqual(smoke.missing_template_rejection_evidence(UNRELATED_CONFIG_ERROR_OUTPUT), [])
        evidence = smoke.missing_template_rejection_evidence(GENUINE_REJECTION_OUTPUT)
        self.assertIn(smoke.EXPORT_REJECTION_MARKER, evidence)
        self.assertTrue(any(marker in evidence for marker in smoke.MISSING_TEMPLATE_MARKERS))


class CommandResultTests(unittest.TestCase):
    """`_run` must record a kill, not encode it in the exit code."""

    def test_a_normal_run_is_not_marked_as_timed_out(self) -> None:
        result = smoke._run(
            [sys.executable, "-c", "raise SystemExit(3)"],
            cwd=ROOT,
            timeout=120,
            label="exit 3",
        )
        self.assertEqual(result.returncode, 3)
        self.assertFalse(result.timed_out)

    def test_a_process_that_merely_exits_124_is_not_marked_as_timed_out(self) -> None:
        # The reason the flag exists: 124 is an ordinary exit code.
        result = smoke._run(
            [sys.executable, "-c", f"raise SystemExit({smoke.TIMEOUT_RETURNCODE})"],
            cwd=ROOT,
            timeout=120,
            label="exit 124",
        )
        self.assertEqual(result.returncode, smoke.TIMEOUT_RETURNCODE)
        self.assertFalse(result.timed_out)

    def test_a_killed_process_is_marked_as_timed_out(self) -> None:
        result = smoke._run(
            [sys.executable, "-c", "import time; time.sleep(30)"],
            cwd=ROOT,
            timeout=2,
            label="hang",
        )
        self.assertEqual(result.returncode, smoke.TIMEOUT_RETURNCODE)
        self.assertTrue(result.timed_out)

    def test_combined_output_survives_empty_streams(self) -> None:
        result = smoke.CommandResult(["x"], 0, "", "", timed_out=False)
        self.assertEqual(result.combined_output, "\n")


class NegativeControlFlagTests(unittest.TestCase):
    """The CI step passes this flag by name; argparse has to know it.

    Checked through the real parser rather than by grepping the source: a rename
    would otherwise surface as an argparse error inside a self-hosted CI step
    whose log nobody reads until the lane is already red.
    """

    def test_the_flag_is_registered_on_the_real_parser(self) -> None:
        script = ROOT / "tests" / "runtime" / "run_export_smoke.py"
        result = subprocess.run(
            [sys.executable, str(script), "--help"],
            capture_output=True,
            text=True,
            errors="replace",
            check=False,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("--expect-stock-template-failure", result.stdout)
        self.assertIn("--require-binaries", result.stdout)

    def test_an_unknown_flag_is_still_rejected(self) -> None:
        # Discrimination for the test above: `--help` printing something is only
        # evidence if a bogus flag does not also sail through. Deliberately NOT a
        # prefix of the real flag -- argparse accepts unambiguous abbreviations,
        # so a near-miss spelling would be accepted and would then start a real
        # multi-minute export from inside a unit test.
        script = ROOT / "tests" / "runtime" / "run_export_smoke.py"
        result = subprocess.run(
            [sys.executable, str(script), "--not-a-real-flag"],
            capture_output=True,
            text=True,
            errors="replace",
            check=False,
        )
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)



class ExportTargetTests(unittest.TestCase):
    """The Linux export smoke asserts what the Windows one does; only names differ."""

    def test_both_targets_exist_and_name_distinct_binaries(self) -> None:
        self.assertEqual(sorted(smoke.TARGETS), ["linux", "windows"])
        names = {target.exported_name for target in smoke.TARGETS.values()}
        self.assertEqual(len(names), 2)
        self.assertEqual(smoke.TARGETS["linux"].export_template_name, "linux_release.x86_64")
        self.assertEqual(smoke.TARGETS["windows"].export_template_name, "windows_release_x86_64.exe")

    def test_each_target_has_a_preset_template_with_the_placeholders(self) -> None:
        for key, target in smoke.TARGETS.items():
            with self.subTest(target=key):
                text = target.preset_template.read_text(encoding="utf-8")
                self.assertIn("@PRESET_NAME@", text)
                self.assertIn("@CUSTOM_TEMPLATE_RELEASE@", text)
                self.assertIn("custom_template/release=", text)

    def test_the_linux_preset_targets_the_linux_exporter(self) -> None:
        text = smoke.TARGETS["linux"].preset_template.read_text(encoding="utf-8")
        self.assertIn('platform="Linux"', text)
        self.assertNotIn('platform="Windows Desktop"', text)
        self.assertIn('binary_format/architecture="x86_64"', text)

    def test_the_two_presets_agree_on_the_assertion_relevant_settings(self) -> None:
        # The smoke is only the same smoke if what is exported is the same: the
        # whole project, script text mode, a separate pck.
        def keys(target):
            text = target.preset_template.read_text(encoding="utf-8")
            wanted = ("export_filter=", "script_export_mode=", "binary_format/embed_pck=")
            return sorted(line for line in text.splitlines() if line.startswith(wanted))

        self.assertEqual(keys(smoke.TARGETS["linux"]), keys(smoke.TARGETS["windows"]))

    def test_a_linux_missing_template_refusal_is_recognised_for_the_linux_target_only(self) -> None:
        output = (
            'Cannot export project with preset "Export Smoke" due to configuration errors:\n'
            "No export template found at the expected path:\n"
            "/home/runner/.local/share/godot/export_templates/4.5/linux_release.x86_64\n"
        )
        self.assertEqual(smoke.missing_template_rejection_evidence(output), [])
        evidence = smoke.missing_template_rejection_evidence(
            output, (smoke.TARGETS["linux"].export_template_name,)
        )
        self.assertIn("linux_release.x86_64", evidence)
        outcome, _detail = smoke.negative_control_outcome(
            1, None, output, extra_markers=(smoke.TARGETS["linux"].export_template_name,)
        )
        self.assertEqual(outcome, "export_rejected")

    def test_a_host_mismatch_is_a_skip_or_a_failure_never_a_pass_with_require(self) -> None:
        other = "windows" if smoke.platform.system() == "Linux" else "linux"
        code = smoke.main(["--target", other, "--require-binaries"])
        self.assertEqual(code, smoke.EXIT_FAIL)


class PagedWorldPckEncryptionTests(unittest.TestCase):
    """`--paged-world --pck-encryption` writes the pack mode it names (#1632).

    A preset whose encryption keys silently stayed off would turn the refusal run
    into a plain export that streams, and the "all-but-world" run into an
    unencrypted one that proves nothing about the supported encrypted mode.
    """

    def _template(self, target: str) -> str:
        return smoke.TARGETS[target].preset_template.read_text(encoding="utf-8")

    def test_none_leaves_the_preset_unencrypted(self) -> None:
        for target in smoke.TARGETS:
            text = self._template(target)
            self.assertEqual(smoke.apply_pck_encryption(text, "none"), text)

    def test_all_encrypts_everything_including_the_world(self) -> None:
        for target in smoke.TARGETS:
            text = smoke.apply_pck_encryption(self._template(target), "all")
            self.assertIn("encrypt_pck=true", text)
            self.assertIn("encrypt_directory=true", text)
            self.assertIn('encryption_include_filters="*"', text)
            self.assertIn('encryption_exclude_filters=""', text)

    def test_all_but_world_excludes_the_package(self) -> None:
        for target in smoke.TARGETS:
            text = smoke.apply_pck_encryption(self._template(target), "all-but-world")
            self.assertIn("encrypt_pck=true", text)
            self.assertIn('encryption_include_filters="*"', text)
            self.assertIn('encryption_exclude_filters="*.gsplatworld"', text)

    def test_a_missing_key_fails_loudly(self) -> None:
        text = self._template("windows").replace("encrypt_pck=false", "")
        with self.assertRaises(RuntimeError):
            smoke.apply_pck_encryption(text, "all")
        with self.assertRaises(ValueError):
            smoke.apply_pck_encryption(self._template("windows"), "some")


class PagedWorldVerdictTests(unittest.TestCase):
    """The paged-world verdict needs positive evidence for each expectation (#1632)."""

    # Verdict inputs from the generated paged-world probe, Windows nightly-20261231
    # (2f264d71cad) with this branch's probe. Replay the measured run and break
    # one field at a time. The actual export test remains the producer check.
    STREAMED = {
        "status": "passed", "hlod_reason": "active", "read_failures": 0,
        "probe": "export_paged_world", "expect": "stream", "world_loaded": True,
        "world_paged": True, "world_resident_payload": False, "first_main_view": 34,
        "first_settled": True, "first_reads": 3, "first_lit_samples": 65961,
        "second_frames": 6, "second_reads": 6, "reads_after_move": 3, "second_lit_frames": 5,
        "second_lit_run": [
            {"frame": 2, "main_view": 36, "drawn": 2, "reads": 4, "lit": 46214},
            {"frame": 3, "main_view": 37, "drawn": 2, "reads": 5, "lit": 59721},
            {"frame": 4, "main_view": 38, "drawn": 2, "reads": 6, "lit": 59721},
            {"frame": 5, "main_view": 39, "drawn": 2, "reads": 6, "lit": 65765},
            {"frame": 6, "main_view": 40, "drawn": 2, "reads": 6, "lit": 65765},
        ],
    }

    def test_only_a_continuous_lit_run_after_new_reads_counts(self) -> None:
        rows = self.STREAMED["second_lit_run"]
        for index, key, value in (
            (0, "reads", self.STREAMED["first_reads"]), (2, "frame", rows[1]["frame"]),
            (2, "lit", smoke.PAGED_MIN_LIT_SAMPLES - 1), (0, "main_view", self.STREAMED["first_main_view"]),
            (3, "main_view", rows[2]["main_view"]), (1, "drawn", 0), (3, "reads", rows[2]["reads"] - 1),
            (4, "lit", 0), (4, "reads", self.STREAMED["second_reads"] + 1),
        ):
            with self.subTest(index=index, key=key, value=value):
                run = [dict(row) for row in self.STREAMED["second_lit_run"]]
                run[index][key] = value
                self.assertIsNotNone(smoke.paged_world_verdict("stream", 0, dict(self.STREAMED, second_lit_run=run), ""))

    def test_missing_main_view_despite_continuous_observation_numbers(self) -> None:
        run = [dict(row) for row in self.STREAMED["second_lit_run"]]
        for row in run[2:]:
            row["main_view"] += 1
        self.assertIsNotNone(smoke.paged_world_verdict("stream", 0, dict(self.STREAMED, second_lit_run=run), ""))

    def test_missing_or_contradictory_evidence_fails(self) -> None:
        for key, value in (
            ("second_lit_run", None), ("second_lit_run", self.STREAMED["second_lit_run"][1:]),
            ("probe", "other"), ("expect", "refusal"), ("world_loaded", False),
            ("world_paged", False), ("world_resident_payload", True),
            ("second_frames", self.STREAMED["second_frames"] + 1), ("second_lit_frames", 4), ("first_settled", False),
            ("first_lit_samples", 0), ("first_reads", -1), ("reads_after_move", self.STREAMED["reads_after_move"] + 1),
            ("reads_after_move", "3"), ("read_failures", False),
        ):
            with self.subTest(key=key, value=value):
                metrics = dict(self.STREAMED, **{key: value})
                self.assertIsNotNone(smoke.paged_world_verdict("stream", 0, metrics, ""))

    def test_runner_rejects_a_successful_exit_with_a_dark_last_frame(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            game = Path(tmp) / "game.exe"
            game.touch()
            game.with_suffix(".pck").touch()
            last = self.STREAMED["second_lit_run"][-1]["lit"]
            for lit, copies, expected in ((last, 1, smoke.EXIT_PASS), (0, 1, smoke.EXIT_FAIL), (last, 2, smoke.EXIT_FAIL)):
                metrics = dict(self.STREAMED)
                metrics["second_lit_run"] = [dict(row) for row in self.STREAMED["second_lit_run"]]
                metrics["second_lit_run"][-1]["lit"] = lit
                output = f"{smoke.METRICS_MARKER} {json.dumps(metrics)}\n" * copies
                with patch.object(smoke, "_run", return_value=smoke.CommandResult([], 0, output, "")):
                    self.assertEqual(smoke._run_paged_world_probe(game, game.parent, "none", 10), expected)

    def test_a_streamed_world_passes(self) -> None:
        self.assertIsNone(smoke.paged_world_verdict("stream", 0, dict(self.STREAMED), ""))

    def test_no_metrics_fails(self) -> None:
        self.assertIsNotNone(smoke.paged_world_verdict("stream", 0, None, ""))
        self.assertIsNotNone(smoke.paged_world_verdict("refusal", 0, None, smoke.ENCRYPTED_REFUSAL_REASON))

    def test_a_pass_without_reads_after_the_move_fails(self) -> None:
        metrics = dict(self.STREAMED, reads_after_move=0)
        self.assertIsNotNone(smoke.paged_world_verdict("stream", 0, metrics, ""))
        metrics = dict(self.STREAMED, hlod_reason="hlod_paged_requires_runtime_cut")
        self.assertIsNotNone(smoke.paged_world_verdict("stream", 0, metrics, ""))

    def test_a_pass_without_measured_read_failures_fails(self) -> None:
        # Codex P1 on #1642: an absent failure counter (-1) must not stand in for zero failures.
        for failures in (-1, None, 2):
            metrics = dict(self.STREAMED, read_failures=failures)
            self.assertIsNotNone(smoke.paged_world_verdict("stream", 0, metrics, ""))

    def test_a_refusal_needs_the_reason_in_the_output(self) -> None:
        refused = {"probe": "export_paged_world", "expect": "refusal", "status": "refused", "world_loaded": False}
        self.assertIsNotNone(smoke.paged_world_verdict(
            "refusal", 0, dict(refused, world_loaded=True), smoke.ENCRYPTED_REFUSAL_REASON))
        self.assertIsNone(smoke.paged_world_verdict(
            "refusal", 0, refused, "ERROR: Refusing to load V4 paged package x: v4_encrypted_pack_unsupported (...)"))
        # A load that failed for another reason is not the refusal.
        self.assertIsNotNone(smoke.paged_world_verdict("refusal", 0, refused, "ERROR: v4_cannot_open"))

    def test_an_encrypted_world_that_streams_fails_the_refusal_run(self) -> None:
        # The base behaviour (no refusal): the world loads through a whole-file decrypt and streams.
        self.assertIsNotNone(smoke.paged_world_verdict("refusal", 1, dict(self.STREAMED, status="failed"), ""))
        self.assertIsNotNone(smoke.paged_world_verdict("refusal", 0, dict(self.STREAMED), ""))


class ExportPreflightTests(unittest.TestCase):
    """The editor's export preflight reports an encrypted paged world, and only that one."""

    # The line a real export of an encrypted paged world printed (editor --export-pack, 2026-12-23).
    REPORT = "ERROR: Gaussian Splat World: res://world.gsplatworld would be stored encrypted in the PCK, and the exported game"

    def test_an_encrypted_world_must_be_reported(self) -> None:
        self.assertIsNone(smoke.export_preflight_error("all", self.REPORT))
        self.assertIsNotNone(smoke.export_preflight_error("all", "savepack: end"))

    def test_an_unencrypted_world_must_not_be_reported(self) -> None:
        for mode in ("none", "all-but-world"):
            self.assertIsNone(smoke.export_preflight_error(mode, "savepack: end"))
            self.assertIsNotNone(smoke.export_preflight_error(mode, self.REPORT))

    def test_only_a_reported_world_fails_the_export(self) -> None:
        self.assertEqual(smoke.expected_export_returncode(True, "all"), 1)
        for paged_world, mode in ((True, "none"), (True, "all-but-world"), (False, "none"), (False, "all")):
            self.assertEqual(smoke.expected_export_returncode(paged_world, mode), 0)


class PagedWorldExportDirectoryTests(unittest.TestCase):
    """The game starts from a directory holding only the binary and its PCK (#1632)."""

    def test_exactly_binary_and_pack_passes(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp)
            exported = out / "gs_export_smoke.exe"
            exported.write_bytes(b"x")
            (out / "gs_export_smoke.pck").write_bytes(b"x")
            self.assertIsNone(smoke.exported_directory_error(out, exported))

    def test_a_loose_world_or_a_missing_pack_fails(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp)
            exported = out / "gs_export_smoke.x86_64"
            exported.write_bytes(b"x")
            self.assertIsNotNone(smoke.exported_directory_error(out, exported))
            (out / "gs_export_smoke.pck").write_bytes(b"x")
            (out / "export_paged_world.gsplatworld").write_bytes(b"x")
            self.assertIsNotNone(smoke.exported_directory_error(out, exported))

    def test_paged_flags_are_validated_before_any_work(self) -> None:
        self.assertEqual(smoke.main(["--pck-encryption", "all"]), smoke.EXIT_FAIL)
        self.assertEqual(
            smoke.main(["--paged-world", "--expect-stock-template-failure"]), smoke.EXIT_FAIL
        )


if __name__ == "__main__":
    unittest.main(verbosity=2)
