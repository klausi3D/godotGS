# CLAUDE.md

@AGENTS.md

## Claude Code

- Project skills (`gs-*`) load when relevant. Subagents: `gs-explorer` (read-only search)
  and `gs-verifier` (runs checks, edits nothing).
- A PreToolUse hook condenses plain `scons` and `tests/{ci,runtime}/run_*.py` output and
  writes the full log to `tests/output/agent_logs/`. For raw output, prefix the command
  with `GS_RAW_OUTPUT=1`.
