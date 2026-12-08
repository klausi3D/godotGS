#!/usr/bin/env python3
"""Unit tests for the test-quarantine mechanism in run_module_tests.py.

Production-readiness C3 / exit criterion G5 (ledger #458). These tests exercise
the schema guard, the loader, and the doctest-lane wiring against temporary
manifest fixtures. They never write a non-empty manifest into the repo: every
fixture lives in a TemporaryDirectory and the module's QUARANTINE_MANIFEST_PATH
global is patched to point at it.

What the pins in this file can and cannot do (#1119, declined by merit):
every pin, seal and fingerprint here catches a SINGLE-constant edit, such as a
raised ceiling, a moved deadline, a deleted pin or a rewritten approval row.
None of them can stop a PR that edits the guard together with its own
constants (a new seal, a new rule, or a deleted check). That class is
declined deliberately. Any in-repo guard can be edited by the same PR it
judges. An external reference, such as the merge-base copy of this file, would
need git history on every runner, would fail closed on shallow clones and
local runs, and could still be removed by that same PR. Authorship cannot be
checked mechanically either: every agent posts as the repo owner's account, so
a "maintainer comment" link proves that a link exists, not who wrote it. The
defence for that class is human review of the diff. A change to any seal,
floor, pin set or approval row is a change to recorded maintainer decisions.
"""

from __future__ import annotations

import argparse
import contextlib
import copy
import hashlib
import importlib.util
import io
import json
import os
import re
import sys
import tempfile
import unittest
from datetime import datetime, timedelta, timezone
from pathlib import Path
from unittest import mock


ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "tests" / "ci" / "run_module_tests.py"
spec = importlib.util.spec_from_file_location("run_module_tests", SCRIPT)
assert spec and spec.loader
harness = importlib.util.module_from_spec(spec)
# Register in sys.modules before exec: run_module_tests uses
# `from __future__ import annotations` + @dataclass, and dataclasses resolves the
# stringized annotations via sys.modules[cls.__module__] at class-creation time.
sys.modules[spec.name] = harness
spec.loader.exec_module(harness)


# A real lane name from MODULE_TEST_FILTERS so entries pass the unknown-lane check.
VALID_LANE = harness.MODULE_TEST_FILTERS[0][0]


COMMITTED_MANIFEST_PATH = ROOT / "tests" / "ci" / "quarantine_manifest.json"

# ---------------------------------------------------------------------------
# PINNED BASELINE / SHRINK-ONLY RATCHET (#650). Do not "update to make CI pass".
#
# Before this block the manifest had no size or content ratchet at all. A PR
# could append a quarantine entry, or an 11th `unlaned_tests` declaration, in a
# single hunk and go green -- the guard read the manifest and compared it
# against itself, which is not a ratchet. That is the same hole
# tests/ci/test_gpu_harness_deferred_contract.py:55-89 closed for
# unbatched_requires_gpu_backlog, and its comment records why the first version
# there did not work either.
#
# The baseline therefore lives HERE, in the guard, not in the data the guard
# checks. Both arrays are pinned three ways, because each catches something the
# others do not:
#   * a MAX      -- growth in size fails,
#   * a BASELINE -- the actual pinned set, so an addition is rejected by set
#                   INCLUSION (a fix-one/add-one swap nets zero and would pass a
#                   count-only check),
#   * a FINGERPRINT -- one hash over the COMPLETE declaration objects, in order,
#                   so any edit at all is a deliberate, review-visible re-pin
#                   rather than a one-liner. Both arrays get identical treatment
#                   (array_fingerprint): every field, including fields invented
#                   after this guard was written, and including the ORDER, which
#                   is semantic because lane-coverage attribution is
#                   first-match-wins (#664). Round 2 (Codex on #821) found the
#                   unlaned hash covering only (test_case, count), which left a
#                   rewritten owner/reason/risk/expiry - and an issue_url swapped
#                   between two allowlisted issues - completely invisible. That
#                   is the orphaning failure this branch exists to close, running
#                   in reverse.
#
# The ratchet turns ONE WAY: counts may go DOWN, never UP; entries may leave the
# manifest, never join it without a matching guard edit in the same PR.
# RAISING any constant below is a review RED FLAG. It means a test was newly
# stranded, or a new failure was quarantined, instead of being given a lane.
#
# Legitimate SHRINK (the only allowed direction):
#   1. give the case a lane in tests/ci/run_module_tests.py (or a batch in
#      run_gpu_harness.py) so it actually runs,
#   2. delete or lower its declaration in tests/ci/quarantine_manifest.json,
#   3. re-pin the constants below with
#        python tests/ci/test_quarantine_manifest.py --print-fingerprint
#      which REFUSES to print anything for a growth or an addition. There is no
#      writer: the constants are pasted by a human, and nothing in this repo can
#      regenerate this block from the current tree.
# ---------------------------------------------------------------------------

# The manifest's only legitimate homes. Pinned so a third array cannot be added
# as a fresh, unratcheted place to park declarations.
MANIFEST_TOP_LEVEL_KEYS = frozenset({"schema_version", "entries", "unlaned_tests"})

# 'entries' ships EMPTY and the measured headless baseline at the base SHA is
# zero laned failures, so the pinned maximum is 0. (The [Thumbnail] cache failure,
# #814, that this comment used to name was fixed by the 2026-12-30 expiry PR-Q1 and
# now runs in the strict Thumbnail [generator] lane.)
QUARANTINE_ENTRIES_MAX = 0
QUARANTINE_ENTRIES_BASELINE: tuple[tuple[str, str], ...] = ()
QUARANTINE_ENTRIES_FINGERPRINT = (
    "4f53cda18c2baa0c0354bb5f9a3ecbe5ed12ab4d8e11ba873c2f11161202b945"
)

# 'unlaned_tests': 0 declarations covering 0 stranded cases since one-route
# PR-11a-3a (10 -> 0 on the tree merged with origin/master 5dd86d348ec), matching
# check_test_lane_coverage.py. Measured, not transcribed -- see
# --print-fingerprint. (The history below starts from 19 declarations / 83 cases.)
#
# Re-pinned by T4 (#906/#907/#908/#910, ADR
# docs/architecture/adr-phase1-guard-hardening.md section 5.4). The TOTAL -- the
# amnesty this ratchet actually caps -- SHRANK 86 -> 83: the three
# test_gpu_streaming.h cases were retagged [Streaming][RequiresGPU] and now
# execute in the harness's Streaming batch (#908), leaving the stranded set by
# RUNNING, not by being excused. The DECLARATION count rose 10 -> 19 because the
# single untraceable 59-case "*][RequiresGPU]*" catch-all (issue #820, now
# superseded) was split into issue-keyed declarations: 4 for #907 (7+2+2+1 = 12
# device-ownership / buffer-lifetime / memory-leak cases), 5 for #910 (2+1+1+1+1
# = 6 singletons), and 1 anchored family declaration for #906 (the 38 bare-tagged
# test_renderer_pipeline.h cases, enumerated one by one in that issue). Every
# replacement pattern is strictly narrower than the wildcard it replaces, and
# NOTHING was newly stranded or newly quarantined -- this is the growth-by-split
# the SAME-PR re-pin exception in the block comment above exists for, not the
# path-of-least-resistance growth the max refuses.
# 2026-11-30 expiry triage (#1123), a SHRINK: 19 -> 12 declarations, 82 -> 63
# cases. LOST 7 declarations and 19 cases, GAINED 0, every one by RUNNING in a
# strict lane or a required GPU batch, none by deletion: [GeneratePLY] (1, its own
# lane with output redirected out of the tree), [World] (2) and [NodeSurface][World]
# (1) in the new [World] lane, [VisualCompare] (3), [RendererSceneCull] (1),
# Memory validator reset (1, Lifetime batch), the [Importer] legacy-thumbnail
# case (1, retagged [Importer][SceneTree]: it needs a RenderingServer, and without
# one it crashed with SIGSEGV under --gs-gpu-test; now the strict [Importer] and
# [SceneTree] lanes), and per-case from still-declared
# families: [Thumbnail] 2 -> 1, [GPU Memory Stream] 6 -> 5, [Integration] 9 -> 4,
# the test_renderer_pipeline.h family 38 -> 36 (RendererPipeline batch).
# Previous values, for audit: UNLANED_MAX_DECLARATIONS 19, UNLANED_MAX_TOTAL_COUNT 82.
# One-route PR-11a-2, a SHRINK by deletion: 63 -> 62 cases, 12 declarations. The
# test_renderer_pipeline.h family 36 -> 35: its path (b)-only case "Direct gaussian
# data publishes a resident atlas-shaped instance contract without a streaming
# system" is deleted with path (b)'s tests. Previous value, for audit:
# UNLANED_MAX_TOTAL_COUNT 63.
# 2026-12-30 expiry, PR-Q1, a SHRINK with no renewal: 12 -> 6 declarations, 62 -> 41 cases. LOST 6
# declarations and 21 cases, GAINED 0, every one by RUNNING with a non-zero assertion count, none by
# deletion: [Thumbnail] cache (1, strict Thumbnail lane; its disk cache moved out of the tree),
# [Integration] 4 -> 2: route labels (strict Integration [host] lane; the test now checks the summary
# against the stats it is built from) and buffer cycling (GPU Integration batch), Phase 1 (1, GPU
# Integration batch), [Streaming VRAM] (1, required StreamingPipeline batch), [GPU Memory Stream] 5 -> 1
# (MemoryStream batch), RenderDeviceManager (7), GPUBufferManager 2 -> 1 and GPU memory leak detection
# (2) in the required Lifetime batch, OutputCompositor (2) in the required OutputCompositor batch.
# Previous values, for audit: UNLANED_MAX_DECLARATIONS 12, UNLANED_MAX_TOTAL_COUNT 62.
# 2026-12-30 expiry, PR-Q2, a SHRINK with no renewal: 6 -> 5 declarations, 41 -> 27 cases. LOST 14 cases, GAINED 0,
# every one by RUNNING with a non-zero assertion count: twelve test_renderer_pipeline.h cases ([GaussianSplatting]
# [RequiresGPU] * 35 -> 23) in the required RendererPipeline batch, and [Integration]* 2 -> removed: "Full pipeline
# execution with 100K splats" and "Shared submission device prevents main queue submission errors" draw through the
# one route on the present target (GPU Integration batch). Previous values, for audit: UNLANED_MAX_DECLARATIONS 6,
# UNLANED_MAX_TOTAL_COUNT 41.
# 2026-12-30 expiry, PR-Q3, a SHRINK with no renewal: 27 -> 22 cases, 5 declarations. LOST 5 cases, GAINED 0: the
# five render-thread dispatch cases ([GaussianSplatting][RequiresGPU] * 23 -> 18) run with assertions in the strict
# headless GaussianSplatting [RenderThread] lane on a RenderingServer with its own render thread. Previous value, for
# audit: UNLANED_MAX_TOTAL_COUNT 27.
# 2026-12-30 expiry, PR-Q4: 22 -> 21 cases by DELETION of one path (b)-only case ("Resident-selected failure does not
# pivot into streaming": its only assertion was the resident quantized publication of the direct publisher, which
# PR-11a-3 deletes), and 5 -> 14 declarations by SPLIT, not by stranding anything new: nine path (b) cases leave the
# [GaussianSplatting][RequiresGPU] * catch-all (18 -> 8) for one-by-one declarations that carry the ONE-TIME extension
# to the merge of PR-11a-3, at most 2027-01-13 (owner rules of 2026-12-06). This is the growth-by-split the block
# comment above allows in the same PR (precedent: T4); --print-fingerprint refuses a split, so these values were
# derived with unlaned_fingerprint() on the committed manifest. Previous values, for audit:
# UNLANED_MAX_DECLARATIONS 5, UNLANED_MAX_TOTAL_COUNT 22.
# 2026-12-30 expiry, PR-Q5, a SHRINK with no renewal: 21 -> 11 cases, 14 -> 11 declarations
# on the tree merged with origin/master 8cad2f75210. LOST 10 cases, GAINED 0 (owner decisions of 2026-12-06).
# Seven RUN with a non-zero, constant assertion count (10/10 under --gs-gpu-test): six
# [GaussianSplatting][RequiresGPU] * cases in the required RendererPipeline batch and "GPUBufferManager
# allocate_gaussian_buffer allocates the gaussian buffers only when true and keeps the sort buffers" (renamed) in the
# required Lifetime batch. Three are DELETED: "Memory Defragmentation" (defragment() deliberately moves nothing, #73),
# "GPU Sorting Performance" (a CPU clock does not time GPU passes) and "Streaming indices validate against buffer
# capacity" (its counter is never incremented, #1646). [GPU Memory Stream]*, GPUBufferManager* and GPU Sorting
# Performance leave the manifest; the catch-all keeps one case (static layout fallback) for PR-Q6. Previous values, for
# audit: UNLANED_MAX_DECLARATIONS 14, UNLANED_MAX_TOTAL_COUNT 21.
# 2026-12-30 expiry, PR-Q6, a SHRINK with no renewal: 11 -> 10 cases, 11 -> 10 declarations on the tree merged with
# origin/master 33258a58cc8. LOST 1 case, GAINED 0:
# "Static layout fallback publishes typed validator-aligned diagnostics" RUNS in the required RendererPipeline batch
# once the orchestrator's PRIMARY layout validation rejects duplicate source indices as the streaming system does. The
# [GaussianSplatting][RequiresGPU] * catch-all is empty and removed; what remains are the ten one-time extensions to
# 2027-01-13. Previous values, for audit: UNLANED_MAX_DECLARATIONS 11, UNLANED_MAX_TOTAL_COUNT 11.
# One-route PR-11a-3a, a SHRINK with no renewal: 10 -> 0 cases, 10 -> 0 declarations (10 -> 0 on the tree merged
# with origin/master 5dd86d348ec). LOST 10 cases, GAINED 0, every one by RUNNING with a non-zero assertion count, none
# by deletion: the ten path (b) cases of the one-time extension (PATH_B_EXTENSION) draw through the one route on a real
# present target (gs_test_route_render.h), carry [RoutePipeline][SceneTree] and run in the required
# RoutePipelineSceneTree GPU batch. "Raster path eligibility follows viewport output format" is replaced by "Raster
# output is the storage RGBA8 for LDR and HDR views and both present" (docs/reference/test-quarantine.md says why).
# PATH_B_EXTENSION, its seal and its approval row stay untouched: pins are permanent and now inert. Previous values,
# for audit: UNLANED_MAX_DECLARATIONS 10, UNLANED_MAX_TOTAL_COUNT 10.
UNLANED_MAX_DECLARATIONS = 0
UNLANED_MAX_TOTAL_COUNT = 0
UNLANED_BASELINE: tuple[tuple[str, int], ...] = ()
# Re-pinned in round 2 (Codex on #821) because the HASH INPUT widened, not
# because the data moved: the fingerprint now covers every field of every
# declaration, in order, exactly like QUARANTINE_ENTRIES_FINGERPRINT, instead of
# only the (test_case, count) projection. The declaration set is byte-identical
# either side of the re-pin -- 10 declarations, 86 total, LOST 0 / GAINED 0 --
# and UNLANED_MAX_DECLARATIONS / UNLANED_MAX_TOTAL_COUNT / UNLANED_BASELINE are
# untouched above. Previous value, for audit: 599451ce55bba30f68959d61a61526989
# fe2046ed0e7ac31cedfa77c9f525b9e.
# Re-pinned by T4 alongside the split above; the fingerprint moves because the
# declaration OBJECTS moved (one entry replaced by ten). Previous value, for
# audit: 16d05a33e1ffa19ceca12e86896f77f66d02e07f24a90358dcce810fa87300f7.
# Re-pinned by the 2026-10-01 renewal triage: every declaration's reason was
# rewritten with that day's run evidence, every expires_utc moved to
# 2026-11-30, and [Integration]* re-pointed from CLOSED #641 to OPEN #876. The
# declaration SET is unchanged -- 19 declarations, 83 cases, LOST 0 / GAINED 0
# -- so UNLANED_MAX_* and UNLANED_BASELINE are untouched above. Previous value,
# for audit: ceaa42bff6d619aa0ac0e83314fa3990a8824b90ad2ba85fc6164a7a8ac44d02.
# Re-pinned again in the same PR after the maintainer disposition: [Integration]*
# re-pointed #876 -> #1122 (owns all nine cases), and the six proven-green
# declarations' reasons cite #1123 (lane due 2026-11-30, no second renewal).
# Same set, LOST 0 / GAINED 0. Previous value, for audit:
# b68577c99a956162266ca5838dbdbf92735c9de14daeaa214a533b821feb103c.
# Re-pinned by #1115, a SHRINK: [GaussianSplatting][World]* 3 -> 2 (total 83 ->
# 82) because its tier-streaming-budget case now carries [RequiresGPU] and runs
# in the WorldSceneTree GPU batch; its reason drops the #1115 failure text.
# Previous value, for audit:
# 3717f28440def21872d290e6d8b189b07fade1cbe9cd184d255fb5e960e0f944.
# Re-pinned by the 2026-11-30 expiry triage (#1123): the 18-case SHRINK above,
# plus every remaining reason rewritten with that day's run evidence at
# 02bbfef3f62 and all twelve remaining expiries moved to 2026-12-30. Previous value,
# for audit: fa8a2fea2d94582a60d4e596332c2fff52f04c11903f9de5efe0822a089b1e75.
# Re-pinned by one-route PR-11a-2: the [GaussianSplatting][RequiresGPU] * family
# 36 -> 35 (a path (b)-only case deleted) and its reason records why. Previous
# value, for audit: 5e457bde3bebe27fa52ae025e7928cfd5413bbf1dff30e3a2a8eae7895f0953c.
# Re-pinned by the 2026-12-30 expiry PR-Q1: the 12 -> 6 / 62 -> 41 SHRINK above; the three shrinking
# declarations ([GPU Memory Stream]* 5 -> 1, [Integration]* 4 -> 2, GPUBufferManager* 2 -> 1) have their reasons rewritten
# with the 8a2080f7971 evidence; no expires_utc moved. Previous value, for audit:
# 94d240e631f434caede2a004a2bc6e8ff2b289c9a7e0e9eea7f5ffd9ff3c6579.
# Re-pinned by the 2026-12-30 expiry PR-Q2: the 6 -> 5 / 41 -> 27 SHRINK above; the [GaussianSplatting][RequiresGPU] *
# reason is rewritten with the evidence; no expires_utc moved. Previous value, for audit:
# a6cb1249646d036fc7bf4c79089aa3eee642a1807576e7b7b4d63ac0b1984a5f.
# Re-pinned by PR-Q3: [GaussianSplatting][RequiresGPU] * 23 -> 18 and its reason. Previous value, for audit:
# abeee5cd88bc2cf8e501bd092e6385395dec6aaa2db62afec13b8da789dec300.
# Re-pinned by PR-Q4: the deletion and the split above, the nine new declarations and the Debug projection declaration
# with expires_utc 2027-01-13, the catch-all reason. Previous value, for audit:
# 7c1cc9e465a4bbd2e9fb79bedefa40077f1bbde86a261f3646ff656ee0f913fe.
# Re-pinned in PR-Q4 once the maintainer approval was posted: the ten extended declarations' reasons cite the approval
# link and its accountability condition; set and expiries unchanged. Previous value, for audit:
# 6ea361a44e7693cd5823136fa8fe5dbf5039038da824ab4a28c1170c71bc4527.
# Re-pinned by the PR-Q4 review: the catch-all's reason states correctly what the deleted case checked; set, counts and
# expiries unchanged. Previous value, for audit:
# a96cfdb11d9377174fcd1c4bef699c800b1efb471950a3d0f02dae29ac9c2ef3.
# Re-pinned by PR-Q5 on the tree merged with origin/master 8cad2f75210: [GaussianSplatting][RequiresGPU] * 8 -> 1
# and its reason, three declarations removed; no expires_utc moved. Previous value, for audit:
# bdd99c4f8dc2f06360ffdd17084191fa3e406210cfc2176d1e7cb4200840b1d5.
# Re-pinned by PR-Q6 on the tree merged with origin/master 33258a58cc8: the empty [GaussianSplatting][RequiresGPU] *
# catch-all removed; no expires_utc moved. Previous value, for audit:
# 6eb1ba7f24954ddce04bafe3b4272b072d499fbe7209d417971d426192f69f07.
# Re-pinned by one-route PR-11a-3a on the tree merged with origin/master 5dd86d348ec: the ten PATH_B_EXTENSION
# declarations removed because the cases run; the manifest's unlaned_tests is empty (the hash of an empty list, equal to
# QUARANTINE_ENTRIES_FINGERPRINT). Previous value, for audit:
# ee3470dbafbe0ba9fa186321f51a27a08aeb1830b4162e26a110f2525c8bc67a.
UNLANED_FINGERPRINT = (
    "4f53cda18c2baa0c0354bb5f9a3ecbe5ed12ab4d8e11ba873c2f11161202b945"
)

