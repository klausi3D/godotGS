extern "C" int test_hlod_shadow_caster_quantized_gpu_cpp_force_link() { return 0; }
#include "test_macros.h"
#include "../core/gaussian_splat_hlod_runtime_data.h"
#include "../renderer/gaussian_gpu_layout.h"
#include "../renderer/gs_region_override_buffer.h"
#include "../renderer/gs_shadow_caster.h"
#include "../renderer/hlod_node_pack.h"
#include "../renderer/hlod_shadow_caster_plan.h"
#include "../renderer/shader_compilation_helper.h"
#include "../shaders/gs_shadow_caster.glsl.gen.h"

#include "core/math/random_pcg.h"
#include "gs_test_uniform_set_cache.h"
#include "servers/rendering/rendering_device.h"

#include <cmath>
#include <cstring>

// ADR instanced HLOD A7b (#1593): HLOD shadow casters read quantized payloads. One synthetic HLOD world is packed twice by
// the production node packer (renderer/hlod_node_pack.h): raw (PackedGaussian) and quantized (PackedGaussianQuantized plus
// its ChunkQuantizationGPU table). The production caster shader draws each into a D32 directional shadow target, the raw
// payload through its raw variant and the quantized one through the variant GsSplatShadowCaster selects
// (payload_defines(true)). Gate 1: the quantized pass writes depth. Gate 2: the two maps agree within a tolerance derived
// below from the quantization step, BEFORE anything is drawn. Gate 3: the test-only variant that drops the dequantised
// offset (GS_TEST_CASTER_NO_DEQUANT) must break that agreement, so the comparison can see a wrong decode.
//
// Tolerance (per splat, from the packed bounds; L in shadow texels, D in shadow depth):
//   e_p  = |0.5 * position_range / (2^position_bits - 1)|_2 + 2^-20 * (|min| + range)   position step, plus float rounding
//          of the host quantizer and the GPU dequantizer (a few ulps each, bounded generously).
//   e_s  = max_axis 0.5 * scale_range / (2^scale_bits - 1) + 2^-20 * (|min| + range)       scale step.
//   e_R  = 2^-8: rotation is stored as 4 x FP16 (half-ulp <= 2^-12 per |component| < 1, |dq| <= 2^-11, doubled by the
//          normalisation), and |R(q) - R(q')|_2 <= 4 |q - q'|.
//   J    = |row x, row y| of the light clip transform in texels per unit (operator-norm bound); jz = |row z|.
//   The alpha >= threshold ellipse of a splat is {M v : |v| <= sigma_e}, M = [J R S, sqrt(low_pass) I], sigma_e =
//   sqrt(2 ln(opacity / threshold)) <= sqrt(2 ln 2) (opacity is stored as FP32 in both layouts, so sigma_e is equal). Two
//   such ellipses are within sigma_e |M - M'|_2 of each other (Hausdorff), so the quantized footprint lies within
//     L = J e_p + sigma_e J (e_s + s_max e_R)
//   of the raw one. The fixture keeps every footprint's minor alpha radius >= 1.6 texels and its aspect <= 3, so every
//   point of a footprint has a texel centre of the same footprint within 2 texels: r = ceil(L_max) + 2.
//   Depth: an isotropic splat has cov3 = s^2 I, and the clip rows of an orthographic light view are orthogonal, so its
//   raw depth plane slope is 0 and every fragment sits at the centre depth. The decoded scales differ per axis by up to
//   e_s, so |Sigma' - s^2 I| <= 2 s e_s + e_s^2 and the decoded slope term |g . u| <= sigma_e jz (2 e_s + e_s^2 / s)
//   (1 + small) <= 3 sigma_e jz e_s for e_s << s: D_iso = jz e_p + 3 sigma_e jz e_s + 2^-20. An anisotropic fragment
//   lies within +-cap = sigma_e sqrt(jz^T Sigma jz) <= sigma_e jz s_max of its centre depth, and the plane slope is not
//   Lipschitz in the decoded covariance, so its bound is the depth extent: D_aniso = jz e_p + 2 sigma_e jz s_max
//   + sigma_e jz (e_s + s_max e_R) + 2^-20.
// Check (both directions): every texel p satisfies d_a(p) <= max_{|p' - p|_inf <= r} d_b(p') + D, cleared texels = 0.
namespace TestHlodShadowCasterQuantizedGpu {

static constexpr uint32_t kSize = 512;
static constexpr uint32_t kNodes = 24;
static constexpr uint32_t kNodeSplats = 64;
static constexpr float kSigmaExtentMax = 1.1774100f; // sqrt(2 ln(1 / 0.5)): opacity <= 1 at the 0.5 threshold.
static constexpr double kRotationError = 1.0 / 256.0;
static constexpr double kFloatSlack = 1.0 / 1048576.0;

struct Fixture {
	LocalVector<PackedGaussian> raw;
	LocalVector<PackedGaussianQuantized> quantized;
	LocalVector<ChunkMetaGPU> raw_meta;
	LocalVector<ChunkMetaGPU> quantized_meta;
	LocalVector<ChunkQuantizationGPU> quant;
	LocalVector<DrawnNodeGPU> draws;
	LocalVector<double> node_scale_max;
};

// The world: kNodes nodes around the light target, each a leaf of kNodeSplats splats, packed node-relative (the relative
// bundle's convention) by the production packer in both layouts.
static bool build_fixture(bool p_isotropic, uint32_t p_position_bits, uint32_t p_scale_bits, const Vector3 &p_camera, Fixture &r_fixture) {
	RandomPCG rng(p_isotropic ? 0x5a17c0deu : 0x0a7b1593u);
	GaussianSplatHlodRuntimeData data;
	data.leaf_count = kNodes * kNodeSplats;
	if (data.nodes.resize(kNodes) != OK) {
		return false;
	}
	LocalVector<Gaussian> gaussians;
	gaussians.resize(kNodes * kNodeSplats);
	r_fixture.raw.resize(kNodes * kNodeSplats);
	r_fixture.quantized.resize(kNodes * kNodeSplats);
	r_fixture.raw_meta.resize(kNodes);
	r_fixture.quantized_meta.resize(kNodes);
	r_fixture.quant.resize(kNodes);
	r_fixture.draws.resize(kNodes);
	r_fixture.node_scale_max.resize(kNodes);
	for (uint32_t n = 0; n < kNodes; ++n) {
		const Vector3 center(rng.random(-9.0f, 9.0f), rng.random(-3.0f, 3.0f), rng.random(-9.0f, 9.0f));
		const Vector3 half(rng.random(1.5f, 3.0f), rng.random(1.5f, 3.0f), rng.random(1.5f, 3.0f));
		double scale_max = 0.0;
		for (uint32_t s = 0; s < kNodeSplats; ++s) {
			Gaussian &g = gaussians[n * kNodeSplats + s];
			if (p_isotropic) {
				const float sigma = rng.random(0.10f, 0.25f);
				g.scale = Vector3(sigma, sigma, sigma);
			} else {
				// Minor axes >= 0.10 (the isotropic minimum) and aspect <= 3: see the footprint premise above.
				const float major = rng.random(0.15f, 0.30f);
				const float minor = MAX(0.10f, major / 3.0f);
				g.scale = Vector3(major, rng.random(minor, major), rng.random(minor, major));
			}
			scale_max = MAX(scale_max, double(MAX(g.scale.x, MAX(g.scale.y, g.scale.z))));
			for (int a = 0; a < 3; ++a) {
				const float reach = 3.0f * g.scale[a];
				g.position[a] = center[a] + rng.random(-half[a] + reach, half[a] - reach);
			}
			g.rotation = Quaternion(Vector3(rng.randf() - 0.5f, rng.randf() - 0.5f, rng.randf() - 0.5f).normalized(),
					rng.random(0.0f, 6.2831853f));
			g.opacity = rng.random(0.8f, 1.0f);
			g.sh_dc = Color(0.5f, 0.5f, 0.5f, 1.0f);
		}
		GaussianSplatHlodRuntimeData::Node &node = data.nodes.write[n];
		node.topology.payload_first = n * kNodeSplats;
		node.topology.payload_count = kNodeSplats;
		for (int a = 0; a < 3; ++a) {
			node.exact_cell_center[a] = double(center[a]);
		}
		gs_hlod_pack::PayloadView view;
		view.gaussians = gaussians.ptr() + n * kNodeSplats;
		SHCompressionMetrics metrics;
		gs_hlod_pack::Params params;
		params.relative = true;
		gs_hlod_pack::Output raw_out;
		raw_out.raw = r_fixture.raw.ptr() + n * kNodeSplats;
		raw_out.meta = &r_fixture.raw_meta[n];
		raw_out.metrics = &metrics;
		if (!gs_hlod_pack::pack_node(data, n, params, n * kNodeSplats, raw_out, &view)) {
			return false;
		}
		params.quantized = true;
		params.position_bits = p_position_bits;
		params.scale_bits = p_scale_bits;
		gs_hlod_pack::Output quantized_out;
		quantized_out.quantized = r_fixture.quantized.ptr() + n * kNodeSplats;
		quantized_out.meta = &r_fixture.quantized_meta[n];
		quantized_out.quant = &r_fixture.quant[n];
		quantized_out.metrics = &metrics;
		if (!gs_hlod_pack::pack_node(data, n, params, n * kNodeSplats, quantized_out, &view)) {
			return false;
		}
		DrawnNodeGPU drawn = {};
		drawn.instance_id = 0;
		drawn.chunk_id = n;
		drawn.fade = 1.0f;
		const Vector3 offset = center - p_camera;
		drawn.camera_offset[0] = offset.x;
		drawn.camera_offset[1] = offset.y;
		drawn.camera_offset[2] = offset.z;
		r_fixture.draws[n] = drawn;
		r_fixture.node_scale_max[n] = scale_max;
	}
	return true;
}

struct Tolerance {
	uint32_t radius = 0; // r, texels (Chebyshev).
	double depth = 0.0; // D.
	double lateral = 0.0; // L_max, texels.
};

// Derived from the packed bounds and the light transform only (no pixel has been drawn when this runs).
static Tolerance derive_tolerance(const Fixture &p_fixture, bool p_isotropic, const Projection &p_clip) {
	auto row = [&](int p_row) {
		return Vector3(p_clip.columns[0][p_row], p_clip.columns[1][p_row], p_clip.columns[2][p_row]);
	};
	const double half = 0.5 * double(kSize);
	const double jx = double(row(0).length()) * half, jy = double(row(1).length()) * half, jz = double(row(2).length());
	const double j = std::sqrt(jx * jx + jy * jy);
	Tolerance t;
	for (uint32_t n = 0; n < kNodes; ++n) {
		const ChunkQuantizationGPU &q = p_fixture.quant[n];
		const double position_max = double((1u << q.position_bits) - 1u), scale_max_q = double((1u << q.scale_bits) - 1u);
		double e_p2 = 0.0, e_s = 0.0;
		for (int a = 0; a < 3; ++a) {
			const double ep = 0.5 * double(q.position_range[a]) / position_max +
					kFloatSlack * (std::fabs(double(q.position_min[a])) + double(q.position_range[a]));
			e_p2 += ep * ep;
			e_s = MAX(e_s, 0.5 * double(q.scale_range[a]) / scale_max_q +
							kFloatSlack * (std::fabs(double(q.scale_min[a])) + double(q.scale_range[a])));
		}
		const double e_p = std::sqrt(e_p2);
		const double s_max = p_fixture.node_scale_max[n];
		const double sigma = double(kSigmaExtentMax);
		t.lateral = MAX(t.lateral, j * e_p + sigma * j * (e_s + s_max * kRotationError));
		double depth = jz * e_p + kFloatSlack;
		if (p_isotropic) {
			depth += 3.0 * sigma * jz * e_s;
		} else {
			depth += 2.0 * sigma * jz * s_max + sigma * jz * (e_s + s_max * kRotationError);
		}
		t.depth = MAX(t.depth, depth);
	}
	t.radius = uint32_t(std::ceil(t.lateral)) + 2u;
	return t;
}

static float depth_at(const Vector<uint8_t> &p_pixels, uint32_t p_index) {
	float z = 0.0f;
	memcpy(&z, p_pixels.ptr() + p_index * sizeof(float), sizeof(float));
	return z;
}

struct Comparison {
	uint32_t worst_radius = 0; // Smallest Chebyshev radius that satisfies every texel (> search: kUnmatched).
	double worst_excess = 0.0; // max_p d_a(p) - max_{N_r(p)} d_b at the derived r (<= D passes).
	uint32_t violations = 0; // Texels that fail at the derived r and D.
};
static constexpr uint32_t kUnmatched = 0xffffffffu;

// One direction: every texel of A against the r-dilated max of B. The dilation grows by one texel per step (3x3 max).
static Comparison compare_one_way(const Vector<uint8_t> &p_a, const Vector<uint8_t> &p_b, const Tolerance &p_t) {
	const uint32_t count = kSize * kSize;
	LocalVector<float> dilated, scratch;
	dilated.resize(count);
	scratch.resize(count);
	for (uint32_t i = 0; i < count; ++i) {
		dilated[i] = depth_at(p_b, i);
	}
	LocalVector<uint32_t> matched;
	matched.resize(count);
	const uint32_t search = p_t.radius + 8u;
	Comparison c;
	for (uint32_t i = 0; i < count; ++i) {
		matched[i] = kUnmatched;
	}
	for (uint32_t k = 0; k <= search; ++k) {
		if (k > 0) {
			for (uint32_t y = 0; y < kSize; ++y) {
				for (uint32_t x = 0; x < kSize; ++x) {
					float m = dilated[y * kSize + x];
					if (x > 0) { m = MAX(m, dilated[y * kSize + x - 1]); }
					if (x + 1 < kSize) { m = MAX(m, dilated[y * kSize + x + 1]); }
					scratch[y * kSize + x] = m;
				}
			}
			for (uint32_t y = 0; y < kSize; ++y) {
				for (uint32_t x = 0; x < kSize; ++x) {
					float m = scratch[y * kSize + x];
					if (y > 0) { m = MAX(m, scratch[(y - 1) * kSize + x]); }
					if (y + 1 < kSize) { m = MAX(m, scratch[(y + 1) * kSize + x]); }
					dilated[y * kSize + x] = m;
				}
			}
		}
		for (uint32_t i = 0; i < count; ++i) {
			const double excess = double(depth_at(p_a, i)) - double(dilated[i]);
			if (matched[i] == kUnmatched && excess <= p_t.depth) {
				matched[i] = k;
			}
			if (k == p_t.radius) {
				c.worst_excess = MAX(c.worst_excess, excess);
				c.violations += excess > p_t.depth ? 1u : 0u;
			}
		}
	}
	for (uint32_t i = 0; i < count; ++i) {
		if (matched[i] == kUnmatched) {
			c.worst_radius = kUnmatched; // Not matched within the search radius (reported as 4294967295).
			break;
		}
		c.worst_radius = MAX(c.worst_radius, matched[i]);
	}
	return c;
}

TEST_CASE("[GaussianSplatting][HLOD][Sort][RequiresGPU] quantized HLOD casters write the raw casters' shadow depth within the quantization tolerance (A7b, #1593)") {
	// Planning first: a supported quantized record casts, an unsupported layout still refuses (A7b keeps the reason).
	{
		gs_shadow_caster::FrameRecord record;
		record.valid = true;
		record.quantized = true;
		record.position_bits = 16;
		record.scale_bits = 12;
		record.draw_count = kNodes;
		record.max_chunk_splats = kNodeSplats;
		record.world_splats = kNodes * kNodeSplats;
		CHECK(gs_shadow_caster::plan_pass(record, true, true).draws());
		record.scale_bits = 0;
		CHECK(gs_shadow_caster::plan_pass(record, true, true).refusal == gs_shadow_caster::Refusal::QUANTIZED_PAYLOAD);
	}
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

	RD::TextureFormat format;
	format.format = RD::DATA_FORMAT_D32_SFLOAT;
	format.width = format.height = kSize;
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
		FAIL("shadow target unavailable");
		return;
	}
	GsShadowCasterShaderRD source;
	Vector<String> versions;
	versions.push_back(String());
	source.initialize(versions);
	const RID version = source.version_create();
	if (!version.is_valid()) {
		FAIL("production shadow shader source unavailable");
		return;
	}
	const Vector<String> stages = source.version_build_variant_stage_sources(version, 0);
	source.version_free(version);
	if (stages.size() <= RD::SHADER_STAGE_FRAGMENT) {
		FAIL("production shadow stages unavailable");
		return;
	}
	RD::PipelineRasterizationState raster;
	raster.cull_mode = RD::POLYGON_CULL_DISABLED;
	RD::PipelineDepthStencilState depth_state;
	depth_state.enable_depth_test = depth_state.enable_depth_write = true;
	depth_state.depth_compare_operator = RD::COMPARE_OP_GREATER_OR_EQUAL;
	struct CasterVariant {
		RID shader;
		RID pipeline;
	};
	auto compile = [&](const Vector<String> &p_defines, const char *p_name, CasterVariant &r_variant) -> bool {
		String error;
		r_variant.shader = resources.retain(ShaderCompilationHelper::compile_graphics_shader_on_device(rd,
				stages[RD::SHADER_STAGE_VERTEX], stages[RD::SHADER_STAGE_FRAGMENT], p_name, p_defines, &error));
		if (!r_variant.shader.is_valid()) {
			FAIL(p_name, " compilation failed: ", error.utf8().get_data());
			return false;
		}
		r_variant.pipeline = resources.retain(rd->render_pipeline_create(r_variant.shader, rd->framebuffer_get_format(framebuffer),
				RD::INVALID_ID, RD::RENDER_PRIMITIVE_TRIANGLES, raster, RD::PipelineMultisampleState(), depth_state,
				RD::PipelineColorBlendState::create_disabled(0)));
		return r_variant.pipeline.is_valid();
	};
	CasterVariant raw_variant, quantized_variant, control_variant;
	Vector<String> control_defines = GsSplatShadowCaster::payload_defines(true);
	control_defines.push_back("#define GS_TESTS_ENABLED 1\n#define GS_TEST_CASTER_NO_DEQUANT 1\n");
	if (!compile(GsSplatShadowCaster::payload_defines(false), "a7b_caster_raw", raw_variant) ||
			!compile(GsSplatShadowCaster::payload_defines(true), "a7b_caster_quantized", quantized_variant) ||
			!compile(control_defines, "a7b_caster_no_dequant_control", control_variant)) {
		FAIL("caster variants unavailable");
		return;
	}

