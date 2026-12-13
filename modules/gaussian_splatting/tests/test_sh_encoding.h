/**************************************************************************/
/*  test_sh_encoding.h                                                    */
/*  Host round-trip tests for the signed SH storage (#1054).              */
/**************************************************************************/

#ifndef GAUSSIAN_SPLATTING_TEST_SH_ENCODING_H
#define GAUSSIAN_SPLATTING_TEST_SH_ENCODING_H

#include "gs_test_pump.h"
#include "gs_test_route_render.h"
#include "test_ply_sh_degree_stride.h"
#include "test_macros.h"

#include "../core/gaussian_data.h"
#include "../core/gaussian_splat_manager.h"
#include "../core/streaming_quantization.h"
#include "../renderer/gaussian_gpu_layout.h"
#include "../renderer/gaussian_splat_renderer.h"
#include "../renderer/quantization_config.h"
#include "../renderer/sh_config.h"
#include "../renderer/splat_ref_encoding.h"
#include "../lod/lod_config.h"

#include "core/math/projection.h"
#include "core/math/transform_3d.h"
#include "servers/rendering/rendering_device.h"
#include "servers/rendering_server.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

// Compile the exact production polynomial source into the native test.
// The independent reference below uses a recurrence, not those polynomials.
namespace GSProductionSHBasis {
using uint = uint32_t;
using std::min;
#define vec3 Vector3
#define GS_SH_OUT
#include "../shaders/includes/gs_sh_basis.glsl"
#undef GS_SH_OUT
#undef vec3
}

namespace GSReferenceSHBasis {
static double real_sh(int l, int m, const Vector3 &dir) {
    const int order = m < 0 ? -m : m;
    const double z = dir.z;
    double pmm = 1.0;
    for (int k = 1; k <= order; k++) {
        pmm *= -(2*k - 1)*std::sqrt(std::max(0.0, 1.0 - z*z));
    }
    double plm = pmm;
    if (l > order) {
        double previous = pmm;
        plm = (2*order + 1)*z*pmm;
        for (int degree = order + 2; degree <= l; degree++) {
            double next = ((2*degree - 1)*z*plm - (degree + order - 1)*previous)/(degree - order);
            previous = plm;
            plm = next;
        }
    }
    double ratio = 1.0;
    for (int k = l - order + 1; k <= l + order; k++) ratio /= k;
    double result = std::sqrt((2*l + 1)*ratio/(4.0*std::acos(-1.0)))*plm;
    if (m != 0) {
        const double phi = std::atan2(double(dir.y), double(dir.x));
        result *= std::sqrt(2.0)*(m < 0 ? std::sin(order*phi) : std::cos(order*phi));
    }
    return result;
}
}

TEST_CASE("[GaussianSplatting][SHEncoding] Production SH0-4 basis agrees with independent Legendre recurrence") {
    for (int sample = 0; sample < 130; sample++) {
        Vector3 dir;
        if (sample < 2) {
            dir = Vector3(0, 0, sample == 0 ? 1 : -1);
        } else {
            const double z = 1.0 - 2.0*(double(sample - 2) + 0.5)/128.0;
            const double phi = double(sample - 2)*2.39996322972865332;
            const double radius = std::sqrt(1.0 - z*z);
            dir = Vector3(radius*std::cos(phi), radius*std::sin(phi), z);
        }
        for (uint32_t band = 0; band <= 5; band++) {
            float basis[25];
            GSProductionSHBasis::gs_compute_real_sh_basis(dir, band, basis);
            for (int l = 0; l <= 4; l++) {
                for (int m = -l; m <= l; m++) {
                    const int index = l*l + l + m;
                    const double expected = uint32_t(l) <= band ? GSReferenceSHBasis::real_sh(l, m, dir) : 0.0;
                    CAPTURE(sample);
                    CAPTURE(band);
                    CAPTURE(l);
                    CAPTURE(m);
                    CHECK(std::abs(double(basis[index]) - expected) < 2e-6);
                }
            }
        }
    }
}

TEST_CASE("[GaussianSplatting][SHEncoding] SH3 sign and normalized m2 regression") {
    const Vector3 dir = Vector3(1, 2, 3).normalized();
    float basis[25];
    GSProductionSHBasis::gs_compute_real_sh_basis(dir, 3, basis);
    CHECK(basis[11] < 0.0f);
    CHECK(basis[13] < 0.0f);
    CHECK(std::abs(double(basis[14]) - GSReferenceSHBasis::real_sh(3, 2, dir)) < 2e-6);
    for (int i = 16; i < 25; i++) CHECK(basis[i] == 0.0f);
}

TEST_CASE("[GaussianSplatting][SHEncoding] Production SH metadata bounds compact prefixes") {
    struct Counts { uint32_t first, high, encoded, expected_first, expected_high; };
    const Counts cases[] = {
        { 3, 21, 24, 3, 21 }, { 1, 5, 6, 1, 5 }, { 0, 5, 5, 0, 5 },
        { 2, 12, 14, 2, 12 }, { 3, 21, 0, 0, 0 }, { 3, 21, 2, 2, 0 },
        { 255, 255, 24, 3, 21 }, { 0, 255, 24, 0, 21 }, { 1, 255, 24, 1, 21 }
    };
    for (const Counts &c : cases) {
        const uint32_t first = GSProductionSHBasis::gs_sh_first_count(c.first, c.encoded);
        const uint32_t high = GSProductionSHBasis::gs_sh_high_count(c.high, c.first, c.encoded);
        CHECK(first == c.expected_first);
        CHECK(high == c.expected_high);
        CHECK(first + high <= c.encoded);
        CHECK(first + high <= 24u);
    }
}

TEST_CASE("[GaussianSplatting][SHEncoding] SH4 config and relative LOD quality remain observable") {
    SHConfig config;
    CHECK(config.sh_bands == SH_BAND_4);
    CHECK(config.validate());
    const int counts[] = { 1, 4, 9, 16, 25 };
    for (int degree = 0; degree <= 4; degree++) {
        config.sh_bands = SHBandLevel(degree);
        CHECK(config.validate());
        CHECK(SHConfig::get_coefficient_count(config.sh_bands) == counts[degree]);
        CHECK(SHConfig::get_float_count(config.sh_bands) == 3*counts[degree]);
    }
    config.reset_to_defaults();
    CHECK(config.sh_bands == SH_BAND_4);
    LODConfig lod;
    lod.sh_reduction_enabled = true;
    for (int maximum = 0; maximum <= 4; maximum++) {
        for (int level = 0; level < 8; level++) {
            CHECK(lod.get_sh_band_for_lod(level, maximum) == MAX(0, maximum - level));
        }
    }
    lod.sh_reduction_enabled = false;
    CHECK(lod.get_sh_band_for_lod(7, 4) == 4);
    CHECK(lod.get_sh_band_for_lod(7, 3) == 3);
    CHECK(lod.get_sh_band_for_lod(7) == 3); // Existing standalone caller contract.
    ChunkLODMetadata chunks[2];
    chunks[0].sh_band_level = 4;
    chunks[1].sh_band_level = 3;
    LODDebugStats stats;
    stats.update_from_chunks(chunks, 2);
    CHECK(stats.sh_band_counts[4] == 1);
    CHECK(stats.sh_band_counts[3] == 1);
    CHECK(stats.to_string().contains("SH4:1"));
    stats.reset();
    CHECK(stats.sh_band_counts[4] == 0);
}

TEST_CASE("[GaussianSplatting][SHEncoding] Visible reference carries bounded per-chunk SH quality") {
    using namespace gs_splat_ref;
    static_assert(uint64_t(UINT32_MAX)/sizeof(PackedGaussianQuantized) <= GS_SPLAT_REF_ATLAS_INDEX_MASK, "RD record bound exceeds reference index capacity");
    const uint32_t indices[] = { 0u, 1u, 1234567u, GS_SPLAT_REF_ATLAS_INDEX_MASK };
    for (uint32_t index : indices) {
        CHECK(gs_splat_ref_can_encode(index));
        for (uint32_t degree = 0; degree <= 7; degree++) {
            uint32_t encoded = gs_pack_splat_ref_atlas_index(index, degree);
            CHECK(gs_splat_ref_atlas_index(encoded) == index);
            CHECK(gs_splat_ref_sh_limit(encoded) == MIN(degree, 4u));
        }
    }
    CHECK_FALSE(gs_splat_ref_can_encode(GS_SPLAT_REF_ATLAS_INDEX_MASK + 1u));
    CHECK(gs_pack_splat_ref_atlas_index(GS_SPLAT_REF_ATLAS_INDEX_MASK + 1u, 4u) == UINT32_MAX);
}

