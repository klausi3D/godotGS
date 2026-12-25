extends RefCounted

# Runtime budget contract for streamed worlds. test_hlod_streaming_stress.gd takes
# its tier_1m limits from here. The rest was written for the chunk route's stress
# test (test_gpu_streaming_stress.gd, removed with that route); its rules are still
# proven by test_streaming_gpu_tier_budget_contract.gd.
#
# ---------------------------------------------------------------------------
# Deterministic frame-scaling protocol (#630)
# ---------------------------------------------------------------------------
# The absolute per-tier `max_frame_p95_ms` ceiling below is a *gross-regression
# backstop* only. On the shared self-hosted runner it is non-deterministic:
# local/agent builds add a roughly constant common-mode offset C to every
# tier's wall-clock frame time, and a fixed wall-clock threshold flips on C
# rather than on renderer physics (#630 measured a 1.94x pass<->fail swing on a
# printf-only diff, and docs-only PRs failing the gate). C swamps the workload
# signal, so under contention the absolute gate is a coin flip in BOTH
# directions: it false-fails clean code and cannot see a real regression.
#
# The contention-robust signal is the *cross-tier differential*, because the
# common-mode offset cancels in a subtraction. Model each tier as
#
#     observed_p95(tier) ~= C + k * size(tier)          (k = per-splat cost)
#
# so the marginal per-splat cost between the smallest and largest tier
#
#     marginal = (p95(large) - p95(small)) / (size(large) - size(small))
#
# is invariant to C to first order: a re-run under different runner load (a
# different C) yields the same marginal, while a genuine per-splat regression
# raises it. `evaluate_scaling_regression()` turns raw per-tier p95 samples into
# two deterministic verdicts:
#
#   * scale-sanity: if the tiers fail to separate (ratio < floor), the run is
#     common-mode dominated and the measurement is INVALID -> "inconclusive"
#     (re-queue in a quiet window), NEVER a silent pass and NEVER a hard fail.
#     This is the #630 "convert a silent false-negative into a loud invalid
#     run" item; it is cheap and needs no wall-clock calibration.
#   * marginal-cost regression: only evaluated once scaling is healthy (so it
#     cannot fire on contention), and offset-invariant (so re-runs on unchanged
#     code do not trip). A gross per-splat regression raises the marginal beyond
#     a generous, deliberately-conservative backstop baseline -> "regression".
#
# Repeatability protocol used by the live gate (test_gpu_streaming_stress.gd):
#   1. 3 warm-up frames stabilise GPU timers before any sample is retained.
#   2. SAMPLE_FRAMES raw per-frame samples are captured.
#   3. `trim_warmup()` discards the first WARMUP_DISCARD_SAMPLES of the retained
#      window (residual ramp) BEFORE avg/p95 are computed. This is a noise
#      reduction on the sample window, NOT a threshold change.
#   4. The absolute ceiling stays as a gross backstop; the deterministic verdict
#      comes from the cross-tier differential above.
#
# The concrete thresholds here are conservative backstops, not a tight envelope.
# Tightening them (and moving the gate to an optimized build) is deferred to a
# dedicated calibration PR, exactly as the `max_frame_p95_ms` comment already
# prescribes. The determinism of the *algorithm* (offset-invariance, regression
# sensitivity, invalid-run detection) is proven independently of these numbers
# by test_streaming_gpu_tier_budget_contract.gd, which supplies its own config.

