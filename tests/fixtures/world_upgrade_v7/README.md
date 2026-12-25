# A project that world importer version 7 imported

`project.tar.gz` is what `tests/runtime/test_world_upgrade.gd` upgrades. An editor of version 7 wrote and imported everything in
it; nothing was edited afterwards.

- **Content:** three worlds of 300 splats, their `.import` files, a scene that shows them, and from `.godot` the imported files,
  the UID cache and the file cache. One world is normal, one marks a splat as an island, one has a splat whose scale is not
  finite.
- **File times:** the file cache refers to them, so the archive keeps them. Unpack it with a tool that restores them.
- **Producer:** `4.5.rc.custom_build.c296dc56d`, Windows editor build of master `c296dc56d`, binary SHA-256
  `fe673218874b0770a230667d4a8f19e93b2c646de0261d053bddbd129148d6ab`.
- **Archive SHA-256:** `82bf067fb805c41550c675ec44b58177f5dcf21b110930a9310c8cc2cd3f5f5c`.

How it was made: `python tests/runtime/capture_world_upgrade.py --importer-version 7 --godot <that binary>`. A new capture has other times and UIDs,
so other bytes.
