#include "splat_identity_test_control.h"
#include "servers/rendering/rendering_server_globals.h"
#include "servers/rendering/renderer_compositor.h"
#include "gs_shadow_caster.h"

#include "hlod_shadow_caster_plan.h"
#include "shader_compilation_helper.h"
#include "../core/gs_vector_alloc.h"
#include "../shaders/gs_shadow_caster.glsl.gen.h"
#include "../shaders/gs_shadow_caster_args.glsl.gen.h"

#include "core/math/math_funcs.h"
#include "core/os/os.h"
#include "servers/rendering/renderer_rd/uniform_set_cache_rd.h"

#include <cstring>

namespace {

// Mirror of `Params` in shaders/gs_shadow_caster.glsl (std430 push constant, 112 bytes).
struct ShadowCasterPushConstant {
	float light_from_frame[16]; // Column-major mat4.
	float viewport[4]; // xy = atlas rect size, z = alpha threshold, w = low-pass dilation (texels^2).
	uint32_t counts[4]; // x = draw records, y = slot stride, z = projection mode (0/1/2), w = opacity multiplier (float bits).
	// x = the records the atlas buffer holds (0 = unknown: the array length). Bounds the atlas index instead of
	// gaussians.length(), which is wrong for an atlas binding above 2^31 bytes on the RTX 3090 (BV-17).
	// y = 1: per-record indirect draws, slot = gl_VertexIndex / 6 (shaders/gs_shadow_caster_args.glsl); zw unused.
	uint32_t atlas[4];
};
static_assert(sizeof(ShadowCasterPushConstant) == 112, "ShadowCasterPushConstant must match gs_shadow_caster.glsl Params");
static_assert(sizeof(ShadowCasterPushConstant) % 16 == 0, "Push constants are reflected in 16-byte units");

RD::Uniform storage_uniform(uint32_t p_binding, RID p_buffer) {
	RD::Uniform u;
	u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
	u.binding = p_binding;
	u.append_id(p_buffer);
	return u;
}

} // namespace

GsSplatShadowCaster::GsSplatShadowCaster() = default;

GsSplatShadowCaster::~GsSplatShadowCaster() {
	clear();
}

void GsSplatShadowCaster::_free_row_cast_buffer() {
	if (row_cast_buffer.is_valid() && row_cast_owner.device) {
		row_cast_owner.device->free(row_cast_buffer);
		freed_buffer_bytes += uint64_t(row_cast_capacity) * sizeof(uint32_t); // PR-11a-3c3 review K-M3: the route ledger retires it.
	}
	row_cast_buffer = RID();
	row_cast_owner.clear();
	row_cast_capacity = 0;
	row_cast_uploaded.clear();
}

bool GsSplatShadowCaster::_upload_row_casts(RenderingDevice *p_device, const LocalVector<uint32_t> &p_row_casts, String &r_error) {
	if (p_row_casts.is_empty()) {
		r_error = "no row cast flags";
		return false;
	}
	if (row_cast_buffer.is_valid() && (!row_cast_owner.matches(p_device) || !p_device->buffer_is_valid(row_cast_buffer))) {
		_free_row_cast_buffer();
	}
	const uint32_t bytes = p_row_casts.size() * sizeof(uint32_t);
	if (!row_cast_buffer.is_valid() || row_cast_capacity < p_row_casts.size()) {
		_free_row_cast_buffer();
		Vector<uint8_t> initial;
		if (!gs_resize_or_fail(initial, int64_t(bytes), "GsSplatShadowCaster row cast flags")) {
			r_error = "row cast staging allocation failed";
			return false;
		}
		memcpy(initial.ptrw(), p_row_casts.ptr(), bytes);
		row_cast_buffer = p_device->storage_buffer_create(bytes, initial);
		if (!row_cast_buffer.is_valid()) {
			r_error = "row cast buffer allocation failed";
			return false;
		}
		p_device->set_resource_name(row_cast_buffer, "GS_ShadowCaster_RowCasts");
		row_cast_owner.set(p_device);
		row_cast_capacity = p_row_casts.size();
		row_cast_uploaded = p_row_casts;
		return true;
	}
	bool same = row_cast_uploaded.size() == p_row_casts.size();
	for (uint32_t i = 0; same && i < p_row_casts.size(); ++i) {
		same = row_cast_uploaded[i] == p_row_casts[i];
	}
	if (!same) {
		if (p_device->buffer_update(row_cast_buffer, 0, bytes, p_row_casts.ptr()) != OK) {
			r_error = "row cast buffer upload failed";
			return false;
		}
		row_cast_uploaded = p_row_casts;
	}
	return true;
}

