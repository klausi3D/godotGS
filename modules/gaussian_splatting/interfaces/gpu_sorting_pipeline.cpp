// Phase 10: GPU sorting pipeline extracted from GaussianSplatRenderer
// Manages GPU sorter lifecycle, sort buffers, and depth compute resources

#include "gpu_sorting_pipeline.h"
#include "../renderer/route_retire_scope.h"
#include "../core/gaussian_splat_scene_director.h"
#include "../renderer/gaussian_splat_renderer.h"
#include "../core/gs_vector_alloc.h"
#include "../core/gs_project_settings.h"
#include "sync_policy.h"
#include "../renderer/hlod_drawn_node.h"
#include "../logger/gs_logger.h"
#include "../logger/gs_debug_trace.h"
#include "../core/gaussian_data.h"
#include "../core/gaussian_splat_manager.h"
#include "../renderer/gaussian_gpu_layout.h"
#include "../renderer/quantization_config.h"
#include "../renderer/gpu_sorting_config.h"
#include "../renderer/gpu_pass_timing.h"
#include "../renderer/sorting_contract.h"
#include "../renderer/pipeline_io_contracts.h"
#include "../compute/compute_infrastructure.h"
#include "../interfaces/gpu_culler.h"
#include "../compute/depth_compute.glsl.gen.h"
#include "../renderer/splat_identity_test_control.h"
#include "../compute/instance_count_clamp.glsl.gen.h"
#include "../compute/instance_chunk_dispatch.glsl.gen.h"
#include "../compute/depth_sort_order_audit.glsl.gen.h"
#include "../renderer/sort_order_contract.h"
#include "core/object/callable_method_pointer.h"
#include "core/config/project_settings.h"
#include "core/error/error_macros.h"
#include "core/math/math_defs.h"
#include "core/math/math_funcs.h"
#include "core/os/os.h"

#include <cstring>
#include <limits>
#include <mutex>
#include <new>
#include <utility>

static String _inject_sort_pad_depth_define(const String &p_source) {
    const String define_line = "#define GS_SORT_PAD_DEPTH_VALUE " +
            String::num_scientific(GaussianSplatting::kSortPadDepth) + "\n";

    int version_pos = p_source.find("#version");
    if (version_pos == -1) {
        return define_line + p_source;
    }

    int newline_pos = p_source.find("\n", version_pos);
    if (newline_pos == -1) {
        return p_source + "\n" + define_line;
    }

    String before = p_source.substr(0, newline_pos + 1);
    String after = p_source.substr(newline_pos + 1, p_source.length() - newline_pos - 1);
    return before + define_line + after;
}

static String _inject_quantization_define(const String &p_source, bool p_enabled) {
    if (!p_enabled) {
        return p_source;
    }
    const String define_line = "#define USE_QUANTIZED_GAUSSIANS 1\n";

    int version_pos = p_source.find("#version");
    if (version_pos == -1) {
        return define_line + p_source;
    }

    int newline_pos = p_source.find("\n", version_pos);
    if (newline_pos == -1) {
        return p_source + "\n" + define_line;
    }

    String before = p_source.substr(0, newline_pos + 1);
    String after = p_source.substr(newline_pos + 1, p_source.length() - newline_pos - 1);
    return before + define_line + after;
}

// Project settings helpers provided by gs_project_settings.h (gs::settings namespace).
static bool _get_bool_setting(ProjectSettings *ps, const StringName &name, bool fallback) {
    return gs::settings::get_bool(ps, name, fallback);
}

static float _get_float_setting(ProjectSettings *ps, const StringName &name, float fallback) {
    return gs::settings::get_float(ps, name, fallback);
}

static float _sanitize_effector_float(float p_value, float p_fallback) {
    return Math::is_finite(p_value) ? p_value : p_fallback;
}

static bool _is_valid_effector_center(const Vector3 &p_center) {
    return Math::is_finite(p_center.x) && Math::is_finite(p_center.y) && Math::is_finite(p_center.z);
}

static void _clear_effector_slot(float (&r_sphere)[4], float (&r_config)[4], float (&r_opacity)[4]) {
    r_sphere[0] = 0.0f;
    r_sphere[1] = 0.0f;
    r_sphere[2] = 0.0f;
    r_sphere[3] = 0.0f;
    r_config[0] = 0.0f;
    r_config[1] = 0.0f;
    r_config[2] = 2.0f;
    r_config[3] = 2.0f;
    r_opacity[0] = 1.0f;
    r_opacity[1] = 0.0f;
    r_opacity[2] = 1.0f;
    r_opacity[3] = 0.0f;
}

static bool _pack_effector_slot(const gs::settings::GSSphereEffectorSettings &p_source,
        float (&r_sphere)[4], float (&r_config)[4], float (&r_opacity)[4]) {
    if (!p_source.enabled) {
        return false;
    }
    if (!_is_valid_effector_center(p_source.center)) {
        WARN_PRINT_ONCE("[GPU Sort] Ignoring sphere effector with non-finite center.");
        return false;
    }
    const float radius = MAX(0.0f, _sanitize_effector_float(p_source.radius, 0.0f));
    if (radius <= 0.0f) {
        return false;
    }

    r_sphere[0] = p_source.center.x;
    r_sphere[1] = p_source.center.y;
    r_sphere[2] = p_source.center.z;
    r_sphere[3] = radius;
    r_config[0] = 1.0f;
    r_config[1] = _sanitize_effector_float(p_source.strength, 0.0f);
    r_config[2] = MAX(0.001f, _sanitize_effector_float(p_source.falloff, 2.0f));
    r_config[3] = MAX(0.1f, _sanitize_effector_float(p_source.frequency, 2.0f));
    r_opacity[0] = p_source.affect_position ? 1.0f : 0.0f;
    r_opacity[1] = p_source.affect_opacity ? 1.0f : 0.0f;
    r_opacity[2] = CLAMP(_sanitize_effector_float(p_source.opacity_strength, 1.0f), 0.0f, 1.0f);
    r_opacity[3] = CLAMP(_sanitize_effector_float(p_source.target_opacity, 0.0f), 0.0f, 1.0f);
    return true;
}

static void _build_effector_payload_from_settings(const gs::settings::GSSphereEffectorSettings &p_settings,
        float (&r_meta)[4], float (&r_spheres)[GS_MAX_SPHERE_EFFECTORS][4],
        float (&r_configs)[GS_MAX_SPHERE_EFFECTORS][4], float (&r_opacity_configs)[GS_MAX_SPHERE_EFFECTORS][4]) {
    for (uint32_t i = 0; i < GS_MAX_SPHERE_EFFECTORS; i++) {
        _clear_effector_slot(r_spheres[i], r_configs[i], r_opacity_configs[i]);
    }

    const uint32_t bounded_limit = MIN<uint32_t>(MAX(p_settings.max_effectors, 0), GS_MAX_SPHERE_EFFECTORS);
    if (p_settings.max_effectors > int(GS_MAX_SPHERE_EFFECTORS)) {
        WARN_PRINT_ONCE(vformat("[GPU Sort] ProjectSettings requests %d sphere effectors, but this runtime supports at most %d per pass.",
                p_settings.max_effectors, GS_MAX_SPHERE_EFFECTORS));
    }

    uint32_t active_count = 0u;
    if (bounded_limit > 0u && _pack_effector_slot(p_settings, r_spheres[0], r_configs[0], r_opacity_configs[0])) {
        active_count = 1u;
    }

    r_meta[0] = float(active_count);
    r_meta[1] = float(GS_MAX_SPHERE_EFFECTORS);
    r_meta[2] = float(bounded_limit);
    r_meta[3] = 0.0f; // ProjectSettings fallback path, not explicit scene bindings.
}

static bool _build_effector_payload_from_scene_bindings(const GaussianSplatRenderer *p_renderer,
        float (&r_meta)[4], float (&r_spheres)[GS_MAX_SPHERE_EFFECTORS][4],
        float (&r_configs)[GS_MAX_SPHERE_EFFECTORS][4], float (&r_opacity_configs)[GS_MAX_SPHERE_EFFECTORS][4]) {
    GaussianSplatSceneDirector *director = GaussianSplatSceneDirector::get_singleton();
    if (!director || !p_renderer) {
        return false;
    }

    // Snapshot the sorted payload and the raw count under the director's
    // single `world_mutex` lock — two separate director calls would race with
    // main-thread register/unregister between them, so `r_meta[2]` and the
    // overflow warning could describe a different snapshot than the packed
    // slots. Same single-snapshot pattern as the tile path in
    // render_pipeline_stages.cpp.
    LocalVector<GaussianSplatSceneDirector::SphereEffectorSelection> payload;
    uint32_t total_scene_effectors = 0u;
    director->build_sphere_effector_payload_for_renderer(p_renderer, payload, &total_scene_effectors);
    if (payload.is_empty()) {
        return false;
    }

    for (uint32_t i = 0; i < GS_MAX_SPHERE_EFFECTORS; i++) {
        _clear_effector_slot(r_spheres[i], r_configs[i], r_opacity_configs[i]);
    }

    if (total_scene_effectors > GS_MAX_SPHERE_EFFECTORS) {
        WARN_PRINT_ONCE(vformat("[GPU Sort] Scene matched %d sphere effectors, but this runtime binds at most %d per pass. Highest-priority deterministic entries are used.",
                total_scene_effectors, GS_MAX_SPHERE_EFFECTORS));
    }

    for (uint32_t i = 0; i < payload.size(); i++) {
        const GaussianSplatSceneDirector::SphereEffectorSelection &selection = payload[i];
        // Slot stays index-stable (per-instance masks encode original payload
        // indices). Reject slots with non-finite centers the same way the tile
        // path does (`_pack_effector_slot`) so a single bad runtime transform
        // can't propagate NaN through `gs_apply_sphere_effectors` into depth
        // culling/sorting. The shader treats `config.x <= 0.5` as disabled.
        const bool center_finite = Math::is_finite(selection.center.x) &&
                Math::is_finite(selection.center.y) &&
                Math::is_finite(selection.center.z);
        const float radius = MAX(selection.radius, 0.0f);
        if (!center_finite || radius <= 0.0f || !selection.enabled) {
            if (!center_finite) {
                WARN_PRINT_ONCE("[GPU Sort] Ignoring sphere effector with non-finite center in depth payload.");
            }
            continue;
        }
        r_spheres[i][0] = selection.center.x;
        r_spheres[i][1] = selection.center.y;
        r_spheres[i][2] = selection.center.z;
        r_spheres[i][3] = radius;
        r_configs[i][0] = 1.0f;
        r_configs[i][1] = selection.strength;
        r_configs[i][2] = MAX(selection.falloff, 0.001f);
        r_configs[i][3] = MAX(selection.frequency, 0.1f);
        r_opacity_configs[i][0] = selection.affect_position ? 1.0f : 0.0f;
        r_opacity_configs[i][1] = selection.affect_opacity ? 1.0f : 0.0f;
        r_opacity_configs[i][2] = CLAMP(selection.opacity_strength, 0.0f, 1.0f);
        r_opacity_configs[i][3] = CLAMP(selection.target_opacity, 0.0f, 1.0f);
    }

    r_meta[0] = float(payload.size());
    r_meta[1] = float(GS_MAX_SPHERE_EFFECTORS);
    r_meta[2] = float(total_scene_effectors);
    r_meta[3] = 1.0f;
    return true;
}

static String _get_remap_compute_source() {
    return vformat(
            "#version 450\n"
            "layout(local_size_x = %d, local_size_y = 1, local_size_z = 1) in;\n"
            "\n"
            "layout(set = 0, binding = 0, std430) restrict readonly buffer SortedLocalIndices {\n"
            "    uint indices[];\n"
            "} sorted_local_indices;\n"
            "\n"
            "layout(set = 0, binding = 1, std430) restrict readonly buffer VisibleIndices {\n"
            "    uint indices[];\n"
            "} visible_indices;\n"
            "\n"
            "layout(set = 0, binding = 2, std430) restrict writeonly buffer OutputIndices {\n"
            "    uint indices[];\n"
            "} output_indices;\n"
            "\n"
            "layout(push_constant, std430) uniform Params {\n"
            "    uint count;\n"
            "    uint visible_count;\n"
            "    uint pad0;\n"
            "    uint pad1;\n"
            "} params;\n"
            "\n"
            "void main() {\n"
            "    uint idx = gl_GlobalInvocationID.x;\n"
            "    if (idx >= params.count) {\n"
            "        return;\n"
            "    }\n"
            "    uint local = sorted_local_indices.indices[idx];\n"
            "    if (local >= params.visible_count) {\n"
            "        local = params.visible_count > 0 ? (params.visible_count - 1) : 0;\n"
            "    }\n"
            "    output_indices.indices[idx] = visible_indices.indices[local];\n"
            "}\n",
            GaussianSplatting::kSortWorkgroupSize);
}

static uint32_t _get_sort_key_stride_bytes() {
    SortKeyConfig key_config = SortKeyConfig::from_settings();
    return (key_config.key_bits > 32) ? sizeof(uint32_t) * 2u : sizeof(uint32_t);
}

static SortOperationErrorCode _map_preflight_error(SortPreflightError p_error) {
    switch (p_error) {
        case SortPreflightError::NONE:
            return SortOperationErrorCode::NONE;
        case SortPreflightError::INVALID_KEYS_BUFFER:
            return SortOperationErrorCode::INVALID_KEYS_BUFFER;
        case SortPreflightError::INVALID_VALUES_BUFFER:
            return SortOperationErrorCode::INVALID_VALUES_BUFFER;
        case SortPreflightError::INVALID_COUNT_BUFFER:
            return SortOperationErrorCode::INVALID_COUNT_BUFFER;
        case SortPreflightError::INVALID_ELEMENT_COUNT:
            return SortOperationErrorCode::INVALID_ELEMENT_COUNT;
        case SortPreflightError::ELEMENT_COUNT_EXCEEDS_CAPACITY:
            return SortOperationErrorCode::ELEMENT_COUNT_EXCEEDS_CAPACITY;
        case SortPreflightError::UNSUPPORTED_KEY_FORMAT:
            return SortOperationErrorCode::UNSUPPORTED_KEY_FORMAT;
        case SortPreflightError::RESOURCE_DEVICE_UNAVAILABLE:
            return SortOperationErrorCode::RESOURCE_DEVICE_UNAVAILABLE;
        case SortPreflightError::SUBMISSION_DEVICE_UNAVAILABLE:
            return SortOperationErrorCode::SUBMISSION_DEVICE_UNAVAILABLE;
        default:
            return SortOperationErrorCode::SORT_SUBMISSION_FAILED;
    }
}

static SortRendererFallbackPolicy _fallback_policy_for_error(SortOperationErrorCode p_error) {
    switch (p_error) {
        case SortOperationErrorCode::SORTER_NOT_INITIALIZED:
        case SortOperationErrorCode::SORT_SUBMISSION_FAILED:
            return SortRendererFallbackPolicy::RETRY_WITH_EXISTING_SORTER;
        case SortOperationErrorCode::INVALID_KEYS_BUFFER:
        case SortOperationErrorCode::INVALID_VALUES_BUFFER:
        case SortOperationErrorCode::INVALID_COUNT_BUFFER:
        case SortOperationErrorCode::INVALID_ELEMENT_COUNT:
        case SortOperationErrorCode::ELEMENT_COUNT_EXCEEDS_CAPACITY:
        case SortOperationErrorCode::UNSUPPORTED_INDIRECT:
        case SortOperationErrorCode::UNSUPPORTED_KEY_FORMAT:
        case SortOperationErrorCode::RESOURCE_DEVICE_UNAVAILABLE:
        case SortOperationErrorCode::SUBMISSION_DEVICE_UNAVAILABLE:
            return SortRendererFallbackPolicy::USE_SORT_FAILURE_FALLBACK;
        case SortOperationErrorCode::NONE:
        default:
            return SortRendererFallbackPolicy::NONE;
    }
}

static const char *_sort_algorithm_label(GPUSorterFactory::SortingAlgorithm p_algorithm) {
    switch (p_algorithm) {
        case GPUSorterFactory::ALGORITHM_RADIX:
            return "radix";
        case GPUSorterFactory::ALGORITHM_BITONIC:
            return "bitonic";
        case GPUSorterFactory::ALGORITHM_ONESWEEP:
            return "onesweep";
        case GPUSorterFactory::ALGORITHM_AUTO:
        default:
            return "auto";
	}
}

static uint64_t _get_sort_buffer_byte_limit() {
	// RenderingDevice::storage_buffer_create uses uint32 byte sizes, while Vector::resize takes int.
	return MIN(uint64_t(std::numeric_limits<uint32_t>::max()), uint64_t(std::numeric_limits<int>::max()));
}

static bool _resize_sort_byte_vectors(Vector<uint8_t> &r_key_bytes, Vector<uint8_t> &r_index_bytes, uint32_t p_capacity, uint32_t p_key_stride_bytes, const char *p_context) {
	const uint64_t key_bytes_u64 = uint64_t(p_capacity) * uint64_t(p_key_stride_bytes);
	const uint64_t index_bytes_u64 = uint64_t(p_capacity) * uint64_t(sizeof(uint32_t));
	const uint64_t byte_limit = _get_sort_buffer_byte_limit();
	if (key_bytes_u64 > byte_limit || index_bytes_u64 > byte_limit) {
		GS_LOG_WARN_DEFAULT(vformat("[GPU Sort] %s requested oversized CPU sort buffers (capacity=%s key_stride=%s key_bytes=%s index_bytes=%s limit=%s)",
				String(p_context),
				String::num_uint64(p_capacity),
				String::num_uint64(p_key_stride_bytes),
				String::num_uint64(key_bytes_u64),
				String::num_uint64(index_bytes_u64),
				String::num_uint64(byte_limit)));
		return false;
	}

	const int key_bytes = int(key_bytes_u64);
	const int index_bytes = int(index_bytes_u64);
	// #798: the check above is a POLICY ceiling, not an allocation guard -- it rejects an
	// oversized request but says nothing about whether the allocation succeeded, and both
	// resizes then ignored their return value while this function still reported success.
	// The identity-index loop in ensure_buffers() is bounded by sort_buffer_capacity, not by
	// r_index_bytes.size(), and writes through a reinterpret_cast of ptrw(): after a failed
	// resize that is a wild write when the vector was empty, and a HEAP OVERFLOW when it was
	// not (CowData's sole-owner path leaves the shorter buffer valid on realloc failure).
	// Capacity is the splat count, so this is a multi-MB scene-driven allocation. Report it
	// through the bool contract both call sites already handle with release_buffers().
	if (!gs_resize_or_fail(r_key_bytes, key_bytes, "GPUSortingPipeline sort key bytes") ||
			!gs_resize_or_fail(r_index_bytes, index_bytes, "GPUSortingPipeline sort index bytes")) {
		r_key_bytes.clear();
		r_index_bytes.clear();
		return false;
	}
	return true;
}

static String _format_stage_failure_with_fallback(const GaussianSplatting::ComputeInfrastructure::StageResult &p_result,
		bool p_allow_cpu_fallback, bool p_allow_retry) {
	GaussianSplatting::ComputeInfrastructure::CapabilityGatePolicy fallback_policy;
	fallback_policy.allow_cpu_fallback = p_allow_cpu_fallback;
	fallback_policy.allow_retry = p_allow_retry;
	GaussianSplatting::ComputeInfrastructure::FallbackDecision fallback =
			GaussianSplatting::ComputeInfrastructure::resolve_fallback(p_result, fallback_policy);
	return GaussianSplatting::ComputeInfrastructure::format_stage_error("GPUSortingPipeline", p_result) +
			vformat(" fallback=%s",
					String(GaussianSplatting::ComputeInfrastructure::fallback_route_name(fallback.route)));
}

static RenderingDevice *_resolve_buffer_owner_device(const Ref<RenderDeviceManager> &p_device_manager, RID p_buffer, RenderingDevice *p_fallback_device) {
	if (!p_buffer.is_valid()) {
		return nullptr;
	}
	if (p_device_manager.is_valid()) {
		return p_device_manager->get_resource_owner(p_buffer, p_fallback_device);
	}
	return p_fallback_device;
}

static Vector<uint8_t> _read_buffer_data_slice(RenderingDevice *p_device, RID p_buffer, uint64_t p_offset, uint64_t p_size) {
	if (!p_device || !p_buffer.is_valid()) {
		return Vector<uint8_t>();
	}
	GaussianSplatManager::ScopedSubmissionLock buffer_lock;
	if (GaussianSplatManager *manager = GaussianSplatManager::get_singleton()) {
		p_device = manager->acquire_submission_device(p_device, buffer_lock);
	}
	if (!p_device) {
		return Vector<uint8_t>();
	}
	return gs_device_utils::safe_buffer_get_data(p_device, p_buffer, p_offset, p_size);
}

static bool _resolve_effective_sort_count(const SortOperationParams &p_params,
		const Ref<RenderDeviceManager> &p_device_manager, RenderingDevice *p_fallback_device,
		uint32_t p_sorter_capacity, uint32_t &r_effective_count, String &r_error) {
	uint32_t effective_count = p_params.element_count;
	if (p_params.count_buffer.is_valid()) {
		RenderingDevice *count_device =
				_resolve_buffer_owner_device(p_device_manager, p_params.count_buffer, p_fallback_device);
		if (!count_device) {
			r_error = "[GPU Sort Validation] Missing owner device for count buffer";
			return false;
		}
		const uint64_t count_read_size = GaussianSplatting::kIndirectDispatchHeaderSize;
		Vector<uint8_t> count_bytes = _read_buffer_data_slice(
				count_device, p_params.count_buffer, 0, count_read_size);
		if (count_bytes.size() < static_cast<int>(count_read_size)) {
			r_error = vformat("[GPU Sort Validation] Failed to read indirect count payload header (bytes=%d expected=%d)",
					count_bytes.size(), int(count_read_size));
			return false;
		}
		const size_t count_offset = GaussianSplatting::kIndirectDispatchElementCountOffset;
		if (count_bytes.size() < int(count_offset + sizeof(uint32_t))) {
			r_error = vformat("[GPU Sort Validation] Indirect count payload too small for element_count read (bytes=%d required=%d)",
					count_bytes.size(), int(count_offset + sizeof(uint32_t)));
			return false;
		}
		uint32_t indirect_count = 0;
		memcpy(&indirect_count, count_bytes.ptr() + count_offset, sizeof(uint32_t));
		effective_count = indirect_count;
	}
	if (p_params.element_count > 0) {
		effective_count = MIN(effective_count, p_params.element_count);
	}
	if (p_sorter_capacity > 0) {
		effective_count = MIN(effective_count, p_sorter_capacity);
	}
	r_effective_count = effective_count;
	return true;
}

