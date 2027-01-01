"""GS-ROOM-1: every check can pass, fail and see nothing; known failures can neither hide nor linger; no scan is NOT RUN.

No GPU and no Godot. The pictures here are drawn by the test. What the checks see on real pictures is recorded in
tests/runtime/README.md, section GS-ROOM-1.
"""
import importlib.util
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
import zlib
from contextlib import redirect_stderr, redirect_stdout
from io import StringIO
from pathlib import Path
from unittest import mock

import numpy as np
import yaml

ROOT = Path(__file__).resolve().parents[2]


def load(path: Path):
    spec = importlib.util.spec_from_file_location(path.stem, path)
    module = importlib.util.module_from_spec(spec)
    sys.modules[path.stem] = module
    spec.loader.exec_module(module)
    return module


room = load(ROOT / "tests" / "runtime" / "gs_room_1.py")
base = load(ROOT / "tests" / "ci" / "check_environment_skip_marker.py")
actions = load(ROOT / "tests" / "ci" / "test_production_readiness_enforcement.py")
BASH = load(ROOT / "tests" / "agentic" / "test_condense_output.py")._bash()  # Not WSL on Windows.
WORKFLOW = ROOT / ".github" / "workflows" / "gs_room_1.yml"
_, LIMITS = room.read_known()
#: The list and the limits as they were reviewed with the lane. They count where the base does not have the file: when the
#: lane is new, and when somebody moves the file.
FIRST = {
    "known_failures": [{"check": check, "issue": issue} for check, issue in (
        ("glass_in_front", "#1859"), ("particles_in_front", "#1859"), ("lamp_off", "#1860"), ("lamp_like_mesh", "#1861"),
        ("wall_close", "#1554"))],
    "limits": {
        "exhibit": 0.9, "glass_in_front": 0.02, "particles_in_front": 0.02, "glass_behind": 0.02, "lamp_off": 0.04,
        "lamp_like_mesh": 0.05, "wall_close": 0.02, "character_front": 0.03, "character_inside": 0.03, "character_behind": 0.03,
        "character_shadow": 0.5, "stands_still": 0.002, "level_picture": 0.002, "level_memory": 1.0},
}
SIZE = (160, 240)
SPOT = (slice(40, 120), slice(60, 180))


def flat(value, spot=None):
    image = np.full((*SIZE, 3), 100, np.uint8)
    if spot is not None:
        image[spot] = value
    elif value is not None:
        image[:] = value
    return image


def good_run(folder: Path) -> dict:
    """A run in which everything looks as it should."""
    plain, glass, him, dark = flat(None), flat(160, SPOT), flat(220, SPOT), flat(20, SPOT)
    half = flat(220, (slice(40, 120), slice(60, 120)))
    over = flat(140)
    over[SPOT] = 220
    pictures = {"room": flat(130), "lamps_off": plain, "glass_in_front": glass, "particles_in_front": glass, "glass_behind_curtain": plain,
                "character_front": him, "character_inside": half, "character_behind": plain, "character_shadow": dark}
    references = {"room_again": flat(130), "room_after_changes": flat(130), "lamps_gone": plain, "lamps_almost_off": flat(101),
                  "glass_in_front": glass, "glass_in_front_without": plain, "exhibit_without": flat(60), "particles_in_front": glass, "particles_in_front_without": plain,
                  "glass_behind_nothing": glass, "glass_behind_nothing_without": plain, "glass_behind_curtain_without": plain,
                  "wall_unlit": plain, "wall_mesh_unlit": plain, "wall_lit": flat(150), "wall_mesh_lit": flat(152),
                  "door_alone": him, "rug_alone": him, "rug_orthographic_alone": him, "rug_none": plain, "rug_orthographic_none": plain,
                  "rug_under_alone": him, "rug_orthographic_under_alone": him, "rug_under_with_splats": flat(140), "rug_orthographic_under_with_splats": flat(140),
                  "rug_under_none": flat(140), "rug_orthographic_under_none": flat(140),
                  "door_with_splats": over, "rug_with_splats": over, "rug_orthographic_with_splats": over,
                  "wall_close_black": plain, "wall_close_white": flat(101), "wall_far_black": plain, "wall_far_white": plain,
                  "character_without": plain, "character_mesh_without": plain, "character_mesh_front": him, "character_mesh_inside": half,
                  "character_mesh_behind": plain, "shadow_mesh": dark, "shadow_mesh_without": plain, "shadow_without": plain}
    for kind, images in (("pictures", pictures), ("references", references)):
        (folder / kind).mkdir(parents=True)
        for name, image in images.items():
            room.write_png(folder / kind / f"{name}.png", image)
    box = [60, 40, 180, 120]
    record = {"schema": room.SCHEMA, "commit": "c" * 40, "binary_sha256": folder.name.ljust(64, "0"), "complete": True, "problem": "", "render_thread": True, "adapter": "test", "regions": {"door": box, "glass_in_front": box, "glass_behind_curtain": box},
              "walk": {"size": [960, 540], "frame_msec": [10.0, 12.0, 40.0]},
              "level_changes": {"memory_mib": [90.0, 100.0, 100.0, 100.5, 100.0, 100.0], "longest_frame_msec": [80.0] * 10}}
    (folder / "record.json").write_text(json.dumps(record), encoding="utf-8")
    return record