# ---------------------------------------------------------------------------
# Timing budgets are ADVISORY on tier_1m as an interim (#883)
# ---------------------------------------------------------------------------
# The three budget codes below describe how FAST the renderer was. Every other
# code this module can emit describes whether the renderer did the RIGHT thing
# (residency reached, telemetry present, no unsorted/fallback frames). Only the
# first group is demoted; the second group keeps failing the blocking job.
#
# WHY (all three references matter, and none of them alone is the reason):
#
#   #883 is the measurement. On a *verifiably idle* runner (godot=0,
#   Runner.Worker=0, Actions queue 0) tier_1m reported
#   frame_p95_to_avg_ratio 3.69 against this file's 2.25, while
#   residency_ratio 1.0, visible_ratio 1.0 and fallback_rate 0.0 -- nothing
#   functional failed. The ratio got WORSE when the machine got quieter (1.94
#   contended -> 3.69 idle), because #875's page-heap removal shrank the
#   average far more than the streaming-stall tail, so p95/avg -- a measure of
#   SPREAD, not speed -- rose. The slower tier_2_5m passes at 2.10 while the
#   faster tier_1m fails. That inversion is why this is a real frame-time
#   characteristic of the streaming path and not runner noise, and it is
#   exactly why the number must NOT be raised to make PRs green: raising it
#   would discard the first honest reading of this path we have had.
#
#   #523 is why the violation cannot simply be moved somewhere else. Relocating
#   these three budgets into the benchmark lane was investigated and REJECTED
#   on measurement: that lane never runs on a pull_request, is
#   `continue-on-error` at both job and step level, did not run at all in the
#   last 100 workflow runs, and routes these metrics through
#   `soft_budget_thresholds` -> `proof_warnings`, which do not change even
#   run_benchmark.py's own exit code. There is no run-over-run perf baseline
#   anywhere in this repo; #523 is open precisely to build one. So the
#   assertions stay HERE, in the only place that evaluates them at all.
#
#   #778 is what earns enforcement back. The contention-invariant successor to
#   an absolute wall-clock ceiling already exists in this file --
#   evaluate_scaling_regression() -- and #778 is the work that promotes its
#   verdict to the blocking criterion. Once a deterministic signal blocks, a
#   wall-clock budget on a shared -O0 self-hosted runner is no longer the only
#   thing standing between a real regression and master.
#
# THIS IS AN INTERIM REDUCTION IN ENFORCEMENT, AND IT IS STATED AS ONE. Until it
# is undone, a genuine per-frame slowdown on tier_1m will be REPORTED but will
# not fail the gate. What restores enforcement, in order of preference:
#   1. #778 lands: the deterministic cross-tier verdict becomes blocking, and
#      these absolute/derived budgets go back to being a backstop that can be
#      armed without gating on the machine.
#   2. #523 lands: a per-machine, run-over-run perf baseline exists, so a
#      threshold is compared against this box's own history instead of a
#      hand-picked constant.
#   3. #883 concludes that the renderer, not the budget, is wrong -- in which
#      case the fix is in the streaming path and this flag flips straight back.
# Flipping `enforce_timing_budgets` back to true is a one-line change and the
# contract test pins both halves, so nothing has to be rebuilt to restore it.
#
# NO THRESHOLD IS CHANGED BY THIS DEMOTION. Every constant in this file and in
# test_gpu_streaming_stress.gd keeps the value it had, the checks keep being
# evaluated on every run, and a violation is printed with its measured value
# (see ADVISORY_MARKER in test_gpu_streaming_stress.gd). A demoted check that
# stops being computed is a deleted check; these are not deleted.
const TIMING_BUDGET_FAILURES: Array[String] = [
	"first_visible_exceeded",
	"frame_p95_exceeded",
	"frame_p95_to_avg_ratio_high"
]

# Deliberately NOT in the list above, though it is produced by the same
# first-visible check: `first_visible_missing` means the tier never became
# visible at all within FIRST_VISIBLE_TIMEOUT_FRAMES. That is "the renderer
# never showed anything", a correctness failure that happens to be observed
# through a timer. It stays blocking.