# ---------------------------------------------------------------------------
# Per-declaration content rules (both arrays).
#
# Field PRESENCE was already checked by run_module_tests.py's schema guard, but
# presence is not hygiene: 'reason' could be "TODO", 'issue_url' could be any
# string, and 'expires_utc' could be a decade out -- a permanent silencer
# wearing a manifest entry's clothes.
# ---------------------------------------------------------------------------
MIN_REASON_CHARS = 40
PLACEHOLDER_REASON_TOKENS = frozenset(
    {"todo", "tbd", "fixme", "n/a", "na", "none", "unknown", "wip", "xxx", "?", "-"}
)
ISSUE_URL_RE = re.compile(r"^https://github\.com/klausi3D/godotGS/issues/([0-9]+)$")
VALID_RISK_CLASSES = frozenset({"R0", "R1", "R2", "R3"})
BASE_SHA_RE = re.compile(r"^[0-9a-f]{40}$")

# A quarantine is bounded by definition. An expiry a decade out is not a
# quarantine, it is a deletion with extra steps.
EXPIRY_HORIZON_DAYS = 180
# Absolute ceiling, pinned like the counts. The relative horizon alone does not
# stop SERIAL renewal: a PR could push every expiry out by 179 days, forever,
# and never trip it. Moving the ceiling is a guard edit, so a renewal is
# review-visible. Lowering it is always fine; raising it is the red flag.
#
# Raised 2026-10-15 -> 2026-11-30 by the 2026-10-01 renewal triage. This is
# that red flag, raised deliberately and evidenced: every one of the 83 stranded
# cases was run at origin/master eff00db450c (10x per mode under --headless
# --test and --gs-gpu-test); per-case verdicts are in the PR body. No
# declaration's cause had been fixed (no lane was added for any family since it
# was declared), so all 19 are renewals. The window is 60 days, the SHORTEST
# window any declaration was originally granted (T4 set 2026-08-16 ->
# 2026-10-15; #658 granted 88 days), so no declaration gets longer than it had.
# Previous value, for audit: 2026-10-15T00:00:00Z.
#
# Raised 2026-11-30 -> 2026-12-30 by the 2026-11-30 expiry triage (#1123). The
# owner allowed a 30-day renewal on 2026-11-30 for declarations that are not green
# or cannot be laned cleanly; the written approval is the LAST row of
# MAX_EXPIRY_APPROVALS below. Every stranded case was re-run at origin/master
# 02bbfef3f62 (10x per mode under --headless --test and --gs-gpu-test); per-case
# verdicts are in each declaration's reason and in the PR body. Seven
# declarations and 19 cases left the manifest by getting a lane instead. 30 days is
# shorter than any window granted before. Previous value, for audit:
# 2026-11-30T00:00:00Z.
#
# Raised 2026-12-30 -> 2027-01-13 by the 2026-12 expiry PR-Q4, for exactly TEN named declarations: the ten path (b)
# cases whose fix is to move onto the one route as part of PR-11a-3, which deletes path (b). Owner rules of
# 2026-12-06: one-time, only for cases whose completion hangs on PR-11a-3, until its merge and at most 2027-01-13;
# every other declaration keeps 2026-12-30. The maintainer's written approval is the LAST row of MAX_EXPIRY_APPROVALS.
# Previous value, for audit: 2026-12-30T00:00:00Z.
MAX_EXPIRY_UTC = "2027-01-13T00:00:00Z"

# Every raise of MAX_EXPIRY_UTC needs the MAINTAINER'S WRITTEN APPROVAL, recorded
# as a link to a maintainer comment (maintainer disposition on #1119,
# 2026-10-01). Before this, raising the ceiling was review-visible but nothing
# made it require anything: the #1119 renewal procedure even listed "raise
# MAX_EXPIRY_UTC" as a routine checklist step, which is the serial renewal the
# ceiling was pinned to stop.
#
# Rule (ceiling_approval_problems): MAX_EXPIRY_UTC may not exceed
# MAX_EXPIRY_UNAPPROVED_CEILING_UTC (the last ceiling set before this rule
# existed) unless the LAST row below approves a ceiling at least that high. Rows
# are append-only history: ceilings strictly increase, every link is a
# comment/review anchor in this repo, and no link is reused, so one approval
# cannot be stretched over a second raise. Lowering the ceiling never needs a
# row.
#
# What this cannot check offline: that the linked comment really is the
# maintainer's. A reviewer must open the link. The guard guarantees the link
# exists, is a comment anchor, and is new. (See the module docstring for the
# limit of any in-file pin.)
#
# APPEND-ONLY, SEALED (round 2, #1119 re-review): the floor and the first
# MAX_EXPIRY_APPROVALS_SEALED rows are hashed into MAX_EXPIRY_APPROVALS_SEAL
# (approval_seal()). APPENDING a new approval row needs no seal edit. Raising
# the floor, deleting a sealed row, or replacing one (e.g. re-dating it while
# reusing its link) breaks the seal. So does changing the sealed count alone.
# A renewal has no reason to touch the seal, so a seal edit in a diff is an
# edit to approval history, and reviewers should read it as one. When the
# maintainer later wants a new row sealed, advance MAX_EXPIRY_APPROVALS_SEALED
# and recompute the seal with approval_seal() (there is deliberately no writer).
#
# Not done, by merit: requiring MAX_EXPIRY_UTC to EQUAL the last approved
# ceiling. The rule above already fails any ceiling ABOVE it. Equality would
# also forbid LOWERING the ceiling, which is always safe, and since rows must
# strictly increase, a lowering could then never be recorded at all.
MAX_EXPIRY_UNAPPROVED_CEILING_UTC = "2026-10-15T00:00:00Z"
MAX_EXPIRY_APPROVALS: tuple[tuple[str, str], ...] = (
    (
        "2026-11-30T00:00:00Z",
        "https://github.com/klausi3D/godotGS/pull/1119#issuecomment-5935556044",
    ),
    # 2026-11-30 expiry triage (#1123): the maintainer's written approval of the
    # one-time 30-day renewal, posted on #1589.
    (
        "2026-12-30T00:00:00Z",
        "https://github.com/klausi3D/godotGS/pull/1589#issuecomment-7284911337",
    ),
    # 2026-12 expiry PR-Q4: the maintainer's written approval (klausi3D, 2026-12-06T09:17:58Z) of the one-time
    # extension of the ten path (b) cases, named one by one, to the merge of PR-11a-3, at most 2027-01-13, with no
    # second renewal. Its accountability condition: PR-11a-3 must name, for each of the ten cases, the test on the one
    # route that now covers the surviving behaviour, or document why that behaviour was retired.
    (
        "2027-01-13T00:00:00Z",
        "https://github.com/klausi3D/godotGS/pull/1640#issuecomment-7455010267",
    ),
)
# Advanced 1 -> 3 by the PR-Q4 review: the 2026-12-30 row and the 2027-01-13 row are sealed, so re-dating the
# one-time extension, or reusing its link for a second one, breaks the seal. Previous seal (1 row), for audit:
# f4eac8d95d6dd4ea1e7b931cb8a7964b0f43e93b01d765d7dfec4c2027950671.
MAX_EXPIRY_APPROVALS_SEALED = 3
MAX_EXPIRY_APPROVALS_SEAL = (
    "11f560a0d4feb38b289e0848f824787ce213eb4e86de3c3f19c4792560720376"
)
MAINTAINER_APPROVAL_URL_RE = re.compile(
    r"^https://github\.com/klausi3D/godotGS/(?:pull|issues)/[0-9]+"
    r"#(?:issuecomment-[0-9]+|pullrequestreview-[0-9]+|discussion_r[0-9]+)$"
)

# Declarations the maintainer accepted for ONE renewal only (#1119, 2026-10-01):
# every case in them already passes, so they must get a lane by the date below,
# not a second renewal. Tracked in #1123. The pin caps each such declaration's
# expires_utc at LANE_DUE_DEADLINE_UTC INDEPENDENTLY of MAX_EXPIRY_UTC, so a
# later ceiling raise does not quietly renew them too.
#
# Round 2 (#1119 re-review), three single-constant bypasses closed:
#   * the deadline may not be later than the ceiling of the SEALED approval row
#     that granted this one renewal (MAX_EXPIRY_APPROVALS[0], 2026-11-30), so
#     moving it to 2027 fails;
#   * the pattern set and the deadline are hashed into LANE_DUE_SEAL, so
#     deleting a pin (while the declaration stays and is renewed) fails;
#   * pins are PERMANENT: a pin whose declaration was laned and deleted is
#     simply inert, so laning never requires removing a pin, and no legitimate
#     change ever touches the seal. (A pattern string with a typo would also
#     break the seal; at sealing on 2026-10-01 all six matched a declaration.)
LANE_DUE_DEADLINE_UTC = "2026-11-30T00:00:00Z"
LANE_DUE_NO_RENEWAL: frozenset[str] = frozenset({
    "[GaussianSplatting][GeneratePLY]*",
    "[GaussianSplatting][NodeSurface][World]*",
    "[VisualCompare]*",
    "[RendererSceneCull] Hidden indexing policy gates Gaussian exemption",
    "[GaussianSplatting][RequiresGPU] Memory validator reset clears all tracked state",
    "[GaussianSplatting][Importer][RequiresGPU] GaussianSplatAsset loads legacy ImageTexture thumbnails",
})
LANE_DUE_SEAL = (
    "1512a0303529734d027aae181e866335b970d2f5d89c0d1e23bfa5a3ff918dd9"
)

# Per-declaration ceilings (PR-Q4 review). MAX_EXPIRY_UTC is GLOBAL, but the raise to 2027-01-13 was granted for
# exactly TEN named path (b) declarations (owner rules of 2026-12-06, approval row
# MAX_EXPIRY_APPROVALS[PATH_B_EXTENSION_APPROVAL_INDEX]); every other declaration keeps 2026-12-30. Without this, an
# eleventh declaration could take 2027-01-13 and only a routinely re-pinned fingerprint would notice.
#   * each pattern in PATH_B_EXTENSION is capped at PATH_B_EXTENSION_CEILING_UTC, INDEPENDENTLY of MAX_EXPIRY_UTC, so
#     a later ceiling raise does not give the ten a second renewal; every other declaration is capped at
#     OTHER_DECLARATIONS_CEILING_UTC (declaration_problems);
#   * the extension ceiling may not be later than the approval row that granted it;
#   * the pattern set and both ceilings are hashed into PATH_B_EXTENSION_SEAL, so adding an eleventh pattern, or
#     moving either ceiling, fails. Pins are PERMANENT, as with LANE_DUE_NO_RENEWAL: a pattern whose declaration
#     PR-11a-3 deletes is simply inert. At sealing on 2026-12-07 all ten matched a committed declaration exactly.
#     A later general raise that the maintainer approves for every declaration moves OTHER_DECLARATIONS_CEILING_UTC
#     and re-seals; that seal edit is review-visible and needs its own approval row.
PATH_B_EXTENSION_APPROVAL_INDEX = 2
PATH_B_EXTENSION_CEILING_UTC = "2027-01-13T00:00:00Z"
OTHER_DECLARATIONS_CEILING_UTC = "2026-12-30T00:00:00Z"
PATH_B_EXTENSION: frozenset[str] = frozenset({
    "[GaussianSplatting][RequiresGPU] Debug projection output matches golden gradient",
    "[GaussianSplatting][RequiresGPU] RenderSceneInstance supports forced CPU sorting",
    "[GaussianSplatting][RequiresGPU] Production metrics contract and perf gate reporting",
    "[GaussianSplatting][RequiresGPU] Production metrics validation marks diagnostics-disabled mode",
    "[GaussianSplatting][RequiresGPU] Raster path eligibility follows viewport output format",
    "[GaussianSplatting][RequiresGPU] Final output copies between targets",
    "[GaussianSplatting][RequiresGPU] Tile renderer composites into viewport render buffers",
    "[GaussianSplatting][RequiresGPU] Scene composite keeps strict depth policy when cached depth is missing",
    "[GaussianSplatting][RequiresGPU] Scene composite depth-test targets the presented viewport texture when scaling is disabled",
    "[GaussianSplatting][RequiresGPU] Scene composite depth-test preserves the pipeline target when viewport scaling is active",
})
PATH_B_EXTENSION_SEAL = (
    "0415dbc1c4e49464eae88d53f08ddb98b9d94bee293bd60b14e8e0d35954ccf1"
)

# ---------------------------------------------------------------------------
# Tracking-issue liveness, checked OFFLINE.
#
# #520 was CLOSED while 8 declarations still pointed at it, and #329 was CLOSED
# while the 59-case [RequiresGPU] catch-all still pointed at it. Nothing noticed,
# because "the issue that owns this declaration is still open" was never
# checked. That is a silent expiry: the declaration outlives its tracking issue
# and the work becomes untracked while still looking blessed.
#
# This is enforced against a pinned ALLOWLIST rather than the GitHub API on
# purpose. A guard that needs the network is a guard that fails when the network
# does, and CI would then either block on rate limits or fail open. An allowlist
# is fail-closed in the useful direction: an issue nobody has verified as OPEN is
# rejected, so referencing a new tracking issue is a deliberate two-file diff.
#
# Verified OPEN on the date below with:
#   gh issue view <n> --repo klausi3D/godotGS --json number,state
# Verified CLOSED at the same time, and therefore deliberately NOT listed:
#   #329, #520.
# T4: #906/#907/#910 added (the named declarations that replaced the
# "*][RequiresGPU]*" catch-all cite them); #820 removed -- no declaration cites
# it any more, and the T4 PR closes it as superseded by that split. #641, #814
# and #819 re-verified OPEN on the same date.
# 2026-10-01 renewal: #641 REMOVED -- it was CLOSED 2026-08-27 (fixed by #646 for
# the [RequiresGPU] subset only), the silent-expiry shape this allowlist exists
# to catch. The [Integration]* declaration now cites #876, verified OPEN, which
# tracks that declaration's failing case. #814, #819, #906, #907 and #910
# re-verified OPEN the same day; #641 verified CLOSED and deliberately not listed.
# Same day, after the maintainer disposition on #1119: [Integration]* moved from
# #876 (which owns only 1 of its 9 cases) to #1122, filed to own all nine; #876
# stays cited in the reason as the failing-case reference. #1122 verified OPEN.
# 2026-11-30 expiry triage: #814, #819, #906, #907, #910 and #1122 re-verified OPEN
# with gh issue view on 2026-11-30. Previous verification date, for audit:
# 2026-10-01T00:00:00Z.
ISSUES_VERIFIED_OPEN = frozenset({814, 819, 906, 907, 910, 1122})
ISSUES_VERIFIED_OPEN_UTC = "2026-11-30T00:00:00Z"
# An allowlist can only answer "was this open when a human last looked". Bound
# how stale that answer may get, so the verification cannot silently become
# folklore. This horizon is deliberately LATER than MAX_EXPIRY_UTC: every
# declaration must already be renewed by then, and re-checking the issue state
# is part of that renewal.
ISSUE_VERIFICATION_MAX_AGE_DAYS = 180