#: check -> the picture that shows its defect, and what makes the check blind. Every check needs both.
DEFECTS = {
    "exhibit": (("references/exhibit_without", flat(None)), None),
    "glass_in_front": (("pictures/glass_in_front", flat(None)), ("references/glass_in_front", flat(None))),
    "particles_in_front": (("pictures/particles_in_front", flat(None)), ("references/particles_in_front", flat(None))),
    "glass_behind": (("pictures/glass_behind_curtain", flat(160, SPOT)), ("references/glass_behind_nothing", flat(None))),
    "lamp_off": (("pictures/lamps_off", flat(0, (slice(48, 64), slice(48, 64)))), ("references/lamps_gone", flat(130))),
    "lamp_like_mesh": (("references/wall_lit", flat(230)), ("references/wall_mesh_lit", flat(None))),
    "wall_close": (("references/wall_close_white", flat(130)), ("references/wall_far_white", flat(130))),
    "mesh_in_front": (("references/rug_with_splats", flat(140)), ("references/rug_with_splats", flat(220, SPOT))),
    "character_front": (("pictures/character_front", flat(None)), ("references/character_mesh_front", flat(None))),
    "character_inside": (("pictures/character_inside", flat(220, SPOT)), ("references/character_mesh_front", flat(None))),
    "character_behind": (("pictures/character_behind", flat(220, SPOT)), ("references/character_mesh_front", flat(None))),
    "character_shadow": (("pictures/character_shadow", flat(None)), ("references/shadow_mesh", flat(None))),
    "stands_still": (("references/room_again", flat(131)), None),
    "level_picture": (("references/room_after_changes", flat(131)), None),
    "level_memory": ([90.0, 100.0, 109.0, 118.0, 127.0, 136.0], [90.0, 100.0]),
}


class Checks(unittest.TestCase):
    def setUp(self):
        self.folder = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.folder)
        self.record = good_run(self.folder)

    def states(self):
        return {row["check"]: row["state"] for row in room.judge(self.folder, self.record, LIMITS)}

    def show(self, change):
        if isinstance(change[0], str):
            room.write_png(self.folder / f"{change[0]}.png", change[1])
        else:
            self.record["level_changes"]["memory_mib"] = change

    def test_a_good_run_passes(self):
        self.assertEqual(set(self.states().values()), {room.PASS})

    def test_every_check_sees_its_defect(self):
        self.assertEqual(DEFECTS.keys(), room.CHECKS.keys())
        for check, (defect, _) in DEFECTS.items():
            with self.subTest(check):
                self.setUp()
                self.show(defect)
                self.assertEqual({c for c, s in self.states().items() if s != room.PASS}, {check})
                self.assertEqual(self.states()[check], room.FAIL)

    def test_a_check_that_can_see_nothing_does_not_pass(self):
        for check, (_, blind) in DEFECTS.items():
            if blind is not None:
                with self.subTest(check):
                    self.setUp()
                    self.show(blind)
                    self.assertEqual(self.states()[check], room.NOT_RUN)

    def test_a_mesh_just_behind_splats(self):
        for name, image, state in (("rug_under_with_splats", flat(220, SPOT), room.FAIL), ("rug_orthographic_under_with_splats", flat(220, SPOT), room.FAIL),
                                   ("rug_under_alone", flat(None), room.NOT_RUN)):
            with self.subTest(name):
                self.setUp()
                self.show((f"references/{name}", image))
                self.assertEqual({c: s for c, s in self.states().items() if s != room.PASS}, {"mesh_in_front": state})

    def test_a_missing_picture_or_number_does_not_pass(self):
        shutil.rmtree(self.folder / "references")
        del self.record["level_changes"]
        self.assertEqual(set(self.states().values()), {room.NOT_RUN})


