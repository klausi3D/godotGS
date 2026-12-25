# Nodes, files and editor

What a developer meets in the inspector, in scripts and when saving or importing.

Read [the list of open work](README.md) first. `gs/` stands for `modules/gaussian_splatting/`. Paths and lines are from master `04db8f396e`; search for the symbol if a line has moved.

## NOD-01 Edit file applied to the wrong scene

P1, size M. Needs: decision of the owner. Issues: #773.

**A saved splat edit file can be applied to the wrong scene when both have the same number of splats.**

- **You notice:** A developer who saves only the changes of a splat edit can load them onto another scene of the same size and silently spoil it.
- **Where:** `gs/persistence/incremental_saver.cpp:1016`, `gs/persistence/incremental_saver.cpp:1053`, `gs/persistence/incremental_saver.cpp:1101`, `gs/persistence/incremental_saver.cpp:856`, `gs/persistence/incremental_saver.h:46`
- **Today:** load_and_apply_changes() compares only the splat count with the target; the file header holds times and a count, but no fingerprint of the content. A change whose flag is set but whose value is missing gets a default value instead of an error. Only scripts that use GaussianIncrementalSaver are affected.
- **Do:** Write a hash of the baseline splats into the header, raise INCREMENTAL_VERSION once, and compare the hash before anything is changed; in the same step reject a change whose flag has no value. The owner decides whether old files without a hash are refused or loaded with a warning. This changes a file format, so write a short design note first.
- **Done when:** A test saves changes against scene A and loads them onto scene B with the same count: it returns ERR_INVALID_DATA and B is unchanged; today it returns OK.

## NOD-02 Metadata of a world file

P2, size S. Needs: nothing special. Issues: none.

**One NaN or infinite number in a world's metadata loses all of the metadata on the next load.**

- **You notice:** A developer's own data stored with a world comes back empty, no error names the file, and the next save makes the loss permanent.
- **Where:** `gs/io/gaussian_splat_world_io.cpp:297`, `gs/io/gaussian_splat_world_io.cpp:847`, `gs/io/gaussian_splat_world_io.cpp:1741`, `gs/io/gaussian_splat_world_io.cpp:2227`
- **Today:** The writer for worlds without a detail tree stores JSON::stringify() output unchecked; a comment in the file says that output can contain nan or inf, which the parser refuses. The two loaders for such files then continue with empty metadata. The writers for worlds with a detail tree and for version 4 packages already refuse such data.
- **Do:** In the plain writer, run _decode_v2_metadata_json() on the bytes and refuse the save with a message that names the cause. In the two loaders, print an error that names the file when stored metadata cannot be read, and still load the splats.
- **Done when:** A test that saves a world without a detail tree and with a NaN in its metadata gets an error; today the save succeeds and the file loads with empty metadata.

## NOD-03 Safe saves

P2, size S. Needs: Windows. Issues: #1257.

### Saved splat files are not flushed to disk before the old file is replaced

- **You notice:** After a power cut right after a save, a developer can find an empty or damaged file where the old good file was.
- **Where:** `gs/io/gs_atomic_file_writer.h:96`, `gs/io/gs_atomic_file_writer.h:36`, `gs/io/gs_atomic_file_transaction.cpp:83`, `gs/persistence/incremental_saver.cpp:888`
- **Today:** gs_atomic_file_write() calls flush(), closes the temporary file and renames it; its header comment says that a real disk sync is missing. GSAtomicFileTransaction in the same folder already syncs the file, and the folder on Linux. A crash of the program alone should be harmless, because the old file stays until the rename.
- **Do:** After the temporary file is closed and before the rename, open it again with the native API and sync it, reusing the calls from gs_atomic_file_transaction.cpp; on Linux and macOS sync the folder after the rename. If the sync fails, remove the temporary file and return the error.
- **Done when:** A test with a hook that makes the sync step fail shows that the old file is untouched and an error is returned; today there is no sync step.

### Exporting to PLY empties the old file before the new one is written

