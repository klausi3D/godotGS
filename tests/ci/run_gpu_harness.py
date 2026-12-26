#!/usr/bin/env python3
"""
Supervisor for the Gaussian Splatting GPU test harness.

Drives the Godot test binary's --gs-gpu-test entrypoint in per-batch
subprocesses so a driver hang or GPU OOM during one batch can't corrupt
the next. Each batch is a doctest --test-case= filter set. Aggregates
per-batch results into a JSON report and returns max(batch_rc) so the
caller (baseline_qa.yml or a local developer) sees a non-zero exit
whenever any GPU test fails.

This is Phase 2B of the GPU harness rollout. The harness itself
(gs_gpu_test_runner.cpp) is Phase 2A; CI integration in baseline_qa.yml
is Phase 3.
"""

from __future__ import annotations

import argparse
import datetime
import json
import os
import re
import subprocess
import sys
from dataclasses import dataclass, field
from pathlib import Path
from typing import Optional

ROOT = Path(__file__).resolve().parent.parent.parent
DEFAULT_REPORT_PATH = ROOT / "tests" / "ci" / "gpu_harness_report.json"
DEFAULT_TIMEOUT_SECONDS = 60
REPORT_SCHEMA_VERSION = 1

# Per-stream cap on the stdout/stderr ring buffers in `_run_batch`. Module-level
# rather than a local so the audit-reconciliation tests can reproduce the real
# trim instead of hardcoding a number that could drift from this one.
#
# This is a TAIL buffer: when it overflows, the OLDEST bytes are dropped. That
# is why the per-case `[GS-GPU][NO-ASSERTS]` lines (printed as each case ends)
# can be lost while the `[GS-GPU][CASE-ASSERT-AUDIT]` marker (printed once, at
# run end) survives. Do NOT raise this to "fix" a lost-lines report: growing the
# buffer only moves the threshold, and the supervisor must stay bounded or a
# test printing in a tight loop can OOM it. The count reconciliation in `main()`
# is what makes that loss fail closed (Codex PR #696).
BUFFER_BYTES_MAX = 64 * 1024

# The line that the crash handler on Linux and macOS writes to stderr first. At the start of a line only.
CRASH_MARKER_RE = re.compile(rb"(?<=\n)handle_crash: Program crashed(?: with signal (\d+))?")
# After that line the Linux handler runs addr2line over the whole trace before it prints a frame. A batch at its limit
# gets this long, once, to finish the trace; it is red either way (#1921). Should every batch crash and use all of it,
# the harness still ends within the job's timeout-minutes in baseline_qa.yml, a test holds that.
CRASH_TRACE_SECONDS = 120
CRASH_LINES_PRINTED = 80

# Each batch maps a name to one or more doctest --test-case patterns.
# The CompositorHazard batch is the only one that has an actually-running
# test today (test_output_compositor_composite_hazard.h). The rest are
# catalogued so future [RequiresGPU] migrations land in a known batch
# without re-shaping the supervisor; they currently report "0 tests
# matched" which the supervisor treats as success (advisory) per batch.
#
# Intentionally no catch-all "*[RequiresGPU]*" batch: tests that aren't in a
# named batch stay invisible until they're added explicitly, and a wildcard
# would silently absorb every future tag family (including [Importer], which
# still cannot run here).
#
# #329 note: this comment used to claim the [SceneTree]+[RequiresGPU] cases
# "crash with an access violation because SceneTree isn't initialized". That
# diagnosis was wrong on both counts, and the hardcoded count ("26") had
# silently drifted to 28 — which is why no number is hardcoded anywhere in this
# file any more. See DEFERRED_SCENETREE_NOTE below.
@dataclass(frozen=True)
class BatchSpec:
    name: str
    filters: tuple[str, ...]
    # Optional per-batch timeout override. None = use global --timeout. Set when
    # a single batch is known to take measurably longer (or shorter) than the
    # default, so a hung batch can't burn the budget reserved for later ones.
    timeout_seconds: Optional[int] = None
    # doctest `--test-case-exclude=` patterns subtracted from `filters` (#329).
    #
    # Use ONLY to carve out cases that are known-broken and declared in
    # docs/reference/renderer_release_gate_manifest.json:deferred_requires_gpu_waivers.
    # A guard (tests/ci/test_gpu_harness_deferred_contract.py) requires every
    # exclude here to have a matching waiver entry, so an exclusion cannot be
    # used to quietly drop a case that merely became inconvenient.
    #
    # The excluded case rejoins the batch automatically once its waiver is
    # removed, which is the direction we want drift to flow.
    excludes: tuple[str, ...] = ()


