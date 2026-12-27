#!/usr/bin/env python3
"""Discrimination tests for tests/ci/check_shipped_project_scripts.py (#833, #1019).

A guard that only ever passes proves nothing. Every detector here is exercised
twice: once with the defect, which must make the guard RED, and once with the
*correct* spelling of the same construct, which must stay GREEN. The
false-positive halves are not padding -- the guard's first draft blanked string
literals to whitespace, which turned `Engine.get_singleton("GaussianSplatManager")`
(correct) into something indistinguishable from `Performance.get_singleton()`
(the #833 defect) and flagged six innocent files. `test_engine_get_singleton_
with_argument_is_clean` is that counterexample.

Two further tests cover the guard's own failure modes, because "found nothing
to check" must never read as "passed": an empty corpus and a stale exclusion
path both exit 2.

Fixtures are complete synthetic repository roots in a temp directory -- the
committed tree is never touched and never read.
"""

from __future__ import annotations

import importlib.util
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "tests" / "ci" / "check_shipped_project_scripts.py"
spec = importlib.util.spec_from_file_location("check_shipped_project_scripts", SCRIPT)
assert spec and spec.loader
guard = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = guard
spec.loader.exec_module(guard)


CLEAN_GD = """extends Node

func _ready() -> void:
\tvar manager = Engine.get_singleton("GaussianSplatManager")
\tvar label := "ready" if manager else "missing"
\tprint(label)
"""

CLEAN_TSCN = """[gd_scene load_steps=2 format=3]

[ext_resource type="Script" path="res://clean.gd" id="1"]

[node name="Root" type="Node"]
script = ExtResource("1")

[node name="Child" type="Node" parent="." index="0"]
"""


CLEAN_OVERLAY_CPP = """#include "gaussian_splat_performance_overlay.h"
// A comment quoting "gaussian_splatting/not_registered" is prose, not a read.
void f(Performance *perf) {
	const uint64_t drawn = Engine::get_singleton()->get_frames_drawn();
	read("gaussian_splatting/registered_one");
	perf->get_custom_monitor(id);
}
"""


def _synthetic_registry(count: int = guard.EXPECTED_MONITOR_COUNT) -> str:
    """A minimal performance_monitors.cpp shaped like the real one.

    The guard refuses to run unless it parses exactly EXPECTED_MONITOR_COUNT
    ids, so the fixture carries that many; `registered_one` is the id the
    "clean" test reads.
    """
    ids = ["registered_one"] + ["filler_monitor_%02d" % i for i in range(count - 1)]
    rows = "\n".join(
        '        { "gaussian_splatting/%s", callable_mp(this, &X::_get_%s) },' % (i, i)
        for i in ids)
    return (
        "void GaussianSplattingPerformanceMonitors::_register_monitor_definitions(Performance *p) {\n"
        "    const MonitorDefinition monitor_definitions[] = {\n"
        + rows + "\n"
        "    };\n"
        "}\n"
        "\nvoid GaussianSplattingPerformanceMonitors::_something_else() {\n"
        '    // "gaussian_splatting/not_in_the_table" must not widen the set.\n'
        "}\n"
    )


