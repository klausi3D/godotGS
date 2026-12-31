#!/usr/bin/env python3
"""Check the displayed GS-COMBINED-1 split panels at the eight screenshot frames.

    python tests/runtime/gs_combined_1_panels.py tests/runtime/build/gs_combined_1/A/record.json

V1 uses this comparison with NumPy and Pillow. The standalone command runs just
the panel check. Exit 0 = match, 1 = mismatch, 2 = invalid evidence. Only the two source
images have recorded RGBA8 digests. The window is checked by its placement and
pixels, which cannot distinguish identical draws or authenticate a replaced run.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import re
from io import BytesIO
from pathlib import Path

import numpy as np
from PIL import Image

import gs_combined_1_verdict as verdict

# Closed sample set of gs_combined_1_harness.gd. Never infer it from surviving PNGs.
SAMPLES = (0, 100, 199, 240, 300, 399, 450, 599)
EVIDENCE_ERRORS = (OSError, SyntaxError, ValueError, Image.DecompressionBombError)


def _require(condition, message):
    if not condition:
        raise ValueError(message)


def _metadata(record, variant):
    split = record.get("split_screen")
    _require(variant in verdict.VARIANTS and record.get("schema") == verdict.SCHEMA
             and record.get("scenario") == f"GS-COMBINED-1 Variant {variant}"
             and record.get("variant") == variant and record.get("frames_requested") == verdict.FRAMES_REQUIRED,
             "expected a matching A/record.json or B/record.json")
    _require(isinstance(split, dict) and split.get("schema") == "gs-combined-1/split/v1"
             and split.get("variant") == variant and split.get("size") == verdict.SPLIT_SIZE
             and split.get("complete") is True and split.get("problem") == ""
             and split.get("frames_requested") == verdict.FRAMES_REQUIRED, "missing or incomplete split capture")
    views = split.get("views")
    _require(isinstance(views, list) and len(views) == 2 and all(isinstance(v, dict) for v in views),
             "expected two views")
    ids = [v.get("viewport_id") for v in views]
    worlds = [v.get("world_id") for v in views]
    _require(all(isinstance(i, str) and re.fullmatch(r"[1-9][0-9]{0,19}", i) for i in ids + worlds)
             and ids[0] != ids[1] and worlds[0] == worlds[1], "invalid viewport or world IDs")
    anchor = verdict._split_clock([v.get("serial_before") for v in views], ids)
    _require(anchor and all(isinstance(v.get("frames"), list) and len(v["frames"]) == verdict.FRAMES_REQUIRED
                            for v in views), "missing split frames or warmup anchor")

    # Paths refer to the producer's user:// directory. Check it for consistency
    # but open only independently computed filenames beside the copied record.
    source_dir = None
    for capture, label in zip([split, *views], ["root", *ids]):
        shots = capture.get("screenshots")
        _require(isinstance(shots, dict) and set(shots) == set(map(str, SAMPLES)), "incomplete screenshot set")
        for i in SAMPLES:
            name = f"split_{label}_{i:03}.png"
            path = shots[str(i)]
            _require(isinstance(path, str), f"missing path for {name}")
            directory, _, filename = path.replace("\\", "/").rpartition("/")
            _require(filename == name and directory.endswith(f"/gs_combined_1/{variant}")
                     and ".." not in directory.split("/") and source_dir in (None, directory),
                     f"inconsistent source for {name}")
            source_dir = directory

    for i in SAMPLES:
        frames = [v["frames"][i] for v in views]
        rows = []
        for side, frame in enumerate(frames):
            _require(isinstance(frame, dict) and isinstance(frame.get("stats"), dict)
                     and type(frame.get("frame")) is int and frame["frame"] == i
                     and frame.get("viewport_id") == ids[side]
                     and frame.get("server_frame") == frame["stats"].get("server_frame"), f"wrong frame at {i}")
            _, pose = verdict._split_reference(side, i)
            _require(all(verdict._matches_vector(frame.get(k), pose, 1e-4) for k in ("camera", "rendered_camera")),
                     f"wrong camera at {i}, side {side}")
            rows.append(dict(frame["stats"], engine_frame=frame.get("engine_frame")))
        pair = verdict._split_clock(rows, ids)
        serial = verdict.FRAME_SERIAL_KEY
        _require(pair and pair[0][serial] == anchor[1][serial] + 2 * i + 1
                 and all(pair[0][k] == anchor[1][k] + i + 1 for k in ("server_frame", "engine_frame")),
                 f"unpaired or stale split draw at {i}")
    return views


def _read(path):
    _require(not path.is_symlink() and path.is_file(), f"missing or linked {path.name}")
    return path.read_bytes()


def _image(path, expected=None):
    data = BytesIO(_read(path))
    with Image.open(data, formats=["PNG"]) as image:
        image.verify()  # Check chunk integrity before decoding any pixels.
    with Image.open(data, formats=["PNG"]) as image:
        _require(list(image.size) == verdict.SPLIT_SIZE and image.mode in ("RGB", "RGBA")
                 and image.n_frames == 1, f"invalid image {path.name}")
        rgba = image.convert("RGBA")
        digest = hashlib.sha256(rgba.tobytes()).hexdigest()
        if expected is not None:
            _require(digest == expected, f"frame digest mismatch in {path.name}")
        return np.asarray(rgba), digest


def _measure(window, eyes, index):
    # _split_view places two half-size TextureRects in the middle half of the window.
    height, width = window.shape[:2]
    refs = [eye[:, :, :3].reshape(height // 2, 2, width // 2, 2, 3).mean(axis=(1, 3)) for eye in eyes]
    for side, ref in enumerate(refs):
        panel = window[height // 4:3 * height // 4, side * width // 2:(side + 1) * width // 2]
        rgb = panel[:, :, :3]
        own = np.abs(rgb - ref)
        mean, maximum = float(own.mean()), float(own.max())
        other = float(np.abs(rgb - refs[1 - side]).mean())
        opaque = bool((panel[:, :, 3] == 255).all() and (eyes[side][:, :, 3] == 255).all())
        content = bool((rgb != rgb[0, 0]).any() and (ref != ref[0, 0]).any())
        yield {"frame": index, "side": side, "own_mean": mean, "own_max": maximum,
               "other_mean": other, "opaque": opaque, "content": content,
               "match": opaque and content and mean < 1 and mean * 2 < other and maximum < 4}


def check(path):
    _require(path.name == "record.json", "expected record.json")
    return check_record(verdict.load_record(path), path.absolute().parent)


def check_record(record, folder):
    """Compare local PNGs against the exact record being judged for V1."""
    _require(isinstance(record, dict), "invalid record")
    views = _metadata(record, folder.name)
    panels = []
    observed = {}
    for i in SAMPLES:
        images = []
        for label, digest in [("root", None)] + [(v["viewport_id"], v["frames"][i].get("frame_digest")) for v in views]:
            _require(label == "root" or isinstance(digest, str), f"missing frame digest at {i}")
            name = f"split_{label}_{i:03}.png"
            image, actual = _image(folder / name, digest)
            # Fixed input at 240 and 300 may legitimately produce identical images.
            key = (label, 240 if 240 <= i < 360 else i)
            _require(observed.setdefault(actual, key) == key, f"duplicate image at {name}")
            images.append(image)
        panels.extend(_measure(images[0], images[1:], i))
    _require([(p["frame"], p["side"]) for p in panels] == [(i, s) for i in SAMPLES for s in (0, 1)],
             "missing or duplicated panel measurements")
    return {"variant": folder.name, "status": "MATCH" if all(p["match"] for p in panels) else "MISMATCH",
            "panels": panels}


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("record", type=Path)
    try:
        result = check(parser.parse_args(argv).record)
    except EVIDENCE_ERRORS as error:
        print(json.dumps({"status": "INVALID", "error": str(error)}))
        return 2
    print(json.dumps(result))
    return 0 if result["status"] == "MATCH" else 1


if __name__ == "__main__":
    raise SystemExit(main())
