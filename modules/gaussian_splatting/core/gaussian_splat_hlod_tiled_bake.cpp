#include "gaussian_splat_hlod_tiled_bake.h"
#include "gaussian_splat_hlod_tiled_internal.h"

#include "core/os/os.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <utility>

namespace gs_hlod {
namespace tiled_bake {

Error Context::fail(Error p_code, const String &p_reason) {
	int expected = OK;
	if (failure.compare_exchange_strong(expected, int(p_code)) && !p_reason.is_empty()) {
		MutexLock lock(failure_reason_mutex);
		failure_reason = p_reason;
	}
	return Error(failure.load());
}

Error Context::check() {
	const Error stopped = Error(failure.load());
	if (stopped != OK) {
		return stopped;
	}
	uint64_t now;
#ifdef TESTS_ENABLED
	if (params.test_hooks && params.test_hooks->clock_usec) {
		now = params.test_hooks->clock_usec(params.test_hooks->userdata);
	} else
#endif
	{
		now = OS::get_singleton()->get_ticks_usec();
	}
	if (now >= params.limits.deadline_usec) {
		return fail(ERR_TIMEOUT);
	}
	if (params.limits.cancel && params.limits.cancel->load()) {
		return fail(ERR_SKIP);
	}
	return OK;
}

void Context::end_order() {
	const bool had_file = !order_path.is_empty();
	order_path = String();
	order_blocks.reset();
	release(order_table_reserved);
	order_table_reserved = 0;
	if (had_file && check() == OK) {
		const Error ended = sink.end_order_file();
		if (ended != OK) {
			fail(ended);
		}
	}
}

bool Context::reserve(uint64_t p_bytes) {
	if (live_reserved > params.limits.max_ram_bytes || p_bytes > params.limits.max_ram_bytes - live_reserved) {
		const Error trimmed = sink.trim_memory();
		if (trimmed != OK) {
			fail(trimmed);
			return false;
		}
		if (!order_path.is_empty() && (live_reserved > params.limits.max_ram_bytes || p_bytes > params.limits.max_ram_bytes - live_reserved)) {
			// The order pass is optional too. A build that fits without it must not fail with
			// it, so the remaining tiles read the source. Workers book the same either way.
			report.order_skipped = true;
			WARN_PRINT("HLOD bake: the input is not in spatial order, and there is not enough memory to keep its sorted copy; the remaining tiles read the source directly.");
			end_order();
		}
		if (live_reserved > params.limits.max_ram_bytes || p_bytes > params.limits.max_ram_bytes - live_reserved) {
			return false; // scheduler may drain the current batch and retry
		}
	}
	live_reserved += p_bytes;
	report.peak_reserved_bytes = MAX(report.peak_reserved_bytes, live_reserved);
	return true;
}

void Context::release(uint64_t p_bytes) {
	live_reserved -= p_bytes;
}

bool Context::reserve_metadata(uint32_t p_nodes) {
	const uint64_t external = sink.reservation_bytes(p_nodes);
	const uint64_t local = uint64_t(p_nodes) * 4096u;
	if (external > UINT64_MAX - local) {
		return false;
	}
	const uint64_t required = external + local;
	if (required > metadata_reserved && !reserve(required - metadata_reserved)) {
		return false;
	}
	if (required < metadata_reserved) {
		release(metadata_reserved - required);
	}
	metadata_reserved = required;
	return true;
}

namespace {

bool finite_gaussian(const Gaussian &p_g) {
	const float fields[] = { p_g.position.x, p_g.position.y, p_g.position.z,
		p_g.scale.x, p_g.scale.y, p_g.scale.z, p_g.rotation.x, p_g.rotation.y, p_g.rotation.z, p_g.rotation.w,
		p_g.opacity, p_g.sh_dc.r, p_g.sh_dc.g, p_g.sh_dc.b, p_g.sh_dc.a,
		p_g.sh_1[0].x, p_g.sh_1[0].y, p_g.sh_1[0].z, p_g.sh_1[1].x, p_g.sh_1[1].y, p_g.sh_1[1].z,
		p_g.sh_1[2].x, p_g.sh_1[2].y, p_g.sh_1[2].z, p_g.area, p_g.normal.x, p_g.normal.y, p_g.normal.z,
		p_g.stroke_age, p_g.brush_axes.x, p_g.brush_axes.y };
	for (float f : fields) {
		if (!std::isfinite(f)) {
			return false;
		}
	}
	return true;
}

} // namespace

Error Context::read(uint32_t p_chunk, TiledBakeChunk &r_chunk) {
	if (check() != OK) {
		return check();
	}
	if (p_chunk >= chunks.size()) {
		return fail(ERR_INVALID_DATA);
	}
	String reason;
	const Chunk &chunk = chunks[p_chunk];
	const Error code = source.read_chunk(chunk.source_id, r_chunk, &reason);
	if (code != OK) {
		return fail(code == ERR_OUT_OF_MEMORY || code == ERR_TIMEOUT || code == ERR_SKIP ? code : ERR_INVALID_DATA);
	}
	if (r_chunk.gaussians.size() != chunk.info.splat_count ||
			r_chunk.sh_high_order.size() != uint64_t(chunk.info.splat_count) * info.sh_high_order_count) {
		return fail(ERR_INVALID_DATA);
	}
	// Validate every decoded snapshot, including its advertised closed bounds.
	const Vector3 chunk_end = chunk.info.centre_bounds.get_end();
	for (uint32_t i = 0; i < chunk.info.splat_count; ++i) {
		if ((i & 4095u) == 0u && check() != OK) {
			return check();
		}
		const Gaussian &g = r_chunk.gaussians[i];
		if (!finite_gaussian(g)) {
			return fail(ERR_INVALID_DATA);
		}
		for (int a = 0; a < 3; ++a) {
			const double lo = chunk.info.centre_bounds.position[a];
			const double hi = chunk_end[a];
			if (double(g.position[a]) < lo || double(g.position[a]) > hi) {
				return fail(ERR_INVALID_DATA);
			}
		}
		for (uint32_t c = 0; c < info.sh_high_order_count; ++c) {
			const Vector3 &sh = r_chunk.sh_high_order[uint64_t(i) * info.sh_high_order_count + c];
			if (!sh.is_finite()) {
				return fail(ERR_INVALID_DATA);
			}
		}
	}
	return check();
}

OfflineJob Context::job(uint32_t p_count) const {
	OfflineJob result;
	result.input = p_count;
	result.nodes = tiled_bake::node_bound(p_count, candidate());
	result.prepared = MIN(uint64_t(UINT32_MAX), uint64_t(p_count) + (uint64_t(p_count) + 2u) / 3u + result.nodes);
	result.scratch = params.limits.max_ram_bytes;
	result.output = params.limits.max_ram_bytes;
	result.deadline = params.limits.deadline_usec;
	// MERGE_ONLY never allocates the quality raster. Keep every other term of
	// D2-1's formula and its independent admission recheck unchanged.
	result.metric.scratch_peak_bytes = 0;
	result.check_callback = Context::check_job;
	result.check_userdata = const_cast<Context *>(this);
	return result;
}

namespace {

struct Reservation {
	Context &context;
	uint64_t bytes = 0;
	explicit Reservation(Context &p_context) : context(p_context) {}
	~Reservation() { context.release(bytes); }
	bool take(uint64_t p_bytes) {
		if (!context.reserve(p_bytes)) {
			context.fail(ERR_OUT_OF_MEMORY);
			return false;
		}
		bytes += p_bytes;
		return true;
	}
};

struct Counts {
#ifdef TESTS_ENABLED
	CoverageScale scale;
#endif
	uint32_t count = 0;
	Vector3 first;
	Vector3 lo;
	Vector3 hi;
	bool identical = true;
	void add(const Counts &p_other) {
		if (p_other.count == 0u) {
			return;
		}
		if (count == 0u) {
			*this = p_other;
			return;
		}
		identical = identical && p_other.identical && std::memcmp(&first, &p_other.first, sizeof(Vector3)) == 0;
#ifdef TESTS_ENABLED
		scale.add(p_other.scale);
#endif
		for (int a = 0; a < 3; ++a) {
			lo[a] = MIN(lo[a], p_other.lo[a]);
			hi[a] = MAX(hi[a], p_other.hi[a]);
		}
		count += p_other.count; // disjoint subsets of the validated uint32 input
	}
	void add(const Gaussian &p_g, bool p_candidate) {
		Counts one;
		one.count = 1;
		one.first = one.lo = one.hi = p_g.position;
#ifdef TESTS_ENABLED
		if (p_candidate) { one.scale.observe(p_g); }
#else
		(void)p_candidate;
#endif
		add(one);
	}
};

static uint8_t fine_octants(const Counts *p_counts) {
#ifdef TESTS_ENABLED
	double coarse = 0.0;
	for (uint32_t c = 0; c < kMaxChildren; ++c) {
		coarse = MAX(coarse, p_counts[c].scale.smallest);
	}
	uint8_t mask = 0;
	for (uint32_t c = 0; c < kMaxChildren; ++c) {
		if (p_counts[c].scale.fine(p_counts[c].count, coarse)) { mask |= uint8_t(1u << c); }
	}
	return mask;
#else
	(void)p_counts;
	return 0;
#endif
}

struct Bin {
	GaussianSplatHlodCell cell;
	Counts counts;
};

// Fallible open-addressed histogram. 512 reserved bytes per bin cover bins,
// hash slots, vector growth and simultaneous old/new/allocation-probe storage.
// No per-splat partition or payload is retained in the spatial histogram.
class Histogram {
	Context &context;
	Reservation memory;
	LocalVector<uint32_t> slots; // bin id + 1; zero is empty
	static uint64_t hash(const GaussianSplatHlodCell &p_cell) {
		uint64_t h = uint64_t(p_cell.e) * 0x9e3779b97f4a7c15ull;
		for (int64_t v : { p_cell.ix, p_cell.iy, p_cell.iz }) {
			uint64_t x = uint64_t(v);
			x = (x ^ (x >> 30u)) * 0xbf58476d1ce4e5b9ull;
			x = (x ^ (x >> 27u)) * 0x94d049bb133111ebull;
			h ^= x ^ (x >> 31u);
			h = (h << 21u) | (h >> 43u);
		}
		return h;
	}
	bool grow_slots(uint32_t p_size) {
		LocalVector<uint32_t> next;
		if (!fallible_resize(next, p_size, "gs_hlod::tiled histogram slots")) {
			context.fail(ERR_OUT_OF_MEMORY);
			return false;
		}
		for (uint32_t &s : next) {
			s = 0;
		}
		for (uint32_t i = 0; i < bins.size(); ++i) {
			uint32_t s = uint32_t(hash(bins[i].cell)) & (p_size - 1u);
			while (next[s] != 0u) {
				s = (s + 1u) & (p_size - 1u);
			}
			next[s] = i + 1u;
		}
		slots = std::move(next);
		return true;
	}

public:
	bool full = false;
	LocalVector<Bin> bins;
	explicit Histogram(Context &p_context) : context(p_context), memory(p_context) {}
	const Counts *find(const GaussianSplatHlodCell &p_cell) const {
		if (slots.is_empty()) {
			return nullptr;
		}
		uint32_t s = uint32_t(hash(p_cell)) & (slots.size() - 1u);
		while (slots[s] != 0u) {
			const Bin &bin = bins[slots[s] - 1u];
			if (bin.cell == p_cell) {
				return &bin.counts;
			}
			s = (s + 1u) & (slots.size() - 1u);
		}
		return nullptr;
	}
	bool add(const GaussianSplatHlodCell &p_cell, const Counts &p_counts) {
		if (p_counts.count == 0u) {
			return true;
		}
		if (const Counts *existing = find(p_cell)) {
			const_cast<Counts *>(existing)->add(p_counts);
			return true;
		}
		// At most 4 MiB regardless of occupied source cells. Retry at a coarser
		// lattice if this fills; child_counts rereads descendants exactly.
		uint32_t cap = 8192u;
#ifdef TESTS_ENABLED
		if (context.params.test_hooks) {
			cap = MAX(1u, MIN(cap, context.params.test_hooks->histogram_max_bins));
		}
#endif
		if (bins.size() >= cap) {
			full = true;
			return false;
		}
		if (!memory.take(512u)) {
			context.fail(ERR_OUT_OF_MEMORY);
			return false;
		}
		if (slots.is_empty() || uint64_t(bins.size() + 1u) * 2u > slots.size()) {
			if (!grow_slots(slots.is_empty() ? 8u : slots.size() * 2u)) {
				return false;
			}
		}
		const uint32_t id = bins.size();
		if (!fallible_resize(bins, uint64_t(id) + 1u, "gs_hlod::tiled histogram bins")) {
			context.fail(ERR_OUT_OF_MEMORY);
			return false;
		}
		bins[id].cell = p_cell;
		bins[id].counts = p_counts;
		uint32_t s = uint32_t(hash(p_cell)) & (slots.size() - 1u);
		while (slots[s] != 0u) {
			s = (s + 1u) & (slots.size() - 1u);
		}
		slots[s] = id + 1u;
		return true;
	}
};

int64_t parent_index(int64_t p_index) {
	return p_index >= 0 ? p_index / 2 : (p_index + 1) / 2 - 1;
}

bool cell_at(const Vector3 &p_position, int32_t p_exponent, GaussianSplatHlodCell &r_cell) {
	r_cell.e = p_exponent;
	const double edge = std::ldexp(1.0, p_exponent);
	int64_t indices[3];
	for (int a = 0; a < 3; ++a) {
		const double v = std::floor(double(p_position[a]) / edge);
		if (!std::isfinite(v) || std::abs(v) >= double(kMaxCellIndexMagnitude)) {
			return false;
		}
		indices[a] = int64_t(v);
	}
	r_cell.ix = indices[0];
	r_cell.iy = indices[1];
	r_cell.iz = indices[2];
	return true;
}

void region(const GaussianSplatHlodNode &p_node, double r_lo[3], double &r_edge) {
	r_edge = std::ldexp(1.0, p_node.cell.e);
	if (p_node.flags & kNodeFlagOriginCentredRoot) {
		r_lo[0] = r_lo[1] = r_lo[2] = -r_edge;
		r_edge *= 2.0;
	} else {
		r_lo[0] = double(p_node.cell.ix) * r_edge;
		r_lo[1] = double(p_node.cell.iy) * r_edge;
		r_lo[2] = double(p_node.cell.iz) * r_edge;
	}
}

bool contains(const GaussianSplatHlodNode &p_node, const Vector3 &p_position) {
	double lo[3], edge;
	region(p_node, lo, edge);
	for (int a = 0; a < 3; ++a) {
		if (double(p_position[a]) < lo[a] || double(p_position[a]) >= lo[a] + edge) {
			return false;
		}
	}
	return true;
}

bool intersects(const GaussianSplatHlodNode &p_node, const AABB &p_bounds) {
	double lo[3], edge;
	region(p_node, lo, edge);
	const Vector3 end = p_bounds.get_end();
	for (int a = 0; a < 3; ++a) {
		const double lower = p_bounds.position[a];
		const double upper = end[a];
		if (upper < lo[a] || lower >= lo[a] + edge) {
			return false;
		}
	}
	return true;
}

GaussianSplatHlodCell child_cell(const GaussianSplatHlodNode &p_node, uint32_t p_octant) {
	GaussianSplatHlodCell cell;
	const int64_t x = int64_t(p_octant & 1u);
	const int64_t y = int64_t((p_octant >> 1u) & 1u);
	const int64_t z = int64_t((p_octant >> 2u) & 1u);
	if (p_node.flags & kNodeFlagOriginCentredRoot) {
		cell.e = p_node.cell.e;
		cell.ix = x - 1;
		cell.iy = y - 1;
		cell.iz = z - 1;
	} else {
		cell.e = p_node.cell.e - 1;
		cell.ix = p_node.cell.ix * 2 + x;
		cell.iy = p_node.cell.iy * 2 + y;
		cell.iz = p_node.cell.iz * 2 + z;
	}
	return cell;
}

uint64_t spread21(uint64_t p_value) {
	p_value &= 0x1fffffu;
	p_value = (p_value | (p_value << 32u)) & 0x1f00000000ffffull;
	p_value = (p_value | (p_value << 16u)) & 0x1f0000ff0000ffull;
	p_value = (p_value | (p_value << 8u)) & 0x100f00f00f00f00full;
	p_value = (p_value | (p_value << 4u)) & 0x10c30c30c30c30c3ull;
	p_value = (p_value | (p_value << 2u)) & 0x1249249249249249ull;
	return p_value;
}

// The overfull cells below the finest histogram cell, counted one lattice level per read of
// the source before the planner walks the tree. The planner only looks the counts up, so the
// order of the plan does not depend on this. Whatever does not fit is left out, and the
// planner reads the source for that cell alone.
class LevelCounts {
	struct Cell {
		int64_t index[3] = {};
		uint32_t total = 0;
		uint32_t counts[kMaxChildren] = {};
		uint8_t identical = 0; // one bit per octant
		uint8_t fine_mask = 0; // all fine cells are delegated to a worker, never split by walk()
		bool counted = false;
		bool beside = false; // split as a node beside an overfull sibling (#1741 parent rule)
		bool operator<(const Cell &p_other) const {
			return std::lexicographical_compare(index, index + 3, p_other.index, p_other.index + 3);
		}
	};
	static constexpr uint32_t kLevels = 32;
	// Kept until the plan is complete. Below the native stack and the tile envelope that every
	// worker books afterwards, so it cannot fail a bake that would otherwise fit.
	static constexpr uint64_t kKeptBytes = uint64_t(4) << 20;
	// Eight octants per cell, held twice by the allocation probe.
	static constexpr uint64_t kWorkBytes = 2u * kMaxChildren * sizeof(Counts);