TEST_CASE("[GaussianSplatting][SHEncoding] Amortized SH cache only serves references at the full configured degree") {
    // PR #1205 review: the cache is keyed per physical Gaussian, shared by every instance.
    // A reference whose per-instance limit is below the configured degree must bypass it.
    using namespace gs_splat_ref;
    for (uint32_t band = 0; band <= 4; band++) {
        for (uint32_t limit = 0; limit <= 4; limit++) {
            CHECK(gs_sh_cache_allowed(limit, band) == (limit >= band));
        }
    }
    // Two instances of one Gaussian at LOD 0 and LOD 2 under SH3 with per-LOD reduction:
    // only the LOD 0 reference may use the shared cache.
    const uint32_t policy = gs_pack_instance_sh_policy(3u, true);
    CHECK(gs_sh_cache_allowed(MIN(4u, gs_instance_sh_limit(policy, 0u)), 3u));
    CHECK_FALSE(gs_sh_cache_allowed(MIN(4u, gs_instance_sh_limit(policy, 2u)), 3u));
}

TEST_CASE("[GaussianSplatting][SHEncoding] Amortized SH cache serves content stored below the configured band") {
    // #1678: tile_binning.glsl decides with min(configured band, gs_sh_stored_band()). Comparing
    // against the configured band alone kept every SH3 Gaussian out of the cache at bands 4.
    using GSProductionSHBasis::gs_sh_stored_band;
    using gs_splat_ref::gs_sh_cache_allowed;
    // Terms evaluate_sh_with_bands() reads at a band: the first-order prefix from band 1,
    // higher terms from band 2, capped at 5 / 12 / 21 for bands 2 / 3 / 4.
    auto terms_read = [](uint32_t p_first, uint32_t p_high, uint32_t p_band) {
        const uint32_t cap = p_band == 2u ? 5u : (p_band == 3u ? 12u : 21u);
        return (p_band >= 1u ? MIN(p_first, 3u) : 0u) + (p_band >= 2u ? MIN(p_high, cap) : 0u);
    };
    struct Stored {
        uint32_t first, high, degree;
    };
    // Compact layouts as the packers write them: degree d stores 3 first-order and d^2 + 2d - 3 higher terms.
    const Stored stored[] = { { 0u, 0u, 0u }, { 3u, 0u, 1u }, { 3u, 5u, 2u }, { 3u, 12u, 3u }, { 3u, 21u, 4u } };
    for (const Stored &s : stored) {
        const uint32_t encoded = s.first + s.high;
        CHECK(gs_sh_stored_band(s.first, s.high, encoded, 1u) == s.degree);
        CHECK(gs_sh_stored_band(s.first, s.high, encoded, 0u) == 0u);
        // The stored band is the lowest band that reads every stored term, so the colour is the
        // same at every band from it up. The basis entries it reads do not depend on the band.
        for (uint32_t band = 0; band <= 4; band++) {
            CHECK((terms_read(s.first, s.high, band) == encoded) == (band >= s.degree));
        }
        Vector3 dir = Vector3(0.3f, -0.5f, 0.81f).normalized();
        float at_stored[25];
        float at_four[25];
        GSProductionSHBasis::gs_compute_real_sh_basis(dir, s.degree, at_stored);
        GSProductionSHBasis::gs_compute_real_sh_basis(dir, 4u, at_four);
        for (uint32_t i = 0; i < (s.degree + 1u) * (s.degree + 1u); i++) {
            CHECK(at_stored[i] == at_four[i]);
        }
    }
    // SH3 content at bands 4, no instance reduction: reference limit 3 (the chunk's degree).
    CHECK(gs_sh_cache_allowed(3u, MIN(4u, gs_sh_stored_band(3u, 12u, 15u, 1u))));
    CHECK_FALSE(gs_sh_cache_allowed(3u, 4u)); // The old gate.
    // Mixed degrees in one cache, each entry per Gaussian: SH1 and SH0 content is served too.
    CHECK(gs_sh_cache_allowed(1u, MIN(4u, gs_sh_stored_band(3u, 0u, 3u, 1u))));
    CHECK(gs_sh_cache_allowed(0u, MIN(4u, gs_sh_stored_band(0u, 0u, 0u, 1u))));
    // A reference reduced below what the Gaussian stores still bypasses the shared entry:
    // SH4 content referenced at 3, SH3 content referenced at 1 (per-LOD reduction at LOD 2).
    CHECK_FALSE(gs_sh_cache_allowed(3u, MIN(4u, gs_sh_stored_band(3u, 21u, 24u, 1u))));
    const uint32_t policy = gs_splat_ref::gs_pack_instance_sh_policy(3u, true);
    CHECK_FALSE(gs_sh_cache_allowed(MIN(3u, gs_splat_ref::gs_instance_sh_limit(policy, 2u)), MIN(3u, gs_sh_stored_band(3u, 12u, 15u, 1u))));
    // At bands 2 the SH3 Gaussian evaluates two bands: a reference limited to 2 shares the entry.
    CHECK(gs_sh_cache_allowed(2u, MIN(2u, gs_sh_stored_band(3u, 12u, 15u, 1u))));
}

// #1054 / docs/architecture/adr-splat-colour-encoding.md (option E, evidence item 1).
// SH coefficients are signed. Both GPU packers now store each coefficient triplet as three
// 10-bit two's-complement integers scaled by one per-splat magnitude in the sh_dc.w lane.
// These cases pack through the production packers and decode through
// gs_decode_sh_snorm10(), the C++ mirror of the GLSL decode_sh_snorm10() that
// tests/ci/check_gaussian_layout_sync.py pins to the shader. The bound checked is the
// encoding's stated worst case: |decoded - original| <= scale / (2 * 511) per component.
//
// Before the fix every negative channel was clamped to 0 by the unsigned RGB9E5 packer, so
// the sign assertions below are the defect's reproduction; the bound assertions pin precision.

namespace TestSHEncoding {

inline Gaussian make_sh_gaussian(const Vector3 &p_c0, const Vector3 &p_c1, const Vector3 &p_c2) {
	Gaussian g;
	g.position = Vector3(0.5f, 0.5f, 0.5f);
	g.opacity = 1.0f;
	g.scale = Vector3(0.1f, 0.1f, 0.1f);
	g.area = 1.0f;
	g.rotation = Quaternion();
	g.sh_dc = Color(0.1f, -0.2f, 0.3f, 1.0f);
	g.sh_1[0] = p_c0;
	g.sh_1[1] = p_c1;
	g.sh_1[2] = p_c2;
	g.normal = Vector3(0.0f, 1.0f, 0.0f);
	g.stroke_age = 0.0f;
	g.brush_axes = Vector2();
	g.painterly_meta = 0u;
	g.render_meta = 0u;
	return g;
}

inline ChunkQuantizationInfo make_unit_chunk() {
	ChunkQuantizationInfo info;
	info.position_min = Vector3();
	info.position_max = Vector3(1, 1, 1);
	info.position_range = Vector3(1, 1, 1);
	info.scale_min = Vector3();
	info.scale_max = Vector3(1, 1, 1);
	info.scale_range = Vector3(1, 1, 1);
	info.position_bits = 16;
	info.scale_bits = 12;
	info.scales_quantized = false;
	return info;
}

inline float max_abs_component(const Vector3 *p_coeffs, uint32_t p_count) {
	float m = 0.0f;
	for (uint32_t i = 0; i < p_count; i++) {
		m = MAX(m, MAX(Math::abs(p_coeffs[i].x), MAX(Math::abs(p_coeffs[i].y), Math::abs(p_coeffs[i].z))));
	}
	return m;
}

// Checks every decoded coefficient against the original within the SNORM10 bound, and that
// the sign of every component larger than one quantization step survives.
inline void check_round_trip(const Vector3 *p_expected, const uint32_t *p_words, uint32_t p_count, float p_scale,
		const char *p_label) {
	const float bound = p_scale / (2.0f * float(GS_SH_SNORM10_MAX)) + p_scale * 1e-6f + 1e-7f;
	const float step = p_scale / float(GS_SH_SNORM10_MAX);
	for (uint32_t i = 0; i < p_count; i++) {
		const Vector3 decoded = gs_decode_sh_snorm10(p_words[i], p_scale);
		for (int axis = 0; axis < 3; axis++) {
			const float want = p_expected[i][axis];
			const float got = decoded[axis];
			CHECK_MESSAGE(Math::abs(got - want) <= bound,
					vformat("%s: coefficient %d axis %d decoded %f, expected %f (bound %f)", p_label, i, axis, got, want, bound));
			if (Math::abs(want) > step) {
				CHECK_MESSAGE((got < 0.0f) == (want < 0.0f),
						vformat("%s: coefficient %d axis %d lost its sign (%f -> %f)", p_label, i, axis, want, got));
			}
		}
	}
}

} // namespace TestSHEncoding

