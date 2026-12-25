// #1851: a field of splats that together cover a surface must not vanish because each one is small.
// The cut may draw a leaf of very fine splats beside a sibling whose splats it can resolve (refinement_error_pixels(): the
// largest child decides, #1450). The tile binner's sub-pixel cull (#797) then drops every splat of that leaf, and the ground
// of the old-rule T0 world showed black 64 m cells. The oracle is the presented image of the leaf's area; the cut, the tree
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

// C's true coverage over a block of view pixels: each pixel sampled 8 x 8 times, every splat composited with its own footprint
// (no low-pass dilation, no alpha floor). One colour, so the order does not matter: coverage = 1 - prod(1 - alpha_i).
static double c_reference_coverage(int p_x0, int p_x1, int p_y0, int p_y1, bool p_rows_flipped) {
	const double ppm = pixels_per_metre(), s2 = C_SIGMA_PX * C_SIGMA_PX, reach2 = 25.0 * s2;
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
							const double d2 = (sx - u) * (sx - u) + (sy - v) * (sy - v);
							if (d2 < reach2) { transmit *= 1.0 - C_OPACITY * std::exp(-0.5 * d2 / s2); }
						}
					}
					sum += 1.0 - transmit;
				}
			}
		}
	}
	return sum / (64.0 * double((p_x1 - p_x0) * (p_y1 - p_y0)));
}

static Ref<GaussianSplatWorld> fine_leaf_world(const String &p_path) {
	Ref<GaussianData> data;
	data.instantiate();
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
	LocalVector<Vector3> sh;
	data->set_gaussian_payload(splats, sh, 0u, 0u, false, false);
	GaussianData::SaveSnapshot snapshot;
	if (data->capture_save_snapshot(snapshot) != OK) { return Ref<GaussianSplatWorld>(); }
	gs_hlod::BakeInput input;
	input.gaussians = snapshot.get_gaussians().ptr();
	input.count = snapshot.get_gaussians().size();
	GaussianSplatHlodCell root;
	root.e = 6;
	gs_hlod::BakeParams params;
	params.forced_root = &root;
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
	if (source->save_hlod_paged(p_path) != OK) { return Ref<GaussianSplatWorld>(); }
	Error err = ERR_BUG;
	ResourceFormatLoaderGaussianSplatWorld loader;
	Ref<GaussianSplatWorld> paged = loader.load(p_path, "", &err);
	return err == OK && paged.is_valid() && paged->has_hlod_paged_source() ? paged : Ref<GaussianSplatWorld>();
}

