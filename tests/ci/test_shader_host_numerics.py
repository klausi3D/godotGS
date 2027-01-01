#!/usr/bin/env python3
"""Numerical contracts of the Gaussian splatting shaders, evaluated from the shader source.

The functions under test are translated from the real `.glsl` files by
`tests/ci/glsl_host_eval.py` and executed on the host, so a test here reads the
code the GPU compiles -- not a C++ or Python mirror that can drift from it.
A construct the evaluator does not model raises; nothing here is skipped.

Run by `run_module_tests.py --guard-only` (lane: shader host-numerics tests).
"""

from __future__ import annotations

import importlib.util
import itertools
import math
import random
import re
import struct
import sys
import threading
import unittest
from pathlib import Path
from types import SimpleNamespace

ROOT = Path(__file__).resolve().parents[2]
SHADERS_DIR = ROOT / "modules" / "gaussian_splatting" / "shaders"
INCLUDES_DIR = SHADERS_DIR / "includes"

_spec = importlib.util.spec_from_file_location("glsl_host_eval", Path(__file__).with_name("glsl_host_eval.py"))
assert _spec and _spec.loader
glsl = importlib.util.module_from_spec(_spec)
sys.modules[_spec.name] = glsl
_spec.loader.exec_module(glsl)


# ---------------------------------------------------------------------------
# Evaluator self-tests: the harness must be able to fail before its greens mean anything.
# ---------------------------------------------------------------------------


