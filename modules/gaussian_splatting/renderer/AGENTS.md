# AGENTS.md - `modules/gaussian_splatting/renderer`

Refines [`../AGENTS.md`](../AGENTS.md) for GPU resources and the render pipeline. Changes
here are **R2** (R3 if they cross into engine or persistence): they need runtime or GPU
evidence and an independent GPU review.

## Pictures and evidence

- Show before and after pictures of the room GS-ROOM-1 when the picture can change in one of its
  exhibits, or say why they stay the same
  ([review policy](../../../docs/governance/review-policy.md#pictures)).
- Add runtime or GPU evidence (runtime harness, GPU harness or benchmark). A claim about
  speed or memory needs frame times and VRAM measured against the base commit.

## Resources

- A buffer, texture, uniform set or pipeline is valid only for the `RenderingDevice`
  generation that created it. Store the generation and compare it before reuse. A uniform
  set never outlives the device or the resources it binds.
- New persistent GPU state needs a **tested** free path; the lifetime guards flag leaks.

## Buffers and the zero path

- Size every dispatch and copy from the real element count, never from an assumed capacity,
  and respect the bounds on the host and in the shader (`shaders/AGENTS.md`).
- Handle the **empty scene** explicitly: no dispatch with a count of zero or less, no read
  past the end of a partly filled buffer.

## Synchronization and timing

- Never stall the main thread on the GPU; use the async readback and timestamp paths. Never
  add a synchronous `sync()` to "fix" a race.
- **A metric measures what its name says.** CPU dispatch time is not GPU time. If a number
  is not measured on the render path in use, say so; do not leave it at zero.

## No fallback that looks plausible

- Never silently render unsorted, skip the sort or drop records to hit a budget. Any
  fallback is explicit, observable and still correct on real scans.

Background: `docs/architecture/render-pipeline.md`,
`docs/architecture/renderer-lifetime-ownership.md`.
