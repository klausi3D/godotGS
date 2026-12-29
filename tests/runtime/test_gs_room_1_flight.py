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


if __name__ == "__main__":
    unittest.main()
