#ifndef GAUSSIAN_SPLAT_HLOD_TILED_INTERNAL_H
#define GAUSSIAN_SPLAT_HLOD_TILED_INTERNAL_H

#include "gaussian_splat_hlod_job.h"
#include "gaussian_splat_hlod_tiled_bake.h"

#include "core/os/mutex.h"

namespace gs_hlod {
namespace tiled_bake {

struct Chunk {
	TiledBakeChunkInfo info;
	uint32_t source_id = 0;
};

struct PlanNode {
	GaussianSplatHlodNode record;
	uint32_t children[kMaxChildren] = {};
	uint32_t input_count = 0;
	uint32_t depth = 0;
	uint32_t parent = kNoParent; // plan parent survives replacement by a tile-local root
	bool work = false;
#ifdef TESTS_ENABLED
	bool fine_root = false;
#endif
	bool ready = false; // coordinator only, after emission; workers never access it
	// Grouped leaves select octants of record.cell. Index-split leaves select a
	// (Morton, global-index) interval, with exclusive lower/inclusive upper ends.
	uint8_t octant_mask = 0xff;
	bool indexed = false;
	uint64_t selection_low_key = 0;
	uint64_t selection_high_key = 0;
	uint32_t selection_low_global = 0;
	uint32_t selection_high_global = 0;
	bool selection_has_lower = false;
	BakeResult tile;
	uint32_t extra_id_first = 0; // non-root tile records; root uses this plan's ID
	uint32_t order_first_block = 0; // order pass: this tile's blocks in Context::order_blocks
};

// One flushed write buffer of one tile. A tile's blocks hold its records {uint32 original
// index, Gaussian, SH} in ascending index order; all but its last are full.
struct OrderBlock {
	uint64_t offset = 0;
	uint8_t digest[32] = {};
};

struct Context : public TiledBakeBudget {
	const TiledBakeSource &source;
	const TiledBakeParams &params;
	TiledBakeReport &report;
	TiledBakeSink &sink;
#ifdef TESTS_ENABLED
	const bool coverage_enabled = sink.coverage_candidate();
#endif
	TiledBakeSourceInfo info;
	LocalVector<Chunk> chunks; // enumeration order, immutable after descriptors
	LocalVector<uint32_t> ordered_chunks;
	LocalVector<PlanNode> plan; // fixed before workers; one writer per work node
	uint64_t node_bound = 0;
	uint64_t payload_bytes = 0;
	uint64_t decode_bytes = 0;
	uint64_t live_reserved = 0; // coordinator only; worker reservations are fixed
	uint64_t metadata_reserved = 0; // coordinator only; includes sink's fixed/table owners
	uint32_t total_nodes = 0; // coordinator only; plan IDs plus emitted tile records
	// Order pass, written by the coordinator before any worker starts.
	String order_path; // empty: tiles read the source
	LocalVector<OrderBlock> order_blocks;
	uint32_t order_block_records = 0;
	uint64_t order_table_reserved = 0;
	std::atomic<bool> order_corrupt{ false };
	bool used_layer_merge = false; // Coordinator only, includes emitted subtrees and stitched ancestors.
	std::atomic<int> failure{ OK }; // first failure, shared with every worker
	Mutex failure_reason_mutex;
	String failure_reason; // the first failure's reason, when it gave one; read after the workers stopped

	Context(const TiledBakeSource &p_source, const TiledBakeParams &p_params, TiledBakeReport &r_report, TiledBakeSink &p_sink) :
			source(p_source), params(p_params), report(r_report), sink(p_sink) {}
	Error fail(Error p_code, const String &p_reason = String());
	Error check();
	static Error check_job(void *p_context) { return static_cast<Context *>(p_context)->check(); }
	bool reserve(uint64_t p_bytes) override;
	void end_order(); // coordinator only, no worker running; later tiles read the source
	void release(uint64_t p_bytes) override;
	bool reserve_metadata(uint32_t p_nodes);
	Error read(uint32_t p_chunk, TiledBakeChunk &r_chunk);
	OfflineJob job(uint32_t p_count) const;
	bool candidate() const {
#ifdef TESTS_ENABLED
		return coverage_enabled;
#else
		return false;
#endif
	}
};

// Theoretical tree-size validator and each tile's OfflineJob bound. Resident
// metadata is charged by actual node count, not this conservative bound.
// Derivation (L = leaf_max = 16,384, Q = L / 4, #1741 parent rule included):
// - An ordinary interior has more than L splats below it. Those at one depth are
//   disjoint, so at most floor(N / (L + 1)) of them per depth, and at most
//   floor(N / (L + 1)) * kMaxHeight in all.
// - A beside interior (#1741) has more than Q splats and only leaf children, so no
//   beside interior lies inside another: they are disjoint across all depths, at
//   most floor(N / (Q + 1)) in all.
// - Index splitting can additionally emit a small unary interior over one chunk.
//   There is at most one such interior per index chunk, and disjoint index roots
//   have at most 2 * ceil(N / L) chunks in total. A beside cell never index-splits.
// - Every interior has at most eight children, and the root is one more node.
// The beside term adds N / 4,097 interiors to about N / 128 for the others, so the
// bound grows by about 3 %.
// The opt-in experiment also permits disjoint interiors of at least L/16.
// A worker can receive one of them as its forced root even below L.
inline uint64_t node_bound(uint32_t p_count, bool p_candidate = false) {
	if (p_count <= kMaxNodeSplats) {
		return p_candidate && p_count >= kMaxNodeSplats / 16u ? 1u + kMaxChildren : 1u;
	}
	const uint32_t minimum = p_candidate ? kMaxNodeSplats / 16u : kMaxNodeSplats / 4u + 1u;
	const uint64_t large = uint64_t(p_count / (kMaxNodeSplats + 1u)) * kMaxHeight + p_count / minimum;
	const uint64_t small = 2u * ((uint64_t(p_count) + kMaxNodeSplats - 1u) / kMaxNodeSplats);
	return 1u + (large + small) * kMaxChildren;
}

// Bounds/radius/height from own payload and the children's stored records,
// using the exact shared in-core rounding primitives. Leaf payload is absolute.
void finish_metrics(GaussianSplatHlodNode &r_node, const SplatSpan &p_own,
		const GaussianSplatHlodNode *const *p_children, uint32_t p_child_count);
Error emit_tile(Context &p_context, uint32_t p_plan);
Error stitch_ready(Context &p_context, uint32_t p_plan);
uint64_t index_key(const GaussianSplatHlodNode &p_node, const Vector3 &p_position);
Error stitch_and_assemble(Context &p_context);
Error bake_tiles(Context &p_context);

} // namespace tiled_bake
} // namespace gs_hlod

#endif // GAUSSIAN_SPLAT_HLOD_TILED_INTERNAL_H
