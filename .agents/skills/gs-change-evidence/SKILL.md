---
name: gs-change-evidence
description: Prepare a GodotGS change for review. Covers deriving the risk class, deciding which checks and runtime/GPU evidence it needs, writing honest PR notes, and avoiding evidence-integrity traps. Use before committing, opening a PR, or claiming that a check, perf gain or fix is proven.
---

# Change evidence and PR preparation

1. **Anchor.** Record the base SHA (`git merge-base HEAD origin/master`). A stacked PR states
   its base PR and base SHA.
2. **Classify.** `python scripts/agentic/classify_change.py --base-ref <base-sha>`. Paths that
   match no rule are R3.
3. **Run the class's `deterministic_checks`** from `.agentic/policy.json` (lanes and output
   control: `gs-build-test` skill) and collect its `evidence_requirements`. R3 also needs a
   design record before implementation.
4. **Pictures.** If the picture can change in one of the exhibits of GS-ROOM-1, or if the
   coordinator asks, get the before and after pictures of the room with the commands in
   `docs/governance/review-policy.md`, "Pictures". Look at them and write down in plain words
   what is different. Otherwise write why the exhibits stay the same.
5. **Prove that each new check can fail.** Revert the fix and show RED, restore it and show
   GREEN. Delete the check's wiring once and show RED. Before you write, extend or
   review a guard, read "Before you add a guard", "The question to ask" and "Required
   practices" in `docs/governance/evidence-integrity.md`.
6. **Fill in the PR template**, first of all what a player or a game developer will notice.

## Honesty rules

- "Did not run", "found nothing to check" and "passed" are three different results.
- A metric measures what its name says. CPU dispatch time is not GPU time.
- Never edit a baseline, threshold or gate manifest to get green.
- Commit no transcripts, session IDs, logs, pictures, `tests/output/` or local contracts.