void GsSplatShadowCaster::_free_shader() {
	pipeline_cache.clear();
	if (shader_owner.device) {
		// The args pipeline is freed with its shader (RD frees dependents); both were created on shader_owner's device.
		if (args_shader.is_valid()) {
			shader_owner.device->free(args_shader);
		}
		if (shader.is_valid()) {
			shader_owner.device->free(shader);
		}
	}
	args_shader = RID();
	args_pipeline = RID();
	shader = RID();
	shader_quantized = false;
	shader_owner.clear();
}

void GsSplatShadowCaster::clear() {
	_free_row_cast_buffer();
	_free_deformation_buffer();
	_free_view_draw_buffer();
	_free_draw_args_buffer();
	_free_shader();
}

Vector<String> GsSplatShadowCaster::payload_defines(bool p_quantized) {
	Vector<String> defines;
	if (p_quantized) {
		defines.push_back("#define USE_QUANTIZED_GAUSSIANS 1\n");
	}
	return defines;
}

void GsSplatShadowCaster::_free_deformation_buffer() {
	if (deformation_buffer.is_valid() && deformation_owner.device) {
		deformation_owner.device->free(deformation_buffer);
		freed_buffer_bytes += sizeof(DeformationUniform);
	}
	deformation_buffer = RID();
	deformation_owner.clear();
}

bool GsSplatShadowCaster::_upload_deformation(RenderingDevice *p_device, const DeformationUniform &p_deformation, String &r_error) {
	if (deformation_buffer.is_valid() && (!deformation_owner.matches(p_device) || !p_device->buffer_is_valid(deformation_buffer))) {
		_free_deformation_buffer();
	}
	if (!deformation_buffer.is_valid()) {
		Vector<uint8_t> initial;
		if (!gs_resize_or_fail(initial, sizeof(DeformationUniform), "GsSplatShadowCaster deformation")) {
			r_error = "caster deformation staging allocation failed";
			return false;
		}
		memcpy(initial.ptrw(), &p_deformation, sizeof(DeformationUniform));
		deformation_buffer = p_device->storage_buffer_create(sizeof(DeformationUniform), initial);
		if (!deformation_buffer.is_valid()) {
			r_error = "caster deformation buffer allocation failed";
			return false;
		}
		deformation_owner.set(p_device);
		p_device->set_resource_name(deformation_buffer, "GS_ShadowCaster_Deformation");
		return true;
	}
	if (p_device->buffer_update(deformation_buffer, 0, sizeof(DeformationUniform), &p_deformation) != OK) {
		_free_deformation_buffer();
		r_error = "caster deformation buffer upload failed";
		return false;
	}
	return true;
}

void GsSplatShadowCaster::_free_view_draw_buffer() {
	if (view_draw_buffer.is_valid() && view_draw_owner.device) {
		view_draw_owner.device->free(view_draw_buffer);
		freed_buffer_bytes += uint64_t(view_draw_capacity) * sizeof(DrawnNodeGPU);
	}
	view_draw_buffer = RID();
	view_draw_owner.clear();
	view_draw_capacity = 0;
}

bool GsSplatShadowCaster::_upload_view_draws(RenderingDevice *p_device, const LocalVector<DrawnNodeGPU> &p_draws, String &r_error) {
	if (p_draws.is_empty()) {
		r_error = "empty view draw list";
		return false;
	}
	if (view_draw_buffer.is_valid() && (!view_draw_owner.matches(p_device) || !p_device->buffer_is_valid(view_draw_buffer))) {
		_free_view_draw_buffer();
	}
	const uint32_t bytes = p_draws.size() * sizeof(DrawnNodeGPU);
	if (!view_draw_buffer.is_valid() || view_draw_capacity < p_draws.size()) {
		_free_view_draw_buffer();
		Vector<uint8_t> initial;
		if (!gs_resize_or_fail(initial, int64_t(bytes), "GsSplatShadowCaster view draws")) {
			r_error = "view draw staging allocation failed";
			return false;
		}
		memcpy(initial.ptrw(), p_draws.ptr(), bytes);
		view_draw_buffer = p_device->storage_buffer_create(bytes, initial);
		if (!view_draw_buffer.is_valid()) {
			r_error = "view draw buffer allocation failed";
			return false;
		}
		p_device->set_resource_name(view_draw_buffer, "GS_ShadowCaster_ViewDraws");
		view_draw_owner.set(p_device);
		view_draw_capacity = p_draws.size();
		return true;
	}
	// Entries past p_draws.size() are stale but never read: the shader bounds records by counts.x (= the list size).
	if (p_device->buffer_update(view_draw_buffer, 0, bytes, p_draws.ptr()) != OK) {
		_free_view_draw_buffer();
		r_error = "view draw buffer upload failed";
		return false;
	}
	return true;
}

