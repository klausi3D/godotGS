"""CLN-RT01: the HLOD route's setup refusal keys, derived from source, against the owner table.

Source/wiring contracts only; not runtime or GPU evidence. The key set is derived from the four functions that
decide whether a setup can take the HLOD route, from the LOD-off leaves-cut verdict (one-route PR-7, OD-3), from the
in-core auto-tree refusal (one-route PR-6), from the causes of the route's emergency brake and from the route's per-frame
provisioning refusals (PR-11a-3b-2), from the object admission at registration (PR-11a-3c1), from the max_splats
refusal on the route (PR-11a-3c2), from the world admission against the route budget (PR-11a-3c3) and from a refused
run-time change of that budget (PR-11a-3c4); twelve sources in all
(docs/reference/hlod_refusal_owners.json names them), so the table
cannot drift: a new key without a row fails, and so does a row whose key no source emits any more. A source that
returns anything other than a string literal or nullptr fails too, because its keys could not be derived.
"""
import importlib.util
import json
import re
import sys
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
MODULE = ROOT / "modules/gaussian_splatting"
TABLE = ROOT / "docs/reference/hlod_refusal_owners.json"
ADR = ROOT / "docs/architecture/adr-one-route-many-producers.md"
PUBLISHER = MODULE / "renderer/resident_instance_contract_publisher.cpp"
RENDERER = MODULE / "renderer/gaussian_splat_renderer.cpp"
WORLD_3D = MODULE / "nodes/gaussian_splat_world_3d.cpp"
AUTO_ROUTE = MODULE / "lod/hlod_auto_route.h"
LOD_OFF = MODULE / "renderer/hlod_lod_off_cut.h"
DIAGNOSTICS = MODULE / "renderer/render_diagnostics_orchestrator.cpp"
RESIDENT_AUTO_TREE = MODULE / "lod/hlod_resident_auto_tree.cpp"
ROUTE_EXIT = MODULE / "renderer/hlod_route_exit.h"
BUDGET_CLASSES = MODULE / "renderer/hlod_budget_classes.h"

LITERAL = r'"([A-Za-z0-9_:]+)"'


def strip_comments(text):
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    return re.sub(r"//[^\n]*", "", text)


def body(text, signature):
    if text.count(signature) != 1:
        raise AssertionError(f"expected exactly one definition of {signature!r}, found {text.count(signature)}")
    start = text.index("{", text.index(signature))
    depth, end = 1, start + 1
    while depth:
        depth += (text[end] == "{") - (text[end] == "}")
        end += 1
    return text[start:end]


def source_body(path, signature):
    return body(strip_comments(path.read_text(encoding="utf-8")), signature)


def returned_literals(code, what, allowed_other=("nullptr",)):
    """Every `return X;` in code: a string literal (collected) or one of allowed_other. Anything else fails."""
    keys = set()
    returns = re.findall(r"\breturn\b([^;]*);", code)
    if not returns:
        raise AssertionError(f"{what}: no return statement found; the parser no longer sees this function")
    for expr in returns:
        expr = expr.strip()
        match = re.fullmatch(LITERAL, expr)
        if match:
            keys.add(match.group(1))
        elif expr not in allowed_other:
            raise AssertionError(f"{what}: `return {expr};` is not a string literal, so its key cannot be derived")
    return keys


def streaming_unsupported_keys():
    return returned_literals(source_body(PUBLISHER, "GaussianSplatRenderer::hlod_streaming_unsupported_reason("),
                             "hlod_streaming_unsupported_reason()")


def auto_route_refusal_keys():
    return returned_literals(source_body(WORLD_3D, "GaussianSplatWorld3D::_hlod_auto_route_refusal("),
                             "_hlod_auto_route_refusal()")


def shadow_route_refusal_keys():
    return returned_literals(source_body(RENDERER, "GaussianSplatRenderer::_hlod_shadow_route_refusal("),
                             "_hlod_shadow_route_refusal()")