TEST_CASE("[GaussianSplatting][SHEncoding] Packed partial SH prefixes retain higher-term colours") {
    const Vector3 dir = Vector3(1, -2, 3).normalized();
    const Vector3 first_terms[3] = { Vector3(0.2, -0.1, 0.3), Vector3(-0.4, 0.2, 0.1), Vector3(0.1, 0.3, -0.2) };
    const Vector3 high_terms[5] = { Vector3(-0.2, 0.3, 0.1), Vector3(0.4, -0.1, 0.2), Vector3(0.1, 0.2, -0.3), Vector3(-0.1, -0.4, 0.2), Vector3(0.3, 0.1, -0.2) };
    const Gaussian g = TestSHEncoding::make_sh_gaussian(first_terms[0], first_terms[1], first_terms[2]);
    for (uint32_t stored_first = 0; stored_first <= 3; stored_first++) {
        PackedGaussian packed = {};
        SHCompressionMetrics metrics;
        pack_gaussian(g, packed, metrics, high_terms, stored_first, 5);
        for (uint32_t visible_words = 0; visible_words <= stored_first + 5; visible_words++) {
            const uint32_t first = GSProductionSHBasis::gs_sh_first_count(stored_first, visible_words);
            const uint32_t high = GSProductionSHBasis::gs_sh_high_count(5, stored_first, visible_words);
            float basis[25];
            GSProductionSHBasis::gs_compute_real_sh_basis(dir, 2, basis);
            Vector3 decoded, expected;
            double error_bound = 1e-5;
            for (uint32_t i = 0; i < first; i++) {
                decoded += gs_decode_sh_snorm10(packed.sh.encoded[i], packed.sh.dc[3])*basis[1+i];
                expected += first_terms[i]*GSReferenceSHBasis::real_sh(1, int(i)-1, dir);
                error_bound += std::abs(double(basis[1+i]))*packed.sh.dc[3]/511.0;
            }
            for (uint32_t i = 0; i < high; i++) {
                decoded += gs_decode_sh_snorm10(packed.sh.encoded[first+i], packed.sh.dc[3])*basis[4+i];
                expected += high_terms[i]*GSReferenceSHBasis::real_sh(2, int(i)-2, dir);
                error_bound += std::abs(double(basis[4+i]))*packed.sh.dc[3]/511.0;
            }
            CAPTURE(stored_first);
            CAPTURE(visible_words);
            CHECK(std::abs(double(decoded.x - expected.x)) <= error_bound);
            CHECK(std::abs(double(decoded.y - expected.y)) <= error_bound);
            CHECK(std::abs(double(decoded.z - expected.z)) <= error_bound);
        }
    }
}

TEST_CASE("[GaussianSplatting][SHEncoding] Quantized partial prefixes retain the even higher-term basis") {
    const Gaussian gaussian = TestSHEncoding::make_sh_gaussian(Vector3(), Vector3(), Vector3());
    Vector3 higher[8] = {};
    higher[0] = Vector3(0.4f, -0.3f, 0.2f);
    const Vector3 direction = Vector3(0.3f, 0.4f, -std::sqrt(0.75f));
    for (uint32_t first : { 0u, 1u, 2u, 3u }) {
        LocalVector<Gaussian> gaussians;
        gaussians.push_back(gaussian);
        LocalVector<Vector3> higher_payload;
        for (const Vector3 &coefficient : higher) {
            higher_payload.push_back(coefficient);
        }
        Ref<GaussianData> payload;
        payload.instantiate();
        payload->set_gaussian_payload(gaussians, higher_payload, first, 8, false, false);
        CHECK_EQ(payload->get_sh_degree(), 2u);

        PackedGaussian normal = {};
        PackedGaussianQuantized quantized = {};
        SHCompressionMetrics normal_metrics, quantized_metrics;
        pack_gaussian(gaussian, normal, normal_metrics, higher, first, 8);
        pack_gaussian_quantized(gaussian, TestSHEncoding::make_unit_chunk(), 0,
                quantized, quantized_metrics, higher, first, 8);
        CHECK_EQ(normal_metrics.coefficient_count, first + 8);
        CHECK_EQ(quantized_metrics.coefficient_count, first + 8);
        // This is the fixed quantized decoder ABI, independently of the host's selection order.
        for (uint32_t word = 0; word < 3; word++) {
            CHECK_EQ(quantized.sh_encoded[word], 0u);
        }
        CHECK(Math::abs(gs_decode_sh_snorm10(quantized.sh_encoded[3], quantized.sh_dc[3]).x - higher[0].x) < 1e-6f);

        Vector3 forward_quantized;
        for (float sign : { 1.0f, -1.0f }) {
            const Vector3 dir = direction * sign;
            float basis[25];
            GSProductionSHBasis::gs_compute_real_sh_basis(dir, 2, basis);
            const Vector3 expected = higher[0] * GSReferenceSHBasis::real_sh(2, -2, dir);
            Vector3 quantized_colour, normal_colour;
            double quantization_bound = 1e-5;
            for (uint32_t word = 0; word < 24; word++) {
                quantized_colour += gs_decode_sh_snorm10(quantized.sh_encoded[word], quantized.sh_dc[3]) * basis[1 + word];
                quantization_bound += std::abs(double(basis[1 + word])) * quantized.sh_dc[3] / 511.0;
            }
            for (uint32_t word = 0; word < first; word++) {
                normal_colour += gs_decode_sh_snorm10(normal.sh.encoded[word], normal.sh.dc[3]) * basis[1 + word];
            }
            for (uint32_t word = 0; word < 8; word++) {
                normal_colour += gs_decode_sh_snorm10(normal.sh.encoded[first + word], normal.sh.dc[3]) * basis[4 + word];
            }
            CAPTURE(first);
            CAPTURE(sign);
            for (int axis = 0; axis < 3; axis++) {
                CHECK(std::abs(double(normal_colour[axis] - expected[axis])) <= quantization_bound);
                CHECK(std::abs(double(quantized_colour[axis] - expected[axis])) <= quantization_bound);
            }
            if (sign > 0.0f) {
                forward_quantized = quantized_colour;
            } else {
                for (int axis = 0; axis < 3; axis++) {
                    CHECK(std::abs(double(quantized_colour[axis] - forward_quantized[axis])) <= 2 * quantization_bound);
                }
            }
        }
    }
}

TEST_CASE("[GaussianSplatting][SHEncoding] Quantized partial prefixes count retained coefficients rather than holes") {
    struct Selection {
        uint32_t first, higher, limit, retained_first, retained_higher;
    };
    const Selection cases[] = {
        { 0, 8, 0, 0, 0 }, { 0, 8, 1, 0, 1 }, { 0, 8, 2, 0, 2 },
        { 0, 8, 3, 0, 3 }, { 0, 8, 4, 0, 4 }, { 0, 8, 8, 0, 8 },
        { 1, 8, 0, 0, 0 }, { 1, 8, 1, 1, 0 }, { 1, 8, 2, 1, 1 },
        { 1, 8, 3, 1, 2 }, { 1, 8, 4, 1, 3 }, { 1, 8, 8, 1, 7 },
        { 2, 8, 1, 1, 0 }, { 2, 8, 2, 2, 0 }, { 2, 8, 3, 2, 1 },
        { 2, 8, 4, 2, 2 }, { 2, 8, 8, 2, 6 }, { 2, 8, 24, 2, 8 },
        { 0, 22, 24, 0, 21 }, { 1, 22, 24, 1, 21 }, { 2, 22, 24, 2, 21 },
        { 3, 22, 24, 3, 21 }, { 0, 22, UINT32_MAX, 0, 21 },
        { 3, 22, UINT32_MAX, 3, 21 }, { 2, 0, 24, 2, 0 }
    };
    const Vector3 first_coefficients[3] = { Vector3(0.1f, -0.2f, 0.3f), Vector3(-0.4f, 0.2f, 0.1f), Vector3(0.2f, 0.3f, -0.1f) };
    const Gaussian gaussian = TestSHEncoding::make_sh_gaussian(first_coefficients[0], first_coefficients[1], first_coefficients[2]);
    Vector3 higher[22];
    for (uint32_t term = 0; term < 21; term++) {
        higher[term] = Vector3(float(term + 1) / 32.0f, -float(term + 2) / 64.0f, float(21 - term) / 48.0f);
    }
    higher[21] = Vector3(1000, -2000, 3000); // A term beyond SH4 must not affect the retained scale.
    for (const Selection &selection : cases) {
        PackedGaussianQuantized packed;
        memset(&packed, 0xA5, sizeof(packed));
        SHCompressionMetrics metrics;
        pack_gaussian_quantized(gaussian, TestSHEncoding::make_unit_chunk(), 0, packed, metrics,
                higher, selection.first, selection.higher, selection.limit);
        Vector3 expected[24] = {};
        for (uint32_t term = 0; term < selection.retained_first; term++) {
            expected[term] = first_coefficients[term];
        }
        for (uint32_t term = 0; term < selection.retained_higher; term++) {
            expected[3 + term] = higher[term];
        }
        CAPTURE(selection.first);
        CAPTURE(selection.higher);
        CAPTURE(selection.limit);
        CHECK_EQ(metrics.coefficient_count, selection.retained_first + selection.retained_higher);
        CHECK(packed.sh_dc[3] == doctest::Approx(TestSHEncoding::max_abs_component(expected, 24)));
        TestSHEncoding::check_round_trip(expected, packed.sh_encoded, 24, packed.sh_dc[3], "fixed quantized prefix");
        for (uint32_t word = selection.retained_first; word < 3; word++) {
            CHECK_EQ(packed.sh_encoded[word], 0u);
        }
        for (uint32_t word = 3 + selection.retained_higher; word < 24; word++) {
            CHECK_EQ(packed.sh_encoded[word], 0u);
        }
        CHECK_EQ(packed.semantic, 0u);
        CHECK_EQ(packed._tail_padding, 0u);
    }
    PackedGaussianQuantized missing_higher = {};
    SHCompressionMetrics missing_metrics;
    pack_gaussian_quantized(gaussian, TestSHEncoding::make_unit_chunk(), 0, missing_higher,
            missing_metrics, nullptr, 1, 8, 3);
    CHECK_EQ(missing_metrics.coefficient_count, 3u);
    CHECK(missing_higher.sh_dc[3] == doctest::Approx(0.3f));
    for (uint32_t word = 1; word < 24; word++) {
        CHECK_EQ(missing_higher.sh_encoded[word], 0u);
    }
}

