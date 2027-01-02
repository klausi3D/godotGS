// #1851: a field of splats that together cover a surface must not vanish because each one is small.
// The cut may draw a leaf of very fine splats beside a sibling whose splats it can resolve (refinement_error_pixels(): the
// largest child decides, #1450, #1883). The tile binner's sub-pixel cull (#797) dropped every splat of that leaf, and the
// ground of the old-rule T0 world showed black 64 m cells; the binner now thins such splats instead. The oracle is the presented image of the leaf's area; the cut, the tree
// and the splats' projected size are checked by name first, so the case cannot pass by not forcing the case.
#include "test_macros.h"
#include "../core/gaussian_data.h"
#include "../core/gaussian_splat_hlod_bake.h"
#include "../core/gaussian_splat_hlod_runtime_data.h"
#include "../core/gaussian_splat_manager.h"
#include "../core/gaussian_splat_scene_director.h"
#include "../core/gaussian_splat_world.h"
#include "../io/gaussian_splat_world_io.h"
#include "../lod/hlod_runtime_selection.h"
#include "../lod/lod_config.h"
#include "../nodes/gaussian_splat_world_3d.h"
#include "../renderer/gaussian_splat_renderer.h"
#include "../renderer/quantization_config.h"
#include "gs_test_present_target.h"
#include "gs_test_pump.h"
#include "gs_test_real_frame.h"
#include "core/config/project_settings.h"
#include "core/io/dir_access.h"
#include "core/os/os.h"
#include "scene/main/scene_tree.h"
#include "scene/main/window.h"
#include "servers/rendering/renderer_rd/storage_rd/render_data_rd.h"
#include "servers/rendering/renderer_rd/storage_rd/render_scene_data_rd.h"

#include <cmath>

extern "C" int test_hlod_subpixel_leaf_gpu_cpp_force_link() { return 0; }

