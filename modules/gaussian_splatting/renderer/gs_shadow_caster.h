#ifndef GS_SHADOW_CASTER_H
#define GS_SHADOW_CASTER_H

// GPU half of the HLOD splat shadow caster (#1095, #1163): one graphics pipeline (shaders/gs_shadow_caster.glsl) that
// draws the main view's HLOD draw list as depth-only Gaussian quads into a directional/spot atlas rect or omni cube face.
// Planning and the depth convention live in hlod_shadow_caster_plan.h (device-free, CPU-tested).
//
// Ownership: the shader is compiled on the device passed to draw() and freed through that recorded owner by clear()
// (renderer teardown) or when draw() sees a different device. Uniform sets come from UniformSetCacheRD, which drops a set
// as soon as any buffer it binds is freed, so no set outlives the HLOD bundle it names. Pipelines live in the
// PipelineCacheRD, cleared with the shader.

#include "core/math/projection.h"
#include "core/math/rect2i.h"
#include "core/string/ustring.h"
#include "core/templates/local_vector.h"
#include "core/templates/rid.h"
#include "servers/rendering/renderer_rd/pipeline_cache_rd.h"
#include "servers/rendering/rendering_device.h"
#include "tile_render_types.h"

#include <cstdint>
#include <memory>

class GsShadowCasterShaderRD;
class GsShadowCasterArgsShaderRD;

class GsSplatShadowCaster {
public:
	// Exact std430 mirror of the caster's binding 6. Kept out of push constants
	// so the 96-byte draw packet remains below Vulkan's 128-byte minimum limit.
	struct DeformationUniform {
		float wind_dir_strength[4] = {};
		float wind_time_config[4] = {};
		float effector_meta[4] = {};
		float effector_spheres[4][4] = {};
		float effector_configs[4][4] = {};
		float effector_opacity_configs[4][4] = {};
		float frame_anchor[4] = {};
	};
	static_assert(sizeof(DeformationUniform) == 256, "Caster deformation buffer must match GLSL std430 layout");
	static_assert(sizeof(DeformationUniform) % 16 == 0, "Caster deformation buffer requires 16-byte rounding");

	struct Inputs {
		RID atlas_gaussian_buffer;
		uint32_t atlas_record_count = 0; // The records the atlas buffer holds; 0 = unknown (the shader uses the array length).
		RID instance_buffer;
        RID region_override_buffer;
		RID chunk_meta_buffer;
		RID page_table_buffer;
		RID draw_list_buffer; // DrawnNodeGPU[] of the relative bundle (visible_chunk_buffer).
		// The atlas holds PackedGaussianQuantized records (A7b, #1593): the quantized shader variant draws them, with the
		// bundle's ChunkQuantizationGPU table at binding 9. Planning has already refused an unsupported quantized layout.
		bool quantized = false;
		RID quantization_buffer;
		uint32_t draw_count = 0;
		uint32_t slot_stride = 0; // max_chunk_splats
		uint32_t instance_slots = 0; // draw_count * slot_stride
		bool pancake = true;
		bool perspective = false; // Spot or omni cube: quotient-rule footprint and depth Jacobians, no pancake.
		// The renderer-wide opacity multiplier (render_config.opacity_multiplier: GaussianSplatWorld3D.opacity via the
		// world's "opacity_multiplier" override), the same value tile_binning.glsl multiplies into every splat of every row.
		float opacity_multiplier = 1.0f;
		const LocalVector<uint32_t> *row_casts = nullptr; // Per bundle row, uploaded into the caster-owned buffer.
		// Optional per-view subset of the draw list (hlod_shadow_face_cull.h), byte-identical entries. When set it is
		// uploaded into a caster-owned buffer bound in place of draw_list_buffer, and draw_count must equal its size.
		const LocalVector<DrawnNodeGPU> *view_draws = nullptr;
		DeformationUniform deformation;
	};

	GsSplatShadowCaster();
	~GsSplatShadowCaster();

