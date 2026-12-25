# GitHub Repository Settings

These are the repository rules that back the [review policy](review-policy.md).
They must be configured **manually** by a maintainer in the GitHub UI / rulesets —
nothing in this repo changes them automatically, so this page is hand-written and
can drift from the live API. It is therefore split into what has been **observed
live** and what is still **intended**.

## Live state for `master` (observed 2026-08-14, re-read 2026-10-01 and 2026-10-08)

Read back with `gh api repos/klausi3D/godotGS/branches/master/protection`, twice and
byte-identical; the required context was additionally confirmed to be a real,
completed check-run on PR #881, so it is not a phantom name in the settings. A
re-read on 2026-10-01 (`gh api .../branches/master/protection` and
`gh api repos/klausi3D/godotGS/rulesets`) returned the same values. By 2026-10-08
the maintainer had added `docs-build` as a second required context; the re-read that day
(`gh api .../branches/master/protection/required_status_checks`) returned both
contexts, each bound to the GitHub Actions app (`app_id` 15368), and `docs-build` is a
real, completed check-run on PR #1207. The other rows were unchanged.

| Setting | Live value |
| --- | --- |
| Required status checks | `["agentic-pr-gate", "docs-build"]` — two contexts |
| Require branches up to date (`strict`) | `false` |
| Enforce for administrators | `true` |
| Require conversation resolution | `true` |
| Required approving reviews | `0` |
| Require review from Code Owners | `false` |
| Dismiss stale approvals | `true` |
| Force pushes / branch deletion | blocked |
| Rulesets | none |

Earlier revisions of this page said `master` had **no required status checks** and
that `agentic-pr-gate` was merely intended. That was false, and stale in the
dangerous direction: it invited "nothing is enforced anyway" reasoning
(`GS-AUDIT-DOC-003`).

Two consequences worth stating plainly:

- `agentic-pr-gate` and `docs-build` (`docs_pages.yml`) are the **only** required
  checks. Every GPU, runtime, visual and release lane is advisory at the merge
  boundary.
- Because `enforce_admins` is `true`, a broken edit to
  `.github/workflows/agentic_pr_gate.yml` blocks **every** merge in this repository,
  including the fix for itself. Change that workflow in the smallest possible
  increments, and confirm the gate is green on the PR that changes it.

### What the required gate does and does not enforce

- **Enforced.** The agentic control plane is consistent, and the AGENTS.md
  hierarchy and the `docs/governance/*` pages it lists exist
  (`validate_repo_contract.py --strict-hierarchy`; existence only, not content);
  the `tests/agentic` suite; the documentation link check; the GPU-free
  `run_module_tests.py --guard-only` lane; and the **risk class derived from the
  PR's own diff** — an unresolvable base ref fails the check instead of degrading to
  a different diff, and an empty changed-path set classifies as
  `classification.default_unclassified` (R3), not R0.
- **Published, not enforced.** The derived class's `evidence_requirements` and
  `deterministic_checks` are written to the job summary so the merging human sees,
  for example, that an R2 change owes runtime/GPU evidence. CI does **not** verify
  that the evidence was produced.
- **Not enforced at all.** Per-PR **scope** (`owned_paths` / `forbidden_paths`) and
  evidence contracts. `check_pr_contract.py` runs in CI only as a self-test against
  the shipped fixture `.agentic/templates/task.json`, because this repository has no
  per-PR contract source: a task-contract instance is a local agent artifact, and
  [`AGENTS.md`](../../AGENTS.md) forbids committing those. Choosing a source — a
  PR-body block or a committed contract file — is the **Phase-2 contract-source
  ADR**, tracked separately and deliberately not part of the change that closed the
  gaps above.

## Next required check: `GS-COMBINED-1` (not required today, must not be set yet)

`GS-COMBINED-1 Gate` (`.github/workflows/gs_combined_1.yml`) renders the game scene and judges it. It has never
passed (661 runs up to 2026-12-25). This section says what has to be true before it may block merges, and how to switch
it on then.

**The name to require is `GS-COMBINED-1`**, with app GitHub Actions (`app_id` 15368). It is the `name:` of the status
job. The job's id, `gs-combined-1`, is not a check: requiring it blocks every merge, because nothing ever reports it.
The jobs `GS-COMBINED-1 GPU execution (self-hosted Linux GPU)` and `Build optimized editor for GS-COMBINED-1
(self-hosted CPU)` must not be required either: GitHub counts a skipped job as passed.

All of this must be true first:

1. The owner has decided the three rows that cannot become green by themselves (2026-12-25; the reasons are in
   `tests/runtime/gs_combined_1_expectations.json`):
   - S1 asks for a lamp shadow drawing in every frame, but Godot keeps a lamp's shadow. Without a new rule it stays red.
   - A6 compares colours in pixels that show two surfaces. Without a new rule it stays red.
   - V1 (split screen) has no job. It must be built, or taken out of the required version.
2. The gate is met in both variants on `master` in five nightly runs in a row (proposed number): `gate_met` is `true` and
   the expectations file blocks nothing. No limit and no rule was changed without the owner's written decision; the
   decisions of point 1 are such decisions.
3. The path filter under `on: pull_request` is gone. Today a PR outside those paths gets no status at all and would wait
   forever. A hosted job in the same workflow decides instead whether the gate must run. If that decision fails, the gate
   runs.
4. That job does not take over today's path list, because the list misses code that the gate runs: for example
   `interfaces/` and `compute/` of the module, the shadow code in `servers/rendering/` and
   `tests/runtime/gs_runtime_report.gd`. It lists the paths that cannot change the picture instead (such as `docs/`). The
   status passes with "not applicable" only if every changed file is on that list; any other file runs the gate.
