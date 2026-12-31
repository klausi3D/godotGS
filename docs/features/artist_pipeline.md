# Gaussian Splat Artist Pipeline

_Last verified: 2026-09-30._

!!! info "Scope"
    For artists and technical artists using inspector tools, hot reload, and bake actions inside the editor.
    This page covers in-editor pipeline details after you already know the overall job.
    It complements the canonical [Guides overview](../user/index.md).

## Purpose

Use this workflow to import `.ply`/`.spz` assets and keep node data synchronized with source-file changes.

## Usage

| Task | Action | Implementation reference |
| --- | --- | --- |
| Import a source file | Copy the `.ply` or `.spz` file into the project (`res://`). Godot imports it automatically with the `gaussian_splat_ply` / `gaussian_splat_spz` importer into a `GaussianSplatAsset`. Import options are in the Import dock. There is no Gaussian bottom panel or `Import Gaussian` button. | `ResourceImporterPLY::import`, `ResourceImporterSPZ::import` |
| Place the asset in a scene | Drag the imported file from the FileSystem dock into the 3D viewport; the editor creates a `GaussianSplatNode3D` with `splat_asset` set. Or add a `GaussianSplatNode3D` yourself and assign the asset to its `splat_asset` property. | `Node3DEditorViewport::_create_gaussian_instance`, `GaussianSplatNode3D::set_splat_asset` |
| Reimport an existing asset | In the `GaussianSplatAsset` inspector, click `Reimport...` to open the Gaussian import dialog with the saved settings. | `GaussianAssetInspectorPlugin::_on_reimport_pressed`, `GaussianEditorPlugin::request_asset_reimport` |
| Enable runtime debug view (debug builds) | In `Gaussian Splat Overview`, toggle `Runtime Preview` and `Residency HUD`. | `GaussianSplatNodeInspectorPlugin::parse_begin` |
| Bake or restore color grading | Use `Bake Color Grading` or `Restore Original` in the node inspector. Shown only for nodes fed by `set_splat_data()`; see the limitation below. | `GaussianSplatNodeInspectorPlugin::parse_begin`, `GaussianSplatNode3D::bake_color_grading` |

