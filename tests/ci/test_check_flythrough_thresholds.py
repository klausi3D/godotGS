#!/usr/bin/env python3
"""Self-tests of the beyond-VRAM thresholds guard (BV-09, ADR section 8.4).

Every ADR mutation proof is a case here, against the committed thresholds
file: raise a value, delete a key, demote a class, change an arm, edit the
drawn budget down without a waiver, use a bogus base. The wiring mutation
(delete the guard from `run_module_tests.py`) is pinned by
`tests/runtime/flythrough/test_flythrough_verdict.py`, which a different
wire runs. The legal routes are tested too (tighten, promote, raise the drawn
budget, re-prime with a record, waive with G11q and Q-codec hard), so the
guard cannot pass these cases by refusing every edit.

The base comparison runs through real git: a single-commit fixture cannot tell
HEAD from the base (`docs/governance/evidence-integrity.md`, "fixture cannot
represent the property"), so `GitBase` builds a two-commit repository.

Run directly or through ``python tests/ci/run_module_tests.py --guard-only``.
"""

from __future__ import annotations

import copy
import importlib.util
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location("check_flythrough_thresholds", ROOT / "tests" / "ci" / "check_flythrough_thresholds.py")
guard = importlib.util.module_from_spec(SPEC)
assert SPEC.loader is not None
SPEC.loader.exec_module(guard)

sys.path.insert(0, str(ROOT / "tests" / "runtime" / "flythrough"))
import world_cache  # noqa: E402

COMMITTED = json.loads((ROOT / guard.THRESHOLDS_REL).read_text(encoding="utf-8"))


class _Case(unittest.TestCase):
    def setUp(self) -> None:
        self.base = copy.deepcopy(COMMITTED)
        self.head = copy.deepcopy(COMMITTED)

    def fired(self, *needles: str) -> list:
        problems = guard.compare(self.base, self.head)
        self.assertTrue(problems, "the guard stayed green")
        for needle in needles:
            self.assertTrue(any(needle in p for p in problems), f"{needle!r} not in {problems}")
        return problems

    def clean(self) -> None:
        self.assertEqual(guard.compare(self.base, self.head), [])
        self.assertEqual(guard.validate(self.head), [])


class CommittedFile(_Case):
    def test_the_committed_file_is_valid_and_equal_to_itself(self) -> None:
        self.clean()

    def test_every_entry_is_report_only_until_bv14(self) -> None:
        modes = {e["mode"] for s in guard.SECTIONS for e in COMMITTED[s].values()}
        self.assertEqual(modes, {"report_only"})