BATCHES: tuple[BatchSpec, ...] = (
    BatchSpec("CompositorHazard", ("*HazardRepro*",)),
    BatchSpec("OutputCompositor", ("*OutputCompositor*][RequiresGPU]*",)),
    # #909: the "ComputeInfrastructure" batch (filter "*ComputeInfra*][RequiresGPU]*")
    # was DELETED here. All 11 [ComputeInfra] cases are null-device CPU contract tests
    # (test_compute_infrastructure.h passes nullptr as the RenderingDevice and asserts
    # the resulting error paths), none carries [RequiresGPU], so the batch structurally
    # matched 0 cases from the day it was written — a permanently-green catalogue entry.
    # Retagging the cases [RequiresGPU] was explicitly REJECTED (ADR
    # docs/architecture/adr-phase1-guard-hardening.md §5.3): it would be a false claim
    # about what they exercise AND would evict them from the strict headless
    # "GaussianSplatting [ComputeInfra]" lane in run_module_tests.py, which excludes
    # *][RequiresGPU]* and is where all 11 actually run today. Do not "restore" this
    # batch from the zero-match symptom; re-add it only when genuine GPU
    # compute-infrastructure cases exist for it to select.
    # #1165: the #643 exclusion of "Output format coercion keeps deterministic
    # defaults" is RETIRED. #643 was closed 2026-07-25 by PR #776, which made
    # create_output_textures() preserve an explicitly requested sRGB format
    # (test_tile_renderer.cpp now reads "#643 CONTRACT (resolved)"), but neither
    # this exclude nor its manifest waiver was removed, so the only sRGB
    # regression case did not execute anywhere for ten weeks. The case now runs
    # in this batch again. TileRenderer is still ADVISORY (not in
    # REQUIRED_BATCHES): promotion needs the ADR adr-phase1-guard-hardening.md
    # section 5.5 proven-green GPU run, which this change does not have.
    BatchSpec("TileRenderer", ("*TileRenderer*][RequiresGPU]*",)),
    # #744: PROMOTED to REQUIRED_BATCHES (below). #622: the `*Sort*][RequiresGPU]*`
    # filter now matches FOUR linked cases in test_gpu_sorting.h:
    #   * the #508 [GPUSortPipeline][RequiresGPU] "Instance-count overflow_flag is sticky
    #     across a skipped async readback" pipeline case (measured on an RTX 3090:
    #     1 case / 5 assertions / 4.4 s wall, CASE-ASSERT-AUDIT zero_assert=0), and
    #   * three sort-ORDER oracles retagged [GpuSort] by #622 -- "GPU Bitonic Sorting",
    #     "Radix sort factory honors 32-bit key layout" and "Radix sort 8-bit is correct
    #     at all workgroup sizes". Each asserts the GPU output against an ascending /
    #     CPU-reference order, so a deliberately-wrong sort turns this required batch RED.
    # A dedicated no-build guard, tests/ci/check_gpu_sorting_order_coverage.py, pins that
    # these order oracles are SELECTED by this batch AND still carry order assertions, so
    # neither a filter drift nor a hollowed-out oracle can silently reopen the gap.
    #
    # SCOPE: the former timing benchmark "GPU Sorting Performance" is deleted (PR-Q5, #906:
    # a CPU clock does not time GPU passes). This batch does NOT gate the
    # separate order tests in test_gpu_sorting.CPP, which remain linker-dropped
    # (KNOWN_UNLINKED, tracked by #622/#631) -- those .cpp cases are a distinct linkage
    # problem, not a filter problem.
    #
    # Wall-time: the three order oracles are small fixed-size sorts (<= 2048 elements,
    # 5 keys, 10 keys) that add negligibly to the batch, so the 60 s default still holds
    # ample headroom -- no per-batch timeout override is needed.
    BatchSpec("GpuSorting", ("*Sort*][RequiresGPU]*",)),
    # HLOD D1 resize fix: the streamed HLOD route follows each view's size (TileRenderer::provision_hlod_route) and its
    # texture ledgers (tile and compositor) track live bytes. Own batch, so the cases are not hidden in an unrelated filter.
    BatchSpec("HlodResize", ("*[HLOD][Resize][RequiresGPU]*",)),
    # The MemoryStream batch was removed with the GaussianMemoryStream class (#1763): every case it
    # selected exercised that class and was deleted with it.
    # #908: this batch matched 0 cases from its introduction until T4 -- its filter
    # needs the token BEFORE `][RequiresGPU]`, and the three test_gpu_streaming.h
    # cases carried it only in the descriptive tail (Stage-B not at all). T4 retagged
    # them [GaussianSplatting][Streaming][RequiresGPU]; first-ever execution measured
    # on an RTX 3090 (Vulkan, dev binary at fa9e86c1bf8 + the retag): 3 cases selected,
    # 48 assertions, case_assert_audit_ok, zero_assertion_cases=[], 0.965 s wall vs the
    # 60 s default (~62x headroom). "Stage-B instance depth culling toggles" passes its
    # pre-device assertions and then environment-skips at the primary-RenderingDevice
    # check (a counted #595 inventory site) -- its culling substance does not yet execute
    # under this harness's local-device bootstrap; that limit is stated here rather
    # than papered over. NOT promoted: ADR §5.5 promotion evidence is recorded AT
    # promotion, separately.
    #
    # #1763: "GPU Memory Streaming" and the #917-waived "GPU Memory Streaming
    # Performance" were deleted with the GaussianMemoryStream class they exercised, and
    # the #917 waiver and this batch's exclude went with them. Stage-B is the batch's
    # one remaining case.
    BatchSpec("Streaming", ("*[Streaming][RequiresGPU]*",)),
    # #1195: REQUIRED, coupled with the strict headless lane's GPU exclusion.
    # 2026-10-05, source 2a6929071d7: 37/37 cases, 5313/5313 assertions,
    # complete per-case audit, no hollow cases or RID leaks; 13.528s / 60s.
    # Exact binary and evidence limits: adr-advisory-lane-ledger.md (#1195).
    BatchSpec("StreamingPipeline", ("*[Streaming Pipeline]*[RequiresGPU]*",)),
    # #641: the sync-policy device-contract tests in
    # modules/gaussian_splatting/tests/test_integration.cpp. They need a real
    # local RenderingDevice, which only this harness provides; before #641 they
    # were untagged and matched no lane's filter in either run_module_tests.py or
    # here, so they had never executed once since being written. NOT in
    # REQUIRED_BATCHES: one of the two ("...main-device no-submit/no-sync
    # contract") still cannot run anywhere — it needs a main-window
    # RenderingDevice that no lane creates — so requiring a matching, executing
    # case here would encode a promise the harness cannot keep.
    BatchSpec("Integration", ("*Integration*][RequiresGPU]*",)),
    # Render route/stage cascade failure-injection coverage for #351. These tests carry no
    # subsystem bracket tag, so the batch matches on the descriptive phrase. The phrases are
    # deliberately NOT wrapped in "[...]" brackets: the manifest contract check matches with
    # fnmatch (where "[RequiresGPU]" would be a character class), while doctest treats
    # brackets literally, so only a bracket-free phrase matches identically in both.
    #
    # !! HOLLOW TODAY (#692). Measured on an RTX 3090 at ac36a783a13: this batch reports
    # `cases=4/4 asserts=0/0 status=SUCCESS`. All four cases open with
    #   `RenderingServer *rs = RenderingServer::get_singleton(); if (rs == nullptr) { return; }`
    # and they are tagged [GaussianSplatting][RequiresGPU] WITHOUT [SceneTree]. The test
    # listener creates a RenderingServer only for names containing "[SceneTree]" or
    # "[Editor]" (tests/test_main.cpp:333), so rs is ALWAYS null here and all four
    # early-return before their first CHECK. doctest counts an early return as PASSED.
    #
    # The claim this comment used to make — that these cases gate only on
    # "RenderingServer/ProjectSettings/GaussianSplatManager/RenderingDevice (all present
    # under the harness), so it runs its assertions rather than early-returning" — was
    # false from the day the batch was introduced (#418). RenderingServer is NOT present
    # under this harness without [SceneTree]. Ironically the paragraph below diagnosed
    # exactly this mechanism for the case it chose to EXCLUDE, and did not apply it to the
    # four it kept. So #351's route/stage cascade coverage has never executed here, and
    # this batch has never been evidence of anything.
    #
    # The zero-assertion gate in main() FAILS on this rather than passing silently, and that
    # gate stays. Do NOT silence it by dropping the batch from REQUIRED_BATCHES or by
    # relaxing the assertion check.
    #
    # REPAIRED in #694. Retagging alone was not enough -- it surfaced three real defects,
    # all fixed in the module rather than worked around here:
    #   1. GPUCuller pinned its visible-chunk latch at 0 on LOCAL devices forever. It
    #      assigned the pre-readback sample AFTER gs_device_utils::safe_submit(), and on a
    #      local device safe_submit() runs submit()+sync(), which dispatches the pending
    #      buffer_get_data_async callback SYNCHRONOUSLY -- so the fresh count was overwritten
    #      by the stale one every frame. The resident route could never report a visible
    #      splat, which is why raster "never ran". (The main device was unaffected, which is
    #      how it survived.) This was the "no visible splats" signature #691 left open.
    #   2. test_disable_gpu_culler() released the owning Ref while four orchestrators kept
    #      RAW pointers into the destroyed culler, so every `if (!gpu_culler)` guard saw a
    #      non-null dangling pointer and dereferenced freed memory -- the 0xC0000005.
    #   3. get_static_chunks() dereferenced the culler with no null check, crashing the
    #      resident publish path once the culler was genuinely absent.
    # The two raster cases additionally needed to bootstrap (the visible-chunk latch is
    # published a frame late, and an identical repeat frame is served from the cached
    # render) before injecting their failure, and one expected-substring typo was corrected
    # ("raster failed" never matched "raster stage failed").
    #
    # The cull case was RENAMED and narrowed: "stage results report cull/sort skipped when
    # the GPU culler is unavailable" is not constructible. FrameDeps::validate() hard-requires
    # a non-null gpu_culler (DEV_ASSERT), so no frame context -- and therefore no stage
    # result -- is ever produced for that condition, and the cull_for_view entry point that
    # does reach the unavailable branch leaves stage_metrics_valid false. The case now pins
    # the cull ROUTE contract, which is real and reachable; the stage-cascade half of #351's
    # claimed coverage for this specific condition does not exist and is reported as absent
    # rather than simulated. See the SCOPE note on the case itself.
    #
    # All four cases carry [RendererPipeline] in their tag list specifically so they do NOT
    # match RendererSceneTree's "*[GaussianSplatting][SceneTree][RequiresGPU]*" filter, whose
    # comment documents a deliberately single-case blast radius. doctest matches brackets
    # literally, so the extra tag keeps these out of that batch while [SceneTree] still gets
    # them a RenderingServer from the test listener.
    #
    BatchSpec("RendererPipeline", (
            "*Cull route publishes GPU-culler-unavailable*",
            "*Stage results report raster*",
            # One-route PR-13: the two ways a frame ends without a picture now that the chunk route is unwired.
            "*A renderer without data skips every stage by name and never enters the chunk route*",
            "*A world streamed from its file is refused by name and never enters the chunk route*",
            "*Serial instancing failure injection*",
            # #722 slice 2: the post-teardown terminal-state contract for the culler-backed
            # inline getters. Bracket-free phrase so fnmatch and doctest agree (see note above).
            "*Post-teardown culler accessors return terminal-state defaults*",
            # #906/#1123: the only two of the 38 bare-tagged test_renderer_pipeline.h cases that
            # assert anything without a RenderingServer: 4 assertions each, 10/10 under
            # --gs-gpu-test and 10/10 under --headless --test at 02bbfef3f62. Bracket-free phrases.
            "*Instance cull failures that fall through to global CPU publish global CPU routes*",
            "*Instance cull failures without fallback preserve explicit no-data skip routes*",
            # #906 (quarantine expiry, PR-Q2): twelve test_renderer_pipeline.h host/cull/sort cases that returned on a
            # null RenderingServer in every lane. Retagged [RendererPipeline][SceneTree] (as #694 did for the four
            # above), they get the listener's RenderingServer under --gs-gpu-test and assert; their precondition skips
            # are FAILs now. Four failed once they ran and were fixed (telemetry read after the frame closes, the
            # #1528 lod[1] repurpose, the forced re-sort on a camera-stable frame, the refused-fallback payload).
            # Bracket-free exact phrases.
            "*Global CPU cull telemetry overrides retired legacy disabled route state*",
            "*Instanced render skips callbacks when readiness preconditions fail*",
            "*Instance buffer upload uses the published renderer-side remap*",
            "*Instance buffer upload keeps low-32-bit-colliding submission ids on distinct dense slots*",
            "*Upload processing rescues stranded async pack work*",
            "*Global CPU cull telemetry ignores missing registered legacy buffer state*",
            "*Strict global sort forces a real CPU sort when the camera-stable fallback buffer is missing*",
            "*Camera-stable frame without a reusable sorted buffer forces a real sort when strict sort is disabled*",
            "*Strict global sort refuses unsorted CPU fallback when positions are unavailable*",
            "*CPU fallback publishes unsorted cull order when positions are unavailable and strict sort is disabled*",
            "*Camera-stable instance path never publishes identity fallback*",
            "*Cached render reuse requires cached depth when depth validation is requested*",
            # #906 (quarantine expiry, PR-Q5): the two of the former [GaussianSplatting][RequiresGPU] catch-all cases that
            # do not test the chunk route. Bracket-free exact phrases.
            "*Clearing a resident instance contract frees tracked resident atlas buffers*",
            "*Renderer teardown reaches zero owned GPU resources before device manager shutdown*",
            # #1667 item 1: force_cpu_sort is refused only where the instance pipeline sorts (has_sort_buffers), not on
            # every published contract. Bracket-free exact phrase.
            "*Forced CPU sort runs when a published instance contract cannot sort*",
    ), timeout_seconds=180),
    # Lifetime batch: the renderer/RID leak + shutdown-lifetime proof scenarios that
    # carry #352's "zero rid_leak_bytes" evidence. Re-enabled now that the --gs-gpu-test
    # runner starts WorkerThreadPool (issue #392 fix in gs_gpu_test_runner.cpp), so the
    # GPU scenarios run their assertions instead of skipping via
    # REQUIRE_WORKER_THREAD_POOL(). Bracket-free phrases (fnmatch treats [tags] as char
    # classes). The host-only stringname_orphans + monotonicity scenarios and the
    # no-device failed_init scenario run on the module-test lane, not here.
    BatchSpec("Lifetime", (
            "*renderer_instance lifetime proof*",
            "*scene_director_reload lifetime proof*",
            "*asset_attach_detach lifetime proof*",
            "*tile_shader_recompile frees old shaders*",
            # #907/#1123: the memory validator's reset contract (test_memory_leak_detection.h). It
            # asserts only on a real device (0 assertions under --headless --test), so a GPU batch
            # is its only lane; Lifetime is its natural, required home. Bracket-free exact phrase.
            "*Memory validator reset clears all tracked state*",
            # #907 (quarantine expiry 2026-12-30, PR-Q1): the device-ownership, buffer-lifetime and
            # memory-leak cases. They asked only the RenderingServer for a device, which this harness
            # does not provide, so they returned with 0 assertions everywhere; they now take a local
            # device from the runner's RenderingDevice (gs_test_create_local_rendering_device /
            # ScopedFallbackRD) and FAIL without one. Lifetime is their home because it is required
            # (hollow cases and RID leaks fail it). Bracket-free exact phrases.
            "*RenderDeviceManager blocks untracked free path*",
            "*RenderDeviceManager rejects foreign re-track for typed RID*",
            "*RenderDeviceManager keeps owned RID semantics across passive re-track*",
            "*RenderDeviceManager exposes owned and borrowed resource counts*",
            "*RenderDeviceManager shutdown clears stale ownership state*",
            "*RenderDeviceManager diagnostics use stable device instance IDs*",
            "*RenderDeviceManager frees tracked auto-free resource via free_owned_resource*",
            "*GPU memory leak detection*",
            # #1763: the two GPUBufferManager cases (partial-allocation cleanup and the
            # allocate_gaussian_buffer branches, #906 PR-Q5) were deleted with the class.
    )),
    # ------------------------------------------------------------------
    # #329: the [SceneTree]+[RequiresGPU] corpus, which until now executed in
    # NO lane at all — excluded from every headless lane in run_module_tests.py
    # and matching none of the named batches above.
    #
    # Two harness bugs (both fixed in gs_gpu_test_runner.cpp, not worked around
    # here) were keeping them out:
    #
    #   1. `gs_gpu_test_main` never called DisplayServerMock::register_mock_driver().
    #      The globally-registered GodotTestCaseListener DOES build a SceneTree for
    #      these cases, but it first looks for a DisplayServer driver named "mock";
    #      finding none it created nothing, then called RenderingServerDefault::init()
    #      with no DisplayServer behind it -> null deref in RendererCompositor::create.
    #      That — not "SceneTree isn't initialized" — was the access violation.
    #   2. Teardown order destroyed the RenderingDevice before module
    #      uninitialization freed renderer GPU resources through it. Cases ran
    #      green and crashed on the way out.
    #
    # Filters are the literal tag triples (doctest treats brackets literally),
    # so a newly added [SceneTree] GPU case joins the right batch automatically
    # instead of silently landing nowhere — the failure mode this issue is about.
    #
    # NOT in REQUIRED_BATCHES yet: some cases are still genuinely broken and are
    # excluded below, each with a waiver in the release-gate manifest. Promote
    # these to required once the waiver list is empty (see #329 follow-ups).
    #
    # No count is written here on purpose — that is exactly the "26 that had
    # silently become 28" drift this file already warns about below. Ask the
    # source instead:
    #   python tests/ci/test_gpu_harness_deferred_contract.py --print-summary
    #
    # timeout_seconds=180 (#677). This batch is the largest in the harness: 18
    # executing cases at ~2.4-2.9 s each is ~45 s of case time, and the runner's
    # RenderingDevice bring-up/teardown adds ~35 s, for ~82 s wall measured on
    # ccbef8cc482 (RTX 3090). Under the 60 s default it was cut off mid-run at
    # exactly 9 of 18 cases with rc=124 and no doctest summary line — so half the
    # corpus #329/#660 landed was still not executing, and the batch's parsed
    # totals read 0/0. It is a BUDGET problem, not a hang: given enough time the
    # batch completes cleanly (18/18 passed, 175/175 assertions, Status: SUCCESS).
    # 180 s leaves ~2.2x headroom for a loaded CI runner. Do NOT raise this to
    # paper over a genuine hang — a hang must be diagnosed, not budgeted.
    # No excludes: the whole [Node][SceneTree][RequiresGPU] corpus executes.
    #
    # "Shared renderer hides node-local debug settings" and "Shared renderer
    # preserves local painterly and color grading state" were excluded here until
    # they were fixed as genuine PRODUCT bugs (P2 shared-renderer gating): the
    # peer-set convergence hook in GaussianSplatNode3D and the painterly P2 gate
    # in GaussianSplatNodeRendererHelper::apply_renderer_settings.
    #
    # The last four exclusions were removed in the #329 waiver-reduction pass.
    # All four were TEST defects, not product defects:
    #   * "instance buffer drops hidden nodes", "Scene sphere effectors build
    #     per-instance selection masks" and "instance buffer tracks per-node
    #     opacity" all matched instance rows by translation_x, which is the NODE
    #     transform origin (gaussian_splat_scene_director.cpp:1705), while
    #     offsetting the splat inside the asset and never calling set_position.
    #     Every lookup therefore missed: one case asserted 0 == 0 vacuously, one
    #     crashed the batch by indexing with -1 (#656), and one silently
    #     early-returned past all of its assertions while reported green.
    #   * "full-fidelity override only follows attached assets" set a
    #     full-fidelity asset ACTIVE in both halves, which short-circuits
    #     _renderer_requests_conservative_full_fidelity_runtime
    #     (gaussian_splat_renderer.cpp:136-139) before the director is consulted,
    #     so the two halves were indistinguishable to the predicate.
    #   * "ignores hidden full-fidelity assets" asserted the OPPOSITE of the
    #     documented no-flicker contract (gaussian_splat_renderer.cpp:150-153)
    #     and is now "full-fidelity collection ignores node visibility".
    # A third, independent defect was found in the two full-fidelity cases: they
    # set visibility_threshold to 0.2f, which set_visibility_threshold clamps to
    # 0.1f (render_quality_orchestrator.cpp:242), so the read-back assertion was
    # unsatisfiable regardless of the override.
    # Each fix was mutation-checked: reverting the pinned behaviour fails the case.
    #
    # timeout_seconds raised 180 -> 300 with this change. The batch grew from 18
    # to 22 executing cases (175 -> 285 assertions) and measured 127.7 s, 133.8 s
    # and 153.3 s wall across three consecutive runs on an RTX 3090. Against the
    # slowest observed run, 180 s was only 1.17x -- under the 1.5x floor the
    # NodeSceneTree budget guard in test_gpu_harness_deferred_contract.py encodes,
    # and squarely in #677 silent-truncation territory on a loaded runner. 300 s
    # is ~1.96x. This is a re-budget for genuinely more work, NOT headroom for a
    # hang: every one of the cases completes and the batch reports N/N.
    #
    # #831 added one case: 23 cases / 297 assertions, measured 86.2 s and 92.9 s
    # wall on an RTX 3090, so the 300 s budget is still ~3.2x on a quiet box.
    BatchSpec("NodeSceneTree", ("*[Node][SceneTree][RequiresGPU]*",), timeout_seconds=300),
    # #719/#745: the resident quantization case (renamed by #1118 to "Explicit resident route
    # publishes the resident instance contract for quantized data and renders") is no longer
    # excluded. Its two render-output assertions (has_rendered_content() == true and
    # get_visible_splat_count() > 0) now PASS on a real device (RTX 3090, Vulkan). The
    # published resident quantized contract was always correct (measured: atlas holds 1 splat,
    # asset_meta/chunk_meta/instance all consistent, max_chunk_splats=1 is the honest atlas
    # state). Post-#716 the cull latch resolves on the local-device route, so the sole remaining
    # blocker was a TEST FIXTURE bug: the fixture placed its single atlas splat at x=20, outside
    # the camera frustum (camera at (0,0,5) looking down -Z), so depth_compute per-splat-culled
    # it and the atlas rendered nothing. Placing the splat in-frustum (offset 0.0f) makes the
    # resident quantized path render -- the module's first has_rendered_content() == true proof
    # under --gs-gpu-test. Mutation-verified: reverting the splat off-screen re-fails exactly the
    # two render-output assertions.
    #
    # timeout_seconds=180 added when WorldSceneTree was PROMOTED to REQUIRED (#724). It
    # previously carried no per-batch override and fell back to the 60 s global default. Its
    # worst observed CI wall was 38.2 s (green master run 29818964659; 19.1 s on the quieter
    # 29806293610), which under 60 s is only 1.57x -- below the 1.5x floor the NodeSceneTree
    # budget guard encodes, and in #677 silent-truncation territory on a loaded runner. A
    # REQUIRED batch that times out FAILS the gate, so promoting it on the 60 s default would
    # have manufactured exactly the CI noise #724 warns against. 180 s matches its sibling
    # [SceneTree] batches (RendererSceneTree, SceneDirectorSceneTree) and gives ~4.7x over that
    # 38.2 s. This RAISES a budget for a genuinely-sized batch; it lowers no threshold. After
    # #745 un-excluded the resident case above, the batch runs one additional case (5 total);
    # 180 s remains conservative headroom.
    BatchSpec("WorldSceneTree", ("*[World][SceneTree][RequiresGPU]*",), timeout_seconds=180),
    # #1716: the "route budget:" cases (test_hlod_route_budget_gpu.cpp) left WorldSceneTree: same tags plus [RouteBudget], so
    # its filter no longer matches them. Together the 94 cases ran into the 180 s limit in CI run 49894846034, where 13 of them
    # never started; the limit was not raised. Measured on an RTX 3090 (Vulkan) before the split, summed case times: these 41
    # cases ~31 s, the 53 that stay ~28 s. Required (below), as the cases were in WorldSceneTree. The contract test
    # (test_gpu_harness_deferred_contract.py) pins that each of them runs in this batch and in no other.
    BatchSpec("RouteBudgetSceneTree", ("*[RouteBudget][SceneTree][RequiresGPU]*",), timeout_seconds=180),
    # The "streamed promise:" cases (test_hlod_streamed_promises.cpp) left WorldSceneTree the same way, with [StreamedPromise]:
    # its 88 cases took 148 s of the 180 s in CI run 51676824779. The limit was not raised. Measured on an RTX 3090 (Vulkan),
    # summed case times: these 24 cases ~96 s, the 64 that stay ~84 s. Required (below), and pinned by the same contract test.
    BatchSpec("StreamedPromiseSceneTree", ("*[StreamedPromise][SceneTree][RequiresGPU]*",), timeout_seconds=180),
    # The "record storage:" cases (#1727, test_hlod_streamed_promises.cpp) never ran in RouteBudgetSceneTree on master: its 51 cases took
    # 117 to 159 s of the 180 s on the CI runner. The limit was not raised. Required (below), and pinned by the same contract test.
    BatchSpec("RecordStorageSceneTree", ("*[RecordStorage][SceneTree][RequiresGPU]*",), timeout_seconds=180),
    # Two filters, not one, because doctest treats "[" and "]" literally: a case
    # tagged [SceneDirector][WorldSubmission][SceneTree][RequiresGPU] does NOT match
    # "*[SceneDirector][SceneTree][RequiresGPU]*". The world-submission cases in
    # test_scene_director_submission_scaffolding.h carry that extra bracket, so
    # without the second filter they would carry a [RequiresGPU] tag while matching
    # no batch — i.e. they would move from "vacuously green in the strict lane" to
    # "stranded", which is not an improvement. Adding the tag order here rather than
    # flattening the test names keeps [WorldSubmission] usable as a tag.
    #
    # timeout_seconds=180. This batch grew from 2 executing cases (17 assertions,
    # 12.6 s wall) to 12 (166 assertions, 73.3 s wall measured on 7c350507f51,
    # RTX 3090) when ten renderer-dependent cases were retagged out of the strict
    # [SceneTree] lane, where they had been early-returning past every assertion.
    # Under the 60 s default the batch was cut off with rc=124 and no doctest
    # summary, so its parsed totals read 0/0. Verified a BUDGET problem, not a
    # hang: given no timeout the same filter completes cleanly. Do NOT raise this
    # to paper over a genuine hang -- a hang must be diagnosed, not budgeted.
    #
    # #675 added two device-backed world-submission cases (cross-scenario eviction
    # restore, arbitration-rejection end state). Re-measured on 91a03b83efe + that
    # change, RTX 3090: 14/14 cases, 206/206 assertions, 76.9-100.9 s wall across
    # runs (run-to-run variance on this batch is large -- device bring-up
    # dominates). Against the slowest observed 100.9 s, 180 s is ~1.78x, still
    # clear of the >=1.5x headroom the NodeSceneTree budget guard in
    # test_gpu_harness_deferred_contract.py encodes as the minimum.
    BatchSpec("SceneDirectorSceneTree", (
            "*[SceneDirector][SceneTree][RequiresGPU]*",
            "*[SceneDirector][WorldSubmission][SceneTree][RequiresGPU]*",
    ), timeout_seconds=180),
    # The filter is deliberately narrow: only cases carrying exactly
    # [GaussianSplatting][SceneTree][RequiresGPU] join it, and a new case joining
    # that tag triple is a deliberate opt-in to this batch rather than an
    # accident. Members: (#1054/#1063) the
    # band-1 SH reference readback in test_sh_encoding.h (moved to
    # RouteSHSceneTree with #1618), (#1089/#1095) the
    # shadow-atlas fail-closed readback in test_shadow_pass_isolation.h, and (#1084)
    # the performance-overlay live-values case in test_performance_overlay.h. Measured ~16 s end to end on an RTX 3090 (device bring-up
    # dominates); 180 s is ~11x, comfortably clear of the >=1.5x headroom the
    # budget guard in test_gpu_harness_deferred_contract.py encodes as the
    # minimum, and consistent with the other SceneTree batches' budgets.
    BatchSpec("RendererSceneTree", (
            "*[GaussianSplatting][SceneTree][RequiresGPU]*",
    ), timeout_seconds=180),
    # #1618 (one-route PR-11a-2c): the SH colour readbacks (test_sh_encoding.h Band-1 and Partial
    # prefixes, test_ply_sh_degree_stride.h PLY degree 1/2) draw every payload through the one
    # route, one fresh scene per render, and the #1618 order case repeats the orders that were
    # red. They left RendererSceneTree (same tags plus [SHRoute], so its filter no longer matches
    # them) because together they need ~100 s: in RendererSceneTree the batch measured ~182 s,
    # over its 180 s budget, and the budget was not raised. Measured on an RTX 3090, Vulkan, dev
    # binary: 4 cases, 293 assertions, 99.5 s (18.4 + 23.9 + 36.4 + 20.7 s); 180 s is ~1.8x,
    # clear of the >=1.5x headroom floor. The doctest order of the filter is the source order
    # (PLY, then Band-1, then Partial, then the order case), so the batch itself is one process
    # drawing PLY -> Band-1 -> Partial. Required (below), as these cases were in RendererSceneTree.
    BatchSpec("RouteSHSceneTree", (
            "*[GaussianSplatting][SHRoute][SceneTree][RequiresGPU]*",
    ), timeout_seconds=180),
    # PR-11a-3a (one-route ADR section 12.7): the ten bare-renderer cases of test_renderer_pipeline.h and
    # test_render_validation.h that drew through path (b) and never ran ("Rendering server unavailable", 0 assertions;
    # quarantined until PR-11a-3) draw through the one route on a real present target (gs_test_route_render.h) and
    # carry [RoutePipeline][SceneTree]. Their own batch keeps RendererSceneTree's 180 s budget: every case warms a
    # fresh scene up. Measured on an RTX 3090, Vulkan, dev binary (86548eb02a5 + PR-11a-3a): 10 cases,
    # 124 assertions, 21.1 s; 180 s is ~8.5x, clear of the >=1.5x headroom floor.
    BatchSpec("RoutePipelineSceneTree", (
            "*[GaussianSplatting][RoutePipeline][SceneTree][RequiresGPU]*",
    ), timeout_seconds=180),
)

