#include "gaussian_splat_hlod_tiled_internal.h"

#include "core/crypto/crypto_core.h"
#include "core/io/file_access.h"
#include "core/os/thread.h"

#include <cmath>
#include <cstring>

namespace gs_hlod {
String slow_source_warning(const TiledBakeReport &p_report, uint32_t p_splat_count, uint64_t p_splat_bytes,
		uint32_t p_workers, uint32_t p_max_tile_splats, uint32_t p_slow_passes) {
	if (p_splat_count == 0u || p_workers == 0u) {
		return String();
	}
	const double passes = double(p_report.tile_read_splats) / double(p_splat_count);
	if (passes < double(p_slow_passes)) {
		return String();
	}
	const double bytes = double(p_report.tile_read_splats) * double(p_splat_bytes);
	const double minutes = bytes / (double(kSourceBytesPerWorkerSecond) * double(p_workers)) / 60.0;
	return vformat("HLOD bake: the input is not in spatial order, so its %d tiles read the whole file about %d times (%s GB). "
				   "Expect about %s minutes of reading on top of the bake, more if the file does not fit into free memory. "
				   "Larger tiles read less: raise max_tile_splats (now %d) as far as max_ram_bytes allows. "
				   "An input whose splats are stored in spatial order avoids this.",
			p_report.tiles_planned, int64_t(passes + 0.5), String::num(bytes / 1.0e9, 1), String::num(minutes, 1), p_max_tile_splats);
}

namespace tiled_bake {
namespace {

// The coordinator owns the process-wide OfflineJobScope. A worker only binds
// its privately owned admission/check state to the existing bake's TLS slot.
struct WorkerJobScope {
	OfflineJob *previous = active_offline_job;
	explicit WorkerJobScope(OfflineJob &p_job) { active_offline_job = &p_job; }
	~WorkerJobScope() { active_offline_job = previous; }
};

struct Worker {
	Context *context = nullptr;
	uint32_t node = 0;
	OfflineJob job;
	uint64_t reserved = 0;
	Thread *thread = nullptr;
	Error result = OK; // worker-owned until joined
};

void tile_region(const PlanNode &p_node, double r_corner[3], double &r_edge) {
	const GaussianSplatHlodCell &cell = p_node.record.cell;
	r_edge = std::ldexp(1.0, cell.e);
	r_corner[0] = double(cell.ix) * r_edge;
	r_corner[1] = double(cell.iy) * r_edge;
	r_corner[2] = double(cell.iz) * r_edge;
	if ((p_node.record.flags & kNodeFlagOriginCentredRoot) != 0u) {
		r_corner[0] = r_corner[1] = r_corner[2] = -r_edge;
		r_edge *= 2.0;
	}
}

bool chunk_may_select(const Context &, const PlanNode &p_node, const TiledBakeChunkInfo &p_chunk) {
	double corner[3], edge;
	tile_region(p_node, corner, edge);
	// Descriptors have closed bounds; tiles exclude their upper faces. Use the
	// AABB's own real_t addition, matching how its extents were constructed.
	const Vector3 end = p_chunk.centre_bounds.get_end();
	for (uint32_t axis = 0; axis < 3u; ++axis) {
		if (double(end[axis]) < corner[axis] ||
				double(p_chunk.centre_bounds.position[axis]) >= corner[axis] + edge) {
			return false;
		}
	}
	return true;
}

bool selects(const Context &, const PlanNode &p_node, uint32_t p_global, const Vector3 &p_position) {
	double corner[3], edge;
	tile_region(p_node, corner, edge);
	uint32_t octant = 0;
	for (uint32_t axis = 0; axis < 3u; ++axis) {
		const double value = double(p_position[axis]);
		if (value < corner[axis] || value >= corner[axis] + edge) {
			return false;
		}
		if (value >= corner[axis] + 0.5 * edge) {
			octant |= 1u << axis;
		}
	}
	if (p_node.indexed) {
		const uint64_t key = index_key(p_node.record, p_position);
		const bool after_lower = !p_node.selection_has_lower || key > p_node.selection_low_key ||
				(key == p_node.selection_low_key && p_global > p_node.selection_low_global);
		const bool before_upper = key < p_node.selection_high_key ||
				(key == p_node.selection_high_key && p_global <= p_node.selection_high_global);
		return after_lower && before_upper;
	}
	return (p_node.octant_mask & (1u << octant)) != 0u;
}

// The work node a splat belongs to. Work nodes partition the input, with the test bake_tile
// applies itself, so there is exactly one.
uint32_t locate_tile(const Context &p_context, uint32_t p_id, uint32_t p_global, const Vector3 &p_position) {
	const PlanNode &node = p_context.plan[p_id];
	if (node.work) {
		return selects(p_context, node, p_global, p_position) ? p_id : kNoParent;
	}
	double corner[3], edge;
	tile_region(node, corner, edge);
	for (uint32_t axis = 0; axis < 3u; ++axis) {
		const double value = double(p_position[axis]);
		if (value < corner[axis] || value >= corner[axis] + edge) {
			return kNoParent;
		}
	}
	for (uint32_t i = 0; i < node.record.child_count; ++i) {
		const uint32_t found = locate_tile(p_context, node.children[i], p_global, p_position);
		if (found != kNoParent) {
			return found;
		}
	}
	return kNoParent;
}

uint32_t order_block_count(const Context &p_context, uint32_t p_splats) {
	return uint32_t((uint64_t(p_splats) + p_context.order_block_records - 1u) / p_context.order_block_records);
}

void block_digest(const uint8_t *p_bytes, uint64_t p_size, uint8_t r_digest[32]) {
	CryptoCore::SHA256Context hash;
	hash.start();
	hash.update(p_bytes, size_t(p_size));
	hash.finish(r_digest);
}

constexpr uint64_t kOrderMinBuffer = uint64_t(16) << 10;
constexpr uint64_t kOrderMaxBuffer = uint64_t(1) << 20;
constexpr uint64_t kOrderMaxBuffers = uint64_t(256) << 20;

// Writes every tile's splats, with their original indices, into one scratch file. Leaves
// order_path empty, with report.order_skipped, when there is no room for it: the tiles then
// read the source as they always did. p_passes: what that would cost.
Error order_pass(Context &p_context, uint32_t p_tiles, uint32_t p_passes) {
	const uint64_t record = sizeof(uint32_t) + p_context.payload_bytes;
	const uint64_t minimum = MAX(kOrderMinBuffer, record);
	struct Cursor {
		uint32_t buffered = 0;
		uint32_t written = 0;
	};
	// Cursor and the two block records of rounding per tile, each allocation with its probe.
	auto skip = [&]() -> Error { // no room in memory, or no gain over reading per tile
		p_context.report.order_skipped = true;
		WARN_PRINT("HLOD bake: the input is not in spatial order and is read once per tile, because max_ram_bytes leaves no room for a sorted copy.");
		return p_context.check();
	};
	const uint64_t table_bytes = 2u * uint64_t(p_tiles) * (sizeof(Cursor) + sizeof(uint32_t) + 2u * sizeof(OrderBlock));
	uint64_t room = p_context.params.limits.max_ram_bytes > p_context.live_reserved
			? p_context.params.limits.max_ram_bytes - p_context.live_reserved
			: 0u;
	const uint64_t fixed = p_context.decode_bytes + table_bytes;
	room = room > fixed ? (room - fixed) / 2u : 0u; // half: the allocation probe holds it twice
	room = MIN(room, kOrderMaxBuffers);
#ifdef TESTS_ENABLED
	if (p_context.params.test_hooks && p_context.params.test_hooks->order_buffer_bytes) {
		room = MIN(room, p_context.params.test_hooks->order_buffer_bytes);
	}
#endif
	// A tile that reads its section does not decode a source chunk: its block, with the
	// allocation probe, stays inside the decode memory every worker books anyway.
	const uint64_t block_limit = MIN(kOrderMaxBuffer, p_context.decode_bytes / 2u);
	const uint32_t group_tiles = block_limit < minimum ? 0u : uint32_t(MIN(uint64_t(p_tiles), room / minimum));
	const uint32_t groups = group_tiles == 0u ? 0u : (p_tiles + group_tiles - 1u) / group_tiles;
	if (groups == 0u || (groups > 1u && groups + 2u >= p_passes)) {
		return skip();
	}
	const uint64_t buffer = MIN(block_limit, room / group_tiles);
	p_context.order_block_records = uint32_t(buffer / record);
	const uint64_t block_bytes = uint64_t(p_context.order_block_records) * record;

	LocalVector<uint32_t> tiles;
	uint64_t blocks = 0;
	for (const PlanNode &node : p_context.plan) {
		if (node.work) {
			blocks += order_block_count(p_context, node.input_count);
		}
	}
	const uint64_t block_table = 2u * blocks * sizeof(OrderBlock);
	// Refusing the reservation only skips the pass: nothing that fitted before may fail now.
	struct PassMemory {
		Context &context;
		uint64_t bytes = 0;
		~PassMemory() { context.release(bytes); }
	} memory{ p_context };
	const uint64_t pass_bytes = fixed + 2u * uint64_t(group_tiles) * block_bytes;
	if (blocks > UINT32_MAX || !p_context.reserve(block_table)) {
		return skip();
	}
	p_context.order_table_reserved = block_table;
	if (!p_context.reserve(pass_bytes)) {
		p_context.end_order();
		return skip();
	}
	memory.bytes = pass_bytes;
	const uint64_t total = uint64_t(p_context.info.splat_count) * record;
	String path;
	const Error begun = p_context.sink.begin_order_file(total, path);
	if (begun == ERR_UNAVAILABLE) { // the sink has none, or has said why
		p_context.report.order_skipped = true;
		p_context.end_order();
		return p_context.check();
	}
	if (begun != OK) {
		return p_context.fail(begun);
	}
	LocalVector<Cursor> cursors;
	LocalVector<uint8_t> bytes;
	if (!fallible_resize(tiles, p_tiles, "gs_hlod::order tiles") ||
			!fallible_resize(cursors, p_tiles, "gs_hlod::order cursors") ||
			!fallible_resize(p_context.order_blocks, blocks, "gs_hlod::order blocks") ||
			!fallible_resize(bytes, uint64_t(group_tiles) * block_bytes, "gs_hlod::order buffers")) {
		return p_context.fail(ERR_OUT_OF_MEMORY);
	}
	uint32_t tile_count = 0, first_block = 0;
	for (uint32_t id = 0; id < p_context.plan.size(); ++id) {
		PlanNode &node = p_context.plan[id];
		if (node.work) {
			node.order_first_block = first_block;
			node.extra_id_first = tile_count; // the slot, until emission assigns the real value
			first_block += order_block_count(p_context, node.input_count);
			tiles[tile_count++] = id;
		}
	}
	Error error = OK;
	Ref<FileAccess> file = FileAccess::open(path, FileAccess::WRITE, &error);
	if (file.is_null()) {
		return p_context.fail(ERR_FILE_CANT_WRITE);
	}
	uint64_t length = 0;
	auto flush = [&](uint32_t p_slot, uint32_t p_group_first) -> Error {
		Cursor &cursor = cursors[p_slot];
		const uint8_t *data = bytes.ptr() + uint64_t(p_slot - p_group_first) * block_bytes;
		const uint64_t size = uint64_t(cursor.buffered) * record;
		const uint32_t index = p_context.plan[tiles[p_slot]].order_first_block + cursor.written / p_context.order_block_records;
		OrderBlock &block = p_context.order_blocks[index];
		block.offset = length;
		block_digest(data, size, block.digest);
		if (!file->store_buffer(data, size) || file->get_error() != OK) {
			return p_context.fail(ERR_FILE_CANT_WRITE);
		}
		length += size;
		cursor.written += cursor.buffered;
		cursor.buffered = 0;
		const Error recorded = p_context.sink.order_file_written(length);
		return recorded == OK ? OK : p_context.fail(recorded);
	};
	for (uint32_t group = 0; group < groups; ++group) {
		const uint32_t from = group * group_tiles;
		const uint32_t to = MIN(p_tiles, from + group_tiles);
		for (uint32_t chunk_id : p_context.ordered_chunks) {
			TiledBakeChunk decoded;
			if (p_context.read(chunk_id, decoded) != OK) {
				return p_context.check();
			}
			const TiledBakeChunkInfo &info = p_context.chunks[chunk_id].info;
			for (uint32_t j = 0; j < info.splat_count; ++j) {
				const uint32_t global = info.first_splat + j;
				const uint32_t id = locate_tile(p_context, 0u, global, decoded.gaussians[j].position);
				if (id == kNoParent) {
					return p_context.fail(ERR_INVALID_DATA);
				}
				const uint32_t slot = p_context.plan[id].extra_id_first;
				if (slot < from || slot >= to) {
					continue;
				}
				Cursor &cursor = cursors[slot];
				if (cursor.written + cursor.buffered >= p_context.plan[id].input_count) {
					return p_context.fail(ERR_INVALID_DATA);
				}
				uint8_t *out = bytes.ptr() + uint64_t(slot - from) * block_bytes + uint64_t(cursor.buffered) * record;
				std::memcpy(out, &global, sizeof(global));
				std::memcpy(out + sizeof(global), &decoded.gaussians[j], sizeof(Gaussian));
				if (p_context.info.sh_high_order_count > 0u) {
					std::memcpy(out + sizeof(global) + sizeof(Gaussian),
							decoded.sh_high_order.ptr() + uint64_t(j) * p_context.info.sh_high_order_count,
							size_t(p_context.info.sh_high_order_count) * sizeof(Vector3));
				}
				if (++cursor.buffered == p_context.order_block_records && flush(slot, from) != OK) {
					return p_context.check();
				}
			}
		}
		for (uint32_t slot = from; slot < to; ++slot) {
			if (cursors[slot].buffered > 0u && flush(slot, from) != OK) {
				return p_context.check();
			}
			if (cursors[slot].written != p_context.plan[tiles[slot]].input_count) {
				return p_context.fail(ERR_INVALID_DATA);
			}
		}
	}
	file->flush();
	if (file->get_error() != OK || length != total) {
		return p_context.fail(ERR_FILE_CANT_WRITE);
	}
	file.unref();
	for (uint32_t id : tiles) {
		p_context.plan[id].extra_id_first = 0u;
	}
	p_context.order_path = path;
	p_context.report.order_groups = groups;
	p_context.report.order_bytes = length;
#ifdef TESTS_ENABLED
	if (p_context.params.test_hooks && p_context.params.test_hooks->order_file_ready) {
		p_context.params.test_hooks->order_file_ready(p_context.params.test_hooks->userdata, path);
	}
#endif
	return p_context.check();
}

// A tile's input from its section: the splats, order and indices the gathering below finds.
// A block that is short, changed or out of order fails the build; it never becomes a tree.
Error read_order_section(Context &p_context, const PlanNode &p_node, TiledBakeChunk &r_gathered, LocalVector<uint32_t> &r_global) {
	const uint32_t high = p_context.info.sh_high_order_count;
	const uint64_t record = sizeof(uint32_t) + p_context.payload_bytes;
	auto corrupt = [&]() {
		p_context.order_corrupt.store(true);
		return p_context.fail(ERR_FILE_CORRUPT);
	};
	LocalVector<uint8_t> bytes;
	if (!fallible_resize(bytes, uint64_t(p_context.order_block_records) * record, "gs_hlod::order read")) {
		return p_context.fail(ERR_OUT_OF_MEMORY);
	}
	Ref<FileAccess> file = FileAccess::open(p_context.order_path, FileAccess::READ);
	if (file.is_null()) {
		return corrupt();
	}
	uint32_t done = 0;
	for (uint32_t b = p_node.order_first_block; done < p_node.input_count; ++b) {
		if (p_context.check() != OK) {
			return p_context.check();
		}
		const uint32_t records = MIN(p_context.order_block_records, p_node.input_count - done);
		const uint64_t size = uint64_t(records) * record;
		const OrderBlock &block = p_context.order_blocks[b];
		uint8_t digest[32];
		file->seek(block.offset);
		if (file->get_buffer(bytes.ptr(), size) != size) {
			return corrupt();
		}
		block_digest(bytes.ptr(), size, digest);
		if (std::memcmp(digest, block.digest, sizeof(digest)) != 0) {
			return corrupt();
		}
		for (uint32_t i = 0; i < records; ++i, ++done) {
			const uint8_t *in = bytes.ptr() + uint64_t(i) * record;
			std::memcpy(&r_global[done], in, sizeof(uint32_t));
			std::memcpy(static_cast<void *>(&r_gathered.gaussians[done]), in + sizeof(uint32_t), sizeof(Gaussian));
			if (high > 0u) {
				std::memcpy(r_gathered.sh_high_order.ptr() + uint64_t(done) * high, in + sizeof(uint32_t) + sizeof(Gaussian), size_t(high) * sizeof(Vector3));
			}
			if (r_global[done] >= p_context.info.splat_count || (done > 0u && r_global[done] <= r_global[done - 1u])) {
				return corrupt();
			}
		}
	}
	return OK;
}

Error bake_tile(Worker &p_worker) {
	Context &context = *p_worker.context;
	PlanNode &node = context.plan[p_worker.node];
	if (context.check() != OK) {
		return context.check();
	}
	TiledBakeChunk gathered;
	LocalVector<uint32_t> global_indices;
	if (!fallible_resize(gathered.gaussians, node.input_count, "gs_hlod::tiled input") ||
			!fallible_resize(gathered.sh_high_order, uint64_t(node.input_count) * context.info.sh_high_order_count,
					"gs_hlod::tiled input SH") ||
			!fallible_resize(global_indices, node.input_count, "gs_hlod::tiled input indices")) {
		return context.fail(ERR_OUT_OF_MEMORY);
	}
	bool ordered = true;
#ifdef TESTS_ENABLED
	if (context.params.test_hooks) {
		ordered = !context.params.test_hooks->bypass_input_ordering;
	}
#endif
	uint32_t written = 0;
	const bool sectioned = !context.order_path.is_empty();
	if (sectioned) {
		if (read_order_section(context, node, gathered, global_indices) != OK) {
			return context.check();
		}
		written = node.input_count;
	}
	for (uint32_t i = 0; !sectioned && i < context.chunks.size(); ++i) {
		if (context.check() != OK) {
			return context.check();
		}
		const uint32_t chunk_id = ordered ? context.ordered_chunks[i] : i;
		const Chunk &descriptor = context.chunks[chunk_id];
		if (!chunk_may_select(context, node, descriptor.info)) {
			continue;
		}
		TiledBakeChunk decoded;
		const Error read_error = context.read(chunk_id, decoded);
		if (read_error != OK) {
			return context.fail(read_error);
		}
		for (uint32_t j = 0; j < descriptor.info.splat_count; ++j) {
			if ((j & 4095u) == 0u && context.check() != OK) {
				return context.check();
			}
			const uint32_t global = descriptor.info.first_splat + j;
			if (!selects(context, node, global, decoded.gaussians[j].position)) {
				continue;
			}
			if (written >= node.input_count) {
				return context.fail(ERR_INVALID_DATA);
			}
			gathered.gaussians[written] = decoded.gaussians[j];
			global_indices[written] = global;
			for (uint32_t sh = 0; sh < context.info.sh_high_order_count; ++sh) {
				gathered.sh_high_order[written * context.info.sh_high_order_count + sh] =
						decoded.sh_high_order[j * context.info.sh_high_order_count + sh];
			}
			++written;
		}
	}
	if (written != node.input_count) {
		return context.fail(ERR_INVALID_DATA);
	}
	BakeInput input;
	input.gaussians = gathered.gaussians.ptr();
	input.sh_high_order = gathered.sh_high_order.ptr();
	input.count = node.input_count;
	input.sh_high_order_count = context.info.sh_high_order_count;
	input.sh_first_order_count = context.info.sh_first_order_count;
	BakeParams params;
#ifdef TESTS_ENABLED
	params.interior.coverage_candidate = context.candidate();
	params.fine_root = node.fine_root;
#endif
	params.interior.measure_region_compression = context.params.measure_region_compression;
	const bool origin_centred = (node.record.flags & kNodeFlagOriginCentredRoot) != 0u;
	if (origin_centred && node.input_count > kMaxNodeSplats) {
		return context.fail(ERR_INVALID_DATA);
	}
	if (!origin_centred) {
		params.forced_root = &node.record.cell;
	}
	Error code = OK;
	String tile_error;
	{
		WorkerJobScope scope(p_worker.job);
		if (!bake_world(input, params, node.tile, &tile_error, &code)) {
			// The reason reaches build()'s message (#1741), e.g. the region/DC refusal with its counts.
			return context.fail(code == OK ? ERR_INVALID_DATA : code,
					tile_error.is_empty() ? String() : vformat("tile of plan node %d: %s", p_worker.node, tile_error));
		}
	}
	if (node.tile.tree.nodes.is_empty() || node.tile.leaf_source_index.size() != node.input_count) {
		return context.fail(ERR_INVALID_DATA);
	}
	for (uint32_t i = 0; i < node.tile.leaf_source_index.size(); ++i) {
		if ((i & 4095u) == 0u && context.check() != OK) {
			return context.check();
		}
		const uint32_t local = node.tile.leaf_source_index[i];
		if (local >= global_indices.size()) {
			return context.fail(ERR_INVALID_DATA);
		}
		node.tile.leaf_source_index[i] = global_indices[local];
	}
	if (origin_centred || node.indexed || (node.record.flags & kNodeFlagGroupedLeaf) != 0u) {
		GaussianSplatHlodNode &root = node.tile.tree.nodes[0];
		if (!root.is_leaf()) {
			return context.fail(ERR_INVALID_DATA);
		}
		root.cell = node.record.cell;
		root.flags = node.record.flags;
		const SplatSpan payload = { node.tile.leaf_gaussians.ptr(), node.tile.leaf_sh_high_order.ptr(),
			node.input_count, context.info.sh_high_order_count };
		finish_metrics(root, payload, nullptr, 0u);
	}
	// Stitching consumes each frontier record's completed root metrics and
	// payload counts; local child indices remain available for BFS expansion.
	node.record = node.tile.tree.nodes[0];
#ifdef TESTS_ENABLED
	if (context.params.test_hooks && context.params.test_hooks->tile_completed) {
		context.params.test_hooks->tile_completed(context.params.test_hooks->userdata);
	}
#endif
	return context.check();
}

void worker_entry(void *p_userdata) {
	Worker &worker = *static_cast<Worker *>(p_userdata);
	worker.result = bake_tile(worker);
}

} // namespace

Error bake_tiles(Context &p_context) {
	uint32_t work_count = 0;
	for (const PlanNode &node : p_context.plan) {
		if (node.work) {
			++work_count;
		}
	}
	p_context.report.tiles_planned = work_count;
	if (work_count == 0u || p_context.params.worker_count == 0u) {
		return p_context.fail(ERR_INVALID_DATA);
	}
	uint32_t capacity = MIN(p_context.params.worker_count, work_count);
#ifndef THREADS_ENABLED
	capacity = 1u;
#endif
	// The exact reading bake_tile will do, before any of the long work starts.
	for (const PlanNode &node : p_context.plan) {
		if (!node.work) {
			continue;
		}
		if (p_context.check() != OK) {
			return p_context.check();
		}
		for (const Chunk &chunk : p_context.chunks) {
			if (chunk_may_select(p_context, node, chunk.info)) {
				p_context.report.tile_read_splats += chunk.info.splat_count;
			}
		}
	}
	uint32_t slow_passes = kSlowSourcePasses;
#ifdef TESTS_ENABLED
	if (p_context.params.test_hooks) {
		slow_passes = MIN(slow_passes, p_context.params.test_hooks->slow_source_passes);
	}
#endif
	const uint64_t passes = p_context.report.tile_read_splats / p_context.info.splat_count;
	uint32_t order_min = kOrderPassMinPasses;
#ifdef TESTS_ENABLED
	if (p_context.params.test_hooks) {
		order_min = p_context.params.test_hooks->order_pass_min;
	}
#endif
	if (passes >= order_min && order_pass(p_context, work_count, uint32_t(MIN(passes, uint64_t(UINT32_MAX)))) != OK) {
		return p_context.check();
	}
	const String warning = !p_context.order_path.is_empty() ? String() : slow_source_warning(p_context.report, p_context.info.splat_count, p_context.payload_bytes,
			capacity, p_context.params.max_tile_splats, slow_passes);
	if (!warning.is_empty()) {
		WARN_PRINT(warning);
	}
	const uint64_t worker_bytes = 2u * uint64_t(MAX(2u, capacity)) * (sizeof(Worker) + sizeof(Thread));
	if (!p_context.reserve(worker_bytes)) {
		return p_context.fail(ERR_OUT_OF_MEMORY);
	}
	LocalVector<Worker> workers;
	if (!fallible_resize(workers, capacity, "gs_hlod::tiled workers")) {
		p_context.release(worker_bytes);
		return p_context.fail(ERR_OUT_OF_MEMORY);
	}
	// A fixed tile envelope makes admission independent of world density once
	// the source exceeds the tile cap. Tiny worlds need only their actual input.
	// Each worker still carries an exact-input OfflineJob for its internal check.
	const uint32_t envelope_count = MIN(p_context.params.max_tile_splats, p_context.info.splat_count);
	OfflineJob envelope = p_context.job(envelope_count);
	if (!envelope.reserve(envelope_count, p_context.info.sh_high_order_count, 0u)) {
		p_context.release(worker_bytes);
		return p_context.fail(ERR_OUT_OF_MEMORY);
	}
	uint32_t next = 0;
	while (next < p_context.plan.size() && p_context.check() == OK) {
		uint32_t count = 0;
		while (next < p_context.plan.size() && count < capacity) {
			if (!p_context.plan[next].work) {
				++next;
				continue;
			}
			const uint32_t input_count = p_context.plan[next].input_count;
			OfflineJob job = p_context.job(input_count);
			if (!job.reserve(input_count, p_context.info.sh_high_order_count, 0u)) {
				p_context.fail(ERR_OUT_OF_MEMORY);
				break;
			}
			// The job formula includes gathered input and bake owners. Charge a
			// decoded source chunk, global-index map and native stack separately.
			const uint64_t maps_and_stack = 3u * uint64_t(envelope_count) * sizeof(uint32_t) + (uint64_t(8) << 20u);
			if (p_context.decode_bytes > UINT64_MAX - maps_and_stack) {
				p_context.fail(ERR_OUT_OF_MEMORY);
				break;
			}
			const uint64_t extra = p_context.decode_bytes + maps_and_stack;
			if (extra > UINT64_MAX - envelope.reserved) {
				p_context.fail(ERR_OUT_OF_MEMORY);
				break;
			}
			const uint64_t reserved = envelope.reserved * (p_context.params.measure_region_compression ? 2u : 1u) + extra;
			if (count > 0u && (p_context.live_reserved > p_context.params.limits.max_ram_bytes ||
					reserved > p_context.params.limits.max_ram_bytes - p_context.live_reserved)) {
				break; // A smaller admitted batch may still make progress.
			}
			// Only a single-worker refusal may evict optional sink RAM. Do not
			// evict merely to enlarge an already viable batch.
			if (!p_context.reserve(reserved)) {
				p_context.fail(ERR_OUT_OF_MEMORY);
				break;
			}
			Worker &worker = workers[count++];
			worker.context = &p_context;
			worker.node = next++;
			worker.job = job;
			worker.reserved = reserved;
			worker.result = OK;
		}
		// Every reservation is fixed before any thread starts; only the
		// coordinator updates the ledger, after draining the entire batch.
		for (uint32_t i = 0; i < count && p_context.check() == OK; ++i) {
#ifdef THREADS_ENABLED
			if (count > 1u) {
				if (!bake_allocation_probe(sizeof(Thread), "gs_hlod::tiled thread")) {
					p_context.fail(ERR_OUT_OF_MEMORY);
					break;
				}
				workers[i].thread = memnew(Thread);
				if (workers[i].thread->start(worker_entry, &workers[i]) == Thread::UNASSIGNED_ID) {
					memdelete(workers[i].thread);
					workers[i].thread = nullptr;
					p_context.fail(ERR_OUT_OF_MEMORY);
					break;
				}
			} else
#endif
			{
				worker_entry(&workers[i]);
			}
		}
		for (uint32_t i = 0; i < count; ++i) {
			Worker &worker = workers[i];
			if (worker.thread) {
				worker.thread->wait_to_finish();
				memdelete(worker.thread);
				worker.thread = nullptr;
			}
		}
		// Gathered inputs, merge scratch and native stacks are now gone. Retain
		// the actual allocated result capacities until emission, releasing the
		// rest before sink metadata growth; a full batch cannot starve its drain.
		for (uint32_t i = 0; i < count; ++i) {
			Worker &worker = workers[i];
			const BakeResult &tile = p_context.plan[worker.node].tile;
			p_context.report.region_keyed_interior_bytes += tile.tree.bake_stats.region_keyed_interior_bytes;
			p_context.report.single_region_interior_bytes += tile.tree.bake_stats.single_region_interior_bytes;
			const uint64_t retained =
					(uint64_t(tile.leaf_gaussians.get_capacity()) + tile.tree.interior_gaussians.get_capacity()) * sizeof(Gaussian) +
					(uint64_t(tile.leaf_sh_high_order.get_capacity()) + tile.tree.interior_sh_high_order.get_capacity()) * sizeof(Vector3) +
					uint64_t(tile.leaf_source_index.get_capacity()) * sizeof(uint32_t) +
					uint64_t(tile.tree.nodes.get_capacity()) * sizeof(GaussianSplatHlodNode);
			if (retained > worker.reserved) {
				p_context.fail(ERR_OUT_OF_MEMORY);
			} else {
				p_context.release(worker.reserved - retained);
				worker.reserved = retained;
			}
		}
		// No sink callback or metadata-vector growth may overlap a worker: the
		// plan is immutable while workers hold references into it. Batch join is
		// the synchronization boundary; sink/ledger fields have one thread owner.
		for (uint32_t i = 0; i < count; ++i) {
			Worker &worker = workers[i];
			if (worker.result == OK && !p_context.plan[worker.node].tile.tree.nodes.is_empty()) {
				++p_context.report.tiles_baked;
				p_context.report.largest_tile_splats = MAX(p_context.report.largest_tile_splats, p_context.plan[worker.node].input_count);
				p_context.report.stitch_levels = MAX(p_context.report.stitch_levels, p_context.plan[worker.node].depth);
				if (p_context.check() == OK) {
					const Error emitted = emit_tile(p_context, worker.node);
					if (emitted != OK) {
						p_context.fail(emitted);
					}
				}
			}
			p_context.release(worker.reserved);
			worker.reserved = 0;
			if (p_context.check() == OK) {
				const Error stitched = stitch_ready(p_context, worker.node);
				if (stitched != OK) {
					p_context.fail(stitched);
				}
			}
		}
	}
	p_context.release(worker_bytes);
	p_context.report.order_corrupt = p_context.order_corrupt.load();
	p_context.end_order();
	return p_context.check();
}

} // namespace tiled_bake
} // namespace gs_hlod