def _future_iso(days: int = 365) -> str:
    return (datetime.now(timezone.utc) + timedelta(days=days)).isoformat()


def _past_iso(days: int = 1) -> str:
    return (datetime.now(timezone.utc) - timedelta(days=days)).isoformat()


# The doctest case that _fail_output() reports as failing, and a test_case glob
# that matches it (and not other cases in the lane).
FAILING_CASE = "[GaussianSplatting][Animation] plays a clip"
MATCHING_TEST_CASE = "*plays a clip*"
# A second, distinct approved failing case in the SAME lane (multiple entries).
SECOND_FAILING_CASE = "[GaussianSplatting][Animation] loops the clip"
SECOND_TEST_CASE = "*loops the clip*"


def _valid_entry(**overrides) -> dict:
    entry = {
        "lane": VALID_LANE,
        "test_case": MATCHING_TEST_CASE,
        "reason": "known failure reproduced on base SHA",
        "issue_url": "https://github.com/example/repo/issues/999",
        "base_sha_proven_failing": "7c5b79aacbe2188da22f837cb37824a829d8e074",
        "owner": "alexander-klaus",
        "risk": "R3",
        "expires_utc": _future_iso(),
        "mitigation": "optional mitigation note",
    }
    entry.update(overrides)
    return entry


def _pass_output(tests: int = 3, asserts: int = 10) -> str:
    return (
        f"[doctest] test cases: {tests} | {tests} passed | 0 failed\n"
        f"[doctest] assertions: {asserts} | {asserts} passed | 0 failed\n"
    )


def _case_failure_block(case: str) -> str:
    # Mirrors doctest's ConsoleReporter failure block: a lazily-printed
    # "TEST CASE:  <name>" header followed by a "<file>(<line>): ERROR: ..." line.
    return (
        "===============================================================================\n"
        "modules/gaussian_splatting/tests/test_animation.h(42):\n"
        f"TEST CASE:  {case}\n"
        "\n"
        "modules/gaussian_splatting/tests/test_animation.h(50): ERROR: CHECK( a == b ) is NOT correct!\n"
        "  values: CHECK( 1 == 2 )\n"
        "\n"
    )


def _scenario_failure_block(scenario_name: str) -> str:
    # doctest prints a BDD SCENARIO's name WITHOUT the "TEST CASE:  " prefix
    # (thirdparty/doctest/doctest.h:6069-6071), because SCENARIO(x) expands to
    # TEST_CASE("  Scenario: " x) and logTestStart() suppresses the prefix for
    # names starting with "  Scenario:". Everything else in the block is
    # identical to a normal test case.
    return (
        "===============================================================================\n"
        "modules/gaussian_splatting/tests/test_animation.h(80):\n"
        f"  Scenario: {scenario_name}\n"
        "\n"
        "modules/gaussian_splatting/tests/test_animation.h(88): ERROR: CHECK( c == d ) is NOT correct!\n"
        "  values: CHECK( 3 == 4 )\n"
        "\n"
    )


def _fail_output(case: str = FAILING_CASE, total_cases: int = 3) -> str:
    # A realistic doctest failing run: one failing case block + the summary.
    return (
        _case_failure_block(case)
        + f"[doctest] test cases: {total_cases} | {total_cases - 1} passed | 1 failed\n"
        + "[doctest] assertions: 10 | 9 passed | 1 failed\n"
        + "[doctest] Status: FAILURE!\n"
    )


def _multi_fail_output(case_names: list[str]) -> str:
    blocks = "".join(_case_failure_block(case) for case in case_names)
    n = len(case_names)
    return (
        blocks
        + f"[doctest] test cases: {n + 1} | 1 passed | {n} failed\n"
        + f"[doctest] assertions: 10 | {10 - n} passed | {n} failed\n"
        + "[doctest] Status: FAILURE!\n"
    )


def _failing_summary_no_case_output() -> str:
    # Summary reports failures but no TEST CASE header -> case name unparseable.
    return (
        "[doctest] test cases: 3 | 2 passed | 1 failed\n"
        "[doctest] assertions: 10 | 9 passed | 1 failed\n"
        "[doctest] Status: FAILURE!\n"
    )


def _fail_output_with_skip(case: str = FAILING_CASE) -> str:
    # The matching failing case PLUS one environment-skip marker.
    #
    # This fixture used to be the skip prose alone, starting at column 0, under a
    # comment asserting that doctest emits it that way. doctest does not, and
    # never has. ConsoleReporter::log_message (thirdparty/doctest/doctest.h:6423)
    # calls file_line_to_stream() (:6051) FIRST, so every MESSAGE is printed as
    #     <file>(<line>): MESSAGE: <text>
    # A column-0 marker is unreachable, and the line-anchored
    # DOCTEST_SKIP_MARKER_RE that matched this fixture therefore matched nothing
    # a real run has ever produced. The fixture certified a fiction, and the
    # policy it "covered" had never fired once (#595).
    #
    # Both real shapes are exercised: the canonical `GS_ENV_SKIP:` token emitted
    # by modules/gaussian_splatting/tests/test_macros.h, and one of the ~354
    # not-yet-converted legacy prose sites, which must keep being counted until
    # slice GS-595-B converts them.
    return (
        _case_failure_block(case)
        + "modules/gaussian_splatting/tests/test_animation.h(61): MESSAGE: "
        "GS_ENV_SKIP: RenderingDevice unavailable\n"
        + "[doctest] test cases: 3 | 1 passed | 1 failed | 1 skipped\n"
        + "[doctest] assertions: 10 | 9 passed | 1 failed\n"
        + "[doctest] Status: FAILURE!\n"
    )


def _fail_output_with_legacy_skip(case: str = FAILING_CASE) -> str:
    # The legacy, unconverted prose shape in its REAL console framing. Counted
    # exactly like the canonical token, so the ~354 sites #595 deliberately does
    # not rewrite stay visible instead of dropping out of the number.
    return (
        _case_failure_block(case)
        + "modules/gaussian_splatting/tests/test_animation.h(61): MESSAGE: "
        "Skipping test - GPU device unavailable\n"
        + "[doctest] test cases: 3 | 1 passed | 1 failed | 1 skipped\n"
        + "[doctest] assertions: 10 | 9 passed | 1 failed\n"
        + "[doctest] Status: FAILURE!\n"
    )


def _no_coverage_output() -> str:
    return (
        "[doctest] test cases: 0 | 0 passed | 0 failed\n"
        "[doctest] assertions: 0 | 0 passed | 0 failed\n"
    )


def _no_summary_output() -> str:
    return "engine started\nfilter matched nothing meaningful\nengine exited\n"


@contextlib.contextmanager
def _manifest(entries, schema_version=1):
    """Write a temporary manifest and patch the module global to point at it."""
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "quarantine_manifest.json"
        payload: dict = {"schema_version": schema_version, "entries": entries}
        path.write_text(json.dumps(payload), encoding="utf-8")
        with mock.patch.object(harness, "QUARANTINE_MANIFEST_PATH", path):
            yield path


@contextlib.contextmanager
def _raw_manifest(text: str):
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "quarantine_manifest.json"
        path.write_text(text, encoding="utf-8")
        with mock.patch.object(harness, "QUARANTINE_MANIFEST_PATH", path):
            yield path


def _run_lane(lane_name: str, strict: bool, godot_result):
    """Run the doctest-lane loop for a single lane with _run_godot stubbed."""
    buffer = io.StringIO()
    with mock.patch.object(harness, "_run_godot", return_value=godot_result):
        with contextlib.redirect_stdout(buffer):
            rc = harness._run_doctest_lanes(
                "godot",
                [(lane_name, ["--headless", "--test"], strict)],
                "warn-only",
                False,
            )
    return rc, buffer.getvalue()


class QuarantineGuardTests(unittest.TestCase):
    def test_empty_manifest_passes_guard_and_loads_empty(self) -> None:
        with _manifest([]):
            ok, messages = harness._validate_quarantine_manifest_schema()
            self.assertTrue(ok, messages)
            self.assertEqual(harness._load_quarantine(), {})

    def test_committed_manifest_is_schema_valid(self) -> None:
        # The guard runs this unit test in CI, so this must assert only that the
        # committed manifest is SCHEMA-VALID - never that it is specifically
        # EMPTY. Asserting empty here would block the Slice 2 population path the
        # moment a valid human-approved entry is committed. An empty manifest and
        # a valid populated manifest both satisfy this.
        committed = ROOT / "tests" / "ci" / "quarantine_manifest.json"
        self.assertTrue(committed.is_file(), "committed manifest must exist")
        data = json.loads(committed.read_text(encoding="utf-8"))
        self.assertEqual(data.get("schema_version"), 1)
        self.assertIsInstance(data.get("entries"), list)
        ok, messages = harness._validate_quarantine_manifest_schema()
        self.assertTrue(ok, messages)

    def test_missing_file_loads_empty_and_guard_passes(self) -> None:
        missing = ROOT / "tests" / "ci" / "does_not_exist_quarantine.json"
        self.assertFalse(missing.is_file())
        with mock.patch.object(harness, "QUARANTINE_MANIFEST_PATH", missing):
            self.assertEqual(harness._load_quarantine(), {})
            ok, _ = harness._validate_quarantine_manifest_schema()
            self.assertTrue(ok)

    def test_expired_entry_fails_guard(self) -> None:
        with _manifest([_valid_entry(expires_utc=_past_iso())]):
            ok, messages = harness._validate_quarantine_manifest_schema()
            self.assertFalse(ok)
            self.assertTrue(any("past its expires_utc" in m for m in messages), messages)

    def test_unknown_lane_fails_guard(self) -> None:
        with _manifest([_valid_entry(lane="No Such Lane")]):
            ok, messages = harness._validate_quarantine_manifest_schema()
            self.assertFalse(ok)
            self.assertTrue(
                any("not present in MODULE_TEST_FILTERS" in m for m in messages), messages
            )

    def test_missing_required_field_fails_guard(self) -> None:
        entry = _valid_entry()
        del entry["issue_url"]
        with _manifest([entry]):
            ok, messages = harness._validate_quarantine_manifest_schema()
            self.assertFalse(ok)
            self.assertTrue(
                any("missing required field 'issue_url'" in m for m in messages), messages
            )

    def test_missing_test_case_fails_guard(self) -> None:
        # test_case is REQUIRED (round-3): a lane-only quarantine would tolerate
        # any failure in the lane, so the schema guard rejects an entry without it.
        entry = _valid_entry()
        del entry["test_case"]
        with _manifest([entry]):
            ok, messages = harness._validate_quarantine_manifest_schema()
            self.assertFalse(ok)
            self.assertTrue(
                any("missing required field 'test_case'" in m for m in messages), messages
            )

    def test_two_entries_same_lane_different_test_case_accepted(self) -> None:
        # Round-6: multiple entries per lane are allowed, one per approved case.
        entries = [
            _valid_entry(test_case=MATCHING_TEST_CASE, issue_url="https://x/issues/1"),
            _valid_entry(test_case=SECOND_TEST_CASE, issue_url="https://x/issues/2"),
        ]
        with _manifest(entries):
            ok, messages = harness._validate_quarantine_manifest_schema()
            self.assertTrue(ok, messages)
            loaded = harness._load_quarantine()
            self.assertEqual(len(loaded[VALID_LANE]), 2)

    def test_exact_duplicate_lane_test_case_rejected(self) -> None:
        # Same (lane, test_case) twice is a real duplicate and is rejected.
        entries = [_valid_entry(), _valid_entry()]
        with _manifest(entries):
            ok, messages = harness._validate_quarantine_manifest_schema()
            self.assertFalse(ok)
            self.assertTrue(
                any("(lane, test_case)" in m for m in messages), messages
            )

    def test_malformed_json_fails_guard(self) -> None:
        with _raw_manifest("{not valid json"):
            ok, messages = harness._validate_quarantine_manifest_schema()
            self.assertFalse(ok)
            self.assertTrue(any("not valid JSON" in m for m in messages), messages)

    def test_valid_populated_manifest_is_accepted_and_honored(self) -> None:
        # Forward-compat (Slice 2): a populated manifest carrying a valid,
        # human-approved entry must be ACCEPTED by the guard and honored by the
        # loader - never blocked. Proves the documented population path works.
        entry = _valid_entry()
        with _manifest([entry]):
            # Schema validation accepts the populated manifest.
            ok, messages = harness._validate_quarantine_manifest_schema()
            self.assertTrue(ok, messages)
            # The full guard also accepts it (recursion env set so the nested
            # unit-test step short-circuits instead of re-spawning the suite).
            with mock.patch.dict(
                os.environ, {harness.QUARANTINE_UNITTEST_ACTIVE_ENV: "1"}
            ):
                guard_ok, _ = harness._run_quarantine_manifest_guard()
            self.assertTrue(guard_ok)
            # The loader returns a LIST of entries keyed by lane.
            loaded = harness._load_quarantine()
            self.assertIn(VALID_LANE, loaded)
            self.assertEqual(len(loaded[VALID_LANE]), 1)
            self.assertEqual(loaded[VALID_LANE][0]["issue_url"], entry["issue_url"])

    def test_guard_messages_are_ascii(self) -> None:
        # A non-ASCII byte has crashed CI's cp1252 stdout before; keep it clean.
        with _manifest([_valid_entry(lane="No Such Lane", expires_utc=_past_iso())]):
            _, messages = harness._validate_quarantine_manifest_schema()
            for message in messages:
                message.encode("ascii")  # raises UnicodeEncodeError on failure

    def test_full_guard_runs_unittest_and_recursion_guard_short_circuits(self) -> None:
        # The full guard runs schema validation AND the mechanism's unit test.
        # With the recursion-guard env var set (as it is in the spawned child),
        # the unit-test step short-circuits instead of re-spawning the suite, so
        # this test never forks. Schema passes on the committed manifest (empty
        # or validly populated).
        with mock.patch.dict(
            os.environ, {harness.QUARANTINE_UNITTEST_ACTIVE_ENV: "1"}
        ):
            ok, messages = harness._run_quarantine_manifest_guard()
        self.assertTrue(ok, messages)
        self.assertTrue(
            any("nested guard invocation" in m for m in messages), messages
        )


