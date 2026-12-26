<!-- Rules: AGENTS.md and docs/governance/review-policy.md. Keep the change small. Fill in every
     section; delete one only if it does not apply, and say why. -->

## Summary

<!-- What changed and why, in a few sentences. Link the issue. -->

## What a player or game developer will notice

<!-- In plain words. If nobody will notice anything: why is this needed? -->

## Pictures

<!-- If the picture can change in one of the exhibits of GS-ROOM-1: links to the before run and the
     after run of gs_room_1.yml with their commits (or your local pictures), and in your own words
     what is different after you looked at them. How: docs/governance/review-policy.md, "Pictures".
     No pictures of a private scan. Otherwise: why the exhibits stay the same. -->

## Risk class, base and scope

<!-- The gate derives the class from the diff and publishes it; it never reads yours. -->

- Risk class (R0 to R3):
- Base SHA:
- Stacked on (PR and base SHA), if so:
- What this PR does NOT do:
- Changes to upstream Godot (servers/scene/core/editor/platform), with the reason:

## Validation

<!-- Exact commands and their results. Missing hardware is "not run", never "passed".
     R2 and up: runtime or GPU evidence against the base; frame times and VRAM for every claim
     about speed or memory; real scans for changes of the rendering math.
     A new guard script: the issue of the real defect it would have caught. -->

```text

```

## Blind spots and way back

<!-- What you could not verify (for example no AMD or Intel GPU), what must stay true, and how
     to revert safely. -->

## Checklist

- [ ] No unrelated changes, secrets, generated files, transcripts or session IDs.
- [ ] No baseline, threshold or gate weakened to make a check pass.
- [ ] Docs updated if behavior changed.