# Batches whose filter MUST resolve to at least one matching doctest test case
# for the supervisor to report success. Without this, a test rename or removal
# can silently zero-out a batch — doctest exits 0 with `0 test cases matched`,
# the supervisor sees `max_rc == 0 && parsed_failures == 0` and passes the gate,
# and the visual gate effectively stops running while still showing green in CI.
#
# CompositorHazard is the canonical regression test for the #256 black-blocks
# hazard (the entire reason for the scratch-copy path and this harness). If its
# filter ever stops matching, the gate must fail loudly rather than greenly
# skip — anyone touching the renderer should see immediate signal.
#
# RendererPipeline carries #351's route/stage cascade failure-injection coverage
# (resident, streaming, serial). It is required so a rename/removal of those tests
# fails the gate loudly instead of silently dropping the route-contract coverage.
#
# Lifetime carries #352's renderer GPU-resource leak / shutdown-lifetime proof
# (renderer_instance, scene_director_reload, asset_attach_detach, tile_shader_recompile).
# It is required (allow_rid_leaks=false in the manifest) so a leak regression — or a
# rename/removal of the scenarios — fails the gate loudly: this batch IS the
# "candidate GPU harness report includes zero rid_leak_bytes for required batches"
# evidence #352 demands. Runnable now that the runner starts WorkerThreadPool (#392).
# #724: OutputCompositor, RendererSceneTree, WorldSceneTree and SceneDirectorSceneTree
# were promoted from advisory. Each ran >0 cases with >0 assertions and — decisively —
# ZERO hollow (0-assertion) cases on green master run 29818964659 (real RTX 3090 binary,
# commit 3631a162ff7): case_assert_audit_ok=true and zero_assertion_cases=[] for all four.
# A batch with a hollow case is itself vacuous, so that check gated the promotion.
#
# Wall-time headroom recorded AT PROMOTION (worst observed green-master wall vs budget),
# so a future timeout bump is visibly a budget decision rather than an erosion of a guard:
#   OutputCompositor         6.2 s / 60 s  (default)  = 9.7x   (3 cases,  140 asserts)
#   RendererSceneTree       20.3 s / 180 s (override) = 8.9x   (1 case,    16 asserts)
#   WorldSceneTree          38.2 s / 180 s (override) = 4.7x   (4 cases,   40 asserts)
#                           (timeout_seconds raised 60->180 with this promotion; the
#                            60 s default gave only 1.57x — see the BatchSpec comment)
#   SceneDirectorSceneTree 102.2 s / 180 s (override) = 1.76x  (14 cases, 206 asserts)
# This makes ~402 previously-advisory GPU assertions blocking, and — via the #695/#696
# per-case audit in main() — subjects every one of their cases to the hollow-required-case
# gate too, so a regression that silently emptied a case would fail loudly.
#
# NodeSceneTree is DELIBERATELY NOT promoted (#724). It is the largest batch (23 cases /
# 293 assertions: 281 on master after #708/PR #843 converted four size-then-index sites
# to guard-then-FAIL, which record nothing on the success path, plus +1 case / +12
# assertions from #831) and its wall time swings hard on this shared, self-hosted runner:
# 76.5 s (quiet, run 29806293610), 134.8 s (run 29818964659), and 189.2 s in the run
# #724 cites — the last is only 1.59x under the 300 s budget, right at the 1.5x floor,
# and #630 has PROVEN ~2x timing swings on this box under concurrent builds. Promoting a
# batch one contended run from its timeout turns a real regression signal into CI noise
# (#630), and noisy required gates get waived — which is how coverage is lost permanently.
# It stays advisory until its wall time is consistently well under budget across several
# quiet green master runs, or #630 removes the contention variance. This is a deliberate
# non-promotion, not an oversight. (Streaming is also NOT promoted: it runs the one
# remaining #908-retagged [Streaming] case (Stage-B; the other two were deleted with
# GaussianMemoryStream, #1763), but it has no proven-green promotion evidence ADR §5.5 requires —
# >0 cases, >0 assertions, case_assert_audit_ok, zero hollow cases, recorded wall-time
# headroom — recorded AT promotion on this runner.
# GpuSorting is NOT empty — its `*Sort*][RequiresGPU]*`
# filter matches the #508 `[GPUSortPipeline][RequiresGPU]` sticky-overflow test AND, since #622,
# the three [GpuSort] sort-ORDER oracles in test_gpu_sorting.h — so it carries real, asserting
# GPU coverage of sort-order correctness. It is REQUIRED (added #744, see the set below).)
REQUIRED_BATCHES: frozenset[str] = frozenset({
    "CompositorHazard",
    "RendererPipeline",
    "Lifetime",
    "OutputCompositor",
    "RendererSceneTree",
    # #1618: the SH colour readbacks moved here from RendererSceneTree (required); the move keeps
    # the empty-batch, hollow-case and RID-leak checks. Local evidence (RTX 3090, Vulkan): 4 cases,
    # 293 assertions, no hollow case.
    "RouteSHSceneTree",
    # PR-11a-3a: the ten path (b) cases on the one route; required, so a rename or an emptied filter fails the gate.
    "RoutePipelineSceneTree",
    "StreamingPipeline",  # #1195: every device-dependent Streaming Pipeline case must execute
    "WorldSceneTree",
    # #1716: moved out of WorldSceneTree (required); the move keeps the empty-batch, hollow-case and RID-leak checks.
    "RouteBudgetSceneTree",
    # Moved out of WorldSceneTree as well; the same checks stay.
    "StreamedPromiseSceneTree",
    # #1727: a batch of its own from the start, with the same checks.
    "RecordStorageSceneTree",
    "SceneDirectorSceneTree",
    "GpuSorting",  # #744: gates the #508 [GPUSortPipeline] overflow-sticky case (see BatchSpec note)
    # HLOD D1 resize fix: the provisioning/ledger cases formerly rode in GpuSorting (required); moving them to their own batch
    # must not drop the empty-batch, hollow-case and RID-leak checks. Local evidence at promotion (RTX 3090, Vulkan, functional
    # only): 2 cases, 130 assertions, no hollow case.
    "HlodResize",
})