TEST_CASE("[GaussianSplatting][SHEncoding] Negative band-1 SH survives the unquantized packer (#1054 reproduction)") {
	// The audit probe's splat: before the fix sh_1[0] decoded as (0, 0.2, 0).
	const Gaussian g = TestSHEncoding::make_sh_gaussian(Vector3(-0.3f, 0.2f, -0.1f), Vector3(), Vector3());
	PackedGaussian packed = {};
	SHCompressionMetrics metrics;
	pack_gaussian(g, packed, metrics, nullptr, 3, 0);

	CHECK(gs_get_sh_encoding(packed.sh_metadata) == GS_SH_ENCODING_SNORM10_SPLAT_SCALE);
	CHECK(packed.sh.dc[3] == doctest::Approx(0.3f)); // per-splat scale = largest |component|
	const Vector3 decoded = gs_decode_sh_snorm10(packed.sh.encoded[0], packed.sh.dc[3]);
	CHECK(decoded.x < -0.29f);
	CHECK(decoded.y > 0.19f);
	CHECK(decoded.z < -0.09f);
}

TEST_CASE("[GaussianSplatting][SHEncoding] Negative band-1 SH survives the quantized packer (#1054 reproduction)") {
	const Gaussian g = TestSHEncoding::make_sh_gaussian(Vector3(-0.3f, 0.2f, -0.1f), Vector3(), Vector3());
	PackedGaussianQuantized packed = {};
	SHCompressionMetrics metrics;
	pack_gaussian_quantized(g, TestSHEncoding::make_unit_chunk(), 0, packed, metrics, nullptr, 3, 0);

	CHECK(packed.sh_dc[3] == doctest::Approx(0.3f));
	const Vector3 decoded = gs_decode_sh_snorm10(packed.sh_encoded[0], packed.sh_dc[3]);
	CHECK(decoded.x < -0.29f);
	CHECK(decoded.y > 0.19f);
	CHECK(decoded.z < -0.09f);
}

TEST_CASE("[GaussianSplatting][SHEncoding] Round-trip within scale/1022 for negative, positive, mixed, tiny and large coefficients") {
	struct Case {
		const char *label;
		Vector3 first[3];
		Vector3 high[9];
	};
	const Case cases[] = {
		{ "all negative", { Vector3(-0.4f, -0.2f, -0.05f), Vector3(-0.1f, -0.3f, -0.2f), Vector3(-0.01f, -0.02f, -0.03f) },
				{ Vector3(-0.2f, -0.1f, -0.3f), Vector3(-0.05f, -0.06f, -0.07f), Vector3(-0.3f, -0.3f, -0.3f), Vector3(-0.001f, -0.002f, -0.003f),
						Vector3(-0.15f, -0.25f, -0.35f), Vector3(-0.4f, -0.1f, -0.2f), Vector3(-0.08f, -0.09f, -0.1f), Vector3(-0.2f, -0.2f, -0.2f),
						Vector3(-0.33f, -0.11f, -0.22f) } },
		{ "all positive", { Vector3(0.4f, 0.2f, 0.05f), Vector3(0.1f, 0.3f, 0.2f), Vector3(0.01f, 0.02f, 0.03f) },
				{ Vector3(0.2f, 0.1f, 0.3f), Vector3(0.05f, 0.06f, 0.07f), Vector3(0.3f, 0.3f, 0.3f), Vector3(0.001f, 0.002f, 0.003f),
						Vector3(0.15f, 0.25f, 0.35f), Vector3(0.4f, 0.1f, 0.2f), Vector3(0.08f, 0.09f, 0.1f), Vector3(0.2f, 0.2f, 0.2f),
						Vector3(0.33f, 0.11f, 0.22f) } },
		{ "mixed sign", { Vector3(-0.4f, 0.2f, -0.05f), Vector3(0.1f, -0.3f, 0.2f), Vector3(-0.01f, 0.02f, -0.03f) },
				{ Vector3(0.2f, -0.1f, 0.3f), Vector3(-0.05f, 0.06f, -0.07f), Vector3(0.3f, -0.3f, 0.3f), Vector3(-0.001f, 0.002f, -0.003f),
						Vector3(0.15f, -0.25f, 0.35f), Vector3(-0.4f, 0.1f, -0.2f), Vector3(0.08f, -0.09f, 0.1f), Vector3(-0.2f, 0.2f, -0.2f),
						Vector3(0.33f, -0.11f, 0.22f) } },
		{ "tiny", { Vector3(1e-4f, -1e-4f, 5e-5f), Vector3(-2e-5f, 3e-5f, -1e-4f), Vector3() },
				{ Vector3(-1e-4f, 1e-4f, 0.0f), Vector3(), Vector3(), Vector3(), Vector3(), Vector3(), Vector3(), Vector3(), Vector3() } },
		{ "large", { Vector3(-4.0f, 4.0f, -2.5f), Vector3(3.9f, -3.9f, 0.5f), Vector3(-0.25f, 1.0f, -4.0f) },
				{ Vector3(4.0f, -4.0f, 4.0f), Vector3(-1.0f, 2.0f, -3.0f), Vector3(0.1f, -0.1f, 0.2f), Vector3(-4.0f, -4.0f, -4.0f),
						Vector3(2.0f, 2.0f, -2.0f), Vector3(), Vector3(-0.5f, 0.5f, -0.5f), Vector3(3.0f, -3.0f, 3.0f), Vector3(-2.2f, 1.1f, 3.3f) } },
	};

	for (const Case &c : cases) {
		const Gaussian g = TestSHEncoding::make_sh_gaussian(c.first[0], c.first[1], c.first[2]);

		// Unquantized: 3 first-order + 9 higher-order = all 12 slots.
		PackedGaussian packed = {};
		SHCompressionMetrics metrics;
		pack_gaussian(g, packed, metrics, c.high, 3, 9);
		Vector3 expected[12];
		for (int i = 0; i < 3; i++) {
			expected[i] = c.first[i];
		}
		for (int i = 0; i < 9; i++) {
			expected[3 + i] = c.high[i];
		}
		CHECK(gs_get_sh_encoding(packed.sh_metadata) == GS_SH_ENCODING_SNORM10_SPLAT_SCALE);
		CHECK(packed.sh.dc[3] == TestSHEncoding::max_abs_component(expected, 12));
		uint32_t words[12];
		for (int i = 0; i < 12; i++) {
			words[i] = packed.sh.encoded[i];
			CHECK_MESSAGE((words[i] >> 30u) == 0u, "bits 30-31 of an SH word must stay zero");
		}
		TestSHEncoding::check_round_trip(expected, words, 12, packed.sh.dc[3], c.label);
		// The DC colour lanes stay FP32 and untouched.
		CHECK(packed.sh.dc[0] == g.sh_dc.r);
		CHECK(packed.sh.dc[1] == g.sh_dc.g);
		CHECK(packed.sh.dc[2] == g.sh_dc.b);

		// Quantized: the same 12 authored terms survive; remaining slots are zero.
		// Scale covers every stored coefficient.
		PackedGaussianQuantized quantized = {};
		SHCompressionMetrics qmetrics;
		pack_gaussian_quantized(g, TestSHEncoding::make_unit_chunk(), 0, quantized, qmetrics, c.high, 3, 9);
		CHECK(quantized.sh_dc[3] == TestSHEncoding::max_abs_component(expected, 12));
		TestSHEncoding::check_round_trip(expected, quantized.sh_encoded, 12, quantized.sh_dc[3], c.label);
	}
}

