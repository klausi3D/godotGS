#!/usr/bin/env python3
"""What the machine did while GS-COMBINED-1 was measured (#1835). Recording only: nothing here changes a verdict.

* `Recorder` runs beside one variant (run_runtime_validation.py). About once a second it samples the GPU
  through `nvidia-smi` and the CPU through /proc/stat, and it writes `gpu_state.json` next to `record.json`.
  Samples and frames both carry `unix_time`.
* `neighbours` runs in a GitHub-hosted job after the measurement and names the jobs that ran on ci-cpu-1 meanwhile.

A source that gave nothing is `not_recorded` with its reason. A missing sample is never a quiet machine.
"""

from __future__ import annotations

import argparse
import json
import os
import subprocess
import sys
import threading
import time
from datetime import datetime, timedelta, timezone
from pathlib import Path
from typing import Callable, Dict, List, Optional, Sequence, Tuple

SCHEMA = "gs-combined-1/gpu-state/v1"
INTERVAL_SEC = 1.0
PROCESS_INTERVAL_SEC = 5.0
QUERY_TIMEOUT_SEC = 10
#: More than this between the highest and lowest clock of the timed frames is called not stable. A note, not a limit.
CLOCK_SPREAD_PERCENT = 3.0
#: nvidia-smi field -> key in a sample. One unknown field makes nvidia-smi refuse the whole query.
GPU_FIELDS = {
    "clocks.current.graphics": "graphics_mhz", "clocks.current.memory": "memory_mhz", "temperature.gpu": "temperature_c",
    "power.draw": "power_w", "power.limit": "power_limit_w", "utilization.gpu": "utilization_percent",
    "memory.used": "memory_used_mib", "pstate": "pstate", "clocks_throttle_reasons.active": "throttle_reasons",
}
TEXT_KEYS = ("pstate", "throttle_reasons")
STEAL_NOTE = ("steal is the time the hypervisor gave to others. 0 is no proof of a quiet host: "
              "not every hypervisor reports it, and it says nothing about shared power, cooling or memory bandwidth.")
NEIGHBOUR_RUNNER = "ci-cpu-1"
MEASURING_JOB = "GS-COMBINED-1 GPU execution (self-hosted Linux GPU)"
MEASURING_STEP = "Run GS-COMBINED-1 (variants A and B)"
LOOKBACK = timedelta(hours=24)


def _run(command: Sequence[str]) -> str:
    done = subprocess.run(command, capture_output=True, text=True, errors="replace", timeout=QUERY_TIMEOUT_SEC)
    if done.returncode != 0:
        raise RuntimeError(f"{command[0]} exited {done.returncode}: {(done.stdout + done.stderr).strip()[:200]}")
    return done.stdout


def parse_gpu(text: str) -> Dict[str, object]:
    """One CSV row without units. A value nvidia-smi cannot give ("[N/A]") becomes None, never 0."""
    rows = [row for row in text.splitlines() if row.strip()]
    if len(rows) != 1:
        raise ValueError(f"expected one GPU, nvidia-smi printed {len(rows)} rows")
    cells = [cell.strip() for cell in rows[0].split(",")]
    if len(cells) != len(GPU_FIELDS):
        raise ValueError(f"expected {len(GPU_FIELDS)} values, got {len(cells)}")
    sample: Dict[str, object] = {}
    for key, cell in zip(GPU_FIELDS.values(), cells):
        if key in TEXT_KEYS:
            sample[key] = None if cell.startswith("[") else cell
        else:
            try:
                sample[key] = float(cell)
            except ValueError:
                sample[key] = None
    if all(value is None for value in sample.values()):
        raise ValueError("nvidia-smi gave no value at all")
    return sample


def read_gpu() -> Dict[str, object]:
    return parse_gpu(_run(["nvidia-smi", "--query-gpu=" + ",".join(GPU_FIELDS), "--format=csv,noheader,nounits"]))


