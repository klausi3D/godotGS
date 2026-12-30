"""GS-ROOM-1 flight measurements. Completeness describes the data, never a performance target."""

import math

HZ = 60
MAX_GPU_LAG = 3
# The required scene-time intervals, in seconds, independent of the runtime's actual output.
PHASES = {
    "still_sh": (0, 10), "light_shadow": (10, 22), "glass_reflect": (22, 32),
    "color": (32, 42), "interact": (42, 56), "effects": (56, 64),
    "door": (64, 72), "outdoor": (72, 86), "return": (86, 92),
}
# Cumulative renderer counters. overflow_drop_events is sticky and covers binning and raster cap losses, also for
# draws between two readbacks. sampled_dropped_records_total is only a lower bound.
DROP_COUNTERS = ("drop_signal_samples", "overflow_drop_events", "raster_tile_cap_drop_events",
                 "sampled_dropped_records_total")


def _integer(value):
    return type(value) is int and 0 <= value < 2**63


def _number(value):
    return _integer(value) or (type(value) is float and math.isfinite(value) and value >= 0)


def _require(condition, problem):
    if not condition:
        raise ValueError(problem)


def _distribution(rows, key, start):
    """Nearest rank. Keep every observed time, including a deliberate stall and measured zeros."""
    measured = [row for row in rows if row[key] is not None]
    if not measured:
        return None
    peak = max(measured, key=lambda row: row[key])
    values = sorted(row[key] for row in measured)
    return {
        "samples": len(values),
        **{f"p{p}": values[math.ceil(p * len(values) / 100) - 1] for p in (50, 95, 99)},
        "max": peak[key], "max_frame": peak["frame"], "max_scene_s": peak["frame"] / HZ,
        "max_wall_s": (peak["boundary_usec"] - start) / 1e6,
        "over_8_33": sum(ms > 8.33 for ms in values), "over_25": sum(ms > 25 for ms in values),
    }


def _drops(rows, keep_world_node=True):
    # A level assignment on the same renderer retains its cumulative counters.
    # A missing read or a counter reset leaves the window unverified. A recreated world node has a new
    # renderer that counts from zero, so all it has counted by its first row is new.
    keys = DROP_COUNTERS
    if not all(_integer(row.get(k)) for row in rows for k in keys):
        return None
    totals = dict.fromkeys(keys, 0)
    for left, right in zip(rows, rows[1:]):
        new_renderer = not keep_world_node and left["level"] != right["level"]
        if not new_renderer and any(right[k] < left[k] for k in keys):
            return None
        for key in keys:
            totals[key] += right[key] - (0 if new_renderer else left[key])
    return totals if totals["drop_signal_samples"] else None


def _drop_tail(last, tail):
    """Counter increases after the last draw, or None unless two later readbacks completed.

    One readback is in flight at a time: the first may predate the last draw, the second cannot."""
    if not isinstance(tail, dict) or not all(_integer(row.get(k)) for row in (last, tail) for k in DROP_COUNTERS):
        return None
    added = {k: tail[k] - last[k] for k in DROP_COUNTERS}
    return added if added["drop_signal_samples"] >= 2 and min(added.values()) >= 0 else None


def _losses(drops):
    return any(drops[k] for k in DROP_COUNTERS if k != "drop_signal_samples")


def _admission_error(outdoor):
    """The script counts the nodes it created. Only the renderer's peaks show that it accepted them."""
    copies, admitted, refused = (outdoor.get(k) for k in ("copies", "max_admitted", "max_refused"))
    if not all(_integer(v) for v in (copies, admitted, refused)):
        return "outdoor: missing object count or admission peaks"
    if not 0 < copies == admitted or refused:
        return f"outdoor: {admitted} of {copies} objects admitted, {refused} refused"
    return None


def _contribution(rows):
    # Renderer counters can disprove a continuous draw but cannot prove visibility.
    empty = [r["frame"] for r in rows if r.get("drawn_splats") == 0]
    refused = [r["frame"] for r in rows if _integer(r.get("dropped_sources")) and r["dropped_sources"] > 0]
    unavailable = sum(not _integer(r.get("drawn_splats")) or not _integer(r.get("dropped_sources")) for r in rows)
    return {"without_world_records": empty, "sources_dropped": refused, "unknown": unavailable}


def _window(rows, start, keep_world_node=True):
    frame_ms = _distribution(rows, "frame_ms", start)
    gpu_ms = _distribution(rows, "gpu_ms", start)
    wall_ms = math.fsum(r["frame_ms"] for r in rows)
    memory = [r.get("memory_mib") for r in rows]
    return {
        "frames": len(rows), "wall_ms": wall_ms, "hz": len(rows) * 1000 / wall_ms,
        "frame_ms": frame_ms, "gpu_ms": gpu_ms,
        "gpu_coverage": (gpu_ms["samples"] if gpu_ms else 0) / len(rows),
        "memory_mib": {"start": memory[0], "end": memory[-1],
                       "peak": max(memory) if None not in memory else None,
                       "samples": len(rows) - memory.count(None)},
        "drops": _drops(rows, keep_world_node), "contribution": _contribution(rows),
    }