TEST_CASE("[GaussianSplatting][SHEncoding] Scale covers exactly the stored coefficients (coefficient_limit)") {
	// A large coefficient beyond the slot limit must not coarsen the stored ones.
	const Gaussian g = TestSHEncoding::make_sh_gaussian(Vector3(-0.1f, 0.05f, 0.02f), Vector3(0.03f, -0.04f, 0.01f), Vector3());
	const Vector3 high[1] = { Vector3(100.0f, -100.0f, 100.0f) };
	PackedGaussian packed = {};
	SHCompressionMetrics metrics;
	pack_gaussian(g, packed, metrics, high, 3, 1, /*coefficient_limit=*/2);
	CHECK(((packed.sh_metadata & GS_SH_METADATA_ENCODED_COUNT_MASK) >> 16u) == 2u);
	CHECK(packed.sh.dc[3] == doctest::Approx(0.1f));
	const Vector3 expected[2] = { g.sh_1[0], g.sh_1[1] };
	uint32_t words[2] = { packed.sh.encoded[0], packed.sh.encoded[1] };
	TestSHEncoding::check_round_trip(expected, words, 2, packed.sh.dc[3], "coefficient_limit");
	CHECK(packed.sh.encoded[2] == 0u);
}

TEST_CASE("[GaussianSplatting][SHEncoding] All-zero and non-finite coefficients encode to zero words with a finite scale") {
	{
		const Gaussian g = TestSHEncoding::make_sh_gaussian(Vector3(), Vector3(), Vector3());
		PackedGaussian packed = {};
		SHCompressionMetrics metrics;
		pack_gaussian(g, packed, metrics, nullptr, 3, 0);
		CHECK(packed.sh.dc[3] == 0.0f);
		for (int i = 0; i < 3; i++) {
			CHECK(packed.sh.encoded[i] == 0u);
		}
		// A zero word decodes to zero whatever the scale.
		CHECK(gs_decode_sh_snorm10(0u, 0.0f) == Vector3());
		CHECK(gs_decode_sh_snorm10(0u, 3.0f) == Vector3());
	}
	{
		const float inf = std::numeric_limits<float>::infinity();
		const float nan = std::numeric_limits<float>::quiet_NaN();
		const Gaussian g = TestSHEncoding::make_sh_gaussian(Vector3(nan, -0.2f, inf), Vector3(0.1f, -inf, 0.0f), Vector3());
		PackedGaussianQuantized packed = {};
		SHCompressionMetrics metrics;
		pack_gaussian_quantized(g, TestSHEncoding::make_unit_chunk(), 0, packed, metrics, nullptr, 3, 0);
		CHECK(Math::is_finite(packed.sh_dc[3]));
		CHECK(packed.sh_dc[3] == doctest::Approx(0.2f)); // non-finite components count as 0
		const Vector3 c0 = gs_decode_sh_snorm10(packed.sh_encoded[0], packed.sh_dc[3]);
		CHECK(c0.x == 0.0f);
		CHECK(c0.y == doctest::Approx(-0.2f));
		CHECK(c0.z == 0.0f);
	}
}

// #1158: the drop used to be invisible; the packers count it in SHCompressionMetrics and the
// asset-level callers warn once per asset and layout. Since the full SH0-4 storage (#1200)
// both layouts hold 24 non-DC slots, so every supported payload (SH0-4: at most 3 + 21) fits
// and only an over-capacity caller-supplied count is dropped.
TEST_CASE("[GaussianSplatting][SHEncoding] Coefficients the GPU layout cannot store are counted and warned once per asset (#1158)") {
	// Per-splat drop count: first-order clamped to 3, plus the higher-order count, minus 24 slots.
	CHECK(gs_sh_layout_dropped_coefficients(3, 12, false) == 0u); // degree 3 fits both layouts
	CHECK(gs_sh_layout_dropped_coefficients(3, 12, true) == 0u);
	CHECK(gs_sh_layout_dropped_coefficients(3, 21, false) == 0u); // degree 4 fits both layouts
	CHECK(gs_sh_layout_dropped_coefficients(3, 21, true) == 0u);
	CHECK(gs_sh_layout_dropped_coefficients(3, 22, false) == 1u); // one past capacity
	CHECK(gs_sh_layout_dropped_coefficients(3, 23, true) == 2u);
	CHECK(gs_sh_layout_dropped_coefficients(0, 0, false) == 0u); // DC only
	CHECK(gs_sh_layout_dropped_coefficients(7, 22, false) == 1u); // first-order count clamps to 3
	CHECK(gs_sh_layout_dropped_coefficients(3, UINT32_MAX, false) == UINT32_MAX - 21u); // no wrap

	const Gaussian g = TestSHEncoding::make_sh_gaussian(Vector3(0.1f, -0.1f, 0.05f), Vector3(-0.02f, 0.03f, 0.0f), Vector3(0.01f, 0.0f, -0.01f));
	Vector3 high[21];
	for (int i = 0; i < 21; i++) {
		high[i] = Vector3(0.01f * float(i + 1), -0.005f * float(i), 0.002f);
	}

	// Two degree-4 splats through each production packer: every coefficient is stored.
	SHCompressionMetrics metrics;
	PackedGaussian packed[2] = {};
	pack_gaussian(g, packed[0], metrics, high, 3, 21);
	pack_gaussian(g, packed[1], metrics, high, 3, 21);
	CHECK(metrics.coefficient_count == 48u);
	CHECK(metrics.dropped_coefficient_count == 0u);
	CHECK(((packed[0].sh_metadata & GS_SH_METADATA_HIGH_ORDER_MASK) >> 8u) == 21u);

	SHCompressionMetrics qmetrics;
	PackedGaussianQuantized quantized[2] = {};
	pack_gaussian_quantized(g, TestSHEncoding::make_unit_chunk(), 0, quantized[0], qmetrics, high, 3, 21);
	pack_gaussian_quantized(g, TestSHEncoding::make_unit_chunk(), 0, quantized[1], qmetrics, high, 3, 21);
	CHECK(qmetrics.coefficient_count == 48u);
	CHECK(qmetrics.dropped_coefficient_count == 0u);

	// A caller's narrower coefficient_limit is deliberate and not counted as a layout drop.
	SHCompressionMetrics limited;
	PackedGaussian packed_limited = {};
	pack_gaussian(g, packed_limited, limited, high, 3, 5, /*coefficient_limit=*/4);
	CHECK(limited.coefficient_count == 4u);
	CHECK(limited.dropped_coefficient_count == 0u);

	// Warn once per (asset, layout); never for an asset that fits. The keys are test-only
	// values, not live ObjectIDs.
	const uint64_t asset_a = 0xF1158A0000000001ull;
	const uint64_t asset_b = 0xF1158B0000000002ull;
	ERR_PRINT_OFF;
	CHECK(gs_warn_sh_layout_truncation_once(asset_a, "test_asset_a", 3, 22, false));
	CHECK_FALSE(gs_warn_sh_layout_truncation_once(asset_a, "test_asset_a", 3, 22, false));
	CHECK(gs_warn_sh_layout_truncation_once(asset_a, "test_asset_a", 3, 22, true));
	CHECK_FALSE(gs_warn_sh_layout_truncation_once(asset_a, "test_asset_a", 3, 22, true));
	CHECK_FALSE(gs_warn_sh_layout_truncation_once(asset_b, "test_asset_b", 3, 21, false));
	CHECK_FALSE(gs_warn_sh_layout_truncation_once(asset_b, "test_asset_b", 3, 21, true));
	ERR_PRINT_ON;
}

TEST_CASE("[GaussianSplatting][SHEncoding] Encoding ids: SNORM10 is new and the retired RGB9E5 id is not reused") {
	CHECK(GS_SH_ENCODING_SNORM10_SPLAT_SCALE != GS_SH_ENCODING_RGB9E5);
	CHECK(GS_SH_ENCODING_SNORM10_SPLAT_SCALE != 0u); // 0 means "no SH" to the shader
	CHECK(GS_SH_ENCODING_SNORM10_SPLAT_SCALE <= 0x7Fu); // fits the 7-bit metadata field
	// The decoder mirror's extremes: +-511 steps map to +-scale exactly.
	CHECK(gs_decode_sh_snorm10(0x1FFu, 2.0f).x == doctest::Approx(2.0f));
	CHECK(gs_decode_sh_snorm10(0x201u, 2.0f).x == doctest::Approx(-2.0f)); // -511 in 10-bit two's complement
}


