extern "C" int test_hlod_shadow_caster_indirect_gpu_cpp_force_link() { return 0; }
#include "test_macros.h"
#include "../renderer/gs_shadow_caster.h"
#include "../renderer/hlod_shadow_caster_plan.h"
#include "../renderer/gaussian_gpu_layout.h"
#include "../renderer/gs_region_override_buffer.h"

#include "core/math/random_pcg.h"
#include "servers/rendering/renderer_rd/uniform_set_cache_rd.h"
#include "servers/rendering/rendering_device.h"

#include <cmath>
#include <cstring>

// Per-record indirect caster draws (shaders/gs_shadow_caster_args.glsl) skip the slots past each record's payload that the
// direct draw issues and the vertex shader rejects. The production caster (GsSplatShadowCaster::draw) draws every view of an
// omni cube, a spot and a directional cascade twice into a D32 target: forced direct, then indirect. Payloads vary from 0
// to the full stride, so most slots are empty. The depth must be byte-identical; the indirect path must have been taken.
namespace TestHlodShadowCasterIndirectGpu {

TEST_CASE("[GaussianSplatting][HLOD][Sort][RequiresGPU] indirect caster draws cast byte-identical shadow depth per view") {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd) {
		FAIL("GpuSorting harness RenderingDevice required");
		return;
	}
	struct Resources {
		RenderingDevice *rd;
		LocalVector<RID> owned;
		explicit Resources(RenderingDevice *p_rd) :
				rd(p_rd) {}
		~Resources() {
			for (uint32_t i = owned.size(); i-- > 0;) { rd->free(owned[i]); }
		}
		RID retain(RID p_rid) {
			if (p_rid.is_valid()) { owned.push_back(p_rid); }
			return p_rid;
		}
		RID buffer(uint32_t p_bytes, const void *p_data) {
			Vector<uint8_t> bytes;
			if (bytes.resize(p_bytes) != OK) { return RID(); }
			memcpy(bytes.ptrw(), p_data, p_bytes);
			return retain(rd->storage_buffer_create(p_bytes, bytes));
		}
	} resources(rd);
	// The RD-only harness has no compositor, so no UniformSetCacheRD (renderer_compositor_rd.cpp creates it); the caster
	// takes its uniform sets from that cache. Own one for this case, destroyed before the buffers its sets bind.
	struct OwnedSetCache {
		UniformSetCacheRD *cache = nullptr;
		~OwnedSetCache() {
			if (cache) { memdelete(cache); }
		}
	} set_cache;
	if (!UniformSetCacheRD::get_singleton()) {
		set_cache.cache = memnew(UniformSetCacheRD);
	}
	GsSplatShadowCaster caster;

	constexpr uint32_t size = 128;
	RD::TextureFormat format;
	format.format = RD::DATA_FORMAT_D32_SFLOAT;
	format.width = format.height = size;
	format.usage_bits = RD::TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT;
	if (!rd->texture_is_format_supported_for_usage(format.format, format.usage_bits)) {
		FAIL("D32 shadow target with readback is required");
		return;
	}
	const RID target = resources.retain(rd->texture_create(format, RD::TextureView()));
	Vector<RID> attachments;
	attachments.push_back(target);
	const RID framebuffer = target.is_valid() ? resources.retain(rd->framebuffer_create(attachments)) : RID();
	if (!framebuffer.is_valid()) {
		FAIL("indirect caster draw target unavailable");
		return;
	}

