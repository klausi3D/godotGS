#!/usr/bin/env python3
"""Unit test for tests/ci/check_test_lane_coverage.py (#520).

Pins the three properties the guard's value depends on:

* the matcher reproduces **doctest's** wildcard semantics, not `fnmatch`'s,
* a wildcard declaration in `unlaned_tests` cannot silently amnesty cases written
  after it, and
* a corpus promoted into a strict lane cannot lose strict coverage without the
  guard going red (`StrictCoverageContracts` below, #846 / PR #850 round 3).

The second was a demonstrated hole: family patterns like `[TileRenderer]*` are
open-ended, so a brand-new stranded case joining an already-declared family used
to pass. The per-entry `count` closes it, and these cases keep it closed.

The third was the same shape one level up: the earlier proof for #846 mutated the
lane tuple *only*, which goes red merely because the tag stays in
`HEADLESS_GAUSSIAN_SCOPED_TAGS` and the cases become stranded. That proves the
mechanism, not the property. `StrictCoverageContracts` drives the two mutations
that actually undo a promotion - deleting both halves, and retagging a subset -
and requires each to be red.
"""

from __future__ import annotations

import importlib.util
import sys
import unittest
from dataclasses import replace
from unittest import mock
from pathlib import Path

CI_DIR = Path(__file__).resolve().parent


def _load_guard():
    spec = importlib.util.spec_from_file_location(
        "_gs_check_test_lane_coverage", CI_DIR / "check_test_lane_coverage.py"
    )
    assert spec is not None and spec.loader is not None
    module = importlib.util.module_from_spec(spec)
    sys.modules["_gs_check_test_lane_coverage"] = module
    spec.loader.exec_module(module)
    return module


GUARD = _load_guard()


class DoctestWildcardSemantics(unittest.TestCase):
    """`[` and `]` are literal in doctest; `fnmatch` would call them a char class."""

    def test_brackets_are_literal(self):
        name = "[GaussianSplatting][World][SceneTree] World node forwards overrides"
        self.assertTrue(GUARD._doctest_wildcmp(name, "*GaussianSplatting*][SceneTree]*"))
        self.assertTrue(GUARD._doctest_wildcmp(name, "*][World][SceneTree]*"))

    def test_disagrees_with_fnmatch_on_the_real_patterns(self):
        import fnmatch

        name = "[GaussianSplatting][World][SceneTree] World node forwards overrides"
        for pattern in ("*GaussianSplatting*][SceneTree]*", "*][World][SceneTree]*"):
            self.assertTrue(GUARD._doctest_wildcmp(name, pattern))
            self.assertFalse(
                fnmatch.fnmatch(name, pattern),
                "fnmatch agreeing here would mean this test proves nothing",
            )

    def test_matching_is_case_insensitive(self):
        # doctest's case_sensitive option defaults to false.
        self.assertTrue(GUARD._doctest_wildcmp("[Tag] Name", "*[tag]*"))
        self.assertTrue(GUARD._doctest_wildcmp("[tag] name", "*[TAG]*"))

    def test_question_mark_matches_exactly_one_character(self):
        self.assertTrue(GUARD._doctest_wildcmp("abc", "a?c"))
        self.assertFalse(GUARD._doctest_wildcmp("ac", "a?c"))

    def test_star_matches_empty(self):
        self.assertTrue(GUARD._doctest_wildcmp("ab", "a*b"))
        self.assertTrue(GUARD._doctest_wildcmp("axxb", "a*b"))
        self.assertFalse(GUARD._doctest_wildcmp("axxc", "a*b"))

    def test_anchored_without_stars(self):
        self.assertTrue(GUARD._doctest_wildcmp("exact", "exact"))
        self.assertFalse(GUARD._doctest_wildcmp("exact tail", "exact"))


class LaneMatching(unittest.TestCase):
    def test_exclude_beats_include(self):
        name = "[GaussianSplatting][World][SceneTree] case"
        self.assertFalse(
            GUARD._lane_matches(name, ("*GaussianSplatting*][SceneTree]*",), ("*][World][SceneTree]*",))
        )

    def test_include_without_matching_exclude(self):
        name = "[GaussianSplatting][Node][SceneTree] case"
        self.assertTrue(
            GUARD._lane_matches(name, ("*GaussianSplatting*][SceneTree]*",), ("*][World][SceneTree]*",))
        )


