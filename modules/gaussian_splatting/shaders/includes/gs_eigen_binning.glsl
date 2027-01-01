// gs_eigen_binning.glsl — Eigenvalue decomposition and opacity-aware bounds for tile binning.
//
// Requires: GAUSSIAN_EPSILON, MIN_VARIANCE, MAX_SIGMA, TILE_SIZE constants to be defined before inclusion.

#ifndef GS_EIGEN_BINNING_GLSL_INCLUDED
#define GS_EIGEN_BINNING_GLSL_INCLUDED

struct EigenInfo {
    vec2 axis0;
    vec2 axis1;
    float radius0;
    float radius1;
    float raw_min_radius;  // Pre-aspect-clamp minimum radius for subpixel culling (#797)
    float sheet_weight;
    bool clamped;
};

// ============================================================================
// Opacity-Aware Bounding (FlashGS Optimization)
// ============================================================================
// Computes the effective sigma multiplier based on opacity and visibility
// threshold.  Reduces tile-Gaussian pairs by ~94% for low-opacity splats.
//
// Reference: FlashGS — Efficient Gaussian Splatting with Adaptive Bounds
// ============================================================================

// Compute the sigma multiplier for opacity-aware bounds.
// Returns the effective number of sigmas to use based on opacity.
// For high opacity (close to 1.0), returns close to max_sigma (conservative).
// For low opacity, returns a smaller value (aggressive culling).
float compute_opacity_aware_sigma(float opacity, float visibility_threshold, float max_sigma) {
    if (opacity <= visibility_threshold) {
        return 0.0;
    }

    float ln_ratio = log(opacity / visibility_threshold);
    if (ln_ratio <= 0.0) {
        return 0.0;
    }

    // The effective sigma count is sqrt(2 * ln(alpha/tau))
    // For alpha=1.0, tau=0.01: sqrt(2 * ln(100)) = sqrt(9.21) = 3.03 sigmas
    // For alpha=0.5, tau=0.01: sqrt(2 * ln(50)) = sqrt(7.82) = 2.80 sigmas
    // For alpha=0.1, tau=0.01: sqrt(2 * ln(10)) = sqrt(4.61) = 2.15 sigmas
    // For alpha=0.05, tau=0.01: sqrt(2 * ln(5)) = sqrt(3.22) = 1.79 sigmas
    float effective_sigma = sqrt(2.0 * ln_ratio);

    // Clamp to max_sigma to ensure we don't exceed the original conservative bound
    return min(effective_sigma, max_sigma);
}

const float GS_VOLUME_MAX_SIGMA_PX = 100.0;
const float GS_SHEET_MIN_SIGMA_PX = min(GS_VOLUME_MAX_SIGMA_PX, 8.0 * float(TILE_SIZE) / MAX_SIGMA);
const float GS_SHEET_TRACE_LIMIT = 1e8;

// A cheap size reject cannot move the projected centre by a finite amount
// at its threshold. Fade the entire local correction over one tile of
// raster support at either trace bound and one low-pass support at the
// raw minor-radius bound. Keep all three early rejects in the caller.
float gs_sheet_entry_weight(float trace_px, float raw_minor, float tiny, float low_pass) {
    float sigma = sqrt(trace_px);
    float margin = min(sigma - GS_SHEET_MIN_SIGMA_PX, sqrt(GS_SHEET_TRACE_LIMIT) - sigma);
    return smoothstep(0.0, float(TILE_SIZE) / MAX_SIGMA, margin) *
            smoothstep(0.0, MAX_SIGMA * sqrt(low_pass), raw_minor - max(1.0, tiny));
}

