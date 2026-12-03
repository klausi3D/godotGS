#!/usr/bin/env python3
"""Fail a "painterly" GDScript test that cannot see whether painterly was refused.

PR-11b (owner decision OD-4a): the screen-space painterly pass is not ported.
Painterly is refused explicitly and renderer-wide: while it is enabled,
``get_render_stats()`` reports ``painterly_refusal_reason =
painterly_pending_per_splat_stylisation`` and counts the refused raster passes
in ``painterly_refused_frames``; the frame is drawn exactly as without
painterly. The probe this guard demands moved with it, from the
``stage_raster_painterly`` path probe (constant false now) to the refusal probe.
The history below is why the guard exists at all: a painterly request that is
swallowed without a signal is the defect, then and now.

WHY THIS GUARD EXISTS (#997, #851)
----------------------------------
Every painterly test this repository shipped was vacuous. They enabled
painterly, asserted ``visible_splats > 0`` -- which is identical on the
baseline raster -- and passed. None of them supplied a ``PainterlyMaterial``,
so ``RasterStage`` rejected the painterly path with
``RenderFallbackReason::PAINTERLY_MATERIAL_UNAVAILABLE``
(``modules/gaussian_splatting/renderer/render_pipeline_stages.cpp:2561-2566``)
and rendered the baseline instead. Measured on a real scan at ``b915afc51c5``:
a painterly-enabled frame without a material was *bit-identical* to a
painterly-disabled frame (0 differing pixels of 518,400). No painterly defect
could have turned any of those tests red.

THE CONTRACT
------------
A GDScript test that turns painterly ON must **reference** the probe that shows
what became of the request: the refusal probe ``painterly_refusal_reason`` or
``painterly_refused_frames`` (PR-11b). ``stage_raster_painterly`` alone no
longer counts: it is constant false, so a test reading only it cannot tell a
refused request from a swallowed one.

And the product must still publish that probe (rule 7, PR-11b): the raster
stage counts a painterly request (``record_painterly_refused_frame()`` under
``p_context.painterly_enabled``), the render stats publish both refusal
stats, and the reason literal is the one key. Deleting any of these swallows
the request silently, and the guard goes red without a GPU.

Declared limit, stated because it is the difference between what this guard
checks and what a reader might assume: this is a REFERENCE test, not an
assertion test. A file that copies the refusal probe into a metrics
dictionary, or merely names it in a comment, satisfies the rule. Statically
distinguishing "reads the probe and fails on it" from "mentions the probe" is
not something a regex can do; what this guard buys is that a painterly test
cannot be written in total ignorance of the path it is running, and that adding
one silently is impossible. The assertion itself is reviewed by humans.

So: every discovered file either references the refusal probe, or is named in
``ALLOWLIST`` with a reason.

FAIL-CLOSED RULES
-----------------
Each of these is a failure, not a warning, because each one is a way for this
guard to look green while checking nothing:

1. Discovery found no painterly-enabling file at all. The guard's own matcher
   has then broken (a renamed setter, a moved directory), and "nothing to
   check" must never read the same as "checked and clean".
2. A discovered file neither asserts the path nor is allowlisted.
3. An allowlist entry names a file that does not exist.
4. An allowlist entry names a file that no longer enables painterly.
5. An allowlist entry names a file that DOES assert the path. The list is
   shrink-only: once a test is repaired, its exemption has to go.
6. A search root does not exist.
7. The product no longer publishes the refusal probe (PR-11b wiring, see
   ``PRODUCT_WIRING``): a deleted call, stat or key fails the run.

DECLARED SCOPE LIMIT
--------------------
GDScript only. C++ doctest cases under ``modules/gaussian_splatting/tests/``
also call ``set_painterly_enabled(true)``, but they assert host-side state
plumbing (which node owns the renderer-wide flag) and run in lanes with no
RenderingDevice, so there is no painterly frame for them to observe. That is a
real blind spot, stated rather than silently designed around: a C++ test that
starts making claims about painterly *pixels* is not covered here.
"""

from __future__ import annotations

