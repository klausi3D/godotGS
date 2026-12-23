"""W-S source/wiring contracts. These are not runtime or GPU evidence."""
import importlib.util
import re
import sys
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
MODULE = ROOT / "modules/gaussian_splatting"


def body(text, name):
    start = text.index(name)
    start = text.index("{", start)
    depth = 1
    end = start + 1
    while depth:
        depth += (text[end] == "{") - (text[end] == "}")
        end += 1
    return text[start:end]


class HlodWindContract(unittest.TestCase):
    def test_nonpaged_wind_metadata_is_restored_before_selection_inflation(self):
        source = (MODULE / "lod/hlod_view_set.cpp").read_text(encoding="utf-8")
        self.assertTrue("static void restore_nonpaged_wind_metadata(" in source,
                        "v3 topology has no persisted wind byte; restore it from resident payload")
        restore = body(source, "static void restore_nonpaged_wind_metadata(")
        self.assertIn("if (p_source.is_paged()) { return; }", restore)
        self.assertIn("r_node.flags &= ~gs_hlod::kNodeFlagSemanticValid;", restore)
        self.assertIn("r_node.max_wind_weight = 0;", restore)
        self.assertIn("p_source.leaves.get_gaussians()", restore)
        self.assertIn("p_source.parents", restore)
        self.assertIn("p_source.find_edited(p_node)", restore)
        self.assertIn("gs_hlod::set_node_payload_semantics(r_node, payload);", restore)
        inflate = body(source, "bool ViewSet::prepare_displacement_bounds(")
        repair = inflate.index("restore_nonpaged_wind_metadata(source, i, node.topology);")
        margin = inflate.index("gs_wind::node_displacement_bound(")
        self.assertLess(repair, margin, "restoration must be wired into the actual selector input")
        self.assertIn("node.topology.max_wind_weight, node.topology.is_semantic_valid()", inflate[margin:])

    def test_wind_does_not_refuse_either_publish_or_frame_route(self):
        source = (MODULE / "renderer/resident_instance_contract_publisher.cpp").read_text()
        predicate = body(source, "GaussianSplatRenderer::hlod_streaming_unsupported_reason(")
        self.assertNotIn("get_wind_settings", predicate)
        self.assertNotIn("get_sphere_effector_count", predicate)
        # The canonical shadow pass and its instance filter were deleted (one-route PR-2); the key must stay gone.
        self.assertNotIn("shadow_instance_filter", predicate)
        self.assertIn("painterly", predicate)
        frame = body(source, "GaussianSplatRenderer::prepare_hlod_frame(")
        self.assertNotRegex(frame, r'return fallback\([^;]*deformation_or_instance_domain')
        self.assertIn("instance.displacement_margin", frame)

    def test_current_server_frame_owns_shared_colour_and_caster_clock(self):
        source = (MODULE / "renderer/render_frame_context_manager.cpp").read_text()
        clock = body(source, "RenderFrameContextManager::sample_render_animation_time_seconds(")
        self.assertIn("get_frame_number", clock)
        self.assertIn("sampled_frame", clock)
        caster = body((MODULE / "renderer/gaussian_splat_renderer.cpp").read_text(),
                      "GaussianSplatRenderer::_render_hlod_shadow_casters(")
        self.assertIn("sample_render_animation_time_seconds", caster)
        self.assertIn("compute_wind_time_seconds", caster)

    def test_gpu_case_runs_inside_existing_ci_scenario(self):
        scenario = (ROOT / "tests/runtime/test_hlod_resident_main_view.gd").read_text()
        self.assertIn("await _run_streamed_wind_proof()", body_gd(scenario, "_run"))
        wrapper = body_gd(scenario, "_run_streamed_wind_proof")
        # The wrapper restores the root size so later sections capture at WI_SIZE.
        self.assertIn("await _run_streamed_wind_proof_body()", wrapper)
        self.assertIn("get_root().size = previous_size", wrapper)
        proof = body_gd(scenario, "_run_streamed_wind_proof_body")
        for signal in ("has_hlod_paged_source", "wind_mode", "get_data()", "wind_off_identical",
                       "legacy_static", "wind_on_moved"):
            self.assertIn(signal, proof)
        for mode in ("AUTO", "ON", "OFF"):
            self.assertIn("GaussianSplatWorld3D.WIND_MODE_" + mode, proof)
        self.assertNotIn("_node.wind_enabled", proof)
        runner = (ROOT / "tests/runtime/run_runtime_validation.py").read_text()
        self.assertIn('"Resident HLOD Main View": RUNTIME_DIR / "test_hlod_resident_main_view.gd"', runner)

    def test_filtered_empty_scene_uses_same_project_fallback_for_caster_and_bounds(self):
        # Registered effectors can all be outside this renderer's scope. The actual
        # colour producer returns zero when its filtered payload is empty, irrespective
        # of the raw count. Caster and bound admission must take that same legal route.
        colour = (MODULE / "renderer/render_pipeline_stages.cpp").read_text()
        producer = body(colour, "static uint32_t _populate_scene_effector_payload_for_renderer(")
        self.assertRegex(producer, r"if \(payload.is_empty\(\)\)\s*\{\s*return 0;")
        caster = (MODULE / "renderer/gs_deformation_frame.h").read_text()
        self.assertIn("if (!payload.is_empty())", caster)
        publisher = (MODULE / "renderer/resident_instance_contract_publisher.cpp").read_text()
        self.assertIn("legacy_effector = wind_effectors.is_empty()", publisher)

    def test_outer_scene_cull_receives_envelope_before_draw_for_world_and_instances(self):
        for name, cls in (("gaussian_splat_world_3d", "GaussianSplatWorld3D"),
                          ("gaussian_splat_node_3d", "GaussianSplatNode3D")):
            source = (MODULE / ("nodes/" + name + ".cpp")).read_text()
            with self.subTest(node=cls):
                update = body(source, cls + "::_update_deformation_visibility_margin(")
                self.assertIn("deformation_visibility_margin_for_renderer", update)
                if cls == "GaussianSplatWorld3D":
                    self.assertIn("instance_set_extra_visibility_margin", update)
                else:
                    self.assertIn("render_instance.set_extra_visibility_margin(local_margin);", update)
                self.assertRegex(source, r'connect\(SNAME\("frame_pre_draw"\), callback\)')
                self.assertRegex(source, r'disconnect\(SNAME\("frame_pre_draw"\), callback\)')

    def test_manager_hands_every_node_its_envelope_inside_frame_pre_draw(self):
        # Nodes connect to frame_pre_draw themselves only without a manager. With one, the envelope reaches the
        # RenderingServer through this chain; a link that is missing or deferred is one frame too late for the cull.
        wrapper = (MODULE / "nodes/gaussian_splat_render_instance.h").read_text(encoding="utf-8")
        self.assertIn("->instance_set_extra_visibility_margin(rid, extra_margin)",
                      body(wrapper, "void set_extra_visibility_margin("))
        node = (MODULE / "nodes/gaussian_splat_node_3d.cpp").read_text(encoding="utf-8")
        frame_pass = body(node, "void GaussianSplatNode3D::run_frame_pass(")
        self.assertRegex(frame_pass, r"p_pass == FRAME_PASS_PRE_DRAW\) \{\s*node->_update_deformation_visibility_margin\(&view\);")
        manager = (MODULE / "core/gaussian_splat_manager.cpp").read_text(encoding="utf-8")
        handler = body(manager, "void GaussianSplatManager::_on_frame_pre_draw(")
        self.assertRegex(handler, r"\n    GaussianSplatNode3D::run_frame_pass\(GaussianSplatNode3D::FRAME_PASS_PRE_DRAW, nodes, ")
        self.assertRegex(body(manager, "void GaussianSplatManager::_connect_frame_callbacks("),
                         r'&GaussianSplatManager::_on_frame_pre_draw\);[\s\S]*connect\(SNAME\("frame_pre_draw"\), callback\)')
        # Nobody but the wrapper may change a node's instance, or its record of what was sent would be wrong.
        for name in ("gaussian_splat_node_3d.cpp", "gaussian_splat_node_helpers.cpp"):
            source = (MODULE / "nodes" / name).read_text(encoding="utf-8")
            self.assertNotRegex(source, r"->instance_(set|geometry_set|attach)_", name)

    def test_guard_lane_reaches_this_suite_and_fails_closed(self):
        spec = importlib.util.spec_from_file_location("ws_runner", ROOT / "tests/ci/run_module_tests.py")
        runner = importlib.util.module_from_spec(spec)
        sys.modules[spec.name] = runner
        spec.loader.exec_module(runner)
        with mock.patch.object(runner, "_run_message_guard", return_value=None) as invoke:
            runner._run_required_message_guards()
        self.assertIn(runner._run_hlod_wind_contract_tests, [c.args[0] for c in invoke.call_args_list])
        with mock.patch.object(runner, "_run_command", return_value=(0, "", "")):
            self.assertFalse(runner._run_hlod_wind_contract_tests()[0])