def read_cpu() -> Tuple[int, int, int]:
    """(all, idle, steal) ticks since boot. guest time is already part of user time."""
    fields = Path("/proc/stat").read_text(encoding="ascii").splitlines()[0].split()
    if fields[0] != "cpu" or len(fields) < 9:
        raise ValueError(f"/proc/stat without a steal column: {' '.join(fields)[:80]}")
    ticks = [int(value) for value in fields[1:9]]
    return sum(ticks), ticks[3] + ticks[4], ticks[7]


def cpu_sample(before: Tuple[int, int, int], after: Tuple[int, int, int]) -> Dict[str, object]:
    total, idle, steal = (b - a for a, b in zip(before, after))
    if total <= 0:
        raise ValueError("no CPU ticks passed between two samples")
    return {"steal_percent": round(100.0 * steal / total, 2), "busy_percent": round(100.0 * (total - idle - steal) / total, 2)}


def read_processes() -> Dict[str, object]:
    """GPU processes this machine can see, as (pid, name, share of the GPU)."""
    sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "ci"))
    try:
        from runner_gpu_contention import parse_nvidia_smi_pmon  # noqa: PLC0415 -- one parser for this output
    finally:
        sys.path.pop(0)
    reading = parse_nvidia_smi_pmon(_run(["nvidia-smi", "pmon", "-c", "1", "-s", "u"]))
    if reading.problem():
        raise ValueError(reading.problem())
    found = []
    for pid, share in sorted(reading.by_pid.items()):
        try:
            name = Path(f"/proc/{pid}/comm").read_text(encoding="utf-8", errors="replace").strip()
        except OSError:
            name = "unknown"
        found.append({"pid": int(pid), "name": name, "gpu_percent": share})
    return {"processes": found}


class Recorder:
    """Samples in the background while the `with` block runs. No fault in here reaches the measured run."""

    def __init__(self, output: Path, *, gpu: Callable[[], Dict[str, object]] = read_gpu,
                 cpu: Callable[[], Tuple[int, int, int]] = read_cpu,
                 processes: Callable[[], Dict[str, object]] = read_processes,
                 interval: float = INTERVAL_SEC, process_interval: float = PROCESS_INTERVAL_SEC) -> None:
        self.output = output
        self._stop = threading.Event()
        self._cpu_before: Optional[Tuple[int, int, int]] = None
        self._read_cpu = cpu
        self._sources = {"gpu": (gpu, interval), "cpu": (self._cpu, interval), "gpu_processes": (processes, process_interval)}
        self.samples: Dict[str, List[Dict[str, object]]] = {name: [] for name in self._sources}
        self.errors: Dict[str, List[str]] = {name: [] for name in self._sources}

    def _cpu(self) -> Optional[Dict[str, object]]:
        before, self._cpu_before = self._cpu_before, self._read_cpu()
        return None if before is None else cpu_sample(before, self._cpu_before)

    def _loop(self, name: str) -> None:
        read, interval = self._sources[name]
        while True:
            try:
                sample = read()
                if sample is not None:
                    self.samples[name].append({"unix_time": round(time.time(), 3), **sample})
            except Exception as exc:  # noqa: BLE001 -- recording must not end the run
                self.errors[name].append(f"{type(exc).__name__}: {exc}"[:300])
            if self._stop.wait(interval):
                return

    def __enter__(self) -> "Recorder":
        self.started = time.time()
        self._threads = [threading.Thread(target=self._loop, args=(name,), daemon=True) for name in self._sources]
        for thread in self._threads:
            thread.start()
        return self

    def __exit__(self, *_exc: object) -> None:
        self._stop.set()
        for thread in self._threads:
            thread.join(QUERY_TIMEOUT_SEC + 5)
        try:
            self.output.parent.mkdir(parents=True, exist_ok=True)
            self.output.write_text(json.dumps(self.result(time.time()), indent=1), encoding="utf-8")
        except OSError as exc:
            print(f"::warning title=GS-COMBINED-1 machine state not recorded::{exc}")

    def result(self, ended: float) -> Dict[str, object]:
        sources = {}
        for name in self._sources:
            samples, errors = list(self.samples[name]), list(self.errors[name])
            times = [self.started, *(float(s["unix_time"]) for s in samples), ended]
            sources[name] = {
                "state": "recorded" if samples else "not_recorded",
                "failed_samples": len(errors), "first_error": errors[0] if errors else None if samples else "no sample was taken",
                "largest_gap_sec": round(max(b - a for a, b in zip(times, times[1:])), 1), "samples": samples,
            }
        return {"schema": SCHEMA, "started": round(self.started, 3), "ended": round(ended, 3), "steal_note": STEAL_NOTE, "sources": sources}


