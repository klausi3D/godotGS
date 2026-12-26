---
name: gs-review
description: Review a GodotGS diff as an independent correctness or GPU/performance reviewer. Works on a fixed base..head diff, reports structured findings and changes no code. Use when asked to review a PR, branch or commit range in this repo.
---

# Independent review (GodotGS)

What to check is in the role prompt. Read the one for your role:

- `.agentic/roles/correctness-reviewer.md`
- `.agentic/roles/gpu-performance-reviewer.md` (R2 and up, and every change of rendering)

The rules on findings, blockers and pictures are in `docs/governance/review-policy.md`.

## How

1. **GPU review: open the before and after pictures first**, before the diff and before the
   PR text, and write down what looks wrong. The policy page says how to get them without the
   PR text. No pictures and no sound reason: `high`.
2. Fix the range with `git diff --stat <base>..<head>`, then read file by file with
   `git diff <base>..<head> -- <path>`. Do not load a large diff at once.
3. Read the code around a hunk in windows: search first, then a bounded range.
4. Compare the claimed commands with the class's checks in `.agentic/policy.json`. Are lanes
   that did not run labelled "not run"?

Do not edit files and do not chase style. Flag what affects correctness, the picture, the
stated requirements, evidence integrity or scope.

## Output

Use the format of `.agentic/schemas/review.schema.json`: `base_sha`, `head_sha`, the evidence
you looked at, blind spots, and findings with severity `blocker|high|medium|low|note`.
`blocker` and `high` need a concrete `required_action`. Cite `path:line` and quote at most a
few lines per finding.