class Verdict(unittest.TestCase):
    """The whole `check` command on drawn pictures; only Godot is replaced."""

    def run_check(self, defects=(), known=(), complete=True, problem="", blind=(), render_thread=True):
        folder = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, folder)
        entries = [{"check": check, "issue": issue} for check, issue in known]
        (folder / "known.json").write_text(json.dumps({"known_failures": entries, "limits": LIMITS}), encoding="utf-8")

        def show(args, check):
            record = good_run(args.out)
            record.update(complete=complete, render_thread=render_thread)
            for name, image in [DEFECTS[d][0] for d in defects] + [DEFECTS[b][1] for b in blind]:
                room.write_png(args.out / f"{name}.png", image)
            return record, room.GENERATED, problem

        arguments = ["check", "--binary", sys.executable, "--out", str(folder / "out")]
        with mock.patch.object(room, "show", show), mock.patch.object(room.read_known, "__defaults__", (folder / "known.json",)), redirect_stdout(StringIO()):
            code = room.main(arguments)
        verdict = json.loads((folder / "out" / "verdict.json").read_text(encoding="utf-8"))
        return code, verdict, (folder / "out" / "verdict.md").read_text(encoding="utf-8")

    def test_no_failure(self):
        code, verdict, _ = self.run_check()
        self.assertEqual((code, verdict["verdict"]), (0, room.NO_NEW_FAILURE))

    def test_a_known_failure_is_named_and_not_called_passed(self):
        code, verdict, text = self.run_check(defects=["glass_in_front"], known=[("glass_in_front", "#1859")])
        self.assertEqual((code, verdict["verdict"]), (0, room.NO_NEW_FAILURE))
        self.assertEqual([r["state"] for r in verdict["checks"] if r["check"] == "glass_in_front"], [room.KNOWN])
        self.assertIn("**KNOWN FAILURE** (#1859)", text)
        self.assertIn("1 known failures are still there; they did not pass", text)

    def test_another_failure_is_red_beside_a_known_one(self):
        code, verdict, text = self.run_check(defects=["glass_in_front", "stands_still"], known=[("glass_in_front", "#1859")])
        self.assertEqual((code, verdict["verdict"]), (1, room.FAIL))
        self.assertIn("**FAIL**", text)

    def test_a_known_failure_that_is_gone_is_red_and_says_what_to_do(self):
        code, verdict, text = self.run_check(known=[("glass_in_front", "#1859")])
        self.assertEqual((code, verdict["verdict"]), (1, room.FAIL))
        self.assertIn("LISTED BUT PASSES", text)
        self.assertIn("remove its entry (#1859)", text)

    def test_a_run_that_proves_too_little_is_not_run(self):
        for arguments in ({"complete": False}, {"problem": "Godot ended with exit code 1."}, {"blind": ["glass_behind"]}, {"render_thread": False}):
            with self.subTest(arguments):
                code, verdict, _ = self.run_check(**arguments)
                self.assertEqual((code, verdict["verdict"]), (3, room.NOT_RUN))

    def test_the_exit_code_of_godot_and_a_missing_record_count(self):
        good = "import json, sys; p = json.load(open(sys.argv[1])); json.dump({'adapter': 'x', 'problem': ''}, open(p['out'] + '/record.json', 'w')); "
        for script, expected in ((good, ""), (good + "sys.exit(3)", "exit code 3"), ("pass", "Godot wrote no record")):
            with self.subTest(script), tempfile.TemporaryDirectory() as folder, \
                    mock.patch.object(room, "make_worlds", lambda *_: (["a", "b", "c"], room.GENERATED)), \
                    mock.patch.object(room, "godot", lambda binary, work, *a: [sys.executable, "-c", script, a[-1]]):
                args = mock.Mock(out=Path(folder), binary=sys.executable, scan="", frames=1, walk_size=[1, 1], timeout=60)
                room.clear(args.out)
                record, _, problem = room.show(args, check=True)
                self.assertIn(expected, problem) if expected else self.assertEqual(problem, "")
                self.assertEqual("binary_sha256" in record, script != "pass")

    def test_a_picture_that_never_stands_still_ends_the_run(self):
        # The rule is GDScript and needs Godot to run. This only sees that nobody took it out.
        harness = (ROOT / "tests" / "runtime" / "gs_room_1_harness.gd").read_text(encoding="utf-8")
        self.assertRegex(harness, r"if now - started > DEADLINE_MSEC:\n\t+_stop\(")
        self.assertRegex(harness, r'_record\["complete"\] = _record\["problem"\]\.is_empty\(\)\n')

    def test_a_scan_that_is_no_scan_or_hardly_in_the_room_is_not_run(self):
        shell = len(room.content.room())
        for generated, kept in ((True, shell + 5000), (False, shell + 1000), (False, shell + 1001)):
            with self.subTest(generated=generated, kept=kept), tempfile.TemporaryDirectory() as folder:
                scan = Path(folder) / "scan.ply"
                room.content.write_ply(scan, room.content.plant())
                if not generated:
                    scan.write_bytes(scan.read_bytes().replace(room.content.NO_SCAN.encode(), b"comment test"))

                def compose(command, **_):
                    out = Path(json.loads(Path(command[-1]).read_text(encoding="utf-8"))["out_dir"])
                    out.mkdir()
                    (out / "summary.json").write_text(json.dumps({"compose": {"kept_splats": kept}}), encoding="utf-8")
                    return mock.Mock(returncode=0)

                with mock.patch.object(room.subprocess, "run", compose):
                    if not generated and kept == shell + 1001:
                        self.assertIn("1001 of 20000 splats", room.make_worlds("godot", Path(folder), str(scan))[1])
                    else:
                        with self.assertRaises(room.NotRun):
                            room.make_worlds("godot", Path(folder), str(scan))

    def test_without_a_scan_the_nightly_run_is_not_run(self):
        for scan in ("", "/nowhere/scan.ply"):
            with self.subTest(scan=scan), tempfile.TemporaryDirectory() as folder, \
                    mock.patch.dict(os.environ, {"GS_ROOM_SCAN": scan}), redirect_stdout(StringIO()):
                code = room.main(["check", "--binary", sys.executable, "--out", folder, "--require-scan"])
                self.assertEqual(code, 3)
                self.assertIn("## GS-ROOM-1: NOT RUN", (Path(folder) / "verdict.md").read_text(encoding="utf-8"))