- **You notice:** If the disk is full or the editor crashes during save_to_file(), the previous PLY, perhaps the original scan, is gone.
- **Where:** `gs/core/gaussian_data_io.cpp:378`, `gs/core/gaussian_data_io.cpp:448`, `gs/core/gaussian_splat_asset.cpp:129`
- **Today:** GaussianData::save_to_file() opens the target with FileAccess::WRITE, which empties it, and then writes the splats. Scripts can call it on GaussianData and GaussianSplatAsset. The world, scene and edit file savers write a temporary file and rename it.
- **Do:** Move the writing code into a gs_atomic_file_write() call and keep the existing error checks inside it.
- **Done when:** A test that makes the write fail part way shows that the old PLY still has its old bytes; today it is cut short.

## NOD-04 Quality values that are changed silently

P2, size S. Needs: nothing special. Issues: none.

### lod_bias and max_splat_count set from a script are silently undone unless the preset is Custom

- **You notice:** A script sets node.max_splat_count on a normal node, reads it back and gets the old value, with no warning.
- **Where:** `gs/nodes/gaussian_splat_node_3d.cpp:1244`, `gs/nodes/gaussian_splat_node_3d.cpp:1258`, `gs/nodes/gaussian_splat_node_helpers.cpp:1464`, `gs/doc_classes/GaussianSplatNode3D.xml:654`, `docs/api/gaussian_splat_node3d.md:120`
- **Today:** Both setters store the value and then call _update_quality_settings(), which overwrites both fields from the active preset; Balanced is the default. The inspector hides both properties outside Custom, and the manual says to switch to Custom first. The class docs and the API page do not say it.
- **Do:** Print one warning that names the active preset when a setter call is ignored, and state the rule in the class docs and on the API page. Do not switch to Custom automatically: that would change saved scenes that carry stale values.
- **Done when:** A test sets max_splat_count on a node with the default preset and gets either the value back or a warning; today it gets neither.
- **Mind:** PR #1888 also edits the class docs and the API page of the node.

### A project quality tier overwrites the splat limit you typed, and saving the scene makes it permanent

- **You notice:** A developer tries the low tier, switches back, and the node's max_splat_count stays at the low value.
- **Where:** `gs/nodes/gaussian_splat_node_helpers.cpp:1603`, `gs/nodes/gaussian_splat_node_helpers.cpp:1671`
- **Today:** update_quality_settings() writes the value capped by the tier back into owner.max_splat_count, which is the property the scene saves. With the Custom preset the next update starts from that lower value. It needs the Custom preset and a project tier other than custom, which is the default tier.
- **Do:** Keep the typed value in max_splat_count and hold the capped value in a separate field that is used for the renderer and the effective values display.
- **Done when:** A test with the Custom preset sets 1000000, switches the tier to low, updates, switches back to custom and still reads 1000000; today it reads the capped value.

## NOD-05 lod_bias is documented backwards

P2, size S. Needs: nothing special. Issues: none.

**lod_bias is documented the wrong way round.**

- **You notice:** A developer who raises lod_bias to get more detail, as the docs say, gets a coarser world, and things vanish earlier.
- **Where:** `gs/doc_classes/GaussianSplatNode3D.xml:114`, `gs/doc_classes/GaussianSplatWorld3D.xml:186`, `docs/api/gaussian_splat_renderer.md:142`, `gs/renderer/resident_instance_contract_publisher.cpp:7289`, `gs/lod/hierarchical_splat_structure.cpp:503`
- **Today:** The class docs of the node, the world node and the renderer and the API page of the renderer say that higher values keep more splats. In the code the allowed pixel error is multiplied by lod_bias, and the draw distance of the culler is divided by it; the Performance preset uses 2.0 and the Quality preset 0.75. Only the octree query on the CPU treats a higher value as more detail.
- **Do:** Correct all these pages to: higher is coarser and faster, lower is finer and slower. In a commit of its own, give the octree query the same direction or drop the factor there; that can change which splats are drawn on the CPU culling path.
- **Done when:** All pages state the direction the code has, and a test shows that raising lod_bias never selects a finer set in the octree query; today it does.
- **Mind:** PR #1888 also edits GaussianSplatNode3D.xml.

## NOD-06 Debug overlays switch on for the whole project

P2, size S. Needs: nothing special. Issues: none.

**Turning on a debug overlay for one splat node turns it on for the whole project.**