void GsSplatShadowCaster::_free_draw_args_buffer() {
	if (draw_args_buffer.is_valid() && draw_args_owner.device) {
		draw_args_owner.device->free(draw_args_buffer);
		freed_buffer_bytes += uint64_t(draw_args_capacity) * kDrawArgsBytes; // The route ledger retires it like the other caster buffers.
	}
	draw_args_buffer = RID();
	draw_args_owner.clear();
	draw_args_capacity = 0;
}

bool GsSplatShadowCaster::_ensure_draw_args_buffer(RenderingDevice *p_device, uint32_t p_records) {
	if (draw_args_buffer.is_valid() && (!draw_args_owner.matches(p_device) || !p_device->buffer_is_valid(draw_args_buffer))) {
		_free_draw_args_buffer();
	}
	if (draw_args_buffer.is_valid() && draw_args_capacity >= p_records) {
		return true; // Commands past p_records are stale but never drawn: draw() issues exactly p_records of them.
	}
	const uint32_t capacity = grown_draw_args_capacity(draw_args_capacity, p_records);
	_free_draw_args_buffer();
	const uint64_t bytes = uint64_t(capacity) * kDrawArgsBytes;
	if (p_records == 0 || bytes > UINT32_MAX) {
		return false;
	}
	draw_args_buffer = p_device->storage_buffer_create(uint32_t(bytes), {}, RD::STORAGE_BUFFER_USAGE_DISPATCH_INDIRECT);
	if (!draw_args_buffer.is_valid()) {
		return false;
	}
	p_device->set_resource_name(draw_args_buffer, "GS_ShadowCaster_DrawArgs");
	draw_args_owner.set(p_device);
	draw_args_capacity = capacity;
	return true;
}

// Writes one draw command per record (shaders/gs_shadow_caster_args.glsl). False: record the direct draw instead.
GsSplatShadowCaster::IndirectRoute GsSplatShadowCaster::_prepare_indirect(RenderingDevice *p_device, RID p_draw_list_buffer, const Inputs &p_inputs) {
#ifdef TESTS_ENABLED
	// GS_TEST_SHADOW_CASTER_FORCE_DIRECT=1 forces the direct reference in a whole running scene, read per draw so a script
	// can alternate direct and indirect frames of one frozen scene (A/B readback of a game frame).
	const bool env_force_direct = OS::get_singleton() &&
			OS::get_singleton()->get_environment("GS_TEST_SHADOW_CASTER_FORCE_DIRECT") == "1";
	if (test_force_direct || env_force_direct) {
		return IndirectRoute::FORCED_DIRECT;
	}
#endif
	if (!args_pipeline.is_valid()) {
		return IndirectRoute::NO_ARGS_PIPELINE;
	}
	if (!indirect_fits(p_inputs.draw_count, p_inputs.slot_stride)) {
		return IndirectRoute::OVER_LIMIT;
	}
	if (!_ensure_draw_args_buffer(p_device, p_inputs.draw_count)) {
		return IndirectRoute::NO_ARGS_BUFFER;
	}
	UniformSetCacheRD *uniform_set_cache = UniformSetCacheRD::get_singleton();
	if (!uniform_set_cache) {
		return IndirectRoute::NO_UNIFORM_SET;
	}
	const RID set = uniform_set_cache->get_cache(args_shader, 0, storage_uniform(0, p_inputs.chunk_meta_buffer),
			storage_uniform(1, p_draw_list_buffer), storage_uniform(2, draw_args_buffer));
	if (!set.is_valid()) {
		return IndirectRoute::NO_UNIFORM_SET;
	}
	const uint32_t push[4] = { p_inputs.draw_count, p_inputs.slot_stride, 0u, 0u };
	const RD::ComputeListID compute_list = p_device->compute_list_begin();
	p_device->compute_list_bind_compute_pipeline(compute_list, args_pipeline);
	p_device->compute_list_bind_uniform_set(compute_list, set, 0);
	p_device->compute_list_set_push_constant(compute_list, push, sizeof(push));
	p_device->compute_list_dispatch(compute_list, (p_inputs.draw_count + 63u) / 64u, 1, 1);
	p_device->compute_list_end();
	return IndirectRoute::INDIRECT;
}