// #1554: tilt increases view-depth variance without thickening the sheet.
// Keep the shape and near-camera thickness tests in principal-axis space.
float gs_sheet_depth_weight(vec3 scale, float depth_variance, float near_gap, float trace_px) {
    // Orthographic and depth-clamped projections have no clearance. Ordinary
    // small footprints cannot reach the first fade even at maximum support.
    if (!(near_gap > 0.0 && trace_px > GS_SHEET_MIN_SIGMA_PX * GS_SHEET_MIN_SIGMA_PX)) {
        return 0.0;
    }
    float thin = min(scale.x, min(scale.y, scale.z));
    float middle = max(min(scale.x, scale.y), min(max(scale.x, scale.y), scale.z));
    float limit = min(near_gap / 16.0, middle / 8.0);
    float variance = limit * limit;
    if (!(variance > 0.0 && thin * thin < 4.0 * variance && depth_variance > 0.0)) {
        return 0.0;
    }
    // The full raster ellipsoid extends MAX_SIGMA * sqrt(Czz) towards
    // the camera, regardless of tilt. Keep volume guards if it reaches
    // the projection floor. Fade in over one extra sigma of clearance.
    float sigma_z = sqrt(depth_variance);
    float clearance = near_gap - MAX_SIGMA * sigma_z;
    float shape = 1.0 - smoothstep(variance, 4.0 * variance, thin * thin);
    return shape * smoothstep(0.0, sigma_z, clearance);
}

// Both the projected ellipse and the tangent-plane foreshortening must
// stay clear of grazing aspect ratios. Fade from 1:4 to 1:2 in squared units.
float gs_sheet_ratio_weight(float small2, float big2) {
    return smoothstep(0.0625 * big2, 0.25 * big2, small2);
}

// Use the actual ray to the centre, also off the optical axis.
float gs_sheet_incidence_weight(vec3 normal, vec3 point) {
    float scale2 = dot(normal, normal) * dot(point, point);
    float facing = dot(normal, point);
    if (!(scale2 > 0.0)) {
        return 0.0;
    }
    return gs_sheet_ratio_weight(facing * facing, scale2);
}

// A plane slab bounds the whole ellipsoid, including its off-axis tails.
// For every visible ray R (unit forward component), |N.R| <= max_dot.
// Thus the slab cannot reach the projection floor if its closest possible
// intersection (|N.P| - MAX_SIGMA * sigma_n) / max_dot clears that floor.
// Preserve both the centre clearance and one sigma of fade at the slab.
float gs_sheet_visible_weight(vec3 scale, float trace_px, float gap, float depth_floor,
        float normal_distance, float sigma_n, float max_dot) {
    if (!(max_dot > 0.0 && sigma_n > 0.0)) {
        return 0.0;
    }
    float support = MAX_SIGMA * sigma_n;
    float clearance = (normal_distance - support) / max_dot - depth_floor;
    return gs_sheet_depth_weight(scale, sigma_n * sigma_n, min(gap, clearance + support), trace_px);
}

// Average signed overflow beyond a frustum plane across a one-sigma
// diameter. For distance d in sigma units, integral(max(d+x,0), x=-1..1)/2
// joins zero and the ordinary centre-to-edge distance with matching slopes.
float gs_sheet_overflow(float d) {
    if (d < 1.0) {
        float core = max(0.0, 1.0 + d);
        return 0.25 * core * core;
    }
    return min(d, MAX_SIGMA);
}

// The negative gradient points into the viewport in tangent coordinates.
vec2 gs_sheet_side_shift(float distance_to_side, vec2 gradient) {
    float sigma = length(gradient);
    if (!(sigma > 0.0 && distance_to_side > -sigma)) {
        return vec2(0.0);
    }
    return -(gradient / sigma) * gs_sheet_overflow(distance_to_side / sigma);
}

// A second edge can clip the same core across the tilt. Both opposing
// planes matter when the core spans the viewport. Subtract the overflows
// so a symmetric view stays centred, independent of tangent orientation.
float gs_sheet_cross_shift(float centre, float extent, float component) {
    float sigma = abs(component);
    if (!(sigma > 0.0 && abs(centre) + sigma > extent)) {
        return 0.0;
    }
    float shift = gs_sheet_overflow((-centre - extent) / sigma) - gs_sheet_overflow((centre - extent) / sigma);
    if (component < 0.0) {
        return -shift;
    }
    return shift;
}