import argparse
import re
import sys
import tempfile
from pathlib import Path
from typing import Dict, List, Sequence, Tuple

ROOT = Path(__file__).resolve().parents[2]

#: Directories scanned for GDScript tests. A missing root fails the run (rule 6)
#: rather than quietly shrinking the search.
SEARCH_ROOTS: Tuple[str, ...] = (
    "tests",
    "modules/gaussian_splatting/tests",
    "scripts/tools",
)

#: Turning painterly on. Any of these makes a file painterly-behavioural.
#: The dynamic ``call("set_enable_painterly", true)`` form is listed explicitly.
#: It is how tests/examples/godot/test_project/scenes/painterly_test.gd writes
#: it, and a first cut of this guard that only matched the direct call silently
#: skipped that file -- the single most vacuous painterly test in the repo.
ENABLE_PATTERNS: Tuple[re.Pattern, ...] = (
    re.compile(r"set_enable_painterly\s*\(\s*true\s*\)"),
    re.compile(r"set_painterly_enabled\s*\(\s*true\s*\)"),
    re.compile(r"""\.\s*call\s*\(\s*["'](?:set_enable_painterly|set_painterly_enabled)["']\s*,\s*true\s*\)"""),
    re.compile(r"""["']painterly/enabled["']\s*,\s*true"""),
    re.compile(r"\bpainterly/enabled\s*=\s*true\b"),
    re.compile(r"\benable_painterly\s*=\s*true\b"),
)

#: The probe that shows what became of a painterly request (PR-11b): the refusal
#: reason or the refusal counter. ``stage_raster_painterly`` is deliberately not
#: in it: it is constant false since the screen-space pass was removed.
PATH_ASSERTION_PATTERN = re.compile(r"\bpainterly_refus(?:al_reason|ed_frames)\b")

#: The refusal key. Must equal the literal the product defines (rule 7).
REFUSAL_KEY = "painterly_pending_per_splat_stylisation"

#: Rule 7: (repo-relative file, regex, exact count, what it proves). Comments are
#: stripped before matching, so a commented-out call does not count.
PRODUCT_WIRING: Tuple[Tuple[str, str, int, str], ...] = (
    ("modules/gaussian_splatting/renderer/render_pipeline_stages.cpp",
     r"if\s*\(\s*p_context\.painterly_enabled\s*\)\s*\{\s*renderer->record_painterly_refused_frame\(\)\s*;",
     1, "the raster stage counts a painterly request instead of swallowing it"),
    # PR-11b-2 deleted the painterly raster path. This entry replaces the PR-11b-1 pin
    # `raster_input.painterly_requested = false;` (the field went with the path) and is as
    # strict: any of the path's names coming back in the raster stage turns it red.
    ("modules/gaussian_splatting/renderer/render_pipeline_stages.cpp",
     r"\b(?:painterly_requested|painterly_active|resolve_painterly_output|render_painterly\w*)\b",
     0, "no painterly raster path exists for the request to reach"),
    ("modules/gaussian_splatting/renderer/gaussian_splat_renderer.cpp",
     r"refused_frames\.fetch_add\(\s*1\b",
     1, "record_painterly_refused_frame() counts"),
    ("modules/gaussian_splatting/renderer/render_diagnostics_orchestrator.cpp",
     r'stats\["painterly_refusal_reason"\]\s*=',
     1, "the render stats publish the refusal reason"),
    ("modules/gaussian_splatting/renderer/render_diagnostics_orchestrator.cpp",
     r'stats\["painterly_refused_frames"\]\s*=',
     1, "the render stats publish the refusal counter"),
    ("modules/gaussian_splatting/renderer/render_diagnostics_orchestrator.cpp",
     r'r_metrics\["stage_raster_painterly"\]\s*=\s*false\s*;',
     1, "the legacy stat stage_raster_painterly stays constant false"),
    ("modules/gaussian_splatting/renderer/painterly_refusal.h",
     r'PAINTERLY_REFUSAL_REASON\s*=\s*"' + REFUSAL_KEY + r'"\s*;',
     1, "the refusal reason is the one key"),
)