	// 96 identity-placed nodes around the light with stride 32. Payload n % 33 splats: 0 (a record that casts nothing)
	// through the full stride, so about half the direct draw's slots are empty.
	constexpr uint32_t node_count = 96;
	constexpr uint32_t stride = 32;
	const Vector3 light(0.5f, 1.0f, -2.0f);
	const Vector3 camera(3.0f, 1.5f, 4.0f);
	RandomPCG rng(0x5eed1234u);
	LocalVector<PackedGaussian> atlas;
	LocalVector<ChunkMetaGPU> chunks;
	LocalVector<DrawnNodeGPU> draws;
	uint64_t payload = 0;
	for (uint32_t n = 0; n < node_count; ++n) {
		const Vector3 center = light + Vector3(rng.random(-30.0f, 30.0f), rng.random(-12.0f, 12.0f), rng.random(-30.0f, 30.0f));
		const Vector3 half(rng.random(1.0f, 4.0f), rng.random(1.0f, 4.0f), rng.random(1.0f, 4.0f));
		ChunkMetaGPU meta = {};
		meta.atlas_base = atlas.size();
		meta.splat_count = n % (stride + 1);
		chunks.push_back(meta);
		payload += meta.splat_count;
		for (uint32_t s = 0; s < meta.splat_count; ++s) {
			PackedGaussian g = {};
			const float max_sigma = std::fmin(half.x, std::fmin(half.y, half.z)) / 3.0f;
			const float sigma = rng.random(0.05f, max_sigma);
			g.scale[0] = sigma;
			g.scale[1] = rng.random(0.03f, sigma);
			g.scale[2] = rng.random(0.03f, sigma);
			for (int a = 0; a < 3; ++a) {
				const float reach = 3.0f * sigma;
				g.position[a] = rng.random(-half[a] + reach, std::fmax(-half[a] + reach, half[a] - reach));
			}
			const Quaternion q(Vector3(rng.randf() - 0.5f, rng.randf() - 0.5f, rng.randf() - 0.5f).normalized(), rng.random(0.0f, 6.2831853f));
			g.rotation[0] = q.x;
			g.rotation[1] = q.y;
			g.rotation[2] = q.z;
			g.rotation[3] = q.w;
			g.opacity = rng.random(0.6f, 1.0f);
			atlas.push_back(g);
		}
		DrawnNodeGPU drawn = {};
		drawn.instance_id = 0;
		drawn.chunk_id = n;
		drawn.fade = 1.0f;
		const Vector3 offset = center - camera;
		drawn.camera_offset[0] = offset.x;
		drawn.camera_offset[1] = offset.y;
		drawn.camera_offset[2] = offset.z;
		draws.push_back(drawn);
	}
	InstanceDataGPU row = {};
	row.rotation[3] = row.inv_rotation[3] = row.translation_scale[3] = 1.0f;
	row.params[0] = 1.0f;
	row.ids[1] = GS_INSTANCE_FLAG_ROTATION_IDENTITY | GS_INSTANCE_FLAG_SCALE_IDENTITY | GS_INSTANCE_FLAG_TRANSLATION_ZERO;
	LocalVector<uint32_t> casts;
	casts.push_back(1u);
	const uint32_t page = 0u;
	const RegionOverrideGPU neutral_region = GSRegionOverrideBuffer::neutral();

	GsSplatShadowCaster::Inputs inputs;
	inputs.atlas_gaussian_buffer = resources.buffer(atlas.size() * sizeof(PackedGaussian), atlas.ptr());
	inputs.instance_buffer = resources.buffer(sizeof(InstanceDataGPU), &row);
	inputs.region_override_buffer = resources.buffer(sizeof(RegionOverrideGPU), &neutral_region);
	inputs.chunk_meta_buffer = resources.buffer(chunks.size() * sizeof(ChunkMetaGPU), chunks.ptr());
	inputs.page_table_buffer = resources.buffer(sizeof(page), &page);
	inputs.draw_list_buffer = resources.buffer(draws.size() * sizeof(DrawnNodeGPU), draws.ptr());
	inputs.draw_count = node_count;
	inputs.slot_stride = stride;
	inputs.instance_slots = node_count * stride;
	inputs.row_casts = &casts;
	if (!inputs.atlas_gaussian_buffer.is_valid() || !inputs.instance_buffer.is_valid() || !inputs.region_override_buffer.is_valid() ||
			!inputs.chunk_meta_buffer.is_valid() || !inputs.page_table_buffer.is_valid() || !inputs.draw_list_buffer.is_valid()) {
		FAIL("indirect caster draw input unavailable");
		return;
	}

