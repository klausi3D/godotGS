#ifndef GS_TEST_HLOD_LEAF_SNAP_ORACLE_H
#define GS_TEST_HLOD_LEAF_SNAP_ORACLE_H

// #1582: an independent oracle for a baked leaf against the input splat it came from. The bake moves a leaf centre the
// HLOD route cannot reconstruct exactly from its cell-relative float form to a form it can (gs_hlod::snap_leaf_axis()).
// This oracle does not call that routine: a leaf matches its input when every field but the position is byte-equal and
// each position axis is either unchanged, or moved by at most 1 ulp of the input's cell-relative float form to a value
// that both of the route's reconstructions (resident snapshot and V4 package) give back exactly.

#include "../core/gaussian_splat_hlod_tree.h"
#include "../core/gaussian_data.h"

#include <cmath>
#include <cstring>

namespace gs_test_leaf_snap {

inline bool axis_matches(float p_leaf, float p_input, double p_center) {
	if (std::memcmp(&p_leaf, &p_input, sizeof(float)) == 0) {
		return true;
	}
	const float relative = float(double(p_input) - p_center);
	const float magnitude = std::fabs(relative);
	const double ulp = double(std::nextafter(magnitude, INFINITY)) - double(magnitude);
	if (!(std::fabs(double(p_leaf) - double(p_input)) <= ulp)) {
		return false;
	}
	const float leaf_relative = float(double(p_leaf) - p_center);
	return float(float(p_center) + leaf_relative) == p_leaf && float(double(leaf_relative) + p_center) == p_leaf;
}

// True when p_leaf is p_input up to the leaf centre snap in a leaf whose cell centre is p_center.
inline bool leaf_matches_input(const Gaussian &p_leaf, const Gaussian &p_input, const double p_center[3]) {
	Gaussian a = p_leaf;
	Gaussian b = p_input;
	a.position = Vector3();
	b.position = Vector3();
	if (std::memcmp(&a, &b, sizeof(Gaussian)) != 0) {
		return false;
	}
	for (int axis = 0; axis < 3; ++axis) {
		if (!axis_matches(p_leaf.position[axis], p_input.position[axis], p_center[axis])) {
			return false;
		}
	}
	return true;
}

// The cell centre of the leaf holding each leaf payload splat (3 doubles per splat); false when the leaves do not
// tile [0, leaf_splat_count).
inline bool leaf_centers(const GaussianSplatHlodTree &p_tree, LocalVector<double> &r_centers) {
	r_centers.resize(uint32_t(uint64_t(p_tree.leaf_splat_count) * 3u));
	uint64_t covered = 0u;
	for (uint32_t i = 0; i < p_tree.nodes.size(); ++i) {
		const GaussianSplatHlodNode &node = p_tree.nodes[i];
		if (node.child_count != 0u) {
			continue;
		}
		if (uint64_t(node.payload_first) + node.payload_count > p_tree.leaf_splat_count) {
			return false;
		}
		double c[3];
		p_tree.node_cell_center(node, c);
		for (uint32_t k = 0; k < node.payload_count; ++k) {
			for (int a = 0; a < 3; ++a) {
				r_centers[uint32_t((uint64_t(node.payload_first) + k) * 3u + a)] = c[a];
			}
		}
		covered += node.payload_count;
	}
	return covered == p_tree.leaf_splat_count;
}

} // namespace gs_test_leaf_snap

#endif // GS_TEST_HLOD_LEAF_SNAP_ORACLE_H
