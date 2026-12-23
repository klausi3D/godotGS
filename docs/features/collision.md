# Collision

Splats have no surface that physics could touch. `GaussianSplatCollisionBaker` finds the surface the splats form and returns it as an ordinary Godot shape. Characters then walk on a scanned floor, balls bounce off a scanned wall, and a scanned crate falls over.

!!! warning "Scope and limitations"
    - **One object at a time.** The baker takes a `GaussianSplatAsset`. A streamed `.gsplatworld` cannot be baked.
    - **From script only.** There is no import option and no editor button.
    - **The shape does not follow the splats.** Wind, effectors, animation and region overrides move or hide splats, not the shape.

    For a large world, or where you need exact control, model a simple mesh by hand and use it as the collision shape of a `StaticBody3D`.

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
	var result := GaussianSplatCollisionBaker.bake_asset(asset, settings, GaussianSplatCollisionBaker.TRIMESH)
	if result.error != OK:
		push_error(result.error_message)
		return
	var collision := CollisionShape3D.new()
	collision.shape = result.shape
	add_child(collision)
```

The shape is in the same space as the splats. Give the `CollisionShape3D` and the `GaussianSplatNode3D` the same transform, and do not scale either of them.

## Bake an object that moves

Use `GaussianSplatCollisionBaker.CONVEX` with a `RigidBody3D`. Godot's trimesh shape is made for static bodies only.

The result is one hull around all splats. Hollows are filled: a chair becomes a block. For such an object, split the capture into parts and bake each one, or add box shapes by hand.

## Save the shape

`bake_asset()` returns when the shape is ready, so a large object stops the game for that time. Bake once and save the result:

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
| Statue, 2 m | 100,000 | 0.1 | 0.15 s | 8,400 | 0.3 MB | 0.23 s |
| Statue, 2 m | 500,000 | 0.05 | 0.8 s | 36,000 | 1.2 MB | 1.2 s |
| Statue, 2 m | 500,000 | 0.02 | 1.0 s | 228,000 | 7.8 MB | 1.3 s |
| Room, 8 × 8 × 3 m | 100,000 | 0.1 | 0.23 s | 90,000 | 3.1 MB | 0.31 s |
| Room, 8 × 8 × 3 m | 500,000 | 0.05 | 1.2 s | 359,000 | 12.3 MB | 1.6 s |

`ResourceSaver.FLAG_COMPRESS` makes the trimesh files about 60 % smaller. A convex shape takes 2 KB or less.

## Settings

| Property of `GaussianSplatCollisionSettings` | Default | Meaning |
| --- | --- | --- |
| `voxel_size` | `0.1` | Detail of the shape, in meters. Surfaces lie within about half a voxel of the splats; a trimesh rounds sharp edges and corners by up to a voxel. Half the size gives about four times the triangles. |
| `alpha_threshold` | `0.5` | The opacity splats must reach together to be solid. |
| `min_component_size` | `8` | Connected parts with fewer voxels are left out. This removes stray splats around a capture. |

## Troubleshooting

`result.error` is never `OK` without a shape, and `result.error_message` says what to change.

| Symptom | Fix |
| --- | --- |
| Bodies fall through holes in the floor | Raise `voxel_size`, or lower `alpha_threshold`. Close large gaps in the scan with a box shape. |
| Bodies shiver slightly and never sleep | Godot Physics 3D does this on every fine trimesh. Set the project setting `physics/3d/physics_engine` to `Jolt Physics`. |
| There is an invisible obstacle in the air | Raise `min_component_size` or `alpha_threshold`. |
| A small or fast body passes through a wall | A trimesh has no inside. Turn on `continuous_cd` on the body. |
| `ERR_OUT_OF_MEMORY` or `ERR_PARAMETER_RANGE_ERROR` | The capture contains huge or far away splats, such as a sky. Crop it, or raise `voxel_size`. |
| `ERR_INVALID_DATA` | The asset is empty, or its splats form nothing solid at these settings. |

To see the shape in a running game, turn on **Debug > Visible Collision Shapes** in the editor.