	Context &context;
	Reservation memory;
	LocalVector<Cell> levels[kLevels];
	int32_t fine = 0;

	uint64_t room() const {
		const uint64_t limit = context.params.limits.max_ram_bytes;
		return limit > context.live_reserved ? limit - context.live_reserved : 0u;
	}
	static constexpr uint32_t kQuarter = kMaxNodeSplats / 4u;
	// The planner divides such a cell in space, whatever its ancestors are.
	bool overfull(uint32_t p_count, bool p_identical) const {
		return p_count > MAX(kMaxNodeSplats, context.params.max_tile_splats) && !p_identical;
	}
	// #1741: the children of a split cell that the planner splits again, as Planner::split decides it. A cell with an
	// overfull child splits every child over a quarter leaf; the children up to a leaf are then beside nodes, which
	// split once (into leaves). Others split only when overfull. A beside cell's children are never split.
	template <typename Visit>
	void each_split_child(const Cell &p_parent, int32_t p_child_exponent, Visit p_visit) const {
		if (p_parent.beside) {
			return;
		}
		bool spread = false;
		for (uint32_t c = 0; c < kMaxChildren; ++c) {
			spread = spread || p_parent.counts[c] > kMaxNodeSplats;
		}
		Cell cell;
		for (uint32_t c = 0; c < kMaxChildren; ++c) {
			const uint32_t count = p_parent.counts[c];
			const bool identical = (p_parent.identical >> c) & 1u;
			const bool beside = spread && count > kQuarter && count <= kMaxNodeSplats;
			if (!(beside ? count > kQuarter && !identical && p_child_exponent > kMinCellExponent : overfull(count, identical))) {
				continue;
			}
			for (uint32_t a = 0; a < 3u; ++a) {
				cell.index[a] = p_parent.index[a] * 2 + int64_t((c >> a) & 1u);
			}
			cell.total = count;
			cell.beside = beside;
			p_visit(cell);
		}
	}
	// The cells at the finest histogram exponent that the planner splits, found by its own walk over the histogram
	// from the root (the counts above that exponent are all in the histogram).
	template <typename Visit>
	void walk(const GaussianSplatHlodNode &p_record, const Counts &p_counts, bool p_beside, Visit &p_visit) const {
		const bool root = (p_record.flags & kNodeFlagOriginCentredRoot) != 0u;
		if (p_counts.count <= (p_beside ? kQuarter : kMaxNodeSplats) ||
				(!p_beside && p_counts.count <= context.params.max_tile_splats && !root)) {
			return;
		}
		if (p_counts.identical || (!root && p_record.cell.e <= kMinCellExponent)) {
			return;
		}
		if (p_record.cell.e == fine && !root) {
			Cell cell;
			cell.index[0] = p_record.cell.ix;
			cell.index[1] = p_record.cell.iy;
			cell.index[2] = p_record.cell.iz;
			cell.total = p_counts.count;
			cell.beside = p_beside;
			p_visit(cell);
			return;
		}
		if (child_cell(p_record, 0).e < fine) {
			return; // the planner reads such a cell alone
		}
		if (p_beside) {
			return; // a beside cell splits into leaves only
		}
		Counts counts[kMaxChildren];
		bool spread = false;
		for (uint32_t c = 0; c < kMaxChildren; ++c) {
			if (const Counts *found = histogram->find(child_cell(p_record, c))) {
				counts[c] = *found;
			}
			spread = spread || counts[c].count > kMaxNodeSplats;
		}
		for (uint32_t c = 0; c < kMaxChildren; ++c) {
			if (counts[c].count > (spread ? kQuarter : kMaxNodeSplats)) {
				GaussianSplatHlodNode child;
				child.cell = child_cell(p_record, c);
				walk(child, counts[c], spread && counts[c].count <= kMaxNodeSplats, p_visit);
			}
		}
	}
	static void find_batch(const LocalVector<Cell> &p_cells, uint32_t p_from, uint32_t p_to, const GaussianSplatHlodCell &p_cell, uint32_t &r_found) {
		Cell key;
		key.index[0] = p_cell.ix;
		key.index[1] = p_cell.iy;
		key.index[2] = p_cell.iz;
		const Cell *end = p_cells.ptr() + p_to;
		const Cell *at = std::lower_bound(p_cells.ptr() + p_from, end, key);
		r_found = at != end && !(key < *at) ? uint32_t(at - p_cells.ptr()) : p_to;
	}