	// A directional cascade looking down on the world (orthographic, pancake mode as the renderer draws directional views).
	const Vector3 camera(3.0f, 1.5f, 4.0f); // The draw list's frame camera.
	const Vector3 light_dir = Vector3(0.3f, -1.0f, 0.2f).normalized();
	Transform3D light;
	light.origin = -light_dir * 25.0f;
	light = light.looking_at(Vector3(), Vector3(0.0f, 0.0f, -1.0f));
	Projection ortho;
	ortho.set_orthogonal(-15.0f, 15.0f, -15.0f, 15.0f, 0.0f, 50.0f);
	const Projection clip = gs_shadow_caster::frame_relative_shadow_clip(ortho, light, true, camera);

	InstanceDataGPU row = {};
	row.rotation[3] = row.inv_rotation[3] = row.translation_scale[3] = 1.0f;
	row.params[0] = 1.0f;
	row.ids[1] = GS_INSTANCE_FLAG_ROTATION_IDENTITY | GS_INSTANCE_FLAG_SCALE_IDENTITY | GS_INSTANCE_FLAG_TRANSLATION_ZERO;
	const uint32_t casts = 1u, page = 0u;
	const GsSplatShadowCaster::DeformationUniform deformation; // Wind and effectors off.
	const RegionOverrideGPU neutral_region = GSRegionOverrideBuffer::neutral();
	const RID row_buffer = resources.buffer(sizeof(row), &row), cast_buffer = resources.buffer(sizeof(casts), &casts);
	const RID page_buffer = resources.buffer(sizeof(page), &page), deformation_buffer = resources.buffer(sizeof(deformation), &deformation);
	const RID region_buffer = resources.buffer(sizeof(neutral_region), &neutral_region);
	if (!row_buffer.is_valid() || !cast_buffer.is_valid() || !page_buffer.is_valid() || !deformation_buffer.is_valid() || !region_buffer.is_valid()) {
		FAIL("shared caster inputs unavailable");
		return;
	}
	auto draw = [&](const CasterVariant &p_variant, RID p_atlas, RID p_meta, RID p_draws, RID p_quant, Vector<uint8_t> &r_pixels) -> bool {
		Vector<RD::Uniform> uniforms;
		const RID bound[8] = { p_atlas, row_buffer, p_meta, p_draws, cast_buffer, page_buffer, deformation_buffer, region_buffer };
		for (uint32_t binding = 0; binding < 8; ++binding) {
			RD::Uniform u;
			u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
			u.binding = binding;
			u.append_id(bound[binding]);
			uniforms.push_back(u);
		}
		if (p_quant.is_valid()) {
			RD::Uniform u;
			u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
			u.binding = 9;
			u.append_id(p_quant);
			uniforms.push_back(u);
		}
		const RID set = resources.retain(rd->uniform_set_create(uniforms, p_variant.shader, 0));
		if (!set.is_valid()) { return false; }
		struct Push {
			float matrix[16];
			float viewport[4];
			uint32_t counts[4];
			uint32_t atlas[4];
		} push{};
		static_assert(sizeof(Push) == 112, "A7b caster test push layout");
		for (int c = 0; c < 4; ++c) {
			for (int r = 0; r < 4; ++r) { push.matrix[c * 4 + r] = float(clip.columns[c][r]); }
		}
		push.viewport[0] = push.viewport[1] = float(kSize);
		push.viewport[2] = gs_shadow_caster::kAlphaThreshold;
		push.viewport[3] = gs_shadow_caster::kLowPassTexels2;
		push.counts[0] = kNodes;
		push.counts[1] = kNodeSplats;
		push.counts[2] = 1u; // Directional: orthographic with the pancake clamp.
		const float opacity = 1.0f;
		memcpy(&push.counts[3], &opacity, sizeof(opacity));
		push.atlas[0] = kNodes * kNodeSplats;
		const RD::DrawListID list = rd->draw_list_begin(framebuffer, RD::DRAW_CLEAR_DEPTH, VectorView<Color>(), 0.0f);
		if (list == RD::INVALID_ID) { return false; }
		rd->draw_list_bind_render_pipeline(list, p_variant.pipeline);
		rd->draw_list_bind_uniform_set(list, set, 0);
		rd->draw_list_set_push_constant(list, &push, sizeof(push));
		rd->draw_list_draw(list, false, kNodes * kNodeSplats, 6);
		rd->draw_list_end();
		r_pixels = rd->texture_get_data(target, 0);
		return r_pixels.size() == int(kSize * kSize * sizeof(float));
	};

