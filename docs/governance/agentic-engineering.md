# Agentic Engineering

How AI coding agents work here: one agent plans, one implements, deterministic checks and
independent reviewers verify, and the owner decides the merge. The goal and the working
rules are in [`AGENTS.md`](../../AGENTS.md). The machine-readable mirror of this page is
`.agentic/` (`policy.json`, `ownership.json`, schemas, templates, roles), validated by
`scripts/agentic/`.

## Roles

Each role is a separate context. The full prompts are in `.agentic/roles/`.

| Role | Mandate | May change code? |
| --- | --- | --- |
| **Planner** | Investigates read-only and writes the task contract. | No |
| **Implementer** | Implements one task in its own worktree, within scope. | Yes, in scope only |
| **Verifier** | Runs checks and reports results, skips included. | No |
| **Correctness reviewer** | Judges the fixed diff for correctness. | No |
| **GPU/performance reviewer** | Judges the pictures first, then the GPU side of the diff. | No |

## Task contracts

Work starts from a task contract, not from a chat transcript. It says what a player or a
game developer will notice, or why the task is needed although nobody will, and names the
problem, base SHA, risk class, owned and forbidden paths, non-goals, invariants, acceptance
criteria, validation commands, evidence and a way back. Template:
`.agentic/templates/task.json`; schema: `.agentic/schemas/task.schema.json`. A filled-in
contract is a local file and is never committed; the issue form "Agent Task" has the same
fields.

Parallel work needs its own worktree per implementer and paths that do not overlap
(`.agentic/ownership.json`).

A milestone program (`.agentic/programs/`, schema `program.schema.json`, checked by
`scripts/agentic/validate_program.py`) orders issues by dependency. It is no status tracker
and authorizes no merge. No program is active: the one in the folder is closed.

## Risk classes

`scripts/agentic/classify_change.py` derives the class from the changed paths with the rules
in `.agentic/policy.json`:

- Each path takes the highest class among the rules it matches, and the PR the highest class
  among its paths.
- **A path that matches no rule is R3**, for example `.gitignore` or an unlisted script. So
  is an empty set of changed paths. A rename counts as its old and its new path.
- A diff that touches `.agentic/policy.json` or `classify_change.py` is always R3; the rest
  of `.agentic/` and `scripts/agentic/` is R0.
- Tools of the docs site have their own rules, explained in
  [docs site](../development/docs-site.md#risk-class-of-the-docs-site-tools).

| Class | Scope | Required process |
| --- | --- | --- |
| **R0** | Docs and agentic governance only. | Deterministic checks and one review. |
| **R1** | Local module or test change with no GPU, persistence or engine risk. | Guards, targeted tests, correctness review; [pictures](review-policy.md#pictures) and GPU review too if rendering changes. |
| **R2** | Renderer, shaders, compute, GPU sort, streaming, performance, VRAM. | R1, plus runtime or GPU evidence, GPU review and the owner's OK. |
| **R3** | Engine delta outside the module; persistence and file formats; release and security workflows; public API and compatibility; any unclassified path. | ADR before implementation, independent agent reviews (Claude and Codex) and the owner's OK; no second human review until a second human maintainer joins ([ADR](../architecture/adr-review-merge-policy.md)). |

The "Required process" column is policy. CI enforces only that the class can be derived.

## What is enforced and what is process

The live settings of `master` are the source of truth
(`gh api repos/klausi3D/godotGS/branches/master/protection`);
[GitHub settings](github-settings.md) has the last reading.

**Enforced by tooling** (a PR cannot merge while these fail):

- A pull request, resolved conversations, no force push, no deletion of the branch.
- `agentic-pr-gate`: the automation-validator tests and the workflow contract check,
  `validate_repo_contract.py --strict-hierarchy`, the `tests/agentic` suite, the link check
  and `run_module_tests.py --guard-only`. It derives the risk class from the PR's own diff
  with the **base** copies of the classifier and the policy (#1167) and fails if it cannot. It
  publishes the class and the evidence it asks for in the job summary, but never fails a PR
  for its class.
- `docs-build`: fails on stale generated docs, broken links, the media budget or a strict
  MkDocs error. Its release-acceptance step only reports.

**Process only** (reviewers and whoever merges uphold it):

- Every review, the owner's OK, design records, pictures and other evidence. With 0 required
  approvals a PR without any review merges once the two checks are green, its conversations
  are resolved and no "Request changes" review is open. Such a review holds the PR until the
  reviewer approves or it is dismissed, but the owner is the only collaborator and cannot
  request changes on a PR from their own account. Anyone with write access can resolve a
  thread, so a resolved thread does not prove that the reviewer agreed. `.github/CODEOWNERS`
  names owners and blocks nothing.
- The class an author declares, path scope, and task and review contracts.
  `check_pr_contract.py` and `validate_review.py` run in CI only against the shipped
  templates, because no PR carries a contract (`GS-AUDIT-TEST-001`). Where a contract could
  come from is left to a later ADR.
- The goal, the weekly playtest, the limit on open work and the rule for new guards.
- Separate roles, one task per branch, recorded base SHAs, stated stacks.
- The merge itself: nothing stops an account with write access, or an agent that uses one,
  from merging a green PR.
- Not weakening guards, baselines or thresholds. Some guards may only shrink their
  exceptions, but no general check exists.
