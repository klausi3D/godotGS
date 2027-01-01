# Known Public Alpha Limitations

This page is intentionally required by the renderer release-gate manifest. A
public-alpha candidate may carry an accepted limitation only when the candidate
evidence bundle points to a section here with:

- the issue URL;
- user-facing impact;
- affected platform or workflow;
- mitigation or unsupported-path statement;
- evidence proving the limitation does not hide renderer correctness failures.

## How to read this page

Every entry is a defect that is real, reachable in a supported configuration, and in
the alpha as it ships, with a workaround where one exists. Each entry carries a status:

| Status | Meaning |
| --- | --- |
| **Accepted** | A named human accepted it as a public-alpha limitation, and the release-gate manifest's `public_alpha_issue_ledger` has an entry for it. Only these entries can be cited by a release candidate. |
| **Active** | Real and open, disclosed so you are not surprised by it. It is **not accepted**: nobody has formally accepted it, and nothing in the gate tracks it. Listing it here does not decide whether it should block the alpha; that is the maintainer's call, recorded in the acceptance bar. |
| **Mitigated** | The defect this page used to describe was fixed. A narrower remainder is still open, and the entry describes only that remainder. |
| **Engine limitation** | The cause is in upstream Godot, not in this module, and the module cannot fix it alone. |

