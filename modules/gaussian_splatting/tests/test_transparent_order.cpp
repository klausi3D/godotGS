extern "C" int test_transparent_order_cpp_force_link() { return 0; }
#include "test_macros.h"
#include "../renderer/transparent_order.h"
#include "core/math/random_pcg.h"

// Which transparent objects are wholly behind the splats of a view or wholly in front of them (#1859). A wrong "behind" or
// "in front" draws an object on the wrong side; "neither" only costs a second draw.
// tests/runtime/test_splat_transparent_order.gd judges the image.
namespace TestTransparentOrder {

using namespace gs_transparent_order;

static View view_at(const Vector3 &p_eye, const Vector3 &p_target, bool p_orthogonal = false) {
	return View(Transform3D(Basis(), p_eye).looking_at(p_target), p_orthogonal);
}

static bool splats_in_front(const LocalVector<AABB> &p_splats, const AABB &p_object, const View &p_view) {
	SplatBounds bounds;
	for (const AABB &box : p_splats) {
		bounds.add(box);
	}
	return bounds.are_all_in_front_of(p_object, p_view);
}

TEST_CASE("[GaussianSplatting][TransparentOrder] Objects are sorted against splat boxes from the camera") {
	const View view = view_at(Vector3(0, 1, 6), Vector3(0, 0.5, 0));
	const AABB tree(Vector3(-1, 0, -1), Vector3(2, 3, 2));
	const AABB window(Vector3(-1, 0, -2.5), Vector3(2, 2, 0));
	const AABB glass(Vector3(-1, 0, 2), Vector3(2, 2, 0));
	CHECK(is_behind(window, tree, view));
	CHECK_FALSE(is_behind(tree, window, view));
	CHECK(is_behind(tree, glass, view));
	CHECK_FALSE(is_behind(glass, tree, view));

	// A lake that reaches past the tree on all sides is behind it as long as the tree stands above the water.
	const AABB lake(Vector3(-20, -0.1, -20), Vector3(40, 0, 40));
	CHECK(is_behind(lake, tree, view));
	const AABB trunk_in_water(Vector3(-1, -0.5, -1), Vector3(2, 3, 2));
	CHECK_FALSE(is_behind(lake, trunk_in_water, view));
	CHECK_FALSE(is_behind(trunk_in_water, lake, view));
	// From below the surface, the water is in front of the tree.
	const View diver = view_at(Vector3(0, -1, 6), Vector3(0, 0.5, 0));
	CHECK_FALSE(is_behind(lake, tree, diver));
	CHECK(is_behind(tree, lake, diver));

	// An orthogonal camera looks along one direction, wherever it is.
	const View from_above = view_at(Vector3(0, 10, 0), Vector3(0, 0, -0.01), true);
	CHECK(is_behind(lake, tree, from_above));
	CHECK_FALSE(is_behind(tree, lake, from_above));
}

TEST_CASE("[GaussianSplatting][TransparentOrder] An object is behind only if it is behind every splat object") {
	const View view = view_at(Vector3(0, 0, 5), Vector3());
	const AABB near_splats(Vector3(-1, -1, -0.1), Vector3(2, 2, 0.2));
	const AABB far_splats(Vector3(-9, -9, -10), Vector3(18, 18, 1));
	const AABB between(Vector3(-1, -1, -1), Vector3(2, 2, 0));
	CHECK(splats_in_front(LocalVector<AABB>({ near_splats }), between, view));
	CHECK_FALSE(splats_in_front(LocalVector<AABB>({ near_splats, far_splats }), between, view));
	// Splats without bounds can be anywhere.
	CHECK_FALSE(splats_in_front(LocalVector<AABB>({ near_splats, AABB() }), between, view));
	SplatBounds bounds;
	bounds.add(near_splats);
	bounds.add(far_splats);
	CHECK_FALSE(bounds.are_all_behind(between, view));
	CHECK(bounds.are_all_behind(AABB(Vector3(-1, -1, 1), Vector3(2, 2, 0)), view));
}

// The oracle: rays through random points of both boxes. If one of them meets p_far first, "behind" is wrong.
TEST_CASE("[GaussianSplatting][TransparentOrder] No ray contradicts a box that is called behind") {
	RandomPCG random(1859);
	const auto point = [&](real_t p_range) {
		return Vector3(random.randf() * 2 - 1, random.randf() * 2 - 1, random.randf() * 2 - 1) * p_range;
	};
	int behind = 0;
	int wrong = 0;
	for (int i = 0; i < 4000; i++) {
		const View view = view_at(point(6), point(3), i % 4 == 0);
		const AABB far_box(point(4), point(2).abs());
		const AABB near_box(point(4), point(2).abs());
		if (!is_behind(far_box, near_box, view)) {
			continue;
		}
		behind++;
		for (int j = 0; j < 40; j++) {
			const Vector3 target = far_box.position + far_box.size * (point(0.5) + Vector3(0.5, 0.5, 0.5));
			const Vector3 direction = view.orthogonal ? view.forward : (target - view.origin).normalized();
			if (direction.dot(view.forward) <= 0) {
				continue; // Not in the view.
			}
			// The ray enters the near box behind the point of the far box: the order is wrong.
			Vector3 entry;
			bool inside = false;
			if (near_box.find_intersects_ray(target, direction, inside, &entry) && !inside &&
					(entry - target).dot(direction) > CMP_EPSILON) {
				wrong++;
			}
		}
	}
	CHECK(behind > 500);
	CHECK(wrong == 0);
}

} // namespace TestTransparentOrder
