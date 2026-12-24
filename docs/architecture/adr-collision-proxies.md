# ADR: Collision shapes baked from splats

- **Status:** Accepted by the owner on 2026-12-24 (proposed 2026-12-23). See
  [Owner decision](#6-owner-decision).
- **Task:** CLN-SH04-1. Implements decision D-6b of
  [v1.0 scope for splat animation and collision](adr-v1-animation-collision-scope.md): "bake
  collision proxies at import".
- **Risk:** R3. New public API, and a new kind of file from K2 on. No engine, renderer or
  shader change.
- **Refs:** [#1399](https://github.com/klausi3D/godotGS/pull/1399),
  [#1784](https://github.com/klausi3D/godotGS/pull/1784) (K1).
- **Paths** are relative to `modules/gaussian_splatting/`.

## 1. Problem

Splats have no surface that physics could touch. `GaussianSplatSceneDirector.intersect_ray()`
answers picks and shots, but a body needs a shape to stand on. Without one, every scanned
scene needs hand-made collision.

## 2. Proposal

Bake ordinary Godot shapes from the splats, on the CPU, ahead of time. Physics never reads
splats at run time. The work comes in three packages.

### K1: one object, from script (#1784)

`GaussianSplatCollisionBaker.bake_asset(asset, settings, kind)` returns a
`ConcavePolygonShape3D` for static bodies or one `ConvexPolygonShape3D` hull for moving ones.

1. Each splat adds its optical depth to a sparse voxel grid. It is first widened by half a
   voxel. Real floors consist of very flat splats, which would otherwise slip between two
   voxel centres and leave holes.
2. Each voxel also records where the splats' surface runs through it. A voxel is solid when
   its opacity reaches `alpha_threshold` and that surface point lies inside it, so the
   widening does not thicken the surface.
3. The corners of the solid voxels' outer faces move onto the surface points. A slope is
   therefore flat, not a staircase.

- **Simplification:** meshoptimizer, which the engine already ships, with an error limit in the
  settings. Its own error does not see everything: the edge of a thin wall can shrink within
  the wall's plane at no cost. So the result is measured against the full surface, in both
  directions, or a doorway could get narrower. Where a point moved too far, that area stays as
  it was. If that does not suffice, the whole surface keeps its triangles, with a warning.
- **Two layers:** a thin floor has a layer of triangles on each side. Both stand outside the
  splats by the error limit and at least 0.1 voxels, 1 cm at the default settings. Without
  that, simplification lets the underside poke through the top, and on Godot Physics
  characters get stuck on it. The step also keeps posts and table legs that are thinner than a
  voxel; without it they collapse to a line and vanish, depending on where they stand.

The same splats and settings give the same bytes. A bake that finds nothing solid returns an
error with a message, never an empty shape.

### K2: a streamed world, in tiles

- **Source:** the finished paged world (V4 `.gsplatworld`), read through
  `GaussianSplatHlodPagedSource`. No tree is rebuilt. Parts taken out of the world, such as
  doors, are absent from its collision for the same reason they are absent from the world.
- **Tiles:** a fixed grid of 8 m cells in the world's own space. A tile is computed with a
  margin of neighbouring voxels, so two neighbours place their shared corners at identical
  coordinates. The line in which the surface crosses a border is simplified on its own, from
  numbers both tiles have, and then stays. Borders are closed without any stitching at run
  time.
- **Loading:** a node keeps the tiles around a list of bodies loaded, not those around the
  camera. An enemy behind the player needs a floor too. Files are read, decoded and cut into
  parts of at most 4,096 triangles on worker threads. The main thread attaches one part per
  physics tick, all of them to one static body; section 4 says why not one body per tile.
- **Failure:** a missing tile, or tiles baked from another version of the world, are reported
  as an error and by signal. The node can say whether a region is ready, so a game can wait
  before it spawns something there.

### K3: editor and import

An import option for objects, a bake button for worlds, and an export check. The import
option is off by default until bake time and size have been measured on real captures.

Follow-up: `GaussianSplatWorld3D.bake_transform()` makes a new world, so the collision below that
node no longer fits. Today the collision node reports this as an error and loads nothing.
`bake_transform()` could reset that node and rebuild its tiles itself.

## 3. Storage and size budget

| What | Where | Tied to its source by |
| --- | --- | --- |
| Object shape (K1, K3) | an ordinary `Shape3D` resource, saved by the user or, in K3, next to the import | the user, or the import system |
| World tiles (K2) | one resource per non-empty tile in a folder beside the world, plus one directory resource | `content_generation` of the V4 package, in the directory and in every tile |

Tiles are separate files, not pages of the world file. World pages follow the camera, and a
change to the world format would force every world to be rebuilt.

Unsimplified, K1 costs 36 bytes per triangle and keeps a layer of triangles on each side of a
thin wall. Measured: 3.1 MB for an 8 x 8 x 3 m room at 10 cm voxels, 12.3 MB at 5 cm. That is
too much for a world. The K2 budget:

- at most **1 KB per square metre** of flat floor at 10 cm voxels, against 14 KB before;
- simplification moves the surface by at most a quarter of a voxel;
- no frame longer than 16.7 ms because a tile is attached.

K2 has to report the measured values. Missing one of them reopens this section.

Measured on a generated 64 x 64 m world with 640,000 splats, one Windows desktop, at the default
settings:

| | Before simplification | After | Budget |
| --- | --- | --- | --- |
| Flat floor, 10 cm voxels | 14.6 KB per m2 | 79 bytes per m2 | met |
| Rough hills (1 cm noise), 10 cm voxels | 18.4 KB per m2 | 2.5 KB per m2 | none set |
| Room of 8 x 8 x 3 m, 5 cm voxels | 12.3 MB | 0.8 MB | none set |
| Surface against the splats | - | 0.1 voxels outside, then moved by at most 0.1 | met |
| Longest physics tick, 10 cm voxels | - | 5 ms (Jolt), 7 ms (Godot Physics) | met |
| Longest physics tick, rough hills at 5 cm | - | 12 ms (Jolt), 29 ms (Godot Physics) | **missed** on Godot Physics |

Real captures have not been measured.

**`PLY_CACHE_VERSION` (`io/ply_loader.cpp`) is not affected** and stays at 6. K1 and K2 neither
read nor write the PLY import cache, and K3 saves the shape as its own file, so the content of
a `.gsplatcache` does not change. If K3 stored shapes inside the cache instead, the version
would have to be raised, because older caches would be served without them.

## 4. Rejected options

- **Height field.** Smallest and fastest, but one height per point: no rooms, ceilings or
  overhangs. Scanned houses are the main case.
- **Shapes inside the world pages.** See section 3.
- **Physics directly on splats.** Would need a shape type of our own in both physics engines,
  which is an engine change, and would cost CPU time per contact.
- **One body per tile.** Tempting, because Jolt goes through every part of a body when one is
  added or removed, so on one body the cost grows with what is already loaded. Measured
  against it, with the same shapes on both sides:
    - On Jolt, balls jump at the borders between tiles. Jolt removes the ghost contacts at inner
      edges only within one body.

      | Ball on flat ground, Jolt | Highest above the ground, one body | One body per tile |
      | --- | --- | --- |
      | Radius 10 cm, 4 m/s | 1 cm | 6 cm |
      | Radius 10 cm, 12 m/s | 1 cm | **1.08 m** |
      | Radius 50 cm, 4 m/s | 1 cm | 2 cm |
      | Radius 50 cm, 12 m/s | 1 cm | 3 cm |

    - `add_collision_exception_with()` stops working, on both engines. It names the body of the
      node, and the tiles would have others.
    - Godot Physics gains nothing. Adding a part costs the same there however much is loaded.

  Characters walk the same way in both variants. Large parts solve the cost on Jolt instead:
  a quarter of the parts, and one rebuild per tick instead of four. With 200 dense tiles loaded,
  a tick that adds a part takes 5 ms instead of 17, and one that removes parts 4 instead of 14.
- **Hand-made collision only.** Works today and stays documented as the fallback, but does
  not scale to scanned worlds (rejected as C2 in the scope ADR).
- **Blocks instead of a moved surface.** Simple, but every slope becomes stairs.

## 5. Limits in v1.0

Shapes do not follow wind, effectors, region overrides or run-time edits. There are no soft
bodies and no automatic surface materials. Large gaps in a scan stay open and must be closed
by hand. An object gets a single convex hull, so hollows are filled.

## 6. Owner decision

- **Decided by:** the owner, 2026-12-24. Recorded here by the lane that wrote this ADR, as the
  coordinating agent passed it on.
- **Accepted:** this design. Collision comes from automatically baked meshes, and at import it
  is **off by default**.
- **Open, not part of the decision:** whether the import option is switched on by default once
  bake time and size have been measured on real captures.

**Rollback:** nothing depends on the shapes. The classes can be removed and saved K1 shapes
keep working, because they are plain Godot resources. World tiles would become unreadable and
can be deleted.