# #329: the deferred-case count is DERIVED, never hardcoded.
#
# The previous version of this file stated "26 [SceneTree]+[RequiresGPU] tests
# deferred" in a prose comment. The corpus grew to 28 and nothing noticed,
# because a number in a Python comment is not checked by anything. Both the
# count and the identity of every still-deferred case now come from
# docs/reference/renderer_release_gate_manifest.json:deferred_requires_gpu_waivers,
# which tests/ci/test_gpu_harness_deferred_contract.py cross-checks against the
# real test corpus and against the `excludes` above.
#
# Ask the source, not this comment:
#   python tests/ci/test_gpu_harness_deferred_contract.py --print-summary
DEFERRED_SCENETREE_NOTE = (
    "The [SceneTree]+[RequiresGPU] corpus runs in the NodeSceneTree / WorldSceneTree / "
    "RouteBudgetSceneTree / StreamedPromiseSceneTree / RecordStorageSceneTree / SceneDirectorSceneTree batches. Cases still deferred are exactly the BatchSpec.excludes "
    "entries, each of which must carry a waiver in "
    "docs/reference/renderer_release_gate_manifest.json:deferred_requires_gpu_waivers."
)

# Validate at import time that every required batch name actually exists in
# BATCHES — without this, renaming a batch but forgetting to update the
# REQUIRED_BATCHES set would silently green the gate for selections that
# don't include the (now-vanished) required name. Hard error at import time
# is preferable to a silently broken safety net at runtime.
assert REQUIRED_BATCHES <= {spec.name for spec in BATCHES}, (
    f"REQUIRED_BATCHES references unknown batches: "
    f"{REQUIRED_BATCHES - {spec.name for spec in BATCHES}}"
)

# Matches the listener line emitted by gs_gpu_test_runner.cpp:
#   `[GS-GPU][RID-LEAK?] bytes=N test=advisory`
# The listener can't call CHECK_MESSAGE (doctest reporters run outside test
# assertion context), so leaks surface as stdout lines. We scrape them here
# and fold into the gate decision.
RID_LEAK_RE = re.compile(r"\[GS-GPU\]\[RID-LEAK\?\] bytes=(\d+)")

# #695: per-case execution audit emitted by the same listener.
#
#   `[GS-GPU][NO-ASSERTS] test=<case name>`   -- one per case that ran and
#                                                evaluated ZERO assertions
#   `[GS-GPU][CASE-ASSERT-AUDIT] started=N zero_assert=M`  -- once per process
#
# WHY this exists instead of reading doctest's "N skipped" column: that column
# is `numTestCases - numTestCasesPassingFilters` (thirdparty/doctest/doctest.h
# :6307), i.e. the whole registered corpus minus the cases this batch's
# `--test-case=` filter selected. Every batch selects a handful out of ~2008, so
# it reads ~2004 on every green run and can never be zero. It measures FILTER
# REACH, not runtime skipping. A case that started and asserted nothing --
# an early return past its checks, which doctest counts as PASSED -- is
# invisible there and is exactly the hollow-coverage signal the release gate
# needs (#690, #692).
#
# The AUDIT line is a fail-closed presence marker: the NO-ASSERTS signal is
# carried by the absence of lines, and absence is also what a deleted listener
# or an older binary produces. Requiring the marker means the producer must
# affirmatively say "I looked", closing the same laundering-by-deletion path
# `supervisor_exit` closes in check_renderer_release_gates.py.
NO_ASSERTS_RE = re.compile(r"\[GS-GPU\]\[NO-ASSERTS\] test=(.+?)\s*$", re.MULTILINE)
CASE_ASSERT_AUDIT_RE = re.compile(
    r"\[GS-GPU\]\[CASE-ASSERT-AUDIT\] started=(\d+) zero_assert=(\d+)"
)

# #906/#907: telling an EXPLICIT environment skip apart from a silent early return.
#
# Both finish with zero assertions and both are scored PASSED by doctest, so the
# listener's `[GS-GPU][NO-ASSERTS]` line is printed for each. The only thing that
# separates them is what the case said before it returned. The repo's skip
# convention is a doctest MESSAGE carrying the `GS_ENV_SKIP:` token (or, for the
# not-yet-converted legacy sites, prose that BEGINS with "Skipping"/"Skipped");
# see modules/gaussian_splatting/tests/test_macros.h:GS_ENV_SKIP and the shape
# contract in tests/ci/check_environment_skip_marker.py.
#
# This pattern is the SAME detector run_module_tests.py uses for its headless
# lanes (DOCTEST_SKIP_MARKER_RE there). It is restated rather than imported so the
# supervisor stays a standalone script on the CI runner; tests/ci/
# test_gpu_harness_deferred_contract.py fails if the two ever differ, so the shape
# contract still changes in one place.
_ANSI_ESCAPE = r"(?:\x1b\[[0-9;]*[A-Za-z])*"
DOCTEST_SKIP_MARKER_RE = re.compile(
    rf"MESSAGE{_ANSI_ESCAPE}:[ \t]*{_ANSI_ESCAPE}[ \t]*"
    rf"(?:{re.escape('GS_ENV_SKIP:')}|(?i:Skipp?(?:ing|ed))\b)"
)
# Attributing a skip MESSAGE to its case. doctest's ConsoleReporter writes one
# output block per case that logs anything (ConsoleReporter::logTestStart,
# thirdparty/doctest/doctest.h): a separator line of '=', the case's file(line),
# `TEST CASE:  <name>`, then that case's messages, up to the next separator. A
# case's skip MESSAGE is therefore inside the block that carries its own name.
#
# The block is found BY NAME, not by its position relative to the listener's
# `[GS-GPU][NO-ASSERTS]` line. On the real binary the two are not interleaved:
# the listener's lines go out through Godot's print_line and doctest's report
# arrives after all of them (captured in tests/ci/fixtures/
# gpu_harness_zero_assert_sample.txt, from the dev binary at this change's base).
#
# Fail-closed direction: a case whose block is missing (never logged, or trimmed
# off the front of the stdout ring buffer) gets no skip credit and is counted as
# vacuous.
TEST_CASE_HEADER_RE = re.compile(
    rf"^{_ANSI_ESCAPE}TEST CASE:[ \t]*{_ANSI_ESCAPE}(?P<name>[^\r\n]*?)[ \t]*\r?$",
    re.MULTILINE,
)
# What ends a case's block: doctest's next separator, or its run summary.
DOCTEST_BLOCK_END_RE = re.compile(
    rf"^{_ANSI_ESCAPE}(?:={{20,}}|\[doctest\] )", re.MULTILINE
)


def _skip_marked_cases(stdout: str) -> set[str]:
    """Names of cases whose own doctest output block carries a skip marker."""
    marked: set[str] = set()
    for header in TEST_CASE_HEADER_RE.finditer(stdout):
        end = DOCTEST_BLOCK_END_RE.search(stdout, header.end())
        block = stdout[header.end():end.start() if end else len(stdout)]
        if DOCTEST_SKIP_MARKER_RE.search(block):
            marked.add(header.group("name"))
    return marked


# A failing doctest assertion: `<file>:<line>: ERROR: CHECK( ... ) is NOT correct!`, on MSVC `<file>(<line>): ERROR: ...`.
# Its values and logged messages follow up to the next empty line. Engine errors carry no such file prefix.
FAILED_ASSERTION_RE = re.compile(r"^\S.*?[:(]\d+\)?: (?:FATAL )?ERROR: ")
FAILURE_LINES_MAX = 100
FAILURE_LINE_LENGTH_MAX = 500


class FailureLines:
    """The failing cases of one batch with their assertions, read while the output streams by.

    The ring buffer in `_run_batch` and the 4 KiB tail in the report both drop the oldest output, which is where the
    first failure stands. Bounded itself: FAILURE_LINES_MAX lines, the rest is counted. It decides nothing.
    """

    def __init__(self) -> None:
        self.lines: list[str] = []
        self.dropped = 0
        self._pending = b""
        self._case: Optional[str] = None
        self._in_assertion = False

    def feed(self, chunk: bytes) -> None:
        *complete, self._pending = (self._pending + chunk).split(b"\n")
        for raw in complete:
            self._line(raw)
        self._pending = self._pending[:4096]  # A line without an end must not grow without a bound.

    def finish(self) -> list[str]:
        self._line(self._pending)
        self._pending = b""
        return self.lines + ([f"... and {self.dropped} more line(s)"] if self.dropped else [])

    def _line(self, raw: bytes) -> None:
        line = re.sub(_ANSI_ESCAPE, "", raw[:4096].decode("utf-8", errors="replace")).rstrip()
        if header := TEST_CASE_HEADER_RE.match(line):
            self._case, self._in_assertion = header.group("name"), False
        elif FAILED_ASSERTION_RE.match(line):
            if self._case is not None:
                self._keep(f"FAILED CASE: {self._case}")
                self._case = None  # Name it once.
            self._in_assertion = True
            self._keep(f"  {line}")
        elif not line or DOCTEST_BLOCK_END_RE.match(line):
            self._in_assertion = False
        elif self._in_assertion:
            self._keep(f"  {line}")

    def _keep(self, line: str) -> None:
        if len(self.lines) < FAILURE_LINES_MAX:
            self.lines.append(line[:FAILURE_LINE_LENGTH_MAX])
        else:
            self.dropped += 1


class CrashTrace:
    """The crash report of the engine, read while stderr streams by (#1921).

    It keeps the 4 KiB before the crash line and what follows it, BUFFER_BYTES_MAX in all: the FIRST bytes, because
    the frames that matter stand at the beginning of the trace.
    """

    def __init__(self) -> None:
        self.crashed = False
        self.signal: Optional[int] = None
        self._data = b"\n"  # The first line has a start as well.

    def feed(self, chunk: bytes) -> None:
        self._data += chunk
        if not self.crashed:
            # Only up to the last complete line, so that the number of the signal is not cut in two.
            match = CRASH_MARKER_RE.search(self._data, 0, self._data.rfind(b"\n") + 1)
            if match:
                self.crashed = True
                self.signal = int(match.group(1)) if match.group(1) else None
                self._data = self._data[max(0, match.start() - 4096) :]
            else:
                self._data = self._data[-8192:]
        if self.crashed:
            self._data = self._data[:BUFFER_BYTES_MAX]

    def finish(self) -> str:
        self.feed(b"\n")  # A last line without an end counts as well.
        return self._data.decode("utf-8", errors="replace").rstrip() if self.crashed else ""


# #906/#907: zero-assertion cases in ADVISORY batches that are tolerated anyway.
#
# Shrink-only, issue-linked allowlist of "Batch/case name" -> tracking issue URL.
# Every entry is a case that is in a lane TODAY and finishes with zero assertions
# and no explicit skip. The gate below fails on any OTHER such case, so a new
# vacuous case cannot join a lane unnoticed. tests/ci/
# test_gpu_harness_deferred_contract.py compares the set against its own value at the
# immutable review base (merge-base, read with git; fails closed without one):
# entries may be removed, never added. Keep it a plain dict literal of string
# constants, read only as `key in ...` / `...[key]`: that test parses BOTH the base
# and the current copy with ast (it never imports this file for the check) and fails
# on anything it cannot read statically or anything that could rebind or mutate it.
#
# It is EMPTY. A full run of every batch on a dev binary built at ab74e332aa8
# (RTX 3090, Vulkan) found 106 cases, one with zero assertions, and that one
# skips explicitly ("Integration": the main-device sync-policy case, #641). Keep
# it empty: a case that becomes vacuous should be fixed to assert, or leave the
# batch.
VACUOUS_CASE_ALLOWLIST: dict[str, str] = {}


