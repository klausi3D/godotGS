#!/usr/bin/env python3
"""Every self-hosted job in release_builds.yml is guarded AND documented (#825).

`.github/workflows/AGENTS.md` makes two promises about the persistent
self-hosted Windows/GPU runners:

1. **Security.** A self-hosted job must carry a fork guard so fork-PR code never
   executes on the runner.
2. **Process.** `.github/workflows/README.md` must be kept in sync with "the
   runner trust policy" -- the reader has to be able to see, per workflow, which
   jobs sit on the persistent runner and on which events they run.

`release_builds.yml` had exactly one self-hosted job (`build_windows`) for a
long time, and README's Runner Trust Boundary section named it. #825 added a
second one (`build_windows_export_template`). The guard was copied correctly;
the README bullet was not updated, so the documented trust boundary silently
became a partial list. Nothing failed, because the promise was carried by a
hand-written prose list -- which is the shape of invariant that is already
broken by the time anyone reads it.

So this guard derives both directions from source:

* every self-hosted job in the workflow must carry an **accepted** fork guard,
  and must be named in README's Runner Trust Boundary section;
* every job name README claims is a self-hosted `release_builds.yml` job must
  actually be one -- so the bullet cannot go stale in the other direction
  either.

Scope: this guard is about the TRUST boundary (which jobs reach the persistent
runner, and under which guard form), not about which jobs gate publication.
README's other stale claim about the same jobs -- that both export-template
builds are ungated -- is checked by `tests/ci/test_release_publication_gating.py`
(`GatingDocumentationTests`), which already derives the `needs:` closure it
needs. Extend that one rather than teaching this file a second policy.

Two guard forms are accepted, and only two:

``STANDARD_FORK_GUARD``
    The repository standard from `.github/workflows/AGENTS.md`. Fork PRs skip;
    same-repo PRs, `push`, `schedule` and `workflow_dispatch` run.

``STRICT_NO_PULL_REQUEST_GUARD``
    Strictly narrower: **all** pull requests skip, fork and same-repo alike.
    `release_builds.yml`'s Windows lane deliberately uses this one -- see the
    README bullet for the rationale. It is accepted here because it is stricter
    than the standard, never weaker; it cannot let fork code onto the runner.

Anything else -- including a missing `if:` -- is a failure, not a silence. The
same applies to the parser: a `runs-on:` or job-level `if:` form this module
cannot model raises `UnmodelledWorkflowConstruct` rather than being skipped,
because "the sweep found nothing" and "there is nothing to find" must never
produce the same result.

**Which jobs are self-hosted is decided by label routing, not by the word
`self-hosted`.** GitHub routes a job to any runner carrying *all* of the job's
labels; the `self-hosted` label is conventional, not required. A job declaring
`runs-on: [Windows, X64, godotgs]` therefore lands on the persistent runner just
as surely as one that spells out `self-hosted`. So this guard classifies by
label set:

* `self-hosted` present -> self-hosted;
* otherwise, labels that are a subset of the **persistent-runner label
  vocabulary** -> self-hosted;
* otherwise, a label set of **exactly one** label that the repository has
  explicitly declared as a GitHub-hosted runner label -> GitHub-hosted;
* anything else -> `UnmodelledWorkflowConstruct`.

Both label sets come from a **declared runner-label policy**, not from pattern
matching on the label text (`runner_label_policy()`). Rounds 5 and 6 inferred
"GitHub-hosted" from the *shape* of a label -- anything matching
`^(ubuntu|windows|macos)-(latest|<version>)$` was treated as a safe hosted image
-- and that inference was wrong twice, because nothing stops a self-hosted runner
from carrying a label that looks like a hosted image. `windows-2022` is a
perfectly ordinary custom label for a self-hosted Windows Server 2022 box.
Worse, GitHub routes an *array* to a runner matching **every** label, so
`runs-on: [ubuntu-latest, windows-2022]` cannot name a GitHub-hosted image at
all: no hosted runner carries two image labels, so the only machine that can
satisfy it is a self-hosted one whose custom labels happen to spell those two
words. The shape-based fallback nevertheless called that "github-hosted", which
dropped the job out of `self_hosted_jobs()` -- so it received neither the fork
guard check nor the README checks.

Hence:

* the persistent runner's label inventory and the GitHub-hosted labels this
  repository actually uses are **declared** in the Runner Trust Boundary section
  of `.github/workflows/README.md`, where a human reviews them against the real
  runner inventory. That declaration is the only place "this label is not on our
  self-hosted runner" is ever asserted;
* the declaration is cross-checked against the workflows: every label derived
  from a `runs-on:` that spells out `self-hosted` (`persistent_runner_labels()`)
  must appear in the declared persistent inventory, and the declared hosted
  labels must be **disjoint** from it. A new persistent-runner label therefore
  fails the guard until it is declared, instead of being silently filed under
  "unknown, probably fine";
* a GitHub-hosted classification additionally requires a **single** label,
  because a GitHub-hosted runner matches exactly one image label. Any multi-label
  set that is not a subset of the persistent vocabulary is unmodelled.

The residual assumption -- that the declared hosted labels really are absent
from the self-hosted runner inventory -- is not inferable from workflow text at
all. It is a maintainer statement, made once, in a reviewed location, instead of
a regex re-deriving it wrongly on every run.

Both halves of that arrangement have to be read *strictly*, because both are
places where a near-miss reads as a pass:

* the workflow scan is **normalized before detection**. GitHub matches runner
  labels case-insensitively, so `runs-on: [Self-Hosted, ...]` is an ordinary
  declaration; a case-sensitive pre-filter skipped it while the lowercase
  declarations elsewhere kept the scan non-empty, so nothing raised and that
  line's labels never reached the cross-check;
* the README declaration must be a **delimited clause**: the marker begins the
  bullet, and the rest is a comma-separated list of backticked labels and
  nothing else. "A bullet containing the marker, scraped for backticks" accepted
  prose that declared no policy at all (a negative or historical sentence) and
  read trailing prose as policy -- a counter-example naming `windows-2022`
  became a declared GitHub-hosted label, which is exactly the classification
  that drops a job out of `self_hosted_jobs()`.

PyYAML is mandatory in the GitHub-hosted required gate as of T6 / #894, and
`tests/ci/validate_automation.py` fails closed without it. This runner-trust
suite remains a text-level contract because its label and invocation mutations
are independent of the validator's whole-workflow structure check.

Run directly (``python tests/ci/test_release_builds_runner_trust.py``) or via
``python tests/ci/run_module_tests.py --guard-only``.
"""

from __future__ import annotations

import itertools
import os
import re
import shutil
import subprocess
import tempfile
import textwrap
import unittest
from pathlib import Path
from typing import Dict, Iterable, List, NamedTuple, Optional, Set, Tuple

ROOT = Path(__file__).resolve().parents[2]
WORKFLOW_DIR = ROOT / ".github" / "workflows"
WORKFLOW = WORKFLOW_DIR / "release_builds.yml"
README = WORKFLOW_DIR / "README.md"

#: Both suffixes GitHub reads out of `.github/workflows/`. Scanning only `*.yml`
#: is a hole rather than a style preference: a workflow named `x.yaml` runs
#: exactly like one named `x.yml`, so a guard that derives its job set from
#: `*.yml` alone reports "no such job" for a real self-hosted job and stays green
#: over it (#878 review).
#:
#: This tuple is the single source for every guard that walks the workflow
#: directory. :func:`workflow_paths` is the accessor; guards call that rather
#: than writing their own glob, because a second literal is how the two
#: derivations came to disagree in the first place.
WORKFLOW_SUFFIX_GLOBS: Tuple[str, ...] = ("*.yml", "*.yaml")

SELF_HOSTED_LABEL = "self-hosted"

RUNS_ON_LINE = re.compile(r"^\s*runs-on:(.*)$")

# The repository standard (`.github/workflows/AGENTS.md`): fork PRs skip, trusted
# same-repository PRs still run.
STANDARD_FORK_GUARD = (
    "github.event_name != 'pull_request' || "
    "github.event.pull_request.head.repo.full_name == github.repository"
)
# Strictly narrower than the standard: every pull request skips. Accepted only
# because it cannot admit anything the standard guard excludes.
STRICT_NO_PULL_REQUEST_GUARD = "github.event_name != 'pull_request'"

ACCEPTED_GUARDS = {
    STANDARD_FORK_GUARD: "standard",
    STRICT_NO_PULL_REQUEST_GUARD: "strict",
}

# For every guard form actually in use, the README bullet has to show the form
# itself, not just tag jobs with its name -- a tag whose meaning is only defined
# somewhere else is not a trust policy a reader can check.
GUARD_FORM_README_LITERAL = {
    "strict": "`if: github.event_name != 'pull_request'`",
    "standard": "github.event.pull_request.head.repo.full_name == github.repository",
}

README_SECTION_HEADING = "## Runner Trust Boundary"
# The bullet has to declare its job list in a form a guard can read back. Prose
# alone is not checkable: an earlier version of this check scraped every
# backticked token out of the bullet and "found" the job `push` inside
# "runs on `push`/tag/schedule/dispatch".
README_JOB_LIST_MARKER = "self-hosted jobs"

# The declared runner-label policy, read from two bullets in the same README
# section. Declared, because "this label does not select our self-hosted runner"
# is a fact about the runner inventory that no amount of reading workflow text
# can establish.
README_PERSISTENT_LABELS_MARKER = "Persistent self-hosted runner labels:"
README_GITHUB_HOSTED_LABELS_MARKER = "GitHub-hosted runner labels:"
# The declaration bullet must be exactly `- <marker> `a`, `b`, `c`[.]` and nothing
# else. Two things go wrong when the clause is merely "a bullet containing the
# marker, scraped for backticks":
#
# * a historical/negative/explanatory bullet ("We no longer declare GitHub-hosted
#   runner labels: `ubuntu-latest`.") satisfies the check without declaring a
#   policy at all;
# * trailing prose is scraped as policy, so a counter-example
#   ("... `ubuntu-latest`. For example `windows-2022` is not one.") becomes a
#   declared GitHub-hosted label -- and `windows-2022` is exactly the
#   self-hosted-looking label rounds 5/6 got wrong.
#
# So: the marker must BEGIN the bullet, and what follows must be a comma-separated
# list of backticked labels with an optional terminating period. Anything else
# raises rather than being partly believed.
DECLARED_LABEL_CLAUSE = re.compile(r"^`[^`]+`(?:, *`[^`]+`)*\.?$")

JOB_KEY = re.compile(r"^  ([A-Za-z_][A-Za-z0-9_-]*):\s*$")
JOB_LEVEL_KEY = re.compile(r"^    ([A-Za-z_][A-Za-z0-9_-]*):(.*)$")
BACKTICKED = re.compile(r"`([^`]+)`")
# ``build_windows` (strict)` -- the job name plus the guard form README claims for
# it. The form token is captured loosely so an unknown one fails loudly instead of
# simply not matching.
DECLARED_JOB_ANNOTATION = re.compile(r"`([^`]+)`\s*\(([^)]*)\)")
# A job key looks like this; a workflow file name or a YAML snippet does not.
JOB_NAME_SHAPE = re.compile(r"^[a-z][a-z0-9_]*$")


class UnmodelledWorkflowConstruct(RuntimeError):
    """A `runs-on:`/`if:` form this guard cannot reason about.

    Raised instead of guessing. A guard that quietly skips what it does not
    understand reports "no violations" for the one job that needed checking.
    """


def _workflow_lines() -> List[str]:
    return WORKFLOW.read_text(encoding="utf-8").splitlines()


def _strip_comment(value: str) -> str:
    # `runs-on: ubuntu-latest  # comment`. Quotes are handled by the callers,
    # which reject anything they cannot normalize.
    return value.split("#", 1)[0].strip() if "#" in value else value.strip()


