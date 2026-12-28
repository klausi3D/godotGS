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


# Names that the producers really wrote, copied from their output (tests/AGENTS.md: no invented producer output).
#
# From the GPU runner (Linux): paths in the log of the nightly Baseline QA run 52033369584, 2026-12-27, master 7c817e9c49b,
# and in the records of the nightly GS-COMBINED-1 run 52075516034, 2026-12-27, master 493d8882240.
RUNNER_OTHER = {
    MAIN: ("resident_hlod_main_view_138703.png", "resident_hlod_main_view_ortho_138703.png",
           "hlod_shadow_casters_whole_cast_first_138703.png", "hlod_world_instances_whole_B_138703.png",
           "hlod_world_transform_T1_again_138703.png", "painterly_refusal_paged_on_138703.png"),
    COMBINED: ("gs_combined_1/A/frame_000.png", "gs_combined_1/B/frame_599.png"),
}
# From the folders of the same name on a development machine (Windows, RTX 3090), listed on 2026-12-27.
# GS-COMBINED-1: runs of 2026-12-26 with the engine builds 6512d1be9 and ff8961799 (from the logs in the folder).
# Main view: files of 2026-12-24 to 2026-12-27; the logs there name only the last builds, 493d88822 and 604230e60.
#
# NOT captured on Linux: no log or artifact of the runner that we have names a file of the shader caches, of vulkan/ or of
# logs/. Their names come from the same engine code on both systems; the runner's GPU gives another pipelines.* name.
# If a name differs there, `list` shows it as unexpected and `delete` refuses.
DESKTOP_OTHER = {
    MAIN: ("logs/godot.log", "logs/godot2026-12-27T16.12.09.log",
           "vulkan/pipelines.forward_plus.nvidia_geforce_rtx_3090.cache",
           "shader_cache/BestFitNormalShaderRD/00dc060c26781c28c05603f68f8d5e89f4c9279e35b06fefad20b221f782c06f/"
           "087916079fba7c625e62b0c2cca570e0fb87c99a.vulkan.cache",
           "gsplat_spirv_cache/bb055787ba4e61f1/009526fd9f36a23c.spv"),
    COMBINED: ("logs/godot2026-12-26T05.41.58.log", "vulkan/pipelines.forward_plus.nvidia_geforce_rtx_3090.cache",
               "shader_cache/GiShaderRD/799a0f6b0f7239f141c7666a478f6952b6ea013f51d9f94b499b36d5c28eb218/"
               "087916079fba7c625e62b0c2cca570e0fb87c99a.vulkan.cache",
               "gsplat_spirv_cache/bb055787ba4e61f1/fdb68b70efa8dc12.spv",
               "gs_combined_1/A/record.json", "gs_combined_1/A/character_reference_000.png"),
}
DESKTOP_WORLDS = {
    MAIN: ("hlod_wind_54896.gsplatworld", "hlod_world_instances_63212_6788548.gsplatworld",
           "hlod_shadow_casters_54896_45518992.gsplatworld", "hlod_light_view_world_54896_27415558.gsplatworld",
           "plain_streamed_node_only_63212_2092425.gsplatworld", "world_change_8792_2249249.gsplatworld",
           "world_change_8792_29503594.gsplatcache", "normals_60860_14601175.manifest.json", "region_animation_39588.ply",
           "region_animation_39588.gsplatcache",
           "world_upgrade_52308/.godot/imported/not_finite.gsplatworld-ee68847e9d407374a14e609bc582e933.gsplatworld"),
    COMBINED: ("gs_combined_1/A/world_26012_8980882.gsplatworld", "gs_combined_1/A/world_26012_8980882.manifest.json",
               "gs_combined_1/B/world_100244_1664622.gsplatworld"),
}


class Names(unittest.TestCase):
    def test_real_worlds(self) -> None:
        for folder, names in DESKTOP_WORLDS.items():
            for name in names:
                self.assertEqual(old.classify(folder, name), old.WORLD, name)

    def test_real_files_that_stay(self) -> None:
        for source in (RUNNER_OTHER, DESKTOP_OTHER):
            for folder, names in source.items():
                for name in names:
                    self.assertNotIn(old.classify(folder, name), (old.WORLD, old.UNKNOWN), name)

    def test_constructed_worlds(self) -> None:
        """Our policy for files of runs that were killed, and of versions of the scenes that left no file to copy.

        Built from the format strings in the code that runner_old_worlds.py names. This is no proof that such a file looks so.
        """
        for folder, names in {
            MAIN: ("hlod_wind_41_99.gsplatworld", "normals_41_99.spz", "world_streaming_gate_chunks_41_99.gsplatworld",
                   "world_change_41_99.gsplatworld.tmp.123.0", "hlod_streaming_stress_41/plain.gsplatworld",
                   "hlod_streaming_stress_41/.gs_auto_tree_41_99_0/v4_12_3", ".gs_auto_tree_41_99_0/order.raw",
                   "world_upgrade_41_v7/plain.gsplatworld"),
            COMBINED: ("gs_combined_1/B/plain_41_99.gsplatworld", "gs_combined_1/A/.gs_auto_tree_41_99_0/frontier_3.raw"),
        }.items():
            for name in names:
                self.assertEqual(old.classify(folder, name), old.WORLD, name)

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

    def test_runs_after_a_failed_disk_preflight_but_not_without_a_checkout(self) -> None:
        # That the preflight itself still fails the job, and is not conditional: WorkflowContract in test_runner_disk_hygiene.py.
        job = yaml.safe_load(WORKFLOW.read_text(encoding="utf-8"))["jobs"]["old-test-worlds"]
        steps = job["steps"]
        checkout = next(step for step in steps if step.get("uses", "").startswith("actions/checkout@"))
        worlds = [step for step in steps if "runner_old_worlds.py" in step.get("run", "")]
        self.assertEqual(checkout.get("id"), "checkout")
        self.assertEqual([step.get("if") for step in worlds], ["${{ !cancelled() && steps.checkout.outcome == 'success' }}"])
        self.assertFalse([step for step in (job, *steps) if "continue-on-error" in step], "a failed step must leave the job red")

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