// One project setting at its registered default, restored afterwards.
struct ScopedDefault {
	ProjectSettings *ps = ProjectSettings::get_singleton();
	String key;
	bool had = false;
	Variant previous;
	explicit ScopedDefault(const String &p_key) :
			key(p_key) {
		had = ps->has_setting(key);
		previous = had ? ps->get_setting(key) : Variant();
		ps->set_setting(key, ps->property_get_revert(key));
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

TEST_CASE("[GaussianSplatting][HLOD][World][SceneTree][RequiresGPU] a leaf of sub-pixel splats beside a coarse sibling is drawn, not dropped splat by splat (#1851)") {
	SceneTree *tree = SceneTree::get_singleton();
	TestGaussianSplatting::GsTestPresentTarget target{ VIEW };
	if (!tree || !tree->get_root() || !target.is_valid()) { FAIL("WorldSceneTree GPU harness required: ", target.get_failure()); return; }
	ScopedDefault cut(LOD_CONFIG_HLOD_RUNTIME_ENABLED_PATH);
	ScopedDefault route("rendering/gaussian_splatting/streaming/route_policy");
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

	Ref<GaussianSplatWorld> world = fine_leaf_world(path);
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
	// splats are below the binner's enter threshold (0.3 px minor radius x the opacity-aware sigma).
	const Ref<GaussianSplatHlodRuntimeData> snapshot = state.hlod_snapshot;
	if (snapshot.is_null() || snapshot->nodes.is_empty()) { cleanup(); FAIL("premise: no runtime snapshot"); return; }
	const GaussianSplatHlodRuntimeData::Node &root = snapshot->nodes[0];
	int32_t leaf = -1, coarse = -1;
	for (uint32_t c = root.topology.first_child; c < root.topology.first_child + root.topology.child_count && c < uint32_t(snapshot->nodes.size()); ++c) {
		const GaussianSplatHlodRuntimeData::Node &child = snapshot->nodes[c];
		if (child.topology.is_leaf() && child.bounds_center.x < 32.0f && child.bounds_center.y < 32.0f) { leaf = int32_t(c); }
		if (!child.topology.is_leaf() && child.bounds_center.x > 32.0f) { coarse = int32_t(c); }
	}
	String drawn;
	for (int i = 0; i < state.hlod_cut_telemetry.drawn_ids.size(); ++i) { drawn += itos(state.hlod_cut_telemetry.drawn_ids[i]) + " "; }
	MESSAGE(snapshot->nodes.size(), " nodes; root children ", int64_t(root.topology.child_count), "; fine leaf ", leaf, ", coarse interior ", coarse, "; drawn ", drawn);
	const bool shaped = leaf >= 0 && coarse >= 0 && snapshot->nodes[leaf].topology.payload_count == uint32_t(A_SIDE * A_SIDE);
	CHECK_MESSAGE(shaped, "premise: the root's children are not one leaf of the fine plane beside an interior node of the coarse one");
	const double sigma_px = a_sigma() * pixels_per_metre();
	const double enter_px = sigma_px * std::sqrt(2.0 * std::log(0.9 * 255.0));
	CHECK_MESSAGE(enter_px < 0.25, "premise: the fine splats' minor radius ", enter_px, " px is not clearly below the 0.3 px cull");
	bool leaf_drawn = false;
	for (int i = 0; i < state.hlod_cut_telemetry.drawn_ids.size(); ++i) { leaf_drawn = leaf_drawn || state.hlod_cut_telemetry.drawn_ids[i] == leaf; }

	// The coarse plane lights the right edge of the view (x from 33 m), so the view draws at all.
	const int b_from = int(std::ceil(0.5 * VIEW.x + (33.0 - A_CENTRE) * pixels_per_metre())) + 1;
	const int64_t b_lit = lit_in(pixels, b_from, VIEW.x, 16, 48);
	CHECK_MESSAGE(b_lit == int64_t(VIEW.x - b_from) * 32, "control: the coarse plane lights ", b_lit, " of ", int64_t(VIEW.x - b_from) * 32, " pixels");
	// The fine plane covers about 19 x 19 pixels around the centre; its inner 12 x 12 must be lit, whichever level draws it.
	const int64_t a_lit = lit_in(pixels, 26, 38, 26, 38);
	MESSAGE("fine leaf drawn: ", leaf_drawn, ", its inner pixels lit: ", a_lit, " of 144, coarse plane lit: ", b_lit, ", ", int64_t(state.hlod_selected_nodes), " nodes, ", int64_t(state.hlod_selected_splats), " splats");
	CHECK_MESSAGE(a_lit == 144, "the fine plane's area is black in ", 144 - a_lit, " of 144 pixels", leaf_drawn ? " although its leaf is drawn" : "");
	// The leaf itself must draw the plane: a cut that draws the parent instead hides the defect, it does not fix it.
	CHECK_MESSAGE(leaf_drawn, "the fine leaf is not in the drawn set: the plane is drawn by another level");

	// Brightness. Lit is not enough: a renderer that keeps the sub-pixel splats but dilates them at full alpha paints the plane
	// several times too bright (the opposite error). The target is the true picture, 1.0 x the true coverage; the allowance
	// is what this renderer gets wrong anyway on splats of an ordinary size: C's deviation from its own true coverage (8 x 8
	// samples per pixel, no dilation, no alpha floor) in the same frame, plus the 8-bit rounding of A's own mean.
	//  - A's splats do not overlap (0.3 px apart, sigma 0.06 px), so its true area-averaged coverage is their summed area over
	//    the spacing: 2 pi sigma^2 alpha / s^2 = 0.226 (the overlap terms are below 0.3 %).
	//  - Dropping the splats gives 0; dilating them at full alpha covers the plane (about 1.0, 4.4 x).
	//  - Dilating with the energy kept (alpha x the area ratio) is predicted at about 0.6 x: each faint dilated footprint (peak
	//    alpha 0.0107) loses its rim under the raster's 1/255 alpha floor, only the central 1 - 1/(255 x 0.0107) = 0.63 of
	//    its mass is shaded. That is an error of the picture, not a tolerance, so this check fails it.
	// Channels are decoded with the target's transfer, read from the coarse plane's minor channel (0.077 at full coverage:
	// 20 as linear codes, 79 as sRGB codes).
	const double coverage_true = 2.0 * Math::PI * sigma_px * sigma_px * 0.9 / (0.3 * 0.3);
	const double dc_major = 0.5 + 0.28209479177387814 * 1.5, dc_minor = 0.5 - 0.28209479177387814 * 1.5;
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
				" at full coverage (", srgb ? "sRGB" : "linear", " target)");
		// C: inner block 4.5 px (3 sigma) inside its left, right and lower edges; its upper edge is outside the view. Rows are
		// counted from the top; a target read bottom-up shows C in the mirrored rows instead.
		const int cx0 = int(std::ceil(0.5 * VIEW.x + (C_X0 - A_CENTRE) * pixels_per_metre() + 3.0 * C_SIGMA_PX));
		const int cx1 = int(std::floor(0.5 * VIEW.x + (C_X0 + c_spacing() * (C_COLS - 1) - A_CENTRE) * pixels_per_metre() - 3.0 * C_SIGMA_PX));
		const int cy1 = int(std::floor(0.5 * VIEW.y - (C_Y0 - A_CENTRE) * pixels_per_metre() - 3.0 * C_SIGMA_PX));
		const bool flipped = mean_channel(2, cx0, cx1, VIEW.y - cy1, VIEW.y, raw) > mean_channel(2, cx0, cx1, 0, cy1, raw);
		const int ry0 = flipped ? VIEW.y - cy1 : 0, ry1 = flipped ? VIEW.y : cy1;
		const double c_true = c_reference_coverage(cx0, cx1, 0, cy1, false);
		const double c_cov = mean_channel(2, cx0, cx1, ry0, ry1, decode) / dc_major;
		const double c_dev = std::abs(c_cov / c_true - 1.0) + rounding(mean_channel(2, cx0, cx1, ry0, ry1, raw));
		MESSAGE("yardstick C: coverage ", c_cov, " against the true ", c_true, " over ", (cx1 - cx0) * (ry1 - ry0), " px (", c_cov / c_true, " x)",
				flipped ? ", rows read bottom-up" : "");
		CHECK_MESSAGE((cx1 - cx0 >= 8 && cy1 >= 4), "premise: the yardstick block is ", cx1 - cx0, " x ", cy1, " px");
		CHECK_MESSAGE(c_dev < 0.2, "control: splats of an ordinary size deviate by ", c_dev, " from their true picture");
		const double a_code = mean_channel(1, 26, 38, 26, 38, raw);
		const double coverage = mean_channel(1, 26, 38, 26, 38, decode) / dc_major;
		const double allowed = c_dev + rounding(a_code);
		MESSAGE("fine plane coverage ", coverage, " against the true ", coverage_true, " (", coverage / coverage_true, " x), allowed +/- ", allowed,
				", ", srgb ? "sRGB" : "linear", " target");
		CHECK_MESSAGE(std::abs(coverage / coverage_true - 1.0) <= allowed, "the fine plane's picture is off by ", coverage / coverage_true - 1.0,
				" (allowed ", allowed, ", what splats of an ordinary size show)");
	}
	cleanup();
}

} // namespace TestHlodSubpixelLeaf
