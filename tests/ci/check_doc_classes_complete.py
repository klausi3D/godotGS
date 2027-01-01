#!/usr/bin/env python3
"""Guard: every ClassDB-registered Gaussian Splatting class has a documented
doc_classes XML (present, well-formed, non-empty brief_description).

The module registers its editor/scripting classes via GDREGISTER_CLASS /
GDREGISTER_ABSTRACT_CLASS in register_types.cpp. Each such class must ship a
doc_classes/<Class>.xml with a real brief so the class reference is not blank in
the editor and docs. This locks in G6 (docs true) against a new class landing
without documentation.

It also compares the property defaults in GaussianSplatNode3D.xml with the member
initializers in gaussian_splat_node_3d.h (#1187: eight documented defaults were
wrong). Defaults that the constructor or another class sets are listed in
NODE3D_DEFAULTS_NOT_COMPARED and are not checked; only `--doctool` sees those.
Every run also
puts wrong defaults into the XML in memory and requires each one to be reported.
"""

from __future__ import annotations

import re
import sys
import xml.parsers.expat  # low-level well-formedness check; not the ElementTree API Bandit B314 warns about
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
MODULE = ROOT / "modules" / "gaussian_splatting"
REGISTER_TYPES = MODULE / "register_types.cpp"
DOC_CLASSES = MODULE / "doc_classes"
CONFIG_PY = MODULE / "config.py"
NODE3D_HEADER = MODULE / "nodes" / "gaussian_splat_node_3d.h"

# Property -> where its default really comes from.
NODE3D_DEFAULTS_NOT_COMPARED = {
    "quality/lod_bias": "the Balanced preset, applied by the constructor",
    "quality/max_splat_count": "the Balanced preset, applied by the constructor",
    "debug/show_tile_grid": "a project setting, read by the constructor",
    "debug/show_density_heatmap": "a project setting, read by the constructor",
    "debug/show_performance_hud": "a project setting, read by the constructor",
    "debug/show_residency_hud": "a project setting, read by the constructor",
    "tint": "GSRegionOverrideState",
    "tint_strength": "GSRegionOverrideState",
    "emission": "GSRegionOverrideState",
}

# Capture the leaf class name, tolerating a namespace qualifier - ClassDB and the
# doc XML are keyed by the leaf, so GDREGISTER_CLASS(GaussianSplatting::Foo) -> Foo.
_REGISTER_RE = re.compile(r"\bGDREGISTER(?:_ABSTRACT|_INTERNAL|_RUNTIME)?_CLASS\(\s*(?:\w+::)*(\w+)\s*\)")
# The doc build (doc_data.gen.h generation + class.xsd validation) is the authority
# on XML well-formedness; this guard only needs the class name and the brief text,
# so it scans with targeted regexes instead of an XML parser (avoids Bandit B314 on
# untrusted-XML parsing, which does not apply to these in-repo files either way).
_CLASS_NAME_RE = re.compile(r'<class\s+name="([^"]+)"')
_BRIEF_RE = re.compile(r"<brief_description>(.*?)</brief_description>", re.DOTALL)


_MEMBER_RE = re.compile(r"<member\s([^>]*)>")
_ATTRIBUTE_RE = re.compile(r'(\w+)="([^"]*)"')
_VALUE_TYPES = {"bool", "int", "float", "Vector3"}


def _enum_values(header: str) -> dict[str, float]:
    values: dict[str, float] = {}
    for body in re.findall(r"\benum\s+\w+\s*\{([^}]*)\}", re.sub(r"//[^\n]*", "", header)):
        following = 0
        for entry in body.split(","):
            name, _, value = (part.strip() for part in entry.partition("="))
            if name:
                following = int(value, 0) if value else following
                values[name] = float(following)
                following += 1
    return values


def _comparable(text: str, enums: dict[str, float]) -> object | None:
    """One value for the C++ and the XML spelling of a default, or None if it is not understood."""
    text = text.strip()
    if text in ("true", "false"):
        return text == "true"
    if text in enums:
        return enums[text]
    vector = re.fullmatch(r"Vector3\(([^)]*)\)", text)
    if vector:
        parts = [part for part in vector.group(1).split(",") if part.strip()] or ["0", "0", "0"]
        numbers = [_comparable(part, {}) for part in parts]
        return tuple(numbers) if len(numbers) == 3 and None not in numbers else None
    number = re.fullmatch(r"(-?\d+(?:\.\d*)?)[uf]?", text)
    return float(number.group(1)) if number else None


def node3d_default_failures(xml: str, header: str) -> tuple[list[str], int]:
    """Compares `default=` with the initializer of the field the getter returns. Returns the failures and the number compared."""
    enums = _enum_values(header)
    failures: list[str] = []
    compared = 0
    not_compared = set(NODE3D_DEFAULTS_NOT_COMPARED)
    for attributes in _MEMBER_RE.findall(xml):
        member = dict(_ATTRIBUTE_RE.findall(attributes))
        name = member.get("name", "?")
        if name in NODE3D_DEFAULTS_NOT_COMPARED:
            not_compared.discard(name)
            continue
        if member.get("type") not in _VALUE_TYPES:
            continue
        if "default" not in member:
            failures.append(f"GaussianSplatNode3D.xml: `{name}` has no default")
            continue
        getter = re.search(rf"\b{re.escape(member.get('getter', '?'))}\(\)\s*const\s*\{{\s*return\s+(\w+);", header)
        field = getter.group(1) if getter else None
        initializer = re.search(rf"(?m)^\s+\w+\s+{field}\s*=\s*([^;]+);", header) if field else None
        in_code = _comparable(initializer.group(1), enums) if initializer else None
        in_xml = _comparable(member["default"], {})
        if in_code is None or in_xml is None:
            failures.append(f"GaussianSplatNode3D.xml: cannot compare the default of `{name}` with gaussian_splat_node_3d.h")
            continue
        compared += 1
        if in_code != in_xml:
            failures.append(
                f"GaussianSplatNode3D.xml: default of `{name}` is `{member['default']}`, the code has `{initializer.group(1)}`"
            )
    failures.extend(f"NODE3D_DEFAULTS_NOT_COMPARED lists `{name}`, which the XML does not document" for name in sorted(not_compared))
    if not compared:
        failures.append("GaussianSplatNode3D.xml: no property default was compared")
    return failures, compared


