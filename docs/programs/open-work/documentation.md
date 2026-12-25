# Documentation

Pages that say something the code does not do. One PR per task; no engine code changes.

Read [the list of open work](README.md) first. `gs/` stands for `modules/gaussian_splatting/`. Paths and lines are from master `04db8f396e`; search for the symbol if a line has moved.

## DOC-01 Pages for users

P2, size S. Needs: nothing special. Issues: #1741, #1750, #1836, #1820, #1227, #1621, #1615, #788, #1424.

### The known-limitations page leaves out open defects that players can see on the default HLOD route

- **You notice:** A developer who reads the page before choosing GodotGS is not told that a far world can look dark, that the picture can change at rest, or that a fading world loses its shadow at about half opacity.
- **Where:** `docs/development/known-public-alpha-limitations.md:29`, `docs/development/known-public-alpha-limitations.md:97`
- **Today:** The page says at line 97 that it discloses everything real that is known. It has no mention of #1741, #1750, #1820 and #1227 (open, P1) or #1836 (open, no priority label).
- **Do:** For each of these five issues check that it is still true on master, and add a short entry with trigger, symptom and workaround. Add the open P0 and P1 bugs #1859 to #1862 only if their fixes are not merged by then. Leave out #1156 (fixed in the shader, only a picture test is missing) and #1310 (a mistake in the test).
- **Done when:** Each of #1741, #1750, #1836, #1820 and #1227 is in the Summary table or is named in the PR text with a reason for leaving it out; today none is.
- **Mind:** Fixes under way: PR #1895 (#1859), PR #1887 (#1860), PR #1894 (#1861) and PR #1888 (#1862).

### README and streaming guide still describe the old chunk route

- **You notice:** A developer reads that a world without a detail tree takes the older route, but such a world is not drawn at all if it comes from an old file.
- **Where:** `README.md:55`, `docs/features/streaming.md:76`, `tests/runtime/runtime_scenarios.json:99`, `docs/features/index.md:59`
- **Today:** README.md:55 says that streamed worlds without a tree take the older chunk route. docs/features/streaming.md:76 says that quality tiers override streaming budgets. docs/features/index.md:59 says that streamed worlds without a tree still use fixed-size chunks. A comment in runtime_scenarios.json calls one variant of the combined test scene chunk-streamed. Since PR #1875 none of this is true.
- **Do:** Correct the four places. Say what a user has to do with an old world: import the source again or bake a tree.
- **Done when:** No page says that the chunk route draws anything.

### The FAQ says splats do not cast shadows, but they do

- **You notice:** A user builds stand-in meshes for shadows that a check box would have given.
- **Where:** `docs/user/manual/faq.md:31`, `docs/development/known-public-alpha-limitations.md:356`, `docs/user/manual/lighting-behavior.md:16`
- **Today:** The FAQ says that splats do not cast shadows yet. The limitations page it links to says that they cast into directional, spot and omni lights once cast_shadow is turned on, and that it is off by default.
- **Do:** Say that splats can cast and receive shadows and that casting is off by default. Name both properties: rendering/cast_shadow on GaussianSplatNode3D and cast_shadow on GaussianSplatWorld3D. Add the same hint to the line about missing shadows in lighting-behavior.md.
- **Done when:** The FAQ no longer contains the words 'do not cast shadows' and names both properties.
- **Mind:** Open PR #1887 edits lighting-behavior.md at the same place.

### The manual says painterly draws brush strokes and that splat nodes always use the resident route

- **You notice:** A user turns on Painterly as the manual says and sees no change in the picture.
- **Where:** `docs/user/manual/concepts.md:24`, `docs/user/manual/concepts.md:28`, `docs/api/gaussian_splat_node3d.md:128`, `docs/api/gaussian_splat_renderer.md:721`, `gs/renderer/painterly_refusal.h:7`
- **Today:** Line 24 of the glossary says painterly draws brush strokes and how to enable it, while the code refuses it and changes nothing. Two API pages also describe it as working. Line 28 says splat nodes always use the resident route, but large-worlds.md says they share the HLOD route with worlds.
- **Do:** Rewrite line 24: painterly has no effect at the moment, with a link to the limitations page. Add one clear sentence to the painterly parts of the two API pages. Correct line 28: splat nodes and small worlds use the HLOD route by default.
- **Done when:** No page in docs/user or docs/api says that painterly changes the picture, and concepts.md names the HLOD route as the default for objects.
- **Mind:** Open PR #1888 edits another part of gaussian_splat_node3d.md. The two painterly paragraphs in the release acceptance bar need an owner decision (#1615); leave them out.

### The summary table still says a splat world and a splat object cannot share a scene