- **You notice:** A heatmap or HUD switched on for one node in the editor is saved in project.godot and becomes the start value of every new splat node, also in the exported game.
- **Where:** `gs/core/gaussian_splat_settings_manager.cpp:20`, `gs/nodes/gaussian_splat_node_helpers.cpp:1303`, `gs/nodes/gaussian_splat_node_3d.cpp:387`
- **Today:** The four overlay setters call _persist_if_editor(), which sets the project setting and saves project.godot. The node constructor reads the same settings as its start values, with no check for a release build. Loading a scene that has the property set calls the setter as well.
- **Do:** Remove the write to project settings from the four node setters; the scene already stores the property. Keep the project settings as a default that only the Project Settings window changes, and ignore them in release builds.
- **Done when:** A test in editor mode sets the heatmap on one node; the project setting stays unchanged and a new node starts with the heatmap off; today both change.

## NOD-07 Failed merge hides the children

P2, size S. Needs: nothing special. Issues: none.

**GaussianSplatContainer hides its children even when the merge failed.**

- **You notice:** With hide_children_after_merge on, a failed merge makes the splats disappear and nothing replaces them.
- **Where:** `gs/nodes/gaussian_splat_container.cpp:70`, `gs/nodes/gaussian_splat_container.cpp:142`, `gs/nodes/gaussian_splat_container.cpp:157`, `gs/nodes/gaussian_splat_container.cpp:167`
- **Today:** _merge_children_internal() returns nothing; on failure it clears the result and shows the children, and merge_children() then hides them. A missing target node or a failed apply_to_node() does not stop this either. Clearing also shows children that the author had hidden; the option is off by default.
- **Do:** Return an Error from the internal merge and hide the children only after the merge and any apply step worked. Remember each child's earlier visibility and restore it.
- **Done when:** A test with the option on and no mergeable child keeps the children visible, and a child that was hidden before stays hidden after clear_merged_data(); today both fail.
- **Mind:** #1804 (the container also merges nodes that are about to be freed) is in the same file and can go into the same PR.

## NOD-08 Small node API fixes

P2, size S. Needs: nothing special. Issues: none.

### A node filled with set_splat_data() cannot be emptied

- **You notice:** node.splat_asset = null does nothing while script-made splats are shown; a script has to hide or free the node.
- **Where:** `gs/nodes/gaussian_splat_node_3d.cpp:857`, `gs/nodes/gaussian_splat_node_3d.cpp:1016`, `gs/nodes/gaussian_splat_node_3d.cpp:1060`
- **Today:** set_splat_data() clears splat_asset and keeps the splats in renderer_data. set_splat_asset() returns at once when the new asset equals the current one, so null equals null and the splats stay. set_splat_data() refuses an empty array, and the node has no method that clears its content.
- **Do:** In set_splat_asset(), do not return early when the new asset is null and the node holds script data; run the normal clear path. Document that null removes the content.
- **Done when:** A test calls set_splat_data(), then set_splat_asset(null), and get_total_splat_count() returns 0; today it returns the old count.

### The node warns that render distance 0 hides splats, but 0 means no limit

- **You notice:** A developer who picks the documented unlimited value sees a false warning in the scene tree.
- **Where:** `gs/nodes/gaussian_splat_node_3d.cpp:2060`, `gs/nodes/gaussian_splat_node_3d.cpp:2356`, `gs/doc_classes/GaussianSplatNode3D.xml:657`
- **Today:** get_configuration_warnings() adds "Max render distance is 0. Splats will not be visible." The visibility test applies the limit only when the value is above 0. The class docs say that 0 means no limit.
- **Do:** Remove the warning.
- **Done when:** A test with max_render_distance 0 finds no such warning; today it finds one.

### Docs promise a signal and a preset effect that do not happen

- **You notice:** A script that assigns splat_asset and waits for asset_loaded waits forever.
- **Where:** `gs/nodes/gaussian_splat_node_3d.cpp:894`, `gs/nodes/gaussian_splat_node_3d.cpp:2200`, `gs/doc_classes/GaussianSplatNode3D.xml:757`, `gs/doc_classes/GaussianSplatNode3D.xml:101`, `docs/api/gaussian_splat_node3d.md:570`
- **Today:** asset_loaded and asset_loading_failed are emitted only in _load_asset(), whose only caller is reload_asset(). Assigning an asset or loading a scene emits neither, while the class docs say the signal comes when the asset is loaded and ready. set_quality_preset() is documented to set the maximum render distance, but no preset contains that value.
- **Do:** State in the class docs and on the API page that both signals belong to reload_asset() only, and that an assigned asset can be used at once. Remove the render distance from the preset description.
- **Done when:** The three descriptions match the code, and a test confirms that assigning an asset emits no asset_loaded.
- **Mind:** PR #1888 edits this XML file and the API page.