# Matches the per-scenario lifetime line emitted by the lifetime-proof fixture
# (modules/gaussian_splatting/tests/test_renderer_lifetime_proof.h):
#   `[GS-LIFETIME] {"scenario":"renderer_instance","passed":true,...}`
# A skipped scenario (RendererLifetimeFixture::mark_skipped) and a
# scope-exited-without-finalize (crashed_or_aborted) BOTH emit this line with
# `"passed":false` while doctest still counts the test case as PASSED (a skip
# raises no failed assertion). For a REQUIRED batch that means a scenario could
# silently stop exercising its path — hollow coverage, the same class as the
# #418 streaming-leg finding — yet satisfy the doctest-rc / empty-batch / leak
# gate. We scrape these lines here and treat any non-passing required-batch
# scenario as a gate failure (Codex PR #419 Finding 2). This mirrors the
# manifest's gpu_harness_policy.required_batches[].allow_skips=false intent.
GS_LIFETIME_RE = re.compile(r"\[GS-LIFETIME\]\s*(.+?)\s*$")

# Doctest summary lines we parse:
#   "[doctest] test cases:  N | M passed | K failed | L skipped"
#   "[doctest] assertions: N | M passed | K failed |"
#   "[doctest] Status: SUCCESS!" or "FAILURE!"
TEST_CASES_RE = re.compile(
    r"\[doctest\] test cases:\s*(\d+)\s*\|\s*(\d+)\s+passed\s*\|\s*(\d+)\s+failed(?:\s*\|\s*(\d+)\s+skipped)?"
)
ASSERTIONS_RE = re.compile(
    r"\[doctest\] assertions:\s*(\d+)\s*\|\s*(\d+)\s+passed\s*\|\s*(\d+)\s+failed"
)
STATUS_RE = re.compile(r"\[doctest\] Status:\s*(\w+)")

# Supervisor-level exit codes (orthogonal to harness exit codes 64-71).
SUPERVISOR_EXIT_OK = 0
SUPERVISOR_EXIT_HARNESS_FAILED = 1
SUPERVISOR_EXIT_TIMEOUT = 124
SUPERVISOR_EXIT_BAD_INVOCATION = 2
SUPERVISOR_EXIT_GODOT_MISSING = 3


@dataclass
class BatchResult:
    name: str
    filters: tuple[str, ...]
    excludes: tuple[str, ...] = ()
    rc: int = -1
    wall_seconds: float = 0.0
    timed_out: bool = False
    test_cases_total: int = 0
    test_cases_passed: int = 0
    test_cases_failed: int = 0
    test_cases_skipped: int = 0
    assertions_total: int = 0
    assertions_passed: int = 0
    assertions_failed: int = 0
    status: str = "UNKNOWN"
    stdout_tail: str = ""
    stderr_tail: str = ""
    rid_leak_bytes: int = 0
    summary_parse_ok: bool = False
    # Scenarios from [GS-LIFETIME] lines that reported passed != true (a real
    # failure, a mark_skipped(), or a scope-exited-without-finalize). Each entry
    # is "scenario: fail_reason". Folded into the gate for REQUIRED batches so a
    # skipped lifetime scenario can't satisfy the gate without exercising its
    # path (Codex PR #419 Finding 2).
    lifetime_failed_scenarios: list[str] = field(default_factory=list)
    # #695: names of cases that STARTED and evaluated zero assertions -- runtime
    # skips, as distinct from doctest's `test_cases.skipped` (filter reach).
    zero_assertion_cases: list[str] = field(default_factory=list)
    # True when the listener's `[GS-GPU][CASE-ASSERT-AUDIT]` marker was seen, so
    # an empty `zero_assertion_cases` means "checked, none" rather than "nobody
    # looked". `cases_started` is the listener's own count of started cases.
    case_assert_audit_ok: bool = False
    cases_started: int = 0
    # The listener's OWN count of hollow cases (`zero_assert=M` on the audit
    # line), kept separate from `len(zero_assertion_cases)` so the two can be
    # reconciled. The per-case NO-ASSERTS lines and this counter are emitted by
    # the same branch in the listener (gs_gpu_test_runner.cpp test_case_end), so
    # a disagreement means the named lines were lost or malformed on the way
    # here -- most plausibly trimmed off the front of the 64 KiB stdout ring
    # buffer in `_run_batch`, which keeps only the TAIL and would therefore
    # discard early NO-ASSERTS lines while preserving the audit line printed
    # last. Without this field the gate reads that as "the audit ran and found
    # nothing hollow" (Codex PR #696).
    zero_assert_reported: int = 0
    # #906/#907: the subset of `zero_assertion_cases` that printed an explicit
    # environment skip (DOCTEST_SKIP_MARKER_RE) inside their own output block.
    # Everything else in `zero_assertion_cases` returned SILENTLY.
    env_skipped_cases: list[str] = field(default_factory=list)
    # The failing cases with their assertions (see FailureLines). For the reader; no gate uses it.
    failure_lines: list[str] = field(default_factory=list)
    # The engine's crash report from stderr (see CrashTrace), empty without a crash. `status` is CRASH then. A crash that
    # follows from our own SIGTERM at the time limit is a TIMEOUT and stays out of it.
    crash_trace: str = ""
    crash_signal: Optional[int] = None

    def to_dict(self) -> dict:
        return {
            "name": self.name,
            "filters": list(self.filters),
            "excludes": list(self.excludes),
            "rc": self.rc,
            "wall_seconds": round(self.wall_seconds, 3),
            "timed_out": self.timed_out,
            "test_cases": {
                "total": self.test_cases_total,
                "passed": self.test_cases_passed,
                "failed": self.test_cases_failed,
                "skipped": self.test_cases_skipped,
            },
            "assertions": {
                "total": self.assertions_total,
                "passed": self.assertions_passed,
                "failed": self.assertions_failed,
            },
            "status": self.status,
            "stdout_tail": self.stdout_tail,
            "stderr_tail": self.stderr_tail,
            "rid_leak_bytes": self.rid_leak_bytes,
            "summary_parse_ok": self.summary_parse_ok,
            "lifetime_failed_scenarios": list(self.lifetime_failed_scenarios),
            "zero_assertion_cases": list(self.zero_assertion_cases),
            "case_assert_audit_ok": self.case_assert_audit_ok,
            "cases_started": self.cases_started,
            "zero_assert_reported": self.zero_assert_reported,
            "env_skipped_cases": list(self.env_skipped_cases),
            "failure_lines": list(self.failure_lines),
            "crash_trace": self.crash_trace,
            "crash_signal": self.crash_signal,
        }


def _parse_summary(stdout: str, result: BatchResult) -> None:
    tc_match = TEST_CASES_RE.search(stdout)
    if tc_match:
        result.test_cases_total = int(tc_match.group(1))
        result.test_cases_passed = int(tc_match.group(2))
        result.test_cases_failed = int(tc_match.group(3))
        if tc_match.group(4):
            result.test_cases_skipped = int(tc_match.group(4))

    a_match = ASSERTIONS_RE.search(stdout)
    if a_match:
        result.assertions_total = int(a_match.group(1))
        result.assertions_passed = int(a_match.group(2))
        result.assertions_failed = int(a_match.group(3))

    s_match = STATUS_RE.search(stdout)
    if s_match:
        result.status = s_match.group(1)

    # Track whether ALL three summary regexes matched. Locale shifts, ANSI-color
    # piping, or doctest output-format changes can silently break parsing —
    # without this signal, parsed_failures stays 0 and the gate goes green for
    # a binary that actually emitted `Status: FAILURE!`.
    result.summary_parse_ok = bool(tc_match and a_match and s_match)

    # Sum bytes across every RID-leak advisory the listener emitted during this
    # batch. Listener reporters can't fail tests directly (they run outside
    # assertion context), so we scrape the well-known stdout marker and let the
    # gate decision in main() escalate.
    total_leak = 0
    for lm in RID_LEAK_RE.finditer(stdout):
        try:
            total_leak += int(lm.group(1))
        except ValueError:
            pass
    result.rid_leak_bytes = total_leak

    # #695: scrape the per-case assertion audit. `zero_assertion_cases` names
    # every case that ran but verified nothing; the AUDIT marker proves the
    # listener was present and looked at all of them. Both are recorded here;
    # main() escalates them for every batch that matched cases (#695 for
    # required batches; #906/#907 for advisory ones, where an explicit skip is
    # told apart from a silent return).
    skip_marked = _skip_marked_cases(stdout)
    for nm in NO_ASSERTS_RE.finditer(stdout):
        case = nm.group(1).strip()
        result.zero_assertion_cases.append(case)
        if case in skip_marked:
            result.env_skipped_cases.append(case)
    # The marker carries COUNTS, not just presence. Record `zero_assert=M`
    # verbatim; main() reconciles it against the number of NO-ASSERTS lines we
    # actually scraped. Treating the marker as proof the audit ran while
    # ignoring its payload is the hole Codex found on PR #696: `_run_batch`
    # keeps only the last 64 KiB of stdout, so a chatty batch can lose its early
    # NO-ASSERTS lines and still deliver the audit line (printed at run end)
    # intact -- leaving `zero_assertion_cases` empty and the gate green for a
    # batch the listener explicitly reported as hollow.
    audit_match = CASE_ASSERT_AUDIT_RE.search(stdout)
    if audit_match:
        result.case_assert_audit_ok = True
        result.cases_started = int(audit_match.group(1))
        result.zero_assert_reported = int(audit_match.group(2))

    # Scrape [GS-LIFETIME] scenario lines. A skip (mark_skipped) or a
    # scope-exited-without-finalize both emit passed=false while doctest still
    # counts the case as PASSED, so without this a required lifetime scenario
    # could silently stop running and still green the gate. Collect any
    # non-passing scenario; main() escalates these for REQUIRED batches only.
    # (Codex PR #419 Finding 2.) A line we can't parse as JSON is itself
    # suspect (the contract is a single JSON object after the marker), so we
    # record it as an unparseable-lifetime failure rather than ignoring it.
    for line in stdout.splitlines():
        m = GS_LIFETIME_RE.search(line.strip())
        if not m:
            continue
        try:
            payload = json.loads(m.group(1))
        except (ValueError, TypeError):
            result.lifetime_failed_scenarios.append(
                f"<unparseable lifetime line>: {line.strip()[:200]}"
            )
            continue
        if payload.get("passed") is not True:
            scenario = payload.get("scenario", "<unknown>")
            fail_reason = payload.get("fail_reason") or "no fail_reason reported"
            result.lifetime_failed_scenarios.append(f"{scenario}: {fail_reason}")


