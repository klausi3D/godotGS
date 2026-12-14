#!/usr/bin/env python3
"""Static test-evidence guards from the 2026-12-13 audit (Lane H, item 5). Fail closed; GPU-free; no binary.

Three checks, each about a test that can look green while it never exercised what it claims:

``settings-activation`` (audit A4-10, recurring pattern "requested settings mistaken for effective settings")
    A ProjectSettings write to ``rendering/gaussian_splatting/pipeline/*`` in ``tests/runtime`` GDScript must be
    followed, in the same function, by an activation step (``reload_pipeline_feature_set``) or a readback of the
    effective value (an identifier containing ``effective``). The pipeline feature set is read at start-up and by
    ``reload_pipeline_feature_set()`` only; ``settings_changed`` does not reach it (run 48895176811: every
    "divisor 8" arm rendered at divisor 1). A write whose key cannot be resolved but may reach ``pipeline/`` (a
    prefix constant joined with a variable) is treated as a pipeline write. Writes through a local wrapper function
    (``func _setting(key, value): ProjectSettings.set_setting(key, value)``) are followed to their call sites.

``gpu-frame-advance`` (audit A4-1/A4-9)
    A ``[RequiresGPU]`` TEST_CASE that renders (``->render_scene_instance(``, ``->render_instanced(``, or a
    GsTestRouteRender frame) must advance real frames through the shared fixture
    (``modules/gaussian_splatting/tests/gs_test_real_frame.h``: ``gs_end_real_frame`` / ``gs_advance_real_frame``,
    or ``use_real_frames()`` on GsTestRouteRender), or be listed in ``gpu_frame_advance_allowlist`` with a reason.
    Helper functions are followed: a case renders (advances) when it calls a function of its own file, or of a
    ``gs_*.h`` test header, that renders (advances), transitively.

``hlod-cut-opt-out-writes`` (audit A4-2, A4-10)
    Every statement in the test trees that writes ``hlod_runtime_cut_enabled`` = false (the deprecated route opt-out)
    is listed in ``hlod_cut_opt_out_writes``. The list may only shrink.

Both lists live in ``tests/ci/test_evidence_guard_ledgers.json``. Each must equal what the tree contains (a stale
entry fails as loudly as a missing one), and each may only shrink against the immutable review base (the
merge-base with the PR base, resolved as check_environment_skip_marker.py resolves it; never HEAD). A base that
cannot be resolved fails; a base where the ledger file does not exist yet (the change that introduces it) is
reported as ``ABSENT_AT_BASE`` -- a distinct state, never a silent pass -- and only the exact-match check binds.

DECLARED LIMITS (evidence-integrity rule 8):
  * settings-activation reads GDScript only. A write activated in a different function than the one that wrote it
    is flagged (move the activation next to the write). Keys taken from data (``set_setting(key, plan[key])`` with a
    bare variable key) are not resolvable statically and are not checked; no such data source under tests/runtime
    or .github contains a ``pipeline/`` key today.
  * gpu-frame-advance follows helpers by name within one file plus the gs_*.h headers; a helper reached through a
    function pointer, a macro, or another test file is not followed. It proves the fixture is CALLED from the case,
    not that it is called after every frame.
  * hlod-cut-opt-out-writes sees a write where the key and a literal ``false`` share one statement line; a value
    computed elsewhere (``set_setting(CUT_KEY, enabled)``) is not seen.
"""

from __future__ import annotations

import argparse
import importlib.util
import json
import re
import sys
from collections import Counter
from pathlib import Path
from typing import Iterable

