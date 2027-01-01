# GaussianSplatWorld3D API Reference

## Purpose
Use `GaussianSplatWorld3D` to render merged multi-asset Gaussian splat worlds from a `GaussianSplatWorld` resource in a `Node3D` scene (`GaussianSplatWorld3D` in `modules/gaussian_splatting/nodes/gaussian_splat_world_3d.h`).

## Payload Semantics

`GaussianSplatWorld3D` submits the actual payload carried by its `GaussianSplatWorld` resource. A `.gsplatworld` imported by the editor is a paged package (`paged_hlod`): it takes the HLOD route and reads its nodes from the file on demand. An uncompressed version 3 file loaded without the importer is `streamable_uncompressed`: it has a chunk payload source and no resident `GaussianData`. It is not drawn; import the file, or write a package with `GaussianSplatWorld.save_hlod_paged()`. Compressed `.gsplatworld`, `.gsplatcache`, the C++-only `ResourceFormatLoaderGaussianSplatWorld::load_resident()` (not exposed to GDScript), and direct PLY/SPZ instance imports are `resident_only`.

The node shows a configuration warning, and prints the same text once, when the HLOD route cannot draw its world: a world in the old streamable format, a streamed world without an HLOD tree, a world in memory that is too large for the automatic tree, or splats with an animation state machine. The first two are not drawn. The other two are drawn from memory, and only while no splat object is visible in the scene. See [Large worlds](../features/large-worlds.md#how-a-world-gets-onto-the-hlod-route).

Check `get_renderer().get_render_stats()` (a `GaussianSplatRenderer` shared by the Gaussian nodes of this `World3D`) for `payload_mode`, `payload_streamable`, `payload_source_active`, `resident_payload_active`, and `payload_resident_only_reason` to see where the splats come from. For the imported world above, `payload_mode` is `hlod_paged_v4`, the value of `GaussianSplatWorld.get_payload_mode()`, `payload_streamable` is `true`, and `total_splats` is the number of splats in its file.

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
      <td>Assign a merged world resource.</td>
      <td><code>set_world(world)</code></td>
      <td><code>GaussianSplatWorld3D::set_world</code></td>
    </tr>
    <tr>
      <td>Apply world data to the shared renderer.</td>
      <td><code>apply_world()</code></td>
      <td><code>GaussianSplatWorld3D::apply_world</code></td>
    </tr>
    <tr>
      <td>Remove world data and reset bounds.</td>
      <td><code>clear_world()</code></td>
      <td><code>GaussianSplatWorld3D::clear_world</code></td>
    </tr>
    <tr>
      <td>Configure quality and LOD parameters.</td>
      <td><code>set_lod_bias(bias)</code>, <code>set_max_render_distance(distance)</code>, <code>set_max_splat_count(count)</code></td>
      <td><code>GaussianSplatWorld3D::set_lod_bias</code></td>
    </tr>
    <tr>
      <td>Access the shared renderer instance.</td>
      <td><code>get_renderer()</code></td>
      <td><code>GaussianSplatWorld3D::get_renderer</code></td>
    </tr>
  </tbody>
</table>

## API
### Enums

`EditStatus`, what is drawn of the edits of a world in memory: see **Editing the splats of a shown world** below.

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
      <td><code>world</code></td>
      <td><code>GaussianSplatWorld</code></td>
      <td><code>set_world</code>, <code>get_world</code></td>
      <td>Resource containing merged Gaussian data, bounds, and static chunks.</td>
      <td><code>GaussianSplatWorld3D::set_world</code></td>
    </tr>
    <tr>
      <td><code>auto_apply_on_ready</code></td>
      <td><code>bool</code></td>
      <td><code>set_auto_apply_on_ready</code>, <code>is_auto_apply_on_ready</code></td>
      <td>When enabled, calls <code>apply_world()</code> automatically on <code>NOTIFICATION_READY</code>.</td>
      <td><code>GaussianSplatWorld3D::apply_world</code></td>
    </tr>
    <tr>
      <td><code>cast_shadow</code></td>
      <td><code>bool</code></td>
      <td><code>set_cast_shadow</code>, <code>is_cast_shadow</code></td>
      <td>Applies shadow casting setting to the render instance.</td>
      <td><code>GaussianSplatWorld3D::set_cast_shadow</code></td>
    </tr>
    <tr>
      <td><code>pick_layer</code></td>
      <td><code>int</code></td>
      <td><code>set_pick_layer</code>, <code>get_pick_layer</code></td>
      <td>Layers on which <code>GaussianSplatSceneDirector.intersect_ray()</code> finds this world. Default <code>1</code>; <code>0</code> lets rays pass through. Does not affect rendering.</td>
      <td><code>GaussianSplatWorld3D::set_pick_layer</code></td>
    </tr>
    <tr>
      <td><code>quality/lod_enabled</code></td>
      <td><code>bool</code></td>
      <td><code>set_lod_enabled</code>, <code>is_lod_enabled</code></td>
      <td>Toggles level-of-detail processing on the renderer.</td>
      <td><code>GaussianSplatWorld3D::set_lod_enabled</code></td>
    </tr>
    <tr>
      <td><code>quality/lod_bias</code></td>
      <td><code>float</code></td>
      <td><code>set_lod_bias</code>, <code>get_lod_bias</code></td>
      <td>Clamped to <code>0.1..4.0</code>. Higher values draw less detail at a distance and run faster.</td>
      <td><code>GaussianSplatWorld3D::set_lod_bias</code></td>
    </tr>
    <tr>
      <td><code>quality/max_render_distance</code></td>
      <td><code>float</code></td>
      <td><code>set_max_render_distance</code>, <code>get_max_render_distance</code></td>
      <td>Clamped to <code>&gt;= 0.0</code>. Suffix <code>m</code> in inspector.</td>
      <td><code>GaussianSplatWorld3D::set_max_render_distance</code></td>
    </tr>
    <tr>
      <td><code>quality/max_splat_count</code></td>
      <td><code>int</code></td>
      <td><code>set_max_splat_count</code>, <code>get_max_splat_count</code></td>
      <td>Clamped to <code>&gt;= 1000</code>.</td>
      <td><code>GaussianSplatWorld3D::set_max_splat_count</code></td>
    </tr>
    <tr>
      <td><code>rendering/frustum_culling</code></td>
      <td><code>bool</code></td>
      <td><code>set_use_frustum_culling</code>, <code>is_frustum_culling_enabled</code></td>
      <td>Applies immediately to renderer settings when the renderer is valid.</td>
      <td><code>GaussianSplatWorld3D::set_use_frustum_culling</code></td>
    </tr>
    <tr>
      <td><code>rendering/async_upload_enabled</code></td>
      <td><code>bool</code></td>
      <td><code>set_async_upload_enabled</code>, <code>is_async_upload_enabled</code></td>
      <td>Enables asynchronous GPU upload for world data.</td>
      <td><code>GaussianSplatWorld3D::set_async_upload_enabled</code></td>
    </tr>
    <tr>
      <td><code>rendering/opacity</code></td>
      <td><code>float</code></td>
      <td><code>set_opacity</code>, <code>get_opacity</code></td>
      <td>Clamped to <code>0.0..1.0</code>.</td>
      <td><code>GaussianSplatWorld3D::set_opacity</code></td>
    </tr>
    <tr>
      <td><code>tint</code></td>
      <td><code>Color</code></td>
      <td><code>set_tint_color</code>, <code>get_tint_color</code></td>
      <td>Colour the whole world is tinted with. Default white; no effect while <code>tint_strength</code> is <code>0</code>.</td>
      <td><code>GaussianSplatWorld3D::set_tint_color</code></td>
    </tr>
    <tr>
      <td><code>tint_strength</code></td>
      <td><code>float</code></td>
      <td><code>set_tint_strength</code>, <code>get_tint_strength</code></td>
      <td>How far <code>tint</code> replaces the world's colour, <code>0</code> to <code>1</code>. <code>set_tint(color, strength)</code> sets both.</td>
      <td><code>GaussianSplatWorld3D::set_tint_strength</code></td>
    </tr>
    <tr>
      <td><code>emission</code></td>
      <td><code>Color</code></td>
      <td><code>set_emissive</code>, <code>get_emissive</code></td>
      <td>Emission of the whole world, added after lighting. Default black.</td>
      <td><code>GaussianSplatWorld3D::set_emissive</code></td>
    </tr>
    <tr>
      <td><code>regions/&lt;name&gt;/&lt;value&gt;</code></td>
      <td><code>Color</code>, <code>float</code> or <code>bool</code></td>
      <td><code>set()</code>, <code>get()</code></td>
      <td>One value of one region: <code>tint</code>, <code>tint_strength</code>, <code>emission</code>, <code>opacity</code>, <code>wind_enabled</code>, <code>cast_shadow</code>, <code>highlight</code>. See <a href="../features/animation.md#animate-colour-glow-and-regions">Animate colour, glow and regions</a>.</td>
      <td><code>GaussianSplatWorld3D::_set</code></td>
    </tr>
  </tbody>
</table>

### Methods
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
      <td><code>apply_world()</code></td>
      <td>Ensures a renderer exists, then applies the current <code>GaussianSplatWorld</code> resource to the shared renderer, registering ownership and pushing quality/streaming settings.</td>
      <td><code>GaussianSplatWorld3D::apply_world</code></td>
    </tr>
    <tr>
      <td><code>clear_world()</code></td>
      <td>Unregisters the shared renderer, resets bounds to empty, and updates the render instance. The GPU data of the world is freed. The node's renderer stays and keeps the buffers it sorts with for the next world; free the node to get those back, too.</td>
      <td><code>GaussianSplatWorld3D::clear_world</code></td>
    </tr>
    <tr>
      <td><code>get_renderer()</code></td>
      <td>Returns the shared <code>GaussianSplatRenderer</code> instance for the node's World3D.</td>
      <td><code>GaussianSplatWorld3D::get_renderer</code></td>
    </tr>
    <tr>
      <td><code>get_edit_status()</code></td>
      <td>What is drawn of the committed edits of the world's splats, as an <code>EditStatus</code>.</td>
      <td><code>GaussianSplatWorld3D::get_edit_status</code></td>
    </tr>
  </tbody>
</table>

### Signals

- `edit_status_changed(status: int)`: `get_edit_status()` has another value.

## Examples
```gdscript
extends Node3D

@onready var world_node: GaussianSplatWorld3D = $GaussianSplatWorld3D

func _ready() -> void:
    var world_res := load("res://worlds/cityscape.gsplatworld") as GaussianSplatWorld
    world_node.set_world(world_res)
    world_node.set_lod_bias(1.5)
    world_node.set_max_render_distance(500.0)
    world_node.set_opacity(0.9)
    world_node.apply_world()
```

```gdscript
extends Node3D

## Clears the current world and applies a new one at runtime.
@onready var world_node: GaussianSplatWorld3D = $GaussianSplatWorld3D

func swap_world(new_resource: GaussianSplatWorld) -> void:
    world_node.clear_world()
    world_node.set_world(new_resource)
    world_node.set_async_upload_enabled(true)
    world_node.set_use_frustum_culling(true)
    world_node.set_max_splat_count(2000000)
```

### Switching between loaded levels

A World3D draws one splat world. If that one is hidden and another one is visible, the visible one takes over at the end of the
frame. Whether you show the new level or hide the old one first makes no difference.

```gdscript
func switch_level(old: GaussianSplatWorld3D, new: GaussianSplatWorld3D) -> void:
    new.show()
    old.hide()
```

- **Loading a level hidden saves loading the resource, not its first splats.** Only the world that is drawn has data on the GPU.
  A level that was loaded ahead still has to upload its first pages when it is shown. Until then the splat world is missing for
  some frames. Cover them, for example with a fade.
- The hidden level gives back its GPU memory and its streaming state. It keeps its resource, region overrides and changes made
  with `GaussianData.commit_runtime_changes()`, and it starts streaming again when it is shown.
- If only the drawn level is hidden and no other one is visible, everything stays loaded, and showing it again costs nothing.
- If both are visible, the one that holds the place stays, and a warning names both. That is the one that was drawn last, not
  the first one in the scene.
- **Hiding the drawn level gives its place away if another visible one waits**, even if you hide it for a single frame. Showing
  it again does not take the place back; it waits then.
- A level that was drawn before and is shown again within half a second after it was hidden must stay visible for half a second before it takes over.
  So two levels shown in turns in every frame do not rebuild their GPU data in every frame: one of them stays, and the frames of
  the other one have no splat world.
- `prepare_ray_query_region()` prepares the drawn world only. Rays do not hit hidden worlds.

### Editing the splats of a shown world

A game can change the splats of a world that is in memory (`GaussianSplatWorld.gaussian_data`): with
`GaussianData.commit_runtime_changes()` after `set_runtime_*` or `apply_brush_stroke()`, or with setters such as `set_opacities()`.

```gdscript
func scorch(world_node: GaussianSplatWorld3D, center: Vector3, radius: float) -> void:
    var data := world_node.world.gaussian_data
    data.apply_brush_stroke(world_node.to_local(center), radius, Color.BLACK, 1.0, 0.8)
    data.commit_runtime_changes()
```

- **A world without an HLOD tree of its own, up to 300,000 splats:** the node has a tree baked for it, and bakes a new one on a
  worker after an edit. Until that is complete, the world is drawn as it was before. That takes about as long as the first bake,
  1 to 2 seconds for 250,000 splats in a development build. All edits of a frame are in one bake. Edits during a bake are in the
  next one, so under steady edits the picture lags behind but keeps following.
- **A world with a tree from `GaussianSplatWorld.bake_hlod()`:** it is drawn as before the edit until you call `bake_hlod()` again.
- **A paged world**, which is what an import gives, has no `gaussian_data` and cannot be edited this way.
- Edits that are not committed are not drawn, and `save_hlod_paged()` refuses to write a world that has some.
- **Collision does not follow.** A collision shape baked from the splats stays as it is; bake it again after the edit.
- **A baked world that was edited** needs `bake_hlod()` before a second node can draw it on the HLOD route. Only a node that
  showed it before the edit still has the old state to draw, also if it left the route in between, for example with a scale that
  is not uniform. It keeps a copy of the splats for that.
- Colors are visible colors: `Color.BLACK` is black, whatever encoding the splats have.

`get_edit_status()` says what is drawn, and `edit_status_changed` when that changes. A cut to a distant view right after an
explosion can wait for it:

```gdscript
data.commit_runtime_changes()
while world_node.get_edit_status() == GaussianSplatWorld3D.EDIT_STATUS_UPDATING:
    await world_node.edit_status_changed
```

| Status | Meaning |
| --- | --- |
| `EDIT_STATUS_SHOWN` | The picture has all committed edits. |
| `EDIT_STATUS_UPDATING` | A worker bakes the new tree, or a new tree is not drawn yet. Also while another world assigned to the node is prepared. |
| `EDIT_STATUS_FAILED` | The bake was refused, or the renderer refused the new tree. A warning says so. The next edit, `bake_hlod()` or `apply_world()` tries again. A refusal by the renderer shows after two drawn frames, because a busy renderer is asked again first. |
| `EDIT_STATUS_NEEDS_BAKE` | The world has a tree of its own. Call `GaussianSplatWorld.bake_hlod()`. |
| `EDIT_STATUS_NOT_TRACKED` | The node draws no world in memory on the HLOD route. |

- The render stats `hlod_outdated_worlds` and `hlod_uncommitted_edit_worlds` count worlds whose picture lacks an edit.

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
      <td>World data does not appear after assigning a resource.</td>
      <td>Ensure <code>auto_apply_on_ready</code> is enabled, or call <code>apply_world()</code> manually after the node enters the tree.</td>
      <td><code>GaussianSplatWorld3D::apply_world</code></td>
    </tr>
    <tr>
      <td>Non-identity transform warning logged at startup.</td>
      <td>The world is not on the HLOD route, which is the only one that places it by its node. Place the <code>GaussianSplatWorld3D</code> node at the scene origin, or bring the world onto the HLOD route.</td>
      <td><code>GaussianSplatWorld3D::_apply_world_internal</code></td>
    </tr>
    <tr>
      <td>Warning that the node's transform has a non-uniform scale, a shear or a reflection.</td>
      <td>Select the node and press <strong>Bake Transform Into World...</strong> in the inspector, or call <code>bake_transform("res://new_file.gsplatworld")</code>. Until then the world ignores the transform while it is alone in the scene and disappears next to a visible splat object.</td>
      <td><code>GaussianSplatWorld3D::bake_transform</code></td>
    </tr>
    <tr>
      <td>A second <code>GaussianSplatWorld3D</code> in the same World3D does not render.</td>
      <td>A World3D draws one splat world at a time. A later one waits, with a warning that names both nodes, and is drawn as soon as the first is hidden, freed, leaves the tree or calls <code>clear_world()</code>. Several waiting worlds take turns in the order they came. The drawn world keeps its place when it is reparented inside its World3D, or cleared and set again in one go as in <code>swap_world()</code> above. A hidden world makes way for a visible one; see <a href="#switching-between-loaded-levels">Switching between loaded levels</a>. To draw two at once, put one into a <code>SubViewport</code> with its own World3D.</td>
      <td><code>GaussianSplatWorld3D::_register_shared_renderer</code></td>
    </tr>
    <tr>
      <td>The world node renders nothing although a resource is assigned.</td>
      <td>Verify the <code>GaussianSplatWorld</code> resource was exported with splat data (check the source <code>GaussianSplatContainer</code> merge result), and check <code>get_renderer().get_render_stats()</code> for <code>total_splats</code> and <code>payload_mode</code>.</td>
      <td><code>GaussianSplatWorld3D::_register_shared_renderer</code></td>
    </tr>
  </tbody>
</table>
