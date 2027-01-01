# GaussianData API Reference

## Purpose
Use `GaussianData` to store, manipulate, and query Gaussian splat point-cloud data on the CPU side (`GaussianData` in `modules/gaussian_splatting/core/gaussian_data.h`). It serves as the primary data container for positions, colors, opacities, scales, rotations, spherical harmonics, and painterly metadata, and provides spatial acceleration, animation integration, runtime painting overlays, and GPU buffer management.

## Usage
<table>
  <thead>
    <tr>
      <th>Task</th>
      <th>Primary API</th>
      <th>Implementation</th>
    </tr>
  </thead>
  <tbody>
    <tr>
      <td>Load point cloud from disk.</td>
      <td><code>load_from_file(path)</code></td>
      <td><code>GaussianData::load_from_file</code></td>
    </tr>
    <tr>
      <td>Populate from packed arrays.</td>
      <td><code>resize(count)</code>, <code>set_positions(...)</code>, <code>set_opacities(...)</code></td>
      <td><code>GaussianData::resize</code></td>
    </tr>
    <tr>
      <td>Build spatial acceleration.</td>
      <td><code>build_octree()</code>, <code>query_octree(bounds)</code></td>
      <td><code>GaussianData::build_octree</code></td>
    </tr>
    <tr>
      <td>Paint splats at runtime.</td>
      <td><code>apply_brush_stroke(...)</code>, <code>commit_runtime_changes()</code></td>
      <td><code>GaussianData::apply_brush_stroke</code></td>
    </tr>
    <tr>
      <td>Play animated splats.</td>
      <td><code>set_animation_state_machine(anim)</code>, <code>update_animation(delta)</code></td>
      <td><code>GaussianData::set_animation_state_machine</code></td>
    </tr>
    <tr>
      <td>Read statistics.</td>
      <td><code>get_count()</code>, <code>get_aabb()</code>, <code>get_memory_usage()</code></td>
      <td><code>GaussianData::get_aabb</code></td>
    </tr>
  </tbody>
</table>

## API

### Properties
<table>
  <thead>
    <tr>
      <th>Inspector path</th>
      <th>Type</th>
      <th>Accessors</th>
      <th>Notes</th>
      <th>Source</th>
    </tr>
  </thead>
  <tbody>
    <tr>
      <td><code>2d_mode</code></td>
      <td><code>bool</code></td>
      <td><code>set_2d_mode</code>, <code>get_2d_mode</code></td>
      <td>Metadata-only 2D (surfel) flag. No renderer path reads it: splats render as 3D ellipsoids either way. It only makes <code>save_to_file</code> write normal columns and the <code>comment gs_2d_mode</code> header line.</td>
      <td><code>GaussianData::set_2d_mode</code></td>
    </tr>
    <tr>
      <td><code>count</code></td>
      <td><code>int</code></td>
      <td>(read-only) <code>get_count</code></td>
      <td>Number of Gaussians in the resource. Range: <code>0..10000000</code>.</td>
      <td><code>GaussianData::get_count</code></td>
    </tr>
    <tr>
      <td><code>animation_enabled</code></td>
      <td><code>bool</code></td>
      <td><code>set_animation_enabled</code>, <code>is_animation_enabled</code></td>
      <td>Controls whether <code>update_animation()</code> advances the attached state machine and whether <code>get_animated_*()</code> samples it. Default <code>true</code>. CPU-side only; the renderer does not read animation.</td>
      <td><code>GaussianData::set_animation_enabled</code></td>
    </tr>
  </tbody>
</table>

### Methods