class DeclarationCounts(unittest.TestCase):
    """A family wildcard must not amnesty cases written after the declaration."""

    def test_required_fields_include_count(self):
        self.assertIn("count", GUARD.UNLANED_REQUIRED_FIELDS)

    def test_shipped_declarations_are_well_formed(self):
        declarations, problems = GUARD._load_unlaned_declarations()
        self.assertEqual(problems, [])
        # One-route PR-11a-3a emptied unlaned_tests (the ten path (b) cases run). An empty manifest is well formed
        # only while nothing is stranded; test_declared_counts_equal_the_real_stranded_counts checks the counts.
        if not declarations:
            self.assertEqual(GUARD.analyze().stranded, [], "an empty manifest must mean nothing is stranded")
        for entry in declarations:
            self.assertIsInstance(entry["count"], int)
            self.assertGreaterEqual(entry["count"], 1)

    def test_declared_counts_equal_the_real_stranded_counts(self):
        """The shipped counts must equal reality, so a new case cannot hide.

        Uses the guard's own analyze()/attribute() rather than re-deriving the
        lane rules: an earlier version of this test duplicated them and silently
        disagreed once the guard stopped crediting the requires-RD catalogue.
        """
        declarations, problems = GUARD._load_unlaned_declarations()
        self.assertEqual(problems, [])
        analysis = GUARD.analyze()
        matched_by, undeclared = GUARD.attribute(analysis.stranded, declarations)
        self.assertEqual(undeclared, [], "every stranded case must be declared")
        for index, entry in enumerate(declarations):
            self.assertEqual(
                matched_by[index],
                entry["count"],
                f"{entry['test_case']!r}: declares {entry['count']} but is attributed "
                f"{matched_by[index]} stranded case(s)",
            )

    def test_a_new_case_in_a_declared_family_is_not_covered_by_the_wildcard_alone(self):
        """The pattern still matches it - only the count makes it visible.

        #637: this used to hardcode the `[TileRenderer]*` declaration, so it
        broke with StopIteration the moment that family was un-quarantined -
        the same stale-fixture shape #663 removed from the sibling lane tests.
        The property under test is about trailing-wildcard families in general,
        so derive the subject from whatever the manifest currently declares.
        PR-Q6 (#906): the manifest may hold no wildcard family at all (after
        PR-Q6 only exact-name declarations remain). Then the subject is a
        synthetic family declaration; the matcher property is the same.
        """
        declarations, _ = GUARD._load_unlaned_declarations()
        family = next(
            (e for e in declarations if e["test_case"].endswith("*")),
            {"test_case": "[GaussianSplatting][SyntheticFamily] *"},
        )
        prefix = family["test_case"][:-1]
        newcomer = f"{prefix} brand new stranded case added long after the declaration"
        self.assertTrue(
            GUARD._doctest_wildcmp(newcomer, family["test_case"]),
            "the wildcard does match it - which is exactly why a count is required",
        )


class RequiresRdIsNotCoverage(unittest.TestCase):
    """The opt-in [requires-RD] catalogue must not count as CI coverage.

    Codex #658: `_build_module_test_runs()` only appends that lane under
    `--gpu` / `GS_RUN_GPU_TESTS=1`, and the blocking workflow invokes the runner
    without it. Crediting it made cases look covered when no CI lane could fail
    on them - the same under-report class as the family-wildcard hole.
    """

    def setUp(self):
        self.runner = GUARD._load_module("_rmt_rd", GUARD.CI_DIR / "run_module_tests.py")
        self.harness = GUARD._load_module("_rgh_rd", GUARD.CI_DIR / "run_gpu_harness.py")
        linkage = GUARD._load_module("_ctl_rd", GUARD.CI_DIR / "check_test_linkage.py")
        self.cases, _ = GUARD._collect_corpus(linkage._strip_comments)

    def _hits(self, name):
        module = any(
            GUARD._lane_matches(name, i, e) for _, i, e, _ in self.runner.MODULE_TEST_FILTERS
        )
        rd = any(
            GUARD._lane_matches(name, i, e) for _, i, e, _ in self.runner.REQUIRES_RD_TEST_FILTERS
        )
        gpu = any(
            GUARD._doctest_wildcmp(name, p) for b in self.harness.BATCHES for p in b.filters
        )
        return module, rd, gpu

    def test_the_requires_rd_lane_is_opt_in_in_the_runner(self):
        """If this ever becomes unconditional, the exclusion here must be revisited."""
        source = (GUARD.CI_DIR / "run_module_tests.py").read_text(encoding="utf-8")
        index = source.index("REQUIRES_RD_TEST_FILTERS:")
        appended = source.index("for name, test_filters, exclude_filters, strict in REQUIRES_RD_TEST_FILTERS", index)
        preceding = source[:appended].rstrip().splitlines()[-1]
        self.assertIn(
            "if run_gpu:",
            preceding,
            "the requires-RD lane is no longer gated on run_gpu; re-evaluate whether it "
            "should count as coverage",
        )

    # The case Codex cited, "Debug projection output matches golden gradient", runs in the required
    # RoutePipelineSceneTree GPU batch since one-route PR-11a-3a, and with it the last case only the requires-RD
    # catalogue matched left the corpus. The property is unchanged, so it is checked on a case of the same shape
    # (bare [GaussianSplatting][RequiresGPU] tag) INJECTED into the guard's own corpus: analyze() must report it
    # stranded and requires-RD-only, and attribute() must leave it undeclared, so the guard fails on it.
    SYNTHETIC_RD_ONLY = "[GaussianSplatting][RequiresGPU] Synthetic case only the requires-RD catalogue matches"

    def _analyze_with_synthetic_case(self):
        real_collect = GUARD._collect_corpus

        def collect(strip_comments):
            cases, notes = real_collect(strip_comments)
            return cases + [(self.SYNTHETIC_RD_ONLY, "synthetic_test.h")], notes

        with mock.patch.object(GUARD, "_collect_corpus", collect):
            return GUARD.analyze()

    def test_codex_cited_case_is_treated_as_stranded(self):
        name = self.SYNTHETIC_RD_ONLY
        self.assertNotIn(name, [n for n, _ in self.cases], "the synthetic name must not exist in the corpus")
        module, rd, gpu = self._hits(name)
        self.assertFalse(module)
        self.assertFalse(gpu)
        self.assertTrue(rd, "it does match requires-RD - which is exactly why crediting it hid it")
        baseline = GUARD.analyze()
        injected = self._analyze_with_synthetic_case()
        self.assertIn((name, "synthetic_test.h"), injected.stranded)
        self.assertEqual(injected.requires_rd_only, baseline.requires_rd_only + 1)
        declarations, problems = GUARD._load_unlaned_declarations()
        self.assertEqual(problems, [])
        _, undeclared = GUARD.attribute(injected.stranded, declarations)
        self.assertIn(name, [n for n, *_ in undeclared], "an undeclared requires-RD-only case must fail the guard")

    def test_requires_rd_only_cases_are_all_declared(self):
        declarations, problems = GUARD._load_unlaned_declarations()
        self.assertEqual(problems, [])
        rd_only = [
            name
            for name, _ in self.cases
            if not self._hits(name)[0] and not self._hits(name)[2] and self._hits(name)[1]
        ]
        # Since one-route PR-11a-3a no committed case is requires-RD-only; test_codex_cited_case_is_treated_as_stranded
        # injects one and shows the guard catches it, so this loop is not the only evidence.
        for name in rd_only:
            self.assertTrue(
                any(GUARD._doctest_wildcmp(name, str(e["test_case"])) for e in declarations),
                f"requires-RD-only case is undeclared: {name}",
            )

    def test_gpu_world_cases_are_not_credited_to_the_requires_rd_catalogue(self):
        """No [World] case may be stranded: the headless ones have a strict lane.

        DERIVED, never hardcoded. Until #1123 the headless [World] cases were
        stranded and declared under '[GaussianSplatting][World]*'; this test pinned
        that every stranded [World] case landed on that declaration. The strict
        'GaussianSplatting [World]' lane in run_module_tests.py now runs them, and
        every [World] case that carries [RequiresGPU] runs in a GPU batch, so the
        property is stronger: NO case whose name carries '][World]' is stranded at
        all, declared or not, and the old declaration is gone. A [World] case that
        only the requires-RD catalogue matches would be stranded, and fail here.
        """
        analysis = GUARD.analyze()
        world_cases = [name for name, _ in analysis.cases if "][World]" in name]
        self.assertTrue(world_cases, "expected [World] cases in the corpus")
        self.assertEqual(
            [name for name, _ in analysis.stranded if "][World]" in name],
            [],
            "a [World] case reaches no lane and no GPU batch",
        )
        declarations, _ = GUARD._load_unlaned_declarations()
        self.assertFalse(
            [e["test_case"] for e in declarations if "][World]" in str(e["test_case"])],
            "a [World] declaration would be stale: every [World] case has a lane",
        )


