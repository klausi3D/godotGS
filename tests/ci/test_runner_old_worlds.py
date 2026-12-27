#!/usr/bin/env python3
"""Tests of runner_old_worlds.py: which names are test worlds, which path is accepted, and what `delete` removes.

The deletion runs on real files in a throwaway folder, on Linux only: it needs folder handles (os.fwalk).
"""

from __future__ import annotations

import contextlib
import io
import os
import re
import sys
import tempfile
import time
import unittest
from pathlib import Path
from unittest import mock

import yaml

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(Path(__file__).resolve().parent))

import runner_old_worlds as old  # noqa: E402

RUNTIME = ROOT / "tests" / "runtime"
WORKFLOW = ROOT / ".github" / "workflows" / "runner_maintenance.yml"
LINUX = sys.platform.startswith("linux")
MAIN, COMBINED = old.FOLDERS


class Names(unittest.TestCase):
    def test_worlds(self) -> None:
        for folder, names in {
            MAIN: ("hlod_wind_41.gsplatworld", "hlod_wind_41_99.gsplatworld", "hlod_world_instances_41_99.gsplatworld",
                   "plain_streamed_node_only_41_99.gsplatworld", "world_change_41_99.gsplatcache", "region_animation_41.ply",
                   "normals_41_99.manifest.json", "normals_41_99.spz", "world_streaming_gate_chunks_41_99.gsplatworld",
                   "world_change_41_99.gsplatworld.tmp.123.0", "hlod_streaming_stress_41/plain.gsplatworld",
                   "hlod_streaming_stress_41/.gs_auto_tree_41_99_0/v4_12_3", ".gs_auto_tree_41_99_0/order.raw",
                   "world_upgrade_41_v7/.godot/imported/not_finite.gsplatworld-" + "a" * 32 + ".gsplatworld"),
            COMBINED: ("gs_combined_1/A/world_41_99.gsplatworld", "gs_combined_1/B/plain_41_99.gsplatworld",
                       "gs_combined_1/A/world_41_99.manifest.json", "gs_combined_1/A/.gs_auto_tree_41_99_0/frontier_3.raw"),
        }.items():
            for name in names:
                self.assertEqual(old.classify(folder, name), old.WORLD, name)

    def test_known_files_that_stay(self) -> None:
        for folder, name in ((MAIN, "hlod_shadow_casters_whole_cast_41.png"), (MAIN, "logs/godot.log"),
                             (MAIN, "shader_cache/SkyShaderRD/0af/0bf.vulkan.cache"), (COMBINED, "gs_combined_1/A/record.json"),
                             (COMBINED, "gs_combined_1/B/frame_012.png"), (COMBINED, "vulkan/pipelines.forward_plus.x_1.cache")):
            self.assertNotIn(old.classify(folder, name), (old.WORLD, old.UNKNOWN), name)

    def test_everything_else_is_unexpected(self) -> None:
        for folder, name in ((MAIN, "scan.gsplatworld"), (MAIN, "house.ply"), (MAIN, "world_change_41_99.gsplatworld.bak"),
                             (MAIN, "my_world_change_41_99.gsplatworld"), (MAIN, "world_change_41_99.gsplatworld\n"),
                             (MAIN, "copy/world_change_41_99.gsplatworld"), (MAIN, "gs_combined_1/A/world_41_99.gsplatworld"),
                             (COMBINED, "world_change_41_99.gsplatworld"), (COMBINED, "gs_combined_1/C/world_41_99.gsplatworld"),
                             (COMBINED, "gs_combined_1/A/house.png"), (MAIN, "world_upgrade_41_v7/house.gsplatworld")):
            self.assertEqual(old.classify(folder, name), old.UNKNOWN, name)

    def test_the_names_that_the_scripts_write_today(self) -> None:
        found = 0
        for folder, patterns in old.WORLD_FILES.items():
            for script in {script for script, _pattern in patterns}:
                text = (RUNTIME / script).read_text(encoding="utf-8")
                names = re.findall(r'"user://([^"]*\.(?:gsplatworld|ply|%s))"', text)
                # `_world_path("plain_streamed_" + tag)` ends in "_": the tag follows.
                names += [re.sub("_$", "_tag", name) + "_41_99.gsplatworld" for name in re.findall(r'_world_path\("([^"%]+)"', text)]
                for name in names:
                    if name.startswith("%s_%d"):  # The body of _world_path itself.
                        continue
                    name = name.replace("%d", "41").replace(".%s", ".ply").replace("%s", "tag")
                    self.assertEqual(old.classify(folder, name), old.WORLD, f"{script}: {name}")
                    found += 1
        self.assertGreater(found, 10)


class Workflow(unittest.TestCase):
    def test_lists_unless_delete_is_chosen(self) -> None:
        data = yaml.safe_load(WORKFLOW.read_text(encoding="utf-8"))
        triggers = data.get("on", data.get(True))
        self.assertEqual(list(triggers), ["workflow_dispatch"])
        mode = triggers["workflow_dispatch"]["inputs"]["mode"]
        self.assertEqual((mode["default"], mode["options"]), ("list", ["list", "delete"]))
        self.assertEqual(data["permissions"], {"contents": "read"})
        for step in data["jobs"]["old-test-worlds"]["steps"]:
            self.assertNotIn("${{", step.get("run", ""), "inputs reach the shell only through env")

    def test_delete_only_from_master(self) -> None:
        with mock.patch.object(old.sys, "platform", "linux"), mock.patch.object(old, "run") as run, \
                mock.patch.dict(os.environ, {"GITHUB_REF": "refs/heads/lane"}), contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(old.main(["delete", "--approved-path", "/x"]), 1)
            run.assert_not_called()


