extern "C" int test_hlod_shadow_caster_indirect_gpu_cpp_force_link() { return 0; }
#include "test_macros.h"
#include "../renderer/gs_shadow_caster.h"
#include "../renderer/hlod_shadow_caster_plan.h"
#include "../renderer/gaussian_gpu_layout.h"
#include "../renderer/gs_region_override_buffer.h"
#include "../shaders/gs_shadow_caster.glsl.gen.h"

#include "core/math/random_pcg.h"
#include "gs_test_uniform_set_cache.h"
#include "servers/rendering/rendering_device.h"

#include <cmath>
#include <cstring>

// Per-record indirect caster draws (shaders/gs_shadow_caster_args.glsl) skip the slots past each record's payload that the
// direct draw issues and the vertex shader rejects. The production caster (GsSplatShadowCaster::draw) draws every view of an
// omni cube, a spot and a directional cascade twice into a D32 target: forced direct, then indirect. Payloads vary from 0
// to the full stride, so most slots are empty. The depth must be byte-identical; the indirect path must have been taken.
namespace TestHlodShadowCasterIndirectGpu {

// The indirect draw addresses slot = gl_VertexIndex / 6 with 32-bit firstVertex/vertexCount: 6 * records * stride must fit
// in 2^32 (and is read as uint, so 2^31 and above is fine), and the record count is bounded.
TEST_CASE("[GaussianSplatting][HLOD][ShadowCasters] indirect caster draws fit 32-bit vertex indices and the record limit") {
	CHECK_FALSE(GsSplatShadowCaster::indirect_fits(0, 32));
	CHECK_FALSE(GsSplatShadowCaster::indirect_fits(16, 0));
	CHECK(GsSplatShadowCaster::indirect_fits(1, 1));
	// 6 * 1024 * 349526 = 2^31 + 4096 (past the signed range: allowed, the shader reads uint).
	CHECK(GsSplatShadowCaster::indirect_fits(1024, 349526));
	// 6 * 1024 * 699050 = 4294963200 < 2^32 fits; 6 * 1024 * 699051 = 2^32 + 2048 does not.
	CHECK(GsSplatShadowCaster::indirect_fits(1024, 699050));
	CHECK_FALSE(GsSplatShadowCaster::indirect_fits(1024, 699051));
	// 6 * 4096 * 174762 = 4294950912 fits at the record limit; one record more keeps the direct draw.
	CHECK(GsSplatShadowCaster::indirect_fits(GsSplatShadowCaster::kMaxIndirectRecords, 174762));
	CHECK_FALSE(GsSplatShadowCaster::indirect_fits(GsSplatShadowCaster::kMaxIndirectRecords + 1, 1));
}

// The draw-command buffer grows geometrically, capped at the record limit.
TEST_CASE("[GaussianSplatting][HLOD][ShadowCasters] indirect caster draw-command buffer grows geometrically up to the record limit") {
	constexpr uint32_t limit = GsSplatShadowCaster::kMaxIndirectRecords;
	CHECK(GsSplatShadowCaster::grown_draw_args_capacity(0, 96) == 96);
	CHECK(GsSplatShadowCaster::grown_draw_args_capacity(96, 97) == 192);
	CHECK(GsSplatShadowCaster::grown_draw_args_capacity(96, 500) == 500);
	CHECK(GsSplatShadowCaster::grown_draw_args_capacity(limit / 2 + 1, limit / 2 + 2) == limit);
	CHECK(GsSplatShadowCaster::grown_draw_args_capacity(limit, limit) == limit);
}

// The route budget prices the caster at owned_buffer_bytes_upper_bound (PR #1677, review P-M2). The bound must cover the
// draw-command buffer at the largest capacity growth can reach for a draw list of N records: every pass of 1..N records in
// rising order (each one more than the buffer holds), only the passes that may draw indirectly (indirect_fits).
TEST_CASE("[GaussianSplatting][HLOD][ShadowCasters] the caster's budget bound covers the indirect draw-command buffer") {
	constexpr uint64_t command_bytes = 4 * sizeof(uint32_t); // VkDrawIndirectCommand.
	const uint64_t lists[] = { 1, 3, 40, 1000, 2049, GsSplatShadowCaster::kMaxIndirectRecords, 10000 };
	for (const uint64_t records : lists) {
		uint32_t capacity = 0, peak = 0;
		for (uint32_t r = 1; r <= records && GsSplatShadowCaster::indirect_fits(r, 1); ++r) {
			if (r > capacity) {
				capacity = GsSplatShadowCaster::grown_draw_args_capacity(capacity, r);
			}
			peak = MAX(peak, capacity);
		}
		const uint64_t rows = 7;
		const uint64_t without_commands = rows * sizeof(uint32_t) + sizeof(GsSplatShadowCaster::DeformationUniform) + records * sizeof(DrawnNodeGPU);
		const uint64_t bound = GsSplatShadowCaster::owned_buffer_bytes_upper_bound(rows, records);
		CHECK_MESSAGE(bound >= without_commands + uint64_t(peak) * command_bytes, records, " records: bound ", bound,
				" B misses the draw-command buffer's ", peak, " commands");
		CHECK(peak > 0);
	}
}

// Frame stats count indirect passes, silent fallbacks (not the test's forced reference) and the issued slots.
TEST_CASE("[GaussianSplatting][HLOD][ShadowCasters] caster frame stats count indirect passes, fallbacks and issued slots") {
	using Route = GsSplatShadowCaster::IndirectRoute;
	gs_shadow_caster::FrameStats stats;
	gs_shadow_caster::PassPlan plan;
	plan.instance_slots = 3072;
	plan.casters = 1491;
	plan.listed_payload = 1500; // The submitted records' payload: a listed record of a non-casting row adds 9.
	auto pass = [&](uint64_t p_frame, Route p_route) {
		stats.record(p_frame, plan);
		stats.record_draw(plan, p_route == Route::INDIRECT, p_route != Route::INDIRECT && p_route != Route::FORCED_DIRECT, uint8_t(p_route));
	};
	pass(1, Route::INDIRECT);
	pass(1, Route::INDIRECT);
	pass(1, Route::OVER_LIMIT);
	pass(1, Route::FORCED_DIRECT);
	CHECK(stats.indirect_passes == 2);
	CHECK(stats.indirect_fallbacks == 1);
	CHECK(Route(stats.last_indirect_fallback) == Route::OVER_LIMIT);
	CHECK(stats.issued_slots == 2 * 1500 + 2 * 3072);
	// A proven-empty face casts 0 but its placeholder record still issues its payload through the args pass (PR #1685
	// review): issued_slots counts the submitted payload, never the cast splats.
	{
		gs_shadow_caster::FrameStats empty_stats;
		gs_shadow_caster::PassPlan empty_face;
		empty_face.instance_slots = 32;
		empty_face.casters = 0;
		empty_face.proven_empty = true;
		empty_face.listed_payload = 17;
		empty_stats.record(1, empty_face);
		empty_stats.record_draw(empty_face, true, false, uint8_t(Route::INDIRECT));
		CHECK(empty_stats.casters == 0);
		CHECK(empty_stats.issued_slots == 17);
	}
	gs_shadow_caster::PassPlan refused;
	refused.refusal = gs_shadow_caster::Refusal::EMPTY_DRAW_LIST;
	stats.record(1, refused);
	stats.record_draw(refused, false, true, uint8_t(Route::NO_ARGS_BUFFER));
	CHECK(stats.indirect_fallbacks == 1); // A refused pass draws nothing and falls back from nothing.
	pass(2, Route::NO_UNIFORM_SET);
	CHECK(stats.indirect_passes == 0);
	CHECK(stats.indirect_fallbacks == 1);
	CHECK(stats.issued_slots == 3072);
	CHECK(stats.total_indirect_passes == 2);
	CHECK(stats.total_indirect_fallbacks == 2);
	CHECK(String(GsSplatShadowCaster::indirect_route_name(Route(stats.last_indirect_fallback))) == "no_uniform_set");
}

// gl_VertexIndex is a signed int and an indirect record's firstVertex may exceed 2^31, where a signed % is undefined. Drivers
// that lower it with an unsigned remainder (NVIDIA, measured: the high-index readback below stays identical with a signed
// % 6) hide a signed use from any depth readback, so the caster's source is held to reading it only as uint.
TEST_CASE("[GaussianSplatting][HLOD][Sort][RequiresGPU] the caster shader reads gl_VertexIndex only as uint") {
	GsShadowCasterShaderRD source;
	Vector<String> variants;
	variants.push_back(String());
	source.initialize(variants);
	const RID version = source.version_create();
	if (!version.is_valid()) {
		FAIL("caster shader version unavailable");
		return;
	}
	const Vector<String> stages = source.version_build_variant_stage_sources(version, 0);
	source.version_free(version);
	if (stages.size() <= RD::SHADER_STAGE_VERTEX) {
		FAIL("caster vertex stage source unavailable");
		return;
	}
	const String &vertex = stages[RD::SHADER_STAGE_VERTEX];
	int uses = 0, unsigned_uses = 0;
	for (int at = vertex.find("gl_VertexIndex"); at >= 0; at = vertex.find("gl_VertexIndex", at + 1)) {
		++uses;
		unsigned_uses += (at >= 5 && vertex.substr(at - 5, 5) == "uint(") ? 1 : 0;
	}
	MESSAGE("caster vertex stage: ", uses, " gl_VertexIndex reads, ", unsigned_uses, " as uint");
	CHECK_MESSAGE(uses >= 3, "the slot, corner and capture reads were not found");
	CHECK_MESSAGE(unsigned_uses == uses, "gl_VertexIndex read as a signed int");
}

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
	if (!gs_test_ensure_uniform_set_cache()) {
		FAIL("UniformSetCacheRD unavailable");
		return;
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
	// through the full stride, so about half the direct draw's slots are empty. Node 5 carries stride + 7 splats: both
	// draws cast only its first stride (the args pass clamps, the direct draw's slots end there).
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
		meta.splat_count = n == 5 ? stride + 7 : n % (stride + 1);
		chunks.push_back(meta);
		payload += MIN(meta.splat_count, stride);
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

	// Draws every view forced direct and indirect and compares; r_reference keeps the direct depth per view.
	auto compare_views = [&](const String &p_label, LocalVector<Vector<uint8_t>> *r_reference, uint32_t &r_covered_views) -> bool {
		uint32_t identical = 0, indirect_views = 0;
		uint64_t covered_texels = 0;
		r_covered_views = 0;
		for (uint32_t v = 0; v < views.size(); ++v) {
			Vector<uint8_t> direct, indirect;
			bool direct_used_indirect = true, indirect_used_indirect = false;
			if (!draw(views[v].clip, views[v].perspective, true, direct, direct_used_indirect) ||
					!draw(views[v].clip, views[v].perspective, false, indirect, indirect_used_indirect)) {
				FAIL(p_label, " view ", v, ": caster draw or complete depth readback failed");
				return false;
			}
			CHECK_MESSAGE(!direct_used_indirect, p_label, " view ", v, ": the forced reference did not draw directly");
			CHECK_MESSAGE(indirect_used_indirect, p_label, " view ", v, ": the indirect path was not taken");
			indirect_views += indirect_used_indirect ? 1u : 0u;
			const bool same = memcmp(direct.ptr(), indirect.ptr(), size_t(direct.size())) == 0;
			CHECK_MESSAGE(same, p_label, " view ", v, ": indirect depth differs from the direct draw");
			identical += same ? 1u : 0u;
			uint32_t covered = 0;
			for (uint32_t i = 0; i < size * size; ++i) {
				float z = 0.0f;
				memcpy(&z, direct.ptr() + i * sizeof(float), sizeof(z));
				covered += z > 0.0f ? 1u : 0u;
			}
			covered_texels += covered;
			r_covered_views += covered > 0 ? 1u : 0u;
			if (r_reference) { r_reference->push_back(direct); }
		}
		MESSAGE(p_label, ": ", identical, " of ", views.size(), " views byte-identical, ", indirect_views, " drawn indirectly, ",
				covered_texels, " covered texels");
		return true;
	};

	// 1. The whole list.
	uint32_t covered_views = 0;
	if (!compare_views("whole list", nullptr, covered_views)) { return; }
	MESSAGE("payload ", payload, " of ", node_count * stride, " slots");
	// Non-vacuous: most views receive depth, and the fixture leaves a real share of the direct draw's slots empty.
	CHECK_MESSAGE(covered_views * 4 >= views.size() * 3, "views with depth: ", covered_views);
	CHECK_MESSAGE(payload * 3 < uint64_t(node_count) * stride * 2, "payload ", payload, " of ", node_count * stride);

	// The route resets with every draw: a draw that records nothing, right after an indirect one, reports no indirect draw.
	{
		Vector<uint8_t> pixels;
		bool used = false;
		caster.set_test_force_direct(false);
		CHECK(draw(views[0].clip, views[0].perspective, false, pixels, used));
		CHECK(used);
		inputs.draw_count = 0;
		String error;
		CHECK_FALSE(caster.draw(rd, framebuffer, Rect2i(0, 0, size, size), views[0].clip, inputs, error));
		CHECK_FALSE(caster.last_draw_indirect());
		CHECK(caster.last_indirect_route() == GsSplatShadowCaster::IndirectRoute::NOT_DRAWN);
		inputs.draw_count = node_count;
	}

	// 2. A per-view list (inputs.view_draws, uploaded by the caster): two of every three records, node 5 included.
	LocalVector<DrawnNodeGPU> view_list;
	for (uint32_t n = 0; n < node_count; ++n) {
		if (n % 3 != 1) { view_list.push_back(draws[n]); }
	}
	inputs.view_draws = &view_list;
	inputs.draw_count = view_list.size();
	inputs.instance_slots = view_list.size() * stride;
	uint32_t view_list_covered = 0;
	if (!compare_views("view list", nullptr, view_list_covered)) { return; }
	CHECK_MESSAGE(view_list_covered * 4 >= views.size() * 3, "view-list views with depth: ", view_list_covered);
	inputs.view_draws = nullptr;

	// 3. Vertex indices past 2^31: three records at a stride of 238609294 slots put the third record's firstVertex at
	// 6 * 2 * stride = 2863311528 (6 * 3 * stride = 4294967292 still fits 32 bits). The reference is the same three
	// records drawn directly at stride 32, where every vertex index is below 6; the stride does not change what a record
	// casts (no chosen record exceeds 32 splats).
	constexpr uint32_t high_stride = 238609294;
	static_assert(uint64_t(6) * 3 * high_stride <= uint64_t(UINT32_MAX) && uint64_t(6) * 2 * high_stride > (uint64_t(1) << 31));
	CHECK(GsSplatShadowCaster::indirect_fits(3, high_stride));
	LocalVector<DrawnNodeGPU> high_list, first_two_list;
	high_list.push_back(draws[31]);
	high_list.push_back(draws[65]);
	high_list.push_back(draws[32]);
	first_two_list.push_back(draws[31]);
	first_two_list.push_back(draws[65]);
	inputs.view_draws = &high_list;
	LocalVector<Vector<uint8_t>> high_reference, two_records;
	uint32_t high_covered = 0, high_identical = 0, record_two_casts = 0;
	for (uint32_t v = 0; v < views.size(); ++v) {
		Vector<uint8_t> reference, high, first_two;
		bool used = false;
		inputs.view_draws = &high_list;
		inputs.draw_count = 3;
		inputs.slot_stride = stride;
		inputs.instance_slots = 3 * stride;
		if (!draw(views[v].clip, views[v].perspective, true, reference, used)) {
			FAIL("high-index reference view ", v, " failed");
			return;
		}
		inputs.slot_stride = high_stride;
		inputs.instance_slots = 3 * high_stride;
		if (!draw(views[v].clip, views[v].perspective, false, high, used)) {
			FAIL("high-index view ", v, " failed");
			return;
		}
		CHECK_MESSAGE(used, "high-index view ", v, ": the indirect path was not taken");
		const bool same = memcmp(reference.ptr(), high.ptr(), size_t(reference.size())) == 0;
		CHECK_MESSAGE(same, "high-index view ", v, ": depth with vertex indices past 2^31 differs from the reference");
		high_identical += same ? 1u : 0u;
		// Discrimination: the third record (the one past 2^31) must cast something the first two do not.
		inputs.view_draws = &first_two_list;
		inputs.draw_count = 2;
		inputs.slot_stride = stride;
		inputs.instance_slots = 2 * stride;
		if (!draw(views[v].clip, views[v].perspective, true, first_two, used)) {
			FAIL("high-index control view ", v, " failed");
			return;
		}
		record_two_casts += memcmp(reference.ptr(), first_two.ptr(), size_t(reference.size())) != 0 ? 1u : 0u;
		for (uint32_t i = 0; i < size * size; ++i) {
			float z = 0.0f;
			memcpy(&z, reference.ptr() + i * sizeof(float), sizeof(z));
			if (z > 0.0f) {
				++high_covered;
				break;
			}
		}
	}
	inputs.view_draws = nullptr;
	// The route ledger (PR #1677) sees the caster through get_owned_buffer_bytes() and the monotonic
	// get_freed_buffer_bytes(): every byte the caster frees, the draw-command buffer's included, must be counted as freed,
	// or the ledger keeps it live forever. Growth: a 3-record pass sizes the command buffer at 3, a 96-record pass grows it
	// to 96 and frees the 3. Teardown: clear() frees all the caster owns.
	{
		constexpr uint64_t command_bytes = 4 * sizeof(uint32_t);
		Vector<uint8_t> pixels;
		bool used = false;
		caster.clear();
		inputs.slot_stride = stride;
		inputs.draw_count = 3;
		inputs.instance_slots = 3 * stride;
		CHECK(draw(views[0].clip, views[0].perspective, false, pixels, used));
		CHECK(used);
		const uint64_t owned_small = caster.get_owned_buffer_bytes(), freed_small = caster.get_freed_buffer_bytes();
		inputs.draw_count = node_count;
		inputs.instance_slots = node_count * stride;
		CHECK(draw(views[0].clip, views[0].perspective, false, pixels, used));
		CHECK(used);
		const uint64_t owned_large = caster.get_owned_buffer_bytes(), freed_large = caster.get_freed_buffer_bytes();
		MESSAGE("caster ledger: owned ", owned_small, " -> ", owned_large, " B, freed ", freed_small, " -> ", freed_large, " B");
		CHECK_MESSAGE(owned_large - owned_small == (node_count - 3) * command_bytes, "the command buffer's growth is not owned");
		CHECK_MESSAGE(freed_large - freed_small == 3 * command_bytes, "the 3-command buffer the growth replaced was not counted freed");
		caster.clear();
		CHECK(caster.get_owned_buffer_bytes() == 0);
		CHECK_MESSAGE(caster.get_freed_buffer_bytes() - freed_large == owned_large, "clear() freed ", owned_large,
				" B but counted ", caster.get_freed_buffer_bytes() - freed_large, " B");
	}
	MESSAGE("high index: ", high_identical, " of ", views.size(), " views byte-identical; record 2 casts in ", record_two_casts,
			" views");
	CHECK_MESSAGE(record_two_casts >= 2, "the record past 2^31 casts in only ", record_two_casts, " views");
	CHECK_MESSAGE(high_covered >= 2, "high-index views with depth: ", high_covered);
}


} // namespace TestHlodShadowCasterIndirectGpu