static bool _validate_sorted_key_order(RenderingDevice *p_device, RID p_keys_buffer, uint32_t p_element_count,
		uint32_t p_key_stride_bytes, String &r_error) {
	if (!p_device || !p_keys_buffer.is_valid()) {
		r_error = "[GPU Sort Validation] Missing key buffer/device";
		return false;
	}
	if (p_key_stride_bytes != sizeof(uint32_t) && p_key_stride_bytes != sizeof(uint64_t)) {
		r_error = vformat("[GPU Sort Validation] Unsupported key stride %d (expected 4 or 8)",
				int(p_key_stride_bytes));
		return false;
	}
	if (p_element_count <= 1) {
		return true;
	}

	const uint32_t chunk_key_count = MAX<uint32_t>(1u,
			uint32_t((8ull * 1024ull * 1024ull) / uint64_t(p_key_stride_bytes)));
	uint64_t previous_key = 0;
	bool has_previous_key = false;

	for (uint32_t start = 0; start < p_element_count; start += chunk_key_count) {
		const uint32_t count = MIN<uint32_t>(chunk_key_count, p_element_count - start);
		const uint64_t byte_offset = uint64_t(start) * uint64_t(p_key_stride_bytes);
		const uint64_t byte_size = uint64_t(count) * uint64_t(p_key_stride_bytes);
		Vector<uint8_t> chunk_bytes = _read_buffer_data_slice(p_device, p_keys_buffer, byte_offset, byte_size);
		if (chunk_bytes.size() != int(byte_size)) {
			r_error = vformat("[GPU Sort Validation] Failed to read key buffer slice (offset=%s bytes=%s got=%d)",
					String::num_uint64(byte_offset), String::num_uint64(byte_size), chunk_bytes.size());
			return false;
		}

		const uint8_t *chunk_ptr = chunk_bytes.ptr();
		for (uint32_t i = 0; i < count; i++) {
			const uint8_t *key_ptr = chunk_ptr + size_t(i) * size_t(p_key_stride_bytes);
			uint64_t current_key = 0;
			if (p_key_stride_bytes == sizeof(uint64_t)) {
				memcpy(&current_key, key_ptr, sizeof(uint64_t));
			} else {
				uint32_t key32 = 0;
				memcpy(&key32, key_ptr, sizeof(uint32_t));
				current_key = key32;
			}
			if (has_previous_key && current_key < previous_key) {
				const uint32_t violating_index = start + i;
				r_error = vformat("[GPU Sort Validation] Monotonicity violation at index %d (prev=%s current=%s)",
						int(violating_index),
						String::num_uint64(previous_key),
						String::num_uint64(current_key));
				return false;
			}
			previous_key = current_key;
			has_previous_key = true;
		}
	}

	return true;
}

void GPUSortingPipeline::_bind_methods() {
    // Bind methods for script access if needed
}

GPUSortingPipeline::GPUSortingPipeline() {
}

GPUSortingPipeline::~GPUSortingPipeline() {
    shutdown();
}

Error GPUSortingPipeline::initialize(RenderingDevice *p_device, uint32_t p_initial_capacity) {
    if (!p_device) {
        return ERR_INVALID_PARAMETER;
    }

    GaussianSplatting::ComputeInfrastructure::StageResult capability =
            GaussianSplatting::ComputeInfrastructure::check_compute_capabilities(
                    p_device, "GPUSort.CapabilityGate");
    if (!capability.ok()) {
        last_compute_error = _format_stage_failure_with_fallback(capability, true, false);
        GS_LOG_WARN_DEFAULT(last_compute_error);
        return capability.to_error();
    }

    rd = p_device;
    initialized = true;
    last_compute_error = String();

    if (p_initial_capacity > 0) {
        rebuild_sorter(p_initial_capacity);
    }

    return OK;
}

void GPUSortingPipeline::shutdown() {
    neutral_region_overrides.clear();
    release_buffers();
    _release_depth_order_audit_resources();

    if (gpu_sorter.is_valid()) {
        gpu_sorter->shutdown();
        gpu_sorter.unref();
    }

    sorter_needs_rebuild = true;
    last_fallback_sorter_valid = false;
    last_fallback_sorter_max_elements = 0;
    sorting_in_progress = false;
    current_sort_timeline_value = 0;
    last_sort_submission_value = 0;

    initialized = false;
    rd = nullptr;
    sort_result_sink = nullptr;
    sort_buffer_host_context = nullptr;
    sort_readback_state.pending = false;
    sort_readback_state.generation++;
    _reset_instance_count_readback_state(true);
    last_instance_count = {};
    last_published_instance_count_source_frame = -1;
    last_compute_error = String();
}

void GPUSortingPipeline::set_sort_result_sink(ISortResultSink *p_sink) {
    sort_result_sink = p_sink;
}

void GPUSortingPipeline::set_sort_buffer_host_context(ISortBufferHostContext *p_context) {
    sort_buffer_host_context = p_context;
}

void GPUSortingPipeline::set_device_manager(Ref<RenderDeviceManager> p_device_manager) {
    if (device_manager == p_device_manager) {
        return;
    }

    device_manager = p_device_manager;
    if (!device_manager.is_valid()) {
        return;
    }

    RenderingDevice *sort_device = sort_resource_device ? sort_resource_device : rd;
    RenderingDevice *remap_device = remap_resource_device ? remap_resource_device : sort_device;
    RenderingDevice *instance_device = instance_resource_device ? instance_resource_device : sort_device;
    RenderingDevice *instance_count_device = instance_count_resource_device ? instance_count_resource_device : sort_device;
    RenderingDevice *instance_chunk_device = instance_chunk_dispatch_resource_device ? instance_chunk_dispatch_resource_device : sort_device;

    auto track_with_owner = [&](const RID &p_rid, RenderingDevice *p_owner, bool p_owned, const char *p_label) {
        if (!p_rid.is_valid()) {
            return;
        }
        RenderingDevice *owner = p_owner ? p_owner : rd;
        if (!owner) {
            return;
        }
        _track_resource(p_rid, owner, p_owned, p_label);
    };

    track_with_owner(sort_keys_buffer, sort_device, !sort_keys_external,
            sort_keys_external ? "sort_keys_external" : "sort_keys_buffer");
    track_with_owner(sort_indices_buffer, sort_device, !sort_indices_external,
            sort_indices_external ? "sort_indices_external" : "sort_indices_buffer");

    track_with_owner(culled_position_buffer, sort_device, true, "culled_position_buffer");
    track_with_owner(local_depth_keys_buffer, sort_device, true, "local_depth_keys_buffer");
    track_with_owner(local_splat_indices_buffer, sort_device, true, "local_splat_indices_buffer");
    track_with_owner(local_visible_indices_buffer, sort_device, true, "local_visible_indices_buffer");

    track_with_owner(depth_uniform_set, sort_device, true, "depth_uniform_set");
    track_with_owner(depth_compute_pipeline, sort_device, true, "depth_compute_pipeline");
    track_with_owner(depth_compute_shader, sort_device, true, "depth_compute_shader");

    track_with_owner(gather_uniform_set, sort_device, true, "gather_uniform_set");
    track_with_owner(gather_positions_pipeline, sort_device, true, "gather_positions_pipeline");
    track_with_owner(gather_positions_shader, sort_device, true, "gather_positions_shader");

    track_with_owner(remap_uniform_set, remap_device, true, "remap_uniform_set");
    track_with_owner(remap_compute_pipeline, remap_device, true, "remap_compute_pipeline");
    track_with_owner(remap_compute_shader, remap_device, true, "remap_compute_shader");

    track_with_owner(instance_param_buffer, instance_device, true, "instance_param_buffer");
    track_with_owner(instance_count_uniform_set, instance_count_device, true, "instance_count_uniform_set");
    track_with_owner(instance_count_clamp_pipeline, instance_count_device, true, "instance_count_clamp_pipeline");
    track_with_owner(instance_count_clamp_shader, instance_count_device, true, "instance_count_clamp_shader");
    track_with_owner(instance_chunk_dispatch_uniform_set, instance_chunk_device, true, "instance_chunk_dispatch_uniform_set");
    track_with_owner(instance_chunk_dispatch_pipeline, instance_chunk_device, true, "instance_chunk_dispatch_pipeline");
    track_with_owner(instance_chunk_dispatch_shader, instance_chunk_device, true, "instance_chunk_dispatch_shader");
}

void GPUSortingPipeline::set_forced_sort_algorithm(GPUSorterFactory::SortingAlgorithm p_algorithm) {
    if (forced_sort_algorithm == p_algorithm) {
        return;
    }
    forced_sort_algorithm = p_algorithm;
    sorter_needs_rebuild = true;
    GS_LOG_GPU_SORT_INFO(vformat("[GPUSortingPipeline] Runtime sort algorithm override: %s",
            _sort_algorithm_label(forced_sort_algorithm)));
}

// Helper methods
void GPUSortingPipeline::_track_resource(const RID &p_rid, RenderingDevice *p_device, bool p_owned, const char *p_label) {
    if (device_manager.is_valid()) {
        device_manager->track_resource(p_rid, p_device, p_owned, p_label);
    }
}

void GPUSortingPipeline::_forget_resource(const RID &p_rid) {
    if (device_manager.is_valid()) {
        device_manager->forget_resource(p_rid);
    }
}

void GPUSortingPipeline::_free_owned_resource(RenderingDevice *p_fallback_device, RID &p_rid, bool p_is_auto_free) {
    if (!p_rid.is_valid()) {
        return;
    }
    (void)p_is_auto_free;
    ERR_FAIL_COND_MSG(!device_manager.is_valid(),
            vformat("[GPUSortingPipeline] Cannot free owned RID %s without RenderDeviceManager",
                    String::num_uint64(p_rid.get_id())));
    device_manager->free_owned_resource(p_fallback_device, p_rid);
}

SortKeyConfig GPUSortingPipeline::_instance_sort_key_config() const {
    // Honor project settings for key_bits so 32-bit perf wins are opt-in via
    // project.godot (gpu_sorting/key_bits=32 or 64). The instance pipeline
    // sorts globally by depth (no tile prefix), so tile_bits=0 and the depth
    // half spans the full key width.
    SortKeyConfig sort_key_config = SortKeyConfig::from_settings();
    sort_key_config.tile_bits = 0;
    sort_key_config.depth_bits = sort_key_config.key_bits;
    // 32-bit depth-only keys MUST have tie-break to avoid flicker on coplanar
    // splats (the 16/16 split in tile_binning.glsl gs_pack_sort_key handles
    // this; without enable_tie_breaker the radix sort assumes stable input
    // order, which the GPU atomic-emit path does not provide). 64-bit keys
    // have plenty of bits for tie-break unconditionally.
    sort_key_config.enable_tie_breaker = (sort_key_config.key_bits == 32);
    return sort_key_config;
}

bool GPUSortingPipeline::estimate_buffer_bytes(uint32_t p_capacity, uint64_t &r_bytes) const {
    r_bytes = 0;
    const uint64_t padded = GaussianSplatting::get_sort_padding(MAX(p_capacity, 1u)).padded_elements;
    uint64_t current = 0;
    const bool known = get_allocated_buffer_bytes(current);
    const uint64_t current_capacity = MAX<uint64_t>(get_max_elements(), sort_buffer_capacity);
    if (!known || current_capacity == 0 || current == 0) {
        // No sorter yet: keys (8 B), indices (4 B) and a radix sorter's ping-pong copies of both, per padded element.
        r_bytes = padded * 24u;
        return true;
    }
    r_bytes = (current * padded + current_capacity - 1u) / current_capacity;
    return true;
}

bool GPUSortingPipeline::rebuild_sorter_beside(uint32_t p_capacity) {
    if (!rd || !initialized) { return false; }
    RouteRetireScope retire_scope(rd, retired_buffer_bytes, retire_scope_depth, [this]() { return _route_live_bytes(); });
    const uint32_t capacity = MAX(p_capacity, 1u);
    // The new sorter first: the current one keeps sorting if this fails.
    Ref<IGPUSorter> new_sorter = GPUSorterFactory::create_sorter(forced_sort_algorithm, rd, capacity, _instance_sort_key_config());
    if (!new_sorter.is_valid()) {
        GS_LOG_ERROR_DEFAULT(vformat("[GPUSortingPipeline] Failed to create a GPU sorter next to the current one (requested=%s)",
                _sort_algorithm_label(forced_sort_algorithm)));
        return false;
    }
    RID new_keys, new_indices;
    uint32_t new_capacity = 0;
    Vector<uint8_t> new_key_bytes, new_index_bytes;
    if (manage_buffers) {
        // The sizing ensure_buffers() applies: the padded requirement, at most the sorter's capacity.
        uint32_t padded_required = next_power_of_2(capacity);
        if (padded_required == 0) { padded_required = capacity; }
        new_capacity = MAX(1u, MIN(padded_required, new_sorter->get_max_elements() > 0 ? new_sorter->get_max_elements() : padded_required));
        if (!_resize_sort_byte_vectors(new_key_bytes, new_index_bytes, new_capacity, _get_sort_key_stride_bytes(), "rebuild_sorter_beside")) {
            new_sorter->shutdown();
            return false;
        }
        uint32_t *indices = reinterpret_cast<uint32_t *>(new_index_bytes.ptrw());
        for (uint32_t i = 0; i < new_capacity; i++) { indices[i] = i; }
        new_keys = rd->storage_buffer_create(new_key_bytes.size(), new_key_bytes);
        new_indices = new_keys.is_valid() ? rd->storage_buffer_create(new_index_bytes.size(), new_index_bytes) : RID();
        ++sort_buffer_allocations;
        if (!new_keys.is_valid() || !new_indices.is_valid()) {
            if (new_keys.is_valid()) { _free_owned_resource(rd, new_keys); }
            if (new_indices.is_valid()) { _free_owned_resource(rd, new_indices); }
            new_sorter->shutdown();
            GS_LOG_WARN_DEFAULT("[GPUSortingPipeline] Sort buffers next to the current ones could not be allocated; the current ones stay");
            return false;
        }
    }
    // Both exist: retire the old ones (RD frees them once no frame in flight uses them) and install the new ones.
    if (gpu_sorter.is_valid()) {
        gpu_sorter->shutdown();
    }
    gpu_sorter = new_sorter;
    sorter_needs_rebuild = false;
    ++sorter_rebuilds;
    if (manage_buffers) {
        release_buffers(); // The old sort buffers and every pipeline/uniform set bound to them, as rebuild_sorter() does.
        sort_resource_device = rd;
        sort_buffer_capacity = new_capacity;
        sort_key_bytes = new_key_bytes;
        sort_index_bytes = new_index_bytes;
        sort_keys_buffer = new_keys;
        rd->set_resource_name(sort_keys_buffer, "GS_GPUSortingPipeline_SortKeysBuffer");
        _track_resource(sort_keys_buffer, rd, true, "sort_keys_buffer");
        sort_indices_buffer = new_indices;
        rd->set_resource_name(sort_indices_buffer, "GS_GPUSortingPipeline_SortIndicesBuffer");
        _track_resource(sort_indices_buffer, rd, true, "sort_indices_buffer");
    }
    GS_LOG_GPU_SORT_DEBUG(vformat("[GPUSortingPipeline] Sorter rebuilt next to the old one: algorithm=%s capacity=%d",
            gpu_sorter->get_algorithm_name(), capacity));
    return true;
}

void GPUSortingPipeline::rebuild_sorter(uint32_t p_capacity) {
    if (!rd) {
        sorter_needs_rebuild = false;
        return;
    }
    RouteRetireScope retire_scope(rd, retired_buffer_bytes, retire_scope_depth, [this]() { return _route_live_bytes(); });

    if (!sorter_needs_rebuild && gpu_sorter.is_valid() && gpu_sorter->get_max_elements() >= p_capacity) {
        return;
    }

    uint32_t capacity = MAX(p_capacity, (uint32_t)1);

    if (gpu_sorter.is_valid()) {
        gpu_sorter->shutdown();
        gpu_sorter.unref();
    }

    Ref<IGPUSorter> new_sorter = GPUSorterFactory::create_sorter(forced_sort_algorithm, rd, capacity, _instance_sort_key_config());
    if (!new_sorter.is_valid()) {
        GS_LOG_ERROR_DEFAULT(vformat("[GPUSortingPipeline] Failed to create GPU sorter (requested=%s)",
                _sort_algorithm_label(forced_sort_algorithm)));
        sorter_needs_rebuild = false;
        return;
    }

    gpu_sorter = new_sorter;
    sorter_needs_rebuild = false;
    ++sorter_rebuilds; // PR-11a-3c2: render stat gpu_sorter_rebuilds counts sorters actually created.

    if (manage_buffers) {
        // Reallocate buffers to match new sorter capacity
        release_buffers();
        ensure_buffers(gpu_sorter->get_max_elements());
    }

    GS_LOG_GPU_SORT_DEBUG(vformat("[GPUSortingPipeline] Sorter rebuilt: algorithm=%s requested=%s capacity=%d",
            gpu_sorter->get_algorithm_name(),
            _sort_algorithm_label(forced_sort_algorithm),
            capacity));
}

Ref<IGPUSorter> GPUSortingPipeline::rebuild_sorter_if_needed(RenderingDevice *p_device, uint32_t p_capacity, bool p_needs_rebuild) {
    if (!p_device) {
        sorter_needs_rebuild = false;
        return gpu_sorter;
    }

    uint32_t capacity = MAX(p_capacity, 1u);
    if (!initialized || rd != p_device) {
        initialize(p_device, capacity);
    }

    if (p_needs_rebuild) {
        sorter_needs_rebuild = true;
    }

    if (!sorter_needs_rebuild && gpu_sorter.is_valid() && gpu_sorter->get_max_elements() >= capacity) {
        return gpu_sorter;
    }

    rebuild_sorter(capacity);
    return gpu_sorter;
}

String GPUSortingPipeline::get_algorithm_name() const {
    if (gpu_sorter.is_valid()) {
        return gpu_sorter->get_algorithm_name();
    }
    return String();
}

uint32_t GPUSortingPipeline::get_max_elements() const {
    if (gpu_sorter.is_valid()) {
        return gpu_sorter->get_max_elements();
    }
    return 0;
}

uint32_t GPUSortingPipeline::get_instance_sorter_capacity() const {
    return gpu_sorter.is_valid() ? gpu_sorter->get_max_elements()
            : (last_fallback_sorter_valid ? last_fallback_sorter_max_elements : 0);
}

void GPUSortingPipeline::release_buffers() {
    RenderingDevice *resource_device = sort_resource_device ? sort_resource_device : rd;
    RouteRetireScope retire_scope(resource_device, retired_buffer_bytes, retire_scope_depth, [this]() { return _route_live_bytes(); });

    if (sort_keys_buffer.is_valid()) {
        if (!sort_keys_external) {
            _free_owned_resource(resource_device, sort_keys_buffer);
        } else {
            _forget_resource(sort_keys_buffer);
            sort_keys_buffer = RID();
        }
    }
    if (sort_indices_buffer.is_valid()) {
        if (!sort_indices_external) {
            _free_owned_resource(resource_device, sort_indices_buffer);
        } else {
            _forget_resource(sort_indices_buffer);
            sort_indices_buffer = RID();
        }
    }

    _free_owned_resource(resource_device, culled_position_buffer);
    _free_owned_resource(resource_device, depth_uniform_set, true);
    _free_owned_resource(resource_device, depth_compute_pipeline, true);
    _free_owned_resource(resource_device, depth_compute_shader);
    _free_owned_resource(instance_count_resource_device ? instance_count_resource_device : resource_device, instance_count_uniform_set, true);
    _free_owned_resource(instance_count_resource_device ? instance_count_resource_device : resource_device, instance_count_clamp_pipeline, true);
    _free_owned_resource(instance_count_resource_device ? instance_count_resource_device : resource_device, instance_count_clamp_shader);
    _free_owned_resource(instance_chunk_dispatch_resource_device ? instance_chunk_dispatch_resource_device : resource_device, instance_chunk_dispatch_uniform_set, true);
    _free_owned_resource(instance_chunk_dispatch_resource_device ? instance_chunk_dispatch_resource_device : resource_device, instance_chunk_dispatch_pipeline, true);
    _free_owned_resource(instance_chunk_dispatch_resource_device ? instance_chunk_dispatch_resource_device : resource_device, instance_chunk_dispatch_shader);
    _free_owned_resource(instance_resource_device ? instance_resource_device : resource_device, instance_param_buffer);
    _free_owned_resource(resource_device, gather_positions_pipeline, true);
    _free_owned_resource(resource_device, gather_positions_shader);
    _free_owned_resource(resource_device, gather_uniform_set, true);
    _free_owned_resource(resource_device, local_depth_keys_buffer);
    _free_owned_resource(resource_device, local_splat_indices_buffer);
    _free_owned_resource(resource_device, local_visible_indices_buffer);
    _free_owned_resource(remap_resource_device, remap_uniform_set, true);
    _free_owned_resource(remap_resource_device, remap_compute_pipeline, true);
    _free_owned_resource(remap_resource_device, remap_compute_shader);

    sort_buffer_capacity = 0;
    local_sort_buffer_capacity = 0;
    culled_position_capacity = 0;
    sort_key_bytes.clear();
    sort_index_bytes.clear();
    culled_position_bytes.clear();
    instance_param_cache.clear();
    instance_param_cache_valid = false;
    sort_keys_external = false;
    sort_indices_external = false;

    sort_resource_device = nullptr;
    remap_resource_device = nullptr;
    instance_resource_device = nullptr;
    instance_count_resource_device = nullptr;
    instance_chunk_dispatch_resource_device = nullptr;
    _reset_instance_count_readback_state(true);
}

