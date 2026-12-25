# Worlds, detail levels, streaming and memory

Large splat worlds on the one route (HLOD), the removal of the old chunk route, memory and threads.

Read [the list of open work](README.md) first. `gs/` stands for `modules/gaussian_splatting/`. Paths and lines are from master `b1b97fc8ce`; search for the symbol if a line has moved.

## WLD-01 Failed import can overwrite its source

P1, size S. Needs: nothing special. Issues: #1874.

**A script can save the empty world of a failed import over its own source file.**

- **You notice:** A developer can lose the source file of a world if a script saves the empty world that a failed import left behind.
- **Where:** `gs/io/gaussian_splat_world_io.cpp:2344`, `gs/core/gaussian_splat_world.cpp:698`, `gs/lod/hlod_world_route_check.cpp:35`, `gs/io/resource_importer_gsplatworld.cpp:1044`
- **Today:** Saving a scene, ResourceSaver, save_hlod_paged() and a plain save_to_file() refuse the empty world. After a script sets world.gaussian_data = GaussianData.new(), save_to_file() calls the saver directly and writes over the source, because save() does not check for the failed-import mark. CHANGELOG.md names this gap.
- **Do:** Refuse a world with the failed-import mark in ResourceFormatSaverGaussianSplatWorld::save(). Do not put the check in save_with_payload_mode(), because the importer uses that to write the empty world. The file is part of the cache key of the big test worlds, so land the fix together with another change that rebuilds them.
- **Done when:** A test that gives a failed-import world new empty data and calls save_to_file() on an existing file gets an error and finds the file unchanged byte for byte, while a normal world still saves; today the file is replaced.
- **Mind:** Open PR #1774 changes the same cache key; land this with it or after it.

## WLD-02 Detail flashes in motion

P1, size M. Needs: real GPU, real scan. Issues: #1750.

**Parts of a world switch detail in one frame when the detail budget is full.**

- **You notice:** While the camera moves through a large world, parts of the picture jump to another level of detail instead of fading.
- **Where:** `gs/lod/hlod_runtime_selection.cpp:827`, `gs/lod/hlod_runtime_selection.cpp:835`, `gs/lod/hlod_runtime_selection.cpp:1079`, `gs/lod/hlod_runtime_selection.cpp:1100`
- **Today:** Refinement stops at the first group that does not fit the budget. Fades get only the room that is left, and a change that finds none is switched at once and counted in fade_snapped. The issue reports 3 to 9 percent of the pixels changing in one frame (RTX 3090, 4K, December 2026); this was not measured again.
- **Do:** Try two ideas, neither is tested yet: start new refinements only below a lower mark, or keep a small share of the budget for fades. Compare both on the same camera path, for jumps and for the loss of detail.
- **Done when:** On the camera path of the issue with a full budget, fade_snapped stays at or near zero and no single frame changes as many pixels as today, with the numbers in the PR.

## WLD-03 Detail limit that follows a frame time

P1, size M. Needs: decision of the owner, real GPU, real scan. Issues: #1746, #1733.

**No setting keeps a dense world at a target frame time.**