class StrictCoverageContracts(unittest.TestCase):
    """A promoted corpus must not be able to drift back into an advisory lane.

    Every case here drives `evaluate_strict_coverage_contract()` with the REAL
    corpus and the REAL lane table, mutating one of them in memory. Mutating the
    inputs rather than the tree is what makes these mutations reproducible in CI
    instead of a transcript nobody can re-run.
    """

    def setUp(self):
        self.runner = GUARD._load_module("_rmt_strict", GUARD.CI_DIR / "run_module_tests.py")
        linkage = GUARD._load_module("_ctl_strict", GUARD.CI_DIR / "check_test_linkage.py")
        self.cases, _ = GUARD._collect_corpus(linkage._strip_comments)
        self.lanes = list(self.runner.MODULE_TEST_FILTERS)
        self.assertTrue(GUARD.STRICT_COVERAGE_CONTRACTS, "no contracts to exercise")
        self.contract = next(
            c for c in GUARD.STRICT_COVERAGE_CONTRACTS if c.name == "[DataAuthority]"
        )

    # -- helpers ---------------------------------------------------------

    def _evaluate(self, cases=None, lanes=None, contract=None):
        return GUARD.evaluate_strict_coverage_contract(
            contract or self.contract,
            self.cases if cases is None else cases,
            self.lanes if lanes is None else lanes,
        )

    def _lanes_without_the_promotion(self):
        """Route (a): delete the strict lane AND the HEADLESS_GAUSSIAN_SCOPED_TAGS entry.

        Deleting the tag entry is what removes `*][DataAuthority]*` from the
        `[untagged]` safety net's exclude list, so the cases land back in an
        advisory lane instead of being stranded. Both halves are modelled here
        because it is the combination that is invisible to every other check.
        """
        mutated = []
        for name, includes, excludes, strict in self.lanes:
            if name == "GaussianSplatting [DataAuthority]":
                continue
            if name == "GaussianSplatting [untagged]":
                excludes = tuple(e for e in excludes if "][DataAuthority]" not in e)
            mutated.append((name, includes, excludes, strict))
        return mutated

    def _lanes_with_the_lane_demoted(self):
        """The third shape: keep everything, flip `strict` to False."""
        return [
            (name, includes, excludes, False if name == "GaussianSplatting [DataAuthority]" else strict)
            for name, includes, excludes, strict in self.lanes
        ]

    def _corpus_with_a_retagged_subset(self, count=4, replacement="[GaussianSplatting]"):
        """Route (b): retag `count` of the cases out of the promoted tag."""
        mutated = []
        retagged = 0
        for name, file_name in self.cases:
            if "][DataAuthority]" in name and retagged < count:
                retagged += 1
                name = name.replace("[GaussianSplatting][DataAuthority]", replacement)
            mutated.append((name, file_name))
        self.assertEqual(retagged, count, "the corpus no longer has enough cases to retag")
        return mutated

    # -- control: the mechanism is live and non-empty ---------------------

    def test_the_committed_tree_satisfies_every_contract(self):
        for contract in GUARD.STRICT_COVERAGE_CONTRACTS:
            with self.subTest(contract=contract.name):
                result = self._evaluate(contract=contract)
                self.assertEqual(result.failures, [], "\n".join(result.failures))
                self.assertEqual(result.uncovered, [])
                self.assertTrue(result.lanes, "no strict lane is credited with the coverage")

    def test_the_contract_actually_enumerates_the_promoted_corpus(self):
        """Non-vacuity control: a guard over an empty set proves nothing.

        Asserted as a floor, not an equality - pinning 11 would turn writing a
        twelfth [DataAuthority] test into a CI failure, which is the drift this
        file's sibling cases already had to unlearn twice.
        """
        result = self._evaluate()
        self.assertGreaterEqual(len(result.protected), 11)
        self.assertTrue(
            all("][DataAuthority]" in name for name, _ in result.protected),
            "the protected set drifted away from the promoted corpus",
        )

    def test_every_shipped_contract_is_completely_declared(self):
        for contract in GUARD.STRICT_COVERAGE_CONTRACTS:
            with self.subTest(contract=contract.name):
                self.assertTrue(contract.name.strip())
                self.assertTrue(contract.sources)
                self.assertTrue(contract.test_case.strip())
                self.assertIn("github.com", contract.issue_url)
                self.assertTrue(contract.rationale.strip())

    # -- the two escape routes Codex named --------------------------------

    def test_deleting_both_halves_of_the_promotion_is_red(self):
        """Route (a). The cases are NOT stranded here - that is the whole point."""
        lanes = self._lanes_without_the_promotion()
        promoted = [name for name, _ in self.cases if "][DataAuthority]" in name]
        self.assertTrue(promoted)
        for name in promoted:
            self.assertTrue(
                any(GUARD._lane_matches(name, inc, exc) for _, inc, exc, _ in lanes),
                "this mutation must leave the cases running in an advisory lane; if they "
                "were stranded, the stranded check would catch it and this test would be "
                "proving the wrong thing",
            )
        result = self._evaluate(lanes=lanes)
        self.assertEqual(len(result.uncovered), len(promoted))
        self.assertTrue(result.failures)

    def test_retagging_a_subset_is_red(self):
        """Route (b). The strict lane survives, non-empty, and still passes."""
        cases = self._corpus_with_a_retagged_subset(count=4)
        still_tagged = [name for name, _ in cases if "][DataAuthority]" in name]
        self.assertTrue(
            still_tagged,
            "the strict lane must remain non-empty, or the runner's own zero-coverage "
            "check would already fail and this test would prove the wrong thing",
        )
        retagged = [
            (name, file_name)
            for name, file_name in cases
            if "][DataAuthority]" not in name and file_name in self.contract.sources
        ]
        self.assertEqual(len(retagged), 4)
        for name, _ in retagged:
            self.assertTrue(
                any(GUARD._lane_matches(name, inc, exc) for _, inc, exc, _ in self.lanes),
                "a retagged case must still reach the advisory [untagged] net - otherwise "
                "it is stranded and a different check catches it",
            )
        result = self._evaluate(cases=cases)
        self.assertEqual(len(result.uncovered), 4)
        self.assertTrue(result.failures)

    def test_retagging_to_another_new_tag_is_red_too(self):
        """Same route, different shape: a new tag rather than a dropped one."""
        cases = self._corpus_with_a_retagged_subset(
            count=4, replacement="[GaussianSplatting][DataAuthorityLegacy]"
        )
        result = self._evaluate(cases=cases)
        self.assertEqual(len(result.uncovered), 4)
        self.assertTrue(result.failures)

    def test_demoting_the_lane_to_advisory_is_red(self):
        """The shape neither Codex round named: leave the tuple, flip `strict`."""
        result = self._evaluate(lanes=self._lanes_with_the_lane_demoted())
        self.assertEqual(len(result.uncovered), len(result.protected))
        self.assertTrue(result.failures)

    # -- why both keys exist ---------------------------------------------

    def test_a_case_moved_to_another_file_is_still_protected_by_the_tag_key(self):
        moved = [
            (name, "test_somewhere_else.h" if "][DataAuthority]" in name else file_name)
            for name, file_name in self.cases
        ]
        result = self._evaluate(cases=moved)
        self.assertTrue(result.protected)
        self.assertTrue(
            all(file_name == "test_somewhere_else.h" for _, file_name in result.protected),
            "the file key contributes nothing here; the tag key must carry it",
        )

    def test_a_case_retagged_in_place_is_still_protected_by_the_file_key(self):
        cases = self._corpus_with_a_retagged_subset(count=4)
        result = self._evaluate(cases=cases)
        protected_names = {name for name, _ in result.protected}
        untagged_but_protected = [n for n in protected_names if "][DataAuthority]" not in n]
        self.assertEqual(
            len(untagged_but_protected),
            4,
            "the tag key cannot see a retagged case; the file key must carry it",
        )

    # -- vacuity: the contract must not pass by enumerating nothing -------

    def test_a_misspelled_tag_fails_even_when_the_file_key_still_matches(self):
        """The half-vacuous case, which is the dangerous one.

        With only a union check, a typo'd pattern would contribute nothing, the
        file key would still find 11 covered cases, and the contract would report
        a clean pass while half of it silently checked nothing.
        """
        broken = GUARD.StrictCoverageContract(
            name="[DataAuthority] (typo)",
            sources=self.contract.sources,
            test_case="*][DataAuthorityy]*",
            issue_url=self.contract.issue_url,
            rationale="typo control",
        )
        result = self._evaluate(contract=broken)
        self.assertEqual(result.uncovered, [], "the file key still covers everything")
        self.assertTrue(result.problems, "a pattern matching nothing must fail, not pass")
        self.assertTrue(result.failures)

    def test_a_renamed_source_file_fails(self):
        broken = GUARD.StrictCoverageContract(
            name="[DataAuthority] (renamed file)",
            sources=("test_data_authority_hardening_OLD.h",),
            test_case=self.contract.test_case,
            issue_url=self.contract.issue_url,
            rationale="rename control",
        )
        result = self._evaluate(contract=broken)
        self.assertTrue(result.problems)
        self.assertTrue(result.failures)

    def test_a_contract_matching_nothing_at_all_fails(self):
        broken = GUARD.StrictCoverageContract(
            name="(empty)",
            sources=("no_such_file.h",),
            test_case="*][NoSuchTag]*",
            issue_url=self.contract.issue_url,
            rationale="empty control",
        )
        result = self._evaluate(contract=broken)
        self.assertEqual(result.protected, [])
        self.assertEqual(result.uncovered, [])
        self.assertGreaterEqual(len(result.problems), 3)
        self.assertTrue(result.failures)

    # -- wiring: a red contract must actually fail the guard process ------

    def test_main_exits_nonzero_when_a_contract_fails(self):
        """A pure function returning failures nobody reads would be no guard at all.

        The green half of this pair is `GuardPasses.test_guard_passes_on_the_current_tree`
        (`main() == 0` on the committed tree), so it is not repeated here.
        """
        real_analyze = GUARD.analyze
        analysis = real_analyze()
        broken = GUARD.evaluate_strict_coverage_contract(
            self.contract, self.cases, self._lanes_without_the_promotion()
        )
        self.assertTrue(broken.failures)
        analysis.strict_contracts = [broken]
        try:
            GUARD.analyze = lambda: analysis
            self.assertEqual(GUARD.main(), 1)
        finally:
            GUARD.analyze = real_analyze

    def test_removing_every_contract_is_itself_a_failure(self):
        real_analyze = GUARD.analyze
        analysis = real_analyze()
        analysis.strict_contracts = []
        try:
            GUARD.analyze = lambda: analysis
            self.assertEqual(GUARD.main(), 1)
        finally:
            GUARD.analyze = real_analyze


