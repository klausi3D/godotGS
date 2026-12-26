# Versioned Docs Site

## Purpose

Define the GitHub Pages publication pipeline for versioned Gaussian Splatting documentation.

## Stack

| Component | Tool |
| --- | --- |
| Static site generator | MkDocs + Material |
| Version publishing | mike |
| Source docs root | `docs/` |
| Public staging dir | `.site/public-docs/` |
| Pages target | `gh-pages` branch |
| Navigation order | `docs/.pages` via `mkdocs-awesome-nav` |

Canonical site URL defaults to `https://klausi3d.github.io/godotGS/` and can be overridden for forks or custom domains with `DOCS_SITE_URL`.

## Versioning Model

| Source ref | Published version path |
| --- | --- |
| `master` / `main` push | `/latest/` |
| `v*` tag push | `/<tag>/` (for example `/v1.2.0/`) |

Default root points to `latest` via `mike set-default latest`.

Repository setting requirement:

- GitHub Pages source must be configured to deploy from the `gh-pages` branch.

## Decision record: source content dates

Decision dated 2026-10-25. The page footer must report when its source content
last changed. Staged files under `.site/public-docs/` have no Git history;
querying those paths with the revision-date plugin can substitute the build
clock, including when `mike deploy` rebuilds the site.

`scripts/stage_public_docs.py` resolves the supplied source ref to one commit
and checks each original Markdown file against that commit's blob before rewriting
links. With complete Git history and matching content, it places the source
file's last content-change date in Material's `revision_date` metadata. Rebuilding,
an unrelated commit and a different SHA in rewritten links must preserve that
date. `mkdocs.yml` does not run a staged-path revision-date plugin.

Missing Git, an absent or unresolved ref, shallow history, untracked files and
generated or edited content that differs from the selected commit produce
no asserted date. Existing date metadata cannot bypass these checks. Staging
preserves other front matter and leaves source files unchanged; it never
substitutes a file modification time, the build clock or the repository's latest
commit date.

This date describes the page source. Measurement timestamps, evidence dates and
release publication dates retain their separate meanings and sources. A new
validated run can have a new measurement date even when its numbers are unchanged.
A documentation rebuild cannot create such a run.

Verification covers committed and unchanged files, unrelated commits, unreliable
history, front matter, link rewriting and a local `mike deploy` without `--push`.
Mutation checks must reject both incorrect date logic and removed staging
integration. The change retains the R3 reviews, CODEOWNER and human merge
requirements. Rollback reverts the isolated change without modifying evidence
data.

## Navigation Rules

- Keep `docs/.pages` as the source of truth for top-level section order.
- Use `index.md` for section landing pages. Do not use `README.md` for published section indexes.
- Root-level `docs/README.md` is excluded from the published site so `docs/index.md` remains the single docs homepage.
- Published URLs stay anchored to the folder path (`section/`), so renaming a section landing page from `README.md` to `index.md` does not require a redirect by itself.
- Add `redirect_maps` entries only when a page's published URL changes.

## Local Commands

```bash
python3 -m pip install -r docs/requirements.txt -r docs/requirements-site.txt
python3 scripts/build_docs_site.py --strict --ref "$(git rev-parse HEAD)"
python3 scripts/docs/release_acceptance.py
```

CI (`docs_pages.yml`) does not install the loose `>=` ranges above. It installs
`docs/requirements-lock.txt`, the full transitive set compiled from those two files,
exact-pinned and hashed, with `pip install --require-hashes`. To reproduce the CI
stack locally, install the lock the same way. After you change either input file,
regenerate the lock with the pip-tools command recorded in its header. Run it
with `PIP_CONFIG_FILE` set to the null device (`/dev/null`, or `nul` on
Windows), so a local extra index is never consulted. A lock compiled on Windows also pins `tzdata`, which
`mkdocs-git-revision-date-localized-plugin` requires only on Windows.

Dates are supplied during staging. Pass `--ref` (or set `GITHUB_SHA`) to select
the source commit; without one, staged pages have no asserted update date.
`ENABLE_GIT_DATES` is no longer used, including when the workflow sets it for
the preliminary build.

Equivalent Make targets:

```bash
make docs-site
```

## CI Pipeline

`.github/workflows/docs_pages.yml` has two jobs. Both run on GitHub-hosted
`ubuntu-latest`, install `doxygen` and install `docs/requirements-lock.txt` with
`pip install --require-hashes`.

### `docs-build`: the docs check

Runs on every pull request (no path filter), on the merge queue, on pushes and on
manual dispatch. It has a read-only token and never deploys. Steps, in order:

1. Generate docs artifacts:
   - `python3 scripts/build_documentation.py --engine-patch --engine-patch-summary-only || true`
   - `python3 scripts/build_documentation.py --all --no-engine-patch`