def _run_batch(
    godot_binary: Path,
    name: str,
    filters: tuple[str, ...],
    excludes: tuple[str, ...],
    timeout_sec: int,
    extra_args: list[str],
) -> BatchResult:
    # Note: doctest's banner-suppression flag is --no-intro / --dt-no-intro;
    # --no-header is silently ignored. Leaving the banner in stdout for now —
    # the supervisor's _parse_summary regex matches the summary lines regardless,
    # and the banner is useful when triaging a failing run.
    args: list[str] = [str(godot_binary), "--gs-gpu-test"]
    # doctest's argv parser honors only the FIRST `--test-case=` occurrence and
    # silently drops subsequent ones, so we must pack multiple filters into a
    # single comma-separated value rather than emitting one arg per filter.
    # Today every batch has a single filter, but if anyone adds a multi-filter
    # batch in the future the old loop would silently skip everything past the
    # first pattern with the supervisor still reporting SUCCESS. The
    # comma-separated form is the doctest-supported multi-pattern syntax.
    if filters:
        args.append(f"--test-case={','.join(filters)}")
    # Same packing rule applies to excludes: one comma-separated arg, not one
    # arg per pattern.
    if excludes:
        args.append(f"--test-case-exclude={','.join(excludes)}")
    args.extend(extra_args)

    result = BatchResult(name=name, filters=filters, excludes=excludes)
    started = datetime.datetime.now(datetime.timezone.utc)
    print(
        f"[run_gpu_harness] >> batch={name} filters={list(filters)} "
        f"excludes={list(excludes)} timeout={timeout_sec}s",
        flush=True,
    )

    # Stream stdout/stderr through bounded ring buffers rather than
    # subprocess.run(capture_output=True)'s unbounded buffering. A test that
    # prints in a tight loop (easy to do accidentally in a renderer test)
    # would otherwise accumulate the entire stdout into memory until the
    # timeout fires — by which point the supervisor itself can be OOM-killed.
    # The ring buffer trims to ~64 KiB per stream so we still have generous
    # tail context for triage, but failure modes are bounded.
    #
    # Threaded reader pattern (not selectors): Python's selectors module
    # supports only sockets on Windows (WSAStartup error otherwise), and
    # this supervisor must run on Windows hosts too (developer machines and
    # a future Windows GPU runner), not only on the Linux GPU runner. A
    # dedicated reader thread per pipe is the portable approach.
    import threading

    stdout_buf = bytearray()
    stderr_buf = bytearray()
    buf_lock = threading.Lock()
    failures = FailureLines()
    crash = CrashTrace()

    def _pump(stream, dst: bytearray, reader: "FailureLines | CrashTrace") -> None:
        try:
            while True:
                chunk = stream.read(4096)
                if not chunk:
                    return
                with buf_lock:
                    dst.extend(chunk)
                    if len(dst) > BUFFER_BYTES_MAX:
                        del dst[: len(dst) - BUFFER_BYTES_MAX]
                    reader.feed(chunk)
        except (OSError, ValueError):
            # Pipe closed mid-read (terminate/kill) — drop the rest, this is
            # an expected termination path, not an error to surface.
            return

    proc: Optional[subprocess.Popen] = None
    stdout_thread: Optional[threading.Thread] = None
    stderr_thread: Optional[threading.Thread] = None
    timed_out = False
    ended_by_us = False
    try:
        proc = subprocess.Popen(
            args,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            bufsize=0,
        )
        stdout_thread = threading.Thread(target=_pump, args=(proc.stdout, stdout_buf, failures), daemon=True)
        stderr_thread = threading.Thread(target=_pump, args=(proc.stderr, stderr_buf, crash), daemon=True)
        stdout_thread.start()
        stderr_thread.start()
        try:
            result.rc = proc.wait(timeout=timeout_sec)
        except subprocess.TimeoutExpired:
            timed_out = True
            with buf_lock:
                crashed = crash.crashed
            if crashed:
                try:
                    proc.wait(timeout=CRASH_TRACE_SECONDS)
                except subprocess.TimeoutExpired:
                    pass
            # On SIGTERM doctest ends the running case from inside the signal handler, in the middle of a frame, and the
            # engine often dies of that with signal 11. A crash line that comes only now is our doing, not the batch's.
            ended_by_us = not crashed
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
            result.rc = SUPERVISOR_EXIT_TIMEOUT
            result.timed_out = True
            result.status = "TIMEOUT"

        # Give the reader threads a brief grace period to drain whatever the
        # child wrote between the last read and the pipe closing on exit.
        stdout_thread.join(timeout=2.0)
        stderr_thread.join(timeout=2.0)

        with buf_lock:
            stdout_text = stdout_buf.decode("utf-8", errors="replace")
            stderr_text = stderr_buf.decode("utf-8", errors="replace")
            result.failure_lines = failures.finish()
            crash_trace = crash.finish()
            if not ended_by_us:
                result.crash_trace, result.crash_signal = crash_trace, crash.signal
        # The buffer was already trimmed to BUFFER_BYTES_MAX; tail to 4 KiB
        # for the JSON report to keep artifacts small.
        result.stdout_tail = stdout_text[-4096:]
        result.stderr_tail = stderr_text[-4096:]
        # Parse what we have (full output on success, partial on timeout —
        # if the batch crashed late and we caught the summary in flight,
        # we surface what we got).
        _parse_summary(stdout_text, result)
        if result.crash_trace:
            result.status = "CRASH"
            # The handler ends in abort(). Should a crashed process report success anyway, the batch is still red.
            result.rc = result.rc or SUPERVISOR_EXIT_HARNESS_FAILED
    except FileNotFoundError as exc:
        # Surfaces when --godot points at a non-existent binary; treat as
        # supervisor misconfiguration rather than a test failure.
        result.rc = SUPERVISOR_EXIT_GODOT_MISSING
        result.status = "GODOT_MISSING"
        result.stderr_tail = f"FileNotFoundError: {exc}"
    finally:
        if proc is not None and proc.poll() is None:
            try:
                proc.terminate()
                proc.wait(timeout=5)
            except Exception:
                try:
                    proc.kill()
                    proc.wait()
                except Exception:
                    pass

    elapsed = (datetime.datetime.now(datetime.timezone.utc) - started).total_seconds()
    result.wall_seconds = elapsed

    summary = (
        f"[run_gpu_harness] << batch={name} rc={result.rc} "
        f"cases={result.test_cases_passed}/{result.test_cases_total} "
        f"asserts={result.assertions_passed}/{result.assertions_total} "
        f"wall={elapsed:.1f}s status={result.status}"
    )
    print(summary, flush=True)
    if ended_by_us and crash.crashed:
        print("[run_gpu_harness]    Ended by the time limit; the crash signal in stderr after that is a consequence, not a cause.", flush=True)
    if result.rc != 0 or result.failure_lines:
        for line in result.failure_lines or ["no failing assertion in the output of this batch; see its tails in the report"]:
            print(f"[run_gpu_harness]    {line}", flush=True)
        if result.crash_trace:
            lines = result.crash_trace.splitlines()
            print(f"[run_gpu_harness]    the engine CRASHED (signal {result.crash_signal}); its report, {len(lines)} line(s):", flush=True)
            for line in lines[:CRASH_LINES_PRINTED]:
                print(f"[run_gpu_harness]    | {line[:FAILURE_LINE_LENGTH_MAX]}", flush=True)
        if os.environ.get("GITHUB_ACTIONS") == "true":
            print("[run_gpu_harness]    The report is in the artifact gpu-harness-visual-diffs of this run, also when it is red.", flush=True)
    return result


def _select_batches(filter_names: Optional[set[str]]) -> tuple[BatchSpec, ...]:
    if not filter_names:
        return BATCHES
    return tuple(spec for spec in BATCHES if spec.name in filter_names)


def _build_argparser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--godot",
        required=False,
        help="Path to the Godot test binary (with tests=yes). "
        "Defaults to bin/godot.windows.editor.dev.x86_64.console.exe under the repo root.",
    )
    parser.add_argument(
        "--report",
        default=str(DEFAULT_REPORT_PATH),
        help=f"JSON report output path (default: {DEFAULT_REPORT_PATH.relative_to(ROOT)}).",
    )
    parser.add_argument(
        "--timeout",
        type=int,
        default=DEFAULT_TIMEOUT_SECONDS,
        help=f"Per-batch subprocess wall-clock timeout in seconds (default: {DEFAULT_TIMEOUT_SECONDS}).",
    )
    parser.add_argument(
        "--batch",
        action="append",
        default=None,
        help="Restrict to specific batch name(s). Repeatable. If omitted, all batches run.",
    )
    parser.add_argument(
        "--list-batches",
        action="store_true",
        help="Print the batch catalogue and exit.",
    )
    parser.add_argument(
        "--baseline-mode",
        choices=("compare", "update"),
        default=None,
        help="If set, exports GS_VISUAL_BASELINE_MODE for the harness. "
        "If omitted, the harness inherits whatever the calling environment provides.",
    )
    parser.add_argument(
        "--extra-arg",
        action="append",
        default=[],
        help="Extra argv to forward to the harness (e.g., --extra-arg=--success). Repeatable.",
    )
    return parser


def _resolve_godot(arg_value: Optional[str]) -> Optional[Path]:
    if arg_value:
        candidate = Path(arg_value)
        if not candidate.is_absolute():
            candidate = (ROOT / candidate).resolve()
        return candidate if candidate.is_file() else None
    # Under CI we never accept the fallback list: a stale binary left behind by a
    # previous run could silently pass with the new commits' tests not actually
    # exercised (matches feedback_verify_binary_timestamp.md — scons can exit 0
    # without re-linking, so file presence doesn't prove this commit was built).
    # CI must pass --godot explicitly so the workflow controls the binary path.
    if os.environ.get("GITHUB_ACTIONS") == "true" or os.environ.get("CI") == "true":
        return None
    candidates = (
        ROOT / "bin" / "godot.windows.editor.dev.x86_64.console.exe",
        ROOT / "bin" / "godot.windows.editor.dev.x86_64.exe",
        ROOT / "bin" / "godot.windows.editor.x86_64.console.exe",
        ROOT / "bin" / "godot.windows.editor.x86_64.exe",
        ROOT / "bin" / "godot.linuxbsd.editor.dev.x86_64",
        ROOT / "bin" / "godot.linuxbsd.editor.x86_64",
    )
    for c in candidates:
        if c.is_file():
            return c
    return None