// ---------------------------------------------------------------------------------------------
// GPU readback (ADR evidence item 2; #1054 signed storage + #1063 view direction). One opaque
// splat is rendered with a single band-1 coefficient in the red channel and compared with the
// REFERENCE formula (Inria 3DGS computeColorFromSH): delta_red = c * basis_k(dir), where
// dir = normalize(splat - camera) and basis = (-SH_C1*y, SH_C1*z, -SH_C1*x) for slots 0/1/2.
// Before #1054 a negative c rendered exactly like c = 0; before #1063 every band-1 delta had the
// opposite sign. The red channel is sampled at the splat's measured coverage centroid (robust to
// the readback's row order). Tagged [SceneTree][RequiresGPU] (RendererSceneTree GPU batch);
// FAILs, never skips, when the harness does not provide the GPU environment it promises.
// ---------------------------------------------------------------------------------------------
namespace TestSHEncoding {

static constexpr float REF_SH_C1 = 0.4886025119029199f;

inline RID create_readback_texture(RenderingDevice *p_rd, const Vector2i &p_size) {
	RD::TextureFormat format;
	format.format = RD::DATA_FORMAT_R8G8B8A8_UNORM;
	format.width = p_size.x;
	format.height = p_size.y;
	format.depth = 1;
	format.array_layers = 1;
	format.mipmaps = 1;
	format.samples = RD::TEXTURE_SAMPLES_1;
	format.usage_bits = RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT | RD::TEXTURE_USAGE_CAN_COPY_TO_BIT |
			RD::TEXTURE_USAGE_STORAGE_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT;
	return p_rd->texture_create(format, RD::TextureView());
}

// One opaque splat at p_position with band-1 red coefficients p_band1 (slot k in component k),
// DC at mid grey. Red carries the coefficient under test. Slot 2's green coefficient only keeps
// band 1 complete: GaussianData derives sh_degree from the highest non-zero band-1 slot, and the
// quantized route gates bands by it (ChunkMetaGPU.sh_limit), so a lone slot-0 or slot-1
// coefficient would otherwise render as DC only on that route. Red is unaffected.
inline Ref<GaussianData> make_band1_splat(const Vector3 &p_position, const Vector3 &p_band1) {
	LocalVector<Gaussian> gaussians;
	gaussians.resize(1);
	Gaussian &g = gaussians[0];
	g = Gaussian{};
	g.position = p_position;
	g.scale = Vector3(0.6f, 0.6f, 0.6f);
	g.opacity = 0.995f;
	g.rotation = Quaternion();
	g.normal = Vector3(0.0f, 0.0f, 1.0f);
	g.area = g.scale.x * g.scale.y;
	g.sh_dc = Color(0.0f, 0.0f, 0.0f, 1.0f); // displays as 0.5 grey under the linear DC decode
	g.render_meta = gaussian_set_dc_encoding(0u, GAUSSIAN_DC_ENCODING_LINEAR_RGB);
	g.sh_1[0] = Vector3(p_band1.x, 0.0f, 0.0f);
	g.sh_1[1] = Vector3(p_band1.y, 0.0f, 0.0f);
	g.sh_1[2] = Vector3(p_band1.z, 0.05f, 0.0f);

	Ref<GaussianData> data;
	data.instantiate();
	data->set_gaussians(gaussians);
	return data;
}

// Mean red over the 3x3 pixels around the alpha-coverage centroid of an RGBA8 readback (the
// background is transparent), so the sample is robust to the readback's row order.
inline bool sample_centroid_red(const Vector<uint8_t> &p_pixels, const Vector2i &p_size, float &r_red, String &r_why) {
	if (p_pixels.size() != p_size.x * p_size.y * 4) {
		r_why = vformat("readback returned %d bytes, expected %d", p_pixels.size(), p_size.x * p_size.y * 4);
		return false;
	}
	double sum_w = 0.0, sum_x = 0.0, sum_y = 0.0;
	for (int y = 0; y < p_size.y; y++) {
		for (int x = 0; x < p_size.x; x++) {
			const double a = p_pixels[(y * p_size.x + x) * 4 + 3] / 255.0;
			if (a > 0.5) {
				sum_w += a;
				sum_x += a * x;
				sum_y += a * y;
			}
		}
	}
	if (sum_w < 9.0) {
		r_why = vformat("the splat covers too few opaque pixels (alpha mass %f)", sum_w);
		return false;
	}
	const int cx = int(Math::round(sum_x / sum_w));
	const int cy = int(Math::round(sum_y / sum_w));
	float red = 0.0f;
	for (int dy = -1; dy <= 1; dy++) {
		for (int dx = -1; dx <= 1; dx++) {
			const int x = CLAMP(cx + dx, 0, p_size.x - 1);
			const int y = CLAMP(cy + dy, 0, p_size.y - 1);
			red += p_pixels[(y * p_size.x + x) * 4] / 255.0f;
		}
	}
	r_red = red / 9.0f;
	return true;
}

// Returns centroid red for an explicit payload and camera; rejects invalid degree,
// rendering, readback and actual storage-route premises before testing colour.
// p_view is the view (world-to-camera) matrix.
// PR-11a-2c (one-route ADR section 12.7): the payload is drawn by the one route, as a world scene (case C2b, the
// automatic in-core HLOD tree) or a node scene (case C1, the objects-only bundle) on a present target
// (gs_test_route_render.h), not by a bare renderer's path (b). Every render is a fresh scene and present target on the
// shared renderer; the target's scene depth is cleared to the far plane as a viewport frame's opaque pass clears it
// (#1618). The measured frame is drawn by the active route, and path (b) is not entered after the warm-up.
inline bool render_payload_red(RenderingDevice *p_rd, const Ref<GaussianData> &p_data,
		const Transform3D &p_view, uint32_t p_expected_degree,
		bool p_expect_quantized, float &r_red, String &r_why,
		TestGaussianSplatting::GsRouteCase p_case = TestGaussianSplatting::GsRouteCase::C2B_WORLD) {
	if (p_data->get_sh_degree() != p_expected_degree) {
		r_why = vformat("premise: fixture sh_degree is %d, expected %d (the term under test would be gated off)",
				p_data->get_sh_degree(), p_expected_degree);
		return false;
	}
	const Vector2i resolution(96, 96);
	Projection projection;
	projection.set_perspective(60.0f, 1.0f, 0.1f, 50.0f);
	TestGaussianSplatting::GsTestRouteRender route(p_case, p_data, resolution, p_view.affine_inverse(), projection,
			p_case == TestGaussianSplatting::GsRouteCase::C1_NODE ? "SH payload (C1)" : "SH payload (C2b)");
	if (!route.warm_up(10000000)) {
		r_why = route.get_failure();
		return false;
	}
	const Ref<GaussianSplatRenderer> &renderer = route.get_renderer();
	if (renderer->get_device_state().rd != p_rd) {
		r_why = "premise: the route's renderer draws on another device than the readback";
		return false;
	}
	route.render_frame();
	if (!route.route_drew()) {
		r_why = vformat("the measured frame was not drawn by the active route (reason %s)", renderer->get_resource_state().hlod_reason);
		return false;
	}
	const bool quantized = bool(renderer->get_render_stats().get("raster_feature_quantized_storage", false));
	if (quantized != p_expect_quantized) {
		r_why = vformat("premise: raster_feature_quantized_storage is %s, expected %s (the route under test was not taken)",
				quantized ? "true" : "false", p_expect_quantized ? "true" : "false");
		return false;
	}

	RID target = create_readback_texture(p_rd, resolution);
	if (!target.is_valid()) {
		r_why = "readback texture creation failed";
		return false;
	}
	const bool copied = renderer->copy_final_texture_to_target(target, resolution);
	Vector<uint8_t> pixels;
	if (copied) {
		pixels = p_rd->texture_get_data(target, 0);
	}
	p_rd->free(target);
	route.check_no_path_b();
	if (!copied) {
		r_why = "copy_final_texture_to_target failed";
		return false;
	}
	return sample_centroid_red(pixels, resolution, r_red, r_why);
}

// The existing band-1 fixture retains its camera at the origin looking down -Z.
inline bool render_splat_red(RenderingDevice *p_rd, const Vector3 &p_position, const Vector3 &p_band1,
		bool p_expect_quantized, float &r_red, String &r_why,
		TestGaussianSplatting::GsRouteCase p_case = TestGaussianSplatting::GsRouteCase::C2B_WORLD) {
	return render_payload_red(p_rd, make_band1_splat(p_position, p_band1), Transform3D(), 1,
			p_expect_quantized, r_red, r_why, p_case);
}

inline Ref<GaussianData> make_partial_higher_splat(const Vector3 &p_position, uint32_t p_first, float p_coefficient) {
    LocalVector<Gaussian> gaussians;
    Gaussian gaussian = make_sh_gaussian(Vector3(), Vector3(), Vector3());
    gaussian.position = p_position;
    gaussian.scale = Vector3(0.6f, 0.6f, 0.6f);
    gaussian.opacity = 0.995f;
    gaussian.area = gaussian.scale.x * gaussian.scale.y;
    gaussian.normal = Vector3(0, 0, 1);
    gaussian.sh_dc = Color(0.0f, 0.0f, 0.0f, 1.0f);
    gaussian.render_meta = gaussian_set_dc_encoding(0u, GAUSSIAN_DC_ENCODING_LINEAR_RGB);
    gaussians.push_back(gaussian);
    LocalVector<Vector3> higher;
    higher.resize(8); // With first0..3 this explicitly describes a degree-2 payload.
    for (uint32_t term = 0; term < 8; term++) {
        higher[term] = Vector3();
    }
    higher[0] = Vector3(p_coefficient, 0, 0);
    Ref<GaussianData> data;
    data.instantiate();
    data->set_gaussian_payload(gaussians, higher, p_first, 8, false, false);
    return data;
}

inline bool check_partial_higher_pixels(RenderingDevice *p_rd, uint32_t p_first, bool p_quantized) {
    const Vector3 direction = Vector3(0.3f, 0.4f, -std::sqrt(0.75f));
    float forward_delta = 0.0f;
    for (float sign : { 1.0f, -1.0f }) {
        const Vector3 position = direction * (3.0f * sign);
        // Rotating the camera keeps both opposite world directions centred and in front.
        // render_for_view takes the view (world-to-camera) matrix, so invert the camera pose.
        const Transform3D camera = Transform3D().looking_at(position, Vector3(0, 1, 0)).affine_inverse();
        float baseline = 0.0f, measured = 0.0f;
        String why;
        if (!render_payload_red(p_rd, make_partial_higher_splat(position, p_first, 0.0f), camera, 2,
                    p_quantized, baseline, why)) {
            FAIL(vformat("partial first%d quantized=%s direction%+.0f zero-SH premise: %s",
                    p_first, p_quantized ? "true" : "false", sign, why));
            return false;
        }
        if (!(baseline > 0.4f && baseline < 0.6f)) {
            FAIL(vformat("partial first%d zero-SH colour is not mid grey: %f", p_first, baseline));
            return false;
        }
        if (!render_payload_red(p_rd, make_partial_higher_splat(position, p_first, 0.4f), camera, 2,
                    p_quantized, measured, why)) {
            FAIL(vformat("partial first%d quantized=%s direction%+.0f higher-SH premise: %s",
                    p_first, p_quantized ? "true" : "false", sign, why));
            return false;
        }
        const float expected = float(0.4 * GSReferenceSHBasis::real_sh(2, -2, position.normalized()));
        const float delta = measured - baseline;
        MESSAGE(vformat("partial first%d quantized=%s direction%+.0f: red delta %+f, independent degree-2 reference %+f",
                p_first, p_quantized ? "true" : "false", sign, delta, expected));
        CHECK_MESSAGE(Math::abs(delta - expected) < 0.02f,
                vformat("partial first%d quantized=%s direction%+.0f uses the wrong higher-term basis: delta %+f expected %+f",
                        p_first, p_quantized ? "true" : "false", sign, delta, expected));
        if (sign > 0.0f) {
            forward_delta = delta;
        } else {
            CHECK_MESSAGE(Math::abs(delta - forward_delta) < 0.02f,
                    vformat("partial first%d quantized=%s degree-2 colour must be even under direction reversal",
                            p_first, p_quantized ? "true" : "false"));
        }
    }
    return true;
}

// Reference band-1 basis (Inria forward.cu) for the direction from the camera (origin) to p_pos.
inline Vector3 reference_band1_basis(const Vector3 &p_pos) {
	const Vector3 dir = p_pos.normalized();
	return Vector3(-REF_SH_C1 * dir.y, REF_SH_C1 * dir.z, -REF_SH_C1 * dir.x);
}

inline void check_band1_against_reference(RenderingDevice *p_rd, const Vector3 &p_position, bool p_quantized, const char *p_label,
		TestGaussianSplatting::GsRouteCase p_case = TestGaussianSplatting::GsRouteCase::C2B_WORLD) {
	float red_zero = 0.0f;
	String why;
	if (!render_splat_red(p_rd, p_position, Vector3(), p_quantized, red_zero, why, p_case)) {
		FAIL(vformat("%s zero-SH render: %s", p_label, why));
		return;
	}
	CHECK_MESSAGE(red_zero > 0.4f, vformat("%s premise: zero-SH splat not mid grey (%f)", p_label, red_zero));
	CHECK_MESSAGE(red_zero < 0.6f, vformat("%s premise: zero-SH splat not mid grey (%f)", p_label, red_zero));
	const Vector3 basis = reference_band1_basis(p_position);
	for (int slot = 0; slot < 3; slot++) {
		for (const float c : { -0.4f, 0.4f }) {
			Vector3 band1;
			band1[slot] = c;
			float red = 0.0f;
			if (!render_splat_red(p_rd, p_position, band1, p_quantized, red, why, p_case)) {
				FAIL(vformat("%s slot %d c=%f render: %s", p_label, slot, c, why));
				return;
			}
			const float expected = c * basis[slot];
			const float measured = red - red_zero;
			MESSAGE(vformat("%s slot %d c=%+.2f: measured %+f expected %+f", p_label, slot, c, measured, expected));
			CHECK_MESSAGE(Math::abs(measured - expected) < 0.02f,
					vformat("%s slot %d c=%+.2f: red delta %+f != reference %+f (sign flipped or clamped?)", p_label, slot, c, measured, expected));
		}
	}
}

} // namespace TestSHEncoding

