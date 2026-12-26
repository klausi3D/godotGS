/**************************************************************************/
/*  test_gaussian_data.h                                                 */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/

#pragma once

#include "../core/gaussian_data.h"
#include "../core/gaussian_dc_display.h"
#include "../core/gaussian_splat_world.h"
#include "../io/gaussian_splat_world_io.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/math/math_defs.h"
#include "core/math/random_number_generator.h"
#include "core/os/os.h"
#include "tests/test_macros.h"
#include <cstring>
#include <limits>
#include <new>

namespace TestGaussianSplatting {

static Gaussian _make_test_gaussian(const Vector3 &p_position, const Color &p_color = Color(1, 1, 1, 1)) {
	Gaussian g;
	g.position = p_position;
	g.scale = Vector3(1.0f, 1.0f, 1.0f);
	g.rotation = Quaternion();
	g.opacity = 1.0f;
	g.sh_dc = p_color;
	g.normal = Vector3(0, 1, 0);
	g.area = static_cast<float>(Math::PI);
	g.brush_axes = Vector2(1.0f, 1.0f);
	g.stroke_age = 0.0f;
	return g;
}

static String _make_gaussian_data_fixture_path(const String &p_prefix, const String &p_suffix = ".ply") {
	const uint64_t ticks = OS::get_singleton() ? OS::get_singleton()->get_ticks_usec() : 0;
	const String base_temp = OS::get_singleton() ? OS::get_singleton()->get_temp_path() : ".";
	return base_temp.path_join("godotgs_gaussian_data_" + p_prefix + "_" + itos(ticks) + p_suffix);
}

TEST_CASE("[GaussianSplatting] GaussianData basic operations") {
	SUBCASE("Create and resize GaussianData") {
		Ref<::GaussianData> data;
		data.instantiate();
		
		CHECK(data.is_valid());
		CHECK(data->get_count() == 0);
		
		// Create test splats
		LocalVector<Gaussian> splats;
		splats.resize(100);
		
		RandomNumberGenerator rng;
		rng.set_seed(42);

		for (int i = 0; i < 100; i++) {
			Gaussian &g = splats[i];
			g.position = Vector3(
				rng.randf_range(-10.0f, 10.0f),
				rng.randf_range(-10.0f, 10.0f),
				rng.randf_range(-10.0f, 10.0f)
			);
			g.scale = Vector3(0.5f, 0.5f, 0.5f);
			g.rotation = Quaternion();
			g.opacity = 1.0f;
			g.sh_dc = Color(1, 0, 0, 1);
			g.normal = Vector3(0, 1, 0);
			g.area = 0.785f; // PI * 0.5^2
		}
		
		data->set_gaussians(splats);
		CHECK(data->get_count() == 100);
	}
	
	SUBCASE("GaussianData AABB calculation") {
		Ref<::GaussianData> data;
		data.instantiate();
		
		LocalVector<Gaussian> splats;
		splats.resize(3);
		
		// Create splats at known positions
		splats[0].position = Vector3(-5, -5, -5);
		splats[0].scale = Vector3(1, 1, 1);
		
		splats[1].position = Vector3(5, 5, 5);
		splats[1].scale = Vector3(1, 1, 1);
		
		splats[2].position = Vector3(0, 0, 0);
		splats[2].scale = Vector3(1, 1, 1);
		
		for (int i = 0; i < 3; i++) {
			splats[i].rotation = Quaternion();
			splats[i].opacity = 1.0f;
			splats[i].sh_dc = Color(1, 1, 1, 1);
			splats[i].normal = Vector3(0, 1, 0);
			splats[i].area = static_cast<float>(Math::PI);
		}
		
		data->set_gaussians(splats);
		
		AABB aabb = data->compute_aabb();
		// Account for scale * 3.0f extent in bounds (Gaussian 3-sigma extent)
		// Positions: (-5,-5,-5) to (5,5,5), scale (1,1,1) * 3 = extent of 3
		// So min = (-5-3) = -8, max = (5+3) = 8, size = 16
		CHECK(aabb.position.is_equal_approx(Vector3(-8, -8, -8)));
		CHECK(aabb.size.is_equal_approx(Vector3(16, 16, 16)));
	}
	
	SUBCASE("GaussianData empty state") {
		Ref<::GaussianData> data;
		data.instantiate();
		
		LocalVector<Gaussian> empty_splats;
		data->set_gaussians(empty_splats);
		
		CHECK(data->get_count() == 0);
		AABB aabb = data->compute_aabb();
		CHECK(aabb == AABB()); // Should be empty AABB
	}
	
	SUBCASE("GaussianData single splat") {
		Ref<::GaussianData> data;
		data.instantiate();
		
		LocalVector<Gaussian> single_splat;
		single_splat.resize(1);
		
		single_splat[0].position = Vector3(10, 20, 30);
		single_splat[0].scale = Vector3(2, 2, 2);
		single_splat[0].rotation = Quaternion();
		single_splat[0].opacity = 0.5f;
		single_splat[0].sh_dc = Color(0, 1, 0, 0.5f);
		single_splat[0].normal = Vector3(0, 0, 1);
		single_splat[0].area = 4 * static_cast<float>(Math::PI);
		
		data->set_gaussians(single_splat);
		
		CHECK(data->get_count() == 1);
		const Gaussian *g = data->get_gaussians();
		CHECK(g != nullptr);
		CHECK(g[0].position.is_equal_approx(Vector3(10, 20, 30)));
		CHECK(Math::is_equal_approx(g[0].opacity, 0.5f));
	}

	SUBCASE("GaussianData runtime range edits and 2D mode toggle") {
		Ref<::GaussianData> data;
		data.instantiate();

		LocalVector<Gaussian> splats;
		splats.resize(3);
		splats[0] = _make_test_gaussian(Vector3(0, 0, 0), Color(1, 0, 0, 1));
		splats[1] = _make_test_gaussian(Vector3(1, 0, 0), Color(0, 1, 0, 1));
		splats[2] = _make_test_gaussian(Vector3(2, 0, 0), Color(0, 0, 1, 1));
		data->set_gaussians(splats);

		CHECK_FALSE(data->get_2d_mode());
		data->set_2d_mode(true);
		CHECK(data->get_2d_mode());
		data->set_2d_mode(false);
		CHECK_FALSE(data->get_2d_mode());

		const Color range_color = Color(0.2f, 0.4f, 0.6f, 1.0f);
		data->apply_color_range(1, 2, range_color);
		CHECK(data->has_modifications());
		data->commit_runtime_changes();
		CHECK_FALSE(data->has_modifications());

		const Gaussian *after_color_apply = data->get_gaussians();
		CHECK(after_color_apply != nullptr);
		CHECK(after_color_apply[0].sh_dc.is_equal_approx(Color(1, 0, 0, 1)));
		// The colour that is passed is the visible one (adr-splat-colour-encoding.md, review rounds 3 to 5).
		for (int i = 1; i < 3; ++i) {
			CHECK(gaussian_dc_to_display(after_color_apply[i].sh_dc, gaussian_get_dc_encoding(after_color_apply[i].render_meta)).is_equal_approx(range_color));
		}

		const Color unchanged_color = after_color_apply[0].sh_dc;
		data->mark_range_dirty(0, 1);
		CHECK(data->has_modifications());
		data->commit_runtime_changes();
		CHECK_FALSE(data->has_modifications());

		const Gaussian *after_mark_dirty = data->get_gaussians();
		CHECK(after_mark_dirty != nullptr);
		CHECK(after_mark_dirty[0].sh_dc.is_equal_approx(unchanged_color));
	}
}

// The splats of p_data after a world with them was written into a file and read again.
static Ref<::GaussianData> _saved_and_read(const Ref<::GaussianData> &p_data) {
	const String path = _make_gaussian_data_fixture_path("colours", ".gsplatworld");
	Ref<GaussianSplatWorld> world;
	world.instantiate();
	world->set_gaussian_data(p_data);
	Ref<GaussianSplatWorld> read;
	if (world->save_to_file(path) == OK) {
		read = ResourceFormatLoaderGaussianSplatWorld().load_resident(path);
	}
	DirAccess::remove_absolute(path);
	const Ref<::GaussianData> data = read.is_valid() ? read->get_gaussian_data() : Ref<::GaussianData>();
	return data.is_valid() && data->get_count() == p_data->get_count() ? data : Ref<::GaussianData>();
}

// Four splats 1 m apart with different colours, all with the same encoding.
static Ref<::GaussianData> _coloured_splats(GaussianDCEncoding p_encoding) {
	LocalVector<Gaussian> splats;
	for (int i = 0; i < 4; ++i) {
		Gaussian g = _make_test_gaussian(Vector3(float(i), 0, 0), gaussian_display_to_dc(Color(0.13f + 0.2f * i, 0.71f - 0.1f * i, 0.37f, 1.0f), p_encoding));
		g.render_meta = gaussian_set_dc_encoding(g.render_meta, p_encoding);
		g.opacity = 0.31f + 0.1f * i;
		splats.push_back(g);
	}
	Ref<::GaussianData> data;
	data.instantiate();
	data->set_gaussians(splats);
	return data;
}

// What the shader shows, with its two formulas written out (gs_sh_binning.glsl).
static Color _shader_colour(const Gaussian &p_gaussian) {
	const bool linear = (p_gaussian.render_meta & 1u) != 0u;
	const auto shown = [linear](float p_dc) { return float(linear ? p_dc + 0.5 : 1.5 / (1.0 + std::exp(-double(p_dc))) - 0.25); };
	return Color(shown(p_gaussian.sh_dc.r), shown(p_gaussian.sh_dc.g), shown(p_gaussian.sh_dc.b), p_gaussian.sh_dc.a);
}

static bool _near_colour(const Color &p_a, const Color &p_b, float p_tolerance = 1.0e-5f) {
	return std::abs(p_a.r - p_b.r) <= p_tolerance && std::abs(p_a.g - p_b.g) <= p_tolerance && std::abs(p_a.b - p_b.b) <= p_tolerance;
}

TEST_CASE("[GaussianSplatting] runtime colours: the colour that is passed is the one that is shown, with both encodings, also after saving") {
	const Color colours[] = { Color(0, 0, 0), Color(1, 1, 1), Color(0.8f, 0.25f, 0.05f) };
	for (const GaussianDCEncoding encoding : { GAUSSIAN_DC_ENCODING_LINEAR_RGB, GAUSSIAN_DC_ENCODING_LEGACY_BIAS }) {
		for (const Color &colour : colours) {
			enum { SET, RANGE, BRUSH, WAYS };
			for (int way = 0; way < WAYS; ++way) {
				const String what = vformat("encoding %d, colour %s, way %d", int(encoding), String(colour), way);
				const Ref<::GaussianData> data = _coloured_splats(encoding);
				const Color neighbour = _shader_colour(data->get_gaussian(1));
				if (way == SET) {
					data->set_runtime_color(0, colour);
				} else if (way == RANGE) {
					data->apply_color_range(0, 1, colour);
				} else {
					data->apply_brush_stroke(Vector3(), 2.0f, colour, 1.0f, 1.0f); // Whole at splat 0, half at splat 1.
				}
				data->commit_runtime_changes();
				const Ref<::GaussianData> read = _saved_and_read(data);
				if (read.is_null()) { FAIL(what, ": the world was not saved and read"); return; }
				CHECK_MESSAGE(_near_colour(_shader_colour(read->get_gaussian(0)), colour), what, ": ", String(_shader_colour(read->get_gaussian(0))));
				CHECK_MESSAGE(gaussian_get_dc_encoding(read->get_gaussian(0).render_meta) == encoding, what);
				CHECK_MESSAGE(_near_colour(_shader_colour(read->get_gaussian(1)), way == BRUSH ? neighbour.lerp(colour, 0.5f) : neighbour), what,
						": ", String(_shader_colour(read->get_gaussian(1))));
			}
		}
	}
}

TEST_CASE("[GaussianSplatting] runtime colours: undoing a brush stroke gives back the same bits, and an earlier edit") {
	const auto same = [](const Gaussian &p_a, const Gaussian &p_b) {
		return memcmp(&p_a.sh_dc, &p_b.sh_dc, sizeof(Color)) == 0 && memcmp(&p_a.opacity, &p_b.opacity, sizeof(float)) == 0;
	};
	for (const GaussianDCEncoding encoding : { GAUSSIAN_DC_ENCODING_LINEAR_RGB, GAUSSIAN_DC_ENCODING_LEGACY_BIAS }) {
		CAPTURE(int(encoding));
		const Ref<::GaussianData> before = _coloured_splats(encoding), data = _coloured_splats(encoding);
		const Color paint(0.9f, 0.1f, 0.6f);
		Dictionary state = data->capture_brush_affected_state(Vector3(), 10.0f);
		data->apply_brush_stroke(Vector3(), 10.0f, paint, 0.7f, 1.0f);
		CHECK(data->has_modifications());
		data->restore_brush_stroke(state);
		CHECK_FALSE(data->has_modifications()); // As if it had never been: such a world can be saved as a package again.
		data->commit_runtime_changes();
		Ref<::GaussianData> read = _saved_and_read(data);
		if (read.is_null()) { FAIL("the world was not saved and read"); return; }
		for (int i = 0; i < 4; ++i) { CHECK_MESSAGE(same(read->get_gaussian(i), before->get_gaussian(i)), "splat ", i); }

		// Splat 1 had a colour of its own that is not committed yet, and splat 2 an opacity: exactly those come back.
		const Color earlier(0.2f, 0.4f, 0.6f);
		const auto edit_before = [&](const Ref<::GaussianData> &p_data) {
			p_data->set_runtime_color(1, earlier);
			p_data->set_runtime_opacity(2, 0.77f);
		};
		edit_before(data);
		state = data->capture_brush_affected_state(Vector3(), 10.0f);
		data->apply_brush_stroke(Vector3(), 10.0f, paint, 0.7f, 1.0f);
		data->restore_brush_stroke(state);
		CHECK(data->has_modifications());
		data->commit_runtime_changes();
		const Ref<::GaussianData> expected = _coloured_splats(encoding);
		edit_before(expected);
		expected->commit_runtime_changes();
		for (int i = 0; i < 4; ++i) { CHECK_MESSAGE(same(data->get_gaussian(i), expected->get_gaussian(i)), "splat ", i); }
		CHECK(_near_colour(_shader_colour(data->get_gaussian(1)), earlier));

		// A stroke that was committed before it is undone: the colours from before it, up to rounding.
		state = data->capture_brush_affected_state(Vector3(), 10.0f);
		data->apply_brush_stroke(Vector3(), 10.0f, paint, 0.7f, 1.0f);
		data->commit_runtime_changes();
		CHECK_FALSE(_near_colour(_shader_colour(data->get_gaussian(0)), _shader_colour(expected->get_gaussian(0)), 0.01f));
		data->restore_brush_stroke(state);
		data->commit_runtime_changes();
		for (int i = 0; i < 4; ++i) {
			CHECK_MESSAGE(_near_colour(_shader_colour(data->get_gaussian(i)), _shader_colour(expected->get_gaussian(i))), "splat ", i);
			CHECK_MESSAGE(data->get_gaussian(i).opacity == expected->get_gaussian(i).opacity, "splat ", i);
		}
	}
}

TEST_CASE("[GaussianSplatting] runtime colours: the legacy encoding shows the nearest colour it can, the linear one every colour") {
	for (const GaussianDCEncoding encoding : { GAUSSIAN_DC_ENCODING_LINEAR_RGB, GAUSSIAN_DC_ENCODING_LEGACY_BIAS }) {
		for (const float value : { -3.0f, -0.25f, -0.2f, 1.2f, 1.25f, 4.0f }) {
			const String what = vformat("encoding %d, value %f", int(encoding), value);
			const Ref<::GaussianData> data = _coloured_splats(encoding);
			data->set_runtime_color(0, Color(value, value, value));
			data->commit_runtime_changes();
			const Gaussian g = data->get_gaussian(0);
			CHECK_MESSAGE(Math::is_finite(g.sh_dc.r), what);
			const float expected = encoding == GAUSSIAN_DC_ENCODING_LINEAR_RGB ? value : CLAMP(value, -0.25f, 1.25f);
			CHECK_MESSAGE(_near_colour(_shader_colour(g), Color(expected, expected, expected), 2.0e-4f), what, ": ", _shader_colour(g).r);
		}
	}
}

TEST_CASE("[GaussianSplatting] Gaussian structure memory layout") {
	// Verify the Gaussian structure is properly aligned for GPU usage
	CHECK(sizeof(Gaussian) % 16 == 0); // Should be 16-byte aligned
	
	// Check field offsets for GPU compatibility
	Gaussian g;
	ptrdiff_t pos_offset = (char*)&g.position - (char*)&g;
	ptrdiff_t scale_offset = (char*)&g.scale - (char*)&g;
	ptrdiff_t rot_offset = (char*)&g.rotation - (char*)&g;
	
	CHECK(pos_offset == 0); // Position should be at start
	CHECK(scale_offset >= sizeof(Vector3)); // Scale after position
	CHECK(rot_offset >= scale_offset + sizeof(Vector3)); // Rotation after scale
}

TEST_CASE("[GaussianSplatting] GaussianData load_from_file invalidates storage-derived caches") {
	Ref<::GaussianData> source_a;
	source_a.instantiate();
	Ref<::GaussianData> source_b;
	source_b.instantiate();
	Ref<::GaussianData> data;
	data.instantiate();

	LocalVector<Gaussian> gaussians_a;
	gaussians_a.resize(1);
	gaussians_a[0] = _make_test_gaussian(Vector3(0, 0, 0), Color(1, 0, 0, 1));
	source_a->set_gaussians(gaussians_a);

	LocalVector<Gaussian> gaussians_b;
	gaussians_b.resize(1);
	gaussians_b[0] = _make_test_gaussian(Vector3(10, 10, 10), Color(0, 1, 0, 1));
	source_b->set_gaussians(gaussians_b);

	const String path_a = _make_gaussian_data_fixture_path("load_invalidation_a");
	const String path_b = _make_gaussian_data_fixture_path("load_invalidation_b");

	Error save_a_err = source_a->save_to_file(path_a);
	CHECK(save_a_err == OK);
	if (save_a_err != OK) {
		return;
	}
	Error save_b_err = source_b->save_to_file(path_b);
	CHECK(save_b_err == OK);
	if (save_b_err != OK) {
		return;
	}

	Error load_a_err = data->load_from_file(path_a);
	CHECK(load_a_err == OK);
	if (load_a_err != OK) {
		return;
	}

	data->build_octree();
	TypedArray<int> first_hits = data->query_octree(AABB(Vector3(-1, -1, -1), Vector3(2, 2, 2)));
	CHECK(first_hits.size() == 1);

	Array stroke_history;
	Dictionary stroke;
	stroke["center"] = Vector3(0, 0, 0);
	stroke["radius"] = 1.0f;
	stroke["color"] = Color(1, 1, 1, 1);
	stroke["opacity"] = 1.0f;
	stroke["hardness"] = 1.0f;
	stroke_history.push_back(stroke);
	data->set_brush_strokes(stroke_history);
	CHECK(data->get_brush_strokes().size() == 1);

	Error load_b_err = data->load_from_file(path_b);
	CHECK(load_b_err == OK);
	if (load_b_err != OK) {
		return;
	}

	// Regression check: stale octree queries from dataset A must not leak after loading dataset B.
	TypedArray<int> stale_hits = data->query_octree(AABB(Vector3(-1, -1, -1), Vector3(2, 2, 2)));
	CHECK(stale_hits.size() == 0);
	CHECK(data->get_brush_strokes().size() == 0);

	data->build_octree();
	TypedArray<int> second_hits = data->query_octree(AABB(Vector3(9, 9, 9), Vector3(2, 2, 2)));
	CHECK(second_hits.size() == 1);

	DirAccess::remove_absolute(path_a);
	DirAccess::remove_absolute(path_b);
}

TEST_CASE("[GaussianSplatting] GaussianData::load_from_file hard-fails on unknown raw extensions") {
	// Behavior change: unknown raw extensions previously fell through to the PLY loader.
	// They now hard-fail with ERR_FILE_UNRECOGNIZED instead of probing loosely.
	const String path = _make_gaussian_data_fixture_path("unknown_ext", ".xyz");

	{
		Ref<FileAccess> f = FileAccess::open(path, FileAccess::WRITE);
		REQUIRE(f.is_valid());
		f->store_string("not a real splat file");
	}

	Ref<::GaussianData> data;
	data.instantiate();
	Error err = data->load_from_file(path);
	CHECK_MESSAGE(err == ERR_FILE_UNRECOGNIZED,
			"GaussianData::load_from_file must hard-fail on unknown raw extensions, not probe as PLY.");

	DirAccess::remove_absolute(path);
}

TEST_CASE("[GaussianSplatting] GaussianData GPU payload validation rejects non-finite and out-of-range values") {
	// Regression guard for issue #590: the finiteness checks below are built on
	// Math::is_finite (std::isfinite). Under GCC/Clang -ffast-math (implied
	// -ffinite-math-only) those calls fold to constants and NaN/Inf splats pass
	// validation. This case must keep rejecting them, and the optimize=speed CI
	// lane runs it against the actual fast-math build to catch a flag regression.
	Ref<::GaussianData> data;
	data.instantiate();

	LocalVector<Gaussian> gaussians;
	gaussians.resize(1);
	gaussians[0] = _make_test_gaussian(Vector3(1, 2, 3), Color(0.5f, 0.2f, 0.8f, 1.0f));
	data->set_gaussians(gaussians);
	CHECK(data->validate_gpu_payload() == OK);

	const float inf = std::numeric_limits<float>::infinity();
	const float nan = std::numeric_limits<float>::quiet_NaN();

	// Inf opacity must be rejected.
	gaussians[0].opacity = inf;
	data->set_gaussians(gaussians);
	String inf_error;
	CHECK(data->validate_gpu_payload(&inf_error) == ERR_INVALID_DATA);
	CHECK_FALSE(inf_error.is_empty());

	// NaN opacity must be rejected (the classic is_nan/is_finite fold case).
	gaussians[0] = _make_test_gaussian(Vector3(1, 2, 3), Color(1, 1, 1, 1));
	gaussians[0].opacity = nan;
	data->set_gaussians(gaussians);
	String nan_opacity_error;
	CHECK(data->validate_gpu_payload(&nan_opacity_error) == ERR_INVALID_DATA);
	CHECK_FALSE(nan_opacity_error.is_empty());

	// NaN position must be rejected.
	gaussians[0] = _make_test_gaussian(Vector3(1, 2, 3), Color(1, 1, 1, 1));
	gaussians[0].position.x = nan;
	data->set_gaussians(gaussians);
	String nan_position_error;
	CHECK(data->validate_gpu_payload(&nan_position_error) == ERR_INVALID_DATA);
	CHECK_FALSE(nan_position_error.is_empty());

	gaussians[0] = _make_test_gaussian(Vector3(1, 2, 3), Color(1, 1, 1, 1));
	gaussians[0].scale.x = -1.0f;
	data->set_gaussians(gaussians);
	String scale_error;
	CHECK(data->validate_gpu_payload(&scale_error) == ERR_INVALID_DATA);
	CHECK_FALSE(scale_error.is_empty());
}

TEST_CASE("[GaussianSplatting] Default-constructed Gaussian leaves no member indeterminate (#687)") {
	// Regression guard for issue #687.
	//
	// Gaussian is the GPU upload struct and is routinely built by declaration
	// ("Gaussian g;") with only the fields a caller cares about assigned --
	// _make_test_gaussian() above assigns nine of the fourteen members, and
	// ply_loader.cpp:801 and spz_loader.cpp:371 do the same in production. Any
	// member without a default initializer then carries whatever already occupied
	// that storage.
	//
	// This trap has fired before: #685 had to convert
	// stage1a_make_submission_test_data() to value-initialization because every
	// GPU-tagged case built on it logged "Gaussian[0] has invalid stroke age" and
	// create_gpu_buffer() returned a null RID. That was fixed at the one call
	// site; this case fixes the class by pinning the type's contract instead.
	//
	// The consequences are split. area and stroke_age are range-checked by
	// GaussianData::_validate_gpu_payload_locked() (gaussian_data_gpu.cpp:113 and
	// :116), so a garbage value makes create_gpu_buffer() bail at
	// gaussian_data_gpu.cpp:187 and return a null RID -- the caller renders
	// nothing while reporting success. painterly_meta and the former _padding were NOT
	// validated; painterly_meta is copied straight into the upload struct
	// (gaussian_gpu_layout.cpp:133) and reaches the shader as a bogus palette id,
	// and old _padding reached persistence verbatim (now migrated to semantic = 0)
	// (gaussian_scene_serializer.cpp:508), making saved bytes non-reproducible.
	//
	// Placement-new over 0xFF-filled heap storage makes this deterministic:
	// default-initialization does not write members that have no initializer, so
	// an uninitialized float reads back as a NaN bit pattern instead of depending
	// on whatever the stack happened to hold. This case must keep using
	// default-initialization -- value-initialization ("Gaussian()", which
	// LocalVector::resize performs via memnew_arr_placement) zeroes the entire
	// object first and would hide the defect entirely.
	unsigned char *storage = static_cast<unsigned char *>(memalloc(sizeof(Gaussian)));
	if (storage == nullptr) {
		FAIL("Could not allocate storage for the Gaussian probe");
		return;
	}
	memset(storage, 0xFF, sizeof(Gaussian));
	Gaussian *g = ::new (storage) Gaussian; // Default-init on purpose; see above.

	// Scalars: these are the members that lacked initializers.
	CHECK(g->opacity == 0.0f);
	CHECK(g->area == 0.0f);
	CHECK(g->stroke_age == 0.0f);
	CHECK(g->semantic == 0u);
	CHECK(g->painterly_meta == 0u);
	CHECK(g->render_meta == 0u);
	CHECK(g->_padding2[0] == 0.0f);
	CHECK(g->_padding2[1] == 0.0f);

	// Godot's math types zero themselves through their union initializer. Assert
	// it rather than assume it, so this case still covers them if that changes.
	CHECK(g->position == Vector3());
	CHECK(g->scale == Vector3());
	CHECK(g->normal == Vector3());
	CHECK(g->rotation == Quaternion());
	CHECK(g->sh_dc == Color());
	CHECK(g->brush_axes == Vector2());
	for (int i = 0; i < 3; i++) {
		CHECK(g->sh_1[i] == Vector3());
	}

	// End-to-end: fill only the handful of fields a typical caller fills and
	// nothing else. validate_gpu_payload() is the same gate create_gpu_buffer()
	// applies at gaussian_data_gpu.cpp:187, so this proves the buffer is accepted
	// (or, before the fix, refused) without needing a GPU.
	g->position = Vector3(1.0f, 2.0f, 3.0f);
	g->scale = Vector3(1.0f, 1.0f, 1.0f);
	g->rotation = Quaternion(0.0f, 0.0f, 0.0f, 1.0f);
	g->opacity = 1.0f;
	g->sh_dc = Color(1.0f, 1.0f, 1.0f, 1.0f);

	Ref<::GaussianData> data;
	data.instantiate();
	LocalVector<Gaussian> probe_gaussians;
	probe_gaussians.resize(1);
	probe_gaussians[0] = *g;
	data->set_gaussians(probe_gaussians);

	String probe_error;
	const Error probe_result = data->validate_gpu_payload(&probe_error);
	CHECK_MESSAGE(probe_result == OK,
			"validate_gpu_payload() refused a partially-filled Gaussian; "
			"create_gpu_buffer() would return a null RID. Error: ",
			probe_error);

	g->~Gaussian();
	memfree(storage);
}

} // namespace TestGaussianSplatting