- **You notice:** A studio that reads only the table avoids putting a scanned level and splat props into one scene, although this works.
- **Where:** `docs/development/known-public-alpha-limitations.md:40`, `docs/development/known-public-alpha-limitations.md:513`
- **Today:** The entry at line 513 is now correct: only a world that is not on the HLOD route disappears next to splat objects. The row at line 40 still says without a condition that one of the two renders nothing.
- **Do:** Change the row at line 40 to say the same as the heading at line 513. Then ask the owner to close #1621, because both entries it names are corrected.
- **Done when:** The row at line 40 names the condition that the world is not on the HLOD route; today it has none.

### The README contradicts itself about which lights splats cast shadows into

- **You notice:** A developer cannot tell from the README whether a lamp will throw the shadow of a splat object.
- **Where:** `README.md:19`, `README.md:53`, `docs/architecture/lighting-system.md:108`, `docs/architecture/lighting-system.md:114`
- **Today:** Line 19 names only directional lights; line 53 names directional, spot and omni lights. The code also draws splats into the shadow of an omni light in cube mode, so line 53 is right. Omni lights in dual-paraboloid mode are the exception.
- **Do:** Change line 19 to directional, spot and omni lights. Leave lighting-system.md:114, which has the same mistake, to PR #1879.
- **Done when:** README lines 19 and 53 name the same light types.
- **Mind:** Open PR #1879 corrects lighting-system.md:114.

### The FAQ gives old benchmark numbers as if they were today's

- **You notice:** A reader expects 455 or 12 frames per second from the current version, although nobody has measured it.
- **Where:** `docs/user/manual/faq.md:27`, `docs/performance/index.md:3`, `README.md:64`
- **Today:** The FAQ gives both numbers without a date. The dashboard it links to says they are from 2026-07-19, before the renderer was rebuilt. The README already says so.
- **Do:** Use the wording of the README: historical, July 2026, before the rebuild, no numbers for the current route yet. Or remove the numbers and link the dashboard.
- **Done when:** The FAQ gives no frame rate without its date and the note that it is from before the rebuild.
- **Mind:** If numbers for the current route are published first, use those instead.

## DOC-02 Class reference

P2, size S. Needs: decision of the owner. Issues: #715, #1186, #1187.

### The class reference has broken links and a method that returns a type no script knows

- **You notice:** A developer sees get_tile_renderer() in the help and gets an object without any documentation; some links in the help do not work.
- **Where:** `gs/renderer/gaussian_splat_renderer_bindings.cpp:785`, `gs/doc_classes/GaussianSplatRenderer.xml:1044`, `gs/doc_classes/GaussianSplatRenderer.xml:48`, `gs/doc_classes/GaussianSplatHlodAutoTree.xml:21`, `tests/ci/check_doc_classes_complete.py:3`
- **Today:** python3 doc/tools/make_rst.py --dry-run modules/gaussian_splatting/doc_classes doc/classes prints 12 errors for files of this module: the unknown type TileRenderer, unknown references such as GaussianSplatNode.get_renderer, GaussianSplatWorld.save_to_file and Node.set_owner, and stray [] tags. TileRenderer is not registered in register_types.cpp. The guard checks only that each XML file exists, is well formed and has a short text.
- **Do:** Remove the script binding of get_tile_renderer (no GDScript or Python test uses it; the C++ calls stay) and its row in docs/api, or ask the owner if it must stay. Fix the other references. Let check_doc_classes_complete.py run make_rst.py and fail only on errors that name files of this module.
- **Done when:** make_rst.py --dry-run prints no ERROR line for a file in modules/gaussian_splatting/doc_classes (12 today), and the guard fails when one is added.

### The class reference still tells users to call update_animation() each frame for smooth playback, though nothing draws it

- **You notice:** A user reads the method text in the editor help, writes keyframes, and sees splats that do not move.
- **Where:** `gs/doc_classes/GaussianData.xml:194`, `gs/doc_classes/GaussianData.xml:213`, `docs/features/animation.md:67`
- **Today:** The methods are marked as deprecated with a note that no renderer reads them. The descriptions below still say that the state machine drives per-splat animation (line 194) and that calling it each frame gives smooth playback (line 213).
- **Do:** Rewrite both descriptions: the state machine only computes values for scripts, and nothing is drawn. Then ask the owner whether #1186 can be closed.
- **Done when:** No description in GaussianData.xml says that splats move on screen; today lines 194 and 213 do.
- **Mind:** Open PR #1888 edits another part of GaussianData.xml.

### Wrong values and promises in the class reference

- **You notice:** A developer reads a wrong default value or expects splats to glow.
- **Where:** `gs/doc_classes/GaussianSplatNode3D.xml:649`, `gs/doc_classes/GaussianSplatWorld3D.xml:308`, `docs/features/ply-loader.md:44`
- **Today:** Issue #1187 lists eight node properties with a wrong default. The texts of the property emission say that values above 1 glow brighter, but the colour of splats stops at 1.0. ply-loader.md:44 says that GaussianData.save_to_file() does not write f_rest_* columns, while docs/api/gaussian_data.md:255 and the code say that it does.
- **Do:** Correct the texts. Compare every default in the XML with the value a new node has.
- **Done when:** The defaults in the XML equal those of a new node, checked by a script or a test that already exists.