ROOT = Path(__file__).resolve().parents[2]
LEDGER_PATH = ROOT / "tests" / "ci" / "test_evidence_guard_ledgers.json"
RUNTIME_DIR = ROOT / "tests" / "runtime"
MODULE_TESTS_DIR = ROOT / "modules" / "gaussian_splatting" / "tests"
OPT_OUT_SCAN_ROOTS = (ROOT / "tests", MODULE_TESTS_DIR)
OPT_OUT_SCAN_EXCLUDES = ("tests/ci/",)  # The guards and their fixtures name the key on purpose.
OPT_OUT_SUFFIXES = {".gd", ".py", ".cpp", ".h", ".json", ".godot", ".cfg", ".tscn"}

PIPELINE_PREFIX = "rendering/gaussian_splatting/pipeline/"
ACTIVATION_RE = re.compile(r"reload_pipeline_feature_set|\b\w*effective\w*\b")

RENDER_TOKENS = ("->render_scene_instance(", "->render_instanced(")
ADVANCE_TOKENS = ("gs_end_real_frame(", "gs_advance_real_frame(", ".use_real_frames()")
TEST_CASE_RE = re.compile(r'TEST_CASE\("([^"]*)"')
# Methods of GsTestRouteRender render; its frame end is conditional on use_real_frames(), so the header contributes
# "renders" but never "advances" (the case must opt in explicitly).
RENDER_ONLY_HEADERS = {"gs_test_route_render.h"}

CUT_KEY_TEXT = "hlod_runtime_cut_enabled"
CUT_KEY_ALIASES = ("LOD_CONFIG_HLOD_RUNTIME_ENABLED_PATH",)

_skip_marker = None


def _base_reader():
    """check_environment_skip_marker's review-base resolution, so both ratchets agree on what the base is."""
    global _skip_marker
    if _skip_marker is None:
        path = Path(__file__).resolve().with_name("check_environment_skip_marker.py")
        spec = importlib.util.spec_from_file_location("gs_env_skip_marker_for_evidence_guards", path)
        if spec is None or spec.loader is None:
            raise RuntimeError(f"cannot load {path}")
        module = importlib.util.module_from_spec(spec)
        sys.modules[spec.name] = module
        spec.loader.exec_module(module)
        _skip_marker = module
    return _skip_marker


def _rel(path: Path, root: Path) -> str:
    return path.resolve().relative_to(root.resolve()).as_posix()


# --------------------------------------------------------------------------------------------------------------------
# C++ helpers


def _strip_cpp_comments(text: str) -> str:
    """Comments replaced by spaces (newlines kept), strings kept, so offsets and line numbers survive."""
    out: list[str] = []
    i, n = 0, len(text)
    while i < n:
        ch = text[i]
        if ch == "/" and text.startswith("//", i):
            end = text.find("\n", i)
            end = n if end < 0 else end
            out.append(" " * (end - i))
            i = end
            continue
        if ch == "/" and text.startswith("/*", i):
            end = text.find("*/", i + 2)
            end = n if end < 0 else end + 2
            out.append("".join(c if c == "\n" else " " for c in text[i:end]))
            i = end
            continue
        if ch in "\"'":
            j = i + 1
            while j < n and text[j] != ch and text[j] != "\n":
                j += 2 if text[j] == "\\" else 1
            out.append(text[i : j + 1])
            i = j + 1
            continue
        out.append(ch)
        i += 1
    return "".join(out)


def _brace_body(text: str, open_index: int) -> tuple[int, int] | None:
    """(start, end) of the text inside the braces opening at ``open_index``; comments must already be stripped."""
    depth = 0
    i, n = open_index, len(text)
    while i < n:
        ch = text[i]
        if ch in "\"'":
            j = i + 1
            while j < n and text[j] != ch:
                j += 2 if text[j] == "\\" else 1
            i = j + 1
            continue
        if ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                return open_index + 1, i
        i += 1
    return None


_CPP_KEYWORDS = {"if", "for", "while", "switch", "catch", "return", "sizeof", "TEST_CASE", "SUBCASE", "else", "do"}
_CPP_FUNCTION_RE = re.compile(r"(?m)^[ \t]*(?:[\w:<>,\*&~\[\] ]+?[\s\*&])?(\w+)\s*\(([^;{}()]|\([^;{}()]*\))*\)\s*(?:const\s*)?(?:noexcept\s*)?(?:override\s*)?\{")


