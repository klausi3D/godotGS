#ifndef GS_HLOD_OBJECT_COVERAGE_H
#define GS_HLOD_OBJECT_COVERAGE_H

#include "core/math/aabb.h"

#include <cmath>

namespace gs_hlod_bundle {

// A conservative hint for the automatic object size filter, computed once
// during packing. A large sum of footprints alone also describes a cluster
// in one corner. Require support across the two widest local axes instead.
// This estimates density, not occlusion or coverage from every view.
class ObjectCoverage {
	// Fixed storage, independent of resolution, chunking and draw order.
	static constexpr int SIDE = 16;
	struct Cell {
		double mass = 0.0;
		double x = 0.0, y = 0.0;
		double xx = 0.0, yy = 0.0, xy = 0.0;

		void add(double p_x, double p_y, double p_weight) {
			mass += p_weight;
			x += p_weight * p_x;
			y += p_weight * p_y;
			xx += p_weight * p_x * p_x;
			yy += p_weight * p_y * p_y;
			xy += p_weight * p_x * p_y;
		}

		bool supported() const {
			if (mass < 1.0 || !std::isfinite(mass)) {
				return false;
			}
			// A uniform cell has variance 1/12 on each axis. Require at least
			// half that variance in every direction. Subtract the limit
			// from the covariance and test both diagonals and determinant.
			// Keep the mass squared factor to avoid divisions.
			const double limit = mass * mass / 24.0;
			const double a = xx * mass - x * x - limit;
			const double b = yy * mass - y * y - limit;
			const double c = xy * mass - x * y;
			return a >= 0.0 && b >= 0.0 && a * b >= c * c;
		}
	};
	Cell cells[SIDE][SIDE];
	int u = 0;
	int v = 1;
	Vector3 origin;
	double scale_u = 0.0;
	double scale_v = 0.0;

public:
	explicit ObjectCoverage(const AABB &p_bounds) {
		const int thin = p_bounds.size.min_axis_index();
		u = (thin + 1) % 3;
		v = (thin + 2) % 3;
		if (p_bounds.is_finite() && p_bounds.size[u] > 0 && p_bounds.size[v] > 0) {
			origin = p_bounds.position;
			scale_u = double(SIDE) / p_bounds.size[u];
			scale_v = double(SIDE) / p_bounds.size[v];
		}
	}

	void add(const Vector3 &p_center, double p_axis_product, float p_opacity) {
		if (!p_center.is_finite() || !(p_axis_product > 0.0) || !std::isfinite(p_axis_product) ||
				!(p_opacity > 0.0f) || !std::isfinite(p_opacity)) {
			return;
		}
		const double x = (double(p_center[u]) - origin[u]) * scale_u;
		const double y = (double(p_center[v]) - origin[v]) * scale_v;
		if (!(x >= 0.0 && x <= SIDE && y >= 0.0 && y <= SIDE)) {
			return;
		}
		// Integral of the Gaussian on its principal plane, in cell areas.
		const double area = Math::TAU * p_axis_product * MIN(p_opacity, 1.0f) * scale_u * scale_v;
		const int col = MIN(int(x), SIDE - 1);
		const int row = MIN(int(y), SIDE - 1);
		cells[row][col].add(x - col, y - row, area);
	}

	bool dense() const {
		for (const auto &row : cells) {
			for (const Cell &cell : row) {
				if (!cell.supported()) {
					return false;
				}
			}
		}
		return true;
	}
};

} // namespace gs_hlod_bundle

#endif // GS_HLOD_OBJECT_COVERAGE_H
