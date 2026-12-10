#!/usr/bin/env python3
"""Helpers for `.github/workflows/cpu_batch.yml`, the dispatch-only CPU batch lane.

resolve  (GitHub-hosted job): check `job` against the allow-list and `ref` against a
         branch-name or full-SHA shape, then resolve it to a commit that a branch of
         this repository reaches. A pull-request ref or a commit only a fork has is
         refused, so nothing untrusted reaches the persistent runner.
ooc-job  (self-hosted job): copy a job file of the checked-out ref for
         `tests/runtime/realscan/realscan_world.py`, with `out_dir` set to the job's
         scratch directory. Sources must be repository files or read-only test data.
summary  (always): one Markdown block for the step summary. A step that did not run
         is NOT_RUN, never passed.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import subprocess
import sys
from pathlib import Path

ALLOWED_JOBS = ("build", "module-tests", "ooc-bake")
READ_ONLY_DATA = "/srv/gs-testdaten"
_SHA = re.compile(r"^[0-9a-f]{40}$")
_BRANCH = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._/-]{0,199}$")
_JOB_FILE = re.compile(r"^[A-Za-z0-9_][A-Za-z0-9._/-]*\.json$")


class BatchError(ValueError):
    pass


def check_job(job: str) -> str:
    if job not in ALLOWED_JOBS:
        raise BatchError(f"job {job!r} is not one of {', '.join(ALLOWED_JOBS)}")
    return job


def check_ref(ref: str) -> str:
    if _SHA.match(ref):
        return ref
    bad = ref.startswith("refs/") or ".." in ref or "//" in ref or "@{" in ref or ref.endswith((".", "/", ".lock"))
    if bad or not _BRANCH.match(ref):
        raise BatchError(f"ref {ref!r} is neither a branch name of this repository nor a full 40-hex commit SHA")
    return ref


def _git(*args: str) -> str:
    done = subprocess.run(["git", *args], capture_output=True, text=True, check=False)
    if done.returncode != 0:
        raise BatchError(f"git {' '.join(args)} failed: {(done.stderr or done.stdout).strip()}")
    return done.stdout


def check_job_file(job: str, job_file: str) -> None:
    if job == "ooc-bake" and (not _JOB_FILE.match(job_file) or ".." in Path(job_file).parts):
        raise BatchError(f"ooc-bake needs a repository-relative .json job_file, got {job_file!r}")


def resolve(job: str, ref: str, job_file: str = "", git=_git) -> str:
    check_job(job)
    check_ref(ref)
    check_job_file(job, job_file)
    if _SHA.match(ref):
        git("fetch", "--no-tags", "--filter=tree:0", "origin", "+refs/heads/*:refs/remotes/origin/*")
        if not git("branch", "-r", "--contains", ref).strip():
            raise BatchError(f"commit {ref} is not reachable from any branch of this repository")
        return ref
    lines = git("ls-remote", "--heads", "origin", f"refs/heads/{ref}").split()
    if len(lines) != 2 or not _SHA.match(lines[0]) or lines[1] != f"refs/heads/{ref}":
        raise BatchError(f"branch {ref!r} not found on origin")
    return lines[0]


def _inside(path: Path, root: Path) -> bool:
    return path == root or root in path.parents


def ooc_job(repo: Path, job_file: str, out_dir: Path, dest: Path) -> dict:
    repo = repo.resolve()
    check_job_file("ooc-bake", job_file)
    source = (repo / job_file).resolve()
    if not _inside(source, repo) or not source.is_file():
        raise BatchError(f"job_file {job_file!r} is not a file of the checked-out ref")
    job = json.loads(source.read_text(encoding="utf-8"))
    if not isinstance(job, dict) or not isinstance(job.get("sources"), list) or not job["sources"]:
        raise BatchError("job file has no sources list")
    for entry in job["sources"]:
        ply = entry.get("ply") if isinstance(entry, dict) else None
        if not isinstance(ply, str) or not ply:
            raise BatchError("every source needs a ply path")
        path = (Path(ply) if ply.startswith("/") or Path(ply).is_absolute() else repo / ply).resolve()
        if not (_inside(path, repo) or _inside(path, Path(READ_ONLY_DATA).resolve())):
            raise BatchError(f"source {ply!r} is neither repository data nor under {READ_ONLY_DATA}")
        entry["ply"] = path.as_posix()
    job["out_dir"] = out_dir.as_posix()
    dest.write_text(json.dumps(job, indent=2), encoding="utf-8")
    return job


def summary(job: str, ref: str, sha: str, outcomes: list[str]) -> str:
    rows = []
    for item in outcomes:
        step, _, outcome = item.partition("=")
        state = {"success": "PASS", "failure": "FAIL", "cancelled": "CANCELLED"}.get(outcome, "NOT_RUN")
        rows.append(f"| {step} | {state} | {outcome or 'absent'} |")
    return "\n".join([f"### CPU batch `{job}`", "", f"ref `{ref}` -> commit `{sha or 'unresolved'}`", "",
                      "| Step | State | Outcome |", "| --- | --- | --- |", *rows, ""])


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = parser.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("resolve")
    p.add_argument("--job", required=True)
    p.add_argument("--ref", required=True)
    p.add_argument("--job-file", default="")
    p = sub.add_parser("ooc-job")
    p.add_argument("--repo", type=Path, required=True)
    p.add_argument("--job-file", required=True)
    p.add_argument("--out-dir", type=Path, required=True)
    p.add_argument("--dest", type=Path, required=True)
    p = sub.add_parser("summary")
    p.add_argument("--job", default="")
    p.add_argument("--ref", default="")
    p.add_argument("--sha", default="")
    p.add_argument("outcomes", nargs="*")
    args = parser.parse_args(argv)
    try:
        if args.cmd == "resolve":
            sha = resolve(args.job, args.ref, args.job_file)
            with open(os.environ["GITHUB_OUTPUT"], "a", encoding="utf-8") as out:
                out.write(f"sha={sha}\n")
            print(f"cpu_batch: {args.job} on {args.ref} -> {sha}")
        elif args.cmd == "ooc-job":
            ooc_job(args.repo, args.job_file, args.out_dir, args.dest)
        else:
            text = summary(args.job, args.ref, args.sha, args.outcomes)
            print(text)
            path = os.environ.get("GITHUB_STEP_SUMMARY")
            if path:
                with open(path, "a", encoding="utf-8") as out:
                    out.write(text + "\n")
    except (BatchError, OSError, json.JSONDecodeError) as exc:
        print(f"cpu_batch: REFUSED: {exc}", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