	struct Case {
		bool isotropic;
		uint32_t position_bits;
		uint32_t scale_bits;
	};
	// The production default (16-bit positions, 12-bit scales) and the coarsest supported layout (8 and 8).
	const Case cases[] = { { true, 16, 12 }, { false, 16, 12 }, { true, 8, 8 }, { false, 8, 8 } };
	for (const Case &test_case : cases) {
		const String what = vformat("%s world, %d-bit positions, %d-bit scales", test_case.isotropic ? "isotropic" : "anisotropic",
				test_case.position_bits, test_case.scale_bits);
		Fixture fixture;
		if (!build_fixture(test_case.isotropic, test_case.position_bits, test_case.scale_bits, camera, fixture)) {
			FAIL(what.utf8().get_data(), ": the production packer refused the fixture");
			return;
		}
		const Tolerance tolerance = derive_tolerance(fixture, test_case.isotropic, clip);
		const RID raw_atlas = resources.buffer(fixture.raw.size() * sizeof(PackedGaussian), fixture.raw.ptr());
		const RID quantized_atlas = resources.buffer(fixture.quantized.size() * sizeof(PackedGaussianQuantized), fixture.quantized.ptr());
		const RID raw_meta = resources.buffer(fixture.raw_meta.size() * sizeof(ChunkMetaGPU), fixture.raw_meta.ptr());
		const RID quantized_meta = resources.buffer(fixture.quantized_meta.size() * sizeof(ChunkMetaGPU), fixture.quantized_meta.ptr());
		const RID quant = resources.buffer(fixture.quant.size() * sizeof(ChunkQuantizationGPU), fixture.quant.ptr());
		const RID draws = resources.buffer(fixture.draws.size() * sizeof(DrawnNodeGPU), fixture.draws.ptr());
		Vector<uint8_t> raw_pixels, quantized_pixels, control_pixels;
		if (!raw_atlas.is_valid() || !quantized_atlas.is_valid() || !raw_meta.is_valid() || !quantized_meta.is_valid() ||
				!quant.is_valid() || !draws.is_valid() ||
				!draw(raw_variant, raw_atlas, raw_meta, draws, RID(), raw_pixels) ||
				!draw(quantized_variant, quantized_atlas, quantized_meta, draws, quant, quantized_pixels) ||
				!draw(control_variant, quantized_atlas, quantized_meta, draws, quant, control_pixels)) {
			FAIL(what.utf8().get_data(), ": draw or complete depth readback failed");
			return;
		}
		// Gate 1: the quantized casters write depth, as much of it as the raw ones (non-vacuous: a real share of the map).
		uint32_t raw_covered = 0, quantized_covered = 0, both = 0;
		double both_max_delta = 0.0;
		for (uint32_t i = 0; i < kSize * kSize; ++i) {
			const float a = depth_at(raw_pixels, i), b = depth_at(quantized_pixels, i);
			raw_covered += a > 0.0f ? 1u : 0u;
			quantized_covered += b > 0.0f ? 1u : 0u;
			if (a > 0.0f && b > 0.0f) {
				++both;
				both_max_delta = MAX(both_max_delta, std::fabs(double(a) - double(b)));
			}
		}
		CHECK_MESSAGE(quantized_covered * 50 > kSize * kSize, what, ": quantized casters wrote depth into ", quantized_covered, " texels");
		CHECK_MESSAGE(raw_covered * 50 > kSize * kSize, what, ": raw casters wrote depth into ", raw_covered, " texels");
		// Gate 2: raw and quantized agree within the derived tolerance, both ways.
		const Comparison forward = compare_one_way(quantized_pixels, raw_pixels, tolerance);
		const Comparison backward = compare_one_way(raw_pixels, quantized_pixels, tolerance);
		MESSAGE(what, ": tolerance r=", tolerance.radius, " texels (L_max=", tolerance.lateral, "), D=", tolerance.depth,
				"; measured radius q->raw ", forward.worst_radius, " raw->q ", backward.worst_radius, ", depth excess q->raw ",
				forward.worst_excess, " raw->q ", backward.worst_excess, ", max |dz| on ", both, " texels covered in both ", both_max_delta,
				", coverage raw ", raw_covered, " quantized ", quantized_covered);
		CHECK_MESSAGE(forward.violations == 0, what, ": ", forward.violations, " quantized texels outside the tolerance of the raw map");
		CHECK_MESSAGE(backward.violations == 0, what, ": ", backward.violations, " raw texels outside the tolerance of the quantized map");
		// Gate 3: without the dequantised offset the same comparison must fail (it can see a wrong decode).
		const Comparison control = compare_one_way(control_pixels, raw_pixels, tolerance);
		const Comparison control_back = compare_one_way(raw_pixels, control_pixels, tolerance);
		MESSAGE(what, ": no-dequant control violations ", control.violations, " / ", control_back.violations);
		CHECK_MESSAGE(control.violations + control_back.violations > 0, what, ": the comparison cannot see a caster that drops the dequantised position");
	}
}

