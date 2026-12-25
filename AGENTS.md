# AGENTS.md - GodotGS

Rules for every AI agent and human in this repository. Details live in the linked
pages and in the nested `AGENTS.md` files, which refine these rules for their folder
and never weaken them. Read the nested file before you edit a folder.

GodotGS is a **fork of the Godot engine**. Almost all project work is in
`modules/gaussian_splatting/`. Treat everything else as upstream Godot.

## The goal

The product is a splat renderer that a game can ship with. The yardstick is GS-ROOM-1,
one room with lamps that switch, glass, particles, a character and a level change, best seen
with a real scan (`python tests/runtime/gs_room_1.py play --binary <godot>` opens it; needs
numpy). Green checks do not count as progress if the room looks wrong.

- **Every task says what a player or a game developer will notice**, or why it is needed
  although nobody will.
- **A PR that changes rendering shows before and after pictures of the room**, or says
  why no picture can change. The author looks at them and says in plain words what is
  different. How: [review policy](docs/governance/review-policy.md#pictures).
- **Once a week the owner plays the room for ten minutes** and files the "Playtest"
  issue form. That list sets the next week's work, before new features. Agents never fill
  the form in; a week without a form means "not played", not "nothing wrong".

No CI check enforces these three points.

## Open work

Pick work in this order:

1. Bugs labelled `priority:P0`, and what looked wrong in the last playtest.
2. Half-done work: finish or close it. The current one is the removal of the chunk route, with
   every step it needs, scale steps included
   ([ADR](docs/architecture/adr-one-route-many-producers.md), section 12.6.4).
3. Everything else.

Limits:

- At most one large project at a time. Large means: more than three PRs, or replacing the
  route or the file format of splats. A bug fix is never a large project.
- Outside step 2, nothing new on scale (bigger worlds, more splats) while a `priority:P0` bug
  or an issue labelled `release blocker` is open.
- Only the owner can override this, in writing. Where an accepted ADR schedules work
  differently, ask the owner before the next large step.

## Repository map

| Path | What it is |
| --- | --- |
| `modules/gaussian_splatting/` | The module. `renderer/` and `shaders/` have their own `AGENTS.md`. |
| `tests/` | CI guards, runtime harness, benchmarks, tests. Own `AGENTS.md`. |
| `.github/workflows/` | CI, including self-hosted runners. Own `AGENTS.md`. |
| `.agentic/` | Risk policy, ownership, contracts and roles, machine-readable. |
| `.claude/`, `.codex/`, `.agents/skills/` | Tool adapters. `.agents/skills/` mirrors `.claude/skills/`; a test enforces it. |
| `docs/agent_memory/` | Legacy, not a source of truth. Live status is in GitHub Issues. |
| `servers/`, `scene/`, `core/`, `editor/`, `platform/`, `drivers/`, `main/` | Upstream Godot. Highest risk: keep the delta small, justify it, get maintainer (CODEOWNER) review, add no `AGENTS.md` there. |

## Read on demand

Read only the section you need:

- [Contribution standards](docs/governance/contribution-standards.md) (short; before your
  first commit) and [build, test and CI](docs/reference/build-test-ci.md). These two win
  when docs conflict.
- [Agentic engineering](docs/governance/agentic-engineering.md): roles, task contracts,
  risk classes, what CI enforces and what is only process.
- [Review policy](docs/governance/review-policy.md): when you review or prepare a PR.
- [Evidence integrity](docs/governance/evidence-integrity.md): before you write or review
  a guard or a test.
- [`ARCHITECTURE.md`](modules/gaussian_splatting/ARCHITECTURE.md): the subsystem map.

## Context economy

- Many sources are 1.5k to 7k lines. Search for the symbol, then read 100 to 200 lines
  around it. Never read a large file whole.
- Search in `modules/gaussian_splatting/` or `tests/`, not in the whole tree.
  [`.ignore`](.ignore) hides translations, `thirdparty/`, reports and legacy memory;
  `rg --no-ignore-dot` overrides it.
- Let only failures, summaries and the tail of a build or test reach you
  (`scripts/agentic/condense_output.py` keeps the full log). Search full logs.
- Give wide searches and long check runs to a subagent that returns a summary.
- Do not use `docs/agent_memory/`, `docs/reports/`, `*.gen.h` or `.site/` for current facts.

## Compact instructions

When a conversation is summarized, keep: the task and its limits; worktree, branch and
base SHA; every modified file; each command with its exit code and outcome (pass, fail,
not run); open blockers and questions. Drop file contents and logs that can be read again.

## Working rules

- **One task, one branch, one worktree.** No unrelated work, no wider scope without a new
  task. Never revert or clean up uncommitted work of others.
- **Anchor to a base.** Record the base SHA; review and evidence are judged on the fixed
  `base..head` diff. A stacked PR states its base PR and base SHA.
- **Reviewers and verifiers change no code.**
- **The owner owns the merge.** Agents merge only when the owner has delegated it and CI is
  fully green ([ADR](docs/architecture/adr-review-merge-policy.md)). They never dismiss a
  review blocker; it stays open until it is fixed or a human waives it with a reason.
- **Never weaken a guard, baseline, threshold or gate to make a check pass.**
- **Absence of a signal is never a passing signal.** "Did not run", "could not run",
  "found nothing to check" and "passed" are different results. Ask what a failure would
  have to look like for the check to see it; if it could not, the check is no evidence.
- **No new guard script** unless it would have caught a defect that really happened; the PR
  names the issue. Extend an existing guard first
  ([rule](docs/governance/evidence-integrity.md#before-you-add-a-guard)).
- **Evidence follows risk.** The classes R0 to R3 are in
  [agentic engineering](docs/governance/agentic-engineering.md#risk-classes).
- **Commit no agent leftovers**: transcripts, session IDs, scratch notes, local contracts.