class PrivateScan(unittest.TestCase):
    """What the nightly run prints and uploads is public. The scan's name, its path and the output of the bake are not."""

    NAME = "secret-place"

    def published(self, allowed, scan="scan", bake=0, kept=0):
        """Everything of one `check` that the workflow prints or uploads. The whole tool runs; only its child processes do not."""
        with tempfile.TemporaryDirectory(prefix=self.NAME) as private, tempfile.TemporaryDirectory() as folder, \
                redirect_stdout(StringIO()) as printed, redirect_stderr(printed):
            path, out = Path(private) / f"{self.NAME}.ply", Path(folder) / "out"
            if scan == "broken":
                path.write_text("hello", encoding="utf-8")
            elif scan != "missing":
                room.content.write_ply(path, room.content.plant())
                if scan == "scan":
                    path.write_bytes(path.read_bytes().replace(room.content.NO_SCAN.encode(), b"comment test"))

            def child(command, **options):
                if "--job" not in command:  # Godot
                    record = {"schema": room.SCHEMA, "adapter": "test", "problem": "", "complete": True, "render_thread": True}
                    (out / "record.json").write_text(json.dumps(record), encoding="utf-8")
                    return mock.Mock(returncode=0)
                job = json.loads(Path(command[-1]).read_text(encoding="utf-8"))
                self.assertIn(self.NAME, job["sources"][1]["ply"])
                Path(job["out_dir"]).mkdir()
                summary = {"compose": {"kept_splats": len(room.content.room()) + kept}}
                (Path(job["out_dir"]) / "summary.json").write_text(json.dumps(summary), encoding="utf-8")
                return mock.Mock(returncode=bake, stdout=f"cannot read {path}")

            environment = {"GS_ROOM_SCAN": str(path), "GS_ROOM_UPLOAD_SCAN_PICTURES": allowed}
            with mock.patch.dict(os.environ, environment), mock.patch.object(room.subprocess, "run", child):
                room.main(["check", "--binary", sys.executable, "--out", str(out), "--require-scan"])
            files = [out / name for name in ("verdict.json", "verdict.md", "record.json", "godot.log") if (out / name).is_file()]
            self.assertIn("real scan" if scan == "scan" and not bake and kept > 1000 else "NOT RUN", printed.getvalue())
            return printed.getvalue() + "".join(f.read_text(encoding="utf-8") for f in files)

    def test_the_scan_is_named_only_with_the_owners_switch(self):
        for case in ({"scan": "missing"}, {"scan": "broken"}, {"scan": "generated"}, {"bake": 1}, {"kept": 1}, {"kept": 5000}):
            with self.subTest(case):
                self.assertNotIn(self.NAME, self.published("", **case))
                self.assertIn(self.NAME, self.published("true", **case))
        self.assertNotIn(self.NAME, self.published("false"))