#: Repo-relative POSIX path -> why this test is allowed to enable painterly
#: without observing the painterly path. Shrink-only: rule 5 fails the run if an
#: entry here starts asserting the path, so a repaired test cannot keep its
#: exemption.
ALLOWLIST: Dict[str, str] = {
    "tests/test_gaussian_splat_visibility.gd": (
        "Toggle-safety regression sample, not a painterly render test: it asserts only "
        "that splats stay visible across a painterly on/off/on cycle and makes no claim "
        "about the painterly image. It runs with no PainterlyMaterial by design, because "
        "the regression it guards (#0 splats after a toggle) is on the baseline fallback."
    ),
    "tests/examples/godot/test_project/scenes/painterly_test.gd": (
        "API-surface smoke check invoked with --headless by "
        "modules/gaussian_splatting/tests/PAINTERLY_AUDIT_RUNBOOK.md. It asserts the thing "
        "that was actually broken and is checkable without a GPU -- that 'painterly/material' "
        "exists and round-trips -- and states in its own output that it does NOT verify the "
        "render path. It builds no camera or viewport, and the scene director refuses to "
        "create a renderer without a RenderingDevice, so a refusal-probe assertion here would "
        "be permanently skipped or a false failure. Since PR-11b the property is settable but "
        "refused; the GPU proof of the refusal (reason, counter, world and objects drawn, frame "
        "unchanged) is _run_painterly_refusal_proof() in tests/runtime/test_hlod_resident_main_view.gd."
    ),
    "tests/examples/godot/test_toggle_painterly.gd": (
        "Documentation sample of the node API, listed in tests/ci/validate_automation.py. "
        "It prints visibility counts and asserts nothing about the rendered frame."
    ),
}


def _iter_gd_files() -> List[Path]:
    files: List[Path] = []
    for root_name in SEARCH_ROOTS:
        root = ROOT / root_name
        if not root.is_dir():
            raise FileNotFoundError(
                f"search root '{root_name}' does not exist; the guard would have "
                f"scanned less than it claims"
            )
        files.extend(sorted(p for p in root.rglob("*.gd") if p.is_file()))
    # A file can sit under two roots only if one nests in the other; dedupe on
    # the resolved path so it is judged once.
    unique: Dict[Path, None] = {}
    for path in files:
        unique.setdefault(path.resolve(), None)
    return list(unique)


def _enables_painterly(text: str) -> bool:
    return any(pattern.search(text) for pattern in ENABLE_PATTERNS)


def _asserts_path(text: str) -> bool:
    return bool(PATH_ASSERTION_PATTERN.search(text))


def _strip_cpp_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    return re.sub(r"//[^\n]*", "", text)


def check_product_wiring(root: Path) -> List[str]:
    """Rule 7: the product still refuses painterly visibly (PR-11b)."""
    failures: List[str] = []
    for rel, pattern, expected, what in PRODUCT_WIRING:
        path = root / rel
        if not path.is_file():
            failures.append(f"{rel}: missing; cannot prove that {what}.")
            continue
        code = _strip_cpp_comments(path.read_text(encoding="utf-8", errors="replace"))
        found = len(re.findall(pattern, code))
        if found != expected:
            failures.append(
                f"{rel}: expected {expected} match(es) of the refusal wiring proving that {what}, found "
                f"{found}. Without it a painterly request is swallowed silently (PR-11b, OD-4a)."
            )
    return failures


def _rel(path: Path) -> str:
    return path.resolve().relative_to(ROOT).as_posix()