class QuarantineLaneWiringTests(unittest.TestCase):
    def test_quarantined_matching_case_failure_is_tolerated(self) -> None:
        # The only failing case matches the entry's test_case -> tolerated.
        with _manifest([_valid_entry()]):
            rc, out = _run_lane(VALID_LANE, strict=True, godot_result=(False, False, _fail_output()))
        self.assertEqual(rc, 0, out)
        self.assertIn("[module-tests][QUARANTINE]", out)
        self.assertIn("failed as expected in matched case(s)", out)
        self.assertIn("quarantined_failing=1", out)

    def test_quarantined_different_case_in_same_lane_fails_the_run(self) -> None:
        # Round-3 core: a NEW/unrelated case failing in the same quarantined lane
        # must NOT be tolerated - it is a regression and fails the run.
        other = "[GaussianSplatting][Animation] a different unrelated test"
        with _manifest([_valid_entry(test_case=MATCHING_TEST_CASE)]):
            rc, out = _run_lane(
                VALID_LANE, strict=True, godot_result=(False, False, _fail_output(case=other))
            )
        self.assertEqual(rc, 1, out)
        self.assertIn("[module-tests][QUARANTINE-UNEXPECTED]", out)
        self.assertIn(other, out)

    def test_quarantined_two_entries_same_lane_both_cases_tolerated(self) -> None:
        # Round-6: two entries for the same lane (distinct approved cases). A run
        # where BOTH approved cases fail is tolerated (union of patterns).
        entries = [
            _valid_entry(test_case=MATCHING_TEST_CASE, issue_url="https://x/issues/1"),
            _valid_entry(test_case=SECOND_TEST_CASE, issue_url="https://x/issues/2"),
        ]
        with _manifest(entries):
            rc, out = _run_lane(
                VALID_LANE,
                strict=True,
                godot_result=(False, False, _multi_fail_output([FAILING_CASE, SECOND_FAILING_CASE])),
            )
        self.assertEqual(rc, 0, out)
        self.assertIn("failed as expected in matched case(s)", out)
        self.assertIn("quarantined_failing=1", out)

    def test_quarantined_two_entries_third_unapproved_case_fails_the_run(self) -> None:
        # Round-6 core: with two approved entries, a THIRD non-approved failing
        # case in the same lane still fails the run.
        third = "[GaussianSplatting][Animation] a third unapproved test"
        entries = [
            _valid_entry(test_case=MATCHING_TEST_CASE, issue_url="https://x/issues/1"),
            _valid_entry(test_case=SECOND_TEST_CASE, issue_url="https://x/issues/2"),
        ]
        with _manifest(entries):
            rc, out = _run_lane(
                VALID_LANE,
                strict=True,
                godot_result=(
                    False,
                    False,
                    _multi_fail_output([FAILING_CASE, SECOND_FAILING_CASE, third]),
                ),
            )
        self.assertEqual(rc, 1, out)
        self.assertIn("[module-tests][QUARANTINE-UNEXPECTED]", out)
        self.assertIn(third, out)

    def test_quarantined_stale_entry_warns_but_still_tolerates(self) -> None:
        # Round-7: a 2-entry lane where only ONE approved case actually fails.
        # The lane is still tolerated (rc 0), and the entry that matched no
        # current failing case is surfaced as a QUARANTINE-STALE-ENTRY WARN (not
        # a failure - it may be fixed OR simply did not run this pass).
        entries = [
            _valid_entry(test_case=MATCHING_TEST_CASE, issue_url="https://x/issues/1"),
            _valid_entry(test_case=SECOND_TEST_CASE, issue_url="https://x/issues/2"),
        ]
        with _manifest(entries):
            rc, out = _run_lane(
                VALID_LANE,
                strict=True,
                godot_result=(False, False, _fail_output()),  # only FAILING_CASE fails
            )
        self.assertEqual(rc, 0, out)
        self.assertIn("failed as expected in matched case(s)", out)
        # Exactly one stale-entry WARN, naming the un-matched (second) entry's
        # pattern + its issue, and NOT the still-live first pattern.
        stale_lines = [ln for ln in out.splitlines() if "QUARANTINE-STALE-ENTRY" in ln]
        self.assertEqual(len(stale_lines), 1, out)
        self.assertIn(SECOND_TEST_CASE, stale_lines[0])
        self.assertIn("https://x/issues/2", stale_lines[0])
        self.assertNotIn(MATCHING_TEST_CASE, stale_lines[0])
        self.assertIn("quarantined_failing=1", out)

    def test_quarantined_mixed_matching_and_unexpected_fails_the_run(self) -> None:
        # A lane where the quarantined case AND another case both fail: the
        # unexpected one still forces the run to fail.
        other = "[GaussianSplatting][Animation] a different unrelated test"
        with _manifest([_valid_entry(test_case=MATCHING_TEST_CASE)]):
            rc, out = _run_lane(
                VALID_LANE,
                strict=True,
                godot_result=(False, False, _multi_fail_output([FAILING_CASE, other])),
            )
        self.assertEqual(rc, 1, out)
        self.assertIn("[module-tests][QUARANTINE-UNEXPECTED]", out)
        self.assertIn(other, out)

    def test_quarantined_crash_is_whole_lane_tolerated(self) -> None:
        # A crash (nonzero exit, no per-case summary) cannot be narrowed; the
        # whole lane is tolerated (documented limitation).
        with _manifest([_valid_entry()]):
            rc, out = _run_lane(VALID_LANE, strict=True, godot_result=(False, False, _no_summary_output()))
        self.assertEqual(rc, 0, out)
        self.assertIn("crashed as expected", out)
        self.assertIn("quarantined_failing=1", out)

    def test_quarantined_runnable_failure_without_case_name_fails(self) -> None:
        # A runnable failure whose failing case name cannot be parsed fails closed
        # (we cannot confirm it is the quarantined case).
        with _manifest([_valid_entry()]):
            rc, out = _run_lane(
                VALID_LANE, strict=True, godot_result=(False, False, _failing_summary_no_case_output())
            )
        self.assertEqual(rc, 1, out)
        self.assertIn("[module-tests][QUARANTINE-UNVERIFIED]", out)

    def test_quarantined_matching_case_with_new_skip_marker_fails_in_strict_ci(self) -> None:
        # Round-4: the approved failing case is present, but the lane ALSO printed
        # a new "Skipping test" marker. In strict CI a quarantine must apply the
        # same skipped-marker policy as a normal lane and FAIL - it tolerates only
        # its exact known failure, never newly skipped coverage.
        with mock.patch.dict(os.environ, {"CI": "1"}):
            with _manifest([_valid_entry()]):
                rc, out = _run_lane(
                    VALID_LANE, strict=True, godot_result=(False, False, _fail_output_with_skip())
                )
        self.assertEqual(rc, 1, out)
        self.assertIn("[module-tests][QUARANTINE-UNEXPECTED]", out)
        self.assertIn("newly skipped coverage", out)

    def test_quarantined_skip_marker_tolerated_updates_totals_when_not_ci(self) -> None:
        # Outside strict CI the skipped-marker policy does not fail the lane, but
        # the skip counts must still be folded into the totals so they are not
        # silently reported as 0 behind the quarantine.
        with mock.patch.dict(os.environ, {"CI": ""}):
            with _manifest([_valid_entry()]):
                rc, out = _run_lane(
                    VALID_LANE, strict=True, godot_result=(False, False, _fail_output_with_skip())
                )
        self.assertEqual(rc, 0, out)
        self.assertIn("failed as expected in matched case(s)", out)
        self.assertIn("quarantined_failing=1", out)
        self.assertIn("lanes_with_skips=1", out)
        self.assertIn("skipped_markers=1", out)

    def test_quarantined_legacy_prose_skip_marker_fails_in_strict_ci(self) -> None:
        # #595: the ~354 not-yet-converted `MESSAGE("Skip…")` sites must keep
        # being detected in their REAL console framing. If the detector only
        # recognised the new canonical token, repairing it would shrink the
        # reported number while the hidden surface grew.
        with mock.patch.dict(os.environ, {"CI": "1"}):
            with _manifest([_valid_entry()]):
                rc, out = _run_lane(
                    VALID_LANE,
                    strict=True,
                    godot_result=(False, False, _fail_output_with_legacy_skip()),
                )
        self.assertEqual(rc, 1, out)
        self.assertIn("[module-tests][QUARANTINE-UNEXPECTED]", out)
        self.assertIn("newly skipped coverage", out)

    def test_baseline_skip_regex_is_inert_on_real_console_output(self) -> None:
        # #595 regression pin. The pre-fix pattern was line-anchored, and doctest
        # ALWAYS prefixes a message with `<file>(<line>): MESSAGE: `
        # (thirdparty/doctest/doctest.h:6051, :6423), so it could not match any
        # real output. Both fixtures above are real-shaped; the old pattern must
        # find nothing in either, and the current detector must find exactly one
        # marker in each. Without this, re-anchoring the regex would silently
        # restore the inert gate and every fixture here would still be green.
        inert = re.compile(r"(?m)^\s*(?:Skipping(?: test)?\s*-\s+.+)$")
        for label, sample in (
            ("canonical", _fail_output_with_skip()),
            ("legacy prose", _fail_output_with_legacy_skip()),
        ):
            self.assertEqual([], inert.findall(sample), label)
            self.assertEqual(
                1, len(harness.DOCTEST_SKIP_MARKER_RE.findall(sample)), label
            )

    def test_quarantined_zero_coverage_is_coverage_lost_and_nonzero(self) -> None:
        # Codex P2 (comment 3601513465): a quarantined lane that exits 0 with a
        # summary but zero executed coverage (its filter stopped matching any
        # test) must NOT be tolerated - it means the entry is stale/misconfigured
        # and lost its coverage. It fails the run instead of being counted as an
        # expected failure.
        with _manifest([_valid_entry()]):
            rc, out = _run_lane(VALID_LANE, strict=True, godot_result=(True, False, _no_coverage_output()))
        self.assertEqual(rc, 1, out)
        self.assertIn("exercised no failing test", out)
        self.assertNotIn("failed as expected", out)

    def test_quarantined_pass_is_stale_and_nonzero(self) -> None:
        with _manifest([_valid_entry()]):
            rc, out = _run_lane(VALID_LANE, strict=True, godot_result=(True, False, _pass_output()))
        self.assertEqual(rc, 1, out)
        self.assertIn("[module-tests][QUARANTINE-STALE]", out)
        self.assertIn("PASSED", out)

    def test_quarantined_clean_summary_with_nonzero_exit_fails(self) -> None:
        # Round-5: a CLEAN all-pass summary that then exits nonzero (a teardown /
        # harness crash after all tests passed) must NOT be tolerated as a crash.
        # The summary is authoritative: the tracked failure is gone (stale) AND
        # there is a new teardown crash - both reasons to fail the run.
        with _manifest([_valid_entry()]):
            rc, out = _run_lane(VALID_LANE, strict=True, godot_result=(False, False, _pass_output()))
        self.assertEqual(rc, 1, out)
        self.assertIn("[module-tests][QUARANTINE-STALE]", out)
        self.assertIn("passed all tests", out)
        self.assertNotIn("crashed as expected", out)
        self.assertNotIn("failed as expected", out)

    def test_quarantined_harness_error_is_nonzero(self) -> None:
        # exit 0 with no doctest summary must NOT be read as an expected failure.
        with _manifest([_valid_entry()]):
            rc, out = _run_lane(VALID_LANE, strict=True, godot_result=(True, False, _no_summary_output()))
        self.assertEqual(rc, 1, out)
        self.assertIn("no doctest summary", out)

    def test_empty_manifest_is_a_noop_for_lanes(self) -> None:
        # With an empty manifest a passing lane behaves exactly as today: rc 0,
        # no quarantine output at all.
        with _manifest([]):
            rc, out = _run_lane(VALID_LANE, strict=True, godot_result=(True, False, _pass_output()))
        self.assertEqual(rc, 0, out)
        self.assertNotIn("[QUARANTINE", out)
        self.assertIn("quarantined_failing=0", out)


class QuarantineClassificationTests(unittest.TestCase):
    def test_classify_clean_pass(self) -> None:
        self.assertEqual(
            harness._classify_quarantined_lane_outcome(True, _pass_output()),
            "clean_pass",
        )

    def test_classify_clean_pass_even_with_nonzero_exit(self) -> None:
        # Summary-first: an all-pass summary is clean_pass regardless of exit code.
        self.assertEqual(
            harness._classify_quarantined_lane_outcome(False, _pass_output()),
            "clean_pass",
        )

    def test_classify_expected_fail_on_crash(self) -> None:
        # Nonzero exit with no summary is a genuine crash-failure.
        self.assertEqual(
            harness._classify_quarantined_lane_outcome(False, _no_summary_output()),
            "expected_fail",
        )

    def test_classify_expected_fail_on_failing_summary(self) -> None:
        # Nonzero exit with a failing summary is a genuine failure signal.
        self.assertEqual(
            harness._classify_quarantined_lane_outcome(False, _fail_output()),
            "expected_fail",
        )

    def test_classify_coverage_lost_on_exit0_zero_coverage(self) -> None:
        # Exit 0 with a summary but zero executed coverage -> coverage_lost.
        self.assertEqual(
            harness._classify_quarantined_lane_outcome(True, _no_coverage_output()),
            "coverage_lost",
        )

    def test_classify_harness_error_on_clean_exit_no_summary(self) -> None:
        self.assertEqual(
            harness._classify_quarantined_lane_outcome(True, _no_summary_output()),
            "harness_error",
        )


class DoctestCaseParsingTests(unittest.TestCase):
    def test_parses_single_failing_case(self) -> None:
        self.assertEqual(
            harness._parse_failing_doctest_cases(_fail_output()),
            [FAILING_CASE],
        )

    def test_parses_two_failing_cases_in_order(self) -> None:
        other = "[GaussianSplatting][Animation] second failing case"
        self.assertEqual(
            harness._parse_failing_doctest_cases(_multi_fail_output([FAILING_CASE, other])),
            [FAILING_CASE, other],
        )

    def test_ignores_warning_and_message_only_cases(self) -> None:
        # A case that only emits WARNING/MESSAGE (no ERROR) is not a failure.
        output = (
            "===============================================================================\n"
            "test.h(10):\n"
            "TEST CASE:  [GaussianSplatting][Animation] warns but passes\n"
            "\n"
            "test.h(12): WARNING: CHECK( x ) is NOT correct!\n"
            "test.h(13): MESSAGE: some note\n"
            "\n"
            "[doctest] test cases: 2 | 2 passed | 0 failed\n"
            "[doctest] assertions: 5 | 5 passed | 0 failed\n"
        )
        self.assertEqual(harness._parse_failing_doctest_cases(output), [])

    def test_no_case_header_yields_no_names(self) -> None:
        self.assertEqual(
            harness._parse_failing_doctest_cases(_failing_summary_no_case_output()), []
        )

    def test_bdd_scenario_failure_is_named_not_inherited(self) -> None:
        # REGRESSION: a BDD SCENARIO prints its name without the "TEST CASE:  "
        # prefix, so before the separator-anchored parse the scenario's ERROR
        # line inherited the PRECEDING case's name. In a quarantined lane that
        # made a brand-new scenario regression look like the approved failure.
        output = (
            _case_failure_block(FAILING_CASE)
            + _scenario_failure_block("a brand new unrelated regression")
            + "[doctest] test cases: 4 | 2 passed | 2 failed\n"
            "[doctest] assertions: 10 | 8 passed | 2 failed\n"
            "[doctest] Status: FAILURE!\n"
        )
        self.assertEqual(
            harness._parse_failing_doctest_cases(output),
            [FAILING_CASE, "  Scenario: a brand new unrelated regression"],
        )

    def test_scenario_only_failure_is_named(self) -> None:
        output = (
            _scenario_failure_block("standalone scenario")
            + "[doctest] test cases: 2 | 1 passed | 1 failed\n"
            "[doctest] Status: FAILURE!\n"
        )
        self.assertEqual(
            harness._parse_failing_doctest_cases(output),
            ["  Scenario: standalone scenario"],
        )

    def test_separator_clears_attribution_for_unnamed_failures(self) -> None:
        # A failure block whose name line never arrives must not be attributed
        # to the previous case; it stays unparseable so callers fail closed.
        output = (
            _case_failure_block(FAILING_CASE)
            + "===============================================================================\n"
            "modules/gaussian_splatting/tests/test_animation.h(99): ERROR: unnamed failure\n"
            "[doctest] Status: FAILURE!\n"
        )
        self.assertEqual(harness._parse_failing_doctest_cases(output), [FAILING_CASE])


class DoctestCaseMatchingTests(unittest.TestCase):
    def test_substring_glob_matches(self) -> None:
        self.assertTrue(harness._test_case_matches("*plays a clip*", FAILING_CASE))

    def test_tag_prefixed_glob_matches_literally(self) -> None:
        # '[' ']' are literal (not fnmatch char classes).
        self.assertTrue(
            harness._test_case_matches("[GaussianSplatting][Animation]*", FAILING_CASE)
        )

    def test_non_matching_pattern_does_not_match(self) -> None:
        self.assertFalse(harness._test_case_matches("*unrelated*", FAILING_CASE))

    def test_question_mark_wildcard(self) -> None:
        self.assertTrue(harness._test_case_matches("*play? a clip*", FAILING_CASE))


class ManifestUnreadable(RuntimeError):
    """The committed manifest is missing, unreadable, or not the expected shape."""


def load_committed_manifest() -> dict:
    """Read the COMMITTED manifest, failing closed on anything unexpected.

    A missing or unparseable manifest is NOT a clean manifest: every
    `unlaned_tests` declaration the lane-coverage guard relies on vanishes with
    it, and the ratchet below would have nothing to compare. So this raises
    instead of returning a permissive default.
    """
    if not COMMITTED_MANIFEST_PATH.is_file():
        raise ManifestUnreadable(
            f"committed quarantine manifest is missing ({COMMITTED_MANIFEST_PATH}). "
            "Deleting it does not make the manifest clean - it deletes the ratchet."
        )
    try:
        raw = COMMITTED_MANIFEST_PATH.read_text(encoding="utf-8")
    except OSError as exc:
        raise ManifestUnreadable(
            f"committed quarantine manifest is unreadable ({COMMITTED_MANIFEST_PATH}): {exc}"
        ) from exc
    try:
        data = json.loads(raw)
    except ValueError as exc:
        raise ManifestUnreadable(
            f"committed quarantine manifest is not valid JSON ({COMMITTED_MANIFEST_PATH}): {exc}"
        ) from exc
    if not isinstance(data, dict):
        raise ManifestUnreadable("committed quarantine manifest root must be a JSON object.")
    for key in ("entries", "unlaned_tests"):
        if not isinstance(data.get(key), list):
            raise ManifestUnreadable(
                f"committed quarantine manifest '{key}' must be a list "
                f"(got {type(data.get(key)).__name__})."
            )
    return data


def array_fingerprint(items: list) -> str:
    """Hash a WHOLE manifest array: every field of every element, in order.

    Both arrays get exactly this treatment. Round 2 (Codex on #821) found that
    `unlaned_tests` had been given a NARROWER rule than its sibling `entries`,
    with no stated reason: the hash covered only (test_case, count), so a
    declaration's `reason`, `owner`, `risk` and `expires_utc` - and an
    `issue_url` swapped between two already-allowlisted issues - could all be
    rewritten with the fingerprint unchanged and every test still green. That
    defeats the "any edit at all is visible" guarantee exactly where it matters,
    waiver OWNERSHIP and TRACKING, which is the failure mode this branch exists
    to close: 9 of 10 declarations had been quietly orphaned onto CLOSED issues.
    A hash over a hand-listed subset of fields is the same class of defect as an
    invariant guarded by a hand-written list.

    Two properties follow from hashing the array as committed, and both are
    deliberate:
      * TOTALITY - a field added by a future schema change is hashed the day it
        appears, because nothing here enumerates field names.
      * ORDER - check_test_lane_coverage.py attributes stranded cases
        FIRST-MATCH-WINS, so declaration order is semantic (#664): a reorder can
        silently re-attribute cases between declarations. Order is therefore part
        of the pinned content, not cosmetic.
    """
    payload = json.dumps(items, sort_keys=True, separators=(",", ":"))
    return hashlib.sha256(payload.encode("utf-8")).hexdigest()


def entries_fingerprint(entries: list) -> str:
    """Hash over the WHOLE entries array, so any field edit is visible."""
    return array_fingerprint(entries)


def entry_keys(entries: list) -> list:
    """Identity of each entry: (lane, test_case), sorted."""
    return sorted(
        (str(entry.get("lane", "")), str(entry.get("test_case", "")))
        for entry in entries
        if isinstance(entry, dict)
    )


def unlaned_pairs(declarations: list) -> list:
    """Sorted (test_case, count) pairs; a non-int count sorts as -1 and fails."""
    pairs = []
    for declaration in declarations:
        if not isinstance(declaration, dict):
            continue
        count = declaration.get("count")
        pairs.append(
            (
                str(declaration.get("test_case", "")),
                count if isinstance(count, int) and not isinstance(count, bool) else -1,
            )
        )
    return sorted(pairs)


