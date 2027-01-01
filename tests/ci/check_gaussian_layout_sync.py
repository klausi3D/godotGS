#!/usr/bin/env python3
"""Validate PackedGaussian layout parity between host C++ and shader mirrors."""

from __future__ import annotations

import re
import sys
from dataclasses import dataclass
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]
HOST_LAYOUT = ROOT / "modules" / "gaussian_splatting" / "renderer" / "gaussian_gpu_layout.h"
GAUSSIAN_DATA_H = ROOT / "modules" / "gaussian_splatting" / "core" / "gaussian_data.h"
HLOD_TEST_H = ROOT / "modules" / "gaussian_splatting" / "tests" / "test_gaussian_splat_hlod.h"
STREAMING_QUANTIZATION_H = ROOT / "modules" / "gaussian_splatting" / "core" / "streaming_quantization.h"
TILE_RENDER_TYPES_H = ROOT / "modules" / "gaussian_splatting" / "renderer" / "tile_render_types.h"
TILE_RENDER_DEBUG_STATS_CPP = ROOT / "modules" / "gaussian_splatting" / "renderer" / "tile_render_debug_stats.cpp"
TILE_RENDER_STAGES_H = ROOT / "modules" / "gaussian_splatting" / "renderer" / "tile_render_stages.h"
TILE_PREFIX_SCAN_UTILS_H = ROOT / "modules" / "gaussian_splatting" / "renderer" / "tile_prefix_scan_utils.h"
RENDER_PARAMS_GLSL = ROOT / "modules" / "gaussian_splatting" / "shaders" / "includes" / "gs_render_params.glsl"
SHADER_ROOTS = (
    ROOT / "modules" / "gaussian_splatting" / "shaders",
    ROOT / "modules" / "gaussian_splatting" / "compute",
)
EMBEDDED_SHADER_MIRROR_FILES = (
    ROOT / "modules" / "gaussian_splatting" / "interfaces" / "gpu_sorting_pipeline.cpp",
)
TARGET_STRUCT_NAMES = ("PackedGaussian", "Gaussian", "GaussianQuantized")

# Additional CPU<->GPU mirror structs that also appear as GLSL `struct`s (the
# instancing / asset / chunk tables and the per-chunk quantization bounds) and carry
# literal sizeof/offsetof static_assert contracts. Each spec is
# (host_header_path, host_struct_name, shader_struct_name). Each mirror is (a) checked
# for host self-consistency (computed layout == its own static_asserts) and (b)
# compared field-by-field, by std430 offset, against every GLSL mirror. This extends
# the guard beyond the PackedGaussian family so these push-through GPU structs cannot
# silently drift from their shader mirrors.
#
# The host struct usually lives in gaussian_gpu_layout.h with the same name as its GLSL
# mirror, but the spec supports (a) a different host header (or .cpp translation unit) and
# (b) a host name that differs from the shader name -- as with ChunkQuantizationGPU (host,
# in core/streaming_quantization.h) vs `struct ChunkQuantization` (GLSL). Field names still
# match one-to-one between the two mirrors, so the comparison is by field name.
#
# (AssetMetaGPU is intentionally excluded for now: it nests an
# AssetLodRangeGPU[GS_MAX_ASSET_LODS] array whose bound is an external constant, which
# needs nested-struct-array + constant-resolution support the layout engine does not
# yet have -- tracked as a follow-on.)
EXTRA_MIRROR_STRUCTS = (
    (HOST_LAYOUT.parent / "splat_identity_test_control.h", "GSGame1Sample", "GSGame1Sample"),
    (HOST_LAYOUT, "InstanceDataGPU", "InstanceDataGPU"),
    (HOST_LAYOUT, "InstanceGradingGPU", "InstanceGradingGPU"),
    (HOST_LAYOUT, "RegionOverrideGPU", "RegionOverrideGPU"),
    (HOST_LAYOUT, "AssetLodRangeGPU", "AssetLodRangeGPU"),
    (HOST_LAYOUT, "ChunkMetaGPU", "ChunkMetaGPU"),
    (HOST_LAYOUT, "AssetChunkIndexGPU", "AssetChunkIndexGPU"),
    (HOST_LAYOUT, "VisibleChunkRefGPU", "VisibleChunkRefGPU"),
    # HLOD per-draw record (package C2): replaces VisibleChunkRefGPU on the HLOD route; carries the
    # camera-relative offset that depth_compute.glsl and tile_binning.glsl consume.
    (HOST_LAYOUT, "DrawnNodeGPU", "DrawnNodeGPU"),
    (HOST_LAYOUT, "SplatRefGPU", "SplatRefGPU"),
    (STREAMING_QUANTIZATION_H, "ChunkQuantizationGPU", "ChunkQuantization"),
    # DebugSplatAuditEntry previously carried only a host `sizeof == 16` static_assert
    # (renderer/tile_render_debug_stats.cpp) with no field-by-field check against its two
    # GLSL `struct DebugSplatAuditEntry` mirrors (shaders/tile_binning.glsl and
    # shaders/includes/tile_raster_common.glsl). The host struct is all-scalar (4x uint32_t),
    # so its C++ layout equals std430 exactly and it fits this struct-mirror path unchanged.
    (TILE_RENDER_DEBUG_STATS_CPP, "DebugSplatAuditEntry", "DebugSplatAuditEntry"),
)


@dataclass(frozen=True)
class RawField:
    type_name: str
    name: str
    count: int | None = None


@dataclass(frozen=True)
class StructDef:
    name: str
    fields: tuple[RawField, ...]
    alignas: int | None = None


@dataclass(frozen=True)
class FlatField:
    name: str
    base_type: str
    components: int


@dataclass(frozen=True)
class LayoutSpec:
    fields: tuple[FlatField, ...]
    offsets: dict[str, int]
    size: int
    alignment: int


_HOST_OFFSET_RE = re.compile(r"static_assert\(offsetof\(PackedGaussian,\s*(\w+)\) == (\d+)")
# Field declaration, tolerating an optional C++ default-member-initializer (`= 0`) before the
# `;` so host mirror structs that default-initialize their fields (e.g. TileOverflowStatsSnapshot)
# parse identically to the initializer-free GPU structs. The default value is consumed and
# ignored (layout is driven by type + array count only). Backward compatible: initializer-free
# declarations still match, since the `= ...` group is optional.
_FIELD_RE = re.compile(r"^\s*(?P<type>\w+)\s+(?P<name>\w+)(?:\[(?P<count>[A-Za-z_]\w*|\d+)\])?\s*(?:=\s*[^;]+?)?\s*;\s*$")
# GLSL SSBO block: `buffer NAME { ... } instance;` (the binding-3 OverflowStats mirror is a
# buffer block, not a `struct`, so it needs a distinct discovery pattern from _STRUCT_RE_TEMPLATE).
_BUFFER_BLOCK_RE_TEMPLATE = r"buffer\s+{name}\s*\{{(?P<body>.*?)\}}\s*\w+\s*;"
# GLSL push-constant block: `layout(push_constant, std430) uniform NAME { ... } instance;`.
# Like the OverflowStats buffer block it is a std430 block (not a `struct`), so it reuses the
# std430 field engine but needs its own discovery pattern -- the push-constant blocks are the
# ABI the host mirrors via `draw_list_set_push_constant`/`compute_list_set_push_constant`.
_PUSH_CONSTANT_BLOCK_RE_TEMPLATE = r"push_constant\s*,\s*std430\s*\)\s*uniform\s+{name}\s*\{{(?P<body>.*?)\}}\s*\w+\s*;"
_CONST_RE = re.compile(r"^static constexpr \w+\s+(?P<name>\w+)\s*=\s*(?P<value>\d+)[uU]?\s*;\s*$")
_SCALAR_BASE_TYPES: dict[str, tuple[str, int, int]] = {
    "float": ("float", 4, 4),
    "uint": ("uint", 4, 4),
    "uint32_t": ("uint", 4, 4),
    "uint16_t": ("uint", 2, 2),
    "int": ("int", 4, 4),
    "int32_t": ("int", 4, 4),
}
_STD430_VECTOR_TYPES: dict[str, tuple[str, int, int]] = {
    "vec2": ("float", 8, 8),
    "vec3": ("float", 16, 12),
    "vec4": ("float", 16, 16),
    "uvec2": ("uint", 8, 8),
    "uvec3": ("uint", 16, 12),
    "uvec4": ("uint", 16, 16),
}
_VECTOR_COMPONENT_COUNTS = {
    "vec2": 2,
    "vec3": 3,
    "vec4": 4,
    "uvec2": 2,
    "uvec3": 3,
    "uvec4": 4,
}
_STRUCT_RE_TEMPLATE = r"struct(?:\s+alignas\((?P<align>\d+)\))?\s+{name}\s*\{{(?P<body>.*?)\}};"

# std140 member layout: type -> (base_alignment, base_size) in bytes. Used only by the
# RenderParams uniform-block checker (blocks are std140, not std430 like the SSBO
# structs above). A mat4 is 4 column vec4s (16-aligned, 64 bytes).
_STD140_TYPES: dict[str, tuple[int, int]] = {
    "float": (4, 4),
    "int": (4, 4),
    "uint": (4, 4),
    "vec2": (8, 8),
    "vec3": (16, 12),
    "vec4": (16, 16),
    "ivec2": (8, 8),
    "ivec3": (16, 12),
    "ivec4": (16, 16),
    "uvec2": (8, 8),
    "uvec3": (16, 12),
    "uvec4": (16, 16),
    "mat4": (16, 64),
}
_UBO_BLOCK_RE = re.compile(r"uniform\s+RenderParams\s*\{(?P<body>.*?)\}\s*params\s*;", re.DOTALL)
_UBO_FIELD_RE = re.compile(r"^(?P<type>\w+)\s+(?P<name>\w+)(?:\[(?P<count>[A-Za-z_]\w*|\d+)\])?\s*;$")
_GLSL_DEFINE_RE = re.compile(r"^\s*#define\s+(?P<name>\w+)\s+(?P<value>\d+)\b", re.MULTILINE)
_RENDER_PARAMS_VERSION_HOST_RE = re.compile(r"GS_RENDER_PARAMS_LAYOUT_VERSION\s*=\s*(\d+)")
# Host C++ field: leading scalar type token + name + any trailing 1D/2D array suffixes
# (e.g. `float effector_spheres[GS_MAX_SPHERE_EFFECTORS][4];`). The base type token drives
# the scalar-kind check; the array dimensions drive the vector-WIDTH check. Full layout is
# still NOT computed -- this deliberately avoids the mat/std140-stride parsing the std430
# engine cannot do; it only multiplies scalar counts.
_HOST_FIELD_TYPE_RE = re.compile(r"^(?P<type>\w+)\s+(?P<name>\w+)\s*(?P<dims>(?:\[[A-Za-z0-9_]+\]\s*)*);$")
_HOST_ARRAY_DIM_RE = re.compile(r"\[([A-Za-z0-9_]+)\]")
# File-level C++ constants (e.g. `static constexpr uint32_t GS_MAX_SPHERE_EFFECTORS = 4;`)
# used to resolve host array bounds for the width check.
_HOST_CONST_RE = re.compile(r"static\s+constexpr\s+\w+\s+(?P<name>\w+)\s*=\s*(?P<value>\d+)[uU]?\s*;")

# Scalar "kind" of a type: float / uint / int. mat* and vec* are float-kind; uvec*/uint
# are uint-kind; ivec*/int are int-kind. A same-size type drift (e.g. GLSL `uint`->`float`
# or `uvec4`->`vec4`) keeps the byte offset but changes how the shader reinterprets the
# bytes, so the UBO check compares kinds per member in addition to offsets.
_GLSL_SCALAR_KIND: dict[str, str] = {
    "float": "float", "vec2": "float", "vec3": "float", "vec4": "float",
    "mat2": "float", "mat3": "float", "mat4": "float",
    "uint": "uint", "uvec2": "uint", "uvec3": "uint", "uvec4": "uint",
    "int": "int", "ivec2": "int", "ivec3": "int", "ivec4": "int",
}
_HOST_SCALAR_KIND: dict[str, str] = {
    "float": "float", "double": "float",
    "Vector2": "float", "Vector3": "float", "Vector4": "float", "Color": "float",
    "uint": "uint", "uint32_t": "uint", "uint16_t": "uint", "uint8_t": "uint",
    "int": "int", "int32_t": "int", "int16_t": "int", "int8_t": "int",
}
# Scalar component count of one element of a type (the WIDTH check compares total scalar
# counts, so a member's width is base-components x product(array dims)). Comparing TOTAL
# scalars -- not (element_width, array_len) pairs -- is what makes the legitimate
# C++ `float x[N][4]` <-> GLSL `vec4 x[N]` and `float m[16]` <-> `mat4 m` pairings match
# (16 == 16) without reintroducing 2D-array/mat layout parsing.
_GLSL_BASE_COMPONENTS: dict[str, int] = {
    "float": 1, "int": 1, "uint": 1,
    "vec2": 2, "vec3": 3, "vec4": 4,
    "ivec2": 2, "ivec3": 3, "ivec4": 4,
    "uvec2": 2, "uvec3": 3, "uvec4": 4,
    "mat2": 4, "mat3": 9, "mat4": 16,
}
_HOST_BASE_COMPONENTS: dict[str, int] = {
    "float": 1, "double": 1, "uint": 1, "uint32_t": 1, "uint16_t": 1, "uint8_t": 1,
    "int": 1, "int32_t": 1, "int16_t": 1, "int8_t": 1,
    "Vector2": 2, "Vector3": 3, "Vector4": 4, "Color": 4, "Quaternion": 4,
}
# Byte width of ONE scalar component of a host type. GLSL std140 UBO scalar components are
# always 4 bytes, so every non-pad host member's per-component byte width must be 4 -- a
# narrowed host field (e.g. uint32_t -> uint16_t + a 16-bit pad) keeps offsets/size/kind
# and component count but is a real 32-vs-16-bit ABI drift the byte-width check catches.
# Vector*/Color/Quaternion are float-component (4 bytes each).
_GLSL_STD140_SCALAR_BYTES = 4
_HOST_SCALAR_BYTES: dict[str, int] = {
    "float": 4, "int": 4, "int32_t": 4, "uint": 4, "uint32_t": 4,
    "int16_t": 2, "uint16_t": 2,
    "int8_t": 1, "uint8_t": 1, "bool": 1,
    "int64_t": 8, "uint64_t": 8, "double": 8,
    "Vector2": 4, "Vector3": 4, "Vector4": 4, "Color": 4, "Quaternion": 4,
}


def _struct_pattern(name: str) -> re.Pattern[str]:
    return re.compile(_STRUCT_RE_TEMPLATE.format(name=re.escape(name)), re.DOTALL)