namespace TestHlodSubpixelLeaf {

static const Size2i VIEW(64, 64);
static constexpr float FOV_DEGREES = 70.0f;
static constexpr float DISTANCE = 40.0f; // From the camera to both planes.
// Pixels per metre on the planes: focal length (half the view over tan(fov / 2)) over the distance.
static double pixels_per_metre() { return 0.5 * double(VIEW.y) / std::tan(0.5 * double(FOV_DEGREES) * Math::PI / 180.0) / double(DISTANCE); }

// Two planes facing the camera at z = 8 m inside the root cell [0, 64) m (forced), in two octants of it:
//  - A, the fine leaf: 63 x 63 splats, 0.3 px apart and 0.06 px wide (sigma), in the octant x [0, 32). 3,969 splats fit one
//    leaf (16,384) and stay at most a quarter leaf, so the #1741 parent rule keeps it a leaf too.
//  - B, the coarse sibling: 136 x 136 splats, 0.25 m wide (sigma, about 2 px across 6 sigma), in the octant x [32, 64).
//    18,496 splats are more than one leaf, so B is an interior node whose splats the view resolves.
//  - C, the yardstick: splats of an ordinary size (sigma 1.5 px, 1 px apart, opacity 0.05) above A, in the octant y [32, 64).
//    What rasterisation and rounding do to them is the error any picture of this renderer has; A may deviate by no more.
static constexpr int A_SIDE = 63, B_SIDE = 136, C_COLS = 28, C_ROWS = 20;
static constexpr float A_CENTRE = 16.0f, PLANE_Z = 8.0f, C_X0 = 4.0f, C_Y0 = 33.0f, C_OPACITY = 0.05f;
static constexpr double C_SIGMA_PX = 1.5;
static double a_spacing() { return 0.3 / pixels_per_metre(); }
static double a_sigma() { return 0.06 / pixels_per_metre(); }
static double c_spacing() { return 1.0 / pixels_per_metre(); }

// The focal length in pixels; the optical axis meets the view at its centre.
static double focal_px() { return pixels_per_metre() * double(DISTANCE); }
// The screen footprint of an isotropic 3D Gaussian (sigma_px wide on the axis) whose centre projects to (u, v): the EWA
// projection J Sigma J^T with J = f/Z [[1, 0, -X/Z], [0, 1, -Y/Z]] gives s^2 [[1 + a^2, a b], [a b, 1 + b^2]], with a and b
// the offsets from the view centre over the focal length (rows counted downwards, so the sign of b cancels in a b). That
// is geometry, not an error of the renderer: a ball off the axis covers more of the view. Its area grows by
// sqrt(det) / s^2 = sqrt(1 + a^2 + b^2); over the measured block of C, 20 to 32 px off the axis (f = 45.7 px), that is +13 to +23 %.
static void oblique_footprint(double p_s2, double p_u, double p_v, double &r_xx, double &r_xy, double &r_yy) {
	const double a = (p_u - 0.5 * VIEW.x) / focal_px(), b = (p_v - 0.5 * VIEW.y) / focal_px();
	r_xx = p_s2 * (1.0 + a * a);
	r_xy = p_s2 * a * b;
	r_yy = p_s2 * (1.0 + b * b);
}

// C's true coverage over a block of view pixels: each pixel sampled 8 x 8 times, every splat composited with its own footprint,
// the oblique one above (p_oblique; false gives the flat 1.5 px disc everywhere, for comparison only). The truth has no
// low-pass dilation, no fast exp, no opacity quantisation and no alpha floor: those are what the renderer does to splats of
// an ordinary size today, and that deviation is the allowance A is measured against. One colour, so the order does not
// matter: coverage = 1 - prod(1 - alpha_i).
static double c_reference_coverage(int p_x0, int p_x1, int p_y0, int p_y1, bool p_rows_flipped, bool p_oblique) {
	const double ppm = pixels_per_metre(), s2 = C_SIGMA_PX * C_SIGMA_PX;
	double sum = 0.0;
	for (int py = p_y0; py < p_y1; ++py) {
		for (int px = p_x0; px < p_x1; ++px) {
			for (int j = 0; j < 8; ++j) {
				for (int i = 0; i < 8; ++i) {
					const double sx = px + (i + 0.5) / 8.0, sy = py + (j + 0.5) / 8.0;
					double transmit = 1.0;
					for (int r = 0; r < C_ROWS; ++r) {
						for (int c = 0; c < C_COLS; ++c) {
							const double u = 0.5 * VIEW.x + (C_X0 + c_spacing() * c - A_CENTRE) * ppm;
							const double up = (C_Y0 + c_spacing() * r - A_CENTRE) * ppm;
							const double v = p_rows_flipped ? 0.5 * VIEW.y + up : 0.5 * VIEW.y - up;
							double xx = s2, xy = 0.0, yy = s2;
							if (p_oblique) { oblique_footprint(s2, u, v, xx, xy, yy); }
							const double dx = sx - u, dy = sy - v, det = xx * yy - xy * xy;
							const double q = (yy * dx * dx - 2.0 * xy * dx * dy + xx * dy * dy) / det;
							if (q < 25.0) { transmit *= 1.0 - C_OPACITY * std::exp(-0.5 * q); }
						}
					}
					sum += 1.0 - transmit;
				}
			}
		}
	}
	return sum / (64.0 * double((p_x1 - p_x0) * (p_y1 - p_y0)));
}

static Ref<GaussianSplatWorld> paged_world(const LocalVector<Gaussian> &p_splats, const String &p_path, bool p_candidate = false, int p_root_e = 6);

static Ref<GaussianSplatWorld> fine_leaf_world(const String &p_path, bool p_candidate) {
	LocalVector<Gaussian> splats;
	splats.resize(A_SIDE * A_SIDE + B_SIDE * B_SIDE + C_COLS * C_ROWS);
	for (uint32_t i = 0; i < splats.size(); ++i) {
		Gaussian &g = splats[i];
		g.rotation = Quaternion();
		g.opacity = 0.9f;
		if (i >= uint32_t(A_SIDE * A_SIDE + B_SIDE * B_SIDE)) {
			const int j = int(i) - A_SIDE * A_SIDE - B_SIDE * B_SIDE, x = j % C_COLS, y = j / C_COLS;
			const float s = float(c_spacing());
			g.position = Vector3(C_X0 + s * float(x), C_Y0 + s * float(y), PLANE_Z);
			g.scale = Vector3(1.0f, 1.0f, 1.0f) * float(C_SIGMA_PX / pixels_per_metre());
			g.opacity = C_OPACITY;
			g.sh_dc = Color(-1.5f, -1.5f, 1.5f, 1.0f); // Blue.
		} else if (i < uint32_t(A_SIDE * A_SIDE)) {
			const int x = int(i) % A_SIDE, y = int(i) / A_SIDE;
			const float s = float(a_spacing());
			g.position = Vector3(A_CENTRE + s * (float(x) - 0.5f * float(A_SIDE - 1)), A_CENTRE + s * (float(y) - 0.5f * float(A_SIDE - 1)), PLANE_Z);
			g.scale = Vector3(1.0f, 1.0f, 1.0f) * float(a_sigma());
			g.sh_dc = Color(-1.5f, 1.5f, -1.5f, 1.0f); // Green.
		} else {
			const int j = int(i) - A_SIDE * A_SIDE, x = j % B_SIDE, y = j / B_SIDE;
			g.position = Vector3(33.0f + 30.0f * float(x) / float(B_SIDE), 1.0f + 30.0f * float(y) / float(B_SIDE), PLANE_Z);
			g.scale = Vector3(0.25f, 0.25f, 0.25f);
			g.sh_dc = Color(1.5f, -1.5f, -1.5f, 1.0f); // Red.
		}
	}
	return paged_world(splats, p_path, p_candidate);
}

// Production cases round-trip through a paged world. The private test rule stays in memory.
static Ref<GaussianSplatWorld> paged_world(const LocalVector<Gaussian> &p_splats, const String &p_path, bool p_candidate, int p_root_e) {
	Ref<GaussianData> data;
	data.instantiate();
	LocalVector<Gaussian> splats = p_splats;
	LocalVector<Vector3> sh;
	data->set_gaussian_payload(splats, sh, 0u, 0u, false, false);
	GaussianData::SaveSnapshot snapshot;
	if (data->capture_save_snapshot(snapshot) != OK) { return Ref<GaussianSplatWorld>(); }
	gs_hlod::BakeInput input;
	input.gaussians = snapshot.get_gaussians().ptr();
	input.count = snapshot.get_gaussians().size();
	GaussianSplatHlodCell root;
	root.e = p_root_e;
	gs_hlod::BakeParams params;
	params.forced_root = &root;
	params.interior.coverage_candidate = p_candidate;
	gs_hlod::BakeResult baked;
	String reason;
	Vector<StaticChunk> chunks;
	if (!gs_hlod::bake_world(input, params, baked, &reason) || !GaussianSplatWorld::build_hlod_leaf_chunks(baked.tree, chunks)) {
		return Ref<GaussianSplatWorld>();
	}
	Ref<GaussianData> leaves;
	leaves.instantiate();
	leaves->set_gaussian_payload(baked.leaf_gaussians, baked.leaf_sh_high_order, 0u, 0u, false, false);
	Ref<GaussianSplatWorld> source;
	source.instantiate();
	source->set_gaussian_data(leaves);
	source->set_static_chunks(chunks);
	source->set_hlod_tree(std::move(baked.tree));
	if (p_candidate) { return source; } // The candidate is resident only, never persisted under an existing rule.
	if (source->save_hlod_paged(p_path) != OK) { return Ref<GaussianSplatWorld>(); }
	Error err = ERR_BUG;
	ResourceFormatLoaderGaussianSplatWorld loader;
	Ref<GaussianSplatWorld> paged = loader.load(p_path, "", &err);
	return err == OK && paged.is_valid() && paged->has_hlod_paged_source() ? paged : Ref<GaussianSplatWorld>();
}

// One project setting at its registered default (or p_value), restored afterwards.
struct ScopedDefault {
	ProjectSettings *ps = ProjectSettings::get_singleton();
	String key;
	bool had = false;
	Variant previous;
	explicit ScopedDefault(const String &p_key, const Variant &p_value = Variant()) :
			key(p_key) {
		had = ps->has_setting(key);
		previous = had ? ps->get_setting(key) : Variant();
		ps->set_setting(key, p_value.get_type() == Variant::NIL ? ps->property_get_revert(key) : p_value);
	}
	~ScopedDefault() {
		if (had) { ps->set_setting(key, previous); } else { ps->clear(key); }
	}
};

// Pixels of a rectangle (half-open, in view pixels) whose colour is not black; -1 when the image is unreadable.
static int64_t lit_in(const Vector<uint8_t> &p_pixels, int p_x0, int p_x1, int p_y0, int p_y1) {
	if (p_pixels.size() != int64_t(VIEW.x) * VIEW.y * 4) { return -1; }
	int64_t lit = 0;
	for (int y = p_y0; y < p_y1; ++y) {
		for (int x = p_x0; x < p_x1; ++x) {
			const int64_t i = (int64_t(y) * VIEW.x + x) * 4;
			lit += p_pixels[i] != 0 || p_pixels[i + 1] != 0 || p_pixels[i + 2] != 0 ? 1 : 0;
		}
	}
	return lit;
}

// p_antialiased: antialiasing_compensation "always" (1), so the world's row carries GS_INSTANCE_FLAG_ANTIALIASED and every
// splat gets the full low-pass compensation; by default (automatic) a world with merged levels gets none.
static void subpixel_leaf_case(bool p_antialiased, bool p_candidate = false) {
	const char *row_kind = p_antialiased ? "antialiased row (compensation always)" : "default row (compensation automatic)";
	MESSAGE(String(row_kind)); // a bare const char * would print its address
	ScopedDefault low_pass("rendering/gaussian_splatting/rasterization/antialiasing_compensation", p_antialiased ? Variant(1) : Variant());
	SceneTree *tree = SceneTree::get_singleton();
	TestGaussianSplatting::GsTestPresentTarget target{ VIEW };
	if (!tree || !tree->get_root() || !target.is_valid()) { FAIL("WorldSceneTree GPU harness required: ", target.get_failure()); return; }
	const bool quantized_before = g_quantization_config.per_chunk_quantization;
	g_quantization_config.per_chunk_quantization = false;
	GaussianSplatManager *manager = GaussianSplatManager::get_singleton();
	GaussianSplatManager *owned_manager = manager ? nullptr : memnew(GaussianSplatManager);
	if (owned_manager) { manager = owned_manager; }
	RenderingDevice *previous_device = manager->set_primary_rendering_device_for_testing(RenderingDevice::get_singleton());
	GaussianSplatSceneDirector *owned_director = GaussianSplatSceneDirector::get_singleton() ? nullptr : memnew(GaussianSplatSceneDirector);
	const String path = OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_subpixel_leaf_%d.gsplatworld", int64_t(OS::get_singleton()->get_ticks_usec())));
	GaussianSplatWorld3D *node = nullptr;
	Ref<GaussianSplatRenderer> renderer;
	const auto cleanup = [&]() {
		renderer.unref();
		if (node) {
			tree->get_root()->remove_child(node);
			memdelete(node);
			node = nullptr;
			tree->process(0.0);
		}
		if (owned_director) { memdelete(owned_director); owned_director = nullptr; }
		manager->set_primary_rendering_device_for_testing(previous_device);
		if (owned_manager) { memdelete(owned_manager); owned_manager = nullptr; }
		g_quantization_config.per_chunk_quantization = quantized_before;
		DirAccess::remove_absolute(path);
	};

	Ref<GaussianSplatWorld> world = fine_leaf_world(path, p_candidate);
	if (world.is_null()) { cleanup(); FAIL("the world could not be baked, written or loaded as a paged world"); return; }
	node = memnew(GaussianSplatWorld3D);
	node->set_auto_apply_on_ready(false);
	node->set_world(world);
	tree->get_root()->add_child(node);
	tree->process(0.0);
	node->apply_world();
	renderer = node->get_renderer();
	if (renderer.is_null()) { cleanup(); FAIL("World3D did not obtain its shared renderer"); return; }
	RenderSceneDataRD scene_data;
	RenderDataRD render_data;
	scene_data.cam_transform = Transform3D(Basis(), Vector3(A_CENTRE, A_CENTRE, PLANE_Z + DISTANCE));
	scene_data.cam_projection.set_perspective(FOV_DEGREES, 1.0f, 0.1f, 200.0f);
	render_data.scene_data = &scene_data;
	render_data.render_buffers = target.get_buffers();
	const auto &state = renderer->get_resource_state();
	const auto frame = [&]() {
		tree->process(0.0);
		Vector<uint8_t> pixels;
		if (target.clear_to_black()) {
			renderer->render_scene_instance(&render_data);
			pixels = target.read_pixels();
		}
		TestGaussianSplatting::gs_end_real_frame(renderer->get_device_state().rd);
		return pixels;
	};

	// Settled: the world draws and the drawn set has not changed for longer than a level cross-fade.
	Vector<uint8_t> pixels;
	String digest;
	int steady = 0;
	const auto settled = TestGaussianSplatting::gs_pump_until([&]() {
		pixels = frame();
		const bool drew = state.hlod_frame_active && state.hlod_reason == String("active") && state.hlod_world_draw_records > 0;
		const String now = state.hlod_cut_telemetry.drawn_digest;
		steady = drew && !now.is_empty() && now == digest && !state.hlod_pending_candidate.active ? steady + 1 : 0;
		digest = now;
		return steady >= int(gs_hlod_runtime::kDefaultFadeFrames) + 8;
	});
	if (!settled.ready()) { const String why = settled.describe(); cleanup(); FAIL("the view never settled: ", why); return; }

	// Premises by name: the tree has the shape, the cut draws the fine leaf beside its coarse sibling's subtree, and the leaf's
	// splats are below the binner's sub-pixel edge (0.3 px minor radius x the opacity-aware sigma).
	const Ref<GaussianSplatHlodRuntimeData> snapshot = state.hlod_snapshot;
	if (snapshot.is_null() || snapshot->nodes.is_empty()) { cleanup(); FAIL("premise: no runtime snapshot"); return; }
	const GaussianSplatHlodRuntimeData::Node &root = snapshot->nodes[0];
	int32_t leaf = -1, coarse = -1;
	for (uint32_t c = root.topology.first_child; c < root.topology.first_child + root.topology.child_count && c < uint32_t(snapshot->nodes.size()); ++c) {
		const GaussianSplatHlodRuntimeData::Node &child = snapshot->nodes[c];
		if (child.topology.is_leaf() != p_candidate && child.bounds_center.x < 32.0f && child.bounds_center.y < 32.0f) { leaf = int32_t(c); }
		if (!child.topology.is_leaf() && child.bounds_center.x > 32.0f) { coarse = int32_t(c); }
	}
	String drawn;
	for (int i = 0; i < state.hlod_cut_telemetry.drawn_ids.size(); ++i) { drawn += itos(state.hlod_cut_telemetry.drawn_ids[i]) + " "; }
	MESSAGE(snapshot->nodes.size(), " nodes; root children ", int64_t(root.topology.child_count), "; fine leaf ", leaf, ", coarse interior ", coarse, "; drawn ", drawn);
	if (p_candidate) {
		if (leaf < 0 || coarse < 0 || !snapshot->coverage_candidate) {
			cleanup();
			FAIL("expected a separate candidate parent for A beside the interior for B");
			return;
		}
		const auto &a = snapshot->nodes[leaf].topology;
		CHECK(a.height == 1u);
		CHECK(a.child_count >= 2u);
		CHECK(a.payload_count <= (A_SIDE * A_SIDE + 3u) / 4u);
	} else {
		const bool shaped = leaf >= 0 && coarse >= 0 && snapshot->nodes[leaf].topology.payload_count == uint32_t(A_SIDE * A_SIDE);
		CHECK_MESSAGE(shaped, "premise: the root's children are not one leaf of the fine plane beside an interior node of the coarse one");
	}
	const double sigma_px = a_sigma() * pixels_per_metre();
	const double enter_px = sigma_px * std::sqrt(2.0 * std::log(0.9 * 255.0));
	CHECK_MESSAGE(enter_px < 0.25, "premise: the fine splats' minor radius ", enter_px, " px is not clearly below the 0.3 px sub-pixel edge");
	bool leaf_drawn = false;
	for (int i = 0; i < state.hlod_cut_telemetry.drawn_ids.size(); ++i) { leaf_drawn = leaf_drawn || state.hlod_cut_telemetry.drawn_ids[i] == leaf; }

	// The coarse plane lights the right edge of the view (x from 33 m), so the view draws at all.
	const int b_from = int(std::ceil(0.5 * VIEW.x + (33.0 - A_CENTRE) * pixels_per_metre())) + 1;
	const int64_t b_lit = lit_in(pixels, b_from, VIEW.x, 16, 48);
	CHECK_MESSAGE(b_lit == int64_t(VIEW.x - b_from) * 32, "control: the coarse plane lights ", b_lit, " of ", int64_t(VIEW.x - b_from) * 32, " pixels");
	// The fine plane covers about 19 x 19 pixels around the centre; its inner 12 x 12 must be lit, whichever level draws it.
	const int64_t a_lit = lit_in(pixels, 26, 38, 26, 38);
	MESSAGE("fine leaf drawn: ", leaf_drawn, ", its inner pixels lit: ", a_lit, " of 144, coarse plane lit: ", b_lit, ", ", int64_t(state.hlod_selected_nodes), " nodes, ", int64_t(state.hlod_selected_splats), " splats");
	CHECK_MESSAGE(a_lit == 144, "the fine plane's area is black in ", 144 - a_lit, " of 144 pixels", String(leaf_drawn ? " although its leaf is drawn" : ""));
	// The production cases still require the actual leaf. The independent candidate must use A's own proxy.
	CHECK_MESSAGE(leaf_drawn, "the requested fine-plane node is not in the drawn set");
	if (p_candidate) {
		const auto &a = snapshot->nodes[leaf].topology;
		for (int i = 0; i < state.hlod_cut_telemetry.drawn_ids.size(); ++i) {
			const auto id = state.hlod_cut_telemetry.drawn_ids[i];
			CHECK_FALSE((uint32_t(id) >= a.first_child && uint32_t(id) < a.first_child + a.child_count));
		}
	}

	// Brightness. Lit is not enough: a renderer that keeps the sub-pixel splats but dilates them at full alpha paints the plane
	// several times too bright (the opposite error). The target is the true picture, 1.0 x the true coverage; the allowance
	// is what this renderer gets wrong anyway on splats of an ordinary size: C's deviation from its own true coverage (8 x 8
	// samples per pixel, oblique footprints, no dilation, no alpha floor) in the same frame, plus the 8-bit rounding of A's own
	// mean. Both truths contain the oblique projection (geometry); neither contains what the renderer adds to every splat: the
	// 0.3 px^2 low-pass dilation without energy compensation (+7 % on C), the Schraudolph fast exp (overestimates by about 4 %
	// on average), the opacity's unorm8 payload (0.05 is sent as 13/255) and the 1/255 alpha floor. A CPU model of exactly
	// those steps puts C at about 1.18 to 1.24 x its flat-disc truth, 1.03 to 1.11 x its oblique one; that remainder is the
	// allowance, and it does not depend on the candidate under test.
	//  - A's splats do not overlap (0.3 px apart, sigma 0.06 px), so its true area-averaged coverage is their summed area over
	//    the spacing: 2 pi sigma^2 alpha / s^2 = 0.226, times their oblique growth (the overlap terms are below 0.3 %).
	//  - Dropping the splats gives 0; dilating them at full alpha covers the plane (about 1.0, 4.4 x).
	//  - Dilating with the energy kept (alpha x the area ratio) is predicted at about 0.6 x: each faint dilated footprint (peak
	//    alpha 0.0107) loses its rim under the raster's 1/255 alpha floor, only the central 1 - 1/(255 x 0.0107) = 0.63 of
	//    its mass is shaded. That is an error of the picture, not a tolerance, so this check fails it.
	// Channels are decoded with the target's transfer, read from the coarse plane's minor channel (0.024 at full coverage:
	// 6 as linear codes, 43 as sRGB codes).
	// The splats' oblique growth (oblique_footprint()) over the measured block: A sits within 6 px of the axis, about +0.6 %.
	double oblique_area = 0.0;
	for (int y = 26; y < 38; ++y) {
		for (int x = 26; x < 38; ++x) {
			const double a = (x + 0.5 - 0.5 * VIEW.x) / focal_px(), b = (y + 0.5 - 0.5 * VIEW.y) / focal_px();
			oblique_area += std::sqrt(1.0 + a * a + b * b) / 144.0;
		}
	}
	const double coverage_true = 2.0 * Math::PI * sigma_px * sigma_px * 0.9 / (0.3 * 0.3) * oblique_area;
	// The splats carry no DC-encoding tag (render_meta 0 = legacy_bias), so the shader decodes sh_dc with the legacy sigmoid,
	// 1.5 sigmoid(dc) - 0.25 (gs_sh_binning.glsl evaluate_sh_with_bands): 0.976 and 0.024 for dc = +-1.5. New imports use
	// linear_rgb (dc + 0.5); the coverage below is normalised to the full colour, so the encoding does not enter it.
	const auto legacy_dc = [](double p_dc) { return 1.5 / (1.0 + std::exp(-p_dc)) - 0.25; };
	const double dc_major = legacy_dc(1.5), dc_minor = legacy_dc(-1.5);
	const auto mean_channel = [&](int p_c, int p_x0, int p_x1, int p_y0, int p_y1, const auto &p_decode) {
		double sum = 0.0;
		for (int y = p_y0; y < p_y1; ++y) {
			for (int x = p_x0; x < p_x1; ++x) { sum += p_decode(double(pixels[(int64_t(y) * VIEW.x + x) * 4 + p_c]) / 255.0); }
		}
		return sum / double((p_x1 - p_x0) * (p_y1 - p_y0));
	};
	const auto raw = [](double p_c) { return p_c; };
	const auto srgb_to_linear = [](double p_c) { return p_c <= 0.04045 ? p_c / 12.92 : std::pow((p_c + 0.055) / 1.055, 2.4); };
	const auto linear_to_srgb = [](double p_c) { return p_c <= 0.0031308 ? p_c * 12.92 : 1.055 * std::pow(p_c, 1.0 / 2.4) - 0.055; };
	CHECK_MESSAGE(pixels.size() == int64_t(VIEW.x) * VIEW.y * 4, "the view's pixels could not be read");
	if (pixels.size() == int64_t(VIEW.x) * VIEW.y * 4) {
		const bool srgb = mean_channel(1, b_from, VIEW.x, 16, 48, raw) > 0.5 * (dc_minor + linear_to_srgb(dc_minor)); // midway
		const auto decode = [&](double p_c) { return srgb ? srgb_to_linear(p_c) : p_c; };
		const auto rounding = [&](double p_code) { return std::abs(decode(MIN(p_code + 0.5 / 255.0, 1.0)) - decode(p_code)) / MAX(decode(p_code), 1e-6); };
		const double b_major = mean_channel(0, b_from, VIEW.x, 16, 48, decode);
		CHECK_MESSAGE(std::abs(b_major / dc_major - 1.0) < 0.1, "control: the coarse plane's red ", b_major, " is not its colour ", dc_major,
				" at full coverage (", String(srgb ? "sRGB" : "linear"), " target)");
		// C: inner block 4.5 px (3 sigma) inside its left, right and lower edges; its upper edge is outside the view. Rows are
		// counted from the top; a target read bottom-up shows C in the mirrored rows instead.
		const int cx0 = int(std::ceil(0.5 * VIEW.x + (C_X0 - A_CENTRE) * pixels_per_metre() + 3.0 * C_SIGMA_PX));
		const int cx1 = int(std::floor(0.5 * VIEW.x + (C_X0 + c_spacing() * (C_COLS - 1) - A_CENTRE) * pixels_per_metre() - 3.0 * C_SIGMA_PX));
		const int cy1 = int(std::floor(0.5 * VIEW.y - (C_Y0 - A_CENTRE) * pixels_per_metre() - 3.0 * C_SIGMA_PX));
		const bool flipped = mean_channel(2, cx0, cx1, VIEW.y - cy1, VIEW.y, raw) > mean_channel(2, cx0, cx1, 0, cy1, raw);
		const int ry0 = flipped ? VIEW.y - cy1 : 0, ry1 = flipped ? VIEW.y : cy1;
		const double c_true = c_reference_coverage(cx0, cx1, 0, cy1, false, true);
		const double c_true_flat = c_reference_coverage(cx0, cx1, 0, cy1, false, false);
		// Coverage is a channel over the colour that full coverage shows in the same frame (the coarse plane's red, same SH
		// value), so the colour's own encoding and rounding (R11G11B10 in the payload) cancel out of A and C alike.
		const double full = b_major;
		const double c_cov = mean_channel(2, cx0, cx1, ry0, ry1, decode) / full;
		const double c_dev = std::abs(c_cov / c_true - 1.0) + rounding(mean_channel(2, cx0, cx1, ry0, ry1, raw));
		MESSAGE("yardstick C: coverage ", c_cov, " against the true ", c_true, " over ", (cx1 - cx0) * (ry1 - ry0), " px (", c_cov / c_true, " x; against flat discs ", c_cov / c_true_flat, " x)",
				String(flipped ? ", rows read bottom-up" : ""));
		CHECK_MESSAGE((cx1 - cx0 >= 8 && cy1 >= 4), "premise: the yardstick block is ", cx1 - cx0, " x ", cy1, " px");
		CHECK_MESSAGE(c_dev < 0.2, "control: splats of an ordinary size deviate by ", c_dev, " from their true picture");
		const double a_code = mean_channel(1, 26, 38, 26, 38, raw);
		// A black plane has no brightness to compare (and its rounding allowance would divide by zero): that is the defect.
		if (a_code * 255.0 < 0.5) {
			CHECK_MESSAGE(false, "the fine plane is black (mean code ", a_code * 255.0, " of 255): its splats are not drawn");
			cleanup();
			return;
		}
		const double coverage = mean_channel(1, 26, 38, 26, 38, decode) / full;
		if (p_candidate) { CHECK(std::abs(coverage - coverage_true) <= 0.03); }
		const double allowed = c_dev + rounding(a_code);
		MESSAGE("fine plane coverage ", coverage, " against the true ", coverage_true, " (", coverage / coverage_true, " x), allowed +/- ", allowed,
				", ", String(srgb ? "sRGB" : "linear"), " target");
		CHECK_MESSAGE(std::abs(coverage / coverage_true - 1.0) <= allowed, "the fine plane's picture is off by ", coverage / coverage_true - 1.0,
				" (allowed ", allowed, ", what splats of an ordinary size show)");
	}
	cleanup();
}

// The #1957 review cases. One world of the given splats in the root cell [0, 64) m, one view looking down -z from p_camera,
// the world node's opacity (the renderer's opacity multiplier) set to p_opacity. p_body(draw) gets draw(tiny): it sets the
// renderer's tiny_splat_screen_radius, draws until the world draws and its drawn set has not changed for longer than a level
// cross-fade, and returns the pixels (RGBA8, rows from the top; empty when it never settled, after a FAIL).
template <typename TBody>
static void review_view_case(const LocalVector<Gaussian> &p_splats, const Size2i &p_view, float p_fov, const Vector3 &p_camera,
		float p_opacity, const Variant &p_low_pass, TBody p_body, bool p_floor_candidate = false) {
	ScopedDefault low_pass("rendering/gaussian_splatting/rasterization/antialiasing_compensation", p_low_pass);
	SceneTree *tree = SceneTree::get_singleton();
	TestGaussianSplatting::GsTestPresentTarget target{ p_view };
	if (!tree || !tree->get_root() || !target.is_valid()) { FAIL("WorldSceneTree GPU harness required: ", target.get_failure()); return; }
	const bool quantized_before = g_quantization_config.per_chunk_quantization;
	g_quantization_config.per_chunk_quantization = false;
	GaussianSplatManager *manager = GaussianSplatManager::get_singleton();
	GaussianSplatManager *owned_manager = manager ? nullptr : memnew(GaussianSplatManager);
	if (owned_manager) { manager = owned_manager; }
	RenderingDevice *previous_device = manager->set_primary_rendering_device_for_testing(RenderingDevice::get_singleton());
	GaussianSplatSceneDirector *owned_director = GaussianSplatSceneDirector::get_singleton() ? nullptr : memnew(GaussianSplatSceneDirector);
	const String path = OS::get_singleton()->get_temp_path().path_join(vformat("godotgs_subpixel_review_%d.gsplatworld", int64_t(OS::get_singleton()->get_ticks_usec())));
	GaussianSplatWorld3D *node = nullptr;
	Ref<GaussianSplatRenderer> renderer;
	const auto cleanup = [&]() {
		renderer.unref();
		if (node) {
			tree->get_root()->remove_child(node);
			memdelete(node);
			node = nullptr;
			tree->process(0.0);
		}
		if (owned_director) { memdelete(owned_director); owned_director = nullptr; }
		manager->set_primary_rendering_device_for_testing(previous_device);
		if (owned_manager) { memdelete(owned_manager); owned_manager = nullptr; }
		g_quantization_config.per_chunk_quantization = quantized_before;
		DirAccess::remove_absolute(path);
	};
	Ref<GaussianSplatWorld> world = paged_world(p_splats, path, p_floor_candidate, p_floor_candidate ? 0 : 6);
	if (world.is_null()) { cleanup(); FAIL("the world could not be baked, written or loaded as a paged world"); return; }
	node = memnew(GaussianSplatWorld3D);
	node->set_auto_apply_on_ready(false);
	node->set_world(world);
	node->set_opacity(p_opacity);
	tree->get_root()->add_child(node);
	tree->process(0.0);
	node->apply_world();
	renderer = node->get_renderer();
	if (renderer.is_null()) { cleanup(); FAIL("World3D did not obtain its shared renderer"); return; }
	RenderSceneDataRD scene_data;
	RenderDataRD render_data;
	const Basis camera_basis = p_floor_candidate ? Basis(Vector3(1, 0, 0), -std::atan(1.6f / 8.1f)) : Basis();
	scene_data.cam_transform = Transform3D(camera_basis, p_camera);
	scene_data.cam_projection.set_perspective(p_fov, float(p_view.x) / float(p_view.y), 0.1f, 200.0f);
	render_data.scene_data = &scene_data;
	render_data.render_buffers = target.get_buffers();
	const auto &state = renderer->get_resource_state();
	const auto draw = [&](float p_tiny) {
		renderer->set_tiny_splat_screen_radius(p_tiny);
		Vector<uint8_t> pixels;
		String digest;
		int steady = 0;
		const auto settled = TestGaussianSplatting::gs_pump_until([&]() {
			tree->process(0.0);
			pixels.clear();
			if (target.clear_to_black()) {
				renderer->render_scene_instance(&render_data);
				pixels = target.read_pixels();
			}
			TestGaussianSplatting::gs_end_real_frame(renderer->get_device_state().rd);
			const bool drew = state.hlod_frame_active && state.hlod_reason == String("active") && state.hlod_world_draw_records > 0;
			const String now = state.hlod_cut_telemetry.drawn_digest;
			steady = drew && !now.is_empty() && now == digest && !state.hlod_pending_candidate.active ? steady + 1 : 0;
			digest = now;
			return steady >= int(gs_hlod_runtime::kDefaultFadeFrames) + 8;
		});
		if (!settled.ready()) { FAIL("the view never settled: ", settled.describe()); return Vector<uint8_t>(); }
		if (pixels.size() != int64_t(p_view.x) * p_view.y * 4) { FAIL("the view's pixels could not be read"); return Vector<uint8_t>(); }
		if (p_floor_candidate) {
			const auto &ids = state.hlod_cut_telemetry.drawn_ids;
			if (state.hlod_snapshot.is_null() || !state.hlod_snapshot->coverage_candidate ||
					ids.size() != 1 || ids[0] != 0 || state.hlod_selected_splats != 4096) {
				FAIL("expected only the height-one floor proxy");
				return Vector<uint8_t>();
			}
		}
		return pixels;
	};
	p_body(draw);
	cleanup();
}

// Mean of a channel over a rectangle (half-open), as codes in [0, 1], or in linear light when p_srgb.
static double mean_linear(const Vector<uint8_t> &p_pixels, int p_width, int p_c, int p_x0, int p_x1, int p_y0, int p_y1, bool p_srgb) {
	double sum = 0.0;
	for (int y = p_y0; y < p_y1; ++y) {
		for (int x = p_x0; x < p_x1; ++x) {
			const double c = double(p_pixels[(int64_t(y) * p_width + x) * 4 + p_c]) / 255.0;
			sum += p_srgb ? (c <= 0.04045 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4)) : c;
		}
	}
	return sum / double((p_x1 - p_x0) * (p_y1 - p_y0));
}