# A FIXED synthetic corpus for the self-tests of the fingerprint and of --print-fingerprint. One-route PR-11a-3a emptied
# the committed unlaned_tests, so the committed data alone can no longer exercise totality, order or the re-pin
# refusals; these tests run over the committed declarations when there are at least two, and always over this sample.
# Constructed data, not a model of any producer's output: the hash and the refusal rules are what is under test.
SAMPLE_UNLANED_DECLARATIONS: tuple = (
    {
        "test_case": "[SampleFamilyA]*",
        "count": 3,
        "reason": "Synthetic declaration for the fingerprint self-tests; never committed to the manifest.",
        "issue_url": "https://github.com/klausi3D/godotGS/issues/906",
        "owner": "klausi3D",
        "risk": "R1",
        "expires_utc": "2026-12-30T00:00:00Z",
    },
    {
        "test_case": "[SampleFamilyB] One named case",
        "count": 1,
        "reason": "Second synthetic declaration, so that order and same-size swaps can be expressed.",
        "issue_url": "https://github.com/klausi3D/godotGS/issues/910",
        "owner": "klausi3D",
        "risk": "R2",
        "expires_utc": "2026-12-30T00:00:00Z",
    },
)
SAMPLE_UNLANED_BASELINE: tuple[tuple[str, int], ...] = tuple(
    sorted((d["test_case"], d["count"]) for d in SAMPLE_UNLANED_DECLARATIONS)
)


def _fingerprint_corpora(committed: list) -> list:
    """(name, declarations) pairs the fingerprint self-tests run over: committed (if >= 2) and the sample."""
    corpora = []
    if len(committed) >= 2:
        corpora.append(("committed manifest", committed))
    corpora.append(("SAMPLE_UNLANED_DECLARATIONS", copy.deepcopy(list(SAMPLE_UNLANED_DECLARATIONS))))
    return corpora


def unlaned_fingerprint(declarations: list) -> str:
    """Hash over the WHOLE declaration objects - see array_fingerprint.

    Takes the declarations themselves, NOT the (test_case, count) projection.
    `unlaned_pairs` still exists, but only for the SIZE and SET-INCLUSION rules,
    which answer a different question ("did the declared set grow?") than the
    fingerprint ("did anything at all change?").
    """
    return array_fingerprint(declarations)


def issue_verification_problems(verified_raw: object, now: datetime) -> list:
    """Bound the human issue-state verification in BOTH directions.

    Round 3 (Codex P2 on #821): this was an upper bound only. A
    ISSUES_VERIFIED_OPEN_UTC in the future - by accident, timezone error, or
    deliberately - makes `now - verified` NEGATIVE, so the age assertion passes
    until that future date PLUS ISSUE_VERIFICATION_MAX_AGE_DAYS. A stale
    allowlist could then sit green for years while still LOOKING bounded, which
    is worse than having no horizon at all: the guard reports a guarantee it is
    not providing.

    The general shape - a bound with one unguarded direction, or a pin whose
    unparseable value silently skips its own rule - is checked for elsewhere in
    this file too (the MAX_EXPIRY_UTC ceiling, and
    test_pinned_time_and_size_constants_are_evaluable).
    """
    verified = _parse_utc(verified_raw)
    if verified is None:
        return [
            f"ISSUES_VERIFIED_OPEN_UTC {verified_raw!r} is missing or not a parseable ISO-8601 "
            f"UTC timestamp, so the freshness of the issue allowlist cannot be established. "
            f"This fails closed: an unevaluable pin is not a satisfied pin."
        ]
    if verified > now:
        return [
            f"ISSUES_VERIFIED_OPEN_UTC {verified_raw} is IN THE FUTURE (now "
            f"{now.isoformat()}). A future timestamp does not make the allowlist fresher - it "
            f"DISABLES the bound, because the age check then passes until that date plus "
            f"ISSUE_VERIFICATION_MAX_AGE_DAYS={ISSUE_VERIFICATION_MAX_AGE_DAYS} days. Set it to "
            f"the date the issues were actually checked with "
            f"'gh issue view <n> --repo klausi3D/godotGS --json number,state'."
        ]
    age = now - verified
    if age > timedelta(days=ISSUE_VERIFICATION_MAX_AGE_DAYS):
        return [
            f"ISSUES_VERIFIED_OPEN was last checked against GitHub on {verified_raw} "
            f"({age.days} days ago), over ISSUE_VERIFICATION_MAX_AGE_DAYS="
            f"{ISSUE_VERIFICATION_MAX_AGE_DAYS}. An offline allowlist can only say 'these were "
            f"open when a human last looked'; re-check every referenced issue, drop any that "
            f"closed, and refresh the date. Every declaration's own expires_utc falls due before "
            f"this, so this is a backstop, not the primary cadence."
        ]
    return []


def ceiling_approval_problems(
    ceiling_raw: object, unapproved_raw: object, approvals: object
) -> list:
    """A MAX_EXPIRY_UTC raise must carry a recorded maintainer approval link.

    Maintainer disposition on #1119 (2026-10-01). Fails closed on any pin that
    cannot be evaluated. See MAX_EXPIRY_APPROVALS for the rule.
    """
    problems: list = []
    ceiling = _parse_utc(ceiling_raw)
    unapproved = _parse_utc(unapproved_raw)
    if ceiling is None or unapproved is None:
        return [
            f"MAX_EXPIRY_UTC={ceiling_raw!r} or MAX_EXPIRY_UNAPPROVED_CEILING_UTC="
            f"{unapproved_raw!r} is not a parseable ISO-8601 UTC timestamp, so whether the "
            f"ceiling was raised without approval cannot be established. This fails closed."
        ]
    if not isinstance(approvals, tuple):
        return [f"MAX_EXPIRY_APPROVALS must be a tuple of (ceiling, url) rows, got {approvals!r}."]

    approved_max = unapproved
    seen_urls: set = set()
    for index, row in enumerate(approvals):
        label = f"MAX_EXPIRY_APPROVALS[{index}]"
        if not (isinstance(row, tuple) and len(row) == 2):
            problems.append(f"{label} must be a (ceiling_utc, approval_url) pair, got {row!r}.")
            continue
        row_ceiling_raw, url = row
        row_ceiling = _parse_utc(row_ceiling_raw)
        if row_ceiling is None:
            problems.append(f"{label} ceiling {row_ceiling_raw!r} is not a parseable UTC timestamp.")
            continue
        if row_ceiling <= approved_max:
            problems.append(
                f"{label} approves {row_ceiling_raw}, which does not RAISE the ceiling above "
                f"{approved_max.isoformat()}. Rows are append-only history of raises; ceilings "
                f"must strictly increase."
            )
        if not isinstance(url, str) or not MAINTAINER_APPROVAL_URL_RE.match(url.strip()):
            problems.append(
                f"{label} approval {url!r} does not match MAINTAINER_APPROVAL_URL_RE. It must "
                f"link to a maintainer COMMENT in klausi3D/godotGS (#issuecomment-N, "
                f"#pullrequestreview-N or #discussion_rN), not a bare PR, issue or prose."
            )
        elif url.strip() in seen_urls:
            problems.append(
                f"{label} reuses approval {url!r}. One written approval covers one raise; a "
                f"second raise needs a second approval."
            )
        else:
            seen_urls.add(url.strip())
        approved_max = max(approved_max, row_ceiling)

    if ceiling > approved_max:
        problems.append(
            f"MAX_EXPIRY_UTC={ceiling_raw} is above the highest approved ceiling "
            f"{approved_max.isoformat()}. Raising the quarantine expiry ceiling needs the "
            f"maintainer's WRITTEN approval: append a (ceiling, comment-link) row to "
            f"MAX_EXPIRY_APPROVALS that links the maintainer's comment approving this raise "
            f"(docs/reference/test-quarantine.md, renewal procedure)."
        )
    return problems


def approval_seal(floor_raw: object, rows: object) -> str:
    """sha256 over the floor and the given approval rows, in order."""
    payload = json.dumps(
        [floor_raw, [list(row) if isinstance(row, tuple) else row for row in rows]],
        sort_keys=True,
        separators=(",", ":"),
    )
    return hashlib.sha256(payload.encode("utf-8")).hexdigest()


def approval_seal_problems(
    floor_raw: object, approvals: object, sealed_count: object, seal: object
) -> list:
    """Approval history is append-only: the floor and the sealed prefix may not move."""
    if not isinstance(approvals, tuple):
        return [f"MAX_EXPIRY_APPROVALS must be a tuple, got {approvals!r}."]
    if (
        not isinstance(sealed_count, int)
        or isinstance(sealed_count, bool)
        or sealed_count < 1
        or sealed_count > len(approvals)
    ):
        return [
            f"MAX_EXPIRY_APPROVALS_SEALED={sealed_count!r} must be an int between 1 and "
            f"len(MAX_EXPIRY_APPROVALS)={len(approvals)}. Approval rows are append-only: a sealed "
            f"row cannot be deleted. This fails closed."
        ]
    actual = approval_seal(floor_raw, approvals[:sealed_count])
    if actual != seal:
        return [
            f"MAX_EXPIRY_APPROVALS_SEAL does not match the floor and the first "
            f"{sealed_count} approval row(s) (got {actual}). Approval history is APPEND-ONLY: "
            f"raising MAX_EXPIRY_UNAPPROVED_CEILING_UTC, or deleting, re-dating or replacing a "
            f"sealed row, rewrites the record of what the maintainer approved. Append a new "
            f"row for a new raise instead."
        ]
    return []


def lane_due_seal(deadline_raw: object, patterns: object) -> str:
    """sha256 over the lane-due deadline and the sorted pinned patterns."""
    payload = json.dumps([deadline_raw, sorted(patterns)], separators=(",", ":"))
    return hashlib.sha256(payload.encode("utf-8")).hexdigest()


def lane_due_problems(
    declarations: object,
    patterns: object,
    deadline_raw: object,
    seal: object,
    approvals: object,
) -> list:
    """Declarations accepted for one renewal only may not be renewed again (#1123).

    The deadline is bounded by the sealed approval row that granted the renewal,
    the pattern set and deadline are sealed, and each pinned declaration's
    expires_utc is capped at the deadline regardless of MAX_EXPIRY_UTC.
    """
    if not isinstance(patterns, frozenset) or not all(isinstance(p, str) for p in patterns):
        return [f"LANE_DUE_NO_RENEWAL must be a frozenset of patterns, got {patterns!r}."]
    deadline = _parse_utc(deadline_raw)
    if deadline is None:
        return [
            f"LANE_DUE_DEADLINE_UTC={deadline_raw!r} is not a parseable UTC timestamp. This "
            f"fails closed."
        ]
    problems: list = []
    granted = None
    if isinstance(approvals, tuple) and approvals and isinstance(approvals[0], tuple):
        granted = _parse_utc(approvals[0][0])
    if granted is None:
        problems.append(
            "LANE_DUE_DEADLINE_UTC cannot be bounded: MAX_EXPIRY_APPROVALS[0], the approval "
            "that granted the one renewal, is missing or unparseable. This fails closed."
        )
    elif deadline > granted:
        problems.append(
            f"LANE_DUE_DEADLINE_UTC={deadline_raw} is later than {approvals[0][0]}, the ceiling "
            f"of the approval that granted these declarations their ONE renewal "
            f"(MAX_EXPIRY_APPROVALS[0]). Moving the deadline is a second renewal (#1123)."
        )
    actual = lane_due_seal(deadline_raw, patterns)
    if actual != seal:
        problems.append(
            f"LANE_DUE_SEAL does not match LANE_DUE_DEADLINE_UTC and LANE_DUE_NO_RENEWAL (got "
            f"{actual}). Pins are PERMANENT: a laned declaration's pin is simply inert, so no "
            f"legitimate change removes, renames or re-dates one. Deleting a pin while its "
            f"declaration stays is a second renewal (#1123)."
        )
    if not isinstance(declarations, list):
        return problems
    for index, declaration in enumerate(declarations):
        if not isinstance(declaration, dict):
            continue
        pattern = declaration.get("test_case")
        if pattern not in patterns:
            continue
        expires = _parse_utc(declaration.get("expires_utc"))
        if expires is None or expires > deadline:
            problems.append(
                f"unlaned_tests[{index}] ({pattern!r}) 'expires_utc' "
                f"{declaration.get('expires_utc')!r} is past LANE_DUE_DEADLINE_UTC "
                f"{deadline_raw}. The maintainer accepted ONE renewal for this proven-green "
                f"declaration (#1119); it must get a lane (#1123), not a second renewal."
            )
    return problems


def path_b_extension_seal(other_ceiling_raw: object, extension_ceiling_raw: object, patterns: object) -> str:
    """sha256 over both per-declaration ceilings and the sorted extension patterns."""
    payload = json.dumps(
        [other_ceiling_raw, extension_ceiling_raw, sorted(patterns)], separators=(",", ":")
    )
    return hashlib.sha256(payload.encode("utf-8")).hexdigest()


def path_b_extension_problems(
    patterns: object,
    other_ceiling_raw: object,
    extension_ceiling_raw: object,
    seal: object,
    approvals: object,
    approval_index: object,
) -> list:
    """The one-time extension covers exactly the sealed patterns, up to its own approval (PR-Q4)."""
    if not isinstance(patterns, frozenset) or not all(isinstance(p, str) for p in patterns):
        return [f"PATH_B_EXTENSION must be a frozenset of patterns, got {patterns!r}."]
    other = _parse_utc(other_ceiling_raw)
    extension = _parse_utc(extension_ceiling_raw)
    if other is None or extension is None:
        return [
            f"OTHER_DECLARATIONS_CEILING_UTC={other_ceiling_raw!r} or PATH_B_EXTENSION_CEILING_UTC="
            f"{extension_ceiling_raw!r} is not a parseable UTC timestamp. This fails closed."
        ]
    problems: list = []
    granted = None
    if (
        isinstance(approvals, tuple)
        and isinstance(approval_index, int)
        and not isinstance(approval_index, bool)
        and 0 <= approval_index < len(approvals)
        and isinstance(approvals[approval_index], tuple)
    ):
        granted = _parse_utc(approvals[approval_index][0])
    if granted is None:
        problems.append(
            f"PATH_B_EXTENSION_CEILING_UTC cannot be bounded: MAX_EXPIRY_APPROVALS[{approval_index!r}], the "
            f"approval that granted the one-time extension, is missing or unparseable. This fails closed."
        )
    elif extension > granted:
        problems.append(
            f"PATH_B_EXTENSION_CEILING_UTC={extension_ceiling_raw} is later than "
            f"{approvals[approval_index][0]}, the ceiling of the approval that granted the ONE-TIME extension. "
            f"Moving it is a second renewal, which the approval excludes."
        )
    actual = path_b_extension_seal(other_ceiling_raw, extension_ceiling_raw, patterns)
    if actual != seal:
        problems.append(
            f"PATH_B_EXTENSION_SEAL does not match PATH_B_EXTENSION, PATH_B_EXTENSION_CEILING_UTC and "
            f"OTHER_DECLARATIONS_CEILING_UTC (got {actual}). The extension was approved for exactly ten named "
            f"declarations; adding a pattern, or moving either ceiling, needs the maintainer's written approval."
        )
    return problems


def _perturb(value: object) -> object:
    """Return a value that is JSON-different from `value`, whatever its type.

    Type-driven, so the totality test needs no per-field knowledge.
    """
    if isinstance(value, bool):
        return not value
    if isinstance(value, int):
        return value + 1
    if isinstance(value, float):
        return value + 1.0
    if isinstance(value, str):
        return value + " (perturbed)"
    if isinstance(value, list):
        return list(value) + ["perturbed"]
    if isinstance(value, dict):
        return {**value, "perturbed": True}
    return "perturbed"


def _parse_utc(value: object):
    if not isinstance(value, str) or not value.strip():
        return None
    try:
        parsed = datetime.fromisoformat(value.strip().replace("Z", "+00:00"))
    except ValueError:
        return None
    if parsed.tzinfo is None:
        parsed = parsed.replace(tzinfo=timezone.utc)
    return parsed.astimezone(timezone.utc)


