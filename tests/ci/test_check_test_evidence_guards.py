#!/usr/bin/env python3
"""Unit tests for tests/ci/check_test_evidence_guards.py (audit 2026-12-13, Lane H item 5).

The fixtures are constructed GDScript and C++ snippets (malformed and minimal inputs are the point here, not a
producer's format). Each guard is shown to fire on the shape it exists for, to stay quiet on the legal route, and
the ledgers are shown to fail on a missing entry, a stale entry and growth against the review base.
"""

from __future__ import annotations

import importlib.util
import json
import sys
import tempfile
import textwrap
import unittest
from pathlib import Path

SCRIPT = Path(__file__).resolve().with_name("check_test_evidence_guards.py")
_spec = importlib.util.spec_from_file_location("check_test_evidence_guards", SCRIPT)
G = importlib.util.module_from_spec(_spec)
assert _spec.loader is not None
sys.modules[_spec.name] = G
_spec.loader.exec_module(G)

ROUTE_HEADER = """
class GsTestRouteRender {
	bool real_frames = false;
	void _end_frame() {
		if (real_frames) { gs_end_real_frame(nullptr); }
	}
public:
	void use_real_frames() { real_frames = true; }
	void render_frame() {
		renderer->render_scene_instance(&render_data);
		_end_frame();
	}
	bool warm_up() {
		render_frame();
		return true;
	}
};
"""