#### Core Data Management
<table>
  <thead>
    <tr>
      <th>Method</th>
      <th>Behavior</th>
      <th>Source</th>
    </tr>
  </thead>
  <tbody>
    <tr>
      <td><code>resize(count: int)</code></td>
      <td>Resizes internal Gaussian storage. All entries are default-initialized; existing data is not preserved.</td>
      <td><code>GaussianData::resize</code></td>
    </tr>
    <tr>
      <td><code>get_count() -> int</code></td>
      <td>Returns the number of Gaussians currently stored.</td>
      <td><code>GaussianData::get_count</code></td>
    </tr>
    <tr>
      <td><code>get_aabb() -> AABB</code></td>
      <td>Returns the axis-aligned bounding box encompassing all Gaussian positions.</td>
      <td><code>GaussianData::get_aabb</code></td>
    </tr>
    <tr>
      <td><code>get_memory_usage() -> float</code></td>
      <td>Returns estimated memory usage in bytes for the stored Gaussian data.</td>
      <td><code>GaussianData::get_memory_usage</code></td>
    </tr>
  </tbody>
</table>

#### Batch Operations
<table>
  <thead>
    <tr>
      <th>Method</th>
      <th>Behavior</th>
      <th>Source</th>
    </tr>
  </thead>
  <tbody>
    <tr>
      <td><code>set_positions(positions: PackedVector3Array)</code></td>
      <td>Sets positions for all Gaussians. Array size must match <code>get_count()</code>.</td>
      <td><code>GaussianData::set_positions</code></td>
    </tr>
    <tr>
      <td><code>set_scales(scales: PackedVector3Array)</code></td>
      <td>Sets per-axis scale vectors for all Gaussians. Array size must match <code>get_count()</code>.</td>
      <td><code>GaussianData::set_scales</code></td>
    </tr>
    <tr>
      <td><code>set_rotations(rotations: TypedArray[Quaternion])</code></td>
      <td>Sets orientation quaternions for all Gaussians. Array size must match <code>get_count()</code>.</td>
      <td><code>GaussianData::set_rotations</code></td>
    </tr>
    <tr>
      <td><code>set_opacities(opacities: PackedFloat32Array)</code></td>
      <td>Sets opacity values in [0, 1] for all Gaussians. Array size must match <code>get_count()</code>.</td>
      <td><code>GaussianData::set_opacities</code></td>
    </tr>
    <tr>
      <td><code>set_spherical_harmonics(sh_data: PackedFloat32Array)</code></td>
      <td>Sets spherical harmonics coefficients for all Gaussians. Layout depends on the SH degree set by the file loader.</td>
      <td><code>GaussianData::set_spherical_harmonics</code></td>
    </tr>
    <tr>
      <td><code>get_spherical_harmonics(splat_idx: int) -> PackedFloat32Array</code></td>
      <td>Retrieves all SH coefficients for a single Gaussian at the given index.</td>
      <td><code>GaussianData::get_spherical_harmonics</code></td>
    </tr>
    <tr>
      <td><code>has_full_sh() -> bool</code></td>
      <td>Returns <code>true</code> if higher-order spherical harmonics coefficients are available beyond DC.</td>
      <td><code>GaussianData::has_full_sh</code></td>
    </tr>
    <tr>
      <td><code>get_sh_degree() -> int</code></td>
      <td>Returns the spherical harmonics degree (0-4) of the loaded data.</td>
      <td><code>GaussianData::get_sh_degree</code></td>
    </tr>
    <tr>
      <td><code>set_palette_ids(palette_ids: PackedInt32Array)</code></td>
      <td>Sets palette lookup indices for painterly color mapping. Array size must match <code>get_count()</code>.</td>
      <td><code>GaussianData::set_palette_ids</code></td>
    </tr>
    <tr>
      <td><code>set_painterly_flags(painterly_flags: PackedInt32Array)</code></td>
      <td>Sets painterly flag bitfields for stylized rendering. Array size must match <code>get_count()</code>.</td>
      <td><code>GaussianData::set_painterly_flags</code></td>
    </tr>
    <tr>
      <td><code>get_brush_override_ids() -> PackedInt32Array</code></td>
      <td>Returns 16-bit brush override IDs stored in the painterly flags lane, one per splat.</td>
      <td><code>GaussianData::get_brush_override_ids</code></td>
    </tr>
    <tr>
      <td><code>get_brush_override_ids_buffer() -> PackedInt32Array</code></td>
      <td>Returns sanitized (clamped) brush override IDs. Equivalent to <code>get_brush_override_ids()</code>.</td>
      <td><code>GaussianData::get_brush_override_ids</code></td>
    </tr>
    <tr>
      <td><code>set_brush_override_ids(brush_override_ids: PackedInt32Array)</code></td>
      <td>Sets brush override IDs using the painterly flags storage lane. Array size must match <code>get_count()</code>.</td>
      <td><code>GaussianData::set_brush_override_ids</code></td>
    </tr>
    <tr>
      <td><code>set_brush_axes(brush_axes: PackedVector2Array)</code></td>
      <td>Sets brush axis orientation vectors for painterly stroke direction. Array size must match <code>get_count()</code>.</td>
      <td><code>GaussianData::set_brush_axes</code></td>
    </tr>
    <tr>
      <td><code>set_stroke_ages(stroke_ages: PackedFloat32Array)</code></td>
      <td>Sets stroke age metadata for painterly rendering animation. Array size must match <code>get_count()</code>.</td>
      <td><code>GaussianData::set_stroke_ages</code></td>
    </tr>
    <tr>
      <td><code>set_normals(normals: PackedVector3Array)</code></td>
      <td>Sets per-splat surface normals (shading normals in object space; they do not change the projected footprint). A zero normal, the default, means "none": real-time lights then use the splat's thinnest axis, or its Y axis if the splat is round. Array size must match <code>get_count()</code>.</td>
      <td><code>GaussianData::set_normals</code></td>
    </tr>
  </tbody>