void GPUSortingPipeline::ensure_buffers(uint32_t p_required_elements) {
    RouteRetireScope retire_scope(rd, retired_buffer_bytes, retire_scope_depth, [this]() { return _route_live_bytes(); });
    if (!manage_buffers) {
        return;
    }
    if (!rd) {
        return;
    }

    // Pad to power of two
    uint32_t padded_required = 1;
    if (p_required_elements > 0) {
        padded_required = 1;
        while (padded_required < p_required_elements) {
            padded_required <<= 1;
            if (padded_required == 0) {
                padded_required = p_required_elements;
                break;
            }
        }
    }

    uint32_t sorter_capacity = 0;
    if (gpu_sorter.is_valid() && gpu_sorter->get_max_elements() > 0) {
        sorter_capacity = gpu_sorter->get_max_elements();
    }

    uint32_t max_elements = padded_required;
    if (sorter_capacity > 0) {
        max_elements = MIN(padded_required, sorter_capacity);
    }

    if (max_elements == 0) {
        max_elements = padded_required > 0 ? padded_required : 1;
    }

    uint32_t desired_capacity = MIN(MAX(padded_required, (uint32_t)1), max_elements);
    if (desired_capacity == 0) {
        desired_capacity = 1;
    }

    // Handle external buffer transitions
    if (sort_keys_external) {
        _forget_resource(sort_keys_buffer);
        sort_keys_buffer = RID();
        sort_keys_external = false;
    }
    if (sort_indices_external) {
        _forget_resource(sort_indices_buffer);
        sort_indices_buffer = RID();
        sort_indices_external = false;
    }

    // Check if existing buffers are sufficient
	if (sort_keys_buffer.is_valid() && sort_indices_buffer.is_valid() && sort_buffer_capacity >= desired_capacity) {
		uint32_t target_capacity = sort_buffer_capacity;
		uint32_t key_stride_bytes = _get_sort_key_stride_bytes();
		if (!_resize_sort_byte_vectors(sort_key_bytes, sort_index_bytes, target_capacity, key_stride_bytes, "ensure_buffers(reuse)")) {
			GS_LOG_WARN_DEFAULT("[GPUSortingPipeline] Rejecting unsafe sort buffer resize while reusing existing buffers");
			release_buffers();
			return;
		}
		return;
	}

    // Free old buffers
    if (sort_keys_buffer.is_valid()) {
        _free_owned_resource(nullptr, sort_keys_buffer);
    }
    if (sort_indices_buffer.is_valid()) {
        _free_owned_resource(nullptr, sort_indices_buffer);
    }

	// Allocate new buffers
	sort_buffer_capacity = desired_capacity;
	uint32_t key_stride_bytes = _get_sort_key_stride_bytes();
	if (!_resize_sort_byte_vectors(sort_key_bytes, sort_index_bytes, sort_buffer_capacity, key_stride_bytes, "ensure_buffers(allocate)")) {
		GS_LOG_WARN_DEFAULT("[GPUSortingPipeline] Rejecting unsafe sort buffer allocation request");
		release_buffers();
		return;
	}

    // Initialize sort_index_bytes with identity indices [0, 1, 2, ..., N-1]
    // This ensures valid indices before any sort completes
    uint32_t *indices = reinterpret_cast<uint32_t *>(sort_index_bytes.ptrw());
    for (uint32_t i = 0; i < sort_buffer_capacity; i++) {
        indices[i] = i;
    }

    ++sort_buffer_allocations; // PR-11a-3c2 review LOW-2: render stat gpu_sort_buffer_allocations.
    sort_resource_device = rd;
    sort_keys_buffer = rd->storage_buffer_create(sort_key_bytes.size(), sort_key_bytes);
    rd->set_resource_name(sort_keys_buffer, "GS_GPUSortingPipeline_SortKeysBuffer");
    _track_resource(sort_keys_buffer, rd, true, "sort_keys_buffer");
    sort_indices_buffer = rd->storage_buffer_create(sort_index_bytes.size(), sort_index_bytes);
    rd->set_resource_name(sort_indices_buffer, "GS_GPUSortingPipeline_SortIndicesBuffer");
    _track_resource(sort_indices_buffer, rd, true, "sort_indices_buffer");

    if (!sort_keys_buffer.is_valid() || !sort_indices_buffer.is_valid()) {
        GS_LOG_WARN_DEFAULT("[GPUSortingPipeline] Failed to allocate sorting buffers");
        release_buffers();
    }
}

bool GPUSortingPipeline::_publish_sorted_results(const Vector<uint8_t> &p_sorted_index_bytes) {
    if (!sort_result_sink) {
        return false;
    }
    if (sort_readback_state.expected_count == 0) {
        return false;
    }

    const uint32_t available_splats = sort_readback_state.expected_count;
    const uint32_t expected_bytes = available_splats * sizeof(uint32_t);
    if (static_cast<uint32_t>(p_sorted_index_bytes.size()) < expected_bytes) {
        GS_LOG_WARN_DEFAULT("[GPU Sort] Async readback returned insufficient sorted indices");
        return false;
    }

    const uint32_t *sorted_order = reinterpret_cast<const uint32_t *>(p_sorted_index_bytes.ptr());

    // BUF-3 optimization: Read from snapshot indices instead of copied arrays.
    // The sorted_order tells us for each output position which input position to read from.
    // We only snapshotted the indices; distances/importance are not needed for sorting.
    const uint32_t snapshot_count = static_cast<uint32_t>(sort_readback_state.snapshot_indices.size());
    Vector<uint32_t> resolved_indices;
    // #794: the reorder loop is bounded by available_splats, not by
    // resolved_indices.size(), so an ignored resize failure would write past the end
    // and hard-trap. Fail closed the same way the insufficient-readback branch above
    // does -- return false and publish nothing, so no consumer sees a partial
    // permutation (which would silently mis-order the frame rather than skip it).
    if (!gs_resize_or_fail(resolved_indices, (int64_t)available_splats,
                "GpuSortingPipeline::resolve_async_sorted_indices")) {
        return false;
    }

    // BUF-3: Only reorder the indices using the sorted permutation.
    // Distances and importance weights are not used by the rendering path after sorting,
    // so we skip copying them entirely. If they're needed later, they can be recomputed.
    for (uint32_t i = 0; i < available_splats; i++) {
        uint32_t src = sorted_order[i];
        if (src >= snapshot_count) {
            src = snapshot_count > 0 ? (snapshot_count - 1) : 0;
        }
        resolved_indices.write[i] = sort_readback_state.snapshot_indices[src];
    }

    SortPublicationPayload payload;
    payload.sorted_indices = std::move(resolved_indices);
    payload.sort_indices_buffer = sort_indices_buffer;
    payload.default_device = sort_resource_device ? sort_resource_device : rd;
    sort_result_sink->publish_sorted_indices(payload);

    // BUF-3: Clear snapshot after use
    sort_readback_state.snapshot_indices.clear();
    return true;
}

void GPUSortingPipeline::_on_sort_readback(const Vector<uint8_t> &p_data, int64_t p_generation) {
    if (!sort_result_sink || !sort_readback_state.pending || p_generation != (int64_t)sort_readback_state.generation) {
        return;
    }

    sort_readback_state.pending = false;
    _publish_sorted_results(p_data);
}

void GPUSortingPipeline::_note_instance_count_overflow(uint32_t p_frame_counter) {
    // C4b / exit criterion G4 ("no silent degradation"): the instance-count clamp raised its
    // overflow_flag (the visible splat count exceeded the sort/dispatch capacity and was
    // clamped, so some splats are not sorted or rendered). Count + WARN exactly once per
    // production frame: the SAME frame can be sampled by the sync bootstrap/recovery path AND
    // then fall through to the async readback (accepted because request_frame ==
    // last_instance_count.frame), which would otherwise double-count one frame.
    if (instance_overflow_frame_valid && p_frame_counter == last_instance_overflow_frame) {
        return;
    }
    instance_overflow_frame_valid = true;
    last_instance_overflow_frame = p_frame_counter;
    WARN_PRINT_ONCE("[GPU Sort] Instance-count overflow: the visible splat count exceeded the "
            "sort/dispatch capacity and was clamped; some splats will not be sorted or rendered. "
            "Increase the sort element capacity or reduce the visible splat count. Shown once; "
            "see the instance_count_overflow_events counter for the running total.");
    instance_count_overflow_events++;
}

void GPUSortingPipeline::_on_instance_count_readback(const Vector<uint8_t> &p_data, int64_t p_generation) {
    if (!instance_count_readback_state.pending ||
            p_generation != (int64_t)instance_count_readback_state.generation) {
        return;
    }
    const uint32_t request_frame = instance_count_readback_state.pending_frame_counter;
    instance_count_readback_state.pending = false;
    instance_count_readback_state.pending_frame_counter = 0;
    if (request_frame < last_instance_count.frame) {
        return;
    }
    if (p_data.size() < static_cast<int>(sizeof(GaussianSplatting::IndirectDispatchLayout))) {
        return;
    }
    const auto *indirect =
            reinterpret_cast<const GaussianSplatting::IndirectDispatchLayout *>(p_data.ptr());
    if (!last_instance_count.accept(indirect->element_count, request_frame)) {
        return;
    }
    if (indirect->overflow_flag != 0u) {
        _note_instance_count_overflow(request_frame);
    }
    if (GaussianSplatting::debug_trace_is_enabled()) {
        GaussianSplatting::debug_trace_record_instance_counts(
                indirect->element_count, indirect->unclamped_total, indirect->overflow_flag);
        GaussianSplatting::debug_trace_record_event("sort",
                vformat("InstancePipeline async counts: clamped=%d raw=%d overflow=%d",
                        indirect->element_count, indirect->unclamped_total, indirect->overflow_flag),
                false);
    }
}

void GPUSortingPipeline::_reset_instance_count_readback_state(bool p_reset_bootstrap_attempted) {
    instance_count_readback_state.pending = false;
    instance_count_readback_state.generation++;
    instance_count_readback_state.pending_frame_counter = 0;
    // C4b (G4): a reset implies the sticky overflow_flag's buffer is being (re)created or the
    // async cadence is being re-armed, so the next clamp must RESET the sticky accumulation
    // rather than accumulate onto a stale/uninitialized value.
    instance_overflow_reset_pending = true;
    if (p_reset_bootstrap_attempted) {
        instance_count_readback_state.bootstrap_sync_attempted = false;
    }
}

bool GPUSortingPipeline::_capture_instance_count_sync(RenderingDevice *p_device, RID p_buffer,
        uint32_t p_frame_counter, uint32_t p_safe_visible_max, uint32_t *r_resolved_visible) {
    if (!p_device || !p_buffer.is_valid()) {
        return false;
    }

    // Never read back with buffer_get_data directly here. This runs after
    // _sort_instance_pipeline's same-device submit and after the sorter's own
    // submits; on a local RenderingDevice a submission left in flight would put the
    // device in a state where this stall (_flush_and_stall_for_all_frames() ->
    // _end_frame()) re-ends an already-ended command buffer and draw graph, which is
    // the crash this function was waived for. safe_buffer_get_data settles the
    // device first, so the guarantee holds even if a submit site regresses.
    // See sync_policy.h and #685.
    Vector<uint8_t> count_data = gs_device_utils::safe_buffer_get_data(
            p_device, p_buffer, 0, sizeof(GaussianSplatting::IndirectDispatchLayout));
    if (count_data.size() < static_cast<int>(sizeof(GaussianSplatting::IndirectDispatchLayout))) {
        return false;
    }

    const auto *indirect =
            reinterpret_cast<const GaussianSplatting::IndirectDispatchLayout *>(count_data.ptr());
    // A synchronous capture is authoritative for this pass, as before.
    last_instance_count = {};
    last_instance_count.accept(indirect->element_count, p_frame_counter);
    if (indirect->overflow_flag != 0u) {
        _note_instance_count_overflow(p_frame_counter);
    }
    // C4b (G4): this sync read consumed the sticky overflow_flag, so the next clamp must reset
    // its accumulation (mirrors the async enqueue below). Prevents a later async readback from
    // re-reporting the same sticky episode.
    instance_overflow_reset_pending = true;
    if (r_resolved_visible) {
        *r_resolved_visible = MIN(indirect->element_count, p_safe_visible_max);
    }
    return true;
}

Error GPUSortingPipeline::_enqueue_instance_count_readback(
        RenderingDevice *p_device, RID p_buffer, uint32_t p_frame_counter) {
    ERR_FAIL_COND_V(p_device == nullptr, ERR_INVALID_PARAMETER);
    ERR_FAIL_COND_V(!p_buffer.is_valid(), ERR_INVALID_PARAMETER);
    ERR_FAIL_COND_V(instance_count_readback_state.pending, ERR_BUSY);

    instance_count_readback_state.pending = true;
    instance_count_readback_state.generation++;
    instance_count_readback_state.pending_frame_counter = p_frame_counter;
    const int64_t readback_generation = int64_t(instance_count_readback_state.generation);
    Callable count_callback =
            callable_mp(this, &GPUSortingPipeline::_on_instance_count_readback).bind(readback_generation);
    const Error count_err = p_device->buffer_get_data_async(
            p_buffer, count_callback, 0, sizeof(GaussianSplatting::IndirectDispatchLayout));
    if (count_err != OK) {
        instance_count_readback_state.pending = false;
        instance_count_readback_state.pending_frame_counter = 0;
        return count_err;
    }

    // C4b (G4): the copy above samples the sticky overflow_flag for this frame's clamp output.
    // The copy is GPU-ordered before the next frame's clamp, so requesting a reset now (applied
    // by the next clamp) clears only the value this copy captured -- a clamp on any intervening
    // skipped frame accumulates into the flag and is caught by the following enqueue.
    instance_overflow_reset_pending = true;
    gs_device_utils::safe_submit(p_device);
    return OK;
}

SortBufferHandles GPUSortingPipeline::get_buffer_handles() const {
    SortBufferHandles handles;
    handles.keys_buffer = sort_keys_buffer;
    handles.indices_buffer = sort_indices_buffer;
    handles.capacity = sort_buffer_capacity;
    handles.valid = sort_keys_buffer.is_valid() && sort_indices_buffer.is_valid();
    return handles;
}

void GPUSortingPipeline::release_sort_buffers() {
    if (!sort_buffer_host_context) {
        return;
    }

    if (is_managing_buffers()) {
        release_buffers();
    } else {
        RenderingDevice *resource_device = sort_resource_device ? sort_resource_device : rd;

        if (sort_keys_buffer.is_valid()) {
            if (sort_keys_external) {
                _forget_resource(sort_keys_buffer);
                sort_keys_buffer = RID();
            } else {
                _free_owned_resource(resource_device, sort_keys_buffer);
            }
        }
        if (sort_indices_buffer.is_valid()) {
            if (sort_indices_external) {
                _forget_resource(sort_indices_buffer);
                sort_indices_buffer = RID();
            } else {
                _free_owned_resource(resource_device, sort_indices_buffer);
            }
        }

        _free_owned_resource(resource_device, culled_position_buffer);
        _free_owned_resource(resource_device, local_depth_keys_buffer);
        _free_owned_resource(resource_device, local_splat_indices_buffer);
        _free_owned_resource(resource_device, local_visible_indices_buffer);
        _free_owned_resource(resource_device, depth_uniform_set, true);
        _free_owned_resource(resource_device, depth_compute_pipeline, true);
        _free_owned_resource(resource_device, depth_compute_shader);
        _free_owned_resource(resource_device, gather_uniform_set, true);
        _free_owned_resource(resource_device, gather_positions_pipeline, true);
        _free_owned_resource(resource_device, gather_positions_shader);
        _free_owned_resource(remap_resource_device, remap_uniform_set, true);
        _free_owned_resource(remap_resource_device, remap_compute_pipeline, true);
        _free_owned_resource(remap_resource_device, remap_compute_shader);

        sort_keys_buffer = RID();
        sort_indices_buffer = RID();
        culled_position_buffer = RID();
        local_depth_keys_buffer = RID();
        local_splat_indices_buffer = RID();
        local_visible_indices_buffer = RID();
        depth_uniform_set = RID();
        depth_compute_pipeline = RID();
        depth_compute_shader = RID();
        gather_uniform_set = RID();
        gather_positions_pipeline = RID();
        gather_positions_shader = RID();
        remap_uniform_set = RID();
        remap_compute_pipeline = RID();
        remap_compute_shader = RID();
        sort_buffer_capacity = 0;
        culled_position_capacity = 0;
        local_sort_buffer_capacity = 0;
        sort_key_bytes.clear();
        sort_index_bytes.clear();
        sort_keys_external = false;
        sort_indices_external = false;

        sort_resource_device = nullptr;
        remap_resource_device = nullptr;
    }
    sort_buffer_host_context->clear_sort_buffer_binding_state();
}

void GPUSortingPipeline::set_external_sort_indices(RID p_buffer, RenderingDevice *p_device) {
    RenderingDevice *new_owner = p_device;
    if (p_buffer.is_valid()) {
        if (device_manager.is_valid()) {
            new_owner = device_manager->get_resource_owner(p_buffer, new_owner ? new_owner : rd);
        } else if (!new_owner) {
            new_owner = rd;
        }
        ERR_FAIL_NULL_MSG(new_owner,
                vformat("[GPUSortingPipeline] Missing owner device for external sort index buffer RID %s",
                        String::num_uint64(p_buffer.get_id())));
    }

    if (sort_indices_buffer.is_valid() && sort_indices_buffer == p_buffer && !sort_indices_external) {
        // Keep owned semantics when caller reuses a pipeline-owned buffer RID.
        return;
    }

    if (sort_indices_buffer.is_valid() && sort_indices_buffer != p_buffer) {
        if (sort_indices_external) {
            _forget_resource(sort_indices_buffer);
        } else {
            RenderingDevice *fallback_device = sort_resource_device ? sort_resource_device : (p_device ? p_device : rd);
            _free_owned_resource(fallback_device, sort_indices_buffer);
        }
    }

    sort_indices_buffer = p_buffer;
    sort_indices_external = p_buffer.is_valid();
    if (sort_indices_external) {
        sort_resource_device = new_owner;
        _track_resource(p_buffer, new_owner, false, "external_sort_indices");
    }
}

void GPUSortingPipeline::clear_external_sort_indices() {
    if (sort_indices_external && sort_indices_buffer.is_valid()) {
        _forget_resource(sort_indices_buffer);
    }
    sort_indices_buffer = RID();
    sort_indices_external = false;
}

void GPUSortingPipeline::set_instance_pipeline_inputs(const InstancePipelineInputs &p_inputs) {
    instance_inputs = p_inputs;
    instance_inputs_valid = true;
}

void GPUSortingPipeline::clear_instance_pipeline_inputs() {
    instance_inputs = InstancePipelineInputs();
    instance_inputs_valid = false;
    last_instance_count = {};
    last_published_instance_count_source_frame = -1;
    _reset_instance_count_readback_state(true);
}

void GPUSortingPipeline::ensure_sort_buffers(uint32_t p_required_elements) {
    if (!sort_buffer_host_context) {
        return;
    }

    if (!sort_buffer_host_context->ensure_sort_rendering_device("ensure_sort_buffers")) {
        return;
    }

    const bool pipeline_manages_buffers = is_managing_buffers();

    if (!rd && sort_buffer_host_context->get_sort_rendering_device()) {
        rd = sort_buffer_host_context->get_sort_rendering_device();
    }

    GaussianSplatting::SortPaddingInfo padding = GaussianSplatting::get_sort_padding(p_required_elements);
    uint32_t padded_required = padding.padded_elements;

    uint32_t sorter_capacity = 0;
    if (gpu_sorter.is_valid() && gpu_sorter->get_max_elements() > 0) {
        sorter_capacity = gpu_sorter->get_max_elements();
    }

    uint32_t max_elements = padded_required;
    if (sorter_capacity > 0) {
        max_elements = MIN(padded_required, sorter_capacity);
    }

    if (max_elements == 0) {
        max_elements = padded_required > 0 ? padded_required : 1;
    }

    uint32_t desired_capacity = MIN(MAX(padded_required, (uint32_t)1), max_elements);
    if (desired_capacity == 0) {
        desired_capacity = 1;
    }

    if (sort_keys_external || sort_indices_external) {
        RenderingDevice *fallback_device = sort_resource_device ? sort_resource_device : rd;
        if (sort_keys_buffer.is_valid()) {
            if (sort_keys_external) {
                _forget_resource(sort_keys_buffer);
                sort_keys_buffer = RID();
            } else {
                _free_owned_resource(fallback_device, sort_keys_buffer);
            }
        }
        if (sort_indices_buffer.is_valid()) {
            if (sort_indices_external) {
                _forget_resource(sort_indices_buffer);
                sort_indices_buffer = RID();
            } else {
                _free_owned_resource(fallback_device, sort_indices_buffer);
            }
        }
        sort_keys_external = false;
        sort_indices_external = false;
    }

    if (pipeline_manages_buffers) {
        if (!is_initialized() && rd) {
            initialize(rd, desired_capacity);
        }
        ensure_buffers(desired_capacity);
    } else if (rd) {
        ensure_buffers(desired_capacity);
    }

    if (!sort_keys_buffer.is_valid() || !sort_indices_buffer.is_valid()) {
        GS_LOG_WARN_DEFAULT("[GPU Sort] Failed to allocate sorting buffers");
        release_sort_buffers();
        return;
    }

    const uint32_t effective_capacity = sort_buffer_capacity > 0 ? sort_buffer_capacity : desired_capacity;
    sort_buffer_host_context->set_sort_buffer_binding_state(false, false, pipeline_manages_buffers, effective_capacity);

	uint32_t cpu_capacity = MIN(padded_required, effective_capacity);
	uint32_t key_stride_bytes = _get_sort_key_stride_bytes();
	if (!_resize_sort_byte_vectors(sort_key_bytes, sort_index_bytes, cpu_capacity, key_stride_bytes, "ensure_sort_buffers(local/local)")) {
		GS_LOG_WARN_DEFAULT("[GPU Sort] Failed to size local sort CPU buffers");
		release_sort_buffers();
		return;
	}
	if (!sort_buffer_host_context->resize_sort_state_byte_vectors(cpu_capacity, key_stride_bytes, "ensure_sort_buffers(local/state)")) {
		GS_LOG_WARN_DEFAULT("[GPU Sort] Failed to size renderer sort CPU buffers");
		release_sort_buffers();
		return;
	}
}