TEST_CASE("[GaussianSplatting][SHRoute][SceneTree][RequiresGPU] Band-1 SH renders the reference colour delta on-axis and off-axis, unquantized and quantized (#1054, #1063)") {
	if (RenderingServer::get_singleton() == nullptr) {
		FAIL("RenderingServer unavailable in a [SceneTree][RequiresGPU] case - the harness is required to provide one");
		return;
	}
	GaussianSplatManager *manager = GaussianSplatManager::get_singleton();
	if (manager == nullptr) {
		FAIL("GaussianSplatManager unavailable - module registration always provides one");
		return;
	}
	RenderingDevice *rd = manager->get_primary_rendering_device();
	if (rd == nullptr) {
		FAIL("RenderingDevice unavailable in a [RequiresGPU] case");
		return;
	}
	const QuantizationConfig saved_quantization = g_quantization_config;
	g_quantization_config.per_chunk_quantization = false;
	TestSHEncoding::check_band1_against_reference(rd, Vector3(0.0f, 0.0f, -3.0f), false, "unquantized on-axis");
	TestSHEncoding::check_band1_against_reference(rd, Vector3(1.2f, 0.9f, -3.0f), false, "unquantized off-axis");
	g_quantization_config.per_chunk_quantization = true;
	TestSHEncoding::check_band1_against_reference(rd, Vector3(1.2f, 0.9f, -3.0f), true, "quantized off-axis");
	g_quantization_config = saved_quantization;
}

#include "../renderer/gpu_record_sizes.h"

TEST_CASE("[GaussianSplatting][SHRoute][SceneTree][RequiresGPU] Partial SH prefixes render the even degree-2 colour in both GPU layouts") {
    if (RenderingServer::get_singleton() == nullptr) {
        FAIL("RenderingServer unavailable in a [SceneTree][RequiresGPU] case");
        return;
    }
    GaussianSplatManager *manager = GaussianSplatManager::get_singleton();
    if (manager == nullptr || manager->get_primary_rendering_device() == nullptr) {
        FAIL("Primary RenderingDevice unavailable in a [SceneTree][RequiresGPU] case");
        return;
    }
    struct SavedConfiguration {
        QuantizationConfig quantization = g_quantization_config;
        SHConfig sh = g_sh_config;
        ~SavedConfiguration() {
            g_quantization_config = quantization;
            g_sh_config = sh;
        }
    } saved_configuration;
    g_sh_config.sh_bands = SH_BAND_2;
    for (bool quantized : { false, true }) {
        g_quantization_config.per_chunk_quantization = quantized;
        for (uint32_t first : { 0u, 1u, 2u, 3u }) {
            if (!TestSHEncoding::check_partial_higher_pixels(manager->get_primary_rendering_device(), first, quantized)) {
                return;
            }
        }
    }
}

