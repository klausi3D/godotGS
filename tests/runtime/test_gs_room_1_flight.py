"""Small GS-ROOM-1 flight checks that need no Godot process."""

import contextlib
import io
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent))
import gs_room_1 as room  # noqa: E402


class FlightChecks(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        env = patch.dict(os.environ, GS_ROOM_SCAN="", GS_ROOM_UPLOAD_SCAN_PICTURES="true")
        env.start()
        self.addCleanup(env.stop)

    def invoke(self, *args):
        messages = io.StringIO()
        with contextlib.redirect_stdout(messages), contextlib.redirect_stderr(messages):
            code = room.main(["flight", "--binary", sys.executable, "--out", str(self.root / "out"), *args])
        return code, messages.getvalue()

    def test_require_scan_prevents_fallback_and_reuse(self):
        self.assertNotEqual(self.invoke("--require-scan")[0], 0)
        file = self.root / "out" / "summary.json"
        original = file.read_bytes()
        self.assertIn(b"NOT RUN", original)
        self.assertEqual(self.invoke("--section", "door")[0], 2)
        self.assertEqual(file.read_bytes(), original)

    def test_private_failure_does_not_name_input_even_with_upload_opt_in(self):
        name = "synthetic-placeholder.ply"
        with patch.object(room, "make_worlds", side_effect=ValueError(name)):
            code, log = self.invoke("--scan", str(self.root / name))
        self.assertNotEqual(code, 0)
        self.assertNotIn(name, log)
        self.assertEqual([p.name for p in (self.root / "out").iterdir()], ["summary.json"])
        self.assertNotIn(name, (self.root / "out" / "summary.json").read_text())

    def test_timeout_of_a_generated_run_does_not_write_the_command_line(self):
        command = ["synthetic-binary", "--path", str(self.root)]
        with patch.object(room, "make_worlds", side_effect=room.subprocess.TimeoutExpired(command, 5)):
            self.assertNotEqual(self.invoke()[0], 0)
        summary = (self.root / "out" / "summary.json").read_text()
        self.assertIn("TimeoutExpired", summary)
        self.assertNotIn("synthetic-binary", summary)

    def test_private_diagnostics_are_never_passed_through(self):
        token = "synthetic-secret"
        row = {"phase": "door", "submission": 501, "gpu_ms": 2.5, "world_state": {"route": token},
               "frame": 4140, "source_generation": token, "overflow_drop_events": 3, token: 0}
        record = {"schema": "gs-room-1/flight/v1", "section": "door", "problem": "", "complete": True,
                  "phases": {"door": {"complete": True, "extra": token}}, "frames": [row], "timing_cooldown": [row],
                  "drop_tail": {"drop_signal_samples": 9, "overflow_drop_events": 4, "raster_tile_cap_drop_events": token, token: 1},
                  "frame_basis": "post_draw_to_post_draw", "adapter": token, "commit": token, token: 1}
        filtered = room.private_record(record)
        self.assertNotIn(token, repr(filtered))
        self.assertEqual(filtered["frames"][0]["frame"], 4140)
        self.assertEqual(filtered["frames"][0]["overflow_drop_events"], 3)
        self.assertEqual(filtered["drop_tail"], {"drop_signal_samples": 9, "overflow_drop_events": 4})
        self.assertEqual(filtered["timing_cooldown"], [{"submission": 501}])
        self.assertEqual(filtered["phases"]["door"], {"complete": True})

    def test_all_inspection_frames_required(self):
        for frame in (0, 330):
            room.write_png(self.root / f"scene_{frame:04d}.png", room.np.zeros((32, 32, 3), dtype=room.np.uint8))
        self.assertTrue(room.check_inspection(self.root, "still_sh"))
        self.assertFalse(room.check_inspection(self.root, ""))
        (self.root / "scene_0330.png").unlink()
        self.assertFalse(room.check_inspection(self.root, "still_sh"))

    def test_timing_does_not_excuse_missing_exhibit_or_changed_return(self):
        black = room.np.zeros((32, 32, 3), dtype=room.np.uint8)
        white = black + 255
        for key in ("start", "return", "exhibit", "shell"):
            room.write_png(self.root / f"{key}.png", white if key == "exhibit" else black)
        entrance = black.copy()
        entrance[8:24] = 128
        for key in ("start", "return"):
            room.write_png(self.root / f"{key}.png", entrance)
        record = {"size": [32, 32], "exhibit_rect": [8, 8, 24, 24]}
        result = {"errors": []}
        room.flight_pictures(record, self.root, result)
        self.assertEqual(result["errors"], [])
        room.write_png(self.root / "exhibit.png", black)
        room.write_png(self.root / "return.png", 255 - entrance)
        room.flight_pictures(record, self.root, result)
        self.assertEqual(len(result["errors"]), 2)
        for key in ("start", "return"):
            room.write_png(self.root / f"{key}.png", black)
        result["errors"].clear()
        room.flight_pictures(record, self.root, result)
        self.assertIn("start is a uniform image", result["errors"])
        record["exhibit_rect"] = [5, 5, 6, 6]
        with self.assertRaises(ValueError):
            room.flight_pictures(record, self.root, result)


class ShadowPoses(unittest.TestCase):
    """Draw our own images. The Godot producer is exercised separately, with a GPU."""
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        for kind in ("pictures", "references"):
            (self.root / kind).mkdir()
            self.draw(kind)

    def draw(self, kind, freeze=False, width=50, disabled=False, offset=0, overlap=False):
        folder = self.root / kind
        image = room.np.full((120, 160, 3), 130 if kind == "pictures" else 110, room.np.uint8)
        room.write_png(folder / "empty.png", image)
        for frame, x in zip((480, 540, 600, 660), (10, 15, 20, 15)):
            off = image.copy()
            if overlap:
                off[10:50, x - 10:x] = 220
            else:
                off[65:108, x:x + 50] = 220
            room.write_png(folder / f"pose_{frame}_off.png", off)
            on = off.copy()
            if not disabled:
                left = (10 if freeze else x) + offset
                on[10:50, left:left + width] = 30
                if overlap:
                    on[10:50, x - 10:x] = 220  # The same opaque figure in both shots.
                else:
                    on[65:108, x:x + 50] = 100  # Moving self-shadow, even on a frozen floor.
            room.write_png(folder / f"pose_{frame}_on.png", on)

    def rows(self):
        return room.shadow_measurements(self.root, [160, 120])

    def test_follow_and_return(self):
        rows = self.rows()
        self.assertEqual([r["frame"] for r in rows], [480, 540, 600, 660])
        self.assertEqual([r["state"] for r in rows], [room.PASS] * 4)
        self.assertEqual(rows[0]["mesh"]["pixels"], 2000)
        self.assertEqual(rows[-1]["steps"]["splat"], [-5, 0])
        self.assertEqual(len(list((self.root / "masks").glob("*.png"))), 8)

    def test_frozen_despite_high_overlap_and_moving_self_shadow(self):
        self.draw("pictures", freeze=True)
        rows = self.rows()
        self.assertTrue(all(r["receiver_distance"] is not None and r["receiver_distance"] < 0.5 for r in rows))
        self.assertEqual([r["state"] for r in rows], [room.PASS] + [room.FAIL] * 3)
        self.draw("references", freeze=True)
        self.assertFalse(self.rows()[-1]["follows"])

    def test_moving_occluder_cannot_move_a_fixed_shadow(self):
        self.draw("references", overlap=True)
        self.draw("pictures", freeze=True, overlap=True)
        rows = self.rows()
        # A figure covering the left edge shifts the visible center by half a step.
        self.assertEqual([r["mesh"]["pixels"] for r in rows], [2000] * 4)
        self.assertEqual([r["splat"]["center"][0] for r in rows], [34.5, 37, 39.5, 37])
        self.assertEqual([r["state"] for r in rows], [room.PASS] + [room.FAIL] * 3)
        self.assertEqual([r["steps"]["splat"] for r in rows[1:]], [[0, 0]] * 3)
        self.draw("pictures", overlap=True)
        rows = self.rows()
        self.assertEqual([r["state"] for r in rows], [room.PASS] * 4)
        self.assertEqual([r["steps"]["splat"][0] for r in rows[1:]], [2.5, 2.5, -2.5])

    def test_occlusion_on_either_receiver_restricts_both_steps(self):
        for kind in ("pictures", "references"):
            self.draw(kind, overlap=True)
            for row in self.rows()[1:]:
                self.assertEqual(row["steps"]["splat"], row["steps"]["mesh"])
                self.assertEqual(abs(row["steps"]["mesh"][0]), 2.5)
            self.draw(kind)

    def test_small_mesh_disabled_cast_or_wrong_shadow(self):
        self.draw("references", width=49)
        self.assertEqual(self.rows()[0]["state"], room.FAIL)
        self.draw("references")
        for defect in ({"disabled": True}, {"offset": 22}, {"width": 0}):
            with self.subTest(defect):
                self.draw("pictures", **defect)
                self.assertEqual([r["state"] for r in self.rows()], [room.FAIL] * 4)

    def test_missing_image_cannot_reuse_a_mask(self):
        self.rows()
        (self.root / "references" / "pose_660_off.png").unlink()
        with self.assertRaises(FileNotFoundError):
            self.rows()

    def test_command_refuses_scan_and_incomplete_capture(self):
        args = ["shadow-poses", "--binary", sys.executable, "--out", str(self.root / "out")]
        with patch.object(room, "show", return_value=({}, "", "interrupted")) as show, \
                contextlib.redirect_stderr(io.StringIO()), contextlib.redirect_stdout(io.StringIO()):
            with patch.dict(os.environ, GS_ROOM_SCAN="synthetic-placeholder"):
                self.assertEqual(room.main(args), 2)
                show.assert_not_called()
            with patch.dict(os.environ, GS_ROOM_SCAN=""):
                self.assertEqual(room.main(args), 3)
                self.assertEqual(room.main(args), 2)
                show.assert_called_once()


if __name__ == "__main__":
    unittest.main()
