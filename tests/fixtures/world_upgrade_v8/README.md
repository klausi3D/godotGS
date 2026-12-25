# A project that world importer version 8 imported

`project.tar.gz` is what `tests/runtime/test_world_upgrade.gd` upgrades. An editor of version 8 wrote and imported everything in
it; nothing was edited afterwards.

- **Content:** three worlds of 300 splats, their `.import` files, a scene that shows them, and from `.godot` the imported files,
  the UID cache and the file cache. One world is normal, one marks a splat as an island, one has a splat whose scale is not
  finite.
- **File times:** the file cache refers to them, so the archive keeps them. Unpack it with a tool that restores them.
- **Producer:** `4.5.rc.custom_build.7ff3f5530`, Windows editor build of `7ff3f5530` (master `ea93c1ebf1e` with the world
  collision of #1793, which changes nothing in the importer), binary SHA-256
  `31f40e54e3081a43173a0eb1177fad96cb8d5e051f114af391c523cc1470f3e5`.
- **Archive SHA-256:** `86792560bdce97380ef008ac79b912b9d1c71c8301f40f13297c5ae7d6a9bb3d`.

How it was made: `python tests/runtime/capture_world_upgrade.py --importer-version 8 --godot <that binary>`. A new capture has other times and UIDs,
so other bytes.