def _cpp_functions(text: str) -> dict[str, str]:
    """Function (or method) name -> body, for definitions in comment-stripped C++ text. Later definitions of one name
    are concatenated (overloads): the name renders if any overload renders."""
    functions: dict[str, str] = {}
    for match in _CPP_FUNCTION_RE.finditer(text):
        name = match.group(1)
        if name in _CPP_KEYWORDS:
            continue
        span = _brace_body(text, match.end() - 1)
        if span is None:
            continue
        functions[name] = functions.get(name, "") + "\n" + text[span[0] : span[1]]
    return functions


def _calls(body: str, names: Iterable[str]) -> bool:
    return any(re.search(r"(?<![\w.])" + re.escape(name) + r"\s*\(", body) or
               re.search(r"[.>]" + re.escape(name) + r"\s*\(", body) for name in names)


def _closure(functions: dict[str, str], direct: set[str]) -> set[str]:
    marked = set(direct)
    changed = True
    while changed:
        changed = False
        for name, body in functions.items():
            if name not in marked and _calls(body, marked):
                marked.add(name)
                changed = True
    return marked


def _render_and_advance_sets(functions: dict[str, str], render_only: set[str]) -> tuple[set[str], set[str]]:
    renders = {n for n, b in functions.items() if any(t in b for t in RENDER_TOKENS)}
    advances = {n for n, b in functions.items() if n not in render_only and any(t in b for t in ADVANCE_TOKENS)}
    advance_functions = {n: b for n, b in functions.items() if n not in render_only}
    return _closure(functions, renders), _closure(advance_functions, advances)


def gpu_frame_advance_violations(root: Path) -> list[dict[str, str]]:
    """Every [RequiresGPU] TEST_CASE that renders without calling the shared real-frame fixture."""
    tests_dir = root / "modules" / "gaussian_splatting" / "tests"
    pool: dict[str, str] = {}
    render_only: set[str] = set()
    for header in sorted(tests_dir.glob("gs_*.h")):
        text = _strip_cpp_comments(header.read_text(encoding="utf-8", errors="replace"))
        for name, body in _cpp_functions(text).items():
            pool[name] = pool.get(name, "") + "\n" + body
            if header.name in RENDER_ONLY_HEADERS:
                render_only.add(name)
    violations: list[dict[str, str]] = []
    for path in sorted(tests_dir.rglob("*")):
        if path.suffix not in {".h", ".cpp"} or path.name.startswith("gs_"):
            continue
        raw = path.read_text(encoding="utf-8", errors="replace")
        if "RequiresGPU" not in raw:
            continue
        text = _strip_cpp_comments(raw)
        local = _cpp_functions(text)
        functions = dict(pool)
        functions.update(local)  # The file's own definitions win over a header's of the same name.
        file_render_only = {n for n in render_only if n not in local}
        renders, advances = _render_and_advance_sets(functions, file_render_only)
        for match in TEST_CASE_RE.finditer(text):
            name = match.group(1)
            if "[RequiresGPU]" not in name:
                continue
            brace = text.find("{", match.end())
            span = _brace_body(text, brace) if brace >= 0 else None
            if span is None:
                violations.append({"path": _rel(path, root), "name": name, "problem": "body not delimitable"})
                continue
            body = text[span[0] : span[1]]
            case_renders = any(t in body for t in RENDER_TOKENS) or _calls(body, renders)
            if not case_renders:
                continue
            case_advances = any(t in body for t in ADVANCE_TOKENS) or _calls(body, advances)
            if not case_advances:
                violations.append({"path": _rel(path, root), "name": name, "problem": "renders without the real-frame fixture"})
    return violations


# --------------------------------------------------------------------------------------------------------------------
# GDScript settings activation


