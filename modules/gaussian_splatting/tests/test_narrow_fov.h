/**************************************************************************/
/*  test_narrow_fov.h                                                     */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/

#pragma once

#include "gs_test_route_render.h"

#include <cstring>

namespace TestGaussianNarrowFov {

using namespace TestGaussianSplatting;

struct Footprint {
	int area = 0;
	Vector2 center;
};

static Ref<::GaussianData> payload(bool p_large = false) {
	LocalVector<Gaussian> splats;
	splats.resize(1);
	splats[0].position = p_large ? Vector3() : Vector3(0.35f, 0.0f, 0.0f);
	splats[0].scale = p_large ? Vector3(1, 1, 1) : Vector3(0.2f, 0.2f, 0.0001f);
	splats[0].rotation = Quaternion();
	splats[0].opacity = 1.0f;
	splats[0].sh_dc = Color(1, 1, 1, 1);
	Ref<::GaussianData> data;
	data.instantiate();
	LocalVector<Vector3> sh;
	data->set_gaussian_payload(splats, sh, 0u, 0u, false, false);
	return data;
}

static Projection projection(float p_fov, const Size2i &p_size, bool p_off_axis = false, float p_far = 1000.0f) {
	Projection result;
	const float aspect = float(p_size.x) / p_size.y;
	if (p_off_axis) {
		const float half_y = 0.05f * Math::tan(Math::deg_to_rad(p_fov) * 0.5f);
		const float half_x = half_y * aspect;
		// A fixed P[2][0]=0.2 shifts the principal point by -0.1*width
		// at both 60 degrees and the narrow angle; the focal is unchanged.
		result.set_frustum(-0.8f * half_x, 1.2f * half_x, -half_y, half_y, 0.05f, p_far);
	} else {
		result.set_perspective(p_fov, aspect, 0.05f, p_far);
	}
	return result;
}

static bool read_footprint(const GsTestPresentTarget &p_target, Footprint &r_footprint) {
	const Vector<uint8_t> pixels = p_target.read_pixels();
	const Size2i size = p_target.get_size();
	if (pixels.size() != int64_t(size.x) * size.y * 4) {
		FAIL_CHECK("#1745: no complete presented image");
		return false;
	}
	r_footprint = Footprint();
	for (int y = 0; y < size.y; ++y) {
		for (int x = 0; x < size.x; ++x) {
			const int index = (y * size.x + x) * 4;
			if (MAX(pixels[index], MAX(pixels[index + 1], pixels[index + 2])) >= 8) {
				++r_footprint.area;
				r_footprint.center += Vector2(x + 0.5f, y + 0.5f);
			}
		}
	}
	if (r_footprint.area == 0) {
		FAIL_CHECK("#1745: blank image (no pixel reaches 8/255)");
		return false;
	}
	r_footprint.center /= r_footprint.area;
	return true;
}

static bool draw(GsTestRouteRender &p_route, const Projection &p_projection, float p_distance, Footprint &r_footprint) {
	p_route.get_scene_data()->cam_projection = p_projection;
	p_route.set_camera(Transform3D(Basis(), Vector3(0, 0, p_distance)));
	if (!p_route.get_target().clear_to_black()) {
		FAIL_CHECK("#1745: could not clear the target before the next projection");
		return false;
	}
	p_route.render_frame();
	CHECK(p_route.route_drew());
	p_route.check_no_path_b();
	return read_footprint(p_route.get_target(), r_footprint);
}

static void sweep(GsRouteCase p_route_case) {
	for (int configuration = 0; configuration < 3; ++configuration) {
		const Size2i size = configuration == 1 ? Size2i(360, 640) : Size2i(128, 128);
		const bool off_axis = configuration == 2;
		const Projection reference_projection = projection(60.0f, size, off_axis);
		GsTestRouteRender route(p_route_case, payload(), size, Transform3D(Basis(), Vector3(0, 0, 4)),
				reference_projection, "#1745 narrow perspective");
		route.use_real_frames();
		if (!route.warm_up()) { FAIL(route.get_failure()); return; }
		Footprint reference;
		if (!draw(route, reference_projection, 4.0f, reference)) { return; }

		// screen_x = width/2 + fx*x/d - P[2][0]*width/2;
		// sigma_px = fy*0.2/d, fy = height/(2*tan(fov/2)).
		// At 128 square, 60 degrees and d=4, sigma=5.543px (plus the
		// existing low-pass). A flat z scale makes J_col2's variance <1e-8
		// of the xy variance. Moving d by f/f60 preserves area AND position.
		const float focal60 = reference_projection.columns[1][1] * size.y * 0.5f;
		const Vector2 expected(size.x * 0.5f + focal60 * 0.35f / 4.0f -
				reference_projection.columns[2][0] * size.x * 0.5f, size.y * 0.5f);
		CHECK(reference.center.distance_to(expected) <= 1.0f);
		CHECK(reference.area > 32);
		CHECK(reference.area < size.x * size.y / 4);

		const float angles[] = { 28.5f, 27.5f, 20.0f, 10.0f, 5.0f, 1.0f };
		for (float angle : angles) {
			if (configuration == 1 && angle != 20.0f) { continue; }
			if (configuration == 2 && angle != 10.0f) { continue; }
			// Portrait at vertical 47deg: fx=fy=640/(2*tan(23.5deg))
			// =735.950px, above the old horizontal limit 2*360=720px.
			const float fov = configuration == 1 ? 47.0f : angle;
			INFO("route=", int(p_route_case), " configuration=", configuration, " fov=", fov);
			const Projection narrow = projection(fov, size, off_axis);
			const float distance = 4.0f * narrow.columns[1][1] / reference_projection.columns[1][1];
			Footprint actual;
			if (!draw(route, narrow, distance, actual)) { return; }
			// One pixel of contour displacement allows at most the annulus
			// pi*((r+1)^2-r^2) = 2*pi*r+pi changed pixels. The same 1px
			// sampling allowance bounds centroid displacement; a blank or a
			// misplaced/scaled splat cannot pass these reference comparisons.
			const float radius = Math::sqrt(float(reference.area) / Math::PI);
			const int area_tolerance = int(Math::ceil(2.0f * Math::PI * radius + Math::PI));
			CHECK(Math::abs(actual.area - reference.area) <= area_tolerance);
			CHECK(actual.center.distance_to(reference.center) <= 1.0f);
			CHECK(actual.center.distance_to(expected) <= 1.0f);
		}
	}
}

// TileRenderer (60s) and NodeSceneTree (300s), not WorldSceneTree. Each sweep
// reuses three scenes: 11 measured pictures and three readiness pumps. No new
// timeout or manifest minimum is needed; the static corpus checker derives
// matched case counts from TEST_CASE names and the existing batch filters.
TEST_CASE("[GaussianSplatting][TileRenderer][SceneTree][RequiresGPU] Narrow FOV preserves the world footprint (#1745)") {
	sweep(GsRouteCase::C2B_WORLD);
}

TEST_CASE("[GaussianSplatting][Node][SceneTree][RequiresGPU] Narrow FOV preserves the node footprint (#1745)") {
	sweep(GsRouteCase::C1_NODE);
}

TEST_CASE("[GaussianSplatting][TileRenderer][SceneTree][RequiresGPU] Narrow FOV inside a large splat stays finite (#1745)") {
	const Size2i size(128, 128);
	GsTestRouteRender route(GsRouteCase::C2B_WORLD, payload(true), size,
			Transform3D(Basis(), Vector3(0, 0, 0.25f)), projection(20.0f, size, false, 4.0f), "#1745 inside a splat");
	route.use_real_frames();
	if (!route.warm_up()) { FAIL(route.get_failure()); return; }
	Footprint image;
	if (!draw(route, projection(20.0f, size, false, 4.0f), 0.25f, image)) { return; }
	// The camera lies inside sigma=1. The radius-aware floor is .5, so
	// sigma_px = (128/(2*tan(10deg)))/.5 = 725.924px, lambda=526966.
	// It is finite before the existing eigen cap (sigma<=100px), radius and
	// tile-grid clamps. linear_depth=(.25-.05)/(4-.05)=.050633 > .03,
	// so the existing lens fade does not suppress this safety fixture.
	CHECK(image.area > size.x * size.y / 2);
	CHECK(image.center.distance_to(Vector2(64, 64)) <= 1.0f);
	const Ref<TileRenderer> tiles = route.get_renderer()->get_tile_renderer();
	if (tiles.is_null()) { FAIL("#1745: no tile renderer"); return; }
	RenderingDevice *rd = RenderingDevice::get_singleton();
	const RID depth_texture = tiles->get_depth_texture();
	if (!rd || !depth_texture.is_valid()) { FAIL("#1745: no depth output"); return; }
	// This route rasterizes to RGBA8, so inspect the actual EMIT payload
	// before UNORM conversion can hide a non-finite conic/colour. The one
	// rendered Gaussian occupies slot 0 (tile_projection_common.glsl).
	uint32_t stride = 0;
	const RID projection_buffer = tiles->_test_projection_buffer(stride);
	if (!projection_buffer.is_valid() || (stride != TileProjectionLayout::STRIDE_FULL && stride != TileProjectionLayout::STRIDE_PACKED)) {
		FAIL("#1745: no projection buffer with a known layout"); return;
	}
	const Vector<uint8_t> projected = rd->buffer_get_data(projection_buffer, 0, stride);
	if (projected.size() != int(stride)) { FAIL("#1745: incomplete projected Gaussian"); return; }
	uint32_t words[10] = {};
	memcpy(words, projected.ptr(), stride);
	auto scalar = [&](uint32_t p_word) {
		float value;
		memcpy(&value, &words[p_word], sizeof(value));
		return value;
	};
	const bool packed = stride == TileProjectionLayout::STRIDE_PACKED;
	const float conic_y = packed ? Math::half_to_float(uint16_t(words[5])) : scalar(5);
	for (float value : { scalar(0), scalar(1), scalar(3), scalar(4), conic_y, scalar(packed ? 8 : 9) }) {
		CHECK(Math::is_finite(value));
	}
	CHECK(scalar(3) > 0.0f);
	CHECK(scalar(4) > 0.0f);
	CHECK(scalar(3) * scalar(4) - conic_y * conic_y > 0.0f);
	// R11G11B10F colour exponents: 5 bits above 6/6/5 mantissa bits.
	CHECK(((words[2] >> 6u) & 31u) != 31u);
	CHECK(((words[2] >> 17u) & 31u) != 31u);
	CHECK(((words[2] >> 27u) & 31u) != 31u);
	const Vector<uint8_t> depth = rd->texture_get_data(depth_texture, 0);
	if (depth.size() != size.x * size.y * int(sizeof(float))) { FAIL("#1745: incomplete R32F depth output"); return; }
	int bad_depths = 0; // One check for the picture: 65536 single checks cost seconds of the batch's time limit.
	for (int i = 0; i < size.x * size.y; ++i) {
		float value;
		memcpy(&value, depth.ptr() + i * sizeof(float), sizeof(float));
		bad_depths += !(value >= 0.0f && value <= 1.0f); // NaN and infinity fail the range as well.
		if (i == 64 * size.x + 64) {
			// The Jacobian floor must not replace the real depth .25 by .5.
			// 1e-5 covers float32 near/far extraction and normalization.
			CHECK(Math::abs(value - (0.25f - 0.05f) / (4.0f - 0.05f)) < 1e-5f);
		}
	}
	CHECK(bad_depths == 0);
	// Read the actual SSBO: get_overflow_stats() schedules an async sample
	// and may return an old zero, which would not prove this frame was safe.
	const RID overflow_buffer = tiles->_test_debug_stats().overflow_statistics_buffer;
	if (!overflow_buffer.is_valid()) { FAIL("#1745: no overflow statistics buffer"); return; }
	const Vector<uint8_t> stats = rd->buffer_get_data(overflow_buffer, 0, sizeof(TileRenderer::OverflowStatsSnapshot));
	if (stats.size() != int(sizeof(TileRenderer::OverflowStatsSnapshot))) { FAIL("#1745: incomplete overflow statistics"); return; }
	TileRenderer::OverflowStatsSnapshot overflow;
	memcpy(&overflow, stats.ptr(), sizeof(overflow));
	CHECK(overflow.overflow_splats_aggregated > 0u);
	CHECK(overflow.overflow_drop_signal == 0u);
	CHECK(overflow.overflow_splats_clamped == 0u);
	CHECK(overflow.overflow_tile_count == 0u);
}

} // namespace TestGaussianNarrowFov
