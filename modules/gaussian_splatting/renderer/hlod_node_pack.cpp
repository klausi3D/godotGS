#include "hlod_node_pack.h"
#include "splat_identity.h"

#include "../core/gaussian_dc_display.h"

#include <cmath>

namespace gs_hlod_pack {

float linear_dc_of_legacy(float p_x) {
	return float(gaussian_display_to_dc(gaussian_dc_to_display(double(p_x), GAUSSIAN_DC_ENCODING_LEGACY_BIAS), GAUSSIAN_DC_ENCODING_LINEAR_RGB));
}

bool pack_node(const GaussianSplatHlodRuntimeData &p_data, uint32_t p_node, const Params &p_params,
		uint32_t p_atlas_base, const Output &p_out, const PayloadView *p_view) {
	// Package F1: an edited leaf is always served from its overlay, whoever packs it (the base snapshot's leaf array still
	// holds the old splats).
	PayloadView overlay_view;
	if (!p_view && p_node < uint32_t(p_data.nodes.size())) {
		if (const GaussianSplatHlodRuntimeData::EditedLeaf *edited = p_data.find_edited(p_node)) {
			if (uint64_t(edited->gaussians.size()) != p_data.nodes[p_node].topology.payload_count) {
				return false;
			}
			overlay_view.gaussians = edited->gaussians.ptr();
			overlay_view.sh = edited->sh.is_empty() ? nullptr : edited->sh.ptr();
			p_view = &overlay_view;
		}
	}
	if (p_node >= uint32_t(p_data.nodes.size()) || !p_out.meta || !p_out.metrics ||
			(p_params.quantized ? (!p_out.quantized || !p_out.quant) : !p_out.raw) ||
			(p_data.is_paged() && (!p_view || !p_view->gaussians || (p_data.high_order_count != 0 && !p_view->sh)))) {
		return false;
	}
    const auto world_tie = gs_splat_identity::world_layout(p_data.nodes.size(), p_data.max_node_payload_count);
    const uint32_t local_bits = world_tie.l;
    const String refusal = world_tie.refusal();
    ERR_FAIL_COND_V_MSG(!refusal.is_empty(), false, refusal);
    static_assert((1u << gs_splat_identity::MIN_LOCAL_BITS) == gs_hlod::kMaxNodeSplats, "Bake/local tie width mismatch");
	const auto &node = p_data.nodes[p_node];
	// The payload of the node inside the runtime snapshot (leaf then interior order), not the atlas address.
	const uint32_t first = uint32_t(node.topology.payload_first);
	const uint32_t count = node.topology.payload_count;
	ChunkMetaGPU &meta = *p_out.meta;
	meta = ChunkMetaGPU{};
	meta.atlas_base = p_atlas_base;
	meta.splat_count = count;
    meta.reserved_node_y = p_node; // The baked tree index, never a residency rank.
    meta.reserved_node_z = local_bits | (p_data.nodes.size() == 1 ? 256u : 0u);
	meta.quant_base = p_node;
	meta.quant_count = p_params.quantized ? 1 : 0;
	meta.sh_limit = p_data.sh_degree;
	// The unquantized record carries each splat's encoding; the quantized one only this flag (see linear_dc_of_legacy()).
	const bool to_linear = p_params.quantized && !node.homogeneous_dc;
	meta.flags = gs_pack_asset_gpu_flags(p_data.mode_2d, to_linear ? GAUSSIAN_DC_ENCODING_LINEAR_RGB : GaussianDCEncoding(node.dc_encoding));
	for (int a = 0; a < 3; ++a) { meta.bounds_center_local[a] = node.bounds_center[a]; }
	meta.bounds_radius_local = node.topology.radius;
	// i is the index inside the node; the snapshot index (leaf then interior order) is first + i.
	auto source_gaussian = [&](uint32_t i) -> const Gaussian & {
		return p_view ? p_view->gaussians[i] : p_data.gaussian(first + i);
	};
	auto source_sh = [&](uint32_t i) -> const Vector3 * {
		if (p_data.high_order_count == 0) {
			return nullptr;
		}
		return p_view ? p_view->sh + uint64_t(i) * p_data.high_order_count : p_data.sh(first + i);
	};
	const bool leaf_payload = first < p_data.leaf_count;
	auto local_gaussian = [&](uint32_t i) {
		Gaussian g = source_gaussian(i);
		if (p_params.relative && leaf_payload) {
			for (int a = 0; a < 3; ++a) {
				g.position[a] = float(double(g.position[a]) - node.exact_cell_center[a]);
			}
		}
		if (to_linear && gaussian_get_dc_encoding(g.render_meta) == GAUSSIAN_DC_ENCODING_LEGACY_BIAS) {
			g.sh_dc = Color(linear_dc_of_legacy(g.sh_dc.r), linear_dc_of_legacy(g.sh_dc.g), linear_dc_of_legacy(g.sh_dc.b), g.sh_dc.a);
			g.render_meta = gaussian_set_dc_encoding(g.render_meta, GAUSSIAN_DC_ENCODING_LINEAR_RGB);
		}
		return g;
	};
	ChunkQuantizationInfo quant;
	if (p_params.quantized) {
		// The existing codec accepts LocalVector only. Build its same min/range inputs
		// directly from this immutable span; avoid an infallible temporary allocation.
		quant.position_bits = p_params.position_bits;
		quant.scale_bits = p_params.scale_bits;
		quant.scales_quantized = true;
		const Gaussian first_g = local_gaussian(0);
		quant.position_min = quant.position_max = first_g.position;
		quant.scale_min = quant.scale_max = first_g.scale;
		for (uint32_t i = 1; i < count; ++i) {
			const Gaussian g = local_gaussian(i);
			quant.position_min = quant.position_min.min(g.position);
			quant.position_max = quant.position_max.max(g.position);
			quant.scale_min = quant.scale_min.min(g.scale);
			quant.scale_max = quant.scale_max.max(g.scale);
		}
		quant.position_range = (quant.position_max - quant.position_min).max(Vector3(1e-6f, 1e-6f, 1e-6f));
		quant.scale_range = (quant.scale_max - quant.scale_min).max(Vector3(1e-6f, 1e-6f, 1e-6f));
		ChunkQuantizationGPU &gpu = *p_out.quant;
		gpu = ChunkQuantizationGPU{};
		for (int a = 0; a < 3; ++a) {
			gpu.position_min[a] = quant.position_min[a];
			gpu.position_range[a] = quant.position_range[a];
			gpu.scale_min[a] = quant.scale_min[a];
			gpu.scale_range[a] = quant.scale_range[a];
		}
		gpu.position_bits = quant.position_bits;
		gpu.scale_bits = quant.scale_bits;
		gpu.start_index = p_atlas_base;
		gpu.count = count;
	}
	for (uint32_t i = 0; i < count; ++i) {
		const Gaussian g = local_gaussian(i);
		if (p_params.quantized) {
			// The node id is the record's 32-bit chunk index (#1413; it was truncated to 16 bits before).
			pack_gaussian_quantized(g, quant, p_node, p_out.quantized[i], *p_out.metrics, source_sh(i),
					p_data.sh_first_order_count(), p_data.high_order_count);
		} else {
			pack_gaussian(g, p_out.raw[i], *p_out.metrics, source_sh(i),
					p_data.sh_first_order_count(), p_data.high_order_count);
		}
	}
	return true;
}

} // namespace gs_hlod_pack
