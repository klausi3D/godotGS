# Godot Gaussian Splatting (Alpha)

[![Nightly QA](https://github.com/klausi3D/godotGS/actions/workflows/baseline_qa.yml/badge.svg?branch=master&event=schedule)](https://github.com/klausi3D/godotGS/actions/workflows/baseline_qa.yml?query=event%3Aschedule)
[![Nightly build](https://github.com/klausi3D/godotGS/actions/workflows/release_builds.yml/badge.svg?branch=master&event=schedule)](https://github.com/klausi3D/godotGS/actions/workflows/release_builds.yml?query=event%3Aschedule)
[![Latest nightly](https://img.shields.io/github/v/release/klausi3D/godotGS?include_prereleases&label=nightly)](https://github.com/klausi3D/godotGS/releases)
[![Docs](https://img.shields.io/badge/docs-latest-478cbf)](https://klausi3d.github.io/godotGS/latest/)
[![License: MIT](https://img.shields.io/github/license/klausi3D/godotGS)](LICENSE.txt)
[![Based on Godot 4.5-rc](https://img.shields.io/badge/based%20on-Godot%204.5--rc-478cbf)](GODOT_VERSION)
![Status: alpha](https://img.shields.io/badge/status-alpha-orange)

godotGS is a fork of Godot 4.5 (release candidate; see [`GODOT_VERSION`](GODOT_VERSION)) with a built-in Gaussian Splatting renderer: import captured scenes, render them in the same frame as meshes and lights, and stream large splat worlds with hierarchical level of detail (HLOD). It is alpha software.

<video src="https://github.com/user-attachments/assets/71542f8d-ccf6-433c-b920-66fdf9ae8c84" autoplay loop muted playsinline></video>

*Historical clip: an editor screen recording from March 2026, made before the HLOD route existed. Scene lights (directional and omni) change the lighting of a splat scene. It does not show the current build.*

## What it does

| Feature | What you get |
| --- | --- |
| **Import captures** | `.ply` and `.spz` files import as native `GaussianSplatAsset` resources. Drag one into the 3D viewport and the editor creates a `GaussianSplatNode3D` for it. See the [Import Workflow](docs/workflows/importing.md). |
| **Large worlds with HLOD** | A `GaussianSplatWorld3D` whose world has an HLOD tree draws a per-frame cut through that tree, chosen by screen-space error, and streams the node payloads that cut needs. A paged world reads node payloads from its file on demand, so it does not have to fit in memory. See [Large Worlds (HLOD)](docs/features/large-worlds.md). |
| **One frame with meshes and lights** | On the HLOD route, a splat world and splat objects render in one frame together with meshes and lights. Splats receive shadows from meshes, and cast shadows for directional lights. |
| **Tune in the editor** | Quality presets, LOD bias, opacity and color grading are Inspector properties. See the [Guides](docs/user/index.md). |

## Download

**[Download the godotGS editor for Windows or Linux](https://klausi3d.github.io/godotGS/latest/getting-started/downloads/)**: choose your platform, extract the archive, and open the executable. godotGS runs as its own editor, not as a plugin for stock Godot. The downloads are nightly prereleases for evaluation and prototypes; no stable (`v*`) release is published yet. **macOS:** [build from source](docs/BUILDING.md).

The [Downloads instructions](docs/getting-started/downloads.md) cover running and verifying the editor, including manual downloads from [GitHub Releases](https://github.com/klausi3D/godotGS/releases). Export templates are only needed to ship a game. See [Release Channels](docs/development/release-channels.md) for the publishing model.

> [!WARNING]
> **The nightly Linux editor is an unoptimized `-O0` build.** It is compiled with `dev_build=yes`, which inflates CPU-side frame cost by roughly an order of magnitude. The `.dev` segment in its filename is that flag. The nightly Windows editor is optimized (`optimize=speed_trace`, no `.dev` segment). Use the Linux nightly to see godotGS work, not to judge how fast it is. For representative performance, build with `target=editor optimize=speed_trace` ([Build Flavors](docs/BUILDING.md#build-flavors)).

## Get started

1. [Downloads](docs/getting-started/downloads.md): get a nightly editor, or [build from source](docs/BUILDING.md).
2. [Your First Splat](docs/getting-started/quick-start.md): open the sample project and see a splat.
3. [Import Workflow](docs/workflows/importing.md): bring in your own `.ply` or `.spz` capture.
4. [Large Worlds (HLOD)](docs/features/large-worlds.md): how big worlds are drawn and streamed.

Something not working? See [Troubleshooting](docs/troubleshooting/index.md).

## Status

| Area | State |
| --- | --- |
| Maturity | Alpha. Nightly prereleases only. |
| Platforms | Windows: editor-tested, optimized nightly editor. Linux: smoke-tested, unoptimized nightly editor. macOS: source build only, unvalidated. See the [Compatibility Matrix](docs/reference/compatibility-matrix.md). |
| API stability | **No promise.** Any class, method, property, setting or on-disk format may change in any release. See [API Stability](docs/development/api-stability.md). |
| Known limitations | [Known Public Alpha Limitations](docs/development/known-public-alpha-limitations.md): what ships broken, deliberately. |

## What doesn't work yet

- **XR and other multiview viewports:** splats are not drawn there. The renderer refuses the viewport, warns once and counts it; meshes still render.
- **Painterly:** refused. The old screen-space pass was removed, and enabling painterly changes nothing in the image ([details](docs/development/known-public-alpha-limitations.md)).
- **Splat shadows from spot and omni lights:** refused. Splats cast shadows only for directional lights, and only on the HLOD route.
- **World transforms:** the HLOD route places a world only by a rigid transform with a positive uniform scale. Any other transform is refused with a reason.
- **Streamed worlds without an HLOD tree** still take the older chunk-streaming route, which is scheduled for removal. Give large worlds an HLOD tree ([Large Worlds](docs/features/large-worlds.md)).
- **Packaging:** no stable release, nothing is code-signed, and no Linux export template is attached to releases.

## How we test

Every pull request runs the static guards (`python tests/ci/run_module_tests.py --guard-only`). A nightly QA run on `master` builds the editor and runs the module tests, a QA scene suite with a visual (SSIM) gate, the GPU test harness against committed baseline images, and a streaming GPU gate. Rendering and streaming changes need runtime evidence from GPU lanes before they merge. A check that did not run, or found nothing to check, never counts as a pass: see [Evidence Integrity](docs/governance/evidence-integrity.md). The commands for every lane are in the [Build / Test / CI reference](docs/reference/build-test-ci.md).

## Performance

The last published benchmark is **historical**: captured 2026-07-19 at commit `9161d92f349`, before the renderer was rebuilt around one route. On that build, 4.9M visible splats on the resident path ran at about 12 FPS on an RTX 3090 (optimized build, synthetic fixtures). No capture on the current route has been published yet. Hardware, build flags and caveats: [Performance Dashboard](docs/performance/index.md).

## For reviewers and contributors

- [Reviewer Fast Path](docs/contributor/reviewer-fast-path.md) and [Engine Patches](ENGINE_PATCHES.md)
- [Architecture Overview](docs/architecture/overview.md) and [One Route, Many Demand Producers](docs/architecture/adr-one-route-many-producers.md)
- [Contribute](docs/contributor/index.md), [Contribution Standards](docs/governance/contribution-standards.md), [Code of Conduct](CODE_OF_CONDUCT.md), [Security Policy](SECURITY.md)
- [Documentation home](docs/index.md) and [Reference](docs/reference/index.md)

## Repository layout

- [Engine root](./): upstream Godot lives at the repository root.
- [Gaussian Splatting module](modules/gaussian_splatting/): the module implementation.
- [Test harnesses](tests/): CI, runtime validation and benchmark tooling.
- [Documentation](docs/): user, contributor, architecture and reference docs.

## License and citation

Repository code and documentation are MIT-licensed unless noted otherwise. Upstream engine code at the repository root follows upstream licensing. To cite godotGS, use [`CITATION.cff`](CITATION.cff). Third-party scans shown in the docs are credited under [Image credits](docs/reference/index.md#image-credits).
