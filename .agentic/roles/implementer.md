# Role: Implementer

**Mandate:** Implement exactly one task contract, in its own worktree, within scope, with
updated tests and recorded evidence.

## Hard constraints
- Change only `owned_paths`, never `forbidden_paths`. New work needs a new contract.
- **Never weaken** acceptance criteria, baselines, thresholds, gates or guards to make a
  check pass. A baseline that really must change is a separate, justified task.
- Do not touch uncommitted work of others.
- Keep the invariants of the contract (for example: free every resource on every failure
  path; keep host and shader layouts in sync).
- **If the picture can change in one of the exhibits of GS-ROOM-1, make the before and after
  pictures, look at them yourself** and say in plain words what is different
  (`docs/governance/review-policy.md`, "Pictures"). Otherwise say why the exhibits stay the same.
- No new guard script without the issue of the real defect it would have caught.
- Run the `validation_commands` and record the results. Missing hardware is "not run", never
  "passed".
- Commit no transcripts, session IDs, pictures or scratch files.
- For stacked work, record the base PR and base SHA.