def _validate_gpu(row, previous):
    """Only explicit gaps may use the 1% allowance. A wrong ID is never a gap."""
    index = row["frame"]
    _require(row.keys() >= {"submission", "gpu_frame", "gpu_ms", "gpu_valid"},
             f"frame {index}: missing GPU fields")
    submission = row["submission"]
    if submission is not None:
        _require(_integer(submission) and submission > previous, f"frame {index}: invalid or stale submission")
        previous = submission
    if row["gpu_valid"] is False:
        _require(row["gpu_frame"] is None and row["gpu_ms"] is None,
                 f"frame {index}: invalid GPU sample must be null")
    else:
        _require(row["gpu_valid"] is True and _integer(row["gpu_frame"]) and row["gpu_frame"] == submission
                 and _number(row["gpu_ms"]), f"frame {index}: invalid or shifted GPU timing")
    return previous


def _validate_observations(rows, anchor, cooldown):
    """Verify each claimed GPU time against the draw reporting it, not just its assigned row."""
    _require(_integer(anchor) and anchor > 0, "missing GPU submission anchor")
    _require(isinstance(cooldown, list) and len(cooldown) == MAX_GPU_LAG, "missing timing cooldown")
    previous = 0
    matched = 0
    for i, observation in enumerate(rows + cooldown):
        submission = anchor + i + 1
        _require(isinstance(observation, dict) and _integer(observation.get("submission"))
                 and observation["submission"] == submission, f"draw {i}: broken GPU submission sequence")
        serial = observation.get("gpu_timing_frame_serial")
        coherent = observation.get("gpu_coherent_frame_serial")
        lag = observation.get("gpu_timing_frames_behind")
        valid = observation.get("gpu_frame_valid")
        _require(all(_integer(v) for v in (serial, coherent, lag)) and type(valid) is bool
                 and "gpu_frame_ms" in observation, f"draw {i}: missing GPU timing observation")
        ms = observation["gpu_frame_ms"]
        if not valid:
            _require(ms is None, f"draw {i}: invalid GPU time must be null")
            continue
        _require(serial > previous and serial == coherent and lag <= MAX_GPU_LAG
                 and submission - serial == lag and _number(ms), f"draw {i}: stale or shifted GPU timing")
        previous = serial
        if anchor < serial <= anchor + len(rows):
            target = rows[serial - anchor - 1]
            _require(target["gpu_valid"] and target["gpu_frame"] == serial and target["gpu_ms"] == ms,
                     f"draw {i}: GPU time assigned to the wrong frame")
            matched += 1
    _require(matched == sum(row["gpu_valid"] for row in rows), "GPU time without a matching observation")


def _validate_frames(rows, schedule, start, end, stall):
    expected = sum((stop - begin) * HZ for begin, stop in schedule.values())
    _require(isinstance(rows, list) and len(rows) == expected, f"expected {expected} frames")
    _require(_integer(start) and _integer(end) and end > start, "invalid capture boundaries")
    previous, serial, pos = start, 0, 0
    for phase, (begin, stop) in schedule.items():
        for local, frame in enumerate(range(begin * HZ, stop * HZ)):
            row = rows[pos]
            pos += 1
            _require(isinstance(row, dict) and row.get("phase") == phase and _integer(row.get("frame"))
                     and row["frame"] == frame and _integer(row.get("local_frame")) and row["local_frame"] == local,
                     f"expected {phase} frame {frame}, local {local}")
            _require(_integer(row.get("drawn_frames")) and row["drawn_frames"] == 1
                     and _integer(row.get("level")) and row["level"] in (0, 1),
                     f"frame {frame}: invalid draw count or level")
            boundary, ms = row.get("boundary_usec"), row.get("frame_ms")
            _require(_integer(boundary) and boundary > previous and _number(ms) and ms > 0
                     and abs(ms - (boundary - previous) / 1000) < 1e-6,
                     f"frame {frame}: frame_ms disagrees with post_draw boundaries")
            previous = boundary
            serial = _validate_gpu(row, serial)
            memory = row.get("memory_mib")
            _require(memory is None or (_number(memory) and memory > 0), f"frame {frame}: invalid memory_mib")
    _require(previous == end, "last post_draw does not match end_usec")
    if stall != -1:
        offset = stall - rows[0]["frame"]
        _require(0 <= offset < len(rows) and rows[offset]["frame_ms"] >= 80,
                 f"requested stall at frame {stall} absent or below 80 ms")