def declaration_problems(kind: str, index: int, declaration: object, now: datetime) -> list:
    """Content rules for one declaration in either array. ASCII messages only.

    The existing schema guard checks field PRESENCE. Presence is not hygiene: a
    present 'reason' can be "TODO", a present 'issue_url' can point at a closed
    issue, and a present 'expires_utc' can be a decade out. Each rule below names
    the constant it enforces so the failure says what to do, not just what broke.
    """
    label = f"{kind}[{index}]"
    if not isinstance(declaration, dict):
        return [f"{label} must be a JSON object."]
    label = f"{kind}[{index}] ({str(declaration.get('test_case', '?'))!r})"
    problems: list = []

    reason = declaration.get("reason")
    if not isinstance(reason, str) or not reason.strip():
        problems.append(f"{label} has no 'reason'.")
    else:
        text = reason.strip()
        token = text.strip(".!:;-? ").lower()
        # An all-punctuation reason ("-", "???") strips to nothing; it is a
        # placeholder too, not merely a short reason.
        if not token or token in PLACEHOLDER_REASON_TOKENS:
            problems.append(
                f"{label} 'reason' is the placeholder {text!r} (PLACEHOLDER_REASON_TOKENS). "
                f"A placeholder reason is an untracked skip wearing a manifest entry's clothes: "
                f"say what is broken and what it would take to give the case a lane."
            )
        elif len(text) < MIN_REASON_CHARS:
            problems.append(
                f"{label} 'reason' is {len(text)} characters, under MIN_REASON_CHARS="
                f"{MIN_REASON_CHARS}. A reason too short to state the defect and the exit "
                f"condition cannot be reviewed."
            )

    issue_url = declaration.get("issue_url")
    match = ISSUE_URL_RE.match(issue_url.strip()) if isinstance(issue_url, str) else None
    if match is None:
        problems.append(
            f"{label} 'issue_url' {issue_url!r} does not match ISSUE_URL_RE "
            f"(https://github.com/klausi3D/godotGS/issues/<number>). A declaration must point at "
            f"a tracking issue in THIS repo, not at prose or another project."
        )
    else:
        number = int(match.group(1))
        if number not in ISSUES_VERIFIED_OPEN:
            problems.append(
                f"{label} 'issue_url' points at issue #{number}, which is not in the guard's "
                f"ISSUES_VERIFIED_OPEN allowlist. A declaration whose tracking issue is CLOSED is "
                f"a SILENT EXPIRY: the work stops being tracked while the declaration still looks "
                f"blessed (#520 and #329 were both closed under live declarations). Check with "
                f"'gh issue view {number} --repo klausi3D/godotGS --json number,state'. If OPEN, "
                f"add it to ISSUES_VERIFIED_OPEN and refresh ISSUES_VERIFIED_OPEN_UTC in the same "
                f"PR. If CLOSED, re-point the declaration at live work - do not widen the "
                f"allowlist to cover a closed issue."
            )

    expires_raw = declaration.get("expires_utc")
    expires = _parse_utc(expires_raw)
    if expires is None:
        problems.append(
            f"{label} has a missing or unparseable 'expires_utc' {expires_raw!r} "
            f"(want ISO-8601 UTC, e.g. 2026-10-15T00:00:00Z)."
        )
    else:
        if expires <= now:
            problems.append(
                f"{label} EXPIRED on {expires_raw}. Give the case(s) a lane, or renew the "
                f"declaration with fresh justification."
            )
        horizon = now + timedelta(days=EXPIRY_HORIZON_DAYS)
        if expires > horizon:
            problems.append(
                f"{label} 'expires_utc' {expires_raw} is more than EXPIRY_HORIZON_DAYS="
                f"{EXPIRY_HORIZON_DAYS} days beyond this run (past {horizon.date().isoformat()}). "
                f"A quarantine is bounded by definition; an expiry that far out is a permanent "
                f"silencer, not a quarantine."
            )
        ceiling = _parse_utc(MAX_EXPIRY_UTC)
        if ceiling is None:
            # Round 3: this used to be `if ceiling is not None and ...`, so a
            # malformed pinned constant silently DISABLED the ceiling rule while
            # every test stayed green. Same shape as the freshness bug below - a
            # bound with an unguarded direction. Fail closed instead.
            problems.append(
                f"{label} cannot be checked against the expiry ceiling: the pinned "
                f"MAX_EXPIRY_UTC={MAX_EXPIRY_UTC!r} is not a parseable ISO-8601 UTC timestamp. A "
                f"pin that cannot be evaluated disables the rule it exists to enforce, so this "
                f"fails closed rather than skipping."
            )
        elif expires > ceiling:
            problems.append(
                f"{label} 'expires_utc' {expires_raw} is beyond the pinned MAX_EXPIRY_UTC="
                f"{MAX_EXPIRY_UTC}. The relative horizon alone never stops SERIAL renewal, so the "
                f"ceiling is pinned in the guard and renewing is a deliberate two-file diff. Do "
                f"NOT raise MAX_EXPIRY_UTC to make this pass: a raise needs the maintainer's "
                f"written approval, linked in MAX_EXPIRY_APPROVALS."
            )
        # PR-Q4 review: the global ceiling is not the per-declaration rule. Only the sealed PATH_B_EXTENSION
        # patterns may reach PATH_B_EXTENSION_CEILING_UTC; every other declaration stops at
        # OTHER_DECLARATIONS_CEILING_UTC.
        # The extension was approved for the ten unlaned_tests declarations only, never for an entry.
        extended = kind == "unlaned_tests" and declaration.get("test_case") in PATH_B_EXTENSION
        cap_name = "PATH_B_EXTENSION_CEILING_UTC" if extended else "OTHER_DECLARATIONS_CEILING_UTC"
        cap_raw = PATH_B_EXTENSION_CEILING_UTC if extended else OTHER_DECLARATIONS_CEILING_UTC
        cap = _parse_utc(cap_raw)
        if cap is None:
            problems.append(
                f"{label} cannot be checked against its per-declaration ceiling: the pinned "
                f"{cap_name}={cap_raw!r} is not a parseable ISO-8601 UTC timestamp. This fails closed."
            )
        elif expires > cap:
            problems.append(
                f"{label} 'expires_utc' {expires_raw} is beyond {cap_name}={cap_raw}. "
                + (
                    "The ten path (b) declarations were extended ONCE, to this date at most; a second "
                    "renewal is excluded by the approval."
                    if extended
                    else "MAX_EXPIRY_UTC was raised only for the ten declarations named in PATH_B_EXTENSION; "
                    "every other declaration keeps this ceiling. Do not add a pattern to PATH_B_EXTENSION to "
                    "make this pass: that needs the maintainer's written approval."
                )
            )

    risk = declaration.get("risk")
    if risk is not None and (
        not isinstance(risk, str) or risk.strip() not in VALID_RISK_CLASSES
    ):
        problems.append(
            f"{label} 'risk' {risk!r} is not one of "
            f"{sorted(VALID_RISK_CLASSES)} (VALID_RISK_CLASSES)."
        )

    owner = declaration.get("owner")
    if not isinstance(owner, str) or not owner.strip():
        problems.append(
            f"{label} has no 'owner'. A declaration without an owner is nobody's job."
        )

    if kind == "entries":
        base_sha = declaration.get("base_sha_proven_failing")
        if not isinstance(base_sha, str) or not BASE_SHA_RE.match(base_sha.strip()):
            problems.append(
                f"{label} 'base_sha_proven_failing' {base_sha!r} is not 40 lowercase hex "
                f"characters (BASE_SHA_RE). An entry must name the exact commit the failure was "
                f"reproduced on; an abbreviated, uppercase or absent SHA cannot be re-verified."
            )
        for field in ("lane", "test_case"):
            value = declaration.get(field)
            if not isinstance(value, str) or not value.strip():
                problems.append(f"{label} has no '{field}'.")
    else:
        count = declaration.get("count")
        if not isinstance(count, int) or isinstance(count, bool) or count < 1:
            problems.append(
                f"{label} 'count' must be a positive integer (the number of stranded cases this "
                f"declaration covers), got {count!r}."
            )

    return problems


class QuarantineManifestRatchetTests(unittest.TestCase):
    """The shrink-only ratchet over the COMMITTED manifest (#650).

    Every test here reads tests/ci/quarantine_manifest.json directly rather than
    through the harness global, which other tests in this file patch to point at
    temporary fixtures.
    """

    def setUp(self) -> None:
        try:
            self.data = load_committed_manifest()
        except ManifestUnreadable as exc:
            self.fail(str(exc))
        self.entries = self.data["entries"]
        self.declarations = self.data["unlaned_tests"]

    # -- structure ----------------------------------------------------------
    def test_manifest_has_no_unratcheted_third_home(self) -> None:
        keys = set(self.data)
        self.assertEqual(
            keys,
            set(MANIFEST_TOP_LEVEL_KEYS),
            "the manifest's top-level keys changed. Both 'entries' and 'unlaned_tests' are "
            "ratcheted here; a NEW top-level array would be an unratcheted third place to park "
            "declarations, which is exactly the bypass this pin exists to stop "
            "(MANIFEST_TOP_LEVEL_KEYS).",
        )

    # -- entries ratchet ----------------------------------------------------
    def test_entries_count_is_within_pinned_max(self) -> None:
        self.assertLessEqual(
            len(self.entries),
            QUARANTINE_ENTRIES_MAX,
            f"'entries' grew to {len(self.entries)}, above the pinned "
            f"QUARANTINE_ENTRIES_MAX={QUARANTINE_ENTRIES_MAX}. Do NOT raise the constant to make "
            f"this pass: an entry tolerates a real failure in a real lane and is human-gated "
            f"(ADR docs/architecture/adr-test-quarantine-manifest.md, charter section 6). Fix the "
            f"test, or - if the failure is genuinely approved - re-pin this guard in the SAME PR "
            f"so the addition is a two-file diff.",
        )

    def test_entries_are_a_subset_of_the_pinned_baseline(self) -> None:
        baseline = set(QUARANTINE_ENTRIES_BASELINE)
        added = [key for key in entry_keys(self.entries) if key not in baseline]
        self.assertEqual(
            added,
            [],
            "these (lane, test_case) entries are NOT in QUARANTINE_ENTRIES_BASELINE. Set "
            "inclusion, not a net count: removing one entry and adding another leaves the count "
            "unchanged and must still fail.\n  " + "\n  ".join(map(repr, added)),
        )

    def test_entries_fingerprint_matches_the_pinned_baseline(self) -> None:
        actual = entries_fingerprint(self.entries)
        self.assertEqual(
            actual,
            QUARANTINE_ENTRIES_FINGERPRINT,
            "'entries' changed without re-pinning this guard.\n"
            f"  pinned: {QUARANTINE_ENTRIES_FINGERPRINT}\n  actual: {actual}\n"
            "The fingerprint covers every field of every entry, so an edit to a reason, an "
            "expiry or an issue link is as visible as an addition. Re-pin with\n"
            "  python tests/ci/test_quarantine_manifest.py --print-fingerprint",
        )

    # -- unlaned_tests ratchet ---------------------------------------------
    def test_unlaned_declaration_count_is_within_pinned_max(self) -> None:
        self.assertLessEqual(
            len(self.declarations),
            UNLANED_MAX_DECLARATIONS,
            f"'unlaned_tests' grew to {len(self.declarations)} declarations, above the pinned "
            f"UNLANED_MAX_DECLARATIONS={UNLANED_MAX_DECLARATIONS}. The path of least resistance "
            f"when check_test_lane_coverage.py fails on a newly stranded case is to add one more "
            f"declaration; that is the growth this constant refuses. Give the case a lane in "
            f"tests/ci/run_module_tests.py (or a batch in run_gpu_harness.py) instead. Do NOT "
            f"raise the constant.",
        )

    def test_unlaned_total_count_is_within_pinned_max(self) -> None:
        total = sum(count for _, count in unlaned_pairs(self.declarations))
        self.assertLessEqual(
            total,
            UNLANED_MAX_TOTAL_COUNT,
            f"'unlaned_tests' now declares {total} stranded cases, above the pinned "
            f"UNLANED_MAX_TOTAL_COUNT={UNLANED_MAX_TOTAL_COUNT}. Raising an existing 'count' by 1 "
            f"is the same amnesty as adding a declaration, so it is capped the same way.",
        )

    def test_unlaned_declarations_are_a_subset_of_the_pinned_baseline(self) -> None:
        baseline = dict(UNLANED_BASELINE)
        problems = []
        for test_case, count in unlaned_pairs(self.declarations):
            if test_case not in baseline:
                problems.append(
                    f"{test_case!r} is a NEW declaration (count {count}); it is not in "
                    f"UNLANED_BASELINE."
                )
            elif count > baseline[test_case]:
                problems.append(
                    f"{test_case!r} count rose {baseline[test_case]} -> {count}."
                )
        self.assertEqual(
            problems,
            [],
            "unlaned_tests grew by set inclusion even if the totals did not. A same-size swap "
            "(drop one family, add another) and a fix-one/add-one trade both net zero and must "
            "still fail here.\n  " + "\n  ".join(problems),
        )

    def test_unlaned_fingerprint_matches_the_pinned_baseline(self) -> None:
        actual = unlaned_fingerprint(self.declarations)
        self.assertEqual(
            actual,
            UNLANED_FINGERPRINT,
            "'unlaned_tests' changed without re-pinning this guard.\n"
            f"  pinned: {UNLANED_FINGERPRINT}\n  actual: {actual}\n"
            "The fingerprint covers every field of every declaration, in order - a rewritten "
            "owner, reason, risk or expiry, and an issue_url swapped between two allowlisted "
            "issues, are all as visible as an addition. A count-only ratchet would pass a "
            "same-size swap; this will not. If the change is a legitimate SHRINK, re-pin with\n"
            "  python tests/ci/test_quarantine_manifest.py --print-fingerprint",
        )

    def test_fingerprint_covers_every_field_of_every_declaration(self) -> None:
        """TOTALITY: no field is unhashed, including fields not invented yet.

        Written as the property, not against today's field list. Round 2 (#821):
        the previous fingerprint hashed 2 of the 7 fields, so `owner`,
        `reason`, `risk`, `expires_utc` and an `issue_url` swapped between two
        allowlisted issues were all invisible. A guard whose coverage is a
        hand-written list of field names is the defect this repo keeps paying
        for; this test derives the list from the data instead.
        """
        checked = 0
        for corpus_name, declarations in _fingerprint_corpora(self.declarations):
            baseline = unlaned_fingerprint(declarations)
            for index, declaration in enumerate(declarations):
                self.assertIsInstance(declaration, dict)
                for key, value in declaration.items():
                    checked += 1
                    edited = copy.deepcopy(declarations)
                    edited[index][key] = _perturb(value)
                    self.assertNotEqual(
                        unlaned_fingerprint(edited),
                        baseline,
                        f"{corpus_name}: rewriting unlaned_tests[{index}][{key!r}] does not change the "
                        f"fingerprint - that field is UNHASHED and can be edited silently.",
                    )
                    dropped = copy.deepcopy(declarations)
                    del dropped[index][key]
                    self.assertNotEqual(
                        unlaned_fingerprint(dropped),
                        baseline,
                        f"{corpus_name}: DELETING unlaned_tests[{index}][{key!r}] does not change the fingerprint.",
                    )
            # A field added by a future schema change must be hashed the day it
            # appears, with no edit to this guard.
            extended = copy.deepcopy(declarations)
            extended[0]["a_field_invented_after_this_guard_was_written"] = "value"
            self.assertNotEqual(
                unlaned_fingerprint(extended),
                baseline,
                f"{corpus_name}: a NEW field added to a declaration is not hashed; the fingerprint is "
                "enumerating field names somewhere instead of hashing the whole object.",
            )
        self.assertGreater(checked, 0, "no declaration fields were checked - vacuous test")

    def test_fingerprint_pins_declaration_order(self) -> None:
        """Order is semantic, so it is pinned.

        check_test_lane_coverage.py attributes stranded cases FIRST-MATCH-WINS
        (#664), so moving a catch-all above a narrow family silently
        re-attributes cases between declarations while every count stays put.
        """
        corpora = _fingerprint_corpora(self.declarations)
        self.assertTrue(corpora, "no corpus to reorder - vacuous test")
        for corpus_name, declarations in corpora:
            self.assertGreaterEqual(len(declarations), 2, corpus_name)
            reordered = list(declarations)
            reordered[0], reordered[1] = reordered[1], reordered[0]
            self.assertNotEqual(
                unlaned_fingerprint(reordered),
                unlaned_fingerprint(declarations),
                f"{corpus_name}: reordering two declarations leaves the fingerprint unchanged, so a "
                "first-match-wins re-attribution (#664) would be invisible.",
            )

    def test_fingerprint_is_not_the_old_narrow_projection(self) -> None:
        """Round-2 regression pin (#821): re-narrowing the hash must fail here.

        If a future change reverts the fingerprint to the (test_case, count)
        projection, every other test in this file still passes - the pinned
        constant would simply be re-derived from the narrower input. This is the
        test that notices.
        """
        narrow_payload = "\n".join(
            f"{test_case}\t{count}" for test_case, count in unlaned_pairs(self.declarations)
        )
        narrow = hashlib.sha256(narrow_payload.encode("utf-8")).hexdigest()
        self.assertNotEqual(
            UNLANED_FINGERPRINT,
            narrow,
            "UNLANED_FINGERPRINT equals the hash of the (test_case, count) projection. The "
            "fingerprint must cover the WHOLE declaration objects; the narrow form cannot see a "
            "rewritten owner, reason or issue_url.",
        )
        self.assertEqual(
            unlaned_fingerprint(self.declarations),
            array_fingerprint(self.declarations),
            "unlaned_tests must get the SAME treatment as entries, not a narrower one.",
        )

    # -- the pins must agree with each other -------------------------------
    def test_pinned_constants_are_internally_consistent(self) -> None:
        """A half-finished re-pin is caught here, not six months later.

        Someone editing UNLANED_BASELINE but forgetting the MAX constants (or
        the reverse) would otherwise leave one of the pins silently describing a
        set nobody committed.

        UNLANED_FINGERPRINT is deliberately NOT cross-checked against
        UNLANED_BASELINE: since round 2 the fingerprint hashes the complete
        declaration objects, which the (test_case, count) baseline does not
        carry, so it cannot be derived from it. That is the point - the
        fingerprint sees strictly more than the baseline does. It is instead
        checked against the committed manifest, and against re-narrowing, by
        test_unlaned_fingerprint_matches_the_pinned_baseline and
        test_fingerprint_is_not_the_old_narrow_projection.
        """
        self.assertEqual(
            len(UNLANED_BASELINE),
            UNLANED_MAX_DECLARATIONS,
            "UNLANED_MAX_DECLARATIONS must equal len(UNLANED_BASELINE).",
        )
        self.assertEqual(
            sum(count for _, count in UNLANED_BASELINE),
            UNLANED_MAX_TOTAL_COUNT,
            "UNLANED_MAX_TOTAL_COUNT must equal the sum of UNLANED_BASELINE counts.",
        )
        self.assertEqual(
            len(QUARANTINE_ENTRIES_BASELINE),
            QUARANTINE_ENTRIES_MAX,
            "QUARANTINE_ENTRIES_MAX must equal len(QUARANTINE_ENTRIES_BASELINE).",
        )
        if not QUARANTINE_ENTRIES_BASELINE:
            # While the baseline is empty the fingerprint is fully determined, so
            # a stale hash left behind by a partial re-pin is caught here.
            self.assertEqual(
                QUARANTINE_ENTRIES_FINGERPRINT,
                entries_fingerprint([]),
                "QUARANTINE_ENTRIES_BASELINE is empty, so QUARANTINE_ENTRIES_FINGERPRINT must "
                "hash the empty entries array - the re-pin is half done.",
            )

    # -- per-declaration content -------------------------------------------
    def test_committed_declarations_pass_the_content_rules(self) -> None:
        now = datetime.now(timezone.utc)
        problems: list = []
        for index, entry in enumerate(self.entries):
            problems.extend(declaration_problems("entries", index, entry, now))
        for index, declaration in enumerate(self.declarations):
            problems.extend(
                declaration_problems("unlaned_tests", index, declaration, now)
            )
        self.assertEqual(problems, [], "\n  " + "\n  ".join(problems))

    def test_issue_open_verification_is_not_stale(self) -> None:
        problems = issue_verification_problems(
            ISSUES_VERIFIED_OPEN_UTC, datetime.now(timezone.utc)
        )
        self.assertEqual(problems, [], "\n  " + "\n  ".join(problems))

    def test_expiry_ceiling_raise_has_a_recorded_maintainer_approval(self) -> None:
        problems = ceiling_approval_problems(
            MAX_EXPIRY_UTC, MAX_EXPIRY_UNAPPROVED_CEILING_UTC, MAX_EXPIRY_APPROVALS
        )
        problems += approval_seal_problems(
            MAX_EXPIRY_UNAPPROVED_CEILING_UTC,
            MAX_EXPIRY_APPROVALS,
            MAX_EXPIRY_APPROVALS_SEALED,
            MAX_EXPIRY_APPROVALS_SEAL,
        )
        self.assertEqual(problems, [], "\n  " + "\n  ".join(problems))

    def test_proven_green_declarations_are_not_renewed_again(self) -> None:
        problems = lane_due_problems(
            self.declarations,
            LANE_DUE_NO_RENEWAL,
            LANE_DUE_DEADLINE_UTC,
            LANE_DUE_SEAL,
            MAX_EXPIRY_APPROVALS,
        )
        self.assertEqual(problems, [], "\n  " + "\n  ".join(problems))

    def test_one_time_extension_covers_only_the_ten_sealed_declarations(self) -> None:
        problems = path_b_extension_problems(
            PATH_B_EXTENSION,
            OTHER_DECLARATIONS_CEILING_UTC,
            PATH_B_EXTENSION_CEILING_UTC,
            PATH_B_EXTENSION_SEAL,
            MAX_EXPIRY_APPROVALS,
            PATH_B_EXTENSION_APPROVAL_INDEX,
        )
        self.assertEqual(problems, [], "\n  " + "\n  ".join(problems))

    def test_pinned_time_and_size_constants_are_evaluable(self) -> None:
        """A pin that cannot be evaluated disables the rule it enforces.

        Round 3: the expiry ceiling was guarded by `if ceiling is not None`, so a
        malformed MAX_EXPIRY_UTC silently skipped the check. Every pinned bound
        is asserted usable here, so a typo fails loudly instead of quietly
        switching a rule off.
        """
        self.assertIsNotNone(
            _parse_utc(MAX_EXPIRY_UTC),
            f"pinned MAX_EXPIRY_UTC={MAX_EXPIRY_UTC!r} is not a parseable ISO-8601 UTC timestamp.",
        )
        self.assertIsNotNone(
            _parse_utc(ISSUES_VERIFIED_OPEN_UTC),
            f"pinned ISSUES_VERIFIED_OPEN_UTC={ISSUES_VERIFIED_OPEN_UTC!r} is not parseable.",
        )
        for name, value in (
            ("ISSUE_VERIFICATION_MAX_AGE_DAYS", ISSUE_VERIFICATION_MAX_AGE_DAYS),
            ("EXPIRY_HORIZON_DAYS", EXPIRY_HORIZON_DAYS),
            ("MIN_REASON_CHARS", MIN_REASON_CHARS),
        ):
            with self.subTest(constant=name):
                self.assertIsInstance(value, int, f"{name} must be an int")
                self.assertFalse(isinstance(value, bool), f"{name} must not be a bool")
                self.assertGreater(value, 0, f"{name} must be positive; 0 or less disables it")

    def test_ratchet_messages_are_ascii(self) -> None:
        """CI's cp1252 stdout has been broken by a non-ASCII byte before."""
        now = datetime.now(timezone.utc)
        broken = {
            "reason": "TODO",
            "issue_url": "https://example.com/issues/1",
            "expires_utc": "2099-01-01T00:00:00Z",
            "risk": "R9",
            "owner": "",
            "count": 0,
            "test_case": "*x*",
        }
        for kind in ("entries", "unlaned_tests"):
            for message in declaration_problems(kind, 0, broken, now):
                message.encode("ascii")