</table>

#### 2D Mode
<table>
  <thead>
    <tr>
      <th>Method</th>
      <th>Behavior</th>
      <th>Source</th>
    </tr>
  </thead>
  <tbody>
    <tr>
      <td><code>set_2d_mode(enabled: bool)</code></td>
      <td>Sets the metadata-only 2D (surfel) flag; rendering is unchanged. Enabling it prints a one-time warning saying so.</td>
      <td><code>GaussianData::set_2d_mode</code></td>
    </tr>
    <tr>
      <td><code>get_2d_mode() -> bool</code></td>
      <td>Returns <code>true</code> if the metadata-only 2D (surfel) flag is set.</td>
      <td><code>GaussianData::get_2d_mode</code></td>
    </tr>
  </tbody>
</table>

#### File I/O
<table>
  <thead>
    <tr>
      <th>Method</th>
      <th>Behavior</th>
      <th>Source</th>
    </tr>
  </thead>
  <tbody>
    <tr>
      <td><code>load_from_file(path: String) -> Error</code></td>
      <td>Loads Gaussian data from a <code>.ply</code> or <code>.spz</code> file. Returns <code>OK</code> on success or an error code on failure.</td>
      <td><code>GaussianData::load_from_file</code></td>
    </tr>
    <tr>
      <td><code>save_to_file(path: String, include_painterly_fields: bool = false) -> Error</code></td>
      <td>Saves current Gaussian data to a binary PLY file in the canonical 3DGS layout, including <code>f_rest_*</code> for every stored SH band. Pass <code>include_painterly_fields = true</code> to also write the GodotGS-only painterly columns. Returns <code>OK</code> on success or an error code on failure.</td>
      <td><code>GaussianData::save_to_file</code></td>
    </tr>
  </tbody>
</table>

#### Spatial Queries
<table>
  <thead>
    <tr>
      <th>Method</th>
      <th>Behavior</th>
      <th>Source</th>
    </tr>
  </thead>
  <tbody>
    <tr>
      <td><code>build_octree(max_depth: int = 8, min_gaussians: int = 32)</code></td>
      <td>Builds or rebuilds the internal octree for spatial queries. Subdivision stops when a node has fewer than <code>min_gaussians</code> splats or reaches <code>max_depth</code>.</td>
      <td><code>GaussianData::build_octree</code></td>
    </tr>
    <tr>
      <td><code>query_octree(bounds: AABB) -> TypedArray[int]</code></td>
      <td>Returns an array of Gaussian indices that may intersect the given axis-aligned bounding box.</td>
      <td><code>GaussianData::query_octree</code></td>
    </tr>
  </tbody>