def lod_off_refusal_keys():
    return returned_literals(source_body(LOD_OFF, "inline const char *hlod_lod_off_refusal_reason("),
                             "hlod_lod_off_refusal_reason()")


def resident_auto_tree_keys():
    # One-route PR-6 (OD-1): the hlod_reason of a resident world without a tree whose in-core tree was refused.
    return returned_literals(source_body(RESIDENT_AUTO_TREE, "const char *refusal_reason("), "refusal_reason()")


def emergency_brake_cause_keys():
    # PR-11a-3b-2: a route-owned frame whose publication a resource refused brakes; the cause is reported as
    # hlod_emergency_brake_reason = "hlod_emergency_brake:" + brake_cause_name(cause).
    return returned_literals(source_body(ROUTE_EXIT, "inline const char *brake_cause_name("), "brake_cause_name()")


def object_admission_refusal_keys():
    # PR-11a-3c1: an object asset refused at registration (old + new do not fit the route's limit).
    return returned_literals(source_body(BUDGET_CLASSES, "inline const char *object_admission_refusal_reason("),
                             "object_admission_refusal_reason()")


def max_splats_refusal_keys():
    # PR-11a-3c2: a max_splats value (setter, preset, LOD off, world contract) the route refused; the old value stays.
    return returned_literals(source_body(BUDGET_CLASSES, "inline const char *max_splats_refusal_reason("),
                             "max_splats_refusal_reason()")


def world_admission_refusal_keys():
    # PR-11a-3c3: a world refused against the route budget G before install (or deferred without a device).
    return returned_literals(source_body(BUDGET_CLASSES, "inline const char *world_refusal_reason("), "world_refusal_reason()")


def budget_change_refusal_keys():
    # PR-11a-3c4: a run-time change of G the installed world does not fit; G_old stays.
    return returned_literals(source_body(BUDGET_CLASSES, "inline const char *budget_change_refusal_reason("), "budget_change_refusal_reason()")


def provision_refusal_keys(code=None):
    # PR-11a-3b-2: provision_hlod_route_frame() refuses through refuse("<paged key>", "<key>"); both keys are derived. A
    # call with anything but two string literals fails, because its keys could not be derived.
    if code is None:
        code = source_body(PUBLISHER, "bool GaussianSplatRenderer::provision_hlod_route_frame(")
    calls = re.findall(r"(?<![A-Za-z0-9_])refuse\(([^;]*)\);", code)
    if not calls:
        raise AssertionError("provision_hlod_route_frame(): no refuse() call found; the parser no longer sees this function")
    keys = set()
    for args in calls:
        match = re.fullmatch(LITERAL + r"\s*,\s*" + LITERAL, args.strip())
        if not match:
            raise AssertionError(f"provision_hlod_route_frame(): `refuse({args.strip()})` is not two string literals")
        keys.update(match.groups())
    return keys


def plan_world_keys(domain_keys):
    code = source_body(AUTO_ROUTE, "inline WorldPlan plan_world(")
    keys = set()
    assignments = re.findall(r"\bplan\.reason\s*=\s*([^;]*);", code)
    if not assignments:
        raise AssertionError("plan_world(): no plan.reason assignment found; the parser no longer sees this function")
    for expr in assignments:
        expr = expr.strip()
        literal = re.fullmatch(LITERAL, expr)
        if literal:
            keys.add(literal.group(1))
        elif expr == "String(AUTO_ROUTE_UNAVAILABLE_PREFIX) + p_in.domain_refusal":
            prefix = re.search(r'AUTO_ROUTE_UNAVAILABLE_PREFIX\s*=\s*"([^"]+)"', AUTO_ROUTE.read_text(encoding="utf-8"))
            if not prefix:
                raise AssertionError("AUTO_ROUTE_UNAVAILABLE_PREFIX is not a string literal")
            keys.update(prefix.group(1) + domain for domain in domain_keys)
        else:
            raise AssertionError(f"plan_world(): `plan.reason = {expr};` is not a form this test can derive")
    returns = {r.strip() for r in re.findall(r"\breturn\b([^;]*);", code)}
    if returns != {"plan"}:
        raise AssertionError(f"plan_world(): unexpected returns {sorted(returns)}")
    return keys