## NOD-09 Node statistics

P2, size S. Needs: nothing special. Issues: #1313.

**Visible splats and GPU memory of a splat node are not what the docs say.**

- **You notice:** With two splat objects in a scene, a small one that is not on screen can report itself as fully visible, and its GPU memory number is a CPU size.
- **Where:** `gs/nodes/gaussian_splat_node_3d.cpp:1814`, `gs/nodes/gaussian_splat_node_helpers.cpp:641`, `gs/doc_classes/GaussianSplatNode3D.xml:426`, `gs/doc_classes/GaussianSplatNode3D.xml:444`
- **Today:** visible_splat_count is the smaller of the visible count of the shared renderer and the size of the node. gpu_memory_mb adds up the sizes of the CPU arrays. The class docs promise the number of splats rendered in the last frame and the GPU memory used by this node.
- **Do:** Small step: say in the class docs and on the API page that the first is an upper limit shared by all splat content in the world, and the second the size of the source data. A real count per node needs a counter in the renderer, see #1313.
- **Done when:** The docs describe what the code returns; for the full fix, a node behind the camera reports 0 visible splats while another node is in view.
- **Mind:** PR #1888 edits the same class doc file. #1878 and #1215 are other wrong statistics.

## NOD-10 Order of the node inspector

P2, size M. Needs: decision of the owner. Issues: #836.

**The properties of GaussianSplatNode3D are still not sorted for users.**

