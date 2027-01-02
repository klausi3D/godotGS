#!/usr/bin/env python3
"""Helper of `.github/workflows/gpu_single.yml`: one test on the GPU runner, for one commit or for two.

resolve  (GitHub-hosted job): check the inputs, resolve `ref` and `base` with the rules of cpu_batch.py.
run      (GPU job): run the test with the binary of each commit, give each one state, write log, report and summary.

States: PASS, FAIL, TIMEOUT, NOT_RUN. A test that matched nothing, asserted nothing or wrote nothing is NOT_RUN.
The run is green only if `ref` is PASS and `base`, if given, is PASS or FAIL. All inputs come from GPU_SINGLE_* variables.
"""

from __future__ import annotations

import hashlib
import json
import os
import re
import signal
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import cpu_batch  # noqa: E402
import run_gpu_harness as harness  # noqa: E402

MAX_MINUTES = 30  # for each commit
LOG_BYTES_MAX = 200 * 1024 * 1024
# The runner has private scans. The test gets these variables empty.
HIDDEN = ("GS_TESTDATA", "GS_ROOM_SCAN", "GS_REAL_SCAN_DIR")
OUTPUT_ENV = "GODOTGS_OUTPUT_DIR"  # files that the test writes there are uploaded
SCRIPT_FOLDER = "tests/runtime"  # the runtime scripts and the helper that they preload (gs_runtime_report.gd) are here
PROJECT = SCRIPT_FOLDER + "/hlod_main_view_project"  # the empty project in which the runtime scenarios run, too
NAMES = {
    "gpu-test": re.compile(r"(?=.*[A-Za-z0-9]{3})[A-Za-z0-9 _*?\[\]().,:;/+=#%>^'-]{3,300}"),
    "runtime-scenario": re.compile(r"[A-Za-z0-9][A-Za-z0-9 _-]{2,99}"),
    "script": re.compile(SCRIPT_FOLDER + r"/(?!.*\.\.)[A-Za-z0-9_][A-Za-z0-9_./-]{0,150}\.gd"),
}
# A script with a parse error never ran. On base that is often a new API that is missing, and not a red proof.
NOT_LOADED = re.compile(r"Can't load (?:the )?script|Failed to load script")
GPU_ARGS = ["--render-thread", "safe", "--display-driver", "x11", "--rendering-driver", "vulkan",
            "--audio-driver", "Dummy", "--fixed-fps", "60"]


class Refused(ValueError):
    pass


def check_inputs(kind: str, name: str, minutes: str) -> int:
    if kind not in NAMES:
        raise Refused(f"kind {kind!r} is not one of {', '.join(NAMES)}")
    if not NAMES[kind].fullmatch(name):
        raise Refused(f"{name!r} is not a valid name for {kind}")
    if not re.fullmatch(r"[0-9]{1,2}", minutes) or not 1 <= int(minutes) <= MAX_MINUTES:
        raise Refused(f"minutes must be 1 to {MAX_MINUTES}, got {minutes!r}")
    return int(minutes)


def resolve(kind: str, name: str, minutes: str, ref: str, base: str, git=cpu_batch._git) -> dict:
    check_inputs(kind, name, minutes)
    # "build" only satisfies the job check of cpu_batch; the rules for the ref are the same.
    shas = {arm: cpu_batch.resolve("build", value, git=git) for arm, value in (("ref", ref), ("base", base)) if value or arm == "ref"}
    if shas.get("base") == shas["ref"]:
        raise Refused("base and ref are the same commit")
    return {
        "ref_sha": shas["ref"],
        "base_sha": shas.get("base", ""),
        "arms": json.dumps([{"arm": arm, "sha": sha} for arm, sha in shas.items()]),
    }


def checked_binary(folder: Path, sha: str, run_id: str) -> Path:
    """The binary that `linux_gpu_runner.sh stage-binary` packed, only if it is from this commit and this run.

    `install-binary` also wants the checkout to be that commit, and base may run with the scripts of ref.
    """
    known = dict(line.split("=", 1) for line in (folder / "build-provenance.txt").read_text(encoding="utf-8").splitlines())
    if (known.get("commit"), known.get("run_id")) != (sha, run_id) or not re.fullmatch(r"godot[a-z0-9_.]+", known.get("binary", "")):
        raise Refused(f"the binary is not from commit {sha} and run {run_id}")
    path = folder / known["binary"]
    if hashlib.sha256(path.read_bytes()).hexdigest() != known.get("sha256"):
        raise Refused("the binary does not match its sha256")
    path.chmod(0o755)
    return path