@unittest.skipUnless(LINUX, "the script runs on Linux only")
class Folder(unittest.TestCase):
    def setUp(self) -> None:
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        base = Path(temporary.name).resolve()
        self.runner = base / "runner"
        self.runner.mkdir()
        self.outside = base / "outside"
        self.outside.mkdir()
        # As on the runner: .local is a link to another disk.
        (base / "disk" / "local").mkdir(parents=True)
        (self.runner / ".local").symlink_to(base / "disk" / "local")
        self.app = base / "disk" / "local" / "share" / "godot" / "app_userdata"
        self.started = time.time()
        self.world = self.put(MAIN, "world_change_41_99.gsplatworld")
        self.deep = self.put(COMBINED, "gs_combined_1/A/world_41_99.gsplatworld")
        self.fresh = self.put(MAIN, "world_change_42_99.gsplatworld", age=-5)
        self.log = self.put(MAIN, "logs/godot.log")
        self.foreign = self.put("GaussianSplattingTest", "world_change_41_99.gsplatworld")

    def put(self, folder: str, name: str, age: float = 3600) -> Path:
        path = self.app / folder / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(b"x" * 100)
        os.utime(path, (self.started - age, self.started - age))
        return path

    def run_script(self, mode: str, approved: str = "") -> tuple[int, str]:
        out = io.StringIO()
        with contextlib.redirect_stdout(out), mock.patch.dict(os.environ):
            os.environ.pop("GITHUB_STEP_SUMMARY", None)
            code = old.run(mode, self.runner, approved, self.started)
        return code, out.getvalue()

    def everything(self) -> list[str]:
        return sorted(str(path) for path in self.app.rglob("*"))

    def assert_refused(self, text: str, approved: str | None = None) -> str:
        before = self.everything()
        code, out = self.run_script("delete", str(self.app) if approved is None else approved)
        self.assertEqual(code, 1, out)
        self.assertIn(text, out.split("::error::", 1)[1])
        self.assertEqual(self.everything(), before)
        return out

    def test_list_changes_nothing(self) -> None:
        before = self.everything()
        code, out = self.run_script("list")
        self.assertEqual(code, 0, out)
        self.assertEqual(self.everything(), before)
        self.assertIn("is a symbolic link to", out)
        self.assertIn(f"resolved path of app_userdata: `{self.app}`", out)
        self.assertIn("test_splat_world_change.gd: 2 files", out)
        self.assertIn("older than this run: 1 files", out)

    def test_delete_removes_old_worlds_and_empty_folders_only(self) -> None:
        code, out = self.run_script("delete", str(self.app))
        self.assertEqual(code, 0, out)
        self.assertFalse(self.world.exists())
        self.assertFalse((self.app / COMBINED / "gs_combined_1").exists())
        self.assertTrue((self.app / COMBINED).is_dir())
        for path in (self.fresh, self.log, self.foreign):
            self.assertTrue(path.is_file(), path)
        self.assertIn("deleted 1 files", out)

    def test_an_unexpected_file_stops_both_folders_and_is_not_named(self) -> None:
        self.put(COMBINED, "private_place/secret_house.gsplatworld")
        self.put(COMBINED, "holiday.Secret Place")
        out = self.assert_refused("2 files with an unexpected name")
        self.assertIn("(folders with other names): 1 files", out)
        self.assertIn(".gsplatworld: 1 files", out)
        self.assertNotIn("secret", out.lower())
        self.assertNotIn("private", out.lower())

    def test_a_link_inside_stops_and_is_not_followed(self) -> None:
        target = self.outside / "world_change_41_99.gsplatworld"
        target.write_bytes(b"x")
        for link, points_to in (("world_change_43_99.gsplatworld", target), ("hlod_streaming_stress_41", self.outside)):
            with self.subTest(link):
                path = self.app / MAIN / link
                path.symlink_to(points_to)
                self.assert_refused("1 links or special files")
                path.unlink()
        self.assertTrue(target.is_file())

    def test_a_project_folder_that_is_a_link_is_refused(self) -> None:
        (self.app / COMBINED).rename(self.outside / COMBINED)
        (self.app / COMBINED).symlink_to(self.outside / COMBINED)
        self.assert_refused("is a link or not a folder")
        self.assertTrue((self.outside / COMBINED / "gs_combined_1/A/world_41_99.gsplatworld").is_file())

    def test_the_path_must_be_the_approved_one(self) -> None:
        for approved in ("", "/", str(self.runner / old.APP_USERDATA)):
            with self.subTest(approved):
                self.assert_refused("the approved path is empty or not", approved)

    def test_a_path_that_ends_elsewhere_is_refused(self) -> None:
        self.app.rename(self.outside / "other")
        self.app.symlink_to(self.outside / "other")
        with self.assertRaises(old.Refused):
            old.resolve_app_userdata(self.runner)
        with self.assertRaises(old.Refused):
            old.resolve_folder(self.outside, "GaussianSplattingTest")

    def test_a_missing_folder_is_an_error(self) -> None:
        (self.app / COMBINED).rename(self.outside / "gone")
        code, out = self.run_script("list")
        self.assertEqual(code, 1)
        self.assertIn("::error::FileNotFoundError", out)

    def test_a_file_that_changes_after_the_scan_stays(self) -> None:
        listing = old.scan(MAIN, self.app / MAIN)
        os.utime(self.world, (self.started + 1, self.started + 1))
        self.assertEqual(old.delete_worlds(listing, self.started), (0, 0))
        self.assertTrue(self.world.is_file())


if __name__ == "__main__":
    unittest.main()
