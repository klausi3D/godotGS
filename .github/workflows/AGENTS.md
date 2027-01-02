# AGENTS.md — `.github/workflows`

Refines the root [`AGENTS.md`](../../AGENTS.md) for CI workflows. Workflow changes
that affect gates, runners, or the trust boundary are **risk class R3** and need
maintainer (CODEOWNER) review. Read `README.md` in this directory for the current
workflow inventory and the runner trust policy.

## Security rules (non-negotiable)

- **Least privilege.** Every workflow sets explicit `permissions:`; default to
  `contents: read` and add scopes only as needed.
- **No untrusted code on persistent self-hosted runners.** Self-hosted (Linux GPU runner)
  jobs must carry the fork guard
  `github.event_name != 'pull_request' || github.event.pull_request.head.repo.full_name == github.repository`
  so fork PRs are skipped. This is the required standard; the agentic-foundation
  series brings all self-hosted workflows under it, so verify a given job actually
  carries the guard rather than assuming universal coverage. Fork PRs get their
  blocking signal from the GitHub-hosted `agentic-pr-gate` check.
- **Never use `pull_request_target` to check out fork code with a privileged
  token or secrets.** If you think you need it, you don't — stop and ask a
  maintainer.
- **Fail closed.** When the trust level of an event is unclear, do not run the
  privileged/self-hosted path.

## Gate rules

- A required gate must **always report a terminal status** (no path filter that
  silently skips it into a missing-required-check state). The fork-safe required
  gate is `agentic_pr_gate.yml` (`ubuntu-latest`); its required status check is the
  job name `agentic-pr-gate`. The second required check is the `docs-build` job in
  `docs_pages.yml`. `master` branch protection requires both (see
  `docs/governance/github-settings.md`). If you rename either job, update branch
  protection in the same change, or every merge blocks on a check that never reports.
- Do not weaken or remove an existing guard, runtime gate, or release gate to make
  a PR pass. Recorded exception (user decision 2026-11-01): the shipped Windows archives
  are not executed by a gating lane; `export_smoke_windows` is skipped unless the repository
  variable `GODOTGS_WINDOWS_GPU_RUNNER` is `true`. Details, owner and retirement path:
  `docs/governance/recorded-relaxations.md`.
- Recorded gate downgrade (maintainer approval 2026-11-07, "CI diet"): per-merge release
  builds and duplicate gate runs moved to nightly; up to one-day detection window for
  regressions on master accepted. Nothing self-hosted runs on a push to `master`;
  `release_builds.yml` runs nightly, on `v*` tags and on dispatch only; the guard phase runs
  once per PR in `agentic-pr-gate` (path-gated self-tests via `--guard-self-tests auto`) and
  in full nightly in `baseline_qa.yml`. Since 2026-12-23 `gpu-tests` also drops work that
  another step of the same commit does (module doctest lanes, second QA scene run, repeats
  2-3 of the evidence scripts on PRs) and does not run for draft PRs; `ready_for_review`
  starts it. Layout and coverage moves: `README.md` ("CI layout");
  details and retirement path: `docs/governance/recorded-relaxations.md`.
- Recorded trust-boundary use (2026-12-23): `gs_combined_1.yml` builds same-repository
  pull-request code on `ci-cpu-1` instead of the GPU runner, behind the same fork guard. A
  `pull_request` build must never write `/opt/actions-runner/godotgs-scons-cache-opt`, the
  object cache the world lanes build from. Record: `docs/governance/recorded-relaxations.md`; caches:
  `README.md` ("Build and GPU-test split").
- Recorded trust-boundary use (2027-01-02): on `workflow_dispatch`, `gpu_single.yml` runs one test of any branch of this
  repository on `gpu-linux-3080`, without a PR or review. The boundary is write access. That runner holds the private
  scans: keep `GS_TESTDATA`, `GS_ROOM_SCAN` and `GS_REAL_SCAN_DIR` empty for the job and the test, keep the workflow
  dispatch-only, and let it only read the object cache. Record: `docs/governance/recorded-relaxations.md`.

## Process rules

- Start Tier A runs, world rebuilds and repeated measurements only while no job waits for
  the GPU runner, or in the evening, because one such run holds up every open PR.
- Keep `README.md` in sync: workflow count, triggers, schedules, and the runner
  trust policy. Validate YAML parses (`python tests/ci/validate_automation.py
  --contracts-only`).
- **Any change that relaxes the trust boundary or downgrades a gate must be
  documented** here, in `README.md`, and in `docs/governance/recorded-relaxations.md`,
  and explicitly approved by a human maintainer.