class AdrMutations(_Case):
    """ADR 8.4: 'Each must turn the guard red.'"""

    def test_raise_a_value(self) -> None:
        self.head["gates"]["G4"]["tiers"]["A"] = 12.5
        self.fired("gates.G4.tiers.A", "loosens")

    def test_lower_a_floor(self) -> None:
        self.head["validity"]["V9-evictions"]["tiers"]["A"] = 999
        self.fired("V9-evictions.tiers.A")

    def test_change_an_equality_value(self) -> None:
        self.head["validity"]["V5"]["tiers"]["A"] = 1
        self.fired("V5.tiers.A")

    def test_delete_a_key(self) -> None:
        del self.head["gates"]["G6"]
        self.fired("gates.G6: removed without a retired_entries record")
        self.setUp()
        del self.head["gates"]["G6"]["tiers"]["AB"]
        self.fired("gates.G6.tiers.AB: removed")
        self.setUp()
        del self.head["gates"]["G6"]["window"]
        self.fired("gates.G6.window: removed")
        self.setUp()
        del self.head["globals"]["settings"]["visible_cap"]
        self.fired("settings.visible_cap: removed")

    def test_demote_a_class_or_a_mode(self) -> None:
        self.head["gates"]["G4"]["class"] = "statistical"
        self.fired("class 'correctness' -> 'statistical'")
        self.setUp()
        self.base["gates"]["G4"]["mode"] = "hard"
        self.head["gates"]["G4"]["mode"] = "report_only"
        self.fired("hard -> 'report_only'")

    def test_change_an_arm(self) -> None:
        self.head["gates"]["G2a"]["arm"] = "hlod"
        self.fired("gates.G2a.arm")

    def test_change_op_window_exclusions_method_or_source(self) -> None:
        for key, value in (("op", ">="), ("window", "x"), ("exclusions", "x"), ("percentile_method", "p50"),
                           ("source_field", "x"), ("checkpoints", ["C1"])):
            self.setUp()
            self.head["gates"]["G6"][key] = value
            self.fired(f"gates.G6.{key}")

    def test_drawn_budget_down_without_a_waiver(self) -> None:
        self.base["globals"]["settings"]["drawn_budget_splats"] = 8_000_000
        self.head["globals"]["settings"]["drawn_budget_splats"] = 6_000_000
        self.fired("drawn_budget_splats", "reduces work")

    def test_drawn_budget_down_with_a_waiver_but_g11q_not_hard(self) -> None:
        self.base["globals"]["settings"]["drawn_budget_splats"] = 8_000_000
        self.head["globals"]["settings"]["drawn_budget_splats"] = 6_000_000
        self.head["waivers"].append({"setting": "settings.drawn_budget_splats", "maintainer": "m", "date": "2026-11-08",
                                     "reason": "r", "evidence_url": "https://example.invalid/run"})
        self.fired("waiver present, gates not hard")

    def test_min_vram_ratio_lowered(self) -> None:
        self.head["globals"]["min_vram_ratio"] = 2.4
        self.fired("min_vram_ratio")

    def test_world_digest_changed_without_reprime(self) -> None:
        self.head["globals"]["worlds"]["A"]["path_sha256"] = "a" * 64
        self.fired("globals.worlds.A")
        self.setUp()
        self.head["globals"]["worlds"]["T0"]["generator_params_sha"] = "b" * 64
        self.fired("globals.worlds.T0")

    def test_frozen_setting_edited(self) -> None:
        key = "rendering/gaussian_splatting/streaming/max_chunks_in_vram"
        self.head["globals"]["settings"]["tuned"][key] = 512
        self.fired("frozen")
        self.setUp()
        self.head["globals"]["settings"]["far_m"] = 600.0
        self.fired("settings.far_m")

    def test_codec_bits_down(self) -> None:
        self.base["globals"]["settings"]["codec"]["sh_bits"] = [8, 6, 4]
        self.head["globals"]["settings"]["codec"]["sh_bits"] = [8, 6, 3]
        self.fired("codec.sh_bits[2]")

    def test_device_binary_and_history(self) -> None:
        self.head["globals"]["devices"]["rtx3080"]["vram_bytes"] = 12 * 1024**3
        self.fired("devices.rtx3080")
        self.setUp()
        self.head["globals"]["binary"]["required_scons_args"].remove("dev_build=no")
        self.fired("binary.required_scons_args")
        self.setUp()
        record = {"world": "A", "run_id": "1", "date": "d", "calibration_record": "c"}
        self.base["reprime_records"].append(record)
        self.fired("reprime_records")
        self.setUp()
        self.base["waivers"].append({"setting": "s"})
        self.fired("waivers")

    def test_non_finite_values(self) -> None:
        with self.assertRaises(guard.GuardError):
            guard.parse('{"x": NaN}', "t")
        with self.assertRaises(guard.GuardError):
            guard.parse('{"x": Infinity}', "t")
        self.head["gates"]["G4"]["tiers"]["A"] = float("inf")
        self.assertTrue(any("non-finite" in p for p in guard.validate(self.head)))

    def test_standalone_validation(self) -> None:
        self.head["gates"]["G4"]["op"] = "<"
        self.assertTrue(guard.validate(self.head))
        self.setUp()
        self.head["provenance"]["source_run"]["run_id"] = ""
        self.assertTrue(any("run_id" in p for p in guard.validate(self.head)))
        self.setUp()
        self.head["validity"]["V1"]["class"] = "correctness"
        self.assertTrue(guard.validate(self.head))