def _reject_runs_on_that_continues_off_this_line(value: str, job: str) -> None:
    """Raise unless `value` is the *whole* `runs-on:` value, readable on this line.

    Both callers see one line at a time and both then decide something about it:
    :func:`_parse_runs_on` splits it into labels, and :func:`persistent_runner_labels`
    runs a `self-hosted` substring pre-filter over it. A value that continues onto
    the following lines makes those decisions on a *fragment*, and a fragment
    answers "no" to every question -- which is why this is a rejection and not a
    best-effort parse.

    Refused, once, for every caller:

    * an empty inline value -- the block sequence form (`runs-on:` with
      `- self-hosted` on the following lines);
    * an unbalanced flow collection -- `runs-on: [` or `runs-on: [self-hosted,`
      with the closing `]` on a later line. This is ordinary valid YAML and its
      inline value is *non-empty*, so the empty-value check cannot see it: the
      pre-filter finds no `self-hosted` in `[`, skips the declaration, and the
      other declarations keep `declarations` non-zero, so the derived vocabulary
      is silently partial and nothing raises. Same hole as the block form, one
      YAML shape over;
    * a folded or literal block scalar (`>`, `|`) -- the value is on the next line;
    * a flow mapping, an anchor or an alias (`{`, `&`, `*`) -- not a label list
      that can be resolved without following it somewhere else.

    Expressions (`${{ ... }}`) are deliberately *not* rejected here: they are a
    complete inline value, so the scan can honestly conclude they spell no literal
    `self-hosted` label. `_parse_runs_on` still refuses to classify a job by one.
    """
    if not value:
        raise UnmodelledWorkflowConstruct(
            f"Job {job!r} declares `runs-on:` with a block value. This guard models "
            "only a scalar (`runs-on: ubuntu-latest`) and a flow sequence "
            "(`runs-on: [self-hosted, ...]`). Extend the parser rather than "
            "leaving the job unchecked."
        )
    # Ordered: an anchored sequence (`&name [a, b]`) ends with `]` without
    # starting with `[`, so the balance check below would reject it for the wrong
    # stated reason. Both answers are a refusal -- this only keeps the message true.
    if value.startswith(("{", "&", "*", ">", "|")):
        raise UnmodelledWorkflowConstruct(
            f"Job {job!r} uses an unmodelled `runs-on:` form ({value!r})."
        )
    if value.startswith("[") != value.endswith("]"):
        raise UnmodelledWorkflowConstruct(
            f"Job {job!r} declares `runs-on:` as a multiline flow sequence ({value!r}); "
            "the labels continue on the following lines. This guard reads the value off "
            "the `runs-on:` line, so it would decide on a fragment -- and a fragment "
            "never contains `self-hosted`, which is precisely how a persistent-runner "
            "declaration goes missing without anything failing. Put the labels on one "
            "line (`runs-on: [self-hosted, ...]`), or extend the parser."
        )


def _parse_runs_on(raw: str, job: str) -> List[str]:
    value = _strip_comment(raw)
    _reject_runs_on_that_continues_off_this_line(value, job)
    if "${{" in value:
        raise UnmodelledWorkflowConstruct(
            f"Job {job!r} computes its `runs-on:` from an expression ({value!r}); this "
            "guard cannot tell whether it lands on the persistent self-hosted runner. "
            "Pin the labels literally, or extend this guard."
        )
    if value.startswith("[") and value.endswith("]"):
        labels = [label.strip().strip("\"'") for label in value[1:-1].split(",")]
        return [label for label in labels if label]
    # Anchors, aliases, flow mappings and block scalars were already refused by
    # `_reject_runs_on_that_continues_off_this_line`, so what is left is a scalar.
    return [value.strip("\"'")]


def workflow_paths(directory: Optional[Path] = None) -> List[Path]:
    """Every workflow file GitHub will actually read out of `directory`.

    Deduplicated because a case-insensitive filesystem can return the same file
    for more than one pattern, and a path listed twice would make any
    "how many workflows did we scan" assertion wrong in the safe-looking
    direction.
    """
    base = WORKFLOW_DIR if directory is None else directory
    found = {path for glob in WORKFLOW_SUFFIX_GLOBS for path in base.glob(glob)}
    return sorted(found)


def persistent_runner_labels(paths: Optional[List[Path]] = None) -> frozenset:
    """Custom labels that are known to select a persistent self-hosted runner.

    Derived, never declared here: every `runs-on:` in `.github/workflows/` that
    names `self-hosted` contributes its remaining labels. That is what makes the
    subset rule in :func:`classify_runner` self-maintaining -- a new persistent
    runner label shows up in this vocabulary as soon as one job spells it out
    next to `self-hosted`, and until then any job using it alone is unmodelled
    (a failure) rather than assumed GitHub-hosted.

    Case-insensitive throughout. GitHub matches runner labels case-insensitively,
    so `runs-on: [Self-Hosted, Windows, X64, godotgs]` is a perfectly ordinary
    declaration. A case-*sensitive* pre-filter here would skip that line while the
    lowercase declarations elsewhere keep ``declarations`` non-zero -- the scan
    stays non-empty, nothing raises, and the labels that line pairs with
    `self-hosted` never reach the cross-check in
    :func:`build_runner_label_policy`. A label sitting on the persistent runner
    could then remain declared GitHub-hosted, which drops an unguarded job out of
    :func:`self_hosted_jobs` entirely.

    A `runs-on:` whose value continues onto the following lines is the same hole
    with a different cause, and it has two shapes, not one. The block sequence
    leaves the inline value *empty*. The multiline flow sequence (`runs-on: [`, or
    `runs-on: [self-hosted,` with the `]` further down) leaves it **non-empty** --
    so an empty-value check cannot see it, and the substring pre-filter decides on
    `[` and skips the declaration while every ordinary declaration keeps
    `declarations` non-zero. Both are refused by
    :func:`_reject_runs_on_that_continues_off_this_line`, called on every
    `runs-on:` line *before* the pre-filter, rather than contributing no labels to
    a vocabulary that then looks complete.
    """
    if paths is None:
        paths = workflow_paths()

    labels = set()
    declarations = 0
    for path in paths:
        for number, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
            match = RUNS_ON_LINE.match(line)
            if not match:
                continue
            site = f"{path.name}:{number}"
            # Every `runs-on:` line, before anything is concluded from it: the
            # substring pre-filter below is only allowed to run against a value
            # that is entirely present on this line. A block sequence (empty
            # inline value), a flow collection still open at end of line
            # (`runs-on: [`, `runs-on: [self-hosted,`), a block scalar, an anchor
            # or an alias would all be filtered on a fragment, and a fragment
            # never contains `self-hosted` -- so the declaration would drop out of
            # the derived vocabulary with nothing raised, while the other
            # declarations keep `declarations` non-zero. That is exactly the
            # "the sweep found nothing" == "there is nothing to find" confusion
            # this module refuses to make. The scan must never be more permissive
            # than the parser it shares a corpus with, because the vocabulary it
            # derives *is* the trust boundary.
            _reject_runs_on_that_continues_off_this_line(
                _strip_comment(match.group(1)), site
            )
            # Normalize before detecting: routing is case-insensitive, so the
            # pre-filter must be too, or a valid mixed-case declaration is
            # silently dropped from the derived vocabulary.
            if SELF_HOSTED_LABEL not in match.group(1).lower():
                continue
            parsed = _parse_runs_on(match.group(1), site)
            lowered = {str(label).lower() for label in parsed}
            if SELF_HOSTED_LABEL not in lowered:
                # e.g. a label that merely contains the substring.
                continue
            declarations += 1
            labels |= lowered - {SELF_HOSTED_LABEL}

    if not declarations:
        raise UnmodelledWorkflowConstruct(
            "No `runs-on:` in .github/workflows/ names `self-hosted`, so the persistent "
            "runner's label vocabulary cannot be derived. Without it this guard cannot "
            "tell a custom-label job from a GitHub-hosted one; it refuses to guess."
        )
    return frozenset(labels)


class RunnerLabelPolicy(NamedTuple):
    """The declared, cross-checked label inventory this guard classifies against.

    `persistent` never contains `self-hosted` itself -- that label is handled
    separately because it is the one label whose meaning is fixed by GitHub.
    """

    persistent: frozenset
    github_hosted: frozenset


def build_runner_label_policy(
    declared_persistent: Iterable[str],
    declared_github_hosted: Iterable[str],
    derived_persistent: Iterable[str],
) -> RunnerLabelPolicy:
    """Validate a declared policy against the labels derived from the workflows.

    Three things have to hold, or the guard refuses to classify anything:

    * the declaration is non-empty on both sides -- an empty hosted set would
      make every hosted job unmodelled, an empty persistent set would silently
      stop the subset rule from ever firing;
    * every label the workflows pair with `self-hosted` is declared persistent,
      so a newly added persistent-runner label fails loudly instead of being
      classified by omission;
    * the declared hosted labels are disjoint from the persistent inventory.
      This is the assumption the shape-based fallback got wrong: a hosted-looking
      label that is *also* on the self-hosted runner routes to the runner.
    """
    persistent = {str(label).lower() for label in declared_persistent} - {SELF_HOSTED_LABEL}
    hosted = {str(label).lower() for label in declared_github_hosted}
    derived = {str(label).lower() for label in derived_persistent} - {SELF_HOSTED_LABEL}

    if not persistent:
        raise UnmodelledWorkflowConstruct(
            "The declared persistent self-hosted runner label inventory is empty. Without it "
            "a job that reaches the runner through its custom labels alone cannot be "
            "recognized."
        )
    if not hosted:
        raise UnmodelledWorkflowConstruct(
            "The declared GitHub-hosted runner label set is empty, so no job could ever be "
            "classified GitHub-hosted. Declare the hosted labels this repository uses."
        )

    undeclared = sorted(derived - persistent)
    if undeclared:
        raise UnmodelledWorkflowConstruct(
            f"Label(s) {undeclared} appear next to `self-hosted` in .github/workflows/ but are "
            "not in the declared persistent-runner inventory in the Runner Trust Boundary "
            "section of .github/workflows/README.md. Declare them there (and confirm they are "
            "not also GitHub-hosted labels) so the trust boundary stays reviewable."
        )

    overlap = sorted(hosted & (persistent | {SELF_HOSTED_LABEL}))
    if overlap:
        raise UnmodelledWorkflowConstruct(
            f"Label(s) {overlap} are declared both as GitHub-hosted labels and as persistent "
            "self-hosted runner labels. A job carrying such a label may land on the persistent "
            "runner, so it cannot be treated as GitHub-hosted. The two declared sets must be "
            "disjoint."
        )

    return RunnerLabelPolicy(frozenset(persistent), frozenset(hosted))


def runner_label_policy(
    paths: Optional[List[Path]] = None,
    declared: Optional[Tuple[Iterable[str], Iterable[str]]] = None,
) -> RunnerLabelPolicy:
    """The repository's runner-label policy: declared in README, checked against the workflows."""
    if declared is None:
        declared = declared_runner_labels()
    return build_runner_label_policy(declared[0], declared[1], persistent_runner_labels(paths))


def classify_runner(
    labels: List[str], job: str, policy: Optional[RunnerLabelPolicy] = None
) -> str:
    """"self-hosted" / "github-hosted" for a job's `runs-on:` labels.

    Raises `UnmodelledWorkflowConstruct` for a label set that is neither, because
    a label GitHub might route to the persistent runner must not be filed under
    "safe" by default.
    """
    if policy is None:
        policy = runner_label_policy()

    lowered = {str(label).lower() for label in labels}
    if not lowered:
        raise UnmodelledWorkflowConstruct(
            f"Job {job!r} declares an empty `runs-on:` label set; which runner it selects "
            "is undecidable."
        )
    if SELF_HOSTED_LABEL in lowered:
        return "self-hosted"
    if lowered <= policy.persistent:
        # GitHub routes a job to any runner carrying all of the job's labels, so
        # these select the persistent runner even without the `self-hosted` label.
        return "self-hosted"
    if len(lowered) == 1 and lowered <= policy.github_hosted:
        # Single label only: a GitHub-hosted runner matches exactly one image
        # label, so a multi-label set can only be satisfied by a machine carrying
        # all of them -- which, for two image-shaped labels, means a self-hosted
        # one with custom labels.
        return "github-hosted"
    raise UnmodelledWorkflowConstruct(
        f"Job {job!r} selects its runner with labels {sorted(lowered)}, which are neither a "
        f"subset of the declared persistent-runner label inventory {sorted(policy.persistent)} "
        f"nor a single declared GitHub-hosted label {sorted(policy.github_hosted)}. GitHub "
        "routes a job to any runner carrying all of its labels, and a self-hosted runner may "
        "carry a label that merely looks like a hosted image, so this guard will not assume "
        "these route away from the persistent runner. Add the `self-hosted` label if they "
        "route to it, or declare the labels in the Runner Trust Boundary section of "
        ".github/workflows/README.md."
    )


def _normalize_guard(expression: str) -> str:
    text = " ".join(expression.split())
    if text.startswith("${{") and text.endswith("}}"):
        text = " ".join(text[3:-2].split())
    return text


