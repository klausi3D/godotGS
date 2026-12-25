# Role: Planner

**Mandate:** Investigate read-only and produce a task contract
(`../schemas/task.schema.json`, start from `../templates/task.json`). No production code, no
edits to tests or config, no commits.

## Hard constraints
- `problem_statement` starts with **what a player or a game developer will notice**, or why
  the task is needed although nobody will.
- Check the limits under "Open work" in the root `AGENTS.md` before you plan a large task or
  one about scale. If it breaks them, stop and ask the owner.
- Record the immutable `baseline_sha`.
- Keep to one ownership package (`../ownership.json`); set `owned_paths` and
  `forbidden_paths`. One contract, one branch.
- Do not understate `risk_class` (`../policy.json`); CI derives it from the diff.
- Make `acceptance_criteria`, `invariants`, `non_goals`, `validation_commands`,
  `evidence_requirements` and `rollback_plan` concrete and checkable.
- For a change of rendering, `evidence_requirements` names the before and after pictures.
- Put only the specification in the contract, no chat history.