// #1957 review (P2, opacity multiplier). A plane of sub-pixel splats (sigma 0.2 px, 1 px apart, opacity 0.9) on an antialiased
// row with the world's opacity at 8: each splat's compensated peak is 0.9 x 8 x 0.04 / 0.34 = 0.85, too opaque to carry 1/keep,
// so the thinning must keep all of them. With the opacity product clamped to 1 before keep was chosen, keep came out at
// (0.2 / 0.3)^2 = 0.44 and the boosted alpha saturated at 0.99: the plane lost about a quarter of its coverage. The oracle is
// the same plane with the thinning off (tiny_splat_screen_radius 0.05, every splat drawn energy-corrected), in the same run.
TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] sub-pixel thinning keeps its energy at an opacity multiplier of 8 (#1957)") {
	constexpr int SIDE = 24;
	constexpr double SIGMA_PX = 0.2, OPACITY = 0.9, MULTIPLIER = 8.0;
	const double ppm = pixels_per_metre(); // The 64 x 64 view at 40 m, 70 degrees.
	LocalVector<Gaussian> splats;
	splats.resize(SIDE * SIDE);
	for (uint32_t i = 0; i < splats.size(); ++i) {
		Gaussian &g = splats[i];
		const int x = int(i) % SIDE, y = int(i) / SIDE;
		g.rotation = Quaternion();
		g.opacity = float(OPACITY);
		g.position = Vector3(A_CENTRE + float((x - 0.5 * (SIDE - 1)) / ppm), A_CENTRE + float((y - 0.5 * (SIDE - 1)) / ppm), PLANE_Z);
		g.scale = Vector3(1.0f, 1.0f, 1.0f) * float(SIGMA_PX / ppm);
		g.sh_dc = Color(-1.5f, 1.5f, -1.5f, 1.0f); // Green.
	}
	// Premise: the splats are in the ramp (raw minor radius under 0.3 + 0.7 px at the opacity-aware sigma of the clamped
	// opacity, 1) and too opaque to thin: drawn / 0.5 > 1.
	const double radius_px = SIGMA_PX * std::sqrt(2.0 * std::log(255.0));
	const double drawn = OPACITY * MULTIPLIER * SIGMA_PX * SIGMA_PX / (SIGMA_PX * SIGMA_PX + 0.3);
	CHECK_MESSAGE(radius_px < 1.0, "premise: the splats' raw minor radius ", radius_px, " px is not inside the sub-pixel ramp");
	CHECK_MESSAGE(drawn > 0.5, "premise: the compensated peak ", drawn, " could carry a thinning");
	review_view_case(splats, VIEW, FOV_DEGREES, Vector3(A_CENTRE, A_CENTRE, PLANE_Z + DISTANCE), float(MULTIPLIER), Variant(1), [&](const auto &p_draw) {
		const Vector<uint8_t> thinned = p_draw(0.3f);
		if (thinned.is_empty()) { return; }
		const Vector<uint8_t> unthinned = p_draw(0.05f);
		if (unthinned.is_empty()) { return; }
		// The plane covers 24 x 24 px around the centre; its inner 16 x 16. Both pictures share the target and its transfer, so
		// the ratio is taken on the codes: drawn whole, the two are the same picture; the defect made the thinned one about a
		// quarter darker in linear light, more than a tenth in sRGB codes.
		const double a = mean_linear(thinned, VIEW.x, 1, 24, 40, 24, 40, false), b = mean_linear(unthinned, VIEW.x, 1, 24, 40, 24, 40, false);
		MESSAGE("plane green code, thinning on: ", a * 255.0, ", thinning off: ", b * 255.0, " (", a / MAX(b, 1e-9), " x)");
		// At the multiplier 1 the same plane covers about a fifth (code under 0.5 in either transfer); at 8 about 0.84.
		CHECK_MESSAGE(b > 0.6, "control: the plane drawn whole is dark (code ", b * 255.0, "): the opacity multiplier is not in effect");
		CHECK_MESSAGE(std::abs(a / MAX(b, 1e-9) - 1.0) < 0.03, "with the opacity multiplier at 8 the thinned plane is ", a / MAX(b, 1e-9),
				" x as bright as the same plane drawn whole");
	});
}