## DOC-03 README picture and compatibility table

P2, size S. Needs: real GPU, Windows, decision of the owner. Issues: #184, #182.

### The README shows no picture of the renderer

- **You notice:** A developer who opens the project page sees badges and text, but not one picture of a splat scene.
- **Where:** `README.md:1`, `docs/assets/images/screenshots/hero-bicycle-800.webp:1`, `docs/assets/images/screenshots/editor-overview-garden.webp:1`, `docs/assets/images/screenshots/runtime-overlay-bicycle.webp:1`
- **Today:** The guides for quick start, import, world bake, colour grading and the runtime overlay now have real pictures. The README has only badges. hero-bicycle-800.webp is in the repository, but no page shows it, and no page has a video.
- **Do:** Add three existing pictures with alt text and a caption to the README: hero-bicycle-800, editor-overview-garden and runtime-overlay-bicycle. Keep the credit that their CC BY licence asks for. Clips can follow later.
- **Done when:** README.md shows at least three real pictures with captions and credit (none today), and python3 scripts/check_docs_media_budget.py passes.

### The compatibility table is out of date and has no Linux GPU row

- **You notice:** A user cannot see which Windows version, Linux system or graphics driver was really tested.
- **Where:** `docs/reference/compatibility_sources.yaml:59`, `docs/reference/compatibility_sources.yaml:68`, `docs/reference/compatibility_sources.yaml:77`, `tests/ci/ci_reports.py:220`, `.github/workflows/baseline_qa.yml:920`
- **Today:** The Windows rows say that OS and driver versions are not known, and they point to a job that has moved away. The Linux row says there is no GPU. But the nightly GPU job already prints them: run 51696040481 of 2026-12-25 shows an RTX 3080, driver 595.112.07 and Ubuntu 24.04.5.
- **Do:** Write a Linux GPU row from that run or a newer one, mark the Windows rows as older evidence, and run scripts/update_compatibility_matrix.py. For Windows ask the owner for the OS and driver of a real test.
- **Done when:** The table has a Linux GPU row with OS, GPU, driver version and run link, no row names a job that is gone, and running the generator again changes nothing.
- **Mind:** Same table as the entry on GPU tests on Windows; do both in one PR.

### The docs say all GPU tests run on Windows, but they run on Linux

- **You notice:** A developer who ships on Windows believes that the Windows build is tested on a graphics card in CI, and it is not.
- **Where:** `docs/development/known-public-alpha-limitations.md:649`, `docs/reference/compatibility_sources.yaml:20`, `docs/reference/compatibility_sources.yaml:36`, `.github/workflows/baseline_qa.yml:664`, `.github/workflows/release_builds.yml:1227`
- **Today:** The limitations page says that every GPU lane is Windows, and the compatibility page describes a production gate on Windows. The GPU jobs run on a self-hosted Linux machine. The only Windows GPU job is a smoke test in release_builds.yml that is skipped unless a Windows GPU machine is registered.
- **Do:** Correct the limitations entry. Correct the Windows and Linux texts in compatibility_sources.yaml and run scripts/update_compatibility_matrix.py, because the matrix page is generated. Ask the owner whether the levels of Linux and Windows change; do not decide it in the PR.
- **Done when:** Neither page says that Linux has no GPU evidence or that a current Windows GPU lane exists; today both do.
- **Mind:** Same table as the entry on Windows and driver versions; do both in one PR.

## DOC-04 Architecture pages

P3, size S. Needs: nothing special. Issues: #530.

### The architecture pages never mention the HLOD route that draws splats by default

- **You notice:** Nobody playing notices this; a new contributor debugs the wrong part of the renderer.
- **Where:** `docs/architecture/render-pipeline.md:62`, `docs/architecture/culling-and-hierarchy.md:13`, `docs/architecture/overview.md:67`, `gs/renderer/render_pipeline_stages.cpp:1547`
- **Today:** The three pages do not contain the word HLOD. PR #1897 corrected the backend section of render-pipeline.md, but the page still starts with a choice between resident and streaming (its first figure and steps 1 to 3), and nothing starts the streaming route any more. culling-and-hierarchy.md says that both routes share a GPU cull, while the code labels the cull of the HLOD route as done on the CPU.
- **Do:** Describe the HLOD route in render-pipeline.md, mark the chunk-streaming route as no longer drawing, and link the section from the overview. In culling-and-hierarchy.md say that on the HLOD route the CPU chooses nodes and objects.
- **Done when:** All three pages name the HLOD route as the default, and none says that the chunk-streaming route draws; a search for hlod finds nothing in them today.