def command(kind: str, name: str, binary: Path, tree: Path, out: Path, seconds: int) -> list[str]:
    if kind == "gpu-test":
        return [str(binary), "--gs-gpu-test", "--test-case=" + name.replace(",", "\\,")]  # doctest splits at a bare comma
    if kind == "runtime-scenario":
        profiles = json.loads((tree / SCRIPT_FOLDER / "runtime_scenarios.json").read_text(encoding="utf-8"))["profiles"]
        listing = [key for key, data in profiles.items() if name in data.get("gd_tests", [])]
        if not listing:
            raise Refused("no profile of runtime_scenarios.json lists this scenario")
        profile = min(listing, key=lambda key: profiles[key].get("gd_mode") != "gpu-vulkan")
        # --allow-skips: a skip is then reported as "skipped" (NOT_RUN here) and not as a failure.
        return [sys.executable, f"{SCRIPT_FOLDER}/run_runtime_validation.py", "--godot-binary", str(binary), "--profile", profile,
                "--gd-mode", "gpu-vulkan", "--skip-cpp", "--allow-skips", "--gd-test", name, "--gd-timeout", str(seconds),
                "--report-path", str(out / "runtime_report.json")]
    script = (tree / name).resolve()
    if not script.is_file() or (tree / SCRIPT_FOLDER).resolve() not in script.parents:
        raise Refused(f"{name} is not a file of ref")
    return [str(binary), *GPU_ARGS, "--path", str(tree / PROJECT), "--script", str(script)]


def execute(argv: list[str], cwd: Path, env: dict, log: Path, seconds: float) -> tuple[int | None, str]:
    """Exit code, or None and the reason why it was ended. Nothing that it started stays on the runner."""
    posix = os.name == "posix"
    with log.open("wb") as stream:
        proc = subprocess.Popen(argv, cwd=cwd, env=env, stdin=subprocess.DEVNULL, stdout=stream, stderr=subprocess.STDOUT,
                                start_new_session=posix)
        end = time.monotonic() + seconds
        try:
            while True:
                try:
                    return proc.wait(timeout=0.5), ""
                except subprocess.TimeoutExpired:
                    if time.monotonic() > end:
                        return None, f"ended after {seconds:.0f} s"
                    if log.stat().st_size > LOG_BYTES_MAX:
                        return None, "ended because of an endless log"
        finally:
            try:
                os.killpg(proc.pid, signal.SIGKILL) if posix else proc.kill()
            except (ProcessLookupError, PermissionError):
                pass
            proc.wait()


def judge(kind: str, name: str, code: int, text: str, out: Path) -> tuple[str, object, object, str]:
    """(state, cases, assertions, reason) of a test that ended by itself."""
    if kind == "gpu-test":
        seen = harness.BatchResult(name=name, filters=(name,))
        harness._parse_summary(text, seen)
        cases, asserts = seen.test_cases_total, seen.assertions_total
        if not seen.summary_parse_ok:
            if code != 0 and "[GS-GPU] driver=" in text:
                return "FAIL", "-", "-", f"died with exit code {code} before the doctest summary; the log says where"
            return "NOT_RUN", "-", "-", f"no doctest summary, exit code {code}"
        if cases == 0:
            return "NOT_RUN", 0, 0, "no test case matches the filter"
        if code != 0 or seen.test_cases_failed or seen.assertions_failed:
            return "FAIL", cases, asserts, f"{seen.test_cases_failed} cases failed, exit code {code}"
        if asserts == 0:
            return "NOT_RUN", cases, 0, "the cases asserted nothing (skipped?)"
        empty = len(seen.zero_assertion_cases)
        return "PASS", cases, asserts, f"{empty} of the cases asserted nothing" if empty else ""
    if kind == "runtime-scenario":
        try:
            tests = json.loads((out / "runtime_report.json").read_text(encoding="utf-8"))["tests"]
        except (OSError, ValueError, KeyError):
            return "NOT_RUN", "-", "-", f"no report, exit code {code}"
        found = [test for test in tests if test["name"] == name]
        if len(found) != 1 or found[0]["exit_code"] == 127:
            return "NOT_RUN", 0, 0, "the scenario did not start"
        test, asserts = found[0], found[0]["completion"].get("assertions")
        why = "; ".join(test["reasons"])
        if NOT_LOADED.search("\n".join(test["output_tail"])):
            return "NOT_RUN", 0, 0, "the scenario could not be loaded with this binary"
        if test["status"] == "passed" and asserts:
            return "PASS", 1, asserts, why
        state = "TIMEOUT" if test["exit_code"] == 124 else "FAIL" if test["status"] == "failed" else "NOT_RUN"
        return state, 1, asserts or 0, why or "no assertion"
    if NOT_LOADED.search(text):
        return "NOT_RUN", 0, "-", "the script could not be loaded with this binary"
    if code != 0 or "SCRIPT ERROR:" in text:
        return "FAIL", 1, "-", f"exit code {code}" + (", script errors in the log" if "SCRIPT ERROR:" in text else "")
    if not any(path.is_file() for path in (out / "files").rglob("*")):
        return "NOT_RUN", 1, "-", f"the script wrote nothing to {OUTPUT_ENV}"
    return "PASS", 1, "-", "exit code 0 and files written; look at the pictures"