class CorpusScope(unittest.TestCase):
    def test_engine_tree_is_scanned_recursively(self):
        linkage = GUARD._load_module("_ctl_for_scope", GUARD.CI_DIR / "check_test_linkage.py")
        cases, _ = GUARD._collect_corpus(linkage._strip_comments)
        names = [name for name, _ in cases]
        self.assertIn(
            "[RendererSceneCull] Hidden indexing policy gates Gaussian exemption",
            names,
            "a nested engine-tree case that mentions Gaussian must be in the corpus",
        )

    def test_untagged_gaussian_cases_are_included(self):
        # The RendererSceneCull case carries no [GaussianSplatting] tag; a
        # tag-filtered scan would drop it.
        self.assertNotIn(
            "[gaussiansplatting]",
            "[RendererSceneCull] Hidden indexing policy gates Gaussian exemption".lower(),
        )


class GuardPasses(unittest.TestCase):
    def test_guard_passes_on_the_current_tree(self):
        self.assertEqual(GUARD.main(), 0)


class StreamingPipelineStrictPromotionTests(unittest.TestCase):
    """#1166/#1195: every case reaches strict CPU OR REQUIRED GPU coverage.

    The lane holds every #1087/#1088 host test. It cannot be expressed as a
    STRICT_COVERAGE_CONTRACTS entry: a contract protects the UNION of its source
    files and its tag, both keys must be non-empty, and a source file carries
    a case that legitimately lives elsewhere (1 [GaussianSplatting][Streaming] in
    test_gaussian_streaming_lifecycle.cpp; the [GPU Memory Stream] cases that
    test_gpu_streaming.cpp also carried were deleted with GaussianMemoryStream,
    #1763). So the tag half of the property is
    asserted here directly, with derived inputs and doctest's actual include /
    exclude semantics. Advisory GPU batches cannot replace either promise.
    """

    TAG = "*[Streaming Pipeline]*"
    LANE = "Streaming Pipeline"
    GPU_BATCH = "StreamingPipeline"

    def setUp(self):
        self.runner = GUARD._load_module("_rmt_sp", GUARD.CI_DIR / "run_module_tests.py")
        self.harness = GUARD._load_module("_gpu_sp", GUARD.CI_DIR / "run_gpu_harness.py")
        linkage = GUARD._load_module("_ctl_sp", GUARD.CI_DIR / "check_test_linkage.py")
        self.cases, _ = GUARD._collect_corpus(linkage._strip_comments)
        self.lanes = list(self.runner.MODULE_TEST_FILTERS)
        self.batches = list(self.harness.BATCHES)
        self.required = self.harness.REQUIRED_BATCHES
        self.promoted = sorted(
            {name for name, _ in self.cases if GUARD._doctest_wildcmp(name, self.TAG)}
        )
        self.device_cases = [name for name in self.promoted if GUARD._doctest_wildcmp(name, "*][RequiresGPU]*")]
        self.host_cases = [name for name in self.promoted if name not in self.device_cases]

    def _uncovered(self, lanes, batches=None, required=None):
        batches = self.batches if batches is None else batches
        required = self.required if required is None else required
        strict = [(inc, exc) for _, inc, exc, is_strict in lanes if is_strict]
        required_gpu = [batch for batch in batches if batch.name in required]
        return [
            name
            for name in self.promoted
            if not any(GUARD._lane_matches(name, inc, exc) for inc, exc in strict)
            and not any(GUARD._lane_matches(name, batch.filters, batch.excludes) for batch in required_gpu)
        ]

    def test_the_corpus_is_not_empty(self):
        """Non-vacuity. A floor, not an equality: adding a #1088 test must not red this."""
        self.assertGreaterEqual(len(self.promoted), 50, len(self.promoted))
        files = {file_name for name, file_name in self.cases if name in set(self.promoted)}
        self.assertIn("test_gpu_streaming.cpp", files)
        self.assertIn("test_gaussian_streaming_lifecycle.cpp", files)
        self.assertTrue(self.host_cases, "strict CPU corpus is empty")
        self.assertTrue(self.device_cases, "required GPU corpus is empty")

    def test_every_streaming_pipeline_case_reaches_strict_cpu_or_required_gpu(self):
        self.assertEqual([], self._uncovered(self.lanes))

    def test_device_cases_are_excluded_from_the_strict_cpu_lane(self):
        lanes = [lane for lane in self.lanes if lane[0] == self.LANE]
        self.assertEqual(len(lanes), 1)
        _, inc, exc, strict = lanes[0]
        self.assertTrue(strict)
        self.assertTrue(all(GUARD._lane_matches(name, inc, exc) for name in self.host_cases))
        self.assertFalse(any(GUARD._lane_matches(name, inc, exc) for name in self.device_cases))

    def test_demoting_the_lane_is_red(self):
        demoted = [
            (name, inc, exc, False if name == self.LANE else strict)
            for name, inc, exc, strict in self.lanes
        ]
        self.assertTrue(any(name == self.LANE for name, *_ in self.lanes), "lane is gone")
        self.assertEqual(self._uncovered(demoted), self.host_cases)

    def test_deleting_the_lane_is_red(self):
        deleted = [lane for lane in self.lanes if lane[0] != self.LANE]
        self.assertEqual(self._uncovered(deleted), self.host_cases)

    def test_deleting_the_gpu_batch_is_red(self):
        deleted = [batch for batch in self.batches if batch.name != self.GPU_BATCH]
        self.assertTrue(any(batch.name == self.GPU_BATCH for batch in self.batches), "GPU batch is gone")
        self.assertEqual(self._uncovered(self.lanes, deleted), self.device_cases)

    def test_demoting_the_gpu_batch_to_advisory_is_red(self):
        self.assertIn(self.GPU_BATCH, self.required)
        self.assertEqual(self._uncovered(self.lanes, required=self.required - {self.GPU_BATCH}), self.device_cases)

    def test_retagging_the_gpu_selector_is_red(self):
        retagged = [
            replace(batch, filters=("*[Streaming Pipeline Wrong]*[RequiresGPU]*",))
            if batch.name == self.GPU_BATCH else batch
            for batch in self.batches
        ]
        self.assertEqual(self._uncovered(self.lanes, retagged), self.device_cases)

    def test_excluding_the_gpu_corpus_is_red(self):
        excluded = [
            replace(batch, excludes=("*",)) if batch.name == self.GPU_BATCH else batch
            for batch in self.batches
        ]
        self.assertEqual(self._uncovered(self.lanes, excluded), self.device_cases)


