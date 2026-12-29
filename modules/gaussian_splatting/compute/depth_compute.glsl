#[compute]

#version 450
#define GS_GAME_1_CAPTURE_BINDING 13
#include "../shaders/includes/gs_game_1_capture.glsl"

#VERSION_DEFINES

#include "../shaders/includes/gs_instance_layout.glsl"
#define GS_REGION_BINDING 12
#include "../shaders/includes/gs_region_override.glsl"
#include "../shaders/includes/gs_camera_relative.glsl"
#include "../shaders/includes/gs_sort_key.glsl"
#include "../shaders/includes/gs_splat_identity.glsl"
#include "../shaders/includes/gs_deformation.glsl"
#include "../shaders/includes/quantization_dequant.glsl"

#if defined(USE_FLOAT16_GAUSSIANS)
// Float16 storage relies on per-chunk center data (QuantizationChunk) which is not
// bound in the instance pipeline yet (binding 1 is ChunkQuantizationGPU).
#error "USE_FLOAT16_GAUSSIANS is not supported for the instance pipeline."
#endif

layout(local_size_x = 256, local_size_y = 1, local_size_z = 1) in;

#if defined(USE_QUANTIZED_GAUSSIANS)
    #define GS_GAUSSIAN_STRUCT GaussianQuantized
#else
struct PackedGaussian {
    vec3 position;
    float opacity;
    vec3 scale;
    uint semantic;  // std430 keeps rotation at offset 32; was `area` (never read)
    vec4 rotation;
    vec4 sh_dc;
    uint sh_encoded[24];  // #1054: raw SNORM10 SH words; uint (not float) so no driver can flush them as denormals
    vec3 normal;
    uint sh_metadata;
};
    #define GS_GAUSSIAN_STRUCT PackedGaussian
#endif

layout(set = 0, binding = 0, std430) readonly buffer AtlasGaussianBuffer {
    GS_GAUSSIAN_STRUCT gaussians[];
} atlas_gaussian_buffer;

#if defined(USE_QUANTIZED_GAUSSIANS)
layout(set = 0, binding = 1, std430) readonly buffer QuantizationChunkBuffer {
    ChunkQuantization chunks[];
} quantization_buffer;
#endif

layout(set = 0, binding = 2, std430) readonly buffer InstanceBuffer {
    InstanceDataGPU instances[];
} instance_buffer;

layout(set = 0, binding = 3, std430) readonly buffer ChunkMetaBuffer {
    ChunkMetaGPU chunks[];
} chunk_meta_buffer;

#if defined(GS_HLOD_RELATIVE_PAYLOAD)
// HLOD: the CPU-written drawn set, one DrawnNodeGPU (with the per-draw camera offset) per node.
#define GS_VISIBLE_CHUNK_STRUCT DrawnNodeGPU
#else
#define GS_VISIBLE_CHUNK_STRUCT VisibleChunkRefGPU
#endif
layout(set = 0, binding = 4, std430) readonly buffer VisibleChunkBuffer {
    GS_VISIBLE_CHUNK_STRUCT visible_chunks[];
} visible_chunk_buffer;

layout(set = 0, binding = 5, std430) writeonly buffer SplatRefBuffer {
    SplatRefGPU splat_refs[];
} splat_ref_buffer;

layout(set = 0, binding = 6, std430) writeonly buffer SortKeyBuffer {
    uvec2 keys[];
} sort_key_buffer;

layout(set = 0, binding = 7, std430) writeonly buffer SortValueBuffer {
    uint values[];
} sort_value_buffer;

layout(set = 0, binding = 8, std430) buffer CounterBuffer {
    uint visible_splat_count;
    uint overflowed_splats;
} counters;