</table>

#### Animation
<table>
  <thead>
    <tr>
      <th>Method</th>
      <th>Behavior</th>
      <th>Source</th>
    </tr>
  </thead>
  <tbody>
    <tr>
      <td><code>set_animation_state_machine(animation: GaussianAnimationStateMachine)</code></td>
      <td>Assigns an animation state machine resource for animated splat playback.</td>
      <td><code>GaussianData::set_animation_state_machine</code></td>
    </tr>
    <tr>
      <td><code>get_animation_state_machine() -> GaussianAnimationStateMachine</code></td>
      <td>Returns the currently assigned animation state machine, or <code>null</code> if none.</td>
      <td><code>GaussianData::get_animation_state_machine</code></td>
    </tr>
    <tr>
      <td><code>has_animation() -> bool</code></td>
      <td>Returns <code>true</code> if an animation state machine is assigned.</td>
      <td><code>GaussianData::has_animation</code></td>
    </tr>
    <tr>
      <td><code>update_animation(delta: float)</code></td>
      <td>Advances animation state by <code>delta</code> seconds. Does nothing unless an animation is assigned and animation is enabled (<code>animation_enabled</code>, default <code>true</code>). The former <code>apply_animation_at_time()</code> was removed; sample a pose with the <code>get_animated_*()</code> methods instead. Animation is CPU-side only: the renderer does not read it (see the Animation feature page).</td>
      <td><code>GaussianData::update_animation</code></td>
    </tr>
    <tr>
      <td><code>set_animation_enabled(enabled: bool)</code></td>
      <td>Enables or disables animation playback on this data resource.</td>
      <td><code>GaussianData::set_animation_enabled</code></td>
    </tr>
    <tr>
      <td><code>is_animation_enabled() -> bool</code></td>
      <td>Returns <code>true</code> if animation playback is enabled.</td>
      <td><code>GaussianData::is_animation_enabled</code></td>
    </tr>
    <tr>
      <td><code>set_incremental_saver(saver: GaussianIncrementalSaver)</code></td>
      <td>Assigns an incremental saver resource for progressive save operations.</td>
      <td><code>GaussianData::set_incremental_saver</code></td>
    </tr>
    <tr>
      <td><code>get_incremental_saver() -> GaussianIncrementalSaver</code></td>
      <td>Returns the currently assigned incremental saver, or <code>null</code> if none.</td>
      <td><code>GaussianData::get_incremental_saver</code></td>
    </tr>
    <tr>
      <td><code>get_animated_position(index: int, time: float = -1.0) -> Vector3</code></td>
      <td>Returns the animated position for the Gaussian at <code>index</code>. Pass <code>-1.0</code> for <code>time</code> to use the current cached animation time. Falls back to the base position when no animation is active.</td>
      <td><code>GaussianData::get_animated_position</code></td>
    </tr>
    <tr>
      <td><code>get_animated_color(index: int, time: float = -1.0) -> Color</code></td>
      <td>Returns the animated color for the Gaussian at <code>index</code>. Falls back to the base color when no animation is active.</td>
      <td><code>GaussianData::get_animated_color</code></td>
    </tr>
    <tr>
      <td><code>get_animated_opacity(index: int, time: float = -1.0) -> float</code></td>
      <td>Returns the animated opacity for the Gaussian at <code>index</code>. Falls back to the base opacity when no animation is active.</td>
      <td><code>GaussianData::get_animated_opacity</code></td>
    </tr>
    <tr>
      <td><code>get_animated_scale(index: int, time: float = -1.0) -> Vector3</code></td>
      <td>Returns the animated scale for the Gaussian at <code>index</code>. Falls back to the base scale when no animation is active.</td>
      <td><code>GaussianData::get_animated_scale</code></td>
    </tr>
    <tr>
      <td><code>get_animated_rotation(index: int, time: float = -1.0) -> Quaternion</code></td>
      <td>Returns the animated rotation for the Gaussian at <code>index</code>. Falls back to the base rotation when no animation is active.</td>
      <td><code>GaussianData::get_animated_rotation</code></td>
    </tr>
  </tbody>
