# Open work

A work list for agents and people who start without any history. It holds 108 tasks: open defects, gaps in the tests, wrong
documentation and missing features. Each task was checked by reading the code of master `b1b97fc8ce` (2026-12-25);
PR #1897, merged later that day, is worked in. Most were
**not** reproduced in a run; the text says where something was measured.

**This is a snapshot, not a status page.** The live status is in GitHub Issues. If an issue and this list differ, the issue
wins. Delete a task from its page, and its row and links on this page, in the PR that finishes it, and delete this folder when it is empty or more than three months old.

## How to work with it

1. Read [`AGENTS.md`](../../../AGENTS.md), then the `AGENTS.md` of the folder you will change.
2. Pick a task in the [order below](#order). One task is one branch and one PR, unless its text says otherwise. If a task has no
   issue, the PR describes the defect itself.
3. **Prove the defect first**, with a test or a picture that fails. If it does not fail, the list is wrong: remove the task and say why.
4. Look at the open PRs before you start. Other people and agents work here at the same time.
5. Where a task says "owner", ask before you write code. Do not decide it yourself and do not raise a limit to get past it.
6. A PR that changes rendering shows pictures before and after, and the author says in plain words what is different.
7. Before you edit a file listed in `TREE_SOURCES` in `tests/runtime/flythrough/world_cache.py`, know that CI then rebuilds the big
   test worlds. Land such changes together. PR #1888 already changes one of these files.

Rule 6, the order of work, the limit of one large project and the pause for new work on scale come with PR #1879. They are not in
`AGENTS.md` on master yet, but this list already uses them.

**Reading an entry.** Priority: P0 blocks a game, P1 is clearly noticed, P2 is a real defect with limited effect, P3 is
cleanup. Where it differs from the label on GitHub, the entry is the opinion of this check and the owner decides. Size: S is one small
PR, M one normal PR, L several PRs. Needs: *GPU* is a real graphics card, *scan* a real captured scene, *owner* a decision of the owner.

## Already in a PR

Do not start these again. Help to review them, or finish them if the owner asks.

| PR | What it fixes | What is still missing |
| --- | --- | --- |
| [#1879](https://github.com/klausi3D/godotGS/pull/1879) | Rules that start from the game, the test room GS-ROOM-1, two test errors of GS-COMBINED-1 | Review. The room has not run on a GPU |
| [#1887](https://github.com/klausi3D/godotGS/pull/1887) | #1860 (P0): a dimmed lamp leaves black shadows | Owner decisions named in the PR, GPU run, review |
| [#1894](https://github.com/klausi3D/godotGS/pull/1894) | #1861: light on splats burns out to white. Stacked on #1887 | Owner decision [PIC-07](pictures-and-light.md#pic-07-strength-of-lamps-on-splats), GPU run, review. Most checks start only after #1887 is merged and the base is master |
| [#1895](https://github.com/klausi3D/godotGS/pull/1895) | #1859 (P0): glass and particles in front of splats vanish | The owner accepts the ordering rule, GPU run, a second review |
| [#1888](https://github.com/klausi3D/godotGS/pull/1888) | #1862: splats without normals are lit wrongly | Owner decisions named in the PR, GPU run, review |
| [#1885](https://github.com/klausi3D/godotGS/pull/1885) | #1863: the release check accepts failed tests | Owner decisions named in the PR, review. No candidate can pass before #1241 is settled |
| [#1886](https://github.com/klausi3D/godotGS/pull/1886) | #1864: the picture check does not see colours | Three scores must be captured again on the GPU runner |
| [#1884](https://github.com/klausi3D/godotGS/pull/1884) | #1876: a cleared world builds a sorter | Conflicts with master, failed checks, review |
| [#1774](https://github.com/klausi3D/godotGS/pull/1774) | Edits at run time keep the detail tree | Conflicts with master, pictures from a GPU, review. [WLD-07](worlds.md#wld-07-condition-for-deleting-the-old-route) to [WLD-10](worlds.md#wld-10-delete-the-old-chunk-route) and [WLD-01](worlds.md#wld-01-failed-import-can-overwrite-its-source) touch the same code |

Merge #1879 first, then #1887 and #1894. Whoever merges a fix after #1879 also removes the entry of the fixed check from
`tests/runtime/gs_room_1_known_failures.json` (added by #1879); otherwise the nightly room turns red on purpose. Most of these PRs add lines to
`CHANGELOG.md`, and some to the same scenario lists, so expect small conflicts: keep both sides.
GS-COMBINED-1 is red on almost every PR and is not a required check. On a draft PR it is always red, because it does not run there.

## Decisions only the owner can make

| Question | Task |
| --- | --- |
| Shall lamps light splats as strongly as meshes (`direct_light_scale` 1.0 instead of 0.5)? | [PIC-07](pictures-and-light.md#pic-07-strength-of-lamps-on-splats) |
| Is the drawing order for smoke and water that reach through splats good enough? | [PIC-16](pictures-and-light.md#pic-16-transparent-objects-that-reach-through-splats) |
| How close to the reference must the picture be (tolerance values of the reference quality ADR)? | [PIC-01](pictures-and-light.md#pic-01-close-walls-become-see-through), [PIC-18](pictures-and-light.md#pic-18-exact-exponential), [PIC-17](pictures-and-light.md#pic-17-early-stop-in-the-raster) |
| May the strength of effectors on solid splats change (up to five times stronger)? | [PIC-06](pictures-and-light.md#pic-06-effectors-push-splats-unevenly-or-not-at-all) |
| Does the large-world test suffice to delete the old chunk route? | [WLD-07](worlds.md#wld-07-condition-for-deleting-the-old-route) |
| What does a quality tier limit now? | [WLD-06](worlds.md#wld-06-what-a-quality-tier-limits) |
| Should detail follow a frame time goal? | [WLD-03](worlds.md#wld-03-detail-limit-that-follows-a-frame-time) |
| How are S1, A6 and V1 of GS-COMBINED-1 judged? | [TST-05](tests-and-gates.md#tst-05-gs-combined-1-rules-for-s1-a6-and-v1) |
| Which real scan may CI use, and may its pictures be public? | [BIG-02](missing-features.md#big-02-a-real-scan-in-the-nightly-check), [TST-08](tests-and-gates.md#tst-08-look-at-a-real-scan-before-a-release) |
| Is AMD still a goal of v1.0? | [BIG-06](missing-features.md#big-06-amd) |
| Which reference pictures show the painterly look? | [BIG-01](missing-features.md#big-01-painterly-look-per-splat) |

## Order

First P0 bugs and what looked wrong in the last playtest, then half-done work, then the rest. All P0 bugs of this
check are in a PR (see above). The half-done work is the removal of the chunk route:
[WLD-07](worlds.md#wld-07-condition-for-deleting-the-old-route), [WLD-08](worlds.md#wld-08-second-way-of-drawing-worlds-from-memory), [WLD-09](worlds.md#wld-09-cases-the-remaining-route-refuses), [WLD-05](worlds.md#wld-05-tests-and-scenes-written-for-the-old-route), [WLD-06](worlds.md#wld-06-what-a-quality-tier-limits), and last [WLD-10](worlds.md#wld-10-delete-the-old-chunk-route). At most one large project is open at a time.

**Good first tasks**, because they need no GPU, no scan, no decision and no open PR: [PIC-09](pictures-and-light.md#pic-09-effector-slots-and-scope), [WLD-12](worlds.md#wld-12-parts-of-a-world-that-cannot-be-read), [NOD-02](nodes-files-editor.md#nod-02-metadata-of-a-world-file), [NOD-04](nodes-files-editor.md#nod-04-quality-values-that-are-changed-silently), [NOD-05](nodes-files-editor.md#nod-05-lod_bias-is-documented-backwards), [NOD-06](nodes-files-editor.md#nod-06-debug-overlays-switch-on-for-the-whole-project), [NOD-07](nodes-files-editor.md#nod-07-failed-merge-hides-the-children), [NOD-08](nodes-files-editor.md#nod-08-small-node-api-fixes), [NOD-09](nodes-files-editor.md#nod-09-node-statistics), [TST-16](tests-and-gates.md#tst-16-blocks-shared-by-c-and-shaders), [TST-18](tests-and-gates.md#tst-18-crashes-inside-the-test-groups), [DOC-01](documentation.md#doc-01-pages-for-users).

### P1

| Task | What | Size | Needs | Issues |
| --- | --- | --- | --- | --- |
| [PIC-01](pictures-and-light.md#pic-01-close-walls-become-see-through) | Close walls become see-through | M | owner, GPU, scan | #1554, #538 |
| [PIC-02](pictures-and-light.md#pic-02-colours-of-scripted-splats-and-of-editor-previews) | Colours of scripted splats and of editor previews | M | GPU | #1056, #1891 |
| [PIC-03](pictures-and-light.md#pic-03-gaps-in-far-flat-ground) | Gaps in far, flat ground | M | GPU, scan, owner | #1450, #1554 |
| [PIC-04](pictures-and-light.md#pic-04-shadow-under-a-sky-turns-black) | Shadow under a sky turns black | M | GPU, scan | #1061, #1055 |
| [PIC-05](pictures-and-light.md#pic-05-mirrored-splat-objects) | Mirrored splat objects | M | GPU | - |
| [PIC-06](pictures-and-light.md#pic-06-effectors-push-splats-unevenly-or-not-at-all) | Effectors push splats unevenly or not at all | M | GPU, owner | - |
| [PIC-07](pictures-and-light.md#pic-07-strength-of-lamps-on-splats) | Strength of lamps on splats | S | owner, GPU, scan | #1861 |
| [WLD-01](worlds.md#wld-01-failed-import-can-overwrite-its-source) | Failed import can overwrite its source | S | - | #1874 |
| [WLD-02](worlds.md#wld-02-detail-flashes-in-motion) | Detail flashes in motion | M | GPU, scan | #1750 |
| [WLD-03](worlds.md#wld-03-detail-limit-that-follows-a-frame-time) | Detail limit that follows a frame time | M | owner, GPU, scan | #1746, #1733 |
| [WLD-04](worlds.md#wld-04-levels-freed-behind-a-loading-screen) | Levels freed behind a loading screen | M | - | #1877, #1858, #1876 |
| [NOD-01](nodes-files-editor.md#nod-01-edit-file-applied-to-the-wrong-scene) | Edit file applied to the wrong scene | M | owner | #773 |
| [TST-01](tests-and-gates.md#tst-01-test-groups-that-cannot-turn-ci-red) | Test groups that cannot turn CI red | M | GPU | #1166 |
| [TST-02](tests-and-gates.md#tst-02-gpu-tests-that-never-run) | GPU tests that never run | M | GPU | #1166, #1847 |
| [TST-03](tests-and-gates.md#tst-03-a-silent-test-counts-as-fine) | A silent test counts as fine | M | GPU | #891 |
| [TST-04](tests-and-gates.md#tst-04-gs-combined-1-tell-new-failures-from-known-ones) | GS-COMBINED-1: tell new failures from known ones | M | owner, GPU | #1565, #1424, #1703, #788 |
| [TST-05](tests-and-gates.md#tst-05-gs-combined-1-rules-for-s1-a6-and-v1) | GS-COMBINED-1: rules for S1, A6 and V1 | M | owner, GPU | #1424, #1703, #788, #1565 |
| [TST-06](tests-and-gates.md#tst-06-picture-tests-run-with-other-settings-than-a-new-game) | Picture tests run with other settings than a new game | M | GPU | #903, #1139 |
| [TST-07](tests-and-gates.md#tst-07-slowdowns-are-not-noticed) | Slowdowns are not noticed | M | GPU, owner | #523, #778, #763, #883 |
| [TST-08](tests-and-gates.md#tst-08-look-at-a-real-scan-before-a-release) | Look at a real scan before a release | M | owner, GPU, scan, Windows | #1012, #1085, #1152 |
| [TST-09](tests-and-gates.md#tst-09-separate-render-thread-in-ci) | Separate render thread in CI | S | owner, GPU | #1148 |
| [BIG-01](missing-features.md#big-01-painterly-look-per-splat) | Painterly look per splat | L | owner, GPU | - |
| [BIG-02](missing-features.md#big-02-a-real-scan-in-the-nightly-check) | A real scan in the nightly check | M | owner, scan, GPU | #1012, #1741 |

### P2

| Task | What | Size | Needs | Issues |
| --- | --- | --- | --- | --- |
| [PIC-08](pictures-and-light.md#pic-08-very-flat-splats-are-missing) | Very flat splats are missing | M | GPU | #1227 |
| [PIC-09](pictures-and-light.md#pic-09-effector-slots-and-scope) | Effector slots and scope | M | - | - |
| [PIC-10](pictures-and-light.md#pic-10-light-and-shadow-masks) | Light and shadow masks | M | GPU | #1095 |
| [PIC-11](pictures-and-light.md#pic-11-copies-of-one-asset-disturb-each-other) | Copies of one asset disturb each other | M | GPU | #1245 |
| [PIC-12](pictures-and-light.md#pic-12-trails-under-taa-depth-and-motion-vectors) | Trails under TAA: depth and motion vectors | L | owner, GPU, scan | #1025 |
| [PIC-13](pictures-and-light.md#pic-13-the-picture-changes-while-nothing-moves) | The picture changes while nothing moves | L | GPU, Windows | #1820 |
| [PIC-14](pictures-and-light.md#pic-14-full-screen-tiles-drop-splats) | Full screen tiles drop splats | L | owner, GPU, scan | #1541, #1461 |
| [PIC-15](pictures-and-light.md#pic-15-objects-missing-in-a-second-view) | Objects missing in a second view | M | GPU | - |
| [PIC-16](pictures-and-light.md#pic-16-transparent-objects-that-reach-through-splats) | Transparent objects that reach through splats | M | owner, GPU | #1859 |
| [PIC-17](pictures-and-light.md#pic-17-early-stop-in-the-raster) | Early stop in the raster | S | owner, GPU | - |
| [PIC-18](pictures-and-light.md#pic-18-exact-exponential) | Exact exponential | S | owner, GPU | #526, #1554 |
| [PIC-19](pictures-and-light.md#pic-19-sorter-on-devices-with-small-limits) | Sorter on devices with small limits | S | GPU | #707 |
| [WLD-05](worlds.md#wld-05-tests-and-scenes-written-for-the-old-route) | Tests and scenes written for the old route | M | GPU | #1241, #786, #959, #523 |
| [WLD-06](worlds.md#wld-06-what-a-quality-tier-limits) | What a quality tier limits | M | owner | #1613, #1651, #1866, #1870 ... |
| [WLD-07](worlds.md#wld-07-condition-for-deleting-the-old-route) | Condition for deleting the old route | S | owner, GPU | - |
| [WLD-08](worlds.md#wld-08-second-way-of-drawing-worlds-from-memory) | Second way of drawing worlds from memory | L | GPU, owner | #1585 |
| [WLD-09](worlds.md#wld-09-cases-the-remaining-route-refuses) | Cases the remaining route refuses | M | GPU, owner | #788, #1585, #1549 |
| [WLD-10](worlds.md#wld-10-delete-the-old-chunk-route) | Delete the old chunk route | L | owner, GPU | #1351, #1053, #1503, #1651 ... |
| [WLD-11](worlds.md#wld-11-brightness-of-merged-detail-levels) | Brightness of merged detail levels | M | GPU, scan | #1741, #1450, #1737, #1883 |
| [WLD-12](worlds.md#wld-12-parts-of-a-world-that-cannot-be-read) | Parts of a world that cannot be read | M | - | #1493 |
| [WLD-13](worlds.md#wld-13-lowering-the-memory-budget) | Lowering the memory budget | M | GPU | #1740, #1727, #1870 |
| [WLD-14](worlds.md#wld-14-second-copy-of-every-splat-on-the-gpu) | Second copy of every splat on the GPU | M | GPU | #1550 |
| [WLD-15](worlds.md#wld-15-reads-that-race-with-the-render-thread) | Reads that race with the render thread | S | GPU | #1030, #1877 |
| [WLD-16](worlds.md#wld-16-collision-from-the-editor) | Collision from the editor | L | scan | #1193, #1827, #1853 |
| [WLD-17](worlds.md#wld-17-moving-a-node-to-another-world3d) | Moving a node to another World3D | M | GPU | #863, #870 |
| [NOD-02](nodes-files-editor.md#nod-02-metadata-of-a-world-file) | Metadata of a world file | S | - | - |
| [NOD-03](nodes-files-editor.md#nod-03-safe-saves) | Safe saves | S | Windows | #1257 |
| [NOD-04](nodes-files-editor.md#nod-04-quality-values-that-are-changed-silently) | Quality values that are changed silently | S | - | - |
| [NOD-05](nodes-files-editor.md#nod-05-lod_bias-is-documented-backwards) | lod_bias is documented backwards | S | - | - |
| [NOD-06](nodes-files-editor.md#nod-06-debug-overlays-switch-on-for-the-whole-project) | Debug overlays switch on for the whole project | S | - | - |
| [NOD-07](nodes-files-editor.md#nod-07-failed-merge-hides-the-children) | Failed merge hides the children | S | - | - |
| [NOD-08](nodes-files-editor.md#nod-08-small-node-api-fixes) | Small node API fixes | S | - | - |
| [NOD-09](nodes-files-editor.md#nod-09-node-statistics) | Node statistics | S | - | #1313 |
| [NOD-10](nodes-files-editor.md#nod-10-order-of-the-node-inspector) | Order of the node inspector | M | owner | #836 |
| [NOD-11](nodes-files-editor.md#nod-11-painterly-leftovers) | Painterly leftovers | S | owner | #1615, #1079, #997 |
| [NOD-12](nodes-files-editor.md#nod-12-record-of-our-engine-changes) | Record of our engine changes | M | owner | #901, #324 |
| [NOD-13](nodes-files-editor.md#nod-13-windows-crash-reports) | Windows crash reports | S | Windows, owner | #385, #874 |
| [TST-10](tests-and-gates.md#tst-10-rest-of-the-visual-qa-work) | Rest of the visual QA work | M | owner, GPU | #1864 |
| [TST-11](tests-and-gates.md#tst-11-release-candidate-check) | Release candidate check | M | owner, GPU | #1863, #1016, #960 |
| [TST-12](tests-and-gates.md#tst-12-many-objects-and-small-assets-in-benchmarks) | Many objects and small assets in benchmarks | M | GPU | #842, #790 |
| [TST-13](tests-and-gates.md#tst-13-how-frame-times-are-measured) | How frame times are measured | M | GPU | - |
| [TST-14](tests-and-gates.md#tst-14-published-numbers-for-the-default-route) | Published numbers for the default route | M | GPU, scan, AMD, owner | #1441, #1191, #523, #697 ... |
| [TST-15](tests-and-gates.md#tst-15-performance-numbers-that-are-not-real) | Performance numbers that are not real | M | GPU | #1441, #530, #899 |
| [TST-16](tests-and-gates.md#tst-16-blocks-shared-by-c-and-shaders) | Blocks shared by C++ and shaders | M | - | #527 |
| [TST-17](tests-and-gates.md#tst-17-shadow-bias-test) | Shadow bias test | S | - | - |
| [TST-18](tests-and-gates.md#tst-18-crashes-inside-the-test-groups) | Crashes inside the test groups | M | - | #844 |
| [TST-19](tests-and-gates.md#tst-19-risk-class-of-interfaces) | Risk class of interfaces/ | S | owner | #1017 |
| [TST-20](tests-and-gates.md#tst-20-required-build-check) | Required build check | S | owner | - |
| [TST-21](tests-and-gates.md#tst-21-sanitizers-and-validation-layers) | Sanitizers and validation layers | L | owner, GPU | #1557 |
| [BIG-03](missing-features.md#big-03-splats-brighter-than-white) | Splats brighter than white | L | owner, GPU | - |
| [BIG-04](missing-features.md#big-04-fog-and-global-light-on-splats) | Fog and global light on splats | M | owner, GPU | #1555 |
| [BIG-05](missing-features.md#big-05-the-kitchen-as-the-test-room) | The kitchen as the test room | L | owner, GPU | - |
| [BIG-06](missing-features.md#big-06-amd) | AMD | S | owner | #1557 |
| [BIG-07](missing-features.md#big-07-comparison-with-another-renderer) | Comparison with another renderer | M | GPU, scan | #1191 |
| [BIG-08](missing-features.md#big-08-compute-raster-against-hardware-blending) | Compute raster against hardware blending | M | GPU, scan | #1191 |
| [BIG-09](missing-features.md#big-09-smaller-splat-record) | Smaller splat record | L | owner, GPU, scan | #1255 |
| [BIG-10](missing-features.md#big-10-move-to-godot-47) | Move to Godot 4.7 | L | owner, GPU, Windows | #946 |
| [DOC-01](documentation.md#doc-01-pages-for-users) | Pages for users | S | - | #1741, #1750, #1836, #1820 ... |
| [DOC-02](documentation.md#doc-02-class-reference) | Class reference | S | owner | #715, #1186, #1187 |
| [DOC-03](documentation.md#doc-03-readme-picture-and-compatibility-table) | README picture and compatibility table | S | GPU, Windows, owner | #184, #182 |

### P3

| Task | What | Size | Needs | Issues |
| --- | --- | --- | --- | --- |
| [PIC-20](pictures-and-light.md#pic-20-forward-mobile-vr-and-reflection-probes) | Forward Mobile, VR and reflection probes | M | owner, GPU | #1859, #942, #1160 |
| [PIC-21](pictures-and-light.md#pic-21-2x-msaa-on-devices-without-it) | 2x MSAA on devices without it | S | - | - |
| [PIC-22](pictures-and-light.md#pic-22-splat-projection-maths) | Splat projection maths | M | GPU | - |
| [PIC-23](pictures-and-light.md#pic-23-colour-grading-bake) | Colour grading bake | S | - | #1124, #1129 |
| [PIC-24](pictures-and-light.md#pic-24-orthographic-picture-test) | Orthographic picture test | S | GPU | #1156 |
| [PIC-25](pictures-and-light.md#pic-25-debug-views-and-counters-that-say-nothing) | Debug views and counters that say nothing | S | GPU | #1646 |
| [PIC-26](pictures-and-light.md#pic-26-gpu-binding-sets-built-every-frame) | GPU binding sets built every frame | M | GPU | #1184 |
| [PIC-27](pictures-and-light.md#pic-27-leftovers-in-the-engine-shadow-code) | Leftovers in the engine shadow code | S | GPU | #827 |
| [PIC-28](pictures-and-light.md#pic-28-second-lighting-mode-that-nothing-uses) | Second lighting mode that nothing uses | S | owner | #531, #1083 |
| [WLD-18](worlds.md#wld-18-per-frame-work-that-grows-with-the-world) | Per-frame work that grows with the world | M | - | - |
| [WLD-19](worlds.md#wld-19-extra-graphics-devices) | Extra graphics devices | S | GPU | #1146 |
| [WLD-20](worlds.md#wld-20-shader-cache-without-a-checksum) | Shader cache without a checksum | S | - | - |
| [NOD-14](nodes-files-editor.md#nod-14-saving-a-world-onto-its-own-file) | Saving a world onto its own file | S | Windows | - |
| [NOD-15](nodes-files-editor.md#nod-15-ply-import-drops-columns) | PLY import drops columns | S | - | - |
| [NOD-16](nodes-files-editor.md#nod-16-ply-import-and-memory) | PLY import and memory | S | owner | #762 |
| [NOD-17](nodes-files-editor.md#nod-17-spz-export-and-size) | SPZ export and size | S | owner | #1188 |
| [NOD-18](nodes-files-editor.md#nod-18-antialiasing-flag-is-lost-on-save) | Antialiasing flag is lost on save | S | owner | #1244 |
| [NOD-19](nodes-files-editor.md#nod-19-old-worlds-with-one-constant-normal) | Old worlds with one constant normal | S | owner | #1862 |
| [NOD-20](nodes-files-editor.md#nod-20-search-tree-after-an-edit) | Search tree after an edit | S | - | - |
| [NOD-21](nodes-files-editor.md#nod-21-frame-plan-pointer) | Frame plan pointer | M | - | #529, #356 |
| [NOD-22](nodes-files-editor.md#nod-22-split-a-function-of-1080-lines) | Split a function of 1,080 lines | M | GPU | #223, #356, #591 |
| [TST-22](tests-and-gates.md#tst-22-failures-seen-only-with-software-rendering) | Failures seen only with software rendering | M | GPU | - |
| [BIG-11](missing-features.md#big-11-skip-splats-behind-walls) | Skip splats behind walls | L | owner, GPU | - |
| [DOC-04](documentation.md#doc-04-architecture-pages) | Architecture pages | S | - | #530 |
| [DOC-05](documentation.md#doc-05-damaged-file-tests) | Damaged-file tests | S | - | - |

## Open issues that no task covers

Worth a look first; their claims were **not** checked: #1850 (heap corruption on a deep copy), #1851 (ground missing in whole 64 m
cells), #1893 (a refused world leaves the old one on the screen), #1216 (baking a scan of 8 million splats does not finish in 30 minutes).

Also not checked: #648, #703, #704, #706, #823, #853, #866, #897, #973, #989, #1014. GitHub has 186 more open issues of priority
P2 or P3 and 65 more without a priority label (2026-12-25).

## Issues the owner can probably close

| Issue | Why |
| --- | --- |
| #1858 | Fixed by the merged PR #1880. What is left of #1858 is in [WLD-04](worlds.md#wld-04-levels-freed-behind-a-loading-screen) |
| #1045 | The weekly job no longer hides a failure (PR #1867) |
| #774 | Saving works on a copy taken under the lock (PR #1198). `GaussianData::get_count()` still reads without it; note that in #1030 first |
| #541 | The class is deleted (PR #1854) |
| #1186 | Decided: `AnimationPlayer` is the way; the old class is deprecated (PR #1871) |
| #1817 | Fading a world updates it in place (PR #1829) |
| #1157, #1159 | The code and its tests show both as fixed |
| #1310 | The error was in the test scene. Close it by hand after #1879 is merged |
| #763 | The same as #778 |
| #1183 | Do not close it, but correct its text: it still describes a quiet fallback on small GPUs, which is gone |

#1030 has the label `priority:P0`, but its crash is fixed. What is left is [WLD-15](worlds.md#wld-15-reads-that-race-with-the-render-thread). #182 and
#184 have the label, too; they are documentation work, see [DOC-03](documentation.md#doc-03-readme-picture-and-compatibility-table). The open release blockers are #1012
([TST-08](tests-and-gates.md#tst-08-look-at-a-real-scan-before-a-release)) and #1016 ([TST-11](tests-and-gates.md#tst-11-release-candidate-check)).
