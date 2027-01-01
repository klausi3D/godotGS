# Runtime Validation Harness

`tests/runtime/run_runtime_validation.py` runs runtime harnesses (C++ and GDScript) and writes:

- `tests/runtime/runtime_validation_report.json` (default; override per invocation with
  `--report-path`. The two CI invocations in `baseline_qa.yml` (headless-ci in `cpu-tests`,
  streaming-gpu-ci in `gpu-tests`) write distinct `runtime_validation_report_<profile>.json`
  paths so neither profile's report truncates the other's, and both are uploaded.)

## Completion Marker (T3 / #891)

`passed` is not the fall-through. A scenario proves completion by printing, on the
terminal success path, exactly one line:

```
[RUNTIME_PASS] {"scenario": "<registry name>", "assertions": <int>}
```

GDScript scenarios emit it through the shared `tests/runtime/gs_runtime_report.gd`
(`ok()` counts each verified check; `emit_pass()` prints the marker); the C++ harnesses
emit it themselves via their `GS_ASSERT` counters. The harness only verifies the marker —
it never synthesises it. The `scenario` field must equal the registry name of the
scenario under classification (mismatch = failure, so a copy-pasted emitter cannot vouch
for another scenario); a malformed payload, a duplicate marker line, or an untracked
`assertions: 0` claim is a failure too. A scenario that legitimately asserts nothing
needs BOTH a `no_assertions_reason` string in the payload AND an unexpired entry in
`runtime_scenarios.json`'s `zero_assertion_allowlist` (fields: `scenario`, `reason`,
`issue_url`, `owner`, `expires_utc`); an entry whose scenario reports `assertions > 0`
fails as stale and must be removed in the same change.

**A missing marker is a failure.** Only a profile that sets `fail_on_skip` to `false` and
needs no renderer proof still records the advisory status `no_completion_marker`; no shipped
CI profile does. Two more checks keep absence from passing: every GDScript registry scenario
must be selected by at least one CI profile (`headless-ci`, `streaming-gpu-ci`, `release-ci`
or `gs-combined-1`), and a run that executes no scenario fails. The two C++ scenarios run in
no CI lane (`--skip-cpp` is universal).

**A scenario needs a minimum number of assertions.** `minimum_assertions` in
`runtime_scenarios.json` has an entry for every scenario, about half of the lowest count of
recent clean CI runs; with fewer assertions the scenario fails. A new scenario needs an
entry. To lower one, add a record with `scenario`, `minimum` and `reason` to
`minimum_assertions_lowered`: the contract test compares the list with the PR base. Full contract:
`run_runtime_validation.py`'s module docstring and
`docs/architecture/adr-phase1-guard-hardening.md` section 4.

## Scenario Profiles

Runtime scenarios are defined declaratively in:

- `tests/runtime/runtime_scenarios.json`