	// One read of the source for the cells [p_from, p_to) of one level.
	Error count(LocalVector<Cell> &r_cells, int32_t p_exponent, uint32_t p_from, uint32_t p_to) {
		LocalVector<Counts> work;
		if (!fallible_resize(work, uint64_t(p_to - p_from) * kMaxChildren, "gs_hlod::tiled level counts")) {
			return context.fail(ERR_OUT_OF_MEMORY);
		}
		for (Counts &counts : work) {
			counts = Counts();
		}
		++context.report.plan_count_passes;
		const double half = std::ldexp(0.5, p_exponent);
		TiledBakeChunk chunk;
		for (uint32_t id : context.ordered_chunks) {
			bool wanted = false;
			GaussianSplatHlodNode node;
			node.cell.e = p_exponent;
			for (uint32_t i = p_from; i < p_to && !wanted; ++i) {
				node.cell.ix = r_cells[i].index[0];
				node.cell.iy = r_cells[i].index[1];
				node.cell.iz = r_cells[i].index[2];
				wanted = intersects(node, context.chunks[id].info.centre_bounds);
			}
			if (!wanted) {
				continue;
			}
			if (context.read(id, chunk) != OK) {
				return context.check();
			}
			for (uint32_t i = 0; i < chunk.gaussians.size(); ++i) {
				if ((i & 4095u) == 0u && context.check() != OK) {
					return context.check();
				}
				const Vector3 &p = chunk.gaussians[i].position;
				GaussianSplatHlodCell cell;
				uint32_t found = p_to;
				if (cell_at(p, p_exponent, cell)) {
					find_batch(r_cells, p_from, p_to, cell, found);
				}
				if (found < p_to) {
					const uint32_t octant = (double(p.x) >= double(2 * cell.ix + 1) * half ? 1u : 0u) |
							(double(p.y) >= double(2 * cell.iy + 1) * half ? 2u : 0u) | (double(p.z) >= double(2 * cell.iz + 1) * half ? 4u : 0u);
					work[(found - p_from) * kMaxChildren + octant].add(chunk.gaussians[i], context.candidate());
				}
			}
		}
		for (uint32_t i = p_from; i < p_to; ++i) {
			Cell &cell = r_cells[i];
			uint64_t sum = 0;
			for (uint32_t c = 0; c < kMaxChildren; ++c) {
				const Counts &counts = work[(i - p_from) * kMaxChildren + c];
				cell.counts[c] = counts.count;
				cell.identical |= uint8_t(counts.identical ? 1u << c : 0u);
				sum += counts.count;
			}
			if (context.candidate()) { cell.fine_mask = fine_octants(work.ptr() + (i - p_from) * kMaxChildren); }
			cell.counted = sum == cell.total; // otherwise the planner reads and judges it
		}
		return context.check();
	}