def check(root: Path = ROOT) -> Tuple[List[str], Dict[str, bool]]:
    """Return (failures, {relative_path: asserts_the_painterly_path})."""
    failures: List[str] = []
    enabling: Dict[str, bool] = {}

    for path in _iter_gd_files():
        try:
            text = path.read_text(encoding="utf-8", errors="replace")
        except OSError as exc:  # pragma: no cover - unreadable file is a real failure
            failures.append(f"{_rel(path)}: could not be read ({exc})")
            continue
        if not _enables_painterly(text):
            continue
        rel = _rel(path)
        enabling[rel] = _asserts_path(text)

    # Rule 1: discovery must find something.
    if not enabling:
        failures.append(
            "no GDScript file under "
            + ", ".join(SEARCH_ROOTS)
            + " was found enabling painterly. Either the enable-pattern list is stale "
            "(a renamed setter) or the search roots moved. A guard that finds nothing "
            "to check has not checked anything."
        )

    # Rule 2: an unexplained vacuous painterly test.
    for rel, asserts in sorted(enabling.items()):
        if asserts or rel in ALLOWLIST:
            continue
        failures.append(
            f"{rel}: enables painterly but never reads the refusal probe "
            f"('painterly_refusal_reason' or 'painterly_refused_frames'), so it cannot tell "
            f"a refused painterly request from one swallowed silently (PR-11b; #997 for the "
            f"history). Assert the refusal, or add an entry to ALLOWLIST in "
            f"{Path(__file__).name} saying why this test makes no claim about painterly."
        )

    # Rules 3-5: the allowlist must stay honest and shrink.
    for rel, reason in sorted(ALLOWLIST.items()):
        if not reason.strip():
            failures.append(f"ALLOWLIST['{rel}'] has an empty reason.")
        target = root / rel
        if not target.is_file():
            failures.append(
                f"ALLOWLIST['{rel}'] names a file that does not exist. Remove the stale "
                f"entry; a stale exemption silently widens the guard's blind spot."
            )
            continue
        if rel not in enabling:
            failures.append(
                f"ALLOWLIST['{rel}'] names a file that no longer enables painterly. "
                f"Remove the entry."
            )
            continue
        if enabling[rel]:
            failures.append(
                f"ALLOWLIST['{rel}'] now reads the refusal probe and no longer "
                f"needs an exemption. Remove the entry -- this list is shrink-only."
            )

    # Rule 7: the product side of the probe.
    failures.extend(check_product_wiring(root))

    return failures, enabling


