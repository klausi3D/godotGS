# AGENTS.md - `modules/gaussian_splatting`

Refines the root [`AGENTS.md`](../../AGENTS.md). Subsystem map: `ARCHITECTURE.md`.
`READING_ORDER.md` lists more than 1 MB of source; open only the entries your task touches.
[`renderer/`](renderer/AGENTS.md) and [`shaders/`](shaders/AGENTS.md) have their own rules.
The rules below are mandatory, and CI guards check parts of them.

## Ownership and lifetime

- **`GaussianData` and every GPU resource have one owner.** The owner creates the resource
  and alone frees it. Never hand a raw RID or buffer to code that outlives the owner.
- Free everything on teardown **and on every early-return and failure path**. See
  `docs/architecture/renderer-lifetime-ownership.md`.
- Use the existing owners, such as the renderer's resource state and its deferred deletion
  queue. New long-lived GPU state needs a documented free path.

## Threading

- State shared between the main thread and worker or streaming threads uses the lock that
  its subsystem already has; never add a second lock over the same data. Document the lock
  that protects a new shared field.
- Never block the main thread on a GPU readback. Use the async readback path.

## Errors

- Initialization is all or nothing: on failure, release what was acquired and report the
  error. Never leave a half-initialized node running.
- No silent fallback that changes the picture or the meaning of a result. A degraded path
  is explicit and observable.

## File formats

- Formats live in `persistence/` and in the loaders in `io/` (`.ply`, `.spz`,
  `.gsplatworld`).
- **A new layout or format version is a breaking change** (R3): the previous version still
  loads, the version is in the file and is checked on load. Never change a format silently.

## Tests

- Guards: `python tests/ci/run_module_tests.py --guard-only`. Module tests: the same script
  with `--godot-binary <bin>`. Renderer and streaming: `tests/runtime/`, see
  `tests/AGENTS.md`. All commands: `docs/reference/build-test-ci.md`.