def _node3d_self_test_failures(xml: str, header: str) -> list[str]:
    """Gives every compared property a wrong default, then none; each change must be reported."""
    failures: list[str] = []
    for tag in re.findall(r"<member\s[^>]*>", xml):
        member = dict(_ATTRIBUTE_RE.findall(tag))
        name = member["name"]
        if name in NODE3D_DEFAULTS_NOT_COMPARED or member["type"] not in _VALUE_TYPES:
            continue
        for replacement in (' default="54321"', ""):
            changed = xml.replace(tag, tag.replace(f' default="{member["default"]}"', replacement))
            if not any(f"`{name}`" in failure for failure in node3d_default_failures(changed, header)[0]):
                failures.append(f"self-test: `{name}` with `{replacement}` was not reported")
    if not node3d_default_failures("", header)[0] or not node3d_default_failures(xml, "")[0]:
        failures.append("self-test: an empty XML or header passed")
    return failures


def _registered_classes(text: str) -> set[str]:
    return set(_REGISTER_RE.findall(text))


def _well_formed_error(text: str) -> str | None:
    # Reject a malformed doc XML (e.g. an unclosed tag) before accepting it, even
    # though the editor doc build is the ultimate authority on validity.
    parser = xml.parsers.expat.ParserCreate()
    try:
        parser.Parse(text, True)
    except xml.parsers.expat.ExpatError as exc:
        return str(exc)
    return None


def _doc_class_list(text: str) -> list[str]:
    # The class names inside config.py's get_doc_classes() return [...] literal;
    # SConstruct embeds only these XMLs into the editor docs.
    match = re.search(r"def get_doc_classes\(\):.*?return\s*\[(.*?)\]", text, re.DOTALL)
    if not match:
        return []
    return re.findall(r'"(\w+)"', match.group(1))


def main() -> int:
    if not REGISTER_TYPES.is_file():
        print(f"[doc-classes-check] FAIL missing {REGISTER_TYPES.relative_to(ROOT)}")
        return 1

    registered = _registered_classes(REGISTER_TYPES.read_text(encoding="utf-8"))
    if not registered:
        print("[doc-classes-check] FAIL found no GDREGISTER_CLASS registrations to check")
        return 1

    doc_list = _doc_class_list(CONFIG_PY.read_text(encoding="utf-8")) if CONFIG_PY.is_file() else []
    doc_list_set = set(doc_list)

    failures: list[str] = []
    # Every registered class must be listed in config.py get_doc_classes() so its XML
    # is embedded into the editor docs - a present-but-unlisted XML is silently ignored.
    for class_name in sorted(registered):
        if class_name not in doc_list_set:
            failures.append(
                f"registered class `{class_name}` is not in config.py get_doc_classes(); its doc_classes XML would not be embedded"
            )
    # And every listed name must be a real registration (no stale entries).
    for listed in doc_list:
        if listed not in registered:
            failures.append(
                f"config.py get_doc_classes() lists `{listed}`, which is not registered via GDREGISTER*_CLASS"
            )

    for class_name in sorted(registered):
        xml_path = DOC_CLASSES / f"{class_name}.xml"
        if not xml_path.is_file():
            failures.append(
                f"registered class `{class_name}` has no doc_classes/{class_name}.xml"
            )
            continue
        text = xml_path.read_text(encoding="utf-8")
        wf_error = _well_formed_error(text)
        if wf_error is not None:
            failures.append(f"doc_classes/{class_name}.xml is not well-formed XML: {wf_error}")
            continue
        name_match = _CLASS_NAME_RE.search(text)
        if not name_match:
            failures.append(f"doc_classes/{class_name}.xml has no `<class name=...>` root element")
            continue
        if name_match.group(1) != class_name:
            failures.append(
                f"doc_classes/{class_name}.xml declares class name `{name_match.group(1)}` != `{class_name}`"
            )
        brief_match = _BRIEF_RE.search(text)
        brief = (brief_match.group(1).strip() if brief_match else "")
        if not brief:
            failures.append(
                f"doc_classes/{class_name}.xml has an empty <brief_description> (write a real one-line summary)"
            )

    node3d_xml = DOC_CLASSES / "GaussianSplatNode3D.xml"
    compared = 0
    if node3d_xml.is_file() and NODE3D_HEADER.is_file():
        xml, header = node3d_xml.read_text(encoding="utf-8"), NODE3D_HEADER.read_text(encoding="utf-8")
        default_failures, compared = node3d_default_failures(xml, header)
        failures.extend(default_failures or _node3d_self_test_failures(xml, header))
    else:
        failures.append("GaussianSplatNode3D.xml or gaussian_splat_node_3d.h is missing; its defaults were not compared")

    if failures:
        for failure in failures:
            print(f"[doc-classes-check] FAIL {failure}")
        print(f"[doc-classes-check] {len(failures)} problem(s) in the class reference.")
        return 1

    print(
        f"[doc-classes-check] PASSED - all {len(registered)} registered classes have a doc_classes XML with a non-empty brief; "
        f"{compared} GaussianSplatNode3D defaults match the code, {len(NODE3D_DEFAULTS_NOT_COMPARED)} are not compared."
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