// #1618: these colours looked state dependent on the one route: Band-1 quantized was red when it ran alone, and C1
// Band-1 was green alone and red after the PLY case. The cause was the scene depth of the test's present target, never
// cleared before the GS frame (gs_test_present_target.h, clear_scene_depth), which the per-splat scene-depth clip read.
// This case draws both orders in one process with the predicates and tolerances of the cases it repeats. The SH batch
// itself runs PLY, then Band-1, then Partial in one process (run_gpu_harness.py, RouteSHSceneTree).
TEST_CASE("[GaussianSplatting][SHRoute][SceneTree][RequiresGPU] SH colours on the route do not depend on the scenes drawn before (#1618)") {
	if (RenderingServer::get_singleton() == nullptr) {
		FAIL("RenderingServer unavailable in a [SceneTree][RequiresGPU] case");
		return;
	}
	GaussianSplatManager *manager = GaussianSplatManager::get_singleton();
	RenderingDevice *rd = manager ? manager->get_primary_rendering_device() : nullptr;
	if (rd == nullptr) {
		FAIL("Primary RenderingDevice unavailable in a [SceneTree][RequiresGPU] case");
		return;
	}
	const QuantizationConfig saved_quantization = g_quantization_config;
	// Band-1 quantized off-axis first (C2b): red when it ran alone.
	g_quantization_config.per_chunk_quantization = true;
	TestSHEncoding::check_band1_against_reference(rd, Vector3(1.2f, 0.9f, -3.0f), true, "order: first, quantized off-axis (C2b)");
	// The PLY degree-1 quantized case, then Band-1 unquantized off-axis on C1: red in that order.
	TestPLYSHDegreeStride::_check_view_dependent_colour(rd, 1, true);
	g_quantization_config.per_chunk_quantization = false;
	TestSHEncoding::check_band1_against_reference(rd, Vector3(1.2f, 0.9f, -3.0f), false, "order: after PLY, unquantized off-axis (C1)",
			TestGaussianSplatting::GsRouteCase::C1_NODE);
	g_quantization_config = saved_quantization;
}

TEST_CASE("[GaussianSplatting][SHEncoding] GPU byte sizing rejects overflow and covers every aligned upload byte") {
	for (uint32_t count : { 0u, 1u, 2u, 3u, 15u, 16u, 17u, 255u, 256u, 257u }) {
		uint32_t bytes = 0;
		const bool valid = gs_gpu_record_buffer_size(count, sizeof(PackedGaussian), 256, bytes);
		CHECK(valid);
		if (!valid) {
			continue;
		}
		CHECK_EQ(bytes % 256, 0u);
		CHECK(uint64_t(bytes) >= uint64_t(count) * sizeof(PackedGaussian));
		CHECK(uint64_t(bytes) < uint64_t(count) * sizeof(PackedGaussian) + 256);
		const uint32_t scratch_count = gs_gpu_upload_scratch_count(bytes, sizeof(PackedGaussian));
		CHECK(uint64_t(scratch_count) * sizeof(PackedGaussian) >= bytes);
		if (scratch_count > 0) {
			CHECK(uint64_t(scratch_count - 1) * sizeof(PackedGaussian) < bytes);
		}
	}
	for (uint32_t stride : { uint32_t(sizeof(PackedGaussian)), uint32_t(sizeof(PackedGaussian) + sizeof(uint32_t)) }) {
		const uint32_t max_aligned = UINT32_MAX & ~255u;
		const uint32_t largest_count = max_aligned / stride;
		uint32_t bytes = 0;
		CHECK(gs_gpu_record_buffer_size(largest_count, stride, 256, bytes));
		CHECK_FALSE(gs_gpu_record_buffer_size(largest_count + 1, stride, 256, bytes));
		CHECK_EQ(bytes, 0u);
		CHECK_FALSE(gs_gpu_record_buffer_size(25000000, stride, 256, bytes));
		CHECK_FALSE(gs_gpu_record_buffer_size(UINT32_MAX, stride, 256, bytes));
	}
	uint32_t bytes = 123;
	CHECK_FALSE(gs_gpu_record_buffer_size(1, 0, 256, bytes));
	CHECK_FALSE(gs_gpu_record_buffer_size(1, 176, 0, bytes));
	CHECK_FALSE(gs_gpu_record_buffer_size(1, 176, 3, bytes));
	CHECK_EQ(bytes, 0u);
}

TEST_CASE("[GaussianSplatting][SHEncoding] Both GPU layouts preserve every SH0–4 term and zero unused storage") {
	Vector3 expected[24];
	for (uint32_t i = 0; i < 24; i++) {
		expected[i] = Vector3(float(i + 1) / 32.0f, -float(i + 2) / 64.0f, float(24 - i) / 48.0f);
	}
	const Gaussian g = TestSHEncoding::make_sh_gaussian(expected[0], expected[1], expected[2]);
	for (uint32_t degree = 0; degree <= 4; degree++) {
		const uint32_t total = (degree + 1) * (degree + 1) - 1;
		const uint32_t first = MIN(total, 3u);
		const uint32_t high = total - first;
		PackedGaussian normal_a, normal_b;
		PackedGaussianQuantized quant_a, quant_b;
		memset(&normal_a, 0xA5, sizeof(normal_a));
		memset(&normal_b, 0x5A, sizeof(normal_b));
		memset(&quant_a, 0xA5, sizeof(quant_a));
		memset(&quant_b, 0x5A, sizeof(quant_b));
		SHCompressionMetrics metrics_a, metrics_b, qmetrics_a, qmetrics_b;
		pack_gaussian(g, normal_a, metrics_a, expected + 3, first, high);
		pack_gaussian(g, normal_b, metrics_b, expected + 3, first, high);
		pack_gaussian_quantized(g, TestSHEncoding::make_unit_chunk(), 0, quant_a, qmetrics_a, expected + 3, first, high);
		pack_gaussian_quantized(g, TestSHEncoding::make_unit_chunk(), 0, quant_b, qmetrics_b, expected + 3, first, high);
		CHECK_EQ(memcmp(&normal_a, &normal_b, sizeof(normal_a)), 0);
		CHECK_EQ(memcmp(&quant_a, &quant_b, sizeof(quant_a)), 0);
		CHECK_EQ((normal_a.sh_metadata & GS_SH_METADATA_ENCODED_COUNT_MASK) >> 16u, total);
		CHECK_EQ(metrics_a.coefficient_count, total);
		CHECK_EQ(qmetrics_a.coefficient_count, total);
		TestSHEncoding::check_round_trip(expected, normal_a.sh.encoded, total, normal_a.sh.dc[3], "normal SH0–4");
		TestSHEncoding::check_round_trip(expected, quant_a.sh_encoded, total, quant_a.sh_dc[3], "quantized SH0–4");
		for (uint32_t i = total; i < 24; i++) {
			CHECK_EQ(normal_a.sh.encoded[i], 0u);
			CHECK_EQ(quant_a.sh_encoded[i], 0u);
		}
		CHECK_EQ(quant_a.semantic, 0u);
		CHECK_EQ(quant_a._tail_padding, 0u);
	}
}

TEST_CASE("[GaussianSplatting][SHEncoding] SH4 storage respects explicit limits in both layouts") {
	Vector3 high[21];
	for (uint32_t i = 0; i < 21; i++) {
		high[i] = Vector3(float(i + 1), -float(i + 2), float(i + 3));
	}
	const Gaussian g = TestSHEncoding::make_sh_gaussian(Vector3(0.1f, -0.2f, 0.3f), Vector3(), Vector3());
	for (uint32_t limit : { 0u, 3u, 8u, 15u, 24u, UINT32_MAX }) {
		PackedGaussian normal;
		PackedGaussianQuantized quantized;
		SHCompressionMetrics metrics, qmetrics;
		pack_gaussian(g, normal, metrics, high, 3, 21, limit);
		pack_gaussian_quantized(g, TestSHEncoding::make_unit_chunk(), 0, quantized, qmetrics, high, 3, 21, limit);
		const uint32_t stored = MIN(limit, 24u);
		CHECK_EQ(metrics.coefficient_count, stored);
		CHECK_EQ(qmetrics.coefficient_count, stored);
		CHECK_EQ(normal.sh.dc[3], quantized.sh_dc[3]);
		for (uint32_t i = 0; i < stored; i++) {
			CHECK_EQ(normal.sh.encoded[i], quantized.sh_encoded[i]);
		}
		for (uint32_t i = stored; i < 24; i++) {
			CHECK_EQ(normal.sh.encoded[i], 0u);
			CHECK_EQ(quantized.sh_encoded[i], 0u);
		}
	}
}

#endif // GAUSSIAN_SPLATTING_TEST_SH_ENCODING_H