_GD_FUNC_RE = re.compile(r"^(?:static\s+)?func\s+(\w+)\s*\(([^)]*)\)")
_GD_CONST_RE = re.compile(r'^(?:const|var)\s+(\w+)\s*(?::\s*\w+\s*)?:?=\s*(.+?)\s*(?:#.*)?$')


def _strip_gd_comment(line: str) -> str:
    out, quote = [], None
    for ch in line:
        if quote:
            out.append(ch)
            if ch == quote:
                quote = None
            continue
        if ch in "\"'":
            quote = ch
        elif ch == "#":
            break
        out.append(ch)
    return "".join(out)


def _gd_constants(lines: list[str]) -> dict[str, str]:
    constants: dict[str, str] = {}
    for _ in range(3):  # constants built from constants
        for line in lines:
            match = _GD_CONST_RE.match(_strip_gd_comment(line).rstrip())
            if match:
                value = _gd_resolve(match.group(2), constants)
                if value is not None and value.full:
                    constants[match.group(1)] = value.text
    return constants


class _Key:
    def __init__(self, text: str, full: bool):
        self.text = text  # resolved text (the prefix, when not full)
        self.full = full


def _split_top_level_plus(expr: str) -> list[str]:
    parts, depth, quote, cur = [], 0, None, []
    for ch in expr:
        if quote:
            cur.append(ch)
            if ch == quote:
                quote = None
            continue
        if ch in "\"'":
            quote = ch
        elif ch in "([{":
            depth += 1
        elif ch in ")]}":
            depth -= 1
        elif ch == "+" and depth == 0:
            parts.append("".join(cur).strip())
            cur = []
            continue
        cur.append(ch)
    parts.append("".join(cur).strip())
    return parts


def _gd_resolve(expr: str, constants: dict[str, str]) -> _Key | None:
    """The key text an expression builds; a prefix (full=False) when a later part is unknown; None when nothing is known."""
    text = ""
    for part in _split_top_level_plus(expr.strip()):
        literal = re.fullmatch(r'"((?:[^"\\]|\\.)*)"|\'((?:[^\'\\]|\\.)*)\'', part)
        if literal:
            text += literal.group(1) if literal.group(1) is not None else literal.group(2)
        elif re.fullmatch(r"\w+", part) and part in constants:
            text += constants[part]
        else:
            return _Key(text, False) if text else None
    return _Key(text, True)


def _may_be_pipeline(key: _Key) -> bool:
    if key.full:
        return key.text.startswith(PIPELINE_PREFIX)
    return PIPELINE_PREFIX.startswith(key.text) or key.text.startswith(PIPELINE_PREFIX)


def _first_argument(call_tail: str) -> str:
    depth, quote, out = 0, None, []
    for ch in call_tail:
        if quote:
            out.append(ch)
            if ch == quote:
                quote = None
            continue
        if ch in "\"'":
            quote = ch
        elif ch in "([{":
            depth += 1
        elif ch in ")]}":
            if depth == 0:
                break
            depth -= 1
        elif ch == "," and depth == 0:
            break
        out.append(ch)
    return "".join(out).strip()


def _gd_functions(lines: list[str]) -> list[tuple[str, list[str], int, int]]:
    """(name, parameters, first body line index, end index exclusive) for every top-level func."""
    result = []
    starts = []
    for index, line in enumerate(lines):
        match = _GD_FUNC_RE.match(line)
        if match:
            params = [p.split(":")[0].split("=")[0].strip() for p in match.group(2).split(",") if p.strip()]
            starts.append((index, match.group(1), params))
    for k, (index, name, params) in enumerate(starts):
        end = len(lines)
        for j in range(index + 1, len(lines)):
            stripped = lines[j].strip()
            if stripped and not lines[j][0].isspace() and not stripped.startswith("#"):
                end = j
                break
        result.append((name, params, index + 1, end))
    return result