def parse_jobs(lines: Optional[List[str]] = None) -> Dict[str, Dict[str, object]]:
    """Job name -> {"runs_on": [labels], "if": raw job-level `if:` or None}.

    Only the block under a column-0 `jobs:` is read, so the two-space keys under
    `on:` (`pull_request:`, `push:`, ...) are never mistaken for jobs.
    """
    if lines is None:
        lines = _workflow_lines()

    jobs: Dict[str, Dict[str, object]] = {}
    in_jobs = False
    current: Optional[str] = None

    index = 0
    while index < len(lines):
        line = lines[index]
        if line.rstrip() == "jobs:":
            in_jobs = True
            index += 1
            continue
        if in_jobs and line.strip() and not line.startswith(" "):
            # Back to a column-0 key: the jobs block ended.
            in_jobs = False
        if not in_jobs:
            index += 1
            continue

        job_match = JOB_KEY.match(line)
        if job_match:
            current = job_match.group(1)
            jobs[current] = {"runs_on": None, "if": None}
            index += 1
            continue

        key_match = JOB_LEVEL_KEY.match(line) if current else None
        if key_match:
            key, rest = key_match.group(1), key_match.group(2)
            if key == "runs-on":
                jobs[current]["runs_on"] = _parse_runs_on(rest, current)
            elif key == "if":
                value = rest.strip()
                if value in ("|", ">", "|-", ">-", "|+", ">+"):
                    # Block scalar: consume the more-indented continuation.
                    block: List[str] = []
                    index += 1
                    while index < len(lines):
                        nxt = lines[index]
                        if nxt.strip() and not nxt.startswith("      "):
                            break
                        block.append(nxt.strip())
                        index += 1
                    jobs[current]["if"] = " ".join(part for part in block if part)
                    continue
                if not value:
                    raise UnmodelledWorkflowConstruct(
                        f"Job {current!r} has an empty job-level `if:`; this guard cannot "
                        "tell what it evaluates to."
                    )
                jobs[current]["if"] = value
        index += 1

    for job, data in jobs.items():
        if data["runs_on"] is None:
            raise UnmodelledWorkflowConstruct(
                f"Job {job!r} has no job-level `runs-on:` this guard could find. Every "
                "job must declare one literally so its runner trust level is decidable."
            )
    return jobs


def self_hosted_jobs(
    jobs: Optional[Dict[str, Dict[str, object]]] = None,
    policy: Optional[RunnerLabelPolicy] = None,
) -> Dict[str, Dict[str, object]]:
    if jobs is None:
        jobs = parse_jobs()
    if policy is None:
        policy = runner_label_policy()
    return {
        name: data
        for name, data in jobs.items()
        if classify_runner(data["runs_on"], name, policy) == "self-hosted"
    }


#: `vars.<NAME> == 'true' && <strict guard>`: the strict form with one repository
#: variable ANDed in front. A conjunction can only narrow what the strict form
#: admits, so it cannot let fork code onto the runner; it is used to keep a job
#: for a runner that may not exist (export_smoke_windows) from queueing forever.
#: Anything else ANDed or ORed in is NOT accepted.
VARIABLE_GATED_STRICT_GUARD = re.compile(
    r"^vars\.[A-Z][A-Z0-9_]* == 'true' && " + re.escape(STRICT_NO_PULL_REQUEST_GUARD) + r"$"
)


def classify_guard(raw_if: Optional[str]) -> Optional[str]:
    """"standard" / "strict" for an accepted guard, else None (a failure)."""
    if raw_if is None:
        return None
    normalized = _normalize_guard(raw_if)
    if VARIABLE_GATED_STRICT_GUARD.match(normalized):
        return ACCEPTED_GUARDS[STRICT_NO_PULL_REQUEST_GUARD]
    return ACCEPTED_GUARDS.get(normalized)


def readme_trust_section() -> str:
    text = README.read_text(encoding="utf-8")
    start = text.find(README_SECTION_HEADING)
    if start < 0:
        raise UnmodelledWorkflowConstruct(
            f"{README.name} has no {README_SECTION_HEADING!r} section; the runner trust "
            "policy this guard cross-checks against is gone."
        )
    end = text.find("\n## ", start + len(README_SECTION_HEADING))
    return text[start:] if end < 0 else text[start:end]


def _declared_labels_from_section(section: str, marker: str) -> Set[str]:
    """The labels declared by the one bullet that *is* the ``marker`` declaration.

    Deliberately not "any bullet mentioning the marker, scraped for backticks".
    That accepted prose which does not declare a policy (a negative or historical
    sentence with the marker embedded mid-bullet) and, worse, read trailing prose
    as policy -- a counter-example such as ``windows-2022`` named after the list
    became a declared GitHub-hosted label, which is precisely the classification
    that lets a self-hosted job out of :func:`self_hosted_jobs`.

    So the bullet must *begin* with the marker and its remainder must be exactly a
    comma-separated list of backticked labels (:data:`DECLARED_LABEL_CLAUSE`).
    Anything ambiguous -- a second bullet that merely mentions the marker
    included -- raises.
    """
    mentioning = [
        line.strip()
        for line in section.splitlines()
        if line.lstrip().startswith("- ") and marker in line
    ]
    if len(mentioning) != 1:
        raise UnmodelledWorkflowConstruct(
            f"The Runner Trust Boundary section of {README.name} must contain exactly one "
            f"bullet mentioning {marker!r}, found {len(mentioning)}. That declaration is how "
            "this guard learns which labels reach the persistent runner; a second bullet "
            "mentioning it -- even as an aside -- makes the declaration ambiguous, so the "
            "guard refuses to classify any job."
        )

    bullet = mentioning[0]
    prefix = f"- {marker}"
    if not bullet.startswith(prefix):
        raise UnmodelledWorkflowConstruct(
            f"The {marker!r} bullet in {README.name} does not *begin* with that clause "
            f"({bullet!r}). A marker embedded mid-sentence can be part of a historical, "
            "negative or explanatory statement ('We no longer declare ...'), which is not a "
            f"policy declaration. Write the bullet as `- {marker} `label`, `label``."
        )

    clause = bullet[len(prefix) :].strip()
    if not DECLARED_LABEL_CLAUSE.match(clause):
        raise UnmodelledWorkflowConstruct(
            f"The {marker!r} bullet in {README.name} must be followed by a comma-separated "
            "list of backticked labels and nothing else (an optional trailing period is "
            f"allowed); found {clause!r}. Trailing prose is not ignorable here: every "
            "backticked token after the marker used to be read as declared policy, so a "
            "counter-example like `windows-2022` silently became a GitHub-hosted label. Put "
            "explanation in its own paragraph, outside this bullet."
        )

    labels = {name.strip().lower() for name in BACKTICKED.findall(clause)}
    labels.discard("")
    if not labels:
        raise UnmodelledWorkflowConstruct(
            f"The {marker!r} bullet in {README.name} lists no backticked labels."
        )
    return labels


def declared_runner_labels() -> Tuple[Set[str], Set[str]]:
    """(persistent self-hosted labels, GitHub-hosted labels) as declared in README."""
    section = readme_trust_section()
    return (
        _declared_labels_from_section(section, README_PERSISTENT_LABELS_MARKER),
        _declared_labels_from_section(section, README_GITHUB_HOSTED_LABELS_MARKER),
    )


def readme_release_builds_bullet() -> str:
    """The Runner Trust Boundary bullet(s) that talk about release_builds.yml."""
    section = readme_trust_section()
    bullets = [
        line for line in section.splitlines() if line.lstrip().startswith("- ") and "release_builds.yml" in line
    ]
    if not bullets:
        raise UnmodelledWorkflowConstruct(
            "The Runner Trust Boundary section has no bullet for release_builds.yml, so "
            "its self-hosted jobs are undocumented."
        )
    return "\n".join(bullets)


def readme_declared_jobs() -> List[str]:
    """The job names the README bullet declares for release_builds.yml.

    Read from a delimited `self-hosted jobs \\`a\\`, \\`b\\`.` clause, not from
    "every backtick in the bullet" -- the bullet also quotes event names and a
    YAML fragment, and a scrape cannot tell those from a job key.
    """
    return extract_declared_jobs(readme_release_builds_bullet())


def readme_declared_job_forms() -> Dict[str, str]:
    """Job name -> the guard form ("standard"/"strict") README claims it carries."""
    return extract_declared_job_forms(readme_release_builds_bullet())


def _job_clause(bullet: str) -> str:
    marker = bullet.find(README_JOB_LIST_MARKER)
    if marker < 0:
        raise UnmodelledWorkflowConstruct(
            "The release_builds.yml Runner Trust Boundary bullet does not declare its "
            f"job list as `{README_JOB_LIST_MARKER} `a` (form), `b` (form).`, so this "
            "guard cannot check the documented set against the workflow. Keep the clause."
        )
    return bullet[marker + len(README_JOB_LIST_MARKER) :].split(".", 1)[0]


def extract_declared_jobs(bullet: str) -> List[str]:
    names = BACKTICKED.findall(_job_clause(bullet))
    if not names:
        raise UnmodelledWorkflowConstruct(
            "The release_builds.yml Runner Trust Boundary bullet declares a job clause "
            "with no job names in it."
        )
    return names


def extract_declared_job_forms(bullet: str) -> Dict[str, str]:
    """Per-job guard forms from the README clause: ``\\`job\\` (strict), ...``.

    Per job, because a set of the forms in use is not a claim about any one job:
    with one job on each accepted form, a set-membership check confirms only that
    README mentions each form *somewhere*, and the bullet stays green while it
    tells the reader the wrong thing about a specific job.
    """
    clause = _job_clause(bullet)
    names = extract_declared_jobs(bullet)
    annotated = DECLARED_JOB_ANNOTATION.findall(clause)
    if [name for name, _ in annotated] != names:
        raise UnmodelledWorkflowConstruct(
            "Every job in the release_builds.yml Runner Trust Boundary job clause must be "
            "tagged with the guard form it carries, as ``job` (strict)`. Untagged: "
            f"{sorted(set(names) - {name for name, _ in annotated})}."
        )

    accepted = sorted(set(ACCEPTED_GUARDS.values()))
    forms: Dict[str, str] = {}
    for name, raw_form in annotated:
        form = raw_form.strip()
        if form not in accepted:
            raise UnmodelledWorkflowConstruct(
                f"The Runner Trust Boundary bullet tags job {name!r} with the unknown guard "
                f"form {form!r}; this guard only models {accepted}."
            )
        if name in forms:
            raise UnmodelledWorkflowConstruct(
                f"Job {name!r} is declared twice in the Runner Trust Boundary job clause."
            )
        forms[name] = form
    return forms


def guard_form_violations(
    self_hosted: Dict[str, Dict[str, object]], declared_forms: Dict[str, str]
) -> List[str]:
    """Per-job disagreements between the workflow's guards and README's tags.

    Extracted from the test body so a synthetic workflow + README pair can drive
    the *production* comparison end to end. That matters here specifically: with
    every real self-hosted job on the same guard form, a comparison that only
    checked *set* membership ("README mentions `strict` somewhere") would agree
    with this one on the real repository and disagree only on a mixed-form
    workflow -- the one case the real files cannot produce.
    """
    violations: List[str] = []
    for name, data in sorted(self_hosted.items()):
        actual = classify_guard(data["if"])
        if name not in declared_forms:
            violations.append(
                f"self-hosted job {name!r} (guard form {actual!r}) carries no guard-form tag in "
                "the Runner Trust Boundary bullet."
            )
            continue
        if declared_forms[name] != actual:
            violations.append(
                f"the Runner Trust Boundary bullet documents job {name!r} as using the "
                f"{declared_forms[name]!r} guard form, but the workflow has if={data['if']!r} "
                f"({actual!r}). The documented trust boundary must describe the guard each job "
                "actually carries."
            )
    return violations