// Evaluate the second pair of sides at the primary proposal. With
// anisotropic axes the first move can already clear both sides, through
// lateral displacement as well as the wider frustum at the new depth.
float gs_sheet_cross_residual(vec3 point, vec3 tangent, vec2 principal, vec2 half_ray, vec2 span, vec2 tilt) {
    float depth = -point.z - tangent.z;
    vec2 centre = point.xy + tangent.xy - principal * depth;
    vec2 extent = half_ray * depth;
    return tilt.x * gs_sheet_cross_shift(centre.y, extent.y, span.y) +
            tilt.y * gs_sheet_cross_shift(centre.x, extent.x, span.x);
}

// An anisotropic tangent can enter one side while leaving another. Test
// the full proposed segment against all four sides. For a side already
// crossed, require inward progress instead of clearance. Fade to zero
// over one low-pass support before a new or larger violation.
float gs_sheet_view_weight(vec2 screen, vec2 viewport, vec2 delta, float low_pass) {
    float x = min(max(screen.x, 0.0) + delta.x, max(viewport.x - screen.x, 0.0) - delta.x);
    float y = min(max(screen.y, 0.0) + delta.y, max(viewport.y - screen.y, 0.0) - delta.y);
    return smoothstep(0.0, MAX_SIGMA * sqrt(low_pass), min(x, y));
}

// A side edge can be far from the centre in XY but have exactly the
// same depth (vertical edge of a vertical sheet). A sign test there
// turns one ulp in depth into a finite jump in position and opacity.
float gs_sheet_edge_weight(float depth, float edge_depth, float far_plane, float width, float facing) {
    float margin = min(edge_depth - depth, far_plane - edge_depth);
    return smoothstep(0.0, width, margin) * smoothstep(GAUSSIAN_EPSILON, 2.0 * GAUSSIAN_EPSILON, abs(facing));
}

// Contraction alone cannot admit a giant centred inside the viewport.
// Only a resolved displacement onto the visible part can replace the
// original footprint. Use one low-pass support for both transitions.
float gs_sheet_local_weight(float raw_sigma, float side, float shift_px, float low_pass) {
    float width = MAX_SIGMA * sqrt(low_pass);
    float original = smoothstep(0.0, width, 0.5 * side - raw_sigma);
    return max(original, smoothstep(0.0, width, shift_px));
}

// A shift of tau standard deviations leaves a homothetic ellipsoid with
// radius MAX_SIGMA - tau inside the original support (triangle inequality).
vec3 gs_sheet_anchor(float offset, float correction) {
    float move = correction * (1.0 - smoothstep(1.0, MAX_SIGMA, offset));
    float tau = offset * move;
    return vec3(move, 1.0 - tau / MAX_SIGMA, exp(-0.5 * tau * tau));
}

// Every visible ray meets the tangent plane at depth >= front. Include
// the approaching interval when choosing the midpoint of the depth span
// [-approach, reach]. At a clipped centre this is the receding secant;
// for a symmetric span it is the centre derivative. Never expand beyond
// that derivative. Only the covariance correlated with Z contracts.
float gs_sheet_secant(float depth, float sigma_z, float correction, float front) {
    float reach = MAX_SIGMA * sigma_z;
    float approach = clamp(depth - front, 0.0, reach);
    float ratio = depth / (depth + 0.5 * (reach - approach));
    return correction * (1.0 - ratio * ratio);
}