</table>

#### Runtime Painting
<table>
  <thead>
    <tr>
      <th>Method</th>
      <th>Behavior</th>
      <th>Source</th>
    </tr>
  </thead>
  <tbody>
    <tr>
      <td><code>set_runtime_position(index: int, position: Vector3)</code></td>
      <td>Sets a non-destructive position override for one Gaussian. The override is applied as an overlay until committed or reverted.</td>
      <td><code>GaussianData::set_runtime_position</code></td>
    </tr>
    <tr>
      <td><code>set_runtime_color(index: int, color: Color)</code></td>
      <td>Sets a non-destructive color override for one Gaussian. <code>color</code> is the visible color, whatever encoding the splat has.</td>
      <td><code>GaussianData::set_runtime_color</code></td>
    </tr>
    <tr>
      <td><code>set_runtime_opacity(index: int, opacity: float)</code></td>
      <td>Sets a non-destructive opacity override for one Gaussian. Value should be in [0, 1].</td>
      <td><code>GaussianData::set_runtime_opacity</code></td>
    </tr>
    <tr>
      <td><code>apply_color_range(start: int, count: int, color: Color)</code></td>
      <td>Applies a visible color to a contiguous range of Gaussians starting at <code>start</code>, as <code>set_runtime_color()</code> does.</td>
      <td><code>GaussianData::apply_color_range</code></td>
    </tr>
    <tr>
      <td><code>mark_range_dirty(start: int, count: int)</code></td>
      <td>Marks a contiguous range of Gaussians as needing GPU re-upload.</td>
      <td><code>GaussianData::mark_range_dirty</code></td>
    </tr>
    <tr>
      <td><code>commit_runtime_changes()</code></td>
      <td>Writes all runtime modification overlays permanently into the base Gaussian data.</td>
      <td><code>GaussianData::commit_runtime_changes</code></td>
    </tr>
    <tr>
      <td><code>revert_runtime_changes()</code></td>
      <td>Discards all runtime modification overlays, restoring the original base data.</td>
      <td><code>GaussianData::revert_runtime_changes</code></td>
    </tr>
    <tr>
      <td><code>apply_brush_stroke(center: Vector3, radius: float, color: Color, opacity: float, hardness: float)</code></td>
      <td>Paints Gaussians within <code>radius</code> of <code>center</code> with the given visible color. <code>hardness</code> controls edge falloff (1.0 = hard edge, 0.0 = soft).</td>
      <td><code>GaussianData::apply_brush_stroke</code></td>
    </tr>
    <tr>
      <td><code>get_brush_strokes() -> Array</code></td>
      <td>Returns all recorded brush strokes as an <code>Array</code> of <code>Dictionary</code> entries for serialization or undo.</td>
      <td><code>GaussianData::get_brush_strokes</code></td>
    </tr>
    <tr>
      <td><code>clear_brush_strokes()</code></td>
      <td>Clears all recorded brush stroke history.</td>
      <td><code>GaussianData::clear_brush_strokes</code></td>
    </tr>
    <tr>
      <td><code>set_brush_strokes(strokes: Array)</code></td>
      <td>Restores brush strokes from a previously saved <code>Array</code> of <code>Dictionary</code> entries.</td>
      <td><code>GaussianData::set_brush_strokes</code></td>
    </tr>
    <tr>
      <td><code>capture_brush_affected_state(center: Vector3, radius: float) -> Dictionary</code></td>
      <td>Captures the current state of Gaussians within brush radius for undo. Returns a <code>Dictionary</code> for <code>restore_brush_stroke()</code>. <code>"indices"</code>, <code>"colors"</code> (visible colors) and <code>"opacities"</code> are for reading; the other keys make the undo exact.</td>
      <td><code>GaussianData::capture_brush_affected_state</code></td>
    </tr>
    <tr>
      <td><code>restore_brush_stroke(saved_state: Dictionary)</code></td>
      <td>Restores previously captured brush state, enabling undo of paint operations. Before a commit, splats get back exactly what they had; after one, the old colors come back as an override that needs a commit too, equal up to rounding.</td>
      <td><code>GaussianData::restore_brush_stroke</code></td>
    </tr>
  </tbody>