	// Records the caster draw into p_shadow_framebuffer, restricted to p_atlas_rect, with depth test and write against the
	// mesh casters Godot already drew there. False (with r_error) if nothing was recorded.
	bool draw(RenderingDevice *p_device, RID p_shadow_framebuffer, const Rect2i &p_atlas_rect,
			const Projection &p_light_from_frame, const Inputs &p_inputs, String &r_error);
	void clear();
	// The defines that select the payload variant of shaders/gs_shadow_caster.glsl (test defines excluded). The RD-only
	// GPU tests compile the production shader with exactly these.
	static Vector<String> payload_defines(bool p_quantized);
	uint64_t get_owned_buffer_bytes() const {
		return uint64_t(row_cast_capacity) * sizeof(uint32_t) + (deformation_buffer.is_valid() ? sizeof(DeformationUniform) : 0) +
				uint64_t(view_draw_capacity) * sizeof(DrawnNodeGPU) + uint64_t(draw_args_capacity) * kDrawArgsBytes;
	}
	// Whether the last recorded draw issued per-record indirect draws (shaders/gs_shadow_caster_args.glsl) rather than the
	// direct draw_count * stride instanced quads. Both cast the same depth; the indirect draw skips the empty slots.
	bool last_draw_indirect() const { return last_indirect == IndirectRoute::INDIRECT; }
	// How the last recorded draw chose between the indirect and the direct draw; every value but INDIRECT and the test-only
	// FORCED_DIRECT is a silent fallback to the (identical, slower) direct draw that the frame stats count.
	enum class IndirectRoute : uint8_t {
		NOT_DRAWN, // draw() recorded nothing.
		INDIRECT,
		FORCED_DIRECT, // Test-only reference draw.
		NO_ARGS_PIPELINE, // The args compute shader did not compile.
		OVER_LIMIT, // indirect_fits() refused: 32-bit vertex range or kMaxIndirectRecords.
		NO_ARGS_BUFFER,
		NO_UNIFORM_SET, // No UniformSetCacheRD or the set could not be made.
	};
	IndirectRoute last_indirect_route() const { return last_indirect; }
	static const char *indirect_route_name(IndirectRoute p_route);
	// Records above which a pass keeps the direct draw. Each record is one recorded indirect draw, so the host cost grows
	// with the records while the direct draw's grows on the GPU. Measured (RTX 3090, optimized editor build, record plus
	// render-graph translation and submit, over the direct draw of the same list): about 0.07 ms at 1000 records, 0.23 ms at
	// 4096, 0.57 ms at 10000 and 1.2 ms at 16384 per pass. 4096 bounds a pass's added host time near a quarter millisecond;
	// a GS-GAME-1 pass lists about 40 records. Beyond it, bundling (multiDrawIndirect) would be needed, not more draws.
	static constexpr uint32_t kMaxIndirectRecords = 4096;
	// Whether a pass of p_draw_count records at p_stride slots can draw indirectly: firstVertex and vertexCount are 32-bit
	// (6 * draw_count * stride must fit; the caster reads slot = vertex / 6 as uint) and the record count is bounded.
	static constexpr bool indirect_fits(uint32_t p_draw_count, uint32_t p_stride) {
		return p_draw_count > 0 && p_stride > 0 && p_draw_count <= kMaxIndirectRecords &&
				uint64_t(p_draw_count) * uint64_t(p_stride) * 6u <= uint64_t(UINT32_MAX);
	}
	// The draw-command buffer's next capacity for p_records commands: at least double the current one (a slowly growing
	// list does not reallocate every pass), never beyond kMaxIndirectRecords unless p_records itself is.
	static constexpr uint32_t grown_draw_args_capacity(uint32_t p_capacity, uint32_t p_records) {
		return MIN(MAX(p_records, p_capacity * 2u), MAX(p_records, kMaxIndirectRecords));
	}
#ifdef TESTS_ENABLED
	// Test-only: record the direct draw, the reference the indirect draw must match byte for byte.
	void set_test_force_direct(bool p_direct) { test_force_direct = p_direct; }
#endif
	// Review P-M2 (PR #1677 round 1): what get_owned_buffer_bytes() can reach for a bundle of p_rows rows whose relative draw
	// list holds p_draw_records entries (gs_hlod_bundle::visible_chunk_capacity: the world's nodes, then one per (row, chunk)).
	// The row-cast flags are one per bundle row; a light view's draws are the main list's object records plus that view's
	// own world cut, which lists each world node at most once, so never more than the draw list itself; the deformation
	// uniform is one. F prices this bound at admission: the caster allocates only when a light first casts splat shadows,
	// usually after the load, so its measured bytes at admission are 0. The indirect draw-command buffer holds one command
	// per record of an indirect pass (at most kMaxIndirectRecords, indirect_fits); grown_draw_args_capacity grows it only when
	// a pass lists more records than it holds, to less than twice that pass's records, so it stays within
	// min(2 * p_draw_records, kMaxIndirectRecords) commands.
	static uint64_t owned_buffer_bytes_upper_bound(uint64_t p_rows, uint64_t p_draw_records) {
		return p_rows * sizeof(uint32_t) + sizeof(DeformationUniform) + p_draw_records * sizeof(DrawnNodeGPU) +
				MIN(2u * p_draw_records, uint64_t(kMaxIndirectRecords)) * kDrawArgsBytes;
	}
	// Bytes of owned buffers freed so far (monotonic): the HLOD route ledger retires them for the device's frame delay.
	uint64_t get_freed_buffer_bytes() const { return freed_buffer_bytes; }

private:
	static constexpr uint32_t kDrawArgsBytes = 4 * sizeof(uint32_t); // VkDrawIndirectCommand.
	IndirectRoute _prepare_indirect(RenderingDevice *p_device, RID p_draw_list_buffer, const Inputs &p_inputs);
	bool _ensure_draw_args_buffer(RenderingDevice *p_device, uint32_t p_records);
	void _free_draw_args_buffer();
	bool _ensure_shader(RenderingDevice *p_device, bool p_quantized, String &r_error);
	void _free_shader();
	bool _upload_row_casts(RenderingDevice *p_device, const LocalVector<uint32_t> &p_row_casts, String &r_error);
	void _free_row_cast_buffer();
	bool _upload_deformation(RenderingDevice *p_device, const DeformationUniform &p_deformation, String &r_error);
	void _free_deformation_buffer();
	bool _upload_view_draws(RenderingDevice *p_device, const LocalVector<DrawnNodeGPU> &p_draws, String &r_error);
	void _free_view_draw_buffer();