def _switch(rows, phase, destination):
    """Distinguish a request, the level being installed and the first draw of a new source."""
    request = 4140 if phase == "door" else 5280
    start = request - rows[0]["frame"]
    previous = rows[start - 1]
    origin = previous.get("source_generation")
    _require(previous["level"] == 1 - destination and type(origin) is int and origin != 0,
             f"{phase}: missing outgoing world")
    # The yard must remain installed through outdoor and the approach to the
    # return door. Its initial draw still has to occur during the door phase.
    after = [r for r in rows[start:] if phase == "return" or r["frame"] < 5280]
    switching = [r for r in after if r["phase"] == phase]
    level = next((r for r in switching if r["level"] == destination), None)
    draw = next((r for r in switching if type(r.get("source_generation")) is int
                 and r["source_generation"] not in (0, origin) and _integer(r.get("drawn_splats"))
                 and r["drawn_splats"] > 0), None)
    _require(level is not None and draw is not None, f"{phase}: incoming level or draw never observed")
    return {"request": request, "level_installed": level["frame"], "first_new_source_draw": draw["frame"],
            "request_to_draw_ms": (draw["boundary_usec"] - previous["boundary_usec"]) / 1000,
            "mismatch_frames": [r["frame"] for r in after if
                                type(r.get("source_generation")) is not int
                                or r["source_generation"] != (origin if r["level"] != destination else draw["source_generation"])
                                or (r["frame"] >= level["frame"] and r["level"] != destination)]}


def _coverage_errors(overall):
    errors = []
    if overall["gpu_coverage"] < 0.99:
        errors.append(f"GPU coverage {overall['gpu_coverage']:.3%} below 99%")
    if overall["memory_mib"]["samples"] != overall["frames"]:
        errors.append("missing video memory readings")
    return errors


def summarize(record: dict, *, section: str = "", stall_frame: int = -1) -> dict:
    """Check a full flight or one explicitly requested section. No image or release verdict."""
    errors = []
    report = {"complete": False, "errors": errors, "partial": bool(section), "section": section,
              "stall_frame": stall_frame, "overall": None, "phases": {}}
    try:
        _require(isinstance(record, dict) and record.get("schema") == "gs-room-1/flight/v1", "invalid flight schema")
        _require(record.get("complete") is True and record.get("problem") == "", "runtime flight incomplete")
        _require(record.get("section") == section and (section == "" or section in PHASES), "unexpected section")
        _require(type(stall_frame) is int and stall_frame >= -1 and type(record.get("stall_frame")) is int
                 and record["stall_frame"] == stall_frame, "unexpected stall_frame")
        _require(record.get("frame_basis") == "post_draw_to_post_draw" and record.get("render_thread") is False
                 and record.get("scene_hz") == HZ, "unexpected timing basis")
        _require(_number(record.get("warmup_ms")) and record["warmup_ms"] > 0, "missing warmup")
        schedule = {section: PHASES[section]} if section else PHASES
        phases = record.get("phases")
        _require(isinstance(phases, dict) and phases.keys() == schedule.keys(), "unexpected phase list")
        for name, result in phases.items():
            _require(isinstance(result, dict) and result.get("complete") is True, f"{name}: phase incomplete")
        rows, start = record.get("frames"), record.get("start_usec")
        _validate_frames(rows, schedule, start, record.get("end_usec"), stall_frame)
        _validate_observations(rows, record.get("submission_before"), record.get("timing_cooldown"))
        keep_world_node = record.get("keep_world_node")
        _require(type(keep_world_node) is bool, "missing world switch mode")
    except ValueError as exc:
        errors.append(str(exc))
        return report

    overall = report["overall"] = _window(rows, start, keep_world_node)
    report["phases"] = {name: _window([r for r in rows if r["phase"] == name], start, keep_world_node)
                        for name in schedule}
    errors.extend(_coverage_errors(overall))
    # Cover the initial stretch before any requested switch, also for a
    # standalone outdoor or return section which starts in the yard.
    level = int(section in ("outdoor", "return"))
    generation = rows[0].get("source_generation")
    first_request = 5280 if level else 4140
    if not generation or any(r["level"] != level or type(r.get("source_generation")) is not int
                             or r["source_generation"] != generation for r in rows if r["frame"] < first_request):
        errors.append("unexpected initial level or source generation")
    report["switches"] = {}
    for phase, level in (("door", 1), ("return", 0)):
        if phase in schedule:
            try:
                switch = report["switches"][phase] = _switch(rows, phase, level)
                if switch["mismatch_frames"]:
                    errors.append(f"{phase}: level and rendered world disagree")
            except ValueError as exc:
                errors.append(str(exc))
    contribution = overall["contribution"]
    if contribution["unknown"]:
        errors.append("missing world draw or source counters")
    if contribution["without_world_records"] or contribution["sources_dropped"]:
        errors.append("world draw missing or sources dropped")
    drops = overall["drops"]
    if drops is None or any(window["drops"] is None for window in report["phases"].values()):
        errors.append("missing or non-advancing drop readbacks")
    if drops and _losses(drops):
        errors.append("sampled record losses")
    if not keep_world_node and any(a["level"] != b["level"] for a, b in zip(rows, rows[1:])):
        errors.append("losses of the last draws before a recreated world cannot be read")
    tail = report["drop_tail"] = _drop_tail(rows[-1], record.get("drop_tail"))
    if tail is None:
        errors.append("missing loss readbacks after the last draw")
    elif _losses(tail):
        errors.append("record losses reported after the last draw")
    if "outdoor" in schedule:
        problem = _admission_error(phases["outdoor"])
        if problem:
            errors.append(problem)
    report["complete"] = not errors
    return report