2. Fail if a committed generator output is stale (`git diff --exit-code`, plus a
   check for uncommitted new files) for `docs/api/gdscript_reference.md`,
   `docs/api/shader_reference.md`, `docs/reference/compatibility-matrix.md`,
   `docs/reference/project-settings.md`, `docs/assets/data/benchmark_latest.json`
   and `docs/assets/benchmarks/`. Fix a failure by running the second command
   above and committing the result. The project-settings generator takes its
   key set from `modules/gaussian_splatting/config/project_settings_manifest.json`
   and refuses to write the page when the manifest and the source registrations
   disagree. Separately, `tests/ci/check_project_settings_reference.py` (run by
   `run_module_tests.py --guard-only`, so also in the required
   `agentic-pr-gate`) fails when the page and the manifest list different keys.
   Not checked: the engine patch report,
   `docs/reports/documentation-*.md`, and the Doxygen output (not committed).
3. Stage public docs:
   - `python3 scripts/stage_public_docs.py --source docs --output .site/public-docs --repo-url https://github.com/<owner>/<repo> --ref <sha>`
4. Enforce media budgets:
   - `python3 scripts/check_docs_media_budget.py --root .site/public-docs --max-file-mb 25 --max-total-mb 250`
5. Validate the site:
   - `mkdocs build --strict --config-file mkdocs.yml`