class KnownFailures(unittest.TestCase):
    def problems(self, now, before):
        """New entries and higher limits without the owner's word, against the file as it was before this change."""
        if before == base.ABSENT_AT_BASE:
            before = FIRST
        old = {(e["check"], e["issue"]) for e in before["known_failures"]}
        entries = [e["check"] for e in now["known_failures"] if (e["check"], e["issue"]) not in old and not e.get("owner_ok")]
        # A check without a limit at the base is new. An OK that was already there was for an earlier rise.
        ok, old_ok = now.get("limits_owner_ok", {}), before.get("limits_owner_ok", {})
        return entries + [f"limit of {check}" for check, limit in now["limits"].items()
                          if limit > before["limits"].get(check, limit) and ok.get(check, "") in ("", old_ok.get(check))]

    def test_the_list_is_well_formed(self):
        room.read_known()
        for entry in ({"check": "nothing", "issue": "#1"}, {"check": "lamp_off", "issue": "later"}):
            with tempfile.TemporaryDirectory() as folder, self.assertRaises(ValueError):
                path = Path(folder) / "known.json"
                path.write_text(json.dumps({"known_failures": [entry], "limits": LIMITS}), encoding="utf-8")
                room.read_known(path)

    def test_the_list_only_shrinks_and_no_limit_rises_without_the_owner(self):
        before, failures = base.baseline_document_at_base(room.KNOWN_FAILURES)
        self.assertEqual(failures, [])
        now = json.loads(room.KNOWN_FAILURES.read_text(encoding="utf-8"))
        self.assertEqual(self.problems(now, before), [])

    def test_the_rule_itself(self):
        def file(*entries, limit=0.04, ok=None):
            return {"known_failures": list(entries), "limits": {**FIRST["limits"], "lamp_off": limit}, "limits_owner_ok": {"lamp_off": ok} if ok else {}}

        one, two = {"check": "lamp_off", "issue": "#1860"}, {"check": "glass_behind", "issue": "#1859"}
        self.assertEqual(self.problems(file(one), file(one, two)), [])
        self.assertEqual(self.problems(file(one, two), file(one)), ["glass_behind"])
        self.assertEqual(self.problems(file(one, {**two, "owner_ok": "2027-01-05, PR"}), file(one)), [])
        self.assertEqual(self.problems(file(limit=0.03), file()), [])
        self.assertEqual(self.problems(file(limit=0.05), file()), ["limit of lamp_off"])
        self.assertEqual(self.problems(file(limit=0.05, ok="2027-01-05, PR"), file()), [])
        self.assertEqual(self.problems(file(limit=0.06, ok="2027-01-05, PR"), file(limit=0.05, ok="2027-01-05, PR")), ["limit of lamp_off"])
        self.assertEqual(self.problems(file(one, two, limit=0.05), base.ABSENT_AT_BASE), ["glass_behind", "limit of lamp_off"])
        # Fixed before the lane came to master (#1880), so it is not on the first list and cannot come back without a word.
        self.assertEqual(self.problems(file(one, {"check": "level_memory", "issue": "#1858"}), base.ABSENT_AT_BASE), ["level_memory"])