// Compute eigenvalues and eigenvectors for tile binning heuristics.
EigenInfo compute_eigen(mat2 cov, float depth_weight, vec2 viewport_size) {
    EigenInfo info;
    info.sheet_weight = 0.0;

    float trace = cov[0][0] + cov[1][1];
    float det = cov[0][0] * cov[1][1] - cov[0][1] * cov[0][1];
    det = max(det, MIN_VARIANCE * MIN_VARIANCE);

    float disc = max(trace * trace * 0.25 - det, 0.0);
    float root = sqrt(disc);

    float lambda0_raw = trace * 0.5 + root;
    float lambda1_raw = trace * 0.5 - root;
    float lambda0_orig = max(lambda0_raw, MIN_VARIANCE);
    float lambda1_orig = max(lambda1_raw, MIN_VARIANCE);
    bool clamped = (lambda0_raw != lambda0_orig) || (lambda1_raw != lambda1_orig);

    // Skip splats whose projected covariance is astronomically large.
    // These produce blocky artifacts no matter what we try.
    // Return a "skip" signal by setting radius to 0 (caller checks for this).
    const float MAX_RENDERABLE_EIGENVALUE = 1e8;  // Very permissive - only skip extreme cases
    float max_orig_eigen = max(lambda0_orig, lambda1_orig);
    if (max_orig_eigen > MAX_RENDERABLE_EIGENVALUE) {
        info.radius0 = 0.0;
        info.radius1 = 0.0;
        info.clamped = true;
        return info;
    }

    // Use the longer column of cov - lambda1 * I. Subtracting the
    // smaller diagonal from lambda0 avoids cancellation near either axis.
    // The direction belongs to the input covariance, even at zero sheet
    // weight: the volume cap alone can already require a conic rebuild.
    vec2 axis0 = vec2(1.0, 0.0);
    if (abs(cov[0][1]) > GAUSSIAN_EPSILON) {
        axis0 = normalize(vec2(lambda0_orig - min(cov[0][0], cov[1][1]), cov[0][1]));
    }
    if (cov[1][1] > cov[0][0]) {
        axis0 = axis0.yx;
    }
    vec2 axis1 = vec2(-axis0.y, axis0.x);

    // Capture raw minimum radius BEFORE aspect ratio clamping for subpixel culling (#797)
    // This is the true screen-space minor radius, not the artificially inflated one.
    float lambda_small_raw = min(lambda0_orig, lambda1_orig);
    float raw_min_radius = sqrt(lambda_small_raw);

    // Keep eigen computation focused on numeric stability.
    // Visual/quality aspect clamping is handled later in main() using params.max_conic_aspect.
    float lambda0 = lambda0_orig;
    float lambda1 = lambda1_orig;

    // Preserve screen coverage for well-conditioned sheets only. Test the
    // original footprint against the lens guard BEFORE capping it: a giant
    // splat cannot qualify by first shrinking to the old 100 px ceiling.
    float variance_limit = GS_VOLUME_MAX_SIGMA_PX * GS_VOLUME_MAX_SIGMA_PX;
    if (depth_weight > 0.0) {
        float sigma = sqrt(max_orig_eigen);
        // From a four-sigma diameter filling the shorter side to a two-sigma
        // diameter filling it. Do not admit a wider sheet on an ultrawide view.
        float side = min(viewport_size.x, viewport_size.y);
        float bounded = 1.0 - smoothstep(0.25 * side, 0.5 * side, sigma);
        // The old capped footprint must still clear the near-lens reject.
        // Its maximum support gives a conservative bound for all opacities.
        float diagonal = length(viewport_size);
        float reach = min(sigma, GS_VOLUME_MAX_SIGMA_PX) * MAX_SIGMA;
        float clear = 1.0 - smoothstep(0.45 * diagonal, 0.5 * diagonal, reach);
        float roundness = gs_sheet_ratio_weight(lambda1, lambda0);
        info.sheet_weight = depth_weight * bounded * clear * roundness;
        // In the packed payload the conic cross term is half precision. Keep
        // the smallest inverse variance >= 2^-18, at least 64 half subnormal
        // steps, even on a very large viewport. Never grow the input ellipse.
        float sheet_limit = clamp(max_orig_eigen, variance_limit, 262144.0);
        variance_limit = mix(variance_limit, sheet_limit, info.sheet_weight);
    }
    float lambda0_capped = min(lambda0, variance_limit);
    float lambda1_capped = min(lambda1, variance_limit);
    if (lambda0_capped != lambda0 || lambda1_capped != lambda1) {
        clamped = true;
    }
    lambda0 = lambda0_capped;
    lambda1 = lambda1_capped;

    info.axis0 = axis0;
    info.axis1 = axis1;
    info.radius0 = sqrt(lambda0);
    info.radius1 = sqrt(lambda1);
    info.raw_min_radius = raw_min_radius;
    info.clamped = clamped;
    return info;
}

#endif // GS_EIGEN_BINNING_GLSL_INCLUDED