class RunnerTrustTests(unittest.TestCase):
    def setUp(self) -> None:
        self.jobs = parse_jobs()
        self.self_hosted = self_hosted_jobs(self.jobs)

    def test_parser_is_not_degenerate(self) -> None:
        # A parser that classified everything one way would make every check
        # below pass vacuously, in one direction or the other.
        self.assertTrue(self.self_hosted, "no self-hosted job found in release_builds.yml")
        self.assertTrue(
            set(self.jobs) - set(self.self_hosted),
            "every job parsed as self-hosted; the runs-on parser is misreading the file",
        )

    def test_every_self_hosted_job_carries_an_accepted_fork_guard(self) -> None:
        for name, data in sorted(self.self_hosted.items()):
            with self.subTest(job=name):
                self.assertIsNotNone(
                    classify_guard(data["if"]),
                    f"Job {name!r} runs on the persistent self-hosted runner with "
                    f"if={data['if']!r}, which is neither the repository standard fork "
                    f"guard ({STANDARD_FORK_GUARD!r}) nor the stricter "
                    f"{STRICT_NO_PULL_REQUEST_GUARD!r}. Untrusted fork-PR code must never "
                    "reach that runner -- see .github/workflows/AGENTS.md.",
                )

    def test_every_self_hosted_job_is_documented_in_the_readme(self) -> None:
        section = readme_trust_section()
        for name in sorted(self.self_hosted):
            with self.subTest(job=name):
                self.assertIn(
                    f"`{name}`",
                    section,
                    f"release_builds.yml job {name!r} runs on the persistent self-hosted "
                    "runner but is not named in the Runner Trust Boundary section of "
                    ".github/workflows/README.md. AGENTS.md requires README to stay in "
                    "sync with the runner trust policy.",
                )

    def test_the_readme_bullet_has_no_stale_job_names(self) -> None:
        claimed = readme_declared_jobs()
        for name in claimed:
            with self.subTest(job=name):
                self.assertRegex(
                    name,
                    JOB_NAME_SHAPE,
                    f"{name!r} is declared in the release_builds.yml trust bullet's job "
                    "clause but is not shaped like a job key.",
                )
        stale = sorted(set(claimed) - set(self.self_hosted))
        self.assertEqual(
            stale,
            [],
            f"the Runner Trust Boundary bullet names {stale} as self-hosted "
            "release_builds.yml job(s), but the workflow has no such self-hosted job. "
            "A renamed or deleted job leaves the documented trust boundary describing "
            "something that no longer exists.",
        )

    def test_the_readme_bullet_declares_every_self_hosted_job(self) -> None:
        missing = sorted(set(self.self_hosted) - set(readme_declared_jobs()))
        self.assertEqual(
            missing,
            [],
            f"self-hosted release_builds.yml job(s) {missing} are missing from the "
            "Runner Trust Boundary bullet's job clause.",
        )

    def test_the_readme_documents_the_guard_form_of_each_self_hosted_job(self) -> None:
        # Per job. The two accepted forms differ in whether trusted same-repo PRs
        # run, so "README mentions this form somewhere in the bullet" is not a
        # statement about the job whose form changed.
        violations = guard_form_violations(self.self_hosted, readme_declared_job_forms())
        self.assertEqual(violations, [], "\n".join(violations))

    def test_the_readme_shows_every_guard_form_in_use(self) -> None:
        # A per-job tag is only checkable prose if the bullet also shows what the
        # tag means for the forms actually in use.
        bullet = readme_release_builds_bullet()
        for form in sorted(
            form for form in {classify_guard(d["if"]) for d in self.self_hosted.values()} if form
        ):
            with self.subTest(form=form):
                self.assertIn(
                    GUARD_FORM_README_LITERAL[form],
                    bullet,
                    f"release_builds.yml self-hosted job(s) use the {form!r} guard form, but "
                    "the README bullet does not show that form.",
                )


class VariableGatedStrictGuardTests(unittest.TestCase):
    """`vars.X == 'true' && <strict guard>` is accepted; anything that could widen it is not."""

    STRICT = "github.event_name != 'pull_request'"

    def test_the_variable_gated_strict_form_classifies_as_strict(self) -> None:
        self.assertEqual(
            classify_guard(f"vars.GODOTGS_WINDOWS_GPU_RUNNER == 'true' && {self.STRICT}"), "strict"
        )
        self.assertEqual(
            classify_guard(f"${{{{ vars.GODOTGS_WINDOWS_GPU_RUNNER == 'true' && {self.STRICT} }}}}"), "strict"
        )

    def test_forms_that_could_admit_more_are_rejected(self) -> None:
        for label, expression in (
            ("or-ed variable", f"vars.GODOTGS_WINDOWS_GPU_RUNNER == 'true' || {self.STRICT}"),
            ("variable before standard guard", "vars.X == 'true' && " + STANDARD_FORK_GUARD),
            ("negated variable", f"vars.X != 'true' && {self.STRICT}"),
            ("extra conjunct", f"vars.X == 'true' && github.actor == 'me' && {self.STRICT}"),
            ("lowercase variable", f"vars.x == 'true' && {self.STRICT}"),
            ("variable only", "vars.X == 'true'"),
        ):
            with self.subTest(case=label):
                self.assertIsNone(classify_guard(expression))


class RunnerLabelClassificationTests(unittest.TestCase):
    """Routing is by label set, so `self-hosted` being optional must not be a hole."""

    POLICY = RunnerLabelPolicy(
        persistent=frozenset({"windows", "x64", "godotgs", "gpu"}),
        github_hosted=frozenset({"ubuntu-latest"}),
    )

    def test_the_derived_vocabulary_is_real_and_not_degenerate(self) -> None:
        labels = persistent_runner_labels()
        self.assertIn("d3d12", labels, "the persistent runner's custom label was not derived")
        self.assertNotIn(SELF_HOSTED_LABEL, labels, "`self-hosted` must not be in the custom set")
        self.assertNotIn("ubuntu-latest", labels, "a GitHub-hosted image leaked into the vocabulary")

    def _corpus(self, text: str) -> Path:
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        path = Path(directory.name) / "w.yml"
        path.write_text(text, encoding="utf-8")
        return path

    def test_the_vocabulary_is_derived_from_the_workflows_not_hardcoded(self) -> None:
        # Feed it a synthetic corpus: a new persistent-runner label must appear
        # without anyone editing this module.
        corpus = self._corpus("jobs:\n  a:\n    runs-on: [self-hosted, Linux, brand-new-rig]\n")
        self.assertEqual(persistent_runner_labels([corpus]), frozenset({"linux", "brand-new-rig"}))

    def test_a_corpus_without_any_self_hosted_declaration_raises(self) -> None:
        corpus = self._corpus("jobs:\n  a:\n    runs-on: ubuntu-latest\n")
        with self.assertRaises(UnmodelledWorkflowConstruct):
            persistent_runner_labels([corpus])

    def test_a_mixed_case_self_hosted_declaration_is_detected(self) -> None:
        # GitHub matches labels case-insensitively, so `Self-Hosted` is a valid
        # spelling of the declaration and its companions belong in the vocabulary.
        corpus = self._corpus("jobs:\n  a:\n    runs-on: [Self-Hosted, Windows, Brand-New-Rig]\n")
        self.assertEqual(persistent_runner_labels([corpus]), frozenset({"windows", "brand-new-rig"}))

    def test_a_block_form_declaration_raises_instead_of_vanishing(self) -> None:
        # `runs-on:` with the labels on following lines: the inline value is
        # empty, so a substring pre-filter can never see `self-hosted` in it. The
        # scan must reject the shape the way `_parse_runs_on` does, not skip it.
        #
        # The message is asserted, not just the exception type: a corpus whose
        # only declaration is block-form also trips the "no declarations at all"
        # guard at the end of the sweep, so a bare `assertRaises` here would pass
        # against the unfixed scan -- the right exception for the wrong reason.
        corpus = self._corpus(
            "jobs:\n  a:\n    runs-on:\n      - self-hosted\n      - brand-new-rig\n"
        )
        with self.assertRaisesRegex(UnmodelledWorkflowConstruct, "block value"):
            persistent_runner_labels([corpus])

    def test_a_block_form_declaration_cannot_hide_behind_a_flow_form_one(self) -> None:
        # The dangerous arrangement: one ordinary flow-form declaration keeps the
        # scan non-empty, so `declarations` is non-zero and nothing raises at the
        # end -- while a second, block-form declaration contributes no labels at
        # all. The derived vocabulary would then be silently partial, and a label
        # that really does sit on the persistent runner could stay classified
        # GitHub-hosted, dropping an unguarded job out of `self_hosted_jobs`.
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        root = Path(directory.name)
        flow = root / "flow.yml"
        flow.write_text("jobs:\n  a:\n    runs-on: [self-hosted, Windows, godotgs]\n", encoding="utf-8")
        block = root / "block.yml"
        block.write_text(
            "jobs:\n  b:\n    runs-on:\n      - Self-Hosted\n      - brand-new-rig\n",
            encoding="utf-8",
        )
        with self.assertRaisesRegex(UnmodelledWorkflowConstruct, "block value"):
            persistent_runner_labels([flow, block])

    def test_a_multiline_flow_declaration_cannot_hide_behind_an_ordinary_one(self) -> None:
        # The block form leaves the inline value EMPTY, so an empty-value check
        # catches it. The multiline flow form does not: `runs-on: [` is valid YAML
        # with a NON-empty inline value, so it walks straight past that check and
        # into the `self-hosted` substring pre-filter, which sees `[`, finds no
        # `self-hosted` in it, and skips the declaration. Meanwhile the ordinary
        # declaration next to it keeps `declarations` non-zero, so the sweep ends
        # without raising and `brand-new-rig` -- a label that really is on the
        # persistent runner -- never reaches the cross-check in
        # `build_runner_label_policy`. It could then stay declared GitHub-hosted,
        # dropping an unguarded `release_builds.yml` job out of `self_hosted_jobs`.
        #
        # Both spellings are exercised: `[` alone, and `[self-hosted,` -- the
        # second one gets *past* the pre-filter and is then dropped one step later
        # because the fragment `[self-hosted,` is not the label `self-hosted`.
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        root = Path(directory.name)
        ordinary = root / "flow.yml"
        ordinary.write_text(
            "jobs:\n  a:\n    runs-on: [self-hosted, Windows, godotgs]\n", encoding="utf-8"
        )
        for name, text in (
            ("open-bracket", "jobs:\n  b:\n    runs-on: [\n      self-hosted,\n      brand-new-rig,\n    ]\n"),
            ("first-label", "jobs:\n  b:\n    runs-on: [self-hosted,\n      brand-new-rig]\n"),
        ):
            with self.subTest(spelling=name):
                multiline = root / f"{name}.yml"
                multiline.write_text(text, encoding="utf-8")
                # The message is asserted, not just the type: a corpus can trip the
                # "no declarations at all" guard at the end of the sweep for an
                # entirely different reason, and that would be the right exception
                # for the wrong reason. `ordinary` rules that out here anyway, but
                # the assertion says which rejection is being proved.
                with self.assertRaisesRegex(
                    UnmodelledWorkflowConstruct, "multiline flow sequence"
                ):
                    persistent_runner_labels([ordinary, multiline])
                # And the shape must be rejected, not half-parsed: before this was
                # fixed the parser answered `['[']` / `['[self-hosted,']` -- bogus
                # labels invented from a fragment.
                with self.assertRaisesRegex(
                    UnmodelledWorkflowConstruct, "multiline flow sequence"
                ):
                    _parse_runs_on(text.splitlines()[2].split("runs-on:", 1)[1], "b")

    def test_a_runs_on_whose_value_is_elsewhere_is_rejected_not_skipped(self) -> None:
        # The same fail-open shape reached through the other YAML constructs whose
        # value is not on the `runs-on:` line. Each has a non-empty inline value
        # that does not contain `self-hosted`, so each was silently skipped by the
        # pre-filter while the ordinary declaration kept the sweep non-empty.
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        root = Path(directory.name)
        ordinary = root / "flow.yml"
        ordinary.write_text(
            "jobs:\n  a:\n    runs-on: [self-hosted, Windows, godotgs]\n", encoding="utf-8"
        )
        for name, value in (
            ("alias", "*persistent_runner"),
            ("anchor", "&persistent_runner [self-hosted, brand-new-rig]"),
            ("folded-scalar", ">-"),
            ("literal-scalar", "|"),
            ("flow-mapping", "{"),
        ):
            with self.subTest(form=name):
                path = root / f"{name}.yml"
                path.write_text(f"jobs:\n  b:\n    runs-on: {value}\n", encoding="utf-8")
                with self.assertRaisesRegex(
                    UnmodelledWorkflowConstruct, "unmodelled `runs-on:` form"
                ):
                    persistent_runner_labels([ordinary, path])

    def test_an_expression_runs_on_is_still_tolerated_by_the_sweep(self) -> None:
        # The counterweight to the two tests above: `${{ ... }}` IS a complete
        # inline value, so the sweep can honestly conclude it declares no literal
        # `self-hosted` label and move on. Tightening the sweep must not turn every
        # upstream matrix workflow into a hard failure of this guard -- only
        # `_parse_runs_on`, reached when such a job is actually being classified,
        # refuses it.
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        root = Path(directory.name)
        ordinary = root / "flow.yml"
        ordinary.write_text(
            "jobs:\n  a:\n    runs-on: [self-hosted, Windows, godotgs]\n", encoding="utf-8"
        )
        computed = root / "matrix.yml"
        computed.write_text(
            "jobs:\n  b:\n    runs-on: ${{ matrix.runner }}\n", encoding="utf-8"
        )
        self.assertEqual(
            persistent_runner_labels([ordinary, computed]),
            frozenset({"windows", "godotgs"}),
        )
        with self.assertRaisesRegex(UnmodelledWorkflowConstruct, "expression"):
            _parse_runs_on(" ${{ matrix.runner }}", "b")

    def test_custom_labels_without_the_self_hosted_label_are_self_hosted(self) -> None:
        # The hole this class exists for: GitHub routes `[Windows, X64, godotgs]`
        # to the persistent runner, `self-hosted` label or not.
        self.assertEqual(
            classify_runner(["Windows", "X64", "godotgs"], "sneaky", self.POLICY),
            "self-hosted",
        )

    def test_a_custom_label_job_is_swept_into_the_self_hosted_set(self) -> None:
        lines = [
            "jobs:",
            "  sneaky:",
            "    runs-on: [Windows, X64, godotgs]",
            "  hosted:",
            "    runs-on: ubuntu-latest",
        ]
        jobs = parse_jobs(lines)
        self.assertEqual(sorted(self_hosted_jobs(jobs, self.POLICY)), ["sneaky"])
        self.assertIsNone(classify_guard(jobs["sneaky"]["if"]))

    def test_the_self_hosted_label_alone_is_still_self_hosted(self) -> None:
        self.assertEqual(classify_runner(["self-hosted"], "a", self.POLICY), "self-hosted")

    def test_a_single_declared_github_hosted_label_is_hosted(self) -> None:
        self.assertEqual(classify_runner(["ubuntu-latest"], "a", self.POLICY), "github-hosted")

    def test_an_undeclared_image_shaped_label_raises(self) -> None:
        # Round 5/6 classified all of these "github-hosted" purely because they
        # match `^(ubuntu|windows|macos)-...`. Nothing stops a self-hosted runner
        # from carrying exactly such a custom label -- `windows-2022` is the
        # obvious one for a self-hosted Windows Server 2022 box -- so the shape of
        # the string is not evidence about where the job lands. Only the declared
        # inventory in README is.
        for label in ("ubuntu-24.04", "windows-2022", "macos-14", "ubuntu-24.04-arm"):
            with self.subTest(label=label):
                with self.assertRaises(UnmodelledWorkflowConstruct):
                    classify_runner([label], "a", self.POLICY)

    def test_a_multi_image_label_set_raises(self) -> None:
        # The round-6 hole. GitHub routes an array to a runner matching EVERY
        # label, so no GitHub-hosted runner can satisfy two image labels at once;
        # the only machine that can is a self-hosted one carrying both as custom
        # labels. Round 6 answered "github-hosted", which dropped such a job out
        # of `self_hosted_jobs()` -- no fork-guard check, no README check.
        for labels in (
            ["ubuntu-latest", "windows-2022"],
            ["ubuntu-latest", "ubuntu-24.04"],
            ["ubuntu-latest", "macos-14"],
        ):
            with self.subTest(labels=labels):
                with self.assertRaises(UnmodelledWorkflowConstruct):
                    classify_runner(labels, "a", self.POLICY)

    def test_a_multi_image_label_job_cannot_slip_past_the_sweep(self) -> None:
        # End to end: a job with no fork guard and no README entry must make the
        # sweep raise rather than quietly omit it.
        lines = [
            "jobs:",
            "  sneaky:",
            "    runs-on: [ubuntu-latest, windows-2022]",
            "  real:",
            "    runs-on: [self-hosted, Windows, X64, godotgs]",
            "    if: github.event_name != 'pull_request'",
        ]
        jobs = parse_jobs(lines)
        self.assertIsNone(classify_guard(jobs["sneaky"]["if"]))
        with self.assertRaises(UnmodelledWorkflowConstruct):
            self_hosted_jobs(jobs, self.POLICY)

    def test_an_image_shaped_custom_label_job_cannot_slip_past_the_sweep(self) -> None:
        lines = [
            "jobs:",
            "  sneaky:",
            "    runs-on: windows-2022",
            "  real:",
            "    runs-on: [self-hosted, Windows, X64, godotgs]",
            "    if: github.event_name != 'pull_request'",
        ]
        jobs = parse_jobs(lines)
        self.assertIsNone(classify_guard(jobs["sneaky"]["if"]))
        with self.assertRaises(UnmodelledWorkflowConstruct):
            self_hosted_jobs(jobs, self.POLICY)

    def test_an_unknown_label_raises_instead_of_being_called_hosted(self) -> None:
        # Fail closed: a label never seen next to `self-hosted` and not declared
        # GitHub-hosted might route anywhere, and "might" is not "no".
        for labels in (["mystery-rig"], ["godotgs", "mystery-rig"], ["Windows", "arm64"]):
            with self.subTest(labels=labels):
                with self.assertRaises(UnmodelledWorkflowConstruct):
                    classify_runner(labels, "a", self.POLICY)

    def test_a_declared_hosted_label_combined_with_anything_raises(self) -> None:
        # `[ubuntu-latest, godotgs]` needs a machine carrying both; the persistent
        # runner carries `godotgs`, so this must not be waved through as hosted.
        for labels in (["ubuntu-latest", "godotgs"], ["ubuntu-latest", "mystery-rig"]):
            with self.subTest(labels=labels):
                with self.assertRaises(UnmodelledWorkflowConstruct):
                    classify_runner(labels, "a", self.POLICY)

    def test_an_empty_label_set_raises(self) -> None:
        with self.assertRaises(UnmodelledWorkflowConstruct):
            classify_runner([], "a", self.POLICY)