// Indirect caster draws (gs_shadow_caster_args.glsl) on the quantized route: the production caster draws the quantized
// fixture, with payloads trimmed to 0..kNodeSplats splats per node, forced direct and indirect into the same directional
// cascade; the depth must be byte-identical and the indirect path taken.
TEST_CASE("[GaussianSplatting][HLOD][Sort][RequiresGPU] quantized HLOD casters drawn indirectly cast the direct draw's depth byte for byte") {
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
	const RID target = resources.retain(rd->texture_create(format, RD::TextureView()));
	Vector<RID> attachments;
	attachments.push_back(target);
	const RID framebuffer = target.is_valid() ? resources.retain(rd->framebuffer_create(attachments)) : RID();
	if (!framebuffer.is_valid()) {
		FAIL("D32 shadow target with readback is required");
		return;
	}

	const Vector3 camera(3.0f, 1.5f, 4.0f);
	Fixture fixture;
	if (!build_fixture(false, 16, 12, camera, fixture)) {
		FAIL("the production packer refused the fixture");
		return;
	}
	uint64_t payload = 0;
	for (uint32_t n = 0; n < kNodes; ++n) {
		fixture.quantized_meta[n].splat_count = (n * 7u) % (kNodeSplats + 1u);
		payload += fixture.quantized_meta[n].splat_count;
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
	inputs.quantized = true;
	inputs.atlas_gaussian_buffer = resources.buffer(fixture.quantized.size() * sizeof(PackedGaussianQuantized), fixture.quantized.ptr());
	inputs.quantization_buffer = resources.buffer(fixture.quant.size() * sizeof(ChunkQuantizationGPU), fixture.quant.ptr());
	inputs.chunk_meta_buffer = resources.buffer(fixture.quantized_meta.size() * sizeof(ChunkMetaGPU), fixture.quantized_meta.ptr());
	inputs.draw_list_buffer = resources.buffer(fixture.draws.size() * sizeof(DrawnNodeGPU), fixture.draws.ptr());
	inputs.instance_buffer = resources.buffer(sizeof(InstanceDataGPU), &row);
	inputs.region_override_buffer = resources.buffer(sizeof(RegionOverrideGPU), &neutral_region);
	inputs.page_table_buffer = resources.buffer(sizeof(page), &page);
	inputs.draw_count = kNodes;
	inputs.slot_stride = kNodeSplats;
	inputs.instance_slots = kNodes * kNodeSplats;
	inputs.row_casts = &casts;
	inputs.perspective = false;
	inputs.pancake = true;
	if (!inputs.atlas_gaussian_buffer.is_valid() || !inputs.quantization_buffer.is_valid() || !inputs.chunk_meta_buffer.is_valid() ||
			!inputs.draw_list_buffer.is_valid() || !inputs.instance_buffer.is_valid() || !inputs.region_override_buffer.is_valid() ||
			!inputs.page_table_buffer.is_valid()) {
		FAIL("quantized caster inputs unavailable");
		return;
	}
	const Vector3 light_dir = Vector3(0.3f, -1.0f, 0.2f).normalized();
	Transform3D light;
	light.origin = -light_dir * 25.0f;
	light = light.looking_at(Vector3(), Vector3(0.0f, 0.0f, -1.0f));
	Projection ortho;
	ortho.set_orthogonal(-15.0f, 15.0f, -15.0f, 15.0f, 0.0f, 50.0f);
	const Projection clip = gs_shadow_caster::frame_relative_shadow_clip(ortho, light, true, camera);

	auto draw = [&](bool p_direct, Vector<uint8_t> &r_pixels, bool &r_indirect) -> bool {
		const RD::DrawListID clear = rd->draw_list_begin(framebuffer, RD::DRAW_CLEAR_DEPTH, VectorView<Color>(), 0.0f);
		if (clear == RD::INVALID_ID) { return false; }
		rd->draw_list_end();
		caster.set_test_force_direct(p_direct);
		String error;
		if (!caster.draw(rd, framebuffer, Rect2i(0, 0, size, size), clip, inputs, error)) {
			MESSAGE("caster draw failed: ", error);
			return false;
		}
		r_indirect = caster.last_draw_indirect();
		r_pixels = rd->texture_get_data(target, 0);
		return r_pixels.size() == int(size * size * sizeof(float));
	};
	Vector<uint8_t> direct, indirect;
	bool direct_used_indirect = true, indirect_used_indirect = false;
	if (!draw(true, direct, direct_used_indirect) || !draw(false, indirect, indirect_used_indirect)) {
		FAIL("quantized caster draw or complete depth readback failed");
		return;
	}
	caster.clear();
	CHECK(!direct_used_indirect);
	CHECK_MESSAGE(indirect_used_indirect, "the indirect path was not taken on the quantized route");
	CHECK_MESSAGE(memcmp(direct.ptr(), indirect.ptr(), size_t(direct.size())) == 0, "quantized indirect depth differs from the direct draw");
	uint32_t covered = 0;
	for (uint32_t i = 0; i < size * size; ++i) {
		float z = 0.0f;
		memcpy(&z, direct.ptr() + i * sizeof(float), sizeof(z));
		covered += z > 0.0f ? 1u : 0u;
	}
	MESSAGE("quantized indirect: ", covered, " covered texels; payload ", payload, " of ", kNodes * kNodeSplats, " slots");
	CHECK_MESSAGE(covered >= size * size / 16, "covered texels: ", covered); // Non-vacuous: the cascade receives depth.
	CHECK_MESSAGE(payload * 4 < uint64_t(kNodes) * kNodeSplats * 3, "payload ", payload, " leaves too few slots empty");
}

} // namespace TestHlodShadowCasterQuantizedGpu