layout(set = 0, binding = 9, std140) uniform Params {
    mat4 view_matrix;
    uint visible_chunk_count;
    uint max_visible_splats;
    uint pad0;
    uint consume_overflow_flag; // Uses InstanceDepthParamsGPU slot; unused here (see instance_count_clamp.glsl).
    vec4 wind_dir_strength;
    vec4 wind_time_config;
    vec4 effector_meta;
    vec4 effector_spheres[GS_MAX_SPHERE_EFFECTORS];
    vec4 effector_configs[GS_MAX_SPHERE_EFFECTORS];
    vec4 effector_opacity_configs[GS_MAX_SPHERE_EFFECTORS];
    vec4 frustum_planes[6];
    vec4 camera_position_ortho; // xyz = camera position, w = orthographic flag
    vec4 cull_screen_distance; // x = pixel_scale_y, y = tiny_splat_radius_px, z = min_screen_threshold_px, w = max_distance_sq
    vec4 cull_frustum_radius; // x = radius_multiplier, y = frustum_plane_slack, z = enable_frustum, w = instance SH policy
    uvec4 atlas_info; // x = atlas records (0 = unknown); see InstanceDepthParamsGPU::atlas_info.
} params;

#if defined(GS_HLOD_RELATIVE_PAYLOAD)
// Parallel to SplatRef: values[] still sorts the original accepted write index.
layout(set = 0, binding = 10, std430) writeonly buffer HlodDrawEntryBuffer {
    uint draw_entries[];
} hlod_draw_entry_buffer;
layout(set = 0, binding = 11, std430) readonly buffer HlodPageTableBuffer {
    uint pages[];
} hlod_page_table;
#endif

// Rotate vector `v` by quaternion `q`.
vec3 quat_rotate(vec4 q, vec3 v) {
    vec3 t = 2.0 * cross(q.xyz, v);
    return v + q.w * t + cross(q.xyz, t);
}

// Conservative sphere-frustum visibility test for compute culling.
bool gs_sphere_frustum_visible(vec3 position, float radius) {
    if (params.cull_frustum_radius.z < 0.5) {
        return true;
    }
    float effective_radius = radius * max(params.cull_frustum_radius.y, 1.0);
    for (int i = 0; i < 6; i++) {
        vec4 plane = params.frustum_planes[i];
        float distance = dot(plane.xyz, position) - plane.w;
        if (distance > effective_radius) {
            return false;
        }
    }
    return true;
}

// Estimate projected screen-space radius from depth and world-space radius.
float gs_compute_screen_size(float depth, float radius) {
    if (params.camera_position_ortho.w > 0.5) {
        return (radius * params.cull_screen_distance.x) * 2.0;
    }
    if (depth + radius <= 0.0) {
        return 0.0;
    }
    float screen_depth = max(depth, 0.0001);
    float screen_radius = (radius * params.cull_screen_distance.x) / screen_depth;
    return screen_radius * 2.0;
}

