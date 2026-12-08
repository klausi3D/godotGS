#pragma once

#include "test_macros.h"

#include "gs_test_route_render.h"

#include "../core/gaussian_data.h"
#include "../core/gaussian_splat_manager.h"
#include "../renderer/gaussian_splat_renderer.h"

#include "core/error/error_macros.h"
#include "core/math/math_funcs.h"
#include "core/math/projection.h"
#include "core/math/transform_3d.h"
#include "core/string/ustring.h"
#include "servers/rendering/rendering_device.h"
#include "servers/rendering_server.h"

namespace TestGaussianSplatting {

static Ref<GaussianData> build_debug_gaussians() {
	LocalVector<Gaussian> gaussians;
	gaussians.resize(4);

	for (uint32_t i = 0; i < gaussians.size(); i++) {
		Gaussian &g = gaussians[i];
		g = Gaussian{};
		const float offset = static_cast<float>(i) * 0.35f;
		g.position = Vector3(offset - 0.5f, 0.0f, -3.0f - offset);
		g.scale = Vector3(0.15f, 0.15f, 0.15f);
		g.opacity = 0.85f;
		g.rotation = Quaternion();
		g.normal = Vector3(0.0f, 0.0f, 1.0f);
		g.area = g.scale.x * g.scale.y;
		g.sh_dc = Color(0.4f + 0.1f * i, 0.5f, 0.6f, g.opacity);
		g.brush_axes = Vector2(1.0f, 0.0f);
		g.stroke_age = 0.0f;
		g.painterly_meta = gaussian_pack_painterly_meta(0);
	}

	Ref<GaussianData> data;
	data.instantiate();
	data->set_gaussians(gaussians);
	return data;
}

static uint8_t float_to_u8(float p_value) {
	float clamped = CLAMP(p_value, 0.0f, 1.0f);
	return static_cast<uint8_t>(CLAMP(Math::round(clamped * 255.0f), 0.0f, 255.0f));
}

static bool compare_debug_projection(const Vector<uint8_t> &p_pixels, int p_width, int p_height,
		int p_tolerance, int &r_max_diff, int &r_bad_pixels) {
	struct CompareStats {
		int max_diff = 0;
		int bad_pixels = 0;
	};

	const int pixel_stride = 4;
	const int expected_size = p_width * p_height * pixel_stride;
	ERR_FAIL_COND_V(p_pixels.size() < expected_size, false);

	auto evaluate = [&](bool p_flip_y) {
		CompareStats stats;
		for (int y = 0; y < p_height; y++) {
			const float norm_y = (static_cast<float>(y) + 0.5f) / static_cast<float>(p_height);
			const float ny = p_flip_y ? (1.0f - norm_y) : norm_y;
			for (int x = 0; x < p_width; x++) {
				const float nx = (static_cast<float>(x) + 0.5f) / static_cast<float>(p_width);
				const uint8_t expected_r = float_to_u8(nx);
				const uint8_t expected_g = float_to_u8(ny);
				const uint8_t expected_b = float_to_u8(0.25f + 0.5f * ny);

				const int idx = (y * p_width + x) * pixel_stride;
				const uint8_t actual_r = p_pixels[idx + 0];
				const uint8_t actual_g = p_pixels[idx + 1];
				const uint8_t actual_b = p_pixels[idx + 2];
				const uint8_t actual_a = p_pixels[idx + 3];

				const int diff_r = Math::abs(int(actual_r) - int(expected_r));
				const int diff_g = Math::abs(int(actual_g) - int(expected_g));
				const int diff_b = Math::abs(int(actual_b) - int(expected_b));
				const int diff_a = Math::abs(int(actual_a) - 255);
				stats.max_diff = MAX(stats.max_diff, MAX(MAX(diff_r, diff_g), MAX(diff_b, diff_a)));

				if (diff_r > p_tolerance || diff_g > p_tolerance || diff_b > p_tolerance || diff_a > p_tolerance) {
					stats.bad_pixels++;
				}
			}
		}
		return stats;
	};

	CompareStats normal = evaluate(false);
	CompareStats flipped = evaluate(true);
	if (flipped.bad_pixels < normal.bad_pixels) {
		r_max_diff = flipped.max_diff;
		r_bad_pixels = flipped.bad_pixels;
	} else {
		r_max_diff = normal.max_diff;
		r_bad_pixels = normal.bad_pixels;
	}

	return r_bad_pixels == 0;
}

TEST_CASE("[GaussianSplatting][RoutePipeline][SceneTree][RequiresGPU] Debug projection output matches golden gradient") {
	// PR-11a-3a: drew a bare renderer through path (b) (deleted by PR-11a-3) and never ran ("Rendering server
	// unavailable"). The same payload and view draw through the one route now (case C2b, gs_test_route_render.h) and the
	// presented target is compared with the same golden gradient and tolerance. The painterly setter is gone: painterly is
	// refused renderer-wide (PR-11b, OD-4a).
	const Vector2i resolution(64, 64);
	Projection projection;
	projection.set_perspective(60.0f, 1.0f, 0.1f, 50.0f);
	GsTestRouteRender route(GsRouteCase::C2B_WORLD, build_debug_gaussians(), Size2i(resolution), Transform3D(), projection,
			"debug projection");
	if (!route.is_valid()) {
		FAIL(route.get_failure());
		return;
	}
	Ref<GaussianSplatRenderer> renderer = route.get_renderer();
	renderer->set_debug_show_projection_issues(true);
	renderer->set_debug_show_tile_grid(false);
	renderer->set_debug_show_overflow_tiles(false);
	renderer->set_debug_show_density_heatmap(false);
	if (!route.warm_up()) {
		FAIL(route.get_failure());
		return;
	}
	route.render_frame();
	CHECK_MESSAGE(route.route_drew(), "the route must draw the debug frame");

	const Vector<uint8_t> pixel_data = route.get_target().read_pixels();
	const bool pixel_size_ok = (pixel_data.size() == resolution.x * resolution.y * 4);
	CHECK(pixel_size_ok);
	if (!pixel_size_ok) {
		return;
	}
	int max_diff = 0;
	int bad_pixels = 0;
	const int tolerance = 2;
	const bool matched = compare_debug_projection(pixel_data, resolution.x, resolution.y, tolerance, max_diff, bad_pixels);
	if (!matched) {
		String message = "Debug projection mismatch: bad_pixels=" + itos(bad_pixels) +
				" max_diff=" + itos(max_diff) + " tolerance=" + itos(tolerance);
		CHECK_MESSAGE(false, message);
	}
	route.check_no_path_b();
}

} // namespace TestGaussianSplatting