6. Run the release acceptance script **report-only** (`continue-on-error`):
   - `python3 scripts/docs/release_acceptance.py`

   It currently fails on public orphan pages
   ([#1099](https://github.com/klausi3D/godotGS/issues/1099)). Its result does not
   block the job until that is fixed.

`docs-build` is a required status check on `master`, next to `agentic-pr-gate`: a PR
cannot merge until it passes. That is why the job has no path filter on
`pull_request` and no job-level `if:`: a required check must always report.

### `deploy`: publication

Runs only on pushes to `master`/`main` and `v*` tags that touch the docs, the
generators, the theme or the module sources (see the workflow's `paths:`), and on
manual dispatch. It has the only write token. It repeats steps 1, 3, 4 and 5 above,
without the freshness check and the release acceptance script, and then publishes:

- `mike deploy --push latest` and `mike set-default --push latest` from `master`/`main`
- `mike deploy --push <tag>` from a `v*` tag

`deploy` does not wait for `docs-build`. A stale committed generator output makes
`docs-build` fail, but the site still publishes the freshly regenerated output.

## Risk class of the docs site tools

`.agentic/policy.json` sorts the files behind this site into risk classes
([agentic engineering](../governance/agentic-engineering.md#risk-classes)).

**R1** (maintainer decision, [#1212](https://github.com/klausi3D/godotGS/issues/1212)):
these files decide what the site builds, so they are not R0. A required check covers each
one, or it cannot change what is published, so they are not R3.

- `mkdocs.yml` and `overrides/**`: `docs-build` builds with them. `overrides/**` may not
  contain script or active markup; `tests/ci/check_overrides_no_inline_script.py` enforces
  that in the guard lane and its docstring lists what it rejects. Script for the site lives in
  `docs/assets/javascripts/`, loaded through `extra_javascript`.
- `scripts/build_docs_site.py` is a local wrapper that no workflow runs.
  `scripts/docs/release_acceptance.py` only reports, and `deploy` does not run it.
- `docs/requirements*.txt` are the inputs of the lock file. No CI job installs them directly.

**R3**: no check would catch an added side effect, such as a use of the write token.

- Code that `deploy` executes with a write token: `scripts/stage_public_docs.py`,
  `scripts/docs/redirect_cpp_api_to_latest.py` (on `v*` tags),
  `modules/gaussian_splatting/tests/check_project_settings_manifest.py` (loaded by
  `scripts/generate_project_settings_reference.py`) and `docs/assets/javascripts/**`, which
  runs in readers' browsers. The tests check only the output of the two scripts, and the
  MkDocs build does not inspect the JavaScript.
- `docs/requirements-lock.txt`: `deploy` installs it with a write token in the git config. The
  hashes prove only that the packages are the ones the lock names.
- `scripts/check_docs_media_budget.py`, `scripts/build_documentation.py` and
  `scripts/docs/check_doxygen_output.py` match no rule and stay R3: no test checks them, and
  `docs-build` runs the PR's own copies.

## Release Acceptance

Run these checks before every publish candidate:

1. Stage and build the public docs tree:
   - `python3 scripts/build_docs_site.py --ref "$(git rev-parse HEAD)"`
2. Run the repository markdown link check:
   - `python3 scripts/docs/check_links.py docs README.md BUILDING.md CONTRIBUTING.md`
3. Run the release acceptance script:
   - `python3 scripts/docs/release_acceptance.py`

The script currently verifies the items below. CI runs it report-only until
[#1099](https://github.com/klausi3D/godotGS/issues/1099) is fixed, so a failure
does not block a PR or a publish:

- broken internal links
- public orphan pages in `.site/public-docs/`
- redirect target correctness from `mkdocs.yml`
- media budget across images and video
- missing alt text in staged public docs

## Manual QA Checklist

Usability paths:

- From the homepage, a new user can find `Installation`.
- From the homepage, a new user can find `First Run`.
- From the homepage, a contributor can find `Build / Test / CI Command Reference`.
- From the homepage, a reviewer can see the project-status box and reach `Compatibility Matrix`.

Visual QA:

- Desktop light mode: homepage and section cards look intentional and readable.
- Desktop dark mode: homepage still has correct contrast and hierarchy.
- Mobile: the drawer opens, the top-level nav is usable, and pages do not introduce page-level horizontal overflow.
- Tables: review `Compatibility Matrix` and `Build from Source` at mobile width for readable overflow handling.
- Cards: review homepage and section landing pages for wrapping at narrow widths.

Search QA:

- `install` should surface `Installation` first.
- `first run` should surface `First Run` first.
- `build test` should surface `Build / Test / CI Command Reference` first.
- `compatibility` should surface `Compatibility Matrix` first.

Release spot-check pages:

- Homepage
- Start Here landing page
- `Installation`
- `First Run`
- `Build from Source`
- `Compatibility Matrix`
- Reference landing page

## Engine patch report automation

- Generator: `python3 scripts/generate_engine_patch_report.py`
- Baseline config: `docs/reference/engine_patch_sources.yaml`
- Outputs (committed):
  - `docs/reference/engine-patch.md`
  - `docs/reference/engine-patch.json`

Operational policy:

- Keep `upstream_ref` pinned to a stable commit/tag in `engine_patch_sources.yaml`.
- Update that pin only as an explicit maintenance change.
- Generation is non-blocking in docs CI (`|| true` in workflow step).
- Use `--strict` locally/CI only when intentionally gating on report freshness.

## Public Scope

`scripts/stage_public_docs.py` leaves internal and historical material out of the
staged copy, so it is neither published nor searchable. The list is
`DEFAULT_EXCLUSIONS` in that script, with the reason for each entry next to it.
Patterns are paths relative to `docs/`, matched on whole path components: a
directory excludes everything beneath it, and a `**/` prefix matches at any depth.

| Excluded | Why |
| --- | --- |
| `docs/agent_memory/` | Legacy agent coordination memory; not a source of truth. |
| `archive/` at any depth (`docs/archive/`, `docs/reports/archive/`) | Superseded material. |
| `docs/reports/` | Point-in-time investigations, audits and documentation-coverage dumps. |
| `docs/programs/` | Agent work programs; live status is in GitHub issues. |
| `docs/architecture/gaussian-renderer-refactor-memory.md` | Working journal of the completed renderer refactor. |
| `docs/architecture/refactor-phase-runner.md` | How-to for that refactor's phase runner script. |
| `docs/architecture/gaussian-pipeline-unification-plan.md` | Refactor plan whose stages 0-3 landed; its current-state section is stale. |
| `docs/architecture/gaussian-pipeline-deprecation-deletion-plan.md` | Cleanup plan the code has since overtaken. |
| `docs/architecture/resolve_lighting_redesign_spec.md` | Design proposal, not implemented. |
| `docs/architecture/tier2_cluster_culling_spec.md` | Unimplemented spec; no cluster-culling code exists. |

The files stay in the repository. Excluding at stage time, and not with the MkDocs
`exclude_docs` option, keeps inbound links working: a relative link from a
published page to a file that was not staged is rewritten to a GitHub `blob`/`tree`
URL when `--repo-url` and `--ref` are set, as they are in CI. `exclude_docs` would
stage the file and leave the link unchanged, so the published link would point at a
page that does not exist; `mkdocs build --strict` reports that only at `INFO` level
and still passes. Staging fails if an entry matches no file, so a renamed
or deleted file forces the list to be updated.

The generated architecture pack (`docs/architecture/generated/`) is published but
not in the navigation. Its pages set `search: exclude: true` in their front matter,
so they do not appear in site search. `scripts/generate_architecture_diagrams.py`
does not write that front matter; keep it when you regenerate the pack.

The published MkDocs config enables instant navigation, top tabs, sticky tabs, section indexes, navigation path breadcrumbs, and footer next/previous links on the staged docs tree.

## Doxygen Inclusion

`docs/Doxyfile` writes C++ API HTML for `modules/gaussian_splatting` (excluding
`tests/`) to `docs/api/cpp`. Its paths are relative to the directory doxygen runs
in, which is the repository root when `scripts/build_documentation.py` runs it. The
output is gitignored, generated in both CI jobs and copied into the staged docs.
Only the `latest` docs version publishes it (about 3,800 files and 45-55 MB). When
the deploy job publishes a `v*` tag version,
`scripts/docs/redirect_cpp_api_to_latest.py` replaces the staged `api/cpp` tree
with one page at `api/cpp/html/index.html` that redirects to the same path under
`latest`, so the C++ API link in `api/index.md` still resolves there. The Doxygen warning log goes to
`doxygen-warnings.log` in the repository root (gitignored), outside the published
tree. When `doxygen` is not
installed locally, `build_documentation.py` skips this step.