def derived_rows():
    domains = auto_route_refusal_keys()
    rows = set()
    rows.update(("hlod_streaming_unsupported_reason", key) for key in streaming_unsupported_keys())
    rows.update(("hlod_auto_route_refusal", key) for key in domains)
    rows.update(("plan_world", key) for key in plan_world_keys(domains))
    rows.update(("hlod_shadow_route_refusal", key) for key in shadow_route_refusal_keys())
    rows.update(("hlod_lod_off_refusal", key) for key in lod_off_refusal_keys())
    rows.update(("hlod_resident_auto_tree_refusal", key) for key in resident_auto_tree_keys())
    rows.update(("hlod_emergency_brake_cause", key) for key in emergency_brake_cause_keys())
    rows.update(("hlod_route_provision_refusal", key) for key in provision_refusal_keys())
    rows.update(("hlod_object_admission_refusal", key) for key in object_admission_refusal_keys())
    rows.update(("hlod_max_splats_refusal", key) for key in max_splats_refusal_keys())
    rows.update(("hlod_world_admission_refusal", key) for key in world_admission_refusal_keys())
    rows.update(("hlod_budget_change_refusal", key) for key in budget_change_refusal_keys())
    return rows


def emitted_reason_literals():
    """Every reason string the publisher can store or emit: hlod_reason assignments, fallback() calls, and the
    returns of its reason functions. A demotion or paged-key mapping whose input is not in this set is dead."""
    publisher = strip_comments(PUBLISHER.read_text(encoding="utf-8"))
    instancing = strip_comments((MODULE / "renderer/render_instancing_orchestrator.cpp").read_text(encoding="utf-8"))
    found = set()
    for text in (publisher, instancing):
        for stmt in re.findall(r"\bhlod_reason\s*=\s*([^;]*);", text):
            found.update(re.findall(LITERAL, stmt))
        for stmt in re.findall(r"\bfallback\(([^;]*);", text):
            found.update(re.findall(LITERAL, stmt))
    found.update(returned_literals(body(publisher, "static const char *hlod_paged_reason_key("),
                                   "hlod_paged_reason_key()", allowed_other=("p_base",)))
    found.update(streaming_unsupported_keys())
    return found


def load_table():
    return json.loads(TABLE.read_text(encoding="utf-8"))