class FixedPayloadSupportNumerics(unittest.TestCase):
    """#2058. Execute COUNT's range and predicate, then enumerate pixels independently."""

    def test_support(self):
        src = (SHADERS_DIR / "tile_binning.glsl").read_text(encoding="utf-8")
        inc = (INCLUDES_DIR / "tile_projection_common.glsl").read_text(encoding="utf-8")
        alpha = (INCLUDES_DIR / "gs_alpha_threshold.glsl").read_text(encoding="utf-8")
        start = src.index("// Pass 1: count overlaps")
        store = src.index("gs_store_binning_footprint(global_idx,", start)
        self.assertIn("screen_pos, conic, ellipse_sigma2, raw_min_radius_px,", src[store:store + 130])
        self.assertIn("gs_load_binning_footprint(global_idx, fp_center, fp_conic, fp_sigma2,", src[store:])
        # The list of large splats (#2011) and the walk get the stored range; nothing changes it after the store.
        end = src.index("// Evaluate SH for view-dependent color", store)
        corners = r"ivec2\(min_tile_x, min_tile_y\),\s*ivec2\(max_tile_x, max_tile_y\)"
        self.assertEqual(len(re.findall(corners, src[store:end])), 3)
        self.assertRegex(src[store:end], r"gs_list_large_splat\(global_idx, gaussian_idx, splat_ref\.instance_id, " + corners)
        self.assertNotRegex(src[store:], r"\b(min|max)_tile_[xy]\s*[-+]?=[^=]")
        peak = src.index("float base_opacity = clamp(deformation.opacity *", 0, start)
        self.assertIn("size_fade * aspect_fade * lens_fade * alpha_rescale_proj", src[peak:src.index(";", peak)])
        self.assertIn("gs_pack_projected_gaussian(payload, screen_pos, linear_depth, base_opacity,", src[store:])
        body = src[start:src.index("// #1393: hand EMIT", start)]
        body = body.replace("GS_DEBUG_INCREMENT(radius_reject);", "").replace("return;", "return false;")
        body = body.replace("params.tile_count", "vec2(256.0)").replace("gs_get_lod_blend_factor()", "lod")
        body = body.replace("gs_is_opacity_aware_culling_enabled()", "true")
        functions = src[src.index("float gs_support_q("):src.index("// Debug counter macros")]
        platform = (INCLUDES_DIR / "platform_compat.glsl").read_text(encoding="utf-8")
        ramp = "\n".join(re.findall(r"^const (?:uint|float) GS_EXP_RAMP_\w+ = [^;]+;", platform, re.M))
        code = "\n".join((alpha, inc, ramp, functions)) + """
            bool hit(vec2 screen_pos, vec3 conic, float base_opacity, float lod, float effective_sigma, int tx, int ty) {
                float ellipse_sigma2 = effective_sigma * effective_sigma;
            """ + body + """
                return tx >= min_tile_x && tx <= max_tile_x && ty >= min_tile_y && ty <= max_tile_y &&
                        gs_tile_intersects_projected_ellipse(screen_pos, conic, ellipse_sigma2, tx, ty);
            }
        """
        for fast, size, packed in itertools.product((0, 1), (8, 16), (False, True)):
            defines = {"GS_FAST_EXP": str(fast), "TILE_SIZE": str(size)}
            if packed:
                defines["GS_PACKED_STAGE_DATA"] = "1"
            prog = glsl.GlslProgram(code.replace("#if GS_FAST_EXP", "#if " + str(fast)), defines)
            prog.namespace["log"] = math.log
            hit = prog.fn("hit")
            v2, v3 = prog.namespace["vec2"], prog.namespace["vec3"]
            old = math.sqrt(2 * math.log(.0105 * 255))
            self.assertTrue(hit(v2(1166, 960.5), v3(1/6400, 0, 1/6400), .0105, 1., old, 1280//size, 960//size))
            # AABB-only regression. Even the old 8 px left padding at size 16
            # misses pixel (111.5, 100.5) on the far side of the x=112 edge.
            low = 1.501/255
            self.assertTrue(hit(v2(193.5, 100.5), v3(1/6400, 0, 1/6400), low, 1.,
                                math.sqrt(2 * math.log(1.501)), 111//size, 100//size))
            # The first sample is 120 px away. Only the fast ramp can shade it.
            self.assertEqual(hit(v2(1160.5, 960.5), v3(1/6400, 0, 1/6400), .0105, 1., old,
                                 1280//size, 960//size), bool(fast))
            for x, y, a, b, c, peak, lod in [
                (12.2, 15.5, .2, -.191, .201, .0105, 1.),
                (16.01, 7.99, .1, .089, .08, 2.501/255, .75),
                (15.99, 16.51, 2., .36, 1., .8, .25),
                (16.5, 16.5, .3, 0., .3, 1.501/255, .51),
                (-2.0, 1.3, .03, -.011, .2, .14, .9),
            ]:
                center, shape = v2(x, y), v3(a, b, c)
                byte = math.floor(peak * 255 + .5)
                cross = struct.unpack("<e", struct.pack("<e", b))[0] if packed else b
                included = set()
                for j, i in itertools.product(range(25), range(35)):
                    dx, dy = i + .5 - x, j + .5 - y
                    q = max(0., a*dx*dx + 2*cross*dx*dy + c*dy*dy)
                    if q > 11.08252716 or (byte / 255.) * lod <= 1/255:
                        continue
                    w = math.exp(-.5*q)
                    if fast:
                        bits = struct.unpack("<f", struct.pack("<f", 1065353216 - .5*q*12102203))[0]
                        w = struct.unpack("<f", struct.pack("<I", int(bits)))[0]
                    if min(.99, byte/255*w)*lod > 1/255:
                        included.add((i//size, j//size))
                self.assertTrue(included, (fast, size, packed, x, "empty oracle fixture"))
                for tx, ty in included:
                    self.assertTrue(hit(center, shape, peak, lod, .01, tx, ty), (fast, size, packed, x, tx, ty))


class LowPassCompensationNumerics(unittest.TestCase):
    """#1737: the opacity ratio of the production shader. The GPU image is measured in tile_renderer_regression_test.cpp."""

    @classmethod
    def setUpClass(cls):
        cls.binning = (SHADERS_DIR / "tile_binning.glsl").read_text(encoding="utf-8")
        ratio = re.search(r"alpha_rescale = compensate \? ([^:;]+) : 1\.0;", cls.binning)
        if ratio is None:
            raise AssertionError("production opacity compensation missing")
        # A static method, so that self is not passed into the GLSL function.
        cls.ratio = staticmethod(glsl.GlslProgram(
            "float ratio(float det_raw, float det) { return " + ratio.group(1) + "; }").fn("ratio"))

    def test_row_flag_alone_enables_the_compensation(self):
        self.assertIn("bool compensate_low_pass = (instance_flags & GS_INSTANCE_FLAG_ANTIALIASED) != 0u;", self.binning)
        # #1851: the rescale is always computed; without the flag only the sub-pixel ramp applies it (weight 0 from
        # edge + 0.7 px on), so a row without the flag draws its ordinary splats as trained.
        self.assertIn("project_gaussian_2d(g, true,", self.binning)
        self.assertIn("    if (!compensate_low_pass) {\n        alpha_rescale_proj = 1.0;\n    }\n", self.binning)
        self.assertIn("    if (!compensate_low_pass) {\n        alpha_rescale_proj = mix(1.0, low_pass_rescale, subpixel_weight);\n    }\n",
                      self.binning)
        caster = (SHADERS_DIR / "gs_shadow_caster.glsl").read_text(encoding="utf-8")
        self.assertNotIn("GS_INSTANCE_FLAG_ANTIALIASED", caster, "shadows are excluded from the compensation (#1737)")

    def test_subpixel_energy_matches_analytic_integral(self):
        # 2 pi alpha v is the energy of alpha * exp(-r^2 / 2v). Drawn with v + l and peak alpha' and cut at tau, 2 pi
        # (alpha' - tau) (v + l) remain. For sigma = 0.15 px, alpha = 0.9, l = 0.3 px^2, tau = 1/255: 0.1193 px of the
        # splat's own 0.1272 px; without the compensation 1.8157 px.
        variance, low_pass, opacity = .15 ** 2, .3, .9
        source = (INCLUDES_DIR / "gs_alpha_threshold.glsl").read_text(encoding="utf-8")
        threshold = re.search(r"const float GS_RASTER_ALPHA_THRESHOLD = ([^;]+);", source)
        self.assertIsNotNone(threshold)
        tau = float(glsl.GlslProgram("float threshold() { return " + threshold.group(1) + "; }").fn("threshold")())
        wide = variance + low_pass
        peak = opacity * self.ratio(variance ** 2, wide ** 2)
        energy = 2 * math.pi * (peak - tau) * wide
        self.assertAlmostEqual(energy, .1193, delta=.0001)
        self.assertGreater(energy, .93 * 2 * math.pi * opacity * variance)

    def test_close_splat_keeps_its_opacity(self):
        self.assertGreater(self.ratio(10000. ** 2, 10000.3 ** 2), .9999)


class NearSheetNumerics(unittest.TestCase):
    """#1554: exercise the shader's footprint and fades. No claim about final framebuffer colours."""

    @classmethod
    def setUpClass(cls):
        shader = (SHADERS_DIR / "tile_binning.glsl").read_text(encoding="utf-8")
        cls.shader = shader
        eigen = (INCLUDES_DIR / "gs_eigen_binning.glsl").read_text(encoding="utf-8")
        constants = (INCLUDES_DIR / "gs_alpha_threshold.glsl").read_text(encoding="utf-8")
        constants += "\n".join(re.findall(r"^const float (?:MIN_VARIANCE|GAUSSIAN_EPSILON|MAX_SIGMA) = [^;]+;",
                                          shader, re.MULTILINE))
        # Execute the two production fade blocks on either side of the viewport cap.
        fades = shader[shader.index("float volume_radius ="):shader.index("// Clamp extreme radii")]
        fades += "max_radius = min(max_radius, cover_radius);\n"
        fades += shader[shader.index("float close_radius_start ="):shader.index("if (lens_fade <=")]
        program = glsl.GlslProgram(constants + "\n" + eigen + """
            vec2 fades(EigenInfo eigen, float max_radius, float cover_radius, float effective_sigma,
                       float viewport_diag, float linear_depth) {
        """ + fades + "return vec2(size_fade, lens_fade); }", {"TILE_SIZE": "16"})

        def smoothstep(a, b, x):
            t = max(0.0, min(1.0, (x - a) / (b - a)))
            return t * t * (3.0 - 2.0 * t)

        program.namespace.update(smoothstep=smoothstep, mix=lambda a, b, t: a * (1.0 - t) + b * t,
                                 length=lambda v: math.hypot(*v.c), dot=lambda a, b: sum(x * y for x, y in zip(a.c, b.c)))
        cls.depth = staticmethod(program.fn("gs_sheet_depth_weight"))
        cls.entry = staticmethod(program.fn("gs_sheet_entry_weight"))
        cls.incidence = staticmethod(program.fn("gs_sheet_incidence_weight"))
        cls.visible = staticmethod(program.fn("gs_sheet_visible_weight"))
        cls.side_shift = staticmethod(program.fn("gs_sheet_side_shift"))
        cls.cross_shift = staticmethod(program.fn("gs_sheet_cross_shift"))
        cls.cross_residual = staticmethod(program.fn("gs_sheet_cross_residual"))
        cls.edge = staticmethod(program.fn("gs_sheet_edge_weight"))
        cls.view_weight = staticmethod(program.fn("gs_sheet_view_weight"))
        cls.local_weight = staticmethod(program.fn("gs_sheet_local_weight"))
        cls.anchor = staticmethod(program.fn("gs_sheet_anchor"))
        cls.secant = staticmethod(program.fn("gs_sheet_secant"))
        cls.support = program.namespace["GS_RASTER_MAX_SIGMA"]
        cls.eigen = staticmethod(program.fn("compute_eigen"))
        cls.fades = staticmethod(program.fn("fades"))
        cls.cutoff = program.namespace["GS_RASTER_ALPHA_THRESHOLD"]

    def test_projection_wires_view_variance_before_count_and_emit(self):
        src = self.shader
        rotation = src.index("cov3d = view_rot * cov3d * transpose(view_rot);")
        assignment = "sheet_depth = gs_sheet_depth_weight(g.scale, cov3d[2][2], projection_gap, trace_px);"
        self.assertIn(assignment, src)
        depth = src.index(assignment)
        self.assertLess(rotation, depth)
        self.assertIn("projection_gap = positive_depth - min_safe_depth;", src[rotation:depth])
        self.assertIn("sheet_depth *= gs_sheet_incidence_weight(view_rot * normal, view_pos.xyz);", src[depth:])
        self.assertIn("float trace_px = (cov2d[0][0] + low_pass_filter) + (cov2d[1][1] + low_pass_filter);",
                      src[rotation:depth])
        local = src.index("float local_weight = gs_visible_sheet(", depth)
        updated = src.index("cov_proj = J * cov3d * transpose(J);", local)
        self.assertLess(updated, src.index("vec3 raw_cov = vec3(cov2d", depth))
        self.assertIn("anchor_shift, anchor_opacity, depth_slope, sheet_depth);", src[depth:])
        self.assertIn("raw_sigma, raw_min_radius, low_pass_filter", src[local:updated])
        entry = src.index("correction *= gs_sheet_entry_weight(trace_px, raw_minor, params.tiny_splat_screen_radius, low_pass);")
        self.assertLess(entry, src.index("vec3 proposal = point + gs_sheet_anchor("))
        limit = src.index("edge_weight *= gs_sheet_view_weight(screen, params.viewport_size, delta_px, low_pass);")
        self.assertIn("gs_sheet_cross_residual(point, tangent, principal, half_view / abs(focal), span, tilt);", src[:limit])
        self.assertLess(src.index("tangent.xy += span * cross_move;"), limit)
        self.assertLess(src.index("move += lateral * cross_move;"), src.index("float offset = length(move);"))
        self.assertIn("gs_sheet_secant(depth, sqrt(column.z), correction, abs(plane) / max_dot);", src)
        self.assertLess(limit, src.index("float transfer = gs_sheet_anchor(offset, edge_weight).x"))
        self.assertLess(limit, src.index("correction *= gs_sheet_local_weight("))
        self.assertIn("anchor_shift = anchor.x * tangent;", src[entry:rotation])
        light = src.index("view_pos_scene += anchor_shift;", updated)
        self.assertLess(light, src.index("gs_accumulate_directional_lights(view_pos_scene,", updated))
        self.assertLess(light, src.index("vec3 view_pos = view_pos_scene;", updated))
        self.assertIn("gs_receiver_grid(receiver_shape, world_rotation, view_pos,", src[light:])
        self.assertIn("g.opacity *= anchor_opacity;", src[depth:])
        self.assertIn("deformation.opacity *= anchor_opacity;", src[depth:])
        eigen = src.index("EigenInfo eigen = compute_eigen(cov2d, sheet_depth, viewport_size);")
        count = src.index("gs_store_binning_footprint(global_idx", eigen)
        self.assertIn("size_fade * aspect_fade * lens_fade", src[eigen:count])
        # One peak for both passes: computed before COUNT, packed by EMIT.
        peak = src.index("float base_opacity = clamp(", eigen)
        self.assertLess(peak, count)
        self.assertIn("size_fade * aspect_fade * lens_fade", src[peak:src.index(";", peak)])
        self.assertEqual(re.findall(r"\bbase_opacity\s*[-+*/]?=(?!=)", src), ["base_opacity ="])
        self.assertIn("gs_pack_projected_gaussian(payload, screen_pos, linear_depth, base_opacity,", src[count:])

    def _periodic_cell(self, size, distance, sheet=True, yaw=0):
        # Local linearization only. All neighbours share one Jacobian and
        # centre ray. This cannot predict leakage over a rotated camera image.
        # Integrate residual transmittance over one cell. This ignores streaming,
        # colour conversion, camera jitter, finite edges and pixel quantisation.
        scale = glsl.Vec((0.008, 0.12, 0.12))
        pixels_per_m = size[1] / (2 * math.tan(math.radians(37.5)) * distance)
        # First-order projection at cell centre, rotating around the vertical.
        c, s = math.cos(math.radians(yaw)), math.sin(math.radians(yaw))
        vx = ((0.12 * c) ** 2 + (0.008 * s) ** 2) * pixels_per_m ** 2 + 0.3
        vy = (0.12 * pixels_per_m) ** 2 + 0.3
        vz = (0.12 * s) ** 2 + (0.008 * c) ** 2
        depth = self.depth(scale, vz, distance - 0.06, vx + vy) if sheet else 0.0
        depth *= self.incidence(glsl.Vec((s, 0, c)), glsl.Vec((0, 0, -distance)))
        e = self.eigen(((vx, 0.0), (0.0, vy)), depth, glsl.Vec(size))
        extent = math.sqrt(2 * math.log(0.98 / self.cutoff))
        diagonal = math.hypot(*size)
        cap = min(1.0, max(320, diagonal / 2) / (e.radius0 * extent))
        sx = cap * math.hypot(e.radius0 * e.axis0.x, e.radius1 * e.axis1.x)
        sy = cap * math.hypot(e.radius0 * e.axis0.y, e.radius1 * e.axis1.y)
        fades = self.fades(e, e.radius0 * extent, diagonal / 2, extent, diagonal, (distance - 0.05) / 99.95)
        peak = 0.98 * fades.x * fades.y
        total = 0.0
        for x, y in itertools.product(range(12), repeat=2):
            transmission = 1.0
            for i, j in itertools.product(range(-3, 4), repeat=2):
                dx = pixels_per_m * (x / 12 - i) * 8 / 53 * c
                dy = pixels_per_m * (y / 12 - j) * 2.8 / 19
                alpha = peak * math.exp(-0.5 * ((dx / sx) ** 2 + (dy / sy) ** 2))
                if alpha > self.cutoff:
                    transmission *= 1.0 - alpha
            total += transmission
        return total / 144

    def test_near_and_far_sheet_across_resolutions(self):
        self.assertGreater(self._periodic_cell((960, 540), 0.3, sheet=False), 0.1)
        for size in ((640, 360), (960, 540), (1024, 768), (1280, 800), (1920, 1080), (2560, 1440), (3840, 2160)):
            for distance in (0.3, 2.0):
                with self.subTest(view=size, metres=distance):
                    self.assertLess(self._periodic_cell(size, distance), 0.02)

    def test_sheet_tilt_and_near_support(self):
        for size in ((960, 540), (1280, 800), (1920, 1080)):
            for yaw in (0, 7, 12, 15, 30):
                with self.subTest(view=size, yaw=yaw):
                    self.assertLess(self._periodic_cell(size, 0.3, yaw=yaw), 0.02)
        # Rotation increases view-depth variance, not intrinsic thickness.
        # Move the near boundary through the full tilted Gaussian support.
        depth_sigma = math.hypot(0.12 * 0.5, 0.008 * math.cos(math.radians(30)))
        support = math.sqrt(2 * math.log(1 / self.cutoff)) * depth_sigma
        for axes in itertools.permutations((0.008, 0.12, 0.15)):
            scale = glsl.Vec(axes)
            weights = [self.depth(scale, depth_sigma ** 2, support + n * depth_sigma / 100, 80000.0)
                       for n in range(-1, 102)]
            self.assertEqual(weights[:2], [0.0, 0.0])
            self.assertEqual(weights[-1], 1.0)
            self.assertTrue(all(0 <= b - a < 0.016 for a, b in zip(weights, weights[1:])))
            # The same depth variance with a thick shortest axis is a volume.
            thick = glsl.Vec([0.04 if a == 0.008 else a for a in axes])
            self.assertEqual(self.depth(thick, depth_sigma ** 2, 1.0, 80000.0), 0.0)

    @staticmethod
    def _optimistic_ray_gain(normal, vx, depth, ray_x):
        """For vertical walls all rays in a screen column meet the plane at the same depth.

        With centre P = (vx, vy, -depth) and ray R = (ray_x, ray_y, -1), the intersection
        is at t = dot(normal, P) / dot(normal, R). The exact tangent-plane offset is the
        linearized offset times t/depth. Give the model the brighter of the two evaluations,
        even keeping affine coverage where the forward ray misses. Neither wall contains
        the camera, so the signed plane distance in the denominator is nonzero.
        """
        return max(1.0, depth * (normal.x * ray_x - normal.z) / (normal.x * vx - normal.z * depth))

    def _room_view(self, walls, size, yaw, *, diagnostic=None, local=False):
        """Sample direct wall transmission across the frame, without streaming, tile loss or colour conversion.

        One Jacobian per splat, analytic Gaussian falloff, continuous sensor samples. This is a geometry
        cross-check. The GPU gate compares two quantized RGB images of the entire room.
        """
        # GS-ROOM-1 _at_wall(0.3), keeping the eye fixed as yaw turns from
        # 90 degrees towards the adjacent +Z wall. Screen y is up throughout.
        self.assertIn(diagnostic, (None, "affine", "tangent"))
        width, height = size
        f = height / (2 * math.tan(math.radians(37.5)))
        c, s = math.cos(math.radians(yaw)), math.sin(math.radians(yaw))
        diagonal = math.hypot(*size)
        view = glsl.Vec(size)
        cols, rows = 32, 18
        samples = [(width * ((i + 0.5) / cols - 0.5), height * ((j + 0.5) / rows - 0.5))
                   for i, j in itertools.product(range(cols), range(rows))]
        transmission = [1.0] * len(samples)
        for (x, y, z), axes, _, opacity, _ in walls:
            dx, dy, dz = x + 2.7, y - 1.4, z - 2.9
            vx, depth = -s * dx - c * dz, -c * dx + s * dz
            if depth < 0.05:
                continue
            px, py = f * vx / depth, f * dy / depth
            # Camera-space covariance of an axis-aligned wall splat.
            xx, yy, zz = (a * a for a in axes)
            cxx, czz, cxz = s * s * xx + c * c * zz, c * c * xx + s * s * zz, s * c * (zz - xx)
            normal = glsl.Vec((-s, 0, c) if xx < zz else (-c, 0, -s))
            floor = max(0.05, max(axes) / 2)
            safe = max(depth, floor)
            k = f / safe
            jx, jy = (max(-1e4, min(1e4, f * v / safe ** 2)) for v in (vx, dy))
            # J C J^T plus the low-pass variance, at this centre.
            a = k * k * cxx + 2 * k * jx * cxz + jx * jx * czz + 0.3
            b = k * jy * cxz + jx * jy * czz
            d = k * k * yy + jy * jy * czz + 0.3
            weight = self.depth(glsl.Vec(axes), czz, depth - floor, a + d)
            weight *= self.incidence(normal, glsl.Vec((vx, dy, -depth)))
            if local and 0 < depth - floor < (1 + self.support) * math.sqrt(czz):
                plane = normal.x * vx - normal.z * depth
                max_dot = abs(normal.z) + abs(normal.x) * width / (2 * f)
                visible = self.visible(glsl.Vec(axes), a + d, depth - floor, floor, abs(plane), min(axes), max_dot)
                visible *= self.incidence(normal, glsl.Vec((vx, dy, -depth)))
                # For these vertical walls only the horizontal frustum sides
                # contribute. The tangent in camera XY-depth is (nz, 0, nx).
                side = math.copysign(1, normal.x * plane)
                slope = width / (2 * f)
                gradient = (side * normal.z - slope * normal.x) * axes[1]
                delta = axes[1] * self.side_shift(side * vx - slope * depth, glsl.Vec((gradient, 0))).x
                # The transverse tangent of these walls is vertical. It
                # changes neither the depth nor the side selected by tilt.
                dz = normal.x * delta
                fade = self.edge(depth, depth + dz, 100, max(min(axes), depth / f), plane / depth)
                cross = self.cross_shift(dy, (depth + dz) * height / (2 * f), axes[1]) if fade > 0 else 0
                shift = (normal.z * delta, axes[1] * cross, dz)
                offset = math.hypot(delta / axes[1], cross)
                if fade > 0:
                    screen = glsl.Vec((px + width / 2, py + height / 2))
                    delta_px = glsl.Vec((f * (vx + shift[0]) / (depth + shift[2]) - px,
                                         f * (dy + shift[1]) / (depth + shift[2]) - py))
                    fade *= self.view_weight(screen, view, delta_px, 0.3)
                target = self.visible(glsl.Vec(axes), a + d, depth + shift[2] - floor, floor, abs(plane), min(axes), max_dot)
                target *= self.incidence(normal, glsl.Vec((vx, dy, -depth)))
                cleared = max(0.0, min(1.0, (depth - floor) / math.sqrt(czz) - self.support))
                transfer = self.anchor(offset, fade).x * (1 - cleared ** 2 * (3 - 2 * cleared))
                correction = max(0.0, visible - weight, transfer * (target - weight))
                clearance = min(1.0, (depth - floor) / (self.support * min(axes)))
                correction *= clearance ** 2 * (3 - 2 * clearance)
                raw_minor = math.sqrt(max(1e-8, (a + d) / 2 - math.hypot((a - d) / 2, b) - 0.3))
                correction *= self.entry(a + d, raw_minor, 0, 0.3)
                move = self.anchor(offset, correction * fade).x
                sx, sy, sz = (x + move * delta for x, delta in zip((vx, dy, depth), shift))
                shift_px = math.hypot(f * sx / sz - px, f * sy / sz - py)
                raw_sigma = math.sqrt((a + d) / 2 + math.hypot((a - d) / 2, b))
                correction *= self.local_weight(raw_sigma, min(size), shift_px, 0.3)
                if correction and fade > 0 and offset < self.support:
                    move, shrink, gain = self.anchor(offset, correction * fade).c
                    vx, dy, depth = (x + move * delta for x, delta in zip((vx, dy, depth), shift))
                    px, py = f * vx / depth, f * dy / depth
                    opacity *= gain
                    cxx, cxz, czz, yy = (v * shrink ** 2 for v in (cxx, cxz, czz, yy))
                    actual = self.visible(glsl.Vec(axes), a + d, depth - floor, floor, abs(plane), min(axes), max_dot)
                    actual *= self.incidence(normal, glsl.Vec((vx, dy, -depth)))
                    correction = max(0.0, min(correction, actual - weight))
                weight += correction
                # Rank-one contraction in 3D leaves the independent Y axis alone.
                fraction = self.secant(depth, math.sqrt(czz), correction, abs(plane) / max_dot)
                cxx -= fraction * cxz * cxz / czz
                cxz *= 1 - fraction
                czz *= 1 - fraction
                k = f / depth
                jx, jy = (max(-1e4, min(1e4, f * v / depth ** 2)) for v in (vx, dy))
                a = k * k * cxx + 2 * k * jx * cxz + jx * jx * czz + 0.3
                b = k * jy * cxz + jx * jy * czz
                d = k * k * yy + jy * jy * czz + 0.3
            if diagnostic:
                # Diagnostic only. Grant every centre full clearance and incidence,
                # keeping the shader's raw giant, roundness and precision limits.
                weight = 1.0
            e = self.eigen(((a, b), (b, d)), weight, view)
            if e.radius0 <= 0 or e.radius1 <= 0:
                continue
            extent = math.sqrt(2 * math.log(opacity / self.cutoff))
            radius = e.radius0 * extent
            reach = radius
            if diagnostic == "tangent":
                # No tile or viewport truncation. The inverse intersection depth
                # is affine in ray_x, so the endpoints bound every column.
                reach *= max(self._optimistic_ray_gain(normal, vx, depth, edge / f)
                             for edge in (-width / 2, width / 2))
            if abs(px) > width / 2 + reach or abs(py) > height / 2 + reach:
                continue
            cover = max(320, math.hypot(width / 2 + abs(px), height / 2 + abs(py)))
            cap = 1.0 if diagnostic else min(1.0, cover / radius)
            fades = self.fades(e, radius, cover, extent, diagonal, (depth - 0.05) / 99.95)
            # Default max_conic_aspect and its opacity penalty.
            minor = max(e.radius1, e.radius0 / 10)
            peak = opacity * fades.x * fades.y * (e.radius1 / minor) ** 2
            for index, (u, v) in enumerate(samples):
                du, dv = u - px, v - py
                if max(abs(du), abs(dv)) > reach:
                    continue
                scale = self._optimistic_ray_gain(normal, vx, depth, u / f) if diagnostic == "tangent" else cap
                q0 = (du * e.axis0.x + dv * e.axis0.y) / (e.radius0 * scale)
                q1 = (du * e.axis1.x + dv * e.axis1.y) / (minor * scale)
                alpha = peak * math.exp(-0.5 * (q0 * q0 + q1 * q1))
                if alpha > self.cutoff:
                    transmission[index] *= 1.0 - alpha
        half = len(samples) // 2
        return sum(transmission[:half]) / half, sum(transmission[half:]) / half

    def _room_walls(self):
        spec = importlib.util.spec_from_file_location("gs_room_1_content", ROOT / "tests/runtime/gs_room_1_content.py")
        room = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(room)
        # Reuse the generated grid including its 1/256 m quantization and finite corner.
        walls = [row for row in room.room() if row[0][0] == -room.HALF_X or row[0][2] == room.HALF_Z]
        self.assertEqual(len(walls), (53 + 40) * 19)
        self.assertTrue(all(row[4] == (1, 0, 0, 0) for row in walls))
        return walls

    @staticmethod
    def _ray_q(ray, centre, near, far):
        """Squared Mahalanobis distance, with ray and centre already divided by the three sigmas."""
        dx, dy, dz = ray
        x, y, z = centre
        t = (dx * x + dy * y + dz * z) / (dx * dx + dy * dy + dz * dz)
        t = max(near, min(far, t))
        return (t * dx - x) ** 2 + (t * dy - y) ** 2 + (t * dz - z) ** 2

    def _raw_wall_3d(self, walls, size):
        """Per-splat peak opacity along each ray, combined by transmission.

        This reference uses the generated 3D axes directly. It includes every
        centre and has no screen covariance, projection clamp or alpha cutoff.
        It estimates peak attenuation, without integrating density or producing colours.
        """
        # World-space reference at 90 + 30 degrees. Parameter t is camera
        # depth, so the ray has unit forward component, not unit length.
        yaw = math.radians(120)
        c, s = math.cos(yaw), math.sin(yaw)
        h = math.tan(math.radians(75 / 2))
        w = h * size[0] / size[1]
        groups = {}
        kept_rows = set(sorted({row[0][1] for row in walls})[::2])
        for (x, y, z), sigma, _, opacity, _ in walls:
            dx, dy, dz = x + 2.7, y - 1.4, z - 2.9
            centre = (dx / sigma[0], dy / sigma[1], dz / sigma[2])
            depth = -dx * s - dz * c
            # Deliberately wrong control: discard all centres outside the frustum.
            inside = 0.05 <= depth <= 100 and abs(dx * c - dz * s) <= w * depth and abs(dy) <= h * depth
            groups.setdefault(sigma, []).append((centre, opacity, x == -3, y in kept_rows, inside))

        def trace(u, v):
            raw = single = sparse = cropped = 1.0
            for (sx, sy, sz), group in groups.items():
                ray = ((u * c - s) / sx, v / sy, (-u * s - c) / sz)
                for centre, opacity, main, keep, inside in group:
                    q = self._ray_q(ray, centre, 0.05, 100.0)
                    remaining = 1 - opacity * math.exp(-0.5 * q)
                    raw *= remaining
                    if main:
                        single *= remaining
                    if keep:
                        sparse *= remaining
                    if inside:
                        cropped *= remaining
            return raw, single, sparse, cropped

        values = [trace(w * ((2 * i + 1) / 32 - 1), h * ((2 * j + 1) / 18 - 1))
                  for i, j in itertools.product(range(32), range(18))]
        # Include the exact room corner (-3, y, 4) between sample columns.
        seam = (-0.3 * c - 1.1 * s) / (0.3 * s - 1.1 * c)
        edges = [trace(x, y) for x in (-w, seam, w) for y in (-h, 0, h)]
        return values, edges

    def test_ray_minimum_is_clipped_to_the_visible_depth_interval(self):
        # Direction (1, 0, 1), centre (1, 0, 3), sigmas (1, 1, 2).
        # In scaled coordinates the minimum is at t = 1.4.
        ray, centre = (1, 0, 0.5), (1, 0, 1.5)
        self.assertAlmostEqual(self._ray_q(ray, centre, 0.05, 100), 0.8)
        self.assertAlmostEqual(self._ray_q(ray, centre, 2, 100), 1.25)
        self.assertAlmostEqual(self._ray_q(ray, centre, 0.05, 1), 1.0)
        self.assertAlmostEqual(self._ray_q((0, 0, 1), (0, 0, -1), 0.05, 100), 1.05 ** 2)

    def test_raw_3d_wall_and_sparse_controls_at_30_degrees(self):
        walls = self._room_walls()
        for size in ((960, 540), (1280, 800)):
            with self.subTest(view=size):
                values, edges = self._raw_wall_3d(walls, size)
                raw, single, sparse, cropped = (sum(column) / len(values) for column in zip(*values))
                projected = sum(self._room_view(walls, size, 30)) / 2
                self.assertGreater(raw, 0)
                self.assertLess(raw, 0.02)
                self.assertGreater(projected, raw)
                # Remove the adjoining wall or every other row. Both physical
                # openings must be detectable before trusting the closed fixture.
                self.assertGreater(single, 0.02)
                self.assertGreater(sparse, 0.02)
                # A cut by centre alone discards contributions from beyond the
                # screen even when the frame average hides the loss.
                self.assertGreater(cropped, raw)
                self.assertLess(max(v[0] for v in edges), 0.02)
                self.assertGreater(max(v[3] for v in edges), 0.02)

    def test_fixed_eye_reproduces_the_30_degree_gap(self):
        """Negative control for #1554: a passing periodic cell misses the leak on the near side of the image."""
        walls = self._room_walls()
        for size in ((960, 540), (1280, 800)):
            for yaw in (0, 7, 12, 15, 30):
                with self.subTest(view=size, yaw=yaw):
                    left, right = self._room_view(walls, size, yaw)
                    mean = (left + right) / 2
                    self.assertLess(left, 0.02)
                    if yaw == 30:
                        # Characterize the observed failure. Revisit this negative control
                        # with fresh GPU captures when the projection changes.
                        self.assertLess(self._periodic_cell(size, 0.3, yaw=yaw), 0.02)
                        self.assertGreater(mean, 0.02)
                    else:
                        self.assertLess(mean, 0.02)

    def test_tangent_correction_alone_does_not_close_the_near_side(self):
        # The centre ray is unchanged. For a 45-degree plane the second ray
        # meets the plane at half the depth, halving both Gaussian offsets.
        normal = glsl.Vec((-1, 0, 1))
        self.assertEqual(self._optimistic_ray_gain(normal, 0, 0.3, 0), 1.0)
        self.assertEqual(self._optimistic_ray_gain(normal, 0, 0.3, 1), 2.0)
        self.assertEqual(self._optimistic_ray_gain(normal, 0, 0.3, -1), 1.0)
        walls = self._room_walls()
        for size in ((960, 540), (1280, 800)):
            with self.subTest(view=size):
                _, baseline_right = self._room_view(walls, size, 30)
                # Give both projections identical optimistic clearance, so a
                # benefit from clearance alone cannot pass as a ray correction.
                _, affine_right = self._room_view(walls, size, 30, diagnostic="affine")
                left, right = self._room_view(walls, size, 30, diagnostic="tangent")
                self.assertLess(affine_right, baseline_right)
                self.assertLess(right, affine_right)
                self.assertLess(left, 0.02)
                self.assertGreater((left + right) / 2, 0.02)

    def test_local_sheet_preserves_the_front_and_closes_the_oblique_view(self):
        walls = self._room_walls()
        rows = set(sorted({row[0][1] for row in walls})[::2])
        sparse = [row for row in walls if row[0][1] in rows]
        for size in ((960, 540), (1280, 800)):
            self.assertEqual(self._room_view(walls, size, 0), self._room_view(walls, size, 0, local=True))
            for yaw in (7, 12, 15, 30, 35, 40, 45, 46, 50, -30):
                with self.subTest(view=size, yaw=yaw):
                    left, right = self._room_view(walls, size, yaw, local=True)
                    self.assertLess((left + right) / 2, 0.02)
            self.assertLess(sum(self._room_view(walls, size, 45, local=True)), sum(self._room_view(walls, size, 45)))
            for yaw in (30, 35, 45, 46, 50, -30):
                with self.subTest(sparse=size, yaw=yaw):
                    self.assertGreater(sum(self._room_view(sparse, size, yaw, local=True)) / 2, 0.02)

    def test_negative_yaw_near_half_contribution(self):
        # The two-wall model omits the -Z wall and the floor. At these
        # angles the right half looks beyond the model. The left half sees
        # the near wall. Its contribution alone used to exceed the budget
        # for the entire frame. This is a necessary condition only.
        walls = self._room_walls()
        rows = set(sorted({row[0][1] for row in walls})[::2])
        sparse = [row for row in walls if row[0][1] in rows]
        for size in ((960, 540), (1280, 800)):
            for yaw in (-40, -45, -46, -50):
                with self.subTest(view=size, yaw=yaw):
                    left, _ = self._room_view(walls, size, yaw, local=True)
                    sparse_left, _ = self._room_view(sparse, size, yaw, local=True)
                    self.assertLess(left / 2, 0.02)
                    self.assertGreater(sparse_left / 2, 0.02)

    def test_sheet_secant_is_bounded_by_receding_and_centre_derivatives(self):
        depth, sigma = 0.30, 0.06
        reach = self.support * sigma
        for correction in (0, 0.5, 1):
            receding = correction * (1 - (depth / (depth + 0.5 * reach)) ** 2)
            fractions = [self.secant(depth, sigma, correction, depth - reach * step / 10)
                         for step in range(-1, 12)]
            self.assertAlmostEqual(fractions[0], receding)
            self.assertAlmostEqual(fractions[1], receding)
            self.assertAlmostEqual(fractions[6], correction * (1 - (depth / (depth + 0.25 * reach)) ** 2))
            self.assertAlmostEqual(fractions[-1], 0)
            self.assertTrue(all(0 <= b <= a < 1 for a, b in zip(fractions, fractions[1:])))

    def test_centre_stays_fixed_when_both_transverse_edges_clip_equally(self):
        for span in (-0.12, 0, 0.12):
            self.assertEqual(self.cross_shift(0, 0.03, span), 0)
            for x in (0.01, 0.03, 0.09, 0.15, 0.4):
                shift = self.cross_shift(x, 0.03, span)
                self.assertAlmostEqual(shift, -self.cross_shift(-x, 0.03, span))
                self.assertAlmostEqual(shift, -self.cross_shift(x, 0.03, -span))
                self.assertTrue(-x <= shift * span <= 0)
        self.assertAlmostEqual(self.cross_shift(0.3, 0.3, 0.12), -0.25)
        self.assertEqual(self.cross_shift(0.1, 0.3, 0.12), 0)

    def test_local_sheet_entry_does_not_jump_at_trace_or_minor_radius(self):
        # Centre on the right edge, n=(-.5, 0, sqrt(.75)), T=(sqrt(.75), 0, .5).
        # The visible slab clears near=.05 although the full support does not.
        depth, nz = 0.055, math.sqrt(0.75)
        slope = math.tan(math.radians(37.5)) * 16 / 9
        f = 480 / slope
        threshold = 8 * 16 / self.support
        for thin, tangent, tiny in ((0.0002, 0.0035, 0), (0.00001, 0.0054, 0), (0.00001, 0.0054, 3)):
            with self.subTest(tangent=tangent, tiny=tiny):
                gradient = (nz + 0.5 * slope) * tangent
                sx = f / depth * math.hypot(gradient, (nz * slope - 0.5) * thin)
                # Vary only the vertical scale. Include the 0.3 px² dilation
                # on each axis in the trace, never in the raw minor radius.
                sy = math.sqrt(threshold ** 2 - sx ** 2 - 0.6) if sx < threshold else max(1, tiny)
                offset = -self.side_shift(0, glsl.Vec((gradient, 0))).x
                self.assertAlmostEqual(offset, 0.25)
                dz = 0.5 * tangent * offset
                fade = self.edge(depth, depth + dz, 100, max(thin, depth / f), -nz - 0.5 * slope)
                self.assertEqual(fade, 1.0)

                def shift_px(weight):
                    move = self.anchor(offset, weight * fade).x
                    return 480 - f * (depth * slope - nz * tangent * offset * move) / (depth + dz * move)

                self.assertGreater(shift_px(1), 8)  # Previous hard switch.
                for delta in (-1e-4, 0, 1e-4):
                    minor = sy + delta
                    trace = sx ** 2 + minor ** 2 + 0.6
                    weight = self.entry(trace, minor, tiny, 0.3)
                    self.assertLess(abs(shift_px(weight)), 1e-6)
                    if delta > 0:
                        scale = glsl.Vec((thin, minor * depth / f, tangent))
                        facing = nz + 0.5 * slope
                        self.assertEqual(self.visible(scale, trace, depth - 0.05, 0.05,
                                                      depth * facing, thin, facing), 1.0)
                        self.assertGreater(weight, 0)
                self.assertEqual(self.entry(sx ** 2 + 40 ** 2 + 0.6, min(sx, 40), tiny, 0.3), 1)
        for delta in (-1e-4, 0, 1e-4):
            self.assertLess(self.entry((10000 + delta) ** 2, 40, 0, 0.3), 1e-8)

    def test_primary_anisotropic_shift_can_already_clear_both_sides(self):
        # N=(-.5, 0, sqrt(.75)), 10:1 tangent scales. At the primary
        # proposal the transverse one-sigma core fits entirely on screen.
        f = 270 / math.tan(math.radians(37.5))
        rx, ry, depth = 480 / f, 270 / f, 0.175
        u = glsl.Vec((0.612372, 0.707107, 0.353553)) * 0.20
        v = glsl.Vec((-0.612372, 0.707107, -0.353553)) * 0.02
        move = self.side_shift(0.20, glsl.Vec((u.x + rx * u.z, v.x + rx * v.z)))
        tangent = u * move.x + v * move.y
        lateral = glsl.Vec((v.z, -u.z)) / math.hypot(u.z, v.z)
        span = u * lateral.x + v * lateral.y
        self.assertAlmostEqual(math.hypot(*move.c), 0.91106, delta=1e-5)
        self.assertAlmostEqual(tangent.z, -0.06474, delta=1e-5)
        self.assertAlmostEqual(0.10 + tangent.y + ry * tangent.z, -0.07660, delta=1e-5)
        # Re-evaluating the original Y overshoot loses the entire anchor.
        old = self.cross_shift(ry * depth + 0.10, ry * depth, span.y)
        old_offset = math.hypot(*(move + lateral * old).c)
        self.assertGreater(old_offset, self.support)
        self.assertEqual(self.anchor(old_offset, 1).x, 0)
        # Updating only the centre or only the extent still clips the core.
        self.assertNotEqual(self.cross_shift(ry * depth + 0.10 + tangent.y, ry * depth, span.y), 0)
        self.assertNotEqual(self.cross_shift(ry * depth + 0.10, ry * (depth - tangent.z), span.y), 0)
        for cy in (0, -0.25):
            principal = glsl.Vec((0, cy))
            point = glsl.Vec((rx * depth + 0.20, (ry + cy) * depth + 0.10, -depth))
            cross = self.cross_residual(point, tangent, principal, glsl.Vec((rx, ry)),
                                        glsl.Vec((span.x, span.y)), glsl.Vec((1, 0)))
            self.assertEqual(cross, 0)
            offset = math.hypot(*(move + lateral * cross).c)
            self.assertEqual(self.anchor(offset, 1).x, 1)

        # Put the proposal exactly on the upper edge of an off-axis view.
        # The mean overflow is a quarter sigma. Ignoring the principal
        # point would put the same proposal more than two sigmas outside.
        cy = 0.25
        edge_y = (ry + cy) * (depth - tangent.z)
        point = glsl.Vec((rx * depth + 0.20, edge_y - tangent.y, -depth))
        args = (glsl.Vec((rx, ry)), glsl.Vec((span.x, span.y)), glsl.Vec((1, 0)))
        self.assertAlmostEqual(self.cross_residual(point, tangent, glsl.Vec((0, cy)), *args), 0.25)
        self.assertGreater(self.cross_residual(point, tangent, glsl.Vec((0, 0)), *args), 2)

    def test_anisotropic_corner_shift_cannot_exit_a_second_side(self):
        # N=(-.6,-.2,sqrt(.6)), with a long U axis nearly parallel to
        # the screen. The unconstrained shift improves X but violates Y.
        view = glsl.Vec((960, 540))
        f = 270 / math.tan(math.radians(37.5))
        rx, ry, depth = 480 / f, 270 / f, 0.175
        u = glsl.Vec((0.316228, -0.948683, 0)) * 0.20
        v = glsl.Vec((0.734847, 0.244949, 0.632456)) * 0.04
        dx = self.side_shift(0, glsl.Vec((u.x + rx * u.z, v.x + rx * v.z)))
        dy = self.side_shift(0, glsl.Vec((u.y + ry * u.z, v.y + ry * v.z)))
        move = dx * 0.9 + dy * 0.1
        tangent = u * move.x + v * move.y
        tx = f * (tangent.x + rx * tangent.z) / (depth - tangent.z)
        ty = f * (tangent.y + ry * tangent.z) / (depth - tangent.z)
        self.assertAlmostEqual(tx, -37.14, delta=0.01)
        self.assertAlmostEqual(ty, 40.38, delta=0.01)
        # Here U is the tangent of constant depth. The secondary move
        # may change both pixel coordinates but must preserve depth and
        # count against the same support and peak-opacity bounds.
        cross = self.cross_residual(glsl.Vec((rx * depth, ry * depth, -depth)), tangent,
                                    glsl.Vec((0, 0)), glsl.Vec((rx, ry)), glsl.Vec((u.x, u.y)), glsl.Vec((0.9, 0.1)))
        adjusted = tangent + u * cross
        self.assertEqual(tangent.z, adjusted.z)
        self.assertLess(adjusted.x + rx * adjusted.z, 0)
        self.assertLess(adjusted.y + ry * adjusted.z, 0)
        offset = math.hypot(move.x + cross, move.y)
        advance, shrink, gain = self.anchor(offset, 1).c
        self.assertAlmostEqual(advance * offset + shrink * self.support, self.support)
        self.assertAlmostEqual(gain, math.exp(-0.5 * (advance * offset) ** 2))
        raw = f * 0.20 / depth  # U alone exceeds half the viewport height.
        self.assertEqual(self.local_weight(raw, 540, math.hypot(tx, ty), 0.3), 1)
        for sx, sy in itertools.product((-1, 1), repeat=2):
            screen = glsl.Vec((480 + sx * 480, 270 + sy * 270))
            rejected = self.view_weight(screen, view, glsl.Vec((sx * tx, sy * ty)), 0.3)
            self.assertEqual(rejected, 0)
            self.assertEqual(self.local_weight(raw, 540, rejected * math.hypot(tx, ty), 0.3), 0)
            self.assertEqual(self.view_weight(screen, view, glsl.Vec((sx * tx, -sy * ty)), 0.3), 1)
        # With one side already crossed, moving inwards is fine, even if
        # still outside. Approach the other side from either direction.
        screen = glsl.Vec((990, 530))
        self.assertEqual(self.view_weight(screen, view, glsl.Vec((-5, 5)), 0.3), 1)
        self.assertEqual(self.view_weight(screen, view, glsl.Vec((5, 5)), 0.3), 0)
        for delta in (-1e-5, 0, 1e-5):
            self.assertLess(self.view_weight(screen, view, glsl.Vec((-5, 10 + delta)), 0.3), 1e-8)
            self.assertLess(self.view_weight(screen, view, glsl.Vec((delta, 5)), 0.3), 1e-8)

    def test_frustum_side_shift_blends_across_the_clipped_core(self):
        # Distance and gradient are in metres. The shift is in tangent
        # sigma units, normal to the side plane in that coordinate system.
        gradient = glsl.Vec((0.3, 0.4))
        for d, overflow in ((-2, 0), (-1, 0), (-0.5, 0.0625), (0, 0.25), (1, 1), (2, 2)):
            shift = self.side_shift(0.5 * d, gradient)
            self.assertAlmostEqual(shift.x, -0.6 * overflow)
            self.assertAlmostEqual(shift.y, -0.8 * overflow)
        self.assertEqual(self.side_shift(1, glsl.Vec((0, 0))).c, glsl.Vec((0, 0)).c)
        for d, slope in ((-1, 0), (0, 0.5), (1, 1)):
            for step in (1e-5, -1e-5):
                centre = self.side_shift(0.5 * d, gradient)
                shifted = self.side_shift(0.5 * (d + step), gradient)
                self.assertAlmostEqual((shifted.x - centre.x) / step, -0.6 * slope, delta=1e-5)
                self.assertAlmostEqual((shifted.y - centre.y) / step, -0.8 * slope, delta=1e-5)
        for d in (self.support - 1e-5, self.support, self.support + 1e-5, 12):
            offset = math.hypot(*self.side_shift(0.5 * d, gradient).c)
            self.assertLess(self.anchor(offset, 1).x * offset, 1e-8)

    def test_local_sheet_support_and_anchor(self):
        axes = glsl.Vec((0.008, 0.12, 0.12))
        self.assertEqual(self.visible(axes, 80000, 0.18, 0.06, 0.3, 0.008, 1.5), 1.0)
        self.assertEqual(self.visible(axes, 80000, 0.18, 0.06, 0.1, 0.008, 1.5), 0.0)
        self.assertEqual(self.visible(axes, 80000, 0.04, 0.06, 0.3, 0.008, 1.5), 0.0)
        self.assertEqual(self.visible(glsl.Vec((0.08, 0.12, 0.12)), 80000, 1, 0.06, 1, 0.08, 1), 0.0)
        for offset in (0, 0.25, 1.0, 1.5, 2.0, self.support):
            for correction in (0.0, 0.5, 1.0):
                move, shrink, gain = self.anchor(offset, correction).c
                self.assertTrue(0 <= move <= 1 and 0 < shrink <= 1)
                self.assertAlmostEqual(move * offset + shrink * self.support, self.support)
                self.assertAlmostEqual(gain, math.exp(-0.5 * (move * offset) ** 2))
                self.assertTrue(0 <= self.secant(0.24, 0.06, correction, 0.24) < 1)

    def test_local_anchor_has_no_lateral_jump_at_equal_depth(self):
        # Only the top edge clips. A 116 mm offset survives at equal depth.
        # Check both signs and the exactly vertical plane with FP32 inputs.
        edge_y = math.tan(math.radians(37.5))
        for ny in (-1e-5, 0.0, 1e-5):
            nz = _f32(math.sqrt(0.75))
            plane = _f32(-0.5 * 0.12 + ny * 0.30 - nz * 0.24)
            facing = _f32(-0.5 * 0.5 + ny * edge_y - nz)
            edge_depth = _f32(plane / facing)
            offset = math.hypot(edge_y * edge_depth - 0.30, edge_depth - 0.24, edge_depth * 0.5 - 0.12)
            self.assertGreater(offset, 0.11)
            fade = self.edge(_f32(0.24), edge_depth, 100, 0.008, facing)
            move, shrink, gain = self.anchor(offset / 0.12, fade).c
            self.assertLess(move * offset, 1e-6)
            self.assertAlmostEqual(shrink, 1.0, delta=1e-6)
            self.assertAlmostEqual(gain, 1.0, delta=1e-6)
        for delta in (-1e-7, 0.0, 1e-7):
            self.assertLess(self.edge(0.24, 0.24 + delta, 1, 0.008, 1), 1e-8)
            self.assertLess(self.edge(0.24, 1.0 + delta, 1, 0.008, 1), 1e-8)
            self.assertLess(self.anchor(self.support + delta, 1).x, 1e-8)
        self.assertEqual(self.edge(0.24, 0.3, 1, 0.008, -1), 1.0)
        self.assertEqual(self.edge(0.24, 0.3, 1, 0.008, 1e-6), 0.0)

    def test_local_contraction_cannot_rescue_an_unshifted_giant(self):
        # P=(.245, 0, -.235), normal=(-.5, 0, sqrt(.75)), 17 cm tangent.
        # The tangent alone projects to more than half the viewport height.
        f = 540 / (2 * math.tan(math.radians(37.5)))
        sigma = 0.17 * f / 0.235 * (math.sqrt(0.75) + 0.5 * 0.245 / 0.235)
        self.assertGreater(sigma, 270)
        self.assertEqual(self.local_weight(sigma, 540, 0, 0.3), 0.0)
        self.assertLess(self.local_weight(sigma, 540, 1e-5, 0.3), 1e-8)
        self.assertEqual(self.local_weight(140, 540, 0, 0.3), 1.0)
        self.assertEqual(self.local_weight(sigma, 540, 10, 0.3), 1.0)

    def test_grazing_on_the_actual_camera_ray(self):
        # Even with ample near clearance, turning edge-on must restore the
        # volume guards. A tilted normal can be grazing only off-centre.
        normal = glsl.Vec((1, 0, 1))
        self.assertEqual(self.incidence(normal, glsl.Vec((0, 0, -2))), 1.0)
        self.assertEqual(self.incidence(normal, glsl.Vec((2, 0, -2))), 0.0)
        self.assertEqual(self.incidence(normal, glsl.Vec((1.5, 0, -2))), 0.0)
        self.assertTrue(0 < self.incidence(normal, glsl.Vec((1, 0, -2))) < 1)
        self.assertEqual(self.incidence(normal, glsl.Vec((-2, 0, -2))), 1.0)

    def test_volumes_grazing_sheets_and_lens_guards(self):
        view = glsl.Vec((960.0, 540.0))
        flat = glsl.Vec((0.12, 0.008, 0.12))
        self.assertEqual(self.depth(flat, 0.008 ** 2, 0.24, 40000.0), 1.0)
        self.assertEqual(self.depth(flat, 0.008 ** 2, 0.0, 40000.0), 0.0)
        self.assertEqual(self.depth(flat, 0.008 ** 2, 0.24, 10.0), 0.0)
        # World-space thickness alone is not enough: turn the same sheet edge-on.
        for scale, z, gap in ((flat, 0.12, 0.24), (flat, 0.008, 0.04),
                              (glsl.Vec((0.01, 0.01, 0.01)), 0.01, 0.24)):
            weight = self.depth(scale, z ** 2, gap, 80000.0)
            self.assertEqual(weight, 0.0)
            e = self.eigen(((40000.0, 0.0), (0.0, 40000.0)), weight, view)
            self.assertEqual((e.radius0, e.radius1, e.sheet_weight), (100.0, 100.0, 0.0))
            fades = self.fades(e, 330.0, 550.0, 3.3, 1100.0, 0.002)
            self.assertLess(fades.x, 0.95)
            self.assertLess(fades.y, 0.9)
        # A giant projection, an extreme aspect and an old near-lens reject.
        for sx, sy, size in ((270, 270, view), (200, 30, view), (110, 110, glsl.Vec((480, 270)))):
            e = self.eigen(((sx * sx, 0.0), (0.0, sy * sy)), 1.0, size)
            self.assertEqual((e.radius0, e.sheet_weight), (100.0, 0.0))
        self.assertLessEqual(self.fades(e, 330.0, 320.0, 3.3, 550.0, 0.002).y, 0.02)
        self.assertEqual(self.eigen(((1e9, 0), (0, 1e9)), 1.0, view).radius0, 0.0)
        high_res = self.eigen(((1e6, 0), (0, 1e6)), 1.0, glsl.Vec((7680, 4320)))
        self.assertLessEqual(max(high_res.radius0, high_res.radius1), 512.0)

    def test_depth_transition_and_vertical_major_axis(self):
        view = glsl.Vec((1920.0, 1080.0))
        weights = [self.depth(glsl.Vec((0.12, 0.12, 0.008)), 0.008 ** 2, i / 1000, 40000.0) for i in range(64, 129)]
        self.assertEqual((weights[0], weights[-1]), (0.0, 1.0))
        self.assertTrue(all(0 <= b - a < 0.05 for a, b in zip(weights, weights[1:])))
        radii = [self.eigen(((40000.0, 0.0), (0.0, 40000.0)), w, view).radius0 for w in weights]
        self.assertEqual((radii[0], radii[-1]), (100.0, 200.0))
        self.assertTrue(all(0 <= b - a < 7.5 for a, b in zip(radii, radii[1:])))
        e = self.eigen(((120.0 ** 2, 0.0), (0.0, 160.0 ** 2)), 1.0, view)
        self.assertEqual((e.radius0, abs(e.axis0.y), e.radius1), (160.0, 1.0, 120.0))

    def test_capped_vertical_conic_is_continuous_across_zero_weight(self):
        # Reconstruct the capped covariance as tile_binning does. A wrong
        # eigenvector can exchange the two screen widths without changing radii.
        view = glsl.Vec((1920.0, 1080.0))
        scale = glsl.Vec((0.12, 0.12, 0.008))
        weights = [self.depth(scale, 0.008 ** 2, gap, 29200.0) for gap in (0.0635, 0.064, 0.0645)]
        self.assertEqual(weights[:2], [0.0, 0.0])
        self.assertTrue(0 < weights[-1] < 0.002)
        for cross in (0.0, -0.0001, 0.0001):
            for weight in weights:
                with self.subTest(cross=cross, depth=weight):
                    e = self.eigen(((3600.0, cross), (cross, 25600.0)), weight, view)
                    sx = math.hypot(e.radius0 * e.axis0.x, e.radius1 * e.axis1.x)
                    sy = math.hypot(e.radius0 * e.axis0.y, e.radius1 * e.axis1.y)
                    self.assertAlmostEqual(sx, 60.0, delta=0.001)
                    self.assertAlmostEqual(sy, 100.0, delta=0.16)
                    xy = e.radius0 ** 2 * e.axis0.x * e.axis0.y + e.radius1 ** 2 * e.axis1.x * e.axis1.y
                    expected = cross * (e.radius0 ** 2 - e.radius1 ** 2) / math.hypot(22000, 2 * cross)
                    self.assertAlmostEqual(xy, expected, delta=1e-9)

    def test_tile_membership_uses_the_cross_term_the_raster_reads(self):
        src = self.shader
        start = src.index("// Pass 1: count overlaps")
        store = src.index("gs_store_binning_footprint(global_idx, screen_pos, conic,", start)
        # Both passes walk the tiles in one function (#2011), which tests the conic it is handed.
        self.assertIn("gs_walk_tiles(screen_pos, conic,", src[store:])
        walk = src[src.index("uint gs_walk_tiles(vec2 center, vec3 conic,"):src.index("void main() {")]
        self.assertIn("gs_tile_intersects_projected_ellipse(center, conic,", walk)
        self.assertEqual(src.count("gs_tile_intersects_projected_ellipse("), 2)  # its definition and that walk
        load = src.index("gs_load_binning_footprint(global_idx, fp_center, fp_conic,", store)
        pack = src.index("gs_pack_projected_gaussian(payload,", load)
        self.assertIn("conic = fp_conic;", src[load:pack])
        self.assertIn("gs_walk_tiles(fp_center, fp_conic,", src[pack:])
        code = TILE_PROJECTION_COMMON.read_text(encoding="utf-8") + "\n"
        code += src[src.index("float gs_conic_quadratic("):src.index("// Debug counter macros")]
        # The range and the contour (#2058) are built from the rounded conic and do not change it again.
        support = src.index("float raster_q = gs_support_q(", start)
        self.assertIn("gs_support_extent(conic, raster_q)", src[support:store])
        self.assertNotRegex(src[support:store], r"\bconic(\.\w+)?\s*=[^=]")
        code += "vec3 count_conic(vec3 conic) {\n" + src[start:support] + "return conic; }"
        # A 512 px major sigma at 45 degrees. The FP32 ellipse misses tile
        # (200,125) but nearest-half rounding brings the first pixel inside.
        raw = glsl.Vec([_f32(v * 2 ** -24) for v in (127.6, -63.6, 127.6)])
        centre = glsl.Vec([1994.0, 794.0])
        sigma2 = 2 * math.log(1 / self.cutoff)
        for layout, defines, _ in PAYLOAD_LAYOUTS:
            for mode in ("rte", "rtz"):
                with self.subTest(layout=layout, rounding=mode):
                    program = glsl.GlslProgram(code, dict(defines, TILE_SIZE="16"), half_rounding=mode)
                    payload = program.struct("ProjectedGaussian")()
                    v2, v3 = program.namespace["vec2"], program.namespace["vec3"]
                    program.fn("gs_pack_projected_gaussian")(payload, centre, 0.3, 1.0, v3(1), v3(0, 0, 1),
                                                              raw, glsl.U32(42), v2(0))
                    raster = program.fn("gs_unpack_projected_gaussian")(payload, None, None, None, None, None, None)[5]
                    pixel = program.fn("gs_conic_quadratic")(v2(1206.5), raster)
                    intersects = program.fn("gs_tile_intersects_projected_ellipse")
                    self.assertFalse(intersects(centre, raw, sigma2, 200, 125))
                    self.assertEqual(pixel < sigma2, layout == "packed" and mode == "rte")
                    counted = program.fn("count_conic")(raw)
                    self.assertEqual(intersects(centre, counted, sigma2, 200, 125), pixel < sigma2)
                    self.assertEqual(counted.c, raster.c)


class LargeSplatListNumerics(unittest.TestCase):
    """#2011: the shader's own list functions, run by interleaved threads that take turns at every atomic."""

    @classmethod
    def setUpClass(cls):
        source = (SHADERS_DIR / "tile_binning.glsl").read_text(encoding="utf-8")
        start = source.index("uvec2 gs_large_splat_grid(")
        code = source[start:source.index("\n}\n", source.index("bool gs_list_large_splat(", start)) + 3]
        code = re.sub(r"(atomic\w+)\(large_splats\.(\w+)(?:\[0\])?, ", r"\1_\2(", code)
        cls.code = code + "#endif\n"
        cls.defines = dict(re.findall(r"^#define (GS_LARGE_SPLAT_\w+) (.+?)(?: //.*)?$", source, re.M))

    def _run(self, boxes, entry_capacity, block_capacity, seed, code=None):
        """boxes: (min x, min y, max x, max y). Returns the list and every splat's (listed, entry)."""
        program = glsl.GlslProgram(code or self.code, self.defines | {"GS_TILE_GLOBAL_SORT_COUNT_PASS": "1"})
        u32, ivec2 = glsl.U32, program.namespace["ivec2"]
        # Exactly as long as its capacity, as the host creates it: any access beyond it raises.
        large = SimpleNamespace(groups=[u32(0), u32(1), u32(1)], used=u32(0), entry_count=u32(0), block_count=u32(0),
                entry_capacity=u32(entry_capacity), block_capacity=u32(block_capacity),
                entries=[SimpleNamespace(block_start=u32(0), footprint=[u32(0)] * 9) for _ in range(entry_capacity)])
        turns = [threading.Semaphore(0) for _ in boxes]
        waiting, back = {}, threading.Semaphore(0)
        local = threading.local()

        def turn():
            waiting[local.index] = True
            back.release()
            turns[local.index].acquire()

        def add(name):
            def atomic(value):
                turn()
                old = getattr(large, name)
                setattr(large, name, old + value)
                return old
            return atomic

        def highest(value):
            turn()
            large.groups[0] = max(large.groups[0], value)

        program.namespace.update(large_splats=large, atomicMax_groups=highest, gl_WorkGroupSize=program.namespace["uvec3"](256, 1, 1),
                projection_buffer=SimpleNamespace(projected_gaussians=[SimpleNamespace(data=[u32(i)] * 9) for i in range(len(boxes))]),
                **{"atomicAdd_" + name: add(name) for name in ("entry_count", "block_count", "used")})
        listed = [None] * len(boxes)

        def invocation(index):
            local.index = index
            turn()
            x0, y0, x1, y1 = boxes[index]
            try:
                listed[index] = program.fn("gs_list_large_splat")(u32(index), u32(0), u32(0), ivec2(x0, y0), ivec2(x1, y1), u32(0))
            except Exception as error:  # reported by the assertions; the other threads must go on
                listed[index] = error
            back.release()

        threads = [threading.Thread(target=invocation, args=(i,), daemon=True) for i in range(len(boxes))]
        for thread in threads:
            thread.start()
        for _ in threads:
            back.acquire()
        order = random.Random(seed)
        while waiting:
            index = order.choice(sorted(waiting))
            del waiting[index]
            turns[index].release()
            back.acquire()
        return program, large, listed

    def _problems(self, boxes, entry_capacity, block_capacity, seed, code=None):
        """What is wrong with the list: gaps, lost or doubled tiles, entries the search misses."""
        program, large, listed = self._run(boxes, entry_capacity, block_capacity, seed, code)
        failed = [x for x in listed if not isinstance(x, tuple)]
        if failed:
            return [repr(failed[0])], listed
        bits = int(self.defines["GS_LARGE_SPLAT_BLOCK_BITS"])
        count, blocks = int(large.used) >> bits, int(large.used) & ((1 << bits) - 1)
        inside = {int(entry): i for i, (ok, entry) in enumerate(listed) if ok}
        problems = []
        if sorted(inside) != list(range(count)) or count > entry_capacity or blocks > block_capacity:
            return [f"entries {sorted(inside)} of {count}, blocks {blocks}"], listed
        if int(large.groups[0]) != (blocks + 255) // 256:
            problems.append("groups")
        seen = {i: [] for i in inside.values()}
        for block in range(blocks):
            entry = int(program.fn("gs_find_large_splat")(glsl.U32(block), glsl.U32(count)))
            splat = inside[entry]
            x0, y0, x1, y1 = boxes[splat]
            grid = program.fn("gs_large_splat_grid")(program.namespace["ivec2"](x0, y0), program.namespace["ivec2"](x1, y1))
            at = block - int(large.entries[entry].block_start)
            if int(large.entries[entry].global_idx) != splat or not 0 <= at < int(grid.x) * int(grid.y):
                return problems + [f"block {block} went to entry {entry}"], listed
            left, top = x0 + at % int(grid.x) * 8, y0 + at // int(grid.x) * 8
            seen[splat] += [(x, y) for y in range(top, min(top + 7, y1) + 1) for x in range(left, min(left + 7, x1) + 1)]
        for splat, tiles in seen.items():
            x0, y0, x1, y1 = boxes[splat]
            if sorted(tiles) != [(x, y) for x in range(x0, x1 + 1) for y in range(y0, y1 + 1)]:
                problems.append(f"tiles of splat {splat}")
        return problems, listed

    def test_every_tile_of_a_listed_splat_has_one_block_in_any_order(self):
        order = random.Random(2011)
        boxes = [(x, y, x + order.randrange(9, 60), y + order.randrange(9, 60)) for x, y in ((order.randrange(40), order.randrange(40)) for _ in range(24))]
        for seed in range(6):
            for entries, blocks in ((4096, 262144), (5, 262144), (4096, 90), (0, 262144)):
                with self.subTest(seed=seed, entries=entries, blocks=blocks):
                    problems, listed = self._problems(boxes, entries, blocks, seed)
                    self.assertEqual(problems, [])
                    count = sum(ok for ok, _ in listed)
                    large = sum((x1 - x0 + 1) * (y1 - y0 + 1) > 256 for x0, y0, x1, y1 in boxes)
                    self.assertGreater(large, 5)
                    if (entries, blocks) == (4096, 262144):
                        self.assertEqual(count, large)
                    elif entries == 5:
                        self.assertEqual(count, 5)
                    else:
                        self.assertLess(count, large)

    def test_an_8k_screen_full_of_splats_cannot_run_the_counter_over(self):
        # 480 x 270 tiles are 2,040 blocks a splat. 128 fit into 262,144 blocks; 300 would need more than the 19 bits hold.
        screen = (0, 0, 479, 269)
        _, large, listed = self._run([screen] * 300, 4096, 262144, 1)
        self.assertEqual(sum(ok for ok, _ in listed), 128)
        self.assertEqual(int(large.used), (128 << 19) + 128 * 2040)
        self.assertEqual(int(large.groups[0]), 1020)

    def test_a_list_without_entries_is_never_written(self):
        # A grid of 256 tiles or fewer has the header alone. Not even a splat over all tiles of an 8K screen may reach an entry.
        boxes = [(0, 0, 479, 269)] * 8 + [(0, 0, 15, 15), (0, 0, 16, 15)]
        problems, listed = self._problems(boxes, 0, 262144, 1)
        self.assertEqual((problems, [ok for ok, _ in listed]), ([], [False] * 10))
        _, large, _ = self._run(boxes, 0, 262144, 1)
        self.assertEqual([int(x) for x in (large.groups[0], large.used, large.entry_count, large.block_count)], [0] * 4)
        check = "if (large_splats.entry_count >= entry_capacity || "
        for code in (self.code.replace(check, "if (").replace("if (atomicAdd_entry_count(1u) >= entry_capacity) {", "if (false) {"),
                     self.code.replace("min(large_splats.entry_capacity, uint(GS_LARGE_SPLAT_ENTRIES))", "uint(GS_LARGE_SPLAT_ENTRIES)")):
            self.assertNotEqual(code, self.code)
            self.assertIn("IndexError", self._problems(boxes, 0, 262144, 1, code)[0][0])

    def test_emit_writes_only_entries_the_list_has(self):
        source = (SHADERS_DIR / "tile_binning.glsl").read_text(encoding="utf-8")
        start = source.index("        uint entry = count_decision - GS_BINNING_LARGE_SPLAT;")
        body = source[start:source.index("    } else {", start)]
        guard = "if (entry < large_splats.entry_capacity) {"
        self.assertEqual(body.count(guard), 1)

        def emit(code, capacity, decision):
            program = glsl.GlslProgram("void emit_entry(uint count_decision, float linear_depth, uint sort_tie, uint level_slot) {\n" + code + "}\n",
                    self.defines | {"GS_BINNING_LARGE_SPLAT": "3u"})
            u32 = glsl.U32
            entries = [SimpleNamespace(block_start=u32(7), sort_tie=u32(0)) for _ in range(capacity)]
            program.namespace["large_splats"] = SimpleNamespace(entry_capacity=u32(capacity), entries=entries)
            program.fn("emit_entry")(u32(decision), 1.5, u32(42), u32(1))
            return [i for i, entry in enumerate(entries) if int(entry.sort_tie) == 42 and int(entry.block_start) == 0x80000007]

        self.assertEqual([emit(body, 4, 3 + i) for i in range(5)], [[0], [1], [2], [3], []])
        for decision in (3, 4, 4098, 0xFFFFFFFF):
            self.assertEqual(emit(body, 0, decision), [])
        with self.assertRaises(IndexError):
            emit(body.replace(guard, "if (true) {"), 0, 3)

    def _missed(self, code):
        """Blocks of a full list, written by EMIT, that the search gives to the wrong entry: the first and last of every 5th."""
        program = glsl.GlslProgram(code, self.defines | {"GS_TILE_GLOBAL_SORT_COUNT_PASS": "1"})
        cells, emitted = int(self.defines["GS_LARGE_SPLAT_ENTRIES"]), int(self.defines["GS_LARGE_SPLAT_EMITTED"].rstrip("u"), 16)
        order = random.Random(4096)
        starts = [0]
        for _ in range(cells):
            starts.append(starts[-1] + order.randrange(1, 64))
        program.namespace["large_splats"] = SimpleNamespace(entries=[SimpleNamespace(block_start=glsl.U32(x | emitted)) for x in starts[:-1]])
        find = program.fn("gs_find_large_splat")
        return [(entry, block) for entry in sorted({*range(0, cells, 5), cells - 1}) for block in (starts[entry], starts[entry + 1] - 1)
                if int(find(glsl.U32(block), glsl.U32(cells))) != entry]

    def test_the_search_finds_every_entry_of_a_full_list(self):
        self.assertEqual(self._missed(self.code), [])
        for right, wrong in (("i < 13u", "i < 11u"), (".block_start & GS_LARGE_SPLAT_BLOCK_MASK) <= block", ".block_start) <= block")):
            with self.subTest(wrong=wrong):
                self.assertEqual(self.code.count(right), 1)
                self.assertNotEqual(self._missed(self.code.replace(right, wrong)), [])

    def test_entry_and_first_block_from_two_counters_would_be_caught(self):
        broken = self.code.replace("    if (atomicAdd_entry_count(1u) >= entry_capacity) {", "    uint ticket = atomicAdd_entry_count(1u);\n    if (ticket >= entry_capacity) {")
        broken = broken.replace("    entry = slot >> GS_LARGE_SPLAT_BLOCK_BITS;", "    entry = ticket;")
        self.assertEqual(broken.count("ticket"), 3)
        boxes = [(0, 0, 19 + 3 * i, 29) for i in range(12)]
        problems = [p for seed in range(6) for p in self._problems(boxes, 4096, 262144, seed, broken)[0]]
        self.assertTrue(any(re.match(r"block \d+ went to entry", p) for p in problems), problems)


class CRegionOverrideNumerics(unittest.TestCase):
    def test_detached_world_resource_change_checks_queue_before_latching(self):
        source = (SHADERS_DIR.parent / "nodes/gaussian_splat_world_3d.cpp").read_text(encoding="utf-8")
        body = source[source.index("void GaussianSplatWorld3D::_on_world_resource_changed()"):
                      source.index("void GaussianSplatWorld3D::_flush_world_resource_resubmit()")]
        queue_check = "CallQueue *queue = MessageQueue::get_main_singleton();"
        guard_check = "if (!queue) {\n        return;\n    }"
        self.assertIn(queue_check, body)
        self.assertIn(guard_check, body)
        queue = body.index(queue_check)
        guard = body.index(guard_check)
        latch = body.index("world_resource_resubmit_pending.exchange(true)")
        self.assertLess(queue, guard)
        self.assertLess(guard, latch)
        self.assertGreater(body.index("queue->push_callable("), latch)
        self.assertNotIn("MessageQueue::get_main_singleton()->", body)

    def test_row_abi_and_segment_lookup(self):
        module = SHADERS_DIR.parent
        host = (module / "renderer/gaussian_splat_renderer.cpp").read_text(encoding="utf-8")
        lookup = (INCLUDES_DIR / "gs_region_override.glsl").read_text(encoding="utf-8")
        self.assertIn("p_instances[i].placement_pad[1] = published_generation;", host)
        self.assertIn("row.lod[1] = segment ? uint32_t(*segment) : UINT32_MAX;", host)
        self.assertIn("row.placement_pad[0] = segment ? uint32_t(*segment >> 32) : 0;", host)
        self.assertIn("uint base = instance.lod.y;", lookup)
        self.assertIn("uint segment_len = instance.placement_pad.x;", lookup)
        self.assertIn("segment_len > count - base", lookup)
        self.assertNotIn("min(region, segment_len - 1u)", lookup)

    def test_out_of_segment_region_uses_whole_asset_default(self):
        source = (INCLUDES_DIR / "gs_region_override.glsl").read_text(encoding="utf-8")
        expression = re.search(r"return region_override_buffer\.entries\[([^\]]+)\];", source)
        self.assertIsNotNone(expression, "production region lookup must be evaluated")
        # Execute the actual shader index expression, not a host lookup mirror.
        program = glsl.GlslProgram("uint lookup(uint base, uint region, uint segment_len) { return "
                                   + expression.group(1) + "; }")
        lookup = program.fn("lookup")
        for base in (0, 7):
            entries = ["whole_asset", "region_1_override"]
            for region in (0, 1, 2, 65535):
                with self.subTest(base=base, region=region):
                    index = int(lookup(glsl.U32(base), glsl.U32(region), glsl.U32(2))) - base
                    self.assertEqual(entries[index], "region_1_override" if region == 1 else "whole_asset")
            self.assertEqual(int(lookup(glsl.U32(base), glsl.U32(2), glsl.U32(3))), base + 2)
            self.assertEqual(int(lookup(glsl.U32(base), glsl.U32(1), glsl.U32(1))), base)

    def test_raster_reuse_signature_tracks_uploaded_override_revision(self):
        source = (SHADERS_DIR.parent / "renderer/render_pipeline_stages.cpp").read_text(encoding="utf-8")
        signature = source.split("uint64_t RenderPipelineStages::compute_raster_params_signature(", 1)[1]
        signature = signature.split("\nnamespace {", 1)[0]
        self.assertRegex(signature, r"seed = _hash_u64\(p_renderer\.get_region_override_revision\(\), seed\);")
        self.assertIn("raster_input.raster_params_signature = RenderPipelineStages::compute_raster_params_signature(", source)
        self.assertIn("p_input.raster_params_signature", source)

    def test_application_and_upload_wiring(self):
        module = SHADERS_DIR.parent
        depth = (module / "compute/depth_compute.glsl").read_text(encoding="utf-8")
        binning = (SHADERS_DIR / "tile_binning.glsl").read_text(encoding="utf-8")
        caster = (SHADERS_DIR / "gs_shadow_caster.glsl").read_text(encoding="utf-8")
        host = (module / "renderer/gaussian_splat_renderer.cpp").read_text(encoding="utf-8")
        for source in (depth, binning, caster):
            self.assertIn("gs_region_resolve(instance,", source)
            self.assertIn("gs_region_wind_semantic(", source)
            self.assertIn("GS_REGION_HIDE", source)
        self.assertLess(depth.index("if (reject_region) { return; }"), depth.index("atomicAdd(counters.visible_splat_count"))
        tint = "sh_color = gs_region_tint(sh_color, region_override.tint, region_override.flags);"
        self.assertIn(tint, binning)
        self.assertGreater(binning.index(tint), binning.rindex("apply_color_grading_binning(sh_color, splat_ref.instance_id)"))
        self.assertLess(binning.index(tint), binning.index("vec3 sh_albedo"))
        # Emission joins the light of the scene, which reaches the colour before the check for NaN and Inf (#1861).
        self.assertIn("vec3 added_light = emission;", binning)
        self.assertGreater(binning.index("final_color = gs_light_splat("), binning.index("added_light += ambient"))
        self.assertLess(binning.index("final_color = gs_light_splat("), binning.index("if (!gs_color_is_finite(final_color))"))
        self.assertIn("GS_REGION_NO_SHADOW", caster)
        # A7b (#1593): the caster reads quantized payloads through the shared decode, with the bounds the depth pass uses;
        # only a layout that decode cannot read still refuses.
        self.assertIn('#include "includes/quantization_dequant.glsl"', caster)
        self.assertIn("quantization_buffer.chunks[chunk.quant_base]", caster)
        self.assertIn("quantization_buffer.chunks[quant_id]", depth)
        self.assertIn("uint quant_id = chunk.quant_base;", depth)
        for macro in ("LOAD_POSITION_QUANTIZED(", "LOAD_SCALE_QUANTIZED(", "LOAD_ROTATION_QUANTIZED("):
            self.assertIn(macro, caster)
        plan = (module / "renderer/hlod_shadow_caster_plan.h").read_text(encoding="utf-8")
        self.assertIn("} else if (p_record.quantized && !quantized_payload_supported(p_record.position_bits, p_record.scale_bits)) {"
                      "\n\t\tplan.refusal = Refusal::QUANTIZED_PAYLOAD;", plan)
        refresh = host[host.index("gs_shadow_caster::Refusal GaussianSplatRenderer::refresh_hlod_shadow_rows()"):
                       host.index("void GaussianSplatRenderer::collect_hlod_shadow_refresh_owners(")]
        self.assertLess(refresh.index("sync_region_overrides()"), refresh.index("hlod_shadow_rows_latched()"))
        upload = (module / "renderer/gs_region_override_buffer.h").read_text(encoding="utf-8")
        self.assertIn("p_rd->buffer_update(buffer, first * sizeof(RegionOverrideGPU), (end - first) * sizeof(RegionOverrideGPU)", upload)

    def test_packed_emissive_opacity_round_trip(self):
        program = glsl.GlslProgram((INCLUDES_DIR / "gs_semantic.glsl").read_text() + (INCLUDES_DIR / "gs_region_override.glsl").read_text().replace('#include "gs_semantic.glsl"', ""))
        uvec2 = program.namespace["uvec2"]
        for emission in (0., 1., 1000., 65504., 70000.):
            for opacity in (0., .5, 1.):
                expected = min(emission, 65504.)
                half = struct.unpack("<H", struct.pack("<e", expected))[0]
                alpha = struct.unpack("<H", struct.pack("<e", opacity))[0]
                got = program.fn("gs_region_emissive_opacity")(uvec2(half | half << 16, half | alpha << 16))
                for component in (got.x, got.y, got.z):
                    self.assertAlmostEqual(component, expected, delta=max(expected / 1024., 1.e-6))
                self.assertAlmostEqual(got.w, opacity, delta=.0005)

    def test_tint_coverage_has_exact_neutral_and_full_strength_endpoints(self):
        program = glsl.GlslProgram((INCLUDES_DIR / "gs_semantic.glsl").read_text() + (INCLUDES_DIR / "gs_region_override.glsl").read_text().replace('#include "gs_semantic.glsl"', ""))
        vec3, vec4 = program.namespace["vec3"], program.namespace["vec4"]
        for color in (vec3(.2, .4, .6), vec3(1., 0., 0.)):
            got = program.fn("gs_region_tint")(color, vec4(0., 1., 0., 1.), glsl.U32(0))
            self.assertEqual(tuple(got), (0., 1., 0.))
            neutral = program.fn("gs_region_tint")(color, vec4(0., 1., 0., 0.), glsl.U32(0))
            self.assertEqual(tuple(neutral), tuple(color))

    def test_no_wind_preserves_region_and_forces_a_valid_zero_weight(self):
        program = glsl.GlslProgram((INCLUDES_DIR / "gs_semantic.glsl").read_text() + (INCLUDES_DIR / "gs_region_override.glsl").read_text().replace('#include "gs_semantic.glsl"', ""))
        for semantic in (0, 0x80ff0007, 0x8f8000ff):
            got = int(program.fn("gs_region_wind_semantic")(glsl.U32(semantic), glsl.U32(2)))
            self.assertEqual(got & 0xffff, semantic & 0xffff)
            self.assertEqual(got & 0xff0000, 0)
            self.assertEqual(got & 0x80000000, 0x80000000)


class GlslHostEvalSelfTests(unittest.TestCase):
    def test_half_conversion_matches_ieee_round_to_nearest_even(self) -> None:
        values = [0.0, -0.0, 1.0, 0.1, 1.0 / 3.0, 65504.0, 65519.0, 6.1e-5, 5.96e-8, 2.98e-8,
                  1919.4, 1500.3, 3001.2, 1024.5, 2049.0, 0.999, -7.25]
        values += [i * 0.37 + 0.011 for i in range(400)]
        for v in values:
            expected = struct.unpack("<H", struct.pack("<e", v))[0]
            self.assertEqual(glsl.f32_to_f16_bits(v, "rte"), expected, f"{v!r}")
        self.assertEqual(glsl.f32_to_f16_bits(70000.0, "rte"), 0x7C00)
        self.assertEqual(glsl.f32_to_f16_bits(70000.0, "rtz"), 0x7BFF)
        self.assertEqual(glsl.f32_to_f16_bits(1919.9, "rtz"), struct.unpack("<H", struct.pack("<e", 1919.0))[0])

    def test_c_precedence_hazard_is_rejected_not_evaluated(self) -> None:
        program = glsl.GlslProgram("bool f(uint x) { return x & 1u == 0u; }")
        self.assertIn("f", program.unsupported)
        with self.assertRaises(glsl.GlslUnsupported):
            program.fn("f")(glsl.U32(2))

    def test_undefined_behaviour_raises(self) -> None:
        program = glsl.GlslProgram(
            "float f(float x) { return clamp(x, 0.0, 1.0); }\n"
            "uint g(float x) { return uint(x); }\n"
            "float h() { float y; return y + 1.0; }\n")
        with self.assertRaises(glsl.GlslUndefinedBehaviour):
            program.fn("f")(math.nan)
        with self.assertRaises(glsl.GlslUndefinedBehaviour):
            program.fn("g")(-1.0)
        with self.assertRaises(glsl.GlslUndefinedBehaviour):
            program.fn("h")()

    def test_uint_wraps_and_int_division_truncates(self) -> None:
        program = glsl.GlslProgram(
            "uint f(uint a) { return (a << 4u) + 0xFFFFFFFFu; }\n"
            "int g(int a) { return a / 2; }\n")
        self.assertEqual(int(program.fn("f")(glsl.U32(0x10000000))), 0xFFFFFFFF)
        self.assertEqual(int(program.fn("g")(glsl.I32(-7))), -3)

    def test_out_parameters_and_value_semantics(self) -> None:
        program = glsl.GlslProgram(
            "void split(vec2 v, out float a, out float b) { a = v.x; b = v.y; v.x = 9.0; }\n"
            "float sum(vec2 v) { float a; float b; split(v, a, b); return a + b + v.x; }\n")
        vec2 = program.namespace["vec2"]
        v = vec2(1.0, 2.0)
        self.assertEqual(program.fn("sum")(v), 4.0)
        self.assertEqual(v.x, 1.0, "an `in` parameter must be a copy")


# ---------------------------------------------------------------------------
# #1157: the SH basis must equal the Inria 3DGS reference (computeColorFromSH).
# ---------------------------------------------------------------------------

# Inria diff-gaussian-rasterization forward.cu constants, signed as published.
INRIA_SH_C0 = 0.28209479177387814
INRIA_SH_C1 = 0.4886025119029199
INRIA_SH_C2 = (1.0925484305920792, -1.0925484305920792, 0.31539156525252005,
               -1.0925484305920792, 0.5462742152960396)
INRIA_SH_C3 = (-0.5900435899266435, 2.890611442640554, -0.4570457994644658, 0.3731763325901154,
               -0.4570457994644658, 1.445305721320277, -0.5900435899266435)


def inria_sh_basis(x: float, y: float, z: float) -> list[float]:
    """The 16 basis values computeColorFromSH multiplies sh[0..15] by, in its own form."""
    xx, yy, zz = x * x, y * y, z * z
    xy, yz, xz = x * y, y * z, x * z
    return [
        INRIA_SH_C0,
        -INRIA_SH_C1 * y,
        INRIA_SH_C1 * z,
        -INRIA_SH_C1 * x,
        INRIA_SH_C2[0] * xy,
        INRIA_SH_C2[1] * yz,
        INRIA_SH_C2[2] * (2.0 * zz - xx - yy),
        INRIA_SH_C2[3] * xz,
        INRIA_SH_C2[4] * (xx - yy),
        INRIA_SH_C3[0] * y * (3.0 * xx - yy),
        INRIA_SH_C3[1] * xy * z,
        INRIA_SH_C3[2] * y * (4.0 * zz - xx - yy),
        INRIA_SH_C3[3] * z * (2.0 * zz - 3.0 * xx - 3.0 * yy),
        INRIA_SH_C3[4] * x * (4.0 * zz - xx - yy),
        INRIA_SH_C3[5] * z * (xx - yy),
        INRIA_SH_C3[6] * x * (xx - 3.0 * yy),
    ]


def _normalized(v: tuple[float, float, float]) -> tuple[float, float, float]:
    n = math.sqrt(sum(c * c for c in v))
    return (v[0] / n, v[1] / n, v[2] / n)


# 22 unit directions: the 6 axes, the 8 cube diagonals, and 8 generic directions with
# every component non-zero and distinct, so every band-3 term is exercised with both signs.
REFERENCE_DIRECTIONS = (
    [(1.0, 0.0, 0.0), (-1.0, 0.0, 0.0), (0.0, 1.0, 0.0), (0.0, -1.0, 0.0), (0.0, 0.0, 1.0), (0.0, 0.0, -1.0)]
    + [_normalized((sx, sy, sz)) for sx in (1.0, -1.0) for sy in (1.0, -1.0) for sz in (1.0, -1.0)]
    + [_normalized(v) for v in (
        (0.3, -0.5, 0.81), (-0.7, 0.2, 0.4), (0.15, 0.9, -0.35), (-0.25, -0.6, -0.75),
        (0.8, 0.45, 0.1), (-0.05, 0.3, -0.95), (0.62, -0.71, 0.33), (-0.41, -0.12, 0.9))]
)

# A function writing a 16- or 25-entry SH basis: any `out float NAME[16|25]` parameter
# (gs_sh_basis.glsl spells the qualifier GS_SH_OUT so the native tests can include it).
_SH_BASIS_SIGNATURE = re.compile(r"\b(?:void)\s+(\w+)\s*\(([^)]*\b(?:out|GS_SH_OUT)\s+float\s+\w+\s*\[\s*(16|25)\s*\][^)]*)\)\s*\{")


def discover_sh_basis_functions() -> list[tuple[Path, str, list[str]]]:
    """Every shader function that fills a 16-entry SH basis -- derived, not listed."""
    found = []
    for path in sorted(SHADERS_DIR.rglob("*.glsl")):
        text = path.read_text(encoding="utf-8")
        for m in _SH_BASIS_SIGNATURE.finditer(text):
            param_types = [p.split()[-2] if p.split()[0] in ("in", "out", "inout", "GS_SH_OUT") else p.split()[0]
                           for p in (s.strip() for s in m.group(2).split(",")) if p]
            found.append((path, m.group(1), param_types + [int(m.group(3))]))
    return found


class ShBasisMatchesInriaReference(unittest.TestCase):
    """#1157: band-3 basis[11] and [13] were sign-flipped and [14] doubled."""

    def test_discovery_finds_the_production_basis(self) -> None:
        found = {(p.name, name) for p, name, _types in discover_sh_basis_functions()}
        # Tile binning evaluates the shared SH0-4 basis include since #1200/#1205.
        self.assertIn(("gs_sh_basis.glsl", "gs_compute_real_sh_basis"), found,
                      "the tile-binning SH basis is no longer discovered; the pattern drifted")

    def _evaluate(self, path: Path, name: str, param_types: list[str], direction: tuple[float, float, float],
                  band: int) -> list[float]:
        program = glsl.load(path)
        vec3 = program.namespace["vec3"]
        args = []
        basis = [None] * param_types[-1]
        for ptype in param_types[:-1]:
            if ptype == "vec3":
                args.append(vec3(*direction))
            elif ptype == "uint":
                args.append(glsl.U32(band))
            elif ptype == "float":
                args.append(basis)
            else:
                self.fail(f"{path.name}:{name}: unexpected parameter type {ptype}")
        program.fn(name)(*args)
        return basis

    def test_every_sh_basis_function_equals_the_inria_reference(self) -> None:
        functions = discover_sh_basis_functions()
        self.assertGreaterEqual(len(functions), 1)
        for path, name, param_types in functions:
            has_band_param = "uint" in param_types[:-1]
            for direction in REFERENCE_DIRECTIONS:
                reference = inria_sh_basis(*direction)
                for band in ((0, 1, 2, 3) if has_band_param else (3,)):
                    basis = self._evaluate(path, name, param_types, direction, band)
                    used = (1, 4, 9, 16)[band]
                    for index in range(len(basis)):  # entries past band 3 must stay zero
                        expected = reference[index] if index < used else 0.0
                        with self.subTest(file=path.name, function=name, direction=direction,
                                          band=band, index=index):
                            self.assertAlmostEqual(
                                float(basis[index]), expected, places=6,
                                msg=f"{path.relative_to(ROOT)}:{name} basis[{index}] at {direction} "
                                    f"(band {band}) is {basis[index]!r}, Inria reference {expected!r}")

    def test_reference_table_pins_the_band3_terms_that_were_wrong(self) -> None:
        # Hand-checked values on direction (0, 0.6, 0.8): xx = 0, yy = 0.36, zz = 0.64.
        # basis[11] = SH_C3[2] * y * (4zz - xx - yy) = -0.45705 * 0.6 * 2.2 = -0.603300...
        # The reference itself is pinned so a sign slip in the table cannot cancel one in the shader.
        reference = inria_sh_basis(0.0, 0.6, 0.8)
        self.assertAlmostEqual(reference[11], -0.4570457994644658 * 0.6 * 2.2, places=12)
        self.assertAlmostEqual(reference[14], 1.445305721320277 * 0.8 * (0.0 - 0.36), places=12)
        reference = inria_sh_basis(*_normalized((1.0, 0.0, 1.0)))
        self.assertAlmostEqual(reference[13], -0.4570457994644658 * math.sqrt(0.5) * (4 * 0.5 - 0.5), places=12)


# ---------------------------------------------------------------------------
# #1153: the raster payload must carry the splat screen centre exactly.
# ---------------------------------------------------------------------------

TILE_PROJECTION_COMMON = INCLUDES_DIR / "tile_projection_common.glsl"
TILE_RENDER_TYPES_H = ROOT / "modules" / "gaussian_splatting" / "renderer" / "tile_render_types.h"
PAYLOAD_LAYOUTS = (("full", {}, "Payload"), ("packed", {"GS_PACKED_STAGE_DATA": ""}, "PackedPayload"))


def _f32(x: float) -> float:
    return struct.unpack("<f", struct.pack("<f", x))[0]


def _host_payload_words(struct_name: str) -> int:
    text = TILE_RENDER_TYPES_H.read_text(encoding="utf-8")
    m = re.search(r"struct\s+alignas\(4\)\s+" + struct_name + r"\s*\{\s*uint32_t\s+data\[(\d+)\];", text)
    if not m:
        raise AssertionError(f"TileProjectionLayout::{struct_name} not found in {TILE_RENDER_TYPES_H}")
    return int(m.group(1))


# Centres across a 4K frame and well off-screen (large splats overlapping the edge keep an
# off-screen centre). fp16 spacing is 1 px in [1024, 2048), 2 px in [2048, 4096) and it
# overflows above 65504, so most of these were snapped or lost by the old encoding.
SCREEN_CENTRES = [
    (0.5, 0.5), (12.125, 7.875), (511.3, 1023.6), (1024.5, 1079.5), (1500.3, 1079.6),
    (1919.4, 1079.6), (2047.75, 2049.25), (3001.2, 2159.4), (3839.9, 0.25), (-37.3, 5120.6),
    (-6000.25, 70000.5), (1800.25 + 0.25, 900.0 - 0.25),
] + [(7.0 + i * 3.7131, 2160.0 - i * 1.9173) for i in range(0, 2000, 7)]


class DepthAtThePixel(unittest.TestCase):
    """#1922: the clip against the scene depth compared the centre of a splat, so a floor covered a mesh lying on it."""

    @staticmethod
    def _packed(program, slope, normal=(0.0, 0.6, 0.8), opacity=0.75):
        vec2, vec3 = program.namespace["vec2"], program.namespace["vec3"]
        payload = program.struct("ProjectedGaussian")()
        program.fn("gs_pack_projected_gaussian")(
            payload, vec2(1919.4, 1079.6), 12.5, opacity, vec3(0.25, 0.5, 1.0), vec3(*normal), vec3(0.125, -0.0625, 0.5),
            glsl.U32(4321), vec2(*slope))
        return payload

    def test_the_slope_survives_the_payload(self) -> None:
        for label, defines, _ in PAYLOAD_LAYOUTS:
            program = glsl.load(TILE_PROJECTION_COMMON, defines)
            unpack = program.fn("gs_projected_gaussian_depth_slope")
            sizes = [0.0, 1e-9] + [2.0 ** e * f for e in range(-20, 12) for f in (1.0, 1.37, 1.99999)] + [4095.0]
            for size in sizes:
                for x, y in ((1.0, 0.3), (-1.0, 0.0), (0.017, -1.0), (-1.0, -1.0)):
                    want = (x * size, y * size)
                    got = unpack(self._packed(program, want))
                    # Half a step: 1/4095 of the larger component, and of 2^-20 below the smallest scale.
                    bound = max(size, 2.0 ** -20) / 4095.0 * 1.001
                    with self.subTest(layout=label, slope=want):
                        self.assertLessEqual(abs(got.x - want[0]), bound)
                        self.assertLessEqual(abs(got.y - want[1]), bound)
            zero = unpack(self._packed(program, (0.0, 0.0)))
            self.assertEqual((zero.x, zero.y), (0.0, 0.0))  # exactly the depth of the centre

    def test_a_slope_out_of_range_never_drops_more(self) -> None:
        for label, defines, _ in PAYLOAD_LAYOUTS:
            program = glsl.load(TILE_PROJECTION_COMMON, defines)
            unpack = program.fn("gs_projected_gaussian_depth_slope")
            with self.subTest(layout=label):
                got = unpack(self._packed(program, (-8.0e6, 4.0e6)))
                self.assertAlmostEqual(got.x, -4095.0, delta=1.0)
                self.assertAlmostEqual(got.y, 2047.5, delta=1.0)
                for broken in ((math.nan, 1.0), (1.0, math.inf), (-math.inf, math.nan)):
                    got = unpack(self._packed(program, broken))
                    self.assertEqual((got.x, got.y), (0.0, 0.0))

    def test_slope_normal_opacity_and_grid_flag_do_not_touch_each_other(self) -> None:
        for label, defines, _ in PAYLOAD_LAYOUTS:
            program = glsl.load(TILE_PROJECTION_COMMON, {**defines, "GS_HLOD_RELATIVE_PAYLOAD": "1"})
            slope_of, normal_of = program.fn("gs_projected_gaussian_depth_slope"), program.fn("gs_projected_gaussian_normal")
            unpack = program.fn("gs_unpack_projected_gaussian")
            word, flag = int(program.namespace["GS_GRID_FLAG_WORD"]), int(program.namespace["GS_GRID_FLAG"])
            opacity_of = lambda payload: unpack(payload, None, None, None, None, None, None)[3]
            slopes = ((0.0, 0.0), (4095.0, 4095.0), (-4095.0, -4095.0), (1e-6, -1e-6), (-0.03125, 0.75))
            normals = ((0.0, 0.0, 1.0), (0.0, 0.0, -1.0), (-1.0, 0.0, 0.0), (0.6, -0.48, -0.64))
            plain_slope = {s: slope_of(self._packed(program, s)).c for s in slopes}
            plain_normal = {n: normal_of(self._packed(program, (0.0, 0.0), n)).c for n in normals}
            for slope in slopes:
                for normal in normals:
                    for step in (0, 1, 128, 255):
                        payload = self._packed(program, slope, normal, step / 255.0)
                        with self.subTest(layout=label, slope=slope, normal=normal, opacity=step):
                            self.assertEqual(int(payload.data[word]) & flag, 0)
                            for _ in range(2):  # without and with the shadow grid flag
                                self.assertEqual(slope_of(payload).c, plain_slope[slope])
                                self.assertEqual(normal_of(payload).c, plain_normal[normal])
                                self.assertEqual(opacity_of(payload), step / 255.0)
                                payload.data[word] |= glsl.U32(flag)

    def test_the_normal_stays_within_a_tenth_of_a_degree(self) -> None:
        for label, defines, _ in PAYLOAD_LAYOUTS:
            program = glsl.load(TILE_PROJECTION_COMMON, defines)
            unpack, worst, count = program.fn("gs_projected_gaussian_normal"), 0.0, 700
            for i in range(count):  # points spread evenly over the whole sphere
                z = 1.0 - (2.0 * i + 1.0) / count
                ring, turn = math.sqrt(1.0 - z * z), i * 2.399963
                want = (ring * math.cos(turn), ring * math.sin(turn), z)
                got = unpack(self._packed(program, (0.0, 0.0), want)).c
                self.assertAlmostEqual(math.sqrt(sum(v * v for v in got)), 1.0, places=6)
                cross = (got[1] * want[2] - got[2] * want[1], got[2] * want[0] - got[0] * want[2], got[0] * want[1] - got[1] * want[0])
                self.assertGreater(sum(a * b for a, b in zip(got, want)), 0.0)
                worst = max(worst, math.degrees(math.asin(min(1.0, math.sqrt(sum(v * v for v in cross))))))
            with self.subTest(layout=label):
                self.assertLess(worst, 0.1)
            for broken in ((0.0, 0.0, 0.0), (math.nan, 0.0, 1.0), (0.0, math.inf, 0.0)):
                with self.subTest(layout=label, normal=broken):
                    self.assertEqual(tuple(unpack(self._packed(program, (0.0, 0.0), broken)).c), (0.0, 0.0, 1.0))

    def test_a_flat_splat_is_compared_at_the_plane_it_lies_in(self) -> None:
        exceeds = glsl.load(TILE_PROJECTION_COMMON, {}).fn("gs_depth_offset_exceeds")
        focal, compared = 350.0, 0
        for centre in (0.8, 3.0, 40.0):
            for tilt in (0.0, 0.3, -1.0, 2.5):  # depth of the plane per unit of height
                for pixels in (-30.0, -4.0, 5.0, 25.0):
                    # The plane through (0, centre): depth = centre + tilt * y, seen along y = depth * pixels / focal.
                    exact = centre / (1.0 - tilt * pixels / focal)
                    # The slope at the centre is d(depth)/d(pixel) = tilt * centre / focal.
                    offset = tilt * centre / focal * pixels
                    behind = exact - centre
                    with self.subTest(centre=centre, tilt=tilt, pixels=pixels):
                        self.assertFalse(exceeds(offset, centre, abs(behind) * 1.001 + 1e-6, False))
                        if behind > 0.0:
                            self.assertTrue(exceeds(offset, centre, behind * 0.999, False))
                            self.assertTrue(exceeds(offset, centre, offset * 0.999, True))
                            self.assertFalse(exceeds(offset, centre, offset * 1.001, True))
                            compared += 1
        self.assertGreater(compared, 10)

    def test_the_depth_given_to_glass_is_the_depth_the_mesh_is_compared_with(self) -> None:
        # #1859 sorts glass against the depth of the splat surface. A second formula for it would sort a pane and a mesh in the
        # same place differently.
        program = glsl.load(TILE_PROJECTION_COMMON, {})
        exceeds, behind_centre = program.fn("gs_depth_offset_exceeds"), program.fn("gs_depth_behind_centre")
        for orthographic in (False, True):
            for centre in (0.06, 0.8, 3.0, 40.0):
                for share in (-3.0, -0.6, -0.01, 0.0, 0.01, 0.4, 0.49, 0.51, 0.9, 1.0, 3.0):
                    offset = share * centre
                    behind = behind_centre(offset, centre, orthographic)
                    with self.subTest(orthographic=orthographic, centre=centre, offset=offset):
                        if orthographic:
                            self.assertAlmostEqual(behind, offset, places=9)
                        else:
                            self.assertGreater(centre + behind, 0.0)  # never behind the camera
                        margin = 1e-6 * centre
                        self.assertTrue(exceeds(offset, centre, behind - margin, orthographic))
                        self.assertFalse(exceeds(offset, centre, behind + margin, orthographic))

    def test_a_splat_that_is_large_for_its_distance_stays_near_its_own_extent(self) -> None:
        exceeds = glsl.load(TILE_PROJECTION_COMMON, {}).fn("gs_depth_offset_exceeds")
        for offset in (0.29, 0.31, 0.9):  # the centre is 0.3 away
            self.assertTrue(exceeds(offset, 0.3, 1.9 * offset, False))
            self.assertFalse(exceeds(offset, 0.3, 2.1 * offset, False))

    # A floor splat (sigma 4 x 1.2 x 4 mm) seen from `distance` at `grazing` degrees, focal 351.9 px (960x540, fov 75). Returns
    # the raw projected covariance (xx, xy, yy, px^2), the covariance of screen position and depth, the floor normal (towards the
    # camera) and the depth of one pixel, in the depth frame (x, y right and down the screen, t the depth; the centre on the axis).
    @staticmethod
    def _floor_splat(distance, grazing, scales=(0.004, 0.0012, 0.004), focal=351.9):
        g = math.radians(grazing)
        axes = ((1.0, 0.0, 0.0), (0.0, -math.cos(g), -math.sin(g)), (0.0, -math.sin(g), math.cos(g)))  # width, normal, along the view
        cov3 = [[sum(axes[k][i] * axes[k][j] * scales[k] ** 2 for k in range(3)) for j in range(3)] for i in range(3)]
        jac = ((focal / distance, 0.0, 0.0), (0.0, focal / distance, 0.0))  # the centre is on the axis: no depth column
        screen = [[sum(jac[a][i] * cov3[i][j] * jac[b][j] for i in range(3) for j in range(3)) for b in range(2)] for a in range(2)]
        depth = [sum(jac[a][i] * cov3[i][2] for i in range(3)) for a in range(2)]
        return (screen[0][0], screen[0][1], screen[1][1]), depth, axes[1], distance / focal

    def test_a_floor_below_a_pixel_stays_under_a_rug_just_above_it(self) -> None:
        # Lane R's rug at 6 m: 12.7 % of a rug 2 cm above a floor of sub-pixel splats was covered by the floor, in stripes that
        # follow the floor's pattern. The slope came from the dilated covariance, so the widened footprint lay at the depth of the
        # centre and passed the clip in the pixels where the rug's surface is farther away. Every pixel of the drawn ellipse
        # (3 sigma of the dilated covariance, low pass 0.3 px^2) must stay behind the rug.
        self.assertEqual(self._pixels_in_front_of_the_rug(dilated=False), (0, 1536))
        # The dilated covariance, as before: the same pixels then show the floor in front of the rug.
        self.assertGreater(self._pixels_in_front_of_the_rug(dilated=True)[0], 50)  # 99 of 1536

    def _pixels_in_front_of_the_rug(self, dilated):
        program = glsl.load(TILE_PROJECTION_COMMON, {})
        slope_of, exceeds = program.fn("gs_depth_slope"), program.fn("gs_depth_offset_exceeds")
        vec2, vec3 = program.namespace["vec2"], program.namespace["vec3"]
        checked, in_front = 0, 0
        for distance, grazing in ((3.0, 10.0), (3.0, 45.0), (6.0, 15.0), (6.0, 25.0), (6.0, 45.0), (8.0, 25.0), (9.0, 25.0), (9.0, 45.0)):
            raw, depth, normal, per_pixel = self._floor_splat(distance, grazing)
            xx, xy, yy = raw[0] + 0.3, raw[1], raw[2] + 0.3
            slope = slope_of(vec3(xx, xy, yy) if dilated else vec3(*raw), vec2(*depth), per_pixel)
            half = math.sqrt((xx - yy) ** 2 / 4.0 + xy * xy)
            major, minor = (xx + yy) / 2.0 + half, (xx + yy) / 2.0 - half
            angle = 0.5 * math.atan2(2.0 * xy, xx - yy)
            gap = 0.02  # the rug's top surface, 2 cm above the floor
            plane = sum(n * c for n, c in zip(normal, (0.0, 0.0, distance + gap * normal[2]))) + gap * (normal[0] ** 2 + normal[1] ** 2)
            for step in range(48):
                turn = step * math.pi / 24.0
                for reach in (0.25, 0.5, 0.75, 1.0):
                    u, v = 3.0 * reach * math.sqrt(major) * math.cos(turn), 3.0 * reach * math.sqrt(minor) * math.sin(turn)
                    dx, dy = u * math.cos(angle) - v * math.sin(angle), u * math.sin(angle) + v * math.cos(angle)
                    ray = (dx * per_pixel / distance, dy * per_pixel / distance, 1.0)  # direction with unit depth
                    rug = plane / sum(n * r for n, r in zip(normal, ray))  # the depth of the rug's surface at that pixel
                    offset = slope.x * dx + slope.y * dy
                    self.assertLess(rug, normal[2] * distance / sum(n * r for n, r in zip(normal, ray)))  # in front of the floor
                    in_front += not exceeds(offset, distance, rug - distance, False)
                    checked += 1
        return in_front, checked

    def test_binning_takes_the_slope_before_the_dilation(self) -> None:
        binning = (SHADERS_DIR / "tile_binning.glsl").read_text(encoding="utf-8")
        body = binning[binning.index("vec3 project_gaussian_2d("):]
        body = body[:body.index("\n}\n")]
        capture = body.index("vec3 raw_cov = vec3(cov2d[0][0], cov2d[0][1], cov2d[1][1]);")
        self.assertLess(capture, body.index("cov2d[0][0] += low_pass_filter;"))
        self.assertEqual(body.count("raw_cov ="), 1)
        self.assertIn("depth_slope = gs_depth_slope(raw_cov, screen_depth_cov, ", body)
        self.assertEqual(body.count("depth_slope ="), 2)  # the default 0 and the one above

    def test_the_depth_slope_is_bounded_and_finite(self) -> None:
        program = glsl.load(TILE_PROJECTION_COMMON, {})
        slope_of = program.fn("gs_depth_slope")
        vec2, vec3 = program.namespace["vec2"], program.namespace["vec3"]
        limit = float(program.namespace["GS_DEPTH_SLOPE_MAX_COT"])
        size = lambda s: math.hypot(s.x, s.y)
        # A flat splat almost edge-on: the raw covariance is nearly singular and the plane's slope is cot(0.2 deg) x depth per pixel.
        for grazing in (0.2, 1.0, 3.0):
            raw, depth, _, per_pixel = self._floor_splat(6.0, grazing, scales=(0.004, 1e-7, 0.004))
            got = slope_of(vec3(*raw), vec2(*depth), per_pixel)
            plane = per_pixel / math.tan(math.radians(grazing))
            with self.subTest(grazing=grazing):
                self.assertLessEqual(size(got), limit * per_pixel * (1.0 + 1e-5))
                self.assertAlmostEqual(size(got), min(plane, limit * per_pixel), delta=0.01 * min(plane, limit * per_pixel))
                self.assertLess(got.y, 0.0)  # it keeps its direction: farther up the screen (y runs down)
        # Seen face on and above a pixel, the slope is the plane's, unchanged by the limit.
        raw, depth, _, per_pixel = self._floor_splat(1.0, 60.0, scales=(0.04, 0.0012, 0.04))
        got = slope_of(vec3(*raw), vec2(*depth), per_pixel)
        self.assertAlmostEqual(got.y, -per_pixel / math.tan(math.radians(60.0)), delta=0.02 * per_pixel)
        for broken in ((0.0, 0.0, 0.0), (1.0, 1.0, 1.0), (-1.0, 0.0, 2.0), (math.nan, 0.0, 1.0)):
            with self.subTest(cov=broken):
                got = slope_of(vec3(*broken), vec2(0.5, 0.5), 0.01)
                self.assertEqual((got.x, got.y), (0.0, 0.0))


class PayloadScreenCentreIsExact(unittest.TestCase):
    """#1153: packHalf2x16 in pixels snapped centres to 1 px above x = 1024."""

    def _round_trip(self, program, centre):
        vec2, vec3 = program.namespace["vec2"], program.namespace["vec3"]
        payload = program.struct("ProjectedGaussian")()
        program.fn("gs_pack_projected_gaussian")(
            payload, vec2(*centre), 12.5, 0.75, vec3(0.25, 0.5, 1.0), vec3(0.0, 0.6, 0.8),
            vec3(0.125, -0.0625, 0.5), glsl.U32(4321), vec2(-0.03125, 0.75))
        for index, word in enumerate(payload.data):
            self.assertIsInstance(word, glsl.U32, f"payload word {index} was never written")
        result = program.fn("gs_unpack_projected_gaussian")(payload, None, None, None, None, None, None)
        _ret, screen_pos, depth, opacity, color, conic, global_idx = result
        normal = program.fn("gs_projected_gaussian_normal")(payload)
        return payload, screen_pos, depth, opacity, color, normal, conic, global_idx

    def test_glsl_payload_word_count_matches_the_host_mirror(self) -> None:
        for label, defines, host_struct in PAYLOAD_LAYOUTS:
            program = glsl.load(TILE_PROJECTION_COMMON, defines)
            payload = program.struct("ProjectedGaussian")()
            with self.subTest(layout=label):
                self.assertEqual(len(payload.data), _host_payload_words(host_struct),
                                 f"ProjectedGaussian ({label}) and TileProjectionLayout::{host_struct} "
                                 "disagree on the payload size")

    def test_screen_centre_round_trips_bit_exactly(self) -> None:
        for label, defines, _host in PAYLOAD_LAYOUTS:
            program = glsl.load(TILE_PROJECTION_COMMON, defines)
            worst = 0.0
            for centre in SCREEN_CENTRES:
                _payload, screen_pos, *_rest = self._round_trip(program, centre)
                expected = (_f32(centre[0]), _f32(centre[1]))
                error = max(abs(screen_pos.x - expected[0]), abs(screen_pos.y - expected[1]))
                worst = max(worst, error)
            with self.subTest(layout=label):
                self.assertEqual(worst, 0.0, f"{label} payload moves splat centres by up to {worst} px")

    def test_other_payload_fields_survive_next_to_the_centre(self) -> None:
        # The centre took a new word; nothing may alias it.
        for label, defines, _host in PAYLOAD_LAYOUTS:
            program = glsl.load(TILE_PROJECTION_COMMON, defines)
            _payload, screen_pos, depth, opacity, color, normal, conic, global_idx = self._round_trip(
                program, (1919.4, 1079.6))
            with self.subTest(layout=label):
                self.assertEqual(depth, 12.5)
                self.assertAlmostEqual(opacity, 0.75, delta=0.5 / 255.0)
                self.assertEqual(int(global_idx), 4321)
                self.assertEqual((conic.x, conic.z), (0.125, 0.5))
                self.assertAlmostEqual(conic.y, -0.0625, places=4)
                self.assertAlmostEqual(normal.y, 0.6, places=3)
                self.assertAlmostEqual(normal.z, 0.8, places=3)
                for got, want in zip((color.x, color.y, color.z), (0.25, 0.5, 1.0)):
                    self.assertAlmostEqual(got, want, delta=want / 32.0)


class HlodReceiverGrid(unittest.TestCase):
    """Run the shader's bounds and fallback decisions in both physical layouts."""

    @staticmethod
    def _program(defines):
        program = glsl.load(TILE_PROJECTION_COMMON, {**defines, "GS_HLOD_RELATIVE_PAYLOAD": "1"})

        # Supply only the two GLSL builtins missing from the host evaluator.
        def smoothstep(a, b, x):
            u = min(max((x - a) / (b - a), 0.0), 1.0)
            return u * u * (3.0 - 2.0 * u)

        program.namespace["findMSB"] = lambda x: int(x).bit_length() - 1
        program.namespace["smoothstep"] = smoothstep
        return program

    def test_limit_is_independent_of_physical_high_water(self):
        for label, defines, host in PAYLOAD_LAYOUTS:
            program = self._program(defines)
            slots = program.fn("gs_shadow_grid_capacity")
            for v in (0, 1, 2, 3, 5, 15, 16, 17, 32767, 32768, 32769, 65535, 65536, 65537,
                      127276, 131071, 131072, 131073, 5000000, (1 << 28) - 1, 1 << 28, (1 << 32) - 1):
                logical = 1 << max(0, v - 1).bit_length()
                expected = min(8192, max(0, (logical - v - 1) * 9 // 7)) if 1 < v < (1 << 28) else 0
                with self.subTest(layout=label, visible=v):
                    for physical in (min(logical, 0xFFFFFFFF), 0xFFFFFFFF):
                        count = int(slots(glsl.U32(v), glsl.U32(physical)))
                        self.assertEqual(count, expected)
                        if count:
                            self.assertLessEqual(7 * count, (logical - v - 1) * _host_payload_words(host))
                    self.assertEqual(int(slots(glsl.U32(v), glsl.U32(v))), 0)

    def test_rollover_exhaustion_and_wrong_owner(self):
        for label, defines, _ in PAYLOAD_LAYOUTS:
            program = self._program(defines)
            weight = program.fn("gs_shadow_grid_weight")
            valid = program.fn("gs_shadow_grid_match")
            u = glsl.U32
            with self.subTest(layout=label):
                self.assertEqual(weight(u(65536), u(0), u(0)), 0.0)
                self.assertLess(weight(u(65537), u(8192), u(1)), 0.001)
                self.assertAlmostEqual(weight(u(65536 + 512), u(8192), u(1)), 0.5)
                self.assertEqual(weight(u(90000), u(8192), u(6144)), 1.0)
                self.assertAlmostEqual(weight(u(90000), u(8192), u(7168)), 0.5)
                for demand in (8192, 8193, 0xFFFFFFFF):
                    self.assertEqual(weight(u(90000), u(8192), u(demand)), 0.0)
                tag = u((41000 << 4) | 15)
                self.assertTrue(valid(u(41000), u(10), u(12), u(11), tag))
                self.assertFalse(valid(u(40999), u(10), u(12), u(11), tag))
                self.assertFalse(valid(u(41000), u(11), u(12), u(11), tag))
                self.assertFalse(valid(u(41000), u(12), u(12), u(13), tag))

    def test_grid_flag_cannot_change_normal_opacity_index_or_conic(self):
        for label, defines, _ in PAYLOAD_LAYOUTS:
            program = self._program(defines)
            payload = program.struct("ProjectedGaussian")()
            vec2, vec3, u = program.namespace["vec2"], program.namespace["vec3"], glsl.U32
            program.fn("gs_pack_projected_gaussian")(
                payload, vec2(0.5, 0.125), 12.5, 0.75, vec3(3.0, 0.5, 1.0), vec3(0.0, 0.6, 0.8),
                vec3(0.125, -0.06247, 0.5), u(4321), vec2(-0.03125, 0.75))
            unpack = program.fn("gs_unpack_projected_gaussian")
            before = unpack(payload, None, None, None, None, None, None)
            normal, slope = program.fn("gs_projected_gaussian_normal"), program.fn("gs_projected_gaussian_depth_slope")
            normal_before, slope_before = normal(payload).c, slope(payload).c
            flag = int(program.namespace["GS_GRID_FLAG_WORD"])
            with self.subTest(layout=label):
                self.assertEqual(flag, len(payload.data) - 2)  # screen Y follows
                self.assertEqual((int(payload.data[flag]) >> 24) & 1, 0)
                payload.data[flag] |= program.namespace["GS_GRID_FLAG"]
                payload.data[2] = u(8191)
                after = unpack(payload, None, None, None, None, None, None)
                self.assertEqual((int(payload.data[flag]) >> 24) & 1, 1)
                self.assertEqual(after[1].c, before[1].c)
                self.assertEqual(after[2:4], before[2:4])
                self.assertEqual(after[5].c, before[5].c)
                self.assertEqual(int(after[6]), 4321)
                self.assertEqual(normal(payload).c, normal_before)
                self.assertEqual(slope(payload).c, slope_before)

    def test_one_receiver_approaches_both_edges_of_each_capacity_band_smoothly(self):
        for label, defines, _ in PAYLOAD_LAYOUTS:
            program = self._program(defines)
            weight = program.fn("gs_shadow_grid_weight")
            slots = program.fn("gs_shadow_grid_capacity")
            u = glsl.U32
            for exponent in (15, 16, 20, 27):
                top = 1 << exponent
                with self.subTest(layout=label, limit=top):
                    for delta in (-1026, -514, -3, -2, -1, 0, 1, 2, 3, 512, 1024):
                        visible = u(top + delta)
                        capacity = slots(visible, u(0xFFFFFFFF))
                        x = max(0.0, delta if delta >= 0 else -delta - 2) / 1024.0
                        expected = x * x * (3.0 - 2.0 * x)
                        self.assertAlmostEqual(weight(visible, capacity, u(1)), expected, places=8)

    def test_endpoint_clamping_cannot_change_signed_or_overrange_shading(self):
        for label, defines, _ in PAYLOAD_LAYOUTS:
            program = self._program(defines)
            eligible = program.fn("gs_shadow_grid_endpoints")
            vec3 = program.namespace["vec3"]
            limits = (65024.0, 65024.0, 64512.0)
            ordinary = vec3(0.5, 1.0, 4.0)
            with self.subTest(layout=label):
                self.assertTrue(eligible(vec3(0.0), vec3(*limits)))
                self.assertTrue(eligible(ordinary, ordinary))
                for channel in range(3):
                    for bad in (-0.5, limits[channel] + 1.0, float("inf"), float("nan")):
                        values = [0.5, 1.0, 4.0]
                        values[channel] = bad
                        self.assertFalse(eligible(ordinary, vec3(*values)))
                        self.assertFalse(eligible(vec3(*values), ordinary))


class CapturedLightShareNumerics(unittest.TestCase):
    """#1860: how much captured colour the shadow of a light may remove, run from the production shader.

    The image is measured in tests/runtime/test_splat_shadow_light_energy.gd.
    """

    @classmethod
    def setUpClass(cls):
        cls.source = (INCLUDES_DIR / "gs_lighting_common.glsl").read_text(encoding="utf-8")
        function = re.search(r"^const float GS_CAPTURED_LIGHT_REFERENCE_ENERGY = [^;]+;\n.*?^float gs_captured_light_share\(vec3 p_light_color\) \{\n.*?^\}\n", cls.source, re.M | re.S)
        pi = re.search(r"^#define M_PI (\S+)$", (INCLUDES_DIR / "gs_lighting_bridge.glsl").read_text(encoding="utf-8"), re.M)
        if function is None or pi is None:
            raise AssertionError("production light share missing")
        cls.share_source = function.group(0).replace("M_PI", pi.group(1))
        program = glsl.GlslProgram(cls.share_source)
        share, vec3 = program.fn("gs_captured_light_share"), program.namespace["vec3"]
        # Godot hands the shaders colour * energy * PI without physical light units (light_storage.cpp).
        cls.share = staticmethod(lambda energy, colour=(1.0, 1.0, 1.0): float(share(vec3(*(c * energy * math.pi for c in colour)))))

    def test_share_is_the_energy_up_to_the_reference_sun(self):
        for energy in (0.0, 1e-6, 0.001, 0.1, 0.25, 0.4999):
            self.assertAlmostEqual(self.share(energy), energy / 0.5, places=6)
        # The weakest sun of the shadow tests, Godot's default, the starter template, the brightest test lamps.
        for energy in (0.5, 1.0, 2.0, 25.0, 1e6):
            self.assertAlmostEqual(self.share(energy), 1.0, places=6)

    def test_share_never_falls_with_energy(self):
        shares = [self.share(i / 64.0) for i in range(-64, 257)]
        self.assertEqual(shares, sorted(shares))
        self.assertLess(max(b - a for a, b in zip(shares, shares[1:])), 2.01 / 64.0)

    def test_colour_counts_by_its_strongest_channel_and_negative_light_removes_nothing(self):
        self.assertEqual(self.share(1.0, (0.0, 0.0, 0.0)), 0.0)
        self.assertAlmostEqual(self.share(0.5, (1.0, 0.6, 0.3)), 1.0, places=6)
        self.assertAlmostEqual(self.share(0.5, (0.02, 0.02, 0.1)), 0.1, places=6)
        self.assertEqual(self.share(-1.0), 0.0)

    def test_every_occlusion_of_the_captured_colour_carries_the_share_of_its_own_light(self):
        # Directional, and omni and spot with and without clusters.
        sites = re.findall(r"sh_occlusion = max\(sh_occlusion,(.*?);", self.source, re.S)
        self.assertEqual(sites[1:], [" removed)"] * 4)
        sites = sites[:1] + re.findall(r"float removed = ([^;]+);", self.source)
        lights = [re.findall(r"gs_captured_light_share\(([^)]*)\)", site) for site in sites]
        self.assertEqual(lights, [["light.color * light.energy"], ["omni_lights.data[omni_index].color"],
                ["spot_lights.data[spot_index].color"], ["omni_lights.data[i].color"], ["spot_lights.data[i].color"]])
        # The two passes that remove colour take the occlusion only from there. The binning pass joins its own two parts.
        for name, joins in (("tile_binning.glsl", ["directional_occ"]), ("tile_resolve.glsl", [])):
            source = (SHADERS_DIR / name).read_text(encoding="utf-8")
            assigned = re.findall(r"\bsh_occlusion = ([^;]+);", source)
            self.assertEqual([value for value in assigned if value != "0.0"], ["max(sh_occlusion, %s)" % part for part in joins], name)
        binning = (SHADERS_DIR / "tile_binning.glsl").read_text(encoding="utf-8")
        # The per-pixel shadow of large splats has its own two ends, and samples the plain shadow. A lamp must not decide
        # whether it is used, or a lamp that fades to 0 switches the sun's shadow edge.
        self.assertIn("source_share = gs_captured_light_share(directional_lights.data[0].color * directional_lights.data[0].energy);", binning)
        self.assertIn("other_occlusion = sh_occlusion;", binning)
        self.assertRegex(binning, r"bool sun_grid = scene_data_block.data.directional_light_count == 1u &&\s*"
                         r"\(directional_lights.data\[0\].mask & light_mask\) != 0u && directional_lights.data\[0\].shadow_opacity > 0.001 &&\s*"
                         r"directional_lights.data\[0\].energy != 0.0 && directional_lights.data\[0\].color != vec3\(0.0\);")
        # The order of the cost: the shape first, then the second light loop for the two end colours, and the 24 shadow
        # samples last, only for a flat splat whose colour the shadow changes.
        self.assertIn("if (sample_grid && gs_receiver_shape(g.scale, view_pos, grid_conic, receiver_shape)) {", binning)
        evaluations = [match.start() for match in re.finditer("energy_compensation, full_diffuse, full_specular", binning)]
        self.assertEqual(len(evaluations), 2)
        for evaluation in evaluations:
            order = [binning.index("gs_receiver_shape(g.scale,"), evaluation, binning.index("grid_lit = base"),
                     binning.index("grid_ready = grid_dark != grid_lit"), binning.index("gs_receiver_grid(receiver_shape,")]
            self.assertEqual(order, sorted(order))
        self.assertEqual(binning.count("gs_receiver_shape("), 2, "one definition and one call")
        self.assertRegex(binning, r"grid_ready = grid_dark != grid_lit && gs_shadow_grid_endpoints\(grid_dark, grid_lit\) &&\s+"
                         r"\(!select_omni \|\| lit_weight == 0\.0 \|\| lit_weight == dark_weight\) &&\s+gs_receiver_grid\(")
        self.assertEqual(binning.count("gs_receiver_grid("), 2, "one definition and one call")
        self.assertRegex(binning, r"ellipse_sigma2,\s+select_omni, receiver\.index,\s+selected.level == 0u, 1\.0 - shadow_occlusion, grid_samples\)")

    def test_omni_uses_the_admitted_light_and_samples_the_receiver(self):
        binning = (SHADERS_DIR / "tile_binning.glsl").read_text(encoding="utf-8")
        gate = re.search(r"bool sample_grid = ([^;]+);", binning).group(1)
        self.assertIn("(sun_grid || params.light_counts.x > 0u)", gate)
        self.assertEqual(gate.count("light_counts"), 1)
        self.assertIn("select_omni = sample_grid && !sun_grid;", binning)
        for route, index in (("clustered", "omni_index"), ("unclustered", "i")):
            name = f"gs_accumulate_{route}_omni_spot_sh_occlusion("
            self.assertIn(f"receiver = {name}", binning)
            body = self.source.split(name, 1)[1].split("\n}", 1)[0]
            self.assertLess(body.index(f"if ((omni_lights.data[{index}].mask & light_mask) == 0u) continue;"),
                            body.index(f"gs_consider_omni(receiver, {index}, omni_shadow, omni_atten, removed, sh_occlusion);"))
        self.assertIn("if (select_omni && !(receiver.score > 0.0)) { sample_grid = false; }", binning)
        self.assertIn("LightData lamp = omni_lights.data[receiver.index];", binning)
        self.assertIn("other_occlusion = max(directional_occ, receiver.other_occlusion);", binning)
        self.assertIn("shadow_occlusion = 1.0 - receiver.visibility;", binning)
        self.assertIn("v = gs_omni_shadow_factor(lamp, sample_pos, facing,", binning)

    def test_omni_selection_survives_an_ineffective_or_fading_second_light_in_either_order(self):
        program = glsl.GlslProgram(self.source[self.source.index("struct GsOmniReceiver {"):
                                               self.source.index("GsOmniReceiver gs_accumulate_clustered")])
        program.namespace["HALF_FLT_MIN"] = 2 ** -14
        empty, consider = program.fn("gs_empty_receiver"), program.fn("gs_consider_omni")
        vec3 = program.namespace["vec3"]
        # A fully shadowed centre must still be able to reveal a lit edge.
        for energy, opacity, attenuation, removed in ((0.0, 1.0, 1.0, 0.0), (12.0, 0.0, 1.0, 0.0),
                                                       (32.0, 1.0, 0.0, 0.0), (0.25, 1.0, 1.0, 0.125)):
            program.namespace["omni_lights"] = SimpleNamespace(data=[
                SimpleNamespace(color=vec3(energy), shadow_opacity=opacity),
                SimpleNamespace(color=vec3(0.0, 16.0, 0.0), shadow_opacity=1.0)])
            for order in ((0, 1), (1, 0)):
                receiver, previous = empty(), 0.0
                for index in order:
                    visibility, atten, loss = (0.5, attenuation, removed) if index == 0 else (0.0, 0.25, 0.25)
                    # The host evaluator updates inout structs in place.
                    consider(receiver, glsl.U32(index), visibility, atten, loss, previous)
                    previous = max(previous, loss)
                self.assertEqual((receiver.index, receiver.score, receiver.visibility, receiver.attenuation,
                                  receiver.other_occlusion), (1, 4.0, 0.0, 0.25, removed))

    def test_zero_attenuation_cannot_turn_a_shadowed_centre_into_a_lit_edge(self):
        binning = (SHADERS_DIR / "tile_binning.glsl").read_text(encoding="utf-8")
        # The atlas helper returns visibility 1 outside the radius. Reject that grid
        # before it can apply the nonzero centre light to such an edge.
        guard = re.search(r"v = gs_omni_shadow_factor\(lamp, sample_pos,[^;]*, attenuation\);\s*"
                          r"(?://[^\n]*\n\s*)*(if \(!gs_omni_reaches\(attenuation\)\) \{ return false; \})", binning)
        self.assertIsNotNone(guard)
        helper = self.source[self.source.index("bool gs_omni_reaches("):self.source.index("float gs_omni_score(")]
        program = glsl.GlslProgram(helper + "\nbool accept(float attenuation) { " + guard.group(1) + " return true; }\n")
        accept = program.fn("accept")
        for minimum in (2 ** -14, 2 ** -126):
            program.namespace["HALF_FLT_MIN"] = minimum
            self.assertTrue(accept(0.25))
            self.assertTrue(accept(2 * minimum))
            self.assertFalse(accept(minimum))
            self.assertFalse(accept(0.0))

    def test_omni_dark_endpoint_attenuates_the_light_share_once(self):
        binning = (SHADERS_DIR / "tile_binning.glsl").read_text(encoding="utf-8")
        expr = re.search(r"source_share = ([^;]*lamp\.color[^;]*);", binning)
        self.assertIsNotNone(expr)
        body = expr.group(1).replace("lamp.color", "color").replace("receiver.attenuation", "omni_sample.y")
        program = glsl.GlslProgram(self.share_source + "\nfloat weight(vec2 omni_sample, vec3 color) { return " + body + "; }\n")
        weight, vec2, vec3 = program.fn("weight"), program.namespace["vec2"], program.namespace["vec3"]
        # A centre already in full shadow still needs the lit end of the grid, and vice versa.
        for visibility, attenuation, energy in itertools.product((0.0, 0.5, 1.0), (0.0, 0.015, 0.4, 1.0, 3.0),
                                                                (-1.0, 0.0, 0.15, 0.5, 16.0)):
            got = weight(vec2(visibility, attenuation), vec3(energy * math.pi))
            self.assertAlmostEqual(float(got), min(1.0, attenuation) * self.share(energy), places=6)

    def test_omni_grid_only_interpolates_when_the_strongest_shadow_is_linear(self):
        binning = (SHADERS_DIR / "tile_binning.glsl").read_text(encoding="utf-8")
        weights = re.search(r"float lit_weight = [^;]+;\s*float dark_weight = [^;]+;", binning)
        # Assume distinct, encodable endpoints and a valid grid. Run the actual condition between those checks.
        gate = re.search(r"grid_ready = grid_dark != grid_lit && gs_shadow_grid_endpoints\(grid_dark, grid_lit\) &&\s+"
                         r"([^;]*?)gs_receiver_grid\(", binning)
        self.assertIsNotNone(weights)
        self.assertIsNotNone(gate)
        self.assertIn("if (grid_ready && counted) {", binning)
        program = glsl.GlslProgram("bool eligible(bool select_omni, float shadow_strength, float other_occlusion, float source_share) { "
                                   + weights.group(0) + " return " + gate.group(1) + "true; }\n")
        eligible = program.fn("eligible")
        # At visibility 0.6 a second shadow of 0.5 wins over 0.4. Mixing the endpoints removes 0.7 instead.
        for strength, share, other in itertools.product((1.0, 0.5), (1.0, 0.5, 0.0), (0.5, 0.25, 1e-6, 0.0, 1.0)):
            with self.subTest(strength=strength, share=share, other=other):
                self.assertTrue(eligible(False, strength, other, share), "a lamp must never switch off the sun grid")
                use_grid = eligible(True, strength, other, share)
                for visibility in (0.6, 0.25, 0.5, 0.75):
                    centre = strength * max(other, (1.0 - visibility) * share)
                    mixed = strength * ((1.0 - visibility) * max(other, share) + visibility * other)
                    self.assertEqual(use_grid, math.isclose(mixed, centre),
                                     f"visibility {visibility}: endpoint mix removes {mixed}, centre removes {centre}")

    def test_per_pixel_shadow_joins_sun_and_lamps_like_the_whole_splat(self):
        """The two ends of either per-pixel shadow, against the rule for a whole splat."""
        binning = (SHADERS_DIR / "tile_binning.glsl").read_text(encoding="utf-8")
        ends = re.search(r"float lit_weight = [^;]+;\s*float dark_weight = [^;]+;\s*grid_dark = [^;]+;\s*grid_lit = [^;]+;", binning)
        self.assertIsNotNone(ends, "production end colours missing")
        signature = "(float shadow_strength, float other_occlusion, float source_share, float indirect, vec3 base, vec3 captured, vec3 direct_open, vec3 ambient)"
        body = "{ vec3 grid_dark; vec3 grid_lit; " + ends.group(0)
        program = glsl.GlslProgram("vec3 dark_end%s %s return grid_dark; }\nvec3 lit_end%s %s return grid_lit; }\n"
                % (signature, body, signature, body))
        dark_end, lit_end, vec3 = program.fn("dark_end"), program.fn("lit_end"), program.namespace["vec3"]
        base, baked, direct, ambient = 0.1, 0.7, 0.4, 0.2

        def whole_splat(removed, indirect, light):
            return base + baked * (1.0 - removed) + light + ambient * ((1.0 - indirect) + indirect * removed)

        for strength, share, indirect in itertools.product((0.0, 0.5, 1.0), (0.0, 0.3, 1.0), (0.0, 0.5, 1.0)):
            last = None
            for lamps in (0.0, 1e-6, 0.2, 0.3, 0.6, 1.0):
                args = (strength, lamps, share, indirect, vec3(base), vec3(baked), vec3(direct), vec3(ambient))
                dark, lit = float(dark_end(*args).x), float(lit_end(*args).x)
                with self.subTest(strength=strength, share=share, indirect=indirect, lamps=lamps):
                    self.assertAlmostEqual(dark, whole_splat(strength * max(lamps, share), indirect, 0.0), places=6)
                    self.assertAlmostEqual(lit, whole_splat(strength * lamps, indirect, direct), places=6)
                    if lamps == 1e-6:
                        self.assertAlmostEqual(dark, last[0], places=5)
                        self.assertAlmostEqual(lit, last[1], places=5)
                last = (dark, lit)


class SplatLightNumerics(unittest.TestCase):
    """#1861: light is added to a splat in linear light, run from the production shader.

    The image is measured against a mesh in tests/runtime/test_splat_light_linear.gd.
    """

    @classmethod
    def setUpClass(cls):
        cls.binning = (SHADERS_DIR / "tile_binning.glsl").read_text(encoding="utf-8")
        cls.raster = (INCLUDES_DIR / "tile_raster_common.glsl").read_text(encoding="utf-8")
        light = re.search(r"^vec3 gs_light_splat\(.*?^\}\n", cls.binning, re.M | re.S)
        finite = re.search(r"^bool gs_color_is_finite\(.*?^\}\n", TILE_PROJECTION_COMMON.read_text(encoding="utf-8"), re.M | re.S)
        # The two colours at the end of gs_grid_colour(): the per-pixel shadow of large splats.
        pixel = re.search(r"    vec3 lit = (mix\(gs_unpack_color_r11g11b10\(words\[0\]\).*?);\n    colour = ([^;]+);", cls.raster)
        if light is None or finite is None or pixel is None:
            raise AssertionError("production light on splats missing")
        mixed = pixel.group(1).replace("gs_unpack_color_r11g11b10(words[0])", "dark").replace(
            "gs_unpack_color_r11g11b10(words[1])", "open").replace("mix(a, b, fraction.y)", "visible")
        program = glsl.GlslProgram((INCLUDES_DIR / "gs_srgb.glsl").read_text(encoding="utf-8") + finite.group(0) + light.group(0)
                + "vec3 per_pixel(vec3 colour, vec3 dark, vec3 open, float visible, float influence) { vec3 lit = "
                + mixed + "; return " + pixel.group(2) + "; }\n")

        # Supply only the GLSL builtins missing from the host evaluator.
        def each(function):
            def call(*args):
                size = max(len(a) if isinstance(a, glsl.Vec) else 1 for a in args)
                columns = [a.c if isinstance(a, glsl.Vec) else [a] * size for a in args]
                return glsl.Vec([function(*values) for values in zip(*columns)])
            return call

        program.namespace["pow"] = each(lambda x, y: x ** y)
        program.namespace["lessThan"] = each(lambda x, y: x < y)
        program.namespace["mix"] = each(lambda x, y, t: (y if t else x) if isinstance(t, bool) else x * (1.0 - t) + y * t)
        cls.vec3 = staticmethod(program.namespace["vec3"])
        for name in ("srgb_to_linear_exact", "gs_splat_to_linear", "gs_linear_to_splat", "gs_light_splat", "per_pixel"):
            setattr(cls, name, staticmethod(program.fn(name)))

    @staticmethod
    def _to_linear(x):
        return x / 12.92 if x < 0.04045 else ((x + 0.055) / 1.055) ** 2.4

    @staticmethod
    def _to_encoded(x):
        return x * 12.92 if x < 0.0031308 else 1.055 * x ** (1.0 / 2.4) - 0.055

    def test_the_curve_is_the_one_that_the_composite_decodes(self):
        for i in range(-32, 257):
            x = i / 128.0
            linear = float(self.gs_splat_to_linear(self.vec3(x)).x)
            self.assertAlmostEqual(linear, self._to_linear(x), places=6)
            self.assertAlmostEqual(float(self.gs_linear_to_splat(self.vec3(linear)).x), x, places=6)
            if 0.0 <= x <= 1.0:
                self.assertAlmostEqual(linear, float(self.srgb_to_linear_exact(self.vec3(x)).x), places=6)

    def test_a_splat_without_light_and_shadow_keeps_every_bit(self):
        for i in range(0, 1024):
            colour = self.vec3(i * 0.0013, i * 0.0007, 1.0 / (i + 1))
            self.assertEqual(tuple(self.gs_light_splat(colour, 0.0, self.vec3(0.0))), tuple(colour))

    def test_light_and_shadow_work_in_linear_light(self):
        for captured, removed, light in itertools.product((0.0, 0.03, 0.4, 0.8, 1.2), (0.0, 0.3, 1.0), (-0.2, 0.0, 0.01, 0.5, 4.0)):
            got = float(self.gs_light_splat(self.vec3(captured), removed, self.vec3(light)).x)
            self.assertAlmostEqual(got, self._to_encoded(self._to_linear(captured) * (1.0 - removed) + light), places=5)

    def test_nan_and_inf_reach_the_check_behind(self):
        for bad in (float("nan"), float("inf")):
            for got in (self.gs_light_splat(self.vec3(0.5, bad, 0.5), 0.0, self.vec3(0.1)),
                    self.gs_light_splat(self.vec3(0.5), 0.5, self.vec3(0.1, bad, 0.1))):
                self.assertFalse(math.isfinite(got.y))

    def test_the_per_pixel_shadow_mixes_in_linear_light(self):
        dark, light = 0.02, 0.6
        for visible in (0.0, 0.25, 0.5, 1.0):
            got = float(self.per_pixel(self.vec3(0.9), self.vec3(dark), self.vec3(light), visible, 1.0).x)
            self.assertAlmostEqual(got, self._to_encoded(dark + (light - dark) * visible), places=6)
        # Without room for the grid the centre colour stays, which is encoded already.
        self.assertAlmostEqual(float(self.per_pixel(self.vec3(0.9), self.vec3(dark), self.vec3(light), 0.5, 0.0).x), 0.9, places=6)

    def test_nothing_else_touches_the_encoded_colour(self):
        self.assertEqual(re.findall(r"\bfinal_color (\S?=) ([^;]+);", self.binning), [("=", "sh_color * sh_base_scale"),
                ("=", "gs_light_splat(final_color, shadow_weight, added_light)"), ("=", "vec3(0.0)")])
        self.assertEqual(re.findall(r"\badded_light (\S?=) ([^;]+);", self.binning),
                [("=", "emission"), ("+=", "direct"), ("+=", "ambient * vec3(h_albedo) * ambient_blend")])
        # What enters the sum is linear: the albedo, the emission and the captured colour of the per-pixel shadow.
        for line in ("vec3 sh_albedo = clamp(sh_color, vec3(0.0), vec3(1.0));", "if (has_light) { h_albedo = hvec3(gs_splat_to_linear(sh_albedo)); }",
                "vec3 emission = region_emissive_opacity.rgb;", "if (emission != vec3(0.0)) { emission = gs_splat_to_linear(emission); }", "vec3 base = other + emission;",
                "vec3 captured = gs_splat_to_linear(final_color);"):
            self.assertEqual(self.binning.count(line), 1, line)

    def test_a_splat_without_any_light_decodes_nothing(self):
        # The albedo is skipped only when none of the four sources of light exists: sun, omni, spot, flat ambient.
        condition = re.search(r"bool has_light = ([^;]+);", self.binning)
        self.assertIsNotNone(condition)
        self.assertEqual(re.split(r"\s*\|\|\s*", condition.group(1)), ["scene_data_block.data.directional_light_count > 0u",
                "(params.light_counts.x | params.light_counts.y) != 0u", "bool(scene_data_block.data.flags & SCENE_DATA_FLAGS_USE_AMBIENT_LIGHT)"])
        # Black, which is not decoded, is black in both spaces.
        self.assertEqual(tuple(self.gs_splat_to_linear(self.vec3(0.0))), (0.0, 0.0, 0.0))


COMPUTE_DIR = ROOT / "modules" / "gaussian_splatting" / "compute"
CAMERA_RELATIVE = INCLUDES_DIR / "gs_camera_relative.glsl"
INSTANCE_LAYOUT = INCLUDES_DIR / "gs_instance_layout.glsl"


def _camera_relative_program(hlod: bool = True) -> "glsl.GlslProgram":
    """gs_camera_relative.glsl as the GPU compiles it. The evaluator models no #include, so the instance flag
    constants are taken verbatim from gs_instance_layout.glsl and the include line is dropped."""
    layout = INSTANCE_LAYOUT.read_text(encoding="utf-8")
    consts = "".join(m.group(0) + "\n" for m in re.finditer(r"^const uint GS_INSTANCE_FLAG_\w+ = [^;]+;", layout, re.M))
    body = "".join(line + "\n" for line in CAMERA_RELATIVE.read_text(encoding="utf-8").splitlines()
                   if not line.strip().startswith("#include"))
    return glsl.GlslProgram(consts + body, {"GS_HLOD_RELATIVE_PAYLOAD": "1"} if hlod else None, origin=str(CAMERA_RELATIVE))


def _f32(x: float) -> float:
    return struct.unpack("<f", struct.pack("<f", x))[0]


def _quat_axis_angle(axis: tuple[float, float, float], angle: float) -> tuple[float, float, float, float]:
    n = math.sqrt(sum(a * a for a in axis))
    s = math.sin(angle / 2.0) / n
    return (axis[0] * s, axis[1] * s, axis[2] * s, math.cos(angle / 2.0))


def _rotate(q: tuple[float, float, float, float], v: tuple[float, float, float]) -> tuple[float, float, float]:
    x, y, z, w = q
    t = (2 * (y * v[2] - z * v[1]), 2 * (z * v[0] - x * v[2]), 2 * (x * v[1] - y * v[0]))
    c = (y * t[2] - z * t[1], z * t[0] - x * t[2], x * t[1] - y * t[0])
    return (v[0] + w * t[0] + c[0], v[1] + w * t[1] + c[1], v[2] + w * t[2] + c[2])


class HlodCameraRelativeFrame(unittest.TestCase):
    """Package C2: the camera-relative frame of depth_compute.glsl / tile_binning.glsl, evaluated from the shader
    source (gs_camera_relative.glsl) and compared against a float64 reference at 0, 1 km and 100 km.

    Scope: glsl_host_eval does not emulate float32 arithmetic (only storage boundaries round), so these are algebra
    checks of the frame (what the shader computes, with float32 inputs) and regex source checks of the wiring. They
    do not measure the precision of the GPU's float operations."""

    BASES = (0.0, 1000.0, 100000.0)

    def _case(self, base: float):
        q = _quat_axis_angle((0.3, 1.0, -0.2), 0.7)
        s = 2.0
        c = (base + 3.25, 7.5, -0.5 * base + 1.125)          # node centre in asset space (double)
        cam = (base + 0.3, 1.0, -0.5 * base + 9.0)           # precise camera (double)
        # Near detail: the instance is placed so the node sits a few metres from the camera.
        rs_c = _rotate(q, tuple(s * v for v in c))
        t = tuple(cam[i] + (2.0, -1.0, -6.0)[i] - rs_c[i] for i in range(3))  # instance translation T (double)
        return q, s, t, c, cam

    def test_matches_double_reference_at_every_offset(self) -> None:
        program = _camera_relative_program()
        vec3, vec4, uint = program.namespace["vec3"], program.namespace["vec4"], program.namespace["uint"]
        fn = program.fn("gs_hlod_camera_relative_position")
        local_points = [(0.0, 0.0, 0.0), (1.5, -2.25, 0.125), (-3.0, 4.0, 2.5), (0.001, 0.002, -0.003)]
        for base in self.BASES:
            q, s, t, c, cam = self._case(base)
            rs_c = _rotate(q, tuple(s * v for v in c))
            offset = tuple(_f32(rs_c[i] + t[i] - cam[i]) for i in range(3))  # double on the CPU, float last
            worst_precise = worst_naive = 0.0
            for p in local_points:
                p32 = tuple(_f32(v) for v in p)
                got = fn(vec3(*p32), uint(0), vec4(*q), s, vec3(*offset)).c
                # Truth: R s (c + p) + T - camera, all in double.
                exact = _rotate(q, tuple(s * (c[i] + p32[i]) for i in range(3)))
                truth = tuple(exact[i] + t[i] - cam[i] for i in range(3))
                worst_precise = max(worst_precise, max(abs(got[i] - truth[i]) for i in range(3)))
                # Base path: absolute position rounded to float32 first, camera subtracted last.
                absolute = tuple(_f32(exact[i] + t[i]) for i in range(3))
                naive = tuple(absolute[i] - _f32(cam[i]) for i in range(3))
                worst_naive = max(worst_naive, max(abs(naive[i] - truth[i]) for i in range(3)))
            self.assertLessEqual(worst_precise, 4.0e-6, f"base {base}")
            if base == 0.0:
                self.assertLess(worst_naive, 1.0e-4)
            if base >= 100000.0:
                self.assertGreater(worst_naive, 1.0e-3, "the absolute float path must be visibly wrong here")

    def test_identity_placement_is_a_plain_float_add(self) -> None:
        program = _camera_relative_program()
        vec3, vec4, uint = program.namespace["vec3"], program.namespace["vec4"], program.namespace["uint"]
        flags = uint(0x2 | 0x4 | 0x8)  # rotation, scale, translation identity
        local = (1.25, -2.5, 0.75)
        offset = (-3.5, 0.25, -10.0)
        got = program.fn("gs_hlod_camera_relative_position")(vec3(*local), flags, vec4(0.0, 0.0, 0.0, 1.0), 7.0, vec3(*offset)).c
        # Identity flags skip rotation and scale entirely (a non-unit scale value must not leak in).
        self.assertEqual(got, [_f32(local[i] + offset[i]) for i in range(3)])

    def test_instance_translation_is_not_added_twice(self) -> None:
        # T lives inside camera_offset. The function has no translation parameter at all.
        signature = re.search(r"gs_hlod_camera_relative_position\(([^)]*)\)", CAMERA_RELATIVE.read_text(encoding="utf-8"))
        self.assertIsNotNone(signature)
        self.assertNotIn("translation", signature.group(1))

    def test_origin_zero_matches_the_base_formulation_within_reassociation(self) -> None:
        # Base: view = V * (R s (p + c_f) + T, 1) with V = R_v (x - cam) (translation -R_v cam).
        # C2:   view = R_v * (R s p + (R s c + T - cam)). Same value, different association. NOT a float32
        # emulation of the shader: glsl_host_eval runs every operation in Python double; only the storage values
        # (positions, offset) and the old formulation's intermediates are rounded to float32 by this test. This is an
        # algebra check (the two formulations agree up to the rounding the test injects), not a measurement of GPU
        # float behaviour; that belongs to the end-of-stack GPU gate.
        program = _camera_relative_program()
        vec3, vec4, uint = program.namespace["vec3"], program.namespace["vec4"], program.namespace["uint"]
        fn = program.fn("gs_hlod_camera_relative_position")
        q = (0.0, 0.0, 0.0, 1.0)
        rv = _quat_axis_angle((0.2, 1.0, 0.1), 0.4)
        cam = (2.0, 1.5, 8.0)
        c = (3.25, 0.5, -4.0)
        offset = tuple(_f32(c[i] - cam[i]) for i in range(3))
        worst_rel = 0.0
        points = [(-3.0 + 0.37 * i, 1.1 * math.sin(i), 2.0 - 0.21 * i) for i in range(40)]
        for p in points:
            p32 = tuple(_f32(v) for v in p)
            new_pos = fn(vec3(*p32), uint(0x2 | 0x4 | 0x8), vec4(*q), 1.0, vec3(*offset)).c
            new_view = _rotate(rv, tuple(_f32(v) for v in new_pos))
            old_world = tuple(_f32(p32[i] + _f32(c[i])) for i in range(3))
            old_view = _rotate(rv, tuple(_f32(old_world[i] - cam[i]) for i in range(3)))
            scale = max(abs(v) for v in (*old_world, *cam, *p32, 1.0))
            worst_rel = max(worst_rel, max(abs(new_view[i] - old_view[i]) for i in range(3)) / scale)
        self.assertLessEqual(worst_rel, 4.0e-7)

    def test_view_transform_drops_the_translation_only_for_hlod(self) -> None:
        hlod = _camera_relative_program(True)
        plain = _camera_relative_program(False)
        self.assertEqual(hlod.macros["GS_POSITION_FRAME_W"], "0.0")
        self.assertEqual(plain.macros["GS_POSITION_FRAME_W"], "1.0")

    def test_consumers_are_wired_to_the_frame(self) -> None:
        depth = (COMPUTE_DIR / "depth_compute.glsl").read_text(encoding="utf-8")
        binning = (SHADERS_DIR / "tile_binning.glsl").read_text(encoding="utf-8")
        for name, text in (("depth_compute", depth), ("tile_binning", binning)):
            # The node centre in ChunkMetaGPU is no longer a shader input.
            self.assertNotRegex(text, r"node_center_[xyz]", name)
            # Every use of a view matrix on a position goes through the frame's w.
            self.assertNotRegex(text, r"view_matrix\s*\*\s*vec4\([^)]*,\s*1\.0\)", name)
            self.assertIn("gs_hlod_camera_relative_position", text, name)
            self.assertIn("frame_anchor", text, name)
            self.assertIn("frame_camera", text, name)
        # The distance cull and the SH view direction measure from the frame's camera, not from the uniform.
        self.assertNotRegex(binning, r"camera_position\.xyz\s*-\s*g\.position")
        self.assertNotRegex(binning, r"g\.position\s*-\s*params\.camera_position")
        self.assertNotRegex(depth, r"world_position\s*-\s*params\.camera_position_ortho")
        # Wind phase and effector spheres take the anchor (the deformation functions are outside the evaluator's
        # subset: ternaries, continue, pow/sin, so this part is a source check).
        deformation = (INCLUDES_DIR / "gs_deformation.glsl").read_text(encoding="utf-8")
        self.assertIn("gs_wind_displacement(world_position + frame_anchor", deformation)
        self.assertIn("effector_sphere.xyz -= frame_anchor", deformation)


class ShadowCasterCurrentRowsTests(unittest.TestCase):
    """P3: run the offset expression wired into the real caster main, including its old-order control."""

    def _offset_program(self):
        source = (SHADERS_DIR / "gs_shadow_caster.glsl").read_text(encoding="utf-8")
        main = source[source.index("void main() {"):]
        match = re.search(r"vec3 frame_position\s*=\s*gs_hlod_camera_relative_position\(\s*local_position,\s*"
                          r"instance_flags,\s*instance\.rotation,\s*uniform_scale,\s*(.*?)\);", main, re.S)
        self.assertIsNotNone(match, "caster position consumer disappeared")
        expression = match.group(1)
        for original, parameter in (("drawn.instance_id", "row"), ("drawn.camera_offset.xyz", "drawn_offset"),
                                    ("instance.translation_scale.xyz", "translation"),
                                    ("deformation_params.frame_anchor.xyz", "frame_camera")):
            expression = expression.replace(original, parameter)
        helper = re.search(r"vec3 gs_caster_camera_offset\([^{}]+\)\s*\{.*?\n\}", source, re.S)
        # Before P3 the actual expression is simply drawn.camera_offset.xyz. Evaluate it too:
        # the moving-row assertion below must go RED numerically, not error on a missing new helper.
        return glsl.GlslProgram((helper.group(0) if helper else "") +
                               "\nvec3 wired_offset(uint row, vec3 drawn_offset, vec3 translation, vec3 frame_camera) {"
                               "return " + expression + "; }")

    def _positions(self, previous_camera, current_camera, current_row, previous_row, *, rows_before_shadow=True):
        offset_program = self._offset_program()
        vec3 = offset_program.namespace["vec3"]
        current_q, current_scale, current_translation = current_row
        q, scale, translation = current_row if rows_before_shadow else previous_row
        previous_translation = previous_row[2]
        drawn_offset = tuple(previous_translation[i] - previous_camera[i] for i in range(3))
        offset = offset_program.fn("wired_offset")(glsl.U32(1), vec3(*drawn_offset),
                                                   vec3(*translation), vec3(*previous_camera))
        camera_program = _camera_relative_program()
        v3, v4 = camera_program.namespace["vec3"], camera_program.namespace["vec4"]
        local = (0.25, -0.5, 0.125)
        position = camera_program.fn("gs_hlod_camera_relative_position")(
            v3(*local), glsl.U32(0), v4(*q), scale, v3(*offset.c)).c
        caster_world = tuple(position[i] + previous_camera[i] for i in range(3))
        # The colour view forms this frame's offset against its own camera.
        colour_offset = tuple(current_translation[i] - current_camera[i] for i in range(3))
        colour = camera_program.fn("gs_hlod_camera_relative_position")(
            v3(*local), glsl.U32(0), v4(*current_q), current_scale, v3(*colour_offset)).c
        colour_world = tuple(colour[i] + current_camera[i] for i in range(3))
        return caster_world, colour_world

    def _assert_same_frame(self, caster, colour):
        for actual, expected in zip(caster, colour):
            self.assertAlmostEqual(actual, expected, places=6, msg="caster must use colour frame N, not frame N-1")

    def test_moving_rigid_row_matches_same_colour_frame_with_previous_list_camera(self):
        previous_row = (_quat_axis_angle((0.3, 1.0, -0.2), -0.2), 0.75, (-1.0, 2.0, -7.0))
        current_row = (_quat_axis_angle((0.3, 1.0, -0.2), 0.7), 1.5, (1.0, 3.0, -6.0))
        for cameras in (((0.0, 0.0, 0.0), (0.0, 0.0, 0.0)), ((17.0, 2.0, -4.0), (18.0, 3.0, -2.0))):
            with self.subTest(cameras=cameras):
                self._assert_same_frame(*self._positions(*cameras, current_row, previous_row))

    def test_forcing_rows_after_shadow_fails_the_same_frame_assertion(self):
        previous_row = (_quat_axis_angle((0.3, 1.0, -0.2), -0.2), 0.75, (-1.0, 2.0, -7.0))
        current_row = (_quat_axis_angle((0.3, 1.0, -0.2), 0.7), 1.5, (1.0, 3.0, -6.0))
        with self.assertRaises(AssertionError):
            self._assert_same_frame(*self._positions((17.0, 2.0, -4.0), (18.0, 3.0, -2.0),
                                                    current_row, previous_row, rows_before_shadow=False))

    def test_world_keeps_previous_draw_offset_instead_of_instance_translation(self):
        program = self._offset_program()
        vec3 = program.namespace["vec3"]
        drawn = (-2.25, 1.5, -8.0)
        got = program.fn("wired_offset")(glsl.U32(0), vec3(*drawn), vec3(123.0), vec3(19.0))
        self.assertEqual(got.c, list(drawn), "world centres are encoded only in the previous draw list")

    def test_current_rows_refresh_is_wired_before_light_cache_decisions_and_shadow_plan(self):
        host = (ROOT / "modules/gaussian_splatting/renderer/gaussian_splat_renderer.cpp").read_text(encoding="utf-8")
        collect = host[host.index("void GaussianSplatRenderer::collect_hlod_shadow_refresh_owners("):
                       host.index("bool GaussianSplatRenderer::_render_hlod_shadow_casters(")]
        cast = host[host.index("bool GaussianSplatRenderer::_render_hlod_shadow_casters("):
                    host.index("bool GaussianSplatRenderer::render_shadow_depth_map(")]
        self.assertIn("refresh_hlod_shadow_rows()", collect, "positional cache must observe current rows before deciding reuse")
        self.assertIn("refresh_hlod_shadow_rows()", cast, "directional/first shadow pass must upload current rows")
        self.assertLess(collect.index("refresh_hlod_shadow_rows()"), collect.index("index.rebuild("))
        self.assertLess(cast.index("refresh_hlod_shadow_rows()"), cast.index("plan_pass("))
        self.assertIn("current_rows_refusal(", host, "row-key/asset mismatches must gate the real shadow submission")
        self.assertIn("Refusal::ROWS_MISMATCH", host)

    def test_shadow_and_colour_reuse_one_row_snapshot_per_server_frame(self):
        renderer = ROOT / "modules/gaussian_splatting/renderer"
        host = (renderer / "gaussian_splat_renderer.cpp").read_text(encoding="utf-8")
        publisher = (renderer / "resident_instance_contract_publisher.cpp").read_text(encoding="utf-8")
        shadow = host[host.index("gs_shadow_caster::Refusal GaussianSplatRenderer::refresh_hlod_shadow_rows()"):
                      host.index("void GaussianSplatRenderer::collect_hlod_shadow_refresh_owners(")]
        colour = publisher[publisher.index("bool GaussianSplatRenderer::refresh_hlod_instance_rows("):
                           publisher.index("uint32_t GaussianSplatRenderer::get_hlod_view_splat_cap()")]
        for name, body in (("shadow", shadow), ("colour", colour)):
            self.assertRegex(body, r"if\s*\(\s*hlod_shadow_rows_latched\(\)\s*\)\s*\{[^{}]*\breturn\b",
                             name + ": a late director edit must not change this frame's already shadowed rows")
            self.assertLess(body.index("hlod_shadow_rows_latched()"), body.index("GaussianSplatSceneDirector::get_singleton()"))
        # PR-11a-3c1: the colour rows are built through the admitted-set helper (refused objects left out), which wraps
        # build_hlod_instance_rows_for_renderer().
        self.assertLess(colour.index("hlod_shadow_rows_latched()"), colour.index("hlod_build_admitted_rows("))
        self.assertLess(colour.index("hlod_shadow_rows_latched()"), colour.index("rd->buffer_update("))
        # #1545, commit before latch: a pending rebuild refuses the rows before any latch stamp or row upload, so the colour
        # publication commits it instead of refusing the route over an already latched contract.
        pending = re.search(r"hlod_prepared_contract_change\(\)\.action\s*!=\s*gs_hlod_bundle::ContractChangeAction::ROWS_ONLY\)\s*\{"
                            r"[^{}]*return\s+refuse\(gs_shadow_caster::Refusal::BUNDLE_CHANGED\);", shadow)
        self.assertIsNotNone(pending, "a pending contract rebuild must refuse the shadow rows before they latch")
        self.assertLess(pending.start(), shadow.index("state.hlod_shadow_rows_server_frame ="))
        self.assertLess(pending.start(), shadow.index("refresh_hlod_instance_rows(&upload_refusal)"))
        self.assertIn("bool GaussianSplatRenderer::hlod_shadow_rows_latched() const", host)
        self.assertIn("rows_frame_latched(", host, "real latch must use the tested frame/bundle predicate")

    def test_changed_latched_contract_clears_bindings_and_cannot_fall_through_to_fresh_canonical_rows(self):
        publisher = (ROOT / "modules/gaussian_splatting/renderer/resident_instance_contract_publisher.cpp").read_text(encoding="utf-8")

        def block_after(pattern, source):
            match = re.search(pattern + r"\s*\{", source)
            self.assertIsNotNone(match, "missing terminal refusal block: " + pattern)
            start = match.end() - 1
            depth = 1
            cursor = start + 1
            while cursor < len(source) and depth:
                depth += (source[cursor] == "{") - (source[cursor] == "}")
                cursor += 1
            self.assertEqual(depth, 0, "unterminated refusal block")
            return source[start + 1:cursor - 1], start

        attempt = publisher.index("try_publish_hlod_resident_contract(hlod_reason);")
        outer = publisher[attempt:]
        # PR-11a-3b-2 (B3): the publication returns an Outcome; the terminal shadow refusal is decided by the pure
        # gs_hlod_route_exit::refuses_shadow_rows(outcome, latched, colour_refused), pinned below and in the CPU doctest
        # "the route exit maps every refusal to brake, refusal or route change".
        refusal, position = block_after(r"if\s*\(\s*gs_hlod_route_exit::refuses_shadow_rows\(\s*hlod_outcome,\s*"
                                        r"p_renderer->hlod_shadow_rows_latched\(\),\s*"
                                        r"p_renderer->hlod_shadow_colour_refused\(\)\s*\)\s*\)", outer)
        exit_header = (ROOT / "modules/gaussian_splatting/renderer/hlod_route_exit.h").read_text(encoding="utf-8")
        predicate, _ = block_after(r"inline\s+bool\s+refuses_shadow_rows\(Outcome\s+p_outcome,\s*bool\s+p_shadow_rows_latched,\s*"
                                   r"bool\s+p_shadow_colour_refused\)", exit_header)
        self.assertRegex(predicate, r"if\s*\(\s*p_shadow_colour_refused\s*\|\|\s*p_outcome\s*==\s*Outcome::SHADOW_ROWS_REFUSED\s*\)\s*\{\s*"
                                    r"return\s+true;\s*\}\s*return\s+p_outcome\s*!=\s*Outcome::PUBLISHED\s*&&\s*p_shadow_rows_latched;",
                         "a colour refusal, a shadow-row refusal, or any unpublished latched frame must refuse the shadow rows")
        self.assertIn("clear_instance_pipeline_buffers();", refusal, "terminal refusal must discard a previously bound contract")
        self.assertRegex(refusal, r"return\s+false\s*;")
        self.assertLess(refusal.index("clear_instance_pipeline_buffers();"), refusal.index("return false;"))
        self.assertLess(position, outer.index("hlod_edit_committed_here()"), "edited-world fallback must not bypass terminal refusal")
        self.assertLess(position, outer.index("resident_atlas_override_mb"), "canonical fallback must not pack fresh rows after refusal")

        # PR-11a-3b-1: the publication runs as attempts (a same-frame rebuild retries once); the refusal lives in the attempt,
        # and the outer publication must hand an attempt's result back unchanged when it does not retry.
        outer_body, _ = block_after(r"GaussianSplatRenderer::HlodPublishOutcome\s+GaussianSplatRenderer::try_publish_hlod_resident_contract\(String &r_reason\)", publisher)
        handback = re.search(r"const\s+Outcome\s+result\s*=\s*try_publish_hlod_resident_contract_attempt\(r_reason,\s*true,\s*retry\);"
                             r"\s*if\s*\(\s*!retry\s*\)\s*\{\s*return\s+(result|latch\(result\));\s*\}", outer_body)
        self.assertIsNotNone(handback, "the outer publication must return the attempt's result when it does not retry")
        if handback.group(1) != "result":
            # PR-11a-3c4: the hand-back passes through the brake backoff latch, which records the brake and must return
            # the outcome it is given, unchanged, on every path (no other return, no write to it).
            latch_body, _ = block_after(r"const\s+auto\s+latch\s*=\s*\[&\]\(Outcome\s+p_result\)", outer_body)
            returns = re.findall(r"\breturn\b[^;]*;", latch_body)
            self.assertTrue(returns, "the backoff latch must return the outcome it is given")
            for statement in returns:
                self.assertRegex(statement, r"^return\s+p_result\s*;$", "the backoff latch must hand the outcome back unchanged")
            self.assertNotRegex(latch_body, r"\bp_result\s*(?:[-+*/|&^]?=(?!=)|\+\+|--)",
                                "the backoff latch must not change the outcome it hands back")
        for method, result in (("idle_hlod_bundle", "false"), ("publish_hlod_bundle", "false"),
                               ("try_publish_hlod_resident_contract_attempt", "Outcome::SHADOW_ROWS_REFUSED")):
            body, _ = block_after(r"(?:bool|GaussianSplatRenderer::HlodPublishOutcome)\s+GaussianSplatRenderer::" + method + r"\([^{}]*\)", publisher)
            guard, _ = block_after(r"if\s*\(\s*hlod_shadow_colour_refused\(\)\s*\|\|\s*"
                                   r"\(hlod_shadow_rows_latched\(\)\s*&&\s*change\.action\s*!=\s*"
                                   r"gs_hlod_bundle::ContractChangeAction::ROWS_ONLY\)\s*\)", body)
            self.assertIn('"hlod_shadow_rows_contract_changed_within_frame"', guard)
            marker = "state.hlod_shadow_rows_contract_refused_frame = state.hlod_shadow_rows_server_frame;"
            self.assertIn(marker, guard, method + ": nested return-zero paths need a terminal signal lasting this RS frame")
            stamp, _ = block_after(r"if\s*\(\s*!hlod_shadow_colour_refused\(\)\s*\)", guard)
            self.assertIn(marker, stamp, method + ": repeated refusal must preserve a frame retained across resource release")
            self.assertIn("clear_instance_pipeline_buffers();", guard,
                          method + ": ignored prepare failure must not leave a stale contract bound")
            self.assertRegex(guard, r"return\s+" + re.escape(result) + r"\s*;")
            self.assertLess(guard.index(marker), guard.index("clear_instance_pipeline_buffers();"))
            self.assertLess(guard.index("clear_instance_pipeline_buffers();"), guard.index("return " + result + ";"))

        host = (ROOT / "modules/gaussian_splatting/renderer/gaussian_splat_renderer.cpp").read_text(encoding="utf-8")
        getter, _ = block_after(r"bool\s+GaussianSplatRenderer::hlod_shadow_colour_refused\(\)\s+const", host)
        # The server frame is read through gs_live_rasterizer(), which returns null when no RenderingServer is live.
        self.assertRegex(getter, r"(?:gs_live_rasterizer\(\)->get_frame_number\(\)\s*==\s*state\.hlod_shadow_rows_contract_refused_frame|"
                                r"state\.hlod_shadow_rows_contract_refused_frame\s*==\s*gs_live_rasterizer\(\)->get_frame_number\(\))")
        self.assertIn("return RenderingServer::get_singleton() ? RSG::rasterizer : nullptr;", host)

    def test_release_retains_same_frame_refusal_before_destroying_the_latched_bundle(self):
        publisher = (ROOT / "modules/gaussian_splatting/renderer/resident_instance_contract_publisher.cpp").read_text(encoding="utf-8")
        match = re.search(r"void GaussianSplatRenderer::release_hlod_resources\(bool p_renderer_teardown\)\s*\{(.*?)\n\}", publisher, re.S)
        self.assertIsNotNone(match)
        release = match.group(1)
        # Renderer teardown may outlive RSG::rasterizer (freed without nulling): it neither retains a refusal nor
        # publishes a snapshot that reads the server frame. Every other release keeps the retention below.
        self.assertIn("p_renderer_teardown ? UINT64_MAX :", release)
        self.assertIn("if (!p_renderer_teardown) {\n        publish_hlod_shadow_rows_snapshot();", release)
        retained = re.search(r"retained_refusal_frame\(\s*hlod_shadow_rows_latched\(\),\s*hlod_shadow_colour_refused\(\),\s*"
                             r"state\.hlod_shadow_rows_server_frame,\s*state\.hlod_shadow_rows_contract_refused_frame\)", release)
        self.assertIsNotNone(retained, "resource teardown must capture this frame's terminal refusal before clearing its latch")
        self.assertLess(retained.start(), release.index("release_hlod_bundle("))
        self.assertLess(retained.start(), release.index("state.hlod_shadow_rows_server_frame = UINT64_MAX;"))
        self.assertIn("state.hlod_shadow_rows_contract_refused_frame = refused_frame;", release)

    def test_edited_world_release_cannot_escape_through_final_canonical_fallback(self):
        publisher = (ROOT / "modules/gaussian_splatting/renderer/resident_instance_contract_publisher.cpp").read_text(encoding="utf-8")
        outer = publisher[publisher.index("try_publish_hlod_resident_contract(hlod_reason);"):]
        match = re.search(r"if\s*\(\s*p_renderer->hlod_shadow_rows_latched\(\)\s*\|\|\s*"
                          r"p_renderer->hlod_shadow_colour_refused\(\)\s*\)\s*\{", outer)
        self.assertIsNotNone(match, "an edited-world release after the first refusal check must still block canonical fallback")
        self.assertGreater(match.start(), outer.index("switch (gs_hlod_route_exit::exit_for(hlod_outcome))"))
        self.assertLess(match.start(), outer.index("resident_atlas_override_mb"))
        self.assertLess(match.start(), outer.index("LocalVector<ResidentAssetDescriptor> assets;"))
        start = match.end() - 1
        depth, cursor = 1, start + 1
        while cursor < len(outer) and depth:
            depth += (outer[cursor] == "{") - (outer[cursor] == "}")
            cursor += 1
        self.assertEqual(depth, 0)
        guard = outer[start + 1:cursor - 1]
        self.assertIn("clear_instance_pipeline_buffers();", guard)
        self.assertRegex(guard, r"return\s+false\s*;")
        self.assertLess(guard.index("clear_instance_pipeline_buffers();"), guard.index("return false;"))

    def test_rows_oracles_remain_linked_and_selected_by_required_lanes(self):
        renderer_module = ROOT / "modules/gaussian_splatting"
        compiled = (renderer_module / "SCsub").read_text(encoding="utf-8")
        anchors = (renderer_module / "tests/test_gaussian_splatting.h").read_text(encoding="utf-8")
        self.assertIn('add_source_files(module_sources, "tests/*.cpp")', compiled)
        for stem in ("test_hlod_shadow_casters", "test_hlod_runtime_gpu_identity"):
            self.assertIn(stem + "_cpp_force_link_anchor = " + stem + "_cpp_force_link();", anchors)
        gpu_source = (renderer_module / "tests/test_hlod_runtime_gpu_identity.cpp").read_text(encoding="utf-8")
        names = re.findall(r'TEST_CASE\("([^"\n]+)"\)', gpu_source)
        moving = [name for name in names if "noncontiguous page placement preserves drawn pixels and corrupted mapping changes them (#1514)" in name]
        self.assertEqual(len(moving), 1, "required moving-caster oracle disappeared")
        spec = importlib.util.spec_from_file_location("_p3_gpu_harness", ROOT / "tests/ci/run_gpu_harness.py")
        self.assertIsNotNone(spec)
        harness = importlib.util.module_from_spec(spec)
        sys.modules[spec.name] = harness
        spec.loader.exec_module(harness)
        batches = [batch for batch in harness.BATCHES if batch.name == "GpuSorting"]
        self.assertEqual(len(batches), 1)
        self.assertIn("GpuSorting", harness.REQUIRED_BATCHES, "moving-caster GPU oracle must fail a REQUIRED lane")
        def matches(pattern):
            # doctest wildcards treat brackets literally (fnmatch does not).
            return re.fullmatch(re.escape(pattern).replace(r"\*", ".*").replace(r"\?", "."), moving[0], re.I) is not None
        self.assertTrue(any(matches(pattern) for pattern in batches[0].filters))
        self.assertFalse(any(matches(pattern) for pattern in batches[0].excludes))
        runner = (ROOT / "tests/ci/run_module_tests.py").read_text(encoding="utf-8")
        self.assertRegex(runner, r"\(\s*True,\s*_run_shader_host_numerics_guard,")
        self.assertRegex(runner, r'"GaussianSplatting \[HLOD\]",\s*\("\*GaussianSplatting\*\]\[HLOD\]\*",\),\s*\([^()]*\),\s*True,')


class ShadowCasterPerspectiveTests(unittest.TestCase):
    """Evaluate the caster's real quotient rule; also check that its three consumers are wired in."""

    def test_perspective_jacobian_matches_projected_finite_differences(self) -> None:
        text = (SHADERS_DIR / "gs_shadow_caster.glsl").read_text(encoding="utf-8")
        match = re.search(r"vec3 gs_caster_perspective_gradient\([^{}]+\)\s*\{[^{}]+\}", text)
        self.assertIsNotNone(match, "the caster still uses an orthographic Jacobian for positional lights")
        program = glsl.GlslProgram(match.group(0))
        gradient = program.fn("gs_caster_perspective_gradient")
        vec3 = program.namespace["vec3"]
        # Rows of a rotated, translated perspective clip transform. Include both UV and reverse-Z depth rows,
        # at unequal distances and off-axis points so dropping either /w or the quotient's w derivative fails.
        rows = ((1.1, 0.2, -0.3), (-0.1, -0.8, 0.25), (0.002, -0.003, 0.006))
        offsets = (0.7, -0.2, 0.08)
        w_row, w_offset = (0.2, -0.3, -0.9), 2.0
        failures_without_divide = failures_without_w_derivative = 0
        for point in ((0.4, 0.7, -2.0), (-1.2, 0.3, -7.0), (2.1, -1.7, -13.0)):
            clip_w = sum(a * b for a, b in zip(w_row, point)) + w_offset
            for row, offset in zip(rows, offsets):
                ndc = (sum(a * b for a, b in zip(row, point)) + offset) / clip_w
                actual = gradient(vec3(*row), vec3(*w_row), ndc, clip_w).c
                for axis in range(3):
                    step = 1.0e-4
                    def sample(delta: float) -> float:
                        shifted = tuple(value + (delta if i == axis else 0.0) for i, value in enumerate(point))
                        return ((sum(a * b for a, b in zip(row, shifted)) + offset)
                                / (sum(a * b for a, b in zip(w_row, shifted)) + w_offset))
                    expected = (sample(step) - sample(-step)) / (2.0 * step)
                    self.assertAlmostEqual(actual[axis], expected, delta=1.0e-7)
                    failures_without_divide += abs(row[axis] - expected) > 1.0e-5
                    failures_without_w_derivative += abs(row[axis] / clip_w - expected) > 1.0e-5
        self.assertGreater(failures_without_divide, 0)
        self.assertGreater(failures_without_w_derivative, 0)

    def test_beyond_side_agrees_with_the_points_of_the_ellipsoid(self) -> None:
        """The shader's side test against the definition: no point of the support ellipsoid is on the near side."""
        text = (SHADERS_DIR / "gs_shadow_caster.glsl").read_text(encoding="utf-8")
        match = re.search(r"bool gs_caster_beyond_side\([^{}]+\)\s*\{[^{}]+\}", text)
        self.assertIsNotNone(match, "the caster no longer rejects splats beside a perspective view")
        program = glsl.GlslProgram(match.group(0))
        beyond = program.fn("gs_caster_beyond_side")
        vec3 = program.namespace["vec3"]

        class Mat3:
            """The evaluator has no matrices and no dot(): these two are given, everything else is the shader's text."""

            def __init__(self, rows: list) -> None:
                self.rows = rows

            def __mul__(self, vector):
                return vec3(*(sum(a * b for a, b in zip(row, vector.c)) for row in self.rows))

        program.namespace["dot"] = lambda a, b: sum(x * y for x, y in zip(a.c, b.c))
        # Points of the unit sphere, evenly spread; the ellipsoid is their image under extent * (axes scaled by sigma).
        sphere = []
        for i in range(4000):
            h = 1.0 - (2.0 * i + 1.0) / 4000.0
            a = i * math.pi * (3.0 - math.sqrt(5.0))
            q = math.sqrt(1.0 - h * h)
            sphere.append((q * math.cos(a), h, q * math.sin(a)))
        s, c = math.sin(0.7), math.cos(0.7)
        axes = ((c, s, 0.0), (-s * 0.6, c * 0.6, 0.8), (s * 0.8, -c * 0.8, 0.6))
        taken = rejected = near_misses = 0
        for sigmas in ((0.1, 0.1, 0.1), (0.4, 0.02, 0.02), (0.3, 0.3, 0.005)):
            root = [[axes[k][r] * sigmas[k] for k in range(3)] for r in range(3)]
            cov = [[sum(root[r][k] * root[t][k] for k in range(3)) for t in range(3)] for r in range(3)]
            for plane in ((1.0, 0.0, 0.0), (0.2, -0.9, 0.4), (-0.7, 0.1, -0.7)):
                for extent in (0.5, 1.177):
                    reach = max(extent * sum(plane[r] * sum(root[r][k] * p[k] for k in range(3)) for r in range(3)) for p in sphere)
                    for factor in (-1.5, -1.02, -0.98, 0.0, 1.0):
                        actual = bool(beyond(factor * reach, vec3(*plane), Mat3(cov), extent))
                        self.assertEqual(actual, factor * reach + reach < 0.0, (sigmas, plane, extent, factor))
                        rejected += actual
                        taken += not actual
                        # The centre alone would drop a splat that still reaches the view.
                        near_misses += factor < 0.0 and not actual
        self.assertTrue(taken and rejected and near_misses)
        # All four sides of the view, before the linearised footprint.
        calls = [m.start() for m in re.finditer(r"\|\|\s*gs_caster_beyond_side\(|if \(gs_caster_beyond_side\(", text)]
        self.assertEqual(len(calls), 4)
        self.assertLess(max(calls), text.index("jx = gs_caster_perspective_gradient("))

    def test_perspective_shader_and_host_mode_are_wired(self) -> None:
        shader = (SHADERS_DIR / "gs_shadow_caster.glsl").read_text(encoding="utf-8")
        renderer = ROOT / "modules" / "gaussian_splatting" / "renderer"
        host = (renderer / "gs_shadow_caster.cpp").read_text(encoding="utf-8")
        hook = (renderer / "gaussian_splat_renderer.cpp").read_text(encoding="utf-8")
        for axis in ("x", "y", "z"):
            self.assertIsNotNone(re.search(rf"j{axis}\s*=\s*gs_caster_perspective_gradient\([^;]+ndc\.{axis}, clip\.w\)", shader),
                                 f"perspective {axis} gradient consumer is disconnected")
        self.assertTrue("bool perspective = params.counts.z == 2u;" in shader, "shader perspective mode missing")
        self.assertTrue("perspective && clip.w <= 1e-6" in shader, "perspective behind-light rejection missing")
        self.assertTrue("p_inputs.perspective ? 2u : (p_inputs.pancake ? 1u : 0u)" in host, "host mode encoding changed")
        self.assertTrue("inputs.perspective = !r_result.light_pass.orthographic;" in hook, "hook perspective selection missing")
        self.assertTrue("inputs.pancake = !inputs.perspective;" in hook, "positional pancake disabling missing")
        self.assertTrue("sizeof(ShadowCasterPushConstant) == 112" in host, "host packet size changed")
        # Both stages must agree on the 112-byte layout (BV-17 added the atlas record count); no new bindings or include
        # inputs are needed.
        blocks = re.findall(r"layout\(push_constant, std430\) uniform Params\s*\{([^}]+)\}", shader)
        self.assertEqual(len(blocks), 2)
        layouts = [re.findall(r"\b(mat4|vec4|uvec4)\s+(\w+)\s*;", block) for block in blocks]
        self.assertEqual(layouts, [[("mat4", "light_from_frame"), ("vec4", "viewport"), ("uvec4", "counts"), ("uvec4", "atlas")]] * 2)

    def test_hlod_cube_shader_consumer_runs_before_shared_cube_copy(self) -> None:
        forward = (ROOT / "servers/rendering/renderer_rd/forward_clustered/render_forward_clustered.cpp").read_text(encoding="utf-8")
        start = forward.index("void RenderForwardClustered::_render_shadow_pass(")
        body = forward[start:forward.index("void RenderForwardClustered::_render_shadow_begin()", start)]
        self.assertTrue("GaussianShadowRoute::HLOD" in body, "cube-only lights still cannot reach the HLOD shader")
        mesh_end = body.index("_render_shadow_end();")
        submit = body.index("_gaussian_shadow_dispatch(")
        copy = body.index("copy_effects->copy_cubemap_to_dp(")
        camera_reset = body.index("light_instance_set_shadow_transform(p_light, Projection()")
        self.assertLess(mesh_end, submit)
        self.assertLess(submit, copy)
        self.assertLess(copy, camera_reset)
        self.assertTrue("p_render_data->render_shadows[index].light == p_light" in body, "cube faces mix light IDs")
        self.assertTrue("}, GaussianShadowRoute::CANONICAL);" in forward[:start], "late replay still includes HLOD")
        cull = (ROOT / "servers/rendering/renderer_scene_cull.cpp").read_text(encoding="utf-8")
        self.assertNotIn("has_hlod_shadow_owner", cull, "a visible owner must not dirty every positional light")
        self.assertRegex(cull, r"if \(gs_shadow_update.refresh\)\s*\{[^{}]*light->last_version\+\+;\s*\}\s*#endif\s*bool redraw = .*shadow_atlas_update_light")


class HlodPositionalRefreshTests(unittest.TestCase):
    """P1c: execute host geometry/decision and pin spatial, anchor-free key wiring; strict native cases exercise state."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.renderer = ROOT / "modules/gaussian_splatting/renderer"
        cls.source = (cls.renderer / "hlod_shadow_refresh.h").read_text(encoding="utf-8")
        decision = re.search(r"inline bool needs_refresh\([^{}]+\)\s*\{[^{}]+\}", cls.source)
        if decision is None:
            raise AssertionError("missing production refresh predicate")
        cls.decision = staticmethod(glsl.GlslProgram(decision.group(0).replace("inline ", "")).fn("needs_refresh"))
        geometry = re.search(r"inline bool sphere_intersects_bounds\([^{}]+\)\s*\{([^{}]+)\}", cls.source)
        if geometry is None:
            raise AssertionError("missing production sphere/AABB test")
        # Flatten AABB's two vectors and substitute only host type/builtin names. Every arithmetic operation is real.
        body = geometry.group(1).replace("p_bounds.position", "p_min").replace("p_bounds.size", "p_size")
        body = body.replace("Vector3", "vec3").replace("real_t", "float").replace("MAX", "max")
        cls.geometry = glsl.GlslProgram("bool intersects(vec3 p_center, float p_radius, vec3 p_min, vec3 p_size) {" + body + "}")
        contained = re.search(r"inline bool sphere_contains_bounds\([^{}]+\)\s*\{([^{}]+)\}", cls.source)
        if contained is None:
            raise AssertionError("missing production cell-enclosure fast path")
        body = contained.group(1).replace("p_bounds.position", "p_min").replace("p_bounds.size", "p_size")
        body = body.replace("Vector3", "vec3").replace("real_t", "float").replace("MAX", "max").replace("Math::abs", "abs")
        cls.containment = glsl.GlslProgram("bool contains(vec3 p_center, float p_radius, vec3 p_min, vec3 p_size) {" + body + "}")
        prepare = cls.source[cls.source.index("inline LightUpdate prepare_light("):]
        removal = re.search(r"if \(([^\n]+)\) \{ update.refresh = true; \}", prepare)
        if removal is None:
            raise AssertionError("missing production observation-set change check")
        # Execute the production set-size condition, including its old empty-set exclusion in the RED control.
        condition = removal.group(1).replace("update.owners.is_empty()", "(current_count == 0u)")
        condition = condition.replace("update.owners.size()", "current_count").replace("p_state.last_pass.size()", "previous_count")
        cls.removal = staticmethod(glsl.GlslProgram(
            "bool removal_refresh(uint previous_count, uint current_count) { return " + condition + "; }").fn("removal_refresh"))

    def test_static_then_changed_or_animated_content(self) -> None:
        decide = self.decision
        self.assertTrue(decide(True, False, False, False), "first static pass")
        self.assertFalse(decide(True, True, False, False), "static next frame must reuse")
        self.assertTrue(decide(True, True, True, False), "published cut or transform changed")
        self.assertTrue(decide(True, True, False, True), "active casting-row deformation")
        for seen in (False, True):
            for changed in (False, True):
                for animated in (False, True):
                    self.assertFalse(decide(False, seen, changed, animated), "no owner intersection/non-HLOD")

    def test_omni_sphere_rejects_outside_range_and_includes_tangency(self) -> None:
        vec3 = self.geometry.namespace["vec3"]
        intersects = self.geometry.fn("intersects")
        bounds = (vec3(-1, -1, -1), vec3(2, 2, 2))
        for center, radius, expected in (((0, 0, 0), 0, True), ((3, 0, 0), 2, True),
                                          ((3.01, 0, 0), 2, False), ((2, 2, 2), 1, False),
                                          ((20, 0, 0), 2, False)):
            self.assertEqual(intersects(vec3(*center), radius, *bounds), expected)

    def test_hidden_owner_clears_once_after_a_committed_pass(self) -> None:
        self.assertTrue(self.removal(glsl.U32(1), glsl.U32(0)), "hidden/freed/noncasting/non-HLOD owner must clear its old map")
        self.assertFalse(self.removal(glsl.U32(0), glsl.U32(0)), "committing the empty observation set ends the refresh")

    def test_owner_moved_out_of_range_clears_once(self) -> None:
        vec3 = self.geometry.namespace["vec3"]
        intersects = self.geometry.fn("intersects")
        self.assertTrue(intersects(vec3(0, 0, 0), 2, vec3(-1, -1, -1), vec3(2, 2, 2)))
        self.assertFalse(intersects(vec3(0, 0, 0), 2, vec3(20, -1, -1), vec3(2, 2, 2)))
        self.assertTrue(self.removal(glsl.U32(1), glsl.U32(0)))
        self.assertFalse(self.removal(glsl.U32(0), glsl.U32(0)))

    def test_light_without_previous_observations_never_clears(self) -> None:
        self.assertFalse(self.removal(glsl.U32(0), glsl.U32(0)))
        self.assertFalse(self.decision(False, False, False, False))

    def test_refresh_pipeline_wiring_and_lifetime_are_connected(self) -> None:
        cull = (ROOT / "servers/rendering/renderer_scene_cull.cpp").read_text(encoding="utf-8")
        host = (self.renderer / "gaussian_splat_renderer.cpp").read_text(encoding="utf-8")
        publisher = (self.renderer / "resident_instance_contract_publisher.cpp").read_text(encoding="utf-8")
        self.assertNotIn("has_hlod_shadow_owner", cull)
        # Owner decision 34: the camera's slots, then every casting slot of the scenario (off-screen casters included).
        self.assertRegex(cull, r"collect_hlod_shadow_refresh_owners\(scene_cull_result\.gaussian_splats,\s*"
                         r"scene_cull_result\.gaussian_shadow_casters, gs_shadow_owners\)")
        self.assertLess(cull.index("gaussian_get_shadow_casters(scenario->self, scene_cull_result.gaussian_shadow_casters)"),
                        cull.index("collect_hlod_shadow_refresh_owners("))
        self.assertIn("prepare_hlod_shadow_light(light->instance, gs_shadow_owners,", cull)
        self.assertIn("ins->transform.origin, RSG::light_storage->light_get_param(ins->base, RS::LIGHT_PARAM_RANGE)", cull)
        self.assertIn("RS::LIGHT_PARAM_SPOT_ANGLE) : -1.0f", cull)
        self.assertRegex(cull, r"if \(gs_shadow_update.refresh\)\s*\{[^{}]*light->last_version\+\+;")
        self.assertRegex(cull, r"if \(max_shadows_used > gs_shadow_passes_before\)\s*\{\s*GaussianSplatRenderer::commit_hlod_shadow_light")
        self.assertLess(cull.index("forget_hlod_shadow_light(light->instance)"), cull.index("light_instance_free(light->instance)"))
        collect = host[host.index("void GaussianSplatRenderer::collect_hlod_shadow_refresh_owners("):host.index("bool GaussianSplatRenderer::_render_hlod_shadow_casters(")]
        for required in ("gaussian_get_casts_shadow(owner_rid)", "!renderer->uses_hlod_shadow_casters()",
                         "record.bundle_builds != state.hlod_bundle_builds", "record.draw_list_upload != state.hlod_draw_list_uploads",
                         "record.row_casts.size() != state.hlod_instance_row_data.instances.size()",
                         "owner.bounds = storage->gaussian_get_world_aabb(owner_rid)",
                         "if (!renderer->prepare_hlod_light_view_casters()) { continue; }",
                         "auto region_content = state.hlod_shadow_light_view.list;",
                         "owner.bounds.grow_by(state.hlod_shadow_owner_margin)",
                         "index.rebuild(region_content, state.hlod_shadow_light_record, rows, state.hlod_shadow_row_margins,",
                         "owner.content = &index", "indexed_renderers.has(renderer_key)", "indexed_renderers.insert(renderer_key)",
                         "owner.owner = renderer_key", "gs_shadow_refresh::enclosing_merge(owner.bounds, index.cells[0].bounds)"):
            self.assertIn(required, collect)
        # One-route PR-4: the per-row wind/effector margins and animation flags the index and the per-view caster lists
        # share are formed once per RS frame with the light views' list (prepare_hlod_light_view_casters), from the rows.
        prepare = host[host.index("bool GaussianSplatRenderer::prepare_hlod_light_view_casters("):host.index("gs_shadow_light_view::Caps GaussianSplatRenderer::hlod_light_view_caps(")]
        for required in ("gs_wind::wind_active_on_casting_row(wind, rows[row], casts)",
                         "effectors_active_on_casting_row(rows[row], casts, effects.effector_meta,",
                         "pack_deformation_effectors",
                         "frame_displacement_bound(wind, &rows[row], 1, effector_push",
                         "state.hlod_shadow_owner_margin = owner_margin;",
                         "gs_shadow_light_view::build_content(record, state.hlod_shadow_content,",
                         "state.hlod_shadow_face_cull.build(state.hlod_shadow_light_record, content.list, rows, row_margins, server_frame)"):
            self.assertIn(required, prepare)
        self.assertLess(host.index("bool GaussianSplatRenderer::prepare_hlod_light_view_casters("),
                        host.index("void GaussianSplatRenderer::collect_hlod_shadow_refresh_owners("))
        self.assertNotRegex(collect, r"owner\.revision\s*[+^|*/-]?=", "collector must not supply a global list key")
        self.assertIn("(p_meta[3] > 0.5f && (mask & (1u << slot)) == 0)", self.source)
        self.assertIn("if (!p_casts) { return false; }", self.source)
        self.assertIn("hlod_shadow_lights.erase(p_light.get_id())", host)
        self.assertIn("if (p_update.owners.is_empty()) { hlod_shadow_lights.erase(p_light.get_id()); return; }", host)
        self.assertIn("state.hlod_shadow_content.publish(caster, draws, geometry)", publisher)
        self.assertIn("outcome.records[i].version.content_revision", publisher)
        self.assertIn("outcome.records[i].version.bake_rule_revision", publisher)
        self.assertIn("g.payload = gs_shadow_refresh::hash_value(world_shadow_versions[i], source->source_epoch)", publisher)
        self.assertIn("geometry.chunk_key = k - region.assets[meta.asset_id - 1u].first_chunk", publisher)
        self.assertIn("g.bounds = gs_shadow_refresh::enclosing_bounds(lo, hi)", publisher)
        # Instance chunk geometry sits after the world's node-indexed entries; the world node count is the served source's
        # (0 in the objects-only bundle, ADR one-route section 12.7).
        self.assertIn("const uint32_t source_nodes = source.is_valid() ? uint32_t(source->nodes.size()) : 0u;", publisher)
        self.assertIn("state.hlod_relative.shadow_instance_geometry[chunk - source_nodes]", publisher)
        self.assertIn("p_world_records ? state.hlod_relative.draw_entries.ptr() : state.hlod_instance_draws.ptr()", publisher)
        self.assertNotIn("previous.camera ==", self.source)
        self.assertNotIn("equal_bytes(draws, casting_draws.ptr(), casting_draws.size())", self.source)
        self.assertNotIn("previous.draw_list_upload ==", self.source)
        runner = (ROOT / "tests/ci/run_module_tests.py").read_text(encoding="utf-8")
        self.assertRegex(runner, r"\(\s*True,\s*_run_shader_host_numerics_guard,")
        self.assertTrue(re.search(r'"GaussianSplatting \[HLOD\]",\s*\("\*GaussianSplatting\*\]\[HLOD\]\*",\),\s*\([^()]*\),\s*True,', runner),
                        "native HLOD regressions must remain in the strict host lane")

    def test_camera_and_whole_list_cannot_enter_per_light_key(self) -> None:
        self.assertIn("inline AABB record_bounds(", self.source, "P1c requires world-space per-record content")
        publish = self.source[self.source.index("struct PublishedContent {"):self.source.index("inline AABB record_bounds(")]
        self.assertIn("for (float &offset : draws[i].camera_offset) { offset = 0; }", publish)
        digest = self.source[self.source.index("inline uint64_t record_digest("):self.source.index("inline uint64_t row_digest(")]
        for forbidden in ("camera", "bundle_builds", "source_revision", "draw_list_upload", "instance_id", "content_revision", "p_draw.chunk_id"):
            self.assertNotIn(forbidden, digest)
        for required in ("p_geometry.chunk_key", "p_geometry.payload", "p_row_digest", "p_geometry.bounds"):
            self.assertIn(required, digest)
        prepare = self.source[self.source.index("inline LightUpdate prepare_light("):]
        self.assertIn("owner.revision = 0;", prepare)
        # One-route PR-4 (Codex P2 on #1575): the single admitted exception. A capped light view admits its casters in camera
        # order, so exactly that order joins the key, and only when the caps bind for this light's sphere.
        self.assertEqual(re.findall(r"owner\.revision\s*[+^|*/-]?=", prepare), ["owner.revision =", "owner.revision +="])
        self.assertIn("owner.revision += source.content->selection_digest(p_center, p_radius);", prepare)
        selection = self.source[self.source.index("inline uint64_t ContentIndex::selection_digest("):self.source.index("inline uint64_t record_digest(")]
        self.assertIn("if (!selection.may_cap() || cells.is_empty()) { return 0; }", selection)
        self.assertIn("if (count <= selection.max_objects && splats <= selection.max_splats) { return 0; }", selection)
        self.assertNotIn("camera", re.sub(r"//[^\n]*", "", selection), "the admission order enters as caster order, never as a camera position")
        self.assertNotIn("source.revision", prepare, "light-local digest must not mix in a whole-owner/list revision")
        self.assertIn("owner.animated = false;", prepare)
        self.assertIn("source.content->query(0, p_center, p_radius, owner.revision, owner.record_count, owner.animated)", prepare)
        self.assertIn("if (owner.record_count == 0) { continue; }", prepare)
        query = self.source[self.source.index("inline void ContentIndex::query("):self.source.index("inline uint64_t record_digest(")]
        self.assertIn("if (!sphere_intersects_bounds(p_center, p_radius, cell.bounds)) { return; }", query)
        self.assertIn("if (!sphere_intersects_bounds(p_center, p_radius, record.bounds)) { continue; }", query)
        self.assertIn("r_digest += record.digest;", query)
        self.assertIn("r_animated |= record.animated;", query)
        self.assertIn("if (sphere_contains_bounds(p_center, p_radius, cell.bounds))", query)
        for field in ("digest", "count", "animated"):
            self.assertIn("cell." + field, query)
        self.assertIn("root.add(record)", self.source)
        self.assertIn("cells[child].add(records[i])", self.source)
        self.assertIn("bounds = enclosing_merge(bounds, p_record.bounds)", self.source)
        self.assertIn("row.ids[0] = 0;", self.source)
        self.assertIn("row.lod[0] = 0;", self.source)
        self.assertNotIn("row.lod[1] = 0;", self.source)
        self.assertNotIn("p_content", query) # No whole-list fallback in the per-light query.
        rebuild = self.source[self.source.index("inline void ContentIndex::rebuild("):self.source.index("inline bool needs_refresh(")]
        self.assertIn("if (row >= p_rows.size() || !p_record.row_casts[row]) { continue; }", rebuild)
        self.assertIn("p_margins[row]", rebuild)
        self.assertIn("spatial.animated = p_animated[row] != 0;", rebuild)
        self.assertIn("spatial.digest = record_digest(draw, p_content.geometry[i], row_digests[row]);", rebuild)
        # Structural RED on P1b and on removal of native assertion wiring, not a helper that nobody calls.
        native = (ROOT / "modules/gaussian_splatting/tests/test_hlod_shadow_casters.cpp").read_text(encoding="utf-8")
        for case in ("static omni ignores moving anchor and far cut but refreshes near cut",
                     "wind and effectors refresh only casting records near the light",
                     "inflated records enter light and final departure clears once",
                     "static depth at two anchors has the same light clip coordinates",
                     "dense chunk row and legacy camera LOD remaps preserve light content",
                     "large-coordinate record and aggregate bounds retain their positive edge"):
            self.assertIn('TEST_CASE("[GaussianSplatting][HLOD][ShadowCasters] ' + case + '")', native)

    def test_aggregate_cell_requires_complete_sphere_enclosure(self) -> None:
        vec3 = self.containment.namespace["vec3"]
        contains = self.containment.fn("contains")
        self.assertTrue(contains(vec3(0), 2, vec3(-1), vec3(2)))
        self.assertFalse(contains(vec3(0), 1, vec3(-1), vec3(2)), "intersecting does not mean fully contained")
        self.assertFalse(contains(vec3(0), 2, vec3(99, -1, -1), vec3(2)))
        self.assertTrue(contains(vec3(0), 3, vec3(0), vec3(3, 0, 0)))
        self.assertFalse(contains(vec3(0), -1, vec3(0), vec3(0)))

    def test_light_volume_filter_excludes_far_cut_and_animation_with_inflation(self) -> None:
        # Execute production sphere/AABB arithmetic and production refresh predicate, varying light-local inputs.
        vec3 = self.geometry.namespace["vec3"]
        intersects = self.geometry.fn("intersects")
        def hits(x: float, margin: float = 0.0) -> bool:
            return intersects(vec3(0, 0, 0), 2, vec3(x - margin, -1 - margin, -1 - margin),
                              vec3(2 + 2 * margin))
        self.assertTrue(hits(-1))
        self.assertFalse(hits(99))
        for far_changed, far_animated in ((True, False), (False, True), (True, True)):
            self.assertFalse(self.decision(True, True, far_changed and hits(99), far_animated and hits(99)))
        self.assertTrue(self.decision(True, True, hits(-1), False))
        self.assertTrue(self.decision(True, True, False, hits(-1)))
        self.assertFalse(hits(4))
        self.assertTrue(hits(4, 2), "wind/effector bound can reach the light even when rest bounds cannot")


class HlodWindFieldTests(unittest.TestCase):
    """W-S: execute the production position field; reject identity/address inputs."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.source = (INCLUDES_DIR / "gs_deformation.glsl").read_text(encoding="utf-8")
        semantic = (INCLUDES_DIR / "gs_semantic.glsl").read_text(encoding="utf-8")
        cls.program = glsl.GlslProgram(semantic + "\n" + cls.source, defines={
            "GS_INSTANCE_WIND_MODE_FORCE_ENABLED": "2u",
            "GS_INSTANCE_WIND_MODE_FORCE_DISABLED": "1u",
            "GS_INSTANCE_WIND_MODE_SEMANTIC_INHERIT": "3u",
        })
        # Standard GLSL scalar sin, evaluated in double as the rest of this harness.
        cls.program.namespace["sin"] = math.sin

    def test_phase_is_smooth_scene_rest_field_without_identity_inputs(self) -> None:
        noise = self.program.fn("gs_wind_phase_noise")
        vec3 = self.program.namespace["vec3"]
        for position in ((1.2, 7.1, -3.4), (31.999, 0.0, -64.001), (-0.001, 1.0, 32.0)):
            # Relocating this rest point to any atlas slot or row cannot enter the field's API.
            reference = noise(vec3(*position))
            for atlas_index, instance_id in ((0, 0), (413, 21), (900001, 63)):
                self.assertEqual(noise(vec3(*position)), reference, (atlas_index, instance_id))
            nearby = noise(vec3(position[0] + 0.001, position[1], position[2]))
            self.assertLess(abs(reference - nearby), 0.001)
        for boundary in (-64.0, -32.0, 0.0, 32.0, 64.0):
            left = noise(vec3(boundary - 1.0e-4, 0.0, 11.0))
            right = noise(vec3(boundary + 1.0e-4, 0.0, 11.0))
            self.assertAlmostEqual(left, right, delta=1.0e-5)
        self.assertNotIn("stable_seed", self.source)
        self.assertNotIn("phase_jitter", self.source)
        for path in (ROOT / "modules/gaussian_splatting/compute/depth_compute.glsl", SHADERS_DIR / "tile_binning.glsl"):
            self.assertNotIn("uint stable_seed", path.read_text(encoding="utf-8"))

    def test_fade_is_by_distance_only(self) -> None:
        # ADR dynamics §6.3.1 (owner 2026-11-23): no level term. The former ramp
        # 1 - height/4 zeroed height 4 and gave each parent 25 % less sway than
        # its children, which W2 measures.
        fade = self.program.fn("gs_wind_distance_level_fade")
        vec3 = self.program.namespace["vec3"]
        self.assertEqual(fade(vec3(0.0), glsl.U32(0)), 1.0)
        self.assertEqual(fade(vec3(64.0, 0.0, 0.0), glsl.U32(0)), 1.0)
        self.assertEqual(fade(vec3(128.0, 0.0, 0.0), glsl.U32(0)), 0.0)
        self.assertEqual(fade(vec3(96.0, 0.0, 0.0), glsl.U32(0)), 0.5)
        for rest in (vec3(0.0), vec3(64.0, 0.0, 0.0), vec3(0.0, 0.0, 96.0), vec3(128.0, 0.0, 0.0)):
            leaf = fade(rest, glsl.U32(0))
            for level in (1, 2, 3, 4, 7, 31):
                self.assertEqual(fade(rest, glsl.U32(level)), leaf, level)

    def test_displacement_bound_dominates_signed_wind_and_effector_push(self) -> None:
        bound = self.program.fn("gs_wind_displacement_bound")
        self.assertEqual(bound(2.0, 3.0, 4.0), 30.0)
        self.assertEqual(bound(0.0, 3.0, 4.0), 0.0)
        self.assertEqual(bound(2.0, 0.0, 4.0), 0.0)
        self.assertEqual(bound(-1.0, 3.0, 4.0), 0.0)
        for strength in (1.0, 2.0, 10.0):
            for intensity in (0.0, 0.3, 2.0):
                for push in (0.0, 0.2, 4.0):
                    for phase in (-1.0, 0.0, 1.0):
                        displacement = phase * strength * intensity + phase * push * intensity
                        self.assertLessEqual(abs(displacement), bound(strength, intensity, push))

    def test_caster_and_colour_math_follow_current_frame_time(self) -> None:
        displacement = self.program.fn("gs_wind_displacement")
        vec3 = self.program.namespace["vec3"]
        rest = vec3(1.25, 0.5, -4.0)
        weight = self.program.fn("gs_splat_wind_weight")(glsl.U32(0), 0.75, 0.0)
        previous = displacement(rest, 0.1, 1.0, 0.1, 2.0, weight, 1.0, 1.0)
        colour = displacement(rest, 1.1, 1.0, 0.1, 2.0, weight, 1.0, 1.0)
        caster = displacement(rest, 1.1, 1.0, 0.1, 2.0, weight, 1.0, 1.0)
        self.assertEqual(caster, colour)
        self.assertGreater(abs(caster - previous), 0.01)
        self.assertEqual(displacement(rest, 1.1, 1.0, 0.1, 2.0, weight, 1.0, 0.0), 0.0)

    def test_depth_inflation_retains_wind_reachable_edge_splat(self) -> None:
        # Execute the actual GPU frustum helper and actual displacement bound,
        # with one right plane at x=1. A resting splat centred at x=1.4 can
        # sway into the view; culling its uninflated sphere would pop it out.
        source = (ROOT / "modules/gaussian_splatting/compute/depth_compute.glsl").read_text(encoding="utf-8")
        helper = re.search(r"bool gs_sphere_frustum_visible\([^\n]+\).*?\n\}", source, re.S)
        self.assertIsNotNone(helper)
        program = glsl.GlslProgram(helper.group(0))
        vec3, vec4 = program.namespace["vec3"], program.namespace["vec4"]
        program.namespace["dot"] = lambda a, b: sum(x * y for x, y in zip(a.c, b.c))
        program.namespace["params"] = SimpleNamespace(
            cull_frustum_radius=vec4(1.0, 1.0, 1.0, 0.0),
            frustum_planes=[vec4(1.0, 0.0, 0.0, 1.0)] + [vec4(0.0, 0.0, 0.0, 10.0)] * 5)
        visible = program.fn("gs_sphere_frustum_visible")
        margin = self.program.fn("gs_wind_displacement_bound")(0.5, 1.0, 0.0)
        rest, radius = vec3(1.4, 0.0, 0.0), 0.1
        self.assertFalse(visible(rest, radius), "forcing control must actually cull the rest sphere")
        self.assertTrue(visible(rest, radius + margin), "inflation must preserve the wind-reachable splat")

    def test_colour_depth_and_caster_use_same_rest_field_and_caster_current_time(self) -> None:
        paths = (ROOT / "modules/gaussian_splatting/compute/depth_compute.glsl",
                 SHADERS_DIR / "tile_binning.glsl", SHADERS_DIR / "gs_shadow_caster.glsl")
        for path in paths:
            source = path.read_text(encoding="utf-8")
            self.assertIn('gs_deformation.glsl"', source, path)
            self.assertIn("gs_apply_wind_deformation(", source, path)
            self.assertIn("gs_wind_distance_level_fade(", source, path)
            for field in ("instance.params.z", "instance.params.w", "instance.wind_params", "instance.effect_params"):
                self.assertIn(field, source, path)
        caster = paths[2].read_text(encoding="utf-8")
        self.assertLess(caster.index("GSDeformationResult deformation"), caster.index("params.light_from_frame * vec4(frame_position"))
        self.assertIn("deformation.opacity * region_emissive_opacity.w * instance.params.x", caster)
        self.assertIn("frame_position = deformation.position", caster)
        host = (ROOT / "modules/gaussian_splatting/renderer/gaussian_splat_renderer.cpp").read_text(encoding="utf-8")
        start = host.index("bool GaussianSplatRenderer::_render_hlod_shadow_casters(")
        body = host[start:host.index("bool GaussianSplatRenderer::render_shadow_depth_map(", start)]
        self.assertIn("compute_wind_time_seconds(", body)
        self.assertIn("inputs.deformation.wind_time_config[0]", body)
        # The previous view supplies rows/list, never a cached animation timestamp.
        self.assertNotRegex(body, r"record\.(?:wind_time|animation_time)")
        depth = paths[0].read_text(encoding="utf-8")
        self.assertIn("gs_row_deformation_bound(", depth)
        self.assertIn("splat_radius + deformation_margin", depth)

    def test_caster_deformation_buffer_matches_host_without_growing_push_constants(self) -> None:
        shader = (SHADERS_DIR / "gs_shadow_caster.glsl").read_text(encoding="utf-8")
        renderer = ROOT / "modules/gaussian_splatting/renderer"
        header = (renderer / "gs_shadow_caster.h").read_text(encoding="utf-8")
        host = (renderer / "gs_shadow_caster.cpp").read_text(encoding="utf-8")
        shader_block = re.search(r"binding = 6, std430\) readonly buffer DeformationBuffer\s*\{([^}]+)\}", shader)
        host_block = re.search(r"struct DeformationUniform\s*\{(.*?)\n\s*\};", header, re.S)
        self.assertIsNotNone(shader_block)
        self.assertIsNotNone(host_block)
        # Derive field order and array extents from both definitions, including
        # the actual shared effector capacity, rather than checking a spare size.
        layout = (INCLUDES_DIR / "gs_instance_layout.glsl").read_text(encoding="utf-8")
        count = int(re.search(r"#define GS_MAX_SPHERE_EFFECTORS\s+(\d+)", layout).group(1))
        shader_fields = [(name, count if array else 1) for name, array in
                         re.findall(r"vec4\s+(\w+)\s*(\[GS_MAX_SPHERE_EFFECTORS\])?\s*;", shader_block.group(1))]
        # Each host field ends in four floats; nested arrays describe N vec4s.
        host_fields = []
        for name, rows, columns in re.findall(r"float\s+(\w+)\[(\d+)\](?:\[(\d+)\])?", host_block.group(1)):
            self.assertEqual(int(columns or rows), 4)
            host_fields.append((name, int(rows) if columns else 1))
        self.assertEqual(shader_fields, host_fields)
        self.assertEqual(sum(extent * 16 for _, extent in shader_fields), 256)
        self.assertIn("storage_uniform(6, deformation_buffer)", host)
        self.assertIn("_free_deformation_buffer();", host)


class B3WindWeightTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.source = (INCLUDES_DIR / "gs_deformation.glsl").read_text(encoding="utf-8")
        cls.semantic = (INCLUDES_DIR / "gs_semantic.glsl").read_text(encoding="utf-8")
        cls.defines = {"GS_INSTANCE_WIND_MODE_FORCE_ENABLED": "2u",
                       "GS_INSTANCE_WIND_MODE_FORCE_DISABLED": "1u",
                       "GS_INSTANCE_WIND_MODE_SEMANTIC_INHERIT": "3u"}
        cls.program = cls.make_program()

    @classmethod
    def make_program(cls, extra=None):
        program = glsl.GlslProgram(cls.semantic + "\n" + cls.source, defines=cls.defines | (extra or {}))
        program.namespace["sin"] = math.sin
        return program

    def weight(self, word, opacity=0.75, mode=3, program=None):
        return (program or self.program).fn("gs_splat_wind_weight")(glsl.U32(word), opacity, float(mode))

    def test_w4_rigid_zero_and_tests_only_legacy_forcing_control(self):
        rigid = 0x80000007
        self.assertEqual(self.weight(rigid), 0.0)
        forced = self.make_program({"GS_TESTS_ENABLED": "1", "GS_TEST_LEGACY_WIND_WEIGHT": "1"})
        self.assertAlmostEqual(self.weight(rigid, program=forced), 0.4)
        shipping = self.make_program({"GS_TEST_LEGACY_WIND_WEIGHT": "1"})
        self.assertEqual(self.weight(rigid, program=shipping), 0.0, "forcing define alone cannot alter production")
        # The GPU fixture must deliver its control to the final graphics compiler.
        # ShaderRD variant defines alone do nothing without #VERSION_DEFINES in
        # the caster template. Read the defines actually passed at this call site.
        fixture = (ROOT / "modules/gaussian_splatting/tests/test_b3_wind_gpu.h").read_text()
        compiler = re.search(r'"b3_wind_pixels",\s*(\w+),\s*&error,\s*&processed_vertex', fixture)
        self.assertIsNotNone(compiler, "W4 control defines must reach ShaderCompilationHelper, with processed-source readback")
        define_literals = re.findall(r'\b' + re.escape(compiler.group(1)) + r'\.push_back\("([^"\n]+)"\)', fixture)
        actual_defines = dict(re.findall(r"#define\s+(\w+)\s+(\d+)", "\n".join(define_literals).replace("\\n", "\n")))
        self.assertEqual(actual_defines.get("GS_TESTS_ENABLED"), "1")
        self.assertEqual(actual_defines.get("GS_TEST_LEGACY_WIND_WEIGHT"), "1")
        self.assertAlmostEqual(self.weight(rigid, opacity=1.0, program=self.make_program(actual_defines)), 0.2)

    def test_full_half_weights_replace_opacity_and_keep_row_intensity(self):
        p = self.program
        rest = p.namespace["vec3"](1.25, 0.5, -4.0)
        phase = (1.25 - 4.0) * 0.1 + 1.1 + p.fn("gs_wind_phase_noise")(rest)
        oracle = math.sin(phase) * 2.0 * 0.7
        self.assertGreater(abs(oracle), 0.01)
        for opacity in (0.0, 0.1, 0.75, 1.0):
            for weight in (0, 128, 255):
                actual_weight = self.weight(0x80000009 | (weight << 16), opacity)
                self.assertEqual(actual_weight, weight / 255.0)
                actual = p.fn("gs_wind_displacement")(rest, 1.1, 1.0, 0.1, 2.0, actual_weight, 0.7, 1.0)
                self.assertAlmostEqual(actual, oracle * weight / 255.0)

    def test_o4_auto_legacy_on_legacy_and_instance_legacy(self):
        self.assertEqual(self.weight(0), 0.0)
        self.assertEqual(self.weight(0x00ff0000), 0.0, "valid bit, not nonzero wind byte, enables semantics")
        for opacity in (-0.1, 0.0, 0.75, 1.0, 1.1):
            expected = 0.2 + 0.8 * min(1.0, max(0.0, 1.0 - opacity))
            self.assertAlmostEqual(self.weight(0, opacity, 0), expected)  # ON world and default instance.
        self.assertEqual(self.weight(0x80000001), 0.0, "semantic world with no wind input")
        enabled = self.program.fn("gs_is_wind_enabled_for_instance")
        vec4 = self.program.namespace["vec4"]
        self.assertFalse(enabled(1.0, vec4(1, 1, 1, 1)), "OFF must disable semantic wind too")
        self.assertTrue(enabled(3.0, vec4(1, 1, 1, 1)))
        self.assertFalse(enabled(3.0, vec4(1, 1, 1, 0)))

    def test_w2_parent_tracks_weighted_children_below_fade_and_coarse_control_moves(self):
        p = self.program
        vec3 = p.namespace["vec3"]
        displacement = p.fn("gs_wind_displacement")
        self.assertEqual(self.weight(0x80800000), 128.0 / 255.0)
        def move(rest, byte, fade=1.0):
            return displacement(rest, 1.1, 1.0, 0.1, 0.5, self.weight(0x80000000 | (byte << 16)), 1.0, fade)
        parent = vec3(0, 0, -8)
        children = (vec3(-0.005, 0, -8), vec3(0.005, 0, -8))
        pixels_per_unit = 1080.0 / (2.0 * math.tan(math.radians(35.0)) * 8.0)
        child_mean = (move(children[0], 0) + move(children[1], 255)) / 2.0
        self.assertLessEqual(abs(move(parent, 128) - child_mean) * pixels_per_unit, 0.5)
        # Parent (height 1) and leaf children share one distance fade: still within 0.5 px.
        fade = p.fn("gs_wind_distance_level_fade")
        child_mean = (move(children[0], 0, fade(children[0], glsl.U32(0)))
                      + move(children[1], 255, fade(children[1], glsl.U32(0)))) / 2.0
        self.assertLessEqual(abs(move(parent, 128, fade(parent, glsl.U32(1))) - child_mean) * pixels_per_unit, 0.5)
        # The W2 control holds the parent still; the children keep moving.
        self.assertGreater(abs(child_mean) * pixels_per_unit, 0.5, "parent-only forcing must be observable")

    def test_every_payload_route_passes_semantic_to_the_shared_helper(self):
        paths = ("compute/depth_compute.glsl", "shaders/tile_binning.glsl", "shaders/gs_shadow_caster.glsl")
        for name in paths:
            source = (ROOT / "modules/gaussian_splatting" / name).read_text()
            call = source[source.index("GSDeformationResult deformation ="):]
            call = call[:call.index(");")]
            self.assertRegex(call, r"(?:gaussian|g|gaussians\[atlas_index\])\.semantic", name)
            self.assertIn("gs_apply_wind_deformation(", call)
        binning = (SHADERS_DIR / "tile_binning.glsl").read_text()
        self.assertIn("g.semantic = src.semantic;", binning, "quantized colour must copy the semantic word")
        self.assertIn("gs_splat_wind_weight(semantic, opacity, instance_wind_mode)", self.source)
        self.assertIn("* splat_weight", self.source, "position effectors must share W(splat)")
        self.assertNotIn("opacity_scale = max(instance_effect_config.y, 0.0) * splat_weight", self.source)

    def test_effector_position_uses_same_weight_and_opacity_remains_independent(self):
        # Execute the production scalar expressions without modelling buffer loops or result structs.
        for field, expected in (("position_scale", 0.0), ("opacity_scale", 0.7)):
            expression = re.search(r"float " + field + r" = ([^;]+);", self.source).group(1)
            program = glsl.GlslProgram("float sample(vec4 instance_effect_config, float deformation_fade, float splat_weight) { return " + expression + "; }")
            fn = program.fn("sample")
            config = program.namespace["vec4"](2.0, 0.7, 0.0, 0.0)
            self.assertEqual(fn(config, 1.0, 0.0), expected)
            if field == "position_scale":
                self.assertEqual(fn(config, 1.0, 128.0 / 255.0), 2.0 * 128.0 / 255.0)
                self.assertEqual(fn(config, 1.0, 1.0), 2.0)

    def test_node_cut_cull_and_record_estimates_use_bit5_scaled_margin(self):
        source = (ROOT / "modules/gaussian_splatting/lod/hlod_view_set.cpp").read_text()
        body = source.split("bool ViewSet::prepare_displacement_bounds(", 1)[1].split("ViewSet::AdmitResult", 1)[0]
        self.assertIn("gs_wind::node_displacement_bound(local_margin, node.topology.max_wind_weight, node.topology.is_semantic_valid())", body)
        for expression in ("std::sqrt(3.0) * node_margin", "aabb_min[axis]) - node_margin", "aabb_max[axis]) + node_margin",
                           "node.footprint = original.footprint * inflated_radius_footprint_scale("
                           "double(original.topology.radius), double(node.topology.radius));"):
            self.assertIn(expression, body)
        selection = (ROOT / "modules/gaussian_splatting/lod/hlod_runtime_selection.h").read_text()
        scale = selection.split("inline double inflated_radius_footprint_scale(", 1)[1].split("\n}", 1)[0]
        self.assertIn("return ratio > 1.0 ? ratio * ratio : 1.0;", scale)
        header = (ROOT / "modules/gaussian_splatting/renderer/gs_wind_bounds.h").read_text()
        self.assertIn("p_semantic_valid ? double(p_weight) / 255.0 : 1.0", header)

    def test_auto_on_off_api_and_required_gpu_wiring_are_present(self):
        module = ROOT / "modules/gaussian_splatting"
        node = (module / "nodes/gaussian_splat_world_3d.cpp").read_text()
        header = (module / "nodes/gaussian_splat_world_3d.h").read_text()
        self.assertNotIn("set_wind_enabled", node)
        self.assertNotIn("is_wind_enabled", header)
        for mode in ("AUTO", "ON", "OFF"):
            self.assertIn("BIND_ENUM_CONSTANT(WIND_MODE_" + mode + ")", node)
        self.assertIn("WORLD_WIND_MODE_PROPERTY", node)
        self.assertIn('PROPERTY_HINT_ENUM, "Auto,On,Off"', node)
        self.assertIn("WindMode wind_mode = WIND_MODE_AUTO", header)
        for name in ("test_b3_wind.h", "test_b3_wind_gpu.h"):
            self.assertIn('#include "' + name + '"', (module / "tests/test_gaussian_splatting.h").read_text())
        gpu = (module / "tests/test_b3_wind_gpu.h").read_text()
        self.assertIn("[Sort][RequiresGPU][B3]", gpu)
        self.assertIn("rd->texture_get_data(target, 0)", gpu)
        self.assertIn("GS_TESTS_ENABLED 1", gpu)
        self.assertIn("GS_TEST_LEGACY_WIND_WEIGHT 1", gpu)


class StableSplatIdentityTests(unittest.TestCase):
    """WP1: execute the real sort and sub-pixel key expressions, including the address control (#1851: the key
    replaced the sub-pixel history and keeps its identity contract)."""

    def evaluate(self, node=7, local=1029, placement=0x123456789, atlas=3077,
                 row=0, forced=False, tests_enabled=True, prefix=0, bits=14,
                 canonical=False, single=False):
        depth = (ROOT / "modules/gaussian_splatting/compute/depth_compute.glsl").read_text(encoding="utf-8")
        binning = (SHADERS_DIR / "tile_binning.glsl").read_text(encoding="utf-8")
        shared = (INCLUDES_DIR / "gs_splat_identity.glsl").read_text(encoding="utf-8")
        culling = (INCLUDES_DIR / "gs_culling_utils.glsl").read_text(encoding="utf-8")
        tie = re.search(r"uint tie_break = ([^;]+);", depth)
        self.assertIsNotNone(tie)
        start = binning.index("#ifdef GS_ADDRESS_HISTORY\n    uint subpixel_identity =")
        end = binning.index("\n", binning.index("    uint subpixel_key =", start)) + 1
        salt = re.search(r"^const uint GS_SUBPIXEL_THINNING_SALT = [^;]+;", binning, re.M)
        self.assertIsNotNone(salt)
        signature = "uint node, uint local, uvec2 placement, uint atlas_index, uint prefix, uint bits, bool single"
        helper = "uint identity_hash = gs_splat_identity_hash(node, local, placement);"
        # Execute the complete production packing/decoding block, including the
        # flags and metadata fields uploaded by the host. Parent has the hash block.
        begin = depth.index("    uint sort_prefix =" if "    uint sort_prefix =" in depth else "    uint identity_hash =")
        end_tie = depth.index("    sort_key_buffer.keys[", begin)
        constants = "\n".join(line for line in (INCLUDES_DIR / "gs_instance_layout.glsl").read_text().splitlines()
                              if line.startswith("const uint GS_INSTANCE_SORT_"))
        source = shared + culling + constants + "\n" + salt.group(0) + f"\nuint tie({signature}) {{ uint splat_index_in_chunk = local;\n"
        source += depth[begin:end_tie] + "return tie_break; }\n"
        source += f"uvec2 subpixel_key_of({signature}) {{ {helper} uint gaussian_idx = atlas_index;\n"
        source += binning[start:end] + "return uvec2(gaussian_idx, subpixel_key); }\n"
        defines = {} if canonical else {"GS_HLOD_RELATIVE_PAYLOAD": "1"}
        if tests_enabled:
            defines["GS_TESTS_ENABLED"] = "1"
        if forced:
            defines["GS_TEST_ADDRESS_IDENTITY"] = "1"
        program = glsl.GlslProgram(source, defines=defines)
        program.namespace["chunk"] = SimpleNamespace(reserved_node_y=glsl.U32(node), reserved_node_z=glsl.U32(bits | (256 if single else 0)))
        flags = prefix | (bits << 6) | (0x800 if single else 0)
        program.namespace["instance"] = SimpleNamespace(ids=program.namespace["uvec2"](0, flags),
                                                        placement_key=program.namespace["uvec2"](placement & 0xffffffff, placement >> 32))
        program.namespace["visible_chunk"] = SimpleNamespace(chunk_id=glsl.U32(node))
        program.namespace["splat_ref"] = SimpleNamespace(instance_id=glsl.U32(row))
        args = (glsl.U32(node), glsl.U32(local), program.namespace["uvec2"](placement & 0xffffffff, placement >> 32),
                glsl.U32(atlas), glsl.U32(prefix), glsl.U32(bits), single)
        key = program.fn("subpixel_key_of")(*args)
        return int(program.fn("tie")(*args)), int(key.x), int(key.y)

    def test_single_chunk_resident_key_equals_global_index_bit_for_bit(self):
        for prefix in (0, 0x80004000):
            for index in (0, 1, 2, 65535, 0x7fffffff, 0xffffffff):
                self.assertEqual(self.evaluate(node=0, local=index, atlas=index, prefix=prefix, canonical=True, single=True)[0], index)

    def test_world_node_tie_fold_preserves_local_prefix_and_full_history_identity(self):
        for bits in (14, 16, 31):
            capacity = 1 << (31 - bits)
            for local in (0, (1 << bits) - 1):
                for node in (0, capacity - 1):
                    self.assertEqual(self.evaluate(node=node, local=local, bits=bits)[0],
                                     (node << bits) | local)
                for node in (capacity, capacity + 1, 0xffffffff):
                    expected = ((node & (capacity - 1)) << bits) | local
                    self.assertEqual(self.evaluate(node=node, local=local, bits=bits)[0], expected)
                    self.assertEqual(self.evaluate(node=node, local=local, bits=bits, atlas=19461)[0], expected)
                    self.assertEqual(expected >> 31, 0, "world prefix must stay zero")
        first = self.evaluate(node=7, local=16383)
        folded = self.evaluate(node=7 + (1 << 17), local=16383)
        self.assertEqual(first[0], folded[0], "L=14 folds node IDs modulo 131,072")
        self.assertNotEqual(first[2], folded[2], "the sub-pixel key must retain the full baked node ID")
        self.assertEqual(self.evaluate(node=7, local=16383, prefix=0x80040000)[0],
                         0x80040000 | (7 << 14) | 16383)

    def test_world_node_tie_fold_telemetry_and_admission_are_wired(self):
        renderer = ROOT / "modules/gaussian_splatting/renderer"
        stats = (renderer / "render_diagnostics_orchestrator.cpp").read_text(encoding="utf-8")
        self.assertRegex(stats, r"world_layout\(\s*resource_state\.hlod_snapshot->nodes\.size\(\),\s*"
                               r"resource_state\.hlod_snapshot->max_node_payload_count\)")
        self.assertIn("world_tie.append_stats(stats);", stats)
        self.assertIn("resource_state.hlod_snapshot.is_valid()", stats)
        for name in ("hlod_node_pack.cpp", "resident_instance_contract_publisher.cpp"):
            source = (renderer / name).read_text(encoding="utf-8")
            self.assertIn("gs_splat_identity::world_layout(", source)
            self.assertNotIn("gs_splat_identity::world_refusal(", source)

    def test_same_identity_survives_noncontiguous_page_relocation_and_row_reorder(self):
        for placement in (0, 0x123456789):
            first = self.evaluate(placement=placement, row=0)
            relocated = self.evaluate(placement=placement, atlas=19461, row=19)
            self.assertEqual(first[0], relocated[0])
            self.assertEqual(first[2], relocated[2])

    def test_composite_is_ascending_and_distinct_in_node_and_placement(self):
        self.assertEqual(self.evaluate()[0], (7 << 14) | 1029)
        for local in (0, 1, 1029, 16382):
            self.assertLess(self.evaluate(local=local)[0], self.evaluate(local=local + 1)[0])
        self.assertLess(self.evaluate(node=7, local=16383)[0], self.evaluate(node=8, local=0)[0])
        self.assertLess(self.evaluate(node=0, prefix=0x80004000)[0], self.evaluate(node=0, prefix=0x80008000)[0])
        first = self.evaluate()
        for changed in ({"node": 8}, {"local": 1030}, {"placement": 0x223456789}):
            self.assertNotEqual(first[2], self.evaluate(**changed)[2])

    def test_address_forcing_control_discriminates_relocation(self):
        for row in (0, 19):
            first = self.evaluate(forced=True, row=row)
            relocated = self.evaluate(forced=True, atlas=19461, row=row)
            self.assertEqual(first[0], 3077)
            self.assertEqual(relocated[0], 19461)
            self.assertNotEqual(first[2], relocated[2])
            self.assertNotEqual(first[0], self.evaluate(row=row)[0])

    def test_address_forcing_define_is_inert_without_test_build_define(self):
        first = self.evaluate(tests_enabled=False)
        other = self.evaluate(forced=True, tests_enabled=False, atlas=19461)
        self.assertEqual((first[0], first[2]), (other[0], other[2]))

    def tile_tie(self):
        shared = (INCLUDES_DIR / "gs_splat_identity.glsl").read_text(encoding="utf-8")
        tie = glsl.GlslProgram(shared, defines={"GS_HLOD_RELATIVE_PAYLOAD": "1"}).fn("gs_identity_tile_tie")

        uvec2 = glsl.GlslProgram("").namespace["uvec2"]

        def call(rank, index, asset_bits, index_bits, tie_bits=16, placement=None):
            # Placements as ObjectDB hands them out: a running validator above a 24-bit slot.
            placement = ((rank + 4000) << 24 | (rank * 7 % 977)) if placement is None else placement
            identity = 0x80000000 | (rank << asset_bits) | index
            return int(tie(glsl.U32(identity), uvec2(placement & 0xffffffff, placement >> 32),
                           *(glsl.U32(v) for v in (asset_bits, index_bits, tie_bits))))
        return tie, call

    def test_tile_tie_never_falls_within_one_instance(self):
        # #792: at equal depth the lower index of one object is in front, for every rank, asset size and tie width.
        _, tie = self.tile_tie()
        for index_bits, asset_bits in ((1, 14), (8, 14), (14, 14), (15, 22), (16, 16), (17, 17), (20, 20), (22, 22)):
            last = (1 << index_bits) - 1
            edges = {0, last}
            for bit in range(index_bits):
                edges.update(v for v in ((1 << bit) - 1, 1 << bit, last - (1 << bit)) if 0 <= v <= last)
            for rank in (1, 2, 3, 127, 128, 129, (1 << min(31 - asset_bits, 16)) - 1):
                for tie_bits in (16, 15, 12):
                    ties = [tie(rank, index, asset_bits, index_bits, tie_bits) for index in sorted(edges)]
                    self.assertEqual(ties, sorted(ties), (index_bits, asset_bits, rank, tie_bits))
                    self.assertLess(ties[-1], 1 << tie_bits)
        # Up to 2^15 splats the tie alone separates them; above, at most 2^(index_bits - 15) neighbours share one.
        self.assertEqual(len({tie(9, index, 14, 10) for index in range(1024)}), 1024)
        shared = [tie(9, index, 18, 18) for index in range(4096)]
        self.assertEqual(max(shared.count(value) for value in set(shared)), 8)

    def test_tile_tie_keeps_many_instances_under_the_run_cap(self):
        _, tie = self.tile_tie()
        # One splat of every instance at one depth. The asset width of another, larger asset must not matter.
        for index_bits, asset_bits, instances, longest in ((2, 14, 1100, 3), (12, 14, 1100, 3), (12, 18, 4096, 4),
                                                           (14, 14, 30000, 8)):
            counts = {}
            for rank in range(1, instances + 1):
                value = tie(rank, 3, asset_bits, index_bits)
                counts[value] = counts.get(value, 0) + 1
            self.assertLessEqual(max(counts.values()), longest, (index_bits, instances))
            self.assertLessEqual(longest, 256)
            self.assertEqual(tie(5, 3, asset_bits, index_bits), tie(5, 3, 20, index_bits))

    def test_tile_tie_of_an_instance_ignores_its_rank(self):
        # Codex on #1751: ranks are renumbered when another instance leaves. Two instances keep their order, because
        # each tie comes from the instance's own placement.
        _, tie = self.tile_tie()
        a, b = (5001 << 24) | 17, (5002 << 24) | 18
        for index_bits in (8, 14, 17):
            for ranks in ((127, 128), (126, 127), (1, 2), (300, 301)):
                pair = (tie(ranks[0], 7, 17, index_bits, placement=a), tie(ranks[1], 9, 17, index_bits, placement=b))
                self.assertEqual(pair, (tie(1, 7, 17, index_bits, placement=a), tie(2, 9, 17, index_bits, placement=b)))

    def test_tile_tie_leaves_world_keys_alone_and_is_wired(self):
        tie, _ = self.tile_tie()
        uvec2 = glsl.GlslProgram("").namespace["uvec2"]
        for key in (0, 1029, (7 << 14) | 1029, 0x7fffffff):
            self.assertEqual(int(tie(glsl.U32(key), uvec2(0, 0), *(glsl.U32(v) for v in (0, 0, 16)))), key)
        binning = (SHADERS_DIR / "tile_binning.glsl").read_text(encoding="utf-8")
        self.assertIn("gs_identity_tile_tie(depth_identity.keys[splat_ref_idx].x, instance.placement_key,", binning)
        self.assertIn("(instance.ids.y & GS_INSTANCE_SORT_ASSET_BITS_MASK) >> GS_INSTANCE_SORT_ASSET_BITS_SHIFT,", binning)
        self.assertIn("selected_node.reserved_node_z >> GS_CHUNK_INDEX_BITS_SHIFT, uint(GS_SORT_TIE_BITS)", binning)
        publisher = (ROOT / "modules/gaussian_splatting/renderer/resident_instance_contract_publisher.cpp").read_text(encoding="utf-8")
        self.assertIn("(index_bits << GS_CHUNK_INDEX_BITS_SHIFT)", publisher)

    def test_identity_is_wired_to_baked_node_local_index_and_registration_layout(self):
        depth = (ROOT / "modules/gaussian_splatting/compute/depth_compute.glsl").read_text()
        binning = (SHADERS_DIR / "tile_binning.glsl").read_text()
        self.assertIn("gs_splat_composite_key(", depth)
        self.assertIn("chunk.reserved_node_y", depth)
        self.assertIn("gs_splat_identity_hash(selected_node.reserved_node_y, local_splat_index, instance.placement_key)", binning)
        self.assertIn("gs_hlod_local_splat_index(", binning)
        # #1851: the sub-pixel cull and its history became thinning keyed by the identity on the route; no frame
        # memory is left, so a still camera and a reload draw the same splats.
        # StableSplatIdentityTests executes the key; this pins that the keep test reads it.
        self.assertIn("    uint subpixel_identity = identity_hash;\n", binning)
        self.assertIn("if (!kept_by_count && float(subpixel_key >> 8u) * (1.0 / 16777216.0) >= keep) {", binning)
        # #1393: EMIT never drops what COUNT counted at the sub-pixel drops.
        self.assertIn("#ifdef GS_TILE_GLOBAL_SORT_EMIT_PASS\n"
                      "    const bool kept_by_count = gs_is_counted(subpixel_visibility.visible[global_idx]);\n", binning)
        self.assertIn("bool gs_is_counted(uint decision) {\n    return decision >= GS_BINNING_FOOTPRINT_STORED;\n}\n", binning)
        self.assertIn("if (!kept_by_count && min(shaded_peak + GS_RASTER_ALPHA_THRESHOLD * 0.5, 1.0)", binning)
        self.assertNotIn("subpixel_history.entries[", binning)
        layout = (INCLUDES_DIR / "gs_instance_layout.glsl").read_text()
        self.assertRegex(layout, r"GS_INSTANCE_DATA_GPU_SIZE\s*=\s*128u;")

    def test_reassignment_clears_history_before_read_and_emit(self):
        tile = (ROOT / "modules/gaussian_splatting/renderer/tile_renderer.cpp").read_text()
        begin = tile.index("void TileRenderer::invalidate_sh_color_cache_range(")
        end = tile.index("\n}", begin)
        self.assertIn("subpixel_history_buffers.clear_history_range(", tile[begin:end])
        resources = (ROOT / "modules/gaussian_splatting/renderer/tile_render_resources.cpp").read_text()
        self.assertIn("bool TileSubpixelHistoryBuffers::clear_history_range(", resources)
        streamer = (ROOT / "modules/gaussian_splatting/renderer/hlod_node_streamer.cpp").read_text()
        begin = streamer.index("Error HlodNodeStreamer::write_atlas(")
        end = streamer.index("void HlodNodeStreamer::record_upload_slice", begin)
        body = streamer[begin:end]
        self.assertLess(body.index("p_buffers.invalidate_content_range("), body.index("p_device->buffer_update("))
        # This Godot records COPY_TO against the SAME resource tracker used by the
        # binning SSBO; the graph inserts the copy -> compute dependency automatically.
        graph = (ROOT / "servers/rendering/rendering_device_graph.cpp").read_text()
        begin = graph.index("void RenderingDeviceGraph::add_buffer_clear(")
        end = graph.index("void RenderingDeviceGraph::add_buffer_copy(", begin)
        self.assertIn("RESOURCE_USAGE_COPY_TO", graph[begin:end])
        self.assertIn("_add_command_to_graph(&p_dst_tracker", graph[begin:end])

    def test_registration_cache_is_wired_and_flag_fields_match_the_host(self):
        host = (ROOT / "modules/gaussian_splatting/renderer/gaussian_gpu_layout.h").read_text()
        shader = (INCLUDES_DIR / "gs_instance_layout.glsl").read_text()
        pattern = r"(GS_INSTANCE_(?:SORT_[A-Z_]+|TEST_[A-Z_]+|FLAGS_MASK))\s*=\s*([^;]+);"
        self.assertEqual(dict(re.findall(pattern, host)), dict(re.findall(pattern, shader)))
        director = (ROOT / "modules/gaussian_splatting/core/gaussian_splat_scene_director.cpp").read_text()
        begin = director.index("void GaussianSplatSceneDirector::register_instance(")
        end = director.index("void GaussianSplatSceneDirector::update_instance_transform(", begin)
        self.assertIn("world->instance_store.rebuild_sort_identity();", director[begin:end])
        begin = director.index("void GaussianSplatSceneDirector::unregister_instance(")
        end = director.index("void GaussianSplatSceneDirector::register_instance_submission(", begin)
        self.assertIn("world->instance_store.rebuild_sort_identity();", director[begin:end])
        begin = director.index("void GaussianSplatSceneDirector::_build_hlod_instance_rows_locked(")
        end = director.index("String GaussianSplatSceneDirector::get_hlod_instance_refusal_for_node", begin)
        self.assertNotIn("rebuild_sort_identity(", director[begin:end])
        self.assertIn("sort_identity_refusal.is_empty()", director[begin:end])
        self.assertIn("record.sort_identity_flags", director)

    def test_reverse_slot_recovers_local_page_and_rejects_foreign_pages_and_padding(self):
        path = INCLUDES_DIR / "gs_splat_identity.glsl"
        self.assertTrue(path.is_file(), "the identity decoder must exist")
        if not path.is_file():
            return
        source = (INCLUDES_DIR / "gs_hlod_page_constants.glsl").read_text(encoding="utf-8") + path.read_text(encoding="utf-8")
        program = glsl.GlslProgram(source)
        decode = program.fn("gs_hlod_local_splat_index")
        def run(atlas, reverse_slot, table_ref=18, base=0, count=1030):
            valid, local = decode(*(glsl.U32(v) for v in (atlas, reverse_slot, table_ref, base, count, 0)))
            return int(local) if valid else 0xffffffff
        # The second logical page moved from physical page 3 to physical page 19.
        self.assertEqual(run(3077, 18), 1029)
        self.assertEqual(run(19461, 18), 1029)
        for reverse_slot in (0xffffffff, 16, 19, 0xfffffffe):
            self.assertEqual(run(3077, reverse_slot), 0xffffffff)
        self.assertEqual(run(3078, 18), 0xffffffff, "last-page padding is not a splat")
        self.assertEqual(run(3077, 18, count=0), 0xffffffff)
        self.assertEqual(run(1034, 0xffffffff, table_ref=0, base=1029, count=6), 5)
        self.assertEqual(run(1028, 0xffffffff, table_ref=0, base=1029, count=6), 0xffffffff)
        self.assertEqual(run(1035, 0xffffffff, table_ref=0, base=1029, count=6), 0xffffffff)
        self.assertEqual(run(0xfffffffe, 4194303, table_ref=1, count=0xffffffff), 0xfffffffe)
        self.assertEqual(run(0xffffffff, 4194303, table_ref=1, count=0xffffffff), 0xffffffff)

    def test_shader_control_has_host_wiring_and_cache_invalidation(self):
        pipeline = (ROOT / "modules/gaussian_splatting/interfaces/gpu_sorting_pipeline.cpp").read_text(encoding="utf-8")
        tile = (ROOT / "modules/gaussian_splatting/renderer/tile_renderer.cpp").read_text(encoding="utf-8")
        control = (ROOT / "modules/gaussian_splatting/renderer/splat_identity_test_control.h").read_text(encoding="utf-8")
        for source in (pipeline, tile):
            self.assertIn("GSSplatIdentityTestControl::shader_defines()", source)
            self.assertIn("GSSplatIdentityTestControl::get_force_address_keying()", source)
        self.assertIn("identity_variant_changed", pipeline)
        self.assertIn("test_address_identity_enabled != force_address", tile)
        self.assertIn("#ifdef TESTS_ENABLED", control)
        self.assertIn("force_address_keying{ false }", control)


class LightScaleDefault(unittest.TestCase):
    def test_every_place_that_states_the_default_light_scale_says_the_same(self) -> None:
        # GLOBAL_DEF registers both the value for projects without an override and the
        # editor's revert value. Existing projects keep their explicit values. Pin the
        # pre-migration defaults independently of the registration and all three fallbacks.
        module = ROOT / "modules/gaussian_splatting"

        def code(path):
            return re.sub(r"//[^\n]*|/\*.*?\*/", " ", (module / path).read_text(encoding="utf-8"), flags=re.S)

        self.assertIn("gaussian_splat_manager_singleton->initialize_module();", code("register_types.cpp"))
        manager = code("core/gaussian_splat_manager.cpp")
        begin = manager.index("void GaussianSplatManager::initialize_module()")
        end = manager.index("void GaussianSplatManager::finalize_module()", begin)
        prefix = "rendering/gaussian_splatting/lighting/"
        # Do not let a late renderer write reintroduce a competing initial value.
        self.assertNotIn(prefix, code("renderer/gaussian_splat_renderer.cpp"))
        fallbacks = {
            "core/gs_project_settings.h": code("core/gs_project_settings.h"),
            "renderer/tile_render_types.h": code("renderer/tile_render_types.h"),
            "renderer/tile_renderer.cpp": code("renderer/tile_renderer.cpp"),
        }
        defaults = {
            "direct_light_scale": "1.0", "indirect_sh_scale": "1.0", "shadow_strength": "1.0",
            "shadow_receiver_bias_scale": "0.2", "shadow_receiver_bias_min": "0.0", "shadow_receiver_bias_max": "0.0",
        }
        for field, expected in defaults.items():
            with self.subTest(field=field):
                key = f'"{prefix}{field}"'
                self.assertEqual(manager.count(key), 1)
                registration = (rf"\bGLOBAL_DEF(?:_BASIC)?\(\s*PropertyInfo\(\s*Variant::FLOAT,\s*{key},"
                                r'\s*PROPERTY_HINT_RANGE,\s*"[^"]+"\s*\),\s*([0-9.]+)f\s*\);')
                self.assertEqual(re.findall(registration, manager[begin:end]), [expected])
                for path, source in fallbacks.items():
                    declaration = r"float\s+" if path.endswith(".h") else ""
                    pattern = rf"^\s*{declaration}{field}\s*=\s*([0-9.]+)f;"
                    self.assertEqual(re.findall(pattern, source, flags=re.M), [expected], path)


class PerspectiveFocalNumerics(unittest.TestCase):
    """#1745: a perspective view is refused for a focal length below one pixel, never for a narrow angle."""

    TILE_SIZE = 16.0

    @staticmethod
    def condition_before(source, start, marker):
        """The `if` condition whose block reaches `marker` first after `start`; comments and layout do not matter."""
        code = re.sub(r"//[^\n]*|/\*.*?\*/", " ", source, flags=re.DOTALL)
        code = code[code.index(start):]
        opening = code.rindex("if (", 0, code.index(marker)) + len("if ")
        depth = 0
        for end in range(opening, len(code)):
            depth += {"(": 1, ")": -1}.get(code[end], 0)
            if depth == 0:
                return " ".join(code[opening + 1:end].split())
        raise AssertionError("unbalanced condition before " + marker)

    @classmethod
    def setUpClass(cls):
        # Run the two production conditions themselves, so that any new limit in them is executed here.
        shader = (SHADERS_DIR / "tile_binning.glsl").read_text(encoding="utf-8")
        refusal = cls.condition_before(shader[shader.index("vec3 project_gaussian_2d("):],
                                       "} else if", "GS_DEBUG_INCREMENT(focal_length_reject)")
        cls.rejects = staticmethod(glsl.GlslProgram(
            "bool rejects(float focal_x_abs, float focal_y_abs, vec2 viewport) { return "
            + refusal.replace("params.viewport_size", "viewport") + "; }").fn("rejects"))
        host = (SHADERS_DIR.parent / "renderer" / "tile_render_stages.cpp").read_text(encoding="utf-8")
        warning = cls.condition_before(host, "const float focal_x_abs", "WARN_PRINT_ONCE(")
        for cpp, shader_name in (("projection_gpu.columns[2][3]", "w_row"), ("params.viewport_size[0]", "viewport.x"),
                                 ("params.viewport_size[1]", "viewport.y"), ("owner.get_tile_size()", "tile_size"),
                                 ("Math::is_nan", "isnan"), ("Math::is_inf", "isinf"), ("Math::abs", "abs"),
                                 ("MIN(", "min(")):
            warning = warning.replace(cpp, shader_name)
        warning = re.sub(r"(\d\.\d+)f", r"\1", warning)
        cls.warns = staticmethod(glsl.GlslProgram(
            "bool warns(float focal_x_abs, float focal_y_abs, vec2 viewport, float w_row, float tile_size) { return "
            + warning + "; }").fn("warns"))

    def check(self, x, y, width, height, refused):
        viewport = glsl.Vec((float(width), float(height)))
        self.assertEqual(bool(self.rejects(x, y, viewport)), refused)
        # Every refused view is reported, except one smaller than a tile; a light view (w row 0) never is.
        self.assertEqual(bool(self.warns(x, y, viewport, -1.0, self.TILE_SIZE)),
                         refused and min(width, height) >= self.TILE_SIZE)
        self.assertFalse(self.warns(x, y, viewport, 0.0, self.TILE_SIZE))

    def test_only_a_focal_length_below_one_pixel_is_refused(self):
        refused = []
        for width, height in ((1, 1), (2, 2), (128, 128), (360, 640), (640, 360), (1920, 1080)):
            for fov in (179, 178, 120, 75, 60, 28.5, 27.5, 20, 10, 5, 2, 1):
                # KEEP_HEIGHT: fx = fy = height / (2*tan(fov/2)). Below 1 px the picture is
                # refused: 128 px high from 178.21 degrees, 1080 px high from 179.89 degrees.
                focal = height / (2 * math.tan(math.radians(fov) / 2))
                with self.subTest(viewport=(width, height), fov=fov):
                    self.check(focal, focal, width, height, focal < 1.0)
                    self.check(focal, focal, height, width, focal < 1.0)  # KEEP_WIDTH
                if focal < 1.0:
                    refused.append((height, fov))
        # The formula must put cases on both sides of the limit, or the sweep proves nothing about it.
        self.assertIn((128, 179), refused)
        self.assertNotIn((128, 178), refused)

    def test_invalid_focals_are_refused_on_either_axis(self):
        for invalid in (0.0, math.nan, math.inf):
            with self.subTest(focal=invalid):
                self.check(invalid, 100.0, 128, 128, True)
                self.check(100.0, invalid, 128, 128, True)


if __name__ == "__main__":
    unittest.main()