const char *GsSplatShadowCaster::indirect_route_name(IndirectRoute p_route) {
	switch (p_route) {
		case IndirectRoute::NOT_DRAWN: return "not_drawn";
		case IndirectRoute::INDIRECT: return "indirect";
		case IndirectRoute::FORCED_DIRECT: return "forced_direct";
		case IndirectRoute::NO_ARGS_PIPELINE: return "no_args_pipeline";
		case IndirectRoute::OVER_LIMIT: return "over_limit";
		case IndirectRoute::NO_ARGS_BUFFER: return "no_args_buffer";
		case IndirectRoute::NO_UNIFORM_SET: return "no_uniform_set";
	}
	return "unknown";
}

bool GsSplatShadowCaster::_ensure_shader(RenderingDevice *p_device, bool p_quantized, String &r_error) {
#ifdef TESTS_ENABLED
    if (test_game_shader_variant != GSSplatIdentityTestControl::shader_variant()) { clear(); }
    test_game_shader_variant = GSSplatIdentityTestControl::shader_variant();
#endif
	if (shader.is_valid() && !shader_owner.matches(p_device)) {
		clear();
	}
	// The payload layout changed (the bundle was rebuilt raw or quantized): recompile on the same device; the caster-owned
	// buffers do not depend on the payload and stay.
	if (shader.is_valid() && shader_quantized != p_quantized) {
		_free_shader();
	}
	if (shader.is_valid()) {
		return true;
	}
	if (!shader_source_initialized) {
		if (!shader_source) {
			shader_source = std::make_unique<GsShadowCasterShaderRD>();
		}
		Vector<String> versions;
		versions.push_back(String());
		shader_source->initialize(versions);
		shader_source_initialized = true;
	}
	RID shader_version = shader_source->version_create();
	if (!shader_version.is_valid()) {
		r_error = "shadow caster shader version unavailable";
		return false;
	}
	Vector<String> stage_sources = shader_source->version_build_variant_stage_sources(shader_version, 0);
	shader_source->version_free(shader_version);
	if (stage_sources.size() <= RD::SHADER_STAGE_FRAGMENT) {
		r_error = "shadow caster shader stages missing";
		return false;
	}
	Vector<String> defines = payload_defines(p_quantized);
#ifdef TESTS_ENABLED
    defines.push_back(GSSplatIdentityTestControl::shader_defines());
#endif
    String compile_error;
	shader = ShaderCompilationHelper::compile_graphics_shader_on_device(p_device, stage_sources[RD::SHADER_STAGE_VERTEX],
			stage_sources[RD::SHADER_STAGE_FRAGMENT], p_quantized ? "gs_shadow_caster_quantized" : "gs_shadow_caster", defines,
			&compile_error);
	if (!shader.is_valid()) {
		r_error = "shadow caster shader compile failed: " + compile_error;
		return false;
	}
	shader_quantized = p_quantized;
	shader_owner.set(p_device);

	RD::PipelineRasterizationState raster_state;
	raster_state.cull_mode = RD::POLYGON_CULL_DISABLED;
	RD::PipelineDepthStencilState depth_state;
	depth_state.enable_depth_test = true;
	depth_state.enable_depth_write = true;
	// Reverse-Z, as Godot's own shadow casters (scene_shader_forward_clustered.cpp).
	depth_state.depth_compare_operator = RD::COMPARE_OP_GREATER_OR_EQUAL;
	RD::PipelineColorBlendState blend_state = RD::PipelineColorBlendState::create_disabled(0);
	pipeline_cache.setup(shader, RD::RENDER_PRIMITIVE_TRIANGLES, raster_state, RD::PipelineMultisampleState(), depth_state,
			blend_state, 0);

	// The indirect args pass. Optional: without it the caster records the direct draw (same depth, more empty slots).
	if (!args_shader_source) {
		args_shader_source = std::make_unique<GsShadowCasterArgsShaderRD>();
		Vector<String> args_versions;
		args_versions.push_back(String());
		args_shader_source->initialize(args_versions);
	}
	RID args_version = args_shader_source->version_create();
	if (args_version.is_valid()) {
		Vector<String> args_sources = args_shader_source->version_build_variant_stage_sources(args_version, 0);
		args_shader_source->version_free(args_version);
		if (args_sources.size() > RD::SHADER_STAGE_COMPUTE) {
			String args_error;
			args_shader = ShaderCompilationHelper::compile_shader_on_device(p_device, args_sources[RD::SHADER_STAGE_COMPUTE],
					"gs_shadow_caster_args", Vector<String>(), &args_error);
			if (args_shader.is_valid()) {
				args_pipeline = p_device->compute_pipeline_create(args_shader);
			} else {
				WARN_PRINT_ONCE("GS shadow caster: indirect args shader unavailable, casters draw every slot: " + args_error);
			}
		}
	}
	return true;
}