// #1957 review (P2, tile edge). With tiny_splat_screen_radius 10 a splat of sigma 4 px and opacity 0.1 is in the ramp (raw
// minor radius 4 x 2.545 = 10.18 px) and is thinned with keep 1/4, so a kept splat's peak rises to about 0.39. The ellipse
// and the tile range were built from the opacity 0.1 (10.3 px); the 1/255 contour of the raised peak reaches about 12 px.
// Each splat sits 10.8 px left of a tile edge (x = 5.2 mod 16), so the first column of the next tile has alpha about 0.0078
// (2/255): it must be lit, not cut at the tile edge. 16 splats 48 px apart (the thinning keeps about 4); the oracle is the
// splats' own footprint (low-pass 0.3 px^2, oblique projection), checked only where it is at least 1.5/255.
TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] a thinned splat whose peak rises is not cut at a tile edge (#1957)") {
	const Size2i view(192, 192);
	constexpr float FOV = 20.0f;
	constexpr double SIGMA_PX = 4.0, OPACITY = 0.1;
	const double focal = 0.5 * double(view.y) / std::tan(0.5 * double(FOV) * Math::PI / 180.0), ppm = focal / double(DISTANCE);
	const double xs[4] = { 21.2, 69.2, 117.2, 165.2 }, ys[4] = { 24.0, 72.0, 120.0, 168.0 }; // ys mirror onto themselves
	LocalVector<Gaussian> splats;
	splats.resize(16);
	for (uint32_t i = 0; i < 16; ++i) {
		Gaussian &g = splats[i];
		g.rotation = Quaternion();
		g.opacity = float(OPACITY);
		// Screen x = W/2 + (X - camera x) ppm, rows downwards: screen y = H/2 - (Y - camera y) ppm.
		g.position = Vector3(A_CENTRE + float((xs[i % 4] - 0.5 * view.x) / ppm), A_CENTRE - float((ys[i / 4] - 0.5 * view.y) / ppm), PLANE_Z);
		g.scale = Vector3(1.0f, 1.0f, 1.0f) * float(SIGMA_PX / ppm);
		g.sh_dc = Color(-1.5f, 1.5f, -1.5f, 1.0f); // Green.
	}
	const double sigma_bound = std::sqrt(2.0 * std::log(OPACITY * 255.0));
	CHECK_MESSAGE((SIGMA_PX * sigma_bound > 10.0 && SIGMA_PX * sigma_bound < 10.7), "premise: the raw minor radius ", SIGMA_PX * sigma_bound,
			" px is not in the ramp of the edge 10");
	review_view_case(splats, view, FOV, Vector3(A_CENTRE, A_CENTRE, PLANE_Z + DISTANCE), 1.0f, Variant(), [&](const auto &p_draw) {
		const Vector<uint8_t> pixels = p_draw(10.0f);
		if (pixels.is_empty()) { return; }
		const auto green = [&](int p_x, int p_y) { return int(pixels[(int64_t(p_y) * view.x + p_x) * 4 + 1]); };
		int kept = 0, required = 0, cut = 0;
		for (int i = 0; i < 16; ++i) {
			const double u = xs[i % 4], v = ys[i / 4];
			if (green(int(u), int(v)) == 0) { continue; } // Dropped by the thinning.
			++kept;
			// The footprint as the binner sees it: oblique EWA (see oblique_footprint()) plus the 0.3 px^2 low-pass.
			const double a = (u - 0.5 * view.x) / focal, b = (v - 0.5 * view.y) / focal, s2 = SIGMA_PX * SIGMA_PX;
			const double xx = s2 * (1.0 + a * a) + 0.3, xy = s2 * a * b, yy = s2 * (1.0 + b * b) + 0.3, det = xx * yy - xy * xy;
			// The kept peak with keep 1/4 (premise above: keep is the floor, the drawn opacity / 0.5 stays under it).
			const double peak = MIN(4.0 * OPACITY * std::sqrt(s2 * s2 / det), 1.0);
			const int tile_x = (int(u) / 16 + 1) * 16; // The first column of the next tile.
			for (int y = int(v) - 6; y <= int(v) + 6; ++y) {
				const double dx = tile_x + 0.5 - u, dy = y + 0.5 - v;
				const double alpha = peak * std::exp(-0.5 * (yy * dx * dx - 2.0 * xy * dx * dy + xx * dy * dy) / det);
				if (alpha < 1.5 / 255.0) { continue; }
				++required;
				cut += green(tile_x, y) == 0 ? 1 : 0;
			}
		}
		MESSAGE("kept ", kept, " of 16 splats; ", required, " pixels past the tile edge must be lit, ", cut, " are black");
		CHECK_MESSAGE((kept > 0 && kept < 16), "premise: the thinning kept ", kept, " of 16 splats");
		CHECK_MESSAGE(required > 0, "premise: no pixel past the tile edge reaches 1.5/255");
		CHECK_MESSAGE(cut == 0, cut, " of ", required, " pixels past the tile edge are black: the splat was cut at the tile edge");
	});
}

TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] a leaf of sub-pixel splats beside a coarse sibling is drawn, not dropped splat by splat (#1851)") {
	subpixel_leaf_case(false);
}

TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] the sub-pixel leaf on an antialiased row is drawn at its true brightness (#1851)") {
	subpixel_leaf_case(true);
}

TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] a fine sibling draws its own energy-corrected proxy (#1883)") {
	subpixel_leaf_case(false, true);
}

// One 1 m parent at 8.26 m slant distance, with the focal length of the 540p view.
// A small interior strip avoids the silhouette. This is a separate regression, not
// the full 286k floor or the two-background measurement from the issue.
TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] a distant floor proxy retains coverage at two opacities (#1972)") {
	LocalVector<Gaussian> floor;
	for (int z = 0; z < 143; ++z) {
		for (int x = 0; x < 143; ++x) {
			Gaussian g;
			g.position = Vector3(0.003f + 0.007f * x, 0.5f, 0.003f + 0.007f * z);
			g.scale = Vector3(0.004f, 0.0012f, 0.004f);
			g.rotation = Quaternion();
			g.opacity = 0.9f;
			g.sh_dc = Color(1.5f, -1.5f, -1.5f, 1.0f);
			floor.push_back(g);
		}
	}
	const Size2i view(128, 128);
	const float fov = float(360.0 / Math::PI * std::atan(64.0 * std::tan(37.5 * Math::PI / 180.0) / 270.0));
	for (float opacity : { 1.0f, 0.3f }) {
		review_view_case(floor, view, fov, Vector3(0.5f, 2.1f, 8.6f), opacity, Variant(), [&](const auto &p_draw) {
			const Vector<uint8_t> pixels = p_draw(0.3f);
			if (pixels.is_empty()) { return; } // draw reports its own failure
			const bool srgb = mean_linear(pixels, 128, 1, 54, 74, 62, 66, false) > 0.06;
			const double red = 1.5 / (1.0 + std::exp(-1.5)) - 0.25;
			const double coverage = mean_linear(pixels, 128, 0, 54, 74, 62, 66, srgb) / red;
			MESSAGE("floor multiplier ", opacity, " coverage ", coverage);
			// Interior acceptance windows around the 8–8.5 m reference. The second
			// rejects a blanket opacity boost even where the opaque case saturates.
			if (opacity == 1.0f) {
				CHECK(coverage >= 0.93);
				CHECK(coverage <= 1.02);
			} else {
				CHECK(std::abs(coverage - 0.662) <= 0.07);
			}
		}, true);
	}
}

} // namespace TestHlodSubpixelLeaf