### The status table of the main design document still lists finished work as missing

- **You notice:** Nobody playing notices this; a contributor who trusts the table starts work that is already done.
- **Where:** `docs/architecture/adr-one-route-many-producers.md:325`, `docs/architecture/adr-one-route-many-producers.md:333`, `docs/architecture/adr-one-route-many-producers.md:337`, `docs/architecture/adr-one-route-many-producers.md:346`, `docs/reports/timestamp_monitor_investigation.md:3`
- **Today:** The rows for picking (GR-05), collision (GR-06), cast shadows (GR-09), combined frame times (GR-15) and timing of one frame (GR-18) say MISSING. The code has intersect_ray(), a collision node, shadow casters and a frame total from one frame, and GS-GAME-1 measures a combined frame. The timestamp report from April is still marked as open.
- **Do:** Go through GR-01 to GR-21, check each against the code and the last GS-COMBINED-1 run, and update the status and its evidence. Mark the timestamp report as superseded. Do not change decisions in the ADR.
- **Done when:** No row says MISSING for something that has a class, a test or a gate on master, and the sentence at line 325 is checked against the last run and is true or gone.
- **Mind:** Open PR #1879 changes which GS-COMBINED-1 checks are red; take the state after it.

### The architecture pages describe streaming behaviour the code does not have

- **You notice:** Players notice nothing; a developer who plans memory from these pages gets a wrong picture.
- **Where:** `docs/architecture/adr-hlod-streaming.md:708`, `docs/architecture/adr-hlod-streaming.md:815`, `docs/architecture/adr-hlod-streaming.md:1385`, `docs/architecture/adr-one-route-many-producers.md:1073`, `gs/lod/hlod_page_pool.h:50`
- **Today:** Two passages describe moving pages together step by step; no such code was found, and the page pool hands out scattered pages instead. One passage says the cost grows only with visited nodes, but the selection and the loading code also touch every node of the world in a frame. The one-route page names only three cases of a frame without the world, but its section 13 also records dark frames after a lowered budget (#1870).
- **Do:** Correct the four passages to what the code does, or mark them as not built.
- **Done when:** Each of the four passages matches the code or says that it is not built.

### A test-only detail selector is described as if it were the shipped one

- **You notice:** Nobody sees it in a game, but passing tests of this selector say nothing about the one the game uses.
- **Where:** `gs/lod/hlod_runtime_cut.h:3`, `gs/tests/test_gaussian_splat_hlod.h:26`, `docs/architecture/adr-v1-animation-collision-scope.md:33`, `docs/architecture/adr-v1-animation-collision-scope.md:159`, `gs/lod/hlod_runtime_selection.cpp:101`
- **Today:** hlod_runtime_cut.h is compiled only for tests and calls itself an internal CPU check, with a limit of 4096 nodes. The page on animation scope lists it as an engine path that refuses animated sources.
- **Do:** Say on that page that the file is a test-only reference, and point to lod/hlod_runtime_selection.cpp for the shipped selector. Say the same in a comment at the tests.
- **Done when:** Lines 33 and 159 of the page no longer present the file as part of the shipped renderer.
- **Mind:** Open draft PR #1774 edits hlod_runtime_cut.cpp and the same test file.

### The docs do not say how the pixel error setting measures distance

- **You notice:** A developer who tunes hlod_tau_px may see slightly less detail at the edge of a wide view than the setting suggests.
- **Where:** `gs/lod/hlod_runtime_selection.cpp:101`, `gs/doc_classes/GaussianSplatWorld3D.xml:313`, `docs/features/large-worlds.md:329`
- **Today:** refinement_error_pixels() uses the straight-line distance from the camera to the node and has no term for the viewing angle. Neither text for users mentions it. The visible effect was not measured.
- **Do:** Add one sentence to both texts.
- **Done when:** Both texts say that the error uses the straight-line distance, so it is an estimate towards the edges of the view.

## DOC-05 Damaged-file tests

P3, size S. Needs: nothing special. Issues: none.

**The page about damaged-file tests has old numbers and a wrong SPZ limit.**

- **You notice:** Nobody playing notices; a contributor reads that 60 tests exist when there are 89, and that SPZ files with colour degree 4 are refused.
- **Where:** `docs/architecture/g2-malformed-corpus.md:77`, `docs/architecture/g2-malformed-corpus.md:105`, `gs/io/spz_loader.cpp:112`
- **Today:** The page states 60 cases; its own counting command returns 89. It lists an SPZ degree above 3 as refused, while the loader refuses only degrees above 4. The counts per format in the list do not match its total either.
- **Do:** Remove the fixed numbers, keep the command, and change the SPZ limit to 4.
- **Done when:** The page contains no hand-written case counts and names a degree above 4 as refused.