bool GsSplatShadowCaster::draw(RenderingDevice *p_device, RID p_shadow_framebuffer, const Rect2i &p_atlas_rect,
		const Projection &p_light_from_frame, const Inputs &p_inputs, String &r_error) {
	last_indirect = IndirectRoute::NOT_DRAWN; // Until a draw is recorded.
	if (!p_device || !p_shadow_framebuffer.is_valid() || !p_device->framebuffer_is_valid(p_shadow_framebuffer)) {
		r_error = "shadow framebuffer invalid";
		return false;
	}
	if (p_atlas_rect.size.x <= 0 || p_atlas_rect.size.y <= 0 || p_inputs.instance_slots == 0 || p_inputs.draw_count == 0 ||
			p_inputs.slot_stride == 0) {
		r_error = "empty caster draw";
		return false;
	}
	const RID buffers[6] = { p_inputs.atlas_gaussian_buffer, p_inputs.instance_buffer, p_inputs.chunk_meta_buffer,
		p_inputs.draw_list_buffer, p_inputs.page_table_buffer, p_inputs.region_override_buffer };
	for (const RID &buffer : buffers) {
		if (!buffer.is_valid() || !p_device->buffer_is_valid(buffer)) {
			r_error = "caster input buffer invalid on the shadow device";
			return false;
		}
	}
	if (p_inputs.quantized && (!p_inputs.quantization_buffer.is_valid() || !p_device->buffer_is_valid(p_inputs.quantization_buffer))) {
		r_error = "quantized caster payload without a valid quantization table on the shadow device";
		return false;
	}
	if (!_ensure_shader(p_device, p_inputs.quantized, r_error)) {
		return false;
	}
	if (!p_inputs.row_casts || !_upload_row_casts(p_device, *p_inputs.row_casts, r_error)) {
		if (r_error.is_empty()) {
			r_error = "row cast flags missing";
		}
		return false;
	}
	if (!_upload_deformation(p_device, p_inputs.deformation, r_error)) {
		return false;
	}
	RID draw_list_buffer = p_inputs.draw_list_buffer;
	if (p_inputs.view_draws) {
		if (p_inputs.view_draws->size() != p_inputs.draw_count) {
			r_error = "view draw list does not match draw_count";
			return false;
		}
		if (!_upload_view_draws(p_device, *p_inputs.view_draws, r_error)) {
			return false;
		}
		draw_list_buffer = view_draw_buffer;
	}
	UniformSetCacheRD *uniform_set_cache = UniformSetCacheRD::get_singleton();
	if (!uniform_set_cache) {
		_free_deformation_buffer();
		r_error = "uniform set cache unavailable";
		return false;
	}
    LocalVector<RD::Uniform> uniforms;
    uniforms.push_back(storage_uniform(0, buffers[0]));
    uniforms.push_back(storage_uniform(1, buffers[1]));
    uniforms.push_back(storage_uniform(2, buffers[2]));
    uniforms.push_back(storage_uniform(3, draw_list_buffer));
    uniforms.push_back(storage_uniform(4, row_cast_buffer));
    uniforms.push_back(storage_uniform(5, buffers[4]));
    uniforms.push_back(storage_uniform(6, deformation_buffer));
    uniforms.push_back(storage_uniform(7, buffers[5]));
    if (p_inputs.quantized) {
        uniforms.push_back(storage_uniform(9, p_inputs.quantization_buffer)); // ChunkQuantizationGPU[], read at quant_base.
    }
#ifdef TESTS_ENABLED
    if (GSSplatIdentityTestControl::capture_enabled.load()) {
        if (GSSplatIdentityTestControl::capture_device_id != p_device->get_device_instance_id() ||
                !p_device->buffer_is_valid(GSSplatIdentityTestControl::capture_buffer)) {
            r_error = "GS-GAME-1 capture owner/device mismatch"; return false;
        }
        uniforms.push_back(storage_uniform(8, GSSplatIdentityTestControl::capture_buffer));
    }
#endif
    const RID uniform_set = uniform_set_cache->get_cache_vec(shader, 0, uniforms);
	if (!uniform_set.is_valid()) {
		_free_deformation_buffer();
		r_error = "caster uniform set unavailable";
		return false;
	}
	const RID pipeline = pipeline_cache.get_render_pipeline(RD::INVALID_ID, p_device->framebuffer_get_format(p_shadow_framebuffer));
	if (!pipeline.is_valid()) {
		_free_deformation_buffer();
		r_error = "caster pipeline unavailable for the shadow framebuffer format";
		return false;
	}

#ifdef TESTS_ENABLED
    if (GSSplatIdentityTestControl::capture_enabled.load()) {
        const uint32_t frame = RSG::rasterizer ? uint32_t(RSG::rasterizer->get_frame_number()) : 0u;
        p_device->buffer_update(GSSplatIdentityTestControl::capture_buffer, GSSplatIdentityTestControl::capture_shadow_frame_offset, sizeof(frame), &frame);
    }
#endif
	ShadowCasterPushConstant push{};
	for (int c = 0; c < 4; ++c) {
		for (int r = 0; r < 4; ++r) {
			push.light_from_frame[c * 4 + r] = float(p_light_from_frame.columns[c][r]);
		}
	}
	push.viewport[0] = float(p_atlas_rect.size.x);
	push.viewport[1] = float(p_atlas_rect.size.y);
	push.viewport[2] = gs_shadow_caster::kAlphaThreshold;
	push.viewport[3] = gs_shadow_caster::kLowPassTexels2;
	push.counts[0] = p_inputs.draw_count;
	push.counts[1] = p_inputs.slot_stride;
	push.counts[2] = p_inputs.perspective ? 2u : (p_inputs.pancake ? 1u : 0u);
	// The layout stays 96 bytes: the multiplier rides in the spare uint as float bits (uintBitsToFloat in the shader).
	// A non-finite value casts nothing rather than everything.
	const float opacity_multiplier = Math::is_finite(p_inputs.opacity_multiplier) ? MAX(p_inputs.opacity_multiplier, 0.0f) : 0.0f;
	memcpy(&push.counts[3], &opacity_multiplier, sizeof(float));
	push.atlas[0] = p_inputs.atlas_record_count;
	// Before draw_list_begin: the args pass is a compute list, and the shadow framebuffer's draw list must not be open.
	last_indirect = _prepare_indirect(p_device, draw_list_buffer, p_inputs);
	push.atlas[1] = last_indirect == IndirectRoute::INDIRECT ? 1u : 0u;

	RD::DrawListID draw_list = p_device->draw_list_begin(p_shadow_framebuffer, RD::DRAW_DEFAULT_ALL, VectorView<Color>(), 0.0f, 0,
			Rect2(p_atlas_rect));
	if (draw_list == RD::INVALID_ID) {
		_free_deformation_buffer();
		last_indirect = IndirectRoute::NOT_DRAWN;
		r_error = "draw_list_begin failed";
		return false;
	}
	p_device->draw_list_bind_render_pipeline(draw_list, pipeline);
	p_device->draw_list_bind_uniform_set(draw_list, uniform_set, 0);
	p_device->draw_list_set_push_constant(draw_list, &push, sizeof(push));
	if (last_indirect == IndirectRoute::INDIRECT) {
		// One indirect draw per record (drawCount 1: multiDrawIndirect is not queryable through RenderingDevice).
		for (uint32_t record = 0; record < p_inputs.draw_count; ++record) {
			p_device->draw_list_draw_indirect(draw_list, false, draw_args_buffer, record * kDrawArgsBytes, 1, 0);
		}
	} else {
		p_device->draw_list_draw(draw_list, false, p_inputs.instance_slots, 6);
	}
	p_device->draw_list_end();
	return true;
}