class LegalRoutes(_Case):
    def test_tighten_values(self) -> None:
        self.head["gates"]["G6"]["tiers"]["A"] = 2.5
        self.head["validity"]["V9-evictions"]["tiers"]["A"] = 2000
        self.head["globals"]["min_vram_ratio"] = 3.0
        self.clean()

    def test_promote(self) -> None:
        self.head["gates"]["G4"]["mode"] = "hard"
        self.head["gates"]["G6"]["class"] = "correctness"
        self.clean()

    def test_add_entries_tiers_and_settings(self) -> None:
        self.head["gates"]["G15"] = dict(self.head["gates"]["G6"], tiers={"A": 1.0})
        self.head["gates"]["G4"]["tiers"]["T9"] = 1.0
        self.head["globals"]["settings"]["drawn_budget_splats"] = 8_000_000
        self.clean()

    def test_more_work_needs_no_waiver(self) -> None:
        self.base["globals"]["settings"]["drawn_budget_splats"] = 6_000_000
        self.head["globals"]["settings"]["drawn_budget_splats"] = 8_000_000
        self.base["globals"]["settings"]["tau"] = 2.0
        self.head["globals"]["settings"]["tau"] = 1.5
        self.clean()

    def test_waived_work_reduction_with_hard_g11q_and_q_codec(self) -> None:
        for gid in guard.WAIVER_GATES:
            entry = dict(self.base["gates"]["G6"], mode="hard")
            self.base["gates"][gid] = entry
            self.head["gates"][gid] = dict(entry)
        self.base["globals"]["settings"]["drawn_budget_splats"] = 8_000_000
        self.head["globals"]["settings"]["drawn_budget_splats"] = 6_000_000
        self.head["waivers"].append({"setting": "settings.drawn_budget_splats", "maintainer": "m", "date": "2026-11-08",
                                     "reason": "r", "evidence_url": "https://example.invalid/run"})
        self.clean()

    def test_reprime_with_a_record(self) -> None:
        self.head["globals"]["worlds"]["A"]["file_sha256"] = "c" * 64
        self.head["globals"]["worlds"]["A"]["gen_sha"] = "d" * 64
        self.head["reprime_records"].append({"world": "A", "file_sha256": "c" * 64, "gen_sha": "d" * 64,
                                             "run_id": "123", "date": "2026-11-08", "calibration_record": "G6, G6t: run 123"})
        self.clean()
        self.head["reprime_records"][-1]["file_sha256"] = "e" * 64
        self.fired("globals.worlds.A")


def retirement(entry: str, section: str, arm: str, replaced_by) -> dict:
    return {"entry": entry, "section": section, "arm": arm, "replaced_by": replaced_by, "decision": "N10",
            "date": "2026-12-23", "maintainer": "m", "reason": "r"}


class Retirement(_Case):
    """The checked way out for an entry (decision N10): a record, never a silent removal."""

    def setUp(self) -> None:
        super().setUp()
        for doc in (self.base, self.head):
            doc.pop("retired_entries", None)

    def test_an_entry_leaves_only_with_a_record(self) -> None:
        del self.head["validity"]["M1-settle"]
        self.fired("M1-settle: removed without a retired_entries record")
        self.head["retired_entries"] = [retirement("M1-settle", "validity", "hlod", None)]
        self.fired("M1-settle: removed without a retired_entries record")
        self.head["retired_entries"] = [retirement("M1-settle", "validity", "all", None)]
        self.clean()

    def test_a_record_for_one_entry_covers_no_other(self) -> None:
        self.head["retired_entries"] = [retirement("M1-settle", "validity", "all", None)]
        del self.head["validity"]["M1-settle"], self.head["gates"]["G4"]
        self.fired("gates.G4: removed")

    def test_a_retirement_does_not_loosen_the_entry_itself(self) -> None:
        self.head["retired_entries"] = [retirement("G16", "gates", "hlod", "G4")]
        self.head["gates"]["G16"]["tiers"]["A"] = 5.0
        self.fired("G16.tiers.A", "loosens")

    def test_records_are_never_removed_or_edited(self) -> None:
        self.base["retired_entries"] = [retirement("G16", "gates", "hlod", "G4")]
        self.fired("retired_entries: the base record of G16")
        self.head["retired_entries"] = [dict(self.base["retired_entries"][0], replaced_by=None)]
        self.fired("retired_entries: the base record of G16")

    def test_an_incomplete_or_wrong_record_is_refused(self) -> None:
        good = retirement("G16", "gates", "hlod", "G4")
        for key in (*guard.RETIRED_KEYS, "replaced_by"):
            self.head["retired_entries"] = [{k: v for k, v in good.items() if k != key}]
            self.assertTrue(guard.validate(self.head), f"accepted without {key}")
        for bad in (dict(good, replaced_by="G99"), dict(good, arm="flat"), dict(good, section="other"), dict(good, maintainer=" "),
                    retirement("G16", "gates", "all", None),            # still listed
                    retirement("M1-settle", "validity", "hlod", None),  # never judged on the HLOD arm
                    retirement("G99", "gates", "hlod", None)):
            self.head["retired_entries"] = [bad]
            self.assertTrue(guard.validate(self.head), bad)
        self.head["retired_entries"] = [good, dict(good)]
        self.assertTrue(guard.validate(self.head), "recorded twice")
        self.head["retired_entries"] = {"G16": good}
        self.assertTrue(guard.validate(self.head), "not a list")

    def test_every_new_retirement_is_printed(self) -> None:
        self.head["retired_entries"] = [retirement("G16", "gates", "hlod", None), retirement("V7", "validity", "hlod", "V8")]
        first, second = guard.new_retirements(self.base, self.head)
        self.assertIn("G16 retired for arm hlod by N10 (m), WITHOUT A REPLACEMENT", first)
        self.assertIn("replaced by V8", second)
        self.assertEqual(guard.new_retirements(self.head, self.head), [])