class RunnerLabelPolicyTests(unittest.TestCase):
    """The declared policy is only useful if it is cross-checked against the workflows."""

    DECLARED_PERSISTENT = ["self-hosted", "Windows", "X64", "godotgs", "gpu"]
    DECLARED_HOSTED = ["ubuntu-latest"]

    def _corpus(self, text: str) -> Path:
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        path = Path(directory.name) / "w.yml"
        path.write_text(text, encoding="utf-8")
        return path

    def test_the_real_readme_declares_a_policy_that_covers_the_real_workflows(self) -> None:
        policy = runner_label_policy()
        self.assertIn("rtx3080", policy.persistent)
        self.assertNotIn(SELF_HOSTED_LABEL, policy.persistent)
        self.assertIn("ubuntu-latest", policy.github_hosted)
        self.assertFalse(
            policy.persistent & policy.github_hosted,
            "the declared hosted labels overlap the persistent-runner inventory",
        )

    def test_the_real_readme_policy_classifies_the_real_workflow(self) -> None:
        # Not vacuous: the declared policy has to actually decide every job in
        # release_builds.yml, in both directions.
        jobs = parse_jobs()
        self_hosted = self_hosted_jobs(jobs)
        self.assertTrue(self_hosted)
        self.assertTrue(set(jobs) - set(self_hosted))

    def test_the_real_policy_routes_a_custom_label_only_job_to_the_runner(self) -> None:
        # Anchored to the *shipped* README, not to a synthetic policy: the review
        # question is whether THIS repository's declared labels catch a job that
        # reaches the persistent runner without ever writing `self-hosted`.
        policy = runner_label_policy()
        self.assertEqual(
            classify_runner(["Windows", "X64", "rtx3080"], "sneaky", policy), "self-hosted"
        )
        lines = [
            "jobs:",
            "  sneaky:",
            "    runs-on: [Windows, X64, rtx3080]",
            "  hosted:",
            "    runs-on: ubuntu-latest",
        ]
        jobs = parse_jobs(lines)
        self.assertEqual(sorted(self_hosted_jobs(jobs, policy)), ["sneaky"])
        # ... and it is unguarded, so the fork-guard check has something to fail on.
        self.assertIsNone(classify_guard(jobs["sneaky"]["if"]))

    def test_a_persistent_label_missing_from_the_declaration_raises(self) -> None:
        # A new label bolted onto the runner shows up in the derived vocabulary
        # first; until a human declares it, the guard refuses to classify.
        corpus = self._corpus("jobs:\n  a:\n    runs-on: [self-hosted, Windows, brand-new-rig]\n")
        with self.assertRaises(UnmodelledWorkflowConstruct):
            runner_label_policy([corpus])

    def test_declaring_the_new_label_makes_the_policy_valid_again(self) -> None:
        corpus = self._corpus("jobs:\n  a:\n    runs-on: [self-hosted, Windows, brand-new-rig]\n")
        policy = runner_label_policy(
            [corpus], (self.DECLARED_PERSISTENT + ["brand-new-rig"], self.DECLARED_HOSTED)
        )
        self.assertIn("brand-new-rig", policy.persistent)

    def test_a_mixed_case_declaration_cannot_hide_behind_a_lowercase_one(self) -> None:
        # The fail-open this test exists for: a case-SENSITIVE pre-filter skips
        # the `Self-Hosted` line, while the lowercase declaration in the other
        # file keeps the scan non-empty so nothing raises. `ubuntu-latest` sits on
        # the persistent runner in that second file, yet stays declared
        # GitHub-hosted -- and an unguarded `runs-on: ubuntu-latest` job then
        # drops out of `self_hosted_jobs()` with no fork-guard and no README
        # check. Normalizing first turns that into a hard failure.
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        lower = Path(directory.name) / "a.yml"
        lower.write_text(
            "jobs:\n  real:\n    runs-on: [self-hosted, Windows, X64, godotgs]\n", encoding="utf-8"
        )
        mixed = Path(directory.name) / "b.yml"
        mixed.write_text(
            "jobs:\n  other:\n    runs-on: [Self-Hosted, Windows, X64, godotgs, ubuntu-latest]\n",
            encoding="utf-8",
        )
        # Not vacuous: the lowercase file alone declares a valid policy, so the
        # failure below is caused by the mixed-case line and nothing else.
        self.assertIn(
            "godotgs",
            runner_label_policy([lower], (self.DECLARED_PERSISTENT, self.DECLARED_HOSTED)).persistent,
        )
        with self.assertRaises(UnmodelledWorkflowConstruct):
            runner_label_policy([lower, mixed], (self.DECLARED_PERSISTENT, self.DECLARED_HOSTED))

    def test_a_hosted_label_that_is_also_a_persistent_label_raises(self) -> None:
        # The disjointness the shape-based fallback assumed without evidence.
        with self.assertRaises(UnmodelledWorkflowConstruct):
            build_runner_label_policy(self.DECLARED_PERSISTENT, ["godotgs"], ["godotgs"])
        with self.assertRaises(UnmodelledWorkflowConstruct):
            build_runner_label_policy(self.DECLARED_PERSISTENT, ["self-hosted"], ["godotgs"])

    def test_an_empty_declared_set_raises(self) -> None:
        with self.assertRaises(UnmodelledWorkflowConstruct):
            build_runner_label_policy([], self.DECLARED_HOSTED, [])
        with self.assertRaises(UnmodelledWorkflowConstruct):
            build_runner_label_policy(self.DECLARED_PERSISTENT, [], ["godotgs"])

    def test_the_readme_policy_bullets_are_parsed_not_guessed(self) -> None:
        persistent, hosted = declared_runner_labels()
        self.assertIn("rtx3080", persistent)
        self.assertIn("ubuntu-latest", hosted)
        self.assertNotIn("ubuntu-latest", persistent)

    def test_a_missing_policy_bullet_raises(self) -> None:
        section = "## Runner Trust Boundary\n\n- Nothing declared here.\n"
        with self.assertRaises(UnmodelledWorkflowConstruct):
            _declared_labels_from_section(section, README_PERSISTENT_LABELS_MARKER)

    def test_a_duplicated_policy_bullet_raises(self) -> None:
        # Two declarations are two policies; the guard will not pick one.
        section = (
            "## Runner Trust Boundary\n"
            f"- {README_GITHUB_HOSTED_LABELS_MARKER} `ubuntu-latest`\n"
            f"- {README_GITHUB_HOSTED_LABELS_MARKER} `windows-2022`\n"
        )
        with self.assertRaises(UnmodelledWorkflowConstruct):
            _declared_labels_from_section(section, README_GITHUB_HOSTED_LABELS_MARKER)

    def test_a_policy_bullet_with_no_labels_raises(self) -> None:
        section = f"## Runner Trust Boundary\n- {README_PERSISTENT_LABELS_MARKER} none.\n"
        with self.assertRaises(UnmodelledWorkflowConstruct):
            _declared_labels_from_section(section, README_PERSISTENT_LABELS_MARKER)

    def _hosted_section(self, bullet: str) -> str:
        return f"## Runner Trust Boundary\n{bullet}\n"

    def test_a_well_formed_declaration_is_still_accepted(self) -> None:
        # Guard the guard: the strictness below must not have made every bullet
        # fail, which would turn the tests after it into vacuous assertRaises.
        for bullet in (
            f"- {README_GITHUB_HOSTED_LABELS_MARKER} `ubuntu-latest`",
            f"- {README_GITHUB_HOSTED_LABELS_MARKER} `ubuntu-latest`.",
            f"- {README_GITHUB_HOSTED_LABELS_MARKER} `ubuntu-latest`, `ubuntu-24.04`.",
        ):
            with self.subTest(bullet=bullet):
                self.assertIn(
                    "ubuntu-latest",
                    _declared_labels_from_section(
                        self._hosted_section(bullet), README_GITHUB_HOSTED_LABELS_MARKER
                    ),
                )

    def test_a_negative_or_historical_bullet_is_not_a_declaration(self) -> None:
        # The marker embedded mid-sentence says the opposite of what the guard
        # would read off it. An inverted claim must not satisfy the requirement.
        for bullet in (
            f"- We no longer declare {README_GITHUB_HOSTED_LABELS_MARKER} `ubuntu-latest`.",
            f"- Historically the {README_GITHUB_HOSTED_LABELS_MARKER} `ubuntu-latest`.",
        ):
            with self.subTest(bullet=bullet):
                with self.assertRaises(UnmodelledWorkflowConstruct):
                    _declared_labels_from_section(
                        self._hosted_section(bullet), README_GITHUB_HOSTED_LABELS_MARKER
                    )

    def test_trailing_prose_after_the_declared_list_raises(self) -> None:
        # Every backticked token after the marker used to be read as policy, so a
        # counter-example became a declared label.
        bullet = (
            f"- {README_GITHUB_HOSTED_LABELS_MARKER} `ubuntu-latest`. For example "
            "`windows-2022` is a self-hosted label, not one of these."
        )
        with self.assertRaises(UnmodelledWorkflowConstruct):
            _declared_labels_from_section(
                self._hosted_section(bullet), README_GITHUB_HOSTED_LABELS_MARKER
            )

    def test_trailing_prose_would_otherwise_reach_classify_runner(self) -> None:
        # Why the clause above matters: the scraped counter-example does not stay
        # inert, it becomes a routable "GitHub-hosted" label, and a self-hosted
        # job carrying it then leaves the sweep unguarded and undocumented.
        hosted = {"ubuntu-latest", "windows-2022"}
        policy = build_runner_label_policy(["Windows", "X64", "godotgs"], hosted, ["godotgs"])
        self.assertEqual(classify_runner(["windows-2022"], "sneaky", policy), "github-hosted")

    def test_an_extra_bullet_mentioning_the_marker_raises(self) -> None:
        # Ambiguity is not resolved in favour of the "real" one; two mentions
        # means the guard cannot tell which is the policy.
        section = (
            "## Runner Trust Boundary\n"
            f"- {README_GITHUB_HOSTED_LABELS_MARKER} `ubuntu-latest`\n"
            f"- Note: `windows-2022` is not among the {README_GITHUB_HOSTED_LABELS_MARKER} above.\n"
        )
        with self.assertRaises(UnmodelledWorkflowConstruct):
            _declared_labels_from_section(section, README_GITHUB_HOSTED_LABELS_MARKER)

    def test_the_real_readme_bullets_satisfy_the_strict_clause(self) -> None:
        # The strictness is only credible if the shipped README already meets it.
        section = readme_trust_section()
        self.assertIn(
            "rtx3080", _declared_labels_from_section(section, README_PERSISTENT_LABELS_MARKER)
        )
        self.assertEqual(
            _declared_labels_from_section(section, README_GITHUB_HOSTED_LABELS_MARKER),
            {"ubuntu-latest", "ubuntu-24.04", "windows-latest"},
        )