!!! warning "Color grading bake on asset-backed nodes"
    Baking is supported only for nodes populated with `set_splat_data()`. On a node that renders a `splat_asset` (the normal import path), `bake_color_grading()`, `bake_color_grading_snapshot()` and `restore_color_grading()` return `ERR_UNAVAILABLE` and change nothing, and the inspector does not show the Bake section ([#1105](https://github.com/klausi3D/godotGS/issues/1105)). The live grade already applies to that node, so keep the `ColorGradingResource` enabled. See the [Color Grading Quick Start](color-grading-quick-start.md#baking-limitation).

### Count splat centres in a box

Select one visible `GaussianSplatNode3D` with a **Static** asset, positive uniform scale and at most one million splats. Enable the object preview and use a full-resolution viewport with 3D gizmos visible. Turn on **Splat Box** in the 3D toolbar and Ctrl-click a splat on that object. The cross marks its centre. Drag one of the six face handles to resize the box along the object's local axes. Turn the view if a handle points straight at the camera. Right-click during a drag to cancel it.

The toolbar counts **all** source centres in the box, including hidden centres and those behind the surface. The initial box measures 0.2 units per side in local coordinates. The count runs on the CPU during drags. Switching objects, reimporting the asset or turning the tool off clears the box. The tool changes neither the scene nor the asset.

The click uses the splat ray query in the rest pose. A miss, a partial answer, another hit object or a nearer visible `MeshInstance3D` triangle clears the box. Meshes need no collision shape. Transparent triangles can block a pick. The check uses undeformed mesh geometry and does not cover MultiMesh, CSG or shader displacement. Wind, effectors, renderer budgets and per-pixel visibility can make the displayed surface differ from the query.

### Older scenes with Painterly settings

The node inspector hides Painterly settings because the screen-space effect was removed. Existing scenes still load and save their `painterly/*` values, including `PainterlyMaterial`. See [Known limitations](../development/known-public-alpha-limitations.md).

The inspector no longer offers the brush tools. They used the shared renderer’s data and could paint the world instead of the selected object ([#1919](https://github.com/klausi3D/godotGS/issues/1919)). For a per-object color adjustment, assign a separate `ColorGradingResource` to the node.

### Hot reload

| Hot reload behavior | Current behavior | Implementation reference |
| --- | --- | --- |
| Watch registration | Opening the Gaussian import dialog for a source file (for example through `Reimport...`) emits `watch_path_requested`, which registers a watch before the import is confirmed. | `GaussianImportDialog::configure_for_file`, `GaussianEditorPlugin::_on_import_dialog_watch` |
| Poll interval | Watches are polled on a timer set by `rendering/gaussian_splatting/editor/hot_reload_poll_interval_sec` (default `1.0` s, clamped to `0.1`..`10`). | `_hot_reload_poll_interval_seconds()` in `modules/gaussian_splatting/editor/gaussian_editor_plugin.cpp`, `GaussianEditorPlugin::_schedule_hot_reload_poll` |
| `.ply` / `.spz` changes | The editor reimports with the stored options and updates the watched nodes. | `GaussianEditorPlugin::_process_hot_reload_for_watch` |
| Other watched paths | The resource is reloaded from disk and applied to the watched nodes. | `GaussianEditorPlugin::_process_hot_reload_for_watch`, `GaussianEditorPlugin::_apply_hot_reload_asset_to_nodes` |

## API

Use the brush methods only on a `GaussianData` resource you own. A node’s `get_renderer().get_gaussian_data()` can refer to shared data. Committing runtime edits changes memory only and does not update the source file.

| API | Behavior | Implementation reference |
| --- | --- | --- |
| `GaussianData.apply_brush_stroke(center, radius, color, opacity, hardness)` | Stages runtime color and opacity edits with radial falloff and records a capped brush history (`2048`). | `GaussianData::apply_brush_stroke` |
| `GaussianData.commit_runtime_changes()` | Writes staged runtime data into base Gaussian data and clears runtime buffers. | `GaussianData::commit_runtime_changes` |
| `GaussianData.revert_runtime_changes()` | Discards staged runtime buffers without clearing recorded brush history. | `GaussianData::revert_runtime_changes` |
| `GaussianData.get_brush_strokes()` | Returns recorded strokes as dictionaries for tooling/serialization hooks. | `GaussianData::get_brush_strokes` |
| `GaussianSplatNode3D.set_runtime_preview_enabled(enabled)` | Switches renderer preview mode to runtime modifications and restores prior mode when disabled. | `GaussianSplatNodeDebugHelper::set_runtime_preview_enabled` |
| `GaussianSplatNode3D.set_show_residency_hud(show)` | Toggles renderer residency HUD and persists the preference into project settings. | `GaussianSplatNode3D::set_show_residency_hud`, `GaussianSplatNodeDebugHelper::set_show_residency_hud` |
| `GaussianSplatNode3D.bake_color_grading()` / `restore_color_grading()` | Bakes grading into SH DC colors, disables live grading after bake, and restores original colors on demand. Both need the node's CPU-side data (see the warning above). | `GaussianSplatNode3D::bake_color_grading_snapshot`, `GaussianSplatNode3D::restore_color_grading` |

## Troubleshooting

| Symptom | Resolution | Implementation reference |
| --- | --- | --- |
| `Runtime Preview` or `Residency HUD` does not appear | Use a debug build because the custom debug inspector controls are compiled only under `DEBUG_ENABLED` and debug properties are hidden in release. | `GaussianSplatNodeInspectorPlugin::parse_begin`, `GaussianSplatNode3D::_get` |
| `Bake Color Grading` fails, or is missing | Assign a `ColorGradingResource` and supply data through `set_splat_data()`. On a `splat_asset` node the section is hidden and the API returns `ERR_UNAVAILABLE` by design (#1105); the live grade applies. | `GaussianSplatNode3D::bake_color_grading_snapshot`, `GaussianSplatNode3D::can_bake_color_grading` |