	std::unique_ptr<GsShadowCasterShaderRD> shader_source;
	bool shader_source_initialized = false;
#ifdef TESTS_ENABLED
    uint32_t test_game_shader_variant = 0;
#endif
	RID shader;
	bool shader_quantized = false; // The payload variant `shader` was compiled for.
	GaussianSplatting::BufferOwnership shader_owner;
	PipelineCacheRD pipeline_cache;
	// Row cast flags (uint per row), re-uploaded only when they change. Freed by clear() through its owner.
	RID row_cast_buffer;
	uint32_t row_cast_capacity = 0;
	LocalVector<uint32_t> row_cast_uploaded;
	GaussianSplatting::BufferOwnership row_cast_owner;
	// Current frame's wind state, uploaded for every caster draw. Owned and freed
	// by this caster on teardown, device replacement, or a failed upload/draw.
	RID deformation_buffer;
	GaussianSplatting::BufferOwnership deformation_owner;
	// This view's subset of the draw list, uploaded for every listed draw (like the deformation buffer). Freed by clear()
	// through its owner, on device replacement, or on a failed upload.
	RID view_draw_buffer;
	uint32_t view_draw_capacity = 0;
	uint64_t freed_buffer_bytes = 0;
	GaussianSplatting::BufferOwnership view_draw_owner;
	// Per-record indirect draw commands and the compute pass that writes them. The shader and pipeline follow the caster
	// shader (_free_shader); the buffer grows to the largest list and is freed by clear() through its owner, on device
	// replacement, or on a failed allocation.
	std::unique_ptr<GsShadowCasterArgsShaderRD> args_shader_source;
	RID args_shader;
	RID args_pipeline;
	RID draw_args_buffer;
	uint32_t draw_args_capacity = 0;
	GaussianSplatting::BufferOwnership draw_args_owner;
	IndirectRoute last_indirect = IndirectRoute::NOT_DRAWN;
#ifdef TESTS_ENABLED
	bool test_force_direct = false;
#endif
};

#endif // GS_SHADOW_CASTER_H
