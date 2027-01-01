"""Failure controls for the optional #1554 camera sweep."""

from pathlib import Path
import sys
import unittest

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent))
import gs_room_1_wall as wall  # noqa: E402


class WallSweep(unittest.TestCase):
    def setUp(self):
        pairs = []
        self.record = dict(complete=True, problem="", size=[32, 16], adapter="test", msaa=2, samples=pairs)
        self.images = {}
        for i, pose in enumerate(wall.poses()):
            pair = []
            for value, suffix in enumerate(("black", "white")):
                key = pose["name"] + "_" + suffix
                pair.append(dict(key=key, draw=2 * i + value, splats=32, background=value, yaw=pose["yaw"], distance=pose["distance"]))
                self.images[key] = np.full((16, 32, 3), 130 if pose["wall"] else 255 * value, dtype=np.uint8)
            pairs.append(pair)

    def reference(self, name):
        return self.images[name]

    def measure(self):
        return wall.measure(self, [32, 16], 2)

    def test_leak_on_right_edge_only(self):
        self.assertEqual(self.measure()["status"], "WITHIN_LIMIT")
        self.images["near_30_white"][:, -8:, 0] += 120
        result = self.measure()
        self.assertEqual(result["status"], "LEAK")
        self.assertEqual(result["leaks"], ["near_30"])
        self.assertAlmostEqual(result["response"]["near_30"]["mean"], 30 / 255)

    def test_oblique_views_on_both_sides_of_the_wall(self):
        for yaw in (-50, -46, -45, -40, 40, 44, 46, 50):
            with self.subTest(yaw=yaw):
                key = f"near_{yaw}"
                self.assertIn(key + "_white", self.images.keys())
                strip = self.images[key + "_white"][:, -4:, 1]
                strip += 48
                self.assertEqual(self.measure()["leaks"], [key])
                strip -= 48

    def test_sparse_control_covers_steep_angles(self):
        angles = {row["yaw"] for row in wall.poses(sparse=True) if row["wall"]}
        self.assertTrue({-50, -46, -45, -30, 0, 30, 45, 46, 50} <= angles)

    def test_sparse_control_compares_equal_poses(self):
        meta = dict(binary_sha256="ab" * 32, size=[32, 16], msaa=2, adapter="test", commit="a" * 40)
        for k in ("near_-30_white", "near_30_white"):
            self.images[k] += 12
        full = dict(self.measure(), sparse=False, **meta)
        rows = {k["name"] for k in wall.poses(sparse=True)}
        self.record["samples"] = [p for p in self.record["samples"] if p[0]["key"].removesuffix("_black") in rows]
        self.images["near_0_white"] += 12
        sparse = dict(wall.measure(self, [32, 16], 2, sparse=True), sparse=True, **meta)
        self.assertEqual(wall.compare_density(full, sparse)["status"], "WEAK_RESPONSE")
        for key in rows - {"open", "near_0", "near_50"}:
            self.images[key + "_white"][::2] += 24
        sparse = dict(wall.measure(self, [32, 16], 2, sparse=True), sparse=True, **meta)
        self.assertEqual(wall.compare_density(full, sparse)["status"], "WEAK_RESPONSE")
        self.images["near_50_white"][::2] += 24
        sparse = dict(wall.measure(self, [32, 16], 2, sparse=True), sparse=True, **meta)
        self.assertEqual(wall.compare_density(full, sparse)["status"], "HIGHER_RESPONSE")
        with self.assertRaises(wall.room.Blind):
            wall.compare_density(dict(full, msaa=0), sparse)
        self.assertLess(len(wall.sparse_room()), len(wall.room.content.room() + wall.room.content.plant()))

    def test_wrong_distance(self):
        self.record["samples"][0][1]["distance"] = 2.0
        with self.assertRaises(wall.room.Blind):
            self.measure()

    def test_missing_capture(self):
        self.record["samples"].pop()
        with self.assertRaises(wall.room.Blind):
            self.measure()

    def test_stale_draw(self):
        self.record["samples"][1][1]["draw"] = 0
        with self.assertRaises(wall.room.Blind):
            self.measure()

    def test_camera_did_not_turn(self):
        self.record["samples"][0][0]["yaw"] = 0
        with self.assertRaises(wall.room.Blind):
            self.measure()

    def test_background_did_not_change(self):
        self.images["open_white"].fill(0)
        with self.assertRaises(wall.room.Blind):
            self.measure()

    def test_empty_draws_are_not_opaque_walls(self):
        for image in self.images.values():
            image.fill(0)
        with self.assertRaises(wall.room.Blind):
            self.measure()


if __name__ == "__main__":
    unittest.main()