void GPUSortingPipeline::ensure_depth_resources(RenderingDevice *p_device) {
    RenderingDevice *device = p_device ? p_device : rd;
    if (!device) {
        return;
    }

    GaussianSplatting::ComputeInfrastructure::StageResult capability =
            GaussianSplatting::ComputeInfrastructure::check_compute_capabilities(
                    device, "GPUSort.Depth.CapabilityGate");
    if (!capability.ok()) {
        last_compute_error = _format_stage_failure_with_fallback(capability, true, true);
        GS_LOG_WARN_DEFAULT(last_compute_error);
        return;
    }

    const bool quantized_storage = g_quantization_config.per_chunk_quantization;
    bool identity_variant_changed = false;
#ifdef TESTS_ENABLED
    identity_variant_changed = depth_game_shader_variant != GSSplatIdentityTestControl::shader_variant() ||
            depth_sort_order_shader_variant != GSSortOrderTestControl::depth_shader_variant();
#endif
    if (depth_compute_shader.is_valid() && (quantized_storage != depth_quantization_enabled || instance_inputs.hlod_relative != depth_hlod_relative_enabled || identity_variant_changed)) {
        RenderingDevice *resource_device = sort_resource_device ? sort_resource_device : device;
        _free_owned_resource(resource_device, depth_uniform_set, true);
        _free_owned_resource(resource_device, depth_compute_pipeline, true);
        _free_owned_resource(resource_device, depth_compute_shader);
        depth_uniform_set = RID();
        depth_compute_pipeline = RID();
        depth_compute_shader = RID();
    }
    depth_quantization_enabled = quantized_storage;
    depth_hlod_relative_enabled = instance_inputs.hlod_relative;
#ifdef TESTS_ENABLED
    depth_address_identity_enabled = GSSplatIdentityTestControl::get_force_address_keying();
    depth_game_shader_variant = GSSplatIdentityTestControl::shader_variant();
    depth_sort_order_shader_variant = GSSortOrderTestControl::depth_shader_variant();
#endif

    if (!depth_compute_shader.is_valid()) {
        ++depth_shader_creations; // PR-11a-3c2 review LOW-2: render stat gpu_sort_depth_shader_creations.
        static DepthComputeShaderRD depth_shader_source;
        static std::once_flag depth_shader_once;

        std::call_once(depth_shader_once, []() {
            depth_shader_source.~DepthComputeShaderRD();
            new (&depth_shader_source) DepthComputeShaderRD();
            Vector<String> versions;
            versions.push_back("");
            depth_shader_source.initialize(versions);
        });

        RID depth_shader_version = depth_shader_source.version_create();
        if (!depth_shader_version.is_valid()) {
            GS_LOG_WARN_DEFAULT("[GPUSortingPipeline] Failed to create depth compute shader version");
            return;
        }

        RS::ShaderNativeSourceCode native_source = depth_shader_source.version_get_native_source_code(depth_shader_version);
        depth_shader_source.version_free(depth_shader_version);

        if (native_source.versions.is_empty() || native_source.versions[0].stages.is_empty()) {
            GS_LOG_WARN_DEFAULT("[GPUSortingPipeline] Embedded depth compute shader missing source");
            return;
        }

        String compute_source;
        const RS::ShaderNativeSourceCode::Version &version = native_source.versions[0];
        for (int i = 0; i < version.stages.size(); i++) {
            if (version.stages[i].name == "compute") {
                compute_source = version.stages[i].code;
                break;
            }
        }

        if (compute_source.is_empty()) {
            GS_LOG_WARN_DEFAULT("[GPUSortingPipeline] Embedded depth compute shader missing compute stage");
            return;
        }

        compute_source = _inject_sort_pad_depth_define(compute_source);
        compute_source = _inject_quantization_define(compute_source, quantized_storage);
#ifdef TESTS_ENABLED
        {
            const int version_end = compute_source.find("\n", compute_source.find("#version"));
            if (version_end < 0) { last_compute_error = "Identity control depth source lacks version"; return; }
            compute_source = compute_source.insert(version_end + 1,
                    GSSplatIdentityTestControl::shader_defines() + GSSortOrderTestControl::depth_shader_defines());
        }
#endif
        if (depth_hlod_relative_enabled) {
            const int version_end = compute_source.find("\n", compute_source.find("#version"));
            if (version_end < 0) { last_compute_error = "HLOD depth source lacks version"; return; }
            compute_source = compute_source.insert(version_end + 1, "#define GS_HLOD_RELATIVE_PAYLOAD 1\n");
        }

        GaussianSplatting::ComputeInfrastructure::StageResult compile_result =
                GaussianSplatting::ComputeInfrastructure::compile_compute_shader_from_source(
                        device, "GPUSort.Depth.ShaderCompile", compute_source,
                        "GaussianDepthCompute", depth_compute_shader);
        if (!compile_result.ok()) {
            last_compute_error = _format_stage_failure_with_fallback(compile_result, true, true);
            GS_LOG_WARN_DEFAULT(last_compute_error);
            return;
        }

        _track_resource(depth_compute_shader, device, true, "depth_compute_shader");
        sort_resource_device = device;
    }

    if (!depth_compute_pipeline.is_valid() && depth_compute_shader.is_valid()) {
        GaussianSplatting::ComputeInfrastructure::StageResult pipeline_result =
                GaussianSplatting::ComputeInfrastructure::create_pipeline_checked(
                        device, depth_compute_shader, "GPUSort.Depth.PipelineCreate", depth_compute_pipeline);
        if (!pipeline_result.ok()) {
            last_compute_error = _format_stage_failure_with_fallback(pipeline_result, true, true);
            GS_LOG_WARN_DEFAULT(last_compute_error);
            return;
        }
        _track_resource(depth_compute_pipeline, device, true, "depth_compute_pipeline");
        sort_resource_device = device;
    }

    last_compute_error = String();
}

void GPUSortingPipeline::_ensure_instance_param_buffer(RenderingDevice *p_device) {
    RenderingDevice *device = p_device ? p_device : rd;
    if (!device) {
        return;
    }

    if (instance_resource_device && instance_resource_device != device) {
        _free_owned_resource(instance_resource_device, instance_param_buffer);
        instance_param_buffer = RID();
        instance_resource_device = nullptr;
        instance_param_cache.clear();
        instance_param_cache_valid = false;
    }

    if (!instance_param_buffer.is_valid()) {
        Vector<uint8_t> param_bytes_init;
        param_bytes_init.resize(sizeof(InstanceDepthParamsGPU));
        instance_param_buffer = device->uniform_buffer_create(param_bytes_init.size(), param_bytes_init);
        if (instance_param_buffer.is_valid()) {
            device->set_resource_name(instance_param_buffer, "GS_InstanceDepthParamsBuffer");
            _track_resource(instance_param_buffer, device, true, "instance_param_buffer");
        }
        instance_param_cache.clear();
        instance_param_cache_valid = false;
    }

    instance_resource_device = device;
}

void GPUSortingPipeline::_ensure_instance_count_resources(RenderingDevice *p_device) {
    RenderingDevice *device = p_device ? p_device : rd;
    if (!device) {
        return;
    }

    GaussianSplatting::ComputeInfrastructure::StageResult capability =
            GaussianSplatting::ComputeInfrastructure::check_compute_capabilities(
                    device, "GPUSort.InstanceCount.CapabilityGate");
    if (!capability.ok()) {
        last_compute_error = _format_stage_failure_with_fallback(capability, true, true);
        GS_LOG_WARN_DEFAULT(last_compute_error);
        return;
    }

    if (instance_count_resource_device && instance_count_resource_device != device) {
        _free_owned_resource(instance_count_resource_device, instance_count_uniform_set, true);
        _free_owned_resource(instance_count_resource_device, instance_count_clamp_pipeline, true);
        _free_owned_resource(instance_count_resource_device, instance_count_clamp_shader);
        instance_count_uniform_set = RID();
        instance_count_clamp_pipeline = RID();
        instance_count_clamp_shader = RID();
        instance_count_resource_device = nullptr;
    }

    if (!instance_count_clamp_shader.is_valid()) {
        static InstanceCountClampShaderRD clamp_shader_source;
        static std::once_flag clamp_shader_once;

        std::call_once(clamp_shader_once, []() {
            clamp_shader_source.~InstanceCountClampShaderRD();
            new (&clamp_shader_source) InstanceCountClampShaderRD();
            Vector<String> versions;
            versions.push_back("");
            clamp_shader_source.initialize(versions);
        });

        RID clamp_shader_version = clamp_shader_source.version_create();
        if (!clamp_shader_version.is_valid()) {
            GS_LOG_WARN_DEFAULT("[GPUSortingPipeline] Failed to create instance count clamp shader version");
            return;
        }

        RS::ShaderNativeSourceCode native_source = clamp_shader_source.version_get_native_source_code(clamp_shader_version);
        clamp_shader_source.version_free(clamp_shader_version);

        if (native_source.versions.is_empty() || native_source.versions[0].stages.is_empty()) {
            GS_LOG_WARN_DEFAULT("[GPUSortingPipeline] Embedded instance count clamp shader missing source");
            return;
        }

        String compute_source;
        const RS::ShaderNativeSourceCode::Version &version = native_source.versions[0];
        for (int i = 0; i < version.stages.size(); i++) {
            if (version.stages[i].name == "compute") {
                compute_source = version.stages[i].code;
                break;
            }
        }

        if (compute_source.is_empty()) {
            GS_LOG_WARN_DEFAULT("[GPUSortingPipeline] Embedded instance count clamp shader missing compute stage");
            return;
        }

        GaussianSplatting::ComputeInfrastructure::StageResult compile_result =
                GaussianSplatting::ComputeInfrastructure::compile_compute_shader_from_source(
                        device, "GPUSort.InstanceCount.ShaderCompile", compute_source,
                        "GaussianInstanceCountClamp", instance_count_clamp_shader);
        if (!compile_result.ok()) {
            last_compute_error = _format_stage_failure_with_fallback(compile_result, true, true);
            GS_LOG_WARN_DEFAULT(last_compute_error);
            return;
        }

        _track_resource(instance_count_clamp_shader, device, true, "instance_count_clamp_shader");
        instance_count_resource_device = device;
    }

    if (!instance_count_clamp_pipeline.is_valid() && instance_count_clamp_shader.is_valid()) {
        GaussianSplatting::ComputeInfrastructure::StageResult pipeline_result =
                GaussianSplatting::ComputeInfrastructure::create_pipeline_checked(
                        device, instance_count_clamp_shader,
                        "GPUSort.InstanceCount.PipelineCreate", instance_count_clamp_pipeline);
        if (!pipeline_result.ok()) {
            last_compute_error = _format_stage_failure_with_fallback(pipeline_result, true, true);
            GS_LOG_WARN_DEFAULT(last_compute_error);
            return;
        }
        _track_resource(instance_count_clamp_pipeline, device, true, "instance_count_clamp_pipeline");
        instance_count_resource_device = device;
    }

    last_compute_error = String();
}

void GPUSortingPipeline::_ensure_instance_chunk_dispatch_resources(RenderingDevice *p_device) {
    RenderingDevice *device = p_device ? p_device : rd;
    if (!device) {
        return;
    }

    GaussianSplatting::ComputeInfrastructure::StageResult capability =
            GaussianSplatting::ComputeInfrastructure::check_compute_capabilities(
                    device, "GPUSort.InstanceDispatch.CapabilityGate");
    if (!capability.ok()) {
        last_compute_error = _format_stage_failure_with_fallback(capability, true, true);
        GS_LOG_WARN_DEFAULT(last_compute_error);
        return;
    }

    if (instance_chunk_dispatch_resource_device && instance_chunk_dispatch_resource_device != device) {
        _free_owned_resource(instance_chunk_dispatch_resource_device, instance_chunk_dispatch_uniform_set, true);
        _free_owned_resource(instance_chunk_dispatch_resource_device, instance_chunk_dispatch_pipeline, true);
        _free_owned_resource(instance_chunk_dispatch_resource_device, instance_chunk_dispatch_shader);
        instance_chunk_dispatch_uniform_set = RID();
        instance_chunk_dispatch_pipeline = RID();
        instance_chunk_dispatch_shader = RID();
        instance_chunk_dispatch_resource_device = nullptr;
    }

    if (!instance_chunk_dispatch_shader.is_valid()) {
        static InstanceChunkDispatchShaderRD dispatch_shader_source;
        static std::once_flag dispatch_shader_once;

        std::call_once(dispatch_shader_once, []() {
            dispatch_shader_source.~InstanceChunkDispatchShaderRD();
            new (&dispatch_shader_source) InstanceChunkDispatchShaderRD();
            Vector<String> versions;
            versions.push_back("");
            dispatch_shader_source.initialize(versions);
        });

        RID dispatch_shader_version = dispatch_shader_source.version_create();
        if (!dispatch_shader_version.is_valid()) {
            GS_LOG_WARN_DEFAULT("[GPUSortingPipeline] Failed to create instance chunk dispatch shader version");
            return;
        }

        RS::ShaderNativeSourceCode native_source = dispatch_shader_source.version_get_native_source_code(dispatch_shader_version);
        dispatch_shader_source.version_free(dispatch_shader_version);

        if (native_source.versions.is_empty() || native_source.versions[0].stages.is_empty()) {
            GS_LOG_WARN_DEFAULT("[GPUSortingPipeline] Embedded instance chunk dispatch shader missing source");
            return;
        }

        String compute_source;
        const RS::ShaderNativeSourceCode::Version &version = native_source.versions[0];
        for (int i = 0; i < version.stages.size(); i++) {
            if (version.stages[i].name == "compute") {
                compute_source = version.stages[i].code;
                break;
            }
        }

        if (compute_source.is_empty()) {
            GS_LOG_WARN_DEFAULT("[GPUSortingPipeline] Embedded instance chunk dispatch shader missing compute stage");
            return;
        }

        GaussianSplatting::ComputeInfrastructure::StageResult compile_result =
                GaussianSplatting::ComputeInfrastructure::compile_compute_shader_from_source(
                        device, "GPUSort.InstanceDispatch.ShaderCompile", compute_source,
                        "GaussianInstanceChunkDispatch", instance_chunk_dispatch_shader);
        if (!compile_result.ok()) {
            last_compute_error = _format_stage_failure_with_fallback(compile_result, true, true);
            GS_LOG_WARN_DEFAULT(last_compute_error);
            return;
        }

        _track_resource(instance_chunk_dispatch_shader, device, true, "instance_chunk_dispatch_shader");
        instance_chunk_dispatch_resource_device = device;
    }

    if (!instance_chunk_dispatch_pipeline.is_valid() && instance_chunk_dispatch_shader.is_valid()) {
        GaussianSplatting::ComputeInfrastructure::StageResult pipeline_result =
                GaussianSplatting::ComputeInfrastructure::create_pipeline_checked(
                        device, instance_chunk_dispatch_shader,
                        "GPUSort.InstanceDispatch.PipelineCreate", instance_chunk_dispatch_pipeline);
        if (!pipeline_result.ok()) {
            last_compute_error = _format_stage_failure_with_fallback(pipeline_result, true, true);
            GS_LOG_WARN_DEFAULT(last_compute_error);
            return;
        }
        _track_resource(instance_chunk_dispatch_pipeline, device, true, "instance_chunk_dispatch_pipeline");
        instance_chunk_dispatch_resource_device = device;
    }

    last_compute_error = String();
}

void GPUSortingPipeline::ensure_remap_resources(RenderingDevice *p_device) {
    RenderingDevice *device = p_device ? p_device : rd;
    if (!device) {
        return;
    }

    GaussianSplatting::ComputeInfrastructure::StageResult capability =
            GaussianSplatting::ComputeInfrastructure::check_compute_capabilities(
                    device, "GPUSort.Remap.CapabilityGate");
    if (!capability.ok()) {
        last_compute_error = _format_stage_failure_with_fallback(capability, true, true);
        GS_LOG_WARN_DEFAULT(last_compute_error);
        return;
    }

    if (remap_resource_device && remap_resource_device != device) {
        _free_owned_resource(remap_resource_device, remap_uniform_set, true);
        _free_owned_resource(remap_resource_device, remap_compute_pipeline, true);
        _free_owned_resource(remap_resource_device, remap_compute_shader);
        remap_resource_device = nullptr;
    }

    if (!remap_compute_shader.is_valid()) {
        String remap_source = _get_remap_compute_source();
        GaussianSplatting::ComputeInfrastructure::StageResult compile_result =
                GaussianSplatting::ComputeInfrastructure::compile_compute_shader_from_source(
                        device, "GPUSort.Remap.ShaderCompile", remap_source,
                        "GaussianSortRemap", remap_compute_shader);
        if (!compile_result.ok()) {
            last_compute_error = _format_stage_failure_with_fallback(compile_result, true, true);
            GS_LOG_WARN_DEFAULT(last_compute_error);
            return;
        }

        _track_resource(remap_compute_shader, device, true, "remap_compute_shader");
    }

    if (!remap_compute_pipeline.is_valid() && remap_compute_shader.is_valid()) {
        GaussianSplatting::ComputeInfrastructure::StageResult pipeline_result =
                GaussianSplatting::ComputeInfrastructure::create_pipeline_checked(
                        device, remap_compute_shader, "GPUSort.Remap.PipelineCreate", remap_compute_pipeline);
        if (!pipeline_result.ok()) {
            last_compute_error = _format_stage_failure_with_fallback(pipeline_result, true, true);
            GS_LOG_WARN_DEFAULT(last_compute_error);
            return;
        }
        _track_resource(remap_compute_pipeline, device, true, "remap_compute_pipeline");
    }

    remap_resource_device = device;
    last_compute_error = String();
}