def settings_activation_violations(root: Path) -> list[dict[str, str]]:
    violations: list[dict[str, str]] = []
    for path in sorted((root / "tests" / "runtime").rglob("*.gd")):
        lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
        constants = _gd_constants(lines)
        functions = _gd_functions(lines)
        # Wrappers: functions that pass one of their parameters as set_setting's key.
        wrappers: dict[str, int] = {}
        for name, params, start, end in functions:
            for line in lines[start:end]:
                code = _strip_gd_comment(line)
                at = code.find("ProjectSettings.set_setting(")
                if at >= 0:
                    first = _first_argument(code[at + len("ProjectSettings.set_setting(") :])
                    if first in params:
                        wrappers[name] = params.index(first)
        for name, params, start, end in functions:
            body = [_strip_gd_comment(line) for line in lines[start:end]]
            for offset, code in enumerate(body):
                keys: list[str] = []
                at = code.find("ProjectSettings.set_setting(")
                if at >= 0 and name not in wrappers:
                    keys.append(_first_argument(code[at + len("ProjectSettings.set_setting(") :]))
                for wrapper, index in wrappers.items():
                    for call in re.finditer(r"(?<![\w.])" + re.escape(wrapper) + r"\s*\(", code):
                        tail = code[call.end() :]
                        args, rest = [], tail
                        for _ in range(index + 1):
                            arg = _first_argument(rest)
                            args.append(arg)
                            rest = rest[len(arg):].lstrip()
                            rest = rest[1:] if rest.startswith(",") else rest
                        keys.append(args[index])
                for expr in keys:
                    key = _gd_resolve(expr, constants)
                    if key is None or not _may_be_pipeline(key):
                        continue
                    later = "\n".join(body[offset + 1 :])
                    if ACTIVATION_RE.search(later):
                        continue
                    violations.append({
                        "path": _rel(path, root),
                        "function": name,
                        "line": str(start + offset + 1),
                        "key": key.text + ("" if key.full else "<...>"),
                        "problem": "pipeline setting written without a later reload_pipeline_feature_set or effective-value "
                                   "readback in the same function",
                    })
    return violations


# --------------------------------------------------------------------------------------------------------------------
# hlod_runtime_cut_enabled = false writes


def _normalize_statement(line: str) -> str:
    return re.sub(r"\s+", " ", line).strip()


def opt_out_write_sites(root: Path) -> Counter:
    """(path, normalized statement) -> count, for every statement writing the cut key to false in the test trees."""
    sites: Counter = Counter()
    roots = (root / "tests", root / "modules" / "gaussian_splatting" / "tests")
    seen: set[Path] = set()
    for scan_root in roots:
        for path in sorted(scan_root.rglob("*")):
            if path.suffix not in OPT_OUT_SUFFIXES or not path.is_file() or path in seen:
                continue
            seen.add(path)
            rel = _rel(path, root)
            if rel.startswith(OPT_OUT_SCAN_EXCLUDES):
                continue
            raw = path.read_text(encoding="utf-8", errors="replace")
            if path.suffix in {".cpp", ".h"}:
                text = _strip_cpp_comments(raw)
                lines = text.splitlines()
            else:
                lines = [_strip_gd_comment(line) if path.suffix in {".gd", ".py", ".cfg", ".godot"} else line
                         for line in raw.splitlines()]
            aliases = set(CUT_KEY_ALIASES)
            for line in lines:  # identifiers bound to the key in this file
                bound = re.search(r"\b(\w+)\s*(?::\s*\w+\s*)?=\s*(?:\"[^\"]*" + CUT_KEY_TEXT + r"[^\"]*\"|"
                                  + "|".join(re.escape(a) for a in CUT_KEY_ALIASES) + r")", line)
                if bound:
                    aliases.add(bound.group(1))
            key_re = re.compile(CUT_KEY_TEXT + "|" + "|".join(r"\b" + re.escape(a) + r"\b" for a in sorted(aliases)))
            for line in lines:
                if not key_re.search(line):
                    continue
                if re.search(r"\bfalse\b|\bFalse\b", line) is None:
                    continue
                if re.search(r"\b(?:const|static const|#define)\b", line) and "set_setting" not in line:
                    continue
                sites[(rel, _normalize_statement(line))] += 1
    return sites