def run_arm(kind: str, name: str, seconds: int, sha: str, run_id: str, tree: Path, packed: Path, out: Path) -> dict:
    user = out.parent.parent / f"gpu-single-user-{out.name}"  # own user:// for each commit
    start, row = time.monotonic(), {}
    try:
        for folder in (out / "files", user):
            folder.mkdir(parents=True)
        env = {**os.environ, **dict.fromkeys(HIDDEN, ""), OUTPUT_ENV: str(out / "files"), "XDG_DATA_HOME": str(user)}
        argv = command(kind, name, checked_binary(packed, sha, run_id), tree, out, seconds)
        start = time.monotonic()
        code, ended = execute(argv, tree, env, out / "log.txt", seconds)
        text = (out / "log.txt").read_text(encoding="utf-8", errors="replace")
        row = dict(zip(("state", "cases", "assertions", "reason"),
                       ("TIMEOUT", "-", "-", ended) if code is None else judge(kind, name, code, text, out)))
        print(f"--- last lines of the log of {out.name}\n" + "\n".join(text.splitlines()[-40:]), flush=True)
    except (Refused, OSError, ValueError, KeyError) as exc:
        row = {"state": "NOT_RUN", "cases": "-", "assertions": "-", "reason": str(exc)}
    return {"commit": sha, **row, "seconds": round(time.monotonic() - start, 1)}


def verdict(rows: dict) -> tuple[bool, str]:
    ref, base = rows["ref"]["state"], rows["base"]["state"] if "base" in rows else None
    green = ref == "PASS" and base in (None, "PASS", "FAIL")
    if not green:
        return False, f"RED: ref is {ref}" + (f", base is {base}" if base else "")
    return True, {None: "ref green", "FAIL": "base red, ref green",
                  "PASS": "ref green and base green: no red proof, only a comparison"}[base]


def gpu_name() -> str:
    try:
        done = subprocess.run(["nvidia-smi", "--query-gpu=name,driver_version", "--format=csv,noheader"],
                              capture_output=True, text=True, timeout=30, check=True)
        return done.stdout.strip() or "unknown"
    except (OSError, subprocess.SubprocessError):
        return "unknown"


def summary(kind: str, name: str, minutes: int, gpu: str, rows: dict) -> str:
    lines = [f"### One GPU test: {verdict(rows)[1]}", "", f"`{kind}` `{name}`, limit {minutes} min for each commit, GPU: {gpu}", "",
             "| | Commit | State | Cases | Assertions | Time | Reason |", "| --- | --- | --- | --- | --- | --- | --- |"]
    for arm, row in rows.items():
        reason = re.sub(r"[|`<>\r\n]+", " ", row["reason"])[:300]
        lines.append(f"| {arm} | `{row['commit']}` | {row['state']} | {row['cases']} | {row['assertions']} | {row['seconds']} s | {reason} |")
    return "\n".join(lines) + "\n"


def run(env) -> int:
    kind, name = env["GPU_SINGLE_KIND"], env["GPU_SINGLE_NAME"]
    minutes = check_inputs(kind, name, env["GPU_SINGLE_MINUTES"])
    temp, rows = Path(env["RUNNER_TEMP"]), {}
    out = temp / "gpu-single"
    for arm in ("ref", "base"):
        sha = env[f"GPU_SINGLE_{arm.upper()}_SHA"]
        if sha or arm == "ref":
            rows[arm] = run_arm(kind, name, minutes * 60, sha, env["GITHUB_RUN_ID"], Path(env["GITHUB_WORKSPACE"]) / arm,
                                temp / "gpu-single-binaries" / f"gpu-single-binary-{arm}", out / arm)
    gpu = gpu_name()
    (out / "report.json").write_text(json.dumps({"kind": kind, "name": name, "gpu": gpu, "verdict": verdict(rows)[1], **rows}, indent=2), encoding="utf-8")
    text = summary(kind, name, minutes, gpu, rows)
    print(text)
    with open(env["GITHUB_STEP_SUMMARY"], "a", encoding="utf-8") as stream:
        stream.write(text)
    return 0 if verdict(rows)[0] else 1


def main(argv: list[str], env=os.environ) -> int:
    try:
        if argv == ["run"]:
            return run(env)
        if argv != ["resolve"]:
            raise Refused("usage: gpu_single.py resolve|run")
        found = resolve(*(env[f"GPU_SINGLE_{key}"] for key in ("KIND", "NAME", "MINUTES", "REF", "BASE")))
        with open(env["GITHUB_OUTPUT"], "a", encoding="utf-8") as stream:
            stream.writelines(f"{key}={value}\n" for key, value in found.items())
        print(f"gpu_single: {found}")
    except (Refused, cpu_batch.BatchError) as exc:
        print(f"gpu_single: REFUSED: {exc}", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
