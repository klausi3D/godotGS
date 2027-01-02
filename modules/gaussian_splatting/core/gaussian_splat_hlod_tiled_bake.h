#ifndef GAUSSIAN_SPLAT_HLOD_TILED_BAKE_H
#define GAUSSIAN_SPLAT_HLOD_TILED_BAKE_H

#include "gaussian_splat_hlod_bake.h"

#include <atomic>

namespace gs_hlod {

// D2-2, host-only: a re-iterable decoded source, independent of GSQ and writers.
// Chunk enumeration order need not be global splat order. Descriptors partition
// [0, splat_count) without gaps/overlap; first_splat + local index is the stable
// global index used for every bake tie-break. Descriptors and data are immutable
// throughout build(). All source methods must support concurrent calls.
struct TiledBakeSourceInfo {
	uint32_t splat_count = 0;
	uint32_t chunk_count = 0;
	uint32_t sh_high_order_count = 0;
	uint32_t sh_first_order_count = 0;
};

struct TiledBakeChunkInfo {
	uint32_t first_splat = 0;
	uint32_t splat_count = 0;
	AABB centre_bounds; // absolute closed bounds; upper face uses AABB::get_end()
};

struct TiledBakeChunk {
	LocalVector<Gaussian> gaussians;
	LocalVector<Vector3> sh_high_order;
};

class TiledBakeSource {
public:
	virtual ~TiledBakeSource() = default;
	virtual TiledBakeSourceInfo get_info() const = 0;
	virtual Error get_chunk_info(uint32_t p_chunk, TiledBakeChunkInfo &r_info, String *r_error) const = 0;
	// Returns owned storage: count Gaussians and count * high_count SH entries in
	// ascending global order within this chunk. No pointers into a shared decoder.
	virtual Error read_chunk(uint32_t p_chunk, TiledBakeChunk &r_chunk, String *r_error) const = 0;
};

struct TiledBakeLimits {
	// Aggregate simultaneous-live reservation, including decoded chunks, tile
	// bakes, histogram, stitch and resident output; excludes caller-owned source.
	// Reserve before allocation using D2-1 OfflineJob's formula for each tile.
	uint64_t max_ram_bytes = 0;
	uint64_t deadline_usec = 0; // absolute OS ticks; zero is already expired
	const std::atomic<bool> *cancel = nullptr; // borrowed through synchronous build
};

// A source whose chunks are not in spatial order is read once per tile. From this many
// passes on, reading takes about as long as the bake itself: 8M splats of 288 bytes with
// four workers took 387 s at 2.6 passes and 1585 s at 306 (2026-12-15, file in the OS cache).
constexpr uint32_t kSlowSourcePasses = 100;
// The same measurement: 699 GB more in 1198 s more, by four workers.
constexpr uint64_t kSourceBytesPerWorkerSecond = 146000000;

// From this many tile passes on the bake first writes every tile's splats into one scratch
// file, if the sink offers one. The pass itself costs about three: it reads the source once,
// writes it once and the tiles read it once.
constexpr uint32_t kOrderPassMinPasses = 8;

#ifdef TESTS_ENABLED
struct TiledBakeTestHooks {
	// Order pass: passes threshold (UINT32_MAX turns it off), cap of all write buffers
	// together (0: none) and a callback between the last write and the first read.
	uint32_t order_pass_min = kOrderPassMinPasses;
	uint64_t order_buffer_bytes = 0;
	void (*order_file_ready)(void *, const String &) = nullptr;
	// Lower-only cap to exercise histogram coarsening with small fixtures.
	uint32_t histogram_max_bins = 8192;
	// Lower-only cap of the counters of one planning read; 0 reads once per overfull cell.
	uint64_t plan_count_bytes = UINT64_MAX;
	// Lower-only passes threshold of the slow source warning.
	uint32_t slow_source_passes = kSlowSourcePasses;
	// R9 mutation: retain source enumeration order when gathering tile input,
	// bypassing ascending-global-index assembly. Never change payload values or
	// global source IDs, and never apply this switch to canonical BFS assembly.
	bool bypass_input_ordering = false;
	// Called after each completed tile, before further work/publication. May run
	// on workers; callbacks and userdata must be thread safe and remain alive.
	void (*tile_completed)(void *) = nullptr;
	// Deterministic deadline forcing; nullptr uses OS::get_ticks_usec().
	uint64_t (*clock_usec)(void *) = nullptr;
	void *userdata = nullptr;
};
#endif

struct TiledBakeParams {
	bool measure_region_compression = false;
	uint32_t max_tile_splats = 1000000; // must be > kMaxNodeSplats
	uint32_t worker_count = 1; // concurrency ceiling; admission can run smaller batches
	uint64_t source_decoder_bytes = 0; // private source decoder scratch per concurrent read
	TiledBakeLimits limits;
#ifdef TESTS_ENABLED
	const TiledBakeTestHooks *test_hooks = nullptr;
	// Only the memory sink in build() opts in. A streamed writer never emits the test generation.
	bool coverage_candidate = false;
#endif
};

// Borrowed only during build_streamed. All calls run on the driving thread;
// reservations include optional sink-owned frontier buffers in the same ledger.
class TiledBakeBudget {
public:
	virtual ~TiledBakeBudget() = default;
	virtual bool reserve(uint64_t p_bytes) = 0;
	virtual void release(uint64_t p_bytes) = 0;
};

// All callbacks run on the driving thread, after the entire worker batch joins.
// Payload pointers are borrowed for append_node only. Interior coordinates are
// cell-relative and leaves are absolute, exactly as in BakeResult. A frontier
// must be reloadable losslessly until release_frontier; compressed writer bodies are not
// a substitute for this scratch copy. Provisional IDs are dense but not BFS.
class TiledBakeSink {
public:
	virtual ~TiledBakeSink() = default;
#ifdef TESTS_ENABLED
	virtual bool coverage_candidate() const { return false; }
#endif
	virtual void set_budget(TiledBakeBudget *) {}
	virtual Error trim_memory() { return OK; }
	// Order pass, optional. Asks for a scratch file of p_bytes. ERR_UNAVAILABLE (the default):
	// none, the tiles read the source directly. Any other error ends the build.
	virtual Error begin_order_file(uint64_t, String &) { return ERR_UNAVAILABLE; }
	virtual Error order_file_written(uint64_t) { return OK; } // p_total bytes so far
	virtual Error end_order_file() { return OK; } // no reader is left; remove the file
	virtual uint64_t reservation_bytes(uint32_t p_total_nodes) const = 0;
	virtual Error append_node(uint32_t p_id, const GaussianSplatHlodNode &p_node,
			uint32_t p_depth, const SplatSpan &p_payload, const uint32_t *p_leaf_source_indices, bool p_frontier) = 0;
	virtual Error load_frontier(uint32_t p_id, TiledBakeChunk &r_payload) = 0;
	virtual Error release_frontier(uint32_t) { return OK; }
	virtual Error finish(GaussianSplatHlodTree &p_tree, const LocalVector<uint32_t> &p_bfs_to_provisional) = 0;
};

struct TiledBakeReport {
	uint64_t region_keyed_interior_bytes = 0;
	uint64_t single_region_interior_bytes = 0;
	uint32_t tiles_planned = 0;
	uint32_t tiles_baked = 0;
	uint32_t largest_tile_splats = 0;
	uint32_t stitch_levels = 0; // levels above the deepest frontier cell
	uint32_t histogram_passes = 0; // includes capacity-triggered coarser retries
	// Planning below the histogram's finest cell. A pass reads the source once for many
	// overfull cells of one level; a cell read is a read for a single cell that had no room.
	uint32_t plan_count_passes = 0;
	uint32_t plan_cell_reads = 0;
	uint64_t plan_count_bytes = 0; // most the passes had reserved, decoded chunk included
	uint64_t peak_reserved_bytes = 0; // aggregate, not a per-worker maximum
	// Splats of every chunk each tile has to read, summed over the tiles. Known after
	// planning. Divided by the splat count: how often the tiles read the whole source.
	uint64_t tile_read_splats = 0;
	// Order pass. Groups: how often it read the source (more than once only when the write
	// buffers of all tiles do not fit the RAM limit); zero when it did not run.
	uint32_t order_groups = 0;
	uint64_t order_bytes = 0;
	bool order_skipped = false; // wanted by kOrderPassMinPasses, but no scratch or no RAM for it
	bool order_corrupt = false; // a section did not read back as written
};

// The text of the warning, empty below p_slow_passes.
String slow_source_warning(const TiledBakeReport &p_report, uint32_t p_splat_count, uint64_t p_splat_bytes,
		uint32_t p_workers, uint32_t p_max_tile_splats, uint32_t p_slow_passes = kSlowSourcePasses);

class TiledAutoTree {
public:
	// Bounded production path. Completed tile payloads leave the coordinator
	// immediately; only topology and sink-owned frontier scratch survive a batch.
	static Error build_streamed(const TiledBakeSource &p_source, const TiledBakeParams &p_params,
			TiledBakeSink &p_sink, TiledBakeReport &r_report, String *r_error = nullptr);
	// Pass 1 counts centres and chooses an adaptive frontier; pass 2 admits and
	// bakes each tile with its forced lattice root and frozen MERGE_ONLY defaults,
	// stitching completed ancestors immediately; pass 3 assembles canonical BFS records.
	// This compatibility API is an in-memory sink over build_streamed and therefore
	// explicitly reserves its retained output (leaves remain DFS/importance ordered).
	// Recheck the assembled tree before publishing. File reopen/decode/W13 belongs
	// to the D2-3 writer integration, not this in-memory API.
	// Output must equal in-core bake_world byte for byte, including global leaf
	// source indices, independent of worker count and chunk enumeration order.
	// No bound script API, GSQ I/O, Tier A job or cache integration here.
	// The initial histogram is serial; overfull fine cells are refined by bounded
	// rereads, one per lattice level where the counters fit. Coincident/finest-cell overflow uses the in-core index-split shape
	// with reserved Morton/global-index scratch, never an oversized spatial tile.
	//
	// Synchronous, all-or-nothing: on ANY error reset r_result, drain workers and
	// release reservations. r_report may retain diagnostics, never payloads.
	// RAM -> ERR_OUT_OF_MEMORY; deadline -> ERR_TIMEOUT; cancel -> ERR_SKIP;
	// malformed source/params -> ERR_INVALID_DATA; another offline job -> ERR_BUSY;
	// success -> OK. Check limits
	// throughout all three passes and immediately before publication.
	static Error build(const TiledBakeSource &p_source, const TiledBakeParams &p_params,
			BakeResult &r_result, TiledBakeReport &r_report, String *r_error = nullptr);
};

} // namespace gs_hlod

#endif // GAUSSIAN_SPLAT_HLOD_TILED_BAKE_H