	auto draw = [&](const Projection &p_clip, bool p_perspective, bool p_direct, Vector<uint8_t> &r_pixels, bool &r_indirect) -> bool {
		const RD::DrawListID clear = rd->draw_list_begin(framebuffer, RD::DRAW_CLEAR_DEPTH, VectorView<Color>(), 0.0f);
		if (clear == RD::INVALID_ID) { return false; }
		rd->draw_list_end();
		inputs.perspective = p_perspective;
		inputs.pancake = !p_perspective;
		caster.set_test_force_direct(p_direct);
		String error;
		if (!caster.draw(rd, framebuffer, Rect2i(0, 0, size, size), p_clip, inputs, error)) {
			MESSAGE("caster draw failed: ", error);
			return false;
		}
		r_indirect = caster.last_draw_indirect();
		r_pixels = rd->texture_get_data(target, 0);
		return r_pixels.size() == int(size * size * sizeof(float));
	};

	struct ViewCase {
		Projection clip;
		bool perspective;
	};
	LocalVector<ViewCase> views;
	Transform3D base;
	base.basis = Basis::from_euler(Vector3(-0.3f, 0.4f, 0.1f));
	base.origin = light;
	const Vector3 normals[] = { Vector3(+1, 0, 0), Vector3(-1, 0, 0), Vector3(0, -1, 0), Vector3(0, +1, 0), Vector3(0, 0, +1), Vector3(0, 0, -1) };
	const Vector3 ups[] = { Vector3(0, -1, 0), Vector3(0, -1, 0), Vector3(0, 0, -1), Vector3(0, 0, +1), Vector3(0, -1, 0), Vector3(0, -1, 0) };
	Projection cube;
	cube.set_perspective(90.0f, 1.0f, 0.025f, 32.0f);
	for (int face = 0; face < 6; ++face) {
		views.push_back({ gs_shadow_caster::frame_relative_shadow_clip(cube, base * Transform3D().looking_at(normals[face], ups[face]), false, camera), true });
	}
	Projection spot;
	spot.set_perspective(70.0f, 1.0f, 0.025f, 40.0f);
	views.push_back({ gs_shadow_caster::frame_relative_shadow_clip(spot, base, true, camera), true });
	Projection ortho;
	ortho.set_orthogonal(-15.0f, 15.0f, -15.0f, 15.0f, 0.0f, 50.0f);
	views.push_back({ gs_shadow_caster::frame_relative_shadow_clip(ortho, base, true, camera), false });

	uint32_t covered_views = 0, identical = 0, indirect_views = 0;
	uint64_t covered_texels = 0;
	for (uint32_t v = 0; v < views.size(); ++v) {
		Vector<uint8_t> direct, indirect;
		bool direct_used_indirect = true, indirect_used_indirect = false;
		if (!draw(views[v].clip, views[v].perspective, true, direct, direct_used_indirect) ||
				!draw(views[v].clip, views[v].perspective, false, indirect, indirect_used_indirect)) {
			FAIL("view ", v, ": caster draw or complete depth readback failed");
			return;
		}
		CHECK_MESSAGE(!direct_used_indirect, "view ", v, ": the forced reference did not draw directly");
		CHECK_MESSAGE(indirect_used_indirect, "view ", v, ": the indirect path was not taken");
		indirect_views += indirect_used_indirect ? 1u : 0u;
		const bool same = memcmp(direct.ptr(), indirect.ptr(), size_t(direct.size())) == 0;
		CHECK_MESSAGE(same, "view ", v, ": indirect depth differs from the direct draw");
		identical += same ? 1u : 0u;
		uint32_t covered = 0;
		for (uint32_t i = 0; i < size * size; ++i) {
			float z = 0.0f;
			memcpy(&z, direct.ptr() + i * sizeof(float), sizeof(z));
			covered += z > 0.0f ? 1u : 0u;
		}
		covered_texels += covered;
		covered_views += covered > 0 ? 1u : 0u;
	}
	caster.clear();
	MESSAGE("indirect caster: ", identical, " of ", views.size(), " views byte-identical, ", indirect_views,
			" drawn indirectly, ", covered_texels, " covered texels; payload ", payload, " of ", node_count * stride, " slots");
	// Non-vacuous: most views receive depth, and the fixture leaves a real share of the direct draw's slots empty.
	CHECK_MESSAGE(covered_views * 4 >= views.size() * 3, "views with depth: ", covered_views);
	CHECK_MESSAGE(payload * 3 < uint64_t(node_count) * stride * 2, "payload ", payload, " of ", node_count * stride);
}

} // namespace TestHlodShadowCasterIndirectGpu