def _span(samples: Sequence[Dict[str, object]], key: str) -> str:
    values = [float(s[key]) for s in samples if s.get(key) is not None]
    return f"{min(values):g} to {max(values):g}" if values else "not given"


def describe(state: Dict[str, object]) -> str:
    """The recording as Markdown lines for the job summary."""
    sources = state["sources"]
    lines = ["Machine state during this variant (recording only, no verdict depends on it):"]
    for name, source in sources.items():
        samples = source["samples"]
        if source["state"] != "recorded":
            lines.append(f"- {name}: **not recorded** ({source['first_error']})")
            continue
        if name == "gpu":
            seen = {key: ", ".join(sorted({str(s[key]) for s in samples if s.get(key) is not None})) or "not given" for key in TEXT_KEYS}
            text = (f"graphics {_span(samples, 'graphics_mhz')} MHz, memory {_span(samples, 'memory_mhz')} MHz, "
                    f"{_span(samples, 'temperature_c')} C, {_span(samples, 'power_w')} W of {_span(samples, 'power_limit_w')} W, "
                    f"state {seen['pstate']}, throttle reasons {seen['throttle_reasons']}")
        elif name == "cpu":
            text = (f"steal {_span(samples, 'steal_percent')} %, busy {_span(samples, 'busy_percent')} % "
                    "(0 % steal is no proof of a quiet host)")
        else:
            names = sorted({f"{p['name']} ({p['pid']})" for s in samples for p in s["processes"]})
            text = (", ".join(names) if names else "none with a share of the GPU") + "; load from outside this VM is not visible here"
        lines.append(f"- {name}: {text}. {len(samples)} samples, {source['failed_samples']} failed, "
                     f"largest gap {source['largest_gap_sec']} s")
    return "\n".join(lines)


def clocks_between(state: Dict[str, object], start: float, end: float) -> List[float]:
    """The graphics clocks sampled within the timed frames."""
    return [s["graphics_mhz"] for s in state["sources"]["gpu"]["samples"]
            if start <= s["unix_time"] <= end and s["graphics_mhz"] is not None]


def clock_text(name: str, clocks: Sequence[float], advice: str = "Do not compare this P1 with other runs.") -> str:
    """The driver lowers the clock of a GPU with little to do, and every frame time rises with it."""
    if len(clocks) < 2:
        return f"{name}, **clock not known**: {len(clocks)} clock samples within the timed frames."
    spread = 100.0 * (max(clocks) - min(clocks)) / max(clocks)
    seen = f"{name} at {min(clocks):g} to {max(clocks):g} MHz ({len(clocks)} samples within the timed frames)"
    if spread > CLOCK_SPREAD_PERCENT:
        return f"{seen}: **clock not stable**, it varied by {spread:.0f} %. {advice}"
    return f"{seen}: no change of the clock above {CLOCK_SPREAD_PERCENT:g} % seen."


def clock_note(state: Dict[str, object], record: Dict[str, object], p1_ms: object) -> str:
    times = [frame["unix_time"] for frame in record["frames"]]
    p1 = f"P1 {p1_ms:.2f} ms" if isinstance(p1_ms, (int, float)) else "P1 (no value)"
    return clock_text(p1, clocks_between(state, min(times), max(times)))


# --- Jobs on the CPU runner during the measurement ---------------------------------------------------------------

def _time(text: Optional[str]) -> Optional[datetime]:
    return datetime.fromisoformat(text.replace("Z", "+00:00")) if text else None