class HlodStrictPromotionTests(unittest.TestCase):
    """#1439: every [HLOD] / [D3Telemetry] case reaches strict CPU OR REQUIRED GPU coverage.

    159 host cases ran only in the advisory `[untagged]` lane, and twice a real
    regression in them sat under a required-green head (#1438, #1440). They now
    run in the strict `GaussianSplatting [HLOD]` and `GaussianSplatting
    [D3Telemetry]` lanes.

    Like `Streaming Pipeline`, this cannot be a STRICT_COVERAGE_CONTRACTS entry: a
    contract demands a strict MODULE lane for every case its tag matches, and the
    `[HLOD]` tag also covers `[RequiresGPU]` cases that legitimately live in
    required GPU batches. So the property is asserted here, from derived inputs
    and doctest's own include / exclude semantics.

    The second property is the other half of the promotion: a case the new lanes
    run must not be run again by another module lane (the excludes on the lane
    are de-duplication against [WorldIO], [Config], [SceneTree] and
    [VRAMBudgetRegulator]). A new tag combination that breaks it needs a decision
    about which lane owns the case, not a silent double run.
    """

    TAGS = ("*GaussianSplatting*][HLOD]*", "*GaussianSplatting*][D3Telemetry]*")
    LANES = ("GaussianSplatting [HLOD]", "GaussianSplatting [D3Telemetry]")
    # The files #1439 names. A floor on where the corpus lives, not a case list.
    NAMED_SOURCES = (
        "test_hlod_editable_regions.cpp",
        "test_hlod_node_residency.cpp",
        "test_hlod_paged_package.cpp",
        "test_d3_5_telemetry.cpp",
    )

    def setUp(self):
        self.runner = GUARD._load_module("_rmt_hlod", GUARD.CI_DIR / "run_module_tests.py")
        self.harness = GUARD._load_module("_gpu_hlod", GUARD.CI_DIR / "run_gpu_harness.py")
        linkage = GUARD._load_module("_ctl_hlod", GUARD.CI_DIR / "check_test_linkage.py")
        self.cases, _ = GUARD._collect_corpus(linkage._strip_comments)
        self.lanes = list(self.runner.MODULE_TEST_FILTERS)
        self.batches = list(self.harness.BATCHES)
        self.required = self.harness.REQUIRED_BATCHES
        self.promoted = sorted(
            {
                name
                for name, _ in self.cases
                if any(GUARD._doctest_wildcmp(name, tag) for tag in self.TAGS)
            }
        )
        self.device_cases = [
            name for name in self.promoted if GUARD._doctest_wildcmp(name, "*][RequiresGPU]*")
        ]
        self.host_cases = [name for name in self.promoted if name not in self.device_cases]

    def _strict_or_required(self, name, lanes, batches=None, required=None):
        batches = self.batches if batches is None else batches
        required = self.required if required is None else required
        return any(
            GUARD._lane_matches(name, inc, exc) for _, inc, exc, is_strict in lanes if is_strict
        ) or any(
            GUARD._lane_matches(name, batch.filters, batch.excludes)
            for batch in batches
            if batch.name in required
        )

    def _uncovered(self, lanes, batches=None, required=None):
        return [
            name
            for name in self.promoted
            if not self._strict_or_required(name, lanes, batches, required)
        ]

    def _run_by_the_new_lanes(self):
        return [
            name
            for name in self.promoted
            if any(
                GUARD._lane_matches(name, inc, exc)
                for lane, inc, exc, _ in self.lanes
                if lane in self.LANES
            )
        ]

    def test_the_corpus_is_not_empty(self):
        """Non-vacuity. Floors, not equalities: writing another [HLOD] test must not red this."""
        ran = self._run_by_the_new_lanes()
        self.assertGreaterEqual(len(self.host_cases), 300, len(self.host_cases))
        self.assertTrue(self.device_cases, "required GPU corpus is empty")
        self.assertGreaterEqual(len(ran), 159, len(ran))
        files = {file_name for name, file_name in self.cases if name in set(ran)}
        for source in self.NAMED_SOURCES:
            self.assertIn(source, files)

    def test_both_lanes_exist_and_are_strict(self):
        for lane in self.LANES:
            with self.subTest(lane=lane):
                found = [entry for entry in self.lanes if entry[0] == lane]
                self.assertEqual(len(found), 1)
                self.assertTrue(found[0][3], "lane is advisory")

    def test_every_case_reaches_strict_cpu_or_required_gpu(self):
        self.assertEqual([], self._uncovered(self.lanes))

    def test_every_host_case_reaches_a_strict_cpu_lane(self):
        """A GPU batch cannot stand in for a host case: only the module lanes count here."""
        self.assertEqual(
            [],
            [
                name
                for name in self.host_cases
                if not self._strict_or_required(name, self.lanes, batches=[])
            ],
        )

    def test_no_case_the_new_lanes_run_is_run_by_another_module_lane(self):
        twice = {}
        for name in self._run_by_the_new_lanes():
            lanes = [
                lane for lane, inc, exc, _ in self.lanes if GUARD._lane_matches(name, inc, exc)
            ]
            if len(lanes) != 1:
                twice[name] = lanes
        self.assertEqual({}, twice)

    def test_device_cases_are_excluded_from_the_new_lanes(self):
        ran = set(self._run_by_the_new_lanes())
        self.assertEqual([], [name for name in self.device_cases if name in ran])

    def test_demoting_the_lanes_is_red(self):
        expected = self._run_by_the_new_lanes()
        demoted = [
            (name, inc, exc, False if name in self.LANES else strict)
            for name, inc, exc, strict in self.lanes
        ]
        self.assertTrue(expected)
        self.assertEqual(self._uncovered(demoted), expected)

    def test_deleting_the_lanes_is_red(self):
        deleted = [lane for lane in self.lanes if lane[0] not in self.LANES]
        self.assertEqual(self._uncovered(deleted), self._run_by_the_new_lanes())

    def test_undoing_both_halves_of_the_promotion_is_red(self):
        """Delete the lanes AND the scoped-tag entries: the cases fall back to [untagged]."""
        expected = self._run_by_the_new_lanes()
        mutated = []
        for name, inc, exc, strict in self.lanes:
            if name in self.LANES:
                continue
            if name == "GaussianSplatting [untagged]":
                exc = tuple(e for e in exc if "][HLOD]" not in e and "][D3Telemetry]" not in e)
            mutated.append((name, inc, exc, strict))
        untagged = next(lane for lane in mutated if lane[0] == "GaussianSplatting [untagged]")
        self.assertTrue(
            all(GUARD._lane_matches(name, untagged[1], untagged[2]) for name in expected),
            "the mutation did not return the cases to the advisory net",
        )
        self.assertEqual(self._uncovered(mutated), expected)

    def test_the_named_files_hold_no_case_outside_strict_or_required_coverage(self):
        """Retagging a case out of [HLOD] in the files #1439 names must not hide it."""
        self.assertEqual(
            [],
            [
                name
                for name, file_name in self.cases
                if file_name in self.NAMED_SOURCES
                and not self._strict_or_required(name, self.lanes)
            ],
        )


