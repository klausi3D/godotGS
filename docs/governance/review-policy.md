# Review Policy

How a change is reviewed before it is merged. Roles and risk classes:
[agentic engineering](agentic-engineering.md).

## The four layers

1. **Deterministic checks.** Build, guards, targeted tests, runtime harness and, for R2 and
   up, GPU evidence. Commands: `docs/reference/build-test-ci.md`.
2. **Correctness review.** A reviewer with a fresh context judges the fixed `base..head`
   diff. What to check: `.agentic/roles/correctness-reviewer.md`.
3. **GPU and picture review (R2 and up, and every change of rendering).** A second reviewer
   looks at the pictures first, if there are any, then at the GPU side of the diff. What to check:
   `.agentic/roles/gpu-performance-reviewer.md`.
4. **The owner decides.** Only a human can waive a blocker, with a written reason on the PR.

In practice an agent writes the change, independent agent reviewers (Claude and Codex)
review it, and the owner merges it or delegates the merge. A delegated merge needs all required
checks green, and GS-COMBINED-1 equal to its known state on `master` if it ran: that gate is red
by design today, so compare it row by row and per variant. A row that is worse than on `master`
stops the merge. R2 and R3 changes need the owner's OK. No second human review is required
until a second human maintainer joins ([ADR](../architecture/adr-review-merge-policy.md)).

## Pictures

A PR shows the room GS-ROOM-1 before and after when the picture can change in one of the room's
exhibits (splat walls and curtain, lamps and shadows, glass, particles, character, level change),
whatever its risk class, or when the coordinator asks for it. Any other rendering PR says why
these exhibits stay the same and brings the evidence of its risk class.

**A run costs up to 45 minutes of the only GPU runner**, so take the pictures locally if you have
a GPU, and start the workflow once, on the final commit. `gs_room_1.yml` keeps the pictures for
30 days, so nobody has to upload or commit one:

```bash
gh workflow run gs_room_1.yml --ref <branch>
gh run list --workflow gs_room_1.yml --branch <branch> --json databaseId,headSha,url   # after
gh run list --workflow gs_room_1.yml --branch master --json databaseId,headSha,url     # before
gh run download <run> --name gs-room-1-<run>-1 --dir <before or after>
python tests/runtime/gs_room_1.py compare --before <before>/generated --after <after>/generated --out <result>
```

- "Before" is a run of `master` (nightly, or started with `--ref master`). If rendering changed
  on `master` between that run and your base, rebase or start a new run. A red run can still
  have the pictures; a run without them is "not run".
- The author looks at the pictures, links both runs in the PR and says in plain words what is
  different, or that nothing is.
- The GPU reviewer looks at the pictures **before** the diff and the author's text, and writes
  down what looks wrong. So whoever starts the review hands over only the branch and both
  commits; the commands above need no PR text. The reviewer reads that text last.
- With a GPU at hand, `gs_room_1.py capture --binary <godot> --out <dir>` makes the same
  pictures locally: both sets on one machine. Give the reviewer the two folders and drag the
  result into a PR comment in the browser. Say which GPU or software renderer drew them.
- **This repository is public.** Show only the generated room (`GS_ROOM_SCAN` empty, as in the
  workflow). Pictures of a real scan need the owner's OK for that scan.
- **Missing pictures are a `high` finding when an exhibit can change.** This is process: no CI
  check looks for the pictures or knows whether anyone looked at them.

## Findings

A review records the `base_sha` and `head_sha` it judged, the evidence it looked at and its
**blind spots**. Findings follow `.agentic/schemas/review.schema.json`; the format is a
convention, no PR has to carry a review file.

| Severity | Meaning |
| --- | --- |
| `blocker` | Must be fixed, or waived by a human, before merge. |
| `high` | Expected to be fixed; needs an explicit decision. |
| `medium` / `low` | Fix it or defer it on purpose. |
| `note` | Informational. |

`blocker` and `high` findings carry a concrete `required_action`.

## Rules

- **No voting.** A well-founded blocker stays open until it is fixed or a human waives it; a
  second approval does not clear it.
- **Reviewers do not implement, and verifiers do not fix.** They report.
- Whoever merges overlapping findings may not drop or downgrade a blocker.
- The review layers follow the risk class **derived from the diff**, not the class the
  author declares ([details](agentic-engineering.md#risk-classes)).
- **Untrusted fork code never runs on a persistent self-hosted runner.** A maintainer first
  moves the change to a branch of this repository. `tests/ci/test_release_builds_runner_trust.py`
  checks the fork guard only in `release_builds.yml` and `gs_combined_1.yml`; for any other
  workflow, check a new or changed self-hosted job in review.
- **Relaxing a gate or the runner trust boundary** needs a human's approval and an entry in
  [recorded relaxations](recorded-relaxations.md), with its cost and its way back.

## Repository enforcement

GitHub enforces less than this page asks for: 0 approving reviews and no code-owner review.
Layers 2 to 4, the owner's OK, the pictures and the blocker rules are upheld by reviewers and
by whoever merges. See
[what is enforced and what is process](agentic-engineering.md#what-is-enforced-and-what-is-process).