class GuardFormCrossCheckTests(unittest.TestCase):
    """End-to-end on a *mixed-form* workflow, which the real files cannot produce.

    Both real self-hosted jobs carry the `strict` form and both README tags say
    `strict`, so on the real repository a set-membership check
    (``{forms in README} == {forms in workflow}``) and a per-job check agree.
    Rewriting the production comparison back to set membership would therefore
    stay green against `release_builds.yml`. These cases build a synthetic
    workflow with one `strict` job and one `standard` job and swap the README
    tags between them: the multiset of forms is identical, so only a per-job
    comparison can fail.
    """

    POLICY = RunnerLabelPolicy(
        persistent=frozenset({"windows", "x64", "godotgs", "gpu"}),
        github_hosted=frozenset({"ubuntu-latest"}),
    )
    LINES = [
        "jobs:",
        "  build_strict:",
        "    runs-on: [self-hosted, Windows, X64, godotgs]",
        f"    if: {STRICT_NO_PULL_REQUEST_GUARD}",
        "  build_standard:",
        "    runs-on: [self-hosted, Windows, X64, godotgs]",
        f"    if: ${{{{ {STANDARD_FORK_GUARD} }}}}",
    ]
    MATCHING_BULLET = (
        "- `release_builds.yml` — self-hosted jobs `build_standard` (standard), "
        "`build_strict` (strict). They run on `push` only."
    )
    SWAPPED_BULLET = (
        "- `release_builds.yml` — self-hosted jobs `build_standard` (strict), "
        "`build_strict` (standard). They run on `push` only."
    )

    def _self_hosted(self):
        return self_hosted_jobs(parse_jobs(self.LINES), self.POLICY)

    def test_the_synthetic_workflow_really_is_mixed_form(self) -> None:
        # Guard the guard: if both synthetic jobs ended up on the same form, the
        # swap below would be a no-op and the discrimination test would be
        # vacuous.
        forms = {name: classify_guard(d["if"]) for name, d in self._self_hosted().items()}
        self.assertEqual(forms, {"build_strict": "strict", "build_standard": "standard"})

    def test_matching_annotations_pass(self) -> None:
        self.assertEqual(
            guard_form_violations(
                self._self_hosted(), extract_declared_job_forms(self.MATCHING_BULLET)
            ),
            [],
        )

    def test_swapped_annotations_fail(self) -> None:
        declared = extract_declared_job_forms(self.SWAPPED_BULLET)
        # The multiset of forms is unchanged by the swap, so a set-membership
        # comparison cannot see this.
        self.assertEqual(
            sorted(declared.values()),
            sorted(
                classify_guard(d["if"]) for d in self._self_hosted().values()
            ),
        )
        violations = guard_form_violations(self._self_hosted(), declared)
        self.assertEqual(len(violations), 2, violations)
        self.assertTrue(any("build_strict" in v for v in violations), violations)
        self.assertTrue(any("build_standard" in v for v in violations), violations)

    def test_an_undocumented_self_hosted_job_is_a_violation(self) -> None:
        bullet = "- `release_builds.yml` — self-hosted jobs `build_strict` (strict). On `push`."
        violations = guard_form_violations(self._self_hosted(), extract_declared_job_forms(bullet))
        self.assertEqual(len(violations), 1, violations)
        self.assertIn("build_standard", violations[0])


class ParserFailClosedTests(unittest.TestCase):
    def test_computed_runs_on_raises(self) -> None:
        with self.assertRaises(UnmodelledWorkflowConstruct):
            parse_jobs(["jobs:", "  a:", "    runs-on: ${{ matrix.os }}"])

    def test_block_sequence_runs_on_raises(self) -> None:
        with self.assertRaises(UnmodelledWorkflowConstruct):
            parse_jobs(["jobs:", "  a:", "    runs-on:", "      - self-hosted"])

    def test_missing_runs_on_raises(self) -> None:
        with self.assertRaises(UnmodelledWorkflowConstruct):
            parse_jobs(["jobs:", "  a:", "    needs: b"])

    def test_on_block_keys_are_not_parsed_as_jobs(self) -> None:
        lines = [
            "on:",
            "  pull_request:",
            "    branches: [master]",
            "jobs:",
            "  a:",
            "    runs-on: ubuntu-latest",
        ]
        self.assertEqual(sorted(parse_jobs(lines)), ["a"])

    def test_step_level_if_is_not_read_as_the_job_guard(self) -> None:
        lines = [
            "jobs:",
            "  a:",
            "    runs-on: [self-hosted, Windows]",
            "    steps:",
            "      - name: x",
            "        if: github.event_name != 'pull_request'",
        ]
        self.assertIsNone(parse_jobs(lines)["a"]["if"])

    def test_block_scalar_if_is_joined(self) -> None:
        lines = [
            "jobs:",
            "  a:",
            "    runs-on: ubuntu-latest",
            "    if: |",
            "      github.event_name != 'pull_request' ||",
            "      github.event.pull_request.head.repo.full_name == github.repository",
            "    steps:",
            "      - name: x",
        ]
        self.assertEqual(classify_guard(parse_jobs(lines)["a"]["if"]), "standard")

    def test_flow_sequence_labels_are_split(self) -> None:
        lines = ["jobs:", "  a:", "    runs-on: [self-hosted, Windows, X64, godotgs]"]
        self.assertEqual(parse_jobs(lines)["a"]["runs_on"], ["self-hosted", "Windows", "X64", "godotgs"])
        self.assertEqual(sorted(self_hosted_jobs(parse_jobs(lines))), ["a"])


class ReadmeClauseTests(unittest.TestCase):
    def test_the_real_readme_declares_a_parseable_job_clause(self) -> None:
        self.assertTrue(readme_declared_jobs())

    def test_a_bullet_without_the_marker_raises(self) -> None:
        # Fail closed: prose that stops declaring its job list must break the
        # guard, not silently reduce it to "nothing to check".
        with self.assertRaises(UnmodelledWorkflowConstruct):
            extract_declared_jobs("- `release_builds.yml` — runs on `push` only.")

    def test_a_marker_with_no_names_raises(self) -> None:
        with self.assertRaises(UnmodelledWorkflowConstruct):
            extract_declared_jobs("- `release_builds.yml` — self-hosted jobs: none listed.")

    def test_only_the_declaring_clause_is_read(self) -> None:
        bullet = (
            "- `release_builds.yml` — self-hosted jobs `build_windows`, `build_x`. "
            "They run on `push`/tag/schedule/dispatch only."
        )
        self.assertEqual(extract_declared_jobs(bullet), ["build_windows", "build_x"])

    def test_the_real_readme_tags_every_declared_job_with_a_guard_form(self) -> None:
        forms = readme_declared_job_forms()
        self.assertEqual(sorted(forms), sorted(readme_declared_jobs()))

    def test_per_job_forms_are_read_off_the_clause(self) -> None:
        bullet = (
            "- `release_builds.yml` — self-hosted jobs `build_windows` (strict), "
            "`build_x` (standard). They run on `push` only."
        )
        self.assertEqual(
            extract_declared_job_forms(bullet),
            {"build_windows": "strict", "build_x": "standard"},
        )

    def test_an_untagged_job_raises(self) -> None:
        # Fail closed: an untagged job is an undocumented guard form, not a
        # default one.
        bullet = "- `release_builds.yml` — self-hosted jobs `build_windows` (strict), `build_x`."
        with self.assertRaises(UnmodelledWorkflowConstruct):
            extract_declared_job_forms(bullet)

    def test_an_unknown_form_tag_raises(self) -> None:
        bullet = "- `release_builds.yml` — self-hosted jobs `build_windows` (both)."
        with self.assertRaises(UnmodelledWorkflowConstruct):
            extract_declared_job_forms(bullet)

    def test_a_duplicate_job_declaration_raises(self) -> None:
        bullet = (
            "- `release_builds.yml` — self-hosted jobs `build_windows` (strict), "
            "`build_windows` (standard)."
        )
        with self.assertRaises(UnmodelledWorkflowConstruct):
            extract_declared_job_forms(bullet)


class GuardClassificationTests(unittest.TestCase):
    def test_missing_if_is_not_an_accepted_guard(self) -> None:
        self.assertIsNone(classify_guard(None))

    def test_expression_wrapper_is_accepted(self) -> None:
        self.assertEqual(classify_guard("${{ " + STANDARD_FORK_GUARD + " }}"), "standard")

    def test_strict_form_is_accepted(self) -> None:
        self.assertEqual(classify_guard(STRICT_NO_PULL_REQUEST_GUARD), "strict")

    def test_a_guard_that_admits_fork_prs_is_rejected(self) -> None:
        self.assertIsNone(classify_guard("github.event_name == 'pull_request'"))
        self.assertIsNone(classify_guard("always()"))
        self.assertIsNone(
            classify_guard(STRICT_NO_PULL_REQUEST_GUARD + " || github.event_name == 'pull_request'")
        )

    def test_head_ref_lookalike_is_rejected(self) -> None:
        # `head.repo.fork == false` reads like the standard guard and is not it:
        # it is unset for non-PR events, so the job would stop running on push.
        self.assertIsNone(
            classify_guard(
                "github.event_name != 'pull_request' || github.event.pull_request.head.repo.fork == false"
            )
        )