class _Repo:
    def __init__(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.root = Path(self._tmp.name)
        self.write("modules/gaussian_splatting/tests/gs_test_route_render.h", ROUTE_HEADER)
        self.ledger = self.root / "tests/ci/test_evidence_guard_ledgers.json"
        self.set_ledger()

    def write(self, rel: str, text: str) -> None:
        path = self.root / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(textwrap.dedent(text), encoding="utf-8")

    def set_ledger(self, allow=(), opt_out=(), settings=()) -> None:
        self.ledger.parent.mkdir(parents=True, exist_ok=True)
        self.ledger.write_text(json.dumps({
            "gpu_frame_advance_allowlist": list(allow),
            "hlod_cut_opt_out_writes": list(opt_out),
            "settings_activation_allowlist": list(settings),
        }), encoding="utf-8")

    def check(self, base_document=None, base_failures=None, use_base=False):
        return G.check(self.root, self.ledger, base_document, base_failures, use_base)

    def close(self) -> None:
        self._tmp.cleanup()


class SettingsActivationTests(unittest.TestCase):
    def setUp(self) -> None:
        self.repo = _Repo()

    def tearDown(self) -> None:
        self.repo.close()

    def _violations(self, body: str):
        self.repo.write("tests/runtime/case.gd", body)
        return G.settings_activation_violations(self.repo.root)

    def test_pipeline_write_without_activation_fires(self) -> None:
        v = self._violations('''
            func _arm() -> void:
            	ProjectSettings.set_setting("rendering/gaussian_splatting/pipeline/enable_sh_amortization", true)
            	ProjectSettings.emit_signal("settings_changed")
            ''')
        self.assertEqual(len(v), 1)
        self.assertEqual(v[0]["function"], "_arm")

    def test_pipeline_write_followed_by_reload_is_clean(self) -> None:
        v = self._violations('''
            func _arm() -> void:
            	ProjectSettings.set_setting("rendering/gaussian_splatting/pipeline/enable_sh_amortization", true)
            	await _native("reload_pipeline_feature_set")
            ''')
        self.assertEqual(v, [])

    def test_pipeline_write_followed_by_effective_readback_is_clean(self) -> None:
        v = self._violations('''
            func _arm() -> void:
            	ProjectSettings.set_setting("rendering/gaussian_splatting/pipeline/sh_amortization_divisor", 8)
            	var effective_divisor = _stats().get("effective_sh_divisor")
            ''')
        self.assertEqual(v, [])

    def test_activation_before_the_write_does_not_count(self) -> None:
        v = self._violations('''
            func _arm() -> void:
            	await _native("reload_pipeline_feature_set")
            	ProjectSettings.set_setting("rendering/gaussian_splatting/pipeline/enable_sh_amortization", true)
            ''')
        self.assertEqual(len(v), 1)

    def test_activation_in_another_function_does_not_count(self) -> None:
        v = self._violations('''
            func _arm() -> void:
            	ProjectSettings.set_setting("rendering/gaussian_splatting/pipeline/enable_sh_amortization", true)


            func _activate() -> void:
            	await _native("reload_pipeline_feature_set")
            ''')
        self.assertEqual(len(v), 1)

    def test_writes_through_a_wrapper_and_a_constant_prefix_are_followed(self) -> None:
        # The shape of tests/runtime/gs_game_1_harness.gd before its reload (run 48895176811).
        v = self._violations('''
            const PIPE = "rendering/gaussian_splatting/pipeline/"


            func _setting(key: String, value: Variant) -> void:
            	ProjectSettings.set_setting(key, value)
            	ProjectSettings.emit_signal("settings_changed")


            func _sh_amortization(divisor: int) -> void:
            	_setting(PIPE + "enable_sh_amortization", divisor > 1)
            ''')
        self.assertEqual(len(v), 1)
        self.assertEqual(v[0]["function"], "_sh_amortization")
        self.assertEqual(v[0]["key"], "rendering/gaussian_splatting/pipeline/enable_sh_amortization")

    def test_a_prefix_that_may_reach_pipeline_is_a_pipeline_write(self) -> None:
        v = self._violations('''
            const PREFIX = "rendering/gaussian_splatting/"


            func _apply(settings: Dictionary) -> void:
            	for key in settings:
            		ProjectSettings.set_setting(PREFIX + key, settings[key])
            ''')
        self.assertEqual(len(v), 1)
        self.assertTrue(v[0]["key"].endswith("<...>"))

    def test_other_settings_and_comments_are_not_pipeline_writes(self) -> None:
        v = self._violations('''
            func _arm() -> void:
            	ProjectSettings.set_setting("rendering/gaussian_splatting/lod/enabled", false)
            	# ProjectSettings.set_setting("rendering/gaussian_splatting/pipeline/x", true)
            	ProjectSettings.set_setting("rendering/gaussian_splatting/streaming/" + name, 1)
            ''')
        self.assertEqual(v, [])


class GpuFrameAdvanceTests(unittest.TestCase):
    def setUp(self) -> None:
        self.repo = _Repo()

    def tearDown(self) -> None:
        self.repo.close()

    def _violations(self, body: str):
        self.repo.write("modules/gaussian_splatting/tests/test_case.cpp", body)
        return [v["name"] for v in G.gpu_frame_advance_violations(self.repo.root)]

    def test_direct_render_without_the_fixture_fires(self) -> None:
        self.assertEqual(self._violations('''
            TEST_CASE("[GaussianSplatting][RequiresGPU] renders") {
            	renderer->render_scene_instance(&view.render);
            	CHECK(renderer->has_rendered_content());
            }
            '''), ["[GaussianSplatting][RequiresGPU] renders"])

    def test_direct_render_with_the_fixture_is_clean(self) -> None:
        self.assertEqual(self._violations('''
            TEST_CASE("[GaussianSplatting][RequiresGPU] renders") {
            	renderer->render_scene_instance(&view.render);
            	gs_end_real_frame(rd);
            }
            '''), [])

    def test_a_fixture_call_in_a_comment_does_not_count(self) -> None:
        self.assertEqual(len(self._violations('''
            TEST_CASE("[GaussianSplatting][RequiresGPU] renders") {
            	renderer->render_scene_instance(&view.render); // gs_end_real_frame(rd);
            	/* gs_end_real_frame(rd); */
            }
            ''')), 1)

    def test_helpers_are_followed_both_ways(self) -> None:
        self.assertEqual(self._violations('''
            static void draw(Ref<GaussianSplatRenderer> r) {
            	r->render_scene_instance(&view.render);
            }
            static void advance_device_frame() {
            	rd->swap_buffers(false);
            }
            static bool end_frame(Ref<GaussianSplatRenderer> r) {
            	return gs_end_real_frame(nullptr);
            }
            TEST_CASE("[GaussianSplatting][RequiresGPU] helper renders, own advance") {
            	draw(renderer);
            	advance_device_frame();
            }
            TEST_CASE("[GaussianSplatting][RequiresGPU] helper renders, fixture helper advances") {
            	draw(renderer);
            	end_frame(renderer);
            }
            '''), ["[GaussianSplatting][RequiresGPU] helper renders, own advance"])

    def test_route_render_needs_the_explicit_opt_in(self) -> None:
        self.assertEqual(self._violations('''
            TEST_CASE("[GaussianSplatting][RequiresGPU] route without real frames") {
            	GsTestRouteRender route(args);
            	if (!route.warm_up()) { return; }
            	route.render_frame();
            }
            TEST_CASE("[GaussianSplatting][RequiresGPU] route with real frames") {
            	GsTestRouteRender route(args);
            	route.use_real_frames();
            	if (!route.warm_up()) { return; }
            }
            '''), ["[GaussianSplatting][RequiresGPU] route without real frames"])

    def test_cases_without_the_gpu_tag_or_without_a_render_are_out_of_scope(self) -> None:
        self.assertEqual(self._violations('''
            TEST_CASE("[GaussianSplatting] cpu case") {
            	renderer->render_scene_instance(&view.render);
            }
            TEST_CASE("[GaussianSplatting][RequiresGPU] no render") {
            	CHECK(rd != nullptr);
            }
            '''), [])

    def test_an_undelimitable_body_is_reported(self) -> None:
        self.repo.write("modules/gaussian_splatting/tests/test_case.cpp",
                        'TEST_CASE("[GaussianSplatting][RequiresGPU] open") {\n\trenderer->render_scene_instance(&v);\n')
        problems = [v["problem"] for v in G.gpu_frame_advance_violations(self.repo.root)]
        self.assertEqual(problems, ["body not delimitable"])


class OptOutWriteTests(unittest.TestCase):
    def setUp(self) -> None:
        self.repo = _Repo()

    def tearDown(self) -> None:
        self.repo.close()

    def test_writes_are_found_in_every_test_language(self) -> None:
        self.repo.write("tests/runtime/a.gd", '''
            func _a() -> void:
            	ProjectSettings.set_setting("rendering/gaussian_splatting/lod/hlod_runtime_cut_enabled", false)
            	# ProjectSettings.set_setting("rendering/gaussian_splatting/lod/hlod_runtime_cut_enabled", false)
            	ProjectSettings.set_setting("rendering/gaussian_splatting/lod/hlod_runtime_cut_enabled", true)
            ''')
        self.repo.write("modules/gaussian_splatting/tests/test_b.cpp", '''
            static const char *CUT_KEY = LOD_CONFIG_HLOD_RUNTIME_ENABLED_PATH;
            void f() {
            	ProjectSettings::get_singleton()->set_setting(CUT_KEY, false);
            	// ProjectSettings::get_singleton()->set_setting(CUT_KEY, false);
            	ps->set_setting(LOD_CONFIG_HLOD_RUNTIME_ENABLED_PATH, false);
            }
            ''')
        self.repo.write("tests/runtime/job.json", '{"rendering/gaussian_splatting/lod/hlod_runtime_cut_enabled": false}\n')
        sites = G.opt_out_write_sites(self.repo.root)
        self.assertEqual(sum(sites.values()), 4, sites)
        self.assertEqual({path for path, _ in sites}, {"tests/runtime/a.gd", "modules/gaussian_splatting/tests/test_b.cpp",
                                                       "tests/runtime/job.json"})


class LedgerTests(unittest.TestCase):
    def setUp(self) -> None:
        self.repo = _Repo()
        self.repo.write("modules/gaussian_splatting/tests/test_case.cpp", '''
            TEST_CASE("[GaussianSplatting][RequiresGPU] renders") {
            	renderer->render_scene_instance(&view.render);
            }
            ''')
        self.repo.write("tests/runtime/a.gd", '''
            func _a() -> void:
            	ProjectSettings.set_setting("rendering/gaussian_splatting/lod/hlod_runtime_cut_enabled", false)
            ''')
        self.allow = {"path": "modules/gaussian_splatting/tests/test_case.cpp",
                      "name": "[GaussianSplatting][RequiresGPU] renders", "reason": "not converted"}
        self.opt = {"path": "tests/runtime/a.gd",
                    "statement": 'ProjectSettings.set_setting("rendering/gaussian_splatting/lod/hlod_runtime_cut_enabled", false)',
                    "reason": "pin"}

    def tearDown(self) -> None:
        self.repo.close()

    def test_an_unlisted_offender_fails(self) -> None:
        failures, _ = self.repo.check()
        self.assertTrue(any("not listed" in f and "gpu-frame-advance" in f for f in failures), failures)
        self.assertTrue(any("not listed" in f and "hlod-cut-opt-out-writes" in f for f in failures), failures)

    def test_exactly_listed_offenders_pass(self) -> None:
        self.repo.set_ledger(allow=[self.allow], opt_out=[self.opt])
        failures, _ = self.repo.check()
        self.assertEqual(failures, [])

    def test_a_stale_entry_fails(self) -> None:
        stale = dict(self.allow, name="[GaussianSplatting][RequiresGPU] gone")
        self.repo.set_ledger(allow=[self.allow, stale], opt_out=[self.opt])
        failures, _ = self.repo.check()
        self.assertTrue(any("stale entry" in f for f in failures), failures)

    def test_an_entry_without_a_reason_fails(self) -> None:
        self.repo.set_ledger(allow=[dict(self.allow, reason="")], opt_out=[self.opt])
        failures, _ = self.repo.check()
        self.assertTrue(any("needs non-empty path, name and reason" in f for f in failures), failures)

    def test_growth_against_the_review_base_fails(self) -> None:
        self.repo.set_ledger(allow=[self.allow], opt_out=[self.opt])
        base = {"gpu_frame_advance_allowlist": [], "hlod_cut_opt_out_writes": [self.opt]}
        failures, _ = self.repo.check(base_document=base, use_base=True)
        self.assertTrue(any("grew against the review base" in f and "gpu-frame-advance" in f for f in failures), failures)
        base = {"gpu_frame_advance_allowlist": [self.allow], "hlod_cut_opt_out_writes": []}
        failures, _ = self.repo.check(base_document=base, use_base=True)
        self.assertTrue(any("grew against the review base" in f and "hlod-cut-opt-out-writes" in f for f in failures), failures)

    def test_shrinking_against_the_review_base_passes(self) -> None:
        self.repo.set_ledger(allow=[self.allow], opt_out=[self.opt])
        extra = dict(self.allow, name="[GaussianSplatting][RequiresGPU] fixed since")
        base = {"gpu_frame_advance_allowlist": [self.allow, extra], "hlod_cut_opt_out_writes": [self.opt]}
        failures, _ = self.repo.check(base_document=base, use_base=True)
        self.assertEqual(failures, [])

    def test_an_unresolvable_base_fails_and_an_absent_one_is_reported(self) -> None:
        self.repo.set_ledger(allow=[self.allow], opt_out=[self.opt])
        failures, _ = self.repo.check(base_failures=["cannot resolve the review base"], use_base=True)
        self.assertTrue(any(f.startswith("review base:") for f in failures), failures)
        failures, notes = self.repo.check(base_document=G._base_reader().ABSENT_AT_BASE, base_failures=[], use_base=True)
        self.assertEqual(failures, [])
        self.assertTrue(any(n.startswith("ABSENT_AT_BASE") for n in notes), notes)

    def test_a_missing_ledger_fails(self) -> None:
        self.repo.ledger.unlink()
        failures, _ = self.repo.check()
        self.assertTrue(any("ledger missing" in f for f in failures), failures)


class WiringTests(unittest.TestCase):
    """The guard runs in a lane: run_module_tests.py --guard-only registers it and runs this self-test first."""

    def test_the_guard_only_lane_runs_the_guard_and_this_self_test(self) -> None:
        import inspect

        runner_path = SCRIPT.with_name("run_module_tests.py")
        spec = importlib.util.spec_from_file_location("run_module_tests_evidence_wiring", runner_path)
        runner = importlib.util.module_from_spec(spec)
        assert spec.loader is not None
        sys.modules[spec.name] = runner
        spec.loader.exec_module(runner)
        self.assertEqual(Path(runner.TEST_EVIDENCE_GUARD_SCRIPT).resolve(), SCRIPT)
        self.assertEqual(Path(runner.TEST_EVIDENCE_GUARD_TEST_SCRIPT).resolve(), Path(__file__).resolve())
        wrapper = inspect.getsource(runner._run_test_evidence_guards)
        self.assertIn("TEST_EVIDENCE_GUARD_TEST_SCRIPT, TEST_EVIDENCE_GUARD_SCRIPT", wrapper)
        registry = inspect.getsource(runner._run_optional_message_guards)
        self.assertRegex(registry, r"\(\s*True,\s*_run_test_evidence_guards,")


class RealTreeTests(unittest.TestCase):
    """The committed ledger matches the committed tree (the base comparison runs in the guard itself)."""

    def test_the_repository_is_clean_against_its_ledger(self) -> None:
        failures, _ = G.check(G.ROOT, G.LEDGER_PATH, use_base=False)
        self.assertEqual(failures, [])

    def test_the_two_converted_suites_are_not_on_the_allowlist(self) -> None:
        document = json.loads(G.LEDGER_PATH.read_text(encoding="utf-8"))
        paths = {entry["path"] for entry in document["gpu_frame_advance_allowlist"]}
        self.assertNotIn("modules/gaussian_splatting/tests/test_hlod_present_target_gpu.cpp", paths)
        self.assertNotIn("modules/gaussian_splatting/tests/test_renderer_pipeline.h", paths)


if __name__ == "__main__":
    unittest.main()
