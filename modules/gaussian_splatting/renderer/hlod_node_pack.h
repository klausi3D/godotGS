#ifndef GS_HLOD_NODE_PACK_H
#define GS_HLOD_NODE_PACK_H

// Packs the payload and GPU metadata of one HLOD node (ADR 6.2). This is the single packing path of the HLOD
// route: the whole-bundle builder (renderer/resident_instance_contract_publisher.cpp) and the node streamer
// (renderer/hlod_node_streamer.cpp) both call it, so a node packs identically whether it is built up front or
// streamed on demand. Pure CPU; reads only the immutable runtime snapshot, so it is safe on a worker thread.

#include "../core/gaussian_splat_hlod_runtime_data.h"
#include "../core/streaming_quantization.h"
#include "gaussian_gpu_layout.h"

#include <atomic>
#include <memory>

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

// Every node of a whole-tree bundle: the records at their place in the payload, the tables by node index. False when a node does
// not pack, or as soon as p_cancelled is set.
struct WorldOutput {
	PackedGaussian *raw = nullptr;
	PackedGaussianQuantized *quantized = nullptr;
	ChunkMetaGPU *meta = nullptr;
	ChunkQuantizationGPU *quant = nullptr;
};
bool pack_world(const GaussianSplatHlodRuntimeData &p_data, const Params &p_params, const WorldOutput &p_out,
		const std::atomic<bool> *p_cancelled = nullptr);

// A whole relative bundle's world, packed ahead by a worker (#1933). Immutable once made, so that any thread may read it.
struct PackedWorld {
	Ref<GaussianSplatHlodRuntimeData> data;
	Params params;
	uint32_t records = 0;
	Vector<PackedGaussian> raw;
	Vector<PackedGaussianQuantized> quantized;
	Vector<ChunkMetaGPU> meta;
	Vector<ChunkQuantizationGPU> quant;
	uint64_t record_stride() const { return params.quantized ? sizeof(PackedGaussianQuantized) : sizeof(PackedGaussian); }
	const uint8_t *record_bytes() const {
		return params.quantized ? reinterpret_cast<const uint8_t *>(quantized.ptr()) : reinterpret_cast<const uint8_t *>(raw.ptr());
	}
	bool is_for(const GaussianSplatHlodRuntimeData *p_data, const Params &p_params) const {
		return data.ptr() == p_data && params.relative == p_params.relative && params.quantized == p_params.quantized &&
				(!params.quantized || (params.position_bits == p_params.position_bits && params.scale_bits == p_params.scale_bits));
	}
};
// Null for a paged or edited snapshot, which only streams, when cancelled and without memory.
std::shared_ptr<const PackedWorld> make_packed_world(const Ref<GaussianSplatHlodRuntimeData> &p_data, const Params &p_params,
		const std::atomic<bool> *p_cancelled = nullptr);

// Decision N5: quantized packing takes a node that mixes DC encodings. The quantized record has no encoding of its own (the
// chunk's flag decides for all its splats), so pack_node() writes such a node as LINEAR_RGB and converts its LEGACY_BIAS
// splats; the DC is full float in the record, so this is exact up to float rounding and costs no bytes.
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
