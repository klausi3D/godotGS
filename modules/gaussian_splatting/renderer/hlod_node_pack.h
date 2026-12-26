#ifndef GS_HLOD_NODE_PACK_H
#define GS_HLOD_NODE_PACK_H

// Packs the payload and GPU metadata of one HLOD node (ADR 6.2). This is the single packing path of the HLOD
// route: the whole-bundle builder (renderer/resident_instance_contract_publisher.cpp) and the node streamer
// (renderer/hlod_node_streamer.cpp) both call it, so a node packs identically whether it is built up front or
// streamed on demand. Pure CPU; reads only the immutable runtime snapshot, so it is safe on a worker thread.

#include "../core/gaussian_splat_hlod_runtime_data.h"
#include "../core/streaming_quantization.h"
#include "gaussian_gpu_layout.h"

namespace gs_hlod_pack {

struct Params {
	bool relative = false; // Node-relative positions (relative bundle) instead of asset-space (canonical).
	bool quantized = false;
	uint32_t position_bits = 0;
	uint32_t scale_bits = 0;
};

// Output of one node. `raw` receives p_data.nodes[node].topology.payload_count PackedGaussian records when not
// quantized, `quantized` the same count of PackedGaussianQuantized records otherwise (exactly one is used).
// `meta` is the node's ChunkMetaGPU with atlas_base = p_atlas_base; `quant` is its ChunkQuantizationGPU
// (written only when quantized, start_index = p_atlas_base).
struct Output {
	PackedGaussian *raw = nullptr;
	PackedGaussianQuantized *quantized = nullptr;
	ChunkMetaGPU *meta = nullptr;
	ChunkQuantizationGPU *quant = nullptr;
	SHCompressionMetrics *metrics = nullptr;
};

// A node's splats read outside the snapshot (package E1: from a V4 paged package). `gaussians` holds exactly
// payload_count entries in the snapshot's convention (leaf positions absolute float32, interior node-relative),
// `sh` payload_count * high_order_count entries (null when there are none).
struct PayloadView {
	const Gaussian *gaussians = nullptr;
	const Vector3 *sh = nullptr;
};

// Returns false for an out-of-range node or a missing output pointer; nothing is written then. A paged snapshot
// (p_data.is_paged()) holds no payload, so it requires `p_view`; for a resident snapshot `p_view` may be null
// (the snapshot's own payload is read) and, when given, replaces it.
bool pack_node(const GaussianSplatHlodRuntimeData &p_data, uint32_t p_node, const Params &p_params,
		uint32_t p_atlas_base, const Output &p_out, const PayloadView *p_view = nullptr);

// Decision N5: quantized packing takes a node that mixes DC encodings. The quantized record has no encoding of its own (the
// chunk's flag decides for all its splats), so pack_node() writes such a node as LINEAR_RGB and converts its LEGACY_BIAS
// splats; the DC is full float in the record, so this is exact up to float rounding and costs no bytes. A captured snapshot
// still marks such a world quantized_eligible = false: core/gaussian_splat_world.cpp is a source of the big test world's
// cache key (TREE_SOURCES) and stays unchanged until the next rebuild. Call this on a fresh capture, before it is shared.
inline void admit_mixed_dc(GaussianSplatHlodRuntimeData &r_snapshot) { r_snapshot.quantized_eligible = true; }

// The LINEAR_RGB coefficient that shows the colour of a LEGACY_BIAS one (evaluate_sh_with_bands(), gs_sh_binning.glsl):
// 1.5 * sigmoid(x) - 0.25 = y + 0.5.
float linear_dc_of_legacy(float p_x);

// #1862: before that fix a source without normals was stored with one constant normal for every splat, and a file made from it
// cannot be told from real normals by the normals alone. This compares them with the shape of up to 256 splats of a node:
// LOST when every normal is the same (0, 0, 1) or (0, 1, 0) and at least half of the flat splats lie across it.
// A real wall or floor has that constant too, but its splats lie in it. UNKNOWN when fewer than 32 of them are flat.
enum class StoredNormals { UNKNOWN,
	FINE,
	LOST };
StoredNormals judge_stored_normals(const Gaussian *p_gaussians, uint32_t p_count);

#ifdef TESTS_ENABLED
uint64_t lost_normals_warnings(); // Worlds that pack_node() warned about, in this process.
#endif

} // namespace gs_hlod_pack

#endif