	template <typename Visit>
	void each_overfull(uint32_t p_level, Visit p_visit) const {
		if (p_level == 0u) {
			walk(root, root_total, false, p_visit);
			return;
		}
		for (const Cell &parent : levels[p_level - 1u]) {
			if (parent.counted) {
				each_split_child(parent, fine - int32_t(p_level), p_visit);
			}
		}
	}
	// Level 0 comes from walk() over the histogram from the root.
	const Histogram *histogram = nullptr;
	GaussianSplatHlodNode root;
	Counts root_total;

public:
	explicit LevelCounts(Context &p_context) : context(p_context), memory(p_context) {}

	Error build(const Histogram &p_histogram, int32_t p_fine, const GaussianSplatHlodNode &p_root, const Counts &p_total) {
		fine = p_fine;
		const uint64_t before = context.live_reserved;
		histogram = &p_histogram;
		root = p_root;
		root_total = p_total;
		for (uint32_t level = 0; level < kLevels && fine - int32_t(level) > kMinCellExponent; ++level) {
			uint64_t found = 0;
			each_overfull(level, [&found](const Cell &) { ++found; });
			const uint64_t kept = 2u * MAX(found, uint64_t(2)) * sizeof(Cell); // twice: the allocation probe
			if (found == 0u || kept > kKeptBytes - memory.bytes || kept > room()) {
				break;
			}
			LocalVector<Cell> &cells = levels[level];
			if (!memory.take(kept)) {
				return context.check();
			}
			if (!fallible_resize(cells, found, "gs_hlod::tiled level cells")) {
				return context.fail(ERR_OUT_OF_MEMORY);
			}
			uint32_t next = 0;
			each_overfull(level, [&](const Cell &p_cell) { cells[next++] = p_cell; });
			std::sort(cells.ptr(), cells.ptr() + cells.size());
			for (uint32_t from = 0; from < cells.size();) {
				uint64_t available = room();
				available = available > context.decode_bytes ? available - context.decode_bytes : 0u;
#ifdef TESTS_ENABLED
				if (context.params.test_hooks) {
					available = MIN(available, context.params.test_hooks->plan_count_bytes);
				}
#endif
				const uint32_t batch = uint32_t(MIN(uint64_t(cells.size() - from), available / kWorkBytes));
				if (batch == 0u) {
					return context.check();
				}
				Reservation work(context);
				if (!work.take(batch * kWorkBytes + context.decode_bytes)) {
					return context.check();
				}
				context.report.plan_count_bytes = MAX(context.report.plan_count_bytes, context.live_reserved - before);
				if (count(cells, fine - int32_t(level), from, from + batch) != OK) {
					return context.check();
				}
				from += batch;
			}
		}
		return context.check();
	}

	// Retain the decision for all siblings together, without eight scale ranges per cached cell.
	bool find(const GaussianSplatHlodNode &p_node, Counts r_counts[kMaxChildren], uint8_t &r_fine_mask) const {
		const int64_t level = int64_t(fine) - p_node.cell.e;
		if ((p_node.flags & kNodeFlagOriginCentredRoot) || level < 0 || level >= int64_t(kLevels)) {
			return false;
		}
		const LocalVector<Cell> &cells = levels[level];
		uint32_t at = 0;
		find_batch(cells, 0u, cells.size(), p_node.cell, at);
		if (at >= cells.size() || !cells[at].counted) {
			return false;
		}
		r_fine_mask = cells[at].fine_mask;
		for (uint32_t c = 0; c < kMaxChildren; ++c) {
			r_counts[c].count = cells[at].counts[c];
			r_counts[c].identical = (cells[at].identical >> c) & 1u;
		}
		return true;
	}
};

struct IndexEntry {
	uint64_t key = 0;
	uint32_t global = 0;
};

class Planner {
	Context &context;
	Histogram &histogram;
	const LevelCounts &levels;
	int32_t fine_exponent;

	uint32_t add_child(uint32_t p_parent, const GaussianSplatHlodCell &p_cell, uint32_t p_count, uint32_t p_flags) {
		if (context.plan.size() >= context.node_bound || context.plan[p_parent].depth + 1u > kMaxHeight ||
				context.plan[p_parent].record.child_count >= kMaxChildren) {
			context.fail(ERR_INVALID_DATA);
			return kNoParent;
		}
		const uint32_t id = context.plan.size();
		if (!context.reserve_metadata(id + 1u) ||
				!fallible_resize(context.plan, uint64_t(id) + 1u, "gs_hlod::tiled plan")) {
			context.fail(ERR_OUT_OF_MEMORY);
			return kNoParent;
		}
		PlanNode &node = context.plan[id];
		node.record.cell = p_cell;
		node.record.flags = p_flags;
		node.record.parent = p_parent;
		node.parent = p_parent;
		node.input_count = p_count;
		node.depth = context.plan[p_parent].depth + 1u;
		PlanNode &parent = context.plan[p_parent];
		parent.children[parent.record.child_count++] = id;
		parent.record.flags = (parent.record.flags & ~kNodeFlagKindMask) | NODE_KIND_MERGED;
		return id;
	}

