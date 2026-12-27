#!/usr/bin/env python3
"""Decide `815_ready` from the GPU painterly refusal proof (PR-11b-2, OD-4a).

`815_ready` used to rest on `scripts/tools/run_painterly_regression.gd`, which
compiled the screen-space painterly resolve shader for CPU demo scenes. That
harness was deleted with the pass (PR-11b-2). The toggle smoke
(`tests/examples/godot/test_toggle_painterly.gd`) asserts nothing -- headless it
reports 0 visible splats and still exits 0 -- so it cannot carry a readiness
claim.

The evidence is now `_run_painterly_refusal_proof()` in
`tests/runtime/test_hlod_resident_main_view.gd` (scenario `Resident HLOD Main
View`, profile `streaming-gpu-ci`). The same GPU job runs that profile before
the collector, and on every event where the collector runs (run_evidence implies
run_streaming_heavy in baseline_qa.yml). This script reads that runtime report
and is true ONLY when all of these hold:

* the report exists, parses, and holds the scenario with status `passed`;
* the proof ran in all three scenes (`whole`, `paged`, `no_world`);
* in each scene, with painterly on: the refusal reason is the one key, the
  refusal counter rose by at least 9 over the 10 stable frames, the
  route stayed `active`, and the content was drawn (the wall for the two world
  scenes, the object for `no_world`);
* the `paged` world still streams with painterly on (`hlod_streaming`), so it
  neither left its route nor was loaded into memory.

The verdict also repeats the `commit` and `godot_version` of the report, null when it has none.
They do not decide `ready`: the release candidate gate compares them with the candidate (#1863).

Anything missing or malformed is NOT a pass: the verdict is false, and `ran` says
whether the proof was found at all, so "did not run" and "ran and failed" stay
distinguishable. There is no default to true.

Usage: painterly_refusal_evidence.py <runtime report json>   (prints one JSON line)
"""

from __future__ import annotations

import json
import sys
from pathlib import Path
from typing import Any, Dict, List

SCENARIO = "Resident HLOD Main View"
SCENES = ("whole", "paged", "no_world")
REFUSAL_KEY = "painterly_pending_per_splat_stylisation"
MIN_REFUSED_DELTA = 9


def _int(value: Any) -> int | None:
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return None
    return int(value)


def evaluate(report_path: Path) -> Dict[str, Any]:
    """Return {"ready": bool, "ran": bool, "reasons": [...]} for the report at report_path."""
    reasons: List[str] = []
    verdict: Dict[str, Any] = {"ready": False, "ran": False, "report": str(report_path), "reasons": reasons,
                               "commit": None, "godot_version": None}
    if not report_path.is_file():
        reasons.append(f"not run: runtime report missing ({report_path})")
        return verdict
    try:
        report = json.loads(report_path.read_text(encoding="utf-8-sig"))
    except (OSError, ValueError) as exc:
        reasons.append(f"not run: runtime report unreadable ({exc})")
        return verdict
    if isinstance(report, dict):
        verdict.update(commit=report.get("commit"), godot_version=report.get("godot_version"))
    tests = report.get("tests") if isinstance(report, dict) else None
    matches = [t for t in tests or [] if isinstance(t, dict) and t.get("name") == SCENARIO]
    if len(matches) != 1:
        reasons.append(f"not run: scenario '{SCENARIO}' appears {len(matches)} time(s) in the report")
        return verdict
    test = matches[0]
    metrics = test.get("metrics") if isinstance(test.get("metrics"), dict) else {}
    present = [scene for scene in SCENES if isinstance(metrics.get(f"painterly_refusal_{scene}"), dict)]
    verdict["ran"] = bool(present)
    if test.get("status") != "passed":
        reasons.append(f"scenario status is '{test.get('status')}', not 'passed'")
    for scene in SCENES:
        block = metrics.get(f"painterly_refusal_{scene}")
        if not isinstance(block, dict):
            reasons.append(f"{scene}: proof did not run (no painterly_refusal_{scene} metrics)")
            continue
        on = block.get("on")
        if not isinstance(on, dict):
            reasons.append(f"{scene}: no painterly-on phase recorded")
            continue
        if on.get("refusal") != REFUSAL_KEY:
            reasons.append(f"{scene}: refusal reason is {on.get('refusal')!r}, not '{REFUSAL_KEY}'")
        delta = _int(on.get("refused_delta"))
        if delta is None or delta < MIN_REFUSED_DELTA:
            reasons.append(f"{scene}: refusal counter rose by {on.get('refused_delta')!r}, need >= {MIN_REFUSED_DELTA}")
        if on.get("hlod_reason") != "active":
            reasons.append(f"{scene}: hlod_reason = {on.get('hlod_reason')!r}, need 'active'")
        if scene == "paged" and on.get("hlod_streaming") is not True:
            reasons.append(f"{scene}: hlod_streaming = {on.get('hlod_streaming')!r}, need True (the world left its route)")
        counts = on.get("counts") if isinstance(on.get("counts"), dict) else {}
        drawn_key = "instance" if scene == "no_world" else "wall"
        drawn = _int(counts.get(drawn_key))
        if drawn is None or drawn <= 0:
            reasons.append(f"{scene}: content not drawn ({drawn_key} pixels = {counts.get(drawn_key)!r})")
    verdict["ready"] = not reasons
    return verdict


def main(argv: List[str]) -> int:
    if len(argv) != 2:
        print(json.dumps({"ready": False, "ran": False, "reasons": ["usage: painterly_refusal_evidence.py <report>"]}))
        return 2
    print(json.dumps(evaluate(Path(argv[1]))))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