def body_gd(text, name):
    return text.split("func " + name + "(", 1)[1].split("\nfunc ", 1)[0]


class HlodRowEffectorFreshness(unittest.TestCase):
    # HLOD rows pack per-row sphere-effector slot masks. Effector edits advance only the effector generation,
    # so every HLOD row-freshness check must mix it in (Codex P2 on #1518). Red if a site reads the raw
    # instance generation again, or if the helper drops the effector generation.
    def test_hlod_row_generation_mixes_the_effector_generation(self):
        publisher = (MODULE / "renderer/resident_instance_contract_publisher.cpp").read_text(encoding="utf-8")
        helper = body(publisher, "uint64_t GaussianSplatRenderer::hlod_row_generation(")
        self.assertIn("get_instance_generation_for_renderer(this)", helper)
        self.assertIn("get_sphere_effector_generation_for_renderer(this)", helper)
        self.assertIn("_mix_generation(", helper)

    def test_no_hlod_row_freshness_site_reads_the_raw_instance_generation(self):
        for rel in ("renderer/resident_instance_contract_publisher.cpp", "renderer/gaussian_splat_renderer.cpp"):
            text = (MODULE / rel).read_text(encoding="utf-8")
            for line in text.splitlines():
                if not re.search(r"(?<![A-Za-z_])director->get_instance_generation_for_renderer\(this\)", line):
                    continue
                # Only the publication readback identity diagnostics may keep the raw value.
                self.assertIn("current_instance_generation", line, rel + ": " + line.strip())

if __name__ == "__main__":
    unittest.main()