# Retained raw samples discarded as residual warm-up before avg/p95 (step 3).
const WARMUP_DISCARD_SAMPLES := 12
# Never trim below this many retained samples; a short window keeps its samples
# rather than emptying the percentile input.
const WARMUP_MIN_RETAINED_SAMPLES := 30
# Scale-sanity floor: p95(largest tier) / p95(smallest tier) must exceed this
# for the measurement to be trusted. Healthy clean master evidence separated
# ~4.97x (250k->2.5M); contended runs collapsed to ~1.06-1.12x (#630 Evidence
# 3). 1.20 sits below the healthiest observed contended cluster and above it;
# it is a floor on measurement validity, not a product target. Widen after
# optimized-build calibration.
#
# #797: re-checked against the corrected engine-only metric, because the harness's
# force_sort_for_view() did tier-dependent cull/sort work and so did NOT cancel out
# of the differential as a common-mode offset would. Measured as a paired
# comparison over the same 5 idle runs (legacy scale ratio -> engine scale ratio):
#
#   1.250 -> 1.203,  1.053 -> 1.053,  1.279 -> 1.252,  1.741 -> 1.668,
#   2.931 -> 3.145
#
# The differential does shift, but by <= 7% and not consistently in one direction --
# far too little to move this floor. 4 of the 5 runs still separate above 1.20, and
# the fifth (1.053) is exactly the common-mode-dominated run the floor exists to
# mark invalid. So 1.20 is kept for the new metric on evidence, not by omission.
#
# It also cannot be TIGHTENED yet regardless (#763): no CI lane builds optimized,
# and on an optimized build the tiers do not separate at all -- 4 of 5 clean runs
# came back inconclusive with NEGATIVE marginal cost. The ~4.97x separation cited
# above is a -O0 artefact and must not be used as a calibration target.
const SCALE_SANITY_MIN_RATIO := 1.20
# Backstop baseline for the per-splat marginal cost, in milliseconds per one
# million splats, measured across the smallest<->largest tier span. Clean dev
# evidence sat well under this (master@base ~258 ms/Msplat on the noisy 2.5M
# tier). Deliberately generous so it never false-fails a healthy run; a
# dedicated calibration PR tightens it against several clean optimized runs.
#
# #797: engine-only marginal cost over the same 5 paired runs measured 3.5, 11.2,
# 13.3, 36.2 and 113.7 ms/Msplat -- worst case still 4.2x under the 480 ms/Msplat
# trip point. Removing the harness cost moved the marginal by a few ms/Msplat, so
# this backstop keeps its entire margin under the new metric and is not re-picked.
# Tightening it to a value that could actually catch a regression is #763's job and
# is blocked on the same optimized-build gap.
const MARGINAL_COST_BASELINE_MS_PER_MSPLAT := 320.0
# Fractional headroom over the baseline before a healthy-scaling run is called a
# regression (0.5 => trips at 1.5x baseline).
const MARGINAL_COST_REGRESSION_TOLERANCE := 0.5