</table>

## Examples
```gdscript
extends Node3D

## Load a .ply point cloud and inspect its bounding volume.
var data := GaussianData.new()

func _ready() -> void:
    var err := data.load_from_file("res://splats/garden.ply")
    if err != OK:
        push_error("Failed to load splat data")
        return
    print("Loaded %d splats" % data.get_count())
    print("Bounding box: ", data.get_aabb())
    print("Memory usage: %.2f MB" % (data.get_memory_usage() / (1024.0 * 1024.0)))

    # Build octree for spatial queries
    data.build_octree(8, 64)
    var nearby := data.query_octree(AABB(Vector3(-1, -1, -1), Vector3(2, 2, 2)))
    print("Splats near origin: %d" % nearby.size())
```

```gdscript
extends Node3D

## Runtime brush painting with undo support.
## Assign `data` before use, for example from GaussianData.load_from_file().
var data: GaussianData

## `center` is in the data's local space (GaussianData has no transform; use
## node.to_local(world_position) when painting from a GaussianSplatNode3D).
func paint_at(center: Vector3, brush_radius: float, paint_color: Color) -> Dictionary:
    # Capture state before painting so we can undo later
    var saved_state := data.capture_brush_affected_state(center, brush_radius)
    data.apply_brush_stroke(center, brush_radius, paint_color, 0.8, 0.6)
    return saved_state

func undo_paint(saved_state: Dictionary) -> void:
    data.restore_brush_stroke(saved_state)

func _input(event: InputEvent) -> void:
    if data == null:
        return
    if event is InputEventKey and event.pressed and event.keycode == KEY_ENTER:
        # Make paint permanent
        data.commit_runtime_changes()
    elif event is InputEventKey and event.pressed and event.keycode == KEY_ESCAPE:
        # Discard all unpainted changes
        data.revert_runtime_changes()
```

## Troubleshooting
<table>
  <thead>
    <tr>
      <th>Problem</th>
      <th>Action</th>
      <th>Source</th>
    </tr>
  </thead>
  <tbody>
    <tr>
      <td><code>load_from_file()</code> returns an error.</td>
      <td>Verify the file path exists and is a supported format (<code>.ply</code> or <code>.spz</code>). Check the output log for missing required PLY properties.</td>
      <td><code>GaussianData::load_from_file</code></td>
    </tr>
    <tr>
      <td>Batch setter has no visible effect.</td>
      <td>Call <code>resize(count)</code> before calling <code>set_positions()</code> or other batch setters. The array length must match <code>get_count()</code>.</td>
      <td><code>GaussianData::resize</code></td>
    </tr>
    <tr>
      <td><code>query_octree()</code> returns an empty array.</td>
      <td>Call <code>build_octree()</code> after loading or modifying data. The octree is invalidated when storage changes.</td>
      <td><code>GaussianData::query_octree</code></td>
    </tr>
    <tr>
      <td>Runtime paint strokes disappear after scene reload.</td>
      <td>Call <code>commit_runtime_changes()</code> followed by <code>save_to_file()</code> to persist paint overlays to disk.</td>
      <td><code>GaussianData::commit_runtime_changes</code></td>
    </tr>
    <tr>
      <td>Animation methods return base values instead of animated values.</td>
      <td>Confirm that <code>set_animation_state_machine()</code> was called with a valid resource, <code>is_animation_enabled()</code> returns <code>true</code>, and <code>update_animation(delta)</code> is being called each frame.</td>
      <td><code>GaussianData::set_animation_state_machine</code></td>
    </tr>
  </tbody>
</table>
