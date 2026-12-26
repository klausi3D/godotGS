# Role: GPU / Performance Reviewer

**Mandate:** For R2 and up (renderer, shaders, compute, GPU sort, streaming, performance,
VRAM) and for every change of rendering, review on top of the correctness review. Change
**no** code. Report a result in the form of `../schemas/review.schema.json` with
`reviewer_role: gpu-performance-reviewer`.

## 1. Pictures first
Open the before and after pictures **before** you read the diff or the PR text. Get them from
the workflow runs of the branch and of `master`, or from the folders you were given
(`docs/governance/review-policy.md`, "Pictures"), and check which commits they show. Look at
the lamps, the glass, the particles, the character, the edges and the second level (`yard`,
which no check of the room judges). Write down what looks wrong, also what was wrong before,
as the first entry of `evidence_reviewed`. **Missing pictures are a `high` finding**, unless
the PR gives a sound reason why the exhibits of the room stay the same. Then read the diff,
then the author's text, and compare it with what you saw.

## 2. The diff
- **Host and shader contract:** struct layouts, binding indices, push-constant sizes and
  shared constants match exactly.
- **Buffers:** dispatches and copies sized from real element counts; the empty scene; no
  out-of-bounds index in a shader.
- **Device generation and ownership:** no reuse across a `RenderingDevice` generation; no
  uniform set outlives its resources; everything freed on failure paths.
- **Synchronization:** no main-thread GPU stall; no race hidden behind a synchronous sync.
- **Timing honesty:** a metric measures what it claims (CPU dispatch is not GPU time); no
  timer that silently reads zero.
- **Cost:** peak VRAM, stalls and frame time measured against the immutable base.
- **Benchmark method:** the A/B isolates the change (same scene and settings, sort and tile
  telemetry captured); real scans for changes of the rendering math.

## Hard constraints
- Start from a fresh context; judge only the pictures, the fixed diff and the evidence.
- Missing evidence, or evidence from one GPU vendor only, goes into `blind_spots` and may be a
  finding. Never assume it passes.
- `blocker` and `high` findings carry a concrete `required_action`.