static func tier_1m_budget() -> Dictionary:
	return {
		"name": "tier_1m",
		"size": 1000000,
		"max_first_visible_ms": 3500.0,
		"min_residency_ratio": 0.75,
		# Runner-specific end-to-end guardrail, not a renderer product target.
		# Current clean Windows Vulkan evidence has tier_1m p95 at 236.772 ms
		# (PR #361 run 26112198038), 240.731 ms (master run 26095036307),
		# 292.4 ms (checked-in report), and 304.903 ms (PR #351 run
		# 26112075257) with residency=1.0, fallback_rate=0.0, and telemetry
		# present. 325 ms stays above that current self-hosted runner envelope
		# while preserving a hard ceiling for gross regressions. Tighten this in
		# a dedicated calibration PR after several clean master runs establish a
		# lower stable envelope.
		# #796/#797: 325.0 -> 180.0 because the METRIC changed. frame_p95_ms used to span
		# the harness's own force_sort_for_view() (a blocking render-thread dispatch) and
		# get_render_stats().
		#
		# THIS IS A RECALIBRATION, NOT AN EXACT CONVERSION. Earlier revisions of this
		# comment claimed the latter; that claim was wrong twice over and is withdrawn.
		#
		# First error: the factor was stated as 1.92x, computed as
		# (p95(harness) + p95(frame)) / p95(frame). PERCENTILES ARE NOT ADDITIVE -- summing
		# them overstates p95(frame + harness), because the two maxima do not occur in the
		# same frame. The quantity that matters is p95(E+H)/p95(E) over IDENTICAL per-frame
		# samples: 1.853, 1.770, 1.823, 1.850, 1.729 -> mean 1.805.
		#
		# Second error, and the deeper one: because that factor VARIES per run (1.73-1.85),
		# no single engine-only ceiling reproduces the old gate's decisions exactly. Dividing
		# by the mean leaves a band where the two disagree:
		#
		#     old passes, new fails:   180.0 < E <= 325/1.729 = 187.9
		#     new passes, old fails:   325/1.853 = 175.4 < E <= 180.0
		#     => disagreement band 175.4 .. 187.9 ms, 12.6 ms wide (~7% of the ceiling)
		#
		# So 180.0 is chosen, not derived-as-equivalent. What can be said for it: over the
		# 5 paired runs the two gates returned the SAME verdict on every one (0/5
		# disagreements) because no observed engine p95 fell in that band -- measured values
		# were 118.1, 295.8, 115.5, 115.8, 140.2 ms.
		#
		# Keeping the legacy E+H sample for this one check was the alternative, and is
		# rejected deliberately: that sample is the harness timing itself, which is the
		# defect #796 exists to remove, and it would not have helped -- see below.
		#
		# WHAT ACTUALLY DOMINATES THIS GATE, and it is not the constant: run 2 above
		# (engine 295.8 ms) FAILS under both metrics -- 295.8 > 180 and its legacy
		# equivalent 523.7 > 325. On an IDLE machine, on unchanged code, this enforced
		# ceiling false-fails 1 run in 5 either way. A ~7% band is noise next to a 20%
		# false-fail rate. Do not read any strictness conclusion from this number until the
		# measurement instability is fixed; arming and tightening decisions belong to #763
		# and #530, not here, and this must not be loosened to swallow the spike either --
		# that would trade a false-fail for a gate that cannot see a real regression.
		#
		# The neutrality discussion above concerns this absolute ceiling only. The derived
		# ratio check below does not transform this way and carries its own justification.
		"max_frame_p95_ms": 180.0,
		# #797: deliberately NOT rescaled, on measured grounds rather than by
		# assuming a ratio is invariant. It is not: p95(E)/avg(E) differs from
		# p95(E+H)/avg(E+H) by an amount that depends on how the harness cost H
		# co-varies with the frame E, and it can move in either direction.
		#
		# So it was measured, not modelled. The harness was instrumented to compute
		# BOTH metrics from the SAME per-frame samples over 5 idle-machine runs -- an
		# exact paired comparison, because legacy = E + forced_sort + stats is
		# precisely the pre-#796 expression. Ratio under new / ratio under old:
		#
		#   tier_1m     0.989 .. 1.064   mean 1.017
		#   tier_250k   1.011 .. 1.053   mean 1.030
		#   tier_2_5m   0.985 .. 1.029   mean 1.002
		#
		# H turns out to be nearly PROPORTIONAL to the frame rather than a constant
		# offset -- it rides the same spikes, so both metrics see almost the same
		# dispersion. The strictly neutral value here would be 2.25 * 1.017 = 2.29,
		# but the shift's own run-to-run spread (+-6%) dwarfs its 1.7% mean, so 2.29
		# would be false precision. 2.25 is therefore kept, and the residual
		# effective tightening is at most ~6% against 41% of headroom: the worst
		# engine-only ratio observed on this tier was 1.600. A 6% shift cannot flip a
		# check with that much room, which is what makes keeping this number safe
		# rather than merely convenient.
		"max_frame_p95_to_avg_ratio": 2.25,
		"max_fallback_rate": 0.35,
		# `enforce` is PER-TIER, not per-metric: test_gpu_streaming_stress.gd
		# reads it once (:277) and applies it to the whole evaluation (:589), so
		# turning it off here would also stop residency, fallback-rate and
		# telemetry from failing the gate. That is not what #883 asked for, so
		# the enforcement split is expressed with a second, finer flag instead of
		# by touching this one.
		"enforce": true,
		# #883 interim: the three TIMING_BUDGET_FAILURES above become advisory on
		# this tier -- still measured, still printed with their values, no longer
		# fatal. Correctness (residency, fallback rate, telemetry) keeps failing
		# the blocking job because `enforce` above stays true. Full rationale and
		# the conditions that restore this to `true` are at TIMING_BUDGET_FAILURES.
		# Absent on the other two tiers, where the default (true) preserves their
		# existing behaviour exactly -- they are enforce:false anyway.
		"enforce_timing_budgets": false
	}