# --------------------------------------------------------------------------------------------------------------------
# Ledgers


def _load_ledger(path: Path) -> tuple[dict | None, list[str]]:
    if not path.is_file():
        return None, [f"ledger missing: {path}"]
    try:
        document = json.loads(path.read_text(encoding="utf-8"))
    except json.JSONDecodeError as exc:
        return None, [f"ledger is not valid JSON: {exc}"]
    if not isinstance(document, dict):
        return None, ["ledger is not a JSON object"]
    return document, []


def _allowlist_keys(document: dict) -> tuple[Counter, list[str]]:
    failures: list[str] = []
    keys: Counter = Counter()
    for index, entry in enumerate(document.get("gpu_frame_advance_allowlist", [])):
        if not isinstance(entry, dict) or not all(isinstance(entry.get(f), str) and entry.get(f).strip()
                                                  for f in ("path", "name", "reason")):
            failures.append(f"gpu_frame_advance_allowlist[{index}] needs non-empty path, name and reason: {entry!r}")
            continue
        keys[(entry["path"], entry["name"])] += 1
    return keys, failures


def _opt_out_keys(document: dict) -> tuple[Counter, list[str]]:
    failures: list[str] = []
    keys: Counter = Counter()
    for index, entry in enumerate(document.get("hlod_cut_opt_out_writes", [])):
        if not isinstance(entry, dict) or not all(isinstance(entry.get(f), str) and entry.get(f).strip()
                                                  for f in ("path", "statement", "reason")):
            failures.append(f"hlod_cut_opt_out_writes[{index}] needs non-empty path, statement and reason: {entry!r}")
            continue
        count = entry.get("count", 1)
        if not isinstance(count, int) or count < 1:
            failures.append(f"hlod_cut_opt_out_writes[{index}] count must be a positive integer: {entry!r}")
            continue
        keys[(entry["path"], entry["statement"])] += count
    return keys, failures


def _settings_allow_keys(document: dict) -> tuple[Counter, list[str]]:
    failures: list[str] = []
    keys: Counter = Counter()
    for index, entry in enumerate(document.get("settings_activation_allowlist", [])):
        if not isinstance(entry, dict) or not all(isinstance(entry.get(f), str) and entry.get(f).strip()
                                                  for f in ("path", "function", "key", "reason")):
            failures.append(f"settings_activation_allowlist[{index}] needs non-empty path, function, key and reason: {entry!r}")
            continue
        keys[(entry["path"], f"{entry['function']} {entry['key']}")] += 1
    return keys, failures


def _exact(label: str, current: Counter, listed: Counter) -> list[str]:
    failures = []
    for key in sorted(set(current) | set(listed)):
        have, want = current.get(key, 0), listed.get(key, 0)
        if have > want:
            failures.append(f"{label}: not listed ({have} found, {want} listed): {key[0]} :: {key[1]}")
        elif have < want:
            failures.append(f"{label}: stale entry ({have} found, {want} listed), remove it: {key[0]} :: {key[1]}")
    return failures


def _shrink_only(label: str, listed: Counter, base: Counter) -> list[str]:
    return [
        f"{label}: grew against the review base ({base.get(key, 0)} -> {listed[key]}); the list may only shrink: "
        f"{key[0]} :: {key[1]}"
        for key in sorted(listed) if listed[key] > base.get(key, 0)
    ]