	Error child_counts(uint32_t p_node, Counts r_counts[kMaxChildren], uint8_t &r_fine_mask) {
		const GaussianSplatHlodNode record = context.plan[p_node].record;
		if (child_cell(record, 0).e >= fine_exponent) {
			for (uint32_t c = 0; c < kMaxChildren; ++c) {
				if (const Counts *found = histogram.find(child_cell(record, c))) {
					r_counts[c] = *found;
				}
			}
			if (context.candidate()) { r_fine_mask = fine_octants(r_counts); }
		} else if (!levels.find(record, r_counts, r_fine_mask)) {
			// An overfull fine cell LevelCounts had no room for: read it alone
			// instead of retaining a splat-sized partition.
			++context.report.plan_cell_reads;
			Reservation decode(context);
			if (!decode.take(context.decode_bytes)) {
				return context.check();
			}
			TiledBakeChunk chunk;
			double lo[3], edge;
			region(record, lo, edge);
			for (uint32_t id : context.ordered_chunks) {
				if (!intersects(record, context.chunks[id].info.centre_bounds)) {
					continue;
				}
				if (context.read(id, chunk) != OK) {
					return context.check();
				}
				for (uint32_t i = 0; i < chunk.gaussians.size(); ++i) {
					if ((i & 4095u) == 0u && context.check() != OK) {
						return context.check();
					}
					const Vector3 &p = chunk.gaussians[i].position;
					if (contains(record, p)) {
						const uint32_t octant = (double(p.x) >= lo[0] + edge * 0.5 ? 1u : 0u) |
								(double(p.y) >= lo[1] + edge * 0.5 ? 2u : 0u) | (double(p.z) >= lo[2] + edge * 0.5 ? 4u : 0u);
						r_counts[octant].add(chunk.gaussians[i], context.candidate());
					}
				}
			}
			if (context.candidate()) { r_fine_mask = fine_octants(r_counts); }
		}
		uint64_t sum = 0;
		for (uint32_t c = 0; c < kMaxChildren; ++c) {
			sum += r_counts[c].count;
		}
		return sum == context.plan[p_node].input_count ? context.check() : context.fail(ERR_INVALID_DATA);
	}

	Error index_group(uint32_t p_node, uint32_t p_first_chunk, uint32_t p_chunks,
			uint32_t p_total, uint32_t p_origin_flags, uint32_t p_root,
			IndexEntry &r_lower, bool &r_has_lower) {
		if (context.check() != OK) {
			return context.check();
		}
		const GaussianSplatHlodCell cell = context.plan[p_node].record.cell;
		if (p_chunks <= kMaxChildren) {
			for (uint32_t c = 0; c < p_chunks; ++c) {
				const uint32_t begin = (p_first_chunk + c) * kMaxNodeSplats;
				const uint32_t count = MIN(kMaxNodeSplats, p_total - begin);
				const uint32_t id = add_child(p_node, cell, count, kNodeFlagSplitByIndex | p_origin_flags);
				if (id == kNoParent) {
					return context.check();
				}
				// Re-scan into a bounded max heap: exactly the next sorted leaf's
				// keys survive. This also handles arbitrary Morton ties through the
				// immutable global index, without a source-sized permutation table.
				Reservation memory(context);
				if (!memory.take(uint64_t(count) * sizeof(IndexEntry) * 3u + context.decode_bytes)) {
					return context.check();
				}
				LocalVector<IndexEntry> entries;
				if (!fallible_resize(entries, count, "gs_hlod::tiled bounded index heap")) {
					return context.fail(ERR_OUT_OF_MEMORY);
				}
				auto less = [](const IndexEntry &p_a, const IndexEntry &p_b) {
					return p_a.key < p_b.key || (p_a.key == p_b.key && p_a.global < p_b.global);
				};
				const GaussianSplatHlodNode root = context.plan[p_root].record;
				TiledBakeChunk decoded;
				uint32_t written = 0u;
				uint64_t remaining = 0u;
				for (uint32_t chunk_id : context.ordered_chunks) {
					if (!intersects(root, context.chunks[chunk_id].info.centre_bounds)) {
						continue;
					}
					if (context.read(chunk_id, decoded) != OK) {
						return context.check();
					}
					for (uint32_t j = 0; j < decoded.gaussians.size(); ++j) {
						if ((j & 4095u) == 0u && context.check() != OK) {
							return context.check();
						}
						const Vector3 &position = decoded.gaussians[j].position;
						if (!contains(root, position)) {
							continue;
						}
						const IndexEntry candidate = { index_key(root, position), context.chunks[chunk_id].info.first_splat + j };
						if (r_has_lower && !less(r_lower, candidate)) {
							continue;
						}
						++remaining;
						if (written < count) {
							entries[written++] = candidate;
							std::push_heap(entries.ptr(), entries.ptr() + written, less);
						} else if (less(candidate, entries[0])) {
							std::pop_heap(entries.ptr(), entries.ptr() + count, less);
							entries[count - 1u] = candidate;
							std::push_heap(entries.ptr(), entries.ptr() + count, less);
						}
					}
				}
				if (written != count || remaining != uint64_t(p_total) - begin) {
					return context.fail(ERR_INVALID_DATA);
				}
				PlanNode &leaf = context.plan[id];
				leaf.work = true;
				leaf.indexed = true;
				leaf.selection_has_lower = r_has_lower;
				leaf.selection_low_key = r_lower.key;
				leaf.selection_low_global = r_lower.global;
				leaf.selection_high_key = entries[0].key;
				leaf.selection_high_global = entries[0].global;
				r_lower = entries[0];
				r_has_lower = true;
			}
		} else {
			for (uint32_t g = 0; g < kMaxChildren; ++g) {
				const uint32_t first = p_first_chunk + uint32_t(uint64_t(p_chunks) * g / kMaxChildren);
				const uint32_t last = p_first_chunk + uint32_t(uint64_t(p_chunks) * (g + 1u) / kMaxChildren);
				const uint32_t begin = first * kMaxNodeSplats;
				const uint32_t end = uint32_t(MIN(uint64_t(p_total), uint64_t(last) * kMaxNodeSplats));
				const uint32_t id = add_child(p_node, cell, end - begin, kNodeFlagSplitByIndex | p_origin_flags);
				if (id == kNoParent || index_group(id, first, last - first, p_total, p_origin_flags,
						p_root, r_lower, r_has_lower) != OK) {
					return context.check();
				}
			}
		}
		return context.check();
	}

	Error split_by_index(uint32_t p_node) {
		const uint32_t count = context.plan[p_node].input_count;
		const uint32_t flags = context.plan[p_node].record.flags & kNodeFlagOriginCentredRoot;
		IndexEntry lower;
		bool has_lower = false;
		return index_group(p_node, 0u, uint32_t((uint64_t(count) + kMaxNodeSplats - 1u) / kMaxNodeSplats),
				count, flags, p_node, lower, has_lower);
	}

public:
	Planner(Context &p_context, Histogram &p_histogram, const LevelCounts &p_levels, int32_t p_fine_exponent) :
			context(p_context), histogram(p_histogram), levels(p_levels), fine_exponent(p_fine_exponent) {}