class HlodRefusalTable(unittest.TestCase):
    def test_derived_keys_equal_the_owner_table(self):
        derived = derived_rows()
        # Lower bound: the parsers must still see each source. Every source but one emits at least one key today;
        # _hlod_auto_route_refusal() emits none since PR-11b (painterly, its last domain, is refused renderer-wide, OD-4a).
        # Its parser still fails closed (a source with no return, or a non-literal return, raises), and
        # test_painterly_is_refused_renderer_wide_not_by_the_route pins that it emits nothing.
        for source in ("hlod_streaming_unsupported_reason", "plan_world",
                       "hlod_shadow_route_refusal", "hlod_lod_off_refusal", "hlod_resident_auto_tree_refusal",
                       "hlod_emergency_brake_cause", "hlod_route_provision_refusal", "hlod_object_admission_refusal",
                       "hlod_max_splats_refusal", "hlod_world_admission_refusal", "hlod_budget_change_refusal"):
            self.assertTrue(any(s == source for s, _ in derived), f"no key derived from {source}")
        table = {(row["source"], row["key"]) for row in load_table()["rows"]}
        self.assertEqual(len(table), len(load_table()["rows"]), "duplicate (source, key) rows in the owner table")
        self.assertEqual(sorted(derived - table), [], "refusal keys without an owner row in " + str(TABLE.relative_to(ROOT)))
        self.assertEqual(sorted(table - derived), [], "owner rows whose key no source emits any more")

    def test_every_row_names_a_real_owner_and_a_published_diagnostic(self):
        adr = ADR.read_text(encoding="utf-8")
        diagnostics = DIAGNOSTICS.read_text(encoding="utf-8")
        published = set(re.findall(r'stats\["([a-z0-9_]+)"\]', diagnostics))
        self.assertTrue("hlod_reason" in published, "the stats parser no longer sees the render stats")
        for row in load_table()["rows"]:
            what = f'{row["source"]}:{row["key"]}'
            owner = row["owner"]
            issue = re.fullmatch(r"#[1-9][0-9]*", owner)
            task = re.fullmatch(r"CLN-[A-Z]+[0-9]+(?:-[0-9]+)?", owner)
            pr = re.fullmatch(r"one-route PR-([0-9]+)", owner)
            case = re.fullmatch(r"one-route (C[0-9][a-z]?)", owner)
            self.assertTrue(issue or task or pr or case, f"{what}: owner {owner!r} is not an issue, task, PR or case")
            if task:
                self.assertIn(owner, adr, f"{what}: task {owner} is not in the one-route ADR")
            if pr:
                self.assertIn(f"| PR-{pr.group(1)} |", adr, f"{what}: PR-{pr.group(1)} is not in ADR section 12.7.4")
            if case:
                self.assertIn(f"**{case.group(1)}**", adr, f"{what}: case {case.group(1)} is not in ADR section 12.7.2")
            self.assertTrue(row["diagnostic"], f"{what}: no diagnostic")
            for stat in row["diagnostic"]:
                self.assertTrue(stat in published, f"{what}: diagnostic {stat} is not a published render stat")

    def test_shadow_instance_filter_is_gone(self):
        # Path (a) and its shadow-caster instance filter were deleted (one-route PR-2): no source may emit or map it.
        self.assertNotIn("shadow_instance_filter", {key for _, key in derived_rows()})
        for path in (PUBLISHER, RENDERER, WORLD_3D, AUTO_ROUTE, MODULE / "renderer/gaussian_splat_renderer.h"):
            self.assertNotIn("shadow_instance_filter", strip_comments(path.read_text(encoding="utf-8")), str(path))

    def test_lod_off_is_a_leaves_cut_not_a_route_refusal(self):
        # One-route PR-7 (OD-3): LOD off keeps the world on the HLOD route as a leaves cut. No setup source may refuse
        # the route for it any more, and no reason, demotion or paged mapping may name the old canonical-leaves keys.
        for _, key in derived_rows():
            self.assertNotIn("lod_disabled", key)
        old = ("lod_disabled_canonical_leaves", "hlod_paged_lod_disabled", "\"lod_disabled\"")
        for path in (PUBLISHER, RENDERER, WORLD_3D, AUTO_ROUTE):
            code = strip_comments(path.read_text(encoding="utf-8"))
            for key in old:
                self.assertNotIn(key, code, f"{path.relative_to(ROOT)} still names {key}")
        # Wiring: the publisher applies the leaves policy and the verdict, reports the refusal key and counts it, and the
        # counter is a published render stat. A deleted call leaves the key in the table but never emitted.
        publisher = strip_comments(PUBLISHER.read_text(encoding="utf-8"))
        # The verdict goes through hlod_lod_off_verdict(), which reads the snapshot the cut was selected from (#1586).
        for call in ("gs_hlod_lod_off::apply_leaves_policy(spec)", "gs_hlod_lod_off::classify(", "verdict = hlod_lod_off_verdict(",
                     "gs_hlod_lod_off::hlod_lod_off_refusal_reason(", "++state.hlod_lod_off_not_admitted_frames"):
            self.assertEqual(publisher.count(call), 1, f"publisher wiring {call!r}")
        diagnostics = strip_comments(DIAGNOSTICS.read_text(encoding="utf-8"))
        self.assertIn('stats["hlod_lod_off_not_admitted_frames"]', diagnostics)

    def test_painterly_is_refused_renderer_wide_not_by_the_route(self):
        # PR-11b (OD-4a): the screen-space painterly pass is gone. Painterly refuses nothing on the route: no setup source
        # emits a painterly key, no demotion or paged mapping names one, and the world node does not read the setting.
        self.assertEqual(auto_route_refusal_keys(), set(), "_hlod_auto_route_refusal() emits a key again")
        for source, key in derived_rows():
            self.assertNotIn("painterly", key, f"{source} emits {key}")
        for path in (PUBLISHER, WORLD_3D, AUTO_ROUTE):
            code = strip_comments(path.read_text(encoding="utf-8"))
            for token in ("painterly_enabled", "hlod_paged_painterly_enabled", "get_painterly_config"):
                self.assertNotIn(token, code, f"{path.relative_to(ROOT)} still names {token}")
        # The refusal itself is renderer-wide: one key, published in the render stats.
        diagnostics = strip_comments(DIAGNOSTICS.read_text(encoding="utf-8"))
        self.assertEqual(diagnostics.count('stats["painterly_refusal_reason"]'), 1)
        self.assertEqual(diagnostics.count('stats["painterly_refused_frames"]'), 1)
        refusal = (MODULE / "renderer/painterly_refusal.h").read_text(encoding="utf-8")
        self.assertIn('PAINTERLY_REFUSAL_REASON = "painterly_pending_per_splat_stylisation";', refusal)

    def test_canonical_path_c_is_gone_and_a_refused_view_idles(self):
        # PR-11a-1: path (c), the canonical GPU-culled whole-tree bundle a resident world drew in every view the route
        # refused, is deleted. No renderer source may name the canonical bundle or its capacity, the only non-relative
        # publication is the idle bundle, and the frame's fallback idles for EVERY world kind (no streaming-only branch
        # that would leave a bound canonical copy drawing).
        renderer_dir = MODULE / "renderer"
        for path in sorted(renderer_dir.rglob("*.cpp")) + sorted(renderer_dir.rglob("*.h")):
            code = strip_comments(path.read_text(encoding="utf-8"))
            for token in ("hlod_canonical", "canonical_capacity", "idle_hlod_streaming_bundle"):
                self.assertNotIn(token, code, f"{path.relative_to(ROOT)} still names {token}")
        publisher = strip_comments(PUBLISHER.read_text(encoding="utf-8"))
        publish = body(publisher, "bool GaussianSplatRenderer::publish_hlod_bundle(bool p_relative) {")
        self.assertIn("if (!p_relative) { return idle_hlod_bundle(); }", publish)
        prepare = body(publisher, "bool GaussianSplatRenderer::prepare_hlod_frame(const RenderFrameContext &p_context) {")
        signature = "auto fallback = [&](const char *p_reason, bool p_view_only = false) {"
        fallback = body(prepare[prepare.index(signature):], signature)
        self.assertIn("idle_hlod_bundle(with_instances, instance_draws_origin_revision)", fallback)
        self.assertNotIn("hlod_streaming", fallback, "the fallback must idle for a whole-tree world too")
        self.assertIn("note_hlod_view_refusal(p_reason)", fallback)
        idle = body(publisher, "bool GaussianSplatRenderer::idle_hlod_bundle(bool p_with_instances, uint64_t p_origin_revision) {")
        self.assertNotIn("hlod_streaming", idle, "the idle bundle must serve a whole-tree world too")
        # Every refusal is counted per key, warned once per world and reason, and published.
        note = body(publisher, "void GaussianSplatRenderer::note_hlod_view_refusal(const String &p_reason, bool p_warn) {")
        for token in ("++state.hlod_refused_views;", "hlod_refused_views_by_reason", "hlod_refusal_warned_reasons", "WARN_PRINT("):
            self.assertIn(token, note)
        diagnostics = strip_comments(DIAGNOSTICS.read_text(encoding="utf-8"))
        for stat in ("hlod_refused_views_by_reason", "hlod_multiview_refused_views", "hlod_relative_atlas_rid"):
            self.assertEqual(diagnostics.count(f'stats["{stat}"]'), 1, stat)
        self.assertNotIn('stats["hlod_canonical', diagnostics)

    def test_multiview_has_its_own_key_and_counter(self):
        # PR-11a-1: a multi-view (XR) main view is no longer folded into unsupported_view_or_material. Both gates that see
        # it, the renderer-wide #1160 skip and the route's own view gate, name hlod_view_multiview_unsupported and count it.
        header = (MODULE / "renderer/gaussian_splat_renderer.h").read_text(encoding="utf-8")
        self.assertIn('HLOD_VIEW_MULTIVIEW_UNSUPPORTED = "hlod_view_multiview_unsupported";', header)
        renderer = strip_comments(RENDERER.read_text(encoding="utf-8"))
        skip = renderer[renderer.index("if (render_view_count != 1) {"):]
        skip = skip[:skip.index("return;")]
        self.assertIn("++get_resource_state().hlod_multiview_refused_views;", skip)
        self.assertIn("note_hlod_view_refusal(HLOD_VIEW_MULTIVIEW_UNSUPPORTED", skip)
        publisher = strip_comments(PUBLISHER.read_text(encoding="utf-8"))
        prepare = body(publisher, "bool GaussianSplatRenderer::prepare_hlod_frame(const RenderFrameContext &p_context) {")
        gate = prepare[prepare.index("get_view_count() != 1) {"):]
        gate = gate[:gate.index("}")]
        self.assertIn("++state.hlod_multiview_refused_views;", gate)
        self.assertIn("return fallback(HLOD_VIEW_MULTIVIEW_UNSUPPORTED, true);", gate)
        # The generic view gate no longer tests the view count: exactly one get_view_count() test in the frame.
        self.assertEqual(prepare.count("get_view_count()"), 1)

    def test_demotion_and_paged_key_mappings_only_name_emitted_reasons(self):
        emitted = emitted_reason_literals()
        demotion = body(strip_comments(AUTO_ROUTE.read_text(encoding="utf-8")), "inline const char *demotion_cause(")
        inputs = set(re.findall(r"\breason\s*==\s*" + LITERAL, demotion))
        self.assertTrue(inputs, "the parser no longer sees demotion_cause()'s mappings")
        self.assertEqual(sorted(inputs - emitted), [], "demotion_cause() maps reasons no source emits")
        paged = body(strip_comments(PUBLISHER.read_text(encoding="utf-8")), "static const char *hlod_paged_reason_key(")
        paged_inputs = set(re.findall(r"\bbase\s*==\s*" + LITERAL, paged))
        self.assertTrue(paged_inputs, "the parser no longer sees hlod_paged_reason_key()'s mappings")
        self.assertEqual(sorted(paged_inputs - emitted), [], "hlod_paged_reason_key() maps reasons no source emits")

    def test_max_splats_refusals_are_wired_and_published(self):
        # PR-11a-3c2: every key is produced through max_splats_refusal_reason() by the validation and the reserve admission,
        # every refusal goes through note_max_splats_refusal(), and both counters are published render stats. A deleted
        # call leaves the key in the table but never emitted.
        publisher = strip_comments(PUBLISHER.read_text(encoding="utf-8"))
        for refusal in ("BELOW_COARSEST_CUT", "BELOW_COARSEST_CUT_MISSING_RESIDENCY", "ABOVE_ROUTE_RESERVE"):
            self.assertRegex(publisher, r"MaxSplatsRefusal::" + refusal + r"\b", f"publisher wiring {refusal}")
        note = body(publisher, "void GaussianSplatRenderer::note_max_splats_refusal(int64_t p_value, const String &p_reason) {")
        for token in ("++state.max_splats_refusals;", "state.max_splats_last_refusal = p_reason;", "ERR_PRINT("):
            self.assertIn(token, note)
        quality = strip_comments((MODULE / "renderer/render_quality_orchestrator.cpp").read_text(encoding="utf-8"))
        self.assertIn("renderer->note_max_splats_refusal(p_count, reason);", quality)
        diagnostics = strip_comments(DIAGNOSTICS.read_text(encoding="utf-8"))
        for stat in ("max_splats_refusals", "max_splats_last_refusal"):
            self.assertEqual(diagnostics.count(f'stats["{stat}"]'), 1, stat)

    def test_world_admission_refusals_are_wired_and_published(self):
        # PR-11a-3c3: both install paths admit before installing and apply the decision; a refused world closes the world
        # route; the admission's stats are published. A deleted call leaves the keys in the table but never emitted.
        orchestrator = strip_comments((MODULE / "renderer/render_data_orchestrator.cpp").read_text(encoding="utf-8"))
        self.assertEqual(orchestrator.count("admit_hlod_world("), 2)
        self.assertEqual(orchestrator.count("apply_hlod_world_admission(p_snapshot.hlod_snapshot, admission);"), 1)
        self.assertEqual(orchestrator.count("apply_hlod_world_admission(p_contract.hlod_snapshot, admission);"), 1)
        publisher = strip_comments(PUBLISHER.read_text(encoding="utf-8"))
        available = body(publisher, "bool GaussianSplatRenderer::hlod_world_route_available() const {")
        self.assertIn("WorldAdmission::REFUSED", available)
        apply = body(publisher, "void GaussianSplatRenderer::apply_hlod_world_admission(")
        self.assertIn("world_refusal_reason(p_decision.refusal)", apply)
        self.assertIn("WARN_PRINT(", apply)
        diagnostics = strip_comments(DIAGNOSTICS.read_text(encoding="utf-8"))
        for stat in ("hlod_budget_admission", "hlod_budget_admission_reason", "hlod_budget_admission_refusals"):
            self.assertEqual(diagnostics.count(f'stats["{stat}"]'), 1, stat)

    def test_budget_rows_carry_their_role(self):
        # PR-11a-3c4 (C-m19): a load or change refusal keeps the state before and counts no brake; a frame over G brakes.
        for row in load_table()["rows"]:
            if row["source"] in ("hlod_world_admission_refusal", "hlod_budget_change_refusal"):
                self.assertEqual(row.get("role"), "refusal", f'{row["source"]}:{row["key"]}')
            if (row["source"], row["key"]) == ("hlod_emergency_brake_cause", "frame_over_budget"):
                self.assertEqual(row.get("role"), "brake")
        self.assertIn(("hlod_emergency_brake_cause", "frame_over_budget"), derived_rows())

    def test_parsers_fail_closed(self):
        with self.assertRaises(AssertionError):
            provision_refusal_keys('{ return refuse("a", key); }')
        with self.assertRaises(AssertionError):
            provision_refusal_keys("{ return true; }")
        self.assertEqual(provision_refusal_keys('{ return refuse("a", "b"); }'), {"a", "b"})
        with self.assertRaises(AssertionError):
            returned_literals('{ if (x) { return "a"; } return some_key; }', "probe")
        with self.assertRaises(AssertionError):
            returned_literals("{ int x = 0; }", "probe")
        self.assertEqual(returned_literals('{ if (x) { return "a"; } return nullptr; }', "probe"), {"a"})
        with self.assertRaises(AssertionError):
            body("int f() { return 0; } int f() { return 1; }", "int f(")

    def test_guard_lane_runs_this_suite_and_fails_closed(self):
        spec = importlib.util.spec_from_file_location("rt01_runner", ROOT / "tests/ci/run_module_tests.py")
        runner = importlib.util.module_from_spec(spec)
        sys.modules[spec.name] = runner
        spec.loader.exec_module(runner)
        self.assertEqual(runner.HLOD_REFUSAL_TABLE_TEST_SCRIPT.resolve(), Path(__file__).resolve())
        with mock.patch.object(runner, "_run_message_guard", return_value=None) as invoke:
            runner._run_required_message_guards()
        self.assertIn(runner._run_hlod_refusal_table_tests, [c.args[0] for c in invoke.call_args_list])
        # Exit 0 without unittest's nonempty OK footer (a deleted unittest.main(), zero cases) is not a pass.
        with mock.patch.object(runner, "_run_command", return_value=(0, "", "")):
            self.assertFalse(runner._run_hlod_refusal_table_tests()[0])


if __name__ == "__main__":
    unittest.main()