5. The owner accepts what else it blocks. A draft PR and a PR from a fork are red by design. If the build runner or the
   GPU runner is off, no PR that needs the gate can merge, not even one that repairs the runner, because
   `enforce_admins` is `true`.

Then the owner changes one setting: **Settings -> Branches -> `master` -> Edit -> Require status checks to pass before
merging -> search `GS-COMBINED-1` -> source GitHub Actions -> Save changes**. Or on the command line, which adds the check
and keeps the two others:

```bash
gh api -X POST repos/klausi3D/godotGS/branches/master/protection/required_status_checks/contexts \
  -f 'contexts[]=GS-COMBINED-1'
gh api repos/klausi3D/godotGS/branches/master/protection/required_status_checks --jq .checks
```

The second command must list `agentic-pr-gate`, `docs-build` and `GS-COMBINED-1`, each with `app_id` 15368. To switch it
off again, send the first command with `-X DELETE`. Update the table above and the "reported, not required" notes in
`.github/workflows/README.md` and [review policy](review-policy.md) in the same change.

## Settings as code (Phase 2)

This page is hand-written, which is exactly how `GS-AUDIT-DOC-003` happened: the
protection was configured after the doc was written and nothing derived the claim
from the live API. Exporting branch protection as code, or adding a scheduled job
that diffs the live API against this page, is a deliberate **Phase-2** item and is
not part of the change that corrected these claims. Until it exists, treat
`gh api repos/<owner>/<repo>/branches/master/protection` as the source of truth and
this page as a dated observation.

## Branch protection / ruleset for `master` — still intended

Only the bullets in this section are **not** live. Each names the API field it
corresponds to, so the claim can be checked against
`gh api repos/klausi3D/godotGS/branches/master/protection` rather than believed.

- **Require at least one approving review from a human maintainer** —
  `required_pull_request_reviews.required_approving_review_count` is `0` today, so
  the PR requirement below is satisfied by a PR with no approval at all.
- **Require review from Code Owners** (`.github/CODEOWNERS`) —
  `require_code_owner_reviews: false` today. The precondition is met:
  `.github/CODEOWNERS` is on `master` and assigns `@klausi3D` to every path it lists,
  so enabling the setting would take effect at once. Until a maintainer enables
  it, CODEOWNERS only names owners and blocks nothing. Decide one thing before
  enabling it: `@klausi3D` is the only owner, GitHub does not let a PR author
  approve their own PR, and `enforce_admins` is `true`. A PR opened from the
  owner's account (which includes agent PRs pushed with that account) could then
  merge only after a second code owner is added to `.github/CODEOWNERS` and
  approves it.
- **Require branches to be up to date** before merging (or use the merge queue) —
  `strict: false` today. No merge queue is configured either
  (`required_merge_queue` absent, `rulesets: []`), so nothing currently sends a PR
  through the `merge_group` event.

### Already live, listed so the intended set stays complete

- **Require a pull request before merging** — `required_pull_request_reviews` is
  present, so direct pushes to `master` are refused.
- **Dismiss stale approvals** when new commits are pushed —
  `dismiss_stale_reviews: true`.
- Required status checks `agentic-pr-gate` (`Agentic PR Gate / agentic-pr-gate` in
  the PR UI) and `docs-build` (`Docs Pages (Versioned) / docs-build`), required
  conversation resolution, admin enforcement, and blocked
  force pushes/deletions — see the table above.

Two of the bullets in this section were themselves wrong when this page was
rewritten: "require a pull request" and "dismiss stale approvals" were filed as
*intended* while the same `gh api` call showed both live. A hand-written page
reproduces `GS-AUDIT-DOC-003` as fast as it corrects it, which is the argument for
the Phase-2 settings-as-code item above.

## Risk-class escalation

- **R3 changes** (Godot-engine delta outside the module, persistence/file formats,
  release/security workflows, public API/compat) require **two approvals** and a
  design record (ADR / design-change issue) before implementation. **None of this
  is enforced today.** Required approvals are `0` and code-owner review is off, so
  CODEOWNERS ownership of the sensitive paths does not block anything, and no check
  looks for the design record. GitHub rulesets cannot encode "risk class"
  directly, so even with both settings above enabled, the second approval for R3
  stays a maintainer-enforced convention checked at review time. The
  `agentic-pr-gate` check publishes the derived class; it never fails a PR for
  being R3.

## Runner trust boundary

- Keep the fork guard on every self-hosted job (see
  `.github/workflows/README.md`). Do not add a ruleset or automation that runs
  fork PR code on a persistent self-hosted runner, and never enable a
  `pull_request_target` privileged checkout.

## Code scanning

- CodeQL runs as an advanced-setup workflow, `.github/workflows/codeql.yml`
  (weekly + `workflow_dispatch`, GitHub-hosted), since the CI diet (maintainer
  approval 2026-11-07). GitHub's CodeQL **default setup** must be switched off
  (Settings -> Code security -> Code scanning) once that workflow is on `master`;
  GitHub refuses advanced-setup uploads while default setup is enabled.

## Emergency bypass

- `enforce_admins` is `true`, so an admin cannot merge past a failing required
  check from the PR page; a bypass means changing the protection settings. Do that
  only for a genuine emergency. Any bypass
  must be recorded (PR comment or incident note) with the reason and a follow-up
  to restore normal flow. Bypass is never the routine path.

## Notes

- Required-check names must match the job's reported check name exactly; if the
  gate's workflow/job name changes, update the required-checks list here and in the
  ruleset.
