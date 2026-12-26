# `.agentic/` - Agentic Control Plane

Machine-readable definitions for how AI coding agents work here, for any agent tool. The
text for people is in `docs/governance/agentic-engineering.md` and
`docs/governance/review-policy.md`.

| Path | Purpose |
| --- | --- |
| `policy.json` | Risk classes R0 to R3: roles, checks and evidence per class, and the path rules (unknown paths are R3). |
| `ownership.json` | Domains bound to paths; the basis for parallel work that does not overlap. |
| `schemas/`, `templates/` | Task contract, review result and milestone program, each with a filled-in template. |
| `programs/*.json` | Milestone programs. `continuation-2026-08.json` is closed; it stays only because the validator needs one concrete program. Do not take work from it. |
| `roles/*.md` | Mandate and hard limits per role. |

Validators are in `scripts/agentic/` (Python 3.11, standard library only), with tests in
`tests/agentic/`:

- `validate_repo_contract.py`: this directory is consistent. `validate_program.py`: programs.
- `classify_change.py`: risk class from the changed paths.
- `check_pr_contract.py`: a task contract against the diff; the higher class wins.
- `validate_review.py`: a review result against its schema.

What CI runs of this, and what is only process:
`docs/governance/agentic-engineering.md`, "What is enforced and what is process".

These files are canonical: never gitignore them, and never commit session IDs, transcripts
or scratch files here.