def check(root: Path = ROOT, ledger_path: Path = LEDGER_PATH, base_document=None, base_failures=None,
          use_base: bool = True) -> tuple[list[str], list[str]]:
    """(failures, notes). ``base_document``/``base_failures`` are injectable for the unit tests."""
    failures: list[str] = []
    notes: list[str] = []

    document, ledger_failures = _load_ledger(ledger_path)
    if ledger_failures:
        return failures + ledger_failures, notes
    allow, shape = _allowlist_keys(document)
    failures.extend(shape)
    opt_out, shape = _opt_out_keys(document)
    failures.extend(shape)
    settings_allow, shape = _settings_allow_keys(document)
    failures.extend(shape)

    settings_found: Counter = Counter()
    for v in settings_activation_violations(root):
        settings_found[(v["path"], f"{v['function']} {v['key']}")] += 1
        if (v["path"], f"{v['function']} {v['key']}") not in settings_allow:
            failures.append(f"settings-activation: {v['path']}:{v['line']} ({v['function']}) writes {v['key']}: {v['problem']}")
    for key in sorted(set(settings_allow) - set(settings_found)):
        failures.append(f"settings-activation allowlist: stale entry, remove it: {key[0]} :: {key[1]}")

    frame = Counter()
    undelimited = []
    for v in gpu_frame_advance_violations(root):
        if v["problem"] == "body not delimitable":
            undelimited.append(f"gpu-frame-advance: {v['path']} :: {v['name']}: body not delimitable (fail closed)")
        else:
            frame[(v["path"], v["name"])] += 1
    failures.extend(undelimited)
    failures.extend(_exact("gpu-frame-advance allowlist", frame, allow))
    failures.extend(_exact("hlod-cut-opt-out-writes", opt_out_write_sites(root), opt_out))

    if use_base:
        if base_document is None and base_failures is None:
            base_document, base_failures = _base_reader().baseline_document_at_base(ledger_path)
        if base_failures:
            failures.extend(f"review base: {f}" for f in base_failures)
        elif base_document == _base_reader().ABSENT_AT_BASE:
            notes.append("ABSENT_AT_BASE: the ledger does not exist at the review base (this change introduces it); "
                         "the shrink-only comparison binds from the next change on, the exact-match checks bind now.")
        elif isinstance(base_document, dict):
            base_allow, _ = _allowlist_keys(base_document)
            base_opt, _ = _opt_out_keys(base_document)
            base_settings, _ = _settings_allow_keys(base_document)
            failures.extend(_shrink_only("gpu-frame-advance allowlist", allow, base_allow))
            failures.extend(_shrink_only("hlod-cut-opt-out-writes", opt_out, base_opt))
            failures.extend(_shrink_only("settings-activation allowlist", settings_allow, base_settings))
        else:
            failures.append("review base: the ledger could not be read at the review base")
    else:
        notes.append("NOT_RUN: shrink-only comparison against the review base (--no-base)")
    return failures, notes


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--list", action="store_true", help="print the current gpu-frame-advance and opt-out sites")
    parser.add_argument("--no-base", action="store_true", help="skip the shrink-only comparison (reported as NOT_RUN)")
    args = parser.parse_args(argv)
    if args.list:
        for v in gpu_frame_advance_violations(ROOT):
            print(json.dumps({"path": v["path"], "name": v["name"], "problem": v["problem"]}))
        for (path, statement), count in sorted(opt_out_write_sites(ROOT).items()):
            print(json.dumps({"path": path, "statement": statement, "count": count}))
        for v in settings_activation_violations(ROOT):
            print(json.dumps(v))
        return 0
    failures, notes = check(use_base=not args.no_base)
    for note in notes:
        print(f"[test-evidence-guards] {note}")
    if failures:
        for failure in failures:
            print(f"[test-evidence-guards] FAIL {failure}")
        return 1
    print("[test-evidence-guards] settings-activation, gpu-frame-advance and hlod-cut-opt-out-writes: clean")
    return 0


if __name__ == "__main__":
    sys.exit(main())