class WorldIoSplitLaneTests(unittest.TestCase):
    """The [OrderPass] and [PlanReads] lanes split out of [WorldIO] lose and repeat no case.

    The split exists for run time only: together the cases outlast the lane timeout on
    the GPU runner. The [WorldIO] lane excludes both tags, so a deleted or advisory lane,
    or a retagged case, would otherwise drop a proof without a red run.
    """

    SPLIT = {
        "GaussianSplatting [OrderPass]": ("*][OrderPass]*", "test_hlod_order_pass.h"),
        "GaussianSplatting [PlanReads]": ("*][PlanReads]*", "test_hlod_plan_reads.h"),
    }

    def setUp(self):
        self.runner = GUARD._load_module("_rmt_worldio", GUARD.CI_DIR / "run_module_tests.py")
        linkage = GUARD._load_module("_ctl_worldio", GUARD.CI_DIR / "check_test_linkage.py")
        self.cases, _ = GUARD._collect_corpus(linkage._strip_comments)
        self.lanes = list(self.runner.MODULE_TEST_FILTERS)
        self.host_cases = sorted(
            {
                name
                for name, _ in self.cases
                if GUARD._doctest_wildcmp(name, "*GaussianSplatting*][WorldIO]*")
                and not GUARD._doctest_wildcmp(name, "*][RequiresGPU]*")
            }
        )

    @staticmethod
    def _without_strict_lane(names, lanes):
        return [
            name
            for name in names
            if not any(
                GUARD._lane_matches(name, inc, exc) for _, inc, exc, strict in lanes if strict
            )
        ]

    def _split_cases(self):
        return [
            name
            for name in self.host_cases
            if any(GUARD._doctest_wildcmp(name, tag) for tag, _ in self.SPLIT.values())
        ]

    def test_every_worldio_host_case_reaches_a_strict_lane(self):
        self.assertGreaterEqual(len(self.host_cases), 400, len(self.host_cases))
        self.assertEqual([], self._without_strict_lane(self.host_cases, self.lanes))

    def test_each_split_lane_runs_exactly_the_cases_of_its_file_once(self):
        for lane, (tag, source) in self.SPLIT.items():
            with self.subTest(lane=lane):
                in_file = sorted(name for name, file_name in self.cases if file_name == source)
                tagged = sorted(
                    name for name, _ in self.cases if GUARD._doctest_wildcmp(name, tag)
                )
                self.assertTrue(in_file)
                self.assertEqual(in_file, tagged)
                for name in in_file:
                    self.assertEqual(
                        [lane],
                        [
                            other
                            for other, inc, exc, _ in self.lanes
                            if GUARD._lane_matches(name, inc, exc)
                        ],
                    )

    def test_deleting_or_demoting_a_split_lane_is_red(self):
        expected = self._split_cases()
        self.assertTrue(expected)
        deleted = [lane for lane in self.lanes if lane[0] not in self.SPLIT]
        demoted = [
            (name, inc, exc, strict and name not in self.SPLIT)
            for name, inc, exc, strict in self.lanes
        ]
        self.assertEqual(expected, self._without_strict_lane(self.host_cases, deleted))
        self.assertEqual(expected, self._without_strict_lane(self.host_cases, demoted))


if __name__ == "__main__":
    unittest.main()