# ---------------------------------------------------------------------------
# GS-COMBINED-1 (docs/architecture/adr-one-route-many-producers.md section 9.1).
#
# The gate needs a GPU, so its execution job runs on the persistent runner, and it is
# meant to become a required status. Those two facts pull against each other: a
# self-hosted job must skip fork PRs, and a skipped job SATISFIES a required check. The
# ADR's answer is guarded self-hosted jobs plus one hosted status job, and these checks
# make it a tested property rather than a review-time promise:
#
# * every self-hosted job in the workflow carries the standard per-job fork guard;
# * the editor is compiled in `build-linux-editor`, not on the GPU runner: the execution
#   job `needs:` it, compiles nothing, and installs its artifact through
#   linux_gpu_runner.sh (exact commit, run id, sha256) before it runs anything;
# * exactly one GitHub-hosted status job `needs:` both jobs and has
#   `if: ${{ always() }}` as its ONLY job-level condition (anything else could skip it);
# * its step reads both results and passes only when both are `success`. Its script is
#   executed for every combination, so a missing binary can never read as a pass;
# * README's Runner Trust Boundary section names the execution job.

GS_COMBINED_WORKFLOW = WORKFLOW_DIR / "gs_combined_1.yml"
GS_COMBINED_BUILD_JOB = "build-linux-editor"
GS_COMBINED_BUILD_COMMAND = (
    'python -m SCons $GS_COMBINED_SCONS_ARGS $GS_COMBINED_SCONS_CACHE cppdefines="GS_THIRDPARTY_TREE=$tree"'
)
GS_COMBINED_EXECUTION_JOB = "gs-combined-1-gpu"
GS_COMBINED_STATUS_JOB = "gs-combined-1"
GS_COMBINED_TRUSTED_REASON = "gs_combined_requires_trusted_branch"
GS_COMBINED_DRAFT_REASON = "gs_combined_not_run_draft"
GS_COMBINED_NO_BINARY_REASON = "gs_combined_not_run_no_binary"
GS_COMBINED_DRAFT_GUARD = "(github.event_name != 'pull_request' || !github.event.pull_request.draft)"
NEEDS_LINE = re.compile(r"^    needs:\s*(.*)$")


def _job_blocks(lines: List[str]) -> Dict[str, List[str]]:
    blocks: Dict[str, List[str]] = {}
    in_jobs = False
    current: Optional[str] = None
    for line in lines:
        if line.rstrip() == "jobs:":
            in_jobs = True
            continue
        if in_jobs and line.strip() and not line.startswith(" "):
            in_jobs = False
            current = None
        if not in_jobs:
            continue
        match = JOB_KEY.match(line)
        if match:
            current = match.group(1)
            blocks[current] = []
            continue
        if current is not None:
            blocks[current].append(line)
    return blocks


def _job_needs(block: List[str]) -> List[str]:
    for line in block:
        match = NEEDS_LINE.match(line)
        if match:
            value = _strip_comment(match.group(1)).strip()
            if value.startswith("[") and value.endswith("]"):
                return [part.strip() for part in value[1:-1].split(",") if part.strip()]
            if not value:
                raise UnmodelledWorkflowConstruct("block-sequence `needs:` is not modelled; use a flow form")
            return [value]
    return []


def _code_text(block: List[str]) -> str:
    return "\n".join(line for line in block if not line.strip().startswith("#"))


def gs_combined_gate_violations(
    lines: List[str], policy: Optional[RunnerLabelPolicy] = None
) -> List[str]:
    """Every way the GS-COMBINED-1 workflow can break the ADR 9.1 shape."""
    if policy is None:
        policy = runner_label_policy()
    problems: List[str] = []
    jobs = parse_jobs(lines)
    blocks = _job_blocks(lines)
    hosted = {name for name, data in jobs.items() if classify_runner(data["runs_on"], name, policy) == "github-hosted"}
    self_hosted = set(jobs) - hosted
    expected_self_hosted = {GS_COMBINED_BUILD_JOB, GS_COMBINED_EXECUTION_JOB}
    if self_hosted != expected_self_hosted:
        problems.append(f"self-hosted jobs are {sorted(self_hosted)}, expected exactly {sorted(expected_self_hosted)}")
    # Without `cpu` the job also matches the GPU runner's labels: 11 of 38 such builds ran there.
    if "cpu" not in [str(label).lower() for label in jobs.get(GS_COMBINED_BUILD_JOB, {}).get("runs_on") or []]:
        problems.append("the build job must demand the `cpu` label")
    build_text = _code_text(blocks.get(GS_COMBINED_BUILD_JOB, []))
    execution_text = _code_text(blocks.get(GS_COMBINED_EXECUTION_JOB, []))
    if _job_needs(blocks.get(GS_COMBINED_EXECUTION_JOB, [])) != [GS_COMBINED_BUILD_JOB]:
        problems.append(f"the execution job must `needs: {GS_COMBINED_BUILD_JOB}`")
    if re.search(r"\bscons\b", execution_text, re.IGNORECASE):
        problems.append("the execution job must not compile: SCons holds the GPU runner")
    if "continue-on-error" in build_text + execution_text:
        problems.append("neither self-hosted job may use continue-on-error")
    # Flags reach the build one way only: two workflow variables, each defined once and used
    # once, in a command with nothing after them. SCons takes the last of two equal flags.
    code = _code_text(lines)
    if [line.strip() for line in code.splitlines() if "-m SCons" in line] != [GS_COMBINED_BUILD_COMMAND]:
        problems.append(f"the only SCons command must be exactly {GS_COMBINED_BUILD_COMMAND!r}")
    for variable in ("GS_COMBINED_SCONS_ARGS", "GS_COMBINED_SCONS_CACHE"):
        if code.count(variable) != 2 or len(re.findall(rf"^  {variable}: ", code, re.M)) != 1:
            problems.append(f"{variable} must be defined once, at workflow level, and used once")
    if "SCONSFLAGS" in code:
        problems.append("SCONSFLAGS adds flags the contract does not see")
    artifact = "name: godot-linuxbsd-editor-tests-${{ github.sha }}"
    for text, sequence in (
        (build_text, (GS_COMBINED_BUILD_COMMAND,
                      "linux_gpu_runner.sh stage-binary bin/godot.linuxbsd.editor.x86_64 ",
                      "uses: actions/upload-artifact@", artifact)),
        (execution_text, ("uses: actions/download-artifact@", artifact,
                          "linux_gpu_runner.sh install-binary ", "run_runtime_validation.py")),
    ):
        positions = [text.find(needle) for needle in sequence]
        if -1 in positions or positions != sorted(positions):
            problems.append(f"the binary hand-off must contain, in this order: {sequence}")
    for name in sorted(self_hosted):
        expected = f"({STANDARD_FORK_GUARD}) && {GS_COMBINED_DRAFT_GUARD}"
        if _normalize_guard(jobs[name]["if"] or "") != expected:
            problems.append(f"self-hosted job {name!r} must carry the standard fork guard AND the draft exclusion (if={jobs[name]['if']!r})")
    if GS_COMBINED_STATUS_JOB not in jobs:
        problems.append(f"status job {GS_COMBINED_STATUS_JOB!r} is missing")
        return problems
    if GS_COMBINED_STATUS_JOB not in hosted:
        problems.append(f"status job {GS_COMBINED_STATUS_JOB!r} must run on a GitHub-hosted runner")
    raw_if = jobs[GS_COMBINED_STATUS_JOB]["if"]
    if raw_if is None or _normalize_guard(raw_if) != "always()":
        problems.append(f"status job condition must be exactly `${{{{ always() }}}}`, got {raw_if!r}")
    block = blocks.get(GS_COMBINED_STATUS_JOB, [])
    if _job_needs(block) != [GS_COMBINED_BUILD_JOB, GS_COMBINED_EXECUTION_JOB]:
        problems.append(f"status job must `needs:` the build and the execution job and nothing else, got {_job_needs(block)}")
    text = "\n".join(block)
    required = {
        f"BUILD_RESULT: ${{{{ needs.{GS_COMBINED_BUILD_JOB}.result }}}}": "reads the build job's result",
        f"GPU_RESULT: ${{{{ needs.{GS_COMBINED_EXECUTION_JOB}.result }}}}": "reads the execution job's result",
        GS_COMBINED_NO_BINARY_REASON: "names a build that delivered nothing",
        GS_COMBINED_TRUSTED_REASON: "names the fork-PR reason",
        GS_COMBINED_DRAFT_REASON: "names the draft-PR NOT_RUN reason",
        "PR_DRAFT: ${{ github.event.pull_request.draft }}": "passes the draft flag through env",
        "success)": "passes only on success",
        "skipped)": "handles a skipped execution job",
        "*)": "fails every other result",
    }
    for needle, why in required.items():
        if needle not in text:
            problems.append(f"status job step must contain {needle!r} ({why})")
    skipped = text.split("skipped)", 1)[-1].split("*)", 1)[0]
    if (text.count("exit 1") < 3 or "exit 0" in skipped or
            not re.search(r'if \[ "\$GITHUB_EVENT_NAME" = "pull_request" \] && \[ "\$PR_DRAFT" = "true" \]; then\s*'
                          r'echo "::error::gs_combined_not_run_draft: NOT_RUN[^\n]*\n\s*exit 1\s*fi', skipped)):
        problems.append("status job must fail closed on draft, fork and every non-success result")
    script = text.split("        run: |", 1)[-1]
    if "${{" in script:
        problems.append("status script must receive event data through env, never inline expressions")
    if "continue-on-error" in text:
        problems.append("status job must not use continue-on-error")
    status_code = _code_text(block)
    if len(re.findall(r"^      - ", status_code, re.M)) != 1 or re.search(r"^      (?:- |  )if:", status_code, re.M):
        problems.append("the status job must be one step without a condition: a skipped step passes")
    return problems


GS_COMBINED_PR_PATHS_REQUIRED = (
    ".github/workflows/gs_combined_1.yml",
    "tests/runtime/run_runtime_validation.py",
    "tests/runtime/gs_combined_1*",
)
GS_COMBINED_FILTER_NOTE = "in-job change detection"
# CI diet (.github/workflows/AGENTS.md): no self-hosted work on a push to master.
GS_COMBINED_FORBIDDEN_TRIGGERS = ("push",)


def gs_combined_trigger_violations(lines: List[str]) -> List[str]:
    """The path filter (maintainer decision 2026-11-05) applies to pull_request only.

    A workflow-level filter skips the status job too, so it must never reach the
    trusted triggers, the gate's own files must stay inside it, and the README must say
    it has to become in-job change detection before the check is required.

    No `push` trigger (CI diet, maintainer approval 2026-11-07, .github/workflows/AGENTS.md):
    nothing self-hosted runs on a push to master; the nightly schedule covers master.
    """
    problems: List[str] = []
    block: List[str] = []
    in_on = False
    for line in lines:
        if line.rstrip() == "on:":
            in_on = True
            continue
        if in_on and line.strip() and not line.startswith(" "):
            break
        if in_on:
            block.append(line)
    events: Dict[str, List[str]] = {}
    current: Optional[str] = None
    for line in block:
        match = re.match(r"^  ([a-z_]+):", line)
        if match:
            current = match.group(1)
            events[current] = []
        elif current is not None:
            events[current].append(line)
    for event in ("pull_request", "schedule", "workflow_dispatch"):
        if event not in events:
            problems.append(f"trigger {event!r} is missing")
    for event in GS_COMBINED_FORBIDDEN_TRIGGERS:
        if event in events:
            problems.append(f"trigger {event!r} is forbidden: nothing self-hosted runs on a push to master")
    for event, body in events.items():
        text = "\n".join(body)
        if event != "pull_request" and ("paths" in text or "paths-ignore" in text):
            problems.append(f"trigger {event!r} must stay unfiltered")
    pr_text = "\n".join(events.get("pull_request", []))
    if "    types: [opened, synchronize, reopened, ready_for_review]" not in pr_text:
        problems.append("pull_request types must include ready_for_review and subsequent pushes")
    if "paths-ignore" in pr_text:
        problems.append("pull_request must use an explicit `paths:` list, not paths-ignore")
    for needle in GS_COMBINED_PR_PATHS_REQUIRED:
        if f"'{needle}'" not in pr_text:
            problems.append(f"pull_request paths must include {needle!r}")
    return problems


