# AGENTS.md — `tests`

Refines the root [`AGENTS.md`](../AGENTS.md) for the test and CI harness.
Full command reference: `docs/reference/build-test-ci.md`.

## Layout

- `tests/ci/` — guard checks, contract validators, baseline QA, GPU harness,
  and Python `unittest` tests (`test_*.py`). Entry point:
  `python tests/ci/run_module_tests.py` (`--guard-only` for the GPU-free lane).
- `tests/runtime/` — runtime validation harness, streaming/residency/GPU-stress
  GDScript scenarios, benchmark runner. Entry point:
  `python tests/runtime/run_runtime_validation.py --profile <profile>`.
- `tests/agentic/` — `unittest` tests for the `scripts/agentic` validators.

## Rules

- **Separate the tiers.** Structural/guard tests must stay deterministic and run
  without a GPU or a built binary where possible; runtime and performance tests
  are separate and may require hardware. Do not fold a hardware-dependent check
  into the guard lane.
- **Deterministic fixtures.** Use fixed seeds and the synthetic-asset helpers
  (`tests/runtime/prepare_synthetic_assets.py`); do not depend on wall-clock,
  network, or machine-specific paths. Real-scan visual validation is required for
  rendering-math changes but lives in its own lane, not the unit tests.
- **Never wait for asynchronous state with a fixed iteration count.** A loop that
  renders N frames and then asserts on something the *worker threads* produce is a
  race against machine speed, not a budget — the frames only poll. #879 measured
  it: first GPU residency needs ~1.2 s of wall clock and the frame count needed
  *falls* as the frames are slowed down, so a 16-frame warm-up covered 1.2 s on a
  slow runner and 0.2 s on a fast one, and the module's only
  `has_rendered_content()` proof went red when the runner got faster. Pump until
  the condition holds **or a wall-clock deadline expires**
  (`modules/gaussian_splatting/tests/gs_test_pump.h`), and make the deadline a
  `FAIL` that names what never became true. Three things make it a fix rather than
  a slower version of the bug: it must keep pumping (never sleep — the frames are
  what drive the async work), the deadline must never be a silent pass, and the
  deadline must bind the *pass* — readiness observed by a frame that ended past the
  bound is a failure, or a slow frame can manufacture the pass the bound exists to
  deny (PR #881). This
  does not conflict with the deterministic-fixture rule above: a deadline changes
  no passing run's verdict, whereas a frame budget makes the verdict depend on how
  fast the machine is. A fixed *lower* bound is fine; a fixed *upper* bound is the
  defect.
- **Read an image after `await GsRuntimeReport.frame_drawn()`, not after
  `RenderingServer.frame_post_draw`** (`tests/runtime/gs_runtime_report.gd`). With a
  separate render thread, `frame_post_draw` gives a random choice of this frame's image
  and the one before, with plain meshes too: a property of the engine. Do not answer it
  with a tolerance of one frame, which would hide a real one-frame error (#1811). At the
  next `process_frame` the image is exact, and the helper waits for that in this mode. Take
  a pose to compare with at `frame_pre_draw`: the next tick may come before the image.
- **`REQUIRE` does not abort in this build.** `disable_exceptions` defaults to
  `True`, so both `tests/SCsub` and `modules/gaussian_splatting/SCsub` define
  `DOCTEST_CONFIG_NO_EXCEPTIONS_BUT_WITH_ALL_ASSERTS`; doctest's abort path
  (`throwException()`) compiles to nothing and `REQUIRE` becomes a louder `CHECK`.
  So `REQUIRE(ptr != nullptr); ptr->f();` does not fail one case — it crashes the
  whole test binary and every case after it never runs. The same is true of
  `CHECK(ptr != nullptr); ptr->f();` in *every* build, and of the `WARN` family;
  the guard reads the accepted macro names out of doctest's own header, so all
  three spellings are covered. Guard a precondition explicitly instead:

  ```cpp
  if (!ptr) {
      FAIL("what was missing and why the case cannot continue");
      return;
  }
  ```

  The same applies to a **cardinality** precondition. `LocalVector::operator[]`
  and `CowData::get` abort unconditionally, so `REQUIRE(v.size() == 2); v[0];`
  kills the process before doctest prints its summary — the batch then reports
  `cases=0/0`, not a red test (#844, measured on #843). `CHECK` is worse: it
  never aborts under *any* doctest configuration. Guard those explicitly too:

  ```cpp
  if (v.size() != 2) {
      FAIL("expected 2 entries, got ", v.size());
      return;   // or an `else` branch, where independent assertions follow
  }
  ```

  `tests/ci/check_require_null_deref.py` carries two detectors — the null-ish
  one and the size-then-index one (#844) — but both are deliberately narrow (see
  its docstring): neither catches a dereference through an alias, and the
  size detector's window is a few statements. Write the guard, do not rely on
  the checker.
- **A green check must be able to fail.** Governing rules and the catalogue of
  recurring shapes: [evidence integrity](../docs/governance/evidence-integrity.md).
  In this directory specifically:
  - **Mutation-prove it.** Revert the fix, show the test goes RED, restore, show
    GREEN. Include a mutation that deletes the guard's **wiring**, not only its
    logic — a check invoked by no lane is the most common way one becomes
    decorative. This repo has shipped an enforced-but-unmatchable regex, and a
    pin test that ran in no lane.
  - **Never hand-author a fixture that claims to model a real producer's
    output.** Capture it from that producer. A parser/format contract test whose
    input was invented certifies a fiction and reads as proof the guard works —
    this repo shipped a skip-marker gate whose only test fabricated a column-0
    marker doctest never emits. This applies to *producer-format* fixtures only:
    synthetic corpora built by `tests/runtime/prepare_synthetic_assets.py`,
    malformed-input cases, and other constructed data remain the correct choice,
    because there the deterministic construction *is* the point. The test is
    whether the fixture asserts something about a format someone else produces.
  - **A ratchet compares against an immutable reference outside the change.**
    Not `HEAD` (in CI, `HEAD` *is* the change), not the document being checked.
    Fail closed when the reference cannot be resolved.
  - **Derive coverage lists; enumerate only policy.** A list that *describes*
    what exists — macro names, fields, lanes, workflow events — must be derived;
    hand-maintained ones drift. A list that *decides* policy, like
    `REQUIRED_BATCHES` in `tests/ci/run_gpu_harness.py`, is the contract itself
    and must stay explicit — deriving it would let the corpus redefine what is
    required. Ask whether a new item means the list is stale, or means someone
    must decide.
  - **Assert properties, not mechanisms.** *"No route can increase the set"*
    outlives *"this flag refuses"*.
  - **Say which mode a result came from.** Enforcement often sits behind
    `_is_ci()`; a local green can say nothing about CI.
- **Prove the mechanism ran before judging what it produced** (audit 2026-12-13).
  - **A requested setting is not evidence that it is active.** Write it, activate
    it (for pipeline settings, `reload_pipeline_feature_set`; `settings_changed`
    does not reach the feature set), then read back the *effective* value and
    record that. Run 48895176811 rendered every "divisor 8" arm at divisor 1.
    `tests/ci/check_test_evidence_guards.py` enforces the GDScript case.
  - **Before judging output, prove the feature was active** — with a control that
    changes the activity you observe. Output that looks right while the feature
    was off is the most expensive false green.
  - **Name every clock and frame counter with the boundary that advances it.** The
    device frame slot moves at `swap_buffers`, the engine's drawn-frame count at
    `increment_frames_drawn`, the compositor frame at `begin_frame`. A render call
    advances none of them. GPU cases that render use the shared fixture
    (`modules/gaussian_splatting/tests/gs_test_real_frame.h`), which asserts that
    every clock moved.
  - **An inventory hash is not behaviour identity.** A digest of paths and names
    stays the same when a body is gutted. Hash what the claim is about, or claim
    less.
  - **Do not fix platform timing by raising settle counts.** Inject the delay
    instead, and exercise both recovery paths: the late arrival and the early one.
  - **Ask of every oracle: would it still pass if the mechanism were removed or
    reset?** If yes, it is not evidence of the mechanism.
- **No unjustified baseline/threshold updates.** Never edit a golden baseline,
  performance threshold, or release-gate manifest just to make a test pass.
  Changing a baseline requires its own justification and review; treat it as a
  contract change, not a fix.
- **No generated artifacts in commits.** Reports, logs, `output/`, captured
  images, and `__pycache__` are build outputs, not source — keep them untracked.
- **Document what you ran.** PRs must list the exact test commands and their
  results. Where GPU/Windows hardware was unavailable, write "not run", never
  "passed".
- Python tests use the standard-library `unittest` style already in the repo
  (e.g. `tests/ci/test_renderer_release_gates.py`): load the module under test
  with `importlib.util.spec_from_file_location` and use `tempfile` fixtures. Do
  not add a new test-framework dependency.