def _self_test() -> int:
    """Mutation-check the guard: every rule must be shown to fire."""
    cases: List[Tuple[str, bool]] = []

    with tempfile.TemporaryDirectory() as tmp:
        fake = Path(tmp)
        (fake / "tests").mkdir()

        # Rule 7 needs product sources in the fake root: the minimal text each
        # PRODUCT_WIRING pattern matches. A case mutates one of them (None
        # deletes it) to show the rule fires on that mutation.
        wiring = {
            "modules/gaussian_splatting/renderer/render_pipeline_stages.cpp": (
                "if (p_context.painterly_enabled) {\n\trenderer->record_painterly_refused_frame();\n}\n"),
            "modules/gaussian_splatting/renderer/gaussian_splat_renderer.cpp":
                "s.refused_frames.fetch_add(1, std::memory_order_acq_rel);\n",
            "modules/gaussian_splatting/renderer/render_diagnostics_orchestrator.cpp": (
                'stats["painterly_refusal_reason"] = r;\nstats["painterly_refused_frames"] = n;\n'
                'r_metrics["stage_raster_painterly"] = false;\n'),
            "modules/gaussian_splatting/renderer/painterly_refusal.h":
                f'static constexpr const char *PAINTERLY_REFUSAL_REASON = "{REFUSAL_KEY}";\n',
        }

        def run_against(files: Dict[str, str], allowlist: Dict[str, str],
                        wiring_changes: Dict[str, object] = None):
            product = dict(wiring)
            product.update(wiring_changes or {})
            written = []
            for name, body in list(product.items()) + list(files.items()):
                if body is None:
                    continue
                target = fake / name
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_text(body, encoding="utf-8")
                written.append(target)
            global ROOT, SEARCH_ROOTS, ALLOWLIST
            saved = (ROOT, SEARCH_ROOTS, ALLOWLIST)
            ROOT, SEARCH_ROOTS, ALLOWLIST = fake, ("tests",), allowlist
            try:
                return check(fake)[0]
            finally:
                ROOT, SEARCH_ROOTS, ALLOWLIST = saved
                for target in written:
                    if target.exists():
                        target.unlink()

        good = "func f():\n\tnode.set_enable_painterly(true)\n\tassert(stats.painterly_refusal_reason != \"\")\n"
        good_counter = "func f():\n\tnode.set_enable_painterly(true)\n\tassert(stats.painterly_refused_frames > 0)\n"
        # The probe before PR-11b: constant false now, so it no longer satisfies the contract.
        old_probe = "func f():\n\tnode.set_enable_painterly(true)\n\tassert(not stats.stage_raster_painterly)\n"
        vacuous = "func f():\n\tnode.set_enable_painterly(true)\n\tassert(visible > 0)\n"
        neutral = "func f():\n\tpass\n"

        cases.append((
            "rule 1: no painterly file discovered",
            bool(run_against({"tests/a.gd": neutral}, {})),
        ))
        cases.append((
            "rule 2: vacuous painterly test flagged",
            any("never reads" in f for f in run_against({"tests/a.gd": vacuous}, {})),
        ))
        cases.append((
            "rule 2 negative: asserting test accepted",
            not run_against({"tests/a.gd": good}, {}),
        ))
        cases.append((
            "rule 2 negative: a test reading the refusal counter accepted",
            not run_against({"tests/a.gd": good_counter}, {}),
        ))
        cases.append((
            "rule 2: a test reading only stage_raster_painterly (constant false since PR-11b) flagged",
            any("never reads" in f for f in run_against({"tests/a.gd": old_probe}, {})),
        ))
        stages = "modules/gaussian_splatting/renderer/render_pipeline_stages.cpp"
        diagnostics = "modules/gaussian_splatting/renderer/render_diagnostics_orchestrator.cpp"
        cases.append((
            "rule 7: the raster stage swallows the request (record call deleted)",
            any("swallowing" in f for f in run_against({"tests/a.gd": good}, {}, {
                stages: "if (p_context.painterly_enabled) {\n}\n"})),
        ))
        cases.append((
            "rule 7: the record call only in a comment",
            any("swallowing" in f for f in run_against({"tests/a.gd": good}, {}, {
                stages: "// if (p_context.painterly_enabled) { renderer->record_painterly_refused_frame(); }\n"})),
        ))
        cases.append((
            "rule 7: the request reaches a painterly path again",
            any("no painterly raster path" in f for f in run_against({"tests/a.gd": good}, {}, {
                stages: "if (p_context.painterly_enabled) {\n\trenderer->record_painterly_refused_frame();\n}\n"
                        "raster_input.painterly_requested = p_context.painterly_enabled;\n"})),
        ))
        cases.append((
            "rule 7: the painterly raster stage comes back",
            any("no painterly raster path" in f for f in run_against({"tests/a.gd": good}, {}, {
                stages: "if (p_context.painterly_enabled) {\n\trenderer->record_painterly_refused_frame();\n}\n"
                        "r_result = render_painterly_or_baseline_stage(in, out);\n"})),
        ))
        cases.append((
            "rule 7 negative: a deleted path named only in a comment is not a path",
            not run_against({"tests/a.gd": good}, {}, {
                stages: "if (p_context.painterly_enabled) {\n\trenderer->record_painterly_refused_frame();\n}\n"
                        "// render_painterly_or_baseline_stage() was deleted\n"}),
        ))
        cases.append((
            "rule 7: the counter stat is not published",
            any("refusal counter" in f for f in run_against({"tests/a.gd": good}, {}, {
                diagnostics: 'stats["painterly_refusal_reason"] = r;\nr_metrics["stage_raster_painterly"] = false;\n'})),
        ))
        cases.append((
            "rule 7: stage_raster_painterly reports a path again",
            any("constant false" in f for f in run_against({"tests/a.gd": good}, {}, {
                diagnostics: 'stats["painterly_refusal_reason"] = r;\nstats["painterly_refused_frames"] = n;\n'
                             'r_metrics["stage_raster_painterly"] = raster.painterly_active;\n'})),
        ))
        cases.append((
            "rule 7: the reason is another key",
            any("one key" in f for f in run_against({"tests/a.gd": good}, {}, {
                "modules/gaussian_splatting/renderer/painterly_refusal.h":
                    'static constexpr const char *PAINTERLY_REFUSAL_REASON = "unsupported_view_or_material";\n'})),
        ))
        cases.append((
            "rule 7: a wiring source deleted",
            any("missing" in f for f in run_against({"tests/a.gd": good}, {}, {
                "modules/gaussian_splatting/renderer/gaussian_splat_renderer.cpp": None})),
        ))
        cases.append((
            "rule 3: allowlist entry for a missing file",
            any("does not exist" in f for f in run_against({"tests/a.gd": vacuous}, {
                "tests/a.gd": "ok", "tests/gone.gd": "stale"})),
        ))
        cases.append((
            "rule 4: allowlist entry that no longer enables painterly",
            any("no longer enables" in f for f in run_against(
                {"tests/a.gd": vacuous, "tests/b.gd": neutral},
                {"tests/a.gd": "ok", "tests/b.gd": "stale"})),
        ))
        cases.append((
            "rule 5: allowlist entry that now asserts the path",
            any("shrink-only" in f for f in run_against(
                {"tests/a.gd": good, "tests/b.gd": vacuous},
                {"tests/a.gd": "redundant", "tests/b.gd": "ok"})),
        ))
        cases.append((
            "rule 6: missing search root",
            _missing_root_fires(fake),
        ))
        cases.append((
            "enable-pattern: painterly/enabled = true in a .tscn-style assignment",
            any("never reads" in f for f in run_against(
                {"tests/a.gd": 'func f():\n\tnode.set("painterly/enabled", true)\n'}, {})),
        ))
        cases.append((
            'enable-pattern: dynamic call("set_enable_painterly", true)',
            any("never reads" in f for f in run_against(
                {"tests/a.gd": 'func f():\n\tnode.call("set_enable_painterly", true)\n'}, {})),
        ))

    failed = [name for name, ok in cases if not ok]
    for name, ok in cases:
        print(f"  [{'PASS' if ok else 'FAIL'}] {name}")
    print(f"self-test: {len(cases) - len(failed)}/{len(cases)} mutations flagged")
    if failed:
        print("check_painterly_test_non_vacuity: guard failed self-test", file=sys.stderr)
        return 1
    return 0