class Tool(unittest.TestCase):
    def test_png_with_every_filter(self):
        rng = np.random.default_rng(1)
        for channels, color in ((3, 2), (4, 6)):
            image = rng.integers(0, 256, (10, 7, channels), np.uint8)
            rows, above = b"", np.zeros(7 * channels, int)
            for y in range(10):  # PNG specification, section 9
                line = image[y].reshape(-1).astype(int)
                left = np.concatenate([np.zeros(channels, int), line[:-channels]])
                corner = np.concatenate([np.zeros(channels, int), above[:-channels]])
                p, q, r = abs(above - corner), abs(left - corner), abs(left + above - 2 * corner)
                paeth = np.where((p <= q) & (p <= r), left, np.where(q <= r, above, corner))
                guess = [0, left, above, (left + above) // 2, paeth][y % 5]
                rows += bytes([y % 5]) + ((line - guess) % 256).astype(np.uint8).tobytes()
                above = line
            with tempfile.TemporaryDirectory() as folder:
                path = Path(folder) / "a.png"
                room.write_png(path, image[:, :, :3])
                np.testing.assert_array_equal(room.read_png(path), image[:, :, :3])
                data = path.read_bytes()
                head = data[:25] + bytes([color]) + data[26:33]
                packed = zlib.compress(rows)
                path.write_bytes(head + len(packed).to_bytes(4, "big") + b"IDAT" + packed + b"\0\0\0\0")
                np.testing.assert_array_equal(room.read_png(path), image[:, :, :3])

    def test_compare_shows_a_change_and_a_missing_picture(self):
        with tempfile.TemporaryDirectory() as folder, redirect_stdout(StringIO()) as text:
            here = Path(folder)
            for name in ("before", "after"):
                good_run(here / name)
            room.write_png(here / "after" / "pictures" / "room.png", flat(150))
            (here / "after" / "pictures" / "lamps_off.png").unlink()
            self.assertEqual(room.main(["compare", "--before", str(here / "before"), "--after", str(here / "after"), "--out", str(here / "out")]), 0)
            self.assertEqual(room.read_png(here / "out" / "room.png").shape, (SIZE[0], 3 * SIZE[1] + 16, 3))
            self.assertIn("| room | 100.00 % |", text.getvalue())
            self.assertIn("| glass_in_front | 0.00 % |", text.getvalue())
            self.assertIn("| lamps_off | **only before** |", text.getvalue())
            self.assertIn("built from the same commit", text.getvalue())
            self.assertIn("binary before0000", text.getvalue())
            room.main(["compare", "--before", str(here / "before"), "--after", str(here / "before"), "--out", str(here / "out")])
            self.assertIn("made with the same binary", text.getvalue())
            (here / "after" / "record.json").unlink()
            room.main(["compare", "--before", str(here / "before"), "--after", str(here / "after"), "--out", str(here / "out")])
            self.assertIn("build is not recorded on both sides", text.getvalue())
            (here / "empty").mkdir()
            self.assertEqual(room.main(["compare", "--before", str(here / "before"), "--after", str(here / "empty"), "--out", str(here / "out")]), 3)

    def test_only_results_of_the_tool_are_cleared(self):
        with tempfile.TemporaryDirectory() as folder, mock.patch.dict(os.environ, {"GS_ROOM_SCAN": "/nowhere.ply"}), \
                redirect_stdout(StringIO()), redirect_stderr(StringIO()) as errors:
            out = Path(folder) / "game"
            mine = [out / "pictures" / "holiday.png", out / "references" / "notes.txt", out / "record.json"]
            for path in mine:
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text("[]", encoding="utf-8")
            for command in ("capture", "check"):
                self.assertEqual(room.main([command, "--binary", sys.executable, "--out", str(out)]), 2)
            self.assertIn("did not write", errors.getvalue())
            self.assertEqual({p for p in out.rglob("*") if p.is_file()}, set(mine))
            results = Path(folder) / "results"
            good_run(results)
            self.assertEqual(room.main(["check", "--binary", sys.executable, "--out", str(results)]), 3)
            self.assertEqual(list(results.rglob("*.png")), [])
            self.assertFalse(json.loads((results / "record.json").read_text(encoding="utf-8"))["complete"])

    def test_play_says_in_words_that_a_file_is_no_scan(self):
        with tempfile.TemporaryDirectory() as folder, redirect_stdout(StringIO()), redirect_stderr(StringIO()) as errors:
            bad = Path(folder) / "bad.ply"
            bad.write_text("hello\n", encoding="utf-8")
            self.assertEqual(room.main(["play", "--binary", sys.executable, "--scan", str(bad)]), 3)
            self.assertIn("is not a PLY file", errors.getvalue())

    def test_the_generated_room_is_the_same_every_time(self):
        with tempfile.TemporaryDirectory() as folder:
            for name in "ab":
                room.content.write_ply(Path(folder) / name, room.content.room() + room.content.plant(), rest=9)
            self.assertEqual((Path(folder) / "a").read_bytes(), (Path(folder) / "b").read_bytes())
            names, count, _ = room.content.read_header(Path(folder) / "a")
            self.assertEqual(sum(n.startswith("f_rest_") for n in names), 9)
            self.assertGreater(count, 30000)


class Workflow(unittest.TestCase):
    def setUp(self):
        self.text = WORKFLOW.read_text(encoding="utf-8")
        self.workflow = yaml.safe_load(self.text)

    def test_nightly_with_a_scan_that_must_exist(self):
        self.assertEqual(set(self.workflow[True]), {"schedule", "workflow_dispatch"})
        runs = "\n".join(step.get("run", "") for step in self.workflow["jobs"]["gs-room-1-gpu"]["steps"])
        self.assertRegex(runs, r"(?m)gs_room_1\.py check [^\n]*--require-scan$")  # No "|| true".
        self.assertNotIn("continue-on-error", self.text)

    def test_it_does_not_start_on_the_morning_after_the_weekly_flight(self):
        flight = yaml.safe_load((WORKFLOW.parent / "beyond_vram_flythrough.yml").read_text(encoding="utf-8"))
        self.assertIn("0 22 * * 6", [entry["cron"] for entry in flight[True]["schedule"]])  # Saturday, 22:00
        self.assertEqual([entry["cron"].split()[2:] for entry in self.workflow[True]["schedule"]], [["*", "*", "1-6"]])

    def test_the_check_step_knows_the_owners_switch(self):
        step, = [s for s in self.workflow["jobs"]["gs-room-1-gpu"]["steps"] if s.get("id") == "check"]
        self.assertEqual(step["env"], {"GS_ROOM_UPLOAD_SCAN_PICTURES": "${{ vars.GS_ROOM_UPLOAD_SCAN_PICTURES }}"})

    def test_the_status_cannot_be_skipped_and_fails_closed(self):
        job = self.workflow["jobs"]["gs-room-1"]
        self.assertEqual(job["if"], "${{ always() }}")
        self.assertEqual(set(job["needs"]), set(self.workflow["jobs"]) - {"gs-room-1"})
        status = job["steps"][-1]
        self.assertEqual(status["env"]["GPU_RESULT"], "${{ needs.gs-room-1-gpu.result }}")
        for result, code in (("success", 0), ("failure", 1), ("cancelled", 1), ("skipped", 1), ("", 1)):
            with self.subTest(result):
                self.assertEqual(self.bash(status["run"], GPU_RESULT=result, BUILD_RESULT="success"), code)

    def bash(self, script, cwd=ROOT, **environment):
        if BASH is None:
            self.skipTest("bash not available: the step was NOT checked")
        done = subprocess.run([BASH, "-e", "-c", script], cwd=cwd, env={**os.environ, **environment}, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        return done.returncode

    def test_a_known_failure_without_an_open_issue_is_red(self):
        if self.bash("command -v jq"):
            self.skipTest("jq not available: the step was NOT checked")
        step = self.workflow["jobs"]["gs-room-1"]["steps"][1]
        # A list of its own: the real one is empty when no check fails on master.
        two = json.dumps({"known_failures": [{"issue": "#1"}, {"issue": "#1554"}]})
        none = json.dumps({"known_failures": []})
        for listed, gh, red in ((two, "echo open", False), (two, "echo closed", True), (two, "exit 1", True),
                                (two, "[[ $2 == */1554 ]] && echo closed || echo open", True), (none, "exit 1", False), ("{", "echo open", True)):
            with self.subTest(gh, listed=listed), tempfile.TemporaryDirectory() as folder:
                path = Path(folder) / room.KNOWN_FAILURES.relative_to(ROOT)
                path.parent.mkdir(parents=True)
                path.write_text(listed, encoding="utf-8")
                self.assertEqual(self.bash(f"gh() {{ {gh}; }}\n{step['run']}", cwd=folder, GITHUB_REPOSITORY="a/b") != 0, red)

    def test_a_branch_and_master_do_not_push_each_other_out_of_the_queue(self):
        self.assertIn("${{ github.ref }}", self.workflow["concurrency"]["group"])

    def test_pictures_of_a_scan_need_the_owners_switch(self):
        for step in self.workflow["jobs"]["gs-room-1-gpu"]["steps"]:
            if re.search(r"/scan/(pictures|references)|/gs-room-1/(scan/)?$", str(step.get("with", {}).get("path", "")), re.M):
                self.assertIn("vars.GS_ROOM_UPLOAD_SCAN_PICTURES == 'true'", step["if"])
                return
        self.fail("no step uploads the pictures of the scan")

    def test_the_editor_is_built_like_the_other_lanes(self):
        other = yaml.safe_load((WORKFLOW.parent / "gs_game_1.yml").read_text(encoding="utf-8"))
        theirs = [a for a in other["env"]["GS_GAME_SCONS_ARGS"].split() if not a.startswith("cache_")]
        self.assertEqual(self.workflow["env"]["GS_ROOM_SCONS_ARGS"].split(), theirs)

    def test_only_master_writes_the_cache_of_the_world_lanes(self):
        def cache(ref):
            return str(actions.evaluate(self.workflow["env"]["GS_ROOM_SCONS_CACHE"], {"github.ref": ref})).split()

        folder = "cache_path=/opt/actions-runner/godotgs-scons-cache-opt"
        self.assertEqual(cache("refs/heads/master"), [folder, "cache_limit=15"])
        # cache_limit would delete objects of the cache (methods.py, clean_cache).
        for ref in ("refs/heads/a-branch", "refs/tags/v1", "refs/heads/master2"):
            self.assertEqual(cache(ref), ["--cache-readonly", folder])
        build = [s["run"] for s in self.workflow["jobs"]["build-linux-editor"]["steps"] if "SCons $" in s.get("run", "")]
        self.assertEqual(len(build), 1)
        self.assertIn(" $GS_ROOM_SCONS_ARGS $GS_ROOM_SCONS_CACHE ", build[0])
        self.assertEqual(self.text.count("cache_path="), 2)


if __name__ == "__main__":
    unittest.main()