void GPUSortingPipeline::ensure_gather_resources(RenderingDevice *p_device) {
    RenderingDevice *device = p_device ? p_device : rd;
    if (!device) {
        return;
    }

    GaussianSplatting::ComputeInfrastructure::StageResult capability =
            GaussianSplatting::ComputeInfrastructure::check_compute_capabilities(
                    device, "GPUSort.Gather.CapabilityGate");
    if (!capability.ok()) {
        last_compute_error = _format_stage_failure_with_fallback(capability, true, true);
        GS_LOG_WARN_DEFAULT(last_compute_error);
        return;
    }

    if (!gather_positions_shader.is_valid()) {
        String gather_source = vformat(R"(
#version 450

#define WORKGROUP_SIZE %d

layout(local_size_x = WORKGROUP_SIZE, local_size_y = 1, local_size_z = 1) in;

struct Gaussian {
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

layout(set = 0, binding = 0, std430) readonly buffer GaussianBuffer {
    Gaussian gaussians[];
} gaussian_buffer;

layout(set = 0, binding = 1, std430) readonly buffer VisibleIndices {
    uint indices[];
} visible_indices;

layout(set = 0, binding = 2, std430) writeonly buffer PositionBuffer {
    vec4 positions[];
} position_buffer;

layout(push_constant) uniform PushConstants {
    uint count;
    uint total_gaussians;
    uint pad0;
    uint pad1;
} params;

void main() {
    uint idx = gl_GlobalInvocationID.x;
    if (idx >= params.count) {
        return;
    }

    uint gaussian_idx = visible_indices.indices[idx];
    if (gaussian_idx >= params.total_gaussians) {
        gaussian_idx = params.total_gaussians > 0u ? (params.total_gaussians - 1u) : 0u;
    }

    Gaussian g = gaussian_buffer.gaussians[gaussian_idx];
    vec3 scale = g.scale;
    float radius = max(max(scale.x, scale.y), scale.z);
    if (radius <= 0.0) {
        radius = 1.0;
    }
    position_buffer.positions[idx] = vec4(g.position, radius);
}
        )", GaussianSplatting::kSortWorkgroupSize);

        GaussianSplatting::ComputeInfrastructure::StageResult compile_result =
                GaussianSplatting::ComputeInfrastructure::compile_compute_shader_from_source(
                        device, "GPUSort.Gather.ShaderCompile", gather_source,
                        "GaussianGatherVisible", gather_positions_shader);
        if (!compile_result.ok()) {
            last_compute_error = _format_stage_failure_with_fallback(compile_result, true, true);
            GS_LOG_WARN_DEFAULT(last_compute_error);
            return;
        }

        _track_resource(gather_positions_shader, device, true, "gather_positions_shader");
        sort_resource_device = device;
    }

    if (!gather_positions_pipeline.is_valid() && gather_positions_shader.is_valid()) {
        GaussianSplatting::ComputeInfrastructure::StageResult pipeline_result =
                GaussianSplatting::ComputeInfrastructure::create_pipeline_checked(
                        device, gather_positions_shader, "GPUSort.Gather.PipelineCreate", gather_positions_pipeline);
        if (!pipeline_result.ok()) {
            last_compute_error = _format_stage_failure_with_fallback(pipeline_result, true, true);
            GS_LOG_WARN_DEFAULT(last_compute_error);
            return;
        }
        _track_resource(gather_positions_pipeline, device, true, "gather_positions_pipeline");
        sort_resource_device = device;
    }

    last_compute_error = String();
}

void GPUSortingPipeline::queue_depth_submission(RenderingDevice *p_device, bool p_requires_wait) {
    depth_submission_device = p_device;
    if (!p_device) {
        return;
    }
    if (p_requires_wait) {
        gs_device_utils::safe_submit_and_sync(p_device);
    } else {
        gs_device_utils::safe_submit(p_device);
    }
    depth_submission_needs_submit = false;
    depth_submission_requires_wait = false;
}

bool GPUSortingPipeline::populate_gpu_positions(RID p_buffer, uint32_t p_total_gaussians, uint32_t p_visible_splats,
        const Transform3D &p_cam_transform, float *r_position_ptr, bool p_write_distances,
        SortPositionInputs &p_inputs) {
    if (p_visible_splats == 0) {
        return false;
    }

    RenderingDevice *fallback_device = p_inputs.fallback_device ? p_inputs.fallback_device : rd;
    if (!fallback_device && device_manager.is_valid()) {
        fallback_device = device_manager->get_main_device();
    }
    if (!fallback_device) {
        return false;
    }

    const uint64_t profiling_start = OS::get_singleton()->get_ticks_usec();
    auto accumulate_build_time = [&]() {
        const uint64_t profiling_end = OS::get_singleton()->get_ticks_usec();
        if (p_inputs.sort_input_build_time_ms) {
            *p_inputs.sort_input_build_time_ms += (profiling_end - profiling_start) / 1000.0f;
        }
    };

    auto get_source_index = [&](uint32_t p_index) -> uint32_t {
        if (p_inputs.culled_indices && p_inputs.culled_indices->size() > p_index) {
            return (*p_inputs.culled_indices)[p_index];
        }
        return p_index;
    };

    Vector3 camera_pos;
    if (p_write_distances) {
        if (!p_inputs.culled_distances_sq) {
            return false;
        }
        p_inputs.culled_distances_sq->resize(p_visible_splats);
        if (!cached_camera_transform_valid || !cached_camera_transform.is_equal_approx(p_cam_transform)) {
            cached_camera_transform = p_cam_transform;
            cached_camera_to_world = p_cam_transform.affine_inverse();
            cached_camera_transform_valid = true;
        }
        camera_pos = cached_camera_to_world.origin;
    }

    // When streaming is active, culled_indices contains BUFFER-SPACE indices,
    // not SOURCE indices. The cpu_gaussians array is indexed by SOURCE indices,
    // so we must skip this path and use the streamed data lookup instead.
    const LocalVector<Gaussian> *cpu_gaussians = nullptr;
    if (!p_inputs.use_streamed_data && p_inputs.gaussian_data) {
        const LocalVector<Gaussian> &gaussians = p_inputs.gaussian_data->get_gaussian_storage();
        if ((uint32_t)gaussians.size() >= p_total_gaussians) {
            cpu_gaussians = &gaussians;
        }
    }

    if (cpu_gaussians) {
        for (uint32_t i = 0; i < p_visible_splats; i++) {
            uint32_t source_index = get_source_index(i);
            if (source_index >= p_total_gaussians) {
                return false;
            }

            const Gaussian &g = (*cpu_gaussians)[source_index];
            Vector3 position = g.position;
            float radius = MAX(MAX(g.scale.x, g.scale.y), g.scale.z);
            if (radius <= 0.0f) {
                radius = 1.0f;
            }

            if (r_position_ptr) {
                r_position_ptr[i * 4 + 0] = position.x;
                r_position_ptr[i * 4 + 1] = position.y;
                r_position_ptr[i * 4 + 2] = position.z;
                r_position_ptr[i * 4 + 3] = radius;
            }

            if (p_write_distances) {
                (*p_inputs.culled_distances_sq)[i] = position.distance_squared_to(camera_pos);
            }
        }

        accumulate_build_time();
        return true;
    }

    if (p_inputs.use_streamed_data && p_inputs.cached_streamed_gaussians && !p_inputs.cached_streamed_gaussians->is_empty()) {
        auto get_streamed_gaussian = [&](uint32_t p_index) -> const Gaussian * {
            if (!p_inputs.cached_streamed_index_lookup) {
                return nullptr;
            }
            if (const uint32_t *offset = p_inputs.cached_streamed_index_lookup->getptr(p_index)) {
                uint32_t position = *offset;
                if (position < (uint32_t)p_inputs.cached_streamed_gaussians->size()) {
                    return &(*p_inputs.cached_streamed_gaussians)[position];
                }
            }
            return nullptr;
        };

        for (uint32_t i = 0; i < p_visible_splats; i++) {
            uint32_t source_index = get_source_index(i);
            const Gaussian *gaussian = get_streamed_gaussian(source_index);
            if (!gaussian) {
                return false;
            }

            Vector3 position = gaussian->position;
            float radius = MAX(MAX(gaussian->scale.x, gaussian->scale.y), gaussian->scale.z);
            if (radius <= 0.0f) {
                radius = 1.0f;
            }

            if (r_position_ptr) {
                r_position_ptr[i * 4 + 0] = position.x;
                r_position_ptr[i * 4 + 1] = position.y;
                r_position_ptr[i * 4 + 2] = position.z;
                r_position_ptr[i * 4 + 3] = radius;
            }

            if (p_write_distances) {
                (*p_inputs.culled_distances_sq)[i] = position.distance_squared_to(camera_pos);
            }
        }

        accumulate_build_time();
        return true;
    }

    if (!p_buffer.is_valid()) {
        return false;
    }

    if (p_inputs.test_positions && !p_inputs.test_positions->is_empty() &&
            (uint32_t)p_inputs.test_positions->size() >= p_total_gaussians) {
        for (uint32_t i = 0; i < p_visible_splats; i++) {
            uint32_t source_index = get_source_index(i);
            if (source_index >= p_total_gaussians) {
                return false;
            }

            Vector3 position = (*p_inputs.test_positions)[source_index];
            float radius = 1.0f;
            if (p_inputs.test_scales && (uint32_t)p_inputs.test_scales->size() > source_index) {
                const Vector3 &scale = (*p_inputs.test_scales)[source_index];
                radius = MAX(MAX(scale.x, scale.y), scale.z);
            }
            if (radius <= 0.0f) {
                radius = 1.0f;
            }

            if (r_position_ptr) {
                r_position_ptr[i * 4 + 0] = position.x;
                r_position_ptr[i * 4 + 1] = position.y;
                r_position_ptr[i * 4 + 2] = position.z;
                r_position_ptr[i * 4 + 3] = radius;
            }

            if (p_write_distances) {
                (*p_inputs.culled_distances_sq)[i] = position.distance_squared_to(camera_pos);
            }
        }

        accumulate_build_time();
        return true;
    }

    if (p_visible_splats == 0) {
        accumulate_build_time();
        return true;
    }

    Vector<uint32_t> source_indices;
    // #798: the fill loop below is bounded by p_visible_splats -- the visible splat count for
    // this frame, so scene-sized -- and not by source_indices.size(). A failed resize leaves
    // ptrw() null and source_indices_ptr[0] is a wild write. Fail closed via this function's
    // own bool contract, exactly as the out-of-range-index rejection inside the loop does.
    if (!gs_resize_or_fail(source_indices, int64_t(p_visible_splats),
                "GPUSortingPipeline source_indices")) {
        return false;
    }
    uint32_t *source_indices_ptr = source_indices.ptrw();

    uint32_t min_index = UINT32_MAX;
    uint32_t max_index = 0;
    for (uint32_t i = 0; i < p_visible_splats; i++) {
        uint32_t source_index = get_source_index(i);
        if (source_index >= p_total_gaussians) {
            return false;
        }

        source_indices_ptr[i] = source_index;
        min_index = MIN(min_index, source_index);
        max_index = MAX(max_index, source_index);
    }

    if (min_index == UINT32_MAX) {
        return false;
    }

    const uint32_t range_start = min_index;
    const uint32_t range_count = max_index - min_index + 1;
    const bool indices_sparse = (range_count > p_visible_splats * 4);

    if (!indices_sparse) {
        bool cache_ready = false;
        if (p_inputs.gpu_gaussian_cache_valid && p_inputs.gpu_gaussian_cache_buffer &&
                p_inputs.gpu_gaussian_cache_start && p_inputs.gpu_gaussian_cache_count && p_inputs.gpu_gaussian_cache_frame) {
            cache_ready = *p_inputs.gpu_gaussian_cache_valid &&
                    *p_inputs.gpu_gaussian_cache_buffer == p_buffer &&
                    *p_inputs.gpu_gaussian_cache_start == range_start &&
                    *p_inputs.gpu_gaussian_cache_count >= range_count;
        }

        if (!cache_ready) {
            const uint64_t byte_offset = uint64_t(range_start) * sizeof(PackedGaussian);
            const uint64_t byte_size = uint64_t(range_count) * sizeof(PackedGaussian);
            RenderingDevice *buffer_device = device_manager.is_valid() ?
                    device_manager->get_resource_owner(p_buffer, fallback_device) : fallback_device;
            GaussianSplatManager::ScopedSubmissionLock buffer_lock;
            if (GaussianSplatManager *manager = GaussianSplatManager::get_singleton()) {
                buffer_device = manager->acquire_submission_device(buffer_device, buffer_lock);
            }
            Vector<uint8_t> gpu_bytes = gs_device_utils::safe_buffer_get_data(buffer_device, p_buffer, byte_offset, byte_size);
            if ((uint64_t)gpu_bytes.size() != byte_size) {
                if (p_inputs.gpu_gaussian_cache_valid) {
                    *p_inputs.gpu_gaussian_cache_valid = false;
                }
                return false;
            }

            if (p_inputs.gpu_gaussian_cache) {
                p_inputs.gpu_gaussian_cache->resize(range_count);
                memcpy(p_inputs.gpu_gaussian_cache->ptr(), gpu_bytes.ptr(), byte_size);
            } else {
                return false;
            }

            if (p_inputs.gpu_gaussian_cache_buffer) {
                *p_inputs.gpu_gaussian_cache_buffer = p_buffer;
            }
            if (p_inputs.gpu_gaussian_cache_start) {
                *p_inputs.gpu_gaussian_cache_start = range_start;
            }
            if (p_inputs.gpu_gaussian_cache_count) {
                *p_inputs.gpu_gaussian_cache_count = range_count;
            }
            if (p_inputs.gpu_gaussian_cache_frame) {
                *p_inputs.gpu_gaussian_cache_frame = p_inputs.frame_counter;
            }
            if (p_inputs.gpu_gaussian_cache_valid) {
                *p_inputs.gpu_gaussian_cache_valid = true;
            }
        }

        if (!p_inputs.gpu_gaussian_cache) {
            return false;
        }

        for (uint32_t i = 0; i < p_visible_splats; i++) {
            uint32_t source_index = source_indices_ptr[i];

            const PackedGaussian &packed_gaussian = (*p_inputs.gpu_gaussian_cache)[source_index - range_start];
            Vector3 position = Vector3(packed_gaussian.position[0], packed_gaussian.position[1], packed_gaussian.position[2]);
            float radius = MAX(MAX(packed_gaussian.scale[0], packed_gaussian.scale[1]), packed_gaussian.scale[2]);
            if (radius <= 0.0f) {
                radius = 1.0f;
            }

            if (r_position_ptr) {
                r_position_ptr[i * 4 + 0] = position.x;
                r_position_ptr[i * 4 + 1] = position.y;
                r_position_ptr[i * 4 + 2] = position.z;
                r_position_ptr[i * 4 + 3] = radius;
            }

            if (p_write_distances) {
                (*p_inputs.culled_distances_sq)[i] = position.distance_squared_to(camera_pos);
            }
        }
    } else {
        if (p_inputs.gpu_gaussian_cache_valid) {
            *p_inputs.gpu_gaussian_cache_valid = false;
        }

        Vector<uint32_t> sorted_indices = source_indices;
        sorted_indices.sort();

        Vector<uint32_t> unique_indices;
        const int sorted_count = sorted_indices.size();
        for (int i = 0; i < sorted_count; i++) {
            uint32_t idx = sorted_indices[i];
            if (unique_indices.is_empty() || unique_indices[unique_indices.size() - 1] != idx) {
                unique_indices.push_back(idx);
            }
        }

        HashMap<uint32_t, PackedGaussian> fetched_gaussians;
        fetched_gaussians.reserve(unique_indices.size());
        Vector<PackedGaussian> run_data;

        auto fetch_run = [&](uint32_t p_start, uint32_t p_end) -> bool {
            const uint32_t count = p_end - p_start + 1;
            const uint64_t byte_offset = uint64_t(p_start) * sizeof(PackedGaussian);
            const uint64_t byte_size = uint64_t(count) * sizeof(PackedGaussian);
            RenderingDevice *buffer_device = device_manager.is_valid() ?
                    device_manager->get_resource_owner(p_buffer, fallback_device) : fallback_device;
            GaussianSplatManager::ScopedSubmissionLock buffer_lock;
            if (GaussianSplatManager *manager = GaussianSplatManager::get_singleton()) {
                buffer_device = manager->acquire_submission_device(buffer_device, buffer_lock);
            }
            Vector<uint8_t> gpu_bytes = gs_device_utils::safe_buffer_get_data(buffer_device, p_buffer, byte_offset, byte_size);
            if ((uint64_t)gpu_bytes.size() != byte_size) {
                return false;
            }

            // #798: `run_data` is declared outside this lambda and reused across runs, so on
            // the second and later calls it is NON-EMPTY and this takes CowData's sole-owner
            // realloc path -- which on failure keeps the SHORTER buffer valid. The memcpy of
            // byte_size bytes would then overflow the heap silently rather than trap on null.
            // `count` comes from the GPU index range, i.e. scene data. Fail closed through the
            // lambda's bool contract; every caller turns `false` into `return false`.
            if (!gs_resize_or_fail(run_data, int64_t(count), "GPUSortingPipeline fetch_run")) {
                return false;
            }
            memcpy(run_data.ptrw(), gpu_bytes.ptr(), byte_size);
            for (uint32_t j = 0; j < count; j++) {
                fetched_gaussians.insert(p_start + j, run_data[j]);
            }
            return true;
        };

        if (unique_indices.is_empty()) {
            return false;
        }

        uint32_t run_start = unique_indices[0];
        uint32_t run_end = run_start;
        const int unique_count = unique_indices.size();
        for (int i = 1; i < unique_count; i++) {
            uint32_t idx = unique_indices[i];
            if (idx != run_end + 1) {
                if (!fetch_run(run_start, run_end)) {
                    return false;
                }
                run_start = idx;
            }
            run_end = idx;
        }

        if (!fetch_run(run_start, run_end)) {
            return false;
        }

        for (uint32_t i = 0; i < p_visible_splats; i++) {
            uint32_t source_index = source_indices_ptr[i];
            PackedGaussian *packed_ptr = fetched_gaussians.getptr(source_index);
            if (!packed_ptr) {
                return false;
            }

            const PackedGaussian &packed_gaussian = *packed_ptr;
            Vector3 position = Vector3(packed_gaussian.position[0], packed_gaussian.position[1], packed_gaussian.position[2]);
            float radius = MAX(MAX(packed_gaussian.scale[0], packed_gaussian.scale[1]), packed_gaussian.scale[2]);
            if (radius <= 0.0f) {
                radius = 1.0f;
            }

            if (r_position_ptr) {
                r_position_ptr[i * 4 + 0] = position.x;
                r_position_ptr[i * 4 + 1] = position.y;
                r_position_ptr[i * 4 + 2] = position.z;
                r_position_ptr[i * 4 + 3] = radius;
            }

            if (p_write_distances) {
                (*p_inputs.culled_distances_sq)[i] = position.distance_squared_to(camera_pos);
            }
        }
    }

    accumulate_build_time();
    return true;
}

bool GPUSortingPipeline::_sort_instance_pipeline(const Transform3D &p_cam_transform, const SortFrameContext &p_sort_context) {
    last_fallback_sorter_valid = p_sort_context.runtime.fallback_sorter_valid;
    last_fallback_sorter_max_elements = p_sort_context.runtime.fallback_sorter_max_elements;
    const bool trace_enabled = GaussianSplatting::debug_trace_is_enabled();
    if (trace_enabled) {
        GaussianSplatting::debug_trace_record_event("sort",
                "InstancePipeline ENTER: instance_inputs_valid=" + String(instance_inputs_valid ? "YES" : "NO"),
                false);
    }
    if (!instance_inputs_valid) {
        if (trace_enabled) {
            GaussianSplatting::debug_trace_record_event("sort",
                    "InstancePipeline EARLY EXIT: instance_inputs_valid=false",
                    true);
        }
        return false;
    }

    const SortFrameContext &sort_ctx = p_sort_context;
    ERR_FAIL_COND_V_MSG(!sort_ctx.is_valid(),
            false, "[GPU Sort] Missing sort frame context");

    InstancePipelineInputs inputs = instance_inputs;
    if (trace_enabled) {
        GaussianSplatting::debug_trace_record_event("sort",
                vformat("InstancePipeline inputs: vis_chunk=%d max_vis_chunks=%d max_chunk_splats=%d max_vis_splats=%d",
                        inputs.visible_chunk_count, inputs.max_visible_chunks, inputs.max_chunk_splats, inputs.max_visible_splats),
                false);
    }
    const bool quantized_storage = g_quantization_config.per_chunk_quantization;
    RenderingDevice *compute_rd = inputs.device ? inputs.device : sort_ctx.render_device;
    if (!compute_rd) {
        return false;
    }

    // #980, load-bearing diagnostic. This pipeline OWNS the sort buffers when manage_buffers
    // is set; the instance contract only carries copies of their RIDs. Every path that
    // reallocates them must republish the contract (RenderSortingOrchestrator::
    // refresh_gpu_sorter is the funnel that does). A path that does not shows up HERE with a
    // named reason, instead of as a raw "Storage buffer supplied (binding: 6) is invalid" on
    // every frame -- and the frame fails closed rather than binding a freed buffer.
    if (manage_buffers && sort_keys_buffer.is_valid() && sort_indices_buffer.is_valid() &&
            (inputs.sort_key_buffer != sort_keys_buffer || inputs.sort_value_buffer != sort_indices_buffer)) {
        const String stale_reason = vformat(
                "[GPUSortingPipeline] GPUSort.InstanceDepth.Inputs: code=stale_sort_buffer_handles detail=the published instance contract references sort buffers (keys=%s values=%s) that are not this pipeline's owned buffers (keys=%s values=%s); the sort buffers were reallocated without republishing the instance contract (#980) fallback=none",
                String::num_uint64(inputs.sort_key_buffer.is_valid() ? inputs.sort_key_buffer.get_id() : 0ULL),
                String::num_uint64(inputs.sort_value_buffer.is_valid() ? inputs.sort_value_buffer.get_id() : 0ULL),
                String::num_uint64(sort_keys_buffer.get_id()), String::num_uint64(sort_indices_buffer.get_id()));
        if (last_compute_error != stale_reason) {
            // Once per distinct stale pair, not once per frame.
            GS_LOG_WARN_DEFAULT(stale_reason);
        }
        last_compute_error = stale_reason;
        return false;
    }
    GPUCuller *gpu_culler = sort_ctx.gpu_culler;
    if (gpu_culler) {
        gpu_culler->update_culling_settings();
        gpu_culler->update_lod_cache();
    }
    // Instance pipeline uses the GPUSortingPipeline's own gpu_sorter (rebuilt
    // to full multi-instance capacity), NOT sorting_state.gpu_sorter (which is
    // sized for single-instance perf_settings.max_splats).
    if (!gpu_sorter.is_valid()) {
        // Fallback: also accept sorting_state.gpu_sorter for the validity check
        // (it may have been rebuilt via refresh_gpu_sorter above).
        if (!sort_ctx.runtime.fallback_sorter_valid) {
            return false;
        }
    }

    ensure_depth_resources(compute_rd);
    if (!depth_compute_shader.is_valid() || !depth_compute_pipeline.is_valid()) {
        return false;
    }

    _ensure_instance_param_buffer(compute_rd);
    if (!instance_param_buffer.is_valid()) {
        return false;
    }

    _ensure_instance_count_resources(compute_rd);
    if (!instance_count_clamp_shader.is_valid() || !instance_count_clamp_pipeline.is_valid()) {
        return false;
    }

    _ensure_instance_chunk_dispatch_resources(compute_rd);
    if (!instance_chunk_dispatch_shader.is_valid() || !instance_chunk_dispatch_pipeline.is_valid()) {
        return false;
    }

    if (!inputs.atlas_gaussian_buffer.is_valid() || (quantized_storage && !inputs.quantization_buffer.is_valid()) ||
            !inputs.instance_buffer.is_valid() || !inputs.chunk_meta_buffer.is_valid() ||
            !inputs.visible_chunk_buffer.is_valid() || !inputs.splat_ref_buffer.is_valid() ||
            !inputs.sort_key_buffer.is_valid() || !inputs.sort_value_buffer.is_valid() ||
            !inputs.counter_buffer.is_valid() || !inputs.chunk_dispatch_buffer.is_valid() ||
            !inputs.indirect_count_buffer.is_valid() || !inputs.instance_count_buffer.is_valid()) {
        return false;
    }

    if (inputs.hlod_relative && (!inputs.hlod_draw_entry_buffer.is_valid() || !inputs.hlod_page_table_buffer.is_valid() ||
            inputs.hlod_source_generation == 0 || inputs.hlod_content_generation == 0)) {
        last_compute_error = "HLOD depth contract is incomplete";
        return false;
    }
    uint32_t max_visible_splats = inputs.max_visible_splats;
    // Use the pipeline's own gpu_sorter capacity (rebuilt to full multi-instance
    // budget), not sorting_state.gpu_sorter (single-instance perf_settings.max_splats).
    const uint32_t sorter_capacity = gpu_sorter.is_valid()
            ? gpu_sorter->get_max_elements()
            : (sort_ctx.runtime.fallback_sorter_valid ? sort_ctx.runtime.fallback_sorter_max_elements : 0);
    if (sorter_capacity > 0 && max_visible_splats > sorter_capacity) {
        max_visible_splats = sorter_capacity;
    }
    if (inputs.max_visible_chunks == 0 || inputs.max_chunk_splats == 0 || max_visible_splats == 0) {
        if (trace_enabled) {
            GaussianSplatting::debug_trace_record_event("sort",
                    vformat("InstancePipeline EARLY EXIT: max_vis_chunks=%d max_chunk_splats=%d max_vis_splats=%d",
                            inputs.max_visible_chunks, inputs.max_chunk_splats, max_visible_splats),
                    true);
        }
        last_instance_count.count = 0;
        // Preserve the legacy bootstrap-valid flag and rejection frame: changing
        // either would change readback/render behaviour after this zero path.
        last_instance_count.source_valid = false;
        last_published_instance_count_source_frame = int64_t(sort_ctx.runtime.frame_counter);
        *sort_ctx.runtime.sorted_splat_count = 0;
        sort_ctx.runtime.visible_splat_count->store(0, std::memory_order_release);
        *sort_ctx.runtime.sort_submission_time_ms = 0.0f;
        *sort_ctx.runtime.sort_wait_time_ms = 0.0f;
        return true;
    }
    if (trace_enabled) {
        GaussianSplatting::debug_trace_record_event("sort",
                "InstancePipeline proceeding to depth compute dispatch",
                false);
    }

    // Only change buffer ownership if the input buffers differ from what we
    // already hold. When ensure_buffers() creates owned buffers and the
    // renderer reads them back via get_buffer_handles(), the same RIDs arrive
    // here as "external" inputs. Marking owned buffers as external causes
    // ensure_buffers() to _forget (not free) them on the next frame and
    // allocate new ones -- leaking ~2 StorageBuffer RIDs per frame.
    if (inputs.sort_value_buffer != sort_indices_buffer) {
        set_external_sort_indices(inputs.sort_value_buffer, compute_rd);
    }
    if (inputs.sort_key_buffer != sort_keys_buffer) {
        RenderingDevice *new_key_owner = compute_rd;
        if (inputs.sort_key_buffer.is_valid()) {
            if (device_manager.is_valid()) {
                new_key_owner = device_manager->get_resource_owner(inputs.sort_key_buffer, new_key_owner ? new_key_owner : rd);
            } else if (!new_key_owner) {
                new_key_owner = rd;
            }
            ERR_FAIL_NULL_V_MSG(new_key_owner, false,
                    vformat("[GPUSortingPipeline] Missing owner device for external sort key buffer RID %s",
                            String::num_uint64(inputs.sort_key_buffer.get_id())));
        }

        if (sort_keys_buffer.is_valid() && sort_keys_buffer == inputs.sort_key_buffer && !sort_keys_external) {
            // Reusing the pipeline-owned key buffer; do not flip ownership role.
        } else if (sort_keys_buffer.is_valid()) {
            if (sort_keys_external) {
                _forget_resource(sort_keys_buffer);
                sort_keys_buffer = RID();
            } else {
                RenderingDevice *fallback_device = sort_resource_device ? sort_resource_device : compute_rd;
                _free_owned_resource(fallback_device, sort_keys_buffer);
            }
        }

        if (!(sort_keys_buffer.is_valid() && sort_keys_buffer == inputs.sort_key_buffer && !sort_keys_external)) {
            sort_keys_buffer = inputs.sort_key_buffer;
            sort_keys_external = inputs.sort_key_buffer.is_valid();
            if (sort_keys_external) {
                _track_resource(inputs.sort_key_buffer, new_key_owner, false, "external_sort_keys");
                sort_resource_device = new_key_owner;
            }
        }
    }
    if (sort_keys_external && sort_indices_external && sort_keys_buffer.is_valid() && sort_indices_buffer.is_valid() &&
            device_manager.is_valid()) {
        RenderingDevice *key_owner = device_manager->get_resource_owner(sort_keys_buffer, compute_rd ? compute_rd : rd);
        RenderingDevice *index_owner = device_manager->get_resource_owner(sort_indices_buffer, compute_rd ? compute_rd : rd);
        ERR_FAIL_NULL_V_MSG(key_owner, false, "[GPUSortingPipeline] Missing owner for external sort key buffer");
        ERR_FAIL_NULL_V_MSG(index_owner, false, "[GPUSortingPipeline] Missing owner for external sort index buffer");
        ERR_FAIL_COND_V_MSG(key_owner != index_owner, false,
                "[GPUSortingPipeline] External sort key/index buffers must share the same owner device");
        sort_resource_device = key_owner;
    }
    *sort_ctx.runtime.sort_keys_external = sort_keys_external;
    *sort_ctx.runtime.sort_indices_external = sort_indices_external;
    *sort_ctx.runtime.sort_buffers_pipeline_managed = false;
    *sort_ctx.runtime.sort_buffer_capacity = max_visible_splats;

    if (depth_uniform_set.is_valid()) {
        _free_owned_resource(sort_resource_device ? sort_resource_device : compute_rd, depth_uniform_set, true);
    }
    if (instance_count_uniform_set.is_valid()) {
        _free_owned_resource(instance_count_resource_device ? instance_count_resource_device : compute_rd, instance_count_uniform_set, true);
    }
    if (instance_chunk_dispatch_uniform_set.is_valid()) {
        _free_owned_resource(instance_chunk_dispatch_resource_device ? instance_chunk_dispatch_resource_device : compute_rd,
                instance_chunk_dispatch_uniform_set, true);
    }

    uint32_t group_x = (inputs.max_chunk_splats + (GaussianSplatting::kSortWorkgroupSize - 1)) /
            GaussianSplatting::kSortWorkgroupSize;
    if (group_x == 0) {
        group_x = 1;
    }

    InstanceDepthParamsGPU params = {};
    const Basis &basis = p_cam_transform.basis;
    const Vector3 &origin = p_cam_transform.origin;
    params.view_matrix[0] = basis[0][0];
    params.view_matrix[1] = basis[1][0];
    params.view_matrix[2] = basis[2][0];
    params.view_matrix[3] = 0.0f;
    params.view_matrix[4] = basis[0][1];
    params.view_matrix[5] = basis[1][1];
    params.view_matrix[6] = basis[2][1];
    params.view_matrix[7] = 0.0f;
    params.view_matrix[8] = basis[0][2];
    params.view_matrix[9] = basis[1][2];
    params.view_matrix[10] = basis[2][2];
    params.view_matrix[11] = 0.0f;
    params.view_matrix[12] = origin.x;
    params.view_matrix[13] = origin.y;
    params.view_matrix[14] = origin.z;
    params.view_matrix[15] = 1.0f;
    // Buffer capacity used as structural guard in depth_compute.glsl.
    // Actual dispatch is GPU-driven via instance_chunk_dispatch.glsl.
    params.visible_chunk_count = MIN(inputs.visible_chunk_count, inputs.max_visible_chunks);
    // BV-17: the HLOD page lookup is bounded by this count, not by the atlas array length (wrong above 2^31 bytes).
    params.atlas_info[0] = inputs.atlas_record_count;
    params.max_visible_splats = max_visible_splats;
    params.pad0 = group_x;
    // C4b (G4), Channel B: request the clamp shader to reset its sticky overflow_flag when the
    // CPU consumed the prior value (see instance_overflow_reset_pending). Cleared right after the
    // clamp dispatch below; re-armed by the async enqueue / sync capture that consumes the flag.
    params.consume_overflow_flag = instance_overflow_reset_pending ? 1u : 0u;
    params.wind_dir_strength[0] = 1.0f;
    params.wind_dir_strength[1] = 0.0f;
    params.wind_dir_strength[2] = 0.0f;
    params.wind_dir_strength[3] = 0.0f;
    params.wind_time_config[0] = 0.0f;
    params.wind_time_config[1] = 1.0f;
    params.wind_time_config[2] = 0.1f;
    params.wind_time_config[3] = 0.0f;
    for (uint32_t i = 0; i < GS_MAX_SPHERE_EFFECTORS; i++) {
        _clear_effector_slot(params.effector_spheres[i], params.effector_configs[i],
                params.effector_opacity_configs[i]);
    }
    params.effector_meta[0] = 0.0f;
    params.effector_meta[1] = float(GS_MAX_SPHERE_EFFECTORS);
    params.effector_meta[2] = 0.0f;
    params.effector_meta[3] = 0.0f;
    const bool scene_effector_payload_applied = _build_effector_payload_from_scene_bindings(inputs.owner_renderer, params.effector_meta,
            params.effector_spheres, params.effector_configs, params.effector_opacity_configs);
    if (ProjectSettings *ps = ProjectSettings::get_singleton()) {
        // #1018: the depth/sort pass reads the wind group through the SAME
        // shared reader as the raster producers. It used to keep its own copy of
        // all eight StringName paths here -- a third hand-kept list. It agreed
        // with the others, so there was no wrong image, but nothing made it
        // agree: a divergence would put the sort's deformation at a different
        // phase from the raster's, which is a sort computed against positions
        // the raster does not draw. Found by independent review on #1033.
        //
        // The applier (apply_wind_to_render_params) is not used here: this pass
        // fills InstanceDepthParamsGPU, not TileRenderParams. Sharing the READER
        // is what matters -- the values, clamps and time derivation are now one
        // definition. check_render_param_family_producers.py's reader rule
        // enforces that no second copy reappears.
        const gs::settings::GSWindSettings wind_settings = gs::settings::get_wind_settings(ps);
        params.wind_dir_strength[0] = wind_settings.direction.x;
        params.wind_dir_strength[1] = wind_settings.direction.y;
        params.wind_dir_strength[2] = wind_settings.direction.z;
        params.wind_dir_strength[3] = MAX(wind_settings.strength, 0.0f);
        // Wall-clock animation time for this frame, shared with the tile
        // pass uniform fill (see FrameState::animation_time_seconds in
        // render_frame_context_manager.h). Replaces a prior
        // `frame_counter / 60` derivation that drifted against script-side
        // real-time animation on non-60Hz frames.
        params.wind_time_config[0] = gs::settings::compute_wind_time_seconds(
                wind_settings, sort_ctx.runtime.animation_time_seconds);
        params.wind_time_config[1] = MAX(wind_settings.frequency, 0.0f);
        params.wind_time_config[2] = wind_settings.spatial_frequency;
        params.wind_time_config[3] = wind_settings.enabled ? 1.0f : 0.0f;

        if (!scene_effector_payload_applied) {
            const gs::settings::GSSphereEffectorSettings sphere_effector_settings = gs::settings::get_sphere_effector_settings(ps, true);
            _build_effector_payload_from_settings(sphere_effector_settings, params.effector_meta,
                    params.effector_spheres, params.effector_configs, params.effector_opacity_configs);
        }
    }

    Projection projection = sort_ctx.view.camera_projection;
    if (projection.get_z_far() <= projection.get_z_near()) {
        projection.set_perspective(60.0f, 16.0f / 9.0f, 0.1f, 1000.0f);
    }
    const Transform3D camera_transform = p_cam_transform.affine_inverse();
    const bool orthographic = projection.is_orthogonal();

    float tiny_splat_screen_radius = 0.0f;
    float min_screen_threshold = 0.0f;
    float max_distance_sq = 0.0f;
    float radius_multiplier = 1.0f;
    float frustum_plane_slack = 1.0f;
    float enable_frustum = 0.0f;
    Size2i viewport_size = Size2i(1280, 720);
    Vector<Plane> frustum_planes;
    if (gpu_culler) {
        const GPUCuller::CullingConfig &cull_config = gpu_culler->get_config();
        const GPUCuller::CullingState &cull_state = gpu_culler->get_state();
        viewport_size = cull_config.last_cull_viewport_size;
        tiny_splat_screen_radius = MAX(cull_state.tiny_splat_screen_radius_px, 0.0f);
        min_screen_threshold = cull_config.lod_enabled ? MAX(cull_config.lod_cached_min_screen_threshold, 0.0f) : 0.0f;
        max_distance_sq = cull_config.lod_enabled ? MAX(cull_config.lod_cached_max_distance_sq, 0.0f) : 0.0f;
        radius_multiplier = MAX(cull_config.cull_radius_multiplier, 0.0f);
        frustum_plane_slack = MAX(cull_config.cull_frustum_plane_slack, 1.0f);
        enable_frustum = cull_config.frustum_culling ? 1.0f : 0.0f;
        if (cull_config.frustum_culling) {
            // HLOD camera-relative frame (gs_camera_relative.glsl): positions are relative to the camera, so the planes
            // of the camera-translated frustum are used (all pass through the origin; no large-offset plane.d).
            frustum_planes = inputs.hlod_relative ?
                    gs_hlod_gpu::camera_relative_frustum_planes(projection, camera_transform) :
                    projection.get_projection_planes(camera_transform);
        }
    }
    if (viewport_size.x <= 0 || viewport_size.y <= 0) {
        const Size2i manual_override = sort_ctx.view.manual_viewport_override;
        if (manual_override.x > 0 && manual_override.y > 0) {
            viewport_size = manual_override;
        } else {
            viewport_size = Size2i(1280, 720);
        }
    }
    const float viewport_height = viewport_size.y > 0 ? float(viewport_size.y) : 720.0f;
    float vertical_scale = Math::abs(projection[1][1]);
    if (vertical_scale <= 0.0f) {
        vertical_scale = 1.0f;
    }
    const float pixel_scale_y = vertical_scale * (viewport_height * 0.5f);

    for (uint32_t i = 0; i < InstanceCullParamsGPU::kFrustumPlaneCount; i++) {
        if (i < uint32_t(frustum_planes.size())) {
            const Plane &plane = frustum_planes[int(i)];
            params.frustum_planes[i][0] = plane.normal.x;
            params.frustum_planes[i][1] = plane.normal.y;
            params.frustum_planes[i][2] = plane.normal.z;
            params.frustum_planes[i][3] = plane.d;
        } else {
            params.frustum_planes[i][0] = 0.0f;
            params.frustum_planes[i][1] = 0.0f;
            params.frustum_planes[i][2] = 0.0f;
            params.frustum_planes[i][3] = 0.0f;
        }
    }
    params.camera_position_ortho[0] = camera_transform.origin.x;
    params.camera_position_ortho[1] = camera_transform.origin.y;
    params.camera_position_ortho[2] = camera_transform.origin.z;
    params.camera_position_ortho[3] = orthographic ? 1.0f : 0.0f;
    params.cull_screen_distance[0] = pixel_scale_y;
    if (inputs.world_submission_active) {
        // Streamed-world path: disable per-splat screen-size, distance,
        // AND frustum culling.  Screen-size/distance thresholds were calibrated
        // for single-asset close-up rendering.  Per-splat frustum is disabled
        // because chunk-level frustum cull is the authority for visibility;
        // source-index remapped chunks may have gaussians whose file-order
        // positions differ from their spatially-partitioned chunk centers.
        params.cull_screen_distance[1] = 0.0f;
        params.cull_screen_distance[2] = 0.0f;
        params.cull_screen_distance[3] = 0.0f;
        params.cull_frustum_radius[0] = radius_multiplier;
        params.cull_frustum_radius[1] = frustum_plane_slack;
        params.cull_frustum_radius[2] = 0.0f; // Disable per-splat frustum — chunk-level cull suffices
        params.cull_frustum_radius[3] = float(inputs.sh_lod_policy);
    } else {
        params.cull_screen_distance[1] = tiny_splat_screen_radius;
        params.cull_screen_distance[2] = min_screen_threshold;
        params.cull_screen_distance[3] = max_distance_sq;
        params.cull_frustum_radius[0] = radius_multiplier;
        params.cull_frustum_radius[1] = frustum_plane_slack;
        params.cull_frustum_radius[2] = enable_frustum;
        params.cull_frustum_radius[3] = float(inputs.sh_lod_policy);
    }

    if (inputs.hlod_relative) { params.cull_frustum_radius[3] = 4.0f; }

    Vector<uint8_t> param_bytes;
    // #798 exclusion rule 2: sizeof(InstanceDepthParamsGPU) is a compile-time constant that
    // does not scale with scene, asset or file data.
    param_bytes.resize(sizeof(InstanceDepthParamsGPU));
    std::memcpy(param_bytes.ptrw(), &params, sizeof(InstanceDepthParamsGPU));
    bool param_dirty = !instance_param_cache_valid ||
            instance_param_cache.size() != param_bytes.size() ||
            std::memcmp(instance_param_cache.ptr(), param_bytes.ptr(), param_bytes.size()) != 0;
    if (param_dirty) {
        compute_rd->buffer_update(instance_param_buffer, 0, param_bytes.size(), param_bytes.ptr());
        instance_param_cache = param_bytes;
        instance_param_cache_valid = true;
    }

    auto append_binding = [&](Vector<GaussianSplatting::ComputeInfrastructure::UniformBindingContract> &r_bindings,
                                  RenderingDevice::UniformType p_type, uint32_t p_binding, const RID &p_resource,
                                  const char *p_label) {
        GaussianSplatting::ComputeInfrastructure::UniformBindingContract contract;
        contract.type = p_type;
        contract.binding = p_binding;
        contract.resource = p_resource;
        contract.label = p_label;
        r_bindings.push_back(contract);
    };

    Vector<GaussianSplatting::ComputeInfrastructure::UniformBindingContract> depth_bindings;
    append_binding(depth_bindings, RD::UNIFORM_TYPE_STORAGE_BUFFER, 0, inputs.atlas_gaussian_buffer, "atlas_gaussian_buffer");
    if (quantized_storage) {
        append_binding(depth_bindings, RD::UNIFORM_TYPE_STORAGE_BUFFER, 1, inputs.quantization_buffer, "quantization_buffer");
    }
    append_binding(depth_bindings, RD::UNIFORM_TYPE_STORAGE_BUFFER, 2, inputs.instance_buffer, "instance_buffer");
    append_binding(depth_bindings, RD::UNIFORM_TYPE_STORAGE_BUFFER, 3, inputs.chunk_meta_buffer, "chunk_meta_buffer");
    append_binding(depth_bindings, RD::UNIFORM_TYPE_STORAGE_BUFFER, 4, inputs.visible_chunk_buffer, "visible_chunk_buffer");
    append_binding(depth_bindings, RD::UNIFORM_TYPE_STORAGE_BUFFER, 5, inputs.splat_ref_buffer, "splat_ref_buffer");
    append_binding(depth_bindings, RD::UNIFORM_TYPE_STORAGE_BUFFER, 6, inputs.sort_key_buffer, "sort_key_buffer");
    append_binding(depth_bindings, RD::UNIFORM_TYPE_STORAGE_BUFFER, 7, inputs.sort_value_buffer, "sort_value_buffer");
    append_binding(depth_bindings, RD::UNIFORM_TYPE_STORAGE_BUFFER, 8, inputs.counter_buffer, "counter_buffer");
    append_binding(depth_bindings, RD::UNIFORM_TYPE_UNIFORM_BUFFER, 9, instance_param_buffer, "instance_param_buffer");
    RID region_buffer = inputs.region_override_buffer;
    if (!region_buffer.is_valid()) {
        if (!neutral_region_overrides.ensure_neutral(compute_rd)) { return false; }
        region_buffer = neutral_region_overrides.get();
    }
    append_binding(depth_bindings, RD::UNIFORM_TYPE_STORAGE_BUFFER, 12, region_buffer, "region_override_buffer");
#ifdef TESTS_ENABLED
    if (GSSplatIdentityTestControl::capture_enabled.load()) {
        ERR_FAIL_COND_V(GSSplatIdentityTestControl::capture_device_id != compute_rd->get_device_instance_id() ||
                !compute_rd->buffer_is_valid(GSSplatIdentityTestControl::capture_buffer), false);
        append_binding(depth_bindings, RD::UNIFORM_TYPE_STORAGE_BUFFER, 13, GSSplatIdentityTestControl::capture_buffer, "gs_game_1_capture");
    }
#endif
    if (inputs.hlod_relative) {
        append_binding(depth_bindings, RD::UNIFORM_TYPE_STORAGE_BUFFER, 10, inputs.hlod_draw_entry_buffer, "hlod_draw_entry_buffer");
        append_binding(depth_bindings, RD::UNIFORM_TYPE_STORAGE_BUFFER, 11, inputs.hlod_page_table_buffer, "hlod_page_table_buffer");
    }

    GaussianSplatting::ComputeInfrastructure::StageValidationHarness stage_validation_harness;
    GaussianSplatting::ComputeInfrastructure::StageValidationInput stage_validation_input;
    stage_validation_input.stage_name = "GPUSort.InstanceDepth.UniformContract";
    stage_validation_input.bindings = depth_bindings;
    GaussianSplatting::ComputeInfrastructure::StageResult stage_validation_result =
            stage_validation_harness.validate(stage_validation_input);
    if (!stage_validation_result.ok()) {
        last_compute_error = GaussianSplatting::ComputeInfrastructure::format_stage_error(
                "GPUSortingPipeline", stage_validation_result);
        GS_LOG_WARN_DEFAULT(last_compute_error);
        return false;
    }

    sort_resource_device = compute_rd;
    GaussianSplatting::ComputeInfrastructure::StageResult depth_uniform_result =
            GaussianSplatting::ComputeInfrastructure::create_uniform_set_checked(
                    compute_rd, depth_compute_shader, 0, depth_bindings,
                    "GPUSort.InstanceDepth.UniformSet",
                    "GS_GPUSortingPipeline_InstanceDepthUniformSet", depth_uniform_set);
    if (!depth_uniform_result.ok()) {
        last_compute_error = _format_stage_failure_with_fallback(depth_uniform_result, true, true);
        GS_LOG_WARN_DEFAULT(last_compute_error);
        return false;
    }
    _track_resource(depth_uniform_set, compute_rd, true, "instance_depth_uniform_set");

    Vector<GaussianSplatting::ComputeInfrastructure::UniformBindingContract> chunk_dispatch_bindings;
    append_binding(chunk_dispatch_bindings, RD::UNIFORM_TYPE_STORAGE_BUFFER, 0, inputs.counter_buffer, "counter_buffer");
    append_binding(chunk_dispatch_bindings, RD::UNIFORM_TYPE_STORAGE_BUFFER, 1, inputs.chunk_dispatch_buffer, "chunk_dispatch_buffer");
    append_binding(chunk_dispatch_bindings, RD::UNIFORM_TYPE_UNIFORM_BUFFER, 2, instance_param_buffer, "instance_param_buffer");

    stage_validation_input = GaussianSplatting::ComputeInfrastructure::StageValidationInput();
    stage_validation_input.stage_name = "GPUSort.InstanceDispatch.UniformContract";
    stage_validation_input.bindings = chunk_dispatch_bindings;
    stage_validation_result = stage_validation_harness.validate(stage_validation_input);
    if (!stage_validation_result.ok()) {
        last_compute_error = GaussianSplatting::ComputeInfrastructure::format_stage_error(
                "GPUSortingPipeline", stage_validation_result);
        GS_LOG_WARN_DEFAULT(last_compute_error);
        return false;
    }

    instance_chunk_dispatch_resource_device = compute_rd;
    GaussianSplatting::ComputeInfrastructure::StageResult chunk_dispatch_uniform_result =
            GaussianSplatting::ComputeInfrastructure::create_uniform_set_checked(
                    compute_rd, instance_chunk_dispatch_shader, 0, chunk_dispatch_bindings,
                    "GPUSort.InstanceDispatch.UniformSet",
                    "GS_GPUSortingPipeline_InstanceChunkDispatchSet", instance_chunk_dispatch_uniform_set);
    if (!chunk_dispatch_uniform_result.ok()) {
        last_compute_error = _format_stage_failure_with_fallback(chunk_dispatch_uniform_result, true, true);
        GS_LOG_WARN_DEFAULT(last_compute_error);
        return false;
    }
    _track_resource(instance_chunk_dispatch_uniform_set, compute_rd, true, "instance_chunk_dispatch_uniform_set");

    Vector<GaussianSplatting::ComputeInfrastructure::UniformBindingContract> clamp_bindings;
    append_binding(clamp_bindings, RD::UNIFORM_TYPE_STORAGE_BUFFER, 0, inputs.counter_buffer, "counter_buffer");
    append_binding(clamp_bindings, RD::UNIFORM_TYPE_STORAGE_BUFFER, 1, inputs.indirect_count_buffer, "indirect_count_buffer");
    append_binding(clamp_bindings, RD::UNIFORM_TYPE_STORAGE_BUFFER, 3, inputs.instance_count_buffer, "instance_count_buffer");
    append_binding(clamp_bindings, RD::UNIFORM_TYPE_UNIFORM_BUFFER, 2, instance_param_buffer, "instance_param_buffer");

    stage_validation_input = GaussianSplatting::ComputeInfrastructure::StageValidationInput();
    stage_validation_input.stage_name = "GPUSort.InstanceCount.UniformContract";
    stage_validation_input.bindings = clamp_bindings;
    stage_validation_result = stage_validation_harness.validate(stage_validation_input);
    if (!stage_validation_result.ok()) {
        last_compute_error = GaussianSplatting::ComputeInfrastructure::format_stage_error(
                "GPUSortingPipeline", stage_validation_result);
        GS_LOG_WARN_DEFAULT(last_compute_error);
        return false;
    }

    instance_count_resource_device = compute_rd;
    GaussianSplatting::ComputeInfrastructure::StageResult clamp_uniform_result =
            GaussianSplatting::ComputeInfrastructure::create_uniform_set_checked(
                    compute_rd, instance_count_clamp_shader, 0, clamp_bindings,
                    "GPUSort.InstanceCount.UniformSet",
                    "GS_GPUSortingPipeline_InstanceCountClampSet", instance_count_uniform_set);
    if (!clamp_uniform_result.ok()) {
        last_compute_error = _format_stage_failure_with_fallback(clamp_uniform_result, true, true);
        GS_LOG_WARN_DEFAULT(last_compute_error);
        return false;
    }
    _track_resource(instance_count_uniform_set, compute_rd, true, "instance_count_clamp_uniform_set");

    stage_validation_input = GaussianSplatting::ComputeInfrastructure::StageValidationInput();
    stage_validation_input.stage_name = "GPUSort.InstanceDispatch.Dispatch";
    stage_validation_input.bindings = chunk_dispatch_bindings;
    stage_validation_input.validate_dispatch = true;
    stage_validation_input.dispatch_x = 1;
    stage_validation_input.dispatch_y = 1;
    stage_validation_input.dispatch_z = 1;
    stage_validation_result = stage_validation_harness.validate(stage_validation_input);
    if (!stage_validation_result.ok()) {
        last_compute_error = GaussianSplatting::ComputeInfrastructure::format_stage_error(
                "GPUSortingPipeline", stage_validation_result);
        GS_LOG_WARN_DEFAULT(last_compute_error);
        return false;
    }

    // BV-04b: GPU timestamp bracket of the depth-key projection (instance chunk dispatch + depth
    // compute + count clamp; was untimed, part of the fixed cost F). An early return below leaves
    // the _Begin unpaired, which reads as "not measured".
    GaussianSplatting::GpuPassTiming::ScopedPassTimestamp projection_timestamp(compute_rd,
            GaussianSplatting::GpuPassTiming::PASS_PROJECTION, g_gpu_sorting_config.enable_stage_timestamps);
    RD::ComputeListID compute_list = compute_rd->compute_list_begin();
    if (compute_list == RD::INVALID_ID) {
        last_compute_error = "[GPU Sort] Failed to begin instance chunk dispatch compute list";
        GS_LOG_WARN_DEFAULT(last_compute_error);
        return false;
    }
    compute_rd->compute_list_bind_compute_pipeline(compute_list, instance_chunk_dispatch_pipeline);
    compute_rd->compute_list_bind_uniform_set(compute_list, instance_chunk_dispatch_uniform_set, 0);
    GaussianSplatting::GpuPassTiming::record_dispatch(compute_rd, GaussianSplatting::GpuPassTiming::PASS_PROJECTION);
    compute_rd->compute_list_dispatch(compute_list, 1, 1, 1);
    compute_rd->compute_list_add_barrier(compute_list);
    compute_rd->compute_list_end();

    compute_list = compute_rd->compute_list_begin();
    if (compute_list == RD::INVALID_ID) {
        last_compute_error = "[GPU Sort] Failed to begin instance depth compute list";
        GS_LOG_WARN_DEFAULT(last_compute_error);
        return false;
    }
    compute_rd->compute_list_bind_compute_pipeline(compute_list, depth_compute_pipeline);
    if (!depth_uniform_set.is_valid()) {
        compute_rd->compute_list_end();
        last_compute_error = "[GPU Sort] depth_uniform_set invalid at bind time";
        GS_LOG_WARN_DEFAULT(last_compute_error);
        return false;
    }
    compute_rd->compute_list_bind_uniform_set(compute_list, depth_uniform_set, 0);
    compute_rd->compute_list_dispatch_indirect(compute_list, inputs.chunk_dispatch_buffer, 0);
    compute_rd->compute_list_add_barrier(compute_list);
    compute_rd->compute_list_end();

    stage_validation_input = GaussianSplatting::ComputeInfrastructure::StageValidationInput();
    stage_validation_input.stage_name = "GPUSort.InstanceCount.Dispatch";
    stage_validation_input.bindings = clamp_bindings;
    stage_validation_input.validate_dispatch = true;
    stage_validation_input.dispatch_x = 1;
    stage_validation_input.dispatch_y = 1;
    stage_validation_input.dispatch_z = 1;
    stage_validation_result = stage_validation_harness.validate(stage_validation_input);
    if (!stage_validation_result.ok()) {
        last_compute_error = GaussianSplatting::ComputeInfrastructure::format_stage_error(
                "GPUSortingPipeline", stage_validation_result);
        GS_LOG_WARN_DEFAULT(last_compute_error);
        return false;
    }

    compute_list = compute_rd->compute_list_begin();
    if (compute_list == RD::INVALID_ID) {
        last_compute_error = "[GPU Sort] Failed to begin instance count clamp compute list";
        GS_LOG_WARN_DEFAULT(last_compute_error);
        return false;
    }
    compute_rd->compute_list_bind_compute_pipeline(compute_list, instance_count_clamp_pipeline);
    if (!instance_count_uniform_set.is_valid()) {
        compute_rd->compute_list_end();
        last_compute_error = "[GPU Sort] instance_count_uniform_set invalid at bind time";
        GS_LOG_WARN_DEFAULT(last_compute_error);
        return false;
    }
    compute_rd->compute_list_bind_uniform_set(compute_list, instance_count_uniform_set, 0);
    compute_rd->compute_list_dispatch(compute_list, 1, 1, 1);
    compute_rd->compute_list_add_barrier(compute_list);
    compute_rd->compute_list_end();
    projection_timestamp.finish();
    // C4b (G4): the clamp above consumed this frame's consume_overflow_flag request. Clear it so
    // a subsequent frame accumulates the sticky flag unless it, too, samples the buffer (which
    // re-arms the reset via the async enqueue / sync capture below).
    instance_overflow_reset_pending = false;

    constexpr uint32_t kInstanceCountAsyncMaxAgeFrames = 8u;
    constexpr uint32_t kInstanceCountAsyncResetAgeFrames = 45u;
    uint32_t pending_count_age_frames = 0;
    if (instance_count_readback_state.pending &&
            sort_ctx.runtime.frame_counter >= instance_count_readback_state.pending_frame_counter) {
        pending_count_age_frames = sort_ctx.runtime.frame_counter - instance_count_readback_state.pending_frame_counter;
    }

    // #764: the sorter is now pinned to its buffer-owner device (sort_resource_device, where the
    // sort's key/value/count buffers live and where sort_async() records), NOT the shared submission
    // device. So sync only when the sort's device differs from the compute device that produced the
    // depth/count buffers. Codex #771: comparing against get_shared_submission_device() made the
    // opt-in split config block on the GPU every frame even though the sort now runs same-device on
    // the buffer owner. On the default config sort_resource_device == compute_rd, so this stays async
    // exactly as before.
    RenderingDevice *sort_submission_device = sort_resource_device ? sort_resource_device : rd;
    const bool cross_device_sort_submission =
            sort_submission_device && sort_submission_device != compute_rd;
    if (cross_device_sort_submission) {
        // Depth/count writes are produced on compute_rd but consumed by the sort on a DIFFERENT
        // device (sort_submission_device). Flush+sync before the cross-device sort submission to
        // avoid consuming stale or incomplete buffers.
        gs_device_utils::safe_submit_and_sync(compute_rd);
    } else {
        gs_device_utils::safe_submit(compute_rd);
    }

    if (trace_enabled) {
        GaussianSplatting::debug_trace_record_event("sort",
                vformat("InstancePipeline depth+clamp dispatched (max_visible_splats=%d group_x=%d)",
                        max_visible_splats, group_x),
                false);
    }

    // Keep the opt-in 32-bit configuration on its old route even when the previous viewport
    // forced a 64-bit fallback: this frame's resized tile grid may fit 32 bits again.
    const bool omit_presort = g_gpu_sorting_config.key_bits == 64u &&
            !GaussianSplatting::depth_presort_required(inputs.hlod_relative, inputs.tile_sort_key_bits)
#ifdef TESTS_ENABLED
            && !GSSortOrderTestControl::hlod_presort_forced()
#endif
            ;
#ifdef TESTS_ENABLED
    if (GSSortOrderTestControl::permute_splat_slots.load() &&
            !test_permute_splat_slots(compute_rd)) {
        last_compute_error = "Test splat-slot permutation failed";
        return false;
    }
#endif
    SortOperationResult sort_result;
    if (omit_presort) {
        depth_sort_report.record_omitted();
        GaussianSplatting::GpuPassTiming::record_omission(compute_rd, GaussianSplatting::GpuPassTiming::PASS_PRESORT);
    } else {
        SortOperationParams sort_params;
        sort_params.element_count = max_visible_splats;
        sort_params.keys_buffer = inputs.sort_key_buffer;
        sort_params.values_buffer = inputs.sort_value_buffer;
        sort_params.count_buffer = inputs.instance_count_buffer;
        if (trace_enabled) {
            GaussianSplatting::debug_trace_record_event("sort",
                    "InstancePipeline calling sort_async() with instance count buffer",
                    false);
        }
        // BV-04b: the depth pre-sort brackets itself (RadixSort indirect path) with this frame's
        // GPU-timing serial under its own label, never the overlap sort's.
        if (gpu_sorter.is_valid()) {
            gpu_sorter->set_dispatch_timing_pass(GaussianSplatting::GpuPassTiming::PASS_PRESORT);
            gpu_sorter->set_timestamp_label_prefix(GaussianSplatting::GpuPassTiming::label_prefix(
                    GaussianSplatting::GpuPassTiming::PASS_PRESORT));
            gpu_sorter->set_pending_frame_label_serial(GaussianSplatting::GpuPassTiming::current_frame_serial());
        }
        sort_result = sort_async(sort_params);
        if (!sort_result.success) {
            GS_LOG_WARN_DEFAULT(vformat("[GPU Sort] Instance pipeline sort failed: %s", sort_result.error));
            if (trace_enabled) {
                GaussianSplatting::debug_trace_record_event("sort",
                        vformat("InstancePipeline SORT FAILED: %s", sort_result.error),
                        true);
            }
            return false;
        }
        if (trace_enabled) {
            GaussianSplatting::debug_trace_record_event("sort",
                    vformat("InstancePipeline sort SUCCESS: time=%.2fms", sort_result.gpu_time_ms),
                    false);
        }
    }

    const bool debug_sync_requested =
            g_gpu_sorting_config.enable_prefix_readback || g_gpu_sorting_config.debug_validate_prefix;
    const gs_sort_policy::ReadbackPolicy readback_policy =
            gs_sort_policy::resolve_readback_policy(debug_sync_requested,
                    g_gpu_sorting_config.profiling_preserve_gpu_timestamps);

    // Resolve visible count with policy-driven async/sync behavior.
    // Bootstrap may use one synchronous sample, while steady-state always
    // consumes async-published counts to avoid frame-time stalls.
    const uint32_t safe_max = (sort_buffer_capacity > 0)
            ? MIN(max_visible_splats, sort_buffer_capacity)
            : max_visible_splats;
    // Bound reused async counts by the current-frame visible chunk budget so we
    // do not render stale tails from prior high-visibility frames.
    const uint32_t visible_chunk_budget = MIN(inputs.visible_chunk_count, inputs.max_visible_chunks);
    uint32_t current_frame_safe_max = safe_max;
    if (visible_chunk_budget == 0 || inputs.max_chunk_splats == 0) {
        current_frame_safe_max = 0;
    } else {
        const uint64_t chunk_budget_splats_u64 = uint64_t(visible_chunk_budget) * uint64_t(inputs.max_chunk_splats);
        const uint32_t chunk_budget_splats = chunk_budget_splats_u64 > uint64_t(UINT32_MAX)
                ? UINT32_MAX
                : uint32_t(chunk_budget_splats_u64);
        current_frame_safe_max = MIN(current_frame_safe_max, chunk_budget_splats);
    }

    // Bootstrap with one synchronous sample so startup/reset frames do not
    // publish zero visible splats before async callbacks arrive.
    if (!last_instance_count.valid &&
            !instance_count_readback_state.bootstrap_sync_attempted &&
            readback_policy.allow_sync_bootstrap &&
            compute_rd &&
            inputs.instance_count_buffer.is_valid()) {
        instance_count_readback_state.bootstrap_sync_attempted = true;
        (*sort_ctx.runtime.instance_sort_sync_fallback_count)++;
        _capture_instance_count_sync(compute_rd, inputs.instance_count_buffer,
                sort_ctx.runtime.frame_counter, current_frame_safe_max);
    }

    const bool stale_pending_readback =
            instance_count_readback_state.pending &&
            sort_ctx.runtime.frame_counter >= instance_count_readback_state.pending_frame_counter &&
            pending_count_age_frames > kInstanceCountAsyncMaxAgeFrames;
    if (stale_pending_readback) {
        // Once pending async readback is stale, recover immediately with a sync snapshot
        // so visibility changes are not masked until the much later hard-reset window.
        if (compute_rd && inputs.instance_count_buffer.is_valid() && readback_policy.allow_sync_pending_readback) {
            (*sort_ctx.runtime.instance_sort_sync_fallback_count)++;
            const uint32_t stale_age_frames = pending_count_age_frames;
            // Invalidate the stale async request so its callback cannot overwrite the
            // refreshed count and so we can immediately enqueue a fresh async readback.
            _reset_instance_count_readback_state(false);

            if (!_capture_instance_count_sync(compute_rd, inputs.instance_count_buffer,
                        sort_ctx.runtime.frame_counter, current_frame_safe_max)) {
                static uint32_t stale_readback_log_counter = 0;
                stale_readback_log_counter++;
                if (stale_readback_log_counter == 1 || (stale_readback_log_counter % 120u) == 0u) {
                    GS_LOG_WARN_DEFAULT(vformat("[GPU Sort] Stale instance-count async readback recovery failed (age_frames=%d)",
                            int(stale_age_frames)));
                }
            }
        } else if (pending_count_age_frames > kInstanceCountAsyncResetAgeFrames) {
            // Extremely stale async requests are dropped to re-arm a fresh async readback
            // without introducing a blocking sync in strict async modes.
            _reset_instance_count_readback_state(false);
            static uint32_t stale_reset_log_counter = 0;
            stale_reset_log_counter++;
            if (stale_reset_log_counter == 1 || (stale_reset_log_counter % 240u) == 0u) {
                GS_LOG_WARN_DEFAULT(vformat("[GPU Sort] Dropping stale async count readback without sync (age_frames=%d, policy=%s)",
                        int(pending_count_age_frames),
                        gs_sort_policy::mode_name(readback_policy.mode)));
            }
        }
    }

    uint32_t resolved_visible = 0;
    int64_t resolved_visible_source_frame = -1;
    if (last_instance_count.valid) {
        resolved_visible = MIN(last_instance_count.count, current_frame_safe_max);
        resolved_visible_source_frame = last_instance_count.source_frame();
    }

    if (compute_rd && inputs.instance_count_buffer.is_valid() && !instance_count_readback_state.pending) {
        const Error count_err = _enqueue_instance_count_readback(
                compute_rd, inputs.instance_count_buffer, sort_ctx.runtime.frame_counter);
        if (count_err != OK) {
            bool enqueue_sync_fallback_used = false;
            if (compute_rd && inputs.instance_count_buffer.is_valid() && readback_policy.allow_sync_enqueue_fallback) {
                // Preserve count freshness when async enqueue fails, while honoring strict
                // async/timestamp-preserving policy modes that disallow blocking fallbacks.
                (*sort_ctx.runtime.instance_sort_sync_fallback_count)++;
                enqueue_sync_fallback_used = _capture_instance_count_sync(
                        compute_rd, inputs.instance_count_buffer, sort_ctx.runtime.frame_counter,
                        current_frame_safe_max, &resolved_visible);
                if (enqueue_sync_fallback_used) {
                    resolved_visible_source_frame = last_instance_count.source_frame();
                }
            }
            GS_LOG_WARN_DEFAULT(vformat("[GPU Sort] Instance pipeline async count readback enqueue failed: err=%d", int(count_err)));
            if (trace_enabled) {
                GaussianSplatting::debug_trace_record_event("sort",
                        vformat("InstancePipeline async count readback failed: err=%d policy=%s sync_fallback=%s visible=%d",
                                int(count_err),
                                gs_sort_policy::mode_name(readback_policy.mode),
                                enqueue_sync_fallback_used ? "YES" : "NO",
                                int(resolved_visible)),
                        true);
            }
        }
    }
    *sort_ctx.runtime.sorted_splat_count = resolved_visible;
    // A current-frame bound on an older sample does not refresh its provenance.
    last_published_instance_count_source_frame = resolved_visible_source_frame;
    sort_ctx.runtime.visible_splat_count->store(resolved_visible, std::memory_order_release);
    if (trace_enabled) {
        GaussianSplatting::debug_trace_record_event("sort",
                vformat("InstancePipeline COMPLETE: sorted_budget=%d",
                        *sort_ctx.runtime.sorted_splat_count),
                false);
    }
    *sort_ctx.runtime.sort_time_ms = sort_result.gpu_time_ms;
    *sort_ctx.runtime.sort_submission_time_ms = sort_result.gpu_time_ms;
    *sort_ctx.runtime.sort_wait_time_ms = 0.0f;
    *sort_ctx.runtime.async_sort_used = true;
    *sort_ctx.runtime.async_sort_waited = false;
    *sort_ctx.runtime.async_overlap_efficiency = 0.0f;
    last_compute_error = String();
    return true;
}

bool GPUSortingPipeline::sort_gaussians_gpu(const Transform3D &p_cam_transform, const SortFrameContext &p_context) {
    depth_sort_report.state = GaussianSplatting::SortStabilityState::NOT_MEASURED;
    if (GaussianSplatting::debug_trace_is_enabled()) {
        GaussianSplatting::debug_trace_record_event("sort",
                vformat("SortGaussiansGPU ENTER: inst_pipe=YES inst_inputs_valid=%s",
                        instance_inputs_valid ? "YES" : "NO"),
                false);
    }
    if (instance_inputs_valid) {
        if (_sort_instance_pipeline(p_cam_transform, p_context)) {
            return true;
        }
    }
    // Legacy GPU depth sort shader path has been retired alongside instance-only compute shaders.
    // Keep the legacy CPU sort fallback in RenderSortingOrchestrator.
    return false;
}

SortOperationResult GPUSortingPipeline::sort(const SortOperationParams &p_params) {
    SortOperationResult result;
    result.completion_mode = SortCompletionMode::FAILED;

    if (!gpu_sorter.is_valid()) {
        result.error_code = SortOperationErrorCode::SORTER_NOT_INITIALIZED;
        result.fallback_policy = _fallback_policy_for_error(result.error_code);
        result.error = "Sorter not initialized";
        return result;
    }

    if (!p_params.keys_buffer.is_valid() || !p_params.values_buffer.is_valid()) {
        result.error_code = !p_params.keys_buffer.is_valid()
                ? SortOperationErrorCode::INVALID_KEYS_BUFFER
                : SortOperationErrorCode::INVALID_VALUES_BUFFER;
        result.fallback_policy = _fallback_policy_for_error(result.error_code);
        result.error = "Invalid buffer handles";
        return result;
    }

    Error err = OK;
    if (p_params.count_buffer.is_valid()) {
        if (!gpu_sorter->supports_indirect()) {
            result.error_code = SortOperationErrorCode::UNSUPPORTED_INDIRECT;
            result.fallback_policy = _fallback_policy_for_error(result.error_code);
            result.error = "Sorter does not support indirect count";
            return result;
        }
        _arm_depth_order_audit(p_params);
        err = gpu_sorter->sort_indirect(p_params.keys_buffer, p_params.values_buffer, p_params.count_buffer);
        _finish_depth_order_audit(err == OK);
    } else {
        if (p_params.element_count == 0) {
            result.error_code = SortOperationErrorCode::INVALID_ELEMENT_COUNT;
            result.fallback_policy = _fallback_policy_for_error(result.error_code);
            result.error = "Invalid element count";
            return result;
        }
        _arm_depth_order_audit(p_params);
        err = gpu_sorter->sort(p_params.keys_buffer, p_params.values_buffer, p_params.element_count);
        _finish_depth_order_audit(err == OK);
    }
    if (err != OK) {
        result.error_code = _map_preflight_error(gpu_sorter->get_last_preflight_error());
        if (result.error_code == SortOperationErrorCode::NONE) {
            result.error_code = SortOperationErrorCode::SORT_SUBMISSION_FAILED;
        }
        result.fallback_policy = _fallback_policy_for_error(result.error_code);
        result.error = vformat("Sort failed with error %d", (int)err);
        return result;
    }

    gpu_sorter->wait_for_completion();
	sorting_in_progress = false;
	result.success = true;
	result.error_code = SortOperationErrorCode::NONE;
	result.fallback_policy = SortRendererFallbackPolicy::NONE;
    result.completion_mode = SortCompletionMode::SYNC_COMPLETED;
	result.gpu_time_ms = gpu_sorter->get_last_sort_time_ms();
	if (g_gpu_sorting_config.validate_sorted_output) {
		const uint32_t sorter_capacity = gpu_sorter->get_max_elements();
		const uint32_t key_stride_bytes = _get_sort_key_stride_bytes();
		RenderingDevice *fallback_device = sort_resource_device ? sort_resource_device : rd;
		uint32_t effective_count = 0;
		String validation_error;
		if (!_resolve_effective_sort_count(p_params, device_manager, fallback_device,
				sorter_capacity, effective_count, validation_error)) {
			GS_LOG_ERROR_DEFAULT(validation_error);
			result.success = false;
			result.error_code = SortOperationErrorCode::INVALID_COUNT_BUFFER;
			result.fallback_policy = _fallback_policy_for_error(result.error_code);
            result.completion_mode = SortCompletionMode::FAILED;
			result.error = validation_error;
			return result;
		}
		if (effective_count > 1) {
			RenderingDevice *keys_device =
					_resolve_buffer_owner_device(device_manager, p_params.keys_buffer, fallback_device);
			if (!keys_device) {
				result.success = false;
				result.error_code = SortOperationErrorCode::RESOURCE_DEVICE_UNAVAILABLE;
				result.fallback_policy = _fallback_policy_for_error(result.error_code);
                result.completion_mode = SortCompletionMode::FAILED;
				result.error = "[GPU Sort Validation] Missing owner device for key buffer";
				GS_LOG_ERROR_DEFAULT(result.error);
				return result;
			}
			if (!_validate_sorted_key_order(keys_device, p_params.keys_buffer,
					effective_count, key_stride_bytes, validation_error)) {
				GS_LOG_ERROR_DEFAULT(validation_error);
				result.success = false;
				result.error_code = SortOperationErrorCode::SORT_SUBMISSION_FAILED;
				result.fallback_policy = _fallback_policy_for_error(result.error_code);
                result.completion_mode = SortCompletionMode::FAILED;
				result.error = validation_error;
				return result;
			}
		}
	}
	return result;
}

SortOperationResult GPUSortingPipeline::sort_async(const SortOperationParams &p_params) {
    SortOperationResult result;
    result.completion_mode = SortCompletionMode::FAILED;

    if (!gpu_sorter.is_valid()) {
        result.error_code = SortOperationErrorCode::SORTER_NOT_INITIALIZED;
        result.fallback_policy = _fallback_policy_for_error(result.error_code);
        result.error = "Sorter not initialized";
        return result;
    }

    if (!p_params.keys_buffer.is_valid() || !p_params.values_buffer.is_valid()) {
        result.error_code = !p_params.keys_buffer.is_valid()
                ? SortOperationErrorCode::INVALID_KEYS_BUFFER
                : SortOperationErrorCode::INVALID_VALUES_BUFFER;
        result.fallback_policy = _fallback_policy_for_error(result.error_code);
        result.error = "Invalid buffer handles";
        return result;
    }

    const bool validation_forces_sync = g_gpu_sorting_config.validate_sorted_output;
    const bool sorter_supports_true_async = gpu_sorter->supports_true_async();
    if (validation_forces_sync || !sorter_supports_true_async) {
        result = sort(p_params);
        if (result.success) {
            result.completion_mode = sorter_supports_true_async ? SortCompletionMode::SYNC_COMPLETED : SortCompletionMode::FALLBACK_USED;
        }
        return result;
    }

    sorting_in_progress = true;
    if (p_params.count_buffer.is_valid()) {
        if (!gpu_sorter->supports_indirect()) {
            result.error_code = SortOperationErrorCode::UNSUPPORTED_INDIRECT;
            result.fallback_policy = _fallback_policy_for_error(result.error_code);
            result.error = "Sorter does not support indirect count";
            sorting_in_progress = false;
            return result;
        }
        _arm_depth_order_audit(p_params);
        result.timeline_value = gpu_sorter->sort_indirect_async(p_params.keys_buffer, p_params.values_buffer, p_params.count_buffer);
        _finish_depth_order_audit(result.timeline_value != 0);
    } else {
        if (p_params.element_count == 0) {
            result.error_code = SortOperationErrorCode::INVALID_ELEMENT_COUNT;
            result.fallback_policy = _fallback_policy_for_error(result.error_code);
            result.error = "Invalid element count";
            sorting_in_progress = false;
            return result;
        }
        _arm_depth_order_audit(p_params);
        result.timeline_value = gpu_sorter->sort_async(p_params.keys_buffer, p_params.values_buffer, p_params.element_count);
        _finish_depth_order_audit(result.timeline_value != 0);
    }
    current_sort_timeline_value = result.timeline_value;
    last_sort_submission_value = result.timeline_value;

	if (result.timeline_value == 0) {
		result.error_code = _map_preflight_error(gpu_sorter->get_last_preflight_error());
		if (result.error_code == SortOperationErrorCode::NONE) {
            result.error_code = SortOperationErrorCode::SORT_SUBMISSION_FAILED;
        }
        result.fallback_policy = _fallback_policy_for_error(result.error_code);
        result.error = "Async sort submission did not produce a valid timeline value";
        sorting_in_progress = false;
		return result;
	}

	result.success = true;
	result.error_code = SortOperationErrorCode::NONE;
	result.fallback_policy = SortRendererFallbackPolicy::NONE;
    result.completion_mode = SortCompletionMode::ASYNC_PENDING;
    result.gpu_time_ms = gpu_sorter->get_last_sort_time_ms();
    return result;
}

void GPUSortingPipeline::wait_for_completion() {
    if (gpu_sorter.is_valid()) {
        gpu_sorter->wait_for_completion();
    }
    sorting_in_progress = false;
}

float GPUSortingPipeline::get_last_sort_time_ms() const {
    if (gpu_sorter.is_valid()) {
        return gpu_sorter->get_last_sort_time_ms();
    }
    return 0.0f;
}

SortingMetrics GPUSortingPipeline::get_metrics() const {
    if (gpu_sorter.is_valid()) {
        SortingMetrics metrics = gpu_sorter->get_metrics();
        // M0 (real per-pass counters): the GPU-driven instance-pipeline sort dispatches via
        // sort_indirect_async, whose element count lives in a GPU count buffer, so the sorter
        // records last_element_count = 0 / known = false. Backfill the already-resolved instance
        // visible count (from the prior-frame async count readback; no new GPU work / readback).
        // Guarded so it never clobbers a real count set by the sync / non-indirect sort paths.
        if (!metrics.last_element_count_known && last_instance_count.valid) {
            metrics.last_element_count = last_instance_count.count;
            metrics.last_element_count_known = true;
        }
        return metrics;
    }
    return SortingMetrics();
}


uint64_t GPUSortingPipeline::_route_live_bytes() const {
    uint64_t bytes = 0;
    return get_allocated_buffer_bytes(bytes) ? bytes : 0u;
}

bool GPUSortingPipeline::get_allocated_buffer_bytes(uint64_t &r_bytes) const {
    r_bytes = 0;
    if (gpu_sorter.is_valid() && !gpu_sorter->get_allocated_buffer_bytes(r_bytes)) { return false; }
    // Reject cross-device legacy staging for this bounded resident route.
    if (local_depth_keys_buffer.is_valid() || local_splat_indices_buffer.is_valid() || local_visible_indices_buffer.is_valid() ||
            culled_position_buffer.is_valid() || !rd) { return false; }
    if (sort_keys_buffer.is_valid() && !sort_keys_external) {
        if (!rd->buffer_is_valid(sort_keys_buffer)) { return false; }
        r_bytes += uint64_t(sort_buffer_capacity) * sizeof(uint32_t) * 2u;
    }
    if (sort_indices_buffer.is_valid() && !sort_indices_external) {
        if (!rd->buffer_is_valid(sort_indices_buffer)) { return false; }
        r_bytes += uint64_t(sort_buffer_capacity) * sizeof(uint32_t);
    }
    if (instance_param_buffer.is_valid()) {
        if (!rd->buffer_is_valid(instance_param_buffer)) { return false; }
        r_bytes += sizeof(InstanceDepthParamsGPU);
    }
    return true;
}

// #1544 (A2b-1): sort order contract of the depth stage and the depth-sort order audit.
//
// The audit (compute/depth_sort_order_audit.glsl) is recorded into the depth sort's own compute list
// through the sorter's post-sort recorder, like the overlap sort's total-order pass (tile_render_order.cpp).
// Only RadixSort's indirect path calls the recorder; a depth sort that ran without it is counted in
// depth_order_audit_missing_sorts and warned once, never passed off as audited.
void GPUSortingPipeline::_arm_depth_order_audit(const SortOperationParams &p_params) {
    depth_order_audit_recorded = false;
    if (!gpu_sorter.is_valid()) {
        return;
    }
    gpu_sorter->set_post_sort_recorder(nullptr);
#ifdef TESTS_ENABLED
    if (GSSortOrderTestControl::disable_depth_order_audit.load()) {
        return;
    }
#endif
    if (!p_params.count_buffer.is_valid() || !p_params.keys_buffer.is_valid()) {
        return;
    }
    RenderingDevice *fallback_device = sort_resource_device ? sort_resource_device : rd;
    RenderingDevice *keys_device = _resolve_buffer_owner_device(device_manager, p_params.keys_buffer, fallback_device);
    if (!keys_device) {
        return;
    }
    // Resources are created here, outside the sort's compute list (buffer creation uploads data).
    _ensure_depth_order_audit_resources(keys_device);
    if (!depth_order_audit_pipeline.is_valid() || !depth_order_audit_stats_buffer.is_valid()) {
        return;
    }
    _poll_depth_order_audit();
    const RID keys_buffer = p_params.keys_buffer;
    const RID count_buffer = p_params.count_buffer;
    const uint32_t key_words = _get_sort_key_stride_bytes() / sizeof(uint32_t);
    const uint32_t capacity = gpu_sorter->get_max_elements();
    GPUSortingPipeline *self = this;
    gpu_sorter->set_post_sort_recorder([self, keys_buffer, count_buffer, key_words, capacity](RenderingDevice *p_device,
                                               RenderingDevice::ComputeListID p_compute_list) {
        return self->_record_depth_order_audit(p_device, p_compute_list, keys_buffer, count_buffer, key_words, capacity);
    });
}

void GPUSortingPipeline::_finish_depth_order_audit(bool p_sort_ran) {
    if (!gpu_sorter.is_valid()) {
        return;
    }
    gpu_sorter->set_post_sort_recorder(nullptr);
    if (!p_sort_ran) {
        return;
    }
    // The contract reads the report of the sorter that actually ran, not the requested algorithm.
    const bool stable = gpu_sorter->is_stable_sort();
    depth_sort_report.record(stable, gpu_sorter->get_algorithm_name());
    if (!stable && depth_sort_report.not_stable_sorts == 1u) {
        GS_LOG_WARN_DEFAULT(vformat("[GPUSortingPipeline] #1544: the depth sort ran on an unstable sorter (%s); the sort order contract reports instanced_sort_not_stable",
                gpu_sorter->get_algorithm_name()));
    }
    if (!depth_order_audit_recorded) {
        const uint64_t missing = ++depth_order_audit_missing_sorts;
        if (missing == 1u) {
            GS_LOG_WARN_DEFAULT("[GPUSortingPipeline] #1544: a depth sort ran without its order audit; depth_sort_equal_key_pairs does not cover it (depth_order_audit_missing_sorts)");
        }
    }
}

bool GPUSortingPipeline::_record_depth_order_audit(RenderingDevice *p_device, RenderingDevice::ComputeListID p_compute_list,
        RID p_keys_buffer, RID p_count_buffer, uint32_t p_key_words, uint32_t p_capacity) {
    depth_order_audit_recorded = false;
    if (!p_device || p_compute_list == RenderingDevice::INVALID_ID || p_device != depth_order_audit_device ||
            !depth_order_audit_pipeline.is_valid() || !depth_order_audit_shader.is_valid() ||
            !depth_order_audit_stats_buffer.is_valid() || p_capacity == 0u) {
        return false;
    }
    // The previous sort's set has been submitted; release it before building this one.
    if (depth_order_audit_uniform_set.is_valid()) {
        _free_owned_resource(depth_order_audit_device, depth_order_audit_uniform_set, true);
        depth_order_audit_uniform_set = RID();
    }
    Vector<RenderingDevice::Uniform> uniforms;
    auto bind = [&](int p_binding, RID p_buffer) {
        RenderingDevice::Uniform uniform;
        uniform.uniform_type = RenderingDevice::UNIFORM_TYPE_STORAGE_BUFFER;
        uniform.binding = p_binding;
        uniform.append_id(p_buffer);
        uniforms.push_back(uniform);
    };
    bind(0, p_keys_buffer);
    {
        // IndirectDispatchLayout (element_count at byte 12); pinned to AuditCount (binding 1) by
        // check_gaussian_layout_sync.py.
        RD::Uniform count_uniform;
        count_uniform.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
        count_uniform.binding = 1;
        count_uniform.append_id(p_count_buffer);
        uniforms.push_back(count_uniform);
    }
    bind(2, depth_order_audit_stats_buffer);
    const RID uniform_set = p_device->uniform_set_create(uniforms, depth_order_audit_shader, 0);
    if (!uniform_set.is_valid()) {
        ERR_PRINT_ONCE("[GPUSortingPipeline] #1544: failed to create the depth-sort order audit uniform set");
        return false;
    }
    depth_order_audit_uniform_set = uniform_set;
    _track_resource(depth_order_audit_uniform_set, p_device, true, "depth_order_audit_uniform_set");

    GaussianSplatting::DepthSortOrderControlGPU control;
    control.key_words = p_key_words >= 2u ? 2u : 1u;
    control.capacity = p_capacity;
    p_device->compute_list_bind_compute_pipeline(p_compute_list, depth_order_audit_pipeline);
    p_device->compute_list_bind_uniform_set(p_compute_list, uniform_set, 0);
    p_device->compute_list_set_push_constant(p_compute_list, &control, sizeof(control));
    // A direct, bounded dispatch: the count buffer is bound as storage in this list, and the shader
    // loops (grid stride) up to its element_count.
    const uint32_t groups = CLAMP((p_capacity + GaussianSplatting::kDepthSortOrderAuditLocalSize - 1u) /
                    GaussianSplatting::kDepthSortOrderAuditLocalSize,
            1u, 65535u);
    p_device->compute_list_dispatch(p_compute_list, groups, 1, 1);
    depth_order_audit_recorded = true;
    return true;
}

void GPUSortingPipeline::_ensure_depth_order_audit_resources(RenderingDevice *p_device) {
    if (!p_device) {
        return;
    }
    if (depth_order_audit_device && depth_order_audit_device != p_device) {
        _release_depth_order_audit_resources();
    }
    if (!depth_order_audit_shader.is_valid()) {
        static DepthSortOrderAuditShaderRD audit_shader_source;
        static std::once_flag audit_shader_once;
        std::call_once(audit_shader_once, []() {
            audit_shader_source.~DepthSortOrderAuditShaderRD();
            new (&audit_shader_source) DepthSortOrderAuditShaderRD();
            Vector<String> versions;
            versions.push_back("");
            audit_shader_source.initialize(versions);
        });
        RID version = audit_shader_source.version_create();
        if (!version.is_valid()) {
            GS_LOG_WARN_DEFAULT("[GPUSortingPipeline] #1544: failed to create the depth-sort order audit shader version");
            return;
        }
        RS::ShaderNativeSourceCode native_source = audit_shader_source.version_get_native_source_code(version);
        audit_shader_source.version_free(version);
        String compute_source;
        if (!native_source.versions.is_empty()) {
            const RS::ShaderNativeSourceCode::Version &native_version = native_source.versions[0];
            for (int i = 0; i < native_version.stages.size(); i++) {
                if (native_version.stages[i].name == "compute") {
                    compute_source = native_version.stages[i].code;
                    break;
                }
            }
        }
        if (compute_source.is_empty()) {
            GS_LOG_WARN_DEFAULT("[GPUSortingPipeline] #1544: embedded depth-sort order audit shader missing compute stage");
            return;
        }
        GaussianSplatting::ComputeInfrastructure::StageResult compile_result =
                GaussianSplatting::ComputeInfrastructure::compile_compute_shader_from_source(
                        p_device, "GPUSort.DepthOrderAudit.ShaderCompile", compute_source,
                        "GaussianDepthSortOrderAudit", depth_order_audit_shader);
        if (!compile_result.ok()) {
            GS_LOG_WARN_DEFAULT(_format_stage_failure_with_fallback(compile_result, true, true));
            return;
        }
        _track_resource(depth_order_audit_shader, p_device, true, "depth_order_audit_shader");
        depth_order_audit_device = p_device;
    }
    if (!depth_order_audit_pipeline.is_valid()) {
        GaussianSplatting::ComputeInfrastructure::StageResult pipeline_result =
                GaussianSplatting::ComputeInfrastructure::create_pipeline_checked(
                        p_device, depth_order_audit_shader,
                        "GPUSort.DepthOrderAudit.PipelineCreate", depth_order_audit_pipeline);
        if (!pipeline_result.ok()) {
            GS_LOG_WARN_DEFAULT(_format_stage_failure_with_fallback(pipeline_result, true, true));
            return;
        }
        _track_resource(depth_order_audit_pipeline, p_device, true, "depth_order_audit_pipeline");
        depth_order_audit_device = p_device;
    }
    if (!depth_order_audit_stats_buffer.is_valid()) {
        Vector<uint8_t> zeros;
        zeros.resize(sizeof(GaussianSplatting::DepthSortOrderStatsGPU));
        zeros.fill(0);
        depth_order_audit_stats_buffer = p_device->storage_buffer_create(zeros.size(), zeros);
        if (!depth_order_audit_stats_buffer.is_valid()) {
            GS_LOG_ERROR_DEFAULT("[GPUSortingPipeline] #1544: failed to allocate the depth-sort order audit counters");
            return;
        }
        p_device->set_resource_name(depth_order_audit_stats_buffer, "GS_GPUSortingPipeline_DepthOrderAuditStats");
        _track_resource(depth_order_audit_stats_buffer, p_device, true, "depth_order_audit_stats_buffer");
        depth_order_audit_device = p_device;
        depth_order_audit_readback_pending = false;
        cached_depth_order_audit_stats = GaussianSplatting::DepthSortOrderStatsGPU();
        depth_order_audit_samples = 0;
    }
}

void GPUSortingPipeline::_release_depth_order_audit_resources() {
    RenderingDevice *device = depth_order_audit_device ? depth_order_audit_device : (sort_resource_device ? sort_resource_device : rd);
    if (device_manager.is_valid()) {
        // The set binds the stats buffer; free it first.
        _free_owned_resource(device, depth_order_audit_uniform_set, true);
        _free_owned_resource(device, depth_order_audit_pipeline, true);
        _free_owned_resource(device, depth_order_audit_shader);
        _free_owned_resource(device, depth_order_audit_stats_buffer);
    }
    depth_order_audit_uniform_set = RID();
    depth_order_audit_pipeline = RID();
    depth_order_audit_shader = RID();
    depth_order_audit_stats_buffer = RID();
    depth_order_audit_device = nullptr;
    depth_order_audit_recorded = false;
    // A callback still in flight finds no pending read and is dropped.
    depth_order_audit_readback_pending = false;
}

void GPUSortingPipeline::_poll_depth_order_audit() {
    // A 16-byte async copy, issued only while no prior read is in flight; never a sync stall.
    if (!depth_order_audit_device || !depth_order_audit_stats_buffer.is_valid() || depth_order_audit_readback_pending) {
        return;
    }
    Callable callback = callable_mp(this, &GPUSortingPipeline::_on_depth_order_audit_readback);
    if (depth_order_audit_device->buffer_get_data_async(depth_order_audit_stats_buffer, callback, 0,
                sizeof(GaussianSplatting::DepthSortOrderStatsGPU)) == OK) {
        depth_order_audit_readback_pending = true;
    }
}

void GPUSortingPipeline::_on_depth_order_audit_readback(const Vector<uint8_t> &p_data) {
    if (!depth_order_audit_readback_pending) {
        return;
    }
    depth_order_audit_readback_pending = false;
    if ((size_t)p_data.size() < sizeof(GaussianSplatting::DepthSortOrderStatsGPU)) {
        return;
    }
    GaussianSplatting::DepthSortOrderStatsGPU sample;
    std::memcpy(&sample, p_data.ptr(), sizeof(sample));
    cached_depth_order_audit_stats = sample;
    depth_order_audit_samples++;
}

#ifdef TESTS_ENABLED
bool GPUSortingPipeline::test_permute_splat_slots(RenderingDevice *p_device) {
    if ((GaussianSplatting::GpuPassTiming::current_frame_serial() & 1u) == 0u) {
        return true;
    }
    const auto &inputs = instance_inputs;
    const Vector<uint8_t> counts = gs_device_utils::safe_buffer_get_data(p_device, inputs.instance_count_buffer, 0,
            sizeof(GaussianSplatting::IndirectDispatchLayout));
    if (counts.size() != sizeof(GaussianSplatting::IndirectDispatchLayout)) { return false; }
    GaussianSplatting::IndirectDispatchLayout count;
    std::memcpy(&count, counts.ptr(), sizeof(count));
    const uint32_t n = count.element_count;
    if (n > inputs.max_visible_splats) { return false; }
    if (n < 2u) { return true; }
    // Reverse the actual compacted splat domain, not the overlap records or the index indirection.
    // values[i] stays i; each splat's identity, reference and draw entry travel together.
    const RID buffers[] = { inputs.sort_key_buffer, inputs.splat_ref_buffer, inputs.hlod_draw_entry_buffer };
    const uint32_t strides[] = { 8u, 8u, 4u };
    Vector<uint8_t> bytes[3];
    const int buffer_count = inputs.hlod_relative ? 3 : 2;
    for (int b = 0; b < buffer_count; b++) {
        bytes[b] = gs_device_utils::safe_buffer_get_data(p_device, buffers[b], 0, n * strides[b]);
        if (uint64_t(bytes[b].size()) != uint64_t(n) * strides[b]) { return false; }
    }
    uint64_t changed_pairs = 0;
    for (uint32_t i = 0; i < n / 2u; i++) {
        if (std::memcmp(bytes[1].ptr() + i * 8u, bytes[1].ptr() + (n - 1u - i) * 8u, 8u) != 0) {
            changed_pairs++;
        }
        for (int b = 0; b < buffer_count; b++) {
            uint8_t *w = bytes[b].ptrw();
            for (uint32_t byte = 0; byte < strides[b]; byte++) {
                SWAP(w[i * strides[b] + byte], w[(n - 1u - i) * strides[b] + byte]);
            }
        }
    }
    for (int b = 0; b < buffer_count; b++) {
        if (p_device->buffer_update(buffers[b], 0, bytes[b].size(), bytes[b].ptr()) != OK) { return false; }
    }
    GSSortOrderTestControl::permuted_splat_pairs.fetch_add(changed_pairs);
    return true;
}

bool GPUSortingPipeline::test_read_depth_order_audit_stats(GaussianSplatting::DepthSortOrderStatsGPU &r_stats) const {
    if (!depth_order_audit_device || !depth_order_audit_stats_buffer.is_valid()) {
        return false;
    }
    const Vector<uint8_t> bytes = _read_buffer_data_slice(depth_order_audit_device, depth_order_audit_stats_buffer, 0,
            sizeof(GaussianSplatting::DepthSortOrderStatsGPU));
    if ((size_t)bytes.size() < sizeof(GaussianSplatting::DepthSortOrderStatsGPU)) {
        return false;
    }
    std::memcpy(&r_stats, bytes.ptr(), sizeof(r_stats));
    return true;
}
#endif