- **You notice:** A dense world at 4K can run at about 25 to 33 frames per second, and no setting says how fast it should be.
- **Where:** `gs/renderer/resident_instance_contract_publisher.cpp:6979`, `gs/renderer/hlod_world_instances.h:405`, `gs/lod/hlod_runtime_selection.h:179`
- **Today:** The limit of drawn records follows the splat limit, the number of pixels and the memory budget, never the frame time. The issue reports for one world (RTX 3090, 4K, 2 GiB budget, one run per value) 30 to 40 ms without a cap, 17 to 22 ms at 3.3 million records and 11 to 13 ms at 2.2 million. How the picture looks at 2.2 million records was not checked.
- **Do:** The owner decides between a documented way (lower render resolution, which works since #1873, or a splat limit) and a new setting for a target frame time. Before that, take pictures at the lower limits, so that the cost in detail is known.
- **Done when:** The manual gives one tested way to reach 60 frames per second at 4K in the world of the issue, with frame times and pictures; today there is none.

## WLD-04 Levels freed behind a loading screen

P1, size M. Needs: nothing special. Issues: #1877, #1858, #1876.

**A splat world freed while the render loop is off keeps its GPU memory.**

- **You notice:** A loading screen that sets RenderingServer.render_loop_enabled = false and frees the old level loses that level's video memory for good, and may crash.
- **Where:** `gs/interfaces/render_thread_dispatcher.cpp:21`, `gs/renderer/gaussian_splat_renderer.cpp:1272`
- **Today:** Measured on master b1b97fc8ce plus the open fix PRs, with a software renderer and --render-thread separate, freeing a level behind render_loop_enabled = false three times: buffer memory went from 8.8 to 124, 240 and 356 MB for a world, and from 8.8 to 18, 26 and 35 MB for a splat object. PR #1880 fixed the same loss for a running render loop. The dispatcher refuses to send work while the loop is off, so the end of the renderer runs on the main thread, where the device refuses to free. The possible crash beside a frame that is still drawn is read in the code (#1877), not seen.
- **Do:** The render thread still empties its command queue while the loop is off; only the drawing stops. So the main thread may send and wait there, and only a worker thread, which cannot tell whether a render thread exists, must not. A version of this in the three checks of render_thread_dispatcher.cpp kept the memory constant on an older master (ff2278f3). Then go through the five leftovers in the text of #1877, one PR each.
- **Done when:** The memory rounds of test_splat_world_change.gd also run with the render loop switched off while the level is freed, and stay within the limit of 1 MB; today they grow by more than 100 MB per round.
- **Mind:** PR #1884 (#1876) works on the same part of the renderer.

## WLD-05 Tests and scenes written for the old route

P2, size M. Needs: real GPU. Issues: #1241, #786, #959, #523.

**The visual QA check has no streamed world that runs.**

- **You notice:** No player sees this directly; a streamed world that draws wrong can pass the visual QA check.
- **Where:** `tests/examples/godot/test_project/scripts/qa_test_runner.gd:52`, `tests/examples/godot/test_project/scenes/qa/qa_stream_eviction_churn.tscn:3`, `gs/tests/test_gpu_streaming.cpp:313`, `gs/tests/test_gaussian_streaming_lifecycle.cpp:322`
- **Today:** All four qa_stream scenes are in the quarantine list of the QA runner and never run. One of them (qa_stream_multi_asset) needs the old chunk route and cannot pass any more. Many C++ tests in the two streaming test files only test classes of the old route.
- **Do:** Replace the quarantined scenes with at least one scene that draws an imported paged world on the HLOD route. Delete the scene that needs the old route. Remove C++ tests of the old route together with the classes they test, and keep each test whose subject lives on.
- **Done when:** The quarantine list names no qa_stream scene, and one streamed scene runs in visual QA and fails when the world is not drawn; today none runs.
- **Mind:** Open PR #1886 changes the QA scoring and scene scripts; start after it.

## WLD-06 What a quality tier limits

P2, size M. Needs: decision of the owner. Issues: #1613, #1651, #1866, #1870, #1727.

### Finish the memory budget work of the HLOD route and close its issue

- **You notice:** Mostly nothing: the budget works, but it is not decided what a quality tier means for memory.
- **Where:** `gs/core/streaming_tier_cap_policy.h:55`, `docs/architecture/adr-one-route-many-producers.md:1151`, `docs/architecture/adr-one-route-many-producers.md:1394`, `docs/reference/hlod_refusal_owners.json:53`
- **Today:** Budget classes, the check when a world loads, and coarser detail instead of a dark picture are built. A changing resolution is done with #1873. Open are the tier question and the cases in #1866, #1870 and #1727, while several rows of the refusal table still name #1613 as owner.
- **Do:** Get the owner's answer on the tier. Give each row of the refusal table an open issue that really covers it. Then close #1613.
- **Done when:** No row of docs/reference/hlod_refusal_owners.json names #1613, and the issue is closed with links to what is left; today many rows name it.
- **Mind:** Open PR #1774 edits the same table.

### The inspector shows streaming limits as effective although nothing uses them any more

- **You notice:** A developer tunes memory, loads or the stream budget by the Effective values shown on a splat node, and nothing changes.
- **Where:** `gs/nodes/gaussian_splat_node_helpers.cpp:1620`, `gs/nodes/gaussian_splat_node_helpers.cpp:2209`, `gs/editor/gaussian_editor_services.cpp:204`, `gs/renderer/render_streaming_orchestrator.cpp:1112`, `gs/renderer/render_types/render_facade_state_types.h:307`
- **Today:** Target memory, unload factor, concurrent loads and stream budget are computed and shown but never passed to the renderer. Maximum memory and load ahead are passed on, but only to the old chunk-streaming system, which no frame enters any more since #1875. The inspector still shows all six as Effective values.
- **Do:** Remove the six streaming values from the effective config snapshot, the inspector text and the preset table, and update the tests that expect these keys (test_gaussian_splat_node.h, test_config_validation.h). Do it together with the removal of the old route's settings.
- **Done when:** Every value in the snapshot is read by code that still runs, or it is gone; a test finds no Effective GPU Memory, Load Ahead or Stream Budget line.

## WLD-07 Condition for deleting the old route

P2, size S. Needs: decision of the owner, real GPU. Issues: none.

**The condition for deleting the old chunk route is not recorded as met.**

- **You notice:** Nobody notices in a game; without it the old code cannot be deleted by the project's own plan.
- **Where:** `docs/architecture/adr-one-route-many-producers.md:694`, `docs/architecture/adr-one-route-many-producers.md:970`, `docs/architecture/adr-beyond-vram-worlds.md:1536`
- **Today:** The plan allows the deletion only after milestone M3, a comparison of the two routes. Recorded are three runs of the old route and one run of the HLOD route (2026-12-23), so there is no spread for the new route. The old route draws nothing since #1875, so it cannot be measured again on master.
- **Do:** Finish the HLOD side with more runs of the weekly flight and write the result into the plan. Or ask the owner to waive the rest in writing, because the old route can no longer be used anyway.
- **Done when:** The plan says that M3 is met, with the run numbers, or that the owner waived it, with a date; today it says neither.

## WLD-08 Second way of drawing worlds from memory

P2, size L. Needs: real GPU, decision of the owner. Issues: #1585.

### Worlds above 300,000 splats that are not imported get no detail levels

- **You notice:** A world built by a script stops the game for a moment when it is added, and a larger one disappears as soon as a splat object is visible.
- **Where:** `gs/lod/hlod_resident_auto_tree.h:37`, `gs/lod/hlod_resident_auto_tree.h:41`, `gs/nodes/gaussian_splat_world_3d.cpp:1205`, `gs/nodes/gaussian_splat_world_3d.cpp:1377`
- **Today:** The tree is built on the main thread when the world is added, with limits of 300,000 splats, 1 GiB and 5 seconds. Measured were 1.3 to 1.6 seconds for 250,000 to 300,000 splats in a development build. Larger worlds get no tree and are drawn directly from memory, only while no splat object is visible.
- **Do:** Build the tree on a worker thread and install it when it is ready. Then raise the limit as far as memory allows. Decide what is drawn until the tree is there.
- **Done when:** A test adds a world of 1 million splats from memory together with a splat object, no frame waits for the tree, and both are drawn at the end; today the world is missing.
- **Mind:** Open PR #1774 changes the same functions (it builds the tree again after an edit); start after it.

### A second way to draw worlds from memory still exists next to the HLOD route

- **You notice:** A world drawn this way vanishes when a splat object appears, and developers have two sets of rules to learn.
- **Where:** `gs/renderer/hlod_route_exit.h:11`, `gs/renderer/resident_instance_contract_publisher.cpp:592`, `gs/core/gs_project_settings.h:420`, `docs/architecture/adr-one-route-many-producers.md:968`
- **Today:** The direct path is still used by a world without a tree while no splat object is visible, by a renderer that a script fills itself, and when hlod_runtime_cut_enabled is off. Worlds in memory above 300,000 splats without a tree depend on it. The plan deletes it before the old chunk route.
- **Do:** First give large worlds in memory a tree (#1585). Then remove the direct path and its setting, and turn each case that is left into a refusal with a clear message.
- **Done when:** The counter resident_direct_entries and the setting hlod_runtime_cut_enabled are gone, and a test draws a world from memory above 300,000 splats on the HLOD route; today that world uses the direct path.
- **Mind:** Open PR #1774 edits the code for automatic trees.

## WLD-09 Cases the remaining route refuses

P2, size M. Needs: real GPU, decision of the owner. Issues: #788, #1585, #1549.

### Four kinds of worlds still do not take the HLOD route

- **You notice:** Such a world disappears as soon as a splat object is visible, and one with uneven scale is drawn in the wrong shape and place when alone.
- **Where:** `gs/lod/hlod_world_route_check.cpp:53`, `gs/lod/hlod_world_route_check.h:17`, `gs/renderer/hlod_objects_only.h:58`, `docs/development/known-public-alpha-limitations.md:513`
- **Today:** Left are worlds with animation data, worlds with PLY meaning data and no tree, worlds in memory above 300,000 splats without a tree, and nodes with uneven scale, shear or mirroring. A node with uneven scale is drawn as if it had no transform while it is alone. The node, the log and the export warn about these cases.
- **Do:** Handle them one by one: size with #1585, uneven scale by baking the transform into the world or by a refusal in every case, the other two by an owner decision. Never draw a world in the wrong shape.
- **Done when:** For each of the four cases a test shows the world drawn correctly next to a splat object, or the same named refusal with and without one; today the result depends on the object.

### Refusals still name the old route's removal or a closed issue as their owner

- **You notice:** A developer whose world is refused gets a message, but nobody is named who will ever change that case.
- **Where:** `docs/reference/hlod_refusal_owners.json:20`, `docs/reference/hlod_refusal_owners.json:21`, `docs/reference/hlod_refusal_owners.json:25`, `gs/lod/hlod_world_route_check.cpp:53`, `docs/architecture/adr-one-route-many-producers.md:878`
- **Today:** Three rows name the removal of the old route as owner, and one names #1549, which is closed. The plan still says that streamed worlds without a tree stay on the chunk route; since #1875 they are not drawn.
- **Do:** The owner decides for each case whether the refusal is final or will be lifted. Final refusals are marked as such; the others get an open issue. Correct the row of the plan.
- **Done when:** No row of the table names the removal of the old route or a closed issue, and each refusal message says what to do; today four rows do.
- **Mind:** Open PR #1774 edits the same table.

## WLD-10 Delete the old chunk route

P2, size L. Needs: decision of the owner, real GPU. Issues: #1351, #1053, #1503, #1651, #1621, #1352, #1467, #1509, #1300, #1367, #1366, #1613, #320.

### The code of the old chunk route is still in the engine

- **You notice:** Players notice nothing; developers and agents read and build thousands of lines that no frame uses.
- **Where:** `gs/core/gaussian_streaming.cpp:1`, `gs/renderer/render_streaming_orchestrator.cpp:1099`, `gs/register_types.cpp:109`, `gs/core/gaussian_splat_world_submission_contract.h:35`, `gs/renderer/gaussian_splat_renderer.h:2510`
- **Today:** No frame starts the route since #1875; only a test hook still creates the streaming system. gaussian_streaming.cpp alone has over 5,500 lines. The shared chunk constants already have their own header, core/gs_chunk_constants.h.
- **Do:** Delete it in several PRs: first the entry points and the test hook, then the streaming classes, then the leftover fields. Keep what others use: the page codec and page source, the read service, the atlas allocator and the memory ledger. The plan wants milestone M3 and the removal of the direct path first.
- **Done when:** The class GaussianStreamingSystem no longer exists in the module, and the build and the required GPU tests pass; today it is still registered.
- **Mind:** Open PR #1884 edits gaussian_splat_renderer.h.

### 42 settings and many monitors of the old route have no effect

- **You notice:** A developer finds settings that do nothing and performance monitors that always read zero.
- **Where:** `gs/core/gs_retired_settings.h:36`, `gs/core/gaussian_splat_manager.cpp:1024`, `gs/core/performance_monitors.cpp:309`, `gs/nodes/gaussian_splat_world_3d.cpp:317`, `docs/features/streaming.md:1`
- **Today:** The settings are still registered; one warning at startup lists those a project changed. The streaming, chunk, lod and vram monitors read zero, except the vram_device ones, which still work, and two lod ones that read 1. The property rendering/async_upload_enabled of the world node has no effect either.
- **Do:** Remove the settings, monitors and the property together with the old code. Keep the startup warning for one release. Update the settings reference and the public API baseline in the same PR.
- **Done when:** None of the 42 settings is registered and no monitor of the old route is listed, while an old project that sets one still opens with one warning; today all are registered.

### Documents still describe the old chunk route as the way worlds are drawn

- **You notice:** A developer or agent who reads these pages learns a system that no longer draws anything.
- **Where:** `gs/ARCHITECTURE.md:18`, `gs/MEMORY_SUBSYSTEM.md:17`, `docs/features/streaming.md:1`, `docs/architecture/adr-one-route-many-producers.md:878`
- **Today:** docs/features/streaming.md starts with a warning that the route draws nothing, but the rest of the page still describes it. ARCHITECTURE.md and MEMORY_SUBSYSTEM.md describe the streaming system without such a note. Several issues about the old route are still open, for example #1351, #1053 and #1503.
- **Do:** Do this last, after the code is deleted. Rewrite the two overview files for the HLOD route and remove or redirect the streaming page. Check each open issue about the old route and close those that ended with it.
- **Done when:** A search for GaussianStreamingSystem in docs/features and in the two overview files finds nothing, and no open issue is only about the old route; today both searches have hits.

### One failed start of the old compressed page reader stops it until the world is loaded again

- **You notice:** Hardly noticed now: no route draws from this reader any more; a tool that reads an old file through it can fail after one short file error.
- **Where:** `gs/core/streaming_gsq_chunk_payload_source.cpp:87`, `gs/core/streaming_gsq_chunk_payload_source.cpp:102`, `gs/io/gs_auto_tree_source.cpp:104`
- **Today:** After any error at the start, service_failed is set and every later call returns false. One message with the file path is printed, but it leaves out the cause. The class is still used to load old compressed files and by the offline tree builder; it is unclear whether either needs a second try.
- **Do:** Add the cause to the message. Decide about a second try when the old route is deleted and it is clear who still uses the class.
- **Done when:** A test whose first open fails finds the cause in the message, and a later call works or the class is gone; today the cause is missing and every later call fails.

## WLD-11 Brightness of merged detail levels

P2, size M. Needs: real GPU, real scan. Issues: #1741, #1450, #1737, #1883.

**The new brightness rule for distant detail levels was not checked on a real world.**

- **You notice:** Distant parts of a world should no longer look too dark or thin, but nobody has compared this on a real scan since the change.
- **Where:** `gs/core/gaussian_splat_hlod_merge.h:108`, `gs/lod/hlod_runtime_selection.h:104`, `docs/architecture/adr-hlod-streaming.md:528`, `CHANGELOG.md:144`, `gs/io/resource_importer_gsplatworld.h:52`
- **Today:** The new merge rule is in, and importer version 9 builds every world again with it. The limit for the smallest useful splat (1.5 pixels) was chosen with the old rule, and its comment asks to measure it again. No such measurement on a real world was found.
- **Do:** Import the real world of the issue again and compare near, middle and far views with the full data. Measure the 1.5 pixel limit again in the same session, together with #1450.
- **Done when:** The issue holds pictures and numbers of the real world with the new rule, and the 1.5 pixel limit is confirmed or changed; today neither exists.

## WLD-12 Parts of a world that cannot be read

P2, size M. Needs: nothing special. Issues: #1493.

### One part of a world that cannot be loaded keeps other parts coarse

- **You notice:** With a still camera, a region can stay blurry because a different region cannot be loaded.
- **Where:** `gs/lod/hlod_runtime_selection.cpp:558`, `gs/lod/hlod_runtime_selection.cpp:586`, `gs/lod/hlod_runtime_selection.cpp:603`, `gs/lod/hlod_runtime_selection.cpp:622`, `gs/lod/hlod_node_residency.h:429`
- **Today:** For a still camera the refinement steps are used in order, and one flag covers them all. After the first missing part no later step counts as ready, and refinement ends there. This was read in the code; how often it happens in a game was not measured.
- **Do:** Leave out steps whose data failed for good, which the residency code already knows, and go on with the others. Keep the order for data that is still loading, so that the picture stays calm.
- **Done when:** A test in which one part fails for good and the others load reaches full detail in the others; today everything after the failed part stays coarse.

### A short read error can keep a part of the world coarse until it is loaded again

- **You notice:** After a short break of a network or external drive, parts of a world can stay blurry for the rest of the session.
- **Where:** `gs/lod/hlod_node_residency.h:65`, `gs/lod/hlod_node_residency.h:110`, `gs/lod/hlod_node_residency.h:116`, `gs/lod/hlod_node_residency.h:429`
- **Today:** Only four error codes count as temporary. Any other read error is final after 3 failures, with waits of a few frames between them, so well under a second at 60 frames per second plus the time of the reads. This was read in the code, not provoked with a real drive.
- **Do:** Try read errors again at slow, growing intervals. Keep damaged data final. #1493 covers neighbouring cases.
- **Done when:** A test in which reads fail for a few seconds and then work loads the part; today it stays failed.

## WLD-13 Lowering the memory budget

P2, size M. Needs: real GPU. Issues: #1740, #1727, #1870.

**Lowering the memory budget in a running game can show dark frames or less detail.**

- **You notice:** When a game lowers the splat memory budget shortly after its view became smaller, the world can be missing for up to two frames.
- **Where:** `gs/tests/test_hlod_streamed_promises.cpp:1957`, `gs/tests/test_hlod_streamed_promises.cpp:674`, `gs/renderer/resident_instance_contract_publisher.cpp:3624`, `gs/renderer/resident_instance_contract_publisher.cpp:2254`
- **Today:** GPU tests lower the budget in small steps and fail on a dark frame, but one of them allows two dark frames as a known gap (#1870, measured at 360 MiB). The record storage never shrinks, so a lowered budget can show less detail than a fresh start (#1727, #1740). An earlier dark picture at 62 MiB was seen with a software renderer only and not repeated on a graphics card.
- **Do:** Make room before the smaller budget takes effect: rebuild the grid or the record storage smaller first, or refuse the value until that is done. Then remove the allowance from the test.
- **Done when:** The test for a lowered budget after a smaller view passes with zero dark frames allowed; today it allows two.

## WLD-14 Second copy of every splat on the GPU

P2, size M. Needs: real GPU. Issues: #1550.

**Splats set from memory are uploaded a second time into a buffer nobody reads.**

- **You notice:** Worlds and splat data set from memory use more graphics memory than they need, 176 bytes per splat (about 880 MB for 5 million splats, computed and not measured).
- **Where:** `gs/renderer/render_data_orchestrator.cpp:160`, `gs/core/gaussian_splat_manager.cpp:732`, `gs/core/gaussian_splat_manager.cpp:824`
- **Today:** Setting splat data on a renderer calls register_gaussian_buffer(), which uploads a full copy. The function that would hand it out, get_gpu_buffer(), has no caller in the module. Imported paged worlds and splat objects are not affected.
- **Do:** Stop uploading the copy. Remove register_gaussian_buffer() and get_gpu_buffer(), and keep bookkeeping that something still reads.
- **Done when:** A GPU test that sets splat data on a renderer finds no splat buffer owned by the manager; today it finds one of count times 176 bytes.
- **Mind:** Open PR #1884 edits render_data_orchestrator.cpp; start after it.

## WLD-15 Reads that race with the render thread

P2, size S. Needs: real GPU. Issues: #1030, #1877.

### Reading statistics waits for the frame, and other threads are not protected

- **You notice:** With a separate render thread, a game that reads splat statistics in every frame can lose time, and reading them from a script thread is not safe.
- **Where:** `gs/renderer/render_diagnostics_orchestrator.cpp:2766`, `gs/core/performance_monitors.cpp:38`, `gs/core/gaussian_splat_scene_director.cpp:498`, `docs/development/known-public-alpha-limitations.md:440`
- **Today:** Queries on the main thread now wait until the running frame is done. On any other thread that wait returns at once, so a script thread reads while the frame writes. The performance monitors read two texts before they wait, and the cost of the wait was not measured.
- **Do:** Let the render thread publish a finished copy of the statistics once per frame, and let every query read that copy. Then nobody has to wait, and all threads are safe.
- **Done when:** A test that holds a frame and reads the statistics from the main thread and from a second thread gets the values of the last finished frame at once; today the main thread waits and the second thread reads live data.

### Adding a world reads the renderer's state without waiting for the running frame

- **You notice:** No fault was seen; with a separate render thread, adding a world while another is drawn could read half-changed state.
- **Where:** `gs/core/gaussian_splat_scene_director.cpp:3362`, `gs/core/gaussian_splat_scene_director.cpp:3447`, `gs/renderer/render_data_orchestrator.cpp:445`
- **Today:** submit_world_submission() copies the state of the renderer to be able to go back, before it waits for the render thread. The copy contains texts and shared references that a frame can change. Read in the code, not provoked.
- **Do:** Take the copy on the render thread as part of the change itself, as #1880 does for the rest. If it stays where it is, wait for the frame before world_mutex is taken, never while it is held.
- **Done when:** A test that holds a frame while a second world is added shows that the copy is taken only after the frame has ended; today it is taken during the frame.

## WLD-16 Collision from the editor

P2, size L. Needs: real scan. Issues: #1193, #1827, #1853.

**Collision for splat worlds can only be baked from a script and is not tested on real scans.**

- **You notice:** A developer who imports a scanned level has to write a script before a character can walk on it.
- **Where:** `gs/core/gaussian_splat_collision_baker.cpp:202`, `docs/features/collision.md:14`, `docs/architecture/adr-collision-proxies.md:71`, `gs/nodes/gaussian_splat_collision_3d.h:21`
- **Today:** GaussianSplatCollisionBaker.bake_world() works from a script, and GaussianSplatCollision3D loads the tiles around characters. The manual says that there is no import option and no editor button. The design document says that bake time and size were not measured on real captures.
- **Do:** First add a button to the world node that bakes collision and adds the collision node. Then add the import option for objects, off by default, and the export check. Measure time, size and walking on one real scan.
- **Done when:** A user bakes collision for an imported world in the editor without a script, a character walks on it, and the design document has numbers from one real scan; today only a script can do it.

## WLD-17 Moving a node to another World3D

P2, size M. Needs: real GPU. Issues: #863, #870.

**Splat nodes are lost when they move to another World3D.**

- **You notice:** A splat object moved into a SubViewport with its own World3D disappears, and a splat world is left behind when its viewport gets another World3D.
- **Where:** `gs/nodes/gaussian_splat_node_helpers.cpp:2016`, `gs/nodes/gaussian_splat_node_3d.cpp:536`, `gs/nodes/gaussian_splat_node_3d.cpp:540`, `gs/nodes/gaussian_splat_world_3d.cpp:878`
- **Today:** The object node gets a renderer only when it has none, so it keeps the one of the old World3D; #870 measured on an RTX 3090 that a moved object was in neither view for 40 frames. The world node takes the new renderer when it enters the tree again. It does not react when the World3D changes while it stays in the tree (#863).
- **Do:** Object: remember which World3D the renderer belongs to and get a new one when that changed. World: handle the enter-world and exit-world notifications by taking the world out and adding it again.
- **Done when:** Render tests show an object moved into a SubViewport with its own World3D, and a splat world whose SubViewport switches own_world_3d while running, in the new view and not in the old one; today neither is in the new view.
- **Mind:** Open PR #1774 edits gaussian_splat_world_3d.cpp; the object part can start now.

## WLD-18 Per-frame work that grows with the world

P3, size M. Needs: nothing special. Issues: none.

**Some work per frame grows with the size of the world, not with what is visible.**

- **You notice:** In very large worlds the processor spends time in every frame on parts nobody sees, about 1 ms at 10,000 tree nodes in a timing on a processor alone, not on a player's machine.
- **Where:** `gs/lod/hlod_runtime_selection.cpp:185`, `gs/lod/hlod_node_residency.cpp:877`, `gs/lod/hlod_node_residency.cpp:1063`, `gs/lod/hlod_node_residency.cpp:1407`, `gs/renderer/hlod_node_streamer.cpp:2590`
- **Today:** The selection clears one entry per tree node each time. The residency code computes a check value over its state twice per request, and its statistics loop over all nodes.
- **Do:** Measure first in a real large world. Then keep running totals and clear only the entries that were used. PR #1879 adds a rule to AGENTS.md: no new work on scale while a P0 bug or a release blocker is open.
- **Done when:** A processor test shows that selection plus request takes about the same time when the number of nodes grows tenfold and the visible part stays the same; today it grows.

## WLD-19 Extra graphics devices

P3, size S. Needs: real GPU. Issues: #1146.

**Two extra graphics devices are created even in projects without splats.**

- **You notice:** Every project started with this engine pays start time and memory for two devices it may never use; how much was not measured.
- **Where:** `gs/core/gaussian_splat_manager.cpp:267`, `gs/core/gaussian_splat_manager.cpp:271`, `gs/core/gaussian_splat_manager.cpp:1294`, `gs/core/gaussian_splat_manager.cpp:1317`
- **Today:** The manager asks for a primary and a shared device of its own as soon as there is a RenderingServer. The function for the primary device returns the main device anyway, and the shared one is used only when a setting is on.
- **Do:** Create each device on first use, and only where the setting needs it.
- **Done when:** A project without splats starts and the manager reports no device of its own; today it asks for two on a machine with a graphics card.

## WLD-20 Shader cache without a checksum

P3, size S. Needs: nothing special. Issues: none.

**A damaged shader cache file can be used, and a compiler update does not renew the cache.**

- **You notice:** After a disk error or an update of the shader compiler, splats could look wrong until the shader cache is deleted by hand.
- **Where:** `gs/renderer/spirv_disk_cache.cpp:222`, `gs/renderer/spirv_disk_cache.cpp:252`, `gs/renderer/spirv_disk_cache.cpp:270`, `gs/renderer/shader_compilation_helper.cpp:228`
- **Today:** Loading checks only the length of the file. If the device rejects the shader, the file is dropped and the shader is compiled again, so only damage that the device accepts stays. The key covers source, options, device and a version raised by hand, but not the version of the shader compiler.
- **Do:** Write a small header with length and hash, and treat a mismatch as not cached. Add the compiler version to the key.
- **Done when:** A test changes one byte in a cached file and the cache reports a miss; today it returns the damaged data.