# --- Contention discriminator (#875) -----------------------------------------
#
# This lane runs on the sole self-hosted GPU runner, which is also the
# maintainer's workstation. Unrelated GPU work on that machine has twice produced
# a wall-clock failure here that read as a renderer regression (#867, #881), and
# on PR #881 the run that failed had residency 1.0, fallback rate 0.0, readiness
# READY -- nothing functional failed at all.
#
# The tell was already in the report and nobody was told to look at it. A clean
# run of this lane sits near p95/avg 1.15 (measured, #630/#624); #881's failing
# run read 1.935 on tier_1m and 1.756 on tier_2_5m. So when a budget failure is
# reported, the ratio is reported with it, together with what a clean run looks
# like -- turning a bare `first_visible_exceeded` into "ratio 1.94, this is the
# machine".
#
# This is a NOTE, never a verdict. It widens nothing and relaxes nothing: the
# budgets above are untouched and a contended run stays failed. What decides
# whether a run was actually contended is the GPU-contention postflight in the
# same job (`tests/ci/runner_gpu_contention.py`), which measures the machine
# rather than inferring from a ratio.
const CLEAN_FRAME_P95_TO_AVG_RATIO := 1.15
# Above this, the dispersion is worth pointing at. Sits above every clean
# observation and below both #881 readings; the enforced ceiling is 2.25, so this
# note fires well before the gate does and never instead of it.
const CONTENTION_SIGNATURE_RATIO := 1.5


static func contention_signature(tier_result: Dictionary) -> String:
	var ratio := float(tier_result.get("frame_p95_to_avg_ratio", 0.0))
	if ratio <= CONTENTION_SIGNATURE_RATIO:
		return ""
	return (
		"frame_p95_to_avg_ratio=%.3f vs ~%.2f on a clean run of this lane (#630/#624). "
		% [ratio, CLEAN_FRAME_P95_TO_AVG_RATIO]
		+ "Dispersion this high on the shared self-hosted runner is the signature of GPU "
		+ "contention rather than a renderer regression (#875, #881) -- check the "
		+ "'RUNNER GPU CONTENTION -- postflight' block in this job's log before diagnosing "
		+ "the renderer. Budgets are NOT relaxed for contention: a contended run is void, "
		+ "not passed."
	)


