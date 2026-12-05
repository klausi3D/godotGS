# Security Policy

## Supported versions

godotGS is alpha software and publishes nightly prereleases only. Security fixes go to
`master` and ship in the next nightly. Older nightlies are not patched.

| Version | Supported |
| --- | --- |
| `master` and the latest `nightly-YYYYMMDD` prerelease | Yes |
| Older nightlies | No |

Upstream Godot code at the repository root follows the
[Godot security policy](https://github.com/godotengine/godot/security/policy).
If a problem also affects stock Godot, report it to Godot as well.

## Reporting a vulnerability

Please do **not** open a public issue for a security problem.

Report it privately through GitHub: open the repository's **Security** tab and choose
**Report a vulnerability**. Include:

- what is affected (file format, importer, renderer, build or release tooling);
- the commit or nightly you tested;
- steps or a minimal file that reproduces it;
- what an attacker could achieve.

Untrusted input reaches godotGS mainly through imported `.ply`, `.spz` and `.gsplatworld`
files, so malformed-file crashes and memory-safety problems in those loaders are in scope.

Replies and the status of a fix are kept in the private report thread. The project is
maintained by a small team, so a fix can take time.
