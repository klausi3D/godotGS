# API stability

GodotGS is an alpha. **There is no API stability promise.**

Every GDScript-facing name this module registers may change or be removed in any
release, including a patch release, **without a deprecation period** and without a
migration shim. This is policy for the public alpha (maintainer decision, 2026-09-27),
not an omission. Some renamed project settings have kept a read-only alias, as the
[migration notes](../reference/gaussian-project-settings-migration.md) describe, but
that is not a commitment, and the next rename or removal may skip it. A deprecation
lifecycle begins at v1.0, for the surface classified `public` then, together with the
stability promise the [release acceptance bar](../governance/release-acceptance-bar.md)
describes in §7.

This covers all classes registered in `modules/gaussian_splatting/register_types.cpp`,
their methods, properties and signals, the engine singletons
`GaussianSplatManager` and `GaussianSplatSceneDirector`, and every project setting
under `rendering/gaussian_splatting/`. See the [project settings reference](../reference/project-settings.md)
for individual keys.

It also covers the on-disk formats. A project saved or imported with one release may not
open, may not import, or may not render the same way under the next.

## What `publicness` in the settings manifest means right now

Use `modules/gaussian_splatting/config/project_settings_manifest.json` for the
inventory in the version you run. Look up the exact key first. If it omits
`publicness`, use the family with the longest matching prefix.

During the alpha, `public` is a proposed classification for v1.0. It carries
no stability guarantee. Check `test_coverage` separately. The value
`inventory_only` records the key without verifying its effect.

## What to do about it

- **Pin the release you build against.** Do not track nightlies in a project you care
  about.
- **Keep the source `.ply` for every asset you import.** Re-importing is the supported way
  to move an asset across releases; the cache sidecar is not a migration format.
- **Expect to fix scripts when you upgrade.** Breaking changes are listed in the release
  notes; there is no compatibility layer.

If you need a stable surface, wait for v1.0. The shape of the promise it will carry is
described in [the release acceptance bar](../governance/release-acceptance-bar.md), §7.

## Related

- [Known public alpha limitations](known-public-alpha-limitations.md) — what ships broken,
  deliberately.
- [Compatibility matrix](../reference/compatibility-matrix.md) — which platforms are
  validated, and how far.
- [Project settings reference](../reference/project-settings.md).