The canonical headless CI profile is `headless-ci`.
The canonical release-ready profile remains `release-ci` (default for explicit runtime
validation, and the nightly evidence lane — see [CI Integration](#ci-integration)).
The focused canonical node proof profile is `node-asset-gpu-ci`.
The canonical blocking GPU-backed streaming profile is `streaming-gpu-ci`.
The game-scene acceptance gate is `gs-combined-1` (see [GS-COMBINED-1](#gs-combined-1)).
`--list-profiles` only lists runtime validation profiles; the benchmark proof surfaces are
separate and live in the benchmark workflow/docs.
List profiles:

```bash
python3 tests/runtime/run_runtime_validation.py --list-profiles
```

Run a specific profile:

```bash
python3 tests/runtime/run_runtime_validation.py --profile stress-only
```

Profile-selected runtime mode is now part of the scenario config. Override it only when
you intentionally need a different execution surface:

```bash
python3 tests/runtime/run_runtime_validation.py \
  --profile streaming-gpu-ci \
  --gd-mode gpu-vulkan
```

Override profile selection with explicit tests:

```bash
python3 tests/runtime/run_runtime_validation.py \
  --profile release-ci \
  --gd-test "HLOD Streaming Stress" \
  --cpp-test "Runtime Modifications"
```

Use explicit script paths instead of named GDS tests (mutually exclusive with `--gd-test`):

```bash
python3 tests/runtime/run_runtime_validation.py \
  --gd-script tests/runtime/test_hlod_streaming_stress.gd
```

## C++ Harness Link Modes

By default, C++ runtime harnesses compile in `standalone` mode (mock-only).

To exercise module-linked harness builds, pass `--cpp-link-mode module-linked`
and a JSON manifest via `--cpp-build-manifest`:

```bash
python3 tests/runtime/run_runtime_validation.py \
  --cpp-link-mode module-linked \
  --cpp-build-manifest tests/runtime/module_link_manifest.json \
  --skip-gd
```

Manifest schema:

```json
{
  "include_dirs": [".", "modules/gaussian_splatting"],
  "compile_flags": ["-DDEBUG_ENABLED"],
  "link_flags": ["-L/path/to/libs", "-lgaussian_splatting_runtime"]
}
```

## Schema Validation

The runner validates the generated summary payload structure before exit.

- `schema_valid=true` and `schema_errors=[]` are required for a successful run.
- Schema validation failure returns a non-zero exit code.

This makes report-shape regressions fail in CI instead of silently passing.

The report also says what was tested: `schema` (the report format), `commit` (of the checkout)
and `godot_version` (what the tested binary prints for `--version`). A value that could not be
read is null, and so is `godot_version` with `--skip-gd`. The release candidate gate refuses a report whose `commit` or binary is not the
candidate's. When you change the report format, change `REPORT_SCHEMA` too.

## CI Integration

Headless CI entrypoints (`make test-runtime`, `tests/ci/run_baseline_qa.py`, and the
headless structural gate in GitHub Actions) execute:

- `--profile headless-ci`

The release-ready runtime profile `release-ci` runs as a **nightly evidence lane**, not
as a required PR gate. `.github/workflows/release_ci_runtime.yml` (triggers: `schedule`
nightly + `workflow_dispatch`) executes it on the self-hosted Linux GPU runner:

- `--profile release-ci --gd-mode gpu-vulkan --skip-cpp --fail-on-skip`

`--skip-cpp` mirrors the other self-hosted GPU jobs (the check set is unchanged from the
Windows-runner era), so the lane exercises the GDScript runtime suite plus the required
renderer proof. This is an evidence lane; baseline QA CI
does **not** run `release-ci`.

`release-ci` and `node-asset-gpu-ci` require at least one runtime test to emit
`renderer_proof_status=passed` in its `[RUNTIME_METRICS]` payload. A skipped or
unavailable local RenderingDevice is still reported explicitly, but it fails those
proof-required profiles instead of looking like green renderer evidence.

The blocking streaming-specific GPU runtime gate (in `baseline_qa.yml` `gpu-tests`) uses:

- `--profile streaming-gpu-ci`

This keeps headless CI honest about what can actually execute, wires the broader
release-ready profile as a nightly non-headless evidence lane, and keeps one explicit
blocking streaming gate for world-streaming and residency regressions.

## GS-COMBINED-1

`--profile gs-combined-1` runs the hard gate of
`docs/architecture/adr-one-route-many-producers.md` section 9 in two variants: A (a
chunk-streamed world) and B (the same content as a V4 paged HLOD world). Pieces:

- `gs_combined_1_content.gd` generates the content from a fixed seed (no binary fixture);
- `gs_combined_1_harness.gd` renders 600 fixed-step frames and writes a record of what
  each frame showed and what the renderer said (`test_gs_combined_1_variant_{a,b}.gd`
  select the variant; `gs_combined_1_project/project.godot` is the pinned settings file);
- `gs_combined_1_verdict.py` judges the record and screenshots and runs the forcing
  controls on the record (unit-tested by `test_gs_combined_1_verdict.py` in `--guard-only`).
- V1 requires **NumPy and Pillow**. In each variant it checks A1–A4 on each view for the
  600-frame split sequence. At eight sample frames `gs_combined_1_panels.py` compares the
  two displayed halves to their source views. Keep all 24 split PNGs beside `record.json`
  in its `A` or `B` directory for replay. The source images have recorded digests. The
  window comparison cannot tell apart identical draws. The measurements are in
  `assertions.V1.detail.panels` in `verdict.json`;
- `gs_combined_1_expectations.json` lists each assertion that is blocked today, with its
  issue and the exact failure codes the block covers;
- `gs_combined_1_gpu_state.py` records the machine during each variant in `gpu_state.json`
  (GPU clocks, temperature, power, throttle reasons, visible GPU processes, CPU steal time;
  #1835). Samples and frames both carry `unix_time`. It changes no verdict, and a source
  that gave nothing says `not_recorded`. The job summary shows P1 with the clock of the
  timed frames and says "clock not stable" above 3 %: such a P1 compares with nothing.

Each assertion is `live-pass`, `live-fail` (a failure no block explains), `blocked` (red,
explained by its issue) or `stale-block` (listed as blocked but passing; the entry must be
removed). A scenario passes only when every assertion is `live-pass` and nothing is
blocked. Records, verdicts and screenshots land in `tests/runtime/build/gs_combined_1/`.
The lane is `.github/workflows/gs_combined_1.yml`: reported on every PR that touches its
paths, not required yet (what is missing: `docs/governance/github-settings.md`).

```bash
python tests/runtime/run_runtime_validation.py --godot-binary <binary> \
  --profile gs-combined-1 --gd-mode gpu-vulkan --skip-cpp --fail-on-skip
```

P1/P2 are only valid on an optimized build: the lane that built the binary sets
`GS_COMBINED_1_BUILD_OPTIMIZED=1`; without it P1/P2 report `invalid:build_not_optimized`.

Benchmark evidence collection is separate from the canonical runtime gate and uses the
benchmark runner lane selector instead of runtime validation profiles:

- `openworld-proof-dev` = `city_flyover`
- `openworld-proof-weekly` = `long_soak`

That benchmark path resolves lane assets through the project-local
`benchmark_asset_manifest.json`. Benchmark classifications in that manifest are
authoritative for what a lane proves. Lanes that still resolve to `test_splats.ply`
are smoke/support evidence only and should not be cited as representative chunked
streaming coverage. That means the current `openworld-proof-dev` surface is
boundary-crossing smoke support, and
`openworld-proof-weekly` is still city-roam soak smoke support rather than
`100M city` proof. The benchmark surfaces above are evidence-only and do not
create a second blocking streaming gate.

## GS-ROOM-1

A small room to walk through, with 14 checks of its pictures. It holds splat walls, two lamps with shadows, a pane of
glass in front of splats and one behind a splat curtain, particles, a walking character and a door to a second splat level.
Like the starter template it uses the separate render thread and MSAA. Needs numpy and a display. Written for
Linux and Windows; not yet tried on Windows.

```bash
python3 tests/runtime/gs_room_1.py play    --binary <binary>
python3 tests/runtime/gs_room_1.py capture --binary <binary> --out <folder>
python3 tests/runtime/gs_room_1.py compare --before <folder> --after <folder> --out <folder>
python3 tests/runtime/gs_room_1.py check   --binary <binary> --out <folder>
# On Linux without a display and without a graphics card (Mesa llvmpipe):
VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json xvfb-run -a -s "-screen 0 1280x1024x24" \
  python3 tests/runtime/gs_room_1.py check --binary <binary> --out <folder> --frames 10 --walk-size 960 540
```

`play`: WASD and mouse walk, E opens the door to the other level, 1 and 2 switch the lamps, the mouse wheel dims them, C
stops the character, P saves a picture (in `tests/output/gs_room_1_play/`, or in `--out`), Esc quits. `capture` takes 12
fixed pictures. `compare` writes before, after and difference side by side, and a table; it gives no verdict. `check` judges
and writes `verdict.md`.
`capture` and `check` need a new or empty `--out` folder, or one of an earlier run, whose results they replace. Every report
names the commit and the digest of the binary, and `compare` warns when both sides come from the same build.

**Moving shadow.** Unset `GS_ROOM_SCAN` and use a new folder for each size. This separate check uses the generated
room in Forward+ and has no timing result.

```bash
python3 tests/runtime/gs_room_1.py shadow-poses --binary <binary> --out <new-folder> --size 960 540
python3 tests/runtime/gs_room_1.py shadow-poses --binary <binary> --out <another-folder> --size 1280 800
```

The character takes the poses at local frames 480, 540, 600 and 660 of `light_shadow` under the fixed Omni lamp at
energy 16. First all six parts cast throughout the movement, then he repeats the poses without casting. Each picture
settles before capture. The splat room (`pictures`) and mesh floor and wall (`references`) each have an empty view to
exclude the character's own pixels. The shadow is where casting darkens the mean RGB by more than 3%. Every pose
needs at least 2,000 mesh shadow pixels on the receivers and 1 − IoU at most 0.5 both before and after the exclusion.
The shadow centers must move right, right, then left. Each step uses only receiver pixels visible in both poses on
both surfaces, so the moving figure cannot shift the measured center of a stationary shadow by covering one edge.
Each splat shadow displacement must be closer to the mesh displacement than a stationary shadow would be.
See `masks/` for the receiver masks and `verdict.json` for the
centers and per-pose results. Exit codes are 0 for pass, 1 for a mismatch, 2 for wrong use and 3 for missing evidence.
This tests a moving mesh caster, not whether moving a splat object refreshes a light.

**Scripted flight.** Use a new, empty output directory for each run.

```bash
python3 tests/runtime/gs_room_1.py flight --binary <binary> --out <new-folder>
python3 tests/runtime/gs_room_1.py flight --binary <binary> --out <another-folder> --section interact --free
```

The full flight has 5,520 draws. Scene time advances by 1/60 s per draw, even below 60 fps.
The nine sections begin at scene seconds 0 (still and SH), 10 (light and shadow), 22 (glass),
32 (colour), 42 (interaction), 56 (effects), 64 (door), 72 (outdoor) and 86 (return).
A single section retains its absolute frame numbers and is labelled partial.
The default is 1280×720 with a 60 fps cap. Use `--size WIDTH HEIGHT` to change the resolution,
`--free` to remove the cap, or `--deck` for 1280×800, no MSAA, 100 outdoor objects and a 30 fps cap.
The Deck preset on a PC does not establish hardware support. Splat reflections remain unsupported (#1555).
The chrome sphere normally reflects a procedural sky. Use `--reflection-probe` to reproduce
the extra views from a real probe. A missing render texture fails the run.
The door swaps assets on the existing world node. `--recreate-world` instead tears down
the node as in the original room. The last losses of the old node cannot be read then, so such a
run always ends INCOMPLETE; its times remain in the report. Frames without world draws, source drops and record losses
are reported separately and prevent a clean result. Loss readbacks arrive some draws late, so the
flight keeps drawing after the last timed draw until two more have completed (`drop_tail`).
The outdoor section needs every spawned object admitted at its peak and none refused. This
says nothing about how each object looks or whether it was admitted in every frame.

The flight uses the safe render thread model for synchronous draw boundaries. After an idle,
stable warmup, `flight.json` records consecutive post-draw intervals including scene updates.
These are not display presentation times. GS GPU timings join by submission ID, including
delayed results collected after the flight. Viewport timings have no frame identity.
`summary.json` reports nearest-rank percentiles, maxima, draw rate, coverage and video memory
reported by Godot. Missing or unmatched samples count against 99% GPU coverage.
A complete capture is not a performance verdict. Use `--stall-frame 300` to check detection
of an injected 80 ms delay or `--warmup-timeout-ms 1` to force a warmup failure.

Use `--inspect` on a separate generated run for pictures during motion. Extra readbacks invalidate timing comparisons.
A full run checks the return view against the entrance and the exhibit against an empty room
outside the timed interval. These checks do not prove every effect was visible during motion.
Use `--require-scan` to forbid the generated substitute. With a real scan the flight retains
no pictures, scan names, paths or engine logs in its output, even when picture upload is enabled
for other commands.

**The splats.** Without a scan the room holds a generated plant, and every report says "generated room (not a scan)". With
`--scan <file.ply>` or `GS_ROOM_SCAN` a real scan stands in its place; the nightly run needs one and says NOT RUN without
it, also when the file is one that `gs_room_1_content.py` made. The scan is only read. Where it stands comes from
`<file.ply>.room.json` next to it, if there is one, with the keys `up`, `ground`, `yaw_deg` and `half_extent` of a
[realscan](realscan/README.md) source. A scan needs a `tests=yes` binary.
Never commit a scan or a picture of one. The nightly run uploads pictures of the scan only when the repository variable
`GS_ROOM_UPLOAD_SCAN_PICTURES` is `true`; set it only for a scan whose licence allows that. Without it the reports of `check`
and `capture` say only "real scan": no file name, no path and no output of the bake, neither in the files nor in the log. To
see them on your own machine, set the environment variable of the same name to `true`. If `play` cannot open a scan, it always
prints the full reason.
A PLY without the columns `nx`, `ny` and `nz` (#1862) is not covered: the generated files have them, all zero.

**What is judged.** 15 defects, not "the picture is right". A defect that no check looks for stays green, so a person still has to
look at the pictures. The second level (`yard`) is photographed, but **no check judges it**: it could be black and the lane would
stay green. What it leaves in memory, and the first room after the way back, are judged. No check compares with an old picture of ours. Each reference is made by Godot in the same run:

| Check | Compared with |
| --- | --- |
| `exhibit` | the room without the scan or the plant. It only proves that something of it is drawn, not that it looks right |
| `glass_in_front`, `particles_in_front` | the same thing in front of a mesh that shows the same splat picture |
| `glass_behind` | the same view without the pane |
| `lamp_off` | the room without lamps |
| `lamp_like_mesh` | a mesh wall of the same colour under the same lamp |
| `wall_close` | the same wall with black and with white behind it: what differs shines through |
| `mesh_in_front` | the door in the room without the scan or the plant, and a rug on the floor (perspective and orthographic), without the splats behind them; and the floor over the same rug 2 cm below it, without the rug |
| `character_front`, `_inside`, `_behind`, `character_shadow` | the same pose with a mesh board, walls and floor in place of the splats |
| `stands_still`, `level_picture` | the first picture of the same view |
| `level_memory` | the memory after the first two level changes |

**The limits** were measured on 2026-12-25 with the generated room on llvmpipe: once on master `ff2278f3d18`, and once with
the fix of each defect. Each limit lies between the two.

| Check | Without the defect | With it | Limit |
| --- | --- | --- | --- |
| `exhibit` | 0.80 with the plant | 1.0 with a file of invisible splats | 0.9 |
| `glass_in_front` | 0.004 | 0.429 | 0.02 |
| `particles_in_front` | 0.001 | 0.272 | 0.02 |
| `lamp_off` | 0.012 | 0.161 | 0.04 |
| `level_memory` (MiB) | 0.0 | 52.6 | 1.0 |
| `lamp_like_mesh` | no fix yet; 0.007 in weak light | 0.082 | 0.05 |
| `wall_close` | 0.005 from 2 m; 0.006 from 0.3 m with the fix, RTX 3080, 2027-01-01, real scan | 0.110 | 0.02 |
| `mesh_in_front`, RTX 3090, 2026-12-27, real scan | 0.002 (door), 0.000 (rug, both cameras) | 0.240 (door), 1.000 (rug, both cameras) | 0.02 |
| `glass_behind` | 0.000 to 0.008 | not seen | 0.02 |
| `character_front`, `_inside`, `_behind` | 0.000 | not seen; 1.0 if he is missing in front | 0.03 |
| `character_shadow` | 0.29, soft splat edges | not seen; 1.0 without a shadow | 0.5 |
| `stands_still`, `level_picture` | 0.0003 and 0.0 | not seen | 0.002 |

Values are 0 to 1 colour differences or shares of a surface. They still have to be confirmed on the graphics card and with a
real scan. Change a limit only with new measurements, and write them here. The limits are in
`gs_room_1_known_failures.json`. A higher one needs the owner's OK (`limits_owner_ok`).

Frame times are reported and not judged. A check that cannot see its subject, for example glass that is not in the
reference either, is NOT RUN and never passes. Exit codes: 0 no new failure, 1 failure, 2 wrong use, 3 not run.

**Known failures** are in `gs_room_1_known_failures.json`, each with an open issue. They are shown as KNOWN FAILURE with their
value, which can get worse without turning the lane red. Any other failure is red. A listed check that passes is red too,
until the fix takes its entry out. A new entry needs the owner's OK (`owner_ok`).

With the short walk of the command above, a software renderer needs 2 to 4 minutes for `check`. The default walk of 630
frames at 1920x1080 alone takes about 7 minutes more on four idle cores, and on a busy machine longer than the default
`--timeout` of 1500 seconds; the run is then NOT RUN. The lane is `.github/workflows/gs_room_1.yml`: nightly and by hand,
reported, not required.

**The nightly** starts at 05:00 UTC, except on Sundays: the weekly flight (`beyond_vram_flythrough.yml`, Saturday 22:00 UTC) may
still have jobs then. Nothing checks that the flight is really over: if it hangs in the queue until Monday morning, or if
somebody starts the room or the flight by hand, their jobs can alternate on the GPU runner. A nightly that never starts turns
nothing red by itself, so the watchdog of the flight reports it on Mondays, when the schedule started no run in the last 3 days.
Nobody watches the watchdog.

## Synthetic Asset Prep

Runtime and benchmark scenes depend on deterministic synthetic fixtures.

Generate/update lightweight fixtures (preserving existing floor-valid canonical assets):

```bash
python3 tests/runtime/prepare_synthetic_assets.py --quiet \
  --godot-binary ./bin/<godot built with tests=yes>
```

**`--godot-binary` is not optional for anything that will produce a number.** The
script has two generators. The Python fallback, used when no binary is given,
writes `test_splats.ply` at 1024 splats and `synthetic_sphere.ply` at 2048; the
C++ `[GeneratePLY]` case reached through `--godot-binary` writes 10000 and 50000
for the same files — up to a 24x difference in workload. Both corpora are valid
for smoke coverage and neither is valid as the other. Since #790:

* Omitting `--godot-binary` still works and still produces the small corpus, but
  prints a per-fixture `LOW-FIDELITY FIXTURES` notice that `--quiet` does not
  suppress.
* Passing `--godot-binary` and having the C++ generators fail is now an **error**
  (exit 1), not a silent substitution. `--allow-fallback` opts back into the old
  best-effort behaviour where a low-fidelity tree is genuinely acceptable.
* The manifest records the exact count each producer writes
  (`asset_expected_splat_counts`), so `run_benchmark.py` reports which corpus each
  lane measured and can be told to require one (`--require-asset-variant cpp_rich`).

`synthetic_spiral.ply` (25000) and `synthetic_flower_field.ply` (30000) have no
C++ generator at all — their committed size is their maximum available fidelity,
not a reduced variant.

**Which CI surfaces pass it.** The benchmark evidence job in
`.github/workflows/gaussian_production_gates.yml`, and the fixture consumers, which
also require the floors and fail closed: `run_runtime_validation.py` when a selected
scenario declares a floor-governed fixture, and a tests-enabled
`run_module_tests.py` before its fixture-consuming module tests.
`tests/ci/run_baseline_qa.py` preps the small corpus and says why at the point of
prep: none of its categories needs the C++ one, and its QA scene suite loads its own
pinned `qa_splats_1024.ply` (see
`tests/examples/godot/test_project/tests/fixtures/README.md`).

Generate and require the runtime consumer floors:

```bash
python3 tests/runtime/prepare_synthetic_assets.py --quiet \
  --godot-binary ./bin/<your-godot-binary> --require-asset-floors
```

`run_runtime_validation.py` uses this fail-closed form automatically when the
selected registered C++ or GDScript scenario contract declares a floor-governed
fixture; unregistered ad-hoc scripts preflight conservatively because their
indirect dependencies are unknown.
Fixture-free selections (including C++-only `--skip-gd` runs) do not require a
Godot binary for asset preparation. A tests-enabled `run_module_tests.py` lane
uses the fail-closed form before its fixture-consuming module tests; a binary
without test support keeps the runner's strict/warn unavailable-lane policy.

Validate canonical fixture policy:

```bash
python3 tests/runtime/prepare_synthetic_assets.py --check
```

Canonical generated PLY paths:

- `tests/fixtures/test_splats.ply`
- `tests/examples/godot/test_project/tests/fixtures/test_splats.ply`
- `templates/gaussian_splat_template/assets/template_splats.ply`
