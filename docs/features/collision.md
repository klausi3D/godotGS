# Collision

Splats have no surface that physics could touch. `GaussianSplatCollisionBaker` finds the surface the splats form and turns it into ordinary Godot shapes. Characters then walk on a scanned floor, balls bounce off a scanned wall, and a scanned crate falls over.

!!! tip "Use Jolt Physics"
    Set the project setting `physics/3d/physics_engine` to `Jolt Physics`. Characters walk well on both engines. But Godot Physics 3D lets rigid bodies shiver, and small balls hop, on every detailed trimesh, not only on baked ones.

!!! warning "Scope and limitations"
    - **One object at a time.** The baker takes a `GaussianSplatAsset`. A streamed `.gsplatworld` cannot be baked.
    - **From script only.** There is no import option and no editor button.
    - **The shape does not follow the splats.** It shows them as they were at the bake. Wind, effectors, animation, region overrides and changes to the splats while the game runs move or hide splats, not the shape. Today the only way to follow such a change is to bake again.

    Where you need exact control, model a simple mesh by hand and use it as the collision shape of a `StaticBody3D`.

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
| Bodies fall through holes in the floor | Raise `voxel_size`, or lower `alpha_threshold`. Close large gaps in the scan with a box shape. |
| Bodies shiver slightly and never sleep | Godot Physics 3D does this on every fine trimesh. Set the project setting `physics/3d/physics_engine` to `Jolt Physics`. |
| There is an invisible obstacle in the air | Raise `min_component_size` or `alpha_threshold`. |
| A small or fast body passes through a wall | A trimesh has no inside. Turn on `continuous_cd` on the body. |
| `ERR_OUT_OF_MEMORY` or `ERR_PARAMETER_RANGE_ERROR` | The capture contains huge or far away splats, such as a sky, or `voxel_size` is too small for its size. Crop it, or raise `voxel_size`. |
| `ERR_INVALID_DATA` | The asset is empty, or its splats form nothing solid at these settings. |

To see the shape in a running game, turn on **Debug > Visible Collision Shapes** in the editor.