def _git(repo: Path, *args: str) -> str:
    return subprocess.run(["git", *args], cwd=repo, check=True, capture_output=True, text=True).stdout.strip()


class GitBase(unittest.TestCase):
    """The base comes from git history, never from HEAD; a bad base cannot run."""

    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.repo = Path(self._tmp.name)
        _git(self.repo, "init", "-q")
        _git(self.repo, "config", "user.email", "t@example.invalid")
        _git(self.repo, "config", "user.name", "t")
        _git(self.repo, "config", "commit.gpgsign", "false")
        (self.repo / "README").write_text("x\n", encoding="utf-8")
        _git(self.repo, "add", "README")
        _git(self.repo, "commit", "-q", "-m", "before the thresholds file")
        self.pre = _git(self.repo, "rev-parse", "HEAD")
        self.path = self.repo / guard.THRESHOLDS_REL
        self.path.parent.mkdir(parents=True)
        self.write(COMMITTED)
        for relative in (*world_cache.GENERATOR_SOURCES, guard.LAYOUT_HEADER_REL):
            (self.repo / relative).parent.mkdir(parents=True, exist_ok=True)
            (self.repo / relative).write_bytes((ROOT / relative).read_bytes())
        _git(self.repo, "add", ".")
        _git(self.repo, "commit", "-q", "-m", "thresholds")
        self.base = _git(self.repo, "rev-parse", "HEAD")

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def write(self, doc: dict) -> None:
        self.path.write_text(json.dumps(doc, indent=2) + "\n", encoding="utf-8")

    def run_guard(self, base_ref: str) -> tuple:
        try:
            return guard.run(self.repo, base_ref)
        except guard.GuardError as exc:
            return guard.EXIT_CANNOT_RUN, [str(exc)]

    def test_a_loosened_head_against_a_real_base(self) -> None:
        doc = copy.deepcopy(COMMITTED)
        doc["gates"]["G4"]["tiers"]["A"] = 13.0
        self.write(doc)
        _git(self.repo, "commit", "-q", "-am", "loosen")
        code, lines = self.run_guard(self.base)
        self.assertEqual(code, guard.EXIT_FIRED, lines)
        # Against itself the same change would be invisible: that is why HEAD is never the base.
        code, lines = self.run_guard("HEAD")
        self.assertEqual(code, guard.EXIT_CLEAN, lines)
        self.assertTrue(any("informational" in line for line in lines), lines)

    def test_a_retirement_shows_in_the_output(self) -> None:
        doc = copy.deepcopy(COMMITTED)
        doc["retired_entries"] = doc.get("retired_entries", []) + [retirement("M1-settle", "validity", "all", None)]
        del doc["validity"]["M1-settle"]
        self.write(doc)
        code, lines = self.run_guard(self.base)
        self.assertEqual(code, guard.EXIT_CLEAN, lines)
        self.assertTrue(any("OWNER DECISION" in line and "WITHOUT A REPLACEMENT" in line for line in lines), lines)

    def test_a_generator_change_needs_new_digests(self) -> None:
        source = self.repo / world_cache.GENERATOR_SOURCES[0]
        source.write_bytes(source.read_bytes() + b"// changed\n")
        code, lines = self.run_guard(self.base)
        self.assertEqual(code, guard.EXIT_FIRED, lines)
        for name in ("A", "T0"):
            self.assertTrue(any(f"globals.worlds.{name}.generator_sources_sha256" in line for line in lines), lines)
        # The new fingerprint alone does not pass: each world needs a record that names its run.
        doc = copy.deepcopy(COMMITTED)
        now = world_cache.source_fingerprint(self.repo)
        for world in doc["globals"]["worlds"].values():
            world["generator_sources_sha256"] = now
        self.write(doc)
        code, lines = self.run_guard(self.base)
        self.assertEqual(code, guard.EXIT_FIRED, lines)
        self.assertTrue(any("without a new reprime_records entry for T0" in line for line in lines), lines)
        for name in ("A", "T0"):
            doc["reprime_records"].append({"world": name, "run_id": "1", "date": "2026-12-15", "calibration_record": "none",
                                           "generator_sources_sha256": now})
        self.write(doc)
        self.assertEqual(self.run_guard(self.base)[0], guard.EXIT_CLEAN)

    def test_a_layout_bump_needs_new_digests(self) -> None:
        header = self.repo / guard.LAYOUT_HEADER_REL
        text = header.read_text(encoding="utf-8")
        header.write_text(guard.LAYOUT_VERSION.sub("static constexpr uint32_t GAUSSIAN_STRUCT_LAYOUT_VERSION = 99u;", text),
                          encoding="utf-8")
        code, lines = self.run_guard(self.base)
        self.assertEqual(code, guard.EXIT_FIRED, lines)
        self.assertTrue(any("gaussian_layout_version" in line and "99" in line for line in lines), lines)
        header.write_text("// the constant is gone\n", encoding="utf-8")
        self.assertEqual(self.run_guard(self.base)[0], guard.EXIT_CANNOT_RUN)

    def test_a_missing_generator_source_cannot_pass(self) -> None:
        (self.repo / world_cache.GENERATOR_SOURCES[-1]).unlink()
        self.assertEqual(self.run_guard(self.base)[0], guard.EXIT_CANNOT_RUN)

    def test_a_bogus_base_cannot_run(self) -> None:
        self.assertEqual(guard.main(["--repo", str(self.repo), "--base-ref", "0" * 40]), guard.EXIT_CANNOT_RUN)
        self.assertEqual(guard.main(["--repo", str(self.repo), "--base-ref", "no-such-branch"]), guard.EXIT_CANNOT_RUN)

    def test_the_introducing_change_is_validated_on_its_own(self) -> None:
        code, lines = self.run_guard(self.pre)
        self.assertEqual(code, guard.EXIT_CLEAN, lines)
        self.assertTrue(any("introduced here" in line for line in lines), lines)
        doc = copy.deepcopy(COMMITTED)
        doc["gates"]["G4"]["op"] = "<"
        self.write(doc)
        self.assertEqual(self.run_guard(self.pre)[0], guard.EXIT_FIRED)

    def test_a_deleted_file_cannot_pass(self) -> None:
        self.path.unlink()
        self.assertEqual(guard.main(["--repo", str(self.repo), "--base-ref", self.base]), guard.EXIT_CANNOT_RUN)

    def test_unparsable_head(self) -> None:
        self.path.write_text('{"schema": NaN}', encoding="utf-8")
        self.assertEqual(guard.main(["--repo", str(self.repo), "--base-ref", self.base]), guard.EXIT_CANNOT_RUN)


if __name__ == "__main__":
    unittest.main()