	// p_beside: the node sits beside an overfull sibling. It splits once, into leaves, if it holds more than a quarter
	// leaf in at least two octants, and stays a leaf otherwise (#1741 parent rule, the same as bake_world's octant loop
	// in gaussian_splat_hlod_bake.cpp, so a tiled bake keeps the in-core tree).
	Error split(uint32_t p_node, const Counts &p_counts, bool p_beside = false) {
		if (context.check() != OK) {
			return context.check();
		}
		static constexpr uint32_t kQuarter = kMaxNodeSplats / 4u;
		const GaussianSplatHlodNode record = context.plan[p_node].record;
		if (p_counts.count <= (p_beside ? kQuarter : kMaxNodeSplats) ||
				(!p_beside && p_counts.count <= context.params.max_tile_splats && !(record.flags & kNodeFlagOriginCentredRoot))) {
			context.plan[p_node].work = true;
			return OK;
		}
		if (p_counts.identical || (!(record.flags & kNodeFlagOriginCentredRoot) && record.cell.e <= kMinCellExponent)) {
			if (p_beside) {
				context.plan[p_node].work = true; // A leaf after all, as in bake_world.
				return OK;
			}
			return split_by_index(p_node);
		}
		Counts counts[kMaxChildren];
		uint8_t fine_mask = 0;
		if (child_counts(p_node, counts, fine_mask) != OK) {
			return context.check();
		}
		if (p_beside) {
			uint32_t occupied = 0u;
			for (uint32_t c = 0; c < kMaxChildren; ++c) {
				occupied += counts[c].count > 0u ? 1u : 0u;
			}
			if (occupied < 2u) {
				context.plan[p_node].work = true; // one child gains nothing: a leaf, as in bake_world
				return OK;
			}
		}
		bool overfull = p_beside;
		for (uint32_t c = 0; c < kMaxChildren; ++c) {
			overfull = overfull || counts[c].count > kMaxNodeSplats;
		}
		const uint32_t part = overfull ? kQuarter : kMaxNodeSplats;
		uint32_t group_count = 0, group_octants = 0, single_octant = 0;
		uint8_t mask = 0;
		auto flush = [&]() -> Error {
			if (group_count == 0u) {
				return OK;
			}
			const GaussianSplatHlodCell cell = group_octants == 1u ? child_cell(record, single_octant) : record.cell;
			const uint32_t flags = group_octants == 1u ? 0u : kNodeFlagGroupedLeaf | (record.flags & kNodeFlagOriginCentredRoot);
			const uint32_t id = add_child(p_node, cell, group_count, flags);
			if (id == kNoParent) {
				return context.check();
			}
			context.plan[id].work = true;
			context.plan[id].octant_mask = group_octants == 1u ? 0xff : mask;
			group_count = group_octants = 0;
			mask = 0;
			return OK;
		};
		for (uint32_t c = 0; c < kMaxChildren; ++c) {
			const uint32_t count = counts[c].count;
			if (count == 0u) {
				continue;
			}
			const bool fine = !p_beside && (fine_mask & (1u << c)) != 0;
			if (count > part || fine) {
				if (flush() != OK) {
					return context.check();
				}
				const uint32_t id = add_child(p_node, child_cell(record, c), count, 0u);
				if (id == kNoParent) { return context.check(); }
#ifdef TESTS_ENABLED
				if (fine) {
					// The worker partitions the whole isolated octant once, exactly as bake_world does.
					context.plan[id].fine_root = true;
					context.plan[id].work = true;
					continue;
				}
#endif
				if (split(id, counts[c], overfull && !p_beside && count <= kMaxNodeSplats) != OK) {
					return context.check();
				}
			} else {
				if (group_count + count > part && flush() != OK) {
					return context.check();
				}
				group_count += count;
				++group_octants;
				single_octant = c;
				mask |= uint8_t(1u << c);
			}
		}
		return flush();
	}
};

Error descriptors(Context &p_context, int32_t &r_fine, int32_t &r_coarse) {
	Context &ctx = p_context;
	if (!fallible_resize(ctx.chunks, ctx.info.chunk_count, "gs_hlod::tiled descriptors") ||
			!fallible_resize(ctx.ordered_chunks, ctx.info.chunk_count, "gs_hlod::tiled chunk order")) {
		return ctx.fail(ERR_OUT_OF_MEMORY);
	}
	double lo[3] = { DBL_MAX, DBL_MAX, DBL_MAX };
	double hi[3] = { -DBL_MAX, -DBL_MAX, -DBL_MAX };
	uint32_t max_chunk = 0;
	for (uint32_t i = 0; i < ctx.info.chunk_count; ++i) {
		if (ctx.check() != OK) {
			return ctx.check();
		}
		String error;
		TiledBakeChunkInfo &info = ctx.chunks[i].info;
		const Error code = ctx.source.get_chunk_info(i, info, &error);
		if (code != OK) {
			return ctx.fail(code == ERR_OUT_OF_MEMORY || code == ERR_TIMEOUT || code == ERR_SKIP ? code : ERR_INVALID_DATA);
		}
		if (info.splat_count == 0u || uint64_t(info.first_splat) + info.splat_count > ctx.info.splat_count ||
				uint64_t(info.splat_count) * ctx.info.sh_high_order_count > UINT32_MAX) {
			return ctx.fail(ERR_INVALID_DATA);
		}
		const Vector3 end = info.centre_bounds.get_end();
		for (int a = 0; a < 3; ++a) {
			const double lower = info.centre_bounds.position[a];
			const double size = info.centre_bounds.size[a];
			if (!std::isfinite(lower) || !std::isfinite(size) || !std::isfinite(end[a]) || size < 0.0) {
				return ctx.fail(ERR_INVALID_DATA);
			}
			lo[a] = MIN(lo[a], lower);
			hi[a] = MAX(hi[a], double(end[a]));
		}
		max_chunk = MAX(max_chunk, info.splat_count);
		ctx.chunks[i].source_id = i;
		ctx.ordered_chunks[i] = i;
	}
	std::sort(ctx.ordered_chunks.ptr(), ctx.ordered_chunks.ptr() + ctx.ordered_chunks.size(), [&ctx](uint32_t p_a, uint32_t p_b) {
		return ctx.chunks[p_a].info.first_splat < ctx.chunks[p_b].info.first_splat;
	});
	uint64_t cursor = 0;
	for (uint32_t id : ctx.ordered_chunks) {
		if (ctx.chunks[id].info.first_splat != cursor) {
			return ctx.fail(ERR_INVALID_DATA);
		}
		cursor += ctx.chunks[id].info.splat_count;
	}
	if (cursor != ctx.info.splat_count) {
		return ctx.fail(ERR_INVALID_DATA);
	}
	const uint64_t decoded = 3u * uint64_t(max_chunk) * ctx.payload_bytes;
	if (ctx.params.source_decoder_bytes > UINT64_MAX - decoded) {
		return ctx.fail(ERR_OUT_OF_MEMORY);
	}
	ctx.decode_bytes = decoded + ctx.params.source_decoder_bytes;
	GaussianSplatHlodCell coarse;
	bool origin_centred = false;
	const double origin[3] = {};
	r_coarse = choose_root_cell(origin, lo, hi, coarse, origin_centred) ? coarse.e : kMaxCellExponent;
	r_fine = MIN<int32_t>(3, r_coarse);
	// Avoid narrowing an out-of-range double to int64 even for far-away source
	// AABBs. Actual centres/root are independently checked in the histogram pass.
	while (r_fine < kMaxCellExponent) {
		const double edge = std::ldexp(1.0, r_fine);
		bool fits = true;
		for (int a = 0; a < 3; ++a) {
			fits = fits && std::abs(std::floor(lo[a] / edge)) < double(kMaxCellIndexMagnitude) &&
					std::abs(std::floor(hi[a] / edge)) < double(kMaxCellIndexMagnitude);
		}
		if (fits) {
			break;
		}
		++r_fine;
	}
	r_coarse = MAX(r_coarse, r_fine);
	return ctx.check();
}

Error histogram_and_plan_attempt(Context &p_context, int32_t p_fine, int32_t p_coarse) {
	Context &ctx = p_context;
	Histogram histogram(ctx);
	Counts total;
	{
		Reservation decode(ctx);
		if (!decode.take(ctx.decode_bytes)) {
			return ctx.check();
		}
		TiledBakeChunk chunk;
		for (uint32_t id : ctx.ordered_chunks) {
			if (ctx.read(id, chunk) != OK) {
				return ctx.check();
			}
			for (uint32_t i = 0; i < chunk.gaussians.size(); ++i) {
				if ((i & 4095u) == 0u && ctx.check() != OK) {
					return ctx.check();
				}
				Counts one;
				one.add(chunk.gaussians[i], ctx.candidate());
				total.add(one);
				GaussianSplatHlodCell cell;
				if (!cell_at(one.first, p_fine, cell)) {
					return ctx.fail(ERR_INVALID_DATA);
				}
				if (!histogram.add(cell, one)) {
					return histogram.full ? ERR_BUSY : ctx.check();
				}
			}
		}
	}
	// Aggregate occupied fine cells, not individual splats, into ancestor counts.
	const uint32_t fine_count = histogram.bins.size();
	for (uint32_t i = 0; i < fine_count; ++i) {
		if (ctx.check() != OK) {
			return ctx.check();
		}
		const Bin bin = histogram.bins[i]; // insertion can relocate the histogram
		GaussianSplatHlodCell cell = bin.cell;
		while (cell.e < p_coarse) {
			++cell.e;
			cell.ix = parent_index(cell.ix);
			cell.iy = parent_index(cell.iy);
			cell.iz = parent_index(cell.iz);
			if (!histogram.add(cell, bin.counts)) {
				return histogram.full ? ERR_BUSY : ctx.check();
			}
		}
	}
	if (total.count != ctx.info.splat_count || !ctx.reserve_metadata(1u) ||
			!fallible_resize(ctx.plan, 1u, "gs_hlod::tiled root")) {
		return ctx.fail(total.count != ctx.info.splat_count ? ERR_INVALID_DATA : ERR_OUT_OF_MEMORY);
	}
	const double origin[3] = {};
	const double lo[3] = { total.lo.x, total.lo.y, total.lo.z };
	const double hi[3] = { total.hi.x, total.hi.y, total.hi.z };
	bool origin_centred = false;
	if (!choose_root_cell(origin, lo, hi, ctx.plan[0].record.cell, origin_centred)) {
		return ctx.fail(ERR_INVALID_DATA);
	}
	ctx.plan[0].record.flags = origin_centred ? kNodeFlagOriginCentredRoot : 0u;
	ctx.plan[0].input_count = total.count;
	LevelCounts levels(ctx);
	if (ctx.plan[0].record.cell.e >= p_fine && levels.build(histogram, p_fine, ctx.plan[0].record, total) != OK) {
		return ctx.check();
	}
	Planner planner(ctx, histogram, levels, p_fine);
	return planner.split(0u, total);
}

Error histogram_and_plan(Context &p_context, int32_t p_fine, int32_t p_coarse) {
	for (;;) {
		++p_context.report.histogram_passes;
		const Error code = histogram_and_plan_attempt(p_context, p_fine, p_coarse);
		if (code != ERR_BUSY) {
			return code;
		}
		// The failed attempt has destroyed its histogram and decoder before a
		// retry; neither storage nor reservation accumulates across passes.
		if (p_fine >= p_coarse || p_context.check() != OK) {
			return p_context.fail(p_context.check() != OK ? p_context.check() : ERR_INVALID_DATA);
		}
		++p_fine;
	}
}

} // namespace
uint64_t index_key(const GaussianSplatHlodNode &p_node, const Vector3 &p_position) {
	double lo[3], edge;
	region(p_node, lo, edge);
	uint64_t key = 0;
	for (int a = 0; a < 3; ++a) {
		const double t = (double(p_position[a]) - lo[a]) / edge * 2097152.0;
		key |= spread21(uint64_t(CLAMP(t, 0.0, 2097151.0))) << uint32_t(a);
	}
	return key;
}

} // namespace tiled_bake

Error TiledAutoTree::build_streamed(const TiledBakeSource &p_source, const TiledBakeParams &p_params,
		TiledBakeSink &p_sink, TiledBakeReport &r_report, String *r_error) {
	r_report = TiledBakeReport();
	if (r_error) {
		*r_error = String();
	}
	tiled_bake::Context context(p_source, p_params, r_report, p_sink);
	// The sink releases its optional reservations before the borrowed ledger dies,
	// including every early return. Neither side is accessed by worker threads.
	p_sink.set_budget(&context);
	struct DetachBudget {
		TiledBakeSink &sink;
		~DetachBudget() { sink.set_budget(nullptr); }
	} detach_budget{ p_sink };
	auto fail = [&](Error p_code) {
		context.fail(p_code);
		if (r_error) {
			MutexLock lock(context.failure_reason_mutex);
			*r_error = context.failure_reason.is_empty()
					? vformat("Tiled HLOD build failed closed (error %d).", int(context.check()))
					: vformat("Tiled HLOD build failed closed (error %d): %s", int(context.check()), context.failure_reason);
		}
		return context.check();
	};
	if (context.check() != OK) {
		return fail(context.check());
	}
	context.info = p_source.get_info();
	if (p_params.worker_count == 0u || p_params.max_tile_splats <= kMaxNodeSplats ||
			context.info.splat_count == 0u || context.info.chunk_count == 0u ||
			context.info.chunk_count > context.info.splat_count || context.info.sh_first_order_count > 3u ||
			context.info.sh_high_order_count > 21u ||
			uint64_t(context.info.splat_count) * context.info.sh_high_order_count > UINT32_MAX) {
		return fail(ERR_INVALID_DATA);
	}
	context.payload_bytes = sizeof(Gaussian) + uint64_t(context.info.sh_high_order_count) * sizeof(Vector3);
	context.node_bound = tiled_bake::node_bound(context.info.splat_count, context.candidate());
	if (context.node_bound > UINT32_MAX) {
		return fail(ERR_OUT_OF_MEMORY);
	}
	// Source directory is proportional to chunk count. All payload-bearing
	// reservations below belong to admitted workers or one stitch, never N.
	tiled_bake::Reservation directory(context);
	if (!context.reserve_metadata(0u) || !directory.take(uint64_t(context.info.chunk_count) * 256u)) {
		return fail(ERR_OUT_OF_MEMORY);
	}
	OfflineJob coordinator = context.job(context.info.splat_count);
	OfflineJobScope lease(coordinator);
	if (!lease.acquired) {
		return fail(ERR_BUSY);
	}
	int32_t fine = 3, coarse = 3;
	Error code = tiled_bake::descriptors(context, fine, coarse);
	if (code == OK) {
		code = tiled_bake::histogram_and_plan(context, fine, coarse);
	}
	if (code == OK) {
		context.total_nodes = context.plan.size();
		code = tiled_bake::bake_tiles(context);
	}
	if (code == OK) {
		code = tiled_bake::stitch_and_assemble(context);
	}
	if (code != OK || context.check() != OK) {
		return fail(code != OK ? code : context.check());
	}
	return OK;
}

namespace {

// Compatibility sink: each callback copies into its own node owner, then finish
// flattens those copies into the historical BakeResult layout. Its reservation
// explicitly includes both retained payload and final assembly; production uses
// a spill sink and never pays this N-dependent term.
class MemorySink : public TiledBakeSink {
	struct Payload {
		TiledBakeChunk chunk;
		LocalVector<uint32_t> source;
	};
	LocalVector<Payload> payloads;
	BakeResult &result;
	uint64_t retained_bytes;

public:
#ifdef TESTS_ENABLED
	bool candidate = false;
	bool coverage_candidate() const override { return candidate; }
#endif
	MemorySink(BakeResult &r_result, const TiledBakeSourceInfo &p_info, const TiledBakeParams &p_params) : result(r_result) {
#ifdef TESTS_ENABLED
		candidate = p_params.coverage_candidate;
#else
		(void)p_params;
		constexpr bool candidate = false;
#endif
		if (p_info.sh_high_order_count > 21u) {
			retained_bytes = UINT64_MAX;
			return;
		}
		const uint64_t nodes = tiled_bake::node_bound(p_info.splat_count, candidate);
		const uint64_t interiors = (uint64_t(p_info.splat_count) + 2u) / 3u + nodes;
		const uint64_t bytes = sizeof(Gaussian) + uint64_t(p_info.sh_high_order_count) * sizeof(Vector3);
		retained_bytes = 4u * (uint64_t(p_info.splat_count) + interiors) * bytes + uint64_t(p_info.splat_count) * 64u;
	}
	uint64_t reservation_bytes(uint32_t) const override { return retained_bytes; }
	Error append_node(uint32_t p_id, const GaussianSplatHlodNode &, uint32_t,
			const SplatSpan &p_payload, const uint32_t *p_indices, bool) override {
		if (p_id >= payloads.size() && !fallible_resize(payloads, uint64_t(p_id) + 1u, "gs_hlod::memory sink nodes")) {
			return ERR_OUT_OF_MEMORY;
		}
		Payload &owned = payloads[p_id];
		if (!owned.chunk.gaussians.is_empty()) {
			return ERR_INVALID_DATA;
		}
		if (!fallible_resize(owned.chunk.gaussians, p_payload.count, "gs_hlod::memory sink payload") ||
				!fallible_resize(owned.chunk.sh_high_order, uint64_t(p_payload.count) * p_payload.sh_high_order_count, "gs_hlod::memory sink SH") ||
				(p_indices && !fallible_resize(owned.source, p_payload.count, "gs_hlod::memory sink indices"))) {
			return ERR_OUT_OF_MEMORY;
		}
		memcpy(static_cast<void *>(owned.chunk.gaussians.ptr()), p_payload.gaussians, size_t(p_payload.count) * sizeof(Gaussian));
		if (p_payload.sh_high_order_count > 0u) {
			memcpy(owned.chunk.sh_high_order.ptr(), p_payload.sh_high_order,
					size_t(p_payload.count) * p_payload.sh_high_order_count * sizeof(Vector3));
		}
		if (p_indices) {
			memcpy(owned.source.ptr(), p_indices, size_t(p_payload.count) * sizeof(uint32_t));
		}
		return OK;
	}
	Error load_frontier(uint32_t p_id, TiledBakeChunk &r_payload) override {
		if (p_id >= payloads.size()) {
			return ERR_INVALID_DATA;
		}
		const TiledBakeChunk &source = payloads[p_id].chunk;
		if (!fallible_resize(r_payload.gaussians, source.gaussians.size(), "gs_hlod::memory frontier") ||
				!fallible_resize(r_payload.sh_high_order, source.sh_high_order.size(), "gs_hlod::memory frontier SH")) {
			return ERR_OUT_OF_MEMORY;
		}
		memcpy(static_cast<void *>(r_payload.gaussians.ptr()), source.gaussians.ptr(), size_t(source.gaussians.size()) * sizeof(Gaussian));
		if (!source.sh_high_order.is_empty()) {
			memcpy(r_payload.sh_high_order.ptr(), source.sh_high_order.ptr(), size_t(source.sh_high_order.size()) * sizeof(Vector3));
		}
		return OK;
	}
	Error finish(GaussianSplatHlodTree &p_tree, const LocalVector<uint32_t> &p_ids) override {
		BakeResult assembled;
		assembled.tree = std::move(p_tree);
		GaussianSplatHlodTree &tree = assembled.tree;
		if (!fallible_resize(assembled.leaf_gaussians, tree.leaf_splat_count, "gs_hlod::memory leaves") ||
				!fallible_resize(assembled.leaf_source_index, tree.leaf_splat_count, "gs_hlod::memory sources") ||
				!fallible_resize(assembled.leaf_sh_high_order, uint64_t(tree.leaf_splat_count) * tree.sh_high_order_count, "gs_hlod::memory leaf SH") ||
				!fallible_resize(tree.interior_gaussians, tree.interior_splat_count, "gs_hlod::memory interiors") ||
				!fallible_resize(tree.interior_sh_high_order, uint64_t(tree.interior_splat_count) * tree.sh_high_order_count, "gs_hlod::memory interior SH")) {
			return ERR_OUT_OF_MEMORY;
		}
		LocalVector<uint8_t> seen;
		if (!fallible_resize(seen, tree.leaf_splat_count, "gs_hlod::memory permutation")) {
			return ERR_OUT_OF_MEMORY;
		}
		memset(seen.ptr(), 0, seen.size());
		for (uint32_t i = 0; i < tree.nodes.size(); ++i) {
			if (offline_job_check() != OK) {
				return offline_job_check();
			}
			if (i >= p_ids.size() || p_ids[i] >= payloads.size()) {
				return ERR_INVALID_DATA;
			}
			const GaussianSplatHlodNode &node = tree.nodes[i];
			const Payload &owned = payloads[p_ids[i]];
			if (owned.chunk.gaussians.size() != node.payload_count ||
					owned.chunk.sh_high_order.size() != uint64_t(node.payload_count) * tree.sh_high_order_count) {
				return ERR_INVALID_DATA;
			}
			const uint64_t first = node.is_leaf() ? node.payload_first : node.payload_first - tree.leaf_splat_count;
			LocalVector<Gaussian> &g = node.is_leaf() ? assembled.leaf_gaussians : tree.interior_gaussians;
			LocalVector<Vector3> &sh = node.is_leaf() ? assembled.leaf_sh_high_order : tree.interior_sh_high_order;
			memcpy(static_cast<void *>(g.ptr() + first), owned.chunk.gaussians.ptr(), size_t(node.payload_count) * sizeof(Gaussian));
			if (tree.sh_high_order_count > 0u) {
				memcpy(sh.ptr() + first * tree.sh_high_order_count, owned.chunk.sh_high_order.ptr(),
						size_t(node.payload_count) * tree.sh_high_order_count * sizeof(Vector3));
			}
			if (node.is_leaf()) {
				if (owned.source.size() != node.payload_count) {
					return ERR_INVALID_DATA;
				}
				for (uint32_t k = 0; k < node.payload_count; ++k) {
					const uint32_t source = owned.source[k];
					if (source >= seen.size() || seen[source] != 0u) {
						return ERR_INVALID_DATA;
					}
					seen[source] = 1u;
					assembled.leaf_source_index[first + k] = source;
				}
			}
			// Recompute bounds from the copied payload to preserve the historical
			// in-memory verification rather than only validating the metadata.
			GaussianSplatHlodNode measured = node;
			const GaussianSplatHlodNode *children[kMaxChildren] = {};
			for (uint32_t c = 0; c < node.child_count; ++c) {
				children[c] = &tree.nodes[node.first_child + c];
			}
			const SplatSpan span = { g.ptr() + first,
				tree.sh_high_order_count > 0u ? sh.ptr() + first * tree.sh_high_order_count : nullptr,
				node.payload_count, tree.sh_high_order_count };
			tiled_bake::finish_metrics(measured, span, children, node.child_count);
			if (measured.height != node.height || measured.radius != node.radius) {
				return ERR_INVALID_DATA;
			}
			for (int a = 0; a < 3; ++a) {
				if (measured.aabb_min[a] != node.aabb_min[a] || measured.aabb_max[a] != node.aabb_max[a]) {
					return ERR_INVALID_DATA;
				}
			}
		}
		tree.interior_resident = true;
		Error error = OK;
		if (!gs_hlod_validate_tree(tree, nullptr, &error)) {
			return error == ERR_OUT_OF_MEMORY ? error : ERR_INVALID_DATA;
		}
		result = std::move(assembled);
		return OK;
	}
};

} // namespace

Error TiledAutoTree::build(const TiledBakeSource &p_source, const TiledBakeParams &p_params,
		BakeResult &r_result, TiledBakeReport &r_report, String *r_error) {
	r_result = BakeResult();
	MemorySink sink(r_result, p_source.get_info(), p_params);
	const Error error = build_streamed(p_source, p_params, sink, r_report, r_error);
	if (error != OK) {
		r_result = BakeResult();
	}
	return error;
}

} // namespace gs_hlod