def _round_up(value: int, alignment: int) -> int:
    return ((value + alignment - 1) // alignment) * alignment


def _parse_host_contracts(path: Path) -> tuple[dict[str, int], int]:
    text = path.read_text(encoding="utf-8")
    offsets = {match.group(1): int(match.group(2)) for match in _HOST_OFFSET_RE.finditer(text)}
    size_match = re.search(r"static_assert\(sizeof\(PackedGaussian\) == (\d+)", text)
    if not size_match:
        raise RuntimeError(f"Missing PackedGaussian sizeof contract in {path}")
    return offsets, int(size_match.group(1))


def _parse_host_size_contract(path: Path, struct_name: str) -> int:
    text = path.read_text(encoding="utf-8")
    size_match = re.search(rf"static_assert\(sizeof\({re.escape(struct_name)}\) == (\d+)", text)
    if not size_match:
        raise RuntimeError(f"Missing {struct_name} sizeof contract in {path}")
    return int(size_match.group(1))


def _parse_fields_from_body(
    body: str, path: Path, external_constants: dict[str, int] | None = None
) -> tuple[RawField, ...]:
    """Parse the scalar/vector/array field declarations from a struct or buffer-block body.
    Shared by _parse_struct_definition (C++/GLSL `struct`) and _parse_buffer_block_definition
    (GLSL `buffer` SSBO block); tolerates C++ default-member-initializers via _FIELD_RE.
    `external_constants` resolves array bounds declared outside the body (a host
    `static constexpr` or a GLSL `#define`); an unknown bound still fails closed."""
    fields: list[RawField] = []
    constants: dict[str, int] = {}
    for raw_line in body.splitlines():
        line = raw_line.split("//", 1)[0].strip()
        if not line:
            continue
        const_match = _CONST_RE.match(line)
        if const_match:
            constants[const_match.group("name")] = int(const_match.group("value"))
            continue
        if line.startswith(("static_assert", "using ", "typedef ", "friend ", "void ", "#")):
            continue
        if "(" in line:
            continue
        field_match = _FIELD_RE.match(line)
        if not field_match:
            raise RuntimeError(f"Unsupported field syntax in {path}: {raw_line.strip()}")
        count = field_match.group("count")
        if count is None:
            count_value = None
        elif count.isdigit():
            count_value = int(count)
        elif count in constants:
            count_value = constants[count]
        elif external_constants is not None and count in external_constants:
            count_value = external_constants[count]
        else:
            raise RuntimeError(f"Unknown array bound `{count}` in {path}: {raw_line.strip()}")
        fields.append(RawField(field_match.group("type"), field_match.group("name"), count_value))
    return tuple(fields)


def _parse_struct_definition(
    path: Path, struct_name: str, external_constants: dict[str, int] | None = None
) -> StructDef:
    text = path.read_text(encoding="utf-8")
    match = _struct_pattern(struct_name).search(text)
    if not match:
        raise RuntimeError(f"Could not find `struct {struct_name}` in {path}")
    fields = _parse_fields_from_body(match.group("body"), path, external_constants)
    return StructDef(struct_name, fields, int(match.group("align")) if match.group("align") else None)


def _parse_buffer_block_definition(
    path: Path, block_name: str, external_constants: dict[str, int] | None = None
) -> StructDef:
    text = path.read_text(encoding="utf-8")
    pattern = re.compile(_BUFFER_BLOCK_RE_TEMPLATE.format(name=re.escape(block_name)), re.DOTALL)
    match = pattern.search(text)
    if not match:
        raise RuntimeError(f"Could not find `buffer {block_name} {{ ... }} <instance>;` in {path}")
    fields = _parse_fields_from_body(match.group("body"), path, external_constants)
    return StructDef(block_name, fields, None)


def _parse_push_constant_block_definition(path: Path, block_name: str) -> StructDef:
    text = path.read_text(encoding="utf-8")
    pattern = re.compile(_PUSH_CONSTANT_BLOCK_RE_TEMPLATE.format(name=re.escape(block_name)), re.DOTALL)
    match = pattern.search(text)
    if not match:
        raise RuntimeError(
            f"Could not find `layout(push_constant, std430) uniform {block_name} {{ ... }} <instance>;` in {path}"
        )
    fields = _parse_fields_from_body(match.group("body"), path)
    return StructDef(block_name, fields, None)


def _discover_shader_struct_sources() -> tuple[tuple[Path, str], ...]:
    discovered: list[tuple[Path, str]] = []
    seen: set[tuple[Path, str]] = set()

    for root in SHADER_ROOTS:
        for path in sorted(root.rglob("*.glsl")):
            text = path.read_text(encoding="utf-8")
            for struct_name in TARGET_STRUCT_NAMES:
                if _struct_pattern(struct_name).search(text):
                    key = (path, struct_name)
                    if key not in seen:
                        seen.add(key)
                        discovered.append(key)

    for path in EMBEDDED_SHADER_MIRROR_FILES:
        text = path.read_text(encoding="utf-8")
        for struct_name in TARGET_STRUCT_NAMES:
            if _struct_pattern(struct_name).search(text):
                key = (path, struct_name)
                if key not in seen:
                    seen.add(key)
                    discovered.append(key)

    if not discovered:
        raise RuntimeError("Could not find any shader mirrors declaring `struct Gaussian` or `struct PackedGaussian`")
    return tuple(discovered)


def _normalized_type_signature(field: RawField) -> tuple[str, int]:
    if field.count is not None:
        if field.type_name not in _SCALAR_BASE_TYPES:
            raise RuntimeError(f"Unsupported array type `{field.type_name}[{field.count}]`")
        base_type, _, _ = _SCALAR_BASE_TYPES[field.type_name]
        return base_type, field.count

    if field.type_name in _SCALAR_BASE_TYPES:
        base_type, _, _ = _SCALAR_BASE_TYPES[field.type_name]
        return base_type, 1
    if field.type_name in _STD430_VECTOR_TYPES:
        base_type, _, _ = _STD430_VECTOR_TYPES[field.type_name]
        components = _VECTOR_COMPONENT_COUNTS[field.type_name]
        return base_type, components
    raise RuntimeError(f"Unsupported field type `{field.type_name}`")


def _field_layout(field: RawField, mode: str) -> tuple[int, int]:
    if field.count is not None:
        if field.type_name not in _SCALAR_BASE_TYPES:
            raise RuntimeError(f"Unsupported array type `{field.type_name}[{field.count}]`")
        _, alignment, element_size = _SCALAR_BASE_TYPES[field.type_name]
        return alignment, element_size * field.count

    if field.type_name in _SCALAR_BASE_TYPES:
        _, alignment, size = _SCALAR_BASE_TYPES[field.type_name]
        return alignment, size
    if mode == "shader" and field.type_name in _STD430_VECTOR_TYPES:
        _, alignment, size = _STD430_VECTOR_TYPES[field.type_name]
        return alignment, size
    raise RuntimeError(f"Unsupported {'std430' if mode == 'shader' else 'C++'} field type `{field.type_name}`")


def _layout_struct(struct_definitions: dict[str, StructDef], struct_name: str, mode: str, prefix: str = "") -> LayoutSpec:
    struct_def = struct_definitions[struct_name]
    offset = 0
    max_alignment = struct_def.alignas or 1
    fields: list[FlatField] = []
    offsets: dict[str, int] = {}

    for field in struct_def.fields:
        if field.count is None and field.type_name in struct_definitions:
            child = _layout_struct(struct_definitions, field.type_name, mode, prefix + field.name + "_")
            offset = _round_up(offset, child.alignment)
            for child_field in child.fields:
                fields.append(child_field)
            for child_name, child_offset in child.offsets.items():
                offsets[child_name] = offset + child_offset
            offset += child.size
            max_alignment = max(max_alignment, child.alignment)
            continue

        alignment, size = _field_layout(field, mode)
        offset = _round_up(offset, alignment)
        base_type, components = _normalized_type_signature(field)
        flat_name = prefix + field.name
        fields.append(FlatField(flat_name, base_type, components))
        offsets[flat_name] = offset
        offset += size
        max_alignment = max(max_alignment, alignment)

    size = _round_up(offset, max_alignment)
    return LayoutSpec(tuple(fields), offsets, size, max_alignment)


def _format_signature(base_type: str, components: int) -> str:
    return base_type if components == 1 else f"{base_type}[{components}]"


def _build_quantized_expected_layout(host_structs: dict[str, StructDef]) -> LayoutSpec:
    host_layout = _layout_struct(host_structs, "PackedGaussianQuantized", "host")
    fields = (
        FlatField("position_chunk", "uint", 2),
        FlatField("opacity", "float", 1),
        FlatField("scale_area_lo", "uint", 1),
        FlatField("scale_area_hi", "uint", 1),
        FlatField("rotation_lo", "uint", 1),
        FlatField("rotation_hi", "uint", 1),
        FlatField("chunk_id_hi", "uint", 1),
        FlatField("sh_dc", "float", 4),
        FlatField("sh_encoded", "uint", 24),
        FlatField("normal_xy", "uint", 1),
        FlatField("normal_z_stroke", "uint", 1),
        FlatField("semantic", "uint", 1),
        FlatField("_tail_padding", "uint", 1),
    )
    offsets = {
        "position_chunk": host_layout.offsets["quantized_position"],
        "opacity": host_layout.offsets["opacity"],
        "scale_area_lo": host_layout.offsets["quantized_scale"],
        "scale_area_hi": host_layout.offsets["quantized_scale"] + 4,
        "rotation_lo": host_layout.offsets["rotation"],
        "rotation_hi": host_layout.offsets["rotation"] + 4,
        "chunk_id_hi": host_layout.offsets["chunk_id_hi"],
        "sh_dc": host_layout.offsets["sh_dc"],
        "sh_encoded": host_layout.offsets["sh_encoded"],
        "normal_xy": host_layout.offsets["normal_xy"],
        "normal_z_stroke": host_layout.offsets["normal_z_stroke"],
        "semantic": host_layout.offsets["semantic"],
        "_tail_padding": host_layout.offsets["_tail_padding"],
    }
    return LayoutSpec(fields, offsets, host_layout.size, host_layout.alignment)


def _compare_layouts(
    expected: LayoutSpec,
    actual: LayoutSpec,
    source_path: Path,
    source_struct_name: str,
    expected_label: str,
    failures: list[str],
) -> None:
    if len(actual.fields) != len(expected.fields):
        failures.append(
            f"{source_path.relative_to(ROOT)}: `struct {source_struct_name}` field count {len(actual.fields)} != expected {len(expected.fields)}"
        )

    for index, expected_field in enumerate(expected.fields):
        if index >= len(actual.fields):
            failures.append(
                f"{source_path.relative_to(ROOT)}: `struct {source_struct_name}` is missing field `{expected_field.name}` at index {index}"
            )
            continue

        actual_field = actual.fields[index]
        expected_signature = _format_signature(expected_field.base_type, expected_field.components)
        actual_signature = _format_signature(actual_field.base_type, actual_field.components)
        if actual_field.name != expected_field.name:
            failures.append(
                f"{source_path.relative_to(ROOT)}: field {index} name `{actual_field.name}` != expected `{expected_field.name}`"
            )
        if actual_signature != expected_signature:
            failures.append(
                f"{source_path.relative_to(ROOT)}: field `{actual_field.name}` type `{actual_signature}` != expected `{expected_signature}`"
            )

        expected_offset = expected.offsets[expected_field.name]
        actual_offset = actual.offsets.get(actual_field.name)
        if actual_offset != expected_offset:
            failures.append(
                f"{source_path.relative_to(ROOT)}: field `{actual_field.name}` offset {actual_offset} != expected {expected_offset}"
            )

    if actual.size != expected.size:
        failures.append(
            f"{source_path.relative_to(ROOT)}: struct size {actual.size} != expected {expected_label} size {expected.size}"
        )


def _parse_struct_size_contract(text: str, struct_name: str) -> int | None:
    match = re.search(rf"static_assert\(sizeof\({re.escape(struct_name)}\)\s*==\s*(\d+)\b", text)
    return int(match.group(1)) if match else None


def _parse_struct_offset_contracts(text: str, struct_name: str) -> dict[str, int]:
    pattern = re.compile(rf"static_assert\(offsetof\({re.escape(struct_name)},\s*(\w+)\)\s*==\s*(\d+)\b")
    return {match.group(1): int(match.group(2)) for match in pattern.finditer(text)}


def _discover_struct_mirrors(struct_name: str) -> tuple[Path, ...]:
    pattern = _struct_pattern(struct_name)
    mirrors: list[Path] = []
    seen: set[Path] = set()
    for root in SHADER_ROOTS:
        for path in sorted(root.rglob("*.glsl")):
            if path in seen:
                continue
            if pattern.search(path.read_text(encoding="utf-8")):
                seen.add(path)
                mirrors.append(path)
    return tuple(mirrors)


def _check_extra_mirror_struct(host_header: Path, host_name: str, shader_name: str, failures: list[str]) -> None:
    host_text = host_header.read_text(encoding="utf-8")
    host_def = _parse_struct_definition(host_header, host_name)
    host_layout = _layout_struct({host_name: host_def}, host_name, "host")

    # (a) Host self-consistency: the layout the engine computes must match this
    # struct's own literal sizeof/offsetof contracts, so the contracts stay the
    # single source of truth even before comparing to shaders.
    contract_size = _parse_struct_size_contract(host_text, host_name)
    if contract_size is None:
        failures.append(
            f"{host_header.relative_to(ROOT)}: `{host_name}` is in EXTRA_MIRROR_STRUCTS but has no literal `sizeof` static_assert to anchor"
        )
    elif host_layout.size != contract_size:
        failures.append(
            f"{host_header.relative_to(ROOT)}: computed {host_name} size {host_layout.size} != host contract {contract_size}"
        )
    for field_name, expected_offset in _parse_struct_offset_contracts(host_text, host_name).items():
        actual_offset = host_layout.offsets.get(field_name)
        if actual_offset != expected_offset:
            failures.append(
                f"{host_header.relative_to(ROOT)}: {host_name}.{field_name} computed offset {actual_offset} != host contract {expected_offset}"
            )

    # (b) Every GLSL mirror must match the host layout (field names, std430
    # signatures, offsets, size). The GLSL struct may carry a different name than
    # the host struct, but its field names match one-to-one.
    mirrors = _discover_struct_mirrors(shader_name)
    if not mirrors:
        failures.append(
            f"{shader_name}: no GLSL mirror `struct {shader_name}` found under shaders/ or compute/"
        )
    for shader_path in mirrors:
        shader_def = _parse_struct_definition(shader_path, shader_name)
        shader_layout = _layout_struct({shader_name: shader_def}, shader_name, "shader")
        _compare_layouts(host_layout, shader_layout, shader_path, shader_name, host_name, failures)


# #54: the IndirectDispatch SSBO -- the 24-byte GPU-driven dispatch/count header produced by
# the tile prefix scan and consumed by binning, both rasterizers and the instance-count clamp.
# Its host mirror is `GaussianSplatting::IndirectDispatchLayout`
# (renderer/pipeline_io_contracts.h), and until this check existed the ONLY pin on it was a
# regex ABI contract in shaders/compile_shaders.py (key="indirect_dispatch_layout"), which
# covers just TWO of the declarations -- tile_prefix_scan.glsl and
# compute/instance_count_clamp.glsl's `IndirectDispatch`. Every other copy of the same
# 24-byte layout could drift from the host struct with nothing failing: a reordered pair of
# fields in one rasterizer would make it read `unclamped_total` as `overflow_flag` and
# `element_count` as a dispatch dimension, i.e. it would rasterize a wrong record count off a
# buffer the host wrote in the other order, with no compile-, link- or load-time signal.
#
# The copies are NOT all in `.glsl` files. `renderer/gpu_sorter.cpp` embeds GLSL as a C++ raw
# string literal and declares the layout there, bound to the very same
# `global_sort_resources.indirect_dispatch_buffer`; and `renderer/tile_render_prefix_scan.cpp`
# declares a local C++ `struct IndirectDispatchReadback` that it reinterprets mapped readback
# bytes through instead of using the canonical struct. A `.glsl`-only sweep would have called
# itself complete while both drifted, so both are covered below.
#
# Two things are pinned per declaration, because both can drift independently:
#
#  1. FIELD LAYOUT, field-by-field against the host struct (names, std430 signatures, offsets,
#     total size), exactly as OVERFLOW_STATS_SHADER_MIRRORS does for OverflowStats.
#  2. The `layout(set = S, binding = B, std430)` QUALIFIERS. check_gaussian_layout_sync.py
#     parses no binding qualifier anywhere else, and the reader-side binding numbers (6 in both
#     rasterizers, 9 and 15 in tile_binning) are pinned nowhere at all. A binding number that
#     drifts on one side binds a DIFFERENT buffer into the block -- the layout check would still
#     pass, because the layout is not what changed.
#
# The host C++ that wires those same numbers into the uniform set is pinned too, by
# INDIRECT_DISPATCH_HOST_BINDING_PINS below: a shader-only pin would let the C++ move instead.
INDIRECT_DISPATCH_HOST_HEADER = ROOT / "modules" / "gaussian_splatting" / "renderer" / "pipeline_io_contracts.h"
INDIRECT_DISPATCH_HOST_NAME = "IndirectDispatchLayout"

# Shader declarations spell the leading dispatch triple in one of two ways: three scalars
# (`uint dispatch_x; uint dispatch_y; uint dispatch_z;`, matching the host struct) or one
# `uint dispatch_xyz[3]`. Both are the same 12 bytes at offsets 0/4/8 in std430. This alias is
# expanded into the host's three scalar names before comparison, so it is a SPELLING
# equivalence only -- a genuine reorder, retype, insertion or deletion still fails, including
# one that swaps a dispatch component with `element_count`.
INDIRECT_DISPATCH_FIELD_ALIASES: dict[str, tuple[str, ...]] = {
    "dispatch_xyz": ("dispatch_x", "dispatch_y", "dispatch_z"),
}

# C++ sources that may embed GLSL as a string literal. They are scanned for buffer-block
# declarations exactly like a `.glsl` file, because a declaration hidden in a raw string literal
# is no less an ABI mirror -- `renderer/gpu_sorter.cpp`'s `IndirectCount` blocks read the same
# buffer the tile prefix scan writes. The file set is DERIVED (every C/C++ source under the
# module), not listed: a hand-kept list silently skipped any new translation unit that embedded
# a declaration. Build-generated `*.gen.*` files are excluded (the pattern .gitignore uses):
# `*.glsl.gen.h` embeds a copy of a tracked `.glsl` file the SHADER_ROOTS sweep already checks,
# and scanning the copy would report every in-tree build's declarations twice.
INDIRECT_DISPATCH_EMBEDDED_GLSL_ROOT = ROOT / "modules" / "gaussian_splatting"
INDIRECT_DISPATCH_EMBEDDED_GLSL_SUFFIXES = frozenset({".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".inc", ".inl"})


def _discover_embedded_glsl_sources() -> list[Path]:
    return sorted(
        path
        for path in INDIRECT_DISPATCH_EMBEDDED_GLSL_ROOT.rglob("*")
        if path.suffix.lower() in INDIRECT_DISPATCH_EMBEDDED_GLSL_SUFFIXES
        and ".gen." not in path.name
        and path.is_file()
    )

# Host-side C++ structs OTHER than the canonical one that redeclare the same layout and are
# reinterpret_cast over the same bytes. Each is compared field-by-field against
# IndirectDispatchLayout. Prefer deleting these in favour of the canonical struct; until then
# they are pinned, because a canonical reorder would leave them reading the wrong word.
INDIRECT_DISPATCH_HOST_STRUCT_MIRRORS: tuple[tuple[Path, str], ...] = (
    (
        ROOT / "modules" / "gaussian_splatting" / "renderer" / "tile_render_prefix_scan.cpp",
        "IndirectDispatchReadback",
    ),
)

# Every GLSL declaration of the 24-byte IndirectDispatchLayout, as
# (source_path, block_name, set, binding). All twelve are views of the same host struct: the five
# `IndirectDispatch`/`InstanceCount` blocks bound to buffers the host creates with
# `sizeof(GaussianSplatting::IndirectDispatchLayout)`, the three `InstanceIndirectDispatch`
# views of the instance-pipeline indirect-count buffer (created with that same sizeof at
# renderer/resident_instance_contract_publisher.cpp), and the four `IndirectCount` blocks in
# gpu_sorter.cpp's embedded radix-sort shaders. Three of those four (histogram, workgroup
# prefix, scatter) are PREFIX views that declare only `dispatch_xyz[3] + element_count`; a
# prefix view is validated against the leading fields of the host layout, so it may stop early
# but may not reorder, retype or insert.
#
# This list decides WHICH set/binding each declaration must use -- that is policy. WHICH
# declarations exist is DERIVED from the tree by the sweep in _check_indirect_dispatch_abi,
# which validates every occurrence it finds against the host layout. Entries sharing one
# (file, block) name are matched to that block's declarations IN FILE ORDER, one entry per
# declaration: an occurrence with no entry fails, and so does an entry with no occurrence. A
# duplicate declaration of an already-listed block name (an `#ifdef`/`#else` variant pair, say)
# therefore fails unless someone deliberately lists it, rather than being credited to the first.
INDIRECT_DISPATCH_SHADER_MIRRORS: tuple[tuple[Path, str, int, int], ...] = (
    (ROOT / "modules" / "gaussian_splatting" / "shaders" / "tile_prefix_scan.glsl", "IndirectDispatch", 0, 5),
    # #1544: pass 4 (total order of the sorted overlap records) reads element_count.
    (ROOT / "modules" / "gaussian_splatting" / "shaders" / "tile_prefix_scan.glsl", "OrderCount", 0, 2),
    (ROOT / "modules" / "gaussian_splatting" / "shaders" / "tile_rasterizer.glsl", "IndirectDispatch", 0, 6),
    (ROOT / "modules" / "gaussian_splatting" / "shaders" / "tile_rasterizer_compute.glsl", "IndirectDispatch", 0, 6),
    (ROOT / "modules" / "gaussian_splatting" / "shaders" / "tile_binning.glsl", "IndirectDispatch", 0, 9),
    (ROOT / "modules" / "gaussian_splatting" / "shaders" / "tile_binning.glsl", "InstanceIndirectDispatch", 0, 15),
    (
        ROOT / "modules" / "gaussian_splatting" / "shaders" / "includes" / "tile_raster_common.glsl",
        "InstanceIndirectDispatch",
        0,
        15,
    ),
    (ROOT / "modules" / "gaussian_splatting" / "compute" / "instance_count_clamp.glsl", "IndirectDispatch", 0, 1),
    (ROOT / "modules" / "gaussian_splatting" / "compute" / "instance_count_clamp.glsl", "InstanceCount", 0, 3),
    # #1544 (A2b-1): the depth-sort order audit reads the depth sort's element_count.
    (ROOT / "modules" / "gaussian_splatting" / "compute" / "depth_sort_order_audit.glsl", "AuditCount", 0, 1),
    # Embedded GLSL in C++ raw string literals, in file order: the histogram, workgroup-prefix and
    # scatter prefix views of the radix sort's count buffer, then the dispatch-args shader's full
    # view (which reads global_sort_resources.indirect_dispatch_buffer).
    (ROOT / "modules" / "gaussian_splatting" / "renderer" / "gpu_sorter.cpp", "IndirectCount", 0, 2),
    (ROOT / "modules" / "gaussian_splatting" / "renderer" / "gpu_sorter.cpp", "IndirectCount", 0, 3),
    (ROOT / "modules" / "gaussian_splatting" / "renderer" / "gpu_sorter.cpp", "IndirectCount", 0, 6),
    (ROOT / "modules" / "gaussian_splatting" / "renderer" / "gpu_sorter.cpp", "IndirectCount", 0, 0),
    # The block radix sort's shared GLSL prefix (one declaration, prepended to all six kernels) is a
    # prefix view of the same count buffer, bound at 0 by RadixSort::_create_block_sort_sets().
    (ROOT / "modules" / "gaussian_splatting" / "renderer" / "gpu_radix_block_sort.cpp", "IndirectCount", 0, 0),
)

# Host-side binding wiring: (cpp_path, buffer_expression_substring, expected_binding,
# expected_occurrences). For every `X.append_id(<expr containing the substring>)` the checker
# walks back to the nearest preceding `X.binding = N;` and requires N == expected_binding, so
# the C++ uniform-set slot and the GLSL `binding =` qualifier are pinned to the same number
# from both ends. The occurrence count is pinned as well: a new binding site that nobody
# reviewed fails here rather than being silently accepted.
#
# gpu_sorter.cpp's embedded IndirectCount shaders and compute/instance_count_clamp.glsl are not
# wired through append_id: they pass the binding as a literal argument (an RD::Uniform
# constructor, or gpu_sorting_pipeline.cpp's `append_binding(list, type, N, buffer, label)`
# helper), and are pinned in INDIRECT_DISPATCH_HOST_CTOR_BINDING_PINS below.
INDIRECT_DISPATCH_HOST_BINDING_PINS: tuple[tuple[Path, str, int, int], ...] = (
    (
        ROOT / "modules" / "gaussian_splatting" / "renderer" / "tile_render_prefix_scan.cpp",
        "global_sort_resources.indirect_dispatch_buffer",
        5,
        1,
    ),
    (
        ROOT / "modules" / "gaussian_splatting" / "renderer" / "tile_render_binning.cpp",
        "global_sort_resources.indirect_dispatch_buffer",
        9,
        1,
    ),
    (
        ROOT / "modules" / "gaussian_splatting" / "renderer" / "tile_render_order.cpp",
        "global_sort_resources.indirect_dispatch_buffer",
        2,  # #1544: tile_prefix_scan.glsl pass 4 OrderCount
        1,
    ),
    (
        ROOT / "modules" / "gaussian_splatting" / "renderer" / "tile_render_rasterizer_stage.cpp",
        "global_sort_resources.indirect_dispatch_buffer",
        6,
        2,  # fragment + compute rasterizer variants
    ),
    (
        ROOT / "modules" / "gaussian_splatting" / "interfaces" / "gpu_sorting_pipeline.cpp",
        "p_count_buffer",
        1,  # #1544 (A2b-1): compute/depth_sort_order_audit.glsl AuditCount
        1,
    ),
    (
        ROOT / "modules" / "gaussian_splatting" / "renderer" / "tile_render_binning.cpp",
        "instance_pipeline_buffers.indirect_count_buffer",
        15,
        2,  # COUNT + EMIT passes
    ),
    (
        ROOT / "modules" / "gaussian_splatting" / "renderer" / "tile_render_rasterizer_stage.cpp",
        "instance_pipeline_buffers.indirect_count_buffer",
        15,
        2,  # fragment + compute rasterizer variants
    ),
)

# Literal-argument host bindings, which the append_id walk above cannot see, in either spelling:
# `<list>.push_back(RD::Uniform(<type>, N, <buffer>))` or `append_binding(<list>, <type>, N,
# <buffer>, <label>)`. (cpp_path, list_variable, buffer_variable, expected_binding,
# expected_occurrences). All four embedded radix-sort IndirectCount shaders (gpu_sorter.cpp,
# pinned at bindings 2/3/6/0 in INDIRECT_DISPATCH_SHADER_MIRRORS) and the instance count clamp
# (instance_count_clamp.glsl bindings 1/3) are wired this way. Coverage is
# also checked in reverse: every constructor-form site in a pinned file that binds a pinned
# buffer variable must be accounted for by these pins, so a new uniform list that binds the
# count buffer cannot go unpinned.
INDIRECT_DISPATCH_HOST_CTOR_BINDING_PINS: tuple[tuple[Path, str, str, int, int], ...] = (
    (ROOT / "modules" / "gaussian_splatting" / "renderer" / "gpu_sorter.cpp", "histogram_uniforms", "count_buffer", 2, 1),
    (ROOT / "modules" / "gaussian_splatting" / "renderer" / "gpu_sorter.cpp", "wg_prefix_uniforms", "count_buffer", 3, 1),
    (ROOT / "modules" / "gaussian_splatting" / "renderer" / "gpu_sorter.cpp", "scatter_uniforms", "count_buffer", 6, 1),
    (ROOT / "modules" / "gaussian_splatting" / "renderer" / "gpu_sorter.cpp", "dispatch_uniforms", "count_buffer", 0, 1),
    (
        ROOT / "modules" / "gaussian_splatting" / "interfaces" / "gpu_sorting_pipeline.cpp",
        "clamp_bindings",
        "inputs.indirect_count_buffer",
        1,
        1,
    ),
    (
        ROOT / "modules" / "gaussian_splatting" / "interfaces" / "gpu_sorting_pipeline.cpp",
        "clamp_bindings",
        "inputs.instance_count_buffer",
        3,
        1,
    ),
)


def _literal_binding_sites(text: str, list_pattern: str, buffer_var: str) -> list[tuple[str, int]]:
    """(list_name, binding) for every literal-argument binding of `buffer_var` in `text`, in
    either spelling INDIRECT_DISPATCH_HOST_CTOR_BINDING_PINS accepts. `list_pattern` is a regex
    for the list variable: an escaped name, or `\\w+` for any list."""
    buffer = re.escape(buffer_var)
    patterns = (
        rf"\b(?P<list>{list_pattern})\s*\.\s*push_back\(\s*RD::Uniform\(\s*RD::\w+\s*,\s*(?P<binding>\d+)\s*,\s*"
        rf"{buffer}\s*\)\s*\)",
        rf"\bappend_binding\(\s*(?P<list>{list_pattern})\s*,\s*RD::\w+\s*,\s*(?P<binding>\d+)\s*,\s*{buffer}\s*,",
    )
    return [(m.group("list"), int(m.group("binding"))) for pattern in patterns for m in re.finditer(pattern, text)]

# Derived completeness sweep: EVERY buffer block whose body declares ANY IndirectDispatch marker
# field (full views and prefix views alike) is discovered from the tree and validated on the
# spot, then matched against INDIRECT_DISPATCH_SHADER_MIRRORS. Occurrence-keyed, so a SECOND
# declaration of an already-listed block name -- the `#ifdef`/`#else` variant-pair shape, which
# tile_binning.glsl's EMIT-pass block is already one half of -- is checked in its own right
# instead of being credited to the first one.
_INDIRECT_DISPATCH_BLOCK_RE = re.compile(
    r"layout\s*\((?P<args>[^)]*)\)\s*(?:readonly\s+|writeonly\s+|coherent\s+|restrict\s+|volatile\s+)*"
    r"buffer\s+(?P<block>\w+)\s*\{(?P<body>[^{}]*?)\}\s*\w+\s*;",
    re.DOTALL,
)
_INDIRECT_DISPATCH_MARKER_FIELDS = frozenset({"element_count", "overflow_flag", "unclamped_total"})
_LAYOUT_SET_RE = re.compile(r"\bset\s*=\s*(\d+)")
_LAYOUT_BINDING_RE = re.compile(r"\bbinding\s*=\s*(\d+)")
_UNIFORM_BINDING_ASSIGN_RE = re.compile(r"(?P<var>\w+)\s*\.\s*binding\s*=\s*(?P<binding>\d+)\s*;")
_RD_UNIFORM_DECL_RE_TEMPLATE = r"RD\s*::\s*Uniform\s+{var}\s*(?:=[^;]*)?;"
_LINE_COMMENT_RE = re.compile(r"//[^\n]*")
_BLOCK_COMMENT_RE = re.compile(r"/\*.*?\*/", re.DOTALL)


def _blank_comments(text: str) -> str:
    """Replace every comment's characters with spaces, preserving length and newlines.

    Byte offsets stay valid, so a match position in the blanked text still indexes the real
    file. Without this a commented-out `uniform.binding = 6;` sitting between the real
    assignment and the `append_id` would be read as the nearest preceding assignment and the
    guard would report agreement while the live code used a different slot -- a way to make the
    pin lie using nothing but a comment."""

    def blank(match: re.Match[str]) -> str:
        return "".join("\n" if ch == "\n" else " " for ch in match.group(0))

    return _LINE_COMMENT_RE.sub(blank, _BLOCK_COMMENT_RE.sub(blank, text))


def _indirect_dispatch_declarations(path: Path) -> list[tuple[str, str, str]]:
    """Return (block_name, layout_args, body) for every buffer block in `path` whose parsed
    field names include ANY IndirectDispatchLayout marker field.

    Any, not all: the radix sorter's histogram/prefix/scatter shaders declare only the
    `dispatch_xyz[3] + element_count` prefix of the same buffer, and requiring the full marker
    set excluded them from every check. What a discovered block must then satisfy (a leading
    prefix of the host layout) is decided by the caller, so a block that names a marker field in
    the wrong place fails instead of being skipped.

    Discovery is by PARSED FIELD NAME, not by a literal `"uint element_count;"` substring, so a
    declaration cannot hide from the sweep by being reformatted (an extra space was enough
    before). Comments are blanked first, so a commented-out block is not discovered and a
    comment inside a live block cannot break the match."""
    found: list[tuple[str, str, str]] = []
    text = _blank_comments(path.read_text(encoding="utf-8"))
    for match in _INDIRECT_DISPATCH_BLOCK_RE.finditer(text):
        body = match.group("body")
        try:
            names = {field.name for field in _parse_fields_from_body(body, path)}
        except RuntimeError:
            # A block this engine cannot parse is not silently skipped: if it names any marker
            # field it is reported, because an unparsable mirror is an unchecked mirror.
            if any(marker in body for marker in _INDIRECT_DISPATCH_MARKER_FIELDS):
                raise
            continue
        if _INDIRECT_DISPATCH_MARKER_FIELDS & names:
            found.append((match.group("block"), match.group("args").strip(), body))
    return found


def _expand_indirect_dispatch_aliases(layout: LayoutSpec) -> tuple[tuple[str, str, int], ...]:
    """Flatten a LayoutSpec into ((field_name, base_type, offset), ...), expanding the accepted
    `dispatch_xyz[3]` spelling into the host's three scalar names at +0/+4/+8. Every other
    array field is left as-is (and would therefore mismatch a scalar host field, which is the
    intent -- only the one documented spelling is equivalent)."""
    flat: list[tuple[str, str, int]] = []
    for field in layout.fields:
        base_offset = layout.offsets[field.name]
        alias = INDIRECT_DISPATCH_FIELD_ALIASES.get(field.name)
        if alias is not None and field.components == len(alias):
            # _SCALAR_BASE_TYPES maps to (base_type, alignment, SIZE) -- index 2, not 1.
            scalar_size = _SCALAR_BASE_TYPES[field.base_type][2] if field.base_type in _SCALAR_BASE_TYPES else 4
            for index, alias_name in enumerate(alias):
                flat.append((alias_name, field.base_type, base_offset + index * scalar_size))
            continue
        if field.components == 1:
            flat.append((field.name, field.base_type, base_offset))
        else:
            flat.append((f"{field.name}[{field.components}]", field.base_type, base_offset))
    return tuple(flat)


def _check_indirect_dispatch_abi(failures: list[str]) -> dict[str, int]:
    """Pin IndirectDispatchLayout across the host struct, every GLSL declaration of it, and the
    host C++ that binds those declarations' slots. See INDIRECT_DISPATCH_SHADER_MIRRORS.

    Returns what was actually examined (declarations discovered, host binding sites walked,
    host struct mirrors compared). main() prints its coverage line FROM this value, and
    tests/ci/test_check_gaussian_layout_sync.py (run by the guard lane before this script)
    asserts main() calls this function and that every count is non-zero, so deleting the call
    turns the guard lane red instead of silently dropping every check."""
    coverage = {"glsl_declarations": 0, "host_binding_sites": 0, "host_ctor_binding_sites": 0, "host_struct_mirrors": 0}
    host_text = INDIRECT_DISPATCH_HOST_HEADER.read_text(encoding="utf-8")
    host_def = _parse_struct_definition(INDIRECT_DISPATCH_HOST_HEADER, INDIRECT_DISPATCH_HOST_NAME)
    host_layout = _layout_struct({INDIRECT_DISPATCH_HOST_NAME: host_def}, INDIRECT_DISPATCH_HOST_NAME, "host")
    host_rel = INDIRECT_DISPATCH_HOST_HEADER.relative_to(ROOT)

    # (a) Host self-consistency against this struct's own static_asserts, so the contracts stay
    #     the single source of truth. IndirectDispatchLayout spells its size as
    #     `sizeof(uint32_t) * 6`, which _parse_push_constant_size_contract resolves (the plain
    #     _parse_struct_size_contract only reads the literal form).
    contract_size = _parse_push_constant_size_contract(host_text, INDIRECT_DISPATCH_HOST_NAME)
    if contract_size is None:
        failures.append(
            f"{host_rel}: `{INDIRECT_DISPATCH_HOST_NAME}` has no `sizeof` static_assert to anchor the "
            "IndirectDispatch shader mirrors against"
        )
    elif host_layout.size != contract_size:
        failures.append(
            f"{host_rel}: computed {INDIRECT_DISPATCH_HOST_NAME} size {host_layout.size} != host contract {contract_size}"
        )
    offset_contracts = _parse_struct_offset_contracts(host_text, INDIRECT_DISPATCH_HOST_NAME)
    if not offset_contracts:
        failures.append(
            f"{host_rel}: `{INDIRECT_DISPATCH_HOST_NAME}` has no `offsetof` static_asserts; the field "
            "offsets the shaders are compared against would be unanchored"
        )
    for field_name, expected_offset in offset_contracts.items():
        actual_offset = host_layout.offsets.get(field_name)
        if actual_offset != expected_offset:
            failures.append(
                f"{host_rel}: {INDIRECT_DISPATCH_HOST_NAME}.{field_name} computed offset {actual_offset} "
                f"!= host contract {expected_offset}"
            )

    host_flat = _expand_indirect_dispatch_aliases(host_layout)

    # (b) Every GLSL declaration in the tree, DISCOVERED rather than looked up: each occurrence
    #     is validated on its own body and its own layout qualifiers, then matched against the
    #     pinned list. Looking each pinned entry up by name would check only the FIRST
    #     declaration of that name in the file, so an `#ifdef`/`#else` variant pair could carry a
    #     drifted second copy for free. Entries sharing a (file, block) name are consumed in file
    #     order, one per declaration.
    pinned_specs: dict[tuple[Path, str], list[tuple[int, int]]] = {}
    for path, block, expected_set, expected_binding in INDIRECT_DISPATCH_SHADER_MIRRORS:
        pinned_specs.setdefault((path, block), []).append((expected_set, expected_binding))
    seen_counts: dict[tuple[Path, str], int] = {}
    sources = [path for root in SHADER_ROOTS for path in sorted(root.rglob("*.glsl"))]
    sources += _discover_embedded_glsl_sources()
    for path in sources:
        for block_name, raw_args, body in _indirect_dispatch_declarations(path):
            rel = path.relative_to(ROOT)
            key = (path, block_name)
            seen_counts[key] = seen_counts.get(key, 0) + 1
            coverage["glsl_declarations"] += 1
            occurrence = seen_counts[key]
            label = f"`buffer {block_name}`" + (f" (occurrence {occurrence})" if occurrence > 1 else "")

            block_def = StructDef(block_name, _parse_fields_from_body(body, path), None)
            block_layout = _layout_struct({block_name: block_def}, block_name, "shader")
            block_flat = _expand_indirect_dispatch_aliases(block_layout)
            # A declaration may be a leading PREFIX of the host layout (the radix sorter's
            # histogram/prefix/scatter views stop after element_count) but must match every field
            # it does declare, word for word. An empty or non-leading slice is not a prefix.
            if not block_flat or block_flat != host_flat[: len(block_flat)]:
                failures.append(
                    f"{rel}: {label} layout {list(block_flat)} is not a leading prefix of host "
                    f"{INDIRECT_DISPATCH_HOST_NAME} {list(host_flat)}. The host writes this buffer as "
                    f"{INDIRECT_DISPATCH_HOST_NAME}; a field that moved reads a different word on the GPU."
                )
            if block_layout.size > host_layout.size or (
                len(block_flat) == len(host_flat) and block_layout.size != host_layout.size
            ):
                failures.append(
                    f"{rel}: {label} size {block_layout.size} does not fit host "
                    f"{INDIRECT_DISPATCH_HOST_NAME} size {host_layout.size}"
                )
            if "std430" not in raw_args:
                failures.append(
                    f"{rel}: {label} is declared `layout({raw_args})`, not std430. The host writes a "
                    "packed C++ struct; std140 would pad it."
                )

            specs = pinned_specs.get(key)
            if specs is None:
                failures.append(
                    f"{rel}: {label} declares IndirectDispatchLayout fields but is not in "
                    "INDIRECT_DISPATCH_SHADER_MIRRORS, so its set/binding is pinned by nothing. Add it "
                    "(with its set and binding) to the list."
                )
                continue
            if occurrence > len(specs):
                failures.append(
                    f"{rel}: {label} -- `{block_name}` is declared {occurrence} time(s) in this file but "
                    f"INDIRECT_DISPATCH_SHADER_MIRRORS pins {len(specs)}. An extra declaration (an #ifdef "
                    "variant, say) is pinned by nothing; list it deliberately, in file order."
                )
                continue
            expected_set, expected_binding = specs[occurrence - 1]
            set_match = _LAYOUT_SET_RE.search(raw_args)
            binding_match = _LAYOUT_BINDING_RE.search(raw_args)
            actual_set = int(set_match.group(1)) if set_match else None
            actual_binding = int(binding_match.group(1)) if binding_match else None
            if actual_set != expected_set:
                failures.append(f"{rel}: {label} is at set {actual_set}, pinned set {expected_set}")
            if actual_binding != expected_binding:
                failures.append(
                    f"{rel}: {label} is at binding {actual_binding}, pinned binding {expected_binding}. "
                    "The host wires this slot in C++ (see INDIRECT_DISPATCH_HOST_BINDING_PINS and "
                    "INDIRECT_DISPATCH_HOST_CTOR_BINDING_PINS); a one-sided change binds a different buffer "
                    "here while every layout check still passes."
                )

    # (c) Completeness in the other direction: a pinned declaration that the sweep did not find
    #     has been renamed, deleted or reformatted past the parser -- all of which silently
    #     shrink what is checked, so none of them may pass.
    for key, specs in pinned_specs.items():
        found = seen_counts.get(key, 0)
        path, block_name = key
        for index, (expected_set, expected_binding) in enumerate(specs[found:], start=found + 1):
            failures.append(
                f"{path.relative_to(ROOT)}: pinned `buffer {block_name}` #{index} of {len(specs)} (set "
                f"{expected_set}, binding {expected_binding}) was NOT found ({found} declaration(s) "
                "discovered). It was renamed, removed, or written in a form the sweep cannot parse; either "
                "way its ABI is no longer checked. Update INDIRECT_DISPATCH_SHADER_MIRRORS deliberately."
            )

    # (c2) Host-side C++ structs that redeclare the same layout instead of using the canonical one.
    for host_mirror_path, host_mirror_name in INDIRECT_DISPATCH_HOST_STRUCT_MIRRORS:
        mirror_rel = host_mirror_path.relative_to(ROOT)
        if not host_mirror_path.exists():
            failures.append(f"{mirror_rel}: expected host mirror struct `{host_mirror_name}` file not found")
            continue
        mirror_def = _parse_struct_definition(host_mirror_path, host_mirror_name)
        mirror_layout = _layout_struct({host_mirror_name: mirror_def}, host_mirror_name, "host")
        mirror_flat = _expand_indirect_dispatch_aliases(mirror_layout)
        coverage["host_struct_mirrors"] += 1
        if mirror_flat != host_flat or mirror_layout.size != host_layout.size:
            failures.append(
                f"{mirror_rel}: `struct {host_mirror_name}` layout {list(mirror_flat)} (size "
                f"{mirror_layout.size}) != host {INDIRECT_DISPATCH_HOST_NAME} {list(host_flat)} (size "
                f"{host_layout.size}). This struct is reinterpret_cast over the same bytes, so it reads a "
                "different word the moment the canonical struct moves."
            )

    # (d) Host C++ binding slots must equal the pinned GLSL binding numbers.
    for cpp_path, buffer_expr, expected_binding, expected_occurrences in INDIRECT_DISPATCH_HOST_BINDING_PINS:
        cpp_rel = cpp_path.relative_to(ROOT)
        if not cpp_path.exists():
            failures.append(f"{cpp_rel}: expected IndirectDispatch host binding site not found")
            continue
        # Comments blanked: a commented-out `uniform.binding = N;` must not be mistaken for the
        # live assignment, and a commented-out append_id must not be counted as a binding site.
        text = _blank_comments(cpp_path.read_text(encoding="utf-8"))
        append_sites = [m for m in re.finditer(rf"(?P<var>\w+)\s*\.\s*append_id\([^)]*{re.escape(buffer_expr)}", text)]
        if len(append_sites) != expected_occurrences:
            failures.append(
                f"{cpp_rel}: found {len(append_sites)} `append_id(...{buffer_expr})` site(s), pinned "
                f"{expected_occurrences}. A new or removed binding site for the IndirectDispatch buffer "
                "must be reconciled with INDIRECT_DISPATCH_HOST_BINDING_PINS, not silently accepted."
            )
        coverage["host_binding_sites"] += len(append_sites)
        for site in append_sites:
            var = site.group("var")
            # Anchor the backwards walk to this uniform's OWN declaration. Scanning the whole
            # file and taking the last match crosses function boundaries, so deleting a
            # `uniform.binding = N;` would silently fall back to an identically-named variable in
            # the previous function -- and RD::Uniform::binding defaults to 0, which is a real
            # slot. The window is [declaration, append_id).
            decl_re = re.compile(_RD_UNIFORM_DECL_RE_TEMPLATE.format(var=re.escape(var)))
            decls = list(decl_re.finditer(text, 0, site.start()))
            if not decls:
                failures.append(
                    f"{cpp_rel}: `{var}.append_id(...{buffer_expr})` has no preceding `RD::Uniform {var};` "
                    "declaration to anchor its binding assignment to, so the slot cannot be pinned."
                )
                continue
            window_start = decls[-1].end()
            assigns = [
                m
                for m in _UNIFORM_BINDING_ASSIGN_RE.finditer(text, window_start, site.start())
                if m.group("var") == var
            ]
            if not assigns:
                failures.append(
                    f"{cpp_rel}: `{var}.append_id(...{buffer_expr})` has no `{var}.binding = N;` between its "
                    f"`RD::Uniform {var};` declaration and the append_id. RD::Uniform::binding defaults to 0, "
                    "so the buffer would silently land in slot 0."
                )
                continue
            actual = int(assigns[-1].group("binding"))
            if actual != expected_binding:
                failures.append(
                    f"{cpp_rel}: `{var}` binds {buffer_expr} at binding {actual}, pinned {expected_binding} "
                    "(the GLSL side declares that binding; see INDIRECT_DISPATCH_SHADER_MIRRORS)."
                )

    # (e) Constructor-form host bindings (see INDIRECT_DISPATCH_HOST_CTOR_BINDING_PINS).
    pinned_ctor_totals: dict[tuple[Path, str], int] = {}
    for cpp_path, list_var, buffer_var, expected_binding, expected_occurrences in INDIRECT_DISPATCH_HOST_CTOR_BINDING_PINS:
        cpp_rel = cpp_path.relative_to(ROOT)
        if not cpp_path.exists():
            failures.append(f"{cpp_rel}: expected IndirectDispatch constructor binding site not found")
            continue
        text = _blank_comments(cpp_path.read_text(encoding="utf-8"))
        sites = _literal_binding_sites(text, re.escape(list_var), buffer_var)
        if len(sites) != expected_occurrences:
            failures.append(
                f"{cpp_rel}: found {len(sites)} literal-argument binding site(s) of {buffer_var} in `{list_var}`, "
                f"pinned {expected_occurrences}. Reconcile it with INDIRECT_DISPATCH_HOST_CTOR_BINDING_PINS."
            )
        coverage["host_ctor_binding_sites"] += len(sites)
        pinned_ctor_totals[(cpp_path, buffer_var)] = pinned_ctor_totals.get((cpp_path, buffer_var), 0) + expected_occurrences
        for _list_name, actual in sites:
            if actual != expected_binding:
                failures.append(
                    f"{cpp_rel}: `{list_var}` binds {buffer_var} at binding {actual}, pinned {expected_binding} "
                    "(the GLSL side declares that binding; see INDIRECT_DISPATCH_SHADER_MIRRORS)."
                )

    # (e2) Reverse coverage for (e): every constructor-form site in a pinned file that binds a
    #      pinned buffer variable, through ANY uniform list, must be accounted for by the pins. A
    #      new pass that binds the count buffer from a list nobody pinned fails here instead of
    #      sitting outside the per-list occurrence counts.
    for (cpp_path, buffer_var), pinned_total in pinned_ctor_totals.items():
        text = _blank_comments(cpp_path.read_text(encoding="utf-8"))
        all_sites = _literal_binding_sites(text, r"\w+", buffer_var)
        if len(all_sites) != pinned_total:
            failures.append(
                f"{cpp_path.relative_to(ROOT)}: found {len(all_sites)} literal-argument binding(s) of "
                f"`{buffer_var}` across uniform lists {sorted({name for name, _ in all_sites})}, but "
                f"INDIRECT_DISPATCH_HOST_CTOR_BINDING_PINS accounts for {pinned_total}. A binding of this "
                "buffer from an unpinned list has an unchecked slot; pin it."
            )

    return coverage


# C4b: the binding-3 overlap-statistics SSBO is a GLSL `buffer` block (not a `struct`) and is
# declared under two block type names across three shaders (all with identical fields and the
# shared `overflow_stats` instance). Validate the host mirror TileOverflowStatsSnapshot against
# EVERY one of those declarations so a trailing/edited field on any single side is caught -- a
# silent drift here is GPU-buffer corruption. host = C++ struct; shaders = buffer blocks.
OVERFLOW_STATS_HOST_NAME = "TileOverflowStatsSnapshot"
OVERFLOW_STATS_SHADER_MIRRORS: tuple[tuple[Path, str], ...] = (
    (ROOT / "modules" / "gaussian_splatting" / "shaders" / "tile_binning.glsl", "OverflowStats"),
    (ROOT / "modules" / "gaussian_splatting" / "shaders" / "tile_rasterizer.glsl", "OverflowStatisticsBuffer"),
    (ROOT / "modules" / "gaussian_splatting" / "shaders" / "tile_rasterizer_compute.glsl", "OverflowStatisticsBuffer"),
)


def _check_overflow_stats_mirror(failures: list[str]) -> None:
    host_text = TILE_RENDER_TYPES_H.read_text(encoding="utf-8")
    host_def = _parse_struct_definition(TILE_RENDER_TYPES_H, OVERFLOW_STATS_HOST_NAME)
    host_layout = _layout_struct({OVERFLOW_STATS_HOST_NAME: host_def}, OVERFLOW_STATS_HOST_NAME, "host")

    # Host self-consistency: computed layout must match this struct's own sizeof static_assert.
    contract_size = _parse_struct_size_contract(host_text, OVERFLOW_STATS_HOST_NAME)
    if contract_size is None:
        failures.append(
            f"{TILE_RENDER_TYPES_H.relative_to(ROOT)}: `{OVERFLOW_STATS_HOST_NAME}` has no literal `sizeof` static_assert to anchor the OverflowStats mirror"
        )
    elif host_layout.size != contract_size:
        failures.append(
            f"{TILE_RENDER_TYPES_H.relative_to(ROOT)}: computed {OVERFLOW_STATS_HOST_NAME} size {host_layout.size} != host contract {contract_size}"
        )

    # Every shader buffer-block declaration of the shared binding-3 buffer must match the host
    # layout field-by-field (names, std430 signatures, offsets, size).
    for shader_path, block_name in OVERFLOW_STATS_SHADER_MIRRORS:
        if not shader_path.exists():
            failures.append(f"{block_name}: expected OverflowStats shader mirror {shader_path.relative_to(ROOT)} not found")
            continue
        block_def = _parse_buffer_block_definition(shader_path, block_name)
        block_layout = _layout_struct({block_name: block_def}, block_name, "shader")
        _compare_layouts(host_layout, block_layout, shader_path, block_name, OVERFLOW_STATS_HOST_NAME, failures)


DEBUG_COUNTERS_HOST_NAME = "TileDebugCounterSnapshot"
DEBUG_COUNTERS_SHADER_MIRRORS: tuple[tuple[Path, str], ...] = (
    (ROOT / "modules" / "gaussian_splatting" / "shaders" / "tile_binning.glsl", "DebugCounters"),
)


def _check_debug_counters_mirror(failures: list[str]) -> None:
    """The binning DebugCounters SSBO (binding 6) is sized from and read back into the host
    TileDebugCounterSnapshot byte-for-byte (tile_render_debug_stats.cpp), so both must agree
    field by field. #1054 appended sh_unknown_encoding_count; this pins the append."""
    host_text = TILE_RENDER_TYPES_H.read_text(encoding="utf-8")
    host_def = _parse_struct_definition(TILE_RENDER_TYPES_H, DEBUG_COUNTERS_HOST_NAME)
    host_layout = _layout_struct({DEBUG_COUNTERS_HOST_NAME: host_def}, DEBUG_COUNTERS_HOST_NAME, "host")
    contract_size = _parse_struct_size_contract(host_text, DEBUG_COUNTERS_HOST_NAME)
    if contract_size is None:
        failures.append(
            f"{TILE_RENDER_TYPES_H.relative_to(ROOT)}: `{DEBUG_COUNTERS_HOST_NAME}` has no literal `sizeof` static_assert to anchor the DebugCounters mirror"
        )
    elif host_layout.size != contract_size:
        failures.append(
            f"{TILE_RENDER_TYPES_H.relative_to(ROOT)}: computed {DEBUG_COUNTERS_HOST_NAME} size {host_layout.size} != host contract {contract_size}"
        )
    for shader_path, block_name in DEBUG_COUNTERS_SHADER_MIRRORS:
        if not shader_path.exists():
            failures.append(f"{block_name}: expected DebugCounters shader mirror {shader_path.relative_to(ROOT)} not found")
            continue
        block_def = _parse_buffer_block_definition(shader_path, block_name)
        block_layout = _layout_struct({block_name: block_def}, block_name, "shader")
        _compare_layouts(host_layout, block_layout, shader_path, block_name, DEBUG_COUNTERS_HOST_NAME, failures)


# #2011: the host resets the head of the binding-29 LargeSplatList and sizes the buffer for its entries. The block goes on with
# an array of `LargeSplat`, so its head is compared with the host struct, and the entry size and the bit split with the host's.
LARGE_SPLAT_HOST_NAME = "TileLargeSplatHeaderGPU"
LARGE_SPLAT_SHADER = ROOT / "modules" / "gaussian_splatting" / "shaders" / "tile_binning.glsl"


def _check_large_splat_list_mirror(failures: list[str]) -> None:
    host_text = TILE_RENDER_TYPES_H.read_text(encoding="utf-8")
    shader_text = LARGE_SPLAT_SHADER.read_text(encoding="utf-8")
    host_def = _parse_struct_definition(TILE_RENDER_TYPES_H, LARGE_SPLAT_HOST_NAME)
    host_layout = _layout_struct({LARGE_SPLAT_HOST_NAME: host_def}, LARGE_SPLAT_HOST_NAME, "host")
    contract_size = _parse_struct_size_contract(host_text, LARGE_SPLAT_HOST_NAME)
    if host_layout.size != contract_size:
        failures.append(f"{TILE_RENDER_TYPES_H.name}: computed {LARGE_SPLAT_HOST_NAME} size {host_layout.size} != host contract {contract_size}")
    head = re.search(
        r"binding = 29, std430\) coherent buffer LargeSplatList \{(.*?)^\s*LargeSplat entries\[", shader_text, re.DOTALL | re.MULTILINE
    )
    if not head:
        failures.append(f"{LARGE_SPLAT_SHADER.name}: no LargeSplatList block at binding 29 with its `LargeSplat entries[` array")
        return
    block_def = StructDef("LargeSplatList", _parse_fields_from_body(head.group(1), LARGE_SPLAT_SHADER), None)
    block_layout = _layout_struct({"LargeSplatList": block_def}, "LargeSplatList", "shader")
    _compare_layouts(host_layout, block_layout, LARGE_SPLAT_SHADER, "LargeSplatList", LARGE_SPLAT_HOST_NAME, failures)
    entry = _layout_struct({"LargeSplat": _parse_struct_definition(LARGE_SPLAT_SHADER, "LargeSplat")}, "LargeSplat", "shader")
    bits = re.findall(r"^#define GS_LARGE_SPLAT_BLOCK_BITS (\d+)\b", shader_text, re.MULTILINE)
    for name, shader_values in (("TILE_LARGE_SPLAT_ENTRY_BYTES", [str(entry.size)]), ("TILE_LARGE_SPLAT_BLOCK_BITS", bits)):
        host_values = re.findall(rf"^static constexpr uint32_t {name} = (\d+);", host_text, re.MULTILINE)
        if len(host_values) != 1 or host_values != shader_values:
            failures.append(f"{LARGE_SPLAT_SHADER.name}: {name} is {host_values} on the host, {shader_values} in the shader")


# BV-04b (#1325, follow-up #1326): the binding-24 per-HLOD-level record/splat stats SSBO. The
# host allocates, clears and reads back sizeof(HlodLevelRecordStatsGPU) bytes
# (tile_render_debug_stats.cpp); the EMIT pass of tile_binning.glsl adds into the
# `HlodLevelRecordStats` block. Both arrays are bounded by GS_HLOD_LEVEL_STAT_SLOTS, defined once
# per side (host static constexpr, GLSL #define), so the two constants are pinned equal and each
# side's layout is computed with its own constant. The binding number is pinned on both ends.
HLOD_LEVEL_STATS_HOST_NAME = "HlodLevelRecordStatsGPU"
HLOD_LEVEL_STATS_SHADER_MIRRORS: tuple[tuple[Path, str], ...] = (
    (ROOT / "modules" / "gaussian_splatting" / "shaders" / "tile_binning.glsl", "HlodLevelRecordStats"),
)
HLOD_LEVEL_STATS_SLOTS_NAME = "GS_HLOD_LEVEL_STAT_SLOTS"
HLOD_LEVEL_STATS_GLSL_CONSTANTS = (
    ROOT / "modules" / "gaussian_splatting" / "shaders" / "includes" / "gs_instance_layout.glsl"
)
HLOD_LEVEL_STATS_BINDING = 24
HLOD_LEVEL_STATS_HOST_BINDING_CPP = ROOT / "modules" / "gaussian_splatting" / "renderer" / "tile_render_binning.cpp"
HLOD_LEVEL_STATS_HOST_BUFFER_EXPR = "hlod_level_stats_buffer"


def _check_hlod_level_stats_mirror(failures: list[str]) -> None:
    name = HLOD_LEVEL_STATS_SLOTS_NAME
    host_text = HOST_LAYOUT.read_text(encoding="utf-8")
    host_const = re.findall(
        rf"^\s*static\s+constexpr\s+\w+\s+{name}\s*=\s*(\d+)[uU]?\s*;", _blank_comments(host_text), re.MULTILINE
    )
    glsl_text = _blank_comments(HLOD_LEVEL_STATS_GLSL_CONSTANTS.read_text(encoding="utf-8"))
    glsl_const = re.findall(rf"^\s*#\s*define\s+{name}\s+(\d+)[uU]?\s*$", glsl_text, re.MULTILINE)
    if len(host_const) != 1 or len(glsl_const) != 1:
        failures.append(
            f"{name}: expected exactly one host definition in {HOST_LAYOUT.relative_to(ROOT)} (found {len(host_const)}) "
            f"and one GLSL #define in {HLOD_LEVEL_STATS_GLSL_CONSTANTS.relative_to(ROOT)} (found {len(glsl_const)})"
        )
        return
    host_slots, glsl_slots = int(host_const[0]), int(glsl_const[0])
    if host_slots != glsl_slots:
        failures.append(f"{name}: host value {host_slots} != GLSL value {glsl_slots}")

    host_def = _parse_struct_definition(HOST_LAYOUT, HLOD_LEVEL_STATS_HOST_NAME, {name: host_slots})
    host_layout = _layout_struct({HLOD_LEVEL_STATS_HOST_NAME: host_def}, HLOD_LEVEL_STATS_HOST_NAME, "host")
    contract_size = _parse_struct_size_contract(host_text, HLOD_LEVEL_STATS_HOST_NAME)
    if contract_size is None:
        failures.append(
            f"{HOST_LAYOUT.relative_to(ROOT)}: `{HLOD_LEVEL_STATS_HOST_NAME}` has no literal `sizeof` static_assert to anchor the HlodLevelRecordStats mirror"
        )
    elif host_layout.size != contract_size:
        failures.append(
            f"{HOST_LAYOUT.relative_to(ROOT)}: computed {HLOD_LEVEL_STATS_HOST_NAME} size {host_layout.size} != host contract {contract_size}"
        )

    for shader_path, block_name in HLOD_LEVEL_STATS_SHADER_MIRRORS:
        if not shader_path.exists():
            failures.append(f"{block_name}: expected HlodLevelRecordStats shader mirror {shader_path.relative_to(ROOT)} not found")
            continue
        block_def = _parse_buffer_block_definition(shader_path, block_name, {name: glsl_slots})
        block_layout = _layout_struct({block_name: block_def}, block_name, "shader")
        _compare_layouts(host_layout, block_layout, shader_path, block_name, HLOD_LEVEL_STATS_HOST_NAME, failures)
        shader_text = _blank_comments(shader_path.read_text(encoding="utf-8"))
        decls = re.findall(rf"layout\s*\(([^)]*)\)\s*buffer\s+{re.escape(block_name)}\b", shader_text)
        if len(decls) != 1:
            failures.append(f"{shader_path.relative_to(ROOT)}: expected one `buffer {block_name}` declaration, found {len(decls)}")
            continue
        binding_match = _LAYOUT_BINDING_RE.search(decls[0])
        actual = int(binding_match.group(1)) if binding_match else None
        if actual != HLOD_LEVEL_STATS_BINDING:
            failures.append(
                f"{shader_path.relative_to(ROOT)}: {block_name} is at binding {actual}, pinned {HLOD_LEVEL_STATS_BINDING}"
            )

    # Host slot: the one `X.append_id(...hlod_level_stats_buffer)` must follow `X.binding = 24;`
    # after its `RD::Uniform X;` declaration (same walk-back as the IndirectDispatch pins).
    cpp_text = _blank_comments(HLOD_LEVEL_STATS_HOST_BINDING_CPP.read_text(encoding="utf-8"))
    cpp_rel = HLOD_LEVEL_STATS_HOST_BINDING_CPP.relative_to(ROOT)
    sites = list(
        re.finditer(rf"(?P<var>\w+)\s*\.\s*append_id\([^;]*\b{HLOD_LEVEL_STATS_HOST_BUFFER_EXPR}\s*\)", cpp_text)
    )
    if len(sites) != 1:
        failures.append(f"{cpp_rel}: expected one host binding site of {HLOD_LEVEL_STATS_HOST_BUFFER_EXPR}, found {len(sites)}")
        return
    site = sites[0]
    var = site.group("var")
    decls = list(re.finditer(rf"RD::Uniform\s+{re.escape(var)}\s*;", cpp_text[: site.start()]))
    if not decls:
        failures.append(f"{cpp_rel}: `{var}` (binds {HLOD_LEVEL_STATS_HOST_BUFFER_EXPR}) has no `RD::Uniform {var};` declaration")
        return
    window = cpp_text[decls[-1].end() : site.start()]
    assigns = [m for m in _UNIFORM_BINDING_ASSIGN_RE.finditer(window) if m.group("var") == var]
    if not assigns:
        failures.append(f"{cpp_rel}: `{var}` binds {HLOD_LEVEL_STATS_HOST_BUFFER_EXPR} with no `{var}.binding = N;` (defaults to 0)")
    elif int(assigns[-1].group("binding")) != HLOD_LEVEL_STATS_BINDING:
        failures.append(
            f"{cpp_rel}: `{var}` binds {HLOD_LEVEL_STATS_HOST_BUFFER_EXPR} at binding {assigns[-1].group('binding')}, "
            f"pinned {HLOD_LEVEL_STATS_BINDING}"
        )


SH_BINNING_GLSL = ROOT / "modules" / "gaussian_splatting" / "shaders" / "includes" / "gs_sh_binning.glsl"
TILE_BINNING_GLSL = ROOT / "modules" / "gaussian_splatting" / "shaders" / "tile_binning.glsl"
HOST_LAYOUT_CPP = ROOT / "modules" / "gaussian_splatting" / "renderer" / "gaussian_gpu_layout.cpp"


def _sh_one(failures: list[str], pattern: str, text: str, label: str) -> str | None:
    found = re.findall(pattern, text)
    if len(found) != 1:
        failures.append(f"SH SNORM10 contract: expected exactly one {label}, found {len(found)}")
        return None
    return found[0]


def _strip_c_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.DOTALL)
    return re.sub(r"//[^\n]*", "", text)


def _sh_function_body(failures: list[str], text: str, signature: str, label: str) -> str | None:
    """Comment-stripped body of the single function whose signature matches, by brace matching."""
    code = _strip_c_comments(text)
    found = list(re.finditer(signature, code))
    if len(found) != 1:
        failures.append(f"SH SNORM10 contract: expected exactly one {label}, found {len(found)}")
        return None
    start = code.index("{", found[0].end() - 1)
    depth = 0
    for i in range(start, len(code)):
        if code[i] == "{":
            depth += 1
        elif code[i] == "}":
            depth -= 1
            if depth == 0:
                return code[start : i + 1]
    failures.append(f"SH SNORM10 contract: unbalanced braces in {label}")
    return None


def _check_sh_snorm10_constants(failures: list[str], host_h: str, sh_glsl: str) -> None:
    host_id = _sh_one(failures, r"GS_SH_ENCODING_SNORM10_SPLAT_SCALE\s*=\s*(\d+)u\s*;", host_h, "host encoding id")
    glsl_id = _sh_one(failures, r"SH_ENCODING_SNORM10_SPLAT_SCALE\s*=\s*(\d+)u\s*;", sh_glsl, "GLSL encoding id")
    if host_id is not None and glsl_id is not None and host_id != glsl_id:
        failures.append(f"SH SNORM10 contract: encoding id host {host_id} != GLSL {glsl_id}")
    retired_id = _sh_one(failures, r"GS_SH_ENCODING_RGB9E5\s*=\s*(\d+)u\s*;", host_h, "retired RGB9E5 id")
    if host_id is not None and retired_id is not None and host_id == retired_id:
        failures.append("SH SNORM10 contract: new encoding id reuses the retired RGB9E5 id")

    host_max = _sh_one(failures, r"GS_SH_SNORM10_MAX\s*=\s*(\d+)\s*;", host_h, "host SNORM10 max")
    glsl_max = _sh_one(failures, r"SH_SNORM10_MAX\s*=\s*(\d+)\.0\s*;", sh_glsl, "GLSL SNORM10 max")
    if host_max is not None and glsl_max is not None and host_max != glsl_max:
        failures.append(f"SH SNORM10 contract: max host {host_max} != GLSL {glsl_max}")
    if host_max is not None and int(host_max) != 511:
        failures.append(f"SH SNORM10 contract: max {host_max} does not fit a 10-bit two's-complement field (expected 511)")


def _check_sh_snorm10_decoders(failures: list[str], host_h: str, sh_glsl: str) -> None:
    glsl_decoder = _sh_function_body(failures, sh_glsl, r"vec3\s+decode_sh_snorm10\s*\(\s*uint\s+packed\s*,\s*float\s+splat_scale\s*\)\s*\{", "GLSL decode_sh_snorm10(uint, float)")
    if glsl_decoder is not None:
        # bitfieldExtract sign-extends only on a SIGNED int: a `uint word` would silently drop the sign.
        if not re.search(r"\bint\s+word\s*=\s*int\s*\(\s*packed\s*\)\s*;", glsl_decoder):
            failures.append("SH SNORM10 contract: GLSL decoder must extract from a signed `int word = int(packed);`")
        glsl_fields = re.findall(r"bitfieldExtract\(word,\s*(\d+),\s*(\d+)\)", glsl_decoder)
        if glsl_fields != [("0", "10"), ("10", "10"), ("20", "10")]:
            failures.append(f"SH SNORM10 contract: GLSL decoder fields {glsl_fields} != [(0,10),(10,10),(20,10)]")
        if not re.search(r"splat_scale\s*\*\s*\(\s*1\.0\s*/\s*SH_SNORM10_MAX\s*\)", glsl_decoder):
            failures.append("SH SNORM10 contract: GLSL decoder does not scale by splat_scale / SH_SNORM10_MAX")
    host_decoder = _sh_function_body(failures, host_h, r"inline\s+Vector3\s+gs_decode_sh_snorm10\s*\([^)]*\)\s*\{", "host gs_decode_sh_snorm10()")
    if host_decoder is not None:
        host_offsets = re.findall(r"extract\(p_packed,\s*(\d+)u\)", host_decoder)
        if host_offsets != ["0", "10", "20"]:
            failures.append(f"SH SNORM10 contract: host decoder mirror offsets {host_offsets} != [0,10,20]")
        for token, label in (("0x3FFu", "10-bit mask"), ("0x200", "sign bit"), ("0x400", "sign extension")):
            if token not in host_decoder:
                failures.append(f"SH SNORM10 contract: host decoder mirror lacks the {label} `{token}`")


def _check_sh_snorm10_encoder_and_scale_lane(failures: list[str], host_cpp: str, sh_glsl: str) -> None:
    host_encoder = _sh_function_body(failures, host_cpp, r"static\s+float\s+encode_sh_snorm10\s*\([^)]*\)\s*\{", "host encode_sh_snorm10()")
    if host_encoder is not None:
        host_enc_shifts = re.findall(r"quantize\(c\.([xyz])\)(?:\s*<<\s*(\d+)u)?", host_encoder)
        if host_enc_shifts != [("x", ""), ("y", "10"), ("z", "20")]:
            failures.append(f"SH SNORM10 contract: host encoder channel shifts {host_enc_shifts} != x:0 y:10 z:20")
        if not re.search(r"CLAMP\(\s*q\s*,\s*-GS_SH_SNORM10_MAX\s*,\s*GS_SH_SNORM10_MAX\s*\)", host_encoder):
            failures.append("SH SNORM10 contract: host encoder must clamp to [-GS_SH_SNORM10_MAX, GS_SH_SNORM10_MAX] (signed)")

    # The per-splat scale travels in the w lane of the DC vec4 on both layouts, and the GLSL reads it there.
    host_code = _strip_c_comments(host_cpp)
    for pattern, label in ((r"dst\.sh\.dc\[3\]\s*=\s*encode_sh_snorm10\(", "unquantized packer writes the scale to sh.dc[3]"),
                           (r"dst\.sh_dc\[3\]\s*=\s*encode_sh_snorm10\(", "quantized packer writes the scale to sh_dc[3]")):
        if len(re.findall(pattern, host_code)) != 1:
            failures.append(f"SH SNORM10 contract: expected exactly one site where the {label}")
    evaluator = _sh_function_body(failures, sh_glsl, r"vec3\s+evaluate_sh_with_bands\s*\([^)]*\)\s*\{", "GLSL evaluate_sh_with_bands()")
    if evaluator is not None and not re.search(r"\bfloat\s+splat_scale\s*=\s*g\.sh_dc\.w\s*;", evaluator):
        failures.append("SH SNORM10 contract: evaluate_sh_with_bands must read the per-splat scale from g.sh_dc.w")
    if "GS_SH_ENCODING_RGB9E5" in host_code or "encode_rgb9e5" in host_code:
        failures.append(f"{HOST_LAYOUT_CPP.relative_to(ROOT)}: still emits the retired RGB9E5 SH encoding")


def _check_sh_snorm10_binning(failures: list[str], binning: str, sh_glsl: str) -> None:
    binning_code = _strip_c_comments(binning)
    metadata_fn = _sh_function_body(failures, binning, r"uint\s+gs_build_quantized_sh_metadata\s*\([^)]*\)\s*\{", "GLSL gs_build_quantized_sh_metadata()")
    if metadata_fn is not None and not re.search(r"SH_ENCODING_SNORM10_SPLAT_SCALE\s*<<\s*24u", metadata_fn):
        failures.append(f"{TILE_BINNING_GLSL.relative_to(ROOT)}: quantized SH metadata does not use SH_ENCODING_SNORM10_SPLAT_SCALE")
    if re.search(r"\bSH_ENCODING_RGB9E5\b", binning_code) or re.search(r"\bSH_ENCODING_RGB9E5\b", _strip_c_comments(sh_glsl)):
        failures.append("SH SNORM10 contract: binning shaders still reference the retired SH_ENCODING_RGB9E5")
    # The SH view direction (#1063, camera -> splat) is deliberately NOT pinned here: it is a
    # property of the rendered result, asserted against the reference formula by the
    # RouteSHSceneTree GPU case in test_sh_encoding.h. A source-spelling pin would reject
    # equivalent refactors without adding coverage.


def _check_sh_snorm10_contract(failures: list[str]) -> None:
    """#1054: pin the signed SH word format (docs/architecture/adr-splat-colour-encoding.md,
    option E) between the host encoder/decoder mirror and the GLSL decoder. Fails closed: a
    pattern that cannot be found is a failure, not a skip."""
    host_h = HOST_LAYOUT.read_text(encoding="utf-8")
    host_cpp = HOST_LAYOUT_CPP.read_text(encoding="utf-8")
    sh_glsl = SH_BINNING_GLSL.read_text(encoding="utf-8")
    binning = TILE_BINNING_GLSL.read_text(encoding="utf-8")
    _check_sh_snorm10_constants(failures, host_h, sh_glsl)
    _check_sh_snorm10_decoders(failures, host_h, sh_glsl)
    _check_sh_snorm10_encoder_and_scale_lane(failures, host_cpp, sh_glsl)
    _check_sh_snorm10_binning(failures, binning, sh_glsl)


# Push-constant ABI: each host struct is mirrored by a GLSL `layout(push_constant, std430)`
# block whose block name differs from the host struct name (like OverflowStats' buffer blocks).
# The host writes the struct verbatim via *_set_push_constant, so a silent field drift here is
# GPU-parameter corruption. Only all-scalar blocks are listed: their natural C++ layout equals
# std430 byte-for-byte, so the existing std430 engine validates them exactly. Push-constant
# blocks that pack a `vecN` over a host `float[N]` (viewport_blit BlitParams / ivec2,
# gs_shadow_blit / vec4) are deferred: the host uses a scalar array with 4-byte alignment while
# std430 gives the vecN 8/16-byte alignment, so the std430 block rounds its trailing size up past
# the host struct's sizeof -- comparing them needs host-side std430-alignment emulation this
# engine deliberately avoids. Those blocks also live as function-local structs without a sizeof
# static_assert to anchor. (painterly_composite's CompositePush was checked here from #986 until
# PR-11b-2 deleted the shader and its host mirror with the screen-space painterly pass.) Each spec is
# (host_header, host_struct_name, ((shader_path, block_name), ...)).
PUSH_CONSTANT_MIRRORS: tuple[tuple[Path, str, tuple[tuple[Path, str], ...]], ...] = (
    (
        TILE_RENDER_STAGES_H,
        "ResolvePushConstants",
        ((ROOT / "modules" / "gaussian_splatting" / "shaders" / "tile_resolve.glsl", "ResolveParams"),),
    ),
    (
        TILE_PREFIX_SCAN_UTILS_H,
        "TilePrefixPass2ControlLayout",
        ((ROOT / "modules" / "gaussian_splatting" / "shaders" / "tile_prefix_scan.glsl", "PrefixPass2Control"),),
    ),
    (
        # #1544: total-order pass (tile_prefix_scan.glsl pass 4).
        ROOT / "modules" / "gaussian_splatting" / "renderer" / "tile_order_contract.h",
        "TileOrderControlGPU",
        ((ROOT / "modules" / "gaussian_splatting" / "shaders" / "tile_prefix_scan.glsl", "OrderControl"),),
    ),
    (
        # #1544 (A2b-1): depth-sort order audit.
        ROOT / "modules" / "gaussian_splatting" / "renderer" / "sort_order_contract.h",
        "DepthSortOrderControlGPU",
        ((ROOT / "modules" / "gaussian_splatting" / "compute" / "depth_sort_order_audit.glsl", "AuditControl"),),
    ),
    (
        # #1859: the splat depth for Godot's transparent pass.
        ROOT / "modules" / "gaussian_splatting" / "renderer" / "splat_scene_depth_pass.h",
        "GsSplatSceneDepthPush",
        ((ROOT / "modules" / "gaussian_splatting" / "shaders" / "gs_splat_scene_depth.glsl", "SplatSceneDepthParams"),),
    ),
)

# SPIR-V push-constant block alignment. SPIRV-Reflect sizes a block as
# `last_member.offset + RoundUp(last_member.offset + last_member.size, 16) - last_member.offset`
# (thirdparty/spirv-reflect/spirv_reflect.c:2785-2803, SPIRV_DATA_ALIGNMENT = 16), i.e. the block
# size is always rounded UP to a multiple of 16. Godot adopts that reflected value as the
# pipeline's required push-constant size (servers/rendering/rendering_device_commons.cpp:1292)
# and then rejects any draw/dispatch that does not supply EXACTLY that many bytes
# (servers/rendering/rendering_device.cpp:4745 and :5265). A host struct whose sizeof is not a
# multiple of 16 therefore rejects EVERY draw at runtime, with no compile-time or link-time
# signal -- that is #986 blocker B, which this guard's field-by-field comparison could not see
# because its own std430 engine rounds to the block's max member alignment (8 for a vec2), not
# to 16. Enforce the rule directly.
#
# KNOWN GAP: this runs only for the structs in PUSH_CONSTANT_MIRRORS above. The deferred
# blocks (viewport_blit's ViewportBlitPushConstant, gs_shadow_blit's) are NOT covered, even
# though the rule needs nothing but their computed sizeof. They are function-local structs
# declared as `struct NAME { ... } params = {};`, which _parse_struct_definition cannot parse
# (its `struct NAME {...};` pattern runs past the closing brace) and which carry no sizeof
# static_assert to anchor against. Covering them needs parser work, not a list entry --
# tracked separately rather than half-done here.
PUSH_CONSTANT_BLOCK_ALIGNMENT = 16


def _parse_push_constant_size_contract(text: str, struct_name: str) -> int | None:
    """Resolve a host push-constant struct's `sizeof` static_assert to a byte count, accepting
    both the literal `sizeof(NAME) == 48` form and the `sizeof(NAME) == sizeof(uint32_t) * 4`
    form these ABI structs use (e.g. TilePrefixPass2ControlLayout). Returns None if neither
    form is present, so the checker fails closed on a missing anchor."""
    literal = re.search(rf"static_assert\(sizeof\({re.escape(struct_name)}\)\s*==\s*(\d+)\b", text)
    if literal:
        return int(literal.group(1))
    uint_multiple = re.search(
        rf"static_assert\(sizeof\({re.escape(struct_name)}\)\s*==\s*sizeof\(uint32_t\)\s*\*\s*(\d+)\b",
        text,
    )
    if uint_multiple:
        return 4 * int(uint_multiple.group(1))
    return None


def _check_push_constant_mirror(
    host_header: Path, host_name: str, shader_mirrors: tuple[tuple[Path, str], ...], failures: list[str]
) -> None:
    """Validate a host push-constant struct against its GLSL `push_constant` block mirror(s),
    following the OverflowStats buffer-block pattern: (a) host self-consistency -- the computed
    std430 layout must match the struct's own sizeof/offsetof static_asserts, keeping the
    contracts the single source of truth -- and (b) field-by-field parity (names, std430
    signatures, offsets, size) against every declared GLSL block."""
    host_text = host_header.read_text(encoding="utf-8")
    host_def = _parse_struct_definition(host_header, host_name)
    host_layout = _layout_struct({host_name: host_def}, host_name, "host")

    contract_size = _parse_push_constant_size_contract(host_text, host_name)
    if contract_size is None:
        failures.append(
            f"{host_header.relative_to(ROOT)}: `{host_name}` is in PUSH_CONSTANT_MIRRORS but has no `sizeof` static_assert to anchor"
        )
    elif host_layout.size != contract_size:
        failures.append(
            f"{host_header.relative_to(ROOT)}: computed {host_name} size {host_layout.size} != host contract {contract_size}"
        )
    for field_name, expected_offset in _parse_struct_offset_contracts(host_text, host_name).items():
        actual_offset = host_layout.offsets.get(field_name)
        if actual_offset != expected_offset:
            failures.append(
                f"{host_header.relative_to(ROOT)}: {host_name}.{field_name} computed offset {actual_offset} != host contract {expected_offset}"
            )

    # SPIR-V block alignment (see PUSH_CONSTANT_BLOCK_ALIGNMENT). Checked on the computed
    # layout, not on the static_assert, so a struct that silently drifts off the 16-byte
    # multiple fails here even if its sizeof contract was updated to match.
    if host_layout.size % PUSH_CONSTANT_BLOCK_ALIGNMENT != 0:
        failures.append(
            f"{host_header.relative_to(ROOT)}: {host_name} is {host_layout.size} bytes, not a multiple of "
            f"{PUSH_CONSTANT_BLOCK_ALIGNMENT}. SPIRV-Reflect rounds the shader push-constant block up to "
            f"{PUSH_CONSTANT_BLOCK_ALIGNMENT}, and RenderingDevice requires the host to supply exactly the "
            f"reflected size, so every draw/dispatch using this struct would be rejected at runtime (#986). "
            f"Pad the struct and its GLSL mirror to "
            f"{_round_up(host_layout.size, PUSH_CONSTANT_BLOCK_ALIGNMENT)} bytes."
        )

    for shader_path, block_name in shader_mirrors:
        if not shader_path.exists():
            failures.append(
                f"{block_name}: expected push-constant shader mirror {shader_path.relative_to(ROOT)} not found"
            )
            continue
        block_def = _parse_push_constant_block_definition(shader_path, block_name)
        block_layout = _layout_struct({block_name: block_def}, block_name, "shader")
        _compare_layouts(host_layout, block_layout, shader_path, block_name, host_name, failures)


def _std140_member_layout(type_name: str, count: int | None) -> tuple[int, int]:
    """Return (alignment, total_size) in bytes for one std140 uniform-block member."""
    if type_name not in _STD140_TYPES:
        raise RuntimeError(f"Unsupported std140 uniform member type `{type_name}`")
    base_align, base_size = _STD140_TYPES[type_name]
    if count is None:
        return base_align, base_size
    # std140 arrays: element alignment and stride round up to 16 bytes (vec4 rule),
    # so vec4[N] has stride 16 and mat4[N] has stride 64.
    stride = _round_up(base_size, 16)
    align = _round_up(base_align, 16)
    return align, stride * count


@dataclass(frozen=True)
class _UboMember:
    name: str
    type_name: str
    offset: int
    array_len: int  # resolved GLSL array length (1 when the member is not an array)


@dataclass(frozen=True)
class _HostFieldType:
    base_type: str
    array_dims: tuple[str, ...]  # raw dimension tokens, e.g. ("GS_MAX_SPHERE_EFFECTORS", "4")


def _parse_host_struct_field_types(host_text: str, struct_name: str) -> dict[str, _HostFieldType]:
    """Return {field_name: _HostFieldType(base_type, array_dims)} for a struct, tolerating
    1D/2D array suffixes. Full layout is deliberately NOT computed (that needs the
    mat/std140-stride parsing we avoid); only the base scalar type token and the raw array
    dimensions are captured, which is enough for the scalar-KIND and total-WIDTH checks."""
    match = _struct_pattern(struct_name).search(host_text)
    if not match:
        raise RuntimeError(f"Could not find `struct {struct_name}` to read field types")
    types: dict[str, _HostFieldType] = {}
    for raw_line in match.group("body").splitlines():
        line = raw_line.split("//", 1)[0].strip()
        if not line or line.startswith(("static_assert", "static ", "using ", "typedef ", "friend ", "#")):
            continue
        if "(" in line:  # skip method declarations
            continue
        field_match = _HOST_FIELD_TYPE_RE.match(line)
        if field_match:
            dims = tuple(_HOST_ARRAY_DIM_RE.findall(field_match.group("dims")))
            types[field_match.group("name")] = _HostFieldType(field_match.group("type"), dims)
    return types


def _host_field_scalar_width(field: _HostFieldType, host_constants: dict[str, int]) -> int | None:
    """Total scalar-component count of a host field = base components x product(array dims),
    or None if the base type is unknown or a dimension token cannot be resolved."""
    base = _HOST_BASE_COMPONENTS.get(field.base_type)
    if base is None:
        return None
    width = base
    for dim in field.array_dims:
        if dim.isdigit():
            width *= int(dim)
        elif dim in host_constants:
            width *= host_constants[dim]
        else:
            return None
    return width


def _walk_std140_members(
    body: str, defines: dict[str, int], glsl_rel: Path, failures: list[str]
) -> tuple[tuple[_UboMember, ...], int] | None:
    """Walk a std140 uniform-block body, returning (members, end_offset). Each member
    records its resolved std140 offset. Returns None (after appending a failure) if a
    line, array bound, or type cannot be parsed."""
    members: list[_UboMember] = []
    offset = 0
    for raw_line in body.splitlines():
        line = raw_line.split("//", 1)[0].strip()
        if not line or line.startswith("#"):
            continue
        field_match = _UBO_FIELD_RE.match(line)
        if not field_match:
            failures.append(f"{glsl_rel}: unsupported RenderParams member syntax: {raw_line.strip()}")
            return None
        type_name = field_match.group("type")
        name = field_match.group("name")
        count_token = field_match.group("count")
        if count_token is None:
            count = None
        elif count_token.isdigit():
            count = int(count_token)
        elif count_token in defines:
            count = defines[count_token]
        else:
            failures.append(f"{glsl_rel}: unresolved RenderParams array bound `{count_token}` for member `{name}`")
            return None
        try:
            alignment, size = _std140_member_layout(type_name, count)
        except RuntimeError as exc:
            failures.append(f"{glsl_rel}: {exc}")
            return None
        offset = _round_up(offset, alignment)
        members.append(_UboMember(name, type_name, offset, count if count is not None else 1))
        offset += size
    return tuple(members), offset


def _check_ubo_member(
    member: _UboMember,
    host_offsets: dict[str, int],
    host_types: dict[str, _HostFieldType],
    host_constants: dict[str, int],
    glsl_rel: Path,
    host_rel: Path,
    failures: list[str],
) -> None:
    """Assert one non-pad UBO member matches the C++ contract in std140 OFFSET, scalar KIND
    (float/uint/int), and total scalar WIDTH. The kind check catches same-size type drift
    the offset check cannot see (GLSL `uint`->`float`, `uvec4`->`vec4`); the width check
    catches same-kind shape drift the offset+kind checks cannot see (GLSL `vec4`->`float`
    padded back to the same offsets/size)."""
    expected_offset = host_offsets.get(member.name)
    if expected_offset is None:
        failures.append(
            f"{glsl_rel}: RenderParams member `{member.name}` has no matching offsetof(TileRenderParamsGPU, {member.name}) contract in {host_rel}"
        )
    elif member.offset != expected_offset:
        failures.append(
            f"{glsl_rel}: RenderParams.{member.name} std140 offset {member.offset} != TileRenderParamsGPU contract {expected_offset}"
        )

    glsl_kind = _GLSL_SCALAR_KIND.get(member.type_name)
    if glsl_kind is None:
        failures.append(
            f"{glsl_rel}: RenderParams.{member.name} GLSL type `{member.type_name}` has no known scalar kind; cannot verify against TileRenderParamsGPU"
        )
        return
    host_field = host_types.get(member.name)
    if host_field is None:
        # Fail closed: a member checked for offset must have a parseable C++ field type.
        failures.append(
            f"{glsl_rel}: RenderParams member `{member.name}` has no parseable C++ field in TileRenderParamsGPU ({host_rel}); cannot verify scalar kind/width"
        )
        return

    host_kind = _HOST_SCALAR_KIND.get(host_field.base_type)
    if host_kind is None:
        failures.append(
            f"{host_rel}: TileRenderParamsGPU.{member.name} C++ type `{host_field.base_type}` has no known scalar kind; cannot verify RenderParams.{member.name}"
        )
    elif glsl_kind != host_kind:
        failures.append(
            f"{glsl_rel}: RenderParams.{member.name} scalar kind `{glsl_kind}` (`{member.type_name}`) != TileRenderParamsGPU.{member.name} `{host_kind}` (`{host_field.base_type}`)"
        )

    # Scalar BYTE WIDTH: GLSL std140 UBO scalar components are always 4 bytes, so the host
    # per-component byte width must be 4. Catches a narrowed host field (uint32_t ->
    # uint16_t + pad) that keeps offsets/size/kind/component-count but is a 32-vs-16-bit
    # ABI drift. Fails closed if the host base token has no known byte width.
    host_bytes = _HOST_SCALAR_BYTES.get(host_field.base_type)
    if host_bytes is None:
        failures.append(
            f"{host_rel}: TileRenderParamsGPU.{member.name} C++ type `{host_field.base_type}` has no known scalar byte width; cannot verify RenderParams.{member.name}"
        )
    elif host_bytes != _GLSL_STD140_SCALAR_BYTES:
        failures.append(
            f"{glsl_rel}: RenderParams.{member.name} host scalar byte width {host_bytes} (`{host_field.base_type}`) != std140 GLSL scalar byte width {_GLSL_STD140_SCALAR_BYTES}"
        )

    # Total scalar WIDTH: GLSL base components x array length vs C++ base components x
    # product(array dims). Comparing totals makes `float x[N][4]` <-> `vec4 x[N]` (16==16)
    # and `float m[16]` <-> `mat4 m` (16==16) match while still catching a same-kind shrink.
    glsl_width = _GLSL_BASE_COMPONENTS.get(member.type_name)
    if glsl_width is None:
        failures.append(
            f"{glsl_rel}: RenderParams.{member.name} GLSL type `{member.type_name}` has no known component width; cannot verify against TileRenderParamsGPU"
        )
        return
    glsl_width *= member.array_len
    host_width = _host_field_scalar_width(host_field, host_constants)
    if host_width is None:
        failures.append(
            f"{host_rel}: TileRenderParamsGPU.{member.name} C++ field `{host_field.base_type}{''.join(f'[{d}]' for d in host_field.array_dims)}` width is unresolvable; cannot verify RenderParams.{member.name}"
        )
    elif glsl_width != host_width:
        failures.append(
            f"{glsl_rel}: RenderParams.{member.name} scalar width {glsl_width} (`{member.type_name}` x{member.array_len}) != TileRenderParamsGPU.{member.name} width {host_width}"
        )


def _check_render_params_version(
    host_text: str, defines: dict[str, int], glsl_rel: Path, host_rel: Path, failures: list[str]
) -> None:
    host_version_match = _RENDER_PARAMS_VERSION_HOST_RE.search(host_text)
    host_version = int(host_version_match.group(1)) if host_version_match else None
    glsl_version = defines.get("GS_RENDER_PARAMS_LAYOUT_VERSION")
    if host_version is None:
        failures.append(f"{host_rel}: missing `GS_RENDER_PARAMS_LAYOUT_VERSION` constant to anchor RenderParams")
    elif glsl_version is None:
        failures.append(f"{glsl_rel}: missing `#define GS_RENDER_PARAMS_LAYOUT_VERSION` to anchor RenderParams")
    elif host_version != glsl_version:
        failures.append(
            f"GS_RENDER_PARAMS_LAYOUT_VERSION mismatch: host {host_version} ({host_rel}) != shader {glsl_version} ({glsl_rel})"
        )


def _check_render_params_reverse_coverage(
    members: tuple[_UboMember, ...],
    host_offsets: dict[str, int],
    glsl_rel: Path,
    host_rel: Path,
    failures: list[str],
) -> None:
    """Reverse (C++ -> GLSL) coverage: every non-`_pad*` `offsetof(TileRenderParamsGPU, ...)`
    contract field must have a matching non-`_pad*` GLSL member. The forward loop iterates
    GLSL members, so a host padding slot promoted to a real field (its offsetof assert
    updated) while the GLSL block still declares that slot as `_pad*` would otherwise go
    unnoticed -- the forward loop skips the GLSL pad and never sees the new host field. With
    this the check is bidirectional by name. `_pad*` names are excluded on BOTH sides (host
    `_pad_before_camera` vs GLSL `_pad0`/`_pad1` legitimately differ in name/count)."""
    glsl_nonpad = {member.name for member in members if not member.name.startswith("_pad")}
    for host_name in sorted(host_offsets):
        if host_name.startswith("_pad"):
            continue
        if host_name not in glsl_nonpad:
            failures.append(
                f"{host_rel}: TileRenderParamsGPU.{host_name} has an offsetof contract but no matching non-pad RenderParams member in {glsl_rel} (host field added / stale GLSL pad?)"
            )


def _check_render_params_ubo(host_text: str, failures: list[str]) -> None:
    """Validate the RenderParams std140 uniform block against TileRenderParamsGPU.

    RenderParams is a `uniform` block (not a `struct`) with mat4 and vec4[const]
    members, so the std430 struct machinery above cannot handle it. For every non-`_pad*`
    member this asserts (1) the std140 offset lands on the C++
    `offsetof(TileRenderParamsGPU, <same name>)` contract, (2) the member's scalar KIND
    (float/uint/int) matches the C++ field's scalar kind -- so a same-size type drift the
    offset check cannot see (GLSL `uint`->`float`, `uvec4`->`vec4`) is still caught, (3) the
    host per-component scalar BYTE WIDTH is 4 (GLSL std140 scalars are always 4 bytes) -- so
    a narrowed host field (uint32_t -> uint16_t + pad) that keeps offsets/size/kind is still
    caught, and (4) the member's total scalar component WIDTH matches the C++ field -- so a
    same-kind shape drift the offset+kind checks cannot see (GLSL `vec4`->`float` padded
    back to the same offsets/size) is still caught. Scalar kind + byte width + component
    count together fully pin any std140 UBO member type. It then adds (5) reverse coverage --
    every non-pad C++ offsetof-contract field must have a non-pad GLSL member -- so the
    mapping is bidirectional by name. It also asserts the block size matches the C++ `sizeof`
    contract and the two GS_RENDER_PARAMS_LAYOUT_VERSION numbers agree. Padding members are
    skipped on both sides: they carry different names/counts across the two files (host
    `_pad_before_camera[2]` vs GLSL `_pad0`/`_pad1`) but occupy equal space.
    """
    glsl_text = RENDER_PARAMS_GLSL.read_text(encoding="utf-8")
    glsl_rel = RENDER_PARAMS_GLSL.relative_to(ROOT)
    host_rel = HOST_LAYOUT.relative_to(ROOT)

    defines = {m.group("name"): int(m.group("value")) for m in _GLSL_DEFINE_RE.finditer(glsl_text)}

    block_match = _UBO_BLOCK_RE.search(glsl_text)
    if not block_match:
        failures.append(f"{glsl_rel}: could not find `uniform RenderParams {{ ... }} params;` block")
        return

    host_offsets = _parse_struct_offset_contracts(host_text, "TileRenderParamsGPU")
    host_size = _parse_struct_size_contract(host_text, "TileRenderParamsGPU")
    host_types = _parse_host_struct_field_types(host_text, "TileRenderParamsGPU")
    host_constants = {m.group("name"): int(m.group("value")) for m in _HOST_CONST_RE.finditer(host_text)}
    if host_size is None:
        failures.append(f"{host_rel}: missing `sizeof(TileRenderParamsGPU)` static_assert to anchor RenderParams")
        return
    if not host_offsets:
        failures.append(f"{host_rel}: no `offsetof(TileRenderParamsGPU, ...)` contracts found to anchor RenderParams")
        return
    if not host_types:
        failures.append(f"{host_rel}: no parseable TileRenderParamsGPU field types to anchor RenderParams scalar kinds")
        return

    walked = _walk_std140_members(block_match.group("body"), defines, glsl_rel, failures)
    if walked is None:
        return
    members, end_offset = walked

    for member in members:
        if member.name.startswith("_pad"):
            continue
        _check_ubo_member(member, host_offsets, host_types, host_constants, glsl_rel, host_rel, failures)

    _check_render_params_reverse_coverage(members, host_offsets, glsl_rel, host_rel, failures)

    block_size = _round_up(end_offset, 16)
    if block_size != host_size:
        failures.append(
            f"{glsl_rel}: RenderParams std140 block size {block_size} != TileRenderParamsGPU contract {host_size}"
        )

    _check_render_params_version(host_text, defines, glsl_rel, host_rel, failures)


def _check_hlod_cut_semantic_coverage(failures: list[str]) -> int:
    """Pin the oracle's field coverage, not C++ execution or padding contents.

    Deliberately accept only plain member declarations and a return conjunction of
    whole-member bit comparisons/equalities. New syntax must fail for inspection,
    rather than allowing a mention, a comment or an OR branch to count as coverage.
    The column-zero terminator distinguishes the struct end from `sh_1[3] = {};`.
    """
    declaration = re.search(
        r"\bstruct\s+Gaussian\s*\{(.*?)^\};",
        _strip_c_comments(GAUSSIAN_DATA_H.read_text(encoding="utf-8")),
        re.DOTALL | re.MULTILINE,
    )
    if declaration is None:
        failures.append("HLOD cut oracle: missing Gaussian declaration")
        return 0
    fields: dict[str, RawField] = {}
    for statement in declaration.group(1).split(";"):
        if not statement.strip():
            continue
        match = _FIELD_RE.fullmatch(statement.strip() + ";")
        # _FIELD_RE alone also swallows `= 0, another_member = 0`. Allow commas
        # only inside one complete flat braced initializer, as used by _padding2.
        initializer = statement.partition("=")[2].strip()
        if (
            match is None
            or (match.group("count") is not None and not match.group("count").isdigit())
            or (initializer and not re.fullmatch(r"[^,{}]+|\{[^{}]*\}", initializer))
        ):
            failures.append(f"HLOD cut oracle: unsupported Gaussian declaration: {statement.strip()}")
            return 0
        field = RawField(match.group("type"), match.group("name"), int(match.group("count")) if match.group("count") else None)
        if field.name in fields:
            failures.append(f"HLOD cut oracle: duplicate Gaussian member {field.name}")
            return 0
        fields[field.name] = field

    # Explicit policy, not a prefix exemption: alignment before brush_axes and
    # tail storage to reach 144 bytes. Changed type/extent requires inspection too.
    padding = (RawField("float", "_padding2", 2),)
    for field in padding:
        if fields.get(field.name) != field:
            failures.append(f"HLOD cut oracle: exact padding declaration changed: {field.name}")
    semantic = set(fields) - {field.name for field in padding}
    if not semantic:
        failures.append("HLOD cut oracle: no semantic Gaussian members found")
        return 0

    comparator = re.search(
        r"\binline\s+bool\s+hlod_cut_semantics\s*\(\s*const\s+Gaussian\s*&\s*p_a\s*,"
        r"\s*const\s+Gaussian\s*&\s*p_b\s*\)\s*\{\s*return\s+([^{};]+);\s*\}",
        _strip_c_comments(HLOD_TEST_H.read_text(encoding="utf-8")),
    )
    if comparator is None:
        failures.append("HLOD cut oracle: missing or unsupported hlod_cut_semantics return conjunction")
        return 0
    compared: set[str] = set()
    for term in comparator.group(1).split("&&"):
        match = re.fullmatch(r"hlod_cut_bits\(\s*p_a\.(\w+)\s*,\s*p_b\.\1\s*\)", term.strip())
        if match is None:
            match = re.fullmatch(r"p_a\.(\w+)\s*==\s*p_b\.\1", term.strip())
        if match is None:
            failures.append(f"HLOD cut oracle: unsupported comparison: {term.strip()}")
            return 0
        compared.add(match.group(1))
    for name in sorted(semantic - compared):
        failures.append(f"HLOD cut oracle: Gaussian.{name} is not compared by hlod_cut_semantics")
    for name in sorted(compared - semantic):
        failures.append(f"HLOD cut oracle: hlod_cut_semantics compares undeclared or padding member {name}")
    return len(semantic & compared)


def main() -> int:
    host_offsets, host_size = _parse_host_contracts(HOST_LAYOUT)
    packed_host_structs = {
        "PackedGaussian": _parse_struct_definition(HOST_LAYOUT, "PackedGaussian"),
        "PackedSphericalHarmonics": _parse_struct_definition(HOST_LAYOUT, "PackedSphericalHarmonics"),
    }
    packed_host_layout = _layout_struct(packed_host_structs, "PackedGaussian", "host")
    quantized_host_structs = {
        "PackedGaussianQuantized": _parse_struct_definition(HOST_LAYOUT, "PackedGaussianQuantized"),
    }
    quantized_host_layout = _layout_struct(quantized_host_structs, "PackedGaussianQuantized", "host")
    quantized_host_size = _parse_host_size_contract(HOST_LAYOUT, "PackedGaussianQuantized")

    failures: list[str] = []
    if packed_host_layout.size != host_size:
        failures.append(
            f"{HOST_LAYOUT.relative_to(ROOT)}: computed PackedGaussian size {packed_host_layout.size} != host contract {host_size}"
        )
    for contract_name, expected_offset in host_offsets.items():
        actual_name = "sh_dc" if contract_name == "sh" else contract_name
        actual_offset = packed_host_layout.offsets.get(actual_name)
        if actual_offset != expected_offset:
            failures.append(
                f"{HOST_LAYOUT.relative_to(ROOT)}: host field `{contract_name}` offset {actual_offset} != contract {expected_offset}"
            )
    if quantized_host_layout.size != quantized_host_size:
        failures.append(
            f"{HOST_LAYOUT.relative_to(ROOT)}: computed PackedGaussianQuantized size {quantized_host_layout.size} != host contract {quantized_host_size}"
        )

    quantized_expected_layout = _build_quantized_expected_layout(quantized_host_structs)

    for shader_path, struct_name in _discover_shader_struct_sources():
        shader_structs = {struct_name: _parse_struct_definition(shader_path, struct_name)}
        shader_layout = _layout_struct(shader_structs, struct_name, "shader")
        if struct_name in ("PackedGaussian", "Gaussian"):
            expected_layout = packed_host_layout
            expected_label = "PackedGaussian"
        elif struct_name == "GaussianQuantized":
            expected_layout = quantized_expected_layout
            expected_label = "PackedGaussianQuantized"
        else:
            raise RuntimeError(f"Unexpected discovered struct `{struct_name}`")
        _compare_layouts(expected_layout, shader_layout, shader_path, struct_name, expected_label, failures)

    host_text = HOST_LAYOUT.read_text(encoding="utf-8")
    for host_header, host_name, shader_name in EXTRA_MIRROR_STRUCTS:
        _check_extra_mirror_struct(host_header, host_name, shader_name, failures)

    _check_overflow_stats_mirror(failures)
    _check_debug_counters_mirror(failures)
    _check_large_splat_list_mirror(failures)
    _check_hlod_level_stats_mirror(failures)
    _check_sh_snorm10_contract(failures)

    indirect_dispatch_coverage = _check_indirect_dispatch_abi(failures)

    for host_header, host_name, shader_mirrors in PUSH_CONSTANT_MIRRORS:
        _check_push_constant_mirror(host_header, host_name, shader_mirrors, failures)

    _check_render_params_ubo(host_text, failures)
    hlod_semantic_count = _check_hlod_cut_semantic_coverage(failures)

    if failures:
        for failure in failures:
            print(f"[gaussian-layout-check] FAIL {failure}")
        return 1

    print("[gaussian-layout-check] PASSED")
    print("[gaussian-layout-check] PackedGaussian and PackedGaussianQuantized host/mirror field signatures, offsets, and size are aligned.")
    print(
        "[gaussian-layout-check] Instancing/asset/chunk/quantization mirror structs are aligned: "
        + ", ".join(host_name for _, host_name, _ in EXTRA_MIRROR_STRUCTS)
        + "."
    )
    print(
        "[gaussian-layout-check] OverflowStats binding-3 SSBO matches host TileOverflowStatsSnapshot across "
        + ", ".join(path.name for path, _ in OVERFLOW_STATS_SHADER_MIRRORS)
        + "."
    )
    print("[gaussian-layout-check] DebugCounters binding-6 SSBO matches host TileDebugCounterSnapshot (tile_binning.glsl).")
    print("[gaussian-layout-check] LargeSplatList binding-29 head, entry size and bit split match the host (tile_binning.glsl).")
    print("[gaussian-layout-check] HlodLevelRecordStats binding-24 SSBO matches host HlodLevelRecordStatsGPU (tile_binning.glsl; GS_HLOD_LEVEL_STAT_SLOTS host == GLSL; host slot pinned).")
    print("[gaussian-layout-check] SH SNORM10 word format (id, max, field offsets, signed extraction, encoder shifts and clamp, scale lane sh_dc.w) matches between host and GLSL; RGB9E5 is not emitted.")
    # Counts come from what _check_indirect_dispatch_abi actually examined, not from the pin
    # lists, so the line cannot claim coverage for a check that did not run
    # (tests/ci/test_check_gaussian_layout_sync.py asserts both).
    print(
        "[gaussian-layout-check] IndirectDispatchLayout is pinned across "
        f"{indirect_dispatch_coverage['glsl_declarations']} GLSL declaration(s) "
        + ", ".join(f"{path.name}:{block}@set{s}/binding{b}" for path, block, s, b in INDIRECT_DISPATCH_SHADER_MIRRORS)
        + f", {indirect_dispatch_coverage['host_binding_sites']} host append_id binding site(s), "
        + f"{indirect_dispatch_coverage['host_ctor_binding_sites']} host constructor binding site(s), and "
        + f"{indirect_dispatch_coverage['host_struct_mirrors']} host struct mirror(s) "
        + ", ".join(f"{path.name}:{name}" for path, name in INDIRECT_DISPATCH_HOST_STRUCT_MIRRORS)
        + "."
    )
    print(
        "[gaussian-layout-check] Push-constant std430 blocks match their host structs: "
        + ", ".join(
            f"{host_name}->{'/'.join(block_name for _, block_name in shader_mirrors)}"
            for _, host_name, shader_mirrors in PUSH_CONSTANT_MIRRORS
        )
        + "."
    )
    print("[gaussian-layout-check] RenderParams std140 uniform block matches TileRenderParamsGPU (bidirectional): offsets, scalar kinds, byte widths, component widths, reverse coverage, size, and layout version.")
    print(f"[gaussian-layout-check] HLOD cut oracle compares all {hlod_semantic_count} semantic Gaussian members; exact padding declarations excluded.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