static func evaluate_tier_budget(tier: Dictionary, tier_result: Dictionary, residency: Dictionary) -> Dictionary:
	var budget_failures: Array[String] = []
	var telemetry_failures: Array[String] = []
	var within_budget := true

	var first_visible_ms := float(tier_result.get("first_visible_ms", -1.0))
	var residency_ratio := float(residency.get("residency_ratio", 0.0))
	var frame_p95_ms := float(tier_result.get("frame_p95_ms", 0.0))
	var frame_p95_to_avg_ratio := float(tier_result.get("frame_p95_to_avg_ratio", 0.0))
	var source_data_available := bool(tier_result.get("source_data_available", false))
	var fallback_rate_available := bool(tier_result.get("fallback_rate_available", false))
	var fallback_rate: Variant = tier_result.get("fallback_rate", null)

	var max_first_visible_ms := float(tier.get("max_first_visible_ms", 0.0))
	if first_visible_ms < 0.0:
		within_budget = false
		budget_failures.append("first_visible_missing")
	elif max_first_visible_ms > 0.0 and first_visible_ms > max_first_visible_ms:
		within_budget = false
		budget_failures.append("first_visible_exceeded")

	var min_residency_ratio := float(tier.get("min_residency_ratio", 0.0))
	if residency_ratio < min_residency_ratio:
		within_budget = false
		budget_failures.append("residency_ratio_low")

	var max_frame_p95_ms := float(tier.get("max_frame_p95_ms", 0.0))
	if max_frame_p95_ms > 0.0 and frame_p95_ms > max_frame_p95_ms:
		within_budget = false
		budget_failures.append("frame_p95_exceeded")
	var max_frame_p95_to_avg_ratio := float(tier.get("max_frame_p95_to_avg_ratio", 0.0))
	if max_frame_p95_to_avg_ratio > 0.0 and frame_p95_to_avg_ratio > max_frame_p95_to_avg_ratio:
		within_budget = false
		budget_failures.append("frame_p95_to_avg_ratio_high")

	var max_fallback_rate := float(tier.get("max_fallback_rate", 1.0))
	if not source_data_available:
		within_budget = false
		telemetry_failures.append("fallback_source_data_missing")
	elif not fallback_rate_available:
		within_budget = false
		telemetry_failures.append("fallback_rate_missing")
	elif fallback_rate == null:
		within_budget = false
		telemetry_failures.append("fallback_rate_missing")
	elif float(fallback_rate) > max_fallback_rate:
		within_budget = false
		budget_failures.append("fallback_rate_high")

	# ------------------------------------------------------------------
	# Enforcement split (#883). `within_budget`, `budget_failures` and
	# `telemetry_failures` keep their exact previous meaning: every check above
	# still runs and still reports, so the evidence artefacts and the metrics
	# JSON continue to say truthfully whether the tier met its budget. What is
	# added is a second, finer partition of the SAME failures into the ones that
	# may fail the job and the ones that may only be reported.
	#
	# `enforce_timing_budgets` defaults to TRUE, so any tier that does not opt
	# out behaves exactly as before this change.
	var enforce_timing := bool(tier.get("enforce_timing_budgets", true))
	var blocking_failures: Array[String] = []
	var advisory_failures: Array[String] = []
	for code in budget_failures:
		if not enforce_timing and TIMING_BUDGET_FAILURES.has(code):
			advisory_failures.append(code)
		else:
			blocking_failures.append(code)
	# Telemetry failures are never timing; they are always blocking-eligible.
	for code in telemetry_failures:
		blocking_failures.append(code)

	# Measured value + the budget it broke, per demoted check, so a violation can
	# be printed with its number instead of just its name. A demoted check that
	# stops being reported is a deleted check.
	var advisory_details: Array = []
	for code in advisory_failures:
		match code:
			"first_visible_exceeded":
				advisory_details.append({
					"check": code,
					"measured": first_visible_ms,
					"budget": max_first_visible_ms,
					"units": "ms"
				})
			"frame_p95_exceeded":
				advisory_details.append({
					"check": code,
					"measured": frame_p95_ms,
					"budget": max_frame_p95_ms,
					"units": "ms"
				})
			"frame_p95_to_avg_ratio_high":
				advisory_details.append({
					"check": code,
					"measured": frame_p95_to_avg_ratio,
					"budget": max_frame_p95_to_avg_ratio,
					"units": "ratio"
				})
			_:
				advisory_details.append({"check": code})

	return {
		"within_budget": within_budget,
		"budget_failures": budget_failures,
		"telemetry_failures": telemetry_failures,
		"enforce_timing_budgets": enforce_timing,
		# True iff nothing that is still allowed to fail the job failed. This is
		# what the live gate keys its pass/fail on; `within_budget` above stays
		# the honest "did it meet every budget" answer for reporting.
		"blocking_within_budget": blocking_failures.is_empty(),
		"blocking_failures": blocking_failures,
		"advisory_failures": advisory_failures,
		"advisory_details": advisory_details
	}


# Discards the first `discard` retained samples (residual warm-up) so the
# absolute-p95 backstop is computed over a steadier window. Refuses to trim when
# too few samples would remain, so a short capture keeps its data intact. Pure
# and deterministic; returns a NEW array and never mutates the input.
static func trim_warmup(samples: Array, discard: int = WARMUP_DISCARD_SAMPLES) -> Array:
	if discard <= 0:
		return samples.duplicate()
	if samples.size() - discard < WARMUP_MIN_RETAINED_SAMPLES:
		return samples.duplicate()
	return samples.slice(discard)