// Depth compute entry point; emits per-instance depth and screen-size data.
void main() {
    uint splat_index_in_chunk = gl_GlobalInvocationID.x;
    uint visible_chunk_index = gl_GlobalInvocationID.y;

    if (visible_chunk_index >= params.visible_chunk_count) {
        return;
    }

    GS_VISIBLE_CHUNK_STRUCT visible_chunk = visible_chunk_buffer.visible_chunks[visible_chunk_index];
    ChunkMetaGPU chunk = chunk_meta_buffer.chunks[visible_chunk.chunk_id];
    if (splat_index_in_chunk >= chunk.splat_count) {
        return;
    }

    uint atlas_index = chunk.atlas_base + splat_index_in_chunk;
#if defined(GS_HLOD_RELATIVE_PAYLOAD)
    if (chunk.page_table_ref != 0u) {
        uint base = chunk.page_table_ref - 1u;
        uint local_page = splat_index_in_chunk >> GS_HLOD_PAGE_SHIFT;
        if (base >= uint(hlod_page_table.pages.length()) || local_page >= uint(hlod_page_table.pages.length()) - base) {
            atomicAdd(counters.overflowed_splats, 1u);
            return;
        }
        uint page = hlod_page_table.pages[base + local_page];
        // The host's record count, not gaussians.length(): the array length of an atlas binding above 2^31 bytes is wrong
        // on the RTX 3090 (Windows, Vulkan), which rejected every splat (BV-17). The length stays the fallback.
        uint atlas_count = params.atlas_info.x != 0u ? params.atlas_info.x : uint(atlas_gaussian_buffer.gaussians.length());
        if (atlas_count == 0u || page > ((atlas_count - 1u) >> GS_HLOD_PAGE_SHIFT)) {
            atomicAdd(counters.overflowed_splats, 1u);
            return;
        }
        atlas_index = page * GS_HLOD_PAGE_SPLATS + (splat_index_in_chunk & GS_HLOD_PAGE_MASK);
        if (atlas_index >= atlas_count) {
            atomicAdd(counters.overflowed_splats, 1u);
            return;
        }
    } else
#endif
    if (atlas_index < chunk.atlas_base) {
        atomicAdd(counters.overflowed_splats, 1u);
        return;
    }
    if (!gs_splat_ref_can_encode(atlas_index)) {
        atomicAdd(counters.overflowed_splats, 1u);
        return;
    }
    GS_GAUSSIAN_STRUCT gaussian = atlas_gaussian_buffer.gaussians[atlas_index];

#if defined(USE_QUANTIZED_GAUSSIANS)
    // ChunkMetaGPU.quant_base is the authoritative absolute index into QuantizationChunkBuffer.
    uint quant_id = chunk.quant_base;
    ChunkQuantization quant = quantization_buffer.chunks[quant_id];
    vec3 local_position = LOAD_POSITION_QUANTIZED(gaussian, quant);
    vec3 local_scale = LOAD_SCALE_QUANTIZED(gaussian, quant);
#else
    vec3 local_position = gaussian.position;
    vec3 local_scale = gaussian.scale;
#endif

    InstanceDataGPU instance = instance_buffer.instances[visible_chunk.instance_id];
    RegionOverrideGPU region_override = gs_region_resolve(instance, gaussian.semantic, atlas_index);
    vec4 region_emissive_opacity = gs_region_emissive_opacity(region_override.emissive_opacity);
    bool reject_region = (region_override.flags & GS_REGION_HIDE) != 0u || region_emissive_opacity.w == 0.0 ||
            ((instance.ids.y & GS_INSTANCE_FLAG_SHADOW_PASS) != 0u && (region_override.flags & GS_REGION_NO_SHADOW) != 0u);
#ifdef GS_TEST_REGION_CONTROLS
    // Negative control R3: hiding only during raster must leave depth records.
    if ((instance.ids.y & GS_INSTANCE_TEST_HIDE_ONLY_IN_RASTER) != 0u) { reject_region = false; }
#endif
    if (reject_region) { return; }
    uint instance_flags = instance.ids.y;
    float uniform_scale = abs(instance.translation_scale.w);
#if defined(GS_HLOD_RELATIVE_PAYLOAD)
    // Camera-relative frame (gs_camera_relative.glsl): the node-relative position is rotated and
    // scaled by the instance and offset by the per-draw value; T is already inside the offset.
    vec3 world_position = gs_hlod_camera_relative_position(local_position, instance_flags,
            instance.rotation, uniform_scale, visible_chunk.camera_offset.xyz);
    vec3 frame_anchor = params.camera_position_ortho.xyz;
    vec3 frame_camera = vec3(0.0);
#else
    vec3 scaled_position = (instance_flags & GS_INSTANCE_FLAG_SCALE_IDENTITY) != 0u
            ? local_position
            : local_position * uniform_scale;
    vec3 world_position = (instance_flags & GS_INSTANCE_FLAG_ROTATION_IDENTITY) != 0u
            ? scaled_position
            : quat_rotate(instance.rotation, scaled_position);
    if ((instance_flags & GS_INSTANCE_FLAG_TRANSLATION_ZERO) == 0u) {
        world_position += instance.translation_scale.xyz;
    }
    vec3 frame_anchor = vec3(0.0);
    vec3 frame_camera = params.camera_position_ortho.xyz;
#endif
    float instance_intensity = max(instance.params.z, 0.0);
    float instance_wind_mode = instance.params.w;
#if defined(GS_HLOD_RELATIVE_PAYLOAD)
    uint wind_level = visible_chunk.level == GS_DRAWN_NODE_LEVEL_NONE ? 0u : visible_chunk.level;
#else
    uint wind_level = 0u;
#endif
    #ifdef GS_GAME_1_CAPTURE
    if (visible_chunk.instance_id == 0u && (gs_game_1.header.w >> 16u) != 0u && wind_level + 1u != (gs_game_1.header.w >> 16u)) { return; }
#endif
    float deformation_fade = gs_wind_distance_level_fade(world_position - frame_camera, wind_level);
#if defined(GS_TESTS_ENABLED) && defined(GS_TEST_ADDRESS_WIND_PHASE)
    gs_test_wind_atlas_address = atlas_index;
#endif
    GSDeformationResult deformation = gs_apply_wind_deformation(world_position,
            gaussian.opacity,
            gs_region_wind_semantic(gaussian.semantic, region_override.flags),
            instance_intensity,
            instance_wind_mode,
            instance.wind_params,
            instance.effect_params,
            params.wind_dir_strength,
            params.wind_time_config,
            params.effector_meta,
            params.effector_spheres,
            params.effector_configs,
            params.effector_opacity_configs,
            frame_anchor,
            deformation_fade);
    world_position = deformation.position;

    float local_radius = max(max(abs(local_scale.x), abs(local_scale.y)), abs(local_scale.z));
    if (local_radius <= 0.0) {
        local_radius = 1.0;
    }
    float radius_multiplier = params.cull_frustum_radius.x > 0.0 ? params.cull_frustum_radius.x : 1.0;
    float splat_radius = local_radius * radius_multiplier;
    if ((instance_flags & GS_INSTANCE_FLAG_SCALE_IDENTITY) == 0u) {
        splat_radius *= uniform_scale;
    }

    float deformation_margin = gs_row_deformation_bound(instance_wind_mode, instance_intensity, instance.effect_params,
            params.wind_dir_strength, params.wind_time_config, params.effector_meta,
            params.effector_configs, params.effector_opacity_configs);
    if (!gs_sphere_frustum_visible(world_position, splat_radius + deformation_margin)) {
        return;
    }

    vec4 view_pos = params.view_matrix * vec4(world_position, GS_POSITION_FRAME_W);
    float depth = -view_pos.z;

    float screen_size = gs_compute_screen_size(depth, splat_radius);
#if defined(GS_HLOD_RELATIVE_PAYLOAD)
    // The per-splat size and distance tests hold for placed objects only (draw entries without a cut level).
    // #1450: the CPU cut already chose the world's level by the size of its splats (kResolvableSplatPixels), and that
    // level is the only representation of its part of the world. Dropping its small splats leaves a hole nothing else
    // fills. #1815: the cut alone applies max_render_distance to the world's nodes (the publisher's far plane). A world
    // splat wholly behind a perspective camera, which the size tests also drop (gs_compute_screen_size() gives it size
    // 0), is still rejected.
    bool object_tests = visible_chunk.level == GS_DRAWN_NODE_LEVEL_NONE;
    if (!object_tests && params.camera_position_ortho.w <= 0.5 && depth + splat_radius <= 0.0) {
        return;
    }
#else
    const bool object_tests = true;
#endif
    // Dense placed surfaces can cover many pixels even when each individual
    // splat falls below both default filters. Let binning compute their
    // energy-corrected contributions. Fixed and overflow cutoffs still apply.
#if defined(GS_HLOD_RELATIVE_PAYLOAD)
    bool dense_object = params.atlas_info.y != 0u && screen_size > 0.0 &&
            (chunk.flags & GS_CHUNK_FLAG_DENSE_OBJECT) != 0u;
#else
    const bool dense_object = false;
#endif
    float tiny_radius = params.cull_screen_distance.y;
    if (object_tests && !(dense_object && params.atlas_info.z != 0u) && tiny_radius > 0.0 && screen_size < tiny_radius * 2.0) {
        return;
    }
    float min_screen_threshold = params.cull_screen_distance.z;
    if (object_tests && !dense_object && min_screen_threshold > 0.0 && screen_size < min_screen_threshold) {
        return;
    }
    float max_distance_sq = params.cull_screen_distance.w;
    if (object_tests && max_distance_sq > 0.0) {
        vec3 to_camera = world_position - frame_camera;
        float distance_sq = dot(to_camera, to_camera);
        if (distance_sq > max_distance_sq) {
            return;
        }
    }

    // Allocate a write slot via atomicAdd (single-instruction, no retry loop).
    // The count_clamp shader that runs after this pass clamps the final count.
    uint write_index = atomicAdd(counters.visible_splat_count, 1u);
    if (write_index >= params.max_visible_splats) {
        atomicAdd(counters.overflowed_splats, 1u);
        return;
    }

#if defined(GS_HLOD_RELATIVE_PAYLOAD)
    hlod_draw_entry_buffer.draw_entries[write_index] = visible_chunk_index;
#endif
#ifdef GS_GAME_1_CAPTURE
    if ((gaussian.semantic & GS_SEMANTIC_REGION_MASK) == (gs_game_1.header.w & 65535u)) { atomicAdd(gs_game_1.header.z, 1u); }
#endif
    splat_ref_buffer.splat_refs[write_index].instance_id = visible_chunk.instance_id;
    // Registered chunks are shared by every instance of an asset, so the SH limit also
    // follows this instance's resolved LOD; the per-chunk limit still caps it.
    uint instance_sh_limit = gs_instance_sh_limit(uint(params.cull_frustum_radius.w + 0.5), instance.lod.x);
    splat_ref_buffer.splat_refs[write_index].atlas_index =
            gs_pack_splat_ref_atlas_index(atlas_index, min(chunk.sh_limit, instance_sh_limit));
    uint sort_prefix = instance.ids.y & GS_INSTANCE_SORT_PREFIX_MASK;
    uint local_bits = chunk.reserved_node_z & 255u;
    if (sort_prefix != 0u) {
        local_bits = min((instance.ids.y & GS_INSTANCE_SORT_ASSET_BITS_MASK) >> GS_INSTANCE_SORT_ASSET_BITS_SHIFT,
                GS_INSTANCE_SORT_MAX_LOCAL_BITS);
    }
    bool canonical_single = (instance.ids.y & GS_INSTANCE_SORT_SINGLE_CHUNK) != 0u ||
            (sort_prefix == 0u && (chunk.reserved_node_z & 256u) != 0u);
    uint stable_key = gs_splat_composite_key(chunk.reserved_node_y, splat_index_in_chunk,
            sort_prefix, local_bits, atlas_index, canonical_single);
    uint tie_break = gs_identity_tie_break(stable_key, atlas_index);
#ifdef GS_TESTS_ENABLED
#ifdef GS_TEST_DEPTH_TIE_ZERO
    // #1544 test-only control (GSSortOrderTestControl::force_depth_tie_zero): equal depth means an
    // equal 64-bit key, so the stable depth sort leaves those splats in atomicAdd slot order.
    tie_break = 0u;
#endif
#endif
    sort_key_buffer.keys[write_index] = gs_pack_sort_key64(depth, tie_break);
    sort_value_buffer.values[write_index] = write_index;
}