def _missing_root_fires(fake: Path) -> bool:
    global ROOT, SEARCH_ROOTS
    saved = (ROOT, SEARCH_ROOTS)
    ROOT, SEARCH_ROOTS = fake, ("tests", "does/not/exist")
    try:
        check(fake)
    except FileNotFoundError:
        return True
    finally:
        ROOT, SEARCH_ROOTS = saved
    return False


def main(argv: Sequence[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--self-test", action="store_true",
                        help="mutation-check the guard itself and exit")
    args = parser.parse_args(argv)

    if args.self_test:
        return _self_test()

    try:
        failures, scanned = check()
    except FileNotFoundError as exc:
        print(f"check_painterly_test_non_vacuity: guard failed: {exc}", file=sys.stderr)
        return 1

    print(f"check_painterly_test_non_vacuity: {len(scanned)} GDScript file(s) enable painterly")
    # Label from the value the guard actually computed, never from allowlist
    # membership: in the one run where rule 2 fires, an allowlist-derived label
    # would print "asserts path" for the very file stderr is reporting as vacuous.
    for rel in sorted(scanned):
        if scanned[rel]:
            mark = "asserts path"
        elif rel in ALLOWLIST:
            mark = "allowlisted, does NOT assert path"
        else:
            mark = "VACUOUS - neither asserts nor allowlisted"
        print(f"  - {rel} ({mark})")

    if failures:
        print("check_painterly_test_non_vacuity: guard failed", file=sys.stderr)
        for failure in failures:
            print(f"  - {failure}", file=sys.stderr)
        return 1
    print("check_painterly_test_non_vacuity: OK")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