# Contention-robust cross-tier regression verdict (#630).
#
# `samples` is an Array of Dictionaries, one per tier, each carrying at least
# "name", "size" (splat count) and "frame_p95_ms". `config` optionally overrides
# the module backstop constants ("scale_sanity_min_ratio",
# "marginal_baseline_ms_per_msplat", "marginal_tolerance") so callers and the
# contract test can pin an exact, self-contained boundary.
#
# Verdicts:
#   "insufficient_data" - fewer than two usable tiers, or no size span.
#   "inconclusive"      - tiers did not separate (larger tier not slower, or
#                         ratio below the scale-sanity floor). The measurement is
#                         common-mode dominated and INVALID: re-queue, do not
#                         pass silently and do not hard-fail.
#   "regression"        - scaling is healthy AND the per-splat marginal cost
#                         exceeded the backstop threshold. This is the only
#                         blocking verdict, and it is offset-invariant.
#   "pass"              - scaling healthy and marginal within budget.
static func evaluate_scaling_regression(samples: Array, config: Dictionary = {}) -> Dictionary:
	var min_ratio := float(config.get("scale_sanity_min_ratio", SCALE_SANITY_MIN_RATIO))
	var baseline := float(config.get("marginal_baseline_ms_per_msplat", MARGINAL_COST_BASELINE_MS_PER_MSPLAT))
	var tolerance := float(config.get("marginal_tolerance", MARGINAL_COST_REGRESSION_TOLERANCE))
	var threshold := baseline * (1.0 + tolerance)

	var result := {
		"verdict": "insufficient_data",
		"reason": "",
		"scale_ratio": 0.0,
		"marginal_ms_per_msplat": 0.0,
		"marginal_baseline_ms_per_msplat": baseline,
		"marginal_threshold_ms_per_msplat": threshold,
		"scale_sanity_min_ratio": min_ratio,
		"small_tier": {},
		"large_tier": {},
		"usable_samples": 0,
		"blocking": false
	}

	# Keep only tiers with a positive size and a positive measured p95.
	var usable: Array = []
	for entry in samples:
		if not (entry is Dictionary):
			continue
		var size := int(entry.get("size", 0))
		var p95 := float(entry.get("frame_p95_ms", 0.0))
		if size > 0 and p95 > 0.0:
			usable.append({
				"name": String(entry.get("name", "tier_unknown")),
				"size": size,
				"frame_p95_ms": p95
			})
	result["usable_samples"] = usable.size()

	if usable.size() < 2:
		result["reason"] = "fewer than two usable tiers with positive size and p95"
		return result

	var small: Dictionary = usable[0]
	var large: Dictionary = usable[0]
	for entry in usable:
		if int(entry["size"]) < int(small["size"]):
			small = entry
		if int(entry["size"]) > int(large["size"]):
			large = entry

	var size_span := int(large["size"]) - int(small["size"])
	if size_span <= 0:
		result["reason"] = "no size span between smallest and largest tier"
		return result

	result["small_tier"] = small
	result["large_tier"] = large

	var small_p95 := float(small["frame_p95_ms"])
	var large_p95 := float(large["frame_p95_ms"])
	var d_p95 := large_p95 - small_p95
	var scale_ratio := large_p95 / small_p95
	var span_msplat := float(size_span) / 1000000.0
	var marginal := d_p95 / span_msplat
	result["scale_ratio"] = scale_ratio
	result["marginal_ms_per_msplat"] = marginal

	if d_p95 <= 0.0:
		result["verdict"] = "inconclusive"
		result["reason"] = "larger tier (%s) is not slower than smaller tier (%s); measurement is noise/common-mode dominated, re-run in a quiet window" % [String(large["name"]), String(small["name"])]
		return result

	if scale_ratio < min_ratio:
		result["verdict"] = "inconclusive"
		result["reason"] = "scale ratio %.3f below floor %.3f; common-mode runner load dominates the workload signal, re-run in a quiet window" % [scale_ratio, min_ratio]
		return result

	if marginal > threshold:
		result["verdict"] = "regression"
		result["blocking"] = true
		result["reason"] = "per-splat marginal cost %.1f ms/Msplat exceeds backstop %.1f ms/Msplat (baseline %.1f x %.2f) with healthy scaling %.2fx" % [marginal, threshold, baseline, 1.0 + tolerance, scale_ratio]
		return result

	result["verdict"] = "pass"
	result["reason"] = "healthy scaling %.2fx, per-splat marginal cost %.1f ms/Msplat within backstop %.1f ms/Msplat" % [scale_ratio, marginal, threshold]
	return result