def _gh(path: str) -> Dict[str, object]:
    done = subprocess.run(["gh", "api", path], capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=120)
    if done.returncode != 0:
        raise RuntimeError(f"gh api {path} exited {done.returncode}: {done.stderr.strip()[:200]}")
    return json.loads(done.stdout)


def _pages(api: Callable[[str], Dict[str, object]], path: str, key: str) -> List[Dict[str, object]]:
    items: List[Dict[str, object]] = []
    for page in range(1, 11):
        answer = api(f"{path}{'&' if '?' in path else '?'}per_page=100&page={page}")
        items += answer[key]
        if len(items) >= answer["total_count"]:
            return items
    raise RuntimeError(f"{path}: more than 10 pages")


def measured_window(jobs: Sequence[Dict[str, object]]) -> Tuple[datetime, datetime]:
    for job in jobs:
        if job["name"] == MEASURING_JOB:
            for step in job.get("steps") or []:
                start, end = _time(step.get("started_at")), _time(step.get("completed_at"))
                if step["name"] == MEASURING_STEP and step.get("conclusion") != "skipped" and start and end:
                    return start, end
    raise RuntimeError("the measuring step did not run")


def neighbours(api: Callable[[str], Dict[str, object]], repo: str, run_id: str, attempt: str) -> Dict[str, object]:
    """Jobs on ci-cpu-1 that overlap the measurement. Raises when that cannot be told."""
    start, end = measured_window(_pages(api, f"repos/{repo}/actions/runs/{run_id}/attempts/{attempt}/jobs", "jobs"))
    since = (start - LOOKBACK).strftime("%Y-%m-%dT%H:%M:%SZ")
    found = []
    for run in _pages(api, f"repos/{repo}/actions/runs?created=%3E%3D{since}", "workflow_runs"):
        if run["status"] == "completed" and _time(run["updated_at"]) < start:
            continue
        for job in _pages(api, f"repos/{repo}/actions/runs/{run['id']}/jobs?filter=all", "jobs"):
            began, done = _time(job.get("started_at")), _time(job.get("completed_at"))
            if job.get("runner_name") == NEIGHBOUR_RUNNER and began and began < end and (done is None or done > start):
                found.append({"run_id": run["id"], "workflow": run["name"], "job": job["name"],
                              "started_at": job["started_at"], "completed_at": job.get("completed_at")})
    return {"start": start.isoformat(), "end": end.isoformat(), "runs_since": since, "jobs": sorted(found, key=lambda j: j["started_at"])}


def neighbours_text(result: Dict[str, object]) -> str:
    head = f"Measured {result['start']} to {result['end']}. Jobs on `{NEIGHBOUR_RUNNER}` in that time, from runs created since {result['runs_since']}: "
    return head + ("none." if not result["jobs"] else "\n" + "\n".join(
        f"- {j['workflow']}, run {j['run_id']}, {j['job']}: {j['started_at']} to {j['completed_at'] or 'still running'}" for j in result["jobs"]))


def main(argv: Optional[Sequence[str]] = None, api: Callable[[str], Dict[str, object]] = _gh) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("command", choices=["neighbours"])
    parser.parse_args(argv)
    try:
        text = neighbours_text(neighbours(api, os.environ["GITHUB_REPOSITORY"], os.environ["GITHUB_RUN_ID"], os.environ["GITHUB_RUN_ATTEMPT"]))
    except Exception as exc:  # noqa: BLE001 -- context for a reader, not a gate
        text = f"NOT DETERMINED whether a job ran on `{NEIGHBOUR_RUNNER}` during the measurement: {type(exc).__name__}: {exc}"
        print(f"::warning title=GS-COMBINED-1 neighbours::{text}")
    print(text)
    if os.environ.get("GITHUB_STEP_SUMMARY"):
        with open(os.environ["GITHUB_STEP_SUMMARY"], "a", encoding="utf-8") as handle:
            handle.write(f"### Jobs on {NEIGHBOUR_RUNNER} during the measurement\n\n{text}\n")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
