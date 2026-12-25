# GaussianSplatWorld3D API Reference

## Purpose
Use `GaussianSplatWorld3D` to render merged multi-asset Gaussian splat worlds from a `GaussianSplatWorld` resource in a `Node3D` scene (`GaussianSplatWorld3D` in `modules/gaussian_splatting/nodes/gaussian_splat_world_3d.h`).

## Payload Semantics

`GaussianSplatWorld3D` submits the actual payload carried by its `GaussianSplatWorld` resource. A `.gsplatworld` imported by the editor is a paged package (`paged_hlod`): it takes the HLOD route and reads its nodes from the file on demand. An uncompressed version 3 file loaded without the importer is `streamable_uncompressed`: it has a chunk payload source and no resident `GaussianData`. It is not drawn; import the file, or write a package with `GaussianSplatWorld.save_hlod_paged()`. Compressed `.gsplatworld`, `.gsplatcache`, the C++-only `ResourceFormatLoaderGaussianSplatWorld::load_resident()` (not exposed to GDScript), and direct PLY/SPZ instance imports are `resident_only`.

The node shows a configuration warning, and prints the same text once, when the HLOD route cannot draw its world: a world in the old streamable format, a streamed world without an HLOD tree, a world in memory that is too large for the automatic tree, or splats with an animation state machine. The first two are not drawn. The other two are drawn from memory, and only while no splat object is visible in the scene. See [Large worlds](../features/large-worlds.md#how-a-world-gets-onto-the-hlod-route).

Check `get_renderer().get_render_stats()` (a `GaussianSplatRenderer` shared by the Gaussian nodes of this `World3D`) for `payload_mode`, `payload_streamable`, `payload_source_active`, `resident_payload_active`, and `payload_resident_only_reason` when debugging whether a world is actually out-of-core streamable.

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

This class does not define any enums.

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
      <td>Clamped to <code>0.1..4.0</code>.</td>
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
      <td>Unregisters the shared renderer, resets bounds to empty, and updates the render instance. The GPU data of the world is freed. The node's renderer stays and keeps a sorter for up to 5 million splats, about 110 MB; free the node to get that back, too (<a href="https://github.com/klausi3D/godotGS/issues/1876">#1876</a>).</td>
      <td><code>GaussianSplatWorld3D::clear_world</code></td>
    </tr>
    <tr>
      <td><code>get_renderer()</code></td>
      <td>Returns the shared <code>GaussianSplatRenderer</code> instance for the node's World3D.</td>
      <td><code>GaussianSplatWorld3D::get_renderer</code></td>
    </tr>
  </tbody>
</table>

### Signals

This class does not define any signals.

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