- **You notice:** A game developer sees many painterly, wind and debug options next to the few that matter, and some properties vanish when another splat node is in the scene.
- **Where:** `gs/nodes/gaussian_splat_node_3d.cpp:131`, `gs/nodes/gaussian_splat_node_3d.cpp:653`, `gs/nodes/gaussian_splat_node_3d.cpp:844`, `gs/editor/gaussian_inspector_plugins.cpp:564`
- **Today:** PR #838 made the overview foldable and the inspector much shorter; the order of the properties was left for the owner. There are no subgroups, and the Painterly group is still shown although painterly drawing was removed. _validate_property() hides painterly/*, lod_bias and max_splat_count without a reason when the renderer is shared.
- **Do:** Ask the owner for one decision on the group order (the issue has a proposal). Then hide or mark the painterly properties, put wind and effector options into subgroups, drop the nine stats/* duplicates, and show shared options as read-only with a reason. Keep all property names so that saved scenes still load.
- **Done when:** With two splat nodes in a scene no property disappears without a reason, and an old scene loads with the same values.

## NOD-11 Painterly leftovers

P2, size S. Needs: decision of the owner. Issues: #1615, #1079, #997.

### Painterly controls do nothing, and it is not written down whether the first release needs the look

- **You notice:** Every painterly control in the inspector can be changed and the picture stays the same.
- **Where:** `gs/renderer/painterly_refusal.h:4`, `gs/nodes/gaussian_splat_node_3d.h:181`, `gs/nodes/gaussian_splat_node_3d.h:686`, `gs/nodes/gaussian_splat_node_helpers.cpp:2144`, `docs/architecture/adr-painterly-direction.md:127`
- **Today:** The old painterly pass was removed; painterly_refusal.h, the README and a warning on enabling say that the settings change nothing. Three code comments still describe a painterly raster path with a fallback named PAINTERLY_MATERIAL_UNAVAILABLE, a name that exists nowhere else in the module. The accepted design document plans a look per splat instead.
- **Do:** Small PR now: correct the three comments. Ask the owner whether the first release needs the painterly look; if not, hide the controls or say in the inspector that they have no effect. Then close or rewrite #1079, whose pass was deleted; its last comment about the light cluster edge is still worth a check.
- **Done when:** A search for PAINTERLY_MATERIAL_UNAVAILABLE in the module finds nothing, and an issue records the owner's decision for the release.
- **Mind:** The new look itself is a large project with its own entry; the size here covers only the comments and the controls.

### The Painterly Brush Tools paint another object's splats, not the selected node's

- **You notice:** In a scene with an in-memory splat world, painting with a splat node selected changes the world's colours; for a normal imported asset the tool does not appear at all.
- **Where:** `gs/editor/gaussian_editor_plugin.cpp:648`, `gs/editor/gaussian_inspector_plugins.cpp:726`, `docs/features/artist_pipeline.md:32`
- **Today:** _apply_brush_stroke() edits node->get_renderer()->get_gaussian_data(). That renderer is shared by the whole World3D and holds the data of a world, not of the node; the commit and revert buttons use the same data. The section is shown only while painterly/enabled is on, a setting that no longer draws anything.
- **Do:** Remove the brush section from the inspector and the matching text in artist_pipeline.md. If the owner wants to keep a brush, make it edit the data of the selected node.
- **Done when:** With painterly/enabled on, the inspector of a splat node has no control that changes the data of another node.

## NOD-12 Record of our engine changes

P2, size M. Needs: decision of the owner. Issues: #901, #324.

### The record of our engine changes is out of date and the patch file cannot be applied

- **You notice:** Nobody playing sees it, but a move to a newer Godot version that trusts this record can lose engine fixes without a sign.
- **Where:** `ENGINE_PATCHES.md:12`, `engine_modifications.patch:1`, `docs/reference/engine-patch.md:18`, `scripts/generate_engine_patch_report.py:891`, `core/config/project_settings.cpp:324`
- **Today:** ENGINE_PATCHES.md says it lists every change and names 38 files. A git diff against the Godot 4.5 fork point shows about 56 modified upstream files without translations, and at least 10 changed engine source files are not named, project_settings.cpp and the Vulkan and D3D12 drivers among them. The patch file uses paths under godot-source/, a folder that no longer exists.
- **Do:** Generate the file list from git against one agreed base with the existing script, delete engine_modifications.patch or generate it too, and keep only the explanations by hand. Give the existing script a check mode instead of adding a new guard.
- **Done when:** Running the script in check mode passes, and it fails after a changed upstream file is removed from ENGINE_PATCHES.md; today there is no check mode.
- **Mind:** Settle the base commit first, see the entry on GODOT_VERSION. The PR #1895 changes engine files too, so generate the list again after it is merged.

### Two files name two different Godot base commits

- **You notice:** Nobody playing sees it; whoever takes over a Godot update or fix compares against the wrong base and gets false differences.
- **Where:** `GODOT_VERSION:12`, `ENGINE_PATCHES.md:11`, `docs/reference/engine_patch_sources.yaml:2`, `docs/reference/engine-patch.md:12`
- **Today:** GODOT_VERSION and ENGINE_PATCHES.md name 2dd26a02, the report and its config name 876b2903, 17 commits later; 876b2903 is an ancestor of master. The tree is a mix: scene/animation/ and 20 other files differ only from 2dd26a02, 26 translation files differ only from 876b2903.
- **Do:** Use 876b2903 (the 4.5 stable fork point) in all files and correct the explanation in GODOT_VERSION. Bring the files that differ only because of the older base up to it.
- **Done when:** All four files name the same commit, and a git diff against it lists no file that we did not change on purpose.
- **Mind:** Do this before or together with the entry on ENGINE_PATCHES.md.

### An engine patch makes every edited Godot project setting look like a custom one

- **You notice:** In Project Settings, the Delete button becomes active for a normal engine setting as soon as it is edited, in every project made with this editor.
- **Where:** `core/config/project_settings.cpp:324`, `editor/settings/project_settings_editor.cpp:261`, `gs/renderer/sorting_settings_utils.h:56`, `gs/renderer/sorting_settings_utils.h:67`
- **Today:** ProjectSettings::_set() gives a built-in setting a new order number on every later write, so is_builtin_setting() returns false for it; the upstream code only stores the value. The Delete button uses that function. ENGINE_PATCHES.md does not mention the change.
- **Do:** Restore the upstream lines. Before that, check the two uses in sorting_settings_utils.h: without the patch, a value set at run time to exactly the default is no longer seen as an override there.
- **Done when:** A test writes a built-in setting at run time and is_builtin_setting() still returns true, and the sorting settings tests still pass; today it returns false.
- **Mind:** core/ needs maintainer review.

## NOD-13 Windows crash reports

P2, size S. Needs: Windows, decision of the owner. Issues: #385, #874.

### On Windows one crash can fill the log with hundreds of empty crash reports

- **You notice:** A Windows developer whose game crashes may get hundreds of repeated messages without a stack trace instead of one useful report.
- **Where:** `platform/windows/crash_handler_windows_seh.cpp:120`, `platform/windows/crash_handler_windows_seh.cpp:158`
- **Today:** When SymInitialize fails, CrashHandlerException() returns EXCEPTION_CONTINUE_SEARCH, and the function has no check that it is already running. 602 repeats were measured in an earlier version; this has not been measured again.
- **Do:** Add a flag at the top of the function: on a second entry return at once without printing. Keep it to a few lines, because this is upstream Godot code and needs maintainer review; better still, propose the same change upstream.
- **Done when:** On Windows, a build that dereferences a null pointer with SymInitialize forced to fail prints Program crashed exactly once and ends with a crash exit code.

### The Windows editor crashed once while importing the test project; the cause was never found

- **You notice:** A Windows user might see the editor crash while it imports splat files; it was seen on one machine with a memory debugging option (page heap) switched on.
- **Where:** `.github/workflows/release_builds.yml:772`, `.github/workflows/release_builds.yml:1201`, `.github/workflows/release_builds.yml:1237`
- **Today:** The test that would settle it, the same import without page heap, has no recorded result. The self-hosted Windows machine was removed, so export_smoke_windows is skipped and no CI job runs the shipped Windows editor.
- **Do:** On any Windows PC, run the current nightly editor with --headless --path tests/examples/godot/test_project --import, once without page heap and once with it. If only the second run crashes, use its stack trace to find the memory error in the import code; if neither crashes, close the issue with both logs.
- **Done when:** Both runs are in the issue with exit code, duration and editor version.

## NOD-14 Saving a world onto its own file

P3, size S. Needs: Windows. Issues: none.

**Saving an old streamed world onto its own file is not coordinated with the open reader.**

- **You notice:** On Windows the save should fail with an error; on Linux later reads from the same loaded world can return wrong splats.
- **Where:** `gs/io/gaussian_splat_world_io.cpp:223`, `gs/io/gaussian_splat_world_io.cpp:2385`, `gs/core/streaming_chunk_payload_source.cpp:140`, `gs/io/resource_importer_gsplatworld.cpp:389`, `gs/io/gaussian_splat_world_format.h:30`
- **Today:** save_with_payload_mode() reads the world through its file source and then replaces that file without ScopedReaderSuspend, which the importer uses for this case. The source keeps the read positions of the old file: a version 1 file starts its splats at byte 104, the current one at 112. This was only read in the code, nobody has run it.
- **Do:** Write the test first to confirm the defect. Since #1875 such old worlds are no longer drawn, so refusing the save with a clear message is probably enough. Otherwise pass ScopedReaderSuspend to the atomic write and set up the source again from the new file.
- **Done when:** A test loads an old uncompressed version 1 world as streamed and saves it to the same path: either the save is refused with a message, or all splats read again from the same object have their original values.

## NOD-15 PLY import drops columns

P3, size S. Needs: nothing special. Issues: none.

**The PLY importer drops normals and painterly columns without a word.**

- **You notice:** A PLY with hand-made normals is lit differently after import than the same file loaded from a script, and nothing says why.
- **Where:** `gs/io/resource_importer_ply.cpp:537`, `gs/io/resource_importer_ply.h:121`, `gs/io/ply_loader.cpp:865`, `docs/features/ply-loader.md:42`
- **Today:** PLYLoader reads normals, palette and brush columns into the splats. The importer then copies positions, colours, scales, rotations, opacity and spherical harmonics to the asset, but never the normals or painterly values, and prints no warning. Usual splat scans carry zero normals and are not affected.
- **Do:** Copy the normals into the asset when at least one is not zero, average them when density merging is on, and raise the importer format version. For the painterly columns, one warning that names them is enough.
- **Done when:** An importer test with a PLY whose normals are (0,1,0) reads (0,1,0) back from the imported asset; today it reads no normals.
- **Mind:** PR #1888 edits ply_loader.cpp and writes into ply-loader.md that the import does not keep normals. Start after it is merged and correct that sentence.

## NOD-16 PLY import and memory

P3, size S. Needs: decision of the owner. Issues: #762.

**Importing a long PLY file with few columns can use many times its size in memory.**

- **You notice:** A developer who imports a huge point cloud with only positions can run out of memory without a clear message; a normal splat scan is not affected in this way.
- **Where:** `gs/io/ply_loader.cpp:712`, `gs/io/ply_loader.cpp:730`, `gs/core/gaussian_data.cpp:528`, `gs/core/gaussian_data.h:200`
- **Today:** The loader checks that the file really holds the declared number of splats, then calls resize() for all of them at once; resize() returns no error. One splat takes 144 bytes in memory, a file with only x, y and z has 12 bytes per splat, so memory use is at least 12 times the file size. No memory limit or estimate was found in the loader.
- **Do:** Work out the needed memory before resize() and stop with a clear message above a limit; below it, a warning with the estimate is enough. The owner picks the limit; a project setting is the simplest form. Reading in parts is a larger change and not needed here.
- **Done when:** Importing a test PLY whose estimate is above a low test limit fails with a message that names the needed memory, before the large allocation; today it is loaded.
- **Mind:** PR #1888 also edits ply_loader.cpp and gaussian_data.cpp.

## NOD-17 SPZ export and size

P3, size S. Needs: decision of the owner. Issues: #1188.

**SPZ files of version 4 load now; writing SPZ and files above 33.5 million splats are missing.**

- **You notice:** SPZ files up to version 4 can be imported, but a developer cannot save splats as SPZ.
- **Where:** `gs/io/spz_loader.cpp:22`, `gs/io/spz_loader.cpp:105`, `gs/io/spz_loader.cpp:112`, `gs/thirdparty/spz/load-spz.h:161`, `gs/tests/synthetic_spz_writer.cpp:47`
- **Today:** The reference library is included, and the loader accepts versions 1 to 4, spherical harmonics up to degree 4 and the antialiased flag. MAX_SPZ_POINTS is 33,554,432. The library's saveSpz() is called only by a test.
- **Do:** Close the loading part after one check with a real file. Ask the owner whether SPZ export is wanted; if yes, add a small save function on top of the included library, with a round trip test, as an issue of its own.
- **Done when:** Either the issue is closed with loading confirmed on one file exported by a current outside tool, or a test saves a GaussianData as SPZ and loads the same splats back.

## NOD-18 Antialiasing flag is lost on save

P3, size S. Needs: decision of the owner. Issues: #1244.

**Saving a splat world forgets that the scan was trained with antialiasing.**

- **You notice:** Nobody sees a different picture today; the information is lost when a world is loaded again and then baked or converted.
- **Where:** `gs/io/gaussian_splat_world_io.cpp:1102`, `gs/io/gaussian_splat_world_io.cpp:2171`, `gs/core/gaussian_splat_world.cpp:1477`, `gs/core/gaussian_splat_scene_director.cpp:2291`
- **Today:** The world loaders set the flag to false with the comment that the file format has no field for it, and no world writer stores it. A comment in the draw code says that a world does not pass on what its data records, so the picture does not depend on it. Scene files saved by GaussianSceneSerializer do keep the flag.
- **Do:** Add one flag bit to the world headers together with the next format change that is needed anyway; do not raise the format version for this alone. Until then, print a warning when a world with the flag set is saved.
- **Done when:** A save and load test with the flag set reads it back as set, or, for the interim step, the save prints a warning; today it reads back as false without a warning.

## NOD-19 Old worlds with one constant normal

P3, size S. Needs: decision of the owner. Issues: #1862.

**Old world files keep one constant normal and are lit as if every splat faced one way.**

- **You notice:** A world baked from a file without normals before the fix of #1862 gets the same light on all sides from a lamp, and turning the node can make it look worse.
- **Where:** `gs/io/ply_loader.cpp:795`, `gs/io/spz_loader.cpp:200`, `gs/io/gaussian_splat_world_io.cpp:2172`, `docs/workflows/GSPLATWORLD_BAKE.md:85`
- **Today:** Today the PLY and SPZ loaders give every splat without normals the normal (0, 0, 1), and world files store it. The open PR #1888 fixes new loads and bakes. The stored constant cannot be told for certain from real normals, so that PR only tells users to bake again.
- **Do:** Do this only if users report flat light. Warn when all normals of a world are the same constant, preferably in the editor import, where all splats are read anyway; measure the cost.
- **Done when:** Importing or loading a world whose normals are all the same constant prints a warning that names the file and says to bake it again.
- **Mind:** Start after PR #1888 is merged.

## NOD-20 Search tree after an edit

P3, size S. Needs: nothing special. Issues: none.

**Changing one splat does not refresh the search tree over the splats.**

- **You notice:** After a splat was changed with set_gaussian(), query_octree() can miss it at its new place.
- **Where:** `gs/core/gaussian_data.cpp:574`, `gs/core/gaussian_data.cpp:188`, `gs/core/gaussian_data_octree.cpp:58`, `gs/core/gaussian_data_octree.cpp:224`
- **Today:** set_gaussian() calls only _invalidate_streaming_bake_locked(), which does not clear the octree; the bulk setters do clear it. build_octree() and query_octree() take no data lock of their own.
- **Do:** Clear the octree directly in set_gaussian(). Do not call _invalidate_derived_caches_locked() there: it also marks the edit file as needing a full save and would break saving single changes. Take the data lock in the two octree functions, and use _get_aabb_locked() inside build_octree(), because get_aabb() takes the lock itself.
- **Done when:** A test builds the octree, moves one splat with set_gaussian(), and query_octree() returns nothing until build_octree() is called again, as after set_positions() (modules/gaussian_splatting/tests/test_data_authority_hardening.h:359); today it still searches the old tree.
- **Mind:** PR #1888 also edits gaussian_data.cpp.

## NOD-21 Frame plan pointer

P3, size M. Needs: nothing special. Issues: #529, #356.

**The plan of a frame is handed on as a pointer to a local variable that nothing checks.**

- **You notice:** Nobody notices today; it is a trap for whoever later runs a render step after its function has returned.
- **Where:** `gs/renderer/render_pipeline_stages.cpp:1327`, `gs/renderer/render_instancing_orchestrator.cpp:224`, `gs/renderer/gaussian_splat_renderer.cpp:3043`, `gs/renderer/gaussian_splat_renderer.h:388`, `docs/architecture/adr-decompose-renderer-facade.md:404`
- **Today:** Three places store the address of a local RenderFramePlan in frame_context.deps, and validate() leaves it out on purpose with a comment. As far as read, all users run inside the same call, so there is no fault now.
- **Do:** Follow section 2.1 of adr-decompose-renderer-facade.md: give the plan a named owner outside the context and forbid copying the context. Do it only together with other work on these files.
- **Done when:** RenderFrameContext can no longer be copied (a compile check), all three places use the new owner, and the pictures do not change.
- **Mind:** PR #1884 edits gaussian_splat_renderer.h.

## NOD-22 Split a function of 1,080 lines

P3, size M. Needs: real GPU. Issues: #223, #356, #591.

**One function that prepares splat data in memory for drawing is about 1,080 lines long.**

- **You notice:** Nobody notices; it slows down and endangers later changes.
- **Where:** `gs/renderer/resident_instance_contract_publisher.cpp:421`, `gs/renderer/resident_instance_contract_publisher.cpp:591`, `gs/renderer/resident_instance_contract_publisher.cpp:118`, `gs/renderer/resident_instance_contract_publisher.cpp:6503`
- **Today:** publish_resident_direct_data_contract() runs from line 421 on for about 1,080 lines; prepare_hlod_frame() in the same file has about 1,375 lines. The direct drawing part after line 591 is entered only when the HLOD route did not publish the frame and the world is not a paged package. The upload helper that #223 asks for already exists at line 118.
- **Do:** Wait for the removal of the direct drawing path, which should delete most of this function. Then split what is left into building the atlas, uploading and checking.
- **Done when:** The function is either deleted or split so that the atlas building can be tested without a GPU, and all existing GPU tests give the same results.
- **Mind:** Follows the entry on removing the second way of drawing worlds from memory.