def _posix_bash() -> Optional[str]:
    """A bash that reads a script from stdin. On Windows `bash` can be the WSL launcher."""
    candidates: List[Path] = []
    if os.name == "nt":
        git = shutil.which("git")
        if git:
            root = Path(git).resolve().parent.parent
            candidates += [root / "bin" / "bash.exe", root / "usr" / "bin" / "bash.exe"]
    found = shutil.which("bash")
    if found and "system32" not in found.lower():
        candidates.append(Path(found))
    return next((str(path) for path in candidates if path.is_file()), None)


class GsCombinedGateShapeTests(unittest.TestCase):
    def setUp(self) -> None:
        self.lines = GS_COMBINED_WORKFLOW.read_text(encoding="utf-8").splitlines()
        self.policy = runner_label_policy()

    def _mutated(self, old: str, new: str) -> List[str]:
        text = "\n".join(self.lines)
        self.assertEqual(text.count(old), 1, old)
        return text.replace(old, new).splitlines()

    def _status_script(self) -> str:
        block = "\n".join(_job_blocks(self.lines)[GS_COMBINED_STATUS_JOB])
        return textwrap.dedent(block.split("        run: |\n", 1)[1])

    def test_the_status_passes_only_when_both_jobs_succeeded(self) -> None:
        """Runs the status step's own script for every pair of job results."""
        bash = _posix_bash()
        if bash is None:
            self.fail("no usable bash; the status script cannot be executed")
        results = ("success", "failure", "cancelled", "skipped")
        script = self._status_script()
        for build, gpu, (event, draft) in itertools.product(
            results, results, (("pull_request", "false"), ("pull_request", "true"), ("schedule", ""))
        ):
            with self.subTest(build=build, gpu=gpu, event=event, draft=draft):
                run = subprocess.run(
                    [bash, "-e", "-o", "pipefail", "-s"], input=script, capture_output=True, text=True, timeout=60,
                    env=dict(os.environ, BUILD_RESULT=build, GPU_RESULT=gpu, PR_DRAFT=draft, GITHUB_EVENT_NAME=event),
                )
                passes = build == "success" and gpu == "success"
                self.assertEqual(run.returncode, 0 if passes else 1, run.stdout + run.stderr)
                self.assertEqual("::error::" in run.stdout, not passes, run.stdout)
                if gpu == "skipped":
                    reason = (GS_COMBINED_DRAFT_REASON if draft == "true"
                              else GS_COMBINED_TRUSTED_REASON if build == "skipped"
                              else GS_COMBINED_NO_BINARY_REASON)
                    self.assertIn(f"::error::{reason}:", run.stdout)

    def test_the_three_optimized_producers_build_the_same_editor(self) -> None:
        """GC1 measures performance: its compile flags must not drift from the other producers'."""
        arguments = {}
        for name, variable in (("gs_combined_1.yml", "GS_COMBINED_SCONS_ARGS"), ("gs_game_1.yml", "GS_GAME_SCONS_ARGS"),
                               ("beyond_vram_flythrough.yml", "BVW_SCONS_ARGS")):
            found = re.findall(rf'^  {variable}: "([^"]+)"$', (WORKFLOW_DIR / name).read_text(encoding="utf-8"), re.M)
            self.assertEqual(len(found), 1, name)
            arguments[name] = " ".join(arg for arg in found[0].split() if not arg.startswith("cache_"))
        self.assertEqual(len(set(arguments.values())), 1, arguments)
        flags = arguments["gs_combined_1.yml"].split()
        for flag in ("platform=linuxbsd", "target=editor", "optimize=speed_trace", "dev_build=no", "tests=yes",
                     "gs_native_arch=no"):
            self.assertIn(flag, flags)

    def test_a_pull_request_never_writes_the_world_lanes_object_cache(self) -> None:
        """A wrong object in that cache would end up in a world cache that stays."""
        import test_production_readiness_enforcement as actions

        found = re.findall(r'^  GS_COMBINED_SCONS_CACHE: "([^"]+)"$', "\n".join(self.lines), re.M)
        self.assertEqual(len(found), 1)

        def cache(event: str) -> str:
            return str(actions.evaluate(found[0], {"github.event_name": event}))

        world = set()
        for name in ("gs_game_1.yml", "beyond_vram_flythrough.yml"):
            world |= set(re.findall(r"cache_path=(\S+)", (WORKFLOW_DIR / name).read_text(encoding="utf-8")))
        self.assertEqual(world, {"/opt/actions-runner/godotgs-scons-cache-opt"})
        self.assertEqual(cache("pull_request"), "cache_path=/opt/actions-runner/godotgs-scons-cache cache_limit=50")
        for event in ("schedule", "workflow_dispatch"):
            self.assertEqual(cache(event), "cache_path=/opt/actions-runner/godotgs-scons-cache-opt cache_limit=15")
        # The same for every workflow that a pull request can start on a self-hosted runner.
        for path in sorted(WORKFLOW_DIR.glob("*.yml")):
            text = path.read_text(encoding="utf-8")
            if path == GS_COMBINED_WORKFLOW or not re.search(r"^  pull_request:", text, re.M):
                continue
            with self.subTest(workflow=path.name):
                self.assertFalse(world & set(re.findall(r"cache_path=(\S+)", text)))

    def test_the_workflow_has_the_guarded_shape(self) -> None:
        self.assertEqual(gs_combined_gate_violations(self.lines, self.policy), [])

    def test_the_trigger_shape(self) -> None:
        self.assertEqual(gs_combined_trigger_violations(self.lines), [])

    def test_trigger_mutations_are_caught(self) -> None:
        mutations = {
            "push to master re-added": ("  schedule:\n", "  push:\n    branches: [master]\n  schedule:\n"),
            "dispatch removed": ("  workflow_dispatch: {}\n", ""),
            "schedule filtered": ("    - cron: \"30 7 * * *\"\n", "    - cron: \"30 7 * * *\"\n    paths: ['docs/**']\n"),
            "gate files dropped from the filter": ("      - 'tests/runtime/gs_combined_1*'\n", ""),
            "workflow file dropped from the filter": ("      - '.github/workflows/gs_combined_1.yml'\n", ""),
            "schedule removed": ("  schedule:\n", "  schedule_off:\n"),
            "ready-for-review trigger removed": ("opened, synchronize, reopened, ready_for_review", "opened, synchronize, reopened"),
        }
        for label, (old, new) in mutations.items():
            with self.subTest(mutation=label):
                self.assertNotEqual(gs_combined_trigger_violations(self._mutated(old, new)), [], label)

    def test_the_readme_requires_change_detection_before_required(self) -> None:
        text = README.read_text(encoding="utf-8")
        rows = [line for line in text.splitlines() if line.startswith("| GS-COMBINED-1 Gate |")]
        self.assertEqual(len(rows), 1)
        self.assertIn("path-filtered", rows[0])
        self.assertIn(GS_COMBINED_FILTER_NOTE, rows[0])

    def test_the_readme_names_the_execution_job(self) -> None:
        section = readme_trust_section()
        bullets = [line for line in section.splitlines() if line.lstrip().startswith("- ") and "gs_combined_1.yml" in line]
        self.assertEqual(len(bullets), 1, "README Runner Trust Boundary needs exactly one gs_combined_1.yml bullet")
        self.assertIn(f"`{GS_COMBINED_EXECUTION_JOB}`", bullets[0])
        self.assertIn(f"`{GS_COMBINED_BUILD_JOB}`", bullets[0])
        self.assertIn(GS_COMBINED_TRUSTED_REASON, bullets[0])

    def test_mutations_are_caught(self) -> None:
        guard = "if: ${{ (github.event_name != 'pull_request' || github.event.pull_request.head.repo.full_name == github.repository) && " + GS_COMBINED_DRAFT_GUARD + " }}"
        lookalike = "if: ${{ github.event_name != 'pull_request' || github.event.pull_request.head.repo.fork == false }}"
        # Each self-hosted job carries the guard; the line after it makes the text unique.
        build_guard = guard + "\n    # The `cpu` label"
        gpu_guard = guard + "\n    runs-on: [self-hosted, Linux, X64, gpu]"
        for old in (build_guard, gpu_guard):
            for new in ("if: ${{ true }}", lookalike, guard.replace(" && " + GS_COMBINED_DRAFT_GUARD, "")):
                with self.subTest(guard=old[-30:], mutation=new):
                    mutated = self._mutated(old, old.replace(guard, new))
                    self.assertNotEqual(gs_combined_gate_violations(mutated, self.policy), [])
        mutations = {
            "build moved back to the GPU runner": (
                "    runs-on: [self-hosted, Linux, X64, cpu]\n", "    runs-on: [self-hosted, Linux, X64, gpu]\n"),
            "build may land on the GPU runner": (
                "    runs-on: [self-hosted, Linux, X64, cpu]\n", "    runs-on: [self-hosted, Linux, X64]\n"),
            "GPU job compiles again": (
                'run: bash tests/ci/linux_gpu_runner.sh install-binary "$RUNNER_TEMP/godot-build"',
                "run: " + GS_COMBINED_BUILD_COMMAND),
            "binary not verified": (
                'run: bash tests/ci/linux_gpu_runner.sh install-binary "$RUNNER_TEMP/godot-build"',
                'run: cp "$RUNNER_TEMP"/godot-build/* bin/'),
            "binary not staged with provenance": ("linux_gpu_runner.sh stage-binary bin/", "linux_gpu_runner.sh copy bin/"),
            "flag appended to the command": (GS_COMBINED_BUILD_COMMAND, GS_COMBINED_BUILD_COMMAND + " optimize=none"),
            "flags overridden by a job-level env": (
                "    timeout-minutes: 120\n", "    timeout-minutes: 120\n    env:\n      GS_COMBINED_SCONS_ARGS: optimize=none\n"),
            "flags added through SCONSFLAGS": (
                "    timeout-minutes: 120\n", "    timeout-minutes: 120\n    env:\n      SCONSFLAGS: optimize=none\n"),
            "second build with other flags": (
                "          " + GS_COMBINED_BUILD_COMMAND + "\n",
                "          " + GS_COMBINED_BUILD_COMMAND + "\n          python -m SCons optimize=none\n"),
            "status step skipped on pull requests": (
                "      - name: Fail closed on the GPU execution result\n",
                "      - name: Fail closed on the GPU execution result\n        if: github.event_name != 'pull_request'\n"),
            "status step condition on the first line": (
                "      - name: Fail closed on the GPU execution result\n",
                "      - if: github.event_name != 'pull_request'\n        name: Fail closed on the GPU execution result\n"),
            "GPU job does not wait for the build": ("    needs: build-linux-editor\n", ""),
            "build failure tolerated": (
                "    timeout-minutes: 120\n", "    timeout-minutes: 120\n    continue-on-error: true\n"),
            "build result never read": ("${{ needs.build-linux-editor.result }}", "success"),
            "missing-binary reason dropped": ("::error::" + GS_COMBINED_NO_BINARY_REASON, "::error::no_binary"),
            "status condition gains a clause": (
                "    if: ${{ always() }}\n", "    if: ${{ always() && github.event_name != 'pull_request' }}\n"),
            "status condition replaced by success()": ("    if: ${{ always() }}\n", "    if: ${{ success() }}\n"),
            "status loses needs": ("    needs: [build-linux-editor, gs-combined-1-gpu]\n", ""),
            "status forgets the build": ("    needs: [build-linux-editor, gs-combined-1-gpu]\n", "    needs: gs-combined-1-gpu\n"),
            "status needs another job": (
                "    needs: [build-linux-editor, gs-combined-1-gpu]\n", "    needs: [build-linux-editor, gs-combined-1-gpu, other]\n"),
            "status moved to the runner": (
                "    if: ${{ always() }}\n    runs-on: ubuntu-latest\n",
                "    if: ${{ always() }}\n    runs-on: [self-hosted, Linux, X64, gpu]\n"),
            "fork reason dropped": ("::error::" + GS_COMBINED_TRUSTED_REASON, "::error::trusted_branch_needed"),
            "skipped branch passes": ("""              exit 1
              ;;
            *)""", """              exit 0
              ;;
            *)"""),
            "result never read": ("needs.gs-combined-1-gpu.result", "github.run_id"),
            "draft skip passes": (
                "when the PR is marked ready for review\"\n                exit 1", "when the PR is marked ready for review\"\n                exit 0"),
            "draft reason dropped": ("::error::" + GS_COMBINED_DRAFT_REASON, "::error::draft_skipped"),
            "draft env wiring dropped": ("          PR_DRAFT: ${{ github.event.pull_request.draft }}\n", ""),
        }
        for label, (old, new) in mutations.items():
            with self.subTest(mutation=label):
                self.assertNotEqual(gs_combined_gate_violations(self._mutated(old, new), self.policy), [], label)


if __name__ == "__main__":
    unittest.main(verbosity=2)