class QuarantineDeclarationContentRuleTests(unittest.TestCase):
    """Each content rule is proven to DISCRIMINATE, against synthetic input.

    The committed manifest satisfies every rule, so if these rules were only
    exercised against it they would be indistinguishable from rules that never
    fire. Each case below mutates exactly one field of an otherwise-valid
    declaration and asserts the specific rule reports it.
    """

    def setUp(self) -> None:
        # A FIXED clock below both per-declaration ceilings, so these synthetic tests do not start failing when the
        # fixture dates pass. The committed manifest is still checked against the real clock
        # (QuarantineManifestRatchetTests).
        self.now = _parse_utc(OTHER_DECLARATIONS_CEILING_UTC) - timedelta(days=14)
        self.open_issue = sorted(ISSUES_VERIFIED_OPEN)[0]

    def _unlaned(self, **overrides) -> dict:
        declaration = {
            "test_case": "[GaussianSplatting][Example]*",
            "count": 1,
            "reason": (
                "Placeholder-free reason long enough to describe the defect, why no lane "
                "selects the case, and what would retire the declaration."
            ),
            "issue_url": f"https://github.com/klausi3D/godotGS/issues/{self.open_issue}",
            "owner": "klausi3D",
            "risk": "R1",
            # Not one of the ten PATH_B_EXTENSION declarations, so its ceiling is the per-declaration one.
            "expires_utc": OTHER_DECLARATIONS_CEILING_UTC,
        }
        declaration.update(overrides)
        return declaration

    def _entry(self, **overrides) -> dict:
        entry = self._unlaned()
        entry.pop("count")
        entry["lane"] = VALID_LANE
        entry["base_sha_proven_failing"] = "8fae40f00de2e4efe07017b7660fb4d90043fd45"
        entry.update(overrides)
        return entry

    def _problems(self, kind: str, declaration: dict) -> str:
        return "\n".join(declaration_problems(kind, 0, declaration, self.now))

    def test_valid_declarations_report_nothing(self) -> None:
        self.assertEqual(declaration_problems("unlaned_tests", 0, self._unlaned(), self.now), [])
        self.assertEqual(declaration_problems("entries", 0, self._entry(), self.now), [])

    def test_placeholder_reason_is_rejected(self) -> None:
        for token in sorted(PLACEHOLDER_REASON_TOKENS):
            with self.subTest(token=token):
                out = self._problems("unlaned_tests", self._unlaned(reason=token.upper()))
                self.assertIn("PLACEHOLDER_REASON_TOKENS", out)

    def test_short_reason_is_rejected(self) -> None:
        out = self._problems("unlaned_tests", self._unlaned(reason="no lane yet, sorry"))
        self.assertIn("MIN_REASON_CHARS", out)

    def test_reason_at_the_boundary_is_accepted(self) -> None:
        # The rule must discriminate at its boundary, not merely somewhere.
        text = "x" * MIN_REASON_CHARS
        self.assertNotIn("MIN_REASON_CHARS", self._problems("unlaned_tests", self._unlaned(reason=text)))
        self.assertIn(
            "MIN_REASON_CHARS",
            self._problems("unlaned_tests", self._unlaned(reason="x" * (MIN_REASON_CHARS - 1))),
        )

    def test_foreign_or_malformed_issue_url_is_rejected(self) -> None:
        for url in (
            "https://github.com/example/repo/issues/999",
            "https://github.com/klausi3D/godotGS/pull/650",
            "see the tracking issue",
            "https://github.com/klausi3D/godotGS/issues/",
        ):
            with self.subTest(url=url):
                self.assertIn("ISSUE_URL_RE", self._problems("unlaned_tests", self._unlaned(issue_url=url)))

    def test_closed_issue_is_rejected(self) -> None:
        # #520 and #329 are the real closures that motivated the rule.
        for number in (520, 329):
            with self.subTest(issue=number):
                out = self._problems(
                    "unlaned_tests",
                    self._unlaned(
                        issue_url=f"https://github.com/klausi3D/godotGS/issues/{number}"
                    ),
                )
                self.assertIn("ISSUES_VERIFIED_OPEN", out)
                self.assertIn("SILENT EXPIRY", out)

    def test_past_expiry_is_rejected(self) -> None:
        out = self._problems(
            "unlaned_tests", self._unlaned(expires_utc=(self.now - timedelta(days=1)).isoformat())
        )
        self.assertIn("EXPIRED", out)

    def test_far_future_expiry_is_rejected_by_both_the_horizon_and_the_ceiling(self) -> None:
        out = self._problems("unlaned_tests", self._unlaned(expires_utc="2099-01-01T00:00:00Z"))
        self.assertIn("EXPIRY_HORIZON_DAYS", out)
        self.assertIn("MAX_EXPIRY_UTC", out)

    def test_serial_renewal_inside_the_horizon_still_trips_the_ceiling(self) -> None:
        # This is the case a relative horizon alone cannot catch: a renewal that
        # is comfortably within EXPIRY_HORIZON_DAYS but past the pinned ceiling.
        renewed = (_parse_utc(MAX_EXPIRY_UTC) + timedelta(days=1)).isoformat()
        out = self._problems("unlaned_tests", self._unlaned(expires_utc=renewed))
        self.assertIn("MAX_EXPIRY_UTC", out)
        self.assertNotIn("EXPIRY_HORIZON_DAYS", out)

    def test_unparseable_expiry_is_rejected(self) -> None:
        out = self._problems("unlaned_tests", self._unlaned(expires_utc="soon"))
        self.assertIn("unparseable", out)

    def test_unknown_risk_class_is_rejected(self) -> None:
        out = self._problems("unlaned_tests", self._unlaned(risk="R9"))
        self.assertIn("VALID_RISK_CLASSES", out)

    def test_absent_risk_is_allowed_on_unlaned_declarations(self) -> None:
        declaration = self._unlaned()
        declaration.pop("risk")
        self.assertEqual(declaration_problems("unlaned_tests", 0, declaration, self.now), [])

    def test_missing_owner_is_rejected(self) -> None:
        self.assertIn("owner", self._problems("unlaned_tests", self._unlaned(owner="  ")))

    def test_entry_requires_a_full_lowercase_hex_base_sha(self) -> None:
        for value in ("8fae40f", "8FAE40F00DE2E4EFE07017B7660FB4D90043FD45", "", "not a sha"):
            with self.subTest(value=value):
                self.assertIn(
                    "BASE_SHA_RE",
                    self._problems("entries", self._entry(base_sha_proven_failing=value)),
                )

    def test_unlaned_count_must_be_a_positive_integer(self) -> None:
        for value in (0, -1, "2", 1.5, True, None):
            with self.subTest(value=value):
                self.assertIn("'count'", self._problems("unlaned_tests", self._unlaned(count=value)))

    def test_non_object_declaration_is_rejected(self) -> None:
        self.assertEqual(
            declaration_problems("unlaned_tests", 0, "a string", self.now),
            ["unlaned_tests[0] must be a JSON object."],
        )

    def test_unparseable_expiry_ceiling_fails_closed(self) -> None:
        """A malformed MAX_EXPIRY_UTC must FAIL, not silently skip its own rule.

        The ceiling was previously applied only `if ceiling is not None`, so a
        typo in the pin switched the rule off with every test still green.
        """
        module = sys.modules[__name__]
        # The declaration's OWN expiry must stay valid, so the only thing broken
        # is the pinned ceiling.
        declaration = self._unlaned(expires_utc="2026-10-15T00:00:00Z")
        with mock.patch.object(module, "MAX_EXPIRY_UTC", "not a timestamp"):
            out = self._problems("unlaned_tests", declaration)
        self.assertIn("MAX_EXPIRY_UTC", out)
        self.assertIn("fails closed", out)

    # -- PR-Q4 review: per-declaration ceilings ------------------------------
    def test_eleventh_declaration_cannot_take_the_extended_ceiling(self) -> None:
        # (a) The global MAX_EXPIRY_UTC allows 2027-01-13, but a declaration outside PATH_B_EXTENSION does not.
        out = self._problems("unlaned_tests", self._unlaned(expires_utc=PATH_B_EXTENSION_CEILING_UTC))
        self.assertIn("OTHER_DECLARATIONS_CEILING_UTC", out)
        self.assertNotIn("is beyond the pinned MAX_EXPIRY_UTC", out)
        # Boundary: the other-declarations ceiling itself is accepted.
        self.assertEqual(
            declaration_problems(
                "unlaned_tests", 0, self._unlaned(expires_utc=OTHER_DECLARATIONS_CEILING_UTC), self.now
            ),
            [],
        )

    def test_entry_named_like_one_of_the_ten_does_not_get_the_extension(self) -> None:
        # The approval covers the ten unlaned_tests declarations only; an entry under the same name keeps the
        # other-declarations ceiling.
        for pattern in sorted(PATH_B_EXTENSION):
            with self.subTest(pattern=pattern):
                out = self._problems(
                    "entries", self._entry(test_case=pattern, expires_utc=PATH_B_EXTENSION_CEILING_UTC)
                )
                self.assertIn("OTHER_DECLARATIONS_CEILING_UTC", out)

    def test_the_ten_may_reach_the_extended_ceiling_and_no_further(self) -> None:
        for pattern in sorted(PATH_B_EXTENSION):
            with self.subTest(pattern=pattern):
                at_ceiling = self._unlaned(test_case=pattern, expires_utc=PATH_B_EXTENSION_CEILING_UTC)
                self.assertEqual(declaration_problems("unlaned_tests", 0, at_ceiling, self.now), [])
                # (c) one day past the extension is a second renewal.
                late = (_parse_utc(PATH_B_EXTENSION_CEILING_UTC) + timedelta(days=1)).isoformat()
                out = self._problems("unlaned_tests", self._unlaned(test_case=pattern, expires_utc=late))
                self.assertIn("PATH_B_EXTENSION_CEILING_UTC", out)

    def test_extension_ceiling_holds_even_if_the_global_ceiling_is_raised(self) -> None:
        # (c) A later approved MAX_EXPIRY_UTC raise must not quietly renew the ten a second time.
        module = sys.modules[__name__]
        pattern = sorted(PATH_B_EXTENSION)[0]
        late = (_parse_utc(PATH_B_EXTENSION_CEILING_UTC) + timedelta(days=14)).isoformat()
        with mock.patch.object(module, "MAX_EXPIRY_UTC", "2027-03-01T00:00:00Z"):
            out = self._problems("unlaned_tests", self._unlaned(test_case=pattern, expires_utc=late))
        self.assertIn("PATH_B_EXTENSION_CEILING_UTC", out)
        self.assertNotIn("MAX_EXPIRY_UTC=", out)

    def test_unparseable_per_declaration_ceiling_fails_closed(self) -> None:
        module = sys.modules[__name__]
        with mock.patch.object(module, "OTHER_DECLARATIONS_CEILING_UTC", "soon"):
            out = self._problems("unlaned_tests", self._unlaned(expires_utc="2026-12-01T00:00:00Z"))
        self.assertIn("OTHER_DECLARATIONS_CEILING_UTC", out)
        self.assertIn("fails closed", out)