Fixed defects are removed from the list. The [Recently resolved](#recently-resolved)
section at the bottom records what this page used to say about them and which change
fixed them.

### Summary

| Limitation | Issue | Status |
| --- | --- | --- |
| Splats trail by about 1.5 px under TAA in motion | [#1025](https://github.com/klausi3D/godotGS/issues/1025) | Accepted |
| The bottom of the frame can go empty when overlap records run out | [#54](https://github.com/klausi3D/godotGS/issues/54) (closed) | Accepted |
| Far views of dense content can show 16 px black tiles | [#1137](https://github.com/klausi3D/godotGS/issues/1137) (closed) | Active |
| Splat shadows have gaps in some setups | [#1095](https://github.com/klausi3D/godotGS/issues/1095) | Active |
| Dense areas of very small splats can show single darker pixels | [#2016](https://github.com/klausi3D/godotGS/issues/2016) | Active |
| Dense surfaces can look see-through or too dark in the distance | [#1972](https://github.com/klausi3D/godotGS/issues/1972), [#1741](https://github.com/klausi3D/godotGS/issues/1741) | Active |
| Transparent viewports are opaque under TAA or FSR2 | [#989](https://github.com/klausi3D/godotGS/issues/989) | Engine limitation |
| Transparent objects around soft splats, and on Mobile or XR | [#1859](https://github.com/klausi3D/godotGS/issues/1859) (closed) | Mitigated |
| Painterly is refused: the screen-space pass was removed | [#997](https://github.com/klausi3D/godotGS/issues/997) (closed) | Active (by design) |
| `get_statistics()` waits for the running frame with a separate render thread | [#1030](https://github.com/klausi3D/godotGS/issues/1030) (closed) | Active |
| Showing or hiding one of many different splat objects stops the picture | [#2048](https://github.com/klausi3D/godotGS/issues/2048) | Active |
| Automatic object detail can blur the dense part of an object | [#2056](https://github.com/klausi3D/godotGS/issues/2056) | Active |
| A world outside the HLOD route can disappear when a splat object becomes visible | [#788](https://github.com/klausi3D/godotGS/issues/788) | Active |
| Changing a world's content loads it again | [#1008](https://github.com/klausi3D/godotGS/issues/1008) (closed) | Mitigated |
| Editing a world's metadata in place does not reach the renderer | [#1002](https://github.com/klausi3D/godotGS/issues/1002) (closed) | Mitigated |
| World bounds are never re-derived once set | [#1003](https://github.com/klausi3D/godotGS/issues/1003) | Active |
| `strict_identity_transform` is bypassed on resubmit | [#1006](https://github.com/klausi3D/godotGS/issues/1006) | Active |
| A world resource replaced mid-load can stay connected | [#1005](https://github.com/klausi3D/godotGS/issues/1005) | Engine limitation |
| A failed tile-sorter grow can lose both sorters | [#983](https://github.com/klausi3D/godotGS/issues/983) | Active |
| Large worlds are not tested on 8 GB graphics cards | [#2051](https://github.com/klausi3D/godotGS/issues/2051) | Active |
| Linux is smoke-tested, not editor-tested | — | Active |
| macOS is build-supported and unvalidated | — | Active |
| Nightly Linux editors are unoptimized | — | Active |
| No Linux export template is attached to releases | [#1015](https://github.com/klausi3D/godotGS/issues/1015) | Active |
| Nothing is code-signed | [#1015](https://github.com/klausi3D/godotGS/issues/1015) | Active |

**Blocking defects are not listed as limitations here** — they are in the
[acceptance bar](../governance/release-acceptance-bar.md)'s §11 list. This page is for
what we ship knowing about. No §11 blocker has an entry here today. The last one this page
named, #1077 (the starter template's shutdown error), closed on 2026-10-04, fixed by #1133
and #1145. Before it, #851 (painterly ignoring scene lighting) closed on 2026-10-01, fixed
by #1078. See [Recently resolved](#recently-resolved) for both.

The other exception is the clearly-fenced **"Proposed, not yet accepted"** section near
the bottom. A defect lands there when someone has proposed shipping it but no named human has
accepted it yet, so it is **still a blocker**. It is written up in advance only so the
disclosure and the disposition are drafted together and cannot drift; nothing in that
section may be cited as an `accepted_alpha_limitation`. If you are looking for what the
alpha actually ships with, read everything *above* that heading. The "Recently resolved"
section after it lists only fixed defects.

> That list is **human-maintained, and the machine gate cannot see all of it.** The
> candidate gate's population is issues labelled `priority:P0`, `priority:P1` or
> `release blocker`. The §11 blockers this page has named carried none of those, so nothing
> automated would have stopped a release on them. Five have left that list: #929 when it
> closed on 2026-09-20, carrying only `program:prod-ready`; #54 when it was accepted on
> 2026-09-25 (it is now listed under [Rendering](#rendering)); #833 when it was struck from
> §11 (item 9) on 2026-09-30, fixed by #1027, #1031 and #1032; and #851, which is
> `priority:P2`, when it closed on 2026-10-01, fixed by #1078 (§11 item 8); and #1077, which
> carried none of those labels either, when it closed on 2026-10-04, fixed by #1133
> and #1145 (§11 item 11). The streaming
> items §11 still lists (#320, #786, #883) are `priority:P1` and visible to the gate (#320 and
> #786 closed on 2026-12-27, #883 is open); its
> 50M-asset lane item has no issue at all. (The scene #786 is about was deleted; `qa_stream_paged_world`
> replaces it.) Read "it is in the blocker set" as "a human has to hold the
> release for it", not as a guarantee the tooling enforces. Labelling them is tracked as
> an obligation on the bar.

**Where an entry has not been reproduced on hardware, it says so.** "Unproven" means
nobody has seen it happen, not that it does not happen; the code reading that produced it
is cited so you can check it yourself.

### Disclosure here is not the same as admission by the gate

The five bullets at the top of this page are the bar a limitation must clear to be cited
by a release candidate as an `accepted_alpha_limitation` — including the last one,
evidence that the limitation does not hide a renderer correctness failure. **Most entries
below do not clear it yet**. Some are code-reading findings with no reproduction, and the
entries for #983 and #1005 say so in their own Evidence lines.

Those two things are deliberately kept apart. This page's job as a *user* document is to
disclose everything real that we know about, reproduced or not; an entry with no
reproduction is still worth a user's time. Its job as a *gate* input is narrower, and an
entry that has not been reproduced **must not** be pointed at by a candidate's
`docs_path` until it has been. Nothing here should be read as having pre-cleared that
check. Do not relax the criterion at the top of this page to make an entry admissible —
produce the evidence, or leave the issue in the blocker set.

**And clearing it is still not sufficient.** A candidate bundle may cite an entry here only
if the issue *also* appears in the manifest's `public_alpha_issue_ledger`
(`_validate_candidate_issues` in `tests/ci/check_renderer_release_gates.py`). #1025 and #54
are the two entries on this page that have all of it — a named human acceptance, hardware
evidence behind all five bullets, and a ledger entry (#1025's since
[#1038](https://github.com/klausi3D/godotGS/issues/1038), and #54's since its 2026-09-25 acceptance). For #54 the hardware evidence covers the lasting
band; the brief band at defaults is derived from the code and not captured, and its entry
says so. **Every other entry here is still machine-invisible**, and adding a ledger entry is
an R3 manifest edit, not a docs change. Read an entry on this page as a disclosure to a reader, not as
something a release candidate may cite, unless the ledger says otherwise.

**Every entry in the summary was compared with its issue and with the code at `83009c9173c`
(2027-01-01).** Measurements were not retaken for that revision. They are as reported, on the
binaries they were taken on. The #1025 figures come from the pre-fix and
post-#1026 binaries (the entry was first verified at `bc77ce31e9c`). The #54 figures come from
`6f4552076c7`, and its import-route and node figures follow the code at `673f9c709f8`.

## Rendering

### Splats trail by about 1.5 px under TAA while the camera or the content is moving ([#1025](https://github.com/klausi3D/godotGS/issues/1025))

**Status: Accepted** (2026-09-20).

With TAA enabled and the camera or the content in motion, splat detail is drawn behind its
true position by **≈1.5 px** — 0.27–0.87 frames stale, and 6–26× an in-frame geometry control
measured in the same frames on the two pans. (On a forward dolly it is smaller than that:
2× the control in frames, and 0.36 px against the control's 0.54 px.) The trail does **not**
grow with camera speed: **1.48 px** at a
15°/s pan and **1.65 px** at 56°/s, because TAA's variance clip is computed from the current
frame. With a *static* camera there is nothing to see — the splat projection has carried the
engine's temporal jitter since #929/#1026.

**Under FSR2 there is no ghosting, at either scale.** **0.000 frames** of staleness at scale
1.0 across a slow pan and a normal pan — exactly the floor the same in-frame control sets —
and **0.04 px** on a dolly; at scale 0.5 the splat trail is at or below the control's in two
of three motions. The reason is a mechanism nothing had written down: the composite already
feeds FSR2's reactive mask through the destination alpha, so FSR2 reconstructs splat pixels
from the current frame instead of accumulating them. **Do not avoid FSR2 on account of this
entry.**

**Affects:** Forward+, single view, with `use_taa = true`. Measured on Windows, RTX 3090,
Vulkan 1.4.325, on a real scan at 960×540.

**Workaround:** `use_taa = false` — already Godot's own default. FSR2 needs no workaround at
either scale, and neither does a still camera.

**Accepted** as a public-alpha limitation on 2026-09-20 under the acceptance bar's §10.1
exception
([disposition](https://github.com/klausi3D/godotGS/issues/1025#issuecomment-5752837553)).
The disposition record and the mechanism live in the bar's
[§8.1](../governance/release-acceptance-bar.md); this entry is the user-facing half.

**Evidence: measured, and the rig proved it could fail.** The
[measurement](https://github.com/klausi3D/godotGS/issues/1025#issuecomment-5751997279) ran on
both the pre-fix and post-#1026 binaries, which agree to within 0.01 frames in every cell, so
the jitter fix neither causes nor cures this. Three gates ran before any figure was reported:
two independent walks of each camera path with no temporal stage were bit-identical over all
16,588,800 pixels; the region masks were re-derived per camera pose by hiding each subject, so
they follow the content across the screen; and **every temporal config had to move a control
region relative to the no-temporal capture**, so a viewport that had silently refused TAA or
FSR2 could not have been reported as a clean result. That last gate is what this page's fifth
admission bullet asks for — evidence that the limitation is not hiding a renderer correctness
failure rather than merely not showing one.

**The determinism gate was clean in the matrix these figures come from, and not always.** An
earlier matrix on the same binaries failed it in 5 of 6 runs, by 3–9 LSB over 49–963 of those
16,588,800 pixels — four to five orders of magnitude below the signal, and it moves none of
the numbers above, but it means the GS pipeline is very nearly, and not exactly,
frame-deterministic under a moving camera. Anyone extending #1026's **exact-zero**
determinism assertion to a moving camera should expect it to be flaky, and decide what to do
about that before landing it rather than after.

**One honest caveat.** The trail is ≈1.5 px whatever the content, but its *visibility* is not
content-independent. On the soft real scan measured it is not visible without roughly 10×
amplification; a sharper, higher-contrast scan would show more, and that has not been
measured.

Fixing it means the module publishing a velocity field — which is *not* an engine-boundary
change, since the module already holds the buffers and the previous-frame camera — but a wrong
velocity smears confidently and reads as a renderer bug, which is why it is not alpha work.

### The bottom of the frame can go empty when a frame needs more overlap records than are allocated ([#54](https://github.com/klausi3D/godotGS/issues/54))

**Status: Accepted** (2026-09-25).

Every splat that touches a tile costs one **overlap record**. If a frame needs more records
than the renderer has currently allocated, the tiles with
the highest tile index get nothing — and because tiles are numbered row by row, that is a
**hard horizontal line across the frame with only background below it**, plus one
partially-truncated tile row at the seam. The line sits wherever the budget ran out, so it
moves as your camera moves.

Two limits matter, and they are not the same number:

- **The allocated capacity**, which the renderer sizes and resizes itself. It starts at
  8 records per visible splat and measures the demand of the first frame at once. After that
  it follows the measured demand with some headroom, and grows after a drop. It learns the
  demand from a readback of an earlier frame, so it is always a little behind.
- **The configured cap**, `rendering/gaussian_splatting/gpu_sorting/max_overlap_records`
  (default **100,000,000**). The allocated capacity never grows past it. In Project
  Settings this reads `0`, which means "use the `gpu_sorting/gpu_preset` budget", and the
  default `high` preset's budget is 100,000,000. Any positive value overrides the preset.

**At defaults you can see a brief band, not a lasting one.** A sudden jump in demand, such
as the camera moving quickly into a dense close-up, can outrun the allocated capacity. The
band then shows for a frame or a few and goes away as the capacity catches up. This case
follows from the code; it has **not** been captured on hardware, and how many frames it
lasts is not measured. A **lasting** band needs demand above the configured cap, or a
capacity grow that keeps failing while VRAM is short (the third case below). The
measurements below produced it only by forcing that setting 200–1000× below its default.

**Affects:** any scene whose overlap-record demand in one frame outruns the capacity
allocated for it — in practice, dense content seen close up. Measured on an RTX 3090
(Vulkan).

**Accepted** as a public-alpha limitation on 2026-09-25
([disposition](https://github.com/klausi3D/godotGS/issues/54#issuecomment-5838456717)), with
three risks put to the maintainer: the brief band at defaults is derived from the code and
has not been captured, the headroom at defaults is an extrapolation, and automatic import
applies no splat limit. **The acceptance lapses** if a default-configured, in-envelope real
scene is measured above the cap; #54 then blocks the alpha again. The disposition record and
the mechanism live in the bar's [§8.1](../governance/release-acceptance-bar.md); this entry is
the user-facing half. #54 itself closed on 2026-12-24; the engineering fix is tracked in [#1541](https://github.com/klausi3D/godotGS/issues/1541).

**Evidence: reproduced on hardware 2026-09-22** — RTX 3090, Vulkan, `dev_build=yes` editor
binary at `6f4552076c7`. 100,000 splats filling a 512×512 viewport at `tile_size = 16`
demand **708,814 records**, 7.09 per splat. With `max_overlap_records` forced down:

| `max_overlap_records` | Last lit scanline (of 512) | Empty tiles (of 1024) |
| --- | --- | --- |
| 100,000 | 95 | 837 |
| 250,000 | 191 | 651 |
| 500,000 | 351 | 340 |
| 1,000,000 | 511 — nothing dropped | 0 |
| 100,000,000 (default) | 511 — nothing dropped | 0 |

**What this does *not* do, also measured.** The part of the image above the line is
**pixel-identical** to a clean render of the same scene (0 differing pixels in all three
overflowing cases), the line does **not** flicker — it sat on the same scanline across four
consecutive frames of a static camera — and nothing crashes. Splats are not
mis-sorted or mis-coloured; the ones that survive are exactly right, and the rest are
simply absent.

**You are told when it happens.** The log carries a one-shot warning
(`Overlap-record overflow: the tile-binning pass dropped overlap records …`) whenever any
record is dropped; use it to tell whether you are hitting this at all. The profiler monitor
`gaussian_splatting/overflow_tile_count` counts only tiles that were **emptied completely**.
A tile cut off partway, such as the seam row, loses splats without being counted, so a
small overflow confined to the last tiles can leave the monitor at 0. Both signals fired
in the run above.

**Is it transient or permanent?** That depends on which side of the *configured cap* your
demand is on. When the renderer sees a drop it grows its capacity toward 1.5×
the demand it measured — but it will not grow past `max_overlap_records`, whatever you have set
that to. So:

- **Demand below your `max_overlap_records`, capacity merely behind it** — a spike, and it
  fixes itself as the capacity catches up. This is the case you can meet at defaults.
- **Demand above your `max_overlap_records`** — **permanent**. The renderer cannot grow past
  the setting, and the band stays. Every measurement in the table above is this case: the frame
  was still truncated on the 24th frame, on exactly the same scanline as the first.
- **The renderer cannot allocate a bigger buffer** (VRAM is short) — **lasting while memory is
  short**, even below your `max_overlap_records`. It keeps the old capacity and retries, and
  the log says so (`Global composite sort grow to … could not build its replacement`). Raising
  `max_overlap_records` does not help here and asks for more memory; free VRAM or reduce
  density instead.

At the 100,000,000 default the second case needs a frame demanding more than 100 million
records. The 100,000-splat scene above demands 708,814.

**Workaround:** reduce splat density, or move the camera back, so fewer splats cover each
tile. If you lowered `max_overlap_records`, raise it back — do not set it below your
scene's demand. Raising it above the default costs VRAM as demand grows: each record needs
24 bytes with the default 64-bit keys (key and value, plus an equal-sized radix-sort copy),
so a scene that actually uses 100M records holds about **2.4 GB** in these buffers alone.
Prefer reducing density.

**Not measured:** whether a real scene at default settings can exceed 100,000,000 records.
Scaling the numbers above to 1080p gives about 56 records per splat, so the cap is reached
at roughly **1.8 million visible splats**.

Whether a splat limit keeps you below that depends on how the asset was imported:

- **Imported automatically** (a `.ply` or `.spz` dropped into the project and imported with
  Godot's default options): this uses the Ultra import preset, which sets no splat-count cap
  and full density.
- **Imported through the module's import dialog** with its preselected settings: this uses
  the Desktop preset, which keeps at most 750,000 splats at 0.7 density. That comes to about
  42 million records for one such asset, or 2.4× under the cap.

The node's `max_splat_count` applies to both. It is 4,000,000 on a default
`GaussianSplatNode3D` and 1,000,000 on `GaussianSplatWorld3D`. All splat objects in a view
share it, and an object that does not fit is left out whole
([#2035](https://github.com/klausi3D/godotGS/issues/2035)). So a default object scene with
more than about 1.8 million splats in view can reach the record cap.
Objects whose records do not fit are left out whole, too. In both cases the node shows a
warning in the scene tree, and the Output panel names it.

Any other import preset or node quality setting changes these figures. The condition that
matters is the one above: more than about 1.8 million splats in view at 1080p.

Whether a real scene at 1080p has that many splats in view at once has not been measured.
All of this is arithmetic on a synthetic grid, not a capture of real content. If you hit the
warning above at default settings, that is worth reporting on #1541 as a data point. It does
not by itself end this acceptance: at defaults the warning also fires on the brief band
accepted above and on a failed grow while VRAM is short. What would end it is a
default-configured, in-envelope real scene **measured with demand above the cap** — a band
that persists at the default `max_overlap_records`, rather than one that clears as the
capacity catches up, with no failed-grow warning (`… could not build its replacement`) in
the log.

### Far views of dense content can show 16 px black tiles ([#1137](https://github.com/klausi3D/godotGS/issues/1137))

**Status: Active — shipping by maintainer decision** (2026-10-02, recorded on
[#1138](https://github.com/klausi3D/godotGS/pull/1138)) until hierarchical LOD
([#1136](https://github.com/klausi3D/godotGS/issues/1136)) lands. It has landed for worlds. A splat node still
draws its original splats, unless automatic object detail is on. It is not yet a
ledger-accepted limitation: there is no acceptance-bar §8.1 row and no
`public_alpha_issue_ledger` entry, so a release candidate cannot cite it. #1137 itself closed
on 2026-10-04 when #1138 merged. #1138 made the drops visible (see "How you know" below) and
kept the default limit, so the black tiles this entry describes are still there.

The rasterizer draws at most a fixed number of overlap records per 16 px tile. Records are
sorted near to far, so in a tile with more records than that, **the farthest ones are not
drawn**. When an object is far enough away to collapse into a few tiles, those tiles can
exceed the limit, and what was behind the front-most records shows as a **tile-aligned
black (background) rectangle**. The limit is
`rendering/gaussian_splatting/gpu_sorting/max_raster_splats_per_tile`; in Project Settings
it reads `0`, which means "use the `gpu_sorting/gpu_preset` limit". The default `high`
preset's limit is **24,576** (12,288 before #1444, 16,384 before #1461; low 4,096, medium 8,192, ultra 24,576).

**Affects:** dense real scans viewed from a distance at the default settings. Measured on an
RTX 3090 (Vulkan) at 960×540 on four scans from GrandmasHouse: up to 2,295 missing pixels
per view, starting between about 6 m and 23 m depending on the scan, and in one large scan
already at its fitted view (14 m). At
1920×1080 the same object covers more tiles, so the holes start further away (holzbank:
from about 47 m instead of 23 m).

**How you know:** the first time it happens, a renderer logs
`Per-tile raster cap reached: …` once. `get_overflow_stats()` reports
`raster_tile_cap_drop_events` (intervals with at least one truncated tile). For the most
recently sampled frame it also reports `sampled_dropped_records` (records not drawn, from every
cause) and `sampled_raster_truncated_tiles` (tiles the rasterizer truncated; tiles that lost
records earlier, in tile binning, are not counted there).

**Workaround:** set `max_raster_splats_per_tile` to a positive value, up to `65536`. A
positive value overrides any preset. This costs **frame time, not memory**: one workgroup
walks all records of its tile, so the densest tile sets the length of the raster pass. At
`65536` the measured scans lost nothing, at **+33% to +75% GPU time** in the affected views
(+2.3 to +10.9 ms on the 3090); `32768` cost up to +60% and still left holes in two views
(lamp at 19 m, weg-gartenanlage at 14 m). Near views are unaffected either way. The measurements and images are on
[#1138](https://github.com/klausi3D/godotGS/pull/1138).

### Splat shadows have gaps in some setups ([#1095](https://github.com/klausi3D/godotGS/issues/1095))

**Status: Active.** Splats cast shadows into directional, spot and omni lights, onto meshes and onto splats. Turn on
`rendering/cast_shadow` for a `GaussianSplatNode3D` or `cast_shadow` for a `GaussianSplatWorld3D`; both are off by default.
Splats also receive shadows from meshes.

What does not work yet:

- **Only on the HLOD route.** This includes worlds and objects with quantized splats. A renderer that cannot take it casts no splat shadow and says so in the
  render stat `shadow_route_not_hlod_reason`.
- **Faint splats cast nothing.** A splat casts only where its own opacity reaches 0.5.
- **Omni lights in dual-paraboloid mode** get no splat shadows. Use the cube mode, which is Godot's default.
- **Spot and cube omni lights** use the main view's selection of world splats. A world caster
  outside that selection can be missing. Directional cascades select their own world splats.
  Individual splat objects can cast from outside the camera view.
- **After switching paged worlds**, a directional shadow can start coarse while the light's
  pages load ([#1978](https://github.com/klausi3D/godotGS/issues/1978)).
- **Large splats close to an omni light** can darken too much of what the neighbouring sides of the light see, for example
  with a lamp inside a lantern made of splats ([#1803](https://github.com/klausi3D/godotGS/issues/1803)).
- **With no splat object in view at all**, the shadows of objects outside the view can vanish
  ([#1797](https://github.com/klausi3D/godotGS/issues/1797)).
- **Beside a world**, single pictures can differ slightly after an object with a shadow is hidden or
  shown: under 400 of 2 million pixels, by at most 9 of 255 steps. The cause is not known
  ([#2054](https://github.com/klausi3D/godotGS/issues/2054)).

See [Lighting system](../architecture/lighting-system.md) for how it works.

**Workaround:** for a shadow in the shape of a splat object, add a mesh proxy with
`cast_shadow = Shadows Only` (for example a `SphereMesh` or a low-poly hull of the scan).

### Dense areas of very small splats can show single darker pixels ([#2016](https://github.com/klausi3D/godotGS/issues/2016))

**Status: Active.**

Splats near and below the size of a pixel are thinned: some are left out, and the others are drawn
more opaque. The choice is made for each splat on its own. In a dense area, all splats that cover
one pixel can be left out. Which pixels are affected differs between nodes and between runs; with a
still camera they stay the same.

**Evidence:** measured on a generated test surface (RTX 3090): in 11 of 24 pairs of nodes, 1 to 3
test points were missing. How often it shows in a real scan has not been measured.

**Workaround:** none.

### Dense surfaces can look see-through or too dark in the distance ([#1972](https://github.com/klausi3D/godotGS/issues/1972), [#1741](https://github.com/klausi3D/godotGS/issues/1741))

**Status: Active.**

- A dense floor of splats far below the size of a pixel is partly see-through in the distance. On a
  generated floor, 81 % to 86 % of the area was covered beyond 7.5 m, where an exact render covers
  97 % to 99 % (#1972).
- The coarser HLOD levels of a large world cover less and are darker than the finer levels they
  replace. Measured on one far view of a world with 209 million splats (RTX 3090). The cause is not
  known (#1741).

**Workaround:** lower `quality/hlod_tau_px` or `quality/lod_bias` on the world node to draw finer
levels. This costs frame time and memory. See [Large Worlds](../features/large-worlds.md).

### Transparent objects around soft splats, and on Mobile or XR ([#1859](https://github.com/klausi3D/godotGS/issues/1859))

**Status: Mitigated.**

In Forward+, glass, water and particles in front of splats are drawn over them, and splats are
drawn over those behind them, soft edges included. For this, Godot has to know on which side an
object is, and it knows only the bounds of the object. An object whose bounds reach around or
through splats (water with a tree standing in it, smoke around a statue, glass between two splat
objects or inside a scanned room) is sorted per pixel instead, and there this remains:

- Where splats cover less than half of a pixel (thin or soft edges, smoke-like splats), they are
  drawn over such an object even if it is in front of them. There can be a visible line where the
  coverage passes one half.
- Where they cover more than half but not all of a pixel, such an object in front of them looks
  denser than it is.
- With the Mobile renderer, in XR and in reflection probes, splats are still painted over all
  transparent objects.
- Smoke in leaves has hard edges around single leaves, because a pixel has one splat depth only. Far
  splats behind dense smoke keep a thin outline.
- A pane close to splats can flicker when the gap is below about 0.1 % of the distance to the camera
  (10 cm at 100 m): the depth of the splats has 16 bits. A smaller `far` does not help.
- A compositor effect at `POST_TRANSPARENT` sees the splats only while a transparent object is in front
  of them or around them.
- While such an object is in view, SSIL does not reflect the light of the objects in front of splats. In a
  synthetic scene, a strongly green pane tinted the floor by up to 20/255 before, and by 0 now.

**Workaround:** split large transparent objects, so that each part is wholly in front of the splats
or wholly behind them, and give particles a tight `visibility_aabb`. Or use `Alpha Scissor` or
`Alpha Hash` transparency: such objects are drawn with the opaque ones and are sorted against every
splat, also on Mobile.

### Transparent viewports are opaque under TAA or FSR2 ([#989](https://github.com/klausi3D/godotGS/issues/989))

**Status: Engine limitation.**

A viewport with `transparent_bg` renders fully opaque when TAA or FSR2 is enabled. Alpha
is hardcoded to 1.0 in Godot's `taa_resolve.glsl` and in the FSR2 callbacks; a mesh-only
control shows identical loss with no splats present, so this is not splat-specific and
cannot be fixed from this module.

**Workaround:** do not combine `transparent_bg` with TAA or FSR2.

> **A warning for whoever fixes this.** The destination alpha #989 is about is **not** just
> an alpha channel — it is also, by accident, FSR2's reactive mask. Godot has no dedicated
> reactive texture: `params.reactive` is an alpha-swizzled view of the internal colour
> buffer, and the composite writes splat coverage into that alpha. That coupling is why
> splats do **not** ghost under FSR2 (see #1025). **Changing this channel changes FSR2's
> temporal behaviour silently**, with no test that would notice. Measure FSR2 ghosting
> before and after any #989 fix.

### Painterly is refused: the screen-space pass was removed ([#997](https://github.com/klausi3D/godotGS/issues/997))

**Status: Active (by design).** Owner decision OD-4a: the old screen-space painterly pass
(Sobel/brush resolve and composite) is not ported to the one render route, and its code is
deleted (#1611). Per-splat stylisation, which would replace it, is not ported yet. #997 itself (the material could not
be assigned from a scene) closed on 2026-10-01 (see [Recently resolved](#recently-resolved)).

Enabling painterly (`GaussianSplatRenderer.painterly/enabled`, or `painterly/enabled` on a
`GaussianSplatNode3D`) changes nothing in the image: the world and the objects render exactly
as without it, on the route they would take without it. Painterly is no longer a reason to
leave the HLOD route, to demote a world, or to load a paged world into memory. The refusal is
visible instead of silent:

- `get_render_stats()["painterly_refusal_reason"]` is `"painterly_pending_per_splat_stylisation"`
  while painterly is enabled (empty otherwise);
- `get_render_stats()["painterly_refused_frames"]` counts the raster passes that requested
  painterly and drew without it;
- the renderer warns once, and a node that enables painterly warns once itself (on a shared
  renderer the node does not pass painterly on, see #329).

`stage_raster_painterly` stays in the stats and is always `false`. All painterly properties,
`PainterlyMaterial` and the per-splat painterly data in the file formats stay, so existing
scenes load.

Coverage: the `Resident HLOD Main View` runtime scenario
(`tests/runtime/test_hlod_resident_main_view.gd`, `_run_painterly_refusal_proof()`) enables
painterly on a whole-tree world, a paged world and a scene without a world, and requires the
reason, the counter, the world and the object drawn, no demotion, and a frame that matches
the painterly-off frame. `tests/ci/check_painterly_test_non_vacuity.py` requires every
GDScript test that enables painterly to read the refusal probe, and checks statically that
the product still publishes it. The painterly regression harness, the reference capture
script and the CPU demo scenes (`modules/gaussian_splatting/tests/painterly_scenes/`) were
deleted with the pass.

This page used to list two more painterly limitations, #1079 (effectors and per-splat depth
clipping ignored) and #1001 (`blend_strength` a no-op). Both described the deleted pass and no
longer apply; see [Recently resolved](#recently-resolved).

**Workaround:** none for the effect. To check what a scene gets, read
`painterly_refusal_reason` in the render stats.

## Scripting API

### `get_statistics()` waits for the running frame with a separate render thread ([#1030](https://github.com/klausi3D/godotGS/issues/1030))

**Status: Active.**

`GaussianSplatNode3D.get_statistics()` and `GaussianSplatRenderer.get_render_stats()` read what
the render thread writes while it draws. With `rendering/driver/threads/thread_model` set to
separate, as in the starter template, the call therefore waits until that frame is finished. So a
script that asks in every frame gives up part of what the separate thread is for. How much has not
been measured. The other thread models do not wait.

**Workaround:** ask a few times per second, for example from a `Timer`. The starter template's
performance overlay asks four times per second.

**Only from the main thread.** A `Thread` or a task of the `WorkerThreadPool` that asks does not
wait, and can still crash the engine as described there.

This page used to say that such a call can crash the engine; see
[Recently resolved](#recently-resolved).

### Color grading cannot be baked on a node that renders a `splat_asset` ([#1105](https://github.com/klausi3D/godotGS/issues/1105))

`GaussianSplatNode3D.bake_color_grading()`, `bake_color_grading_snapshot()` and
`restore_color_grading()` work only on data supplied through `set_splat_data()`. On a node
that renders a `splat_asset` (the normal import path) they return `ERR_UNAVAILABLE`, print
why, and change nothing. The inspector shows the Bake section only for a node that holds
its own bakeable data.

**Impact:** none on the rendered result. The live `rendering/color_grading` grade already
applies to an asset-backed node, per instance on the GPU, so keep the resource enabled.
What you lose is only a bake's saving of about 20 ALU operations per splat
(`shaders/includes/color_grading_binning.glsl:8`).

**Why it is unsupported, not fixed:** the asset can be shared by several nodes and is
sealed once handed to the runtime, so it must not be rewritten. A node-owned copy would
duplicate the payload, take the node off the shared path, and would not survive a scene
reload. The bake math also does not yet match the live grade
([#1124](https://github.com/klausi3D/godotGS/issues/1124), suspected).

**Status:** **reproduced** on an RTX 3090 (Vulkan) before the change. On the same binary,
the asset-backed node's bake returned `ERR_UNCONFIGURED` ("no gaussian data loaded") and a
`set_splat_data()` node's bake returned `OK`. The unsupported-path error is now explicit
and covered by tests.

## Separate render thread (`thread_model=2`)

Only the starter template ships `rendering/driver/threads/thread_model=2`. The repository's
test project uses `1`. One CI case runs with a separate render thread: the
`Render-Thread Dispatch Characterization` case in `tests/ci/run_baseline_qa.py`
(`render_thread: "separate"`, in the self-hosted `baseline_qa.yml` lane). It drives
`GaussianSplatRenderer` test hooks directly and creates no `GaussianSplatNode3D`. A nightly,
non-blocking step runs three scenes with splat worlds, splat objects and effectors in this mode:
`Splat World Change` and the two physics interpolation scenes. The nightly does fail when one of them gives GPU memory back on
the wrong thread or not at all ([#1858](https://github.com/klausi3D/godotGS/issues/1858)). No CI lane runs the starter template. The characterization case is judged by its
verdict markers, not its exit code, because its own comment records that shutdown in this
mode is unstable.

The splats of a frame show the same instant as its meshes in this mode, too
([#1811](https://github.com/klausi3D/godotGS/issues/1811)). These cases remain:

- When the last splat node that is in view is freed or leaves the tree, the splats can disappear one frame before the meshes
  that go with it.
- What a script sets directly on a `GaussianSplatRenderer` instead of on a node can take effect one frame early, and so can a
  project setting.
- A lamp can decide one frame early, by the new bounds of a splat node, whether it draws its shadow again.
- While a script edits the content of a `GaussianData`, a frame can show a part of the edit.
- A script that connects to `RenderingServer.frame_pre_draw` in a receiver of that signal and moves splats there is one frame
  late the first time. `await` on the signal in a loop or in `_process()` is in step.

The per-frame render-thread syncs that #1092 reported are fixed by #1094 (see
[Recently resolved](#recently-resolved)).

## GaussianSplatNode3D

### Showing or hiding one of many different splat objects stops the picture ([#2048](https://github.com/klausi3D/godotGS/issues/2048))

**Status: Active.**

In a scene without a world, every splat object in use is uploaded again when one of them is shown,
hidden, added or removed, or when it crosses its render distance. The picture stands still
meanwhile and is right afterwards. The more different assets the scene holds, the longer it takes.

| Scene (RTX 3090, generated splats) | Longest frame |
| --- | --- |
| 70 different objects of 50,000 splats, no world | about 1.4 s |
| The same with `automatic_object_detail` on | about 2.8 s |
| 15 different objects beside a paged world | about 0.3 s |
| 30 copies of one asset | about 35 ms |

Moving an object does not cause the pause.

**Workaround:** let nodes share one asset where you can, and show, hide, add or remove the others
while the game is loading.

### Automatic object detail can blur the dense part of an object ([#2056](https://github.com/klausi3D/godotGS/issues/2056))

**Status: Active.** The project setting `rendering/gaussian_splatting/lod/automatic_object_detail`
is off by default.

With the setting on, objects that exceed the splat limit are drawn with merged splats. Up to 65,536
splats share one cell size. When an object has a dense part and a wide, thin surrounding, such as a
scan that was not cropped, the dense part loses most of its detail. In one test, 2,173 of 25,000
splats of the dense part were left when the whole object was halved.

**Workaround:** crop the scan, or leave the setting off.

## GaussianSplatWorld3D

### A `GaussianSplatWorld3D` that is not on the HLOD route disappears next to a `GaussianSplatNode3D` ([#788](https://github.com/klausi3D/godotGS/issues/788))

**Status: Active for worlds off the HLOD route.**

A world with an HLOD tree over splats in memory, or a paged HLOD package,
can render alongside individual splat objects. Check the world node's
configuration warning if the world disappears.

- **Visible until a splat object appears.** An in-memory world can miss the
  HLOD route if it has an animation state machine or the automatic tree build
  fails. This includes worlds without a tree that exceed the automatic build
  limit or carry PLY semantics. Remove the unused state machine or bake a tree
  with `GaussianSplatWorld.bake_hlod()`, as appropriate.
- **Missing even on its own.** The renderer cannot draw the old file-backed
  streaming format directly. Import the `.gsplatworld` as a paged package.
- **Over budget.** A world refused for lack of GPU memory can leave only the
  objects visible. Check the reported reason and try a paged world.

See [Large worlds](../features/large-worlds.md#how-a-world-gets-onto-the-hlod-route).

### Changing a world's content loads it again ([#1008](https://github.com/klausi3D/godotGS/issues/1008))

**Status: Mitigated.** `quality/lod_bias`, `quality/max_render_distance`, `quality/hlod_tau_px`, opacity
and wind now change the world in place ([#1829](https://github.com/klausi3D/godotGS/pull/1829)).

These changes still submit the whole world again, and the renderer uploads it again:

- the world resource reports a change, for example after `set_gaussian_data()`, `set_bounds()` or
  `set_metadata()`;
- `quality/lod_enabled` or `quality/max_splat_count` is set.

It happens once per change, not in every frame. Before HLOD it took about 2.1 s for 1 million splats
(RTX 3090, September 2026). It has not been measured since.

**Workaround:** make these changes at load boundaries, not during gameplay.

### Editing a world's metadata in place does not reach the renderer ([#1002](https://github.com/klausi3D/godotGS/issues/1002))

**Status: Mitigated.** `GaussianSplatWorld::clear()` now emits `changed`, so an emptied
world reaches the renderer. See [Recently resolved](#recently-resolved).

`get_metadata()` returns the resource's `Dictionary` by reference, so mutating it from
script changes the resource without emitting `changed`. The director holds its own copy of
the submission rather than the resource, so nothing re-registers and the director keeps the
previous metadata.

**Workaround:** build a new `Dictionary` and assign it with `set_metadata()`.

### Bounds are never re-derived after they are once set ([#1003](https://github.com/klausi3D/godotGS/issues/1003))

**Status: Active.**

Bounds are derived from the payload only while they are empty
(`GaussianSplatWorld::set_gaussian_data` and `set_chunk_payload_source`). Once `bounds` has volume —
however it got there — a later payload assignment never re-derives it, and the stale value
becomes the culling AABB. Content relocated with its payload can be culled at the wrong
place.

**Workaround:** call `set_bounds()` explicitly after relocating a payload.

### `strict_identity_transform` is bypassed on every resubmit ([#1006](https://github.com/klausi3D/godotGS/issues/1006))

**Status: Active.**

The transform check runs on every *apply* path and on no *resubmit* path — the resubmit
helper, `_resubmit_world_submission_if_registered()`, calls `_register_shared_renderer()` directly, which contains no check. So a world
node moved after a successful apply is republished unchecked by any of the parameter
setters. A world on the HLOD route follows its node, so it is drawn at the new place.

**Workaround:** do not move a `GaussianSplatWorld3D` after applying it while
`strict_identity_transform` is on; the setting will not catch you.

### A resource replaced mid-load can stay connected ([#1005](https://github.com/klausi3D/godotGS/issues/1005))

**Status: Engine limitation.** The mechanism is in upstream Godot's `Resource`; the module
triggers it by connecting to a world resource that may still be loading.

`Resource::connect_changed` routes through the loader when called off the main thread
during a load, queueing the connection rather than making it; a matching
`disconnect_changed` on the main thread then finds nothing connected and is a silent no-op,
because it never reaches that queue. The queued connection is honoured afterwards anyway.
A world resource swapped inside that window can leave the old resource connected and
resubmitting.

**Evidence:** confirmed at code level; the reachable window is narrow and no end-to-end
reproduction was constructed.

**Workaround:** avoid replacing a world resource while it is still loading.

## Sorting

### A failed sorter grow can lose both sorters ([#983](https://github.com/klausi3D/godotGS/issues/983))

**Status: Active.**

A tile-sorter grow in `TileGlobalSortResources::ensure_resources()` keeps the old sorter until
the larger one is built, but releases it before the enlarged buffers are allocated. If that
allocation fails, the new sorter is dropped as well, and the renderer tries again at half the
size.

**Evidence:** a code-reading finding, **not reproduced on NVIDIA hardware** — unproven, not
absent. It is strictly narrower than what #982 fixed.

**Workaround:** reduce splat count rather than raising the overlap-record cap.

## Platforms and packaging

### Large worlds are not tested on 8 GB graphics cards ([#2051](https://github.com/klausi3D/godotGS/issues/2051))

**Status: Active.**

No test shows how a large world behaves on a card with 8 GB. There the renderer may use 60 % of the
memory, about 4.8 GB.

**Workaround:** none. To try a smaller budget on a larger card, set
`rendering/gaussian_splatting/hlod/route_vram_budget_mb`.

### Linux is smoke-tested, not editor-tested

**Status: Active.**

On Linux, CI runs headless tests on a hosted runner without a GPU, and the GPU tests (sorting,
renderer and QA scenes) on one machine with an RTX 3080. No test uses the editor's interface on
Linux, and no other Linux GPU is tested. See the
[compatibility matrix](../reference/compatibility-matrix.md).

**Workaround:** none. Treat Linux as an evaluation platform.

### macOS is build-supported and unvalidated

**Status: Active.**

The build accepts macOS and no lane exercises it. There is no macOS CI, no published macOS
binary, and no evidence of any kind.

**Workaround:** build from source and validate it yourself.

### Nightly Linux editors are unoptimized

**Status: Active.**

Nightly Linux builds are `dev_build=yes` (`-O0`), which inflates CPU-side frame cost by
roughly an order of magnitude; the `.dev` segment in the filename is that flag. This is a
**nightly** property — a tagged release builds Linux without it.

**Workaround:** use nightlies to see GodotGS work, not to judge how fast it is. Build with
`target=editor optimize=speed_trace` for representative numbers.

### No Linux export template is attached to releases ([#1015](https://github.com/klausi3D/godotGS/issues/1015))

**Status: Active.**

The Linux export template is built and uploaded as a CI artifact
(`build_linux_export_template` in `release_builds.yml`), but `publish_release` does not
attach it. The only template attached to a release is the Windows one, and only when the
Windows build of that run succeeded. Exporting a Gaussian-Splatting
game on Linux therefore requires building the template yourself. See
[export templates](export-templates.md).

**Workaround:** build the Linux template from source.

### Nothing is code-signed ([#1015](https://github.com/klausi3D/godotGS/issues/1015))

**Status: Active.**

No published binary is signed, on any platform — there is no signing step anywhere in the
release workflows. Windows SmartScreen will warn on the editor and on games exported with
the GodotGS template.

**Workaround:** verify downloads against the published `.sha256` sidecars.

---

## Proposed, not yet accepted

**Everything in this section is still a blocker.** These are defects someone has proposed
shipping with, where no named human has accepted them yet. They are drafted here so the
user-facing disclosure and the acceptance-bar disposition are written together and cannot
drift apart. **Nothing here may be cited as an `accepted_alpha_limitation`** — a candidate
bundle that does so is wrong twice over, because the acceptance does not exist and because
the gate additionally requires a `public_alpha_issue_ledger` entry that does not exist
either. The machinery behind both conditions — and the reason a classification means less
than it looks — is in the acceptance bar's
[§9.1](../governance/release-acceptance-bar.md); it is deliberately not restated here.

---

**No proposal is outstanding.** The section is empty, and it is kept
even when empty because the mechanism is the point: it is where a disclosure is drafted
while its disposition is still open, and an empty section is a statement that no such draft
is outstanding — not an invitation to skip the step.

A previous entry here was **#1025** (splats trailing under TAA in motion). A named human
accepted it on
[2026-09-20](https://github.com/klausi3D/godotGS/issues/1025#issuecomment-5752837553), which
met the acceptance bar's §10.1 condition 4, so it moved up into
[Rendering](#rendering) as a real limitation. An earlier revision of that entry said splats
ghost under FSR2 too and told you to avoid it; that was a prediction, it was measured, and it
was wrong in the direction that costs you a working feature — which is the reason this
section exists at all.

The most recent entry here was **#54** (the bottom of the frame going empty when a frame needs
more overlap records than are allocated). A named human accepted it on
[2026-09-25](https://github.com/klausi3D/godotGS/issues/54#issuecomment-5838456717), so it
moved up into [Rendering](#rendering) as a real limitation, with the condition under which
that acceptance lapses stated in the entry.

---

## Recently resolved

These defects were listed or named on this page and have since been fixed on master. If you
read an earlier version of this page, the claims below are no longer true. Each fix was
re-checked in code at the commit named in its row's **Checked at** column.

Two rows are not fixes: #1079 and #1001 described the screen-space painterly pass, which was
deleted in #1611 (OD-4a). Their rows say so. The older painterly rows (#997, #1018, #851)
describe that pass as it was at their **Checked at** commit; `PainterlyRenderer` and the
`Painterly Material Render` scenario they name no longer exist, and painterly is refused (see
the "Painterly is refused" entry above).

| Issue | What this page used to say | Fixed by | Date | Now | Checked at |
| --- | --- | --- | --- | --- | --- |
| [#1007](https://github.com/klausi3D/godotGS/issues/1007) | Applying a world writes a `world_path` key into the metadata of your resource, and a later save keeps it. | [#1267](https://github.com/klausi3D/godotGS/pull/1267) | 2026-10-23 | The node submits a deep copy of the metadata and adds the key only there. | `83009c9173c` |
| [#1008](https://github.com/klausi3D/godotGS/issues/1008) | Changing `lod_bias` or `max_render_distance` loads the world again. | [#1829](https://github.com/klausi3D/godotGS/pull/1829) | 2026-12-24 | Both change the world in place. Other changes still load it again; see [GaussianSplatWorld3D](#gaussiansplatworld3d). | `83009c9173c` |
| [#788](https://github.com/klausi3D/godotGS/issues/788) | A world and a splat object cannot appear together. | [`78d80bd88e1`](https://github.com/klausi3D/godotGS/commit/78d80bd88e1) | 2026-11-04 | HLOD draws them together. See [GaussianSplatWorld3D](#gaussiansplatworld3d) for the remaining limits. | `2de91c850ff` |
| [#1095](https://github.com/klausi3D/godotGS/issues/1095) | Splat objects cast no shadows. | [#1316](https://github.com/klausi3D/godotGS/pull/1316) | 2026-11-06 | HLOD worlds and objects cast directional shadows. See [Rendering](#rendering) for light types and remaining gaps. | `2de91c850ff` |
| [#1030](https://github.com/klausi3D/godotGS/issues/1030) | `get_statistics()` can crash the engine when it is polled in every frame. | The change that added this row | 2026-12-24 | With a separate render thread, the queries of the renderer that return dictionaries, lists or texts wait for the running frame and return copies. 8 of 9 test runs crashed before, 0 of 9 with the wait; the copies were added after those runs. | The change that added this row |
| [#997](https://github.com/klausi3D/godotGS/issues/997) | The painterly material cannot be assigned from a scene, because `GaussianSplatNode3D` does not bind `painterly/material`. The demo scenes' assignment is discarded at load, and no in-repo test exercises the painterly GPU path. | [#1028](https://github.com/klausi3D/godotGS/pull/1028) | 2026-09-20 | `GaussianSplatNode3D` binds `painterly/material` and pushes it to the renderer. The `Painterly Material Render` runtime scenario fails when painterly does not run. What is still open is listed under Rendering as **Mitigated**. Issue closed 2026-10-01. | `eff00db450c` |
| [#1018](https://github.com/klausi3D/godotGS/issues/1018) | Per-node wind freezes mid-sway under painterly, because `wind_time_seconds` is never advanced. | [#1033](https://github.com/klausi3D/godotGS/pull/1033) | 2026-09-20 | `PainterlyRenderer::populate_painterly_gbuffer` calls `apply_wind_to_render_params`, and `tests/ci/check_render_param_family_producers.py` fails if a producer stops doing so. Issue closed 2026-10-01. | `eff00db450c` |
| [#833](https://github.com/klausi3D/godotGS/issues/833) | Named in the note above as a §11 alpha blocker: the starter template's performance overlay never updates. | [#1027](https://github.com/klausi3D/godotGS/pull/1027), [#1031](https://github.com/klausi3D/godotGS/pull/1031), [#1032](https://github.com/klausi3D/godotGS/pull/1032) | merged 2026-09-20; issue closed 2026-09-27 | Issue closed. Struck from the bar's §11 list (item 9) on 2026-09-30. | `eff00db450c` |
| [#851](https://github.com/klausi3D/godotGS/issues/851) | Painterly ignores scene lighting: it assigns none of the lighting, shadow or light-cluster fields and leaves `direct_lighting_mode` at `0`, so lights, shadows and the `lighting/*` project settings have no effect on a painterly frame. Named as a §11 alpha blocker. | [#1078](https://github.com/klausi3D/godotGS/pull/1078) | 2026-10-01 | `PainterlyRenderer::populate_painterly_gbuffer` calls `apply_lighting_to_render_params`, the writer the baseline uses, which sets `direct_lighting_mode = 1`. Issue closed 2026-10-01. No PR-gating guard covers the lighting writer yet ([#1079](https://github.com/klausi3D/godotGS/issues/1079), item 3). | `eff00db450c` |
| [#1077](https://github.com/klausi3D/godotGS/issues/1077) | The starter template exits abnormally at shutdown under its `thread_model=2` (`RenderingDevice::free` off the render thread; exit 127/139 or `0xC0000409`). After #1133 fixed that crash, one `RenderingDevice::finalize ... can only be called from the render thread` error remained at every quit, with exit 0. Named as a §11 alpha blocker (item 11) from 2026-10-03. | [#1133](https://github.com/klausi3D/godotGS/pull/1133), [#1145](https://github.com/klausi3D/godotGS/pull/1145) | 2026-10-02 and 2026-10-04 | Issue closed. #1145 backports upstream godotengine/godot#123391, which hands the main `RenderingDevice` back to the main thread after the render thread exits, so `finalize()` runs. [Independent re-run](https://github.com/klausi3D/godotGS/pull/1145#pullrequestreview-5404840280): base 3 of 3 runs with the error, exits 0/139/0; fix 0 of 3, exit 0 in all three, no `ObjectDB` leak. NVIDIA / Vulkan / Windows only. No automated lane asserts it yet (#1148). | `0e78f528537` |
| [#1092](https://github.com/klausi3D/godotGS/issues/1092) | Every `GaussianSplatNode3D` re-queries the viewport's render target and texture every frame, which under `thread_model=2` forces two render-thread syncs per frame: the starter template ran at 43 FPS with 768 splats and 24 FPS with a 252k-splat scan. The workaround was `thread_model=1`. | [#1094](https://github.com/klausi3D/godotGS/pull/1094) | 2026-10-01 | The node re-queries only when the viewport or its size changes. Measured on #1094 (optimized build, RTX 3090, 1280×720, vsync 60 Hz, `thread_model=2`): the template went from 44.1–46.8 to 59.1–59.8 FPS with no sync warnings. Issue closed 2026-10-04. The 252k-splat scan went from 24.3–25.4 to 29.3–31.9 FPS, still below vsync; the closing comment puts that remaining cost outside this sync defect. The scan was not measured under `thread_model=1`, so whether `thread_model=2` still costs it anything is unknown. | `eff00db450c` |
| [#1089](https://github.com/klausi3D/godotGS/issues/1089) | With `rendering/cast_shadow` on and a shadowed `DirectionalLight3D`, the splat shadow pass rasterizes nothing and blits the main camera's splat depth into every cascade: the splats shadow themselves and go dark, a camera-following dark shape appears on the ground, and a hidden node keeps casting. The starter template ships that configuration and rendered its cloud at a mean luma of 0.31 against 0.88 with the light's shadows off. | [#1113](https://github.com/klausi3D/godotGS/pull/1113) (#1095 slice 1, commit `7a9b170fe6f`) | 2026-10-03 | Issue closed 2026-10-03. `GaussianSplatRenderer::render_shadow_depth_map` blits only a depth image its own pass rasterized (`rastered_splat_count > 0`, not a cached reuse or painterly output, the rasterizer's current depth target at the atlas-rect size); otherwise it returns `SHADOW_SKIP_NO_CASTER_RASTERED` and writes nothing. [Closing comment](https://github.com/klausi3D/godotGS/issues/1089#issuecomment-5972398702): on the template, splat luma 0.31 → 0.88 (equal to shadows off), false floor-shadow pixels 23,248 → 0, mesh shadows unchanged, and a two-omni-light check showed no cross-light depth copy. At that commit splats cast no shadows. See the current [Rendering](#rendering) entry for #1095. | `ab74e332aa8` |
| [#1002](https://github.com/klausi3D/godotGS/issues/1002) | An emptied world does not reach the renderer: `GaussianSplatWorld::clear()` emits no `changed`, so the director keeps the old payload and the old content stays on screen. Workaround: assign an empty `GaussianData` instead. | [#1197](https://github.com/klausi3D/godotGS/pull/1197) | on merge of #1197 | `GaussianSplatWorld::clear()` emits `changed` once, after its full reset. The world node resubmits the empty world, and `GaussianSplatRenderer::apply_world_submission_contract` drops a zero-splat payload. A `[Node][SceneTree]` test asserts that after `clear()` the director's record holds no payload. The renderer step is checked in code only, with no GPU run. The metadata path is still open; it is the Mitigated entry under GaussianSplatWorld3D. | `d365a082576` |
| [#1079](https://github.com/klausi3D/godotGS/issues/1079) | Painterly ignores sphere effectors and per-splat depth clipping: `PainterlyRenderer::populate_painterly_gbuffer` set only a subset of the render parameters, so `SphereEffector3D` did nothing under painterly and occlusion against meshes relied only on the painterly composite's depth test. | Not fixed: obsolete. The pass was deleted in [#1611](https://github.com/klausi3D/godotGS/pull/1611) (PR-11b-2a, OD-4a) | 2026-12-04 | `PainterlyRenderer` and the painterly composite are gone; painterly is refused and the baseline producer draws the frame, so effectors and per-splat depth clipping apply as without painterly. The issue is still open on GitHub; closing it is the owner's call. | `502d2011a11` |
| [#1001](https://github.com/klausi3D/godotGS/issues/1001) | The painterly composite's `blend_strength` is a no-op: `PainterlyRenderer::composite_painterly_output` assigned it the literal `1.0f`. | Not fixed: obsolete. The pass was deleted in [#1611](https://github.com/klausi3D/godotGS/pull/1611) (PR-11b-2a, OD-4a) | 2026-12-04 | `PainterlyRenderer`, `shaders/painterly_composite.glsl` and its push constant are gone, so there is no composite and no `blend_strength`. Issue closed 2026-12-24. | `502d2011a11` |