class GuardFixture:
    """A synthetic repository root: one clean .gd, one clean .tscn, plus the
    upstream GDScript corpus that the guard must skip."""

    def __init__(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.root = Path(self._tmp.name)
        (self.root / "shipped").mkdir(parents=True)
        self.write("shipped/clean.gd", CLEAN_GD)
        self.write("shipped/clean.tscn", CLEAN_TSCN)
        # The excluded upstream corpus, with a file that WOULD be flagged.
        self.write(
            "modules/gdscript/tests/scripts/parser/errors/invalid_ternary_operator.gd",
            'func t():\n\tvar x = 1 < 2 ? "yes" : "no"\n',
        )
        # A stand-in monitor registry, shaped like the real one: the guard
        # derives the registered-id set from the literals inside
        # _register_monitor_definitions(), and refuses to run if it cannot
        # parse a plausible number of them.
        self.write("/".join(guard.MONITOR_REGISTRY), _synthetic_registry())
        # A stand-in for the one performance overlay (#1084): detector 8 asserts
        # it exists and checks its monitor literals; detector 7 lets it (and
        # only it) read the engine frame counters.
        self.write("/".join(guard.OVERLAY_CPP), CLEAN_OVERLAY_CPP)

    def write(self, rel: str, text: str) -> None:
        path = self.root / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")

    def run(self) -> tuple[int, list[str]]:
        return guard.run(self.root)

    def detectors(self) -> list[str]:
        _code, messages = self.run()
        found = []
        for line in messages:
            if "[" in line and "]" in line:
                found.append(line.split("[", 1)[1].split("]", 1)[0])
        return found

    def close(self) -> None:
        self._tmp.cleanup()


class ShippedProjectScriptGuardTests(unittest.TestCase):
    def setUp(self) -> None:
        self.fx = GuardFixture()
        self.addCleanup(self.fx.close)

    # ---- baseline ---------------------------------------------------------

    def test_clean_tree_passes_and_says_what_it_scanned(self) -> None:
        code, messages = self.fx.run()
        self.assertEqual(code, 0, messages)
        self.assertTrue(any("clean:" in m for m in messages), messages)

    def test_upstream_gdscript_corpus_is_excluded(self) -> None:
        # The fixture's modules/gdscript/tests/... file contains a C ternary.
        # If the exclusion stopped working this test goes red, which is the
        # point: the exclusion is policy, not an accident of the walk.
        code, _ = self.fx.run()
        self.assertEqual(code, 0)

    # ---- detector 1: C ternary -------------------------------------------

    def test_c_ternary_is_flagged(self) -> None:
        self.fx.write("shipped/bad.gd",
                      "func f(a):\n\tvar x = a > 0 ? 1 : 2\n\treturn x\n")
        code, messages = self.fx.run()
        self.assertEqual(code, 1, messages)
        self.assertIn("gdscript-c-ternary", self.fx.detectors())

    def test_gdscript_conditional_expression_is_clean(self) -> None:
        self.fx.write("shipped/ok.gd",
                      "func f(a):\n\tvar x = 1 if a > 0 else 2\n\treturn x\n")
        self.assertEqual(self.fx.run()[0], 0)

    def test_question_mark_inside_a_string_is_clean(self) -> None:
        self.fx.write("shipped/str.gd",
                      'func f():\n\tprint("what? really?")\n\tprint(\'a?b\')\n')
        self.assertEqual(self.fx.run()[0], 0)

    def test_question_mark_inside_a_comment_is_clean(self) -> None:
        self.fx.write("shipped/cmt.gd",
                      "func f():\n\t# is this a ternary? no.\n\tpass\n")
        self.assertEqual(self.fx.run()[0], 0)

    def test_question_mark_inside_a_triple_quoted_docstring_is_clean(self) -> None:
        self.fx.write("shipped/doc.gd",
                      'func f():\n\t"""why? because.\n\tstill? yes."""\n\tpass\n')
        self.assertEqual(self.fx.run()[0], 0)

    # ---- detector 2: zero-argument get_singleton --------------------------

    def test_zero_arg_get_singleton_is_flagged(self) -> None:
        self.fx.write("shipped/perf.gd",
                      "func f():\n\tvar p = Performance.get_singleton()\n\treturn p\n")
        code, messages = self.fx.run()
        self.assertEqual(code, 1, messages)
        self.assertIn("gdscript-zero-arg-get-singleton", self.fx.detectors())

    def test_engine_get_singleton_with_argument_is_clean(self) -> None:
        # Regression: masking string literals to whitespace made this read as
        # the zero-argument form and produced six false positives.
        self.fx.write(
            "shipped/engine.gd",
            'func f():\n\treturn Engine.get_singleton("GaussianSplatManager")\n')
        code, messages = self.fx.run()
        self.assertEqual(code, 0, messages)

    def test_get_singleton_with_empty_string_argument_is_clean(self) -> None:
        self.fx.write("shipped/empty.gd",
                      'func f():\n\treturn Engine.get_singleton("")\n')
        self.assertEqual(self.fx.run()[0], 0)

    # ---- detector 3: silently discarded node-header attributes ------------

    def test_script_inside_node_header_is_flagged(self) -> None:
        self.fx.write("shipped/hdr.tscn", """[gd_scene load_steps=2 format=3]

[ext_resource type="Script" path="res://clean.gd" id="1"]

[node name="Root" type="Node" script=ExtResource("1")]
""")
        code, messages = self.fx.run()
        self.assertEqual(code, 1, messages)
        self.assertIn("scene-unknown-node-header-attribute", self.fx.detectors())
        self.assertTrue(any("property line" in m for m in messages), messages)

    def test_script_as_a_property_line_is_clean(self) -> None:
        # The same scene written the Godot 4 way. Without this half, the
        # detector could be "always red on any scene with a script".
        self.assertEqual(self.fx.run()[0], 0)

    def test_legal_header_attributes_are_clean(self) -> None:
        self.fx.write("shipped/legal.tscn", """[gd_scene load_steps=2 format=3]

[ext_resource type="PackedScene" path="res://clean.tscn" id="3"]

[node name="Root" type="Node"]

[node name="Inst" parent="." index="1" instance=ExtResource("3")]

[node name="Grouped" type="Node" parent="." groups=["a", "b"]]
""")
        code, messages = self.fx.run()
        self.assertEqual(code, 0, messages)

    def test_equals_inside_a_quoted_node_name_is_clean(self) -> None:
        # `=` is legal in a node name (the invalid set is `. : @ / " %`,
        # core/string/ustring.cpp:5338). Scanning the raw header body read it
        # as an attribute boundary and rejected correct engine output.
        self.fx.write("shipped/eqname.tscn", """[gd_scene load_steps=1 format=3]

[node name="Speed=Fast" type="Label"]
""")
        code, messages = self.fx.run()
        self.assertEqual(code, 0, messages)

    def test_equals_inside_a_quoted_group_name_is_clean(self) -> None:
        self.fx.write("shipped/eqgroup.tscn", """[gd_scene load_steps=1 format=3]

[node name="Root" type="Node" groups=["kind=enemy"]]
""")
        code, messages = self.fx.run()
        self.assertEqual(code, 0, messages)

    def test_unknown_attribute_after_a_quoted_value_is_still_flagged(self) -> None:
        # Masking quoted spans must not blind the detector to a real unknown
        # key that follows one -- otherwise the false-positive fix would be a
        # false-negative fix.
        self.fx.write("shipped/eqmixed.tscn", """[gd_scene load_steps=2 format=3]

[ext_resource type="Script" path="res://clean.gd" id="1"]

[node name="A=B" type="Node" script=ExtResource("1")]
""")
        code, messages = self.fx.run()
        self.assertEqual(code, 1, messages)
        self.assertIn("scene-unknown-node-header-attribute", self.fx.detectors())
        self.assertTrue(any("`script=`" in m for m in messages), messages)

    def test_node_paths_written_by_godot_itself_is_clean(self) -> None:
        # `scene/resources/resource_format_text.cpp:1989` emits ` node_paths=`
        # into the header whenever a node has a deferred NodePath property --
        # i.e. the moment a shipped script gains an exported Node reference
        # wired in the editor. Flagging it would be a false accusation against
        # correct engine output, and the finding's own advice would make the
        # scene wrong.
        self.fx.write("shipped/nodepaths.tscn", """[gd_scene load_steps=2 format=3]

[ext_resource type="Script" path="res://clean.gd" id="1"]

[node name="Root" type="Node" node_paths=PackedStringArray("target")]
script = ExtResource("1")
target = NodePath("Child")

[node name="Child" type="Node" parent="."]
""")
        code, messages = self.fx.run()
        self.assertEqual(code, 0, messages)

    # ---- detector 4: Godot 3 theme overrides ------------------------------

    def test_godot3_theme_override_is_flagged(self) -> None:
        self.fx.write("shipped/theme.tscn", """[gd_scene load_steps=1 format=3]

[node name="Root" type="Panel"]
custom_styles/panel = null
""")
        code, messages = self.fx.run()
        self.assertEqual(code, 1, messages)
        self.assertIn("scene-godot3-theme-override", self.fx.detectors())
        self.assertTrue(
            any("theme_override_styles/panel" in m for m in messages), messages)

    def test_godot4_theme_override_is_clean(self) -> None:
        self.fx.write("shipped/theme4.tscn", """[gd_scene load_steps=1 format=3]

[node name="Root" type="Panel"]
theme_override_styles/panel = null
""")
        self.assertEqual(self.fx.run()[0], 0)

    # ---- detectors 5 and 6: monitor-id closure -----------------------------

    def test_unregistered_monitor_id_is_flagged(self) -> None:
        self.fx.write(
            "shipped/mon.gd",
            'func f():\n'
            '\treturn Performance.get_custom_monitor("gaussian_splatting/no_such_monitor")\n')
        code, messages = self.fx.run()
        self.assertEqual(code, 1, messages)
        self.assertIn("gdscript-unregistered-monitor", self.fx.detectors())

    def test_registered_monitor_id_is_clean(self) -> None:
        self.fx.write(
            "shipped/mon_ok.gd",
            'func f():\n'
            '\treturn Performance.get_custom_monitor("gaussian_splatting/registered_one")\n')
        code, messages = self.fx.run()
        self.assertEqual(code, 0, messages)

    def test_id_outside_the_registration_table_does_not_widen_the_set(self) -> None:
        # The fixture registry mentions "gaussian_splatting/not_in_the_table"
        # in a LATER function. Parsing the whole file would accept it; the
        # guard stops at the next top-level function, so it must not.
        self.fx.write(
            "shipped/outside.gd",
            'func f():\n'
            '\treturn Performance.get_custom_monitor("gaussian_splatting/not_in_the_table")\n')
        code, messages = self.fx.run()
        self.assertEqual(code, 1, messages)
        self.assertIn("gdscript-unregistered-monitor", self.fx.detectors())

    def test_monitor_id_quoted_in_a_comment_is_not_a_read(self) -> None:
        # A doc comment that names an unregistered monitor is prose, not a
        # read. Without comment masking the detector flagged it, which forced
        # the comment to dodge with backticks -- the tell that the detector was
        # scanning raw source.
        self.fx.write(
            "shipped/comment.gd",
            'func f():\n'
            '\t# was "gaussian_splatting/no_such_monitor", removed: no producer\n'
            '\treturn Performance.get_custom_monitor("gaussian_splatting/registered_one")\n')
        code, messages = self.fx.run()
        self.assertEqual(code, 0, messages)

    def test_every_runtime_id_spelling_the_review_found_is_flagged(self) -> None:
        # An independent review carried a phantom id through the `+`-only
        # detector with all four of these. Each is its own fixture file so a
        # regression names the spelling that came back.
        spellings = {
            "const_prefix": (
                'const MONITOR_PREFIX := "gaussian_splatting/"\n'
                "func f(name: String):\n"
                "\treturn Performance.get_custom_monitor(MONITOR_PREFIX + name)\n"),
            "percent_format": (
                "func f(name: String):\n"
                '\treturn Performance.get_custom_monitor("gaussian_splatting/%s" % name)\n'),
            "path_join": (
                "func f(name: String):\n"
                '\treturn Performance.get_custom_monitor("gaussian_splatting/".path_join(name))\n'),
            "str_concat": (
                "func f(name: String):\n"
                '\treturn Performance.get_custom_monitor(str("gaussian_splatting/", name))\n'),
        }
        for label, body in spellings.items():
            with self.subTest(spelling=label):
                fixture = GuardFixture()
                self.addCleanup(fixture.close)
                fixture.write("shipped/%s.gd" % label, body)
                code, messages = fixture.run()
                self.assertEqual(code, 1, messages)
                self.assertIn("gdscript-monitor-id-built-at-runtime",
                              fixture.detectors())

    def test_central_helper_forwarding_a_parameter_is_clean(self) -> None:
        # The correct shape: call sites pass complete literals, one helper
        # forwards its parameter. Flagging this would make the rule
        # unimplementable rather than strict.
        self.fx.write(
            "shipped/helper.gd",
            "func _monitor(id: String):\n"
            "\tif not Performance.has_custom_monitor(id):\n"
            "\t\treturn null\n"
            "\treturn Performance.get_custom_monitor(id)\n"
            "func f():\n"
            '\treturn _monitor("gaussian_splatting/registered_one")\n')
        code, messages = self.fx.run()
        self.assertEqual(code, 0, messages)

    def test_trim_prefix_recovering_a_short_name_is_clean(self) -> None:
        # `trim_prefix` removes the prefix from a complete id; it cannot build
        # one. Same exemption class as `begins_with`.
        self.fx.write(
            "shipped/trim.gd",
            'const IDS := ["gaussian_splatting/registered_one"]\n'
            "func f():\n"
            "\tfor monitor_id in IDS:\n"
            '\t\tvar key := monitor_id.trim_prefix("gaussian_splatting/")\n'
            "\t\tprint(key, Performance.get_custom_monitor(monitor_id))\n")
        code, messages = self.fx.run()
        self.assertEqual(code, 0, messages)

    def test_monitor_id_built_by_concatenation_is_flagged(self) -> None:
        # The blind spot this closes: with the id assembled at run time, the
        # detector above sees no literal and reports nothing, so a file full of
        # phantom reads would pass. The concatenation itself is the finding.
        self.fx.write(
            "shipped/concat.gd",
            'func _m(name: String) -> float:\n'
            '\treturn Performance.get_custom_monitor("gaussian_splatting/" + name)\n')
        code, messages = self.fx.run()
        self.assertEqual(code, 1, messages)
        self.assertIn("gdscript-monitor-id-built-at-runtime", self.fx.detectors())

    def test_prefix_used_to_filter_an_enumeration_is_clean(self) -> None:
        # `begins_with(prefix)` over `get_custom_monitor_names()` is the
        # legitimate use of the bare prefix and must not be flagged.
        self.fx.write(
            "shipped/enumerate.gd",
            'func f() -> Array:\n'
            '\tvar out := []\n'
            '\tfor n in Performance.get_custom_monitor_names():\n'
            '\t\tif str(n).begins_with("gaussian_splatting/"):\n'
            '\t\t\tout.append(str(n))\n'
            '\treturn out\n')
        code, messages = self.fx.run()
        self.assertEqual(code, 0, messages)

    # ---- detector 7: no second performance overlay (#1084) -----------------

    def test_performance_overlay_class_name_is_flagged(self) -> None:
        self.fx.write("shipped/hud.gd", "extends MarginContainer\nclass_name GaussianPerformanceOverlay\n")
        code, messages = self.fx.run()
        self.assertEqual(code, 1, messages)
        self.assertIn("second-performance-overlay", self.fx.detectors())

    def test_perf_overlay_class_name_in_any_case_is_flagged(self) -> None:
        self.fx.write("shipped/hud.gd", "extends Control\nclass_name MyPERFOverlay\n")
        self.assertIn("second-performance-overlay", self.fx.detectors())

    def test_overlay_file_name_is_flagged(self) -> None:
        self.fx.write("shipped/ui/performance_overlay.gd", "extends Control\n")
        self.assertIn("second-performance-overlay", self.fx.detectors())

    def test_scene_loading_an_overlay_scene_is_flagged(self) -> None:
        self.fx.write(
            "shipped/level.tscn",
            '[gd_scene load_steps=2 format=3]\n\n'
            '[ext_resource type="PackedScene" path="res://scenes/ui/performance_overlay.tscn" id="2"]\n\n'
            '[node name="Root" type="Node3D"]\n\n'
            '[node name="PerformanceOverlay" parent="." instance=ExtResource("2")]\n')
        code, messages = self.fx.run()
        self.assertEqual(code, 1, messages)
        self.assertIn("second-performance-overlay", self.fx.detectors())

    def test_scene_using_the_engine_overlay_class_is_clean(self) -> None:
        self.fx.write(
            "shipped/level.tscn",
            '[gd_scene format=3]\n\n'
            '[node name="Root" type="Node3D"]\n\n'
            '[node name="PerformanceOverlay" type="GaussianSplatPerformanceOverlay" parent="."]\n')
        code, messages = self.fx.run()
        self.assertEqual(code, 0, messages)

    def test_script_drawing_a_frame_rate_readout_is_flagged(self) -> None:
        self.fx.write(
            "shipped/fps_label.gd",
            "extends Label\n\nfunc _process(_d):\n"
            "\tvar fps = Engine.get_frames_per_second()\n"
            "\tself.text = str(fps)\n")
        code, messages = self.fx.run()
        self.assertEqual(code, 1, messages)
        self.assertIn("second-performance-overlay", self.fx.detectors())

    def test_bare_text_assignment_in_a_label_script_is_flagged(self) -> None:
        # ONLY the bare form: `extends Label` scripts write their own `text`.
        self.fx.write(
            "shipped/fps_label.gd",
            "extends Label\n\nfunc _process(_d):\n"
            "\tvar fps = Engine.get_frames_per_second()\n"
            "\ttext = str(fps)\n")
        code, messages = self.fx.run()
        self.assertEqual(code, 1, messages)
        self.assertIn("second-performance-overlay", self.fx.detectors())

    def test_variable_merely_ending_in_text_is_not_a_ui_write(self) -> None:
        self.fx.write(
            "shipped/recorder.gd",
            "extends Node\n\nfunc _process(_d):\n"
            "\tvar fps = Engine.get_frames_per_second()\n"
            "\tvar context = fps\n\tvar mytext = str(fps)\n\tprint(mytext, context)\n")
        code, messages = self.fx.run()
        self.assertEqual(code, 0, messages)

    def test_frame_rate_readout_via_set_text_is_flagged(self) -> None:
        self.fx.write(
            "shipped/fps_label.gd",
            "extends Node\n\nfunc _process(_d):\n"
            "\t$Label.set_text(\"%d\" % Performance.get_monitor(Performance.TIME_FPS))\n")
        self.assertIn("second-performance-overlay", self.fx.detectors())

    def test_frame_rate_recorded_without_ui_text_is_clean(self) -> None:
        # Benchmark recorders read the frame rate and print or store it.
        self.fx.write(
            "shipped/recorder.gd",
            "extends Node\n\nfunc _process(_d):\n"
            "\tvar fps = Engine.get_frames_per_second()\n\tprint(\"FPS: %d\" % fps)\n"
            "\tif fps == 0:\n\t\tpass\n")
        code, messages = self.fx.run()
        self.assertEqual(code, 0, messages)

    def test_ui_text_without_a_frame_rate_read_is_clean(self) -> None:
        self.fx.write(
            "shipped/label.gd",
            "extends Label\n\n# get_frames_per_second() in a comment is prose\n"
            "func _ready():\n\ttext = \"TIME_FPS\"\n")
        code, messages = self.fx.run()
        self.assertEqual(code, 0, messages)

    def test_module_cpp_reading_frame_counters_is_flagged(self) -> None:
        self.fx.write(
            "modules/gaussian_splatting/nodes/other_hud.cpp",
            "void f() {\n\tdouble fps = Engine::get_singleton()->get_frames_per_second();\n}\n")
        code, messages = self.fx.run()
        self.assertEqual(code, 1, messages)
        self.assertIn("second-performance-overlay", self.fx.detectors())

    def test_frame_counter_named_in_a_cpp_comment_is_clean(self) -> None:
        self.fx.write(
            "modules/gaussian_splatting/nodes/other.cpp",
            "// Engine::get_frames_drawn() is read by the overlay only.\n/* get_frames_per_second() */\nvoid f() {}\n")
        code, messages = self.fx.run()
        self.assertEqual(code, 0, messages)

    def test_module_tests_may_read_frame_counters(self) -> None:
        self.fx.write(
            "modules/gaussian_splatting/tests/test_overlay.h",
            "TEST_CASE(\"x\") { CHECK(Engine::get_singleton()->get_frames_drawn() >= 0); }\n")
        code, messages = self.fx.run()
        self.assertEqual(code, 0, messages)

    # ---- detector 8: the overlay's C++ monitor ids ---------------------------

    def test_overlay_cpp_unregistered_monitor_is_flagged(self) -> None:
        self.fx.write("/".join(guard.OVERLAY_CPP),
                      CLEAN_OVERLAY_CPP + 'void g() { read("gaussian_splatting/no_such_monitor"); }\n')
        code, messages = self.fx.run()
        self.assertEqual(code, 1, messages)
        self.assertIn("cpp-overlay-unregistered-monitor", self.fx.detectors())

    def test_overlay_cpp_id_built_at_runtime_is_flagged(self) -> None:
        self.fx.write("/".join(guard.OVERLAY_CPP),
                      CLEAN_OVERLAY_CPP + 'void g() { perf->get_custom_monitor(String("gaussian_splatting/") + name); }\n')
        code, messages = self.fx.run()
        self.assertEqual(code, 1, messages)
        self.assertIn("gdscript-monitor-id-built-at-runtime", self.fx.detectors())

    def test_missing_overlay_cpp_is_an_error_not_a_pass(self) -> None:
        (self.fx.root.joinpath(*guard.OVERLAY_CPP)).unlink()
        code, messages = self.fx.run()
        self.assertEqual(code, 2, messages)

    def test_overlay_cpp_without_any_monitor_literal_is_an_error_not_a_pass(self) -> None:
        self.fx.write("/".join(guard.OVERLAY_CPP), "void f() {}\n")
        code, messages = self.fx.run()
        self.assertEqual(code, 2, messages)

    def test_unparseable_monitor_registry_is_an_error_not_a_pass(self) -> None:
        registry = self.fx.root.joinpath(*guard.MONITOR_REGISTRY)
        registry.write_text("// the table moved\n", encoding="utf-8")
        code, messages = self.fx.run()
        self.assertEqual(code, 2, messages)
        self.assertTrue(any("not found" in m or "derivation" in m for m in messages), messages)

    def _run_with_monitor_count(self, count: int) -> None:
        self.fx.write("/".join(guard.MONITOR_REGISTRY), _synthetic_registry(count))
        code, messages = self.fx.run()
        self.assertEqual(code, 2, messages)
        self.assertTrue(
            any("%d monitor ids parsed" % count in m
                and "EXPECTED_MONITOR_COUNT is %d" % guard.EXPECTED_MONITOR_COUNT in m
                for m in messages), messages)

    def test_one_monitor_too_few_is_an_error_not_a_pass(self) -> None:
        self._run_with_monitor_count(guard.EXPECTED_MONITOR_COUNT - 1)

    def test_one_monitor_too_many_is_an_error_not_a_pass(self) -> None:
        self._run_with_monitor_count(guard.EXPECTED_MONITOR_COUNT + 1)

    def test_missing_monitor_registry_is_an_error_not_a_pass(self) -> None:
        self.fx.root.joinpath(*guard.MONITOR_REGISTRY).unlink()
        code, messages = self.fx.run()
        self.assertEqual(code, 2, messages)

    # ---- the guard's own failure modes ------------------------------------

    def test_empty_corpus_is_an_error_not_a_pass(self) -> None:
        (self.fx.root / "shipped" / "clean.gd").unlink()
        (self.fx.root / "shipped" / "clean.tscn").unlink()
        code, messages = self.fx.run()
        self.assertEqual(code, 2, messages)
        self.assertTrue(any("corpus is empty" in m for m in messages), messages)

    def test_stale_exclusion_path_is_an_error_not_a_pass(self) -> None:
        for path in sorted(
                (self.fx.root / "modules" / "gdscript" / "tests").rglob("*"),
                reverse=True):
            path.rmdir() if path.is_dir() else path.unlink()
        (self.fx.root / "modules" / "gdscript" / "tests").rmdir()
        code, messages = self.fx.run()
        self.assertEqual(code, 2, messages)
        self.assertTrue(any("no longer exist" in m for m in messages), messages)


class RealTreeTests(unittest.TestCase):
    """The detectors must be able to see the actual shipped defects, not only
    synthetic ones. Pins the two constructs #833/#1019 were about against the
    guard's own masking logic."""

    def test_masking_preserves_line_numbers(self) -> None:
        src = 'a\n"""x\ny"""\n# ?\nb ? c : d\n'
        lines = guard.strip_gdscript_strings_and_comments(src)
        self.assertEqual(len(lines), 6)
        self.assertIn("?", lines[4])
        self.assertNotIn("?", lines[3])

    def test_repository_tree_is_clean(self) -> None:
        code, messages = guard.run(ROOT)
        self.assertEqual(code, 0, "\n".join(messages))


if __name__ == "__main__":
    unittest.main()