class CeilingApprovalAndLaneDueTests(unittest.TestCase):
    """The #1119 maintainer conditions DISCRIMINATE, against synthetic input."""

    FLOOR = "2026-10-15T00:00:00Z"
    URL_A = "https://github.com/klausi3D/godotGS/pull/1119#issuecomment-5935556044"
    URL_B = "https://github.com/klausi3D/godotGS/issues/1123#issuecomment-1"

    def _ceiling(self, ceiling: str, approvals: object) -> str:
        return "\n".join(ceiling_approval_problems(ceiling, self.FLOOR, approvals))

    def test_ceiling_at_or_below_the_unapproved_floor_needs_no_row(self) -> None:
        self.assertEqual(ceiling_approval_problems(self.FLOOR, self.FLOOR, ()), [])
        self.assertEqual(ceiling_approval_problems("2026-09-01T00:00:00Z", self.FLOOR, ()), [])

    def test_raise_without_an_approval_row_is_rejected(self) -> None:
        self.assertIn("WRITTEN approval", self._ceiling("2026-11-30T00:00:00Z", ()))

    def test_raise_past_the_last_approved_ceiling_is_rejected(self) -> None:
        out = self._ceiling("2026-12-01T00:00:00Z", (("2026-11-30T00:00:00Z", self.URL_A),))
        self.assertIn("WRITTEN approval", out)

    def test_approved_raise_and_later_lowering_are_accepted(self) -> None:
        rows = (("2026-11-30T00:00:00Z", self.URL_A),)
        self.assertEqual(ceiling_approval_problems("2026-11-30T00:00:00Z", self.FLOOR, rows), [])
        self.assertEqual(ceiling_approval_problems("2026-11-01T00:00:00Z", self.FLOOR, rows), [])

    def test_approval_must_be_a_comment_link_in_this_repo(self) -> None:
        for url in (
            "https://github.com/klausi3D/godotGS/pull/1119",
            "https://github.com/example/repo/pull/1#issuecomment-1",
            "approved by the maintainer in chat",
            "",
        ):
            with self.subTest(url=url):
                out = self._ceiling("2026-11-30T00:00:00Z", (("2026-11-30T00:00:00Z", url),))
                self.assertIn("MAINTAINER_APPROVAL_URL_RE", out)
        for url in (
            self.URL_A,
            "https://github.com/klausi3D/godotGS/pull/1#pullrequestreview-9",
            "https://github.com/klausi3D/godotGS/pull/1#discussion_r9",
        ):
            with self.subTest(url=url):
                self.assertEqual(
                    self._ceiling("2026-11-30T00:00:00Z", (("2026-11-30T00:00:00Z", url),)), ""
                )

    def test_one_approval_cannot_cover_two_raises(self) -> None:
        rows = (("2026-11-30T00:00:00Z", self.URL_A), ("2027-01-31T00:00:00Z", self.URL_A))
        self.assertIn("reuses approval", self._ceiling("2027-01-31T00:00:00Z", rows))

    def test_rows_must_strictly_raise(self) -> None:
        rows = (("2026-11-30T00:00:00Z", self.URL_A), ("2026-11-30T00:00:00Z", self.URL_B))
        self.assertIn("strictly increase", self._ceiling("2026-11-30T00:00:00Z", rows))

    def test_unparseable_ceiling_fails_closed(self) -> None:
        self.assertIn("fails closed", self._ceiling("not a date", ()))

    def _decl(self, pattern: str, expires: str) -> dict:
        return {"test_case": pattern, "expires_utc": expires}

    DEADLINE = "2026-11-30T00:00:00Z"
    PINS = frozenset({"[VisualCompare]*"})

    def _lane_due(self, declarations, pins=None, deadline=None, seal=None, approvals=None) -> str:
        pins = self.PINS if pins is None else pins
        deadline = self.DEADLINE if deadline is None else deadline
        seal = lane_due_seal(deadline, pins) if seal is None else seal
        approvals = ((self.DEADLINE, self.URL_A),) if approvals is None else approvals
        return "\n".join(lane_due_problems(declarations, pins, deadline, seal, approvals))

    def test_lane_due_pin_rejects_a_second_renewal(self) -> None:
        ok = [self._decl("[VisualCompare]*", "2026-11-30T00:00:00Z")]
        renewed = [self._decl("[VisualCompare]*", "2026-12-01T00:00:00Z")]
        unpinned = [self._decl("[Other]*", "2027-01-31T00:00:00Z")]
        self.assertEqual(self._lane_due(ok), "")
        self.assertEqual(self._lane_due(unpinned), "")
        self.assertIn("second renewal", self._lane_due(renewed))

    def test_lane_due_deadline_cannot_pass_the_granting_approval(self) -> None:
        # Re-dating the deadline AND re-sealing it still fails: the bound is the
        # sealed approval row that granted the one renewal.
        out = self._lane_due([], deadline="2027-01-31T00:00:00Z")
        self.assertIn("later than", out)
        self.assertIn("fails closed", self._lane_due([], approvals=()))

    def test_lane_due_pin_deletion_breaks_the_seal(self) -> None:
        sealed = lane_due_seal(self.DEADLINE, frozenset({"[VisualCompare]*", "[Other]*"}))
        out = self._lane_due([], pins=frozenset({"[Other]*"}), seal=sealed)
        self.assertIn("LANE_DUE_SEAL does not match", out)

    def test_lane_due_pin_with_unparseable_deadline_fails_closed(self) -> None:
        self.assertIn("fails closed", self._lane_due([], deadline="soon"))

    def test_approval_history_is_append_only(self) -> None:
        rows = ((self.DEADLINE, self.URL_A),)
        seal = approval_seal(self.FLOOR, rows)
        self.assertEqual(approval_seal_problems(self.FLOOR, rows, 1, seal), [])
        # appending a new row needs no seal edit
        self.assertEqual(
            approval_seal_problems(self.FLOOR, rows + (("2027-01-31T00:00:00Z", self.URL_B),), 1, seal),
            [],
        )
        for name, floor, approvals, count in (
            ("floor raised", "2026-12-31T00:00:00Z", rows, 1),
            ("row deleted", self.FLOOR, (), 1),
            ("row re-dated, link reused", self.FLOOR, (("2027-01-31T00:00:00Z", self.URL_A),), 1),
            ("sealed count lowered", self.FLOOR, rows, 0),
        ):
            with self.subTest(mutation=name):
                self.assertNotEqual(approval_seal_problems(floor, approvals, count, seal), [])

    def test_committed_extension_approval_row_is_sealed(self) -> None:
        # PR-Q4 review: the 2027-01-13 row is inside the sealed prefix, so re-dating it, or reusing its link
        # for a second extension in place of a new approval, fails against the COMMITTED seal.
        self.assertGreater(MAX_EXPIRY_APPROVALS_SEALED, PATH_B_EXTENSION_APPROVAL_INDEX)
        floor = MAX_EXPIRY_UNAPPROVED_CEILING_UTC
        committed = MAX_EXPIRY_APPROVALS
        self.assertEqual(
            approval_seal_problems(floor, committed, MAX_EXPIRY_APPROVALS_SEALED, MAX_EXPIRY_APPROVALS_SEAL), []
        )
        ceiling, url = committed[PATH_B_EXTENSION_APPROVAL_INDEX]
        for name, row in (
            ("extension re-dated", ("2027-01-31T00:00:00Z", url)),
            ("link swapped", (ceiling, "https://github.com/klausi3D/godotGS/pull/1640#issuecomment-1")),
        ):
            with self.subTest(mutation=name):
                mutated = tuple(
                    row if index == PATH_B_EXTENSION_APPROVAL_INDEX else existing
                    for index, existing in enumerate(committed)
                )
                out = "\n".join(
                    approval_seal_problems(floor, mutated, MAX_EXPIRY_APPROVALS_SEALED, MAX_EXPIRY_APPROVALS_SEAL)
                )
                self.assertIn("MAX_EXPIRY_APPROVALS_SEAL does not match", out)

    # -- PR-Q4 review: the one-time extension's sealed pattern set -------------
    EXT_OTHER = "2026-12-30T00:00:00Z"
    EXT_CEILING = "2027-01-13T00:00:00Z"
    EXT_PINS = frozenset({"[A] one", "[A] two"})
    EXT_APPROVALS = (
        ("2026-11-30T00:00:00Z", URL_A),
        ("2026-12-30T00:00:00Z", URL_B),
        ("2027-01-13T00:00:00Z", "https://github.com/klausi3D/godotGS/pull/1640#issuecomment-2"),
    )

    def _extension(self, pins=None, other=None, ceiling=None, seal=None, approvals=None, index=2) -> str:
        pins = self.EXT_PINS if pins is None else pins
        other = self.EXT_OTHER if other is None else other
        ceiling = self.EXT_CEILING if ceiling is None else ceiling
        seal = path_b_extension_seal(self.EXT_OTHER, self.EXT_CEILING, self.EXT_PINS) if seal is None else seal
        approvals = self.EXT_APPROVALS if approvals is None else approvals
        return "\n".join(path_b_extension_problems(pins, other, ceiling, seal, approvals, index))

    def test_extension_seal_accepts_the_sealed_state(self) -> None:
        self.assertEqual(self._extension(), "")

    def test_extension_pattern_added_without_reseal_is_rejected(self) -> None:
        # (b)
        out = self._extension(pins=self.EXT_PINS | {"[A] eleven"})
        self.assertIn("PATH_B_EXTENSION_SEAL does not match", out)

    def test_extension_ceilings_cannot_move_without_reseal(self) -> None:
        self.assertIn("PATH_B_EXTENSION_SEAL does not match", self._extension(other="2027-01-13T00:00:00Z"))
        self.assertIn("PATH_B_EXTENSION_SEAL does not match", self._extension(ceiling="2027-01-10T00:00:00Z"))

    def test_extension_ceiling_cannot_pass_its_approval_even_resealed(self) -> None:
        late = "2027-01-31T00:00:00Z"
        out = self._extension(ceiling=late, seal=path_b_extension_seal(self.EXT_OTHER, late, self.EXT_PINS))
        self.assertIn("later than", out)
        self.assertIn("fails closed", self._extension(approvals=self.EXT_APPROVALS[:2]))
        self.assertIn("fails closed", self._extension(other="soon"))


class IssueVerificationFreshnessTests(unittest.TestCase):
    """The freshness bound must hold in BOTH directions (round 3, #821 P2).

    Written against the function rather than the pinned constant, so each
    direction is provable without editing the module.
    """

    def setUp(self) -> None:
        self.now = datetime(2026, 8, 3, 12, 0, 0, tzinfo=timezone.utc)

    def _problems(self, value: object) -> str:
        return "\n".join(issue_verification_problems(value, self.now))

    def test_recent_verification_is_accepted(self) -> None:
        recent = (self.now - timedelta(days=30)).isoformat()
        self.assertEqual(issue_verification_problems(recent, self.now), [])

    def test_verification_exactly_at_the_horizon_is_accepted(self) -> None:
        edge = (self.now - timedelta(days=ISSUE_VERIFICATION_MAX_AGE_DAYS)).isoformat()
        self.assertEqual(issue_verification_problems(edge, self.now), [])

    def test_verification_past_the_horizon_is_rejected(self) -> None:
        stale = (
            self.now - timedelta(days=ISSUE_VERIFICATION_MAX_AGE_DAYS + 1)
        ).isoformat()
        self.assertIn("ISSUE_VERIFICATION_MAX_AGE_DAYS", self._problems(stale))

    def test_future_verification_is_rejected_by_name(self) -> None:
        """The P2 itself: a future timestamp made the bound pass for longer.

        It must fail, and the message must name the ACTUAL problem rather than
        reporting generic staleness - a reader told 'too old' about a timestamp
        dated next year will not find the bug.
        """
        for days_ahead in (1, 365):
            with self.subTest(days_ahead=days_ahead):
                future = (self.now + timedelta(days=days_ahead)).isoformat()
                out = self._problems(future)
                self.assertIn("IN THE FUTURE", out)
                self.assertNotIn("days ago", out)

    def test_a_future_timestamp_cannot_pass_CI_at_any_point_while_it_is_future(self) -> None:
        """Pins WHY the future case matters, and states what it does NOT cover.

        The guarantee is that a future-dated timestamp cannot LAND: every run
        between the edit and that date rejects it, so the change can never go
        green. Below, an age-only bound accepts all of these instants - which is
        exactly the silent extension the P2 described - and the two-sided bound
        rejects every one of them.

        The limitation, stated rather than implied: once wall-clock passes the
        timestamp, it is indistinguishable from one written honestly on that
        day. Offline, nothing can tell those apart. The defense is that the edit
        cannot survive review or CI in the window where it would matter, not
        that a landed lie is later detectable.
        """
        future_raw = (self.now + timedelta(days=365)).isoformat()
        for days_from_edit in (0, 1, 100, 364):
            with self.subTest(days_from_edit=days_from_edit):
                run_at = self.now + timedelta(days=days_from_edit)
                age_only_would_pass = (run_at - _parse_utc(future_raw)) <= timedelta(
                    days=ISSUE_VERIFICATION_MAX_AGE_DAYS
                )
                self.assertTrue(
                    age_only_would_pass,
                    "premise: an upper-bound-only check accepts this future timestamp here",
                )
                self.assertNotEqual(
                    issue_verification_problems(future_raw, run_at),
                    [],
                    "a future-dated verification must be rejected on every run while it is "
                    "still in the future, so the edit can never land green.",
                )

    def test_unparseable_and_missing_verification_fail_closed(self) -> None:
        for value in ("", "   ", "soon", None, 20260803, "2026-13-45T00:00:00Z"):
            with self.subTest(value=value):
                out = self._problems(value)
                self.assertIn("fails closed", out)

    def test_messages_are_ascii(self) -> None:
        for value in ("2099-01-01T00:00:00Z", "2000-01-01T00:00:00Z", "nonsense"):
            for message in issue_verification_problems(value, self.now):
                message.encode("ascii")


class QuarantineRepinToolTests(unittest.TestCase):
    """--print-fingerprint is a re-pin AID, and must never launder growth.

    Any regenerate-style helper is a laundering primitive unless it refuses
    additions by set inclusion: a fix-one/add-one trade nets zero, so a net-count
    check would wave it through. There is deliberately no writer at all - the
    tool prints, a human pastes, and no path in this repo can synthesise the
    pinned block from the current tree.
    """

    # One-route PR-11a-3a emptied UNLANED_BASELINE, so a same-size swap, a raised count and a genuine shrink can no
    # longer be expressed against it. Those three properties are checked against SAMPLE_UNLANED_BASELINE, passed
    # explicitly; the committed (empty) baseline is checked to refuse ANY declaration as NEW.
    def test_tool_refuses_a_new_declaration(self) -> None:
        for baseline in (UNLANED_BASELINE, SAMPLE_UNLANED_BASELINE):
            pairs = sorted(list(baseline) + [("[Brand New Family]*", 1)])
            refusals = repin_refusals([], pairs, baseline)
            self.assertTrue(any("NEW" in r for r in refusals), refusals)

    def test_tool_refuses_any_declaration_against_the_committed_baseline(self) -> None:
        for test_case, count in SAMPLE_UNLANED_BASELINE:
            refusals = repin_refusals([], [(test_case, count)])
            self.assertTrue(any("NEW" in r for r in refusals), (test_case, refusals))

    def test_tool_refuses_a_same_size_swap(self) -> None:
        baseline = SAMPLE_UNLANED_BASELINE
        pairs = sorted(list(baseline)[1:] + [("[Brand New Family]*", baseline[0][1])])
        refusals = repin_refusals([], pairs, baseline)
        self.assertTrue(any("NEW" in r for r in refusals), refusals)

    def test_tool_refuses_a_raised_count(self) -> None:
        baseline = SAMPLE_UNLANED_BASELINE
        pairs = sorted([(baseline[0][0], baseline[0][1] + 1)] + list(baseline)[1:])
        refusals = repin_refusals([], pairs, baseline)
        self.assertTrue(any("count rose" in r for r in refusals), refusals)

    def test_tool_refuses_a_new_entry(self) -> None:
        for baseline in (UNLANED_BASELINE, SAMPLE_UNLANED_BASELINE):
            refusals = repin_refusals(
                [{"lane": VALID_LANE, "test_case": "*anything*"}], sorted(baseline), baseline
            )
            self.assertTrue(any("entries" in r for r in refusals), refusals)

    def test_tool_allows_a_genuine_shrink(self) -> None:
        baseline = SAMPLE_UNLANED_BASELINE
        self.assertEqual(repin_refusals([], sorted(baseline)[1:], baseline), [])
        lowered = sorted([(baseline[0][0], baseline[0][1] - 1)] + list(baseline)[1:])
        self.assertEqual(repin_refusals([], lowered, baseline), [])
        self.assertEqual(repin_refusals([], [], UNLANED_BASELINE), [])


def repin_refusals(entries: list, pairs: list, unlaned_baseline: tuple = None) -> list:
    """Reasons --print-fingerprint must refuse to emit new constants (against UNLANED_BASELINE by default)."""
    baseline = dict(UNLANED_BASELINE if unlaned_baseline is None else unlaned_baseline)
    entry_baseline = set(QUARANTINE_ENTRIES_BASELINE)
    refusals: list = []
    for test_case, count in pairs:
        if test_case not in baseline:
            refusals.append(
                f"unlaned_tests declaration {test_case!r} is NEW (count {count}). A newly "
                f"stranded case belongs in a lane, not in the manifest."
            )
        elif count > baseline[test_case]:
            refusals.append(
                f"unlaned_tests {test_case!r} count rose {baseline[test_case]} -> {count}."
            )
    for key in entry_keys(entries):
        if key not in entry_baseline:
            refusals.append(f"entries {key!r} is NEW; a quarantine entry is human-gated.")
    return refusals


def _print_fingerprint() -> int:
    try:
        data = load_committed_manifest()
    except ManifestUnreadable as exc:
        print(f"REFUSED: {exc}")
        return 1
    entries = data["entries"]
    pairs = unlaned_pairs(data["unlaned_tests"])
    refusals = repin_refusals(entries, pairs)
    if refusals:
        print(
            "REFUSED: --print-fingerprint re-pins a SHRINK only, decided by set inclusion "
            "(a fix-one/add-one trade nets zero and is still growth)."
        )
        for refusal in refusals:
            print(f"  - {refusal}")
        return 1
    print(f"QUARANTINE_ENTRIES_MAX = {len(entries)}")
    print(f'QUARANTINE_ENTRIES_FINGERPRINT = "{entries_fingerprint(entries)}"')
    print("QUARANTINE_ENTRIES_BASELINE = (")
    for lane, test_case in entry_keys(entries):
        print(f"    ({lane!r}, {test_case!r}),")
    print(")")
    print(f"UNLANED_MAX_DECLARATIONS = {len(pairs)}")
    print(f"UNLANED_MAX_TOTAL_COUNT = {sum(count for _, count in pairs)}")
    print("UNLANED_BASELINE = (")
    for test_case, count in pairs:
        print(f"    ({test_case!r}, {count}),")
    print(")")
    # Hashes the declarations themselves, not the pair projection printed above.
    print(f'UNLANED_FINGERPRINT = "{unlaned_fingerprint(data["unlaned_tests"])}"')
    return 0


if __name__ == "__main__":
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument("--print-fingerprint", action="store_true")
    args, rest = parser.parse_known_args()
    if args.print_fingerprint:
        raise SystemExit(_print_fingerprint())
    unittest.main(argv=[sys.argv[0], *rest])