def main() -> int:
    parser = _build_argparser()
    args = parser.parse_args()

    if args.list_batches:
        print("Available batches:")
        for spec in BATCHES:
            timeout_note = f" timeout={spec.timeout_seconds}s" if spec.timeout_seconds else ""
            print(f"  {spec.name:24s} {list(spec.filters)}{timeout_note}")
        return SUPERVISOR_EXIT_OK

    godot = _resolve_godot(args.godot)
    if godot is None:
        in_ci = os.environ.get("GITHUB_ACTIONS") == "true" or os.environ.get("CI") == "true"
        if in_ci and not args.godot:
            sys.stderr.write(
                "[run_gpu_harness] FATAL: --godot is required in CI. The supervisor "
                "refuses the bin/ fallback list under GITHUB_ACTIONS or CI=true to "
                "prevent a stale binary from a previous run silently passing the gate.\n"
            )
        else:
            sys.stderr.write(
                "[run_gpu_harness] FATAL: could not resolve Godot test binary. "
                "Pass --godot PATH explicitly.\n"
            )
        return SUPERVISOR_EXIT_GODOT_MISSING

    # Record the binary mtime in the report so post-mortem can detect a stale
    # binary even outside CI (a build that cache-hit and skipped linking would
    # leave the mtime unchanged across runs).
    try:
        godot_mtime_utc = datetime.datetime.fromtimestamp(
            godot.stat().st_mtime, tz=datetime.timezone.utc
        ).isoformat()
    except OSError:
        godot_mtime_utc = ""

    if args.baseline_mode:
        os.environ["GS_VISUAL_BASELINE_MODE"] = args.baseline_mode

    selected = _select_batches(set(args.batch) if args.batch else None)
    if not selected:
        sys.stderr.write(
            f"[run_gpu_harness] FATAL: no batches matched --batch filter {args.batch}\n"
        )
        return SUPERVISOR_EXIT_BAD_INVOCATION

    run_started = datetime.datetime.now(datetime.timezone.utc)
    print(f"[run_gpu_harness] godot={godot} timeout={args.timeout}s batches={len(selected)}", flush=True)
    if args.baseline_mode:
        print(f"[run_gpu_harness] GS_VISUAL_BASELINE_MODE={args.baseline_mode}", flush=True)

    results: list[BatchResult] = []
    # Track the worst batch rc by *absolute non-zero* magnitude so we capture
    # POSIX signal-kill negative codes (e.g. SIGSEGV = -11) as failures. A
    # naive `if r.rc > max_rc` starting from 0 silently swallowed those on
    # Linux/Mac, reporting `max_rc=0` for a segfault. We preserve the original
    # sign in the report for diagnosis but the gate decision flips on any
    # non-zero.
    max_rc = 0
    for spec in selected:
        # Per-batch timeout overrides --timeout when set on the BatchSpec.
        batch_timeout = spec.timeout_seconds if spec.timeout_seconds is not None else args.timeout
        r = _run_batch(godot, spec.name, spec.filters, spec.excludes, batch_timeout, args.extra_arg)
        results.append(r)
        if r.rc != 0 and abs(r.rc) > abs(max_rc):
            max_rc = r.rc

    run_ended = datetime.datetime.now(datetime.timezone.utc)

    totals = {
        "test_cases_total": sum(r.test_cases_total for r in results),
        "test_cases_passed": sum(r.test_cases_passed for r in results),
        "test_cases_failed": sum(r.test_cases_failed for r in results),
        "test_cases_skipped": sum(r.test_cases_skipped for r in results),
        "assertions_total": sum(r.assertions_total for r in results),
        "assertions_passed": sum(r.assertions_passed for r in results),
        "assertions_failed": sum(r.assertions_failed for r in results),
    }

    # Gate decision considers subprocess rc, parsed doctest totals, AND that
    # every required batch actually ran at least one test case. If
    # `_parse_summary` regex stops matching (doctest output change, locale
    # issue) the totals stay at zero — without this check, a harness binary
    # returning 0 but emitting `[doctest] Status: FAILURE!` would pass the gate.
    # If a required batch's filter stops matching (test rename/removal),
    # doctest exits 0 with `0 test cases matched` — without the required-batch
    # check below, the gate would silently pass while exercising nothing.
    parsed_failures = totals["test_cases_failed"] + totals["assertions_failed"]
    empty_required_batches: list[str] = []
    # Lifetime scenarios in REQUIRED batches that reported passed=false (a real
    # failure, a mark_skipped, or a scope-exited-without-finalize). doctest
    # counts a skip as PASSED, so this is the only signal that catches a
    # required lifetime scenario silently ceasing to exercise its path
    # (hollow coverage; Codex PR #419 Finding 2). Format: "Batch/scenario: reason".
    required_lifetime_failures: list[str] = []
    # Required batches that ran test cases but executed ZERO assertions (#692).
    #
    # The empty-batch check below catches a required batch whose filter stopped
    # matching. It does NOT catch the case where the filter matches fine, the
    # cases run, doctest reports them all PASSED — and not one assertion was
    # evaluated. That is what RendererPipeline did from the day it was made
    # required (#418): all four cases early-return on
    # `RenderingServer::get_singleton() == nullptr` (they are [RequiresGPU]
    # without [SceneTree], so the harness never creates a RenderingServer), and
    # doctest counts an early return as a PASS, not a skip. The batch reported
    # `cases=4/4 asserts=0/0 status=SUCCESS` and the gate went green on it.
    #
    # `0 tests matched` is deliberately success for ADVISORY batches (see the
    # BATCHES comment at the top of this file) — catalogued-but-not-yet-running
    # batches are the whole point of that leniency. It is not defensible for a
    # required one: a batch is in REQUIRED_BATCHES precisely because the gate
    # treats its success as evidence, and a run that evaluated no assertion is
    # evidence of nothing. So this rule is scoped to REQUIRED_BATCHES only.
    #
    # Only flagged when the batch actually matched test cases: a batch that
    # matched none is reported by `empty_required_batches` with a more precise
    # diagnosis, and a batch whose summary could not be parsed leaves both
    # totals at 0 and is reported by `summary_parse_failures`. Each failure
    # therefore surfaces under exactly one reason rather than three.
    zero_assertion_required_batches: list[str] = []
    # #695: individual cases inside REQUIRED batches that ran and asserted
    # nothing ("Batch/case name"), and required batches whose report carries no
    # per-case audit marker at all. See the escalation comments below.
    hollow_required_cases: list[str] = []
    case_audit_missing_batches: list[str] = []
    case_audit_mismatch_batches: list[str] = []
    if selected_required := REQUIRED_BATCHES.intersection({spec.name for spec in selected}):
        for r in results:
            if (
                r.name in selected_required
                and r.test_cases_total > 0
                and r.assertions_total <= 0
            ):
                zero_assertion_required_batches.append(r.name)
                print(
                    f"[run_gpu_harness] FATAL: required batch '{r.name}' ran "
                    f"{r.test_cases_total} test case(s) but evaluated 0 assertions "
                    f"(assertions: {r.assertions_passed}/{r.assertions_total}, "
                    f"filters={list(r.filters)}). A required batch that asserts nothing "
                    "is hollow coverage: doctest counts an early return (a missing "
                    "RenderingServer, an unmet precondition) as PASSED, so the gate "
                    "would go green having verified nothing. Fix the cases so they "
                    "execute their assertions, or remove this batch from "
                    "REQUIRED_BATCHES. Do NOT relax this check (#692).",
                    flush=True,
                )
            if r.name in selected_required and r.test_cases_total <= 0:
                empty_required_batches.append(r.name)
                print(
                    f"[run_gpu_harness] FATAL: required batch '{r.name}' matched 0 test cases "
                    f"(filters={list(r.filters)}). The visual gate must not pass while the "
                    "canonical regression test is silently skipped — fix the filter or remove "
                    "this batch from REQUIRED_BATCHES.",
                    flush=True,
                )
            # #695: a REQUIRED batch where SOME case ran and asserted nothing.
            #
            # The batch-level check above only fires when the WHOLE batch
            # evaluated zero assertions. A batch of four cases where three
            # early-return and one asserts reports `asserts=8/8` and sails
            # through it, having verified a quarter of what it claims. doctest's
            # own `skipped` column cannot see this either -- it counts the
            # ~2004 corpus cases this batch's filter did not select, so it is
            # non-zero on every run and means nothing about runtime skipping
            # (that is the #695 defect this replaces).
            #
            # This strict form (ANY hollow case fails, even an explicit skip) is
            # scoped to REQUIRED_BATCHES. Advisory batches get the narrower
            # #906/#907 rule after this loop: a silent zero-assertion case fails
            # there too, an explicitly skipped one is reported.
            if r.name in selected_required and r.zero_assertion_cases:
                for case in r.zero_assertion_cases:
                    hollow_required_cases.append(f"{r.name}/{case}")
                    print(
                        f"[run_gpu_harness] FATAL: required batch '{r.name}' case "
                        f"'{case}' ran but evaluated 0 assertions. It early-returned "
                        "past its checks (a missing RenderingServer, an unmet "
                        "precondition) and doctest counted it PASSED. Fix the case so "
                        "it asserts, or stop counting it as required coverage. Do NOT "
                        "silence this by relaxing the audit (#695).",
                        flush=True,
                    )
            # #695: the audit MARKER is missing from a required batch that
            # otherwise produced a parseable doctest summary. The batch ran to
            # completion, so the listener should have printed its per-batch
            # marker; its absence means the binary predates the audit, was built
            # without gs_gpu_test_runner.cpp, or the listener was removed. In
            # any of those cases an empty `zero_assertion_cases` means "nobody
            # looked", not "nothing hollow" -- fail closed rather than read the
            # silence as a pass.
            #
            # Gated on `summary_parse_ok` to keep reasons disjoint: a batch that
            # crashed or timed out before doctest's summary is already reported
            # by `summary_parse_failures` / `timed_out_batches` with a more
            # precise diagnosis, and would trivially also be missing this marker.
            if (
                r.name in selected_required
                and r.summary_parse_ok
                and not r.case_assert_audit_ok
            ):
                case_audit_missing_batches.append(r.name)
                print(
                    f"[run_gpu_harness] FATAL: required batch '{r.name}' finished and "
                    "printed a doctest summary but emitted no "
                    "[GS-GPU][CASE-ASSERT-AUDIT] marker. The per-case assertion audit "
                    "did not run, so this report cannot show whether its cases verified "
                    "anything. Rebuild the harness binary from a tree that contains the "
                    "listener in modules/gaussian_splatting/tests/gs_gpu_test_runner.cpp "
                    "(#695).",
                    flush=True,
                )
            # The audit marker is PRESENT but its `zero_assert=M` count does not
            # match the number of NO-ASSERTS lines we scraped. The listener
            # increments that counter in the same branch that prints each line
            # (gs_gpu_test_runner.cpp test_case_end), so on an intact stdout the
            # two are equal by construction. A disagreement means the evidence
            # is incomplete, and there is a concrete way to get there: stdout is
            # streamed through a 64 KiB TAIL ring buffer, so a batch that prints
            # enough after its hollow cases loses their NO-ASSERTS lines while
            # keeping the audit line emitted at run end. The presence check
            # above then reads "the audit ran" and `zero_assertion_cases` is
            # empty, so `hollow_required_cases` stays empty and the gate goes
            # green for a batch whose own listener counted M hollow cases.
            #
            # Fail closed and NAME the discrepancy rather than fall through. We
            # deliberately do not "fix" this by growing the buffer: a larger
            # buffer moves the threshold, it does not close the hole, and the
            # supervisor must stay bounded (a test printing in a tight loop
            # would OOM it). The reconciliation is the guard; the buffer size is
            # a tuning knob. Mismatch in EITHER direction is a defect -- more
            # lines than counted means the marker or the lines are malformed.
            # (Codex PR #696.)
            if (
                r.name in selected_required
                and r.case_assert_audit_ok
                and r.zero_assert_reported != len(r.zero_assertion_cases)
            ):
                case_audit_mismatch_batches.append(
                    f"{r.name}: zero_assert={r.zero_assert_reported} "
                    f"named={len(r.zero_assertion_cases)}"
                )
                print(
                    f"[run_gpu_harness] FATAL: required batch '{r.name}' audit marker "
                    f"reports zero_assert={r.zero_assert_reported} but only "
                    f"{len(r.zero_assertion_cases)} [GS-GPU][NO-ASSERTS] line(s) were "
                    f"captured ({r.zero_assertion_cases}). The per-case names were "
                    f"trimmed off the {BUFFER_BYTES_MAX // 1024} KiB stdout ring "
                    "buffer or are malformed, so "
                    "this report CANNOT show which cases verified nothing. Reduce the "
                    "batch's stdout volume or fix the listener output. Do NOT silence "
                    "this by relaxing the audit (#695, Codex PR #696).",
                    flush=True,
                )
            if r.name in selected_required and r.lifetime_failed_scenarios:
                for entry in r.lifetime_failed_scenarios:
                    required_lifetime_failures.append(f"{r.name}/{entry}")
                    print(
                        f"[run_gpu_harness] FATAL: required batch '{r.name}' lifetime scenario "
                        f"reported passed=false ({entry}). A skipped or failed lifetime scenario "
                        "must not satisfy the gate without exercising its path — fix the scenario "
                        "or its harness wiring (Codex PR #419 Finding 2).",
                        flush=True,
                    )
    # #906/#907: the same per-case audit for ADVISORY batches.
    #
    # Advisory means "this batch's failures do not yet block a release", not "this
    # batch may report coverage it does not have". A case that ran in an advisory
    # batch, evaluated zero assertions and printed no skip marker returned
    # silently past its checks, and doctest still counts it PASSED. A green
    # advisory batch built from such cases tests nothing while looking like
    # coverage. #1119 measured the stranded GPU cases waiting to be laned under
    # --gs-gpu-test: the 7 RenderDeviceManager and 2 GPUBufferManager cases
    # (#907) return silently with 0 assertions; 36 of the 38
    # test_renderer_pipeline.h cases (#906) print "Skipping test - Rendering
    # server unavailable" and return. So:
    #
    #   * a zero-assertion case with NO explicit skip FAILS the run, named, unless
    #     it is in the shrink-only, issue-linked VACUOUS_CASE_ALLOWLIST;
    #   * a zero-assertion case that printed an explicit environment skip
    #     (GS_ENV_SKIP: / legacy "Skipping ...") is reported, not failed: it said
    #     what it could not do, which is the repo's skip convention. (Adding a
    #     new skip site to escape this rule is itself caught: the static skip
    #     inventory in tests/ci/check_environment_skip_marker.py is shrink-only.) REQUIRED
    #     batches stay stricter -- the rule above fails ANY hollow case there,
    #     skip or not, and is untouched;
    #   * an advisory batch that matched cases but evaluated 0 assertions IN
    #     TOTAL fails, as a required one already does (#692). Every case in it
    #     skipped or returned, so the batch is evidence of nothing even when each
    #     skip is explicit. That is the shape #906 would produce if laned as is;
    #   * the audit marker must be present, and its count must reconcile, for an
    #     advisory batch that matched cases, for the same fail-closed reason as
    #     for required batches: without it an empty case list means "nobody
    #     looked", not "nothing vacuous".
    #
    # A batch that matched 0 cases keeps its documented advisory leniency: there
    # is no case in it to be vacuous.
    zero_assertion_advisory_batches: list[str] = []
    vacuous_advisory_cases: list[str] = []
    allowlisted_vacuous_cases: list[str] = []
    env_skipped_advisory_cases: list[str] = []
    for r in results:
        if r.name in REQUIRED_BATCHES or r.test_cases_total <= 0:
            continue
        if r.assertions_total <= 0:
            zero_assertion_advisory_batches.append(r.name)
            print(
                f"[run_gpu_harness] FATAL: advisory batch '{r.name}' ran "
                f"{r.test_cases_total} test case(s) but evaluated 0 assertions "
                f"(filters={list(r.filters)}). Every case skipped or returned early, "
                "so the batch verified nothing. Make its cases assert, or remove the "
                "batch until they can (#906/#907).",
                flush=True,
            )
        if r.summary_parse_ok and not r.case_assert_audit_ok:
            case_audit_missing_batches.append(r.name)
            print(
                f"[run_gpu_harness] FATAL: advisory batch '{r.name}' ran "
                f"{r.test_cases_total} case(s) and printed a doctest summary but emitted "
                "no [GS-GPU][CASE-ASSERT-AUDIT] marker, so this report cannot show "
                "whether its cases verified anything. Rebuild the harness binary from a "
                "tree that contains the listener in "
                "modules/gaussian_splatting/tests/gs_gpu_test_runner.cpp (#906/#907).",
                flush=True,
            )
        if r.case_assert_audit_ok and r.zero_assert_reported != len(r.zero_assertion_cases):
            case_audit_mismatch_batches.append(
                f"{r.name}: zero_assert={r.zero_assert_reported} "
                f"named={len(r.zero_assertion_cases)}"
            )
            print(
                f"[run_gpu_harness] FATAL: advisory batch '{r.name}' audit marker reports "
                f"zero_assert={r.zero_assert_reported} but {len(r.zero_assertion_cases)} "
                "[GS-GPU][NO-ASSERTS] line(s) were captured. The per-case names were "
                f"trimmed off the {BUFFER_BYTES_MAX // 1024} KiB stdout ring buffer or are "
                "malformed, so this report CANNOT show which cases verified nothing "
                "(#906/#907, Codex PR #696).",
                flush=True,
            )
        skipped = set(r.env_skipped_cases)
        for case in r.zero_assertion_cases:
            key = f"{r.name}/{case}"
            if case in skipped:
                env_skipped_advisory_cases.append(key)
                print(
                    f"[run_gpu_harness] NOTE: advisory batch '{r.name}' case '{case}' "
                    "evaluated 0 assertions and printed an explicit environment skip. "
                    "Counted as a skip, not as coverage.",
                    flush=True,
                )
            elif key in VACUOUS_CASE_ALLOWLIST:
                allowlisted_vacuous_cases.append(key)
                print(
                    f"[run_gpu_harness] WARNING: advisory batch '{r.name}' case '{case}' "
                    "evaluated 0 assertions with no skip marker; tolerated by "
                    f"VACUOUS_CASE_ALLOWLIST ({VACUOUS_CASE_ALLOWLIST[key]}). It is not "
                    "coverage.",
                    flush=True,
                )
            else:
                vacuous_advisory_cases.append(key)
                print(
                    f"[run_gpu_harness] FATAL: advisory batch '{r.name}' case '{case}' "
                    "ran, evaluated 0 assertions and printed no explicit skip "
                    "(GS_ENV_SKIP: / 'Skipping ...'). It returned silently past its "
                    "checks and doctest counted it PASSED, so it is vacuous. Make it "
                    "assert, or take it out of the batch. Do NOT "
                    "silence this by relaxing the audit (#906/#907).",
                    flush=True,
                )

    # Per-batch RID-leak totals scraped from the listener's stdout marker.
    # The listener's threshold was raised to 4 MiB in #335 (above the ~2.25 MiB
    # of allocator-pool overhead observed on the hazard test on NVIDIA/Vulkan/
    # release), so any non-zero value here is a real leak signal — fold into
    # gate_failed below. If a future driver/runner's allocator pool trips the
    # listener on the canonical hazard test, retune the threshold in
    # gs_gpu_test_runner.cpp rather than the supervisor side.
    # #329 measurement note. Two distinct things were conflated here before:
    #
    #   * MIS-ATTRIBUTION (fixed): the SceneDirector retained a
    #     Ref<GaussianSplatRenderer> per scenario that outlived each case's
    #     SceneTree, and the leak listener sampled before SceneTree teardown.
    #     Together those reported 2,720,433,428 bytes across the new [SceneTree]
    #     batches. Fixed in gs_gpu_test_runner.cpp (release_all_worlds() before
    #     sampling, listener demoted to priority 0 so it samples last).
    #
    #   * DEFERRED-FREE LAG (fixed in #662, was misdiagnosed as "allocator
    #     high-water growth"): the residual was NOT allocator pool warmup.
    #     MEMORY_BUFFERS/MEMORY_TEXTURES are exact live-object counters
    #     (rendering_device.h:1580-1581), but `rd->free()` only QUEUES the
    #     release; the counters drop in `_free_pending_resources()`, which runs
    #     solely from `_begin_frame()` (rendering_device.cpp:6469). This
    #     harness's device has no swapchain and no main loop, so nothing ever
    #     advanced a frame and correctly-freed resources still read as leaked.
    #     That produced the order-dependence (first allocating case pays for
    #     everything queued; later cases read an inflated baseline, go negative,
    #     and are suppressed) and the whack-a-mole on exclusion. The listener now
    #     drains via swap_buffers(false) before sampling both endpoints.
    #
    # Measured on base 8914756deca: the whole-harness total was 179,390,524 B.
    # After the deferred-free drain AND the real leak fix below it is 0.
    # Of the untouched TileRenderer batch's 35,389,440 B, exactly half
    # (17,694,720 B) was deferred-free lag and half was a GENUINE leak:
    # `TileRenderer::TileResolveStage::destroy_resolve_textures()` freed its
    # main-device external resolved textures through the LOCAL device, which
    # silently no-ops, orphaning 2 textures per resolving TileRenderer. The
    # engine's own `2 RIDs of type "Texture" were leaked` report at device
    # finalize confirmed it independently. Fixed in tile_render_resolve.cpp.
    #
    # The gate is verified to still DISCRIMINATE: a deliberately leaked
    # 2048x1024 RGBA8 texture on the main device is reported as exactly
    # 8,388,608 B and fails the gate, because a genuinely leaked RID is never
    # queued for free and therefore survives any number of drains.
    # Do not "fix" a future non-zero value by retuning the threshold.
    total_rid_leak_bytes = sum(r.rid_leak_bytes for r in results)

    # Batches that hit their wall-clock timeout (#677). A timed-out batch is a
    # NON-RESULT, not a pass: doctest never printed its summary line, so this
    # batch's `test_cases_*` parse as 0 and its `rid_leak_bytes` reflects only
    # whatever the listener managed to emit before the kill. Those partial zeros
    # are then summed into `totals` and `total_rid_leak_bytes` below exactly as
    # if they were complete measurements.
    #
    # The gate already fails in this situation, because `_run_batch` sets
    # rc=SUPERVISOR_EXIT_TIMEOUT and `max_rc != 0` flips `gate_failed` — that part
    # was never broken. What WAS missing is attribution: the run-level `DONE` line
    # and the JSON report's top-level fields said only `max_rc=124`, naming no
    # batch, while `total_rid_leak_bytes=0` sat next to it reading like a clean
    # result. That is how a timed-out batch's non-measurement gets quoted as a
    # measurement (#677, and the reading that produced #662's corrected claim).
    #
    # So: name the batch loudly here, carry it in the report, and mark the
    # aggregates non-authoritative so no downstream consumer can quote a total
    # that silently excludes a batch which never finished.
    timed_out_batches = [r.name for r in results if r.timed_out]
    for name in timed_out_batches:
        if any(r.name == name and r.status == "CRASH" for r in results):
            print(
                f"[run_gpu_harness] FATAL: batch '{name}' CRASHED and was at its time limit before the crash handler was "
                "done. Its counts are not a measurement. Look for the crash (`crash_trace` in the report), not for slow cases.",
                flush=True,
            )
            continue
        print(
            f"[run_gpu_harness] FATAL: batch '{name}' TIMED OUT - it produced no doctest "
            "summary, so its test-case counts parsed as 0 and its leak bytes are partial. "
            "This is an absence of measurement, NOT a clean batch: the run totals and "
            "total_rid_leak_bytes below EXCLUDE whatever it did not reach. Do not quote "
            "them as complete. Raise this batch's BatchSpec.timeout_seconds if it is merely "
            "slow, or diagnose the hang - do not leave it timing out.",
            flush=True,
        )

    # Batches where the doctest summary regex failed to match. Locale shifts,
    # ANSI-color piping, or a doctest version change can break parsing —
    # without this, parsed_failures stays 0 for batches where the harness
    # actually emitted `Status: FAILURE!` but we couldn't read it. Skip the
    # check for timed-out batches (they intentionally interrupt mid-output)
    # and batches that crashed before producing output (rc != 0 already
    # flips the gate, and a parse miss on a crash is uninformative).
    summary_parse_failures = [
        r.name for r in results
        if not r.timed_out and r.rc == 0 and not r.summary_parse_ok
    ]

    # `timed_out_batches` is listed explicitly even though `max_rc` already covers
    # it today. The rc path is incidental — it holds only because
    # SUPERVISOR_EXIT_TIMEOUT happens to be non-zero. Stating the condition
    # directly means a future refactor of the rc bookkeeping cannot silently make
    # an unrun batch gate-clean (#677).
    gate_failed = (
        (max_rc != 0)
        or (parsed_failures > 0)
        or bool(empty_required_batches)
        or bool(zero_assertion_required_batches)
        or bool(summary_parse_failures)
        or (total_rid_leak_bytes > 0)
        or bool(required_lifetime_failures)
        or bool(timed_out_batches)
        or bool(hollow_required_cases)
        or bool(case_audit_missing_batches)
        or bool(case_audit_mismatch_batches)
        or bool(vacuous_advisory_cases)
        or bool(zero_assertion_advisory_batches)
    )
    # Preserve the worst batch's exit code as the supervisor exit when a batch
    # itself failed (the module header promises "returns max(batch_rc)"). The
    # absolute-magnitude comparison above means `max_rc` carries POSIX signal
    # codes (e.g. SIGSEGV = -11) AND the SUPERVISOR_EXIT_TIMEOUT=124 we inject
    # for hung batches, so callers/CI can distinguish timeouts from segfaults
    # from assertion failures by exit status alone. Only fall back to the
    # generic SUPERVISOR_EXIT_HARNESS_FAILED=1 when the gate failed for a
    # non-rc reason (parsed_failures or empty_required_batches) and no batch
    # itself returned non-zero.
    if not gate_failed:
        supervisor_exit = SUPERVISOR_EXIT_OK
    elif max_rc != 0:
        supervisor_exit = max_rc
    else:
        supervisor_exit = SUPERVISOR_EXIT_HARNESS_FAILED

    report = {
        "schema_version": REPORT_SCHEMA_VERSION,
        "timestamp_started_utc": run_started.isoformat(),
        "timestamp_finished_utc": run_ended.isoformat(),
        "wall_seconds": round((run_ended - run_started).total_seconds(), 3),
        "godot_binary": str(godot),
        "godot_binary_mtime_utc": godot_mtime_utc,
        "baseline_mode": args.baseline_mode or os.environ.get("GS_VISUAL_BASELINE_MODE", "compare"),
        "max_batch_rc": max_rc,
        "parsed_failures": parsed_failures,
        "empty_required_batches": empty_required_batches,
        "zero_assertion_required_batches": zero_assertion_required_batches,
        "hollow_required_cases": hollow_required_cases,
        "case_audit_missing_batches": case_audit_missing_batches,
        "case_audit_mismatch_batches": case_audit_mismatch_batches,
        # #906/#907: advisory-batch cases that asserted nothing, split by why.
        "zero_assertion_advisory_batches": zero_assertion_advisory_batches,
        "vacuous_advisory_cases": vacuous_advisory_cases,
        "allowlisted_vacuous_cases": allowlisted_vacuous_cases,
        "env_skipped_advisory_cases": env_skipped_advisory_cases,
        "summary_parse_failures": summary_parse_failures,
        "required_lifetime_failures": required_lifetime_failures,
        "timed_out_batches": timed_out_batches,
        # False when any batch timed out: `totals` and `total_rid_leak_bytes` then
        # sum only the batches that finished, so they UNDERSTATE both coverage and
        # leaks. Downstream consumers (the baseline_qa.yml step summary, any leak
        # comparison across two runs) must not present them as complete figures
        # while this is False (#677).
        "totals_authoritative": not timed_out_batches,
        "total_rid_leak_bytes": total_rid_leak_bytes,
        "supervisor_exit": supervisor_exit,
        "totals": totals,
        "batches": [r.to_dict() for r in results],
    }

    report_path = Path(args.report)
    if not report_path.is_absolute():
        report_path = (ROOT / report_path).resolve()
    report_path.parent.mkdir(parents=True, exist_ok=True)
    # Atomic write: serialize to a UNIQUELY-NAMED sibling temp file then
    # os.replace into the final path. Prevents downstream readers (e.g. the
    # workflow's PowerShell ConvertFrom-Json summary step) from blowing up on
    # a half-written report if the supervisor is killed mid-write.
    #
    # The temp file name must be unique per invocation: a fixed `.tmp` suffix
    # would let two concurrent supervisors clobber each other's temp file
    # before either os.replace lands, defeating the atomicity guarantee even
    # if the final `os.replace` itself is atomic. tempfile.mkstemp gives us
    # an O_CREAT|O_EXCL guarantee from the OS so the name is collision-free
    # even under heavy contention (local parallel runs, overlapping CI
    # retries, etc.). Keep the temp file in the same directory as the final
    # report so os.replace stays an atomic same-filesystem rename.
    import tempfile

    payload = json.dumps(report, indent=2).encode("utf-8")
    fd, tmp_path_str = tempfile.mkstemp(
        prefix=report_path.stem + ".",
        suffix=".tmp",
        dir=str(report_path.parent),
    )
    tmp_path = Path(tmp_path_str)
    try:
        with os.fdopen(fd, "wb") as tmp_file:
            tmp_file.write(payload)
            tmp_file.flush()
            os.fsync(tmp_file.fileno())
        os.replace(tmp_path, report_path)
    except Exception:
        # Clean up the temp file on any failure before re-raising — without
        # this, a failed write would leak a `.tmp` file next to the final
        # report on every error.
        try:
            tmp_path.unlink()
        except OSError:
            pass
        raise
    print(f"[run_gpu_harness] wrote {report_path}", flush=True)

    extra_suffix_parts: list[str] = []
    if timed_out_batches:
        # Named first: it qualifies every other number on the DONE line (#677).
        extra_suffix_parts.append(
            f"TIMED_OUT={timed_out_batches} (totals below are INCOMPLETE)"
        )
    if empty_required_batches:
        extra_suffix_parts.append(f"empty_required={empty_required_batches}")
    if zero_assertion_required_batches:
        extra_suffix_parts.append(
            f"zero_assertion_required={zero_assertion_required_batches}"
        )
    if total_rid_leak_bytes > 0:
        extra_suffix_parts.append(f"rid_leak_bytes={total_rid_leak_bytes}")
    if summary_parse_failures:
        extra_suffix_parts.append(f"summary_parse_failures={summary_parse_failures}")
    if required_lifetime_failures:
        extra_suffix_parts.append(f"required_lifetime_failures={required_lifetime_failures}")
    if hollow_required_cases:
        extra_suffix_parts.append(f"hollow_required_cases={hollow_required_cases}")
    if case_audit_missing_batches:
        extra_suffix_parts.append(f"case_audit_missing={case_audit_missing_batches}")
    if case_audit_mismatch_batches:
        extra_suffix_parts.append(f"case_audit_mismatch={case_audit_mismatch_batches}")
    if zero_assertion_advisory_batches:
        extra_suffix_parts.append(
            f"zero_assertion_advisory={zero_assertion_advisory_batches}"
        )
    if vacuous_advisory_cases:
        extra_suffix_parts.append(f"vacuous_advisory_cases={vacuous_advisory_cases}")
    if allowlisted_vacuous_cases:
        extra_suffix_parts.append(f"allowlisted_vacuous_cases={allowlisted_vacuous_cases}")
    if env_skipped_advisory_cases:
        extra_suffix_parts.append(f"env_skipped_advisory_cases={env_skipped_advisory_cases}")
    extra_suffix =(" " + " ".join(extra_suffix_parts)) if extra_suffix_parts else ""
    print(
        f"[run_gpu_harness] DONE max_rc={max_rc} cases={totals['test_cases_passed']}/{totals['test_cases_total']} "
        f"asserts={totals['assertions_passed']}/{totals['assertions_total']} failures={parsed_failures}"
        f"{extra_suffix}",
        flush=True,
    )

    return supervisor_exit


if __name__ == "__main__":
    sys.exit(main())
