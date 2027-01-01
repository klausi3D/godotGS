# Collision

Splats have no surface that physics could touch. `GaussianSplatCollisionBaker` finds the surface the splats form and turns it into ordinary Godot shapes. Characters then walk on a scanned floor, balls bounce off a scanned wall, and a scanned crate falls over.

There are two ways to use it:

- **Objects:** bake a `GaussianSplatAsset` into one shape.
- **Large worlds:** bake a paged `.gsplatworld` into tiles, and let `GaussianSplatCollision3D` load them around your characters.

!!! tip "Use Jolt Physics"
    Set the project setting `physics/3d/physics_engine` to `Jolt Physics`. Characters walk well on both engines. But Godot Physics 3D lets rigid bodies shiver, and small balls hop, on every detailed trimesh, not only on baked ones.

!!! warning "Scope and limitations"
    - **From script only.** There is no import option and no editor button.
    - **A captured floor can have holes that you do not see.** Check it before you let a character walk on it; see [Check the floor of a capture](#check-the-floor-of-a-capture).
    - **The shape does not follow the splats.** It shows them as they were at the bake. Wind, effectors, animation, region overrides and changes to the splats while the game runs move or hide splats, not the shape. Today the only way to follow such a change is to bake again.

    Where you need exact control, model a simple mesh by hand and use it as the collision shape of a `StaticBody3D`.

## Press a switch behind a splat wall

`GaussianSplatSceneDirector.intersect_ray()` tests the splats on the CPU without a collision shape. It combines opacity along the ray. A switch six metres away can be the first reported hit while a nearer part of the world is still loading. **Check `partial` before acting**, even on a hit. A partial miss is also inconclusive.

Call this function once per press with both endpoints in world coordinates. Put the wall and the switch on layers included in the query's pick mask.

```gdscript
extends Node3D

func try_press(origin: Vector3, endpoint: Vector3, button: GaussianSplatNode3D, lamp: OmniLight3D) -> bool:
	var director := Engine.get_singleton("GaussianSplatSceneDirector")
	var ray := GaussianSplatRayQueryParameters3D.create(origin, endpoint)
	var answer := GaussianSplatRayQueryResult3D.new()
	var hit: bool = director.intersect_ray(get_world_3d(), ray, answer)
	if answer.partial or not hit or answer.collider != button:
		return false
	lamp.visible = not lamp.visible
	return true
```

For a world with an HLOD tree, call `director.prepare_ray_query_region(get_world_3d(), region)` during level loading. Use a world-space `AABB` covering the interaction. While it returns `ERR_BUSY`, wait for the next frame and try again. On timeout or another error, keep the switch disabled. After `OK`, cast a fresh ray. A wall two metres away now blocks the switch. Remove the wall and the same ray can turn on the lamp.

A hit reports `rest_pose_only` because wind and sphere effectors move splats on the GPU. Ordinary physics shapes do not block this query. If a solid mesh can intervene, also cast a physics ray and compare the distances.

From a source checkout, run `tests/runtime/diagnose_splat_interaction.gd` with the command in its header. It checks the switch, the lamp state and an independently prepared world.

## Bake a floor or a wall

A trimesh follows the surface, with its holes and rooms. Use it for bodies that stand still.

```gdscript
extends StaticBody3D

@export var asset: GaussianSplatAsset

func _ready() -> void:
	var splats := GaussianSplatNode3D.new()
	splats.splat_asset = asset
	add_child(splats)

	var settings := GaussianSplatCollisionSettings.new()
	settings.voxel_size = 0.05
	var result := GaussianSplatCollisionBaker.bake_asset(asset, settings, GaussianSplatCollisionBaker.KIND_TRIMESH)
	if result.error != OK:
		push_error(result.error_message)
		return
	var collision := CollisionShape3D.new()
	collision.shape = result.shape
	add_child(collision)
```

The shape is in the same space as the splats. Give the `CollisionShape3D` and the `GaussianSplatNode3D` the same position and rotation.

### Captures that are not in meters

Many captures have arbitrary units. You may scale the `GaussianSplatNode3D`, uniformly, but physics bodies and their shapes should not be scaled. Scale the points of the shape instead, and choose `voxel_size` in the units of the capture:

```gdscript
extends StaticBody3D

@export var asset: GaussianSplatAsset
@export var splat_scale := 0.2 # What the GaussianSplatNode3D is scaled by.

func _ready() -> void:
	var settings := GaussianSplatCollisionSettings.new()
	settings.voxel_size = 0.05 / splat_scale # 5 cm in the game.
	var result := GaussianSplatCollisionBaker.bake_asset(asset, settings, GaussianSplatCollisionBaker.KIND_TRIMESH)
	if result.error != OK:
		push_error(result.error_message)
		return
	var shape: ConcavePolygonShape3D = result.shape
	shape.set_faces(Transform3D(Basis.from_scale(Vector3.ONE * splat_scale), Vector3.ZERO) * shape.get_faces())
	var collision := CollisionShape3D.new()
	collision.shape = shape
	add_child(collision)
```

A `KIND_CONVEX` shape works the same way, with its property `points`.

## Bake an object that moves

Use `GaussianSplatCollisionBaker.KIND_CONVEX` with a `RigidBody3D`. Godot's trimesh shape is made for static bodies only.

The result is one hull around all splats. Hollows are filled: a chair becomes a block. For such an object, split the capture into parts and bake each one, or add box shapes by hand.

## Save the shape

`bake_asset()` returns when the shape is ready, so it stops the game for that time. That is a few seconds for the objects below. The largest surface it accepts, about four million triangles before simplification, took 72 seconds and 0.9 GB of memory in a test, and 4 seconds with `max_simplify_error` at `0`. It cannot be cancelled. You can call it on a worker thread, for example with `WorkerThreadPool.add_task()`. Better still, bake once and save the result:

```gdscript
extends Node

func save_shape(result: GaussianSplatCollisionResult) -> void:
	if result.error == OK:
		ResourceSaver.save(result.shape, "res://crate_collision.res")
```

The same splats and settings give the same shape every time.

Examples with generated objects, measured in an optimized editor build on one Windows desktop. Real captures were not measured.

| Object | Splats | `voxel_size` | Trimesh bake | Triangles | Saved `.res` | Convex bake |
| --- | --- | --- | --- | --- | --- | --- |
| Statue, 2 m | 100,000 | 0.1 | 0.13 s | 5,900 | 0.2 MB | 0.18 s |
| Statue, 2 m | 500,000 | 0.05 | 0.7 s | 18,000 | 0.6 MB | 0.9 s |
| Statue, 2 m | 500,000 | 0.02 | 3.3 s | 112,000 | 3.8 MB | 1.1 s |
| Room, 8 × 8 × 3 m | 100,000 | 0.1 | 0.8 s | 7,800 | 0.3 MB | 0.3 s |
| Room, 8 × 8 × 3 m | 500,000 | 0.05 | 3.2 s | 22,500 | 0.8 MB | 1.7 s |

`ResourceSaver.FLAG_COMPRESS` makes the trimesh files 45 to 65 % smaller. A convex shape takes 2 KB or less.

## Walk on a large world

Bake once, for example from an editor script. The world has to be a paged one, which is what the editor makes of a `.gsplatworld` by default; see [Large worlds](large-worlds.md).

```gdscript
@tool
extends EditorScript

func _run() -> void:
	var world: GaussianSplatWorld = load("res://level.gsplatworld")
	var settings := GaussianSplatCollisionSettings.new()
	var result := GaussianSplatCollisionBaker.bake_world(world, "res://level.collision", settings)
	if result.error != OK:
		push_error(result.error_message)
```

The folder then holds one small file per 8 m cell and `collision.res`, which lists them. Keep the folder together, and bake again whenever the world changes. The earlier bake stays until the new one is complete. Your own files in the folder are not touched.

In the scene:

1. Add a `GaussianSplatCollision3D` as a child of the `GaussianSplatWorld3D`, and leave its transform at zero. It then has the right place and knows which world it belongs to. The world itself may be moved, turned and scaled uniformly.
2. Set `collision_world` to `res://level.collision/collision.res`.
3. Add the player and other bodies to `followers`. Tiles are loaded around these bodies, not around the camera.

For bodies that a script spawns, wait until their ground is there:

```gdscript
extends CharacterBody3D

@export var ground: GaussianSplatCollision3D

func spawn_at(point: Vector3) -> void:
	set_physics_process(false)
	var region := AABB(point, Vector3.ZERO).grow(4.0)
	var error := ground.prepare_region(region)
	while error == ERR_BUSY:
		await get_tree().physics_frame
		error = ground.prepare_region(region)
	global_position = point
	ground.add_follower(self)
	set_physics_process(error == OK)
```

If a body gets ahead of the loading, or its tile cannot be loaded, the node emits `follower_unsupported`. Stop the body there, and let it go on at `follower_supported`. Missing files and collision from another version of the world are also printed as errors and sent as `load_failed`.

Examples from a generated world of 64 × 64 m with 640,000 splats, on the same desktop. "Rough" means hills with 1 cm of noise. The last column is the longest physics tick while a character walks through at 8 m/s and tiles come and go; a frame at 60 FPS has 16.7 ms.

| Ground | `voxel_size` | Bake | In memory per m² | On disk per m² | Longest tick, Jolt / Godot Physics |
| --- | --- | --- | --- | --- | --- |
| Flat | 0.1 | 2 s | 79 bytes | 40 bytes | 2 ms / 4 ms |
| Rough | 0.1 | 3 s | 2.5 KB | 0.7 KB | 3 ms / 6 ms |
| Rough | 0.05 | 24 s | 29 KB | 8 KB | 8 ms / 30 ms |

So start with the default of 0.1 for worlds. On rough ground, 0.05 takes 12 times the memory, and the ticks get longer. On Godot Physics some of them miss 60 per second. The time goes into `move_and_slide()` on the dense triangles, so loading fewer tiles does not help. On Jolt it goes into adding tiles, and every tick stayed below 16.7 ms. Loading also takes longer: a character at 8 m/s always had its ground in time, but at 15 m/s the node reported `follower_unsupported`. If a tile has more than 20,000 triangles, the bake prints a warning. Then increase `voxel_size` or `max_simplify_error`.

!!! note "Exporting"
    Tiles are found by file name. If your export preset does not export all resources, add the collision folder to it.

## Check the floor of a capture

A path in a capture can look closed and still have no collision. From eye height you look along the ground, through many translucent splats one behind the other. The baker needs enough opacity in a single voxel, and a thinly captured floor does not have it.

On one real outdoor capture, the default settings left 91 % of a path without collision, and a character fell through again and again. Other voxel sizes did not help. With `alpha_threshold` at `0.25` there were fewer holes, but the character got stuck.

To check a floor, turn on **Debug > Visible Collision Shapes** and run the scene. Then walk every path that players can take.

Where the floor is missing, put a simple surface of your own below it:

1. Add a `StaticBody3D` with a `CollisionShape3D`.
2. For flat ground, give it a `BoxShape3D` whose top lies at the height of the visible ground. For slopes, turn the box, or model a low-poly mesh and use its trimesh shape.
3. Let the surface end where the real ground ends, so that holes and drops stay open.

If the baked shape sticks out of your surface and holds characters up, leave it out there: keep only your own surface, or put the two on different collision layers.

### Support just one path

Suppose you have checked that a flat path continues across a gap in the bake. In this example the missing stretch runs from X = 4 to 8 m and Z = 4 to 5 m. The baked ground at each end is 1 cm above Y = 0. A real opening beside the path must stay open.

1. Add a `StaticBody3D` named `ThinPathSupport` at `(6, -0.04, 4.5)`. Give it a `CollisionShape3D` at the local origin with a `BoxShape3D` of size `(4, 0.1, 1)`. The top of the box meets both ends at Y = 0.01 m.
2. Put the support alone on an unused collision layer, here layer 3. Clear its collision mask. Keep the baked world on layer 1. Enable layers 1 and 3 in the character's collision mask.
3. Walk across both joins. Cast rays down just inside and outside each edge using only layer 3. Only the inside rays should hit. With both layers enabled, check that the neighbouring opening still lets the character fall. Clear layer 3 in the character's mask to check the original bake again.

To try the example from a source checkout, run `tests/runtime/diagnose_splat_floor.gd` as described at the top of the script. With just `godot` or `jolt`, the diagnostic exits with code 1 when it reproduces the fall on the thin path. Append `dense` for the solid control or `patch` to test the weak path before and after adding the box. Both controls should exit with code 0 and still detect a fall in the real opening. The report keeps the original walk in `thin_unassisted` and the supported walk in `thin`. The box belongs to the scene and leaves the baked tiles unchanged.

## Settings

| Property of `GaussianSplatCollisionSettings` | Default | Meaning |
| --- | --- | --- |
| `voxel_size` | `0.1` | Detail of the shape, in the units of the asset. Surfaces lie within about half a voxel of the splats; a trimesh rounds sharp edges and corners by up to a voxel. Posts, table legs and other parts thinner than a voxel are kept, but may come out thinner than they are. Half the size gives up to four times the triangles. |
| `alpha_threshold` | `0.5` | The opacity splats must reach together to be solid. |
| `min_component_size` | `8` | Connected parts with fewer voxels are left out. This removes stray splats around a capture, but also a thin post that stands alone and is shorter than 80 cm. |
| `max_simplify_error` | `0.1` | How far simplification may move the surface of a trimesh, in voxels. `0` keeps every triangle. The surface also stands outside the splats by this much, and by at least 0.1 voxels: 1 cm at the default settings. |

## Troubleshooting

`result.error` is never `OK` without a shape, and `result.error_message` says what to change.

| Symptom | Fix |
| --- | --- |
| Bodies fall through holes in the floor | Raise `voxel_size`, or lower `alpha_threshold`. Support only verified stretches of missing floor with a box shape. Keep real openings clear. |
| `ERR_UNAVAILABLE` from `bake_world()` | The world was imported in the old format. The import log says why; see [Large worlds](large-worlds.md). |
| No collision after `GaussianSplatWorld3D.bake_transform()` | The splats have changed. Bake the collision of the new world, and reset the transform of the collision node. |
| A body falls through a large world | It is not in `followers`, or the output shows an error from `GaussianSplatCollision3D`. |
| The game stutters while walking through a large world | The tiles have too many triangles. Raise `voxel_size` or `max_simplify_error` and bake again. |
| Bodies shiver slightly and never sleep | Godot Physics 3D does this on every fine trimesh. Set the project setting `physics/3d/physics_engine` to `Jolt Physics`. |
| There is an invisible obstacle in the air | Raise `min_component_size` or `alpha_threshold`. |
| A small or fast body passes through a wall | A trimesh has no inside. Turn on `continuous_cd` on the body. |
| `ERR_OUT_OF_MEMORY` or `ERR_PARAMETER_RANGE_ERROR` | The capture contains huge or far away splats, such as a sky, or `voxel_size` is too small for its size. Crop it, or raise `voxel_size`. |
| `ERR_INVALID_DATA` | The asset is empty, or its splats form nothing solid at these settings. |

To see the shape in a running game, turn on **Debug > Visible Collision Shapes** in the editor.
