# Animation

Use an `AnimationPlayer`, a `Tween` or a script to change splat properties on screen.
Use ordinary transform tracks to move, rotate or scale a `GaussianSplatNode3D`.
For a lamp, animate the emission of just the bulb and leave the housing unchanged.

## Animate colour, glow and regions

`GaussianSplatNode3D` and `GaussianSplatWorld3D` have three properties for the whole object and one set of properties per region. All of them can be keyed in the `AnimationPlayer`, changed by a `Tween`, edited in the inspector (group **Recolor**, section **Regions**) and are saved with the scene.

| Property | Type | Effect |
| --- | --- | --- |
| `tint`, `tint_strength` | `Color`, `float` | Replaces the object's colour, `0` not at all, `1` completely. |
| `emission` | `Color` | Adds colour in linear light, even in shadow. It does not light nearby objects. |
| `regions/<name>/tint`, `/tint_strength`, `/emission` | as above | The same for one region. |
| `regions/<name>/opacity` | `float` | `0` removes the region and its shadow. |
| `regions/<name>/wind_enabled`, `/cast_shadow`, `/highlight` | `bool` | See `GaussianSplatRegionOverride`. |

The renderer accepts emission components above `1`, but clips the splat
image to the range 0–1 before compositing. A brighter value can reach
saturation sooner. It cannot produce an HDR highlight above white
([#1910](https://github.com/klausi3D/godotGS/issues/1910)).

In the editor, select the node, open the animation and press the key icon next
to the value. This script fades a region from black emission to orange and back.

```gdscript
extends Node3D

# Needs a GaussianSplatNode3D "Lamp" whose asset has a region "red", and an AnimationPlayer.
func _ready() -> void:
	var animation := Animation.new()
	animation.length = 1.0
	animation.loop_mode = Animation.LOOP_PINGPONG
	var track := animation.add_track(Animation.TYPE_VALUE)
	animation.track_set_path(track, ^"Lamp:regions/red/emission")
	animation.track_insert_key(track, 0.0, Color.BLACK)
	animation.track_insert_key(track, 1.0, Color(1, 0.5, 0))
	var library := AnimationLibrary.new()
	library.add_animation("glow", animation)
	$AnimationPlayer.add_animation_library("signals", library)
	$AnimationPlayer.play("signals/glow")
```

Rules worth knowing:

- **A region follows the object until you set a value.** After `regions/red/emission` is set, the region `red` keeps its own glow and still takes `tint` from the object. Reverting the value in the inspector, or `set("regions/red/emission", null)`, makes it follow the object again. The same holds for a track and for a `RESET` key: once one has written a value, the region owns it until you set `null`.
- **Instances.** An instance or an inherited scene can give back a value that its base scene sets; that is saved with it.
- **The methods and the properties are the same values.** `set_tint()` and `set_region_override()` keep working. One difference: `set_region_override()` hands over a whole resource, so that region then follows the object in nothing.
- **Names, not numbers.** `get_region_names()` lists the names the asset's manifest has. A value keeps its name when a new bake gives the region another ID. If the asset has no region of that name, the value is kept, has no effect, and the node shows a configuration warning.
- **Regions without a name.** A PLY file can give its splats a `region_id` column, but no names. Such a region is addressed by its number, for example `regions/3/tint`, and appears in the inspector once a value is set.
- **Hiding.** Key `visible` of the node, as for every `Node3D`; it also hides the child nodes. A script that wants to hide only the splats calls `set_hidden()`. A region goes with `opacity` at `0`.
- **Two names for the glow.** The properties are called `emission`, as in Godot's materials. The method `set_emissive()` and the property `emissive` of `GaussianSplatRegionOverride` are older and keep their name.
- **Colons.** An animation path separates its parts with `:`. A region whose name contains one can be set from a script, but not by a track.
- **Cost.** A changed value updates 32 bytes per region in an existing table. An object without overrides has no extra work.
- **Worlds.** `GaussianSplatWorld3D` has the same properties. Its regions come from `GaussianSplatWorld.metadata`, key `regions`. Islands that were cut out of a world are nodes of their own and do not follow its regions.

## Splat objects on physics bodies

A `GaussianSplatNode3D` can be a child of a `RigidBody3D`, `CharacterBody3D` or `AnimatableBody3D`, like a mesh. Bodies move in physics ticks. If frames are drawn more often than that, turn on the project setting `physics/common/physics_interpolation`: Godot then draws every object between its last two ticks, and splat objects follow in the same frame, including their shadow and wind. A `GaussianSplatWorld3D` (a moving platform) and a `SphereEffector3D` (a player who bends grass) follow in the same way.

- After moving a body in one jump, call `reset_physics_interpolation()` on it. Otherwise it is drawn sliding to the new place.
- `GaussianSplatSceneDirector.intersect_ray()` uses the pose of the last physics tick, as Godot's own physics queries do. A fast object can be drawn up to one tick behind the place where it is hit.
- A hidden `SphereEffector3D` still acts, but steps from tick to tick, because Godot does not interpolate hidden nodes.
- A `GaussianSplatWorld3D` follows its node only on the HLOD route and with a uniform scale; see [large worlds](large-worlds.md).

## Per-splat keyframes

!!! warning "Deprecated"
    `GaussianAnimationStateMachine` supplies samples to scripts only. Attaching
    it to `GaussianData` does not move splats on screen. Use the node or region
    tracks above for visible animation. See the [animation decision](../architecture/adr-v1-animation-collision-scope.md#animation-revised-d-6a-2026-12-24).

If an existing project reads clips, advance playback with `update(delta)`
and sample the current clip. For example, a script can read the first
splat's position from an already playing clip with a position track.

```gdscript
func read_position(anim: GaussianAnimationStateMachine, delta: float) -> Vector3:
	anim.update(delta)
	return anim.sample_position(0)
```

- `switch_to_clip_delayed()` switches in one step after the delay. It does not cross-fade.
- To keep the clips with the splats, pass the state machine to
  `GaussianSceneSerializer.save_scene()` and `load_scene()` for a `.gsf` file.
  Saving the resource with `ResourceSaver` alone loses the clips.
- A state machine attached to a world's in-memory data prevents the world
  from joining the [HLOD route](large-worlds.md#how-a-world-gets-onto-the-hlod-route).
  If your script no longer needs it, clear it with
  `data.set_animation_state_machine(null)` on the `GaussianData`.
